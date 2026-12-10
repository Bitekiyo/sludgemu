// The console's acceleration structure builder (XboxBvhBuilder.dll). Titles ship it, but it writes
// the console GPU's own BVH format, which desktop GPUs can't trace, so the class is replaced: the desktop
// driver's DXR sizes and builds the structures, each in desktop memory of its own (gpu/rt_structures.h)
// for the title address the title builds it at. Title shaders' ray queries are lifted onto desktop ones
// (shader/translate_rt.h), which find the desktop structures by title address through the address
// directory.
//
// Sizes reported to the title are the desktop driver's. Postbuild information reports a structure's
// largest size: compacted copies get as much title memory as the structure, and are clones on desktop.
//
// The console builder takes geometry DXR doesn't: index buffers of R16_TYPELESS hold clustered triangles,
// vertex buffers of R32G32_FLOAT quantized positions after a header, and bit 15 of a vertex stride flips
// clustered triangles (the stride is its low 15 bits). The index and vertex passes decode them
// (gpu/shaders/rt_indices.hlsl, rt_vertices.hlsl) into what the desktop build reads.

#include <stdlib.h>
#include <string.h>

#include "common/log.h"
#include "gpu/rt_structures.h"
#include "hle/d3d12/command_list.h"
#include "hle/d3d12/d3d12_objects.h"
#include "hle/hle.h"

// Build flags desktop DXR knows; the console adds one for dehydrated (serialized) structures.
#define DESKTOP_BUILD_FLAGS          0x3Fu
#define CONSOLE_BUILD_FLAG_DEHYDRATE 0x40000000u

#define INSTANCE_DESC_BYTES 64u

// The console builder's own geometry (see the top of the file).
#define CONSOLE_INDEX_CLUSTERS   DXGI_FORMAT_R16_TYPELESS
#define CONSOLE_VERTEX_QUANTIZED DXGI_FORMAT_R32G32_FLOAT
#define CONSOLE_STRIDE_MASK      0x7FFFu
#define CONSOLE_STRIDE_FLIP      0x8000u
#define QUANTIZED_HEADER_BYTES   32u
// Clustered index buffers: a 12-byte header, then at most a 16-byte cluster per triangle (each has one at
// least), a dword per triangle and three 16-bit indices per triangle at most.
#define CLUSTERED_BYTES(triangles) (12 + 26ull * (triangles))

// The title allocates the object (24 bytes) and runs our constructor on it; only we read it.
struct BvhBuilder {
    ID3D12Device13* device; // nullptr if the GPU has no DXR
    bool morton_64;         // a build quality hint for the console builder
};
static_assert(sizeof(BvhBuilder) <= 24, "XboxBvhBuilder objects are 24 bytes");

static BvhBuilder* bvh_construct(BvhBuilder* self, ConsoleDevice* device, bool) {
    self->device = nullptr;
    self->morton_64 = false;
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 o5 = {};
    if (device &&
        SUCCEEDED(device->desktop->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &o5, sizeof(o5))) &&
        o5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_1)
        self->device = device->desktop;
    else
        LOG_W("d3d12", "the GPU has no DXR 1.1; acceleration structures get placeholder sizes and rays miss");
    return self;
}

static void bvh_destruct(BvhBuilder*) {}

static void bvh_set_64bit_morton_codes(BvhBuilder* self, bool enable) {
    self->morton_64 = enable;
}

// Bytes a vertex of `format` takes (formats DXR takes for positions).
static u32 vertex_bytes(DXGI_FORMAT format) {
    switch (format) {
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
        return 8;
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
        return 4;
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_UNORM:
        return 2;
    default:
        return 12;
    }
}

// Title memory a build reads, as the desktop address of `bytes` at `address`; false (logged once) if it
// isn't GPU-visible.
static bool input_address(u64* address, u64 bytes) {
    if (!*address || !bytes)
        return true;
    u64 desktop;
    if (!console_translate_gpu_address(*address, bytes, GPU_READ, &desktop)) {
        LOG_W_ONCE("d3d12",
                   "acceleration structure build input at 0x%llx (%llu bytes) is not GPU-visible; the "
                   "structure is not built",
                   (unsigned long long)*address, (unsigned long long)bytes);
        return false;
    }
    *address = desktop;
    return true;
}

