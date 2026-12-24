//
// Created by Blum Thomas on 2020-06-29.
//

#include "semanticAnalyser/SemanticAnalyser.hpp"
#include "semanticAnalyser/Lambda.hpp"
#include "foundations/ForeignKeys.hpp"
#include "foundations/PrimaryKeys.hpp"

#include <map>
#include <optional>

namespace semanticalAnalysis {

    void CreateTableAnalyser::verify() {
        Database &db = _context.db;
        CreateTableStatement* stmt = _context.parserResult.createTableStmt;

        if (stmt == nullptr) throw semantic_sql_error("unknown statement type");
        if (db.hasTable(stmt->tableName)) {
            if (stmt->ifNotExists) return;
            throw semantic_sql_error("table '" + stmt->tableName + "' already exists");
        }
        std::vector<std::string> definedColumnNames;
        for (auto &column : stmt->columns) {
            if (column.name == tidColumnName) throw semantic_sql_error("column name \"" + column.name + "\" conflicts with a system column name");
            if (std::find(definedColumnNames.begin(),definedColumnNames.end(),column.name) != definedColumnNames.end())
                throw semantic_sql_error("column '" + column.name + "' already exists");
            definedColumnNames.push_back(column.name);
            if (!isColumnType(column.type))
                throw semantic_sql_error("type '" + column.type + "' does not exist");
        }

        // the names of constraints and indexes, which the keys take
        std::vector<std::string> keyNames;
        for (auto & key : db._foreignKeys) keyNames.push_back(key->name);
        for (auto & [name, table] : db.getTables()) {
            for (auto & index : table->_indexes) keyNames.push_back(index->name);
        }

        // the primary key: its columns are NOT NULL, and it is named as its index
        for (auto &key : stmt->primaryKey) {
            auto spec = std::find_if(stmt->columns.begin(), stmt->columns.end(), [&](const ColumnSpec & column) { return column.name == key; });
            if (spec == stmt->columns.end()) throw semantic_sql_error("primary key column '" + key + "' does not exist");
            if (std::count(stmt->primaryKey.begin(), stmt->primaryKey.end(), key) > 1)
                throw semantic_sql_error("column '" + key + "' appears twice in the primary key");
            const Sql::SqlType type = toColumnType(*spec);
            if (type.typeID == Sql::SqlType::TypeID::ArrayID || type.typeID == Sql::SqlType::TypeID::LambdaID)
                throw semantic_sql_error("column '" + key + "' of the primary key has a type that keys cannot have");
            spec->nullable = false;
        }
        if (!stmt->primaryKey.empty()) {
            if (stmt->primaryKeyName.empty()) {
                stmt->primaryKeyName = stmt->tableName + "_pkey";
                for (int n = 1; std::find(keyNames.begin(), keyNames.end(), stmt->primaryKeyName) != keyNames.end(); ++n)
                    stmt->primaryKeyName = stmt->tableName + "_pkey" + std::to_string(n);
            }
            if (std::find(keyNames.begin(), keyNames.end(), stmt->primaryKeyName) != keyNames.end())
                throw semantic_sql_error("constraint \"" + stmt->primaryKeyName + "\" already exists");
            keyNames.push_back(stmt->primaryKeyName);
        }

        // foreign keys: the referenced table (or this one) and the columns, of the same types; names and referenced columns are filled in
        auto typeOf = [&](const std::string & column) -> std::optional<Sql::SqlType> {
            for (auto & spec : stmt->columns) if (spec.name == column) return toColumnType(spec);
            return std::nullopt;
        };
        for (auto & key : stmt->foreignKeys) {
            const bool self = key.table == stmt->tableName;
            Table * parent = nullptr;
            if (!self) {
                auto found = db.getTables().find(key.table);
                if (found == db.getTables().end()) throw semantic_sql_error("table '" + key.table + "' referenced by a foreign key does not exist");
                parent = found->second.get();
            }
            if (key.referenced.empty()) key.referenced = self ? stmt->primaryKey : parent->getPrimaryKey();
            if (key.referenced.empty()) throw semantic_sql_error("table '" + key.table + "' has no primary key: name the columns a foreign key references");
            if (key.referenced.size() != key.columns.size())
                throw semantic_sql_error("a foreign key of " + std::to_string(key.columns.size()) + " columns references " + std::to_string(key.referenced.size()));
            for (size_t i = 0; i < key.columns.size(); ++i) {
                auto type = typeOf(key.columns[i]);
                if (!type) throw semantic_sql_error("column '" + key.columns[i] + "' of a foreign key does not exist");
                if (std::count(key.columns.begin(), key.columns.end(), key.columns[i]) > 1)
                    throw semantic_sql_error("column '" + key.columns[i] + "' appears twice in a foreign key");
                std::optional<Sql::SqlType> referencedType;
                if (self) {
                    referencedType = typeOf(key.referenced[i]);
                } else {
                    try {
                        referencedType = parent->getCI(key.referenced[i])->type; // a column of CREATE TABLE
                    } catch (const std::out_of_range &) { }
                }
                if (!referencedType) throw semantic_sql_error("column '" + key.referenced[i] + "' of table '" + key.table + "' does not exist");
                if (type->typeID == Sql::SqlType::TypeID::ArrayID || type->typeID == Sql::SqlType::TypeID::LambdaID)
                    throw semantic_sql_error("column '" + key.columns[i] + "' of a foreign key has a type that keys cannot have");
                if (!Sql::equals(*type, *referencedType, Sql::SqlTypeEqualsMode::WithoutNullable))
                    throw semantic_sql_error("column '" + key.columns[i] + "' of a foreign key has another type than column '" + key.referenced[i] + "' of table '" +
                                             key.table + "' that it references");
                if ((key.onDelete == "set null" || key.onUpdate == "set null") && !type->nullable)
                    throw semantic_sql_error("column '" + key.columns[i] + "' is NOT NULL, so a foreign key cannot SET NULL");
            }
            if (key.name.empty()) {
                // as PostgreSQL names them, made unique
                std::string name = stmt->tableName;
                for (auto & column : key.columns) name += "_" + column;
                name += "_fkey";
                key.name = name;
                for (int n = 1; std::find(keyNames.begin(), keyNames.end(), key.name) != keyNames.end(); ++n) key.name = name + std::to_string(n);
            }
            if (std::find(keyNames.begin(), keyNames.end(), key.name) != keyNames.end())
                throw semantic_sql_error("constraint \"" + key.name + "\" already exists");
            keyNames.push_back(key.name);
        }

        // Table already exists?
        // For each columnspec
        // // name already exists?
        // // type exists?
    }

