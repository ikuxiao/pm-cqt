# Optional launcher for an offline build script with per-build Maven thread and lifecycle options.
$ErrorActionPreference = 'Stop'

$maven = $env:PMC_LOCAL_MAVEN
if ($maven -notmatch '^[A-Za-z]:[/\\].*[/\\]mvn\.cmd$') {
    throw 'Set PMC_LOCAL_MAVEN to a full local path to mvn.cmd.'
}
$volume = [IO.DriveInfo]::new($maven.Substring(0, 3))
if ($volume.DriveType -ne [IO.DriveType]::Fixed -or !(Test-Path -LiteralPath $maven -PathType Leaf)) {
    throw 'PMC_LOCAL_MAVEN must refer to mvn.cmd on a fixed local drive.'
}
if ($args -cnotcontains '-o' -and $args -cnotcontains '--offline') {
    throw 'The parent build script must explicitly request Maven offline mode.'
}
if ($env:PMC_LOCAL_MAVEN_GOAL -eq 'install') {
    $phase = [Array]::LastIndexOf($args, 'package')
    if ($phase -lt 0 -or $phase -ne $args.Count - 1 -or [Array]::IndexOf($args, 'package') -ne $phase -or
        $args -ccontains 'install' -or $args -ccontains 'deploy') {
        throw 'The offline wrapper must pass one package phase to install locally.'
    }
    $args[$phase] = 'install'
    Write-Output 'PMC Maven lifecycle: install'
} elseif ($args -ccontains 'package') {
    Write-Output 'PMC Maven lifecycle: package (original wrapper)'
}
$threads = $env:PMC_LOCAL_MAVEN_THREADS
if ($threads) {
    if ($threads -notmatch '^[1-8]$') {
        throw 'PMC_LOCAL_MAVEN_THREADS must be an integer from 1 through 8.'
    }
    $forwarded = for ($index = 0; $index -lt $args.Count; $index++) {
        if ($args[$index] -cin '-T', '--threads') {
            $index++
            if ($index -ge $args.Count -or $args[$index] -cnotmatch '^\d+(?:\.\d+)?C?$') {
                throw 'The parent build script has an invalid Maven threads argument.'
            }
        } elseif ($args[$index] -cnotmatch '^(?:-T[=]?[0-9]|--threads=)') {
            $args[$index]
        }
    }
    Write-Output "PMC Maven reactor threads: $threads"
    $args = @('-T', $threads) + @($forwarded)
}
& $maven @args
exit $LASTEXITCODE
