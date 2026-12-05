// The game's address space. The whole 32-bit range is reserved once, so a game address becomes a
// host pointer by one addition: the recompiled code reads and writes memory without any lookup,
// which keeps it fast on weak processors.
#pragma once
#include "common.h"

namespace memory {

constexpr u32 kPageSize = 0x1000;

bool init();     // Reserves the 4 GiB range. Safe to call again.
void shutdown();
extern u8* g_base;  // Host address of game address 0 (null before init).
inline u8* base() { return g_base; }
// Makes [addr, addr + size) usable, zero-filled. addr and size are rounded out to pages.
bool map(u32 addr, u32 size);
void unmapAll();
bool isMapped(u32 addr);

inline u8* ptr(u32 addr) { return base() + addr; }
template <typename T> inline T read(u32 addr) {
    T v;
    memcpy(&v, ptr(addr), sizeof v);
    return v;
}
template <typename T> inline void write(u32 addr, T v) { memcpy(ptr(addr), &v, sizeof v); }

}  // namespace memory
