// The kit: what a game module is compiled from besides the generated code (the headers that code includes and
// module.cpp, see module.h) and the flags it is compiled with. CMake puts the files into the program
// (tools/embed_kit.cmake), so the program can build the module on the player's PC. The kit's hash is part of the
// module's file name: a program with another kit, or another code generator (whose sources are hashed into the kit's),
// builds the module again.
#pragma once

#include <string>
#include <vector>

#include "common.h"

namespace arm {

struct KitFile {
    const char* name;  // its path in the kit folder, as the generated code includes it ("core/arm/rt.h")
    const u8* data;
    size_t size;
};

struct Kit {
    std::vector<KitFile> files;
    const char* flags;  // for compiling every file of a module
    u32 hash;           // FNV-1a over kModuleAbi, the flags, the code generator's hash and every file's name and contents
};
const Kit& kit();
// Writes the kit's files into dir, in subfolders as their names say.
bool writeKit(const fs::path& dir, std::string& error);
// The file name of the module of the game with this id (codeFileHash(code.bin) ^ patches::tableId()), built with
// this kit.
std::string moduleFileName(u64 id);
// Where the modules of the game in the folder `game` go, with the recompiler's other files: recomp beside that folder.
fs::path recompFolder(const fs::path& game);

}  // namespace arm
