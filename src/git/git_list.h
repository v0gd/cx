#pragma once

#include "base/base.h"
#include "base/memory.h"

// A list that grows inside an arena, for working tables whose size is not known in advance;
// private to src/git. When it is full it moves to a new allocation of twice the capacity; the old
// allocation stays behind until the arena is rewound, so a list of n items takes less than
// 3 * n * sizeof(T) bytes of the arena. Appending moves the items: keep indices, not pointers.

template <typename T> struct GitList {
    T *items;
    uint64_t count;
    uint64_t capacity;
};

constexpr uint64_t GIT_LIST_FIRST_CAPACITY = 16;

// A zero-filled item at the end, or nullptr (list unchanged) when the arena is full.
template <typename T> T *git_list_append(GitList<T> *list, Arena *arena) {
    if (list->count == list->capacity) {
        uint64_t capacity = list->capacity == 0 ? GIT_LIST_FIRST_CAPACITY : list->capacity * 2;
        T *items = arena_allocate_array<T>(arena, capacity);
        if (items == nullptr) return nullptr;
        if (list->count > 0) memcpy((void *)items, (const void *)list->items, list->count * sizeof(T));
        list->items = items;
        list->capacity = capacity;
    }
    T *item = &list->items[list->count];
    *item = {};
    list->count += 1;
    return item;
}
