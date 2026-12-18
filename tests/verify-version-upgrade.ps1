[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $OldSetup,
    [Parameter(Mandatory)] [string] $BuildExecutable,
    [Parameter(Mandatory)] [string] $Artifacts
)

$ErrorActionPreference = 'Stop'
$old = Get-Item -LiteralPath $OldSetup
$build = Get-Item -LiteralPath $BuildExecutable
$oldVersion = $old.VersionInfo.ProductVersion
$version = $build.VersionInfo.ProductVersion
if ([version]$version -le [version]$oldVersion) { throw 'The package version must increase for an upgrade' }

$Artifacts = (Resolve-Path -LiteralPath $Artifacts).Path
$evidence = (New-Item -ItemType Directory -Force -Path (Join-Path $Artifacts 'evidence')).FullName
$screenshots = (New-Item -ItemType Directory -Force -Path (Join-Path $Artifacts 'screenshots')).FullName
$suffix = [guid]::NewGuid().ToString('N')
$temp = [IO.Path]::GetFullPath([IO.Path]::GetTempPath())
$install = Join-Path $temp "pmc-install-$suffix"
$scratch = (New-Item -ItemType Directory -Path (Join-Path $temp "pmc-version-$suffix")).FullName
$data = (New-Item -ItemType Directory -Path (Join-Path $scratch 'data')).FullName
$fixture = (New-Item -ItemType Directory -Path (Join-Path $data 'config/projects/synthetic')).FullName
$config = Join-Path $fixture 'config.json'
'{"version":1,"project":"Upgrade verification","services":[{"id":"observe","name":"Loopback example","type":"Native","layer":0,"port":39084,"observe":true}]}' |
    Set-Content -LiteralPath $config -Encoding UTF8
$configHash = (Get-FileHash -LiteralPath $config).Hash
$realKey = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\LocalPulse'
$testKey = "$realKey-pmc-install-$suffix"
$legacyTestKey = "HKCU:\Software\LocalPulse\IsolatedInstallations\pmc-install-$suffix"
$newSetup = Join-Path $Artifacts "pmc-Setup-$version-x64.exe"
$portableArchive = Join-Path $Artifacts "pmc-portable-$version-x64.zip"
$exe = Join-Path $install 'pmc.exe'
$savedPath = $env:Path
$savedTray = $env:LOCALPULSE_NO_TRAY
$owned = $false

function Read-UninstallValues {
    $key = Get-Item -LiteralPath $realKey -ErrorAction SilentlyContinue
    if ($key) { foreach ($name in ($key.GetValueNames() | Sort-Object)) { "$name=$($key.GetValue($name))" } }
}

function Check-Resource([string] $program, [string] $expected) {
    $resource = (Get-Item -LiteralPath $program).VersionInfo
    if ($resource.ProductVersion -ne $expected -or $resource.FileVersion -ne $expected -or
        $resource.ProductVersionRaw -ne [version]("$expected.0") -or $resource.FileVersionRaw -ne [version]("$expected.0")) {
        throw "Unexpected resource version for $([IO.Path]::GetFileName($program))"
    }
}

function Install-Package([string] $setup) {
    $argsList = @('/S', ('/ISOLATED="' + $install + '"'))
    $process = Start-Process -FilePath $setup -ArgumentList $argsList -WindowStyle Hidden -PassThru -Wait
    if ($process.ExitCode -ne 0 -or -not (Test-Path -LiteralPath (Join-Path $install '.pmc-isolated'))) {
        throw "Isolated installer returned $($process.ExitCode)"
    }
    $script:owned = $true
}

