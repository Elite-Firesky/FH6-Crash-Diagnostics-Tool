# FH6 Pascal Crash Investigation

## Workspace

- `forzahorizon6.exe.12244.dmp` — full user-mode minidump, ~11.74 GiB (`12606484776` bytes).
- `diagnostic/FH6CapsDiag_actual.txt` — D3D12 capability probe output from this machine.
- `diagnostic/FH6CapsDiag.cpp` — probe source.
- WinDbg: `WinDbgX.exe` stub detected at `C:\Users\Administrator\AppData\Local\Microsoft\WindowsApps\WinDbgX.exe`; user ran WinDbg 10.0.29680.1004.

## Target / environment (from dump + diag)

- Game: `forzahorizon6.exe` 6.483.970.0, timestamp `Tue Nov 3 22:33:22 2026 (6AEA6132)`, path `C:\Program Files (x86)\Steam\steamapps\common\ForzaHorizon6\forzahorizon6.exe`.
- OS: Windows 10 19045 (22H2), 8 logical processors, x64.
- GPU: NVIDIA GeForce GTX 1070 Ti (Pascal GP104), `VEN_10DE DEV_1B82 SUBSYS_861D1043 REV_A1`, 8 GB VRAM. Driver `32.0.15.8266` / `582.66` (`nvwgf2umx.dll`, `nvldumdx.dll`, `nvapi64.dll`).
- D3D12 stack in process: game-bundled Agility SDK `D3D12Core.dll` 1.619.2.0 (`C:\...\ForzaHorizon6\D3D12\D3D12Core.dll`) and game-bundled `d3d12.dll`; system `dxgi.dll` 10.0.19041.7802.
- Pascal caps (from diag): FL 12_1 max, SM 6_5 max, MeshShaderTier NOT_SUPPORTED, SamplerFeedbackTier NOT_SUPPORTED, EnhancedBarriers OPTIONS12 query `E_INVALIDARG`, ResourceHeapTier 1, ResourceBindingTier 3.

## Crash summary

- **Faulting thread**: `0:044`, tid `2fd4.1e14`.
- **Exception**: `c0000005` Access violation, write to address `0x0`.
- **Faulting instruction**: `forzahorizon6+0x493ab05` — `mov dword ptr [0],0`. This is an intentional fatal-crash trap (not a random null deref).
- **DXGI codes present**: `rsi=0x887a0006` (`DXGI_ERROR_DEVICE_HUNG`) at crash; frame 1/2 args include `0x887a0005` (`DXGI_ERROR_DEVICE_REMOVED`) and `0x887a0006`.
- **Decoded message pointer**: `rdx` at frame 1 points to string at `0000027504e1c600`, begins `[HUNG] Frame::ApplyRenderMode...` and contains `TrackPresentation11::RenderModelInstances` / `Model Instances ...` (best-effort decode from `dq`; confirm with `da 0000027504e1c600`).
- **Vendor/device in args**: frame 0 stack shows `0x10DE` / `0x1B82` (GTX 1070 Ti), consistent with device-hung reporting.

`!analyze -v -hang` reports `APPLICATION_HANG_BusyHang` because WER is waiting inside `WerpReportFault` after the fatal AV; ignore it — the real exception is the AV/device-hung fatal path.

## Module versions (lmv)

- `forzahorizon6.exe` 6.483.970.0, timestamp `Tue Nov 3 22:33:22 2026 (6AEA6132)`, size `0B3FD000`, path `C:\Program Files (x86)\Steam\steamapps\common\ForzaHorizon6\forzahorizon6.exe`.
- `D3D12Core.dll` 1.619.2.0 (pre-release), timestamp `Thu Apr 16 05:07:29 2026 (69E06081)`, path `...\ForzaHorizon6\D3D12\D3D12Core.dll`, MS DirectX 12 Core Runtime.
- `nvwgf2umx.dll` 32.0.15.8266 (582.66), timestamp `Tue Jun 9 11:08:50 2026 (6A27E632)`, path `C:\Windows\System32\DriverStore\FileRepository\nv_dispi.inf_amd64_2cd601990a58e0e1\nvwgf2umx.dll`.

## Event log evidence (user-provided)

- **Application Error 1000** (`2026-11-27T08:57:40.8567864Z`, host `WIN-9MT51JM7Q1U`): `forzahorizon6.exe` 6.483.970.0 faulted at offset `0x493ab05`, exception `0xc0000005`, PID `0x2fd4`, start `0x01dd7e4afab854bf`, ReportId `5692d4de-f878-474a-89e8-43852dbceac2`. Matches this dump exactly.
- **System nvlddmkm Event 153** (3 events within ~10s, first at `2026-11-27T08:57:29.6201558Z`, `\Device\Video3`, `Error occurred on GPUID: 100`). Message table not resolved on host, but events corroborate a driver/GPU-level fault ~11s before the app fatal report. Combined with in-dump `DXGI_ERROR_DEVICE_HUNG`, this strongly supports a real NVIDIA GPU hang/reset event, not just an app-side false positive.
- **LiveKernelReports/WATCHDOG**: no recent dumps (all ~half year old). FH6 likely caught device removal and crashed before Windows emitted a live kernel watchdog dump.
- **FH6 local crash report** (`C:\Users\Administrator\AppData\Local\ForzaHorizon6\Upload_CrashReport.xml`, UTC `2026-11-27_08-57-38`, same crash): confirms same signature - `REASON="Video card"`, `REASON_INFO="0xffffffff887a0006"`, `D3D_HR_ERROR="0x887a0005"`, `BUCKET="[HUNG] Frame::Apply|RenderMode::PreRender|CPresentationView::PreRender|FocusCarCubemap|Track|Presentation11::TrackPresentation11::RenderModelInstances|Model Instances ATC"`, same stack hash/trace. VRAM used ~4.25 GB / 7.65 GB budget (not exhausted). Settings at crash: Reflection=Extreme, CarLOD=Extreme, RTGI/RTReflection/SSR/SSGI/Shadows Off, XeSS NativeAA, 1920x1080, preset Custom.

## Disassembly / fatal path

### Intentional crash (frame 0)

```
forzahorizon6+0x493aa70:  ; fatal handler variant A
  mov qword ptr [forzahorizon6!D3D12SDKPath+0x42940],0
  xor r8d,r8d
  xor edx,edx
  lea rcx,[forzahorizon6!D3D12SDKVersion+0x596250]  ; log/message string?
  call forzahorizon6+0x3337820                       ; logger/report
  mov dword ptr [0],0                                ; intentional crash
  ...

forzahorizon6+0x493aaa0:  ; fatal handler variant B (takes args)
  ... saves rcx/rdx/r8/r9, stack args ...
  mov byte ptr [forzahorizon6!D3D12SDKPath+0x42939],0
  mov qword ptr [forzahorizon6!D3D12SDKPath+0x42940],1
  mov qword ptr [forzahorizon6!D3D12SDKPath+0x1bd1290],rax  ; stores arg30
  ... computes value from args40/48, calls +0x493db40 ...
  lea rcx,[forzahorizon6!D3D12SDKVersion+0x596260]
  call forzahorizon6+0x3337820                       ; logger/report
  mov dword ptr [0],0                                ; intentional crash (faulting rip)
```

Frame 0 is the `mov dword ptr [0],0` at `+0x493ab05`, the fall-through crash from variant B.

### Callers (from stack, un-symbolized)

```
00 forzahorizon6+0x493ab05  ; fatal crash trap (variant B fallthrough)
01 forzahorizon6+0x356be58  ; cleanup/epilogue after fatal report call; args include 887a0006, msg ptr, 10de, 1b82
02 forzahorizon6+0x3589d4d  ; checks HRESULT/device state; calls fatal handlers at +0x3589d5c/+0x3589d70 in nearby paths
03 forzahorizon6+0x356b764
04 forzahorizon6+0x3568338
05 forzahorizon6+0x35770c7
06 forzahorizon6+0x28c9d2e
...
18 forzahorizon6+0x293b8b7
19 forzahorizon6+0x4951d16
1a kernel32!BaseThreadInitThunk
1b ntdll!RtlUserThreadStart
1c forzahorizon6+0x545eb6a
```

## Key observations

