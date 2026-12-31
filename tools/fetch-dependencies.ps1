$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$deps = Join-Path $root '.deps'
New-Item -ItemType Directory -Force $deps, (Join-Path $deps 'detector') | Out-Null

function Get-VerifiedArchive($Url, $RelativePath, $Sha256) {
    $archive = Join-Path $deps $RelativePath
    if ((Test-Path -LiteralPath $archive) -and (Get-FileHash -LiteralPath $archive).Hash -eq $Sha256) {
        return $archive
    }
    Write-Host "Downloading $Url"
    & curl.exe -fLsS --retry 2 --connect-timeout 15 --max-time 600 $Url -o "$archive.part"
    if ($LASTEXITCODE -ne 0) { throw "Download failed: $Url" }
    if ((Get-FileHash -LiteralPath "$archive.part").Hash -ne $Sha256) {
        throw "SHA-256 mismatch: $Url"
    }
    Move-Item -LiteralPath "$archive.part" -Destination $archive -Force
    return $archive
}

$obs = 'https://github.com/obsproject/obs-studio/releases/download/33.0.3'
$portable = Get-VerifiedArchive "$obs/OBS-Studio-33.0.3-Windows-x64.zip" 'obs-portable.zip' '18a68c325adbda6f6082d5281021a8d1e35a6432842800618e8690b71925c107'
$sources = Get-VerifiedArchive "$obs/OBS-Studio-33.0.3-Sources.tar.gz" 'obs-source.tar.gz' '784879e4ce0c5cc69a34bb6ae0ed7f0a7c5fad59950ba04c3b43614f1df41a0c'
$ort = Get-VerifiedArchive 'https://api.nuget.org/v3-flatcontainer/microsoft.ml.onnxruntime.directml/1.24.4/microsoft.ml.onnxruntime.directml.1.24.4.nupkg' 'detector/onnxruntime-directml.1.24.4.nupkg' '57E9F11B73437BEF7A309496135D4C1F96B1A8E9DDBA60013FA27BFC1D788681'
$dml = Get-VerifiedArchive 'https://api.nuget.org/v3-flatcontainer/microsoft.ai.directml/1.15.4/microsoft.ai.directml.1.15.4.nupkg' 'detector/directml.1.15.4.nupkg' '4E7CB7DDCE8CF837A7A75DC029209B520CA0101470FCDF275C1F49736A3615B9'

$portableRoot = Join-Path $deps 'obs-portable'
if (-not (Test-Path (Join-Path $portableRoot 'portable_mode.txt'))) {
    Expand-Archive -LiteralPath $portable -DestinationPath $portableRoot -Force
    New-Item -ItemType File -Path (Join-Path $portableRoot 'portable_mode.txt') -Force | Out-Null
}
$sourceRoot = Join-Path $deps 'obs-source'
if (-not (Test-Path (Join-Path $sourceRoot 'obs-studio-33.0.3-sources/libobs/obs-module.h'))) {
    New-Item -ItemType Directory -Force $sourceRoot | Out-Null
    & tar.exe -xf $sources -C $sourceRoot 'obs-studio-33.0.3-sources/libobs'
    if ($LASTEXITCODE -ne 0) { throw 'Could not extract libobs headers' }
}

if (-not (Test-Path -LiteralPath "$sourceRoot/obs-studio-33.0.3-sources/frontend/api/obs-frontend-api.h")) {
    & tar.exe -xf $sources -C $sourceRoot 'obs-studio-33.0.3-sources/frontend/api'
    if ($LASTEXITCODE -ne 0) { throw 'Could not extract OBS frontend headers' }
}

foreach ($package in @(@{Archive = $ort; Path = 'detector/ort'}, @{Archive = $dml; Path = 'detector/dml'})) {
    $destination = Join-Path $deps $package.Path
    $completed = Join-Path $destination '.extracted'
    if (-not (Test-Path $completed)) {
        New-Item -ItemType Directory -Force $destination | Out-Null
        & tar.exe -xf $package.Archive -C $destination
        if ($LASTEXITCODE -ne 0) { throw "Could not extract $($package.Archive)" }
        New-Item -ItemType File -Path $completed -Force | Out-Null
    }
}

# Build against the Qt SDK pinned by OBS 33.0.3. OBS supplies the runtime DLLs.
$qtUrl = 'https://github.com/obsproject/obs-deps/releases/download/2026-10-23/windows-deps-qt6-2026-10-23-x64.zip'
$qt = Get-VerifiedArchive $qtUrl 'obs-qt-2026-10-23-x64.zip' '78cd7a138464bb6edcdd3b85fcd63a5a7c69e369629963f3bc395bab74fb3f47'
$qtRoot = Join-Path $deps 'obs-qt-2026-10-23-x64'
if (-not (Test-Path -LiteralPath "$qtRoot/.extracted")) {
    New-Item -ItemType Directory -Force $qtRoot | Out-Null
    & tar.exe -xf $qt -C $qtRoot
    if ($LASTEXITCODE -ne 0) { throw 'Could not extract Qt SDK headers and libraries' }
    New-Item -ItemType File -Path "$qtRoot/.extracted" -Force | Out-Null
}
