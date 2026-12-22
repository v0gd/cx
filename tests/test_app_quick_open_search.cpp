#include <cstdio>

#include "app/quick_open.h"
#include "file_test_helpers.h"
#include "test_app_quick_open_model.h"

// The matching, the score and the search of an index, against the model of
// test_app_quick_open_model.h and against cases written by hand. Nothing here needs a window or a
// directory: the indexes are made in memory.

static Arena tree_arena;
static Arena search_arena;

static String text_of(const char *text) {
    return string_from_c_string(text);
}

// Adds files by their paths, which are sorted first so that every directory is added once.
static void tree_add_paths(ModelTree *tree, const String *paths, const bool *are_ignored, uint32_t path_count) {
    uint32_t *order = arena_allocate_array<uint32_t>(tree->arena, path_count);
    ASSERT(order != nullptr);
    for (uint32_t index = 0; index < path_count; index += 1) order[index] = index;
    sort_strings(paths, order, path_count);
    for (uint32_t index = 0; index < path_count; index += 1) {
        String path = paths[order[index]];
        uint64_t separator = string_find_last_byte(path, '/');
        String directory = separator == INVALID_OFFSET ? String{} : string_slice(path, 0, separator + 1);
        while (tree->depth > 0 && !string_starts_with(directory, {tree->path, tree->open_path_sizes[tree->depth]})) {
            model_tree_end_directory(tree);
        }
        while (tree->open_path_sizes[tree->depth] < directory.size) {
            uint64_t start = tree->open_path_sizes[tree->depth];
            uint64_t end = string_find_byte(directory, '/', start);
            CHECK(model_tree_add(tree, string_slice(directory, start, end), ProjectFileKind::Directory, false));
        }
        String name = string_slice(path, directory.size, path.size);
        CHECK(model_tree_add(tree, name, ProjectFileKind::File, are_ignored != nullptr && are_ignored[order[index]]));
    }
}

static QuickOpenSearchResult search_index(const ProjectFileIndex *index, String pattern, QuickOpenSearch *search) {
    arena_rewind(&search_arena, 0);
    return quick_open_search_index(index, pattern, &search_arena, search, nullptr);
}

static String match_path(const QuickOpenSearch *search, uint32_t match_index) {
    const QuickOpenMatch *match = &search->matches[match_index];
    return {search->text + match->path_offset, match->path_size};
}

struct OrderCase {
    const char *pattern;
    const char *first_path;
    const char *second_path;
    const char *reason;
};

// clang-format off
static const OrderCase ORDER_CASES[] = {
    {"abc",   "xabcx.txt",             "axbxc.txt",              "bytes that follow each other"},
    {"ab",    "ab.txt",                "a_b.txt",                "two bytes in a row over two starts of words"},
    {"fb",    "foo_bar.c",             "fabric.c",               "a byte behind \"_\""},
    {"wk",    "web-kit.js",            "wicket.js",              "a byte behind \"-\""},
    {"h",     "a.h",                   "ah",                     "a byte behind \".\", although the path is longer"},
    {"mf",    "my file.txt",           "muffin.txt",             "a byte behind a space"},
    {"ga",    "glyphAtlas.h",          "gradient.h",             "an upper case letter behind a lower case one"},
    {"main",  "src/main.cpp",          "src/domain.cpp",         "the start of a name"},
    {"tu",    "src/text/utf8.cpp",     "src/app/status.cpp",     "bytes behind \"/\""},
    {"view",  "src/app/overview.cpp",  "src/view/layout.cpp",    "the file name over the directory"},
    {"app",   "src/x/app.cpp",         "src/app/x.cpp",          "the file name over the directory, same size"},
    {"utf8",  "src/text/utf8.h",       "src/text/utf8.cpp",      "the shorter path of two with the same score"},
    {"doc",   "a/doc.h",               "b/doc.h",                "the path that sorts first, same score and size"},
    {"doc",   "Doc.h",                 "doc.h",                  "bytes decide a tie, not letters: \"D\" sorts before \"d\""},
    {"QO",    "quick_open.h",          "quota.h",                "upper case in the pattern matches lower case"},
    {"cml",   "CMakeLists.txt",        "camel.txt",              "lower case in the pattern matches upper case"},
    {"s/a",   "src/app.h",             "sa/xa.h",                "a separator is matched like any byte"},
    {"appq",  "src/app/quick_open.h",  "src/snapper/pq.h",       "a match that runs from the directory into the name"},
    {"x",     "x",                     "ax",                     "the first byte of the path"},
};
// clang-format on

