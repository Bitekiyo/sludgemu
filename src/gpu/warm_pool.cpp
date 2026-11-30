#include "gpu/warm_pool.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "common/log.h"
#include "gpu/shader_cache.h"

// --- the list ----------------------------------------------------------------------------------------

#define LIST_MAGIC  0x4c574c53u // "SLWL"
#define LIST_FORMAT 1u
#define LIST_MAX    (64u << 20)

struct ListHeader {
    u32 magic;
    u32 format;
    u64 generation;
    u32 luid_low;
    s32 luid_high;
    u32 count;
    u32 root_chars; // the shader cache root follows, without a terminator
};

// Then per entry: program (u64), code size (u32), signature size (u32), the signature.
#define ENTRY_FIXED_BYTES 16

static_assert(sizeof(ListHeader) == 32, "warm list header layout");

bool warm_list_write(const wchar_t* path, const wchar_t* cache_root, u64 generation, LUID adapter,
                     const WarmListEntry* entries, u32 count) {
    ListHeader h = {LIST_MAGIC,
                    LIST_FORMAT,
                    generation,
                    adapter.LowPart,
                    adapter.HighPart,
                    count,
                    (u32)wcslen(cache_root)};
    usize size = sizeof(h) + h.root_chars * sizeof(wchar_t);
    for (u32 i = 0; i < count; i++)
        size += ENTRY_FIXED_BYTES + entries[i].signature_size;
    if (size > LIST_MAX)
        return false;
    u8* data = (u8*)malloc(size);
    if (!data)
        return false;
    u8* at = data;
    memcpy(at, &h, sizeof(h));
    at += sizeof(h);
    memcpy(at, cache_root, h.root_chars * sizeof(wchar_t));
    at += h.root_chars * sizeof(wchar_t);
    for (u32 i = 0; i < count; i++) {
        const WarmListEntry& e = entries[i];
        u32 fixed[4] = {(u32)e.program, (u32)(e.program >> 32), e.code_size, e.signature_size};
        memcpy(at, fixed, sizeof(fixed));
        memcpy(at + sizeof(fixed), e.signature, e.signature_size);
        at += sizeof(fixed) + e.signature_size;
    }
    HANDLE f = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    DWORD written = 0;
    bool ok =
        f != INVALID_HANDLE_VALUE && WriteFile(f, data, (DWORD)size, &written, nullptr) && written == size;
    if (f != INVALID_HANDLE_VALUE)
        CloseHandle(f);
    free(data);
    return ok;
}

// --- the protocol ------------------------------------------------------------------------------------
//
// The parent writes an entry index (u32) per pipeline; the helper replies to each. Its first reply, sent
// before it takes any, says whether it can make pipelines at all.

#define HELLO_ENTRY 0xFFFFFFFFu
#define NO_ENTRY    0xFFFFFFFFu

enum HelloStatus : u32 {
    HELLO_READY,
    HELLO_NO_DEVICE,
    HELLO_OTHER_ADAPTER, // the device isn't on the parent's adapter
    HELLO_BAD_LIST,
    HELLO_NO_CACHE,
};

static const char* hello_reason(u32 status) {
    switch (status) {
    case HELLO_NO_DEVICE:
        return "it has no D3D12 device";
    case HELLO_OTHER_ADAPTER:
        return "its device is on another adapter";
    case HELLO_BAD_LIST:
        return "it cannot read the list";
    case HELLO_NO_CACHE:
        return "it cannot open the shader cache";
    default:
        return "unknown status";
    }
}

struct Reply {
    u32 entry;
    u32 status; // WarmStatus, or HelloStatus for the hello
    u32 ms;
};

// --- the pool ----------------------------------------------------------------------------------------

struct Helper {
    HANDLE process; // nullptr: the slot is free
    HANDLE pipe;    // our end (overlapped)
    HANDLE read_event;
    OVERLAPPED read;
    Reply reply;
    u32 received; // bytes of `reply` read
    bool ready;   // said hello
    bool stopped; // terminated by us (silent too long)
    bool closing; // given its batch: the pipe is closed, waiting for it to end
    u32 current;  // the entry being made, or NO_ENTRY
    u32 given;    // entries handed to it
    u64 since;    // GetTickCount64 at its start or when it was handed `current`
};

struct Pool {
    const WarmPool* desc;
    Helper helpers[MAXIMUM_WAIT_OBJECTS - 1];
    u32 next;       // the next entry to hand out
    u32 started;    // helpers started
    bool any_ready; // a helper said hello
    bool broken;    // a helper couldn't start: no more are started
    bool stopping;  // stopped early (`tick`): helpers are ended, their entries left without an outcome
    HANDLE job;
    HANDLE write_event;
};

