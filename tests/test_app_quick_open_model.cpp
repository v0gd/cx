#include <time.h>

#include "test_app_quick_open_expected.h"

// quick_open_path_match and quick_open_search_index against test_app_quick_open_expected.h: scores
// and orders worked out by hand from the sentences of the header, random patterns over random
// trees and over a tree shaped like a source project, every limit reached and passed by one.

static Arena tree_arena;
static Arena search_arena;

static String text_of(const char *text) {
    return string_from_c_string(text);
}

static QuickOpenSearchResult search_index(const ProjectFileIndex *index, String pattern, QuickOpenSearch *search) {
    arena_rewind(&search_arena, 0);
    return quick_open_search_index(index, pattern, &search_arena, search, nullptr);
}

static bool scores(const char *pattern, const char *path, int32_t expected_score) {
    int32_t score = -1;
    int32_t model_score = -1;
    bool is_match = quick_open_path_match(text_of(pattern), text_of(path), nullptr, &score, nullptr, 0);
    bool is_expected = is_match && score == expected_score &&
                       expected_match(text_of(pattern), text_of(path), &model_score) && model_score == expected_score;
    if (!is_expected)
        fprintf(stderr, "\"%s\" in \"%s\": %s with %d, expected %d\n", pattern, path, is_match ? "a match" : "no match",
                score, expected_score);
    return is_expected;
}

static bool matches_not(const char *pattern, const char *path) {
    int32_t score = -1;
    int32_t model_score = -1;
    return !quick_open_path_match(text_of(pattern), text_of(path), nullptr, &score, nullptr, 0) && score == 0 &&
           !expected_match(text_of(pattern), text_of(path), &model_score);
}

// Each sentence of the score, with sums added up by hand.
static void test_scores_by_hand() {
    constexpr int32_t BEHIND = QUICK_OPEN_SCORE_CONSECUTIVE;
    constexpr int32_t BOUNDARY = QUICK_OPEN_SCORE_BOUNDARY;
    constexpr int32_t NAME = QUICK_OPEN_SCORE_FILE_NAME;
    CHECK(scores("", "", 0) && scores("", "src/a.c", 0) && matches_not("a", "") && matches_not("ab", "ba"));
    // The first byte of the path; a byte elsewhere; a byte of a directory.
    CHECK(scores("a", "a", BOUNDARY + NAME) && scores("a", "xa", NAME) && scores("a", "a/x", BOUNDARY));
    CHECK(scores("a", "xa/x", 0) && scores("x", "a/x", BOUNDARY + NAME));
    // Behind each separator, and behind nothing else.
    CHECK(scores("x", "a/x", BOUNDARY + NAME) && scores("x", "a_x", BOUNDARY + NAME) && scores("x", "a-x", BOUNDARY + NAME));
    CHECK(scores("x", "a.x", BOUNDARY + NAME) && scores("x", "a x", BOUNDARY + NAME) && scores("x", "a+x", NAME));
    CHECK(scores("x", "a,x", NAME) && scores("x", "a\\x", NAME) && scores("x", "a\tx", NAME) && scores("x", "a:x", NAME));
    // An upper case letter behind a lower case one, whatever the case of the pattern.
    CHECK(scores("x", "aX", BOUNDARY + NAME) && scores("X", "aX", BOUNDARY + NAME) && scores("x", "AX", NAME));
    CHECK(scores("x", "1X", NAME) && scores("x", "Ax", NAME) && scores("x", "ax", NAME) && scores("x", "\xC3\xA9X", NAME));
    // Directly behind the byte placed before.
    CHECK(scores("ab", "ab", BOUNDARY + BEHIND + 2 * NAME) && scores("ab", "a_b", 2 * BOUNDARY + 2 * NAME));
    CHECK(scores("ab", "acb", BOUNDARY + 2 * NAME) && scores("ab", "aB", 2 * BOUNDARY + BEHIND + 2 * NAME));
    CHECK(scores("abc", "abc", BOUNDARY + 2 * BEHIND + 3 * NAME) && scores("abc", "a_b_c", 3 * BOUNDARY + 3 * NAME));
    // The "/" itself lies in no file name.
    CHECK(scores("/", "a/b", 0) && scores("a/b", "a/b", 2 * BOUNDARY + 2 * BEHIND + NAME));
    CHECK(scores("/", "/", BOUNDARY) && scores("//", "a//b", BEHIND + BOUNDARY));
    // Every "/" of the pattern needs one of the path.
    CHECK(matches_not("s/a/m", "sam/a_m.cpp") && matches_not("/main", "main/src.cpp") && matches_not("a/", "a"));
    // The largest sum, not the first place: the second "ab" lies in the file name.
    CHECK(scores("ab", "ab/ab", BOUNDARY + BEHIND + 2 * NAME) && scores("ab", "ab/xab", BOUNDARY + BEHIND));
    CHECK(scores("ab", "xab/xab", BEHIND + 2 * NAME) && scores("abc", "ab/c/abxc", BOUNDARY + BEHIND + 3 * NAME));
    // A later byte can make an earlier one give up its better place: "a" at the start is worth
    // more than the "a" behind "x", but only the second one has a "b" directly behind it.
    CHECK(scores("ab", "a_xab", BEHIND + 2 * NAME) && scores("ab", "axxxab", BEHIND + 2 * NAME));
    // ASCII letters match in either case and nothing else is folded.
    CHECK(scores("abc", "ABC", BOUNDARY + 2 * BEHIND + 3 * NAME) && scores("ABC", "abc", BOUNDARY + 2 * BEHIND + 3 * NAME));
    CHECK(scores("z", "Z", BOUNDARY + NAME) && scores("Z", "z", BOUNDARY + NAME) && matches_not("@", "`"));
    CHECK(matches_not("[", "{") && matches_not("\xC3\xA9", "\xC3\x89") && matches_not("\xE9", "\xC9"));
    CHECK(scores("\xC3\xA9", "\xC3\xA9", BOUNDARY + BEHIND + 2 * NAME) && scores("\xA9", "\xC3\xA9", NAME));
    CHECK(scores("\xFF", "a\xFF", NAME) && scores("\x01", "\x01", BOUNDARY + NAME));
}

