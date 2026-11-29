// The DXIL writer (shader/dxil): shaders built by hand through the module builder, wrapped in our own
// containers, checked by dxil.dll's validator (zero errors), accepted by the Agility runtime with the
// BYPASS digest and with our retail hash, and run on the GPU:
//   - compute through a root UAV (createHandleFromBinding) and through ResourceDescriptorHeap
//     (createHandleFromHeap), both storing threadId.x * 3 + 1;
//   - compute with a root constant buffer, groupshared memory, atomics, a loop with phis, a switch and
//     a wave op, against the values the CPU computes;
//   - a vertex + pixel pair whose signatures link in a graphics pipeline.
// The retail hash is also compared with the digest dxil.dll writes (on a DXC-compiled shader and on
// ours). GPU parts are skipped without a shader model 6.6 device; validation without dxil.dll.

#include <string.h>
#include <windows.h>

#include <d3d12.h>
#include <ole2.h> // dxcapi.h needs COM types the lean Windows headers leave out
#include <dxcapi.h>

#include "shader/dxil/dxil_bitstream.h"
#include "shader/dxil/dxil_container.h"
#include "shader/dxil/dxil_module.h"
#include "shader/dxil/dxil_shader.h"
#include "test.h"

#define THREADS 64

// dx.op opcodes used here (DXIL.rst).
enum : u32 {
    OP_LOAD_INPUT = 4,
    OP_STORE_OUTPUT = 5,
    OP_CBUFFER_LOAD_LEGACY = 59,
    OP_BARRIER = 80,
    OP_THREAD_ID = 93,
    OP_FLAT_THREAD_ID_IN_GROUP = 96,
    OP_WAVE_READ_LANE_FIRST = 118,
    OP_RAW_BUFFER_STORE = 140,
    OP_ANNOTATE_HANDLE = 216,
    OP_CREATE_HANDLE_FROM_BINDING = 217,
    OP_CREATE_HANDLE_FROM_HEAP = 218,
};

#define READNONE  (DXIL_ATTR_NOUNWIND | DXIL_ATTR_READNONE)
#define READONLY  (DXIL_ATTR_NOUNWIND | DXIL_ATTR_READONLY)
#define WRITES    DXIL_ATTR_NOUNWIND

// The types and declarations a test shader uses.
struct Builder {
    DxilModule* m;
    DxilType v, i1, i8, i32, f32, handle;
};

static Builder builder_begin() {
    Builder b;
    b.m = dxil_module_create();
    b.v = dxil_type_void(b.m);
    b.i1 = dxil_type_int(b.m, 1);
    b.i8 = dxil_type_int(b.m, 8);
    b.i32 = dxil_type_int(b.m, 32);
    b.f32 = dxil_type_float(b.m, 32);
    b.handle = dxil_type_named(b.m, DXIL_TYPE_HANDLE);
    return b;
}

static DxilValue declare(Builder& b, const char* name, u32 attrs, DxilType result, const DxilType* params, u32 count) {
    return dxil_function_declare(b.m, name, dxil_type_function(b.m, result, params, count), attrs);
}

// dx.op call with the opcode constant first.
static DxilValue op(Builder& b, DxilValue fn, u32 opcode, const DxilValue* args, u32 count) {
    DxilValue all[16];
    all[0] = dxil_const_i32(b.m, opcode);
    for (u32 i = 0; i < count; i++)
        all[i + 1] = args[i];
    return dxil_call(b.m, fn, all, count + 1);
}

static DxilValue c32(Builder& b, u32 v) {
    return dxil_const_i32(b.m, v);
}

