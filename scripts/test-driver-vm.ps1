#Requires -RunAsAdministrator
<#
.SYNOPSIS
  Tests the Windows driver in a Hyper-V virtual machine, creating it if needed.
.DESCRIPTION
  The first run installs Windows 11 Pro from -Iso into a new virtual machine
  with Secure Boot off, test signing on and no network, waits for you to finish
  Windows setup, and takes a checkpoint named "clean". Each run then installs
  the driver under Driver Verifier, tests it and copies the results to
  <VmRoot>\results. The host only gets the files under VmRoot.

  -Payload is a folder with patchwyrm.exe, windows_loopback.exe and driver\ (a
  package signed by test-sign-driver.ps1).
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string]$Payload,
    [string]$Iso,
    [string]$VmName = 'Patchwyrm-Test',
    [string]$VmRoot = "$env:SystemDrive\Hyper-V\$VmName",
    [string]$Edition = 'Windows 11 Pro',
    [string]$GuestScript, # default: vm-guest-test.ps1 beside this script
    [switch]$Restore # go back to the "clean" checkpoint first
)
# Started from PowerShell 7, Windows PowerShell inherits its module folders and
# then cannot load its own commands.
$env:PSModulePath = [Environment]::GetEnvironmentVariable('PSModulePath', 'Machine')
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$user = 'tester'
# Windows PowerShell leaves PSScriptRoot empty in parameter defaults.
if (-not $GuestScript) { $GuestScript = "$PSScriptRoot\vm-guest-test.ps1" }
foreach ($f in 'patchwyrm.exe', 'windows_loopback.exe', 'driver\patchwyrm.inf', 'driver\patchwyrm.sys', 'driver\patchwyrm.cat', 'driver\patchwyrm-test.cer') {
    if (-not (Test-Path "$Payload\$f")) { throw "$f is missing from $Payload" }
}

function Read-NewPassword {
    while ($true) {
        $a = Read-Host "Choose a password for '$user' in the virtual machine (a throwaway one)" -AsSecureString
        $b = Read-Host 'Again' -AsSecureString
        $ca = New-Object pscredential $user, $a
        $cb = New-Object pscredential $user, $b
        if ($a.Length -and $ca.GetNetworkCredential().Password -ceq $cb.GetNetworkCredential().Password) { return $ca }
        Write-Host 'Empty, or not the same. Try again.'
    }
}

