// Shared types and small helpers used across the whole program. Nothing here depends on Windows,
// so the core can be built for other systems later.
#pragma once
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>

using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using u64 = uint64_t;
using s8 = int8_t;
using s16 = int16_t;
using s32 = int32_t;
using s64 = int64_t;
using f32 = float;

namespace fs = std::filesystem;

// Printf-style logging to userdata/projectdarkmoon.log, and to the Log window when the shell has one.
void logf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
// The shell shows log lines as they come.
extern void (*g_logSink)(const char* line);

// Folder that holds the program, and the folder for the imported game, settings and saves
// (<program>/userdata), created on demand.
fs::path exeDir();
fs::path userDir();
// Where the game files go when the cartridge image is imported.
inline fs::path gameDir() { return userDir() / "game"; }

std::wstring widen(const std::string& s);
std::string narrow(const std::wstring& s);
std::string hex(const u8* data, size_t size);

inline u16 rd16(const u8* p) { return u16(p[0] | p[1] << 8); }
inline u32 rd32(const u8* p) { return u32(p[0]) | u32(p[1]) << 8 | u32(p[2]) << 16 | u32(p[3]) << 24; }
inline u64 rd64(const u8* p) { return u64(rd32(p)) | u64(rd32(p + 4)) << 32; }
