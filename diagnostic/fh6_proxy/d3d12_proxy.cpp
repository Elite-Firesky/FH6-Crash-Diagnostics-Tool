// d3d12_proxy.cpp - FH6 D3D12 instrumentation proxy
// Forwards d3d12.dll exports to system D3D12 and logs PSO/shader creation.
// Technique based on Juranec/fh6-pascal-shadows-fix (MIT) - simplified, no shader patching.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_set>
#include <vector>
#include <unordered_map>

extern "C" void* g_fwd[];
#include "fwd_names.inc"

// ---- Config / logging ----
static HMODULE g_self = nullptr;
static HMODULE g_realMod = nullptr;
static wchar_t g_logPath[MAX_PATH];
static wchar_t g_dumpDir[MAX_PATH];
static SRWLOCK g_logLock = SRWLOCK_INIT;
static constexpr size_t kRingLines = 8192; // fixed-size ring; DRED capture also has its own output budget
static constexpr size_t kRingLineLen = 1024;
static char g_ring[kRingLines][kRingLineLen];
static uint32_t g_ringHead = 0;
static uint32_t g_ringCount = 0;
static std::atomic<bool> g_removalCaptured{false};

static struct Config {
    int installHooks = 1;
    int logPSO = 1;
    int dumpShaders = 0;
    int hookLibraries = 1;
    int hookStreams = 0; // default off: stream parser is for logging only; enable only if needed
    int debugOutput = 0; // OutputDebugStringA; disabled by default
} g_cfg;

static uint64_t QpcNow() {
    LARGE_INTEGER li;
    QueryPerformanceCounter(&li);
    return (uint64_t)li.QuadPart;
}

static uint64_t QpcFreq() {
    static uint64_t f = 0;
    if (!f) { LARGE_INTEGER li; QueryPerformanceFrequency(&li); f = (uint64_t)li.QuadPart; }
    return f;
}

static void Log(const char* fmt, ...) {
    char msg[960];
    va_list a;
    va_start(a, fmt);
    vsnprintf(msg, sizeof msg, fmt, a);
    va_end(a);

    SYSTEMTIME st;
    GetLocalTime(&st);
    uint64_t qpc = QpcNow();
    char line[kRingLineLen];
    snprintf(line, sizeof line, "[%04u-%02u-%02u %02u:%02u:%02u.%03u qpc=%llu] %s",
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
        (unsigned long long)qpc, msg);

    if (g_cfg.debugOutput) {
        OutputDebugStringA("[fh6_proxy] ");
        OutputDebugStringA(line);
        OutputDebugStringA("\n");
    }

    size_t len = strnlen(line, kRingLineLen - 1);
    AcquireSRWLockExclusive(&g_logLock);
    memcpy(g_ring[g_ringHead], line, len);
    g_ring[g_ringHead][len] = 0;
    g_ringHead = (g_ringHead + 1) % kRingLines;
    if (g_ringCount < kRingLines) g_ringCount++;
    ReleaseSRWLockExclusive(&g_logLock);
}

static void FlushLog() {
    if (g_logPath[0] == 0) return;
    AcquireSRWLockExclusive(&g_logLock);
    FILE* f = _wfopen(g_logPath, L"w");
    if (f) {
        uint32_t count = g_ringCount;
        uint32_t start = (g_ringHead + kRingLines - count) % kRingLines;
        for (uint32_t i = 0; i < count; i++) {
            uint32_t idx = (start + i) % kRingLines;
            fprintf(f, "%s\n", g_ring[idx]);
        }
        fclose(f);
    }
    ReleaseSRWLockExclusive(&g_logLock);
}

static bool IsReadable(const void* p, size_t n) {
    if (!p || n == 0) return false;
    const uint8_t* cur = (const uint8_t*)p;
    size_t remaining = n;
    while (remaining > 0) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery(cur, &mbi, sizeof mbi)) return false;
        DWORD prot = mbi.Protect & 0xFF;
        bool readable = (prot == PAGE_READONLY || prot == PAGE_READWRITE || prot == PAGE_WRITECOPY ||
                         prot == PAGE_EXECUTE_READ || prot == PAGE_EXECUTE_READWRITE || prot == PAGE_EXECUTE_WRITECOPY);
        if (mbi.State != MEM_COMMIT || (mbi.Protect & PAGE_GUARD) || !readable) return false;
        uintptr_t base = (uintptr_t)mbi.BaseAddress;
        size_t regionSize = (size_t)mbi.RegionSize;
        uintptr_t curAddr = (uintptr_t)cur;
        if (curAddr < base || curAddr >= base + regionSize) return false;
        size_t avail = (size_t)((base + regionSize) - curAddr);
        if (avail >= remaining) return true;
        remaining -= avail;
        cur += avail;
    }
    return true;
}

static std::string DxilHash(const void* bytes, size_t size) {
    const uint8_t* b = (const uint8_t*)bytes;
    if (!b || size < 36 || !IsReadable(b, 36) || memcmp(b, "DXBC", 4) != 0) return "not-dxbc";
    char hex[33];
    for (int i = 0; i < 16; i++) snprintf(hex + 2 * i, 3, "%02x", b[4 + i]);
    return std::string(hex, 32);
}

static SRWLOCK g_seenLock = SRWLOCK_INIT;
static std::unordered_set<std::string> g_seenDumps;

static void MaybeDumpShader(const char* stage, const D3D12_SHADER_BYTECODE& bc) {
    if (!g_cfg.dumpShaders || !bc.pShaderBytecode || bc.BytecodeLength < 36) return;
    if (bc.BytecodeLength > MAXDWORD) { Log("DumpShader: rejected oversize %s len=%zu", stage, bc.BytecodeLength); return; }
    const uint8_t* b = (const uint8_t*)bc.pShaderBytecode;
    if (!IsReadable(b, bc.BytecodeLength) || memcmp(b, "DXBC", 4) != 0) return;
    std::string hash = DxilHash(b, bc.BytecodeLength);
    std::string dedupeKey = std::string(stage) + ":" + hash;
    AcquireSRWLockExclusive(&g_seenLock);
    bool seen = !g_seenDumps.insert(dedupeKey).second;
    ReleaseSRWLockExclusive(&g_seenLock);
    if (seen) return;
    wchar_t path[MAX_PATH];
    swprintf(path, MAX_PATH, L"%ls%hs_%hs.dxil", g_dumpDir, stage, hash.c_str());
    HANDLE f = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) { Log("DumpShader: CreateFileW failed %s err=%lu", stage, GetLastError()); return; }
    DWORD toWrite = (DWORD)bc.BytecodeLength;
    DWORD wr = 0;
    BOOL ok = WriteFile(f, b, toWrite, &wr, nullptr);
    CloseHandle(f);
    if (!ok || wr != toWrite) Log("DumpShader: write failed %s ok=%d wrote=%lu/%lu err=%lu", stage, (int)ok, (unsigned long)wr, (unsigned long)toWrite, GetLastError());
}

static const char* TopologyName(D3D12_PRIMITIVE_TOPOLOGY_TYPE t) {
    switch (t) {
        case D3D12_PRIMITIVE_TOPOLOGY_TYPE_UNDEFINED: return "UNDEFINED";
        case D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT: return "POINT";
        case D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE: return "LINE";
        case D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE: return "TRIANGLE";
        case D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH: return "PATCH";
        default: return "?";
    }
}

static SRWLOCK g_seenPSOLock = SRWLOCK_INIT;
static std::unordered_set<std::string> g_seenPSO;

static std::string ShaderTag(const char* stage, const D3D12_SHADER_BYTECODE& bc) {
    if (!bc.pShaderBytecode || bc.BytecodeLength == 0) return std::string();
    std::string h = DxilHash(bc.pShaderBytecode, bc.BytecodeLength);
    MaybeDumpShader(stage, bc);
    char buf[96];
    snprintf(buf, sizeof buf, "%s=%s:%zu", stage, h.c_str(), (size_t)bc.BytecodeLength);
    return std::string(buf);
}

static std::string LogGraphicsDesc(const char* where, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* d) {
    if (!d) return {};
    std::string vs = ShaderTag("VS", d->VS);
    std::string ps = ShaderTag("PS", d->PS);
    std::string ds = ShaderTag("DS", d->DS);
    std::string hs = ShaderTag("HS", d->HS);
    std::string gs = ShaderTag("GS", d->GS);

    char rt[128] = "";
    int off = 0;
    for (UINT i = 0; i < d->NumRenderTargets && i < 8; i++)
        off += snprintf(rt + off, sizeof rt - off, "%s%d", i ? "," : "", (int)d->RTVFormats[i]);

    char line[1024];
    snprintf(line, sizeof line,
        "PSO[%s] topo=%s rtv=%u[%s] dsv=%d samp=%u,%u node=%u flags=0x%llx %s %s %s %s %s",
        where, TopologyName(d->PrimitiveTopologyType), d->NumRenderTargets, rt, (int)d->DSVFormat,
        d->SampleDesc.Count, d->SampleDesc.Quality, d->NodeMask, (unsigned long long)d->Flags,
        vs.c_str(), ps.c_str(), ds.c_str(), hs.c_str(), gs.c_str());

    if (!g_cfg.logPSO) return line;
    if (g_cfg.logPSO == 1) {
        char keyBuf[1024];
        snprintf(keyBuf, sizeof keyBuf, "topo=%s rtv=%u[%s] dsv=%d samp=%u,%u flags=0x%llx %s %s %s %s %s",
            TopologyName(d->PrimitiveTopologyType), d->NumRenderTargets, rt, (int)d->DSVFormat,
            d->SampleDesc.Count, d->SampleDesc.Quality, (unsigned long long)d->Flags,
            vs.c_str(), ps.c_str(), ds.c_str(), hs.c_str(), gs.c_str());
        AcquireSRWLockExclusive(&g_seenPSOLock);
        bool seen = !g_seenPSO.insert(keyBuf).second;
        ReleaseSRWLockExclusive(&g_seenPSOLock);
        if (seen) return line;
    }

    Log("%s", line);
    return line;
}

static std::string LogComputeDesc(const char* where, const D3D12_COMPUTE_PIPELINE_STATE_DESC* d) {
    if (!d) return {};
    std::string cs = ShaderTag("CS", d->CS);
    char line[512];
    snprintf(line, sizeof line, "CPSO[%s] node=%u flags=0x%llx %s",
        where, d->NodeMask, (unsigned long long)d->Flags, cs.c_str());
    if (!g_cfg.logPSO) return line;
    if (g_cfg.logPSO == 1) {
        char keyBuf[512];
        snprintf(keyBuf, sizeof keyBuf, "CPSO node=%u flags=0x%llx %s", d->NodeMask, (unsigned long long)d->Flags, cs.c_str());
        AcquireSRWLockExclusive(&g_seenPSOLock);
        bool seen = !g_seenPSO.insert(keyBuf).second;
        ReleaseSRWLockExclusive(&g_seenPSOLock);
        if (seen) return line;
    }
    Log("%s", line);
    return line;
}

// ---- Vtable patching ----
struct OrigMap {
    struct E { void** vt; void* fn; } e[32];
    std::atomic<int> n{0};
    void* Find(const void* obj) const {
        void** vt = *(void***)obj;
        int c = n.load(std::memory_order_acquire);
        for (int i = 0; i < c; i++) if (e[i].vt == vt) return e[i].fn;
        return nullptr;
    }
};
static SRWLOCK g_patchLock = SRWLOCK_INIT;

static bool Patch(void** vt, int idx, void* hook, OrigMap& m) {
    for (int i = 0, c = m.n.load(std::memory_order_acquire); i < c; i++) if (m.e[i].vt == vt) return true;
    bool ok = true;
    AcquireSRWLockExclusive(&g_patchLock);
    int c = m.n.load();
    bool have = false;
    for (int i = 0; i < c; i++) if (m.e[i].vt == vt) have = true;
    if (!have) {
        void* orig = vt[idx];
        HMODULE owner = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)orig, &owner);
        const char* ownerName = (owner && owner == g_realMod) ? "real_d3d12" : (owner ? "other_module" : "unknown_module");
        if (c >= 32 || !orig) {
            Log("PATCH_FAIL vtable=%p slot=%d orig=%p owner=%s reason=%s", (void*)vt, idx, orig, ownerName, c >= 32 ? "map_full" : "null_orig");
            ok = false;
        } else if (orig == hook) {
            Log("PATCH_FAIL vtable=%p slot=%d orig=%p owner=%s reason=already_hooked_no_map", (void*)vt, idx, orig, ownerName);
            ok = false;
        } else {
            if (owner != g_realMod) {
                Log("PATCH_WARN vtable=%p slot=%d orig=%p owner=%s (chaining to non-system-d3d12 hook)", (void*)vt, idx, orig, ownerName);
            }
            DWORD old = 0;
            if (!VirtualProtect(&vt[idx], sizeof(void*), PAGE_READWRITE, &old)) {
                Log("PATCH_FAIL vtable=%p slot=%d orig=%p owner=%s err=%lu (VirtualProtect write)", (void*)vt, idx, orig, ownerName, GetLastError());
                ok = false;
            } else {
                // Publish original-function mapping before making hook reachable.
                m.e[c].vt = vt;
                m.e[c].fn = orig;
                m.n.store(c + 1, std::memory_order_release);
                vt[idx] = hook;
                DWORD tmp = 0;
                if (!VirtualProtect(&vt[idx], sizeof(void*), old, &tmp)) {
                    Log("PATCH_WARN vtable=%p slot=%d err=%lu (VirtualProtect restore)", (void*)vt, idx, GetLastError());
                }
                Log("patched vtable %p slot %d orig=%p owner=%s", (void*)vt, idx, orig, ownerName);
            }
        }
    }
    ReleaseSRWLockExclusive(&g_patchLock);
    return ok;
}

// ---- Vtable slots / IIDs ----
// Verified against Windows SDK 10.0.26100.0 um\d3d12.h DECLSPEC_XFGVIRT vtbl order.
// ID3D12Device inherits ID3D12Object (not ID3D12DeviceChild), so slot 7 is GetNodeCount.
// ID3D12Device vtable (SDK 10.0.26100.0 d3d12.h, MSVC ABI): 0-2 IUnknown, 3-6 ID3D12Object,
// 7 GetNodeCount, 8 CreateCommandQueue, 9 CreateCommandAllocator, 10 CreateGraphicsPipelineState,
// 11 CreateComputePipelineState, 12 CreateCommandList, ... 37 GetDeviceRemovedReason, ... 43 GetAdapterLuid.
static const int kDev_CreateCommandQueue = 8;            // ID3D12Device
static const int kDev_CreateCommandList = 12;            // ID3D12Device (corrected from 5; slot 5 is SetPrivateDataInterface)
static const int kDev_CreateGraphicsPipelineState = 10;  // ID3D12Device
static const int kDev_CreateComputePipelineState = 11;   // ID3D12Device
static const int kDev_GetDeviceRemovedReason = 37;       // ID3D12Device
static const int kDev4_CreateCommandList1 = 51;          // ID3D12Device4
static const int kCL_Reset = 10;                         // ID3D12GraphicsCommandList
static const int kCL_SetPipelineState = 25;              // ID3D12GraphicsCommandList
static const int kDev_CreatePipelineLibrary = 44;        // ID3D12Device1
static const int kDev_CreatePipelineState = 47;          // ID3D12Device2
static const int kQueue_ExecuteCommandLists = 10;        // ID3D12CommandQueue
static const int kQueue_Signal = 14;                     // ID3D12CommandQueue
static const int kQueue_Wait = 15;                       // ID3D12CommandQueue
static const int kLib_LoadGraphicsPipeline = 9;          // ID3D12PipelineLibrary
static const int kLib_LoadComputePipeline = 10;          // ID3D12PipelineLibrary
static const int kLib_LoadPipeline = 13;                 // ID3D12PipelineLibrary1 (not 11)

static const GUID kDeviceIIDs[] = {
    {0x77acce80,0x638e,0x4e65,{0x88,0x95,0xc1,0xf2,0x33,0x86,0x86,0x3e}}, // ID3D12Device1
    {0x30baa41e,0xb15b,0x475c,{0xa0,0xbb,0x1a,0xf5,0xc5,0xb6,0x43,0x28}}, // ID3D12Device2
    {0x81dadc15,0x2bad,0x4392,{0x93,0xc5,0x10,0x13,0x45,0xc4,0xaa,0x98}}, // ID3D12Device3
    {0xe865df17,0xa9ee,0x46f9,{0xa4,0x63,0x30,0x98,0x31,0x5a,0xa2,0xe5}}, // ID3D12Device4
    {0x8b4f173b,0x2fea,0x4b80,{0x8f,0x58,0x43,0x07,0x19,0x1a,0xb9,0x5d}}, // ID3D12Device5
    {0xc70b221b,0x40e4,0x4a17,{0x89,0xaf,0x02,0x5a,0x07,0x27,0xa6,0xdc}}, // ID3D12Device6 (SDK 10.0.26100.0)
    {0x5c014b53,0x68a1,0x4b9b,{0x8b,0xd1,0xdd,0x60,0x46,0xb9,0x35,0x8b}}, // ID3D12Device7
    {0x9218e6bb,0xf944,0x4f7e,{0xa7,0x5c,0xb1,0xb2,0xc7,0xb7,0x01,0xf3}}, // ID3D12Device8 (SDK 10.0.26100.0)
    {0x4c80e962,0xf032,0x4f60,{0xbc,0x9e,0xeb,0xc2,0xcf,0xa1,0xd8,0x3c}}, // ID3D12Device9
    {0x517f8718,0xaa66,0x49f9,{0xb0,0x2b,0xa7,0xab,0x89,0xc0,0x60,0x31}}, // ID3D12Device10 (SDK 10.0.26100.0)
};
static const GUID kIID_PipelineLibrary  = {0xc64226a8,0x9201,0x46af,{0xb4,0xcc,0x53,0xfb,0x9f,0xf7,0x41,0x4f}};
static const GUID kIID_PipelineLibrary1 = {0x80eabf42,0x2568,0x4e5e,{0xbd,0x82,0xc3,0x7f,0x86,0x96,0x1d,0xc3}};

