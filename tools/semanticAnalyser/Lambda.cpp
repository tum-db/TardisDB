#include "semanticAnalyser/Lambda.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <deque>
#include <functional>
#include <set>
#include <shared_mutex>
#include <thread>
#include <unordered_map>

#include "codegen/LLVMCompat.hpp"
#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/ExecutionEngine/ExecutionEngine.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Linker/Linker.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Transforms/IPO.h>
#include <llvm/Transforms/IPO/AlwaysInliner.h>
#include <llvm/Transforms/InstCombine/InstCombine.h>
#include <llvm/Transforms/Scalar.h>
#include <llvm/Transforms/Scalar/GVN.h>
#include <llvm/Transforms/Utils.h>

#include "algebra/physical/expressions.hpp"
#include "algebra/translation.hpp"
#include "foundations/Parallel.hpp"
#include "foundations/exceptions.hpp"
#include "runtime/SqlValues.hpp"
#include "semanticAnalyser/SemanticAnalyser.hpp"
#include "sqlParser/SQLParser.hpp"

namespace Lambdas {

using Sql::SqlType;
using sqlExpressions::Node;
using Kind = Node::Kind;
using TypeID = SqlType::TypeID;
using semanticalAnalysis::semantic_sql_error;

//-----------------------------------------------------------------------------
// signatures

namespace {

/// The signatures by their ids, from 1
struct Signatures {
    std::shared_mutex latch;
    std::deque<Signature> entries; // their addresses are stable
    std::map<std::string, uint32_t> ids;
};

Signatures & signatures()
{
    static auto * instance = new Signatures();
    return *instance;
}

std::string trimmed(const std::string & text)
{
    const size_t first = text.find_first_not_of(" \t\r\n"), last = text.find_last_not_of(" \t\r\n");
    return first == std::string::npos ? std::string() : text.substr(first, last - first + 1);
}

/// type , ... -> type (the text between the parentheses of a signature)
class SignatureParser {
public:
    explicit SignatureParser(const std::string & text) : _text(text) { }

    SqlType parse()
    {
        SqlType type = signature(_text.size());
        if (_at != _text.size()) fail();
        return type;
    }

private:
    const std::string & _text;
    size_t _at = 0;

    [[noreturn]] void fail() const
    {
        throw semantic_sql_error("invalid types of a lambda: (" + _text + "), expected as in (float8, (float8 -> float8) -> float8)");
    }

    void skipSpace() { while (_at < _text.size() && std::isspace(static_cast<unsigned char>(_text[_at]))) ++_at; }

    bool accept(const char * token)
    {
        skipSpace();
        if (_text.compare(_at, std::strlen(token), token) != 0) return false;
        _at += std::strlen(token);
        return true;
    }

    SqlType signature(size_t end)
    {
        std::vector<SqlType> parameters;
        if (!accept("->")) {
            for (;;) {
                parameters.push_back(type());
                if (accept(",")) continue;
                if (accept("->")) break;
                fail();
            }
        }
        SqlType result = type();
        skipSpace();
        return lambdaType(parameters, result);
    }

    SqlType type()
    {
        skipSpace();
        const bool word = _text.compare(_at, 6, "lambda") == 0 && _text.find_first_not_of(" ", _at + 6) < _text.size() &&
                          _text[_text.find_first_not_of(" ", _at + 6)] == '(';
        if (word) _at = _text.find('(', _at);
        if (accept("(")) {
            SqlType type = signature(_text.size());
            if (!accept(")")) fail();
            return type;
        }
        // a type of a column, up to a comma, an arrow or a closing parenthesis outside its own parentheses
        const size_t begin = _at;
        for (size_t depth = 0; _at < _text.size(); ++_at) {
            const char c = _text[_at];
            if (c == '(') ++depth;
            else if (depth == 0 && (c == ',' || c == ')' || _text.compare(_at, 2, "->") == 0)) break;
            else if (c == ')') --depth;
        }
        return parseType(_text.substr(begin, _at - begin));
    }
};

} // namespace

std::string typeText(SqlType type)
{
    switch (type.typeID) {
        case TypeID::IntegerID: return "int4";
        case TypeID::LongIntegerID: return "int8";
        case TypeID::DoubleID: return "float8";
        case TypeID::BoolID: return "bool";
        case TypeID::ArrayID: return typeText(Sql::getElementTy(type)) + "[]";
        default: return Sql::Casts::typeName(type);
    }
}

SqlType parseType(const std::string & spelled)
{
    std::string text = trimmed(spelled);
    if (text.compare(0, 6, "lambda") == 0) {
        const size_t open = text.find_first_not_of(' ', 6);
        if (open == std::string::npos || text[open] != '(' || text.back() != ')') throw semantic_sql_error("the type lambda takes the types of its parameters and of its result, as in lambda(float8 -> float8)");
        return SignatureParser(text.substr(open + 1, text.size() - open - 2)).parse();
    }
    semanticalAnalysis::ColumnSpec spec;
    spec.nullable = false;
    spec.length = spec.precision = 0;
    const size_t open = text.find('('), close = text.find(')');
    if (open != std::string::npos && close != std::string::npos && open < close) {
        const std::string numbers = text.substr(open + 1, close - open - 1);
        try {
            spec.length = std::stoul(numbers);
            const size_t comma = numbers.find(',');
            if (comma != std::string::npos) spec.precision = std::stoul(numbers.substr(comma + 1));
        } catch (const std::exception &) {
            throw semantic_sql_error("type '" + text + "' does not exist");
        }
        text = trimmed(text.substr(0, open)) + trimmed(text.substr(close + 1));
    }
    if (text.compare(0, 16, "double precision") == 0) text = "float8" + trimmed(text.substr(16));
    if (text.compare(0, 17, "character varying") == 0) text = "text" + trimmed(text.substr(17));
    if (!semanticalAnalysis::isColumnType(text)) throw semantic_sql_error("type '" + text + "' does not exist");
    SqlType type = semanticalAnalysis::toColumnType(spec.length == 0 && (text == "numeric" || text == "decimal") ?
                                                    [&] { spec.type = text; spec.length = 18; spec.precision = 6; return spec; }() :
                                                    [&] { spec.type = text; return spec; }());
    // strings of any length
    if (type.typeID == TypeID::CharID || type.typeID == TypeID::VarcharID) return Sql::getTextTy();
    return type;
}

SqlType lambdaType(const std::vector<SqlType> & parameters, SqlType result)
{
    Signature signature;
    auto nested = [](SqlType type) {
        const std::string text = typeText(type);
        return type.typeID == TypeID::LambdaID ? text.substr(6) : text; // (float8 -> float8)
    };
    signature.text = "lambda(";
    for (SqlType type : parameters) {
        signature.text += (signature.parameters.empty() ? "" : ", ") + nested(type);
        signature.parameters.push_back(Sql::toNotNullableTy(type));
        signature.higherOrder = signature.higherOrder || type.typeID == TypeID::LambdaID;
    }
    signature.result = Sql::toNotNullableTy(result);
    signature.text += " -> " + nested(result) + ")";

    Signatures & all = signatures();
    std::unique_lock<std::shared_mutex> lock(all.latch);
    auto [entry, added] = all.ids.emplace(signature.text, static_cast<uint32_t>(all.entries.size() + 1));
    if (added) all.entries.push_back(std::move(signature));
    return Sql::getLambdaTy(entry->second);
}

const Signature & signature(SqlType type)
{
    Signatures & all = signatures();
    std::shared_lock<std::shared_mutex> lock(all.latch);
    if (type.typeID != TypeID::LambdaID || type.length == 0 || type.length > all.entries.size()) throw std::logic_error("a lambda without a signature");
    return all.entries[type.length - 1];
}

//-----------------------------------------------------------------------------
// the types of expressions over the parameters

namespace {

/// Parameters as attributes, inside those of another scope
class Scope {
public:
    explicit Scope(const Scope * outer = nullptr) : _outer(outer) { }