// Which of two paths comes first, each with its reason; the model agrees with every case.
static void test_order_cases() {
    for (uint32_t index = 0; index < sizeof(ORDER_CASES) / sizeof(ORDER_CASES[0]); index += 1) {
        const OrderCase *order_case = &ORDER_CASES[index];
        arena_rewind(&tree_arena, 0);
        ModelTree tree;
        model_tree_create(&tree, &tree_arena, 16, 1024, 1024);
        String paths[2] = {text_of(order_case->second_path), text_of(order_case->first_path)};
        tree_add_paths(&tree, paths, nullptr, 2);
        ProjectFileIndex tree_index = model_tree_index(&tree, 1);
        QuickOpenSearch search;
        String pattern = text_of(order_case->pattern);
        CHECK(search_index(&tree_index, pattern, &search) == QuickOpenSearchResult::Done);
        bool is_expected = search.match_count == 2 && string_equals(match_path(&search, 0), paths[1]) &&
                           string_equals(match_path(&search, 1), paths[0]);
        CHECK(is_expected);
        if (!is_expected) fprintf(stderr, "order case %u (%s) failed\n", index, order_case->reason);
        CHECK(model_search_equals(tree.files, tree.file_count, pattern, &search));
    }
}

static bool matches(const char *pattern, const char *path, int32_t expected_score) {
    int32_t score = -1;
    int32_t model_score = -1;
    bool is_match = quick_open_path_match(text_of(pattern), text_of(path), nullptr, &score, nullptr, 0);
    return is_match && model_match(text_of(pattern), text_of(path), &model_score) && score == expected_score &&
           model_score == expected_score;
}

static bool matches_not(const char *pattern, const char *path) {
    int32_t score = -1;
    int32_t model_score = -1;
    return !quick_open_path_match(text_of(pattern), text_of(path), nullptr, &score, nullptr, 0) && score == 0 &&
           !model_match(text_of(pattern), text_of(path), &model_score);
}

// Scores worked out by hand from the three kinds of points.
static void test_scores() {
    constexpr int32_t RUN = QUICK_OPEN_SCORE_CONSECUTIVE;
    constexpr int32_t START = QUICK_OPEN_SCORE_BOUNDARY;
    constexpr int32_t NAME = QUICK_OPEN_SCORE_FILE_NAME;
    CHECK(matches("", "anything", 0) && matches("", "", 0) && matches_not("a", ""));
    CHECK(matches("a", "a", START + NAME) && matches("a", "ba", NAME) && matches("a", "a/b", START));
    CHECK(matches("ab", "ab", START + RUN + 2 * NAME) && matches("ab", "a_b", 2 * START + 2 * NAME));
    CHECK(matches("ab", "a/b", 2 * START + NAME) && matches("ab", "xa/xb", NAME));
    // The best placement takes the first place of a byte or a later one, whichever gives more.
    CHECK(matches("ab", "ab/xb", START + RUN) && matches("ab", "axb/b", 2 * START + NAME));
    CHECK(matches("abc", "abxbc", START + RUN + 3 * NAME) && matches("abc", "ab_abc", START + 2 * RUN + 3 * NAME));
    CHECK(matches("gA", "glyphAtlas", 2 * START + 2 * NAME) && matches("ga", "GLYPHATLAS", START + 2 * NAME));
    CHECK(matches("aA", "aA", 2 * START + RUN + 2 * NAME) && matches("aa", "Aa", START + RUN + 2 * NAME));
    CHECK(matches_not("abc", "acb") && matches_not("abc", "ab") && matches_not("aa", "a") && matches_not("b", "a"));
    // Bytes that are not ASCII letters match only themselves.
    CHECK(matches("\xC3\xA9", "caf\xC3\xA9", RUN + 2 * NAME) && matches_not("\xC3\xA9", "CAF\xC3\x89"));
    CHECK(matches_not("@", "`") && matches_not("[", "{") && matches("_", "a_b", NAME) && matches(".", ".", START + NAME));
    CHECK(matches("\xFF\xFE", "x\xFF\xFE", RUN + 2 * NAME) && matches_not("\xFF", "\xFE"));
}

static const uint8_t RANDOM_BYTES[] = {'a', 'b', 'c', 'e',  'A',  'B',  'C', '_', '-',
                                       '.', ' ', '1', 0xC3, 0xA9, 0xFF, 'x', 'T'};

static uint8_t random_byte(uint64_t *seed) {
    return RANDOM_BYTES[random_next(seed) % sizeof(RANDOM_BYTES)];
}

static String random_name(uint64_t *seed, uint64_t size_limit, Arena *arena) {
    uint64_t size = 1 + random_next(seed) % size_limit;
    uint8_t *bytes = arena_allocate(arena, size, 1);
    ASSERT(bytes != nullptr);
    for (uint64_t offset = 0; offset < size; offset += 1) bytes[offset] = random_byte(seed);
    return {bytes, size};
}

