#include "openvr_monitor.h"

#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <array>

// OpenVR 纯 C 函数表头文件；屏蔽静态常量未使用的编译警告
// 注意：openvr_capi.h 第 51 行在定义了 __WIN32 时会执行 typedef char bool，在 MinGW C++ 下会冲突，因此临时取消定义。
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-variable"
#endif
#pragma push_macro("__WIN32")
#undef __WIN32
#include "openvr_capi.h"
#pragma pop_macro("__WIN32")
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

namespace scf::app {
namespace {

constexpr const wchar_t* kOpenVrDllName = L"openvr_api.dll";
constexpr uint64_t kConnectRetryIntervalMs = 2000;
constexpr uint64_t kDashboardPollIntervalMs = 50;
constexpr uint64_t kPanelActivePollIntervalMs = 20;
constexpr uint64_t kDashboardHeartbeatIntervalMs = 750;
constexpr uint64_t kStatusPollIntervalMs = 250;

bool IsVrServerProcessRunning() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return false;
    }
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    bool running = false;
    if (Process32FirstW(snap, &entry)) {
        do {
            if (_wcsicmp(entry.szExeFile, L"vrserver.exe") == 0) {
                running = true;
                break;
            }
        } while (Process32NextW(snap, &entry));
    }
    CloseHandle(snap);
    return running;
}

constexpr std::array<const char*, 4> kOverlayInterfaceCandidates = {
    "FnTable:IVROverlay_028",
    "FnTable:IVROverlay_027",
    "FnTable:IVROverlay_026",
    "FnTable:IVROverlay_025",
};

constexpr const char* kSystemInterfaceVersion = "FnTable:IVRSystem_023";

bool FileExists(const std::wstring& path) {
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::wstring GetExeDirectory() {
    std::wstring buf(MAX_PATH, L'\0');
    while (true) {
        const DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0) {
            return {};
        }
        if (len < buf.size() - 1) {
            buf.resize(len);
            break;
        }
        buf.resize(buf.size() * 2);
    }
    const std::size_t pos = buf.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? std::wstring{} : buf.substr(0, pos);
}

std::wstring GetWorkingDirectory() {
    const DWORD needed = GetCurrentDirectoryW(0, nullptr);
    if (needed == 0) {
        return {};
    }
    std::wstring buf(needed, L'\0');
    const DWORD len = GetCurrentDirectoryW(needed, buf.data());
    if (len == 0) {
        return {};
    }
    buf.resize(len);
    return buf;
}

std::wstring JoinPath(const std::wstring& dir, const wchar_t* name) {
    if (dir.empty()) {
        return name;
    }
    if (dir.back() == L'\\' || dir.back() == L'/') {
        return dir + name;
    }
    return dir + L"\\" + name;
}

std::wstring FormatInitErrorText(int32_t err, const char* symbol) {
    std::wstring out = L"OpenVR 错误 " + std::to_wstring(err);
    if (symbol && symbol[0] != '\0') {
        out += L" (" + Utf8ToWide(symbol, 128) + L")";
    }
    return out;
}

}  // namespace

DllLookupResult FindOpenVrDllPath() {
    DllLookupResult result{};

    const std::wstring exeDir = GetExeDirectory();
    if (!exeDir.empty()) {
        const std::wstring candidate = JoinPath(exeDir, kOpenVrDllName);
        result.searchedSummary = candidate;
        if (FileExists(candidate)) {
            result.found = true;
            result.path = candidate;
            return result;
        }
    }

    const std::wstring cwd = GetWorkingDirectory();
    if (!cwd.empty()) {
        const std::wstring candidate = JoinPath(cwd, kOpenVrDllName);
        if (!result.searchedSummary.empty()) {
            result.searchedSummary += L"; ";
        }
        result.searchedSummary += candidate;
        if (FileExists(candidate)) {
            result.found = true;
            result.path = candidate;
            return result;
        }
    }

    return result;
}

OpenVrMonitor::OpenVrMonitor(IpcClient& ipcClient, const AppSettings& initialSettings)
    : ipc_(ipcClient), desiredSettings_(initialSettings) {
    snapshot_.openVrState = OpenVrLinkState::WaitingForSteamVr;
    snapshot_.openVrDetail = L"正在初始化 OpenVR 监听...";
    snapshot_.ipcDetail = L"等待检测驱动 IPC...";
    snapshot_.sharedSettings = initialSettings;
    snapshot_.sharedSettingsRevision = 0;
}

