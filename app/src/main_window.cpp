#include "main_window.h"

#include <commctrl.h>
#include <shellapi.h>

#include <algorithm>
#include <cstdio>
#include <cwchar>

namespace scf::app {
namespace {

constexpr const wchar_t* kWindowClassName = kMainWindowClassName;
constexpr const wchar_t* kWindowTitle = L"SteamVR 控制器冻结工具";

constexpr int kClientLogicalWidth = 520;
constexpr int kClientLogicalHeight = 650;

constexpr UINT_PTR kTimerRefreshUi = 1;
constexpr UINT_PTR kTimerDebounceConfig = 2;
constexpr UINT kTrayIconId = 1;
constexpr UINT kMsgTrayIcon = WM_APP + 101;

constexpr int kHotkeyCountdown = 1;
constexpr int kHotkeyFreeze = 2;
constexpr int kHotkeyUnfreeze = 3;
constexpr int kHotkeyToggleJoystickLock = 4;

enum ControlId : WORD {
    IDC_RAD_BOTH = 1001,
    IDC_RAD_LEFT = 1002,
    IDC_RAD_RIGHT = 1003,
    IDC_EDIT_COUNTDOWN = 1004,
    IDC_BTN_PRESET_3 = 1005,
    IDC_BTN_PRESET_5 = 1006,
    IDC_BTN_PRESET_10 = 1007,
    IDC_BTN_PRESET_30 = 1008,
    IDC_BTN_START_COUNTDOWN = 1009,
    IDC_BTN_FREEZE_NOW = 1010,
    IDC_BTN_UNFREEZE_ALL = 1011,
    IDC_CHK_DASHBOARD_BYPASS = 1012,
    IDC_CHK_SPACE_DRAG = 1013,
    IDC_CHK_IDLE_FREEZE = 1014,
    IDC_EDIT_IDLE_SECONDS = 1015,
    IDC_BTN_OPEN_LOGS = 1016,
    IDC_CHK_LOCK_JOYSTICK_FROZEN = 1017,
    IDC_CHK_LOCK_JOYSTICK_ALWAYS = 1018,

    IDM_TRAY_SHOW = 2001,
    IDM_TRAY_COUNTDOWN = 2002,
    IDM_TRAY_FREEZE = 2003,
    IDM_TRAY_UNFREEZE = 2004,
    IDM_TRAY_EXIT = 2005,
    IDM_TRAY_TOGGLE_JOYSTICK_LOCK = 2006,
};

constexpr COLORREF kBgColor = RGB(246, 248, 251);
constexpr COLORREF kTextPrimary = RGB(30, 41, 59);
constexpr COLORREF kTextMuted = RGB(100, 116, 139);
constexpr COLORREF kColorGreen = RGB(5, 150, 105);
constexpr COLORREF kColorBlue = RGB(37, 99, 235);
constexpr COLORREF kColorAmber = RGB(217, 119, 6);
constexpr COLORREF kColorRed = RGB(220, 38, 38);
constexpr COLORREF kColorPurple = RGB(124, 58, 237);

UINT QueryDpiForWindow(HWND hwnd) {
    using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
    const auto fn = reinterpret_cast<GetDpiForWindowFn>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow")));
    if (fn && hwnd) {
        const UINT dpi = fn(hwnd);
        if (dpi > 0) {
            return dpi;
        }
    }
    HDC hdc = GetDC(hwnd);
    const int dpiX = hdc ? GetDeviceCaps(hdc, LOGPIXELSX) : 96;
    if (hdc) {
        ReleaseDC(hwnd, hdc);
    }
    return dpiX > 0 ? static_cast<UINT>(dpiX) : 96u;
}

void AdjustWindowRectForWindowDpi(RECT* rect, DWORD style, DWORD exStyle, UINT dpi) {
    using AdjustForDpiFn = BOOL(WINAPI*)(LPRECT, DWORD, BOOL, DWORD, UINT);
    const auto fn = reinterpret_cast<AdjustForDpiFn>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "AdjustWindowRectExForDpi")));
    if (fn) {
        fn(rect, style, FALSE, exStyle, dpi);
    } else {
        AdjustWindowRectEx(rect, style, FALSE, exStyle);
    }
}

HFONT CreateUiFont(UINT dpi, int pointSize, int weight) {
    const int height = -MulDiv(pointSize, static_cast<int>(dpi), 72);
    return CreateFontW(
        height,
        0,
        0,
        0,
        weight,
        FALSE,
        FALSE,
        FALSE,
        DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS,
        CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_SWISS,
        L"Microsoft YaHei UI");
}

std::wstring FormatFreezeMode(const scf::ipc::ControllerStatusInfo& info, COLORREF& outColor) {
    switch (info.mode) {
        case scf::ipc::FreezeMode::Running:
            outColor = kColorGreen;
            return L"正常";
        case scf::ipc::FreezeMode::Countdown: {
            outColor = kColorAmber;
            wchar_t buf[64] = {};
            const double sec = static_cast<double>(info.countdownRemainingMs) / 1000.0;
            swprintf(buf, std::size(buf), L"倒计时 %.1f 秒", sec);
            return buf;
        }
        case scf::ipc::FreezeMode::Frozen:
            outColor = kColorBlue;
            return L"已冻结";
        case scf::ipc::FreezeMode::DashboardBypass:
            outColor = kColorPurple;
            return L"菜单交互中(临时解冻)";
        default:
            outColor = kTextMuted;
            return L"未知";
    }
}

std::wstring FormatControllerLine(const scf::ipc::ControllerStatusInfo& info, COLORREF& outColor) {
    std::wstring modeText = FormatFreezeMode(info, outColor);
    if (info.joystickLocked != 0) {
        modeText += L" [摇杆已锁]";
    }
    const std::wstring serial = Utf8ToWide(info.serial, scf::ipc::kMaxSerialLength);
    if (serial.empty()) {
        return modeText;
    }
    return serial + L"  ·  " + modeText;
}

uint32_t ParseUintFromEdit(HWND edit, uint32_t fallback, uint32_t minVal, uint32_t maxVal) {
    wchar_t buf[32] = {};
    GetWindowTextW(edit, buf, static_cast<int>(std::size(buf)));
    wchar_t* endPtr = nullptr;
    const unsigned long val = wcstoul(buf, &endPtr, 10);
    if (endPtr == buf) {
        return fallback;
    }
    return std::clamp<uint32_t>(static_cast<uint32_t>(val), minVal, maxVal);
}