static OrigMap g_mCreateGPS, g_mCreateCPS, g_mCreatePS, g_mCreateLib, g_mLoadGPS, g_mLoadCPS, g_mLoadPipeline;
static OrigMap g_mCreateCommandList, g_mCreateCommandList1, g_mCLReset, g_mCLSetPipelineState;
static OrigMap g_mQI;

struct CmdListState {
    void* vtable = nullptr;
    int type = -1;
    char riid[64] = {};
    void* lastPSO = nullptr;
    uint64_t setCount = 0;
    uint64_t resetCount = 0;
    uint64_t createQpc = 0;
    uint64_t lastResetQpc = 0;
    uint64_t lastSetPsoQpc = 0;
};
static std::unordered_map<void*, CmdListState> g_cmdListState;
static SRWLOCK g_cmdListStateLock = SRWLOCK_INIT;
static std::atomic<uint64_t> g_cmdListCreateHits{0};
static std::atomic<uint64_t> g_cmdListCreate1Hits{0};
static std::atomic<uint64_t> g_cmdListPatchHits{0};
static std::atomic<uint64_t> g_cmdListResetHits{0};
static std::atomic<uint64_t> g_cmdListSetPsoHits{0};
static std::atomic<bool> g_cmdListCreateFirst{false};
static std::atomic<bool> g_cmdListCreate1First{false};
struct FirstTrackedCmdListRecord {
    std::atomic<bool> ready{false};
    char source[32]{};
    char riid[64]{};
    uint32_t nodeMask = 0;
    int commandListType = -1;
    uint32_t flags = 0;
    bool flagsAvailable = false;
    void* cmdList = nullptr;
    void* vt = nullptr;
    char vtMod[64]{};
    void* resetFn = nullptr;
    char resetMod[64]{};
    void* setPsoFn = nullptr;
    char setPsoMod[64]{};
    void* initialPSO = nullptr;
    bool initialPsoAvailable = false;
    bool vtReadable = false;
    bool patchedObject = false;
};
static FirstTrackedCmdListRecord g_firstTrackedCmdList;
static std::atomic<bool> g_firstCreateRecorded{false};
static std::atomic<bool> g_cmdListResetFirst{false};
static std::atomic<bool> g_cmdListSetPsoFirst{false};
static std::atomic<uint64_t> g_execUntrackedCmdListSamples{0};
static std::atomic<bool> g_patchCL1First{false};
static char g_installSummary[1024] = {};
static std::atomic<bool> g_installSummarySet{false};
static SRWLOCK g_seenIidLock = SRWLOCK_INIT;
static std::vector<GUID> g_seenIids;
static std::vector<std::string> g_seenDeviceIidDetails; // durable first-seen device IID details
static std::atomic<uint64_t> g_qiCalls{0};
static std::atomic<uint64_t> g_qiNewIids{0};
static std::unordered_map<void*, std::string> g_psoInfo;
static SRWLOCK g_psoInfoLock = SRWLOCK_INIT;
static const size_t kMaxPsoInfo = 65536;
static std::atomic<uint64_t> g_psoStoreAttempts{0};
static std::atomic<uint64_t> g_psoStoreSuccess{0};
static std::atomic<uint64_t> g_psoStoreEmpty{0};
static std::atomic<uint64_t> g_psoStoreMapFullEvict{0};
static std::atomic<uint64_t> g_psoStoreUpdateExisting{0};
static std::atomic<uint64_t> g_psoLookupHits{0};
static std::atomic<uint64_t> g_psoLookupMisses{0};
static OrigMap g_mCreateQueue, g_mGetRemovedReason, g_mExecuteCommandLists, g_mSignal, g_mWait;

static std::atomic<uint64_t> g_execCount{0};
static std::atomic<uint64_t> g_lastExecSubmitQpc{0}; // QPC at ExecuteCommandLists entry (submit), not completion
static std::atomic<uint64_t> g_lastHeartbeatTick{0};

struct CmdListSubmit {
    void* cmdList = nullptr;
    void* queue = nullptr;
    uint64_t execNum = 0;
    uint64_t qseq = 0;
    uint64_t qpc = 0;
    UINT batchSize = 0;
    // Submit-time snapshot - immutable after record. Never overwritten by later Reset/SetPSO.
    void* submitPso = nullptr;
    uint64_t submitSetCount = 0;
    uint64_t submitResetCount = 0;
    uint64_t submitLastSetPsoQpc = 0;
    uint64_t submitLastResetQpc = 0;
    int submitType = -1;
    bool submitTracked = false;
};
static constexpr size_t kSubmitRingSize = 4096;
static CmdListSubmit g_submitRing[kSubmitRingSize];
static uint32_t g_submitRingHead = 0;
static uint32_t g_submitRingCount = 0;
static SRWLOCK g_submitRingLock = SRWLOCK_INIT;

static void RecordCmdListSubmits(ID3D12CommandQueue* queue, uint64_t execNum, uint64_t qseq, uint64_t qpc, UINT num, ID3D12CommandList* const* lists) {
    if (!lists || num == 0) return;
    // Snapshot cmdList state under shared lock. Lock ordering: submitRing exclusive is taken below;
    // cmdListState shared is taken here only - no reverse ordering exists elsewhere.
    // Snapshots are copied into ring records and are never mutated by Reset/SetPSO.
    AcquireSRWLockShared(&g_cmdListStateLock);
    AcquireSRWLockExclusive(&g_submitRingLock);
    for (UINT i = 0; i < num; i++) {
        CmdListSubmit& s = g_submitRing[g_submitRingHead];
        s.cmdList = (void*)lists[i];
        s.queue = (void*)queue;
        s.execNum = execNum;
        s.qseq = qseq;
        s.qpc = qpc;
        s.batchSize = num;
        s.submitPso = nullptr;
        s.submitSetCount = 0;
        s.submitResetCount = 0;
        s.submitLastSetPsoQpc = 0;
        s.submitLastResetQpc = 0;
        s.submitType = -1;
        s.submitTracked = false;
        auto it = g_cmdListState.find(s.cmdList);
        if (it != g_cmdListState.end()) {
            const CmdListState& st = it->second;
            s.submitPso = st.lastPSO;
            s.submitSetCount = st.setCount;
            s.submitResetCount = st.resetCount;
            s.submitLastSetPsoQpc = st.lastSetPsoQpc;
            s.submitLastResetQpc = st.lastResetQpc;
            s.submitType = st.type;
            s.submitTracked = true;
        }
        g_submitRingHead = (g_submitRingHead + 1) % kSubmitRingSize;
        if (g_submitRingCount < kSubmitRingSize) g_submitRingCount++;
    }
    ReleaseSRWLockExclusive(&g_submitRingLock);
    ReleaseSRWLockShared(&g_cmdListStateLock);
}

struct QueueMeta { void* queue = nullptr; std::atomic<int> type{-1}; std::atomic<uint64_t> seq{0}; };
static QueueMeta g_queues[16];
static std::atomic<int> g_queueCount{0};
static SRWLOCK g_queueLock = SRWLOCK_INIT;

static QueueMeta* GetOrAddQueue(void* q, int type = -1) {
    AcquireSRWLockExclusive(&g_queueLock);
    int n = g_queueCount.load(std::memory_order_relaxed);
    for (int i = 0; i < n; i++) {
        if (g_queues[i].queue == q) {
            if (type >= 0) g_queues[i].type.store(type, std::memory_order_relaxed);
            ReleaseSRWLockExclusive(&g_queueLock);
            return &g_queues[i];
        }
    }
    if (n < 16) {
        g_queues[n].queue = q;
        g_queues[n].type.store(type, std::memory_order_relaxed);
        g_queues[n].seq.store(0, std::memory_order_relaxed);
        g_queueCount.store(n + 1, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_queueLock);
        return &g_queues[n];
    }
    ReleaseSRWLockExclusive(&g_queueLock);
    return nullptr;
}

// ---- Stream PSO parsing (minimal, for logging PS bytecode) ----
struct RtFormatArray { DXGI_FORMAT f[8]; UINT n; };
struct PsoStreamDesc { SIZE_T SizeInBytes; void* pPipelineStateSubobjectStream; };
static inline size_t AlignUp(size_t v, size_t a) { return (v + a - 1) & ~(a - 1); }

static bool ParseStreamPS(const uint8_t* s, size_t size, D3D12_SHADER_BYTECODE& psOut, bool& found) {
    found = false;
    size_t off = 0;
    while (off + 8 <= size) {
        uint32_t type = 0;
        memcpy(&type, s + off, sizeof(type));
        size_t isz = 0, ial = 0;
        switch (type) {
            case 0:  isz = sizeof(void*); ial = alignof(void*); break;
            case 1: case 2: case 3: case 4: case 5: case 6: case 24: case 25:
                isz = sizeof(D3D12_SHADER_BYTECODE); ial = alignof(D3D12_SHADER_BYTECODE); break;
            case 7:  isz = sizeof(D3D12_STREAM_OUTPUT_DESC); ial = alignof(D3D12_STREAM_OUTPUT_DESC); break;
            case 8:  isz = sizeof(D3D12_BLEND_DESC); ial = alignof(D3D12_BLEND_DESC); break;
            case 9: case 13: case 14: case 16: case 18: case 20: isz = 4; ial = 4; break;
            case 10: isz = sizeof(D3D12_RASTERIZER_DESC); ial = alignof(D3D12_RASTERIZER_DESC); break;
            case 11: isz = sizeof(D3D12_DEPTH_STENCIL_DESC); ial = alignof(D3D12_DEPTH_STENCIL_DESC); break;
            case 12: isz = sizeof(D3D12_INPUT_LAYOUT_DESC); ial = alignof(D3D12_INPUT_LAYOUT_DESC); break;
            case 15: isz = sizeof(RtFormatArray); ial = alignof(RtFormatArray); break;
            case 17: isz = sizeof(DXGI_SAMPLE_DESC); ial = alignof(DXGI_SAMPLE_DESC); break;
            case 19: isz = sizeof(D3D12_CACHED_PIPELINE_STATE); ial = alignof(D3D12_CACHED_PIPELINE_STATE); break;
            case 21: isz = 56; ial = 4; break; // DEPTH_STENCIL_DESC1
            case 22: isz = 24; ial = 8; break; // VIEW_INSTANCING_DESC
            default: return false;
        }
        if (ial == 0 || isz == 0) return false;
        size_t inner = AlignUp(off + 4, ial);
        if (inner < off + 4 || inner + isz < inner || inner + isz > size) return false;
        if (type == 2 && isz >= sizeof(D3D12_SHADER_BYTECODE)) { memcpy(&psOut, s + inner, sizeof psOut); found = true; }
        size_t next = AlignUp(inner + isz, 8);
        if (next <= off) return false;
        off = next;
    }
    return true;
}

// ---- Hooks ----
using PFN_CreateGPS = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**);
static void StorePsoInfo(void* pso, const std::string& info) {
    if (!pso) return;
    g_psoStoreAttempts.fetch_add(1, std::memory_order_relaxed);
    if (info.empty()) { g_psoStoreEmpty.fetch_add(1, std::memory_order_relaxed); return; }
    std::string rec = info;
    char tail[64];
    snprintf(tail, sizeof(tail), " pso=%p createQpc=%llu", pso, (unsigned long long)QpcNow());
    rec += tail;
    AcquireSRWLockExclusive(&g_psoInfoLock);
    auto it = g_psoInfo.find(pso);
    if (it != g_psoInfo.end()) {
        it->second = std::move(rec);
        g_psoStoreUpdateExisting.fetch_add(1, std::memory_order_relaxed);
    } else if (g_psoInfo.size() < kMaxPsoInfo) {
        g_psoInfo.emplace(pso, std::move(rec));
        g_psoStoreSuccess.fetch_add(1, std::memory_order_relaxed);
    } else {
        auto ev = g_psoInfo.begin();
        if (ev != g_psoInfo.end()) g_psoInfo.erase(ev);
        g_psoInfo[pso] = std::move(rec);
        g_psoStoreMapFullEvict.fetch_add(1, std::memory_order_relaxed);
        g_psoStoreSuccess.fetch_add(1, std::memory_order_relaxed);
    }
    ReleaseSRWLockExclusive(&g_psoInfoLock);
}
static std::string GetPsoInfo(void* pso) {
    if (!pso) return {};
    AcquireSRWLockShared(&g_psoInfoLock);
    auto it = g_psoInfo.find(pso);
    if (it != g_psoInfo.end()) {
        std::string r = it->second;
        ReleaseSRWLockShared(&g_psoInfoLock);
        g_psoLookupHits.fetch_add(1, std::memory_order_relaxed);
        return r;
    }
    ReleaseSRWLockShared(&g_psoInfoLock);
    g_psoLookupMisses.fetch_add(1, std::memory_order_relaxed);
    return {};
}

static HRESULT STDMETHODCALLTYPE Hook_CreateGPS(ID3D12Device* self, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID riid, void** pp) {
    static std::atomic<bool> first{false};
    if (!first.exchange(true)) Log("first call: CreateGraphicsPipelineState");
    PFN_CreateGPS o = (PFN_CreateGPS)g_mCreateGPS.Find(self);
    if (!o) { Log("CreateGraphicsPipelineState: missing original for %p", (void*)*(void***)self); return E_FAIL; }
    std::string info = desc ? LogGraphicsDesc("CreateGraphicsPipelineState", desc) : std::string{};
    HRESULT hr = o(self, desc, riid, pp);
    if (FAILED(hr)) Log("CreateGraphicsPipelineState FAILED 0x%08lx", (unsigned long)hr);
    if (SUCCEEDED(hr) && pp && *pp) StorePsoInfo(*pp, info);
    return hr;
}

using PFN_CreateCPS = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**);
static HRESULT STDMETHODCALLTYPE Hook_CreateCPS(ID3D12Device* self, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, REFIID riid, void** pp) {
    static std::atomic<bool> first{false};
    if (!first.exchange(true)) Log("first call: CreateComputePipelineState");
    PFN_CreateCPS o = (PFN_CreateCPS)g_mCreateCPS.Find(self);
    if (!o) { Log("CreateComputePipelineState: missing original for %p", (void*)*(void***)self); return E_FAIL; }
    std::string info = desc ? LogComputeDesc("CreateComputePipelineState", desc) : std::string{};
    HRESULT hr = o(self, desc, riid, pp);
    if (FAILED(hr)) Log("CreateComputePipelineState FAILED 0x%08lx", (unsigned long)hr);
    if (SUCCEEDED(hr) && pp && *pp) StorePsoInfo(*pp, info);
    return hr;
}

using PFN_CreatePS = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const PsoStreamDesc*, REFIID, void**);
static HRESULT STDMETHODCALLTYPE Hook_CreatePS(ID3D12Device* self, const PsoStreamDesc* desc, REFIID riid, void** pp) {
    static std::atomic<bool> first{false};
    if (!first.exchange(true)) Log("first call: CreatePipelineState(stream)");
    PFN_CreatePS o = (PFN_CreatePS)g_mCreatePS.Find(self);
    if (!o) { Log("CreatePipelineState: missing original for %p", (void*)*(void***)self); return E_FAIL; }
    std::string info;
    if (desc && desc->pPipelineStateSubobjectStream && desc->SizeInBytes >= 24 && IsReadable(desc->pPipelineStateSubobjectStream, desc->SizeInBytes)) {
        D3D12_SHADER_BYTECODE ps = {};
        bool found = false;
        char line[256];
        if (ParseStreamPS((const uint8_t*)desc->pPipelineStateSubobjectStream, desc->SizeInBytes, ps, found) && found) {
            std::string h = DxilHash(ps.pShaderBytecode, ps.BytecodeLength);
            MaybeDumpShader("PS", ps);
            snprintf(line, sizeof line, "PSO[CreatePipelineState-stream] ps=%s:%zu stream=%zu", h.c_str(), (size_t)ps.BytecodeLength, (size_t)desc->SizeInBytes);
        } else {
            snprintf(line, sizeof line, "PSO[CreatePipelineState-stream] stream=%zu (unparsed)", (size_t)(desc ? desc->SizeInBytes : 0));
        }
        info = line;
        if (g_cfg.logPSO) {
            if (g_cfg.logPSO == 1) {
                AcquireSRWLockExclusive(&g_seenPSOLock);
                bool seen = !g_seenPSO.insert(line).second;
                ReleaseSRWLockExclusive(&g_seenPSOLock);
                if (!seen) Log("%s", line);
            } else {
                Log("%s", line);
            }
        }
    } else {
        char line[128];
        snprintf(line, sizeof line, "PSO[CreatePipelineState-stream] stream=%zu", (size_t)(desc ? desc->SizeInBytes : 0));
        info = line;
    }
    HRESULT hr = o(self, desc, riid, pp);
    if (FAILED(hr)) Log("CreatePipelineState FAILED 0x%08lx", (unsigned long)hr);
    if (SUCCEEDED(hr) && pp && *pp) StorePsoInfo(*pp, info);
    return hr;
}

