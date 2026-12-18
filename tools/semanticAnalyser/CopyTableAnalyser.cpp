//
// Created by Blum Thomas on 2020-06-29.
//
// COPY t [ VERSION b ] FROM|TO 'file' with the options of CopyFormat

#include "semanticAnalyser/SemanticAnalyser.hpp"
#include "semanticAnalyser/CopyFormat.hpp"
#include "foundations/ForeignKeys.hpp"
#include "foundations/version_management.hpp"
#include "queryCompiler/QueryContext.hpp"

#include "foundations/Parallel.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <exception>
#include <fstream>
#include <mutex>
#include <optional>
#include <sstream>

namespace semanticalAnalysis {

    static branch_id_t copyBranch(Database & db, const CopyStatement & stmt) {
        auto branch = db._branchMapping.find(stmt.relation.version);
        if (branch == db._branchMapping.end()) throw semantic_sql_error("version '" + stmt.relation.version + "' does not exist");
        return branch->second;
    }

    void CopyTableAnalyser::verify() {
        Database &db = _context.db;
        CopyStatement* stmt = _context.parserResult.copyStmt;
        if (stmt == nullptr) throw semantic_sql_error("unknown statement type");

        if (!db.hasTable(stmt->relation.name))
            throw semantic_sql_error("table '" + stmt->relation.name + "' does not exist");
        copyBranch(db, *stmt);
        CopyFormat format(*stmt); // checks the options
    }

    using copy_values_t = std::vector<std::pair<ci_p_t, Native::Sql::value_op_t>>;

    /// Checks the fields of the record of \p line and converts them into \p values (when \p inserting, also those that need no check)
    static void convertRecord(std::vector<CopyField> & fields, const std::vector<ci_p_t> & columns, const CopyStatement & stmt,
                              const CopyFormat & format, uint64_t line, bool inserting, copy_values_t & values) {
        auto where = [&](const std::string & message) {
            return "COPY " + stmt.relation.name + ", line " + std::to_string(line) + ": " + message;
        };
        // a tbl line may end with the delimiter
        if (!format.csv && !format.text && fields.size() == columns.size() + 1 && fields.back().value.empty()) fields.pop_back();
        if (fields.size() < columns.size()) {
            throw semantic_sql_error(where("missing data for column \"" + columns[fields.size()]->columnName + "\""));
        }
        if (fields.size() > columns.size()) throw semantic_sql_error(where("extra data after last expected column"));
        values.clear();
        for (size_t i = 0; i < columns.size(); ++i) {
            const ci_p_t ci = columns[i];
            const CopyField & field = fields[i];
            // the text of NULL is NULL in a nullable column; in a column of strings declared NOT NULL it
            // is a string like any other (an empty field is the empty string), except \N of text
            const bool nullText = !field.quoted && field.value == format.null;
            const auto type = ci->type.typeID;
            if (nullText && !ci->type.nullable && (format.text || (type != Sql::SqlType::TypeID::CharID &&
                type != Sql::SqlType::TypeID::VarcharID && type != Sql::SqlType::TypeID::TextID))) {
                throw not_null_violation(where("null value in column \"" + ci->columnName + "\" violates not-null constraint"));
            }
            const bool isNull = nullText && ci->type.nullable;
            // any text is a valid text value; the check does not put it into the string pool
            if (!inserting && (isNull || type == Sql::SqlType::TypeID::TextID)) continue;
            try {
                values.emplace_back(ci, isNull ? Native::Sql::NullableValue::getNull(ci->type)
                                               : Native::Sql::castColumnValue(field.value, ci->type));
            } catch (const std::exception & e) {
                throw semantic_sql_error(where("column \"" + ci->columnName + "\": " + e.what()));
            } catch (const char * message) { // the parsers of numbers throw their message
                throw semantic_sql_error(where("column \"" + ci->columnName + "\": " + message));
            }
        }
    }

    /// \returns The bytes of the file of COPY FROM
    static std::string readFile(const std::string & path) {
        std::ifstream in(path, std::ios::binary);
        if (!in) throw semantic_sql_error("could not open file \"" + path + "\" for reading");
        std::string data;
        std::vector<char> buffer(1 << 20);
        while (in.read(buffer.data(), buffer.size()) || in.gcount() > 0) data.append(buffer.data(), in.gcount());
        if (in.bad()) throw semantic_sql_error("could not read file \"" + path + "\"");
        return data;
    }