- **Confirmed device-hung fatal path**. Frame 2 (`forzahorizon6+0x3589d10`) checks HRESULT in `ecx`; if `0x887A0005` (DEVICE_REMOVED), it gets the D3D12 device from global `forzahorizon6!D3D12SDKPath+0x1af1c78` (`[rax+30h]`), calls vtable `+0x128` (`GetDeviceRemovedReason`), then passes reason to `forzahorizon6+0x356b8b0`. If `0x8007000E` (OOM), it calls fatal variant A (`+0x493aa70`).
- **Removed reason mapping confirmed** (`uf forzahorizon6+0x356b8b0`): builds a reason string (`887A0006` -> `[HUNG]...` at `D3D12SDKVersion+0x25a8`), then calls fatal reporter `forzahorizon6+0x493aaa0(ecx=esi, rdx=message, r8=[global+1160h], r9=[global+1164h])`. Reporter logs and traps via `mov dword ptr [0],0`.
- **This dump**: `esi=0x887A0006` (`DXGI_ERROR_DEVICE_HUNG`). Message: `[HUNG] Frame::Apply|RenderMode::PreRender|CPresentationView::PreRender|FocusCarCubemap|Track|Presentation11::TrackPresentation11::RenderModelInstances|Model Instances ATC`.
- **Device chain confirmed**: `D3D12SDKPath+0x1af1c78 -> 00000274c28dd680`, `[+30h] -> 0000027e58b9a370` (D3D12Core `CLayeredObject<CDevice>::CContainedObject`). `dt D3D12Core!CDevice` unavailable (no private types); raw `dq`/`!address` show heap object only.
- **Fence-stall detector exists but is not this crash path**. `forzahorizon6+0x356b764` polls fence `GetCompletedValue` (`vtable+0x40`, `rdi+330h`) against target `rbp`; on timeout it waits via `SetEventOnCompletion`/`WaitForSingleObject(1000ms)`. After 3 intervals with no progress it calls `356b8b0(0x102)`. This dump took the explicit device-removed/hung path instead.
- **User-reported symptoms**: random timing (boot / ~20 min / ~2 hr); overclock faster, underclock does not stop; higher settings faster, minimum does not stop; VRAM never maxes; no flicker/black screen/system-wide TDR symptoms observed; FH6 freezes then pops error; other apps (e.g. BDO in tray) unaffected. This strongly suggests a **workload-triggered GPU hang in FH6**, not VRAM exhaustion or deterministic missing-feature gate.
- **Pascal capability gaps remain plausible hang triggers**: FL 12_1, SM 6.5, no mesh shaders, no sampler feedback, no enhanced barriers/OPTIONS12, ResourceHeapTier 1. Agility SDK `D3D12Core.dll 1.619.2.0`, NV driver `32.0.15.8266` (582.66).

## Next debugging steps

### 1. Improve DRED capture quality (highest value)

- **Map `UnknownOp(46)` and missing breadcrumb ops** in `diagnostic/fh6_proxy/d3d12_proxy.cpp`; current op history is mostly UnknownOp/BeginEvent/EndEvent, limiting usefulness.
- **Write DRED dump to a dedicated file** (e.g. `d3d12_proxy_dred.txt`) on removal, in addition to ring buffer. The 4096-line ring buffer overwrites startup/DRED-enable lines during long sessions.
- **Capture more context**: queue type/name, command list debug name, last completed/next-not-completed already present; add per-queue last ExecuteCommandLists count/QPC and, if cheap, last signaled fence/value.
- **Treat all-completed breadcrumbs cautiously**: this capture had `completed=X/X` for all 64 nodes and `DRED_PF1 vaddr=0x0`; absence of an incomplete breadcrumb is not proof of no hang in those lists.

### 2. Correlate across crashes

- Collect `d3d12_proxy.log`, `CrashReport.xml`, and nvlddmkm/Application Error events for each repro. Compare buckets/contexts: prior `Model Instances ATC` vs 14:55:47 `ProceduralUseZPrepass` - both Track/render-model related but different passes.
- If DRED keeps showing completed nodes only, consider adding lightweight command-list/queue execution markers (runtime-verified) or using external tooling that can capture GPU execution state.

### 3. Dump-deepening in WinDbg (limited yield)

```text
dq 0000027e58b9a370 L120
ln poi(0000027e58b9a370)
x D3D12Core!*DRED*
x D3D12Core!*DeviceRemovedExtendedData*
```

### 4. Isolate pass/settings (workaround hunting, not proof)

Buckets seen so far: `FocusCarCubemap|Track|Presentation11::TrackPresentation11::RenderModelInstances|Model Instances ATC` and `Frame::Apply|RenderMode::World|RenderOpaque|Track|ProceduralUseZPrepass`. Test settings affecting Track/model rendering, cubemaps/reflections, shadows, SSR/SSGI, procedural/Z-prepass-related quality options. Avoid claiming a fix unless reproduced A/B.
## Hypotheses (unconfirmed)

- **H1 (most plausible): Pascal/driver-sensitive GPU hang in FH6 Track rendering passes** - device removal is real (`DXGI_ERROR_DEVICE_HUNG` + nvlddmkm 153), but bucket varies (`Model Instances ATC`, `ProceduralUseZPrepass`). This points to workload-triggered hang/marginal GPU behavior on GP104/NV 582.66 rather than one deterministic missing D3D12 feature. Specific draw/shader/PSO still unknown.
- **H2: Agility SDK 1.619.2.0 + Pascal driver interaction** — possible contributing factor.
- **H3: General GPU instability/power/OC** — underclock/min settings not stopping it argues against simple instability, but not fully ruled out.

## Proxy instrumentation (2026-11-27, DRED build)

- **Built** `diagnostic/fh6_proxy/d3d12.dll` - D3D12 export-forwarding proxy with instrumentation-only hooks. No shader patching, no capability spoofing, no D3D12 runtime replacement.
- **Hooks**: Device `CreateCommandQueue/CreateGraphicsPipelineState/CreateComputePipelineState/GetDeviceRemovedReason`; Device1 `CreatePipelineLibrary`; Device2 `CreatePipelineState`; Queue `ExecuteCommandLists/Signal/Wait`; PipelineLibrary `LoadGraphicsPipeline/LoadComputePipeline`; PipelineLibrary1 `LoadPipeline`. DRED enable attempted before `D3D12CreateDevice` (`ID3D12DeviceRemovedExtendedDataSettings1` preferred; fallback `Settings`). Capture on first failed `GetDeviceRemovedReason`.
- **Logging**: 4096x384-line in-memory ring buffer, QPC+local timestamps. `d3d12_proxy.log` flushed only on device-removal capture; normal exit loses ring buffer. Startup lines can roll off during long sessions.
- **Observed (old verbose build, crash repro attempt)**: 4 `D3D12CreateDevice` calls, all `S_OK`; no hook/original-call failures. Crash log tail contained only PSO-creation records - inconclusive because DEVICE_HUNG occurs during GPU execution.
- **Observed (compact build, ~30 min no crash)**: ~8k lines, manageable.
- **Repro 2026-11-27 ~12:28:59 local** (settings unconfirmed): last PSO log `12:28:15.017`; nvlddmkm 153 at `12:28:36, 12:28:36, 12:28:46`; Application Error 1000 at `12:28:59`. ~44s gap between last PSO creation and crash - consistent with GPU execution hang in already-created PSO/pass.

## Repro 2026-11-27 14:55:47 local (DRED capture)

- **Artifacts**: `C:\Program Files (x86)\Steam\steamapps\common\ForzaHorizon6\d3d12_proxy.log` (501567 bytes, 4096 lines, flushed 14:55:47), `d3d12_proxy_loaded.txt`, `C:\Users\Administrator\AppData\Local\ForzaHorizon6\CrashReport.xml`, `HangReport.xml`.
- **Windows events**: nvlddmkm 153 at `14:55:39`, `14:55:39`, `14:55:47` (System, `\Device\Video3` pattern as before; message body empty in queried output). Application Error 1000 at `14:55:58`, fault `forzahorizon6.exe+0x493ab05`, exception `0xc0000005`, process 0xa0c.
- **CrashReport.xml**: same fatal signature/fault offset as prior dump (`REASON=Video card`, `REASON_INFO=0xffffffff887a0006`, `D3D_HR_ERROR=0x887a0005`, `STACK_HASH=0xe7a0669b`, stack starts `0x493ab05,0x356be58,0x3589d4d,...`). **Different bucket**: `[HUNG] Frame::Apply|RenderMode::World|RenderOpaque|Track|ProceduralUseZPrepass` (prior: `FocusCarCubemap|Track|Presentation11::TrackPresentation11::RenderModelInstances|Model Instances ATC`). VRAM 6545870848 / 7539507200 budget, shared 714084352 / 7860816384 - not exhausted. Settings: RTGI/RTReflection off, Reflection High, SSR Ultra, Shadows Low, NightShadows Off, CarLOD High, Shader Extreme, VolumetricFog Off, Particles VeryLow, 1080p/60/VSync off.
- **Proxy capture**: `DEVICE_REMOVED reason=0x887a0006 ExecuteCommandLists=1488780 lastExecSubmitQpc=594757706038 qpc=594759879354`. DRED auto-breadcrumbs Output1 dump present (64 nodes). `DRED_PF1 vaddr=0x0` (no useful page-fault address).
- **DRED breadcrumbs**: all reported nodes show `completed=X/X`; no incomplete/next-not-completed breadcrumb observed. Op history is mostly `UnknownOp(46)`/`BeginEvent`/`EndEvent` (proxy op enum incomplete). Breadcrumb contexts include `ProceduralRenderZPrepass`, `Presentation11::TrackPresentation11::RenderModelInstances`, `Model Instances ATC`, `ProceduralUseZPrepass`, `Shadow Render`, etc. Node 14 contains contexts matching the crash bucket (`ProceduralRenderZPrepass` breadcrumb 1/13, `ProceduralUseZPrepass` breadcrumb 15), but node 14 is fully completed.
- **Interpretation (cautious)**: DRED capture worked, but did not isolate an in-flight GPU op. All-completed breadcrumbs + `vaddr=0x0` page fault means this capture does not pinpoint the hung draw/dispatch/shader. Possible reasons include TDR/breadcrumb state normalization, hang outside breadcrumb-granular op tracking, unmapped op 46, or queue/command-list not represented as expected. The bucket change across crashes reinforces workload-sensitive GPU hang on Pascal rather than one deterministic PSO/feature gate.

