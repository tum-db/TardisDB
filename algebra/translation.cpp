#include "algebra/translation.hpp"

#include <map>
#include <memory>
#include <stack>

#include "algebra/physical/expressions.hpp"
#include "algebra/physical/operators.hpp"
#include "runtime/SqlValues.hpp"
#include "sql/SqlValues.hpp"

using namespace Algebra;

namespace Algebra {

JoinMethod & joinMethod()
{
    thread_local JoinMethod method = JoinMethod::Hash;
    return method;
}

bool & indexJoin()
{
    thread_local bool enabled = true;
    return enabled;
}

using physical_aggregator_op_t = std::unique_ptr<Physical::Aggregations::Aggregator>;
using physical_expression_op_t = std::unique_ptr<Physical::Expressions::Expression>;
using physical_operator_op_t = std::unique_ptr<Physical::Operator>;

//-----------------------------------------------------------------------------
// Expression translation

class ExpressionTranslator : public Logical::Expressions::ExpressionVisitor {
public:
    ExpressionTranslator(Logical::Expressions::Expression & root)
    {
        root.accept(*this);
    }

    void traverse(Logical::Expressions::UnaryOperator & current)
    {
        current.getChild().accept(*this);
    }

    void traverse(Logical::Expressions::BinaryOperator & current)
    {
        current.getLeftChild().accept(*this);
        current.getRightChild().accept(*this);
    }

    physical_expression_op_t getResult()
    {
        assert(_translated.size() == 1);
        return std::move(_translated.top());
    }

    void visit(Logical::Expressions::Cast & exp)
    {
        // translate child
        traverse(exp);

        auto child = std::move( _translated.top() );
        _translated.pop();
        _translated.push( std::make_unique<Physical::Expressions::Cast>( std::move(child), exp.getType(), exp._context ) );
    }

    void visit(Logical::Expressions::Not & exp)
    {
        // translate child
        traverse(exp);

        auto child = std::move( _translated.top() );
        _translated.pop();
        _translated.push( std::make_unique<Physical::Expressions::Not>( exp.getType(), std::move(child) ) );
    }

    void visit(Logical::Expressions::IsNull & exp)
    {
        // translate child
        traverse(exp);

        auto child = std::move( _translated.top() );
        _translated.pop();
        _translated.push( std::make_unique<Physical::Expressions::IsNull>( std::move(child), exp._negated ) );
    }

    void visit(Logical::Expressions::And & exp)
    {
        // translate children
        traverse(exp);

        // the right child was visited last
        auto rightChild = std::move( _translated.top() );
        _translated.pop();
        auto leftChild = std::move( _translated.top() );
        _translated.pop();
        _translated.push( std::make_unique<Physical::Expressions::And>(
                exp.getType(),
                std::move(leftChild),
                std::move(rightChild)
        ) );
    }

    void visit(Logical::Expressions::Or & exp)
    {
        // translate children
        traverse(exp);

        // the right child was visited last
        auto rightChild = std::move( _translated.top() );
        _translated.pop();
        auto leftChild = std::move( _translated.top() );
        _translated.pop();
        _translated.push( std::make_unique<Physical::Expressions::Or>(
                exp.getType(),
                std::move(leftChild),
                std::move(rightChild)
        ) );
    }

    void visit(Logical::Expressions::Addition & exp)
    {
        // translate children
        traverse(exp);

        // the right child was visited last
        auto rightChild = std::move( _translated.top() );
        _translated.pop();
        auto leftChild = std::move( _translated.top() );
        _translated.pop();
        _translated.push( std::make_unique<Physical::Expressions::Addition>(
                exp.getType(),
                std::move(leftChild),
                std::move(rightChild)
        ) );
    }

    void visit(Logical::Expressions::Subtraction & exp)
    {
        // translate children
        traverse(exp);

        auto rightChild = std::move( _translated.top() );
        _translated.pop();
        auto leftChild = std::move( _translated.top() );
        _translated.pop();
        _translated.push( std::make_unique<Physical::Expressions::Subtraction>(
                exp.getType(),
                std::move(leftChild),
                std::move(rightChild)
        ) );
    }

