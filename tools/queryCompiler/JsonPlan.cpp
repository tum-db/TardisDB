#include "queryCompiler/JsonPlan.hpp"

#include <algorithm>
#include <cctype>
#include <functional>
#include <regex>
#include <stdexcept>
#include <unordered_map>

#include "semanticAnalyser/SemanticAnalyser.hpp"
#include "sqlParser/SQLParser.hpp"

namespace QueryCompiler {
namespace jsonplan {

namespace L = Algebra::Logical;
namespace LE = Algebra::Logical::Expressions;

[[noreturn]] static void fail(const std::string & what)
{
    throw std::runtime_error("JSON plan: " + what);
}

//-----------------------------------------------------------------------------
// JSON

const Value * Value::find(const std::string & key) const
{
    for (auto & [name, value] : fields) if (name == key) return &value;
    return nullptr;
}

namespace {

class Parser {
public:
    explicit Parser(const std::string & text) : _s(text) { }

    Value document()
    {
        Value v = value();
        space();
        if (_i != _s.size()) error("text after the end");
        return v;
    }

private:
    [[noreturn]] void error(const std::string & what) { fail(what + " at offset " + std::to_string(_i)); }

    void space() { while (_i < _s.size() && std::isspace(static_cast<unsigned char>(_s[_i]))) ++_i; }

    void expect(char c)
    {
        space();
        if (_i >= _s.size() || _s[_i] != c) error(std::string("expected '") + c + "'");
        ++_i;
    }

    bool word(const char * w)
    {
        const size_t n = std::char_traits<char>::length(w);
        if (_s.compare(_i, n, w) != 0) return false;
        _i += n;
        return true;
    }

    Value value()
    {
        space();
        if (_i >= _s.size()) error("unexpected end");
        Value v;
        const char c = _s[_i];
        if (c == '{') {
            v.kind = Value::Kind::Object;
            ++_i;
            space();
            if (_i < _s.size() && _s[_i] == '}') { ++_i; return v; }
            for (;;) {
                space();
                std::string key = string();
                expect(':');
                v.fields.emplace_back(std::move(key), value());
                space();
                if (_i < _s.size() && _s[_i] == ',') { ++_i; continue; }
                expect('}');
                return v;
            }
        }
        if (c == '[') {
            v.kind = Value::Kind::Array;
            ++_i;
            space();
            if (_i < _s.size() && _s[_i] == ']') { ++_i; return v; }
            for (;;) {
                v.items.push_back(value());
                space();
                if (_i < _s.size() && _s[_i] == ',') { ++_i; continue; }
                expect(']');
                return v;
            }
        }
        if (c == '"') {
            v.kind = Value::Kind::String;
            v.text = string();
            return v;
        }
        if (word("true")) { v.kind = Value::Kind::Bool; v.boolean = true; return v; }
        if (word("false")) { v.kind = Value::Kind::Bool; return v; }
        if (word("null")) return v;
        // a number: -? digits (. digits)? ([eE] [+-]? digits)?
        const size_t start = _i;
        if (_s[_i] == '-') ++_i;
        auto digits = [&]() {
            const size_t from = _i;
            while (_i < _s.size() && std::isdigit(static_cast<unsigned char>(_s[_i]))) ++_i;
            if (_i == from) error("expected a value");
        };
        digits();
        if (_i < _s.size() && _s[_i] == '.') { ++_i; digits(); }
        if (_i < _s.size() && (_s[_i] == 'e' || _s[_i] == 'E')) {
            ++_i;
            if (_i < _s.size() && (_s[_i] == '+' || _s[_i] == '-')) ++_i;
            digits();
        }
        v.kind = Value::Kind::Number;
        v.text = _s.substr(start, _i - start);
        return v;
    }

    unsigned hex4()
    {
        if (_i + 4 > _s.size()) error("a short \\u escape");
        unsigned code = 0;
        for (int k = 0; k < 4; ++k) {
            const char h = _s[_i++];
            code <<= 4;
            if (h >= '0' && h <= '9') code |= h - '0';
            else if (h >= 'a' && h <= 'f') code |= h - 'a' + 10;
            else if (h >= 'A' && h <= 'F') code |= h - 'A' + 10;
            else error("a \\u escape without four hexadecimal digits");
        }
        return code;
    }

