#pragma once

#include "base/base.h"

uint64_t memory_round_up_to_page(uint64_t size);
// Reserves `size` bytes of zero-filled address space, rounded up to whole pages, followed by one
// inaccessible page so that running off the end faults instead of corrupting a neighbour. The OS
// commits physical memory page by page on first write, so an unused reservation costs nothing.
// Stops the process if the OS refuses the reservation.
uint8_t *memory_reserve(uint64_t size);
void memory_release(uint8_t *memory, uint64_t size);
// Returns the physical memory of every page that lies wholly inside [memory, memory + size) to the OS.
// The range stays reserved; the returned pages read as zero afterwards.
void memory_discard(uint8_t *memory, uint64_t size);
// Makes the pages that lie wholly inside [memory, memory + size) read-only or writable again.
void memory_set_writable(uint8_t *memory, uint64_t size, bool is_writable);

// Debugging aid, on when the environment variable CX_GUARD_MEMORY is set at process start: every
// arena allocation becomes its own heap block that ends exactly where the allocation ends, and
// rewinding frees the blocks. Run under Guard Malloc (DYLD_INSERT_LIBRARIES=/usr/lib/libgmalloc.dylib)
// so that touching memory past an allocation, or after it was rewound, faults at that instruction.
bool memory_is_guarded();

// A growable array of plain structs whose storage never moves: address space for `capacity` items is
// reserved at creation, and `capacity` is the hard limit. Appending never moves an item; array_insert
// and array_remove move every item behind the place they change, so pointers and indices to those
// items are stale afterwards. The last item slot ends at an inaccessible page.
template <typename T> struct Array {
    T *items;
    uint64_t count;
    uint64_t capacity;
};

template <typename T> uint64_t array_reserved_size(const Array<T> *array) {
    return memory_round_up_to_page(maximum<uint64_t>(array->capacity * sizeof(T), 1));
}

template <typename T> Array<T> array_create(uint64_t capacity) {
    uint64_t size;
    ASSERT(!__builtin_mul_overflow(capacity, (uint64_t)sizeof(T), &size));
    Array<T> array = {};
    array.capacity = capacity;
    uint64_t reserved_size = array_reserved_size(&array);
    array.items = (T *)(memory_reserve(reserved_size) + (reserved_size - size));
    return array;
}

template <typename T> void array_destroy(Array<T> *array) {
    if (array->items != nullptr) {
        uint64_t reserved_size = array_reserved_size(array);
        memory_release((uint8_t *)array->items - (reserved_size - array->capacity * sizeof(T)), reserved_size);
    }
    *array = {};
}

// Appends `count` zero-filled items and returns the first one, or nullptr (array unchanged) when
// that would exceed capacity.
template <typename T> T *array_append(Array<T> *array, uint64_t count = 1) {
    if (count > array->capacity - array->count) return nullptr;
    T *first = array->items + array->count;
    memset((void *)first, 0, count * sizeof(T));
    array->count += count;
    return first;
}

// Opens a gap of `count` zero-filled items before `index` (index <= count) and returns its first
// item, or nullptr (array unchanged) when that would exceed capacity.
template <typename T> T *array_insert(Array<T> *array, uint64_t index, uint64_t count = 1) {
    ASSERT(index <= array->count);
    if (count > array->capacity - array->count) return nullptr;
    T *first = array->items + index;
    memmove((void *)(first + count), (const void *)first, (array->count - index) * sizeof(T));
    memset((void *)first, 0, count * sizeof(T));
    array->count += count;
    return first;
}

// Removes items [index, index + count), closing the gap.
template <typename T> void array_remove(Array<T> *array, uint64_t index, uint64_t count = 1) {
    ASSERT(index <= array->count && count <= array->count - index);
    T *first = array->items + index;
    memmove((void *)first, (const void *)(first + count), (array->count - index - count) * sizeof(T));
    array->count -= count;
}

// Empties the array; physical memory stays committed.
template <typename T> void array_clear(Array<T> *array) {
    array->count = 0;
}

