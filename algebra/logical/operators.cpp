
#include "algebra/logical/operators.hpp"

#include "foundations/exceptions.hpp"
#include "sql/SqlType.hpp"

namespace Algebra {
namespace Logical {

//-----------------------------------------------------------------------------
// Operator

Operator * Operator::getRoot()
{
    Operator * root = this;
    while (root->getParent() != nullptr) {
        root = root->getParent();
    }
    return root;
}

const iu_set_t & Operator::getProduced() const
{
    if (!producedUpToDate) {
        auto mutable_this = const_cast<Operator *>(this);
        // it is most likely that the whole tree is not up to date
        mutable_this->updateProducedSets();
    }
    return produced;
}

const iu_set_t & Operator::getRequired() const
{
    if (!requiredUpToDate) {
        auto mutable_this = const_cast<Operator *>(this);
        // it is most likely that the whole tree is not up to date
        mutable_this->updateRequiredSets();
    }
    return required;
}

void Operator::updateProducedSets()
{
    Operator * root = getRoot();
    root->updateProducedSetsTraverser();
}

void Operator::updateRequiredSets()
{
    Operator * root = getRoot();
    root->updateRequiredSetsTraverser();
}

void Operator::refreshSets()
{
    Operator * root = getRoot();
    root->updateProducedSetsTraverser();
    root->updateRequiredSetsTraverser();
}

std::unique_ptr<Operator> UnaryOperator::takeChild()
{
    child->parent = nullptr;
    return std::move(child);
}

//-----------------------------------------------------------------------------
// NullaryOperator

NullaryOperator::NullaryOperator(IUFactory & iuFactory) :
        Operator(iuFactory)
{ }

NullaryOperator::~NullaryOperator()
{ }

size_t NullaryOperator::arity() const
{
    return 0;
}

void NullaryOperator::updateProducedSetsTraverser()
{
    computeProduced();
    producedUpToDate = true;
}

void NullaryOperator::updateRequiredSetsTraverser()
{
    computeRequired();
    requiredUpToDate = true;
}

//-----------------------------------------------------------------------------
// UnaryOperator
UnaryOperator::UnaryOperator(std::unique_ptr<Operator> input) :
        Operator(input->getIUFactory()),
        child(std::move(input))
{
    child->parent = this;
}

UnaryOperator::~UnaryOperator()
{ }

size_t UnaryOperator::arity() const
{
    return 1;
}

void UnaryOperator::updateProducedSetsTraverser()
{
    child->updateProducedSetsTraverser();
    computeProduced();
    producedUpToDate = true;
}

void UnaryOperator::updateRequiredSetsTraverser()
{
    computeRequired();
    requiredUpToDate = true;
    child->updateRequiredSetsTraverser();
}

//-----------------------------------------------------------------------------
// BinaryOperator

BinaryOperator::BinaryOperator(std::unique_ptr<Operator> leftInput, std::unique_ptr<Operator> rightInput) :
        Operator(leftInput->getIUFactory()),
        leftChild(std::move(leftInput)),
        rightChild(std::move(rightInput))
{
    leftChild->parent = this;
    rightChild->parent = this;
}

BinaryOperator::~BinaryOperator()
{ }

size_t BinaryOperator::arity() const
{
    return 2;
}

void BinaryOperator::updateProducedSetsTraverser()
{
    leftChild->updateProducedSetsTraverser();
    rightChild->updateProducedSetsTraverser();
    computeProduced();
    producedUpToDate = true;
}

void BinaryOperator::updateRequiredSetsTraverser()
{
    computeRequired();
    requiredUpToDate = true;
    leftChild->updateRequiredSetsTraverser();
    rightChild->updateRequiredSetsTraverser();

    splitRequiredSet();
}

void BinaryOperator::splitRequiredSet()
{
    // the required ius by the side that produces them (the required set of a child are its inputs)
    leftRequired.clear();
    rightRequired.clear();
    const iu_set_t & leftProduced = leftChild->getProduced();
    std::set_intersection(required.begin(), required.end(), leftProduced.begin(), leftProduced.end(),
                          std::inserter(leftRequired, leftRequired.end()));
    const iu_set_t & rightProduced = rightChild->getProduced();
    std::set_intersection(required.begin(), required.end(), rightProduced.begin(), rightProduced.end(),
                          std::inserter(rightRequired, rightRequired.end()));
}

//-----------------------------------------------------------------------------
// GroupBy operator

namespace Aggregations {

iu_p_t Aggregator::getProduced()
{
    if (!_producedUpToDate) {
        computeProduced();
        _producedUpToDate = true;
    }
    return _produced;
}

const iu_set_t & Aggregator::getRequired()
{
    if (!_requiredUpToDate) {
        computeRequired();
        _requiredUpToDate = true;
    }
    return _required;
}

void Aggregator::computeProduced()
{
    _produced = _iuFactory.createIU(getResultType());
}

void Keep::computeRequired()
{
    _required.clear();
    _required.insert(_keep);
}

void Sum::computeRequired()
{
    _required = collectRequired(*_expression);
}

Avg::Avg(IUFactory & iuFactory, logical_exp_op_t exp) :
        Aggregator(iuFactory),
        _expression(std::move(exp))
{
    Sql::SqlType type = _expression->getType();
    if (type.typeID == Sql::SqlType::TypeID::NumericID) {
        // TODO change precision?
    } else {
        type = Sql::getNumericFullLengthTy(4);
        auto cast = std::make_unique<Expressions::Cast>(std::move(_expression), type);
        _expression = std::move(cast);
    }
}

void Avg::computeRequired()
{
    _required = collectRequired(*_expression);
}

void CountAll::computeRequired()
{
    _required.clear();
}

void Min::computeRequired()
{
    _required = collectRequired(*_expression);
}

} // end namespace Aggregations

GroupBy::GroupBy(std::unique_ptr<Operator> input, std::vector<std::unique_ptr<Aggregations::Aggregator>> aggregations) :
        UnaryOperator(std::move(input)),
        _aggregations(std::move(aggregations))
{
    for (auto & aggregation : _aggregations) {
        aggregation->parent = this;
    }
}

void GroupBy::accept(OperatorVisitor & visitor)
{
    visitor.visit(*this);
}

void GroupBy::computeProduced()
{
    produced.clear();

    // add aggregated values
    for (auto & aggregation : _aggregations) {
        produced.insert( aggregation->getProduced() );
    }
}

void GroupBy::computeRequired()
{
    required.clear();

    // the group by operator doesn't pass up IUs of its child

    // add the input ius of all aggregator functions
    for (auto & aggregation : _aggregations) {
        iu_set_t funcRequired = aggregation->getRequired();
        required.insert(funcRequired.begin(), funcRequired.end());
    }
}

//-----------------------------------------------------------------------------
// Aggregation operator

bool Aggregation::aggregateType(Function function, Sql::SqlType input, Sql::SqlType & result)
{
    using ID = Sql::SqlType::TypeID;
    const ID id = input.typeID;
    auto isNumber = [](ID t) { return t == ID::IntegerID || t == ID::LongIntegerID || t == ID::NumericID || t == ID::DoubleID; };
    if (function == Function::CountAll || function == Function::Count) {
        result = Sql::getNumericFullLengthTy(0, false);
        return true;
    }
    if (function == Function::Mode) {
        // one of the values, a string as text
        if (id == ID::ArrayID || id == ID::LambdaID || id == ID::UnknownID) return false;
        result = id == ID::CharID || id == ID::VarcharID ? Sql::getTextTy(true) : Sql::toNullableTy(input);
        return true;
    }
    if (function == Function::ArrayAgg) {
        // an array of the values, or of one dimension more
        if (id == ID::ArrayID) { result = Sql::toNullableTy(input); return true; }
        if (!isNumber(id) && id != ID::BoolID && id != ID::DateID && id != ID::TimestampID && id != ID::TextID && id != ID::CharID && id != ID::VarcharID) return false;
        result = Sql::getArrayTy(Sql::toNotNullableTy(input), true);
        return true;
    }
    const bool arithmetic = function == Function::Sum || function == Function::Avg;
    if (id == ID::ArrayID) {
        if (!arithmetic) { result = Sql::toNullableTy(input); return true; }
        if (!isNumber(Sql::getElementTy(input).typeID)) return false;
        result = Sql::getArrayTy(Sql::getDoubleTy(), true);
        return true;
    }
    if (arithmetic && !isNumber(id)) return false;
    if (!isNumber(id) && id != ID::DateID && id != ID::TimestampID && id != ID::TextID) return false;
    if (id == ID::LongIntegerID || (function == Function::Sum && id == ID::IntegerID)) result = Sql::getNumericFullLengthTy(0, true);
    else result = Sql::toNullableTy(input);
    return true;
}

void Aggregation::accept(OperatorVisitor & visitor)
{
    visitor.visit(*this);
}

void Aggregation::computeProduced()
{
    produced.clear();
    for (auto & key : _keys) produced.insert(key.output);
    for (auto & aggregate : _aggregates) produced.insert(aggregate.output);
}

void Aggregation::computeRequired()
{
    required.clear();
    for (auto & key : _keys) required.insert(key.input);
    for (auto & aggregate : _aggregates) if (aggregate.input != nullptr) required.insert(aggregate.input);
}

//-----------------------------------------------------------------------------
// Window operator

void Window::accept(OperatorVisitor & visitor)
{
    visitor.visit(*this);
}

void Window::computeProduced()
{
    produced.clear();
    const iu_set_t & childProduced = child->getProduced();
    produced.insert(childProduced.begin(), childProduced.end());
    for (auto & call : _calls) produced.insert(call.output);
}

void Window::computeRequired()
{
    required.clear();
    // what the parent expects, except the results, and the inputs of the functions
    for (iu_p_t iu : computeExpected(parent, this)) {
        if (std::none_of(_calls.begin(), _calls.end(), [iu](const Call & c) { return c.output == iu; })) required.insert(iu);
    }
    required.insert(_partition.begin(), _partition.end());
    for (auto & key : _order) required.insert(key.input);
    for (auto & call : _calls) {
        for (iu_p_t a : call.arguments) if (a != nullptr) required.insert(a);
        if (call.start.offset != nullptr) required.insert(call.start.offset);
        if (call.end.offset != nullptr) required.insert(call.end.offset);
    }
}

//-----------------------------------------------------------------------------
// Fixpoint operator

void Fixpoint::accept(OperatorVisitor & visitor)
{
    visitor.visit(*this);
}

void Fixpoint::computeProduced()
{
    produced.clear();
    produced.insert(_outputs.begin(), _outputs.end());
}

void Fixpoint::computeRequired()
{
    required.clear();
    required.insert(_initialColumns.begin(), _initialColumns.end());
    required.insert(_stepColumns.begin(), _stepColumns.end());
}

//-----------------------------------------------------------------------------
// Join operator

void Join::accept(OperatorVisitor & visitor)
{
    visitor.visit(*this);
}

void Join::computeProduced()
{
    produced.clear();

    const auto & left_ui_set = leftChild->getProduced();
    const auto & right_ui_set = rightChild->getProduced();

    produced.insert(left_ui_set.begin(), left_ui_set.end());
    produced.insert(right_ui_set.begin(), right_ui_set.end());
    for (auto & [input, output] : _nullExtended) produced.insert(output);
}

void Join::computeRequired()
{
    required.clear();

    // the join operator just merges two tuple streams, therefore it requires every IU of its parent (of an outer join, the
    // inputs of the nullable attributes in their place)
    iu_set_t expected = computeExpected(parent, this);
    for (iu_p_t iu : expected) {
        auto it = std::find_if(_nullExtended.begin(), _nullExtended.end(), [iu](const std::pair<iu_p_t, iu_p_t> & p) { return p.second == iu; });
        required.insert(it == _nullExtended.end() ? iu : it->first);
    }

    // add the join attributes (they might not be needed by the parent operator)
    for (auto& expr : _joinExprVec) {
        iu_set_t exprRequired = collectRequired(*expr);
        required.insert(exprRequired.begin(), exprRequired.end());
    }
}

//-----------------------------------------------------------------------------
// Map operator

void Map::accept(OperatorVisitor & visitor)
{
    visitor.visit(*this);
}

void Map::computeProduced()
{
    produced.clear();
    const iu_set_t & childProduced = child->getProduced();
    produced.insert(childProduced.begin(), childProduced.end());
    for (auto & mapping : _mappings) produced.insert(mapping.src);
}

void Map::computeRequired()
{
    required.clear();
    // what the parent expects, except the computed attributes, and what the expressions read
    iu_set_t expected = computeExpected(parent, this);
    for (iu_p_t iu : expected) {
        bool computed = std::any_of(_mappings.begin(), _mappings.end(), [iu](const Mapping & m) { return m.src == iu; });
        if (!computed) required.insert(iu);
    }
    for (auto & mapping : _mappings) {
        iu_set_t expRequired = collectRequired(*mapping.exp);
        required.insert(expRequired.begin(), expRequired.end());
    }
}

//-----------------------------------------------------------------------------
// Select operator

void Select::accept(OperatorVisitor & visitor)
{
    visitor.visit(*this);
}

void Select::computeProduced()
{
    produced.clear();

    const iu_set_t & childProduced = child->getProduced();
    produced.insert(childProduced.begin(), childProduced.end());
}

void Select::computeRequired()
{
    required.clear();

    // parent IUs + attr IU
    iu_set_t expected = computeExpected(parent, this);
    required.insert(expected.begin(), expected.end());
    iu_set_t expRequired = collectRequired(*_exp);
    required.insert(expRequired.begin(), expRequired.end());
}

//-----------------------------------------------------------------------------
// TableScan operator

void TableScan::accept(OperatorVisitor & visitor)
{
    visitor.visit(*this);
}

void TableScan::computeProduced()
{
    if (!produced.empty()) {
        // the produced set of this operator stays always the same
        return;
    }

    // collect the produced attributes: all columns of the table, also those of other branches, which
    // the scanned branch does not see by name but whose values its writes keep
    for (size_t column = 0; column < _table.getColumnCount(); ++column) {
        auto iu =  _iuFactory.createIU(getUID(), _table.getCI(column));
        produced.insert(iu);
    }

    //Produce TID column
    std::unique_ptr<ColumnInformation> &columnInformation = _table.getTIDColumnInformation();
    auto iu =  _iuFactory.createIU(getUID(), columnInformation.get());
    produced.insert(iu);
}

void TableScan::computeRequired()
{
    required.clear();

    iu_set_t expected = computeExpected(parent, this);
    required.insert(expected.begin(), expected.end());
}
//-----------------------------------------------------------------------------
// BranchAggregation operator

BranchAggregation::Strategy BranchAggregation::_strategy = Strategy::Shared;

BranchAggregation::BranchAggregation(IUFactory &iuFactory, Table & table, std::vector<branch_id_t> branches) :
        NullaryOperator(iuFactory),
        _table(table),
        _branches(std::move(branches))
{ }

void BranchAggregation::accept(OperatorVisitor & visitor)
{
    visitor.visit(*this);
}

iu_p_t BranchAggregation::getColumnIU(const std::string & columnName)
{
    auto it = _columnIUs.find(columnName);
    if (it != _columnIUs.end()) {
        return it->second;
    }
    // the analyser made sure that every branch has the column
    iu_p_t iu = _iuFactory.createIU(getUID(), _table.findColumn(columnName, _branches));
    _columnIUs[columnName] = iu;
    return iu;
}

iu_p_t BranchAggregation::addBranchOutput()
{
    if (_branchIU == nullptr) {
        _branchIU = _iuFactory.createIU(Sql::getTextTy(false));
    }
    return _branchIU;
}

iu_p_t BranchAggregation::addAggregate(Function function, iu_p_t input)
{
    // counts and sums of integers are 64-bit numerics without fractional digits (results cannot
    // hold long integers); the other aggregates keep the type of their input. They skip NULLs, and
    // all but count are NULL for a group without values
    Sql::SqlType type = Sql::getNumericFullLengthTy(0, false);
    const auto inputType = (input != nullptr) ? input->sqlType.typeID : Sql::SqlType::TypeID::UnknownID;
    if (function != Function::Count && inputType != Sql::SqlType::TypeID::LongIntegerID &&
        !(function == Function::Sum && inputType == Sql::SqlType::TypeID::IntegerID)) {
        type = Sql::toNotNullableTy(input->sqlType);
    }
    type.nullable = (function != Function::Count && input != nullptr && input->sqlType.nullable);
    iu_p_t produced = _iuFactory.createIU(type);
    _aggregates.push_back({function, input, produced});
    return produced;
}

void BranchAggregation::addPredicate(logical_exp_op_t predicate)
{
    _predicates.push_back(std::move(predicate));
}

void BranchAggregation::computeProduced()
{
    produced.clear();
    if (_branchIU != nullptr) {
        produced.insert(_branchIU);
    }
    for (auto & aggregate : _aggregates) {
        produced.insert(aggregate.produced);
    }
}

void BranchAggregation::computeRequired()
{
    // the scanned columns are read by the operator itself
    required.clear();
}

//-----------------------------------------------------------------------------
// BranchDiff operator

BranchDiff::BranchDiff(IUFactory &iuFactory, Table & table, branch_id_t first, branch_id_t second) :
        NullaryOperator(iuFactory),
        _table(table),
        _first(first),
        _second(second)
{ }

void BranchDiff::accept(OperatorVisitor & visitor)
{
    visitor.visit(*this);
}

iu_p_t BranchDiff::getColumnIU(const std::string & columnName)
{
    auto it = _columnIUs.find(columnName);
    if (it != _columnIUs.end()) {
        return it->second;
    }
    iu_p_t iu = _iuFactory.createIU(getUID(), _table.findColumn(columnName, {_first, _second}));
    _columnIUs[columnName] = iu;
    return iu;
}

iu_p_t BranchDiff::getBranchIU()
{
    if (_branchIU == nullptr) {
        _branchIU = _iuFactory.createIU(Sql::getTextTy(false));
    }
    return _branchIU;
}

void BranchDiff::computeProduced()
{
    produced.clear();
    if (_branchIU != nullptr) {
        produced.insert(_branchIU);
    }
    for (auto & [name, iu] : _columnIUs) {
        produced.insert(iu);
    }
}

void BranchDiff::computeRequired()
{
    // the columns are read by the operator itself
    required.clear();
}

//-----------------------------------------------------------------------------
// Delete operator

Delete::Delete(std::unique_ptr<Operator> child, iu_p_t &tidIU, Table & table, branch_id_t branchId) :
    UnaryOperator(std::move(child)), _table(table), tidIU(std::move(tidIU)), branchId(branchId) { }

Delete::~Delete() { }

void Delete::accept(OperatorVisitor & visitor) {
    visitor.visit(*this);
}

void Delete::computeProduced() {
    produced.clear();
}

void Delete::computeRequired() {
    // "selection" represents the required attributes of the Result operator
    required.insert(tidIU);
}

//-----------------------------------------------------------------------------
// Insert operator

Insert::Insert(IUFactory &iuFactory, Table & table, std::vector<Native::Sql::SqlTuple *>tuples, branch_id_t branchId) :
NullaryOperator(iuFactory), _table(table), sqlTuples(move(tuples)), branchId(branchId) { }

Insert::~Insert() { }

void Insert::accept(OperatorVisitor & visitor) {
    visitor.visit(*this);
}

void Insert::computeProduced() {
    produced.clear();
}

void Insert::computeRequired() {

}

InsertQuery::InsertQuery(std::unique_ptr<Operator> child, Table & table, branch_id_t branchId, std::vector<iu_p_t> values,
                         std::vector<ci_p_t> columns) :
        UnaryOperator(std::move(child)), _table(table), _branchId(branchId), _values(std::move(values)), _columns(std::move(columns)) { }

InsertQuery::~InsertQuery() { }

void InsertQuery::accept(OperatorVisitor & visitor) {
    visitor.visit(*this);
}

void InsertQuery::computeProduced() {
    produced.clear();
}

void InsertQuery::computeRequired() {
    required.clear();
    required.insert(_values.begin(), _values.end());
}

//-----------------------------------------------------------------------------
// Update operator

Update::Update(std::unique_ptr<Operator> child, std::vector<std::pair<iu_p_t,std::string>> &updateIUValuePairs, Table & table, branch_id_t branchId) :
UnaryOperator(std::move(child)), _table(table), branchId(branchId), updateIUValuePairs(std::move(updateIUValuePairs)) { }

Update::~Update() { }

void Update::accept(OperatorVisitor & visitor) {
    visitor.visit(*this);
}

void Update::computeProduced() {
    produced.clear();
}

void Update::computeRequired() {
    // "selection" represents the required attributes of the Result operator
    for (auto &iu : updateIUValuePairs) {
        required.insert(iu.first);
    }
    for (auto & [iu, expression] : updateExpressions) {
        iu_set_t needed = collectRequired(*expression);
        required.insert(needed.begin(), needed.end());
    }
}

//-----------------------------------------------------------------------------
// Result operator