    void visit(Logical::Expressions::Multiplication & exp)
    {
        // translate children
        traverse(exp);

        auto rightChild = std::move( _translated.top() );
        _translated.pop();
        auto leftChild = std::move( _translated.top() );
        _translated.pop();
        _translated.push( std::make_unique<Physical::Expressions::Multiplication>(
                exp.getType(),
                std::move(leftChild),
                std::move(rightChild)
        ) );
    }

    void visit(Logical::Expressions::Division & exp)
    {
        // translate children
        traverse(exp);

        auto rightChild = std::move( _translated.top() );
        _translated.pop();
        auto leftChild = std::move( _translated.top() );
        _translated.pop();
        _translated.push( std::make_unique<Physical::Expressions::Division>(
                exp.getType(),
                std::move(leftChild),
                std::move(rightChild)
        ) );
    }

    void visit(Logical::Expressions::Comparison & exp)
    {
        // translate children
        traverse(exp);

        auto rightChild = std::move( _translated.top() );
        _translated.pop();
        auto leftChild = std::move( _translated.top() );
        _translated.pop();

        _translated.push( std::make_unique<Physical::Expressions::Comparison>(
                exp.getType(),
                exp._mode,
                std::move(leftChild),
                std::move(rightChild)
        ) );
    }

    void visit(Logical::Expressions::Identifier & exp)
    {
        _translated.push( std::make_unique<Physical::Expressions::Identifier>(exp._iu) );
    }

    void visit(Logical::Expressions::Constant & exp)
    {
        // a constant takes the type of the column it is compared with or stored in; NULL is a NULL of it
        if (exp._value == Native::Sql::nullLiteral) {
            _translated.push( std::make_unique<Physical::Expressions::TypedNull>(exp.getType()) );
            return;
        }
        Sql::value_op_t sqlValue = Sql::Value::castString(exp._value, Sql::toNotNullableTy(exp.getType()));
        _translated.push( std::make_unique<Physical::Expressions::Constant>( std::move(sqlValue) ) );
    }

    void visit(Logical::Expressions::NullConstant & exp)
    {
        _translated.push( std::make_unique<Physical::Expressions::NullConstant>() );
    }

    void visit(Logical::Expressions::ArrayFunction & exp)
    {
        std::vector<physical_expression_op_t> arguments;
        for (auto & argument : exp._arguments) {
            argument->accept(*this);
            arguments.push_back(std::move(_translated.top()));
            _translated.pop();
        }
        _translated.push( std::make_unique<Physical::Expressions::ArrayFunction>(exp._function, exp.getType(), std::move(arguments)) );
    }

    void visit(Logical::Expressions::Random & exp)
    {
        _translated.push( std::make_unique<Physical::Expressions::Random>() );
    }

    void visit(Logical::Expressions::Coalesce & exp)
    {
        std::vector<physical_expression_op_t> arguments;
        for (auto & argument : exp._arguments) {
            argument->accept(*this);
            arguments.push_back(std::move(_translated.top()));
            _translated.pop();
        }
        _translated.push(std::make_unique<Physical::Expressions::Coalesce>(exp.getType(), std::move(arguments)));
    }

    void visit(Logical::Expressions::Case & exp)
    {
        auto translate = [this](std::vector<Logical::Expressions::exp_op_t> & expressions) {
            std::vector<physical_expression_op_t> out;
            for (auto & e : expressions) {
                e->accept(*this);
                out.push_back(std::move(_translated.top()));
                _translated.pop();
            }
            return out;
        };
        auto conditions = translate(exp._conditions);
        auto values = translate(exp._values);
        _translated.push(std::make_unique<Physical::Expressions::Case>(exp.getType(), std::move(conditions), std::move(values)));
    }

