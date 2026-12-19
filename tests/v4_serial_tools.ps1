# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors
$ErrorActionPreference = 'Stop'

class FakeSerial {
    static [string[]]$commands = @()
    [bool]$RtsEnable
    [bool]$DtrEnable
    [int]$ReadTimeout
    [int]$WriteTimeout
    [string]$mode = 'IDLE'
    [Collections.Queue]$lines = [Collections.Queue]::new()
    FakeSerial([string]$port, [int]$baud) {}
    [void]Open() {}
    [void]DiscardInBuffer() { $this.lines.Clear() }
    [void]Dispose() {}
    [string]ReadLine() { return $this.lines.Dequeue() }
    [void]Write([string]$value) {
        $cmd = $value.Trim()
        [FakeSerial]::commands += $cmd
        switch -Regex ($cmd) {
            '^AT\+E5STAT\?$' {
                $this.lines.Enqueue("+E5STAT:$($this.mode),E21122334455,0.4.0,abc1234,ADV,NONE,ANY,0,OFF,0.0.0.0,0,0,NONE,C000,NONE")
            }
            '^AT\+E5MODE=(IDLE|SLE|WIRED|WIFI)$' {
                $this.mode = $Matches[1]
                $this.lines.Enqueue("+E5MODE:$($this.mode)")
            }
            '^AT\+E5PEER=UNPAIR$' { $this.lines.Enqueue('+E5PEER:ANY') }
            '^AT\+E5WIFI=' { }
            '^AT\+E5WIFI\?$' { $this.lines.Enqueue('+E5WIFI:READY,192.0.2.1,4441') }
            default { throw "Unexpected command $cmd" }
        }
        $this.lines.Enqueue('OK')
    }
}

function Get-TestScript([string]$Name) {
    $src = Get-Content -Raw -LiteralPath (Join-Path $PSScriptRoot "../tools/$Name.ps1")
    $src = $src -replace '\[(System\.)?IO\.Ports\.SerialPort\]', '[FakeSerial]'
    if ($src -match 'Ports\.SerialPort' -or $src -notmatch '\[FakeSerial\]::new') {
        throw "Could not substitute the serial port in $Name"
    }
    return [scriptblock]::Create($src)
}

$bridge = Get-TestScript 'dap_bridge'
foreach ($mode in 'Idle', 'Wired', 'Sle', 'Wifi', 'Unpair') {
    [FakeSerial]::commands = @()
    & $bridge -Port COM1 -RoleAction $mode
    $set = if ($mode -eq 'Unpair') { 'AT+E5PEER=UNPAIR' } else { "AT+E5MODE=$($mode.ToUpperInvariant())" }
    if (([FakeSerial]::commands -join '|') -cne "$set|AT+E5STAT?") { throw "Incorrect $mode command or readback" }
}

$wifi = Get-TestScript 'configure_wifi_dap'
foreach ($save in $false, $true) {
    [FakeSerial]::commands = @()
    $password = [Security.SecureString]::new()
    $result = & $wifi -Port COM1 -Ssid Lab -Password $password -Save:$save
    $suffix = if ($save) { ',SAVE' } else { '' }
    if ($result.State -ne 'READY' -or [FakeSerial]::commands[0] -cne "AT+E5WIFI=4C6162,OPEN$suffix") {
        throw "Incorrect Wi-Fi provisioning with Save=$save"
    }
}
