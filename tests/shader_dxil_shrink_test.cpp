// DXIL shrink safety: letting go of a program's retained DXIL must never free() a pack-borrowed
// pointer (it lies in the mapped programs.pack), must reference-release interned payloads (a
// joiner keeps the bytes), and must still reload correctly afterwards for both kinds.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#include "gpu/shader_cache.h"
#include "gpu/shader_programs.h"
#include "test.h"

// shader_programs.cpp queries the device for this; the shrink/reload paths under test never branch
// on it, and gpu.cpp is not linked into the tests.
bool gpu_int64_image_atomics() {
    return false;
}

static ShaderProgram* make_program(u64 key, u32 code_size) {
    ShaderProgram* p = (ShaderProgram*)calloc(1, sizeof(ShaderProgram));
    p->state = PROGRAM_READY;
    p->key = key;
    p->code_size = code_size;
    p->stored = true;
    return p;
}

static bool matches(const ShaderBinary& b, const u8* bytes, usize size) {
    return b.dxil && b.dxil_size == size && memcmp(b.dxil, bytes, size) == 0;
}

void test_shader_dxil_shrink() {
    // A pack-borrowed pointer over storage we do not own: freeing it would abort in the CRT.
    static u8 pack_bytes[64];
    for (u32 i = 0; i < sizeof(pack_bytes); i++)
        pack_bytes[i] = (u8)(i * 3 + 1);
    {
        ShaderProgram* p = make_program(0xB0, 64);
        p->binary.dxil = pack_bytes;
        p->binary.dxil_size = sizeof(pack_bytes);
        p->binary.dxil_borrowed = true; // dxil_interned stays false
        bool had = false;
        u64 freed = shader_program_release_dxil(p, &had);
        CHECK(had && freed == 0 && p->binary.dxil == nullptr && !p->binary.dxil_borrowed);
        for (u32 i = 0; i < sizeof(pack_bytes); i++)
            CHECK(pack_bytes[i] == (u8)(i * 3 + 1));
        bool had2 = true;
        CHECK(shader_program_release_dxil(p, &had2) == 0 && !had2); // second release is a no-op
        free(p);
    }
    // A sole-owned heap payload (never interned): freed exactly once.
    {
        ShaderProgram* p = make_program(0xB1, 64);
        p->binary.dxil = malloc(64);
        memset(p->binary.dxil, 0x5A, 64);
        p->binary.dxil_size = 64;
        bool had = false;
        CHECK(shader_program_release_dxil(p, &had) == 64 && had && p->binary.dxil == nullptr);
        bool had2 = true;
        CHECK(shader_program_release_dxil(p, &had2) == 0 && !had2);
        free(p);
    }

    // Cache-backed reloads: appended records load as owned copies (interned on first use);
    // after a close/reopen the same record loads borrowed from the mapped pack.
    wchar_t temp[MAX_PATH], root[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    _snwprintf(root, MAX_PATH, L"%ssludgemu_shrink_test_%lu", temp, GetCurrentProcessId());
    const u64 gen = 0x5151515151515151ull;
    ShaderBinary stored;
    memset(&stored, 0, sizeof(stored));
    stored.dxil_size = 1000;
    stored.dxil = malloc(stored.dxil_size);
    for (usize i = 0; i < stored.dxil_size; i++)
        ((u8*)stored.dxil)[i] = (u8)(i * 7 + 9);

    CHECK(shader_cache_open(root, gen));
    CHECK(shader_cache_store(0xC1, 128, stored));
    {
        // Two programs reloading the same owned copy join one interned payload.
        ShaderProgram* a = make_program(0xC1, 128);
        ShaderProgram* b = make_program(0xC1, 128);
        const ShaderBinary* ba = shader_program_binary_lock(a);
        CHECK(ba && matches(*ba, (const u8*)stored.dxil, stored.dxil_size) && a->dxil_interned &&
              !a->binary.dxil_borrowed);
        shader_program_binary_unlock(a);
        const ShaderBinary* bb = shader_program_binary_lock(b);
        CHECK(bb && b->dxil_interned && b->binary.dxil == a->binary.dxil);
        shader_program_binary_unlock(b);
        bool had = false;
        CHECK(shader_program_release_dxil(a, &had) == 0 && had); // joiner release: payload lives on
        CHECK(matches(b->binary, (const u8*)stored.dxil, stored.dxil_size));
        CHECK(shader_program_release_dxil(b, &had) == stored.dxil_size && had);
        // Reload after the payload was freed: from the cache again, bytes intact.
        ba = shader_program_binary_lock(a);
        CHECK(ba && matches(*ba, (const u8*)stored.dxil, stored.dxil_size));
        shader_program_binary_unlock(a);
        CHECK(shader_program_release_dxil(a, nullptr) == stored.dxil_size);
        free(a);
        free(b);
    }
    shader_cache_close();
    CHECK(shader_cache_open(root, gen)); // same record reloads; borrowed or owned depending on pack mapping
    {
        ShaderProgram* p = make_program(0xC1, 128);
        const ShaderBinary* bp = shader_program_binary_lock(p);
        bool borrowed = bp && bp->dxil_borrowed;
        CHECK(bp && matches(*bp, (const u8*)stored.dxil, stored.dxil_size) &&
              (borrowed ? !p->dxil_interned : p->dxil_interned));
        shader_program_binary_unlock(p);
        bool had = false;
        u64 freed = shader_program_release_dxil(p, &had);
        CHECK(had && p->binary.dxil == nullptr && freed == (borrowed ? 0 : stored.dxil_size));
        bp = shader_program_binary_lock(p); // shrink then reload: bytes intact either way
        CHECK(bp && matches(*bp, (const u8*)stored.dxil, stored.dxil_size));
        shader_program_binary_unlock(p);
        CHECK(shader_program_release_dxil(p, nullptr) == (borrowed ? 0 : stored.dxil_size));
        free(p);
    }
    shader_cache_close();
    free(stored.dxil);
    wchar_t pack[MAX_PATH];
    _snwprintf(pack, MAX_PATH, L"%s\\programs.pack", root);
    DeleteFileW(pack);
    RemoveDirectoryW(root);
}
