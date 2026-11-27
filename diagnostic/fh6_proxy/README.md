# FH6 D3D12 Instrumentation Proxy

A `d3d12.dll` proxy for Forza Horizon 6 that forwards to the real system D3D12 (Agility SDK-aware through the system loader), enables DRED before device creation, instruments PSO/queue activity, and captures DRED output on device removal. Intended to help isolate GPU hangs (e.g. `DXGI_ERROR_DEVICE_HUNG` in `TrackPresentation11::RenderModelInstances`).

This is **instrumentation, not a fix**. It does not spoof capabilities, patch shaders, or replace the D3D12 runtime.

## What it does

- **Forwarding**: ordinal-preserving export stubs from system `d3d12.dll`; lazy init outside DllMain loader lock via `FwdDispatch`/`InitOnce`.
- **DRED setup (before `D3D12CreateDevice`)**: attempts `ID3D12DeviceRemovedExtendedDataSettings1` (fallback Settings) via real `D3D12GetDebugInterface`; enables AutoBreadcrumbs, PageFault, BreadcrumbContext (when supported) as `FORCE_ON`.
- **Hooks** (vtable patching, VirtualProtect checked/reported):
  - `ID3D12Device::CreateCommandQueue` (8), `CreateGraphicsPipelineState` (10), `CreateComputePipelineState` (11), `GetDeviceRemovedReason` (37)
  - `ID3D12Device1::CreatePipelineLibrary` (44) when available
  - `ID3D12Device2::CreatePipelineState` (47, stream desc) when available
  - `ID3D12CommandQueue::ExecuteCommandLists` (10), `Signal` (14), `Wait` (15)
  - `ID3D12PipelineLibrary::LoadGraphicsPipeline` (9), `LoadComputePipeline` (10), `ID3D12PipelineLibrary1::LoadPipeline` (13, per SDK 10.0.26100.0)
- **Logging**: bounded in-memory ring buffer (4096 x 384 bytes), QPC + local timestamps. No per-event file writes. Flushed to `d3d12_proxy.log` on device removal capture. `OutputDebugStringA` optional/disabled by default (`DebugOutput=0`).
- **PSO logging**: compact deduped by default (`LogPSO=1`); verbose `LogPSO=2`; off `LogPSO=0`. Graphics/compute PSOs distinguished (`PSO[...]` / `CPSO[...]`). Shader bytecode/stream memory ranges validated before read/dump. No shader dumping by default.
- **Device removal capture**: atomic one-shot guard; logs reason, exec count, last exec QPC; queries `ID3D12DeviceRemovedExtendedData1` for `GetAutoBreadcrumbsOutput1` (fallback to `GetAutoBreadcrumbsOutput`), logs command list/queue debug names, breadcrumb contexts, and op window with completed/next distinction and truncation markers; logs page-fault VA/allocation nodes; flushes log.

## Build

Requires Visual Studio Build Tools (Desktop C++), Windows SDK, x64 Native Tools prompt. No DXC dependency.

```bat
build.bat
```

`build.bat` runs `dumpbin` on your system `d3d12.dll` to generate ordinal-preserving export forwarders, so build on a Windows version matching your target.

## Install

Copy `d3d12.dll` and `d3d12_proxy.ini` next to `ForzaHorizon6.exe`. Remove them to uninstall.

Outputs next to the proxy:
- `d3d12_proxy_loaded.txt` - load marker
- `d3d12_proxy.log` - log
- `d3d12_proxy_dump\` - shader dumps when `DumpShaders=1`

## Notes

- Based on the same D3D12 export-forwarding/vtable-hooking technique used by [Juranec/fh6-pascal-shadows-fix](https://github.com/Juranec/fh6-pascal-shadows-fix) (MIT). This implementation is a simplified instrumentation-only variant.
- `DumpShaders=1` can write many files and add overhead; use only for targeted repros.
- If the game becomes unstable with hooks enabled, set `InstallHooks=0` to confirm the proxy itself is not the cause.
