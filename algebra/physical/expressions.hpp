
#pragma once

#include <memory>
#include <iostream>
#include <stack>
#include <vector>
#include <string>
#include <unordered_map>

#include "algebra/logical/expressions.hpp"
#include "algebra/physical/Operator.hpp"
#include "codegen/CodeGen.hpp"
#include "foundations/InformationUnit.hpp"
#include "semanticAnalyser/Lambda.hpp"
#include "sql/SqlUtils.hpp"
#include "sql/SqlType.hpp"
#include "sql/SqlValues.hpp"
#include "sql/SqlCasts.hpp"
#include "sql/SqlOperators.hpp"

namespace Algebra {
namespace Physical {
namespace Expressions {

/// code generation expression base class
class Expression {
public:
    Expression(Sql::SqlType type) :
            _type(type)
    { }

    virtual ~Expression() { }

    virtual Sql::value_op_t evaluate(const iu_value_mapping_t & values) = 0;

    virtual Sql::SqlType getType() const final { return _type; }

private:
    const Sql::SqlType _type;
};

using exp_op_t = std::unique_ptr<Expression>;
using physical_exp_op_t = exp_op_t;

class UnaryOperator : public Expression {
public:
    exp_op_t _child;

    ~UnaryOperator() override { }

protected:
    UnaryOperator(Sql::SqlType type, exp_op_t child) :
            Expression(type),
            _child(std::move(child))
    { }
};

class Cast : public UnaryOperator {
public:
    Sql::Casts::Context _context;

    Cast(exp_op_t child, Sql::SqlType destType, Sql::Casts::Context context = Sql::Casts::Context::Explicit) :
            UnaryOperator(destType, std::move(child)),
            _context(context)
    { }

    ~Cast() override { }

    Sql::value_op_t evaluate(const iu_value_mapping_t & values) override
    {
        auto value = _child->evaluate(values);
        return Sql::Casts::cast(*value, getType(), _context);
    }
};

class Not : public UnaryOperator {
public:
    Not(Sql::SqlType type, exp_op_t child) :
            UnaryOperator(type, std::move(child))
    {
        assert(_child->getType().typeID == Sql::SqlType::TypeID::BoolID);
    }

    ~Not() override { }

    Sql::value_op_t evaluate(const iu_value_mapping_t & values) override
    {
        auto value = _child->evaluate(values);
        return Sql::Operators::sqlNot(*value);
    }
};

/// IS NULL, or IS NOT NULL if negated
class IsNull : public UnaryOperator {
public:
    IsNull(exp_op_t child, bool negated) :
            UnaryOperator(Sql::getBoolTy(false), std::move(child)),
            _negated(negated)
    { }

    ~IsNull() override { }

    Sql::value_op_t evaluate(const iu_value_mapping_t & values) override
    {
        auto value = _child->evaluate(values);
        cg_bool_t isNull = Sql::Utils::isNull(*value);
        return Sql::Bool::fromRawValues({ (_negated ? !isNull : isNull).llvmValue });
    }

private:
    bool _negated;
};

class BinaryOperator : public Expression {
public:
    exp_op_t _left;
    exp_op_t _right;

    ~BinaryOperator() override { }

protected:
    BinaryOperator(Sql::SqlType type, exp_op_t left, exp_op_t right) :
            Expression(type),
            _left(std::move(left)), _right(std::move(right))
    { }
};

class And : public BinaryOperator {
public:
    And(Sql::SqlType type, exp_op_t left, exp_op_t right) :
            BinaryOperator(type, std::move(left), std::move(right))
    {
        // TODO null values?
        assert(type.typeID == Sql::SqlType::TypeID::BoolID && type.typeID == Sql::SqlType::TypeID::BoolID);
    }

     ~And() override { }

