// Console ID3D12DescriptorHeap.

#include <stdlib.h>
#include <string.h>

#include "common/log.h"
#include "core/memory.h"
#include "gpu/address_directory.h"
#include "gpu/gpu.h"
#include "gpu/gpu_window.h"
#include "hle/d3d12/d3d12_objects.h"
#include "hle/d3d12/d3d12_tables.h"
#include "hle/d3d12/view_records.h"
#include "hle/d3d12/views.h"
#include "hle/xmem/xmem.h"

static const GUID* const k_descriptor_heap_iids[] = {&__uuidof(ID3D12Object), &__uuidof(ID3D12DeviceChild),
                                                     &__uuidof(ID3D12Pageable),
                                                     &__uuidof(ID3D12DescriptorHeap)};

static void descriptor_heap_destroy(void* object);

static const ConsoleClass k_descriptor_heap_class = {"ID3D12DescriptorHeap", k_descriptor_heap_iids,
                                                     ARRAY_COUNT(k_descriptor_heap_iids),
                                                     descriptor_heap_destroy};

static void* const* g_descriptor_heap_table = nullptr;

// Desktop limits for shader-visible heaps: what the device reports, at least the tier 3 minimum.
// Heaps over the limit give 1/RELOCATION_SHARE of the desktop heap to relocated tables.
#define RELOCATION_SHARE 8
static u32 g_max_visible_resources = 1000000;
static u32 g_max_visible_samplers = 2048;

static u32 g_desktop_stride[D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES];

static u64 descriptor_memory_attributes(u64 size) {
    return xmem_d3d_attributes(XMEM_D3D_OBJECT_RESOURCE, XMEM_TYPE_GRAPHICS_CACHEABLE, size, MEM_PAGE_SIZE,
                               true);
}

// --- heap registry: console handle -> heap, desktop CPU descriptor -> heap ---------------------------

struct HeapEntry {
    u64 base;
    u64 end;
    ConsoleDescriptorHeap* heap;
};

// Every live heap twice: by its console memory (handles titles pass) and by its CPU-only desktop
// descriptors (which slot markers name).
static struct {
    HeapEntry* by_console; // sorted by base, non-overlapping
    HeapEntry* by_desktop;
    u32 count;
    u32 capacity;
    SRWLOCK lock;
} g_heaps = {nullptr, nullptr, 0, 0, SRWLOCK_INIT};

