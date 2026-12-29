# SPDX-License-Identifier: Apache-2.0
<#
.SYNOPSIS
    Tests and builds tt-smi into build\tt-smi: tt-smi.exe and THIRD-PARTY.txt, the licences of what is in it.
.DESCRIPTION
    Needs Rust (https://rustup.rs) and the Visual Studio 2022 Build Tools. setup\build.ps1 -TtSmi build\tt-smi
    then puts the folder into the setup program.
#>
param([int]$Jobs = [Environment]::ProcessorCount)
$ErrorActionPreference = 'Stop'

function Invoke-Cargo([string[]]$Arguments) {
    & cargo @Arguments
    if ($LASTEXITCODE -ne 0) { throw "cargo $($Arguments[0]) failed with exit code $LASTEXITCODE" }
}

$target = 'x86_64-pc-windows-msvc'
$out = "$(Split-Path -Parent (Split-Path -Parent $PSScriptRoot))\build"
Push-Location $PSScriptRoot # cargo reads .cargo\config.toml from here
try {
    [Console]::OutputEncoding = [Text.Encoding]::UTF8
    Invoke-Cargo 'test', '--locked', '--jobs', $Jobs, '--target', $target
    # Without this the program names the folders of the PC that built it, and with them the account.
    $cargoHome = if ($env:CARGO_HOME) { $env:CARGO_HOME } else { "$env:USERPROFILE\.cargo" }
    $flags = "--remap-path-prefix=$cargoHome=cargo", "--remap-path-prefix=$(& rustc --print sysroot)=rust", "--remap-path-prefix=$PSScriptRoot=tt-smi", '-Clink-arg=/PDBALTPATH:%_PDB%'
    $flags = ($flags | ForEach-Object { "'$_'" }) -join ', '   # single quotes: TOML takes the backslashes as they are
    Invoke-Cargo '--config', "target.$target.rustflags=[$flags]", 'build', '--release', '--locked', '--jobs', $Jobs, '--target', $target
    $exe = [Text.Encoding]::ASCII.GetString([IO.File]::ReadAllBytes((Get-ChildItem "$out\cargo\$target\release\tt-smi.exe").FullName))
    if ($exe.Contains($env:USERPROFILE)) { throw 'tt-smi.exe still names the folder of the account' }

    # ---- licences of the libraries ----
    $used = Invoke-Cargo 'tree', '--locked', '--edges', 'normal', '--target', $target, '--prefix', 'none', '--format', '{p}' |
        ForEach-Object { ($_ -split ' ')[0, 1] -join ' ' } | Sort-Object -Unique
    $packages = (Invoke-Cargo 'metadata', '--locked', '--format-version', '1', '--filter-platform', $target | ConvertFrom-Json).packages |
        Where-Object { $_.source -and $used -contains "$($_.name) v$($_.version)" } | Sort-Object name, version
    $parts = foreach ($package in $packages) {
        $files = Get-ChildItem (Split-Path $package.manifest_path) -File | Where-Object Name -match '^(LICEN[CS]E|COPYING|NOTICE|UNLICENSE)'
        if (-not $files) { throw "No licence found for $($package.name)" }
        [pscustomobject]@{ Title = "$($package.name) $($package.version)  ($($package.license))  $($package.repository)"; Files = $files }
    }
    $rust = "$(& rustc --print sysroot)\share\doc\rust\licenses"
    $parts = @($parts) + [pscustomobject]@{
        Title = "The Rust standard library, $(& rustc --version)  (MIT OR Apache-2.0)  https://www.rust-lang.org"
        Files = Get-ChildItem $rust -File | Where-Object Name -match '^(MIT|Apache-2\.0)\.txt$'
    }
    if ($parts[-1].Files.Count -ne 2) { throw "No licence of Rust found in $rust" }
} finally { Pop-Location }

$line = '=' * 78
$text = @('tt-smi for tt-wind (Apache-2.0, see LICENSE.txt) contains these libraries, each under its own licence.',
    'They come without warranty.', '') + ($parts | ForEach-Object { "- $($_.Title)" })
foreach ($part in $parts) {
    $text += '', $line, $part.Title, $line
    foreach ($file in $part.Files) { $text += '', [IO.File]::ReadAllText($file.FullName).Trim() }
}
New-Item -ItemType Directory -Force "$out\tt-smi" | Out-Null
Copy-Item "$out\cargo\$target\release\tt-smi.exe" "$out\tt-smi"
[IO.File]::WriteAllLines("$out\tt-smi\THIRD-PARTY.txt", $text)
Write-Host "`nDone: $out\tt-smi, with the licences of $($parts.Count) libraries" -ForegroundColor Green