        Result::Type Result::_type = Type::TupleStreamHandler;

Result::Result(std::unique_ptr<Operator> child, const std::vector<iu_p_t> & selection) :
        UnaryOperator(std::move(child)),
        selection(selection)
{ }

Result::~Result()
{ }

void Result::accept(OperatorVisitor & visitor)
{
    visitor.visit(*this);
}

void Result::computeProduced()
{
    produced.clear();
}

void Result::computeRequired()
{
    // "selection" represents the required attributes of the Result operator
    for (iu_p_t iu : selection) {
        required.insert(iu);
    }
}

//-----------------------------------------------------------------------------
// Utils

iu_set_t computeExpected(Operator * parent, Operator * child)
{
    assert(child != nullptr);

    if (parent == nullptr) {
        return iu_set_t();
    }

    // parentRequired contains the union of all branches
    iu_set_t parentRequired = parent->getRequired();

    if (parent->arity() > 1) {
        iu_set_t expected;
        const iu_set_t & produced = child->getProduced();

        // filter out the other branches
        std::set_intersection(parentRequired.begin(), parentRequired.end(),
                              produced.begin(), produced.end(),
                              std::inserter(expected, expected.end()));
        return expected;
    } else {
        return parentRequired;
    }
}

struct ExpressionIUCollector : public Expressions::ExpressionVisitor {
    iu_set_t & _collected;