    iu_p_t add(const std::string & name, SqlType type)
    {
        auto iu = std::make_unique<InformationUnit>();
        iu->iuType = InformationUnit::Type::ValueRef;
        iu->sqlType = type;
        iu->columnInformation = nullptr;
        iu->scanUID = 0;
        _ius.push_back(std::move(iu));
        _names[name] = _ius.back().get();
        return _ius.back().get();
    }

    iu_p_t find(const std::string & name) const
    {
        auto found = _names.find(name);
        if (found != _names.end()) return found->second;
        return _outer == nullptr ? nullptr : _outer->find(name);
    }

    semanticalAnalysis::ExpressionAnalyser analyser() const
    {
        return semanticalAnalysis::ExpressionAnalyser([this](const std::string & table, const std::string & name) { return table.empty() ? find(name) : nullptr; }, true);
    }

private:
    const Scope * _outer;
    std::vector<std::unique_ptr<InformationUnit>> _ius;
    std::map<std::string, iu_p_t> _names;
};

/// \returns The body in the type of the result
Algebra::Logical::Expressions::exp_op_t analyseBody(const Scope & scope, const Node & body, SqlType result)
{
    return scope.analyser().analyseValue(body, result, "the result of the lambda");
}

/// \returns The name a call has: as spelled, or in lower case
const std::string & calledName(const Node & function) { return function.table.empty() ? function.name : function.table; }

bool isConstant(const Node & n) { return n.kind == Kind::Literal || (n.kind == Kind::Cast && n.children[0].kind == Kind::Literal); }

bool hasPlaceholder(const Node & n)
{
    return std::any_of(n.children.begin(), n.children.end(), [](const Node & c) { return c.kind == Kind::Placeholder; });
}

Node column(const std::string & name)
{
    Node n;
    n.kind = Kind::Column;
    n.name = name;
    return n;
}

Node castTo(Node value, SqlType type)
{
    Node cast;
    cast.kind = Kind::Cast;
    cast.name = typeText(type);
    const size_t open = cast.name.find('('), close = cast.name.find(')');
    if (type.typeID == TypeID::LambdaID) {
        if (value.kind == Kind::Lambda) {
            value.value = cast.name;
            return value;
        }
    } else if (open != std::string::npos) {
        cast.value = cast.name.substr(open + 1, close - open - 1);
        cast.name = cast.name.substr(0, open) + cast.name.substr(close + 1);
    }
    cast.children.push_back(std::move(value));
    return cast;
}

Node lambdaNode(const std::vector<std::string> & parameters, Node body, const std::string & type)
{
    Node n;
    n.kind = Kind::Lambda;
    for (auto & p : parameters) n.children.push_back(column(p));
    n.children.push_back(std::move(body));
    n.value = type;
    return n;
}

size_t occurrences(const Node & n, const std::string & name)
{
    if (n.kind == Kind::Column) return n.table.empty() && n.name == name ? 1 : 0;
    if (n.kind == Kind::Lambda) return 0; // closed
    size_t count = 0;
    for (auto & c : n.children) count += occurrences(c, name);
    return count;
}

} // namespace

//-----------------------------------------------------------------------------
// reduction

namespace {

/// Replaces calls of lambdas that are known by their bodies. Names of the bodies cannot capture those of the arguments: parameters are either replaced or renamed
class Reducer {
public:
    /// The body of a call of the lambda (a Lambda with its type), or, if it leaves arguments open, the lambda of these; \p cast: in the type of its result
    Node call(const Node & lambda, std::vector<Node> arguments, bool cast = true)
    {
        const Signature & types = signature(parseType(lambda.value));
        const size_t n = types.parameters.size();
        if (arguments.size() != n || lambda.children.size() != n + 1) throw std::logic_error("a lambda is called with another number of arguments");
        if (std::any_of(arguments.begin(), arguments.end(), [](const Node & a) { return a.kind == Kind::Placeholder; })) {
            std::vector<std::string> names;
            std::vector<SqlType> open;
            for (size_t i = 0; i < n; ++i) {
                if (arguments[i].kind != Kind::Placeholder) continue;
                names.push_back(fresh(lambda.children[i].name, types.parameters[i]));
                open.push_back(types.parameters[i]);
                arguments[i] = column(names.back());
            }
            Node body = call(lambda, std::move(arguments), cast);
            return lambdaNode(names, std::move(body), typeText(lambdaType(open, types.result)));
        }

        environment_t environment;
        bool once = true; // no argument is computed more than once
        for (size_t i = 0; i < n; ++i) {
            const std::string & name = lambda.children[i].name;
            Node & argument = arguments[i];
            if (types.parameters[i].typeID == TypeID::LambdaID) {
                environment[name] = function(std::move(argument), types.parameters[i]);
                continue;
            }
            argument = typed(std::move(argument), types.parameters[i]);
            if (argument.kind != Kind::Column && !isConstant(argument) && occurrences(lambda.children.back(), name) > 1) once = false;
            environment[name] = argument;
        }
        const Node result = cast ? inResultType(lambda, types) : lambda.children.back();
        if (once) return substitute(result, environment);

        // the arguments stay: (lambda(x, ...)(body))(argument, ...), of all values it reads
        std::vector<std::string> names;
        std::vector<SqlType> read;
        std::vector<Node> values;
        for (size_t i = 0; i < n; ++i) {
            if (types.parameters[i].typeID == TypeID::LambdaID || isConstant(arguments[i]) || occurrences(result, lambda.children[i].name) == 0) continue;
            names.push_back(fresh(lambda.children[i].name, types.parameters[i]));
            read.push_back(types.parameters[i]);
            values.push_back(std::move(arguments[i]));
            environment[lambda.children[i].name] = column(names.back());
        }
        Node body = substitute(result, environment);
        for (auto & name : freeVariables(body, names)) {
            names.push_back(name);
            read.push_back(_scope.find(name)->sqlType);
            values.push_back(column(name));
        }
        Node kept;
        kept.kind = Kind::Apply;
        kept.children.push_back(lambdaNode(names, std::move(body), typeText(lambdaType(read, types.result))));
        for (auto & value : values) kept.children.push_back(std::move(value));
        return kept;
    }

