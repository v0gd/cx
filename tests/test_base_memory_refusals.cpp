#include <dlfcn.h>
#include <pthread.h>

#include "base/memory.h"
#include "test.h"

// The hooks with which a test makes memory run out (memory_test_start): what counts as an
// allocation, which one is refused, that a refused one changes nothing, and that the threads are
// counted apart.

static MemoryTest memory_test_state;
static MemoryTestCounts own;
static MemoryTestCounts others;

static void stop_and_read_counts() {
    memory_test_stop();
    memory_test_read_counts(&own, &others);
}

static void test_refused_allocations_change_nothing() {
    Arena arena = arena_create(1 << 16);
    Array<uint32_t> array = array_create<uint32_t>(16);
    HashIndex index = hash_index_create(16);
    CHECK(arena_allocate(&arena, 8, 8) != nullptr && array_append(&array) != nullptr && hash_index_insert(&index, 1, 1));
    uint64_t used_size = arena.used_size;

    // Every one of the four kinds of allocation is refused in its turn, and only that one.
    for (uint64_t refused = 0; refused < 5; refused += 1) {
        memory_test_state = {};
        memory_test_state.own.first_refused = refused;
        memory_test_state.own.refused_count = 1;
        memory_test_start(&memory_test_state);
        bool is_allocated[5] = {};
        is_allocated[0] = arena_allocate(&arena, 8, 8) != nullptr;
        is_allocated[1] = array_append(&array) != nullptr;
        is_allocated[2] = array_insert(&array, 0) != nullptr;
        is_allocated[3] = hash_index_insert(&index, 2, 2);
        is_allocated[4] = arena_allocate_array<uint64_t>(&arena, 1) != nullptr;
        stop_and_read_counts();
        for (uint64_t number = 0; number < 5; number += 1) CHECK(is_allocated[number] == (number != refused));
        CHECK(own.allocation_count == 5 && own.refusal_count == 1);
        CHECK(others.allocation_count == 0);
        CHECK(arena.used_size == used_size + (refused == 0 || refused == 4 ? 8 : 16));
        CHECK(array.count == (refused == 1 || refused == 2 ? 2 : 3));
        CHECK(index.entry_count == (refused == 3 ? 1 : 2));
        arena_rewind(&arena, used_size);
        array.count = 1;
        hash_index_remove(&index, 2, 2);
    }

    // An allocation that has no room is none: it has no number and no refusal.
    memory_test_state = {};
    memory_test_state.own.first_refused = 1;
    memory_test_state.own.refused_count = 2;
    memory_test_start(&memory_test_state);
    CHECK(arena_allocate(&arena, 1 << 17, 1) == nullptr && array_append(&array, 17) == nullptr);
    memory_test_read_counts(&own, &others);
    CHECK(own.allocation_count == 0);
    CHECK(array_append(&array) != nullptr && array_append(&array) == nullptr);
    // What the test allocates for itself in between has no number.
    memory_test_set_own_thread_exempt(true);
    CHECK(arena_allocate(&arena, 8, 8) != nullptr && arena_allocate(&arena, 8, 8) != nullptr);
    memory_test_set_own_thread_exempt(false);
    CHECK(array_append(&array) == nullptr && array_append(&array) != nullptr && array.count == 3);
    stop_and_read_counts();
    CHECK(own.allocation_count == 4 && own.refusal_count == 2);

    // Only the containers a test names count.
    const void *containers[2] = {&array, &index};
    if ((uint64_t)containers[0] > (uint64_t)containers[1]) {
        containers[0] = &index;
        containers[1] = &array;
    }
    memory_test_state = {};
    memory_test_state.containers = containers;
    memory_test_state.container_count = 2;
    memory_test_state.own.refused_count = UINT64_MAX;
    memory_test_start(&memory_test_state);
    array.count = 1;
    CHECK(arena_allocate(&arena, 8, 8) != nullptr && array_append(&array) == nullptr && !hash_index_insert(&index, 2, 2));
    stop_and_read_counts();
    CHECK(own.allocation_count == 2 && own.refusal_count == 2 && array.count == 1 && index.entry_count == 1);

    // Stopped: nothing is counted and nothing refused.
    CHECK(array_append(&array) != nullptr);
    memory_test_read_counts(&own, &others);
    CHECK(own.allocation_count == 2);

    hash_index_destroy(&index);
    array_destroy(&array);
    arena_destroy(&arena);
}

// The two differ in what they allocate so that the compiler keeps them apart.
__attribute__((noinline)) static bool allocate_at_first_site(Arena *arena) {
    return arena_allocate(arena, 1, 1) != nullptr;
}

__attribute__((noinline)) static bool allocate_at_second_site(Arena *arena) {
    return arena_allocate(arena, 2, 1) != nullptr;
}

