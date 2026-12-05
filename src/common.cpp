#include "common.h"

#include <mutex>

#ifdef _WIN32
#include <windows.h>
#endif

void (*g_logSink)(const char* line);

static std::mutex g_logMutex;
static FILE* g_log = nullptr;

void logf(const char* fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    std::lock_guard lock(g_logMutex);
    if (!g_log) {
#ifdef _WIN32
        g_log = _wfopen((userDir() / "projectdarkmoon.log").c_str(), L"w");
#else
        g_log = fopen((userDir() / "projectdarkmoon.log").c_str(), "w");
#endif
    }
    // A misbehaving game can log in a tight loop, so the file is capped.
    static size_t written = 0;
    constexpr size_t kMaxLog = 32 * 1024 * 1024;
    if (g_log && written < kMaxLog) {
        written += fprintf(g_log, "%s\n", buf);
        fflush(g_log);
        if (written >= kMaxLog) fputs("[log limit reached]\n", g_log);
    }
#ifdef _WIN32
    OutputDebugStringA(buf);
    OutputDebugStringA("\n");
#endif
    if (g_logSink) g_logSink(buf);
}

std::wstring widen(const std::string& s) {
    std::wstring w;
#ifdef _WIN32
    if (s.empty()) return w;
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    w.resize(n);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
#else
    for (unsigned char c : s) w += wchar_t(c);
#endif
    return w;
}

std::string narrow(const std::wstring& s) {
    std::string r;
#ifdef _WIN32
    if (s.empty()) return r;
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    r.resize(n);
    WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), r.data(), n, nullptr, nullptr);
#else
    for (wchar_t c : s) r += char(c);
#endif
    return r;
}

std::string hex(const u8* data, size_t size) {
    static const char* d = "0123456789ABCDEF";
    std::string s;
    for (size_t i = 0; i < size; i++) {
        s += d[data[i] >> 4];
        s += d[data[i] & 15];
    }
    return s;
}

fs::path exeDir() {
#ifdef _WIN32
    wchar_t p[MAX_PATH * 4];
    GetModuleFileNameW(nullptr, p, sizeof p / sizeof *p);
    return fs::path(p).parent_path();
#else
    return fs::current_path();
#endif
}

fs::path userDir() {
    fs::path d = exeDir() / "userdata";
    std::error_code ec;
    fs::create_directories(d, ec);
    return d;
}
