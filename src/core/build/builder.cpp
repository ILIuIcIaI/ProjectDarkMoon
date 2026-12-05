#include "core/build/builder.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <string_view>
#include <vector>

#include "analyze.h"
#include "codegen.h"
#include "core/arm/engine.h"
#include "core/arm/kit.h"
#include "core/arm/module.h"
#include "core/patches.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace build {

std::string Progress::text() const {
    switch (stage.load()) {
        case Stage::Starting: return "Checking the game's code";
        case Stage::Waiting: return "Waiting for another copy of the program, which is building it";
        case Stage::Finding:
        case Stage::Writing: return "Translating the game's code";
        case Stage::Compiling: return "Compiling the Rom (" + std::to_string(done.load()) + " of " + std::to_string(total.load()) + ")";
        case Stage::Linking: return "Linking";
        case Stage::Done: return "Done";
    }
    return {};
}

#ifdef _WIN32

namespace {

// Measured on the European version: the compiler needs up to 295 MB for one generated file (peak working set). Each
// job gets that and some room besides, so a PC with little free memory compiles fewer files at once.
constexpr u64 kMemoryPerJob = 400ull << 20;
// The generated code, the objects and the module (210, 95 and 66 MB for the European version).
constexpr u64 kDiskNeeded = 500ull << 20;

std::string show(fs::path p) { return narrow(p.make_preferred().wstring()); }

// From MAX_PATH - 12 characters on (CreateDirectoryW keeps that room for a file name) Windows takes a path only in its
// extended-length form, \\?\C:\... or \\?\UNC\server\share\..., unless long paths are switched on in Windows (on most PCs
// they are not). That form goes to the file system as it is, so it must be absolute, with backslashes only and without
// . or .. parts. libc++'s std::filesystem hands paths to the W functions unchanged, so it takes the form as well (but its
// lexically_normal misreads it). Shorter paths stay as they are. room: for a folder that other code appends names to.
fs::path longPath(const fs::path& p, size_t room = 0) {
    std::wstring s = p.wstring();
    if (s.rfind(L"\\\\?\\", 0) == 0) {
        std::replace(s.begin(), s.end(), L'/', L'\\');
        return s;
    }
    std::error_code ec;
    s = fs::absolute(p, ec).lexically_normal().wstring();  // (written with backslashes)
    if (ec || s.size() + room < MAX_PATH - 12) return p;
    return s.rfind(L"\\\\", 0) == 0 ? L"\\\\?\\UNC\\" + s.substr(2) : L"\\\\?\\" + s;
}

// The room for the names in a folder handed to other code (the recompiler, remove_all): what a build leaves lies at most
// about 50 characters below the build folder (a temporary file of the linker's).
constexpr size_t kRoom = 64;

double since(std::chrono::steady_clock::time_point t) { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count(); }

bool readFile(const fs::path& p, std::vector<u8>& data) {
    FILE* f = _wfopen(longPath(p).c_str(), L"rb");
    if (!f) return false;
    data.clear();
    u8 buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) data.insert(data.end(), buf, buf + n);
    const bool ok = !ferror(f);
    fclose(f);
    return ok;
}

bool writeText(const fs::path& p, const std::string& s) {
    FILE* f = _wfopen(longPath(p).c_str(), L"wb");
    if (!f) return false;
    const bool ok = fwrite(s.data(), 1, s.size(), f) == s.size();
    return fclose(f) == 0 && ok;
}

u64 fnv64(u64 h, const void* p, size_t n) {
    for (size_t i = 0; i < n; i++) h = (h ^ static_cast<const u8*>(p)[i]) * 1099511628211ull;
    return h;
}

std::string hex16(u64 v) {
    char b[20];
    snprintf(b, sizeof b, "%016llX", (unsigned long long)v);
    return b;
}

// Virus scanners, indexers and sync tools open new files for a moment: what fails because of that is tried again for a
// few seconds. f returns false with the Windows error set.
template <typename F> bool retried(F f) {
    for (int tries = 1;; tries++) {
        if (f()) return true;
        const DWORD e = GetLastError();
        if (tries == 50 || (e != ERROR_SHARING_VIOLATION && e != ERROR_ACCESS_DENIED && e != ERROR_LOCK_VIOLATION)) return false;
        Sleep(100);
    }
}

