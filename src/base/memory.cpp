#include "base/memory.h"

#include <cstdlib>
#include <execinfo.h>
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

struct MemoryTestCounters {
    std::atomic<uint64_t> allocation_count;
    std::atomic<uint64_t> refused_site_allocation_count;
    std::atomic<uint64_t> refusal_count;
};

std::atomic<bool> memory_test_is_started;
static MemoryTest memory_test;
static MemoryTestCounters memory_test_counters[2];   // own, others
static std::atomic<bool> memory_test_has_refusal;
static void *memory_test_refusal_callers[MEMORY_TEST_REFUSAL_CALLER_LIMIT];
static std::atomic<uint32_t> memory_test_refusal_caller_count;
static thread_local bool memory_test_is_own_thread;
static thread_local bool memory_test_is_own_thread_exempt;

void memory_test_start(const MemoryTest *test) {
    ASSERT(!memory_test_is_started.load() && test->site_depth <= MEMORY_TEST_SITE_DEPTH_LIMIT);
    for (MemoryTestCounters &counters : memory_test_counters) {
        counters.allocation_count.store(0);
        counters.refused_site_allocation_count.store(0);
        counters.refusal_count.store(0);
    }
    memory_test_has_refusal.store(false);
    memory_test_refusal_caller_count.store(0);
    memory_test = *test;
    memory_test_is_own_thread = true;
    memory_test_is_own_thread_exempt = false;
    memory_test_is_started.store(true);
}

void memory_test_stop() {
    memory_test_is_started.store(false);
    memory_test_is_own_thread = false;
}

void memory_test_set_own_thread_exempt(bool is_exempt) {
    memory_test_is_own_thread_exempt = is_exempt;
}

void memory_test_read_counts(MemoryTestCounts *own, MemoryTestCounts *others) {
    MemoryTestCounts *counts[2] = {own, others};
    for (uint32_t index = 0; index < 2; index += 1) {
        counts[index]->allocation_count = memory_test_counters[index].allocation_count.load();
        counts[index]->refused_site_allocation_count = memory_test_counters[index].refused_site_allocation_count.load();
        counts[index]->refusal_count = memory_test_counters[index].refusal_count.load();
    }
}

uint32_t memory_test_read_first_refusal(const void **callers, uint32_t callers_capacity) {
    uint32_t count = minimum(memory_test_refusal_caller_count.load(), callers_capacity);
    for (uint32_t index = 0; index < count; index += 1) callers[index] = memory_test_refusal_callers[index];
    return count;
}

__attribute__((noinline)) bool memory_test_refuses_allocation(const void *container) {
    // A thread that read the flag just before memory_test_stop arrives here once more.
    if (!memory_test_is_started.load() || memory_test_is_own_thread_exempt) return false;
    if (memory_test.container_count > 0) {
        uint32_t first = 0;
        uint32_t count = memory_test.container_count;
        while (count > 1) {
            uint32_t half = count / 2;
            if ((uint64_t)memory_test.containers[first + half] <= (uint64_t)container) first += half;
            count -= half;
        }
        if (memory_test.containers[first] != container) return false;
    }
    const MemoryTestSequence *sequence = memory_test_is_own_thread ? &memory_test.own : &memory_test.others;
    MemoryTestCounters *counters = &memory_test_counters[memory_test_is_own_thread ? 0 : 1];
    uint64_t number = counters->allocation_count.fetch_add(1);
    // The callers behind this function itself.
    void *callers[MEMORY_TEST_SITE_DEPTH_LIMIT + 1];
    uint64_t site = 0;
    if (memory_test.site_depth > 0) {
        int32_t caller_count = backtrace(callers, (int32_t)memory_test.site_depth + 1);
        for (int32_t index = 1; index < caller_count; index += 1) site = hash_uint64(site ^ (uint64_t)callers[index]);
        if (site == 0) site = 1;
        if (number < sequence->site_capacity) sequence->sites[number] = site;
    }
    if (sequence->refused_site != 0) {
        if (site != sequence->refused_site) return false;
        number = counters->refused_site_allocation_count.fetch_add(1);
    }
    if (number < sequence->first_refused || number - sequence->first_refused >= sequence->refused_count) return false;
    counters->refusal_count.fetch_add(1);
    if (!memory_test_has_refusal.exchange(true)) {
        int32_t caller_count = backtrace(memory_test_refusal_callers, (int32_t)MEMORY_TEST_REFUSAL_CALLER_LIMIT);
        memory_test_refusal_caller_count.store((uint32_t)caller_count);
    }
    if (memory_test.should_print_refusals) {
        void *all_callers[32];
        backtrace_symbols_fd(all_callers, backtrace(all_callers, 32), 2);
    }
    return true;
}

constexpr uint64_t ARENA_GUARD_BLOCK_LIMIT = 1 << 24;
constexpr uint64_t HEAP_ALIGNMENT = 16;

Arena arena_create(uint64_t reserved_size) {
    Arena arena = {};
    arena.reserved_size = memory_round_up_to_page(maximum<uint64_t>(reserved_size, 1));
    arena.memory = memory_reserve(arena.reserved_size);
    if (memory_is_guarded()) arena.guard_blocks = array_create<ArenaGuardBlock>(ARENA_GUARD_BLOCK_LIMIT);
    return arena;
}

