# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

param(
    [Parameter(Mandatory)]
    [ValidatePattern('^COM[1-9][0-9]*$')]
    [string]$Port,

    [ValidateRange(1, 65535)]
    [int]$TcpPort = 4441,

    [ValidateRange(25, 1000)]
    [int]$SpeedKHz = 100,

    [switch]$Probe,

    [switch]$CheckTarget,

    [switch]$Wireless,

    [string]$Peer = '',

    [switch]$PeerSave,

    [ValidateSet('', 'Status', 'Idle', 'Wired', 'Sle', 'Wifi', 'Auto', 'Host', 'Target', 'AutoSave', 'HostSave', 'TargetSave', 'Unpair', 'PeerStatus', 'PeerSet', 'PeerAny', 'PeerAnySave', 'Scan', 'ActiveScan', 'Identify')]
    [string]$RoleAction = '',

    [ValidateRange(0, 10000)]
    [int]$ActionMs = 0
)

$ErrorActionPreference = 'Stop'
$packetSize = 64
$headerSize = 8
$signature = 0x00504144
$requestType = 1
$responseType = 2
$script:nextTag = 0
$atCommand = if ($Wireless) { 'E5SLE' } else { 'E5DAP' }

function Format-SlePeer([string]$Value) {
    $trimmed = $Value.Trim()
    if (-not $trimmed) {
        throw 'SLE peer MAC must not be empty.'
    }
    if ($trimmed.ToUpperInvariant() -eq 'ANY') {
        return 'ANY'
    }
    $clean = ($trimmed -replace '[:-]', '').ToUpperInvariant()
    if ($clean -notmatch '^[0-9A-F]{12}$') {
        throw "Invalid SLE peer MAC '$Value'. Expected 12 hex digits (optionally colon/hyphen separated) or ANY."
    }
    if ($clean -eq '000000000000') {
        throw 'All-zero MAC is invalid; use ANY to clear peer pinning.'
    }
    $firstByte = [Convert]::ToByte($clean.Substring(0, 2), 16)
    if (($firstByte -band 1) -ne 0) {
        throw "Invalid SLE peer MAC '$Value'. Multicast/broadcast addresses are not allowed."
    }
    return $clean
}

function Get-BoardStatus([System.IO.Ports.SerialPort]$Serial, [int]$TimeoutMs = 1500) {
    $AtLine = 'AT+E5STAT?'

    $Serial.Write("$AtLine`r`n")
    $deadline = [Diagnostics.Stopwatch]::StartNew()
    while ($deadline.ElapsedMilliseconds -lt $TimeoutMs) {
        try {
            $line = $Serial.ReadLine().Trim()
        } catch [TimeoutException] {
            continue
        }
        if ($line -match '^\+E5STAT:(IDLE|WIRED|SLE|WIFI),([0-9A-F]{12}),[^,]*,[^,]*,([A-Z_]+),(NONE|[0-9A-F]{12}),') {
            return [PSCustomObject]@{
                Mode      = $Matches[1]
                LocalMac  = $Matches[2]
                LinkState = $Matches[3]
                PeerMac   = $Matches[4]
            }
        }
        if ($line -eq 'ERROR') {
            throw "$Port rejected $AtLine with ERROR."
        }
    }
    return $null
}

function Invoke-PeerCommand([System.IO.Ports.SerialPort]$Serial, [string]$AtLine, [int]$TimeoutMs = 2000) {
    $Serial.Write("$AtLine`r`n")
    $deadline = [Diagnostics.Stopwatch]::StartNew()
    while ($deadline.ElapsedMilliseconds -lt $TimeoutMs) {
        try {
            $line = $Serial.ReadLine().Trim()
        } catch [TimeoutException] {
            continue
        }
        if ($line -match '^\+E5PEER:(ANY|[0-9A-F]{12})$') {
            return $Matches[1]
        }
        if ($line -eq 'ERROR') {
            throw "$Port rejected $AtLine with ERROR."
        }
    }
    return $null
}

