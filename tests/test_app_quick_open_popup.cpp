#include <fcntl.h>
#include <pthread.h>
#include <time.h>
#include <sys/stat.h>
#include <unistd.h>

#include "app/quick_open.h"
#include "platform/platform_test.h"
#include "test_app_quick_open_expected.h"
#include "test_app_side_panel_fixture.h"
#include "test_git_fixture.h"

// The popup as its user meets it. Its rows are read back from the draw list, glyph by glyph, and
// compared with what test_app_quick_open_expected.h derives from the list of the files; the
// indexes are made by the test (MadeIndex), so that they can hold names no file system takes and a
// million files, and so that no test waits for a watch. Beside that: every key in every state of
// the popup, the popup beside the base picker, the place the input method is told, and the jobs
// and the indexes counted over a thousand frames.

static Arena tree_arena;
static ExpectedFile tree_files[4096];
static uint32_t tree_file_count;

static const QuickOpen *popup() {
    return &app.quick_open;
}

static bool tree_has(String path) {
    for (uint32_t index = 0; index < tree_file_count; index += 1) {
        if (string_equals(tree_files[index].path, path)) return true;
    }
    return false;
}

static void tree_add(String path, bool is_ignored) {
    if (tree_has(path)) return;
    ASSERT(tree_file_count < sizeof(tree_files) / sizeof(tree_files[0]));
    tree_files[tree_file_count] = {string_copy(path, &tree_arena), is_ignored, false};
    tree_file_count += 1;
}

static const char *const MODULES[] = {"app", "base", "text", "file", "view", "render", "platform", "git", "diff", "syntax"};
static const char *const PARTS[] = {"main",   "quick_open", "document", "layout", "view",  "memory", "string",
                                    "search", "utf8",       "atlas",    "window", "index", "status", "theme"};
static const char *const EXTENSIONS[] = {".cpp", ".h", ".mm", ".md"};

// The files of a source project, and beside them names that hold what a path can hold: spaces,
// upper case, wide clusters, a combining mark, control codes, a tab character and bytes that are
// not UTF-8. What a build leaves behind is ignored.
static void tree_fill(uint64_t *seed, uint32_t file_count) {
    arena_rewind(&tree_arena, 0);
    tree_file_count = 0;
    const char *const fixed[] = {
        "README.md",
        "CMakeLists.txt",
        "Makefile",
        "docs/Getting Started.md",
        "docs/design/Text Layout.md",
        "docs/caf\xC3\xA9.txt",
        "docs/e\xCC\x81t\xC3\xA9.txt",
        "docs/\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E/\xE6\x96\x87\xE6\x9B\xB8.txt",
        "odd/control\001code.c",
        "odd/tab\tcharacter.c",
        "odd/not\xFF\xFEutf8.c",
        "odd/half\xE6\x97.c",
        "odd/new\nline.c",
    };
    for (uint32_t index = 0; index < sizeof(fixed) / sizeof(fixed[0]); index += 1) {
        tree_add(string_from_c_string(fixed[index]), false);
    }
    tree_add(string_literal("compile_commands.json"), true);
    tree_add(string_literal("build/CMakeCache.txt"), true);
    char path[256];
    while (tree_file_count < file_count) {
        const char *module = MODULES[random_next(seed) % 10];
        const char *part = PARTS[random_next(seed) % 14];
        const char *extension = EXTENSIONS[random_next(seed) % 4];
        uint64_t number = random_next(seed) % 30;
        uint64_t shape = random_next(seed) % 8;
        if (shape == 0) {
            snprintf(path, sizeof(path), "tests/test_%s_%s.cpp", module, part);
        } else if (shape == 1) {
            snprintf(path, sizeof(path), "tests/test_%s_%s_%llu.cpp", module, part, (unsigned long long)number);
        } else if (shape == 2) {
            snprintf(path, sizeof(path), "third_party/%s/include/%s/%s.h", part, part, module);
        } else if (shape == 3) {
            snprintf(path, sizeof(path), "build/src/%s/%s%s.o", module, part, extension);
        } else if (shape == 4) {
            snprintf(path, sizeof(path), "src/%s/%s%llu/%sView%s", module, part, (unsigned long long)number, part,
                     extension);
        } else {
            snprintf(path, sizeof(path), "src/%s/%s%s", module, part, extension);
        }
        tree_add(string_from_c_string(path), shape == 3);
    }
}

// Makes the index of `expected_files` the index in use of the active project. `seed` gives the
// entries of every directory their order.
static void install_files(const ExpectedFile *expected_files, uint32_t file_count, uint64_t seed) {
    uint64_t used_size = tree_arena.used_size;
    ProjectFileIndex built = index_of_files(expected_files, file_count, seed, &tree_arena);
    MadeIndex made;
    made_index_begin(&made, built.entry_count, maximum<uint64_t>(built.names_size, 1));
    memcpy(made.entries, built.entries, (uint64_t)built.entry_count * sizeof(ProjectFileEntry));
    if (built.names_size > 0) memcpy(made.names, built.names, built.names_size);
    made.index.entry_count = built.entry_count;
    made.index.names_size = built.names_size;
    made.index.directory_count = 0;
    for (uint32_t index = 0; index < built.entry_count; index += 1) {
        made.index.directory_count += built.entries[index].kind == ProjectFileKind::Directory ? 1 : 0;
    }
    made_index_install(&made);
    arena_rewind(&tree_arena, used_size);
}

static void send_text(String text) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::TextInput;
    event.text = text;
    CHECK(app_event_capacity(&app) > 0);
    app_run_frame(&app, &event, 1);
}

static void send_key(Key key, uint8_t modifiers) {
    PlatformEvent event = key_event(key, modifiers);
    CHECK(app_event_capacity(&app) > 0);
    app_run_frame(&app, &event, 1);
}

// Replaces the text of the field and waits for the rows.
static void type_text(String text) {
    send_key(Key::A, MODIFIER_COMMAND);
    send_text(text);
    app_run_until_idle(&app);
}

static void open_popup() {
    if (!popup()->is_open) send_key(Key::P, MODIFIER_COMMAND);
    app_run_until_idle(&app);
    CHECK(popup()->is_open && app.focus == Focus::QuickOpen);
}

static String row_path(uint32_t row_index) {
    const QuickOpenRow *row = &popup()->rows[row_index];
    return {popup()->row_text + row->path_offset, row->path_size};
}

static bool item_rectangle(uint64_t id, Rectangle *rectangle) {
    for (uint64_t index = 0; index < app.ui.items.count; index += 1) {
        if (app.ui.items.items[index].id != id) continue;
        *rectangle = app.ui.items.items[index].rectangle;
        return true;
    }
    return false;
}

static Rectangle field_rectangle() {
    Rectangle field = {};
    CHECK(item_rectangle(ui_id(string_literal("quick open field"), 0), &field));
    return field;
}

// The box of the popup, from its field: the field stands half a row below the border.
static Rectangle popup_rectangle() {
    const UiMetrics *metrics = &app.ui.metrics;
    Rectangle field = field_rectangle();
    float x = field.x - metrics->border - metrics->padding_x;
    float y = field.y - metrics->border - floorf(metrics->row_height / 2.0f);
    float height = field.height + 2.0f * (metrics->border + floorf(metrics->row_height / 2.0f)) +
                   (float)popup()->visible_row_count * metrics->row_height;
    return {x, y, app.layout.window.width - 2.0f * x, height};
}

// The glyphs of the popup in `rectangle`: those drawn after its box, which covers what is below.
static uint32_t popup_glyph_count_in(Rectangle rectangle) {
    Rectangle box = popup_rectangle();
    uint64_t first_instance = 0;
    for (uint64_t index = 0; index < app.draw_list.instances.count; index += 1) {
        const DrawInstance *instance = &app.draw_list.instances.items[index];
        if (instance->kind == DrawKind::Rectangle && instance->x == box.x && instance->y == box.y &&
            instance->width == box.width) {
            first_instance = index;
        }
    }
    uint32_t count = 0;
    for (uint64_t index = first_instance; index < app.draw_list.instances.count; index += 1) {
        const DrawInstance *instance = &app.draw_list.instances.items[index];
        if (instance->kind == DrawKind::Rectangle) continue;
        count += rectangle_contains(rectangle, instance->x + instance->width / 2.0f, instance->y + instance->height / 2.0f)
                     ? 1
                     : 0;
    }
    return first_instance > 0 ? count : UINT32_MAX;
}

static uint32_t drawn_cell_count(Cluster cluster) {
    return cluster.kind == ClusterKind::TabCharacter ? 1 : cluster.cell_count;
}

// Whether the clusters of path[start_offset, end_offset) are drawn from the cell `*cell` of the
// row on: a cluster that holds one of the row's offsets in the accent color and bold, every other
// one in `color`. Counts the glyphs that makes and moves `*cell` behind the text.
static bool path_part_is_drawn(uint32_t row_index, uint64_t start_offset, uint64_t end_offset, float x, float y,
                               ThemeColor color, uint32_t *cell, uint32_t *ink_count) {
    String path = row_path(row_index);
    uint32_t offset_count = popup()->row_offset_count;
    const uint32_t *offsets = popup()->row_offsets + (uint64_t)row_index * offset_count;
    for (uint64_t offset = start_offset; offset < end_offset;) {
        Cluster cluster = cluster_next(path.data + offset, end_offset - offset);
        bool is_emphasized = false;
        for (uint32_t index = 0; index < offset_count; index += 1) {
            is_emphasized = is_emphasized || (offsets[index] >= offset && offsets[index] < offset + cluster.size);
        }
        if (!has_text(x + (float)*cell * app.ui.metrics.cell_width, y, {path.data + offset, cluster.size},
                      is_emphasized ? FontStyle::Bold : FontStyle::Regular,
                      theme_color(is_emphasized ? ThemeColor::Accent : color), ink_count)) {
            return false;
        }
        *cell += drawn_cell_count(cluster);
        offset += cluster.size;
    }
    return true;
}

