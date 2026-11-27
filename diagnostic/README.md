# FH6 Pascal Capability Diagnostic

Standalone, read-only diagnostic utility for the Forza Horizon 6 / NVIDIA Pascal investigation.

## What it does

- Enumerates DXGI adapters.
- Attempts `D3D12CreateDevice` at feature levels 12_2, 12_1, 12_0, 11_1, 11_0.
- Queries key D3D12 capability checks via `ID3D12Device::CheckFeatureSupport`:
  - `D3D12_FEATURE_FEATURE_LEVELS`
  - `D3D12_FEATURE_SHADER_MODEL`
  - `D3D12_FEATURE_D3D12_OPTIONS`
  - `D3D12_FEATURE_D3D12_OPTIONS1`
  - `D3D12_FEATURE_D3D12_OPTIONS7` (Mesh Shader / Sampler Feedback tiers)
  - `D3D12_FEATURE_D3D12_OPTIONS12` (Enhanced Barriers)
  - `D3D12_FEATURE_ARCHITECTURE1`
  - `D3D12_FEATURE_GPU_VIRTUAL_ADDRESS_SUPPORT`
- Prints raw HRESULTs and returned values.

## Safety / scope

- **No game files are modified.**
- **No driver hooks, no DLL injection, no proxy installation.**
- Uses the normal system D3D12/DXGI runtime (`d3d12.dll`, `dxgi.dll`) as loaded by Windows.
- Do **not** place Agility SDK `D3D12Core.dll` next to this executable when you want to measure the system/runtime+driver baseline.

## Build (Windows, Visual Studio Build Tools)

Prerequisites:
- Visual Studio 2022 Build Tools (or VS 2022) with "Desktop development with C++"
- Windows 10/11 SDK with D3D12 headers that include `D3D12_FEATURE_DATA_D3D12_OPTIONS12` (recent SDK recommended)

Build:

```powershell
powershell -ExecutionPolicy Bypass -File .\build_diag.ps1
```

Output:

```text
diagnostic\build\FH6CapsDiag.exe
```

Manual build from a "x64 Native Tools Command Prompt for VS 2022":

```cmd
cl /nologo /EHsc /std:c++17 /W4 /DUNICODE /D_UNICODE FH6CapsDiag.cpp /Fe:FH6CapsDiag.exe /link dxgi.lib d3d12.lib
```

## Run

```powershell
.\build\FH6CapsDiag.exe > FH6CapsDiag.txt
```

Attach `FH6CapsDiag.txt` for review. The output includes adapter IDs, LUIDs, HRESULTs, and capability values.