// Writes the file's data from Windows' cache to the disk, so after a power cut it is complete, not zeros.
bool flushToDisk(const fs::path& p) {
    const fs::path file = longPath(p);
    HANDLE h = INVALID_HANDLE_VALUE;
    if (!retried([&] {
            h = CreateFileW(file.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            return h != INVALID_HANDLE_VALUE;
        }))
        return false;
    const bool ok = FlushFileBuffers(h);
    CloseHandle(h);
    return ok;
}

// The module loads, was made from this game (id) and was compiled with this program's kit. (It is loaded under its plain
// path, as the program loads it to run the game: see tooLong.)
bool moduleFits(const fs::path& path, u64 id) {
    std::error_code ec;
    if (!fs::exists(longPath(path), ec)) return false;
    const HMODULE m = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!m) return false;
    const auto info = reinterpret_cast<arm::ModuleInfoFn>(reinterpret_cast<void*>(GetProcAddress(m, "gm_module_info")));
    const arm::ModuleInfo* i = info ? info() : nullptr;
    const bool fits = i && i->abi == arm::kModuleAbi && i->kitHash == arm::kit().hash && i->madeFrom == id && i->count > 0;
    FreeLibrary(m);
    return fits;
}

bool hasCompiler(const fs::path& d) {
    std::error_code ec;
    return fs::exists(longPath(d / "bin" / "clang++.exe"), ec);
}

// The newest llvm-mingw-* folder in dir that holds a compiler, also one level deeper: Windows' "Extract All" puts the
// zip's own top folder into a folder of the same name.
fs::path newestLlvmMingw(const fs::path& dir) {
    fs::path newest;
    std::error_code ec;
    for (auto& e : fs::directory_iterator(longPath(dir), ec)) {
        if (e.path().filename().wstring().rfind(L"llvm-mingw-", 0) != 0) continue;
        fs::path p = dir / e.path().filename();
        if (!hasCompiler(p)) p /= p.filename();
        if (hasCompiler(p) && p > newest) newest = p;
    }
    return newest;
}

// The compiler: toolchain/ beside the program (as released with it); an llvm-mingw-* the player unpacked beside the
// program or into toolchain/; for development the newest llvm-mingw-* in _toolchain beside the program or one folder
// up; then the folder GM_TOOLCHAIN names.
fs::path findToolchain() {
    const fs::path exe = exeDir();
    if (hasCompiler(exe / "toolchain")) return exe / "toolchain";
    for (const fs::path& dir : {exe, exe / "toolchain", exe / "_toolchain", exe.parent_path() / "_toolchain"})
        if (fs::path found = newestLlvmMingw(dir); !found.empty()) return found;
    if (const wchar_t* env = _wgetenv(L"GM_TOOLCHAIN"); env && *env && hasCompiler(env)) return env;
    return {};
}

// The compilers' environment: the program's own without the variables that make clang or lld read other headers,
// libraries or options than the toolchain's (a PC with another compiler installed may set them), or write extra files.
// Every path the build needs is given on the command line.
const std::wstring& compilerEnvironment() {
    static const std::wstring block = [] {
        static const wchar_t* const kDrop[] = {
            L"CPATH", L"C_INCLUDE_PATH", L"CPLUS_INCLUDE_PATH", L"OBJC_INCLUDE_PATH", L"OBJCPLUS_INCLUDE_PATH",
            L"LIBRARY_PATH", L"COMPILER_PATH", L"GCC_EXEC_PREFIX", L"CCC_OVERRIDE_OPTIONS", L"INCLUDE", L"LIB", L"LIBPATH",
            L"CL", L"_CL_", L"LINK", L"_LINK_", L"LLD_REPRODUCE", L"CC_PRINT_OPTIONS", L"CC_PRINT_OPTIONS_FILE",
            L"CC_PRINT_HEADERS", L"CC_PRINT_HEADERS_FILE", L"CC_LOG_DIAGNOSTICS", L"CC_LOG_DIAGNOSTICS_FILE",
            L"CC_PRINT_PROC_STAT", L"CC_PRINT_PROC_STAT_FILE", L"CC_PRINT_INTERNAL_STAT"};
        std::wstring out;
        if (wchar_t* env = GetEnvironmentStringsW()) {
            for (const wchar_t* p = env; *p; p += wcslen(p) + 1) {
                const std::wstring_view entry(p);
                const std::wstring_view name = entry.substr(0, entry.find(L'=', 1));  // "=C:=C:\..." entries start with '='
                const bool drop = std::any_of(std::begin(kDrop), std::end(kDrop), [&](const wchar_t* d) {
                    return wcslen(d) == name.size() && _wcsnicmp(d, name.data(), name.size()) == 0;
                });
                if (!drop) out.append(entry).push_back(L'\0');
            }
            FreeEnvironmentStringsW(env);
        }
        out.push_back(L'\0');  // the block ends with an empty entry (c_str() adds the last zero)
        return out;
    }();
    return block;
}

