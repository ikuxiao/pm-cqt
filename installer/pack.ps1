[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $Executable,
    [Parameter(Mandatory)] [string] $Toolchain,
    [ValidatePattern('^\d+\.\d+\.\d+$')] [string] $Version,
    [string] $OutputDirectory = (Join-Path $PSScriptRoot '../dist')
)

$ErrorActionPreference = 'Stop'
$app = Get-Item -LiteralPath $Executable
$project = [regex]::Match((Get-Content -Raw -LiteralPath (Join-Path $PSScriptRoot '../CMakeLists.txt')),
    '(?m)^project\(pmc VERSION (\d+\.\d+\.\d+) LANGUAGES CXX\)\s*$')
if (-not $project.Success) { throw 'Cannot read the pmc project version' }
if ($Version -and $Version -ne $project.Groups[1].Value) { throw 'Requested version differs from the CMake project version' }
$Version = $project.Groups[1].Value
function Assert-Version([IO.FileInfo] $Binary) {
    $info = $Binary.VersionInfo
    if ($info.ProductName -ne 'pmc' -or $info.FileVersion -ne $Version -or $info.ProductVersion -ne $Version -or
        $info.FileVersionRaw -ne [version]("$Version.0") -or $info.ProductVersionRaw -ne [version]("$Version.0")) {
        throw "Windows resource version of $($Binary.Name) differs from pmc $Version"
    }
}
Assert-Version $app
$prefix = (Resolve-Path -LiteralPath $Toolchain).Path
$bin = Join-Path $prefix 'bin'
$compiler = (Resolve-Path -LiteralPath (Join-Path $bin 'makensis.exe')).Path
$pacman = (Resolve-Path -LiteralPath (Join-Path $prefix '../usr/bin/pacman.exe')).Path
$objdump = Join-Path $bin 'objdump.exe'
if (-not (Test-Path -LiteralPath $objdump -PathType Leaf)) { throw "objdump.exe not found: $objdump" }

$deployment = @(
    (Join-Path $bin 'windeployqt.exe'),
    (Join-Path $bin 'windeployqt6.exe'),
    (Join-Path $prefix 'share/qt6/bin/windeployqt.exe')
) | Where-Object { Test-Path -LiteralPath $_ -PathType Leaf } | Select-Object -First 1
if (-not $deployment) { throw "Qt deployment executable not found under $prefix" }