    ExpressionIUCollector(iu_set_t & collected) :
            _collected(collected)
    { }

    void visit(Expressions::Cast & exp) override
    {
        exp.getChild().accept(*this);
    }

    void visit(Expressions::Addition & exp) override
    {
        exp.getLeftChild().accept(*this);
        exp.getRightChild().accept(*this);
    }

    void visit(Expressions::Subtraction & exp) override
    {
        exp.getLeftChild().accept(*this);
        exp.getRightChild().accept(*this);
    }

    void visit(Expressions::Multiplication & exp) override
    {
        exp.getLeftChild().accept(*this);
        exp.getRightChild().accept(*this);
    }

    void visit(Expressions::Division & exp) override
    {
        exp.getLeftChild().accept(*this);
        exp.getRightChild().accept(*this);
    }

    void visit(Expressions::Comparison & exp) override
    {
        exp.getLeftChild().accept(*this);
        exp.getRightChild().accept(*this);
    }

    void visit(Expressions::Not & exp) override
    {
        exp.getChild().accept(*this);
    }

    void visit(Expressions::IsNull & exp) override
    {
        exp.getChild().accept(*this);
    }

    void visit(Expressions::And & exp) override
    {
        exp.getLeftChild().accept(*this);
        exp.getRightChild().accept(*this);
    }