// quick_open_path_match alone, against the model: random patterns over random paths of every
// size up to four times what is scored, with the placement it reports.
static void test_random_paths() {
    uint64_t seed = 0x90C4;
    uint64_t failure_count = test_failure_count;
    uint32_t round_count = test_is_measuring() ? 4000 : 400;
    uint32_t match_count = 0;
    for (uint32_t round = 0; round < round_count; round += 1) {
        arena_rewind(&tree_arena, 0);
        uint64_t size_limit = round % 16 == 0 ? 4 * QUICK_OPEN_SCORED_PATH_SIZE_LIMIT : (round % 4 == 0 ? 120 : 24);
        String path = random_name(&seed, size_limit, &tree_arena);
        for (uint64_t offset = 0; offset < path.size; offset += 1) {
            if (random_next(&seed) % 12 == 0) ((uint8_t *)path.data)[offset] = '/';
        }
        String pattern = random_next(&seed) % 4 == 0 ? random_name(&seed, 5, &tree_arena)
                                                     : model_pattern_of_path(&seed, path, 1 + round % 12, &tree_arena);
        uint32_t offsets[QUICK_OPEN_PATTERN_SIZE_LIMIT];
        int32_t score = -1;
        int32_t score_alone = -1;
        int32_t model_score = -1;
        uint64_t used_size = tree_arena.used_size;
        bool is_match = quick_open_path_match(pattern, path, &tree_arena, &score, offsets, QUICK_OPEN_PATTERN_SIZE_LIMIT);
        CHECK(is_match == model_match(pattern, path, &model_score) && score == model_score);
        CHECK(is_match == quick_open_path_match(pattern, path, nullptr, &score_alone, nullptr, 0) && score_alone == score);
        CHECK(tree_arena.used_size == used_size);
        if (is_match) CHECK(model_placement_score(pattern, path, offsets) == score);
        match_count += is_match ? 1 : 0;
        test_report_round("test_random_paths", 0x90C4, round, failure_count);
    }
    CHECK(match_count > round_count / 2 && match_count < round_count);
}

static void tree_add_random_entries(ModelTree *tree, uint64_t *seed, uint32_t depth, uint32_t entry_limit,
                                    uint64_t name_size_limit, bool is_ignored) {
    uint64_t count = 1 + random_next(seed) % 12;
    for (uint64_t index = 0; index < count && tree->entry_count < entry_limit; index += 1) {
        String name = random_name(seed, name_size_limit, tree->arena);
        bool is_entry_ignored = is_ignored || random_next(seed) % 10 == 0;
        if (random_next(seed) % 4 == 0 && depth < 6) {
            if (!model_tree_add(tree, name, ProjectFileKind::Directory, is_entry_ignored)) continue;
            tree_add_random_entries(tree, seed, depth + 1, entry_limit, name_size_limit, is_entry_ignored);
            model_tree_end_directory(tree);
        } else {
            ProjectFileKind kind = random_next(seed) % 8 == 0 ? ProjectFileKind::SymbolicLink : ProjectFileKind::File;
            model_tree_add(tree, name, kind, is_entry_ignored);
        }
    }
}

// Random trees whose names are made of few different bytes, some of them not UTF-8, so that
// patterns match many paths in many ways. Every third tree has names of up to 250 bytes: many of
// its paths are longer than what is scored, up to the limit of an index.
static void test_random_trees() {
    uint64_t seed = 0x7EE5;
    uint64_t failure_count = test_failure_count;
    uint32_t round_count = test_is_measuring() ? 60 : 8;
    for (uint32_t round = 0; round < round_count; round += 1) {
        arena_rewind(&tree_arena, 0);
        ModelTree tree;
        uint32_t entry_limit = round % 4 == 0 ? 3000 : 300;
        uint64_t name_size_limit = round % 3 == 2 ? 250 : 10;
        model_tree_create(&tree, &tree_arena, entry_limit, 1 << 20, 4 << 20);
        while (tree.entry_count < entry_limit / 2) {
            tree_add_random_entries(&tree, &seed, 0, entry_limit, name_size_limit, round % 5 == 4);
        }
        ProjectFileIndex tree_index = model_tree_index(&tree, 1);
        CHECK(tree.file_count > 0);
        uint32_t long_path_count = 0;
        for (uint32_t index = 0; index < tree.file_count; index += 1) {
            long_path_count += tree.files[index].path.size > QUICK_OPEN_SCORED_PATH_SIZE_LIMIT ? 1 : 0;
        }
        CHECK(name_size_limit == 10 || long_path_count > 10);
        uint32_t pattern_round_count = test_is_measuring() ? 40 : 24;
        for (uint32_t pattern_round = 0; pattern_round < pattern_round_count; pattern_round += 1) {
            uint64_t used_size = tree_arena.used_size;
            String path = tree.files[random_next(&seed) % tree.file_count].path;
            String pattern = pattern_round % 4 == 0 ? random_name(&seed, 3, &tree_arena)
                                                    : model_pattern_of_path(&seed, path, 1 + pattern_round % 7, &tree_arena);
            QuickOpenSearch search;
            CHECK(search_index(&tree_index, pattern, &search) == QuickOpenSearchResult::Done);
            CHECK(model_search_equals(tree.files, tree.file_count, pattern, &search));
            arena_rewind(&tree_arena, used_size);
        }
        test_report_round("test_random_trees", 0x7EE5, round, failure_count);
    }
}

static const char *const SOURCE_PATTERNS[] = {
    "quick",     "qo",         "appcpp",       "mem",    "utf8h",     "test_app", "srcbase", ".h",
    "CML",       "glyphatlas", "GA",           "main",   "e",         "viewview", "txt",     "log",
    "build.log", "claude",     "json",         "tests/", "src/text/", "s/t/u",    "LH",      "linehash",
    "zzz",       "app/app",    "testtextutf8", "dq",     "0",         "_1",       "p",       "/",
};

