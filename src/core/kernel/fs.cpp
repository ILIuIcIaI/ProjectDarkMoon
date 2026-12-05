// fs:USER, the file system service, and the file and directory sessions it hands out.
//   RomFS (the game's own archive 0x3): userdata/game/romfs.bin, the level 3 image the import wrote
//   Save data (0x4): userdata/save/<title id>, one folder per version of the game (see Fs::saveRoot)
//   Extra data (0x6, 0x7): userdata/extdata/<id>        SD card (0x9): userdata/sdmc
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <map>
#include <thread>

#include "core/kernel/services.h"
#include "core/memory.h"

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#define _fseeki64 fseeko
#define _ftelli64 ftello
#endif

namespace kernel {

namespace {

constexpr u32 kNotFound = 0xC8804470, kPathNotFound = 0xC8804471, kNotFormatted = 0xC8A04554, kExtDataNotFound = 0xC8804478;
constexpr u32 kAlreadyExists = 0xC82044BE, kDirAlreadyExists = 0xC82044B9, kInvalidPath = 0xE0E046BE, kArchiveNotFound = 0xC8804465;

FILE* openHost(const fs::path& p, const char* mode) {
#ifdef _WIN32
    return _wfopen(p.c_str(), widen(mode).c_str());
#else
    return fopen(p.c_str(), mode);
#endif
}

// For files another program may hold for a moment (a virus scanner, a backup program): tried again for about a second
// while the answer is "access denied".
FILE* openHostPatiently(const fs::path& p, const char* mode) {
    FILE* f = openHost(p, mode);
    int waited = 0;
    for (; !f && errno == EACCES && waited < 1000; waited += 50) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        f = openHost(p, mode);
    }
    if (f && waited) logf("fs: %s was held by another program for about %d ms", narrow(p.wstring()).c_str(), waited);
    return f;
}

// A path as the game passes it: empty, binary, ASCII or UTF-16.
struct GuestPath {
    u32 type = 0;
    std::vector<u8> bytes;
    std::string text() const {
        std::string s;
        if (type == 3) {
            for (u8 b : bytes)
                if (b) s += char(b);
        } else if (type == 4) {
            std::wstring w;
            for (size_t k = 0; k + 1 < bytes.size(); k += 2) {
                const wchar_t ch = wchar_t(bytes[k] | bytes[k + 1] << 8);
                if (!ch) break;
                w += ch;
            }
            s = narrow(w);
        }
        return s;
    }
    u32 word(int k) const { return size_t(k * 4 + 4) <= bytes.size() ? rd32(&bytes[size_t(k * 4)]) : 0; }
};

GuestPath readPath(u32 type, u32 size, u32 addr) {
    GuestPath p;
    p.type = type;
    if (size > 0x1000) size = 0x1000;
    p.bytes.resize(size);
    if (size) memcpy(p.bytes.data(), memory::ptr(addr), size);
    return p;
}

// Turns a game path into one under root. Returns false for paths that try to leave it.
bool hostPath(const fs::path& root, const GuestPath& p, fs::path& out) {
    std::string s = p.text();
    fs::path result = root;
    size_t start = 0;
    while (start <= s.size()) {
        size_t end = s.find('/', start);
        if (end == std::string::npos) end = s.size();
        const std::string part = s.substr(start, end - start);
        if (part == "..") return false;
        if (!part.empty() && part != ".") result /= widen(part);
        start = end + 1;
    }
    out = result;
    return true;
}

struct Archive {
    u32 id = 0;
    bool romfs = false;
    fs::path root;
};

// An open file: a part of romfs.bin (base and size give the part), or a file on the host (host: its size is always
// asked from the file, also when the game opened it only for reading, as it opens its saves).
struct FileService : Service {
    FILE* f = nullptr;
    u64 base = 0, size = 0;
    bool readOnly = false, host = false;
    FileService(FILE* file, u64 b, u64 s, bool ro, bool h, const std::string& n) : Service("file " + n), f(file), base(b), size(s), readOnly(ro), host(h) {}
    ~FileService() override {
        if (f) fclose(f);
    }
    u64 currentSize() {
        if (!host) return size;
        _fseeki64(f, 0, SEEK_END);
        const s64 end = _ftelli64(f);
        return end > 0 ? u64(end) : 0;
    }
    void handle(IpcRequest& r) override {
        switch (r.command()) {
            case 0x0802: {  // Read(offset, size, buffer)
                const u64 off = u64(r.buf[2]) << 32 | r.buf[1];
                u32 n = r.buf[3];
                const u32 dst = r.buf[5];
                const u64 total = currentSize();
                if (off >= total) n = 0;
                else if (off + n > total) n = u32(total - off);
                if (n) {
                    _fseeki64(f, s64(base + off), SEEK_SET);
                    n = u32(fread(memory::ptr(dst), 1, n, f));
                }
                reply(r, 2, 2);
                r.buf[2] = n;
                r.buf[3] = (r.buf[3] << 4) | 0xC;
                r.buf[4] = dst;
                return;
            }
            case 0x0803: {  // Write(offset, size, flush flags, buffer)
                const u64 off = u64(r.buf[2]) << 32 | r.buf[1];
                const u32 n = r.buf[3], src = r.buf[6];
                if (readOnly) {
                    reply(r, 2, 0, 0xC8804464);
                    return;
                }
                _fseeki64(f, s64(off), SEEK_SET);
                const u32 written = u32(fwrite(memory::ptr(src), 1, n, f));
                fflush(f);
                reply(r, 2, 2);
                r.buf[2] = written;
                r.buf[3] = (n << 4) | 0xA;
                r.buf[4] = src;
                return;
            }
            case 0x0804: {  // GetSize
                const u64 s = currentSize();
                reply(r, 3);
                r.buf[2] = u32(s), r.buf[3] = u32(s >> 32);
                return;
            }
            case 0x0805: {  // SetSize
                const u64 s = u64(r.buf[2]) << 32 | r.buf[1];
                if (!readOnly) {
                    fflush(f);
#ifdef _WIN32
                    _chsize_s(_fileno(f), s64(s));
#else
                    ftruncate(fileno(f), s64(s));
#endif
                }
                reply(r, 1);
                return;
            }
            case 0x0808:  // Close
            case 0x0809:  // Flush
            case 0x080A:  // SetPriority
                if (f) fflush(f);
                reply(r, 1);
                return;
            case 0x080B:  // GetPriority
                reply(r, 2);
                r.buf[2] = 0;
                return;
            default: unimplemented(r);
        }
    }
};

struct DirectoryService : Service {
    std::vector<fs::directory_entry> entries;
    size_t next = 0;
    explicit DirectoryService(const fs::path& p) : Service("directory") {
        std::error_code ec;
        for (auto& e : fs::directory_iterator(p, ec)) entries.push_back(e);
    }
    void handle(IpcRequest& r) override {
        switch (r.command()) {
            case 0x0801: {  // Read(count, buffer) with 0x228-byte entries
                const u32 count = r.buf[1], dst = r.buf[3];
                u32 n = 0;
                for (; n < count && next < entries.size(); n++, next++) {
                    u8* e = memory::ptr(dst + n * 0x228);
                    memset(e, 0, 0x228);
                    const std::wstring name = entries[next].path().filename().wstring();
                    for (size_t k = 0; k < name.size() && k < 0x105; k++) e[k * 2] = u8(name[k]), e[k * 2 + 1] = u8(name[k] >> 8);
                    const bool dir = entries[next].is_directory();
                    e[0x21C] = dir ? 1 : 0;   // directory
                    e[0x21D] = 0;             // hidden
                    e[0x21E] = dir ? 0 : 1;   // archive
                    std::error_code ec;
                    const u64 size = dir ? 0 : u64(entries[next].file_size(ec));
                    memcpy(e + 0x220, &size, 8);
                }
                reply(r, 2, 2);
                r.buf[2] = n;
                r.buf[3] = (count * 0x228 << 4) | 0xC;
                r.buf[4] = dst;
                return;
            }
            case 0x0802:  // Close
                reply(r, 1);
                return;
            default: unimplemented(r);
        }
    }
};

struct Fs : Service {
    std::map<u64, Archive> archives;
    u64 nextArchive = 1;
    Fs() : Service("fs:USER") {}