function New-TestVm {
    if (-not $Iso) { throw 'Pass -Iso to create the virtual machine.' }
    if (Test-Path $VmRoot) { throw "$VmRoot already exists but there is no virtual machine $VmName. Remove the folder, or pass another -VmRoot." }
    $Iso = (Resolve-Path $Iso).Path
    $cred = Read-NewPassword
    $isoWasMounted = (Get-DiskImage $Iso).Attached
    $vhd = "$VmRoot\$VmName.vhdx"
    $hive = $null
    New-Item -ItemType Directory $VmRoot | Out-Null
    try {
        if (-not $isoWasMounted) { Mount-DiskImage $Iso | Out-Null }
        $wim = "$((Get-DiskImage $Iso | Get-Volume).DriveLetter):\sources\install.wim"
        $image = Get-WindowsImage -ImagePath $wim | Where-Object ImageName -EQ $Edition
        if (-not $image) { throw "The ISO has no edition named $Edition." }
        $language = @((Get-WindowsImage -ImagePath $wim -Index $image.ImageIndex).Languages)[0]

        New-VHD $vhd -SizeBytes 80GB -Dynamic | Out-Null
        $disk = Mount-VHD $vhd -Passthru | Get-Disk
        $disk | Initialize-Disk -PartitionStyle GPT
        $efi = $disk | New-Partition -Size 260MB -AssignDriveLetter
        $efi | Format-Volume -FileSystem FAT32 -NewFileSystemLabel System -Confirm:$false | Out-Null
        $os = $disk | New-Partition -UseMaximumSize -AssignDriveLetter
        $os | Format-Volume -FileSystem NTFS -NewFileSystemLabel Windows -Confirm:$false | Out-Null
        $w = "$($os.DriveLetter):"
        $s = "$($efi.DriveLetter):"

        Write-Host 'Copying Windows into the virtual disk. This takes several minutes...'
        Expand-WindowsImage -ImagePath $wim -Index $image.ImageIndex -ApplyPath "$w\" | Out-Null
        & "$env:SystemRoot\System32\bcdboot.exe" "$w\Windows" /s $s /f UEFI
        if ($LASTEXITCODE) { throw 'bcdboot failed.' }
        & "$env:SystemRoot\System32\bcdedit.exe" /store "$s\EFI\Microsoft\Boot\BCD" /set '{default}' testsigning on
        if ($LASTEXITCODE) { throw 'Turning on test signing in the virtual machine failed.' }

        # Local account and no network, so setup must not insist on being online.
        $hive = 'HKLM\PatchwyrmVm'
        & reg.exe load $hive "$w\Windows\System32\config\SOFTWARE" | Out-Null
        if ($LASTEXITCODE) { $hive = $null; throw 'Loading the registry of the virtual machine failed.' }
        & reg.exe add "$hive\Microsoft\Windows\CurrentVersion\OOBE" /v BypassNRO /t REG_DWORD /d 1 /f | Out-Null
        & reg.exe unload $hive | Out-Null
        if ($LASTEXITCODE) { throw 'Unloading the registry of the virtual machine failed.' }
        $hive = $null

        $pw = [Security.SecurityElement]::Escape($cred.GetNetworkCredential().Password)
        $keyboard = (Get-WinUserLanguageList)[0].InputMethodTips[0]
        if (-not $keyboard) { $keyboard = $language }
        $common = 'processorArchitecture="amd64" publicKeyToken="31bf3856ad364e35" language="neutral" versionScope="nonSxS"'
        New-Item -ItemType Directory -Force "$w\Windows\Panther" | Out-Null
        # The licence page is left on: accepting it is yours to do.
        @"
<?xml version="1.0" encoding="utf-8"?>
<unattend xmlns="urn:schemas-microsoft-com:unattend" xmlns:wcm="http://schemas.microsoft.com/WMIConfig/2002/State">
  <settings pass="specialize">
    <component name="Microsoft-Windows-Shell-Setup" $common>
      <ComputerName>PATCHWYRM-TEST</ComputerName>
    </component>
  </settings>
  <settings pass="oobeSystem">
    <component name="Microsoft-Windows-International-Core" $common>
      <InputLocale>$keyboard</InputLocale>
      <SystemLocale>$language</SystemLocale>
      <UILanguage>$language</UILanguage>
      <UserLocale>$language</UserLocale>
    </component>
    <component name="Microsoft-Windows-Shell-Setup" $common>
      <OOBE>
        <HideOnlineAccountScreens>true</HideOnlineAccountScreens>
        <HideWirelessSetupInOOBE>true</HideWirelessSetupInOOBE>
        <ProtectYourPC>3</ProtectYourPC>
      </OOBE>
      <UserAccounts>
        <LocalAccounts>
          <LocalAccount wcm:action="add">
            <Name>$user</Name>
            <Group>Administrators</Group>
            <Password><Value>$pw</Value><PlainText>true</PlainText></Password>
          </LocalAccount>
        </LocalAccounts>
      </UserAccounts>
      <AutoLogon>
        <Enabled>true</Enabled>
        <Username>$user</Username>
        <Password><Value>$pw</Value><PlainText>true</PlainText></Password>
        <LogonCount>9999</LogonCount>
      </AutoLogon>
    </component>
  </settings>
</unattend>
"@ | Out-File "$w\Windows\Panther\unattend.xml" -Encoding utf8
        $efi | Set-Partition -GptType '{c12a7328-f81f-11d2-ba4b-00a0c93ec93b}'
        Dismount-VHD $vhd

        New-VM -Name $VmName -Generation 2 -MemoryStartupBytes 8GB -VHDPath $vhd -Path $VmRoot | Out-Null
        Set-VM -Name $VmName -ProcessorCount 4 -StaticMemory -AutomaticCheckpointsEnabled $false -CheckpointType Standard `
            -AutomaticStartAction Nothing -AutomaticStopAction ShutDown
        Set-VMFirmware -VMName $VmName -EnableSecureBoot Off
        # Encrypted by Windows for this user on this PC.
        $cred | Export-Clixml "$VmRoot\credential.xml"
    }
    catch {
        # Undo only what this run created.
        if ($hive) { [GC]::Collect(); & reg.exe unload $hive | Out-Null }
        if (Get-VM $VmName -ErrorAction SilentlyContinue) { Remove-VM $VmName -Force }
        if (Test-Path $vhd) {
            Dismount-VHD $vhd -ErrorAction SilentlyContinue
            Remove-Item $vhd -ErrorAction SilentlyContinue
        }
        Remove-Item $VmRoot -Recurse -Force -ErrorAction SilentlyContinue
        throw
    }
    finally { if (-not $isoWasMounted) { Dismount-DiskImage $Iso | Out-Null } }
}

# A session in the virtual machine over PowerShell Direct, once the desktop is up.
function Wait-Session([int]$Minutes = 10) {
    $end = (Get-Date).AddMinutes($Minutes)
    while ((Get-Date) -lt $end) {
        $s = $null
        try {
            $s = New-PSSession -VMName $VmName -Credential $cred -ErrorAction Stop
            if (Invoke-Command $s { [bool](Get-Process explorer -IncludeUserName -ErrorAction SilentlyContinue | Where-Object UserName -Like "*\$using:user") }) { return $s }
        }
        catch { Write-Verbose "$_" }
        if ($s) { Remove-PSSession $s -ErrorAction SilentlyContinue }
        Start-Sleep 5
    }
    throw "The virtual machine did not reach the desktop within $Minutes minutes."
}
# Null when the session is gone, for example because the machine is restarting.
function Get-BootTime($s) {
    try { Invoke-Command $s { (Get-CimInstance Win32_OperatingSystem -ErrorAction Stop).LastBootUpTime.Ticks } -ErrorAction Stop }
    catch { Write-Verbose "$_" }
}

# Windows strips administrator rights from remote logons of local accounts, and
# PowerShell Direct counts as one. Lift that inside the virtual machine only.
function Enable-RemoteAdmin {
    Write-Host 'Giving the test account its administrator rights over PowerShell Direct (restarts the virtual machine).'
    Stop-VM $VmName -Force
    $vhd = (Get-VMHardDiskDrive $VmName)[0].Path
    $hive = 'HKLM\PatchwyrmVm'
    $loaded = $false
    try {
        $letters = (Mount-VHD $vhd -Passthru | Get-Disk | Get-Partition | Get-Volume).DriveLetter | Where-Object { $_ }
        $w = $letters | Where-Object { Test-Path "${_}:\Windows\System32\config\SOFTWARE" } | Select-Object -First 1
        if (-not $w) { throw 'The Windows volume of the virtual machine did not get a drive letter.' }
        & reg.exe load $hive "${w}:\Windows\System32\config\SOFTWARE" | Out-Null
        if ($LASTEXITCODE) { throw 'Loading the registry of the virtual machine failed.' }
        $loaded = $true
        & reg.exe add "$hive\Microsoft\Windows\CurrentVersion\Policies\System" /v LocalAccountTokenFilterPolicy /t REG_DWORD /d 1 /f | Out-Null
        if ($LASTEXITCODE) { throw 'Changing the registry of the virtual machine failed.' }
    }
    finally {
        if ($loaded) { & reg.exe unload $hive | Out-Null }
        Dismount-VHD $vhd -ErrorAction SilentlyContinue
    }
    Start-VM $VmName
}

$created = -not (Get-VM $VmName -ErrorAction SilentlyContinue)
if ($created) { New-TestVm }
$cred = Import-Clixml "$VmRoot\credential.xml"
New-Item -ItemType Directory -Force "$VmRoot\results" | Out-Null
Start-Transcript "$VmRoot\results\host.log" | Out-Null
try {
    $clean = Get-VMSnapshot -VMName $VmName -Name clean -ErrorAction SilentlyContinue
    if ($Restore) {
        if (-not $clean) { throw 'There is no "clean" checkpoint to restore.' }
        Restore-VMSnapshot $clean -Confirm:$false
    }
    if ((Get-VM $VmName).State -ne 'Running') { Start-VM $VmName }
    if ($created) {
        Start-Process vmconnect.exe localhost, $VmName
        Write-Host 'Finish Windows setup in the window that opened: accept the licence and wait for the desktop.'
        Write-Host 'If it offers a display size or "enhanced session", close that box: enhanced sessions hide the audio devices.'
    }
    $s = Wait-Session $(if ($clean) { 10 } else { 60 })

    if (-not $clean) {
        Write-Host 'Preparing: trust the test certificate, turn on Driver Verifier, restart.'
        $who = { "$(whoami); administrator: $(([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator))" }
        $token = Invoke-Command $s $who
        Write-Host "Session: $token"
        if ($token -notlike '*True') {
            Remove-PSSession $s
            Enable-RemoteAdmin
            $s = Wait-Session
            $token = Invoke-Command $s $who
            Write-Host "Session: $token"
            if ($token -notlike '*True') { throw 'The session still has no administrator rights.' }
        }
        Invoke-Command $s { New-Item -ItemType Directory -Force C:\PatchwyrmSetup | Out-Null }
        Copy-Item "$Payload\driver\patchwyrm-test.cer" C:\PatchwyrmSetup -ToSession $s
        # As SYSTEM: a network logon may be refused the machine's certificate stores.
        Invoke-Command $s {
            @'
cd /d C:\PatchwyrmSetup
certutil -f -addstore Root patchwyrm-test.cer || goto failed
certutil -f -addstore TrustedPublisher patchwyrm-test.cer || goto failed
verifier /standard /driver patchwyrm.sys
powercfg /change standby-timeout-ac 0
powercfg /change monitor-timeout-ac 0
echo SETUP-OK
exit /b 0
:failed
echo SETUP-FAILED
'@ | Set-Content C:\PatchwyrmSetup\setup.cmd -Encoding ascii
            $a = New-ScheduledTaskAction -Execute cmd.exe -Argument '/c C:\PatchwyrmSetup\setup.cmd > C:\PatchwyrmSetup\setup.log 2>&1'
            Register-ScheduledTask PatchwyrmSetup -Action $a -User SYSTEM -RunLevel Highest -Force | Out-Null
            Start-ScheduledTask PatchwyrmSetup
        }
        $setup = ''
        for ($i = 0; $i -lt 60 -and $setup -notmatch 'SETUP-(OK|FAILED)'; $i++) {
            Start-Sleep 1
            $setup = "$(Invoke-Command $s { Get-Content C:\PatchwyrmSetup\setup.log -Raw -ErrorAction SilentlyContinue })" # a string even when empty
        }
        Write-Host $setup
        if ($setup -notmatch 'SETUP-OK') { throw 'Preparing the virtual machine failed.' }
        $boot = Get-BootTime $s
        Remove-PSSession $s
        Restart-VM $VmName -Type Reboot -Force
        while ($true) {
            Start-Sleep 5
            $s = Wait-Session
            $now = Get-BootTime $s
            if ($now -and $now -ne $boot) { break }
            Remove-PSSession $s
        }
        Start-Sleep 20 # let the first desktop settle
        Checkpoint-VM $VmName -SnapshotName clean
        Remove-PSSession $s -ErrorAction SilentlyContinue
        $s = Wait-Session
    }

    Write-Host 'Testing the driver...'
    $boot = Get-BootTime $s
    Invoke-Command $s {
        Remove-Item C:\Patchwyrm -Recurse -Force -ErrorAction SilentlyContinue
        New-Item -ItemType Directory C:\Patchwyrm | Out-Null
    }
    Copy-Item "$Payload\*" C:\Patchwyrm -Recurse -ToSession $s
    Copy-Item $GuestScript C:\Patchwyrm\vm-guest-test.ps1 -ToSession $s
    # Audio belongs to the desktop session, so run there and not in this one.
    Invoke-Command $s {
        $a = New-ScheduledTaskAction -Execute powershell.exe -Argument '-NoProfile -ExecutionPolicy Bypass -File C:\Patchwyrm\vm-guest-test.ps1'
        $p = New-ScheduledTaskPrincipal -UserId $using:user -LogonType Interactive -RunLevel Highest
        Register-ScheduledTask PatchwyrmTest -Action $a -Principal $p -Force | Out-Null
        Start-ScheduledTask PatchwyrmTest
    }
    $end = (Get-Date).AddMinutes(10)
    $crashed = $done = $false
    while (-not $done -and -not $crashed -and (Get-Date) -lt $end) {
        Start-Sleep 3
        try { $done = Invoke-Command $s { [bool](Select-String -Path C:\Patchwyrm\result.log -Pattern 'RESULT:' -Quiet -ErrorAction SilentlyContinue) } -ErrorAction Stop }
        catch {
            Write-Host 'Lost the virtual machine; waiting for it to come back.'
            $s = Wait-Session
        }
        if (-not $done) {
            $now = Get-BootTime $s
            $crashed = $now -and $now -ne $boot
        }
    }

    $out = "$VmRoot\results\$(Get-Date -Format yyyyMMdd-HHmmss)"
    New-Item -ItemType Directory $out | Out-Null
    foreach ($f in 'C:\Patchwyrm\result.log', 'C:\Windows\INF\setupapi.dev.log') { Copy-Item $f $out -FromSession $s -ErrorAction Continue }
    $extra = Invoke-Command $s { Get-Item C:\Patchwyrm\detail.log, C:\Patchwyrm\*.etl, C:\Windows\Minidump\*.dmp, C:\Windows\MEMORY.DMP -ErrorAction SilentlyContinue | ForEach-Object FullName }
    foreach ($f in $extra | Where-Object { $_ }) { Copy-Item $f $out -FromSession $s }
    Remove-PSSession $s

    if (Test-Path "$out\result.log") { Get-Content "$out\result.log" }
    if ($crashed) { Write-Host 'THE VIRTUAL MACHINE CRASHED OR RESTARTED during the test.' }
    elseif (-not $done) { Write-Host 'The test did not finish within 10 minutes.' }
    Write-Host "Results: $out"
}
catch { Write-Host "ERROR: $_"; Write-Host $_.ScriptStackTrace; exit 1 }
finally { Stop-Transcript | Out-Null }
