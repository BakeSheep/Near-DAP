# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

[CmdletBinding(DefaultParameterSetName = 'Serial')]
param(
    [Parameter(Mandatory, ParameterSetName = 'Serial')]
    [ValidatePattern('^COM[1-9][0-9]*$')]
    [string]$Port,

    [Parameter(Mandatory, ParameterSetName = 'Wifi')]
    [string]$WifiHost,

    [Parameter(ParameterSetName = 'Wifi')]
    [ValidateRange(1, 65535)]
    [int]$WifiPort = 4441,

    [Parameter(ParameterSetName = 'Wifi')]
    [ValidateRange(1, 16)]
    [int]$WifiPipeline = 6,

    [ValidateSet('v2', 'hid')]
    [string]$Protocol = 'v2',

    [Parameter(ParameterSetName = 'Serial')]
    [ValidateSet(0, 115200, 460800, 921600, 1500000, 2000000)]
    [int]$HighBaud = 921600,

    [Parameter(ParameterSetName = 'Serial')]
    [string]$SleInterval = '',

    [Parameter(ParameterSetName = 'Serial')]
    [string]$Peer = '',

    [Parameter(ParameterSetName = 'Serial')]
    [switch]$PeerSave,

    [Parameter(ParameterSetName = 'Serial')]
    [switch]$Unpair,

    [Parameter(ParameterSetName = 'Serial')]
    [switch]$Wired,

    [ValidateRange(1, 65535)]
    [int]$UsbipPort = 3240,

    [ValidateRange(0, 65535)]
    [int]$TcpPort = 4441,

    [string]$BusId = '1-1',

    [switch]$NoAttach,

    [string]$Python,

    [switch]$VerboseLog
)

$ErrorActionPreference = 'Stop'

function Resolve-PythonPath([string]$Explicit) {
    if ($Explicit) {
        return (Get-Command $Explicit -CommandType Application | Select-Object -First 1).Source
    }
    $cmd = Get-Command python -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($cmd) { return $cmd.Source }
    $candidates = @(
        (Join-Path $env:ProgramFiles 'HiSparkStudioTools\tools\python\python.exe'),
        (Join-Path $env:LOCALAPPDATA 'HiSparkStudioTools\tools\python\python.exe')
    )
    if ($env:HISPARK_TOOL_PATH) {
        $candidates = @(Join-Path $env:HISPARK_TOOL_PATH 'tools\python\python.exe') + $candidates
    }
    foreach ($candidate in $candidates) {
        if (Test-Path -LiteralPath $candidate -PathType Leaf) {
            return $candidate
        }
    }
    throw 'Python 3 was not found in PATH or HiSparkStudioTools.'
}

function ConvertTo-WindowsProcessArgument([string]$Value) {
    # Python uses the Windows C runtime argv rules. Double backslashes before quotes and the closing quote.
    '"' + (($Value -replace '(\\*)"', '$1$1\"') -replace '(\\+)$', '$1$1') + '"'
}

function Resolve-UsbipExe {
    $cmd = Get-Command usbip.exe -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($cmd) { return $cmd.Source }
    foreach ($candidate in @(
        'C:\Program Files\USBip\usbip.exe',
        'C:\Program Files\usbip-win2\usbip.exe',
        "$env:ProgramFiles\USBip\usbip.exe"
    )) {
        if (Test-Path -LiteralPath $candidate -PathType Leaf) {
            return $candidate
        }
    }
    return $null
}

$pythonPath = Resolve-PythonPath $Python
$usbipExe = Resolve-UsbipExe
$scriptPath = Join-Path $PSScriptRoot 'dap_usbip.py'