using PFN_LoadGPS = HRESULT(STDMETHODCALLTYPE*)(void*, LPCWSTR, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**);
static HRESULT STDMETHODCALLTYPE Hook_LoadGPS(void* self, LPCWSTR name, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID riid, void** pp) {
    static std::atomic<bool> first{false};
    if (!first.exchange(true)) Log("first call: LoadGraphicsPipeline");
    PFN_LoadGPS o = (PFN_LoadGPS)g_mLoadGPS.Find(self);
    if (!o) { Log("LoadGraphicsPipeline: missing original for %p", (void*)*(void***)self); return E_FAIL; }
    std::string info;
    if (desc) {
        char n[128] = "?";
        if (name) WideCharToMultiByte(CP_UTF8, 0, name, -1, n, sizeof n, nullptr, nullptr);
        char where[160];
        snprintf(where, sizeof where, "LoadGraphicsPipeline:%s", n);
        info = LogGraphicsDesc(where, desc);
    }
    HRESULT hr = o(self, name, desc, riid, pp);
    if (FAILED(hr)) Log("LoadGraphicsPipeline FAILED 0x%08lx", (unsigned long)hr);
    if (SUCCEEDED(hr) && pp && *pp) StorePsoInfo(*pp, info);
    return hr;
}

using PFN_LoadCPS = HRESULT(STDMETHODCALLTYPE*)(void*, LPCWSTR, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**);
static HRESULT STDMETHODCALLTYPE Hook_LoadCPS(void* self, LPCWSTR name, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, REFIID riid, void** pp) {
    static std::atomic<bool> first{false};
    if (!first.exchange(true)) Log("first call: LoadComputePipeline");
    PFN_LoadCPS o = (PFN_LoadCPS)g_mLoadCPS.Find(self);
    if (!o) { Log("LoadComputePipeline: missing original for %p", (void*)*(void***)self); return E_FAIL; }
    std::string info;
    if (desc) {
        char n[128] = "?";
        if (name) WideCharToMultiByte(CP_UTF8, 0, name, -1, n, sizeof n, nullptr, nullptr);
        char where[160];
        snprintf(where, sizeof where, "LoadComputePipeline:%s", n);
        info = LogComputeDesc(where, desc);
    }
    HRESULT hr = o(self, name, desc, riid, pp);
    if (FAILED(hr)) Log("LoadComputePipeline FAILED 0x%08lx", (unsigned long)hr);
    if (SUCCEEDED(hr) && pp && *pp) StorePsoInfo(*pp, info);
    return hr;
}

using PFN_LoadPipeline = HRESULT(STDMETHODCALLTYPE*)(void*, LPCWSTR, const PsoStreamDesc*, REFIID, void**);
static HRESULT STDMETHODCALLTYPE Hook_LoadPipeline(void* self, LPCWSTR name, const PsoStreamDesc* desc, REFIID riid, void** pp) {
    static std::atomic<bool> first{false};
    if (!first.exchange(true)) Log("first call: LoadPipeline(stream)");
    PFN_LoadPipeline o = (PFN_LoadPipeline)g_mLoadPipeline.Find(self);
    if (!o) { Log("LoadPipeline: missing original for %p", (void*)*(void***)self); return E_FAIL; }
    char n[128] = "?";
    if (name) WideCharToMultiByte(CP_UTF8, 0, name, -1, n, sizeof n, nullptr, nullptr);
    if (g_cfg.logPSO && desc && desc->pPipelineStateSubobjectStream && desc->SizeInBytes >= 24 && IsReadable(desc->pPipelineStateSubobjectStream, desc->SizeInBytes)) {
        D3D12_SHADER_BYTECODE ps = {}; bool found = false;
        char line[320];
        if (ParseStreamPS((const uint8_t*)desc->pPipelineStateSubobjectStream, desc->SizeInBytes, ps, found) && found) {
            std::string h = DxilHash(ps.pShaderBytecode, ps.BytecodeLength);
            MaybeDumpShader("PS", ps);
            snprintf(line, sizeof line, "PSO[LoadPipeline:%s] ps=%s:%zu stream=%zu", n, h.c_str(), (size_t)ps.BytecodeLength, (size_t)desc->SizeInBytes);
        } else {
            snprintf(line, sizeof line, "PSO[LoadPipeline:%s] stream=%zu (unparsed)", n, (size_t)desc->SizeInBytes);
        }
        if (g_cfg.logPSO == 1) {
            AcquireSRWLockExclusive(&g_seenPSOLock);
            bool seen = !g_seenPSO.insert(line).second;
            ReleaseSRWLockExclusive(&g_seenPSOLock);
            if (!seen) Log("%s", line);
        } else {
            Log("%s", line);
        }
    }
    HRESULT hr = o(self, name, desc, riid, pp);
    if (FAILED(hr)) Log("LoadPipeline FAILED 0x%08lx", (unsigned long)hr);
    return hr;
}

static const char* SafeStrA(const char* p, char* buf, size_t bufSz) {
    if (!p) return "(null)";
    if (!IsReadable(p, 1)) return "(unreadable)";
    size_t i = 0;
    for (; i + 1 < bufSz; i++) {
        if (!IsReadable(p + i, 1)) { buf[i] = 0; return buf; }
        if (p[i] == 0) { buf[i] = 0; return buf; }
        buf[i] = (p[i] >= 32 && p[i] < 127) ? p[i] : '?';
    }
    buf[i] = 0;
    return buf;
}

static void GuidToStr(REFIID riid, char* buf, size_t sz) {
    snprintf(buf, sz, "{%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
        (unsigned long)riid.Data1, riid.Data2, riid.Data3,
        riid.Data4[0],riid.Data4[1],riid.Data4[2],riid.Data4[3],riid.Data4[4],riid.Data4[5],riid.Data4[6],riid.Data4[7]);
}

static bool IsGraphicsCommandListIID(REFIID riid) {
    // SDK 10.0.26100.0 d3d12.h - ID3D12GraphicsCommandList .. ID3D12GraphicsCommandList10
    static const GUID kGcl[] = {
        {0x5b160d0f,0xac1b,0x4185,{0x8b,0xa8,0xb3,0xae,0x42,0xa5,0xa4,0x55}}, // ID3D12GraphicsCommandList
        {0x553103fb,0x1fe7,0x4557,{0xbb,0x38,0x94,0x6d,0x7d,0x0e,0x7c,0xa7}}, // ID3D12GraphicsCommandList1
        {0x38c3e585,0xff17,0x412c,{0x91,0x50,0x4f,0xc6,0xf9,0xd7,0x2a,0x28}}, // ID3D12GraphicsCommandList2
        {0x6fda83a7,0xb84c,0x4e38,{0x9a,0xc8,0xc7,0xbd,0x22,0x01,0x6b,0x3d}}, // ID3D12GraphicsCommandList3
        {0x8754318e,0xd3a9,0x4541,{0x98,0xcf,0x64,0x5b,0x50,0xdc,0x48,0x74}}, // ID3D12GraphicsCommandList4
        {0x55050859,0x4024,0x474c,{0x87,0xf5,0x64,0x72,0xea,0xee,0x44,0xea}}, // ID3D12GraphicsCommandList5
        {0xc3827890,0xe548,0x4cfa,{0x96,0xcf,0x56,0x89,0xa9,0x37,0x0f,0x80}}, // ID3D12GraphicsCommandList6
        {0xdd171223,0x8b61,0x4769,{0x90,0xe3,0x16,0x0c,0xcd,0xe4,0xe2,0xc1}}, // ID3D12GraphicsCommandList7
        {0xee936ef9,0x599d,0x4d28,{0x93,0x8e,0x23,0xc4,0xad,0x05,0xce,0x51}}, // ID3D12GraphicsCommandList8
        {0x34ed2808,0xffe6,0x4c2b,{0xb1,0x1a,0xca,0xbd,0x2b,0x0c,0x59,0xe1}}, // ID3D12GraphicsCommandList9
        {0x7013c015,0xd161,0x4b63,{0xa0,0x8c,0x23,0x85,0x52,0xdd,0x8a,0xcc}}, // ID3D12GraphicsCommandList10
    };
    for (const auto& g : kGcl) if (riid == g) return true;
    return false;
}

static const char* ModNameFromPtr(void* p, char* buf, size_t bufSz) {
    if (!p || !buf || bufSz == 0) return "(null)";
    HMODULE hm = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)p, &hm) || !hm) {
        snprintf(buf, bufSz, "(unknown)");
        return buf;
    }
    char path[MAX_PATH] = {};
    DWORD n = GetModuleFileNameA(hm, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) { snprintf(buf, bufSz, "(unknown)"); return buf; }
    const char* base = strrchr(path, '\\');
    const char* fwd = strrchr(path, '/');
    base = (base > fwd) ? base + 1 : (fwd ? fwd + 1 : path);
    snprintf(buf, bufSz, "%s", base);
    return buf;
}

static void LogWide(const char* prefix, const wchar_t* p) {
    if (!p) { Log("%s(null)", prefix); return; }
    if (!IsReadable(p, sizeof(wchar_t))) { Log("%s(unreadable)", prefix); return; }
    wchar_t tmp[128];
    size_t i = 0;
    for (; i < 127; i++) {
        if (!IsReadable(p + i, sizeof(wchar_t))) break;
        if (p[i] == 0) break;
        tmp[i] = p[i];
    }
    tmp[i] = 0;
    Log("%s%ls", prefix, tmp);
}

struct DredBudget {
    uint32_t remaining;
    uint32_t omitted;
};

static bool DredCanLog(DredBudget& b) {
    if (b.remaining == 0) { b.omitted++; return false; }
    b.remaining--;
    return true;
}

static void DredLogf(DredBudget& b, const char* fmt, ...) {
    if (!DredCanLog(b)) return;
    char msg[512];
    va_list a;
    va_start(a, fmt);
    vsnprintf(msg, sizeof msg, fmt, a);
    va_end(a);
    Log("%s", msg);
}

static void DredLogWide(DredBudget& b, const char* prefix, const wchar_t* p) {
    if (!DredCanLog(b)) return;
    if (!p) { Log("%s(null)", prefix); return; }
    wchar_t tmp[128];
    size_t i = 0;
    for (; i < 127; i++) {
        if (!IsReadable(p + i, sizeof(wchar_t))) break;
        if (p[i] == 0) break;
        tmp[i] = p[i];
    }
    tmp[i] = 0;
    Log("%s%ls", prefix, tmp);
}
static void LogCmdListSubmitCorrelation(DredBudget& budget, UINT nodeIdx, void* cmdList) {
    if (!cmdList) return;
    CmdListSubmit matches[4];
    uint32_t matchCount = 0;
    AcquireSRWLockShared(&g_submitRingLock);
    uint32_t count = g_submitRingCount;
    uint32_t start = (g_submitRingHead + kSubmitRingSize - count) % kSubmitRingSize;
    for (uint32_t i = count; i > 0; i--) {
        uint32_t idx = (start + i - 1) % kSubmitRingSize;
        const CmdListSubmit& s = g_submitRing[idx];
        if (s.cmdList == cmdList) {
            if (matchCount < 4) matches[matchCount] = s;
            matchCount++;
            if (matchCount >= 4) break;
        }
    }
    ReleaseSRWLockShared(&g_submitRingLock);
    if (matchCount == 0) {
        DredLogf(budget, "DRED_AB1[%u] cmdList=%p submit_correlation=not_found_in_recent_%u", nodeIdx, cmdList, (unsigned)kSubmitRingSize);
        return;
    }
    DredLogf(budget, "DRED_AB1[%u] cmdList=%p submit_correlation=found matches=%u selected=0 rule=most_recent_in_ring", nodeIdx, cmdList, (unsigned)matchCount);
    for (uint32_t i = 0; i < matchCount && i < 4; i++) {
        const CmdListSubmit& s = matches[i];
        DredLogf(budget, "DRED_AB1[%u] cmdList=%p submit_match[%u]%s exec=%llu qseq=%llu queue=%p qpc=%llu batch=%u tracked=%u submit_pso=%p submit_set=%llu submit_reset=%llu submit_lastSetPsoQpc=%llu submit_lastResetQpc=%llu submit_type=%d",
            nodeIdx, cmdList, (unsigned)i, (i == 0 ? " selected=1" : ""),
            (unsigned long long)s.execNum, (unsigned long long)s.qseq, s.queue, (unsigned long long)s.qpc, (unsigned)s.batchSize,
            s.submitTracked ? 1u : 0u, s.submitPso,
            (unsigned long long)s.submitSetCount, (unsigned long long)s.submitResetCount,
            (unsigned long long)s.submitLastSetPsoQpc, (unsigned long long)s.submitLastResetQpc, s.submitType);
        if (s.submitTracked && s.submitPso) {
            std::string psoInfo = GetPsoInfo(s.submitPso);
            if (!psoInfo.empty()) DredLogf(budget, "DRED_AB1[%u] cmdList=%p submit_match[%u] submit_pso_lookup=hit submit_pso_info=%s", nodeIdx, cmdList, (unsigned)i, psoInfo.c_str());
            else DredLogf(budget, "DRED_AB1[%u] cmdList=%p submit_match[%u] submit_pso_lookup=miss submit_pso_info=<not_found_in_pso_map>", nodeIdx, cmdList, (unsigned)i);
        }
    }
    if (matchCount > 4) DredLogf(budget, "DRED_AB1[%u] cmdList=%p submit_matches_omitted=%u ambiguity=additional_matches_not_reported", nodeIdx, cmdList, (unsigned)(matchCount - 4));
    if (matchCount > 1) DredLogf(budget, "DRED_AB1[%u] cmdList=%p submit_correlation_ambiguity=multiple_matches most_recent_selected=1", nodeIdx, cmdList);
}
static void LogCmdListPsoState(DredBudget& budget, UINT nodeIdx, void* cmdList) {
    if (!cmdList) return;
    const FirstTrackedCmdListRecord& fr = g_firstTrackedCmdList;
    if (fr.ready.load(std::memory_order_acquire) && fr.cmdList == cmdList) {
        DredLogf(budget, "DRED_AB1[%u] cmdList=%p first_tracked_cmdlist_correlation=match source=%s riid=%s", nodeIdx, cmdList, fr.source[0]?fr.source:"unavailable", fr.riid[0]?fr.riid:"unavailable");
    }
    void** vt = nullptr; char vtMod[64]={}, rsMod[64]={}, spMod[64]={};
    if (IsReadable(cmdList, sizeof(void*))) vt = *(void***)cmdList;
    if (vt && IsReadable(vt, sizeof(void*) * 30)) {
        ModNameFromPtr((void*)vt, vtMod, sizeof(vtMod));
        ModNameFromPtr(vt[kCL_Reset], rsMod, sizeof(rsMod));
        ModNameFromPtr(vt[kCL_SetPipelineState], spMod, sizeof(spMod));
        DredLogf(budget, "DRED_AB1[%u] cmdList=%p vt=%p vtMod=%s Reset=%p mod=%s SetPSO=%p mod=%s", nodeIdx, cmdList, (void*)vt, vtMod, vt[kCL_Reset], rsMod, vt[kCL_SetPipelineState], spMod);
    } else {
        DredLogf(budget, "DRED_AB1[%u] cmdList=%p vt=<unreadable>", nodeIdx, cmdList);
    }
    AcquireSRWLockShared(&g_cmdListStateLock);
    auto it = g_cmdListState.find(cmdList);
    if (it == g_cmdListState.end()) {
        size_t tracked = g_cmdListState.size();
        struct Sample { void* cl; void* pso; uint64_t set; uint64_t reset; };
        Sample samples[8] = {};
        size_t sc = 0;
        for (auto& kv : g_cmdListState) {
            if (sc >= 8) break;
            samples[sc].cl = kv.first; samples[sc].pso = kv.second.lastPSO; samples[sc].set = kv.second.setCount; samples[sc].reset = kv.second.resetCount; sc++;
        }
        ReleaseSRWLockShared(&g_cmdListStateLock);
        DredLogf(budget, "DRED_AB1[%u] cmdList=%p pso_state=not_tracked tracked_total=%llu", nodeIdx, cmdList, (unsigned long long)tracked);
        static bool dumpedSamples = false;
        if (!dumpedSamples) {
            dumpedSamples = true;
            for (size_t si = 0; si < sc; si++) DredLogf(budget, "DRED_AB1[%u] tracked_sample[%llu] cmdList=%p last_pso=%p set=%llu reset=%llu", nodeIdx, (unsigned long long)si, samples[si].cl, samples[si].pso, (unsigned long long)samples[si].set, (unsigned long long)samples[si].reset);
        }
        return;
    }
    CmdListState st = it->second;
    ReleaseSRWLockShared(&g_cmdListStateLock);
    std::string psoInfo = GetPsoInfo(st.lastPSO);
    DredLogf(budget, "DRED_AB1[%u] cmdList=%p live_pso_state=tracked live_last_pso=%p live_set_count=%llu live_reset_count=%llu type=%d riid=%s createQpc=%llu live_lastResetQpc=%llu live_lastSetPsoQpc=%llu vt=%p note=live_state_may_be_overwritten_by_reuse_prefer_submit_match",
        nodeIdx, cmdList, st.lastPSO, (unsigned long long)st.setCount, (unsigned long long)st.resetCount,
        st.type, st.riid[0] ? st.riid : "unavailable",
        (unsigned long long)st.createQpc, (unsigned long long)st.lastResetQpc, (unsigned long long)st.lastSetPsoQpc, st.vtable);
    if (!psoInfo.empty()) DredLogf(budget, "DRED_AB1[%u] cmdList=%p live_pso_lookup=hit live_pso_info=%s", nodeIdx, cmdList, psoInfo.c_str());
    else if (st.lastPSO) DredLogf(budget, "DRED_AB1[%u] cmdList=%p live_pso_lookup=miss live_pso_info=<not_found_in_pso_map>", nodeIdx, cmdList);
}


