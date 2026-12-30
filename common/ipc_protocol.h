#pragma once

// SteamVR 控制器冻结工具：驱动端与控制端共享的命名管道 IPC 协议定义。
// 所有结构体均采用 1 字节紧凑对齐与固定宽度标量类型，确保 MinGW-w64 与 MSVC
// 编译产物之间的二进制布局完全一致。

#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace scf::ipc {

// 命名管道路径（驱动端创建服务端，控制端作为客户端连接）
inline constexpr const wchar_t* kIpcPipeName = L"\\\\.\\pipe\\SteamVRControllerFreeze_IPC";

// IPC 协议版本与报文魔数（小端 ASCII：'SCFR' / 'SCFP'）
inline constexpr uint32_t kIpcProtocolVersion = 2;
inline constexpr uint32_t kIpcRequestMagic = 0x52464353u;   // "SCFR"
inline constexpr uint32_t kIpcResponseMagic = 0x50464353u;  // "SCFP"

// 固定数组容量上限
inline constexpr uint32_t kMaxTrackedControllers = 8;
inline constexpr std::size_t kMaxSerialLength = 64;
inline constexpr std::size_t kMaxMessageLength = 128;

// 操作目标手柄
enum class TargetHand : uint32_t {
    Both = 0,
    Left = 1,
    Right = 2,
};

// 单个控制器的冻结状态机
enum class FreezeMode : uint32_t {
    Running = 0,          // 正常透传追踪位姿
    Countdown = 1,        // 冻结倒计时中
    Frozen = 2,           // 位姿已冻结
    DashboardBypass = 3,  // SteamVR Dashboard 打开期间临时放行
};

// 控制器左右手角色
enum class ControllerRole : uint32_t {
    Unknown = 0,
    Left = 1,
    Right = 2,
};

// 控制端下发的 IPC 指令类型
enum class CommandType : uint32_t {
    Ping = 0,
    GetStatus = 1,
    StartCountdown = 2,     // 参数：targetHand, delayMs
    FreezeNow = 3,          // 参数：targetHand
    Unfreeze = 4,           // 参数：targetHand
    SetConfig = 5,          // 参数：config
    SetDashboardState = 6,  // 参数：dashboardVisible
};

#pragma pack(push, 1)

// 驱动运行配置快照（SetConfig 请求与 GetStatus 响应共用）
struct DriverConfig {
    uint8_t autoUnfreezeOnDashboard;     // Dashboard 打开时是否自动临时放行（0/1）
    uint8_t preservePlayspaceTransform;  // 冻结时是否保留游玩空间变换偏移（0/1）
    uint8_t idleAutoFreezeEnabled;       // 是否启用静止自动冻结（0/1）
    uint8_t reserved0;                   // 显式保留字节，保持 4 字节自然对齐
    uint32_t idleAutoFreezeSeconds;      // 触发静止自动冻结所需的连续静止秒数
    float idlePosThresholdMm;            // 静止检测位移阈值（毫米）
    float idleRotThresholdDeg;           // 静止检测旋转阈值（度）
    uint32_t dashboardResumeDelayMs;     // Dashboard 关闭后恢复冻结状态的延时（毫秒）
    uint8_t lockJoystickWhenFrozen;      // 冻结手柄时是否同时锁定摇杆输入（0/1）
    uint8_t lockJoystickAlways;          // 是否无论手柄是否冻结都持续锁定摇杆输入（0/1）
    uint8_t joystickLockTarget;          // 摇杆锁定目标手柄（对应 TargetHand：0=Both, 1=Left, 2=Right）
    uint8_t reserved1;                   // 显式保留字节，保持结构体 4 字节对齐
};

// 固定长度 IPC 请求报文
struct IpcRequest {
    uint32_t magic;            // 固定为 kIpcRequestMagic
    uint32_t version;          // 固定为 kIpcProtocolVersion
    CommandType command;       // 指令类型
    TargetHand targetHand;     // 目标手柄（StartCountdown / FreezeNow / Unfreeze 使用）
    uint32_t delayMs;          // 倒计时时长，毫秒（StartCountdown 使用）
    uint8_t dashboardVisible;  // SteamVR Dashboard 是否可见，0/1（SetDashboardState 使用）
    uint8_t reserved[3];       // 显式保留字节
    DriverConfig config;       // 配置参数（SetConfig 使用）
};

