[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $CoreTests,
    [Parameter(Mandatory)] [string] $Maven,
    [Parameter(Mandatory)] [string] $Java,
    [Parameter(Mandatory)] [string] $SyntheticFixture,
    [Parameter(Mandatory)] [string] $Evidence
)

$ErrorActionPreference = 'Stop'
$testProgram = (Resolve-Path -LiteralPath $CoreTests).Path
$fixture = (Resolve-Path -LiteralPath $SyntheticFixture).Path
$output = (New-Item -ItemType Directory -Path $Evidence -Force).FullName
$scratch = (New-Item -ItemType Directory -Path (Join-Path ([IO.Path]::GetTempPath()) ('pmc-maven-benchmark-' + [guid]::NewGuid().ToString('N')))).FullName
foreach ($name in 'src', 'repository', 'settings.xml', 'pom.xml') {
    Copy-Item -LiteralPath (Join-Path $fixture $name) -Destination $scratch -Recurse
}

$env:PMC_TEST_BENCHMARK_ROOT = $scratch
$env:PMC_TEST_REAL_MVN = (Resolve-Path -LiteralPath $Maven).Path
$env:PMC_TEST_REAL_JAVA = (Resolve-Path -LiteralPath $Java).Path
foreach ($name in 'CLASSPATH', '_JAVA_OPTIONS', 'JDK_JAVA_OPTIONS', 'JAVA_TOOL_OPTIONS', 'MAVEN_OPTS') {
    [Environment]::SetEnvironmentVariable($name, $null, 'Process')
}
try {
    $report = Join-Path $output 'benchmark-qt.txt'
    & $testProgram realMavenBenchmark -o "$report,txt"
    $testExit = $LASTEXITCODE
    $raw = foreach ($line in Get-Content -LiteralPath $report) {
        if ($line -match 'BENCH,([^,]+),(\d+),(\d+)$') {
            [pscustomobject]@{ Mode = $Matches[1]; Iteration = [int]$Matches[2]; Milliseconds = [int]$Matches[3] }
        }
    }
    if ($raw) {
        $comparison = foreach ($sample in ($raw | Where-Object Mode -EQ 'baseline_full')) {
            $matching = $raw | Where-Object { $_.Iteration -eq $sample.Iteration -and $_.Mode -in 'baseline_full','baseline_start','stop_before_baseline' }
            if (@($matching).Count -eq 3) {
                [pscustomobject]@{ Mode = 'baseline_build_start'; Iteration = $sample.Iteration; Milliseconds = ($matching.Milliseconds | Measure-Object -Sum).Sum }
            }
        }
        $all = @($raw) + @($comparison)
        $all | Export-Csv -LiteralPath (Join-Path $output 'benchmark-raw.csv') -NoTypeInformation
        $summaries = foreach ($group in ($all | Group-Object Mode)) {
            $sorted = @($group.Group.Milliseconds | Sort-Object)
            $middle = [Math]::Floor($sorted.Count / 2)
            $median = if ($sorted.Count % 2) { $sorted[$middle] } else { ($sorted[$middle - 1] + $sorted[$middle]) / 2 }
            [pscustomobject]@{ Mode = $group.Name; Runs = $sorted.Count; MedianMilliseconds = $median }
        }
        $summaries | Export-Csv -LiteralPath (Join-Path $output 'benchmark-medians.csv') -NoTypeInformation
        $summaries | Format-Table -AutoSize
    }
    if ($testExit -or !$raw) {
        Get-Content -LiteralPath $report -Tail 20
        throw "Synthetic Maven benchmark failed ($testExit)"
    }
} finally {
    Remove-Item Env:PMC_TEST_BENCHMARK_ROOT,Env:PMC_TEST_REAL_MVN,Env:PMC_TEST_REAL_JAVA -ErrorAction SilentlyContinue
}