static const char* DredOpName(D3D12_AUTO_BREADCRUMB_OP op) {
    switch (op) {
        case D3D12_AUTO_BREADCRUMB_OP_SETMARKER: return "SetMarker";
        case D3D12_AUTO_BREADCRUMB_OP_BEGINEVENT: return "BeginEvent";
        case D3D12_AUTO_BREADCRUMB_OP_ENDEVENT: return "EndEvent";
        case D3D12_AUTO_BREADCRUMB_OP_DRAWINSTANCED: return "DrawInstanced";
        case D3D12_AUTO_BREADCRUMB_OP_DRAWINDEXEDINSTANCED: return "DrawIndexedInstanced";
        case D3D12_AUTO_BREADCRUMB_OP_EXECUTEINDIRECT: return "ExecuteIndirect";
        case D3D12_AUTO_BREADCRUMB_OP_DISPATCH: return "Dispatch";
        case D3D12_AUTO_BREADCRUMB_OP_COPYBUFFERREGION: return "CopyBufferRegion";
        case D3D12_AUTO_BREADCRUMB_OP_COPYTEXTUREREGION: return "CopyTextureRegion";
        case D3D12_AUTO_BREADCRUMB_OP_COPYRESOURCE: return "CopyResource";
        case D3D12_AUTO_BREADCRUMB_OP_COPYTILES: return "CopyTiles";
        case D3D12_AUTO_BREADCRUMB_OP_RESOLVESUBRESOURCE: return "ResolveSubresource";
        case D3D12_AUTO_BREADCRUMB_OP_CLEARRENDERTARGETVIEW: return "ClearRTV";
        case D3D12_AUTO_BREADCRUMB_OP_CLEARUNORDEREDACCESSVIEW: return "ClearUAV";
        case D3D12_AUTO_BREADCRUMB_OP_CLEARDEPTHSTENCILVIEW: return "ClearDSV";
        case D3D12_AUTO_BREADCRUMB_OP_RESOURCEBARRIER: return "ResourceBarrier";
        case D3D12_AUTO_BREADCRUMB_OP_EXECUTEBUNDLE: return "ExecuteBundle";
        case D3D12_AUTO_BREADCRUMB_OP_PRESENT: return "Present";
        case D3D12_AUTO_BREADCRUMB_OP_RESOLVEQUERYDATA: return "ResolveQueryData";
        case D3D12_AUTO_BREADCRUMB_OP_BEGINSUBMISSION: return "BeginSubmission";
        case D3D12_AUTO_BREADCRUMB_OP_ENDSUBMISSION: return "EndSubmission";
        case D3D12_AUTO_BREADCRUMB_OP_DECODEFRAME: return "DecodeFrame";
        case D3D12_AUTO_BREADCRUMB_OP_PROCESSFRAMES: return "ProcessFrames";
        case D3D12_AUTO_BREADCRUMB_OP_ATOMICCOPYBUFFERUINT: return "AtomicCopyBufferUINT";
        case D3D12_AUTO_BREADCRUMB_OP_ATOMICCOPYBUFFERUINT64: return "AtomicCopyBufferUINT64";
        case D3D12_AUTO_BREADCRUMB_OP_RESOLVESUBRESOURCEREGION: return "ResolveSubresourceRegion";
        case D3D12_AUTO_BREADCRUMB_OP_WRITEBUFFERIMMEDIATE: return "WriteBufferImmediate";
        case D3D12_AUTO_BREADCRUMB_OP_DECODEFRAME1: return "DecodeFrame1";
        case D3D12_AUTO_BREADCRUMB_OP_SETPROTECTEDRESOURCESESSION: return "SetProtectedResourceSession";
        case D3D12_AUTO_BREADCRUMB_OP_DECODEFRAME2: return "DecodeFrame2";
        case D3D12_AUTO_BREADCRUMB_OP_PROCESSFRAMES1: return "ProcessFrames1";
        case D3D12_AUTO_BREADCRUMB_OP_BUILDRAYTRACINGACCELERATIONSTRUCTURE: return "BuildRTAS";
        case D3D12_AUTO_BREADCRUMB_OP_EMITRAYTRACINGACCELERATIONSTRUCTUREPOSTBUILDINFO: return "EmitRTASPostBuildInfo";
        case D3D12_AUTO_BREADCRUMB_OP_COPYRAYTRACINGACCELERATIONSTRUCTURE: return "CopyRTAS";
        case D3D12_AUTO_BREADCRUMB_OP_DISPATCHRAYS: return "DispatchRays";
        case D3D12_AUTO_BREADCRUMB_OP_INITIALIZEMETACOMMAND: return "InitializeMetaCommand";
        case D3D12_AUTO_BREADCRUMB_OP_EXECUTEMETACOMMAND: return "ExecuteMetaCommand";
        case D3D12_AUTO_BREADCRUMB_OP_ESTIMATEMOTION: return "EstimateMotion";
        case D3D12_AUTO_BREADCRUMB_OP_RESOLVEMOTIONVECTORHEAP: return "ResolveMotionVectorHeap";
        case D3D12_AUTO_BREADCRUMB_OP_SETPIPELINESTATE1: return "SetPipelineState1";
        case D3D12_AUTO_BREADCRUMB_OP_INITIALIZEEXTENSIONCOMMAND: return "InitializeExtensionCommand";
        case D3D12_AUTO_BREADCRUMB_OP_EXECUTEEXTENSIONCOMMAND: return "ExecuteExtensionCommand";
        case D3D12_AUTO_BREADCRUMB_OP_DISPATCHMESH: return "DispatchMesh";
        case D3D12_AUTO_BREADCRUMB_OP_ENCODEFRAME: return "EncodeFrame";
        case D3D12_AUTO_BREADCRUMB_OP_RESOLVEENCODEROUTPUTMETADATA: return "ResolveEncoderOutputMetadata";
        case D3D12_AUTO_BREADCRUMB_OP_BARRIER: return "Barrier";
        case D3D12_AUTO_BREADCRUMB_OP_BEGIN_COMMAND_LIST: return "BeginCommandList";
        case D3D12_AUTO_BREADCRUMB_OP_DISPATCHGRAPH: return "DispatchGraph";
        case D3D12_AUTO_BREADCRUMB_OP_SETPROGRAM: return "SetProgram";
        case D3D12_AUTO_BREADCRUMB_OP_PROCESSFRAMES2: return "ProcessFrames2";
        default: return "UnknownOp";
    }
}