    Sql::value_op_t evaluate(const iu_value_mapping_t & values) override
    {
        auto lhs = _left->evaluate(values);
        auto rhs = _right->evaluate(values);
        auto result = Sql::Operators::sqlAnd(*lhs, *rhs);
        assert(Sql::equals(result->type, getType(), Sql::SqlTypeEqualsMode::Full));
        return result;
    }
};

class Or : public BinaryOperator {
public:
    Or(Sql::SqlType type, exp_op_t left, exp_op_t right) :
            BinaryOperator(type, std::move(left), std::move(right))
    {
        // TODO null values?
        assert(type.typeID == Sql::SqlType::TypeID::BoolID && type.typeID == Sql::SqlType::TypeID::BoolID);
    }

     ~Or() override { }

    Sql::value_op_t evaluate(const iu_value_mapping_t & values) override
    {
        auto lhs = _left->evaluate(values);
        auto rhs = _right->evaluate(values);
        auto result = Sql::Operators::sqlOr(*lhs, *rhs);
        assert(Sql::equals(result->type, getType(), Sql::SqlTypeEqualsMode::Full));
        return result;
    }
};

class Addition : public BinaryOperator {
public:
    Addition(Sql::SqlType type, exp_op_t left, exp_op_t right) :
            BinaryOperator(type, std::move(left), std::move(right))
    {
        assert(type.typeID == _left->getType().typeID && type.typeID == _right->getType().typeID);
    }

     ~Addition() override { }

    Sql::value_op_t evaluate(const iu_value_mapping_t & values) override
    {
        auto lhs = _left->evaluate(values);
        auto rhs = _right->evaluate(values);
        auto result = Sql::Operators::sqlAdd(*lhs, *rhs);
        assert(Sql::equals(result->type, getType(), Sql::SqlTypeEqualsMode::Full));
        return result;
    }
};

class Subtraction : public BinaryOperator {
public:
    Subtraction(Sql::SqlType type, exp_op_t left, exp_op_t right) :
            BinaryOperator(type, std::move(left), std::move(right))
    {
        assert(type.typeID == _left->getType().typeID && type.typeID == _right->getType().typeID);
    }

    ~Subtraction() override { }

    Sql::value_op_t evaluate(const iu_value_mapping_t & values) override
    {
        auto lhs = _left->evaluate(values);
        auto rhs = _right->evaluate(values);
        auto result = Sql::Operators::sqlSub(*lhs, *rhs);
        assert(Sql::equals(result->type, getType(), Sql::SqlTypeEqualsMode::Full));
        return result;
    }
};

class Multiplication : public BinaryOperator {
public:
    Multiplication(Sql::SqlType type, exp_op_t left, exp_op_t right) :
            BinaryOperator(type, std::move(left), std::move(right))
    {
        assert(type.typeID == _left->getType().typeID && type.typeID == _right->getType().typeID);
    }

    ~Multiplication() override { }

    Sql::value_op_t evaluate(const iu_value_mapping_t & values) override
    {
        auto lhs = _left->evaluate(values);
        auto rhs = _right->evaluate(values);
        auto result = Sql::Operators::sqlMul(*lhs, *rhs);
        assert(Sql::equals(result->type, getType(), Sql::SqlTypeEqualsMode::Full));
        return result;
    }
};

class Division : public BinaryOperator {
public:
    Division(Sql::SqlType type, exp_op_t left, exp_op_t right) :
            BinaryOperator(type, std::move(left), std::move(right))
    {
        assert(type.typeID == _left->getType().typeID && type.typeID == _right->getType().typeID);
    }

    ~Division() override { }

    Sql::value_op_t evaluate(const iu_value_mapping_t & values) override
    {
        auto lhs = _left->evaluate(values);
        auto rhs = _right->evaluate(values);
        auto result = Sql::Operators::sqlDiv(*lhs, *rhs);
        assert(Sql::equals(result->type, getType(), Sql::SqlTypeEqualsMode::Full));
        return result;
    }
};

using ComparisonMode = Logical::Expressions::ComparisonMode;

class Comparison : public BinaryOperator {
public:
    ComparisonMode _mode;

    Comparison(Sql::SqlType type, ComparisonMode mode, exp_op_t left, exp_op_t right) :
            BinaryOperator(type, std::move(left), std::move(right)),
            _mode(mode)
    { }

