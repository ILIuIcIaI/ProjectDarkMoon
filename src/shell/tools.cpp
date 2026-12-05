// The Config, Tools and Help windows.
#include <windows.h>

#include <commctrl.h>
#include <xinput.h>

#include <algorithm>
#include <cmath>
#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>

#include "common.h"
#include "core/build/builder.h"
#include "core/cart.h"
#include "core/crypto.h"
#include "shell/dialog.h"
#include "shell/settings.h"
#include "shell/video.h"

namespace {

enum { idOk = 100, idApply, idDefaults, idCombo1, idCombo2, idCombo3, idCombo4, idCombo5, idCheck1, idCheck2, idCheck3, idEdit1, idEdit2, idSlider, idBind = 200 };

void comboAdd(HWND c, const wchar_t* text) { SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)text); }
int comboGet(HWND c) { return (int)SendMessageW(c, CB_GETCURSEL, 0, 0); }
void comboSet(HWND c, int i) { SendMessageW(c, CB_SETCURSEL, i, 0); }
bool checked(HWND c) { return SendMessageW(c, BM_GETCHECK, 0, 0) == BST_CHECKED; }
void setChecked(HWND c, bool on) { SendMessageW(c, BM_SETCHECK, on ? BST_CHECKED : BST_UNCHECKED, 0); }
void settingsChanged() {
    if (g_settingsChanged) g_settingsChanged();
    else g_settings.save();
}

const wchar_t* const kFitNames[] = {L"Keep 3DS proportions", L"Stretch to window", L"Whole multiples (pixel perfect)"};
const wchar_t* const kSmoothNames[] = {L"Off (sharp pixels)", L"Light", L"Middle", L"Strong"};
const wchar_t* const kScaleNames[] = {L"Fit the window", L"1 x (400 x 240)", L"2 x (800 x 480)", L"3 x (1200 x 720)", L"4 x (1600 x 960)", L"5 x (2000 x 1200)", L"6 x (2400 x 1440)"};

const wchar_t* const kVideoHints[] = {
    L"Keep shows the screens in their own shape with bars around them. Stretch fills the window, whatever shape you drag it to. Whole multiples keeps every pixel the same size.",
    L"How soft the pixels look when the picture is enlarged. Off keeps them sharp, Light only smooths the edges between them, Strong hides the steps.",
    L"How finely the game is drawn. Higher looks sharper and needs a stronger graphics card. Fit the window picks what the window size needs, as far as this PC can draw it.",
    L"The size of the window's picture area. You can also drag the window to any size.",
};

class VideoWindow : public ToolWindow {
    HWND fit_, smoothing_, scale_, width_, height_, hint_;
    void select(const Settings& s) {
        comboSet(fit_, s.layout.fit);
        comboSet(smoothing_, s.smoothing);
        comboSet(scale_, s.renderScale);
        SetWindowTextW(width_, std::to_wstring(s.windowWidth).c_str());
        SetWindowTextW(height_, std::to_wstring(s.windowHeight).c_str());
    }
    void build() override {
        group(L"Picture", 10, 8, 380, 116);
        label(L"Picture shape:", 22, 32, 130);
        fit_ = combo(idCombo1, 160, 28, 215);
        for (auto n : kFitNames) comboAdd(fit_, n);
        label(L"Pixel smoothing:", 22, 62, 130);
        smoothing_ = combo(idCombo2, 160, 58, 215);
        for (auto n : kSmoothNames) comboAdd(smoothing_, n);
        label(L"Internal resolution:", 22, 92, 130);
        scale_ = combo(idCombo3, 160, 88, 215);
        for (auto n : kScaleNames) comboAdd(scale_, n);
        group(L"Window", 10, 132, 380, 56);
        label(L"Picture area:", 22, 156, 130);
        width_ = edit(L"", idEdit1, 160, 152, 96, 22, ES_NUMBER);
        label(L"x", 262, 156, 10);
        height_ = edit(L"", idEdit2, 279, 152, 96, 22, ES_NUMBER);
        label((L"Graphics: " + video::adapterName()).c_str(), 12, 196, 376);
        hint_ = label(L"Choices take effect with Apply or OK.", 12, 218, 376, 48);
        button(L"Defaults", idDefaults, 10, 276, 76);
        button(L"OK", idOk, 150, 276, 76, 24, true);
        button(L"Cancel", IDCANCEL, 232, 276, 76);
        button(L"Apply", idApply, 314, 276, 76);
        select(g_settings);
    }
    void apply() {
        g_settings.layout.fit = std::max(comboGet(fit_), 0);
        g_settings.smoothing = std::max(comboGet(smoothing_), 0);
        g_settings.renderScale = std::max(comboGet(scale_), 0);
        wchar_t b[16];
        GetWindowTextW(width_, b, 16);
        g_settings.windowWidth = std::clamp(_wtoi(b), 200, 16384);
        GetWindowTextW(height_, b, 16);
        g_settings.windowHeight = std::clamp(_wtoi(b), 120, 16384);
        settingsChanged();
    }
    void onCommand(int id, int code) override {
        if (code == CBN_SELCHANGE && id >= idCombo1 && id <= idCombo3) SetWindowTextW(hint_, kVideoHints[id - idCombo1]);
        if (code == EN_SETFOCUS && (id == idEdit1 || id == idEdit2)) SetWindowTextW(hint_, kVideoHints[3]);
        if (id == idDefaults) {
            Settings d;
            d.setDefaults();
            select(d);
        } else if (id == idApply) {
            apply();
        } else if (id == idOk) {
            apply();
            close();
        }
    }
};