// Geometry `i` of console bottom-level build inputs.
static const D3D12_RAYTRACING_GEOMETRY_DESC&
console_geometry(const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS& inputs, u32 i) {
    return inputs.DescsLayout == D3D12_ELEMENTS_LAYOUT_ARRAY ? inputs.pGeometryDescs[i]
                                                             : *inputs.ppGeometryDescs[i];
}

// Desktop inputs of console build inputs, geometries in one array: clustered indices stand as the 32-bit
// ones the index pass makes of them, strides lose the console's flag bit; with `translate`, the geometries'
// title addresses made desktop ones (top-level inputs keep theirs: the instance pass reads them), quantized
// vertex buffers' covering their header. `out`'s geometries are malloc'd (free them). False if an address
// can't be translated or without memory.
static bool desktop_inputs(const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS* inputs, bool translate,
                           D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS* out,
                           D3D12_RAYTRACING_GEOMETRY_DESC** geometries) {
    *out = *inputs;
    *geometries = nullptr;
    out->Flags = (D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS)(inputs->Flags & DESKTOP_BUILD_FLAGS);
    if (inputs->Type != D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL || !inputs->NumDescs)
        return true;
    D3D12_RAYTRACING_GEOMETRY_DESC* g =
        (D3D12_RAYTRACING_GEOMETRY_DESC*)malloc(inputs->NumDescs * sizeof(*g));
    if (!g)
        return false;
    bool ok = true;
    for (u32 i = 0; i < inputs->NumDescs && ok; i++) {
        D3D12_RAYTRACING_GEOMETRY_DESC& d = g[i];
        d = console_geometry(*inputs, i);
        if (d.Type == D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES) {
            D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC& t = d.Triangles;
            bool clusters = t.IndexFormat == CONSOLE_INDEX_CLUSTERS;
            if (clusters)
                t.IndexFormat = DXGI_FORMAT_R32_UINT;
            t.VertexBuffer.StrideInBytes &= CONSOLE_STRIDE_MASK;
            if (!translate)
                continue;
            u64 header = t.VertexFormat == CONSOLE_VERTEX_QUANTIZED ? QUANTIZED_HEADER_BYTES : 0;
            u64 vertices = t.VertexCount ? header + (u64)(t.VertexCount - 1) * t.VertexBuffer.StrideInBytes +
                                               vertex_bytes(t.VertexFormat)
                                         : 0;
            u64 indices = t.IndexFormat == DXGI_FORMAT_UNKNOWN ? 0
                          : clusters ? CLUSTERED_BYTES(t.IndexCount / 3)
                                     : (u64)t.IndexCount * (t.IndexFormat == DXGI_FORMAT_R16_UINT ? 2 : 4);
            if (vertices && t.VertexBuffer.StartAddress)
                t.VertexBuffer.StartAddress -= header;
            ok = input_address(&t.VertexBuffer.StartAddress, vertices) &&
                 input_address(&t.IndexBuffer, indices) && input_address(&t.Transform3x4, 48);
            if (vertices && t.VertexBuffer.StartAddress)
                t.VertexBuffer.StartAddress += header;
        } else if (translate) {
            D3D12_RAYTRACING_GEOMETRY_AABBS_DESC& a = d.AABBs;
            u64 bytes = a.AABBCount
                            ? (u64)(a.AABBCount - 1) * a.AABBs.StrideInBytes + sizeof(D3D12_RAYTRACING_AABB)
                            : 0;
            ok = input_address(&a.AABBs.StartAddress, bytes);
        }
    }
    if (!ok) {
        free(g);
        return false;
    }
    out->DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    out->pGeometryDescs = g;
    *geometries = g;
    return true;
}

// Sizes of the structure `inputs` describe, as the desktop driver builds it.
static void prebuild_info(const BvhBuilder* self,
                          const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS* inputs,
                          D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO* info) {
    if (inputs->Flags & CONSOLE_BUILD_FLAG_DEHYDRATE)
        LOG_W_ONCE("d3d12", "dehydrated acceleration structures are sized as ordinary ones");
    if (!self->device) {
        // Something the title can allocate; nothing will be built in it.
        *info = {D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT,
                 D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT,
                 D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT};
        return;
    }
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS d;
    D3D12_RAYTRACING_GEOMETRY_DESC* geometries;
    if (!desktop_inputs(inputs, false, &d, &geometries)) {
        *info = {};
        return;
    }
    self->device->GetRaytracingAccelerationStructurePrebuildInfo(&d, info);
    free(geometries);
}

