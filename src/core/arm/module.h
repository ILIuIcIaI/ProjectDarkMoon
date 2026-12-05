// A game module: the game's functions, compiled from the recompiler's C++ into a DLL on the player's PC (with
// GM_GAME_MODULE defined, from the kit the program carries, see kit.h), so the program itself holds no game code and
// serves every version of the game. The module has its own copies of what the generated code reads (memory base,
// clock, system call handler, ...), which the program fills in at every boot, and reaches the program's engine
// through pointers. Program and module both include this header; module.cpp is the module's side.
#pragma once

#include <atomic>

#include "core/arm/engine.h"
#include "core/arm/interpreter.h"

namespace arm {

// Changes whenever ModuleInfo or ModuleHost change. The program reads abi before anything else in ModuleInfo.
constexpr u32 kModuleAbi = 1;

// What the module's gm_module_info() returns.
struct ModuleInfo {
    u32 abi;
    u64 madeFrom;          // codeFileHash(code.bin) ^ patches::tableId() of the game it was made from
    u32 kitHash;           // of the kit it was compiled with
    const FnEntry* table;  // the compiled functions, sorted by key
    size_t count;
    Clock* clock;          // the module's own, which the generated code counts in
};

// What the program gives the module's gm_module_bind() at every boot; it stays the same while the game runs.
struct ModuleHost {
    u8* base;  // memory::g_base
    const Env* env;
    void (*preempt)(Cpu&);
    bool limited;
    void (*call)(Cpu&, u32);
    Fn (*lookup)(u32);
    void (*execute)(Cpu&, const Instr&, u32);
    std::atomic<bool>* patchesOn;  // patches::g_on
};

// The module's two exports (extern "C").
using ModuleInfoFn = const ModuleInfo* (*)();
using ModuleBindFn = void (*)(const ModuleHost*);

}  // namespace arm

#ifdef GM_GAME_MODULE
// The function table, in the generated functions.cpp.
extern const arm::FnEntry gm_table[];
extern const size_t gm_tableCount;
extern const u64 gm_madeFrom;
#endif
