#include "gpu/pipeline_warmup.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <windows.h>

#include "common/log.h"
#include "gpu/gpu.h"
#include "gpu/pipeline_book.h"
#include "gpu/shader_cache.h"
#include "gpu/shader_programs.h"
#include "gpu/shader_schedule.h"
#include "gpu/warm_pool.h"

#define WARM_BATCH           40 // pipelines per helper: then it ends, giving back the compiler's memory
#define WARM_SILENCE_MS      (180 * 1000) // a helper this long on one pipeline is taken for hung
#define WARM_SHOW_AFTER_MS   1000
#define WARM_COMMIT_HEADROOM GiB(4) // the largest pipelines take the driver about a gigabyte each
// RAM per helper: one of the largest pipelines (about a gigabyte), the helper's device, and as much
// again left to the system and the parent.
#define WARM_MEMORY_PER_HELPER GiB(2)

struct Warmup {
    BookPipeline* entries; // in the order handed out (list order)
    u32 count;
    u32 finished, made, bad, skipped, later;
    LARGE_INTEGER start, frequency;
    // The progress window.
    HWND window;
    bool shown;
    bool closed;
    u32 title_finished; // what the window shows
    const wchar_t* display_name;
};

static Warmup* g_warmup; // for the window procedure

static u32 elapsed_ms(const Warmup* w) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (u32)((now.QuadPart - w->start.QuadPart) * 1000 / w->frequency.QuadPart);
}

// --- the window --------------------------------------------------------------------------------------

static void progress_text(const Warmup* w, wchar_t* out, usize size, bool with_name) {
    if (with_name)
        _snwprintf(out, size, L"%s - preparing shaders %u/%u", w->display_name, w->finished, w->count);
    else
        _snwprintf(out, size, L"Preparing shaders: %u of %u", w->finished, w->count);
    out[size - 1] = 0;
}

