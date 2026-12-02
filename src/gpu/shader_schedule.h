// How the shader workers share the machine with the title: how many there are, how much of them work
// nothing waits for may take, which job runs next, and how much memory compiles may hold at once. Kept
// free of threads and Windows calls so the decisions can be tested (tests/shader_schedule_test.cpp);
// gpu/shader_programs runs them.
//
// Background work (programs titles merely created, pipelines built ahead) yields to the title: it may
// take only part of the workers, so work the title needs always finds one free (a running compile
// can't be interrupted), it runs cheapest first, so most programs are cached early and the few huge
// ones (tens of seconds and about a gigabyte of compiler memory each) come last, and compiles start
// only while their estimated memory fits a budget. Work the title needs is never held back: it goes
// first, on every worker but the background ones' slots, and on the burst workers, which take nothing
// else. The title is stalled on a build while a title thread waits for one, or while a queue holds GPU
// work back until one is done (deferred dispatches, hle/d3d12/deferred_dispatch.h); background work
// keeps its slots then (no more, so the CPU isn't taken from the title for work it may never use).
// Compiles of work the title needs pass the memory budget only while a title thread is blocked on them (draws
// that skip what isn't built make it urgent without blocking, so urgent work alone may be many of the largest
// compiles at once).
//
// Title threads wait for what their draws need for a bounded time only (the wait budget below).

#pragma once

#include "common/types.h"

struct ShaderProgram;

#define SHADER_MAX_WORKERS 4
#define SHADER_MAX_THREADS 16 // workers and burst workers

// What the workers may use, derived from the machine.
struct ShaderSchedule {
    u32 workers;          // worker threads
    u32 background_slots; // background jobs running at once at most (fewer than `workers`)
    // More threads that take urgent work only: the driver takes seconds over the largest compute
    // pipelines, and a frame on a cold driver cache needs dozens of them at once (its dispatches are held
    // until they are made), which `workers` threads alone would build for minutes. They sleep while no
    // urgent work is queued, so they cost nothing the rest of the time.
    u32 burst_workers;
    u64 compile_budget; // estimated memory of the compiles running at once, in bytes
};

ShaderSchedule shader_schedule_for(u32 physical_cores, u64 physical_memory);

// The memory a compile of `hlsl_bytes` of HLSL is estimated to take at most.
u64 shader_compile_cost(u64 hlsl_bytes);

// Whether a compile estimated at `cost` may start while compiles estimated at `in_flight` run. Ones a
// title thread is `blocked` on always may; others while the sum fits the budget, or when no compile runs
// (one larger than the whole budget would otherwise never start), and only while the sum fits
// `commit_room`, the commit the system can spare (a budget sized from the machine's memory doesn't know
// what other processes and the title hold; running the system out of commit stops the title).
bool shader_compile_admitted(u64 in_flight, u64 cost, u64 budget, u64 commit_room, bool blocked);

// A job: a program to build, a program whose compile waited for memory, or a function to run.
struct ShaderJob {
    ShaderProgram* program;
    void (*run)(void* context);
    void* context;
};

// Added to graphics programs' cost (their code size) to queue them after every compute program, whose
// dispatches wait until they are built (programs are far smaller than this).
#define SHADER_GRAPHICS_COST_CLASS (1ull << 23)

// --- slow jobs ---
//
// Background jobs known to hold a worker for a second or more: desktop pipelines the driver took that
// long over before (gpu/pipeline_book.h; the driver's own cache makes most of them quick in later runs,
// but not after it is cleared or the driver updated). The few dozen largest, queued together, would hold
// every worker for minutes while the jobs behind them, most of which take milliseconds, wait (dispatches
// wait for those). So they take at most a quarter of the threads at once (at least one); one something
// waits for is urgent, as any other job. They are marked by SHADER_COST_SLOW in the cost they are
// queued at, and wait in a queue of their own.
#define SHADER_SLOW_JOB_MS 1000
#define SHADER_COST_SLOW   (1ull << 63)

// Slow jobs running at once at most, of `threads` (workers and burst workers).
u32 shader_slow_slots(u32 threads);

enum ShaderLane : u32 {
    LANE_NONE,   // no background job may start
    LANE_NORMAL, // the cheapest job of the normal queue
    LANE_SLOW,   // the cheapest slow job
};

// The queue the next background job comes from, by the cost of each one's cheapest job
// (shader_job_heap_top_cost, ~0 when empty): the cheaper, the slow one only while `slow_running` is
// below `slow_slots`. Equal costs go to the normal queue: its jobs end sooner.
ShaderLane shader_background_lane(u64 normal_top, u64 slow_top, u32 slow_running, u32 slow_slots);

// Background jobs in order of cost, cheapest first; equal costs in the order queued.
struct ShaderJobHeap {
    struct Entry {
        u64 order; // cost in the high bits, then a sequence number
        ShaderJob job;
    };
    Entry* entries;
    u32 count;
    u32 capacity;
    u64 sequence;
};

// `capacity` entries; false if out of memory.
bool shader_job_heap_init(ShaderJobHeap* heap, u32 capacity);
void shader_job_heap_free(ShaderJobHeap* heap);
// False if the heap is full.
bool shader_job_heap_push(ShaderJobHeap* heap, const ShaderJob& job, u64 cost);
// The cheapest job, or false if there is none.
bool shader_job_heap_peek(const ShaderJobHeap* heap, ShaderJob* job);
bool shader_job_heap_pop(ShaderJobHeap* heap, ShaderJob* job);
// The cheapest job's cost (capped, see shader_job_heap_push), or ~0 if there is none.
u64 shader_job_heap_top_cost(const ShaderJobHeap* heap);

