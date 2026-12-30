# SteamVRControllerFreeze

用于在 SteamVR 中冻结手柄追踪位姿（可选双手/单手）的轻量级工具，由 **SteamVR 服务端驱动 (`driver_controllerfreeze`)** 与 **Win32 原生控制端 (`ControllerFreezeApp`)** 组成，通过本地命名管道 IPC 通信。

适合配合 **Virtual Desktop + VRChat**（例如躺卧/休息时固定手部位姿、避免手柄漂移或放下手柄导致手臂姿势异常）使用。

---

## 工作原理

- **进程边界**：仅作为标准 OpenVR 加载项运行在 `vrserver.exe` 进程内，**不注入、不读写、不修改 VRChat 或其他游戏进程**，对 EAC 等游戏反作弊安全。
- **位姿拦截**：驱动初始化后使用 MinHook 拦截 `IVRServerDriverHost_006`（失败时自动回退至 `IVRServerDriverHost_005`）的 `TrackedDeviceAdded` 与 `TrackedDevicePoseUpdated` 虚表函数。
  - 对非目标设备（HMD、全身追踪器 Tracker 等）完全原样透传。
  - 对处于冻结状态的目标手柄，锁定其最近一次有效位姿，并将线速度、角速度、加速度与角加速度严格归零。
- **按键与摇杆处理**：
  - 驱动同时拦截 `IVRDriverInput_005` / `IVRDriverInput_004` 的 `CreateScalarComponent` 与 `UpdateScalarComponent`（多版本自动 Hook 与去重），仅识别并管理 `joystick` / `thumbstick` 的 X/Y 轴标量组件；**绝不拦截按键、扳机（trigger）与握持（grip）等其他输入**。
  - 提供**冻结联动锁定**（默认开启，冻结手柄时自动锁零摇杆）与**独立持续锁定**（手柄不冻结也可按双手/左手/右手持续防漂移）两种模式。
  - 进入锁定状态时**立即主动推送归零刹停脉冲（`0.0f`）**，即使硬件未再上报新输入事件也会立刻停止角色移动/转向。
- **Dashboard 临时放行**：控制端监听 SteamVR Dashboard 可见性并同步给驱动；打开 SteamVR 菜单时自动临时解冻手柄并恢复摇杆透传（保留射线交互与菜单滚屏），关闭菜单并经过恢复延时（默认 `150 ms`）后自动回到原冻结坐标并再次锁零摇杆。
- **游玩空间偏移兼容**：启用 Space Drag / 游玩空间变换保留时，冻结位姿仍会透传 `vecWorldFromDriverTranslation`，避免拖拽游玩空间时手柄相对位置错乱。
- **零外部运行时依赖**：MinGW-w64 构建统一使用 `-mcrtdll=ucrt` 与静态链接，产物仅依赖 Windows 系统库与内置 UCRT。

---

## 功能清单

- **定时倒计时冻结**：支持自定义倒计时秒数（默认 `5 s`，提供 `3 / 5 / 10 / 30 s` 快捷预设），方便触发后将手柄摆到目标位置并放下。
- **立即冻结 / 解除冻结**：随时立即锁定当前位姿或恢复实时追踪。
- **目标手柄选择**：支持 **双手（Both）/ 仅左手（Left）/ 仅右手（Right）** 独立控制。
- **Dashboard 自动临时解冻**：打开 SteamVR 菜单时自动放行射线操作，关闭后自动恢复原冻结位姿。
- **Space Drag 兼容**：冻结时可选保留游玩空间变换偏移（`preservePlayspaceTransform`）。
- **锁定摇杆输入（防漂移）**：
  - **冻结联动模式**（`lockJoystickWhenFrozen`，默认开启）：冻结手柄时自动锁零对应手柄摇杆，解冻时自动恢复。
  - **独立持续锁定模式**（`lockJoystickAlways` + `joystickLockTarget`）：即使手柄位置未冻结，也可独立锁定双手 / 仅左手 / 仅右手摇杆防漂移。
  - **精准作用范围**：仅锁定 `joystick` / `thumbstick` 的 X/Y 轴，**不锁按键、扳机（trigger）与握持（grip）**。
  - **主动归零刹停**：进入锁定时立即主动推送 `0.0f` 归零脉冲，无需等待硬件下一次上报。
  - **Dashboard 联动**：打开 SteamVR 菜单时自动恢复摇杆滚屏，关闭后按恢复延时自动再次锁零。
