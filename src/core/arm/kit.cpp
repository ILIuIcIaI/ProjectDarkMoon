#include "core/arm/kit.h"

#include <cstdio>

#include "core/arm/module.h"

namespace arm {

// Made by tools/embed_kit.cmake.
namespace kitdata {
extern const KitFile kFiles[];
extern const size_t kCount;
extern const char kFlags[];
extern const char kGenerator[];
}  // namespace kitdata

const Kit& kit() {
    static const Kit k = [] {
        Kit k;
        k.files.assign(kitdata::kFiles, kitdata::kFiles + kitdata::kCount);
        k.flags = kitdata::kFlags;
        // FNV-1a (32 bits) over kModuleAbi (four bytes, lowest first), the flags and a zero byte, the generator's hash
        // and a zero byte, then for every file its name and a zero byte, its size (four bytes) and its contents.
        u32 h = 2166136261u;
        auto add = [&h](const void* p, size_t n) {
            for (size_t i = 0; i < n; i++) h = (h ^ static_cast<const u8*>(p)[i]) * 16777619u;
        };
        auto add32 = [&add](u32 v) {
            const u8 b[4] = {u8(v), u8(v >> 8), u8(v >> 16), u8(v >> 24)};
            add(b, 4);
        };
        add32(kModuleAbi);
        add(k.flags, strlen(k.flags) + 1);
        add(kitdata::kGenerator, strlen(kitdata::kGenerator) + 1);
        for (const KitFile& f : k.files) {
            add(f.name, strlen(f.name) + 1);
            add32(u32(f.size));
            add(f.data, f.size);
        }
        k.hash = h;
        return k;
    }();
    return k;
}

bool writeKit(const fs::path& dir, std::string& error) {
    for (const KitFile& f : kit().files) {
        const fs::path p = dir / f.name;
        std::error_code ec;
        fs::create_directories(p.parent_path(), ec);
#ifdef _WIN32
        FILE* out = _wfopen(p.c_str(), L"wb");
#else
        FILE* out = fopen(p.c_str(), "wb");
#endif
        bool ok = out && fwrite(f.data, 1, f.size, out) == f.size;
        if (out && fclose(out) != 0) ok = false;
        if (!ok) {
            error = "Could not write " + narrow(p.wstring());
            return false;
        }
    }
    return true;
}

std::string moduleFileName(u64 id) {
    char b[64];
    snprintf(b, sizeof b, "game-%016llX-%08X.dll", (unsigned long long)id, kit().hash);
    return b;
}

fs::path recompFolder(const fs::path& game) {
    fs::path g = fs::absolute(game).lexically_normal();
    if (!g.has_filename()) g = g.parent_path();  // (written with a separator at the end)
    return g.parent_path() / "recomp";
}

}  // namespace arm
