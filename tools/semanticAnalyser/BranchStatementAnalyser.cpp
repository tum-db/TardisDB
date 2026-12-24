// CREATE INDEX ... VERSION b, DROP BRANCH, MERGE BRANCH and ALTER TABLE ... VERSION b

#include "semanticAnalyser/SemanticAnalyser.hpp"

#include "foundations/ForeignKeys.hpp"
#include "foundations/version_management.hpp"
#include "sqlParser/SQLParser.hpp"

namespace semanticalAnalysis {

    static branch_id_t lookupBranch(Database &db, const std::string &name) {
        auto it = db._branchMapping.find(name);
        if (it == db._branchMapping.end()) throw semantic_sql_error("branch '" + name + "' does not exist");
        return it->second;
    }

    static bool inPrimaryKey(const Table &table, size_t column) {
        const auto &key = table.primaryKeyColumns();
        return std::find(key.begin(), key.end(), column) != key.end();
    }

    //
    // CREATE INDEX [ name ] ON t ( c, ... ) [ VERSION b ]
    //

    /// \returns The positions of the index's columns in the branch; throws if one does not exist or repeats
    static std::vector<size_t> indexColumns(Table & table, const CreateIndexStatement & stmt, branch_id_t branch) {
        std::vector<size_t> columns;
        for (auto & column : stmt.columns) {
            ci_p_t ci = table.findColumn(column.name, branch);
            if (ci == nullptr) throw semantic_sql_error("column '" + column.name + "' does not exist");
            if (std::find(columns.begin(), columns.end(), ci->index) != columns.end())
                throw semantic_sql_error("column '" + column.name + "' appears twice in the index");
            columns.push_back(ci->index);
        }
        return columns;
    }

    void CreateIndexAnalyser::verify() {
        Database &db = _context.db;
        CreateIndexStatement *stmt = _context.parserResult.createIndexStmt;
        if (stmt == nullptr) throw semantic_sql_error("unknown statement type");

        Table *table = db.getTable(stmt->relation.name);
        if (table == nullptr) throw semantic_sql_error("table '" + stmt->relation.name + "' does not exist");
        branch_id_t branch = lookupBranch(db, stmt->relation.version);
        if (stmt->columns.empty()) throw semantic_sql_error("an index needs columns");
        const std::vector<size_t> columns = indexColumns(*table, *stmt, branch);
        const BranchIndex *existing = table->getIndex(columns, branch);
        if (existing != nullptr && !existing->inherited()) {
            std::string names;
            for (auto &column : stmt->columns) names += (names.empty() ? "" : ", ") + column.name;
            throw semantic_sql_error("branch '" + stmt->relation.version + "' already has an index on " + stmt->relation.name + " (" + names + ")");
        }
        for (auto &index : table->_indexes) {
            if (!stmt->indexName.empty() && index->name == stmt->indexName)
                throw semantic_sql_error("index '" + stmt->indexName + "' already exists");
        }
    }

    void CreateIndexAnalyser::constructTree() {
        Database &db = _context.db;
        CreateIndexStatement *stmt = _context.parserResult.createIndexStmt;
        Table *table = db.getTable(stmt->relation.name);
        branch_id_t branch = lookupBranch(db, stmt->relation.version);
        const std::vector<size_t> columns = indexColumns(*table, *stmt, branch);

        std::string name = stmt->indexName;
        if (name.empty()) {
            name = stmt->relation.name;
            for (auto &column : stmt->columns) name += "_" + column.name;
            name += "_" + db._branches.at(branch)->name;
        }
        // one of the branch's own replaces an inherited index, so that lookups probe one tree again
        auto index = std::make_shared<BranchIndex>(name, columns, branch);
        build_index(*table, *index); // first, since it may fail
        auto &indexes = table->_indexes;
        indexes.erase(std::remove_if(indexes.begin(), indexes.end(), [&](auto &other) {
            return other->columns == columns && other->branch == branch;
        }), indexes.end());
        indexes.push_back(index);

        const size_t size = index->size();
        std::cout << "Created index " << name << " in branch " << db._branches.at(branch)->name << " ("
                  << size << " tuple" << (size != 1 ? "s" : "") << ")\n";
        _context.joinedTree = nullptr;
    }

