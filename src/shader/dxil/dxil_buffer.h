// Growable buffers the DXIL writers build their output and their pools in.
//
// Plain malloc-backed storage that doubles when full. An allocation failure sets `failed` and makes
// further pushes no-ops, so writers check once at the end instead of after every append.

#pragma once

#include <stdlib.h>
#include <string.h>

#include "common/types.h"

// Bytes: the bitcode, the DXIL part, the container.
struct DxilBytes {
    u8* data = nullptr;
    u32 size = 0;
    u32 capacity = 0;
    bool failed = false;

    bool reserve(u32 needed) {
        if (needed <= capacity)
            return true;
        if (failed)
            return false;
        u32 grown = capacity ? capacity : 256;
        while (grown < needed)
            grown = grown > 0x40000000u ? needed : grown * 2;
        u8* p = (u8*)realloc(data, grown);
        if (!p) {
            failed = true;
            return false;
        }
        data = p;
        capacity = grown;
        return true;
    }
    void append(const void* bytes, u32 count) {
        if (!reserve(size + count))
            return;
        memcpy(data + size, bytes, count);
        size += count;
    }
    void put_u8(u8 v) { append(&v, 1); }
    void put_u32(u32 v) { append(&v, 4); } // little endian (the only target)
    void put_u64(u64 v) { append(&v, 8); }
    // Appends `count` zero bytes.
    void zeros(u32 count) {
        if (!reserve(size + count))
            return;
        memset(data + size, 0, count);
        size += count;
    }
    void clear() {
        size = 0;
        failed = false;
    }
    void release() {
        free(data);
        data = nullptr;
        size = capacity = 0;
        failed = false;
    }
};

// A growable array of plain structs (no constructors run; new elements are zeroed).
template <typename T> struct DxilArray {
    T* data = nullptr;
    u32 count = 0;
    u32 capacity = 0;
    bool failed = false;

    bool reserve(u32 needed) {
        if (needed <= capacity)
            return true;
        if (failed)
            return false;
        u32 grown = capacity ? capacity * 2 : 16;
        while (grown < needed)
            grown *= 2;
        T* p = (T*)realloc(data, (usize)grown * sizeof(T));
        if (!p) {
            failed = true;
            return false;
        }
        data = p;
        capacity = grown;
        return true;
    }
    // A new zeroed element; nullptr if out of memory.
    T* push() {
        if (!reserve(count + 1))
            return nullptr;
        T* e = &data[count++];
        memset((void*)e, 0, sizeof(T));
        return e;
    }
    void push(const T& v) {
        if (reserve(count + 1))
            data[count++] = v;
    }
    T& operator[](u32 i) { return data[i]; }
    const T& operator[](u32 i) const { return data[i]; }
    void clear() {
        count = 0;
        failed = false;
    }
    void release() {
        free(data);
        data = nullptr;
        count = capacity = 0;
        failed = false;
    }
};
