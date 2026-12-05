#include "core/arm/engine.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <vector>

#include "common.h"

#include "core/arm/interpreter.h"
#include "core/arm/module.h"
#include "core/memory.h"
#include "core/patches.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace arm {

static Clock g_ownClock;
Clock* g_clockPtr = &g_ownClock;
static void noPreempt(Cpu&) {}
void (*g_preempt)(Cpu&) = noPreempt;
EngineStats g_stats;

namespace {
const FnEntry* g_table = nullptr;
size_t g_count = 0;
}  // namespace

static u64 g_madeFrom = 0;
static size_t g_fullCount = 0;

void setFunctions(const FnEntry* table, size_t count, u64 codeHash) {
    g_table = table;
    g_count = g_fullCount = count;
    g_madeFrom = codeHash;
}

bool matchFunctions(u64 codeHash) {
    g_count = g_fullCount;
    if (!g_fullCount) return false;
    if (g_madeFrom && g_madeFrom != codeHash) {
        g_count = 0;  // made from another version of the game: everything runs in the interpreter
        return false;
    }
    return true;
}

u64 codeFileHash(const u8* data, size_t size) {
    u64 h = 1469598103934665603ull;
    for (size_t i = 0; i < size; i++) h = (h ^ data[i]) * 1099511628211ull;
    return h;
}

size_t functionCount() { return g_count; }
size_t linkedFunctionCount() { return g_fullCount; }

size_t g_useFirst = 0, g_useEnd = ~size_t(0);
bool g_limited = false;

// Debugging (GM_INTERPRET=key,key...: these functions run in the interpreter; GM_WATCH=pc,pc...: the interpreter logs
// the registers when it reaches these addresses).
static std::vector<u32> parseList(const char* name) {
    std::vector<u32> v;
    if (const char* e = getenv(name))
        for (const char* p = e; *p;) {
            char* end = nullptr;
            v.push_back(u32(strtoul(p, &end, 16)));
            if (!end || end == p) break;
            p = *end ? end + 1 : end;
        }
    return v;
}
static const std::vector<u32> g_interpret = parseList("GM_INTERPRET"), g_watch = parseList("GM_WATCH");
static const bool g_debugLimited = (g_limited = g_limited || !g_interpret.empty());

Fn lookup(u32 key) {
    if (!g_count) return nullptr;
    if (!g_interpret.empty())
        for (u32 k : g_interpret)
            if ((k & ~1u) == (key & ~1u)) return nullptr;
    const FnEntry* e = std::lower_bound(g_table, g_table + g_count, key, [](const FnEntry& a, u32 k) { return a.key < k; });
    if (e == g_table + g_count || e->key != key) return nullptr;
    const size_t index = size_t(e - g_table);
    return index >= g_useFirst && index < g_useEnd ? e->fn : nullptr;
}

void limitFunctions(size_t first, size_t end) {
    g_useFirst = first;
    g_useEnd = end;
    g_limited = true;
}

// Where interpreted code is entered (GM_INTERP_STATS: counted, see interpreterReport()).
static const bool g_interpStats = getenv("GM_INTERP_STATS") != nullptr;
static std::map<u32, u64> g_interpEntries;
// Function entries the interpreter ran (for the recompiler: userdata/recomp/entries-<code hash>.txt, see saveDiscovered).
static std::map<u32, u64> g_discovered;
void saveDiscovered(const fs::path& path) {
    auto open = [&path](bool write) {
#ifdef _WIN32
        return _wfopen(path.c_str(), write ? L"w" : L"r");  // (any folder name: not through the ANSI code page)
#else
        return fopen(path.c_str(), write ? "w" : "r");
#endif
    };
    std::map<u32, u64> all;
    if (FILE* f = open(false)) {
        unsigned a = 0;
        unsigned long long n = 0;
        while (fscanf(f, "%x %llu", &a, &n) == 2) all[a] += n;
        fclose(f);
    }
    for (auto& [k, n] : g_discovered) all[k] += n;
    if (FILE* f = open(true)) {
        for (auto& [k, n] : all) fprintf(f, "%08X %llu\n", k, (unsigned long long)n);
        fclose(f);
    }
}