    std::string string()
    {
        if (_i >= _s.size() || _s[_i] != '"') error("expected a string");
        ++_i;
        std::string out;
        for (;;) {
            if (_i >= _s.size()) error("a string without its end");
            const char c = _s[_i++];
            if (c == '"') return out;
            if (static_cast<unsigned char>(c) < 0x20) error("a control character in a string");
            if (c != '\\') {
                out += c;
                continue;
            }
            if (_i >= _s.size()) error("a string without its end");
            const char e = _s[_i++];
            switch (e) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u': {
                    unsigned code = hex4();
                    if (code >= 0xd800 && code < 0xdc00 && _s.compare(_i, 2, "\\u") == 0) {
                        _i += 2;
                        const unsigned low = hex4();
                        if (low < 0xdc00 || low >= 0xe000) error("a high surrogate without its low one");
                        code = 0x10000 + ((code - 0xd800) << 10) + (low - 0xdc00);
                    }
                    // as UTF-8
                    if (code < 0x80) {
                        out += static_cast<char>(code);
                    } else if (code < 0x800) {
                        out += static_cast<char>(0xc0 | (code >> 6));
                        out += static_cast<char>(0x80 | (code & 0x3f));
                    } else if (code < 0x10000) {
                        out += static_cast<char>(0xe0 | (code >> 12));
                        out += static_cast<char>(0x80 | ((code >> 6) & 0x3f));
                        out += static_cast<char>(0x80 | (code & 0x3f));
                    } else {
                        out += static_cast<char>(0xf0 | (code >> 18));
                        out += static_cast<char>(0x80 | ((code >> 12) & 0x3f));
                        out += static_cast<char>(0x80 | ((code >> 6) & 0x3f));
                        out += static_cast<char>(0x80 | (code & 0x3f));
                    }
                    break;
                }
                default: error(std::string("the escape \\") + e);
            }
        }
    }

    const std::string & _s;
    size_t _i = 0;
};

} // namespace

Value parse(const std::string & text)
{
    return Parser(text).document();
}

std::vector<std::string> relations(const Value & document)
{
    std::vector<std::string> out;
    std::function<void(const Value &)> visit = [&](const Value & v) {
        if (const Value * name = v.find("Relation Name")) {
            if (name->kind == Value::Kind::String) out.push_back(name->text);
        }
        for (auto & item : v.items) visit(item);
        for (auto & [key, field] : v.fields) visit(field);
    };
    visit(document);
    return out;
}

//-----------------------------------------------------------------------------
// plans

