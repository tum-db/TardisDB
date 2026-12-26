#include "semanticAnalyser/SemanticAnalyser.hpp"

#include "foundations/Database.hpp"
#include "runtime/SqlValues.hpp"
#include "foundations/LegacyTypes.hpp"
#include "foundations/version_management.hpp"
#include "semanticAnalyser/SemanticalVerifier.hpp"

#include <algorithm>
#include <cassert>
#include <map>
#include <stack>
#include <string>
#include <memory>
#include <runtime/SqlTuple.hpp>

namespace semanticalAnalysis {

    void SemanticAnalyser::construct_scans(AnalyzingContext& context, std::vector<Relation> &relations) {
        for (auto &relation : relations) {
            if (relation.alias.compare("") == 0) relation.alias = relation.name;

            // a subquery: its plan, with the columns of its select list
            auto derived = context.derivedTables.find(relation.name);
            if (derived != context.derivedTables.end()) {
                auto & table = derived->second;
                for (size_t c = 0; c < table.ius.size(); ++c) {
                    context.ius[relation.alias][table.names[c]] = table.ius[c];
                    context.scanIUs[relation.alias].push_back(table.ius[c]);
                }
                context.dangling_productions.insert({relation.alias, std::move(table.tree)});
                continue;
            }

            // Recognize version
            std::string &branchName = relation.version;
            branch_id_t branchId;
            if (branchName.compare("master") != 0) {
                branchId = context.db._branchMapping.at(branchName);
            } else {
                branchId = master_branch_id;
            }
            context.branchIds.insert(branchId);

            //Construct the logical TableScan operator
            Table* table = context.db.getTable(relation.name);
            std::unique_ptr<TableScan> scan = std::make_unique<TableScan>(context.iuFactory, *table, branchId);

            //Store the ius produced by this TableScan; only the columns of the branch have names
            const auto &schema = table->getSchema(branchId);
            for (iu_p_t iu : scan->getProduced()) {
                ci_p_t ci = iu->columnInformation;
                context.scanIUs[relation.alias].push_back(iu);
                if (ci == table->getTIDColumnInformation().get() ||
                    std::find(schema.begin(), schema.end(), ci->index) != schema.end()) {
                    context.ius[relation.alias][ci->columnName] = iu;
                }
            }

            //Add a new production with TableScan as root node
            context.dangling_productions.insert({relation.alias, std::move(scan)});
        }
    }

    /// \returns Whether the text is a bigint that is no integer
    static bool beyondInteger(const std::string & text, Sql::SqlType type) {
        if (type.typeID != Sql::SqlType::TypeID::IntegerID || text.size() < 10 || text.find_first_not_of("0123456789", text[0] == '-' || text[0] == '+') != std::string::npos) return false;
        const int64_t value = castStringToLongIntegerValue(text.c_str(), text.size());
        return value < INT32_MIN || value > INT32_MAX;
    }

    Expressions::exp_op_t SemanticAnalyser::compareConstant(Expressions::ComparisonMode mode, iu_p_t iu, const std::string & value, Sql::SqlType type) {
        Expressions::exp_op_t column = std::make_unique<Expressions::Identifier>(iu);
        if (beyondInteger(value, type)) {
            type = Sql::getLongIntegerTy(type.nullable);
            column = Expressions::castIfNeeded(std::move(column), Sql::getLongIntegerTy(iu->sqlType.nullable));
        }
        return std::make_unique<Expressions::Comparison>(mode, std::move(column), std::make_unique<Expressions::Constant>(value, type));
    }

