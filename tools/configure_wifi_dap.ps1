# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

param(
    [ValidatePattern('^$|^COM[1-9][0-9]*$')]
    [string]$Port = '',

    [ValidateSet('Connect', 'Status', 'Stop', 'Discover')]
    [string]$Action = 'Connect',

    [string]$Ssid,

    [Security.SecureString]$Password,

    [string]$ClientIPv4,

    [switch]$Save,

    [string]$BroadcastAddress = '255.255.255.255',

    [ValidateRange(200, 10000)]
    [int]$DiscoverTimeoutMs = 1500,

    [ValidateRange(1, 120)]
    [int]$TimeoutSeconds = 35
)

$ErrorActionPreference = 'Stop'

function Find-WifiDapProbes([string]$Broadcast, [int]$TimeoutMs) {
    $udp = [Net.Sockets.UdpClient]::new(0)
    $found = @{}
    try {
        $udp.EnableBroadcast = $true
        $udp.Client.ReceiveTimeout = 150
        $payload = [Text.Encoding]::ASCII.GetBytes("NEARDAP?1`n")
        $targetEp = [Net.IPEndPoint]::new([Net.IPAddress]::Parse($Broadcast), 4441)
        $null = $udp.Send($payload, $payload.Length, $targetEp)
        $timer = [Diagnostics.Stopwatch]::StartNew()
        $resent = $false
        while ($timer.ElapsedMilliseconds -lt $TimeoutMs) {
            if (-not $resent -and $TimeoutMs -ge 400 -and $timer.ElapsedMilliseconds -ge ($TimeoutMs / 2)) {
                $null = $udp.Send($payload, $payload.Length, $targetEp)
                $resent = $true
            }
            $remote = [Net.IPEndPoint]::new([Net.IPAddress]::Any, 0)
            try {
                $bytes = $udp.Receive([ref]$remote)
            } catch [Net.Sockets.SocketException] {
                if ($_.Exception.SocketErrorCode -eq [Net.Sockets.SocketError]::TimedOut) {
                    continue
                }
                throw
            }
            $text = [Text.Encoding]::ASCII.GetString($bytes).Trim()
            if ($text -match '^NEARDAP!1,([0-9A-Fa-f]{12}),([0-9.]+),([0-9]+),(-?[0-9]+),([0-9]+),([01])$') {
                $mac = $Matches[1].ToUpperInvariant()
                $ip = $Matches[2]
                $found["$mac|$ip"] = [PSCustomObject]@{
                    Mac     = $mac
                    IPv4    = $ip
                    Port    = [int]$Matches[3]
                    Rssi    = [int]$Matches[4]
                    Channel = [int]$Matches[5]
                    Busy    = ($Matches[6] -eq '1')
                }
            }
        }
    } finally {
        $udp.Dispose()
    }
    return @($found.Values | Sort-Object -Property @{ Expression = 'Rssi'; Descending = $true }, 'Mac')
}

function Invoke-WifiAtOnce([IO.Ports.SerialPort]$Serial, [string]$Command, [int]$TimeoutMs = 2000) {
    $Serial.Write("$Command`r`n")
    $status = $null
    $info = $null
    $timer = [Diagnostics.Stopwatch]::StartNew()
    while ($timer.ElapsedMilliseconds -lt $TimeoutMs) {
        try {
            $line = $Serial.ReadLine().Trim()
        } catch [TimeoutException] {
            continue
        }
        if ($line -match '^\+E5WIFI:([A-Z]+),([0-9.]+),([0-9]+)$') {
            $status = [PSCustomObject]@{
                State           = $Matches[1]
                IPv4            = $Matches[2]
                Port            = [int]$Matches[3]
                Reason          = 'NONE'
                Rssi            = 0
                Channel         = 0
                PeerIPv4        = '0.0.0.0'
                ClientConnected = $false
                DeniedCount     = 0
                Saved           = $false
            }
        } elseif ($line -match '^\+E5WIFIINFO:([A-Z_]+),(-?[0-9]+),([0-9]+),([0-9.]+),([01]),([0-9]+),([01])$') {
            $info = @{
                Reason          = $Matches[1]
                Rssi            = [int]$Matches[2]
                Channel         = [int]$Matches[3]
                PeerIPv4        = $Matches[4]
                ClientConnected = ($Matches[5] -eq '1')
                DeniedCount     = [int]$Matches[6]
                Saved           = ($Matches[7] -eq '1')
            }
        } elseif ($line -eq 'OK') {
            if ($null -ne $status -and $null -ne $info) {
                $status.Reason = $info.Reason
                $status.Rssi = $info.Rssi
                $status.Channel = $info.Channel
                $status.PeerIPv4 = $info.PeerIPv4
                $status.ClientConnected = $info.ClientConnected
                $status.DeniedCount = $info.DeniedCount
                $status.Saved = $info.Saved
            }
            return @{ Ok = $true; Status = $status }
        } elseif ($line -match '^ERROR(?:$|[ :])') {
            throw 'The probe rejected the Wi-Fi command. Verify the firmware and parameters.'
        }
    }
    return @{ Ok = $false; Status = $null }
}