namespace {

using Scope = std::unordered_map<std::string, iu_p_t>; // the values an operator passes on, by their names

/// An operator built, with the names of what it passes on
struct Built {
    std::unique_ptr<L::Operator> op;
    Scope scope;
    std::vector<std::string> outputs;
};

std::string nodeType(const Value & node)
{
    const Value * type = node.find("Node Type");
    return (type != nullptr && type->kind == Value::Kind::String) ? type->text : "operator";
}

const Value & field(const Value & node, const char * key)
{
    const Value * v = node.find(key);
    if (v == nullptr) fail("the " + nodeType(node) + " has no \"" + key + "\"");
    return *v;
}

std::string text(const Value & node, const char * key)
{
    const Value & v = field(node, key);
    if (v.kind != Value::Kind::String) fail("\"" + std::string(key) + "\" of the " + nodeType(node) + " is no string");
    return v.text;
}

std::vector<std::string> texts(const Value & node, const char * key, bool required = true)
{
    const Value * v = node.find(key);
    if (v == nullptr) {
        if (!required) return {};
        if (std::string(key) == "Output") fail("the " + nodeType(node) + " has no \"Output\": write the plan with EXPLAIN (VERBOSE, FORMAT JSON)");
        fail("the " + nodeType(node) + " has no \"" + key + "\"");
    }
    if (v->kind != Value::Kind::Array) fail("\"" + std::string(key) + "\" of the " + nodeType(node) + " is no list");
    std::vector<std::string> out;
    for (auto & item : v->items) {
        if (item.kind != Value::Kind::String) fail("\"" + std::string(key) + "\" of the " + nodeType(node) + " holds no strings");
        out.push_back(item.text);
    }
    return out;
}

const std::vector<Value> & inputs(const Value & node, size_t count)
{
    const Value * plans = node.find("Plans");
    const size_t n = (plans != nullptr && plans->kind == Value::Kind::Array) ? plans->items.size() : 0;
    if (n != count) fail("the " + nodeType(node) + " has " + std::to_string(n) + " inputs instead of " + std::to_string(count));
    return plans->items;
}

bool isName(const std::string & s)
{
    static const std::regex name(R"(^[A-Za-z_][A-Za-z0-9_]*(\.[A-Za-z_][A-Za-z0-9_]*)?$)");
    return std::regex_match(s, name);
}

/// Splits "expression AS name" (the name not qualified)
std::pair<std::string, std::string> splitAs(const std::string & entry)
{
    const size_t at = entry.rfind(" AS ");
    if (at == std::string::npos || !isName(entry.substr(at + 4)) || entry.find('.', at + 4) != std::string::npos) {
        fail("\"" + entry + "\" is neither a name nor \"expression AS name\"");
    }
    return {entry.substr(0, at), entry.substr(at + 4)};
}

/// \returns The parts of \p text between the occurrences of \p separator outside parentheses and quotes
std::vector<std::string> splitTop(const std::string & text, const std::string & separator)
{
    std::vector<std::string> parts;
    int depth = 0;
    bool quoted = false;
    size_t start = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '\'') quoted = !quoted;
        if (quoted) continue;
        if (c == '(' || c == '[') ++depth;
        if (c == ')' || c == ']') --depth;
        if (depth == 0 && text.compare(i, separator.size(), separator) == 0) {
            parts.push_back(text.substr(start, i - start));
            i += separator.size() - 1;
            start = i + 1;
        }
    }
    parts.push_back(text.substr(start));
    return parts;
}

std::string unhex(const std::string & digits)
{
    auto value = [&](char h) -> int {
        if (h >= '0' && h <= '9') return h - '0';
        if (h >= 'a' && h <= 'f') return h - 'a' + 10;
        if (h >= 'A' && h <= 'F') return h - 'A' + 10;
        fail("the index key \"" + digits + "\" is not hexadecimal");
    };
    if (digits.size() % 2 != 0) fail("the index key \"" + digits + "\" has an odd number of digits");
    std::string out;
    for (size_t i = 0; i < digits.size(); i += 2) out += static_cast<char>(value(digits[i]) << 4 | value(digits[i + 1]));
    return out;
}

/// "name [ASC|DESC] [NULLS FIRST|LAST]": the name, whether descending and whether NULLs come first (by default, as in PostgreSQL, if descending)
std::tuple<std::string, bool, bool> orderKey(const std::string & key)
{
    std::string rest = key;
    bool descending = false, nullsFirst = false, nulls = false;
    auto ends = [&](const std::string & suffix) {
        if (rest.size() <= suffix.size() || rest.compare(rest.size() - suffix.size(), suffix.size(), suffix) != 0) return false;
        rest.resize(rest.size() - suffix.size());
        return true;
    };
    if (ends(" NULLS FIRST")) { nulls = true; nullsFirst = true; }
    else if (ends(" NULLS LAST")) { nulls = true; }
    if (ends(" DESC")) descending = true;
    else ends(" ASC");
    if (!nulls) nullsFirst = descending;
    if (!isName(rest)) fail("\"" + key + "\" is no key of an order");
    return {rest, descending, nullsFirst};
}

class Builder {
public:
    explicit Builder(semanticalAnalysis::AnalyzingContext & context) : _context(context) { }