static void close_handle(HANDLE* h) {
    if (*h)
        CloseHandle(*h);
    *h = nullptr;
}

// Issues the read of the rest of the helper's next reply. False if the pipe is broken.
static bool start_read(Helper* h) {
    memset(&h->read, 0, sizeof(h->read));
    h->read.hEvent = h->read_event;
    if (ReadFile(h->pipe, (u8*)&h->reply + h->received, sizeof(Reply) - h->received, nullptr, &h->read))
        return true; // done already; the event is set and the next look finds it
    return GetLastError() == ERROR_IO_PENDING;
}

static bool give(Pool* pool, Helper* h, u32 entry) {
    OVERLAPPED w = {};
    w.hEvent = pool->write_event;
    DWORD n = 0;
    // Four bytes into a pipe whose buffer holds thousands: done at once.
    bool ok = WriteFile(h->pipe, &entry, sizeof(entry), nullptr, &w) || GetLastError() == ERROR_IO_PENDING;
    ok = ok && GetOverlappedResult(h->pipe, &w, &n, TRUE) && n == sizeof(entry);
    if (ok) {
        h->current = entry;
        h->given++;
        h->since = GetTickCount64();
    }
    return ok;
}

static bool commit_room(u64 headroom) {
    MEMORYSTATUSEX m = {sizeof(m)};
    return !GlobalMemoryStatusEx(&m) || m.ullAvailPageFile >= headroom;
}

static bool start_helper(Pool* pool, Helper* h) {
    const WarmPool& d = *pool->desc;
    wchar_t name[96];
    _snwprintf(name, ARRAY_COUNT(name), L"\\\\.\\pipe\\sludgemu-warm-%lu-%u", GetCurrentProcessId(),
               pool->started++);
    memset(h, 0, sizeof(*h));
    h->current = NO_ENTRY;
    h->pipe =
        CreateNamedPipeW(name, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                         PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1,
                         4096, 4096, 0, nullptr);
    if (h->pipe == INVALID_HANDLE_VALUE) {
        h->pipe = nullptr;
        LOG_W("gpu", "pipeline warm-up: cannot create a pipe (error %lu)", GetLastError());
        return false;
    }
    SECURITY_ATTRIBUTES inherit = {sizeof(inherit), nullptr, TRUE};
    HANDLE theirs = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, &inherit, OPEN_EXISTING, 0, nullptr);
    h->read_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    // Only their end is inherited, whatever else other threads leave inheritable: a helper holding
    // another one's pipe end would keep that pipe open after we close ours.
    SIZE_T attributes_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attributes_size);
    LPPROC_THREAD_ATTRIBUTE_LIST attributes = (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(attributes_size);
    bool ok = theirs != INVALID_HANDLE_VALUE && h->read_event && attributes &&
              InitializeProcThreadAttributeList(attributes, 1, 0, &attributes_size);
    if (ok && !UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &theirs,
                                         sizeof(theirs), nullptr, nullptr)) {
        DeleteProcThreadAttributeList(attributes);
        ok = false;
    }
    PROCESS_INFORMATION pi = {};
    if (ok) {
        STARTUPINFOEXW si = {};
        si.StartupInfo.cb = sizeof(si);
        // No standard handles at all (not ours either): the pipe goes by its value on the command line.
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        si.lpAttributeList = attributes;
        wchar_t command[2 * MAX_PATH + 64];
        _snwprintf(command, ARRAY_COUNT(command), L"\"%s\" --warm-pipelines \"%s\" %llu", d.exe, d.list,
                   (unsigned long long)(uintptr_t)theirs);
        command[ARRAY_COUNT(command) - 1] = 0;
        // Suspended until it is in the job: a helper must never outlive us.
        ok = CreateProcessW(d.exe, command, nullptr, nullptr, TRUE,
                            EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED | BELOW_NORMAL_PRIORITY_CLASS |
                                CREATE_NO_WINDOW,
                            nullptr, nullptr, &si.StartupInfo, &pi);
        DeleteProcThreadAttributeList(attributes);
        if (ok && !AssignProcessToJobObject(pool->job, pi.hProcess)) {
            TerminateProcess(pi.hProcess, 1);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            ok = false;
        }
    }
    DWORD error = GetLastError();
    free(attributes);
    if (theirs != INVALID_HANDLE_VALUE)
        CloseHandle(theirs);
    if (!ok) {
        LOG_W("gpu", "pipeline warm-up: cannot start a helper process (error %lu)", error);
        close_handle(&h->pipe);
        close_handle(&h->read_event);
        return false;
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    h->process = pi.hProcess;
    h->since = GetTickCount64();
    if (!start_read(h)) {
        // Broken at once: found as such by the next look.
        SetEvent(h->read_event);
    }
    return true;
}