// A tree that looks like a source project, searched for what a user would type.
static void test_source_project() {
    uint64_t seed = 0x50C;
    arena_rewind(&tree_arena, 0);
    ModelTree tree;
    uint32_t file_count = test_is_measuring() ? 20000 : 1500;
    model_tree_create(&tree, &tree_arena, file_count + 2000, 4 << 20, 8 << 20);
    model_tree_add_source_project(&tree, &seed, file_count);
    ProjectFileIndex tree_index = model_tree_index(&tree, 1);
    CHECK(tree.file_count + 100 > file_count && tree.file_count <= file_count + 100);
    for (uint32_t index = 0; index < sizeof(SOURCE_PATTERNS) / sizeof(SOURCE_PATTERNS[0]); index += 1) {
        QuickOpenSearch search;
        String pattern = text_of(SOURCE_PATTERNS[index]);
        CHECK(search_index(&tree_index, pattern, &search) == QuickOpenSearchResult::Done);
        CHECK(model_search_equals(tree.files, tree.file_count, pattern, &search));
    }
    for (uint32_t round = 0; round < 60; round += 1) {
        uint64_t used_size = tree_arena.used_size;
        String path = tree.files[random_next(&seed) % tree.file_count].path;
        String pattern = model_pattern_of_path(&seed, path, 1 + round % 10, &tree_arena);
        QuickOpenSearch search;
        CHECK(search_index(&tree_index, pattern, &search) == QuickOpenSearchResult::Done);
        CHECK(model_search_equals(tree.files, tree.file_count, pattern, &search));
        arena_rewind(&tree_arena, used_size);
    }
}

// Ignored files are found only by a pattern that matches no other file.
static void test_ignored_files() {
    arena_rewind(&tree_arena, 0);
    ModelTree tree;
    model_tree_create(&tree, &tree_arena, 64, 4096, 4096);
    String paths[] = {text_of("src/main.cpp"),     text_of("build/main.o"), text_of("build/output.log"),
                      text_of("notes/output.txt"), text_of("debug.log"),    text_of("src/log.cpp")};
    bool are_ignored[] = {false, true, true, false, true, false};
    tree_add_paths(&tree, paths, are_ignored, 6);
    ProjectFileIndex tree_index = model_tree_index(&tree, 1);
    QuickOpenSearch search;
    CHECK(search_index(&tree_index, text_of("main"), &search) == QuickOpenSearchResult::Done);
    CHECK(search.match_count == 1 && !search.is_ignored && search.file_count == 3 && search.matching_file_count == 1);
    CHECK(string_equals(match_path(&search, 0), text_of("src/main.cpp")));
    CHECK(search_index(&tree_index, text_of("log"), &search) == QuickOpenSearchResult::Done);
    CHECK(search.match_count == 1 && !search.is_ignored && string_equals(match_path(&search, 0), text_of("src/log.cpp")));
    CHECK(search_index(&tree_index, text_of(".log"), &search) == QuickOpenSearchResult::Done);
    CHECK(search.match_count == 2 && search.is_ignored && search.file_count == 3 && search.matching_file_count == 2);
    CHECK(string_equals(match_path(&search, 0), text_of("debug.log")));
    CHECK(string_equals(match_path(&search, 1), text_of("build/output.log")));
    CHECK(search_index(&tree_index, text_of("zzz"), &search) == QuickOpenSearchResult::Done);
    CHECK(search.match_count == 0 && !search.is_ignored && search.file_count == 3 && search.matching_file_count == 0);
    for (uint32_t index = 0; index < 4; index += 1) {
        const char *patterns[] = {"main", "log", ".log", "o"};
        CHECK(search_index(&tree_index, text_of(patterns[index]), &search) == QuickOpenSearchResult::Done);
        CHECK(model_search_equals(tree.files, tree.file_count, text_of(patterns[index]), &search));
    }
    // Directories are never rows, whatever they are called.
    CHECK(search_index(&tree_index, text_of("notes"), &search) == QuickOpenSearchResult::Done);
    CHECK(search.match_count == 1 && string_equals(match_path(&search, 0), text_of("notes/output.txt")));
    CHECK(search_index(&tree_index, text_of("src"), &search) == QuickOpenSearchResult::Done && search.match_count == 2);
}

// Searches and returns the milliseconds it took.
static double search_timed(const ProjectFileIndex *index, String pattern, QuickOpenSearch *search) {
    uint64_t start = time_now_nanoseconds();
    CHECK(search_index(index, pattern, search) == QuickOpenSearchResult::Done);
    return (double)(time_now_nanoseconds() - start) / 1e6;
}

static const char *const LARGE_PATTERNS[] = {"quickopen", "srcappmain", "CML", "test_app_quick_open_5", "zzzzzz", "e", "/"};

