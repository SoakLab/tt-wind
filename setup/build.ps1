# SPDX-License-Identifier: Apache-2.0
<#
.SYNOPSIS
    Builds, tests and signs tt-wind without an installed Windows Driver Kit.
.DESCRIPTION
    Needs Visual Studio 2022 Build Tools with the C++ x64 compiler. The
    headers, libraries and tools of the Windows Driver Kit and SDK come from
    Microsoft's packages on nuget.org: about 310 MB, downloaded once, under
    Microsoft's licence terms.

    The result folder holds tt-wind-setup.exe, which installs everything by
    itself, the installed files as they are in it (files\), and the driver's
    symbols. The driver is signed with a certificate made for this build,
    whose private key is deleted right after signing.
.EXAMPLE
    powershell -ExecutionPolicy Bypass -File setup\build.ps1
#>
param(
    [string]$Out,      # result folder, default build\package
    [string]$Packages, # downloaded packages, default build\packages
    [string]$TtSmi,    # optional: a folder with tt-smi.exe, to go into the setup program; tools\tt-smi\build.ps1 makes build\tt-smi
    [string]$DriverFrom # optional: an earlier result folder whose signed drivers to use, when only the programs
                       # changed. Otherwise there would be two different drivers with the same version.
)
$ErrorActionPreference = 'Stop'

function Invoke-Tool([string]$Exe, [string[]]$Arguments) {
    & $Exe @Arguments | Out-Host
    if ($LASTEXITCODE -ne 0) { throw "$(Split-Path -Leaf $Exe) failed with exit code $LASTEXITCODE" }
}
function Get-FullPath([string]$Path) {
    $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Path)
}

