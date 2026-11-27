$ErrorActionPreference = "Stop"

$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
$Src = Join-Path $Root "FH6CapsDiag.cpp"
$OutDir = Join-Path $Root "build"
$OutExe = Join-Path $OutDir "FH6CapsDiag.exe"
$Obj = Join-Path $OutDir "FH6CapsDiag.obj"

New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$vswhereCandidates = @(
    "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe",
    "${env:ProgramFiles}\Microsoft Visual Studio\Installer\vswhere.exe"
)

$vcvars = $null
$vswhere = $vswhereCandidates | Where-Object { Test-Path $_ } | Select-Object -First 1
if ($vswhere) {
    $vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if ($vsPath) {
        $candidate = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"
        if (Test-Path $candidate) {
            $vcvars = $candidate
        }
    }
}

if ($vcvars) {
    cmd /c "`"$vcvars`" >nul && cl.exe /nologo /EHsc /std:c++17 /W4 /DUNICODE /D_UNICODE `"$Src`" /Fe:`"$OutExe`" /Fo:`"$Obj`" /link dxgi.lib d3d12.lib"
    exit $LASTEXITCODE
}

if (Get-Command cl.exe -ErrorAction SilentlyContinue) {
    & cl.exe /nologo /EHsc /std:c++17 /W4 /DUNICODE /D_UNICODE $Src /Fe:$OutExe /Fo:$Obj /link dxgi.lib d3d12.lib
    exit $LASTEXITCODE
}

Write-Error "cl.exe not found. Install Visual Studio Build Tools with C++ and Windows SDK."
