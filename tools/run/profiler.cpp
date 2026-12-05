#include "profiler.h"

#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <map>
#include <thread>
#include <vector>

namespace profiler {

namespace {
std::atomic<bool> g_on{false};
std::thread g_thread;
std::map<unsigned long long, unsigned> g_samples;  // by address
DWORD g_target = 0;  // the thread to sample (the one that started the profiler)

void loop() {
    const DWORD self = GetCurrentThreadId(), pid = GetCurrentProcessId();
    while (g_on) {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        THREADENTRY32 te{};
        te.dwSize = sizeof te;
        if (snap != INVALID_HANDLE_VALUE && Thread32First(snap, &te)) {
            do {
                if (te.th32OwnerProcessID != pid || te.th32ThreadID == self || te.th32ThreadID != g_target) continue;
                HANDLE t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, te.th32ThreadID);
                if (!t) continue;
                if (SuspendThread(t) != (DWORD)-1) {
                    CONTEXT c{};
                    c.ContextFlags = CONTEXT_CONTROL;
                    if (GetThreadContext(t, &c)) g_samples[c.Rip]++;
                    ResumeThread(t);
                }
                CloseHandle(t);
            } while (Thread32Next(snap, &te));
        }
        if (snap != INVALID_HANDLE_VALUE) CloseHandle(snap);
        Sleep(1);
    }
}
}  // namespace

void start() {
    g_target = GetCurrentThreadId();
    g_on = true;
    g_thread = std::thread(loop);
}

void stop(const fs::path& file) {
    g_on = false;
    if (g_thread.joinable()) g_thread.join();
    // Every address as an offset in its module: the game's code runs in the game module, not in the program.
    std::map<std::pair<std::string, unsigned long long>, unsigned> where;
    for (auto& [a, n] : g_samples) {
        HMODULE m = nullptr;
        wchar_t path[MAX_PATH];
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(a), &m) &&
            GetModuleFileNameW(m, path, MAX_PATH))
            where[{narrow(fs::path(path).filename().wstring()), a - (unsigned long long)m}] += n;
        else
            where[{"?", a}] += n;
    }
    std::vector<std::pair<std::pair<std::string, unsigned long long>, unsigned>> v(where.begin(), where.end());
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
    if (FILE* f = _wfopen(file.c_str(), L"w")) {
        for (auto& [w, n] : v) fprintf(f, "%u %llx %s\n", n, w.second, w.first.c_str());
        fclose(f);
    }
}

}  // namespace profiler