    // Save data is kept per version of the game, as on a 3DS: save/<title id>/ holds "formatted" (the format info) and
    // "data" (the files). Saves that lie straight in save/ belong to one version: the one save/title.txt names, or the
    // one started first when that file is missing. Every other version gets a folder of its own.
    fs::path saveFolder;
    fs::path saveRoot() {
        if (!saveFolder.empty()) return saveFolder;
        char id[20];
        snprintf(id, sizeof id, "%016llX", (unsigned long long)g_titleId);
        const fs::path all = dataFolder() / "save", marker = all / "title.txt";
        saveFolder = all / id;
        std::error_code ec;
        char note[160] = "";
        if (fs::exists(all / "formatted", ec)) {
            // The title ID in hex. (A file edited by hand may start with a byte order mark or spaces, or use small letters.)
            bool named = false;
            unsigned long long owner = 0;
            if (FILE* f = openHost(marker, "rb")) {
                char b[65] = {};
                const size_t n = fread(b, 1, 64, f);
                fclose(f);
                const char* p = b;
                if (n >= 3 && u8(p[0]) == 0xEF && u8(p[1]) == 0xBB && u8(p[2]) == 0xBF) p += 3;
                while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
                char* end = nullptr;
                owner = strtoull(p, &end, 16);
                named = end != p;
            }
            if (!named && !fs::exists(saveFolder, ec)) {
                if (FILE* f = openHost(marker, "wb")) {
                    const bool ok = fwrite(id, 1, 16, f) == 16;
                    if (fclose(f) == 0 && ok) {
                        named = true, owner = g_titleId;
                        logf("fs: the saves in %s stay there, for this version of the game (title %s)", narrow(all.wstring()).c_str(), id);
                    }
                }
            }
            if (named && owner == g_titleId) {
                saveFolder = all;
                snprintf(note, sizeof note, " (saves straight in save\\; save\\title.txt names this version)");
            } else if (named) {
                snprintf(note, sizeof note, " (the saves straight in save\\ are those of title %016llX, as save\\title.txt says)", owner);
            }
        }
        logf("fs: saves of title %s in %s%s", id, narrow(saveFolder.wstring()).c_str(), note);
        return saveFolder;
    }

