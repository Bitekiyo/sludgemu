// The pipeline book: records round trip and merge, a torn tail ends the log (and is cut off), records of
// another generation don't count, entries to warm come in the right order, and the warm log starts over
// for another driver.

#include <stdlib.h>
#include <string.h>
#include <windows.h>

#include "gpu/pipeline_book.h"
#include "test.h"

static BookPipeline entry(u64 identity, u64 signature, u64 program, u32 flags, u32 ms) {
    BookPipeline p = {};
    p.identity = identity;
    p.signature = signature;
    p.program = program;
    p.code_size = (u32)program * 4;
    p.flags = flags;
    p.driver_ms = ms;
    return p;
}

static void test_merge() {
    PipelineBook b;
    book_init(&b);
    CHECK(book_merge(&b, entry(1, 10, 0, BOOK_DISPATCHED, 0)) == BOOK_CHANGE_NEW); // dispatched before built
    CHECK(book_merge(&b, entry(1, 10, 100, 0, 5000), true) == (BOOK_CHANGE_PROGRAM | BOOK_CHANGE_TIME));
    CHECK(book_find(&b, 1, 10)->program == 0); // a dry run changes nothing
    CHECK(book_merge(&b, entry(1, 10, 100, 0, 5000)) == (BOOK_CHANGE_PROGRAM | BOOK_CHANGE_TIME));
    const BookPipeline* p = book_find(&b, 1, 10);
    CHECK(p && p->program == 100 && p->code_size == 400 && p->flags == BOOK_DISPATCHED &&
          p->driver_ms == 5000);
    // A quicker creation (the driver had it cached) keeps the longest; nothing new, nothing to write.
    CHECK(book_merge(&b, entry(1, 10, 100, 0, 3)) == BOOK_CHANGE_NONE);
    CHECK(book_find(&b, 1, 10)->driver_ms == 5000);
    // The same identity with another root signature is another entry; the identity's time is the longest.
    CHECK(book_merge(&b, entry(1, 11, 100, 0, 7000)) == BOOK_CHANGE_NEW);
    CHECK(book_driver_ms(&b, 1) == 7000);
    CHECK(book_driver_ms(&b, 2) == 0);
    // Enough entries to grow the index several times, all still found.
    for (u32 i = 0; i < 2000; i++)
        book_merge(&b, entry(1000 + i * 977, 10, 1 + i, 0, i));
    bool all = true;
    for (u32 i = 0; i < 2000; i++) {
        const BookPipeline* q = book_find(&b, 1000 + i * 977, 10);
        all &= q && q->program == 1 + i && q->driver_ms == i;
    }
    CHECK(all);
    CHECK(book_find(&b, 1, 10)->driver_ms == 5000);
    book_free(&b);
}

static void test_records() {
    const u64 gen = 0x1234567890ull;
    u8 blob[100];
    for (u32 i = 0; i < sizeof(blob); i++)
        blob[i] = (u8)(i * 3);
    u8 data[4096];
    usize size = 0;
    size += book_encode_signature(77, blob, sizeof(blob), gen, data + size);
    size += book_encode_pipeline(entry(5, 77, 50, 0, 1200), gen, data + size);
    size += book_encode_pipeline(entry(6, 77, 60, 0, 30), gen, data + size);
    size += book_encode_pipeline(entry(5, 77, 50, BOOK_DISPATCHED, 0), gen, data + size); // an update
    usize whole = size;

    PipelineBook b;
    book_init(&b);
    CHECK(book_decode(&b, data, size, gen) == whole);
    CHECK(b.pipelines.count == 2);
    const BookPipeline* p = book_find(&b, 5, 77);
    CHECK(p && p->flags == BOOK_DISPATCHED && p->driver_ms == 1200 && p->program == 50);
    const BookSignature* s = book_find_signature(&b, 77);
    CHECK(s && s->size == sizeof(blob) && memcmp(b.blobs.data + s->offset, blob, sizeof(blob)) == 0);
    book_free(&b);

    // A torn tail: every cut ends the log at the last whole record.
    usize ends[] = {book_signature_record_bytes(sizeof(blob)),
                    book_signature_record_bytes(sizeof(blob)) + BOOK_PIPELINE_RECORD_BYTES};
    for (usize cut = 1; cut < 40; cut += 3) {
        book_init(&b);
        usize valid = book_decode(&b, data, whole - cut, gen);
        CHECK(valid == ends[0] + 2 * BOOK_PIPELINE_RECORD_BYTES);
        book_free(&b);
    }
    book_init(&b);
    CHECK(book_decode(&b, data, ends[1] - 5, gen) == ends[0]);
    CHECK(b.pipelines.count == 0 && b.signatures.count == 1);
    book_free(&b);
    // A flipped byte inside a record ends the log before it.
    data[ends[0] + 20] ^= 0x40;
    book_init(&b);
    CHECK(book_decode(&b, data, whole, gen) == ends[0]);
    book_free(&b);
    data[ends[0] + 20] ^= 0x40;
    // Another generation's records are not valid.
    book_init(&b);
    CHECK(book_decode(&b, data, whole, gen + 1) == 0);
    CHECK(b.pipelines.count == 0);
    book_free(&b);
}

