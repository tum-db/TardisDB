#include "algebra/physical/Pipeline.hpp"

#include "algebra/physical/Aggregation.hpp"
#include "algebra/physical/HashJoin.hpp"
#include "algebra/physical/Map.hpp"
#include "algebra/physical/Print.hpp"
#include "algebra/physical/Select.hpp"
#include "algebra/physical/TableScan.hpp"
#include "algebra/physical/TupleStream.hpp"
#include "algebra/physical/Window.hpp"

namespace Algebra {
namespace Physical {

bool reachesParallelSink(const Operator & source)
{
    // selections pass tuples on, probes look up a table built before; the result operators serialise the callbacks of the workers
    bool computed = false;
    const Operator * from = &source;
    for (Operator * op = source.getParent(); op != nullptr; from = op, op = op->getParent()) {
        if (dynamic_cast<Select *>(op) != nullptr) continue;
        if (dynamic_cast<Map *>(op) != nullptr) { computed = true; continue; }
        if (auto * join = dynamic_cast<HashJoin *>(op)) {
            if (join->probeSide() == from) continue;
            return true; // each worker appends to a list of its own
        }
        if (dynamic_cast<Aggregation *>(op) != nullptr || dynamic_cast<Window *>(op) != nullptr) return true;
        return !computed && (dynamic_cast<TupleStream *>(op) != nullptr || dynamic_cast<Print *>(op) != nullptr);
    }
    return false;
}

bool probesCrossProduct(const Operator & source)
{
    const Operator * from = &source;
    for (Operator * op = source.getParent(); op != nullptr; from = op, op = op->getParent()) {
        auto * join = dynamic_cast<HashJoin *>(op);
        if (join != nullptr && join->probeSide() == from && join->isCrossProduct()) return true;
        if (join == nullptr && dynamic_cast<Select *>(op) == nullptr && dynamic_cast<Map *>(op) == nullptr) return false;
        if (join != nullptr && join->probeSide() != from) return false;
    }
    return false;
}

/// \returns The operator whose tuples \p input passes on, below selections, maps and probes
static Operator * sourceOf(Operator * input)
{
    Operator * op = input;
    for (;;) {
        if (dynamic_cast<Select *>(op) != nullptr || dynamic_cast<Map *>(op) != nullptr) {
            op = op->getChildren().front();
        } else if (auto * join = dynamic_cast<HashJoin *>(op)) {
            op = join->probeSide();
        } else {
            return op;
        }
    }
}

size_t sourceTuples(Operator * input)
{
    auto * scan = dynamic_cast<TableScan *>(sourceOf(input));
    return scan != nullptr ? scan->tableSize() : 0;
}

bool fromParallelScan(Operator * input)
{
    auto * scan = dynamic_cast<TableScan *>(sourceOf(input));
    return scan != nullptr && scan->runsParallel();
}

bool fromParallelSource(Operator * input)
{
    auto * window = dynamic_cast<Window *>(sourceOf(input));
    return fromParallelScan(input) || (window != nullptr && window->emitsParallel());
}

} // end namespace Physical
} // end namespace Algebra