static void bvh_get_prebuild_info(BvhBuilder* self,
                                  const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS* inputs,
                                  const void* extra_options,
                                  D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO* info) {
    (void)extra_options; // console builder tuning
    if (!inputs || !info)
        return;
    prebuild_info(self, inputs, info);
}

// Writes a 64-bit value to title GPU memory from the list, in order with its other work, as the list's
// own immediate writes do (command_list_work.cpp write_values): routed like any GPU access and translated
// for writing, then also written to title memory through a window, which the title's CPU reads.
static void write_u64(ConsoleCommandList* list, u64 address, u64 value) {
    list_end_indirect_batch(list); // a write like the list's own (see list_execute_indirect)
    u64 desktop, coherent = 0;
    if (!console_translate_gpu_address(address, sizeof(u64), GPU_WRITE, &desktop)) {
        LOG_W_ONCE("d3d12", "acceleration structure postbuild info at 0x%llx is not GPU-visible; dropped",
                   address);
        return;
    }
    bool windowed = console_translate_coherent(address, sizeof(u64), &coherent);
    D3D12_WRITEBUFFERIMMEDIATE_PARAMETER params[4] = {{desktop, (u32)value},
                                                      {desktop + 4, (u32)(value >> 32)},
                                                      {coherent, (u32)value},
                                                      {coherent + 4, (u32)(value >> 32)}};
    list->desktop->WriteBufferImmediate(windowed && coherent != desktop ? 4 : 2, params, nullptr);
}

// The postbuild information a build would report. Without a build, the structure's size is its
// largest: compaction can't shrink it, and serializing it takes its whole size.
static void write_postbuild_info(ConsoleCommandList* list,
                                 const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC& d,
                                 u64 size) {
    switch (d.InfoType) {
    case D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE:
    case D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_CURRENT_SIZE:
    case D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_TOOLS_VISUALIZATION:
        write_u64(list, d.DestBuffer, size);
        break;
    case D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_SERIALIZATION:
        write_u64(list, d.DestBuffer, size);
        write_u64(list, d.DestBuffer + 8, 0); // bottom-level structure pointers
        break;
    default:
        LOG_W_ONCE("d3d12", "acceleration structure postbuild info type %d not supported", d.InfoType);
        break;
    }
}

struct ConsoleBatchedBuildDesc {
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC desc;
    u32 postbuild_count;
    const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC* postbuild;
    u64 extra_options_size;
    const void* extra_options;
};
static_assert(sizeof(ConsoleBatchedBuildDesc) == 80, "console batched build description layout");

// The desktop structures a recording builds or copies into become traceable when it is submitted.
static void note_structure(ConsoleCommandList* list, u64 address, u64 location, bool top) {
    if (list->built_structure_count == list->built_structure_capacity) {
        u32 capacity = list->built_structure_capacity ? list->built_structure_capacity * 2 : 16;
        void* grown = realloc(list->built_structures, capacity * sizeof(*list->built_structures));
        if (!grown) {
            LOG_E("d3d12", "out of memory noting an acceleration structure build; its rays miss");
            return;
        }
        list->built_structures = (ConsoleCommandList::BuiltStructure*)grown;
        list->built_structure_capacity = capacity;
    }
    list->built_structures[list->built_structure_count++] = {address, location, top};
}

static void global_barrier(ConsoleCommandList* list, D3D12_BARRIER_SYNC sync_before,
                           D3D12_BARRIER_SYNC sync_after, D3D12_BARRIER_ACCESS access_before,
                           D3D12_BARRIER_ACCESS access_after) {
    D3D12_GLOBAL_BARRIER g = {sync_before, sync_after, access_before, access_after};
    D3D12_BARRIER_GROUP group = {D3D12_BARRIER_TYPE_GLOBAL, 1};
    group.pGlobalBarriers = &g;
    list->desktop->Barrier(1, &group);
}

