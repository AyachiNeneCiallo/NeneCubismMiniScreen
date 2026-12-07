#include "TrayIcon.hpp"
#include "Common.hpp"

#include <cstring>

namespace
{
    const wchar_t* kTrayWindowClass = L"NeneCubismTrayWindow";
    const UINT kTrayCallbackMessage = WM_APP + 1;
    const UINT kTrayIconId = 1;

    // The tooltip is refreshed every second, but that only proves the shell
    // accepted a change, not that the icon is visible. Re-assert the whole
    // registration once in a while as a belt-and-braces keep-alive, for shell
    // states that drop the icon without telling the app.
    const unsigned long long kKeepAliveIntervalMs = 5 * 60 * 1000;

    enum MenuCommand
    {
        kCmdToggleWindow = 40001,
        kCmdToggleLock = 40002,
        kCmdToggleAutostart = 40003,
        kCmdExit = 40004,
        kCmdToggleTopmost = 40005
    };

    void CopyTip(wchar_t (&dest)[128], const std::wstring& text)
    {
        wcsncpy_s(dest, text.c_str(), _TRUNCATE);
    }
}

TrayIcon::TrayIcon()
{
}

TrayIcon::~TrayIcon()
{
    Destroy();
}

bool TrayIcon::Create(HINSTANCE instance, HWND mainWindow, HICON icon,
                      const std::wstring& tooltip)
{
    if (_added)
    {
        return true;
    }
    _mainWindow = mainWindow;
    _icon = icon;

    WNDCLASSEXW windowClass = {};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = TrayIcon::WindowProc;
    windowClass.hInstance = instance;
    windowClass.lpszClassName = kTrayWindowClass;
    if (RegisterClassExW(&windowClass) != 0)
    {
        _classRegistered = true;
    }
    else if (GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
    {
        LogMsg("[tray] RegisterClassEx failed: %lu", GetLastError());
        return false;
    }

    _hwnd = CreateWindowExW(0, kTrayWindowClass, L"", 0, 0, 0, 0, 0,
                            HWND_MESSAGE, nullptr, instance, this);
    if (!_hwnd)
    {
        LogMsg("[tray] message window creation failed: %lu", GetLastError());
        return false;
    }

    _nid.cbSize = sizeof(_nid);
    _nid.hWnd = _hwnd;
    _nid.uID = kTrayIconId;
    _nid.uFlags = _flags;
    _nid.uCallbackMessage = kTrayCallbackMessage;
    _nid.hIcon = icon ? icon : LoadIconW(instance, MAKEINTRESOURCEW(1));
    CopyTip(_nid.szTip, tooltip);

    if (AddIcon(true))
    {
        LogMsg("[tray] icon added (hwnd=%p)", _hwnd);
        return true;
    }
    return false;
}

// Explorer may still be starting when this app auto-starts with Windows, and
// it is briefly unavailable right after a restart, so retry a few times.
// Re-additions from the message loop pass allowRetries=false: they must never
// block rendering for a second, the periodic poll retries instead.
//
// This shell answers NIM_ADD with E_FAIL when an icon for the same
// (hWnd, uID) pair is already registered, so a failed add is not a failure:
// it is checked against NIM_MODIFY before anything is torn down.
bool TrayIcon::AddIcon(bool allowRetries)
{
    if (!_hwnd)
    {
        return false;
    }
    // NIM_ADD needs the icon and callback flags; the liveness probe leaves
    // uFlags at NIF_TIP, and a tip-only add must not be used here.
    _nid.uFlags = _flags;
    DWORD lastError = ERROR_SUCCESS;
    const int attempts = allowRetries ? 5 : 1;
    for (int attempt = 0; attempt < attempts; ++attempt)
    {
        SetLastError(ERROR_SUCCESS);
        if (Shell_NotifyIconW(NIM_ADD, &_nid) != FALSE)
        {
            return MarkAdded();
        }
        lastError = GetLastError();

        // Already registered (E_FAIL from the add above): the icon is there,
        // which is all this function promises.
        SetLastError(ERROR_SUCCESS);
        if (Shell_NotifyIconW(NIM_MODIFY, &_nid) != FALSE)
        {
            return MarkAdded();
        }

        // Genuinely stale registration: clear it and start over.
        Shell_NotifyIconW(NIM_DELETE, &_nid);
        SetLastError(ERROR_SUCCESS);
        if (Shell_NotifyIconW(NIM_ADD, &_nid) != FALSE)
        {
            return MarkAdded();
        }
        lastError = GetLastError();
        if (attempt + 1 < attempts)
        {
            Sleep(200);
        }
    }
    LogMsg("[tray] Shell_NotifyIcon(NIM_ADD) failed (winerr=%lu)", lastError);
    _added = false;
    _lastReAddAttempt = GetTickCount64();
    return false;
}

bool TrayIcon::MarkAdded()
{
    _added = true;
    _lastReAddAttempt = GetTickCount64();
    _lastReAdd = _lastReAddAttempt;
    return true;
}

bool TrayIcon::ReAdd(bool allowRetries)
{
    if (!_hwnd)
    {
        return false;
    }
    // Mark it unregistered first: if the shell rejects the add, the periodic
    // poll keeps trying instead of believing the icon is still there.
    _added = false;
    if (!AddIcon(allowRetries))
    {
        return false;
    }
    LogMsg("[tray] icon (re)registered (hwnd=%p)", _hwnd);
    return true;
}

void TrayIcon::Refresh()
{
    if (!_added || !_hwnd)
    {
        return;
    }
    _nid.uFlags = _flags;
    SetLastError(ERROR_SUCCESS);
    if (Shell_NotifyIconW(NIM_MODIFY, &_nid) == FALSE)
    {
        LogMsg("[tray] Shell_NotifyIcon(NIM_MODIFY) failed (winerr=%lu); re-adding",
               GetLastError());
        ReAdd();
    }
}

// Called about once a second from the render loop: cheap liveness probe, the
// slow keep-alive, and the retry loop for a registration the shell rejected
// (which happens while Explorer is still coming up).
void TrayIcon::Poll()
{
    if (!_hwnd)
    {
        return;
    }
    const unsigned long long now = GetTickCount64();
    if (!_added)
    {
        if (now - _lastReAddAttempt >= 1000)
        {
            ReAdd();
        }
        return;
    }
    if (now - _lastReAdd >= kKeepAliveIntervalMs)
    {
        // Keep-alive must be a modify, not a re-add: NIM_ADD fails with
        // E_FAIL on an icon that already exists, and a pointless
        // delete/add cycle would make the icon blink.
        Refresh();
        _lastReAdd = now;
        return;
    }
    // A tip-only NIM_MODIFY is the cheapest probe: it fails once the shell has
    // forgotten the icon (Explorer restart, notification-area rebuild), which
    // is the cue to register again.
    _nid.uFlags = NIF_TIP;
    SetLastError(ERROR_SUCCESS);
    if (Shell_NotifyIconW(NIM_MODIFY, &_nid) == FALSE)
    {
        LogMsg("[tray] NIM_MODIFY failed (winerr=%lu); re-adding icon",
               GetLastError());
        ReAdd();
    }
}

void TrayIcon::Destroy()
{
    if (_added)
    {
        Shell_NotifyIconW(NIM_DELETE, &_nid);
        _added = false;
        LogMsg("[tray] icon removed");
    }
    if (_hwnd)
    {
        DestroyWindow(_hwnd);
        _hwnd = nullptr;
    }
    if (_classRegistered)
    {
        if (GetModuleHandleW(nullptr))
        {
            UnregisterClassW(kTrayWindowClass, GetModuleHandleW(nullptr));
        }
        _classRegistered = false;
    }
}

void TrayIcon::SetTooltip(const std::wstring& tooltip)
{
    // Only records the text: Poll() pushes it together with the liveness
    // check, so the shell sees one message per second instead of two.
    if (!_hwnd)
    {
        return;
    }
    CopyTip(_nid.szTip, tooltip);
}

LRESULT CALLBACK TrayIcon::WindowProc(HWND hwnd, UINT message, WPARAM wParam,
                                      LPARAM lParam)
{
    TrayIcon* tray = reinterpret_cast<TrayIcon*>(
        GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE && tray == nullptr)
    {
        const CREATESTRUCTW* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        tray = reinterpret_cast<TrayIcon*>(create->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(tray));
    }
    if (tray != nullptr)
    {
        return tray->HandleMessage(hwnd, message, wParam, lParam);
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

LRESULT TrayIcon::HandleMessage(HWND hwnd, UINT message, WPARAM wParam,
                                LPARAM lParam)
{
    // Belt-and-braces: this window is message-only and therefore never gets
    // broadcasts, so in practice main.cpp forwards TaskbarCreated here. The
    // check costs nothing and keeps the tray working if this window is ever
    // turned into a regular hidden top-level window.
    if (_taskbarCreated == 0)
    {
        _taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    }
    if (message != 0 && message == _taskbarCreated)
    {
        ReAdd();
        return 0;
    }

    switch (message)
    {
    case WM_COMMAND:
        HandleCommand(LOWORD(wParam));
        return 0;
    case kTrayCallbackMessage:
    {
        const UINT event = static_cast<UINT>(LOWORD(lParam));
        if (event == WM_LBUTTONUP)
        {
            // Single click toggles, but a double click must end with the
            // window shown. Suppress the hide that would otherwise follow the
            // double-click's second button-up.
            const unsigned long long now = GetTickCount64();
            const bool visible = isWindowVisible && isWindowVisible();
            if (!visible)
            {
                if (onShowWindow) onShowWindow();
            }
            else if (now - _lastLeftClick > 400)
            {
                if (onHideWindow) onHideWindow();
            }
            _lastLeftClick = now;
        }
        else if (event == WM_LBUTTONDBLCLK)
        {
            if (onShowWindow) onShowWindow();
        }
        else if (event == WM_RBUTTONUP || event == WM_CONTEXTMENU)
        {
            ShowContextMenu();
        }
        return 0;
    }
    case WM_DESTROY:
        return 0;
    default:
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
}

void TrayIcon::ShowContextMenu()
{
    const bool visible = isWindowVisible && isWindowVisible();
    const bool locked = isLocked && isLocked();
    // Re-read the real window state every time the menu opens, so the check
    // mark always matches the actual WS_EX_TOPMOST bit.
    const bool topmost = isTopmost && isTopmost();
    const bool autostart = isAutostart && isAutostart();

    HMENU menu = CreatePopupMenu();
    if (!menu)
    {
        return;
    }
    AppendMenuW(menu, MF_STRING | (visible ? MF_CHECKED : 0), kCmdToggleWindow,
                visible ? L"隐藏窗口" : L"显示窗口");
    AppendMenuW(menu, MF_STRING | (locked ? MF_CHECKED : 0), kCmdToggleLock,
                L"锁定模型");
    AppendMenuW(menu, MF_STRING | (topmost ? MF_CHECKED : 0), kCmdToggleTopmost,
                L"置顶显示");
    AppendMenuW(menu, MF_STRING | (autostart ? MF_CHECKED : 0), kCmdToggleAutostart,
                L"开机启动");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCmdExit, L"退出");

    POINT cursor = {};
    GetCursorPos(&cursor);
    // The menu owner is the message-only window; make the main window
    // foreground first so clicking elsewhere closes the popup as usual.
    if (_mainWindow)
    {
        SetForegroundWindow(_mainWindow);
    }
    TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_LEFTALIGN, cursor.x, cursor.y,
                   0, _hwnd, nullptr);
    PostMessageW(_hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

void TrayIcon::HandleCommand(int commandId)
{
    switch (commandId)
    {
    case kCmdToggleWindow:
    {
        const bool visible = isWindowVisible && isWindowVisible();
        if (visible)
        {
            if (onHideWindow) onHideWindow();
        }
        else if (onShowWindow)
        {
            onShowWindow();
        }
        break;
    }
    case kCmdToggleLock:
        if (onToggleLock) onToggleLock();
        break;
    case kCmdToggleTopmost:
        if (onToggleTopmost) onToggleTopmost();
        break;
    case kCmdToggleAutostart:
        if (onToggleAutostart) onToggleAutostart();
        break;
    case kCmdExit:
        if (onExit) onExit();
        break;
    default:
        break;
    }
}