    void CreateTableAnalyser::constructTree() {
        CreateTableStatement *stmt = _context.parserResult.createTableStmt;
        if (stmt->ifNotExists && _context.db.hasTable(stmt->tableName)) {
            _context.joinedTree = nullptr;
            return;
        }
        auto & createdTable = _context.db.createTable(stmt->tableName);

        for (auto &columnSpec : stmt->columns) {
            // a column without NOT NULL (or PRIMARY KEY) takes NULL values
            createdTable.addColumn(columnSpec.name, toColumnType(columnSpec));
        }
        if (!stmt->primaryKey.empty()) {
            createdTable.setPrimaryKey(stmt->primaryKey, stmt->primaryKeyName);
            PrimaryKeys::create(createdTable);
        }
        for (auto & spec : stmt->foreignKeys) {
            auto key = std::make_unique<ForeignKeys::ForeignKey>();
            key->name = spec.name;
            key->childName = stmt->tableName;
            key->parentName = spec.table;
            key->child = &createdTable;
            key->parent = spec.table == stmt->tableName ? &createdTable : _context.db.getTables().at(spec.table).get();
            for (auto & column : spec.columns) key->columns.push_back(createdTable.getCI(column)->index);
            for (auto & column : spec.referenced) key->referenced.push_back(key->parent->getCI(column)->index);
            key->onDelete = ForeignKeys::parseAction(spec.onDelete);
            key->onUpdate = ForeignKeys::parseAction(spec.onUpdate);
            ForeignKeys::add(_context.db, std::move(key));
        }

        _context.joinedTree = nullptr;
    }