## Repro 2026-11-27 15:57:46 local (DRED capture - incomplete boundary found)

- **Artifacts**: `C:\Program Files (x86)\Steam\steamapps\common\ForzaHorizon6\d3d12_proxy.log` (1,019,976 bytes, 15:57:46), `d3d12_proxy_loaded.txt`, `C:\Users\Administrator\AppData\Local\ForzaHorizon6\CrashReport.xml`.
- **Windows events**: nvlddmkm 153 at **15:57:38, 15:57:39, 15:57:46** (System). Application Error 1000 at **15:57:58**, fault `forzahorizon6.exe+0x493ab05`, exception `0xc0000005`, process `0x2d40`.
- **CrashReport.xml**: same fatal signature (`REASON=Video card`, `REASON_INFO=0xffffffff887a0006`, `D3D_HR_ERROR=0x887a0005`, `STACK_HASH=0xe7a0669b`, same stack). Bucket: `[HUNG] Frame::Apply|RenderMode::PreRender|CPresentationView::PreRender|FocusCarCubemap|Track|Presentation11::TrackPresentation11::RenderModelInstances`. VRAM 6,430,396,416 / 7,592,013,824 - not exhausted.
- **Proxy capture**: `DEVICE_REMOVED reason=0x887a0006 ExecuteCommandLists=727122 lastExecSubmitQpc=631935915134 qpc=631954968858`. `DRED_PF1 vaddr=0x0`. DRED AB1 summary: `nodes_examined=94 hard_limit=256 node_limit_reached=0 budget_exhausted=1 more_nodes_may_remain=1 stop_reason=dred_line_budget_exhausted dred_log_records_omitted=2 dred_budget_remaining=0`.
- **Key DRED finding (node 69, incomplete)**:
  - `DRED_AB1[69] cmdList=000001EE6101DBA0 cmdQueue=000001ED88FE2F60 count=21 contexts=20`
  - `breadcrumbs=21 rawLast=4 rawReadable=1 clampedLast=4 incomplete=1`
  - `last-completed idx=3 raw=4 op=BeginEvent(1)`; `next-not-completed idx=4 op=BeginEvent(1)`
  - Ops: `0=BeginCommandList(46), 1=BeginEvent, 2=EndEvent, 3=BeginEvent <last-completed>, 4=BeginEvent <next-not-completed>, 5=EndEvent, ... 20=EndEvent` (all 21 logged).
  - Context correlation at boundary: `index=3 op=BeginEvent(1) context=Presentation11::TrackPresentation11::RenderModelInstances` (ctx 2,3); `index=4 op=BeginEvent(1) context=Model Instances ATC` (ctx 4,5). Other contexts in same list include `ProceduralRenderZPrepass`, `Cubemap Terrain`, `ProceduralUseZPrepass`, `ProceduralNoZPrepass`, `Presentation11::TrackPresentation11::RenderModelInstances`.
- **Nodes 70-94**: all `incomplete=1 rawLast=0 next-not-completed idx=0 op=BeginCommandList(46)` - never started; consistent with queued work behind the hung command list.
- **Interpretation (cautious)**: this is the first capture with a readable incomplete DRED boundary. The boundary aligns strongly with the CrashReport bucket (`...|Track|Presentation11::TrackPresentation11::RenderModelInstances` / `Model Instances ATC`). DRED op history contains only BeginCommandList/BeginEvent/EndEvent markers; no Draw/Dispatch/ExecuteIndirect op is recorded in this command list's breadcrumb history. Therefore we have a **pass/context boundary** (Model Instances ATC, inside TrackPresentation11::RenderModelInstances), not the exact GPU draw/dispatch/shader. The hang may be in work submitted between BeginEvent(idx=4) and the next recorded breadcrumb, but that work is not represented as a DRED breadcrumb op in this capture.

## Repro 2026-11-27 17:13:09 local (DRED capture - ProceduralUseZPrepass boundary)

- **Artifacts**: `C:\Program Files (x86)\Steam\steamapps\common\ForzaHorizon6\d3d12_proxy.log` (1,082,344 bytes, 17:13:09), `C:\Users\Administrator\AppData\Local\ForzaHorizon6\CrashReport.xml`.
- **Windows events**: nvlddmkm 153 at **17:13:01, 17:13:02, 17:13:09**. Application Error 1000 at **17:13:12**, fault `forzahorizon6.exe+0x493ab05`, `0xc0000005`, pid `0x261c`.
- **CrashReport.xml**: same fatal signature (`REASON_INFO=0xffffffff887a0006`, `D3D_HR_ERROR=0x887a0005`, `STACK_HASH=0xe7a0669b`). Bucket: `[HUNG] Frame::Apply|RenderMode::World|RenderOpaque|Track|ProceduralUseZPrepass`. VRAM 4,548,026,368 / 7,645,167,616 - not exhausted.
- **Proxy capture**: `DEVICE_REMOVED reason=0x887a0006 ExecuteCommandLists=1562249 lastExecSubmitQpc=677180543777 qpc=677186096899`. `DRED_PF1 vaddr=0x0`. `DRED_AB1_SUMMARY nodes_examined=115 nodes_logged=115 hard_limit=256 node_limit_reached=0 budget_exhausted=0 more_nodes_may_remain=0 stop_reason=end_of_list dred_log_records_omitted=0 dred_budget_remaining=1785`.
- **Key DRED finding (node 94, incomplete, only in-progress node)**:
  - `DRED_AB1[94] cmdList=0000024B50387580 cmdQueue=00000249633ADB60 count=5 contexts=4 priority=incomplete_or_unknown`
  - `breadcrumbs=5 rawLast=2 rawReadable=1 clampedLast=2 incomplete=1`
  - `last-completed idx=1 raw=2 op=BeginEvent(1)`; `next-not-completed idx=2 op=EndEvent(2)`
  - Ops: `0=BeginCommandList(46), 1=BeginEvent(1) <last-completed>, 2=EndEvent(2) <next-not-completed>, 3=BeginEvent(1), 4=EndEvent(2)`.
  - Contexts: `index=1 op=BeginEvent(1) context=ProceduralUseZPrepass` (ctx 0,1), `index=3 op=BeginEvent(1) context=ProceduralUseZPrepass` (ctx 2,3).
  - Submit correlation: `cmdList=0000024B50387580` most recent match `exec=1562220 qseq=1452533 queue=00000249633ADB60 qpc=677104574106 batch=45` (also matched older execs 1562190/1562159/1562129 on same queue).
- **Nodes 95-115**: `incomplete=1 rawLast=0 next-not-completed idx=0 op=BeginCommandList(46)` - never started.
- **Interpretation (cautious)**: the in-flight boundary is inside `ProceduralUseZPrepass` scope (between BeginEvent idx=1 and EndEvent idx=2). This matches the CrashReport bucket exactly. As before, DRED breadcrumb history contains only event markers; no Draw/Dispatch/ExecuteIndirect op is recorded. We have a tighter pass/scope boundary and submit correlation, but still not the exact GPU draw/dispatch/shader/PSO.

## Repro 2026-11-27 17:31:20 local (draw-level DRED boundary)

- **Artifacts**: `C:\Program Files (x86)\Steam\steamapps\common\ForzaHorizon6\d3d12_proxy.log` (1,128,420 bytes, 17:31:20), `C:\Users\Administrator\AppData\Local\ForzaHorizon6\CrashReport.xml`.
- **Windows events**: nvlddmkm 153 at **17:31:12, 17:31:13, 17:31:20**. Application Error 1000 at **17:31:21**, fault `forzahorizon6.exe+0x493ab05`, `0xc0000005`, pid `0x26c`.
- **CrashReport.xml**: same fatal signature (`REASON_INFO=0xffffffff887a0006`, `D3D_HR_ERROR=0x887a0005`, `STACK_HASH=0xe7a0669b`). Bucket: `[HUNG] Frame::Apply|RenderMode::World|RenderOpaque|Track|ProceduralUseZPrepass`. VRAM 4,250,906,624 / 7,645,167,616 - not exhausted.
- **Proxy capture**: `DEVICE_REMOVED reason=0x887a0006 ExecuteCommandLists=133819 lastExecSubmitQpc=688092676630 qpc=688095433257`. `DRED_PF1 vaddr=0x0`. `DRED_AB1_SUMMARY nodes_examined=116 nodes_logged=80 hard_limit=256 node_limit_reached=0 budget_exhausted=1 more_nodes_may_remain=1 stop_reason=dred_line_budget_exhausted dred_log_records_omitted=13 dred_budget_remaining=0`.
- **Key finding - markers-only blocker confirmed fixed**: after adding `ID3D12DeviceRemovedExtendedDataSettings2::UseMarkersOnlyAutoBreadcrumbs(FALSE)`, DRED history now includes `DrawIndexedInstanced(4)`, `DrawInstanced(3)`, `Dispatch(6)`, `ExecuteIndirect(5)`, etc. Previous event-only history was consistent with markers-only suppression.
- **In-flight node 95 (only in-progress node)**:
  - `DRED_AB1[95] cmdList=000002641AC56B20 cmdQueue=000002637153A390 count=1547 contexts=8 priority=incomplete_or_unknown`
  - `breadcrumbs=1547 rawLast=456 rawReadable=1 clampedLast=456 incomplete=1`
  - `last-completed idx=455 raw=456 op=DrawIndexedInstanced(4)`
  - `next-not-completed idx=456 op=DrawIndexedInstanced(4)`
  - Surrounding ops: 440-455 DrawIndexedInstanced, 456 `<next-not-completed>`, 457-469 DrawIndexedInstanced.
  - Contexts: `index=1 op=BeginEvent(1) context=ProceduralUseZPrepass` (ctx 0,1); `index=1064 Opaque`; `index=1068 AlphaTested`; `index=1070 ProceduralUseZPrepass`. Draw 456 is inside the ProceduralUseZPrepass scope (after index 1, before 1064).
  - Submit correlation: `exec=133788 qseq=124884 queue=000002637153A390 qpc=688014789142 batch=45` (also 133746/133716/133687).