    Built node(const Value & node)
    {
        const std::string type = nodeType(node);
        if (type == "Table Scan" || type == "Index Scan") return scan(node, type == "Index Scan");
        if (type == "Filter") return filter(node);
        if (type == "Map") return map(node);
        if (type == "Hash Join" || type == "Merge Join" || type == "Index Join") return join(node, type);
        if (type == "HashAggregate" || type == "Aggregate") return aggregation(node);
        if (type == "WindowAgg") return window(node);
        if (type == "Result") return result(node);
        if (type == "Queries") fail("a plan of several queries (WITH, set operations, subqueries) cannot be executed");
        if (type == "Sort" || type == "Limit") fail("a " + type + " is executed only at the top of the plan");
        fail("a " + type + " cannot be executed from a plan");
    }

private:
    static iu_p_t lookup(const Scope & scope, const std::string & name, const Value & node)
    {
        auto found = scope.find(name);
        if (found == scope.end()) fail("the input of the " + nodeType(node) + " has no value \"" + name + "\"");
        return found->second;
    }

    LE::exp_op_t analyse(const std::string & expression, const Scope & scope, bool condition)
    {
        sqlExpressions::Node tree;
        try {
            tree = tardisParser::SQLParser::parseExpression(expression);
        } catch (const std::exception & e) {
            fail("the expression \"" + expression + "\": " + e.what());
        }
        semanticalAnalysis::ExpressionAnalyser analyser([&scope](const std::string & table, const std::string & name) -> iu_p_t {
            auto found = scope.find(table.empty() ? name : table + "." + name);
            return found != scope.end() ? found->second : nullptr;
        });
        return condition ? analyser.analyseCondition(tree) : analyser.analyse(tree);
    }

    /// The names of the outputs that the input passes on
    Built passOn(std::unique_ptr<L::Operator> op, const Scope & input, const Value & node)
    {
        Built built;
        built.op = std::move(op);
        built.outputs = texts(node, "Output");
        for (auto & name : built.outputs) built.scope[name] = lookup(input, name, node);
        return built;
    }

    Built scan(const Value & node, bool indexed)
    {
        Database & db = _context.db;
        const std::string relation = text(node, "Relation Name"), branchName = text(node, "Branch");
        Table * table = db.getTable(relation);
        if (table == nullptr) fail("table \"" + relation + "\" does not exist");
        auto version = db._branchMapping.find(branchName);
        if (version == db._branchMapping.end()) fail("branch \"" + branchName + "\" does not exist");
        const branch_id_t branch = version->second;
        auto scan = std::make_unique<L::TableScan>(_context.iuFactory, *table, branch);
        std::unordered_map<ci_p_t, iu_p_t> columns;
        for (iu_p_t iu : scan->getProduced()) columns[iu->columnInformation] = iu;
        const Value * alias = node.find("Alias");
        const std::string prefix = alias != nullptr ? text(node, "Alias") + "." : "";
        Built built;
        built.outputs = texts(node, "Output");
        for (auto & name : built.outputs) {
            if (name.compare(0, prefix.size(), prefix) != 0) fail("the column \"" + name + "\" of the scan of " + relation + " lacks its alias");
            const std::string column = name.substr(prefix.size());
            ci_p_t ci = column == "tid" ? table->getTIDColumnInformation().get() : table->findColumn(column, branch);
            if (ci == nullptr) fail("table \"" + relation + "\" has no column \"" + column + "\" in branch " + branchName);
            built.scope[name] = columns.at(ci);
        }
        if (indexed) {
            const std::string name = text(node, "Index Name");
            const BranchIndex * index = nullptr;
            for (auto & i : table->_indexes) if (i->name == name && i->branch == branch) index = i.get();
            if (index == nullptr) fail("table \"" + relation + "\" has no index \"" + name + "\" in branch " + branchName);
            scan->setIndexProbe(index, unhex(text(node, "Index Key")));
        }
        _context.branchIds.insert(branch);
        built.op = std::move(scan);
        return built;
    }