// The raw UAV handle: from the root binding u0 space0, or from heap slot 0.
static DxilValue raw_uav_handle(Builder& b, const DxilResource& uav, bool from_heap) {
    DxilType props_type = dxil_type_named(b.m, DXIL_TYPE_RESPROPS);
    DxilType annotate_params[3] = {b.i32, b.handle, props_type};
    DxilValue annotate = declare(b, "dx.op.annotateHandle", READNONE, b.handle, annotate_params, 3);
    DxilValue h;
    if (from_heap) {
        DxilType params[4] = {b.i32, b.i32, b.i1, b.i1};
        DxilValue create = declare(b, "dx.op.createHandleFromHeap", READNONE, b.handle, params, 4);
        DxilValue args[3] = {c32(b, 0), dxil_const_i1(b.m, false), dxil_const_i1(b.m, false)};
        h = op(b, create, OP_CREATE_HANDLE_FROM_HEAP, args, 3);
    } else {
        DxilType params[4] = {b.i32, dxil_type_named(b.m, DXIL_TYPE_RESBIND), b.i32, b.i1};
        DxilValue create = declare(b, "dx.op.createHandleFromBinding", READNONE, b.handle, params, 4);
        DxilValue args[3] = {dxil_resource_bind(b.m, uav), c32(b, 0), dxil_const_i1(b.m, false)};
        h = op(b, create, OP_CREATE_HANDLE_FROM_BINDING, args, 3);
    }
    DxilValue args[2] = {h, dxil_resource_properties(b.m, uav)};
    return op(b, annotate, OP_ANNOTATE_HANDLE, args, 2);
}

static DxilValue thread_id_x(Builder& b) {
    DxilType params[2] = {b.i32, b.i32};
    DxilValue fn = declare(b, "dx.op.threadId.i32", READNONE, b.i32, params, 2);
    DxilValue zero = c32(b, 0);
    return op(b, fn, OP_THREAD_ID, &zero, 1);
}

// rawBufferStore of one dword at byte `offset`.
static void store_dword(Builder& b, DxilValue handle, DxilValue offset, DxilValue value) {
    DxilType params[10] = {b.i32, b.handle, b.i32, b.i32, b.i32, b.i32, b.i32, b.i32, b.i8, b.i32};
    DxilValue fn = declare(b, "dx.op.rawBufferStore.i32", WRITES, b.v, params, 10);
    DxilValue undef = dxil_const_undef(b.m, b.i32);
    DxilValue args[9] = {handle, offset, undef, value, undef, undef, undef, dxil_const_i8(b.m, 1), c32(b, 4)};
    op(b, fn, OP_RAW_BUFFER_STORE, args, 9);
}

static DxilResource raw_uav_u0() {
    DxilResource r = {};
    r.resource_class = DXIL_CLASS_UAV;
    r.kind = DXIL_KIND_RAW_BUFFER;
    r.count = 1;
    return r;
}

// Program A/B: out[tid] = tid * 3 + 1 through a root UAV or a heap UAV.
static bool build_store_cs(bool from_heap, DxilHashMode hash, DxilBytes* out) {
    Builder b = builder_begin();
    DxilValue main = dxil_function_define(b.m, "main");
    DxilResource uav = raw_uav_u0();
    DxilValue h = raw_uav_handle(b, uav, from_heap);
    DxilValue tid = thread_id_x(b);
    DxilValue value = dxil_binop(b.m, DXIL_ADD, dxil_binop(b.m, DXIL_MUL, tid, c32(b, 3)), c32(b, 1));
    store_dword(b, h, dxil_binop(b.m, DXIL_SHL, tid, c32(b, 2)), value);
    dxil_ret(b.m);

    DxilShaderDesc d = {};
    d.kind = DXIL_SHADER_COMPUTE;
    d.sm_minor = 6;
    d.numthreads[0] = THREADS;
    d.numthreads[1] = d.numthreads[2] = 1;
    if (from_heap) {
        d.flags = DXIL_FLAG_RESOURCE_HEAP;
    } else {
        d.flags = DXIL_FLAG_RAW_STRUCTURED_BUFFERS;
        d.resources = &uav;
        d.resource_count = 1;
    }
    char error[256] = "";
    bool ok = dxil_build_shader(b.m, main, d, hash, out, error, sizeof(error));
    if (!ok)
        printf("FAIL dxil writer: building the %s store shader: %s\n", from_heap ? "heap" : "root", error);
    dxil_module_destroy(b.m);
    return ok;
}

// --- vertex + pixel pair ---------------------------------------------------------------------------------

