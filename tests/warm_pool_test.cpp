// The pipeline warm-up's helper processes, end to end: sludgemu.exe next to the tests is started as
// helpers (`--warm-pipelines`) over a list of compute pipelines whose programs sit in a scratch shader
// cache, and each pipeline's outcome comes back: made, program missing, root signature refused, pipeline
// refused. Batches smaller than the list make helpers end and new ones start; a helper silent too long
// is stopped. Skipped without sludgemu.exe or a D3D12 device.

#include <stdlib.h>
#include <string.h>
#include <windows.h>

#include <d3d12.h>
#include <dxgi1_6.h>
#include <ole2.h> // dxcapi.h needs COM types the lean Windows headers leave out
#include <dxcapi.h>

#include "dxil_test_gpu.h"
#include "gpu/shader_cache.h"
#include "gpu/warm_pool.h"
#include "test.h"

#define ENTRIES 7

struct Outcomes {
    u32 calls;
    u32 seen[ENTRIES];
    WarmStatus status[ENTRIES];
};

static void on_done(void* context, u32 entry, WarmStatus status, u32) {
    Outcomes* o = (Outcomes*)context;
    o->calls++;
    if (entry < ENTRIES) {
        o->seen[entry]++;
        o->status[entry] = status;
    }
}

static IDxcBlob* compile_cs(const char* source) {
    DxcCreateInstanceProc create = dxc_entry(L"dxcompiler.dll");
    IDxcCompiler3* compiler = nullptr;
    if (!create || FAILED(create(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler))))
        return nullptr;
    DxcBuffer buffer = {source, strlen(source), DXC_CP_UTF8};
    const wchar_t* args[] = {L"-E", L"main", L"-T", L"cs_6_0"};
    IDxcResult* result = nullptr;
    HRESULT status = E_FAIL;
    if (SUCCEEDED(compiler->Compile(&buffer, args, ARRAY_COUNT(args), nullptr, IID_PPV_ARGS(&result))))
        result->GetStatus(&status);
    IDxcBlob* object = nullptr;
    if (SUCCEEDED(status))
        result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&object), nullptr);
    if (result)
        result->Release();
    compiler->Release();
    return object;
}

// A serialized root signature: one root UAV at u0 (`uav`), or none.
static ID3DBlob* serialize_signature(bool uav) {
    D3D12_ROOT_PARAMETER1 param = {};
    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC d = {};
    d.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    d.Desc_1_1.NumParameters = uav ? 1 : 0;
    d.Desc_1_1.pParameters = &param;
    ID3DBlob* blob = nullptr;
    ID3DBlob* error = nullptr;
    D3D12SerializeVersionedRootSignature(&d, &blob, &error);
    if (error)
        error->Release();
    return blob;
}

// The adapter sludgemu picks: the first high performance hardware one (with the features it needs,
// which any machine running these tests' GPU parts has).
static bool high_performance_adapter(LUID* out) {
    IDXGIFactory6* factory = nullptr;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))))
        return false;
    bool found = false;
    IDXGIAdapter1* adapter = nullptr;
    for (UINT i = 0;
         !found && factory->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                                       IID_PPV_ARGS(&adapter)) != DXGI_ERROR_NOT_FOUND;
         i++) {
        DXGI_ADAPTER_DESC1 desc;
        adapter->GetDesc1(&desc);
        if (!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
            *out = desc.AdapterLuid;
            found = true;
            // The driver version the warm-up's driver fingerprint takes (gpu_driver_fingerprint).
            LARGE_INTEGER umd = {};
            CHECK(SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd)));
            printf("warm pool: adapter %04x:%04x, driver %u.%u.%u.%u\n", desc.VendorId, desc.DeviceId,
                   (u32)(umd.QuadPart >> 48), (u32)(umd.QuadPart >> 32) & 0xFFFF,
                   (u32)(umd.QuadPart >> 16) & 0xFFFF, (u32)umd.QuadPart & 0xFFFF);
        }
        adapter->Release();
    }
    factory->Release();
    return found;
}

