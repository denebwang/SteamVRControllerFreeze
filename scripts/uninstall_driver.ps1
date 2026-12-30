$ErrorActionPreference = 'Stop'

$RepoRoot = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$DistDriverDir = [System.IO.Path]::GetFullPath((Join-Path $RepoRoot 'dist\controllerfreeze'))
$LegacyDistDriverDir = [System.IO.Path]::GetFullPath((Join-Path $RepoRoot 'dist\01controllerfreeze'))
$AppManifestPath = [System.IO.Path]::GetFullPath((Join-Path $RepoRoot 'dist\app\manifest.vrmanifest'))
$AppKey = 'local.steamvr.controllerfreeze'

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

$SteamPath = Find-SteamPath
if (-not $SteamPath) {
    throw "未能从注册表定位 Steam 安装路径。"
}

$VrPathReg = Find-VrPathReg -SteamPath $SteamPath
if (-not $VrPathReg) {
    throw "未能定位 SteamVR vrpathreg.exe（Steam 路径: $SteamPath）。"
}

$vrServerProcs = Get-Process -Name 'vrserver' -ErrorAction SilentlyContinue
if ($vrServerProcs) {
    Write-Warning "检测到 SteamVR (vrserver.exe) 正在运行，建议关闭并重启 SteamVR 以使卸载完全生效。"
}

Write-Host "[uninstall] 移除驱动注册: $DistDriverDir" -ForegroundColor Yellow
& $VrPathReg removedriver $DistDriverDir
if ($LASTEXITCODE -ne 0) {
    throw "vrpathreg.exe removedriver 失败，退出码: $LASTEXITCODE"
}
& $VrPathReg removedriver $LegacyDistDriverDir 2>$null | Out-Null

# 同步清理伴生控制端随 SteamVR 自动启动配置
$SettingsDir = Join-Path $SteamPath 'config'
$AppConfigPath = Join-Path $SettingsDir 'appconfig.json'
if (Test-Path -LiteralPath $AppConfigPath -PathType Leaf) {
    $utf8NoBom = [System.Text.UTF8Encoding]::new($false)
    $rawAppCfg = [System.IO.File]::ReadAllText($AppConfigPath, [System.Text.Encoding]::UTF8)
    if (-not [string]::IsNullOrWhiteSpace($rawAppCfg)) {
        $appCfgObj = $rawAppCfg | ConvertFrom-Json
        $existingProp = $appCfgObj.PSObject.Properties['manifest_paths']
        if ($null -ne $existingProp -and $null -ne $existingProp.Value) {
            $filtered = @(
                $existingProp.Value | Where-Object {
                    -not [string]::Equals([string]$_, $AppManifestPath, [System.StringComparison]::OrdinalIgnoreCase)
                }
            )
            $existingProp.Value = $filtered
            [System.IO.File]::WriteAllText($AppConfigPath, ($appCfgObj | ConvertTo-Json -Depth 10) + "`n", $utf8NoBom)
            Write-Host "[uninstall] 已从 appconfig.json 移除伴生控制端 manifest 注册。" -ForegroundColor Green
        }
    }
}

$VrAppConfigFile = Join-Path $SettingsDir "vrappconfig\$AppKey.vrappconfig"
if (Test-Path -LiteralPath $VrAppConfigFile -PathType Leaf) {
    Remove-Item -LiteralPath $VrAppConfigFile -Force
    Write-Host "[uninstall] 已删除随 SteamVR 自启配置: $VrAppConfigFile" -ForegroundColor Green
}

Write-Host "[uninstall] 当前 SteamVR 路径配置 (vrpathreg show):" -ForegroundColor Cyan
& $VrPathReg show
if ($LASTEXITCODE -ne 0) {
    throw "vrpathreg.exe show 失败，退出码: $LASTEXITCODE"
}

Write-Host "[uninstall] 驱动已从 SteamVR 移除。" -ForegroundColor Green