function Remove-Package {
    $uninstaller = Join-Path $install 'Uninstall.exe'
    if (-not $script:owned -or -not (Test-Path -LiteralPath $uninstaller)) { return }
    $process = Start-Process -FilePath $uninstaller -ArgumentList '/S' -WindowStyle Hidden -PassThru -Wait
    $elapsed = [Diagnostics.Stopwatch]::StartNew()
    while (((Test-Path -LiteralPath $install) -or (Test-Path -LiteralPath $testKey) -or
        (Test-Path -LiteralPath $legacyTestKey)) -and $elapsed.ElapsedMilliseconds -lt 5000) {
        Start-Sleep -Milliseconds 100
    }
    if ($process.ExitCode -ne 0 -or (Test-Path -LiteralPath $install) -or (Test-Path -LiteralPath $testKey) -or
        (Test-Path -LiteralPath $legacyTestKey)) {
        $remaining = @(Get-ChildItem -LiteralPath $install -Force -ErrorAction SilentlyContinue | Select-Object -ExpandProperty Name)
        throw "Isolated uninstall returned $($process.ExitCode); registry exists = $(Test-Path -LiteralPath $testKey); remaining files = $remaining"
    }
    $script:owned = $false
}

function Check-Registration([string] $expected) {
    $path = $testKey
    if ([version]$expected -lt [version]'0.3.5') {
        $path = $legacyTestKey
    }
    $registration = Get-ItemProperty -LiteralPath $path
    if ($registration.DisplayVersion -ne $expected -or $registration.InstallLocation -ne $install -or
        $registration.DisplayIcon -ne $exe) {
        throw "Unexpected uninstall registration for $expected"
    }
    $registration
}

function Check-Client([string] $program, [string] $expected, [string] $stage) {
    $report = Join-Path $scratch "$stage.json"
    $argsList = @('--isolated', '--data-dir', ('"' + $data + '"'), '--check-config')
    $check = Start-Process -FilePath $program -ArgumentList $argsList -RedirectStandardOutput $report -WindowStyle Hidden -PassThru -Wait
    $result = Get-Content -LiteralPath $report -Raw -Encoding UTF8 | ConvertFrom-Json
    if ($check.ExitCode -ne 0 -or -not $result.ok -or $result.version -ne $expected -or $result.serviceCount -ne 1) {
        throw "$stage failed Qt runtime version or preserved config check"
    }
    if ((Get-FileHash -LiteralPath $config).Hash -ne $configHash) { throw "$stage modified the fixture config" }
    $resource = (Get-Item -LiteralPath $program).VersionInfo
    if ([version]$expected -ge [version]'0.3.4') { Check-Resource $program $expected }
    $registration = if ($stage -ne 'portable' -and [version]$expected -ge [version]'0.3.4') { Check-Registration $expected }
    [pscustomobject]@{
        Stage = $stage; Version = $result.version; ServiceCount = $result.serviceCount; ConfigurationSHA256 = $configHash
        ExecutableSHA256 = (Get-FileHash -LiteralPath $program).Hash
        FileVersion = $resource.FileVersion; ProductVersion = $resource.ProductVersion
        RegisteredVersion = $registration.DisplayVersion
        RegistrationPath = $registration.PSPath
    }
}

Add-Type -AssemblyName System.Drawing
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class PmcWindowCapture {
    [StructLayout(LayoutKind.Sequential)]
    public struct Rect { public int Left, Top, Right, Bottom; }
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr hwnd, out Rect bounds);
    [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr hwnd, IntPtr hdc, uint flags);
}
'@

