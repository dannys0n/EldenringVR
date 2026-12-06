param([string]$OutputDirectory)

$ErrorActionPreference = 'Stop'
if (!$OutputDirectory) {
    $OutputDirectory = Join-Path $PSScriptRoot '..\..\build\diagnostics'
}
$OutputDirectory = [IO.Path]::GetFullPath($OutputDirectory)
New-Item -ItemType Directory -Force -Path $OutputDirectory | Out-Null

$compiler = Join-Path $env:WINDIR 'Microsoft.NET\Framework64\v4.0.30319\csc.exe'
if (!(Test-Path -LiteralPath $compiler -PathType Leaf)) {
    throw 'The 64-bit .NET Framework C# compiler was not found.'
}
$exe = Join-Path $OutputDirectory 'ERVRFpsMonitor.exe'
& $compiler /nologo /target:winexe /platform:x64 /optimize+ /reference:System.Windows.Forms.dll /reference:System.Drawing.dll "/out:$exe" (Join-Path $PSScriptRoot 'Show-ERVRFps.cs') (Join-Path $PSScriptRoot 'MetaAswMonitor.cs')
if ($LASTEXITCODE) { throw 'The ERVR FPS monitor did not build.' }
Get-Item -LiteralPath $exe