    //
    // DROP BRANCH b [ CASCADE ]
    //

    void DropBranchAnalyser::verify() {
        Database &db = _context.db;
        DropBranchStatement *stmt = _context.parserResult.dropBranchStmt;
        if (stmt == nullptr) throw semantic_sql_error("unknown statement type");

        branch_id_t branch = lookupBranch(db, stmt->branchName);
        if (branch == master_branch_id) throw semantic_sql_error("the root branch cannot be dropped");
        auto subtree = db.getSubtree(branch);
        for (branch_id_t b : subtree) {
            if (db._branches.at(b)->transaction)
                throw semantic_sql_error("branch '" + stmt->branchName + "' has an open transaction");
        }
        if (subtree.size() > 1 && !stmt->cascade) {
            std::string children;
            for (size_t i = 1; i < subtree.size(); ++i) children += (i > 1 ? ", " : "") + db._branches.at(subtree[i])->name;
            throw semantic_sql_error("branch '" + stmt->branchName + "' has descendants (" + children + "); use DROP BRANCH " +
                                     stmt->branchName + " CASCADE");
        }
    }

    void DropBranchAnalyser::constructTree() {
        Database &db = _context.db;
        DropBranchStatement *stmt = _context.parserResult.dropBranchStmt;
        auto subtree = db.getSubtree(lookupBranch(db, stmt->branchName));

        size_t freed = drop_branches(db, subtree);

        std::cout << "Dropped branch " << stmt->branchName;
        if (subtree.size() > 1) std::cout << " and " << (subtree.size() - 1) << " descendant" << (subtree.size() > 2 ? "s" : "");
        std::cout << ", freed " << freed << " version" << (freed != 1 ? "s" : "") << "\n";
        _context.joinedTree = nullptr;
    }

    //
    // MERGE [ BRANCH ] b INTO p
    //

    void MergeBranchAnalyser::verify() {
        Database &db = _context.db;
        MergeBranchStatement *stmt = _context.parserResult.mergeBranchStmt;
        if (stmt == nullptr) throw semantic_sql_error("unknown statement type");

        branch_id_t source = lookupBranch(db, stmt->branchName);
        branch_id_t target = lookupBranch(db, stmt->targetBranchName);
        if (source == target) throw semantic_sql_error("a branch cannot be merged into itself");
    }

    void MergeBranchAnalyser::constructTree() {
        Database &db = _context.db;
        MergeBranchStatement *stmt = _context.parserResult.mergeBranchStmt;

        MergePolicy policy = stmt->onConflict == "target" ? MergePolicy::KeepTarget
                           : stmt->onConflict == "source" ? MergePolicy::KeepSource : MergePolicy::Fail;
        MergeResult result = merge_branch(db, lookupBranch(db, stmt->branchName), lookupBranch(db, stmt->targetBranchName), policy);
        if (!result.conflicts.empty()) {
            const size_t shown = std::min<size_t>(result.conflicts.size(), 10);
            std::string message = "merge of '" + stmt->branchName + "' into '" + stmt->targetBranchName + "' failed with " +
                                  std::to_string(result.conflicts.size()) + " conflict" + (result.conflicts.size() > 1 ? "s" : "") + ":";
            for (size_t i = 0; i < shown; ++i) message += "\n  " + result.conflicts[i];
            if (shown < result.conflicts.size()) message += "\n  ...";
            throw semantic_sql_error(message);
        }

        std::cout << "Merged " << stmt->branchName << " into " << stmt->targetBranchName << ": " << result.updated << " updated, "
                  << result.inserted << " inserted, " << result.deleted << " deleted";
        if (result.resolved > 0) std::cout << ", " << result.resolved << " conflicts kept the " << stmt->onConflict;
        if (result.cascaded > 0) std::cout << ", " << result.cascaded << " by foreign keys";
        std::cout << "\n";
        _context.changedTuples = result.updated + result.inserted + result.deleted + result.cascaded;
        if (result.resolved > 0) {
            _context.notice = std::to_string(result.resolved) + " conflict" + (result.resolved > 1 ? "s" : "") + " kept the " + stmt->onConflict;
        }
        _context.joinedTree = nullptr;
    }