    Built filter(const Value & node)
    {
        Built input = this->node(inputs(node, 1)[0]);
        LE::exp_op_t condition = analyse(text(node, "Filter"), input.scope, true);
        return passOn(std::make_unique<L::Select>(std::move(input.op), std::move(condition)), input.scope, node);
    }

    Built map(const Value & node)
    {
        Built input = this->node(inputs(node, 1)[0]);
        Built built;
        built.outputs = texts(node, "Output");
        Scope scope = input.scope; // an expression may read the values computed before it
        std::vector<L::Mapping> mappings;
        for (auto & entry : built.outputs) {
            if (isName(entry)) {
                built.scope[entry] = lookup(input.scope, entry, node);
                continue;
            }
            auto [expression, name] = splitAs(entry);
            LE::exp_op_t e = analyse(expression, scope, false);
            iu_p_t iu = _context.iuFactory.createIU(e->getType());
            mappings.push_back({iu, std::move(e)});
            scope[name] = built.scope[name] = iu;
        }
        // the names of the outputs, not "x AS y"
        for (auto & entry : built.outputs) if (!isName(entry)) entry = splitAs(entry).second;
        built.op = std::make_unique<L::Map>(std::move(input.op), std::move(mappings));
        return built;
    }

    Built join(const Value & node, const std::string & type)
    {
        const auto & plans = inputs(node, 2);
        Built first = this->node(plans[0]), second = this->node(plans[1]);
        const Value * joinType = node.find("Join Type");
        const std::string kind = joinType != nullptr ? text(node, "Join Type") : "Inner";
        if (kind != "Inner" && kind != "Left") fail("a join of the type \"" + kind + "\"");
        const bool outer = kind == "Left";
        if (outer && type != "Hash Join") fail("an outer join is a Hash Join");
        // the logical sides: of an outer join, the preserved side (the second input, which probes) and the null-extended one
        Built & left = outer ? second : first;
        Built & right = outer ? first : second;
        Scope both = left.scope;
        for (auto & [name, iu] : right.scope) {
            if (!both.emplace(name, iu).second) fail("both inputs of the " + type + " pass on \"" + name + "\"");
        }
        std::set<iu_p_t> leftValues, rightValues;
        for (auto & [name, iu] : left.scope) leftValues.insert(iu);
        for (auto & [name, iu] : right.scope) rightValues.insert(iu);
        auto within = [](const LE::Expression & e, const std::set<iu_p_t> & values) {
            for (iu_p_t iu : L::collectRequired(e)) if (values.count(iu) == 0) return false;
            return true;
        };
        L::join_expr_vec_t conditions;
        for (auto & part : splitTop(text(node, type == "Merge Join" ? "Merge Cond" : "Join Cond"), " AND ")) {
            LE::exp_op_t e = analyse(part, both, true);
            auto * comparison = dynamic_cast<LE::Comparison *>(e.get());
            if (comparison == nullptr || comparison->_mode != LE::ComparisonMode::eq) fail("the condition \"" + part + "\" of the " + type + " is no equality");
            if (!within(comparison->getLeftChild(), leftValues)) comparison->swapSides();
            if (!within(comparison->getLeftChild(), leftValues) || !within(comparison->getRightChild(), rightValues)) {
                fail("the equality \"" + part + "\" of the " + type + " does not compare its two inputs");
            }
            conditions.push_back(std::move(e));
        }
        const L::Join::Method method = outer ? L::Join::Method::Hash : type == "Hash Join" ? L::Join::Method::BuildLeft :
                                       type == "Merge Join" ? L::Join::Method::Merge : L::Join::Method::Index;
        auto op = std::make_unique<L::Join>(std::move(left.op), std::move(right.op), std::move(conditions), method);
        if (method == L::Join::Method::Index) op->_index = text(node, "Index Name");
        Built built;
        built.outputs = texts(node, "Output");
        for (auto & name : built.outputs) {
            iu_p_t iu = lookup(both, name, node);
            if (outer && rightValues.count(iu) > 0) {
                iu_p_t extended = _context.iuFactory.createIU(Sql::toNullableTy(iu->sqlType));
                op->_nullExtended.emplace_back(iu, extended);
                iu = extended;
            }
            built.scope[name] = iu;
        }
        if (outer && op->_nullExtended.empty()) {
            // an outer join is one with null-extended attributes, even if none is used above it
            iu_p_t iu = *rightValues.begin();
            op->_nullExtended.emplace_back(iu, _context.iuFactory.createIU(Sql::toNullableTy(iu->sqlType)));
        }
        built.op = std::move(op);
        return built;
    }