    void visit(Expressions::Or & exp) override
    {
        exp.getLeftChild().accept(*this);
        exp.getRightChild().accept(*this);
    }

    void visit(Expressions::Identifier & exp) override
    {
        _collected.insert(exp._iu);
    }

    void visit(Expressions::Constant & exp) override { /* NOP */ }
    void visit(Expressions::NullConstant & exp) override { /* NOP */ }

    void visit(Expressions::ArrayFunction & exp) override
    {
        for (auto & argument : exp._arguments) argument->accept(*this);
    }

    void visit(Expressions::Random & exp) override { /* NOP */ }

    void visit(Expressions::Coalesce & exp) override
    {
        for (auto & argument : exp._arguments) argument->accept(*this);
    }

    void visit(Expressions::Case & exp) override
    {
        for (auto & condition : exp._conditions) condition->accept(*this);
        for (auto & value : exp._values) value->accept(*this);
    }

    void visit(Expressions::Extreme & exp) override
    {
        for (auto & argument : exp._arguments) argument->accept(*this);
    }

    void visit(Expressions::IntegerOperation & exp) override
    {
        exp.getLeftChild().accept(*this);
        exp.getRightChild().accept(*this);
    }

    void visit(Expressions::LambdaCall & exp) override
    {
        exp._lambda->accept(*this);
        for (auto & argument : exp._arguments) if (argument) argument->accept(*this);
    }