void arena_destroy(Arena *arena) {
    for (uint64_t i = 0; i < arena->guard_blocks.count; i++) free(arena->guard_blocks.items[i].block);
    array_destroy(&arena->guard_blocks);
    memory_release(arena->memory, arena->reserved_size);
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
    // Not array_append: this is no allocation that a test counts or refuses.
    ASSERT(arena->guard_blocks.count < arena->guard_blocks.capacity);
    ArenaGuardBlock *guard_block = &arena->guard_blocks.items[arena->guard_blocks.count];
    arena->guard_blocks.count += 1;
    guard_block->block = block;
    guard_block->used_size_before = used_size_before;
    return memory;
}

uint8_t *arena_allocate(Arena *arena, uint64_t size, uint64_t alignment) {
    ASSERT(alignment != 0 && (alignment & (alignment - 1)) == 0);
    uint64_t used_size_before = arena->used_size;
    uint64_t start = (arena->used_size + alignment - 1) & ~(alignment - 1);
    if (memory_is_allocation_refused(arena, start > arena->reserved_size || size > arena->reserved_size - start))
        return nullptr;
    arena->used_size = start + size;
    uint8_t *memory = memory_is_guarded() ? arena_allocate_guard_block(arena, size, alignment, used_size_before)
                                          : arena->memory + start;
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
    memory_discard(arena->memory + arena->used_size, arena->reserved_size - arena->used_size);
}

constexpr uint64_t HASH_INDEX_SLOT_COUNT_MINIMUM = 16;
// Below this size clearing by writing zeros is cheaper than asking the OS for fresh pages.
constexpr uint64_t HASH_INDEX_DISCARD_SIZE_MINIMUM = 1 << 20;

static uint64_t hash_index_home_slot(const HashIndex *index, uint64_t key) {
    return hash_uint64(key ^ index->placement_secret) & (index->slot_count - 1);
}

HashIndex hash_index_create(uint64_t entry_limit) {
    ASSERT(entry_limit < INVALID_INDEX);
    HashIndex index = {};
    index.entry_limit = entry_limit;
    index.slot_count = HASH_INDEX_SLOT_COUNT_MINIMUM;
    while (index.slot_count < entry_limit * 2) index.slot_count *= 2;
    index.keys = (uint64_t *)memory_reserve(index.slot_count * sizeof(uint64_t));
    index.stored_values = (uint32_t *)memory_reserve(index.slot_count * sizeof(uint32_t));
    arc4random_buf(&index.placement_secret, sizeof(index.placement_secret));
    return index;
}

void hash_index_destroy(HashIndex *index) {
    memory_release((uint8_t *)index->keys, index->slot_count * sizeof(uint64_t));
    memory_release((uint8_t *)index->stored_values, index->slot_count * sizeof(uint32_t));
    *index = {};
}

void hash_index_clear(HashIndex *index) {
    if (index->slot_count == 0) return;
    uint64_t values_size = memory_round_up_to_page(index->slot_count * sizeof(uint32_t));
    if (values_size < HASH_INDEX_DISCARD_SIZE_MINIMUM) {
        memset(index->stored_values, 0, index->slot_count * sizeof(uint32_t));
    } else {
        memory_discard((uint8_t *)index->stored_values, values_size);
        memory_discard((uint8_t *)index->keys, memory_round_up_to_page(index->slot_count * sizeof(uint64_t)));
    }
    index->entry_count = 0;
}

bool hash_index_insert(HashIndex *index, uint64_t key, uint32_t value) {
    ASSERT(value != INVALID_INDEX);
    if (memory_is_allocation_refused(index, index->entry_count >= index->entry_limit)) return false;
    uint64_t slot = hash_index_home_slot(index, key);
    while (index->stored_values[slot] != 0) slot = (slot + 1) & (index->slot_count - 1);
    index->keys[slot] = key;
    index->stored_values[slot] = value + 1;
    index->entry_count += 1;
    return true;
}

bool hash_index_remove(HashIndex *index, uint64_t key, uint32_t value) {
    if (index->slot_count == 0 || value == INVALID_INDEX) return false;
    uint64_t mask = index->slot_count - 1;
    uint64_t slot = hash_index_home_slot(index, key);
    while (index->stored_values[slot] != 0 && !(index->keys[slot] == key && index->stored_values[slot] == value + 1)) {
        slot = (slot + 1) & mask;
    }
    if (index->stored_values[slot] == 0) return false;

    // Backward-shift deletion: pull later entries of the same probe run into the hole so that lookups
    // never need tombstones.
    uint64_t hole = slot;
    uint64_t next = (hole + 1) & mask;
    while (index->stored_values[next] != 0) {
        uint64_t home = hash_index_home_slot(index, index->keys[next]);
        bool home_is_outside_hole_to_next = ((next - home) & mask) >= ((next - hole) & mask);
        if (home_is_outside_hole_to_next) {
            index->keys[hole] = index->keys[next];
            index->stored_values[hole] = index->stored_values[next];
            hole = next;
        }
        next = (next + 1) & mask;
    }
    index->stored_values[hole] = 0;
    index->entry_count -= 1;
    return true;
}

static uint32_t hash_index_scan(const HashIndex *index, uint64_t key, HashProbe *probe) {
    uint64_t mask = index->slot_count - 1;
    while (index->stored_values[probe->slot] != 0) {
        uint64_t slot = probe->slot;
        probe->slot = (slot + 1) & mask;
        if (index->keys[slot] == key) return index->stored_values[slot] - 1;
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
