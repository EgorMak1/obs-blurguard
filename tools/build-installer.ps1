$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$compiler = Join-Path $env:WINDIR 'Microsoft.NET/Framework64/v4.0.30319/csc.exe'
$zip = Join-Path $root 'dist/BlurGuard-0.6.5-beta.2-win64.zip'
$exe = Join-Path $root 'dist/BlurGuard-Setup-0.6.5-beta.2.exe'
if (-not (Test-Path -LiteralPath $zip)) { throw 'Сначала соберите рабочий ZIP.' }
& $compiler /nologo /target:winexe /platform:x64 /codepage:65001 /optimize+ "/out:$exe" "/resource:$zip,plugin.zip" /reference:System.IO.Compression.dll /reference:System.IO.Compression.FileSystem.dll /reference:System.Web.Extensions.dll (Join-Path $PSScriptRoot 'installer.cs')
if ($LASTEXITCODE -ne 0) { throw 'Сборка установщика завершилась ошибкой.' }
Get-FileHash -LiteralPath $exe
