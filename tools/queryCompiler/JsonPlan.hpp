// Plans read back from JSON: the plan of EXPLAIN (VERBOSE, FORMAT JSON) of a query as a logical plan that executes as it is

#pragma once

#include <memory>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "algebra/logical/operators.hpp"
#include "semanticAnalyser/AnalyzingContext.hpp"

namespace QueryCompiler {
namespace jsonplan {

/// A value of JSON; the fields of an object in their order
struct Value {
    enum class Kind { Null, Bool, Number, String, Array, Object } kind = Kind::Null;
    bool boolean = false;
    std::string text; // of a string, and of a number as written
    std::vector<Value> items;
    std::vector<std::pair<std::string, Value>> fields;

    /// \returns The field of an object, or nullptr
    const Value * find(const std::string & key) const;
};

/// \returns The value of the JSON text; throws std::runtime_error at a syntax error
Value parse(const std::string & text);

/// \returns The relations the plan scans, to latch them before it is built
std::vector<std::string> relations(const Value & document);

/// A query plan built from JSON, with what the statement applies to its rows
struct Plan {
    std::unique_ptr<Algebra::Logical::Operator> tree; // a Result at its root
    std::vector<std::string> columnNames;              // of the rows, before Sort drops its hidden columns
    std::vector<Sql::SqlType> columnTypes;
    bool sorted = false;
    std::vector<std::tuple<size_t, bool, bool>> sortKeys; // column, descending, NULLs first
    size_t visible = 0;                                   // the columns that remain after the sort
    bool limited = false;
    std::optional<uint64_t> count;                        // of Limit; none: all rows
    uint64_t offset = 0;
};

/// \returns The plan of an EXPLAIN (VERBOSE, FORMAT JSON) document of one query (or of its "Plan"), built in \p context, which records the branches it reads
Plan build(const Value & document, semanticalAnalysis::AnalyzingContext & context);

} // end namespace jsonplan
} // end namespace QueryCompiler
