#pragma once

// 轻量 Win32 SRWLOCK 互斥锁封装（避免 MinGW posix-thread 工具链引入 libwinpthread 依赖）。

#include <windows.h>

namespace scf::driver {

class WinMutex {
public:
    WinMutex() noexcept = default;
    WinMutex(const WinMutex&) = delete;
    WinMutex& operator=(const WinMutex&) = delete;

    void lock() noexcept { AcquireSRWLockExclusive(&lock_); }
    void unlock() noexcept { ReleaseSRWLockExclusive(&lock_); }

private:
    SRWLOCK lock_ = SRWLOCK_INIT;
};

class WinLockGuard {
public:
    explicit WinLockGuard(WinMutex& mutex) noexcept : mutex_(mutex) { mutex_.lock(); }
    ~WinLockGuard() { mutex_.unlock(); }

    WinLockGuard(const WinLockGuard&) = delete;
    WinLockGuard& operator=(const WinLockGuard&) = delete;

private:
    WinMutex& mutex_;
};

}  // namespace scf::driver