- **Interpretation (cautious)**: this is the first draw-level in-flight boundary. The GPU stalled at/around `DrawIndexedInstanced` breadcrumb 456 in `ProceduralUseZPrepass`, matching the crash bucket. We still do not know which PSO/shader/root signature/resources were bound at that draw - DRED breadcrumbs do not record PSO binding state.

## Repro 2026-11-27 17:53:59 local (draw-level boundary, PSO tracking missed)

- **Artifacts**: `C:\Program Files (x86)\Steam\steamapps\common\ForzaHorizon6\d3d12_proxy.log` (1,174,087 bytes, 17:53:59), `C:\Users\Administrator\AppData\Local\ForzaHorizon6\CrashReport.xml`.
- **Windows events**: nvlddmkm 153 at **17:53:47, 17:53:47, 17:53:58**. Application Error 1000 at **17:54:01**, fault `forzahorizon6.exe+0x493ab05`, `0xc0000005`, pid `0x1cb8`.
- **CrashReport.xml**: same fatal signature (`REASON_INFO=0xffffffff887a0006`, `D3D_HR_ERROR=0x887a0005`, `STACK_HASH=0xe7a0669b`). Bucket: `[HUNG] Frame::Apply|RenderMode::World|RenderOpaque|Track|Presentation11::TrackPresentation11::RenderModelInstances|Model Instances`. VRAM 4,378,435,584 / 7,645,167,616 - not exhausted.
- **Proxy capture**: `DEVICE_REMOVED reason=0x887a0006 ExecuteCommandLists=97667 lastExecSubmitQpc=701650934114`. `DRED_PF1 vaddr=0x0`. `DRED_AB1_SUMMARY nodes_examined=117 nodes_logged=64 hard_limit=256 node_limit_reached=0 budget_exhausted=1 more_nodes_may_remain=1 stop_reason=dred_line_budget_exhausted dred_log_records_omitted=78 dred_budget_remaining=0`.
- **RLE compaction**: working (e.g. node 95 has `x41 (rle)`, `x573 (rle)` runs; boundary window around incomplete op preserved).
- **In-flight node 95 (only in-progress node)**:
  - `DRED_AB1[95] cmdList=000001A3CD2F64E0 cmdQueue=000001A2505664D0 count=1352 contexts=18 priority=incomplete_or_unknown`
  - `breadcrumbs=1352 rawLast=694 rawReadable=1 clampedLast=694 incomplete=1`
  - `last-completed idx=693 raw=694 op=DrawIndexedInstanced(4)`
  - `next-not-completed idx=694 op=DrawIndexedInstanced(4)`
  - Surrounding ops: 690-693 DrawIndexedInstanced, 694 `<next-not-completed>`, 695-709 DrawIndexedInstanced.
  - Contexts: draw 694 is inside `Model Instances` scope (ctx index 54, `Presentation11::TrackPresentation11::RenderModelInstances` / `Model Instances`), before `Model Instances Opaque Dithered` at 1149 - consistent with CrashReport bucket.
  - Submit correlation: `exec=97641 qseq=91931 queue=000001A2505664D0 qpc=701558129659 batch=46` (also 97590/97540/97492).
  - **PSO state: `pso_state=not_tracked`** for node 95 and all other incomplete nodes.
- **Interpretation (cautious)**: draw-level boundary is in Track rendering `Model Instances`, different pass from earlier `ProceduralUseZPrepass` captures but same crash family/signature. PSO tracking missed these cmdLists; likely cause is `CreateCommandList1` (ID3D12Device4, vtbl slot 51, SDK 10.0.26100.0) or another unhooked creation path. This is a tracking gap, not evidence about the PSO itself.

## Repro 2026-11-27 18:14:23 local (ProceduralUseZPrepass, PSO still not tracked)

- **Artifacts**: `C:\Program Files (x86)\Steam\steamapps\common\ForzaHorizon6\d3d12_proxy.log` (975,609 bytes, 18:14:23), `C:\Users\Administrator\AppData\Local\ForzaHorizon6\CrashReport.xml`.
- **Windows events**: nvlddmkm 153 at **18:14:15, 18:14:15, 18:14:23**. Application Error 1000 at **18:14:25**, fault `forzahorizon6.exe+0x493ab05`, `0xc0000005`, pid `0x928`.
- **CrashReport.xml**: same fatal signature (`REASON_INFO=0xffffffff887a0006`, `D3D_HR_ERROR=0x887a0005`, `STACK_HASH=0x1fab186b`). Bucket: `[HUNG] Frame::Apply|RenderMode::World|RenderOpaque|Track|ProceduralUseZPrepass`. VRAM 4,362,448,896 / 7,645,167,616 - not exhausted.
- **Proxy capture**: `DEVICE_REMOVED reason=0x887a0006 ExecuteCommandLists=308135 lastExecSubmitQpc=713916516451`. `DRED_PF1 vaddr=0x0`. `DRED_AB1_SUMMARY nodes_examined=116 nodes_logged=67 hard_limit=256 node_limit_reached=0 budget_exhausted=1 more_nodes_may_remain=1 stop_reason=dred_line_budget_exhausted dred_log_records_omitted=5 dred_budget_remaining=0`.
- **In-flight node 95 (only in-progress node)**:
  - `DRED_AB1[95] cmdList=0000020FCCE2C5F0 cmdQueue=0000020E7B8DB290 count=1335 contexts=8 priority=incomplete_or_unknown`
  - `breadcrumbs=1335 rawLast=299 rawReadable=1 clampedLast=299 incomplete=1`
  - `last-completed idx=298 raw=299 op=DrawIndexedInstanced(4)`
  - `next-not-completed idx=299 op=DrawIndexedInstanced(4)`
  - Contexts: `index=1 BeginEvent context=ProceduralUseZPrepass` (ctx 0,1), `index=928 Opaque`, `index=944 AlphaTested`, `index=946 ProceduralUseZPrepass` - draw 299 is inside first `ProceduralUseZPrepass` scope, consistent with bucket.
  - Submit correlation: `exec=308105 qseq=285702 queue=0000020E7B8DB290 qpc=713839966035 batch=46`.
  - **PSO state: `pso_state=not_tracked`** for node 95 and all other incomplete nodes.
- **Deployment check**: game dir `d3d12.dll` is same size/timestamp as rebuilt diagnostic DLL (222,720 bytes, 5:58:04 PM) - not a deployment-miss explanation. Tracking gap persists despite CreateCommandList1 hook.

## Repro 2026-11-27 18:40:55 local (tracking-gap evidence)

- **Artifacts**: `d3d12_proxy.log` (1,060,652 bytes), `d3d12_crash_summaries.log` (221 bytes), `CrashReport.xml`.
- **Windows events**: nvlddmkm 153 at **18:40:46, 18:40:47, 18:40:55**. Application Error 1000 at **18:40:57**, `forzahorizon6.exe+0x493ab05`, `0xc0000005`, pid `0x28a0`.
- **CrashReport.xml**: same fatal signature (`0x887a0006` / `0x887a0005`, `STACK_HASH 0xe7a0669b`). Bucket: `[HUNG] Frame::Apply|RenderMode::World|DecalOpaque|Presentation11::TrackPresentation11::RenderModelInstances`. VRAM 4,386,144,256 / 7,645,167,616 - not exhausted.
- **Proxy/summary counters**: `cmdListCreate=0 cmdListCreate1=0 cmdListPatch=1 cmdListReset=0 cmdListSetPSO=0 cmdListTracked=1 execUntrackedSamples=4594` (plus `cl1Patched` in next build). No first-hit CreateCommandList/CreateCommandList1/Reset/SetPipelineState logs found.
- **In-flight node 87**: `cmdList=000002B63F1D6DE0 cmdQueue=000002BFD235D4F0 count=1499 contexts=34 incomplete=1`, `rawLast=1400 next-not-completed idx=1400 op=DrawIndexedInstanced(4)`. Context at draw 1400 is inside `DecalOpaque`/`Presentation11::TrackPresentation11::RenderModelInstances` scope (ctx index 1163/1164), consistent with bucket. Submit correlation `exec=219655 qseq=204380 queue=000002BFD235D4F0 batch=45`.
- **Tracking gap evidence**: node 87 `pso_state=not_tracked tracked_total=1`. The only tracked sample was `cmdList=00007FFB4DF6B000 last_pso=0000000000000000 set=0 reset=0` (suspicious module-like address; not the in-flight cmdList). `execUntrackedSamples=4594` shows many cmdLists passed through ExecuteCommandLists but were not in tracking map. This strongly indicates command-list creation/reset/PSO hooks are not intercepting FH6's real command lists.
- **Code bug noted**: `Hook_CreateCommandList` was missing `cmdListCreate` counter/first-hit increment (fixed after this capture). That does not explain cmdListCreate1=0, Reset/SetPSO=0, or 4594 exec-untracked samples.

