#include "logger.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>

namespace scf::driver {

namespace {

constexpr const wchar_t* kLogDirName = L"SteamVRControllerFreeze";
constexpr const wchar_t* kLogFileName = L"driver.log";
constexpr std::size_t kMessageBufferSize = 1024;
constexpr std::size_t kLineBufferSize = 1200;

}  // namespace

Logger& Logger::Instance() noexcept {
    static Logger instance;
    return instance;
}

Logger::~Logger() {
    Shutdown();
}

void Logger::Init(vr::IVRDriverLog* driverLog) {
    WinLockGuard lock(mutex_);
    driverLog_ = driverLog;
    if (logFile_ == INVALID_HANDLE_VALUE) {
        OpenLogFileLocked();
    }
}

void Logger::Shutdown() {
    WinLockGuard lock(mutex_);
    driverLog_ = nullptr;
    CloseLogFileLocked();
}

void Logger::OpenLogFileLocked() {
    DWORD required = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
    if (required == 0) {
        return;
    }

    std::wstring localAppData(required, L'\0');
    DWORD written = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData.data(), required);
    if (written == 0 || written >= required) {
        return;
    }
    localAppData.resize(written);

    std::wstring logDir = localAppData;
    if (!logDir.empty() && logDir.back() != L'\\' && logDir.back() != L'/') {
        logDir.push_back(L'\\');
    }
    logDir += kLogDirName;

    // 创建目录（若已存在则返回 ERROR_ALREADY_EXISTS，属正常情况）
    if (!CreateDirectoryW(logDir.c_str(), nullptr)) {
        const DWORD err = GetLastError();
        if (err != ERROR_ALREADY_EXISTS) {
            return;
        }
    }

    std::wstring logPath = logDir + L"\\" + kLogFileName;
    logFile_ = CreateFileW(
        logPath.c_str(),
        FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
}

void Logger::CloseLogFileLocked() {
    if (logFile_ != INVALID_HANDLE_VALUE) {
        CloseHandle(logFile_);
        logFile_ = INVALID_HANDLE_VALUE;
    }
}

void Logger::WriteFormatted(const char* level, const char* fmt, va_list args) {
    if (fmt == nullptr) {
        return;
    }

    char message[kMessageBufferSize] = {};
    std::vsnprintf(message, sizeof(message), fmt, args);

    SYSTEMTIME st{};
    GetLocalTime(&st);

    char fileLine[kLineBufferSize] = {};
    int lineLen = std::snprintf(
        fileLine,
        sizeof(fileLine),
        "[%04u-%02u-%02u %02u:%02u:%02u.%03u] [%s] %s\r\n",
        static_cast<unsigned>(st.wYear),
        static_cast<unsigned>(st.wMonth),
        static_cast<unsigned>(st.wDay),
        static_cast<unsigned>(st.wHour),
        static_cast<unsigned>(st.wMinute),
        static_cast<unsigned>(st.wSecond),
        static_cast<unsigned>(st.wMilliseconds),
        level ? level : "INFO",
        message);

    char vrLine[kLineBufferSize] = {};
    std::snprintf(vrLine, sizeof(vrLine), "[%s] %s", level ? level : "INFO", message);

    WinLockGuard lock(mutex_);
    if (driverLog_ != nullptr) {
        driverLog_->Log(vrLine);
    }
    if (logFile_ != INVALID_HANDLE_VALUE && lineLen > 0) {
        const DWORD bytesToWrite =
            static_cast<DWORD>(static_cast<std::size_t>(lineLen) < sizeof(fileLine) ? lineLen : sizeof(fileLine) - 1);
        DWORD bytesWritten = 0;
        WriteFile(logFile_, fileLine, bytesToWrite, &bytesWritten, nullptr);
    }
}

void Logger::Log(const char* level, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    WriteFormatted(level, fmt, args);
    va_end(args);
}

void Logger::Info(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    WriteFormatted("INFO", fmt, args);
    va_end(args);
}

void Logger::Warn(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    WriteFormatted("WARN", fmt, args);
    va_end(args);
}

void Logger::Error(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    WriteFormatted("ERROR", fmt, args);
    va_end(args);
}

}  // namespace scf::driver
