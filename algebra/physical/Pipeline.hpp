// Which pipelines run morsel-driven: from a table scan or the rows of a window through selections, maps and the probes of hash joins to a sink that takes the tuples of several workers

#pragma once

#include "algebra/physical/Operator.hpp"

namespace Algebra {
namespace Physical {

/// \returns Whether the tuples of \p source reach a sink that takes them from several workers (a result, an aggregation, a window, the build of a hash join)
bool reachesParallelSink(const Operator & source);

/// \returns Whether the tuples that \p input passes on come from the workers of a parallel scan or window
bool fromParallelSource(Operator * input);

} // end namespace Physical
} // end namespace Algebra
