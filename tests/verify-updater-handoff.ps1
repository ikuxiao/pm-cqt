[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $OldSetup,
    [Parameter(Mandatory)] [string] $NewSetup,
    [Parameter(Mandatory)] [string] $Fixture
)

$ErrorActionPreference = 'Stop'
$oldSetupFile = Get-Item -LiteralPath $OldSetup
$newSetupFile = Get-Item -LiteralPath $NewSetup
$oldVersion = $oldSetupFile.VersionInfo.ProductVersion
$newVersion = $newSetupFile.VersionInfo.ProductVersion
if ([version]$newVersion -le [version]$oldVersion) { throw 'Expected increasing package versions.' }
$temp = [IO.Path]::GetFullPath([IO.Path]::GetTempPath())
$runner = Join-Path $PSHOME 'powershell.exe'
$helper = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../installer/Apply-Update.ps1')).Path
$env:LOCALPULSE_NO_TRAY = '1'
$fixture = (Resolve-Path -LiteralPath $Fixture).Path
$fixtureProcess = $null
$port = 0

function Wait-Until([scriptblock] $Check, [int] $Seconds = 12) {
    $timer = [Diagnostics.Stopwatch]::StartNew()
    do {
        if (& $Check) { return }
        Start-Sleep -Milliseconds 100
    } while ($timer.Elapsed.TotalSeconds -lt $Seconds)
    throw 'Timed out waiting for the isolated process.'
}

function Get-InstalledManager([string] $Path) {
    Get-Process -Name pmc -ErrorAction SilentlyContinue | Where-Object { $_.Path -ieq $Path }
}

