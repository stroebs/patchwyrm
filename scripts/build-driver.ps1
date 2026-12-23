<#
.SYNOPSIS
  Builds the Windows driver package (patchwyrm.sys, .inf, .cat).
.DESCRIPTION
  Needs Visual Studio with the C++ tools and the Windows SDK. The WDK comes from
  -WdkRoot (an unpacked Microsoft.Windows.WDK.<arch> NuGet package, folder "c"),
  or is downloaded from nuget.org with -FetchWdk. The result is not signed.
#>
[CmdletBinding()]
param(
    [ValidateSet('x64', 'arm64')] [string]$Arch = 'x64',
    [string]$WdkRoot,
    [switch]$FetchWdk,
    [string]$WdkPackageVersion = '10.0.28000.3231',
    [string]$OutDir = "$PSScriptRoot\..\build\driver-$Arch"
)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path "$PSScriptRoot\..").Path

if (-not $WdkRoot) {
    $cache = "$repo\build\wdk-$Arch-$WdkPackageVersion"
    if (-not (Test-Path "$cache\c")) {
        if (-not $FetchWdk) { throw 'Pass -WdkRoot, or -FetchWdk to download the WDK from nuget.org.' }
        $id = "microsoft.windows.wdk.$Arch"
        New-Item -ItemType Directory -Force $cache | Out-Null
        $ProgressPreference = 'SilentlyContinue'
        Invoke-WebRequest "https://api.nuget.org/v3-flatcontainer/$id/$WdkPackageVersion/$id.$WdkPackageVersion.nupkg" -OutFile "$cache\wdk.zip"
        Expand-Archive "$cache\wdk.zip" $cache
        Remove-Item "$cache\wdk.zip"
    }
    $WdkRoot = "$cache\c"
}
$WdkRoot = (Resolve-Path $WdkRoot).Path
# "wdf" sits next to the version folder.
$kit = (Get-ChildItem "$WdkRoot\Include" -Directory | Where-Object { Test-Path "$($_.FullName)\km\ntddk.h" } | Select-Object -Last 1).Name
if (-not $kit) { throw "No kernel headers under $WdkRoot\Include." }
$sdk = "${env:ProgramFiles(x86)}\Windows Kits\10"
# The NuGet WDK carries only driver headers; shared ones may live in the SDK.
$sdkVer = (Get-ChildItem "$sdk\Include" -Directory | Where-Object { Test-Path "$($_.FullName)\shared\sdkddkver.h" } |
        Sort-Object { [version]$_.Name } | Select-Object -Last 1).Name

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$component = if ($Arch -eq 'x64') { 'Microsoft.VisualStudio.Component.VC.Tools.x86.x64' } else { 'Microsoft.VisualStudio.Component.VC.Tools.ARM64' }
$vs = & $vswhere -latest -products * -requires $component -property installationPath
if (-not $vs) { throw "No Visual Studio with C++ tools for $Arch." }
$msvc = (Get-ChildItem "$vs\VC\Tools\MSVC" -Directory | Where-Object { Test-Path "$($_.FullName)\bin\Hostx64\$Arch\cl.exe" } |
        Sort-Object { [version]$_.Name } | Select-Object -Last 1).FullName
$bin = "$msvc\bin\Hostx64\$Arch"
$env:PATH = "$msvc\bin\Hostx64\x64;$env:PATH"

New-Item -ItemType Directory -Force $OutDir | Out-Null
$OutDir = (Resolve-Path $OutDir).Path
$includes = @("$repo\core\include", "$WdkRoot\Include\$kit\km", "$WdkRoot\Include\$kit\shared",
    "$sdk\Include\$sdkVer\shared", "$WdkRoot\Include\$kit\km\crt") | ForEach-Object { "/I$_" }
$defines = if ($Arch -eq 'x64') { '/D_AMD64_', '/D_WIN64', '/DAMD64' } else { '/D_ARM64_', '/D_WIN64', '/DARM64' }
$defines += '/D_WIN32_WINNT=0x0A00', '/DWINVER=0x0A00', '/DNTDDI_VERSION=0x0A000010', '/DUNICODE', '/D_UNICODE', '/DPOOL_NX_OPTIN=1', '/DDEPRECATE_DDK_FUNCTIONS=1'

# /analyze also checks the SAL and IRQL annotations of the kernel API. C28251
# is off: the IMP_* macros annotate the declarations, not the definitions.
& "$bin\cl.exe" /nologo /c /kernel /std:c++20 /Zc:preprocessor- /W4 /WX /wd4201 /wd5040 /wd28251 /external:W0 "/external:I$WdkRoot" "/external:I$sdk" /analyze /analyze:external- `
    /O2 /Oi /Gy /GF /GR- /GS /guard:cf /Zi /Gz /Zp8 "/Fd$OutDir\compile.pdb" "/Fo$OutDir\" @defines @includes (Get-ChildItem "$repo\drivers\windows\*.cpp").FullName
if ($LASTEXITCODE) { throw 'Compile failed.' }

$objs = (Get-ChildItem "$repo\drivers\windows\*.cpp") | ForEach-Object { "$OutDir\$($_.BaseName).obj" }
& "$bin\link.exe" /nologo /DRIVER /SUBSYSTEM:NATIVE,10.00 /ENTRY:GsDriverEntry /NODEFAULTLIB /RELEASE /DEBUG /OPT:REF /OPT:ICF `
    /NXCOMPAT /DYNAMICBASE /GUARD:CF /INCREMENTAL:NO "/MACHINE:$Arch" "/OUT:$OutDir\patchwyrm.sys" "/PDB:$OutDir\patchwyrm.pdb" `
    "/LIBPATH:$WdkRoot\Lib\$kit\km\$Arch" @objs portcls.lib ks.lib ksguid.lib wdmsec.lib ntoskrnl.lib hal.lib wmilib.lib BufferOverflowFastFailK.lib
if ($LASTEXITCODE) { throw 'Link failed.' }

$package = "$OutDir\package"
New-Item -ItemType Directory -Force $package | Out-Null
$infArch = if ($Arch -eq 'x64') { 'amd64' } else { 'arm64' }
(Get-Content "$repo\drivers\windows\patchwyrm.inf" -Raw).Replace('$ARCH$', $infArch) | Set-Content "$package\patchwyrm.inf" -Encoding ascii
Copy-Item "$OutDir\patchwyrm.sys" $package -Force

$infverif = Get-ChildItem "$WdkRoot\tools" -Recurse -Filter infverif.exe | Where-Object { $_.FullName -match '\\x64\\' } | Select-Object -First 1
if ($infverif) {
    & $infverif.FullName /w /v "$package\patchwyrm.inf"
    if ($LASTEXITCODE) { throw 'INF verification failed.' }
}
$inf2cat = Get-ChildItem "$WdkRoot\bin" -Recurse -Filter Inf2Cat.exe | Select-Object -First 1
if ($inf2cat) {
    $os = if ($Arch -eq 'x64') { '10_GE_X64' } else { '10_GE_ARM64' }
    & $inf2cat.FullName "/driver:$package" "/os:$os" /uselocaltime
    if ($LASTEXITCODE) { throw 'Catalog creation failed.' }
}
Write-Host "Driver package (unsigned): $package"