// Title work before a build or copy wrote what it reads (title barriers order title work, which desktop work
// of ours isn't part of), and earlier builds the structures it reads or writes.
static void barrier_before(ConsoleCommandList* list) {
    global_barrier(list, D3D12_BARRIER_SYNC_ALL,
                   D3D12_BARRIER_SYNC_COMPUTE_SHADING |
                       D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE |
                       D3D12_BARRIER_SYNC_COPY_RAYTRACING_ACCELERATION_STRUCTURE,
                   D3D12_BARRIER_ACCESS_UNORDERED_ACCESS | D3D12_BARRIER_ACCESS_COPY_DEST |
                       D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_WRITE,
                   D3D12_BARRIER_ACCESS_SHADER_RESOURCE | D3D12_BARRIER_ACCESS_UNORDERED_ACCESS |
                       D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_READ |
                       D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_WRITE);
}

// Later work (title shaders tracing rays, builds reading these structures) sees what the builds wrote.
static void barrier_after(ConsoleCommandList* list) {
    global_barrier(list,
                   D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE |
                       D3D12_BARRIER_SYNC_COPY_RAYTRACING_ACCELERATION_STRUCTURE,
                   D3D12_BARRIER_SYNC_ALL_SHADING |
                       D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE |
                       D3D12_BARRIER_SYNC_COPY_RAYTRACING_ACCELERATION_STRUCTURE,
                   D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_WRITE,
                   D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_READ |
                       D3D12_BARRIER_ACCESS_RAYTRACING_ACCELERATION_STRUCTURE_WRITE);
}

// `bytes` of the allocator's unordered access memory at `alignment` (a power of two): a desktop address.
static bool scratch(ConsoleCommandList* list, u64 bytes, u64 alignment, u64* address) {
    ID3D12Resource* buffer;
    u64 offset;
    if (!console_allocator_scratch(list->allocator, bytes + alignment, &buffer, &offset))
        return false;
    *address = (buffer->GetGPUVirtualAddress() + offset + alignment - 1) & ~(alignment - 1);
    return true;
}

// A build made ready for the desktop: its inputs translated, its destination and scratch memory ours.
struct PreparedBuild {
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC desc;
    D3D12_RAYTRACING_GEOMETRY_DESC* geometries; // malloc'd
    u64 address;                                // the title structure
    bool top;
};

