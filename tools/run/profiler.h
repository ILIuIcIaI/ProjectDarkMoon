// A sampling profiler for gmrun: every millisecond it notes where each thread of the program is.
#pragma once

#include "common.h"

namespace profiler {

void start();
// Writes "samples offset module" lines, most first: the offset is relative to the image base of the module the address
// is in (the program, the game module, a system DLL; for llvm-nm), "?" for an address in no module.
void stop(const fs::path& file);

}  // namespace profiler
