// Small helpers for building classic Win32 dialog windows in code.
#pragma once
#include <windows.h>

#include <functional>
#include <string>

// A modal tool window with a fixed client size in pixels at 96 DPI. Subclass it and add
// controls in build(); layout coordinates are scaled for the monitor's DPI automatically.
class ToolWindow {
public:
    virtual ~ToolWindow() = default;
    void showModal(HWND owner, const wchar_t* title, int width, int height);

protected:
    virtual void build() = 0;
    virtual void onCommand(int id, int code) {}
    virtual bool onMessage(UINT msg, WPARAM wp, LPARAM lp, LRESULT& result) { return false; }

    HWND label(const wchar_t* text, int x, int y, int w, int h = 16);
    HWND group(const wchar_t* text, int x, int y, int w, int h);
    HWND button(const wchar_t* text, int id, int x, int y, int w, int h = 24, bool isDefault = false);
    HWND check(const wchar_t* text, int id, int x, int y, int w, bool checked);
    HWND combo(int id, int x, int y, int w, int listHeight = 240);
    HWND edit(const wchar_t* text, int id, int x, int y, int w, int h = 22, DWORD extraStyle = 0);
    // Not DestroyWindow(hwnd_): the owner has to be enabled first, or it falls behind another program's window.
    void close();

    int scale(int v) const { return MulDiv(v, dpi_, 96); }
    HWND hwnd_ = nullptr;

private:
    static LRESULT CALLBACK proc(HWND, UINT, WPARAM, LPARAM);
    HWND add(const wchar_t* cls, const wchar_t* text, DWORD style, int id, int x, int y, int w, int h);
    void enableOwner();
    HFONT font_ = nullptr;
    HWND owner_ = nullptr;  // disabled while the window is open
    int dpi_ = 96;
};

// Test runs show these windows their own way, without taking the focus.
extern void (*g_showToolWindow)(HWND);
// Called with true when a tool window opens and with false when it is closed again. The program pauses the game while
// one is open: the window's own message loop leaves the main window's picture and the controls alone meanwhile.
extern void (*g_toolWindowOpened)(bool open);
// Called after a window changed g_settings: puts the change into effect and saves it.
extern void (*g_settingsChanged)();

// Implemented in the individual tool windows.
void showVideoConfig(HWND owner);
void showLayoutConfig(HWND owner);
void showControllerConfig(HWND owner);
void showAudioConfig(HWND owner);
void showKeys(HWND owner);
void showGameInfo(HWND owner);
void showAbout(HWND owner);
void showSelfTest(HWND owner);
void toggleLogWindow(HWND owner);
void logWindowAppend(const char* line);
// Returns true when the game was imported successfully.
bool showImportWindow(HWND owner, const std::wstring& imagePath);
// Compiles the game's code for this PC (the game module of the game in that folder). Returns true when it is ready and
// was not cancelled; otherwise error says why, or is empty when the build was cancelled.
bool showBuildWindow(HWND owner, const std::wstring& gameFolder, std::string& error);
