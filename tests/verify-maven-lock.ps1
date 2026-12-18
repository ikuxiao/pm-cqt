[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $Pmc,
    [Parameter(Mandatory)] [string] $PmgAgent
)

$ErrorActionPreference = 'Stop'
$Pmc = (Resolve-Path -LiteralPath $Pmc).Path
$PmgAgent = (Resolve-Path -LiteralPath $PmgAgent).Path
$sandbox = (New-Item -ItemType Directory -Path (Join-Path ([IO.Path]::GetTempPath()) ('pm-lock-test-' + [guid]::NewGuid().ToString('N')))).FullName
$lockDir = Join-Path $sandbox 'locks'
$reactor = (New-Item -ItemType Directory -Path (Join-Path $sandbox 'reactor mixed')).FullName
$other = (New-Item -ItemType Directory -Path (Join-Path $sandbox 'other')).FullName
$alias = (New-Item -ItemType Junction -Path (Join-Path $sandbox 'alias') -Target $reactor).FullName
$previous = $env:PM_MAVEN_LOCK_DIRECTORY
$env:PM_MAVEN_LOCK_DIRECTORY = $lockDir
$processes = [Collections.Generic.List[Diagnostics.Process]]::new()

function Start-Probe([string] $Program, [string] $Root, [int] $Hold, [string] $Name) {
    $stdout = Join-Path $sandbox "$Name.out"
    $stderr = Join-Path $sandbox "$Name.err"
    $arguments = if ($Program -eq $Pmc) {
        "--test-maven-lock `"$Root`" --hold-ms $Hold"
    } else {
        "maven-lock-probe -root `"$Root`" -lock-dir `"$lockDir`" -hold ${Hold}ms"
    }
    $process = Start-Process -FilePath $Program -ArgumentList $arguments -RedirectStandardOutput $stdout -RedirectStandardError $stderr -WindowStyle Hidden -PassThru
    $null = $process.Handle
    $processes.Add($process)
    @{ Process = $process; Output = $stdout; Errors = $stderr }
}

function Require-Exit($Probe, [int] $Expected) {
    if (!$Probe.Process.WaitForExit(15000) -or $Probe.Process.ExitCode -ne $Expected) {
        throw "Probe exit $($Probe.Process.ExitCode), expected $Expected. stdout: $(Get-Content -LiteralPath $Probe.Output -Raw -ErrorAction SilentlyContinue), stderr: $(Get-Content -LiteralPath $Probe.Errors -Raw -ErrorAction SilentlyContinue)"
    }
}

function Require-Acquisition($Probe) {
    $timer = [Diagnostics.Stopwatch]::StartNew()
    do {
        if ((Get-Content -LiteralPath $Probe.Output -Raw -ErrorAction SilentlyContinue) -match 'acquired') { return }
        Start-Sleep -Milliseconds 30
    } until ($Probe.Process.HasExited -or $timer.ElapsedMilliseconds -ge 6000)
    throw "Lock holder did not report acquisition: $(Get-Content -LiteralPath $Probe.Errors -Raw -ErrorAction SilentlyContinue)"
}

try {
    $cpp = Start-Probe $Pmc $reactor 7000 'pmc-holds'
    Require-Acquisition $cpp
    Require-Exit (Start-Probe $PmgAgent $alias 0 'pmg-conflict') 1
    Require-Exit (Start-Probe $PmgAgent $other 0 'pmg-other') 0
    if ($cpp.Process.HasExited) { throw 'PMC released the first lock before the contender checks ended' }
    Stop-Process -Id $cpp.Process.Id -Force
    $null = $cpp.Process.WaitForExit(5000)

    $go = Start-Probe $PmgAgent $alias 7000 'pmg-holds'
    Require-Acquisition $go
    Require-Exit (Start-Probe $Pmc $reactor 0 'pmc-conflict') 1
    Require-Exit (Start-Probe $Pmc $other 0 'pmc-other') 0
    if ($go.Process.HasExited) { throw 'PMG released the lock before the contender checks ended' }
    Stop-Process -Id $go.Process.Id -Force
    $null = $go.Process.WaitForExit(5000)
    Require-Exit (Start-Probe $Pmc $alias 0 'pmc-after') 0

    $cppKey = (Get-Content -LiteralPath $cpp.Output -Raw | ConvertFrom-Json).key
    $goKey = ((Get-Content -LiteralPath $go.Output -Raw).Trim() -split ' ')[-1]
    if ($goKey -cne "$cppKey.lock") { throw 'Canonical lock keys differ' }
    if (!(Test-Path -LiteralPath (Join-Path $lockDir $goKey))) { throw 'Persistent lock file was removed' }
    "PASS PMC and PMG agree on $goKey"
    'PASS both contention directions, junction alias, distinct roots, and abnormal release'
} finally {
    foreach ($process in $processes) {
        if (!$process.HasExited) { Stop-Process -Id $process.Id -Force }
    }
    $env:PM_MAVEN_LOCK_DIRECTORY = $previous
    [IO.Directory]::Delete($alias)
}