try {
    $socket = [Net.Sockets.TcpListener]::new([Net.IPAddress]::Loopback, 0)
    $socket.Start()
    $port = $socket.LocalEndpoint.Port
    $socket.Stop()
    $fixtureProcess = Start-Process -FilePath $fixture -ArgumentList @('serve', $port) -WindowStyle Hidden -PassThru
    Wait-Until { Get-NetTCPConnection -LocalPort $port -State Listen -OwningProcess $fixtureProcess.Id -ErrorAction SilentlyContinue }
    foreach ($scenario in 'upgrade', 'corrupt', 'downgrade', 'rollback', 'locked', 'write-failure') {
        $id = [guid]::NewGuid().ToString('N')
        $install = Join-Path $temp "pmc-install-$id"
        $registry = "HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\LocalPulse-pmc-install-$id"
        $program = Join-Path $install 'pmc.exe'
        $data = (New-Item -ItemType Directory -Path (Join-Path $temp "pmc-handoff-data-$id")).FullName
        $project = (New-Item -ItemType Directory -Path "$data/config/projects/fixture" -Force).FullName
        $configuration = Join-Path $project 'config.json'
        $document = @{
            version = 1
            project = 'Synthetic upgrade verification'
            services = @(@{id='fixture'; name='Loopback fixture'; type='Native'; layer=0; port=$port; observe=$true})
        }
        $document | ConvertTo-Json -Depth 5 | Set-Content -LiteralPath $configuration -Encoding UTF8
        $configHash = (Get-FileHash -LiteralPath $configuration).Hash
        $lock = $null
        try {
            $old = Start-Process -FilePath $oldSetupFile.FullName -ArgumentList @('/S', ('/ISOLATED="' + $install + '"')) -WindowStyle Hidden -Wait -PassThru
            if ($old.ExitCode -ne 0) { throw "Fixture installation failed: $($old.ExitCode)" }
            $manager = Start-Process -FilePath $program -ArgumentList @('--isolated', '--data-dir', ('"' + $data + '"')) -PassThru
            Wait-Until { $manager.Refresh(); $manager.MainWindowHandle -ne [IntPtr]::Zero }
            $stageName = 'pmc-update-' + $id.Substring(0, 6)
            $stage = (New-Item -ItemType Directory -Path (Join-Path $temp $stageName)).FullName
            $receipt = Join-Path $stage 'application-ready.json'
            $selected = if ($scenario -eq 'downgrade') { $oldSetupFile } else { $newSetupFile }
            $setup = Join-Path $stage $selected.Name
            Copy-Item -LiteralPath $selected.FullName -Destination $setup
            $env:PMC_UPDATE_SETUP = $setup
            $env:PMC_UPDATE_APPLICATION = $program
            $env:PMC_UPDATE_DATA = $data
            $env:PMC_UPDATE_VERSION = $selected.VersionInfo.ProductVersion
            $env:PMC_UPDATE_CURRENT = $oldVersion
            $env:PMC_UPDATE_HASH = (Get-FileHash -LiteralPath $setup).Hash
            $env:PMC_UPDATE_PROCESS = $manager.Id.ToString()
            $env:PMC_UPDATE_ISOLATED = '1'
            $env:PMC_UPDATE_LISTEN = '0'
            if ($scenario -eq 'corrupt') { [IO.File]::WriteAllText($setup, 'corrupt') }
            $documentPath = Join-Path $install 'AI-CONFIG.md'
            $documentHash = (Get-FileHash -LiteralPath $documentPath).Hash
            if ($scenario -eq 'locked') {
                $lock = [IO.File]::Open($documentPath, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read)
            }
            if ($scenario -eq 'write-failure') {
                [void](New-Item -ItemType Directory -Path (Join-Path $install 'Invoke-MavenDevelopment.ps1'))
            }
            if ($scenario -eq 'rollback') { '{"version":"0.0.0","pid":0}' | Set-Content -LiteralPath $receipt -Encoding ASCII }
            $timer = [Diagnostics.Stopwatch]::StartNew()
            $handoff = Start-Process -FilePath $runner -ArgumentList @('-NoProfile', '-NonInteractive', '-File', ('"' + $helper + '"'), '-Quiet') `
                -RedirectStandardError (Join-Path $stage 'handoff-error.txt') -WindowStyle Hidden -PassThru
            $null = $handoff.Handle
            if ($scenario -ne 'downgrade' -and !$manager.CloseMainWindow()) { throw 'Could not close the fixture manager.' }
            if (!$handoff.WaitForExit(85000)) { throw 'Update handoff timed out.' }
            $expected = if ($scenario -eq 'upgrade') { $newVersion } else { $oldVersion }
            $expectedExit = if ($scenario -eq 'upgrade') { 0 } else { 1 }
            $installed = (Get-Item -LiteralPath $program).VersionInfo.ProductVersion
            $registered = (Get-ItemProperty -LiteralPath $registry).DisplayVersion
            if ($handoff.ExitCode -ne $expectedExit -or $installed -ne $expected -or $registered -ne $expected) {
                throw "Unexpected $scenario result: exit $($handoff.ExitCode), application $installed, registry $registered. See $stage\handoff-error.txt."
            }
            Wait-Until { Get-InstalledManager $program }
            $reopened = @(Get-InstalledManager $program)
            if ($reopened.Count -ne 1 -or ($scenario -eq 'downgrade') -ne ($reopened[0].Id -eq $manager.Id)) {
                throw "Manager process identity check failed for $scenario."
            }
            if ($scenario -eq 'upgrade') {
                $ready = Get-Content -LiteralPath $receipt -Raw | ConvertFrom-Json
                if ($ready.version -ne $expected -or $ready.pid -ne $reopened[0].Id) { throw 'Invalid window receipt.' }
            }
            if ((Get-FileHash -LiteralPath $configuration).Hash -ne $configHash -or
                !(Get-NetTCPConnection -LocalPort $port -State Listen -OwningProcess $fixtureProcess.Id -ErrorAction SilentlyContinue)) {
                throw "Fixture configuration or service unexpectedly changed in $scenario."
            }
            $diagnostic = Get-Content -LiteralPath (Join-Path $stage 'handoff-error.txt') -Raw
            if ($scenario -eq 'locked' -and ($diagnostic -notmatch 'installation file is in use or not writable: AI-CONFIG.md' -or
                (Get-FileHash -LiteralPath $documentPath).Hash -ne $documentHash)) {
                throw 'The updater did not preserve the locked installation.'
            }
            if ($scenario -in 'rollback', 'write-failure' -and ($diagnostic -notmatch 'Previous installation restored at:' -or
                (Get-FileHash -LiteralPath $documentPath).Hash -ne $documentHash)) {
                throw 'The updater did not report and verify restoration.'
            }
            [pscustomobject]@{ scenario=$scenario; durationMs=$timer.ElapsedMilliseconds; exitCode=$handoff.ExitCode;
                version=$installed; configPreserved=$true; listenerPreserved=$true; evidence=$stage } | ConvertTo-Json -Compress
        } finally {
            if ($lock) { $lock.Dispose() }
            foreach ($running in Get-InstalledManager $program) {
                if ($running.CloseMainWindow()) { [void]$running.WaitForExit(3500) }
                if (!$running.HasExited) { $running.Kill(); [void]$running.WaitForExit(3500) }
            }
            $uninstall = Join-Path $install 'Uninstall.exe'
            if (Test-Path -LiteralPath $uninstall) { Start-Process -FilePath $uninstall -ArgumentList '/S' -WindowStyle Hidden -Wait }
        }
    }
} finally {
    if ($fixtureProcess -and !$fixtureProcess.HasExited) { $fixtureProcess.Kill() }
}