    /// The expression with each lambda that reads variables around it as a call that binds them: (lambda(x, y)(body))(x, _)
    Node close(Node n)
    {
        for (auto & c : n.children) {
            if (n.kind == Kind::Apply && &c == &n.children.front()) c.children.back() = close(std::move(c.children.back()));
            else c = close(std::move(c));
        }
        if (n.kind == Kind::Function && _scope.find(calledName(n)) != nullptr) {
            // the variable it calls tells the types of its arguments
            for (auto & c : n.children) if (c.kind == Kind::Lambda) c.value.clear();
        }
        if (n.kind != Kind::Lambda || n.value.empty()) return n;
        std::vector<std::string> own, names;
        for (size_t i = 0; i + 1 < n.children.size(); ++i) own.push_back(n.children[i].name);
        std::vector<SqlType> read;
        Node call;
        call.kind = Kind::Apply;
        call.children.emplace_back();
        for (auto & name : freeVariables(n.children.back(), own)) {
            names.push_back(name);
            read.push_back(_scope.find(name)->sqlType);
            call.children.push_back(column(name));
        }
        if (names.empty()) return n;
        const Signature & types = signature(parseType(n.value));
        for (size_t i = 0; i < own.size(); ++i) {
            names.push_back(own[i]);
            read.push_back(types.parameters[i]);
            call.children.emplace_back();
            call.children.back().kind = Kind::Placeholder;
        }
        call.children.front() = lambdaNode(names, std::move(n.children.back()), typeText(lambdaType(read, types.result)));
        return call;
    }

private:
    using environment_t = std::map<std::string, Node>;

    static constexpr size_t maxNodes = 100000;

    Scope _scope; // the variables of the reduced expression
    size_t _nodes = 0;

    std::string fresh(const std::string & name, SqlType type)
    {
        std::string unique = name;
        for (size_t i = 1; _scope.find(unique) != nullptr; ++i) unique = name + std::to_string(i);
        _scope.add(unique, type);
        return unique;
    }

    /// \returns The type of the expression (nullable or not)
    SqlType typeOf(const Node & n) const { return _scope.analyser().analyse(n)->getType(); }

    /// The argument in the type of its parameter
    Node typed(Node argument, SqlType type) const
    {
        const bool null = argument.kind == Kind::Literal && argument.value == Native::Sql::nullLiteral;
        if (!null && Sql::equals(typeOf(argument), type, Sql::SqlTypeEqualsMode::WithoutNullable)) return argument;
        return castTo(std::move(argument), type);
    }

    /// An argument of lambda type: a Lambda with its type, a variable, or another expression
    Node function(Node argument, SqlType type)
    {
        if (argument.kind == Kind::Lambda && argument.value.empty()) argument.value = typeText(type);
        if (argument.kind == Kind::Apply && hasPlaceholder(argument)) {
            std::vector<Node> arguments(argument.children.begin() + 1, argument.children.end());
            return call(argument.children.front(), std::move(arguments));
        }
        return argument;
    }

    /// The body of the lambda, with a cast if it is of another type than the result
    Node inResultType(const Node & lambda, const Signature & types) const
    {
        if (types.result.typeID == TypeID::LambdaID) return lambda.children.back();
        Scope scope(&_scope);
        for (size_t i = 0; i < types.parameters.size(); ++i) scope.add(lambda.children[i].name, types.parameters[i]);
        SqlType type = scope.analyser().analyse(lambda.children.back())->getType();
        if (Sql::equals(type, types.result, Sql::SqlTypeEqualsMode::WithoutNullable)) return lambda.children.back();
        return castTo(lambda.children.back(), types.result);
    }

    Node substitute(const Node & n, const environment_t & environment)
    {
        if (++_nodes > maxNodes) throw semantic_sql_error("a lambda becomes too large by the lambdas it calls");
        if (n.kind == Kind::Column) {
            auto found = n.table.empty() ? environment.find(n.name) : environment.end();
            return found == environment.end() ? n : found->second;
        }
        if (n.kind == Kind::Lambda) return n; // closed
        Node out = n;
        const bool apply = n.kind == Kind::Apply;
        for (size_t i = apply ? 1 : 0; i < n.children.size(); ++i) out.children[i] = substitute(n.children[i], environment);
        if (apply) {
            if (hasPlaceholder(out)) return out;
            return call(out.children.front(), std::vector<Node>(out.children.begin() + 1, out.children.end()));
        }
        if (n.kind == Kind::Function) {
            auto found = environment.find(calledName(n));
            if (found == environment.end()) return out;
            const Node & called = found->second;
            if (called.kind == Kind::Lambda) return call(called, std::move(out.children));
            if (called.kind == Kind::Column) {
                out.name = called.name;
                out.table = called.name;
                return out;
            }
            throw semantic_sql_error("a lambda calls the value of an expression: " + sqlExpressions::toSql(called));
        }
        return fold(std::move(out));
    }

