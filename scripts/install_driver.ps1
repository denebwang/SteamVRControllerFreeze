param(
    [switch]$Force,
    [switch]$DisableAutoLaunch
)

$ErrorActionPreference = 'Stop'

$RepoRoot = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$DistDriverDir = [System.IO.Path]::GetFullPath((Join-Path $RepoRoot 'dist\controllerfreeze'))
$LegacyDistDriverDir = [System.IO.Path]::GetFullPath((Join-Path $RepoRoot 'dist\01controllerfreeze'))
$DriverDllPath = Join-Path $DistDriverDir 'bin\win64\driver_controllerfreeze.dll'
$DistAppDir = [System.IO.Path]::GetFullPath((Join-Path $RepoRoot 'dist\app'))
$AppExePath = Join-Path $DistAppDir 'ControllerFreezeApp.exe'
$AppManifestPath = Join-Path $DistAppDir 'manifest.vrmanifest'
$AppKey = 'local.steamvr.controllerfreeze'

# 从注册表定位 Steam 安装目录
function Find-SteamPath {
    $regEntries = @(
        @{ Path = 'HKCU:\Software\Valve\Steam'; Name = 'SteamPath' },
        @{ Path = 'HKLM:\SOFTWARE\WOW6432Node\Valve\Steam'; Name = 'InstallPath' },
        @{ Path = 'HKLM:\SOFTWARE\Valve\Steam'; Name = 'InstallPath' }
    )
    foreach ($entry in $regEntries) {
        if (Test-Path -LiteralPath $entry.Path) {
            $val = (Get-ItemProperty -LiteralPath $entry.Path -Name $entry.Name -ErrorAction SilentlyContinue).($entry.Name)
            if (-not [string]::IsNullOrWhiteSpace($val)) {
                $normalized = ($val -replace '/', '\').TrimEnd('\')
                if (Test-Path -LiteralPath $normalized -PathType Container) {
                    return $normalized
                }
            }
        }
    }
    return $null
}

# 从 Steam 主目录及 libraryfolders.vdf 定位 SteamVR vrpathreg.exe
function Find-VrPathReg {
    param([Parameter(Mandatory = $true)][string]$SteamPath)

    $libraries = [System.Collections.Generic.List[string]]::new()
    $libraries.Add($SteamPath)

    $libVdf = Join-Path $SteamPath 'steamapps\libraryfolders.vdf'
    if (Test-Path -LiteralPath $libVdf -PathType Leaf) {
        $vdfText = Get-Content -LiteralPath $libVdf -Raw -Encoding UTF8
        $matches = [regex]::Matches($vdfText, '"path"\s+"([^"]+)"')
        foreach ($m in $matches) {
            $libPath = ($m.Groups[1].Value -replace '\\\\', '\').TrimEnd('\')
            if ((Test-Path -LiteralPath $libPath -PathType Container) -and (-not $libraries.Contains($libPath))) {
                $libraries.Add($libPath)
            }
        }
    }

    foreach ($lib in $libraries) {
        $candidate = Join-Path $lib 'steamapps\common\SteamVR\bin\win64\vrpathreg.exe'
        if (Test-Path -LiteralPath $candidate -PathType Leaf) {
            return $candidate
        }
    }
    return $null
}

# 安全获取或创建子对象属性（兼容 PowerShell 5.1 与 7+）
function Ensure-JsonObjectProperty {
    param(
        [Parameter(Mandatory = $true)][PSObject]$Parent,
        [Parameter(Mandatory = $true)][string]$Name
    )
    $prop = $Parent.PSObject.Properties[$Name]
    if ($null -eq $prop) {
        $child = [PSCustomObject]@{}
        $Parent | Add-Member -NotePropertyName $Name -NotePropertyValue $child -Force
        return $child
    }
    if ($null -eq $prop.Value -or $prop.Value -isnot [PSObject] -or $prop.Value -is [string] -or $prop.Value -is [ValueType]) {
        $child = [PSCustomObject]@{}
        $prop.Value = $child
        return $child
    }
    return $prop.Value
}

# 安全设置 JSON 属性值（保留同级其他键）
function Set-JsonPropertyValue {
    param(
        [Parameter(Mandatory = $true)][PSObject]$Parent,
        [Parameter(Mandatory = $true)][string]$Name,
        [Parameter(Mandatory = $true)]$Value
    )
    $prop = $Parent.PSObject.Properties[$Name]
    if ($null -eq $prop) {
        $Parent | Add-Member -NotePropertyName $Name -NotePropertyValue $Value -Force
    } else {
        $prop.Value = $Value
    }
}

# 1. 检查构建产物
if (-not (Test-Path -LiteralPath $DriverDllPath -PathType Leaf)) {
    throw "未找到驱动 DLL: $DriverDllPath`n请先运行 scripts\build.ps1 生成发布产物。"
}

# 2. 定位 Steam、vrpathreg.exe 与 steamvr.vrsettings
$SteamPath = Find-SteamPath
if (-not $SteamPath) {
    throw "未能从注册表定位 Steam 安装路径（已检查 HKCU:\Software\Valve\Steam 与 HKLM:\SOFTWARE\WOW6432Node\Valve\Steam）。"
}

$VrPathReg = Find-VrPathReg -SteamPath $SteamPath
if (-not $VrPathReg) {
    throw "未能定位 SteamVR vrpathreg.exe（Steam 路径: $SteamPath）。请确认已安装 SteamVR。"
}

$SettingsPath = Join-Path $SteamPath 'config\steamvr.vrsettings'
Write-Host "[install] Steam 路径: $SteamPath" -ForegroundColor Cyan
Write-Host "[install] vrpathreg: $VrPathReg" -ForegroundColor Cyan
Write-Host "[install] steamvr.vrsettings: $SettingsPath" -ForegroundColor Cyan

# 3. 检查 vrserver.exe 是否正在运行
$vrServerProcs = Get-Process -Name 'vrserver' -ErrorAction SilentlyContinue
if ($vrServerProcs) {
    Write-Warning "检测到 SteamVR (vrserver.exe) 正在运行！建议先关闭 SteamVR 再安装/更新驱动。"
    if (-not $Force) {
        $answer = Read-Host "是否仍要继续安装？[y/N]"
        if ($answer -notin @('y', 'Y', 'yes', 'YES')) {
            Write-Host "[install] 已取消安装。" -ForegroundColor Yellow
            exit 1
        }
    }
}

# 4. 备份 steamvr.vrsettings
$SettingsDir = Split-Path -Parent $SettingsPath
if (-not (Test-Path -LiteralPath $SettingsDir)) {
    New-Item -ItemType Directory -Path $SettingsDir -Force | Out-Null
}

if (Test-Path -LiteralPath $SettingsPath -PathType Leaf) {
    $timestamp = Get-Date -Format 'yyyyMMdd-HHmmss'
    $backupPath = "$SettingsPath.bak.$timestamp"
    Copy-Item -LiteralPath $SettingsPath -Destination $backupPath -Force
    Write-Host "[install] 已备份 steamvr.vrsettings -> $backupPath" -ForegroundColor Green
}

# 5. 移除旧版 01controllerfreeze 注册（若存在）并注册新版驱动路径
& $VrPathReg removedriver $LegacyDistDriverDir 2>$null | Out-Null

Write-Host "[install] 注册驱动: $DistDriverDir" -ForegroundColor Green
& $VrPathReg adddriver $DistDriverDir
if ($LASTEXITCODE -ne 0) {
    throw "vrpathreg.exe adddriver 失败，退出码: $LASTEXITCODE"
}

# 6. 以 UTF-8 无 BOM 安全更新 steamvr.vrsettings（不改动其他原有键）
$utf8NoBom = [System.Text.UTF8Encoding]::new($false)
if (Test-Path -LiteralPath $SettingsPath -PathType Leaf) {
    $rawJson = [System.IO.File]::ReadAllText($SettingsPath, [System.Text.Encoding]::UTF8)
    if ([string]::IsNullOrWhiteSpace($rawJson)) {
        $settingsObj = [PSCustomObject]@{}
    } else {
        $settingsObj = $rawJson | ConvertFrom-Json
    }
} else {
    $settingsObj = [PSCustomObject]@{}
}

$steamvrSection = Ensure-JsonObjectProperty -Parent $settingsObj -Name 'steamvr'
Set-JsonPropertyValue -Parent $steamvrSection -Name 'activateMultipleDrivers' -Value $true

if ($null -ne $settingsObj.PSObject.Properties['driver_01controllerfreeze']) {
    $settingsObj.PSObject.Properties.Remove('driver_01controllerfreeze')
}

$driverSection = Ensure-JsonObjectProperty -Parent $settingsObj -Name 'driver_controllerfreeze'
Set-JsonPropertyValue -Parent $driverSection -Name 'enable' -Value $true
Set-JsonPropertyValue -Parent $driverSection -Name 'blocked_by_safe_mode' -Value $false

$updatedJson = $settingsObj | ConvertTo-Json -Depth 32
[System.IO.File]::WriteAllText($SettingsPath, $updatedJson + "`n", $utf8NoBom)
Write-Host "[install] 已更新 steamvr.vrsettings (UTF-8 无 BOM)，原有其他配置键已完整保留。" -ForegroundColor Green

# 7. 注册伴生控制端为随 SteamVR 自动启动的覆盖应用（可通过 -DisableAutoLaunch 关闭）
if (-not (Test-Path -LiteralPath $AppExePath -PathType Leaf)) {
    Write-Warning "未找到伴生控制端 $AppExePath，跳过随 SteamVR 自动启动注册。"
} else {
    $manifestObj = [ordered]@{
        source = 'builtin'
        applications = @(
            [ordered]@{
                app_key = $AppKey
                launch_type = 'binary'
                binary_path_windows = $AppExePath
                arguments = '--autolaunch --minimized'
                is_dashboard_overlay = $true
                strings = [ordered]@{
                    en_us = [ordered]@{
                        name = 'SteamVR Controller Freeze'
                        description = 'Freeze SteamVR controller pose and lock thumbstick drift while keeping SteamVR Dashboard interaction'
                    }
                    zh_cn = [ordered]@{
                        name = 'SteamVR 控制器冻结工具'
                        description = '定时冻结手柄位姿并锁定摇杆防漂移，同时保持 SteamVR 菜单交互'
                    }
                }
            }
        )
    }
    [System.IO.File]::WriteAllText($AppManifestPath, ($manifestObj | ConvertTo-Json -Depth 10) + "`n", $utf8NoBom)

    # 安全更新 appconfig.json 的 manifest_paths（去重，保留其他所有覆盖应用）
    $AppConfigPath = Join-Path $SettingsDir 'appconfig.json'
    if (Test-Path -LiteralPath $AppConfigPath -PathType Leaf) {
        $appCfgTimestamp = Get-Date -Format 'yyyyMMdd-HHmmss'
        Copy-Item -LiteralPath $AppConfigPath -Destination "$AppConfigPath.bak.$appCfgTimestamp" -Force
        $rawAppCfg = [System.IO.File]::ReadAllText($AppConfigPath, [System.Text.Encoding]::UTF8)
        $appCfgObj = if ([string]::IsNullOrWhiteSpace($rawAppCfg)) { [PSCustomObject]@{} } else { $rawAppCfg | ConvertFrom-Json }
    } else {
        $appCfgObj = [PSCustomObject]@{}
    }

    $manifestPaths = [System.Collections.Generic.List[string]]::new()
    $existingProp = $appCfgObj.PSObject.Properties['manifest_paths']
    if ($null -ne $existingProp -and $null -ne $existingProp.Value) {
        foreach ($p in $existingProp.Value) {
            if (-not [string]::IsNullOrWhiteSpace([string]$p)) {
                $manifestPaths.Add([string]$p)
            }
        }
    }

    $alreadyRegistered = $false
    foreach ($p in $manifestPaths) {
        if ([string]::Equals($p, $AppManifestPath, [System.StringComparison]::OrdinalIgnoreCase)) {
            $alreadyRegistered = $true
            break
        }
    }
    if (-not $alreadyRegistered) {
        $manifestPaths.Add($AppManifestPath)
    }
    Set-JsonPropertyValue -Parent $appCfgObj -Name 'manifest_paths' -Value @($manifestPaths)
    [System.IO.File]::WriteAllText($AppConfigPath, ($appCfgObj | ConvertTo-Json -Depth 10) + "`n", $utf8NoBom)

    # 写入 SteamVR 2.x 自启开关 vrappconfig\<app_key>.vrappconfig
    $VrAppConfigDir = Join-Path $SettingsDir 'vrappconfig'
    if (-not (Test-Path -LiteralPath $VrAppConfigDir)) {
        New-Item -ItemType Directory -Path $VrAppConfigDir -Force | Out-Null
    }
    $VrAppConfigFile = Join-Path $VrAppConfigDir "$AppKey.vrappconfig"
    $autoLaunchEnabled = (-not $DisableAutoLaunch)
    $vrAppCfgObj = [ordered]@{
        autolaunch = $autoLaunchEnabled
        last_launch_time = '0'
    }
    [System.IO.File]::WriteAllText($VrAppConfigFile, ($vrAppCfgObj | ConvertTo-Json -Depth 4) + "`n", $utf8NoBom)

    if ($autoLaunchEnabled) {
        Write-Host "[install] 已配置伴生控制端随 SteamVR 自动启动（启动后静默驻留托盘，SteamVR 退出时自动退出）。" -ForegroundColor Green
    } else {
        Write-Host "[install] 已注册伴生控制端应用清单，但已按参数禁用随 SteamVR 自动启动。" -ForegroundColor Yellow
    }
}

# 8. 打印验证结果
Write-Host "[install] 当前 SteamVR 路径配置 (vrpathreg show):" -ForegroundColor Cyan
& $VrPathReg show
if ($LASTEXITCODE -ne 0) {
    throw "vrpathreg.exe show 失败，退出码: $LASTEXITCODE"
}
