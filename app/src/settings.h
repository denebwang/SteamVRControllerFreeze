#pragma once

// 控制端配置读写：%LOCALAPPDATA%\SteamVRControllerFreeze\config.ini

#include <cstdint>
#include <string>

#include "ipc_protocol.h"

namespace scf::app {

struct AppSettings {
    uint32_t countdownSeconds = 5;
    scf::ipc::TargetHand targetHand = scf::ipc::TargetHand::Both;
    scf::ipc::DriverConfig driverConfig = scf::ipc::MakeDefaultConfig();
};

// 获取数据与日志目录：%LOCALAPPDATA%\SteamVRControllerFreeze
std::wstring GetDataDirectory();

// 获取默认配置文件路径：%LOCALAPPDATA%\SteamVRControllerFreeze\config.ini
std::wstring GetDefaultConfigPath();

// 确保目录存在（支持逐级创建）
bool EnsureDirectoryExists(const std::wstring& dirPath);

// 从指定 INI 文件加载配置；文件不存在或字段缺失时使用默认值并做范围裁剪
AppSettings LoadSettings(const std::wstring& iniPath);

// 将配置保存到指定 INI 文件
bool SaveSettings(const std::wstring& iniPath, const AppSettings& settings);

// 便捷封装：读写默认 config.ini
AppSettings LoadSettings();
bool SaveSettings(const AppSettings& settings);

}  // namespace scf::app