static u32 entries_at_or_below(const HeapEntry* entries, u64 address) {
    u32 lo = 0, hi = g_heaps.count;
    while (lo < hi) {
        u32 mid = lo + (hi - lo) / 2;
        if (entries[mid].base <= address)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

// The heap whose range in `entries` holds `address`, or nullptr. Under the lock.
static ConsoleDescriptorHeap* heap_holding(const HeapEntry* entries, u64 address) {
    u32 at = entries_at_or_below(entries, address);
    return at > 0 && address < entries[at - 1].end ? entries[at - 1].heap : nullptr;
}

static void insert_entry(HeapEntry* entries, HeapEntry entry) {
    u32 at = entries_at_or_below(entries, entry.base);
    memmove(&entries[at + 1], &entries[at], (g_heaps.count - at) * sizeof(HeapEntry));
    entries[at] = entry;
}

static void remove_entry(HeapEntry* entries, u64 base, ConsoleDescriptorHeap* heap) {
    u32 at = entries_at_or_below(entries, base);
    if (at > 0 && entries[at - 1].heap == heap)
        memmove(&entries[at - 1], &entries[at], (g_heaps.count - at) * sizeof(HeapEntry));
}

static void register_heap(ConsoleDescriptorHeap* heap) {
    AcquireSRWLockExclusive(&g_heaps.lock);
    if (g_heaps.count == g_heaps.capacity) {
        u32 capacity = g_heaps.capacity ? g_heaps.capacity * 2 : 64;
        HeapEntry* by_console = (HeapEntry*)realloc(g_heaps.by_console, capacity * sizeof(HeapEntry));
        if (by_console)
            g_heaps.by_console = by_console;
        HeapEntry* by_desktop = (HeapEntry*)realloc(g_heaps.by_desktop, capacity * sizeof(HeapEntry));
        if (by_desktop)
            g_heaps.by_desktop = by_desktop;
        if (!by_console || !by_desktop)
            FATAL("out of memory tracking descriptor heaps");
        g_heaps.capacity = capacity;
    }
    u64 base = (u64)heap->memory;
    insert_entry(g_heaps.by_console, {base, base + (u64)heap->desc.NumDescriptors * heap->stride, heap});
    insert_entry(
        g_heaps.by_desktop,
        {heap->cpu_start, heap->cpu_start + (u64)heap->desc.NumDescriptors * heap->desktop_stride, heap});
    g_heaps.count++;
    ReleaseSRWLockExclusive(&g_heaps.lock);
}

static void unregister_heap(ConsoleDescriptorHeap* heap) {
    AcquireSRWLockExclusive(&g_heaps.lock);
    if (heap_holding(g_heaps.by_console, (u64)heap->memory) == heap) {
        remove_entry(g_heaps.by_console, (u64)heap->memory, heap);
        remove_entry(g_heaps.by_desktop, heap->cpu_start, heap);
        g_heaps.count--;
    }
    ReleaseSRWLockExclusive(&g_heaps.lock);
}

bool console_descriptor_slots(u64 handle, u32 count, DescriptorSlot* out) {
    bool ok = false;
    AcquireSRWLockShared(&g_heaps.lock);
    ConsoleDescriptorHeap* heap = heap_holding(g_heaps.by_console, handle);
    if (heap) {
        u64 offset = handle - (u64)heap->memory;
        u64 index = offset / heap->stride;
        if (offset % heap->stride == 0 && index + count <= heap->desc.NumDescriptors) {
            u32 stride = g_desktop_stride[heap->desktop_type];
            u64 desktop_offset = index * stride;
            // Past a capped heap's same-index slots there is no shader-visible copy to keep: tables
            // over those slots are mirrored where they are relocated, when used.
            bool visible = heap->visible && index + count <= heap->identity_count;
            out->type = heap->desktop_type;
            out->desktop_stride = stride;
            out->cpu.ptr = heap->cpu_start + desktop_offset;
            out->visible_cpu.ptr = visible ? heap->visible_cpu_start + desktop_offset : 0;
            out->visible_gpu.ptr = visible ? heap->visible_gpu_start + desktop_offset : 0;
            out->console = heap->memory + offset;
            out->heap = heap;
            out->index = (u32)index;
            ok = true;
        }
    }
    ReleaseSRWLockShared(&g_heaps.lock);
    if (!ok)
        LOG_E("d3d12", "descriptor handle 0x%llx (+%u) is not inside a live descriptor heap", handle, count);
    return ok;
}

// --- view records ---------------------------------------------------------------------------------
//
// The views copies of slots name (see view_records.h): a table of records per desktop heap type that
// has shader-visible heaps, each record with a CPU-only desktop descriptor holding its view, in desktop
// heaps of VIEW_RECORD_CHUNK descriptors made as records are first handed out there.

struct RecordTable {
    ViewRecords records;
    D3D12_DESCRIPTOR_HEAP_TYPE type;
    u32 stride;
    ID3D12DescriptorHeap* heaps[VIEW_RECORD_MAX_CHUNKS];
    volatile u64 cpu[VIEW_RECORD_MAX_CHUNKS]; // each chunk's first descriptor, 0 until its heap is made
    SRWLOCK heap_lock;
};

static RecordTable g_records[2]; // resource views, samplers

// Null views for copies whose record is gone, by kind and dimension (see null_descriptor).
#define NULL_DIMENSIONS 16
static ID3D12DescriptorHeap* g_null_views[2];
static u64 g_null_cpu[2];

static RecordTable* record_table(D3D12_DESCRIPTOR_HEAP_TYPE type) {
    return &g_records[type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ? 1 : 0];
}

static D3D12_CPU_DESCRIPTOR_HANDLE record_descriptor(const RecordTable* t, u32 index) {
    return {t->cpu[index >> VIEW_RECORD_CHUNK_SHIFT] + (u64)(index & (VIEW_RECORD_CHUNK - 1)) * t->stride};
}

static ID3D12DescriptorHeap* create_cpu_heap(D3D12_DESCRIPTOR_HEAP_TYPE type, u32 count) {
    D3D12_DESCRIPTOR_HEAP_DESC desc = {type, count, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    ID3D12DescriptorHeap* heap = nullptr;
    HRESULT hr = gpu_device()->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap));
    if (FAILED(hr)) {
        LOG_E("d3d12", "cannot create a CPU-only descriptor heap of %u (type %d): 0x%08lx", count, type,
              (unsigned long)hr);
        return nullptr;
    }
    return heap;
}

// Makes the desktop heap of the chunk holding record `index` if it has none yet. False if it can't.
static bool record_chunk_ready(RecordTable* t, u32 index) {
    u32 chunk = index >> VIEW_RECORD_CHUNK_SHIFT;
    if (t->cpu[chunk])
        return true;
    AcquireSRWLockExclusive(&t->heap_lock);
    if (!t->cpu[chunk]) {
        ID3D12DescriptorHeap* heap = create_cpu_heap(t->type, VIEW_RECORD_CHUNK);
        if (heap) {
            t->heaps[chunk] = heap;
            t->cpu[chunk] = heap->GetCPUDescriptorHandleForHeapStart().ptr;
        }
    }
    ReleaseSRWLockExclusive(&t->heap_lock);
    return t->cpu[chunk] != 0;
}

// The null view of the kind and dimension a record marker's type word names.
static D3D12_CPU_DESCRIPTOR_HANDLE null_descriptor(D3D12_DESCRIPTOR_HEAP_TYPE type, u32 type_word) {
    u32 table = type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ? 1 : 0;
    u32 at = 0;
    if (!table) {
        u32 dimension = (type_word >> DESCRIPTOR_MARKER_DIMENSION_SHIFT) & 0xFF;
        bool unordered = ((type_word >> 8) & 0xFF) == SHADOW_VIEW_UAV;
        at = (unordered ? NULL_DIMENSIONS : 0) + (dimension < NULL_DIMENSIONS ? dimension : 0);
    }
    return {g_null_cpu[table] + (u64)at * g_desktop_stride[type]};
}

static void init_view_records() {
    static const D3D12_DESCRIPTOR_HEAP_TYPE k_types[2] = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                                                          D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER};
    for (u32 i = 0; i < 2; i++) {
        RecordTable* t = &g_records[i];
        view_records_init(&t->records);
        t->type = k_types[i];
        t->stride = g_desktop_stride[k_types[i]];
        InitializeSRWLock(&t->heap_lock);
        u32 count = i == 0 ? 2 * NULL_DIMENSIONS : 1;
        g_null_views[i] = create_cpu_heap(k_types[i], count);
        if (!g_null_views[i])
            FATAL("cannot create the null descriptors");
        g_null_cpu[i] = g_null_views[i]->GetCPUDescriptorHandleForHeapStart().ptr;
        for (u32 at = 0; at < count; at++) {
            u32 kind = at >= NULL_DIMENSIONS ? SHADOW_VIEW_UAV : SHADOW_VIEW_SRV;
            write_null_view(k_types[i], kind, at % NULL_DIMENSIONS,
                            {g_null_cpu[i] + (u64)at * g_desktop_stride[k_types[i]]});
        }
    }
}