// Frees the slot once the helper ended (stopping it if it won't).
static void end_helper(Helper* h) {
    if (WaitForSingleObject(h->process, 2000) != WAIT_OBJECT_0)
        TerminateProcess(h->process, 1);
    if (h->pipe)
        CancelIoEx(h->pipe, &h->read);
    close_handle(&h->pipe);
    close_handle(&h->read_event);
    close_handle(&h->process);
}

// The helper's pipe broke: it ended, crashed or was stopped.
static void helper_gone(Pool* pool, Helper* h) {
    if (!h->ready && !pool->broken && !pool->stopping) {
        DWORD code = 0;
        WaitForSingleObject(h->process, 2000);
        GetExitCodeProcess(h->process, &code);
        if (h->stopped)
            LOG_W("gpu", "pipeline warm-up: a helper process was stopped: silent for %u s while starting",
                  pool->desc->silence_ms / 1000);
        else
            LOG_W("gpu",
                  "pipeline warm-up: a helper process ended before it could make pipelines (exit code 0x%lx)",
                  code);
        pool->broken = true;
    }
    if (h->current != NO_ENTRY && !pool->stopping)
        pool->desc->done(pool->desc->context, h->current, h->stopped ? WARM_HUNG : WARM_LOST, 0);
    h->current = NO_ENTRY;
    end_helper(h);
}

// Hands the helper its next entry, or closes its pipe once its batch is done or nothing is left.
static void hand_next(Pool* pool, Helper* h) {
    const WarmPool& d = *pool->desc;
    if (h->given < d.batch && pool->next < d.count) {
        if (give(pool, h, pool->next)) {
            pool->next++;
            return;
        }
        helper_gone(pool, h);
        return;
    }
    // Its end of the pipe sees the end of input and the helper ends.
    CancelIoEx(h->pipe, &h->read);
    close_handle(&h->pipe);
    h->closing = true;
    h->since = GetTickCount64();
}

// A reply arrived whole.
static void on_reply(Pool* pool, Helper* h) {
    const WarmPool& d = *pool->desc;
    Reply r = h->reply;
    h->received = 0;
    if (!h->ready) {
        if (r.entry != HELLO_ENTRY || r.status != HELLO_READY) {
            if (!pool->broken)
                LOG_W("gpu", "pipeline warm-up: a helper process cannot make pipelines: %s",
                      r.entry == HELLO_ENTRY ? hello_reason(r.status) : "it doesn't follow the protocol");
            pool->broken = true;
            TerminateProcess(h->process, 1);
            end_helper(h);
            return;
        }
        h->ready = true;
        pool->any_ready = true;
    } else {
        if (r.entry != h->current || r.status > WARM_LATER) {
            LOG_W_ONCE("gpu", "pipeline warm-up: a helper process replied out of turn; stopped");
            TerminateProcess(h->process, 1);
            helper_gone(pool, h);
            return;
        }
        h->current = NO_ENTRY;
        d.done(d.context, r.entry, (WarmStatus)r.status, r.ms);
    }
    hand_next(pool, h);
}

// Looks at a helper after a wait: replies, a broken pipe, silence, its end.
static void look_at(Pool* pool, Helper* h) {
    const WarmPool& d = *pool->desc;
    if (h->closing) {
        if (WaitForSingleObject(h->process, 0) == WAIT_OBJECT_0 || GetTickCount64() - h->since > d.silence_ms)
            end_helper(h);
        return;
    }
    DWORD n = 0;
    if (GetOverlappedResult(h->pipe, &h->read, &n, FALSE)) {
        h->received += n;
        if (h->received == sizeof(Reply))
            on_reply(pool, h);
        if (h->process && !h->closing && !start_read(h))
            helper_gone(pool, h);
        return;
    }
    if (GetLastError() != ERROR_IO_INCOMPLETE) {
        helper_gone(pool, h);
        return;
    }
    if (GetTickCount64() - h->since > d.silence_ms && !h->stopped) {
        // Hung in the driver (or starting): stopped, which breaks the pipe; the next look reports it.
        h->stopped = true;
        TerminateProcess(h->process, 1);
    }
}