// A path of exactly the scored size is scored whole; of one more byte the first is not seen, and
// the second counts as the first byte of the path.
static void test_scored_size() {
    constexpr uint64_t LIMIT = QUICK_OPEN_SCORED_PATH_SIZE_LIMIT;
    uint8_t bytes[LIMIT + 2];
    memset(bytes, 'x', sizeof(bytes));
    bytes[0] = 'q';
    bytes[1] = 'a';
    int32_t score = -1;
    int32_t model_score = -1;
    uint32_t offset = 77;
    for (uint64_t size = LIMIT - 1; size <= LIMIT + 2; size += 1) {
        String path = {bytes, size};
        bool is_first_seen = size <= LIMIT;
        bool is_second_seen = size <= LIMIT + 1;
        CHECK(quick_open_path_match(text_of("q"), path, &tree_arena, &score, &offset, 1) == is_first_seen);
        CHECK(expected_match(text_of("q"), path, &model_score) == is_first_seen && score == model_score);
        if (is_first_seen) CHECK(score == QUICK_OPEN_SCORE_BOUNDARY + QUICK_OPEN_SCORE_FILE_NAME && offset == 0);
        CHECK(quick_open_path_match(text_of("a"), path, &tree_arena, &score, &offset, 1) == is_second_seen);
        CHECK(expected_match(text_of("a"), path, &model_score) == is_second_seen && score == model_score);
        if (is_second_seen) {
            CHECK(offset == 1);
            CHECK(score == (size == LIMIT + 1 ? QUICK_OPEN_SCORE_BOUNDARY : 0) + QUICK_OPEN_SCORE_FILE_NAME);
        }
        CHECK(!quick_open_path_match(text_of("qa"), path, nullptr, &score, nullptr, 0) == !is_first_seen);
    }
    // A "/" in front of the scored bytes does not end the directory: the scored bytes are the file name.
    bytes[0] = '/';
    CHECK(quick_open_path_match(text_of("x"), {bytes, LIMIT + 2}, nullptr, &score, nullptr, 0));
    CHECK(score == QUICK_OPEN_SCORE_BOUNDARY + QUICK_OPEN_SCORE_FILE_NAME);
    CHECK(expected_match(text_of("x"), {bytes, LIMIT + 2}, &model_score) && model_score == score);
}

// The places a pattern can have in a path, at the limit and one beyond it: a pattern of 128 times
// "a" in a name of 159 has 32 places for each byte, 4096 in all, and the best placement is the
// first, which begins at the start of the path. One "a" more is 33 places for each: the score is
// that of the last placement.
static void test_place_limit() {
    constexpr int32_t RUN_SCORE = (int32_t)(QUICK_OPEN_PATTERN_SIZE_LIMIT - 1) * QUICK_OPEN_SCORE_CONSECUTIVE +
                                  (int32_t)QUICK_OPEN_PATTERN_SIZE_LIMIT * QUICK_OPEN_SCORE_FILE_NAME;
    static_assert(QUICK_OPEN_PLACE_LIMIT == QUICK_OPEN_PATTERN_SIZE_LIMIT * 32);
    uint8_t bytes[QUICK_OPEN_SCORED_PATH_SIZE_LIMIT];
    memset(bytes, 'a', sizeof(bytes));
    String pattern = {bytes, QUICK_OPEN_PATTERN_SIZE_LIMIT};
    uint32_t offsets[QUICK_OPEN_PATTERN_SIZE_LIMIT];
    int32_t score = -1;
    int32_t model_score = -1;
    uint64_t used_size = tree_arena.used_size;
    for (uint32_t size = QUICK_OPEN_PATTERN_SIZE_LIMIT; size <= QUICK_OPEN_PATTERN_SIZE_LIMIT + 34; size += 1) {
        String path = {bytes, size};
        bool is_limited = size > QUICK_OPEN_PATTERN_SIZE_LIMIT + 31;
        CHECK(quick_open_path_match(pattern, path, &tree_arena, &score, offsets, QUICK_OPEN_PATTERN_SIZE_LIMIT));
        CHECK(score == RUN_SCORE + (is_limited ? 0 : QUICK_OPEN_SCORE_BOUNDARY) && tree_arena.used_size == used_size);
        CHECK(expected_match(pattern, path, &model_score) && model_score == score);
        CHECK(offsets[0] == (is_limited ? size - QUICK_OPEN_PATTERN_SIZE_LIMIT : 0) &&
              placement_sum(pattern, path, offsets) == score);
        int32_t score_alone = -1;
        CHECK(quick_open_path_match(pattern, path, nullptr, &score_alone, nullptr, 0) && score_alone == score);
    }
    // Beyond the limit the last placement needs no table: a scratch arena without room serves.
    Arena small_arena = arena_create(64);
    CHECK(quick_open_path_match(pattern, {bytes, sizeof(bytes)}, &small_arena, &score, offsets,
                                QUICK_OPEN_PATTERN_SIZE_LIMIT));
    CHECK(score == RUN_SCORE && offsets[0] == sizeof(bytes) - QUICK_OPEN_PATTERN_SIZE_LIMIT);
    CHECK(!quick_open_path_match(pattern, {bytes, QUICK_OPEN_PATTERN_SIZE_LIMIT + 31}, &small_arena, &score, offsets,
                                 QUICK_OPEN_PATTERN_SIZE_LIMIT));
    CHECK(score == 0 && small_arena.used_size == 0);
    arena_destroy(&small_arena);
    // The last places are where the file name is: a pattern that the directory repeats is
    // emphasized in the name.
    memcpy(bytes + 300, "/x_", 3);
    String path = {bytes, sizeof(bytes)};
    String short_pattern = {bytes, 16};
    CHECK(quick_open_path_match(short_pattern, path, &tree_arena, &score, offsets, QUICK_OPEN_PATTERN_SIZE_LIMIT));
    CHECK(offsets[0] == sizeof(bytes) - 16 && score == 15 * QUICK_OPEN_SCORE_CONSECUTIVE + 16 * QUICK_OPEN_SCORE_FILE_NAME);
    CHECK(expected_match(short_pattern, path, &model_score) && model_score == score);
    // Eight bytes never reach the limit, whatever the path: the best placement is found, behind the "_".
    String eight = {bytes, 8};
    CHECK(quick_open_path_match(eight, path, &tree_arena, &score, offsets, QUICK_OPEN_PATTERN_SIZE_LIMIT));
    CHECK(offsets[0] == 303 &&
          score == QUICK_OPEN_SCORE_BOUNDARY + 7 * QUICK_OPEN_SCORE_CONSECUTIVE + 8 * QUICK_OPEN_SCORE_FILE_NAME);
    CHECK(expected_match(eight, path, &model_score) && model_score == score);
}

