#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>

#include <cmath>
#include <string>

#include "ipc_client.h"
#include "main_window.h"
#include "openvr_monitor.h"
#include "settings.h"

namespace {

void EnablePerMonitorDpiAwareness() {
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32) {
        using SetCtxFn = BOOL(WINAPI*)(HANDLE);
        auto setCtx = reinterpret_cast<SetCtxFn>(
            reinterpret_cast<void*>(GetProcAddress(user32, "SetProcessDpiAwarenessContext")));
        if (setCtx) {
            // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 = (DPI_AWARENESS_CONTEXT)-4
            if (setCtx(reinterpret_cast<HANDLE>(static_cast<INT_PTR>(-4)))) {
                return;
            }
        }
        using SetAwareFn = BOOL(WINAPI*)();
        auto setAware = reinterpret_cast<SetAwareFn>(
            reinterpret_cast<void*>(GetProcAddress(user32, "SetProcessDPIAware")));
        if (setAware) {
            setAware();
        }
    }
}

void WriteStdoutUtf8(const std::string& text) {
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!out || out == INVALID_HANDLE_VALUE) {
        return;
    }
    DWORD written = 0;
    WriteFile(out, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
}

struct LaunchOptions {
    bool selfCheck = false;
    bool minimized = false;
    bool autoLaunch = false;
};

LaunchOptions ParseLaunchOptions() {
    LaunchOptions opts{};
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) {
        return opts;
    }
    for (int i = 1; i < argc; ++i) {
        if (_wcsicmp(argv[i], L"--self-check") == 0) {
            opts.selfCheck = true;
        } else if (_wcsicmp(argv[i], L"--minimized") == 0) {
            opts.minimized = true;
        } else if (_wcsicmp(argv[i], L"--autolaunch") == 0) {
            opts.autoLaunch = true;
        }
    }
    LocalFree(argv);
    return opts;
}