// What a live record keeps: a reference to the console resource and one to the desktop resource. False if
// the console resource is being destroyed (the title released it while making a view of it).
static bool hold_payload(const ViewKey& key) {
    if (key.keeper && !console_try_add_ref((void*)key.keeper))
        return false;
    if (key.resource)
        ((ID3D12Resource*)key.resource)->AddRef();
    return true;
}

// `used`: GPU work may read the record's view, so the desktop resource goes once that is done. That covers
// work queues still hold back too: a list's tables are mirrored (marking their records used) under its
// queue's lock in the same call that gives it its submission number, held back or not, and gpu_retire waits
// for every number handed out.
static void drop_payload(const ViewKey& key, bool used) {
    if (key.resource) {
        if (used)
            gpu_retire((IUnknown*)key.resource);
        else
            ((ID3D12Resource*)key.resource)->Release();
    }
    if (key.keeper)
        console_release((void*)key.keeper);
}

u64 console_view_record(D3D12_DESCRIPTOR_HEAP_TYPE type, const ViewKey& key,
                        D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    RecordTable* t = record_table(type);
    u32 hash = view_key_hash(key);
    u32 index;
    u64 id = view_records_acquire(&t->records, key, hash, &index);
    if (!id && index != VIEW_RECORD_NONE) {
        if (record_chunk_ready(t, index) && hold_payload(key)) {
            // Made before the record can be found: whoever finds it copies a finished view.
            write_record_view(key, record_descriptor(t, index));
            bool fresh;
            id = view_records_insert(&t->records, index, key, hash, &fresh);
            if (!fresh)
                drop_payload(key, false);
        } else {
            view_records_unreserve(&t->records, index);
        }
    }
    if (!id) {
        LOG_E_ONCE("d3d12", "no view record for a view (heap type %d, type word 0x%x): writing null views",
                   type, key.type_word);
        gpu_device()->CopyDescriptorsSimple(1, dest, null_descriptor(type, key.type_word), type);
        return 0;
    }
    gpu_device()->CopyDescriptorsSimple(1, dest, record_descriptor(t, view_record_index(id)), type);
    return id;
}

static bool has_records(D3D12_DESCRIPTOR_HEAP_TYPE type) {
    return type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
}

static volatile u64* heap_records(ConsoleDescriptorHeap* heap) {
    if (!heap->records) {
        volatile u64* records = (volatile u64*)calloc(heap->desc.NumDescriptors, sizeof(u64));
        if (!records)
            FATAL("out of memory tracking descriptors");
        if (InterlockedCompareExchangePointer((void* volatile*)&heap->records, (void*)records, nullptr))
            free((void*)records); // another thread was first
    }
    return heap->records;
}

static void set_record(ConsoleDescriptorHeap* heap, u32 index, u64 id) {
    if (!heap->records && !id)
        return; // no record held there yet
    u64 old = (u64)InterlockedExchange64((volatile LONG64*)&heap_records(heap)[index], (LONG64)id);
    view_records_release(&record_table(heap->desktop_type)->records, old);
}

void console_descriptor_set_record(const DescriptorSlot& slot, u64 id) {
    if (has_records(slot.type))
        set_record(slot.heap, slot.index, id);
}

// A slot's marker: its type word and what it names (see DESCRIPTOR_MARKER_MAGIC); false if the slot holds
// none of ours of the heap's type.
static bool slot_marker(const ConsoleDescriptorHeap* heap, const u8* console, u32* type_word, u64* names) {
    u64 q0;
    memcpy(&q0, console, 8);
    memcpy(names, console + 8, 8);
    *type_word = (u32)(q0 >> 32);
    return (u32)q0 == DESCRIPTOR_MARKER_MAGIC && (*type_word & 0xFF) == (u32)heap->desktop_type;
}

void console_descriptor_copy_records(const DescriptorSlot& dest, const DescriptorSlot& src, u32 count) {
    if (!has_records(dest.type))
        return;
    RecordTable* t = record_table(dest.type);
    // In the order memmove copies overlapping ranges: every source is read before it is written.
    bool backwards = dest.heap == src.heap && dest.index > src.index;
    for (u32 k = 0; k < count; k++) {
        u32 i = backwards ? count - 1 - k : k;
        u64 held = src.heap->records ? src.heap->records[src.index + i] : 0;
        u32 type_word;
        u64 names;
        u64 id = 0;
        if (slot_marker(dest.heap, dest.console + (u64)i * dest.heap->stride, &type_word, &names) &&
            (type_word & DESCRIPTOR_MARKER_RECORD)) {
            // The copy takes the record the copied marker names. That is the one the source holds unless the
            // title copied another slot's marker into the source since: then the source's desktop descriptor
            // (copied with the range) isn't the view, the record's is. A record no slot references any more
            // is taken too, so it lives while this slot names it.
            id = view_records_add_ref(&t->records, names) ? names : 0;
            if (id != held || !id) {
                D3D12_CPU_DESCRIPTOR_HANDLE to = {dest.cpu.ptr + (u64)i * dest.desktop_stride};
                D3D12_CPU_DESCRIPTOR_HANDLE from =
                    id ? record_descriptor(t, view_record_index(id)) : null_descriptor(dest.type, type_word);
                gpu_device()->CopyDescriptorsSimple(1, to, from, dest.type);
            }
        }
        set_record(dest.heap, dest.index + i, id);
    }
}