// Prepares the build of title structure `b.DestAccelerationStructureData`; for a top-level one, records
// the copy of its instance descriptions (setting `*pass_ran`). False (logged once) if it can't be built.
static bool prepare_build(BvhBuilder* self, ConsoleCommandList* list,
                          const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC& b, bool rehydrate,
                          PreparedBuild* out, bool* pass_ran) {
    const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS& in = b.Inputs;
    bool top = in.Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
    if (top && in.NumDescs && in.DescsLayout != D3D12_ELEMENTS_LAYOUT_ARRAY) {
        LOG_W_ONCE("d3d12",
                   "top-level acceleration structures from arrays of instance pointers are not built");
        return false;
    }
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC& d = out->desc;
    memset(&d, 0, sizeof(d));
    if (!desktop_inputs(&in, true, &d.Inputs, &out->geometries))
        return false;
    // Index buffers go through the index pass: what the build reads stays inside the vertex buffers.
    for (u32 g = 0; !top && g < d.Inputs.NumDescs; g++) {
        D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC& t = out->geometries[g].Triangles;
        if (out->geometries[g].Type != D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES || !t.IndexBuffer ||
            t.IndexFormat == DXGI_FORMAT_UNKNOWN)
            continue;
        if (!t.VertexCount) { // no vertex for any index to name: an empty geometry
            t.IndexBuffer = 0;
            t.IndexFormat = DXGI_FORMAT_UNKNOWN;
            t.IndexCount = 0;
            continue;
        }
        const D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC& c = console_geometry(in, g).Triangles;
        RtIndexKind kind = c.IndexFormat == CONSOLE_INDEX_CLUSTERS ? RT_INDEX_CLUSTERS
                           : t.IndexFormat == DXGI_FORMAT_R32_UINT ? RT_INDEX_32
                                                                   : RT_INDEX_16;
        bool flip = kind == RT_INDEX_CLUSTERS && (c.VertexBuffer.StrideInBytes & CONSOLE_STRIDE_FLIP);
        u32 triangles = t.IndexCount / 3;
        u64 copy;
        if (!scratch(list, triangles ? triangles * 12ull : 12, 16, &copy) ||
            !rt_indices_record(list->desktop, t.IndexBuffer, kind, flip, triangles, t.VertexCount, copy)) {
            free(out->geometries);
            return false;
        }
        t.IndexBuffer = copy;
        t.IndexFormat = DXGI_FORMAT_R32_UINT;
        t.IndexCount = triangles * 3;
        *pass_ran = true;
    }
    // So do vertices, as packed float3: whatever the title's stride and format, the build reads what the pass
    // wrote, and positions no scene has make their triangles inactive (shaders/rt_vertices.hlsl).
    for (u32 g = 0; !top && g < d.Inputs.NumDescs; g++) {
        D3D12_RAYTRACING_GEOMETRY_TRIANGLES_DESC& t = out->geometries[g].Triangles;
        if (out->geometries[g].Type != D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES || !t.VertexCount)
            continue;
        RtVertexKind kind;
        u64 src = t.VertexBuffer.StartAddress;
        switch (t.VertexFormat) {
        case DXGI_FORMAT_R32G32B32_FLOAT:
            kind = RT_VERTEX_FLOAT3;
            break;
        case CONSOLE_VERTEX_QUANTIZED:
            kind = RT_VERTEX_QUANTIZED;
            src -= QUANTIZED_HEADER_BYTES;
            break;
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
            kind = RT_VERTEX_HALF4;
            break;
        case DXGI_FORMAT_R16G16_FLOAT:
            kind = RT_VERTEX_HALF2;
            break;
        case DXGI_FORMAT_R16G16B16A16_SNORM:
            kind = RT_VERTEX_SNORM4;
            break;
        case DXGI_FORMAT_R16G16_SNORM:
            kind = RT_VERTEX_SNORM2;
            break;
        default:
            LOG_W_ONCE("d3d12",
                       "acceleration structure vertex format %d is not supported; such geometries are left "
                       "out of builds",
                       t.VertexFormat);
            t.VertexCount = 0;
            t.IndexCount = 0;
            t.IndexBuffer = 0;
            t.IndexFormat = DXGI_FORMAT_UNKNOWN;
            continue;
        }
        u64 copy;
        if (!scratch(list, t.VertexCount * 12ull, 16, &copy) ||
            !rt_vertices_record(list->desktop, src, (u32)t.VertexBuffer.StrideInBytes, kind, t.VertexCount,
                                copy)) {
            free(out->geometries);
            return false;
        }
        t.VertexBuffer.StartAddress = copy;
        t.VertexBuffer.StrideInBytes = 12;
        t.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
        *pass_ran = true;
    }
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info;
    self->device->GetRaytracingAccelerationStructurePrebuildInfo(&d.Inputs, &info);
    // An update reads the structure it updates: the desktop one of its source (the destination itself where
    // there is none), as large as the build needs. Otherwise it is built afresh.
    bool update = (d.Inputs.Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE) != 0;
    u64 source_address = b.SourceAccelerationStructureData ? b.SourceAccelerationStructureData
                                                           : b.DestAccelerationStructureData;
    u64 source = 0, capacity = 0, source_bytes = 0;
    bool source_top = false;
    if (update && (!rt_structure_find(source_address, &source, &capacity, &source_bytes, &source_top) ||
                   source_top != top || capacity < info.ResultDataMaxSizeInBytes))
        update = false;
    // The title memory the structure covers: what the title was told it takes (bvh_get_prebuild_info), from
    // its own inputs (the desktop build of the copied inputs may take more). A rehydrated structure is where
    // the title loaded the console's dehydrated one, of a size only the console builder knows (smaller): only
    // its start is certain.
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO told = {};
    if (rehydrate)
        told.ResultDataMaxSizeInBytes = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT;
    else
        prebuild_info(self, &in, &told);
    u64 location;
    if (!rt_structure_target(b.DestAccelerationStructureData, told.ResultDataMaxSizeInBytes,
                             info.ResultDataMaxSizeInBytes, top, &location)) {
        free(out->geometries);
        return false;
    }
    // The target may have taken the source's place (an update into memory over it).
    u64 still = 0;
    if (update && source_address != b.DestAccelerationStructureData &&
        (!rt_structure_find(source_address, &still, &capacity, &source_bytes, &source_top) ||
         still != source))
        update = false;
    if (!update)
        d.Inputs.Flags =
            (D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS)(d.Inputs.Flags &
                                                                  ~D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE);
    d.DestAccelerationStructureData = location;
    d.SourceAccelerationStructureData = update ? source : 0;
    u64 scratch_bytes = update ? info.UpdateScratchDataSizeInBytes : info.ScratchDataSizeInBytes;
    if (!scratch(list, scratch_bytes ? scratch_bytes : 1,
                 D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT,
                 &d.ScratchAccelerationStructureData)) {
        free(out->geometries);
        return false;
    }
    if (top && in.NumDescs) {
        u64 bytes = (u64)in.NumDescs * INSTANCE_DESC_BYTES;
        u64 src = in.InstanceDescs, copy;
        if (!input_address(&src, bytes) ||
            !scratch(list, bytes, D3D12_RAYTRACING_INSTANCE_DESCS_BYTE_ALIGNMENT, &copy) ||
            !rt_instances_record(list->desktop, src, copy, in.NumDescs)) {
            // Built without instances rather than left unbuilt: its memory holds a structure either way.
            d.Inputs.NumDescs = 0;
            d.Inputs.InstanceDescs = 0;
        } else {
            d.Inputs.InstanceDescs = copy;
            *pass_ran = true;
        }
    }
    out->address = b.DestAccelerationStructureData;
    out->top = top;
    return true;
}