static const DxilSigElement k_vs_inputs[] = {
    {"POSITION", 0, DXIL_SEM_ARBITRARY, DXIL_COMP_F32, DXIL_INTERP_UNDEFINED, 1, 4, 0, 0, 0},
    {"SV_VertexID", 0, DXIL_SEM_VERTEX_ID, DXIL_COMP_U32, DXIL_INTERP_UNDEFINED, 1, 1, 1, 0, 0},
};
// The VS outputs and the PS inputs: the same layout on both sides, as the translator will generate.
static const DxilSigElement k_varyings[] = {
    {"SV_Position", 0, DXIL_SEM_POSITION, DXIL_COMP_F32, DXIL_INTERP_LINEAR_NOPERSPECTIVE, 1, 4, 0, 0, 0},
    {"TEXCOORD", 0, DXIL_SEM_ARBITRARY, DXIL_COMP_F32, DXIL_INTERP_LINEAR, 1, 4, 1, 0, 0},
};
static const DxilSigElement k_ps_outputs[] = {
    {"SV_Target", 0, DXIL_SEM_TARGET, DXIL_COMP_F32, DXIL_INTERP_UNDEFINED, 1, 4, 0, 0, 0},
};

static DxilValue load_input(Builder& b, DxilType type, u32 element, u32 col) {
    DxilType params[5] = {b.i32, b.i32, b.i32, b.i8, b.i32};
    DxilValue fn = declare(b, type == b.f32 ? "dx.op.loadInput.f32" : "dx.op.loadInput.i32", READNONE, type,
                           params, 5);
    DxilValue args[4] = {c32(b, element), c32(b, 0), dxil_const_i8(b.m, (u8)col), dxil_const_undef(b.m, b.i32)};
    return op(b, fn, OP_LOAD_INPUT, args, 4);
}

static void store_output(Builder& b, u32 element, u32 col, DxilValue value) {
    DxilType params[5] = {b.i32, b.i32, b.i32, b.i8, b.f32};
    DxilValue fn = declare(b, "dx.op.storeOutput.f32", WRITES, b.v, params, 5);
    DxilValue args[4] = {c32(b, element), c32(b, 0), dxil_const_i8(b.m, (u8)col), value};
    op(b, fn, OP_STORE_OUTPUT, args, 4);
}

// VS: SV_Position = POSITION, TEXCOORD = (vertex id, 0, 0, 1).
static bool build_vs(DxilHashMode hash, DxilBytes* out) {
    Builder b = builder_begin();
    DxilValue main = dxil_function_define(b.m, "main");
    DxilValue id = load_input(b, b.i32, 1, 0);
    for (u32 c = 0; c < 4; c++)
        store_output(b, 0, c, load_input(b, b.f32, 0, c));
    store_output(b, 1, 0, dxil_cast(b.m, DXIL_UITOFP, b.f32, id));
    store_output(b, 1, 1, dxil_const_f32(b.m, 0.0f));
    store_output(b, 1, 2, dxil_const_f32(b.m, 0.0f));
    store_output(b, 1, 3, dxil_const_f32(b.m, 1.0f));
    dxil_ret(b.m);
    DxilShaderDesc d = {};
    d.kind = DXIL_SHADER_VERTEX;
    d.sm_minor = 6;
    d.inputs = {k_vs_inputs, ARRAY_COUNT(k_vs_inputs)};
    d.outputs = {k_varyings, ARRAY_COUNT(k_varyings)};
    char error[256] = "";
    bool ok = dxil_build_shader(b.m, main, d, hash, out, error, sizeof(error));
    if (!ok)
        printf("FAIL dxil writer: building the vertex shader: %s\n", error);
    dxil_module_destroy(b.m);
    return ok;
}

// PS: SV_Target = TEXCOORD + SV_Position (fast math, as DXC writes HLSL float math).
static bool build_ps(DxilHashMode hash, DxilBytes* out) {
    Builder b = builder_begin();
    DxilValue main = dxil_function_define(b.m, "main");
    for (u32 c = 0; c < 4; c++) {
        DxilValue t = load_input(b, b.f32, 1, c);
        DxilValue p = load_input(b, b.f32, 0, c);
        store_output(b, 0, c, dxil_binop(b.m, DXIL_ADD, t, p, DXIL_FAST));
    }
    dxil_ret(b.m);
    DxilShaderDesc d = {};
    d.kind = DXIL_SHADER_PIXEL;
    d.sm_minor = 6;
    d.inputs = {k_varyings, ARRAY_COUNT(k_varyings)};
    d.outputs = {k_ps_outputs, ARRAY_COUNT(k_ps_outputs)};
    char error[256] = "";
    bool ok = dxil_build_shader(b.m, main, d, hash, out, error, sizeof(error));
    if (!ok)
        printf("FAIL dxil writer: building the pixel shader: %s\n", error);
    dxil_module_destroy(b.m);
    return ok;
}

