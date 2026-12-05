// Stage 2 of the recompiler: turns every function the analysis found into a C++ function, to be compiled into a game
// module (core/arm/module.h). The output is made from the game's code, so it is written only to the player's own
// folder (userdata/recomp) and is never part of the repository or a release.
#pragma once

#include <string>

#include "analyze.h"

namespace recomp {

struct CodegenStats {
    u32 functions = 0, instructions = 0, generic = 0, files = 0, jumpTables = 0;
};

bool generate(const Image& image, const Analysis& analysis, const fs::path& dir, CodegenStats& stats, std::string& error);

}  // namespace recomp