// Whether the draw list shows the row as the header says: the file name, two cells, the directory
// in dim text, the placed bytes emphasized, on the selected row its background, and no glyph
// besides. For rows that are whole in the list and whose path has room.
static bool row_is_drawn(uint32_t row_index) {
    const UiMetrics *metrics = &app.ui.metrics;
    Rectangle row = {};
    if (!item_rectangle(ui_id(string_literal("quick open row"), row_index), &row)) {
        fprintf(stderr, "row %u of %u is no control (scrolled by %.1f, room for %u rows)\n", row_index, popup()->row_count,
                popup()->scroll_y, popup()->visible_row_count);
        return false;
    }
    String path = row_path(row_index);
    uint64_t separator = string_find_last_byte(path, '/');
    uint64_t name_offset = separator == INVALID_OFFSET ? 0 : separator + 1;
    float x = field_rectangle().x;
    float y = row.y + metrics->padding_y;
    uint32_t cell = 0;
    uint32_t ink_count = 0;
    bool is_drawn = row.height == metrics->row_height && popup()->rows[row_index].name_offset == name_offset &&
                    path_part_is_drawn(row_index, name_offset, path.size, x, y, ThemeColor::Text, &cell, &ink_count);
    cell += 2;
    if (is_drawn && name_offset > 0) {
        is_drawn = path_part_is_drawn(row_index, 0, name_offset - 1, x, y, ThemeColor::TextDim, &cell, &ink_count);
    }
    is_drawn =
        is_drawn && popup_glyph_count_in(row) == ink_count &&
        has_rectangle(row, theme_color(ThemeColor::ListRowBackgroundSelected)) == (row_index == popup()->selected_row);
    if (!is_drawn) {
        print_text("the row is not drawn as expected", path);
        fprintf(stderr, " (%u glyphs in the row, %u expected; row %u, selected %u)\n", popup_glyph_count_in(row), ink_count,
                row_index, popup()->selected_row);
    }
    return is_drawn;
}

// Whether `text` stands beside the field in dim text.
static bool note_is_drawn(String text) {
    Rectangle field = field_rectangle();
    return has_text(field.x + field.width + app.ui.metrics.cell_width, field.y + app.ui.metrics.padding_y, text,
                    FontStyle::Regular, theme_color(ThemeColor::TextDim));
}

static void append_grouped(StringBuilder *text, uint64_t value) {
    char digits[32];
    int32_t size = snprintf(digits, sizeof(digits), "%llu", (unsigned long long)value);
    for (int32_t index = 0; index < size; index += 1) {
        if (index > 0 && (size - index) % 3 == 0) string_builder_append_byte(text, ',');
        string_builder_append_byte(text, (uint8_t)digits[index]);
    }
}

// Whether the popup shows what is expected for `pattern` among `expected_files`: the same paths in
// the same order, the counts beside the field, for every row a placement that has the expected
// score, and the visible rows drawn from it.
static bool rows_are_expected(const ExpectedFile *expected_files, uint32_t file_count, String pattern) {
    static ExpectedSearch expected;
    expected_search(expected_files, file_count, pattern, &expected);
    const QuickOpen *quick_open = popup();
    bool is_expected = quick_open->is_open && quick_open->are_rows_matches && quick_open->row_count == expected.row_count &&
                       quick_open->row_offset_count == pattern.size && quick_open->file_count == expected.file_count &&
                       quick_open->matching_file_count == expected.matching_file_count &&
                       quick_open->is_ignored == expected.is_ignored && quick_open->note == QuickOpenNote::Count &&
                       !quick_open->has_job && !quick_open->is_search_wanted;
    for (uint32_t index = 0; index < expected.row_count && is_expected; index += 1) {
        String path = row_path(index);
        const uint32_t *offsets = quick_open->row_offsets + (uint64_t)index * pattern.size;
        is_expected = string_equals(path, expected_files[expected.rows[index].file_index].path) &&
                      placement_sum(pattern, path, offsets) == expected.rows[index].score &&
                      quick_open->rows[index].tab_index == INVALID_INDEX;
    }
    if (!is_expected) {
        print_text("the rows are not the expected ones for the pattern", pattern);
        return false;
    }
    uint8_t note_bytes[96];
    StringBuilder note = {note_bytes, 0, sizeof(note_bytes), false};
    append_grouped(&note, expected.matching_file_count);
    string_builder_append(&note, string_literal(" of "));
    append_grouped(&note, expected.file_count);
    string_builder_append(&note, expected.is_ignored ? string_literal(" ignored") : string_literal(""));
    string_builder_append(&note, expected.file_count == 1 ? string_literal(" file") : string_literal(" files"));
    if (!note_is_drawn(string_builder_string(&note))) {
        print_text("the note is not drawn", string_builder_string(&note));
        return false;
    }
    // What a list without rows was scrolled by says nothing.
    uint32_t first_row =
        quick_open->row_count > 0 ? (uint32_t)(quick_open->scroll_y / (double)app.ui.metrics.row_height) : 0;
    uint32_t visible_count = minimum(quick_open->visible_row_count, quick_open->row_count - first_row);
    for (uint32_t index = 0; index < visible_count; index += 1) {
        if (!row_is_drawn(first_row + index)) return false;
    }
    bool is_whole = visible_count == minimum<uint32_t>(quick_open->row_count, QUICK_OPEN_VISIBLE_ROW_LIMIT);
    if (!is_whole) {
        fprintf(stderr, "%u rows are visible of %u, from row %u on (scrolled by %.1f, room for %u)\n", visible_count,
                quick_open->row_count, first_row, quick_open->scroll_y, quick_open->visible_row_count);
    }
    return is_whole;
}