bool warm_pool_run(const WarmPool& desc) {
    Pool* pool = (Pool*)calloc(1, sizeof(Pool));
    if (!pool)
        return false;
    pool->desc = &desc;
    u32 processes = desc.processes ? desc.processes : 1;
    if (processes > ARRAY_COUNT(pool->helpers))
        processes = ARRAY_COUNT(pool->helpers);
    // Helpers die with the job, which closes with this process whatever way it ends.
    pool->job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    pool->write_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!pool->job || !pool->write_event ||
        !SetInformationJobObject(pool->job, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
        LOG_W("gpu", "pipeline warm-up: cannot make a job object for helper processes (error %lu)",
              GetLastError());
        close_handle(&pool->job);
        close_handle(&pool->write_event);
        free(pool);
        return false;
    }

    for (;;) {
        u32 running = 0;
        for (u32 i = 0; i < processes; i++)
            running += pool->helpers[i].process != nullptr;
        // New helpers while entries are left to hand out (counting those the running ones will take).
        for (u32 i = 0; i < processes && !pool->stopping && !pool->broken; i++) {
            Helper* h = &pool->helpers[i];
            u32 waiting = 0;
            for (u32 k = 0; k < processes; k++)
                waiting += pool->helpers[k].process && !pool->helpers[k].ready;
            if (h->process || pool->next + waiting >= desc.count)
                continue;
            if (running && !commit_room(desc.commit_headroom))
                break;
            if (!start_helper(pool, h)) {
                pool->broken = true;
                break;
            }
            running++;
        }
        if (!running)
            break;

        HANDLE events[ARRAY_COUNT(pool->helpers)];
        u32 count = 0;
        for (u32 i = 0; i < processes; i++)
            if (pool->helpers[i].process)
                events[count++] =
                    pool->helpers[i].closing ? pool->helpers[i].process : pool->helpers[i].read_event;
        MsgWaitForMultipleObjects(count, events, FALSE, 100, QS_ALLINPUT);
        for (u32 i = 0; i < processes; i++)
            if (pool->helpers[i].process)
                look_at(pool, &pool->helpers[i]);
        if (!pool->stopping && desc.tick && !desc.tick(desc.context)) {
            pool->stopping = true;
            for (u32 i = 0; i < processes; i++)
                if (pool->helpers[i].process)
                    TerminateProcess(pool->helpers[i].process, 1);
        }
    }
    bool any = pool->any_ready || pool->stopping;
    if (!any)
        LOG_W("gpu", "pipeline warm-up: no helper process could make pipelines");
    CloseHandle(pool->job);
    CloseHandle(pool->write_event);
    free(pool);
    return any;
}

// --- the helper --------------------------------------------------------------------------------------

static bool read_exact(HANDLE f, void* data, u32 size) {
    u8* at = (u8*)data;
    while (size) {
        DWORD n = 0;
        if (!ReadFile(f, at, size, &n, nullptr) || n == 0)
            return false;
        at += n;
        size -= n;
    }
    return true;
}

static bool send(HANDLE f, u32 entry, u32 status, u32 ms) {
    Reply r = {entry, status, ms};
    DWORD n = 0;
    return WriteFile(f, &r, sizeof(r), &n, nullptr) && n == sizeof(r);
}

struct HelperList {
    u8* data;
    usize size;
    ListHeader header;
    u32* offsets; // per entry, where it starts in `data`
};

static bool read_list(const wchar_t* path, HelperList* list) {
    memset(list, 0, sizeof(*list));
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        return false;
    LARGE_INTEGER size;
    DWORD read = 0;
    bool ok = GetFileSizeEx(f, &size) && size.QuadPart >= (LONGLONG)sizeof(ListHeader) &&
              size.QuadPart <= LIST_MAX && (list->data = (u8*)malloc((usize)size.QuadPart)) != nullptr &&
              ReadFile(f, list->data, (DWORD)size.QuadPart, &read, nullptr) && read == (DWORD)size.QuadPart;
    CloseHandle(f);
    if (!ok)
        return false;
    list->size = (usize)size.QuadPart;
    ListHeader& h = list->header;
    memcpy(&h, list->data, sizeof(h));
    usize at = sizeof(h) + (usize)h.root_chars * sizeof(wchar_t);
    if (h.magic != LIST_MAGIC || h.format != LIST_FORMAT || h.root_chars == 0 || h.root_chars >= MAX_PATH ||
        at > list->size || h.count > list->size / ENTRY_FIXED_BYTES)
        return false;
    list->offsets = (u32*)malloc((usize)h.count * sizeof(u32) + 4);
    if (!list->offsets)
        return false;
    for (u32 i = 0; i < h.count; i++) {
        u32 fixed[4];
        if (list->size - at < ENTRY_FIXED_BYTES)
            return false;
        memcpy(fixed, list->data + at, sizeof(fixed));
        if (fixed[3] == 0 || fixed[3] > list->size - at - ENTRY_FIXED_BYTES)
            return false;
        list->offsets[i] = (u32)at;
        at += ENTRY_FIXED_BYTES + fixed[3];
    }
    return true;
}