struct OrderCase {
    const char *pattern;
    const char *first_path;
    const char *second_path;
    const char *reason;
};

// clang-format off
static const OrderCase ORDER_CASES[] = {
    {"main.c",  "src/main.c",             "src/mailing/notes.c",     "an exact file name over a scattered match"},
    {"main.c",  "deep/down/below/main.c", "m/a/i/n/dot.c",           "an exact file name over starts of directories"},
    {"utf8.h",  "src/text/utf8.h",        "src/text/utf8_helpers.h", "an exact file name over a name that holds it apart"},
    {"doc",     "src/document.cpp",       "src/undocked.cpp",        "the start of a name over its middle"},
    {"doc",     "src/a_document.cpp",     "src/undocked.cpp",        "the start of a word over the middle of one"},
    {"text",    "src/app/text.cpp",       "src/text/app.cpp",        "the file name over the directory"},
    {"text",    "src/app/context.cpp",    "src/text/app.cpp",        "the middle of the file name over the start of a directory"},
    {"utf8",    "utf8.h",                 "text/utf8.h",             "the shorter path of two with the same score"},
    {"utf8",    "text/utf8.h",            "text/utf8.cpp",           "the shorter path, which is the shorter name here"},
    {"readme",  "README.md",              "readme.md",               "bytes decide between equal scores and sizes: upper case sorts first"},
    {"README",  "README.md",              "readme.md",               "the case of the pattern changes nothing"},
    {"fb",      "fooBar.c",               "fob_x.c",                 "an upper case letter behind a lower case one starts a word"},
    {"app/q",   "src/app/quick_open.h",   "src/apps/x/quick_open.h", "a \"/\" in the pattern is matched like any byte: behind \"app\""},
    {"/main",   "src/main.cpp",           "lib/domain.cpp",          "a \"/\" in front asks for the start of a name"},
    {"a",       "b/a",                    "a/b",                     "one byte: the file name over the directory, same size"},
    {"ab",      "ab.c",                   "a/b.c",                   "two bytes in a row in the name over two starts"},
};
// clang-format on

// Which of two paths comes first, and why. Both orders of the entries give the same rows.
static void test_order_cases() {
    for (uint32_t index = 0; index < sizeof(ORDER_CASES) / sizeof(ORDER_CASES[0]); index += 1) {
        const OrderCase *order_case = &ORDER_CASES[index];
        String pattern = text_of(order_case->pattern);
        ExpectedFile expected_files[2] = {{text_of(order_case->second_path), false, false},
                                          {text_of(order_case->first_path), false, false}};
        for (uint64_t seed = 1; seed <= 4; seed += 1) {
            arena_rewind(&tree_arena, 0);
            ProjectFileIndex index_of_case = index_of_files(expected_files, 2, seed, &tree_arena);
            QuickOpenSearch search;
            CHECK(search_index(&index_of_case, pattern, &search) == QuickOpenSearchResult::Done);
            bool is_expected = search.match_count == 2 && string_equals(match_path(&search, 0), expected_files[1].path) &&
                               string_equals(match_path(&search, 1), expected_files[0].path);
            CHECK(is_expected);
            if (!is_expected) fprintf(stderr, "order case %u failed: %s\n", index, order_case->reason);
            CHECK(search_is_expected(expected_files, 2, pattern, &search));
        }
    }
}

// Ignored files are rows only when no other file matches, and then all of them are what was searched.
static void test_ignored_files() {
    ExpectedFile expected_files[] = {
        {text_of("src/main.cpp"), false, false},    {text_of("build/main.o"), true, false},
        {text_of("build/main.cpp.o"), true, false}, {text_of("out.log"), true, false},
        {text_of("docs/logo.png"), false, false},   {text_of("link.log"), true, true},
        {text_of("empty/"), false, false},          {text_of("logs/"), true, false},
    };
    uint32_t file_count = sizeof(expected_files) / sizeof(expected_files[0]);
    const char *const patterns[] = {"main", "main.o", "log", ".log", "o", "", "zz", "empty", "logs", "build", "L"};
    for (uint32_t index = 0; index < sizeof(patterns) / sizeof(patterns[0]); index += 1) {
        arena_rewind(&tree_arena, 0);
        ProjectFileIndex tree_index = index_of_files(expected_files, file_count, index, &tree_arena);
        QuickOpenSearch search;
        CHECK(search_index(&tree_index, text_of(patterns[index]), &search) == QuickOpenSearchResult::Done);
        CHECK(search_is_expected(expected_files, file_count, text_of(patterns[index]), &search));
    }
    arena_rewind(&tree_arena, 0);
    ProjectFileIndex tree_index = index_of_files(expected_files, file_count, 9, &tree_arena);
    QuickOpenSearch search;
    CHECK(search_index(&tree_index, text_of("main"), &search) == QuickOpenSearchResult::Done);
    CHECK(search.match_count == 1 && !search.is_ignored && search.file_count == 2 && search.matching_file_count == 1);
    CHECK(search_index(&tree_index, text_of("main.o"), &search) == QuickOpenSearchResult::Done);
    CHECK(search.match_count == 2 && search.is_ignored && search.file_count == 4 && search.matching_file_count == 2);
    CHECK(string_equals(match_path(&search, 0), text_of("build/main.o")));
    // A symbolic link is searched like a file; directories are not, with or without entries.
    CHECK(search_index(&tree_index, text_of(".log"), &search) == QuickOpenSearchResult::Done);
    CHECK(search.match_count == 2 && search.is_ignored && string_equals(match_path(&search, 0), text_of("out.log")));
    CHECK(string_equals(match_path(&search, 1), text_of("link.log")));
    CHECK(search_index(&tree_index, text_of("empty"), &search) == QuickOpenSearchResult::Done);
    CHECK(search.match_count == 0 && !search.is_ignored && search.file_count == 2 && search.matching_file_count == 0);
    CHECK(search_index(&tree_index, text_of("logs"), &search) == QuickOpenSearchResult::Done && search.match_count == 0);
}