const wchar_t* const kModeNames[] = {L"Stacked: top above bottom", L"Side by side: top left, bottom right", L"Large top screen, small bottom screen",
                                     L"Bottom screen in its own window", L"Single screen (Tab switches)"};
const wchar_t* const kCornerNames[] = {L"Top left", L"Top centre", L"Top right", L"Middle left", L"Middle right", L"Bottom left", L"Bottom centre", L"Bottom right", L"Where I dragged it"};
const wchar_t* const kGapNames[] = {L"None", L"Small", L"Large"};
const int kGaps[] = {0, 8, 24};

class LayoutWindow : public ToolWindow {
    HWND mode_, swap_, gap_, corner_, size_, sizeText_, border_, onTop_;
    void showSize() { SetWindowTextW(sizeText_, (std::to_wstring(SendMessageW(size_, TBM_GETPOS, 0, 0)) + L" %").c_str()); }
    void enable() {
        const int m = comboGet(mode_);
        EnableWindow(gap_, m == 0 || m == 1);
        for (HWND c : {corner_, size_, border_}) EnableWindow(c, m == 2);
        EnableWindow(onTop_, m == 3);
    }
    void select(const Settings& s) {
        comboSet(mode_, s.layout.mode);
        setChecked(swap_, s.layout.swap);
        comboSet(gap_, s.layout.gap >= 24 ? 2 : s.layout.gap > 0 ? 1 : 0);
        comboSet(corner_, s.layout.corner);
        SendMessageW(size_, TBM_SETPOS, TRUE, std::lround(s.layout.smallSize * 100));
        setChecked(border_, s.smallScreenBorder);
        setChecked(onTop_, s.secondOnTop);
        showSize();
        enable();
    }
    void build() override {
        group(L"Screens", 10, 8, 400, 86);
        label(L"Layout:", 22, 32, 110);
        mode_ = combo(idCombo1, 140, 28, 255);
        for (auto n : kModeNames) comboAdd(mode_, n);
        swap_ = check(L"Swap screens (the bottom screen takes the top screen's place)", idCheck1, 22, 60, 380, false);
        group(L"Stacked and side by side", 10, 100, 400, 52);
        label(L"Screen gap:", 22, 122, 110);
        gap_ = combo(idCombo2, 140, 118, 255);
        for (auto n : kGapNames) comboAdd(gap_, n);
        group(L"Small screen", 10, 158, 400, 118);
        label(L"Position:", 22, 182, 110);
        corner_ = combo(idCombo3, 140, 178, 255);
        for (auto n : kCornerNames) comboAdd(corner_, n);
        label(L"Size:", 22, 212, 110);
        size_ = CreateWindowExW(0, TRACKBAR_CLASSW, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | TBS_NOTICKS, scale(136), scale(208), scale(210), scale(26), hwnd_, (HMENU)idSlider, nullptr, nullptr);
        SendMessageW(size_, TBM_SETRANGE, TRUE, MAKELPARAM(15, 70));
        sizeText_ = label(L"", 352, 212, 50);
        border_ = check(L"Thin frame around it", idCheck2, 22, 244, 200, true);
        label(L"Tip: hold Ctrl and drag the small screen to move it, Ctrl + mouse wheel to resize it.", 12, 282, 396, 32);
        group(L"Own window", 10, 322, 400, 46);
        onTop_ = check(L"Keep the second screen's window above the main window", idCheck3, 22, 340, 380, true);
        button(L"Defaults", idDefaults, 10, 380, 76);
        button(L"OK", idOk, 170, 380, 76, 24, true);
        button(L"Cancel", IDCANCEL, 252, 380, 76);
        button(L"Apply", idApply, 334, 380, 76);
        select(g_settings);
    }
    void apply() {
        g_settings.layout.mode = std::max(comboGet(mode_), 0);
        g_settings.layout.swap = checked(swap_);
        g_settings.layout.gap = kGaps[std::max(comboGet(gap_), 0)];
        g_settings.layout.corner = std::max(comboGet(corner_), 0);
        g_settings.layout.smallSize = SendMessageW(size_, TBM_GETPOS, 0, 0) / 100.0f;
        g_settings.smallScreenBorder = checked(border_);
        g_settings.secondOnTop = checked(onTop_);
        settingsChanged();
    }
    void onCommand(int id, int code) override {
        if (id == idCombo1 && code == CBN_SELCHANGE) enable();
        if (id == idDefaults) {
            Settings d;
            d.setDefaults();
            select(d);
        } else if (id == idApply) {
            apply();
        } else if (id == idOk) {
            apply();
            close();
        }
    }
    bool onMessage(UINT msg, WPARAM, LPARAM, LRESULT&) override {
        if (msg == WM_HSCROLL) showSize();
        return false;
    }
};

}  // namespace