// A source project of `file_count` files: every search is plausible, and the one that few files
// match is what the model finds.
static void check_large_project(uint32_t file_count) {
    uint64_t seed = 0x1A26E;
    arena_rewind(&tree_arena, 0);
    ModelTree tree;
    model_tree_create(&tree, &tree_arena, file_count + file_count / 32 + 64, (uint64_t)file_count * 40,
                      (uint64_t)file_count * 96);
    model_tree_add_source_project(&tree, &seed, file_count);
    ProjectFileIndex tree_index = model_tree_index(&tree, 1);
    CHECK(tree_index.entry_count <= PROJECT_FILE_ENTRY_LIMIT && tree.file_count > file_count - file_count / 16);
    QuickOpenSearch search;
    for (uint32_t index = 0; index < sizeof(LARGE_PATTERNS) / sizeof(LARGE_PATTERNS[0]); index += 1) {
        String pattern = text_of(LARGE_PATTERNS[index]);
        double milliseconds = search_timed(&tree_index, pattern, &search);
        printf("%u files, pattern \"%s\": %llu match, searched in %.1f ms\n", tree.file_count, LARGE_PATTERNS[index],
               (unsigned long long)search.matching_file_count, milliseconds);
        CHECK(model_search_is_plausible(tree.files, tree.file_count, pattern, 16, &search));
    }
    String rare_pattern = text_of("_77/src/app/quick");
    double milliseconds = search_timed(&tree_index, rare_pattern, &search);
    printf("%u files, pattern \"_77/src/app/quick\": %llu match, searched in %.1f ms\n", tree.file_count,
           (unsigned long long)search.matching_file_count, milliseconds);
    CHECK(search.matching_file_count > 0 && model_search_equals(tree.files, tree.file_count, rare_pattern, &search));
}

// A million files, which is about what an index holds. Elsewhere than in the optimized build a
// fifth of them reaches the same code.
static void test_million_files() {
    check_large_project(test_is_measuring() ? 1000000 : 200000);
    if (test_is_measuring()) check_large_project(100000);
}

// One letter, which most paths match: every file is scored and the table of the best changes
// most often. In the first tree every file is better than all before it.
static void test_one_letter_pattern() {
    uint32_t file_count = test_is_measuring() ? 1000000 : 50000;
    arena_rewind(&tree_arena, 0);
    ModelTree tree;
    model_tree_create(&tree, &tree_arena, file_count + 16, (uint64_t)file_count * 8, (uint64_t)file_count * 8);
    char name[16];
    for (uint32_t index = file_count; index > 0; index -= 1) {
        snprintf(name, sizeof(name), "e%07u", index);
        model_tree_add_named(&tree, name, ProjectFileKind::File, false);
    }
    ProjectFileIndex tree_index = model_tree_index(&tree, 1);
    QuickOpenSearch search;
    double milliseconds = search_timed(&tree_index, text_of("e"), &search);
    printf("%u files, each better than all before, pattern \"e\": searched in %.1f ms\n", file_count, milliseconds);
    CHECK(search.match_count == QUICK_OPEN_MATCH_LIMIT && string_equals(match_path(&search, 0), text_of("e0000001")));
    CHECK(string_equals(match_path(&search, QUICK_OPEN_MATCH_LIMIT - 1), text_of("e0000256")));
    CHECK(model_search_equals(tree.files, tree.file_count, text_of("e"), &search));

    uint64_t seed = 0x0E;
    arena_rewind(&tree_arena, 0);
    model_tree_create(&tree, &tree_arena, file_count + file_count / 32 + 64, (uint64_t)file_count * 40,
                      (uint64_t)file_count * 96);
    model_tree_add_source_project(&tree, &seed, file_count);
    tree_index = model_tree_index(&tree, 1);
    double slowest_milliseconds = 0.0;
    uint8_t slowest_byte = 0;
    const char *bytes = "abcdefghijklmnopqrstuvwxyzQ_./0 ";
    for (uint32_t index = 0; bytes[index] != 0; index += 1) {
        String pattern = {(const uint8_t *)bytes + index, 1};
        milliseconds = search_timed(&tree_index, pattern, &search);
        if (milliseconds > slowest_milliseconds) {
            slowest_milliseconds = milliseconds;
            slowest_byte = pattern.data[0];
        }
        CHECK(model_search_is_plausible(tree.files, tree.file_count, pattern, 256, &search));
    }
    printf("%u files, every pattern of one letter: the slowest is \"%c\", searched in %.1f ms\n", tree.file_count,
           slowest_byte, slowest_milliseconds);
}

