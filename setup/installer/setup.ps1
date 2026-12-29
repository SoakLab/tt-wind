# SPDX-License-Identifier: Apache-2.0
<#
.SYNOPSIS
    What tt-wind-setup.exe and Uninstall.exe do to Windows.
.DESCRIPTION
    Both programs carry this script and run it as administrator; it is never
    put on the disk. -Root is the folder with the installed files. Each run
    writes a log to C:\ProgramData\Tenstorrent\Logs.

    setup    trusts the driver's certificate, turns on test signing, installs
             the driver, and registers the PATH, the Start menu and "Installed
             apps". Exit code 3010: restart the PC; it then goes on by itself
             after sign-in. 2: installed, but the card did not answer
             everything.
    remove   removes the driver and those entries, and restores the settings
             changed above
#>
param([Parameter(Mandatory)][ValidateSet('setup', 'remove')][string]$Step, [Parameter(Mandatory)][string]$Root)
$ErrorActionPreference = 'Stop'

$cer     = "$Root\driver\ttwind.cer"
$tool    = "$Root\bin\ttwind-info.exe"
$logs    = "$env:ProgramData\Tenstorrent\Logs"
$state   = 'HKLM:\SOFTWARE\Tenstorrent\tt-wind'  # how Windows was set up before
$oldState = "$Root\state.json"                   # where earlier versions kept that
$subject = 'CN=tt-wind local test signing'
$stores  = 'Cert:\LocalMachine\Root', 'Cert:\LocalMachine\TrustedPublisher'
$hvci    = 'HKLM:\SYSTEM\CurrentControlSet\Control\DeviceGuard\Scenarios\HypervisorEnforcedCodeIntegrity'
$korean  = (Get-WinUserLanguageList)[0].LanguageTag -like 'ko*'

$program  = "$Root\Uninstall.exe"
$appKey   = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\Tenstorrent tt-wind'
$envKey   = 'HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\Environment'
$menu     = [Environment]::GetFolderPath('CommonPrograms')
$monitor  = 'Tenstorrent card monitor.lnk', 'Tenstorrent 카드 상태.lnk'
$remover  = 'Remove the Tenstorrent driver.lnk', 'Tenstorrent 드라이버 제거.lnk'
$pathDirs = "$Root\bin", "$Root\tt-smi"
$goOnTask = 'tt-wind setup'

# What Windows keeps when a driver is removed.
$services = 'HKLM:\SYSTEM\CurrentControlSet\Services'
$viewService = 'ttwind-taskmgr'
$runOnce  = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\RunOnce'
$cleanup  = 'tt-wind cleanup'
$script:exitCode = 0