    void visit(Expressions::Let & exp) override
    {
        for (auto & value : exp._values) value->accept(*this);
        // without the attributes it computes itself
        for (iu_p_t iu : collectRequired(*exp._body)) {
            const bool own = std::any_of(exp._attributes.begin(), exp._attributes.end(), [&](const auto & a) { return a.get() == iu; });
            if (!own) _collected.insert(iu);
        }
    }
};

iu_set_t collectRequired(const Expressions::Expression & exp)
{
    auto & current = const_cast<Expressions::Expression &>(exp);
    iu_set_t collected;
    ExpressionIUCollector collector(collected);
    current.accept(collector);
    return collected;
}

struct Verifier : public OperatorVisitor {
    bool _result = true;

    Verifier(Result & root)
    {
        root.accept(*this);
    }

    void test(Operator & parent, Operator & child)
    {
        if (!_result) { return; }

        _result = is_subset(parent.getRequired(), child.getProduced());
    }

    void visit(GroupBy & op) override
    {
        if (!_result) { return; }

        test(op, op.getChild());
        op.getChild().accept(*this);
    }

    void visit(Aggregation & op) override
    {
        if (!_result) { return; }

        test(op, op.getChild());
        op.getChild().accept(*this);
    }

    void visit(Window & op) override
    {
        if (!_result) { return; }

        test(op, op.getChild());
        op.getChild().accept(*this);
    }

