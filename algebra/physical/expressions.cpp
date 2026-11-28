#include "algebra/physical/expressions.hpp"

#include "codegen/LLVMCompat.hpp"

#include <random>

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

} // end namespace Expressions
} // end namespace Physical
} // end namespace Algebra