void console_descriptor_tick() {
    u64 now = GetTickCount64();
    for (u32 i = 0; i < ARRAY_COUNT(g_records); i++) {
        ViewRecords* records = &g_records[i].records;
        if (!view_records_tick(records, now))
            continue;
        u32 dead[256];
        u32 n;
        do {
            n = view_records_take_dead(records, dead, ARRAY_COUNT(dead));
            for (u32 k = 0; k < n; k++)
                drop_payload(view_record_at(records, dead[k])->key, true);
            view_records_recycle(records, dead, n);
        } while (n == ARRAY_COUNT(dead));
    }
}

// --- descriptor shadow ---------------------------------------------------------------------------------

// The shadow of a resource heap with `visible_count` shader-visible slots, mapped for good (upload heap
// memory is write-combined: written, never read back). Created zeroed: no view in any slot.
static ID3D12Resource* create_shadow(u32 visible_count, u8** mapped) {
    D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC1 desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = (u64)visible_count * SHADER_SHADOW_RECORD_BYTES;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* shadow = nullptr;
    HRESULT hr = gpu_device()->CreateCommittedResource3(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                        D3D12_BARRIER_LAYOUT_UNDEFINED, nullptr, nullptr, 0,
                                                        nullptr, IID_PPV_ARGS(&shadow));
    if (SUCCEEDED(hr)) {
        hr = shadow->Map(0, nullptr, (void**)mapped);
        if (FAILED(hr)) {
            shadow->Release();
            shadow = nullptr;
        }
    }
    if (FAILED(hr)) {
        LOG_E("d3d12", "cannot create the %llu KiB descriptor shadow of a heap of %u slots (0x%08lx)",
              desc.Width >> 10, visible_count, (unsigned long)hr);
        return nullptr;
    }
    gpu_set_name(shadow, "descriptor shadow (%u slots)", visible_count);
    return shadow;
}

// Writes the record of shader-visible slot `desktop_index` (with the descriptor copied there, and an image
// view's dwords 4-7, see shadow_record).
static void write_shadow(ConsoleDescriptorHeap* heap, u32 desktop_index, const u8* console,
                         const u32* image_words) {
    if (!heap->shadow_cpu)
        return;
    u32 record[SHADER_SHADOW_RECORD_BYTES / 4];
    shadow_record(console, image_words, record);
    memcpy(heap->shadow_cpu + (u64)desktop_index * SHADER_SHADOW_RECORD_BYTES, record, sizeof(record));
}

// Writes the record of shader-visible slot `desktop_index` for a slot whose marker (type word `type_word`)
// names a view record with console descriptor `bits` (8 dwords), or nullptr for a null view of the kind
// (the record is gone): the record the view's own slot has, whichever slot the copy is in.
static void write_record_shadow(ConsoleDescriptorHeap* heap, u32 desktop_index, u32 type_word,
                                const u32* bits) {
    if (!heap->shadow_cpu)
        return;
    u8 slot[CONSOLE_DESCRIPTOR_SIZE_RESOURCE] = {};
    u64 q0 = DESCRIPTOR_MARKER_MAGIC | (u64)(bits ? type_word : type_word & ~DESCRIPTOR_MARKER_IMAGE) << 32;
    memcpy(slot, &q0, sizeof(q0));
    if (bits)
        memcpy(slot + DESCRIPTOR_MARKER_BITS, bits, 16);
    write_shadow(heap, desktop_index, slot, bits ? bits + 4 : nullptr);
}

void console_descriptor_publish(const DescriptorSlot& slot, u32 count) {
    if (!slot.visible_cpu.ptr)
        return;
    gpu_device()->CopyDescriptorsSimple(count, slot.visible_cpu, slot.cpu, slot.type);
    if (slot.heap->shadow_cpu) {
        ViewRecords* records = &record_table(slot.type)->records;
        for (u32 i = 0; i < count; i++) {
            const u8* console = slot.console + (u64)i * slot.heap->stride;
            u32 type_word;
            u64 names;
            if (slot_marker(slot.heap, console, &type_word, &names) &&
                (type_word & DESCRIPTOR_MARKER_RECORD)) {
                // The slot holds a reference to the record (written or copied through the API).
                const ViewRecord* r = view_records_use(records, names);
                write_record_shadow(slot.heap, slot.index + i, type_word, r ? r->key.bits : nullptr);
            } else {
                write_shadow(slot.heap, slot.index + i, console, nullptr);
            }
        }
    }
    if (slot.heap->native)
        for (u32 i = 0; i < count; i++)
            slot.heap->native[slot.index + i].generation = 0;
}