// The parts of the compiler in t that the build uses, relative to t, or none when there is no bin/clang-<version>.exe
// (or bin cannot be listed: ec says so):
// clang-<version>.exe (clang++.exe only starts it), the DLLs it and the linker load, their settings, the headers and the
// libraries.
std::vector<std::wstring> compilerParts(const fs::path& t, std::error_code& ec) {
    std::wstring version;
    for (auto& e : fs::directory_iterator(longPath(t / "bin"), ec)) {
        const std::wstring n = e.path().filename().wstring();
        if (n.size() > 10 && n.rfind(L"clang-", 0) == 0 && n.compare(n.size() - 4, 4, L".exe") == 0 &&
            std::all_of(n.begin() + 6, n.end() - 4, [](wchar_t c) { return c >= L'0' && c <= L'9'; }))
            version = n.substr(6, n.size() - 10);
    }
    if (version.empty()) return {};
    return {L"bin/clang-" + version + L".exe", L"bin/clang++.exe", L"bin/ld.lld.exe", L"bin/libLLVM-" + version + L".dll",
            L"bin/libclang-cpp.dll", L"bin/libc++.dll", L"bin/libunwind.dll", L"bin/x86_64-w64-windows-gnu.cfg", L"bin/mingw32-common.cfg",
            L"include/c++/v1/atomic", L"include/stdlib.h", L"lib/clang/" + version + L"/include/stddef.h",
            L"lib/clang/" + version + L"/lib/windows/libclang_rt.builtins-x86_64.a", L"x86_64-w64-mingw32/lib/dllcrt2.o",
            L"x86_64-w64-mingw32/lib/libc++.a", L"x86_64-w64-mingw32/lib/libmsvcrt.a"};  // (-lmsvcrt: the UCRT here)
}

// The first part of the compiler in t that is missing, or "": a file a virus scanner took away or an unzip skipped would
// otherwise only show once the compilers fail to start. (A part that cannot be looked at may be there: it is not named.)
std::string missingPart(const fs::path& t) {
    std::error_code ec;
    const std::vector<std::wstring> parts = compilerParts(t, ec);
    if (parts.empty()) return ec ? std::string() : std::string("bin/clang-<version>.exe");
    for (const std::wstring& p : parts)
        if (!fs::exists(longPath(t / p), ec) && !ec) return narrow(p);
    return {};
}

// What needs paths below MAX_PATH characters, whatever the program does with its own: Windows starts the compiler's
// programs and loads their DLLs only from such paths (and clang reads its own path into MAX_PATH characters to find its
// files); the compiler's working folder, the build folder, can have MAX_PATH - 2 characters at most (with the backslash
// Windows adds); and the program loads the game module under its plain path (core/arm/engine.cpp). The error when one is
// longer, else "".
std::string tooLong(const fs::path& toolchain, const fs::path& dir, const fs::path& module) {
    fs::path folder;  // the one to move
    std::error_code ec;
    for (const std::wstring& p : compilerParts(toolchain, ec))
        if ((p.ends_with(L".exe") || p.ends_with(L".dll")) && (toolchain / p).wstring().size() >= MAX_PATH) folder = toolchain;
    if (dir.wstring().size() > MAX_PATH - 2 || module.wstring().size() >= MAX_PATH) folder = module.parent_path();
    if (folder.empty()) return {};
    const std::wstring exe = exeDir().wstring(), f = folder.wstring();
    if (f.compare(0, exe.size(), exe) == 0 && (f.size() == exe.size() || f[exe.size()] == L'\\'))
        return "The program's folder path is too long (" + std::to_string(exe.size()) +
               " characters). Move the program into a shorter folder, such as C:\\Games\\ProjectDarkMoon.";
    return "The folder path " + show(folder) + " is too long (" + std::to_string(f.size()) + " characters). Move it into a shorter folder.";
}

