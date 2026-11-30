// The pipeline book: what it takes to make a title's desktop compute pipelines again without the title,
// kept next to the shader cache's programs (in the same generation folder: the DXIL it refers to lives
// there), so that they can be made before the title starts (gpu/pipeline_warmup.h).
//
// Drivers keep compiled pipelines in disk caches of their own; making a pipeline once fills it, and
// making it again later (in any process of the same executable on the same driver) is quick. The
// title creates hundreds of compute pipelines at once and its dispatches wait for them, while the
// largest take the driver many seconds each: a cold driver cache stalls the title for minutes.
//
// One entry per desktop pipeline (the title pipeline's identity and its desktop root signature): the
// compute program's key in the shader cache, whether a dispatch used it, and the longest creation the
// driver took over it (the longest, not the last: a pipeline the driver has cached takes milliseconds,
// and the time that matters is what it costs once the cache is gone, after a driver update). Root
// signatures are stored once each, by the hash of their serialized form.
//
// The file is a log of records, appended to as entries are added or change (an entry's later records
// update it), each record checked, so that a tail torn by an interrupted write ends the log there and
// is cut off by the next run that owns the file. One process at a time owns it (appends); others read.
//
// Also here: the warm log, the entries made by helper processes for one driver (its fingerprint), so
// that each is made once per driver, and those that failed or hung are never tried again for it.

#pragma once

#include "common/array.h"
#include "common/types.h"

#define BOOK_DISPATCHED 1u // a dispatch used the pipeline

struct BookPipeline {
    u64 identity;  // the title pipeline's identity (its programs)
    u64 signature; // the desktop root signature: book_hash of its serialized form
    u64 program;   // the compute program's key in the shader cache (0: not known yet)
    u32 code_size; // the program's console code size (the shader cache checks it)
    u32 flags;     // BOOK_*
    u32 driver_ms; // the longest desktop pipeline creation measured
    u32 unused;
};

struct BookSignature {
    u64 hash;
    u32 offset; // in PipelineBook::blobs
    u32 size;
};

struct PipelineBook {
    Array<BookPipeline> pipelines;
    Array<BookSignature> signatures;
    Array<u8> blobs;
    // Open addressing over `pipelines` by identity: an entry's index + 1, 0 for free slots.
    u32* index;
    u32 index_size; // a power of two, at least twice the pipelines
};

u64 book_hash(const void* data, usize size);
// An entry's ID: its identity and signature together.
u64 book_entry_id(const BookPipeline& p);

void book_init(PipelineBook* book);
void book_free(PipelineBook* book);

const BookPipeline* book_find(const PipelineBook* book, u64 identity, u64 signature);
// The longest creation recorded for any entry of the identity (0: none).
u32 book_driver_ms(const PipelineBook* book, u64 identity);
const BookSignature* book_find_signature(const PipelineBook* book, u64 hash);

// What merging an entry would change.
enum BookChange : u32 {
    BOOK_CHANGE_NONE = 0,
    BOOK_CHANGE_NEW = 1,     // a new entry
    BOOK_CHANGE_PROGRAM = 2, // its program became known
    BOOK_CHANGE_FLAGS = 4,   // new flags
    BOOK_CHANGE_TIME = 8,    // a longer creation
};
// Merges `p` into its entry: flags are added, the time is the longer one, the program is taken when
// given. Returns what changed (without changing anything when `dry_run`).
u32 book_merge(PipelineBook* book, const BookPipeline& p, bool dry_run = false);
// Adds a root signature; false if known already.
bool book_add_signature(PipelineBook* book, u64 hash, const void* blob, u32 size);

// --- records ---
//
// A record: a kind and the payload's size, the payload, then a check of both seeded with the file's
// seed (the cache generation), so that records of another generation never read as valid.
#define BOOK_PIPELINE_RECORD_BYTES (8 + sizeof(BookPipeline) + 8)
#define BOOK_SIGNATURE_MAX         (64u << 10) // serialized root signatures are far smaller