// Titles build descriptor tables by copying descriptor memory themselves. A slot copied that way
// carries the marker of the descriptor it came from (see views.cpp) and keeps that view, whatever the
// source slot holds since: the view comes from the view record the marker names (see view_records.h). Mirrored on every call: the
// title may have written the table since.
//
// Constant buffer views are written by the title itself (the console runtime inlines their
// creation): a hardware buffer descriptor whose first quadword is the buffer address with a 16-byte
// stride in its top bits, and whose second is the size in 16-byte records with a fixed format word
// on top. Their desktop views are made here, and remade only when the descriptor or the memory
// windows change.

static void mirror_native_constant_buffer(ConsoleDescriptorHeap* heap, u32 desktop_index, const u8* console,
                                          u64 address, u64 records) {
    ConsoleDescriptorHeap::NativeView& seen = heap->native[desktop_index];
    u32 generation = gpu_window_generation();
    if (seen.generation == generation && seen.address == address && seen.records == records)
        return; // the slot and its shadow record hold this view (other writes of the slot reset `seen`)
    D3D12_CPU_DESCRIPTOR_HANDLE dst = {heap->visible_cpu_start + (u64)desktop_index * heap->desktop_stride};
    write_constant_buffer_view(address, records * 16, dst);
    write_shadow(heap, desktop_index, console, nullptr);
    seen.address = address;
    seen.records = records;
    seen.generation = generation;
}

// What NativeView::records holds for a slot holding a view record's view (with the id as the address):
// no constant buffer or buffer view key has every bit set.
#define SEEN_RECORD ~0ull

// A slot naming a view record (the view was made there, or the slot is a copy) takes the record's view: the
// view made then, whatever the slot it was made in holds since. A record no longer alive (no slot held it
// and no copy was mirrored for a while) leaves a null view of the same kind, and a null view's shadow record.
// Records never change while they live, so a shader-visible slot that holds one's view keeps it until the
// slot is written otherwise: noted per slot of resource heaps like constant buffer views.
static void mirror_record_view(ConsoleDescriptorHeap* heap, u32 slot, u32 desktop_index, u32 type_word,
                               u64 id) {
    RecordTable* t = record_table(heap->desktop_type);
    const ViewRecord* r = view_records_use(&t->records, id); // keeps it alive while copies use it
    ConsoleDescriptorHeap::NativeView* seen = heap->native ? &heap->native[desktop_index] : nullptr;
    if (r && seen && seen->generation && seen->address == id && seen->records == SEEN_RECORD)
        return;
    D3D12_CPU_DESCRIPTOR_HANDLE dst = {heap->visible_cpu_start + (u64)desktop_index * heap->desktop_stride};
    if (r) {
        gpu_device()->CopyDescriptorsSimple(1, dst, record_descriptor(t, view_record_index(id)),
                                            heap->desktop_type);
        write_record_shadow(heap, desktop_index, type_word, r->key.bits);
    } else {
        LOG_W_ONCE(
            "d3d12",
            "descriptor slot %u of a table copies a view (type word 0x%x) gone since (0x%llx): null view",
            slot, type_word, id);
        gpu_device()->CopyDescriptorsSimple(1, dst, null_descriptor(heap->desktop_type, type_word),
                                            heap->desktop_type);
        write_record_shadow(heap, desktop_index, type_word, nullptr);
    }
    if (seen) {
        seen->address = id;
        seen->records = SEEN_RECORD;
        seen->generation = r ? 1 : 0; // a null view is written again, the record may be named anew
    }
}

void console_descriptor_mirror(ConsoleDescriptorHeap* heap, u32 first, u32 count, u32 desktop_first) {
    if (!heap->visible || first >= heap->desc.NumDescriptors || desktop_first >= heap->visible_count)
        return;
    if (count > heap->desc.NumDescriptors - first)
        count = heap->desc.NumDescriptors - first;
    if (count > heap->visible_count - desktop_first)
        count = heap->visible_count - desktop_first;
    for (u32 k = 0; k < count; k++) {
        u32 i = first + k, d = desktop_first + k;
        const u8* console = heap->memory + (u64)i * heap->stride;
        u64 q0, q1;
        memcpy(&q0, console, 8);
        memcpy(&q1, console + 8, 8);
        if (heap->desktop_type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && heap->native &&
            (q0 >> 48) == NATIVE_CBV_STRIDE_BITS && (q1 >> 32) == NATIVE_CBV_FORMAT_BITS) {
            mirror_native_constant_buffer(heap, d, console, q0 & NATIVE_CBV_ADDRESS_MASK, (u32)q1);
            continue;
        }
        u32 type_word;
        u64 names;
        if (!slot_marker(heap, console, &type_word, &names))
            continue; // not a descriptor of ours
        if (type_word & DESCRIPTOR_MARKER_RECORD) {
            mirror_record_view(heap, i, d, type_word, names);
            continue;
        }
    }
}

// --- relocation ring ---------------------------------------------------------------------------------
//
// A relocated table is copied into the ring when bound, and again each time its list is submitted (see
// command_queue.cpp), so its slots must stay its own while any GPU work of the recording may run. The
// recording's command allocator gives that lifetime: titles reset an allocator only once the GPU is done
// with everything recorded through it. So allocators own ring space in whole blocks until they are reset,
// and a block goes to another allocator only then: work in flight never sees its tables overwritten.

// Small blocks: an allocator owns ring space until it is reset, however long it sits unused before that.
#define RELOCATION_BLOCK 256 // slots

