$ErrorActionPreference = 'Stop'
$dist = Join-Path (Split-Path -Parent $PSScriptRoot) 'dist'
$lines = foreach ($name in 'BlurGuard-Setup-0.4.2-beta.1.exe','BlurGuard-0.4.2-beta.1-win64.zip') {
    $hash = (Get-FileHash -LiteralPath (Join-Path $dist $name)).Hash.ToLowerInvariant()
    "$hash  $name"
}
Set-Content -LiteralPath (Join-Path $dist 'SHA256SUMS.txt') -Value $lines -Encoding ascii
