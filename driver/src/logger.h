#pragma once

// 线程安全日志器：同时写入 OpenVR 驱动日志与 %LOCALAPPDATA%\SteamVRControllerFreeze\driver.log。

#include <windows.h>

#include "openvr_driver.h"
#include "win_sync.h"

namespace scf::driver {

class Logger {
public:
    static Logger& Instance() noexcept;

    // 初始化日志器：记录 IVRDriverLog 指针并打开本地日志文件（若可创建目录）
    void Init(vr::IVRDriverLog* driverLog);

    // 卸载前清理 IVRDriverLog 指针并关闭日志文件句柄
    void Shutdown();

    // 写入格式化日志行（线程安全）
    void Log(const char* level, const char* fmt, ...);
    void Info(const char* fmt, ...);
    void Warn(const char* fmt, ...);
    void Error(const char* fmt, ...);

private:
    Logger() = default;
    ~Logger();
    Logger(const Logger&) = delete;
    Logger& operator=(const Logger&) = delete;

    void WriteFormatted(const char* level, const char* fmt, va_list args);
    void OpenLogFileLocked();
    void CloseLogFileLocked();

    WinMutex mutex_;
    vr::IVRDriverLog* driverLog_ = nullptr;
    HANDLE logFile_ = INVALID_HANDLE_VALUE;
};

}  // namespace scf::driver
