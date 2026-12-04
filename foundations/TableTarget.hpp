// The rows of a query that compiled code appends to tables (the common table expressions of WITH), without values per row

#pragma once

#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

#include "foundations/Database.hpp"
#include "runtime/SqlTuple.hpp"
#include "sql/SqlType.hpp"

/// Tables that take each row of a query: a worker writes the columns into its row as Value::store() does (see TupleStream), collects the rows, and flush() appends them to temporary tables that only their branch reads, in place (no version entries)
struct TableTarget {
    /// \returns Whether rows of the column types can be appended: nullable columns of fixed size
    static bool supports(const std::vector<Sql::SqlType> & types);

    /// \p seen holds the rows appended before if no row may come twice (UNION without ALL)
    TableTarget(std::vector<Table *> tables, std::vector<Sql::SqlType> types, branch_id_t branch, std::unordered_set<std::string> * seen);

    /// \returns The row that the worker writes
    uint8_t * row(size_t worker) { return rowBuffers.data() + worker * rowSize; }

    /// Collects the row of the worker
    void collect(size_t worker);

    /// Writes the values of a tuple in the column types into the row of worker 0 and collects it
    void collect(const Native::Sql::SqlTuple & tuple);

    /// Appends the collected rows to each table, except those that \p seen holds; \returns The rows appended
    uint64_t flush();

    std::vector<Table *> tables;
    std::vector<Sql::SqlType> types;
    std::vector<size_t> offsets;          // of the columns in a row
    std::vector<size_t> nullOffsets;      // of the null indicator within a column
    size_t rowSize = 0;
    size_t workers = 1;
    std::vector<uint8_t> rowBuffers;      // a row per worker, written by the generated code
    std::vector<std::vector<uint8_t>> collected; // per worker
    branch_id_t branch;
    std::unordered_set<std::string> * seen;
    uint64_t rows = 0;                    // appended

    /// Called by the generated code
    static void collectRow(TableTarget * target, size_t worker);
};
