#include "base/memory.h"
#include "base/string.h"
#include "test.h"

static void test_arena() {
    Arena arena = arena_create(64 * 1024);
    CHECK(arena.reserved_size >= 64 * 1024);

    uint8_t *first = arena_allocate(&arena, 10, 1);
    uint64_t *aligned = (uint64_t *)arena_allocate(&arena, 8, 8);
    CHECK(first != nullptr && aligned != nullptr);
    CHECK(((uint64_t)aligned & 7) == 0);
    CHECK((uint8_t *)aligned >= first + 10);

    memset(first, 0xab, 10);
    uint64_t mark = arena.used_size;
    uint8_t *temporary = arena_allocate(&arena, 100, 1);
    memset(temporary, 0xcd, 100);
    arena_rewind(&arena, mark);
    uint8_t *reused = arena_allocate(&arena, 100, 1);
    CHECK(reused == temporary || memory_is_guarded());
    bool is_zero_filled = true;
    for (uint64_t i = 0; i < 100; i++) is_zero_filled = is_zero_filled && reused[i] == 0;
    CHECK(is_zero_filled);
    CHECK(first[9] == 0xab);

    // Rewinding into the last allocation shortens it: its start stays valid and the next
    // allocation takes what was given back.
    uint64_t *shortened = arena_allocate_array<uint64_t>(&arena, 6);
    for (uint64_t i = 0; i < 6; i++) shortened[i] = 0x1111111111111111ull * (i + 1);
    arena_rewind(&arena, arena.used_size - 4 * sizeof(uint64_t));
    uint64_t *following = arena_allocate_array<uint64_t>(&arena, 4);
    CHECK(following == shortened + 2 || memory_is_guarded());
    CHECK(following[0] == 0 && following[1] == 0 && following[2] == 0 && following[3] == 0);
    memset(following, 0xee, 4 * sizeof(uint64_t));
    CHECK(shortened[0] == 0x1111111111111111ull && shortened[1] == 0x2222222222222222ull);
    CHECK(first[9] == 0xab);

    CHECK(arena_allocate(&arena, arena.reserved_size, 1) == nullptr);
    CHECK(arena_allocate(&arena, UINT64_MAX, 1) == nullptr);
    CHECK(arena_allocate_array<uint64_t>(&arena, UINT64_MAX / 2) == nullptr);

    arena_rewind(&arena, 0);
    arena_release_unused(&arena);
    uint8_t *after_release = arena_allocate(&arena, 16, 1);
    CHECK((after_release == arena.memory || memory_is_guarded()) && after_release[0] == 0);
    arena_destroy(&arena);
    CHECK(arena.memory == nullptr);

    // A reservation far larger than physical memory must cost nothing until it is touched.
    Arena huge = arena_create(1ull << 40);
    uint8_t *far = arena_allocate(&huge, 1 << 20, 1);
    CHECK(far != nullptr);
    far[(1 << 20) - 1] = 1;
    arena_destroy(&huge);
}

struct Sample {
    uint64_t id;
    uint32_t weight;
};

static void test_array() {
    Array<Sample> array = array_create<Sample>(8);
    CHECK(array.count == 0 && array.capacity == 8);

    for (uint64_t i = 0; i < 5; i++) {
        Sample *sample = array_append(&array);
        CHECK(sample != nullptr && sample->id == 0);
        sample->id = i;
    }
    Sample *stable_pointer = &array.items[2];

    Sample *inserted = array_insert(&array, 1, 2);
    CHECK(inserted == &array.items[1] && inserted[0].id == 0 && inserted[1].id == 0);
    CHECK(((uint64_t)(array.items + array.capacity) & 16383) == 0);
    inserted[0].id = 100;
    inserted[1].id = 101;
    uint64_t expected_after_insert[] = {0, 100, 101, 1, 2, 3, 4};
    CHECK(array.count == 7);
    for (uint64_t i = 0; i < 7; i++) CHECK(array.items[i].id == expected_after_insert[i]);
    CHECK(stable_pointer == &array.items[2]);

    CHECK(array_append(&array, 2) == nullptr);
    CHECK(array.count == 7);
    CHECK(array_append(&array, 1) != nullptr);
    CHECK(array_append(&array, 1) == nullptr);
    CHECK(array_insert(&array, 0, 1) == nullptr);

    array_remove(&array, 1, 2);
    array_remove(&array, array.count - 1);
    uint64_t expected_after_remove[] = {0, 1, 2, 3, 4};
    CHECK(array.count == 5);
    for (uint64_t i = 0; i < 5; i++) CHECK(array.items[i].id == expected_after_remove[i]);

    array_clear(&array);
    array_release_unused(&array);
    Sample *fresh = array_append(&array);
    CHECK(fresh == array.items && fresh->id == 0);
    array_destroy(&array);
}

