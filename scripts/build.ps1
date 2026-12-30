param(
    [ValidateSet('Release', 'Debug')]
    [string]$BuildType = 'Release',
    [switch]$Clean,
    [switch]$RunTests
)

$ErrorActionPreference = 'Stop'

$RepoRoot = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$BuildDir = Join-Path $RepoRoot 'build'
$DistDir = Join-Path $RepoRoot 'dist'
$DriverDistDir = Join-Path $DistDir 'controllerfreeze'
$AppDistDir = Join-Path $DistDir 'app'

# 仅在当前脚本进程内前置 CLion 内置 MinGW / CMake / Ninja（兼容系统 PATH 中已有的工具链）
$CandidateToolDirs = @()
if (-not [string]::IsNullOrWhiteSpace($env:LOCALAPPDATA)) {
    $CandidateToolDirs += @(
        (Join-Path $env:LOCALAPPDATA 'Programs\CLion\bin\mingw\bin'),
        (Join-Path $env:LOCALAPPDATA 'Programs\CLion\bin\ninja\win\x64'),
        (Join-Path $env:LOCALAPPDATA 'Programs\CLion\bin\cmake\win\x64\bin')
    )
}
$Prepended = @()
foreach ($dir in $CandidateToolDirs) {
    if (Test-Path -LiteralPath $dir -PathType Container) {
        $Prepended += $dir
    }
}
if ($Prepended.Count -gt 0) {
    $env:PATH = ($Prepended -join ';') + ';' + $env:PATH
    Write-Host "[build] 已在进程内前置工具链目录: $($Prepended -join '; ')" -ForegroundColor Cyan
}

# 校验 cmake / ninja 可用性
foreach ($tool in @('cmake', 'ninja')) {
    if (-not (Get-Command $tool -ErrorAction SilentlyContinue)) {
        throw "未找到构建工具 '$tool'，请确认已安装或处于 CLion 工具链路径下。"
    }
}

# 清理模式
if ($Clean) {
    foreach ($target in @($BuildDir, $DistDir)) {
        $resolved = [System.IO.Path]::GetFullPath($target)
        if (-not $resolved.StartsWith($RepoRoot + [System.IO.Path]::DirectorySeparatorChar, [System.StringComparison]::OrdinalIgnoreCase)) {
            throw "拒绝清理工作区之外的路径: $resolved"
        }
        if (Test-Path -LiteralPath $resolved) {
            Write-Host "[build] 清理目录: $resolved" -ForegroundColor Yellow
            Remove-Item -LiteralPath $resolved -Recurse -Force
        }
    }
}

# 配置与编译
Write-Host "[build] 配置 CMake (Ninja, $BuildType)..." -ForegroundColor Green
& cmake -S $RepoRoot -B $BuildDir -G Ninja "-DCMAKE_BUILD_TYPE=$BuildType"
if ($LASTEXITCODE -ne 0) {
    throw "CMake 配置失败，退出码: $LASTEXITCODE"
}

Write-Host "[build] 开始编译..." -ForegroundColor Green
& cmake --build $BuildDir --config $BuildType
if ($LASTEXITCODE -ne 0) {
    throw "编译失败，退出码: $LASTEXITCODE"
}

# 辅助函数：按候选路径定位并复制单个发布文件
function Copy-RequiredArtifact {
    param(
        [Parameter(Mandatory = $true)][string[]]$Candidates,
        [Parameter(Mandatory = $true)][string]$Destination,
        [Parameter(Mandatory = $true)][string]$Label
    )
    $source = $null
    foreach ($cand in $Candidates) {
        if (Test-Path -LiteralPath $cand -PathType Leaf) {
            $source = $cand
            break
        }
    }
    if (-not $source) {
        throw "缺少发布产物 [$Label]，已检查: $($Candidates -join ', ')"
    }
    $destDir = Split-Path -Parent $Destination
    if (-not (Test-Path -LiteralPath $destDir)) {
        New-Item -ItemType Directory -Path $destDir -Force | Out-Null
    }
    Copy-Item -LiteralPath $source -Destination $Destination -Force
    Write-Host "[dist] 已打包: $Label -> $Destination" -ForegroundColor Gray
}