    /// The operator of two constants of float8 as a constant
    static Node fold(Node n)
    {
        if (n.kind != Kind::Operator || n.children.size() != 2) return n;
        double x, y;
        if (!number(n.children[0], x) || !number(n.children[1], y) || (!isDouble(n.children[0]) && !isDouble(n.children[1]))) return n;
        double result;
        if (n.name == "+") result = x + y;
        else if (n.name == "-") result = x - y;
        else if (n.name == "*") result = x * y;
        else if (n.name == "/" && y != 0) result = x / y;
        else return n;
        if (!std::isfinite(result)) return n;
        Node literal;
        literal.kind = Kind::Literal;
        literal.value = Native::Sql::formatDouble(result);
        return castTo(std::move(literal), Sql::getDoubleTy());
    }

    static bool isDouble(const Node & n) { return n.kind == Kind::Cast && n.name == "float8"; }

    static bool number(const Node & n, double & value)
    {
        const Node & literal = isDouble(n) ? n.children[0] : n;
        if (literal.kind != Kind::Literal || literal.value.empty() || (literal.quoted && !isDouble(n))) return false;
        char * end = nullptr;
        value = std::strtod(literal.value.c_str(), &end);
        return *end == '\0' && std::isfinite(value);
    }

    /// The variables of the scope that the expression reads, other than \p bound, in the order of their first use
    std::vector<std::string> freeVariables(const Node & n, const std::vector<std::string> & bound) const
    {
        std::vector<std::string> found;
        std::function<void(const Node &, std::vector<std::string>)> visit = [&](const Node & e, std::vector<std::string> inner) {
            if (e.kind == Kind::Lambda) {
                for (size_t i = 0; i + 1 < e.children.size(); ++i) inner.push_back(e.children[i].name);
                if (!e.value.empty()) visit(e.children.back(), inner);
                return;
            }
            auto add = [&](const std::string & name) {
                if (std::find(inner.begin(), inner.end(), name) != inner.end() || std::find(found.begin(), found.end(), name) != found.end()) return;
                if (_scope.find(name) != nullptr) found.push_back(name);
            };
            if (e.kind == Kind::Column && e.table.empty()) add(e.name);
            if (e.kind == Kind::Function && _scope.find(calledName(e)) != nullptr && _scope.find(calledName(e))->sqlType.typeID == TypeID::LambdaID) add(calledName(e));
            for (auto & c : e.children) visit(c, inner);
        };
        visit(n, bound);
        return found;
    }
};

} // namespace

//-----------------------------------------------------------------------------
// lambdas

namespace {

/// All lambdas, by their signature and text
struct Registry {
    std::shared_mutex latch;
    std::unordered_map<std::string, Lambda *> canonical; // owned
    std::unordered_map<std::string, const Lambda *> spelled; // as parsed
};

Registry & registry()
{
    static auto * instance = new Registry();
    return *instance;
}

std::string key(uint32_t signature, const std::string & text) { return std::to_string(signature) + ":" + text; }

/// \returns The lambda, checked against its signature if it is a new one
const Lambda * intern(std::vector<std::string> parameters, Node body, uint32_t signatureId)
{
    const std::string text = sqlExpressions::toSql(lambdaNode(parameters, body, ""));
    Registry & all = registry();
    const std::string name = key(signatureId, text);
    {
        std::shared_lock<std::shared_mutex> lock(all.latch);
        auto found = all.canonical.find(name);
        if (found != all.canonical.end()) return found->second;
    }
    const Signature & types = signature(Sql::getLambdaTy(signatureId));
    Scope scope;
    for (size_t i = 0; i < parameters.size(); ++i) scope.add(parameters[i], types.parameters[i]);
    analyseBody(scope, body, types.result);

    auto lambda = std::make_unique<Lambda>();
    lambda->signature = signatureId;
    lambda->parameters = std::move(parameters);
    lambda->body = std::move(body);
    lambda->text = text;
    std::unique_lock<std::shared_mutex> lock(all.latch);
    auto [entry, added] = all.canonical.emplace(name, lambda.get());
    if (added) lambda.release();
    return entry->second;
}

} // namespace

/// Generates the LLVM code of the lambda, unless it has it
static void generate(const Lambda & lambda);

/// Notes the lambda for the statements that store lambdas (CompileAtInsert) while one runs
static void created(const Lambda * lambda);

const Lambda * parse(const std::string & text, uint32_t signatureId)
{
    Registry & all = registry();
    const std::string name = key(signatureId, text);
    {
        std::shared_lock<std::shared_mutex> lock(all.latch);
        auto found = all.spelled.find(name);
        if (found != all.spelled.end()) {
            created(found->second);
            return found->second;
        }
    }
    Node n = tardisParser::SQLParser::parseExpression(text);
    if (n.kind != Kind::Lambda) throw semantic_sql_error("'" + text + "' is not a lambda");
    const Signature & types = signature(Sql::getLambdaTy(signatureId));
    if (!n.value.empty() && parseType(n.value).length != signatureId) throw semantic_sql_error("a lambda of type " + n.value + " is not of type " + types.text);
    std::vector<std::string> parameters;
    for (size_t i = 0; i + 1 < n.children.size(); ++i) {
        if (std::find(parameters.begin(), parameters.end(), n.children[i].name) != parameters.end()) throw semantic_sql_error("the parameter " + n.children[i].name + " of a lambda appears more than once");
        parameters.push_back(n.children[i].name);
    }
    if (parameters.size() != types.parameters.size()) {
        throw semantic_sql_error("a lambda of type " + types.text + " has " + std::to_string(types.parameters.size()) + " parameters, not " + std::to_string(parameters.size()));
    }
    const Lambda * lambda = intern(std::move(parameters), std::move(n.children.back()), signatureId);
    generate(*lambda);
    created(lambda);
    std::unique_lock<std::shared_mutex> lock(all.latch);
    all.spelled.emplace(name, lambda);
    return lambda;
}

const std::string & text(const Lambda * lambda)
{
    static const std::string none; // the zeroed value of a column without NULL
    return lambda == nullptr ? none : lambda->text;
}

/// bind(), also for the code of a call, whose lambdas are not stored
static const Lambda * bound(const Lambda & lambda, const std::vector<std::optional<Node>> & arguments)
{
    const Signature & types = signature(Sql::getLambdaTy(lambda.signature));
    std::vector<Node> all;
    bool open = false;
    for (auto & argument : arguments) {
        if (argument) {
            all.push_back(*argument);
            continue;
        }
        open = true;
        all.emplace_back();
        all.back().kind = Kind::Placeholder;
    }
    Reducer reducer;
    Node reduced = reducer.call(lambdaNode(lambda.parameters, lambda.body, types.text), std::move(all), false);
    if (!open) return intern({}, reducer.close(std::move(reduced)), lambdaType({}, types.result).length);
    std::vector<std::string> parameters;
    for (size_t i = 0; i + 1 < reduced.children.size(); ++i) parameters.push_back(reduced.children[i].name);
    return intern(std::move(parameters), reducer.close(std::move(reduced.children.back())), parseType(reduced.value).length);
}

const Lambda * bind(const Lambda & lambda, const std::vector<std::optional<Node>> & arguments)
{
    const Lambda * result = bound(lambda, arguments);
    created(result);
    return result;
}

static Node lambdaConstant(const Lambda & lambda)
{
    return lambdaNode(lambda.parameters, lambda.body, signature(Sql::getLambdaTy(lambda.signature)).text);
}

Node constant(const Native::Sql::Value & value, SqlType type)
{
    if (type.typeID == TypeID::LambdaID) return lambdaConstant(*reinterpret_cast<const Lambda *>(static_cast<const Native::Sql::Numeric &>(value).value));
    Node literal;
    literal.kind = Kind::Literal;
    literal.value = Native::Sql::toString(value);
    switch (type.typeID) {
        case TypeID::IntegerID: return literal;
        case TypeID::BoolID:
            literal.value = static_cast<const Native::Sql::Bool &>(value).value ? "true" : "false";
            return literal;
        case TypeID::TextID:
            literal.quoted = true;
            return literal;
        case TypeID::DoubleID:
            literal.quoted = !std::isfinite(static_cast<const Native::Sql::Double &>(value).value);
            break;
        case TypeID::LongIntegerID: case TypeID::NumericID: break;
        default: literal.quoted = true;
    }
    return castTo(std::move(literal), type);
}

//-----------------------------------------------------------------------------
// LLVM code

static void simplify(llvm::Module & module)
{
    llvm::legacy::PassManager pm;
    pm.add(llvm::createPromoteMemoryToRegisterPass());
    pm.add(llvm::createInstructionCombiningPass());
    pm.add(llvm::createCFGSimplificationPass());
    pm.add(llvm::createReassociatePass());
    pm.add(llvm::createGVNPass(false));
    pm.run(module);
}

/// Throws if TARDISDB_VERIFY_IR is set and the code is invalid
static void verify(llvm::Module & module)
{
    if (std::getenv("TARDISDB_VERIFY_IR") == nullptr || !llvm::verifyModule(module, &llvm::errs())) return;
    llvm::errs() << module;
    throw std::runtime_error("invalid IR of a lambda");
}

static void generate(const Lambda & constLambda)
{
    namespace Physical = Algebra::Physical::Expressions;
    auto & lambda = const_cast<Lambda &>(constLambda);
    std::lock_guard<std::mutex> lock(lambda.latch);
    if (!lambda.llvm.empty()) return;

    static std::atomic<uint64_t> counter{0};
    lambda.function = "tardisdb_lambda_" + std::to_string(++counter);
    const Signature & types = signature(Sql::getLambdaTy(lambda.signature));
    Scope scope;
    std::vector<iu_p_t> parameters;
    std::vector<SqlType> parameterTypes;
    for (size_t i = 0; i < types.parameters.size(); ++i) {
        parameterTypes.push_back(Sql::toNullableTy(types.parameters[i]));
        parameters.push_back(scope.add(lambda.parameters[i], parameterTypes.back()));
    }
    ModuleGen moduleGen(lambda.function);
    Native::Sql::Arrays::ArenaScope arenas(lambda.resources);
    Physical::LambdaScope inLambda;
    auto body = analyseBody(scope, lambda.body, types.result);
    auto physical = Algebra::translateExpression(*body);
    {
        FunctionGen function(moduleGen, lambda.function, Physical::lambdaFunctionType(parameterTypes, types.result));
        Physical::genLambda(*function.getFunction(), parameters, *physical);
    }
    verify(moduleGen.getModule());
    // simplified when it is linked
    for (auto & [function, address] : moduleGen.getFunctionMapping()) lambda.symbols.emplace_back(function->getName().str(), address);
    llvm::raw_string_ostream out(lambda.llvm);
    llvm::WriteBitcodeToFile(moduleGen.getModule(), out);
    out.flush();
}

//-----------------------------------------------------------------------------
// compilation

namespace {

/// \returns Whether the expression leaves arguments of a call open
bool partiallyApplies(const Node & n)
{
    return hasPlaceholder(n) || std::any_of(n.children.begin(), n.children.end(), partiallyApplies);
}

/// \returns The lambda after its arguments of lambda type are bound
const Lambda * reduce(const Application & application)
{
    std::vector<std::optional<Node>> arguments;
    auto next = application.arguments.begin();
    for (SqlType type : signature(Sql::getLambdaTy(application.lambda->signature)).parameters) {
        if (type.typeID == TypeID::LambdaID) arguments.emplace_back(lambdaConstant(**next++));
        else arguments.emplace_back();
    }
    return bound(*application.lambda, arguments);
}

/// The code of lambdas in one module. A call of a lambda that is known when it is linked is replaced by the code of that lambda; the others go through the address of its function
class Linked {
    static constexpr const char * callPrefix = Algebra::Physical::Expressions::lambdaCallPrefix;

public:
    Linked() : _module(std::make_unique<llvm::Module>("lambdas", _context)) { }

