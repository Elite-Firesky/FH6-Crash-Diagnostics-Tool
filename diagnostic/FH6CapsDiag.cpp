#include <windows.h>
#include <dxgi1_6.h>
#include <d3d12.h>

#include <cstdio>
#include <cstdint>
#include <vector>
#include <string>

#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3d12.lib")

static const char* HrName(HRESULT hr) {
    switch (hr) {
    case S_OK: return "S_OK";
    case E_INVALIDARG: return "E_INVALIDARG";
    case E_NOINTERFACE: return "E_NOINTERFACE";
    case E_NOTIMPL: return "E_NOTIMPL";
    case E_FAIL: return "E_FAIL";
    case DXGI_ERROR_UNSUPPORTED: return "DXGI_ERROR_UNSUPPORTED";
    case DXGI_ERROR_NOT_FOUND: return "DXGI_ERROR_NOT_FOUND";
    default: return "HRESULT";
    }
}

static void PrintHr(const char* label, HRESULT hr) {
    std::printf("%s: %s (0x%08lX)\n", label, HrName(hr), static_cast<unsigned long>(hr));
}

static const char* FeatureLevelToString(D3D_FEATURE_LEVEL fl) {
    switch (fl) {
    case D3D_FEATURE_LEVEL_12_2: return "12_2";
    case D3D_FEATURE_LEVEL_12_1: return "12_1";
    case D3D_FEATURE_LEVEL_12_0: return "12_0";
    case D3D_FEATURE_LEVEL_11_1: return "11_1";
    case D3D_FEATURE_LEVEL_11_0: return "11_0";
    case D3D_FEATURE_LEVEL_10_1: return "10_1";
    case D3D_FEATURE_LEVEL_10_0: return "10_0";
    case D3D_FEATURE_LEVEL_9_3:  return "9_3";
    case D3D_FEATURE_LEVEL_9_2:  return "9_2";
    case D3D_FEATURE_LEVEL_9_1:  return "9_1";
    case D3D_FEATURE_LEVEL_1_0_CORE: return "1_0_CORE";
    default: return "UNKNOWN";
    }
}

static const char* ShaderModelToString(D3D_SHADER_MODEL sm) {
    switch (sm) {
    case D3D_SHADER_MODEL_5_1: return "5_1 (0x51)";
    case D3D_SHADER_MODEL_6_0: return "6_0 (0x60)";
    case D3D_SHADER_MODEL_6_1: return "6_1 (0x61)";
    case D3D_SHADER_MODEL_6_2: return "6_2 (0x62)";
    case D3D_SHADER_MODEL_6_3: return "6_3 (0x63)";
    case D3D_SHADER_MODEL_6_4: return "6_4 (0x64)";
    case D3D_SHADER_MODEL_6_5: return "6_5 (0x65)";
    case D3D_SHADER_MODEL_6_6: return "6_6 (0x66)";
    case D3D_SHADER_MODEL_6_7: return "6_7 (0x67)";
    case D3D_SHADER_MODEL_6_8: return "6_8 (0x68)";
    case D3D_SHADER_MODEL_6_9: return "6_9 (0x69)";
    // D3D_SHADER_MODEL_6_10 may not exist in older SDKs; handle by value below.
    default: {
        static char buf[32];
        std::snprintf(buf, sizeof(buf), "UNKNOWN (0x%X)", static_cast<unsigned>(sm));
        return buf;
    }
    }
}

static const char* MeshShaderTierToString(D3D12_MESH_SHADER_TIER t) {
    switch (t) {
    case D3D12_MESH_SHADER_TIER_NOT_SUPPORTED: return "NOT_SUPPORTED (0)";
    case D3D12_MESH_SHADER_TIER_1: return "TIER_1 (10)";
    default: {
        static char buf[32];
        std::snprintf(buf, sizeof(buf), "UNKNOWN (%d)", static_cast<int>(t));
        return buf;
    }
    }
}

