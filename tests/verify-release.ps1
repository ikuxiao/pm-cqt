[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $Build,
    [Parameter(Mandatory)] [string] $Artifacts,
    [Parameter(Mandatory)] [string] $Toolchain,
    [Parameter(Mandatory)] [string] $Pmg,
    [Parameter(Mandatory)] [string] $PmgAgent,
    [ValidatePattern('^\d+\.\d+\.\d+$')] [string] $Version
)

$ErrorActionPreference = 'Stop'
$Build = (Resolve-Path -LiteralPath $Build).Path
$builtVersion = (Get-Item -LiteralPath (Join-Path $Build 'pmc.exe')).VersionInfo.ProductVersion
if ($builtVersion -notmatch '^\d+\.\d+\.\d+$' -or ($Version -and $Version -ne $builtVersion)) {
    throw 'The requested package version does not match the build version'
}
$Version = $builtVersion
$Artifacts = (Resolve-Path -LiteralPath $Artifacts).Path
$Toolchain = (Resolve-Path -LiteralPath $Toolchain).Path
$Pmg = (Resolve-Path -LiteralPath $Pmg).Path
$PmgAgent = (Resolve-Path -LiteralPath $PmgAgent).Path
$evidence = (New-Item -ItemType Directory -Path (Join-Path $Artifacts 'evidence') -Force).FullName
$temp = [IO.Path]::GetFullPath([IO.Path]::GetTempPath())
$suffix = [guid]::NewGuid().ToString('N')
$scratch = (New-Item -ItemType Directory -Path (Join-Path $temp "pmc-verify-$suffix")).FullName
$installed = Join-Path $temp "pmc-install-$suffix"
$setup = Join-Path $Artifacts "pmc-Setup-$Version-x64.exe"
$zip = Join-Path $Artifacts "pmc-portable-$Version-x64.zip"
$portable = Join-Path $scratch 'portable'
$registry = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\LocalPulse'

function Get-LegacyState {
    $entry = Get-Item -LiteralPath $registry -ErrorAction SilentlyContinue
    $registration = if ($entry) {
        foreach ($name in ($entry.GetValueNames() | Sort-Object)) {
            "$name=$($entry.GetValue($name))"
        }
    }
    $processes = foreach ($process in (Get-Process -Name LocalPulse -ErrorAction SilentlyContinue | Sort-Object Id)) {
        "$($process.Id)=$($process.StartTime.ToFileTimeUtc())"
    }
    $legacyBinary = if ($entry -and $entry.GetValue('InstallLocation')) {
        $path = Join-Path $entry.GetValue('InstallLocation') 'LocalPulse.exe'
        if (Test-Path -LiteralPath $path -PathType Leaf) { (Get-FileHash -LiteralPath $path).Hash }
    }
    return @($registration) + @($processes) + @($legacyBinary)
}