// Records the builds of `count` descriptions (`stride` bytes apart from `descs`) on the list, in one batch.
static void record_builds(BvhBuilder* self, ConsoleCommandList* list, u32 count, const u8* descs,
                          usize stride, bool rehydrate) {
    if (!self->device || !list->recording || list->type == D3D12_COMMAND_LIST_TYPE_COPY || !count)
        return;
    PreparedBuild* builds = (PreparedBuild*)malloc(count * sizeof(PreparedBuild));
    if (!builds) {
        LOG_E("d3d12", "out of memory recording acceleration structure builds");
        return;
    }
    list_end_indirect_batch(list); // work of ours on the list (see list_restore_state)
    barrier_before(list);
    bool pass_ran = false;
    u32 ready = 0;
    for (u32 i = 0; i < count; i++) {
        const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC& b =
            *(const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC*)(descs + i * stride);
        if (prepare_build(self, list, b, rehydrate, &builds[ready], &pass_ran))
            ready++;
    }
    if (pass_ran) {
        global_barrier(list, D3D12_BARRIER_SYNC_COMPUTE_SHADING,
                       D3D12_BARRIER_SYNC_BUILD_RAYTRACING_ACCELERATION_STRUCTURE,
                       D3D12_BARRIER_ACCESS_UNORDERED_ACCESS, D3D12_BARRIER_ACCESS_SHADER_RESOURCE);
        list_restore_state(list); // the pass set its own pipeline and root signature
    }
    // Bottom-level structures first, then the top-level ones, which may name them: builds between two
    // barriers run together on desktop, while the console's batched builder orders a batch's levels.
    bool any_bottom = false, any_top = false;
    for (u32 i = 0; i < ready; i++) {
        any_bottom |= !builds[i].top;
        any_top |= builds[i].top;
    }
    for (u32 n = 0; n < 2 * ready; n++) {
        u32 i = n % ready;
        if (n == ready && any_bottom && any_top)
            barrier_after(list);
        if (builds[i].top != (n >= ready))
            continue;
        list->desktop->BuildRaytracingAccelerationStructure(&builds[i].desc, 0, nullptr);
        note_structure(list, builds[i].address, builds[i].desc.DestAccelerationStructureData, builds[i].top);
        free(builds[i].geometries);
    }
    barrier_after(list);
    free(builds);
}

