#include "algebra/physical/Conversion.hpp"

#include <algorithm>

#include "algebra/translation.hpp"
#include "codegen/CodeGen.hpp"
#include "codegen/LLVMCompat.hpp"
#include "semanticAnalyser/SemanticAnalyser.hpp"
#include "sql/SqlOperators.hpp"
#include "sqlParser/SQLParser.hpp"

namespace Algebra {
namespace Physical {

Conversions::Conversions(const Table & table) : _table(table) { }

Conversions::~Conversions() { }

Conversions::Conversion & Conversions::prepare(ci_p_t ci)
{
    auto it = _conversions.find(ci->index);
    if (it != _conversions.end()) return it->second;
    Conversion & conversion = _conversions[ci->index];
    for (auto & [name, column] : ci->conversionColumns) {
        auto iu = std::make_unique<InformationUnit>();
        iu->iuType = InformationUnit::Type::ColumnRef;
        iu->columnInformation = _table.getCI(column);
        iu->sqlType = iu->columnInformation->type;
        iu->scanUID = 0;
        conversion.inputs.push_back(std::move(iu));
    }
    // the names denote the columns the branch had when it converted the column
    semanticalAnalysis::ExpressionAnalyser analyser([&](const std::string &, const std::string & name) -> iu_p_t {
        for (size_t i = 0; i < ci->conversionColumns.size(); ++i) {
            if (ci->conversionColumns[i].first == name) return conversion.inputs[i].get();
        }
        return nullptr;
    });
    sqlExpressions::Node tree = tardisParser::SQLParser::parseExpression(ci->conversion);
    auto logical = analyser.analyse(tree);
    conversion.expression = translateExpression(*logical);
    return conversion;
}

Sql::value_op_t Conversions::load(ci_p_t ci, const std::function<llvm::Value *(size_t)> & elemPtr)
{
    if (!ci->converted()) return Sql::Value::load(elemPtr(ci->index), ci->type);
    auto & codeGen = getThreadLocalCodeGen();
    Conversion & conversion = prepare(ci);
    llvm::Type * valueTy = Sql::toLLVMTy(ci->type);

    // the converted value of a version without one, in a slot of the function
    llvm::Function * function = codeGen.getCurrentFunctionGen().getFunction();
    llvm::IRBuilder<> entry(&function->getEntryBlock(), function->getEntryBlock().begin());
    llvm::Value * slot = entry.CreateAlloca(valueTy);

    llvm::Value * stored = elemPtr(ci->index);
    Sql::value_op_t valid = Sql::Value::load(elemPtr(ci->valid), Sql::getBoolTy(false));
    {
        IfGen convert(codeGen->CreateNot(valid->getLLVMValue()));
        iu_value_mapping_t values;
        for (size_t i = 0; i < conversion.inputs.size(); ++i) {
            _inputs.push_back(load(conversion.inputs[i]->columnInformation, elemPtr));
            values[conversion.inputs[i].get()] = _inputs.back().get();
        }
        Sql::value_op_t value = conversion.expression->evaluate(values);
        if (!Sql::equals(value->type, ci->type, Sql::SqlTypeEqualsMode::WithoutNullable)) {
            Sql::SqlType castType = ci->type;
            castType.nullable = value->type.nullable;
            value = Sql::Casts::cast(*value, castType, Sql::Casts::Context::Explicit);
        }
        if (!ci->type.nullable && Sql::isNullable(*value)) {
            auto & nullable = static_cast<const Sql::NullableValue &>(*value);
            {
                IfGen isNull(nullable.isNull());
                Sql::Operators::genRuntimeError("column \"" + ci->columnName + "\" contains null values");
            }
            value = nullable.getValue().clone();
        } else if (ci->type.nullable && !Sql::isNullable(*value)) {
            value = Sql::NullableValue::create(*value, cg_bool_t(false));
        }
        value->store(codeGen->CreatePointerCast(slot, stored->getType()));
    }
    llvm::Value * chosen = codeGen->CreateSelect(valid->getLLVMValue(), stored, codeGen->CreatePointerCast(slot, stored->getType()));
    return Sql::Value::load(chosen, ci->type);
}

} // end namespace Physical
} // end namespace Algebra