- **可选静止自动冻结**：连续静止超过设定秒数与位移/旋转阈值时自动冻结（默认关闭，可在控制端启用并调整阈值时间）。
- **全局快捷键**：
  - `Ctrl + Shift + F`：开始倒计时冻结
  - `Ctrl + Shift + L`：立即冻结
  - `Ctrl + Shift + U`：全部解冻
  - `Ctrl + Shift + J`：切换独立持续锁定摇杆
- **SteamVR 菜单内控制面板（Dashboard Overlay）**：
  - 在 SteamVR Dashboard 底栏提供专属控制面板，采用深色双栏工作台布局，戴着头显即可直接用手柄激光射线完成目标手切换（支持直接点选左/右手状态卡）、定时冻结、立即冻结、全部解冻、摇杆防漂移与菜单自动解冻开关；
  - 采用 Direct3D 11 乒乓双缓冲纹理（`SetOverlayTexture`）与激光移动防抖节流渲染，交互丝滑无闪烁，并与桌面端实时双向同步配置。
- **系统托盘与随 SteamVR 自启**：支持最小化到托盘、右键菜单快捷操作与双击恢复主窗口；支持通过 SteamVR `.vrmanifest` 随 SteamVR 自动静默启动到托盘（`--autolaunch --minimized`），关闭 SteamVR 时自动退出，且具备单实例保护（重复打开自动唤醒已有窗口）。
- **状态监控**：实时显示 SteamVR 连接状态、驱动 IPC 与 Hook 生效状态（含 `IVRDriverInput` 命中版本与摇杆轴数量）、Dashboard 状态、左右手当前模式、摇杆锁定状态与剩余倒计时。

---

## 实测步骤（Virtual Desktop + VRChat）

1. **完全关闭 SteamVR**（确保 `vrserver.exe` 不在运行）。
2. 在本目录下打开 PowerShell，注册驱动加载项与随 SteamVR 自启控制端：
   ```powershell
   powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\install_driver.ps1
   ```
   脚本会自动备份 `config\steamvr.vrsettings` 与 `config\appconfig.json`、调用 `vrpathreg.exe adddriver` 注册 `dist\controllerfreeze`、启用 `activateMultipleDrivers` 与 `driver_controllerfreeze`，同时将 `dist\app\manifest.vrmanifest` 登记到 SteamVR 并默认开启伴生控制端随 SteamVR 自动启动（启动后静默驻留托盘，如不希望自启可加 `-DisableAutoLaunch`，也可随时在 SteamVR 设置 → 启动/关闭 → 选择启动覆盖应用 中开关）。
3. **启动 Virtual Desktop 与 SteamVR**（伴生控制端将自动随 SteamVR 启动并驻留系统托盘；如需打开界面，双击托盘图标或手动再次运行 `.\dist\app\ControllerFreezeApp.exe` 即可唤醒主窗口）。
4. 在主窗口检查：
   - **SteamVR 状态**：已连接
   - **驱动 IPC / Hook 状态**：已连接，`TrackedDevicePoseUpdated` 与 `TrackedDeviceAdded` 钩子已生效，并显示 `Input v5/v4 | 摇杆轴: 4`（按实际命中版本与捕获到的摇杆轴总数核对）
   - **左右手手柄**：已正确识别
5. **进入 VRChat 实测**：
   - 测试倒计时冻结（例如 `5 s`），确认倒计时结束后手柄停留在目标位置、且 HMD 与腰/腿等 Tracker 追踪不受影响；
   - **冻结防漂移测试**：确认冻结期间摇杆漂移被拦截归零（角色不因摇杆漂移移动或转向），同时扳机、握持与按键仍正常响应；
   - 按菜单键打开 **SteamVR Dashboard**，确认手柄自动临时解冻、射线与摇杆滚屏均恢复正常；
   - 关闭 SteamVR Dashboard，确认经过短延时后手柄自动恢复至原冻结位置、摇杆再次自动锁零；
   - **独立锁摇杆防漂移测试**：在未冻结手柄的情况下，按 `Ctrl+Shift+J`（或在界面勾选持续锁定摇杆），确认手柄位置仍可自由追踪、摇杆漂移被屏蔽、扳机与按键仍正常响应；
   - 如需单手操作，切换目标手柄测试单手冻结、单手解冻与单手摇杆锁定；
   - 可测试 `Ctrl+Shift+F` / `Ctrl+Shift+L` / `Ctrl+Shift+U` / `Ctrl+Shift+J` 全局热键与系统托盘操作。
6. **卸载 / 还原**：关闭 SteamVR 后执行：
   ```powershell
   powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\uninstall_driver.ps1
   ```
   该脚本会调用 `vrpathreg.exe removedriver` 移除本驱动注册，并同步清理 `appconfig.json` 与 `vrappconfig` 中的随 SteamVR 自启配置。如需恢复更早的 SteamVR 设置，可从 Steam 目录 `config\steamvr.vrsettings.bak.<时间戳>` 还原。