static const uint8_t TREE_BYTES[] = {'a', 'b', 'c', 'e',  'A',  'B',  'E',  '_', '-',
                                     '.', ' ', '7', 0xC3, 0xA9, 0xFF, 0x01, 'x'};

static String random_name(uint64_t *seed, uint64_t size_limit, Arena *arena) {
    uint64_t size = 1 + random_next(seed) % size_limit;
    uint8_t *bytes = arena_allocate(arena, size, 1);
    ASSERT(bytes != nullptr);
    for (uint64_t offset = 0; offset < size; offset += 1) bytes[offset] = TREE_BYTES[random_next(seed) % sizeof(TREE_BYTES)];
    return {bytes, size};
}

// Some bytes of the scored part of `path` in order, letters in either case: a pattern it matches.
static String random_pattern_of_path(uint64_t *seed, String path, uint64_t size_limit, Arena *arena) {
    String text = path_scored_bytes(path);
    uint64_t wanted_size = minimum<uint64_t>(1 + random_next(seed) % size_limit, text.size);
    uint8_t *bytes = arena_allocate(arena, wanted_size + 1, 1);
    ASSERT(bytes != nullptr);
    uint64_t size = 0;
    for (uint64_t offset = 0; offset < text.size && size < wanted_size; offset += 1) {
        // Each of the bytes still needed is taken from the bytes that are left with the same chance.
        if (random_next(seed) % (text.size - offset) >= wanted_size - size) continue;
        uint8_t byte = text.data[offset];
        if (random_next(seed) % 3 == 0 && byte >= 'a' && byte <= 'z') byte = (uint8_t)(byte - 32);
        if (random_next(seed) % 3 == 0 && byte >= 'A' && byte <= 'Z') byte = (uint8_t)(byte + 32);
        bytes[size] = byte;
        size += 1;
    }
    return {bytes, size};
}

// quick_open_path_match alone: random patterns over random paths of every size around what is
// scored, with and without the placement.
static void test_random_paths() {
    uint64_t seed = 0x51A7E;
    uint64_t failure_count = test_failure_count;
    uint32_t round_count = test_is_measuring() ? 6000 : 500;
    uint32_t match_count = 0;
    for (uint32_t round = 0; round < round_count; round += 1) {
        arena_rewind(&tree_arena, 0);
        uint64_t size_limit = round % 8 == 0 ? 2 * QUICK_OPEN_SCORED_PATH_SIZE_LIMIT : (round % 3 == 0 ? 90 : 20);
        String path = random_name(&seed, size_limit, &tree_arena);
        for (uint64_t offset = 0; offset < path.size; offset += 1) {
            if (random_next(&seed) % 10 == 0) ((uint8_t *)path.data)[offset] = '/';
        }
        uint64_t pattern_size_limit = round % 16 == 5 ? QUICK_OPEN_PATTERN_SIZE_LIMIT + 2 : 1 + round % 9;
        String pattern = random_next(&seed) % 5 == 0 ? random_name(&seed, 4, &tree_arena)
                                                     : random_pattern_of_path(&seed, path, pattern_size_limit, &tree_arena);
        uint32_t offsets[QUICK_OPEN_PATTERN_SIZE_LIMIT + 2];
        int32_t score = -1;
        int32_t score_alone = -1;
        int32_t model_score = -1;
        uint64_t used_size = tree_arena.used_size;
        bool is_expected_match = expected_match(pattern, path, &model_score);
        bool is_match =
            quick_open_path_match(pattern, path, &tree_arena, &score, offsets, QUICK_OPEN_PATTERN_SIZE_LIMIT + 2);
        CHECK(is_match == is_expected_match && score == model_score && tree_arena.used_size == used_size);
        CHECK(quick_open_path_match(pattern, path, nullptr, &score_alone, nullptr, 0) == is_match && score_alone == score);
        if (is_match) CHECK(placement_sum(pattern, path, offsets) == score);
        match_count += is_match ? 1 : 0;
        test_report_round("test_random_paths", 0x51A7E, round, failure_count);
    }
    CHECK(match_count > round_count / 2 && match_count < round_count);
}

static ExpectedFile tree_files[EXPECTED_FILE_LIMIT];
static uint32_t tree_file_count;

static void tree_add_file(String path, bool is_ignored, bool is_symbolic_link) {
    ASSERT(tree_file_count < EXPECTED_FILE_LIMIT);
    tree_files[tree_file_count] = {path, is_ignored, is_symbolic_link};
    tree_file_count += 1;
}

static String path_of(String directory, String name, bool is_directory, Arena *arena) {
    uint8_t *bytes = arena_allocate(arena, directory.size + name.size + 1, 1);
    ASSERT(bytes != nullptr);
    if (directory.size > 0) memcpy(bytes, directory.data, directory.size);
    memcpy(bytes + directory.size, name.data, name.size);
    bytes[directory.size + name.size] = '/';
    return {bytes, directory.size + name.size + (is_directory ? 1 : 0)};
}