// Returns the physical memory above `count` items to the OS.
template <typename T> void array_release_unused(Array<T> *array) {
    memory_discard((uint8_t *)(array->items + array->count), (array->capacity - array->count) * sizeof(T));
}

struct ArenaGuardBlock {
    uint8_t *block;
    uint64_t used_size_before;
};

// A bump allocator over one reservation. Allocations stay valid until the arena is rewound past
// them or destroyed. Two consecutive allocations are not guaranteed to be adjacent in memory.
struct Arena {
    uint8_t *memory;
    uint64_t reserved_size;
    uint64_t used_size;
    Array<ArenaGuardBlock> guard_blocks;   // used only when memory_is_guarded()
};

Arena arena_create(uint64_t reserved_size);
void arena_destroy(Arena *arena);
// Zero-filled memory aligned to `alignment` (a power of two), or nullptr when the arena has less
// than `size` bytes left.
uint8_t *arena_allocate(Arena *arena, uint64_t size, uint64_t alignment);
// Frees everything allocated since the arena had `used_size` bytes in use; physical memory stays committed.
// `used_size` may lie inside the last allocation, which then keeps its start and gives back its end.
void arena_rewind(Arena *arena, uint64_t used_size);
// Returns the physical memory above used_size to the OS.
void arena_release_unused(Arena *arena);

template <typename T> T *arena_allocate_array(Arena *arena, uint64_t count) {
    uint64_t size;
    if (__builtin_mul_overflow(count, (uint64_t)sizeof(T), &size)) return nullptr;
    return (T *)arena_allocate(arena, size, alignof(T));
}

// An open-addressing table from 64-bit keys to 32-bit values for at most `entry_limit` entries. Its
// storage is reserved once and never moves, and no insert rehashes. Keys are hashes or ids computed
// by the caller; the table never sees the objects behind them, so several entries may share a key
// and the caller checks every candidate:
//
//     HashProbe probe;
//     for (uint32_t value = hash_index_first(&index, key, &probe); value != INVALID_INDEX;
//          value = hash_index_next(&index, key, &probe)) { ... }
//
// Cost: entries with equal keys form one probe run, so inserting, finding or removing among n
// entries of one key costs O(n) each. Where keys can repeat without bound (line hashes), keep one
// entry per key and chain the further objects through an array of the caller.
//
// Where a key lands depends on `placement_secret`, random bits drawn when the table is created, so
// keys that come from data the user controls cannot be chosen to crowd one place of the table.
//
// A zero-filled HashIndex holds nothing and refuses every insert. INVALID_INDEX cannot be stored as a value.
struct HashIndex {
    uint64_t *keys;
    uint32_t *stored_values;   // value + 1; 0 marks a free slot, so untouched memory is an empty table
    uint64_t slot_count;       // a power of two, at least twice entry_limit
    uint64_t entry_count;
    uint64_t entry_limit;
    uint64_t placement_secret;
};

struct HashProbe {
    uint64_t slot;
};

HashIndex hash_index_create(uint64_t entry_limit);
void hash_index_destroy(HashIndex *index);
// Removes all entries.
void hash_index_clear(HashIndex *index);
// False (table unchanged) when the table already holds entry_limit entries.
bool hash_index_insert(HashIndex *index, uint64_t key, uint32_t value);
// Removes one entry equal to (key, value); returns false when there is none.
bool hash_index_remove(HashIndex *index, uint64_t key, uint32_t value);
uint32_t hash_index_first(const HashIndex *index, uint64_t key, HashProbe *probe);
uint32_t hash_index_next(const HashIndex *index, uint64_t key, HashProbe *probe);

// Sorts `count` (key, value) pairs by ascending key; pairs with equal keys keep their relative order.
// Needs 12 bytes of `scratch` per pair, which it rewinds before returning.
void sort_pairs_by_key(uint64_t *keys, uint32_t *values, uint64_t count, Arena *scratch);