static void bvh_build_batched2(BvhBuilder* self, ConsoleCommandList* list, u32 count,
                               const ConsoleBatchedBuildDesc* descs) {
    if (!list || !list->recording || !descs)
        return;
    record_builds(self, list, count, (const u8*)&descs[0].desc, sizeof(ConsoleBatchedBuildDesc), false);
    for (u32 i = 0; i < count; i++) {
        const ConsoleBatchedBuildDesc& b = descs[i];
        if (!b.postbuild_count || !b.postbuild)
            continue;
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info;
        prebuild_info(self, &b.desc.Inputs, &info);
        for (u32 p = 0; p < b.postbuild_count; p++)
            write_postbuild_info(list, b.postbuild[p], info.ResultDataMaxSizeInBytes);
    }
}

static void bvh_copy(BvhBuilder* self, ConsoleCommandList* list, u64 dest, u64 source,
                     D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE mode) {
    if (!self->device || !list || !list->recording || list->type == D3D12_COMMAND_LIST_TYPE_COPY)
        return;
    if (mode != D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_CLONE &&
        mode != D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT) {
        LOG_W_ONCE("d3d12", "acceleration structure copies of mode %d are not recorded", mode);
        return;
    }
    u64 from, capacity, title_bytes, location;
    bool top;
    if (!rt_structure_find(source, &from, &capacity, &title_bytes, &top)) {
        LOG_W_ONCE("d3d12", "copy of acceleration structure 0x%llx, which was never built; not recorded",
                   (unsigned long long)source);
        return;
    }
    // The title gave the copy as much memory as the source (the postbuild sizes reported say so).
    if (!rt_structure_target(dest, title_bytes, capacity, top, &location))
        return;
    list_end_indirect_batch(list);
    barrier_before(list);
    list->desktop->CopyRaytracingAccelerationStructure(location, from, mode);
    barrier_after(list);
    note_structure(list, dest, location, top);
}

// Rehydration builds structures the title serialized offline; their descriptions carry the inputs, so they
// are built from those.
static HRESULT bvh_rehydrate_batched2(BvhBuilder* self, ConsoleCommandList* list, u32 count,
                                      const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC* descs,
                                      const u64* dehydrated) {
    (void)dehydrated;
    LOG_W_ONCE("d3d12", "acceleration structure rehydration builds the structures from their inputs");
    if (list && list->recording && descs)
        record_builds(self, list, count, (const u8*)descs, sizeof(*descs), true);
    return S_OK;
}

static const HleExport k_exports[] = {
    HLE_EXPORT_AS(bvh_construct, "??0XboxBvhBuilder@@QEAA@PEAUID3D12Device11@@_N@Z"),
    HLE_EXPORT_AS(bvh_destruct, "??1XboxBvhBuilder@@QEAA@XZ"),
    HLE_EXPORT_AS(bvh_set_64bit_morton_codes, "?Set64BitMortonCodes@XboxBvhBuilder@@QEAAX_N@Z"),
    HLE_EXPORT_AS(bvh_get_prebuild_info,
                  "?GetRaytracingAccelerationStructurePrebuildInfo@XboxBvhBuilder@@QEAAXPEBUD3D12_BUILD_"
                  "RAYTRACING_ACCELERATION_STRUCTURE_INPUTS@@PEBUD3D12XBOX_XDXR_STREAM_DESC@@PEAUD3D12_"
                  "RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO@@@Z"),
    HLE_EXPORT_AS(
        bvh_build_batched2,
        "?BuildRaytracingAccelerationStructureBatched2X@XboxBvhBuilder@@QEAAXPEAUID3D12GraphicsCommandList6@@"
        "IPEBUD3D12XBOX_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_BATCHED_DESC2@@@Z"),
    HLE_EXPORT_AS(
        bvh_copy,
        "?CopyRaytracingAccelerationStructure@XboxBvhBuilder@@QEAAXPEAUID3D12GraphicsCommandList4@@_"
        "K1W4D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE@@@Z"),
    HLE_EXPORT_AS(bvh_rehydrate_batched2, "?RehydrateRaytracingAccelerationStructureBatched2X@XboxBvhBuilder@"
                                          "@QEAAJPEAUID3D12GraphicsCommandList8@@"
                                          "IPEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC@@PEB_K@Z"),
};

extern const HleModule g_hle_module_xboxbvhbuilder = {"xboxbvhbuilder.dll", k_exports,
                                                      ARRAY_COUNT(k_exports)};