    /// The type without the suffix of an array type ("integer[]": "integer")
    static std::string elementTypeName(const std::string &type, bool &array) {
        array = type.size() > 2 && type.compare(type.size() - 2, 2, "[]") == 0;
        return array ? type.substr(0, type.size() - 2) : type;
    }

    bool isColumnType(const std::string &spelled) {
        static const std::vector<std::string> typeNames = {"bool","date","integer","int","longinteger","numeric","char","varchar","timestamp","text",
                // names of PostgreSQL
                "boolean","smallint","int2","int4","bigint","int8","decimal","float","float4","float8","real","double","bpchar","character"};
        if (spelled.compare(0, 6, "lambda") == 0) {
            Lambdas::parseType(spelled); // throws if it is none
            return true;
        }
        bool array;
        std::string type = elementTypeName(spelled, array);
        return std::find(typeNames.begin(), typeNames.end(), type) != typeNames.end();
    }

    Sql::SqlType toColumnType(const ColumnSpec &spec) {
        // the names of PostgreSQL map to the types of TardisDB; float, real and double (precision) are
        // double precision; a type with [] (or ARRAY) is an array of the type
        if (spec.type.compare(0, 6, "lambda") == 0) {
            Sql::SqlType type = Lambdas::parseType(spec.type);
            type.nullable = spec.nullable;
            return type;
        }
        ColumnSpec columnSpec = spec;
        bool array;
        columnSpec.type = elementTypeName(spec.type, array);
        if (array) {
            ColumnSpec element = columnSpec;
            element.nullable = false;
            return Sql::getArrayTy(toColumnType(element), spec.nullable);
        }
        static const std::map<std::string, std::string> aliases = {
                {"boolean", "bool"}, {"smallint", "integer"}, {"int2", "integer"}, {"int4", "integer"},
                {"bigint", "longinteger"}, {"int8", "longinteger"}, {"decimal", "numeric"}, {"bpchar", "char"},
                {"character", "char"}};
        if (aliases.count(columnSpec.type)) columnSpec.type = aliases.at(columnSpec.type);
        if (columnSpec.type == "char" && columnSpec.length == 0) columnSpec.length = 1; // char is char(1)
        Sql::SqlType sqlType;
        if (columnSpec.type == "float" || columnSpec.type == "float4" || columnSpec.type == "float8" ||
            columnSpec.type == "real" || columnSpec.type == "double") {
            return Sql::getDoubleTy(columnSpec.nullable);
        }
        if (columnSpec.type.compare("bool") == 0) {
            sqlType = Sql::getBoolTy(columnSpec.nullable);
        } else if (columnSpec.type.compare("date") == 0) {
            sqlType = Sql::getDateTy(columnSpec.nullable);
        } else if (columnSpec.type.compare("integer") == 0) {
            sqlType = Sql::getIntegerTy(columnSpec.nullable);
        } else if (columnSpec.type.compare("int") == 0) {
            sqlType = Sql::getIntegerTy(columnSpec.nullable);
        } else if (columnSpec.type.compare("longinteger") == 0) {
            sqlType = Sql::getLongIntegerTy(columnSpec.nullable);
        } else if (columnSpec.type.compare("numeric") == 0) {
            sqlType = Sql::getNumericTy(columnSpec.length,columnSpec.precision,columnSpec.nullable);
        } else if (columnSpec.type.compare("char") == 0) {
            sqlType = Sql::getCharTy(columnSpec.length, columnSpec.nullable);
        } else if (columnSpec.type.compare("varchar") == 0) {
            sqlType = Sql::getVarcharTy(columnSpec.length, columnSpec.nullable);
        } else if (columnSpec.type.compare("timestamp") == 0) {
            sqlType = Sql::getTimestampTy(columnSpec.nullable);
        } else if (columnSpec.type.compare("text") == 0) {
            sqlType = Sql::getTextTy(columnSpec.nullable);
        }
        return sqlType;
    }

}