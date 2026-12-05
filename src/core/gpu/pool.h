// A small pool of worker threads for the software GPU. run() hands out task indices 0..count-1 and returns when
// all are done; the calling thread works along. Workers spin briefly before they sleep, because the GPU calls
// run() hundreds of times per frame.
#pragma once

#include <functional>

#include "common.h"

namespace pica {

int workerCount();  // threads that run tasks, the caller included
void parallelFor(int count, const std::function<void(int)>& task);

}  // namespace pica
