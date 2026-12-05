// Runs game code: a function the recompiler turned into C++ is called directly, anything else goes through the
// interpreter, which in turn calls compiled functions as soon as it reaches one. A compiled function returns
// when the game code returns; r15 and the Thumb bit then hold where it returned to.
// The compiled functions come from a game module (see module.h), whose code includes this header with
// GM_GAME_MODULE defined.
#pragma once
#include <string>

#include "core/arm/cpu.h"

namespace arm {

// A function's key is its address with bit 0 set for Thumb code.
using Fn = void (*)(Cpu&);
struct FnEntry {
    u32 key;
    Fn fn;
};

inline u32 pcKey(const Cpu& c) { return c.r[15] | (c.thumb ? 1u : 0u); }

// The compiled functions (sorted by key), made from the code file and patch table whose hash is codeHash
// (codeFileHash(code.bin) ^ patches::tableId()). loadModule sets the module's.
void setFunctions(const FnEntry* table, size_t count, u64 codeHash = 0);
// The game being loaded and the patch table have this hash (made the same way): the compiled functions are used only
// when they were made from them.
bool matchFunctions(u64 codeHash);
// FNV-1a over the code file.
u64 codeFileHash(const u8* data, size_t size);
size_t functionCount();
size_t linkedFunctionCount();  // compiled functions in the loaded module, used or not
// For finding a wrongly compiled function: only table entries first..end-1 are used, the rest is interpreted.
void limitFunctions(size_t first, size_t end);
extern bool g_limited;

#ifdef GM_GAME_MODULE
// A module reaches the program's engine through pointers it gets when it is bound (module.cpp).
extern Fn (*g_lookup)(u32 key);
extern void (*g_call)(Cpu& c, u32 key);
inline Fn lookup(u32 key) { return g_lookup(key); }
inline void call(Cpu& c, u32 key) { g_call(c, key); }
#else
Fn lookup(u32 key);
// Runs the function at key until it returns to the address in lr (as a call would).
void call(Cpu& c, u32 key);

// Loads the game module at path (unloading the one loaded before): checks that it was built for this program
// (module ABI and kit hash) and takes its function table and clock. Only while no game runs.
bool loadModule(const fs::path& path, u32 kitHash, std::string& error);
void unloadModule();
// Gives the loaded module what it reads from the program (memory, system calls, ...). At every boot, once these are set.
void bindModule();
#endif
std::string interpreterReport();
void saveDiscovered(const fs::path& path);
// Interprets from the current r15 until the code reaches retKey (pc | thumb), calling compiled functions it
// meets on the way. retKey ~0u runs for ever.
void interpretUntil(Cpu& c, u32 retKey);

// Emulated time in CPU ticks. The scheduler sets checkAt; code that reaches it calls preempt.
struct Clock {
    u64 ticks = 0, checkAt = ~0ull;
};
#ifdef GM_GAME_MODULE
extern Clock g_clock;  // the module's own, which the generated code counts in
inline Clock& clock() { return g_clock; }
#else
// The program's own clock, or the loaded module's.
extern Clock* g_clockPtr;
inline Clock& clock() { return *g_clockPtr; }
#endif
extern void (*g_preempt)(Cpu&);
inline void tick(Cpu& c, u32 n) {
    Clock& k = clock();
    if ((k.ticks += n) >= k.checkAt) g_preempt(c);
}

// Counters for the runner's report.
struct EngineStats {
    u64 compiledCalls = 0, interpretedInstructions = 0, fallbacks = 0;
};
extern EngineStats g_stats;

}  // namespace arm
