#include "algebra/physical/expressions.hpp"

#include "codegen/LLVMCompat.hpp"

#include <cstddef>
#include <functional>
#include <map>
#include <random>

#include <llvm/IR/Intrinsics.h>

#include "codegen/PhiNode.hpp"
#include "sql/SqlUtils.hpp"

namespace Algebra {
namespace Physical {
namespace Expressions {

/// \returns A double precision in [0, 1) of the generator of the thread
static double randomDouble()
{
    thread_local std::mt19937_64 generator{std::random_device{}()};
    return std::uniform_real_distribution<double>(0.0, 1.0)(generator);
}

Sql::value_op_t Random::evaluate(const iu_value_mapping_t & values)
{
    auto & codeGen = getThreadLocalCodeGen();
    llvm::FunctionType * type = llvm::FunctionType::get(codeGen->getDoubleTy(), false);
    return Sql::Double::fromRawValues({codeGen.CreateCall(&randomDouble, type, std::vector<llvm::Value *>())});
}

Sql::value_op_t Coalesce::evaluate(const iu_value_mapping_t & values)
{
    // a slot of the result, NULL until an argument is not
    const Sql::SqlType type = getType();
    llvm::Value * slot = Sql::genEntryAlloca(Sql::toLLVMTy(type));
    Sql::NullableValue::getNull(type)->store(slot);
    for (auto & argument : _arguments) {
        Sql::value_op_t current = Sql::Value::load(slot, type);
        IfGen missing(static_cast<const Sql::NullableValue &>(*current).isNull());
        {
            Sql::value_op_t value = argument->evaluate(values);
            Sql::value_op_t stored = Sql::isNullable(*value) ? std::move(value) : Sql::NullableValue::create(*value, cg_bool_t(false));
            stored->store(slot);
        }
        missing.EndIf();
    }
    return Sql::Value::load(slot, type);
}

/// Stores a value into a slot of the type (with a NULL indicator, if that is nullable)
static void storeAs(Sql::value_op_t value, Sql::SqlType type, llvm::Value * slot)
{
    if (type.nullable && !Sql::isNullable(*value)) value = Sql::NullableValue::create(*value, cg_bool_t(false));
    value->store(slot);
}

Sql::value_op_t Case::evaluate(const iu_value_mapping_t & values)
{
    auto & codeGen = getThreadLocalCodeGen();
    const Sql::SqlType type = getType();
    llvm::Value * slot = Sql::genEntryAlloca(Sql::toLLVMTy(type));
    std::function<void(size_t)> branch = [&](size_t i) {
        if (i == _conditions.size()) {
            storeAs(_values[i]->evaluate(values), type, slot);
            return;
        }
        Sql::value_op_t condition = _conditions[i]->evaluate(values);
        llvm::Value * holds;
        if (Sql::isNullable(*condition)) {
            // NULL is not true
            auto & nullable = static_cast<const Sql::NullableValue &>(*condition);
            holds = codeGen->CreateAnd(codeGen->CreateNot(nullable.isNull()), nullable.getValue().getLLVMValue());
        } else {
            holds = condition->getLLVMValue();
        }
        IfGen when((cg_bool_t(holds)));
        {
            storeAs(_values[i]->evaluate(values), type, slot);
        }
        when.Else();
        {
            branch(i + 1);
        }
        when.EndIf();
    };
    branch(0);
    return Sql::Value::load(slot, type);
}

Sql::value_op_t Extreme::evaluate(const iu_value_mapping_t & values)
{
    // a slot of the result, NULL until an argument is not
    const Sql::SqlType type = Sql::toNullableTy(getType()), plain = Sql::toNotNullableTy(type);
    llvm::Value * slot = Sql::genEntryAlloca(Sql::toLLVMTy(type));
    Sql::NullableValue::getNull(type)->store(slot);
    for (auto & argument : _arguments) {
        Sql::value_op_t value = argument->evaluate(values);
        auto update = [&](const Sql::Value & candidate) {
            Sql::value_op_t best = Sql::Value::load(slot, type);
            auto & nullable = static_cast<const Sql::NullableValue &>(*best);
            IfGen first(nullable.isNull());
            {
                storeAs(candidate.clone(), type, slot);
            }
            first.Else();
            {
                IfGen better(candidate.compare(nullable.getValue(), _greatest ? Sql::ComparisonMode::gtr : Sql::ComparisonMode::less));
                {
                    storeAs(candidate.clone(), type, slot);
                }
                better.EndIf();
            }
            first.EndIf();
        };
        if (!Sql::isNullable(*value)) {
            update(*value);
            continue;
        }
        auto & nullable = static_cast<const Sql::NullableValue &>(*value);
        IfGen present(!nullable.isNull());
        {
            update(nullable.getValue());
        }
        present.EndIf();
    }
    Sql::value_op_t result = Sql::Value::load(slot, type);
    if (getType().nullable) return result;
    return static_cast<const Sql::NullableValue &>(*result).getValue().clone();
}

Sql::value_op_t IntegerOperation::evaluate(const iu_value_mapping_t & values)
{
    auto & codeGen = getThreadLocalCodeGen();
    Sql::value_op_t left = _left->evaluate(values), right = _right->evaluate(values);
    return Sql::Utils::nullHandler([&](const Sql::Value & l, const Sql::Value & r) {
        llvm::Value * a = l.getLLVMValue(), * b = r.getLLVMValue();
        llvm::Type * type = a->getType();
        const unsigned bits = type->getIntegerBitWidth();
        // the bits of the count that the width of a takes, as PostgreSQL on x86
        auto count = [&]() { return codeGen->CreateAnd(codeGen->CreateZExtOrTrunc(b, type), llvm::ConstantInt::get(type, bits - 1)); };
        llvm::Value * raw = nullptr;
        switch (_operation) {
            case Operation::ShiftLeft: raw = codeGen->CreateShl(a, count()); break;
            case Operation::ShiftRight: raw = codeGen->CreateAShr(a, count()); break;
            case Operation::And: raw = codeGen->CreateAnd(a, b); break;
            case Operation::Or: raw = codeGen->CreateOr(a, b); break;
            case Operation::Xor: raw = codeGen->CreateXor(a, b); break;
            case Operation::Modulo: {
                IfGen zero((cg_bool_t(codeGen->CreateICmpEQ(b, llvm::ConstantInt::get(type, 0)))));
                {
                    Sql::Operators::genRuntimeError("division by zero");
                }
                zero.EndIf();
                // by 1 instead of 0 (after the error) and of -1 (whose remainder of the smallest integer would trap): both 0
                llvm::Value * trivial = codeGen->CreateICmpULE(codeGen->CreateAdd(b, llvm::ConstantInt::get(type, 1)), llvm::ConstantInt::get(type, 1));
                raw = codeGen->CreateSRem(a, codeGen->CreateSelect(trivial, llvm::ConstantInt::get(type, 1), b));
                break;
            }
        }
        return Sql::Value::fromRawValues({raw}, l.type);
    }, *left, *right, getType());
}

//-----------------------------------------------------------------------------
// functions of arrays and numbers

/// The arena that the generated code of a lambda takes from its caller, while it is generated
static thread_local llvm::Value * lambdaArena = nullptr;

static thread_local bool inLambda = false;

LambdaScope::LambdaScope() : _previous(inLambda) { inLambda = true; }

LambdaScope::~LambdaScope() { inLambda = _previous; }

static llvm::Value * arenaValue(Native::Sql::Arrays::Arena * arena)
{
    return lambdaArena != nullptr ? lambdaArena : cg_voidptr_t::fromRawPointer(arena).getValue();
}

Sql::value_op_t ArrayFunction::evaluate(const iu_value_mapping_t & values)
{
    if (Sql::value_op_t number = evaluateNumber(values)) return number;
    std::vector<Sql::value_op_t> arguments;
    std::vector<const Sql::Value *> pointers;
    for (auto & argument : _arguments) {
        arguments.push_back(argument->evaluate(values));
        pointers.push_back(arguments.back().get());
    }
    return Sql::genArrayCall(_function, arenaValue(_arena), getType(), pointers);
}

Sql::value_op_t ArrayFunction::evaluateNumber(const iu_value_mapping_t & values)
{
    using Function = Native::Sql::Arrays::Function;
    using TypeID = Sql::SqlType::TypeID;
    using Native::Sql::Arrays::MapOp;
    auto isNumber = [](const Expression & e) {
        const TypeID id = e.getType().typeID;
        return id == TypeID::IntegerID || id == TypeID::LongIntegerID || id == TypeID::NumericID || id == TypeID::DoubleID;
    };
    const size_t numbers = _function == Function::Map ? 1 : _function == Function::Elementwise ? 2 : 0;
    if (numbers == 0 || getType().typeID != TypeID::DoubleID) return nullptr;
    for (size_t i = 0; i < numbers; ++i) if (!isNumber(*_arguments[i])) return nullptr;
    auto * code = dynamic_cast<Constant *>(_arguments[numbers].get());
    auto * op = code == nullptr ? nullptr : llvm::dyn_cast<llvm::ConstantInt>(code->_value->getLLVMValue());
    if (op == nullptr) return nullptr;

    auto & codeGen = getThreadLocalCodeGen();
    std::vector<Sql::value_op_t> arguments;
    for (size_t i = 0; i < numbers; ++i) {
        Sql::value_op_t value = _arguments[i]->evaluate(values);
        const Sql::SqlType target = Sql::getDoubleTy(value->type.nullable);
        arguments.push_back(value->type.typeID == TypeID::DoubleID ? std::move(value) : Sql::Casts::cast(*value, target, Sql::Casts::Context::Implicit));
    }
    llvm::Type * doubleTy = codeGen->getDoubleTy();
    Sql::value_op_t result;
    if (numbers == 1) {
        result = Sql::Utils::nullHandler([&](const Sql::Value & x) {
            static const std::map<int64_t, llvm::Intrinsic::ID> intrinsics = {
                    {static_cast<int64_t>(MapOp::Abs), llvm::Intrinsic::fabs}, {static_cast<int64_t>(MapOp::Floor), llvm::Intrinsic::floor},
                    {static_cast<int64_t>(MapOp::Ceil), llvm::Intrinsic::ceil}, {static_cast<int64_t>(MapOp::Round), llvm::Intrinsic::rint},
                    {static_cast<int64_t>(MapOp::Trunc), llvm::Intrinsic::trunc}};
            auto intrinsic = intrinsics.find(op->getSExtValue());
            if (intrinsic != intrinsics.end()) {
                llvm::Function * function = llvm::Intrinsic::getDeclaration(&codeGen.getCurrentModuleGen().getModule(), intrinsic->second, {doubleTy});
                return Sql::Double::fromRawValues({codeGen->CreateCall(function, {x.getLLVMValue()})});
            }
            auto * type = llvm::FunctionType::get(doubleTy, {codeGen->getInt32Ty(), doubleTy}, false);
            return Sql::Double::fromRawValues({codeGen.CreateCall(&Native::Sql::Arrays::mapNumber, type, {op, x.getLLVMValue()})});
        }, *arguments[0], Sql::getDoubleTy(true));
    } else {
        result = Sql::Utils::nullHandler([&](const Sql::Value & x, const Sql::Value & y) {
            auto * type = llvm::FunctionType::get(doubleTy, {codeGen->getInt32Ty(), doubleTy, doubleTy}, false);
            return Sql::Double::fromRawValues({codeGen.CreateCall(&Native::Sql::Arrays::elementwise, type, {op, x.getLLVMValue(), y.getLLVMValue()})});
        }, *arguments[0], *arguments[1], Sql::getDoubleTy(true));
    }
    return Sql::isNullable(*result) ? std::move(result) : Sql::NullableValue::create(std::move(result), cg_bool_t(false));
}

//-----------------------------------------------------------------------------
// lambdas

static bool isLambda(Sql::SqlType type) { return type.typeID == Sql::SqlType::TypeID::LambdaID; }

/// The calls of the query being compiled that a build side may announce: their lambdas are attributes
struct LambdaCall::Announced {
    std::vector<std::pair<Lambdas::CallSite *, std::vector<iu_p_t>>> calls;

