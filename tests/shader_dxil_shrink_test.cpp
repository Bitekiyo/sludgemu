// DXIL shrink safety: letting go of a program's retained DXIL must reference-release interned
// payloads (a joiner keeps the bytes), free sole-owned payloads exactly once, and still reload
// correctly afterwards. Cache loads own their DXIL (no whole-pack mapping is kept).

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
    // A sole-owned heap payload (never interned): freed exactly once.
    {
        ShaderProgram* p = make_program(0xB1, 64);
        p->binary.dxil = malloc(64);
        p->binary.dxil_owner = p->binary.dxil;
        memset(p->binary.dxil, 0x5A, 64);
        p->binary.dxil_size = 64;
        bool had = false;
        CHECK(shader_program_release_dxil(p, &had) == 64 && had && p->binary.dxil == nullptr);
        bool had2 = true;
        CHECK(shader_program_release_dxil(p, &had2) == 0 && !had2);
        free(p);
    }

    // Cache-backed reloads: records load as owned copies (interned on first use), including
    // after a close/reopen against the pack on disk.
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
        CHECK(ba && matches(*ba, (const u8*)stored.dxil, stored.dxil_size) && a->dxil_interned);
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
    CHECK(shader_cache_open(root, gen)); // same record reloads from the pack on disk, owned + interned
    {
        ShaderProgram* p = make_program(0xC1, 128);
        const ShaderBinary* bp = shader_program_binary_lock(p);
        CHECK(bp && p->dxil_interned && matches(*bp, (const u8*)stored.dxil, stored.dxil_size));
        shader_program_binary_unlock(p);
        bool had = false;
        CHECK(shader_program_release_dxil(p, &had) == stored.dxil_size && had && p->binary.dxil == nullptr);
        bp = shader_program_binary_lock(p); // shrink then reload: owned copy again, bytes intact
        CHECK(bp && matches(*bp, (const u8*)stored.dxil, stored.dxil_size));
        shader_program_binary_unlock(p);
        CHECK(shader_program_release_dxil(p, nullptr) == stored.dxil_size);
        free(p);
    }
    shader_cache_close();
    free(stored.dxil);
    wchar_t pack[MAX_PATH];
    _snwprintf(pack, MAX_PATH, L"%s\\programs.pack", root);
    DeleteFileW(pack);
    RemoveDirectoryW(root);
}