static const char* SamplerFeedbackTierToString(D3D12_SAMPLER_FEEDBACK_TIER t) {
    switch (t) {
    case D3D12_SAMPLER_FEEDBACK_TIER_NOT_SUPPORTED: return "NOT_SUPPORTED (0)";
    case D3D12_SAMPLER_FEEDBACK_TIER_0_9: return "TIER_0_9 (90)";
    case D3D12_SAMPLER_FEEDBACK_TIER_1_0: return "TIER_1_0 (100)";
    default: {
        static char buf[32];
        std::snprintf(buf, sizeof(buf), "UNKNOWN (%d)", static_cast<int>(t));
        return buf;
    }
    }
}

static const char* ResourceBindingTierToString(D3D12_RESOURCE_BINDING_TIER t) {
    switch (t) {
    case D3D12_RESOURCE_BINDING_TIER_1: return "TIER_1";
    case D3D12_RESOURCE_BINDING_TIER_2: return "TIER_2";
    case D3D12_RESOURCE_BINDING_TIER_3: return "TIER_3";
    default: return "UNKNOWN";
    }
}

static const char* ResourceHeapTierToString(D3D12_RESOURCE_HEAP_TIER t) {
    switch (t) {
    case D3D12_RESOURCE_HEAP_TIER_1: return "TIER_1";
    case D3D12_RESOURCE_HEAP_TIER_2: return "TIER_2";
    default: return "UNKNOWN";
    }
}

static const char* BoolStr(BOOL v) { return v ? "TRUE" : "FALSE"; }

