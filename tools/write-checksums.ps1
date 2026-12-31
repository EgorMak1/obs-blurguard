$ErrorActionPreference = 'Stop'
$dist = Join-Path (Split-Path -Parent $PSScriptRoot) 'dist'
$lines = foreach ($name in 'BlurGuard-Setup-0.6.5-beta.2.exe','BlurGuard-0.6.5-beta.2-win64.zip') {
    $hash = (Get-FileHash -LiteralPath (Join-Path $dist $name)).Hash.ToLowerInvariant()
    "$hash  $name"
}
Set-Content -LiteralPath (Join-Path $dist 'SHA256SUMS.txt') -Value $lines -Encoding ascii