$pyArgs = @(
    '-u', $scriptPath,
    '--protocol', $Protocol,
    '--usbip-port', "$UsbipPort",
    '--tcp-port', "$TcpPort",
    '--busid', $BusId
)
if ($PSCmdlet.ParameterSetName -eq 'Wifi') {
    $pyArgs += @('--wifi-host', $WifiHost, '--wifi-port', "$WifiPort", '--wifi-pipeline', "$WifiPipeline")
} else {
    $effectiveHighBaud = if ($Wired -and -not $PSBoundParameters.ContainsKey('HighBaud')) { 2000000 } else { $HighBaud }
    $pyArgs += @('--port', $Port, '--high-baud', "$effectiveHighBaud")
    if ($SleInterval) { $pyArgs += @('--sle-interval', $SleInterval) }
    if ($Peer) { $pyArgs += @('--peer', $Peer) }
    if ($PeerSave) { $pyArgs += '--peer-save' }
    if ($Unpair) { $pyArgs += '--unpair' }
    if ($Wired) { $pyArgs += '--wired' }
}
if ($VerboseLog) { $pyArgs += '--verbose' }

if ($NoAttach -or -not $usbipExe) {
    if (-not $NoAttach -and -not $usbipExe) {
        Write-Warning 'usbip-win2 (usbip.exe) is not installed yet. Windows native USB enumeration requires usbip-win2.'
        Write-Host 'Install once from: https://github.com/vadimgrn/usbip-win2/releases  (or run: winget install vadimgrn.usbip-win2)'
        Write-Host 'The USB/IP server (port 3240) and OpenOCD TCP bridge (port 4441) will still start below.'
    }
    & $pythonPath @pyArgs
    exit $LASTEXITCODE
}

$startInfo = New-Object System.Diagnostics.ProcessStartInfo
$startInfo.FileName = $pythonPath
$startInfo.UseShellExecute = $false
$startInfo.Arguments = ($pyArgs | ForEach-Object { ConvertTo-WindowsProcessArgument $_ }) -join ' '
$serverProc = [System.Diagnostics.Process]::Start($startInfo)
$attachedPort = $null
try {
    # Wait until USB/IP TCP listener is accepting connections
    $ready = $false
    for ($i = 0; $i -lt 40; $i++) {
        if ($serverProc.HasExited) {
            throw "dap_usbip.py exited early with code $($serverProc.ExitCode)."
        }
        $client = [Net.Sockets.TcpClient]::new()
        try {
            $client.Connect('127.0.0.1', $UsbipPort)
            $ready = $true
            break
        } catch {
            Start-Sleep -Milliseconds 250
        } finally {
            $client.Dispose()
        }
    }
    if (-not $ready) {
        throw "Timed out waiting for USB/IP server on 127.0.0.1:$UsbipPort."
    }

    Write-Host "Attaching virtual CMSIS-DAP ($Protocol) via $usbipExe ..."
    $attachArgs = @('attach', '-r', '127.0.0.1', '-b', $BusId)
    if ($UsbipPort -ne 3240) {
        $attachArgs = @('--tcp-port', "$UsbipPort") + $attachArgs
    }
    $attachOut = & $usbipExe @attachArgs 2>&1 | Out-String
    Write-Host $attachOut.Trim()
    if ($LASTEXITCODE -ne 0) {
        throw "usbip attach failed (exit code $LASTEXITCODE). Make sure you run in an elevated terminal if required by usbip-win2."
    }
    if ($attachOut -match 'port\s+(\d+)') {
        $attachedPort = $Matches[1]
    }
    Write-Host 'Near-DAP CMSIS-DAP is now enumerated as a Windows USB probe. Press Ctrl+C to detach and stop.'
    $serverProc.WaitForExit()
} finally {
    if ($attachedPort) {
        Write-Host "Detaching virtual USB port $attachedPort ..."
        & $usbipExe detach -p $attachedPort 2>&1 | Out-Null
    }
    if ($serverProc -and -not $serverProc.HasExited) {
        # Allow dap_usbip.py to finish its Ctrl+C handler (BIN_CMD_EXIT_BIN + DAP_Disconnect) first.
        if (-not $serverProc.WaitForExit(1500)) {
            $serverProc.Kill()
            $serverProc.WaitForExit(2000) | Out-Null
        }
    }
}