// A pattern at its limit over paths that it matches in very many ways, beyond
// QUICK_OPEN_PLACE_LIMIT: each is given the score of its last placement.
static void test_maximum_pattern() {
    uint64_t seed = 0x80;
    uint32_t file_count = test_is_measuring() ? 20000 : 600;
    arena_rewind(&tree_arena, 0);
    ModelTree tree;
    model_tree_create(&tree, &tree_arena, file_count + 64, (uint64_t)file_count * 256, (uint64_t)file_count * 800);
    uint8_t name[250];
    for (uint32_t directory = 0; directory < 2; directory += 1) {
        memset(name, 'a', sizeof(name));
        CHECK(model_tree_add(&tree, {name, 180 + 60 * directory}, ProjectFileKind::Directory, false));
    }
    while (tree.file_count < file_count) {
        uint64_t size = 100 + random_next(&seed) % 150;
        for (uint64_t offset = 0; offset < size; offset += 1) name[offset] = (uint8_t)"aaaaAAa_"[random_next(&seed) % 8];
        model_tree_add(&tree, {name, size}, ProjectFileKind::File, false);
    }
    ProjectFileIndex tree_index = model_tree_index(&tree, 1);
    uint8_t pattern_bytes[QUICK_OPEN_PATTERN_SIZE_LIMIT + 1];
    memset(pattern_bytes, 'a', sizeof(pattern_bytes));
    String pattern = {pattern_bytes, QUICK_OPEN_PATTERN_SIZE_LIMIT};
    QuickOpenSearch search;
    double milliseconds = search_timed(&tree_index, pattern, &search);
    printf("%u files of 520 to 670 bytes that all match a pattern of %u bytes: searched in %.1f ms, %.3f ms a file\n",
           tree.file_count, QUICK_OPEN_PATTERN_SIZE_LIMIT, milliseconds, milliseconds / (double)tree.file_count);
    CHECK(search.matching_file_count == tree.file_count);
    CHECK(model_search_is_plausible(tree.files, tree.file_count, pattern, 2, &search));

    // One byte more matches nothing, and the files are counted all the same.
    int32_t score = -1;
    String long_pattern = {pattern_bytes, QUICK_OPEN_PATTERN_SIZE_LIMIT + 1};
    CHECK(!quick_open_path_match(long_pattern, tree.files[0].path, &tree_arena, &score, nullptr, 0) && score == 0);
    CHECK(search_index(&tree_index, long_pattern, &search) == QuickOpenSearchResult::Done);
    CHECK(search.match_count == 0 && search.matching_file_count == 0 && search.file_count == tree.file_count);

    // A path that is its own pattern: every byte follows the one before.
    String path =
        text_of("packages/app_quick_open_17/src/platform/platform_glyph_atlas_window_clipboard_metal_renderer_text_input_"
                "composition_directory_watch_events.mm");
    CHECK(path.size > QUICK_OPEN_PATTERN_SIZE_LIMIT);
    String path_pattern = string_slice(path, 0, QUICK_OPEN_PATTERN_SIZE_LIMIT);
    uint32_t offsets[QUICK_OPEN_PATTERN_SIZE_LIMIT];
    int32_t model_score = -1;
    CHECK(quick_open_path_match(path_pattern, path, &tree_arena, &score, offsets, QUICK_OPEN_PATTERN_SIZE_LIMIT));
    // Offsets that do not fit their buffer are refused, and the scratch arena is left as it was.
    uint64_t refused_used_size = tree_arena.used_size;
    uint32_t kept_offset = offsets[0];
    offsets[0] = 12345;
    int32_t refused_score = -1;
    CHECK(
        !quick_open_path_match(path_pattern, path, &tree_arena, &refused_score, offsets, QUICK_OPEN_PATTERN_SIZE_LIMIT - 1));
    CHECK(refused_score == 0 && offsets[0] == 12345 && tree_arena.used_size == refused_used_size);
    offsets[0] = kept_offset;
    CHECK(model_match(path_pattern, path, &model_score) && score == model_score);
    for (uint32_t index = 0; index < QUICK_OPEN_PATTERN_SIZE_LIMIT; index += 1) CHECK(offsets[index] == index);
}

// Names of any bytes a file system allows: all but "/" and 0. Patterns are bytes of the paths, so
// that halves of code points and bytes that are no UTF-8 at all are searched for.
static void test_paths_not_utf8() {
    uint64_t seed = 0xFFFE;
    uint64_t failure_count = test_failure_count;
    uint32_t round_count = test_is_measuring() ? 40 : 3;
    for (uint32_t round = 0; round < round_count; round += 1) {
        arena_rewind(&tree_arena, 0);
        ModelTree tree;
        model_tree_create(&tree, &tree_arena, 2000, 1 << 16, 1 << 18);
        uint8_t name[12];
        while (tree.entry_count < 1500) {
            uint64_t size = 1 + random_next(&seed) % sizeof(name);
            for (uint64_t offset = 0; offset < size; offset += 1) {
                // Half of the bytes are from few values, so that patterns match more than one path.
                uint8_t byte = random_next(&seed) % 2 == 0
                                   ? (uint8_t)(0xC0 + random_next(&seed) % 4 * 0x20 + random_next(&seed) % 2)
                                   : (uint8_t)(1 + random_next(&seed) % 255);
                name[offset] = byte == '/' ? 0x80 : byte;
            }
            bool is_directory = random_next(&seed) % 8 == 0;
            if (random_next(&seed) % 6 == 0 && tree.depth > 0) model_tree_end_directory(&tree);
            model_tree_add(&tree, {name, size}, is_directory ? ProjectFileKind::Directory : ProjectFileKind::File, false);
        }
        ProjectFileIndex tree_index = model_tree_index(&tree, 1);
        uint64_t start = time_now_nanoseconds();
        for (uint32_t pattern_round = 0; pattern_round < 50; pattern_round += 1) {
            uint64_t used_size = tree_arena.used_size;
            String path = tree.files[random_next(&seed) % tree.file_count].path;
            String pattern = model_pattern_of_path(&seed, path, 1 + pattern_round % 4, &tree_arena);
            QuickOpenSearch search;
            CHECK(search_index(&tree_index, pattern, &search) == QuickOpenSearchResult::Done);
            CHECK(search.matching_file_count > 0 && model_search_equals(tree.files, tree.file_count, pattern, &search));
            arena_rewind(&tree_arena, used_size);
        }
        if (round == 0) {
            printf("%u files with names of any bytes: 50 searches with the model in %.1f ms\n", tree.file_count,
                   (double)(time_now_nanoseconds() - start) / 1e6);
        }
        test_report_round("test_paths_not_utf8", 0xFFFE, round, failure_count);
    }
    // Latin-1 letters and the two halves of a code point are not folded like ASCII letters.
    CHECK(matches_not("\xC0", "\xE0") && matches_not("\xE0", "\xC0") && matches_not("\xC3\x89", "\xC3\xA9"));
    CHECK(matches("\xA9", "caf\xC3\xA9", QUICK_OPEN_SCORE_FILE_NAME));
}