$repo = Split-Path -Parent $PSScriptRoot
$obj  = "$repo\build\obj"
if (-not $Out)      { $Out = "$repo\build\package" }
if (-not $Packages) { $Packages = "$repo\build\packages" }
$Out      = (Get-FullPath $Out).TrimEnd('\')
$Packages = (Get-FullPath $Packages).TrimEnd('\')
$files = "$Out\files"    # what ends up in C:\Program Files\Tenstorrent
if (Test-Path $files) { Remove-Item $files -Recurse -Force }
New-Item -ItemType Directory -Force $Packages, "$files\bin", "$files\driver\taskmgr", "$Out\symbols", "$obj\sim", "$obj\driver", "$obj\taskmgr", "$obj\info" | Out-Null

# ---- compiler ----
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = if (Test-Path $vswhere) {
    & $vswhere -products * -latest -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
}
if (-not $vs) {
    throw 'No C++ x64 compiler found. Install Visual Studio 2022 Build Tools with "Desktop development with C++": https://visualstudio.microsoft.com/visual-cpp-build-tools/'
}
$vc  = "$vs\VC\Tools\MSVC\" + (Get-Content "$vs\VC\Auxiliary\Build\Microsoft.VCToolsVersion.default.txt" -TotalCount 1).Trim()
$cl  = "$vc\bin\Hostx64\x64\cl.exe"
$env:PATH = "$vc\bin\Hostx64\x64;$env:PATH"

# ---- Windows Driver Kit and SDK ----
$version = '10.0.26100.6584'
$sha256 = [ordered]@{
    'microsoft.windows.wdk.x64'     = 'C393D03DFB640B5C92F546B32F6770EF68CD3AAF691956E7D66D8E2C28A1B55E'
    'microsoft.windows.sdk.cpp'     = '5D31B38205BDD9AC761B4CB39FBBC6B7209B01C11194324AFC674D7D119483A0'
    'microsoft.windows.sdk.cpp.x64' = 'C29CE7A4641CB37EE32EBB8078CC65CFBABC7025076BCFBA869039204B1E960D'
}
Add-Type -AssemblyName System.IO.Compression.FileSystem
foreach ($id in $sha256.Keys) {
    if (Test-Path "$Packages\$id") { continue }
    $zip = "$Packages\$id.zip"
    $partial = "$Packages\$id.partial"
    Write-Host "Downloading $id $version"
    Invoke-Tool 'curl.exe' '-fL', '--retry', '3', '-#', '-o', $zip, "https://api.nuget.org/v3-flatcontainer/$id/$version/$id.$version.nupkg"
    if ((Get-FileHash $zip -Algorithm SHA256).Hash -ne $sha256[$id]) { throw "$zip is not the expected file: its SHA-256 differs." }
    if (Test-Path $partial) { Remove-Item $partial -Recurse -Force }
    [IO.Compression.ZipFile]::ExtractToDirectory($zip, $partial)
    Rename-Item $partial $id
    Remove-Item $zip
}
$kit  = '10.0.26100.0'
$wdk  = "$Packages\microsoft.windows.wdk.x64\c"
$sdk  = "$Packages\microsoft.windows.sdk.cpp\c"
$sdkx = "$Packages\microsoft.windows.sdk.cpp.x64\c"
$userInc = "/I$vc\include", "/I$sdk\Include\$kit\ucrt", "/I$sdk\Include\$kit\um", "/I$sdk\Include\$kit\shared", "/I$repo\driver"
$userLib = "/LIBPATH:$vc\lib\x64", "/LIBPATH:$sdkx\ucrt\x64", "/LIBPATH:$sdkx\um\x64"

# ---- test: the driver's own code against a simulated card ----
$sim = "$repo\tests\board-sim"
Invoke-Tool $cl (@('/nologo', '/W4', '/WX', '/wd4201', '/wd4324', "/Fo$obj\sim/", "/Fe$obj\sim\board_sim.exe", "/I$sim\stubs") + $userInc +
    "$sim\board_sim.c" + ('driver', 'device', 'pci', 'queue', 'mapping', 'tlb', 'dma', 'arc', 'reset', 'sysmem', 'wormhole' | ForEach-Object { "$repo\driver\$_.c" }) + '/link' + $userLib)
Invoke-Tool "$obj\sim\board_sim.exe"

# ---- driver ----
$project = ([xml](Get-Content "$repo\driver\ttwind.vcxproj" -Raw)).Project
$sources = $project.ItemGroup.ClCompile.Include | Where-Object { $_ }
$stamp   = $project.ItemDefinitionGroup.Inf
$kernelCompile = '/nologo', '/c', '/MP', '/FS', '/Zi', '/W4', '/WX', '/wd4324', '/wd4201', '/wd4214', '/O2', '/Oi', '/Gy', '/GF', '/GS',
    '/guard:cf', '/Qspectre', '/kernel', '/Zp8', '/Zc:wchar_t', '/Zc:inline',
    '/D_WIN64', '/D_AMD64_', '/DAMD64', '/D_WIN32_WINNT=0x0A00', '/DWINVER=0x0A00', '/DWINNT=1', '/DNTDDI_VERSION=0x0A00000C',
    '/DPOOL_NX_OPTIN=1', '/DNDEBUG',
    "/I$wdk\Include\$kit\km\crt", "/I$wdk\Include\$kit\km", "/I$wdk\Include\$kit\shared", "/I$sdk\Include\$kit\shared",
    "/I$sdk\Include\$kit\um", "/I$wdk\Include\wdf\kmdf\1.33", "/I$vc\include"
$kernelLink = '/nologo', '/WX', '/DEBUG', '/RELEASE', '/MACHINE:X64', '/DRIVER', '/KERNEL', '/SUBSYSTEM:NATIVE,10.00', '/VERSION:10.0',
    '/NODEFAULTLIB', '/MANIFEST:NO', '/INCREMENTAL:NO', '/OPT:REF', '/OPT:ICF', '/DYNAMICBASE', '/NXCOMPAT',
    '/GUARD:CF', '/CETCOMPAT', '/SECTION:INIT,d', "/LIBPATH:$wdk\Lib\$kit\km\x64", "/LIBPATH:$wdk\Lib\wdf\kmdf\x64\1.33",
    'BufferOverflowFastFailK.lib', 'ntoskrnl.lib', 'hal.lib', 'wmilib.lib'
Invoke-Tool $cl ($kernelCompile + '/DKMDF_VERSION_MAJOR=1' + '/DKMDF_VERSION_MINOR=33' + '/DDEPRECATE_DDK_FUNCTIONS=1' +
    "/Fo$obj\driver/" + "/Fd$obj\driver\ttwind.pdb" + ($sources | ForEach-Object { "$repo\driver\$_" }))
Invoke-Tool "$vc\bin\Hostx64\x64\link.exe" ($kernelLink + "/OUT:$files\driver\ttwind.sys" + "/PDB:$Out\symbols\ttwind.pdb" + '/PDBALTPATH:ttwind.pdb' +
    '/ENTRY:FxDriverEntry' + '/MERGE:_TEXT=.text' + '/MERGE:_PAGE=PAGE' + 'WdfLdr.lib' + 'WdfDriverEntry.lib' +
    ($sources | ForEach-Object { "$obj\driver\" + [IO.Path]::ChangeExtension($_, 'obj') }))

# ---- the cards in Task Manager: driver and service ----
# WDDM 2.6 is the first version with compute-only drivers. The service asks
# for them with D3DKMTEnumAdapters3, which is declared from 2.7 on.
#
# The version of such a driver begins with that of the driver model, and the file
# has the same one as the INF ("Driver Versioning" on the page about WDDM 2.1 of
# Microsoft's documentation). Windows 11 checks that from 21.x on and refuses the
# device otherwise: STATUS_DEVICE_CONFIGURATION_ERROR. 100.4.6.1 becomes 26.0.406.1.
$v = [version]$stamp.TimeStamp
$viewVersion = "26.0.$($v.Minor * 100 + $v.Build).$($v.Revision)"
Invoke-Tool "$sdk\bin\$kit\x64\rc.exe" '/nologo', "/dVERSION=$($viewVersion -replace '\.', ',')", "/dVERSION_TEXT=\`"$viewVersion\`"",
    "/I$sdk\Include\$kit\um", "/I$sdk\Include\$kit\shared", "/fo$obj\taskmgr\ttwindtm.res", "$repo\taskmgr\ttwindtm.rc"
Invoke-Tool $cl ($kernelCompile + '/wd4115' + '/std:c17' + '/DDXGKDDI_INTERFACE_VERSION=0xB004' + "/Fo$obj\taskmgr/" + "/Fd$obj\taskmgr\ttwindtm.pdb" + "$repo\taskmgr\ttwindtm.c")
Invoke-Tool "$vc\bin\Hostx64\x64\link.exe" ($kernelLink + "/OUT:$files\driver\taskmgr\ttwindtm.sys" + "/PDB:$Out\symbols\ttwindtm.pdb" + '/PDBALTPATH:ttwindtm.pdb' +
    '/ENTRY:GsDriverEntry' + 'displib.lib' + 'ntstrsafe.lib' + "$obj\taskmgr\ttwindtm.obj" + "$obj\taskmgr\ttwindtm.res")
Invoke-Tool $cl ($kernelCompile + '/DKMDF_VERSION_MAJOR=1' + '/DKMDF_VERSION_MINOR=33' + "/Fo$obj\taskmgr/" + "/Fd$obj\taskmgr\ttwindhd.pdb" + "$repo\taskmgr\ttwindhd.c")
Invoke-Tool "$vc\bin\Hostx64\x64\link.exe" ($kernelLink + "/OUT:$files\driver\taskmgr\ttwindhd.sys" + "/PDB:$Out\symbols\ttwindhd.pdb" + '/PDBALTPATH:ttwindhd.pdb' +
    '/ENTRY:FxDriverEntry' + 'WdfLdr.lib' + 'WdfDriverEntry.lib' + "$obj\taskmgr\ttwindhd.obj")
if ((Get-Item "$files\driver\taskmgr\ttwindtm.sys").VersionInfo.FileVersion -ne $viewVersion) { throw 'ttwindtm.sys has the wrong version' }
Invoke-Tool $cl (@('/nologo', '/W4', '/WX', '/wd4201', '/wd4204', '/wd4221', '/wd4115', '/O2', '/MT', '/std:c17', '/DUNICODE', '/D_UNICODE',
    '/DDXGKDDI_INTERFACE_VERSION=0xC004', "/Fo$obj\taskmgr/", "/Fe$files\bin\ttwind-taskmgr.exe") + $userInc +
    "$repo\taskmgr\ttwind-taskmgr.c" + '/link' + $userLib + 'gdi32.lib' + 'setupapi.lib' + 'newdev.lib' + 'cfgmgr32.lib' + 'advapi32.lib')

# ---- ttwind-info ----
Invoke-Tool $cl (@('/nologo', '/W4', '/O2', '/MT', '/D_CRT_SECURE_NO_WARNINGS', "/Fo$obj\info/", "/Fe$files\bin\ttwind-info.exe") + $userInc +
    "$repo\tools\ttwind-info\ttwind-info.c" + '/link' + $userLib + 'cfgmgr32.lib' + 'wevtapi.lib')

# ---- driver packages ----
Copy-Item "$repo\taskmgr\ttwindtm.inf" "$files\driver\taskmgr"
Invoke-Tool "$wdk\bin\$kit\x64\stampinf.exe" '-f', "$files\driver\taskmgr\ttwindtm.inf", '-a', 'amd64', '-k', '1.33', '-d', $stamp.DateStamp, '-v', $viewVersion, '-n'
Copy-Item "$repo\driver\ttwind.inf" "$files\driver\ttwind.inf"
Invoke-Tool "$wdk\bin\$kit\x64\stampinf.exe" '-f', "$files\driver\ttwind.inf", '-a', 'amd64', '-k', '1.33', '-d', $stamp.DateStamp, '-v', $stamp.TimeStamp, '-n'
# makes the catalogs of both folders
Invoke-Tool "$wdk\bin\$kit\x86\Inf2Cat.exe" "/driver:$files\driver", '/os:10_X64', '/uselocaltime'

# ---- signature ----
$cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject 'CN=tt-wind local test signing' -CertStoreLocation Cert:\CurrentUser\My -NotAfter (Get-Date).AddYears(10)
try {
    Invoke-Tool "$sdk\bin\$kit\x64\signtool.exe" 'sign', '/fd', 'sha256', '/sha1', $cert.Thumbprint, '/s', 'My',
        "$files\driver\ttwind.sys", "$files\driver\ttwind.cat", "$files\driver\taskmgr\ttwindtm.sys", "$files\driver\taskmgr\ttwindhd.sys", "$files\driver\taskmgr\ttwindtm.cat"
    Export-Certificate -Cert $cert -FilePath "$files\driver\ttwind.cer" | Out-Null
} finally {
    Remove-Item "Cert:\CurrentUser\My\$($cert.Thumbprint)" -DeleteKey
    # Windows also leaves a public copy among the intermediate authorities.
    Get-ChildItem Cert:\CurrentUser\CA | Where-Object Thumbprint -eq $cert.Thumbprint | Remove-Item
}

if ($DriverFrom) {
    $earlier = (Get-FullPath $DriverFrom).TrimEnd('\')
    if ($earlier -eq $Out) { throw 'DriverFrom must be another folder than Out' }
    if ((Get-Content "$earlier\files\driver\ttwind.inf" -Raw) -notmatch "DriverVer\s*=\s*[^,]+,\s*$([regex]::Escape($stamp.TimeStamp))\s") {
        throw "The driver in $earlier is not version $($stamp.TimeStamp)"
    }
    Remove-Item "$files\driver" -Recurse
    Copy-Item "$earlier\files\driver" "$files\driver" -Recurse
    Copy-Item "$earlier\symbols\*" "$Out\symbols" -Force
}

# ---- card monitor, uninstaller and setup program ----
$net = "$env:SystemRoot\Microsoft.NET\Framework64\v4.0.30319" # part of Windows
$installer = "$PSScriptRoot\installer"
"[assembly: System.Reflection.AssemblyVersion(`"$($stamp.TimeStamp)`")]" | Set-Content "$obj\version.cs"
$common  = '/nologo', '/warnaserror', '/optimize', '/codepage:65001', '/utf8output', '/target:winexe', "/win32icon:$installer\ttwind.ico",
    "/resource:$repo\tools\common\languages.txt,languages.txt"
$windows = "/win32manifest:$installer\installer.manifest", "/resource:$installer\installer.xaml,installer.xaml", "/resource:$installer\setup.ps1,setup.ps1",
    "/lib:$net\WPF", '/r:PresentationFramework.dll', '/r:PresentationCore.dll', '/r:WindowsBase.dll', '/r:System.Xaml.dll',
    '/r:System.IO.Compression.dll', '/r:System.IO.Compression.FileSystem.dll'
$code    = "$obj\version.cs", "$repo\tools\common\words.cs"
Invoke-Tool "$net\csc.exe" ($common + "/out:$files\bin\ttwind-monitor.exe" + $code + "$repo\tools\ttwind-monitor\ttwind-monitor.cs")
Invoke-Tool "$net\csc.exe" ($common + $windows + "/out:$files\Uninstall.exe" + $code + "$installer\installer.cs")

Copy-Item "$repo\LICENSE" "$files\LICENSE.txt"
Copy-Item "$installer\README.md" $files
if ($TtSmi) {
    if (-not (Test-Path "$TtSmi\tt-smi.exe")) { throw "No tt-smi.exe in $TtSmi" }
    Copy-Item $TtSmi "$files\tt-smi" -Recurse
}
if (Test-Path "$obj\payload.zip") { Remove-Item "$obj\payload.zip" }
[IO.Compression.ZipFile]::CreateFromDirectory($files, "$obj\payload.zip")
Invoke-Tool "$net\csc.exe" ($common + $windows + "/resource:$obj\payload.zip,payload.zip" + "/out:$Out\tt-wind-setup.exe" + $code + "$installer\installer.cs")

Write-Host "`nDone. To install, run tt-wind-setup.exe in $Out" -ForegroundColor Green
