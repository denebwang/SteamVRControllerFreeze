#pragma once

// 使用 MinHook 劫持 OpenVR IVRServerDriverHost 与 IVRDriverInput。

#include <cstdint>

#include "openvr_driver.h"

namespace scf::driver {

class FreezeManager;

class HookingManager {
public:
    HookingManager() = default;
    ~HookingManager();

    HookingManager(const HookingManager&) = delete;
    HookingManager& operator=(const HookingManager&) = delete;

    // 解析 IVRServerDriverHost_006/_005 与 IVRDriverInput_005/_004/_003 并安装 MinHook 钩子
    bool InstallHooks(vr::IVRDriverContext* pDriverContext, FreezeManager* manager);

    // 禁用并移除所有钩子，反初始化 MinHook
    void RemoveHooks();

    bool IsAddedHookActive() const noexcept { return addedHookActive_; }
    bool IsPoseHookActive() const noexcept { return poseHookActive_; }
    bool IsInputHookActive() const noexcept { return inputHookActive_; }
    uint32_t GetHookedHostVersion() const noexcept { return hookedHostVersion_; }
    uint32_t GetHookedInputVersion() const noexcept { return hookedInputVersion_; }

private:
    bool mhInitialized_ = false;
    bool addedHookActive_ = false;
    bool poseHookActive_ = false;
    bool inputHookActive_ = false;
    uint32_t hookedHostVersion_ = 0;
    uint32_t hookedInputVersion_ = 0;
    void* targetAdded_ = nullptr;
    void* targetPose_ = nullptr;
    FreezeManager* manager_ = nullptr;
};

}  // namespace scf::driver
