// Program entry and the main window: a menu bar in the style of the classic emulators, the screens,
// the bottom screen's own window, and keyboard, gamepad and mouse input.
#include <windows.h>

#include <mmsystem.h>

#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <windowsx.h>
#include <xinput.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <exception>
#include <string>

#include "common.h"
#include "core/build/builder.h"
#include "core/cart.h"
#include "core/control.h"
#include "shell/sound.h"
#include "core/kernel/kernel.h"
#include "core/crypto.h"
#include "core/input.h"
#include "core/layout.h"
#include "shell/dialog.h"
#include "shell/screens.h"
#include "shell/settings.h"
#include "shell/video.h"

namespace {

enum {
    cmOpen = 1000, cmRun, cmPause, cmReset, cmStop, cmScreenshot, cmExit, cmOpenScreenshots, cmOpenUserData,
    cmVideo, cmLayoutConfig, cmController, cmAudio, cmFullscreen, cmSwap, cmBorder,
    cmGameInfo, cmLog, cmSelfTest, cmKeys, cmAbout,
    cmFps60,  // (new commands go last: tools/shots.ps1 sends the ids above by number)
    // The View menu: one command per choice, each a range.
    cmLayout = 1100, cmCorner = 1110, cmSmallSize = 1130, cmGap = 1140, cmFit = 1150, cmSmoothing = 1160, cmScale = 1170,
    cmWindowSize = 1200, cmWindowSizeOther = 1299
};
const float kSmallSizes[] = {0.20f, 0.30f, 0.40f, 0.50f};
const int kGapSizes[] = {0, 8, 24};
constexpr int kWindowMultiples = 5;

HWND g_main, g_second;
HMENU g_menu, g_windowSizes;
bool g_isFullscreen;
WINDOWPLACEMENT g_savedPlacement{sizeof g_savedPlacement};
Settings g_applied;
std::wstring g_screenshotPath;
bool g_quit;
int g_exitCode = 0;
// Test runs: --screenshot <file> [--layout n] [--frames n] draws a few pictures, saves one and quits.
int g_shotFrames = -1;
u64 g_shotAfter = 0;  // tick count for the screenshot, 0 = after g_shotFrames frames

HMENU buildMenu() {
    HMENU bar = CreateMenu();
    HMENU file = CreatePopupMenu();
    AppendMenuW(file, MF_STRING, cmOpen, L"&Open Cartridge Image...\tCtrl+O");
    AppendMenuW(file, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(file, MF_STRING, cmScreenshot, L"Save &Screenshot\tF12");
    AppendMenuW(file, MF_STRING, cmOpenScreenshots, L"Open Screens&hots Folder");
    AppendMenuW(file, MF_STRING, cmOpenUserData, L"Open &User Data Folder (saves, settings)");
    AppendMenuW(file, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(file, MF_STRING, cmExit, L"E&xit\tAlt+F4");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)file, L"&File");
    HMENU game = CreatePopupMenu();
    AppendMenuW(game, MF_STRING, cmRun, L"&Run\tF5");
    AppendMenuW(game, MF_STRING, cmPause, L"&Pause\tPause");
    AppendMenuW(game, MF_STRING, cmReset, L"R&eset\tCtrl+R");
    AppendMenuW(game, MF_STRING, cmStop, L"&Stop");
    AppendMenuW(game, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(game, MF_STRING, cmFps60, L"&60 FPS");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)game, L"&Game");

    HMENU view = CreatePopupMenu();
    AppendMenuW(view, MF_STRING, cmFullscreen, L"&Fullscreen\tF11 / Alt+Enter");
    AppendMenuW(view, MF_SEPARATOR, 0, nullptr);
    auto sub = [&](HMENU parent, const wchar_t* title, int first, std::initializer_list<const wchar_t*> names) {
        HMENU m = CreatePopupMenu();
        int i = 0;
        for (const wchar_t* n : names) AppendMenuW(m, MF_STRING, first + i++, n);
        AppendMenuW(parent, MF_POPUP, (UINT_PTR)m, title);
        return m;
    };
    sub(view, L"Screen &Layout", cmLayout,
        {L"&Stacked (top above bottom)", L"Side by s&ide (top left, bottom right)", L"&Large top screen, small bottom screen",
         L"Bottom screen in its &own window", L"Si&ngle screen"});
    AppendMenuW(view, MF_STRING, cmSwap, L"S&wap Screens\tTab");
    HMENU small = sub(view, L"S&mall Screen", cmCorner,
                      {L"Top left", L"Top centre", L"Top right", L"Middle left", L"Middle right", L"Bottom left", L"Bottom centre", L"Bottom right", L"Where I dragged it (Ctrl + drag)"});
    AppendMenuW(small, MF_SEPARATOR, 0, nullptr);
    int i = 0;
    for (const wchar_t* n : {L"Size: small", L"Size: medium", L"Size: large", L"Size: very large"}) AppendMenuW(small, MF_STRING, cmSmallSize + i++, n);
    AppendMenuW(small, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(small, MF_STRING, cmBorder, L"Thin frame around it");
    sub(view, L"Screen &Gap", cmGap, {L"None", L"Small", L"Large"});
    AppendMenuW(view, MF_SEPARATOR, 0, nullptr);
    sub(view, L"Picture S&hape", cmFit, {L"&Keep 3DS proportions", L"&Stretch to window", L"&Whole multiples (pixel perfect)"});
    sub(view, L"Pixel S&moothing", cmSmoothing, {L"Off (sharp pixels)", L"Light", L"Middle", L"Strong"});
    sub(view, L"Internal &Resolution", cmScale,
        {L"Fit the window", L"1 x (400 x 240)", L"2 x (800 x 480)", L"3 x (1200 x 720)", L"4 x (1600 x 960)", L"5 x (2000 x 1200)", L"6 x (2400 x 1440)"});
    g_windowSizes = CreatePopupMenu();
    for (int k = 0; k < kWindowMultiples; k++) AppendMenuW(g_windowSizes, MF_STRING, cmWindowSize + k, L"");
    AppendMenuW(g_windowSizes, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(g_windowSizes, MF_STRING, cmWindowSizeOther, L"Other Size...");
    AppendMenuW(view, MF_POPUP, (UINT_PTR)g_windowSizes, L"Window Si&ze");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)view, L"&View");

    HMENU cfg = CreatePopupMenu();
    AppendMenuW(cfg, MF_STRING, cmVideo, L"&Video...");
    AppendMenuW(cfg, MF_STRING, cmLayoutConfig, L"Screen &Layout...");
    AppendMenuW(cfg, MF_STRING, cmAudio, L"&Sound...");
    AppendMenuW(cfg, MF_STRING, cmController, L"&Controls...");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)cfg, L"&Config");
    HMENU tools = CreatePopupMenu();
    AppendMenuW(tools, MF_STRING, cmGameInfo, L"&Game Information...");
    AppendMenuW(tools, MF_STRING, cmLog, L"&Log Window");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)tools, L"&Tools");
    HMENU help = CreatePopupMenu();
    AppendMenuW(help, MF_STRING, cmKeys, L"&Keyboard Layout...");
    AppendMenuW(help, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(help, MF_STRING, cmAbout, L"&About Project Dark Moon...");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)help, L"&Help");
    return bar;
}