    // Opens an archive. Returns 0 or the error.
    u32 openArchive(u32 id, const GuestPath& path, Archive& a) {
        a.id = id;
        switch (id) {
            case 0x3:  // the game's own RomFS
            case 0x2345678E:
                a.romfs = true;
                return 0;
            case 0x4:  // save data
                a.root = saveRoot() / "data";
                return fs::exists(saveRoot() / "formatted") ? 0 : kNotFormatted;
            case 0x6:
            case 0x7: {
                char b[32];
                snprintf(b, sizeof b, "%08X%08X", path.word(2), path.word(1));
                a.root = dataFolder() / "extdata" / b;
                return fs::exists(a.root) ? 0 : kExtDataNotFound;
            }
            case 0x9:
                a.root = dataFolder() / "sdmc";
                fs::create_directories(a.root);
                return 0;
            default:
                char b[48];
                snprintf(b, sizeof b, "fs:USER archive 0x%X", id);
                noteMissing(b);
                return kArchiveNotFound;
        }
    }

    // Opens a file in an archive and makes a session for it.
    u32 openFile(const Archive& a, const GuestPath& p, u32 flags, ObjectPtr& out) {
        if (a.romfs) {
            FILE* f = openHost(gameFolder() / "romfs.bin", "rb");
            if (!f) return kNotFound;
            _fseeki64(f, 0, SEEK_END);
            const u64 size = u64(_ftelli64(f));
            out = std::make_shared<Session>(std::make_shared<FileService>(f, 0, size, true, false, "romfs"));
            return 0;
        }
        fs::path hp;
        if (!hostPath(a.root, p, hp)) return kInvalidPath;
        const bool exists = fs::is_regular_file(hp);
        if (!exists && !(flags & 4)) return kNotFound;
        if (!exists) {
            if (!fs::exists(hp.parent_path())) return kPathNotFound;
            FILE* c = openHost(hp, "wb");
            if (!c) return kPathNotFound;
            fclose(c);
        }
        FILE* f = openHost(hp, (flags & 2) ? "r+b" : "rb");
        if (!f) return kNotFound;
        out = std::make_shared<Session>(std::make_shared<FileService>(f, 0, 0, !(flags & 2), true, p.text()));
        return 0;
    }