    //
    // ALTER TABLE t [ VERSION b ] ADD [ COLUMN ] c type [ [ NOT ] NULL ] [ DEFAULT v ], DROP [ COLUMN ] c, ALTER [ COLUMN ] c TYPE type [ USING e ]
    //

    /// The new type of a converted column, nullable as the column was
    static Sql::SqlType typeOf(const AlterTableStatement & stmt, bool nullable) {
        ColumnSpec spec = stmt.column;
        spec.nullable = nullable;
        if ((spec.type == "numeric" || spec.type == "decimal") && spec.length == 0) { spec.length = 18; spec.precision = 6; }
        if (spec.type == "varchar" && spec.length == 0) spec.type = "text";
        return toColumnType(spec);
    }

    /// The conversion of ALTER COLUMN ... TYPE: CAST((USING, or the column) AS the type)
    static std::string conversionOf(const AlterTableStatement & stmt) {
        const ColumnSpec & spec = stmt.column;
        std::string type = spec.type;
        if ((type == "numeric" || type == "decimal") && spec.length == 0) type += "(18, 6)";
        else if (spec.length > 0) type += "(" + std::to_string(spec.length) + (spec.precision > 0 ? ", " + std::to_string(spec.precision) : "") + ")";
        return "CAST((" + (stmt.conversion.empty() ? spec.name : stmt.conversion) + ") AS " + type + ")";
    }

    void AlterTableAnalyser::verify() {
        Database &db = _context.db;
        AlterTableStatement *stmt = _context.parserResult.alterTableStmt;
        if (stmt == nullptr) throw semantic_sql_error("unknown statement type");

        Table *table = db.getTable(stmt->relation.name);
        if (table == nullptr) throw semantic_sql_error("table '" + stmt->relation.name + "' does not exist");
        branch_id_t branch = lookupBranch(db, stmt->relation.version);
        const auto &column = stmt->column;
        if (stmt->alterType) {
            ci_p_t old = table->findColumn(column.name, branch);
            if (old == nullptr) throw semantic_sql_error("column '" + column.name + "' does not exist in branch '" + stmt->relation.version + "'");
            if (auto key = ForeignKeys::keyOfColumn(*table, old->index))
                throw semantic_sql_error("column '" + column.name + "' is used by foreign key constraint \"" + *key + "\"; its type cannot change");
            if (inPrimaryKey(*table, old->index))
                throw semantic_sql_error("column '" + column.name + "' is part of the primary key \"" + table->primaryKeyName() + "\"; its type cannot change");
            if (!isColumnType(column.type)) throw semantic_sql_error("type '" + column.type + "' does not exist");
            if (column.type == "longinteger" || column.type == "char")
                throw semantic_sql_error("columns cannot be converted to type " + column.type + " yet");
            // the expression must analyse over the columns of the branch, in the new type
            std::vector<std::unique_ptr<InformationUnit>> ius;
            ExpressionAnalyser analyser([&](const std::string &, const std::string & name) -> iu_p_t {
                ci_p_t ci = table->findColumn(name, branch);
                if (ci == nullptr) return nullptr;
                ius.push_back(std::make_unique<InformationUnit>());
                ius.back()->iuType = InformationUnit::Type::ColumnRef;
                ius.back()->columnInformation = ci;
                ius.back()->sqlType = ci->type;
                return ius.back().get();
            });
            analyser.analyse(tardisParser::SQLParser::parseExpression(conversionOf(*stmt)));
        } else if (stmt->add) {
            if (column.name == tidColumnName) throw semantic_sql_error("column name \"" + column.name + "\" conflicts with a system column name");
            if (table->findColumn(column.name, branch) != nullptr)
                throw semantic_sql_error("column '" + column.name + "' already exists in branch '" + stmt->relation.version + "'");
            if (!isColumnType(column.type)) throw semantic_sql_error("type '" + column.type + "' does not exist");
            // values of these types cannot be cast from strings yet
            if (column.type == "longinteger" || column.type == "char")
                throw semantic_sql_error("columns of type " + column.type + " cannot be added yet");
            // the existing tuples take the default, NULL without one
            const bool nullDefault = !stmt->hasDefault || stmt->defaultValue == Native::Sql::nullLiteral;
            if (nullDefault && !column.nullable)
                throw not_null_violation("column '" + column.name + "' is NOT NULL, so it needs a DEFAULT other than NULL, which the existing tuples take");
            if (!nullDefault) {
                try {
                    Native::Sql::castColumnValue(stmt->defaultValue, toColumnType(column));
                } catch (const std::exception &) {
                    throw semantic_sql_error("'" + stmt->defaultValue + "' is no value of type " + column.type);
                }
            }
        } else {
            ci_p_t dropped = table->findColumn(column.name, branch);
            if (dropped == nullptr)
                throw semantic_sql_error("column '" + column.name + "' does not exist in branch '" + stmt->relation.version + "'");
            if (auto key = ForeignKeys::keyOfColumn(*table, dropped->index))
                throw semantic_sql_error("column '" + column.name + "' is used by foreign key constraint \"" + *key + "\" and cannot be dropped");
            if (inPrimaryKey(*table, dropped->index))
                throw semantic_sql_error("column '" + column.name + "' is part of the primary key \"" + table->primaryKeyName() + "\" and cannot be dropped");
            if (table->getSchema(branch).size() == 1) throw semantic_sql_error("the last column of a table cannot be dropped");
        }
    }