// A path of 64 KB, which no index holds: it is matched on its last bytes, and the offsets are
// those of the whole path. The longest path an index holds is searched like any other.
static void test_long_paths() {
    uint64_t seed = 0x64;
    arena_rewind(&tree_arena, 0);
    constexpr uint64_t PATH_SIZE = 65536 + 17;
    uint8_t *bytes = arena_allocate(&tree_arena, PATH_SIZE, 1);
    ASSERT(bytes != nullptr);
    for (uint64_t offset = 0; offset < PATH_SIZE; offset += 1) {
        bytes[offset] = random_next(&seed) % 9 == 0 ? '/' : (uint8_t)"abcXYZ_.e"[random_next(&seed) % 9];
    }
    String path = {bytes, PATH_SIZE};
    uint64_t scored_start = PATH_SIZE - QUICK_OPEN_SCORED_PATH_SIZE_LIMIT;
    uint64_t start = time_now_nanoseconds();
    uint32_t match_count = 0;
    for (uint32_t round = 0; round < 200; round += 1) {
        uint64_t used_size = tree_arena.used_size;
        String pattern = model_pattern_of_path(&seed, path, 1 + round % 24, &tree_arena);
        uint32_t offsets[QUICK_OPEN_PATTERN_SIZE_LIMIT];
        int32_t score = -1;
        int32_t model_score = -1;
        bool is_match = quick_open_path_match(pattern, path, &tree_arena, &score, offsets, QUICK_OPEN_PATTERN_SIZE_LIMIT);
        CHECK(is_match && model_match(pattern, path, &model_score) && score == model_score);
        CHECK(model_placement_score(pattern, path, offsets) == score && offsets[0] >= scored_start);
        match_count += is_match ? 1 : 0;
        arena_rewind(&tree_arena, used_size);
    }
    printf("a path of %llu bytes: 200 patterns matched with the model in %.1f ms\n", (unsigned long long)PATH_SIZE,
           (double)(time_now_nanoseconds() - start) / 1e6);
    CHECK(match_count == 200);
    // What only the bytes in front of the scored ones hold is not found.
    memset(bytes, 'a', scored_start);
    memset(bytes + scored_start, 'b', QUICK_OPEN_SCORED_PATH_SIZE_LIMIT);
    int32_t score = -1;
    CHECK(!quick_open_path_match(text_of("a"), path, nullptr, &score, nullptr, 0));
    CHECK(!quick_open_path_match(text_of("ab"), path, nullptr, &score, nullptr, 0));
    CHECK(quick_open_path_match(text_of("bb"), path, nullptr, &score, nullptr, 0));
    CHECK(score == QUICK_OPEN_SCORE_BOUNDARY + QUICK_OPEN_SCORE_CONSECUTIVE + 2 * QUICK_OPEN_SCORE_FILE_NAME);

    // The deepest directory of an index, and in it the longest path: PROJECT_FILE_PATH_SIZE_LIMIT - 1 bytes.
    arena_rewind(&tree_arena, 0);
    ModelTree tree;
    model_tree_create(&tree, &tree_arena, 1024, 1 << 16, 1 << 20);
    uint8_t name[256];
    for (uint32_t depth = 0; depth < PROJECT_FILE_DEPTH_LIMIT; depth += 1) {
        for (uint64_t offset = 0; offset < 14; offset += 1) name[offset] = (uint8_t)"abcXYZ_.e"[random_next(&seed) % 9];
        CHECK(model_tree_add(&tree, {name, 14}, ProjectFileKind::Directory, false));
        CHECK(model_tree_add(&tree, text_of("beside.txt"), ProjectFileKind::File, false));
    }
    CHECK(!model_tree_add(&tree, text_of("deeper"), ProjectFileKind::Directory, false));
    uint32_t directory_size = tree.open_path_sizes[tree.depth];
    uint32_t longest_size = (uint32_t)PROJECT_FILE_PATH_SIZE_LIMIT - 1 - directory_size;
    CHECK(directory_size == PROJECT_FILE_DEPTH_LIMIT * 15 && longest_size <= sizeof(name));
    for (uint64_t offset = 0; offset < longest_size; offset += 1)
        name[offset] = (uint8_t)"abcXYZ_.e"[random_next(&seed) % 9];
    CHECK(model_tree_add(&tree, {name, longest_size}, ProjectFileKind::File, false));
    CHECK(!model_tree_add(&tree, {name, longest_size + 1}, ProjectFileKind::File, false));
    ProjectFileIndex tree_index = model_tree_index(&tree, 1);
    String longest_path = tree.files[tree.file_count - 1].path;
    CHECK(longest_path.size == PROJECT_FILE_PATH_SIZE_LIMIT - 1);
    uint32_t round_count = test_is_measuring() ? 40 : 10;
    for (uint32_t round = 0; round < round_count; round += 1) {
        uint64_t used_size = tree_arena.used_size;
        String pattern = model_pattern_of_path(&seed, longest_path, 1 + round % 12, &tree_arena);
        QuickOpenSearch search;
        CHECK(search_index(&tree_index, pattern, &search) == QuickOpenSearchResult::Done);
        CHECK(search.matching_file_count > 0 && model_search_equals(tree.files, tree.file_count, pattern, &search));
        arena_rewind(&tree_arena, used_size);
    }
    QuickOpenSearch search;
    CHECK(search_index(&tree_index, text_of("besidetxt"), &search) == QuickOpenSearchResult::Done);
    CHECK(search.matching_file_count >= PROJECT_FILE_DEPTH_LIMIT &&
          string_equals(match_path(&search, 0), tree.files[0].path));
}