---

## 目录结构

```text
SteamVRControllerFreeze/
├── common/                 # 驱动端与控制端共享的命名管道 IPC 协议定义
├── driver/                 # SteamVR OpenVR 服务端驱动 (driver_controllerfreeze.dll)
├── app/                    # Win32 原生控制端 (ControllerFreezeApp.exe)
├── tests/                  # Mock VRServer 端到端集成测试 (mock_vrserver_test.exe)
├── scripts/
│   ├── build.ps1           # CMake + Ninja 构建、打包与测试脚本
│   ├── install_driver.ps1  # 向 SteamVR 注册驱动加载项
│   └── uninstall_driver.ps1# 从 SteamVR 移除驱动加载项
├── third_party/            # MinHook 与 OpenVR 头文件/运行库
└── dist/                   # 构建产物发布目录
    ├── controllerfreeze/ # 可直接注册给 SteamVR 的驱动包
    └── app/                # ControllerFreezeApp.exe + openvr_api.dll
```

---

## 从源码构建与测试

需要支持 C++17 / C11 的 64 位 Windows 工具链（如 MinGW-w64 或 MSVC）、CMake ≥ 3.16 与 Ninja。

在 `SteamVRControllerFreeze/` 目录下执行：

```powershell
.\scripts\build.ps1 -Clean -RunTests
```

该命令会依次完成：
1. 清理 `build/` 与 `dist/` 并使用 Ninja 重新配置编译（Release）；
2. 将驱动包打包至 `dist\controllerfreeze\`、控制端打包至 `dist\app\`；
3. 运行 `mock_vrserver_test.exe`（进程内模拟 `vrserver.exe` 核心接口与真实命名管道 IPC，覆盖加载、设备注册、透传、倒计时冻结、`IVRDriverInput` 摇杆锁定与主动归零脉冲、扳机不误锁、Dashboard 放行/恢复、Space Drag 偏移保留、单手/双手解冻、独立持续锁摇杆防漂移与干净卸载全部 12 个步骤）；
4. 运行 `ControllerFreezeApp.exe --self-check`（校验配置读写往返、`openvr_api.dll` 定位与无驱动时 IPC 快速超时返回）。

常用参数：
- `-BuildType Debug`：切换 Debug 构建（默认 `Release`）
- `-Clean`：构建前清空 `build/` 与 `dist/`
- `-RunTests`：打包完成后执行集成测试与自检

---

## 排障指南

### 1. 查看驱动日志与配置
- 驱动日志：`%LOCALAPPDATA%\SteamVRControllerFreeze\driver.log`
- 控制端配置：`%LOCALAPPDATA%\SteamVRControllerFreeze\config.ini`
- 控制端界面右下角也提供打开日志目录的快捷按钮。若控制端显示 IPC 未连接，请先确认 `driver.log` 是否在启动 SteamVR 时产生 `Init 开始 / Hook 安装完成 / IPC 服务端已启动` 记录。

### 2. SteamVR 安全模式禁用了加载项
若 SteamVR 曾异常退出，可能会弹出安全模式提示并禁用第三方加载项（写入 `blocked_by_safe_mode: true`）。可通过以下任一方式重新启用：
- 在 SteamVR 设置 → 启动/关闭 → 管理加载项 中将 `controllerfreeze` 重新设为启用并重启 SteamVR；
- 或关闭 SteamVR 后重新运行一次 `.\scripts\install_driver.ps1`（会自动将 `blocked_by_safe_mode` 复位为 `false`）。

### 3. Virtual Desktop 的 Stage Tracking 设置提醒
使用 Virtual Desktop 时，如果开启或切换了 **Stage Tracking**（舞台追踪）或使用了 Space Drag 等房间偏移插件，请注意：
- 请在控制端保持 **保留游玩空间变换偏移** 为勾选状态，确保冻结时仍透传 `vecWorldFromDriverTranslation`；
- 若出现冻结后手柄随房间原点跳变或与预期参考系不一致，请先检查 VD 中 Stage Tracking 的开启状态，重新校准/固定游玩空间后再执行冻结。

---

## 许可证与第三方组件

本项目以 [MIT License](LICENSE) 开源。

第三方依赖归各自原作者所有：
- [ValveSoftware/openvr](https://github.com/ValveSoftware/openvr)（BSD-3-Clause）
- [TsudaKageyu/minhook](https://github.com/TsudaKageyu/minhook)（BSD-2-Clause）