    /// Adds the function of an application
    void add(const Application & application, const std::string & name)
    {
        const Signature & types = signature(Sql::getLambdaTy(application.lambda->signature));
        llvm::FunctionType * type = link(*application.lambda)->getFunctionType();
        const bool inlined = !application.arguments.empty();
        // lambdas that bind values of each call to others: without them in the reduced body, a lambda of the other parameters
        const Lambda * reduced = nullptr;
        if (inlined && (partiallyApplies(application.lambda->body) || std::any_of(application.arguments.begin(), application.arguments.end(), [](const Lambda * l) { return partiallyApplies(l->body); }))) {
            reduced = reduce(application);
        }
        std::vector<llvm::Type *> passed = {type->getParamType(0)};
        for (unsigned i = 1; i < type->getNumParams(); ++i) {
            if (application.nullable || i % 2 == 1) passed.push_back(type->getParamType(i)); // values, and NULL indicators
        }
        auto * entry = llvm::Function::Create(llvm::FunctionType::get(type->getReturnType(), passed, false), llvm::Function::ExternalLinkage, name, _module.get());
        llvm::IRBuilder<> builder(llvm::BasicBlock::Create(_context, "", entry));
        auto argument = entry->arg_begin();
        std::vector<llvm::Value *> values = {&*argument++};
        auto lambda = application.arguments.begin();
        for (SqlType parameter : types.parameters) {
            llvm::Value * value = &*argument++;
            llvm::Value * isNull = application.nullable ? static_cast<llvm::Value *>(&*argument++) : builder.getFalse();
            if (inlined && parameter.typeID == TypeID::LambdaID) {
                value = builder.getInt64(reinterpret_cast<uint64_t>(*lambda++));
                isNull = builder.getFalse();
                if (reduced != nullptr) continue;
            }
            values.push_back(value);
            values.push_back(isNull);
        }
        llvm::Function * called = link(reduced != nullptr ? *reduced : *application.lambda);
        builder.CreateRet(builder.CreateCall(called->getFunctionType(), called, values));
    }