    Built aggregation(const Value & node)
    {
        using Function = L::Aggregation::Function;
        Built input = this->node(inputs(node, 1)[0]);
        Built built;
        std::vector<L::Aggregation::Key> keys;
        for (auto & name : texts(node, "Group Key", false)) {
            iu_p_t iu = lookup(input.scope, name, node);
            keys.push_back({iu, _context.iuFactory.createIU(iu->sqlType)});
            built.scope[name] = keys.back().output;
        }
        static const std::regex aggregate(R"(^([a-z_]+)\((DISTINCT )?(.*?)( DESC)?\) AS ([A-Za-z_][A-Za-z0-9_]*)$)");
        static const std::unordered_map<std::string, Function> functions = {{"count", Function::Count}, {"sum", Function::Sum}, {"avg", Function::Avg},
                                                                           {"min", Function::Min}, {"max", Function::Max}, {"array_agg", Function::ArrayAgg}, {"mode", Function::Mode}};
        std::vector<L::Aggregation::Aggregate> aggregates;
        for (auto & entry : texts(node, "Aggregates")) {
            std::smatch match;
            if (!std::regex_match(entry, match, aggregate) || functions.count(match[1]) == 0) {
                fail("the aggregate \"" + entry + "\" is not of the form f(x) AS name: write the plan with EXPLAIN (VERBOSE, FORMAT JSON)");
            }
            const bool star = match[3] == "*", distinct = match[2].matched, descending = match[4].matched;
            if (star && match[1] != "count") fail("the aggregate \"" + entry + "\" takes no *");
            const Function function = star ? Function::CountAll : functions.at(match[1]);
            iu_p_t argument = star ? nullptr : lookup(input.scope, match[3], node);
            Sql::SqlType result;
            if (distinct && (star || argument->sqlType.typeID == Sql::SqlType::TypeID::ArrayID)) fail("the aggregate \"" + entry + "\" takes no DISTINCT");
            if (!L::Aggregation::aggregateType(function, star ? Sql::getIntegerTy() : Sql::toNotNullableTy(argument->sqlType), result)) {
                fail("the aggregate \"" + entry + "\" does not take its argument");
            }
            aggregates.push_back({function, argument, _context.iuFactory.createIU(result), distinct, descending});
            built.scope[match[5]] = aggregates.back().output;
        }
        built.outputs = texts(node, "Output");
        for (auto & name : built.outputs) lookup(built.scope, name, node);
        built.op = std::make_unique<L::Aggregation>(std::move(input.op), std::move(keys), std::move(aggregates));
        return built;
    }

