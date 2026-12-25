
#include "expressions.hpp"

namespace Algebra {
namespace Logical {
namespace Expressions {

void Cast::accept(ExpressionVisitor & visitor)
{
    visitor.visit(*this);
}

void Not::accept(ExpressionVisitor & visitor)
{
    visitor.visit(*this);
}

void And::accept(ExpressionVisitor & visitor)
{
    visitor.visit(*this);
}

void Or::accept(ExpressionVisitor & visitor)
{
    visitor.visit(*this);
}

void Addition::accept(ExpressionVisitor & visitor)
{
    visitor.visit(*this);
}

void Subtraction::accept(ExpressionVisitor & visitor)
{
    visitor.visit(*this);
}

void Multiplication::accept(ExpressionVisitor & visitor)
{
    visitor.visit(*this);
}

void Division::accept(ExpressionVisitor & visitor)
{
    visitor.visit(*this);
}

void IsNull::accept(ExpressionVisitor & visitor)
{
    visitor.visit(*this);
}

void Comparison::accept(ExpressionVisitor & visitor)
{
    visitor.visit(*this);
}

void Identifier::accept(ExpressionVisitor & visitor)
{
    visitor.visit(*this);
}

void Constant::accept(ExpressionVisitor & visitor)
{
    visitor.visit(*this);
}

void NullConstant::accept(ExpressionVisitor & visitor)
{
    visitor.visit(*this);
}

void ArrayFunction::accept(ExpressionVisitor & visitor)
{
    visitor.visit(*this);
}

void Coalesce::accept(ExpressionVisitor & visitor)
{
    visitor.visit(*this);
}

void Case::accept(ExpressionVisitor & visitor)
{
    visitor.visit(*this);
}

void Extreme::accept(ExpressionVisitor & visitor)
{
    visitor.visit(*this);
}

void IntegerOperation::accept(ExpressionVisitor & visitor)
{
    visitor.visit(*this);
}

void LambdaCall::accept(ExpressionVisitor & visitor)
{
    visitor.visit(*this);
}

void Let::accept(ExpressionVisitor & visitor)
{
    visitor.visit(*this);
}

void Random::accept(ExpressionVisitor & visitor)
{
    visitor.visit(*this);
}

} // end namespace Expressions
} // end namespace Logical
} // end namespace Algebra