static void PrintAdapterDesc(const DXGI_ADAPTER_DESC1& desc) {
    std::printf("Adapter: %ls\n", desc.Description);
    std::printf("  VendorId: 0x%04X\n", static_cast<unsigned>(desc.VendorId));
    std::printf("  DeviceId: 0x%04X\n", static_cast<unsigned>(desc.DeviceId));
    std::printf("  SubSysId: 0x%08X\n", static_cast<unsigned>(desc.SubSysId));
    std::printf("  Revision: 0x%04X\n", static_cast<unsigned>(desc.Revision));
    std::printf("  DedicatedVideoMemory: %llu bytes (%.2f GiB)\n",
        static_cast<unsigned long long>(desc.DedicatedVideoMemory),
        static_cast<double>(desc.DedicatedVideoMemory) / (1024.0 * 1024.0 * 1024.0));
    std::printf("  DedicatedSystemMemory: %llu bytes\n",
        static_cast<unsigned long long>(desc.DedicatedSystemMemory));
    std::printf("  SharedSystemMemory: %llu bytes\n",
        static_cast<unsigned long long>(desc.SharedSystemMemory));
    std::printf("  AdapterLuid: 0x%08lX:%08lX\n",
        static_cast<unsigned long>(desc.AdapterLuid.HighPart),
        static_cast<unsigned long>(desc.AdapterLuid.LowPart));
    std::printf("  Flags: 0x%08X%s\n",
        static_cast<unsigned>(desc.Flags),
        (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ? " [SOFTWARE]" : "");
}

static void QueryFeature(ID3D12Device* device, D3D12_FEATURE feature, void* data, UINT size, const char* name) {
    HRESULT hr = device->CheckFeatureSupport(feature, data, size);
    std::printf("  CheckFeatureSupport(%s, size=%u): %s (0x%08lX)\n",
        name, size, HrName(hr), static_cast<unsigned long>(hr));
}

static void DumpFeatureLevels(ID3D12Device* device) {
    D3D_FEATURE_LEVEL requested[] = {
        D3D_FEATURE_LEVEL_12_2,
        D3D_FEATURE_LEVEL_12_1,
        D3D_FEATURE_LEVEL_12_0,
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
    };
    D3D12_FEATURE_DATA_FEATURE_LEVELS data = {};
    data.NumFeatureLevels = static_cast<UINT>(std::size(requested));
    data.pFeatureLevelsRequested = requested;
    QueryFeature(device, D3D12_FEATURE_FEATURE_LEVELS, &data, sizeof(data), "D3D12_FEATURE_FEATURE_LEVELS");
    if (data.MaxSupportedFeatureLevel != 0) {
        std::printf("    MaxSupportedFeatureLevel: %s (0x%X)\n",
            FeatureLevelToString(data.MaxSupportedFeatureLevel),
            static_cast<unsigned>(data.MaxSupportedFeatureLevel));
    }
}

static void DumpShaderModel(ID3D12Device* device) {
    // Ask for a high shader model; runtime clamps to supported max on success.
    D3D12_FEATURE_DATA_SHADER_MODEL data = {};
    data.HighestShaderModel = static_cast<D3D_SHADER_MODEL>(0x69); // SM 6.9 request
    HRESULT hr = device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &data, sizeof(data));
    std::printf("  CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, request=0x69): %s (0x%08lX)\n",
        HrName(hr), static_cast<unsigned long>(hr));
    if (SUCCEEDED(hr)) {
        std::printf("    HighestShaderModel: %s\n", ShaderModelToString(data.HighestShaderModel));
    } else {
        // Fallback: try older request values for older runtimes.
        D3D_SHADER_MODEL requests[] = {
            D3D_SHADER_MODEL_6_8, D3D_SHADER_MODEL_6_7, D3D_SHADER_MODEL_6_6,
            D3D_SHADER_MODEL_6_5, D3D_SHADER_MODEL_6_4, D3D_SHADER_MODEL_6_3,
            D3D_SHADER_MODEL_6_2, D3D_SHADER_MODEL_6_1, D3D_SHADER_MODEL_6_0,
            D3D_SHADER_MODEL_5_1,
        };
        for (auto req : requests) {
            D3D12_FEATURE_DATA_SHADER_MODEL d2 = {};
            d2.HighestShaderModel = req;
            HRESULT hr2 = device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &d2, sizeof(d2));
            std::printf("    Retry request %s: %s (0x%08lX)",
                ShaderModelToString(req), HrName(hr2), static_cast<unsigned long>(hr2));
            if (SUCCEEDED(hr2)) {
                std::printf(" -> HighestShaderModel=%s\n", ShaderModelToString(d2.HighestShaderModel));
                break;
            }
            std::printf("\n");
        }
    }
}

static void DumpOptions(ID3D12Device* device) {
    D3D12_FEATURE_DATA_D3D12_OPTIONS data = {};
    QueryFeature(device, D3D12_FEATURE_D3D12_OPTIONS, &data, sizeof(data), "D3D12_FEATURE_D3D12_OPTIONS");
    std::printf("    DoublePrecisionFloatShaderOps: %s\n", BoolStr(data.DoublePrecisionFloatShaderOps));
    std::printf("    OutputMergerLogicOp: %s\n", BoolStr(data.OutputMergerLogicOp));
    std::printf("    MinPrecisionSupport: 0x%X\n", static_cast<unsigned>(data.MinPrecisionSupport));
    std::printf("    TiledResourcesTier: %u\n", static_cast<unsigned>(data.TiledResourcesTier));
    std::printf("    ResourceBindingTier: %s (%u)\n", ResourceBindingTierToString(data.ResourceBindingTier), static_cast<unsigned>(data.ResourceBindingTier));
    std::printf("    PSSpecifiedStencilRefSupported: %s\n", BoolStr(data.PSSpecifiedStencilRefSupported));
    std::printf("    TypedUAVLoadAdditionalFormats: %s\n", BoolStr(data.TypedUAVLoadAdditionalFormats));
    std::printf("    ROVsSupported: %s\n", BoolStr(data.ROVsSupported));
    std::printf("    ConservativeRasterizationTier: %u\n", static_cast<unsigned>(data.ConservativeRasterizationTier));
    std::printf("    MaxGPUVirtualAddressBitsPerResource: %u\n", static_cast<unsigned>(data.MaxGPUVirtualAddressBitsPerResource));
    std::printf("    StandardSwizzle64KBSupported: %s\n", BoolStr(data.StandardSwizzle64KBSupported));
    std::printf("    CrossNodeSharingTier: %u\n", static_cast<unsigned>(data.CrossNodeSharingTier));
    std::printf("    CrossAdapterRowMajorTextureSupported: %s\n", BoolStr(data.CrossAdapterRowMajorTextureSupported));
    std::printf("    VPAndRTArrayIndexFromAnyShaderFeedingRasterizerSupportedWithoutGSEmulation: %s\n",
        BoolStr(data.VPAndRTArrayIndexFromAnyShaderFeedingRasterizerSupportedWithoutGSEmulation));
    std::printf("    ResourceHeapTier: %s (%u)\n", ResourceHeapTierToString(data.ResourceHeapTier), static_cast<unsigned>(data.ResourceHeapTier));
}