    /// Compiles the functions; their code lives as long as the process. \returns Their addresses
    std::vector<void *> compile(const std::vector<std::string> & names)
    {
        inlineKnown();
        defineCalls();
        verify(*_module);
        simplify(*_module);
        llvm::Module * module = _module.get();
        llvm::EngineBuilder builder(std::move(_module));
        builder.setOptLevel(LLVMCompat::codeGenOptNone); // half the time of codeGenOptLess, for code as fast
        std::unique_ptr<llvm::ExecutionEngine> engine(builder.create());
        if (!engine) throw std::runtime_error("cannot compile a lambda");
        for (auto & [name, address] : _symbols) engine->addGlobalMapping(name, reinterpret_cast<uint64_t>(address));
        engine->finalizeObject();
        std::vector<void *> addresses;
        for (auto & name : names) addresses.push_back(reinterpret_cast<void *>(engine->getFunctionAddress(name)));
        if (engine->removeModule(module)) delete module; // before its context
        engine.release();
        return addresses;
    }

private:
    llvm::LLVMContext _context;
    std::unique_ptr<llvm::Module> _module;
    std::map<std::string, void *> _symbols;

    /// \returns The function of the lambda, from its stored code
    llvm::Function * link(const Lambda & lambda)
    {
        generate(lambda);
        llvm::Function * function = _module->getFunction(lambda.function);
        if (function != nullptr) return function;
        auto parsed = llvm::parseBitcodeFile(llvm::MemoryBufferRef(lambda.llvm, lambda.function), _context);
        if (!parsed) throw std::runtime_error("cannot read the code of a lambda: " + llvm::toString(parsed.takeError()));
        if (_module->getDataLayout().isDefault()) _module->setDataLayout((*parsed)->getDataLayout());
        if (llvm::Linker::linkModules(*_module, std::move(*parsed))) throw std::runtime_error("cannot link the code of a lambda");
        for (auto & symbol : lambda.symbols) _symbols.insert(symbol);
        function = _module->getFunction(lambda.function);
        function->setLinkage(llvm::Function::InternalLinkage);
        function->addFnAttr(llvm::Attribute::AlwaysInline);
        return function;
    }

    /// The functions lambdas call other lambdas by: (lambda, arena, arguments)
    std::vector<llvm::Function *> calls()
    {
        std::vector<llvm::Function *> found;
        for (llvm::Function & f : *_module) if (f.getName().str().compare(0, std::strlen(callPrefix), callPrefix) == 0) found.push_back(&f);
        return found;
    }

    /// Inlines the lambdas, and those they call that are constants then
    void inlineKnown()
    {
        for (size_t depth = 0; depth < 32 && _module->getInstructionCount() < 100000; ++depth) {
            llvm::legacy::PassManager pm;
            pm.add(llvm::createAlwaysInlinerLegacyPass());
            pm.run(*_module);
            std::vector<llvm::CallInst *> known;
            for (llvm::Function * f : calls()) {
                for (llvm::User * user : f->users()) {
                    auto * call = llvm::dyn_cast<llvm::CallInst>(user);
                    if (call != nullptr && call->getCalledFunction() == f && llvm::isa<llvm::ConstantInt>(call->getArgOperand(0))) known.push_back(call);
                }
            }
            if (known.empty()) return;
            for (llvm::CallInst * call : known) {
                auto * lambda = reinterpret_cast<const Lambda *>(llvm::cast<llvm::ConstantInt>(call->getArgOperand(0))->getZExtValue());
                llvm::Function * function = link(*lambda);
                std::vector<llvm::Value *> arguments(call->op_begin() + 1, call->op_begin() + 1 + function->arg_size());
                llvm::IRBuilder<> builder(call);
                call->replaceAllUsesWith(builder.CreateCall(function->getFunctionType(), function, arguments));
                call->eraseFromParent();
            }
        }
    }

    static const void * code(const Lambda * lambda) { return Lambdas::compile({lambda, {}, true}); }

