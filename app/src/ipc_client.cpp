#include "ipc_client.h"

#include <windows.h>

#include <algorithm>
#include <cstring>

namespace scf::app {
namespace {

uint32_t RemainingTimeoutMs(ULONGLONG deadlineTick) noexcept {
    const ULONGLONG now = GetTickCount64();
    if (now >= deadlineTick) {
        return 0;
    }
    const ULONGLONG diff = deadlineTick - now;
    return static_cast<uint32_t>(std::min<ULONGLONG>(diff, 60000));
}

// 使用 OVERLAPPED 异步 I/O 实现带硬超时的定长写入，防止驱动卡死导致 UI 挂起
bool WriteExactWithTimeout(HANDLE pipe,
                           const void* data,
                           DWORD size,
                           ULONGLONG deadlineTick,
                           HANDLE eventHandle,
                           DWORD* outError) {
    DWORD totalWritten = 0;
    const auto* bytes = static_cast<const uint8_t*>(data);

    while (totalWritten < size) {
        ResetEvent(eventHandle);
        OVERLAPPED ov{};
        ov.hEvent = eventHandle;

        DWORD chunk = 0;
        const BOOL ok = WriteFile(pipe, bytes + totalWritten, size - totalWritten, &chunk, &ov);
        if (!ok) {
            const DWORD err = GetLastError();
            if (err != ERROR_IO_PENDING) {
                if (outError) {
                    *outError = err;
                }
                return false;
            }

            const DWORD waitMs = RemainingTimeoutMs(deadlineTick);
            const DWORD waitRes = WaitForSingleObject(eventHandle, waitMs);
            if (waitRes != WAIT_OBJECT_0) {
                CancelIoEx(pipe, &ov);
                // 等待取消完成，避免栈上 OVERLAPPED 失效
                DWORD dummy = 0;
                GetOverlappedResult(pipe, &ov, &dummy, TRUE);
                if (outError) {
                    *outError = (waitRes == WAIT_TIMEOUT) ? WAIT_TIMEOUT : GetLastError();
                }
                return false;
            }

            if (!GetOverlappedResult(pipe, &ov, &chunk, FALSE)) {
                if (outError) {
                    *outError = GetLastError();
                }
                return false;
            }
        }

        if (chunk == 0) {
            if (outError) {
                *outError = ERROR_WRITE_FAULT;
            }
            return false;
        }
        totalWritten += chunk;
    }

    return true;
}

// 使用 OVERLAPPED 异步 I/O 实现带硬超时的定长读取
bool ReadExactWithTimeout(HANDLE pipe,
                          void* buffer,
                          DWORD size,
                          ULONGLONG deadlineTick,
                          HANDLE eventHandle,
                          DWORD* outBytesRead,
                          DWORD* outError) {
    DWORD totalRead = 0;
    auto* bytes = static_cast<uint8_t*>(buffer);

    while (totalRead < size) {
        ResetEvent(eventHandle);
        OVERLAPPED ov{};
        ov.hEvent = eventHandle;

        DWORD chunk = 0;
        const BOOL ok = ReadFile(pipe, bytes + totalRead, size - totalRead, &chunk, &ov);
        if (!ok) {
            const DWORD err = GetLastError();
            if (err == ERROR_MORE_DATA) {
                // 消息模式下还有剩余字节，继续读满缓冲区
                totalRead += chunk;
                continue;
            }
            if (err != ERROR_IO_PENDING) {
                if (outError) {
                    *outError = err;
                }
                if (outBytesRead) {
                    *outBytesRead = totalRead;
                }
                return false;
            }

            const DWORD waitMs = RemainingTimeoutMs(deadlineTick);
            const DWORD waitRes = WaitForSingleObject(eventHandle, waitMs);
            if (waitRes != WAIT_OBJECT_0) {
                CancelIoEx(pipe, &ov);
                DWORD dummy = 0;
                GetOverlappedResult(pipe, &ov, &dummy, TRUE);
                if (outError) {
                    *outError = (waitRes == WAIT_TIMEOUT) ? WAIT_TIMEOUT : GetLastError();
                }
                if (outBytesRead) {
                    *outBytesRead = totalRead;
                }
                return false;
            }

            if (!GetOverlappedResult(pipe, &ov, &chunk, FALSE)) {
                const DWORD resErr = GetLastError();
                if (resErr == ERROR_MORE_DATA) {
                    totalRead += chunk;
                    continue;
                }
                if (outError) {
                    *outError = resErr;
                }
                if (outBytesRead) {
                    *outBytesRead = totalRead;
                }
                return false;
            }
        }

        if (chunk == 0) {
            if (outError) {
                *outError = ERROR_BROKEN_PIPE;
            }
            if (outBytesRead) {
                *outBytesRead = totalRead;
            }
            return false;
        }
        totalRead += chunk;
    }

    if (outBytesRead) {
        *outBytesRead = totalRead;
    }
    return true;
}

std::wstring FormatWin32ErrorMessage(DWORD err) {
    switch (err) {
        case ERROR_FILE_NOT_FOUND:
            return L"未检测到驱动命名管道";
        case ERROR_PIPE_BUSY:
        case ERROR_SEM_TIMEOUT:
            return L"驱动 IPC 管道繁忙（超时）";
        case WAIT_TIMEOUT:
            return L"驱动 IPC 通信超时";
        case ERROR_BROKEN_PIPE:
            return L"驱动 IPC 连接已断开";
        default:
            break;
    }
    wchar_t buf[256] = {};
    const DWORD n = FormatMessageW(
        FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr,
        err,
        0,
        buf,
        static_cast<DWORD>(std::size(buf) - 1),
        nullptr);
    if (n == 0) {
        return L"IPC 错误码 " + std::to_wstring(err);
    }
    std::wstring msg(buf, n);
    while (!msg.empty() && (msg.back() == L'\r' || msg.back() == L'\n' || msg.back() == L' ')) {
        msg.pop_back();
    }
    return msg;
}

scf::ipc::IpcRequest MakeBaseRequest(scf::ipc::CommandType cmd) noexcept {
    scf::ipc::IpcRequest req{};
    req.magic = scf::ipc::kIpcRequestMagic;
    req.version = scf::ipc::kIpcProtocolVersion;
    req.command = cmd;
    req.targetHand = scf::ipc::TargetHand::Both;
    req.config = scf::ipc::MakeDefaultConfig();
    return req;
}

}  // namespace

std::wstring Utf8ToWide(const char* utf8, std::size_t maxLen) {
    if (!utf8 || maxLen == 0) {
        return {};
    }
    const std::size_t len = strnlen(utf8, maxLen);
    if (len == 0) {
        return {};
    }
    const int needed = MultiByteToWideChar(CP_UTF8, 0, utf8, static_cast<int>(len), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8, static_cast<int>(len), out.data(), needed);
    return out;
}

IpcClient::IpcClient(std::wstring pipeName, uint32_t timeoutMs)
    : pipeName_(std::move(pipeName)), timeoutMs_(std::max<uint32_t>(timeoutMs, 50)) {}

IpcResult IpcClient::Ping() const {
    return SendRequest(MakeBaseRequest(scf::ipc::CommandType::Ping));
}

IpcResult IpcClient::GetStatus() const {
    return SendRequest(MakeBaseRequest(scf::ipc::CommandType::GetStatus));
}

IpcResult IpcClient::StartCountdown(scf::ipc::TargetHand target, uint32_t delayMs) const {
    auto req = MakeBaseRequest(scf::ipc::CommandType::StartCountdown);
    req.targetHand = target;
    req.delayMs = delayMs;
    return SendRequest(req);
}

IpcResult IpcClient::FreezeNow(scf::ipc::TargetHand target) const {
    auto req = MakeBaseRequest(scf::ipc::CommandType::FreezeNow);
    req.targetHand = target;
    return SendRequest(req);
}

IpcResult IpcClient::Unfreeze(scf::ipc::TargetHand target) const {
    auto req = MakeBaseRequest(scf::ipc::CommandType::Unfreeze);
    req.targetHand = target;
    return SendRequest(req);
}

IpcResult IpcClient::SetConfig(const scf::ipc::DriverConfig& config) const {
    auto req = MakeBaseRequest(scf::ipc::CommandType::SetConfig);
    req.config = config;
    return SendRequest(req);
}

IpcResult IpcClient::SetDashboardState(bool visible) const {
    auto req = MakeBaseRequest(scf::ipc::CommandType::SetDashboardState);
    req.dashboardVisible = visible ? 1 : 0;
    return SendRequest(req);
}

IpcResult IpcClient::SendRequest(scf::ipc::IpcRequest request) const {
    WinLockGuard lock(ioMutex_);

    IpcResult result{};
    const ULONGLONG deadlineTick = GetTickCount64() + timeoutMs_;

    HANDLE pipe = INVALID_HANDLE_VALUE;
    while (true) {
        pipe = CreateFileW(
            pipeName_.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            0,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED,
            nullptr);

        if (pipe != INVALID_HANDLE_VALUE) {
            break;
        }

        const DWORD err = GetLastError();
        if (err == ERROR_PIPE_BUSY) {
            const DWORD waitMs = std::min<DWORD>(RemainingTimeoutMs(deadlineTick), 150);
            if (waitMs > 0 && WaitNamedPipeW(pipeName_.c_str(), waitMs)) {
                continue;
            }
            result.win32Error = (waitMs == 0) ? ERROR_SEM_TIMEOUT : GetLastError();
            result.errorText = FormatWin32ErrorMessage(result.win32Error);
            return result;
        }

        result.win32Error = err;
        result.errorText = FormatWin32ErrorMessage(err);
        return result;
    }

    // 确保句柄总是被释放
    struct HandleGuard {
        HANDLE h;
        ~HandleGuard() {
            if (h && h != INVALID_HANDLE_VALUE) {
                CloseHandle(h);
            }
        }
    };
    HandleGuard pipeGuard{pipe};

    DWORD mode = PIPE_READMODE_MESSAGE;
    // 若服务端创建的是字节流管道，切换失败不影响定长收发
    SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr);

