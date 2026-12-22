#pragma once

#include <atomic>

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

// Hooks for tests: memory that runs out where no data can make it run out. The product never
// starts a test, and all it pays is the read of memory_test_is_started, joined into the branch
// that arena_allocate, array_append, array_insert and hash_index_insert take anyway when they have
// no room: no further branch, no call.
//
// While a test is started, every such call that has room is an allocation. The allocations of the
// thread that called memory_test_start are numbered from 0 in the sequence `own`, those of all
// other threads together in the sequence `others`: the jobs on worker threads, whose numbers are
// exact while one job runs at a time. A refused allocation returns its failure value as if there
// were no room, and changes nothing. Code that uses the result of an allocation without a check
// faults on a refusal only in a build that is not optimized: an optimizing compiler takes a pointer
// that is dereferenced for non-null and drops the refusal. So a test that refuses allocations has
// to run in such a build too.
//
// Which containers. Code that has made sure of its room beforehand (an arena created for exactly
// what it will hold, a count checked before a change that must not stop halfway, a size proved by
// a static_assert) holds the result of its allocation to an ASSERT, and refusing that one would
// break an invariant no data can break. So a test names the arenas, arrays and hash indexes
// whose allocations count (MemoryTest.containers): those that are filled by what the user
// controls and whose users must take a failure. Allocations from every other container are
// neither numbered nor refused. With no container named, all of them count.
//
// A site is a number, never 0, that is equal for allocations reached through the same
// MemoryTest.site_depth nearest callers; it holds for one run of the process. The callers are
// those the build has: one that inlines has fewer functions between an allocation and whoever
// asked for it, so the same depth reaches further out. Which allocations
// are refused is said per sequence, in one of two ways: with `refused_site` 0 those numbered
// [first_refused, first_refused + refused_count) in the sequence; with a site, the allocations
// made at that site are numbered among themselves and those in that range are refused, which stays
// exact for one job while other threads allocate as well.
struct MemoryTestSequence {
    uint64_t refused_site;
    uint64_t first_refused;
    uint64_t refused_count;
    // Receives the site of every allocation in order while it has room; may be null.
    uint64_t *sites;
    uint64_t site_capacity;
};

constexpr uint32_t MEMORY_TEST_SITE_DEPTH_LIMIT = 16;

struct MemoryTest {
    MemoryTestSequence own;
    MemoryTestSequence others;
    // The Arena, Array and HashIndex structs whose allocations count, ascending by address; valid
    // while the test is started.
    const void *const *containers;
    uint32_t container_count;
    uint32_t site_depth;          // at most MEMORY_TEST_SITE_DEPTH_LIMIT; with 0 no sites are computed
    bool should_print_refusals;   // the callers of every refused allocation go to standard error
};

// What happened in a sequence since memory_test_start, refused allocations included.
struct MemoryTestCounts {
    uint64_t allocation_count;
    uint64_t refused_site_allocation_count;
    uint64_t refusal_count;
};

extern std::atomic<bool> memory_test_is_started;
// Starts counting from 0 with the calling thread as the one of `own`. `test` is copied; its site
// buffers stay valid for as long as another thread may allocate.
void memory_test_start(const MemoryTest *test);
// From now on nothing is counted or refused. An allocation that another thread is making at this
// moment may still be counted.
void memory_test_stop();
// While set, the allocations of the calling thread, which called memory_test_start, are neither
// counted nor refused: for what the test itself allocates between its calls of the code under test.
void memory_test_set_own_thread_exempt(bool is_exempt);
// The counts of the test that was started last, also after it was stopped.
void memory_test_read_counts(MemoryTestCounts *own, MemoryTestCounts *others);
// Where the test that was started last refused its first allocation: the return addresses from
// memory_test_refuses_allocation outwards, at most MEMORY_TEST_REFUSAL_CALLER_LIMIT of them and
// `callers_capacity`. Returns their count, 0 when nothing was refused. For a test that names the
// function a refusal was made in; called when no other thread allocates.
constexpr uint32_t MEMORY_TEST_REFUSAL_CALLER_LIMIT = 16;
uint32_t memory_test_read_first_refusal(const void **callers, uint32_t callers_capacity);
// For the four allocating functions only: counts one allocation from `container` and says whether
// it is refused.
bool memory_test_refuses_allocation(const void *container);

// Whether an allocation from `container` fails: it has no room, or a test refuses it.
inline bool memory_is_allocation_refused(const void *container, bool has_no_room) {
    if (!(has_no_room | memory_test_is_started.load(std::memory_order_relaxed))) [[likely]]
        return false;
    return has_no_room || memory_test_refuses_allocation(container);
}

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
    if (memory_is_allocation_refused(array, count > array->capacity - array->count)) return nullptr;
    T *first = array->items + array->count;
    memset((void *)first, 0, count * sizeof(T));
    array->count += count;
    return first;
}

// Opens a gap of `count` zero-filled items before `index` (index <= count) and returns its first
// item, or nullptr (array unchanged) when that would exceed capacity.
template <typename T> T *array_insert(Array<T> *array, uint64_t index, uint64_t count = 1) {
    ASSERT(index <= array->count);
    if (memory_is_allocation_refused(array, count > array->capacity - array->count)) return nullptr;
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
