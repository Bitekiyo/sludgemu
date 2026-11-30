#pragma once

#include <windows.h>
#include <d3d12.h>

#include "common/types.h"

// Indirect records checked against desktop limits on the GPU (shaders/indirect_check.hlsl). Titles write
// indirect arguments with GPU work, and work we can't translate leaves its outputs unwritten: consumers
// then read leftover data as arguments. Desktop drivers don't check them (a dispatch of 2^30 groups, a
// draw of a billion indices hangs the device), so before an ExecuteIndirect a small compute pass copies
// the records into memory of our own, zeroing those outside the limits, and ExecuteIndirect reads the
// copies. Zeroed records are counted on the GPU and logged once per kind, so nothing is hidden.
//
// Limits (exact desktop limits, or what the console's own work rules out):
//   dispatch       - a dimension above 65535 groups (D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION).
//   mesh dispatch  - a dimension above 65535 groups, or more than one row (y or z other than 1): console
//                    mesh dispatches are one row of groups (see list_dispatch_mesh). Rows of more than
//                    65535 groups are zeroed rather than split: a split record would be a 2-D grid of
//                    whole rows, and translated programs have no group count to stop the groups past
//                    the row's end with.
//   indexed draw   - indices past the end of the bound index buffer (first index + index count).
// Non-indexed draws and instance counts have no limit on desktop or console to check against: their
// records go to ExecuteIndirect unchecked.

enum IndirectCheckKind : u32 {
    INDIRECT_CHECK_DRAW_INDEXED,
    INDIRECT_CHECK_DISPATCH,
    INDIRECT_CHECK_DISPATCH_MESH,
    INDIRECT_CHECK_KINDS,
};

// Records one pass checks: one thread per record, one dispatch.
#define INDIRECT_CHECK_MAX_RECORDS (65535u * 64u)

// Makes the pipeline and the counters. Once, with the device; false (logged) if they can't be made.
bool gpu_indirect_check_init(ID3D12Device* device);
void gpu_indirect_check_shutdown();

// Bytes of one checked record (the desktop command signature's stride): 20 for indexed draws, 12 else.
u32 gpu_indirect_check_record_bytes(IndirectCheckKind kind);
// Bytes the checked copies of `max_count` records take: the records, then the record count.
u64 gpu_indirect_check_bytes(IndirectCheckKind kind, u32 max_count);

struct IndirectCheck {
    IndirectCheckKind kind;
    u64 records;     // desktop GPU address of the first record (4-byte aligned)
    u32 stride;      // bytes from one record to the next (a multiple of 4)
    u32 max_count;   // at most INDIRECT_CHECK_MAX_RECORDS
    u64 count;       // desktop GPU address of the record count, or 0 for max_count records
    u32 index_limit; // indexed draws: indices in the bound index buffer (0 without one)
    // Receives the checked copies (gpu_indirect_check_bytes): the records from `offset`, then the record
    // count (the count buffer's, clamped to max_count; written only with a count buffer). A buffer
    // allowing unordered access, used by nothing else until ExecuteIndirect read it.
    ID3D12Resource* destination;
    u64 offset; // 16-byte aligned
};

// Records the check of `c` on `list` (direct or compute), then a barrier making the copies ExecuteIndirect's
// arguments. Sets its own compute root signature and pipeline: the caller sets its own again. Barriers
// before must make the records readable by compute shaders (barriers.cpp gives indirect argument reads
// the check's access). False if the pipeline isn't there.
bool gpu_indirect_check(ID3D12GraphicsCommandList7* list, const IndirectCheck& c);

// Every few seconds (or now, with `force`): records a copy of the zeroed-record counters on `list`, for
// the CPU to read later without waiting, and logs kinds that turned up zeroed records since the last look.
void gpu_indirect_check_report(ID3D12GraphicsCommandList7* list, bool force);

// Records zeroed so far, per kind, as the copies the GPU has finished show them.
void gpu_indirect_check_counts(u32 out[INDIRECT_CHECK_KINDS]);
