param(
    [ValidateSet('Test', 'Production', 'Nv12', 'Nv12Test', 'Bgra', 'Compare', 'Core', 'All')]
    [string] $Mode = 'All'
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio/Installer/vswhere.exe'
$cmake = Get-Command cmake.exe -ErrorAction SilentlyContinue
if ($cmake) {
    $cmake = $cmake.Source
} elseif (Test-Path $vswhere) {
    $vs = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    $cmake = Join-Path $vs 'Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe'
}
if (-not $cmake -or -not (Test-Path $cmake)) { throw 'CMake 3.28+ not found' }
$ctest = Join-Path (Split-Path -Parent $cmake) 'ctest.exe'
$generator = if ($vs -like '*\18\*') { 'Visual Studio 18 2026' } else {
    $version = & $cmake --help
    if ($version -match 'Visual Studio 18 2026' -and (Test-Path $vswhere) -and
        (& $vswhere -latest -products '*' -version '[18.0,19.0)' -property installationPath)) {
        'Visual Studio 18 2026'
    } else { 'Visual Studio 17 2022' }
}

function Invoke-Checked($Program, [string[]] $Arguments) {
    & $Program @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$Program failed ($LASTEXITCODE)" }
}

$variants = switch ($Mode) {
    All { 'Test'; 'Production' }
    Compare { 'Production'; 'Bgra' }
    default { $Mode }
}
foreach ($variant in $variants) {
    $build = Join-Path $root "build/$($variant.ToLowerInvariant())"
    $options = switch ($variant) {
        Test { '-DOBS_CENSOR_TEST_BUILD=ON' }
        Nv12Test { '-DOBS_CENSOR_TEST_BUILD=ON' }
        Nv12 { '-DOBS_CENSOR_TEST_BUILD=OFF' }
        Bgra { '-DOBS_CENSOR_TEST_BUILD=OFF' }
        Production { '-DOBS_CENSOR_TEST_BUILD=OFF' }
        Core { '-DCENSOR_CORE_ONLY=ON' }
    }
    $nv12 = if ($variant -in 'Bgra','Core') { 'OFF' } else { 'ON' }
    Invoke-Checked $cmake @('-S', $root, '-B', $build, '-G', $generator, '-A', 'x64', $options, "-DBG_NV12_EXPERIMENT=$nv12")
    Invoke-Checked $cmake @('--build', $build, '--config', 'Release')
    Invoke-Checked $ctest @('--test-dir', $build, '-C', 'Release', '--output-on-failure')
    if ($variant -eq 'Core') { continue }
    $module = if ($variant -in 'Test','Nv12Test') { 'obs-censor-test' } else { 'obs-censor' }
    $stage = Join-Path $build 'package'
    Invoke-Checked $cmake @('--install', $build, '--config', 'Release', '--prefix', $stage)
    $dist = Join-Path $root 'dist'
    New-Item -ItemType Directory -Force $dist | Out-Null
    $archive = switch ($variant) {
        Test { 'BlurGuard-test-0.6.2-beta.1-win64.zip' }
        Nv12Test { 'BlurGuard-test-NV12-0.6.2-beta.1-win64.zip' }
        Nv12 { 'BlurGuard-NV12-0.6.2-beta.1-win64.zip' }
        Bgra { 'BlurGuard-BGRA-0.6.2-beta.1-win64.zip' }
        Production { 'BlurGuard-0.6.2-beta.1-win64.zip' }
    }
    $zip = Join-Path $dist $archive
    Compress-Archive -LiteralPath (Join-Path $stage $module) -DestinationPath $zip -Force
    if ($Mode -eq 'Compare' -and $variant -eq 'Production') {
        Copy-Item -LiteralPath $zip -Destination (Join-Path $dist 'BlurGuard-NV12-0.6.2-beta.1-win64.zip') -Force
    }
    Get-FileHash -LiteralPath $zip
}

if ($Mode -eq 'Compare') {
    $dist = Join-Path $root 'dist'
    $checksums = foreach ($name in 'BlurGuard-BGRA-0.6.2-beta.1-win64.zip','BlurGuard-NV12-0.6.2-beta.1-win64.zip') {
        "$((Get-FileHash -LiteralPath (Join-Path $dist $name)).Hash.ToLowerInvariant())  $name"
    }
    $checksums | Set-Content -LiteralPath (Join-Path $dist 'SHA256SUMS-comparison-0.6.2-beta.1.txt') -Encoding ascii
}