int RunSelfCheck() {
    // 1. 验证配置读写与默认值逻辑
    wchar_t tempDir[MAX_PATH] = {};
    const DWORD tempLen = GetTempPathW(MAX_PATH, tempDir);
    if (tempLen == 0 || tempLen >= MAX_PATH) {
        WriteStdoutUtf8("[SELF-CHECK] FAIL: GetTempPathW failed\n");
        return 1;
    }

    const std::wstring testIni =
        std::wstring(tempDir) + L"scf_selfcheck_" + std::to_wstring(GetCurrentProcessId()) + L".ini";
    DeleteFileW(testIni.c_str());

    const scf::app::AppSettings defaultLoaded = scf::app::LoadSettings(testIni);
    if (defaultLoaded.countdownSeconds != 5 ||
        defaultLoaded.targetHand != scf::ipc::TargetHand::Both ||
        defaultLoaded.driverConfig.autoUnfreezeOnDashboard != 1 ||
        defaultLoaded.driverConfig.preservePlayspaceTransform != 1 ||
        defaultLoaded.driverConfig.idleAutoFreezeEnabled != 0 ||
        defaultLoaded.driverConfig.idleAutoFreezeSeconds != 10 ||
        defaultLoaded.driverConfig.lockJoystickWhenFrozen != 1 ||
        defaultLoaded.driverConfig.lockJoystickAlways != 0 ||
        defaultLoaded.driverConfig.joystickLockTarget != static_cast<uint8_t>(scf::ipc::TargetHand::Both)) {
        WriteStdoutUtf8("[SELF-CHECK] FAIL: Default settings mismatch\n");
        return 2;
    }

    scf::app::AppSettings custom{};
    custom.countdownSeconds = 12;
    custom.targetHand = scf::ipc::TargetHand::Right;
    custom.driverConfig.autoUnfreezeOnDashboard = 0;
    custom.driverConfig.preservePlayspaceTransform = 1;
    custom.driverConfig.idleAutoFreezeEnabled = 1;
    custom.driverConfig.idleAutoFreezeSeconds = 45;
    custom.driverConfig.idlePosThresholdMm = 12.5f;
    custom.driverConfig.idleRotThresholdDeg = 4.25f;
    custom.driverConfig.dashboardResumeDelayMs = 250;
    custom.driverConfig.lockJoystickWhenFrozen = 0;
    custom.driverConfig.lockJoystickAlways = 1;
    custom.driverConfig.joystickLockTarget = static_cast<uint8_t>(scf::ipc::TargetHand::Right);

    if (!scf::app::SaveSettings(testIni, custom)) {
        DeleteFileW(testIni.c_str());
        WriteStdoutUtf8("[SELF-CHECK] FAIL: SaveSettings failed\n");
        return 3;
    }

    const scf::app::AppSettings roundTrip = scf::app::LoadSettings(testIni);
    DeleteFileW(testIni.c_str());

    const bool settingsOk =
        roundTrip.countdownSeconds == custom.countdownSeconds &&
        roundTrip.targetHand == custom.targetHand &&
        roundTrip.driverConfig.autoUnfreezeOnDashboard == custom.driverConfig.autoUnfreezeOnDashboard &&
        roundTrip.driverConfig.preservePlayspaceTransform == custom.driverConfig.preservePlayspaceTransform &&
        roundTrip.driverConfig.idleAutoFreezeEnabled == custom.driverConfig.idleAutoFreezeEnabled &&
        roundTrip.driverConfig.idleAutoFreezeSeconds == custom.driverConfig.idleAutoFreezeSeconds &&
        std::fabs(roundTrip.driverConfig.idlePosThresholdMm - custom.driverConfig.idlePosThresholdMm) < 0.01f &&
        std::fabs(roundTrip.driverConfig.idleRotThresholdDeg - custom.driverConfig.idleRotThresholdDeg) < 0.01f &&
        roundTrip.driverConfig.dashboardResumeDelayMs == custom.driverConfig.dashboardResumeDelayMs &&
        roundTrip.driverConfig.lockJoystickWhenFrozen == custom.driverConfig.lockJoystickWhenFrozen &&
        roundTrip.driverConfig.lockJoystickAlways == custom.driverConfig.lockJoystickAlways &&
        roundTrip.driverConfig.joystickLockTarget == custom.driverConfig.joystickLockTarget;

    if (!settingsOk) {
        WriteStdoutUtf8("[SELF-CHECK] FAIL: Settings round-trip mismatch\n");
        return 4;
    }

    // 2. 验证 openvr_api.dll 查找逻辑（不强制要求 DLL 存在）
    const scf::app::DllLookupResult dllLookup = scf::app::FindOpenVrDllPath();

    // 3. 验证命名管道 IPC 在无驱动情况下能快速超时返回且不阻塞
    scf::app::IpcClient ipc(scf::ipc::kIpcPipeName, 180);
    const ULONGLONG t0 = GetTickCount64();
    const scf::app::IpcResult pingRes = ipc.Ping();
    const ULONGLONG elapsedMs = GetTickCount64() - t0;
    if (elapsedMs > 1000) {
        WriteStdoutUtf8("[SELF-CHECK] FAIL: IPC Ping exceeded 1000ms\n");
        return 5;
    }

    std::string report = "[SELF-CHECK] OK\n";
    report += "  Settings: round-trip verified\n";
    report += "  OpenVR DLL found: ";
    report += (dllLookup.found ? "yes\n" : "no\n");
    report += "  IPC Ping connected: ";
    report += (pingRes.connected ? "yes" : "no");
    report += " (" + std::to_string(elapsedMs) + " ms)\n";
    WriteStdoutUtf8(report);
    OutputDebugStringA(report.c_str());
    return 0;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int nCmdShow) {
    const LaunchOptions opts = ParseLaunchOptions();
    if (opts.selfCheck) {
        return RunSelfCheck();
    }

    // 单实例保护：已有实例运行时直接唤醒（随 SteamVR 静默自启时避免重复启动）
    HANDLE singleInstanceMutex = CreateMutexW(nullptr, FALSE, L"Local\\SteamVRControllerFreeze_SingleInstance");
    if (singleInstanceMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        if (!opts.minimized) {
            HWND existing = FindWindowW(scf::app::kMainWindowClassName, nullptr);
            if (existing) {
                PostMessageW(existing, scf::app::kMsgWakeMainWindow, 0, 0);
            }
        }
        CloseHandle(singleInstanceMutex);
        return 0;
    }

    EnablePerMonitorDpiAwareness();

    INITCOMMONCONTROLSEX icc{};
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_STANDARD_CLASSES;
    InitCommonControlsEx(&icc);

    const scf::app::AppSettings settings = scf::app::LoadSettings();
    scf::app::IpcClient ipcClient(scf::ipc::kIpcPipeName, 180);
    scf::app::OpenVrMonitor monitor(ipcClient, settings);
    scf::app::MainWindow mainWindow(hInstance, ipcClient, monitor, settings, opts.autoLaunch);

    if (!mainWindow.Create(nCmdShow, opts.minimized)) {
        if (singleInstanceMutex) {
            CloseHandle(singleInstanceMutex);
        }
        MessageBoxW(
            nullptr,
            L"创建主窗口失败。",
            L"SteamVR 控制器冻结工具",
            MB_OK | MB_ICONERROR);
        return 1;
    }

    if (opts.autoLaunch) {
        monitor.SetSteamVrQuitNotify(mainWindow.GetHwnd(), scf::app::kMsgSteamVrQuit);
    }

    monitor.Start();
    const int exitCode = mainWindow.RunMessageLoop();
    monitor.Stop();

    if (singleInstanceMutex) {
        CloseHandle(singleInstanceMutex);
    }
    return exitCode;
}
