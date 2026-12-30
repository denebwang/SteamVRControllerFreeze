#pragma once

// Win32 高 DPI 原生主窗口：状态展示、定时冻结操作、高级设置、全局热键与系统托盘。

#include <windows.h>
#include <shellapi.h>

#include <cstdint>
#include <string>

#include "ipc_client.h"
#include "openvr_monitor.h"
#include "settings.h"

namespace scf::app {

inline constexpr const wchar_t* kMainWindowClassName = L"SteamVRControllerFreezeMainWnd";
inline constexpr UINT kMsgWakeMainWindow = WM_APP + 102;
inline constexpr UINT kMsgSteamVrQuit = WM_APP + 103;

class MainWindow {
public:
    MainWindow(HINSTANCE instance,
               IpcClient& ipcClient,
               OpenVrMonitor& monitor,
               AppSettings settings,
               bool autoExitOnSteamVrQuit = false);
    ~MainWindow();

    MainWindow(const MainWindow&) = delete;
    MainWindow& operator=(const MainWindow&) = delete;

    bool Create(int nCmdShow, bool startMinimizedToTray = false);
    HWND GetHwnd() const noexcept { return hwnd_; }
    int RunMessageLoop();

private:
    static LRESULT CALLBACK WindowProcSetup(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK WindowProcThunk(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    void CreateControls();
    void RecreateFonts();
    void LayoutControls();
    void ApplySettingsToControls();
    void RefreshStatusView();

    void RegisterGlobalHotkeys();
    void UnregisterGlobalHotkeys();
    void AddTrayIcon();
    void RemoveTrayIcon();
    void ShowTrayContextMenu();
    void RestoreFromTray();

    void HandleDrawItem(const DRAWITEMSTRUCT* dis);
    void HandleCommand(WORD id, WORD notifyCode);
    void HandleHotkey(int hotkeyId);

    scf::ipc::TargetHand ReadSelectedTargetHand() const;
    uint32_t ReadCountdownSeconds(bool normalizeControl);
    uint32_t ReadIdleSeconds(bool normalizeControl);

    void SaveAndPushSettings(bool pushToDriver);
    void ExecuteStartCountdown();
    void ExecuteFreezeNow();
    void ExecuteUnfreezeAll();
    void ExecuteToggleJoystickLock();
    void OpenLogsDirectory();
    void SetFeedback(const std::wstring& text, COLORREF color);

    int S(int logicalPx) const noexcept;
    void SetStatusLabel(HWND label, const std::wstring& text, COLORREF color);
    COLORREF LookupStaticColor(HWND hwnd) const noexcept;

    HINSTANCE instance_ = nullptr;
    HWND hwnd_ = nullptr;
    IpcClient& ipc_;
    OpenVrMonitor& monitor_;
    AppSettings settings_;

    UINT dpi_ = 96;
    UINT taskbarCreatedMsg_ = 0;
    bool autoExitOnSteamVrQuit_ = false;
    bool updatingUi_ = false;
    bool trayAdded_ = false;
    bool configDirty_ = false;
    uint64_t appliedSettingsRevision_ = 0;

    HBRUSH bgBrush_ = nullptr;
    HFONT fontNormal_ = nullptr;
    HFONT fontBold_ = nullptr;
    HFONT fontButton_ = nullptr;
    HFONT fontSmall_ = nullptr;

    // 控件句柄
    HWND grpStatus_ = nullptr;
    HWND lblSteamVrTitle_ = nullptr;
    HWND lblSteamVrValue_ = nullptr;
    HWND lblIpcTitle_ = nullptr;
    HWND lblIpcValue_ = nullptr;
    HWND lblDashTitle_ = nullptr;
    HWND lblDashValue_ = nullptr;
    HWND lblLeftTitle_ = nullptr;
    HWND lblLeftValue_ = nullptr;
    HWND lblRightTitle_ = nullptr;
    HWND lblRightValue_ = nullptr;
    HWND lblExtraTitle_ = nullptr;
    HWND lblExtraValue_ = nullptr;

    HWND grpActions_ = nullptr;
    HWND lblTarget_ = nullptr;
    HWND radBoth_ = nullptr;
    HWND radLeft_ = nullptr;
    HWND radRight_ = nullptr;
    HWND lblCountdown_ = nullptr;
    HWND editCountdown_ = nullptr;
    HWND btnPreset3_ = nullptr;
    HWND btnPreset5_ = nullptr;
    HWND btnPreset10_ = nullptr;
    HWND btnPreset30_ = nullptr;
    HWND btnStartCountdown_ = nullptr;
    HWND btnFreezeNow_ = nullptr;
    HWND btnUnfreezeAll_ = nullptr;

    HWND grpSettings_ = nullptr;
    HWND chkDashboardBypass_ = nullptr;
    HWND chkSpaceDrag_ = nullptr;
    HWND chkIdleFreeze_ = nullptr;
    HWND lblIdleThreshold_ = nullptr;
    HWND editIdleSeconds_ = nullptr;
    HWND lblIdleUnit_ = nullptr;
    HWND chkLockJoystickWhenFrozen_ = nullptr;
    HWND chkLockJoystickAlways_ = nullptr;

    HWND lblHotkeys_ = nullptr;
    HWND lblFeedback_ = nullptr;
    HWND btnOpenLogs_ = nullptr;

    // 动态文字颜色缓存
    COLORREF colSteamVr_ = RGB(71, 85, 105);
    COLORREF colIpc_ = RGB(71, 85, 105);
    COLORREF colDash_ = RGB(71, 85, 105);
    COLORREF colLeft_ = RGB(71, 85, 105);
    COLORREF colRight_ = RGB(71, 85, 105);
    COLORREF colExtra_ = RGB(100, 116, 139);
    COLORREF colFeedback_ = RGB(71, 85, 105);

    std::wstring hotkeyWarning_;
    bool hasActionFeedback_ = false;
    uint64_t feedbackExpireTick_ = 0;
};

}  // namespace scf::app