static bool relocation_block_owned(const ConsoleDescriptorHeap* heap, u32 block) {
    return (heap->relocation_owned[block / 64] >> (block % 64)) & 1;
}

static void relocation_blocks_mark(ConsoleDescriptorHeap* heap, u32 first, u32 count, bool owned) {
    for (u32 b = first; b < first + count; b++) {
        u64 bit = 1ull << (b % 64);
        if (owned)
            heap->relocation_owned[b / 64] |= bit;
        else
            heap->relocation_owned[b / 64] &= ~bit;
    }
}

// Takes `count` consecutive free blocks: the first. Searches go round the ring from where the last run
// ended, so blocks given back are taken again last. ~0u if there aren't.
static u32 relocation_take_blocks(ConsoleDescriptorHeap* heap, u32 count) {
    u32 n = heap->relocation_blocks;
    if (!count || count > n)
        return ~0u;
    u32 found = ~0u;
    AcquireSRWLockExclusive(&heap->relocation_lock);
    for (u32 i = 0; i < n && found == ~0u; i++) {
        u32 start = (heap->relocation_next + i) % n;
        if (start + count > n)
            continue;
        u32 k = 0;
        while (k < count && !relocation_block_owned(heap, start + k))
            k++;
        if (k == count)
            found = start;
        else
            i += k; // no run starting before the owned block reaches past it
    }
    u32 owned = heap->relocation_owned_count;
    bool high = false;
    if (found != ~0u) {
        relocation_blocks_mark(heap, found, count, true);
        heap->relocation_next = (found + count) % n;
        owned = heap->relocation_owned_count += count;
        // Logged at each new tenth of the ring: how close allocators come to owning all of it.
        high = owned * 10 / n > heap->relocation_high * 10 / n;
        if (owned > heap->relocation_high)
            heap->relocation_high = owned;
    }
    ReleaseSRWLockExclusive(&heap->relocation_lock);
    if (high)
        LOG_I("d3d12", "descriptor relocation ring: %u of %u blocks owned by allocators not reset yet (new high)",
              owned, n);
    return found;
}

static void relocation_give_blocks(ConsoleDescriptorHeap* heap, u32 first, u32 count) {
    AcquireSRWLockExclusive(&heap->relocation_lock);
    relocation_blocks_mark(heap, first, count, false);
    heap->relocation_owned_count -= count;
    ReleaseSRWLockExclusive(&heap->relocation_lock);
}

u32 console_descriptor_place(ConsoleDescriptorHeap* heap, ConsoleCommandAllocator* allocator, u32 first,
                             u32 count) {
    if (!heap->visible || first >= heap->desc.NumDescriptors)
        return ~0u;
    if (count > heap->desc.NumDescriptors - first)
        count = heap->desc.NumDescriptors - first;
    if (first + count <= heap->identity_count)
        return first;
    if (count == 0 || !allocator || !heap->relocation_owned)
        return ~0u;
    // Room in a run the allocator owns in this heap (one recording at a time uses an allocator).
    for (u32 i = allocator->relocation_run_count; i-- > 0;) {
        ConsoleCommandAllocator::RelocationRun& r = allocator->relocation_runs[i];
        if (r.heap == heap && r.count - r.used >= count) {
            r.used += count;
            return r.first + r.used - count;
        }
    }
    if (allocator->relocation_run_count == allocator->relocation_run_capacity) {
        u32 capacity = allocator->relocation_run_capacity ? allocator->relocation_run_capacity * 2 : 8;
        void* grown = realloc(allocator->relocation_runs, capacity * sizeof(*allocator->relocation_runs));
        if (!grown)
            return ~0u;
        allocator->relocation_runs = (ConsoleCommandAllocator::RelocationRun*)grown;
        allocator->relocation_run_capacity = capacity;
    }
    u32 blocks = (count + RELOCATION_BLOCK - 1) / RELOCATION_BLOCK;
    u32 block = relocation_take_blocks(heap, blocks);
    if (block == ~0u) {
        LOG_W_ONCE("d3d12",
                   "the relocation ring of a descriptor heap is full (%u slots, all owned by allocators "
                   "not reset yet): a table of %u slots gets no shader-visible place",
                   heap->relocation_count, count);
        return ~0u;
    }
    if (!console_try_add_ref(heap)) { // the heap is going: nothing records with it any more
        relocation_give_blocks(heap, block, blocks);
        return ~0u;
    }
    ConsoleCommandAllocator::RelocationRun& r = allocator->relocation_runs[allocator->relocation_run_count++];
    r = {heap, heap->relocation_first + block * RELOCATION_BLOCK, blocks * RELOCATION_BLOCK, count};
    return r.first;
}

void console_allocator_release_relocations(ConsoleCommandAllocator* allocator) {
    for (u32 i = 0; i < allocator->relocation_run_count; i++) {
        ConsoleCommandAllocator::RelocationRun& r = allocator->relocation_runs[i];
        relocation_give_blocks(r.heap, (r.first - r.heap->relocation_first) / RELOCATION_BLOCK,
                               r.count / RELOCATION_BLOCK);
        console_release(r.heap);
    }
    allocator->relocation_run_count = 0;
}

// --- object ------------------------------------------------------------------------------------------