    Archive* archive(IpcRequest& r, int at) {
        auto it = archives.find(u64(r.buf[at + 1]) << 32 | r.buf[at]);
        return it == archives.end() ? nullptr : &it->second;
    }

    void handle(IpcRequest& r) override {
        switch (r.command()) {
            case 0x0861:  // InitializeWithSdkVersion
            case 0x0862:  // SetPriority
            case 0x0801:  // Initialize
                reply(r, 1);
                return;
            case 0x0863:  // GetPriority
                reply(r, 2);
                r.buf[2] = 0;
                return;
            case 0x0802: {  // OpenFile(transaction, archive, path type, path size, flags, attributes, path)
                Archive* a = archive(r, 2);
                if (!a) {
                    reply(r, 1, 0, 0xC8804465);
                    return;
                }
                const GuestPath p = readPath(r.buf[4], r.buf[5], r.buf[9]);
                ObjectPtr file;
                const u32 res = openFile(*a, p, r.buf[6], file);
                log("OpenFile", a->id, p, res);
                if (res) {
                    reply(r, 1, 0, res);
                    return;
                }
                reply(r, 1, 2);
                r.buf[2] = 0x10;
                r.buf[3] = addHandle(file);
                return;
            }
            case 0x0803: {  // OpenFileDirectly(transaction, archive id, archive path, file path, flags, attributes)
                Archive a;
                const GuestPath ap = readPath(r.buf[3], r.buf[4], r.buf[10]), p = readPath(r.buf[5], r.buf[6], r.buf[12]);
                u32 res = openArchive(r.buf[2], ap, a);
                ObjectPtr file;
                if (!res) res = openFile(a, p, r.buf[7], file);
                log("OpenFileDirectly", r.buf[2], p, res);
                if (res) {
                    reply(r, 1, 0, res);
                    return;
                }
                reply(r, 1, 2);
                r.buf[2] = 0x10;
                r.buf[3] = addHandle(file);
                return;
            }
            case 0x0804: {  // DeleteFile(transaction, archive, path type, size, path)
                Archive* a = archive(r, 2);
                fs::path hp;
                std::error_code ec;
                if (!a || a->romfs || !hostPath(a->root, readPath(r.buf[4], r.buf[5], r.buf[7]), hp)) {
                    reply(r, 1, 0, kInvalidPath);
                    return;
                }
                reply(r, 1, 0, fs::remove(hp, ec) ? 0 : kNotFound);
                return;
            }
            case 0x0806:    // DeleteDirectory
            case 0x0807: {  // DeleteDirectoryRecursively
                Archive* a = archive(r, 2);
                fs::path hp;
                std::error_code ec;
                if (!a || a->romfs || !hostPath(a->root, readPath(r.buf[4], r.buf[5], r.buf[7]), hp)) {
                    reply(r, 1, 0, kInvalidPath);
                    return;
                }
                if (r.command() == 0x0807) fs::remove_all(hp, ec);
                else fs::remove(hp, ec);
                reply(r, 1);
                return;
            }
            case 0x0808: {  // CreateFile(transaction, archive, path type, size, attributes, file size, path)
                Archive* a = archive(r, 2);
                fs::path hp;
                if (!a || a->romfs || !hostPath(a->root, readPath(r.buf[4], r.buf[5], r.buf[10]), hp)) {
                    reply(r, 1, 0, kInvalidPath);
                    return;
                }
                if (fs::exists(hp)) {
                    reply(r, 1, 0, kAlreadyExists);
                    return;
                }
                FILE* f = openHost(hp, "wb");
                if (!f) {
                    reply(r, 1, 0, kPathNotFound);
                    return;
                }
                const u64 size = u64(r.buf[8]) << 32 | r.buf[7];
                if (size) {
#ifdef _WIN32
                    _chsize_s(_fileno(f), s64(size));
#endif
                }
                fclose(f);
                reply(r, 1);
                return;
            }
            case 0x0809: {  // CreateDirectory(transaction, archive, path type, size, attributes, path)
                Archive* a = archive(r, 2);
                fs::path hp;
                if (!a || a->romfs || !hostPath(a->root, readPath(r.buf[4], r.buf[5], r.buf[8]), hp)) {
                    reply(r, 1, 0, kInvalidPath);
                    return;
                }
                std::error_code ec;
                if (fs::exists(hp)) {
                    reply(r, 1, 0, kDirAlreadyExists);
                    return;
                }
                fs::create_directory(hp, ec);
                reply(r, 1, 0, ec ? kPathNotFound : 0);
                return;
            }
            case 0x080B: {  // OpenDirectory(archive, path type, size, path)
                Archive* a = archive(r, 1);
                fs::path hp;
                if (!a || a->romfs || !hostPath(a->root, readPath(r.buf[3], r.buf[4], r.buf[6]), hp) || !fs::is_directory(hp)) {
                    reply(r, 1, 0, kPathNotFound);
                    return;
                }
                reply(r, 1, 2);
                r.buf[2] = 0x10;
                r.buf[3] = addHandle(std::make_shared<Session>(std::make_shared<DirectoryService>(hp)));
                return;
            }
            case 0x080C: {  // OpenArchive(id, path type, size, path) -> archive handle (u64)
                Archive a;
                const GuestPath p = readPath(r.buf[2], r.buf[3], r.buf[5]);
                const u32 res = openArchive(r.buf[1], p, a);
                logf("fs: OpenArchive 0x%X -> %08X", r.buf[1], res);
                if (res) {
                    reply(r, 1, 0, res);
                    return;
                }
                const u64 h = nextArchive++;
                archives[h] = a;
                reply(r, 3);
                r.buf[2] = u32(h), r.buf[3] = u32(h >> 32);
                return;
            }
            case 0x080D:  // ControlArchive(archive, action, ...): action 0 commits save data. Files are written at once here.
                if (r.buf[3] == 0) {
                    const Archive* a = archive(r, 1);
                    logf("fs: archive 0x%X committed", a ? a->id : 0u);
                }
                reply(r, 1);
                return;
            case 0x080E:  // CloseArchive
                archives.erase(u64(r.buf[2]) << 32 | r.buf[1]);
                reply(r, 1);
                return;
            case 0x0814: case 0x0849:  // GetSdmcArchiveResource / GetArchiveResource
                reply(r, 5);
                r.buf[2] = 0x200, r.buf[3] = 0x8000, r.buf[4] = 0x80000, r.buf[5] = 0x80000;
                return;
            case 0x0817: case 0x0818: case 0x0821:  // IsSdmcDetected, IsSdmcWritable, CardSlotIsInserted
                reply(r, 2);
                r.buf[2] = 1;
                return;
            case 0x082F:  // GetProgramLaunchInfo -> program ID, media type (2: game card)
                reply(r, 5);
                r.buf[2] = u32(g_titleId), r.buf[3] = u32(g_titleId >> 32), r.buf[4] = 2, r.buf[5] = 0;
                return;
            case 0x0845: {  // GetFormatInfo(archive id, path) -> total size, directories, files, duplicate data
                std::vector<u32> info(4, 0);
                const fs::path at = saveRoot() / "formatted";
                FILE* f = openHostPatiently(at, "rb");
                if (!f) {  // the game then formats its save data (the files in it are put aside first, see 0x084C)
                    const int err = errno;
                    if (err != ENOENT)
                        logf("fs: %s could not be read (error %d), so the game is told its save data is not formatted",
                             narrow(at.wstring()).c_str(), err);
                    reply(r, 1, 0, kNotFormatted);
                    return;
                }
                if (fread(info.data(), 4, 4, f) != 4) info.assign(4, 0);
                fclose(f);
                reply(r, 5);
                for (int k = 0; k < 4; k++) r.buf[2 + k] = info[size_t(k)];
                return;
            }
            case 0x084C: {  // FormatSaveData(archive id, path type, path size, blocks, directories, files, dir buckets, file buckets,
                            // duplicate data, path): the format info is kept for GetFormatInfo (total size in bytes)
                std::error_code ec;
                const fs::path root = saveRoot(), data = root / "data";
                fs::path keep;
                // Files already there are put aside, not deleted: the game also formats without asking when it cannot
                // read the format info (because another program holds the file, for example).
                if (fs::exists(data, ec) && !fs::is_empty(data, ec)) {
                    const time_t now = time(nullptr);
                    std::tm t{};
#ifdef _WIN32
                    localtime_s(&t, &now);
#else
                    localtime_r(&now, &t);
#endif
                    char name[64];
                    strftime(name, sizeof name, "data-before-format-%Y%m%d-%H%M%S", &t);
                    keep = root / name;
                    for (int n = 2; fs::exists(keep, ec) && n < 100; n++) keep = root / (std::string(name) + "-" + std::to_string(n));
                    fs::rename(data, keep, ec);
                    if (ec) fs::copy(data, keep, fs::copy_options::recursive, ec);  // (a file in it is open in another program)
                    if (ec) {  // nothing is deleted that is not kept somewhere else
                        logf("fs: the save files in %s could not be put aside (error %d), so the save data is not formatted",
                             narrow(data.wstring()).c_str(), ec.value());
                        reply(r, 1, 0, kPathNotFound);
                        return;
                    }
                    logf("fs: the save files from before are kept in %s", narrow(keep.wstring()).c_str());
                }
                fs::remove_all(data, ec);
                if (ec)  // (copied, not moved: a file in use stays, and the game finds it as it was)
                    logf("fs: some save files in %s could not be removed (error %d)%s%s", narrow(data.wstring()).c_str(),
                         ec.value(), keep.empty() ? "" : "; a full copy is in ", narrow(keep.wstring()).c_str());
                fs::create_directories(data, ec);
                const u32 info[4] = {r.buf[4] * 512, r.buf[5], r.buf[6], r.buf[9] & 0xFF};
                FILE* f = openHostPatiently(root / "formatted", "wb");
                if (f) {
                    fwrite(info, 4, 4, f), fclose(f);
                } else {
                    const int err = errno;
                    logf("fs: %s could not be written (error %d)", narrow((root / "formatted").wstring()).c_str(), err);
                }
                logf("fs: save data formatted (%u KB, %u directories, %u files%s)", info[0] / 1024, info[1], info[2], info[3] ? ", duplicated" : "");
                reply(r, 1);
                return;
            }
            case 0x0851: {  // CreateExtSaveData(info[4 words], ...)
                const u32 lo = r.buf[2], hi = r.buf[3];
                char b[32];
                snprintf(b, sizeof b, "%08X%08X", hi, lo);
                std::error_code ec;
                fs::create_directories(dataFolder() / "extdata" / b, ec);
                reply(r, 1);
                return;
            }
            case 0x0852: {  // DeleteExtSaveData
                char b[32];
                snprintf(b, sizeof b, "%08X%08X", r.buf[3], r.buf[2]);
                std::error_code ec;
                fs::remove_all(dataFolder() / "extdata" / b, ec);
                reply(r, 1);
                return;
            }
            case 0x0868:  // GetMediaType
                reply(r, 2);
                r.buf[2] = 2;  // game card
                return;
            default: unimplemented(r);
        }
    }

    void log(const char* what, u32 archiveId, const GuestPath& p, u32 res) {
        std::string name = p.text();
        if (p.type == 2) {
            char b[64];
            snprintf(b, sizeof b, "binary %08X %08X %08X", p.word(0), p.word(1), p.word(2));
            name = b;
        }
        logf("fs: %s archive 0x%X '%s' -> %08X", what, archiveId, name.c_str(), res);
    }
};

}  // namespace

std::shared_ptr<Service> makeFs() { return std::make_shared<Fs>(); }

}  // namespace kernel