    HANDLE eventHandle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!eventHandle) {
        result.win32Error = GetLastError();
        result.errorText = FormatWin32ErrorMessage(result.win32Error);
        return result;
    }
    HandleGuard eventGuard{eventHandle};

    DWORD ioErr = 0;
    if (!WriteExactWithTimeout(
            pipe,
            &request,
            static_cast<DWORD>(sizeof(request)),
            deadlineTick,
            eventHandle,
            &ioErr)) {
        result.win32Error = ioErr;
        result.errorText = FormatWin32ErrorMessage(ioErr);
        return result;
    }

    DWORD bytesRead = 0;
    if (!ReadExactWithTimeout(
            pipe,
            &result.response,
            static_cast<DWORD>(sizeof(result.response)),
            deadlineTick,
            eventHandle,
            &bytesRead,
            &ioErr)) {
        result.win32Error = ioErr;
        result.errorText = FormatWin32ErrorMessage(ioErr);
        return result;
    }

    if (bytesRead != sizeof(result.response)) {
        result.win32Error = ERROR_INVALID_DATA;
        result.errorText = L"IPC 响应长度不匹配";
        return result;
    }

    if (result.response.magic != scf::ipc::kIpcResponseMagic ||
        result.response.version != scf::ipc::kIpcProtocolVersion) {
        result.win32Error = ERROR_INVALID_DATA;
        result.errorText = L"IPC 响应魔数或协议版本不匹配";
        return result;
    }

    // 保证响应字符串以 '\0' 结尾
    result.response.message[scf::ipc::kMaxMessageLength - 1] = '\0';
    for (uint32_t i = 0; i < scf::ipc::kMaxTrackedControllers; ++i) {
        result.response.controllers[i].serial[scf::ipc::kMaxSerialLength - 1] = '\0';
    }

    result.connected = true;
    result.ok = (result.response.ok != 0);
    result.errorText = Utf8ToWide(result.response.message, scf::ipc::kMaxMessageLength);
    return result;
}

}  // namespace scf::app