    void SemanticAnalyser::construct_selects(AnalyzingContext& context, std::vector<std::pair<Column,std::string>> &selections) {
        // per production the constants that columns equal, for the probes of indexes
        std::map<std::string, std::map<ci_p_t, std::string>> equalities;
        for (auto &[column,valueString] : selections) {
            // Get iu
            iu_p_t iu;
            if (column.table.compare("") == 0) {
                for (auto &[productionName,production] : context.ius) {
                    for (auto &[key,value] : production) {
                        if (key.compare(column.name) == 0) {
                            column.table = productionName;
                            iu = value;
                        }
                    }
                }
            } else {
                iu = context.ius[column.table][column.name];
            }

            if (valueString != Native::Sql::nullLiteral && !beyondInteger(valueString, iu->columnInformation->type)) equalities[column.table][iu->columnInformation] = valueString;

            // Construct Expression
            Expressions::exp_op_t exp = compareConstant(Expressions::ComparisonMode::eq, iu, valueString, iu->columnInformation->type);

            //Construct the logical Select operator
            std::unique_ptr<Select> select = std::make_unique<Select>(std::move(context.dangling_productions[column.table]), std::move(exp));

            //Update corresponding production by setting the Select operator as new root node
            context.dangling_productions[column.table] = std::move(select);
        }

        // equalities with constants on all columns of an index let the scan read only the candidates of the index, of the most columns
        for (auto &[production, constants] : equalities) {
            Operator * op = context.dangling_productions[production].get();
            while (auto * select = dynamic_cast<Select *>(op)) op = &select->getChild();
            auto * scan = dynamic_cast<TableScan *>(op);
            if (scan == nullptr || scan->getIndex() != nullptr) continue;
            const BranchIndex * best = nullptr;
            for (auto &index : scan->getTable()._indexes) {
                if (index->branch != scan->getBranchId() || (best != nullptr && best->columns.size() >= index->columns.size())) continue;
                bool covered = true;
                for (size_t column : index->columns) {
                    covered = covered && std::any_of(constants.begin(), constants.end(), [&](auto &constant) { return constant.first->index == column; });
                }
                if (covered) best = index.get();
            }
            if (best == nullptr) continue;
            std::string key;
            for (size_t column : best->columns) {
                for (auto &[ci, value] : constants) {
                    if (ci->index != column) continue;
                    key += BranchIndex::key(*Native::Sql::Value::castString(value, Sql::toNotNullableTy(ci->type)));
                    break;
                }
            }
            scan->setIndexProbe(best, key);
        }
    }

    ColumnResolver SemanticAnalyser::columnResolver(AnalyzingContext & context, std::set<std::string> * productions) {
        return [&context, productions](const std::string & table, const std::string & name) -> iu_p_t {
            iu_p_t iu = nullptr;
            std::string production = table;
            if (production.empty()) {
                for (auto & [productionName, columns] : context.ius) {
                    auto it = columns.find(name);
                    if (it != columns.end() && name != "tid") {
                        if (iu != nullptr) throw semantic_sql_error("column '" + name + "' is ambiguous");
                        iu = it->second;
                        production = productionName;
                    }
                }
            } else if (context.ius.count(production) > 0 && context.ius[production].count(name) > 0) {
                iu = context.ius[production][name];
            } else if (context.ius.count(production) == 0) {
                throw semantic_sql_error("binding '" + table + "' is not specified");
            }
            if (iu != nullptr && productions != nullptr) productions->insert(production);
            return iu;
        };
    }

    Expressions::exp_op_t SemanticAnalyser::predicateExpression(const Predicate & predicate, const std::vector<iu_p_t> & ius) {
        using Expressions::ComparisonMode;
        auto comparison = [&](ComparisonMode mode, size_t i, const std::string & v) {
            // in the type of the column, or of a computed attribute (of a subquery in FROM)
            const iu_p_t iu = ius[i];
            const bool column = iu->iuType == InformationUnit::Type::ColumnRef && iu->columnInformation != nullptr;
            return compareConstant(mode, iu, v, column ? iu->columnInformation->type : Sql::toNotNullableTy(iu->sqlType));
        };
        auto modeOf = [](const std::string & op) {
            if (op == "<") return ComparisonMode::less;
            if (op == "<=") return ComparisonMode::leq;
            if (op == ">") return ComparisonMode::gtr;
            if (op == ">=") return ComparisonMode::geq;
            throw semantic_sql_error("unknown comparison '" + op + "'");
        };

        Expressions::exp_op_t exp;
        if (predicate.op == "is null" || predicate.op == "is not null") {
            exp = std::make_unique<Expressions::IsNull>(std::make_unique<Expressions::Identifier>(ius[0]), predicate.op == "is not null");
        } else if (predicate.op == "in") {
            for (auto & v : predicate.values) {
                auto eq = comparison(ComparisonMode::eq, 0, v);
                exp = exp ? std::make_unique<Expressions::Or>(std::move(exp), std::move(eq)) : std::move(eq);
            }
        } else if (predicate.op == "<>") {
            // not all equal
            for (size_t i = 0; i < ius.size(); ++i) {
                auto eq = comparison(ComparisonMode::eq, i, predicate.values[i]);
                exp = exp ? std::make_unique<Expressions::And>(std::move(exp), std::move(eq)) : std::move(eq);
            }
            exp = std::make_unique<Expressions::Not>(std::move(exp));
        } else {
            // lexicographic: c0 < v0 OR (c0 = v0 AND (c1 < v1 OR (c1 = v1 AND ... cn <= vn))) for <=
            ComparisonMode last = modeOf(predicate.op);
            ComparisonMode strict = (last == ComparisonMode::less || last == ComparisonMode::leq) ? ComparisonMode::less : ComparisonMode::gtr;
            size_t n = ius.size();
            exp = comparison(last, n - 1, predicate.values[n - 1]);
            for (size_t i = n - 1; i-- > 0;) {
                auto eqAndRest = std::make_unique<Expressions::And>(comparison(ComparisonMode::eq, i, predicate.values[i]), std::move(exp));
                exp = std::make_unique<Expressions::Or>(comparison(strict, i, predicate.values[i]), std::move(eqAndRest));
            }
        }
        return exp;
    }