    void visit(Logical::Expressions::Extreme & exp)
    {
        std::vector<physical_expression_op_t> arguments;
        for (auto & argument : exp._arguments) {
            argument->accept(*this);
            arguments.push_back(std::move(_translated.top()));
            _translated.pop();
        }
        _translated.push(std::make_unique<Physical::Expressions::Extreme>(exp.getType(), exp._greatest, std::move(arguments)));
    }

    void visit(Logical::Expressions::IntegerOperation & exp)
    {
        traverse(exp);

        auto rightChild = std::move(_translated.top());
        _translated.pop();
        auto leftChild = std::move(_translated.top());
        _translated.pop();
        _translated.push(std::make_unique<Physical::Expressions::IntegerOperation>(exp.getType(), exp._operation, std::move(leftChild), std::move(rightChild)));
    }

    void visit(Logical::Expressions::LambdaCall & exp)
    {
        auto translate = [this](Logical::Expressions::Expression & e) {
            e.accept(*this);
            auto result = std::move(_translated.top());
            _translated.pop();
            return result;
        };
        auto lambda = translate(*exp._lambda);
        std::vector<physical_expression_op_t> arguments;
        for (auto & argument : exp._arguments) arguments.push_back(argument ? translate(*argument) : nullptr);
        _translated.push(std::make_unique<Physical::Expressions::LambdaCall>(std::move(lambda), std::move(arguments), exp.getType()));
    }

    void visit(Logical::Expressions::Let & exp)
    {
        std::vector<std::pair<iu_p_t, physical_expression_op_t>> values;
        for (size_t i = 0; i < exp._values.size(); ++i) {
            exp._values[i]->accept(*this);
            values.emplace_back(exp._attributes[i].get(), std::move(_translated.top()));
            _translated.pop();
        }
        exp._body->accept(*this);
        auto body = std::move(_translated.top());
        _translated.pop();
        _translated.push(std::make_unique<Physical::Expressions::Let>(std::move(values), std::move(body)));
    }

private:
    std::stack<physical_expression_op_t> _translated;
};

//-----------------------------------------------------------------------------
// Aggregator translation

struct AggregatorTranslator : public Logical::Aggregations::AggregatorVisitor {
    std::unique_ptr<Physical::Aggregations::Aggregator> _result;
    Logical::Aggregations::Aggregator & _input;
    QueryContext &_queryContext;

    AggregatorTranslator(Logical::Aggregations::Aggregator & input, QueryContext &queryContext) :
            _input(input) , _queryContext(queryContext)
    {
        input.accept(*this);
    }

    void visit(Logical::Aggregations::Keep & aggregator) override
    {
        const iu_set_t & required = _input.getRequired();
        if (required.size() != 1) {
            throw InvalidOperationException("'keep' should only require one iu");
        }
        _result = std::make_unique<Physical::Aggregations::Keep>(
                _queryContext, _input.getProduced(), *required.begin()
        );
    }

    void visit(Logical::Aggregations::Sum & aggregator) override
    {
        ExpressionTranslator expressionTranslator(aggregator.getExpression());
        physical_expression_op_t physicalExpression = expressionTranslator.getResult();
        _result = std::make_unique<Physical::Aggregations::Sum>(
                _queryContext, _input.getProduced(), std::move(physicalExpression)
        );
    }

    void visit(Logical::Aggregations::Avg & aggregator) override
    {
        ExpressionTranslator expressionTranslator(aggregator.getExpression());
        physical_expression_op_t physicalExpression = expressionTranslator.getResult();
        _result = std::make_unique<Physical::Aggregations::Avg>(
                _queryContext, _input.getProduced(), std::move(physicalExpression)
        );
    }

    void visit(Logical::Aggregations::CountAll & aggregator) override
    {
        _result = std::make_unique<Physical::Aggregations::CountAll>(_queryContext, _input.getProduced());
    }

