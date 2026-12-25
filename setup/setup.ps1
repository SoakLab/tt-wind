# SPDX-License-Identifier: Apache-2.0
<#
.SYNOPSIS
    Installs or removes the tt-wind driver that build.ps1 made.
.DESCRIPTION
    Start it through the .cmd files next to it; they ask for administrator
    rights. Each run writes log-<step>-<time>.txt in this folder.

    prepare        trusts the driver's certificate and turns on test signing
    install        installs the driver and asks the card for its status
    coreisolation  turns off Memory Integrity, if it keeps the driver out
    undo           removes the driver and restores the settings changed above
#>
param([Parameter(Mandatory)][ValidateSet('prepare', 'install', 'coreisolation', 'undo')][string]$Step)
$ErrorActionPreference = 'Stop'

$cer     = "$PSScriptRoot\driver-sign.cer"
$tool    = "$PSScriptRoot\ttwind-info.exe"
$state   = "$PSScriptRoot\state.json"
$subject = 'CN=tt-wind local test signing'
$stores  = 'Cert:\LocalMachine\Root', 'Cert:\LocalMachine\TrustedPublisher'
$hvci    = 'HKLM:\SYSTEM\CurrentControlSet\Control\DeviceGuard\Scenarios\HypervisorEnforcedCodeIntegrity'
$korean  = (Get-WinUserLanguageList)[0].LanguageTag -like 'ko*'