function Invoke-PmcSmoke([string] $Program, [string] $Name) {
    $data = (New-Item -ItemType Directory -Path (Join-Path $scratch "$Name-data")).FullName
    $args = @('--isolated', '--data-dir', ('"' + $data + '"'))
    $checkOutput = Join-Path $evidence "$Name-check.json"
    $check = Start-Process -FilePath $Program -ArgumentList ($args + '--check-config') `
        -RedirectStandardOutput $checkOutput -WindowStyle Hidden -PassThru -Wait
    if ($check.ExitCode -ne 0 -or -not (Get-Content -LiteralPath $checkOutput -Raw | ConvertFrom-Json).ok) {
        throw "$Name configuration check failed with exit code $($check.ExitCode)"
    }
    $smoke = Start-Process -FilePath $Program -ArgumentList ($args + '--smoke-test') -WindowStyle Hidden -PassThru -Wait
    if ($smoke.ExitCode -ne 0) { throw "$Name GUI startup failed with exit code $($smoke.ExitCode)" }
    "$Name configuration and Windows GUI startup passed"
}

$legacyBefore = @(Get-LegacyState)
$savedPath = $env:Path
$savedScreenshots = $env:LOCALPULSE_SCREENSHOTS
$savedPmc = $env:PMC_INTEROP_PMC
$savedPmg = $env:PMC_INTEROP_PMG
$savedAgent = $env:PMC_INTEROP_AGENT
$installedByTest = $false
try {
    Expand-Archive -LiteralPath $zip -DestinationPath $portable
    $setupProcess = Start-Process -FilePath $setup -ArgumentList @('/S', ('/ISOLATED="' + $installed + '"')) `
        -WindowStyle Hidden -PassThru -Wait
    $installedByTest = Test-Path -LiteralPath (Join-Path $installed '.pmc-isolated') -PathType Leaf
    if ($setupProcess.ExitCode -ne 0 -or -not $installedByTest) {
        throw "Isolated installation failed with exit code $($setupProcess.ExitCode)"
    }
    'Isolated installation passed'
    $builtExe = Join-Path $Build 'pmc.exe'
    $installedExe = Join-Path $installed 'pmc.exe'
    $portableExe = Join-Path $portable 'pmc.exe'
    $expected = (Get-FileHash -LiteralPath $builtExe).Hash
    foreach ($payload in @($installedExe, $portableExe)) {
        if ((Get-FileHash -LiteralPath $payload).Hash -ne $expected) { throw "Binary hash mismatch for $payload" }
    }
    foreach ($location in @($portable, $installed)) {
        $private = Get-ChildItem -LiteralPath $location -Recurse -File | Where-Object {
            $_.Extension -in '.pem', '.key', '.pfx' -or $_.Name -in 'listener.json', 'connections.json', 'pmc-remote-tasks.json', 'projects.json'
        }
        if ($private) { throw "Unexpected configuration or identity material in $location" }
    }
    $hashes = Get-FileHash -LiteralPath @($setup, $zip, $builtExe, $portableExe, $installedExe, $Pmg, $PmgAgent)
    $hashes | ForEach-Object { "$($_.Hash)  $($_.Path)" } | Set-Content -LiteralPath (Join-Path $evidence 'SHA256SUMS.txt') -Encoding ASCII
    "Build, installed and portable pmc.exe SHA-256 $expected"

    $env:Path = "$env:SystemRoot\System32;$env:SystemRoot"
    Invoke-PmcSmoke $installedExe 'installed'
    Invoke-PmcSmoke $portableExe 'portable'

    $bin = Join-Path $Toolchain 'bin'
    $env:Path = "$bin;$savedPath"
    $env:LOCALPULSE_SCREENSHOTS = Join-Path $Artifacts 'screenshots'
    & (Join-Path $bin 'ctest.exe') --test-dir $Build --output-on-failure *> (Join-Path $evidence 'ctest.txt')
    $testExit = $LASTEXITCODE
    Get-Content -LiteralPath (Join-Path $evidence 'ctest.txt')
    if ($testExit -ne 0) { throw "CTest failed with exit code $testExit" }

    $env:PMC_INTEROP_PMC = $installedExe
    $env:PMC_INTEROP_PMG = $Pmg
    $env:PMC_INTEROP_AGENT = $PmgAgent
    $interopLog = Join-Path $evidence 'interop.txt'
    $run = Start-Process -FilePath (Join-Path $Build 'pmc_remote_tests.exe') `
        -ArgumentList @('goInteroperability', '-platform', 'windows', '-o', ('"' + $interopLog + ',txt"'), '-v2') `
        -WindowStyle Hidden -PassThru -Wait
    Get-Content -LiteralPath $interopLog | Select-String 'PASS|FAIL|QWARN|Totals'
    if ($run.ExitCode -ne 0) { throw "Bidirectional tests failed with exit code $($run.ExitCode)" }
    if ((Get-FileHash -LiteralPath $Pmg).Hash -ne $hashes[-2].Hash -or
        (Get-FileHash -LiteralPath $PmgAgent).Hash -ne $hashes[-1].Hash) { throw 'A Go peer binary changed during the run' }
}
finally {
    $env:Path = $savedPath
    $env:LOCALPULSE_SCREENSHOTS = $savedScreenshots
    $env:PMC_INTEROP_PMC = $savedPmc
    $env:PMC_INTEROP_PMG = $savedPmg
    $env:PMC_INTEROP_AGENT = $savedAgent
    if ($installedByTest) {
        $uninstaller = Join-Path $installed 'Uninstall.exe'
        $remove = Start-Process -FilePath $uninstaller -ArgumentList '/S' -WindowStyle Hidden -PassThru -Wait
        if ($remove.ExitCode -ne 0 -or (Test-Path -LiteralPath $installed)) {
            throw "Isolated uninstall failed with exit code $($remove.ExitCode); inspect $installed"
        }
        'Isolated uninstall passed'
    }
    if (Compare-Object -ReferenceObject (@('baseline') + $legacyBefore) -DifferenceObject (@('baseline') + @(Get-LegacyState))) {
        throw 'The legacy installation registration, executable or running process changed during verification'
    }
    'Legacy installation registration, executable and process identities unchanged'
    $resolved = (Resolve-Path -LiteralPath $scratch).Path
    if ($resolved -eq [IO.Path]::GetFullPath((Join-Path $temp "pmc-verify-$suffix"))) {
        Remove-Item -LiteralPath $resolved -Recurse -Force
    }
}