void DrawActionButton(const DRAWITEMSTRUCT* dis,
                      COLORREF baseColor,
                      COLORREF pressedColor,
                      const wchar_t* text,
                      HFONT font) {
    HDC hdc = dis->hDC;
    RECT rc = dis->rcItem;

    const bool disabled = (dis->itemState & ODS_DISABLED) != 0;
    const bool selected = (dis->itemState & ODS_SELECTED) != 0;
    const bool focused = (dis->itemState & ODS_FOCUS) != 0;

    // 先用父背景色擦除圆角边角
    HBRUSH bgBrush = CreateSolidBrush(kBgColor);
    FillRect(hdc, &rc, bgBrush);
    DeleteObject(bgBrush);

    COLORREF fill = disabled ? RGB(148, 163, 184) : (selected ? pressedColor : baseColor);
    HBRUSH fillBrush = CreateSolidBrush(fill);
    HPEN borderPen = CreatePen(PS_SOLID, focused ? 2 : 1, focused ? RGB(15, 23, 42) : fill);
    HGDIOBJ oldBrush = SelectObject(hdc, fillBrush);
    HGDIOBJ oldPen = SelectObject(hdc, borderPen);

    RoundRect(hdc, rc.left + 1, rc.top + 1, rc.right - 1, rc.bottom - 1, 10, 10);

    SelectObject(hdc, oldBrush);
    SelectObject(hdc, oldPen);
    DeleteObject(fillBrush);
    DeleteObject(borderPen);

    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, RGB(255, 255, 255));
    HGDIOBJ oldFont = SelectObject(hdc, font);
    DrawTextW(hdc, text, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(hdc, oldFont);
}

}  // namespace

MainWindow::MainWindow(HINSTANCE instance,
                       IpcClient& ipcClient,
                       OpenVrMonitor& monitor,
                       AppSettings settings,
                       bool autoExitOnSteamVrQuit)
    : instance_(instance),
      ipc_(ipcClient),
      monitor_(monitor),
      settings_(settings),
      taskbarCreatedMsg_(RegisterWindowMessageW(L"TaskbarCreated")),
      autoExitOnSteamVrQuit_(autoExitOnSteamVrQuit) {
    bgBrush_ = CreateSolidBrush(kBgColor);
}

MainWindow::~MainWindow() {
    RemoveTrayIcon();
    UnregisterGlobalHotkeys();
    if (fontNormal_) DeleteObject(fontNormal_);
    if (fontBold_) DeleteObject(fontBold_);
    if (fontButton_) DeleteObject(fontButton_);
    if (fontSmall_) DeleteObject(fontSmall_);
    if (bgBrush_) DeleteObject(bgBrush_);
}

int MainWindow::S(int logicalPx) const noexcept {
    return MulDiv(logicalPx, static_cast<int>(dpi_), 96);
}

bool MainWindow::Create(int nCmdShow, bool startMinimizedToTray) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &MainWindow::WindowProcSetup;
    wc.hInstance = instance_;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.hIconSm = LoadIconW(nullptr, IDI_APPLICATION);
    wc.hbrBackground = bgBrush_;
    wc.lpszClassName = kWindowClassName;

    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }

    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    const DWORD exStyle = 0;

    // 先以系统 DPI 计算初始尺寸
    dpi_ = QueryDpiForWindow(nullptr);
    RECT rect{0, 0, S(kClientLogicalWidth), S(kClientLogicalHeight)};
    AdjustWindowRectForWindowDpi(&rect, style, exStyle, dpi_);

    hwnd_ = CreateWindowExW(
        exStyle,
        kWindowClassName,
        kWindowTitle,
        style,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        rect.right - rect.left,
        rect.bottom - rect.top,
        nullptr,
        nullptr,
        instance_,
        this);

    if (!hwnd_) {
        return false;
    }

    // 校正当前显示器的精确 DPI
    const UINT actualDpi = QueryDpiForWindow(hwnd_);
    if (actualDpi != dpi_) {
        dpi_ = actualDpi;
        RECT adjusted{0, 0, S(kClientLogicalWidth), S(kClientLogicalHeight)};
        AdjustWindowRectForWindowDpi(&adjusted, style, exStyle, dpi_);
        SetWindowPos(
            hwnd_,
            nullptr,
            0,
            0,
            adjusted.right - adjusted.left,
            adjusted.bottom - adjusted.top,
            SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        RecreateFonts();
        LayoutControls();
    }

    if (startMinimizedToTray) {
        ShowWindow(hwnd_, SW_HIDE);
    } else {
        ShowWindow(hwnd_, nCmdShow);
        UpdateWindow(hwnd_);
    }
    return true;
}