// In English like the rest of the program, whatever language Windows speaks.
std::wstring keyName(int vk) {
    static const struct {
        int vk;
        const wchar_t* name;
    } kNames[] = {
        {VK_SPACE, L"Space"}, {VK_RETURN, L"Enter"}, {VK_BACK, L"Backspace"}, {VK_TAB, L"Tab"}, {VK_ESCAPE, L"Esc"},
        {VK_LEFT, L"Left Arrow"}, {VK_RIGHT, L"Right Arrow"}, {VK_UP, L"Up Arrow"}, {VK_DOWN, L"Down Arrow"},
        {VK_SHIFT, L"Shift"}, {VK_LSHIFT, L"Left Shift"}, {VK_RSHIFT, L"Right Shift"}, {VK_CONTROL, L"Ctrl"},
        {VK_LCONTROL, L"Left Ctrl"}, {VK_RCONTROL, L"Right Ctrl"}, {VK_MENU, L"Alt"}, {VK_LMENU, L"Left Alt"},
        {VK_RMENU, L"Right Alt"}, {VK_CAPITAL, L"Caps Lock"}, {VK_INSERT, L"Insert"}, {VK_DELETE, L"Delete"},
        {VK_HOME, L"Home"}, {VK_END, L"End"}, {VK_PRIOR, L"Page Up"}, {VK_NEXT, L"Page Down"},
    };
    for (const auto& k : kNames)
        if (k.vk == vk) return k.name;
    if (vk >= VK_F1 && vk <= VK_F24) return L"F" + std::to_wstring(vk - VK_F1 + 1);
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return L"Num " + std::to_wstring(vk - VK_NUMPAD0);
    if ((vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z')) return std::wstring(1, (wchar_t)vk);
    wchar_t buf[64] = L"(none)";
    UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    if (vk) GetKeyNameTextW(sc << 16, buf, 64);
    return buf;
}

namespace {

std::wstring gamepadStatus() {
    for (DWORD i = 0; i < 4; i++) {
        XINPUT_STATE st{};
        if (XInputGetState(i, &st) == ERROR_SUCCESS) return L"A gamepad is connected" + std::wstring(i ? L" (as number " + std::to_wstring(i + 1) + L")." : L".");
    }
    return L"No XInput gamepad is connected right now.";
}

// One button per 3DS control: click it and press a key.
class ControllerWindow : public ToolWindow {
    HWND buttons_[kInputCount]{};
    HWND status_, xinput_, pad_;
    int waiting_ = -1;
    std::array<int, kInputCount> keys_{};
    void build() override {
        keys_ = g_settings.keys;
        group(L"Keyboard", 10, 8, 440, 280);
        for (int i = 0, v = 0; i < kInputCount; i++) {
            if (!offeredInput(i)) continue;
            const int col = v < 9 ? 0 : 1, row = v < 9 ? v : v - 9;
            v++;
            const int x = 22 + col * 215, y = 28 + row * 25;  // NOLINT
            label(inputName(i), x, y + 4, 96);
            buttons_[i] = button(keyName(keys_[i]).c_str(), int(idBind) + i, x + 98, y, 100, 23);
        }
        status_ = label(L"Click a button, then press the new key.", 22, 296, 420);
        group(L"Gamepad", 10, 316, 440, 64);
        xinput_ = check(L"Use an XInput gamepad (Xbox-style; buttons by position, as on a 3DS)", idCheck1, 22, 334, 420, g_settings.useXInput);
        pad_ = label(gamepadStatus().c_str(), 22, 358, 420);
        SetTimer(hwnd_, 2, 1000, nullptr);
        button(L"Defaults", idDefaults, 10, 390, 76);
        button(L"OK", idOk, 292, 390, 76, 24, true);
        button(L"Cancel", IDCANCEL, 374, 390, 76);
    }
    void onCommand(int id, int) override {
        if (id >= idBind && id < idBind + int(kInputCount)) {
            waiting_ = id - idBind;
            SetWindowTextW(status_, (L"Press a key for " + std::wstring(inputName(waiting_)) + L"... (Esc cancels)").c_str());
            SetFocus(hwnd_);
            for (int vk = 8; vk < 255; vk++) GetAsyncKeyState(vk);
            SetTimer(hwnd_, 1, 16, nullptr);
        } else if (id == idDefaults) {
            Settings d;
            d.setDefaults();
            keys_ = d.keys;
            for (int b = 0; b < kInputCount; b++)
                if (buttons_[b]) SetWindowTextW(buttons_[b], keyName(keys_[b]).c_str());
        } else if (id == idOk) {
            g_settings.keys = keys_;
            g_settings.useXInput = checked(xinput_);
            settingsChanged();
            close();
        }
    }
    bool onMessage(UINT msg, WPARAM wp, LPARAM, LRESULT&) override {
        if (msg == WM_TIMER && wp == 2) {
            SetWindowTextW(pad_, gamepadStatus().c_str());
            return true;
        }
        if (msg != WM_TIMER || waiting_ < 0) return false;
        for (int vk = 8; vk < 255; vk++) {
            if (vk == VK_LBUTTON || vk == VK_RBUTTON || vk == VK_MBUTTON || !(GetAsyncKeyState(vk) & 1)) continue;
            if (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU) continue;  // The left/right variant follows.
            if (vk != VK_ESCAPE) {
                keys_[waiting_] = vk;
                SetWindowTextW(buttons_[waiting_], keyName(vk).c_str());
            }
            waiting_ = -1;
            KillTimer(hwnd_, 1);
            SetWindowTextW(status_, L"Click a button, then press the new key.");
            break;
        }
        return true;
    }
};

// The volume of everything the game plays (the sound output scales the mixed sound by it). Cancel goes back to how it
// was. Levels for the music, the sound effects and the voices alone are not offered: the mixer cannot tell the game's
// sounds apart (settings.ini keeps the keys for them, unused).
class AudioWindow : public ToolWindow {
    HWND slider_{}, value_{};
    int old_ = 100;
    bool done_ = false;
    void build() override {
        old_ = g_settings.volume;
        group(L"Sound", 10, 8, 340, 58);
        label(L"Volume:", 22, 34, 96);
        slider_ = CreateWindowExW(0, TRACKBAR_CLASSW, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | TBS_NOTICKS, scale(120), scale(30), scale(176), scale(26), hwnd_, (HMENU)(INT_PTR)idSlider, nullptr, nullptr);
        SendMessageW(slider_, TBM_SETRANGE, TRUE, MAKELPARAM(0, 100));
        SendMessageW(slider_, TBM_SETPAGESIZE, 0, 10);
        SendMessageW(slider_, TBM_SETPOS, TRUE, g_settings.volume);
        value_ = label(L"", 302, 34, 44);
        showValue();
        button(L"Default", idDefaults, 10, 76, 76);
        button(L"OK", idOk, 192, 76, 76, 24, true);
        button(L"Cancel", IDCANCEL, 274, 76, 76);
    }
    void showValue() { SetWindowTextW(value_, (std::to_wstring(g_settings.volume) + L" %").c_str()); }
    void follow() {
        g_settings.volume = (int)SendMessageW(slider_, TBM_GETPOS, 0, 0);
        showValue();
    }
    void onCommand(int id, int) override {
        if (id == idDefaults) {
            SendMessageW(slider_, TBM_SETPOS, TRUE, 100);
            follow();
        }
        if (id != idOk) return;
        follow();
        done_ = true;
        settingsChanged();
        close();
    }
    bool onMessage(UINT msg, WPARAM, LPARAM, LRESULT&) override {
        if (msg == WM_HSCROLL) follow();
        if (msg == WM_DESTROY && !done_) g_settings.volume = old_;
        return false;
    }
};

class KeysWindow : public ToolWindow {
    void build() override {
        group(L"Keyboard", 10, 8, 440, 270);
        for (int i = 0, v = 0; i < kInputCount; i++) {
            if (!offeredInput(i)) continue;
            const int col = v < 9 ? 0 : 1, row = v < 9 ? v : v - 9;
            v++;
            const int x = 22 + col * 215, y = 30 + row * 24;
            label(inputName(i), x, y, 100);
            label(keyName(g_settings.keys[i]).c_str(), x + 104, y, 100);
        }
        label(L"Mouse: click the bottom screen to touch it. Ctrl + drag moves the small screen, Ctrl + wheel resizes it.", 12, 284, 436, 32);
        label(L"Program: F5 run (also after a pause), Pause pause, Ctrl+R reset, F12 screenshot, F11 or Alt+Enter fullscreen "
              L"(Esc leaves it), Ctrl+O open image.", 12, 318, 436, 48);
        button(L"Close", IDCANCEL, 374, 370, 76, 24, true);
    }
};

class AboutWindow : public ToolWindow {
    void build() override {
        label(L"Project Dark Moon 1.0.0", 16, 14, 360);
        label(L"An unofficial native Windows port for your own copy of\nLuigi's Mansion 2 / Dark Moon (3DS cartridge).", 16, 36, 360, 34);
        label(L"This program contains no game files. It is not affiliated\nwith or endorsed by Nintendo or Next Level Games.", 16, 76, 360, 34);
        button(L"OK", IDCANCEL, 300, 120, 76, 24, true);
    }
};

class GameInfoWindow : public ToolWindow {
    void build() override {
        std::wstring t;
        cart::Info i;
        if (cart::importedInfo(i)) {
            const cart::KnownBuild* k = cart::knownBuild(i.codeSha256);
            const std::wstring tested = k ? L"the tested " + std::wstring(k->name, k->name + strlen(k->name)) + L" build" : L"a version not tested yet";
            wchar_t b[1024];
            swprintf(b, 1024,
                     L"Game: %hs, %hs\r\nTitle ID: %016llX\r\nProgram: %hs\r\nSDK: %hs\r\nImported from: %ls\r\n\r\n"
                     L"Code: %llu KB, SHA-256\r\n  %hs\r\n  %ls\r\ntext 0x%08X (%u KB), rodata %u KB, data %u KB, bss %u KB\r\n\r\n"
                     L"Game files: %u, %llu MB",
                     i.productCode.c_str(), i.region.c_str(), (unsigned long long)i.titleId, i.appName.c_str(), i.sdkVersion.c_str(),
                     i.source.wstring().c_str(), (unsigned long long)(i.codeSize / 1024), i.codeSha256.c_str(),
                     tested.c_str(), i.textAddr, i.textSize / 1024,
                     i.roSize / 1024, i.dataSize / 1024, i.bssSize / 1024, i.romfsFiles, (unsigned long long)(i.romfsSize >> 20));
            t = b;
        } else {
            t = L"No game imported yet. Use File > Open Cartridge Image...";
        }
        edit(t.c_str(), idEdit1, 10, 10, 440, 250, ES_MULTILINE | ES_READONLY | WS_VSCROLL);
        button(L"Close", IDCANCEL, 374, 270, 76, 24, true);
    }
};

class SelfTestWindow : public ToolWindow {
    void build() override {
        std::wstring t;
        const std::string c = crypto::selfTest();
        t += L"SHA-256: " + (c.empty() ? std::wstring(L"passed") : L"FAILED (" + widen(c) + L")") + L"\r\n";
        const std::string i = cart::selfTest();
        t += L"Test images, import: " + (i.empty() ? std::wstring(L"passed") : L"FAILED (" + widen(i) + L")") + L"\r\n";
        logf("self-test: SHA-256 %s, import %s", c.empty() ? "passed" : c.c_str(), i.empty() ? "passed" : i.c_str());
        edit(t.c_str(), idEdit1, 10, 10, 400, 80, ES_MULTILINE | ES_READONLY);
        button(L"Close", IDCANCEL, 334, 100, 76, 24, true);
    }
};

class ImportWindow : public ToolWindow {
public:
    explicit ImportWindow(std::wstring image) : image_(std::move(image)) {}
    ~ImportWindow() override {
        if (worker_.joinable()) worker_.join();
    }
    bool ok() const { return ok_; }

private:
    std::wstring image_;
    std::thread worker_;
    std::atomic<u64> done_{0}, total_{1};
    std::atomic<bool> cancel_{false}, finished_{false};
    std::mutex mutex_;
    std::string stage_, error_;
    bool ok_ = false;
    HWND bar_, text_;
    enum { kTimer = 7 };

    void build() override {
        text_ = label(L"Checking the cartridge image...", 12, 12, 396, 20);
        bar_ = CreateWindowExW(0, PROGRESS_CLASSW, L"", WS_CHILD | WS_VISIBLE, scale(12), scale(38), scale(396), scale(20), hwnd_, nullptr, nullptr, nullptr);
        SendMessageW(bar_, PBM_SETRANGE32, 0, 1000);
        button(L"Cancel", IDCANCEL + 500, 332, 70, 76);
        SetTimer(hwnd_, kTimer, 100, nullptr);
        worker_ = std::thread([this] {
            std::string err;
            cart::Info info;
            bool ok = false;
            try {  // (as in Preparing the Game: whatever goes wrong is shown, it does not end the program)
                ok = cart::import(fs::path(image_), [this](u64 d, u64 t, const std::string& stage) {
                    done_ = d;
                    total_ = std::max<u64>(t, 1);
                    std::lock_guard l(mutex_);
                    stage_ = stage;
                    return !cancel_.load();
                }, info, err);
            } catch (const std::exception& x) {
                err = std::string("The import stopped: ") + x.what();
            } catch (...) {
                err = "The import stopped unexpectedly.";
            }
            std::lock_guard l(mutex_);
            ok_ = ok;
            error_ = err;
            finished_ = true;
        });
    }
    void onCommand(int id, int) override {
        if (id == IDCANCEL + 500) cancel_ = true;
    }
    bool onMessage(UINT msg, WPARAM wp, LPARAM, LRESULT&) override {
        // The X and Esc only ask the import to stop; the window closes once the worker has finished.
        if (msg == WM_CLOSE || (msg == WM_COMMAND && LOWORD(wp) == IDCANCEL)) {
            cancel_ = true;
            return true;
        }
        if (msg != WM_TIMER) return false;
        SendMessageW(bar_, PBM_SETPOS, (WPARAM)(done_ * 1000 / total_), 0);
        std::lock_guard l(mutex_);
        if (!stage_.empty()) SetWindowTextW(text_, (widen(stage_) + L"...").c_str());
        if (finished_) {
            KillTimer(hwnd_, kTimer);
            if (!ok_) {
                logf("import failed: %s", error_.c_str());
                // (a test run has nobody to click it away: the program ends there, see openImage)
                if (!g_settingsReadOnly) MessageBoxW(hwnd_, widen(error_).c_str(), L"Import failed", MB_ICONWARNING | MB_OK);
            }
            close();
        }
        return true;
    }
};

// Compiles the game's code for this PC (core/build/builder.h) on a thread of its own, the first time a version of the
// game is started and after an update of the program that compiles it differently.
class BuildWindow : public ToolWindow {
public:
    explicit BuildWindow(std::wstring game) : game_(std::move(game)) {}
    ~BuildWindow() override { stopWorker(); }
    // Once the window is closed: true when the module is ready and the build was not cancelled; otherwise error says why,
    // or is empty when it was cancelled (also when the window went with the program). A cancel that came too late to stop
    // the build still counts: the game does not start, and the module is kept for the next start.
    bool result(std::string& error) {
        stopWorker();
        error = ok_ || cancel_ ? std::string() : error_;
        return ok_ && !cancel_;
    }

private:
    std::wstring game_;
    std::thread worker_;
    ::build::Progress progress_;
    std::atomic<bool> cancel_{false}, finished_{false};
    std::string error_;
    bool ok_ = false;
    HWND bar_, text_, time_, cancelButton_;
    std::wstring shown_, shownTime_;
    std::chrono::steady_clock::time_point started_;
    enum { kTimer = 7, idCancelBuild = IDCANCEL + 500 };

    // The time since the build began: on a slow PC it takes minutes, and the count of compiled files stands still for a
    // while when many compile at once.
    std::wstring timeText() const {
        const long long s = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - started_).count();
        wchar_t t[48];
        swprintf(t, 48, L"Time so far: %lld:%02lld", s / 60, s % 60);
        return t;
    }

    // Waits for the build, stopping it first when it still runs (the window was closed with the program): its compilers
    // end, and the files compiled so far are kept for the next start.
    void stopWorker() {
        if (!finished_) cancel_ = true;
        if (worker_.joinable()) worker_.join();
    }
    void build() override {
        started_ = std::chrono::steady_clock::now();
        shown_ = widen(progress_.text());
        text_ = label(shown_.c_str(), 12, 12, 396, 20);
        shownTime_ = timeText();
        time_ = label(shownTime_.c_str(), 12, 74, 300, 20);
        bar_ = CreateWindowExW(0, PROGRESS_CLASSW, L"", WS_CHILD | WS_VISIBLE, scale(12), scale(38), scale(396), scale(20), hwnd_, nullptr, nullptr, nullptr);
        SendMessageW(bar_, PBM_SETRANGE32, 0, 1000);
        cancelButton_ = button(L"Cancel", idCancelBuild, 332, 70, 76);
        SetTimer(hwnd_, kTimer, 100, nullptr);
        worker_ = std::thread([this] {
            std::string error;
            bool ok = false;
            try {  // (a file call that fails in a way the builder does not expect must not end the program)
                ok = ::build::build(fs::path(game_), progress_, cancel_, error);
            } catch (const std::exception& x) {
                error = std::string("The build stopped: ") + x.what();
            } catch (...) {
                error = "The build stopped unexpectedly.";
            }
            ok_ = ok;
            error_ = error;
            finished_ = true;
        });
    }
    // Compiling takes nearly all of the time, so the bar counts the files compiled.
    int position() const {
        const ::build::Stage stage = progress_.stage;
        if (stage == ::build::Stage::Linking || stage == ::build::Stage::Done) return 1000;
        const u32 total = progress_.total;
        return stage == ::build::Stage::Compiling && total ? int(u64(progress_.done) * 1000 / total) : 0;
    }
    void cancel() {
        if (cancel_.exchange(true)) return;
        EnableWindow(cancelButton_, FALSE);
        SetWindowTextW(text_, L"Cancelling...");
    }
    void onCommand(int id, int) override {
        if (id == idCancelBuild) cancel();
    }
    bool onMessage(UINT msg, WPARAM wp, LPARAM, LRESULT&) override {
        // The X and Esc cancel as well; the window closes once the build has stopped.
        if (msg == WM_CLOSE || (msg == WM_COMMAND && LOWORD(wp) == IDCANCEL)) {
            cancel();
            return true;
        }
        if (msg != WM_TIMER) return false;
        if (finished_) {
            KillTimer(hwnd_, kTimer);
            close();
        } else if (!cancel_) {
            if (const std::wstring text = widen(progress_.text()); text != shown_) SetWindowTextW(text_, (shown_ = text).c_str());
            if (const std::wstring t = timeText(); t != shownTime_) SetWindowTextW(time_, (shownTime_ = t).c_str());
            SendMessageW(bar_, PBM_SETPOS, position(), 0);
        }
        return true;
    }
};

// Non-modal log window.
HWND g_logWnd, g_logEdit;
std::mutex g_logMutex;
std::string g_logBuffer;
// Esc hides the log window, as it closes the other tool windows (the window hands the keyboard to the text in it).
LRESULT CALLBACK logEditProc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR) {
    if (m == WM_KEYDOWN && w == VK_ESCAPE) {
        ShowWindow(g_logWnd, SW_HIDE);
        return 0;
    }
    return DefSubclassProc(h, m, w, l);
}
LRESULT CALLBACK logProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_SIZE) MoveWindow(g_logEdit, 0, 0, LOWORD(l), HIWORD(l), TRUE);
    if (m == WM_SETFOCUS && g_logEdit) {
        SetFocus(g_logEdit);
        return 0;
    }
    if (m == WM_CLOSE) {
        ShowWindow(h, SW_HIDE);
        return 0;
    }
    if (m == WM_TIMER) {
        std::string add;
        {
            std::lock_guard lock(g_logMutex);
            add.swap(g_logBuffer);
        }
        if (!add.empty()) {
            const int len = GetWindowTextLengthW(g_logEdit);
            SendMessageW(g_logEdit, EM_SETSEL, len, len);
            SendMessageW(g_logEdit, EM_REPLACESEL, FALSE, (LPARAM)widen(add).c_str());
        }
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

}  // namespace