// 单个已追踪控制器的状态快照
struct ControllerStatusInfo {
    uint32_t deviceId;              // OpenVR 驱动侧设备 ID
    ControllerRole role;            // 左右手角色
    FreezeMode mode;                // 当前冻结模式
    uint32_t countdownRemainingMs;  // 倒计时剩余毫秒数（非 Countdown 模式下为 0）
    uint32_t idleDurationMs;        // 已持续静止毫秒数
    uint8_t hasValidPose;           // 是否已收到过有效位姿（0/1）
    uint8_t joystickLocked;         // 当前该手柄摇杆是否处于锁定状态（0/1）
    uint8_t joystickAxisCount;      // 已捕获的该手柄摇杆轴组件数量（如 2 表示 X+Y）
    uint8_t reserved[1];            // 显式保留字节
    char serial[kMaxSerialLength];  // 设备序列号（UTF-8，保证以 '\0' 结尾）
};

// 固定长度 IPC 响应报文
struct IpcResponse {
    uint32_t magic;                                           // 固定为 kIpcResponseMagic
    uint32_t version;                                         // 固定为 kIpcProtocolVersion
    uint8_t ok;                                               // 执行是否成功（0/1）
    uint8_t poseHookActive;                                   // TrackedDevicePoseUpdated Hook 是否生效（0/1）
    uint8_t addedHookActive;                                  // TrackedDeviceAdded Hook 是否生效（0/1）
    uint8_t dashboardVisible;                                 // 驱动当前记录的 Dashboard 可见性（0/1）
    uint32_t hookedHostVersion;                               // 命中的 IVRServerDriverHost 主版本号（如 6 或 5）
    uint8_t inputHookActive;                                  // IVRDriverInput Hook 是否生效（0/1）
    uint8_t hookedInputVersion;                               // 命中的最高 IVRDriverInput 版本号（如 5 或 4；未命中为 0）
    uint16_t trackedJoystickAxisCount;                        // 全局已捕获的摇杆轴组件总数
    DriverConfig config;                                      // 当前生效的驱动配置
    uint32_t controllerCount;                                 // controllers 数组中有效条目数（<= kMaxTrackedControllers）
    ControllerStatusInfo controllers[kMaxTrackedControllers]; // 各控制器状态列表
    char message[kMaxMessageLength];                          // 状态或错误说明（UTF-8，保证以 '\0' 结尾）
};

#pragma pack(pop)

// 生成默认驱动配置
inline constexpr DriverConfig MakeDefaultConfig() noexcept {
    return DriverConfig{
        /*autoUnfreezeOnDashboard=*/1,
        /*preservePlayspaceTransform=*/1,
        /*idleAutoFreezeEnabled=*/0,
        /*reserved0=*/0,
        /*idleAutoFreezeSeconds=*/10,
        /*idlePosThresholdMm=*/8.0f,
        /*idleRotThresholdDeg=*/2.5f,
        /*dashboardResumeDelayMs=*/150,
        /*lockJoystickWhenFrozen=*/1,
        /*lockJoystickAlways=*/0,
        /*joystickLockTarget=*/static_cast<uint8_t>(TargetHand::Both),
        /*reserved1=*/0,
    };
}

// 编译期布局与可拷贝性校验
static_assert(sizeof(float) == 4, "float 必须为 32 位 IEEE-754 单精度浮点数");
static_assert(sizeof(DriverConfig) == 24, "DriverConfig 二进制大小不符预期");
static_assert(sizeof(IpcRequest) == 48, "IpcRequest 二进制大小不符预期");
static_assert(sizeof(ControllerStatusInfo) == 88, "ControllerStatusInfo 二进制大小不符预期");
static_assert(sizeof(IpcResponse) == 880, "IpcResponse 二进制大小不符预期");
static_assert(std::is_trivially_copyable_v<DriverConfig>);
static_assert(std::is_trivially_copyable_v<IpcRequest>);
static_assert(std::is_trivially_copyable_v<ControllerStatusInfo>);
static_assert(std::is_trivially_copyable_v<IpcResponse>);

}  // namespace scf::ipc
