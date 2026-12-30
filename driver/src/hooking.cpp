#include "hooking.h"

#include <MinHook.h>

#include <atomic>
#include <cstddef>

#include "freeze_manager.h"
#include "logger.h"

namespace scf::driver {

namespace {

// Windows x64 下成员函数调用约定与普通函数一致（首参 RCX 为 this 指针）
using TrackedDeviceAddedFn = bool (*)(
    void* pThis,
    const char* pchDeviceSerialNumber,
    vr::ETrackedDeviceClass eDeviceClass,
    vr::ITrackedDeviceServerDriver* pDriver);

using TrackedDevicePoseUpdatedFn = void (*)(
    void* pThis,
    uint32_t unWhichDevice,
    const vr::DriverPose_t& newPose,
    uint32_t unPoseStructSize);

using CreateScalarComponentFn = vr::EVRInputError (*)(
    void* pThis,
    vr::PropertyContainerHandle_t ulContainer,
    const char* pchName,
    vr::VRInputComponentHandle_t* pHandle,
    vr::EVRScalarType eType,
    vr::EVRScalarUnits eUnits);

using UpdateScalarComponentFn = vr::EVRInputError (*)(
    void* pThis,
    vr::VRInputComponentHandle_t ulComponent,
    float fNewValue,
    double fTimeOffset);

constexpr std::size_t kMaxInputHookSlots = 3;

struct CreateScalarHookSlot {
    std::atomic<void*> target{nullptr};
    std::atomic<CreateScalarComponentFn> orig{nullptr};
    std::atomic<std::size_t> fallbackUpdateSlot{kMaxInputHookSlots};
};

struct UpdateScalarHookSlot {
    std::atomic<void*> target{nullptr};
    std::atomic<UpdateScalarComponentFn> orig{nullptr};
};

std::atomic<FreezeManager*> g_manager{nullptr};
std::atomic<TrackedDeviceAddedFn> g_origTrackedDeviceAdded{nullptr};
std::atomic<TrackedDevicePoseUpdatedFn> g_origTrackedDevicePoseUpdated{nullptr};
CreateScalarHookSlot g_createScalarSlots[kMaxInputHookSlots];
UpdateScalarHookSlot g_updateScalarSlots[kMaxInputHookSlots];

bool DetourTrackedDeviceAdded(
    void* pThis,
    const char* pchDeviceSerialNumber,
    vr::ETrackedDeviceClass eDeviceClass,
    vr::ITrackedDeviceServerDriver* pDriver) {
    FreezeManager* mgr = g_manager.load(std::memory_order_acquire);
    if (mgr != nullptr) {
        mgr->OnTrackedDeviceAdded(pchDeviceSerialNumber, eDeviceClass);
    }

    TrackedDeviceAddedFn orig = g_origTrackedDeviceAdded.load(std::memory_order_acquire);
    if (orig == nullptr) {
        return false;
    }
    return orig(pThis, pchDeviceSerialNumber, eDeviceClass, pDriver);
}

void DetourTrackedDevicePoseUpdated(
    void* pThis,
    uint32_t unWhichDevice,
    const vr::DriverPose_t& newPose,
    uint32_t unPoseStructSize) {
    TrackedDevicePoseUpdatedFn orig = g_origTrackedDevicePoseUpdated.load(std::memory_order_acquire);
    if (orig == nullptr) {
        return;
    }

    FreezeManager* mgr = g_manager.load(std::memory_order_acquire);
    if (mgr != nullptr) {
        vr::DriverPose_t frozenPose{};
        if (mgr->OnTrackedDevicePoseUpdated(unWhichDevice, newPose, unPoseStructSize, frozenPose)) {
            orig(pThis, unWhichDevice, frozenPose, unPoseStructSize);
            return;
        }
    }

    orig(pThis, unWhichDevice, newPose, unPoseStructSize);
}

UpdateScalarComponentFn FindOrigUpdateForInterface(
    void* pThis,
    std::size_t fallbackUpdateSlot) noexcept {
    // 优先按 pThis 实际虚表的 vtable[3] 精确匹配，处理 _005/_004 共享 Create 但 Update 不同的情形
    if (pThis != nullptr) {
        void** vtable = *reinterpret_cast<void***>(pThis);
        if (vtable != nullptr && vtable[3] != nullptr) {
            void* target = vtable[3];
            for (std::size_t i = 0; i < kMaxInputHookSlots; ++i) {
                if (g_updateScalarSlots[i].target.load(std::memory_order_acquire) == target) {
                    UpdateScalarComponentFn fn = g_updateScalarSlots[i].orig.load(std::memory_order_acquire);
                    if (fn != nullptr) {
                        return fn;
                    }
                }
            }
        }
    }
    if (fallbackUpdateSlot < kMaxInputHookSlots) {
        return g_updateScalarSlots[fallbackUpdateSlot].orig.load(std::memory_order_acquire);
    }
    return nullptr;
}

template <std::size_t Index>
vr::EVRInputError DetourCreateScalarComponent(
    void* pThis,
    vr::PropertyContainerHandle_t ulContainer,
    const char* pchName,
    vr::VRInputComponentHandle_t* pHandle,
    vr::EVRScalarType eType,
    vr::EVRScalarUnits eUnits) {
    CreateScalarComponentFn orig = g_createScalarSlots[Index].orig.load(std::memory_order_acquire);
    if (orig == nullptr) {
        return vr::VRInputError_IPCError;
    }

    const vr::EVRInputError err = orig(pThis, ulContainer, pchName, pHandle, eType, eUnits);
    if (err == vr::VRInputError_None && pHandle != nullptr && *pHandle != vr::k_ulInvalidInputComponentHandle) {
        FreezeManager* mgr = g_manager.load(std::memory_order_acquire);
        if (mgr != nullptr) {
            const std::size_t fallbackIdx =
                g_createScalarSlots[Index].fallbackUpdateSlot.load(std::memory_order_acquire);
            UpdateScalarComponentFn origUpdate = FindOrigUpdateForInterface(pThis, fallbackIdx);
            mgr->OnScalarComponentCreated(pThis, origUpdate, ulContainer, pchName, *pHandle);
        }
    }
    return err;
}

template <std::size_t Index>
vr::EVRInputError DetourUpdateScalarComponent(
    void* pThis,
    vr::VRInputComponentHandle_t ulComponent,
    float fNewValue,
    double fTimeOffset) {
    UpdateScalarComponentFn orig = g_updateScalarSlots[Index].orig.load(std::memory_order_acquire);
    if (orig == nullptr) {
        return vr::VRInputError_IPCError;
    }

    FreezeManager* mgr = g_manager.load(std::memory_order_acquire);
    if (mgr != nullptr) {
        float outValue = fNewValue;
        if (mgr->OnScalarComponentUpdated(ulComponent, fNewValue, outValue)) {
            return orig(pThis, ulComponent, outValue, fTimeOffset);
        }
    }
    return orig(pThis, ulComponent, fNewValue, fTimeOffset);
}

constexpr CreateScalarComponentFn kCreateScalarDetours[kMaxInputHookSlots] = {
    &DetourCreateScalarComponent<0>,
    &DetourCreateScalarComponent<1>,
    &DetourCreateScalarComponent<2>,
};

constexpr UpdateScalarComponentFn kUpdateScalarDetours[kMaxInputHookSlots] = {
    &DetourUpdateScalarComponent<0>,
    &DetourUpdateScalarComponent<1>,
    &DetourUpdateScalarComponent<2>,
};

// 按地址去重挂钩 UpdateScalarComponent；成功返回槽位索引，失败返回 kMaxInputHookSlots
std::size_t EnsureUpdateScalarHook(void* target, uint32_t version) {
    if (target == nullptr) {
        return kMaxInputHookSlots;
    }
    for (std::size_t i = 0; i < kMaxInputHookSlots; ++i) {
        void* existing = g_updateScalarSlots[i].target.load(std::memory_order_acquire);
        if (existing == target) {
            return g_updateScalarSlots[i].orig.load(std::memory_order_acquire) != nullptr
                       ? i
                       : kMaxInputHookSlots;
        }
    }

    std::size_t freeIdx = kMaxInputHookSlots;
    for (std::size_t i = 0; i < kMaxInputHookSlots; ++i) {
        if (g_updateScalarSlots[i].target.load(std::memory_order_acquire) == nullptr) {
            freeIdx = i;
            break;
        }
    }
    if (freeIdx == kMaxInputHookSlots) {
        Logger::Instance().Warn(
            "UpdateScalarComponent Hook 槽位已满，跳过 IVRDriverInput_%03u",
            version);
        return kMaxInputHookSlots;
    }

    void* origRaw = nullptr;
    const MH_STATUS createStatus = MH_CreateHook(
        target,
        reinterpret_cast<LPVOID>(kUpdateScalarDetours[freeIdx]),
        &origRaw);
    if (createStatus != MH_OK) {
        Logger::Instance().Error(
            "创建 UpdateScalarComponent Hook 失败 (IVRDriverInput_%03u, slot=%zu): status=%d",
            version,
            freeIdx,
            static_cast<int>(createStatus));
        return kMaxInputHookSlots;
    }

    g_updateScalarSlots[freeIdx].target.store(target, std::memory_order_release);
    g_updateScalarSlots[freeIdx].orig.store(
        reinterpret_cast<UpdateScalarComponentFn>(origRaw),
        std::memory_order_release);

    const MH_STATUS enableStatus = MH_EnableHook(target);
    if (enableStatus != MH_OK) {
        Logger::Instance().Error(
            "启用 UpdateScalarComponent Hook 失败 (IVRDriverInput_%03u, slot=%zu): status=%d",
            version,
            freeIdx,
            static_cast<int>(enableStatus));
        MH_RemoveHook(target);
        g_updateScalarSlots[freeIdx].orig.store(nullptr, std::memory_order_release);
        g_updateScalarSlots[freeIdx].target.store(nullptr, std::memory_order_release);
        return kMaxInputHookSlots;
    }

    Logger::Instance().Info(
        "已安装 UpdateScalarComponent Hook (IVRDriverInput_%03u, slot=%zu, addr=%p)",
        version,
        freeIdx,
        target);
    return freeIdx;
}

// 按地址去重挂钩 CreateScalarComponent；成功返回槽位索引，失败返回 kMaxInputHookSlots
std::size_t EnsureCreateScalarHook(void* target, uint32_t version, std::size_t pairedUpdateSlot) {
    if (target == nullptr) {
        return kMaxInputHookSlots;
    }
    for (std::size_t i = 0; i < kMaxInputHookSlots; ++i) {
        void* existing = g_createScalarSlots[i].target.load(std::memory_order_acquire);
        if (existing == target) {
            return g_createScalarSlots[i].orig.load(std::memory_order_acquire) != nullptr
                       ? i
                       : kMaxInputHookSlots;
        }
    }

    std::size_t freeIdx = kMaxInputHookSlots;
    for (std::size_t i = 0; i < kMaxInputHookSlots; ++i) {
        if (g_createScalarSlots[i].target.load(std::memory_order_acquire) == nullptr) {
            freeIdx = i;
            break;
        }
    }
    if (freeIdx == kMaxInputHookSlots) {
        Logger::Instance().Warn(
            "CreateScalarComponent Hook 槽位已满，跳过 IVRDriverInput_%03u",
            version);
        return kMaxInputHookSlots;
    }

    void* origRaw = nullptr;
    const MH_STATUS createStatus = MH_CreateHook(
        target,
        reinterpret_cast<LPVOID>(kCreateScalarDetours[freeIdx]),
        &origRaw);
    if (createStatus != MH_OK) {
        Logger::Instance().Error(
            "创建 CreateScalarComponent Hook 失败 (IVRDriverInput_%03u, slot=%zu): status=%d",
            version,
            freeIdx,
            static_cast<int>(createStatus));
        return kMaxInputHookSlots;
    }

    g_createScalarSlots[freeIdx].target.store(target, std::memory_order_release);
    g_createScalarSlots[freeIdx].fallbackUpdateSlot.store(pairedUpdateSlot, std::memory_order_release);
    g_createScalarSlots[freeIdx].orig.store(
        reinterpret_cast<CreateScalarComponentFn>(origRaw),
        std::memory_order_release);

    const MH_STATUS enableStatus = MH_EnableHook(target);
    if (enableStatus != MH_OK) {
        Logger::Instance().Error(
            "启用 CreateScalarComponent Hook 失败 (IVRDriverInput_%03u, slot=%zu): status=%d",
            version,
            freeIdx,
            static_cast<int>(enableStatus));
        MH_RemoveHook(target);
        g_createScalarSlots[freeIdx].orig.store(nullptr, std::memory_order_release);
        g_createScalarSlots[freeIdx].fallbackUpdateSlot.store(kMaxInputHookSlots, std::memory_order_release);
        g_createScalarSlots[freeIdx].target.store(nullptr, std::memory_order_release);
        return kMaxInputHookSlots;
    }

    Logger::Instance().Info(
        "已安装 CreateScalarComponent Hook (IVRDriverInput_%03u, slot=%zu, addr=%p)",
        version,
        freeIdx,
        target);
    return freeIdx;
}

void ClearInputHookSlots() noexcept {
    for (std::size_t i = 0; i < kMaxInputHookSlots; ++i) {
        g_createScalarSlots[i].orig.store(nullptr, std::memory_order_release);
        g_createScalarSlots[i].fallbackUpdateSlot.store(kMaxInputHookSlots, std::memory_order_release);
        g_createScalarSlots[i].target.store(nullptr, std::memory_order_release);
        g_updateScalarSlots[i].orig.store(nullptr, std::memory_order_release);
        g_updateScalarSlots[i].target.store(nullptr, std::memory_order_release);
    }
}

}  // namespace

HookingManager::~HookingManager() {
    RemoveHooks();
}

bool HookingManager::InstallHooks(vr::IVRDriverContext* pDriverContext, FreezeManager* manager) {
    if (pDriverContext == nullptr || manager == nullptr) {
        Logger::Instance().Error("InstallHooks 参数无效");
        return false;
    }

    RemoveHooks();
    manager_ = manager;

    vr::EVRInitError err = vr::VRInitError_None;
    void* host = pDriverContext->GetGenericInterface("IVRServerDriverHost_006", &err);
    uint32_t hostVersion = 0;

    if (host != nullptr) {
        hostVersion = 6;
    } else {
        Logger::Instance().Warn(
            "获取 IVRServerDriverHost_006 失败 (err=%d)，尝试回退 IVRServerDriverHost_005",
            static_cast<int>(err));
        err = vr::VRInitError_None;
        host = pDriverContext->GetGenericInterface("IVRServerDriverHost_005", &err);
        if (host != nullptr) {
            hostVersion = 5;
        }
    }

    if (host == nullptr) {
        Logger::Instance().Error(
            "获取 IVRServerDriverHost_006/_005 均失败 (err=%d)",
            static_cast<int>(err));
        manager_->SetHookStatus(false, false, 0);
        manager_->SetInputHookStatus(false, 0);
        return false;
    }

    void** vtable = *reinterpret_cast<void***>(host);
    if (vtable == nullptr || vtable[0] == nullptr || vtable[1] == nullptr) {
        Logger::Instance().Error("IVRServerDriverHost_%03u 虚表为空或异常", hostVersion);
        manager_->SetHookStatus(false, false, 0);
        manager_->SetInputHookStatus(false, 0);
        return false;
    }

    targetAdded_ = vtable[0];
    targetPose_ = vtable[1];
    hookedHostVersion_ = hostVersion;

    const MH_STATUS initStatus = MH_Initialize();
    if (initStatus == MH_OK) {
        mhInitialized_ = true;
    } else if (initStatus == MH_ERROR_ALREADY_INITIALIZED) {
        mhInitialized_ = true;
    } else {
        Logger::Instance().Error("MH_Initialize 失败: status=%d", static_cast<int>(initStatus));
        manager_->SetHookStatus(false, false, 0);
        manager_->SetInputHookStatus(false, 0);
        targetAdded_ = nullptr;
        targetPose_ = nullptr;
        hookedHostVersion_ = 0;
        return false;
    }

    g_manager.store(manager_, std::memory_order_release);

    // 1. 安装 TrackedDeviceAdded Hook（vtable[0]）
    void* origAddedRaw = nullptr;
    const MH_STATUS createAdded = MH_CreateHook(
        targetAdded_,
        reinterpret_cast<LPVOID>(&DetourTrackedDeviceAdded),
        &origAddedRaw);
    if (createAdded == MH_OK) {
        g_origTrackedDeviceAdded.store(
            reinterpret_cast<TrackedDeviceAddedFn>(origAddedRaw),
            std::memory_order_release);
        const MH_STATUS enableAdded = MH_EnableHook(targetAdded_);
        if (enableAdded == MH_OK) {
            addedHookActive_ = true;
        } else {
            Logger::Instance().Error(
                "启用 TrackedDeviceAdded Hook 失败: status=%d",
                static_cast<int>(enableAdded));
            MH_RemoveHook(targetAdded_);
            g_origTrackedDeviceAdded.store(nullptr, std::memory_order_release);
            targetAdded_ = nullptr;
        }
    } else {
        Logger::Instance().Error(
            "创建 TrackedDeviceAdded Hook 失败: status=%d",
            static_cast<int>(createAdded));
        targetAdded_ = nullptr;
    }

    // 2. 安装 TrackedDevicePoseUpdated Hook（vtable[1]）
    void* origPoseRaw = nullptr;
    const MH_STATUS createPose = MH_CreateHook(
        targetPose_,
        reinterpret_cast<LPVOID>(&DetourTrackedDevicePoseUpdated),
        &origPoseRaw);
    if (createPose == MH_OK) {
        g_origTrackedDevicePoseUpdated.store(
            reinterpret_cast<TrackedDevicePoseUpdatedFn>(origPoseRaw),
            std::memory_order_release);
        const MH_STATUS enablePose = MH_EnableHook(targetPose_);
        if (enablePose == MH_OK) {
            poseHookActive_ = true;
        } else {
            Logger::Instance().Error(
                "启用 TrackedDevicePoseUpdated Hook 失败: status=%d",
                static_cast<int>(enablePose));
            MH_RemoveHook(targetPose_);
            g_origTrackedDevicePoseUpdated.store(nullptr, std::memory_order_release);
            targetPose_ = nullptr;
        }
    } else {
        Logger::Instance().Error(
            "创建 TrackedDevicePoseUpdated Hook 失败: status=%d",
            static_cast<int>(createPose));
        targetPose_ = nullptr;
    }

    // 3. 安装 IVRDriverInput_005/_004/_003 Hook（vtable[2]=CreateScalar, vtable[3]=UpdateScalar）
    struct InputInterfaceCandidate {
        const char* name;
        uint32_t version;
    };
    constexpr InputInterfaceCandidate kInputCandidates[] = {
        {"IVRDriverInput_005", 5},
        {"IVRDriverInput_004", 4},
        {"IVRDriverInput_003", 3},
    };

    for (const auto& candidate : kInputCandidates) {
        vr::EVRInitError inputErr = vr::VRInitError_None;
        void* inputIface = pDriverContext->GetGenericInterface(candidate.name, &inputErr);
        if (inputIface == nullptr) {
            Logger::Instance().Info(
                "未获取到 %s (err=%d)，跳过",
                candidate.name,
                static_cast<int>(inputErr));
            continue;
        }

        void** inputVtable = *reinterpret_cast<void***>(inputIface);
        if (inputVtable == nullptr || inputVtable[2] == nullptr || inputVtable[3] == nullptr) {
            Logger::Instance().Warn("%s 虚表为空或异常，跳过", candidate.name);
            continue;
        }

        // 先挂 Update 再挂 Create，确保 Create 触发回调时 Update 原函数已就绪
        const std::size_t updateSlot = EnsureUpdateScalarHook(inputVtable[3], candidate.version);
        const std::size_t createSlot = EnsureCreateScalarHook(inputVtable[2], candidate.version, updateSlot);
        if (createSlot < kMaxInputHookSlots && updateSlot < kMaxInputHookSlots) {
            inputHookActive_ = true;
            if (candidate.version > hookedInputVersion_) {
                hookedInputVersion_ = candidate.version;
            }
        } else {
            Logger::Instance().Warn(
                "%s Hook 未完整生效 (createSlot=%zu, updateSlot=%zu)",
                candidate.name,
                createSlot,
                updateSlot);
        }
    }

    manager_->SetHookStatus(addedHookActive_, poseHookActive_, hookedHostVersion_);
    manager_->SetInputHookStatus(inputHookActive_, hookedInputVersion_);

    Logger::Instance().Info(
        "Hook 安装完成: hostVersion=%u, addedHook=%d, poseHook=%d, inputVersion=%u, inputHook=%d",
        hookedHostVersion_,
        addedHookActive_ ? 1 : 0,
        poseHookActive_ ? 1 : 0,
        hookedInputVersion_,
        inputHookActive_ ? 1 : 0);

    return poseHookActive_;
}

void HookingManager::RemoveHooks() {
    if (manager_ != nullptr) {
        manager_->SetHookStatus(false, false, 0);
        manager_->SetInputHookStatus(false, 0);
    }

    // 先断开 FreezeManager 指针，确保在卸载期间无新回调访问管理器
    g_manager.store(nullptr, std::memory_order_release);

    if (mhInitialized_) {
        MH_DisableHook(MH_ALL_HOOKS);
        if (targetAdded_ != nullptr) {
            MH_RemoveHook(targetAdded_);
            targetAdded_ = nullptr;
        }
        if (targetPose_ != nullptr) {
            MH_RemoveHook(targetPose_);
            targetPose_ = nullptr;
        }
        for (std::size_t i = 0; i < kMaxInputHookSlots; ++i) {
            void* targetCreate = g_createScalarSlots[i].target.load(std::memory_order_acquire);
            if (targetCreate != nullptr) {
                MH_RemoveHook(targetCreate);
            }
            void* targetUpdate = g_updateScalarSlots[i].target.load(std::memory_order_acquire);
            if (targetUpdate != nullptr) {
                MH_RemoveHook(targetUpdate);
            }
        }
        MH_Uninitialize();
        mhInitialized_ = false;
    }

    g_origTrackedDeviceAdded.store(nullptr, std::memory_order_release);
    g_origTrackedDevicePoseUpdated.store(nullptr, std::memory_order_release);
    ClearInputHookSlots();

    addedHookActive_ = false;
    poseHookActive_ = false;
    inputHookActive_ = false;
    hookedHostVersion_ = 0;
    hookedInputVersion_ = 0;
    manager_ = nullptr;
}

}  // namespace scf::driver