function Say([string]$English, [string]$Korean) {
    if ($script:korean) { $Korean } else { $English }
}
function Get-Card {
    Get-PnpDevice -PresentOnly | Where-Object { $_.InstanceId -like 'PCI\VEN_1E52&DEV_B140*' }
}
# Only tt-smi knows these.
function Get-Wormhole {
    Get-PnpDevice -PresentOnly | Where-Object { $_.InstanceId -like 'PCI\VEN_1E52&DEV_401E*' }
}
function Test-SigningOn {
    (Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Control').SystemStartOptions -match 'TESTSIGNING'
}
# The setting for the next start; Test-SigningOn tells about this one. They
# differ between removing the driver and the restart after it.
function Test-SigningSet { [bool](bcdedit /enum '{current}' | Select-String '^testsigning\s') }
function Get-Hvci {
    (Get-ItemProperty $hvci -ErrorAction SilentlyContinue).Enabled
}
function Add-Certificate([string]$File, [string]$Store) {
    $open = New-Object Security.Cryptography.X509Certificates.X509Store $Store, 'LocalMachine'
    $open.Open('ReadWrite')
    try { $open.Add((New-Object Security.Cryptography.X509Certificates.X509Certificate2 $File)) } finally { $open.Close() }
}

# Remembers the original settings once, for the removal.
function Save-State {
    if (-not (Test-Path $state)) {
        $was = if (Test-Path $oldState) { Get-Content $oldState -Raw -Encoding UTF8 | ConvertFrom-Json }
               else { @{ TestSigningWasOn = (Test-SigningOn) -and (Test-SigningSet); CoreIsolationWas = (Get-Hvci) } }
        New-Item $state -Force | Out-Null
        Set-ItemProperty $state -Name TestSigningWasOn -Value ([int]$was.TestSigningWasOn) -Type DWord
        Set-ItemProperty $state -Name CoreIsolationWas -Value ([int]$was.CoreIsolationWas) -Type DWord
    }
    if (Test-Path $oldState) { Remove-Item $oldState }
}
function Get-State {
    if (Test-Path $state) { Get-ItemProperty $state }
    elseif (Test-Path $oldState) { Get-Content $oldState -Raw -Encoding UTF8 | ConvertFrom-Json }
}
function Remove-State {
    if (Test-Path $state) { Remove-Item $state }
    $company = Split-Path $state
    if ((Test-Path $company) -and -not (Get-ChildItem $company)) { Remove-Item $company }
}
# BitLocker checks the test signing setting at every start. If it changes
# while protection is on, Windows asks for the recovery key.
function Assert-BitLockerOff {
    $drive = (New-Object -ComObject Shell.Application).NameSpace("$env:SystemDrive\").Self
    if ($drive.ExtendedProperty('System.Volume.BitLockerProtection') -in 1, 3) {
        throw (Say "BitLocker protects drive $env:SystemDrive. Save your recovery key and suspend BitLocker first, or Windows will ask for the key at the next start." `
                   "$env:SystemDrive 드라이브가 BitLocker로 암호화되어 있습니다. 먼저 복구 키를 따로 저장하고 BitLocker 보호를 일시 중단하세요. 그대로 진행하면 다음에 켤 때 복구 키를 요구합니다.")
    }
}
function Set-TestSigning([ValidateSet('on', 'off')][string]$Value) {
    if ($Value -eq 'on') { bcdedit /set '{current}' testsigning on | Out-Host }
    elseif (Test-SigningSet) { bcdedit /deletevalue '{current}' testsigning | Out-Host }
    else { return }
    if ($LASTEXITCODE -ne 0) { throw (Say 'Could not change the test signing setting.' '테스트 서명 설정을 바꾸지 못했습니다.') }
}
# Runs one ttwind-info command, shows and logs its output, returns its exit code.
function Show-Info([string[]]$Command) {
    $ErrorActionPreference = 'Continue'
    Write-Host "--- ttwind-info $Command"
    & $tool @Command 2>&1 | ForEach-Object { "$_" } | Out-Host
    Write-Host "--- exit code $LASTEXITCODE"
    $LASTEXITCODE
}

# The cards in Task Manager: a second driver, and the service that makes a
# device for each card. Only an extra: trouble here does not stop the setup.
# From build 26100 (Windows 11 24H2) on; it was tried on 26300.
function Add-TaskManagerView {
    if ([Environment]::OSVersion.Version.Build -lt 26100) { return }
    try {
        # Anew each time: the service makes the devices again, and an older version cannot stay by its number.
        & "$Root\bin\ttwind-taskmgr.exe" remove | Out-Host
        Remove-DriverPackage 'ttwindtm.inf'
        pnputil /add-driver "$Root\driver\taskmgr\ttwindtm.inf" | Out-Host
        if ($LASTEXITCODE -ne 0) { throw "pnputil: $LASTEXITCODE" }
        if (-not (Get-Service $viewService -ErrorAction SilentlyContinue)) {
            New-Service $viewService "`"$Root\bin\ttwind-taskmgr.exe`"" -DisplayName 'Tenstorrent cards in Task Manager (tt-wind)' -StartupType Automatic | Out-Null
            sc.exe failure $viewService reset= 86400 actions= restart/5000 | Out-Host
        }
        Start-Service $viewService
        # One device for each card that works, within a few seconds.
        $cards = @(Get-Card | Where-Object Status -eq 'OK').Count
        for ($i = 0; $i -lt 20; $i++) {
            $views = @(Get-PnpDevice -PresentOnly | Where-Object { $_.InstanceId -like 'ROOT\TTWIND\*' })
            $good = @($views | Where-Object Status -eq 'OK').Count
            if ($good -ge $cards) { break }
            Start-Sleep -Seconds 1
        }
        Write-Host "In Task Manager: $good of $cards"
        if ($good -lt $cards) { throw "$good / $cards $($views.Problem)" }
    } catch {
        Write-Warning (Say "The card will not be shown in Task Manager: $_" "작업 관리자에는 카드가 나오지 않습니다: $_")
    }
}
function Remove-TaskManagerView {
    if (Get-Service $viewService -ErrorAction SilentlyContinue) {
        Stop-Service $viewService
        sc.exe delete $viewService | Out-Host
    }
    if (Test-Path "$Root\bin\ttwind-taskmgr.exe") { & "$Root\bin\ttwind-taskmgr.exe" remove | Out-Host }
}
function Remove-DriverPackage([string]$Inf) {
    foreach ($driver in (Get-WindowsDriver -Online | Where-Object { (Split-Path $_.OriginalFileName -Leaf) -eq $Inf })) {
        pnputil /delete-driver $driver.Driver /uninstall /force | Out-Host
        if ($LASTEXITCODE -notin 0, 3010) { throw (Say "Windows could not remove $($driver.Driver) (code $LASTEXITCODE)." "윈도우가 $($driver.Driver) 를 지우지 못했습니다(코드 $LASTEXITCODE).") }
    }
}
# The INF lets Windows put the card behind the IOMMU, and Windows keeps that setting with the
# card. Versions before 100.4.10 find no way to the memory of the PC with it.
function Remove-Remapping {
    foreach ($key in (Get-Item 'HKLM:\SYSTEM\CurrentControlSet\Enum\PCI\VEN_1E52&DEV_B140*\*\Device Parameters\DMA Management' -ErrorAction SilentlyContinue)) {
        Remove-ItemProperty $key.PSPath -Name RemappingSupported -ErrorAction SilentlyContinue
    }
}
# Earlier versions of the card driver, which Windows keeps after an update. Only when the new
# one works. Without /force pnputil refuses a package that a device still uses, so that one stays.
function Remove-OldDriver([string[]]$InUse) {
    if (-not $InUse) { return }
    foreach ($driver in (Get-WindowsDriver -Online | Where-Object { (Split-Path $_.OriginalFileName -Leaf) -eq 'ttwind.inf' -and $_.Driver -notin $InUse })) {
        Write-Host "Earlier version $($driver.Version), $($driver.Driver)"
        pnputil /delete-driver $driver.Driver | Out-Host
    }
}

# Tells the setup program which of its steps is running.
function Show-Progress([int]$Number) { Write-Host "@@$Number" }
function Set-SearchPath([string[]]$Add) {
    # raw, so that entries like %SystemRoot% stay as they are
    $old = @((Get-Item $envKey).GetValue('Path', '', 'DoNotExpandEnvironmentNames') -split ';' | Where-Object { $_ })
    $new = @($old | Where-Object { $_.TrimEnd('\') -notin ($pathDirs + $Root) }) + @($Add | Where-Object { $_ })
    if (($old -join ';') -eq ($new -join ';')) { return }
    Set-ItemProperty $envKey -Name Path -Value ($new -join ';') -Type ExpandString
    # Tell open programs, so that new windows see it without signing in again.
    $api = Add-Type -Name Broadcast -Namespace TtWind -PassThru -MemberDefinition '[DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern IntPtr SendMessageTimeout(IntPtr h, uint m, IntPtr w, string l, uint f, uint t, out IntPtr r);'
    $r = [IntPtr]::Zero
    [void]$api::SendMessageTimeout([IntPtr]0xffff, 0x1A, [IntPtr]::Zero, 'Environment', 2, 3000, [ref]$r)
}
function Register-Program {
    $version = [regex]::Match((Get-Content "$Root\driver\ttwind.inf" -Raw), 'DriverVer\s*=\s*[^,]+,\s*([\d.]+)').Groups[1].Value
    $size = [int]((Get-ChildItem $Root -Recurse -File | Measure-Object Length -Sum).Sum / 1KB)
    New-Item $appKey -Force | Out-Null
    $values = @{
        DisplayName = 'Tenstorrent driver for Windows (tt-wind, unofficial)'; DisplayVersion = $version; Publisher = 'SoakLab'
        InstallLocation = $Root; DisplayIcon = $program; UninstallString = "`"$program`""
        URLInfoAbout = 'https://github.com/SoakLab/tt-wind'; Readme = "$Root\README.md"
    }
    foreach ($name in $values.Keys) { Set-ItemProperty $appKey -Name $name -Value $values[$name] }
    foreach ($name in 'NoModify', 'NoRepair') { Set-ItemProperty $appKey -Name $name -Value 1 -Type DWord }
    Set-ItemProperty $appKey -Name EstimatedSize -Value $size -Type DWord
    Set-SearchPath ($pathDirs | Where-Object { Test-Path $_ })

    Remove-Links
    New-Item -ItemType Directory -Force "$menu\Tenstorrent" | Out-Null
    Add-Link (Say $monitor[0] $monitor[1]) "$Root\bin\ttwind-monitor.exe"
    Add-Link (Say $remover[0] $remover[1]) $program
}
function Add-Link([string]$Name, [string]$Target) {
    $link = (New-Object -ComObject WScript.Shell).CreateShortcut("$menu\Tenstorrent\$Name")
    $link.TargetPath = $Target
    $link.Save()
}
function Remove-Links {
    foreach ($name in $monitor + $remover) {
        # earlier versions put them beside the folder
        "$menu\Tenstorrent\$name", "$menu\$name" | Where-Object { Test-Path $_ } | Remove-Item
    }
    if ((Test-Path "$menu\Tenstorrent") -and -not (Get-ChildItem "$menu\Tenstorrent")) { Remove-Item "$menu\Tenstorrent" }
}
function Unregister-Program {
    Set-SearchPath @()
    Remove-Links
    if (Test-Path $appKey) { Remove-Item $appKey -Recurse }
    Remove-GoOnTask
}
# Starts the setup program once more after the restart, for the administrator who signs in.
function Add-GoOnTask {
    Register-ScheduledTask -TaskName $goOnTask -Force `
        -Action (New-ScheduledTaskAction -Execute $program -Argument '/continue') `
        -Trigger (New-ScheduledTaskTrigger -AtLogOn) `
        -Principal (New-ScheduledTaskPrincipal -GroupId 'S-1-5-32-544' -RunLevel Highest) `
        -Settings (New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries) | Out-Null
}
function Remove-GoOnTask {
    Get-ScheduledTask -TaskName $goOnTask -ErrorAction SilentlyContinue | Unregister-ScheduledTask -Confirm:$false
}

# Windows leaves the driver's service entry behind. While the driver is still
# loaded, the entry can only go after the restart, and so can the folder if
# a command window is open in it (rmdir takes empty folders only).
function Remove-Rest {
    $later = foreach ($name in 'ttwind', 'ttwindtm') {
        if ((Test-Path "$services\$name") -and (Get-Service $name -ErrorAction SilentlyContinue).Status -ne 'Running') { sc.exe delete $name | Out-Host }
        if (Test-Path "$services\$name") { "sc.exe delete $name" }
    }
    $later = @($later) + "rmdir `"$Root`"" | Where-Object { $_ }
    Set-ItemProperty $runOnce -Name $cleanup -Value "cmd.exe /c $($later -join ' & ')"
}
# A new installation must not lose its service entry at the next start.
function Stop-Cleanup { Remove-ItemProperty $runOnce -Name $cleanup -ErrorAction SilentlyContinue }

$me = New-Object Security.Principal.WindowsPrincipal ([Security.Principal.WindowsIdentity]::GetCurrent())
if (-not $me.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw (Say 'This needs administrator rights.' '관리자 권한이 필요합니다.')
}

New-Item -ItemType Directory -Force $logs | Out-Null
Start-Transcript -Path ("$logs\{0}-{1}.txt" -f $Step, (Get-Date -Format 'yyyyMMdd-HHmmss')) | Out-Null
try {
    if ($Step -eq 'setup') {
        Stop-Cleanup
        Remove-GoOnTask
        Register-Program

        Show-Progress 1
        if (-not (Get-Card) -and -not (Get-Wormhole)) {
            throw (Say 'No Tenstorrent card found (VEN_1E52, DEV_B140 or DEV_401E).' 'Tenstorrent 카드(VEN_1E52, DEV_B140 또는 DEV_401E)가 보이지 않습니다.')
        }
        if ((Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Control\SecureBoot\State' -ErrorAction SilentlyContinue).UEFISecureBootEnabled -eq 1) {
            throw (Say 'Secure Boot is on, and Windows then refuses test-signed drivers. Turn it off in the BIOS first.' `
                       '보안 부팅이 켜져 있으면 윈도우가 이 드라이버를 막습니다. 먼저 BIOS에서 보안 부팅을 끄세요.')
        }
        Assert-BitLockerOff
        Save-State
        try {
            Checkpoint-Computer -Description 'Before tt-wind' -RestorePointType DEVICE_DRIVER_INSTALL
        } catch {
            Write-Warning (Say "No restore point was made: $_" "복원 지점은 만들지 못했습니다: $_")
        }
        # Not Import-Certificate: it is refused (access denied) while Windows has no TrustedPublisher store
        # yet, as on a new Windows 11 26H2. Opening the store for writing creates it.
        foreach ($store in $stores) { Add-Certificate $cer (Split-Path $store -Leaf) }
        Set-TestSigning on
    }

    if ($Step -eq 'setup' -and -not (Test-SigningOn)) {
        Add-GoOnTask
        Write-Host (Say "`nReady. The installation goes on after a restart." "`n준비가 끝났습니다. 다시 시작하면 이어서 설치합니다.")
        $script:exitCode = 3010
    } elseif ($Step -eq 'setup') {
        Show-Progress 2
        pnputil /add-driver "$Root\driver\ttwind.inf" /install | Out-Host
        $pnputil = $LASTEXITCODE
        Write-Host "pnputil exit code: $pnputil"
        Start-Sleep -Seconds 5
        if ($pnputil -eq 3010) {
            Write-Warning (Say 'A program still used the card. The new driver starts after a restart of the PC.' `
                               '카드를 쓰는 프로그램이 있어서, 새 드라이버는 PC를 다시 시작한 뒤에 올라옵니다.')
            $script:exitCode = 3010
        }
        Add-TaskManagerView
        Show-Progress 3
        $blackhole = @(Get-Card)
        $cards = $blackhole + @(Get-Wormhole)
        $cards | Format-List FriendlyName, Status, Problem, InstanceId | Out-Host
        $working = @($cards | Where-Object Status -eq 'OK')
        if ($cards -and $working.Count -eq $cards.Count) {
            $codes = @()
            if ($blackhole) {
                $codes += Show-Info
                foreach ($n in 1..$blackhole.Count) { $codes += (Show-Info "card=$n", 'arcstatus'), (Show-Info "card=$n", 'sysmem') }
            }
            if ($cards.Count -gt $blackhole.Count) {
                Write-Warning (Say 'For a Wormhole card there is only tt-smi. It was written from the documents and never tried on a real card.' `
                                   'Wormhole 카드에는 tt-smi만 쓸 수 있습니다. 문서를 보고 만들었고 실제 카드에서 시험하지 못했습니다.')
            }
            if ($codes | Where-Object { $_ -ne 0 }) {
                if ($script:exitCode -eq 0) { $script:exitCode = 2 }
                Write-Warning (Say 'The driver loaded, but the card did not answer as expected. See the exit codes above.' `
                                   '드라이버는 올라왔지만 카드가 예상대로 응답하지 않았습니다. 위에서 exit code 가 0이 아닌 항목을 확인하세요.')
            } else {
                if ($pnputil -ne 3010) {
                    Remove-OldDriver ($cards | ForEach-Object { (Get-PnpDeviceProperty -InstanceId $_.InstanceId -KeyName DEVPKEY_Device_DriverInfPath).Data })
                }
                Write-Host (Say "`nThe driver is installed and the card answers." "`n드라이버가 설치되었고 카드도 정상으로 응답합니다.") -ForegroundColor Green
            }
        } elseif ($pnputil -ne 3010) {
            $script:exitCode = 1
            Get-WinEvent -LogName 'Microsoft-Windows-CodeIntegrity/Operational' -MaxEvents 20 -ErrorAction SilentlyContinue |
                Where-Object { $_.Message -match 'ttwind' } | Format-List TimeCreated, Id, Message | Out-Host
            Write-Warning (Say 'The driver did not load. If the messages above name ttwind.sys, Memory Integrity may be blocking it. Turn it off in Windows Security > Device security > Core isolation, restart the PC and run the setup program again.' `
                               '드라이버가 올라오지 않았습니다. 바로 위에 ttwind.sys 를 막았다는 기록이 있으면 메모리 무결성 때문일 수 있습니다. 그때만 Windows 보안 > 장치 보안 > 코어 격리에서 메모리 무결성을 끄고, PC를 다시 시작한 뒤 설치 프로그램을 다시 실행하세요.')
        }
    }

    if ($Step -eq 'remove') {
        # Everything that can stop this comes before the first change.
        $old = Get-State
        if ($old -and -not $old.TestSigningWasOn -and (Test-SigningSet)) { Assert-BitLockerOff }

        Remove-TaskManagerView
        Remove-DriverPackage 'ttwindtm.inf'
        Remove-DriverPackage 'ttwind.inf'
        Remove-Remapping
        Remove-Rest
        foreach ($store in $stores) { Get-ChildItem $store | Where-Object Subject -eq $subject | Remove-Item }
        if ($old) {
            if ($old.CoreIsolationWas -eq 1 -and (Get-Hvci) -ne 1) {
                Set-ItemProperty $hvci -Name Enabled -Value 1 -Type DWord
            }
            if (-not $old.TestSigningWasOn) { Set-TestSigning off }
        } else {
            Write-Warning (Say 'It is not known how Windows was set up before, so test signing and Memory Integrity were left as they are.' `
                               '처음 설정이 적혀 있지 않아 테스트 서명과 메모리 무결성은 그대로 두었습니다.')
        }
        Unregister-Program
        Remove-State
        Write-Host (Say "`nRemoved. Restart the PC to finish." "`n되돌렸습니다. PC를 다시 시작하면 모두 적용됩니다.") -ForegroundColor Green
    }
} catch {
    Write-Host (Say "`nStopped: $_" "`n중단됨: $_") -ForegroundColor Red
    $script:exitCode = 1
} finally {
    Stop-Transcript | Out-Null
}
exit $script:exitCode
