@echo off
setlocal
cd /d "%~dp0"

where dumpbin >nul 2>nul
if errorlevel 1 (
  echo dumpbin not found. Run from an x64 Native Tools Command Prompt for VS.
  exit /b 1
)

powershell -ExecutionPolicy Bypass -File gen_exports.ps1
if errorlevel 1 exit /b 1

ml64 /nologo /c /Fo fwd.obj fwd.asm
if errorlevel 1 exit /b 1

cl /nologo /std:c++17 /O2 /EHsc /c /DNOMINMAX /DWIN32_LEAN_AND_MEAN d3d12_proxy.cpp
if errorlevel 1 exit /b 1

link /nologo /DLL /DEF:NUL /OUT:d3d12.dll d3d12_proxy.obj fwd.obj kernel32.lib user32.lib ole32.lib @exports.rsp
if errorlevel 1 exit /b 1

echo Built d3d12.dll
