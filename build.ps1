# Builds MultithreadedPhysicsNV.dll (32-bit) with the Visual Studio C++ tools.
# Usage:  powershell -ExecutionPolicy Bypass -File build.ps1 [-Install "<Fallout New Vegas folder>"]
param([string]$Install)
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $vswhere)) { throw "Visual Studio (Build Tools) not found. Install the 'Desktop development with C++' workload." }
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw "No Visual Studio installation with the C++ tools found." }
$vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvars32.bat'

$out = Join-Path $root 'out'
New-Item -ItemType Directory -Force $out | Out-Null
$cmd = "set `"PATH=%PATH%;${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer`" && `"$vcvars`" >nul && cl /nologo /std:c++17 /O2 /MT /EHsc /W4 /LD `"$root\src\main.cpp`" `"$root\src\debug.cpp`" /Fo`"$out\\`" /Fe`"$out\MultithreadedPhysicsNV.dll`" /link /NOLOGO user32.lib kernel32.lib"
cmd /c $cmd
if ($LASTEXITCODE -ne 0) { throw "Build failed." }
Copy-Item "$root\MultithreadedPhysicsNV.ini" $out -Force
Write-Host "Built: $out\MultithreadedPhysicsNV.dll"

if ($Install) {
    $plugins = Join-Path $Install 'Data\NVSE\Plugins'
    New-Item -ItemType Directory -Force $plugins | Out-Null
    Copy-Item "$out\MultithreadedPhysicsNV.dll" $plugins -Force
    if (-not (Test-Path "$plugins\MultithreadedPhysicsNV.ini")) { Copy-Item "$out\MultithreadedPhysicsNV.ini" $plugins }
    Write-Host "Installed to $plugins"
}