    void AlterTableAnalyser::constructTree() {
        Database &db = _context.db;
        AlterTableStatement *stmt = _context.parserResult.alterTableStmt;
        Table *table = db.getTable(stmt->relation.name);
        branch_id_t branch = lookupBranch(db, stmt->relation.version);
        const std::string &branchName = db._branches.at(branch)->name;

        if (stmt->alterType) {
            ci_p_t old = table->findColumn(stmt->column.name, branch);
            const size_t replaced = old->index;
            std::vector<std::pair<std::string, size_t>> columns;
            for (size_t c : table->getSchema(branch)) columns.emplace_back(table->getCI(c)->columnName, c);
            const size_t converted = alter_column_type(*table, branch, replaced, typeOf(*stmt, old->type.nullable), conversionOf(*stmt), std::move(columns));
            // the follow-ups read every version of the branch, which converts those without a value, or write them
            const std::string target = stmt->relation.name + " VERSION " + branchName;
            _context.followUps.push_back("SELECT count(" + stmt->column.name + ") FROM " + target + ";");
            _context.materialization = "UPDATE " + target + " SET " + stmt->column.name + " = " + stmt->column.name + ";";
            _context.undo = [table, branch, converted]() { revert_column_type(*table, branch, converted); };
            const std::string message = "Changed the type of column " + stmt->column.name + " of " + stmt->relation.name + " in branch " + branchName;
            _context.done = [table, branch, replaced, message]() {
                drop_column_indexes(*table, branch, replaced);
                std::cout << message << "\n";
            };
        } else if (stmt->add) {
            const ColumnSpec &spec = stmt->column;
            const Sql::SqlType type = toColumnType(spec);
            auto defaultValue = stmt->hasDefault ? Native::Sql::castColumnValue(stmt->defaultValue, type) :
                                Native::Sql::NullableValue::getNull(type);
            add_branch_column(*table, branch, spec.name, type, *defaultValue);
            std::cout << "Added column " << spec.name << " to " << stmt->relation.name << " in branch " << branchName << "\n";
        } else {
            table->dropBranchColumn(branch, table->findColumn(stmt->column.name, branch)->index);
            std::cout << "Dropped column " << stmt->column.name << " of " << stmt->relation.name << " in branch " << branchName << "\n";
        }
        _context.joinedTree = nullptr;
    }

}