function Say([string]$English, [string]$Korean) {
    if ($script:korean) { $Korean } else { $English }
}
function Get-Card {
    Get-PnpDevice -PresentOnly | Where-Object { $_.InstanceId -like 'PCI\VEN_1E52&DEV_B140*' }
}
function Test-SigningOn {
    (Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Control').SystemStartOptions -match 'TESTSIGNING'
}
function Get-Hvci {
    (Get-ItemProperty $hvci -ErrorAction SilentlyContinue).Enabled
}
# Remembers the original settings once, for undo.
function Save-State {
    if (-not (Test-Path $state)) {
        @{ TestSigningWasOn = [bool](Test-SigningOn); CoreIsolationWas = (Get-Hvci) } | ConvertTo-Json | Set-Content $state -Encoding UTF8
    }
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
    bcdedit /set '{current}' testsigning $Value | Out-Host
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

$me = New-Object Security.Principal.WindowsPrincipal ([Security.Principal.WindowsIdentity]::GetCurrent())
if (-not $me.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw (Say 'Run this as administrator, through the .cmd files.' '관리자 권한이 필요합니다. 같은 폴더의 .cmd 파일로 실행하세요.')
}

Start-Transcript -Path ("$PSScriptRoot\log-{0}-{1}.txt" -f $Step, (Get-Date -Format 'yyyyMMdd-HHmmss')) | Out-Null
try {
    if ($Step -eq 'prepare') {
        if (-not (Get-Card)) {
            throw (Say 'No Blackhole card found (VEN_1E52, DEV_B140).' 'Blackhole 카드(VEN_1E52, DEV_B140)가 보이지 않습니다.')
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
        foreach ($store in $stores) { Import-Certificate -FilePath $cer -CertStoreLocation $store | Out-Null }
        Set-TestSigning on
        Write-Host (Say "`nReady. Restart the PC (Restart, not Shut down), then run 2_install.cmd." "`n준비가 끝났습니다. PC를 '다시 시작'한 뒤 2_install.cmd 를 실행하세요. '시스템 종료'로 껐다 켜면 적용되지 않습니다.") -ForegroundColor Green
    }

    if ($Step -eq 'install') {
        if (-not (Test-SigningOn)) {
            throw (Say 'Test signing is not active yet. Run 1_prepare.cmd and restart the PC first (Restart, not Shut down).' `
                       "테스트 서명 모드가 아직 적용되지 않았습니다. 1_prepare.cmd 를 실행한 뒤 PC를 '다시 시작'하세요. '시스템 종료'로 껐다 켜면 적용되지 않습니다.")
        }
        $thumbprint = (New-Object Security.Cryptography.X509Certificates.X509Certificate2 $cer).Thumbprint
        if ($stores | Where-Object { -not (Test-Path "$_\$thumbprint") }) {
            throw (Say 'This build is not trusted yet: the driver was rebuilt. Run 1_prepare.cmd again.' `
                       '드라이버를 새로 만든 뒤라 아직 신뢰하도록 등록되지 않았습니다. 1_prepare.cmd 를 다시 실행하세요.')
        }
        pnputil /add-driver "$PSScriptRoot\driver\ttwind.inf" /install | Out-Host
        Write-Host "pnputil exit code: $LASTEXITCODE"
        Start-Sleep -Seconds 5
        $card = Get-Card
        $card | Format-List FriendlyName, Status, Problem, InstanceId | Out-Host
        if ($card -and $card.Status -eq 'OK') {
            $codes = @(Show-Info) + (Show-Info 'arcstatus') + (Show-Info 'sysmem')
            if ($codes | Where-Object { $_ -ne 0 }) {
                Write-Warning (Say 'The driver loaded, but the card did not answer as expected. See the exit codes above.' `
                                   '드라이버는 올라왔지만 카드가 예상대로 응답하지 않았습니다. 위에서 exit code 가 0이 아닌 항목을 확인하세요.')
            } else {
                Write-Host (Say "`nThe driver is installed and the card answers." "`n드라이버가 설치되었고 카드도 정상으로 응답합니다.") -ForegroundColor Green
            }
        } else {
            Get-WinEvent -LogName 'Microsoft-Windows-CodeIntegrity/Operational' -MaxEvents 20 -ErrorAction SilentlyContinue |
                Where-Object { $_.Message -match 'ttwind' } | Format-List TimeCreated, Id, Message | Out-Host
            Write-Warning (Say 'The driver did not load. If the messages above name ttwind.sys, Memory Integrity may be blocking it: see 3_core_isolation_off.cmd.' `
                               '드라이버가 올라오지 않았습니다. 바로 위에 ttwind.sys 를 막았다는 기록이 있으면 메모리 무결성 때문일 수 있습니다. 그때만 3_core_isolation_off.cmd 를 쓰세요.')
        }
    }

    if ($Step -eq 'coreisolation') {
        if ((Get-Hvci) -ne 1) {
            throw (Say 'Memory Integrity is already off. Nothing was changed.' '메모리 무결성은 이미 꺼져 있습니다. 바꾼 것이 없습니다.')
        }
        Save-State
        Set-ItemProperty $hvci -Name Enabled -Value 0 -Type DWord
        Write-Host (Say "`nMemory Integrity is off. Restart the PC (Restart, not Shut down), then run 2_install.cmd again." `
                        "`n메모리 무결성을 껐습니다. PC를 '다시 시작'한 뒤 2_install.cmd 를 다시 실행하세요. '시스템 종료'로 껐다 켜면 적용되지 않습니다.") -ForegroundColor Green
    }

    if ($Step -eq 'undo') {
        foreach ($driver in (Get-WindowsDriver -Online | Where-Object { $_.OriginalFileName -match '\\ttwind\.inf_' })) {
            pnputil /delete-driver $driver.Driver /uninstall /force | Out-Host
        }
        foreach ($store in $stores) { Get-ChildItem $store | Where-Object Subject -eq $subject | Remove-Item }
        if (Test-Path $state) {
            $old = Get-Content $state -Raw -Encoding UTF8 | ConvertFrom-Json
            if ($old.CoreIsolationWas -eq 1 -and (Get-Hvci) -ne 1) {
                Set-ItemProperty $hvci -Name Enabled -Value 1 -Type DWord
            }
            if (-not $old.TestSigningWasOn) {
                Assert-BitLockerOff
                Set-TestSigning off
            }
        } else {
            Write-Warning (Say 'state.json is missing, so test signing and Memory Integrity were left as they are.' `
                               '처음 상태를 적어 둔 state.json 이 없어 테스트 서명과 메모리 무결성은 그대로 두었습니다.')
        }
        Write-Host (Say "`nRemoved. Restart the PC to finish." "`n되돌렸습니다. PC를 다시 시작하면 모두 적용됩니다.") -ForegroundColor Green
    }
} catch {
    Write-Host (Say "`nStopped: $_" "`n중단됨: $_") -ForegroundColor Red
} finally {
    Stop-Transcript | Out-Null
}
