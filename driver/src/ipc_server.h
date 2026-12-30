#pragma once

// 基于命名管道（重叠 I/O + 停止事件）的后台 IPC 服务端。

#include <windows.h>

#include <atomic>

namespace scf::driver {

class FreezeManager;

class IpcServer {
public:
    IpcServer() = default;
    ~IpcServer();

    IpcServer(const IpcServer&) = delete;
    IpcServer& operator=(const IpcServer&) = delete;

    // 启动后台命名管道监听线程
    bool Start(FreezeManager* manager);

    // 触发停止事件并在 50ms 内干净退出线程
    void Stop();

private:
    static DWORD WINAPI ThreadEntry(LPVOID param);
    void ServerThreadLoop();
    bool WaitOverlapped(HANDLE pipe, OVERLAPPED& ov, DWORD timeoutMs, DWORD& bytesTransferred) const;
    bool ReadExact(HANDLE pipe, void* buffer, DWORD size, DWORD timeoutMs) const;
    bool WriteExact(HANDLE pipe, const void* buffer, DWORD size, DWORD timeoutMs) const;
    void HandleClient(HANDLE pipe);

    FreezeManager* manager_ = nullptr;
    HANDLE stopEvent_ = nullptr;
    HANDLE ioEvent_ = nullptr;
    HANDLE threadHandle_ = nullptr;
    std::atomic<bool> running_{false};
};

}  // namespace scf::driver
