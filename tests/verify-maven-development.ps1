[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $Java,
    [Parameter(Mandatory)] [string] $Maven,
    [Parameter(Mandatory)] [string] $Repository
)

$ErrorActionPreference = 'Stop'
$java = (Resolve-Path -LiteralPath $Java).Path
$maven = (Resolve-Path -LiteralPath $Maven).Path
$repository = (Resolve-Path -LiteralPath $Repository).Path
$helper = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../installer/Invoke-MavenDevelopment.ps1')).Path
$root = (New-Item -Type Directory -Path (Join-Path ([IO.Path]::GetTempPath()) ("pmc-dev-test-" + [guid]::NewGuid().ToString('N').Substring(0,10)))).FullName
$lib = (New-Item -Type Directory -Path "$root/lib/src/main/java/example" -Force).FullName
$app = (New-Item -Type Directory -Path "$root/app/src/main/java/example" -Force).FullName
$resources = (New-Item -Type Directory -Path "$root/app/src/main/resources" -Force).FullName
$output = (New-Item -Type Directory -Path "$root/evidence").FullName
$ansi = [Text.Encoding]::ASCII

function Write-Fixture([string] $File, [string] $Value) {
    [IO.File]::WriteAllText($File, $Value, $ansi)
}

function Prepare([string] $Scenario, [string] $Expected, [bool] $Failure = $false) {
    $result = Join-Path $output "$([guid]::NewGuid()).args"
    $stdout = Join-Path $output "$Scenario.log"
    $stderr = Join-Path $output "$Scenario.error"
    $values = @('-NoProfile','-NonInteractive','-File',$helper,'-Source',$root,'-Recipe',$recipe,'-Result',$result,'-Java',$java)
    $timer = [Diagnostics.Stopwatch]::StartNew()
    $child = Start-Process -FilePath "$PSHOME/powershell.exe" -ArgumentList ($values | ForEach-Object { '"' + $_ + '"' }) `
        -WindowStyle Hidden -Wait -PassThru -RedirectStandardOutput $stdout -RedirectStandardError $stderr
    $elapsed = $timer.ElapsedMilliseconds
    if ($Failure) {
        if ($child.ExitCode -eq 0 -or (Test-Path -LiteralPath $result)) { throw "Failed compilation produced a launch: $Scenario" }
    } else {
        if ($child.ExitCode -ne 0 -or !(Test-Path -LiteralPath $result)) { throw "Preparation failed in $Scenario. See $stderr." }
        $actual = & $java "@$result"
        if ($LASTEXITCODE -ne 0 -or $actual -ne $Expected) { throw "Wrong output for $Scenario. Expected $Expected. Got $actual." }
        $script:latest = $result
    }
    $logged = @(Select-String -LiteralPath $stdout -Pattern '^Maven reported compiled modules|^Maven development staged package')
    [pscustomobject]@{scenario=$Scenario; ms=$elapsed; exit=$child.ExitCode;
        compiler=@($logged | ForEach-Object Line);
        reused=[bool](Select-String -LiteralPath $stdout -Pattern 'Reused the compiled classes' -Quiet); evidence=$stdout} |
        ConvertTo-Json -Compress
}

Write-Fixture "$root/pom.xml" @'
<project xmlns="http://maven.apache.org/POM/4.0.0">
    <modelVersion>4.0.0</modelVersion><groupId>example</groupId><artifactId>parent</artifactId><version>1</version>
    <packaging>pom</packaging><modules><module>lib</module><module>app</module></modules>
    <properties><maven.compiler.release>17</maven.compiler.release><project.build.sourceEncoding>UTF-8</project.build.sourceEncoding></properties>
    <build><plugins><plugin><groupId>org.apache.maven.plugins</groupId><artifactId>maven-compiler-plugin</artifactId><version>3.14.1</version></plugin></plugins></build>
</project>
'@
foreach ($module in 'lib','app') {
    $dependency = if ($module -eq 'app') { '<dependencies><dependency><groupId>example</groupId><artifactId>lib</artifactId><version>1</version></dependency></dependencies>' } else { '' }
    Write-Fixture "$root/$module/pom.xml" "<project><modelVersion>4.0.0</modelVersion><parent><groupId>example</groupId><artifactId>parent</artifactId><version>1</version></parent><artifactId>$module</artifactId>$dependency</project>"
}
$libFile = Join-Path $lib 'Library.java'
$appFile = Join-Path $app 'App.java'
$library = 'package example; public class Library { public static final String VALUE = "before"; }'
$program = @'
package example;

public class App {
    public static void main(String[] args) throws Exception {
        try (var stream = App.class.getResourceAsStream("/fixture.txt")) {
            String resource = stream == null ? "missing" : new String(stream.readAllBytes());
            boolean removed;
            try { Class.forName("example.RemoveMe", false, App.class.getClassLoader()); removed = false; }
            catch (ClassNotFoundException ignored) { removed = true; }
            System.out.println(Library.VALUE + "|" + resource + "|" + removed + "|" + args[0]);
        }
    }
}
'@
Write-Fixture $libFile $library
Write-Fixture $appFile $program
Write-Fixture "$lib/RemoveMe.java" 'package example; public class RemoveMe {}'
Write-Fixture "$resources/fixture.txt" 'first'
Write-Fixture "$lib/packge-info.java" '/** Fixture package documentation. */ package example;'

$recipe = Join-Path $output 'recipe.json'
$config = @{version=1; maven=$maven; repository=$repository; module='app'; profiles=''; properties=@();
    mainClass='example.App'; jvmArguments=@(); arguments=@('initial'); normalizePackageInfo=$true}
$config | ConvertTo-Json | Set-Content -LiteralPath $recipe -Encoding UTF8
Prepare 'cold' 'before|first|false|initial'
foreach ($trial in 1..3) { Prepare "warm-$trial" 'before|first|false|initial' }
$preserved = $latest
Write-Fixture $appFile $program.Replace('Library.VALUE + "|"', 'Library.VALUE + "-app|"')
Prepare 'single-file' 'before-app|first|false|initial'
$single = Get-Content -LiteralPath (Join-Path $output 'single-file.log')
if (!($single -match '^Maven reported compiled modules \(runtime pass\): 1 app=') -or
    !($single -match '^Maven development staged package documentation aliases: 1$')) {
    throw 'A single application edit was expected to compile only the application.'
}
Write-Fixture $libFile $library.Replace('before', 'after')
Prepare 'cross-module' 'after-app|first|false|initial'
Remove-Item -LiteralPath "$lib/RemoveMe.java"
Move-Item -LiteralPath "$resources/fixture.txt" -Destination "$resources/renamed.txt"
Prepare 'deletions' 'after-app|missing|true|initial'
$config.arguments = @('updated')
$config | ConvertTo-Json | Set-Content -LiteralPath $recipe -Encoding UTF8
Prepare 'recipe-change' 'after-app|missing|true|updated'
Write-Fixture $libFile 'broken source'
Write-Fixture "$app/Interrupted.java" 'package example; public class Interrupted {}'
Prepare 'compile-failure' '' $true
$previous = & $java "@$preserved"
if ($LASTEXITCODE -ne 0 -or $previous -ne 'before|first|false|initial') { throw 'The previous launch was changed.' }
Write-Fixture $libFile $library
Remove-Item -LiteralPath "$app/Interrupted.java"
$program = $program.Replace('System.out.println(', 'try { Class.forName("example.Interrupted"); throw new AssertionError("Orphaned source"); } catch (ClassNotFoundException expected) {} System.out.println(')
Write-Fixture $appFile $program.Replace('Library.VALUE + "|"', 'Library.VALUE + "-app|"')
Prepare 'recovery' 'before-app|missing|true|updated'
if (!(Test-Path -LiteralPath "$lib/packge-info.java") -or (Test-Path -LiteralPath "$lib/package-info.java")) {
    throw 'Normalization modified the source tree.'
}
$config.normalizePackageInfo = $false
$config | ConvertTo-Json | Set-Content -LiteralPath $recipe -Encoding UTF8
Prepare 'normalization-disabled' 'before-app|missing|true|updated'
if (Select-String -LiteralPath (Join-Path $output 'normalization-disabled.log') -Pattern 'staged package documentation aliases' -Quiet) {
    throw 'Normalization was used after disabling it.'
}