function Invoke-ScanCommand([System.IO.Ports.SerialPort]$Serial, [int]$TimeoutMs = 1500, [switch]$Active, [int]$DurationMs = 0) {
    $cmd = if ($Active) {
        if ($DurationMs -gt 0) { "AT+E5SCAN=$DurationMs" } else { 'AT+E5SCAN' }
    } else {
        'AT+E5SCAN?'
    }
    $Serial.Write("$cmd`r`n")
    $deadline = [Diagnostics.Stopwatch]::StartNew()
    $entries = @()
    $sawHeader = $false
    while ($deadline.ElapsedMilliseconds -lt $TimeoutMs) {
        try {
            $line = $Serial.ReadLine().Trim()
        } catch [TimeoutException] {
            continue
        }
        if ($line -eq '+E5SCAN:NONE') {
            $sawHeader = $true
        } elseif ($line -match '^\+E5SCAN:([0-9A-F]{12}),(-?\d+),(ANY|[0-9A-F]{12}),(\d+)$') {
            $sawHeader = $true
            $entries += [PSCustomObject]@{
                Mac       = $Matches[1]
                Rssi      = [int]$Matches[2]
                PinnedTo  = $Matches[3]
                AgeMs     = [int]$Matches[4]
            }
        } elseif ($line -eq 'OK' -and $sawHeader) {
            return ,$entries
        } elseif ($line -eq 'ERROR') {
            throw "$Port rejected $cmd with ERROR."
        }
    }
    if ($sawHeader) {
        return ,$entries
    }
    return $null
}

function Invoke-IdentifyCommand([System.IO.Ports.SerialPort]$Serial, [int]$DurationMs = 0, [int]$TimeoutMs = 1500) {
    $cmd = if ($DurationMs -gt 0) { "AT+E5ID=$DurationMs" } else { 'AT+E5ID' }
    $Serial.Write("$cmd`r`n")
    $deadline = [Diagnostics.Stopwatch]::StartNew()
    while ($deadline.ElapsedMilliseconds -lt $TimeoutMs) {
        try {
            $line = $Serial.ReadLine().Trim()
        } catch [TimeoutException] {
            continue
        }
        if ($line -eq 'OK') {
            return $true
        }
        if ($line -eq 'ERROR') {
            throw "$Port rejected $cmd with ERROR."
        }
    }
    return $false
}

function Invoke-VersionCommand([System.IO.Ports.SerialPort]$Serial, [int]$TimeoutMs = 800) {
    $Serial.Write("AT+E5VER?`r`n")
    $deadline = [Diagnostics.Stopwatch]::StartNew()
    while ($deadline.ElapsedMilliseconds -lt $TimeoutMs) {
        try {
            $line = $Serial.ReadLine().Trim()
        } catch [TimeoutException] {
            continue
        }
        if ($line -match '^\+E5VER:([^,]+),(\d+),(\d+),(\d+),([A-Z]+),(-?\d+),([0-9A-Fa-f]+)(?:,([A-Z]+),(-?\d+),([^\s,]+))?$') {
            return [PSCustomObject]@{
                FwVersion     = $Matches[1]
                ProtoVer      = [int]$Matches[2]
                PacketSize    = [int]$Matches[3]
                MaxStreamVars = [int]$Matches[4]
                SwdOwner      = $Matches[5]
                SleRssi       = [int]$Matches[6]
                FeaturesHex   = $Matches[7].ToUpperInvariant()
                WifiState     = if ($Matches[8]) { $Matches[8] } else { '' }
                WifiRssi      = if ($Matches[9]) { [int]$Matches[9] } else { 0 }
                GitSha        = if ($Matches[10]) { $Matches[10] } else { '' }
            }
        }
        if ($line -eq 'ERROR') {
            return $null
        }
    }
    return $null
}