static bool LogDredBreadcrumbWindow(UINT nodeIdx, UINT breadcrumbCount, const UINT* lastPtr, const D3D12_AUTO_BREADCRUMB_OP* history, DredBudget& budget, const D3D12_DRED_BREADCRUMB_CONTEXT* contexts = nullptr, UINT contextCount = 0) {
    if (breadcrumbCount == 0 || !history) return false;
    if (!IsReadable(history, (size_t)breadcrumbCount * sizeof(D3D12_AUTO_BREADCRUMB_OP))) {
        DredLogf(budget, "DRED_AB[%u]: command history unreadable (count=%u)", nodeIdx, breadcrumbCount);
        return false;
    }

    bool rawReadable = false;
    UINT rawCompleted = 0;
    if (lastPtr) {
        if (IsReadable(lastPtr, sizeof(UINT))) { rawCompleted = *lastPtr; rawReadable = true; }
        else DredLogf(budget, "DRED_AB[%u]: pLastBreadcrumbValue unreadable ptr=%p progress=UNKNOWN", nodeIdx, (const void*)lastPtr);
    } else {
        DredLogf(budget, "DRED_AB[%u]: pLastBreadcrumbValue is null progress=UNKNOWN", nodeIdx);
    }

    UINT lastCompletedIdx = UINT_MAX;
    UINT nextIdx = UINT_MAX;
    bool incomplete = false;
    if (rawReadable) {
        UINT completed = rawCompleted;
        if (completed > breadcrumbCount) completed = breadcrumbCount;
        incomplete = (rawCompleted < breadcrumbCount);
        lastCompletedIdx = (completed > 0) ? (completed - 1) : UINT_MAX;
        nextIdx = (completed < breadcrumbCount) ? completed : UINT_MAX;
        DredLogf(budget, "DRED_AB[%u]: breadcrumbs=%u rawLast=%u rawReadable=1 clampedLast=%u incomplete=%u",
            nodeIdx, breadcrumbCount, rawCompleted, completed, incomplete ? 1u : 0u);
        if (lastCompletedIdx != UINT_MAX) {
            D3D12_AUTO_BREADCRUMB_OP op = history[lastCompletedIdx];
            DredLogf(budget, "DRED_AB[%u]: last-completed idx=%u raw=%u op=%s(%d)",
                nodeIdx, lastCompletedIdx, rawCompleted, DredOpName(op), (int)op);
        } else {
            DredLogf(budget, "DRED_AB[%u]: last-completed idx=<none> raw=%u", nodeIdx, rawCompleted);
        }
        if (nextIdx != UINT_MAX) {
            D3D12_AUTO_BREADCRUMB_OP op = history[nextIdx];
            DredLogf(budget, "DRED_AB[%u]: next-not-completed idx=%u op=%s(%d)",
                nodeIdx, nextIdx, DredOpName(op), (int)op);
        } else {
            DredLogf(budget, "DRED_AB[%u]: next-not-completed idx=<none>", nodeIdx);
        }
    } else {
        DredLogf(budget, "DRED_AB[%u]: breadcrumbs=%u rawLast=<unreadable> rawReadable=0 progress=UNKNOWN", nodeIdx, breadcrumbCount);
        DredLogf(budget, "DRED_AB[%u]: last-completed idx=<unknown> (counter unreadable; no completion markers assigned)", nodeIdx);
        DredLogf(budget, "DRED_AB[%u]: next-not-completed idx=<unknown> (counter unreadable; no completion markers assigned)", nodeIdx);
    }

    const bool relevant = rawReadable ? (incomplete || (nextIdx != UINT_MAX)) : true;
    const UINT kBoundaryWindow = 64;
    const UINT kEdgeOps = 8;
    const UINT kContextPad = 2; // keep ops around context transitions

    auto isContextIndex = [&](UINT idx) -> bool {
        if (!contexts || contextCount == 0) return false;
        for (UINT i = 0; i < contextCount; i++) {
            if (!IsReadable(&contexts[i], sizeof(D3D12_DRED_BREADCRUMB_CONTEXT))) continue;
            UINT bi = contexts[i].BreadcrumbIndex;
            if (bi == idx) return true;
            if (idx > bi && (idx - bi) <= kContextPad) return true;
            if (bi > idx && (bi - idx) <= kContextPad) return true;
        }
        return false;
    };

    auto shouldLogIndex = [&](UINT i) -> bool {
        if (rawReadable) {
            if (i == lastCompletedIdx || i == nextIdx) return true;
            UINT focus = (nextIdx != UINT_MAX) ? nextIdx : ((lastCompletedIdx != UINT_MAX) ? lastCompletedIdx : 0);
            if (i >= (focus > kBoundaryWindow ? focus - kBoundaryWindow : 0) && i <= (focus + kBoundaryWindow < breadcrumbCount ? focus + kBoundaryWindow : breadcrumbCount - 1)) return true;
        } else {
            // unreadable: keep head/tail
            if (i < kEdgeOps) return true;
            if (breadcrumbCount > kBoundaryWindow && i >= breadcrumbCount - kBoundaryWindow) return true;
        }
        if (i < kEdgeOps) return true;
        if (breadcrumbCount > kEdgeOps && i >= breadcrumbCount - kEdgeOps) return true;
        if (isContextIndex(i)) return true;
        // for small or relevant nodes, we still want boundary/detail; for non-relevant large nodes, compact more aggressively
        if (!relevant && breadcrumbCount > 64) return false;
        if (relevant) return false; // outside boundary/edges/context - RLE it
        return true;
    };

    auto logOp = [&](UINT i) {
        D3D12_AUTO_BREADCRUMB_OP op = history[i];
        const char* marker = "";
        if (rawReadable) {
            if (i == lastCompletedIdx) marker = " <last-completed>";
            else if (i == nextIdx) marker = " <next-not-completed>";
        }
        DredLogf(budget, "DRED_AB[%u].op[%u]=%s(%d)%s", nodeIdx, i, DredOpName(op), (int)op, marker);
    };

    // RLE compaction: log selected indices; compress contiguous same-op runs outside selection as one summary line.
    UINT i = 0;
    bool loggedAll = true;
    while (i < breadcrumbCount) {
        if (shouldLogIndex(i)) {
            logOp(i);
            i++;
            continue;
        }
        // start of a compacted run
        UINT runStart = i;
        D3D12_AUTO_BREADCRUMB_OP runOp = history[i];
        bool same = true;
        while (i < breadcrumbCount && !shouldLogIndex(i)) {
            if (history[i] != runOp) same = false;
            i++;
        }
        UINT runEnd = i; // exclusive
        if (same) {
            DredLogf(budget, "DRED_AB[%u].op[%u..%u]=%s(%d) x%u (rle)", nodeIdx, runStart, runEnd - 1, DredOpName(runOp), (int)runOp, runEnd - runStart);
        } else {
            DredLogf(budget, "DRED_AB[%u].op[%u..%u]=<mixed %u ops> (rle)", nodeIdx, runStart, runEnd - 1, runEnd - runStart);
        }
        loggedAll = false;
    }
    if (loggedAll) DredLogf(budget, "DRED_AB[%u]: all ops logged (count=%u)", nodeIdx, breadcrumbCount);
    return relevant;
}
static void CaptureDred(ID3D12Device* dev, HRESULT reason) {
    bool expected = false;
    if (!g_removalCaptured.compare_exchange_strong(expected, true)) return;

    size_t cmdListTracked = 0;
    AcquireSRWLockShared(&g_cmdListStateLock);
    cmdListTracked = g_cmdListState.size();
    ReleaseSRWLockShared(&g_cmdListStateLock);
    size_t psoMapSize = 0;
    AcquireSRWLockShared(&g_psoInfoLock);
    psoMapSize = g_psoInfo.size();
    ReleaseSRWLockShared(&g_psoInfoLock);
    Log("DEVICE_REMOVED reason=0x%08lx ExecuteCommandLists=%llu lastExecSubmitQpc=%llu qpc=%llu cmdListCreate=%llu cmdListCreate1=%llu cmdListPatch=%llu cmdListReset=%llu cmdListSetPSO=%llu cmdListTracked=%llu execUntrackedSamples=%llu cl1Patched=%u qiCalls=%llu qiNewIids=%llu psoMap=%llu psoStoreAttempts=%llu psoStoreSuccess=%llu psoStoreUpdate=%llu psoStoreEmpty=%llu psoMapFullEvict=%llu psoLookupHits=%llu psoLookupMisses=%llu",
        (unsigned long)reason,
        (unsigned long long)g_execCount.load(std::memory_order_relaxed),
        (unsigned long long)g_lastExecSubmitQpc.load(std::memory_order_relaxed),
        (unsigned long long)QpcNow(),
        (unsigned long long)g_cmdListCreateHits.load(std::memory_order_relaxed),
        (unsigned long long)g_cmdListCreate1Hits.load(std::memory_order_relaxed),
        (unsigned long long)g_cmdListPatchHits.load(std::memory_order_relaxed),
        (unsigned long long)g_cmdListResetHits.load(std::memory_order_relaxed),
        (unsigned long long)g_cmdListSetPsoHits.load(std::memory_order_relaxed),
        (unsigned long long)cmdListTracked,
        (unsigned long long)g_execUntrackedCmdListSamples.load(std::memory_order_relaxed),
        (unsigned)(g_patchCL1First.load(std::memory_order_relaxed) ? 1u : 0u),
        (unsigned long long)g_qiCalls.load(std::memory_order_relaxed),
        (unsigned long long)g_qiNewIids.load(std::memory_order_relaxed),
        (unsigned long long)psoMapSize,
        (unsigned long long)g_psoStoreAttempts.load(std::memory_order_relaxed),
        (unsigned long long)g_psoStoreSuccess.load(std::memory_order_relaxed),
        (unsigned long long)g_psoStoreUpdateExisting.load(std::memory_order_relaxed),
        (unsigned long long)g_psoStoreEmpty.load(std::memory_order_relaxed),
        (unsigned long long)g_psoStoreMapFullEvict.load(std::memory_order_relaxed),
        (unsigned long long)g_psoLookupHits.load(std::memory_order_relaxed),
        (unsigned long long)g_psoLookupMisses.load(std::memory_order_relaxed));

    Log("device.install %s", g_installSummary[0] ? g_installSummary : "(not_set)");
    {
        std::vector<GUID> iids;
        AcquireSRWLockShared(&g_seenIidLock);
        iids = g_seenIids;
        ReleaseSRWLockShared(&g_seenIidLock);
        Log("qi.seen_iids count=%llu", (unsigned long long)iids.size());
        for (size_t qi = 0; qi < iids.size(); qi++) {
            char gs[64]; GuidToStr(iids[qi], gs, sizeof(gs));
            Log("qi.iid[%llu]=%s", (unsigned long long)qi, gs);
        }
        std::vector<std::string> devDetails;
        AcquireSRWLockShared(&g_seenIidLock);
        devDetails = g_seenDeviceIidDetails;
        ReleaseSRWLockShared(&g_seenIidLock);
        Log("qi.seen_device_iids count=%llu", (unsigned long long)devDetails.size());
        for (size_t di = 0; di < devDetails.size(); di++) {
            Log("qi.device_iid[%llu]=%s", (unsigned long long)di, devDetails[di].c_str());
        }
    }
    // Durability-only: first successful create hook record (recorded once at hook time, emitted on capture). No cmdlist patching.
    {
        const FirstTrackedCmdListRecord& r = g_firstTrackedCmdList;
        if (r.ready.load(std::memory_order_acquire)) {
            Log("first_tracked_cmdlist source=%s riid=%s type=%d nodeMask=%u flags=0x%x flagsAvailable=%u cmdList=%p vt=%p vtMod=%s Reset=%p ResetMod=%s SetPSO=%p SetPSOMod=%s initialPSO=%p initialPSOAvailable=%u vtReadable=%u patchedObject=%u",
                r.source[0] ? r.source : "unavailable",
                r.riid[0] ? r.riid : "unavailable",
                r.commandListType,
                (unsigned)r.nodeMask,
                (unsigned)r.flags,
                r.flagsAvailable ? 1u : 0u,
                r.cmdList,
                r.vt,
                r.vtMod[0] ? r.vtMod : "unavailable",
                r.resetFn,
                r.resetMod[0] ? r.resetMod : "unavailable",
                r.setPsoFn,
                r.setPsoMod[0] ? r.setPsoMod : "unavailable",
                r.initialPSO,
                r.initialPsoAvailable ? 1u : 0u,
                r.vtReadable ? 1u : 0u,
                r.patchedObject ? 1u : 0u);
        } else {
            Log("first_tracked_cmdlist unavailable (no successful create hook record)");
        }
        // Correlate first-hit create record with ExecuteCommandLists submit ring (observation-only).
        if (r.ready.load(std::memory_order_acquire) && r.cmdList) {
            uint32_t matches = 0;
            AcquireSRWLockShared(&g_submitRingLock);
            uint32_t count = g_submitRingCount;
            uint32_t head = g_submitRingHead;
            for (uint32_t si = 0; si < count && matches < 8; si++) {
                uint32_t idx = (head + kSubmitRingSize - count + si) % kSubmitRingSize;
                const CmdListSubmit& s = g_submitRing[idx];
                if (s.cmdList == r.cmdList) {
                    Log("first_tracked_cmdlist.submit_match[%u] exec=%llu qseq=%llu queue=%p batch=%u qpc=%llu",
                        matches, (unsigned long long)s.execNum, (unsigned long long)s.qseq, s.queue, (unsigned)s.batchSize, (unsigned long long)s.qpc);
                    matches++;
                }
            }
            ReleaseSRWLockShared(&g_submitRingLock);
            if (matches == 0) Log("first_tracked_cmdlist.submit_match none (scanned=%u)", (unsigned)count);
        }
    }
    // Observation-only: QI known device interfaces at capture time and log CL/CL1 slot owners.
    // No patching. Helps correlate DRED cmdList vtable with device interface that may create it.
    {
        struct DevProbe { const char* name; GUID iid; };
        static const DevProbe probes[] = {
            { "ID3D12Device6",  {0xc70b221b,0x40e4,0x4a17,{0x89,0xaf,0x02,0x5a,0x07,0x27,0xa6,0xdc}} },
            { "ID3D12Device8",  {0x9218e6bb,0xf944,0x4f7e,{0xa7,0x5c,0xb1,0xb2,0xc7,0xb7,0x01,0xf3}} },
            { "ID3D12Device10", {0x517f8718,0xaa66,0x49f9,{0xb0,0x2b,0xa7,0xab,0x89,0xc0,0x60,0x31}} },
            { "ID3D12Device11", {0x5405c344,0xd457,0x444e,{0xb4,0xdd,0x23,0x66,0xe4,0x5a,0xee,0x39}} },
            { "ID3D12Device12", {0x5af5c532,0x4c91,0x4cd0,{0xb5,0x41,0x15,0xa4,0x05,0x39,0x5f,0xc5}} },
            { "ID3D12Device13", {0x14eecffc,0x4df8,0x40f7,{0xa1,0x18,0x5c,0x81,0x6f,0x45,0x69,0x5e}} },
            { "ID3D12Device14", {0x5f6e592d,0xd895,0x44c2,{0x8e,0x4a,0x88,0xad,0x49,0x26,0xd3,0x23}} },
        };
        for (const auto& p : probes) {
            IUnknown* obj = nullptr;
            HRESULT qhr = dev->QueryInterface(p.iid, (void**)&obj);
            if (SUCCEEDED(qhr) && obj) {
                void** vt = *(void***)obj;
                char vtMod[64]={}, clMod[64]={}, cl1Mod[64]={};
                ModNameFromPtr((void*)vt, vtMod, sizeof(vtMod));
                if (IsReadable(vt, sizeof(void*) * 60)) {
                    ModNameFromPtr(vt[kDev_CreateCommandList], clMod, sizeof(clMod));
                    ModNameFromPtr(vt[kDev4_CreateCommandList1], cl1Mod, sizeof(cl1Mod));
                    Log("device.capture_probe %s obj=%p vt=%p vtMod=%s CL[5]=%p mod=%s CL1[51]=%p mod=%s", p.name, (void*)obj, (void*)vt, vtMod, vt[kDev_CreateCommandList], clMod, vt[kDev4_CreateCommandList1], cl1Mod);
                } else {
                    Log("device.capture_probe %s obj=%p vt=%p vtMod=%s vt_unreadable", p.name, (void*)obj, (void*)vt, vtMod);
                }
                obj->Release();
            } else {
                Log("device.capture_probe %s qi_hr=0x%08lx", p.name, (unsigned long)qhr);
            }
        }
    }

    ID3D12DeviceRemovedExtendedData1* dred1 = nullptr;
    if (SUCCEEDED(dev->QueryInterface(__uuidof(ID3D12DeviceRemovedExtendedData1), (void**)&dred1)) && dred1) {
        // Prefer Output1 (breadcrumb contexts / debug names) when available.
        constexpr int kMaxDredNodes = 256; // hard upper bound; keeps capture bounded on pathological drivers
        constexpr uint32_t kDredBudgetLines = 4096; // fixed DRED output budget; preserves earlier ring-buffer evidence; incomplete nodes prioritized
        DredBudget dredBudget{ kDredBudgetLines, 0 };

        D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 ab1 = {};
        HRESULT hrAB1 = dred1->GetAutoBreadcrumbsOutput1(&ab1);
        if (SUCCEEDED(hrAB1)) {
            const D3D12_AUTO_BREADCRUMB_NODE1* n = ab1.pHeadAutoBreadcrumbNode;
            const void* seenAB1[kMaxDredNodes] = {};
            const D3D12_AUTO_BREADCRUMB_NODE1* nodesArr[kMaxDredNodes] = {};
            int nodesExamined = 0;
            bool budgetExhausted = false;
            bool nodeLimitReached = false;
            bool moreNodesMayRemain = false;
            const char* stopReason = "end_of_list";

            // Pass 1: collect node pointers (bounded) so we can prioritize incomplete/unknown nodes.
            while (n) {
                if (!IsReadable(n, sizeof(*n))) { DredLogf(dredBudget, "DRED_AB1: unreadable node at %p", (const void*)n); stopReason = "unreadable_node"; moreNodesMayRemain = true; break; }
                bool cycle = false;
                for (int si = 0; si < nodesExamined; si++) if (seenAB1[si] == (const void*)n) { cycle = true; break; }
                if (cycle) { DredLogf(dredBudget, "DRED_AB1: cycle detected at node %p after %d nodes", (const void*)n, nodesExamined); stopReason = "cycle_detected"; moreNodesMayRemain = false; break; }
                if (nodesExamined >= kMaxDredNodes) { DredLogf(dredBudget, "DRED_AB1: truncated after %d nodes (hard upper bound reached, more may exist)", nodesExamined); nodeLimitReached = true; stopReason = "node_limit"; moreNodesMayRemain = true; break; }
                seenAB1[nodesExamined] = (const void*)n;
                nodesArr[nodesExamined] = n;
                nodesExamined++;
                n = n->pNext;
            }

            auto nodePriority = [](const D3D12_AUTO_BREADCRUMB_NODE1* node) -> int {
                if (!node) return 2;
                if (!node->pLastBreadcrumbValue || !IsReadable(node->pLastBreadcrumbValue, sizeof(UINT))) return 0; // unknown progress - high priority
                UINT raw = *node->pLastBreadcrumbValue;
                if (raw < node->BreadcrumbCount) return 0; // incomplete - highest priority
                return 1; // complete
            };

            // Pass 2: log incomplete/unknown nodes first, then complete nodes, within fixed DRED budget.
            int logged = 0;
            for (int pass = 0; pass < 2 && !budgetExhausted; pass++) {
                for (int i = 0; i < nodesExamined && !budgetExhausted; i++) {
                    const D3D12_AUTO_BREADCRUMB_NODE1* node = nodesArr[i];
                    int prio = nodePriority(node);
                    bool shouldLog = (pass == 0) ? (prio == 0) : (prio != 0);
                    if (!shouldLog) continue;
                    if (dredBudget.remaining == 0) { budgetExhausted = true; stopReason = "dred_line_budget_exhausted"; moreNodesMayRemain = true; break; }
                    UINT nodeIdx = (UINT)(i + 1);
                    char clBuf[128], cqBuf[128];
                    const char* clNameA = SafeStrA(node->pCommandListDebugNameA, clBuf, sizeof clBuf);
                    const char* cqNameA = SafeStrA(node->pCommandQueueDebugNameA, cqBuf, sizeof cqBuf);
                    DredLogf(dredBudget, "DRED_AB1[%u] cmdList=%p nameA=%s cmdQueue=%p nameA=%s count=%u contexts=%u priority=%s",
                        nodeIdx, (void*)node->pCommandList, clNameA, (void*)node->pCommandQueue, cqNameA, node->BreadcrumbCount, node->BreadcrumbContextsCount,
                        (prio == 0 ? "incomplete_or_unknown" : "complete"));
                    { char pfx[64]; snprintf(pfx, sizeof pfx, "DRED_AB1[%u] cmdListNameW=", nodeIdx); DredLogWide(dredBudget, pfx, node->pCommandListDebugNameW); }
                    { char pfx[64]; snprintf(pfx, sizeof pfx, "DRED_AB1[%u] cmdQueueNameW=", nodeIdx); DredLogWide(dredBudget, pfx, node->pCommandQueueDebugNameW); }
                    const D3D12_DRED_BREADCRUMB_CONTEXT* ctxPtr = (node->pBreadcrumbContexts && node->BreadcrumbContextsCount > 0 && IsReadable(node->pBreadcrumbContexts, node->BreadcrumbContextsCount * sizeof(D3D12_DRED_BREADCRUMB_CONTEXT))) ? node->pBreadcrumbContexts : nullptr;
                    UINT ctxCountForOps = ctxPtr ? node->BreadcrumbContextsCount : 0;
                    const bool relevant = LogDredBreadcrumbWindow(nodeIdx, node->BreadcrumbCount, node->pLastBreadcrumbValue, node->pCommandHistory, dredBudget, ctxPtr, ctxCountForOps);
                    if (relevant) { LogCmdListSubmitCorrelation(dredBudget, nodeIdx, (void*)node->pCommandList); LogCmdListPsoState(dredBudget, nodeIdx, (void*)node->pCommandList); }

                    if (node->BreadcrumbContextsCount > 0 && node->pBreadcrumbContexts && IsReadable(node->pBreadcrumbContexts, node->BreadcrumbContextsCount * sizeof(D3D12_DRED_BREADCRUMB_CONTEXT))) {
                        const UINT ctxCount = node->BreadcrumbContextsCount;
                        const bool historyReadable = (node->pCommandHistory && node->BreadcrumbCount > 0 &&
                            IsReadable(node->pCommandHistory, (size_t)node->BreadcrumbCount * sizeof(D3D12_AUTO_BREADCRUMB_OP)));
                        const UINT kMaxCtxPerNode = relevant ? 64u : 16u;
                        const UINT logCtx = (ctxCount < kMaxCtxPerNode) ? ctxCount : kMaxCtxPerNode;
                        if (logCtx < ctxCount) DredLogf(dredBudget, "DRED_AB1[%u]: contexts bounded %u/%u (omitted=%u, relevant=%u)", nodeIdx, logCtx, ctxCount, ctxCount - logCtx, relevant ? 1u : 0u);
                        for (UINT ci = 0; ci < logCtx; ci++) {
                            const D3D12_DRED_BREADCRUMB_CONTEXT& c = node->pBreadcrumbContexts[ci];
                            const bool idxValid = (c.BreadcrumbIndex < node->BreadcrumbCount);
                            const char* opName = "<unknown>";
                            int opVal = -1;
                            if (idxValid && historyReadable) {
                                D3D12_AUTO_BREADCRUMB_OP op = node->pCommandHistory[c.BreadcrumbIndex];
                                opName = DredOpName(op);
                                opVal = (int)op;
                            } else if (!idxValid) {
                                opName = "<invalid-index>";
                            } else if (!historyReadable) {
                                opName = "<history-unreadable>";
                            }
                            char ctxBuf[160];
                            const wchar_t* pctx = c.pContextString;
                            size_t cci = 0;
                            if (pctx) {
                                for (; cci < 159; cci++) {
                                    if (!IsReadable(pctx + cci, sizeof(wchar_t))) break;
                                    wchar_t wc = pctx[cci];
                                    if (wc == 0) break;
                                    ctxBuf[cci] = (wc >= 32 && wc < 127) ? (char)wc : '?';
                                }
                            } else {
                                const char* nulls = "(null)";
                                while (*nulls && cci < 159) ctxBuf[cci++] = *nulls++;
                            }
                            ctxBuf[cci] = 0;
                            DredLogf(dredBudget, "DRED_CTX node=%u ctx=%u index=%u op=%s(%d) valid=%u context=%s",
                                nodeIdx, ci, c.BreadcrumbIndex, opName, opVal, idxValid ? 1u : 0u, ctxBuf);
                        }
                    } else if (node->BreadcrumbContextsCount > 0) {
                        DredLogf(dredBudget, "DRED_AB1[%u]: breadcrumb contexts unreadable (count=%u)", nodeIdx, node->BreadcrumbContextsCount);
                    }

                    logged++;
                    if (dredBudget.remaining == 0) { budgetExhausted = true; stopReason = "dred_line_budget_exhausted"; moreNodesMayRemain = (logged < nodesExamined); Log("DRED_AB1: output budget exhausted while logging node %u (omitted=%u, logged=%d/%d)", nodeIdx, (unsigned)dredBudget.omitted, logged, nodesExamined); break; }
                }
            }
            if (logged < nodesExamined) moreNodesMayRemain = true;
            Log("DRED_AB1_SUMMARY nodes_examined=%d nodes_logged=%d hard_limit=%d node_limit_reached=%u budget_exhausted=%u more_nodes_may_remain=%u stop_reason=%s dred_log_records_omitted=%u dred_budget_remaining=%u note=\"dred_log_records_omitted counts log lines omitted after budget exhaustion; source records may also be unexamined if traversal stopped early; incomplete/unknown nodes prioritized\"",
                nodesExamined, logged, kMaxDredNodes, nodeLimitReached ? 1u : 0u, budgetExhausted ? 1u : 0u, moreNodesMayRemain ? 1u : 0u, stopReason, (unsigned)dredBudget.omitted, (unsigned)dredBudget.remaining);        } else {
            DredLogf(dredBudget, "DRED_AB1: GetAutoBreadcrumbsOutput1 failed hr=0x%08lx; falling back to Output", (unsigned long)hrAB1);
            D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT ab = {};
            if (SUCCEEDED(dred1->GetAutoBreadcrumbsOutput(&ab))) {
                const D3D12_AUTO_BREADCRUMB_NODE* n = ab.pHeadAutoBreadcrumbNode;
                const void* seenAB[kMaxDredNodes] = {};
                int nodesExamined = 0;
                bool budgetExhausted = false;
                bool nodeLimitReached = false;
                bool moreNodesMayRemain = false;
                const char* stopReason = "end_of_list";
                while (n) {
                    if (!IsReadable(n, sizeof(*n))) { DredLogf(dredBudget, "DRED_AB: unreadable node at %p", (const void*)n); stopReason = "unreadable_node"; moreNodesMayRemain = true; break; }
                    bool cycle = false;
                    for (int si = 0; si < nodesExamined; si++) if (seenAB[si] == (const void*)n) { cycle = true; break; }
                    if (cycle) { DredLogf(dredBudget, "DRED_AB: cycle detected at node %p after %d nodes", (const void*)n, nodesExamined); stopReason = "cycle_detected"; break; }
                    if (nodesExamined >= kMaxDredNodes) { DredLogf(dredBudget, "DRED_AB: truncated after %d nodes (hard upper bound reached, more may exist)", nodesExamined); nodeLimitReached = true; stopReason = "node_limit"; moreNodesMayRemain = true; break; }
                    seenAB[nodesExamined] = (const void*)n;
                    UINT nodeIdx = (UINT)(nodesExamined + 1);
                    DredLogf(dredBudget, "DRED_AB[%u] cmdList=%p cmdQueue=%p count=%u",
                        nodeIdx, (void*)n->pCommandList, (void*)n->pCommandQueue, n->BreadcrumbCount);
                    const bool relevant = LogDredBreadcrumbWindow(nodeIdx, n->BreadcrumbCount, n->pLastBreadcrumbValue, n->pCommandHistory, dredBudget);
                    if (relevant) { LogCmdListSubmitCorrelation(dredBudget, nodeIdx, (void*)n->pCommandList); LogCmdListPsoState(dredBudget, nodeIdx, (void*)n->pCommandList); }
                    nodesExamined++;
                    if (dredBudget.remaining == 0) { budgetExhausted = true; stopReason = "dred_line_budget_exhausted"; moreNodesMayRemain = (n->pNext != nullptr); Log("DRED_AB: output budget exhausted after node %u (omitted=%u, more_nodes_may_remain=%u)", nodeIdx, (unsigned)dredBudget.omitted, moreNodesMayRemain ? 1u : 0u); break; }
                    n = n->pNext;
                }
                Log("DRED_AB_SUMMARY nodes_examined=%d hard_limit=%d node_limit_reached=%u budget_exhausted=%u more_nodes_may_remain=%u stop_reason=%s dred_log_records_omitted=%u dred_budget_remaining=%u note=\"dred_log_records_omitted counts log lines omitted after budget exhaustion; source records may also be unexamined if traversal stopped early\"",
                    nodesExamined, kMaxDredNodes, nodeLimitReached ? 1u : 0u, budgetExhausted ? 1u : 0u, moreNodesMayRemain ? 1u : 0u, stopReason, (unsigned)dredBudget.omitted, (unsigned)dredBudget.remaining);
            } else {
                DredLogf(dredBudget, "DRED_AB: GetAutoBreadcrumbsOutput failed");
            }
        }
        D3D12_DRED_PAGE_FAULT_OUTPUT1 pf1 = {};
        HRESULT hrPF1 = dred1->GetPageFaultAllocationOutput1(&pf1);
        if (SUCCEEDED(hrPF1)) {
            Log("DRED_PF1 vaddr=0x%llx", (unsigned long long)pf1.PageFaultVA);
            const D3D12_DRED_ALLOCATION_NODE1* a = pf1.pHeadExistingAllocationNode;
            const void* seenPF1[32] = {};
            int ai = 0;
            while (a) {
                if (!IsReadable(a, sizeof(*a))) { Log("DRED_PF1 existing: unreadable node at %p", (const void*)a); break; }
                bool cycle = false;
                for (int si = 0; si < ai; si++) if (seenPF1[si] == (const void*)a) { cycle = true; break; }
                if (cycle) { Log("DRED_PF1 existing: cycle detected at %p after %d nodes", (const void*)a, ai); break; }
                if (ai >= 32) { Log("DRED_PF1 existing: truncated after %d nodes", ai); break; }
                seenPF1[ai] = (const void*)a;
                char nm[128];
                Log("DRED_PF1 existing[%d] name=%s type=%d obj=%p",
                    ai++, SafeStrA(a->ObjectNameA, nm, sizeof nm), (int)a->AllocationType, (const void*)a->pObject);
                a = a->pNext;
            }
            a = pf1.pHeadRecentFreedAllocationNode;
            const void* seenPF1f[32] = {};
            ai = 0;
            while (a) {
                if (!IsReadable(a, sizeof(*a))) { Log("DRED_PF1 freed: unreadable node at %p", (const void*)a); break; }
                bool cycle = false;
                for (int si = 0; si < ai; si++) if (seenPF1f[si] == (const void*)a) { cycle = true; break; }
                if (cycle) { Log("DRED_PF1 freed: cycle detected at %p after %d nodes", (const void*)a, ai); break; }
                if (ai >= 32) { Log("DRED_PF1 freed: truncated after %d nodes", ai); break; }
                seenPF1f[ai] = (const void*)a;
                char nm[128];
                Log("DRED_PF1 freed[%d] name=%s type=%d obj=%p",
                    ai++, SafeStrA(a->ObjectNameA, nm, sizeof nm), (int)a->AllocationType, (const void*)a->pObject);
                a = a->pNext;
            }
        } else {
            Log("DRED_PF1: GetPageFaultAllocationOutput1 failed hr=0x%08lx; falling back to Output", (unsigned long)hrPF1);
            D3D12_DRED_PAGE_FAULT_OUTPUT pf = {};
            if (SUCCEEDED(dred1->GetPageFaultAllocationOutput(&pf))) {
                Log("DRED_PF vaddr=0x%llx", (unsigned long long)pf.PageFaultVA);
                const D3D12_DRED_ALLOCATION_NODE* a = pf.pHeadExistingAllocationNode;
                const void* seenPF[32] = {};
                int ai = 0;
                while (a) {
                    if (!IsReadable(a, sizeof(*a))) { Log("DRED_PF existing: unreadable node at %p", (const void*)a); break; }
                    bool cycle = false;
                    for (int si = 0; si < ai; si++) if (seenPF[si] == (const void*)a) { cycle = true; break; }
                    if (cycle) { Log("DRED_PF existing: cycle detected at %p after %d nodes", (const void*)a, ai); break; }
                    if (ai >= 32) { Log("DRED_PF existing: truncated after %d nodes", ai); break; }
                    seenPF[ai] = (const void*)a;
                    char nm[128];
                    Log("DRED_PF existing[%d] name=%s type=%d", ai++, SafeStrA(a->ObjectNameA, nm, sizeof nm), (int)a->AllocationType);
                    a = a->pNext;
                }
                a = pf.pHeadRecentFreedAllocationNode;
                const void* seenPFf[32] = {};
                ai = 0;
                while (a) {
                    if (!IsReadable(a, sizeof(*a))) { Log("DRED_PF freed: unreadable node at %p", (const void*)a); break; }
                    bool cycle = false;
                    for (int si = 0; si < ai; si++) if (seenPFf[si] == (const void*)a) { cycle = true; break; }
                    if (cycle) { Log("DRED_PF freed: cycle detected at %p after %d nodes", (const void*)a, ai); break; }
                    if (ai >= 32) { Log("DRED_PF freed: truncated after %d nodes", ai); break; }
                    seenPFf[ai] = (const void*)a;
                    char nm[128];
                    Log("DRED_PF freed[%d] name=%s type=%d", ai++, SafeStrA(a->ObjectNameA, nm, sizeof nm), (int)a->AllocationType);
                    a = a->pNext;
                }
            } else {
                Log("DRED_PF: GetPageFaultAllocationOutput failed");
            }
        }

        dred1->Release();
    } else {
        Log("DRED: ID3D12DeviceRemovedExtendedData1 not available");
    }

    // Persistent cross-capture summary (append-only, small)
    {
        wchar_t sumPath[MAX_PATH] = {}; 
        wcsncpy_s(sumPath, g_logPath, _TRUNCATE);
        wchar_t* slash = wcsrchr(sumPath, L'\\');
        wchar_t* fslash = wcsrchr(sumPath, L'/');
        wchar_t* sep = slash > fslash ? slash : fslash;
        if (sep) *(sep + 1) = L'\0'; else sumPath[0] = L'\0';
        wcsncat_s(sumPath, L"d3d12_crash_summaries.log", _TRUNCATE);
        HANDLE hf = CreateFileW(sumPath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hf != INVALID_HANDLE_VALUE) {
            char line[1536];
            SYSTEMTIME st{};
            GetLocalTime(&st);
            int n = snprintf(line, sizeof(line),
                "[%04u-%02u-%02u %02u:%02u:%02u.%03u] reason=0x%08lx exec=%llu lastExecQpc=%llu qpc=%llu cmdListCreate=%llu cmdListCreate1=%llu cmdListPatch=%llu cmdListReset=%llu cmdListSetPSO=%llu cmdListTracked=%llu execUntrackedSamples=%llu cl1Patched=%u qiCalls=%llu qiNewIids=%llu psoMap=%llu psoStoreAttempts=%llu psoStoreSuccess=%llu psoStoreUpdate=%llu psoStoreEmpty=%llu psoMapFullEvict=%llu psoLookupHits=%llu psoLookupMisses=%llu\r\n",
                st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                (unsigned long)reason,
                (unsigned long long)g_execCount.load(std::memory_order_relaxed),
                (unsigned long long)g_lastExecSubmitQpc.load(std::memory_order_relaxed),
                (unsigned long long)QpcNow(),
                (unsigned long long)g_cmdListCreateHits.load(std::memory_order_relaxed),
                (unsigned long long)g_cmdListCreate1Hits.load(std::memory_order_relaxed),
                (unsigned long long)g_cmdListPatchHits.load(std::memory_order_relaxed),
                (unsigned long long)g_cmdListResetHits.load(std::memory_order_relaxed),
                (unsigned long long)g_cmdListSetPsoHits.load(std::memory_order_relaxed),
                (unsigned long long)cmdListTracked,
                (unsigned long long)g_execUntrackedCmdListSamples.load(std::memory_order_relaxed),
        (unsigned)(g_patchCL1First.load(std::memory_order_relaxed) ? 1u : 0u),
        (unsigned long long)g_qiCalls.load(std::memory_order_relaxed),
        (unsigned long long)g_qiNewIids.load(std::memory_order_relaxed),
        (unsigned long long)psoMapSize,
        (unsigned long long)g_psoStoreAttempts.load(std::memory_order_relaxed),
        (unsigned long long)g_psoStoreSuccess.load(std::memory_order_relaxed),
        (unsigned long long)g_psoStoreUpdateExisting.load(std::memory_order_relaxed),
        (unsigned long long)g_psoStoreEmpty.load(std::memory_order_relaxed),
        (unsigned long long)g_psoStoreMapFullEvict.load(std::memory_order_relaxed),
        (unsigned long long)g_psoLookupHits.load(std::memory_order_relaxed),
        (unsigned long long)g_psoLookupMisses.load(std::memory_order_relaxed));
            if (n > 0) { DWORD wr = 0; WriteFile(hf, line, (DWORD)n, &wr, nullptr); }
            if (g_installSummary[0]) {
                char line2[1280];
                int n2 = snprintf(line2, sizeof(line2), "  device.install %s\r\n", g_installSummary);
                if (n2 > 0) { DWORD wr2 = 0; WriteFile(hf, line2, (DWORD)n2, &wr2, nullptr); }
            }
            {
                std::vector<GUID> iids;
                AcquireSRWLockShared(&g_seenIidLock);
                iids = g_seenIids;
                ReleaseSRWLockShared(&g_seenIidLock);
                char line3[256];
                int n3 = snprintf(line3, sizeof(line3), "  qi.seen_iids count=%llu\r\n", (unsigned long long)iids.size());
                if (n3 > 0) { DWORD wr3 = 0; WriteFile(hf, line3, (DWORD)n3, &wr3, nullptr); }
                for (size_t qi = 0; qi < iids.size(); qi++) {
                    char gs[64]; GuidToStr(iids[qi], gs, sizeof(gs));
                    char line4[256];
                    int n4 = snprintf(line4, sizeof(line4), "  qi.iid[%llu]=%s\r\n", (unsigned long long)qi, gs);
                    if (n4 > 0) { DWORD wr4 = 0; WriteFile(hf, line4, (DWORD)n4, &wr4, nullptr); }
                }
                std::vector<std::string> devDetails;
                AcquireSRWLockShared(&g_seenIidLock);
                devDetails = g_seenDeviceIidDetails;
                ReleaseSRWLockShared(&g_seenIidLock);
                char line5[256];
                int n5 = snprintf(line5, sizeof(line5), "  qi.seen_device_iids count=%llu\r\n", (unsigned long long)devDetails.size());
                if (n5 > 0) { DWORD wr5 = 0; WriteFile(hf, line5, (DWORD)n5, &wr5, nullptr); }
                for (size_t di = 0; di < devDetails.size(); di++) {
                    char line6[1024];
                    int n6 = snprintf(line6, sizeof(line6), "  qi.device_iid[%llu]=%s\r\n", (unsigned long long)di, devDetails[di].c_str());
                    if (n6 > 0) { DWORD wr6 = 0; WriteFile(hf, line6, (DWORD)n6, &wr6, nullptr); }
                }
            }
            {
                const FirstTrackedCmdListRecord& r = g_firstTrackedCmdList;
                char line7[1536];
                int n7;
                if (r.ready.load(std::memory_order_acquire)) {
                    n7 = snprintf(line7, sizeof(line7),
                        "  first_tracked_cmdlist source=%s riid=%s type=%d nodeMask=%u flags=0x%x flagsAvailable=%u cmdList=%p vt=%p vtMod=%s Reset=%p ResetMod=%s SetPSO=%p SetPSOMod=%s initialPSO=%p initialPSOAvailable=%u vtReadable=%u patchedObject=%u\r\n",
                        r.source[0] ? r.source : "unavailable",
                        r.riid[0] ? r.riid : "unavailable",
                        r.commandListType,
                        (unsigned)r.nodeMask,
                        (unsigned)r.flags,
                        r.flagsAvailable ? 1u : 0u,
                        r.cmdList,
                        r.vt,
                        r.vtMod[0] ? r.vtMod : "unavailable",
                        r.resetFn,
                        r.resetMod[0] ? r.resetMod : "unavailable",
                        r.setPsoFn,
                        r.setPsoMod[0] ? r.setPsoMod : "unavailable",
                        r.initialPSO,
                        r.initialPsoAvailable ? 1u : 0u,
                        r.vtReadable ? 1u : 0u,
                        r.patchedObject ? 1u : 0u);
                } else {
                    n7 = snprintf(line7, sizeof(line7), "  first_tracked_cmdlist unavailable (no successful create hook record)\r\n");
                }
                if (n7 > 0) { DWORD wr7 = 0; WriteFile(hf, line7, (DWORD)n7, &wr7, nullptr); }
                if (r.ready.load(std::memory_order_acquire) && r.cmdList) {
                    uint32_t matches = 0;
                    AcquireSRWLockShared(&g_submitRingLock);
                    uint32_t count = g_submitRingCount;
                    uint32_t head = g_submitRingHead;
                    for (uint32_t si = 0; si < count && matches < 8; si++) {
                        uint32_t idx = (head + kSubmitRingSize - count + si) % kSubmitRingSize;
                        const CmdListSubmit& s = g_submitRing[idx];
                        if (s.cmdList == r.cmdList) {
                            char line8[512];
                            int n8 = snprintf(line8, sizeof(line8), "  first_tracked_cmdlist.submit_match[%u] exec=%llu qseq=%llu queue=%p batch=%u qpc=%llu\r\n",
                                matches, (unsigned long long)s.execNum, (unsigned long long)s.qseq, s.queue, (unsigned)s.batchSize, (unsigned long long)s.qpc);
                            if (n8 > 0) { DWORD wr8 = 0; WriteFile(hf, line8, (DWORD)n8, &wr8, nullptr); }
                            matches++;
                        }
                    }
                    ReleaseSRWLockShared(&g_submitRingLock);
                    if (matches == 0) {
                        char line8[256]; int n8 = snprintf(line8, sizeof(line8), "  first_tracked_cmdlist.submit_match none (scanned=%u)\r\n", (unsigned)count);
                        if (n8 > 0) { DWORD wr8 = 0; WriteFile(hf, line8, (DWORD)n8, &wr8, nullptr); }
                    }
                }
            }
            CloseHandle(hf);
        }
    }

    FlushLog();
}
using PFN_CLReset = HRESULT(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12CommandAllocator*, ID3D12PipelineState*);
static HRESULT STDMETHODCALLTYPE Hook_CLReset(ID3D12GraphicsCommandList* self, ID3D12CommandAllocator* alloc, ID3D12PipelineState* pso) {
    PFN_CLReset o = (PFN_CLReset)g_mCLReset.Find(self);
    if (!o) return E_FAIL;
    {
        AcquireSRWLockExclusive(&g_cmdListStateLock);
        CmdListState& st = g_cmdListState[(void*)self];
        st.lastPSO = (void*)pso;
        st.resetCount++;
        st.lastResetQpc = QpcNow();
        g_cmdListResetHits.fetch_add(1, std::memory_order_relaxed);
        bool first=false; bool e=false; first = g_cmdListResetFirst.compare_exchange_strong(e,true);
        ReleaseSRWLockExclusive(&g_cmdListStateLock);
        if (first) Log("cmdList: first Reset hit cmdList=%p pso=%p", (void*)self, (void*)pso);
    }
    return o(self, alloc, pso);
}

