// The text of parsed expressions

#include "sqlParser/Expression.hpp"

#include <algorithm>
#include <stdexcept>

#include "runtime/SqlValues.hpp"

namespace sqlExpressions {

using Kind = Node::Kind;

namespace {

/// The precedences of ExpressionParser, from the loosest
enum Precedence { Or = 1, And, Not, Comparison, Other, Additive, Multiplicative, Power, Unary, Primary };

std::string print(const Node & n, int outer);

std::string join(const std::vector<Node> & nodes, size_t from = 0)
{
    std::string out;
    for (size_t i = from; i < nodes.size(); ++i) out += (i > from ? ", " : "") + print(nodes[i], Or);
    return out;
}

std::string quoted(const std::string & text)
{
    std::string out = "'";
    for (char c : text) out += c == '\'' ? std::string("''") : std::string(1, c);
    return out + "'";
}

/// \returns The name as an identifier, in double quotes if it needs them
std::string identifier(const std::string & name)
{
    const bool plain = name == "*" || (!name.empty() && !std::isdigit(static_cast<unsigned char>(name[0])) && name[0] != '_' &&
                       std::all_of(name.begin(), name.end(), [](unsigned char c) { return std::isalnum(c) || c == '_' || c < 0x20; }));
    if (plain) return name;
    std::string out = "\"";
    for (char c : name) out += c == '"' ? std::string("\"\"") : std::string(1, c);
    return out + "\"";
}

std::string upper(std::string text)
{
    std::transform(text.begin(), text.end(), text.begin(), ::toupper);
    return text;
}

int binaryPrecedence(const std::string & op)
{
    if (op == "or") return Or;
    if (op == "and") return And;
    if (op == "=" || op == "<>" || op == "<" || op == "<=" || op == ">" || op == ">=") return Comparison;
    if (op == "+" || op == "-") return Additive;
    if (op == "*" || op == "/" || op == "%") return Multiplicative;
    return op == "^" ? Power : Other;
}

std::string lambda(const Node & n)
{
    std::string out = "lambda(";
    for (size_t i = 0; i + 1 < n.children.size(); ++i) out += (i ? ", " : "") + n.children[i].name;
    return out + ")(" + print(n.children.back(), Or) + ")";
}

/// \returns The text of the expression and its precedence
std::pair<std::string, int> text(const Node & n)
{
    const auto & c = n.children;
    switch (n.kind) {
        case Kind::Column: return {n.table.empty() ? identifier(n.name) : identifier(n.table) + "." + identifier(n.name), Primary};
        case Kind::Literal:
            if (n.value == Native::Sql::nullLiteral) return {"NULL", Primary};
            if (n.quoted) return {quoted(n.value), Primary};
            return {n.value, !n.value.empty() && n.value[0] == '-' ? Unary : Primary};
        case Kind::Array: return {"ARRAY[" + join(c) + "]", Primary};
        case Kind::Subscript: {
            std::string out = print(c[0], Primary);
            for (size_t i = 1; i < c.size(); ++i) {
                if (c[i].kind != Kind::Slice) { out += "[" + print(c[i], Or) + "]"; continue; }
                auto bound = [](const Node & b) { return b.kind == Kind::Omitted ? std::string() : print(b, Or); };
                out += "[" + bound(c[i].children[0]) + ":" + bound(c[i].children[1]) + "]";
            }
            return {out, Primary};
        }
        case Kind::Function:
            if (n.name == "mode" && c.size() == 1) return {"mode() WITHIN GROUP (ORDER BY " + print(c[0], Or) + (n.value == "desc" ? " DESC)" : ")"), Primary};
            return {(n.table.empty() ? n.name : n.table) + "(" + (n.value == "*" ? std::string("*") : (n.distinct ? "DISTINCT " : "") + join(c)) + ")", Primary};
        case Kind::Case: {
            std::string out = "CASE";
            for (size_t i = 0; i + 1 < c.size(); i += 2) out += " WHEN " + print(c[i], Or) + " THEN " + print(c[i + 1], Or);
            if (c.size() % 2 == 1) out += " ELSE " + print(c.back(), Or);
            return {out + " END", Primary};
        }
        case Kind::Operator: {
            if (c.size() == 1) {
                if (n.name == "is null" || n.name == "is not null") return {print(c[0], Other) + " " + upper(n.name), Comparison};
                if (n.name == "not") return {"NOT " + print(c[0], Not), Not};
                if (n.name == "@") return {"@ " + print(c[0], Other), Other};
                std::string operand = print(c[0], Unary);
                if (operand[0] == '-') operand = "(" + operand + ")"; // -- begins a comment
                return {"-" + operand, Unary};
            }
            const int p = binaryPrecedence(n.name);
            return {print(c[0], p) + " " + upper(n.name) + " " + print(c[1], p + 1), p};
        }
        case Kind::Any: return {print(c[0], Other) + " " + n.name + " " + upper(n.value) + " (" + print(c[1], Or) + ")", Comparison};
        case Kind::Row: return {"(" + join(c) + ")", Primary};
        case Kind::Between: return {print(c[0], Other) + " BETWEEN " + print(c[1], Other) + " AND " + print(c[2], Other), Comparison};
        case Kind::In: return {print(c[0], Other) + " IN (" + join(c, 1) + ")", Comparison};
        case Kind::Cast: {
            std::string type = n.name;
            if (!n.value.empty()) type.insert(std::min(type.find('['), type.size()), "(" + n.value + ")");
            return {(c[0].kind == Kind::Literal ? text(c[0]).first : print(c[0], Primary)) + "::" + type, Primary};
        }
        case Kind::Lambda: return {n.value.empty() ? lambda(n) : "CAST(" + lambda(n) + " AS " + n.value + ")", Primary};
        case Kind::Apply: return {"(" + print(c[0], Or) + ")(" + join(c, 1) + ")", Primary};
        case Kind::Placeholder: return {"_", Primary};
        case Kind::Slice:
        case Kind::Omitted:
        case Kind::Window: break;
    }
    throw std::runtime_error("cannot write the expression in SQL");
}

std::string print(const Node & n, int outer)
{
    auto [out, precedence] = text(n);
    return precedence < outer ? "(" + out + ")" : out;
}

} // namespace

std::string toSql(const Node & n) { return print(n, Or); }

bool isAggregate(const std::string & name)
{
    return name == "count" || name == "sum" || name == "avg" || name == "min" || name == "max" || name == "array_agg" || name == "mode";
}

} // end namespace sqlExpressions