## Repro 2026-11-27 19:01:04 local (ground-truth vtable evidence)

- **Artifacts**: `d3d12_proxy.log` (1,106,006 bytes), `d3d12_crash_summaries.log`, `CrashReport.xml`.
- **Windows events**: nvlddmkm 153 at **19:00:56, 19:00:56, 19:01:04**. Application Error 1000 at **19:01:06**, `forzahorizon6.exe+0x493ab05`, `0xc0000005`.
- **CrashReport.xml**: same fatal signature (`0x887a0006` / `0x887a0005`, `STACK_HASH 0xe7a0669b`). Bucket: `[HUNG] Frame::Apply|RenderMode::World|RenderOpaque|Track|ProceduralUseZPrepass`. VRAM 4,410,163,200 / 7,645,167,616 - not exhausted.
- **Device install (runtime ground truth)**: `ifaces=ID3D12Device,ID3D12Device1,ID3D12Device2,ID3D12Device3,ID3D12Device4,ID3D12Device5,ID3D12Device7,ID3D12Device9 vt=00007FFABB83D8F0 vtMod=D3D12Core.dll CreateCommandList=00007FFABCAF50D0 clMod=d3d12.dll cl1Patched=1`.
- **Counters**: `cmdListCreate=1 cmdListCreate1=0 cmdListPatch=1 cmdListReset=0 cmdListSetPSO=0 cmdListTracked=1 execUntrackedSamples=3994 cl1Patched=1`.
- **In-flight node 96**: `cmdList=0000022FD7F8C9A0 cmdQueue=... count=974 contexts=... incomplete=1`, `last-completed idx=346 raw=347 op=DrawIndexedInstanced(4)`, `next-not-completed idx=347 op=DrawIndexedInstanced(4)`. Bucket-consistent ProceduralUseZPrepass.
- **CmdList vtable evidence**: all DRED cmdLists (in-flight and queued) report `vt=00007FFABB9C0210 vtMod=D3D12Core.dll Reset=00007FFABB81F560 mod=D3D12Core.dll SetPSO=00007FFABB821400 mod=D3D12Core.dll`. All `pso_state=not_tracked tracked_total=1`. Tracked sample is `00007FFB4DF6B000 set=0 reset=0` (suspicious, not a real game cmdList).
- **Interpretation (evidence-based)**: real game command lists share a D3D12Core.dll vtable and are never seen by our CreateCommandList/CreateCommandList1/Reset/SetPSO hooks. Our patched device CreateCommandList slot fired once but produced only the suspicious tracked entry. Most likely gap: command lists created through an unpatched device interface/vtable path (e.g. Device6/8/10+ not in our QI list, or interface QI'd after install) or an internal creation path. This is a hook-coverage finding, not a root-cause finding.

## Repro 2026-11-27 19:55:18 local (complete QI IID inventory)

- **Artifacts**: `d3d12_proxy.log`, `d3d12_crash_summaries.log` (full IID list persisted), `CrashReport.xml`.
- **Windows events**: nvlddmkm 153 at **19:55:10, 19:55:10, 19:55:18**. Application Error 1000 at **19:55:28**, `forzahorizon6.exe+0x493ab05`, `0xc0000005`.
- **CrashReport.xml**: same fatal signature (`0x887a0006` / `0x887a0005`, `STACK_HASH 0xe7a0669b`). Bucket: `[HUNG] Frame::Apply|RenderMode::World|RenderOpaque|Track|ProceduralUseZPrepass`. VRAM 4,329,881,600 / 7,645,167,616 - not exhausted.
- **Counters**: `cmdListCreate=1 cmdListCreate1=0 cmdListPatch=1 cmdListReset=0 cmdListSetPSO=0 cmdListTracked=1 execUntrackedSamples=10018 cl1Patched=1 qiCalls=1637981 qiNewIids=16`.
- **DRED shape**: nodes 100-117 incomplete at `BeginCommandList(46)` (rawLast=0), no draw-level boundary in this capture. Node 99 completed. DRED cmdLists remain `vtMod=D3D12Core.dll`, Reset/SetPSO in D3D12Core.dll, `pso_state=not_tracked tracked_total=1`.
- **Complete QI IID inventory** (16): Device1-5,7,9, base Device, Device8 `{9218E6BB-F944-4F7E-A75C-B1B2C7B701F3}`, Device10 `{517F8718-AA66-49F9-B02B-A7AB89C06031}`, ID3D12Object, ID3D12DeviceConfiguration, DRED1, and 3 unknown/private IIDs (`FFFFFFFF-335A-4BC5-9DE9-43D8FB7777AE`, `DE18EF3A-2089-4936-A3F3-EC787AC6A40D`, `8F1C0E3C-FAE3-4A82-B098-BFE1708207FF`).
- **Verified instrumentation bug**: `kDeviceIIDs` had wrong GUID bytes for Device6/8/10 (SDK 10.0.26100.0). Real Device8/10 were queried but misclassified as generic IIDs; no `qi.new_device_iid` detail (vt/CL[5]/CL1[51] module owners) was captured. Install probe also used wrong IIDs, so "absent at install" is not proven for real 6/8/10.

## Repro 2026-11-27 20:10:27 local (Device6/8/10 patched, creation path still bypassed)

- **Artifacts**: `d3d12_proxy.log`, `d3d12_crash_summaries.log`, `CrashReport.xml`.
- **Windows events**: nvlddmkm 153 at **20:10:18, 20:10:18, 20:10:26**. Application Error 1000 at **20:10:28** (per user report).
- **CrashReport.xml**: same fatal signature (`0x887a0006` / `0x887a0005`, `STACK_HASH 0xe7a0669b`). Bucket: `[HUNG] Frame::Apply|RenderMode::World|RenderOpaque|Track|Presentation11::TrackPresentation11::RenderModelInstances|Model Instances`. VRAM 4,246,052,864 / 7,645,167,616 - not exhausted.
- **Counters**: `cmdListCreate=1 cmdListCreate1=0 cmdListPatch=1 cmdListReset=0 cmdListSetPSO=0 cmdListTracked=1 execUntrackedSamples=1435 cl1Patched=1 qiCalls=294547 qiNewIids=21`.
- **Device install (corrected IIDs)**: `ifaces=ID3D12Device,ID3D12Device1,ID3D12Device2,ID3D12Device3,ID3D12Device4,ID3D12Device5,ID3D12Device6,ID3D12Device7,ID3D12Device8,ID3D12Device9,ID3D12Device10 vt=00007FFAD900D8F0 vtMod=D3D12Core.dll CreateCommandList=00007FFADA3D64A0 clMod=d3d12.dll cl1Patched=1`.
- **QI/device details**: real Device6/8/10/11/12/13/14 seen. Durable `qi.device_iid` details show all these interfaces share `vt=00007FFAD900D8F0 vtMod=D3D12Core.dll`, `CL[5]=00007FFADA3D64A0 mod=d3d12.dll`. CL1[51] is `d3d12.dll` for Device4+ (hooked) and `D3D12Core.dll` for Device1-3 (expected; CreateCommandList1 not present). Capture-time read-only probes confirm same for Device6/8/10/11/12/13/14: all `CL[5]/CL1[51] mod=d3d12.dll`.
- **DRED**: nodes 110-117 incomplete at `BeginCommandList(46)` (rawLast=0); no draw-level boundary in this capture. All DRED cmdLists: `vt=00007FFAD9190210 vtMod=D3D12Core.dll Reset=00007FFAD8FEF560 mod=D3D12Core.dll SetPSO=00007FFAD8FF1400 mod=D3D12Core.dll`, `pso_state=not_tracked tracked_total=1`.
- **Conclusion (evidence-backed)**: Device6/8/10/11-14 are present and their CreateCommandList/CreateCommandList1 vtable slots are hooked by our wrapper. Real game cmdLists still bypass these hooks entirely (`execUntrackedSamples=1435`, create/reset/setPSO near zero). The creation path is **not** through public device CreateCommandList/CreateCommandList1 slots on any observed device interface. Next question must identify the actual creation/ownership path for D3D12Core cmdList vtable `...0210`.

## Observation-only build deployed (post-19:55:18)

- Corrected Device6/8/10 IIDs to SDK 10.0.26100.0. Added Device11-14 as known-device recognition for observation only (no install probe/patch).
- `Hook_QI` now stores durable first-seen device-IID details (`vt/vtMod/CL[5]/CL1[51] mod`) and dumps them at capture to proxy log and `d3d12_crash_summaries.log`.
- Capture-time observation-only `QueryInterface` probe for Device6/8/10/11/12/13/14 logs vtable/module/CL slot owners; no patching.
- **No new creation hooks. No vtable patching added. DRED/breadcrumb capture unchanged.**

## Slot-correction experiment (2026-11-27) — Outcome A

**Question:** Do FH6’s real D3D12Core command lists (observed in ExecuteCommandLists/DRED) originate through public `ID3D12Device::CreateCommandList` / `ID3D12Device4::CreateCommandList1` vtable slots?

**Answer: YES (confirmed).** Correcting CreateCommandList from slot 5 (SetPrivateDataInterface, wrong) to slot 12 (SDK-correct) produced `cmdListCreate=183` in the 20:54:06 crash.

### 20:54:06 crash (first post-fix capture)

- **nvlddmkm 153**: 20:53:57, 20:53:58, 20:54:05. **App Error 1000**: 20:54:07 (user report). `0x887A0006` / `0x887A0005`, `STACK_HASH 0xe7a0669b`, bucket `[HUNG] Frame::Apply|RenderMode::World|DecalOpaque|Presentation11::TrackPresentation11::RenderModelInstances`, VRAM 4.27/7.65 GB.
- **Counters**: `cmdListCreate=183 cmdListCreate1=0 cmdListPatch=0 cmdListReset=0 cmdListSetPSO=0 cmdListTracked=0 execUntrackedSamples=4986 cl1Patched=1`.
- **First durable create record** (write-once): `source=CreateCommandList riid={DD171223-8B61-4769-90E3-160CCDE4E2C1} (ID3D12GraphicsCommandList7) type=3 (COPY) nodeMask=1 flags=0x0 flagsAvailable=0 cmdList=0000028B98B5FD80 vt=00007FFAFB3FE9E0 vtMod=D3D12Core.dll Reset=00007FFAFB25F560 ResetMod=D3D12Core.dll SetPSO=00007FFAFB261480 SetPSOMod=D3D12Core.dll initialPSO=0000000000000000 initialPSOAvailable=1 vtReadable=1 patchedObject=0`. Submit-ring correlation: 5 matches (executed). Different vtable from DRED graphics lists — expected for COPY command list type.
- **Ring-buffer cmdList.create samples** (73 visible of 183): all `type=0 (DIRECT)`, `vtMod=D3D12Core.dll vt=00007FFAFB400210 Reset=00007FFAFB25F560 SetPSO=00007FFAFB261400` — **identical vtable/Reset/SetPSO to DRED cmdLists in same capture**. RIIDs seen: `{5B160D0F-AC1B-4185-8BA8-B3AE42A5A455}` (ID3D12GraphicsCommandList), `{DD171223-8B61-4769-90E3-160CCDE4E2C1}` (ID3D12GraphicsCommandList7).
- **DRED**: BeginCommandList-stuck incomplete nodes; DRED cmdLists `vt=00007FFAFB400210 vtMod=D3D12Core.dll Reset=00007FFAFB25F560 mod=D3D12Core.dll SetPSO=00007FFAFB261400 mod=D3D12Core.dll`, `pso_state=not_tracked tracked_total=0` (patching intentionally disabled).
- **Correlation**: public slot-12 CreateCommandList returns D3D12Core graphics command list objects with the same vtable family as ExecuteCommandLists/DRED. **Outcome A confirmed.**

### SDK vtable audit (Windows SDK 10.0.26100.0, `um/d3d12.h`, MSVC ABI)

- `ID3D12Device`: `8 CreateCommandQueue, 12 CreateCommandList, 37 GetDeviceRemovedReason, 43 GetAdapterLuid` (base 0-6 IUnknown+ID3D12Object).
- `ID3D12Device4`: `51 CreateCommandList1` (Device1+3, Device2+1, Device3+3 => base 51).
- **Wrong slot 5 = `SetPrivateDataInterface`**. Corrected to 12. Slot 51 kept/verified.

### Exact changes (deployed build 37839dc / 8:41:32 PM)

- Fixed `kDev_CreateCommandList` 5->12. No slot-5 CreateCommandList interpretation. No cmdList vtable patching until layout validated.
- Hooks record durable first-hit: riid/type/nodeMask/flags/ptr/vt/module/Reset/SetPSO observation/initialPSO/patchedObject=0.
- Capture/crash summary: first-hit emit + submit-ring correlation + DRED pointer-match log. DRED/breadcrumb/RLE unchanged.
## Phase 2 - PSO tracking (validated 21:15:57)

### Audit (SDK 10.0.26100.0, `d3d12.h`) - CONFIRMED

- `ID3D12GraphicsCommandList` vtable base: 0-2 IUnknown, 3-6 ID3D12Object, 7 ID3D12DeviceChild::GetDevice, 8 ID3D12CommandList::GetType, 9 Close, **10 Reset**, 11 ClearState, 12 DrawInstanced, 13 DrawIndexedInstanced, ... **25 SetPipelineState** ...
- `ID3D12GraphicsCommandList1..10` inherit linearly; header scan confirms none redeclare `Reset` or `SetPipelineState`. Inherited slots 10/25 remain valid.
- RIIDs (SDK): GCL `{5B160D0F-...A455}`, GCL1 `{553103FB-...7CA7}`, GCL2 `{38C3E585-...2A28}`, GCL3 `{6FDA83A7-...6B3D}`, GCL4 `{8754318E-...4874}`, GCL5 `{55050859-...44EA}`, GCL6 `{C3827890-...0F80}`, GCL7 `{DD171223-...E2C1}`, GCL8 `{EE936EF9-...CE51}`, GCL9 `{34ED2808-...59E1}`, GCL10 `{7013C015-...8ACC}`.
- CreateCommandList returns object for requested riid; we only patch when `type==DIRECT||BUNDLE` and riid is known GCL IID. COPY/COMPUTE/VIDEO not patched.
- Reset takes `(pAllocator, pInitialState)` and sets initial PSO; SetPipelineState takes `(pPipelineState)`. Hook signatures/calling conventions match.
- CmdList pointer identity is object identity; reuse possible - on create we reset counts/timestamps. No Release hook (lifetime/destruction not fully observable; limitation).

### Implementation (minimal)

- `PatchCommandList` patches validated graphics cmdlists only: QI (observation), Reset (slot 10), SetPipelineState (slot 25). Stores CmdListState: vtable, type, riid, lastPSO, setCount, resetCount, createQpc, lastResetQpc, lastSetPsoQpc.
- Hooks preserve original call/return; no per-draw logging; bounded SRWLOCK-protected map.
- DRED capture logs tracked state and submit-ring correlation. DRED breadcrumbs/RLE unchanged.

### 21:15:57 runtime validation (CONFIRMED plumbing, PARTIAL correlation value)

- Crash: nvlddmkm 153 21:15:48/49/57, App Error 21:15:59. `0x887A0006/0x887A0005`, `STACK_HASH 0xe7a0669b`, bucket `[HUNG] Frame::Apply|RenderMode::World|RenderOpaque|Track|Presentation11::TrackPresentation11::RenderModelInstances|Model Instances`, VRAM 3.30/7.65 GB.
- Counters: `cmdListCreate=149 cmdListCreate1=0 cmdListPatch=104 cmdListReset=259768 cmdListSetPSO=6113433 cmdListTracked=104 execUntrackedSamples=10 cl1Patched=1`.
- DRED node 56 (draw-boundary in-flight): `cmdList=00000143DFF67900 vt=00007FFAFBC40210 vtMod=D3D12Core.dll` (Reset/SetPSO hooked to `d3d12.dll`), `pso_state=tracked last_pso=0000000000000000 set_count=62628 reset_count=2161 type=0 riid={DD171223-...E2C1}`. Submit matches: `exec=71342 qseq=68507 queue=00000142D9C72E10 batch=25 qpc=822773962138` (+3 older).
- **Reuse gap (CONFIRMED)**: `lastSetPsoQpc=822773928732 < submit qpc=822773962138 < lastResetQpc=822773974924`. CmdList Reset after submission overwrote live last_pso to null. Normal D3D12 reuse.

## Phase 3 - Submit-time PSO correlation (deployed, pending crash validation)

### Audit

- `CmdListSubmit` ring: fixed 4096 entries, `g_submitRingLock` SRWLOCK. Previously cmdList/queue/exec/qseq/qpc/batch only.
- `RecordCmdListSubmits` called in `Hook_ExecuteCommandLists` before forwarding to real queue; held `g_submitRingLock` exclusive.
- `Hook_CLReset`/`Hook_CLSetPipelineState` mutate only `g_cmdListState` under `g_cmdListStateLock` exclusive. No submit-ring mutation.
- `LogCmdListSubmitCorrelation` reads submit ring under shared lock; `LogCmdListPsoState` reads cmdList state under shared lock. No nested lock ordering before change.
- DRED capture calls correlation then live PSO state reporting.

### Implementation (minimal)

- **Extended `CmdListSubmit`** with immutable submit-time snapshot: `submitPso`, `submitSetCount`, `submitResetCount`, `submitLastSetPsoQpc`, `submitLastResetQpc`, `submitType`, `submitTracked`.
- **`RecordCmdListSubmits`** takes `g_cmdListStateLock` shared, then `g_submitRingLock` exclusive, snapshots CmdListState per submitted cmdList into ring record, releases. Snapshot copied into ring slot and never modified by later Reset/SetPSO. Lock ordering: cmdListState shared -> submitRing exclusive; no reverse ordering exists.
- **`LogCmdListSubmitCorrelation`** reports `submit_correlation=found`, selection rule `most_recent_in_ring`, per-match submit-time PSO/set/reset/qpcs/type/tracked and `submit_pso_info` from PSO map when available. Marks first match `selected=1`; reports ambiguity when multiple matches exist.
- **`LogCmdListPsoState`** labels live state as `live_pso_state`/`live_last_pso` and emits `note=live_state_may_be_overwritten_by_reuse_prefer_submit_match`. Submit-time correlation is primary DRED-to-PSO evidence.
- No DRED breadcrumb/RLE/context-mapping changes. No new interception points. No NVAPI/D3D12Core patching. No unbounded allocation/logging.

### Synchronization / lifetime

- Submit snapshot immutable after ring record write. Later Reset/SetPSO update only `g_cmdListState`, not ring entries.
- Ring fixed-size (4096); old entries overwritten by head advance. Correlation reports `not_found_in_recent_4096` when absent - bounded-history limitation, reported explicitly.
- CmdList pointer reuse: each ExecuteCommandLists records an independent snapshot. Historical records intact until ring overwrites them.
- `RecordCmdListSubmits` holds cmdListState shared during snapshot copy, preventing concurrent Reset/SetPSO mutation for consistent snapshot; writes ring under submitRing exclusive.

### Build / deploy

- **Build**: VS2022 BuildTools x64, clean (preexisting macro warnings only).
- **Deployed**: `d3d12.dll` to FH6 game dir **9:21:27 PM 2026-11-27**.
- **Changed files**: `diagnostic/fh6_proxy/d3d12_proxy.cpp`, `diagnostic/fh6_proxy/d3d12.dll`, `diagnostic/INVESTIGATION.md`.

### 21:36:31 runtime validation (CONFIRMED correlation, metadata gap)

- Crash: nvlddmkm 153 21:36:23/23/31, App Error 21:36:33. `0x887A0006/0x887A0005`, `STACK_HASH 0xe7a0669b`, bucket `[HUNG] Frame::Apply|RenderMode::World|RenderOpaque|Track|Presentation11::TrackPresentation11::RenderModelInstances|Model Instances`, VRAM 3.44/7.65 GB.
- Counters: `cmdListCreate=149 cmdListCreate1=0 cmdListPatch=104 cmdListReset=1363662 cmdListSetPSO=38600126 cmdListTracked=104 execUntrackedSamples=60 cl1Patched=1`.
- **DRED node 60 (draw-boundary, key node)**: `cmdList=0000023543C99120` queue `000002349F207240`, `breadcrumbs=555 rawLast=230 incomplete=1`, last-completed `DrawIndexedInstanced(4)` idx 229, next-not-completed `DrawIndexedInstanced(4)` idx 230.
  - `submit_correlation=found matches=4 selected=0 rule=most_recent_in_ring`
  - **selected match[0]**: `exec=294506 qseq=279633 queue=000002349F207240 qpc=835122292289 batch=27 tracked=1 submit_pso=0000023646871440 submit_set=405985 submit_reset=13533 submit_lastSetPsoQpc=835122260281 submit_lastResetQpc=835121874088 submit_type=0`
  - `submit_match[0] submit_pso_info=<not_found_in_pso_map>`
  - Live state: `live_last_pso=0000000000000000 live_set_count=405985 live_reset_count=13534 ... live_lastResetQpc=835122313019 live_lastSetPsoQpc=835122260281`
  - **Evidence snapshot survived Reset**: `submit_lastSetPsoQpc 835122260281 < submit qpc 835122292289 < live_lastResetQpc 835122313019`; selected submit_pso retained while live PSO cleared by reuse - **CONFIRMED**.
- Other selected matches with non-null submit_pso (BeginCommandList-stuck nodes, secondary evidence): node 71 `0000023666A5DFA0`, 73 `00000236245711F0`, 74 `0000023555E0D920`, 76 `000002354F86B8B0`, 77 `000002355A555C50` - all survived later live Reset.
- **Metadata gap**: selected PSO `0000023646871440` not in PSO map; map is fixed `kMaxPsoInfo=16384` with no eviction/new-entry insertion once full (code-confirmed in `StorePsoInfo`). PSO pointer appears in older submit matches of other nodes, confirming it is a real PSO object seen earlier.
- **Ambiguity**: multiple matches reported; most recent selected by rule. Match[2] had different PSO with metadata, but it is not the selected submission - must not be confused.

### Runtime validation status

1. Submit-time snapshots survive subsequent Reset calls - **CONFIRMED** (node 60 and others).
2. DRED nodes resolve to historical submit with submit-time PSO - **CONFIRMED for selected match rule**; ambiguity reported.
3. Selected submission reported with confidence/ambiguity - **CONFIRMED**.
4. DRED breadcrumbs/RLE/context mapping unchanged - **CONFIRMED** (node 60 draw boundary intact).
5. No new instability/material crash-frequency change - **INCONCLUSIVE** (same DEVICE_HUNG signature).

## Phase 4A - PSO metadata reliability (deployed, pending crash validation)

### Code-path audit (CONFIRMED)

- **PSO creation hooks installed**: `CreateGraphicsPipelineState` (Device slot 10), `CreateComputePipelineState` (slot 11), `CreatePipelineState` stream (Device2 slot 47, now patched whenever level>=2), `LoadGraphicsPipeline`/`LoadComputePipeline` (PipelineLibrary). DXR state objects not hooked - different object type.
- **Pre-fix gaps (CONFIRMED)**:
  1. `g_psoInfo` cap 16384, `StorePsoInfo` silently dropped new entries when full (only updated existing). No counters.
  2. `Hook_CreatePS` (stream) did not call `StorePsoInfo`; also not patched when `hookStreams=0` (default).
  3. `Hook_LoadGPS`/`Hook_LoadCPS` did not call `StorePsoInfo`.
  4. No observability: no store/lookup/miss/map-size counters.
- **21:36:31 selected miss**: node 60 `submit_pso=0000023646871440` -> `<not_found_in_pso_map>`. Same pointer appeared in older submit matches of nodes 61/72, confirming real PSO seen earlier in session. Exact runtime cause **UNKNOWN** (no counters in that build); consistent with map-full drop and/or pre-fix stream/load gaps.

### Implementation (minimal)

- `g_psoInfo` cap raised to 65536 (bounded). When full: evict one arbitrary entry, insert new, increment `psoMapFullEvict`. Update-existing tracked separately.
- Counters: `psoStoreAttempts`, `psoStoreSuccess`, `psoStoreUpdateExisting`, `psoStoreEmpty`, `psoMapFullEvict`, `psoLookupHits`, `psoLookupMisses`. Emitted in DEVICE_REMOVED log and crash summary.
- `StorePsoInfo` appends `pso=<ptr> createQpc=<qpc>`.
- `Hook_CreatePS` always patched at Device2+; stores minimal metadata on success even when verbose logging gated.
- `Hook_LoadGPS`/`Hook_LoadCPS` store metadata on success.
- DRED submit/live PSO info lines include `submit_pso_lookup=hit/miss`.

### Known limitations / risks

- PSO pointer reuse after destruction can cause stale metadata association; createQpc helps diagnose, but no Release hook (deliberate). **UNRESOLVED risk**.
- `PipelineLibrary1::LoadPipeline` (stream) not hooked - possible gap, **UNKNOWN** if used by FH6.
- Arbitrary eviction over 65536 can evict needed PSO; counter will show it.
- `GetPsoInfo` increments global lookup counters per call (includes DRED/report lookups).

### Build / deploy

- **Build**: VS2022 BuildTools x64, clean (preexisting macro warnings only).
- **Deployed**: FH6 game dir **9:45:44 PM 2026-11-27**.
- **Changed files**: `diagnostic/fh6_proxy/d3d12_proxy.cpp`, `diagnostic/fh6_proxy/d3d12.dll`, `diagnostic/INVESTIGATION.md`.

### 21:52:32 runtime validation (CONFIRMED)

- Crash: nvlddmkm 153 21:52:24/24/32, App Error 21:52:35. `0x887A0006/0x887A0005`, `STACK_HASH 0xe7a0669b`, bucket `[HUNG] Frame::Apply|RenderMode::World|RenderOpaque|Track|Presentation11::TrackPresentation11::RenderModelInstances|Model Instances`, VRAM 3.57/7.65 GB.
- **Counters**: `cmdListCreate=149 cmdListCreate1=0 cmdListPatch=104 cmdListReset=201740 cmdListSetPSO=4272218 cmdListTracked=104 execUntrackedSamples=11 cl1Patched=1 qiCalls=230385 qiNewIids=22 psoMap=23172 psoStoreAttempts=23202 psoStoreSuccess=23172 psoStoreUpdate=30 psoStoreEmpty=0 psoMapFullEvict=0 psoLookupHits=47 psoLookupMisses=0`
- **DRED node 56 (draw-boundary, key node)**: `cmdList=000001D9530FC7E0` queue `000001D93FF12360`, `breadcrumbs=686 rawLast=203 incomplete=1`, last-completed `DrawIndexedInstanced(4)` idx 202? (rawLast=203 => last-completed 202, next-not-completed idx 203), next-not-completed `DrawIndexedInstanced(4)` idx 203.
  - `submit_correlation=found matches=4 selected=0 rule=most_recent_in_ring`
  - **selected match[0]**: `exec=49492 qseq=47122 queue=000001D93FF12360 qpc=844731449245 batch=24 tracked=1 submit_pso=000001DAA278F150 submit_set=47312 submit_reset=2071 submit_lastSetPsoQpc=844731399742 submit_lastResetQpc=844730945980 submit_type=0`
  - `submit_pso_lookup=hit submit_pso_info=PSO[CreateGraphicsPipelineState] topo=TRIANGLE rtv=8[26,24,30,42,29,28,42,42] dsv=20 samp=1,0 node=0 flags=0x0 VS=83d8633a3f7d2070c722e4abaf3b9cf7:18024 PS=608307d0dc7ffeb89e9389ab30fdba09:11748    pso=000001DAA278F150 createQpc=843355892470`
  - Live: `live_last_pso=0000000000000000 ... live_lastResetQpc=844731461932 live_lastSetPsoQpc=844731399742` - post-submit Reset reuse, snapshot preserved. **CONFIRMED**.
- **No submit_pso_lookup=miss** in capture. `psoMapFullEvict=0`, `psoLookupMisses=0`. Map capacity/retention gap addressed for this session.
- **Caveat**: DRED boundary/correlation identifies the PSO bound at the incomplete draw boundary; it is **not proof of root cause**. Same PSO appeared in matches 1,2 as well.

### Runtime validation status

1. Selected submit PSO pointer resolves to metadata (`submit_pso_lookup=hit`) - **CONFIRMED** (node 56).
2. PSO map counters explain any remaining miss - **CONFIRMED** (no misses/evictions this capture).
3. Metadata corresponds to correct PSO creation event (pointer+createQpc sanity) - **CONFIRMED** (pso pointer matches, createQpc present; no reuse anomaly observed).
4. DRED-to-submit correlation remains intact - **CONFIRMED**.
5. No material instrumentation regression - **INCONCLUSIVE** (same DEVICE_HUNG signature; instrumentation overhead bounded).

## Investigation objective (refined)

- Stop trying to catch the crash; start trying to explain **why the GPU cannot complete the work it was given**.
- Preserve the current working diagnostic build (commit `499a945`, deployed `d3d12.dll` 9:55:15 PM 2026-11-27). No architectural changes. No destabilization of PSO map/submit correlation/DRED path.

## Boundary PSO recurrence table

| Capture | Bucket | DRED node | Boundary op | Selected submit (exec/qseq/batch/qpc) | submit_pso | submit_pso_lookup | VS hash:size | PS hash:size | Topo/RTV/DSV/Samp/Flags | Notes |
|---|---|---|---:|---|---|---|---|---|---|---|
| 2026-11-27 22:08:24 | `[HUNG] Frame::Apply\|RenderMode::World\|RenderOpaque\|Track\|ProceduralUseZPrepass` | 57 | `DrawIndexedInstanced(4)` idx 1054 (last 1053) | 194441 / 183051 / 25 / 854245561361 | `000001E31C16C360` (createQpc 849920171893) | hit | `75af8cf8f74244ac2c7be44b64659ac1:22148` | `6dc4d6b63156f57fd0ce121aa1fad4c3:13940` | TRIANGLE RTV8[26,24,30,42,29,28,42,42] DSV20 samp1,0 flags0x0 | **CONFIRMED**. Different bucket/VS/PS from 21:52:32. Live PSO stale by post-submit Reset; snapshot preserved. Not declared root cause. |
| 2026-11-27 21:52:32 | `[HUNG] Frame::Apply\|RenderMode::World\|RenderOpaque\|Track\|Presentation11::TrackPresentation11::RenderModelInstances\|Model Instances` | 56 | `DrawIndexedInstanced(4)` idx 203 (last 202) | 49492 / 47122 / 24 / 844731449245 | `000001DAA278F150` (createQpc 843355892470) | hit | `83d8633a3f7d2070c722e4abaf3b9cf7:18024` | `608307d0dc7ffeb89e9389ab30fdba09:11748` | TRIANGLE RTV8[26,24,30,42,29,28,42,42] DSV20 samp1,0 flags0x0 | **CONFIRMED**. Same PSO in matches [1],[2]. Not declared root cause. |
| 2026-11-27 21:36:31 | same family as 21:52:32 bucket | 60 | `DrawIndexedInstanced(4)` idx 230 (last 229) | 294506 / 279633 / 27 / 835122292289 | `0000023646871440` | miss (pre-Phase4A map gap) | UNKNOWN | UNKNOWN | UNKNOWN | **CONFIRMED** pointer+correlation; metadata unresolved in that build. |
| 2026-11-27 21:15:57 | same family as 21:52:32 bucket | 56 | `DrawIndexedInstanced(4)` idx 109 (last 108) | 71342 / 68507 / 25 / 822773962138 | UNKNOWN | n/a (pre-Phase3) | UNKNOWN | UNKNOWN | UNKNOWN | Live PSO overwritten by reuse; no submit-time snapshot in that build. |

**Recurrence signal (so far):** 21:52:32 and 22:08:24 have **different** VS/PS pairs and different buckets but same RT8/DSV20/TRIANGLE/samp1,0/flags0x0 pipeline layout. No recurring shader pair yet (N=1 each). Do not declare culprit.
### Recurrence rules

- Record every crash: selected boundary PSO, VS hash, PS hash, RT formats, DSV, topology, sample, flags, DRED context, bucket, lookup hit/miss, ambiguity.
- Distinguish **recurring** vs **one-off** PSOs/shader pairs. Do not declare culprit on correlation alone.
- If same VS/PS pair repeatedly appears at incomplete draw boundary: investigate that shader pair / pipeline config.
- If different PSOs appear: investigate shared pipeline state, resource hazards, synchronization, or driver interactions.
- Keep PSO map/submit correlation/DRED instrumentation stable (`psoMapFullEvict=0`, `psoLookupMisses=0` target).

## Status

- **Confirmed**: repeated `DXGI_ERROR_DEVICE_HUNG`, nvlddmkm 153, VRAM not exhausted. DRED boundaries captured; not root cause.
- **Confirmed**: slot-5 bug invalidated old public-path negative. Slot 12 corrected.
- **Confirmed (Outcome A, 20:54:06)**: public CreateCommandList returns real D3D12Core DIRECT GCL/GCL7 cmdLists with same vtable as DRED (`...0210`).
- **Confirmed (21:15:57)**: Reset/SetPSO hooks fire; tracked pointers correlate to ExecuteCommandLists/DRED. Live last_pso stale due post-submit Reset reuse.
- **Confirmed (21:36:31, Phase 3)**: submit-time PSO snapshot survived post-submit Reset. DRED draw-boundary node 60 selected submit_pso `0000023646871440`; metadata missing from map.
- **Confirmed (21:52:32, Phase 4A)**: selected submit PSO resolved (`submit_pso_lookup=hit`). Node 56 `DrawIndexedInstanced(4)` idx 203 -> VS `83d8633a...:18024` PS `608307d0...:11748`, RT8[26,24,30,42,29,28,42,42] DSV20 TRIANGLE. `psoMapFullEvict=0 psoLookupMisses=0`.
- **Confirmed (22:08:24, Phase 4A)**: different bucket `[HUNG] ...|ProceduralUseZPrepass`. Node 57 `DrawIndexedInstanced(4)` idx 1054 -> `submit_pso_lookup=hit` VS `75af8cf8f74244ac2c7be44b64659ac1:22148` PS `6dc4d6b63156f57fd0ce121aa1fad4c3:13940`, same RT8/DSV20/TRIANGLE/samp1,0 layout, different shaders. `psoMap=23411 psoMapFullEvict=0 psoLookupMisses=0` (summary shows psoLookupHits/Misses=0 despite DRED hits - minor counter-reporting inconsistency to verify, not a correlation failure).
- **Instrumentation note**: Log ring/msg buffers increased to 1024/960 after 21:52:32 to avoid DEVICE_REMOVED line truncation (deployed 9:55:15 PM).

## Remaining unknowns

- Whether this PSO/shader pair is causative or merely the boundary workload - **UNKNOWN**. Need recurrence correlation across crashes and/or resource/state context.
- Root signature, descriptor bindings, resource states, UAV/SRV hazards, or other GPU state at draw - **NOT CAPTURED**.
- PSO pointer reuse/lifetime false-association risk - **LOW but unresolved** (createQpc present).
- Root cause of DEVICE_HUNG.