$artifact = (New-Item -ItemType Directory -Path $OutputDirectory -Force).FullName
$tempRoot = [IO.Path]::GetFullPath([IO.Path]::GetTempPath())
$stageName = 'localpulse-stage-' + [Guid]::NewGuid().ToString('N')
$stage = (New-Item -ItemType Directory -Path (Join-Path $tempRoot $stageName)).FullName
$payload = (New-Item -ItemType Directory -Path (Join-Path $stage 'payload')).FullName
$savedPath = $env:Path
try {
    $env:Path = "$bin;$savedPath"
    $stagedApp = Join-Path $payload 'pmc.exe'
    Copy-Item -LiteralPath $app.FullName -Destination $stagedApp
    foreach ($helper in 'Invoke-MavenDevelopment.ps1', 'Invoke-OfflineMavenInstall.ps1', 'LocalBuildOffline.java') {
        Copy-Item -LiteralPath (Join-Path $PSScriptRoot $helper) -Destination $payload
    }
    # Only ship the reviewed documentation and synthetic examples.
    $guides = @('AGENTS.md', 'AI-CONFIG.md', 'USER-GUIDE.md', 'CONFIGURATION.md', 'QuickStart.txt',
        'REMOTE.md', 'project-config.schema.json', 'Invoke-OfflineMaven.ps1', 'examples/observe.json',
        'examples/config/projects/example-web/config.json', 'examples/config/shared/config.json',
        'images/install.png', 'images/services.png', 'images/import.png', 'images/commands.png',
        'images/restore.png', 'images/threads.png', 'images/building.png', 'images/maven.png',
        'images/docker.png', 'images/logs.png', 'images/operations.png', 'images/update.png',
        'images/update-result.png')
    $skillFiles = @('SKILL.md', 'assets/project.template.json', 'assets/examples/commands.config.json',
        'assets/examples/demo.config.json', 'assets/examples/maven.config.json', 'assets/examples/shared.config.json',
        'references/backup.schema.json', 'references/fields.md', 'references/project.schema.json')
    $documents = $guides + @($skillFiles | ForEach-Object { ".agents/skills/pm-config/$_" })
    foreach ($relative in $documents) {
        $base = if ($relative.StartsWith('.agents/')) { '..' } else { 'guide' }
        $source = Join-Path $PSScriptRoot "$base/$relative"
        $destination = Join-Path $payload $relative
        [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($destination))
        Copy-Item -LiteralPath $source -Destination $destination
    }
    $license = Join-Path $PSScriptRoot '../LICENSE'
    Copy-Item -LiteralPath $license -Destination $payload
    $deployArguments = @('--release', '--dir', $payload, '--compiler-runtime', '--no-translations',
        '--skip-plugin-types', 'generic,networkinformation,tls', '--no-opengl-sw',
        '--no-system-d3d-compiler', '--no-system-dxc-compiler')
    & $deployment @deployArguments $stagedApp
    if ($LASTEXITCODE -ne 0) { throw "Qt deployment exited $LASTEXITCODE" }
    if (-not (Test-Path -LiteralPath (Join-Path $payload 'platforms/qwindows.dll') -PathType Leaf)) {
        throw 'Qt Windows platform plugin was not deployed'
    }
    $tlsPlugin = Join-Path $prefix 'share/qt6/plugins/tls/qopensslbackend.dll'
    $tlsDirectory = (New-Item -ItemType Directory -Path (Join-Path $payload 'tls')).FullName
    Copy-Item -LiteralPath $tlsPlugin -Destination $tlsDirectory
    # Qt loads the TLS library dynamically, so it is not necessarily in PE imports.
    $sslRuntime = @(Get-ChildItem -LiteralPath $bin -Filter 'libssl-*-x64.dll' -File)
    if ($sslRuntime.Count -ne 1) { throw 'Expected one OpenSSL x64 runtime in the toolchain' }
    Copy-Item -LiteralPath $sslRuntime[0].FullName -Destination $payload

    # The MinGW Qt package can link additional DLLs that the Qt deployer does not copy.
    $queue = [Collections.Generic.Queue[string]]::new()
    Get-ChildItem -LiteralPath $payload -Recurse -File | Where-Object Extension -In '.exe', '.dll' | ForEach-Object { $queue.Enqueue($_.FullName) }
    while ($queue.Count) {
        $binary = $queue.Dequeue()
        $imports = & $objdump -p $binary
        if ($LASTEXITCODE -ne 0) { throw "Could not inspect imports of $binary" }
        foreach ($line in $imports) {
            if ($line -notmatch '^\s+DLL Name:\s+([\w.+-]+\.dll)\s*$') { continue }
            $dll = $Matches[1]
            $dependency = Join-Path $bin $dll
            $target = Join-Path $payload $dll
            if ((Test-Path -LiteralPath $dependency -PathType Leaf) -and -not (Test-Path -LiteralPath $target -PathType Leaf)) {
                Copy-Item -LiteralPath $dependency -Destination $target
                $queue.Enqueue($target)
            }
        }
    }

    # Include license texts and MSYS2 package coordinates for the shipped binaries.
    $packagePaths = foreach ($dll in Get-ChildItem -LiteralPath $payload -Recurse -File -Filter '*.dll') {
        $relative = $dll.FullName.Substring($payload.Length + 1).Replace('\', '/')
        if ($relative.Contains('/')) { "/ucrt64/share/qt6/plugins/$relative" }
        else { "/ucrt64/bin/$relative" }
    }
    $packageNames = @(& $pacman -Qoq @packagePaths | Sort-Object -Unique)
    if ($LASTEXITCODE -ne 0) { throw 'Could not identify the deployed MSYS2 packages' }
    $packageNames += 'mingw-w64-ucrt-x86_64-nsis'
    $licenses = (New-Item -ItemType Directory -Path (Join-Path $payload 'licenses')).FullName
    $packageVersions = & $pacman -Q @packageNames
    if ($LASTEXITCODE -ne 0) { throw 'Could not query deployed package versions' }
    $notices = @('pmc uses libraries from the MSYS2 UCRT64 distribution, including Qt.',
        'Qt is dynamically linked. See qt6-base for the Qt license texts.',
        'Package information and linked source are available at https://packages.msys2.org/.', '',
        'Packages in this build:') + $packageVersions
    $notices | Set-Content -LiteralPath (Join-Path $licenses 'THIRD-PARTY.txt') -Encoding UTF8
    foreach ($package in $packageNames) {
        $shortName = $package.Replace('mingw-w64-ucrt-x86_64-', '')
        $licensePath = Join-Path $prefix "share/licenses/$shortName"
        if (Test-Path -LiteralPath $licensePath -PathType Container) {
            Copy-Item -LiteralPath $licensePath -Destination $licenses -Recurse
            continue
        }
        $licenseFiles = @(& $pacman -Qql $package | Where-Object { $_ -match '^/ucrt64/.*/(?:LICENSE|COPYING)(?:\.[a-z]+)?$' })
        if ($LASTEXITCODE -ne 0) { throw "Could not query the files of $package" }
        if ($licenseFiles.Count) {
            $licenseTarget = (New-Item -ItemType Directory -Path (Join-Path $licenses $shortName)).FullName
            foreach ($file in $licenseFiles) {
                Copy-Item -LiteralPath (Join-Path $prefix $file.Substring('/ucrt64/'.Length)) -Destination $licenseTarget
            }
        }
    }

    # Remove only files installed by this recipe, and only directories once empty.
    $uninstallManifest = Join-Path $stage 'uninstall.nsh'
    $uninstallCommands = foreach ($file in Get-ChildItem -LiteralPath $payload -Recurse -File) {
        $relative = $file.FullName.Substring($payload.Length + 1).Replace('$', '$$')
        'Delete "$INSTDIR\{0}"' -f $relative
    }
    $uninstallCommands += foreach ($directory in Get-ChildItem -LiteralPath $payload -Recurse -Directory | Sort-Object FullName -Descending) {
        $relative = $directory.FullName.Substring($payload.Length + 1).Replace('$', '$$')
        'RMDir "$INSTDIR\{0}"' -f $relative
    }
    $uninstallCommands | Set-Content -LiteralPath $uninstallManifest -Encoding UTF8
    $icon = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../assets/LocalPulse.ico')).Path
    & $compiler '/V2' '/WX' "/DStageDir=$payload" "/DArtifactDir=$artifact" "/DAppVersion=$Version" "/DAppIcon=$icon" "/DUninstallManifest=$uninstallManifest" (Join-Path $PSScriptRoot 'LocalPulse.nsi')
    if ($LASTEXITCODE -ne 0) { throw "NSIS compiler exited $LASTEXITCODE" }
    $installer = Get-Item -LiteralPath (Join-Path $artifact "pmc-Setup-$Version-x64.exe")
    Assert-Version $installer
    $portable = Join-Path $artifact "pmc-portable-$Version-x64.zip"
    Compress-Archive -Path "$payload/*" -DestinationPath $portable -Force -ErrorAction Stop
    $bundle = (New-Item -ItemType Directory -Path (Join-Path $stage 'bundle')).FullName
    foreach ($relative in $documents + @('LICENSE', 'licenses')) {
        $destination = Join-Path $bundle $relative
        [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($destination))
        Copy-Item -LiteralPath (Join-Path $payload $relative) -Destination $destination -Recurse
    }
    Copy-Item -LiteralPath $installer.FullName -Destination $bundle
    $installerHash = Get-FileHash -Algorithm SHA256 -LiteralPath $installer.FullName
    "$($installerHash.Hash)  $($installer.Name)" |
        Set-Content -LiteralPath (Join-Path $bundle 'SHA256SUMS.txt') -Encoding ASCII
    $userArchive = Join-Path $artifact "pmc-Windows-x64-$Version.zip"
    Compress-Archive -Path "$bundle/*" -DestinationPath $userArchive -Force -ErrorAction Stop
    $aiGuide = Join-Path $artifact 'AI-CONFIG.md'
    # The standalone asset has no adjacent files. The packaged copy retains offline links.
    $standaloneGuide = [IO.File]::ReadAllText((Join-Path $payload 'AI-CONFIG.md'))
    $publicDocs = "https://github.com/ikuxiao/pm-cqt/blob/v$Version/installer/guide/"
    $rawSchema = "https://raw.githubusercontent.com/ikuxiao/pm-cqt/v$Version/installer/guide/project-config.schema.json"
    $standaloneGuide = $standaloneGuide.Replace('](project-config.schema.json)', "]($rawSchema)").
        Replace('](CONFIGURATION.md#', "]($($publicDocs)CONFIGURATION.md#")
    [IO.File]::WriteAllText($aiGuide, $standaloneGuide, [Text.UTF8Encoding]::new($false))
    $hashes = Get-FileHash -Algorithm SHA256 -LiteralPath @($installer.FullName, $portable, $userArchive, $aiGuide)
    $hashes | ForEach-Object { "$($_.Hash)  $([IO.Path]::GetFileName($_.Path))" } |
        Set-Content -LiteralPath (Join-Path $artifact 'SHA256SUMS.txt') -Encoding ASCII
    $hashes
}
finally {
    $env:Path = $savedPath
    $resolvedStage = Resolve-Path -LiteralPath $stage -ErrorAction SilentlyContinue
    if ($resolvedStage -and $resolvedStage.Path -eq [IO.Path]::GetFullPath((Join-Path $tempRoot $stageName))) {
        Remove-Item -LiteralPath $resolvedStage.Path -Recurse -Force
    }
}