// How many files are compiled at once: one per logical processor, as far as the free memory goes; GM_BUILD_JOBS
// overrides.
// The logical processors the program (and so the compiler it starts) may run on.
u32 processorCount() {
    u32 n = std::max<DWORD>(1, GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
    DWORD_PTR process = 0, system = 0;
    if (GetProcessAffinityMask(GetCurrentProcess(), &process, &system) && process) n = std::min<u32>(n, u32(std::popcount(u64(process))));
    return n;
}

u32 jobCount() {
    if (const char* e = getenv("GM_BUILD_JOBS"); e && atoi(e) > 0) return u32(atoi(e));
    const u64 cores = processorCount();
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof ms;
    const u64 free = GlobalMemoryStatusEx(&ms) ? ms.ullAvailPhys : kMemoryPerJob;
    return u32(std::clamp<u64>(free / kMemoryPerJob, 1, cores));
}

// The compiler's processes: below normal priority, without console windows, all in one job object, which ends them
// when the build is cancelled or the program ends (also when it is killed).
class Processes {
  public:
    Processes() {
        job_ = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
        li.BasicLimitInformation.LimitFlags =
            JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_PRIORITY_CLASS | JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
        li.BasicLimitInformation.PriorityClass = BELOW_NORMAL_PRIORITY_CLASS;
        if (job_ && !SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &li, sizeof li)) {
            CloseHandle(job_);
            job_ = nullptr;
        }
    }
    ~Processes() {
        if (job_) CloseHandle(job_);
    }
    bool ok() const { return job_ != nullptr; }

    // Starts exe in folder dir with these arguments, its output going to the file out. Returns the process.
    HANDLE start(const fs::path& exe, const std::string& args, const fs::path& dir, const fs::path& out, std::string& error) {
        SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
        HANDLE in = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
        HANDLE log = CreateFileW(longPath(out).c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        HANDLE process = nullptr;
        DWORD why = 0;
        if (in != INVALID_HANDLE_VALUE && log != INVALID_HANDLE_VALUE) {
            // Only these two handles are inherited (compilers started at the same time must not keep each other's
            // output files open), and the process starts inside the job.
            HANDLE inherit[2] = {in, log};
            SIZE_T size = 0;
            InitializeProcThreadAttributeList(nullptr, 2, 0, &size);
            std::vector<u8> buf(size);
            const auto attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(buf.data());
            if (!InitializeProcThreadAttributeList(attrs, 2, 0, &size)) {
                why = GetLastError();
            } else {
                STARTUPINFOEXW si{};
                si.StartupInfo.cb = sizeof si;
                si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
                si.StartupInfo.hStdInput = in;
                si.StartupInfo.hStdOutput = si.StartupInfo.hStdError = log;
                si.lpAttributeList = attrs;
                std::wstring cmd = L"\"" + exe.wstring() + L"\" " + widen(args);
                PROCESS_INFORMATION pi{};
                // The compilers inherit an error mode without Windows' message boxes: a DLL of theirs that is missing
                // or a crash then ends them with an exit code instead of a box that waits for a click.
                const UINT mode = GetErrorMode();
                SetErrorMode(mode | SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
                const bool started =
                    UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof inherit, nullptr, nullptr) &&
                    UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &job_, sizeof job_, nullptr, nullptr) &&
                    CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                                   CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS | EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT,
                                   const_cast<wchar_t*>(compilerEnvironment().c_str()), dir.c_str(), &si.StartupInfo, &pi);
                if (!started) why = GetLastError();
                SetErrorMode(mode);
                if (started) {
                    CloseHandle(pi.hThread);
                    process = pi.hProcess;
                }
                DeleteProcThreadAttributeList(attrs);
            }
        }
        if (!process)
            error = log == INVALID_HANDLE_VALUE ? "Could not write " + show(out) + "."
                                                : "Could not start the compiler " + show(exe) + " (Windows error " + std::to_string(why) + ").";
        if (in != INVALID_HANDLE_VALUE) CloseHandle(in);
        if (log != INVALID_HANDLE_VALUE) CloseHandle(log);
        return process;
    }

    void endAll() { TerminateJobObject(job_, 1); }

    // The most memory (committed) one process and all of them together have used so far.
    void peaks(u64& one, u64& all) const {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION q{};
        if (QueryInformationJobObject(job_, JobObjectExtendedLimitInformation, &q, sizeof q, nullptr))
            one = q.PeakProcessMemoryUsed, all = q.PeakJobMemoryUsed;
    }

  private:
    HANDLE job_ = nullptr;
};

