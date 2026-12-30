#pragma once

// OpenVR IServerTrackedDeviceProvider 实现，负责驱动生命周期编排。

#include "freeze_manager.h"
#include "hooking.h"
#include "ipc_server.h"
#include "openvr_driver.h"

namespace scf::driver {

class ServerProvider : public vr::IServerTrackedDeviceProvider {
public:
    vr::EVRInitError Init(vr::IVRDriverContext* pDriverContext) override;
    void Cleanup() override;
    const char* const* GetInterfaceVersions() override;
    void RunFrame() override;
    bool ShouldBlockStandbyMode() override;
    void EnterStandby() override;
    void LeaveStandby() override;

private:
    FreezeManager freezeManager_;
    HookingManager hookingManager_;
    IpcServer ipcServer_;
};

ServerProvider& GetServerProvider() noexcept;

}  // namespace scf::driver