OpenVrMonitor::~OpenVrMonitor() {
    Stop();
}

void OpenVrMonitor::Start() {
    if (workerThread_) {
        return;
    }
    if (!wakeEvent_) {
        wakeEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    stopRequested_.store(false);
    refreshRequested_.store(false);
    workerThread_ = CreateThread(nullptr, 0, &OpenVrMonitor::WorkerThreadEntry, this, 0, nullptr);
}

void OpenVrMonitor::Stop() {
    stopRequested_.store(true);
    refreshRequested_.store(true);
    if (wakeEvent_) {
        SetEvent(wakeEvent_);
    }

    if (workerThread_) {
        WaitForSingleObject(workerThread_, INFINITE);
        CloseHandle(workerThread_);
        workerThread_ = nullptr;
    }
    if (wakeEvent_) {
        CloseHandle(wakeEvent_);
        wakeEvent_ = nullptr;
    }
}

void OpenVrMonitor::SetDesiredAppSettings(const AppSettings& settings) {
    {
        WinLockGuard lock(stateMutex_);
        desiredSettings_ = settings;
        snapshot_.sharedSettings = settings;
    }
    RequestRefresh();
}

void OpenVrMonitor::SetDesiredDriverConfig(const scf::ipc::DriverConfig& config) {
    {
        WinLockGuard lock(stateMutex_);
        desiredSettings_.driverConfig = config;
        snapshot_.sharedSettings.driverConfig = config;
    }
    RequestRefresh();
}

void OpenVrMonitor::RequestRefresh() {
    refreshRequested_.store(true);
    if (wakeEvent_) {
        SetEvent(wakeEvent_);
    }
}

void OpenVrMonitor::SetSteamVrQuitNotify(HWND hwnd, UINT msg) {
    quitNotifyMsg_.store(msg);
    quitNotifyHwnd_.store(hwnd);
}

MonitorSnapshot OpenVrMonitor::GetSnapshot() const {
    WinLockGuard lock(stateMutex_);
    return snapshot_;
}

unsigned long __stdcall OpenVrMonitor::WorkerThreadEntry(void* param) {
    auto* self = static_cast<OpenVrMonitor*>(param);
    if (self) {
        self->WorkerLoop();
    }
    return 0;
}

bool OpenVrMonitor::TryLoadOpenVrDll(std::wstring& outPath, std::wstring& outError) {
    if (api_.module) {
        outPath = snapshot_.openVrDllPath;
        return true;
    }

    const DllLookupResult lookup = FindOpenVrDllPath();
    if (!lookup.found) {
        outError = L"未找到 openvr_api.dll（已搜索程序目录与当前目录）";
        return false;
    }

    HMODULE mod = LoadLibraryW(lookup.path.c_str());
    if (!mod) {
        const DWORD err = GetLastError();
        outError = L"加载 openvr_api.dll 失败（错误码 " + std::to_wstring(err) + L"）";
        return false;
    }

    auto loadProc = [mod](const char* name) -> void* {
        return reinterpret_cast<void*>(GetProcAddress(mod, name));
    };
    auto initFn = reinterpret_cast<InitInternalFn>(loadProc("VR_InitInternal"));
    auto shutdownFn = reinterpret_cast<ShutdownInternalFn>(loadProc("VR_ShutdownInternal"));
    auto getIfaceFn = reinterpret_cast<GetGenericInterfaceFn>(loadProc("VR_GetGenericInterface"));
    auto isInstalledFn = reinterpret_cast<IsRuntimeInstalledFn>(loadProc("VR_IsRuntimeInstalled"));
    auto getErrSymbolFn = reinterpret_cast<GetInitErrorSymbolFn>(loadProc("VR_GetVRInitErrorAsSymbol"));

    if (!initFn || !shutdownFn || !getIfaceFn || !isInstalledFn) {
        FreeLibrary(mod);
        outError = L"openvr_api.dll 缺少必要的导出符号";
        return false;
    }

    api_.module = mod;
    api_.initInternal = initFn;
    api_.shutdownInternal = shutdownFn;
    api_.getGenericInterface = getIfaceFn;
    api_.isRuntimeInstalled = isInstalledFn;
    api_.getErrorSymbol = getErrSymbolFn;
    outPath = lookup.path;
    return true;
}

void OpenVrMonitor::UnloadOpenVrDll() {
    DisconnectSteamVr();
    if (api_.module) {
        FreeLibrary(static_cast<HMODULE>(api_.module));
        api_ = {};
    }
}

bool OpenVrMonitor::TryConnectSteamVr() {
    if (!api_.module) {
        return false;
    }

    const bool installed = api_.isRuntimeInstalled();
    if (!installed) {
        WinLockGuard lock(stateMutex_);
        snapshot_.runtimeInstalled = false;
        snapshot_.openVrState = OpenVrLinkState::WaitingForSteamVr;
        snapshot_.overlayAvailable = false;
        snapshot_.dashboardVisible = false;
        snapshot_.openVrDetail = L"未检测到 SteamVR 运行时安装";
        return false;
    }

    // 先确认 vrserver.exe 已在运行，避免以 VRApplication_Overlay 连接时强行拉起未运行的 SteamVR
    if (!IsVrServerProcessRunning()) {
        WinLockGuard lock(stateMutex_);
        snapshot_.runtimeInstalled = true;
        snapshot_.openVrState = OpenVrLinkState::WaitingForSteamVr;
        snapshot_.overlayAvailable = false;
        snapshot_.dashboardOverlayCreated = false;
        snapshot_.dashboardVisible = false;
        snapshot_.openVrDetail = L"等待 SteamVR 启动";
        return false;
    }

    int32_t initErr = EVRInitError_VRInitError_None;
    // 使用 VRApplication_Overlay (2)，支持在 SteamVR Dashboard 底栏创建专属控制面板
    api_.initInternal(&initErr, EVRApplicationType_VRApplication_Overlay);
    if (initErr != EVRInitError_VRInitError_None) {
        const char* sym = api_.getErrorSymbol ? api_.getErrorSymbol(initErr) : nullptr;
        WinLockGuard lock(stateMutex_);
        snapshot_.runtimeInstalled = true;
        snapshot_.openVrState = OpenVrLinkState::WaitingForSteamVr;
        snapshot_.overlayAvailable = false;
        snapshot_.dashboardOverlayCreated = false;
        snapshot_.dashboardVisible = false;
        if (initErr == EVRInitError_VRInitError_Init_NoServerForBackgroundApp) {
            snapshot_.openVrDetail = L"等待 SteamVR 启动";
        } else {
            snapshot_.openVrDetail = FormatInitErrorText(initErr, sym);
        }
        return false;
    }

    vrInitialized_ = true;

    // 优先尝试 FnTable:IVROverlay_028，失败后依次降级到 _027 / _026 / _025
    void* overlayPtr = nullptr;
    std::string matchedVersion;
    int32_t lastOverlayErr = EVRInitError_VRInitError_None;
    for (const char* iface : kOverlayInterfaceCandidates) {
        int32_t ifaceErr = EVRInitError_VRInitError_None;
        const intptr_t raw = api_.getGenericInterface(iface, &ifaceErr);
        lastOverlayErr = ifaceErr;
        if (raw != 0 && ifaceErr == EVRInitError_VRInitError_None) {
            overlayPtr = reinterpret_cast<void*>(raw);
            matchedVersion = iface;
            break;
        }
    }

    // 获取 IVRSystem FnTable，用于 PollNextEvent 检测 SteamVR 退出事件
    void* systemPtr = nullptr;
    {
        int32_t sysErr = EVRInitError_VRInitError_None;
        const intptr_t rawSys = api_.getGenericInterface(kSystemInterfaceVersion, &sysErr);
        if (rawSys != 0 && sysErr == EVRInitError_VRInitError_None) {
            systemPtr = reinterpret_cast<void*>(rawSys);
        }
    }

    overlayFnTable_ = overlayPtr;
    systemFnTable_ = systemPtr;
    hasPushedDashboard_ = false;
    lastDashboardPushTick_ = 0;

    // 创建 SteamVR Dashboard 底栏图标与控制面板
    const bool panelOk = overlayFnTable_ ? dashboardOverlay_.Initialize(overlayFnTable_) : false;

    WinLockGuard lock(stateMutex_);
    snapshot_.runtimeInstalled = true;
    snapshot_.openVrState = OpenVrLinkState::Connected;
    snapshot_.overlayAvailable = (overlayFnTable_ != nullptr);
    snapshot_.dashboardOverlayCreated = panelOk;
    snapshot_.openVrInterfaceVersion = matchedVersion;
    if (overlayFnTable_) {
        const std::string displayName =
            (matchedVersion.rfind("FnTable:", 0) == 0)
                ? matchedVersion.substr(8)
                : matchedVersion;
        snapshot_.openVrDetail = L"已连接 (" + Utf8ToWide(displayName.c_str(), displayName.size()) +
                                 (panelOk ? L" · VR菜单已就绪)" : L")");
    } else {
        const char* sym = api_.getErrorSymbol ? api_.getErrorSymbol(lastOverlayErr) : nullptr;
        snapshot_.openVrDetail = L"已连接但未获取到 IVROverlay: " + FormatInitErrorText(lastOverlayErr, sym);
    }
    return true;
}

void OpenVrMonitor::DisconnectSteamVr() {
    dashboardOverlay_.Shutdown();
    overlayFnTable_ = nullptr;
    systemFnTable_ = nullptr;
    hasPushedDashboard_ = false;
    lastPushedDashboard_ = false;
    lastDashboardPushTick_ = 0;

    if (vrInitialized_ && api_.shutdownInternal) {
        api_.shutdownInternal();
    }
    vrInitialized_ = false;

    WinLockGuard lock(stateMutex_);
    if (snapshot_.openVrState == OpenVrLinkState::Connected) {
        snapshot_.openVrState = OpenVrLinkState::WaitingForSteamVr;
    }
    snapshot_.overlayAvailable = false;
    snapshot_.dashboardOverlayCreated = false;
    snapshot_.dashboardVisible = false;
    snapshot_.openVrInterfaceVersion.clear();
}

bool OpenVrMonitor::PollSteamVrEventsAndQuit() {
    if (!systemFnTable_) {
        return false;
    }
    auto* sysFn = static_cast<VR_IVRSystem_FnTable*>(systemFnTable_);
    if (!sysFn->PollNextEvent) {
        return false;
    }

    VREvent_t ev{};
    while (sysFn->PollNextEvent(&ev, static_cast<uint32_t>(sizeof(ev)))) {
        if (ev.eventType == EVREventType_VREvent_Quit) {
            return true;
        }
    }
    return false;
}

bool OpenVrMonitor::QueryDashboardVisible(bool& outVisible) {
    if (!overlayFnTable_) {
        return false;
    }
    auto* overlayFn = static_cast<VR_IVROverlay_FnTable*>(overlayFnTable_);
    if (!overlayFn->IsDashboardVisible) {
        return false;
    }
    outVisible = overlayFn->IsDashboardVisible();
    return true;
}

void OpenVrMonitor::WorkerLoop() {
    uint64_t nextConnectAttemptTick = 0;
    uint64_t nextStatusPollTick = 0;

    while (!stopRequested_.load()) {
        const uint64_t now = GetTickCount64();

        // 1. 确保 OpenVR DLL 已加载并尝试连接 SteamVR
        if (!vrInitialized_ && now >= nextConnectAttemptTick) {
            nextConnectAttemptTick = now + kConnectRetryIntervalMs;

            std::wstring dllPath;
            std::wstring loadError;
            if (!TryLoadOpenVrDll(dllPath, loadError)) {
                WinLockGuard lock(stateMutex_);
                snapshot_.openVrState = OpenVrLinkState::MissingDll;
                snapshot_.runtimeInstalled = false;
                snapshot_.overlayAvailable = false;
                snapshot_.dashboardVisible = false;
                snapshot_.openVrDetail = loadError;
            } else {
                {
                    WinLockGuard lock(stateMutex_);
                    snapshot_.openVrDllPath = dllPath;
                }
                TryConnectSteamVr();
            }
        }

        // 2. 若已连上 SteamVR，检查退出事件并高频查询 Dashboard 可见性
        if (vrInitialized_) {
            if (PollSteamVrEventsAndQuit()) {
                DisconnectSteamVr();
                {
                    WinLockGuard lock(stateMutex_);
                    snapshot_.openVrDetail = L"SteamVR 已退出，等待重新连接";
                }
                HWND notifyHwnd = quitNotifyHwnd_.load();
                const UINT notifyMsg = quitNotifyMsg_.load();
                if (notifyHwnd && notifyMsg != 0) {
                    PostMessageW(notifyHwnd, notifyMsg, 0, 0);
                }
                nextConnectAttemptTick = now + kConnectRetryIntervalMs;
            } else {
                bool visible = false;
                if (QueryDashboardVisible(visible)) {
                    {
                        WinLockGuard lock(stateMutex_);
                        snapshot_.dashboardVisible = visible;
                    }

                    const bool changed = (!hasPushedDashboard_ || visible != lastPushedDashboard_);
                    const bool heartbeatDue =
                        (now - lastDashboardPushTick_) >= kDashboardHeartbeatIntervalMs;
                    if (changed || heartbeatDue) {
                        const IpcResult dashRes = ipc_.SetDashboardState(visible);
                        if (dashRes.connected) {
                            hasPushedDashboard_ = true;
                            lastPushedDashboard_ = visible;
                            lastDashboardPushTick_ = now;
                        }
                    }
                }
            }
        }

        // 3. 每 250ms 轮询一次驱动 IPC 状态；首次连接或重连时下发本地保存配置
        const bool forceRefresh = refreshRequested_.exchange(false);

        if (forceRefresh || now >= nextStatusPollTick) {
            nextStatusPollTick = now + kStatusPollIntervalMs;

            const IpcResult statusRes = ipc_.GetStatus();
            if (statusRes.connected) {
                bool configSynced = false;
                bool justSyncedConfig = false;
                scf::ipc::DriverConfig syncedCfg{};
                if (!wasIpcConnected_) {
                    {
                        WinLockGuard lock(stateMutex_);
                        syncedCfg = desiredSettings_.driverConfig;
                    }
                    const IpcResult cfgRes = ipc_.SetConfig(syncedCfg);
                    configSynced = cfgRes.connected && cfgRes.ok;
                    justSyncedConfig = configSynced;
                    wasIpcConnected_ = true;
                } else {
                    WinLockGuard lock(stateMutex_);
                    configSynced = snapshot_.configSyncedToDriver;
                }

                // 若刚同步配置，立即更新一次快照中的配置副本
                scf::ipc::IpcResponse resp = statusRes.response;
                if (justSyncedConfig) {
                    resp.config = syncedCfg;
                }

                WinLockGuard lock(stateMutex_);
                snapshot_.ipcConnected = true;
                snapshot_.ipcOk = statusRes.ok;
                snapshot_.configSyncedToDriver = configSynced;
                snapshot_.ipcLastError = 0;
                snapshot_.ipcDetail = statusRes.errorText;
                snapshot_.driverStatus = resp;
                snapshot_.lastStatusTickMs = now;
            } else {
                wasIpcConnected_ = false;
                WinLockGuard lock(stateMutex_);
                snapshot_.ipcConnected = false;
                snapshot_.ipcOk = false;
                snapshot_.configSyncedToDriver = false;
                snapshot_.ipcLastError = statusRes.win32Error;
                snapshot_.ipcDetail = statusRes.errorText;
            }
        }

        // 4. 更新 SteamVR Dashboard 控制面板交互与按需重绘
        if (vrInitialized_ && dashboardOverlay_.IsInitialized()) {
            DashboardRenderState renderState{};
            {
                WinLockGuard lock(stateMutex_);
                renderState.ipcConnected = snapshot_.ipcConnected;
                renderState.ipcOk = snapshot_.ipcOk;
                renderState.driverStatus = snapshot_.driverStatus;
                renderState.settings = desiredSettings_;
            }

            AppSettings updatedSettings{};
            bool settingsChanged = false;
            bool actionTriggered = false;
            dashboardOverlay_.Update(renderState, ipc_, updatedSettings, settingsChanged, actionTriggered);

            if (settingsChanged) {
                WinLockGuard lock(stateMutex_);
                desiredSettings_ = updatedSettings;
                ++settingsRevision_;
                snapshot_.sharedSettings = updatedSettings;
                snapshot_.sharedSettingsRevision = settingsRevision_;
            }
            if (actionTriggered) {
                nextStatusPollTick = 0;
                refreshRequested_.store(true);
            }
        }

        // 5. 等待下一个周期或外部唤醒（面板可见时 20ms 保证流畅交互，隐藏时 50ms 省资源）
        if (stopRequested_.load() || refreshRequested_.load()) {
            continue;
        }
        const uint64_t waitMs =
            (vrInitialized_ && dashboardOverlay_.IsPanelVisible())
                ? kPanelActivePollIntervalMs
                : kDashboardPollIntervalMs;
        if (wakeEvent_) {
            WaitForSingleObject(wakeEvent_, static_cast<DWORD>(waitMs));
        } else {
            Sleep(static_cast<DWORD>(waitMs));
        }
    }

    UnloadOpenVrDll();
}

}  // namespace scf::app
