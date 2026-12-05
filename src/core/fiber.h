// Each game thread runs on its own fiber (a stack the program switches to by hand). A thread that waits simply
// switches back to the scheduler, so the interpreter and the recompiled code can stop in the middle of a call
// and carry on later exactly there.
#pragma once

#include <cstddef>

namespace fiber {

using Handle = void*;

Handle current();  // Makes the calling host thread a fiber the first time.
Handle create(size_t stackSize, void (*entry)(void*), void* arg);
void switchTo(Handle f);
void destroy(Handle f);

}  // namespace fiber
