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

bool fromParallelSource(Operator * input)
{
    Operator * op = input;
    for (;;) {
        if (dynamic_cast<Select *>(op) != nullptr || dynamic_cast<Map *>(op) != nullptr) {
            op = op->getChildren().front();
        } else if (auto * join = dynamic_cast<HashJoin *>(op)) {
            op = join->probeSide();
        } else {
            break;
        }
    }
    auto * scan = dynamic_cast<TableScan *>(op);
    auto * window = dynamic_cast<Window *>(op);
    return (scan != nullptr && scan->runsParallel()) || (window != nullptr && window->emitsParallel());
}

} // end namespace Physical
} // end namespace Algebra