static void test_hash_index() {
    HashIndex index = {};
    HashProbe probe;
    CHECK(hash_index_first(&index, 42, &probe) == INVALID_INDEX);
    CHECK(!hash_index_remove(&index, 42, 0));
    CHECK(!hash_index_insert(&index, 42, 0));
    hash_index_clear(&index);
    hash_index_destroy(&index);

    // Model: values[] holds the key of every live entry, indexed by value.
    constexpr uint32_t ENTRY_LIMIT = 20000;
    index = hash_index_create(ENTRY_LIMIT);
    CHECK(hash_index_first(&index, 42, &probe) == INVALID_INDEX);
    Array<uint64_t> key_of_value = array_create<uint64_t>(ENTRY_LIMIT);
    Array<uint8_t> is_live = array_create<uint8_t>(ENTRY_LIMIT);
    uint64_t random_state = 7;
    uint64_t live_count = 0;
    for (uint32_t step = 0; step < 60000; step++) {
        uint64_t roll = random_next(&random_state) % 100;
        if (roll < 60 && key_of_value.count < ENTRY_LIMIT) {
            // A tiny key space forces many entries to share a key.
            uint64_t key = random_next(&random_state) % 500;
            uint32_t value = (uint32_t)key_of_value.count;
            *array_append(&key_of_value) = key;
            *array_append(&is_live) = 1;
            CHECK(hash_index_insert(&index, key, value));
            live_count += 1;
        } else if (key_of_value.count > 0) {
            uint32_t value = (uint32_t)(random_next(&random_state) % key_of_value.count);
            bool was_live = is_live.items[value] != 0;
            CHECK(hash_index_remove(&index, key_of_value.items[value], value) == was_live);
            if (was_live) {
                is_live.items[value] = 0;
                live_count -= 1;
            }
        }
    }
    CHECK(index.entry_count == live_count);

    uint64_t found_count = 0;
    bool all_candidates_are_live_and_match = true;
    for (uint64_t key = 0; key < 500; key++) {
        for (uint32_t value = hash_index_first(&index, key, &probe); value != INVALID_INDEX;
             value = hash_index_next(&index, key, &probe)) {
            found_count += 1;
            if (!is_live.items[value] || key_of_value.items[value] != key) all_candidates_are_live_and_match = false;
        }
    }
    CHECK(all_candidates_are_live_and_match);
    CHECK(found_count == live_count);

    hash_index_clear(&index);
    CHECK(index.entry_count == 0 && hash_index_first(&index, 1, &probe) == INVALID_INDEX);
    CHECK(hash_index_insert(&index, 1, 5));
    CHECK(hash_index_first(&index, 1, &probe) == 5 && hash_index_next(&index, 1, &probe) == INVALID_INDEX);
    hash_index_destroy(&index);
    CHECK(index.keys == nullptr && index.slot_count == 0);

    // A full table refuses and stays intact; a large one is cleared by discarding its pages.
    constexpr uint32_t LARGE_ENTRY_LIMIT = 300000;
    index = hash_index_create(LARGE_ENTRY_LIMIT);
    bool has_inserted_all = true;
    for (uint32_t value = 0; value < LARGE_ENTRY_LIMIT; value++) {
        if (!hash_index_insert(&index, hash_uint64(value), value)) has_inserted_all = false;
    }
    CHECK(has_inserted_all);
    CHECK(!hash_index_insert(&index, 12345, 1));
    CHECK(index.entry_count == LARGE_ENTRY_LIMIT);
    CHECK(hash_index_first(&index, hash_uint64(LARGE_ENTRY_LIMIT - 1), &probe) == LARGE_ENTRY_LIMIT - 1);
    hash_index_clear(&index);
    CHECK(index.entry_count == 0 && hash_index_first(&index, hash_uint64(7), &probe) == INVALID_INDEX);
    CHECK(hash_index_insert(&index, hash_uint64(7), 7) && hash_index_first(&index, hash_uint64(7), &probe) == 7);
    hash_index_destroy(&index);
    array_destroy(&key_of_value);
    array_destroy(&is_live);

    // Two tables place the same keys differently, so no set of keys crowds every table.
    constexpr uint32_t PLACED_KEY_COUNT = 1000;
    HashIndex first = hash_index_create(PLACED_KEY_COUNT);
    HashIndex second = hash_index_create(PLACED_KEY_COUNT);
    CHECK(first.slot_count == second.slot_count);
    for (uint32_t value = 0; value < PLACED_KEY_COUNT; value++) {
        CHECK(hash_index_insert(&first, hash_uint64(value), value));
        CHECK(hash_index_insert(&second, hash_uint64(value), value));
    }
    uint32_t same_slot_count = 0;
    for (uint64_t slot = 0; slot < first.slot_count; slot++) {
        if (first.stored_values[slot] != 0 && first.stored_values[slot] == second.stored_values[slot]) same_slot_count += 1;
    }
    CHECK(same_slot_count < PLACED_KEY_COUNT / 10);
    hash_index_destroy(&first);
    hash_index_destroy(&second);
}