static void test_warm_order() {
    PipelineBook b;
    book_init(&b);
    u8 blob[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    book_add_signature(&b, 10, blob, sizeof(blob));
    book_merge(&b, entry(1, 10, 101, 0, 50));                 // 0
    book_merge(&b, entry(2, 10, 102, 0, 9000));               // 1: the longest
    book_merge(&b, entry(3, 10, 103, BOOK_DISPATCHED, 20));   // 2: dispatched, short
    book_merge(&b, entry(4, 10, 0, BOOK_DISPATCHED, 0));      // 3: no program yet: skipped
    book_merge(&b, entry(5, 99, 105, 0, 99999));              // 4: its signature isn't stored: skipped
    book_merge(&b, entry(6, 10, 106, BOOK_DISPATCHED, 4000)); // 5: dispatched, long
    book_merge(&b, entry(7, 10, 107, 0, 50));                 // 6: ties with 0: recorded later, after it
    book_merge(&b, entry(8, 10, 108, 0, 700));                // 7: made already for this driver

    WarmSet done = {};
    done.ids.push(book_entry_id(*book_find(&b, 8, 10)));
    warm_set_sort(&done);
    u32 order[16];
    u32 n = book_warm_order(&b, &done, order);
    u32 expected[] = {5, 2, 1, 0, 6};
    CHECK(n == ARRAY_COUNT(expected));
    CHECK(n == ARRAY_COUNT(expected) && memcmp(order, expected, sizeof(expected)) == 0);
    done.ids.release();
    book_free(&b);
}

static void test_warm_log() {
    const u64 driver_a = 0xAAAA, driver_b = 0xBBBB;
    u8 data[WARM_LOG_HEADER_BYTES + 3 * WARM_LOG_RECORD_BYTES];
    warm_log_encode_header(driver_a, data);
    warm_log_encode(111, WARM_OUTCOME_MADE, driver_a, data + 16);
    warm_log_encode(222, WARM_OUTCOME_BAD, driver_a, data + 16 + 24);
    warm_log_encode(333, WARM_OUTCOME_MADE, driver_a, data + 16 + 48);

    WarmSet set = {};
    CHECK(warm_log_decode(data, sizeof(data), driver_a, &set) == sizeof(data));
    warm_set_sort(&set);
    CHECK(warm_set_has(&set, 111) && warm_set_has(&set, 222) && warm_set_has(&set, 333));
    CHECK(!warm_set_has(&set, 444));
    set.ids.release();
    // Torn: the last record cut short.
    CHECK(warm_log_decode(data, sizeof(data) - 3, driver_a, &set) == 16 + 48);
    CHECK(set.ids.count == 2);
    set.ids.release();
    // Another driver: nothing counts, everything is made again.
    CHECK(warm_log_decode(data, sizeof(data), driver_b, &set) == 0);
    CHECK(set.ids.count == 0);
    set.ids.release();
}

static void remove_folder(const wchar_t* dir) {
    wchar_t pattern[MAX_PATH], path[MAX_PATH];
    _snwprintf(pattern, MAX_PATH, L"%s*", dir);
    WIN32_FIND_DATAW fd;
    HANDLE find = FindFirstFileW(pattern, &fd);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                continue;
            _snwprintf(path, MAX_PATH, L"%s%s", dir, fd.cFileName);
            DeleteFileW(path);
        } while (FindNextFileW(find, &fd));
        FindClose(find);
    }
    RemoveDirectoryW(dir);
}

static void append_bytes(const wchar_t* path, const void* data, u32 size) {
    HANDLE f = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                           0, nullptr);
    CHECK(f != INVALID_HANDLE_VALUE);
    DWORD n = 0;
    WriteFile(f, data, size, &n, nullptr);
    CloseHandle(f);
}