// --- dxil.dll ------------------------------------------------------------------------------------------------

// A blob over memory we own, for the validator.
struct MemoryBlob : IDxcBlob {
    void* data;
    SIZE_T size;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IDxcBlob)) {
            *out = this;
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    LPVOID STDMETHODCALLTYPE GetBufferPointer() override { return data; }
    SIZE_T STDMETHODCALLTYPE GetBufferSize() override { return size; }
};

static DxcCreateInstanceProc dxc_entry(const wchar_t* dll) {
    HMODULE module = LoadLibraryW(dll);
    return module ? (DxcCreateInstanceProc)GetProcAddress(module, "DxcCreateInstance") : nullptr;
}

// Validates a container with dxil.dll; with `sign`, in place (dxil.dll then writes its digest). True
// if valid; prints the validator's messages otherwise.
static bool validate(IDxcValidator* validator, const char* what, DxilBytes& container, bool sign = false) {
    MemoryBlob blob;
    blob.data = container.data;
    blob.size = container.size;
    IDxcOperationResult* result = nullptr;
    HRESULT status = E_FAIL;
    UINT32 flags = sign ? DxcValidatorFlags_InPlaceEdit : DxcValidatorFlags_Default;
    if (SUCCEEDED(validator->Validate(&blob, flags, &result)) && result)
        result->GetStatus(&status);
    if (FAILED(status)) {
        IDxcBlobEncoding* errors = nullptr;
        if (result)
            result->GetErrorBuffer(&errors);
        printf("FAIL dxil writer: %s does not validate:\n%.*s\n", what,
               errors ? (int)errors->GetBufferSize() : 0, errors ? (const char*)errors->GetBufferPointer() : "");
        if (errors)
            errors->Release();
    }
    if (result)
        result->Release();
    return SUCCEEDED(status);
}

// The retail hash against dxil.dll: DXC output (signed by dxil.dll) must carry our digest.
static void check_retail_hash_on_dxc_output() {
    DxcCreateInstanceProc create = dxc_entry(L"dxcompiler.dll");
    IDxcCompiler3* compiler = nullptr;
    if (!create || FAILED(create(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler)))) {
        printf("skip dxil writer retail hash vs DXC: no dxcompiler.dll\n");
        return;
    }
    static const char k_source[] = "RWByteAddressBuffer o : register(u0);\n"
                                   "[numthreads(64, 1, 1)] void main(uint3 t : SV_DispatchThreadID) {\n"
                                   "    o.Store(t.x * 4, t.x * 3 + 1);\n}\n";
    DxcBuffer source = {k_source, sizeof(k_source) - 1, DXC_CP_UTF8};
    const wchar_t* args[] = {L"-E", L"main", L"-T", L"cs_6_6"};
    IDxcResult* result = nullptr;
    IDxcBlob* object = nullptr;
    if (SUCCEEDED(compiler->Compile(&source, args, ARRAY_COUNT(args), nullptr, IID_PPV_ARGS(&result))))
        result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&object), nullptr);
    CHECK(object != nullptr);
    if (object) {
        const u8* p = (const u8*)object->GetBufferPointer();
        u32 size = (u32)object->GetBufferSize();
        u8 digest[16];
        dxil_hash_retail(p + 20, size - 20, digest);
        static const u8 k_zero[16] = {};
        if (memcmp(p + 4, k_zero, 16) == 0)
            printf("skip dxil writer retail hash vs DXC: DXC did not sign (no dxil.dll)\n");
        else
            CHECK(memcmp(digest, p + 4, 16) == 0);
        object->Release();
    }
    if (result)
        result->Release();
    compiler->Release();
}

// --- GPU ------------------------------------------------------------------------------------------------------