static void test_hash_bytes() {
    uint8_t data[200];
    for (uint32_t i = 0; i < sizeof(data); i++) data[i] = (uint8_t)(i * 31 + 7);

    // Every prefix length exercises a different branch of the hash; all must differ from each other.
    Arena arena = arena_create(1 << 20);
    uint64_t *hashes = arena_allocate_array<uint64_t>(&arena, sizeof(data) + 1);
    uint32_t *order = arena_allocate_array<uint32_t>(&arena, sizeof(data) + 1);
    for (uint32_t size = 0; size <= sizeof(data); size++) {
        hashes[size] = hash_bytes(data, size);
        order[size] = size;
        CHECK(hashes[size] == hash_bytes(data, size));
    }
    sort_pairs_by_key(hashes, order, sizeof(data) + 1, &arena);
    bool all_distinct = true;
    for (uint32_t i = 1; i <= sizeof(data); i++) all_distinct = all_distinct && hashes[i] != hashes[i - 1];
    CHECK(all_distinct);

    uint64_t original = hash_bytes(data, 100);
    data[99] ^= 1;
    CHECK(hash_bytes(data, 100) != original);
    CHECK(hash_bytes(nullptr, 0) == hash_bytes(data, 0));
    arena_destroy(&arena);
}

static void test_sort_pairs() {
    Arena arena = arena_create(8 << 20);
    constexpr uint64_t COUNT = 100000;
    uint64_t *keys = arena_allocate_array<uint64_t>(&arena, COUNT);
    uint32_t *values = arena_allocate_array<uint32_t>(&arena, COUNT);
    uint64_t random_state = 99;
    for (uint64_t i = 0; i < COUNT; i++) {
        // Mix of full-range keys and heavily duplicated small keys.
        keys[i] = (i % 3 == 0) ? random_next(&random_state) : random_next(&random_state) % 64;
        values[i] = (uint32_t)i;
    }
    uint64_t used_before = arena.used_size;
    sort_pairs_by_key(keys, values, COUNT, &arena);
    CHECK(arena.used_size == used_before);

    bool is_sorted_and_stable = true;
    for (uint64_t i = 1; i < COUNT; i++) {
        if (keys[i - 1] > keys[i]) is_sorted_and_stable = false;
        if (keys[i - 1] == keys[i] && values[i - 1] > values[i]) is_sorted_and_stable = false;
    }
    CHECK(is_sorted_and_stable);
    arena_destroy(&arena);
}

