#include "freeze_manager.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>

#include "logger.h"

namespace scf::driver {

namespace {

constexpr auto kPropertyRefreshInterval = std::chrono::milliseconds(500);
constexpr auto kDashboardHeartbeatTimeout = std::chrono::milliseconds(3000);
constexpr double kRadToDeg = 180.0 / 3.14159265358979323846;

void CopyCString(char* dst, std::size_t dstSize, const char* src) noexcept {
    if (dst == nullptr || dstSize == 0) {
        return;
    }
    if (src == nullptr) {
        dst[0] = '\0';
        return;
    }
    const std::size_t len = std::strlen(src);
    const std::size_t copyLen = (len < dstSize - 1) ? len : (dstSize - 1);
    std::memcpy(dst, src, copyLen);
    dst[copyLen] = '\0';
}

const char* RoleToString(scf::ipc::ControllerRole role) noexcept {
    switch (role) {
        case scf::ipc::ControllerRole::Left:
            return "Left";
        case scf::ipc::ControllerRole::Right:
            return "Right";
        default:
            return "Unknown";
    }
}

const char* TargetHandToString(scf::ipc::TargetHand target) noexcept {
    switch (target) {
        case scf::ipc::TargetHand::Left:
            return "Left";
        case scf::ipc::TargetHand::Right:
            return "Right";
        default:
            return "Both";
    }
}

bool IsFinitePose(const vr::DriverPose_t& pose) noexcept {
    return std::isfinite(pose.vecPosition[0]) &&
           std::isfinite(pose.vecPosition[1]) &&
           std::isfinite(pose.vecPosition[2]) &&
           std::isfinite(pose.qRotation.w) &&
           std::isfinite(pose.qRotation.x) &&
           std::isfinite(pose.qRotation.y) &&
           std::isfinite(pose.qRotation.z);
}

double ComputePositionDistanceMeters(const double a[3], const double b[3]) noexcept {
    const double dx = a[0] - b[0];
    const double dy = a[1] - b[1];
    const double dz = a[2] - b[2];
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

double ComputeQuaternionAngleDegrees(const vr::HmdQuaternion_t& a, const vr::HmdQuaternion_t& b) noexcept {
    const double normASq = a.w * a.w + a.x * a.x + a.y * a.y + a.z * a.z;
    const double normBSq = b.w * b.w + b.x * b.x + b.y * b.y + b.z * b.z;
    if (normASq < 1e-12 || normBSq < 1e-12) {
        return 0.0;
    }
    const double dot = a.w * b.w + a.x * b.x + a.y * b.y + a.z * b.z;
    const double normalizedAbsDot = std::min(1.0, std::abs(dot) / std::sqrt(normASq * normBSq));
    return 2.0 * std::acos(normalizedAbsDot) * kRadToDeg;
}

scf::ipc::ControllerRole MapControllerRole(int32_t vrRole) noexcept {
    switch (static_cast<vr::ETrackedControllerRole>(vrRole)) {
        case vr::TrackedControllerRole_LeftHand:
            return scf::ipc::ControllerRole::Left;
        case vr::TrackedControllerRole_RightHand:
            return scf::ipc::ControllerRole::Right;
        default:
            return scf::ipc::ControllerRole::Unknown;
    }
}

bool IsJoystickScalarComponentName(const char* name) noexcept {
    if (name == nullptr || name[0] == '\0') {
        return false;
    }

    std::string lower;
    lower.reserve(std::strlen(name));
    for (const char* p = name; *p != '\0'; ++p) {
        const char ch = *p;
        if (ch >= 'A' && ch <= 'Z') {
            lower.push_back(static_cast<char>(ch + ('a' - 'A')));
        } else {
            lower.push_back(ch);
        }
    }

    // 仅匹配摇杆轴名称，绝不误拦截 trigger/grip/trackpad/button/system 等其他输入
    return lower.find("joystick") != std::string::npos ||
           lower.find("thumbstick") != std::string::npos;
}

scf::ipc::DriverConfig SanitizeConfig(const scf::ipc::DriverConfig& input) noexcept {
    scf::ipc::DriverConfig cfg = input;
    cfg.autoUnfreezeOnDashboard = cfg.autoUnfreezeOnDashboard != 0 ? 1 : 0;
    cfg.preservePlayspaceTransform = cfg.preservePlayspaceTransform != 0 ? 1 : 0;
    cfg.idleAutoFreezeEnabled = cfg.idleAutoFreezeEnabled != 0 ? 1 : 0;
    cfg.reserved0 = 0;

    if (!std::isfinite(cfg.idlePosThresholdMm) || cfg.idlePosThresholdMm < 0.0f) {
        cfg.idlePosThresholdMm = 0.0f;
    }
    if (!std::isfinite(cfg.idleRotThresholdDeg) || cfg.idleRotThresholdDeg < 0.0f) {
        cfg.idleRotThresholdDeg = 0.0f;
    }

    cfg.lockJoystickWhenFrozen = cfg.lockJoystickWhenFrozen != 0 ? 1 : 0;
    cfg.lockJoystickAlways = cfg.lockJoystickAlways != 0 ? 1 : 0;
    if (cfg.joystickLockTarget > static_cast<uint8_t>(scf::ipc::TargetHand::Right)) {
        cfg.joystickLockTarget = static_cast<uint8_t>(scf::ipc::TargetHand::Both);
    }
    cfg.reserved1 = 0;
    return cfg;
}

}  // namespace

void FreezeManager::Reset() {
    WinLockGuard lock(mutex_);
    slots_ = {};
    joystickComponents_ = {};
    addedDeviceClasses_.clear();
    config_ = scf::ipc::MakeDefaultConfig();
    dashboardVisible_ = false;
    lastDashboardUpdateTime_ = {};
    dashboardResumeUntil_ = {};
    hasRefreshedOnce_ = false;
    lastPropertyRefreshTime_ = {};
    addedHookActive_.store(false, std::memory_order_release);
    poseHookActive_.store(false, std::memory_order_release);
    hookedHostVersion_.store(0, std::memory_order_release);
    inputHookActive_.store(false, std::memory_order_release);
    hookedInputVersion_.store(0, std::memory_order_release);
}

void FreezeManager::SetProperties(vr::IVRProperties* props) noexcept {
    properties_.store(props, std::memory_order_release);
}

void FreezeManager::SetHookStatus(
    bool addedHookActive,
    bool poseHookActive,
    uint32_t hookedHostVersion) noexcept {
    addedHookActive_.store(addedHookActive, std::memory_order_release);
    poseHookActive_.store(poseHookActive, std::memory_order_release);
    hookedHostVersion_.store(hookedHostVersion, std::memory_order_release);
}

void FreezeManager::SetInputHookStatus(bool inputHookActive, uint32_t hookedInputVersion) noexcept {
    inputHookActive_.store(inputHookActive, std::memory_order_release);
    hookedInputVersion_.store(hookedInputVersion, std::memory_order_release);
    if (!inputHookActive) {
        WinLockGuard lock(mutex_);
        for (auto& entry : joystickComponents_) {
            entry.inputInterface = nullptr;
            entry.origUpdateFn = nullptr;
        }
    }
}

void FreezeManager::OnTrackedDeviceAdded(const char* serial, vr::ETrackedDeviceClass deviceClass) {
    if (serial == nullptr || serial[0] == '\0') {
        return;
    }

    {
        WinLockGuard lock(mutex_);
        addedDeviceClasses_[std::string(serial)] = deviceClass;
    }

    Logger::Instance().Info(
        "检测到 TrackedDeviceAdded: serial=%s, class=%d",
        serial,
        static_cast<int>(deviceClass));
}

void FreezeManager::OnScalarComponentCreated(
    void* inputInterface,
    UpdateScalarRawFn origUpdateFn,
    vr::PropertyContainerHandle_t container,
    const char* name,
    vr::VRInputComponentHandle_t handle) {
    if (name == nullptr || name[0] == '\0' || handle == vr::k_ulInvalidInputComponentHandle) {
        return;
    }
    if (!IsJoystickScalarComponentName(name)) {
        return;
    }

    int32_t boundDeviceId = -1;
    bool updatedExisting = false;
    bool tableFull = false;

    {
        WinLockGuard lock(mutex_);
        JoystickComponentEntry* targetSlot = nullptr;

        for (auto& entry : joystickComponents_) {
            if (entry.inUse && entry.handle == handle) {
                targetSlot = &entry;
                updatedExisting = true;
                break;
            }
        }
        if (targetSlot == nullptr) {
            for (auto& entry : joystickComponents_) {
                if (!entry.inUse) {
                    targetSlot = &entry;
                    entry = {};
                    entry.inUse = true;
                    entry.handle = handle;
                    break;
                }
            }
        }

        if (targetSlot == nullptr) {
            tableFull = true;
        } else {
            targetSlot->container = container;
            targetSlot->inputInterface = inputInterface;
            targetSlot->origUpdateFn = origUpdateFn;
            CopyCString(targetSlot->name, sizeof(targetSlot->name), name);
            targetSlot->deviceId = FindDeviceIdForContainerLocked(container, targetSlot->deviceId);
            boundDeviceId = targetSlot->deviceId;
        }
    }

    if (tableFull) {
        Logger::Instance().Warn(
            "摇杆组件表已满（上限 %zu），忽略组件: name=%s, handle=%llu",
            kMaxJoystickComponents,
            name,
            static_cast<unsigned long long>(handle));
        return;
    }

    Logger::Instance().Info(
        "%s摇杆轴组件: name=%s, handle=%llu, container=%llu, deviceId=%d",
        updatedExisting ? "更新" : "捕获",
        name,
        static_cast<unsigned long long>(handle),
        static_cast<unsigned long long>(container),
        boundDeviceId);
}

bool FreezeManager::OnScalarComponentUpdated(
    vr::VRInputComponentHandle_t handle,
    float rawValue,
    float& outValue) {
    outValue = rawValue;
    if (handle == vr::k_ulInvalidInputComponentHandle) {
        return false;
    }

    WinLockGuard lock(mutex_);
    for (auto& entry : joystickComponents_) {
        if (!entry.inUse || entry.handle != handle) {
            continue;
        }

        entry.lastRawValue = rawValue;
        const bool shouldLock = ShouldLockJoystickLocked(entry, SteadyClock::now());
        entry.currentlyLocked = shouldLock;
        if (shouldLock) {
            outValue = 0.0f;
            return true;
        }
        outValue = rawValue;
        return false;
    }

    return false;
}

FreezeManager::ProbedDeviceInfo FreezeManager::ProbeSingleDevice(vr::IVRProperties* props, uint32_t deviceId) {
    ProbedDeviceInfo info;
    if (props == nullptr || deviceId >= vr::k_unMaxTrackedDeviceCount) {
        return info;
    }

    const vr::PropertyContainerHandle_t container = props->TrackedDeviceToPropertyContainer(deviceId);
    if (container == vr::k_ulInvalidPropertyContainer) {
        return info;
    }
    info.propertyContainer = container;

    vr::CVRPropertyHelpers helper(props);

    vr::ETrackedPropertyError serialErr = vr::TrackedProp_Success;
    char serialBuf[256] = {};
    helper.GetStringProperty(container, vr::Prop_SerialNumber_String, serialBuf, sizeof(serialBuf), &serialErr);
    if (serialErr == vr::TrackedProp_Success && serialBuf[0] != '\0') {
        CopyCString(info.serial, sizeof(info.serial), serialBuf);
        info.valid = true;
    }

    vr::ETrackedPropertyError classErr = vr::TrackedProp_Success;
    const int32_t classVal = helper.GetInt32Property(container, vr::Prop_DeviceClass_Int32, &classErr);
    if (classErr == vr::TrackedProp_Success &&
        classVal > static_cast<int32_t>(vr::TrackedDeviceClass_Invalid) &&
        classVal < static_cast<int32_t>(vr::TrackedDeviceClass_Max)) {
        info.deviceClass = static_cast<vr::ETrackedDeviceClass>(classVal);
        info.valid = true;
    }

    vr::ETrackedPropertyError roleErr = vr::TrackedProp_Success;
    const int32_t roleVal = helper.GetInt32Property(container, vr::Prop_ControllerRoleHint_Int32, &roleErr);
    if (roleErr == vr::TrackedProp_Success) {
        info.role = MapControllerRole(roleVal);
    }

    return info;
}

void FreezeManager::ApplyProbedInfoLocked(
    uint32_t deviceId,
    const ProbedDeviceInfo& info,
    SteadyClock::time_point now) {
    if (deviceId >= vr::k_unMaxTrackedDeviceCount || !info.valid) {
        return;
    }

    DeviceSlot& slot = slots_[deviceId];
    slot.probedOnce = true;
    slot.lastProbeTime = now;

    if (info.propertyContainer != vr::k_ulInvalidPropertyContainer) {
        slot.propertyContainer = info.propertyContainer;
    }

    if (info.serial[0] != '\0') {
        CopyCString(slot.serial, sizeof(slot.serial), info.serial);
    }

    vr::ETrackedDeviceClass resolvedClass = info.deviceClass;
    if (resolvedClass == vr::TrackedDeviceClass_Invalid && slot.serial[0] != '\0') {
        const auto it = addedDeviceClasses_.find(std::string(slot.serial));
        if (it != addedDeviceClasses_.end()) {
            resolvedClass = it->second;
        }
    }

    const vr::ETrackedDeviceClass prevClass = slot.deviceClass;
    const scf::ipc::ControllerRole prevRole = slot.role;

    if (resolvedClass != vr::TrackedDeviceClass_Invalid) {
        slot.deviceClass = resolvedClass;
    }
    if (slot.deviceClass == vr::TrackedDeviceClass_Controller) {
        slot.role = info.role;
    }

    if (prevClass != slot.deviceClass ||
        (slot.deviceClass == vr::TrackedDeviceClass_Controller && prevRole != slot.role)) {
        Logger::Instance().Info(
            "更新设备槽位: deviceId=%u, class=%d, role=%s, serial=%s",
            deviceId,
            static_cast<int>(slot.deviceClass),
            RoleToString(slot.role),
            slot.serial);
    }
}

void FreezeManager::RefreshDeviceProperties(vr::IVRProperties* props) {
    if (props == nullptr) {
        return;
    }

    // 仅跳过 HMD（deviceId 0），避免在持锁状态调用 OpenVR 属性接口
    std::array<ProbedDeviceInfo, vr::k_unMaxTrackedDeviceCount> snapshots{};
    for (uint32_t id = 1; id < vr::k_unMaxTrackedDeviceCount; ++id) {
        snapshots[id] = ProbeSingleDevice(props, id);
    }

    const auto now = SteadyClock::now();
    std::vector<PendingScalarPush> pendingPushes;
    {
        WinLockGuard lock(mutex_);
        bool anyApplied = false;
        for (uint32_t id = 1; id < vr::k_unMaxTrackedDeviceCount; ++id) {
            if (snapshots[id].valid) {
                ApplyProbedInfoLocked(id, snapshots[id], now);
                anyApplied = true;
            }
        }
        if (anyApplied) {
            CollectPendingJoystickSyncLocked(now, pendingPushes);
        }
    }
    FlushPendingJoystickSync(pendingPushes);
}

bool FreezeManager::IsDashboardBypassActiveLocked(SteadyClock::time_point now) const noexcept {
    if (config_.autoUnfreezeOnDashboard == 0) {
        return false;
    }
    return dashboardVisible_ || now < dashboardResumeUntil_;
}

int32_t FreezeManager::FindDeviceIdForContainerLocked(
    vr::PropertyContainerHandle_t container,
    int32_t cachedDeviceId) const noexcept {
    if (container == vr::k_ulInvalidPropertyContainer) {
        return -1;
    }
    if (cachedDeviceId > 0 &&
        static_cast<uint32_t>(cachedDeviceId) < vr::k_unMaxTrackedDeviceCount &&
        slots_[static_cast<uint32_t>(cachedDeviceId)].propertyContainer == container) {
        return cachedDeviceId;
    }
    for (uint32_t id = 1; id < vr::k_unMaxTrackedDeviceCount; ++id) {
        if (slots_[id].propertyContainer == container) {
            return static_cast<int32_t>(id);
        }
    }
    return -1;
}

bool FreezeManager::ShouldLockJoystickLocked(
    JoystickComponentEntry& entry,
    SteadyClock::time_point now) noexcept {
    entry.deviceId = FindDeviceIdForContainerLocked(entry.container, entry.deviceId);

    // 1. 打开 SteamVR Dashboard 或恢复宽限期内自动放行摇杆，保留菜单滚屏交互
    if (IsDashboardBypassActiveLocked(now)) {
        return false;
    }

    // 2. 独立常驻锁定开关
    if (config_.lockJoystickAlways != 0) {
        const auto target = static_cast<scf::ipc::TargetHand>(config_.joystickLockTarget);
        if (target == scf::ipc::TargetHand::Both) {
            return true;
        }
        if (entry.deviceId > 0 &&
            static_cast<uint32_t>(entry.deviceId) < vr::k_unMaxTrackedDeviceCount) {
            const DeviceSlot& slot = slots_[static_cast<uint32_t>(entry.deviceId)];
            if (MatchesTargetHand(slot.role, target)) {
                return true;
            }
        }
    }

    // 3. 冻结联动锁定开关
    if (config_.lockJoystickWhenFrozen != 0 &&
        entry.deviceId > 0 &&
        static_cast<uint32_t>(entry.deviceId) < vr::k_unMaxTrackedDeviceCount) {
        if (slots_[static_cast<uint32_t>(entry.deviceId)].mode == scf::ipc::FreezeMode::Frozen) {
            return true;
        }
    }

    return false;
}

void FreezeManager::CollectPendingJoystickSyncLocked(
    SteadyClock::time_point now,
    std::vector<PendingScalarPush>& outPushes) {
    for (auto& entry : joystickComponents_) {
        if (!entry.inUse) {
            continue;
        }
        const bool shouldLock = ShouldLockJoystickLocked(entry, now);
        if (shouldLock != entry.currentlyLocked) {
            entry.currentlyLocked = shouldLock;
            if (entry.inputInterface != nullptr && entry.origUpdateFn != nullptr) {
                PendingScalarPush push;
                push.inputInterface = entry.inputInterface;
                push.origFn = entry.origUpdateFn;
                push.handle = entry.handle;
                push.value = shouldLock ? 0.0f : entry.lastRawValue;
                outPushes.push_back(push);
            }
        }
    }
}

void FreezeManager::FlushPendingJoystickSync(
    const std::vector<PendingScalarPush>& pushes) const noexcept {
    if (pushes.empty() || !inputHookActive_.load(std::memory_order_acquire)) {
        return;
    }

    for (const auto& push : pushes) {
        if (!inputHookActive_.load(std::memory_order_acquire)) {
            break;
        }
        if (push.origFn != nullptr &&
            push.inputInterface != nullptr &&
            push.handle != vr::k_ulInvalidInputComponentHandle) {
            // 锁外主动推送归零刹停脉冲或恢复解锁前的真实摇杆值
            push.origFn(push.inputInterface, push.handle, push.value, 0.0);
        }
    }
}

void FreezeManager::ResetIdleTracking(DeviceSlot& slot) noexcept {
    slot.hasIdleAnchor = false;
    slot.idleDurationMs = 0;
}

void FreezeManager::FreezeSlotWithPoseLocked(
    uint32_t deviceId,
    DeviceSlot& slot,
    const vr::DriverPose_t& pose,
    const char* reason) {
    slot.frozenPose = pose;
    slot.hasFrozenPose = true;
    slot.mode = scf::ipc::FreezeMode::Frozen;
    ResetIdleTracking(slot);

    Logger::Instance().Info(
        "控制器进入冻结: deviceId=%u, role=%s, serial=%s, reason=%s",
        deviceId,
        RoleToString(slot.role),
        slot.serial,
        reason ? reason : "unknown");
}

bool FreezeManager::MatchesTargetHand(scf::ipc::ControllerRole role, scf::ipc::TargetHand target) noexcept {
    switch (target) {
        case scf::ipc::TargetHand::Both:
            return true;
        case scf::ipc::TargetHand::Left:
            return role == scf::ipc::ControllerRole::Left;
        case scf::ipc::TargetHand::Right:
            return role == scf::ipc::ControllerRole::Right;
        default:
            return false;
    }
}

bool FreezeManager::OnTrackedDevicePoseUpdated(
    uint32_t deviceId,
    const vr::DriverPose_t& newPose,
    uint32_t poseStructSize,
    vr::DriverPose_t& outPose) {
    // 安全保护：绝不处理异常结构体大小、HMD（0 号设备）或越界设备 ID
    if (poseStructSize != sizeof(vr::DriverPose_t) ||
        deviceId == vr::k_unTrackedDeviceIndex_Hmd ||
        deviceId >= vr::k_unMaxTrackedDeviceCount) {
        return false;
    }

    const auto now = SteadyClock::now();

    // 若首次遇到未知 deviceId（例如 VD 先于本驱动加载），在锁外安全探测一次属性
    bool needImmediateProbe = false;
    {
        WinLockGuard lock(mutex_);
        DeviceSlot& slot = slots_[deviceId];
        if (slot.deviceClass == vr::TrackedDeviceClass_Invalid &&
            (!slot.probedOnce || (now - slot.lastProbeTime) >= kPropertyRefreshInterval)) {
            slot.probedOnce = true;
            slot.lastProbeTime = now;
            needImmediateProbe = true;
        }
    }

    if (needImmediateProbe) {
        vr::IVRProperties* props = properties_.load(std::memory_order_acquire);
        if (props != nullptr) {
            const ProbedDeviceInfo info = ProbeSingleDevice(props, deviceId);
            if (info.valid) {
                WinLockGuard lock(mutex_);
                ApplyProbedInfoLocked(deviceId, info, now);
            }
        }
    }

    std::vector<PendingScalarPush> pendingPushes;
    bool replacePose = false;
    {
        WinLockGuard lock(mutex_);
        DeviceSlot& slot = slots_[deviceId];

        // 仅对控制器执行冻结逻辑；其余设备（GenericTracker / TrackingReference 等）一律透传
        if (slot.deviceClass != vr::TrackedDeviceClass_Controller) {
            return false;
        }

        const bool poseValid = newPose.poseIsValid && newPose.deviceIsConnected && IsFinitePose(newPose);
        if (poseValid) {
            slot.hasValidPose = true;
            slot.lastValidPose = newPose;
        }

        bool enteredFrozen = false;

        // 状态机推进
        if (slot.mode == scf::ipc::FreezeMode::Countdown) {
            ResetIdleTracking(slot);
            if (now >= slot.countdownTargetTime) {
                if (poseValid) {
                    FreezeSlotWithPoseLocked(deviceId, slot, newPose, "countdown");
                    enteredFrozen = true;
                } else if (slot.hasValidPose) {
                    FreezeSlotWithPoseLocked(deviceId, slot, slot.lastValidPose, "countdown_last_valid");
                    enteredFrozen = true;
                }
            }
        } else if (slot.mode == scf::ipc::FreezeMode::Running) {
            if (poseValid) {
                const double posThreshM = static_cast<double>(config_.idlePosThresholdMm) / 1000.0;
                const double rotThreshDeg = static_cast<double>(config_.idleRotThresholdDeg);

                if (!slot.hasIdleAnchor) {
                    slot.hasIdleAnchor = true;
                    slot.idleAnchorPos[0] = newPose.vecPosition[0];
                    slot.idleAnchorPos[1] = newPose.vecPosition[1];
                    slot.idleAnchorPos[2] = newPose.vecPosition[2];
                    slot.idleAnchorRot = newPose.qRotation;
                    slot.idleSinceTime = now;
                    slot.idleDurationMs = 0;
                } else {
                    const double distM = ComputePositionDistanceMeters(slot.idleAnchorPos, newPose.vecPosition);
                    const double angleDeg = ComputeQuaternionAngleDegrees(slot.idleAnchorRot, newPose.qRotation);

                    if (distM > posThreshM || angleDeg > rotThreshDeg) {
                        slot.idleAnchorPos[0] = newPose.vecPosition[0];
                        slot.idleAnchorPos[1] = newPose.vecPosition[1];
                        slot.idleAnchorPos[2] = newPose.vecPosition[2];
                        slot.idleAnchorRot = newPose.qRotation;
                        slot.idleSinceTime = now;
                        slot.idleDurationMs = 0;
                    } else {
                        const auto elapsedMs =
                            std::chrono::duration_cast<std::chrono::milliseconds>(now - slot.idleSinceTime).count();
                        const uint64_t safeElapsedMs = elapsedMs > 0 ? static_cast<uint64_t>(elapsedMs) : 0ULL;
                        slot.idleDurationMs = static_cast<uint32_t>(
                            std::min<uint64_t>(safeElapsedMs, std::numeric_limits<uint32_t>::max()));

                        const uint64_t thresholdMs = static_cast<uint64_t>(config_.idleAutoFreezeSeconds) * 1000ULL;
                        if (config_.idleAutoFreezeEnabled != 0 && safeElapsedMs >= thresholdMs) {
                            FreezeSlotWithPoseLocked(deviceId, slot, newPose, "idle_auto_freeze");
                            enteredFrozen = true;
                        }
                    }
                }
            } else {
                ResetIdleTracking(slot);
            }
        } else {
            ResetIdleTracking(slot);
        }

        if (enteredFrozen) {
            CollectPendingJoystickSyncLocked(now, pendingPushes);
        }

        // 未处于冻结状态或处于 Dashboard 放行窗口时透传（绝不覆盖 frozenPose）
        if (slot.mode == scf::ipc::FreezeMode::Frozen &&
            slot.hasFrozenPose &&
            !IsDashboardBypassActiveLocked(now)) {
            // 构造冻结输出位姿
            outPose = slot.frozenPose;
            if (config_.preservePlayspaceTransform != 0) {
                outPose.qWorldFromDriverRotation = newPose.qWorldFromDriverRotation;
                outPose.vecWorldFromDriverTranslation[0] = newPose.vecWorldFromDriverTranslation[0];
                outPose.vecWorldFromDriverTranslation[1] = newPose.vecWorldFromDriverTranslation[1];
                outPose.vecWorldFromDriverTranslation[2] = newPose.vecWorldFromDriverTranslation[2];
            }

            // 强制清零所有预测速度、加速度与时间偏移
            for (int i = 0; i < 3; ++i) {
                outPose.vecVelocity[i] = 0.0;
                outPose.vecAngularVelocity[i] = 0.0;
                outPose.vecAcceleration[i] = 0.0;
                outPose.vecAngularAcceleration[i] = 0.0;
            }
            outPose.poseTimeOffset = 0.0;
            outPose.poseIsValid = true;
            outPose.deviceIsConnected = true;
            outPose.result = vr::TrackingResult_Running_OK;
            replacePose = true;
        }
    }

    FlushPendingJoystickSync(pendingPushes);
    return replacePose;
}

void FreezeManager::Tick(vr::IVRProperties* props) {
    if (props != nullptr) {
        properties_.store(props, std::memory_order_release);
    }

    const auto now = SteadyClock::now();
    bool shouldRefresh = false;
    std::vector<PendingScalarPush> pendingPushes;

    {
        WinLockGuard lock(mutex_);

        // Dashboard 心跳超时保护（超过 3000ms 未刷新则自动视为隐藏）
        if (dashboardVisible_ && (now - lastDashboardUpdateTime_) > kDashboardHeartbeatTimeout) {
            dashboardVisible_ = false;
            Logger::Instance().Warn("Dashboard 心跳超时（>3000ms），自动重置为不可见状态");
        }

        // 倒计时到期检查（防止手柄暂时未发包导致卡在 Countdown）
        for (uint32_t id = 1; id < vr::k_unMaxTrackedDeviceCount; ++id) {
            DeviceSlot& slot = slots_[id];
            if (slot.deviceClass == vr::TrackedDeviceClass_Controller &&
                slot.mode == scf::ipc::FreezeMode::Countdown &&
                now >= slot.countdownTargetTime &&
                slot.hasValidPose) {
                FreezeSlotWithPoseLocked(id, slot, slot.lastValidPose, "countdown_tick");
            }
        }

        // 定期同步摇杆锁定状态（覆盖 Dashboard 恢复延时到期、倒计时触发冻结等场景）
        CollectPendingJoystickSyncLocked(now, pendingPushes);

        if (props != nullptr &&
            (!hasRefreshedOnce_ || (now - lastPropertyRefreshTime_) >= kPropertyRefreshInterval)) {
            hasRefreshedOnce_ = true;
            lastPropertyRefreshTime_ = now;
            shouldRefresh = true;
        }
    }

    FlushPendingJoystickSync(pendingPushes);

    if (shouldRefresh) {
        RefreshDeviceProperties(props);
    }
}

void FreezeManager::FillResponseLocked(scf::ipc::IpcResponse& resp, SteadyClock::time_point now) const {
    resp.magic = scf::ipc::kIpcResponseMagic;
    resp.version = scf::ipc::kIpcProtocolVersion;
    resp.poseHookActive = poseHookActive_.load(std::memory_order_acquire) ? 1 : 0;
    resp.addedHookActive = addedHookActive_.load(std::memory_order_acquire) ? 1 : 0;
    resp.dashboardVisible = dashboardVisible_ ? 1 : 0;
    resp.hookedHostVersion = hookedHostVersion_.load(std::memory_order_acquire);
    resp.inputHookActive = inputHookActive_.load(std::memory_order_acquire) ? 1 : 0;
    resp.hookedInputVersion = static_cast<uint8_t>(
        std::min<uint32_t>(hookedInputVersion_.load(std::memory_order_acquire), 255u));

    uint16_t totalAxes = 0;
    for (const auto& entry : joystickComponents_) {
        if (entry.inUse) {
            ++totalAxes;
        }
    }
    resp.trackedJoystickAxisCount = totalAxes;
    resp.config = config_;

    const bool bypassActive = IsDashboardBypassActiveLocked(now);
    uint32_t count = 0;

    for (uint32_t id = 1; id < vr::k_unMaxTrackedDeviceCount; ++id) {
        if (count >= scf::ipc::kMaxTrackedControllers) {
            break;
        }
        const DeviceSlot& slot = slots_[id];
        if (slot.deviceClass != vr::TrackedDeviceClass_Controller) {
            continue;
        }

        scf::ipc::ControllerStatusInfo& out = resp.controllers[count++];
        out = {};
        out.deviceId = id;
        out.role = slot.role;
        out.hasValidPose = slot.hasValidPose ? 1 : 0;
        CopyCString(out.serial, sizeof(out.serial), slot.serial);

        if (slot.mode == scf::ipc::FreezeMode::Frozen && bypassActive) {
            out.mode = scf::ipc::FreezeMode::DashboardBypass;
        } else {
            out.mode = slot.mode;
        }

        if (slot.mode == scf::ipc::FreezeMode::Countdown && now < slot.countdownTargetTime) {
            const auto remainMs =
                std::chrono::duration_cast<std::chrono::milliseconds>(slot.countdownTargetTime - now).count();
            out.countdownRemainingMs = static_cast<uint32_t>(
                std::min<int64_t>(std::max<int64_t>(remainMs, 0), std::numeric_limits<uint32_t>::max()));
        } else {
            out.countdownRemainingMs = 0;
        }

        out.idleDurationMs = (slot.mode == scf::ipc::FreezeMode::Running) ? slot.idleDurationMs : 0;

        uint8_t axisCount = 0;
        bool anyLocked = false;
        for (const auto& entry : joystickComponents_) {
            if (!entry.inUse) {
                continue;
            }
            const int32_t resolvedId = FindDeviceIdForContainerLocked(entry.container, entry.deviceId);
            if (resolvedId == static_cast<int32_t>(id)) {
                ++axisCount;
                if (entry.currentlyLocked) {
                    anyLocked = true;
                }
            }
        }
        out.joystickAxisCount = axisCount;
        out.joystickLocked = anyLocked ? 1 : 0;
        out.reserved[0] = 0;
    }

    resp.controllerCount = count;
}

void FreezeManager::HandleRequest(const scf::ipc::IpcRequest& req, scf::ipc::IpcResponse& resp) {
    resp = {};
    const auto now = SteadyClock::now();
    std::vector<PendingScalarPush> pendingPushes;

    {
        WinLockGuard lock(mutex_);
        char msg[scf::ipc::kMaxMessageLength] = {};
        bool syncJoysticks = false;

        switch (req.command) {
            case scf::ipc::CommandType::Ping:
                resp.ok = 1;
                CopyCString(msg, sizeof(msg), "pong");
                break;

            case scf::ipc::CommandType::GetStatus:
                resp.ok = 1;
                CopyCString(msg, sizeof(msg), "ok");
                break;

            case scf::ipc::CommandType::StartCountdown: {
                uint32_t matched = 0;
                const auto targetTime = now + std::chrono::milliseconds(req.delayMs);
                for (uint32_t id = 1; id < vr::k_unMaxTrackedDeviceCount; ++id) {
                    DeviceSlot& slot = slots_[id];
                    if (slot.deviceClass != vr::TrackedDeviceClass_Controller) {
                        continue;
                    }
                    if (!MatchesTargetHand(slot.role, req.targetHand)) {
                        continue;
                    }
                    slot.mode = scf::ipc::FreezeMode::Countdown;
                    slot.countdownTargetTime = targetTime;
                    ResetIdleTracking(slot);
                    ++matched;
                }
                if (matched > 0) {
                    resp.ok = 1;
                    std::snprintf(
                        msg,
                        sizeof(msg),
                        "已启动倒计时: target=%s, delay=%ums, count=%u",
                        TargetHandToString(req.targetHand),
                        req.delayMs,
                        matched);
                    Logger::Instance().Info("%s", msg);
                } else {
                    resp.ok = 0;
                    std::snprintf(msg, sizeof(msg), "未找到匹配的目标手柄: %s", TargetHandToString(req.targetHand));
                }
                break;
            }

            case scf::ipc::CommandType::FreezeNow: {
                uint32_t matched = 0;
                uint32_t frozen = 0;
                for (uint32_t id = 1; id < vr::k_unMaxTrackedDeviceCount; ++id) {
                    DeviceSlot& slot = slots_[id];
                    if (slot.deviceClass != vr::TrackedDeviceClass_Controller) {
                        continue;
                    }
                    if (!MatchesTargetHand(slot.role, req.targetHand)) {
                        continue;
                    }
                    ++matched;
                    if (slot.hasValidPose) {
                        FreezeSlotWithPoseLocked(id, slot, slot.lastValidPose, "ipc_freeze_now");
                        ++frozen;
                    }
                }
                syncJoysticks = true;
                if (frozen > 0) {
                    resp.ok = 1;
                    std::snprintf(
                        msg,
                        sizeof(msg),
                        "已立即冻结: target=%s, frozen=%u/%u",
                        TargetHandToString(req.targetHand),
                        frozen,
                        matched);
                } else if (matched == 0) {
                    resp.ok = 0;
                    std::snprintf(msg, sizeof(msg), "未找到匹配的目标手柄: %s", TargetHandToString(req.targetHand));
                } else {
                    resp.ok = 0;
                    std::snprintf(msg, sizeof(msg), "目标手柄尚无有效位姿: %s", TargetHandToString(req.targetHand));
                }
                break;
            }

            case scf::ipc::CommandType::Unfreeze: {
                uint32_t unfrozen = 0;
                for (uint32_t id = 1; id < vr::k_unMaxTrackedDeviceCount; ++id) {
                    DeviceSlot& slot = slots_[id];
                    if (slot.deviceClass != vr::TrackedDeviceClass_Controller) {
                        continue;
                    }
                    if (!MatchesTargetHand(slot.role, req.targetHand)) {
                        continue;
                    }
                    slot.mode = scf::ipc::FreezeMode::Running;
                    slot.hasFrozenPose = false;
                    ResetIdleTracking(slot);
                    ++unfrozen;
                }
                syncJoysticks = true;
                resp.ok = 1;
                std::snprintf(
                    msg,
                    sizeof(msg),
                    "已解除冻结: target=%s, count=%u",
                    TargetHandToString(req.targetHand),
                    unfrozen);
                Logger::Instance().Info("%s", msg);
                break;
            }

            case scf::ipc::CommandType::SetConfig:
                config_ = SanitizeConfig(req.config);
                syncJoysticks = true;
                resp.ok = 1;
                CopyCString(msg, sizeof(msg), "配置已更新");
                Logger::Instance().Info(
                    "更新配置: autoUnfreeze=%u, preservePlayspace=%u, idleEnable=%u, idleSec=%u, posMm=%.2f, rotDeg=%.2f, resumeDelay=%ums, lockJoyFrozen=%u, lockJoyAlways=%u, lockJoyTarget=%u",
                    static_cast<unsigned>(config_.autoUnfreezeOnDashboard),
                    static_cast<unsigned>(config_.preservePlayspaceTransform),
                    static_cast<unsigned>(config_.idleAutoFreezeEnabled),
                    config_.idleAutoFreezeSeconds,
                    config_.idlePosThresholdMm,
                    config_.idleRotThresholdDeg,
                    config_.dashboardResumeDelayMs,
                    static_cast<unsigned>(config_.lockJoystickWhenFrozen),
                    static_cast<unsigned>(config_.lockJoystickAlways),
                    static_cast<unsigned>(config_.joystickLockTarget));
                break;

            case scf::ipc::CommandType::SetDashboardState: {
                const bool newVisible = (req.dashboardVisible != 0);
                if (newVisible) {
                    if (!dashboardVisible_) {
                        Logger::Instance().Info("Dashboard 状态切换: 可见");
                    }
                    dashboardVisible_ = true;
                    lastDashboardUpdateTime_ = now;
                } else {
                    if (dashboardVisible_) {
                        dashboardResumeUntil_ = now + std::chrono::milliseconds(config_.dashboardResumeDelayMs);
                        Logger::Instance().Info(
                            "Dashboard 状态切换: 隐藏，延时 %ums 后恢复冻结",
                            config_.dashboardResumeDelayMs);
                    }
                    dashboardVisible_ = false;
                }
                syncJoysticks = true;
                resp.ok = 1;
                CopyCString(msg, sizeof(msg), newVisible ? "dashboard=visible" : "dashboard=hidden");
                break;
            }

            default:
                resp.ok = 0;
                std::snprintf(msg, sizeof(msg), "未知 IPC 指令: %u", static_cast<unsigned>(req.command));
                break;
        }

        if (syncJoysticks) {
            CollectPendingJoystickSyncLocked(now, pendingPushes);
        }

        FillResponseLocked(resp, now);
        CopyCString(resp.message, sizeof(resp.message), msg);
    }

    FlushPendingJoystickSync(pendingPushes);
}

}  // namespace scf::driver
