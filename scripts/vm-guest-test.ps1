<#
.SYNOPSIS
  Installs and tests the driver inside a test machine. scripts/test-driver-vm.ps1
  copies this into the virtual machine and runs it there.
#>
$ErrorActionPreference = 'Continue'
Set-Location $PSScriptRoot
$log = "$PSScriptRoot\result.log"
$script:failed = 0
function Write-Log($text) { "$(Get-Date -Format HH:mm:ss) $text" | Out-File $log -Append -Encoding utf8 }
function Invoke-Step($name, [scriptblock]$action) {
    Write-Log "== $name"
    $global:LASTEXITCODE = 0
    try { & $action 2>&1 | ForEach-Object { Write-Log "   $_" } }
    catch { Write-Log "   $_"; $global:LASTEXITCODE = 1 }
    if ($LASTEXITCODE) { $script:failed++; Write-Log "   FAILED ($LASTEXITCODE)" }
}
function Get-Node { Get-PnpDevice -Class MEDIA -PresentOnly -ErrorAction SilentlyContinue | Where-Object HardwareID -Contains 'ROOT\Patchwyrm' }

Invoke-Step 'environment' {
    "build $([Environment]::OSVersion.Version)"
    bcdedit /enum '{current}' | Select-String testsigning
    verifier /query | Select-Object -First 12
    $global:LASTEXITCODE = 0
}
Invoke-Step 'remove an earlier install' {
    if (Get-Node) { .\patchwyrm.exe uninstall }
    # Windows reuses its stored copy of a package whose INF it has already seen.
    Get-WindowsDriver -Online | Where-Object OriginalFileName -Like '*\patchwyrm.inf' | ForEach-Object { pnputil /delete-driver $_.Driver /uninstall /force }
}
Invoke-Step 'install' { .\patchwyrm.exe install driver\patchwyrm.inf }
Invoke-Step 'driver file' {
    $path = (Get-CimInstance Win32_SystemDriver -Filter "Name='Patchwyrm'").PathName -replace '^\\SystemRoot', $env:SystemRoot -replace '^\\\?\?\\', ''
    $path
    if ((Get-FileHash $path).Hash -ne (Get-FileHash driver\patchwyrm.sys).Hash) { 'not the file under test'; $global:LASTEXITCODE = 1 }
}
Invoke-Step 'device state' {
    $n = Get-Node
    "$($n.InstanceId) $($n.Status) $($n.Problem)"
    if ($n.Status -ne 'OK') { $global:LASTEXITCODE = 1 }
}
function Show-Audio {
    Invoke-Step 'audio services, devices and events' {
        Get-CimInstance Win32_Service -Filter "Name='AudioEndpointBuilder' OR Name='Audiosrv' OR Name='Patchwyrm'" | ForEach-Object { "$($_.Name) $($_.State) $($_.StartMode)" }
        Get-PnpDevice -Class AudioEndpoint, MEDIA -ErrorAction SilentlyContinue | ForEach-Object { "$($_.Class) $($_.Status) present=$($_.Present) $($_.FriendlyName) $($_.InstanceId)" }
        .\windows_loopback.exe dump
        foreach ($l in 'Microsoft-Windows-Audio/Operational', 'Microsoft-Windows-Audio/PlaybackManager', 'Microsoft-Windows-Kernel-PnP/Configuration') {
            "-- $l"
            Get-WinEvent -LogName $l -MaxEvents 25 -ErrorAction SilentlyContinue | ForEach-Object { "$($_.TimeCreated.ToString('HH:mm:ss')) $($_.Id) $($_.LevelDisplayName) $($_.Message -replace '\s+', ' ')" }
        }
        '-- System'
        Get-WinEvent -LogName System -MaxEvents 200 -ErrorAction SilentlyContinue | Where-Object { $_.Level -in 1, 2, 3 } | Select-Object -First 25 | ForEach-Object { "$($_.TimeCreated.ToString('HH:mm:ss')) $($_.ProviderName) $($_.Id) $($_.Message -replace '\s+', ' ')" }
        $global:LASTEXITCODE = 0
    }
}
if (-not $script:failed) {
    $before = $script:failed
    Invoke-Step 'loopback' { .\windows_loopback.exe }
    if ($script:failed -gt $before) {
        Show-Audio
        Invoke-Step 'restart the audio services' { Restart-Service AudioEndpointBuilder -Force; Start-Service Audiosrv; Start-Sleep 5 }
        Invoke-Step 'loopback after restarting the audio services' { .\windows_loopback.exe quick }
        Show-Audio
    }
    Invoke-Step 'bridge command' { 'levels', 'app -6', 'levels', 'quit' | .\patchwyrm.exe run --app-level -3 }
    Invoke-Step 'disable and enable' {
        1..5 | ForEach-Object {
            pnputil /disable-device (Get-Node).InstanceId | Out-Null
            if ($LASTEXITCODE) { "disable: $LASTEXITCODE"; return }
            pnputil /enable-device (Get-PnpDevice -Class MEDIA | Where-Object HardwareID -Contains 'ROOT\Patchwyrm').InstanceId | Out-Null
            if ($LASTEXITCODE) { "enable: $LASTEXITCODE" }
        }
    }
    Invoke-Step 'loopback after enabling' { .\windows_loopback.exe quick }
    Invoke-Step 'uninstall' { .\patchwyrm.exe uninstall; if (Get-Node) { 'still present'; $global:LASTEXITCODE = 1 } }
    Invoke-Step 'install again' { .\patchwyrm.exe install driver\patchwyrm.inf }
    Invoke-Step 'loopback after reinstalling' { .\windows_loopback.exe quick }
}
Write-Log $(if ($script:failed) { "RESULT: $script:failed step(s) FAILED" } else { 'RESULT: all steps passed' })