function Check-Window([string] $program, [string] $title, [string] $capture) {
    $process = Start-Process -FilePath $program -ArgumentList @('--isolated', '--data-dir', ('"' + $data + '"')) -PassThru
    try {
        $time = [Diagnostics.Stopwatch]::StartNew()
        while ($process.MainWindowTitle -ne $title -and -not $process.HasExited -and $time.ElapsedMilliseconds -lt 12000) {
            Start-Sleep -Milliseconds 125
            $process.Refresh()
        }
        if ($process.MainWindowTitle -ne $title) { throw "Expected window '$title', received '$($process.MainWindowTitle)'" }
        if ($capture) {
            $bounds = [PmcWindowCapture+Rect]::new()
            if (-not [PmcWindowCapture]::GetWindowRect($process.MainWindowHandle, [ref]$bounds)) { throw 'Cannot read window bounds' }
            $bitmap = [Drawing.Bitmap]::new(($bounds.Right - $bounds.Left), ($bounds.Bottom - $bounds.Top))
            try {
                $graphics = [Drawing.Graphics]::FromImage($bitmap)
                try {
                    $dc = $graphics.GetHdc()
                    try {
                        if (-not [PmcWindowCapture]::PrintWindow($process.MainWindowHandle, $dc, 2)) { throw 'Cannot capture pmc window' }
                    } finally { $graphics.ReleaseHdc($dc) }
                } finally { $graphics.Dispose() }
                $bitmap.Save((Join-Path $screenshots $capture), [Drawing.Imaging.ImageFormat]::Png)
            } finally { $bitmap.Dispose() }
        }
        "Verified running window '$title'"
    } finally {
        if (-not $process.HasExited) {
            [void]$process.CloseMainWindow()
            if (-not $process.WaitForExit(5000)) { $process.Kill(); $process.WaitForExit() }
        }
    }
}

$realBefore = @(Read-UninstallValues)
$realProcesses = @(Get-Process -Name pmc -ErrorAction SilentlyContinue | Select-Object Id,StartTime)
$results = @()
try {
    $env:Path = "$env:SystemRoot\System32;$env:SystemRoot"
    $env:LOCALPULSE_NO_TRAY = '1'
    Check-Resource $newSetup $version
    $portable = Join-Path $scratch 'portable'
    Expand-Archive -LiteralPath $portableArchive -DestinationPath $portable
    $portableExe = Join-Path $portable 'pmc.exe'
    Check-Resource $portableExe $version
    $results += Check-Client $portableExe $version 'portable'

    Install-Package $old.FullName
    $results += Check-Client $exe $oldVersion 'old-install'
    $oldResource = (Get-Item -LiteralPath $exe).VersionInfo.ProductVersion
    $oldTitle = if ($oldResource -eq $oldVersion -and [version]$oldVersion -ge [version]'0.3.4') { "pmc v$oldVersion" } else { 'pmc' }
    Check-Window $exe $oldTitle ''
    Install-Package $newSetup
    Check-Resource $exe $version
    $results += Check-Client $exe $version 'upgrade'
    Check-Window $exe "pmc v$version" 'pmc-installed-version.png'
    Install-Package $newSetup
    $results += Check-Client $exe $version 'same-package-reinstall'
    Check-Window $exe "pmc v$version" ''
    $expected = (Get-FileHash -LiteralPath $build.FullName).Hash
    if ($results.Where({ $_.Version -eq $version -and $_.ExecutableSHA256 -ne $expected }).Count) { throw 'Release payload differs from the build' }

    Remove-Package
    Install-Package $old.FullName
    $results += Check-Client $exe $oldVersion 'rollback-to-old'
    Check-Window $exe $oldTitle ''
    Remove-Package
    $results | Format-Table Stage,Version,ServiceCount
    $results | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $evidence 'version-upgrade.json') -Encoding UTF8
} finally {
    Remove-Package
    $env:Path = $savedPath
    $env:LOCALPULSE_NO_TRAY = $savedTray
    if (Compare-Object -ReferenceObject (@('baseline') + $realBefore) -DifferenceObject (@('baseline') + @(Read-UninstallValues))) {
        throw 'The real installation uninstall registration changed'
    }
    foreach ($initial in $realProcesses) {
        $current = Get-Process -Id $initial.Id -ErrorAction SilentlyContinue
        if (-not $current -or $current.StartTime -ne $initial.StartTime) { throw 'A pre-existing pmc process changed' }
    }
    $target = (Resolve-Path -LiteralPath $scratch).Path
    if ($target -eq [IO.Path]::GetFullPath((Join-Path $temp "pmc-version-$suffix"))) {
        Remove-Item -LiteralPath $target -Recurse -Force
    }
}
