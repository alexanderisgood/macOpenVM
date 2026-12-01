# SPDX-License-Identifier: Apache-2.0
# Run elevated on the interactive desktop of the disposable ARM64 VM after boot.
param(
    [Parameter(Mandatory)][ValidateSet('baseline','nested','hvci')][string]$Phase,
    [Parameter(Mandatory)][string]$OutputDirectory,
    [ValidateRange(3,30)][int]$Repeats = 5
)
$ErrorActionPreference = 'Stop'
$guard = Get-CimInstance -Namespace root\Microsoft\Windows\DeviceGuard -ClassName Win32_DeviceGuard
if ($null -eq $guard -or $null -eq $guard.VirtualizationBasedSecurityStatus -or
    $null -eq $guard.SecurityServicesRunning) { throw 'DeviceGuard runtime state is unavailable.' }
$display = @(Get-CimInstance Win32_PnPSignedDriver -Filter "DeviceClass='DISPLAY'" |
    Where-Object { $_.DeviceID -like 'PCI\VEN_1AF4&DEV_1050*' })
$devices = @(Get-CimInstance Win32_PnPEntity -Filter "PNPClass='Display'" |
    Where-Object { $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1050*' })
$boot = Get-CimInstance Win32_OperatingSystem
$driver = Get-CimInstance Win32_SystemDriver -Filter "Name='VioGpu3D'"
$processor = @(Get-CimInstance Win32_Processor)
$driverPath = Join-Path $env:SystemRoot 'System32\drivers\viogpu3d.sys'
if ($driver -and $driver.PathName) {
    $driverPath = $driver.PathName.Trim('"') -ireplace '^\\SystemRoot\\', "$env:SystemRoot\"
}
$state = [ordered]@{
    phase = $Phase
    build = $boot.BuildNumber
    bootTimeUTC = $boot.LastBootUpTime.ToUniversalTime().ToString('o')
    secureBoot = Confirm-SecureBootUEFI
    vbs = $guard.VirtualizationBasedSecurityStatus
    configured = @($guard.SecurityServicesConfigured)
    running = @($guard.SecurityServicesRunning)
    driverVersion = $display.DriverVersion
    driverProvider = $display.DriverProviderName
    driverSigned = $display.IsSigned
    architecture = @($processor.Architecture)
    driverSHA256 = (Get-FileHash -LiteralPath $driverPath -Algorithm SHA256).Hash
    driverState = $driver.State
    deviceError = $devices.ConfigManagerErrorCode
}
New-Item -ItemType Directory -Path $OutputDirectory -ErrorAction Stop | Out-Null
$state | ConvertTo-Json | Set-Content "$OutputDirectory\state.json"
if ($state.architecture.Count -eq 0 -or @($state.architecture | Where-Object { $_ -ne 12 }).Count -or !$state.secureBoot -or $display.Count -ne 1 -or $devices.Count -ne 1 -or
    !$state.driverSigned -or $state.driverState -ne 'Running' -or $state.deviceError -ne 0) {
    throw 'Secure Boot and the signed, active VirtIO graphics driver are required.'
}
if ($Phase -eq 'hvci') {
    if ($state.vbs -ne 2 -or 2 -notin $state.running) { throw 'DeviceGuard did not attest running HVCI.' }
} elseif ($state.vbs -ne 0 -or 2 -in $state.configured -or 2 -in $state.running) {
    throw 'The control requires both VBS and HVCI to be off.'
}

# Trial zero warms both workloads. Keep the raw logs for every completed trial.
for ($i = 0; $i -le $Repeats; $i++) {
    & "$PSScriptRoot\CPU.EXE" > "$OutputDirectory\cpu-$i.txt"
    if ($LASTEXITCODE) { throw "CPU trial $i failed." }
    & "$PSScriptRoot\GPU.EXE" --seconds 8 > "$OutputDirectory\gpu-$i.txt"
    if ($LASTEXITCODE) { throw "D3D11 fixture exited with $LASTEXITCODE in trial $i." }
    $gpu = Get-Content "$OutputDirectory\gpu-$i.txt"
    if ($gpu -notcontains 'requestedAdapter=0x00000000' -or
        $gpu -notcontains 'flipPresent=0x00000000' -or
        $gpu -notcontains 'shaderDraw=0x00000000') { throw "D3D11 trial $i failed." }
}