usize book_signature_record_bytes(u32 blob_size);
// Write a record to `out` (sized by the above); return its size.
usize book_encode_pipeline(const BookPipeline& p, u64 seed, u8* out);
usize book_encode_signature(u64 hash, const void* blob, u32 size, u64 seed, u8* out);
// Merges the records in `data` into `book` up to the first that isn't whole and valid. Returns the size
// of the valid records.
usize book_decode(PipelineBook* book, const u8* data, usize size, u64 seed);

// --- warming ---

// Entries already made for the current driver, or never to be tried again for it.
struct WarmSet {
    Array<u64> ids; // entry IDs, sorted once read (warm_set_sort)
};

void warm_set_sort(WarmSet* set);
bool warm_set_has(const WarmSet* set, u64 id);

// The entries of `book` to make, as indices in the order to make them: entries with a program and a
// stored root signature that aren't in `done`. Those a dispatch used come first (a load waits for them),
// then the longest to create first (the long poles start early, the short ones fill in behind them).
// `out` holds as many as the book has entries. Returns the count.
u32 book_warm_order(const PipelineBook* book, const WarmSet* done, u32* out);

// The warm log: a header naming the driver (its fingerprint), then fixed-size records of entry IDs with
// what became of them.
enum WarmOutcome : u32 {
    WARM_OUTCOME_MADE = 1,
    WARM_OUTCOME_BAD = 2, // failed, crashed or hung its helper: never tried again for this driver
};

#define WARM_LOG_HEADER_BYTES 16
#define WARM_LOG_RECORD_BYTES 24

void warm_log_encode_header(u64 fingerprint, u8* out);
void warm_log_encode(u64 id, WarmOutcome outcome, u64 fingerprint, u8* out);
// Reads a warm log into `set`. Returns the size of its valid part: 0 when the header is missing or names
// another driver (the log starts over: everything is made again for the new driver).
usize warm_log_decode(const u8* data, usize size, u64 fingerprint, WarmSet* set);

// --- files ---
//
// The book file of the open shader cache generation. Opened with the shader cache; every call does
// nothing while it isn't open. Thread safe; appending writes the file, so callers keep it off threads
// titles wait for (background jobs, the warm-up before the title starts).

// Reads `folder`\pipelines.book (cut back to its valid records when this process owns it).
void pipeline_book_open(const wchar_t* folder, u64 generation);
void pipeline_book_close();

// The longest creation recorded for the identity (0: none).
u32 pipeline_book_driver_ms(u64 identity);
// Whether noting the root signature (`size` bytes serialized) would add it: false while the book isn't
// open, or for one too large to store.
bool pipeline_book_needs_signature(u64 hash, u32 size);
// Whether noting `p` would change the book (cheap: no file access).
bool pipeline_book_would_change(const BookPipeline& p);
// Merges `p` (and the root signature `blob`, if given and new) and appends what changed.
void pipeline_book_note(const BookPipeline& p, const void* blob, u32 blob_size);

// The book itself, for reading, while held (others' notes wait meanwhile).
const PipelineBook* pipeline_book_hold();
void pipeline_book_release();

// The warm log of `folder` for the driver `fingerprint`: false if another process owns it (it is warming
// or running the title with this cache). Fills `done` with what it holds (sorted). Kept open for the
// run: pipelines the title's process makes are made for this driver too.
bool warm_log_open(const wchar_t* folder, u64 fingerprint, WarmSet* done);
bool warm_log_append(u64 id, WarmOutcome outcome);
void warm_log_close();

// Whether the entry is made (or bad) for the driver of the open warm log; true while none is open
// (there is nothing to note then).
bool pipeline_warm_has(u64 id);
// This process made the entry's pipeline: the driver has it cached, so later runs on this driver
// don't make it again before the title starts.
void pipeline_warm_note(u64 id);