void updateTitle() {
    std::wstring t = L"Project Dark Moon";
    switch (core::state()) {
        case core::State::NoGame: t += L" - No game imported (File > Open Cartridge Image...)"; break;
        case core::State::Ready: break;
        case core::State::Running: t += L" - Running"; break;
        case core::State::Paused: t += L" - Paused"; break;
    }
    wchar_t now[256];
    GetWindowTextW(g_main, now, 256);
    if (t != now) SetWindowTextW(g_main, t.c_str());
}

void updateMenu() {
    const bool imported = core::isGameImported(), running = core::isRunning(), paused = core::state() == core::State::Paused;
    EnableMenuItem(g_menu, cmRun, imported && (!running || paused) ? MF_ENABLED : MF_GRAYED);  // (Run also carries on a paused game)
    EnableMenuItem(g_menu, cmPause, running ? MF_ENABLED : MF_GRAYED);
    EnableMenuItem(g_menu, cmReset, running ? MF_ENABLED : MF_GRAYED);
    EnableMenuItem(g_menu, cmStop, running ? MF_ENABLED : MF_GRAYED);
    CheckMenuItem(g_menu, cmPause, core::state() == core::State::Paused ? MF_CHECKED : MF_UNCHECKED);
    CheckMenuItem(g_menu, cmFps60, g_settings.fps60 ? MF_CHECKED : MF_UNCHECKED);
    CheckMenuItem(g_menu, cmFullscreen, g_isFullscreen ? MF_CHECKED : MF_UNCHECKED);
    const layout::Options& o = g_settings.layout;
    CheckMenuRadioItem(g_menu, cmLayout, cmLayout + int(layout::kModeCount) - 1, cmLayout + o.mode, MF_BYCOMMAND);
    CheckMenuItem(g_menu, cmSwap, o.swap ? MF_CHECKED : MF_UNCHECKED);
    CheckMenuRadioItem(g_menu, cmCorner, cmCorner + int(layout::kCornerCount) - 1, cmCorner + o.corner, MF_BYCOMMAND);
    int size = -1;
    for (int i = 0; i < 4; i++)
        if (std::fabs(kSmallSizes[i] - o.smallSize) < 0.01f) size = i;
    for (int i = 0; i < 4; i++) CheckMenuItem(g_menu, cmSmallSize + i, i == size ? MF_CHECKED : MF_UNCHECKED);
    CheckMenuItem(g_menu, cmBorder, g_settings.smallScreenBorder ? MF_CHECKED : MF_UNCHECKED);
    const bool large = o.mode == layout::kLargeSmall;
    for (int i = 0; i < layout::kCornerCount; i++) EnableMenuItem(g_menu, cmCorner + i, large ? MF_ENABLED : MF_GRAYED);
    for (int i = 0; i < 4; i++) EnableMenuItem(g_menu, cmSmallSize + i, large ? MF_ENABLED : MF_GRAYED);
    EnableMenuItem(g_menu, cmBorder, large ? MF_ENABLED : MF_GRAYED);
    int gap = 0;
    for (int i = 0; i < 3; i++)
        if (kGapSizes[i] == o.gap) gap = i;
    CheckMenuRadioItem(g_menu, cmGap, cmGap + 2, cmGap + gap, MF_BYCOMMAND);
    for (int i = 0; i < 3; i++) EnableMenuItem(g_menu, cmGap + i, o.mode <= layout::kSideBySide ? MF_ENABLED : MF_GRAYED);
    CheckMenuRadioItem(g_menu, cmFit, cmFit + int(layout::kFitCount) - 1, cmFit + o.fit, MF_BYCOMMAND);
    CheckMenuRadioItem(g_menu, cmSmoothing, cmSmoothing + 3, cmSmoothing + g_settings.smoothing, MF_BYCOMMAND);
    CheckMenuRadioItem(g_menu, cmScale, cmScale + 6, cmScale + g_settings.renderScale, MF_BYCOMMAND);
    // Window sizes follow the layout: multiples of the 3DS screens as this layout shows them.
    int nw, nh;
    layout::naturalSize(o, nw, nh);
    int chosen = -1;
    for (int k = 0; k < kWindowMultiples; k++) {
        const int w = nw * (k + 1), h = nh * (k + 1);
        wchar_t text[64];
        swprintf(text, 64, L"%d x  (%d x %d)", k + 1, w, h);
        ModifyMenuW(g_windowSizes, cmWindowSize + k, MF_BYCOMMAND | MF_STRING, cmWindowSize + k, text);
        if (w == g_settings.windowWidth && h == g_settings.windowHeight) chosen = k;
    }
    for (int k = 0; k < kWindowMultiples; k++) CheckMenuItem(g_menu, cmWindowSize + k, k == chosen ? MF_CHECKED : MF_UNCHECKED);
    CheckMenuItem(g_menu, cmWindowSizeOther, chosen < 0 ? MF_CHECKED : MF_UNCHECKED);
    DrawMenuBar(g_main);
}

// While a tool window is open the game waits: the window's own message loop leaves the picture and the controls alone,
// so the game would otherwise play on unseen, with the keys held when the window opened. It carries on when the last
// tool window closes, unless the player had paused it before.
int g_toolWindows = 0;
bool g_pausedForTool = false;
void toolWindowOpened(bool open) {
    if (open) {
        if (g_toolWindows++ == 0 && core::state() == core::State::Running) {
            core::setPaused(true);
            g_pausedForTool = true;
        }
    } else if (g_toolWindows > 0 && --g_toolWindows == 0 && g_pausedForTool) {
        g_pausedForTool = false;
        core::setPaused(false);
    }
    updateTitle();
    updateMenu();
}