    void visit(Fixpoint & op) override
    {
        if (!_result) { return; }

        op.getLeftChild().accept(*this);
        op.getRightChild().accept(*this);
    }

    void visit(Join & op) override
    {
        if (!_result) { return; }

        test(op, op.getLeftChild());
        test(op, op.getRightChild());
        op.getLeftChild().accept(*this);
        op.getRightChild().accept(*this);
    }

    void visit(Map & op) override
    {
        if (!_result) { return; }

        test(op, op.getChild());
        op.getChild().accept(*this);
    }

    void visit(Insert & op) override
    {

    }

    void visit(InsertQuery & op) override
    {
        if (!_result) { return; }

        test(op, op.getChild());
        op.getChild().accept(*this);
    }

    void visit(Update & op) override
    {
        if (!_result) { return; }

        test(op, op.getChild());
        op.getChild().accept(*this);
    }

    void visit(Delete & op) override
    {
        if (!_result) { return; }

        test(op, op.getChild());
        op.getChild().accept(*this);
    }

    void visit(Result & op) override
    {
        if (!_result) { return; }

        test(op, op.getChild());
        op.getChild().accept(*this);
    }

    void visit(Select & op) override
    {
        if (!_result) { return; }

        test(op, op.getChild());
        op.getChild().accept(*this);
    }

    void visit(TableScan & op) override
    {
        // NOP
    }

    void visit(BranchAggregation & op) override
    {
        // NOP
    }

    void visit(BranchDiff & op) override
    {
        // NOP
    }
};

bool verifyDependencies(Result & root)
{
    Verifier verifier(root);
    return verifier._result;
}

} // end namespace Logical
} // end namespace Algebra
