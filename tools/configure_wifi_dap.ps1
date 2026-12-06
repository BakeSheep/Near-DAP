# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

param(
    [Parameter(Mandatory)]
    [ValidatePattern('^COM[1-9][0-9]*$')]
    [string]$Port,

    [ValidateSet('Connect', 'Status', 'Stop')]
    [string]$Action = 'Connect',

    [string]$Ssid,

    [Security.SecureString]$Password,

    [string]$ClientIPv4,

    [ValidateRange(1, 120)]
    [int]$TimeoutSeconds = 35
)

$ErrorActionPreference = 'Stop'

function Invoke-WifiAt([IO.Ports.SerialPort]$Serial, [string]$Command) {
    $Serial.Write("$Command`r`n")
    $status = $null
    $timer = [Diagnostics.Stopwatch]::StartNew()
    while ($timer.ElapsedMilliseconds -lt 2000) {
        try {
            $line = $Serial.ReadLine().Trim()
        } catch [TimeoutException] {
            continue
        }
        if ($line -match '^\+E5WIFI:([A-Z]+),([0-9.]+),([0-9]+)$') {
            $status = [PSCustomObject]@{
                State = $Matches[1]
                IPv4  = $Matches[2]
                Port  = [int]$Matches[3]
            }
        } elseif ($line -eq 'OK') {
            return $status
        } elseif ($line -match '^ERROR(?:$|[ :])') {
            throw 'The probe rejected the Wi-Fi command. Verify the firmware and parameters.'
        }
    }
    throw "No Wi-Fi AT response from $Port. Check that the Wi-Fi firmware is running in UART AT mode."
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
        $null = Invoke-WifiAt $serial 'AT+E5WIFI'
    }
    if ($Action -ne 'Connect') {
        $status = Invoke-WifiAt $serial 'AT+E5WIFI?'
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
        $null = Invoke-WifiAt $serial "AT+E5WIFI=$ssidHex,$keyHex,$ClientIPv4"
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
        Start-Sleep -Milliseconds 250
    } while ($timer.Elapsed.TotalSeconds -lt $TimeoutSeconds)
    throw "The probe did not get a Wi-Fi DAP address within $TimeoutSeconds seconds. Last state: $($status.State)."
} finally {
    $serial.Dispose()
}