// A search that is asked to stop, and one whose arena is too small, leave everything as it was.
static void test_search_refused() {
    uint64_t seed = 0xCA;
    arena_rewind(&tree_arena, 0);
    ModelTree tree;
    uint32_t file_count = 20000;
    model_tree_create(&tree, &tree_arena, file_count + 4000, (uint64_t)file_count * 40, (uint64_t)file_count * 96);
    model_tree_add_source_project(&tree, &seed, file_count);
    ProjectFileIndex tree_index = model_tree_index(&tree, 1);
    JobControl control = {};
    QuickOpenSearch search;
    arena_rewind(&search_arena, 0);
    uint8_t *mark = arena_allocate(&search_arena, 100, 1);
    ASSERT(mark != nullptr);
    uint64_t used_size = search_arena.used_size;
    CHECK(quick_open_search_index(&tree_index, text_of("e"), &search_arena, &search, &control) ==
          QuickOpenSearchResult::Done);
    CHECK(search.match_count == QUICK_OPEN_MATCH_LIMIT && search_arena.used_size > used_size);
    arena_rewind(&search_arena, used_size);
    control.is_cancel_requested.store(true);
    uint64_t start = time_now_nanoseconds();
    CHECK(quick_open_search_index(&tree_index, text_of("e"), &search_arena, &search, &control) ==
          QuickOpenSearchResult::Cancelled);
    printf("a search that is asked to stop before it starts: returned in %.3f ms\n",
           (double)(time_now_nanoseconds() - start) / 1e6);
    CHECK(search.matches == nullptr && search.match_count == 0 && search.file_count == 0 &&
          search_arena.used_size == used_size);

    // Arenas of every size up to what the search needs: it runs in none that is too small.
    uint32_t done_count = 0;
    for (uint64_t size = 0; size <= (3ull << 20); size += 160 << 10) {
        Arena small_arena = arena_create(size + 4096);
        uint8_t *filler = arena_allocate(&small_arena, small_arena.reserved_size - size, 1);
        uint64_t small_used_size = small_arena.used_size;
        QuickOpenSearchResult result =
            quick_open_search_index(&tree_index, text_of("quickopen"), &small_arena, &search, nullptr);
        CHECK(filler != nullptr && small_arena.reserved_size - small_used_size == size);
        CHECK(result == QuickOpenSearchResult::Done || result == QuickOpenSearchResult::ArenaFull);
        if (result == QuickOpenSearchResult::ArenaFull) {
            CHECK(small_arena.used_size == small_used_size && search.matches == nullptr && search.match_count == 0);
            CHECK(done_count == 0);
        } else {
            done_count += 1;
            CHECK(model_search_is_plausible(tree.files, tree.file_count, text_of("quickopen"), 4, &search));
        }
        arena_destroy(&small_arena);
    }
    CHECK(done_count > 0 && done_count < 16);
}

int main() {
    tree_arena = arena_create(1ull << 30);
    search_arena = arena_create(16ull << 20);
    test_order_cases();
    test_scores();
    test_random_paths();
    test_random_trees();
    test_source_project();
    test_ignored_files();
    test_million_files();
    test_one_letter_pattern();
    test_maximum_pattern();
    test_paths_not_utf8();
    test_long_paths();
    test_search_refused();
    arena_destroy(&search_arena);
    arena_destroy(&tree_arena);
    return test_finish("app_quick_open_search");
}
