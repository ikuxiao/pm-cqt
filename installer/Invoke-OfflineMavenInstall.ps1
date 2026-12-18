$ErrorActionPreference = 'Stop'

$path = $env:PMC_MAVEN_WRAPPER
$digest = $env:PMC_MAVEN_WRAPPER_SHA256
if ($env:PMC_LOCAL_MAVEN_GOAL -ne 'install' -or $args.Count -or
    $path -notmatch '^[A-Za-z]:[/\\].*\.ps1$' -or $digest -notmatch '^[a-f0-9]{64}$') {
    throw 'The local install adapter requires a verified offline PowerShell wrapper.'
}
if ([IO.DriveInfo]::new($path.Substring(0, 3)).DriveType -ne [IO.DriveType]::Fixed) {
    throw 'The offline PowerShell wrapper must be on a fixed local drive.'
}
$wrapper = Get-Item -LiteralPath $path
if ($wrapper -isnot [IO.FileInfo] -or $wrapper.Length -gt 256KB -or
    ($wrapper.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
    throw 'The offline PowerShell wrapper must be an ordinary local file.'
}
for ($parent = $wrapper.Directory; $parent; $parent = $parent.Parent) {
    if ($parent.Attributes -band [IO.FileAttributes]::ReparsePoint) {
        throw 'The offline PowerShell wrapper path contains a link.'
    }
}
$bytes = [IO.File]::ReadAllBytes($wrapper.FullName)
$sha = [Security.Cryptography.SHA256]::Create()
try { $actual = [BitConverter]::ToString($sha.ComputeHash($bytes)).Replace('-', '') }
finally { $sha.Dispose() }
if ($actual -ne $digest) { throw 'The offline PowerShell wrapper changed after planning. Retry the build.' }

$source = [Text.UTF8Encoding]::new($false, $true).GetString($bytes).TrimStart([char]0xFEFF)
if ($source -match '(?i)\$(?:PSScriptRoot|PSCommandPath|MyInvocation)\b|MAVEN_ARGS') {
    throw 'The offline PowerShell wrapper depends on script context and cannot be adapted.'
}
$tokens = $null
$errors = $null
$syntax = [Management.Automation.Language.Parser]::ParseInput($source, [ref]$tokens, [ref]$errors)
if ($errors.Count -or $syntax.ParamBlock) { throw 'The offline PowerShell wrapper syntax is unsupported.' }
$mavenCalls = @($syntax.FindAll({ param($node)
    $node -is [Management.Automation.Language.CommandAst] -and
        $node.GetCommandName() -match '^[A-Za-z]:[/\\].*[/\\]mvn\.cmd$'
}, $true))
if ($mavenCalls.Count -ne 1) { throw 'The wrapper must contain one literal local Maven command.' }

$command = $mavenCalls[0]
$arguments = @($command.CommandElements | Select-Object -Skip 1)
$phases = @($arguments | Where-Object { $_.Extent.Text -cmatch '^(?:package|install|deploy)$' })
if ($command.InvocationOperator -ne 'Ampersand' -or !$arguments.Count -or
    !(@($arguments.Extent.Text | Where-Object { $_ -cin '-o', '--offline' }).Count) -or
    $phases.Count -ne 1 -or $arguments[-1].Extent.Text -cne 'package' -or $command.Redirections.Count) {
    throw 'The wrapper must end its offline Maven command with a single package phase.'
}
$phase = $arguments[-1].Extent
$adapted = $source.Substring(0, $phase.StartOffset) + 'install' + $source.Substring($phase.EndOffset)
Write-Output 'PMC Maven lifecycle: install'
$global:LASTEXITCODE = 0
& ([ScriptBlock]::Create($adapted))
