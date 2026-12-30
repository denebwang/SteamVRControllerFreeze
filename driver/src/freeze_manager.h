#pragma once

// 追踪设备元数据与控制器位姿冻结状态机管理器（线程安全）。

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "ipc_protocol.h"
#include "openvr_driver.h"
#include "win_sync.h"

namespace scf::driver {

class FreezeManager {
public:
    using UpdateScalarRawFn = vr::EVRInputError (*)(
        void* pThis,
        vr::VRInputComponentHandle_t ulComponent,
        float fNewValue,
        double fTimeOffset);

    FreezeManager() = default;

    // 重置所有设备槽位与状态为默认值（在驱动 Init 时调用）
    void Reset();

    // 更新用于属性探测的 IVRProperties 原始接口指针（在 Init / Cleanup 中设置或清空）
    void SetProperties(vr::IVRProperties* props) noexcept;

    // 记录 MinHook 安装状态与命中的 IVRServerDriverHost 主版本号
    void SetHookStatus(bool addedHookActive, bool poseHookActive, uint32_t hookedHostVersion) noexcept;

    // 记录 IVRDriverInput Hook 安装状态与命中的最高版本号（卸载时清空摇杆原始函数指针）
    void SetInputHookStatus(bool inputHookActive, uint32_t hookedInputVersion) noexcept;

    // TrackedDeviceAdded Hook 回调：记录序列号与设备类型映射
    void OnTrackedDeviceAdded(const char* serial, vr::ETrackedDeviceClass deviceClass);

    // CreateScalarComponent Hook 回调：仅登记名称包含 joystick/thumbstick 的摇杆轴组件
    void OnScalarComponentCreated(
        void* inputInterface,
        UpdateScalarRawFn origUpdateFn,
        vr::PropertyContainerHandle_t container,
        const char* name,
        vr::VRInputComponentHandle_t handle);

    // UpdateScalarComponent Hook 回调：
    // 返回 true 表示当前摇杆轴被锁定（outValue 已置 0.0f）；返回 false 表示原样透传。
    bool OnScalarComponentUpdated(
        vr::VRInputComponentHandle_t handle,
        float rawValue,
        float& outValue);

    // 扫描设备槽位并刷新设备类型、左右手角色、容器句柄与序列号（不得在持锁状态下调用）
    void RefreshDeviceProperties(vr::IVRProperties* props);

    // TrackedDevicePoseUpdated Hook 回调：
    // 返回 true 表示已写入 outPose 需替换原位姿；返回 false 表示原样透传 newPose。
    bool OnTrackedDevicePoseUpdated(
        uint32_t deviceId,
        const vr::DriverPose_t& newPose,
        uint32_t poseStructSize,
        vr::DriverPose_t& outPose);

    // 主循环周期回调（在 IServerTrackedDeviceProvider::RunFrame 中调用）
    void Tick(vr::IVRProperties* props);

    // 处理 IPC 控制请求并填充响应报文
    void HandleRequest(const scf::ipc::IpcRequest& req, scf::ipc::IpcResponse& resp);

private:
    using SteadyClock = std::chrono::steady_clock;

    static constexpr std::size_t kMaxJoystickComponents = 32;

    struct DeviceSlot {
        bool probedOnce = false;
        vr::ETrackedDeviceClass deviceClass = vr::TrackedDeviceClass_Invalid;
        vr::PropertyContainerHandle_t propertyContainer = vr::k_ulInvalidPropertyContainer;
        scf::ipc::ControllerRole role = scf::ipc::ControllerRole::Unknown;
        scf::ipc::FreezeMode mode = scf::ipc::FreezeMode::Running;
        char serial[scf::ipc::kMaxSerialLength] = {};

        bool hasValidPose = false;
        vr::DriverPose_t lastValidPose{};

        bool hasFrozenPose = false;
        vr::DriverPose_t frozenPose{};

        SteadyClock::time_point countdownTargetTime{};

        bool hasIdleAnchor = false;
        double idleAnchorPos[3] = {0.0, 0.0, 0.0};
        vr::HmdQuaternion_t idleAnchorRot = {1.0, 0.0, 0.0, 0.0};
        SteadyClock::time_point idleSinceTime{};
        uint32_t idleDurationMs = 0;

        SteadyClock::time_point lastProbeTime{};
    };

