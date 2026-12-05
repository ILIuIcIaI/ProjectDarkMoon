// Builds the game module (core/arm/module.h) on the player's PC, once for every version of the game: the recompiler
// turns the imported game's code into C++, the compiler that comes with the program (toolchain/, a part of llvm-mingw)
// compiles it with the kit (core/arm/kit.h) into userdata/recomp/game-<id>-<kit>.dll. This takes a minute or more; a
// UI runs build() on a thread of its own and polls the progress.
#pragma once

#include <atomic>
#include <string>

#include "common.h"

namespace build {

enum class Stage { Starting, Waiting, Finding, Writing, Compiling, Linking, Done };

// What build() is doing. Any thread may read it at any time.
struct Progress {
    std::atomic<Stage> stage{Stage::Starting};
    std::atomic<u32> done{0}, total{0};  // while compiling: files compiled, files in all
    std::string text() const;            // the stage in words, for a progress window
};

// The game module for the game in this folder (code.bin, exheader.bin) exists, loads and fits this program.
bool upToDate(const fs::path& game);
// Builds it unless it is up to date. Setting cancel stops the build soon (error "Cancelled."); the files compiled by
// then are kept and a later build goes on from there. On failure error says why, and the build folder
// (userdata/recomp/build-<id>) is kept with the compiler's output.
bool build(const fs::path& game, Progress& progress, const std::atomic<bool>& cancel, std::string& error);

}  // namespace build