    /// COPY FROM checks every record first, so that an error leaves the table as it was, then inserts them in the order of the file; workers read the pieces of the file. \returns The number of records
    static uint64_t copyFrom(Database & db, Table & table, branch_id_t branch, const CopyStatement & stmt, const CopyFormat & format) {
        struct Piece {
            std::vector<std::unique_ptr<Native::Sql::SqlTuple>> tuples;
            std::deque<std::vector<CopyField>> fields;
            size_t worker = 0;
        };
        std::vector<ci_p_t> columns;
        for (size_t column : table.getSchema(branch)) columns.push_back(table.getCI(column));
        const std::string data = readFile(stmt.filePath);
        const std::vector<CopyChunk> chunks = splitRecords(data, format, copyChunkBytes);
        const size_t workers = std::max<size_t>(1, Parallel::threads);

        // a char or varchar value points to its field, which lives until the tuple is inserted
        const bool keepFields = std::any_of(columns.begin(), columns.end(), [](ci_p_t ci) {
            return ci->type.typeID == Sql::SqlType::TypeID::CharID || ci->type.typeID == Sql::SqlType::TypeID::VarcharID;
        });

        // the records of a piece, checked, and converted into tuples when inserting
        auto read = [&](size_t c, bool inserting) {
            const CopyChunk & chunk = chunks[c];
            std::istringstream in(data.substr(chunk.begin, chunk.end - chunk.begin));
            CopyReader reader(in, format, chunk.lines);
            std::vector<CopyField> fields;
            copy_values_t values;
            Piece piece;
            if (c == 0 && format.header) reader.next(fields);
            while (reader.next(fields)) {
                std::vector<CopyField> * record = &fields;
                if (inserting && keepFields) {
                    piece.fields.push_back(std::move(fields));
                    record = &piece.fields.back();
                }
                convertRecord(*record, columns, stmt, format, reader.line(), inserting, values);
                if (inserting) piece.tuples.push_back(complete_tuple(table, std::move(values)));
            }
            return piece;
        };

        // the error of the first record that has one; the pieces after it need no check
        std::vector<std::exception_ptr> errors(chunks.size());
        std::atomic<size_t> failed(chunks.size());
        Parallel::runTasks(workers, chunks.size(), [&](size_t c, size_t) {
            if (c > failed.load()) return;
            try {
                read(c, false);
            } catch (...) {
                errors[c] = std::current_exception();
                for (size_t first = failed.load(); c < first && !failed.compare_exchange_weak(first, c);) { }
            }
        });
        if (failed.load() < chunks.size()) std::rethrow_exception(errors[failed.load()]);

        // whoever converts the next piece to insert inserts the pieces that are ready; the others convert at most a window ahead
        QueryContext context(db);
        std::mutex mutex;
        std::condition_variable inserted;
        std::vector<Piece> ready(chunks.size());
        std::vector<bool> converted(chunks.size(), false);
        std::vector<std::deque<Piece>> garbage(workers); // inserted, freed by the thread that allocated them
        size_t next = 0;
        bool inserting = false, failure = false;
        uint64_t rows = 0;
        const size_t window = 2 * workers;
        Parallel::runTasks(workers, chunks.size(), [&](size_t c, size_t worker) {
            try {
                std::deque<Piece> freed;
                {
                    std::unique_lock<std::mutex> lock(mutex);
                    inserted.wait(lock, [&] { return c < next + window || failure; });
                    if (failure) return;
                    freed.swap(garbage[worker]);
                }
                freed.clear();
                Piece result = read(c, true);
                result.worker = worker;
                std::unique_lock<std::mutex> lock(mutex);
                ready[c] = std::move(result);
                converted[c] = true;
                if (inserting) return;
                inserting = true;
                while (next < chunks.size() && converted[next]) {
                    Piece piece = std::move(ready[next]);
                    lock.unlock();
                    {
                        // a piece at a time: its rows may reference each other and those before
                        std::optional<ForeignKeys::InsertBatch> batch;
                        if (ForeignKeys::checksInserts(table)) {
                            std::vector<const Native::Sql::SqlTuple *> rows;
                            for (auto & tuple : piece.tuples) rows.push_back(&*tuple);
                            batch.emplace(table, branch, rows);
                        }
                        for (auto & tuple : piece.tuples) insert_tuple_with_branchId(*tuple, table, context, branch);
                    }
                    rows += piece.tuples.size();
                    lock.lock();
                    garbage[piece.worker].push_back(std::move(piece));
                    ++next;
                    inserted.notify_all();
                }
                inserting = false;
            } catch (...) {
                std::lock_guard<std::mutex> lock(mutex);
                failure = true;
                inserted.notify_all();
                throw;
            }
        });
        Parallel::runTasks(workers, workers, [&](size_t w, size_t) { garbage[w].clear(); });
        return rows;
    }

    void CopyTableAnalyser::constructTree() {
        Database &db = _context.db;
        CopyStatement* stmt = _context.parserResult.copyStmt;
        Table *table = db.getTable(stmt->relation.name);
        const branch_id_t branch = copyBranch(db, *stmt);
        const CopyFormat format(*stmt);

        if (stmt->directionFrom) {
            // runs here, without a plan
            _context.changedTuples = copyFrom(db, *table, branch, *stmt, format);
            return;
        }

        // the columns of the branch in their order, as COPY FROM reads them
        const std::vector<std::string> names = table->getColumnNames(branch);
        _context.copyWriter = std::make_shared<CopyWriter>(stmt->filePath, format, names);

        construct_scans(_context, stmt->relation);
        auto &production = _context.dangling_productions[stmt->relation.name];
        std::vector<iu_p_t> projectedIUs;
        std::string &productionName = stmt->relation.alias.empty() ? stmt->relation.name : stmt->relation.alias;
        for (auto &name : names) {
            projectedIUs.push_back(_context.ius[productionName].at(name));
        }
        _context.joinedTree = std::make_unique<Result>( std::move(production), projectedIUs );
    }

}