    ~Comparison() override { }

    Sql::value_op_t evaluate(const iu_value_mapping_t & values) override
    {
        auto lhs = _left->evaluate(values);
        auto rhs = _right->evaluate(values);
        auto result = Sql::Operators::sqlCompare(*lhs, *rhs, _mode);
        assert(Sql::equals(result->type, getType(), Sql::SqlTypeEqualsMode::Full));
        return result;
    }
};

class Identifier : public Expression {
public:
    iu_p_t _iu;

    Identifier(iu_p_t iu) :
            Expression(iu->sqlType),
            _iu(iu)
    { }

    ~Identifier() override { }

    Sql::value_op_t evaluate(const iu_value_mapping_t & values) override
    {
        return values.at(_iu)->clone();
    }
};

class Constant : public Expression {
public:
    Sql::value_op_t _value;

    Constant(Sql::value_op_t value) :
            Expression(value->type),
            _value(std::move(value))
    { }

    ~Constant() override { }

    Sql::value_op_t evaluate(const iu_value_mapping_t & values) override
    {
        return _value->clone();
    }
};

/// The constant NULL of a type, generated where it is evaluated (as a load, not an LLVM constant)
class TypedNull : public Expression {
public:
    TypedNull(Sql::SqlType type) :
            Expression(Sql::toNullableTy(type))
    { }

    ~TypedNull() override { }

    Sql::value_op_t evaluate(const iu_value_mapping_t & values) override
    {
        return Sql::NullableValue::getNull(getType());
    }
};

class NullConstant : public Expression {
public:
    NullConstant() :
            Expression(Sql::getUnknownTy())
    { }

    ~NullConstant() override { }

    Sql::value_op_t evaluate(const iu_value_mapping_t & values) override
    {
        // "null" has no specific type
        return Sql::UnknownValue::create();
    }
};

/// A function or an operator of arrays: a call of the runtime with the values of the arguments; the
/// arrays it computes live in the arena of the expression, as long as the query's plan
class ArrayFunction : public Expression {
public:
    ArrayFunction(Native::Sql::Arrays::Function function, Sql::SqlType type, std::vector<exp_op_t> arguments) :
            Expression(type),
            _function(function),
            _arguments(std::move(arguments)),
            _arena(Native::Sql::Arrays::createQueryArena())
    { }

    ~ArrayFunction() override { }

    Sql::value_op_t evaluate(const iu_value_mapping_t & values) override;

private:
    /// f(x) or x ^ y of numbers, without the runtime of arrays; nullptr for other functions
    Sql::value_op_t evaluateNumber(const iu_value_mapping_t & values);

    Native::Sql::Arrays::Function _function;
    std::vector<exp_op_t> _arguments;
    Native::Sql::Arrays::Arena * _arena; // of the query
};

/// coalesce(a, b, ...): the arguments one after the other, until one is not NULL
class Coalesce : public Expression {
public:
    Coalesce(Sql::SqlType type, std::vector<exp_op_t> arguments) : Expression(type), _arguments(std::move(arguments)) { }

    ~Coalesce() override { }

    Sql::value_op_t evaluate(const iu_value_mapping_t & values) override;

private:
    std::vector<exp_op_t> _arguments;
};

/// CASE: the conditions one after the other, until one is true, and only the value that belongs to it
class Case : public Expression {
public:
    Case(Sql::SqlType type, std::vector<exp_op_t> conditions, std::vector<exp_op_t> values) :
            Expression(type), _conditions(std::move(conditions)), _values(std::move(values))
    { }

    ~Case() override { }

    Sql::value_op_t evaluate(const iu_value_mapping_t & values) override;

private:
    std::vector<exp_op_t> _conditions;
    std::vector<exp_op_t> _values;
};

/// greatest and least: the arguments one after the other, without those that are NULL
class Extreme : public Expression {
public:
    Extreme(Sql::SqlType type, bool greatest, std::vector<exp_op_t> arguments) : Expression(type), _greatest(greatest), _arguments(std::move(arguments)) { }

