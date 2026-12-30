#include "server_provider.h"

#include "logger.h"

namespace scf::driver {

ServerProvider& GetServerProvider() noexcept {
    static ServerProvider provider;
    return provider;
}

vr::EVRInitError ServerProvider::Init(vr::IVRDriverContext* pDriverContext) {
    VR_INIT_SERVER_DRIVER_CONTEXT(pDriverContext);

    Logger::Instance().Init(vr::VRDriverLog());
    Logger::Instance().Info("driver_controllerfreeze Init 开始");

    freezeManager_.Reset();
    freezeManager_.SetProperties(vr::VRPropertiesRaw());

    if (!hookingManager_.InstallHooks(pDriverContext, &freezeManager_)) {
        Logger::Instance().Warn("Hook 未完全生效，继续启动 IPC 以便控制端诊断状态");
    }

    if (!ipcServer_.Start(&freezeManager_)) {
        Logger::Instance().Error("IPC 服务端启动失败");
    }

    Logger::Instance().Info("driver_controllerfreeze Init 完成");
    return vr::VRInitError_None;
}

void ServerProvider::Cleanup() {
    Logger::Instance().Info("driver_controllerfreeze Cleanup 开始");

    // 严格按初始化逆序清理：停止 IPC -> 卸载 MinHook -> 清理管理器/日志/OpenVR 上下文
    ipcServer_.Stop();
    hookingManager_.RemoveHooks();
    freezeManager_.SetProperties(nullptr);

    Logger::Instance().Info("driver_controllerfreeze Cleanup 完成");
    Logger::Instance().Shutdown();

    VR_CLEANUP_SERVER_DRIVER_CONTEXT();
}

const char* const* ServerProvider::GetInterfaceVersions() {
    return vr::k_InterfaceVersions;
}

void ServerProvider::RunFrame() {
    freezeManager_.Tick(vr::VRPropertiesRaw());
}

bool ServerProvider::ShouldBlockStandbyMode() {
    return false;
}

void ServerProvider::EnterStandby() {}

void ServerProvider::LeaveStandby() {}

}  // namespace scf::driver
