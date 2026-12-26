// The expressions of the select list, of WHERE and of SET: types, casts and the functions and operators of arrays

#include "semanticAnalyser/SemanticAnalyser.hpp"

#include <map>
#include <set>
#include <climits>

#include "runtime/SqlValues.hpp"
#include "semanticAnalyser/Lambda.hpp"
#include "sql/SqlCasts.hpp"

namespace semanticalAnalysis {

using sqlExpressions::Node;
using Kind = sqlExpressions::Node::Kind;
using Expressions::exp_op_t;
using Sql::SqlType;
using TypeID = Sql::SqlType::TypeID;
using Function = Native::Sql::Arrays::Function;
using ElementwiseOp = Native::Sql::Arrays::ElementwiseOp;
using MapOp = Native::Sql::Arrays::MapOp;

namespace {

bool isNullLiteral(const Node & n) { return n.kind == Kind::Literal && n.value == Native::Sql::nullLiteral; }
bool isLiteral(const Node & n) { return n.kind == Kind::Literal; }
bool isArray(SqlType t) { return t.typeID == TypeID::ArrayID; }
bool isNumber(SqlType t)
{
    return t.typeID == TypeID::IntegerID || t.typeID == TypeID::LongIntegerID || t.typeID == TypeID::NumericID || t.typeID == TypeID::DoubleID;
}
bool isString(SqlType t) { return t.typeID == TypeID::TextID || t.typeID == TypeID::VarcharID || t.typeID == TypeID::CharID; }

/// whether an array literal of constants (ARRAY[1, NULL, -2], also nested)
bool isConstantArray(const Node & n)
{
    if (n.kind != Kind::Array) return false;
    for (auto & c : n.children) if (!isLiteral(c) && !isConstantArray(c)) return false;
    return true;
}

/// The text of a constant in the type: a number as its cast to a type of numbers (see Native::Sql::numberText)
std::string literalText(const Node & n, SqlType type) { return n.quoted ? n.value : Native::Sql::numberText(n.value, type); }

std::string arrayText(const Node & array, SqlType element)
{
    std::string out = "{";
    for (size_t i = 0; i < array.children.size(); ++i) {
        const Node & e = array.children[i];
        if (i > 0) out += ",";
        if (e.kind == Kind::Array) {
            out += arrayText(e, element);
        } else if (isNullLiteral(e)) {
            out += "NULL";
        } else {
            out += '"';
            for (char c : literalText(e, element)) {
                if (c == '"' || c == '\\') out += '\\';
                out += c;
            }
            out += '"';
        }
    }
    return out + "}";
}

/// The type of a literal without a context: a boolean, an integer (or bigint), a numeric, a double (with
/// an exponent), otherwise text
SqlType literalType(const Node & n)
{
    if (isNullLiteral(n)) return Sql::getUnknownTy();
    if (n.quoted) return Sql::getTextTy();
    const std::string & v = n.value;
    if (v == "true" || v == "false") return Sql::getBoolTy();
    size_t digits = 0, point = std::string::npos, exponent = std::string::npos;
    for (size_t i = 0; i < v.size(); ++i) {
        char c = v[i];
        if (std::isdigit(static_cast<unsigned char>(c))) ++digits;
        else if (c == '.' && point == std::string::npos && exponent == std::string::npos) point = i;
        else if ((c == 'e' || c == 'E') && exponent == std::string::npos && digits > 0) exponent = i;
        else if ((c == '-' || c == '+') && (i == 0 || (exponent != std::string::npos && i == exponent + 1))) continue;
        else return Sql::getTextTy();
    }
    if (digits == 0) return Sql::getTextTy();
    if (exponent != std::string::npos) return Sql::getDoubleTy();
    if (point != std::string::npos) {
        // 18 digits, those before the point first
        const size_t first = v.find_first_of("123456789");
        const size_t whole = first < point ? std::min<size_t>(point - first, 18) : 0;
        uint8_t scale = static_cast<uint8_t>(std::min<size_t>(v.size() - point - 1, 18 - whole));
        return Sql::getNumericTy(18, scale);
    }
    try {
        long long value = std::stoll(v);
        return (value >= INT32_MIN && value <= INT32_MAX) ? Sql::getIntegerTy() : Sql::getLongIntegerTy();
    } catch (const std::out_of_range &) {
        return Sql::getNumericTy(18, 0);
    }
}

/// The common type of the elements of an array constructor or of the arguments of a comparison: that of
/// the cast tables (see Sql::Casts::commonType); NULL takes the type of the other side
bool commonType(SqlType a, SqlType b, SqlType & result)
{
    if (a.typeID == TypeID::UnknownID) { result = Sql::toNotNullableTy(b); return true; }
    if (b.typeID == TypeID::UnknownID) { result = Sql::toNotNullableTy(a); return true; }
    return Sql::Casts::commonType(a, b, result);
}

/// the name of PostgreSQL
std::string typeText(SqlType t)
{
    return Sql::Casts::typeName(t);
}

} // namespace

ExpressionAnalyser::ExpressionAnalyser(ColumnResolver resolve, bool lambda) : _resolve(std::move(resolve)), _lambda(lambda) { }

exp_op_t ExpressionAnalyser::constant(const Node & n, SqlType type)
{
    if (isNullLiteral(n)) {
        if (type.typeID == TypeID::UnknownID) return std::make_unique<Expressions::NullConstant>();
        return std::make_unique<Expressions::Constant>(Native::Sql::nullLiteral, Sql::toNullableTy(type));
    }
    SqlType notNull = Sql::toNotNullableTy(type);
    std::string text = n.kind == Kind::Array ? arrayText(n, isArray(type) ? Sql::getElementTy(type) : Sql::getTextTy()) : literalText(n, type);
    const std::string & written = n.kind == Kind::Array ? text : n.value;
    try {
        Native::Sql::Value::castString(text, notNull); // fail here, not when the plan is translated
    } catch (const std::exception & e) {
        throw semantic_sql_error(std::string(e.what()) + " (the constant '" + written + "' as " + typeText(type) + ")");
    } catch (const char * e) {
        throw semantic_sql_error(std::string(e) + " (the constant '" + written + "' as " + typeText(type) + ")");
    }
    return std::make_unique<Expressions::Constant>(text, notNull);
}

exp_op_t ExpressionAnalyser::coerce(exp_op_t e, SqlType target, const std::string & what)
{
    SqlType type = e->getType();
    if (type.typeID == TypeID::UnknownID) {
        return std::make_unique<Expressions::Constant>(Native::Sql::nullLiteral, Sql::toNullableTy(target));
    }
    if (Sql::Casts::canCast(type, target, Sql::Casts::Context::Implicit)) return Expressions::castIfNeeded(std::move(e), target);
    if (isString(type) && isString(target)) return e; // the runtime of arrays reads any string
    throw semantic_sql_error(what + " takes " + typeText(target) + ", not " + typeText(type));
}

exp_op_t ExpressionAnalyser::analyse(const Node & n, const SqlType * expected)
{
    switch (n.kind) {
        case Kind::Column: {
            iu_p_t iu = _resolve(n.table, n.name);
            if (iu == nullptr && _lambda) throw semantic_sql_error("'" + sqlExpressions::toSql(n) + "' is no parameter of the lambda (a lambda does not refer to the query around it)");
            if (iu == nullptr) throw semantic_sql_error("column '" + n.name + "' does not exist");
            return std::make_unique<Expressions::Identifier>(iu);
        }
        case Kind::Literal:
            return constant(n, expected ? *expected : literalType(n));
        case Kind::Array:
            return arrayConstructor(n, expected);
        case Kind::Subscript:
            return subscript(n);
        case Kind::Function:
            return function(n);
        case Kind::Lambda: {
            const bool typed = expected != nullptr && expected->typeID == TypeID::LambdaID;
            if (!typed && n.value.empty()) throw semantic_sql_error("a lambda takes its types from the column it is written to or from a cast, as in CAST(lambda(x)(x + 1) AS lambda(float8 -> float8))");
            const SqlType type = n.value.empty() ? Sql::toNotNullableTy(*expected) : Lambdas::parseType(n.value);
            Node literal = n;
            literal.value.clear();
            const std::string text = sqlExpressions::toSql(literal);
            Lambdas::parse(text, type.length); // checks it
            return std::make_unique<Expressions::Constant>(text, type);
        }
        case Kind::Apply:
            return apply(n);
        case Kind::Placeholder:
            throw semantic_sql_error("\"_\" is only allowed as an argument of a lambda call");
        case Kind::Operator:
            return operation(n);
        case Kind::Case:
            return caseExpression(n);
        case Kind::Any: {
            // e op ANY (a): the type of the elements, from whichever side is not a constant
            exp_op_t element, array;
            if (!isLiteral(n.children[1]) || isLiteral(n.children[0])) {
                array = analyse(n.children[1]);
                if (!isArray(array->getType())) throw semantic_sql_error(n.value == "all" ? "ALL needs an array" : "ANY needs an array");
                SqlType elementType = Sql::getElementTy(array->getType());
                element = isLiteral(n.children[0]) ? analyse(n.children[0], &elementType) : analyse(n.children[0]);
            } else {
                element = analyse(n.children[0]);
                SqlType arrayType = Sql::getArrayTy(Sql::toNotNullableTy(element->getType()));
                array = analyse(n.children[1], &arrayType);
            }
            SqlType elementType = Sql::getElementTy(array->getType());
            element = coerce(std::move(element), elementType, "ANY");
            if (isNumber(element->getType()) && !Sql::equals(element->getType(), elementType, Sql::SqlTypeEqualsMode::WithoutNullable)) {
                throw semantic_sql_error("cannot compare " + typeText(element->getType()) + " with the elements of " + typeText(array->getType()));
            }
            static const std::map<std::string, int32_t> operators = {{"<", 0}, {"<=", 1}, {"=", 2}, {">=", 3}, {">", 4}, {"<>", 5}};
            Node code;
            code.kind = Kind::Literal;
            code.value = std::to_string(operators.at(n.name));
            std::vector<exp_op_t> arguments;
            arguments.push_back(std::move(element));
            arguments.push_back(std::move(array));
            arguments.push_back(constant(code, Sql::getIntegerTy()));
            return std::make_unique<Expressions::ArrayFunction>(n.value == "all" ? Function::AllCompare : Function::AnyCompare,
                                                                 Sql::getBoolTy(true), std::move(arguments));
        }
        case Kind::Between: {
            auto pair = typedPair(n.children[0], n.children[1], "BETWEEN");
            auto upper = typedPair(n.children[0], n.children[2], "BETWEEN");
            exp_op_t low = std::make_unique<Expressions::Comparison>(Expressions::ComparisonMode::geq, std::move(pair.first), std::move(pair.second));
            exp_op_t high = std::make_unique<Expressions::Comparison>(Expressions::ComparisonMode::leq, std::move(upper.first), std::move(upper.second));
            return std::make_unique<Expressions::And>(std::move(low), std::move(high));
        }
        case Kind::In: {
            exp_op_t result;
            for (size_t i = 1; i < n.children.size(); ++i) {
                auto pair = typedPair(n.children[0], n.children[i], "IN");
                exp_op_t eq = std::make_unique<Expressions::Comparison>(Expressions::ComparisonMode::eq, std::move(pair.first), std::move(pair.second));
                result = result ? std::make_unique<Expressions::Or>(std::move(result), std::move(eq)) : std::move(eq);
            }
            return result;
        }
        case Kind::Cast: {
            if (n.name.compare(0, 7, "lambda(") == 0) {
                const SqlType target = Lambdas::parseType(n.name);
                if (isLiteral(n.children[0])) return constant(n.children[0], target);
                exp_op_t e = analyse(n.children[0], &target);
                if (!Sql::equals(e->getType(), target, Sql::SqlTypeEqualsMode::WithoutNullable)) throw semantic_sql_error("cannot cast type " + typeText(e->getType()) + " to " + typeText(target));
                return e;
            }
            ColumnSpec spec;
            spec.type = n.name;
            spec.length = 0;
            spec.precision = 0;
            spec.nullable = false;
            if (!n.value.empty()) {
                auto comma = n.value.find(',');
                spec.length = std::stoul(n.value.substr(0, comma));
                if (comma != std::string::npos) spec.precision = std::stoul(n.value.substr(comma + 1));
            }
            if (!isColumnType(spec.type)) throw semantic_sql_error("type '" + spec.type + "' does not exist");
            bool array = spec.type.size() > 2 && spec.type.compare(spec.type.size() - 2, 2, "[]") == 0;
            std::string base = array ? spec.type.substr(0, spec.type.size() - 2) : spec.type;
            if ((base == "varchar" || base == "character varying") && spec.length == 0) spec.type = array ? "text[]" : "text";
            if ((base == "numeric" || base == "decimal") && spec.length == 0) {
                // numeric without a precision: that of a constant, otherwise 18 digits with 6 behind the point
                SqlType constantType = isLiteral(n.children[0]) ? literalType(n.children[0]) : Sql::getUnknownTy();
                spec.length = 18;
                spec.precision = constantType.typeID == TypeID::NumericID ? constantType.numericLayout.precision :
                                 constantType.typeID == TypeID::IntegerID || constantType.typeID == TypeID::LongIntegerID ? 0 : 6;
            }
            SqlType target = toColumnType(spec);
            const Node & value = n.children[0];
            // a constant true as a number, and a number as a boolean, by the casts of their types
            const SqlType own = isLiteral(value) && !value.quoted ? literalType(value) : Sql::getUnknownTy();
            const bool truth = (own.typeID == TypeID::BoolID && isNumber(target)) || (isNumber(own) && target.typeID == TypeID::BoolID);
            if (!truth && (isLiteral(value) || isConstantArray(value))) return constant(value, target);
            exp_op_t e = analyse(value);
            SqlType type = e->getType();
            if (type.typeID == TypeID::UnknownID) return coerce(std::move(e), target, "a cast");
            if (Sql::Casts::canCast(type, target, Sql::Casts::Context::Explicit)) {
                return Expressions::castIfNeeded(std::move(e), target, Sql::Casts::Context::Explicit);
            }
            throw semantic_sql_error("cannot cast type " + typeText(type) + " to " + typeText(target));
        }
        case Kind::Window:
            // the select list computes them (as columns) before its expressions
            throw semantic_sql_error("window functions are not allowed here (" + n.name + " ... OVER)");
        case Kind::Row:
            throw semantic_sql_error("row values compare columns with constants only");
        default:
            throw semantic_sql_error("unexpected expression");
    }
}

std::pair<exp_op_t, exp_op_t> ExpressionAnalyser::typedPair(const Node & l, const Node & r, const std::string & what)
{
    // a constant (also ARRAY[ ... ] of constants) takes the type of the other side; a number takes the
    // common type of both, as in PostgreSQL: k + 0.5 of an integer k is a numeric
    auto adaptable = [](const Node & c) { return isLiteral(c) || isConstantArray(c); };
    auto adapt = [&](const Node & c, SqlType type) {
        SqlType own = isLiteral(c) ? literalType(c) : Sql::getUnknownTy(), common;
        if (isNumber(type) && isNumber(own) && commonType(type, own, common)) {
            common.nullable = type.nullable;
            type = common;
        }
        return analyse(c, &type);
    };
    exp_op_t left, right;
    if (adaptable(l) && !adaptable(r)) {
        right = analyse(r);
        left = adapt(l, right->getType());
    } else {
        left = analyse(l);
        SqlType type = left->getType();
        right = adaptable(r) && type.typeID != TypeID::UnknownID ? adapt(r, type) : analyse(r);
    }
    SqlType a = left->getType(), b = right->getType(), common;
    if (!commonType(a, b, common)) {
        throw semantic_sql_error(what + " cannot compare " + typeText(a) + " with " + typeText(b));
    }
    left = coerce(std::move(left), common, what);
    right = coerce(std::move(right), common, what);
    return {std::move(left), std::move(right)};
}

exp_op_t ExpressionAnalyser::arrayConstructor(const Node & n, const SqlType * expected)
{
    const bool expectArray = expected && isArray(*expected);
    if (isConstantArray(n)) {
        // a constant: the text of the array in the type of the context or of its elements
        SqlType type;
        if (expectArray) {
            type = Sql::toNotNullableTy(*expected);
        } else {
            SqlType element = Sql::getUnknownTy();
            std::function<void(const Node &)> visit = [&](const Node & a) {
                for (auto & c : a.children) {
                    if (c.kind == Kind::Array) { visit(c); continue; }
                    SqlType t = literalType(c);
                    if (!commonType(element, t, element)) throw semantic_sql_error("ARRAY types " + typeText(element) + " and " + typeText(t) + " cannot be matched");
                }
            };
            visit(n);
            if (element.typeID == TypeID::UnknownID) throw semantic_sql_error("cannot determine the type of an empty array (or of NULLs)");
            type = Sql::getArrayTy(element);
        }
        return constant(n, type);
    }
    // the elements (or arrays of one dimension less, also of array expressions) in their common type
    std::vector<bool> nestedChildren;
    for (auto & c : n.children) {
        nestedChildren.push_back(c.kind == Kind::Array || (!isLiteral(c) && !isConstantArray(c) && isArray(analyse(c)->getType())));
    }
    const bool nested = !nestedChildren.empty() && nestedChildren.front();
    std::vector<exp_op_t> elements;
    SqlType element = expectArray ? Sql::getElementTy(*expected) : Sql::getUnknownTy();
    if (!expectArray) {
        for (auto & c : n.children) {
            if (isLiteral(c) || isConstantArray(c)) continue;
            exp_op_t e = analyse(c);
            SqlType t = nested ? (isArray(e->getType()) ? Sql::getElementTy(e->getType()) : e->getType()) : e->getType();
            if (!commonType(element, t, element)) throw semantic_sql_error("ARRAY types " + typeText(element) + " and " + typeText(t) + " cannot be matched");
        }
        if (element.typeID == TypeID::UnknownID) {
            for (auto & c : n.children) if (isLiteral(c) && !commonType(element, literalType(c), element)) throw semantic_sql_error("ARRAY types do not match");
        }
        if (element.typeID == TypeID::UnknownID) throw semantic_sql_error("cannot determine the type of the array");
    }
    element = Sql::toNotNullableTy(element);
    SqlType arrayType = Sql::getArrayTy(element);
    for (size_t i = 0; i < n.children.size(); ++i) {
        const Node & c = n.children[i];
        if (nestedChildren[i] != nested) throw semantic_sql_error("multidimensional arrays must have array expressions with matching dimensions");
        if (nested) {
            exp_op_t sub = analyse(c, &arrayType);
            if (!isArray(sub->getType())) throw semantic_sql_error("an ARRAY of arrays takes arrays");
            elements.push_back(std::move(sub));
        } else {
            exp_op_t e = analyse(c, isLiteral(c) ? &element : nullptr);
            elements.push_back(coerce(std::move(e), element, "ARRAY"));
        }
    }
    return std::make_unique<Expressions::ArrayFunction>(Function::Construct, arrayType, std::move(elements));
}

exp_op_t ExpressionAnalyser::integerArgument(const Node & n, const std::string & what)
{
    SqlType integer = Sql::getIntegerTy();
    exp_op_t e = analyse(n, isLiteral(n) ? &integer : nullptr);
    if (!isNumber(e->getType()) && e->getType().typeID != TypeID::UnknownID) throw semantic_sql_error(what + " takes an integer");
    if (e->getType().typeID == TypeID::DoubleID || e->getType().typeID == TypeID::NumericID) throw semantic_sql_error(what + " takes an integer");
    return coerce(std::move(e), integer, what);
}

exp_op_t ExpressionAnalyser::subscript(const Node & n)
{
    exp_op_t array = analyse(n.children[0]);
    SqlType type = array->getType();
    if (!isArray(type)) throw semantic_sql_error("cannot subscript type " + typeText(type) + ", as it is not an array");
    bool slice = false;
    for (size_t i = 1; i < n.children.size(); ++i) slice = slice || n.children[i].kind == Kind::Slice;
    std::vector<exp_op_t> arguments;
    arguments.push_back(std::move(array));
    auto bound = [&](const Node & b, int32_t omitted) -> exp_op_t {
        if (b.kind == Kind::Omitted) {
            Node literal;
            literal.kind = Kind::Literal;
            literal.value = std::to_string(omitted);
            return constant(literal, Sql::getIntegerTy());
        }
        return integerArgument(b, "an array subscript");
    };
    for (size_t i = 1; i < n.children.size(); ++i) {
        const Node & index = n.children[i];
        if (!slice) {
            arguments.push_back(integerArgument(index, "an array subscript"));
        } else if (index.kind == Kind::Slice) {
            arguments.push_back(bound(index.children[0], INT32_MIN));
            arguments.push_back(bound(index.children[1], INT32_MAX));
        } else {
            // a subscript among slices is the slice from 1
            Node one;
            one.kind = Kind::Literal;
            one.value = "1";
            arguments.push_back(constant(one, Sql::getIntegerTy()));
            arguments.push_back(integerArgument(index, "an array subscript"));
        }
    }
    if (slice) return std::make_unique<Expressions::ArrayFunction>(Function::Slice, Sql::toNullableTy(type), std::move(arguments));
    return std::make_unique<Expressions::ArrayFunction>(Function::Subscript, Sql::getElementTy(type), std::move(arguments));
}

/// An array argument and element arguments of a polymorphic function: the array type from whichever
/// is not a constant; constants take it
exp_op_t ExpressionAnalyser::polymorphic(const std::string & name, const std::vector<const Node *> & arrays,
                                         const std::vector<const Node *> & elements, std::vector<exp_op_t> & arrayOut,
                                         std::vector<exp_op_t> & elementOut, SqlType & arrayType)
{
    arrayType = Sql::getUnknownTy();
    std::vector<exp_op_t> analysedArrays(arrays.size()), analysedElements(elements.size());
    for (size_t i = 0; i < arrays.size(); ++i) {
        if (isLiteral(*arrays[i]) || isConstantArray(*arrays[i])) continue;
        analysedArrays[i] = analyse(*arrays[i]);
        SqlType t = analysedArrays[i]->getType();
        if (!isArray(t)) throw semantic_sql_error(name + " takes an array, not " + typeText(t));
        if (arrayType.typeID == TypeID::UnknownID) arrayType = Sql::toNotNullableTy(t);
        else if (!Sql::equals(arrayType, t, Sql::SqlTypeEqualsMode::WithoutNullable)) {
            throw semantic_sql_error(name + " takes arrays of one type, not " + typeText(arrayType) + " and " + typeText(t));
        }
    }
    if (arrayType.typeID == TypeID::UnknownID) {
        for (size_t i = 0; i < elements.size(); ++i) {
            if (isLiteral(*elements[i])) continue;
            analysedElements[i] = analyse(*elements[i]);
            arrayType = Sql::getArrayTy(Sql::toNotNullableTy(analysedElements[i]->getType()));
            break;
        }
    }
    if (arrayType.typeID == TypeID::UnknownID) {
        // constants only: the elements' own type, or that of a constant array
        for (auto * e : elements) if (!isNullLiteral(*e)) { arrayType = Sql::getArrayTy(literalType(*e)); break; }
        for (auto * a : arrays) if (arrayType.typeID == TypeID::UnknownID && isConstantArray(*a)) arrayType = arrayConstructor(*a, nullptr)->getType();
    }
    if (arrayType.typeID == TypeID::UnknownID) throw semantic_sql_error("could not determine the type of the arguments of " + name);
    SqlType elementType = Sql::toNotNullableTy(Sql::getElementTy(arrayType));
    for (size_t i = 0; i < arrays.size(); ++i) {
        if (!analysedArrays[i]) analysedArrays[i] = analyse(*arrays[i], &arrayType);
        arrayOut.push_back(std::move(analysedArrays[i]));
    }
    for (size_t i = 0; i < elements.size(); ++i) {
        if (!analysedElements[i]) analysedElements[i] = analyse(*elements[i], isLiteral(*elements[i]) ? &elementType : nullptr);
        elementOut.push_back(coerce(std::move(analysedElements[i]), elementType, name));
    }
    return nullptr;
}

exp_op_t ExpressionAnalyser::textArgument(const Node & n, const std::string & what)
{
    SqlType text = Sql::getTextTy();
    exp_op_t e = analyse(n, isLiteral(n) ? &text : nullptr);
    if (!isString(e->getType()) && e->getType().typeID != TypeID::UnknownID) throw semantic_sql_error(what + " takes text, not " + typeText(e->getType()));
    if (e->getType().typeID == TypeID::UnknownID) return coerce(std::move(e), text, what);
    return e;
}

/// A number or an array of numbers of linear algebra: a constant number is a double precision, a quoted
/// constant '{...}' an array of them
exp_op_t ExpressionAnalyser::numericArgument(const Node & n, const std::string & what)
{
    if (isLiteral(n)) {
        const bool array = n.quoted && !n.value.empty() && (n.value[0] == '{' || n.value[0] == '[');
        SqlType type = array ? Sql::getArrayTy(Sql::getDoubleTy()) : Sql::getDoubleTy();
        return analyse(n, &type);
    }
    exp_op_t e = analyse(n);
    SqlType t = e->getType();
    if (!isNumber(isArray(t) ? Sql::getElementTy(t) : t)) {
        throw semantic_sql_error(what + " takes numbers or arrays of numbers, not " + typeText(t));
    }
    return e;
}

/// The operators of linear algebra: + - * / ^ of arrays (element by element, also with a
/// number), ** (matrix product), @ (absolute values), and ^ of numbers; nullptr for other arithmetic
exp_op_t ExpressionAnalyser::arrayArithmetic(const Node & n)
{
    const std::string & op = n.name;
    std::function<bool(const Node &)> arrayLike = [&](const Node & c) {
        if (c.kind == Kind::Array) return true;
        if (isLiteral(c)) return c.quoted && !c.value.empty() && (c.value[0] == '{' || c.value[0] == '[');
        // arithmetic is of arrays if an operand is (without its analysis, which would repeat per level)
        if (c.kind == Kind::Operator && (c.name == "+" || c.name == "-" || c.name == "*" || c.name == "/" || c.name == "^" || c.name == "neg" || c.name == "@")) {
            return std::any_of(c.children.begin(), c.children.end(), arrayLike);
        }
        return isArray(analyse(c)->getType());
    };
    auto code = [&](int32_t value) {
        Node literal;
        literal.kind = Kind::Literal;
        literal.value = std::to_string(value);
        return constant(literal, Sql::getIntegerTy());
    };
    const SqlType doubles = Sql::getArrayTy(Sql::getDoubleTy(), true), number = Sql::getDoubleTy(true);
    const std::string what = "operator " + op;
    std::vector<exp_op_t> arguments;
    if (op == "@" || op == "neg") {
        const bool array = arrayLike(n.children[0]);
        if (op == "neg" && !array) return nullptr;
        arguments.push_back(numericArgument(n.children[0], what));
        if (op == "@") {
            arguments.push_back(code(static_cast<int32_t>(MapOp::Abs)));
            return std::make_unique<Expressions::ArrayFunction>(Function::Map, array ? doubles : number, std::move(arguments));
        }
        // - a is 0 - a
        Node zero;
        zero.kind = Kind::Literal;
        zero.value = "0";
        arguments.insert(arguments.begin(), constant(zero, Sql::getDoubleTy()));
        arguments.push_back(code(static_cast<int32_t>(ElementwiseOp::Sub)));
        return std::make_unique<Expressions::ArrayFunction>(Function::Elementwise, doubles, std::move(arguments));
    }
    const bool leftArray = arrayLike(n.children[0]), rightArray = arrayLike(n.children[1]);
    if (op == "**") {
        if (!leftArray || !rightArray) throw semantic_sql_error("operator ** (matrix product) takes two arrays");
        arguments.push_back(numericArgument(n.children[0], what));
        arguments.push_back(numericArgument(n.children[1], what));
        return std::make_unique<Expressions::ArrayFunction>(Function::MatrixProduct, doubles, std::move(arguments));
    }
    if (!leftArray && !rightArray && op != "^") return nullptr;
    const ElementwiseOp e = op == "+" ? ElementwiseOp::Add : op == "-" ? ElementwiseOp::Sub : op == "*" ? ElementwiseOp::Mul :
                            op == "/" ? ElementwiseOp::Div : ElementwiseOp::Pow;
    arguments.push_back(numericArgument(n.children[0], what));
    arguments.push_back(numericArgument(n.children[1], what));
    arguments.push_back(code(static_cast<int32_t>(e)));
    return std::make_unique<Expressions::ArrayFunction>(Function::Elementwise, leftArray || rightArray ? doubles : number, std::move(arguments));
}

/// The functions of linear algebra; nullptr for other functions
exp_op_t ExpressionAnalyser::linearAlgebraFunction(const Node & n)
{
    static const std::set<std::string> names = {"transpose", "kroneckerproduct", "sig", "relu", "relup", "tanh", "abs",
                                                "softmax", "softmaxcce", "softmaxccep", "highestposition", "unbroadcast",
                                                "exp", "ln", "log", "sqrt", "sin", "cos"};
    const std::string & name = n.name;
    if (names.count(name) == 0) return nullptr;
    if (name == "log" && n.children.size() == 2) {
        // log(b, x) is ln(x) / ln(b)
        Node ln = n, base = n, quotient;
        ln.name = base.name = "ln";
        ln.children = {n.children[1]};
        base.children = {n.children[0]};
        quotient.kind = Kind::Operator;
        quotient.name = "/";
        quotient.children = {ln, base};
        return analyse(quotient);
    }
    const size_t argc = name == "kroneckerproduct" || name == "softmaxcce" || name == "softmaxccep" || name == "unbroadcast" ? 2 : 1;
    if (n.children.size() != argc) throw semantic_sql_error("function " + name + " takes " + std::to_string(argc) + " argument" + (argc > 1 ? "s" : ""));
    const SqlType doubles = Sql::getArrayTy(Sql::getDoubleTy(), true);
    std::vector<exp_op_t> arguments;
    auto array = [&](const Node & c) {
        exp_op_t e = numericArgument(c, "function " + name);
        if (!isArray(e->getType())) throw semantic_sql_error("function " + name + " takes an array, not " + typeText(e->getType()));
        return e;
    };
    auto call = [&](Function f, SqlType type) -> exp_op_t {
        return std::make_unique<Expressions::ArrayFunction>(f, type, std::move(arguments));
    };
    if (name == "transpose") {
        // of any element type: it moves elements only
        std::vector<exp_op_t> arrays, elements;
        SqlType type;
        polymorphic(name, {&n.children[0]}, {}, arrays, elements, type);
        arguments.push_back(std::move(arrays.front()));
        return call(Function::Transpose, Sql::toNullableTy(type));
    }
    if (name == "kroneckerproduct" || name == "softmaxcce" || name == "softmaxccep") {
        arguments.push_back(array(n.children[0]));
        arguments.push_back(array(n.children[1]));
        if (name == "kroneckerproduct") return call(Function::Kronecker, doubles);
        return name == "softmaxcce" ? call(Function::SoftmaxCce, Sql::getDoubleTy(true)) : call(Function::SoftmaxCceP, doubles);
    }
    if (name == "unbroadcast") {
        // to the shape of x: nothing to do if both are arrays or both numbers
        exp_op_t g = numericArgument(n.children[0], "function " + name), x = numericArgument(n.children[1], "function " + name);
        if (isArray(g->getType()) == isArray(x->getType())) return g;
        const bool toArray = isArray(x->getType());
        arguments.push_back(std::move(g));
        arguments.push_back(std::move(x));
        return call(Function::Unbroadcast, toArray ? doubles : Sql::getDoubleTy(true));
    }
    if (name == "softmax" || name == "highestposition") {
        arguments.push_back(array(n.children[0]));
        return name == "softmax" ? call(Function::Softmax, doubles) : call(Function::HighestPosition, Sql::getIntegerTy(true));
    }
    // of each element, or of a number
    exp_op_t x = numericArgument(n.children[0], "function " + name);
    const bool isArrayArgument = isArray(x->getType());
    static const std::map<std::string, MapOp> maps = {{"abs", MapOp::Abs}, {"sig", MapOp::Sig}, {"relu", MapOp::Relu}, {"relup", MapOp::ReluP},
                                                      {"tanh", MapOp::Tanh}, {"exp", MapOp::Exp}, {"ln", MapOp::Ln}, {"log", MapOp::Log10},
                                                      {"sqrt", MapOp::Sqrt}, {"sin", MapOp::Sin}, {"cos", MapOp::Cos}};
    const MapOp op = maps.at(name);
    Node literal;
    literal.kind = Kind::Literal;
    literal.value = std::to_string(static_cast<int32_t>(op));
    arguments.push_back(std::move(x));
    arguments.push_back(constant(literal, Sql::getIntegerTy()));
    return call(Function::Map, isArrayArgument ? doubles : Sql::getDoubleTy(true));
}

/// \returns The column (or parameter) of lambda type that the call names, or nullptr
iu_p_t ExpressionAnalyser::lambdaColumn(const Node & n)
{
    const std::string & spelled = n.table.empty() ? n.name : n.table;
    const size_t point = spelled.find('.');
    iu_p_t iu = point == std::string::npos ? _resolve("", spelled) : _resolve(spelled.substr(0, point), spelled.substr(point + 1));
    return iu != nullptr && iu->sqlType.typeID == TypeID::LambdaID ? iu : nullptr;
}

/// A call of a lambda with the arguments from \p first on
exp_op_t ExpressionAnalyser::lambdaCall(exp_op_t lambda, const std::vector<Node> & nodes, size_t first)
{
    const Lambdas::Signature & types = Lambdas::signature(lambda->getType());
    if (nodes.size() - first != types.parameters.size()) {
        throw semantic_sql_error("a lambda of type " + types.text + " is called with " + std::to_string(nodes.size() - first) + " arguments");
    }
    std::vector<exp_op_t> arguments;
    std::vector<SqlType> open;
    bool partial = false, nullable = lambda->getType().nullable;
    for (size_t i = 0; i < types.parameters.size(); ++i) {
        const Node & n = nodes[first + i];
        const SqlType type = types.parameters[i];
        if (n.kind == Kind::Placeholder) {
            partial = true;
            open.push_back(type);
            arguments.push_back(nullptr);
            continue;
        }
        const bool takesType = isLiteral(n) || isConstantArray(n) || n.kind == Kind::Lambda;
        exp_op_t argument = coerce(analyse(n, takesType ? &type : nullptr), type, "argument " + std::to_string(i + 1) + " of a lambda of type " + types.text);
        if (type.typeID == TypeID::LambdaID) nullable = nullable || argument->getType().nullable;
        arguments.push_back(std::move(argument));
    }
    const SqlType result = partial ? Lambdas::lambdaType(open, types.result) : types.result;
    return std::make_unique<Expressions::LambdaCall>(std::move(lambda), std::move(arguments), partial && !nullable ? result : Sql::toNullableTy(result));
}

/// (lambda(x, y)(body))(a, b): the body over the values of the arguments
exp_op_t ExpressionAnalyser::apply(const Node & n)
{
    const Node & lambda = n.children.front();
    if (lambda.value.empty()) throw semantic_sql_error("a lambda that is called needs its types, as in CAST(lambda(x)(x + 1) AS lambda(float8 -> float8))(2)");
    exp_op_t called = analyse(lambda);
    const Lambdas::Signature & types = Lambdas::signature(called->getType());
    const bool open = std::any_of(n.children.begin(), n.children.end(), [](const Node & c) { return c.kind == Kind::Placeholder; });
    if (open || types.higherOrder || types.result.typeID == TypeID::LambdaID) return lambdaCall(std::move(called), n.children, 1);
    if (n.children.size() - 1 != types.parameters.size()) return lambdaCall(std::move(called), n.children, 1); // the error

    std::vector<std::unique_ptr<InformationUnit>> attributes;
    std::vector<exp_op_t> values;
    std::map<std::string, iu_p_t> names;
    for (size_t i = 0; i < types.parameters.size(); ++i) {
        const Node & argument = n.children[i + 1];
        const SqlType type = types.parameters[i];
        values.push_back(coerce(analyse(argument, isLiteral(argument) || isConstantArray(argument) ? &type : nullptr), type, "argument " + std::to_string(i + 1) + " of a lambda of type " + types.text));
        auto iu = std::make_unique<InformationUnit>();
        iu->iuType = InformationUnit::Type::ValueRef;
        iu->sqlType = values.back()->getType();
        iu->columnInformation = nullptr;
        iu->scanUID = 0;
        names[lambda.children[i].name] = iu.get();
        attributes.push_back(std::move(iu));
    }
    ExpressionAnalyser analyser([&](const std::string & table, const std::string & name) -> iu_p_t {
        auto found = table.empty() ? names.find(name) : names.end();
        return found == names.end() ? nullptr : found->second;
    }, true);
    exp_op_t body = analyser.analyseValue(lambda.children.back(), types.result, "the result of the lambda");
    return std::make_unique<Expressions::Let>(std::move(attributes), std::move(values), std::move(body));
}

exp_op_t ExpressionAnalyser::function(const Node & n)
{
    // a parameter of a lambda hides functions of its name; otherwise only t.f( ... ) is surely a column
    if (_lambda || n.name.find('.') != std::string::npos) {
        if (iu_p_t iu = lambdaColumn(n)) return lambdaCall(std::make_unique<Expressions::Identifier>(iu), n.children, 0);
    }
    if (exp_op_t e = linearAlgebraFunction(n)) return e;
    const std::string & name = n.name;
    if (name == "coalesce") {
        if (n.children.empty()) throw semantic_sql_error("function coalesce takes at least one argument");
        std::vector<const Node *> nodes;
        for (auto & c : n.children) nodes.push_back(&c);
        SqlType common;
        std::vector<exp_op_t> arguments = unified(nodes, "COALESCE", common);
        return std::make_unique<Expressions::Coalesce>(common, std::move(arguments));
    }
    if (name == "greatest" || name == "least") {
        const std::string what = name == "greatest" ? "GREATEST" : "LEAST";
        if (n.children.empty()) throw semantic_sql_error("function " + name + " takes at least one argument");
        std::vector<const Node *> nodes;
        for (auto & c : n.children) nodes.push_back(&c);
        SqlType common;
        std::vector<exp_op_t> arguments = unified(nodes, what, common);
        if (isArray(common) || common.typeID == TypeID::LambdaID) throw semantic_sql_error(what + " does not take " + typeText(common));
        // NULL only if all arguments are
        if (std::any_of(arguments.begin(), arguments.end(), [](const exp_op_t & e) { return !e->getType().nullable; })) common = Sql::toNotNullableTy(common);
        return std::make_unique<Expressions::Extreme>(common, name == "greatest", std::move(arguments));
    }
    if (exp_op_t e = numberFunction(n)) return e;
    const size_t argc = n.children.size();
    auto arity = [&](size_t low, size_t high) {
        if (argc < low || argc > high) throw semantic_sql_error("function " + name + " takes " + std::to_string(low) +
                                                                (high > low ? " to " + std::to_string(high) : "") + " arguments");
    };
    auto call = [](Function f, SqlType type, std::vector<exp_op_t> arguments) -> exp_op_t {
        return std::make_unique<Expressions::ArrayFunction>(f, type, std::move(arguments));
    };
    auto arrayOnly = [&](const Node & a) {
        std::vector<exp_op_t> arrays, elements;
        SqlType type;
        polymorphic(name, {&a}, {}, arrays, elements, type);
        return std::move(arrays.front());
    };
    if (sqlExpressions::isAggregate(name)) throw semantic_sql_error("aggregate functions are not allowed here (" + name + ")");
    if (name == "random") {
        arity(0, 0);
        return std::make_unique<Expressions::Random>();
    }
    if (name == "cardinality" || name == "array_ndims" || name == "array_dims") {
        arity(1, 1);
        std::vector<exp_op_t> arguments;
        arguments.push_back(arrayOnly(n.children[0]));
        if (name == "array_dims") return call(Function::Dims, Sql::getTextTy(true), std::move(arguments));
        return call(name == "cardinality" ? Function::Cardinality : Function::Ndims, Sql::getIntegerTy(true), std::move(arguments));
    }
    if (name == "array_length" || name == "array_lower" || name == "array_upper") {
        arity(2, 2);
        std::vector<exp_op_t> arguments;
        arguments.push_back(arrayOnly(n.children[0]));
        arguments.push_back(integerArgument(n.children[1], name));
        Function f = name == "array_length" ? Function::Length : name == "array_lower" ? Function::Lower : Function::Upper;
        return call(f, Sql::getIntegerTy(true), std::move(arguments));
    }
    if (name == "trim_array") {
        arity(2, 2);
        std::vector<exp_op_t> arguments;
        arguments.push_back(arrayOnly(n.children[0]));
        SqlType type = Sql::toNullableTy(arguments.front()->getType());
        arguments.push_back(integerArgument(n.children[1], name));
        return call(Function::Trim, type, std::move(arguments));
    }
    if (name == "array_append" || name == "array_prepend" || name == "array_remove" || name == "array_replace" ||
        name == "array_position" || name == "array_positions" || name == "array_cat") {
        std::vector<const Node *> arrays, elements;
        if (name == "array_append" || name == "array_remove" || name == "array_positions") { arity(2, 2); arrays = {&n.children[0]}; elements = {&n.children[1]}; }
        else if (name == "array_prepend") { arity(2, 2); elements = {&n.children[0]}; arrays = {&n.children[1]}; }
        else if (name == "array_replace") { arity(3, 3); arrays = {&n.children[0]}; elements = {&n.children[1], &n.children[2]}; }
        else if (name == "array_position") { arity(2, 3); arrays = {&n.children[0]}; elements = {&n.children[1]}; }
        else { arity(2, 2); arrays = {&n.children[0], &n.children[1]}; }
        std::vector<exp_op_t> arrayArgs, elementArgs, arguments;
        SqlType type;
        polymorphic(name, arrays, elements, arrayArgs, elementArgs, type);
        if (name == "array_prepend") {
            arguments.push_back(std::move(elementArgs[0]));
            arguments.push_back(std::move(arrayArgs[0]));
        } else {
            for (auto & a : arrayArgs) arguments.push_back(std::move(a));
            for (auto & e : elementArgs) arguments.push_back(std::move(e));
        }
        SqlType result = Sql::toNullableTy(type);
        if (name == "array_append") return call(Function::Append, result, std::move(arguments));
        if (name == "array_prepend") return call(Function::Prepend, result, std::move(arguments));
        if (name == "array_cat") return call(Function::Cat, result, std::move(arguments));
        if (name == "array_remove") return call(Function::Remove, result, std::move(arguments));
        if (name == "array_replace") return call(Function::Replace, result, std::move(arguments));
        if (name == "array_positions") return call(Function::Positions, Sql::getArrayTy(Sql::getIntegerTy(), true), std::move(arguments));
        if (argc == 3) arguments.push_back(integerArgument(n.children[2], name));
        return call(Function::Position, Sql::getIntegerTy(true), std::move(arguments));
    }
    if (name == "array_fill") {
        arity(2, 3);
        std::vector<exp_op_t> arguments;
        if (isNullLiteral(n.children[0])) throw semantic_sql_error("could not determine the type of the elements of array_fill");
        arguments.push_back(analyse(n.children[0]));
        SqlType element = Sql::toNotNullableTy(arguments.front()->getType());
        SqlType integers = Sql::getArrayTy(Sql::getIntegerTy());
        for (size_t i = 1; i < argc; ++i) {
            exp_op_t dims = analyse(n.children[i], &integers);
            if (!Sql::equals(dims->getType(), integers, Sql::SqlTypeEqualsMode::WithoutNullable)) throw semantic_sql_error("array_fill takes integer[] dimensions");
            arguments.push_back(std::move(dims));
        }
        return call(Function::Fill, Sql::getArrayTy(element, true), std::move(arguments));
    }
    if (name == "array_to_string") {
        arity(2, 3);
        std::vector<exp_op_t> arguments;
        arguments.push_back(arrayOnly(n.children[0]));
        for (size_t i = 1; i < argc; ++i) arguments.push_back(textArgument(n.children[i], name));
        return call(Function::ToString, Sql::getTextTy(true), std::move(arguments));
    }
    if (name == "string_to_array") {
        arity(2, 3);
        std::vector<exp_op_t> arguments;
        for (size_t i = 0; i < argc; ++i) arguments.push_back(textArgument(n.children[i], name));
        return call(Function::FromString, Sql::getArrayTy(Sql::getTextTy(), true), std::move(arguments));
    }
    // the functions of strings: their arguments, t (text) or i (integer), the first optional ones after a '['
    struct StringFunction { Function f; std::string arguments; TypeID result; };
    static const std::map<std::string, StringFunction> strings = {
            {"split_part", {Function::SplitPart, "tti", TypeID::TextID}}, {"upper", {Function::TextUpper, "t", TypeID::TextID}},
            {"lower", {Function::TextLower, "t", TypeID::TextID}}, {"length", {Function::CharLength, "t", TypeID::IntegerID}},
            {"char_length", {Function::CharLength, "t", TypeID::IntegerID}}, {"character_length", {Function::CharLength, "t", TypeID::IntegerID}},
            {"substr", {Function::Substring, "ti[i", TypeID::TextID}}, {"substring", {Function::Substring, "ti[i", TypeID::TextID}},
            {"strpos", {Function::Strpos, "tt", TypeID::IntegerID}}, {"replace", {Function::TextReplace, "ttt", TypeID::TextID}},
            {"btrim", {Function::BTrim, "t[t", TypeID::TextID}}, {"trim", {Function::BTrim, "t[t", TypeID::TextID}},
            {"ltrim", {Function::LTrim, "t[t", TypeID::TextID}}, {"rtrim", {Function::RTrim, "t[t", TypeID::TextID}},
            {"left", {Function::Left, "ti", TypeID::TextID}}, {"right", {Function::Right, "ti", TypeID::TextID}},
            {"repeat", {Function::Repeat, "ti", TypeID::TextID}}, {"reverse", {Function::Reverse, "t", TypeID::TextID}},
            {"starts_with", {Function::StartsWith, "tt", TypeID::BoolID}}};
    auto string = strings.find(name);
    if (string != strings.end()) {
        const std::string & kinds = string->second.arguments;
        const size_t optional = kinds.find('['), high = kinds.size() - (optional == std::string::npos ? 0 : 1);
        arity(optional == std::string::npos ? high : optional, high);
        std::string spelled = kinds;
        spelled.erase(std::remove(spelled.begin(), spelled.end(), '['), spelled.end());
        std::vector<exp_op_t> arguments;
        for (size_t i = 0; i < argc; ++i) {
            arguments.push_back(spelled[i] == 't' ? textArgument(n.children[i], name) : integerArgument(n.children[i], name));
        }
        TypeID result = string->second.result;
        SqlType type = result == TypeID::IntegerID ? Sql::getIntegerTy(true) : result == TypeID::BoolID ? Sql::getBoolTy(true) : Sql::getTextTy(true);
        return call(string->second.f, type, std::move(arguments));
    }
    if (name == "concat" || name == "concat_ws") {
        if (argc == 0 || (name == "concat_ws" && argc < 2)) throw semantic_sql_error("function " + name + " takes " + (name == "concat" ? "1" : "2") + " or more arguments");
        std::vector<exp_op_t> arguments;
        for (size_t i = 0; i < argc; ++i) arguments.push_back(anyText(n.children[i]));
        return call(name == "concat" ? Function::Concat : Function::ConcatWs, Sql::getTextTy(true), std::move(arguments));
    }
    if (iu_p_t iu = lambdaColumn(n)) return lambdaCall(std::make_unique<Expressions::Identifier>(iu), n.children, 0);
    throw semantic_sql_error("function " + name + " does not exist");
}

std::vector<exp_op_t> ExpressionAnalyser::unified(const std::vector<const Node *> & nodes, const std::string & what, SqlType & common)
{
    common = Sql::getUnknownTy();
    auto unify = [&](SqlType t) {
        if (t.typeID == TypeID::UnknownID) return;
        if (common.typeID == TypeID::UnknownID) { common = t; return; }
        if (!commonType(common, t, common)) throw semantic_sql_error(what + " types " + typeText(common) + " and " + typeText(t) + " cannot be matched");
    };
    std::vector<exp_op_t> expressions(nodes.size());
    for (size_t i = 0; i < nodes.size(); ++i) {
        if (isLiteral(*nodes[i])) continue;
        expressions[i] = analyse(*nodes[i]);
        unify(expressions[i]->getType());
    }
    for (const Node * c : nodes) {
        if (!isLiteral(*c)) continue;
        const SqlType own = literalType(*c);
        if (common.typeID == TypeID::UnknownID || (isNumber(common) && isNumber(own))) unify(own);
    }
    if (common.typeID == TypeID::UnknownID) common = Sql::getTextTy();
    common = Sql::toNullableTy(common);
    for (size_t i = 0; i < nodes.size(); ++i) {
        expressions[i] = coerce(expressions[i] ? std::move(expressions[i]) : analyse(*nodes[i], &common), common, what);
    }
    return expressions;
}

exp_op_t ExpressionAnalyser::booleanArgument(const Node & n, const std::string & what)
{
    const SqlType boolean = Sql::getBoolTy();
    exp_op_t e = analyse(n, isLiteral(n) ? &boolean : nullptr);
    if (e->getType().typeID != TypeID::BoolID && e->getType().typeID != TypeID::UnknownID) {
        throw semantic_sql_error("argument of " + what + " must be type boolean, not " + typeText(e->getType()));
    }
    return coerce(std::move(e), boolean, what);
}

exp_op_t ExpressionAnalyser::caseExpression(const Node & n)
{
    std::vector<exp_op_t> conditions;
    std::vector<const Node *> values;
    for (size_t i = 0; i + 1 < n.children.size(); i += 2) {
        conditions.push_back(booleanArgument(n.children[i], "CASE/WHEN"));
        values.push_back(&n.children[i + 1]);
    }
    Node null;
    null.value = Native::Sql::nullLiteral;
    values.push_back(n.children.size() % 2 == 1 ? &n.children.back() : &null);
    SqlType common;
    std::vector<exp_op_t> expressions = unified(values, "CASE", common);
    if (std::none_of(expressions.begin(), expressions.end(), [](const exp_op_t & e) { return e->getType().nullable; })) common = Sql::toNotNullableTy(common);
    return std::make_unique<Expressions::Case>(common, std::move(conditions), std::move(expressions));
}

exp_op_t ExpressionAnalyser::integerOperation(const Node & n)
{
    using Operation = Expressions::IntegerOperation::Operation;
    static const std::map<std::string, Operation> operations = {{"<<", Operation::ShiftLeft}, {">>", Operation::ShiftRight}, {"&", Operation::And},
                                                                {"|", Operation::Or}, {"#", Operation::Xor}, {"%", Operation::Modulo}};
    const Operation operation = operations.at(n.name);
    const std::string what = "operator " + n.name;
    // a count(*), a numeric without digits behind the point, is a bigint
    auto integer = [&](exp_op_t e) {
        const SqlType type = e->getType();
        if (type.typeID == TypeID::NumericID && type.numericLayout.precision == 0) {
            return Expressions::castIfNeeded(std::move(e), Sql::getLongIntegerTy(type.nullable), Sql::Casts::Context::Explicit);
        }
        if (type.typeID != TypeID::IntegerID && type.typeID != TypeID::LongIntegerID) throw semantic_sql_error(what + " takes integers, not " + typeText(type));
        return e;
    };
    if (operation == Operation::ShiftLeft || operation == Operation::ShiftRight) {
        exp_op_t left = analyse(n.children[0]);
        if (left->getType().typeID == TypeID::UnknownID) left = coerce(std::move(left), Sql::getIntegerTy(), what);
        left = integer(std::move(left));
        return std::make_unique<Expressions::IntegerOperation>(operation, std::move(left), integerArgument(n.children[1], what));
    }
    auto pair = typedPair(n.children[0], n.children[1], what);
    const SqlType type = pair.first->getType();
    if (operation == Operation::Modulo && type.typeID == TypeID::NumericID) {
        return std::make_unique<Expressions::IntegerOperation>(operation, std::move(pair.first), std::move(pair.second));
    }
    exp_op_t left = integer(std::move(pair.first)), right = integer(std::move(pair.second));
    return std::make_unique<Expressions::IntegerOperation>(operation, std::move(left), std::move(right));
}

exp_op_t ExpressionAnalyser::numberFunction(const Node & n)
{
    const std::string & name = n.name;
    const size_t argc = n.children.size();
    auto arity = [&](size_t low, size_t high) {
        if (argc < low || argc > high) throw semantic_sql_error("function " + name + " takes " + std::to_string(low) + (high > low ? " or " + std::to_string(high) : "") +
                                                                " argument" + (high > 1 ? "s" : ""));
    };
    auto operation = [&](const char * op) {
        arity(2, 2);
        Node operation;
        operation.kind = Kind::Operator;
        operation.name = op;
        operation.children = n.children;
        return analyse(operation);
    };
    if (name == "power" || name == "pow") return operation("^");
    if (name == "mod") return operation("%");
    static const std::map<std::string, MapOp> maps = {{"floor", MapOp::Floor}, {"ceil", MapOp::Ceil}, {"ceiling", MapOp::Ceil}, {"round", MapOp::Round},
                                                      {"trunc", MapOp::Trunc}, {"sign", MapOp::Sign}};
    auto map = maps.find(name);
    if (map == maps.end()) return nullptr;
    arity(1, name == "round" ? 2 : 1);
    if (name == "round") {
        // to digits behind the point, and of a numeric: as a numeric, half away from zero
        size_t digits = 0;
        if (argc == 2) {
            const Node & d = n.children[1];
            if (!isLiteral(d) || literalType(d).typeID != TypeID::IntegerID || std::stoi(d.value) < 0 || std::stoi(d.value) > 15) {
                throw semantic_sql_error("round takes a constant number of digits, from 0 to 15");
            }
            digits = std::stoul(d.value);
        }
        exp_op_t value = analyse(n.children[0]);
        const SqlType type = value->getType();
        if (argc == 2 && !isNumber(type) && type.typeID != TypeID::UnknownID) throw semantic_sql_error("function round takes numbers, not " + typeText(type));
        if (type.typeID == TypeID::NumericID || (argc == 2 && isNumber(type))) {
            return Expressions::castIfNeeded(std::move(value), Sql::getNumericTy(18, static_cast<uint8_t>(digits), type.nullable), Sql::Casts::Context::Explicit);
        }
    }
    exp_op_t x = numericArgument(n.children[0], "function " + name);
    const SqlType result = isArray(x->getType()) ? Sql::getArrayTy(Sql::getDoubleTy(), true) : Sql::getDoubleTy(true);
    Node code;
    code.value = std::to_string(static_cast<int32_t>(map->second));
    std::vector<exp_op_t> arguments;
    arguments.push_back(std::move(x));
    arguments.push_back(constant(code, Sql::getIntegerTy()));
    return std::make_unique<Expressions::ArrayFunction>(Function::Map, result, std::move(arguments));
}

exp_op_t ExpressionAnalyser::anyText(const Node & n)
{
    // a value of any type as its text, as concat and || take it
    SqlType text = Sql::getTextTy();
    exp_op_t e = analyse(n, isLiteral(n) ? &text : nullptr);
    SqlType type = e->getType();
    if (type.typeID == TypeID::UnknownID) return coerce(std::move(e), text, "a string");
    if (isString(type)) return e;
    return Expressions::castIfNeeded(std::move(e), Sql::getTextTy(type.nullable), Sql::Casts::Context::Explicit);
}

exp_op_t ExpressionAnalyser::operation(const Node & n)
{
    const std::string & op = n.name;
    auto condition = [&](const Node & c) { return booleanArgument(c, op == "not" ? "NOT" : op == "and" ? "AND" : "OR"); };
    if (op == "and") return std::make_unique<Expressions::And>(condition(n.children[0]), condition(n.children[1]));
    if (op == "or") return std::make_unique<Expressions::Or>(condition(n.children[0]), condition(n.children[1]));
    if (op == "not") return std::make_unique<Expressions::Not>(condition(n.children[0]));
    if (op == "is null" || op == "is not null") return std::make_unique<Expressions::IsNull>(analyse(n.children[0]), op == "is not null");
    if (op == "neg") {
        if (exp_op_t e = arrayArithmetic(n)) return e;
        exp_op_t e = analyse(n.children[0]);
        if (!isNumber(e->getType())) throw semantic_sql_error("unary minus takes a number");
        Node zero;
        zero.kind = Kind::Literal;
        zero.value = "0";
        return std::make_unique<Expressions::Subtraction>(constant(zero, e->getType()), std::move(e));
    }
    if (op == "**" || op == "^" || op == "@") return arrayArithmetic(n);
    if (op == "<<" || op == ">>" || op == "&" || op == "|" || op == "#" || op == "%") return integerOperation(n);
    if (op == "+" || op == "-" || op == "*" || op == "/") {
        if (exp_op_t e = arrayArithmetic(n)) return e;
        auto pair = typedPair(n.children[0], n.children[1], "operator " + op);
        if (!isNumber(pair.first->getType())) throw semantic_sql_error("operator " + op + " takes numbers, not " + typeText(pair.first->getType()));
        if (op == "+") return std::make_unique<Expressions::Addition>(std::move(pair.first), std::move(pair.second));
        if (op == "-") return std::make_unique<Expressions::Subtraction>(std::move(pair.first), std::move(pair.second));
        if (op == "*") return std::make_unique<Expressions::Multiplication>(std::move(pair.first), std::move(pair.second));
        return std::make_unique<Expressions::Division>(std::move(pair.first), std::move(pair.second));
    }
    if (op == "=" || op == "<>" || op == "<" || op == "<=" || op == ">" || op == ">=") {
        auto pair = typedPair(n.children[0], n.children[1], "operator " + op);
        using Mode = Expressions::ComparisonMode;
        Mode mode = op == "<" ? Mode::less : op == "<=" ? Mode::leq : op == ">" ? Mode::gtr : op == ">=" ? Mode::geq : Mode::eq;
        exp_op_t comparison = std::make_unique<Expressions::Comparison>(mode, std::move(pair.first), std::move(pair.second));
        if (op == "<>") return std::make_unique<Expressions::Not>(std::move(comparison));
        return comparison;
    }
    if (op == "@>" || op == "<@" || op == "&&") {
        std::vector<exp_op_t> arrays, elements;
        SqlType type;
        polymorphic("operator " + op, {&n.children[0], &n.children[1]}, {}, arrays, elements, type);
        Function f = op == "@>" ? Function::Contains : op == "<@" ? Function::ContainedBy : Function::Overlaps;
        return std::make_unique<Expressions::ArrayFunction>(f, Sql::getBoolTy(true), std::move(arrays));
    }
    if (op == "||") {
        // array || array, array || element, element || array: by the types; as PostgreSQL, a quoted constant beside an array is an array if spelled as one, else an element, and text beside anything else
        const Node & l = n.children[0], & r = n.children[1];
        auto arrayLike = [&](const Node & c, const Node & other) {
            if (c.kind == Kind::Array) return true;
            if (!isLiteral(c)) return isArray(analyse(c)->getType());
            const bool besideArray = other.kind == Kind::Array || (!isLiteral(other) && isArray(analyse(other)->getType()));
            return besideArray && c.quoted && !c.value.empty() && (c.value[0] == '{' || (c.value[0] == '[' && c.value.find("]={") != std::string::npos));
        };
        bool leftArray = arrayLike(l, r), rightArray = arrayLike(r, l);
        if (!leftArray && !rightArray) {
            // the concatenation of strings, also of a string and the text of another value
            std::vector<exp_op_t> parts;
            parts.push_back(anyText(l));
            parts.push_back(anyText(r));
            return std::make_unique<Expressions::ArrayFunction>(Function::ConcatOp, Sql::getTextTy(true), std::move(parts));
        }
        std::vector<exp_op_t> arrayArgs, elementArgs, arguments;
        SqlType type;
        if (leftArray && rightArray) {
            polymorphic("operator ||", {&l, &r}, {}, arrayArgs, elementArgs, type);
            return std::make_unique<Expressions::ArrayFunction>(Function::Cat, Sql::toNullableTy(type), std::move(arrayArgs));
        }
        if (leftArray) {
            polymorphic("operator ||", {&l}, {&r}, arrayArgs, elementArgs, type);
            arguments.push_back(std::move(arrayArgs[0]));
            arguments.push_back(std::move(elementArgs[0]));
            return std::make_unique<Expressions::ArrayFunction>(Function::Append, Sql::toNullableTy(type), std::move(arguments));
        }
        polymorphic("operator ||", {&r}, {&l}, arrayArgs, elementArgs, type);
        arguments.push_back(std::move(elementArgs[0]));
        arguments.push_back(std::move(arrayArgs[0]));
        return std::make_unique<Expressions::ArrayFunction>(Function::Prepend, Sql::toNullableTy(type), std::move(arguments));
    }
    throw semantic_sql_error("operator " + op + " does not exist");
}

exp_op_t ExpressionAnalyser::analyseCondition(const Node & n)
{
    SqlType boolean = Sql::getBoolTy();
    exp_op_t e = analyse(n, isLiteral(n) ? &boolean : nullptr);
    if (e->getType().typeID != TypeID::BoolID) {
        throw semantic_sql_error("argument of WHERE must be type boolean, not " + typeText(e->getType()));
    }
    return e;
}

exp_op_t ExpressionAnalyser::analyseValue(const Node & n, SqlType target, const std::string & column)
{
    // a constant in the type of the column
    exp_op_t e = analyse(n, isLiteral(n) || n.kind == Kind::Array || n.kind == Kind::Lambda ? &target : nullptr);
    SqlType type = e->getType();
    if (type.typeID == TypeID::UnknownID) return coerce(std::move(e), target, "column '" + column + "'");
    if (Sql::Casts::canCast(type, target, Sql::Casts::Context::Assignment)) {
        return Expressions::castIfNeeded(std::move(e), target, Sql::Casts::Context::Assignment);
    }
    if (!Sql::equals(type, target, Sql::SqlTypeEqualsMode::WithoutNullable)) {
        throw semantic_sql_error("column '" + column + "' is of type " + typeText(target) + ", but the expression is of type " + typeText(type));
    }
    return e;
}

} // namespace semanticalAnalysis
