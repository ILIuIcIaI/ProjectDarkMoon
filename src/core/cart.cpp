#include "core/cart.h"

#include <algorithm>
#include <cctype>
#include <map>

namespace cart {

namespace {

// A read-only file with 64-bit offsets.
class File {
public:
    explicit File(const fs::path& p) {
#ifdef _WIN32
        f_ = _wfopen(p.c_str(), L"rb");
#else
        f_ = fopen(p.c_str(), "rb");
#endif
        if (f_) {
            std::error_code ec;
            size_ = fs::file_size(p, ec);
        }
    }
    ~File() {
        if (f_) fclose(f_);
    }
    File(const File&) = delete;
    bool ok() const { return f_ != nullptr; }
    u64 size() const { return size_; }
    bool read(u64 offset, void* to, size_t n) {
        if (!f_ || offset + n > size_) return false;
#ifdef _WIN32
        if (_fseeki64(f_, (s64)offset, SEEK_SET)) return false;
#else
        if (fseeko(f_, (off_t)offset, SEEK_SET)) return false;
#endif
        return fread(to, 1, n, f_) == n;
    }

private:
    FILE* f_ = nullptr;
    u64 size_ = 0;
};

FILE* openWrite(const fs::path& p) {
#ifdef _WIN32
    return _wfopen(p.c_str(), L"wb");
#else
    return fopen(p.c_str(), "wb");
#endif
}

bool writeFile(const fs::path& p, const void* data, size_t n) {
    FILE* f = openWrite(p);
    if (!f) return false;
    const bool ok = fwrite(data, 1, n, f) == n;
    return fclose(f) == 0 && ok;
}

std::string readText(const fs::path& p, size_t limit = 1 << 20) {
    File f(p);
    if (!f.ok() || f.size() > limit) return {};
    std::string s(f.size(), 0);
    f.read(0, s.data(), s.size());
    return s;
}

std::string lower(std::string s) {
    for (char& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

std::string trimmed(const u8* p, size_t n) {
    std::string s;
    for (size_t i = 0; i < n && p[i]; i++) s += (char)p[i];
    return s;
}

// The parts of the game's NCCH partition the import needs.
struct Ncch {
    u64 base = 0;          // Where the partition starts in the file.
    u64 unit = 0x200;
    u8 header[0x200];
    u64 exefsOffset = 0, exefsSize = 0, exefsHashSize = 0;
    u64 romfsOffset = 0, romfsSize = 0, romfsHashSize = 0;
    u32 exheaderSize = 0;
};

const char* regionOf(const std::string& productCode) {
    if (productCode.size() < 10) return "Unknown";
    switch (productCode[9]) {
        case 'P': return "Europe";
        case 'E': return "America";
        case 'J': return "Japan";
        case 'K': return "Korea";
        case 'C': return "China";
        case 'Z': return "Europe (multi-language)";
        default: return "Unknown";
    }
}

bool readNcch(File& f, Ncch& n, Info& info, std::string& error) {
    u8 head[0x200];
    if (!f.read(0, head, sizeof head)) {
        error = "The file is too small to be a 3DS cartridge image.";
        return false;
    }
    if (!memcmp(head + 0x100, "NCSD", 4)) {
        const u64 unit = 0x200ull << head[0x188 + 6];
        n.base = u64(rd32(head + 0x120)) * unit;
        if (!rd32(head + 0x124)) {
            error = "The cartridge image has no game partition.";
            return false;
        }
    } else if (!memcmp(head + 0x100, "NCCH", 4)) {
        n.base = 0;  // A .cxi: the partition alone.
    } else {
        error = "This is not a 3DS cartridge image (.3ds / .cci / .cxi). Dumps of other systems, or .cia "
                "installation packages, are not supported.";
        return false;
    }
    if (!f.read(n.base, n.header, 0x200) || memcmp(n.header + 0x100, "NCCH", 4)) {
        error = "The game partition of the image is damaged.";
        return false;
    }
    const u8* h = n.header;
    n.unit = 0x200ull << h[0x188 + 6];
    n.exheaderSize = rd32(h + 0x180);
    n.exefsOffset = u64(rd32(h + 0x1A0)) * n.unit;
    n.exefsSize = u64(rd32(h + 0x1A4)) * n.unit;
    n.exefsHashSize = u64(rd32(h + 0x1A8)) * n.unit;
    n.romfsOffset = u64(rd32(h + 0x1B0)) * n.unit;
    n.romfsSize = u64(rd32(h + 0x1B4)) * n.unit;
    n.romfsHashSize = u64(rd32(h + 0x1B8)) * n.unit;

    info.fileSize = f.size();
    info.productCode = trimmed(h + 0x150, 16);
    info.makerCode = trimmed(h + 0x110, 2);
    info.titleId = rd64(h + 0x118);
    info.ncchVersion = rd16(h + 0x112);
    const u8 flags7 = h[0x188 + 7];
    info.encrypted = !(flags7 & 0x04);
    info.seedCrypto = flags7 & 0x20;
    // Some decrypted images still have the flag that says encrypted. The content decides: an extended header that
    // already matches its hash is not encrypted.
    if (info.encrypted && rd32(h + 0x180) == 0x400) {
        u8 plain[0x400];
        if (f.read(n.base + 0x200, plain, sizeof plain) && !memcmp(crypto::sha256(plain, sizeof plain).data(), h + 0x160, 32)) {
            info.encrypted = false;
            info.seedCrypto = false;
        }
    }
    info.cryptoMethod = h[0x188 + 3];
    info.region = regionOf(info.productCode);
    // The plain region holds the SDK version strings, readable without keys.
    const u64 plainOffset = u64(rd32(h + 0x190)) * n.unit, plainSize = u64(rd32(h + 0x194)) * n.unit;
    if (plainSize && plainSize < 0x10000) {
        std::vector<u8> plain(plainSize);
        if (f.read(n.base + plainOffset, plain.data(), plain.size())) {
            const std::string text((const char*)plain.data(), plain.size());
            const size_t at = text.find("CTR_SDK-");
            if (at != std::string::npos) info.sdkVersion = text.substr(at, text.find(']', at) - at);
        }
    }
    if (n.exefsOffset + n.exefsSize > f.size() - n.base || n.romfsOffset + n.romfsSize > f.size() - n.base) {
        error = "The cartridge image is shorter than its header says. The dump may be incomplete.";
        return false;
    }
    return true;
}

// Reads the regions of the partition (the ExeFS and the RomFS).
struct Reader {
    File& file;
    const Ncch& ncch;

    // Reads size bytes of the region that starts at regionStart in the partition, from offset within it.
    bool read(u64 regionStart, u64 offset, u8* to, size_t size) { return file.read(ncch.base + regionStart + offset, to, size); }
};

std::string sha(const u8* p, size_t n) {
    const auto h = crypto::sha256(p, n);
    return hex(h.data(), 32);
}

struct ImportError {
    std::string message;
};

}  // namespace

bool decompressCode(const std::vector<u8>& in, std::vector<u8>& out) {
    const size_t size = in.size();
    if (size < 8) return false;
    const u32 bounds = rd32(in.data() + size - 8), extra = rd32(in.data() + size - 4);
    const size_t outSize = size + extra;
    size_t index = size - (bounds >> 24);
    const size_t stop = size - (bounds & 0xFFFFFF);
    if ((bounds >> 24) < 8 || (bounds & 0xFFFFFF) > size || index > size) return false;
    out.assign(outSize, 0);
    memcpy(out.data(), in.data(), size);
    size_t o = outSize;
    while (index > stop) {
        u8 control = in[--index];
        for (int i = 0; i < 8 && index > stop; i++, control <<= 1) {
            if (control & 0x80) {
                if (index < stop + 2) return false;
                index -= 2;
                const u32 seg = u32(in[index]) | u32(in[index + 1]) << 8;
                const size_t length = ((seg >> 12) & 15) + 3, distance = (seg & 0x0FFF) + 2;
                if (o < length) return false;
                for (size_t j = 0; j < length; j++) {
                    if (o + distance >= outSize) return false;
                    out[o - 1] = out[o + distance];
                    o--;
                }
            } else {
                if (o < 1) return false;
                out[--o] = in[--index];
            }
        }
    }
    return true;
}

fs::path findImageNextToProgram(int* howMany) {
    fs::path found;
    int count = 0;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(exeDir(), ec)) {
        const std::string ext = lower(narrow(entry.path().extension().wstring()));
        if (entry.is_regular_file(ec) && (ext == ".3ds" || ext == ".cci" || ext == ".cxi")) {
            found = entry.path();
            count++;
        }
    }
    if (howMany) *howMany = count;
    return count == 1 ? found : fs::path();
}

bool inspect(const fs::path& image, Info& info, std::string& error) {
    File f(image);
    if (!f.ok()) {
        error = "The file could not be opened.";
        return false;
    }
    info = Info{};
    info.source = image;
    Ncch n;
    return readNcch(f, n, info, error);
}

bool import(const fs::path& image, const Progress& progress, Info& info, std::string& error, const fs::path& target, bool selfTest) {
    File f(image);
    if (!f.ok()) {
        error = "The file could not be opened.";
        return false;
    }
    info = Info{};
    info.source = image;
    Ncch n;
    if (!readNcch(f, n, info, error)) return false;
    if (info.productCode.rfind(kProductFamily, 0) != 0) {
        error = "This image is " + info.productCode + " (" + info.region + "), not Luigi's Mansion 2 / Dark Moon. Project Dark Moon is made " +
                "for that game only.";
        return false;
    }
    if (info.encrypted) {
        error = "This cartridge image is encrypted. Project Dark Moon reads decrypted images only: please open a decrypted "
                "dump of your own cartridge.";
        return false;
    }
    if (n.exheaderSize != 0x400) {
        error = "The extended header of the game has an unexpected size.";
        return false;
    }

    // The extended header with its access descriptor.
    u8 exheader[0x800];
    if (!f.read(n.base + 0x200, exheader, sizeof exheader)) {
        error = "The extended header could not be read.";
        return false;
    }
    if (memcmp(crypto::sha256(exheader, 0x400).data(), n.header + 0x160, 32)) {
        error = "The extended header does not match its checksum. The image is damaged, or it is encrypted although "
                "it says it is not.";
        return false;
    }
    Reader r{f, n};
    info.appName = trimmed(exheader, 8);
    info.textAddr = rd32(exheader + 0x10);
    info.textSize = rd32(exheader + 0x18);
    info.roSize = rd32(exheader + 0x28);
    info.dataSize = rd32(exheader + 0x38);
    info.bssSize = rd32(exheader + 0x3C);
    const bool codeCompressed = exheader[0xD] & 1;

    const u64 total = n.exefsSize + n.romfsSize;
    u64 done = 0;
    auto step = [&](u64 bytes, const std::string& stage) {
        done += bytes;
        if (progress && !progress(done, total, stage)) throw ImportError{"The import was stopped."};
    };

    fs::path partial = target;
    partial += ".partial";
    std::error_code ec;
    fs::remove_all(partial, ec);
    fs::create_directories(partial, ec);
    try {
        if (!writeFile(partial / "exheader.bin", exheader, sizeof exheader)) throw ImportError{"Could not write into the userdata folder."};

        // ExeFS: a header, checked against the partition header, and the files it lists, each with its own hash.
        std::vector<u8> exefsHeader(0x200);
        if (!r.read(n.exefsOffset, 0, exefsHeader.data(), exefsHeader.size())) throw ImportError{"The ExeFS could not be read."};
        if (n.exefsHashSize && n.exefsHashSize <= 0x200) {
            if (memcmp(crypto::sha256(exefsHeader.data(), n.exefsHashSize).data(), n.header + 0x1C0, 32))
                throw ImportError{"The ExeFS header does not match its checksum: the image is damaged."};
        }
        for (int i = 0; i < 10; i++) {
            const u8* e = exefsHeader.data() + 16 * i;
            const std::string name = trimmed(e, 8);
            if (name.empty()) continue;
            const u32 offset = rd32(e + 8), size = rd32(e + 12);
            std::vector<u8> data(size);
            if (!r.read(n.exefsOffset, 0x200 + u64(offset), data.data(), size)) throw ImportError{"The ExeFS file " + name + " could not be read."};
            if (memcmp(crypto::sha256(data.data(), size).data(), exefsHeader.data() + 0xC0 + (9 - i) * 32, 32))
                throw ImportError{"The ExeFS file " + name + " does not match its checksum."};
            step(size, "Checking the game code");
            if (name == ".code") {
                std::vector<u8> code;
                if (codeCompressed) {
                    if (!decompressCode(data, code)) throw ImportError{"The game code could not be decompressed."};
                } else {
                    code = std::move(data);
                }
                info.codeSize = code.size();
                info.codeSha256 = sha(code.data(), code.size());
                info.knownBuild = knownBuild(info.codeSha256) != nullptr;
                if (!writeFile(partial / "code.bin", code.data(), code.size())) throw ImportError{"Could not write the game code."};
            } else {
                const std::string file = name == "icon" ? "icon.bin" : name == "banner" ? "banner.bin" : name == "logo" ? "logo.bin" : "";
                if (!file.empty() && !writeFile(partial / file, data.data(), size)) throw ImportError{"Could not write " + file + "."};
            }
        }
        if (!info.codeSize) throw ImportError{"The image holds no game code."};

        // RomFS: IVFC hash tree with three levels over the file system (level 3). The master hash is
        // checked against the partition header, each level against the one above it, and level 3 is
        // written out as romfs.bin, which the game reads its files from.
        std::vector<u8> ivfc(0x60);
        if (!n.romfsSize || !r.read(n.romfsOffset, 0, ivfc.data(), ivfc.size()) || memcmp(ivfc.data(), "IVFC", 4) || rd32(ivfc.data() + 4) != 0x10000)
            throw ImportError{"The RomFS of the game is missing or damaged."};
        const u32 masterSize = rd32(ivfc.data() + 8);
        struct Level {
            u64 size;
            u64 block;
            u64 physical;
        } lv[3];
        for (int i = 0; i < 3; i++) {
            lv[i].size = rd64(ivfc.data() + 0x0C + 0x18 * i + 8);
            lv[i].block = 1ull << rd32(ivfc.data() + 0x0C + 0x18 * i + 16);
        }
        auto align = [](u64 v, u64 a) { return (v + a - 1) / a * a; };
        lv[2].physical = align(0x60 + masterSize, lv[2].block);
        lv[0].physical = align(lv[2].physical + lv[2].size, lv[0].block);
        lv[1].physical = align(lv[0].physical + lv[0].size, lv[1].block);
        if (lv[1].physical + lv[1].size > n.romfsSize || masterSize > 0x10000) throw ImportError{"The RomFS hash tree is damaged."};
        // The hashed part is the RomFS header and the master hashes (at most 0x10060 bytes, in whole media units).
        if (n.romfsHashSize > std::min<u64>(n.romfsSize, 0x100000 + n.unit)) throw ImportError{"The RomFS hash tree is damaged."};
        if (n.romfsHashSize) {
            std::vector<u8> super(n.romfsHashSize);
            if (!r.read(n.romfsOffset, 0, super.data(), super.size()) ||
                memcmp(crypto::sha256(super.data(), super.size()).data(), n.header + 0x1E0, 32))
                throw ImportError{"The RomFS header does not match its checksum: the image is damaged."};
        }
        std::vector<u8> master(masterSize);
        r.read(n.romfsOffset, 0x60, master.data(), masterSize);
        // Checks the blocks of one level against a table of hashes, handing each checked piece on.
        auto checkLevel = [&](const Level& level, const std::vector<u8>& hashes, const std::function<void(const u8*, size_t)>& out, const char* what) {
            const u64 blocks = (level.size + level.block - 1) / level.block;
            if (blocks * 32 > hashes.size()) throw ImportError{"The RomFS hash tree is damaged."};
            const u64 chunkBlocks = std::max<u64>(1, (4u << 20) / level.block);
            std::vector<u8> buf(chunkBlocks * level.block);
            for (u64 b = 0; b < blocks; b += chunkBlocks) {
                const u64 count = std::min(chunkBlocks, blocks - b);
                const u64 bytes = count * level.block;
                if (!r.read(n.romfsOffset, level.physical + b * level.block, buf.data(), bytes)) throw ImportError{"The RomFS could not be read."};
                for (u64 i = 0; i < count; i++)
                    if (memcmp(crypto::sha256(buf.data() + i * level.block, level.block).data(), hashes.data() + (b + i) * 32, 32))
                        throw ImportError{std::string("The RomFS (") + what + ") does not match its checksum: the image is damaged."};
                const u64 useful = std::min<u64>(bytes, level.size - b * level.block);
                out(buf.data(), useful);
            }
        };
        std::vector<u8> l1, l2;
        checkLevel(lv[0], master, [&](const u8* p, size_t s) { l1.insert(l1.end(), p, p + s); }, "level 1");
        checkLevel(lv[1], l1, [&](const u8* p, size_t s) { l2.insert(l2.end(), p, p + s); }, "level 2");
        FILE* romfs = openWrite(partial / "romfs.bin");
        if (!romfs) throw ImportError{"Could not write the game files."};
        std::vector<u8> head;
        try {
            checkLevel(lv[2], l2, [&](const u8* p, size_t s) {
                if (fwrite(p, 1, s, romfs) != s) throw ImportError{"Could not write the game files. Is the disk full?"};
                if (head.size() < (1u << 20)) head.insert(head.end(), p, p + std::min<size_t>(s, (1u << 20) - head.size()));
                step(s, "Copying the game files");
            }, "game files");
        } catch (...) {
            fclose(romfs);
            throw;
        }
        if (fclose(romfs)) throw ImportError{"Could not write the game files. Is the disk full?"};
        info.romfsSize = lv[2].size;
        // Count the files from the file metadata table.
        if (head.size() >= 0x28) {
            const u32 metaOff = rd32(head.data() + 0x1C), metaLen = rd32(head.data() + 0x20);
            std::vector<u8> meta(metaLen);
            File rf(partial / "romfs.bin");
            if (rf.read(metaOff, meta.data(), metaLen)) {
                for (u32 at = 0; at + 0x20 <= metaLen;) {
                    const u32 nameLen = rd32(meta.data() + at + 0x1C);
                    info.romfsFiles++;
                    at += 0x20 + ((nameLen + 3) & ~3u);
                }
            }
        }

        // What was imported, read back by importedInfo.
        std::string ini;
        char line[512];
        auto put = [&](const char* k, const std::string& v) {
            snprintf(line, sizeof line, "%s=%s\n", k, v.c_str());
            ini += line;
        };
        put("source", narrow(image.wstring()));
        put("productCode", info.productCode);
        put("region", info.region);
        char tid[20];
        snprintf(tid, sizeof tid, "%016llX", (unsigned long long)info.titleId);
        put("titleId", tid);
        put("appName", info.appName);
        put("sdkVersion", info.sdkVersion);
        put("codeSize", std::to_string(info.codeSize));
        put("codeSha256", info.codeSha256);
        put("knownBuild", info.knownBuild ? "1" : "0");
        put("textAddr", std::to_string(info.textAddr));
        put("textSize", std::to_string(info.textSize));
        put("roSize", std::to_string(info.roSize));
        put("dataSize", std::to_string(info.dataSize));
        put("bssSize", std::to_string(info.bssSize));
        put("romfsSize", std::to_string(info.romfsSize));
        put("romfsFiles", std::to_string(info.romfsFiles));
        put("fileSize", std::to_string(info.fileSize));
        if (!writeFile(partial / "game.ini", ini.data(), ini.size())) throw ImportError{"Could not write into the userdata folder."};
    } catch (const ImportError& e) {
        fs::remove_all(partial, ec);
        error = e.message;
        return false;
    }
    fs::remove_all(target, ec);
    fs::rename(partial, target, ec);
    if (ec) {
        error = "The game files could not be moved into place: " + ec.message();
        return false;
    }
    // (The self-test imports a made-up image into a folder of its own; its line must not read like the player's game.)
    const std::string where = selfTest || target == gameDir() ? std::string() : " into " + narrow(target.wstring());
    logf("%s %s (%s), code %s%s, %u files%s", selfTest ? "self-test: imported" : "Imported", info.productCode.c_str(), info.region.c_str(),
         info.codeSha256.c_str(), info.knownBuild ? " (known build)" : " (unknown build)", info.romfsFiles, where.c_str());
    return true;
}

bool isImported() {
    std::error_code ec;
    return fs::exists(gameDir() / "game.ini", ec) && fs::exists(gameDir() / "code.bin", ec) && fs::exists(gameDir() / "romfs.bin", ec);
}

bool importedInfo(Info& info) {
    if (!isImported()) return false;
    const std::string text = readText(gameDir() / "game.ini");
    std::map<std::string, std::string> v;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos) end = text.size();
        const std::string line = text.substr(pos, end - pos);
        pos = end + 1;
        const size_t eq = line.find('=');
        if (eq != std::string::npos) v[line.substr(0, eq)] = line.substr(eq + 1);
    }
    auto num = [&](const char* k) { return v.count(k) ? std::stoull("0" + v[k]) : 0ull; };
    info = Info{};
    info.source = fs::path(widen(v["source"]));
    info.productCode = v["productCode"];
    info.region = v["region"];
    info.titleId = v.count("titleId") ? std::stoull("0" + v["titleId"], nullptr, 16) : 0;
    info.appName = v["appName"];
    info.sdkVersion = v["sdkVersion"];
    info.codeSize = num("codeSize");
    info.codeSha256 = v["codeSha256"];
    info.knownBuild = num("knownBuild");
    info.textAddr = (u32)num("textAddr");
    info.textSize = (u32)num("textSize");
    info.roSize = (u32)num("roSize");
    info.dataSize = (u32)num("dataSize");
    info.bssSize = (u32)num("bssSize");
    info.romfsSize = num("romfsSize");
    info.romfsFiles = (u32)num("romfsFiles");
    info.fileSize = num("fileSize");
    return true;
}

}  // namespace cart
