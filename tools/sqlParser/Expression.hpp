#pragma once

#include <memory>
#include <string>
#include <vector>

namespace sqlExpressions {

struct Window;

/// An expression of the select list, of WHERE or of SET, as the parser reads it (shared by the parser's
/// and the semantic analyser's statements, whose layouts must match)
struct Node {
    enum class Kind : unsigned char {
        Column,     // table (binding, may be empty) and name
        Literal,    // value: a number, a string (quoted), true or false; NULL is Native::Sql::nullLiteral
        Array,      // ARRAY[children]: elements, or arrays (ARRAY[[1,2],[3,4]])
        Subscript,  // children[0], then per dimension an index or a Slice
        Slice,      // lower:upper; children: the bounds, each maybe an Omitted
        Omitted,    // an omitted bound of a slice
        Function,   // name (lower case) of a call with the children as arguments; count(*): no children, value "*"; mode() WITHIN GROUP (ORDER BY child): value "desc" if descending
        Operator,   // name: + - * / % ^ || @> <@ && << >> & | # = <> < <= > >= and or not neg ("is null", "is not null")
        Any,        // name: the comparison, value: "any" or "all"; children: the element and the array
        Row,        // ( a , b ): a row value
        Between,    // children: the value, the lower and the upper bound
        In,         // children: the value, then the items
        Cast,       // name: the type ("numeric", "integer[]"), value: its length and precision ("10,2"); children: the value
        Window,     // name (lower case) of a window function with the children as arguments (count(*): value "*"), over window
        Lambda,     // lambda(x, y)(body): children: the parameters (Columns), then the body; value: its type of a cast ("lambda(float8 -> float8)"), or empty
        Apply,      // a Lambda called: children: the Lambda, then the arguments
        Case,       // CASE WHEN condition THEN value ... [ELSE value] END: children: condition and value of each WHEN, then the value of ELSE, if any
        Placeholder, // _: an argument a call of a lambda leaves open
    } kind = Kind::Literal;
    std::string name;     // of a column, function or operator
    std::string table;    // the binding of a column; of a Function, its name as spelled if it may call a column or a parameter (t.f, or with capitals)
    std::string value;    // the text of a literal
    bool quoted = false;  // a string literal ('5' is a string, 5 a number)
    bool distinct = false; // of a Function: an aggregate of its DISTINCT values
    std::vector<Node> children;
    std::shared_ptr<Window> window; // of a Window
};

/// OVER ( [name] [PARTITION BY ...] [ORDER BY ...] [frame] ) or OVER name: the frame is mode, start and end
struct Window {
    std::string name;                    // a window of the WINDOW clause
    std::vector<Node> partition;
    std::vector<Node> order;
    std::vector<bool> descending, nullsFirst; // per key of ORDER BY
    std::string mode;                    // "rows", "range", "groups", or empty without a frame
    std::string start, end;              // "unbounded preceding", "preceding", "current row", "following" or "unbounded following"
    std::vector<Node> startOffset, endOffset; // the offset of a bound n PRECEDING or n FOLLOWING (one node)
};

using node_p_t = std::shared_ptr<Node>;

/// \returns The expression in SQL, with the parentheses its operators need, as SQLParser::parseExpression() reads it
std::string toSql(const Node & n);

/// The relation of a SELECT without FROM: a temporary table of one row (TemporaryTables), under a name
/// that no statement can spell
inline const std::string oneRowTable("\x01one");

/// The table of the numbers 1 to \p rows in its column rowNumber, which the rows of LATERAL ( VALUES ... ) join (as oneRowTable)
inline std::string rowsTable(size_t rows) { return "\x01rows" + std::to_string(rows); }
inline const std::string rowNumber("\x01row");

/// \returns Whether the table is one of those above
inline bool isInternalTable(const std::string & name) { return !name.empty() && name[0] == '\x01'; }

/// \returns Whether the function (lower case) is an aggregate
bool isAggregate(const std::string & name);

} // end namespace sqlExpressions