static bool tree_has_path(String path) {
    for (uint32_t index = 0; index < tree_file_count; index += 1) {
        String other = tree_files[index].path;
        if (string_equals(other, path)) return true;
        // A file and a directory of one name cannot stand side by side.
        if (other.size == path.size + 1 && string_starts_with(other, path) && other.data[path.size] == '/') return true;
        if (path.size == other.size + 1 && string_starts_with(path, other) && path.data[other.size] == '/') return true;
    }
    return false;
}

// Adds random entries below `directory`, whose path ends in "/" unless it is the project directory.
static void tree_add_random_entries(uint64_t *seed, String directory, uint32_t depth, uint32_t file_limit,
                                    uint64_t name_size_limit, bool is_ignored) {
    uint64_t count = 1 + random_next(seed) % 10;
    for (uint64_t index = 0; index < count && tree_file_count < file_limit; index += 1) {
        String name = random_name(seed, name_size_limit, &tree_arena);
        bool is_directory = random_next(seed) % 4 == 0 && depth < 5;
        bool is_entry_ignored = is_ignored || random_next(seed) % 8 == 0;
        String path = path_of(directory, name, is_directory, &tree_arena);
        if (path.size > PROJECT_FILE_PATH_SIZE_LIMIT - 300 || tree_has_path(path)) continue;
        if (!is_directory) {
            tree_add_file(path, is_entry_ignored, random_next(seed) % 6 == 0);
            continue;
        }
        uint32_t count_before = tree_file_count;
        tree_add_random_entries(seed, path, depth + 1, file_limit, name_size_limit, is_entry_ignored);
        if (tree_file_count == count_before) tree_add_file(path, false, false);
    }
}

// Searches `pattern` in two indexes of tree_files that differ in the order of their entries: both
// give the rows of the header.
static void check_search(const ProjectFileIndex *index, const ProjectFileIndex *shuffled_index, String pattern) {
    QuickOpenSearch search;
    CHECK(search_index(index, pattern, &search) == QuickOpenSearchResult::Done);
    CHECK(search_is_expected(tree_files, tree_file_count, pattern, &search));
    CHECK(search_index(shuffled_index, pattern, &search) == QuickOpenSearchResult::Done);
    CHECK(search_is_expected(tree_files, tree_file_count, pattern, &search));
}

// Random trees of names made of few bytes, some of them not UTF-8, so that a pattern matches many
// paths in many ways and scores are often equal. Every third tree has names of up to 200 bytes,
// with paths beyond what is scored.
static void test_random_trees() {
    uint64_t seed = 0x7A11;
    uint64_t failure_count = test_failure_count;
    uint32_t round_count = test_is_measuring() ? 40 : 6;
    uint32_t full_count = 0;
    uint32_t ignored_count = 0;
    for (uint32_t round = 0; round < round_count; round += 1) {
        arena_rewind(&tree_arena, 0);
        tree_file_count = 0;
        uint32_t file_limit = round % 4 == 1 ? 1500 : 200;
        uint64_t name_size_limit = round % 3 == 2 ? 200 : 8;
        while (tree_file_count < file_limit / 2)
            tree_add_random_entries(&seed, {}, 0, file_limit, name_size_limit, round % 5 == 3);
        ProjectFileIndex index = index_of_files(tree_files, tree_file_count, round, &tree_arena);
        ProjectFileIndex shuffled_index = index_of_files(tree_files, tree_file_count, round + 1000, &tree_arena);
        CHECK(index.entry_count == shuffled_index.entry_count && index.names_size == shuffled_index.names_size);
        uint32_t pattern_count = test_is_measuring() ? 40 : 16;
        for (uint32_t pattern_round = 0; pattern_round < pattern_count; pattern_round += 1) {
            uint64_t used_size = tree_arena.used_size;
            String path = tree_files[random_next(&seed) % tree_file_count].path;
            String pattern = pattern_round % 4 == 0
                                 ? random_name(&seed, 3, &tree_arena)
                                 : random_pattern_of_path(&seed, path, 1 + pattern_round % 6, &tree_arena);
            if (pattern_round == 1) pattern = {};
            check_search(&index, &shuffled_index, pattern);
            QuickOpenSearch search;
            CHECK(search_index(&index, pattern, &search) == QuickOpenSearchResult::Done);
            full_count += search.matching_file_count > QUICK_OPEN_MATCH_LIMIT ? 1 : 0;
            ignored_count += search.is_ignored ? 1 : 0;
            arena_rewind(&tree_arena, used_size);
        }
        test_report_round("test_random_trees", 0x7A11, round, failure_count);
    }
    CHECK(full_count > 0 && ignored_count > 0);
}

static const char *const SOURCE_MODULES[] = {"app",      "base",   "diff",   "file", "git",
                                             "platform", "render", "syntax", "text", "view"};
static const char *const SOURCE_PARTS[] = {"document", "memory",    "string",  "layout", "view",       "glyph_atlas",
                                           "index",    "job_queue", "command", "search", "quick_open", "unicode",
                                           "utf8",     "pack",      "ignore",  "window", "main",       "draw",
                                           "lexer",    "line_hash", "Makefile"};
static const char *const SOURCE_EXTENSIONS[] = {".cpp", ".h", ".mm", ".inc", ".md", ""};

static void tree_add_path(const char *path, bool is_ignored) {
    String text = string_copy(text_of(path), &tree_arena);
    ASSERT(text.data != nullptr);
    if (!tree_has_path(text)) tree_add_file(text, is_ignored, false);
}