function Set-BoardMode([System.IO.Ports.SerialPort]$Serial, [string]$Mode) {
    $Serial.Write("AT+E5MODE=$Mode`r`n")
    $timer = [Diagnostics.Stopwatch]::StartNew()
    while ($timer.ElapsedMilliseconds -lt 2500) {
        try { $line = $Serial.ReadLine().Trim() } catch [TimeoutException] { continue }
        if ($line -eq 'ERROR') { throw "$Port rejected mode $Mode." }
        if ($line -eq "+E5MODE:$Mode") {
            $status = Get-BoardStatus $Serial
            if ($status.Mode -ne $Mode) { throw "$Port did not confirm mode $Mode." }
            return $status
        }
    }
    throw "$Port did not acknowledge mode $Mode."
}

function Ensure-WirelessHost([System.IO.Ports.SerialPort]$Serial, [string]$ExpectedPeer = '', [int]$WaitMs = 6000) {
    $status = Get-BoardStatus $Serial
    if ($null -eq $status) { throw "$Port did not report Near-DAP v4 status." }
    if ($status.Mode -ne 'SLE') {
        $status = Set-BoardMode $Serial 'SLE'
    }
    $deadline = [Diagnostics.Stopwatch]::StartNew()
    while ($null -ne $status -and $status.LinkState -ne 'READY' -and $deadline.ElapsedMilliseconds -lt $WaitMs) {
        Start-Sleep -Milliseconds 200
        $status = Get-BoardStatus $Serial 800
    }
    if ($null -ne $status) {
        if ($ExpectedPeer -and $ExpectedPeer -ne 'ANY' -and $status.LinkState -eq 'READY' -and $status.PeerMac -ne $ExpectedPeer) {
            throw "$Port connected to unexpected SLE target $($status.PeerMac) (expected $ExpectedPeer)."
        }
        Write-Host "Unified Near-DAP [$($status.Mode)] link=$($status.LinkState) local=$($status.LocalMac) peer=$($status.PeerMac)"
    }
}

function Invoke-SerialDap([System.IO.Ports.SerialPort]$Serial, [byte[]]$Request) {
    if ($Request.Length -lt 1 -or $Request.Length -gt $packetSize) {
        throw "CMSIS-DAP request length $($Request.Length) is outside 1-$packetSize."
    }
    $tag = '{0:X4}' -f $script:nextTag
    $script:nextTag = ($script:nextTag + 1) -band 0xFFFF
    $hex = [BitConverter]::ToString($Request).Replace('-', '')
    $Serial.Write("AT+$atCommand=$tag$hex`r`n")

    $deadline = [Diagnostics.Stopwatch]::StartNew()
    while ($deadline.ElapsedMilliseconds -lt 2500) {
        try {
            $line = $Serial.ReadLine().Trim()
        } catch [TimeoutException] {
            continue
        }
        if ($line -eq "+E5DAPERR:$tag,SLE_LINK") {
            throw 'The E528H host did not receive a reply from its SLE peer.'
        }
        if ($line -match "^\+E5DAP:${tag}([0-9A-F]+)$") {
            $value = $Matches[1]
            if (($value.Length % 2) -ne 0 -or $value.Length -gt 2 * $packetSize) {
                throw "Invalid CMSIS-DAP serial response for tag $tag."
            }
            $response = [byte[]]::new($value.Length / 2)
            for ($i = 0; $i -lt $response.Length; $i++) {
                $response[$i] = [Convert]::ToByte($value.Substring(2 * $i, 2), 16)
            }
            if ($response[0] -ne $Request[0] -and $response[0] -ne 0xFF) {
                throw "CMSIS-DAP response command mismatch for tag $tag."
            }
            return ,$response
        }
    }
    throw "No matching CMSIS-DAP response from $Port for command 0x$('{0:X2}' -f $Request[0])."
}

function Read-Exact([IO.Stream]$Stream, [int]$Size) {
    $buffer = [byte[]]::new($Size)
    $offset = 0
    while ($offset -lt $Size) {
        $read = $Stream.Read($buffer, $offset, $Size - $offset)
        if ($read -eq 0) {
            if ($offset -eq 0) { return $null }
            throw 'OpenOCD closed a partial CMSIS-DAP frame.'
        }
        $offset += $read
    }
    return ,$buffer
}

