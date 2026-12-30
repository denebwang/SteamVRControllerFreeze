#pragma once

// SteamVR Dashboard 内置控制面板（原创双栏工作台）。
// 基于 OpenVR IVROverlay 纯 C FnTable + Windows GDI+ 矢量渲染，
// 使用 Direct3D 11 持久双缓冲纹理 + SetOverlayTexture 提交，彻底消除高频交互时的闪烁问题；
// 若极端环境下 D3D11 初始化失败，则自动优雅回退到 SetOverlayRaw。

#include <cstdint>
#include <string>
#include <vector>

#include "ipc_client.h"
#include "ipc_protocol.h"
#include "settings.h"

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;

namespace scf::app {

struct DashboardRenderState {
    bool ipcConnected = false;
    bool ipcOk = false;
    scf::ipc::IpcResponse driverStatus{};
    AppSettings settings{};
};

class DashboardOverlay {
public:
    DashboardOverlay();
    ~DashboardOverlay();

    DashboardOverlay(const DashboardOverlay&) = delete;
    DashboardOverlay& operator=(const DashboardOverlay&) = delete;

    // 使用已获取的 VR_IVROverlay_FnTable* 创建 SteamVR Dashboard 面板与底栏缩略图
    bool Initialize(void* overlayFnTable);
    void Shutdown();

    bool IsInitialized() const noexcept { return mainHandle_ != 0; }
    bool IsPanelVisible() const;

    // 处理手柄激光事件并按需重绘面板。
    // 若面板中用户修改了本地配置（目标手/倒计时/摇杆开关等），会写出 updatedSettings 并置 settingsChanged = true；
    // 若执行了冻结/解冻等控制命令，会置 actionTriggered = true 以便外层立刻刷新驱动状态。
    void Update(const DashboardRenderState& state,
                IpcClient& ipc,
                AppSettings& updatedSettings,
                bool& settingsChanged,
                bool& actionTriggered);

private:
    enum class ControlId : int {
        None = 0,
        HandCardLeft,
        HandCardRight,
        TargetBoth,
        TargetLeft,
        TargetRight,
        CardCountdown,
        CardFreezeNow,
        CardUnfreezeAll,
        RowLockJoystickAlways,
        Preset3s,
        Preset5s,
        Preset10s,
        Preset30s,
        ToggleLockJoystickWhenFrozen,
        ToggleDashboardBypass,
    };

    struct RectF {
        float x = 0.0f;
        float y = 0.0f;
        float w = 0.0f;
        float h = 0.0f;

        bool Contains(float px, float py) const noexcept {
            return px >= x && px <= (x + w) && py >= y && py <= (y + h);
        }
    };

    struct HitRegion {
        ControlId id = ControlId::None;
        RectF rect{};
    };

    void BuildHitRegions();
    ControlId HitTest(float x, float y) const noexcept;

    bool InitD3D11();
    void ShutdownD3D11();

    bool UploadThumbnailIcon();
    bool UploadPanelTexture(const uint8_t* rgba);
    bool RenderAndUploadPanel(const DashboardRenderState& state, uint64_t nowMs);
    uint64_t ComputeCoreVisualHash(const DashboardRenderState& state, uint64_t nowMs) const noexcept;

    void HandleClick(ControlId id,
                     const DashboardRenderState& state,
                     IpcClient& ipc,
                     AppSettings& updatedSettings,
                     bool& settingsChanged,
                     bool& actionTriggered,
                     uint64_t nowMs);

    void SetToast(const std::wstring& text, uint32_t argbColor, uint64_t nowMs);

    void* overlayFnTable_ = nullptr;  // VR_IVROverlay_FnTable*
    uint64_t mainHandle_ = 0;         // VROverlayHandle_t
    uint64_t thumbHandle_ = 0;        // VROverlayHandle_t

    // Direct3D 11 持久双缓冲纹理资源（避免 SetOverlayRaw 触发 Compositor 纹理重建闪烁）
    ID3D11Device* d3dDevice_ = nullptr;
    ID3D11DeviceContext* d3dContext_ = nullptr;
    ID3D11Texture2D* panelTextures_[2] = {nullptr, nullptr};
    ID3D11Texture2D* thumbTexture_ = nullptr;
    uint32_t panelTexIndex_ = 0;
    bool d3dReady_ = false;

    unsigned long long gdiplusToken_ = 0;
    bool gdiplusStarted_ = false;

    std::vector<HitRegion> hitRegions_;
    std::vector<uint8_t> panelRgbaBuffer_;

    ControlId hoverId_ = ControlId::None;
    ControlId pressedId_ = ControlId::None;
    bool wasVisible_ = false;
    uint64_t lastCoreVisualHash_ = 0;
    uint64_t lastFullVisualHash_ = 0;
    uint64_t lastRenderTickMs_ = 0;
    bool forceRedraw_ = true;

    std::wstring toastText_;
    uint32_t toastColorArgb_ = 0xFF34D399u;
    uint64_t toastExpireTickMs_ = 0;
};

}  // namespace scf::app