static LRESULT CALLBACK window_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CLOSE:
        // Quitting: noted here, acted on once the helpers are stopped.
        if (g_warmup)
            g_warmup->closed = true;
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        RECT r;
        GetClientRect(hwnd, &r);
        FillRect(dc, &r, (HBRUSH)(COLOR_WINDOW + 1));
        if (g_warmup) {
            wchar_t text[128];
            progress_text(g_warmup, text, ARRAY_COUNT(text), false);
            SetBkMode(dc, TRANSPARENT);
            SelectObject(dc, GetStockObject(DEFAULT_GUI_FONT));
            DrawTextW(dc, text, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

// Created hidden: shown only once the warm-up takes long enough to be noticed.
static HWND create_window() {
    WNDCLASSW wc = {};
    wc.lpfnWndProc = window_proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.lpszClassName = L"sludgemu_pipeline_warmup";
    RegisterClassW(&wc); // fails harmlessly if registered already
    UINT dpi = GetDpiForSystem();
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT r = {0, 0, MulDiv(560, (int)dpi, 96), MulDiv(96, (int)dpi, 96)};
    AdjustWindowRectEx(&r, style, FALSE, 0);
    int width = r.right - r.left, height = r.bottom - r.top;
    RECT work;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    return CreateWindowExW(0, wc.lpszClassName, L"", style, work.left + (work.right - work.left - width) / 2,
                           work.top + (work.bottom - work.top - height) / 2, width, height, nullptr, nullptr,
                           wc.hInstance, nullptr);
}

// --- the pool's calls --------------------------------------------------------------------------------

static const char* status_name(WarmStatus status) {
    switch (status) {
    case WARM_FAILED:
        return "the driver refused it";
    case WARM_BAD_SIGNATURE:
        return "the driver refused its root signature";
    case WARM_LOST:
        return "its helper process crashed";
    case WARM_HUNG:
        return "its helper process hung on it and was stopped";
    default:
        return "?";
    }
}

static void on_done(void* context, u32 index, WarmStatus status, u32 ms) {
    Warmup* w = (Warmup*)context;
    BookPipeline entry = w->entries[index];
    w->finished++;
    if (status == WARM_MADE) {
        w->made++;
        warm_log_append(book_entry_id(entry), WARM_OUTCOME_MADE);
        // The time of a cold compile, which the book keeps the longest of (slow pipelines are scheduled
        // apart in the title's process).
        entry.flags = 0;
        entry.driver_ms = ms;
        pipeline_book_note(entry, nullptr, 0);
    } else if (status == WARM_LATER) {
        // The helper's device was lost or out of memory: nothing known about the pipeline, tried again
        // next run (a new helper goes on with the rest).
        if (w->later++ == 0)
            LOG_W("gpu", "pipeline warm-up: a helper process lost its device or ran out of memory; its "
                         "pipeline is tried again next run");
    } else if (status == WARM_NO_PROGRAM) {
        // Not in the shader cache (deleted, or never stored): the title translates it again, and later
        // runs try again.
        if (w->skipped++ == 0)
            LOG_W("gpu", "pipeline warm-up: program %016llx is missing from the shader cache; skipped",
                  (unsigned long long)entry.program);
    } else {
        w->bad++;
        warm_log_append(book_entry_id(entry), WARM_OUTCOME_BAD);
        LOG_W("gpu",
              "pipeline warm-up: compute pipeline of program %016llx not made (%s); not tried again for "
              "this driver",
              (unsigned long long)entry.program, status_name(status));
    }
}

static bool on_tick(void* context) {
    Warmup* w = (Warmup*)context;
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (w->window) {
        if (!w->shown && elapsed_ms(w) >= WARM_SHOW_AFTER_MS) {
            ShowWindow(w->window, SW_SHOWNORMAL);
            w->shown = true;
            w->title_finished = ~0u;
        }
        if (w->shown && w->title_finished != w->finished) {
            wchar_t title[256];
            progress_text(w, title, ARRAY_COUNT(title), true);
            SetWindowTextW(w->window, title);
            InvalidateRect(w->window, nullptr, FALSE);
            w->title_finished = w->finished;
        }
    }
    return !w->closed;
}

// --- the warm-up -------------------------------------------------------------------------------------

// Removes the lists of runs that ended while warming (only the warm log's owner warms: none is in use).
static void remove_stale_lists(const wchar_t* folder) {
    wchar_t pattern[MAX_PATH], path[MAX_PATH];
    _snwprintf(pattern, MAX_PATH, L"%swarm.*.list", folder);
    pattern[MAX_PATH - 1] = 0;
    WIN32_FIND_DATAW fd;
    HANDLE find = FindFirstFileW(pattern, &fd);
    if (find == INVALID_HANDLE_VALUE)
        return;
    do {
        _snwprintf(path, MAX_PATH, L"%s%s", folder, fd.cFileName);
        path[MAX_PATH - 1] = 0;
        DeleteFileW(path);
    } while (FindNextFileW(find, &fd));
    FindClose(find);
}

void pipeline_warmup_run(const wchar_t* display_name, const wchar_t* exe_path) {
    if (gpu_options().warp)
        return;                          // nothing to cache for the software rasterizer
    ID3D12Device* device = gpu_device(); // opens the shader cache and the pipeline book
    if (!device || !shader_cache_folder()[0])
        return;
    // What the driver's cache holds depends on the DXIL (the generation), the driver, and the executable:
    // drivers keep pipelines per executable path, while the shader cache is per title (another copy of
    // sludgemu with the same translator shares it, and finds the driver's cache cold).
    wchar_t exe[MAX_PATH];
    u32 exe_chars = 0;
    for (; exe_path[exe_chars] && exe_chars < MAX_PATH - 1; exe_chars++)
        exe[exe_chars] = towlower(exe_path[exe_chars]);
    u64 what[3] = {shader_cache_generation(), gpu_driver_fingerprint(),
                   book_hash(exe, exe_chars * sizeof(wchar_t))};
    u64 fingerprint = book_hash(what, sizeof(what));
    WarmSet done = {};
    if (!warm_log_open(shader_cache_folder(), fingerprint, &done)) {
        LOG_I("gpu", "pipeline warm-up: skipped (another sludgemu uses this shader cache)");
        return;
    }
    remove_stale_lists(shader_cache_folder());

    Warmup w = {};
    w.display_name = display_name && display_name[0] ? display_name : L"sludgemu";
    const PipelineBook* book = pipeline_book_hold();
    u32* order = (u32*)malloc(((usize)book->pipelines.count + 1) * sizeof(u32));
    u32 count = order ? book_warm_order(book, &done, order) : 0;
    w.entries = (BookPipeline*)malloc(((usize)count + 1) * sizeof(BookPipeline));
    WarmListEntry* list = (WarmListEntry*)malloc(((usize)count + 1) * sizeof(WarmListEntry));
    u32 dispatched = 0;
    for (u32 i = 0; w.entries && list && i < count; i++) {
        const BookPipeline& p = book->pipelines[order[i]];
        const BookSignature* s = book_find_signature(book, p.signature);
        w.entries[i] = p;
        list[i] = {p.program, p.code_size, book->blobs.data + s->offset, s->size};
        dispatched += (p.flags & BOOK_DISPATCHED) != 0;
    }
    wchar_t list_path[MAX_PATH];
    _snwprintf(list_path, MAX_PATH, L"%swarm.%lu.list", shader_cache_folder(), GetCurrentProcessId());
    list_path[MAX_PATH - 1] = 0;
    bool listed = count && w.entries && list &&
                  warm_list_write(list_path, shader_cache_root(), shader_cache_generation(),
                                  device->GetAdapterLuid(), list, count);
    u32 recorded = book->pipelines.count;
    pipeline_book_release();
    free(order);
    free(list);
    done.ids.release();
    if (!listed) {
        if (count)
            LOG_W("gpu", "pipeline warm-up: cannot write its list (error %lu); skipped", GetLastError());
        else if (recorded)
            LOG_I("gpu", "pipeline warm-up: all %u recorded compute pipelines are made for this driver",
                  recorded);
        free(w.entries);
        return; // the warm log stays open: the title's process notes the pipelines it makes
    }

    // Helpers on every core but two, as the shader workers' bursts: nothing else runs before the title.
    // At most one per WARM_MEMORY_PER_HELPER of RAM: the longest go first, so the first helpers all
    // start on the largest pipelines together, and the commit check only holds back helpers not
    // started yet.
    ShaderSchedule schedule = shader_programs_schedule();
    u32 processes = schedule.workers + schedule.burst_workers;
    MEMORYSTATUSEX memory = {sizeof(memory)};
    if (GlobalMemoryStatusEx(&memory) && memory.ullTotalPhys / WARM_MEMORY_PER_HELPER < processes)
        processes = (u32)(memory.ullTotalPhys / WARM_MEMORY_PER_HELPER);
    if (processes > count)
        processes = count;
    if (processes == 0)
        processes = 1;
    w.count = count;
    QueryPerformanceFrequency(&w.frequency);
    QueryPerformanceCounter(&w.start);
    LOG_I("gpu",
          "pipeline warm-up: making %u of %u recorded compute pipelines (%u dispatched before) for this "
          "driver in %u helper processes",
          count, recorded, dispatched, processes);
    g_warmup = &w;
    w.window = create_window();
    WarmPool pool = {};
    pool.exe = exe_path;
    pool.list = list_path;
    pool.count = count;
    pool.processes = processes;
    pool.batch = WARM_BATCH;
    pool.silence_ms = WARM_SILENCE_MS;
    pool.commit_headroom = WARM_COMMIT_HEADROOM;
    pool.done = on_done;
    pool.tick = on_tick;
    pool.context = &w;
    warm_pool_run(pool);
    if (w.window)
        DestroyWindow(w.window);
    g_warmup = nullptr;
    DeleteFileW(list_path);
    free(w.entries);
    LOG_I("gpu",
          "pipeline warm-up: %u made, %u failed, %u skipped (program not in the shader cache), %u for "
          "next run (device lost or out of memory), %u left; %.1f s",
          w.made, w.bad, w.skipped, w.later, count - w.finished, (f64)elapsed_ms(&w) / 1000.0);
    if (w.closed) {
        LOG_I("gpu", "pipeline warm-up: window closed; quitting");
        log_shutdown();
        ExitProcess(0);
    }
}