function Read-SwdDpidr([System.IO.Ports.SerialPort]$Serial) {
    $connected = Invoke-SerialDap $Serial ([byte[]]@(2, 1))
    if ($connected.Length -ne 2 -or $connected[1] -ne 1) {
        throw 'The E528H could not enable its SWD pins.'
    }
    try {
        $clock = [BitConverter]::GetBytes([uint32]($SpeedKHz * 1000))
        $commands = @(
            [byte[]](@(0x11) + $clock),
            [byte[]]@(0x13, 0),                  # One-clock turnaround
            [byte[]]@(0x12, 56, 255, 255, 255, 255, 255, 255, 255),
            [byte[]]@(0x12, 16, 0x9E, 0xE7),    # JTAG-to-SWD sequence, LSB first
            [byte[]]@(0x12, 64, 255, 255, 255, 255, 255, 255, 255, 0)
        )
        foreach ($command in $commands) {
            $reply = Invoke-SerialDap $Serial $command
            if ($reply.Length -ne 2 -or $reply[1] -ne 0) {
                throw "SWD setup command 0x$('{0:X2}' -f $command[0]) failed."
            }
        }
        $reply = Invoke-SerialDap $Serial ([byte[]]@(5, 0, 1, 2))
        if ($reply.Length -ne 7 -or $reply[1] -ne 1 -or $reply[2] -ne 1) {
            throw "No valid DPIDR from target at $SpeedKHz kHz. CMSIS-DAP response $([BitConverter]::ToString($reply))."
        }
        $dpidr = [BitConverter]::ToUInt32($reply, 3)
        if ($dpidr -eq 0 -or $dpidr -eq [uint32]::MaxValue) {
            throw "Invalid target DPIDR 0x$('{0:X8}' -f $dpidr)."
        }
        Write-Host ('SWD DPIDR = 0x{0:X8}' -f $dpidr)
    } finally {
        $null = Invoke-SerialDap $Serial ([byte[]]@(3))
    }
}

function Invoke-DapClient([Net.Sockets.TcpClient]$Client, [System.IO.Ports.SerialPort]$Serial) {
    $Client.NoDelay = $true
    $stream = $Client.GetStream()
    while ($true) {
        $header = Read-Exact $stream $headerSize
        if ($null -eq $header) { return }
        $length = [BitConverter]::ToUInt16($header, 4)
        if ([BitConverter]::ToUInt32($header, 0) -ne $signature -or
            $header[6] -ne $requestType -or $length -lt 1 -or $length -gt $packetSize) {
            throw 'Invalid OpenOCD CMSIS-DAP TCP request header.'
        }
        $request = Read-Exact $stream $length
        if ($null -eq $request) { throw 'OpenOCD closed before sending the request payload.' }
        $response = Invoke-SerialDap $Serial $request
        $frame = [byte[]]::new($headerSize + $response.Length)
        [Array]::Copy([BitConverter]::GetBytes([uint32]$signature), $frame, 4)
        [Array]::Copy([BitConverter]::GetBytes([uint16]$response.Length), 0, $frame, 4, 2)
        $frame[6] = $responseType
        [Array]::Copy($response, 0, $frame, $headerSize, $response.Length)
        $stream.Write($frame, 0, $frame.Length)
    }
}