// A tree shaped like a source project: src/<module>/<part><extension>, the tests beside them, a
// library with nested directories of the same names, documents with spaces and upper case, and
// what a build leaves behind, which is ignored.
static void tree_add_source_project(uint64_t *seed, uint32_t file_count) {
    char path[256];
    tree_add_path("README.md", false);
    tree_add_path("CMakeLists.txt", false);
    tree_add_path("Makefile", false);
    tree_add_path("docs/Getting Started.md", false);
    tree_add_path("docs/design/Text Layout.md", false);
    tree_add_path("build/CMakeCache.txt", true);
    tree_add_path("compile_commands.json", true);
    while (tree_file_count < file_count) {
        const char *module = SOURCE_MODULES[random_next(seed) % 10];
        const char *part = SOURCE_PARTS[random_next(seed) % 21];
        const char *extension = SOURCE_EXTENSIONS[random_next(seed) % 6];
        uint64_t number = random_next(seed) % 40;
        switch (random_next(seed) % 8) {
        case 0: snprintf(path, sizeof(path), "tests/test_%s_%s.cpp", module, part); break;
        case 1: snprintf(path, sizeof(path), "tests/test_%s_%s_%llu.cpp", module, part, (unsigned long long)number); break;
        case 2: snprintf(path, sizeof(path), "third_party/%s/include/%s/%s.h", part, part, module); break;
        case 3: snprintf(path, sizeof(path), "build/src/%s/%s%s.o", module, part, extension); break;
        case 4:
            snprintf(path, sizeof(path), "src/%s/%s%llu/%sView%s", module, part, (unsigned long long)number, part,
                     extension);
            break;
        default: snprintf(path, sizeof(path), "src/%s/%s%s", module, part, extension); break;
        }
        tree_add_path(path, string_starts_with(text_of(path), text_of("build/")));
    }
}

static const char *const SOURCE_PATTERNS[] = {
    "",    "main",      "main.cpp", "Makefile", "makefile", "mk",       "readme", "utf8",     "utf8.h",  "u8",
    "qo",  "quickopen", "QO",       "srcapp",   "src/app/", "s/a/m",    "/",      ".h",       "test",    "testtextutf8",
    "ga",  "GA",        "lh",       "getting",  "g s",      "text lay", "view",   "viewview", "View",    "o",
    ".o",  "cache",     "json",     "zzz",      "e",        "a",        "_",      " ",        "docview", "3",
    "inc", "include",   "tp",       "third",    "appview7", "m",        "cmake",  "CML",      "build",   "b/s/a",
};

// Patterns a user would type, and random ones, over the source project; two orders of its entries.
static void test_source_project() {
    uint64_t seed = 0x50CE;
    uint64_t failure_count = test_failure_count;
    arena_rewind(&tree_arena, 0);
    tree_file_count = 0;
    tree_add_source_project(&seed, test_is_measuring() ? 4000 : 700);
    ProjectFileIndex index = index_of_files(tree_files, tree_file_count, 1, &tree_arena);
    ProjectFileIndex shuffled_index = index_of_files(tree_files, tree_file_count, 2, &tree_arena);
    for (uint32_t pattern_index = 0; pattern_index < sizeof(SOURCE_PATTERNS) / sizeof(SOURCE_PATTERNS[0]);
         pattern_index += 1) {
        check_search(&index, &shuffled_index, text_of(SOURCE_PATTERNS[pattern_index]));
        test_report_round("test_source_project pattern", 0x50CE, pattern_index, failure_count);
    }
    uint32_t round_count = test_is_measuring() ? 150 : 30;
    for (uint32_t round = 0; round < round_count; round += 1) {
        uint64_t used_size = tree_arena.used_size;
        String path = tree_files[random_next(&seed) % tree_file_count].path;
        check_search(&index, &shuffled_index, random_pattern_of_path(&seed, path, 1 + round % 12, &tree_arena));
        arena_rewind(&tree_arena, used_size);
        test_report_round("test_source_project", 0x50CE, round, failure_count);
    }
    // What the eye expects at the top.
    QuickOpenSearch search;
    CHECK(search_index(&index, text_of("makefile"), &search) == QuickOpenSearchResult::Done);
    CHECK(string_equals(match_path(&search, 0), text_of("Makefile")));
    CHECK(search_index(&index, text_of("readme"), &search) == QuickOpenSearchResult::Done);
    CHECK(string_equals(match_path(&search, 0), text_of("README.md")));
    CHECK(search_index(&index, text_of("text lay"), &search) == QuickOpenSearchResult::Done);
    CHECK(string_equals(match_path(&search, 0), text_of("docs/design/Text Layout.md")));
    CHECK(search_index(&index, text_of("cmakecache"), &search) == QuickOpenSearchResult::Done);
    CHECK(search.is_ignored && string_equals(match_path(&search, 0), text_of("build/CMakeCache.txt")));
}

// The table of the matches at its limit: one match fewer, exactly as many, one more and many
// more. All scores are equal, so the rows are the shortest names and of those the first by bytes;
// the file that has no room is the one that would be the last row.
static void test_match_limit() {
    const uint32_t file_counts[] = {QUICK_OPEN_MATCH_LIMIT - 1, QUICK_OPEN_MATCH_LIMIT, QUICK_OPEN_MATCH_LIMIT + 1,
                                    3 * QUICK_OPEN_MATCH_LIMIT + 7};
    for (uint32_t index_of_count = 0; index_of_count < 4; index_of_count += 1) {
        uint32_t file_count = file_counts[index_of_count];
        arena_rewind(&tree_arena, 0);
        tree_file_count = 0;
        char path[64];
        for (uint32_t number = 0; number < file_count; number += 1) {
            snprintf(path, sizeof(path), "d%u/x%04u%s", number % 7, number, number % 3 == 0 ? "" : "y");
            tree_add_path(path, false);
        }
        tree_add_path("other", false);
        tree_add_path("ignored/x", true);
        for (uint64_t seed = 0; seed < 3; seed += 1) {
            ProjectFileIndex index = index_of_files(tree_files, tree_file_count, seed, &tree_arena);
            QuickOpenSearch search;
            CHECK(search_index(&index, text_of("x"), &search) == QuickOpenSearchResult::Done);
            CHECK(search.match_count == minimum(file_count, QUICK_OPEN_MATCH_LIMIT) &&
                  search.matching_file_count == file_count);
            CHECK(search.file_count == file_count + 1 && !search.is_ignored);
            CHECK(search_is_expected(tree_files, tree_file_count, text_of("x"), &search));
        }
    }
}