void logWindowAppend(const char* line) {
    std::lock_guard lock(g_logMutex);
    if (g_logBuffer.size() < 256 * 1024) {
        g_logBuffer += line;
        g_logBuffer += "\r\n";
    }
}

void toggleLogWindow(HWND owner) {
    if (!g_logWnd) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = logProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"ProjectDarkMoonLog";
        RegisterClassW(&wc);
        g_logWnd = CreateWindowExW(WS_EX_TOOLWINDOW, L"ProjectDarkMoonLog", L"Log", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 640, 360, owner, nullptr, wc.hInstance, nullptr);
        g_logEdit = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL, 0, 0, 10, 10, g_logWnd, nullptr, nullptr, nullptr);
        SendMessageW(g_logEdit, WM_SETFONT, (WPARAM)GetStockObject(ANSI_FIXED_FONT), TRUE);
        SendMessageW(g_logEdit, EM_SETLIMITTEXT, 8 * 1024 * 1024, 0);
        SetWindowSubclass(g_logEdit, logEditProc, 1, 0);
        SetTimer(g_logWnd, 1, 200, nullptr);
        ShowWindow(g_logWnd, SW_SHOW);
        return;
    }
    ShowWindow(g_logWnd, IsWindowVisible(g_logWnd) ? SW_HIDE : SW_SHOW);
}

