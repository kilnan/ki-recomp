// A few threads for the HD renderer's pixel loops: parallel_for() splits [0, n)
// into chunks that run on the calling thread and the pool's workers, and returns
// when all are done. Each chunk must touch only its own outputs, so the result
// does not depend on how the work was split (the pictures stay bit for bit the same).
//
// KI_HD_THREADS=n sets the number of threads (1: everything on the calling thread).
#pragma once

#include <functional>

namespace ki {

// The number of threads parallel_for() uses (the calling one included).
int pool_threads();

// Calls fn(begin, end) over [0, n) in chunks of at least `grain` (one chunk, on
// this thread, if n < 2 * grain or there is only one thread). Not reentrant.
void parallel_for(int n, int grain, const std::function<void(int, int)>& fn);

}  // namespace ki