$serial = [System.IO.Ports.SerialPort]::new($Port, 115200)
$listener = $null
try {
    $serial.RtsEnable = $false
    $serial.DtrEnable = $false
    $serial.ReadTimeout = 250
    $serial.WriteTimeout = 1000
    $serial.Open()
    $serial.DiscardInBuffer()

    $normalizedPeer = ''
    if ($Peer) {
        $normalizedPeer = Format-SlePeer $Peer
    } elseif ($PeerSave -and $RoleAction -notin @('PeerAny', 'PeerAnySave')) {
        throw '-PeerSave requires -Peer.'
    }

    if ($RoleAction) {
        if ($RoleAction -eq 'Identify') {
            $ok = Invoke-IdentifyCommand $serial $ActionMs 1000
            if (-not $ok) {
                Start-Sleep -Milliseconds 120
                $serial.DiscardInBuffer()
                $ok = Invoke-IdentifyCommand $serial $ActionMs 1500
            }
            if (-not $ok) {
                throw "$Port did not reply to AT+E5ID. Make sure updated Near-DAP firmware is flashed."
            }
            $msLabel = if ($ActionMs -gt 0) { "${ActionMs}ms" } else { '3000ms' }
            Write-Host "Flashing identify LED on $Port ($msLabel)."
            return
        }
        if ($RoleAction -in @('Scan', 'ActiveScan')) {
            $isActive = ($RoleAction -eq 'ActiveScan')
            if ($isActive -and $ActionMs -gt 0 -and ($ActionMs -lt 200 -or $ActionMs -gt 3000)) {
                throw '-ActionMs for ActiveScan must be between 200 and 3000.'
            }
            $baseScanMs = if ($ActionMs -gt 0) { $ActionMs } else { 1200 }
            $scanTimeout = if ($isActive) { $baseScanMs + 2500 } else { 1500 }
            $entries = Invoke-ScanCommand $serial $scanTimeout -Active:$isActive -DurationMs $ActionMs
            if ($null -eq $entries) {
                Start-Sleep -Milliseconds 120
                $serial.DiscardInBuffer()
                $entries = Invoke-ScanCommand $serial $scanTimeout -Active:$isActive -DurationMs $ActionMs
            }
            if ($null -eq $entries) {
                $cmdName = if ($isActive) { 'AT+E5SCAN' } else { 'AT+E5SCAN?' }
                throw "$Port did not reply to $cmdName. Make sure updated Near-DAP firmware is flashed."
            }
            if ($entries.Count -eq 0) {
                Write-Host 'Nearby Near-DAP targets: NONE'
            } else {
                foreach ($entry in $entries) {
                    Write-Host "Target: mac=$($entry.Mac) rssi=$($entry.Rssi)dBm pin=$($entry.PinnedTo) age=$($entry.AgeMs)ms"
                }
            }
            return
        }
        if ($RoleAction -eq 'PeerStatus') {
            $peerRes = Invoke-PeerCommand $serial 'AT+E5PEER?' 1500
            if ($null -eq $peerRes) {
                throw "$Port did not reply to AT+E5PEER?. Make sure the unified Near-DAP firmware is flashed."
            }
            Write-Host "Peer: $peerRes"
            return
        }
        if ($RoleAction -in @('PeerSet', 'PeerAny', 'PeerAnySave')) {
            if ($RoleAction -eq 'PeerSet') {
                if (-not $normalizedPeer) {
                    throw '-RoleAction PeerSet requires -Peer <12HEX|ANY>.'
                }
                $saveSuffix = if ($PeerSave) { ',SAVE' } else { '' }
                $peerCmd = "AT+E5PEER=$normalizedPeer$saveSuffix"
            } elseif ($RoleAction -eq 'PeerAnySave' -or $PeerSave) {
                $peerCmd = 'AT+E5PEER=ANY,SAVE'
            } else {
                $peerCmd = 'AT+E5PEER=ANY'
            }
            $peerRes = Invoke-PeerCommand $serial $peerCmd 2000
            if ($null -eq $peerRes) {
                throw "$Port did not reply to $peerCmd. Make sure the unified Near-DAP firmware is flashed."
            }
            Write-Host "Peer: $peerRes"
            return
        }
        if ($RoleAction -eq 'Unpair') {
            $peerRes = Invoke-PeerCommand $serial 'AT+E5PEER=UNPAIR'
            if ($null -eq $peerRes) { throw "$Port did not acknowledge UNPAIR." }
            $res = Get-BoardStatus $serial
        } elseif ($RoleAction -eq 'Status') {
            $res = Get-BoardStatus $serial
        } else {
            $mode = $RoleAction.ToUpperInvariant()
            if ($RoleAction -in @('Auto', 'Host', 'Target', 'AutoSave', 'HostSave', 'TargetSave')) {
                $mode = 'SLE'
            }
            $res = Set-BoardMode $serial $mode
        }
        if ($null -eq $res) { throw "$Port did not report Near-DAP v4 status." }
        Write-Host "Mode=$($res.Mode) link=$($res.LinkState) local=$($res.LocalMac) peer=$($res.PeerMac)"
        if ($RoleAction -eq 'Status') {
            $verRes = Invoke-VersionCommand $serial 600
            if ($null -ne $verRes) {
                $shaPart = if ($verRes.GitSha) { " sha=$($verRes.GitSha)" } else { '' }
                $wifiPart = if ($verRes.WifiState) { " wifi=$($verRes.WifiState)($($verRes.WifiRssi)dBm)" } else { '' }
                Write-Host "Version: fw=$($verRes.FwVersion)$shaPart proto=$($verRes.ProtoVer) pkt=$($verRes.PacketSize)B max_vars=$($verRes.MaxStreamVars) owner=$($verRes.SwdOwner) sle_rssi=$($verRes.SleRssi)dBm feat=0x$($verRes.FeaturesHex)$wifiPart"
            }
        }
        if ($normalizedPeer) {
            $saveSuffix = if ($PeerSave) { ',SAVE' } else { '' }
            $peerCmd = "AT+E5PEER=$normalizedPeer$saveSuffix"
            $peerRes = Invoke-PeerCommand $serial $peerCmd 2000
            if ($null -eq $peerRes) {
                throw "$Port did not reply to $peerCmd."
            }
            Write-Host "Peer: $peerRes"
        }
        return
    }

    if ($normalizedPeer) {
        $saveSuffix = if ($PeerSave) { ',SAVE' } else { '' }
        $peerCmd = "AT+E5PEER=$normalizedPeer$saveSuffix"
        $peerRes = Invoke-PeerCommand $serial $peerCmd 2000
        if ($null -eq $peerRes) {
            throw "$Port did not reply to $peerCmd."
        }
        Write-Host "Peer: $peerRes"
    }

    if ($Wireless) {
        Ensure-WirelessHost $serial $normalizedPeer
    }

    $id = Invoke-SerialDap $serial ([byte[]]@(0, 2))
    $caps = Invoke-SerialDap $serial ([byte[]]@(0, 0xF0))
    $size = Invoke-SerialDap $serial ([byte[]]@(0, 0xFF))
    if ($id.Length -le 2 -or $id[1] -ne ($id.Length - 2) -or
        $caps.Length -lt 3 -or ($caps[2] -band 1) -ne 1 -or
        $size.Length -ne 4 -or [BitConverter]::ToUInt16($size, 2) -ne $packetSize) {
        throw "$Port does not identify as the E528H SWD probe."
    }
    $product = [Text.Encoding]::ASCII.GetString($id, 2, $id.Length - 2).TrimEnd([char]0)
    $transport = if ($Wireless) { 'SLE to SWD' } else { 'SWD' }
    Write-Host "$product on $Port, $transport, $packetSize-byte packets."
    if ($CheckTarget) {
        Read-SwdDpidr $serial
        return
    }
    if ($Probe) { return }

    $listener = [Net.Sockets.TcpListener]::new([Net.IPAddress]::Loopback, $TcpPort)
    $listener.Start()
    Write-Host "OpenOCD CMSIS-DAP TCP bridge listening on 127.0.0.1:$TcpPort."
    while ($true) {
        while (!$listener.Pending()) { Start-Sleep -Milliseconds 25 }
        $client = $listener.AcceptTcpClient()
        try {
            Invoke-DapClient $client $serial
        } catch {
            Write-Warning $_.Exception.Message
        } finally {
            $client.Dispose()
            try {
                $null = Invoke-SerialDap $serial ([byte[]]@(3))
            } catch {
                Write-Warning "Could not release SWD pins on $Port. $($_.Exception.Message)"
            }
        }
    }
} finally {
    if ($null -ne $listener) { $listener.Stop() }
    $serial.Dispose()
}