// A refusal that says nothing about the pipeline: the device is gone (a reset), or memory ran out (other
// helpers, the title's process). Neither the pipeline nor its root signature is to blame.
static bool no_verdict(ID3D12Device* device, HRESULT hr) {
    return hr == E_OUTOFMEMORY || FAILED(device->GetDeviceRemovedReason());
}

// Makes the list's entry `i`: the outcome, and the driver's time over the pipeline in `*ms`.
static WarmStatus make(ID3D12Device* device, const HelperList& list, u32 i, u32* ms) {
    *ms = 0;
    u32 fixed[4];
    memcpy(fixed, list.data + list.offsets[i], sizeof(fixed));
    u64 program = fixed[0] | (u64)fixed[1] << 32;
    const u8* signature = list.data + list.offsets[i] + ENTRY_FIXED_BYTES;
    ShaderBinary binary;
    if (!shader_cache_load(program, fixed[2], &binary))
        return WARM_NO_PROGRAM;
    ID3D12RootSignature* rs = nullptr;
    WarmStatus status = WARM_BAD_SIGNATURE;
    HRESULT made = device->CreateRootSignature(0, signature, fixed[3], IID_PPV_ARGS(&rs));
    if (FAILED(made) && no_verdict(device, made))
        status = WARM_LATER;
    if (SUCCEEDED(made)) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC d = {};
        d.pRootSignature = rs;
        d.CS = {binary.dxil, binary.dxil_size};
        ID3D12PipelineState* pso = nullptr;
        LARGE_INTEGER start, end, frequency;
        QueryPerformanceCounter(&start);
        HRESULT hr = device->CreateComputePipelineState(&d, IID_PPV_ARGS(&pso));
        QueryPerformanceCounter(&end);
        QueryPerformanceFrequency(&frequency);
        *ms = (u32)((end.QuadPart - start.QuadPart) * 1000 / frequency.QuadPart);
        status = SUCCEEDED(hr) ? WARM_MADE : no_verdict(device, hr) ? WARM_LATER : WARM_FAILED;
        if (pso)
            pso->Release();
        rs->Release();
    }
    free(binary.dxil);
    return status;
}

int warm_helper_main(const wchar_t* list_path, const wchar_t* pipe, ID3D12Device* device) {
    // A crash in the driver ends this helper quietly; the parent reports the pipeline it was on.
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    wchar_t* end = nullptr;
    HANDLE in = (HANDLE)(uintptr_t)wcstoull(pipe, &end, 10);
    HANDLE out = in;
    if (!in || *end || GetFileType(in) != FILE_TYPE_PIPE)
        return 2; // not started by a parent
    HelperList list;
    u32 hello = HELLO_READY;
    if (!read_list(list_path, &list)) {
        hello = HELLO_BAD_LIST;
    } else if (!device) {
        hello = HELLO_NO_DEVICE;
    } else {
        LUID luid = device->GetAdapterLuid();
        wchar_t root[MAX_PATH];
        memcpy(root, list.data + sizeof(ListHeader), list.header.root_chars * sizeof(wchar_t));
        root[list.header.root_chars] = 0;
        if (luid.LowPart != list.header.luid_low || luid.HighPart != list.header.luid_high)
            hello = HELLO_OTHER_ADAPTER;
        else if (!shader_cache_open(root, list.header.generation, false))
            hello = HELLO_NO_CACHE;
    }
    if (!send(out, HELLO_ENTRY, hello, 0) || hello != HELLO_READY)
        return 3;
    u32 entry;
    while (read_exact(in, &entry, sizeof(entry))) {
        if (entry >= list.header.count)
            return 4;
        u32 ms = 0;
        WarmStatus status = make(device, list, entry, &ms);
        if (!send(out, entry, status, ms))
            return 5;
        if (status == WARM_LATER)
            return 6; // a lost device stays lost: a new helper makes the rest
    }
    return 0; // the parent closed the pipe: the batch is done
}