static void DumpOptions1(ID3D12Device* device) {
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 data = {};
    QueryFeature(device, D3D12_FEATURE_D3D12_OPTIONS1, &data, sizeof(data), "D3D12_FEATURE_D3D12_OPTIONS1");
    std::printf("    WaveOps: %s\n", BoolStr(data.WaveOps));
    std::printf("    WaveLaneCountMin: %u\n", static_cast<unsigned>(data.WaveLaneCountMin));
    std::printf("    WaveLaneCountMax: %u\n", static_cast<unsigned>(data.WaveLaneCountMax));
    std::printf("    TotalLaneCount: %u\n", static_cast<unsigned>(data.TotalLaneCount));
    std::printf("    ExpandedComputeResourceStates: %s\n", BoolStr(data.ExpandedComputeResourceStates));
    std::printf("    Int64ShaderOps: %s\n", BoolStr(data.Int64ShaderOps));
}

static void DumpOptions7(ID3D12Device* device) {
    D3D12_FEATURE_DATA_D3D12_OPTIONS7 data = {};
    QueryFeature(device, D3D12_FEATURE_D3D12_OPTIONS7, &data, sizeof(data), "D3D12_FEATURE_D3D12_OPTIONS7");
    std::printf("    MeshShaderTier: %s\n", MeshShaderTierToString(data.MeshShaderTier));
    std::printf("    SamplerFeedbackTier: %s\n", SamplerFeedbackTierToString(data.SamplerFeedbackTier));
}

static void DumpOptions12(ID3D12Device* device) {
    D3D12_FEATURE_DATA_D3D12_OPTIONS12 data = {};
    HRESULT hr = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &data, sizeof(data));
    std::printf("  CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12): %s (0x%08lX)\n",
        HrName(hr), static_cast<unsigned long>(hr));
    if (SUCCEEDED(hr)) {
        std::printf("    MSPrimitivesPipelineStatisticIncludesCulledPrimitives: %d\n",
            static_cast<int>(data.MSPrimitivesPipelineStatisticIncludesCulledPrimitives));
        std::printf("    EnhancedBarriersSupported: %s\n", BoolStr(data.EnhancedBarriersSupported));
        std::printf("    RelaxedFormatCastingSupported: %s\n", BoolStr(data.RelaxedFormatCastingSupported));
    } else {
        std::printf("    (OPTIONS12 not available or query failed; fields not trustworthy)\n");
    }
}

static void DumpArchitecture1(ID3D12Device* device) {
    D3D12_FEATURE_DATA_ARCHITECTURE1 data = {};
    data.NodeIndex = 0;
    QueryFeature(device, D3D12_FEATURE_ARCHITECTURE1, &data, sizeof(data), "D3D12_FEATURE_ARCHITECTURE1");
    std::printf("    TileBasedRenderer: %s\n", BoolStr(data.TileBasedRenderer));
    std::printf("    UMA: %s\n", BoolStr(data.UMA));
    std::printf("    CacheCoherentUMA: %s\n", BoolStr(data.CacheCoherentUMA));
    std::printf("    IsolatedMMU: %s\n", BoolStr(data.IsolatedMMU));
}