static void remove_tree(const wchar_t* dir) {
    wchar_t pattern[MAX_PATH], path[MAX_PATH];
    _snwprintf(pattern, MAX_PATH, L"%s\\*", dir);
    WIN32_FIND_DATAW fd;
    HANDLE find = FindFirstFileW(pattern, &fd);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L".."))
                continue;
            _snwprintf(path, MAX_PATH, L"%s\\%s", dir, fd.cFileName);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                remove_tree(path);
            else
                DeleteFileW(path);
        } while (FindNextFileW(find, &fd));
        FindClose(find);
    }
    RemoveDirectoryW(dir);
}

void test_warm_pool() {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    wchar_t* slash = wcsrchr(exe, L'\\');
    if (!slash)
        return;
    wcscpy(slash + 1, L"sludgemu.exe");
    LUID adapter;
    if (GetFileAttributesW(exe) == INVALID_FILE_ATTRIBUTES || !high_performance_adapter(&adapter)) {
        printf("warm pool: skipped (no sludgemu.exe next to the tests, or no GPU)\n");
        return;
    }
    IDxcBlob* program = compile_cs("RWByteAddressBuffer o : register(u0);\n"
                                   "[numthreads(64, 1, 1)] void main(uint i : SV_DispatchThreadID) {\n"
                                   "    o.Store(i * 4, i * 3 + 1);\n"
                                   "}\n");
    ID3DBlob* with_uav = serialize_signature(true);
    ID3DBlob* empty = serialize_signature(false);
    CHECK(program && with_uav && empty);
    if (!program || !with_uav || !empty)
        return;

    wchar_t temp[MAX_PATH], root[MAX_PATH], list[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    _snwprintf(root, MAX_PATH, L"%ssludgemu_warm_test_%lu", temp, GetCurrentProcessId());
    remove_tree(root);
    const u64 generation = 0x77AA77AA77AA77AAull, key = 0x1234ABCDull;
    const u32 code_size = 256;
    CHECK(shader_cache_open(root, generation));
    ShaderBinary binary = {};
    binary.dxil = program->GetBufferPointer();
    binary.dxil_size = program->GetBufferSize();
    CHECK(shader_cache_store(key, code_size, binary));
    _snwprintf(list, MAX_PATH, L"%swarm.list", shader_cache_folder());
    u8 garbage[64];
    memset(garbage, 0x3C, sizeof(garbage));
    WarmListEntry good = {key, code_size, with_uav->GetBufferPointer(), (u32)with_uav->GetBufferSize()};
    WarmListEntry entries[ENTRIES] = {
        good,
        {0xDEADull, code_size, with_uav->GetBufferPointer(), (u32)with_uav->GetBufferSize()}, // no program
        {key, code_size, garbage, sizeof(garbage)},                                           // bad signature
        good,
        {key, code_size, empty->GetBufferPointer(), (u32)empty->GetBufferSize()}, // u0 missing: refused
        good,
        {key, code_size + 1, with_uav->GetBufferPointer(), (u32)with_uav->GetBufferSize()}, // another program
    };
    CHECK(warm_list_write(list, shader_cache_root(), generation, adapter, entries, ENTRIES));
    shader_cache_close();

    // Two helpers of three pipelines each: three helpers in all.
    Outcomes o = {};
    WarmPool pool = {};
    pool.exe = exe;
    pool.list = list;
    pool.count = ENTRIES;
    pool.processes = 2;
    pool.batch = 3;
    pool.silence_ms = 60000;
    pool.done = on_done;
    pool.context = &o;
    CHECK(warm_pool_run(pool));
    CHECK(o.calls == ENTRIES);
    bool once = true;
    for (u32 i = 0; i < ENTRIES; i++)
        once &= o.seen[i] == 1;
    CHECK(once);
    CHECK(o.status[0] == WARM_MADE && o.status[3] == WARM_MADE && o.status[5] == WARM_MADE);
    CHECK(o.status[1] == WARM_NO_PROGRAM && o.status[6] == WARM_NO_PROGRAM);
    CHECK(o.status[2] == WARM_BAD_SIGNATURE);
    CHECK(o.status[4] == WARM_FAILED);

    // A helper silent past the limit (here: still starting) is stopped; no outcome is made up for it.
    Outcomes silent = {};
    pool.silence_ms = 1;
    pool.processes = 1;
    pool.context = &silent;
    CHECK(!warm_pool_run(pool));
    CHECK(silent.calls == 0);

    program->Release();
    with_uav->Release();
    empty->Release();
    remove_tree(root);
    printf("warm pool: helper processes made 3 pipelines and reported the 4 they couldn't make\n");
}