    Built window(const Value & node)
    {
        using W = L::Window;
        using F = W::Function;
        Built input = this->node(inputs(node, 1)[0]);
        std::vector<iu_p_t> partition;
        for (auto & name : texts(node, "Partition Key", false)) partition.push_back(lookup(input.scope, name, node));
        std::vector<W::OrderKey> order;
        for (auto & key : texts(node, "Order Key", false)) {
            auto [name, descending, nullsFirst] = orderKey(key);
            W::OrderKey k;
            k.input = lookup(input.scope, name, node);
            k.descending = descending;
            k.nullsFirst = nullsFirst;
            order.push_back(k);
        }
        static const std::regex function(R"(^([a-z_]+)\(([^)]*)\)(?: (ROWS|RANGE|GROUPS) BETWEEN (.+) AND (.+))?$)");
        static const std::unordered_map<std::string, F> functions = {{"row_number", F::RowNumber}, {"rank", F::Rank}, {"dense_rank", F::DenseRank},
            {"percent_rank", F::PercentRank}, {"cume_dist", F::CumeDist}, {"ntile", F::Ntile}, {"lag", F::Lag}, {"lead", F::Lead},
            {"first_value", F::FirstValue}, {"last_value", F::LastValue}, {"nth_value", F::NthValue}, {"count", F::Count}, {"sum", F::Sum},
            {"avg", F::Avg}, {"min", F::Min}, {"max", F::Max}};
        auto bound = [&](const std::string & spelled) {
            W::Bound b;
            if (spelled == "UNBOUNDED PRECEDING") b.kind = W::BoundKind::UnboundedPreceding;
            else if (spelled == "CURRENT ROW") b.kind = W::BoundKind::CurrentRow;
            else if (spelled == "UNBOUNDED FOLLOWING") b.kind = W::BoundKind::UnboundedFollowing;
            else {
                const size_t space = spelled.rfind(' ');
                const std::string direction = space == std::string::npos ? "" : spelled.substr(space + 1);
                if (direction != "PRECEDING" && direction != "FOLLOWING") fail("the bound \"" + spelled + "\" of a frame");
                b.kind = direction == "PRECEDING" ? W::BoundKind::Preceding : W::BoundKind::Following;
                b.offset = lookup(input.scope, spelled.substr(0, space), node);
            }
            return b;
        };
        Built built;
        std::vector<W::Call> calls;
        for (auto & entry : texts(node, "Functions")) {
            auto [spelled, name] = splitAs(entry);
            std::smatch match;
            if (!std::regex_match(spelled, match, function) || functions.count(match[1]) == 0) fail("the window function \"" + entry + "\"");
            W::Call call;
            call.function = functions.at(match[1]);
            const std::string arguments = match[2];
            if (arguments == "*") {
                if (call.function != F::Count) fail("the window function \"" + entry + "\" takes no *");
                call.function = F::CountAll;
            } else if (!arguments.empty()) {
                for (auto & argument : splitTop(arguments, ", ")) call.arguments.push_back(lookup(input.scope, argument, node));
            }
            if (match[3].matched) {
                call.mode = match[3] == "ROWS" ? W::Mode::Rows : match[3] == "GROUPS" ? W::Mode::Groups : W::Mode::Range;
                call.start = bound(match[4]);
                call.end = bound(match[5]);
            }
            // the types of WindowAnalyser
            Sql::SqlType result;
            using AF = L::Aggregation::Function;
            auto need = [&](size_t low, size_t high) {
                if (call.arguments.size() < low || call.arguments.size() > high) fail("the window function \"" + entry + "\" has the wrong number of arguments");
            };
            switch (call.function) {
                case F::RowNumber: case F::Rank: case F::DenseRank: need(0, 0); result = Sql::getLongIntegerTy(); break;
                case F::PercentRank: case F::CumeDist: need(0, 0); result = Sql::getDoubleTy(); break;
                case F::Ntile: need(1, 1); result = Sql::getIntegerTy(true); break;
                case F::Lag: case F::Lead: need(1, 3); result = Sql::toNullableTy(call.arguments[0]->sqlType); break;
                case F::FirstValue: case F::LastValue: need(1, 1); result = Sql::toNullableTy(call.arguments[0]->sqlType); break;
                case F::NthValue: need(2, 2); result = Sql::toNullableTy(call.arguments[0]->sqlType); break;
                default: {
                    static const std::unordered_map<int, AF> same = {{static_cast<int>(F::CountAll), AF::CountAll}, {static_cast<int>(F::Count), AF::Count},
                        {static_cast<int>(F::Sum), AF::Sum}, {static_cast<int>(F::Avg), AF::Avg}, {static_cast<int>(F::Min), AF::Min}, {static_cast<int>(F::Max), AF::Max}};
                    const bool star = call.function == F::CountAll;
                    need(star ? 0 : 1, star ? 0 : 1);
                    const Sql::SqlType type = star ? Sql::getIntegerTy() : Sql::toNotNullableTy(call.arguments[0]->sqlType);
                    if (!L::Aggregation::aggregateType(same.at(static_cast<int>(call.function)), type, result)) fail("the window function \"" + entry + "\" does not take its argument");
                }
            }
            call.output = _context.iuFactory.createIU(result);
            built.scope[name] = call.output;
            calls.push_back(std::move(call));
        }
        built.outputs = texts(node, "Output");
        for (auto & name : built.outputs) {
            if (built.scope.count(name) == 0) built.scope[name] = lookup(input.scope, name, node);
        }
        built.op = std::make_unique<W>(std::move(input.op), std::move(partition), std::move(order), std::move(calls));
        return built;
    }

