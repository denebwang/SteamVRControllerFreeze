#pragma once

// 命名管道 IPC 客户端封装：与驱动端 SteamVRControllerFreeze_IPC 通信。
// 所有调用均带严格超时（默认 180ms），确保在驱动未启动或异常阻塞时不会卡顿 UI。

#include <cstdint>
#include <string>

#include "ipc_protocol.h"
#include "win_sync.h"

namespace scf::app {

// 单次 IPC 调用结果
struct IpcResult {
    bool connected = false;           // 是否成功连接并完成报文收发
    bool ok = false;                  // connected && response.ok != 0
    uint32_t win32Error = 0;          // 失败时的 Win32 错误码
    std::wstring errorText;           // 人类可读的错误或状态说明
    scf::ipc::IpcResponse response{}; // 驱动返回的响应报文
};

class IpcClient {
public:
    explicit IpcClient(std::wstring pipeName = scf::ipc::kIpcPipeName,
                       uint32_t timeoutMs = 180);

    IpcResult Ping() const;
    IpcResult GetStatus() const;
    IpcResult StartCountdown(scf::ipc::TargetHand target, uint32_t delayMs) const;
    IpcResult FreezeNow(scf::ipc::TargetHand target) const;
    IpcResult Unfreeze(scf::ipc::TargetHand target) const;
    IpcResult SetConfig(const scf::ipc::DriverConfig& config) const;
    IpcResult SetDashboardState(bool visible) const;

    const std::wstring& PipeName() const noexcept { return pipeName_; }
    uint32_t TimeoutMs() const noexcept { return timeoutMs_; }

private:
    IpcResult SendRequest(scf::ipc::IpcRequest request) const;

    std::wstring pipeName_;
    uint32_t timeoutMs_;
    mutable WinMutex ioMutex_;
};

// 将 UTF-8 字符串安全转换为 UTF-16 std::wstring
std::wstring Utf8ToWide(const char* utf8, std::size_t maxLen);

}  // namespace scf::app