void (*g_settingsChanged)();

void showVideoConfig(HWND o) { VideoWindow w; w.showModal(o, L"Video Config", 400, 310); }
void showLayoutConfig(HWND o) { LayoutWindow w; w.showModal(o, L"Screen Layout Config", 420, 414); }
void showAudioConfig(HWND o) { AudioWindow w; w.showModal(o, L"Sound Config", 360, 110); }
void showControllerConfig(HWND o) { ControllerWindow w; w.showModal(o, L"Controller Config", 460, 424); }
void showKeys(HWND o) { KeysWindow w; w.showModal(o, L"Keyboard Layout", 460, 404); }
void showAbout(HWND o) { AboutWindow w; w.showModal(o, L"About Project Dark Moon", 390, 154); }
void showGameInfo(HWND o) { GameInfoWindow w; w.showModal(o, L"Game Information", 460, 304); }
void showSelfTest(HWND o) { SelfTestWindow w; w.showModal(o, L"Self-Test", 420, 134); }
bool showImportWindow(HWND o, const std::wstring& image) {
    ImportWindow w(image);
    w.showModal(o, L"Import Game", 420, 104);
    return w.ok();
}
bool showBuildWindow(HWND o, const std::wstring& game, std::string& error) {
    BuildWindow w(game);
    w.showModal(o, L"Preparing the Game", 420, 104);
    return w.result(error);
}
