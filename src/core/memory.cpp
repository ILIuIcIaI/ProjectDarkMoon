#include "core/memory.h"

#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif

namespace memory {

u8* g_base = nullptr;

namespace {
constexpr u64 kSpace = 1ull << 32;
std::vector<bool> g_mapped;  // One flag per page.
}  // namespace

bool init() {
    if (g_base) return true;
#ifdef _WIN32
    g_base = (u8*)VirtualAlloc(nullptr, kSpace, MEM_RESERVE, PAGE_NOACCESS);
#else
    void* p = mmap(nullptr, kSpace, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    g_base = p == MAP_FAILED ? nullptr : (u8*)p;
#endif
    if (!g_base) {
        logf("memory: could not reserve the 4 GiB game address space");
        return false;
    }
    g_mapped.assign(kSpace / kPageSize, false);
    return true;
}

void shutdown() {
    if (!g_base) return;
#ifdef _WIN32
    VirtualFree(g_base, 0, MEM_RELEASE);
#else
    munmap(g_base, kSpace);
#endif
    g_base = nullptr;
    g_mapped.clear();
}

bool map(u32 addr, u32 size) {
    if (!g_base || !size) return false;
    const u64 first = addr / kPageSize, last = (u64(addr) + size + kPageSize - 1) / kPageSize;
    if (last > kSpace / kPageSize) return false;
    u8* at = g_base + first * kPageSize;
    const size_t bytes = (last - first) * kPageSize;
#ifdef _WIN32
    if (!VirtualAlloc(at, bytes, MEM_COMMIT, PAGE_READWRITE)) return false;
#else
    if (mprotect(at, bytes, PROT_READ | PROT_WRITE)) return false;
#endif
    for (u64 p = first; p < last; p++) g_mapped[p] = true;
    return true;
}

void unmapAll() {
    if (!g_base) return;
#ifdef _WIN32
    VirtualFree(g_base, kSpace, MEM_DECOMMIT);
#else
    mprotect(g_base, kSpace, PROT_NONE);
    madvise(g_base, kSpace, MADV_DONTNEED);
#endif
    g_mapped.assign(kSpace / kPageSize, false);
}

bool isMapped(u32 addr) { return g_base && g_mapped[addr / kPageSize]; }

}  // namespace memory
