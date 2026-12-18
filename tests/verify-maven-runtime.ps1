[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $CoreTests,
    [Parameter(Mandatory)] [string] $Maven,
    [Parameter(Mandatory)] [string] $Jdk,
    [Parameter(Mandatory)] [string] $Report
)

$ErrorActionPreference = 'Stop'
$testProgram = (Resolve-Path -LiteralPath $CoreTests).Path
$mavenProgram = (Resolve-Path -LiteralPath $Maven).Path
$jdkHome = (Resolve-Path -LiteralPath $Jdk).Path
$launch = (Get-Item -LiteralPath (Join-Path $jdkHome 'bin/java.exe')).FullName
$javac = (Get-Item -LiteralPath (Join-Path $jdkHome 'bin/javac.exe')).FullName
$jar = (Get-Item -LiteralPath (Join-Path $jdkHome 'bin/jar.exe')).FullName
$sandbox = (New-Item -ItemType Directory -Path (Join-Path ([IO.Path]::GetTempPath()) ('pmc-maven-runtime-' + [guid]::NewGuid().ToString('N')))).FullName
$code = Join-Path $sandbox 'LoopbackFixture.java'
$artifact = Join-Path $sandbox 'loopback.jar'
$failingArtifact = Join-Path $sandbox 'unready.jar'
$source = @'
import java.net.InetAddress;
import java.net.ServerSocket;

public final class LoopbackFixture {
    public static void main(String[] args) throws Exception {
        try (var listener = new ServerSocket(Integer.parseInt(args[0]), 32, InetAddress.getLoopbackAddress())) {
            while (true) {
                try (var client = listener.accept()) {
                    client.getOutputStream().write(79);
                }
            }
        }
    }
}
'@
[IO.File]::WriteAllText($code, $source, [Text.UTF8Encoding]::new($false))
$envNames = 'PMC_TEST_REAL_MVN', 'PMC_TEST_REAL_JAVA', 'PMC_TEST_REAL_JAR', 'PMC_TEST_FAILING_JAR', 'CLASSPATH', 'JAVA_TOOL_OPTIONS', 'JDK_JAVA_OPTIONS', '_JAVA_OPTIONS'
$saved = @{}
foreach ($name in $envNames) {
    $saved[$name] = [Environment]::GetEnvironmentVariable($name, 'Process')
    [Environment]::SetEnvironmentVariable($name, $null, 'Process')
}
try {
    & $javac '-proc:none' '-classpath' $sandbox '-d' $sandbox $code
    if ($LASTEXITCODE) { throw "Synthetic Java compilation failed ($LASTEXITCODE)" }
    & $jar '--create' '--file' $artifact '--main-class' 'LoopbackFixture' '-C' $sandbox 'LoopbackFixture.class'
    if ($LASTEXITCODE) { throw "Synthetic JAR packaging failed ($LASTEXITCODE)" }
    [IO.File]::WriteAllText($code, 'public final class LoopbackFixture { public static void main(String[] args) { System.exit(42); } }', [Text.UTF8Encoding]::new($false))
    & $javac '-proc:none' '-classpath' $sandbox '-d' $sandbox $code
    if ($LASTEXITCODE) { throw "Synthetic startup failure fixture compilation failed ($LASTEXITCODE)" }
    & $jar '--create' '--file' $failingArtifact '--main-class' 'LoopbackFixture' '-C' $sandbox 'LoopbackFixture.class'
    if ($LASTEXITCODE) { throw "Synthetic failing JAR packaging failed ($LASTEXITCODE)" }
    $env:PMC_TEST_REAL_MVN = $mavenProgram
    $env:PMC_TEST_REAL_JAVA = $launch
    $env:PMC_TEST_REAL_JAR = $artifact
    $env:PMC_TEST_FAILING_JAR = $failingArtifact
    & $testProgram realMavenAndJar -o "$Report,txt"
    if ($LASTEXITCODE) {
        Get-Content -LiteralPath $Report
        throw "PMC runtime test failed ($LASTEXITCODE)"
    }
    Get-Content -LiteralPath $Report
} finally {
    foreach ($name in $envNames) {
        [Environment]::SetEnvironmentVariable($name, $saved[$name], 'Process')
    }
}
