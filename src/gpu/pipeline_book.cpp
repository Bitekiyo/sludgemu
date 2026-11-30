#include "gpu/pipeline_book.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#include "common/log.h"

#define BOOK_MAGIC       0x42504c53u // "SLPB"
#define BOOK_FORMAT      1u
#define BOOK_FILE        L"pipelines.book"
#define WARM_MAGIC       0x57504c53u // "SLPW"
#define WARM_FORMAT      1u
#define WARM_FILE        L"warmed.log"
#define BOOK_MAX_FILE    (256u << 20) // nothing near this; a larger file is damaged
#define BOOK_MAX_ENTRIES (1u << 20)

enum BookRecordKind : u32 {
    RECORD_PIPELINE = 1,
    RECORD_SIGNATURE = 2,
};

static_assert(sizeof(BookPipeline) == 40, "book entry layout");

static u64 fnv(const void* data, usize size, u64 h) {
    const u8* p = (const u8*)data;
    for (usize i = 0; i < size; i++) {
        h ^= p[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

#define FNV_BASIS 0xcbf29ce484222325ull

u64 book_hash(const void* data, usize size) {
    return fnv(data, size, FNV_BASIS);
}

u64 book_entry_id(const BookPipeline& p) {
    u64 h = fnv(&p.identity, 8, FNV_BASIS);
    return fnv(&p.signature, 8, h);
}

// --- the book in memory ------------------------------------------------------------------------------

void book_init(PipelineBook* book) {
    book->pipelines = {};
    book->signatures = {};
    book->blobs = {};
    book->index = nullptr;
    book->index_size = 0;
}

void book_free(PipelineBook* book) {
    book->pipelines.release();
    book->signatures.release();
    book->blobs.release();
    free(book->index);
    book->index = nullptr;
    book->index_size = 0;
}

static u32 home_slot(const PipelineBook* book, u64 identity) {
    return (u32)(identity ^ identity >> 32) & (book->index_size - 1);
}

// Entries of one identity sit in the probe sequence from its home slot: found by walking it to a free
// slot. The index is never full (kept at most half used).
static void index_insert(PipelineBook* book, u32 entry) {
    u32 slot = home_slot(book, book->pipelines[entry].identity);
    while (book->index[slot])
        slot = (slot + 1) & (book->index_size - 1);
    book->index[slot] = entry + 1;
}

static void grow_index(PipelineBook* book) {
    u32 size = book->index_size ? book->index_size * 2 : 256;
    while (size < book->pipelines.count * 2 + 2)
        size *= 2;
    u32* index = (u32*)calloc(size, sizeof(u32));
    if (!index)
        FATAL("out of memory for the pipeline book index");
    free(book->index);
    book->index = index;
    book->index_size = size;
    for (u32 i = 0; i < book->pipelines.count; i++)
        index_insert(book, i);
}

static s64 find_entry(const PipelineBook* book, u64 identity, u64 signature) {
    if (!book->index_size)
        return -1;
    for (u32 slot = home_slot(book, identity); book->index[slot];
         slot = (slot + 1) & (book->index_size - 1)) {
        const BookPipeline& p = book->pipelines[book->index[slot] - 1];
        if (p.identity == identity && p.signature == signature)
            return book->index[slot] - 1;
    }
    return -1;
}

const BookPipeline* book_find(const PipelineBook* book, u64 identity, u64 signature) {
    s64 i = find_entry(book, identity, signature);
    return i < 0 ? nullptr : &book->pipelines[(u32)i];
}

u32 book_driver_ms(const PipelineBook* book, u64 identity) {
    u32 ms = 0;
    if (!book->index_size)
        return 0;
    for (u32 slot = home_slot(book, identity); book->index[slot];
         slot = (slot + 1) & (book->index_size - 1)) {
        const BookPipeline& p = book->pipelines[book->index[slot] - 1];
        if (p.identity == identity && p.driver_ms > ms)
            ms = p.driver_ms;
    }
    return ms;
}

const BookSignature* book_find_signature(const PipelineBook* book, u64 hash) {
    // Titles have tens of root signatures, a few hundred with inline sampler variants: a scan is enough.
    for (u32 i = 0; i < book->signatures.count; i++)
        if (book->signatures[i].hash == hash)
            return &book->signatures[i];
    return nullptr;
}

u32 book_merge(PipelineBook* book, const BookPipeline& p, bool dry_run) {
    s64 found = find_entry(book, p.identity, p.signature);
    if (found < 0) {
        if (dry_run)
            return BOOK_CHANGE_NEW;
        if (book->pipelines.count >= BOOK_MAX_ENTRIES)
            return BOOK_CHANGE_NONE;
        BookPipeline entry = p;
        entry.unused = 0;
        book->pipelines.push(entry);
        if (book->pipelines.count * 2 > book->index_size)
            grow_index(book);
        else
            index_insert(book, book->pipelines.count - 1);
        return BOOK_CHANGE_NEW;
    }
    BookPipeline& e = book->pipelines[(u32)found];
    u32 change = BOOK_CHANGE_NONE;
    if (p.program && (p.program != e.program || p.code_size != e.code_size))
        change |= BOOK_CHANGE_PROGRAM;
    if (p.flags & ~e.flags)
        change |= BOOK_CHANGE_FLAGS;
    if (p.driver_ms > e.driver_ms)
        change |= BOOK_CHANGE_TIME;
    if (dry_run)
        return change;
    if (change & BOOK_CHANGE_PROGRAM) {
        e.program = p.program;
        e.code_size = p.code_size;
    }
    e.flags |= p.flags;
    if (p.driver_ms > e.driver_ms)
        e.driver_ms = p.driver_ms;
    return change;
}

bool book_add_signature(PipelineBook* book, u64 hash, const void* blob, u32 size) {
    if (!size || size > BOOK_SIGNATURE_MAX || book_find_signature(book, hash))
        return false;
    BookSignature s = {hash, book->blobs.count, size};
    memcpy(book->blobs.grow(size), blob, size);
    book->signatures.push(s);
    return true;
}

// --- records -----------------------------------------------------------------------------------------

static u64 record_check(u32 kind, u32 size, const u8* payload, u64 seed) {
    u32 head[2] = {kind, size};
    u64 h = fnv(head, sizeof(head), FNV_BASIS ^ seed);
    return fnv(payload, size, h);
}

static usize encode_record(u32 kind, const void* payload, u32 size, u64 seed, u8* out) {
    u32 head[2] = {kind, size};
    memcpy(out, head, 8);
    memcpy(out + 8, payload, size);
    u64 check = record_check(kind, size, out + 8, seed);
    memcpy(out + 8 + size, &check, 8);
    return 16 + (usize)size;
}

usize book_signature_record_bytes(u32 blob_size) {
    return 16 + 8 + (usize)blob_size;
}

usize book_encode_pipeline(const BookPipeline& p, u64 seed, u8* out) {
    BookPipeline clean = p;
    clean.unused = 0;
    return encode_record(RECORD_PIPELINE, &clean, sizeof(clean), seed, out);
}

usize book_encode_signature(u64 hash, const void* blob, u32 size, u64 seed, u8* out) {
    // The payload is the hash, then the blob; written in place to avoid a copy of the blob.
    u32 head[2] = {RECORD_SIGNATURE, 8 + size};
    memcpy(out, head, 8);
    memcpy(out + 8, &hash, 8);
    memcpy(out + 16, blob, size);
    u64 check = record_check(RECORD_SIGNATURE, 8 + size, out + 8, seed);
    memcpy(out + 16 + size, &check, 8);
    return book_signature_record_bytes(size);
}

usize book_decode(PipelineBook* book, const u8* data, usize size, u64 seed) {
    usize at = 0;
    while (size - at >= 16) {
        u32 head[2];
        memcpy(head, data + at, 8);
        u32 kind = head[0], payload = head[1];
        if (payload > size - at - 16)
            break; // a record cut short
        u64 check;
        memcpy(&check, data + at + 8 + payload, 8);
        if (check != record_check(kind, payload, data + at + 8, seed))
            break;
        const u8* p = data + at + 8;
        if (kind == RECORD_PIPELINE && payload == sizeof(BookPipeline)) {
            BookPipeline entry;
            memcpy(&entry, p, sizeof(entry));
            book_merge(book, entry);
        } else if (kind == RECORD_SIGNATURE && payload > 8) {
            u64 hash;
            memcpy(&hash, p, 8);
            book_add_signature(book, hash, p + 8, payload - 8);
        } else {
            break; // a kind this format doesn't have: damage
        }
        at += 16 + (usize)payload;
    }
    return at;
}

// --- warming -----------------------------------------------------------------------------------------

static int compare_u64(const void* a, const void* b) {
    u64 x = *(const u64*)a, y = *(const u64*)b;
    return x < y ? -1 : x > y;
}

void warm_set_sort(WarmSet* set) {
    if (set->ids.count)
        qsort(set->ids.data, set->ids.count, sizeof(u64), compare_u64);
}

bool warm_set_has(const WarmSet* set, u64 id) {
    return set->ids.count && bsearch(&id, set->ids.data, set->ids.count, sizeof(u64), compare_u64);
}

static const PipelineBook* g_order_book; // qsort takes no context

static int compare_warm(const void* a, const void* b) {
    u32 i = *(const u32*)a, k = *(const u32*)b;
    const BookPipeline& x = g_order_book->pipelines[i];
    const BookPipeline& y = g_order_book->pipelines[k];
    bool dx = (x.flags & BOOK_DISPATCHED) != 0, dy = (y.flags & BOOK_DISPATCHED) != 0;
    if (dx != dy)
        return dx ? -1 : 1;
    if (x.driver_ms != y.driver_ms)
        return x.driver_ms > y.driver_ms ? -1 : 1;
    return i < k ? -1 : i > k; // the order they were first recorded in
}

u32 book_warm_order(const PipelineBook* book, const WarmSet* done, u32* out) {
    u32 count = 0;
    for (u32 i = 0; i < book->pipelines.count; i++) {
        const BookPipeline& p = book->pipelines[i];
        if (p.program && book_find_signature(book, p.signature) && !warm_set_has(done, book_entry_id(p)))
            out[count++] = i;
    }
    // Only ever sorted by the thread warming before the title starts.
    g_order_book = book;
    if (count)
        qsort(out, count, sizeof(u32), compare_warm);
    g_order_book = nullptr;
    return count;
}

struct WarmRecord {
    u64 id;
    u32 outcome;
    u32 unused;
    u64 check;
};

static_assert(sizeof(WarmRecord) == WARM_LOG_RECORD_BYTES, "warm log record layout");

void warm_log_encode_header(u64 fingerprint, u8* out) {
    u32 head[2] = {WARM_MAGIC, WARM_FORMAT};
    memcpy(out, head, 8);
    memcpy(out + 8, &fingerprint, 8);
}

void warm_log_encode(u64 id, WarmOutcome outcome, u64 fingerprint, u8* out) {
    WarmRecord r = {id, outcome, 0, 0};
    r.check = fnv(&r, 16, FNV_BASIS ^ fingerprint);
    memcpy(out, &r, sizeof(r));
}

usize warm_log_decode(const u8* data, usize size, u64 fingerprint, WarmSet* set) {
    u8 header[WARM_LOG_HEADER_BYTES];
    warm_log_encode_header(fingerprint, header);
    if (size < sizeof(header) || memcmp(data, header, sizeof(header)) != 0)
        return 0;
    usize at = sizeof(header);
    for (; size - at >= sizeof(WarmRecord); at += sizeof(WarmRecord)) {
        WarmRecord r;
        memcpy(&r, data + at, sizeof(r));
        if (r.check != fnv(&r, 16, FNV_BASIS ^ fingerprint) ||
            (r.outcome != WARM_OUTCOME_MADE && r.outcome != WARM_OUTCOME_BAD))
            break;
        set->ids.push(r.id);
    }
    return at;
}

// --- files -------------------------------------------------------------------------------------------

// The book and the warm log: in memory under `lock` (held briefly, never across file access), their
// files appended to under `file_lock` (only by background work, and the warm-up before titles start).
static struct {
    bool open;
    u64 generation;
    PipelineBook book;
    SRWLOCK lock;
    HANDLE file; // INVALID_HANDLE_VALUE: read only, or no file
    SRWLOCK file_lock;
    HANDLE warm; // the warm log, or INVALID_HANDLE_VALUE
    u64 warm_fingerprint;
    WarmSet warm_done;     // what it held when opened (sorted)
    Array<u64> warm_added; // what this process added since
} g_book = {false, 0, {}, SRWLOCK_INIT, INVALID_HANDLE_VALUE, SRWLOCK_INIT, INVALID_HANDLE_VALUE, 0, {}, {}};

// Reads all of `f` (malloc'ed, *size bytes), or nullptr.
static u8* read_all(HANDLE f, usize* size) {
    LARGE_INTEGER length;
    if (!GetFileSizeEx(f, &length) || length.QuadPart < 0 || length.QuadPart > BOOK_MAX_FILE)
        return nullptr;
    *size = (usize)length.QuadPart;
    u8* data = (u8*)malloc(*size ? *size : 1);
    DWORD read = 0;
    LARGE_INTEGER start = {};
    if (!data || !SetFilePointerEx(f, start, nullptr, FILE_BEGIN) ||
        (*size && (!ReadFile(f, data, (DWORD)*size, &read, nullptr) || read != *size))) {
        free(data);
        return nullptr;
    }
    return data;
}

static bool write_all(HANDLE f, const void* data, usize size) {
    DWORD written = 0;
    return WriteFile(f, data, (DWORD)size, &written, nullptr) && written == size;
}

// Appends `data` whole or not at all: a write that fails partway (a full disk) is cut off again, so that
// the records appended after it aren't lost behind a torn one when the file is next read.
static bool append(HANDLE f, const void* data, usize size) {
    LARGE_INTEGER zero = {}, end;
    if (!SetFilePointerEx(f, zero, &end, FILE_END))
        return false;
    if (write_all(f, data, size))
        return true;
    DWORD error = GetLastError();
    if (SetFilePointerEx(f, end, nullptr, FILE_BEGIN))
        SetEndOfFile(f);
    SetLastError(error);
    return false;
}

// Cuts `f` back to `valid` bytes and leaves the file pointer there; with `header` (and `valid` 0), the
// file starts over with it.
static bool cut_back(HANDLE f, usize valid, const u8* header, usize header_size) {
    LARGE_INTEGER at;
    at.QuadPart = (LONGLONG)valid;
    if (!SetFilePointerEx(f, at, nullptr, FILE_BEGIN) || !SetEndOfFile(f))
        return false;
    return valid || write_all(f, header, header_size);
}

static void book_header(u64 generation, u8* out) {
    u32 head[2] = {BOOK_MAGIC, BOOK_FORMAT};
    memcpy(out, head, 8);
    memcpy(out + 8, &generation, 8);
}

void pipeline_book_open(const wchar_t* folder, u64 generation) {
    pipeline_book_close();
    wchar_t path[MAX_PATH];
    _snwprintf(path, MAX_PATH, L"%s%s", folder, BOOK_FILE);
    path[MAX_PATH - 1] = 0;
    // The first process owns it; a second one running meanwhile reads what it can and adds nothing.
    HANDLE f = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    bool owner = f != INVALID_HANDLE_VALUE;
    if (!owner)
        f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                        FILE_ATTRIBUTE_NORMAL, nullptr);
    AcquireSRWLockExclusive(&g_book.lock);
    book_init(&g_book.book);
    g_book.generation = generation;
    g_book.open = true;
    usize size = 0;
    u8* data = f != INVALID_HANDLE_VALUE ? read_all(f, &size) : nullptr;
    u8 header[16];
    book_header(generation, header);
    usize valid = 0;
    if (data && size >= sizeof(header) && memcmp(data, header, sizeof(header)) == 0)
        valid = sizeof(header) +
                book_decode(&g_book.book, data + sizeof(header), size - sizeof(header), generation);
    u32 entries = g_book.book.pipelines.count;
    ReleaseSRWLockExclusive(&g_book.lock);
    free(data);
    if (owner && !cut_back(f, valid, header, sizeof(header))) {
        CloseHandle(f);
        f = INVALID_HANDLE_VALUE;
        owner = false;
    }
    if (!owner && f != INVALID_HANDLE_VALUE) {
        CloseHandle(f);
        f = INVALID_HANDLE_VALUE;
    }
    g_book.file = f;
    if (valid && valid < size)
        LOG_W("gpu", "pipeline book: a damaged or unfinished tail of %llu bytes cut off",
              (unsigned long long)(size - valid));
    LOG_I("gpu", "pipeline book: %u desktop compute pipelines recorded%s", entries,
          owner ? "" : " (read only: another sludgemu uses this shader cache)");
}

void pipeline_book_close() {
    warm_log_close();
    AcquireSRWLockExclusive(&g_book.file_lock);
    if (g_book.file != INVALID_HANDLE_VALUE)
        CloseHandle(g_book.file);
    g_book.file = INVALID_HANDLE_VALUE;
    ReleaseSRWLockExclusive(&g_book.file_lock);
    AcquireSRWLockExclusive(&g_book.lock);
    if (g_book.open)
        book_free(&g_book.book);
    g_book.open = false;
    ReleaseSRWLockExclusive(&g_book.lock);
}

u32 pipeline_book_driver_ms(u64 identity) {
    AcquireSRWLockShared(&g_book.lock);
    u32 ms = g_book.open ? book_driver_ms(&g_book.book, identity) : 0;
    ReleaseSRWLockShared(&g_book.lock);
    return ms;
}

bool pipeline_book_needs_signature(u64 hash, u32 size) {
    if (!size || size > BOOK_SIGNATURE_MAX)
        return false;
    AcquireSRWLockShared(&g_book.lock);
    bool needed = g_book.open && !book_find_signature(&g_book.book, hash);
    ReleaseSRWLockShared(&g_book.lock);
    return needed;
}

bool pipeline_book_would_change(const BookPipeline& p) {
    // Merging into a copy would cost more than asking under the shared lock.
    AcquireSRWLockShared(&g_book.lock);
    bool change = g_book.open && book_merge(&g_book.book, p, true) != BOOK_CHANGE_NONE;
    ReleaseSRWLockShared(&g_book.lock);
    return change;
}

void pipeline_book_note(const BookPipeline& p, const void* blob, u32 blob_size) {
    // One note at a time from merging to writing: the note that adds a root signature writes its record
    // before any other note can write an entry naming it (an entry stored without its signature would
    // never be made before titles start: later notes see nothing new to write).
    AcquireSRWLockExclusive(&g_book.file_lock);
    AcquireSRWLockExclusive(&g_book.lock);
    if (!g_book.open) {
        ReleaseSRWLockExclusive(&g_book.lock);
        ReleaseSRWLockExclusive(&g_book.file_lock);
        return;
    }
    bool new_signature = blob && book_add_signature(&g_book.book, p.signature, blob, blob_size);
    u32 change = book_merge(&g_book.book, p);
    // The record carries the merged entry. Appends from several threads may land out of order, which
    // loses nothing: reading merges an entry's records as this does (flags added, the longest time).
    const BookPipeline* merged = book_find(&g_book.book, p.identity, p.signature);
    BookPipeline entry = merged ? *merged : p;
    u64 seed = g_book.generation;
    ReleaseSRWLockExclusive(&g_book.lock);
    u8* records = nullptr;
    if ((new_signature || change != BOOK_CHANGE_NONE) && g_book.file != INVALID_HANDLE_VALUE) {
        usize size =
            (new_signature ? book_signature_record_bytes(blob_size) : 0) + BOOK_PIPELINE_RECORD_BYTES;
        records = (u8*)malloc(size);
    }
    if (records) {
        usize at = 0;
        if (new_signature)
            at += book_encode_signature(p.signature, blob, blob_size, seed, records);
        at += book_encode_pipeline(entry, seed, records + at);
        // The signature goes with the entry in one write: an entry is never stored without it.
        if (!append(g_book.file, records, at))
            LOG_W_ONCE("gpu", "pipeline book: cannot append (error %lu); later runs know fewer pipelines",
                       GetLastError());
    }
    ReleaseSRWLockExclusive(&g_book.file_lock);
    free(records);
}

const PipelineBook* pipeline_book_hold() {
    AcquireSRWLockShared(&g_book.lock);
    return &g_book.book;
}

void pipeline_book_release() {
    ReleaseSRWLockShared(&g_book.lock);
}

bool warm_log_open(const wchar_t* folder, u64 fingerprint, WarmSet* done) {
    warm_log_close();
    done->ids.clear();
    wchar_t path[MAX_PATH];
    _snwprintf(path, MAX_PATH, L"%s%s", folder, WARM_FILE);
    path[MAX_PATH - 1] = 0;
    HANDLE f = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        return false;
    usize size = 0;
    u8* data = read_all(f, &size);
    usize valid = data ? warm_log_decode(data, size, fingerprint, done) : 0;
    free(data);
    warm_set_sort(done);
    u8 header[WARM_LOG_HEADER_BYTES];
    warm_log_encode_header(fingerprint, header);
    if (!cut_back(f, valid, header, sizeof(header))) {
        CloseHandle(f);
        return false;
    }
    AcquireSRWLockExclusive(&g_book.lock);
    g_book.warm = f;
    g_book.warm_fingerprint = fingerprint;
    g_book.warm_done.ids.clear();
    for (u32 i = 0; i < done->ids.count; i++)
        g_book.warm_done.ids.push(done->ids[i]);
    g_book.warm_added.clear();
    ReleaseSRWLockExclusive(&g_book.lock);
    return true;
}

static bool warm_known(u64 id) {
    if (warm_set_has(&g_book.warm_done, id))
        return true;
    // What this process adds: about as many as the title has compute pipelines, each looked up once.
    for (u32 i = 0; i < g_book.warm_added.count; i++)
        if (g_book.warm_added[i] == id)
            return true;
    return false;
}

bool warm_log_append(u64 id, WarmOutcome outcome) {
    AcquireSRWLockExclusive(&g_book.lock);
    bool open = g_book.warm != INVALID_HANDLE_VALUE;
    if (open && !warm_known(id))
        g_book.warm_added.push(id);
    u8 record[WARM_LOG_RECORD_BYTES];
    warm_log_encode(id, outcome, g_book.warm_fingerprint, record);
    ReleaseSRWLockExclusive(&g_book.lock);
    if (!open)
        return false;
    AcquireSRWLockExclusive(&g_book.file_lock);
    bool ok = g_book.warm != INVALID_HANDLE_VALUE && append(g_book.warm, record, sizeof(record));
    ReleaseSRWLockExclusive(&g_book.file_lock);
    return ok;
}

void warm_log_close() {
    AcquireSRWLockExclusive(&g_book.file_lock);
    AcquireSRWLockExclusive(&g_book.lock);
    if (g_book.warm != INVALID_HANDLE_VALUE)
        CloseHandle(g_book.warm);
    g_book.warm = INVALID_HANDLE_VALUE;
    g_book.warm_done.ids.release();
    g_book.warm_added.release();
    ReleaseSRWLockExclusive(&g_book.lock);
    ReleaseSRWLockExclusive(&g_book.file_lock);
}

bool pipeline_warm_has(u64 id) {
    AcquireSRWLockShared(&g_book.lock);
    bool has = g_book.warm == INVALID_HANDLE_VALUE || warm_known(id);
    ReleaseSRWLockShared(&g_book.lock);
    return has;
}

void pipeline_warm_note(u64 id) {
    if (!pipeline_warm_has(id))
        warm_log_append(id, WARM_OUTCOME_MADE);
}