// A pattern at its size limit is searched, one byte more matches nothing and the files are counted
// all the same; an empty pattern matches every file with the score 0.
static void test_pattern_sizes() {
    arena_rewind(&tree_arena, 0);
    tree_file_count = 0;
    uint8_t *name = arena_allocate(&tree_arena, 300, 1);
    ASSERT(name != nullptr);
    for (uint32_t offset = 0; offset < 300; offset += 1) name[offset] = (uint8_t)('a' + offset % 26);
    tree_add_file({name, 300}, false, false);
    tree_add_file({name, QUICK_OPEN_PATTERN_SIZE_LIMIT}, false, false);
    tree_add_file({name, QUICK_OPEN_PATTERN_SIZE_LIMIT - 1}, false, false);
    tree_add_path("ignored/abc", true);
    ProjectFileIndex index = index_of_files(tree_files, tree_file_count, 3, &tree_arena);
    QuickOpenSearch search;
    for (uint64_t size = QUICK_OPEN_PATTERN_SIZE_LIMIT - 1; size <= QUICK_OPEN_PATTERN_SIZE_LIMIT + 1; size += 1) {
        CHECK(search_index(&index, {name, size}, &search) == QuickOpenSearchResult::Done);
        CHECK(search_is_expected(tree_files, tree_file_count, {name, size}, &search) && search.file_count == 3);
        uint32_t expected_count =
            size == QUICK_OPEN_PATTERN_SIZE_LIMIT - 1 ? 3 : (size == QUICK_OPEN_PATTERN_SIZE_LIMIT ? 2 : 0);
        CHECK(search.match_count == expected_count && search.matching_file_count == expected_count && !search.is_ignored);
    }
    CHECK(search_index(&index, {}, &search) == QuickOpenSearchResult::Done);
    CHECK(search.match_count == 3 && search.matches[0].score == 0 &&
          search_is_expected(tree_files, tree_file_count, {}, &search));
    // An index without entries, and the zero-filled one a project has before its first build.
    ProjectFileIndex empty_index = index_of_files(tree_files, 0, 0, &tree_arena);
    CHECK(empty_index.entry_count == 1 && search_index(&empty_index, text_of("a"), &search) == QuickOpenSearchResult::Done);
    CHECK(search.match_count == 0 && search.file_count == 0 && search.matching_file_count == 0 && !search.is_ignored);
    ProjectFileIndex zero_index = {};
    CHECK(search_index(&zero_index, text_of("a"), &search) == QuickOpenSearchResult::Done && search.match_count == 0);
}

// A search in an arena of every size up to what it needs: it is refused in each that is too
// small, at whichever allocation the room ends, and leaves the arena as it found it.
static void test_arena_sizes() {
    uint64_t seed = 0xA2E;
    arena_rewind(&tree_arena, 0);
    tree_file_count = 0;
    tree_add_source_project(&seed, 600);
    ProjectFileIndex index = index_of_files(tree_files, tree_file_count, 1, &tree_arena);
    String pattern = text_of("srcview");
    QuickOpenSearch search;
    CHECK(search_index(&index, pattern, &search) == QuickOpenSearchResult::Done && search.match_count > 20);
    uint64_t needed_size = search_arena.used_size;
    CHECK(needed_size < (3ull << 19));
    uint32_t refused_count = 0;
    uint32_t done_count = 0;
    uint64_t step = memory_is_guarded() ? 8191 : 1021;
    uint64_t size = 0;
    // In steps up to what the result takes, then byte by byte until the search has room for the
    // table of its placements as well, then twice more.
    while (done_count < 3) {
        Arena arena = arena_create(size + 64);
        uint8_t *filler = arena_allocate(&arena, arena.reserved_size - size, 1);
        uint64_t used_size = arena.used_size;
        QuickOpenSearchResult result = quick_open_search_index(&index, pattern, &arena, &search, nullptr);
        CHECK(filler != nullptr && arena.reserved_size - used_size == size);
        if (result == QuickOpenSearchResult::Done) {
            done_count += 1;
            CHECK(search_is_expected(tree_files, tree_file_count, pattern, &search));
        } else {
            CHECK(result == QuickOpenSearchResult::ArenaFull && arena.used_size == used_size && done_count == 0);
            CHECK(search.matches == nullptr && search.match_count == 0 && search.file_count == 0 && search.text == nullptr);
            refused_count += 1;
        }
        arena_destroy(&arena);
        size += size + step < needed_size || done_count > 0 ? step : 1;
        if (size > 2 * needed_size) break;
    }
    CHECK(refused_count > 100 && done_count == 3 && size >= needed_size && size < needed_size + 3 * step + 65536);
}

static uint64_t thread_time_nanoseconds() {
    return clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
}