using PFN_CLSetPipelineState = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12PipelineState*);
static void STDMETHODCALLTYPE Hook_CLSetPipelineState(ID3D12GraphicsCommandList* self, ID3D12PipelineState* pso) {
    PFN_CLSetPipelineState o = (PFN_CLSetPipelineState)g_mCLSetPipelineState.Find(self);
    if (!o) return;
    {
        AcquireSRWLockExclusive(&g_cmdListStateLock);
        CmdListState& st = g_cmdListState[(void*)self];
        st.lastPSO = (void*)pso;
        st.setCount++;
        st.lastSetPsoQpc = QpcNow();
        g_cmdListSetPsoHits.fetch_add(1, std::memory_order_relaxed);
        bool first=false; bool e=false; first = g_cmdListSetPsoFirst.compare_exchange_strong(e,true);
        ReleaseSRWLockExclusive(&g_cmdListStateLock);
        if (first) Log("cmdList: first SetPipelineState hit cmdList=%p pso=%p", (void*)self, (void*)pso);
    }
    o(self, pso);
}
using PFN_ExecuteCommandLists = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
static void STDMETHODCALLTYPE Hook_ExecuteCommandLists(ID3D12CommandQueue* self, UINT num, ID3D12CommandList* const* lists) {
    PFN_ExecuteCommandLists o = (PFN_ExecuteCommandLists)g_mExecuteCommandLists.Find(self);
    if (!o) { Log("ExecuteCommandLists: missing original queue=%p", (void*)self); return; }
    uint64_t n = g_execCount.fetch_add(1, std::memory_order_relaxed) + 1;
    uint64_t nowMs = GetTickCount64();
    uint64_t submitQpc = QpcNow();
    g_lastExecSubmitQpc.store(submitQpc, std::memory_order_relaxed);
    QueueMeta* qm = GetOrAddQueue((void*)self, -1);
    uint64_t qseq = qm ? qm->seq.fetch_add(1, std::memory_order_relaxed) + 1 : 0;
    int qtype = qm ? qm->type.load(std::memory_order_relaxed) : -1;
    RecordCmdListSubmits(self, n, qseq, submitQpc, num, lists);
    if ((n % 256) == 0 && lists && num > 0) {
        static std::atomic<uint32_t> s_vtLogEvents{0};
        uint32_t vtEvt = s_vtLogEvents.fetch_add(1, std::memory_order_relaxed);
        AcquireSRWLockShared(&g_cmdListStateLock);
        for (UINT i = 0; i < num; i++) {
            void* cl = (void*)lists[i];
            if (!cl) continue;
            bool tracked = g_cmdListState.find(cl) != g_cmdListState.end();
            if (!tracked) g_execUntrackedCmdListSamples.fetch_add(1, std::memory_order_relaxed);
            if (vtEvt < 8 && i < 3) {
                void** vt = nullptr;
                char vtMod[64]={}, resetMod[64]={}, setPsoMod[64]={};
                if (IsReadable(cl, sizeof(void*))) vt = *(void***)cl;
                if (vt && IsReadable(vt, sizeof(void*) * 30)) {
                    ModNameFromPtr((void*)vt, vtMod, sizeof(vtMod));
                    ModNameFromPtr(vt[kCL_Reset], resetMod, sizeof(resetMod));
                    ModNameFromPtr(vt[kCL_SetPipelineState], setPsoMod, sizeof(setPsoMod));
                }
                Log("exec.sample exec=%llu i=%u cl=%p tracked=%u vt=%p vtMod=%s Reset=%p mod=%s SetPSO=%p mod=%s",
                    (unsigned long long)n, (unsigned)i, cl, tracked?1u:0u, (void*)vt, vtMod, vt?vt[kCL_Reset]:nullptr, resetMod, vt?vt[kCL_SetPipelineState]:nullptr, setPsoMod);
            }
        }
        ReleaseSRWLockShared(&g_cmdListStateLock);
    }
    uint64_t lastHb = g_lastHeartbeatTick.load(std::memory_order_relaxed);
    bool shouldLog = (nowMs - lastHb >= 5000 && g_lastHeartbeatTick.compare_exchange_strong(lastHb, nowMs)) || (n <= 20) || ((n % 500) == 0);
    if (shouldLog) {
        char clPtrs[256] = {};
        size_t off = 0;
        UINT show = num < 8 ? num : 8;
        for (UINT i = 0; i < show && off + 20 < sizeof(clPtrs); i++) {
            int w = snprintf(clPtrs + off, sizeof(clPtrs) - off, "%s%p", (i ? "," : ""), (void*)(lists ? lists[i] : nullptr));
            if (w <= 0) break;
            off += (size_t)w;
        }
        if (num > show && off + 20 < sizeof(clPtrs)) snprintf(clPtrs + off, sizeof(clPtrs) - off, ",+%u", (unsigned)(num - show));
        Log("ExecuteCommandLists #%llu queue=%p type=%d qseq=%llu cmdLists=%u cls=[%s]",
            (unsigned long long)n, (void*)self, qtype, (unsigned long long)qseq, (unsigned)num, clPtrs);
    }
    o(self, num, lists);
}

