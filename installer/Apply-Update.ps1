param([switch] $Quiet)

$ErrorActionPreference = 'Stop'

$setup = $env:PMC_UPDATE_SETUP
$application = $env:PMC_UPDATE_APPLICATION
$dataDirectory = $env:PMC_UPDATE_DATA
$version = [version]$env:PMC_UPDATE_VERSION
$currentVersion = [version]$env:PMC_UPDATE_CURRENT
$expectedHash = $env:PMC_UPDATE_HASH
$managerId = [int]$env:PMC_UPDATE_PROCESS
$isolated = $env:PMC_UPDATE_ISOLATED -eq '1'
$listen = $env:PMC_UPDATE_LISTEN -eq '1'
foreach ($name in 'SETUP','APPLICATION','DATA','VERSION','CURRENT','HASH','PROCESS','ISOLATED','LISTEN') {
    Remove-Item -LiteralPath "Env:PMC_UPDATE_$name" -ErrorAction SilentlyContinue
}

$temp = [IO.Path]::GetFullPath([IO.Path]::GetTempPath()).TrimEnd('\')
$stage = [IO.Path]::GetFullPath((Split-Path -Parent $setup))
$installation = [IO.Path]::GetFullPath((Split-Path -Parent $application))
$installParent = Split-Path -Parent $installation
$installName = Split-Path -Leaf $installation
$scratchName = Split-Path -Leaf $stage
$registeredKey = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\LocalPulse'
if ($isolated) { $registeredKey += "-$installName" }
$backup = Join-Path $installParent (".$installName-backup-$scratchName")
$partial = Join-Path $installParent (".$installName-incomplete-$scratchName")
$receipt = Join-Path $stage 'application-ready.json'
$canReopen = $false
$installStarted = $false
$restored = $false
$started = $null

function Version-Of([string]$program) {
    [version](Get-Item -LiteralPath $program).VersionInfo.ProductVersion
}

function Start-Manager([bool]$checkReady) {
    $launchArgs = @('--data-dir', ('"' + $dataDirectory + '"'))
    if ($isolated) { $launchArgs += '--isolated' }
    if ($listen) { $launchArgs += '--listen' }
    if ($checkReady) { $launchArgs += @('--update-receipt', ('"' + $receipt + '"')) }
    Start-Process -FilePath $application -ArgumentList $launchArgs -WorkingDirectory $installation -PassThru
}

try {
    if ((Split-Path -Parent $stage) -ine $temp -or $scratchName -cnotmatch '^pmc-update-[a-zA-Z0-9]{6}$' -or
        (Split-Path -Leaf $setup) -cne "pmc-Setup-$version-x64.exe" -or
        (Split-Path -Leaf $application) -ine 'pmc.exe' -or $currentVersion -ge $version -or
        $expectedHash -notmatch '^[a-f0-9]{64}$' -or
        ((Get-Item -LiteralPath $stage -Force).Attributes -band [IO.FileAttributes]::ReparsePoint)) {
        throw 'The update staging directory or version is invalid.'
    }
    if ($isolated -and ($installParent -ine $temp -or $installName -notmatch '^pmc-install-[a-zA-Z0-9-]+$' -or
        !(Test-Path -LiteralPath (Join-Path $installation '.pmc-isolated') -PathType Leaf))) {
        throw 'The isolated installation path is invalid.'
    }
    $registered = Get-ItemProperty -LiteralPath $registeredKey
    if ($registered.InstallLocation -ine $installation -or [version]$registered.DisplayVersion -ne $currentVersion -or
        (Version-Of $application) -ne $currentVersion) {
        throw 'The existing pmc installation no longer matches.'
    }
    $manager = Get-Process -Id $managerId -ErrorAction SilentlyContinue
    if ($manager -and ($manager.Path -ine $application -or !$manager.WaitForExit(60000))) {
        throw 'The running pmc manager did not exit.'
    }
    $canReopen = $true
    $dataRoot = [IO.Path]::GetFullPath($dataDirectory).TrimEnd('\')
    if (!(Test-Path -LiteralPath $dataRoot -PathType Container) -or $dataRoot -ieq $installation -or
        $dataRoot.StartsWith($installation + '\', [StringComparison]::OrdinalIgnoreCase)) {
        throw 'The update requires a data directory outside the installation.'
    }
    if ((Get-Item -LiteralPath $setup -Force).Attributes -band [IO.FileAttributes]::ReparsePoint) {
        throw 'The installer is a filesystem link.'
    }
    if ((Get-FileHash -LiteralPath $setup -Algorithm SHA256).Hash -ine $expectedHash -or (Version-Of $setup) -ne $version) {
        throw 'Installer integrity or product version check failed.'
    }
    if ((Test-Path -LiteralPath $backup) -or (Test-Path -LiteralPath $partial) -or
        ((Get-Item -LiteralPath $installation -Force).Attributes -band [IO.FileAttributes]::ReparsePoint) -or
        (Get-ChildItem -LiteralPath $installation -Recurse -Force -Attributes ReparsePoint | Select-Object -First 1)) {
        throw 'The installation contains a link or a recovery directory already exists.'
    }
    foreach ($file in Get-ChildItem -LiteralPath $installation -Recurse -Force -File) {
        try {
            $stream = [IO.File]::Open($file.FullName, [IO.FileMode]::Open,
                [IO.FileAccess]::ReadWrite, [IO.FileShare]::None)
            $stream.Dispose()
        } catch {
            throw "Cannot update while an installation file is in use or not writable: $($file.Name)"
        }
    }
    Copy-Item -LiteralPath $installation -Destination $backup -Recurse -Force
    if ((Version-Of (Join-Path $backup 'pmc.exe')) -ne $currentVersion) {
        throw 'The installation backup could not be verified.'
    }
    $flags = @('/S')
    if ($isolated) { $flags += ('/ISOLATED="' + $installation + '"') }
    $installStarted = $true
    $installer = Start-Process -FilePath $setup -ArgumentList $flags -WindowStyle Hidden -Wait -PassThru
    if ($installer.ExitCode -eq 2) {
        $installStarted = $false
        $canReopen = $false
        throw 'Another manager or installer acquired the installation lock.'
    }
    if ($installer.ExitCode -ne 0 -or (Version-Of $application) -ne $version -or
        [version](Get-ItemProperty -LiteralPath $registeredKey).DisplayVersion -ne $version) {
        throw "Installer exit code: $($installer.ExitCode). The new version could not be confirmed."
    }
    $started = Start-Manager $true
    $canReopen = $false
    $timer = [Diagnostics.Stopwatch]::StartNew()
    do {
        if ($started.HasExited) {
            $canReopen = $true
            throw 'The updated pmc window exited before it was ready.'
        }
        if (Test-Path -LiteralPath $receipt -PathType Leaf) {
            $ready = Get-Content -LiteralPath $receipt -Raw -Encoding UTF8 | ConvertFrom-Json
            if ([version]$ready.version -eq $version -and $ready.pid -eq $started.Id) {
                try { [IO.File]::Delete($setup) } catch { Write-Warning 'The verified installer was retained in the temporary directory.' }
                exit 0
            }
            throw 'The updated application reported a different version.'
        }
        Start-Sleep -Milliseconds 200
    } while ($timer.ElapsedMilliseconds -lt 25000)
    throw 'The updated process started, but its window did not report ready.'
} catch {
    $reason = $_.Exception.Message
    if ($started) {
        try {
            if (!$started.HasExited) {
                $started.Kill()
                if (!$started.WaitForExit(5000)) { throw 'The updated process could not be stopped.' }
            }
            $canReopen = $true
        } catch {
            $reason += [Environment]::NewLine + $_.Exception.Message
        }
    }
    if ($installStarted -and $canReopen) {
        try {
            if (Get-Process -Name pmc,LocalPulse -ErrorAction SilentlyContinue | Where-Object {
                $_.Path -and (Split-Path -Parent $_.Path) -ieq $installation
            }) { throw 'The installation is open in another manager. Close it before restoring the recovery copy.' }
            Move-Item -LiteralPath $installation -Destination $partial
            try {
                Move-Item -LiteralPath $backup -Destination $installation
            } catch {
                Move-Item -LiteralPath $partial -Destination $installation
                throw
            }
            Set-ItemProperty -LiteralPath $registeredKey -Name DisplayVersion -Value $currentVersion.ToString()
            $restored = $true
        } catch {
            $canReopen = $false
            $reason += [Environment]::NewLine + $_.Exception.Message
        }
    }
    if ($canReopen -and (Test-Path -LiteralPath $application -PathType Leaf)) {
        try { Start-Manager $false | Out-Null } catch { $reason += [Environment]::NewLine + $_.Exception.Message }
    }
    $message = $reason
    if ($restored) {
        $message += [Environment]::NewLine + "Previous installation restored at: $installation"
    } elseif (Test-Path -LiteralPath $backup -PathType Container) {
        $message += [Environment]::NewLine + "Recovery folder: $backup"
    }
    if ($isolated -and $Quiet) {
        [Console]::Error.WriteLine($message)
    } else {
        Add-Type -AssemblyName System.Windows.Forms
        [void][Windows.Forms.MessageBox]::Show($message, 'pmc Update')
    }
    exit 1
}