static void test_string_basics() {
    String empty = {};
    String abc = string_literal("abc");
    String abd = string_from_c_string("abd");
    CHECK(abc.size == 3);
    CHECK(string_equals(abc, string_literal("abc")) && !string_equals(abc, abd));
    CHECK(string_equals(empty, string_literal("")));
    CHECK(string_compare(abc, abd) < 0 && string_compare(abd, abc) > 0 && string_compare(abc, abc) == 0);
    CHECK(string_compare(string_literal("ab"), abc) < 0 && string_compare(abc, string_literal("ab")) > 0);
    CHECK(string_compare(empty, abc) < 0 && string_compare(empty, empty) == 0);
    CHECK(string_compare(string_literal("\x7f"), string_literal("\x80")) < 0);

    CHECK(string_starts_with(abc, string_literal("ab")) && !string_starts_with(abc, string_literal("b")));
    CHECK(string_starts_with(abc, empty) && !string_starts_with(string_literal("ab"), abc));
    CHECK(string_ends_with(abc, string_literal("bc")) && !string_ends_with(abc, string_literal("ab")));

    String text = string_literal("one two one");
    CHECK(string_find(text, string_literal("one"), 0) == 0);
    CHECK(string_find(text, string_literal("one"), 1) == 8);
    CHECK(string_find(text, string_literal("one"), 9) == INVALID_OFFSET);
    CHECK(string_find(text, string_literal("three"), 0) == INVALID_OFFSET);
    CHECK(string_find(text, empty, 4) == 4);
    CHECK(string_find(text, empty, 100) == INVALID_OFFSET);
    CHECK(string_find_byte(text, 't', 0) == 4 && string_find_byte(text, 'z', 0) == INVALID_OFFSET);
    CHECK(string_find_byte(text, 'o', 11) == INVALID_OFFSET);
    CHECK(string_find_last_byte(text, 'o') == 8 && string_find_last_byte(text, 'z') == INVALID_OFFSET);

    CHECK(string_equals(string_slice(text, 4, 7), string_literal("two")));
    CHECK(string_slice(text, 9, 100).size == 2 && string_slice(text, 50, 60).size == 0);
    CHECK(string_slice(text, 7, 4).size == 0);
    CHECK(string_equals(string_trim(string_literal(" \t a b \r\n")), string_literal("a b")));
    CHECK(string_trim(string_literal(" \n ")).size == 0);

    CHECK(string_equals_ignoring_ascii_case(string_literal("MiXed"), string_literal("mixed")));
    CHECK(!string_equals_ignoring_ascii_case(string_literal("\xc3\x84"), string_literal("\xc3\xa4")));
}

static void test_string_parse() {
    uint64_t value = 0;
    CHECK(string_parse_uint64(string_literal("0"), &value) && value == 0);
    CHECK(string_parse_uint64(string_literal("18446744073709551615"), &value) && value == UINT64_MAX);
    CHECK(!string_parse_uint64(string_literal("18446744073709551616"), &value));
    CHECK(!string_parse_uint64(string_literal(""), &value));
    CHECK(!string_parse_uint64(string_literal("12a"), &value));
    CHECK(!string_parse_uint64(string_literal("-1"), &value));
    CHECK(!string_parse_uint64(string_literal(" 1"), &value));

    CHECK(string_parse_hexadecimal_uint64(string_literal("fF00aB"), &value) && value == 0xff00ab);
    CHECK(string_parse_hexadecimal_uint64(string_literal("ffffffffffffffff"), &value) && value == UINT64_MAX);
    CHECK(!string_parse_hexadecimal_uint64(string_literal("1ffffffffffffffff"), &value));
    CHECK(!string_parse_hexadecimal_uint64(string_literal("0x10"), &value));
    CHECK(!string_parse_hexadecimal_uint64(string_literal(""), &value));

    double number = 0.0;
    CHECK(string_parse_double(string_literal("13.5"), &number) && number == 13.5);
    CHECK(string_parse_double(string_literal("-0.25"), &number) && number == -0.25);
    CHECK(string_parse_double(string_literal("7"), &number) && number == 7.0);
    CHECK(string_parse_double(string_literal(".5"), &number) && number == 0.5);
    CHECK(!string_parse_double(string_literal(""), &number));
    CHECK(!string_parse_double(string_literal("-"), &number));
    CHECK(!string_parse_double(string_literal("."), &number));
    CHECK(!string_parse_double(string_literal("1.2.3"), &number));
    CHECK(!string_parse_double(string_literal("1e5"), &number));
}