    void SemanticAnalyser::construct_predicates(AnalyzingContext& context, std::vector<Predicate> &predicates) {
        for (auto & predicate : predicates) {
            if (predicate.op == "expr") {
                // any condition: over the production of its table, or over the joined tree
                std::set<std::string> productions;
                ExpressionAnalyser analyser(columnResolver(context, &productions));
                Expressions::exp_op_t exp = analyser.analyseCondition(*predicate.expression);
                if (productions.size() > 1 || context.dangling_productions.empty()) {
                    context.joinedPredicates.push_back(std::move(exp));
                    continue;
                }
                std::string table = productions.empty() ? context.dangling_productions.begin()->first : *productions.begin();
                context.dangling_productions[table] = std::make_unique<Select>(std::move(context.dangling_productions[table]), std::move(exp));
                continue;
            }
            // the columns, all of one table
            std::vector<iu_p_t> ius;
            std::string table;
            for (auto & column : predicate.columns) {
                iu_p_t iu = nullptr;
                std::string production = column.table;
                if (production.empty()) {
                    for (auto & [productionName, columns] : context.ius) {
                        auto it = columns.find(column.name);
                        if (it != columns.end()) {
                            if (iu != nullptr) throw semantic_sql_error("column '" + column.name + "' is ambiguous");
                            iu = it->second;
                            production = productionName;
                        }
                    }
                } else if (context.ius.count(production) > 0 && context.ius[production].count(column.name) > 0) {
                    iu = context.ius[production][column.name];
                }
                if (iu == nullptr) throw semantic_sql_error("column '" + column.name + "' does not exist");
                if (!table.empty() && table != production) throw semantic_sql_error("a row value compares columns of one table");
                table = production;
                ius.push_back(iu);
            }
            Expressions::exp_op_t exp = predicateExpression(predicate, ius);
            context.dangling_productions[table] = std::make_unique<Select>(std::move(context.dangling_productions[table]), std::move(exp));
        }
    }

    std::unique_ptr<SemanticAnalyser> SemanticAnalyser::getSemanticAnalyser(AnalyzingContext &context) {
        switch (context.parserResult.opType) {
            case SQLParserResult::OpType::Select:
                return std::make_unique<SelectAnalyser>(context);
            case SQLParserResult::OpType::Insert:
                return std::make_unique<InsertAnalyser>(context);
            case SQLParserResult::OpType::Update:
                return std::make_unique<UpdateAnalyser>(context);
            case SQLParserResult::OpType::Delete:
                return std::make_unique<DeleteAnalyser>(context);
            case SQLParserResult::OpType::CreateTable:
                return std::make_unique<CreateTableAnalyser>(context);
            case SQLParserResult::OpType::CreateBranch:
                return std::make_unique<CreateBranchAnalyser>(context);
            case SQLParserResult::OpType::Branch:
                return std::make_unique<BranchAnalyser>(context);
            case SQLParserResult::OpType::Copy:
                return std::make_unique<CopyTableAnalyser>(context);
            case SQLParserResult::OpType::CreateIndex:
                return std::make_unique<CreateIndexAnalyser>(context);
            case SQLParserResult::OpType::DropBranch:
                return std::make_unique<DropBranchAnalyser>(context);
            case SQLParserResult::OpType::MergeBranch:
                return std::make_unique<MergeBranchAnalyser>(context);
            case SQLParserResult::OpType::AlterTable:
                return std::make_unique<AlterTableAnalyser>(context);
            case SQLParserResult::OpType::Unknown:
                return nullptr;
        }

        return nullptr;
    }
}