// The files: notes survive a reopen, a torn tail is cut off and appends continue after the last good
// record, and the warm log starts over for another driver.
static void test_files() {
    wchar_t temp[MAX_PATH], folder[MAX_PATH], book_path[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    _snwprintf(folder, MAX_PATH, L"%ssludgemu_book_test_%lu\\", temp, GetCurrentProcessId());
    remove_folder(folder);
    CHECK(CreateDirectoryW(folder, nullptr));
    _snwprintf(book_path, MAX_PATH, L"%spipelines.book", folder);
    const u64 gen = 0x5150;
    u8 blob[40] = {9, 8, 7};

    pipeline_book_open(folder, gen);
    BookPipeline a = entry(1, book_hash(blob, sizeof(blob)), 11, 0, 2500);
    CHECK(pipeline_book_would_change(a));
    CHECK(pipeline_book_needs_signature(a.signature, sizeof(blob)));
    pipeline_book_note(a, blob, sizeof(blob));
    CHECK(!pipeline_book_would_change(a));
    CHECK(!pipeline_book_needs_signature(a.signature, sizeof(blob)));
    BookPipeline dispatched = a;
    dispatched.flags = BOOK_DISPATCHED;
    dispatched.driver_ms = 0;
    pipeline_book_note(dispatched, nullptr, 0);
    pipeline_book_close();

    pipeline_book_open(folder, gen);
    CHECK(pipeline_book_driver_ms(1) == 2500);
    const PipelineBook* b = pipeline_book_hold();
    const BookPipeline* p = book_find(b, 1, a.signature);
    CHECK(p && p->flags == BOOK_DISPATCHED && p->program == 11);
    pipeline_book_release();
    pipeline_book_close();

    u8 junk[30];
    memset(junk, 0x5A, sizeof(junk));
    append_bytes(book_path, junk, sizeof(junk)); // an interrupted append
    pipeline_book_open(folder, gen);
    pipeline_book_note(entry(2, a.signature, 22, 0, 40), nullptr, 0);
    pipeline_book_close();
    pipeline_book_open(folder, gen);
    CHECK(pipeline_book_driver_ms(1) == 2500 && pipeline_book_driver_ms(2) == 40);
    pipeline_book_close();
    // Another generation: the book starts over.
    pipeline_book_open(folder, gen + 1);
    CHECK(pipeline_book_driver_ms(1) == 0);
    CHECK(!pipeline_book_needs_signature(1, BOOK_SIGNATURE_MAX + 1)); // too large to store
    pipeline_book_close();
    CHECK(!pipeline_book_needs_signature(1, sizeof(blob))); // no book open: nothing to note

    WarmSet done = {};
    CHECK(warm_log_open(folder, 0xD1, &done));
    CHECK(done.ids.count == 0);
    CHECK(warm_log_append(500, WARM_OUTCOME_MADE));
    CHECK(warm_log_append(501, WARM_OUTCOME_BAD));
    warm_log_close();
    CHECK(warm_log_open(folder, 0xD1, &done));
    CHECK(warm_set_has(&done, 500) && warm_set_has(&done, 501));
    // Pipelines the title's process makes count as made for this driver, noted once.
    CHECK(pipeline_warm_has(500) && pipeline_warm_has(501) && !pipeline_warm_has(502));
    pipeline_warm_note(502);
    pipeline_warm_note(502);
    CHECK(pipeline_warm_has(502));
    warm_log_close();
    CHECK(pipeline_warm_has(503)); // no warm log open: nothing to note
    CHECK(warm_log_open(folder, 0xD1, &done));
    CHECK(done.ids.count == 3 && warm_set_has(&done, 502));
    warm_log_close();
    done.ids.release();
    // Another process holding it (warming, or running a title with this cache): refused.
    wchar_t warm_path[MAX_PATH];
    _snwprintf(warm_path, MAX_PATH, L"%swarmed.log", folder);
    HANDLE held = CreateFileW(warm_path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                              OPEN_EXISTING, 0, nullptr);
    CHECK(held != INVALID_HANDLE_VALUE);
    CHECK(!warm_log_open(folder, 0xD1, &done));
    CloseHandle(held);
    CHECK(warm_log_open(folder, 0xD2, &done)); // a driver update: everything again
    CHECK(done.ids.count == 0);
    warm_log_close();
    CHECK(warm_log_open(folder, 0xD1, &done)); // and the old driver's log is gone
    CHECK(done.ids.count == 0);
    warm_log_close();
    done.ids.release();
    remove_folder(folder);
}

void test_pipeline_book() {
    test_merge();
    test_records();
    test_warm_order();
    test_warm_log();
    test_files();
}