struct Gpu {
    ID3D12Device* device;
    ID3D12CommandQueue* queue;
    ID3D12CommandAllocator* allocator;
    ID3D12GraphicsCommandList* list;
    ID3D12Fence* fence;
    u64 fence_value;
    ID3D12Resource* output;   // UAV, THREADS dwords
    ID3D12Resource* readback;
    ID3D12DescriptorHeap* heap; // slot 0: raw UAV of `output`
    bool bypass;                // the runtime accepts the BYPASS digest
};

static void release(IUnknown* object) {
    if (object)
        object->Release();
}

static ID3D12Resource* make_buffer(ID3D12Device* device, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_FLAGS flags,
                                   D3D12_RESOURCE_STATES state, u32 bytes) {
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = heap;
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = flags;
    ID3D12Resource* r = nullptr;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&r))))
        return nullptr;
    return r;
}

static bool gpu_init(Gpu& g, const char** why) {
    memset(&g, 0, sizeof(g));
    if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&g.device)))) {
        *why = "no D3D12 device";
        return false;
    }
    D3D12_FEATURE_DATA_SHADER_MODEL sm = {D3D_SHADER_MODEL_6_6};
    if (FAILED(g.device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm))) ||
        sm.HighestShaderModel < D3D_SHADER_MODEL_6_6) {
        *why = "no shader model 6.6";
        return false;
    }
    D3D12_FEATURE_DATA_BYTECODE_BYPASS_HASH_SUPPORTED bypass = {};
    g.bypass = SUCCEEDED(g.device->CheckFeatureSupport(D3D12_FEATURE_BYTECODE_BYPASS_HASH_SUPPORTED, &bypass,
                                                       sizeof(bypass))) &&
               bypass.Supported;
    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    g.output = make_buffer(g.device, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                           D3D12_RESOURCE_STATE_COMMON, THREADS * 4);
    g.readback = make_buffer(g.device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE,
                             D3D12_RESOURCE_STATE_COPY_DEST, THREADS * 4);
    D3D12_DESCRIPTOR_HEAP_DESC hd = {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 1;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (!g.output || !g.readback || FAILED(g.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&g.queue))) ||
        FAILED(g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g.allocator))) ||
        FAILED(g.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g.allocator, nullptr,
                                           IID_PPV_ARGS(&g.list))) ||
        FAILED(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.fence))) ||
        FAILED(g.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g.heap)))) {
        *why = "cannot create D3D12 objects";
        return false;
    }
    g.list->Close();
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
    uav.Format = DXGI_FORMAT_R32_TYPELESS;
    uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uav.Buffer.NumElements = THREADS;
    uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    g.device->CreateUnorderedAccessView(g.output, nullptr, &uav, g.heap->GetCPUDescriptorHandleForHeapStart());
    return true;
}

static void gpu_release(Gpu& g) {
    release(g.heap);
    release(g.readback);
    release(g.output);
    release(g.fence);
    release(g.list);
    release(g.allocator);
    release(g.queue);
    release(g.device);
}

static ID3D12RootSignature* make_root(Gpu& g, const D3D12_ROOT_PARAMETER1* params, u32 count,
                                      D3D12_ROOT_SIGNATURE_FLAGS flags) {
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rs = {};
    rs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    rs.Desc_1_1.NumParameters = count;
    rs.Desc_1_1.pParameters = params;
    rs.Desc_1_1.Flags = flags;
    ID3DBlob* blob = nullptr;
    ID3D12RootSignature* root = nullptr;
    if (SUCCEEDED(D3D12SerializeVersionedRootSignature(&rs, &blob, nullptr)))
        g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root));
    release(blob);
    return root;
}

static void barrier(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES before,
                    D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER rb = {};
    rb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    rb.Transition.pResource = r;
    rb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    rb.Transition.StateBefore = before;
    rb.Transition.StateAfter = after;
    list->ResourceBarrier(1, &rb);
}

// How a compute test binds its resources.
enum Binding { BIND_ROOT_UAV, BIND_HEAP, BIND_ROOT_UAV_AND_CONSTANTS };