// The lock file of a build (see lockBuild), or nullptr while another copy of the program holds it.
HANDLE tryLock(const fs::path& path) {
    const HANDLE h =
        CreateFileW(longPath(path).c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    return h == INVALID_HANDLE_VALUE ? nullptr : h;
}

// Another copy of the program building the same module holds this file open. It is deleted when its handle is closed,
// so it goes away with the build, also when the program is killed.
HANDLE lockBuild(const fs::path& path, Progress& progress, const std::atomic<bool>& cancel, std::string& error) {
    for (int denied = 0;;) {
        if (const HANDLE h = tryLock(path)) return h;
        // (Access is denied for a moment while the other copy's file is being deleted.)
        const DWORD e = GetLastError();
        if (e != ERROR_SHARING_VIOLATION && !(e == ERROR_ACCESS_DENIED && ++denied < 40)) {
            error = "Could not create " + show(path) + " (Windows error " + std::to_string(e) + ").";
            return nullptr;
        }
        progress.stage = Stage::Waiting;
        if (cancel) {
            error = "Cancelled.";
            return nullptr;
        }
        Sleep(250);
    }
}

// Removes the build folder of a module that is built, unless GM_KEEP_GEN=1 (to look at the generated code). Only with the
// lock held: another copy of the program may be building in it. What cannot be removed now (a file a virus scanner holds,
// say) goes the next time the module is found built.
void removeBuildFolder(const fs::path& dir) {
    const char* keep = getenv("GM_KEEP_GEN");
    std::error_code ec;
    if ((keep && !strcmp(keep, "1")) || !fs::exists(longPath(dir), ec)) return;
    fs::remove_all(longPath(dir, kRoom), ec);
    if (ec) logf("build: %s could not be removed yet (error %d)", show(dir).c_str(), ec.value());
}

// Once the game's module is built, every build folder in recompDir is left over: its own, and those of other ids (a
// program with another patch table gives the game another id). Each goes when its lock can be taken, so not while a
// copy of the program builds in it.
void removeBuildFolders(const fs::path& recompDir) {
    std::error_code ec;
    std::vector<fs::path> dirs;
    for (auto& e : fs::directory_iterator(longPath(recompDir), ec)) {
        const std::wstring n = e.path().filename().wstring();
        if (n.size() == 22 && n.rfind(L"build-", 0) == 0 &&
            std::all_of(n.begin() + 6, n.end(), [](wchar_t c) { return (c >= L'0' && c <= L'9') || (c >= L'A' && c <= L'F'); }) && e.is_directory(ec))
            dirs.push_back(recompDir / n);
    }
    for (const fs::path& d : dirs)
        if (const HANDLE h = tryLock(d.wstring() + L".lock")) {
            removeBuildFolder(d);
            CloseHandle(h);
        }
}

// The compiler's exit code in words where it is one of Windows' own: the compiler could not start or crashed (and wrote
// nothing).
std::string exitText(DWORD code) {
    const char* why = code == 0xC0000135                         ? "the compiler could not start, a DLL it needs is missing"
                      : code == 0xC000007B || code == 0xC000012F ? "the compiler could not start, one of its files is damaged"
                      : code == 0xC0000139                       ? "the compiler could not start, one of its DLLs is of another version"
                      : code == 0xC0000142                       ? "the compiler could not start"
                      : code == 0xC0000017 || code == 0xC000012D ? "the PC ran out of memory"
                      : code >= 0xC0000000                       ? "the compiler crashed"
                                                                 : nullptr;
    char b[128];
    if (why) snprintf(b, sizeof b, "%s (exit code 0x%08lX)", why, code);
    else snprintf(b, sizeof b, "exit code %lu", code);
    return b;
}

// Logs the start of the compiler's output (kept in the file) after a failure and returns the line that says what went
// wrong: the first error (clang starts with "In file included from" lines), else the first line.
std::string reportOutput(const std::string& what, const fs::path& file, DWORD code) {
    std::vector<u8> v;
    readFile(file, v);
    const std::string out(v.begin(), v.end());
    logf("build: the compiler's output for %s (%s, in %s):", what.c_str(), exitText(code).c_str(), show(file).c_str());
    std::string first, error;
    for (size_t at = 0, lines = 0; at < out.size(); lines++) {
        const size_t end = std::min(out.find('\n', at), out.size());
        std::string line = out.substr(at, end - at);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (lines < 30) logf("  %s", line.c_str());
        if (first.empty()) first = line;
        if (error.empty() && line.find("error:") != std::string::npos) error = line;
        at = end + 1;
    }
    return !error.empty() ? error : !first.empty() ? first : exitText(code) + ".";  // (the compiler's own lines as they are)
}

// Writes the kit's files into dir as arm::writeKit does, but through longPath: their names are written with '/', which
// is no separator in the extended-length form.
bool writeKitFiles(const fs::path& dir, std::string& error) {
    for (const arm::KitFile& f : arm::kit().files) {
        const fs::path p = dir / f.name;
        std::error_code ec;
        fs::create_directories(longPath(p.parent_path()), ec);
        if (!writeText(p, std::string(reinterpret_cast<const char*>(f.data), f.size))) {
            error = "Could not write " + show(p) + ".";
            return false;
        }
    }
    return true;
}

// One generated file (or module.cpp) to compile; the paths are relative to the build folder.
struct Unit {
    std::string source, object, args;
    u64 stamp = 0;  // of the arguments and the source: the object is up to date when its .stamp file holds it
    std::string stampFile() const { return object.substr(0, object.size() - 2) + ".stamp"; }
    std::string outputFile() const { return object.substr(0, object.size() - 2) + ".txt"; }
};

}  // namespace

