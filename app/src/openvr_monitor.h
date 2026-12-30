#pragma once

// OpenVR 后台监听与驱动 IPC 状态轮询模块。
// 通过动态加载 openvr_api.dll + 纯 C FnTable 调用，避免跨编译器 C++ ABI 差异。

#include <atomic>
#include <cstdint>
#include <string>

#include "dashboard_overlay.h"
#include "ipc_client.h"
#include "ipc_protocol.h"
#include "settings.h"
#include "win_sync.h"

namespace scf::app {

enum class OpenVrLinkState {
    MissingDll = 0,     // 未找到 openvr_api.dll
    WaitingForSteamVr,  // 等待 SteamVR 启动
    Connected,          // 已连接 SteamVR
};

struct DllLookupResult {
    bool found = false;
    std::wstring path;
    std::wstring searchedSummary;
};

struct MonitorSnapshot {
    OpenVrLinkState openVrState = OpenVrLinkState::WaitingForSteamVr;
    bool runtimeInstalled = false;
    bool dashboardVisible = false;
    bool overlayAvailable = false;
    bool dashboardOverlayCreated = false;
    std::wstring openVrDllPath;
    std::string openVrInterfaceVersion;
    std::wstring openVrDetail;

    bool ipcConnected = false;
    bool ipcOk = false;
    bool configSyncedToDriver = false;
    uint32_t ipcLastError = 0;
    std::wstring ipcDetail;
    scf::ipc::IpcResponse driverStatus{};
    uint64_t lastStatusTickMs = 0;

    // 桌面端与 VR Dashboard 面板共享的最新配置与递增版本号
    AppSettings sharedSettings{};
    uint64_t sharedSettingsRevision = 0;
};

// 查找 openvr_api.dll：优先可执行文件同目录，其次当前工作目录
DllLookupResult FindOpenVrDllPath();

class OpenVrMonitor {
public:
    OpenVrMonitor(IpcClient& ipcClient, const AppSettings& initialSettings);
    ~OpenVrMonitor();

    OpenVrMonitor(const OpenVrMonitor&) = delete;
    OpenVrMonitor& operator=(const OpenVrMonitor&) = delete;

    void Start();
    void Stop();

    // 更新本地保存的目标配置；首次连接或重连后会自动下发到驱动，并同步给 VR Dashboard 面板
    void SetDesiredAppSettings(const AppSettings& settings);
    void SetDesiredDriverConfig(const scf::ipc::DriverConfig& config);

    // 唤醒后台线程立即执行一次状态与 Dashboard 同步
    void RequestRefresh();

    // 当检测到 SteamVR 退出事件（VREvent_Quit）时向指定窗口投递消息（用于随 SteamVR 自启联动退出）
    void SetSteamVrQuitNotify(HWND hwnd, UINT msg);

    MonitorSnapshot GetSnapshot() const;

private:
    using InitInternalFn = intptr_t (*)(int32_t* peError, int32_t eType);
    using ShutdownInternalFn = void (*)();
    using GetGenericInterfaceFn = intptr_t (*)(const char* pchInterfaceVersion, int32_t* peError);
    using IsRuntimeInstalledFn = bool (*)();
    using GetInitErrorSymbolFn = const char* (*)(int32_t error);

    struct OpenVrApi {
        void* module = nullptr;  // HMODULE
        InitInternalFn initInternal = nullptr;
        ShutdownInternalFn shutdownInternal = nullptr;
        GetGenericInterfaceFn getGenericInterface = nullptr;
        IsRuntimeInstalledFn isRuntimeInstalled = nullptr;
        GetInitErrorSymbolFn getErrorSymbol = nullptr;
    };

    static unsigned long __stdcall WorkerThreadEntry(void* param);
    void WorkerLoop();
    bool TryLoadOpenVrDll(std::wstring& outPath, std::wstring& outError);
    void UnloadOpenVrDll();
    bool TryConnectSteamVr();
    void DisconnectSteamVr();
    bool PollSteamVrEventsAndQuit();
    bool QueryDashboardVisible(bool& outVisible);

    IpcClient& ipc_;

    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> refreshRequested_{false};
    std::atomic<HWND> quitNotifyHwnd_{nullptr};
    std::atomic<UINT> quitNotifyMsg_{0};
    HANDLE wakeEvent_ = nullptr;
    HANDLE workerThread_ = nullptr;

    mutable WinMutex stateMutex_;
    MonitorSnapshot snapshot_;
    AppSettings desiredSettings_{};
    uint64_t settingsRevision_ = 0;

    // 以下成员仅在 worker_ 线程内访问
    OpenVrApi api_{};
    bool vrInitialized_ = false;
    void* overlayFnTable_ = nullptr;  // VR_IVROverlay_FnTable*
    void* systemFnTable_ = nullptr;   // VR_IVRSystem_FnTable*
    DashboardOverlay dashboardOverlay_;
    bool hasPushedDashboard_ = false;
    bool lastPushedDashboard_ = false;
    uint64_t lastDashboardPushTick_ = 0;
    bool wasIpcConnected_ = false;
};

}  // namespace scf::app