    void visit(Logical::Aggregations::Min & aggregator) override
    {
        ExpressionTranslator expressionTranslator(aggregator.getExpression());
        physical_expression_op_t physicalExpression = expressionTranslator.getResult();
        _result = std::make_unique<Physical::Aggregations::Min>(
                _queryContext, _input.getProduced(), std::move(physicalExpression)
        );
    }
};

static physical_aggregator_op_t translateAggregator(Logical::Aggregations::Aggregator & aggregator, QueryContext &queryContext)
{
    AggregatorTranslator translator(aggregator,queryContext);
    return std::move(translator._result);
}

//-----------------------------------------------------------------------------
// Operator translation

class TreeTranslator : public Logical::OperatorVisitor {
public:
    std::stack<physical_operator_op_t> _translated;
    QueryContext &_queryContext;

    TreeTranslator(const Logical::Operator & root, QueryContext &queryContext) : _queryContext(queryContext)
    {
        // I won't change anything. I promise.
        // The alternative would be a const version of OperatorVisitor.
        auto & current = const_cast<Logical::Operator &>(root);
        traverse(current);
    }

    // post order
    void traverse(Logical::Operator & current)
    {
        // ...
        switch (current.arity()) {
            case 0:
                // NOP
                break;
            case 1: {
                auto & unOp = dynamic_cast<const Logical::UnaryOperator &>(current);
                traverse(unOp.getChild());
                break;
            }
            case 2: {
                auto & binOp = dynamic_cast<const Logical::BinaryOperator &>(current);
                traverse(binOp.getLeftChild());
                traverse(binOp.getRightChild());
                break;
            }
            default:
                unreachable();
        }

        current.accept(*this); // translate
        // ...
    }

    physical_operator_op_t getResult()
    {
        assert(_translated.size() == 1);
        return std::move(_translated.top());
    }

    void visit(Logical::Fixpoint & op) override
    {
        auto step = std::move(_translated.top());
        _translated.pop();
        auto initial = std::move(_translated.top());
        _translated.pop();
        auto & state = *static_cast<Physical::FixpointState *>(_queryContext.workingTables.at(&op._workingTable));
        _translated.push(std::make_unique<Physical::Fixpoint>(op, std::move(initial), std::move(step), state, _queryContext));
    }

    void visit(Logical::Window & op) override
    {
        auto child = std::move(_translated.top());
        _translated.pop();
        _translated.push(std::make_unique<Physical::Window>(op, std::move(child), _queryContext));
    }

    void visit(Logical::Aggregation & op) override
    {
        auto child = std::move(_translated.top());
        _translated.pop();
        _translated.push(std::make_unique<Physical::Aggregation>(op, std::move(child), _queryContext));
    }

    void visit(Logical::GroupBy & op) override
    {
        auto child = std::move(_translated.top());
        _translated.pop();

        std::vector<physical_aggregator_op_t> aggregations;
        for (auto & logicalAggregator : op._aggregations) {
            aggregations.push_back( translateAggregator(*logicalAggregator,_queryContext) );
        }

        _translated.push( std::make_unique<Physical::GroupBy>(
            op,
            std::move(child),
            std::move(aggregations),
            _queryContext
        ) );
    }

    /// The tuples of the indexed table per tuple of a scan on the probe side from which the index join
    /// is faster than the hash join (measured: 30 at 1.5M tuples, 20 at 150K)
    static constexpr size_t indexJoinRatio = 32;

    /// The scan of a side, below its selections, or nullptr
    static const Logical::TableScan * scanOf(const Logical::Operator & side)
    {
        const Logical::Operator * op = &side;
        while (auto * select = dynamic_cast<const Logical::Select *>(op)) op = &select->getChild();
        return dynamic_cast<const Logical::TableScan *>(op);
    }