    struct JoystickComponentEntry {
        bool inUse = false;
        vr::VRInputComponentHandle_t handle = vr::k_ulInvalidInputComponentHandle;
        vr::PropertyContainerHandle_t container = vr::k_ulInvalidPropertyContainer;
        int32_t deviceId = -1;
        void* inputInterface = nullptr;
        UpdateScalarRawFn origUpdateFn = nullptr;
        float lastRawValue = 0.0f;
        bool currentlyLocked = false;
        char name[64] = {};
    };

    struct PendingScalarPush {
        void* inputInterface = nullptr;
        UpdateScalarRawFn origFn = nullptr;
        vr::VRInputComponentHandle_t handle = vr::k_ulInvalidInputComponentHandle;
        float value = 0.0f;
    };

    struct ProbedDeviceInfo {
        bool valid = false;
        vr::ETrackedDeviceClass deviceClass = vr::TrackedDeviceClass_Invalid;
        vr::PropertyContainerHandle_t propertyContainer = vr::k_ulInvalidPropertyContainer;
        scf::ipc::ControllerRole role = scf::ipc::ControllerRole::Unknown;
        char serial[scf::ipc::kMaxSerialLength] = {};
    };

    // 在无锁状态下通过 IVRProperties 读取单个设备的元数据
    static ProbedDeviceInfo ProbeSingleDevice(vr::IVRProperties* props, uint32_t deviceId);

    // 将探测到的元数据合并进槽位（调用前必须已持有 mutex_）
    void ApplyProbedInfoLocked(uint32_t deviceId, const ProbedDeviceInfo& info, SteadyClock::time_point now);

    // 判断当前是否处于 Dashboard 临时解冻放行窗口（调用前必须已持有 mutex_）
    bool IsDashboardBypassActiveLocked(SteadyClock::time_point now) const noexcept;

    // 捕获冻结位姿并切换到 Frozen 状态（调用前必须已持有 mutex_）
    void FreezeSlotWithPoseLocked(uint32_t deviceId, DeviceSlot& slot, const vr::DriverPose_t& pose, const char* reason);

    // 根据容器句柄查找设备槽位 ID（调用前必须已持有 mutex_）
    int32_t FindDeviceIdForContainerLocked(
        vr::PropertyContainerHandle_t container,
        int32_t cachedDeviceId) const noexcept;

    // 判定指定摇杆轴组件当前是否应当锁定（调用前必须已持有 mutex_，会刷新 entry.deviceId）
    bool ShouldLockJoystickLocked(JoystickComponentEntry& entry, SteadyClock::time_point now) noexcept;

    // 扫描所有摇杆轴组件，收集锁定状态切换时的主动刹停/恢复脉冲（调用前必须已持有 mutex_）
    void CollectPendingJoystickSyncLocked(
        SteadyClock::time_point now,
        std::vector<PendingScalarPush>& outPushes);

    // 在释放 mutex_ 后向 OpenVR 推送主动归零/恢复脉冲
    void FlushPendingJoystickSync(const std::vector<PendingScalarPush>& pushes) const noexcept;

    // 清空静止检测锚点与计时
    static void ResetIdleTracking(DeviceSlot& slot) noexcept;

    // 判断角色是否匹配 IPC 指定的 TargetHand
    static bool MatchesTargetHand(scf::ipc::ControllerRole role, scf::ipc::TargetHand target) noexcept;

    // 填充 IPC 响应中的公共状态快照（调用前必须已持有 mutex_）
    void FillResponseLocked(scf::ipc::IpcResponse& resp, SteadyClock::time_point now) const;

    mutable WinMutex mutex_;
    std::array<DeviceSlot, vr::k_unMaxTrackedDeviceCount> slots_{};
    std::array<JoystickComponentEntry, kMaxJoystickComponents> joystickComponents_{};
    std::unordered_map<std::string, vr::ETrackedDeviceClass> addedDeviceClasses_;

    scf::ipc::DriverConfig config_ = scf::ipc::MakeDefaultConfig();
    bool dashboardVisible_ = false;
    SteadyClock::time_point lastDashboardUpdateTime_{};
    SteadyClock::time_point dashboardResumeUntil_{};

    bool hasRefreshedOnce_ = false;
    SteadyClock::time_point lastPropertyRefreshTime_{};

    std::atomic<vr::IVRProperties*> properties_{nullptr};
    std::atomic<bool> addedHookActive_{false};
    std::atomic<bool> poseHookActive_{false};
    std::atomic<uint32_t> hookedHostVersion_{0};
    std::atomic<bool> inputHookActive_{false};
    std::atomic<uint32_t> hookedInputVersion_{0};
};

}  // namespace scf::driver
