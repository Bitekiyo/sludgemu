// A growable array of plain data (no constructors or destructors run), for pools and work lists that
// are filled, cleared and refilled many times: clear() keeps the memory, release() frees it.
//
// Growth doubles the capacity, so pushing is amortized O(1). Running out of memory is fatal: the users
// (compilers, analyses) have no sensible way to continue with a partial array.

#pragma once

#include <stdlib.h>
#include <string.h>

#include "common/log.h"
#include "common/types.h"

template <typename T> struct Array {
    T* data = nullptr;
    u32 count = 0;
    u32 capacity = 0;

    T& operator[](u32 i) { return data[i]; }
    const T& operator[](u32 i) const { return data[i]; }

    void reserve(u32 n) {
        if (n <= capacity)
            return;
        u32 grown = capacity ? capacity * 2 : 16;
        while (grown < n)
            grown *= 2;
        T* p = (T*)realloc(data, (usize)grown * sizeof(T));
        if (!p)
            FATAL("out of memory growing an array to %u elements of %u bytes", grown, (u32)sizeof(T));
        data = p;
        capacity = grown;
    }

    // Appends `n` uninitialized elements and returns the first.
    T* grow(u32 n) {
        reserve(count + n);
        T* p = data + count;
        count += n;
        return p;
    }

    void push(const T& v) {
        if (count == capacity) {
            T copy = v; // `v` may live in this array, which reserve() moves
            reserve(count + 1);
            data[count++] = copy;
            return;
        }
        data[count++] = v;
    }

    T& last() { return data[count - 1]; }
    T pop() { return data[--count]; }

    // Sets the count to `n`, zero filling new elements.
    void resize_zeroed(u32 n) {
        reserve(n);
        if (n > count)
            memset(data + count, 0, (usize)(n - count) * sizeof(T));
        count = n;
    }

    void clear() { count = 0; }

    void release() {
        free(data);
        data = nullptr;
        count = 0;
        capacity = 0;
    }
};