int MainWindow::RunMessageLoop() {
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(hwnd_, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    return static_cast<int>(msg.wParam);
}

LRESULT CALLBACK MainWindow::WindowProcSetup(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        auto* self = static_cast<MainWindow*>(cs->lpCreateParams);
        self->hwnd_ = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&MainWindow::WindowProcThunk));
        return self->HandleMessage(msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK MainWindow::WindowProcThunk(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* self = reinterpret_cast<MainWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self) {
        return self->HandleMessage(msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void MainWindow::RecreateFonts() {
    if (fontNormal_) DeleteObject(fontNormal_);
    if (fontBold_) DeleteObject(fontBold_);
    if (fontButton_) DeleteObject(fontButton_);
    if (fontSmall_) DeleteObject(fontSmall_);

    fontNormal_ = CreateUiFont(dpi_, 10, FW_NORMAL);
    fontBold_ = CreateUiFont(dpi_, 10, FW_SEMIBOLD);
    fontButton_ = CreateUiFont(dpi_, 11, FW_BOLD);
    fontSmall_ = CreateUiFont(dpi_, 9, FW_NORMAL);

    auto applyFont = [](HWND h, HFONT f) {
        if (h && f) {
            SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(f), TRUE);
        }
    };

    applyFont(grpStatus_, fontBold_);
    applyFont(lblSteamVrTitle_, fontBold_);
    applyFont(lblSteamVrValue_, fontNormal_);
    applyFont(lblIpcTitle_, fontBold_);
    applyFont(lblIpcValue_, fontNormal_);
    applyFont(lblDashTitle_, fontBold_);
    applyFont(lblDashValue_, fontNormal_);
    applyFont(lblLeftTitle_, fontBold_);
    applyFont(lblLeftValue_, fontNormal_);
    applyFont(lblRightTitle_, fontBold_);
    applyFont(lblRightValue_, fontNormal_);
    applyFont(lblExtraTitle_, fontBold_);
    applyFont(lblExtraValue_, fontSmall_);

    applyFont(grpActions_, fontBold_);
    applyFont(lblTarget_, fontNormal_);
    applyFont(radBoth_, fontNormal_);
    applyFont(radLeft_, fontNormal_);
    applyFont(radRight_, fontNormal_);
    applyFont(lblCountdown_, fontNormal_);
    applyFont(editCountdown_, fontNormal_);
    applyFont(btnPreset3_, fontNormal_);
    applyFont(btnPreset5_, fontNormal_);
    applyFont(btnPreset10_, fontNormal_);
    applyFont(btnPreset30_, fontNormal_);
    applyFont(btnStartCountdown_, fontButton_);
    applyFont(btnFreezeNow_, fontButton_);
    applyFont(btnUnfreezeAll_, fontButton_);

    applyFont(grpSettings_, fontBold_);
    applyFont(chkDashboardBypass_, fontNormal_);
    applyFont(chkSpaceDrag_, fontNormal_);
    applyFont(chkIdleFreeze_, fontNormal_);
    applyFont(lblIdleThreshold_, fontNormal_);
    applyFont(editIdleSeconds_, fontNormal_);
    applyFont(lblIdleUnit_, fontNormal_);
    applyFont(chkLockJoystickWhenFrozen_, fontNormal_);
    applyFont(chkLockJoystickAlways_, fontNormal_);

    applyFont(lblHotkeys_, fontSmall_);
    applyFont(lblFeedback_, fontSmall_);
    applyFont(btnOpenLogs_, fontNormal_);
}

void MainWindow::CreateControls() {
    auto makeCtrl = [this](const wchar_t* cls,
                           const wchar_t* text,
                           DWORD style,
                           WORD id = 0,
                           DWORD exStyle = 0) {
        return CreateWindowExW(
            exStyle,
            cls,
            text,
            WS_CHILD | WS_VISIBLE | style,
            0,
            0,
            10,
            10,
            hwnd_,
            reinterpret_cast<HMENU>(static_cast<UINT_PTR>(id)),
            instance_,
            nullptr);
    };

    // 1. 连接与运行状态分组
    grpStatus_ = makeCtrl(L"BUTTON", L"连接与运行状态", BS_GROUPBOX);
    lblSteamVrTitle_ = makeCtrl(L"STATIC", L"SteamVR：", SS_LEFT);
    lblSteamVrValue_ = makeCtrl(L"STATIC", L"正在检测...", SS_LEFT | SS_ENDELLIPSIS);
    lblIpcTitle_ = makeCtrl(L"STATIC", L"驱动 IPC：", SS_LEFT);
    lblIpcValue_ = makeCtrl(L"STATIC", L"正在检测...", SS_LEFT | SS_ENDELLIPSIS);
    lblDashTitle_ = makeCtrl(L"STATIC", L"Dashboard：", SS_LEFT);
    lblDashValue_ = makeCtrl(L"STATIC", L"未打开", SS_LEFT | SS_ENDELLIPSIS);
    lblLeftTitle_ = makeCtrl(L"STATIC", L"左手柄：", SS_LEFT);
    lblLeftValue_ = makeCtrl(L"STATIC", L"等待驱动连接", SS_LEFT | SS_ENDELLIPSIS);
    lblRightTitle_ = makeCtrl(L"STATIC", L"右手柄：", SS_LEFT);
    lblRightValue_ = makeCtrl(L"STATIC", L"等待驱动连接", SS_LEFT | SS_ENDELLIPSIS);
    lblExtraTitle_ = makeCtrl(L"STATIC", L"其他设备：", SS_LEFT);
    lblExtraValue_ = makeCtrl(L"STATIC", L"无", SS_LEFT | SS_ENDELLIPSIS);

    // 2. 定时冻结操作分组
    grpActions_ = makeCtrl(L"BUTTON", L"定时冻结操作", BS_GROUPBOX);
    lblTarget_ = makeCtrl(L"STATIC", L"目标：", SS_LEFT);
    radBoth_ = makeCtrl(L"BUTTON", L"双手", BS_AUTORADIOBUTTON | WS_GROUP | WS_TABSTOP, IDC_RAD_BOTH);
    radLeft_ = makeCtrl(L"BUTTON", L"仅左手", BS_AUTORADIOBUTTON, IDC_RAD_LEFT);
    radRight_ = makeCtrl(L"BUTTON", L"仅右手", BS_AUTORADIOBUTTON, IDC_RAD_RIGHT);

    lblCountdown_ = makeCtrl(L"STATIC", L"倒计时(秒)：", SS_LEFT | WS_GROUP);
    editCountdown_ = makeCtrl(
        L"EDIT",
        L"5",
        ES_NUMBER | ES_CENTER | WS_TABSTOP,
        IDC_EDIT_COUNTDOWN,
        WS_EX_CLIENTEDGE);
    btnPreset3_ = makeCtrl(L"BUTTON", L"3秒", BS_PUSHBUTTON | WS_TABSTOP, IDC_BTN_PRESET_3);
    btnPreset5_ = makeCtrl(L"BUTTON", L"5秒", BS_PUSHBUTTON | WS_TABSTOP, IDC_BTN_PRESET_5);
    btnPreset10_ = makeCtrl(L"BUTTON", L"10秒", BS_PUSHBUTTON | WS_TABSTOP, IDC_BTN_PRESET_10);
    btnPreset30_ = makeCtrl(L"BUTTON", L"30秒", BS_PUSHBUTTON | WS_TABSTOP, IDC_BTN_PRESET_30);

    btnStartCountdown_ = makeCtrl(L"BUTTON", L"开始倒计时冻结", BS_OWNERDRAW | WS_TABSTOP, IDC_BTN_START_COUNTDOWN);
    btnFreezeNow_ = makeCtrl(L"BUTTON", L"立即冻结", BS_OWNERDRAW | WS_TABSTOP, IDC_BTN_FREEZE_NOW);
    btnUnfreezeAll_ = makeCtrl(L"BUTTON", L"全部解冻", BS_OWNERDRAW | WS_TABSTOP, IDC_BTN_UNFREEZE_ALL);

    // 3. 交互与高级设置分组
    grpSettings_ = makeCtrl(L"BUTTON", L"交互与高级设置", BS_GROUPBOX);
    chkDashboardBypass_ = makeCtrl(
        L"BUTTON",
        L"打开 SteamVR 菜单(Dashboard)时自动临时解冻（保持射线交互）",
        BS_AUTOCHECKBOX | WS_TABSTOP,
        IDC_CHK_DASHBOARD_BYPASS);
    chkSpaceDrag_ = makeCtrl(
        L"BUTTON",
        L"适配 Space Drag（保持相对 Playspace 锁定）",
        BS_AUTOCHECKBOX | WS_TABSTOP,
        IDC_CHK_SPACE_DRAG);
    chkIdleFreeze_ = makeCtrl(
        L"BUTTON",
        L"手柄静止自动冻结",
        BS_AUTOCHECKBOX | WS_TABSTOP,
        IDC_CHK_IDLE_FREEZE);
    lblIdleThreshold_ = makeCtrl(L"STATIC", L"静止时间：", SS_LEFT);
    editIdleSeconds_ = makeCtrl(
        L"EDIT",
        L"10",
        ES_NUMBER | ES_CENTER | WS_TABSTOP,
        IDC_EDIT_IDLE_SECONDS,
        WS_EX_CLIENTEDGE);
    lblIdleUnit_ = makeCtrl(L"STATIC", L"秒", SS_LEFT);
    chkLockJoystickWhenFrozen_ = makeCtrl(
        L"BUTTON",
        L"冻结手柄时同时锁定摇杆输入（防漂移）",
        BS_AUTOCHECKBOX | WS_TABSTOP,
        IDC_CHK_LOCK_JOYSTICK_FROZEN);
    chkLockJoystickAlways_ = makeCtrl(
        L"BUTTON",
        L"始终锁定摇杆输入（独立防漂移，按上方目标手生效）",
        BS_AUTOCHECKBOX | WS_TABSTOP,
        IDC_CHK_LOCK_JOYSTICK_ALWAYS);

    // 4. 底部热键、状态提示与打开日志目录
    lblHotkeys_ = makeCtrl(
        L"STATIC",
        L"热键: Ctrl+Shift+F 倒计时 | L 立即冻结 | U 解冻 | J 锁摇杆",
        SS_LEFT);
    lblFeedback_ = makeCtrl(L"STATIC", L"就绪", SS_LEFT | SS_ENDELLIPSIS);
    btnOpenLogs_ = makeCtrl(L"BUTTON", L"打开日志目录", BS_PUSHBUTTON | WS_TABSTOP, IDC_BTN_OPEN_LOGS);

    RecreateFonts();
    LayoutControls();
}

void MainWindow::LayoutControls() {
    auto place = [this](HWND h, int x, int y, int w, int ht) {
        if (h) {
            MoveWindow(h, S(x), S(y), S(w), S(ht), TRUE);
        }
    };

    // 1. 状态分组
    place(grpStatus_, 14, 10, 492, 194);
    place(lblSteamVrTitle_, 28, 36, 94, 24);
    place(lblSteamVrValue_, 122, 36, 368, 24);
    place(lblIpcTitle_, 28, 63, 94, 24);
    place(lblIpcValue_, 122, 63, 368, 24);
    place(lblDashTitle_, 28, 90, 94, 24);
    place(lblDashValue_, 122, 90, 368, 24);
    place(lblLeftTitle_, 28, 117, 94, 24);
    place(lblLeftValue_, 122, 117, 368, 24);
    place(lblRightTitle_, 28, 144, 94, 24);
    place(lblRightValue_, 122, 144, 368, 24);
    place(lblExtraTitle_, 28, 171, 94, 22);
    place(lblExtraValue_, 122, 171, 368, 22);

    // 2. 操作分组
    place(grpActions_, 14, 214, 492, 164);
    place(lblTarget_, 28, 242, 54, 24);
    place(radBoth_, 88, 240, 86, 26);
    place(radLeft_, 184, 240, 96, 26);
    place(radRight_, 290, 240, 96, 26);

    place(lblCountdown_, 28, 279, 88, 24);
    place(editCountdown_, 118, 276, 62, 28);
    place(btnPreset3_, 196, 274, 68, 32);
    place(btnPreset5_, 272, 274, 68, 32);
    place(btnPreset10_, 348, 274, 68, 32);
    place(btnPreset30_, 424, 274, 68, 32);

    place(btnStartCountdown_, 28, 316, 176, 48);
    place(btnFreezeNow_, 216, 316, 132, 48);
    place(btnUnfreezeAll_, 360, 316, 132, 48);

    // 3. 高级设置分组
    place(grpSettings_, 14, 388, 492, 188);
    place(chkDashboardBypass_, 28, 415, 464, 26);
    place(chkSpaceDrag_, 28, 445, 464, 26);
    place(chkIdleFreeze_, 28, 475, 174, 26);
    place(lblIdleThreshold_, 218, 477, 76, 24);
    place(editIdleSeconds_, 296, 474, 58, 28);
    place(lblIdleUnit_, 362, 477, 36, 24);
    place(chkLockJoystickWhenFrozen_, 28, 506, 464, 26);
    place(chkLockJoystickAlways_, 28, 536, 464, 26);

    // 4. 底部热键与日志按钮
    place(lblHotkeys_, 16, 586, 488, 20);
    place(lblFeedback_, 16, 613, 356, 24);
    place(btnOpenLogs_, 382, 607, 124, 32);
}

void MainWindow::ApplySettingsToControls() {
    updatingUi_ = true;

    SendMessageW(radBoth_, BM_SETCHECK, settings_.targetHand == scf::ipc::TargetHand::Both ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(radLeft_, BM_SETCHECK, settings_.targetHand == scf::ipc::TargetHand::Left ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(radRight_, BM_SETCHECK, settings_.targetHand == scf::ipc::TargetHand::Right ? BST_CHECKED : BST_UNCHECKED, 0);

    SetWindowTextW(editCountdown_, std::to_wstring(settings_.countdownSeconds).c_str());

    SendMessageW(chkDashboardBypass_, BM_SETCHECK, settings_.driverConfig.autoUnfreezeOnDashboard ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(chkSpaceDrag_, BM_SETCHECK, settings_.driverConfig.preservePlayspaceTransform ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(chkIdleFreeze_, BM_SETCHECK, settings_.driverConfig.idleAutoFreezeEnabled ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(chkLockJoystickWhenFrozen_, BM_SETCHECK, settings_.driverConfig.lockJoystickWhenFrozen ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(chkLockJoystickAlways_, BM_SETCHECK, settings_.driverConfig.lockJoystickAlways ? BST_CHECKED : BST_UNCHECKED, 0);

    SetWindowTextW(editIdleSeconds_, std::to_wstring(settings_.driverConfig.idleAutoFreezeSeconds).c_str());
    EnableWindow(editIdleSeconds_, settings_.driverConfig.idleAutoFreezeEnabled != 0);

    updatingUi_ = false;
}

void MainWindow::SetStatusLabel(HWND label, const std::wstring& text, COLORREF color) {
    COLORREF* slot = nullptr;
    if (label == lblSteamVrValue_) slot = &colSteamVr_;
    else if (label == lblIpcValue_) slot = &colIpc_;
    else if (label == lblDashValue_) slot = &colDash_;
    else if (label == lblLeftValue_) slot = &colLeft_;
    else if (label == lblRightValue_) slot = &colRight_;
    else if (label == lblExtraValue_) slot = &colExtra_;
    else if (label == lblFeedback_) slot = &colFeedback_;

    bool colorChanged = false;
    if (slot && *slot != color) {
        *slot = color;
        colorChanged = true;
    }

    wchar_t current[256] = {};
    GetWindowTextW(label, current, static_cast<int>(std::size(current)));
    if (text != current) {
        SetWindowTextW(label, text.c_str());
    } else if (colorChanged) {
        InvalidateRect(label, nullptr, TRUE);
    }
}

COLORREF MainWindow::LookupStaticColor(HWND hwnd) const noexcept {
    if (hwnd == lblSteamVrValue_) return colSteamVr_;
    if (hwnd == lblIpcValue_) return colIpc_;
    if (hwnd == lblDashValue_) return colDash_;
    if (hwnd == lblLeftValue_) return colLeft_;
    if (hwnd == lblRightValue_) return colRight_;
    if (hwnd == lblExtraValue_) return colExtra_;
    if (hwnd == lblFeedback_) return colFeedback_;
    if (hwnd == lblHotkeys_) return kTextMuted;
    return kTextPrimary;
}

void MainWindow::RefreshStatusView() {
    const MonitorSnapshot snap = monitor_.GetSnapshot();

    // 若用户在 VR 内 SteamVR Dashboard 面板修改了设置，同步刷新桌面端控件
    if (snap.sharedSettingsRevision != appliedSettingsRevision_ && !configDirty_) {
        appliedSettingsRevision_ = snap.sharedSettingsRevision;
        settings_ = snap.sharedSettings;
        ApplySettingsToControls();
    }

    // SteamVR 状态
    switch (snap.openVrState) {
        case OpenVrLinkState::Connected:
            SetStatusLabel(
                lblSteamVrValue_,
                snap.openVrDetail.empty() ? L"已连接" : snap.openVrDetail,
                snap.overlayAvailable ? kColorGreen : kColorAmber);
            break;
        case OpenVrLinkState::MissingDll:
            SetStatusLabel(lblSteamVrValue_, L"缺少 openvr_api.dll", kColorRed);
            break;
        case OpenVrLinkState::WaitingForSteamVr:
        default:
            SetStatusLabel(
                lblSteamVrValue_,
                snap.openVrDetail.empty() ? L"等待 SteamVR 启动" : snap.openVrDetail,
                kColorAmber);
            break;
    }

    // 驱动 IPC 状态
    if (snap.ipcConnected) {
        std::wstring ipcText = L"已连接";
        COLORREF ipcColor = kColorGreen;
        const auto& st = snap.driverStatus;
        if (st.poseHookActive && st.addedHookActive) {
            ipcText += L" (Host v" + std::to_wstring(st.hookedHostVersion);
            if (st.inputHookActive != 0) {
                ipcText += L" | Input v" + std::to_wstring(st.hookedInputVersion) +
                           L" | 摇杆轴: " + std::to_wstring(st.trackedJoystickAxisCount) + L")";
            } else {
                ipcText += L" | Input 未激活)";
                ipcColor = kColorAmber;
            }
        } else if (st.poseHookActive || st.addedHookActive) {
            ipcText += L" (Host 部分生效";
            if (st.inputHookActive != 0) {
                ipcText += L" | Input v" + std::to_wstring(st.hookedInputVersion) +
                           L" | 摇杆轴: " + std::to_wstring(st.trackedJoystickAxisCount) + L")";
            } else {
                ipcText += L" | Input 未激活)";
            }
            ipcColor = kColorAmber;
        } else {
            ipcText += L" (Hook 未激活)";
            ipcColor = kColorAmber;
        }
        SetStatusLabel(lblIpcValue_, ipcText, ipcColor);
    } else {
        SetStatusLabel(lblIpcValue_, L"未检测到驱动", kColorRed);
    }

    // Dashboard 状态
    if (snap.openVrState == OpenVrLinkState::Connected && snap.overlayAvailable) {
        SetStatusLabel(
            lblDashValue_,
            snap.dashboardVisible ? L"已打开（菜单射线临时解冻中）" : L"未打开",
            snap.dashboardVisible ? kColorPurple : kColorGreen);
    } else if (snap.ipcConnected && snap.driverStatus.dashboardVisible) {
        SetStatusLabel(lblDashValue_, L"已打开（驱动侧记录）", kColorPurple);
    } else {
        SetStatusLabel(lblDashValue_, L"未打开", kTextMuted);
    }

    // 控制器状态
    if (!snap.ipcConnected) {
        SetStatusLabel(lblLeftValue_, L"等待驱动连接", kTextMuted);
        SetStatusLabel(lblRightValue_, L"等待驱动连接", kTextMuted);
        SetStatusLabel(lblExtraValue_, L"无", kTextMuted);
    } else {
        bool hasLeft = false;
        bool hasRight = false;
        std::wstring extraSummary;
        const uint32_t count = std::min<uint32_t>(snap.driverStatus.controllerCount, scf::ipc::kMaxTrackedControllers);

        for (uint32_t i = 0; i < count; ++i) {
            const auto& c = snap.driverStatus.controllers[i];
            COLORREF modeColor = kTextPrimary;
            if (c.role == scf::ipc::ControllerRole::Left && !hasLeft) {
                hasLeft = true;
                SetStatusLabel(lblLeftValue_, FormatControllerLine(c, modeColor), modeColor);
            } else if (c.role == scf::ipc::ControllerRole::Right && !hasRight) {
                hasRight = true;
                SetStatusLabel(lblRightValue_, FormatControllerLine(c, modeColor), modeColor);
            } else {
                if (!extraSummary.empty()) {
                    extraSummary += L"  |  ";
                }
                extraSummary += FormatControllerLine(c, modeColor);
            }
        }

        if (!hasLeft) {
            SetStatusLabel(lblLeftValue_, L"未检测到左手柄", kTextMuted);
        }
        if (!hasRight) {
            SetStatusLabel(lblRightValue_, L"未检测到右手柄", kTextMuted);
        }
        if (extraSummary.empty()) {
            SetStatusLabel(lblExtraValue_, L"无", kTextMuted);
        } else {
            SetStatusLabel(lblExtraValue_, extraSummary, kColorBlue);
        }
    }

    // 操作提示过期后恢复热键占用警告或就绪提示
    if (hasActionFeedback_ && GetTickCount64() >= feedbackExpireTick_) {
        hasActionFeedback_ = false;
        if (!hotkeyWarning_.empty()) {
            SetStatusLabel(lblFeedback_, hotkeyWarning_, kColorAmber);
        } else {
            SetStatusLabel(lblFeedback_, L"就绪", kTextMuted);
        }
    }
}

void MainWindow::RegisterGlobalHotkeys() {
    std::wstring conflicts;
    auto tryReg = [this, &conflicts](int id, UINT vk, const wchar_t* label) {
        if (!RegisterHotKey(hwnd_, id, MOD_CONTROL | MOD_SHIFT | MOD_NOREPEAT, vk)) {
            if (!conflicts.empty()) {
                conflicts += L" / ";
            }
            conflicts += label;
        }
    };

    tryReg(kHotkeyCountdown, 'F', L"Ctrl+Shift+F");
    tryReg(kHotkeyFreeze, 'L', L"Ctrl+Shift+L");
    tryReg(kHotkeyUnfreeze, 'U', L"Ctrl+Shift+U");
    tryReg(kHotkeyToggleJoystickLock, 'J', L"Ctrl+Shift+J");

    if (!conflicts.empty()) {
        hotkeyWarning_ = L"部分全局热键被占用：" + conflicts;
        SetStatusLabel(lblFeedback_, hotkeyWarning_, kColorAmber);
    } else {
        hotkeyWarning_.clear();
    }
}

void MainWindow::UnregisterGlobalHotkeys() {
    if (!hwnd_) {
        return;
    }
    UnregisterHotKey(hwnd_, kHotkeyCountdown);
    UnregisterHotKey(hwnd_, kHotkeyFreeze);
    UnregisterHotKey(hwnd_, kHotkeyUnfreeze);
    UnregisterHotKey(hwnd_, kHotkeyToggleJoystickLock);
}

void MainWindow::AddTrayIcon() {
    if (!hwnd_) {
        return;
    }
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd_;
    nid.uID = kTrayIconId;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = kMsgTrayIcon;
    nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wcscpy(nid.szTip, kWindowTitle);
    trayAdded_ = (Shell_NotifyIconW(NIM_ADD, &nid) != FALSE);
}

void MainWindow::RemoveTrayIcon() {
    if (!trayAdded_ || !hwnd_) {
        return;
    }
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd_;
    nid.uID = kTrayIconId;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    trayAdded_ = false;
}

void MainWindow::ShowTrayContextMenu() {
    HMENU menu = CreatePopupMenu();
    if (!menu) {
        return;
    }
    AppendMenuW(menu, MF_STRING, IDM_TRAY_SHOW, L"显示窗口");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_TRAY_COUNTDOWN, L"倒计时冻结");
    AppendMenuW(menu, MF_STRING, IDM_TRAY_FREEZE, L"立即冻结");
    AppendMenuW(menu, MF_STRING, IDM_TRAY_UNFREEZE, L"全部解冻");
    const UINT joystickFlags =
        MF_STRING | (settings_.driverConfig.lockJoystickAlways ? MF_CHECKED : MF_UNCHECKED);
    AppendMenuW(menu, joystickFlags, IDM_TRAY_TOGGLE_JOYSTICK_LOCK, L"始终锁定摇杆（防漂移）");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_TRAY_EXIT, L"退出");

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd_);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN | TPM_LEFTALIGN, pt.x, pt.y, 0, hwnd_, nullptr);
    PostMessageW(hwnd_, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

void MainWindow::RestoreFromTray() {
    if (!hwnd_) {
        return;
    }
    if (IsIconic(hwnd_)) {
        ShowWindow(hwnd_, SW_RESTORE);
    } else {
        ShowWindow(hwnd_, SW_SHOW);
    }
    SetForegroundWindow(hwnd_);
}

scf::ipc::TargetHand MainWindow::ReadSelectedTargetHand() const {
    if (SendMessageW(radLeft_, BM_GETCHECK, 0, 0) == BST_CHECKED) {
        return scf::ipc::TargetHand::Left;
    }
    if (SendMessageW(radRight_, BM_GETCHECK, 0, 0) == BST_CHECKED) {
        return scf::ipc::TargetHand::Right;
    }
    return scf::ipc::TargetHand::Both;
}

uint32_t MainWindow::ReadCountdownSeconds(bool normalizeControl) {
    const uint32_t val = ParseUintFromEdit(editCountdown_, settings_.countdownSeconds, 1, 300);
    if (normalizeControl) {
        updatingUi_ = true;
        SetWindowTextW(editCountdown_, std::to_wstring(val).c_str());
        updatingUi_ = false;
    }
    return val;
}

uint32_t MainWindow::ReadIdleSeconds(bool normalizeControl) {
    const uint32_t val = ParseUintFromEdit(editIdleSeconds_, settings_.driverConfig.idleAutoFreezeSeconds, 1, 3600);
    if (normalizeControl) {
        updatingUi_ = true;
        SetWindowTextW(editIdleSeconds_, std::to_wstring(val).c_str());
        updatingUi_ = false;
    }
    return val;
}

void MainWindow::SaveAndPushSettings(bool pushToDriver) {
    configDirty_ = false;
    KillTimer(hwnd_, kTimerDebounceConfig);

    settings_.targetHand = ReadSelectedTargetHand();
    settings_.countdownSeconds = ReadCountdownSeconds(false);
    settings_.driverConfig.autoUnfreezeOnDashboard =
        (SendMessageW(chkDashboardBypass_, BM_GETCHECK, 0, 0) == BST_CHECKED) ? 1 : 0;
    settings_.driverConfig.preservePlayspaceTransform =
        (SendMessageW(chkSpaceDrag_, BM_GETCHECK, 0, 0) == BST_CHECKED) ? 1 : 0;
    settings_.driverConfig.idleAutoFreezeEnabled =
        (SendMessageW(chkIdleFreeze_, BM_GETCHECK, 0, 0) == BST_CHECKED) ? 1 : 0;
    settings_.driverConfig.idleAutoFreezeSeconds = ReadIdleSeconds(false);
    settings_.driverConfig.lockJoystickWhenFrozen =
        (SendMessageW(chkLockJoystickWhenFrozen_, BM_GETCHECK, 0, 0) == BST_CHECKED) ? 1 : 0;
    settings_.driverConfig.lockJoystickAlways =
        (SendMessageW(chkLockJoystickAlways_, BM_GETCHECK, 0, 0) == BST_CHECKED) ? 1 : 0;
    settings_.driverConfig.joystickLockTarget = static_cast<uint8_t>(settings_.targetHand);

    EnableWindow(editIdleSeconds_, settings_.driverConfig.idleAutoFreezeEnabled != 0);

    const bool saved = SaveSettings(settings_);
    monitor_.SetDesiredAppSettings(settings_);

    if (pushToDriver) {
        const IpcResult res = ipc_.SetConfig(settings_.driverConfig);
        if (res.connected && res.ok) {
            SetFeedback(L"设置已保存并同步到驱动", kColorGreen);
        } else if (res.connected) {
            SetFeedback(L"设置已保存，驱动拒绝配置：" + res.errorText, kColorRed);
        } else {
            SetFeedback(saved ? L"设置已保存（驱动连接后将自动同步）" : L"保存 config.ini 失败", saved ? kColorAmber : kColorRed);
        }
        monitor_.RequestRefresh();
    } else if (!saved) {
        SetFeedback(L"保存 config.ini 失败", kColorRed);
    }
}

void MainWindow::ExecuteStartCountdown() {
    if (configDirty_) {
        SaveAndPushSettings(true);
    }
    const scf::ipc::TargetHand target = ReadSelectedTargetHand();
    const uint32_t seconds = ReadCountdownSeconds(true);
    settings_.targetHand = target;
    settings_.countdownSeconds = seconds;
    settings_.driverConfig.joystickLockTarget = static_cast<uint8_t>(target);
    SaveSettings(settings_);
    monitor_.SetDesiredAppSettings(settings_);

    const IpcResult res = ipc_.StartCountdown(target, seconds * 1000u);
    if (res.connected && res.ok) {
        SetFeedback(L"已启动 " + std::to_wstring(seconds) + L" 秒倒计时冻结", kColorGreen);
    } else if (res.connected) {
        SetFeedback(L"启动倒计时失败：" + res.errorText, kColorRed);
    } else {
        SetFeedback(L"未连接到驱动：" + res.errorText, kColorRed);
    }
    monitor_.RequestRefresh();
}

void MainWindow::ExecuteFreezeNow() {
    const scf::ipc::TargetHand target = ReadSelectedTargetHand();
    settings_.targetHand = target;
    settings_.driverConfig.joystickLockTarget = static_cast<uint8_t>(target);
    SaveSettings(settings_);
    monitor_.SetDesiredAppSettings(settings_);

    const IpcResult res = ipc_.FreezeNow(target);
    if (res.connected && res.ok) {
        SetFeedback(L"已发送立即冻结指令", kColorBlue);
    } else if (res.connected) {
        SetFeedback(L"立即冻结失败：" + res.errorText, kColorRed);
    } else {
        SetFeedback(L"未连接到驱动：" + res.errorText, kColorRed);
    }
    monitor_.RequestRefresh();
}

void MainWindow::ExecuteUnfreezeAll() {
    const IpcResult res = ipc_.Unfreeze(scf::ipc::TargetHand::Both);
    if (res.connected && res.ok) {
        SetFeedback(L"已发送全部解冻指令", kColorGreen);
    } else if (res.connected) {
        SetFeedback(L"解冻失败：" + res.errorText, kColorRed);
    } else {
        SetFeedback(L"未连接到驱动：" + res.errorText, kColorRed);
    }
    monitor_.RequestRefresh();
}

void MainWindow::ExecuteToggleJoystickLock() {
    const bool nextLocked = (settings_.driverConfig.lockJoystickAlways == 0);
    settings_.driverConfig.lockJoystickAlways = nextLocked ? 1 : 0;

    updatingUi_ = true;
    SendMessageW(chkLockJoystickAlways_, BM_SETCHECK, nextLocked ? BST_CHECKED : BST_UNCHECKED, 0);
    updatingUi_ = false;

    SaveAndPushSettings(true);
}

void MainWindow::OpenLogsDirectory() {
    const std::wstring dir = GetDataDirectory();
    EnsureDirectoryExists(dir);
    const HINSTANCE res = ShellExecuteW(hwnd_, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    if (reinterpret_cast<INT_PTR>(res) <= 32) {
        SetFeedback(L"无法打开目录：" + dir, kColorRed);
    } else {
        SetFeedback(L"已打开日志与配置目录", kColorGreen);
    }
}

void MainWindow::SetFeedback(const std::wstring& text, COLORREF color) {
    SetStatusLabel(lblFeedback_, text, color);
    hasActionFeedback_ = true;
    feedbackExpireTick_ = GetTickCount64() + 4500;
}

void MainWindow::HandleDrawItem(const DRAWITEMSTRUCT* dis) {
    if (!dis || dis->CtlType != ODT_BUTTON) {
        return;
    }
    switch (dis->CtlID) {
        case IDC_BTN_START_COUNTDOWN:
            DrawActionButton(dis, kColorBlue, RGB(29, 78, 216), L"开始倒计时冻结", fontButton_);
            break;
        case IDC_BTN_FREEZE_NOW:
            DrawActionButton(dis, kColorAmber, RGB(180, 83, 9), L"立即冻结", fontButton_);
            break;
        case IDC_BTN_UNFREEZE_ALL:
            DrawActionButton(dis, kColorGreen, RGB(4, 120, 87), L"全部解冻", fontButton_);
            break;
        default:
            break;
    }
}

void MainWindow::HandleCommand(WORD id, WORD notifyCode) {
    if (updatingUi_) {
        return;
    }

    switch (id) {
        case IDC_RAD_BOTH:
        case IDC_RAD_LEFT:
        case IDC_RAD_RIGHT:
            if (notifyCode == BN_CLICKED) {
                SaveAndPushSettings(true);
            }
            break;

        case IDC_BTN_PRESET_3:
        case IDC_BTN_PRESET_5:
        case IDC_BTN_PRESET_10:
        case IDC_BTN_PRESET_30:
            if (notifyCode == BN_CLICKED) {
                const uint32_t sec = (id == IDC_BTN_PRESET_3)    ? 3
                                     : (id == IDC_BTN_PRESET_5)  ? 5
                                     : (id == IDC_BTN_PRESET_10) ? 10
                                                                 : 30;
                settings_.countdownSeconds = sec;
                updatingUi_ = true;
                SetWindowTextW(editCountdown_, std::to_wstring(sec).c_str());
                updatingUi_ = false;
                SaveSettings(settings_);
                SetFeedback(L"已将默认倒计时设为 " + std::to_wstring(sec) + L" 秒", kTextPrimary);
            }
            break;

        case IDC_EDIT_COUNTDOWN:
            if (notifyCode == EN_KILLFOCUS) {
                settings_.countdownSeconds = ReadCountdownSeconds(true);
                SaveSettings(settings_);
            }
            break;

        case IDC_BTN_START_COUNTDOWN:
            if (notifyCode == BN_CLICKED) {
                ExecuteStartCountdown();
            }
            break;

        case IDC_BTN_FREEZE_NOW:
            if (notifyCode == BN_CLICKED) {
                ExecuteFreezeNow();
            }
            break;

        case IDC_BTN_UNFREEZE_ALL:
            if (notifyCode == BN_CLICKED) {
                ExecuteUnfreezeAll();
            }
            break;

        case IDC_CHK_DASHBOARD_BYPASS:
        case IDC_CHK_SPACE_DRAG:
        case IDC_CHK_IDLE_FREEZE:
        case IDC_CHK_LOCK_JOYSTICK_FROZEN:
        case IDC_CHK_LOCK_JOYSTICK_ALWAYS:
            if (notifyCode == BN_CLICKED) {
                SaveAndPushSettings(true);
            }
            break;

        case IDC_EDIT_IDLE_SECONDS:
            if (notifyCode == EN_CHANGE) {
                configDirty_ = true;
                SetTimer(hwnd_, kTimerDebounceConfig, 450, nullptr);
            } else if (notifyCode == EN_KILLFOCUS) {
                ReadIdleSeconds(true);
                SaveAndPushSettings(true);
            }
            break;

        case IDC_BTN_OPEN_LOGS:
            if (notifyCode == BN_CLICKED) {
                OpenLogsDirectory();
            }
            break;

        // 托盘菜单命令
        case IDM_TRAY_SHOW:
            RestoreFromTray();
            break;
        case IDM_TRAY_COUNTDOWN:
            ExecuteStartCountdown();
            break;
        case IDM_TRAY_FREEZE:
            ExecuteFreezeNow();
            break;
        case IDM_TRAY_UNFREEZE:
            ExecuteUnfreezeAll();
            break;
        case IDM_TRAY_TOGGLE_JOYSTICK_LOCK:
            ExecuteToggleJoystickLock();
            break;
        case IDM_TRAY_EXIT:
            DestroyWindow(hwnd_);
            break;

        default:
            break;
    }
}

void MainWindow::HandleHotkey(int hotkeyId) {
    switch (hotkeyId) {
        case kHotkeyCountdown:
            ExecuteStartCountdown();
            break;
        case kHotkeyFreeze:
            ExecuteFreezeNow();
            break;
        case kHotkeyUnfreeze:
            ExecuteUnfreezeAll();
            break;
        case kHotkeyToggleJoystickLock:
            ExecuteToggleJoystickLock();
            break;
        default:
            break;
    }
}

LRESULT MainWindow::HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    if (taskbarCreatedMsg_ != 0 && msg == taskbarCreatedMsg_) {
        AddTrayIcon();
        return 0;
    }

    switch (msg) {
        case WM_CREATE:
            CreateControls();
            ApplySettingsToControls();
            RegisterGlobalHotkeys();
            AddTrayIcon();
            RefreshStatusView();
            SetTimer(hwnd_, kTimerRefreshUi, 100, nullptr);
            return 0;

        case WM_COMMAND:
            HandleCommand(LOWORD(wParam), HIWORD(wParam));
            return 0;

        case WM_DRAWITEM:
            HandleDrawItem(reinterpret_cast<const DRAWITEMSTRUCT*>(lParam));
            return TRUE;

        case WM_CTLCOLORSTATIC: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            HWND ctrl = reinterpret_cast<HWND>(lParam);
            SetBkColor(hdc, kBgColor);
            SetTextColor(hdc, LookupStaticColor(ctrl));
            return reinterpret_cast<LRESULT>(bgBrush_);
        }

        case WM_CTLCOLORBTN: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            SetBkColor(hdc, kBgColor);
            return reinterpret_cast<LRESULT>(bgBrush_);
        }

        case WM_TIMER:
            if (wParam == kTimerRefreshUi) {
                RefreshStatusView();
            } else if (wParam == kTimerDebounceConfig) {
                SaveAndPushSettings(true);
            }
            return 0;

        case WM_HOTKEY:
            HandleHotkey(static_cast<int>(wParam));
            return 0;

        case kMsgTrayIcon:
            if (lParam == WM_LBUTTONDBLCLK) {
                RestoreFromTray();
            } else if (lParam == WM_RBUTTONUP || lParam == WM_CONTEXTMENU) {
                ShowTrayContextMenu();
            }
            return 0;

        case kMsgWakeMainWindow:
            RestoreFromTray();
            return 0;

        case kMsgSteamVrQuit:
            if (autoExitOnSteamVrQuit_) {
                if (configDirty_) {
                    SaveAndPushSettings(false);
                }
                DestroyWindow(hwnd_);
            }
            return 0;

        case WM_DPICHANGED: {
            dpi_ = HIWORD(wParam);
            RecreateFonts();
            LayoutControls();
            const auto* suggested = reinterpret_cast<const RECT*>(lParam);
            if (suggested) {
                SetWindowPos(
                    hwnd_,
                    nullptr,
                    suggested->left,
                    suggested->top,
                    suggested->right - suggested->left,
                    suggested->bottom - suggested->top,
                    SWP_NOZORDER | SWP_NOACTIVATE);
            }
            return 0;
        }

        case WM_CLOSE:
            if (configDirty_) {
                SaveAndPushSettings(false);
            }
            DestroyWindow(hwnd_);
            return 0;

        case WM_DESTROY:
            KillTimer(hwnd_, kTimerRefreshUi);
            KillTimer(hwnd_, kTimerDebounceConfig);
            RemoveTrayIcon();
            UnregisterGlobalHotkeys();
            PostQuitMessage(0);
            return 0;

        default:
            break;
    }

    return DefWindowProcW(hwnd_, msg, wParam, lParam);
}

}  // namespace scf::app