    /// An index join, if a side is a scan (also below selections) of a table whose BranchIndex in the
    /// scanned branch is on columns of pairs' expressions of that side, and the other side, if it
    /// is a scan, has at most 1/indexJoinRatio of the tuples of that table: a lookup per tuple (with its
    /// cache misses in the tree and the table) costs about as much as hashing 30 tuples of a scan; the
    /// right side first. \returns Whether it pushed one
    bool tryIndexJoin(Logical::Join & op, physical_operator_op_t & leftChild, physical_operator_op_t & rightChild,
                      std::vector<std::pair<physical_expression_op_t, physical_expression_op_t>> & joinPairs)
    {
        const bool forced = op._method == Logical::Join::Method::Index; // the right side, by the index named
        for (const bool rightIndexed : {true, false}) {
            if (forced && !rightIndexed) continue;
            const Logical::TableScan * scan = scanOf(rightIndexed ? op.getRightChild() : op.getLeftChild());
            const Logical::TableScan * probeScan = scanOf(rightIndexed ? op.getLeftChild() : op.getRightChild());
            physical_operator_op_t & indexed = rightIndexed ? rightChild : leftChild;
            if (scan == nullptr || Physical::IndexJoin::indexedScan(*indexed) == nullptr) continue;
            if (!forced && probeScan != nullptr && probeScan->getTable().size() * indexJoinRatio > scan->getTable().size()) continue;
            // the pair of each column of the side that the join compares
            std::map<size_t, size_t> pairOfColumn;
            for (size_t i = 0; i < op._joinExprVec.size(); ++i) {
                auto & cmp = static_cast<Logical::Expressions::Comparison &>(*op._joinExprVec[i]);
                auto * column = dynamic_cast<Logical::Expressions::Identifier *>(rightIndexed ? &cmp.getRightChild() : &cmp.getLeftChild());
                if (column == nullptr || column->_iu->columnInformation == nullptr) continue;
                pairOfColumn.emplace(column->_iu->columnInformation->index, i);
            }
            // the index of the branch whose columns the pairs cover: of the most columns, then of the first pair
            const BranchIndex * index = nullptr;
            std::vector<size_t> keyPairs;
            for (auto & candidate : scan->getTable()._indexes) {
                if (candidate->branch != scan->getBranchId() || (forced && candidate->name != op._index)) continue;
                std::vector<size_t> pairs;
                for (size_t column : candidate->columns) {
                    auto pair = pairOfColumn.find(column);
                    if (pair == pairOfColumn.end()) break;
                    pairs.push_back(pair->second);
                }
                if (pairs.size() != candidate->columns.size()) continue;
                if (index != nullptr && (pairs.size() < keyPairs.size() || (pairs.size() == keyPairs.size() && pairs.front() >= keyPairs.front()))) continue;
                index = candidate.get();
                keyPairs = std::move(pairs);
            }
            if (index == nullptr) continue;
            // the pairs as (probe side, indexed side)
            Physical::IndexJoin::join_pair_vec_t pairs;
            for (auto & pair : joinPairs) {
                if (rightIndexed) pairs.emplace_back(std::move(pair.first), std::move(pair.second));
                else pairs.emplace_back(std::move(pair.second), std::move(pair.first));
            }
            physical_operator_op_t & probe = rightIndexed ? leftChild : rightChild;
            _translated.push(std::make_unique<Physical::IndexJoin>(op, std::move(probe), std::move(indexed), *index,
                                                                   std::move(pairs), std::move(keyPairs), _queryContext));
            return true;
        }
        return false;
    }