bool upToDate(const fs::path& game) {
    std::vector<u8> code;
    if (!readFile(game / "code.bin", code) || code.empty()) return false;
    const u64 id = arm::codeFileHash(code.data(), code.size()) ^ patches::tableId();
    return moduleFits(arm::recompFolder(game) / arm::moduleFileName(id), id);
}

bool build(const fs::path& game, Progress& progress, const std::atomic<bool>& cancel, std::string& error) {
    const auto started = std::chrono::steady_clock::now();
    progress.stage = Stage::Starting;
    recomp::Image image;
    if (!image.load(longPath(game / "code.bin"), longPath(game / "exheader.bin"), error)) return false;
    const u64 id = image.codeHash ^ patches::tableId();
    const std::string name = arm::moduleFileName(id);
    const fs::path recompDir = arm::recompFolder(game), module = recompDir / name, dir = recompDir / ("build-" + hex16(id));
    const fs::path lockFile = recompDir / ("build-" + hex16(id) + ".lock");
    std::error_code ec;
    if (moduleFits(module, id)) {
        removeBuildFolders(recompDir);  // (what an earlier build could not remove)
        progress.stage = Stage::Done;
        return true;
    }
    fs::create_directories(longPath(recompDir), ec);
    const HANDLE lock = lockBuild(lockFile, progress, cancel, error);
    if (!lock) return false;
    const struct Unlock {
        HANDLE h;
        ~Unlock() { CloseHandle(h); }
    } unlock{lock};
    if (moduleFits(module, id)) {  // (the other copy has built it)
        removeBuildFolder(dir);
        progress.stage = Stage::Done;
        return true;
    }
    const fs::path toolchain = findToolchain();
    if (toolchain.empty()) {
        error = "The compiler is missing. Put the folder \"toolchain\" from ProjectDarkMoon-1.0.0-windows-x64.zip "
                "beside the program, or unpack llvm-mingw-20261020-ucrt-x86_64.zip (from github.com/mstorsjo/llvm-mingw/releases) into the "
                "program's folder, so that the folder llvm-mingw-20261020-ucrt-x86_64 lies next to ProjectDarkMoon.exe.";
        return false;
    }
    if (const std::string part = missingPart(toolchain); !part.empty()) {
        error = "The compiler in " + show(toolchain) + " is incomplete: " + part + " is missing.";
        return false;
    }
    if (const std::string why = tooLong(toolchain, dir, module); !why.empty()) {
        error = why;
        return false;
    }
    ULARGE_INTEGER freeBytes{};
    if (GetDiskFreeSpaceExW(longPath(recompDir).c_str(), &freeBytes, nullptr, nullptr) && freeBytes.QuadPart < kDiskNeeded) {
        error = "Not enough free disk space for building the game's code (about " + std::to_string(kDiskNeeded >> 20) + " MB are needed in " +
                show(recompDir) + ").";
        return false;
    }
    Processes processes;
    if (!processes.ok()) {
        error = "Could not create a job object for the compiler (Windows error " + std::to_string(GetLastError()) + ").";
        return false;
    }
    logf("build: building %s in %s with the compiler in %s", name.c_str(), show(dir).c_str(), show(toolchain).c_str());

    // The recompiler writes the C++ code; the kit is what it is compiled with.
    progress.stage = Stage::Finding;
    auto t = std::chrono::steady_clock::now();
    recomp::Analysis analysis;
    analysis.knownEntries = recomp::foundEntries(longPath(recompDir, kRoom), image.codeHash);
    analysis.run(image);
    if (cancel) {
        error = "Cancelled.";
        return false;
    }
    progress.stage = Stage::Writing;
    recomp::CodegenStats st;
    if (!recomp::generate(image, analysis, longPath(dir / "gen", kRoom), st, error) || !writeKitFiles(dir / "kit", error)) return false;
    fs::create_directories(longPath(dir / "obj"), ec);
    logf("build: %u functions (%zu entries found while running, %u used), %u instructions in %u files (%.1f s)", st.functions,
         analysis.knownEntries.size(), analysis.knownEntriesUsed, st.instructions, st.files, since(t));

    // Every file is compiled in the build folder with names relative to it, so the folder's own name (spaces,
    // characters outside the ANSI code page) never reaches the compiler's command line.
    const arm::Kit& kit = arm::kit();
    char hashFlag[48];
    snprintf(hashFlag, sizeof hashFlag, " -DGM_KIT_HASH=0x%08Xu -Ikit", kit.hash);
    std::vector<std::string> sources;
    for (auto& e : fs::directory_iterator(longPath(dir / "gen"), ec))
        if (e.path().extension() == ".cpp") sources.push_back("gen/" + narrow(e.path().filename().wstring()));
    std::sort(sources.begin(), sources.end());
    sources.push_back("kit/core/arm/module.cpp");
    std::vector<Unit> units;
    std::vector<size_t> todo;
    for (const std::string& s : sources) {
        Unit u;
        u.source = s;
        u.object = "obj/" + s.substr(s.rfind('/') + 1, s.rfind('.') - s.rfind('/') - 1) + ".o";
        u.args = kit.flags + std::string(hashFlag) + " -c " + s + " -o " + u.object;
        std::vector<u8> text;
        if (!readFile(dir / s, text)) {
            error = "Could not read " + show(dir / s) + ".";
            return false;
        }
        u.stamp = fnv64(fnv64(1469598103934665603ull, u.args.c_str(), u.args.size() + 1), text.data(), text.size());
        std::vector<u8> stamp;
        if (!(readFile(dir / u.stampFile(), stamp) && std::string(stamp.begin(), stamp.end()) == hex16(u.stamp) &&
              fs::exists(longPath(dir / u.object), ec)))
            todo.push_back(units.size());
        units.push_back(u);
    }
    const u32 jobs = u32(std::min<size_t>({jobCount(), std::max<size_t>(todo.size(), 1), MAXIMUM_WAIT_OBJECTS}));
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof ms;
    GlobalMemoryStatusEx(&ms);
    logf("build: compiling %zu of %zu files, %u at once (%u logical processors, %.1f GB of memory free)", todo.size(), units.size(), jobs,
         processorCount(), double(ms.ullAvailPhys) / double(1ull << 30));
    t = std::chrono::steady_clock::now();
    progress.total = u32(units.size());
    progress.done = u32(units.size() - todo.size());
    progress.stage = Stage::Compiling;
    const fs::path clang = toolchain / "bin" / "clang++.exe";
    std::vector<std::pair<HANDLE, size_t>> running;  // process, unit
    std::string failure;
    for (size_t next = 0; next < todo.size() || !running.empty();) {
        while (failure.empty() && !cancel && running.size() < jobs && next < todo.size()) {
            const Unit& u = units[todo[next++]];
            fs::remove(longPath(dir / u.stampFile()), ec);
            const HANDLE h = processes.start(clang, u.args, dir, dir / u.outputFile(), failure);
            if (h) running.push_back({h, size_t(&u - units.data())});
        }
        if (running.empty()) break;
        if (cancel) {
            processes.endAll();
            for (auto& r : running) WaitForSingleObject(r.first, 10000), CloseHandle(r.first);
            error = "Cancelled.";
            return false;
        }
        HANDLE handles[MAXIMUM_WAIT_OBJECTS];
        for (size_t i = 0; i < running.size(); i++) handles[i] = running[i].first;
        const DWORD w = WaitForMultipleObjects(DWORD(running.size()), handles, FALSE, 100);
        if (w < WAIT_OBJECT_0 || w >= WAIT_OBJECT_0 + running.size()) continue;
        const auto [h, k] = running[w - WAIT_OBJECT_0];
        running.erase(running.begin() + (w - WAIT_OBJECT_0));
        DWORD code = 1;
        GetExitCodeProcess(h, &code);
        CloseHandle(h);
        const Unit& u = units[k];
        if (code != 0) {
            if (failure.empty() && !cancel) failure = "Could not compile " + u.source + ": " + reportOutput(u.source, dir / u.outputFile(), code);
            continue;
        }
        // The stamp is written once the object is on the disk, so after a power cut no stamp vouches for an object that
        // came out as zeros. (An object that cannot be flushed gets none: it is compiled again after an interruption.)
        if (flushToDisk(dir / u.object) && !writeText(dir / u.stampFile(), hex16(u.stamp))) {
            if (failure.empty()) failure = "Could not write " + show(dir / u.stampFile()) + ".";
            continue;
        }
        fs::remove(longPath(dir / u.outputFile()), ec);
        progress.done++;
    }
    if (cancel) {
        error = "Cancelled.";
        return false;
    }
    if (!failure.empty()) {
        error = failure;
        return false;
    }
    u64 peakOne = 0, peakAll = 0;
    processes.peaks(peakOne, peakAll);
    if (!todo.empty())
        logf("build: compiled in %.1f s; the compiler used up to %.0f MB in one process, %.0f MB in all at once", since(t), double(peakOne) / 1048576.0,
             double(peakAll) / 1048576.0);

    // Linked under another name first, so a module under the real name is always complete.
    progress.stage = Stage::Linking;
    t = std::chrono::steady_clock::now();
    const std::string tmp = name + ".tmp";
    std::string args = "-shared -static -o " + tmp;
    for (const Unit& u : units) args += " " + u.object;
    const HANDLE link = processes.start(clang, args, dir, dir / "link.txt", error);
    if (!link) return false;
    while (WaitForSingleObject(link, 100) == WAIT_TIMEOUT)
        if (cancel) {
            processes.endAll();
            WaitForSingleObject(link, 10000);
            CloseHandle(link);
            error = "Cancelled.";
            return false;
        }
    DWORD code = 1;
    GetExitCodeProcess(link, &code);
    CloseHandle(link);
    if (code != 0) {
        // The objects may be what is wrong (one a crash left damaged, say): the next build compiles every file again.
        for (const Unit& u : units) fs::remove(longPath(dir / u.stampFile()), ec);
        error = "Could not link the game module: " + reportOutput("the link", dir / "link.txt", code);
        return false;
    }
    // On the disk before it gets the real name, so a module under that name is complete also after a power cut.
    if (!flushToDisk(dir / tmp)) {
        error = "Could not write " + show(dir / tmp) + " (Windows error " + std::to_string(GetLastError()) + ").";
        return false;
    }
    const fs::path from = longPath(dir / tmp), to = longPath(module);
    if (!retried([&] { return MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0; })) {
        error = "Could not write " + show(module) + " (Windows error " + std::to_string(GetLastError()) + ").";
        return false;
    }
    if (!moduleFits(module, id)) {
        error = "The new game module " + name + " does not load.";
        return false;
    }
    logf("build: linked in %.1f s (%.1f MB)", since(t), double(fs::file_size(longPath(module), ec)) / 1048576.0);

    // Modules of this game built with older kits go (unless another copy of the program has one loaded), and so do the
    // build folders, unless GM_KEEP_GEN=1.
    const std::wstring prefix = widen("game-" + hex16(id) + "-");
    std::vector<fs::path> old;
    for (auto& e : fs::directory_iterator(longPath(recompDir), ec)) {
        const std::wstring n = e.path().filename().wstring();
        if (e.path().extension() == ".dll" && n != module.filename().wstring() && n.rfind(prefix, 0) == 0) old.push_back(recompDir / n);
    }
    for (const auto& p : old)
        if (fs::remove(longPath(p), ec)) logf("build: %s (an older kit) deleted", show(p.filename()).c_str());
    removeBuildFolder(dir);
    removeBuildFolders(recompDir);  // (the other ids'; this one's lock is held here)
    progress.stage = Stage::Done;
    logf("build: %s built in %.1f s", name.c_str(), since(started));
    return true;
}

#else

bool upToDate(const fs::path&) { return false; }

bool build(const fs::path&, Progress&, const std::atomic<bool>&, std::string& error) {
    error = "Game modules are only built on Windows.";
    return false;
}

#endif

}  // namespace build