// The most work a search can be: every file has exactly QUICK_OPEN_PLACE_LIMIT places for a
// pattern at its size limit, and every place holds the byte. The names differ in a number behind
// the places, so all scores are equal and the rows are the first names by bytes.
static void test_most_work() {
    constexpr uint32_t RUN_SIZE = QUICK_OPEN_PATTERN_SIZE_LIMIT + 31;
    uint32_t file_count = test_is_measuring() ? 20000 : 1000;
    arena_rewind(&tree_arena, 0);
    tree_file_count = 0;
    for (uint32_t number = 0; number < file_count; number += 1) {
        uint8_t *name = arena_allocate(&tree_arena, RUN_SIZE + 16, 1);
        ASSERT(name != nullptr);
        memset(name, 'a', RUN_SIZE);
        int32_t suffix_size = snprintf((char *)name + RUN_SIZE, 16, "_%07u", file_count - 1 - number);
        tree_add_file({name, RUN_SIZE + (uint64_t)suffix_size}, false, false);
    }
    ProjectFileIndex index = index_of_files(tree_files, tree_file_count, 5, &tree_arena);
    uint8_t pattern_bytes[QUICK_OPEN_PATTERN_SIZE_LIMIT];
    memset(pattern_bytes, 'A', sizeof(pattern_bytes));
    String pattern = {pattern_bytes, sizeof(pattern_bytes)};
    QuickOpenSearch search;
    uint64_t start = thread_time_nanoseconds();
    CHECK(search_index(&index, pattern, &search) == QuickOpenSearchResult::Done);
    double microseconds_a_file = (double)(thread_time_nanoseconds() - start) / 1e3 / (double)file_count;
    if (test_is_measuring()) {
        printf("%u files with %u places each for a pattern of %u bytes: %.2f us a file, %.1f s for a million\n", file_count,
               QUICK_OPEN_PLACE_LIMIT, QUICK_OPEN_PATTERN_SIZE_LIMIT, microseconds_a_file, microseconds_a_file);
    }
    CHECK(search.match_count == QUICK_OPEN_MATCH_LIMIT && search.matching_file_count == file_count);
    constexpr int32_t SCORE = QUICK_OPEN_SCORE_BOUNDARY +
                              (int32_t)(QUICK_OPEN_PATTERN_SIZE_LIMIT - 1) * QUICK_OPEN_SCORE_CONSECUTIVE +
                              (int32_t)QUICK_OPEN_PATTERN_SIZE_LIMIT * QUICK_OPEN_SCORE_FILE_NAME;
    for (uint32_t row = 0; row < search.match_count; row += 1) {
        char suffix[16];
        snprintf(suffix, sizeof(suffix), "_%07u", row);
        String path = match_path(&search, row);
        CHECK(search.matches[row].score == SCORE && path.size == RUN_SIZE + 8 && string_ends_with(path, text_of(suffix)));
        CHECK(search.offsets[search.matches[row].offsets_index] == 0);
    }
    int32_t model_score = -1;
    CHECK(expected_match(pattern, match_path(&search, 0), &model_score) && model_score == SCORE);
    // A million such files stay within seconds: where every placement of every path is compared
    // without a limit, a file of 512 bytes costs 16 times the places.
    if (test_is_measuring()) CHECK(microseconds_a_file < 25.0);
}

struct CancelledSearch {
    const ProjectFileIndex *index;
    String pattern;
    JobControl control;
    QuickOpenSearchResult result;
    uint64_t end_nanoseconds;
    uint64_t arena_used_size;
};

// The entry point the OS demands for a thread.
static void *cancelled_search_thread_entry(void *parameter) {
    CancelledSearch *cancelled = (CancelledSearch *)parameter;
    QuickOpenSearch search;
    cancelled->result =
        quick_open_search_index(cancelled->index, cancelled->pattern, &search_arena, &search, &cancelled->control);
    cancelled->end_nanoseconds = time_now_nanoseconds();
    cancelled->arena_used_size = search_arena.used_size;
    return nullptr;
}

// A search that is asked to stop while it runs ends soon after: over files that are the most
// work, and over files that do not match. tree_files are those of test_most_work.
static void test_cancellation() {
    ProjectFileIndex index = index_of_files(tree_files, tree_file_count, 6, &tree_arena);
    uint8_t pattern_bytes[QUICK_OPEN_PATTERN_SIZE_LIMIT];
    memset(pattern_bytes, 'a', sizeof(pattern_bytes));
    const String patterns[] = {{pattern_bytes, sizeof(pattern_bytes)}, text_of("aaaaz"), text_of("a")};
    const char *const labels[] = {"the most work", "no match", "one letter"};
    for (uint32_t pattern_index = 0; pattern_index < 3; pattern_index += 1) {
        double longest_milliseconds = 0.0;
        uint32_t cancelled_count = 0;
        for (uint32_t round = 0; round < 20; round += 1) {
            arena_rewind(&search_arena, 0);
            CancelledSearch cancelled = {};
            cancelled.index = &index;
            cancelled.pattern = patterns[pattern_index];
            pthread_t thread;
            CHECK(pthread_create(&thread, nullptr, cancelled_search_thread_entry, &cancelled) == 0);
            usleep(200 + 150 * round);
            uint64_t request_nanoseconds = time_now_nanoseconds();
            cancelled.control.is_cancel_requested.store(true);
            pthread_join(thread, nullptr);
            CHECK(cancelled.result == QuickOpenSearchResult::Cancelled || cancelled.result == QuickOpenSearchResult::Done);
            if (cancelled.result != QuickOpenSearchResult::Cancelled) continue;
            cancelled_count += 1;
            CHECK(cancelled.arena_used_size == 0);
            uint64_t waited_nanoseconds =
                cancelled.end_nanoseconds - minimum(cancelled.end_nanoseconds, request_nanoseconds);
            longest_milliseconds = maximum(longest_milliseconds, (double)waited_nanoseconds / 1e6);
        }
        if (test_is_measuring()) {
            printf("a search of %u files (%s) asked to stop while it runs: %u of 20 ended early, at most %.2f ms after "
                   "the request\n",
                   tree_file_count, labels[pattern_index], cancelled_count, longest_milliseconds);
        }
    }
}

int main() {
    tree_arena = arena_create(1ull << 30);
    search_arena = arena_create(16ull << 20);
    test_scores_by_hand();
    test_scored_size();
    test_place_limit();
    test_order_cases();
    test_ignored_files();
    test_random_paths();
    test_random_trees();
    test_source_project();
    test_match_limit();
    test_pattern_sizes();
    test_arena_sizes();
    test_most_work();
    test_cancellation();
    arena_destroy(&search_arena);
    arena_destroy(&tree_arena);
    return test_finish("app_quick_open_model");
}