// What the queues hold and run, for picking a worker's next job.
struct ShaderQueueState {
    u32 urgent_queued;      // jobs something waits for
    u32 background_queued;  // jobs nothing waits for yet
    u32 background_running; // background jobs (and compiles that waited for memory) running
    u32 background_slots;
    bool burst_worker; // the worker picking is one of the burst workers
    // The title is stalled on a build: a title thread is blocked on a program or pipeline, or a queue
    // holds GPU work back until a pipeline is made.
    bool title_waiting;
    bool compile_waiting;  // a translated program waits for memory to compile in
    u64 compile_cost;      // the cheapest such program's estimate
    u64 compile_in_flight; // the estimates of the compiles running
    u64 compile_budget;
    u64 commit_room; // the commit the system can spare for compiles nothing waits for
};

enum ShaderPick : u32 {
    PICK_NOTHING,    // sleep until something changes
    PICK_URGENT,     // the next urgent job
    PICK_BACKGROUND, // the cheapest background job
    PICK_COMPILE,    // the cheapest program waiting for memory, which now fits
};

// Urgent work first, on any thread. Burst workers take nothing else. Background work only on a free
// background slot, the same few whether or not the title is stalled on a build: it builds ahead what the
// title created and notes the pipeline book (stopped while stalled, it stopped for good during loads,
// where draws wait all the time), and the other workers and the burst workers are free for urgent work.
// Then a compile that waited for memory as soon as it fits (it was translated already, and what waits
// holds its HLSL), else the cheapest queued job.
ShaderPick shader_pick(const ShaderQueueState& s);

// --- the wait budget ---
//
// A draw or dispatch whose program or desktop pipeline isn't built yet waits for it: one pass of an
// effect left out looks broken, a late frame only late. But titles take a thread blocked for long for
// a hang (watchdogs stop the title after some seconds without frame progress), and the largest
// programs take seconds to compile, tens of seconds on a slow machine. So the wall time during which
// any title thread waits is budgeted, the way a token bucket meters a rate: a burst for the first
// sight of a scene, refilled at a share of the time passing. Waits that overlap draw on it once (they
// block the title once, not once each), so all threads waiting at once wait until the same deadline.
// Past it, the draw is skipped and what it needs stays urgent, ready a frame or a few later.
//
// Dispatches are never skipped. Compute work feeds other GPU work, not only pixels: indirect arguments,
// culled lists, tables of descriptors, state later frames build on. Work reading what a skipped dispatch
// didn't write takes stale memory for its input, which makes draws of hundreds of millions of vertices or
// reads through garbage descriptors: the GPU hangs or faults. Most don't wait for their desktop pipeline
// either: the queue holds them, and what follows them, until it is made (hle/d3d12/deferred_dispatch.h).
// What they wait for is their programs' translation (short), and the pipeline itself where a queue
// can't hold them (bundles, open queries): until built (SHADER_WAIT_NO_DEADLINE). Their waits drain the
// budget like the others (down to a floor of minus the burst), so draws wait less right after; compute
// programs are built ahead of the others to keep them short.
//
// Bounds for draws: a stall of draws alone (waits back to back) lasts at most BURST * SHARE / (SHARE - 1),
// 1.33 s with the values below, and over any stretch of time T draws wait at most BURST + T / SHARE (plus
// the wake-up latency of waits ending at their deadline, which is paid back). Rather than a cap per wait (a
// frame has many draws, recorded on several threads, each of which may wait) or a budget per frame (titles
// also record while they present nothing, as when they load), this bounds what watchdogs measure: wall time.

// A second: one hitch when a scene is first seen, with all its new pipelines drawn. Most desktop
// pipelines are made in tens of milliseconds and most programs in tens to hundreds.
#define SHADER_WAIT_BURST_US 1000000
// A quarter of the time passing: while the workers can't keep up, the title still runs three quarters
// of the time, and its frames miss only what isn't built.
#define SHADER_WAIT_REFILL_SHARE 4

struct ShaderWaitBudget {
    s64 balance_us; // waiting time left; below zero after dispatch waits or waits overran
    u64 stamp_us;   // when `balance_us` was brought up to date
    u32 waiters;    // waits running
};

// A full budget at `now_us` (microseconds on a monotonic clock).
void shader_wait_budget_init(ShaderWaitBudget* b, u64 now_us);
// A dispatch's wait has no deadline.
#define SHADER_WAIT_NO_DEADLINE (~0ull)

// A wait starts at `now_us`, for a dispatch or a draw: the time it may wait until, the same for every
// draw's wait running (nonzero; SHADER_WAIT_NO_DEADLINE for dispatches), and it counts as running until
// shader_wait_budget_end; or 0, the budget being spent, and the draw doesn't wait.
u64 shader_wait_budget_begin(ShaderWaitBudget* b, u64 now_us, bool dispatch);
// A wait shader_wait_budget_begin gave a deadline ends at `now_us`, at the deadline or before (or a
// little after: the overrun is paid back), or when the dispatch's build is done.
void shader_wait_budget_end(ShaderWaitBudget* b, u64 now_us);
