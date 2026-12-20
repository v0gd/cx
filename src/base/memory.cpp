#include "base/memory.h"

#include <cstdlib>
#include <sys/mman.h>
#include <unistd.h>

uint64_t memory_round_up_to_page(uint64_t size) {
    uint64_t page_size = (uint64_t)getpagesize();
    uint64_t rounded;
    ASSERT(!__builtin_add_overflow(size, page_size - 1, &rounded));
    return rounded / page_size * page_size;
}

uint8_t *memory_reserve(uint64_t size) {
    uint64_t page_size = (uint64_t)getpagesize();
    uint64_t rounded_size = memory_round_up_to_page(maximum<uint64_t>(size, 1));
    void *memory = mmap(nullptr, rounded_size + page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    ASSERT(memory != MAP_FAILED);
    int32_t result = mprotect((uint8_t *)memory + rounded_size, page_size, PROT_NONE);
    ASSERT(result == 0);
    return (uint8_t *)memory;
}

void memory_release(uint8_t *memory, uint64_t size) {
    if (memory == nullptr) return;
    uint64_t page_size = (uint64_t)getpagesize();
    int32_t result = munmap(memory, memory_round_up_to_page(maximum<uint64_t>(size, 1)) + page_size);
    ASSERT(result == 0);
}

struct PageRange {
    uint64_t start;
    uint64_t size;
};

static PageRange whole_pages_inside(uint8_t *memory, uint64_t size) {
    uint64_t page_size = (uint64_t)getpagesize();
    uint64_t start = ((uint64_t)memory + page_size - 1) / page_size * page_size;
    uint64_t end = ((uint64_t)memory + size) / page_size * page_size;
    return PageRange{start, end > start ? end - start : 0};
}

void memory_discard(uint8_t *memory, uint64_t size) {
    PageRange pages = whole_pages_inside(memory, size);
    if (pages.size == 0) return;
    // Mapping fresh anonymous pages over the range is the one way to hand memory back that both takes
    // effect immediately and guarantees zeros on the next read.
    void *result = mmap((void *)pages.start, pages.size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    ASSERT(result != MAP_FAILED);
}

void memory_set_writable(uint8_t *memory, uint64_t size, bool is_writable) {
    PageRange pages = whole_pages_inside(memory, size);
    if (pages.size == 0) return;
    int32_t result = mprotect((void *)pages.start, pages.size, is_writable ? (PROT_READ | PROT_WRITE) : PROT_READ);
    ASSERT(result == 0);
}

bool memory_is_guarded() {
    static const bool is_guarded = getenv("CX_GUARD_MEMORY") != nullptr;
    return is_guarded;
}

constexpr uint64_t ARENA_GUARD_BLOCK_LIMIT = 1 << 24;
constexpr uint64_t HEAP_ALIGNMENT = 16;

Arena arena_create(uint64_t reserved_size) {
    Arena arena = {};
    arena.reserved_size = memory_round_up_to_page(maximum<uint64_t>(reserved_size, 1));
    arena.base = memory_reserve(arena.reserved_size);
    if (memory_is_guarded()) arena.guard_blocks = array_create<ArenaGuardBlock>(ARENA_GUARD_BLOCK_LIMIT);
    return arena;
}

void arena_destroy(Arena *arena) {
    for (uint64_t i = 0; i < arena->guard_blocks.count; i++) free(arena->guard_blocks.items[i].block);
    array_destroy(&arena->guard_blocks);
    memory_release(arena->base, arena->reserved_size);
    *arena = {};
}

static uint8_t *arena_allocate_guard_block(Arena *arena, uint64_t size, uint64_t alignment, uint64_t used_size_before) {
    uint64_t block_size = maximum((size + HEAP_ALIGNMENT - 1) & ~(HEAP_ALIGNMENT - 1), HEAP_ALIGNMENT);
    uint8_t *block;
    uint8_t *memory;
    if (alignment > HEAP_ALIGNMENT) {
        void *aligned_block = nullptr;
        int32_t result = posix_memalign(&aligned_block, alignment, block_size);
        ASSERT(result == 0);
        block = (uint8_t *)aligned_block;
        memory = block;
    } else {
        block = (uint8_t *)malloc(block_size);
        ASSERT(block != nullptr);
        // Right-aligned in the block: Guard Malloc puts the inaccessible page directly after the block.
        memory = (uint8_t *)((uint64_t)(block + block_size - size) & ~(alignment - 1));
    }
    ArenaGuardBlock *guard_block = array_append(&arena->guard_blocks);
    ASSERT(guard_block != nullptr);
    guard_block->block = block;
    guard_block->used_size_before = used_size_before;
    return memory;
}

uint8_t *arena_allocate(Arena *arena, uint64_t size, uint64_t alignment) {
    ASSERT(alignment != 0 && (alignment & (alignment - 1)) == 0);
    uint64_t used_size_before = arena->used_size;
    uint64_t start = (arena->used_size + alignment - 1) & ~(alignment - 1);
    if (start > arena->reserved_size || size > arena->reserved_size - start) return nullptr;
    arena->used_size = start + size;
    uint8_t *memory = memory_is_guarded() ? arena_allocate_guard_block(arena, size, alignment, used_size_before)
                                          : arena->base + start;
    memset(memory, 0, size);
    return memory;
}

void arena_rewind(Arena *arena, uint64_t used_size) {
    ASSERT(used_size <= arena->used_size);
    arena->used_size = used_size;
    while (arena->guard_blocks.count > 0 &&
           arena->guard_blocks.items[arena->guard_blocks.count - 1].used_size_before >= used_size) {
        free(arena->guard_blocks.items[arena->guard_blocks.count - 1].block);
        arena->guard_blocks.count -= 1;
    }
}

void arena_release_unused(Arena *arena) {
    memory_discard(arena->base + arena->used_size, arena->reserved_size - arena->used_size);
}

constexpr uint64_t HASH_INDEX_INITIAL_SLOT_COUNT = 16;

static uint64_t hash_index_home_slot(const HashIndex *index, uint64_t key) {
    return hash_uint64(key) & (index->slot_count - 1);
}

static void hash_index_allocate_slots(HashIndex *index, uint64_t slot_count) {
    index->keys = (uint64_t *)malloc(slot_count * sizeof(uint64_t));
    index->values = (uint32_t *)malloc(slot_count * sizeof(uint32_t));
    ASSERT(index->keys != nullptr && index->values != nullptr);
    memset(index->values, 0xff, slot_count * sizeof(uint32_t));
    index->slot_count = slot_count;
    index->entry_count = 0;
}

static void hash_index_place(HashIndex *index, uint64_t key, uint32_t value) {
    uint64_t slot = hash_index_home_slot(index, key);
    while (index->values[slot] != INVALID_INDEX) slot = (slot + 1) & (index->slot_count - 1);
    index->keys[slot] = key;
    index->values[slot] = value;
    index->entry_count += 1;
}

void hash_index_destroy(HashIndex *index) {
    free(index->keys);
    free(index->values);
    *index = {};
}

void hash_index_clear(HashIndex *index) {
    if (index->slot_count == 0) return;
    memset(index->values, 0xff, index->slot_count * sizeof(uint32_t));
    index->entry_count = 0;
}

void hash_index_insert(HashIndex *index, uint64_t key, uint32_t value) {
    ASSERT(value != INVALID_INDEX);
    if (index->slot_count == 0) {
        hash_index_allocate_slots(index, HASH_INDEX_INITIAL_SLOT_COUNT);
    } else if ((index->entry_count + 1) * 2 > index->slot_count) {
        HashIndex old = *index;
        hash_index_allocate_slots(index, old.slot_count * 2);
        for (uint64_t slot = 0; slot < old.slot_count; slot++) {
            if (old.values[slot] != INVALID_INDEX) hash_index_place(index, old.keys[slot], old.values[slot]);
        }
        free(old.keys);
        free(old.values);
    }
    hash_index_place(index, key, value);
}

bool hash_index_remove(HashIndex *index, uint64_t key, uint32_t value) {
    if (index->slot_count == 0) return false;
    uint64_t mask = index->slot_count - 1;
    uint64_t slot = hash_index_home_slot(index, key);
    while (index->values[slot] != INVALID_INDEX && !(index->keys[slot] == key && index->values[slot] == value)) {
        slot = (slot + 1) & mask;
    }
    if (index->values[slot] == INVALID_INDEX) return false;

    // Backward-shift deletion: pull later entries of the same probe run into the hole so that lookups
    // never need tombstones.
    uint64_t hole = slot;
    uint64_t next = (hole + 1) & mask;
    while (index->values[next] != INVALID_INDEX) {
        uint64_t home = hash_index_home_slot(index, index->keys[next]);
        bool home_is_outside_hole_to_next = ((next - home) & mask) >= ((next - hole) & mask);
        if (home_is_outside_hole_to_next) {
            index->keys[hole] = index->keys[next];
            index->values[hole] = index->values[next];
            hole = next;
        }
        next = (next + 1) & mask;
    }
    index->values[hole] = INVALID_INDEX;
    index->entry_count -= 1;
    return true;
}

static uint32_t hash_index_scan(const HashIndex *index, uint64_t key, HashProbe *probe) {
    uint64_t mask = index->slot_count - 1;
    while (index->values[probe->slot] != INVALID_INDEX) {
        uint64_t slot = probe->slot;
        probe->slot = (slot + 1) & mask;
        if (index->keys[slot] == key) return index->values[slot];
    }
    return INVALID_INDEX;
}

uint32_t hash_index_first(const HashIndex *index, uint64_t key, HashProbe *probe) {
    if (index->slot_count == 0) return INVALID_INDEX;
    probe->slot = hash_index_home_slot(index, key);
    return hash_index_scan(index, key, probe);
}

uint32_t hash_index_next(const HashIndex *index, uint64_t key, HashProbe *probe) {
    return hash_index_scan(index, key, probe);
}

void sort_pairs_by_key(uint64_t *keys, uint32_t *values, uint64_t count, Arena *scratch) {
    if (count < 2) return;
    uint64_t scratch_mark = scratch->used_size;
    uint64_t *other_keys = arena_allocate_array<uint64_t>(scratch, count);
    uint32_t *other_values = arena_allocate_array<uint32_t>(scratch, count);
    ASSERT(other_keys != nullptr && other_values != nullptr);

    uint64_t *source_keys = keys;
    uint32_t *source_values = values;
    uint64_t *target_keys = other_keys;
    uint32_t *target_values = other_values;
    for (uint32_t shift = 0; shift < 64; shift += 8) {
        uint64_t bucket_starts[256] = {};
        for (uint64_t i = 0; i < count; i++) bucket_starts[(source_keys[i] >> shift) & 0xff] += 1;
        if (bucket_starts[(source_keys[0] >> shift) & 0xff] == count) continue;

        uint64_t start = 0;
        for (uint32_t bucket = 0; bucket < 256; bucket++) {
            uint64_t bucket_size = bucket_starts[bucket];
            bucket_starts[bucket] = start;
            start += bucket_size;
        }
        for (uint64_t i = 0; i < count; i++) {
            uint64_t target = bucket_starts[(source_keys[i] >> shift) & 0xff]++;
            target_keys[target] = source_keys[i];
            target_values[target] = source_values[i];
        }
        uint64_t *swapped_keys = source_keys;
        uint32_t *swapped_values = source_values;
        source_keys = target_keys;
        source_values = target_values;
        target_keys = swapped_keys;
        target_values = swapped_values;
    }
    if (source_keys != keys) {
        memcpy(keys, source_keys, count * sizeof(uint64_t));
        memcpy(values, source_values, count * sizeof(uint32_t));
    }
    arena_rewind(scratch, scratch_mark);
}