// A pattern that `path` matches and a keyboard can type: some of its printable ASCII bytes in
// order, a letter now and then in the other case.
static String typed_pattern_of_path(uint64_t *seed, String path, uint32_t size_limit, Arena *arena) {
    uint8_t *bytes = arena_allocate(arena, size_limit + 1, 1);
    ASSERT(bytes != nullptr);
    uint32_t size = 0;
    for (uint64_t offset = 0; offset < path.size && size < size_limit; offset += 1) {
        uint8_t byte = path.data[offset];
        uint64_t left = path.size - offset;
        if (byte < 0x20 || byte >= 0x7F || random_next(seed) % left >= size_limit - size) continue;
        bool is_letter = (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z');
        bytes[size] = is_letter && random_next(seed) % 4 == 0 ? (uint8_t)(byte ^ 0x20) : byte;
        size += 1;
    }
    return {bytes, size};
}

// The paths of the rows, one behind the other, to compare the rows of two indexes.
static String rows_text(Arena *arena) {
    StringBuilder text = string_builder_create((uint64_t)QUICK_OPEN_MATCH_LIMIT * (PROJECT_FILE_PATH_SIZE_LIMIT + 1), arena);
    for (uint32_t index = 0; index < popup()->row_count; index += 1) {
        string_builder_append(&text, row_path(index));
        string_builder_append_byte(&text, 0);
    }
    return string_builder_string(&text);
}

static const char *const TYPED_PATTERNS[] = {
    "main",      "main.cpp", "Makefile",    "makefile", "mk",           "readme", "utf8",       "utf8.h",  "qo",
    "quickopen", "QO",       "srcapp",      "src/app/", "s/a/m",        "/",      ".h",         "test",    "testtextutf8",
    "getting",   "g s",      "view",        "viewview", "View",         "o",      ".o",         "json",    "zzz",
    "e",         "a",        "_",           " ",        "docview",      "3",      "inc",        "include", "tp",
    "cmake",     "CML",      "build",       "b/s/a",    "odd",          "code",   "tab",        "utf8.c",  "half",
    "newline",   "caf",      "caf\xC3\xA9", "et",       "\xE6\x97\xA5", "txt",    "cmakecache",
};

// The rows of the popup for patterns a user types and for random ones, read back from the draw
// list, over two indexes of the same files whose entries stand in different orders.
static void test_rows_drawn() {
    uint64_t seed = 0xD2A3;
    uint64_t failure_count = test_failure_count;
    tree_fill(&seed, test_is_measuring() ? 900 : 500);
    begin_made_project("drawn", 2400, 1400, 2.0f);
    install_files(tree_files, tree_file_count, 1);
    open_popup();
    uint32_t pattern_count = sizeof(TYPED_PATTERNS) / sizeof(TYPED_PATTERNS[0]);
    uint32_t round_count = pattern_count + (test_is_measuring() ? 150 : 40);
    uint32_t full_count = 0;
    uint32_t ignored_count = 0;
    for (uint32_t round = 0; round < round_count; round += 1) {
        uint64_t used_size = tree_arena.used_size;
        String pattern = round < pattern_count
                             ? string_from_c_string(TYPED_PATTERNS[round])
                             : typed_pattern_of_path(&seed, tree_files[random_next(&seed) % tree_file_count].path,
                                                     1 + round % 11, &tree_arena);
        if (pattern.size == 0) pattern = string_literal("x");
        type_text(pattern);
        CHECK(rows_are_expected(tree_files, tree_file_count, pattern));
        full_count += popup()->row_count == QUICK_OPEN_MATCH_LIMIT ? 1 : 0;
        ignored_count += popup()->is_ignored ? 1 : 0;
        // The last rows, scrolled into view by the selected row.
        send_key(Key::Down, MODIFIER_COMMAND);
        app_run_until_idle(&app);
        CHECK(popup()->row_count == 0 || popup()->selected_row == popup()->row_count - 1);
        CHECK(rows_are_expected(tree_files, tree_file_count, pattern));
        // The same files in another order of the index: the same rows.
        String rows_before = rows_text(&tree_arena);
        install_files(tree_files, tree_file_count, 2 + round);
        app_run_until_idle(&app);
        CHECK(rows_are_expected(tree_files, tree_file_count, pattern) && string_equals(rows_before, rows_text(&tree_arena)));
        arena_rewind(&tree_arena, used_size);
        test_report_round("test_rows_drawn", 0xD2A3, round, failure_count);
    }
    CHECK(full_count > 2 && ignored_count > 0 && !app.draw_list.is_truncated);
    // What the eye expects at the top, and names that are not text: they are found by their ASCII
    // bytes and drawn with escapes.
    type_text(string_literal("notutf8"));
    CHECK(popup()->row_count == 1 && string_equals(row_path(0), string_literal("odd/not\xFF\xFEutf8.c")) && row_is_drawn(0));
    type_text(string_literal("makefile"));
    CHECK(string_equals(row_path(0), string_literal("Makefile")));
    type_text(string_literal("text lay"));
    CHECK(string_equals(row_path(0), string_literal("docs/design/Text Layout.md")));
    // A pattern that matches nothing has a row that says so, and no other glyph below the field.
    type_text(string_literal("zzzz"));
    Rectangle field = field_rectangle();
    Rectangle box = popup_rectangle();
    float notice_y = field.y + field.height + floorf(app.ui.metrics.row_height / 2.0f);
    CHECK(popup()->row_count == 0 && popup()->visible_row_count == 1 &&
          has_text(field.x, notice_y + app.ui.metrics.padding_y, string_literal("no file matches"), FontStyle::Regular,
                   theme_color(ThemeColor::TextDim)));
    CHECK(popup_glyph_count_in({box.x, notice_y, box.width, app.ui.metrics.row_height}) == 13);
    app_end();
}

static void directories_create(String path) {
    uint8_t bytes[4096];
    ASSERT(path.size < sizeof(bytes));
    memcpy(bytes, path.data, path.size);
    bytes[path.size] = 0;
    for (uint64_t offset = 1; offset < path.size; offset += 1) {
        if (bytes[offset] != '/') continue;
        bytes[offset] = 0;
        mkdir((const char *)bytes, 0755);
        bytes[offset] = '/';
    }
}

// Writes the files of tree_files below `root`, which is there or is made, in an order drawn from
// `seed`, each with a few lines. Names that the file system does not take are left out.
static void tree_write(String root, uint64_t seed) {
    static uint32_t order[sizeof(tree_files) / sizeof(tree_files[0])];
    for (uint32_t index = 0; index < tree_file_count; index += 1) order[index] = index;
    for (uint32_t index = tree_file_count; index > 1; index -= 1) {
        uint32_t other = (uint32_t)(random_next(&seed) % index);
        uint32_t swapped = order[index - 1];
        order[index - 1] = order[other];
        order[other] = swapped;
    }
    mkdir(test_c_string(root), 0755);
    uint64_t used_size = tree_arena.used_size;
    for (uint32_t index = 0; index < tree_file_count; index += 1) {
        String path = path_join(root, tree_files[order[index]].path, &tree_arena);
        directories_create(path);
        test_file_write(path, string_literal("first line\nsecond line\nthird line with more text\nfourth\n"));
    }
    arena_rewind(&tree_arena, used_size);
}

// The same files written to disk in two orders, and listed by the application: the rows do not
// depend on the order in which a directory gives its entries.
static void test_rows_of_trees_on_disk() {
    uint64_t seed = 0xD15C;
    uint64_t failure_count = test_failure_count;
    arena_rewind(&tree_arena, 0);
    tree_file_count = 0;
    char path[128];
    while (tree_file_count < 160) {
        // Lower case, and names of distinct letters: the file system folds case.
        snprintf(path, sizeof(path), "%s/%s_%llu%s", MODULES[random_next(&seed) % 10], PARTS[random_next(&seed) % 14],
                 (unsigned long long)(random_next(&seed) % 12), EXTENSIONS[random_next(&seed) % 4]);
        tree_add(string_from_c_string(path), false);
    }
    String roots[2] = {join(files.directory, "disk-one"), join(files.directory, "disk-two")};
    tree_write(roots[0], 11);
    tree_write(roots[1], 12);
    const char *const patterns[] = {"view", "a", "qo", "_1.h", "text/", "mm", "s_3", "appmain", "zzz"};
    static uint8_t first_rows[16][8192];
    static uint64_t first_row_sizes[16];
    for (uint32_t root_index = 0; root_index < 2; root_index += 1) {
        app_begin(2400, 1400, 2.0f, &roots[root_index], 1);
        open_popup();
        for (uint32_t index = 0; index < sizeof(patterns) / sizeof(patterns[0]); index += 1) {
            uint64_t used_size = tree_arena.used_size;
            type_text(string_from_c_string(patterns[index]));
            CHECK(rows_are_expected(tree_files, tree_file_count, string_from_c_string(patterns[index])));
            String text = rows_text(&tree_arena);
            uint64_t size = minimum<uint64_t>(text.size, sizeof(first_rows[0]));
            if (root_index == 0) {
                memcpy(first_rows[index], text.data, size);
                first_row_sizes[index] = size;
            } else {
                CHECK(size == first_row_sizes[index] && memcmp(first_rows[index], text.data, size) == 0);
            }
            arena_rewind(&tree_arena, used_size);
            test_report_round("test_rows_of_trees_on_disk", 0xD15C, root_index * 100 + index, failure_count);
        }
        app_end();
    }
}

static const ProjectGitBasePicker *picker() {
    return &app.git_tables.base_picker;
}

static uint64_t document_state_id() {
    uint32_t document_index = active_document();
    return document_index != INVALID_INDEX ? app.documents[document_index].document.state_id : 0;
}

// What a key must not change below the popup.
struct StateBelow {
    uint32_t project_count;
    uint32_t active_project_index;
    uint32_t tab_count;
    uint32_t active_tab_index;
    uint64_t state_id;
    bool is_side_panel_visible;
    bool is_picker_open;
    float font_size;
};

static StateBelow state_below() {
    StateBelow state = {};
    state.project_count = app.project_count;
    state.active_project_index = app.active_project_index;
    state.tab_count = app.projects[app.active_project_index].tab_count;
    state.active_tab_index = app_active_tab(&app);
    state.state_id = document_state_id();
    state.is_side_panel_visible = app.is_side_panel_visible;
    state.is_picker_open = picker()->is_open;
    state.font_size = app.atlas.font_size;
    return state;
}

static bool state_below_equals(StateBelow a, StateBelow b) {
    return a.project_count == b.project_count && a.active_project_index == b.active_project_index &&
           a.tab_count == b.tab_count && a.active_tab_index == b.active_tab_index && a.state_id == b.state_id &&
           a.is_side_panel_visible == b.is_side_panel_visible && a.is_picker_open == b.is_picker_open &&
           a.font_size == b.font_size;
}

enum struct PopupState : uint8_t {
    Tabs,          // an empty field: the rows are the tabs
    Matches,       // a pattern with matches
    NoMatches,     // a pattern without
    Searching,     // the rows of the pattern before, the search of the field's pattern not started yet
    TooLong,
    Count,
};

static const char *const POPUP_STATE_NAMES[] = {"tabs", "matches", "no matches", "searching", "too long"};

// Puts the popup into `state` with the second row selected where it has two.
static void popup_enter(PopupState state) {
    if (popup()->is_open) send_key(Key::Escape, 0);
    app_run_until_idle(&app);
    open_popup();
    uint8_t long_text[QUICK_OPEN_PATTERN_SIZE_LIMIT + 1];
    memset(long_text, 'e', sizeof(long_text));
    if (state == PopupState::Matches) type_text(string_literal("view"));
    if (state == PopupState::NoMatches) type_text(string_literal("zzzz"));
    if (state == PopupState::TooLong) type_text({long_text, sizeof(long_text)});
    if (state == PopupState::Searching) {
        type_text(string_literal("view"));
        // The job table is full: the search of the next pattern cannot start.
        while (job_allocate(&app, (uint8_t)QuickOpenJobKind::Search) != INVALID_INDEX) {}
        send_text(string_literal("s"));
    }
    if (state != PopupState::Searching) app_run_until_idle(&app);
    send_key(Key::Down, 0);
    app_run_frame(&app, nullptr, 0);
}

// Frees the jobs that popup_enter took for PopupState::Searching.
static void job_table_free() {
    pthread_mutex_lock(&app.jobs.queue.mutex);
    uint32_t allocated[JOB_LIMIT];
    uint32_t allocated_count = 0;
    for (uint32_t index = 0; index < JOB_LIMIT; index += 1) {
        if (app.jobs.queue.states[index] != JobState::Preparing) continue;
        allocated[allocated_count] = index;
        allocated_count += 1;
    }
    pthread_mutex_unlock(&app.jobs.queue.mutex);
    for (uint32_t index = 0; index < allocated_count; index += 1) job_discard(&app, allocated[index]);
}

// Every key of the key table, and the keys of the popup, in every state of the popup. The popup
// either closes (Escape, the key of QuickOpen, Return on a row) or stays; the selected row moves
// by the keys that move it and by no other; and nothing below the popup changes.
static void test_keys_in_every_state() {
    uint64_t seed = 0x4E75;
    tree_fill(&seed, 200);
    begin_made_project("keys", 1800, 1200, 2.0f);
    install_files(tree_files, tree_file_count, 1);
    tree_write(project_directory, 3);
    for (uint32_t index = 0; index < 4; index += 1)
        CHECK(tab_open_untitled(&app, app.active_project_index) != INVALID_INDEX);
    app_run_until_idle(&app);
    CHECK(app.projects[app.active_project_index].tab_count == 4 && document_state_id() != 0);

    uint32_t binding_count = 0;
    const KeyBinding *bindings = command_key_bindings(&binding_count);
    struct TestedKey {
        Key key;
        uint8_t modifiers;
    };
    static TestedKey keys[512];
    uint32_t key_count = 0;
    for (uint32_t index = 0; index < binding_count; index += 1) {
        keys[key_count] = {bindings[index].key, bindings[index].modifiers};
        key_count += 1;
    }
    const TestedKey more_keys[] = {
        {Key::Escape, 0},
        {Key::Return, 0},
        {Key::Tab, 0},
        {Key::Tab, MODIFIER_SHIFT},
        {Key::Up, MODIFIER_COMMAND},
        {Key::Down, MODIFIER_COMMAND},
        {Key::Escape, MODIFIER_SHIFT},
        {Key::F7, MODIFIER_COMMAND},
        {Key::W, MODIFIER_COMMAND | MODIFIER_SHIFT},
        {Key::Q, MODIFIER_CONTROL},
        {Key::Space, MODIFIER_CONTROL},
        {Key::Backspace, MODIFIER_COMMAND},
        {Key::Delete, MODIFIER_OPTION},
    };
    for (uint32_t index = 0; index < sizeof(more_keys) / sizeof(more_keys[0]); index += 1) {
        keys[key_count] = more_keys[index];
        key_count += 1;
    }
    uint32_t closed_count = 0;
    uint32_t moved_count = 0;
    for (uint32_t state_index = 0; state_index < (uint32_t)PopupState::Count; state_index += 1) {
        PopupState state = (PopupState)state_index;
        for (uint32_t key_index = 0; key_index < key_count; key_index += 1) {
            Key key = keys[key_index].key;
            uint8_t modifiers = keys[key_index].modifiers;
            popup_enter(state);
            bool has_rows = state != PopupState::NoMatches && state != PopupState::TooLong;
            CHECK(popup()->is_open && popup()->selected_row == (has_rows ? 1u : 0u) &&
                  popup()->row_count >= (has_rows ? 3u : 0u));
            StateBelow before = state_below();
            uint32_t row_count = popup()->row_count;
            uint64_t text_generation = popup()->field.text_generation;
            uint32_t tab_index_of_row = has_rows && !popup()->are_rows_matches ? popup()->rows[1].tab_index : INVALID_INDEX;
            send_key(key, modifiers);
            app_run_frame(&app, nullptr, 0);
            StateBelow after = state_below();

            const KeyBinding *binding = command_find_key_binding(key, modifiers);
            bool is_close_key = key == Key::Escape || (binding != nullptr && binding->command == Command::QuickOpen);
            bool is_choice = key == Key::Return && (state == PopupState::Tabs || state == PopupState::Matches);
            bool is_as_expected = popup()->is_open == (!is_close_key && !is_choice);
            if (popup()->is_open) {
                int64_t step = 0;
                int64_t page = maximum<uint32_t>(popup()->visible_row_count, 1);
                if (key == Key::Up && modifiers == 0) step = -1;
                if (key == Key::Down && modifiers == 0) step = 1;
                if (key == Key::PageUp && modifiers == 0) step = -page;
                if (key == Key::PageDown && modifiers == 0) step = page;
                if (key == Key::Up && modifiers == MODIFIER_COMMAND) step = -(int64_t)row_count;
                if (key == Key::Down && modifiers == MODIFIER_COMMAND) step = row_count;
                // A key that changes the text of the field changes the rows; those keys are of the
                // field and are tested with it.
                bool is_text_same = popup()->field.text_generation == text_generation;
                int64_t selected_row = has_rows ? clamp<int64_t>(1 + step, 0, (int64_t)row_count - 1) : 0;
                is_as_expected = is_as_expected && app.focus == Focus::QuickOpen &&
                                 (!is_text_same || popup()->selected_row == (uint32_t)selected_row);
                moved_count += step != 0 && is_text_same && has_rows ? 1 : 0;
                // Return where the rows of the pattern are not there yet waits for them.
                is_as_expected =
                    is_as_expected && popup()->is_choice_waiting == (key == Key::Return && state == PopupState::Searching);
            } else {
                is_as_expected = is_as_expected && app.focus == Focus::EditorArea;
                closed_count += 1;
            }
            if (is_choice && state == PopupState::Tabs) {
                is_as_expected =
                    is_as_expected && after.active_tab_index == tab_index_of_row && after.tab_count == before.tab_count;
                after.active_tab_index = before.active_tab_index;
                after.state_id = before.state_id;
            } else if (is_choice) {
                is_as_expected = is_as_expected && after.tab_count == before.tab_count + 1;
                after.tab_count = before.tab_count;
                after.active_tab_index = before.active_tab_index;
                after.state_id = before.state_id;
            }
            is_as_expected = is_as_expected && state_below_equals(before, after) && !app.draw_list.is_truncated;
            CHECK(is_as_expected);
            if (!is_as_expected) {
                fprintf(stderr, "state %s, key %u with modifiers %u: open %u, selected row %u of %u, focus %u\n",
                        POPUP_STATE_NAMES[state_index], (uint32_t)key, modifiers, popup()->is_open, popup()->selected_row,
                        popup()->row_count, (uint32_t)app.focus);
            }
            if (state == PopupState::Searching) {
                job_table_free();
                app_run_until_idle(&app);
            }
            // A file that Return opened, at once or when its rows came, is closed again, so that
            // every round starts with the same tabs.
            bool is_late_choice = key == Key::Return && state == PopupState::Searching;
            if ((is_choice && state == PopupState::Matches) || is_late_choice) {
                CHECK(!popup()->is_open && app.projects[app.active_project_index].tab_count == 5);
                tab_close(&app, app_active_tab(&app));
                app_run_until_idle(&app);
            }
            CHECK(app.projects[app.active_project_index].tab_count == 4 && !app.question.is_open);
        }
    }
    CHECK(closed_count >= 4 * (uint32_t)PopupState::Count && moved_count >= 6 * 3);
    if (popup()->is_open) send_key(Key::Escape, 0);
    app_run_until_idle(&app);
    app_end();
}

// The job table is full when a search is due: the popup says "searching" and keeps what it shows,
// asks again every 50 ms, and searches as soon as a job is free. Return meanwhile waits for the rows.
static void test_job_table_full() {
    uint64_t seed = 0x70B5;
    tree_fill(&seed, 200);
    begin_made_project("jobs-full", 1800, 1200, 2.0f);
    install_files(tree_files, tree_file_count, 1);
    tree_write(project_directory, 4);
    popup_enter(PopupState::Searching);
    CHECK(popup()->is_open && !popup()->has_job && popup()->is_search_wanted && popup()->note == QuickOpenNote::Searching);
    CHECK(note_is_drawn(string_literal("searching")) && string_equals({popup()->row_pattern, 4}, string_literal("view")));
    uint32_t row_count = popup()->row_count;
    uint64_t time = app_time_nanoseconds(&app);
    for (uint32_t frame = 0; frame < 200; frame += 1) {
        // What is due next is the next look for a job, at most 50 ms away.
        double timeout_seconds = app_wait_timeout_seconds(&app);
        CHECK(timeout_seconds >= 0.0 && timeout_seconds <= 0.05);
        app.headless_time_nanoseconds = maximum(app.headless_time_nanoseconds, app.next_due_nanoseconds);
        app_run_frame(&app, nullptr, 0);
        CHECK(!popup()->has_job && popup()->is_search_wanted && popup()->row_count == row_count);
    }
    CHECK(app_time_nanoseconds(&app) - time >= 100 * 50000000ull);
    send_key(Key::Return, 0);
    CHECK(popup()->is_open && popup()->is_choice_waiting);
    job_table_free();
    app_run_until_idle(&app);
    CHECK(!popup()->is_open && !popup()->has_job);
    if (active_document() == INVALID_INDEX) {
        CHECK(active_document() != INVALID_INDEX);
        app_end();
        return;
    }
    // The first row of "views" was opened, not the row of "view" that was selected.
    static ExpectedSearch expected;
    expected_search(tree_files, tree_file_count, string_literal("views"), &expected);
    String name = app_document_name(&app, active_document());
    CHECK(expected.row_count > 0 && string_ends_with(tree_files[expected.rows[0].file_index].path, name) && name.size > 0);
    app_end();
}

constexpr uint32_t REPOSITORY_NOTE_COUNT = 20;

// A repository with a branch and a tag, for the base picker: three files and
// REPOSITORY_NOTE_COUNT more in "notes".
static String repository_create(const char *name) {
    String root = join(files.directory, name);
    CHECK(mkdir(test_c_string(root), 0755) == 0);
    CHECK(test_file_write(join(root, "main.cpp"), string_literal("int main() {}\n")));
    CHECK(test_file_write(join(root, "view.cpp"), string_literal("first\nsecond\n")));
    CHECK(test_file_write(join(root, "view.h"), string_literal("first\nsecond\n")));
    CHECK(mkdir(test_c_string(join(root, "notes")), 0755) == 0);
    for (uint32_t index = 0; index < REPOSITORY_NOTE_COUNT; index += 1) {
        uint8_t note_bytes[64];
        String note = numbered_name(note_bytes, "notes/note_", index, 2, ".txt");
        CHECK(test_file_write(path_join(root, note, &tree_arena), string_literal("note\n")));
    }
    test_git_run(&tree_arena, root,
                 "git init -q . && git add -A && git commit -q -m one && git branch feature && git tag v1");
    return root;
}

static bool picker_field_rectangle(Rectangle *rectangle) {
    return item_rectangle(ui_id(string_literal("base picker field"), 0), rectangle);
}

// The rectangles over the whole window in the color that dims what a popup covers.
static uint32_t veil_instance_count() {
    Color veil = app.theme.colors[(uint32_t)ThemeColor::EditorBackground];
    veil.alpha = 128;
    uint32_t count = 0;
    for (uint64_t index = 0; index < app.draw_list.instances.count; index += 1) {
        const DrawInstance *instance = &app.draw_list.instances.items[index];
        bool is_whole_window = instance->x == 0.0f && instance->y == 0.0f && instance->width == app.layout.window.width &&
                               instance->height == app.layout.window.height;
        bool is_veil = instance->color.red == veil.red && instance->color.green == veil.green &&
                       instance->color.blue == veil.blue && instance->color.alpha == veil.alpha;
        if (instance->kind == DrawKind::Rectangle && is_whole_window && is_veil) count += 1;
    }
    return count;
}

static bool rectangle_equals(Rectangle a, Rectangle b) {
    return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height;
}

// Quick open and the base picker: both stand where app_popup_rectangle puts a popup, and each
// has the keyboard and the pointer to itself until it is dismissed.
static void test_two_popups() {
    String root = repository_create("two-popups");
    const UiMetrics *metrics = &app.ui.metrics;
    // A window with room for both popups below the tab strip, one more, and one that is too low
    // for the base picker and for all rows of quick open.
    const uint32_t heights[] = {3200, 1200, 700};
    for (uint32_t size_index = 0; size_index < 3; size_index += 1) {
        app_begin(2400, heights[size_index], 2.0f, &root, 1);
        CHECK(app_open_path(&app, join(root, "main.cpp")));
        app_run_until_idle(&app);
        float gap = floorf(metrics->row_height / 2.0f);
        float title_height = app.layout.title_strip.height;
        uint32_t row_limit = QUICK_OPEN_VISIBLE_ROW_LIMIT;
        if (size_index == 2) {
            float room_height = (float)heights[size_index] - title_height - 2.0f * (metrics->border + gap);
            row_limit = (uint32_t)floorf(room_height / metrics->row_height) - 1;
            CHECK(row_limit < QUICK_OPEN_VISIBLE_ROW_LIMIT && row_limit >= 3);
        }
        Rectangle expected = app_popup_rectangle(&app, QUICK_OPEN_CELL_LIMIT, row_limit + 1);
        float tab_strip_end_y = app.layout.tab_strip.y + app.layout.tab_strip.height;
        float window_end_y = app.layout.window.height;
        CHECK(tab_strip_end_y > title_height);
        open_popup();
        type_text(string_literal("note"));
        CHECK(popup()->row_count == REPOSITORY_NOTE_COUNT && popup()->visible_row_count == row_limit);
        Rectangle field = field_rectangle();
        Rectangle box = popup_rectangle();
        CHECK(rectangle_equals(box, expected) && box.y >= title_height);
        CHECK(box.y + box.height <= app.layout.window.height && field.x == box.x + metrics->border + metrics->padding_x);
        // The field stays where it is while the rows come and go, and the box ends below the last.
        type_text(string_literal("view"));
        box = popup_rectangle();
        CHECK(popup()->row_count == 2 && rectangle_equals(field_rectangle(), field));
        CHECK(box.x == expected.x && box.y == expected.y && box.width == expected.width && box.height < expected.height);
        type_text(string_literal("zzzz"));
        CHECK(rectangle_equals(field_rectangle(), field) && popup_rectangle().y == expected.y);
        type_text({});
        CHECK(rectangle_equals(field_rectangle(), field) && popup()->row_count == 0 && popup_rectangle().y == expected.y);

        // The key of the base picker does nothing while quick open is open, and a press on the
        // status item of the base closes quick open and opens nothing.
        send_key(Key::B, MODIFIER_SHIFT | MODIFIER_COMMAND);
        app_run_until_idle(&app);
        CHECK(popup()->is_open && !picker()->is_open && app.focus == Focus::QuickOpen);
        uint32_t base_item_index = INVALID_INDEX;
        for (uint32_t index = 0; index < app.status_line.item_count; index += 1) {
            const StatusItem *item = &app.status_line.items[index];
            if (!item->is_continuation && item->command == Command::ChooseBase) base_item_index = index;
        }
        Rectangle base_item = {};
        CHECK(base_item_index != INVALID_INDEX &&
              item_rectangle(ui_id(string_literal("status item"), base_item_index), &base_item));
        float item_x = base_item.x + base_item.width / 2.0f;
        float item_y = base_item.y + base_item.height / 2.0f;
        send(PlatformEventKind::PointerMove, item_x, item_y, PointerButton::Left);
        send(PlatformEventKind::PointerPress, item_x, item_y, PointerButton::Left);
        send(PlatformEventKind::PointerRelease, item_x, item_y, PointerButton::Left);
        app_run_until_idle(&app);
        CHECK(!popup()->is_open && !picker()->is_open && app.focus == Focus::EditorArea);
        // The same press without a popup opens the base picker.
        send(PlatformEventKind::PointerPress, item_x, item_y, PointerButton::Left);
        send(PlatformEventKind::PointerRelease, item_x, item_y, PointerButton::Left);
        app_run_until_idle(&app);
        CHECK(picker()->is_open && !popup()->is_open && app.focus == Focus::BasePicker);
        send_key(Key::Escape, 0);
        app_run_until_idle(&app);
        CHECK(!picker()->is_open && !popup()->is_open && app.focus == Focus::EditorArea);

        // The base picker stands at the same place: centered, and hanging from the lower edge
        // of the tab strip where the window has room for that.
        send_key(Key::B, MODIFIER_SHIFT | MODIFIER_COMMAND);
        app_run_until_idle(&app);
        Rectangle picker_field = {};
        CHECK(picker()->is_open && app.focus == Focus::BasePicker && picker_field_rectangle(&picker_field));
        Rectangle picker_box =
            app_popup_rectangle(&app, PROJECT_GIT_PICKER_CELL_COUNT, PROJECT_GIT_PICKER_LIST_ROW_COUNT + 4);
        CHECK(picker_field.y == picker_box.y + metrics->border + gap);
        float window_middle = app.layout.window.x + app.layout.window.width / 2.0f;
        CHECK(fabsf(picker_box.x + picker_box.width / 2.0f - window_middle) <= 1.0f);
        CHECK(fabsf(expected.x + expected.width / 2.0f - window_middle) <= 1.0f);
        if (size_index < 2) {
            CHECK(picker_box.y == tab_strip_end_y && expected.y == tab_strip_end_y);
        } else {
            // A popup the window is too low for stands higher, and none covers the title strip:
            // the base picker, which has no smaller size, is cut to the room below it.
            CHECK(picker_box.y == title_height && picker_box.height == window_end_y - title_height);
            CHECK(expected.y >= title_height && expected.y < tab_strip_end_y);
            CHECK(expected.y + expected.height == window_end_y || expected.y == title_height);
        }
        CHECK(picker_box.y + picker_box.height <= window_end_y && veil_instance_count() == 1);
        // The key of the command that opened it closes the base picker as it closes quick open.
        send_key(Key::B, MODIFIER_SHIFT | MODIFIER_COMMAND);
        app_run_until_idle(&app);
        CHECK(!picker()->is_open && app.focus == Focus::EditorArea && veil_instance_count() == 0);
        send_key(Key::B, MODIFIER_SHIFT | MODIFIER_COMMAND);
        app_run_until_idle(&app);
        CHECK(picker()->is_open && app.focus == Focus::BasePicker);
        // The key of quick open does nothing while the base picker is open.
        send_key(Key::P, MODIFIER_COMMAND);
        app_run_until_idle(&app);
        CHECK(picker()->is_open && !popup()->is_open && app.focus == Focus::BasePicker);
        send_key(Key::Escape, 0);
        app_run_until_idle(&app);
        CHECK(!picker()->is_open && !popup()->is_open && app.focus == Focus::EditorArea);
        // A popup that is dismissed gives the keys back to whoever had them: the side panel.
        send_key(Key::E, MODIFIER_SHIFT | MODIFIER_COMMAND);
        app_run_until_idle(&app);
        CHECK(app.focus == Focus::SidePanel);
        open_popup();
        CHECK(veil_instance_count() == 1);
        send_key(Key::Escape, 0);
        app_run_until_idle(&app);
        CHECK(!popup()->is_open && app.focus == Focus::SidePanel);
        open_popup();
        send_key(Key::P, MODIFIER_COMMAND);
        app_run_until_idle(&app);
        CHECK(!popup()->is_open && app.focus == Focus::SidePanel);
        send_key(Key::B, MODIFIER_SHIFT | MODIFIER_COMMAND);
        app_run_until_idle(&app);
        CHECK(picker()->is_open && app.focus == Focus::BasePicker);
        send_key(Key::Return, 0);
        app_run_until_idle(&app);
        CHECK(!picker()->is_open && app.focus == Focus::SidePanel);
        // Go to line is of the same family: the same line, the veil, the key of its command.
        send_key(Key::G, MODIFIER_CONTROL);
        app_run_until_idle(&app);
        Rectangle line_box = app_popup_rectangle(&app, FIND_STRIP_LINE_FIELD_CELL_COUNT, 3);
        CHECK(app.find_strip.is_line_popup_open && app.focus == Focus::FindStrip && veil_instance_count() == 1);
        CHECK(line_box.y == tab_strip_end_y);
        send_key(Key::G, MODIFIER_CONTROL);
        app_run_until_idle(&app);
        CHECK(!app.find_strip.is_line_popup_open && app.focus == Focus::SidePanel && veil_instance_count() == 0);
        // A row of quick open that is opened gives the keys to the editor area.
        open_popup();
        type_text(string_literal("view.h"));
        send_key(Key::Return, 0);
        app_run_until_idle(&app);
        CHECK(!popup()->is_open && active_file_is("view.h") && !app.draw_list.is_truncated && app.draw_list.clip_depth == 0);
        app_end();
    }
}

// The place the input method is told: the caret of the field while the popup has the focus, in
// front of a composition, and the caret of the editor area again when the popup closes.
static void test_text_input_rectangle() {
    uint64_t seed = 0x1ABE;
    tree_fill(&seed, 100);
    begin_made_project("input", 1800, 1200, 2.0f);
    install_files(tree_files, tree_file_count, 1);
    CHECK(tab_open_untitled(&app, app.active_project_index) != INVALID_INDEX);
    app_run_until_idle(&app);
    CHECK(run("text some text\nwait"));
    const UiMetrics *metrics = &app.ui.metrics;
    Rectangle editor_caret = app.editing.main_caret_rectangle;
    CHECK(editor_caret.height > 0.0f && rectangle_equals(app.text_input_rectangle, editor_caret));
    open_popup();
    Rectangle field = field_rectangle();
    Rectangle told = app.text_input_rectangle;
    float text_x = floorf(field.x + metrics->border + metrics->padding_x);
    CHECK(told.x == text_x && told.y >= field.y && told.y + told.height <= field.y + field.height);
    CHECK(told.height == metrics->cell_height && rectangle_equals(app.editing.main_caret_rectangle, editor_caret));
    type_text(string_literal("vie"));
    CHECK(app.text_input_rectangle.x == text_x + 3.0f * metrics->cell_width && app.text_input_rectangle.y == told.y);
    // A composition stands at the caret: the place is where it begins, and the pattern is not
    // searched for it.
    PlatformEvent composition = {};
    composition.kind = PlatformEventKind::TextComposition;
    composition.text = string_literal("\xE3\x81\xAB\xE3\x81\xBB");
    app_run_frame(&app, &composition, 1);
    app_run_until_idle(&app);
    CHECK(popup()->field.composition_size == 6 && popup()->pattern_size == 3 && popup()->row_offset_count == 3);
    CHECK(app.text_input_rectangle.x == text_x + 3.0f * metrics->cell_width);
    send_key(Key::Left, 0);
    app_run_until_idle(&app);
    CHECK(app.text_input_rectangle.x == text_x + 2.0f * metrics->cell_width);
    // Committed, it is part of the pattern.
    send_text(string_literal("\xE6\x97\xA5"));
    app_run_until_idle(&app);
    CHECK(popup()->field.composition_size == 0 && popup()->pattern_size == 6 &&
          string_equals({popup()->pattern, 6}, string_literal("vi\xE6\x97\xA5"
                                                              "e")));
    // Closed with a composition in progress: the composition is gone, the text is not typed into
    // the document, and the caret of the editor area is the place again.
    app_run_frame(&app, &composition, 1);
    uint64_t state_id = document_state_id();
    send_key(Key::Escape, 0);
    app_run_until_idle(&app);
    CHECK(!popup()->is_open && popup()->field.composition_size == 0);
    CHECK(document_state_id() == state_id && app.editing.composition_size == 0);
    CHECK(rectangle_equals(app.editing.main_caret_rectangle, editor_caret) &&
          rectangle_equals(app.text_input_rectangle, editor_caret));
    // A field that is longer than its room scrolls: the place stays inside the field.
    open_popup();
    uint8_t long_text[400];
    memset(long_text, 'w', sizeof(long_text));
    type_text({long_text, sizeof(long_text)});
    field = field_rectangle();
    told = app.text_input_rectangle;
    CHECK(told.x >= field.x && told.x <= field.x + field.width && told.x > field.x + field.width / 2.0f);
    send_key(Key::Home, 0);
    app_run_until_idle(&app);
    CHECK(app.text_input_rectangle.x == text_x);
    send_key(Key::Escape, 0);
    app_run_until_idle(&app);
    app_end();
}

// What the field takes: a megabyte from the clipboard is refused with a message, line terminators
// and control codes of a paste are spaces, bytes that are not UTF-8 never reach the pattern, and a
// pattern at its size limit is searched.
static void test_field_input() {
    uint64_t seed = 0xF1E1;
    tree_fill(&seed, 200);
    begin_made_project("field", 1800, 1200, 2.0f);
    install_files(tree_files, tree_file_count, 1);
    open_popup();
    type_text(string_literal("view"));
    uint32_t row_count = popup()->row_count;
    uint64_t megabyte = 1ull << 20;
    uint8_t *bytes = arena_allocate(&tree_arena, megabyte, 1);
    ASSERT(bytes != nullptr);
    for (uint64_t offset = 0; offset < megabyte; offset += 1) bytes[offset] = (uint8_t)("src/app/view\n"[offset % 13]);
    CHECK(platform_write_clipboard_text({bytes, megabyte}) == ClipboardResult::Ok);
    uint64_t start = time_now_nanoseconds();
    send_key(Key::V, MODIFIER_COMMAND);
    double paste_milliseconds = (double)(time_now_nanoseconds() - start) / 1e6;
    app_run_until_idle(&app);
    CHECK(popup()->is_open && popup()->pattern_size == 4 && popup()->row_count == row_count);
    CHECK(message_is("the clipboard holds too much text for a pattern"));
    if (test_is_measuring())
        printf("a megabyte in the clipboard, pasted into the field: refused in %.2f ms\n", paste_milliseconds);
    // Line terminators of both kinds, a tab character and a control code.
    CHECK(platform_write_clipboard_text(string_literal("src\r\napp\nview\tlayout\x01"
                                                       "h")) == ClipboardResult::Ok);
    send_key(Key::A, MODIFIER_COMMAND);
    send_key(Key::V, MODIFIER_COMMAND);
    app_run_until_idle(&app);
    String pattern = {popup()->pattern, popup()->pattern_size};
    CHECK(string_find_byte(pattern, '\n', 0) == INVALID_OFFSET && string_find_byte(pattern, '\r', 0) == INVALID_OFFSET);
    CHECK(string_find_byte(pattern, '\t', 0) == INVALID_OFFSET && string_find_byte(pattern, 0x01, 0) == INVALID_OFFSET);
    CHECK(string_starts_with(pattern, string_literal("src")) && string_ends_with(pattern, string_literal("h")));
    CHECK(rows_are_expected(tree_files, tree_file_count, pattern));
    // Text that is not UTF-8, as no input method sends it: what the field makes of it is valid.
    type_text(string_literal("no\xFFt\xFE\xE6\x97utf8"));
    pattern = {popup()->pattern, popup()->pattern_size};
    bool is_valid = true;
    for (uint64_t offset = 0; offset < pattern.size;) {
        Cluster cluster = cluster_next(pattern.data + offset, pattern.size - offset);
        is_valid = is_valid && cluster.kind == ClusterKind::Text;
        offset += cluster.size;
    }
    CHECK(is_valid && pattern.size >= 7 && rows_are_expected(tree_files, tree_file_count, pattern));
    if (!is_valid || pattern.size < 7) print_text("the pattern of text that is not UTF-8 is", pattern);
    // A pattern at its limit, of bytes that a path holds over and over.
    uint8_t limit_text[QUICK_OPEN_PATTERN_SIZE_LIMIT];
    memset(limit_text, 'e', sizeof(limit_text));
    memcpy(limit_text, "srcappview", 10);
    type_text({limit_text, sizeof(limit_text)});
    CHECK(popup()->pattern_size == QUICK_OPEN_PATTERN_SIZE_LIMIT && !popup()->is_pattern_too_long);
    CHECK(rows_are_expected(tree_files, tree_file_count, {limit_text, sizeof(limit_text)}) && popup()->row_count == 0);
    send_key(Key::Escape, 0);
    app_run_until_idle(&app);
    app_end();
}

// The forms of a place behind the pattern, and the forms that are none.
static void test_place_forms() {
    uint64_t seed = 0x91ACE;
    tree_fill(&seed, 120);
    begin_made_project("place", 1800, 1200, 2.0f);
    install_files(tree_files, tree_file_count, 1);
    open_popup();
    struct Form {
        const char *text;
        const char *pattern;
        bool has_line;
        uint64_t line;
        uint64_t column;
    };
    const Form forms[] = {
        {"view:12", "view", true, 12, 0},
        {"view:12:7", "view", true, 12, 7},
        {"view:", "view", false, 0, 0},
        {"view:12:", "view", true, 12, 0},
        {"view:0", "view", true, 0, 0},
        {"view:0:0", "view", true, 0, 0},
        {"view:007:08", "view", true, 7, 8},
        {"view:a", "view:a", false, 0, 0},
        {"view:12a", "view:12a", false, 0, 0},
        {"view:12:a", "view:12:a", false, 0, 0},
        {"view::12", "view:", true, 12, 0},
        {"view::", "view:", false, 0, 0},
        {"view:1:2:3", "view:1", true, 2, 3},
        {"view:1:2:", "view:1", true, 2, 0},
        {"view: 12", "view: 12", false, 0, 0},
        {"view:-1", "view:-1", false, 0, 0},
        {"view:+1", "view:+1", false, 0, 0},
        {"view:1.5", "view:1.5", false, 0, 0},
        {"12:", "12", false, 0, 0},
        {"12", "12", false, 0, 0},
        {":", "", false, 0, 0},
        {"::", ":", false, 0, 0},
        {":12", "", true, 12, 0},
        {":12:7", "", true, 12, 7},
        {":0", "", true, 0, 0},
        {":a", ":a", false, 0, 0},
        {"3:4", "3", true, 4, 0},
        {"view:18446744073709551615", "view", true, UINT64_MAX, 0},
        {"view:18446744073709551616:99999999999999999999", "view", true, UINT64_MAX, UINT64_MAX},
    };
    for (uint32_t index = 0; index < sizeof(forms) / sizeof(forms[0]); index += 1) {
        const Form *form = &forms[index];
        type_text(string_from_c_string(form->text));
        String pattern = string_from_c_string(form->pattern);
        bool is_read = string_equals({popup()->pattern, popup()->pattern_size}, pattern) &&
                       popup()->has_line == form->has_line && popup()->line == form->line && popup()->column == form->column;
        // A pattern is searched; without one the rows are the tabs.
        is_read = is_read && (pattern.size > 0 ? rows_are_expected(tree_files, tree_file_count, pattern)
                                               : !popup()->are_rows_matches && popup()->note == QuickOpenNote::None);
        CHECK(is_read);
        if (!is_read) print_text("the text is not read as expected", string_from_c_string(form->text));
    }
    send_key(Key::Escape, 0);
    app_run_until_idle(&app);
    app_end();
}

static bool caret_is_at(uint64_t offset) {
    uint32_t tab_index = app_active_tab(&app);
    if (tab_index == INVALID_INDEX) return false;
    const View *view = &app.tabs[tab_index].view;
    return view->selections.count == 1 && view->selections.items[0].caret_offset == offset &&
           view->selections.items[0].anchor_offset == offset;
}

static uint64_t thread_time_nanoseconds() {
    return clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
}

// Opening at a place on disk: a file whose name holds a colon, a line far down that the view
// scrolls to, a column behind a long line's first segment, and a row whose file has no room in
// the tab strip.
static void test_open_at_place() {
    String root = join(files.directory, "at-place");
    CHECK(mkdir(test_c_string(root), 0755) == 0);
    StringBuilder lines = string_builder_create(1 << 20, &tree_arena);
    for (uint32_t line = 1; line <= 5000; line += 1) {
        char text[32];
        snprintf(text, sizeof(text), "line %u\n", line);
        string_builder_append(&lines, string_from_c_string(text));
    }
    CHECK(test_file_write(join(root, "lines.txt"), string_builder_string(&lines)));
    CHECK(test_file_write(join(root, "with:colon.txt"), string_literal("one\ntwo\nthree\n")));
    CHECK(test_file_write(join(root, "with:12"), string_literal("one\ntwo\nthree\n")));
    // A line of two segments of two-byte clusters, and a short one behind it.
    uint64_t long_size = 2 * (uint64_t)SEGMENT_SIZE_LIMIT;
    uint8_t *long_line = arena_allocate(&tree_arena, long_size + 8, 1);
    ASSERT(long_line != nullptr);
    for (uint64_t offset = 0; offset < long_size; offset += 2) memcpy(long_line + offset, "\xC3\xA9", 2);
    memcpy(long_line + long_size, "\nend\n", 5);
    CHECK(test_file_write(join(root, "long.txt"), {long_line, long_size + 5}));
    app_begin(1800, 1200, 2.0f, &root, 1);

    // The colon of a name is pattern; a place can follow it.
    open_popup();
    type_text(string_literal("with:colon"));
    CHECK(popup()->row_count == 1 && string_equals(row_path(0), string_literal("with:colon.txt")) && !popup()->has_line);
    type_text(string_literal("with:colon:2:2"));
    CHECK(popup()->row_count == 1 && popup()->has_line && popup()->line == 2 && popup()->column == 2);
    send_key(Key::Return, 0);
    app_run_until_idle(&app);
    CHECK(!popup()->is_open && active_file_is("with:colon.txt") && caret_is_at(5));
    // A name that ends like a place is found by the text in front of the place.
    open_popup();
    type_text(string_literal("with:12"));
    CHECK(popup()->has_line && popup()->line == 12 && popup()->row_count == 2);
    type_text(string_literal("with:12:2:1"));
    CHECK(popup()->has_line && popup()->line == 2 &&
          string_equals({popup()->pattern, popup()->pattern_size}, string_literal("with:12")));
    CHECK(popup()->row_count == 1 && string_equals(row_path(0), string_literal("with:12")));
    send_key(Key::Return, 0);
    app_run_until_idle(&app);
    CHECK(active_file_is("with:12") && caret_is_at(4));

    // A line far down: the caret is there and the view has scrolled to it.
    open_popup();
    type_text(string_literal("lines:4000:3"));
    send_key(Key::Return, 0);
    app_run_until_idle(&app);
    uint32_t tab_index = app_active_tab(&app);
    CHECK(active_file_is("lines.txt") && status_has_item("line 4000, column 3") && app.editing.is_main_caret_shown);
    const View *view = &app.tabs[tab_index].view;
    uint64_t caret_offset = view->selections.items[0].caret_offset;
    CHECK(view->scroll.top_offset <= caret_offset && caret_offset - view->scroll.top_offset < 1000);
    // The same tab again, at another line: shown, not opened twice.
    uint32_t tab_count = app.projects[app.active_project_index].tab_count;
    open_popup();
    type_text(string_literal("lines:7"));
    send_key(Key::Return, 0);
    app_run_until_idle(&app);
    CHECK(app.projects[app.active_project_index].tab_count == tab_count && status_has_item("line 7, column 1"));
    CHECK(view->scroll.top_offset <= view->selections.items[0].caret_offset && app.editing.is_main_caret_shown);
    CHECK(view->selections.items[0].caret_offset == 42);

    // A column counts clusters within the first segment of the line; behind that the number is a
    // byte, as the status line shows it there, and one behind the end of the line is that end.
    open_popup();
    type_text(string_literal("long:1:101"));
    send_key(Key::Return, 0);
    app_run_until_idle(&app);
    CHECK(active_file_is("long.txt") && caret_is_at(200));
    open_popup();
    type_text(string_literal(":1:10001"));
    send_key(Key::Return, 0);
    app_run_until_idle(&app);
    CHECK(caret_is_at(10000) && status_has_item("line 1, byte 10001"));
    open_popup();
    type_text(string_literal(":1:99999"));
    send_key(Key::Return, 0);
    app_run_until_idle(&app);
    CHECK(caret_is_at(long_size));
    open_popup();
    type_text(string_literal(":2:3"));
    send_key(Key::Return, 0);
    app_run_until_idle(&app);
    CHECK(caret_is_at(long_size + 3));

    // The tab strip is full: Return opens nothing, says why, and the popup stays open; a row
    // whose file has a tab shows that tab.
    while (app.projects[app.active_project_index].tab_count < PROJECT_TAB_LIMIT) {
        CHECK(tab_open_untitled(&app, app.active_project_index) != INVALID_INDEX);
    }
    app_run_until_idle(&app);
    CHECK(test_file_write(join(root, "one_more.txt"), string_literal("more\n")));
    platform_test_add_watch_change(app.projects[app.active_project_index].watch_id, {}, false);
    PlatformEvent events[64];
    uint32_t event_count = platform_wait_events(events, 64, 0.0);
    app_run_frame(&app, events, event_count);
    app_run_until_idle(&app);
    open_popup();
    type_text(string_literal("one_more"));
    CHECK(popup()->row_count == 1);
    uint32_t active_tab_index = app_active_tab(&app);
    send_key(Key::Return, 0);
    app_run_until_idle(&app);
    CHECK(popup()->is_open && app.focus == Focus::QuickOpen && status_line_message(&app).size > 0);
    CHECK(app_active_tab(&app) == active_tab_index && app.projects[app.active_project_index].tab_count == PROJECT_TAB_LIMIT);
    type_text(string_literal("lines:9"));
    send_key(Key::Return, 0);
    app_run_until_idle(&app);
    CHECK(!popup()->is_open && active_file_is("lines.txt") && status_has_item("line 9, column 1"));
    app_end();
}

// Return on the row of a very large file, with a place far down in it: the frame of the Return
// does not wait for the file, and the caret is at the place once the document has loaded.
static void test_open_large_file_at_place() {
    constexpr uint64_t LINE_SIZE = 64;
    constexpr uint64_t BLOCK_LINE_COUNT = 16384;
    String root = join(files.directory, "large-file");
    CHECK(mkdir(test_c_string(root), 0755) == 0);
    bool has_room = test_volume_free_size(root) > (8ull << 30);
    uint64_t file_size = test_is_measuring() && has_room ? 1ull << 30 : 64ull << 20;
    uint8_t *block = arena_allocate(&tree_arena, LINE_SIZE * BLOCK_LINE_COUNT, 1);
    ASSERT(block != nullptr);
    for (uint64_t line = 0; line < BLOCK_LINE_COUNT; line += 1) {
        memcpy(block + line * LINE_SIZE, "a line of a file that is far too large to be read in one frame\n\n", LINE_SIZE);
        block[line * LINE_SIZE + LINE_SIZE - 2] = '.';
    }
    String path = join(root, "large.txt");
    int32_t descriptor = open(test_c_string(path), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    CHECK(descriptor >= 0);
    for (uint64_t offset = 0; offset < file_size; offset += LINE_SIZE * BLOCK_LINE_COUNT) {
        CHECK(write(descriptor, block, LINE_SIZE * BLOCK_LINE_COUNT) == (ssize_t)(LINE_SIZE * BLOCK_LINE_COUNT));
    }
    close(descriptor);
    CHECK(test_file_write(join(root, "small.txt"), string_literal("small\n")));
    app_begin(1800, 1200, 2.0f, &root, 1);

    uint64_t line = file_size / LINE_SIZE - 1000;
    char typed[64];
    snprintf(typed, sizeof(typed), "large:%llu:7", (unsigned long long)line);
    open_popup();
    type_text(string_from_c_string(typed));
    CHECK(popup()->row_count == 1 && popup()->has_line && popup()->line == line && popup()->column == 7);
    uint64_t start = time_now_nanoseconds();
    uint64_t thread_start = thread_time_nanoseconds();
    send_key(Key::Return, 0);
    double frame_milliseconds = (double)(thread_time_nanoseconds() - thread_start) / 1e6;
    CHECK(!popup()->is_open && app.focus == Focus::EditorArea && active_file_is("large.txt") && message_is(""));
    app_run_until_idle(&app);
    double loaded_seconds = test_seconds_since(start);
    char item[64];
    snprintf(item, sizeof(item), "line %llu, column 7", (unsigned long long)line);
    uint32_t tab_index = app_active_tab(&app);
    CHECK(active_file_is("large.txt") && caret_is_at((line - 1) * LINE_SIZE + 6) && status_has_item(item));
    const View *view = &app.tabs[tab_index].view;
    uint64_t caret_offset = view->selections.items[0].caret_offset;
    CHECK(view->scroll.top_offset <= caret_offset && caret_offset - view->scroll.top_offset < 100 * LINE_SIZE);
    CHECK(app.editing.is_main_caret_shown);
    if (test_is_measuring()) {
        CHECK(frame_milliseconds < 20.0);
        printf("Return on a file of %.0f MB with a place %llu lines down: the frame of the Return took %.2f ms of "
               "processor time, the caret was at the place %.2f s later\n",
               test_megabytes(file_size), (unsigned long long)line, frame_milliseconds, loaded_seconds);
    }
    app_end();
}

// The search jobs that exist in any state.
static uint32_t search_job_count() {
    uint32_t count = 0;
    pthread_mutex_lock(&app.jobs.queue.mutex);
    for (uint32_t index = 0; index < JOB_LIMIT; index += 1) {
        bool is_used = app.jobs.queue.states[index] != JobState::Free;
        count += is_used && app.jobs.items[index].kind == (uint8_t)QuickOpenJobKind::Search ? 1 : 0;
    }
    pthread_mutex_unlock(&app.jobs.queue.mutex);
    return count;
}

// The holders of indexes that are not side panels: the projects and the search jobs.
static uint32_t index_holder_count() {
    const ProjectFileIndexPool *pool = &app.project_file_indexes;
    uint32_t count = 0;
    for (uint32_t index = 0; index < PROJECT_FILE_INDEX_LIMIT; index += 1) {
        count += pool->holder_counts[index] - side_panel_index_hold_count(&app, &pool->items[index]);
    }
    return count;
}

// An index of `file_count` files of a source project, 50 in a directory, made in place: the trees
// here are too large for a list of paths.
static void install_large_index(uint32_t file_count, uint32_t salt) {
    MadeIndex made;
    uint32_t directory_count = file_count / 50 + 1;
    made_index_begin(&made, file_count + 2 * directory_count + 1,
                     (uint64_t)file_count * 32 + (uint64_t)directory_count * 32);
    uint8_t name[64];
    uint32_t source_index = PROJECT_FILE_ROOT_INDEX;
    for (uint32_t index = 0; index < file_count; index += 1) {
        if (index % 50 == 0) {
            uint32_t directory = index / 50;
            String directory_name = numbered_name(name, MODULES[directory % 10], directory / 10, 5, "");
            uint32_t module_index =
                made_index_add(&made, PROJECT_FILE_ROOT_INDEX, directory_name, ProjectFileKind::Directory);
            source_index = made_index_add(&made, module_index, string_literal("src"), ProjectFileKind::Directory);
        }
        String file_name = numbered_name(name, PARTS[(index * 7 + salt) % 14], index, 7, EXTENSIONS[(index + salt) % 4]);
        made_index_add(&made, source_index, file_name, ProjectFileKind::File);
    }
    made_index_install(&made);
}

struct JobCounts {
    uint32_t started_count;
    uint32_t taken_count;
    uint32_t shown_count;        // searches whose rows the popup took
    uint32_t job_count_limit;
    uint32_t holder_count_limit;
};

// A key press that changes the pattern in each of a thousand frames, while the search for the
// pattern before may still run: one search job at most exists at any time and the index is lent
// to that one only; every search that was started is taken; the rows are never those of a pattern
// the field did not hold when they came, and at the end they are those of the last pattern.
static void test_key_in_every_frame() {
    uint32_t file_count = test_is_measuring() ? 200000 : 20000;
    begin_made_project("every-frame", 1800, 1200, 2.0f);
    install_large_index(file_count, 0);
    open_popup();
    CHECK(index_holder_count() == 1 && search_job_count() == 0);
    const char *const typed = "e_s.cpplayout";
    uint32_t typed_size = (uint32_t)strlen(typed);
    JobCounts counts = {};
    uint8_t rows_pattern[QUICK_OPEN_PATTERN_SIZE_LIMIT];
    uint32_t rows_pattern_size = 0;
    uint64_t start = time_now_nanoseconds();
    for (uint32_t frame = 0; frame < 1000; frame += 1) {
        // Thirteen bytes are typed and removed again, over and over.
        uint32_t step = frame % (2 * typed_size);
        bool had_job = popup()->has_job;
        if (step < typed_size) {
            send_text({(const uint8_t *)typed + step, 1});
        } else {
            send_key(Key::Backspace, 0);
        }
        uint32_t job_count = search_job_count();
        counts.job_count_limit = maximum(counts.job_count_limit, job_count);
        counts.holder_count_limit = maximum(counts.holder_count_limit, index_holder_count());
        CHECK(job_count == (popup()->has_job ? 1u : 0u) && index_holder_count() == 1 + job_count);
        // The key of this frame asked every search that ran before it to stop: one that is not
        // asked was started by this frame, behind the one that it took.
        bool is_started = popup()->has_job && !job_control_is_cancel_requested(&app.jobs.items[popup()->job_index].control);
        counts.started_count += is_started ? 1 : 0;
        counts.taken_count += had_job && (is_started || !popup()->has_job) ? 1 : 0;
        if (popup()->row_offset_count != rows_pattern_size ||
            memcmp(popup()->row_pattern, rows_pattern, rows_pattern_size) != 0) {
            counts.shown_count += 1;
            rows_pattern_size = popup()->row_offset_count;
            memcpy(rows_pattern, popup()->row_pattern, rows_pattern_size);
            CHECK(string_equals({rows_pattern, rows_pattern_size}, {popup()->pattern, popup()->pattern_size}));
        }
        // A machine that is faster than the search would see nothing of all this.
        if (frame % 8 == 7) usleep(200);
    }
    double milliseconds = (double)(time_now_nanoseconds() - start) / 1e6;
    bool had_job = popup()->has_job;
    app_run_until_idle(&app);
    counts.taken_count += had_job ? 1 : 0;
    if (test_is_measuring()) {
        printf("a key press in each of 1000 frames over %u files, %.0f ms: %u searches started and %u taken, of which the "
               "popup showed %u; at most %u search job and %u holders of the index\n",
               file_count, milliseconds, counts.started_count, counts.taken_count, counts.shown_count,
               counts.job_count_limit, counts.holder_count_limit);
    }
    CHECK(counts.started_count > 10 && counts.taken_count == counts.started_count && counts.job_count_limit == 1);
    CHECK(counts.holder_count_limit == 2 && search_job_count() == 0 && index_holder_count() == 1 && !popup()->has_job);
    // A thousand frames are 38 rounds of 26 and 12 letters more: "e_s.cpplayou".
    CHECK(string_equals({popup()->pattern, popup()->pattern_size}, string_literal("e_s.cpplayou")));
    CHECK(popup()->are_rows_matches &&
          string_equals({popup()->row_pattern, popup()->row_offset_count}, string_literal("e_s.cpplayou")));
    CHECK(popup()->note == QuickOpenNote::Count && popup()->file_count == file_count);
    app_end();
}

// Waits, without a frame, until the search job of the popup has finished on its worker thread.
static void wait_for_search_job() {
    CHECK(popup()->has_job);
    uint64_t start = time_now_nanoseconds();
    bool is_finished = false;
    while (!is_finished && time_now_nanoseconds() - start < 120000000000ull) {
        pthread_mutex_lock(&app.jobs.queue.mutex);
        is_finished = app.jobs.queue.states[popup()->job_index] == JobState::Finished;
        pthread_mutex_unlock(&app.jobs.queue.mutex);
        if (!is_finished) usleep(200);
    }
    CHECK(is_finished);
}

// Text that arrives in the frame in which the search for the text before it is taken: the rows
// are not replaced by those of the text before, and a Return that waited for them opens nothing,
// as when the text had arrived a frame earlier.
static void test_text_in_the_frame_of_a_result() {
    begin_made_project("result-frame", 1800, 1200, 2.0f);
    install_large_index(20000, 0);
    open_popup();
    type_text(string_literal("view"));
    CHECK(popup()->row_count == QUICK_OPEN_MATCH_LIMIT && string_equals({popup()->row_pattern, 4}, string_literal("view")));
    send_text(string_literal("s"));
    wait_for_search_job();
    send_text(string_literal("."));
    CHECK(popup()->pattern_size == 6 && popup()->row_offset_count == 4 && popup()->note == QuickOpenNote::Searching);
    app_run_until_idle(&app);
    CHECK(popup()->row_offset_count == 6 && string_equals({popup()->row_pattern, 6}, string_literal("views.")));

    // Return waits for the rows of "views.m"; a letter more arrives in the frame that takes them.
    PlatformEvent events[2] = {};
    events[0].kind = PlatformEventKind::TextInput;
    events[0].text = string_literal("m");
    events[1] = key_event(Key::Return, 0);
    app_run_frame(&app, events, 2);
    CHECK(popup()->is_open && popup()->is_choice_waiting && popup()->pattern_size == 7);
    wait_for_search_job();
    // The files of this index are not on disk: an attempt to open one would leave a message.
    uint32_t message_sequence = app.status_line.message_sequence;
    send_text(string_literal("m"));
    CHECK(popup()->is_open && !popup()->is_choice_waiting && popup()->pattern_size == 8);
    CHECK(app.status_line.message_sequence == message_sequence);
    app_run_until_idle(&app);
    CHECK(app.status_line.message_sequence == message_sequence);
    CHECK(popup()->is_open && active_document() == INVALID_INDEX && app.focus == Focus::QuickOpen &&
          string_equals({popup()->row_pattern, popup()->row_offset_count}, string_literal("views.mm")));
    send_key(Key::Escape, 0);
    app_run_until_idle(&app);
    app_end();
}

// A thousand rounds, each with a new index while the popup shows the rows of a pattern, and in
// turns: the popup closed while its search runs, the pattern changed, the project left alone.
// Every index that was replaced is given back: the pool holds as many as before, and the rows at
// the end are those of the last index.
static void test_index_in_every_round() {
    uint32_t file_count = test_is_measuring() ? 20000 : 4000;
    begin_made_project("every-round", 1800, 1200, 2.0f);
    install_large_index(file_count, 0);
    open_popup();
    type_text(string_literal("view"));
    CHECK(popup()->row_count == QUICK_OPEN_MATCH_LIMIT && index_holder_count() == 1 && pool_holder_count() >= 1);
    uint32_t used_index_limit = 0;
    uint32_t holder_count_limit = 0;
    uint32_t round_count = 1000;
    uint64_t generation = files_index()->generation;
    for (uint32_t round = 0; round < round_count; round += 1) {
        // The side panel holds the index its rows came from: it is given the frames to let go.
        for (uint32_t frame = 0; frame < 64 && side_panel_is_deriving(&app, app.active_project_index); frame += 1) {
            app_run_frame(&app, nullptr, 0);
        }
        install_large_index(file_count + round % 7, round);
        CHECK(files_index()->generation > generation);
        generation = files_index()->generation;
        app_run_frame(&app, nullptr, 0);
        if (round % 4 == 1) {
            send_key(Key::Escape, 0);
            send_key(Key::P, MODIFIER_COMMAND);
            send_text(string_literal("view"));
        } else if (round % 4 == 2) {
            send_text(string_literal("s"));
            send_key(Key::Backspace, 0);
        }
        app_run_frame(&app, nullptr, 0);
        uint32_t used_index_count = 0;
        for (uint32_t index = 0; index < PROJECT_FILE_INDEX_LIMIT; index += 1) {
            used_index_count += app.project_file_indexes.holder_counts[index] > 0 ? 1 : 0;
        }
        used_index_limit = maximum(used_index_limit, used_index_count);
        holder_count_limit = maximum(holder_count_limit, index_holder_count());
        CHECK(search_job_count() <= 1 && index_holder_count() <= 2 && popup()->is_open);
    }
    app_run_until_idle(&app);
    uint32_t used_index_count = 0;
    for (uint32_t index = 0; index < PROJECT_FILE_INDEX_LIMIT; index += 1) {
        used_index_count += app.project_file_indexes.holder_counts[index] > 0 ? 1 : 0;
    }
    if (test_is_measuring()) {
        printf("%u indexes of %u files, one a round, while the popup searches them: at most %u indexes in use at once and "
               "%u holders beside the side panel; %u in use at the end\n",
               round_count, file_count, used_index_limit, holder_count_limit, used_index_count);
    }
    CHECK(used_index_count == 1 && index_holder_count() == 1 && search_job_count() == 0 && !popup()->has_job);
    CHECK(popup()->searched_index_generation == generation && popup()->file_count == file_count + (round_count - 1) % 7);
    CHECK(popup()->row_count == QUICK_OPEN_MATCH_LIMIT && popup()->note == QuickOpenNote::Count);
    // The application ends while a search runs.
    send_text(string_literal("s"));
    app_end();
}

// A user who types ten letters a second into the popup of a large project: how long after each key
// press the rows of the pattern stand there, and what the popup shows meanwhile.
static void test_typing_measured() {
    if (!test_is_measuring()) return;
    const uint32_t file_counts[] = {100000, 1000000};
    // A word whose first letter few names hold, and one whose first letter most hold.
    const char *const words[] = {"quickopen.cpp", "eview.h"};
    PlatformEvent events[64];
    for (uint32_t round = 0; round < 4; round += 1) {
        uint32_t file_count = file_counts[round / 2];
        const char *typed = words[round % 2];
        uint32_t typed_size = (uint32_t)strlen(typed);
        begin_made_project(round == 0   ? "typing-0"
                           : round == 1 ? "typing-1"
                           : round == 2 ? "typing-2"
                                        : "typing-3",
                           2880, 1800, 2.0f);
        install_large_index(file_count, 0);
        open_popup();
        double longest_milliseconds = 0.0;
        double shortest_milliseconds = 1e9;
        uint32_t late_count = 0;
        uint32_t stale_row_frame_count = 0;
        double longest_frame_milliseconds = 0.0;
        for (uint32_t letter = 0; letter < typed_size; letter += 1) {
            uint64_t start = time_now_nanoseconds();
            uint64_t thread_start = thread_time_nanoseconds();
            send_text({(const uint8_t *)typed + letter, 1});
            longest_frame_milliseconds =
                maximum(longest_frame_milliseconds, (double)(thread_time_nanoseconds() - thread_start) / 1e6);
            String pattern = {(const uint8_t *)typed, letter + 1};
            // As the main loop runs: a frame whenever the platform has something, until the next letter is due.
            bool has_rows = false;
            while (time_now_nanoseconds() - start < 100000000ull) {
                uint32_t event_count = platform_wait_events(events, 64, 0.001);
                uint64_t frame_start = thread_time_nanoseconds();
                app_run_frame(&app, events, event_count);
                longest_frame_milliseconds =
                    maximum(longest_frame_milliseconds, (double)(thread_time_nanoseconds() - frame_start) / 1e6);
                bool are_current = popup()->note == QuickOpenNote::Count &&
                                   string_equals({popup()->row_pattern, popup()->row_offset_count}, pattern);
                // Rows that stand there are those of the pattern or, under "searching", those that
                // stood there before: of a start of the pattern, never of anything else.
                String row_pattern = {popup()->row_pattern, popup()->row_offset_count};
                CHECK(are_current ||
                      (popup()->note == QuickOpenNote::Searching && string_starts_with(pattern, row_pattern)));
                stale_row_frame_count += !are_current && popup()->row_count > 0 ? 1 : 0;
                if (are_current && !has_rows) {
                    has_rows = true;
                    double milliseconds = (double)(time_now_nanoseconds() - start) / 1e6;
                    longest_milliseconds = maximum(longest_milliseconds, milliseconds);
                    shortest_milliseconds = minimum(shortest_milliseconds, milliseconds);
                }
            }
            late_count += has_rows ? 0 : 1;
        }
        uint64_t start = time_now_nanoseconds();
        app_run_until_idle(&app);
        double last_milliseconds = (double)(time_now_nanoseconds() - start) / 1e6;
        printf(
            "%u files, \"%s\" typed at ten letters a second: the rows of the pattern stood there %.1f to %.1f ms after the "
            "key press; for %u of %u letters they did not come before the next letter (the rows of an earlier pattern "
            "stood there in %u frames), and %.1f ms after the last; the longest frame took %.2f ms of processor time\n",
            file_count, typed, shortest_milliseconds, longest_milliseconds, late_count, typed_size, stale_row_frame_count,
            last_milliseconds, longest_frame_milliseconds);
        CHECK(popup()->note == QuickOpenNote::Count &&
              string_equals({popup()->row_pattern, popup()->row_offset_count}, string_from_c_string(typed)));
        app_end();
    }
}

int main() {
    app_tests_begin();
    test_git_environment_set(files.user_directory);
    tree_arena = arena_create(256ull << 20);
    test_rows_drawn();
    test_rows_of_trees_on_disk();
    test_keys_in_every_state();
    test_job_table_full();
    test_two_popups();
    test_text_input_rectangle();
    test_field_input();
    test_place_forms();
    test_open_at_place();
    test_open_large_file_at_place();
    test_text_in_the_frame_of_a_result();
    test_key_in_every_frame();
    test_index_in_every_round();
    test_typing_measured();
    arena_destroy(&tree_arena);
    test_files_end(&files);
    return test_finish("app_quick_open_popup");
}