static void DumpGpuVirtualAddressSupport(ID3D12Device* device) {
    D3D12_FEATURE_DATA_GPU_VIRTUAL_ADDRESS_SUPPORT data = {};
    QueryFeature(device, D3D12_FEATURE_GPU_VIRTUAL_ADDRESS_SUPPORT, &data, sizeof(data), "D3D12_FEATURE_GPU_VIRTUAL_ADDRESS_SUPPORT");
    std::printf("    MaxGPUVirtualAddressBitsPerResource: %u\n", static_cast<unsigned>(data.MaxGPUVirtualAddressBitsPerResource));
    std::printf("    MaxGPUVirtualAddressBitsPerProcess: %u\n", static_cast<unsigned>(data.MaxGPUVirtualAddressBitsPerProcess));
}

static void DumpForDevice(ID3D12Device* device) {
    DumpFeatureLevels(device);
    DumpShaderModel(device);
    DumpOptions(device);
    DumpOptions1(device);
    DumpOptions7(device);
    DumpOptions12(device);
    DumpArchitecture1(device);
    DumpGpuVirtualAddressSupport(device);
}

int wmain() {
    std::printf("FH6 Pascal Capability Diagnostic\n");
    std::printf("================================\n");
    std::printf("This tool queries D3D12 capabilities through the system D3D12 runtime.\n");
    std::printf("It does not modify any files and does not use Agility SDK DLLs.\n\n");

    IDXGIFactory6* factory = nullptr;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    PrintHr("CreateDXGIFactory1", hr);
    if (FAILED(hr)) return 1;

    for (UINT i = 0;; ++i) {
        IDXGIAdapter1* adapter = nullptr;
        hr = factory->EnumAdapters1(i, &adapter);
        if (hr == DXGI_ERROR_NOT_FOUND) break;
        if (FAILED(hr)) {
            std::printf("EnumAdapters1(%u) failed: 0x%08lX\n", i, static_cast<unsigned long>(hr));
            continue;
        }

        DXGI_ADAPTER_DESC1 desc = {};
        if (SUCCEEDED(adapter->GetDesc1(&desc))) {
            PrintAdapterDesc(desc);
        }

        const D3D_FEATURE_LEVEL levels[] = {
            D3D_FEATURE_LEVEL_12_2,
            D3D_FEATURE_LEVEL_12_1,
            D3D_FEATURE_LEVEL_12_0,
            D3D_FEATURE_LEVEL_11_1,
            D3D_FEATURE_LEVEL_11_0,
        };

        ID3D12Device* device = nullptr;
        D3D_FEATURE_LEVEL createdLevel = static_cast<D3D_FEATURE_LEVEL>(0);
        for (auto fl : levels) {
            ID3D12Device* tryDev = nullptr;
            HRESULT hrCreate = D3D12CreateDevice(adapter, fl, IID_PPV_ARGS(&tryDev));
            std::printf("  D3D12CreateDevice(FeatureLevel=%s): %s (0x%08lX)\n",
                FeatureLevelToString(fl), HrName(hrCreate), static_cast<unsigned long>(hrCreate));
            if (SUCCEEDED(hrCreate)) {
                device = tryDev;
                createdLevel = fl;
                break;
            }
        }

        if (!device) {
            std::printf("  No D3D12 device created for this adapter.\n\n");
            adapter->Release();
            continue;
        }

        std::printf("  Device created at FeatureLevel=%s\n", FeatureLevelToString(createdLevel));
        DumpForDevice(device);

        device->Release();
        adapter->Release();
        std::printf("\n");
    }

    factory->Release();
    std::printf("Done.\n");
    return 0;
}