using PFN_GetDeviceRemovedReason = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*);
static HRESULT STDMETHODCALLTYPE Hook_GetDeviceRemovedReason(ID3D12Device* self) {
    PFN_GetDeviceRemovedReason o = (PFN_GetDeviceRemovedReason)g_mGetRemovedReason.Find(self);
    if (!o) return E_FAIL;
    HRESULT hr = o(self);
    if (FAILED(hr)) CaptureDred(self, hr);
    return hr;
}

using PFN_Signal = HRESULT(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, ID3D12Fence*, UINT64);
static HRESULT STDMETHODCALLTYPE Hook_Signal(ID3D12CommandQueue* self, ID3D12Fence* fence, UINT64 value) {
    PFN_Signal o = (PFN_Signal)g_mSignal.Find(self);
    if (!o) return E_FAIL;
    HRESULT hr = o(self, fence, value);
    static std::atomic<uint64_t> sigCount{0};
    uint64_t n = sigCount.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 20 || (n % 100) == 0) {
        Log("Signal #%llu queue=%p fence=%p value=%llu hr=0x%08lx", (unsigned long long)n, (void*)self, (void*)fence, (unsigned long long)value, (unsigned long)hr);
    }
    return hr;
}

using PFN_Wait = HRESULT(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, ID3D12Fence*, UINT64);
static HRESULT STDMETHODCALLTYPE Hook_Wait(ID3D12CommandQueue* self, ID3D12Fence* fence, UINT64 value) {
    PFN_Wait o = (PFN_Wait)g_mWait.Find(self);
    if (!o) return E_FAIL;
    HRESULT hr = o(self, fence, value);
    static std::atomic<uint64_t> waitCount{0};
    uint64_t n = waitCount.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 20 || (n % 100) == 0 || FAILED(hr)) {
        Log("Wait #%llu queue=%p fence=%p value=%llu hr=0x%08lx", (unsigned long long)n, (void*)self, (void*)fence, (unsigned long long)value, (unsigned long)hr);
    }
    return hr;
}

using PFN_CreateCommandQueue = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**);
static HRESULT STDMETHODCALLTYPE Hook_QI(IUnknown* self, REFIID riid, void** ppv);
static bool PatchCommandList(ID3D12CommandList* cl, ID3D12PipelineState* initialPSO, const char* source, const char* riidStr, int type) {
    if (!cl) return false;
    void** vt = *(void***)cl;
    if (!vt) return false;
    if (!IsReadable(vt, sizeof(void*) * 30)) {
        Log("cmdList.patch_skip cl=%p reason=vt_unreadable source=%s type=%d riid=%s", (void*)cl, source ? source : "?", type, riidStr ? riidStr : "?");
        return false;
    }
    char vtMod[64]={}, rsMod[64]={}, spMod[64]={};
    ModNameFromPtr((void*)vt, vtMod, sizeof(vtMod));
    void* resetFn = vt[kCL_Reset];
    void* setPsoFn = vt[kCL_SetPipelineState];
    ModNameFromPtr(resetFn, rsMod, sizeof(rsMod));
    ModNameFromPtr(setPsoFn, spMod, sizeof(spMod));

    // Only patch validated graphics command lists (DIRECT/BUNDLE + known GraphicsCommandList IID).
    // Inherited slots 10/25 are stable across GraphicsCommandList..10 (SDK 10.0.26100.0, verified).
    g_cmdListPatchHits.fetch_add(1, std::memory_order_relaxed);
    {
        static std::atomic<uint32_t> s_clPatchLog{0};
        uint32_t n = s_clPatchLog.fetch_add(1, std::memory_order_relaxed);
        if (n < 10) {
            Log("cmdList.patch cl=%p vt=%p vtMod=%s Reset=%p mod=%s SetPSO=%p mod=%s initialPSO=%p source=%s type=%d riid=%s",
                (void*)cl, (void*)vt, vtMod, resetFn, rsMod, setPsoFn, spMod, (void*)initialPSO, source ? source : "?", type, riidStr ? riidStr : "?");
        }
    }
    Patch(vt, 0, (void*)Hook_QI, g_mQI); // observation only
    bool pReset = Patch(vt, kCL_Reset, (void*)Hook_CLReset, g_mCLReset);
    bool pSetPso = Patch(vt, kCL_SetPipelineState, (void*)Hook_CLSetPipelineState, g_mCLSetPipelineState);
    bool patched = pReset && pSetPso;
    if (!patched) {
        Log("cmdList.patch_fail cl=%p vt=%p pReset=%u pSetPso=%u source=%s riid=%s", (void*)cl, (void*)vt, pReset?1u:0u, pSetPso?1u:0u, source?source:"?", riidStr?riidStr:"?");
    }
    AcquireSRWLockExclusive(&g_cmdListStateLock);
    CmdListState& st = g_cmdListState[(void*)cl];
    st.vtable = (void*)vt;
    st.type = type;
    snprintf(st.riid, sizeof(st.riid), "%s", riidStr ? riidStr : "unavailable");
    st.lastPSO = (void*)initialPSO;
    st.setCount = 0;
    st.resetCount = 0;
    st.createQpc = QpcNow();
    st.lastResetQpc = 0;
    st.lastSetPsoQpc = 0;
    ReleaseSRWLockExclusive(&g_cmdListStateLock);
    return patched;
}

using PFN_CreateCommandList = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator*, ID3D12PipelineState*, REFIID, void**);
static HRESULT STDMETHODCALLTYPE Hook_CreateCommandList(ID3D12Device* self, UINT nodeMask, D3D12_COMMAND_LIST_TYPE type, ID3D12CommandAllocator* alloc, ID3D12PipelineState* initialState, REFIID riid, void** ppCommandList) {
    PFN_CreateCommandList o = (PFN_CreateCommandList)g_mCreateCommandList.Find(self);
    if (!o) return E_FAIL;
    HRESULT hr = o(self, nodeMask, type, alloc, initialState, riid, ppCommandList);
    if (SUCCEEDED(hr) && ppCommandList && *ppCommandList) {
        g_cmdListCreateHits.fetch_add(1, std::memory_order_relaxed);
        void* cl = *ppCommandList;
        void** vt = *(void***)cl;
        char riidStr[64] = "unavailable"; GuidToStr(riid, riidStr, sizeof(riidStr));
        char vtMod[64] = "unavailable"; ModNameFromPtr((void*)vt, vtMod, sizeof(vtMod));
        void* resetFn = nullptr; void* setPsoFn = nullptr; char rsMod[64] = "unavailable"; char spMod[64] = "unavailable"; bool vtReadable = false;
        if (vt && IsReadable(vt, sizeof(void*) * 30)) {
            vtReadable = true;
            resetFn = vt[kCL_Reset]; setPsoFn = vt[kCL_SetPipelineState];
            ModNameFromPtr(resetFn, rsMod, sizeof(rsMod)); ModNameFromPtr(setPsoFn, spMod, sizeof(spMod));
        }
        bool isGraphics = (type == D3D12_COMMAND_LIST_TYPE_DIRECT || type == D3D12_COMMAND_LIST_TYPE_BUNDLE) && IsGraphicsCommandListIID(riid);
        Log("cmdList.create source=CreateCommandList riid=%s type=%d nodeMask=%u initialPSO=%p cmdList=%p vt=%p vtMod=%s Reset=%p ResetMod=%s SetPSO=%p SetPSOMod=%s graphics=%u",
            riidStr, (int)type, (unsigned)nodeMask, (void*)initialState, cl, (void*)vt, vtMod, resetFn, rsMod, setPsoFn, spMod, isGraphics ? 1u : 0u);
        bool patched = false;
        if (isGraphics) {
            patched = PatchCommandList((ID3D12CommandList*)cl, initialState, "CreateCommandList", riidStr, (int)type);
        }
        bool expected = false;
        if (g_firstCreateRecorded.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            FirstTrackedCmdListRecord& r = g_firstTrackedCmdList;
            snprintf(r.source, sizeof(r.source), "CreateCommandList");
            snprintf(r.riid, sizeof(r.riid), "%s", riidStr);
            r.nodeMask = (uint32_t)nodeMask;
            r.commandListType = (int)type;
            r.flags = 0; r.flagsAvailable = false;
            r.cmdList = cl; r.vt = (void*)vt;
            snprintf(r.vtMod, sizeof(r.vtMod), "%s", vtMod);
            r.resetFn = resetFn; snprintf(r.resetMod, sizeof(r.resetMod), "%s", rsMod);
            r.setPsoFn = setPsoFn; snprintf(r.setPsoMod, sizeof(r.setPsoMod), "%s", spMod);
            r.initialPSO = (void*)initialState; r.initialPsoAvailable = true;
            r.vtReadable = vtReadable; r.patchedObject = patched;
            r.ready.store(true, std::memory_order_release);
        }
        g_cmdListCreateFirst.store(true, std::memory_order_relaxed);
    }
    return hr;
}
using PFN_CreateCommandList1 = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_COMMAND_LIST_TYPE, D3D12_COMMAND_LIST_FLAGS, REFIID, void**);
static HRESULT STDMETHODCALLTYPE Hook_CreateCommandList1(ID3D12Device* self, UINT nodeMask, D3D12_COMMAND_LIST_TYPE type, D3D12_COMMAND_LIST_FLAGS flags, REFIID riid, void** ppCommandList) {
    PFN_CreateCommandList1 o = (PFN_CreateCommandList1)g_mCreateCommandList1.Find(self);
    if (!o) return E_FAIL;
    HRESULT hr = o(self, nodeMask, type, flags, riid, ppCommandList);
    if (SUCCEEDED(hr) && ppCommandList && *ppCommandList) {
        g_cmdListCreate1Hits.fetch_add(1, std::memory_order_relaxed);
        void* cl = *ppCommandList;
        void** vt = *(void***)cl;
        char riidStr[64] = "unavailable"; GuidToStr(riid, riidStr, sizeof(riidStr));
        char vtMod[64] = "unavailable"; ModNameFromPtr((void*)vt, vtMod, sizeof(vtMod));
        void* resetFn = nullptr; void* setPsoFn = nullptr; char rsMod[64] = "unavailable"; char spMod[64] = "unavailable"; bool vtReadable = false;
        if (vt && IsReadable(vt, sizeof(void*) * 30)) {
            vtReadable = true;
            resetFn = vt[kCL_Reset]; setPsoFn = vt[kCL_SetPipelineState];
            ModNameFromPtr(resetFn, rsMod, sizeof(rsMod)); ModNameFromPtr(setPsoFn, spMod, sizeof(spMod));
        }
        bool isGraphics = (type == D3D12_COMMAND_LIST_TYPE_DIRECT || type == D3D12_COMMAND_LIST_TYPE_BUNDLE) && IsGraphicsCommandListIID(riid);
        Log("cmdList.create source=CreateCommandList1 riid=%s type=%d nodeMask=%u flags=0x%x cmdList=%p vt=%p vtMod=%s Reset=%p ResetMod=%s SetPSO=%p SetPSOMod=%s graphics=%u",
            riidStr, (int)type, (unsigned)nodeMask, (unsigned)flags, cl, (void*)vt, vtMod, resetFn, rsMod, setPsoFn, spMod, isGraphics ? 1u : 0u);
        bool patched = false;
        if (isGraphics) {
            patched = PatchCommandList((ID3D12CommandList*)cl, nullptr, "CreateCommandList1", riidStr, (int)type);
        }
        bool expected = false;
        if (g_firstCreateRecorded.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            FirstTrackedCmdListRecord& r = g_firstTrackedCmdList;
            snprintf(r.source, sizeof(r.source), "CreateCommandList1");
            snprintf(r.riid, sizeof(r.riid), "%s", riidStr);
            r.nodeMask = (uint32_t)nodeMask;
            r.commandListType = (int)type;
            r.flags = (uint32_t)flags; r.flagsAvailable = true;
            r.cmdList = cl; r.vt = (void*)vt;
            snprintf(r.vtMod, sizeof(r.vtMod), "%s", vtMod);
            r.resetFn = resetFn; snprintf(r.resetMod, sizeof(r.resetMod), "%s", rsMod);
            r.setPsoFn = setPsoFn; snprintf(r.setPsoMod, sizeof(r.setPsoMod), "%s", spMod);
            r.initialPSO = nullptr; r.initialPsoAvailable = false;
            r.vtReadable = vtReadable; r.patchedObject = patched;
            r.ready.store(true, std::memory_order_release);
        }
        g_cmdListCreate1First.store(true, std::memory_order_relaxed);
    }
    return hr;
}
static bool IsKnownDeviceIID(REFIID riid) {
    if (riid == __uuidof(ID3D12Device)) return true;
    for (size_t i = 0; i < sizeof(kDeviceIIDs) / sizeof(kDeviceIIDs[0]); i++) if (riid == kDeviceIIDs[i]) return true;
    static const GUID kExtra[] = {
        {0x5405c344,0xd457,0x444e,{0xb4,0xdd,0x23,0x66,0xe4,0x5a,0xee,0x39}}, // ID3D12Device11
        {0x5af5c532,0x4c91,0x4cd0,{0xb5,0x41,0x15,0xa4,0x05,0x39,0x5f,0xc5}}, // ID3D12Device12
        {0x14eecffc,0x4df8,0x40f7,{0xa1,0x18,0x5c,0x81,0x6f,0x45,0x69,0x5e}}, // ID3D12Device13
        {0x5f6e592d,0xd895,0x44c2,{0x8e,0x4a,0x88,0xad,0x49,0x26,0xd3,0x23}}, // ID3D12Device14
    };
    for (size_t i = 0; i < sizeof(kExtra) / sizeof(kExtra[0]); i++) if (riid == kExtra[i]) return true;
    return false;
}