# 清理旧 dist 并重新打包
if (Test-Path -LiteralPath $DistDir) {
    Remove-Item -LiteralPath $DistDir -Recurse -Force
}

$DriverDllDest = Join-Path $DriverDistDir 'bin\win64\driver_controllerfreeze.dll'
$AppExeDest = Join-Path $AppDistDir 'ControllerFreezeApp.exe'

Copy-RequiredArtifact -Label 'driver.vrdrivermanifest' `
    -Candidates @(
        (Join-Path $RepoRoot 'driver\driver.vrdrivermanifest'),
        (Join-Path $RepoRoot 'driver\controllerfreeze\driver.vrdrivermanifest')
    ) `
    -Destination (Join-Path $DriverDistDir 'driver.vrdrivermanifest')

Copy-RequiredArtifact -Label 'default.vrsettings' `
    -Candidates @(
        (Join-Path $RepoRoot 'driver\resources\settings\default.vrsettings'),
        (Join-Path $RepoRoot 'driver\controllerfreeze\resources\settings\default.vrsettings')
    ) `
    -Destination (Join-Path $DriverDistDir 'resources\settings\default.vrsettings')

Copy-RequiredArtifact -Label 'driver_controllerfreeze.dll' `
    -Candidates @(
        (Join-Path $BuildDir 'driver\driver_controllerfreeze.dll'),
        (Join-Path $BuildDir "driver\$BuildType\driver_controllerfreeze.dll")
    ) `
    -Destination $DriverDllDest

Copy-RequiredArtifact -Label 'ControllerFreezeApp.exe' `
    -Candidates @(
        (Join-Path $BuildDir 'app\ControllerFreezeApp.exe'),
        (Join-Path $BuildDir "app\$BuildType\ControllerFreezeApp.exe")
    ) `
    -Destination $AppExeDest

Copy-RequiredArtifact -Label 'openvr_api.dll' `
    -Candidates @(
        (Join-Path $RepoRoot 'third_party\openvr\win64\openvr_api.dll')
    ) `
    -Destination (Join-Path $AppDistDir 'openvr_api.dll')

Copy-RequiredArtifact -Label 'manifest.vrmanifest' `
    -Candidates @(
        (Join-Path $RepoRoot 'app\manifest.vrmanifest')
    ) `
    -Destination (Join-Path $AppDistDir 'manifest.vrmanifest')

Write-Host "[build] 发布产物已打包至: $DistDir" -ForegroundColor Green

# 可选测试阶段
if ($RunTests) {
    $MockTestExe = Join-Path $BuildDir 'tests\mock_vrserver_test.exe'
    if (-not (Test-Path -LiteralPath $MockTestExe -PathType Leaf)) {
        $MockTestExe = Join-Path $BuildDir "tests\$BuildType\mock_vrserver_test.exe"
    }
    if (-not (Test-Path -LiteralPath $MockTestExe -PathType Leaf)) {
        throw "未找到 mock_vrserver_test.exe: $MockTestExe"
    }

    Write-Host "[test] 运行 Mock VRServer 端到端集成测试..." -ForegroundColor Cyan
    & $MockTestExe $DriverDllDest
    if ($LASTEXITCODE -ne 0) {
        throw "mock_vrserver_test 失败，退出码: $LASTEXITCODE"
    }

    Write-Host "[test] 运行 ControllerFreezeApp.exe --self-check..." -ForegroundColor Cyan
    & $AppExeDest --self-check
    if ($LASTEXITCODE -ne 0) {
        throw "ControllerFreezeApp.exe --self-check 失败，退出码: $LASTEXITCODE"
    }

    Write-Host "[test] 全部测试与自检通过。" -ForegroundColor Green
}