    ~Extreme() override { }

    Sql::value_op_t evaluate(const iu_value_mapping_t & values) override;

private:
    bool _greatest;
    std::vector<exp_op_t> _arguments;
};

/// Shifts, operations on bits and the remainder (of the sign of the dividend)
class IntegerOperation : public BinaryOperator {
public:
    using Operation = Logical::Expressions::IntegerOperation::Operation;

    IntegerOperation(Sql::SqlType type, Operation operation, exp_op_t left, exp_op_t right) :
            BinaryOperator(type, std::move(left), std::move(right)), _operation(operation)
    { }

    ~IntegerOperation() override { }

    Sql::value_op_t evaluate(const iu_value_mapping_t & values) override;

private:
    Operation _operation;
};

/// lambda(a, b, ...): a call of the function compiled for the lambda (and its arguments of lambda type), or the lambda of the arguments left open; NULL if one of these lambdas is NULL
class LambdaCall : public Expression {
public:
    LambdaCall(exp_op_t lambda, std::vector<exp_op_t> arguments, Sql::SqlType type);

    ~LambdaCall() override { }

    Sql::value_op_t evaluate(const iu_value_mapping_t & values) override;

    /// Generates the announcement of the calls of this query whose lambdas are all among \p values (the tuples of the build side of a cross product, with at least \p calls tuples to join, if known)
    static void announce(const iu_value_mapping_t & values, size_t calls);

private:
    struct Announced;

    Sql::value_op_t call(const std::vector<llvm::Value *> & lambdas, const std::vector<Sql::value_op_t> & arguments);
    Sql::value_op_t callInLambda(const Sql::Value & lambda, const std::vector<Sql::value_op_t> & arguments);
    Sql::value_op_t bind(const std::vector<llvm::Value *> & lambdas, const std::vector<Sql::value_op_t> & arguments);

    exp_op_t _lambda;
    std::vector<exp_op_t> _arguments; // nullptr: left open
    bool _partial = false;
    Lambdas::CallSite * _site = nullptr;       // of the query
    Lambdas::PartialSite * _partialSite = nullptr;
    Native::Sql::Arrays::Arena * _arena = nullptr;
};

/// Generates code of a lambda: its calls of lambdas go through functions lambdaCallPrefix + signature, of (lambda, arena, arguments), which are replaced when the code is linked
class LambdaScope {
public:
    LambdaScope();
    ~LambdaScope();
    LambdaScope(const LambdaScope &) = delete;
    LambdaScope & operator =(const LambdaScope &) = delete;
private:
    bool _previous;
};

constexpr const char * lambdaCallPrefix = "tardisdb_call_";

/// The generated code of a lambda: its parameters by their attributes, to (result, NULL indicator)
void genLambda(llvm::Function & function, const std::vector<iu_p_t> & parameters, Expression & body);

/// \returns The type of the function of a lambda (see Lambdas::Lambda)
llvm::FunctionType * lambdaFunctionType(const std::vector<Sql::SqlType> & parameters, Sql::SqlType result);

/// Values computed once, which the body reads as attributes
class Let : public Expression {
public:
    Let(std::vector<std::pair<iu_p_t, exp_op_t>> values, exp_op_t body) :
            Expression(body->getType()), _values(std::move(values)), _body(std::move(body))
    { }

    ~Let() override { }

    Sql::value_op_t evaluate(const iu_value_mapping_t & values) override;

private:
    std::vector<std::pair<iu_p_t, exp_op_t>> _values;
    exp_op_t _body;
};

/// random(): a call of a generator per thread, seeded once from the system
class Random : public Expression {
public:
    Random() :
            Expression(Sql::getDoubleTy(false))
    { }

    ~Random() override { }

    Sql::value_op_t evaluate(const iu_value_mapping_t & values) override;
};

} // end namespace Expressions
} // end namespace Physical
} // end namespace Algebra
