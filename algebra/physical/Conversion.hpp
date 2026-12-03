// Columns that ALTER COLUMN ... TYPE converted: a version that holds no value of such a column converts the replaced column when it is read

#pragma once

#include <functional>
#include <memory>
#include <unordered_map>
#include <vector>

#include "algebra/physical/Operator.hpp"
#include "algebra/physical/expressions.hpp"
#include "foundations/Database.hpp"
#include "foundations/InformationUnit.hpp"
#include "sql/SqlValues.hpp"

namespace Algebra {
namespace Physical {

/// The conversions an operator compiles into its code when it reads the columns of versions
class Conversions {
public:
    explicit Conversions(const Table & table);

    ~Conversions();

    /// \returns The value of the column in a version, whose stored columns \p elemPtr points to by their position
    Sql::value_op_t load(ci_p_t ci, const std::function<llvm::Value *(size_t)> & elemPtr);

private:
    struct Conversion {
        std::vector<std::unique_ptr<InformationUnit>> inputs; // the columns of the expression, by conversionColumns
        Expressions::exp_op_t expression;                     // of the type of the column, maybe nullable
    };

    Conversion & prepare(ci_p_t ci);

    const Table & _table;
    std::unordered_map<size_t, Conversion> _conversions;
    std::vector<Sql::value_op_t> _inputs; // the values the expressions read, alive until the code is generated
};

} // end namespace Physical
} // end namespace Algebra