    static Announced & ofQuery(bool create)
    {
        static Announced none;
        // the calls of the query by the address of its arenas
        static thread_local std::pair<const void *, std::weak_ptr<Announced>> current;
        auto * arenas = Native::Sql::Arrays::queryArenas();
        std::shared_ptr<Announced> calls = arenas != nullptr && current.first == arenas ? current.second.lock() : nullptr;
        if (!calls) {
            if (!create) return none;
            calls = std::make_shared<Announced>();
            arenas->resources.push_back(calls);
            current = {arenas, calls};
        }
        return *calls;
    }
};

static const void * lambdaCode(Lambdas::CallSite * site, const Lambdas::Lambda * lambda) { return site->resolve(&lambda); }
static const void * lambdasCode(Lambdas::CallSite * site, const Lambdas::Lambda * const * key) { return site->find(key); }
static void announceLambdas(Lambdas::CallSite * site, const Lambdas::Lambda * const * key) { site->announce(key); }
static const Lambdas::Lambda * bindLambda(Lambdas::PartialSite * site, const Lambdas::Lambda * lambda, void * const * values, const bool * nulls)
{
    return site->bind(lambda, values, nulls);
}

LambdaCall::LambdaCall(exp_op_t lambda, std::vector<exp_op_t> arguments, Sql::SqlType type) :
        Expression(type), _lambda(std::move(lambda)), _arguments(std::move(arguments))
{
    auto * arenas = Native::Sql::Arrays::queryArenas();
    if (arenas == nullptr) throw std::logic_error("a lambda is called outside of a query");
    size_t keySize = 1;
    bool nullable = false;
    std::vector<iu_p_t> attributes;
    bool announceable = true;
    auto add = [&](const Expression & e) {
        auto * identifier = dynamic_cast<const Identifier *>(&e);
        if (identifier == nullptr) announceable = false;
        else attributes.push_back(identifier->_iu);
    };
    add(*_lambda);
    for (auto & argument : _arguments) {
        if (!argument) {
            _partial = true;
        } else if (isLambda(argument->getType())) {
            ++keySize;
            add(*argument);
        } else {
            nullable = nullable || argument->getType().nullable;
        }
    }
    if (_partial) {
        auto site = std::make_shared<Lambdas::PartialSite>();
        for (auto & argument : _arguments) site->types.push_back(argument ? Sql::toNotNullableTy(argument->getType()) : Sql::getUnknownTy());
        _partialSite = site.get();
        arenas->resources.push_back(std::move(site));
        return;
    }
    if (inLambda) return; // callInLambda()
    auto site = std::make_shared<Lambdas::CallSite>(keySize, nullable);
    _site = site.get();
    arenas->resources.push_back(std::move(site));
    _arena = Native::Sql::Arrays::createQueryArena();
    if (announceable) Announced::ofQuery(true).calls.emplace_back(_site, std::move(attributes));
}

/// \returns The values in an array of the stack of the function
static llvm::Value * genArray(const std::vector<llvm::Value *> & values)
{
    auto & codeGen = getThreadLocalCodeGen();
    llvm::Type * type = llvm::ArrayType::get(values.front()->getType(), values.size());
    llvm::Value * array = Sql::genEntryAlloca(type);
    for (size_t i = 0; i < values.size(); ++i) codeGen->CreateStore(values[i], codeGen->CreateConstInBoundsGEP2_32(type, array, 0, i));
    return codeGen->CreatePointerCast(array, cg_voidptr_t::getType());
}

void LambdaCall::announce(const iu_value_mapping_t & values, size_t calls)
{
    auto & codeGen = getThreadLocalCodeGen();
    for (auto & [site, attributes] : Announced::ofQuery(false).calls) {
        if (!std::all_of(attributes.begin(), attributes.end(), [&](iu_p_t iu) { return values.count(iu) > 0; })) continue;
        site->inlineAll = calls >= Lambdas::CallSite::worthInlining;
        std::vector<llvm::Value *> key;
        cg_bool_t isNull(false);
        for (iu_p_t iu : attributes) {
            const Sql::Value & value = *values.at(iu);
            if (Sql::isNullable(value)) isNull = isNull || static_cast<const Sql::NullableValue &>(value).isNull();
            key.push_back(Sql::getAssociatedValue(value).getLLVMValue());
            isNull = isNull || cg_bool_t(codeGen->CreateICmpEQ(key.back(), codeGen->getInt64(0)));
        }
        IfGen present(!isNull);
        {
            auto * type = llvm::FunctionType::get(codeGen->getVoidTy(), {cg_voidptr_t::getType(), cg_voidptr_t::getType()}, false);
            codeGen.CreateCall(&announceLambdas, type, {cg_voidptr_t::fromRawPointer(site).getValue(), genArray(key)});
        }
        present.EndIf();
    }
}

llvm::FunctionType * lambdaFunctionType(const std::vector<Sql::SqlType> & parameters, Sql::SqlType result)
{
    auto & codeGen = getThreadLocalCodeGen();
    std::vector<llvm::Type *> types = {cg_voidptr_t::getType()};
    for (Sql::SqlType type : parameters) {
        llvm::Type * valueTy = Sql::toLLVMTy(Sql::toNotNullableTy(type));
        const bool address = type.typeID == Sql::SqlType::TypeID::TextID; // the value of a text is the address of its 16 bytes
        types.push_back(address ? llvm::PointerType::getUnqual(valueTy) : valueTy);
        if (type.nullable) types.push_back(codeGen->getInt1Ty());
    }
    auto * resultTy = llvm::StructType::get(codeGen.getLLVMContext(), {Sql::toLLVMTy(Sql::toNotNullableTy(result)), codeGen->getInt1Ty()});
    return llvm::FunctionType::get(resultTy, types, false);
}

void genLambda(llvm::Function & function, const std::vector<iu_p_t> & parameters, Expression & body)
{
    auto & codeGen = getThreadLocalCodeGen();
    std::vector<Sql::value_op_t> owned;
    iu_value_mapping_t values;
    auto argument = function.arg_begin();
    llvm::Value * arena = &*argument++;
    for (iu_p_t iu : parameters) {
        std::vector<llvm::Value *> raw = {&*argument++};
        if (iu->sqlType.nullable) raw.push_back(&*argument++);
        owned.push_back(Sql::Value::fromRawValues(raw, iu->sqlType));
        values[iu] = owned.back().get();
    }
    Sql::value_op_t result;
    {
        struct ArenaGuard {
            llvm::Value * previous = lambdaArena;
            ~ArenaGuard() { lambdaArena = previous; }
        } guard;
        lambdaArena = arena;
        result = body.evaluate(values);
    }
    llvm::Value * isNull = Sql::isNullable(*result) ? static_cast<const Sql::NullableValue &>(*result).isNull().llvmValue : codeGen->getInt1(false);
    const Sql::Value & value = Sql::getAssociatedValue(*result);
    llvm::Value * raw = value.getLLVMValue();
    if (value.type.typeID == Sql::SqlType::TypeID::TextID) raw = codeGen->CreateLoad(Sql::toLLVMTy(value.type), raw);
    llvm::Value * pair = llvm::UndefValue::get(function.getReturnType());
    pair = codeGen->CreateInsertValue(pair, raw, 0);
    pair = codeGen->CreateInsertValue(pair, isNull, 1);
    codeGen.getCurrentFunctionGen().setReturnValue(pair);
}

static Sql::value_op_t genResult(llvm::Value * result, Sql::SqlType type);

Sql::value_op_t LambdaCall::call(const std::vector<llvm::Value *> & lambdas, const std::vector<Sql::value_op_t> & arguments)
{
    auto & codeGen = getThreadLocalCodeGen();
    llvm::Type * ptrTy = cg_voidptr_t::getType();
    llvm::Type * i64Ty = codeGen->getInt64Ty();
    llvm::Value * site = cg_voidptr_t::fromRawPointer(_site).getValue();
    auto pointerTo = [&](llvm::Value * address, llvm::Type * type) { return codeGen->CreateIntToPtr(address, llvm::PointerType::getUnqual(type)); };

    // the function: of one lambda its own, of several that of the first slot of their hash, if it is of them
    llvm::Value * code = nullptr, * found = nullptr;
    if (lambdas.size() == 1) {
        llvm::Value * field = codeGen->CreateAdd(lambdas[0], codeGen->getInt64(offsetof(Lambdas::Lambda, code) + (_site->nullable ? sizeof(void *) : 0)));
        code = LLVMCompat::makeMonotonic(codeGen->CreateLoad(ptrTy, pointerTo(field, ptrTy)), 8);
        found = codeGen->CreateIsNotNull(code);
    } else {
        llvm::Value * hash = codeGen->getInt64(0);
        for (llvm::Value * lambda : lambdas) hash = codeGen->CreateMul(codeGen->CreateXor(hash, lambda), codeGen->getInt64(Lambdas::CallSite::hashFactor));
        using Table = Lambdas::CallSite::Table;
        llvm::Value * tableAddress = codeGen->getInt64(reinterpret_cast<uint64_t>(&_site->table));
        llvm::Value * table = LLVMCompat::makeMonotonic(codeGen->CreateLoad(i64Ty, pointerTo(tableAddress, i64Ty)), 8);
        llvm::Value * shift = codeGen->CreateLoad(i64Ty, pointerTo(codeGen->CreateAdd(table, codeGen->getInt64(offsetof(Table, shift))), i64Ty));
        llvm::Value * slots = codeGen->CreateAdd(table, codeGen->getInt64(offsetof(Table, slots)));
        llvm::Value * slot = codeGen->CreateAdd(slots, codeGen->CreateShl(codeGen->CreateLShr(hash, shift), 3));
        llvm::Value * entry = LLVMCompat::makeMonotonic(codeGen->CreateLoad(i64Ty, pointerTo(slot, i64Ty)), 8);
        auto member = [&](size_t i) { return codeGen->CreateLoad(i64Ty, pointerTo(codeGen->CreateAdd(entry, codeGen->getInt64(8 * i)), i64Ty)); };
        found = codeGen->getInt1(true);
        for (size_t i = 0; i < lambdas.size(); ++i) {
            found = codeGen->CreateAnd(found, codeGen->CreateICmpEQ(member(1 + i), lambdas[i]));
        }
        code = codeGen->CreateIntToPtr(member(0), ptrTy);
    }
    PhiNode<llvm::Value> function(code, "lambda");
    IfGen missing(codeGen->CreateNot(found));
    {
        if (lambdas.size() == 1) {
            auto * type = llvm::FunctionType::get(ptrTy, {ptrTy, i64Ty}, false);
            function = codeGen.CreateCall(&lambdaCode, type, {site, lambdas[0]});
        } else {
            auto * type = llvm::FunctionType::get(ptrTy, {ptrTy, ptrTy}, false);
            function = codeGen.CreateCall(&lambdasCode, type, {site, genArray(lambdas)});
        }
    }
    missing.EndIf();

    std::vector<Sql::SqlType> types;
    std::vector<llvm::Value *> values = {arenaValue(_arena)};
    for (auto & argument : arguments) {
        types.push_back(_site->nullable ? Sql::toNullableTy(argument->type) : Sql::toNotNullableTy(argument->type));
        values.push_back(Sql::getAssociatedValue(*argument).getLLVMValue());
        if (!_site->nullable) continue;
        values.push_back(Sql::isNullable(*argument) ? static_cast<const Sql::NullableValue &>(*argument).isNull().llvmValue : codeGen->getInt1(false));
    }
    llvm::FunctionType * type = lambdaFunctionType(types, getType());
    return genResult(codeGen->CreateCall(type, codeGen->CreatePointerCast(function.get(), llvm::PointerType::getUnqual(type)), values), getType());
}

/// \returns The result of a call that gives (result, NULL indicator)
static Sql::value_op_t genResult(llvm::Value * result, Sql::SqlType type)
{
    auto & codeGen = getThreadLocalCodeGen();
    llvm::Value * raw = codeGen->CreateExtractValue(result, 0);
    if (type.typeID == Sql::SqlType::TypeID::TextID) {
        llvm::Value * text = Sql::genEntryAlloca(raw->getType());
        codeGen->CreateStore(raw, text);
        raw = text;
    }
    return Sql::Value::fromRawValues({raw, codeGen->CreateExtractValue(result, 1)}, Sql::toNullableTy(type));
}

Sql::value_op_t LambdaCall::callInLambda(const Sql::Value & lambda, const std::vector<Sql::value_op_t> & arguments)
{
    auto & codeGen = getThreadLocalCodeGen();
    std::vector<Sql::SqlType> types;
    std::vector<llvm::Value *> values = {Sql::getAssociatedValue(lambda).getLLVMValue(), lambdaArena};
    for (auto & argument : arguments) {
        types.push_back(Sql::toNullableTy(argument->type));
        values.push_back(Sql::getAssociatedValue(*argument).getLLVMValue());
        values.push_back(Sql::isNullable(*argument) ? static_cast<const Sql::NullableValue &>(*argument).isNull().llvmValue : codeGen->getInt1(false));
    }
    llvm::FunctionType * called = lambdaFunctionType(types, getType());
    std::vector<llvm::Type *> parameters = {codeGen->getInt64Ty()};
    parameters.insert(parameters.end(), called->param_begin(), called->param_end());
    auto * type = llvm::FunctionType::get(called->getReturnType(), parameters, false);
    llvm::Function * function = LLVMCompat::getOrInsertFunction(codeGen.getCurrentModuleGen().getModule(), lambdaCallPrefix + std::to_string(lambda.type.length), type);
    return genResult(codeGen->CreateCall(type, function, values), getType());
}

Sql::value_op_t LambdaCall::bind(const std::vector<llvm::Value *> & lambdas, const std::vector<Sql::value_op_t> & arguments)
{
    auto & codeGen = getThreadLocalCodeGen();
    llvm::Type * ptrTy = cg_voidptr_t::getType();
    std::vector<llvm::Value *> addresses, nulls;
    for (auto & argument : arguments) {
        llvm::Value * address = llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(ptrTy));
        llvm::Value * isNull = codeGen->getInt1(false);
        if (argument) {
            const Sql::Value & value = Sql::getAssociatedValue(*argument);
            if (Sql::isNullable(*argument)) isNull = static_cast<const Sql::NullableValue &>(*argument).isNull().llvmValue;
            llvm::Value * slot = Sql::genEntryAlloca(Sql::toLLVMTy(value.type));
            value.store(slot);
            address = codeGen->CreatePointerCast(slot, ptrTy);
        }
        addresses.push_back(address);
        nulls.push_back(codeGen->CreateZExt(isNull, codeGen->getInt8Ty()));
    }
    auto * type = llvm::FunctionType::get(codeGen->getInt64Ty(), {ptrTy, codeGen->getInt64Ty(), ptrTy, ptrTy}, false);
    llvm::Value * bound = codeGen.CreateCall(&bindLambda, type, {cg_voidptr_t::fromRawPointer(_partialSite).getValue(), lambdas[0], genArray(addresses), genArray(nulls)});
    return Sql::Value::fromRawValues({bound, codeGen->getInt1(false)}, Sql::toNullableTy(getType()));
}

Sql::value_op_t LambdaCall::evaluate(const iu_value_mapping_t & values)
{
    std::vector<llvm::Value *> lambdas;
    cg_bool_t isNull(false);
    bool mayBeNull = false;
    auto addLambda = [&](const Sql::Value & value) {
        if (Sql::isNullable(value)) {
            isNull = isNull || static_cast<const Sql::NullableValue &>(value).isNull();
            mayBeNull = true;
        }
        lambdas.push_back(Sql::getAssociatedValue(value).getLLVMValue());
        if (llvm::isa<llvm::Constant>(lambdas.back())) return;
        // the zeroed value of a column without NULL, not given by an INSERT, is none
        isNull = isNull || cg_bool_t(getThreadLocalCodeGen()->CreateICmpEQ(lambdas.back(), getThreadLocalCodeGen()->getInt64(0)));
        mayBeNull = true;
    };
    Sql::value_op_t lambda = _lambda->evaluate(values);
    addLambda(*lambda);
    std::vector<Sql::value_op_t> arguments;
    for (auto & argument : _arguments) {
        arguments.push_back(argument ? argument->evaluate(values) : nullptr);
        if (argument && isLambda(argument->getType())) addLambda(*arguments.back());
    }
    auto result = [&]() { return _partial ? bind(lambdas, arguments) : _site == nullptr ? callInLambda(*lambda, arguments) : call(lambdas, arguments); };
    Sql::value_op_t value;
    if (!mayBeNull) {
        value = result();
    } else {
        auto null = Sql::NullableValue::getNull(getType());
        PhiNode<Sql::Value> node(*null, "lambda");
        IfGen present(!isNull);
        {
            node = *result();
        }
        present.EndIf();
        value = node.get();
    }
    return getType().nullable ? std::move(value) : Sql::getAssociatedValue(*value).clone();
}

Sql::value_op_t Let::evaluate(const iu_value_mapping_t & values)
{
    std::vector<Sql::value_op_t> computed;
    iu_value_mapping_t extended = values;
    for (auto & [iu, value] : _values) {
        Sql::value_op_t v = value->evaluate(values);
        if (iu->sqlType.nullable && !Sql::isNullable(*v)) v = Sql::NullableValue::create(std::move(v), cg_bool_t(false));
        computed.push_back(std::move(v));
        extended[iu] = computed.back().get();
    }
    return _body->evaluate(extended);
}

} // end namespace Expressions
} // end namespace Physical
} // end namespace Algebra