    Built result(const Value & node)
    {
        Built input = this->node(inputs(node, 1)[0]);
        Built built;
        built.outputs = texts(node, "Output");
        std::vector<iu_p_t> selection;
        for (auto & name : built.outputs) selection.push_back(lookup(input.scope, name, node));
        built.op = std::make_unique<L::Result>(std::move(input.op), selection);
        return built;
    }

    semanticalAnalysis::AnalyzingContext & _context;
};

} // namespace

Plan build(const Value & document, semanticalAnalysis::AnalyzingContext & context)
{
    const Value * node = &document;
    if (node->kind == Value::Kind::Array) {
        if (node->items.size() != 1) fail("the document holds " + std::to_string(node->items.size()) + " plans instead of one");
        node = &node->items[0];
    }
    if (node->kind != Value::Kind::Object) fail("the document is no object");
    if (const Value * plan = node->find("Plan")) node = plan;
    if (node->kind != Value::Kind::Object) fail("the plan is no object");

    // Limit and Sort, which the statement applies to the rows of the query, above its Result
    const Value * limit = nullptr, * sort = nullptr;
    if (nodeType(*node) == "Limit") {
        limit = node;
        node = &inputs(*node, 1)[0];
    }
    if (nodeType(*node) == "Sort") {
        sort = node;
        node = &inputs(*node, 1)[0];
    }
    if (nodeType(*node) != "Result") fail("the plan does not end with a Result, but with a " + nodeType(*node));

    Builder builder(context);
    Built built = builder.node(*node);
    Plan plan;
    auto & selection = static_cast<L::Result &>(*built.op).selection;
    for (iu_p_t iu : selection) plan.columnTypes.push_back(iu->sqlType);
    plan.columnNames = texts(*node, "Columns", false);
    if (plan.columnNames.size() != built.outputs.size()) plan.columnNames = built.outputs;
    plan.visible = built.outputs.size();
    if (sort != nullptr) {
        plan.sorted = true;
        for (auto & key : texts(*sort, "Sort Key")) {
            auto [name, descending, nullsFirst] = orderKey(key);
            auto found = std::find(built.outputs.begin(), built.outputs.end(), name);
            if (found == built.outputs.end()) fail("the sort key \"" + name + "\" is no column of the Result");
            plan.sortKeys.emplace_back(found - built.outputs.begin(), descending, nullsFirst);
        }
        plan.visible = texts(*sort, "Output").size();
        if (plan.visible > built.outputs.size()) fail("the Sort passes on more columns than its input");
    }
    if (limit != nullptr) {
        plan.limited = true;
        auto number = [&](const char * key) -> std::optional<uint64_t> {
            const Value * v = limit->find(key);
            if (v == nullptr || v->kind == Value::Kind::Null) return std::nullopt;
            if (v->kind != Value::Kind::Number || v->text.find_first_not_of("0123456789") != std::string::npos) fail(std::string("\"") + key + "\" of the Limit is no count");
            return std::stoull(v->text);
        };
        plan.count = number("Count");
        plan.offset = number("Offset").value_or(0);
    }
    plan.tree = std::move(built.op);
    return plan;
}

} // end namespace jsonplan
} // end namespace QueryCompiler