static void test_string_builder() {
    Arena arena = arena_create(1 << 16);
    StringBuilder builder = string_builder_create(64, &arena);
    string_builder_append(&builder, string_literal("Ln "));
    string_builder_append_uint64(&builder, 0);
    string_builder_append_byte(&builder, ' ');
    string_builder_append_uint64(&builder, UINT64_MAX);
    string_builder_append_byte(&builder, ' ');
    string_builder_append_int64(&builder, INT64_MIN);
    CHECK(string_equals(string_builder_string(&builder), string_literal("Ln 0 18446744073709551615 -9223372036854775808")));
    CHECK(!builder.is_truncated);

    builder = string_builder_create(64, &arena);
    string_builder_append_hexadecimal(&builder, 0xab, 2);
    string_builder_append_byte(&builder, ' ');
    string_builder_append_hexadecimal(&builder, 0x200b, 4);
    string_builder_append_byte(&builder, ' ');
    string_builder_append_hexadecimal(&builder, 0x1f600, 4);
    string_builder_append_byte(&builder, ' ');
    string_builder_append_hexadecimal(&builder, 0, 2);
    CHECK(string_equals(string_builder_string(&builder), string_literal("AB 200B 1F600 00")));

    builder = string_builder_create(64, &arena);
    string_builder_append_double(&builder, 13.5, 1);
    string_builder_append_byte(&builder, ' ');
    string_builder_append_double(&builder, -0.125, 2);
    string_builder_append_byte(&builder, ' ');
    string_builder_append_double(&builder, 2.999, 2);
    string_builder_append_byte(&builder, ' ');
    string_builder_append_double(&builder, 7.6, 0);
    string_builder_append_byte(&builder, ' ');
    string_builder_append_double(&builder, 1.05, 3);
    CHECK(string_equals(string_builder_string(&builder), string_literal("13.5 -0.13 3.00 8 1.050")));

    builder = string_builder_create(4, &arena);
    string_builder_append(&builder, string_literal("abcdef"));
    CHECK(builder.is_truncated && string_equals(string_builder_string(&builder), string_literal("abcd")));
    string_builder_append_uint64(&builder, 5);
    CHECK(builder.size == 4);

    String copy = string_copy(string_literal("copied"), &arena);
    CHECK(string_equals(copy, string_literal("copied")) && copy.data[copy.size] == 0);
    CHECK(strcmp(string_to_c_string(string_literal("c"), &arena), "c") == 0);
    Arena tiny = arena_create(1);
    arena_allocate(&tiny, tiny.reserved_size, 1);
    CHECK(string_copy(string_literal("x"), &tiny).data == nullptr);
    arena_destroy(&tiny);
    arena_destroy(&arena);
}

static void test_paths() {
    Arena arena = arena_create(1 << 16);
    CHECK(string_equals(path_file_name(string_literal("/a/b/c.txt")), string_literal("c.txt")));
    CHECK(string_equals(path_file_name(string_literal("c.txt")), string_literal("c.txt")));
    CHECK(path_file_name(string_literal("/a/b/")).size == 0);
    CHECK(string_equals(path_directory(string_literal("/a/b/c.txt")), string_literal("/a/b")));
    CHECK(string_equals(path_directory(string_literal("/c.txt")), string_literal("/")));
    CHECK(path_directory(string_literal("c.txt")).size == 0);
    CHECK(string_equals(path_extension(string_literal("/a.b/c.tar.gz")), string_literal("gz")));
    CHECK(path_extension(string_literal("/a.b/Makefile")).size == 0);
    CHECK(path_extension(string_literal("/a/.gitignore")).size == 0);
    CHECK(string_equals(path_extension(string_literal(".config.json")), string_literal("json")));

    CHECK(string_equals(path_join(string_literal("/a"), string_literal("b"), &arena), string_literal("/a/b")));
    CHECK(string_equals(path_join(string_literal("/a/"), string_literal("b"), &arena), string_literal("/a/b")));
    CHECK(string_equals(path_join(string_literal("/"), string_literal("b"), &arena), string_literal("/b")));
    CHECK(string_equals(path_join(string_literal(""), string_literal("b"), &arena), string_literal("b")));

    CHECK(path_is_inside(string_literal("/a/b"), string_literal("/a/b")));
    CHECK(path_is_inside(string_literal("/a/b"), string_literal("/a/b/c")));
    CHECK(!path_is_inside(string_literal("/a/b"), string_literal("/a/bc")));
    CHECK(!path_is_inside(string_literal("/a/b"), string_literal("/a")));
    CHECK(path_is_inside(string_literal("/"), string_literal("/a")));
    CHECK(string_equals(path_relative_to(string_literal("/a/b"), string_literal("/a/b/c/d")), string_literal("c/d")));
    CHECK(path_relative_to(string_literal("/a/b"), string_literal("/a/b")).size == 0);
    CHECK(string_equals(path_relative_to(string_literal("/"), string_literal("/a")), string_literal("a")));
    arena_destroy(&arena);
}