static void descriptor_heap_destroy(void* object) {
    ConsoleDescriptorHeap* heap = (ConsoleDescriptorHeap*)object;
    unregister_heap(heap);
    if (heap->visible)
        gpu_directory_remove_heap(heap->visible); // a no-op for heaps without its views
    gpu_retire(heap->cpu);
    gpu_retire(heap->visible);
    gpu_retire(heap->shadow); // unmapped with its release
    free(heap->native);
    free(heap->relocation_owned);
    if (heap->records) {
        // Copies of the slots elsewhere keep finding the records while they are used (see view_records.h).
        ViewRecords* records = &record_table(heap->desktop_type)->records;
        for (u32 i = 0; i < heap->desc.NumDescriptors; i++)
            view_records_release(records, heap->records[i]);
        free((void*)heap->records);
    }
    if (heap->memory)
        xmem_free(heap->memory, descriptor_memory_attributes((u64)heap->desc.NumDescriptors * heap->stride));
}

static void WINAPI descriptor_heap_get_desc(ConsoleDescriptorHeap* self, D3D12_DESCRIPTOR_HEAP_DESC* out) {
    *out = self->desc;
}

static D3D12_CPU_DESCRIPTOR_HANDLE WINAPI descriptor_heap_get_cpu_start(ConsoleDescriptorHeap* self) {
    return {(SIZE_T)self->memory};
}

static D3D12_GPU_DESCRIPTOR_HANDLE WINAPI descriptor_heap_get_gpu_start(ConsoleDescriptorHeap* self) {
    return {(u64)self->memory};
}

// Console sampler heaps keep their border colors in a table samplers index. Desktop samplers carry their
// border color themselves, so there is no table to hand out; handle 0 is the heap's default one.
static UINT WINAPI descriptor_heap_get_sampler_border_color_table_x(ConsoleDescriptorHeap*) {
    LOG_W_ONCE("d3d12", "GetSamplerBorderColorTableX: border color tables aren't supported; handle 0");
    return 0;
}

static const ConsoleEntry k_descriptor_heap_impl[] = {
    CONSOLE_ENTRY(8, descriptor_heap_get_desc),
    CONSOLE_ENTRY(9, descriptor_heap_get_cpu_start),
    CONSOLE_ENTRY(10, descriptor_heap_get_gpu_start),
    CONSOLE_ENTRY(11, descriptor_heap_get_sampler_border_color_table_x),
};

void console_descriptor_heap_init() {
    g_descriptor_heap_table = console_build_table(
        "ID3D12DescriptorHeap", k_descriptor_heap_entries, ARRAY_COUNT(k_descriptor_heap_entries),
        k_descriptor_heap_impl, ARRAY_COUNT(k_descriptor_heap_impl));
    ID3D12Device13* device = gpu_device();
    for (u32 t = 0; t < D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES; t++)
        g_desktop_stride[t] = device->GetDescriptorHandleIncrementSize((D3D12_DESCRIPTOR_HEAP_TYPE)t);
    D3D12_FEATURE_DATA_D3D12_OPTIONS19 o19 = {};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS19, &o19, sizeof(o19)))) {
        if (o19.MaxViewDescriptorHeapSize > g_max_visible_resources)
            g_max_visible_resources = o19.MaxViewDescriptorHeapSize;
        if (o19.MaxSamplerDescriptorHeapSize > g_max_visible_samplers)
            g_max_visible_samplers = o19.MaxSamplerDescriptorHeapSize;
    }
    LOG_I("d3d12", "shader-visible descriptor heaps: up to %u views, %u samplers", g_max_visible_resources,
          g_max_visible_samplers);
    init_view_records();
}

u32 console_descriptor_size(u32 type) {
    switch (type) {
    case D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV:
        return CONSOLE_DESCRIPTOR_SIZE_RESOURCE;
    case D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER:
    case CONSOLE_DESCRIPTOR_HEAP_TYPE_SAMPLER_UNBOUNDED:
        return CONSOLE_DESCRIPTOR_SIZE_SAMPLER;
    case D3D12_DESCRIPTOR_HEAP_TYPE_RTV:
        return CONSOLE_DESCRIPTOR_SIZE_RTV;
    case D3D12_DESCRIPTOR_HEAP_TYPE_DSV:
        return CONSOLE_DESCRIPTOR_SIZE_DSV;
    default:
        return 0;
    }
}

