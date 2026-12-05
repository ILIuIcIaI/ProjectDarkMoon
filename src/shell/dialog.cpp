#include "shell/dialog.h"

#include <commctrl.h>

void (*g_showToolWindow)(HWND);
void (*g_toolWindowOpened)(bool);

void ToolWindow::showModal(HWND owner, const wchar_t* title, int width, int height) {
    static bool registered = false;
    if (!registered) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"ProjectDarkMoonTool";
        RegisterClassW(&wc);
        registered = true;
    }
    dpi_ = owner ? GetDpiForWindow(owner) : 96;
    DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU;
    RECT rc{0, 0, scale(width), scale(height)};
    AdjustWindowRectExForDpi(&rc, style, FALSE, WS_EX_DLGMODALFRAME, dpi_);
    RECT ownerRc{};
    if (owner) GetWindowRect(owner, &ownerRc);
    int w = rc.right - rc.left, h = rc.bottom - rc.top;
    int x = ownerRc.left + (ownerRc.right - ownerRc.left - w) / 2, y = ownerRc.top + (ownerRc.bottom - ownerRc.top - h) / 2;
    hwnd_ = CreateWindowExW(WS_EX_DLGMODALFRAME, L"ProjectDarkMoonTool", title, style, x, y, w, h, owner, nullptr, GetModuleHandleW(nullptr), this);
    NONCLIENTMETRICSW ncm{sizeof ncm};
    SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0, dpi_);
    font_ = CreateFontIndirectW(&ncm.lfMessageFont);
    if (g_toolWindowOpened) g_toolWindowOpened(true);  // (before build(): the self-test window does its work there)
    build();
    owner_ = owner;
    if (owner) EnableWindow(owner, FALSE);
    if (g_showToolWindow) g_showToolWindow(hwnd_);
    else ShowWindow(hwnd_, SW_SHOW);
    MSG m{};
    while (IsWindow(hwnd_) && GetMessageW(&m, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(hwnd_, &m)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }
    // Left on WM_QUIT with the window still open: it is closed all the same and the quit is left for the main loop.
    if (IsWindow(hwnd_)) {
        close();
        if (m.message == WM_QUIT) PostQuitMessage((int)m.wParam);
    }
    enableOwner();  // in case the window could not be created
    if (owner && !g_showToolWindow) SetForegroundWindow(owner);
    DeleteObject(font_);
    if (g_toolWindowOpened) g_toolWindowOpened(false);
}

// Must come before DestroyWindow: while the owner is still disabled, Windows activates another program's window
// and the main window falls behind it. owner_ is cleared, so the owner is enabled only once.
void ToolWindow::enableOwner() {
    if (owner_) EnableWindow(owner_, TRUE);
    owner_ = nullptr;
}

void ToolWindow::close() {
    enableOwner();
    DestroyWindow(hwnd_);
}

LRESULT CALLBACK ToolWindow::proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)((CREATESTRUCTW*)lp)->lpCreateParams);
    auto* self = (ToolWindow*)GetWindowLongPtrW(h, GWLP_USERDATA);
    if (self) {
        // Destroyed without close(), for example together with its owner.
        if (msg == WM_DESTROY) self->enableOwner();
        LRESULT result = 0;
        if (self->onMessage(msg, wp, lp, result)) return result;
        // The X and Alt+F4. DefWindowProc would destroy the window while the owner is still disabled.
        if (msg == WM_CLOSE) {
            self->close();
            return 0;
        }
        if (msg == WM_COMMAND) {
            int id = LOWORD(wp);
            // Cancel and Close buttons, Esc and the X all close the window. (lParam is not checked: a button click
            // carries the button's handle there, Esc none.)
            if (id == IDCANCEL) {
                self->close();
                return 0;
            }
            // Enter: IsDialogMessage sends IDOK; it means the window's default button.
            if (id == IDOK && !lp) {
                HWND def = nullptr;
                for (HWND c = GetWindow(h, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT)) {
                    wchar_t cls[16];
                    GetClassNameW(c, cls, 16);
                    if (!_wcsicmp(cls, L"BUTTON") && (GetWindowLongW(c, GWL_STYLE) & 0x0F) == BS_DEFPUSHBUTTON && IsWindowEnabled(c)) def = c;
                }
                if (!def) return 0;
                id = GetDlgCtrlID(def);
                if (id == IDCANCEL) {
                    self->close();
                    return 0;
                }
            }
            self->onCommand(id, HIWORD(wp));
            return 0;
        }
    }
    return DefWindowProcW(h, msg, wp, lp);
}

HWND ToolWindow::add(const wchar_t* cls, const wchar_t* text, DWORD style, int id, int x, int y, int w, int h) {
    HWND c = CreateWindowExW(wcscmp(cls, L"EDIT") == 0 ? WS_EX_CLIENTEDGE : 0, cls, text, WS_CHILD | WS_VISIBLE | style, scale(x), scale(y), scale(w), scale(h), hwnd_, (HMENU)(INT_PTR)id, GetModuleHandleW(nullptr), nullptr);
    SendMessageW(c, WM_SETFONT, (WPARAM)font_, TRUE);
    return c;
}

HWND ToolWindow::label(const wchar_t* t, int x, int y, int w, int h) { return add(L"STATIC", t, 0, -1, x, y, w, h); }
HWND ToolWindow::group(const wchar_t* t, int x, int y, int w, int h) { return add(L"BUTTON", t, BS_GROUPBOX, -1, x, y, w, h); }
HWND ToolWindow::button(const wchar_t* t, int id, int x, int y, int w, int h, bool def) {
    return add(L"BUTTON", t, WS_TABSTOP | (def ? BS_DEFPUSHBUTTON : BS_PUSHBUTTON), id, x, y, w, h);
}
HWND ToolWindow::check(const wchar_t* t, int id, int x, int y, int w, bool checked) {
    HWND c = add(L"BUTTON", t, WS_TABSTOP | BS_AUTOCHECKBOX, id, x, y, w, 20);
    SendMessageW(c, BM_SETCHECK, checked ? BST_CHECKED : BST_UNCHECKED, 0);
    return c;
}
HWND ToolWindow::combo(int id, int x, int y, int w, int listHeight) { return add(L"COMBOBOX", L"", WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST, id, x, y, w, listHeight); }
HWND ToolWindow::edit(const wchar_t* t, int id, int x, int y, int w, int h, DWORD extra) {
    // A one-line field scrolls sideways as the text grows; a text of several lines wraps at the right edge instead.
    return add(L"EDIT", t, WS_TABSTOP | (extra & ES_MULTILINE ? 0 : ES_AUTOHSCROLL) | extra, id, x, y, w, h);
}