// Both from one place, so that the two sites have the same callers wherever a test calls this. A
// build that does not inline has the functions of base/memory.h among the nearest callers, and
// one that does has the caller of this function there.
__attribute__((noinline)) static void allocate_at_both_sites(Arena *arena, bool *is_first_allocated,
                                                             bool *is_second_allocated) {
    *is_first_allocated = allocate_at_first_site(arena);
    *is_second_allocated = allocate_at_second_site(arena);
}

static void test_sites() {
    Arena arena = arena_create(1 << 16);
    static uint64_t sites[8];
    bool is_first_allocated = false;
    bool is_second_allocated = false;
    memory_test_state = {};
    memory_test_state.site_depth = 3;
    memory_test_state.own.sites = sites;
    memory_test_state.own.site_capacity = 4;
    memory_test_start(&memory_test_state);
    for (uint32_t round = 0; round < 3; round += 1) {
        allocate_at_both_sites(&arena, &is_first_allocated, &is_second_allocated);
        CHECK(is_first_allocated && is_second_allocated);
    }
    stop_and_read_counts();
    const void *callers[MEMORY_TEST_REFUSAL_CALLER_LIMIT];
    CHECK(memory_test_read_first_refusal(callers, MEMORY_TEST_REFUSAL_CALLER_LIMIT) == 0);
    CHECK(own.allocation_count == 6);
    CHECK(sites[0] != 0 && sites[1] != 0 && sites[0] != sites[1] && sites[2] == sites[0] && sites[3] == sites[1]);
    CHECK(sites[4] == 0 && sites[5] == 0);

    // The second and third allocation at the second site are refused, whatever is allocated in between.
    uint64_t second_site = sites[1];
    memory_test_state = {};
    memory_test_state.site_depth = 3;
    memory_test_state.own.refused_site = second_site;
    memory_test_state.own.first_refused = 1;
    memory_test_state.own.refused_count = 2;
    memory_test_start(&memory_test_state);
    for (uint32_t round = 0; round < 4; round += 1) {
        allocate_at_both_sites(&arena, &is_first_allocated, &is_second_allocated);
        CHECK(is_first_allocated && is_second_allocated == (round == 0 || round == 3));
    }
    stop_and_read_counts();
    CHECK(own.allocation_count == 8 && own.refused_site_allocation_count == 4);
    CHECK(own.refusal_count == 2);
    // The first refusal names the function it was made in, and no more callers than asked for.
    uint32_t caller_count = memory_test_read_first_refusal(callers, MEMORY_TEST_REFUSAL_CALLER_LIMIT);
    bool is_named = false;
    for (uint32_t index = 0; index < caller_count; index += 1) {
        Dl_info info = {};
        is_named = is_named || (dladdr(callers[index], &info) != 0 && info.dli_sname != nullptr &&
                                strstr(info.dli_sname, "allocate_at_second_site") != nullptr);
    }
    CHECK(caller_count >= 3 && caller_count <= MEMORY_TEST_REFUSAL_CALLER_LIMIT && is_named);
    CHECK(memory_test_read_first_refusal(callers, 2) == 2);
    arena_destroy(&arena);
}

struct OtherThread {
    Arena arena;
    bool is_allocated[4];
};

static void *other_thread_run(void *parameter) {
    OtherThread *other = (OtherThread *)parameter;
    for (uint32_t number = 0; number < 4; number += 1)
        other->is_allocated[number] = arena_allocate(&other->arena, 1, 1) != nullptr;
    return nullptr;
}

static void test_other_threads_are_counted_apart() {
    static OtherThread other;
    other = {};
    other.arena = arena_create(1 << 16);
    Arena arena = arena_create(1 << 16);
    memory_test_state = {};
    memory_test_state.own.first_refused = 0;
    memory_test_state.own.refused_count = 1;
    memory_test_state.others.first_refused = 2;
    memory_test_state.others.refused_count = 1;
    memory_test_start(&memory_test_state);
    pthread_t thread;
    CHECK(pthread_create(&thread, nullptr, other_thread_run, &other) == 0);
    CHECK(pthread_join(thread, nullptr) == 0);
    CHECK(arena_allocate(&arena, 1, 1) == nullptr && arena_allocate(&arena, 1, 1) != nullptr);
    stop_and_read_counts();
    CHECK(other.is_allocated[0] && other.is_allocated[1] && !other.is_allocated[2] && other.is_allocated[3]);
    CHECK(own.allocation_count == 2 && own.refusal_count == 1);
    CHECK(others.allocation_count == 4 && others.refusal_count == 1);
    arena_destroy(&arena);
    arena_destroy(&other.arena);
}

int main() {
    test_refused_allocations_change_nothing();
    test_sites();
    test_other_threads_are_counted_apart();
    return test_finish("base_memory_refusals");
}
