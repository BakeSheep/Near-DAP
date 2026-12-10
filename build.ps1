# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

param(
    [string]$SdkDir = $env:FBB_SDK_DIR,

    [string]$HiSparkToolPath = $env:HISPARK_TOOL_PATH,

    [string]$Python,

    [switch]$Clean
)

$ErrorActionPreference = 'Stop'

if (-not $SdkDir) {
    $SdkDir = Join-Path (Split-Path -Parent $PSScriptRoot) 'fbb_ws63\src'
}
$SdkDir = (Resolve-Path -LiteralPath $SdkDir).ProviderPath
$sdkPhysicalPath = $SdkDir
$buildEntry = Join-Path $SdkDir 'build.py'
if (-not (Test-Path -LiteralPath $buildEntry -PathType Leaf) -or
    -not (Test-Path -LiteralPath (Join-Path $SdkDir 'build\cmake\project.cmake') -PathType Leaf)) {
    throw 'The WS63 SDK must support out-of-tree FBB projects. Point -SdkDir to its src directory.'
}

$hiSparkToolPath = $HiSparkToolPath
if (-not $hiSparkToolPath) {
    foreach ($candidate in @(
        (Join-Path $env:ProgramFiles 'HiSparkStudioTools'),
        (Join-Path $env:LOCALAPPDATA 'HiSparkStudioTools')
    )) {
        if ($candidate -and (Test-Path -LiteralPath $candidate -PathType Container)) {
            $hiSparkToolPath = $candidate
            break
        }
    }
}

if (-not $Python) {
    $Python = 'python'
    if ($hiSparkToolPath) {
        $hiSparkPython = Join-Path $hiSparkToolPath 'tools\python\python.exe'
        if (Test-Path -LiteralPath $hiSparkPython -PathType Leaf) {
            $Python = $hiSparkPython
        }
    }
}
$pythonPath = (Get-Command $Python -CommandType Application).Source

$buildRoot = Join-Path $PSScriptRoot 'build\unified'
$null = New-Item -ItemType Directory -Force -Path $buildRoot
$package = Join-Path $buildRoot 'output\ws63\fwpkg\ws63-liteos-app\ws63-liteos-app_load_only.fwpkg'
$namedPackage = Join-Path $buildRoot 'e528h-near-dap.fwpkg'
$sdkStamp = Join-Path $buildRoot 'sdk-path.txt'

# SDK Kconfig uses UART index 3 to disable serial logging.
$baseKconfig = $env:FBB_KCONFIG_CONFIG
if (-not $baseKconfig) {
    $baseKconfig = Join-Path $SdkDir 'build\config\target_config\ws63\menuconfig\acore\ws63_liteos_app.config'
}
$appKconfig = Join-Path $buildRoot 'ws63-liteos-app.config'
$config = [IO.File]::ReadAllText((Resolve-Path -LiteralPath $baseKconfig).ProviderPath)
$config = ($config -replace '(?m)^CONFIG_LOG_UART=[^\r\n]*\r?\n?', '').TrimEnd() + "`nCONFIG_LOG_UART=3`n"
if (-not (Test-Path -LiteralPath $appKconfig) -or [IO.File]::ReadAllText($appKconfig) -cne $config) {
    [IO.File]::WriteAllText($appKconfig, $config)
}

$buildEnvironment = @{
    FBB_SDK_DIR         = $SdkDir
    FBB_PROJECT_DIR     = $PSScriptRoot
    FBB_PROJECT_TARGET  = 'ws63-liteos-app'
    FBB_BUILD_ROOT_PATH = $buildRoot
    FBB_KCONFIG_CONFIG  = $appKconfig
}
if ($hiSparkToolPath) {
    $windowsTools = Join-Path $hiSparkToolPath 'tools\Windows'
    $bundledPaths = @(
        (Join-Path $windowsTools 'ninja')
        (Join-Path $windowsTools 'cc_riscv32_win_env')
    ) | Where-Object { Test-Path -LiteralPath $_ -PathType Container }
    $buildEnvironment['Path'] = (@($bundledPaths) + $env:Path) -join [IO.Path]::PathSeparator
}
$savedEnvironment = @{}
$sdkDrive = $null
$locationPushed = $false
try {
    if ($env:OS -eq 'Windows_NT') {
        # GCC expands response files before launching cc1. Keep SDK include paths short.
        $usedDrives = [IO.DriveInfo]::GetDrives().Name
        $availableDrive = 90..68 | ForEach-Object { '{0}:' -f [char]$_ } |
            Where-Object { "$_\" -notin $usedDrives } | Select-Object -First 1
        if (-not $availableDrive) {
            throw 'Near-dap needs a free drive letter to shorten the Windows SDK path.'
        }
        & subst.exe $availableDrive $SdkDir
        if ($LASTEXITCODE -ne 0) {
            throw "Could not map a temporary drive for the WS63 SDK at $SdkDir."
        }
        $sdkDrive = $availableDrive
        $SdkDir = "$sdkDrive\"
        $buildEntry = Join-Path $SdkDir 'build.py'
        $buildEnvironment['FBB_SDK_DIR'] = $SdkDir
    }
    Push-Location -LiteralPath $SdkDir
    $locationPushed = $true
    foreach ($name in $buildEnvironment.Keys) {
        $savedEnvironment[$name] = [Environment]::GetEnvironmentVariable($name)
        [Environment]::SetEnvironmentVariable($name, $buildEnvironment[$name])
    }
    $buildArgs = @($buildEntry, 'ws63-liteos-app', '-ninja')
    $sdkIdentity = "$sdkPhysicalPath`n$SdkDir"
    if ($Clean -or -not (Test-Path -LiteralPath $sdkStamp -PathType Leaf) -or
        (Get-Content -LiteralPath $sdkStamp -Raw).TrimEnd() -ne $sdkIdentity) {
        $buildArgs += '-c'
    }
    Set-Content -LiteralPath $sdkStamp -Value $sdkIdentity -Encoding UTF8
    & $pythonPath @buildArgs
    if ($LASTEXITCODE -ne 0) {
        throw "WS63 unified build failed (exit code $LASTEXITCODE)."
    }
    if (-not (Test-Path -LiteralPath $package -PathType Leaf)) {
        throw "The SDK did not produce the expected firmware package at $package."
    }
    Copy-Item -LiteralPath $package -Destination $namedPackage -Force
    Get-Item -LiteralPath $namedPackage
} finally {
    foreach ($name in $savedEnvironment.Keys) {
        [Environment]::SetEnvironmentVariable($name, $savedEnvironment[$name])
    }
    if ($locationPushed) {
        Pop-Location
    }
    if ($sdkDrive) {
        & subst.exe $sdkDrive /d
    }
}