HRESULT console_create_descriptor_heap(ConsoleDevice* device, const D3D12_DESCRIPTOR_HEAP_DESC* desc,
                                       REFIID iid, void** out) {
    u32 stride = desc ? console_descriptor_size(desc->Type) : 0;
    if (!stride || desc->NumDescriptors == 0)
        return E_INVALIDARG;

    D3D12_DESCRIPTOR_HEAP_DESC d = *desc;
    if (d.Type == CONSOLE_DESCRIPTOR_HEAP_TYPE_SAMPLER_UNBOUNDED)
        d.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    if (d.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && d.Type != D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)
        d.Flags &= ~D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    d.NodeMask = 0;
    // A shader-visible heap larger than desktop allows keeps most of its slots at their own index and
    // gives the rest of the desktop heap to the relocation ring.
    // Resource heaps end with the address directory's views (gpu/address_directory.h): their desktop heaps
    // take the full size, the title's slots stay below the views.
    bool resources = d.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    u32 visible_count = d.NumDescriptors, identity_count = d.NumDescriptors;
    if (d.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) {
        u32 limit = g_max_visible_samplers;
        if (resources)
            limit = g_max_visible_resources < GPU_DIRECTORY_VIEW_BASE ? g_max_visible_resources
                                                                      : GPU_DIRECTORY_VIEW_BASE;
        if (d.NumDescriptors > limit) {
            visible_count = limit;
            identity_count = limit - limit / RELOCATION_SHARE;
            LOG_W("d3d12",
                  "descriptor heap of %u (type %d) exceeds the desktop limit of %u; slots from %u are "
                  "visible to shaders only through descriptor tables",
                  desc->NumDescriptors, desc->Type, limit, identity_count);
        }
    }
    ID3D12DescriptorHeap* visible = nullptr;
    ID3D12DescriptorHeap* cpu = nullptr;
    HRESULT hr = S_OK;
    bool directory_views = resources && g_max_visible_resources >= GPU_DIRECTORY_HEAP_SIZE;
    if (d.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) {
        D3D12_DESCRIPTOR_HEAP_DESC visible_desc = d;
        visible_desc.NumDescriptors = directory_views ? GPU_DIRECTORY_HEAP_SIZE : visible_count;
        hr = device->desktop->CreateDescriptorHeap(&visible_desc, IID_PPV_ARGS(&visible));
    }
    if (SUCCEEDED(hr)) {
        D3D12_DESCRIPTOR_HEAP_DESC cpu_desc = d;
        cpu_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        hr = device->desktop->CreateDescriptorHeap(&cpu_desc, IID_PPV_ARGS(&cpu));
    }
    if (FAILED(hr)) {
        LOG_E("d3d12", "CreateDescriptorHeap(type %d, %u, flags 0x%x) failed (0x%08lx)", d.Type,
              d.NumDescriptors, d.Flags, (unsigned long)hr);
        if (visible)
            visible->Release();
        return hr;
    }
    // Translated shaders bind the descriptor shadow of the resource heap they index: without one they
    // would read through an unbound root descriptor.
    ID3D12Resource* shadow = nullptr;
    u8* shadow_cpu = nullptr;
    if (visible && d.Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
        shadow = create_shadow(visible_count, &shadow_cpu);
        if (!shadow) {
            cpu->Release();
            visible->Release();
            return E_OUTOFMEMORY;
        }
    }

    // Like the console runtime, take the memory from XMemAlloc, where the title's allocation hooks
    // may supply memory set aside for this heap. Handles must fit in 32 bits: console hardware
    // passes descriptor table addresses that way.
    u64 bytes = (u64)desc->NumDescriptors * stride;
    u8* memory = (u8*)xmem_alloc(bytes, descriptor_memory_attributes(bytes));
    if (!memory || (u64)memory + bytes > GiB(4)) {
        LOG_E("d3d12", "no memory below 4 GiB for a %llu KiB descriptor heap (got %p)", bytes >> 10, memory);
        if (memory)
            xmem_free(memory, descriptor_memory_attributes(bytes));
        cpu->Release();
        if (visible)
            visible->Release();
        if (shadow)
            shadow->Release();
        return E_OUTOFMEMORY;
    }

    ConsoleDescriptorHeap* heap = (ConsoleDescriptorHeap*)console_alloc(
        sizeof(ConsoleDescriptorHeap), &k_descriptor_heap_class, g_descriptor_heap_table, nullptr);
    heap->desc = *desc;
    heap->memory = memory;
    heap->stride = stride;
    heap->visible_count = visible ? visible_count : 0;
    heap->identity_count = visible ? identity_count : 0;
    heap->relocation_first = heap->identity_count;
    heap->relocation_count = heap->visible_count - heap->identity_count;
    InitializeSRWLock(&heap->relocation_lock);
    heap->relocation_blocks = heap->relocation_count / RELOCATION_BLOCK;
    if (heap->relocation_blocks) {
        heap->relocation_owned = (u64*)calloc((heap->relocation_blocks + 63) / 64, sizeof(u64));
        if (!heap->relocation_owned)
            LOG_E("d3d12", "out of memory for a descriptor heap's relocation ring: tables past slot %u get "
                           "no shader-visible place",
                  heap->identity_count);
    }
    heap->desktop_type = d.Type;
    heap->desktop_stride = g_desktop_stride[d.Type];
    heap->cpu = cpu;
    heap->visible = visible;
    heap->shadow = shadow;
    heap->shadow_cpu = shadow_cpu;
    heap->shadow_gpu = shadow ? shadow->GetGPUVirtualAddress() : 0;
    heap->cpu_start = cpu->GetCPUDescriptorHandleForHeapStart().ptr;
    if (visible) {
        heap->visible_cpu_start = visible->GetCPUDescriptorHandleForHeapStart().ptr;
        heap->visible_gpu_start = visible->GetGPUDescriptorHandleForHeapStart().ptr;
        // Sampler heaps too: their slots hold view records' samplers, which mirrors then copy only once.
        heap->native = (ConsoleDescriptorHeap::NativeView*)calloc(visible_count, sizeof(*heap->native));
        if (!heap->native)
            LOG_E("d3d12", "out of memory for a descriptor heap's table of mirrored views; title-written "
                           "constant buffer views will read as zeros");
    }
    register_heap(heap);
    if (visible && directory_views)
        gpu_directory_add_heap(visible);
    LOG_D("d3d12", "descriptor heap type %d, %u descriptors, flags 0x%x at %p", desc->Type,
          desc->NumDescriptors, desc->Flags, memory);
    return console_return(heap, iid, out);
}
