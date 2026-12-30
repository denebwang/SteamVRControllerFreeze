#include "settings.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cwchar>

namespace scf::app {
namespace {

constexpr const wchar_t* kAppFolderName = L"SteamVRControllerFreeze";
constexpr const wchar_t* kConfigFileName = L"config.ini";
constexpr const wchar_t* kSectionGeneral = L"General";
constexpr const wchar_t* kSectionDriver = L"Driver";

std::wstring GetParentDirectory(const std::wstring& path) {
    const std::size_t pos = path.find_last_of(L"\\/");
    if (pos == std::wstring::npos) {
        return {};
    }
    return path.substr(0, pos);
}

std::wstring GetEnvVar(const wchar_t* name) {
    DWORD needed = GetEnvironmentVariableW(name, nullptr, 0);
    if (needed == 0) {
        return {};
    }
    std::wstring buf(needed, L'\0');
    DWORD written = GetEnvironmentVariableW(name, buf.data(), needed);
    if (written == 0) {
        return {};
    }
    buf.resize(written);
    return buf;
}

bool WriteIniUint(const wchar_t* section,
                  const wchar_t* key,
                  uint32_t value,
                  const std::wstring& iniPath) {
    const std::wstring text = std::to_wstring(value);
    return WritePrivateProfileStringW(section, key, text.c_str(), iniPath.c_str()) != FALSE;
}

bool WriteIniFloat(const wchar_t* section,
                   const wchar_t* key,
                   float value,
                   const std::wstring& iniPath) {
    wchar_t buf[64] = {};
    swprintf(buf, std::size(buf), L"%.3f", static_cast<double>(value));
    return WritePrivateProfileStringW(section, key, buf, iniPath.c_str()) != FALSE;
}

float ReadIniFloat(const wchar_t* section,
                   const wchar_t* key,
                   float defaultValue,
                   const std::wstring& iniPath) {
    wchar_t defBuf[64] = {};
    swprintf(defBuf, std::size(defBuf), L"%.3f", static_cast<double>(defaultValue));
    wchar_t outBuf[64] = {};
    GetPrivateProfileStringW(
        section,
        key,
        defBuf,
        outBuf,
        static_cast<DWORD>(std::size(outBuf)),
        iniPath.c_str());

    wchar_t* endPtr = nullptr;
    const double parsed = wcstod(outBuf, &endPtr);
    if (endPtr == outBuf || !std::isfinite(parsed)) {
        return defaultValue;
    }
    return static_cast<float>(parsed);
}

void ClampSettings(AppSettings& s) noexcept {
    s.countdownSeconds = std::clamp<uint32_t>(s.countdownSeconds, 1, 300);
    const uint32_t rawHand = static_cast<uint32_t>(s.targetHand);
    if (rawHand > 2) {
        s.targetHand = scf::ipc::TargetHand::Both;
    }
    s.driverConfig.autoUnfreezeOnDashboard = s.driverConfig.autoUnfreezeOnDashboard ? 1 : 0;
    s.driverConfig.preservePlayspaceTransform = s.driverConfig.preservePlayspaceTransform ? 1 : 0;
    s.driverConfig.idleAutoFreezeEnabled = s.driverConfig.idleAutoFreezeEnabled ? 1 : 0;
    s.driverConfig.reserved0 = 0;
    s.driverConfig.idleAutoFreezeSeconds =
        std::clamp<uint32_t>(s.driverConfig.idleAutoFreezeSeconds, 1, 3600);
    if (!std::isfinite(s.driverConfig.idlePosThresholdMm) ||
        s.driverConfig.idlePosThresholdMm <= 0.1f) {
        s.driverConfig.idlePosThresholdMm = 8.0f;
    }
    if (!std::isfinite(s.driverConfig.idleRotThresholdDeg) ||
        s.driverConfig.idleRotThresholdDeg <= 0.1f) {
        s.driverConfig.idleRotThresholdDeg = 2.5f;
    }
    s.driverConfig.dashboardResumeDelayMs =
        std::clamp<uint32_t>(s.driverConfig.dashboardResumeDelayMs, 0, 5000);
    s.driverConfig.lockJoystickWhenFrozen = s.driverConfig.lockJoystickWhenFrozen ? 1 : 0;
    s.driverConfig.lockJoystickAlways = s.driverConfig.lockJoystickAlways ? 1 : 0;
    if (s.driverConfig.joystickLockTarget > 2) {
        s.driverConfig.joystickLockTarget = static_cast<uint8_t>(scf::ipc::TargetHand::Both);
    }
    s.driverConfig.reserved1 = 0;
}

}  // namespace

std::wstring GetDataDirectory() {
    std::wstring base = GetEnvVar(L"LOCALAPPDATA");
    if (base.empty()) {
        base = GetEnvVar(L"APPDATA");
    }
    if (base.empty()) {
        wchar_t exePath[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        base = GetParentDirectory(exePath);
    }
    if (!base.empty() && base.back() != L'\\' && base.back() != L'/') {
        base.push_back(L'\\');
    }
    return base + kAppFolderName;
}

std::wstring GetDefaultConfigPath() {
    return GetDataDirectory() + L"\\" + kConfigFileName;
}

bool EnsureDirectoryExists(const std::wstring& dirPath) {
    if (dirPath.empty()) {
        return false;
    }
    const DWORD existing = GetFileAttributesW(dirPath.c_str());
    if (existing != INVALID_FILE_ATTRIBUTES) {
        return (existing & FILE_ATTRIBUTE_DIRECTORY) != 0;
    }

    const std::wstring parent = GetParentDirectory(dirPath);
    if (!parent.empty() && parent != dirPath && parent.size() > 2) {
        if (!EnsureDirectoryExists(parent)) {
            return false;
        }
    }

    if (CreateDirectoryW(dirPath.c_str(), nullptr) != FALSE) {
        return true;
    }
    const DWORD err = GetLastError();
    if (err == ERROR_ALREADY_EXISTS) {
        const DWORD attrs = GetFileAttributesW(dirPath.c_str());
        return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
    }
    return false;
}

AppSettings LoadSettings(const std::wstring& iniPath) {
    AppSettings settings{};
    if (iniPath.empty()) {
        return settings;
    }

    const auto defaults = scf::ipc::MakeDefaultConfig();
    settings.countdownSeconds = GetPrivateProfileIntW(
        kSectionGeneral, L"CountdownSeconds", static_cast<INT>(settings.countdownSeconds), iniPath.c_str());
    const uint32_t rawHand = GetPrivateProfileIntW(
        kSectionGeneral, L"TargetHand", static_cast<INT>(settings.targetHand), iniPath.c_str());
    settings.targetHand = (rawHand <= 2)
                              ? static_cast<scf::ipc::TargetHand>(rawHand)
                              : scf::ipc::TargetHand::Both;

    settings.driverConfig.autoUnfreezeOnDashboard = static_cast<uint8_t>(GetPrivateProfileIntW(
        kSectionDriver, L"AutoUnfreezeOnDashboard", defaults.autoUnfreezeOnDashboard, iniPath.c_str()));
    settings.driverConfig.preservePlayspaceTransform = static_cast<uint8_t>(GetPrivateProfileIntW(
        kSectionDriver, L"PreservePlayspaceTransform", defaults.preservePlayspaceTransform, iniPath.c_str()));
    settings.driverConfig.idleAutoFreezeEnabled = static_cast<uint8_t>(GetPrivateProfileIntW(
        kSectionDriver, L"IdleAutoFreezeEnabled", defaults.idleAutoFreezeEnabled, iniPath.c_str()));
    settings.driverConfig.idleAutoFreezeSeconds = GetPrivateProfileIntW(
        kSectionDriver, L"IdleAutoFreezeSeconds", static_cast<INT>(defaults.idleAutoFreezeSeconds), iniPath.c_str());
    settings.driverConfig.idlePosThresholdMm =
        ReadIniFloat(kSectionDriver, L"IdlePosThresholdMm", defaults.idlePosThresholdMm, iniPath);
    settings.driverConfig.idleRotThresholdDeg =
        ReadIniFloat(kSectionDriver, L"IdleRotThresholdDeg", defaults.idleRotThresholdDeg, iniPath);
    settings.driverConfig.dashboardResumeDelayMs = GetPrivateProfileIntW(
        kSectionDriver, L"DashboardResumeDelayMs", static_cast<INT>(defaults.dashboardResumeDelayMs), iniPath.c_str());
    const UINT rawLockWhenFrozen = GetPrivateProfileIntW(
        kSectionDriver, L"LockJoystickWhenFrozen", defaults.lockJoystickWhenFrozen, iniPath.c_str());
    settings.driverConfig.lockJoystickWhenFrozen = rawLockWhenFrozen ? 1 : 0;
    const UINT rawLockAlways = GetPrivateProfileIntW(
        kSectionDriver, L"LockJoystickAlways", defaults.lockJoystickAlways, iniPath.c_str());
    settings.driverConfig.lockJoystickAlways = rawLockAlways ? 1 : 0;
    const UINT rawJoystickTarget = GetPrivateProfileIntW(
        kSectionDriver, L"JoystickLockTarget", defaults.joystickLockTarget, iniPath.c_str());
    settings.driverConfig.joystickLockTarget =
        (rawJoystickTarget <= 2) ? static_cast<uint8_t>(rawJoystickTarget)
                                 : static_cast<uint8_t>(scf::ipc::TargetHand::Both);

    ClampSettings(settings);
    return settings;
}

bool SaveSettings(const std::wstring& iniPath, const AppSettings& inputSettings) {
    if (iniPath.empty()) {
        return false;
    }

    AppSettings settings = inputSettings;
    ClampSettings(settings);

    const std::wstring parent = GetParentDirectory(iniPath);
    if (!parent.empty()) {
        if (!EnsureDirectoryExists(parent)) {
            return false;
        }
    }

    bool ok = true;
    ok &= WriteIniUint(kSectionGeneral, L"CountdownSeconds", settings.countdownSeconds, iniPath);
    ok &= WriteIniUint(kSectionGeneral, L"TargetHand", static_cast<uint32_t>(settings.targetHand), iniPath);

    ok &= WriteIniUint(kSectionDriver, L"AutoUnfreezeOnDashboard", settings.driverConfig.autoUnfreezeOnDashboard, iniPath);
    ok &= WriteIniUint(kSectionDriver, L"PreservePlayspaceTransform", settings.driverConfig.preservePlayspaceTransform, iniPath);
    ok &= WriteIniUint(kSectionDriver, L"IdleAutoFreezeEnabled", settings.driverConfig.idleAutoFreezeEnabled, iniPath);
    ok &= WriteIniUint(kSectionDriver, L"IdleAutoFreezeSeconds", settings.driverConfig.idleAutoFreezeSeconds, iniPath);
    ok &= WriteIniFloat(kSectionDriver, L"IdlePosThresholdMm", settings.driverConfig.idlePosThresholdMm, iniPath);
    ok &= WriteIniFloat(kSectionDriver, L"IdleRotThresholdDeg", settings.driverConfig.idleRotThresholdDeg, iniPath);
    ok &= WriteIniUint(kSectionDriver, L"DashboardResumeDelayMs", settings.driverConfig.dashboardResumeDelayMs, iniPath);
    ok &= WriteIniUint(kSectionDriver, L"LockJoystickWhenFrozen", settings.driverConfig.lockJoystickWhenFrozen, iniPath);
    ok &= WriteIniUint(kSectionDriver, L"LockJoystickAlways", settings.driverConfig.lockJoystickAlways, iniPath);
    ok &= WriteIniUint(kSectionDriver, L"JoystickLockTarget", settings.driverConfig.joystickLockTarget, iniPath);
    return ok;
}

AppSettings LoadSettings() {
    return LoadSettings(GetDefaultConfigPath());
}

bool SaveSettings(const AppSettings& settings) {
    return SaveSettings(GetDefaultConfigPath(), settings);
}

}  // namespace scf::app