static void LogObservedIID(const char* source, REFIID riid, void* obj) {
    GUID g = riid;
    AcquireSRWLockExclusive(&g_seenIidLock);
    for (auto& s : g_seenIids) { if (memcmp(&s, &g, sizeof(GUID)) == 0) { ReleaseSRWLockExclusive(&g_seenIidLock); return; } }
    g_seenIids.push_back(g);
    g_qiNewIids.fetch_add(1, std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&g_seenIidLock);
    char gs[64]; GuidToStr(riid, gs, sizeof(gs));
    if (IsKnownDeviceIID(riid) && obj) {
        void** vt = *(void***)obj;
        char vtMod[64]={}, clMod[64]={}, cl1Mod[64]={};
        ModNameFromPtr((void*)vt, vtMod, sizeof(vtMod));
        char detail[512];
        if (IsReadable(vt, sizeof(void*) * 60)) {
            ModNameFromPtr(vt[kDev_CreateCommandList], clMod, sizeof(clMod));
            ModNameFromPtr(vt[kDev4_CreateCommandList1], cl1Mod, sizeof(cl1Mod));
            snprintf(detail, sizeof(detail), "source=%s iid=%s obj=%p vt=%p vtMod=%s CL[5]=%p mod=%s CL1[51]=%p mod=%s",
                source, gs, obj, (void*)vt, vtMod, vt[kDev_CreateCommandList], clMod, vt[kDev4_CreateCommandList1], cl1Mod);
        } else {
            snprintf(detail, sizeof(detail), "source=%s iid=%s obj=%p vt=%p vtMod=%s vt_unreadable",
                source, gs, obj, (void*)vt, vtMod);
        }
        Log("qi.new_device_iid %s", detail);
        AcquireSRWLockExclusive(&g_seenIidLock);
        g_seenDeviceIidDetails.push_back(detail);
        ReleaseSRWLockExclusive(&g_seenIidLock);
    } else {
        Log("qi.new_iid source=%s iid=%s obj=%p", source, gs, obj);
    }
}

using PFN_QI = HRESULT(STDMETHODCALLTYPE*)(IUnknown*, REFIID, void**);
static HRESULT STDMETHODCALLTYPE Hook_QI(IUnknown* self, REFIID riid, void** ppv) {
    PFN_QI o = (PFN_QI)g_mQI.Find(self);
    if (!o) return E_NOINTERFACE;
    g_qiCalls.fetch_add(1, std::memory_order_relaxed);
    HRESULT hr = o(self, riid, ppv);
    if (SUCCEEDED(hr) && ppv && *ppv) {
        LogObservedIID("QI", riid, *ppv);
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE Hook_CreateCommandQueue(ID3D12Device* self, const D3D12_COMMAND_QUEUE_DESC* desc, REFIID riid, void** ppQueue) {
    PFN_CreateCommandQueue o = (PFN_CreateCommandQueue)g_mCreateQueue.Find(self);
    if (!o) { Log("CreateCommandQueue: missing original for %p", (void*)*(void***)self); return E_FAIL; }
    HRESULT hr = o(self, desc, riid, ppQueue);
    if (SUCCEEDED(hr) && ppQueue && *ppQueue) {
        void** vt = *(void***)*ppQueue;
        Patch(vt, kQueue_ExecuteCommandLists, (void*)Hook_ExecuteCommandLists, g_mExecuteCommandLists);
        Patch(vt, kQueue_Signal, (void*)Hook_Signal, g_mSignal);
        Patch(vt, kQueue_Wait, (void*)Hook_Wait, g_mWait);
        int qtype = desc ? (int)desc->Type : -1;
        GetOrAddQueue(*ppQueue, qtype);
        Log("CreateCommandQueue hooked queue=%p type=%d", *ppQueue, qtype);
    }
    return hr;
}

static void PatchLibrary(IUnknown* lib) {
    if (!lib) return;
    IUnknown* base = nullptr;
    if (SUCCEEDED(lib->QueryInterface(kIID_PipelineLibrary, (void**)&base)) && base) {
        void** vt = *(void***)base;
        Patch(vt, kLib_LoadGraphicsPipeline, (void*)Hook_LoadGPS, g_mLoadGPS);
        Patch(vt, kLib_LoadComputePipeline, (void*)Hook_LoadCPS, g_mLoadCPS);
        base->Release();
    }
    IUnknown* l1 = nullptr;
    if (SUCCEEDED(lib->QueryInterface(kIID_PipelineLibrary1, (void**)&l1)) && l1) {
        void** vt = *(void***)l1;
        Patch(vt, kLib_LoadGraphicsPipeline, (void*)Hook_LoadGPS, g_mLoadGPS);
        Patch(vt, kLib_LoadComputePipeline, (void*)Hook_LoadCPS, g_mLoadCPS);
        Patch(vt, kLib_LoadPipeline, (void*)Hook_LoadPipeline, g_mLoadPipeline);
        l1->Release();
    }
}

using PFN_CreateLib = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const void*, SIZE_T, REFIID, void**);
static HRESULT STDMETHODCALLTYPE Hook_CreateLib(ID3D12Device* self, const void* blob, SIZE_T len, REFIID riid, void** pp) {
    static std::atomic<bool> first{false};
    if (!first.exchange(true)) Log("first call: CreatePipelineLibrary");
    PFN_CreateLib o = (PFN_CreateLib)g_mCreateLib.Find(self);
    if (!o) { Log("CreatePipelineLibrary: missing original for %p", (void*)*(void***)self); return E_FAIL; }
    HRESULT hr = o(self, blob, len, riid, pp);
    if (SUCCEEDED(hr) && pp && *pp) PatchLibrary((IUnknown*)*pp);
    return hr;
}

static void PatchDeviceVtable(void** vt, int level) {
    Patch(vt, 0, (void*)Hook_QI, g_mQI); // observation: log first-seen IIDs
    Patch(vt, kDev_CreateCommandQueue, (void*)Hook_CreateCommandQueue, g_mCreateQueue);
    Patch(vt, kDev_CreateCommandList, (void*)Hook_CreateCommandList, g_mCreateCommandList);
    if (level >= 4) {
        Patch(vt, kDev4_CreateCommandList1, (void*)Hook_CreateCommandList1, g_mCreateCommandList1);
        bool e=false; if (g_patchCL1First.compare_exchange_strong(e,true)) Log("device: patched CreateCommandList1 slot=%d level=%d vt=%p", kDev4_CreateCommandList1, level, (void*)vt);
    }
    Patch(vt, kDev_CreateGraphicsPipelineState, (void*)Hook_CreateGPS, g_mCreateGPS);
    Patch(vt, kDev_CreateComputePipelineState, (void*)Hook_CreateCPS, g_mCreateCPS);
    Patch(vt, kDev_GetDeviceRemovedReason, (void*)Hook_GetDeviceRemovedReason, g_mGetRemovedReason);
    if (level >= 1 && g_cfg.hookLibraries) Patch(vt, kDev_CreatePipelineLibrary, (void*)Hook_CreateLib, g_mCreateLib);
    if (level >= 2) Patch(vt, kDev_CreatePipelineState, (void*)Hook_CreatePS, g_mCreatePS);
}
static void InstallDeviceHooks(IUnknown* unk) {
    ID3D12Device* dev = nullptr;
    if (FAILED(unk->QueryInterface(__uuidof(ID3D12Device), (void**)&dev)) || !dev) return;
    auto logIface = [&](const char* name, void* obj, int level) {
        void** vt = *(void***)obj;
        char vtMod[64]={}, clMod[64]={}, rmMod[64]={}, cl1Mod[64]={};
        ModNameFromPtr((void*)vt, vtMod, sizeof(vtMod));
        ModNameFromPtr(vt[kDev_CreateCommandList], clMod, sizeof(clMod));
        ModNameFromPtr(vt[kDev_GetDeviceRemovedReason], rmMod, sizeof(rmMod));
        void* cl1p = (level >= 4) ? vt[kDev4_CreateCommandList1] : nullptr;
        if (cl1p) ModNameFromPtr(cl1p, cl1Mod, sizeof(cl1Mod));
        Log("device.iface %s level=%d obj=%p vt=%p vtMod=%s CreateCommandList[%d]=%p mod=%s GetRemovedReason[%d]=%p mod=%s CreateCommandList1[%d]=%p mod=%s",
            name, level, obj, (void*)vt, vtMod,
            kDev_CreateCommandList, vt[kDev_CreateCommandList], clMod,
            kDev_GetDeviceRemovedReason, vt[kDev_GetDeviceRemovedReason], rmMod,
            kDev4_CreateCommandList1, cl1p, cl1p ? cl1Mod : "n/a");
    };
    logIface("ID3D12Device", dev, 0);
    PatchDeviceVtable(*(void***)dev, 0);
    char ifaces[256] = "ID3D12Device";
    for (size_t i = 0; i < sizeof(kDeviceIIDs) / sizeof(kDeviceIIDs[0]); i++) {
        IUnknown* p = nullptr;
        if (SUCCEEDED(unk->QueryInterface(kDeviceIIDs[i], (void**)&p)) && p) {
            char nm[32]; snprintf(nm, sizeof(nm), ",ID3D12Device%u", (unsigned)i + 1);
            strncat_s(ifaces, nm, _TRUNCATE);
            char iname[32]; snprintf(iname, sizeof(iname), "ID3D12Device%u", (unsigned)i + 1);
            logIface(iname, p, (int)i + 1);
            PatchDeviceVtable(*(void***)p, (int)i + 1);
            p->Release();
        }
    }
    PatchDeviceVtable(*(void***)unk, 0);
    {
        void** vt = *(void***)dev;
        char vtMod[64]={}, clMod[64]={}; ModNameFromPtr((void*)vt, vtMod, sizeof(vtMod)); ModNameFromPtr(vt[kDev_CreateCommandList], clMod, sizeof(clMod));
        bool e=false; if (g_installSummarySet.compare_exchange_strong(e,true)) {
            snprintf(g_installSummary, sizeof(g_installSummary), "ifaces=%s vt=%p vtMod=%s CreateCommandList=%p clMod=%s cl1Patched=%u", ifaces, (void*)vt, vtMod, vt[kDev_CreateCommandList], clMod, (unsigned)(g_patchCL1First.load()?1u:0u));
        }
    }
    Log("device hooks installed (device %p) ifaces=[%s]", (void*)dev, ifaces);
    dev->Release();
}

// ---- Forwarding / init ----
static void ResolveFwd() {
    if (g_realMod) return;
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    wcscat_s(sys, L"\\d3d12.dll");
    g_realMod = LoadLibraryW(sys);
    if (!g_realMod) return;
    for (size_t i = 0; i < sizeof(kFwdNames) / sizeof(kFwdNames[0]); i++)
        g_fwd[i] = (void*)GetProcAddress(g_realMod, kFwdNames[i] ? kFwdNames[i] : MAKEINTRESOURCEA(kFwdOrds[i]));
}

using PFN_CreateDevice = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
static PFN_CreateDevice g_realCreateDevice = nullptr;
static INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK InitFn(PINIT_ONCE, PVOID, PVOID*) {
    wchar_t dir[MAX_PATH];
    GetModuleFileNameW(g_self, dir, MAX_PATH);
    wchar_t* slash = wcsrchr(dir, L'\\');
    if (slash) slash[1] = 0;
    wchar_t iniPath[MAX_PATH];
    swprintf(iniPath, MAX_PATH, L"%lsd3d12_proxy.ini", dir);
    swprintf(g_logPath, MAX_PATH, L"%lsd3d12_proxy.log", dir);
    swprintf(g_dumpDir, MAX_PATH, L"%lsd3d12_proxy_dump\\", dir);
    DeleteFileW(g_logPath);
    wchar_t loadedPath[MAX_PATH];
    swprintf(loadedPath, MAX_PATH, L"%lsd3d12_proxy_loaded.txt", dir);
    HANDLE lf = CreateFileW(loadedPath, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (lf != INVALID_HANDLE_VALUE) {
        char msg[64]; int len = wsprintfA(msg, "proxy loaded, pid %lu\r\n", GetCurrentProcessId());
        DWORD wr; WriteFile(lf, msg, len, &wr, nullptr); CloseHandle(lf);
    }

    g_cfg.installHooks = GetPrivateProfileIntW(L"Settings", L"InstallHooks", g_cfg.installHooks, iniPath);
    g_cfg.logPSO = GetPrivateProfileIntW(L"Settings", L"LogPSO", g_cfg.logPSO, iniPath);
    g_cfg.dumpShaders = GetPrivateProfileIntW(L"Settings", L"DumpShaders", g_cfg.dumpShaders, iniPath);
    g_cfg.hookLibraries = GetPrivateProfileIntW(L"Settings", L"HookLibraries", g_cfg.hookLibraries, iniPath);
    g_cfg.hookStreams = GetPrivateProfileIntW(L"Settings", L"HookStreams", g_cfg.hookStreams, iniPath);
    g_cfg.debugOutput = GetPrivateProfileIntW(L"Settings", L"DebugOutput", g_cfg.debugOutput, iniPath);
    if (g_cfg.dumpShaders) CreateDirectoryW(g_dumpDir, nullptr);

    ResolveFwd();
    if (g_realMod) g_realCreateDevice = (PFN_CreateDevice)GetProcAddress(g_realMod, "D3D12CreateDevice");
    Log("fh6_proxy init: real=%p hooks=%d logPSO=%d dumpShaders=%d hookLibraries=%d hookStreams=%d",
        (void*)g_realMod, g_cfg.installHooks, g_cfg.logPSO, g_cfg.dumpShaders, g_cfg.hookLibraries, g_cfg.hookStreams);
    return TRUE;
}

static void EnableDred() {
    if (!g_realMod) return;
    using PFN_D3D12GetDebugInterface = HRESULT(WINAPI*)(REFIID, void**);
    auto getDbg = (PFN_D3D12GetDebugInterface)GetProcAddress(g_realMod, "D3D12GetDebugInterface");
    if (!getDbg) { Log("DRED: D3D12GetDebugInterface not found in real d3d12.dll"); return; }

    // Prefer Settings2 so we can explicitly disable markers-only breadcrumbs (Settings2 API).
    ID3D12DeviceRemovedExtendedDataSettings2* s2 = nullptr;
    HRESULT hr = getDbg(__uuidof(ID3D12DeviceRemovedExtendedDataSettings2), (void**)&s2);
    if (SUCCEEDED(hr) && s2) {
        s2->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        s2->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        s2->SetBreadcrumbContextEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        s2->UseMarkersOnlyAutoBreadcrumbs(FALSE); // ensure full op breadcrumbs, not marker-only
        s2->Release();
        Log("DRED: enabled AutoBreadcrumbs+PageFault+BreadcrumbContext; UseMarkersOnlyAutoBreadcrumbs(FALSE) (Settings2)");
        return;
    }

    ID3D12DeviceRemovedExtendedDataSettings1* s1 = nullptr;
    hr = getDbg(__uuidof(ID3D12DeviceRemovedExtendedDataSettings1), (void**)&s1);
    if (SUCCEEDED(hr) && s1) {
        s1->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        s1->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        s1->SetBreadcrumbContextEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        ID3D12DeviceRemovedExtendedDataSettings2* s2q = nullptr;
        if (SUCCEEDED(s1->QueryInterface(__uuidof(ID3D12DeviceRemovedExtendedDataSettings2), (void**)&s2q)) && s2q) {
            s2q->UseMarkersOnlyAutoBreadcrumbs(FALSE);
            s2q->Release();
            Log("DRED: Settings1 enabled; Settings2.UseMarkersOnlyAutoBreadcrumbs(FALSE) applied");
        } else {
            Log("DRED: enabled AutoBreadcrumbs+PageFault+BreadcrumbContext (Settings1); Settings2 unavailable");
        }
        s1->Release();
        return;
    }

    ID3D12DeviceRemovedExtendedDataSettings* s = nullptr;
    hr = getDbg(__uuidof(ID3D12DeviceRemovedExtendedDataSettings), (void**)&s);
    if (SUCCEEDED(hr) && s) {
        s->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        s->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        s->Release();
        Log("DRED: enabled AutoBreadcrumbs+PageFault (Settings); BreadcrumbContext/MarkersOnly controls unavailable");
        return;
    }

    Log("DRED: failed to enable (hr=0x%08lx)", (unsigned long)hr);
}

extern "C" HRESULT WINAPI Proxy_D3D12CreateDevice(IUnknown* adapter, D3D_FEATURE_LEVEL fl, REFIID riid, void** ppDevice) {
    InitOnceExecuteOnce(&g_once, InitFn, nullptr, nullptr);
    if (!g_realCreateDevice) return E_FAIL;
    Log("D3D12CreateDevice requested fl=0x%x adapter=%p", (unsigned)fl, (void*)adapter);
    if (adapter) {
        IDXGIAdapter1* ad1 = nullptr;
        if (SUCCEEDED(adapter->QueryInterface(__uuidof(IDXGIAdapter1), (void**)&ad1)) && ad1) {
            DXGI_ADAPTER_DESC1 desc = {};
            if (SUCCEEDED(ad1->GetDesc1(&desc))) {
                char nm[128];
                WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, nm, sizeof nm, nullptr, nullptr);
                Log("Adapter: %s LUID=%08x:%08x Vendor=%04x Device=%04x", nm, desc.AdapterLuid.HighPart, desc.AdapterLuid.LowPart, desc.VendorId, desc.DeviceId);
            }
            ad1->Release();
        }
    }
    EnableDred();
    HRESULT hr = g_realCreateDevice(adapter, fl, riid, ppDevice);
    Log("D3D12CreateDevice -> 0x%08lx", (unsigned long)hr);
    if (g_cfg.installHooks && SUCCEEDED(hr) && ppDevice && *ppDevice) InstallDeviceHooks((IUnknown*)*ppDevice);
    return hr;
}

extern "C" void* __stdcall FwdDispatch(unsigned int idx) {
    InitOnceExecuteOnce(&g_once, InitFn, nullptr, nullptr);
    if (idx < (sizeof(kFwdNames) / sizeof(kFwdNames[0]))) return g_fwd[idx];
    return nullptr;
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = (HMODULE)h;
        DisableThreadLibraryCalls(h);
    }
    return TRUE;
}