// The window at the chosen client size, moved or made smaller only as far as its screen requires.
void applyWindowSize() {
    if (g_isFullscreen) return;
    if (IsZoomed(g_main)) ShowWindow(g_main, SW_RESTORE);
    RECT rc{0, 0, g_settings.windowWidth, g_settings.windowHeight};
    AdjustWindowRectExForDpi(&rc, GetWindowLongW(g_main, GWL_STYLE), TRUE, 0, GetDpiForWindow(g_main));
    MONITORINFO monitor{sizeof monitor};
    GetMonitorInfoW(MonitorFromWindow(g_main, MONITOR_DEFAULTTONEAREST), &monitor);
    const RECT& area = monitor.rcWork;
    const int w = std::min<int>(rc.right - rc.left, area.right - area.left), h = std::min<int>(rc.bottom - rc.top, area.bottom - area.top);
    RECT now;
    GetWindowRect(g_main, &now);
    const int x = std::clamp<int>(now.left, area.left, area.right - w), y = std::clamp<int>(now.top, area.top, area.bottom - h);
    SetWindowPos(g_main, nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
}

void setFullscreen(bool on) {
    if (on == g_isFullscreen) return;
    g_isFullscreen = on;
    const DWORD style = GetWindowLongW(g_main, GWL_STYLE);
    if (on) {
        GetWindowPlacement(g_main, &g_savedPlacement);
        MONITORINFO mi{sizeof mi};
        GetMonitorInfoW(MonitorFromWindow(g_main, MONITOR_DEFAULTTOPRIMARY), &mi);
        SetMenu(g_main, nullptr);
        SetWindowLongW(g_main, GWL_STYLE, style & ~WS_OVERLAPPEDWINDOW);
        SetWindowPos(g_main, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED);
    } else {
        SetWindowLongW(g_main, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
        SetMenu(g_main, g_menu);
        SetWindowPlacement(g_main, &g_savedPlacement);
        SetWindowPos(g_main, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
    }
}

// The bottom screen's own window.
LRESULT CALLBACK secondProc(HWND h, UINT m, WPARAM w, LPARAM l);

void saveSecondPlacement() {
    if (!g_second || !IsWindow(g_second) || IsIconic(g_second) || IsZoomed(g_second)) return;
    RECT r, c;
    if (!GetWindowRect(g_second, &r) || !GetClientRect(g_second, &c)) return;
    g_settings.secondX = r.left, g_settings.secondY = r.top;
    if (c.right > 0 && c.bottom > 0) g_settings.secondW = c.right, g_settings.secondH = c.bottom;
}

void openSecond() {
    if (g_second) return;
    static bool registered = false;
    if (!registered) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = secondProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hIcon = LoadIconW(wc.hInstance, MAKEINTRESOURCEW(1));
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
        wc.lpszClassName = L"ProjectDarkMoonSecond";
        RegisterClassW(&wc);
        registered = true;
    }
    RECT rc{0, 0, g_settings.secondW, g_settings.secondH};
    AdjustWindowRectEx(&rc, WS_OVERLAPPEDWINDOW, FALSE, 0);
    int x = g_settings.secondX, y = g_settings.secondY;
    if (x == -1 && y == -1) {
        RECT mr;
        GetWindowRect(g_main, &mr);
        x = mr.right + 8, y = mr.top;
    }
    // Owned by the main window it stays above it; unowned it is a window like any other.
    const wchar_t* title = layout::mainShowsTop(g_settings.layout) ? L"Bottom Screen - Project Dark Moon" : L"Top Screen - Project Dark Moon";
    g_second = CreateWindowExW(0, L"ProjectDarkMoonSecond", title, WS_OVERLAPPEDWINDOW, x, y, rc.right - rc.left, rc.bottom - rc.top,
                               g_settings.secondOnTop ? g_main : nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    // Back onto a screen, should the remembered place be on a monitor that is gone.
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(MonitorFromWindow(g_second, MONITOR_DEFAULTTONEAREST), &mi);
    RECT wr;
    GetWindowRect(g_second, &wr);
    if (wr.left >= mi.rcWork.right - 40 || wr.top >= mi.rcWork.bottom - 40 || wr.right <= mi.rcWork.left + 40 || wr.top < mi.rcWork.top)
        SetWindowPos(g_second, nullptr, mi.rcWork.left + 40, mi.rcWork.top + 40, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
    // The frame for the DPI of the monitor it is on, known only now that it exists (the one above is the system's).
    rc = {0, 0, g_settings.secondW, g_settings.secondH};
    AdjustWindowRectExForDpi(&rc, WS_OVERLAPPEDWINDOW, FALSE, 0, GetDpiForWindow(g_second));
    SetWindowPos(g_second, nullptr, 0, 0, rc.right - rc.left, rc.bottom - rc.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    video::attachSecondary(g_second);
    ShowWindow(g_second, SW_SHOWNOACTIVATE);
}

void closeSecond() {
    if (!g_second) return;
    saveSecondPlacement();
    video::detachSecondary();
    HWND w = g_second;
    g_second = nullptr;
    DestroyWindow(w);
}

void redraw() {
    screens::update();
    video::present();
}

void applySettings() {
    g_settings.save();
    const bool wantSecond = g_settings.layout.mode == layout::kSeparateWindows;
    const bool ownerChanged = g_settings.secondOnTop != g_applied.secondOnTop || g_settings.layout.swap != g_applied.layout.swap;
    if (g_second && (!wantSecond || ownerChanged)) closeSecond();
    if (wantSecond && !g_second) openSecond();
    if (g_settings.windowWidth != g_applied.windowWidth || g_settings.windowHeight != g_applied.windowHeight) applyWindowSize();
    g_applied = g_settings;
    updateMenu();
    redraw();
}

// Picks the window size that shows the screens of a new layout as large as now.
void changeLayout(int mode) {
    if (mode == g_settings.layout.mode) return;
    int ow, oh, nw, nh;
    layout::naturalSize(g_settings.layout, ow, oh);
    g_settings.layout.mode = mode;
    layout::naturalSize(g_settings.layout, nw, nh);
    const float k = std::max(1.0f, std::round(std::min((float)g_settings.windowWidth / ow, (float)g_settings.windowHeight / oh)));
    if (!g_isFullscreen) g_settings.windowWidth = (int)(nw * k), g_settings.windowHeight = (int)(nh * k);
}

void runGame() {
    // Not once the program is closing: it can be closed while the import window is open.
    if (g_quit || core::isRunning() || !core::isGameImported()) return;
    // The game's code is compiled for this PC before the game first runs: once for every version of the game, and again
    // after an update of the program that compiles it differently.
    if (!build::upToDate(gameDir())) {
        const u64 started = GetTickCount64();
        std::string error;
        const bool built = showBuildWindow(g_main, gameDir().wstring(), error);
        if (g_quit) return;  // the program was closed meanwhile
        if (g_shotAfter) g_shotAfter += GetTickCount64() - started;  // (a test run's --wait does not count the build)
        if (!built) {
            if (error.empty()) return;  // cancelled
            logf("build failed: %s", error.c_str());
            if (g_settingsReadOnly) {  // a test run: nobody to click a message away, so it ends here
                g_exitCode = 1;
                PostMessageW(g_main, WM_CLOSE, 0, 0);
            } else {
                MessageBoxW(g_main,
                            widen("The game could not be prepared for this PC.\n\n" + error +
                                  "\n\nDetails are in the log (Tools > Log Window). Game > Run (F5) tries again.")
                                .c_str(),
                            L"Project Dark Moon", MB_ICONWARNING);
            }
            return;
        }
    }
    core::setFps60(g_settings.fps60);
    std::string error;
    if (!core::start(error)) MessageBoxW(g_main, widen(error).c_str(), L"Project Dark Moon", MB_ICONWARNING);
    updateTitle();
    updateMenu();
}

// several: more than one cartridge image lies next to the program, so the program could not pick one by itself.
void openImage(const std::wstring& given = {}, bool several = false) {
    std::wstring path = given;
    if (path.empty()) {
        wchar_t buf[MAX_PATH * 4] = L"";
        const std::wstring here = exeDir().wstring();
        OPENFILENAMEW of{sizeof of};
        of.hwndOwner = g_main;
        of.lpstrFilter = L"3DS cartridge images (*.3ds, *.cci, *.cxi)\0*.3ds;*.cci;*.cxi\0All files (*.*)\0*.*\0";
        of.lpstrFile = buf;
        of.nMaxFile = sizeof buf / sizeof *buf;
        of.lpstrTitle = several ? L"Several cartridge images lie next to Project Dark Moon: open yours"
                                : L"Open your Luigi's Mansion 2 / Dark Moon cartridge image";
        if (several) of.lpstrInitialDir = here.c_str();
        of.Flags = OFN_FILEMUSTEXIST | OFN_HIDEREADONLY;
        toolWindowOpened(true);  // (the dialog's own message loop leaves the picture and the controls alone, as a tool window's does)
        const BOOL chosen = GetOpenFileNameW(&of);
        toolWindowOpened(false);
        if (!chosen) return;
        path = buf;
    }
    core::stop();
    const bool imported = showImportWindow(g_main, path);
    core::refresh();
    if (imported) {
        runGame();
    } else if (g_settingsReadOnly && !g_quit) {  // a test run: the reason is in the log, and nobody is there to click a message away
        g_exitCode = 1;
        PostMessageW(g_main, WM_CLOSE, 0, 0);
    }
    if (g_quit) return;  // closed while the game was imported or built
    updateMenu();
    updateTitle();
    redraw();
}


// Screenshots go to userdata/screenshots; a test run with --data keeps them in its own folder, away from the player's.
fs::path screenshotFolder() { return (kernel::g_options.dataFolder.empty() ? userDir() : kernel::g_options.dataFolder) / "screenshots"; }

void screenshot() {
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t name[64];
    swprintf(name, 64, L"ProjectDarkMoon-%04d%02d%02d-%02d%02d%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    const fs::path folder = screenshotFolder();
    std::error_code ec;
    fs::create_directories(folder, ec);
    fs::path file = folder / (std::wstring(name) + L".png");
    for (int n = 2; fs::exists(file, ec) && n < 100; n++) file = folder / (std::wstring(name) + L"-" + std::to_wstring(n) + L".png");  // several in one second
    if (video::saveScreenshot(file.wstring())) logf("screenshot saved: %s", narrow(file.wstring()).c_str());
    else logf("screenshot could not be saved: %s", narrow(file.wstring()).c_str());
}

void command(int id) {
    switch (id) {
        case cmOpen: openImage(); break;
        case cmRun:  // (also carries on a paused game)
            if (core::state() == core::State::Paused) core::setPaused(false);
            else runGame();
            break;
        case cmPause: core::setPaused(core::state() != core::State::Paused); break;
        case cmReset:
            if (core::isRunning()) logf("game reset (Game > Reset)");
            core::stop();
            runGame();
            break;
        case cmStop:
            if (core::isRunning()) logf("game stopped (Game > Stop)");
            core::stop();
            break;
        case cmFps60:  // takes effect at once, also while the game runs
            g_settings.fps60 = !g_settings.fps60;
            g_settings.save();
            core::setFps60(g_settings.fps60);
            updateMenu();
            break;
        case cmScreenshot: screenshot(); break;
        case cmExit: DestroyWindow(g_main); return;
        case cmOpenScreenshots:
        case cmOpenUserData: {
            const fs::path folder = id == cmOpenUserData ? userDir() : screenshotFolder();
            std::error_code ec;
            fs::create_directories(folder, ec);
            ShellExecuteW(g_main, L"open", folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            break;
        }
        case cmVideo: case cmWindowSizeOther: showVideoConfig(g_main); break;
        case cmLayoutConfig: showLayoutConfig(g_main); break;
        case cmController: showControllerConfig(g_main); break;
        case cmAudio: showAudioConfig(g_main); break;
        case cmFullscreen: setFullscreen(!g_isFullscreen); break;
        case cmGameInfo: showGameInfo(g_main); break;
        case cmLog: toggleLogWindow(g_main); break;
        case cmSelfTest: showSelfTest(g_main); break;
        case cmKeys: showKeys(g_main); break;
        case cmAbout: showAbout(g_main); break;
        case cmSwap: g_settings.layout.swap = !g_settings.layout.swap; applySettings(); break;
        case cmBorder: g_settings.smallScreenBorder = !g_settings.smallScreenBorder; applySettings(); break;
        default:
            if (id >= cmLayout && id < cmLayout + int(layout::kModeCount)) changeLayout(id - cmLayout);
            else if (id >= cmCorner && id < cmCorner + int(layout::kCornerCount)) g_settings.layout.corner = id - cmCorner;
            else if (id >= cmSmallSize && id < cmSmallSize + 4) g_settings.layout.smallSize = kSmallSizes[id - cmSmallSize];
            else if (id >= cmGap && id < cmGap + 3) g_settings.layout.gap = kGapSizes[id - cmGap];
            else if (id >= cmFit && id < cmFit + int(layout::kFitCount)) g_settings.layout.fit = id - cmFit;
            else if (id >= cmSmoothing && id < cmSmoothing + 4) g_settings.smoothing = id - cmSmoothing;
            else if (id >= cmScale && id < cmScale + 7) g_settings.renderScale = id - cmScale;
            else if (id >= cmWindowSize && id < cmWindowSize + kWindowMultiples) {
                int nw, nh;
                layout::naturalSize(g_settings.layout, nw, nh);
                g_settings.windowWidth = nw * (id - cmWindowSize + 1);
                g_settings.windowHeight = nh * (id - cmWindowSize + 1);
            } else {
                break;
            }
            applySettings();
            break;
    }
    updateMenu();
    updateTitle();
}

// Mouse: touching the bottom screen, and moving and resizing the small screen with Ctrl.
struct Mouse {
    bool touching = false;   // Left button held on the bottom screen.
    int touchX = 0, touchY = 0;
    enum { kNone, kMove, kResize } drag = kNone;
    POINT start{};
    layout::Rect startRect;
} g_mouse;

bool ctrlHeld() { return GetKeyState(VK_CONTROL) < 0; }

layout::Rect smallRect() {
    const layout::Placement p = video::mainPlacement();
    if (g_settings.layout.mode != layout::kLargeSmall) return {};
    return p.bottomOnTop ? p.bottom : p.top;
}

bool onResizeGrip(const layout::Rect& r, int x, int y) {
    const float grip = std::max(12.0f, r.w * 0.12f);
    return r.contains((float)x, (float)y) && x >= r.x + r.w - grip && y >= r.y + r.h - grip;
}

void touchFrom(HWND w, int x, int y, bool down) {
    layout::Rect bottom = w == g_second ? video::secondaryRect() : video::mainPlacement().bottom;
    if (w == g_second && !layout::mainShowsTop(g_settings.layout)) bottom = {};  // That window shows the top screen.
    int tx, ty;
    if (down && layout::toTouch(bottom, (float)x, (float)y, tx, ty)) {
        g_mouse.touching = true, g_mouse.touchX = tx, g_mouse.touchY = ty;
        SetCapture(w);
    } else if (g_mouse.touching && GetCapture() == w) {
        // Held and dragged: follows, clamped to the screen's edges.
        if (bottom.visible) {
            g_mouse.touchX = std::clamp((int)((x - bottom.x) / bottom.w * layout::kBottomW), 0, layout::kBottomW - 1);
            g_mouse.touchY = std::clamp((int)((y - bottom.y) / bottom.h * layout::kBottomH), 0, layout::kBottomH - 1);
        }
    }
}

void resizeSmallBy(float factor) {
    g_settings.layout.smallSize = std::clamp(g_settings.layout.smallSize * factor, 0.15f, 0.7f);
    applySettings();
}

struct Cursor {
    POINT last{-1, -1};
    u64 movedAt = 0;
    bool hidden = false;
} g_cursor;

// Called by the timer: hides the pointer once it has rested over a picture for two seconds.
void hideIdleCursor() {
    if (g_cursor.hidden || GetTickCount64() - g_cursor.movedAt < 2000 || g_mouse.drag != Mouse::kNone) return;
    POINT pt;
    GetCursorPos(&pt);
    const HWND under = WindowFromPoint(pt);
    const HWND front = GetForegroundWindow();
    if (!under || (under != g_main && under != g_second) || (front != g_main && front != g_second)) return;
    if (SendMessageW(under, WM_NCHITTEST, 0, MAKELPARAM(pt.x, pt.y)) != HTCLIENT) return;
    g_cursor.hidden = true;
    SetCursor(nullptr);
}

bool mouseMessage(HWND h, UINT m, WPARAM w, LPARAM l) {
    const int x = GET_X_LPARAM(l), y = GET_Y_LPARAM(l);
    switch (m) {
        case WM_LBUTTONDOWN: {
            const layout::Rect r = h == g_main ? smallRect() : layout::Rect{};
            if (ctrlHeld() && r.contains((float)x, (float)y)) {
                g_mouse.drag = onResizeGrip(r, x, y) ? Mouse::kResize : Mouse::kMove;
                g_mouse.start = {x, y};
                g_mouse.startRect = r;
                SetCapture(h);
                return true;
            }
            touchFrom(h, x, y, true);
            return true;
        }
        case WM_MOUSEMOVE:
            if (g_mouse.drag == Mouse::kMove) {
                const layout::Placement p = video::mainPlacement();
                g_settings.layout.corner = layout::kCustom;
                layout::customFromRect(p, g_mouse.startRect.x + x - g_mouse.start.x, g_mouse.startRect.y + y - g_mouse.start.y, g_settings.layout.smallX, g_settings.layout.smallY);
                redraw();
            } else if (g_mouse.drag == Mouse::kResize) {
                const layout::Placement p = video::mainPlacement();
                if (p.large.h > 0) {
                    // Resizing from the lower right corner keeps the upper left corner in place.
                    g_settings.layout.smallSize = std::clamp((g_mouse.startRect.h + (y - g_mouse.start.y)) / p.large.h, 0.15f, 0.7f);
                    g_settings.layout.corner = layout::kCustom;
                    layout::customFromRect(p, g_mouse.startRect.x, g_mouse.startRect.y, g_settings.layout.smallX, g_settings.layout.smallY);
                    redraw();
                }
            } else {
                touchFrom(h, x, y, false);
            }
            return true;
        case WM_LBUTTONUP:
            if (g_mouse.drag != Mouse::kNone) {
                g_mouse.drag = Mouse::kNone;
                applySettings();
            }
            g_mouse.touching = false;
            ReleaseCapture();
            return true;
        case WM_MOUSEWHEEL: {
            POINT pt{x, y};
            ScreenToClient(h, &pt);
            if (h == g_main && ctrlHeld() && smallRect().contains((float)pt.x, (float)pt.y)) {
                resizeSmallBy(GET_WHEEL_DELTA_WPARAM(w) > 0 ? 1.1f : 1 / 1.1f);
                return true;
            }
            return false;
        }
        case WM_SETCURSOR: {
            if (LOWORD(l) != HTCLIENT) return false;
            POINT pt;
            GetCursorPos(&pt);
            // The pointer disappears after a while without moving over the picture and comes back with the
            // next movement.
            if (pt.x != g_cursor.last.x || pt.y != g_cursor.last.y) {
                g_cursor.last = pt;
                g_cursor.movedAt = GetTickCount64();
                g_cursor.hidden = false;
            }
            if (g_cursor.hidden) {
                SetCursor(nullptr);
                return true;
            }
            if (h != g_main) return false;
            ScreenToClient(h, &pt);
            const layout::Rect r = smallRect();
            if (ctrlHeld() && r.contains((float)pt.x, (float)pt.y)) {
                SetCursor(LoadCursorW(nullptr, onResizeGrip(r, pt.x, pt.y) ? IDC_SIZENWSE : IDC_SIZEALL));
                return true;
            }
            return false;
        }
    }
    return false;
}

double g_autoPress = 0;  // --autopress seconds: presses A that often (tests reach the game without a player)
double g_autoTouch = 0;  // --autotouch seconds: touches the middle of the bottom screen that often (answers calls)

// The controls, read once per picture from keyboard, gamepad and mouse.
void pollInput() {
    input::State s;
    const bool focused = GetForegroundWindow() == g_main || (g_second && GetForegroundWindow() == g_second);
    static const u32 kBits[] = {input::kA, input::kB, input::kX, input::kY, input::kL, input::kR, input::kZL, input::kZR, input::kStart, input::kSelect,
                                input::kUp, input::kDown, input::kLeft, input::kRight};
    int cx = 0, cy = 0;
    static bool swapWasDown = false;
    bool swapDown = false;
    if (focused) {
        for (int i = 0; i <= kInRight; i++)
            if (offeredInput(i) && g_settings.keys[i] && GetAsyncKeyState(g_settings.keys[i]) < 0) s.buttons |= kBits[i];
        auto key = [](int vk) { return vk && GetAsyncKeyState(vk) < 0; };
        cx = (key(g_settings.keys[kInCircleRight]) ? 1 : 0) - (key(g_settings.keys[kInCircleLeft]) ? 1 : 0);
        cy = (key(g_settings.keys[kInCircleUp]) ? 1 : 0) - (key(g_settings.keys[kInCircleDown]) ? 1 : 0);
        swapDown = key(g_settings.keys[kInSwapScreens]);
    }
    float fx = (float)cx, fy = (float)cy;
    if (cx && cy) fx *= 0.7071f, fy *= 0.7071f;
    if (g_settings.useXInput) {
        for (DWORD i = 0; i < 4; i++) {
            XINPUT_STATE x{};
            if (XInputGetState(i, &x) != ERROR_SUCCESS) continue;
            const WORD b = x.Gamepad.wButtons;
            // By position, as the buttons sit on a 3DS: the right one is A, the lower one B.
            if (b & XINPUT_GAMEPAD_B) s.buttons |= input::kA;
            if (b & XINPUT_GAMEPAD_A) s.buttons |= input::kB;
            if (b & XINPUT_GAMEPAD_Y) s.buttons |= input::kX;
            if (b & XINPUT_GAMEPAD_X) s.buttons |= input::kY;
            if (b & XINPUT_GAMEPAD_LEFT_SHOULDER) s.buttons |= input::kL;
            if (b & XINPUT_GAMEPAD_RIGHT_SHOULDER) s.buttons |= input::kR;
            // The 3DS has one shoulder button a side (ZL and ZR came with the New 3DS, and the game does not read
            // them): the triggers press L and R as well.
            if (x.Gamepad.bLeftTrigger > 100) s.buttons |= input::kL;
            if (x.Gamepad.bRightTrigger > 100) s.buttons |= input::kR;
            if (b & XINPUT_GAMEPAD_START) s.buttons |= input::kStart;
            if (b & XINPUT_GAMEPAD_BACK) s.buttons |= input::kSelect;
            if (b & XINPUT_GAMEPAD_DPAD_UP) s.buttons |= input::kUp;
            if (b & XINPUT_GAMEPAD_DPAD_DOWN) s.buttons |= input::kDown;
            if (b & XINPUT_GAMEPAD_DPAD_LEFT) s.buttons |= input::kLeft;
            if (b & XINPUT_GAMEPAD_DPAD_RIGHT) s.buttons |= input::kRight;
            if (b & XINPUT_GAMEPAD_RIGHT_THUMB) swapDown = true;
            const float lx = x.Gamepad.sThumbLX / 32767.0f, ly = x.Gamepad.sThumbLY / 32767.0f;
            const float len = std::sqrt(lx * lx + ly * ly), dead = 0.24f;
            if (len > dead) {
                const float k = std::min(1.0f, (len - dead) / (1 - dead)) / len;
                fx = lx * k, fy = ly * k;
            }
            break;
        }
    }
    s.circleX = (s16)std::lround(std::clamp(fx, -1.0f, 1.0f) * 156);
    s.circleY = (s16)std::lround(std::clamp(fy, -1.0f, 1.0f) * 156);
    // Fast forward while its key (C unless changed) or the left stick pressed in is held.
    {
        bool fast = focused && g_settings.keys[kInFastForward] && GetAsyncKeyState(g_settings.keys[kInFastForward]) < 0;
        if (g_settings.useXInput)
            for (DWORD i = 0; i < 4 && !fast; i++) {
                XINPUT_STATE x{};
                if (XInputGetState(i, &x) == ERROR_SUCCESS && (x.Gamepad.wButtons & XINPUT_GAMEPAD_LEFT_THUMB)) fast = true;
            }
        static bool was = false;
        if (fast != was) core::setFastForward(fast), was = fast;
    }
    if (g_autoPress > 0) {
        static const u64 started = GetTickCount64();
        const double t = double(GetTickCount64() - started) / 1000.0;
        if (std::fmod(t, g_autoPress) < 0.2) s.buttons |= input::kA;
    }
    s.touching = g_mouse.touching;
    s.touchX = (u16)g_mouse.touchX, s.touchY = (u16)g_mouse.touchY;
    if (g_autoTouch > 0) {
        static const u64 started = GetTickCount64();
        const double t = double(GetTickCount64() - started) / 1000.0 + g_autoTouch / 2;  // between the A presses
        if (std::fmod(t, g_autoTouch) < 0.2) s.touching = true, s.touchX = layout::kBottomW / 2, s.touchY = layout::kBottomH / 2;
    }
    input::set(s);
    if (swapDown && !swapWasDown) command(cmSwap);
    swapWasDown = swapDown;
}

LRESULT CALLBACK secondProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (mouseMessage(h, m, w, l)) return m == WM_SETCURSOR ? TRUE : 0;
    switch (m) {
        case WM_SIZE:
            video::onResize(h, LOWORD(l), HIWORD(l));
            if (h == g_second) redraw();
            return 0;
        case WM_EXITSIZEMOVE:
            saveSecondPlacement();
            g_settings.save();
            return 0;
        case WM_DESTROY:
            // Destroyed with the main window (it is owned by it): its place is kept while it still exists.
            if (h == g_second) {
                saveSecondPlacement();
                video::detachSecondary();
                g_second = nullptr;
            }
            return 0;
        case WM_CLOSE:
            // Closing it goes back to both screens in the main window.
            changeLayout(layout::kStacked);
            applySettings();
            return 0;
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            BeginPaint(h, &ps);
            EndPaint(h, &ps);
            return 0;
        }
    }
    return DefWindowProcW(h, m, w, l);
}

// Shift is a game button (B): while the program is in front, the Windows shortcuts behind pressing Shift five
// times or holding it (Sticky Keys, Filter Keys, Toggle Keys) are off, unless the feature itself is on, as Microsoft
// recommends for games. They come back when the program is left or closed, or ends on a fault, as the player's stored
// settings say (Windows keeps them in the registry; the program never writes there), so a second copy of the program,
// or one that was killed, cannot leave them off; the copy in front turns them off again should another copy have put
// them back. Test runs (any test option) leave them alone.
namespace accessibility {

bool storedFlags(const wchar_t* key, DWORD& flags) {
    wchar_t text[32] = {};
    DWORD size = sizeof text - sizeof(wchar_t), type = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, key, L"Flags", RRF_RT_REG_SZ | RRF_RT_REG_DWORD, &type, text, &size) != ERROR_SUCCESS) return false;
    if (type == REG_DWORD) {
        memcpy(&flags, text, sizeof flags);
        return true;
    }
    wchar_t* end = nullptr;
    flags = wcstoul(text, &end, 10);
    return end != text;
}

// One feature: its shortcut flags cleared (allow = false) or set back (allow = true). `cleared` collects what this
// copy cleared until they are set back, for when there is no stored setting to go back to.
template <class T>
void shortcut(UINT get, UINT set, const wchar_t* key, DWORD featureOn, DWORD hotkey, DWORD confirm, bool allow, DWORD& cleared) {
    const DWORD bits = hotkey | confirm;
    T v{};
    v.cbSize = sizeof v;
    if (!SystemParametersInfoW(get, sizeof v, &v, 0)) return;
    DWORD want = 0;
    if (allow) {
        DWORD stored = 0;
        want = storedFlags(key, stored) ? stored & bits : (v.dwFlags & bits) | cleared;
        cleared = 0;
    } else {
        if (v.dwFlags & featureOn) return;  // the player uses the feature: left alone
        cleared |= v.dwFlags & bits;
    }
    if ((v.dwFlags & bits) == want) return;
    v.dwFlags = (v.dwFlags & ~bits) | want;
    SystemParametersInfoW(set, sizeof v, &v, 0);  // for this session only, never stored
}

bool g_off = false;
DWORD g_cleared[3] = {};

// Held while the flags change, so that when a fault ends the program on the game's thread, putting them back is the
// last change (the main thread's timer may be clearing them at that moment). A fault waits for it half a second at most.
SRWLOCK g_lock = SRWLOCK_INIT;
struct Lock {
    bool held = false;
    explicit Lock(bool fault) {
        if (!fault) {
            AcquireSRWLockExclusive(&g_lock);
            held = true;
            return;
        }
        for (int i = 0; i < 500 && !(held = TryAcquireSRWLockExclusive(&g_lock)); i++) Sleep(1);
    }
    ~Lock() {
        if (held) ReleaseSRWLockExclusive(&g_lock);
    }
};

void apply(bool yes) {
    shortcut<STICKYKEYS>(SPI_GETSTICKYKEYS, SPI_SETSTICKYKEYS, L"Control Panel\\Accessibility\\StickyKeys", SKF_STICKYKEYSON, SKF_HOTKEYACTIVE,
                         SKF_CONFIRMHOTKEY, yes, g_cleared[0]);
    shortcut<TOGGLEKEYS>(SPI_GETTOGGLEKEYS, SPI_SETTOGGLEKEYS, L"Control Panel\\Accessibility\\ToggleKeys", TKF_TOGGLEKEYSON, TKF_HOTKEYACTIVE,
                         TKF_CONFIRMHOTKEY, yes, g_cleared[1]);
    shortcut<FILTERKEYS>(SPI_GETFILTERKEYS, SPI_SETFILTERKEYS, L"Control Panel\\Accessibility\\Keyboard Response", FKF_FILTERKEYSON,
                         FKF_HOTKEYACTIVE, FKF_CONFIRMHOTKEY, yes, g_cleared[2]);
}

void allow(bool yes, bool fault = false) {
    // A test run that is killed must not leave them off.
    if (g_settingsReadOnly) return;
    Lock lock(fault);
    if (yes != g_off) return;
    g_off = !yes;
    apply(yes);
}

// Called by the timer: another copy going to the background puts the stored settings back, also while this one is
// still in front.
void keepOff() {
    Lock lock(false);
    if (g_off) apply(false);
}

// A crash of the program itself (not only of the game) also puts them back first; then the filter that was there
// before (the C runtime's) decides what happens. Not reached after a stack overflow or when the program is killed:
// then the next copy of the program that is closed puts them back.
LPTOP_LEVEL_EXCEPTION_FILTER g_previousFilter = nullptr;
LONG WINAPI crashFilter(EXCEPTION_POINTERS* e) {
    allow(true, true);
    return g_previousFilter ? g_previousFilter(e) : EXCEPTION_CONTINUE_SEARCH;
}

}  // namespace accessibility

LRESULT CALLBACK mainProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (mouseMessage(h, m, w, l)) return m == WM_SETCURSOR ? TRUE : 0;
    switch (m) {
        case WM_ACTIVATEAPP:
            accessibility::allow(!w);
            break;
        case WM_COMMAND: command(LOWORD(w)); return 0;
        case WM_SIZE:
            video::onResize(h, LOWORD(l), HIWORD(l));
            if (w != SIZE_MINIMIZED) redraw();
            return 0;
        case WM_EXITSIZEMOVE:
            // A window dragged to a new size keeps it, as the picture area size.
            if (!g_isFullscreen && !IsZoomed(h)) {
                RECT rc;
                GetClientRect(h, &rc);
                g_settings.windowWidth = rc.right, g_settings.windowHeight = rc.bottom;
                g_applied.windowWidth = rc.right, g_applied.windowHeight = rc.bottom;
                g_settings.save();
                updateMenu();
            }
            return 0;
        case WM_DPICHANGED: {
            const RECT* r = (const RECT*)l;
            SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        case WM_DROPFILES: {
            wchar_t p[MAX_PATH * 4];
            if (DragQueryFileW((HDROP)w, 0, p, sizeof p / sizeof *p)) openImage(p);
            DragFinish((HDROP)w);
            return 0;
        }
        case WM_KEYDOWN:
            if (w == VK_ESCAPE && g_isFullscreen) {
                setFullscreen(false);
                updateMenu();
                return 0;
            }
            break;
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            BeginPaint(h, &ps);
            EndPaint(h, &ps);
            return 0;
        }
        case WM_TIMER: {
            accessibility::keepOff();
            std::string why;
            if (core::isRunning() && core::ended(why)) {
                core::stop();
                updateMenu();
                updateTitle();
                logf("the game stopped: %s", why.c_str());
                if (g_settingsReadOnly) {  // a test run: nobody is there to click a message away
                    g_exitCode = 1;
                    PostMessageW(g_main, WM_CLOSE, 0, 0);
                } else {
                    MessageBoxW(g_main, widen("The game stopped.\n\n" + why.substr(0, why.find('\n'))).c_str(), L"Project Dark Moon",
                                MB_ICONWARNING);
                }
            }
            updateMenu();
            updateTitle();
            hideIdleCursor();
            return 0;
        }
        case WM_DESTROY:
            accessibility::allow(true);
            closeSecond();
            g_settings.save();
            core::stop();
            g_quit = true;
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

// The graphics driver keeps dozens of threads at idle priority. A process is gone only once each of its threads has
// run once more to end, and on a busy PC Windows lets a starved thread run only after about four seconds, so those
// threads held the process for seconds after its window had closed. Raised, they end at once.
void raiseThreadsForExit() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 te{};
    te.dwSize = sizeof te;
    const DWORD pid = GetCurrentProcessId();
    for (BOOL more = Thread32First(snap, &te); more; more = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid) continue;
        if (HANDLE t = OpenThread(THREAD_SET_LIMITED_INFORMATION, FALSE, te.th32ThreadID)) {
            SetThreadPriority(t, THREAD_PRIORITY_HIGHEST);
            CloseHandle(t);
        }
    }
    CloseHandle(snap);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    g_logSink = logWindowAppend;
    g_settings.load();
    timeBeginPeriod(1);
    core::keepFullSpeed();
    // The game's language follows Windows: the European cartridge has these.
    switch (PRIMARYLANGID(GetUserDefaultUILanguage())) {
        case LANG_GERMAN: kernel::g_options.language = 3; break;
        case LANG_FRENCH: kernel::g_options.language = 2; break;
        case LANG_ITALIAN: kernel::g_options.language = 4; break;
        case LANG_SPANISH: kernel::g_options.language = 5; break;
        case LANG_DUTCH: kernel::g_options.language = 8; break;
        case LANG_PORTUGUESE: kernel::g_options.language = 9; break;
        case LANG_RUSSIAN: kernel::g_options.language = 10; break;
        default: kernel::g_options.language = 1; break;
    }

    std::wstring importPath;
    bool autorun = false;
    for (int i = 1; i < argc; i++) {
        const std::wstring a = argv[i];
        // Test options change this run only: the player's settings.ini is then not written.
        static const wchar_t* const kTestOptions[] = {L"--screenshot", L"--wait", L"--layout", L"--size", L"--fit", L"--autopress", L"--autotouch", L"--data", L"--fast", L"--mute", L"--fps60", L"--lang"};
        for (const wchar_t* t : kTestOptions)
            if (a == t) g_settingsReadOnly = true;
        if (a == L"--selftest") {
            const std::string c = crypto::selfTest(), t = cart::selfTest();
            logf("self-test: SHA-256 %s, import %s", c.empty() ? "passed" : c.c_str(), t.empty() ? "passed" : t.c_str());
            return c.empty() && t.empty() ? 0 : 1;
        } else if (a == L"--import" && i + 1 < argc) {
            cart::Info info;
            std::string err;
            const bool ok = cart::import(fs::path(argv[++i]), nullptr, info, err);
            if (!ok) logf("import failed: %s", err.c_str());
            return ok ? 0 : 1;
        } else if (a == L"--import-to" && i + 2 < argc) {  // tests: import into another folder (keeps the imported game)
            const fs::path target = argv[++i];
            cart::Info info;
            std::string err;
            const bool ok = cart::import(fs::path(argv[++i]), nullptr, info, err, target);
            if (!ok) logf("import failed: %s", err.c_str());
            return ok ? 0 : 1;
        } else if (a == L"--inspect" && i + 1 < argc) {
            cart::Info info;
            std::string err;
            if (!cart::inspect(fs::path(argv[++i]), info, err)) {
                logf("inspect failed: %s", err.c_str());
                return 1;
            }
            logf("inspect: %s %s title %016llX version %u encrypted %d seed %d method %d sdk %s", info.productCode.c_str(), info.region.c_str(),
                 (unsigned long long)info.titleId, info.ncchVersion, info.encrypted, info.seedCrypto, info.cryptoMethod, info.sdkVersion.c_str());
            return 0;
        } else if (a == L"--screenshot" && i + 1 < argc) {
            g_screenshotPath = argv[++i];
            g_shotFrames = 10;
        } else if (a == L"--mute") {  // tests: no sound
            g_settings.mute = true;
        } else if (a == L"--lang" && i + 1 < argc) {  // tests: the game's language as the 3DS numbers it (1 English)
            kernel::g_options.language = u8(_wtoi(argv[++i]));
        } else if (a == L"--fps60" && i + 1 < argc) {  // tests: 60 FPS on (1) or off (0) for this run
            g_settings.fps60 = _wtoi(argv[++i]) != 0;
        } else if (a == L"--fast") {  // tests: fast forward the whole time
            core::setFastForward(true);
        } else if (a == L"--fit" && i + 1 < argc) {
            g_settings.layout.fit = std::clamp(_wtoi(argv[++i]), 0, (int)layout::kFitCount - 1);
        } else if (a == L"--layout" && i + 1 < argc) {
            g_settings.layout.mode = std::clamp(_wtoi(argv[++i]), 0, (int)layout::kModeCount - 1);
        } else if (a == L"--size" && i + 2 < argc) {
            g_settings.windowWidth = _wtoi(argv[++i]);
            g_settings.windowHeight = _wtoi(argv[++i]);
        } else if (a == L"--data" && i + 1 < argc) {  // tests: saves in another folder, the player's stay untouched
            kernel::g_options.dataFolder = fs::path(argv[++i]);
        } else if (a == L"--autopress" && i + 1 < argc) {
            g_autoPress = _wtof(argv[++i]);
        } else if (a == L"--autotouch" && i + 1 < argc) {
            g_autoTouch = _wtof(argv[++i]);
        } else if (a == L"--run") {
            autorun = true;
        } else if (a == L"--wait" && i + 1 < argc) {  // with --screenshot: take it after this many seconds
            g_shotAfter = GetTickCount64() + u64(std::max(1, _wtoi(argv[++i]))) * 1000;
            g_shotFrames = 1 << 30;
        }
    }

    INITCOMMONCONTROLSEX icc{sizeof icc, ICC_PROGRESS_CLASS | ICC_BAR_CLASSES | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);
    WNDCLASSW wc{};
    wc.lpfnWndProc = mainProc;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = L"ProjectDarkMoonMain";
    RegisterClassW(&wc);

    g_menu = buildMenu();
    g_applied = g_settings;
    g_settingsChanged = applySettings;
    g_toolWindowOpened = toolWindowOpened;
    // A fault in the game, an error nothing caught or a crash ends the program: the keyboard shortcuts come back first.
    kernel::setFatalExitHook([] { accessibility::allow(true, true); });
    std::set_terminate([] {
        accessibility::allow(true, true);
        std::abort();
    });
    accessibility::g_previousFilter = SetUnhandledExceptionFilter(accessibility::crashFilter);
    RECT rc{0, 0, g_settings.windowWidth, g_settings.windowHeight};
    AdjustWindowRectEx(&rc, WS_OVERLAPPEDWINDOW, TRUE, 0);
    g_main = CreateWindowExW(WS_EX_ACCEPTFILES, L"ProjectDarkMoonMain", L"Project Dark Moon", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                             rc.right - rc.left, rc.bottom - rc.top, nullptr, g_menu, inst, nullptr);
    if (!g_main || !video::init(g_main)) {
        MessageBoxW(nullptr, L"Direct3D 11 could not be started. Project Dark Moon needs Windows 10 or 11.", L"Project Dark Moon", MB_ICONERROR);
        return 1;
    }
    applyWindowSize();
    ShowWindow(g_main, show);
    if (!g_settings.mute) sound::start();
    if (g_settings.layout.mode == layout::kSeparateWindows) openSecond();
    SetTimer(g_main, 1, 250, nullptr);
    updateMenu();
    updateTitle();
    redraw();

    ACCEL accels[] = {{FVIRTKEY | FCONTROL, 'O', cmOpen}, {FVIRTKEY, VK_F5, cmRun}, {FVIRTKEY, VK_PAUSE, cmPause}, {FVIRTKEY | FCONTROL, 'R', cmReset},
                      {FVIRTKEY, VK_F12, cmScreenshot}, {FVIRTKEY | FALT, VK_RETURN, cmFullscreen}, {FVIRTKEY, VK_F11, cmFullscreen},
                      // (the same while Shift, the B button, is held)
                      {FVIRTKEY | FSHIFT, VK_F5, cmRun}, {FVIRTKEY | FSHIFT, VK_PAUSE, cmPause}, {FVIRTKEY | FSHIFT, VK_F12, cmScreenshot},
                      {FVIRTKEY | FALT | FSHIFT, VK_RETURN, cmFullscreen}, {FVIRTKEY | FSHIFT, VK_F11, cmFullscreen}};
    HACCEL table = CreateAcceleratorTableW(accels, sizeof accels / sizeof *accels);

    // Ready to play from a double click: run the game, or find and import the cartridge image first. A test run that takes
    // a screenshot does this only with --run, and never asks for an image.
    if (g_shotFrames < 0 || autorun) {
        if (core::isGameImported()) {
            runGame();
        } else {
            int images = 0;
            const fs::path found = cart::findImageNextToProgram(&images);
            if (images > 1) logf("%d cartridge images lie next to the program; the player picks one", images);
            if (!found.empty() || g_shotFrames < 0) openImage(found.wstring(), images > 1);
        }
    }

    MSG msg;
    while (!g_quit) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) g_quit = true;
            if (!TranslateAcceleratorW(g_main, table, &msg)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
        if (g_quit) break;
        if (IsIconic(g_main)) {
            MsgWaitForMultipleObjects(0, nullptr, FALSE, 50, QS_ALLINPUT);
            continue;
        }
        pollInput();
        redraw();  // Waits for the monitor's refresh, which paces the loop.
        if (g_shotFrames > 0 && (g_shotAfter ? GetTickCount64() >= g_shotAfter : --g_shotFrames == 0)) {
            g_shotFrames = 0;
            video::saveScreenshot(g_screenshotPath);
            DestroyWindow(g_main);
        }
    }
    sound::stop();
    video::shutdown();
    raiseThreadsForExit();
    return g_exitCode;
}