static void test_sort_strings() {
    Arena arena = arena_create(16 << 20);
    constexpr uint64_t COUNT = 20000;
    String *strings = arena_allocate_array<String>(&arena, COUNT);
    uint32_t *indices = arena_allocate_array<uint32_t>(&arena, COUNT);
    uint64_t random_state = 3;
    for (uint64_t i = 0; i < COUNT; i++) {
        // Short strings over a two-letter alphabet: many duplicates and many shared prefixes.
        uint64_t size = random_next(&random_state) % 12;
        uint8_t *bytes = arena_allocate(&arena, size + 1, 1);
        for (uint64_t j = 0; j < size; j++) bytes[j] = (uint8_t)('a' + random_next(&random_state) % 2);
        strings[i] = String{bytes, size};
        indices[i] = (uint32_t)i;
    }
    sort_strings(strings, indices, COUNT);

    bool is_sorted = true;
    uint64_t index_sum = 0;
    for (uint64_t i = 0; i < COUNT; i++) {
        index_sum += indices[i];
        if (i > 0 && string_compare(strings[indices[i - 1]], strings[indices[i]]) > 0) is_sorted = false;
    }
    CHECK(is_sorted);
    CHECK(index_sum == COUNT * (COUNT - 1) / 2);

    // Already-sorted and all-equal inputs are the classic quicksort worst cases.
    for (uint64_t i = 0; i < COUNT; i++) strings[i] = string_literal("same");
    sort_strings(strings, indices, COUNT);
    uint32_t single = 0;
    sort_strings(strings, &single, 1);
    sort_strings(strings, &single, 0);
    arena_destroy(&arena);
}

static void test_helpers() {
    Arena arena = arena_create(1 << 20);
    String directory = test_directory_create(&arena);
    CHECK(directory.size > 0 && directory.data[0] == '/');
    String path = path_join(directory, string_literal("file with space.txt"), &arena);
    String content = string_literal("first\nsecond\n");
    CHECK(test_file_write(path, content));
    String read_back = {};
    test_file_read(path, &arena, &read_back);
    CHECK(string_equals(read_back, content));

    StringBuilder command = string_builder_create(4096, &arena);
    string_builder_append(&command, string_literal("cat '"));
    string_builder_append(&command, path);
    string_builder_append(&command, string_literal("' && mkdir '"));
    string_builder_append(&command, directory);
    string_builder_append(&command, string_literal("/locked' && touch '"));
    string_builder_append(&command, directory);
    string_builder_append(&command, string_literal("/locked/inner' && chmod 000 '"));
    string_builder_append(&command, directory);
    string_builder_append(&command, string_literal("/locked'"));
    String output = {};
    CHECK(test_command_run(string_builder_string(&command), &arena, 1024, &output) == 0);
    CHECK(string_equals(output, content));
    CHECK(test_command_run(string_literal("exit 3"), &arena, 0, nullptr) == 3);
    // Output beyond the capacity is dropped without blocking the command.
    CHECK(test_command_run(string_literal("head -c 100000 /dev/zero"), &arena, 10, &output) == 0);
    CHECK(output.size == 10);

    test_directory_remove(directory);
    test_file_read(path, &arena, &read_back);
    CHECK(read_back.data == nullptr);
    StringBuilder probe = string_builder_create(4096, &arena);
    string_builder_append(&probe, string_literal("test ! -e '"));
    string_builder_append(&probe, directory);
    string_builder_append_byte(&probe, '\'');
    CHECK(test_command_run(string_builder_string(&probe), &arena, 0, nullptr) == 0);
    arena_destroy(&arena);
}

int32_t main() {
    test_helpers();
    test_arena();
    test_array();
    test_hash_index();
    test_hash_bytes();
    test_sort_pairs();
    test_string_basics();
    test_string_parse();
    test_string_builder();
    test_paths();
    test_sort_strings();
    return test_finish("base");
}