function Invoke-WifiAt([IO.Ports.SerialPort]$Serial, [string]$Command, [switch]$AllowWakeRetry) {
    $firstTimeout = if ($AllowWakeRetry) { 800 } else { 2000 }
    $res = Invoke-WifiAtOnce $Serial $Command $firstTimeout
    if ($res.Ok) {
        return $res.Status
    }
    if ($AllowWakeRetry) {
        Start-Sleep -Milliseconds 120
        $Serial.DiscardInBuffer()
        $res = Invoke-WifiAtOnce $Serial $Command 2000
        if ($res.Ok) {
            return $res.Status
        }
    }
    throw "No Wi-Fi AT response from $Port. Check that the Wi-Fi firmware is running in UART AT mode."
}

if ($Action -eq 'Discover') {
    return (Find-WifiDapProbes $BroadcastAddress $DiscoverTimeoutMs)
}

if (-not $Port) {
    throw "Set -Port (e.g. COM3) for -Action $Action."
}

if ($Action -eq 'Connect') {
    $address = $null
    if (-not [Net.IPAddress]::TryParse($ClientIPv4, [ref]$address) -or
        $address.AddressFamily -ne [Net.Sockets.AddressFamily]::InterNetwork -or $address.ToString() -cne $ClientIPv4) {
        throw 'Set -ClientIPv4 to the IPv4 address of the computer that will connect to the probe.'
    }
    if (-not $Ssid) { $Ssid = Read-Host '2.4 GHz WPA2 SSID' }
    if ($null -eq $Password) { $Password = Read-Host 'WPA2 passphrase' -AsSecureString }
    $ssidBytes = [Text.Encoding]::UTF8.GetBytes($Ssid)
    if ($ssidBytes.Length -lt 1 -or $ssidBytes.Length -gt 32 -or $ssidBytes -contains 0) {
        throw 'The SSID must be 1 to 32 UTF-8 bytes.'
    }
}

$serial = [IO.Ports.SerialPort]::new($Port, 115200)
try {
    $serial.RtsEnable = $false
    $serial.DtrEnable = $false
    $serial.ReadTimeout = 200
    $serial.WriteTimeout = 1000
    $serial.Open()
    $serial.DiscardInBuffer()

    if ($Action -eq 'Stop') {
        $null = Invoke-WifiAt $serial 'AT+E5WIFI' -AllowWakeRetry
    }
    if ($Action -ne 'Connect') {
        $status = Invoke-WifiAt $serial 'AT+E5WIFI?' -AllowWakeRetry
        if ($null -eq $status) { throw 'The probe did not report Wi-Fi status.' }
        return $status
    }

    $keyPointer = [Runtime.InteropServices.Marshal]::SecureStringToBSTR($Password)
    $keyBytes = $null
    try {
        $keyBytes = [Text.Encoding]::UTF8.GetBytes([Runtime.InteropServices.Marshal]::PtrToStringBSTR($keyPointer))
        if ($keyBytes.Length -lt 8 -or $keyBytes.Length -gt 64 -or $keyBytes -contains 0) {
            throw 'The key must be an 8 to 63 byte passphrase or a 64-character hex PSK.'
        }
        $ssidHex = [BitConverter]::ToString($ssidBytes).Replace('-', '')
        $keyHex = [BitConverter]::ToString($keyBytes).Replace('-', '')
        $saveSuffix = if ($Save) { ',SAVE' } else { '' }
        $null = Invoke-WifiAt $serial "AT+E5WIFI=$ssidHex,$keyHex,$ClientIPv4$saveSuffix" -AllowWakeRetry
    } finally {
        $keyHex = $null
        if ($null -ne $keyBytes) { [Array]::Clear($keyBytes, 0, $keyBytes.Length) }
        [Runtime.InteropServices.Marshal]::ZeroFreeBSTR($keyPointer)
    }

    $timer = [Diagnostics.Stopwatch]::StartNew()
    do {
        $status = Invoke-WifiAt $serial 'AT+E5WIFI?'
        if ($status.State -eq 'READY') { return $status }
        if ($status.State -eq 'UNAVAILABLE') { throw 'Wi-Fi DAP could not start on the probe.' }
        if ($status.State -eq 'RETRY') {
            if ($status.Reason -eq 'AP_NOT_FOUND') {
                throw 'Wi-Fi AP not found. Verify the 2.4 GHz SSID and signal range.'
            }
            if ($status.Reason -eq 'AUTH_FAIL') {
                throw 'Wi-Fi authentication failed. Verify the WPA2 passphrase or PSK.'
            }
        }
        Start-Sleep -Milliseconds 250
    } while ($timer.Elapsed.TotalSeconds -lt $TimeoutSeconds)
    throw "The probe did not get a Wi-Fi DAP address within $TimeoutSeconds seconds. Last state: $($status.State) (reason=$($status.Reason))."
} finally {
    $serial.Dispose()
}
