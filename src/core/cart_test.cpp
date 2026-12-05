// A self-test of the import: builds a small cartridge image the way the 3DS lays one out and checks that importing it
// gives back exactly what went in, that a decrypted image whose header still says encrypted is imported too, and that
// an encrypted image is not. This proves the importer and the image agree on offsets and hashes.
#include <algorithm>

#include "core/cart.h"

namespace cart {

namespace {

void put32(std::vector<u8>& v, size_t at, u32 x) {
    for (int i = 0; i < 4; i++) v[at + i] = u8(x >> (8 * i));
}
void put64(std::vector<u8>& v, size_t at, u64 x) {
    for (int i = 0; i < 8; i++) v[at + i] = u8(x >> (8 * i));
}
void putHash(std::vector<u8>& v, size_t at, const u8* data, size_t size) {
    const auto h = crypto::sha256(data, size);
    memcpy(v.data() + at, h.data(), 32);
}
size_t alignUp(size_t v, size_t a) { return (v + a - 1) / a * a; }

// The inverse of decompressCode, greedy, for the test only.
std::vector<u8> compressCode(const std::vector<u8>& d) {
    const size_t n = d.size();
    std::vector<u8> stream;  // In the order the decoder reads it, from the end backwards.
    size_t q = n;
    while (q > 0) {
        const size_t control = stream.size();
        stream.push_back(0);
        for (int i = 0; i < 8 && q > 0; i++) {
            size_t bestLength = 0, bestDistance = 0;
            for (size_t dist = 3; dist <= std::min<size_t>(0x1002, n - q); dist++) {
                size_t length = 0;
                while (length < 18 && length < q && d[q - 1 - length] == d[q - 1 - length + dist]) length++;
                if (length > bestLength) bestLength = length, bestDistance = dist;
            }
            if (bestLength >= 3) {
                const u32 seg = u32(bestLength - 3) << 12 | u32(bestDistance - 3);
                stream.push_back(u8(seg >> 8));
                stream.push_back(u8(seg));
                stream[control] |= u8(0x80 >> i);
                q -= bestLength;
            } else {
                stream.push_back(d[q - 1]);
                q--;
            }
        }
    }
    std::vector<u8> out(stream.rbegin(), stream.rend());
    const u32 compressed = u32(out.size() + 8);
    out.resize(out.size() + 8);
    put32(out, compressed - 8, 8u << 24 | compressed);
    put32(out, compressed - 4, u32(n - compressed));
    return out;
}

}  // namespace

std::string selfTest() {
    // The game code: repetitive enough to compress.
    std::vector<u8> code(6000);
    u32 seed = 12345;
    for (size_t i = 0; i < code.size(); i++) {
        seed = seed * 1103515245 + 12345;
        code[i] = i < 300 || i % 97 == 0 ? u8(seed >> 16) : code[i - 300];
    }
    const std::vector<u8> packed = compressCode(code);
    std::vector<u8> back;
    if (!decompressCode(packed, back) || back != code) return "code decompression";

    // Extended header with its access descriptor.
    std::vector<u8> exheader(0x800, 0);
    memcpy(exheader.data(), "TestApp", 7);
    exheader[0xD] = 1;
    put32(exheader, 0x10, 0x00100000);
    put32(exheader, 0x18, 0x1000);

    // ExeFS with the code and an icon.
    std::vector<u8> icon(0x36C0, 0x5A);
    std::vector<u8> exefs(0x200, 0);
    auto addExefs = [&](int index, const char* name, const std::vector<u8>& data) {
        const size_t at = exefs.size() - 0x200;
        memcpy(exefs.data() + 16 * index, name, strlen(name));
        put32(exefs, 16 * index + 8, u32(at));
        put32(exefs, 16 * index + 12, u32(data.size()));
        putHash(exefs, 0xC0 + (9 - index) * 32, data.data(), data.size());
        exefs.insert(exefs.end(), data.begin(), data.end());
        exefs.resize(alignUp(exefs.size(), 0x200));
    };
    addExefs(0, ".code", packed);
    addExefs(1, "icon", icon);

    // RomFS level 3: a header, the file metadata of two files, and their data.
    std::vector<u8> l3(0x28, 0);
    const char* names[2] = {"a.bin", "bb.bin"};
    std::vector<u8> meta;
    const std::vector<u8> fileData[2] = {std::vector<u8>(5000, 1), std::vector<u8>(7000, 2)};
    u64 dataAt = 0;
    for (int i = 0; i < 2; i++) {
        const size_t at = meta.size(), nameLen = strlen(names[i]) * 2;
        meta.resize(at + 0x20 + alignUp(nameLen, 4), 0);
        put64(meta, at + 8, dataAt);
        put64(meta, at + 0x10, fileData[i].size());
        put32(meta, at + 0x1C, u32(nameLen));
        for (size_t c = 0; c < strlen(names[i]); c++) meta[at + 0x20 + 2 * c] = (u8)names[i][c];
        dataAt += alignUp(fileData[i].size(), 16);
    }
    put32(l3, 0, 0x28);
    put32(l3, 0x1C, 0x28);
    put32(l3, 0x20, u32(meta.size()));
    const u32 fileDataOffset = u32(alignUp(0x28 + meta.size(), 16));
    put32(l3, 0x24, fileDataOffset);
    l3.insert(l3.end(), meta.begin(), meta.end());
    l3.resize(fileDataOffset);
    for (const auto& f : fileData) {
        l3.insert(l3.end(), f.begin(), f.end());
        l3.resize(alignUp(l3.size(), 16));
    }
    // The hash tree over it, with 4 KiB blocks.
    const size_t block = 0x1000;
    auto hashes = [&](const std::vector<u8>& level) {
        std::vector<u8> padded = level;
        padded.resize(alignUp(level.size(), block), 0);
        std::vector<u8> out;
        for (size_t at = 0; at < padded.size(); at += block) {
            const auto h = crypto::sha256(padded.data() + at, block);
            out.insert(out.end(), h.begin(), h.end());
        }
        return out;
    };
    const std::vector<u8> l2 = hashes(l3), l1 = hashes(l2), master = hashes(l1);
    std::vector<u8> romfs(0x60 + master.size(), 0);
    memcpy(romfs.data(), "IVFC", 4);
    put32(romfs, 4, 0x10000);
    put32(romfs, 8, u32(master.size()));
    const std::vector<u8>* levels[3] = {&l1, &l2, &l3};
    for (int i = 0; i < 3; i++) {
        put64(romfs, 0x0C + 0x18 * i + 8, levels[i]->size());
        put32(romfs, 0x0C + 0x18 * i + 16, 12);
    }
    put32(romfs, 0x54, 0x5C);
    memcpy(romfs.data() + 0x60, master.data(), master.size());
    const size_t superSize = alignUp(romfs.size(), 0x200);
    for (const std::vector<u8>* level : {levels[2], levels[0], levels[1]}) {
        romfs.resize(alignUp(romfs.size(), block), 0);
        romfs.insert(romfs.end(), level->begin(), level->end());
    }
    romfs.resize(alignUp(romfs.size(), block), 0);

    // The partition, decrypted: the last flag byte says so (0x04).
    const size_t exefsAt = 0xA00, romfsAt = alignUp(exefsAt + exefs.size(), 0x1000);
    std::vector<u8> ncch(romfsAt + romfs.size(), 0);
    for (int i = 0; i < 0x100; i++) ncch[i] = u8(i * 7 + 3);  // A made-up signature.
    memcpy(ncch.data() + 0x100, "NCCH", 4);
    put32(ncch, 0x104, u32(ncch.size() / 0x200));
    put64(ncch, 0x108, kTitleId);
    memcpy(ncch.data() + 0x110, "01", 2);
    ncch[0x112] = 2;
    put64(ncch, 0x118, kTitleId);
    memcpy(ncch.data() + 0x150, kProductCode, strlen(kProductCode));
    putHash(ncch, 0x160, exheader.data(), 0x400);
    put32(ncch, 0x180, 0x400);
    ncch[0x188 + 4] = 1;
    ncch[0x188 + 5] = 3;
    ncch[0x188 + 7] = 0x04;
    put32(ncch, 0x1A0, u32(exefsAt / 0x200));
    put32(ncch, 0x1A4, u32(exefs.size() / 0x200));
    put32(ncch, 0x1A8, 1);
    put32(ncch, 0x1B0, u32(romfsAt / 0x200));
    put32(ncch, 0x1B4, u32(romfs.size() / 0x200));
    put32(ncch, 0x1B8, u32(superSize / 0x200));
    putHash(ncch, 0x1C0, exefs.data(), 0x200);
    putHash(ncch, 0x1E0, romfs.data(), superSize);
    memcpy(ncch.data() + 0x200, exheader.data(), exheader.size());
    memcpy(ncch.data() + exefsAt, exefs.data(), exefs.size());
    memcpy(ncch.data() + romfsAt, romfs.data(), romfs.size());

    const size_t partition = 0x4000;
    std::vector<u8> image(partition, 0);
    memcpy(image.data() + 0x100, "NCSD", 4);
    put32(image, 0x120, u32(partition / 0x200));
    put32(image, 0x124, u32(ncch.size() / 0x200));
    image.insert(image.end(), ncch.begin(), ncch.end());

    // Into a folder of its own.
    const fs::path dir = userDir() / "selftest";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    auto write = [](const fs::path& p, const void* data, size_t size) {
#ifdef _WIN32
        FILE* f = _wfopen(p.c_str(), L"wb");
#else
        FILE* f = fopen(p.c_str(), "wb");
#endif
        if (!f) return false;
        const bool ok = fwrite(data, 1, size, f) == size;
        return fclose(f) == 0 && ok;
    };
    auto readAll = [](const fs::path& p) {
        std::vector<u8> v;
#ifdef _WIN32
        FILE* f = _wfopen(p.c_str(), L"rb");
#else
        FILE* f = fopen(p.c_str(), "rb");
#endif
        if (!f) return v;
        u8 buf[4096];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, f)) > 0) v.insert(v.end(), buf, buf + n);
        fclose(f);
        return v;
    };
    // Imports one image and checks what came out; returns an empty string or what failed.
    auto importAndCheck = [&](const std::vector<u8>& img, const std::string& what) -> std::string {
        if (!write(dir / "test.3ds", img.data(), img.size())) return "writing the test image (" + what + ")";
        Info info;
        std::string error;
        if (!import(dir / "test.3ds", nullptr, info, error, dir / "game", true)) return "import (" + what + "): " + error;
        if (info.appName != "TestApp" || info.romfsFiles != 2 || info.codeSize != code.size()) return "imported information (" + what + ")";
        if (readAll(dir / "game" / "code.bin") != code) return "imported code (" + what + ")";
        if (readAll(dir / "game" / "romfs.bin") != l3) return "imported game files (" + what + ")";
        if (readAll(dir / "game" / "icon.bin") != icon) return "imported icon (" + what + ")";
        return {};
    };
    std::string result = importAndCheck(image, "decrypted image");
    // A decrypted image whose header still says encrypted: the content decides.
    std::vector<u8> flagged = image;
    flagged[partition + 0x188 + 7] = 0;
    if (result.empty()) result = importAndCheck(flagged, "decrypted image flagged as encrypted");
    // An encrypted image (here an extended header that does not match its hash) is refused with the message that asks
    // for a decrypted dump, before anything is written: the game imported before stays as it was.
    if (result.empty()) {
        std::vector<u8> encrypted = flagged;
        for (size_t i = 0; i < 0x800; i++) encrypted[partition + 0x200 + i] ^= u8(0xA5 + i);
        Info info;
        std::string error;
        if (!write(dir / "test.3ds", encrypted.data(), encrypted.size())) result = "writing the test image (encrypted image)";
        else if (import(dir / "test.3ds", nullptr, info, error, dir / "game", true)) result = "an encrypted image was imported";
        else if (error.rfind("This cartridge image is encrypted.", 0) != 0) result = "encrypted image: " + error;
        else if (readAll(dir / "game" / "code.bin") != code || fs::exists(dir / "game.partial", ec))
            result = "encrypted image: files were written";
    }
    fs::remove_all(dir, ec);
    return result;
}

}  // namespace cart
