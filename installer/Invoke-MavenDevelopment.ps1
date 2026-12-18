[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $Recipe,
    [Parameter(Mandatory)] [string] $Source,
    [Parameter(Mandatory)] [string] $Result,
    [Parameter(Mandatory)] [string] $Java,
    [ValidateRange(1,8)] [int] $Threads = 4
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2
$encoding = [Text.UTF8Encoding]::new($false)
$timer = [Diagnostics.Stopwatch]::StartNew()

function Local-Path([string] $Path) {
    if ($Path -notmatch '^[A-Za-z]:[\\/]') { throw 'A local absolute path is required.' }
    $absolute = [IO.Path]::GetFullPath($Path)
    $volume = [IO.Path]::GetPathRoot($absolute)
    if ([IO.DriveInfo]::new($volume).DriveType -ne [IO.DriveType]::Fixed) {
        throw 'A fixed local drive is required.'
    }
    $current = $volume
    foreach ($part in $absolute.Substring($volume.Length).Split('\', [StringSplitOptions]::RemoveEmptyEntries)) {
        $current = [IO.Path]::Combine($current, $part)
        if ([IO.File]::GetAttributes($current) -band [IO.FileAttributes]::ReparsePoint) {
            throw "A filesystem link is not supported: $part"
        }
    }
    $absolute
}

function Under([string] $Root, [string] $Relative) {
    $path = [IO.Path]::GetFullPath((Join-Path $Root $Relative))
    if ($path -ine $Root -and !$path.StartsWith($Root + '\', [StringComparison]::OrdinalIgnoreCase)) {
        throw 'An input or output path escapes the reactor.'
    }
    $path
}

function Hash([string] $File) {
    $stream = [IO.File]::OpenRead($File)
    try { [BitConverter]::ToString($hasher.ComputeHash($stream)).Replace('-', '') }
    finally { $stream.Dispose() }
}
$hasher = [Security.Cryptography.SHA256]::Create()
function Key([string] $Text) {
    $sha = [Security.Cryptography.SHA256]::Create()
    try { [BitConverter]::ToString($sha.ComputeHash($encoding.GetBytes($Text))).Replace('-', '').ToLowerInvariant() }
    finally { $sha.Dispose() }
}

function File-Tree([string] $Root) {
    foreach ($entry in [IO.DirectoryInfo]::new($Root).GetFileSystemInfos()) {
        if ($entry.Attributes -band [IO.FileAttributes]::ReparsePoint) { throw "A filesystem link is not supported: $($entry.Name)" }
        if ($entry -is [IO.DirectoryInfo]) { File-Tree $entry.FullName } else { $entry }
    }
}

function Read-Pom([string] $Path) {
    $settings = [Xml.XmlReaderSettings]::new()
    $settings.DtdProcessing = [Xml.DtdProcessing]::Prohibit
    $settings.XmlResolver = $null
    $reader = [Xml.XmlReader]::Create($Path, $settings)
    try {
        $xml = [Xml.XmlDocument]::new()
        $xml.XmlResolver = $null
        $xml.Load($reader)
        $xml
    } finally { $reader.Dispose() }
}

function Reactor-Module([string] $Relative) {
    $directory = Under $sourceRoot $Relative
    if (!$modules.Add($directory)) { return }
    $pom = Local-Path (Join-Path $directory 'pom.xml')
    $model = Read-Pom $pom
    $prefix = "/*[local-name()='project']"
    $nodes = "/*[local-name()='modules']/*[local-name()='module']"
    $paths = $model.SelectNodes("$prefix$nodes | $prefix/*[local-name()='profiles']/*[local-name()='profile']$nodes")
    foreach ($path in $paths) {
        $module = $path.InnerText.Trim()
        if (!$module -or [IO.Path]::IsPathRooted($module) -or $module.Contains('${') -or $module.EndsWith('.xml')) {
            throw 'The reactor module requires the configured packaging build.'
        }
        Reactor-Module (Join-Path $Relative $module)
    }
}

function Source-Manifest {
    $files = @{}
    foreach ($module in $modules) {
        foreach ($name in 'pom.xml','lombok.config') {
            $path = Join-Path $module $name
            if (Test-Path -LiteralPath $path -PathType Leaf) {
                $null = Local-Path $path
                $files[$path.Substring($sourceRoot.Length + 1)] = Hash $path
            }
        }
        $src = Join-Path $module 'src'
        if (Test-Path -LiteralPath $src -PathType Container) {
            $null = Local-Path $src
            foreach ($file in File-Tree $src) {
                $files[$file.FullName.Substring($sourceRoot.Length + 1)] = Hash $file.FullName
            }
        }
    }
    $files
}

function Read-State([string] $Path) {
    if (!(Test-Path -LiteralPath $Path -PathType Leaf)) { return $null }
    $null = Local-Path $Path
    try { Get-Content -LiteralPath $Path -Raw -Encoding UTF8 | ConvertFrom-Json }
    catch { $null }
}

function Package-InfoPaths([hashtable] $Inputs) {
    $paths = @{}
    if (!$normalizePackageInfo) { return $paths }
    $utf8 = [Text.UTF8Encoding]::new($false, $true)
    foreach ($relative in $Inputs.Keys) {
        if ($relative -cnotmatch '(?:^|\\)src\\main\\java\\(?<package>.+)\\packge-info\.java$') { continue }
        $package = $Matches.package.Replace('\', '.')
        $canonical = $relative.Substring(0, $relative.Length - 'packge-info.java'.Length) + 'package-info.java'
        if ($Inputs.ContainsKey($canonical)) { continue }
        try { $sourceText = $utf8.GetString([IO.File]::ReadAllBytes((Under $sourceRoot $relative))).TrimStart([char]0xFEFF) }
        catch [Text.DecoderFallbackException] { continue }
        # Unicode escapes are interpreted before Java comments, so leave these files intact.
        if ($sourceText.Contains('\u')) { continue }
        $declaration = [regex]::Replace($sourceText, '/\*[\s\S]*?\*/|//[^\r\n]*', ' ')
        if ($declaration -cmatch '^\s*package\s+([A-Za-z_$][A-Za-z0-9_$]*(?:\.[A-Za-z_$][A-Za-z0-9_$]*)*)\s*;\s*$' -and
            $Matches[1] -ceq $package) {
            $paths[$relative] = $canonical
        }
    }
    $paths
}

function Classpath([string] $File) {
    $null = Local-Path $File
    foreach ($entry in [IO.File]::ReadAllText($File).Trim().Split(';')) {
        if ($entry) { Local-Path $entry }
    }
}

function Dependency-Revision([string] $Directory) {
    $entries = foreach ($item in File-Tree (Local-Path $Directory)) {
        if ($item.Extension -in '.jar', '.pom', '.xml') {
            "$($item.FullName)|$($item.Length)|$($item.LastWriteTimeUtc.Ticks)"
        }
    }
    Key (($entries | Sort-Object -CaseSensitive) -join "`n")
}

function Maven-Compile([string] $Scope) {
    $output = "-Dmdep.outputFile=target/pmc-$Scope-classpath.txt"
    $elapsed = [Diagnostics.Stopwatch]::StartNew()
    $compilerModules = @{}
    $compiled = @{}
    $observedCompiler = $false
    & $maven @mavenArguments compile 'org.apache.maven.plugins:maven-dependency-plugin:3.8.1:build-classpath' "-DincludeScope=$Scope" $output |
        ForEach-Object {
            $line = $_
            if ($line -match '^\[([^\]]+)\]\s+\[INFO\]\s+--- (.+) ---$') {
                $thread = $Matches[1]
                $goal = $Matches[2]
                $compilerModules.Remove($thread)
                if ($goal -match '^(?:maven-)?compiler:[^\s]+:compile\s+\([^)]+\)\s+@\s+(\S+)$') {
                    $compilerModules[$thread] = $Matches[1]
                    $observedCompiler = $true
                }
            } elseif ($line -match '^\[([^\]]+)\]\s+\[INFO\]\s+Compiling\s+(\d+)\s+source files?\b' -and
                $compilerModules.ContainsKey($Matches[1])) {
                $module = $compilerModules[$Matches[1]]
                $compiled[$module] += [int]$Matches[2]
            }
            Write-Output $line
        }
    if ($observedCompiler) {
        $details = @($compiled.Keys | Sort-Object | ForEach-Object { "$_=$($compiled[$_])" }) -join ', '
        Write-Output "Maven reported compiled modules ($Scope pass): $($compiled.Count) $details"
    } else {
        Write-Output "Maven reported compiled modules ($Scope pass): unavailable (no recognized compiler log entries)."
    }
    if ($LASTEXITCODE -ne 0) { throw "Maven compile exited with code $LASTEXITCODE. The last launch remains available." }
    Write-Output "Maven compile and $Scope classpath: $($elapsed.ElapsedMilliseconds) ms"
}

function Quote-Java([string] $Value) {
    if ($Value -match '[\x00-\x1f]') { throw 'Java arguments cannot contain control characters.' }
    '"' + $Value.Replace('\','\\').Replace('"','\"') + '"'
}

$sourceRoot = (Local-Path $Source).TrimEnd('\')
$recipePath = Local-Path $Recipe
$config = Get-Content -Raw -LiteralPath $recipePath -Encoding UTF8 | ConvertFrom-Json
if ($config.version -ne 1 -or $config.mainClass -notmatch '^[A-Za-z_$][\w$]*(\.[A-Za-z_$][\w$]*)*$' -or
    $config.module -notmatch '^(?:\.|[A-Za-z0-9_.-]+(?:[/\\][A-Za-z0-9_.-]+)*)$') {
    throw 'Invalid Maven development recipe.'
}
$normalizeOption = $config.PSObject.Properties['normalizePackageInfo']
if ($normalizeOption -and $normalizeOption.Value -isnot [bool]) { throw 'normalizePackageInfo must be a boolean.' }
$normalizePackageInfo = $normalizeOption -and $normalizeOption.Value
$maven = Local-Path $config.maven
$repository = Local-Path $config.repository
$javaExe = Local-Path $Java
$javaHome = Split-Path -Parent (Split-Path -Parent $javaExe)
$javac = Local-Path (Join-Path $javaHome 'bin/javac.exe')
if ((Get-Item -LiteralPath $javaExe).VersionInfo.FileMajorPart -notin 17, 21) {
    throw 'The offline Maven guard requires JDK 17 or 21.'
}
$resultPath = [IO.Path]::GetFullPath($Result)
$resultParent = Local-Path (Split-Path -Parent $resultPath)
if ($resultPath -notmatch '\\[0-9a-f-]{36}\.args$' -or (Test-Path -LiteralPath $resultPath)) {
    throw 'The application must provide a new local argument file.'
}
$cacheKey = (Key "$sourceRoot|${resultParent}|${recipePath}").Substring(0, 18)
$temporary = (Local-Path ([IO.Path]::GetTempPath())).TrimEnd('\')
$cache = Under $temporary "pmc-dev-$cacheKey"
$null = New-Item -ItemType Directory -Path $cache -Force
$cache = Local-Path $cache
$lock = [IO.File]::Open((Under $cache 'lock'), 'OpenOrCreate', 'ReadWrite', 'None')
try {
    $work = Under $cache 'work'
    $null = New-Item -Type Directory -Path $work -Force
    $null = Local-Path $work
    $stateFile = Under $cache 'state.json'
    $dirty = Under $cache 'dirty'
    $before = Read-State $stateFile
    $resetWork = !$before -or (Test-Path -LiteralPath $dirty)
    $modules = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    Reactor-Module '.'
    foreach ($option in 'maven.config', 'jvm.config', 'extensions.xml') {
        if (Test-Path -LiteralPath (Join-Path $sourceRoot ".mvn/$option")) {
            throw "The reactor uses .mvn/$option. Use the original packaging build to preserve its behavior."
        }
    }
    $selected = Under $sourceRoot $config.module
    if (!$modules.Contains($selected)) { throw 'The main module is not in the declared reactor.' }
    $manifest = Source-Manifest
    $stageNames = Package-InfoPaths $manifest
    $stageKey = Key (($stageNames.Keys | Sort-Object | ForEach-Object { "$_=$($stageNames[$_])" }) -join "`n")
    $previousStage = if ($before) { $before.PSObject.Properties['stageKey'] }
    if (($stageNames.Count -and !$previousStage) -or ($previousStage -and $previousStage.Value -ne $stageKey)) {
        $resetWork = $true
    }
    if ($resetWork) {
        # Interrupted builds and changed staging paths can leave orphaned sources.
        $null = File-Tree $work
        Remove-Item -LiteralPath $work -Recurse -Force
        $null = New-Item -Type Directory -Path $work
    }
    $envInputs = (Get-ChildItem Env: | Where-Object { $_.Name -notin 'PMC_LOCAL_MAVEN_THREADS' } |
        Sort-Object Name | ForEach-Object { "$($_.Name)=$($_.Value)" }) -join "`n"
    $guardSource = Join-Path $PSScriptRoot 'LocalBuildOffline.java'
    $versionKey = Key ((Hash $recipePath) + (Hash $PSCommandPath) + (Hash $guardSource) + (Hash $javaExe) + (Hash $maven) +
        (Hash (Join-Path $javaHome 'release')) + (Get-Item -LiteralPath (Join-Path $javaHome 'lib/modules')).LastWriteTimeUtc.Ticks +
        (Dependency-Revision $repository) + (Dependency-Revision (Join-Path (Split-Path -Parent (Split-Path -Parent $maven)) 'lib')) +
        (Key $envInputs))
    $rebuild = $resetWork -or $before.key -ne $versionKey
    $previous = @{}
    if ($before) { foreach ($property in $before.inputs.PSObject.Properties) { $previous[$property.Name] = $property.Value } }
    $changes = @($manifest.Keys | Where-Object { !$previous.ContainsKey($_) -or $previous[$_] -ne $manifest[$_] })
    $removed = @($previous.Keys | Where-Object { !$manifest.ContainsKey($_) })
    if (@(($changes + $removed) | Where-Object { $_ -match '(?:^|\\)(?:pom\.xml|lombok\.config)$' }).Count) { $rebuild = $true }
    if (!$rebuild) {
        foreach ($external in $before.dependencies.PSObject.Properties) {
            if (!(Test-Path -LiteralPath $external.Name -PathType Leaf) -or (Hash $external.Name) -ne $external.Value) {
                $rebuild = $true
                break
            }
        }
    }
    $compileNeeded = $rebuild -or $changes.Count -or $removed.Count
    Write-Output "Maven development threads: $Threads; reactor modules: $($modules.Count); input check: $($timer.ElapsedMilliseconds) ms"
    if ($compileNeeded) {
        [IO.File]::WriteAllText($dirty, 'in progress', $encoding)
        $affected = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
        foreach ($module in $modules) {
            $relative = $module.Substring($sourceRoot.Length).TrimStart('\')
            $prefix = if ($relative) { "$relative\" } else { '' }
            if ($rebuild -or @((($changes + $removed) | Where-Object { $_ -like "${prefix}src\*" })).Count) {
                [void]$affected.Add($relative)
            }
        }
        if (!$rebuild) {
            do {
                $count = $affected.Count
                foreach ($edge in $before.graph.PSObject.Properties) {
                    if (@($edge.Value | Where-Object { $affected.Contains($_) }).Count) {
                        [void]$affected.Add($(if ($edge.Name -eq '.') { '' } else { $edge.Name }))
                    }
                }
            } while ($affected.Count -ne $count)
        }
        Write-Output "Maven development cache miss: estimated affected modules $($affected.Count); changed inputs $($changes.Count); removed inputs $($removed.Count); full preparation $rebuild"
        if (!$rebuild) {
            $names = @($affected | Sort-Object | ForEach-Object { if ($_) { $_ } else { '.' } }) -join ', '
            Write-Output "Maven development estimated module paths: $names"
        }
        if ($normalizePackageInfo) { Write-Output "Maven development staged package documentation aliases: $($stageNames.Count)" }
        foreach ($module in $affected) {
            $target = Under $work (Join-Path ('.\' + $module) 'target')
            if (Test-Path -LiteralPath $target -PathType Container) {
                $null = Local-Path $target
                $null = File-Tree $target
                Remove-Item -LiteralPath $target -Recurse -Force
            }
        }
        foreach ($relative in $removed) {
            $target = Under $work $relative
            if (Test-Path -LiteralPath $target -PathType Leaf) { Remove-Item -LiteralPath (Local-Path $target) -Force }
        }
        $copy = if ($resetWork) { $manifest.Keys } else { $changes }
        foreach ($relative in $copy) {
            $name = if ($stageNames.ContainsKey($relative)) { $stageNames[$relative] } else { $relative }
            $target = Under $work $name
            $null = New-Item -Type Directory -Path (Split-Path -Parent $target) -Force
            $null = Local-Path (Split-Path -Parent $target)
            if (Test-Path -LiteralPath $target) { $null = Local-Path $target }
            Copy-Item -LiteralPath (Under $sourceRoot $relative) -Destination $target -Force
            if ((Hash $target) -ne $manifest[$relative]) { throw 'Source changed during staging. Retry the build.' }
        }
        $guard = Under $cache 'guard'
        $localRepository = Under $cache 'repository'
        $null = New-Item -Type Directory -Path $guard,$localRepository -Force
        $guard = Local-Path $guard
        $null = Local-Path $localRepository
        Remove-Item Env:JAVA_TOOL_OPTIONS,Env:JDK_JAVA_OPTIONS,Env:_JAVA_OPTIONS,Env:MAVEN_ARGS,Env:MAVEN_PROJECTBASEDIR,Env:MAVEN_BASEDIR -ErrorAction SilentlyContinue
        & $javac -d $guard $guardSource
        if ($LASTEXITCODE -ne 0) { throw 'Cannot compile the offline JVM guard.' }
        $settings = Under $cache 'settings.xml'
        [IO.File]::WriteAllText($settings, '<settings/>', $encoding)
        $env:JAVA_HOME = $javaHome
        $env:MAVEN_SKIP_RC = 'true'
        $env:MAVEN_OPTS = '-Xbootclasspath/a:"' + $guard + '" -Djava.security.manager=LocalBuildOffline -Dorg.slf4j.simpleLogger.showThreadName=true'
        $mavenArguments = @('-o','-B','-ntp','-s',$settings,'-gs',$settings,
            "-Dmaven.repo.local=$localRepository","-Dmaven.repo.local.tail=$repository",'-Dmaven.repo.local.tail.ignoreAvailability=true',
            '-Dmaven.compiler.useIncrementalCompilation=true')
        if ($config.module -ne '.') { $mavenArguments += @('-pl',$config.module,'-am') }
        if ($config.profiles) {
            if ($config.profiles -notmatch '^[A-Za-z0-9_,.-]+$') { throw 'Invalid Maven profile list.' }
            $mavenArguments += @('-P',$config.profiles)
        }
        foreach ($definition in $config.properties) {
            if ($definition -notmatch '^[A-Za-z0-9_.-]+=[A-Za-z0-9_.-]*$') { throw 'Invalid offline Maven property.' }
            $mavenArguments += "-D$definition"
        }
        if ($Threads -gt 1) { $mavenArguments += @('-T', "$Threads") }
        if (@($mavenArguments | Where-Object { $_ -match '["%!&|<>`$^]' }).Count) { throw 'Unsupported Maven command characters.' }
        Push-Location -LiteralPath $work
        try {
            Maven-Compile 'runtime'
            if ($rebuild) { Maven-Compile 'compile' }
        } finally { Pop-Location }

        $outputs = @{}
        foreach ($module in $modules) {
            $relative = $module.Substring($sourceRoot.Length).TrimStart('\')
            $classes = Under $work (Join-Path ('.\' + $relative) 'target/classes')
            if (Test-Path -LiteralPath $classes -PathType Container) { $outputs[$classes] = $relative }
        }
        $graph = @{}
        $dependencies = @{}
        foreach ($module in $modules) {
            $relative = $module.Substring($sourceRoot.Length).TrimStart('\')
            $file = Under $work (Join-Path ('.\' + $relative) 'target/pmc-compile-classpath.txt')
            if ($rebuild -and (Test-Path -LiteralPath $file -PathType Leaf)) {
                $entries = @(Classpath $file)
                $graphKey = if ($relative) { $relative } else { '.' }
                $graph[$graphKey] = @($entries | Where-Object { $outputs.ContainsKey($_) } | ForEach-Object { $outputs[$_] })
                foreach ($entry in $entries | Where-Object { !$outputs.ContainsKey($_) }) {
                    if (!(Test-Path -LiteralPath $entry -PathType Leaf)) { throw 'Unsupported Maven compiler classpath.' }
                    $dependencies[$entry] = Hash $entry
                }
            }
        }
        if (!$rebuild) {
            foreach ($property in $before.graph.PSObject.Properties) { $graph[$property.Name] = $property.Value }
            foreach ($property in $before.dependencies.PSObject.Properties) { $dependencies[$property.Name] = $property.Value }
        }
        $moduleRoot = Under $work $config.module
        $mainOutput = Under $moduleRoot 'target/classes'
        $mainClassFile = $config.mainClass.Replace('.', '\') + '.class'
        if (!(Test-Path -LiteralPath (Under $mainOutput $mainClassFile) -PathType Leaf)) {
            throw 'The configured main class is absent. Use the original packaging build for this POM.'
        }
        $runtime = @($mainOutput) + @(Classpath (Under $moduleRoot 'target/pmc-runtime-classpath.txt'))
        $snapshot = Under $cache ('launch-' + [guid]::NewGuid().ToString('N'))
        $null = New-Item -Type Directory -Path $snapshot
        $launch = @()
        foreach ($path in $runtime) {
            if ($outputs.ContainsKey($path)) {
                $index = $launch.Count
                $null = File-Tree $path
                $destination = Under $snapshot "classes-$index"
                Copy-Item -LiteralPath $path -Destination $destination -Recurse
            } elseif ((Test-Path -LiteralPath $path -PathType Leaf) -and $path.EndsWith('.jar')) {
                $hash = Hash $path
                $dependencies[$path] = $hash
                $destination = Under $cache "$hash.jar"
                if (!(Test-Path -LiteralPath $destination -PathType Leaf)) { Copy-Item -LiteralPath $path -Destination $destination }
                $null = Local-Path $destination
                if ((Hash $destination) -ne $hash) { throw 'A cached Maven dependency changed.' }
            } else {
                throw 'Unsupported dependency location. Use the original packaging build.'
            }
            $launch += $destination
        }
        $after = Source-Manifest
        if ($after.Count -ne $manifest.Count -or @($after.Keys | Where-Object { $after[$_] -ne $manifest[$_] }).Count) {
            throw 'Source changed during compilation. Retry the build.'
        }
        $state = @{key=$versionKey; stageKey=$stageKey; inputs=$manifest; graph=$graph; dependencies=$dependencies; classpath=$launch}
        $stateJson = $state | ConvertTo-Json -Depth 12 -Compress
        [IO.File]::WriteAllText($stateFile, $stateJson, $encoding)
        Remove-Item -LiteralPath $dirty
    } else {
        $launch = @($before.classpath)
        foreach ($path in $launch) { $null = Local-Path $path }
        Write-Output 'No source or dependency changes. Reused the compiled classes.'
    }
    $arguments = @($config.jvmArguments) + @('-classpath', ($launch -join ';'), $config.mainClass) + @($config.arguments)
    $text = (($arguments | ForEach-Object { Quote-Java $_ }) -join "`n") + "`n"
    [IO.File]::WriteAllText($resultPath, $text, $encoding)
    Write-Output "Maven development preparation: $($timer.ElapsedMilliseconds) ms"
} finally {
    $lock.Dispose()
}