std::string interpreterReport() {
    std::vector<std::pair<u64, u32>> v;
    for (auto& [k, n] : g_interpEntries) v.push_back({n, k});
    std::sort(v.rbegin(), v.rend());
    std::string r = "interpreted code entered at:\n";
    char b[64];
    for (size_t i = 0; i < v.size() && i < 40; i++) snprintf(b, sizeof b, "  %08X %llu instructions\n", v[i].second, (unsigned long long)v[i].first), r += b;
    return r;
}

void call(Cpu& c, u32 key) {
    c.r[15] = key & ~1u;
    c.thumb = key & 1;
    if (Fn f = lookup(key)) {
        g_stats.compiledCalls++;
        f(c);
        return;
    }
    if (g_interpStats) {
        g_discovered[key]++;
        const u64 before = g_stats.interpretedInstructions;
        interpretUntil(c, c.r[14]);
        g_interpEntries[key] += g_stats.interpretedInstructions - before;
        return;
    }
    interpretUntil(c, c.r[14]);
}

void interpretUntil(Cpu& c, u32 retKey) {
    for (;;) {
        if (pcKey(c) == retKey) return;
        if (!g_watch.empty())
            for (u32 w : g_watch)
                if (w == (pcKey(c) & ~1u))
                    logf("watch %08X: r0=%08X r1=%08X r2=%08X r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X lr=%08X", w, c.r[0], c.r[1], c.r[2], c.r[3], c.r[4], c.r[5], c.r[6],
                         c.r[7], c.r[14]);
        const bool called = step(c);
        g_stats.interpretedInstructions++;
        // A call that reached compiled code: run it natively; it comes back here when it returns.
        if (called && g_count) {
            if (Fn f = lookup(pcKey(c))) {
                g_stats.compiledCalls++;
                tick(c, 1);
                f(c);
                continue;
            }
            if (g_interpStats) g_discovered[pcKey(c)]++;
        }
        tick(c, 1);
    }
}

// ---- Game modules ----

namespace {
#ifdef _WIN32
HMODULE g_module = nullptr;
#endif
fs::path g_modulePath;
ModuleBindFn g_bind = nullptr;  // set while a module is loaded
}  // namespace

bool loadModule(const fs::path& path, u32 kitHash, std::string& error) {
    const fs::path full = fs::absolute(path).lexically_normal();
    if (g_bind && full == g_modulePath) return true;
    unloadModule();
    const std::string name = narrow(full.filename().wstring());
#ifdef _WIN32
    // (It needs nothing but Windows: only its own folder and system32 are searched.)
    const HMODULE m = LoadLibraryExW(full.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!m) {
        error = name + " could not be loaded (Windows error " + std::to_string(GetLastError()) + ")";
        return false;
    }
    const auto info = reinterpret_cast<ModuleInfoFn>(reinterpret_cast<void*>(GetProcAddress(m, "gm_module_info")));
    const auto bind = reinterpret_cast<ModuleBindFn>(reinterpret_cast<void*>(GetProcAddress(m, "gm_module_bind")));
    const ModuleInfo* i = info && bind ? info() : nullptr;
    const char* why = !i                    ? "is not a game module"
                      : i->abi != kModuleAbi ? "was built for another version of the program"
                      : i->kitHash != kitHash ? "was compiled with another kit"
                                              : nullptr;
    if (why) {
        FreeLibrary(m);
        error = name + " " + why;
        return false;
    }
    g_module = m;
    g_modulePath = full;
    g_bind = bind;
    setFunctions(i->table, i->count, i->madeFrom);
    // From now on the time is counted in the module's clock (the generated code's).
    *i->clock = *g_clockPtr;
    g_clockPtr = i->clock;
    return true;
#else
    error = name + ": game modules are only built on Windows";
    return false;
#endif
}

void unloadModule() {
    if (!g_bind) return;
    setFunctions(nullptr, 0);
    g_ownClock = *g_clockPtr;
    g_clockPtr = &g_ownClock;
    g_bind = nullptr;
    g_modulePath.clear();
#ifdef _WIN32
    FreeLibrary(g_module);
    g_module = nullptr;
#endif
}

void bindModule() {
    if (!g_bind) return;
    const ModuleHost host{memory::g_base, &g_env, g_preempt, g_limited, call, lookup, execute, patches::g_on};
    g_bind(&host);
}

}  // namespace arm
