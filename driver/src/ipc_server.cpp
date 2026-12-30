#include "ipc_server.h"

#include <cstdint>
#include <cstring>

#include "freeze_manager.h"
#include "ipc_protocol.h"
#include "logger.h"

namespace scf::driver {

namespace {

constexpr DWORD kPipeBufferSize = 4096;
constexpr DWORD kIoTimeoutMs = 500;
constexpr DWORD kRetryDelayMs = 50;

}  // namespace

IpcServer::~IpcServer() {
    Stop();
}

bool IpcServer::Start(FreezeManager* manager) {
    if (manager == nullptr) {
        Logger::Instance().Error("IpcServer::Start 参数 manager 为空");
        return false;
    }

    Stop();
    manager_ = manager;

    stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ioEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (stopEvent_ == nullptr || ioEvent_ == nullptr) {
        Logger::Instance().Error("创建 IPC 同步事件失败: err=%lu", GetLastError());
        if (stopEvent_ != nullptr) {
            CloseHandle(stopEvent_);
            stopEvent_ = nullptr;
        }
        if (ioEvent_ != nullptr) {
            CloseHandle(ioEvent_);
            ioEvent_ = nullptr;
        }
        manager_ = nullptr;
        return false;
    }

    running_.store(true, std::memory_order_release);
    threadHandle_ = CreateThread(nullptr, 0, &IpcServer::ThreadEntry, this, 0, nullptr);
    if (threadHandle_ == nullptr) {
        Logger::Instance().Error("创建 IPC 监听线程失败: err=%lu", GetLastError());
        running_.store(false, std::memory_order_release);
        CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
        CloseHandle(ioEvent_);
        ioEvent_ = nullptr;
        manager_ = nullptr;
        return false;
    }
    Logger::Instance().Info("IPC 服务端已启动: \\\\.\\pipe\\SteamVRControllerFreeze_IPC");
    return true;
}

void IpcServer::Stop() {
    const bool wasRunning = running_.exchange(false, std::memory_order_acq_rel);
    if (stopEvent_ != nullptr) {
        SetEvent(stopEvent_);
    }
    if (threadHandle_ != nullptr) {
        WaitForSingleObject(threadHandle_, INFINITE);
        CloseHandle(threadHandle_);
        threadHandle_ = nullptr;
    }
    if (stopEvent_ != nullptr) {
        CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
    }
    if (ioEvent_ != nullptr) {
        CloseHandle(ioEvent_);
        ioEvent_ = nullptr;
    }
    manager_ = nullptr;
    if (wasRunning) {
        Logger::Instance().Info("IPC 服务端已停止");
    }
}

DWORD WINAPI IpcServer::ThreadEntry(LPVOID param) {
    auto* self = static_cast<IpcServer*>(param);
    if (self != nullptr) {
        self->ServerThreadLoop();
    }
    return 0;
}

bool IpcServer::WaitOverlapped(
    HANDLE pipe,
    OVERLAPPED& ov,
    DWORD timeoutMs,
    DWORD& bytesTransferred) const {
    bytesTransferred = 0;
    HANDLE waitHandles[2] = {stopEvent_, ioEvent_};
    const DWORD waitResult = WaitForMultipleObjects(2, waitHandles, FALSE, timeoutMs);

    if (waitResult == WAIT_OBJECT_0 + 1) {
        return GetOverlappedResult(pipe, &ov, &bytesTransferred, FALSE) != FALSE;
    }

    // 收到停止事件或超时：必须取消未完成的重叠 I/O 并等待内核收尾，避免栈上 OVERLAPPED 失效
    CancelIoEx(pipe, &ov);
    DWORD drainedBytes = 0;
    GetOverlappedResult(pipe, &ov, &drainedBytes, TRUE);
    return false;
}

bool IpcServer::ReadExact(HANDLE pipe, void* buffer, DWORD size, DWORD timeoutMs) const {
    auto* dst = static_cast<uint8_t*>(buffer);
    DWORD totalRead = 0;

    while (totalRead < size && running_.load(std::memory_order_acquire)) {
        ResetEvent(ioEvent_);
        OVERLAPPED ov{};
        ov.hEvent = ioEvent_;

        DWORD bytesRead = 0;
        const BOOL ok = ReadFile(pipe, dst + totalRead, size - totalRead, &bytesRead, &ov);
        if (ok) {
            if (bytesRead == 0) {
                return false;
            }
            totalRead += bytesRead;
            continue;
        }

        const DWORD err = GetLastError();
        if (err == ERROR_IO_PENDING) {
            if (!WaitOverlapped(pipe, ov, timeoutMs, bytesRead)) {
                return false;
            }
            if (bytesRead == 0) {
                return false;
            }
            totalRead += bytesRead;
        } else {
            return false;
        }
    }

    return totalRead == size;
}

bool IpcServer::WriteExact(HANDLE pipe, const void* buffer, DWORD size, DWORD timeoutMs) const {
    const auto* src = static_cast<const uint8_t*>(buffer);
    DWORD totalWritten = 0;

    while (totalWritten < size && running_.load(std::memory_order_acquire)) {
        ResetEvent(ioEvent_);
        OVERLAPPED ov{};
        ov.hEvent = ioEvent_;

        DWORD bytesWritten = 0;
        const BOOL ok = WriteFile(pipe, src + totalWritten, size - totalWritten, &bytesWritten, &ov);
        if (ok) {
            if (bytesWritten == 0) {
                return false;
            }
            totalWritten += bytesWritten;
            continue;
        }

        const DWORD err = GetLastError();
        if (err == ERROR_IO_PENDING) {
            if (!WaitOverlapped(pipe, ov, timeoutMs, bytesWritten)) {
                return false;
            }
            if (bytesWritten == 0) {
                return false;
            }
            totalWritten += bytesWritten;
        } else {
            return false;
        }
    }

    return totalWritten == size;
}

void IpcServer::HandleClient(HANDLE pipe) {
    scf::ipc::IpcRequest req{};
    if (!ReadExact(pipe, &req, static_cast<DWORD>(sizeof(req)), kIoTimeoutMs)) {
        return;
    }

    scf::ipc::IpcResponse resp{};
    if (req.magic != scf::ipc::kIpcRequestMagic || req.version != scf::ipc::kIpcProtocolVersion) {
        resp.magic = scf::ipc::kIpcResponseMagic;
        resp.version = scf::ipc::kIpcProtocolVersion;
        resp.ok = 0;
        constexpr const char* kErrMsg = "无效的 IPC 请求魔数或协议版本";
        std::strncpy(resp.message, kErrMsg, sizeof(resp.message) - 1);
        resp.message[sizeof(resp.message) - 1] = '\0';
        Logger::Instance().Warn(
            "收到非法 IPC 请求: magic=0x%08X, version=%u",
            req.magic,
            req.version);
    } else if (manager_ != nullptr) {
        manager_->HandleRequest(req, resp);
    }

    if (WriteExact(pipe, &resp, static_cast<DWORD>(sizeof(resp)), kIoTimeoutMs)) {
        if (running_.load(std::memory_order_acquire)) {
            FlushFileBuffers(pipe);
        }
    }
}

void IpcServer::ServerThreadLoop() {
    HANDLE pipe = INVALID_HANDLE_VALUE;

    while (running_.load(std::memory_order_acquire)) {
        if (pipe == INVALID_HANDLE_VALUE) {
            pipe = CreateNamedPipeW(
                scf::ipc::kIpcPipeName,
                PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT,
                1,
                kPipeBufferSize,
                kPipeBufferSize,
                0,
                nullptr);

            if (pipe == INVALID_HANDLE_VALUE) {
                Logger::Instance().Error("CreateNamedPipeW 失败: err=%lu", GetLastError());
                WaitForSingleObject(stopEvent_, kRetryDelayMs);
                continue;
            }
        }

        ResetEvent(ioEvent_);
        OVERLAPPED connectOv{};
        connectOv.hEvent = ioEvent_;

        BOOL connected = ConnectNamedPipe(pipe, &connectOv);
        if (!connected) {
            const DWORD err = GetLastError();
            if (err == ERROR_PIPE_CONNECTED) {
                connected = TRUE;
            } else if (err == ERROR_IO_PENDING) {
                HANDLE waitHandles[2] = {stopEvent_, ioEvent_};
                const DWORD waitResult = WaitForMultipleObjects(2, waitHandles, FALSE, INFINITE);
                if (waitResult == WAIT_OBJECT_0 + 1) {
                    DWORD dummy = 0;
                    connected = GetOverlappedResult(pipe, &connectOv, &dummy, FALSE);
                } else {
                    // 收到停止信号：取消挂起连接并等待内核完成清理
                    CancelIoEx(pipe, &connectOv);
                    DWORD dummy = 0;
                    GetOverlappedResult(pipe, &connectOv, &dummy, TRUE);
                    break;
                }
            } else {
                CloseHandle(pipe);
                pipe = INVALID_HANDLE_VALUE;
                WaitForSingleObject(stopEvent_, kRetryDelayMs);
                continue;
            }
        }

        if (connected && running_.load(std::memory_order_acquire)) {
            HandleClient(pipe);
        }

        DisconnectNamedPipe(pipe);
    }

    if (pipe != INVALID_HANDLE_VALUE) {
        CloseHandle(pipe);
    }
}

}  // namespace scf::driver
