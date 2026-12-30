#pragma once

// 轻量原生 Win32 同步原语封装（SRWLOCK）。
// 使用原生 Win32 API 替代 std::thread / std::mutex / std::condition_variable，
// 避免 MinGW-w64 静态链接时引入 libwinpthread.a（部分发行版存在 UCRT/MSVCRT 混用链接问题）。

#include <windows.h>

namespace scf::app {

class WinMutex {
public:
    WinMutex() noexcept = default;
    ~WinMutex() noexcept = default;

    WinMutex(const WinMutex&) = delete;
    WinMutex& operator=(const WinMutex&) = delete;

    void Lock() noexcept { AcquireSRWLockExclusive(&lock_); }
    void Unlock() noexcept { ReleaseSRWLockExclusive(&lock_); }

private:
    SRWLOCK lock_ = SRWLOCK_INIT;
};

class WinLockGuard {
public:
    explicit WinLockGuard(WinMutex& mutex) noexcept : mutex_(mutex) { mutex_.Lock(); }
    ~WinLockGuard() noexcept { mutex_.Unlock(); }

    WinLockGuard(const WinLockGuard&) = delete;
    WinLockGuard& operator=(const WinLockGuard&) = delete;

private:
    WinMutex& mutex_;
};

}  // namespace scf::app