// Creates the pipeline (false if the runtime refuses it), runs one group and reads the output back.
static bool run_compute(Gpu& g, const char* what, const DxilBytes& code, Binding binding, const u32* constants,
                        u32* out) {
    D3D12_ROOT_PARAMETER1 params[2] = {};
    u32 count = 0;
    D3D12_ROOT_SIGNATURE_FLAGS flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
    if (binding == BIND_HEAP) {
        flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
    } else {
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        count = 1;
        if (binding == BIND_ROOT_UAV_AND_CONSTANTS) {
            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[1].Constants.RegisterSpace = 100;
            params[1].Constants.Num32BitValues = 8;
            count = 2;
        }
    }
    ID3D12RootSignature* root = make_root(g, params, count, flags);
    if (!root) {
        printf("FAIL dxil writer: %s: cannot create the root signature\n", what);
        return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = root;
    pd.CS.pShaderBytecode = code.data;
    pd.CS.BytecodeLength = code.size;
    ID3D12PipelineState* pso = nullptr;
    HRESULT hr = g.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso));
    if (FAILED(hr)) {
        printf("FAIL dxil writer: %s: pipeline creation failed (0x%08lx)\n", what, (unsigned long)hr);
        release(root);
        return false;
    }
    g.allocator->Reset();
    g.list->Reset(g.allocator, pso);
    barrier(g.list, g.output, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    g.list->SetComputeRootSignature(root);
    if (binding == BIND_HEAP) {
        g.list->SetDescriptorHeaps(1, &g.heap);
    } else {
        g.list->SetComputeRootUnorderedAccessView(0, g.output->GetGPUVirtualAddress());
        if (binding == BIND_ROOT_UAV_AND_CONSTANTS)
            g.list->SetComputeRoot32BitConstants(1, 8, constants, 0);
    }
    g.list->Dispatch(1, 1, 1);
    barrier(g.list, g.output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.list->CopyResource(g.readback, g.output);
    barrier(g.list, g.output, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    g.list->Close();
    ID3D12CommandList* lists[] = {g.list};
    g.queue->ExecuteCommandLists(1, lists);
    g.queue->Signal(g.fence, ++g.fence_value);
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g.fence->SetEventOnCompletion(g.fence_value, done);
    WaitForSingleObject(done, 10000);
    CloseHandle(done);
    release(pso);
    release(root);
    if (g.fence->GetCompletedValue() < g.fence_value) {
        printf("FAIL dxil writer: %s: the GPU did not finish\n", what);
        return false;
    }
    u32* p = nullptr;
    D3D12_RANGE range = {0, THREADS * 4};
    if (FAILED(g.readback->Map(0, &range, (void**)&p)))
        return false;
    memcpy(out, p, THREADS * 4);
    D3D12_RANGE none = {0, 0};
    g.readback->Unmap(0, &none);
    return true;
}

static bool make_graphics_pipeline(Gpu& g, const DxilBytes& vs, const DxilBytes& ps) {
    ID3D12RootSignature* root = make_root(g, nullptr, 0, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);
    if (!root)
        return false;
    D3D12_INPUT_ELEMENT_DESC input = {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0,
                                      D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = root;
    pd.VS = {vs.data, vs.size};
    pd.PS = {ps.data, ps.size};
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = 0xFFFFFFFFu;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.InputLayout = {&input, 1};
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pd.SampleDesc.Count = 1;
    ID3D12PipelineState* pso = nullptr;
    HRESULT hr = g.device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso));
    if (FAILED(hr))
        printf("FAIL dxil writer: graphics pipeline creation failed (0x%08lx)\n", (unsigned long)hr);
    release(pso);
    release(root);
    return SUCCEEDED(hr);
}

static u32 g_validated, g_pipelines, g_runs;

// SLUDGE_DXIL_TEST_DUMP=<dir> writes every container there (for dxc -dumpbin / dxv).
static void dump(const char* name, const DxilBytes& code) {
    char dir[MAX_PATH];
    DWORD n = GetEnvironmentVariableA("SLUDGE_DXIL_TEST_DUMP", dir, sizeof(dir));
    if (n == 0 || n >= sizeof(dir))
        return;
    char path[MAX_PATH + 64];
    snprintf(path, sizeof(path), "%s\\%s.dxil", dir, name);
    FILE* f = fopen(path, "wb");
    if (f) {
        fwrite(code.data, 1, code.size, f);
        fclose(f);
    }
}

static void check_store_output(const char* what, const u32* out) {
    u32 wrong = 0;
    for (u32 i = 0; i < THREADS; i++)
        if (out[i] != i * 3 + 1 && wrong++ < 4)
            printf("FAIL dxil writer: %s: out[%u] = %u, expected %u\n", what, i, out[i], i * 3 + 1);
    CHECK(wrong == 0);
}

// --- the test ---------------------------------------------------------------------------------------------------

void test_dxil_writer() {
    // Bitstream basics: VBR and fixed fields round to whole words, blocks patch their length.
    {
        DxilBitWriter w;
        w.magic('B', 'C', 0xC0, 0xDE);
        w.enter_block(8, 3);
        u64 ops[2] = {1, 1000};
        w.record(7, ops, 2);
        w.end_block();
        CHECK(!w.failed());
        CHECK(w.out.size % 4 == 0 && w.out.size >= 12);
        u32 length = 0;
        memcpy(&length, w.out.data + 8, 4);
        CHECK(length * 4 + 12 == w.out.size);
        w.release();
    }

    // Build every shader with both digests.
    DxilBytes store_root[2], store_heap[2], vs[2], ps[2];
    bool built = true;
    for (u32 h = 0; h < 2; h++) {
        DxilHashMode hash = h ? DXIL_HASH_RETAIL : DXIL_HASH_BYPASS;
        built &= build_store_cs(false, hash, &store_root[h]);
        built &= build_store_cs(true, hash, &store_heap[h]);
        built &= build_vs(hash, &vs[h]);
        built &= build_ps(hash, &ps[h]);
    }
    CHECK(built);

    // dxil.dll: zero validation errors, and the digest it writes equals our retail hash.
    check_retail_hash_on_dxc_output();
    DxcCreateInstanceProc create_validator = dxc_entry(L"dxil.dll");
    IDxcValidator* validator = nullptr;
    if (built && create_validator && SUCCEEDED(create_validator(CLSID_DxcValidator, IID_PPV_ARGS(&validator)))) {
        DxilBytes* all[4] = {store_root, store_heap, vs, ps};
        const char* names[4] = {"root UAV compute", "heap compute", "vertex shader", "pixel shader"};
        static const char* const k_files[4] = {"store_root", "store_heap", "vs", "ps"};
        for (u32 s = 0; s < 4; s++) {
            dump(k_files[s], all[s][0]);
            bool valid = validate(validator, names[s], all[s][0]);
            CHECK(valid);
            g_validated += valid;
            DxilBytes signed_copy;
            signed_copy.append(all[s][1].data, all[s][1].size);
            if (validate(validator, names[s], signed_copy, true))
                CHECK(memcmp(signed_copy.data + 4, all[s][1].data + 4, 16) == 0);
            signed_copy.release();
        }
        validator->Release();
    } else if (built) {
        printf("skip dxil writer validation: no dxil.dll\n");
    }

    // The runtime and the GPU.
    Gpu g = {};
    const char* why = "";
    if (built && gpu_init(g, &why)) {
        u32 out[THREADS];
        for (u32 h = 0; h < 2; h++) {
            if (h == 0 && !g.bypass) {
                printf("skip dxil writer BYPASS digest: not supported by this runtime\n");
                continue;
            }
            const char* hash = h ? "retail hash" : "BYPASS";
            char what[64];
            snprintf(what, sizeof(what), "root UAV compute (%s)", hash);
            bool ran = run_compute(g, what, store_root[h], BIND_ROOT_UAV, nullptr, out);
            CHECK(ran);
            if (ran)
                check_store_output(what, out);
            g_runs += ran;
            snprintf(what, sizeof(what), "heap compute (%s)", hash);
            ran = run_compute(g, what, store_heap[h], BIND_HEAP, nullptr, out);
            CHECK(ran);
            if (ran)
                check_store_output(what, out);
            g_runs += ran;
            bool linked = make_graphics_pipeline(g, vs[h], ps[h]);
            CHECK(linked);
            g_pipelines += linked;
        }
    } else if (built) {
        printf("skip dxil writer GPU runs: %s\n", why);
    }
    gpu_release(g);
    printf("dxil writer: %u shaders validated, %u compute runs, %u graphics pipelines\n", g_validated, g_runs,
           g_pipelines);
    for (u32 h = 0; h < 2; h++) {
        store_root[h].release();
        store_heap[h].release();
        vs[h].release();
        ps[h].release();
    }
}