    void visit(Logical::Join & op) override
    {
        auto rightChild = std::move( _translated.top() );
        _translated.pop();
        auto leftChild = std::move( _translated.top() );
        _translated.pop();

        bool equiConditionsOnly = true;
        std::vector<std::pair<physical_expression_op_t, physical_expression_op_t>> joinPairs;
        for (auto& joinExpr : op._joinExprVec) {
            if (Logical::Expressions::Comparison * cmp = dynamic_cast<Logical::Expressions::Comparison *>(joinExpr.get())) {
                if (cmp->_mode != Logical::Expressions::ComparisonMode::eq) {
                    throw NotImplementedException();
                    equiConditionsOnly = false;
                }

                ExpressionTranslator leftExprTranslator(cmp->getLeftChild());
                physical_expression_op_t leftExpr = leftExprTranslator.getResult();
                ExpressionTranslator rightExprTranslator(cmp->getRightChild());
                physical_expression_op_t rightExpr = rightExprTranslator.getResult();
#ifndef NDEBUG
                // the first expression of a pair reads the build side (left), the second the probe side (right)
                auto within = [](const Logical::Expressions::Expression & exp, const Logical::Operator & side) {
                    const iu_set_t & produced = side.getProduced();
                    for (iu_p_t iu : Logical::collectRequired(exp)) if (produced.count(iu) != 1) return false;
                    return true;
                };
                if (!within(cmp->getLeftChild(), op.getLeftChild()) || !within(cmp->getRightChild(), op.getRightChild())) {
                    throw std::runtime_error("join pair order");
                }
#endif
                joinPairs.push_back(std::make_pair(std::move(leftExpr), std::move(rightExpr)));
            } else {
                throw NotImplementedException();
                // e.g. or construction within an expression -> block nested loop join
            }
        }

        if (!op._nullExtended.empty()) {
            // an outer join: the hash table of the right side, which the tuples of the left side probe
            for (auto & pair : joinPairs) std::swap(pair.first, pair.second);
            auto join = std::make_unique<Physical::HashJoin>(op, std::move(rightChild), std::move(leftChild), std::move(joinPairs), _queryContext, true);
            join->setOuter();
            _translated.push(std::move(join));
            return;
        }
        if (op._method == Logical::Join::Method::Hash && indexJoin() &&
            tryIndexJoin(op, leftChild, rightChild, joinPairs)) {
            return;
        }

        switch (op._method) {
            case Logical::Join::Method::BuildLeft:
                _translated.push(std::make_unique<Physical::HashJoin>(op, std::move(leftChild), std::move(rightChild), std::move(joinPairs), _queryContext));
                break;
            case Logical::Join::Method::Merge:
                if (!Physical::MergeJoin::canJoin(joinPairs)) throw std::runtime_error("the keys of the merge join have no order");
                _translated.push(std::make_unique<Physical::MergeJoin>(op, std::move(leftChild), std::move(rightChild), std::move(joinPairs), _queryContext));
                break;
            case Logical::Join::Method::Index:
                if (!tryIndexJoin(op, leftChild, rightChild, joinPairs)) {
                    throw std::runtime_error("index " + op._index + " does not join the right side on a column of the join condition");
                }
                break;
            case Logical::Join::Method::Hash: {
                if (joinMethod() == JoinMethod::Merge && Physical::MergeJoin::canJoin(joinPairs)) {
                    _translated.push(std::make_unique<Physical::MergeJoin>(op, std::move(leftChild), std::move(rightChild),
                                                                           std::move(joinPairs), _queryContext));
                    break;
                }
                // the hash table of the side with fewer tuples, if both scan tables (a working table counts as small)
                const Logical::TableScan * left = scanOf(op.getLeftChild()), * right = scanOf(op.getRightChild());
                if (left != nullptr && right != nullptr && left->getTable().size() > right->getTable().size()) {
                    for (auto & pair : joinPairs) std::swap(pair.first, pair.second);
                    _translated.push(std::make_unique<Physical::HashJoin>(op, std::move(rightChild), std::move(leftChild), std::move(joinPairs),
                                                                          _queryContext, true));
                    break;
                }
                _translated.push( std::make_unique<Physical::HashJoin>(
                    op,
                    std::move(leftChild),
                    std::move(rightChild),
                    std::move(joinPairs),
                    _queryContext
                ) );
                break;
            }
            default:
                throw NotImplementedException();
        }
    }

    void visit(Logical::Map & op) override
    {
        auto child = std::move(_translated.top());
        _translated.pop();

        std::vector<Physical::Mapping> mappings;
        for (auto & mapping : op._mappings) {
            ExpressionTranslator expTranslator(*mapping.exp);
            mappings.push_back({ mapping.src, expTranslator.getResult() });
        }
        _translated.push( std::make_unique<Physical::Map>(op, std::move(child), std::move(mappings), _queryContext) );
    }

