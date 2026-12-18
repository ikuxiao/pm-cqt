# Optional launcher for an existing isolated Maven build script. Maven receives the original arguments unchanged.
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
$threads = $env:PMC_LOCAL_MAVEN_THREADS
if (!$threads) { $threads = '1' }
if ($threads -notmatch '^[1-8]$') {
    throw 'PMC_LOCAL_MAVEN_THREADS must be an integer from 1 through 8.'
}
if (@($args -cmatch '^(?:-T|--threads(?:=|$))').Count -and $threads -ne '1') {
    throw 'The parent build script already specifies Maven threads.'
}
if ($threads -ne '1') {
    Write-Output "PMC Maven reactor threads: $threads"
    $args = @('-T', $threads) + $args
}
& $maven @args
exit $LASTEXITCODE