    /// The calls left, of lambdas known at run time only: of the function of the lambda, compiled at the first call
    void defineCalls()
    {
        for (llvm::Function * f : calls()) {
            f->setLinkage(llvm::Function::InternalLinkage);
            llvm::IRBuilder<> builder(_context);
            auto * entry = llvm::BasicBlock::Create(_context, "", f), * missing = llvm::BasicBlock::Create(_context, "", f), * present = llvm::BasicBlock::Create(_context, "", f);
            std::vector<llvm::Type *> types(f->getFunctionType()->param_begin() + 1, f->getFunctionType()->param_end());
            auto * type = llvm::FunctionType::get(f->getReturnType(), types, false);
            auto * pointer = llvm::PointerType::getUnqual(type);
            llvm::Value * lambda = &*f->arg_begin();

            builder.SetInsertPoint(entry);
            llvm::Value * field = builder.CreateIntToPtr(builder.CreateAdd(lambda, builder.getInt64(offsetof(Lambda, code) + sizeof(void *))), llvm::PointerType::getUnqual(builder.getInt64Ty()));
            llvm::Value * loaded = LLVMCompat::makeMonotonic(builder.CreateLoad(builder.getInt64Ty(), field), 8);
            builder.CreateCondBr(builder.CreateICmpEQ(loaded, builder.getInt64(0)), missing, present);

            builder.SetInsertPoint(missing);
            auto * compileType = llvm::FunctionType::get(builder.getInt64Ty(), {builder.getInt64Ty()}, false);
            llvm::Value * compiler = builder.CreateIntToPtr(builder.getInt64(reinterpret_cast<uint64_t>(&code)), llvm::PointerType::getUnqual(compileType));
            llvm::Value * compiled = builder.CreateCall(compileType, compiler, {lambda});
            builder.CreateBr(present);

            builder.SetInsertPoint(present);
            auto * address = builder.CreatePHI(builder.getInt64Ty(), 2);
            address->addIncoming(loaded, entry);
            address->addIncoming(compiled, missing);
            std::vector<llvm::Value *> arguments;
            for (auto a = f->arg_begin() + 1; a != f->arg_end(); ++a) arguments.push_back(&*a);
            builder.CreateRet(builder.CreateCall(type, builder.CreateIntToPtr(address, pointer), arguments));
        }
    }
};

/// The applications that threads compile at the moment
struct Compilations {
    std::mutex latch;
    std::condition_variable finished;
    std::set<Application> running;
};

Compilations & compilations()
{
    static auto * instance = new Compilations();
    return *instance;
}

/// \returns The function of the application, or nullptr if it is not compiled yet
void * compiledCode(const Application & application)
{
    auto & lambda = const_cast<Lambda &>(*application.lambda);
    if (application.arguments.empty()) return lambda.code[application.nullable ? 1 : 0].load(std::memory_order_acquire);
    std::lock_guard<std::mutex> lock(lambda.latch);
    auto found = lambda.applied[application.nullable ? 1 : 0].find(application.arguments);
    return found == lambda.applied[application.nullable ? 1 : 0].end() ? nullptr : found->second;
}

/// Compiles applications, which this thread has entered as running
void compileRunning(const std::vector<Application> & applications)
{
    struct Finish {
        const std::vector<Application> & applications;
        ~Finish()
        {
            Compilations & all = compilations();
            std::lock_guard<std::mutex> lock(all.latch);
            for (const Application & a : applications) all.running.erase(a);
            all.finished.notify_all();
        }
    } finish{applications};

    static std::atomic<uint64_t> counter{0};
    Linked linked;
    std::vector<std::string> names;
    for (const Application & application : applications) {
        names.push_back("tardisdb_application_" + std::to_string(++counter));
        linked.add(application, names.back());
    }
    const std::vector<void *> addresses = linked.compile(names);
    for (size_t i = 0; i < applications.size(); ++i) {
        auto & lambda = const_cast<Lambda &>(*applications[i].lambda);
        const size_t variant = applications[i].nullable ? 1 : 0;
        if (applications[i].arguments.empty()) {
            lambda.code[variant].store(addresses[i], std::memory_order_release);
            continue;
        }
        std::lock_guard<std::mutex> lock(lambda.latch);
        lambda.applied[variant].emplace(applications[i].arguments, addresses[i]);
    }
}

} // namespace

void * compile(const Application & application)
{
    Compilations & all = compilations();
    for (;;) {
        if (void * compiled = compiledCode(application)) return compiled;
        {
            std::unique_lock<std::mutex> lock(all.latch);
            if (compiledCode(application) != nullptr) continue;
            if (!all.running.insert(application).second) {
                all.finished.wait(lock);
                continue;
            }
        }
        compileRunning({application});
    }
}

void compile(const std::vector<Application> & applications)
{
    std::vector<Application> own;
    {
        Compilations & all = compilations();
        std::lock_guard<std::mutex> lock(all.latch);
        for (const Application & a : applications) {
            if (compiledCode(a) == nullptr && all.running.insert(a).second) own.push_back(a);
        }
    }
    if (own.empty()) return;
    try {
        compileRunning(own);
    } catch (const std::exception &) {
        // the call of the lambda at fault will report it; the others are compiled when they are called
    }
}

namespace {

/// The lambdas created while statements that store lambdas run
struct Created {
    std::atomic<size_t> statements{0};
    std::mutex latch;
    std::vector<const Lambda *> lambdas;
};

Created & createdLambdas()
{
    static auto * instance = new Created();
    return *instance;
}

/// \returns Whether both functions of the lambda are compiled
bool compiled(const Lambda * lambda)
{
    return lambda->code[0].load(std::memory_order_acquire) != nullptr && lambda->code[1].load(std::memory_order_acquire) != nullptr;
}

} // namespace

static void created(const Lambda * lambda)
{
    Created & all = createdLambdas();
    if (all.statements.load(std::memory_order_relaxed) == 0 || compiled(lambda)) return;
    std::lock_guard<std::mutex> lock(all.latch);
    all.lambdas.push_back(lambda);
}

CompileAtInsert::CompileAtInsert(bool stores) : _active(stores)
{
    if (_active) createdLambdas().statements.fetch_add(1);
}

CompileAtInsert::~CompileAtInsert()
{
    if (!_active) return;
    // the statement failed: its lambdas are compiled at their first call
    Created & all = createdLambdas();
    std::lock_guard<std::mutex> lock(all.latch);
    if (all.statements.fetch_sub(1) == 1) all.lambdas.clear();
}

void CompileAtInsert::finish()
{
    if (!_active) return;
    _active = false;
    Created & all = createdLambdas();
    std::vector<const Lambda *> lambdas;
    {
        std::lock_guard<std::mutex> lock(all.latch);
        if (all.statements.fetch_sub(1) != 1) return;
        lambdas.swap(all.lambdas);
    }
    std::sort(lambdas.begin(), lambdas.end());
    lambdas.erase(std::unique(lambdas.begin(), lambdas.end()), lambdas.end());
    lambdas.erase(std::remove_if(lambdas.begin(), lambdas.end(), compiled), lambdas.end());
    if (lambdas.empty()) return;
    // both functions of each lambda, for arguments that are not NULL and for nullable ones
    std::vector<Application> applications;
    for (const Lambda * lambda : lambdas) {
        applications.push_back({lambda, {}, false});
        applications.push_back({lambda, {}, true});
    }
    const size_t perModule = 32;
    const size_t modules = std::max<size_t>(std::min(Parallel::threads, (applications.size() + perModule - 1) / perModule), 1);
    const size_t size = (applications.size() + modules - 1) / modules;
    auto chunk = [&](size_t task) {
        const size_t begin = task * size, end = std::min(applications.size(), begin + size);
        if (begin < end) compile(std::vector<Application>(applications.begin() + begin, applications.begin() + end));
    };
    // in threads of their own: the code generation would leave the workers of queries slower (their LLVM contexts and memory)
    std::vector<std::thread> threads;
    for (size_t task = 1; task < modules; ++task) threads.emplace_back(chunk, task);
    chunk(0);
    for (std::thread & thread : threads) thread.join();
}

bool CompileAtInsert::stores(const std::string & sql)
{
    size_t i = 0;
    while (i < sql.size() && std::isspace(static_cast<unsigned char>(sql[i]))) ++i;
    std::string word;
    while (i < sql.size() && std::isalpha(static_cast<unsigned char>(sql[i]))) word += static_cast<char>(std::tolower(static_cast<unsigned char>(sql[i++])));
    return word == "insert" || word == "update" || word == "copy";
}

//-----------------------------------------------------------------------------
// calls

CallSite::Table * CallSite::Table::create(unsigned bits, const uint64_t * none)
{
    const size_t size = size_t(1) << bits;
    auto * table = static_cast<Table *>(::operator new(sizeof(Table) + (size - 1) * sizeof(slots[0])));
    table->shift = 64 - bits;
    for (size_t i = 0; i < size; ++i) new (&table->slots[i]) std::atomic<const uint64_t *>(none);
    return table;
}

CallSite::CallSite(size_t keySize, bool nullable) : keySize(keySize), nullable(nullable)
{
    _none.reset(new uint64_t[1 + keySize]()); // of no lambda
    _tables.push_back(Table::create(6, _none.get()));
    table.store(_tables.back(), std::memory_order_release);
}

CallSite::~CallSite()
{
    for (Table * t : _tables) ::operator delete(t);
}

void CallSite::insert(Table & table, const uint64_t * entry)
{
    size_t i = hash(reinterpret_cast<const Lambda * const *>(entry + 1)) >> table.shift;
    while (table.slots[i].load(std::memory_order_relaxed) != _none.get()) i = (i + 1) & (table.size() - 1);
    table.slots[i].store(entry, std::memory_order_release);
}

Application CallSite::target(const key_t & key, bool announced)
{
    Application application{key.front(), key_t(key.begin() + 1, key.end()), nullable};
    if (application.arguments.empty() || compiledCode(application) != nullptr) return application;
    // the function for any arguments otherwise, which calls theirs
    if (!(announced && inlineAll) && _inlined.fetch_add(1) >= inlinedAnyway) application.arguments.clear();
    return application;
}

void * CallSite::resolve(const Lambda * const * lambdas)
{
    if (_pending.load(std::memory_order_acquire)) compileAnnounced();
    const key_t key(lambdas, lambdas + keySize);
    void * code = compile(target(key, false));
    if (keySize == 1) return code; // the lambda holds it
    std::lock_guard<std::mutex> lock(_latch);
    entry_t & entry = _entries[key];
    if (entry) return code; // by another worker
    entry.reset(new uint64_t[1 + keySize]);
    entry[0] = reinterpret_cast<uint64_t>(code);
    for (size_t i = 0; i < keySize; ++i) entry[1 + i] = reinterpret_cast<uint64_t>(key[i]);
    const unsigned bits = static_cast<unsigned>(64 - _tables.back()->shift);
    if (2 * _entries.size() <= _tables.back()->size()) {
        insert(*_tables.back(), entry.get());
        return code;
    }
    // four times the slots, with all entries
    Table * grown = Table::create(bits + 2, _none.get());
    for (auto & [k, e] : _entries) insert(*grown, e.get());
    _tables.push_back(grown);
    table.store(grown, std::memory_order_release);
    return code;
}

void CallSite::announce(const Lambda * const * lambdas)
{
    std::lock_guard<std::mutex> lock(_latch);
    key_t key(lambdas, lambdas + keySize);
    if (_known.size() >= 100000 || !_known.insert(key).second) return;
    _announced.push_back(std::move(key));
    _pending.store(true, std::memory_order_release);
}

void CallSite::compileAnnounced()
{
    for (;;) {
        std::vector<key_t> keys;
        {
            // a share of what is left
            std::lock_guard<std::mutex> lock(_latch);
            if (_announced.empty()) {
                _pending.store(false, std::memory_order_release);
                return;
            }
            const size_t count = std::min(_announced.size(), std::max<size_t>(8, _announced.size() / std::max<size_t>(1, Parallel::threads)));
            keys.assign(std::make_move_iterator(_announced.end() - count), std::make_move_iterator(_announced.end()));
            _announced.resize(_announced.size() - count);
        }
        std::vector<Application> targets;
        for (auto & key : keys) {
            targets.push_back(target(key, true));
            if (!targets.back().arguments.empty()) continue;
            for (size_t i = 1; i < keySize; ++i) targets.push_back({key[i], {}, true}); // which it calls
        }
        compile(targets);
    }
}

const Lambda * PartialSite::bind(const Lambda * lambda, void * const * values, const bool * nulls)
{
    std::vector<std::optional<Node>> arguments;
    std::pair<const Lambda *, std::vector<std::string>> key(lambda, {});
    for (size_t i = 0; i < types.size(); ++i) {
        if (types[i].typeID == TypeID::UnknownID) {
            arguments.emplace_back();
            continue;
        }
        Node n;
        if (nulls[i]) {
            n.kind = Kind::Literal;
            n.value = Native::Sql::nullLiteral;
            n = castTo(std::move(n), types[i]);
        } else {
            n = constant(*Native::Sql::Value::load(values[i], types[i]), types[i]);
        }
        key.second.push_back(sqlExpressions::toSql(n));
        arguments.emplace_back(std::move(n));
    }
    {
        std::lock_guard<std::mutex> lock(_latch);
        auto found = _bound.find(key);
        if (found != _bound.end()) return found->second;
    }
    const Lambda * bound = Lambdas::bind(*lambda, arguments);
    std::lock_guard<std::mutex> lock(_latch);
    if (_bound.size() > 10000) _bound.clear();
    _bound.emplace(std::move(key), bound);
    return bound;
}

} // end namespace Lambdas