    void visit(Logical::Insert & op) override
    {
        _translated.push( std::make_unique<Physical::Insert>(
                op,
                op.getTable(),
                op.getTuples(),
                _queryContext,
                op.getBranchId()
        ) );
    }

    void visit(Logical::InsertQuery & op) override
    {
        auto child = std::move(_translated.top());
        _translated.pop();
        _translated.push(std::make_unique<Physical::InsertQuery>(op, std::move(child), _queryContext));
    }

    void visit(Logical::Update & op) override
    {
        auto child = std::move(_translated.top());
        _translated.pop();

        Physical::Update::update_expressions_t expressions;
        for (auto & [iu, expression] : op.updateExpressions) {
            ExpressionTranslator translator(*expression);
            expressions.emplace_back(iu, translator.getResult());
        }

        _translated.push( std::make_unique<Physical::Update>(
                op,
                std::move(child),
                op.getTable(),
                op.getUpdateIUValuePairs(),
                op.getBranchId(),
                _queryContext,
                std::move(expressions)
        ) );
    }

    void visit(Logical::Delete & op) override
    {
        auto child = std::move(_translated.top());
        _translated.pop();

        _translated.push( std::make_unique<Physical::Delete>(
                op,
                std::move(child),
                op.getTIDIU(),
                op.getTable(),
                _queryContext,
                op.getBranchId()
        ));
    }

    void visit(Logical::Result & op) override
    {
        auto child = std::move(_translated.top());
        _translated.pop();

        switch (op._type) {
            case Logical::Result::Type::PrintToStdOut: {
                _translated.push( std::make_unique<Physical::Print>(
                        op,
                        std::move(child),
                        _queryContext
                ) );
                break;
            }
            case Logical::Result::Type::TupleStreamHandler: {
                _translated.push( std::make_unique<Physical::TupleStream>(
                        op,
                        std::move(child),
                        _queryContext
                ) );
                break;
            }
            default:
                throw NotImplementedException();
        }
    }

    void visit(Logical::Select & op) override
    {
        auto child = std::move(_translated.top());
        _translated.pop();

        ExpressionTranslator expTranslator(*op._exp);
        physical_expression_op_t exp = expTranslator.getResult();

        _translated.push( std::make_unique<Physical::Select>(
            op,
            std::move(child),
            std::move(exp),
            _queryContext
        ) );
    }

    void visit(Logical::TableScan & op) override
    {
        auto working = _queryContext.workingTables.find(&op.getTable());
        if (working != _queryContext.workingTables.end()) {
            _translated.push(std::make_unique<Physical::WorkingTableScan>(op, *static_cast<Physical::FixpointState *>(working->second), _queryContext));
            return;
        }
        _translated.push( std::make_unique<Physical::TableScan>(
            op,
            op.getTable(),
            op.getBranchId(),
            _queryContext
        ) );
    }

    void visit(Logical::BranchAggregation & op) override
    {
        std::vector<physical_expression_op_t> predicates;
        for (auto & predicate : op._predicates) {
            ExpressionTranslator translator(*predicate);
            predicates.push_back(translator.getResult());
        }

        _translated.push( std::make_unique<Physical::BranchAggregation>(
            op,
            std::move(predicates),
            _queryContext
        ) );
    }

    void visit(Logical::BranchDiff & op) override
    {
        std::vector<physical_expression_op_t> predicates;
        for (auto & predicate : op._predicates) {
            ExpressionTranslator translator(*predicate);
            predicates.push_back(translator.getResult());
        }

        _translated.push( std::make_unique<Physical::BranchDiff>(
            op,
            std::move(predicates),
            _queryContext
        ) );
    }

};

std::unique_ptr<Physical::Expressions::Expression> translateExpression(Logical::Expressions::Expression & expression)
{
    ExpressionTranslator translator(expression);
    return translator.getResult();
}

std::unique_ptr<Physical::Operator> translateToPhysicalTree(const Logical::Operator & resultOperator, QueryContext &queryContext)
{
    TreeTranslator t(resultOperator,queryContext);
    return t.getResult();
}

} // end namespace Algebra
