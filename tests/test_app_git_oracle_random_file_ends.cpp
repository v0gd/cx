#include "test_app_git_oracle.h"

// The end of a file in random pairs of a base version and a document, as the file is loaded and
// while the document is edited without being saved: typing and removing at the end, a final newline
// more and less, undo and redo, two carets, a paste that ends without a newline, the whole text
// removed, a save and a file that changed on disk. After every step the hunks of the tab turn the
// base into the document line for line as git counts lines (diff/diff.h), compared with their
// newlines, and the status line shows the sums of those hunks; once the comparison is computed, the
// added and removed lines are those of `git diff --no-index --numstat` for the two texts.

constexpr uint32_t FILE_COUNT = 24;
constexpr uint32_t ROUND_COUNT = 10;
constexpr uint32_t STEP_COUNT = 10;
constexpr uint32_t LINE_CAPACITY = 256;

static uint64_t seed;
static uint64_t compared_count;
static uint64_t mixed_terminator_count;

struct TextLines {
    String lines[LINE_CAPACITY];   // each with its newline; the last one may lack it
    uint32_t count;
};

static void text_lines_split(String text, TextLines *lines) {
    lines->count = 0;
    uint64_t start_offset = 0;
    for (uint64_t offset = 0; offset < text.size; offset += 1) {
        if (text.data[offset] != '\n') continue;
        ASSERT(lines->count < LINE_CAPACITY);
        lines->lines[lines->count] = string_slice(text, start_offset, offset + 1);
        lines->count += 1;
        start_offset = offset + 1;
    }
    if (start_offset < text.size) {
        ASSERT(lines->count < LINE_CAPACITY);
        lines->lines[lines->count] = string_slice(text, start_offset, text.size);
        lines->count += 1;
    }
}

// Whether every newline of the two texts has a carriage return in front of it, or none has: only
// then does the tab, which compares lines without their line terminators (text/line_hash.h),
// compare what git compares.
static bool terminators_are_uniform(String base_text, String document_text) {
    uint32_t counts[2] = {};
    String texts[2] = {base_text, document_text};
    for (uint32_t side = 0; side < 2; side += 1) {
        for (uint64_t offset = 0; offset < texts[side].size; offset += 1) {
            if (texts[side].data[offset] != '\n') continue;
            counts[offset > 0 && texts[side].data[offset - 1] == '\r' ? 1 : 0] += 1;
        }
    }
    return counts[0] == 0 || counts[1] == 0;
}

static TextLines base_lines;
static TextLines document_lines;

// True when the hunks are ascending, apart by at least one line, inside the lines of the two
// texts, and every line outside them is the same bytes in both texts.
static bool hunks_describe_texts(const DiffHunk *hunks, uint64_t hunk_count, String base_text, String document_text) {
    text_lines_split(base_text, &base_lines);
    text_lines_split(document_text, &document_lines);
    uint64_t base_line = 0;
    uint64_t document_line = 0;
    for (uint64_t index = 0; index <= hunk_count; index += 1) {
        uint64_t base_end_line = index < hunk_count ? hunks[index].base_first_line : base_lines.count;
        uint64_t document_end_line = index < hunk_count ? hunks[index].document_first_line : document_lines.count;
        if (base_end_line < base_line || document_end_line < document_line) return false;
        if (base_end_line > base_lines.count || document_end_line > document_lines.count) return false;
        if (base_end_line - base_line != document_end_line - document_line) return false;
        if (index > 0 && index < hunk_count && base_end_line == base_line) return false;
        for (uint64_t line = 0; line < base_end_line - base_line; line += 1) {
            if (!string_equals(base_lines.lines[base_line + line], document_lines.lines[document_line + line])) return false;
        }
        if (index == hunk_count) break;
        if (hunks[index].base_line_count + hunks[index].document_line_count == 0) return false;
        if (hunks[index].base_line_count > base_lines.count - base_end_line) return false;
        if (hunks[index].document_line_count > document_lines.count - document_end_line) return false;
        base_line = base_end_line + hunks[index].base_line_count;
        document_line = document_end_line + hunks[index].document_line_count;
    }
    return true;
}

static void print_escaped(const char *label, String text) {
    fprintf(stderr, "%s\"", label);
    for (uint64_t offset = 0; offset < text.size; offset += 1) {
        uint8_t byte = text.data[offset];
        if (byte == '\n') {
            fprintf(stderr, "\\n");
        } else if (byte == '\r') {
            fprintf(stderr, "\\r");
        } else {
            fprintf(stderr, "%c", byte);
        }
    }
    fprintf(stderr, "\"");
}

static void print_state(const char *place, uint32_t tab_index, String base_text, String document_text) {
    const DocumentDiff *diff = &app.tabs[tab_index].diff;
    fprintf(stderr, "%s: ", place);
    print_escaped("base ", base_text);
    print_escaped(", document ", document_text);
    fprintf(stderr, "\n  hunks%s:", diff->has_hunks ? "" : " (none to show)");
    for (uint64_t index = 0; index < diff->hunks.count; index += 1) {
        const DiffHunk *hunk = &diff->hunks.items[index];
        fprintf(stderr, " {%llu,%llu,%llu,%llu}", (unsigned long long)hunk->base_first_line,
                (unsigned long long)hunk->base_line_count, (unsigned long long)hunk->document_first_line,
                (unsigned long long)hunk->document_line_count);
    }
    fprintf(stderr, "\n");
}

// The hunks of the tab describe the two texts, and the status line shows their sums. Sets the lines
// the hunks add and remove.
static bool tab_tells_one_story(uint32_t tab_index, String base_text, String document_text, const char *place,
                                uint64_t *added_count, uint64_t *removed_count) {
    const DocumentDiff *diff = &app.tabs[tab_index].diff;
    app.is_draw_needed = true;
    app_run_frame(&app, nullptr, 0);
    bool is_described =
        diff->has_hunks && hunks_describe_texts(diff->hunks.items, diff->hunks.count, base_text, document_text);
    ProjectGitLineCounts expected = {};
    *added_count = 0;
    *removed_count = 0;
    for (uint64_t index = 0; index < diff->hunks.count; index += 1) {
        const DiffHunk *hunk = &diff->hunks.items[index];
        uint64_t modified_count = minimum(hunk->base_line_count, hunk->document_line_count);
        expected.modified_count += modified_count;
        expected.added_count += hunk->document_line_count - modified_count;
        expected.removed_count += hunk->base_line_count - modified_count;
        *added_count += hunk->document_line_count;
        *removed_count += hunk->base_line_count;
    }
    ProjectGitLineCounts shown = {};
    bool are_counts_shown = status_line_counts(&shown) && memcmp(&shown, &expected, sizeof(shown)) == 0;
    if (!is_described || !are_counts_shown) {
        print_state(place, tab_index, base_text, document_text);
        fprintf(stderr, "  shown +%llu ~%llu -%llu, of the hunks +%llu ~%llu -%llu\n", (unsigned long long)shown.added_count,
                (unsigned long long)shown.modified_count, (unsigned long long)shown.removed_count,
                (unsigned long long)expected.added_count, (unsigned long long)expected.modified_count,
                (unsigned long long)expected.removed_count);
    }
    return is_described && are_counts_shown;
}

static const char *const LINE_CONTENTS[] = {"a", "b", "c", "", " ", "a", "dd"};

// Up to four lines; with `terminator` between them and, when `has_final_newline`, behind the last.
static String random_text(const char *terminator, bool has_final_newline) {
    StringBuilder text = string_builder_create(64, &git_arena);
    uint32_t line_count = (uint32_t)(random_next(&seed) % 5);
    for (uint32_t line = 0; line < line_count; line += 1) {
        string_builder_append(&text, string_from_c_string(LINE_CONTENTS[random_next(&seed) % 7]));
        if (line + 1 < line_count || has_final_newline) string_builder_append(&text, string_from_c_string(terminator));
    }
    return string_builder_string(&text);
}

// A text near `base_text`: the same, or with another end.
static String random_text_near(String base_text, const char *terminator) {
    StringBuilder text = string_builder_create(96, &git_arena);
    uint64_t choice = random_next(&seed) % 8;
    uint64_t kept_size = base_text.size;
    if (choice == 1 && kept_size > 0) kept_size -= 1;
    if (choice == 2) kept_size = random_next(&seed) % (base_text.size + 1);
    string_builder_append(&text, string_slice(base_text, 0, kept_size));
    if (choice == 3) string_builder_append(&text, string_from_c_string(terminator));
    if (choice == 4) string_builder_append(&text, string_literal("x"));
    if (choice == 5) {
        string_builder_append(&text, string_literal("x"));
        string_builder_append(&text, string_from_c_string(terminator));
    }
    if (choice >= 6) return random_text(terminator, random_next(&seed) % 2 == 0);
    return string_builder_string(&text);
}

static const char *const STEPS[] = {
    "key Command+Down\ntext x",
    "key Command+Down\nkey Return",
    "key Command+Down\nkey Backspace",
    "key Command+Z",
    "key Shift+Command+Z",
    "key Command+Down\nkey Option+Command+Up\ntext y\nkey Escape",
    "key Command+Down\nkey Option+Command+Up\nkey Backspace\nkey Escape",
    "key Command+Down\nkey Command+V",
    "key Command+A\nkey Command+V",
    "key Command+A\nkey Backspace",
    "key Command+Down\nkey Shift+Up\nkey Backspace",
    "key Command+Up\nkey Return",
    "key Command+Down\nkey Left\nkey Delete",
    "key Command+Down\ntext  ",
};
constexpr uint32_t STEP_KIND_COUNT = sizeof(STEPS) / sizeof(STEPS[0]);
// Two more kinds: STEP_KIND_COUNT is a save, and the one behind it a save with a file that changes
// on disk afterwards.
constexpr uint32_t STEP_RELOAD = STEP_KIND_COUNT + 1;

struct NumstatLine {
    bool is_listed;
    uint64_t added_count;
    uint64_t removed_count;
};

// What `git diff --no-index --numstat` says of the files "f<index>" of the directories "base" and
// "document" below `sides`; a file that is equal on both sides is not listed.
static void git_numstat(String sides, NumstatLine *lines) {
    for (uint32_t index = 0; index < FILE_COUNT; index += 1) lines[index] = {};
    String output = git_bytes(sides, "git diff --no-index --no-renames --text --numstat base document || true", 1 << 20);
    for (uint64_t offset = 0; offset < output.size;) {
        uint64_t end_offset = string_find_byte(output, '\n', offset);
        if (end_offset == INVALID_OFFSET) end_offset = output.size;
        String line = string_slice(output, offset, end_offset);
        offset = end_offset + 1;
        uint64_t first_tab = string_find_byte(line, '\t', 0);
        uint64_t second_tab = first_tab == INVALID_OFFSET ? INVALID_OFFSET : string_find_byte(line, '\t', first_tab + 1);
        uint64_t name_offset = line.size;
        while (name_offset > 0 && line.data[name_offset - 1] >= '0' && line.data[name_offset - 1] <= '9') name_offset -= 1;
        uint64_t file_index = 0;
        NumstatLine parsed = {true, 0, 0};
        bool is_parsed =
            second_tab != INVALID_OFFSET && string_parse_uint64(string_slice(line, 0, first_tab), &parsed.added_count) &&
            string_parse_uint64(string_slice(line, first_tab + 1, second_tab), &parsed.removed_count) &&
            string_parse_uint64(string_slice(line, name_offset, line.size), &file_index) && file_index < FILE_COUNT;
        CHECK(is_parsed);
        if (is_parsed) lines[file_index] = parsed;
    }
}

static void test_random_file_ends(uint32_t round, const char *terminator) {
    char name[64];
    snprintf(name, sizeof(name), "ends-%u", round);
    String directory = repository_create(name, "");
    git(directory, "git config core.autocrlf false");
    snprintf(name, sizeof(name), "sides-%u", round);
    String sides = test_path(&files, name);
    git(files.directory, "mkdir -p '%s/base' '%s/document'", name, name);
    String base_directory = path_join(sides, string_literal("base"), &git_arena);
    String document_directory = path_join(sides, string_literal("document"), &git_arena);

    static String base_texts[FILE_COUNT];
    static bool is_tracked[FILE_COUNT];
    static uint32_t tab_indices[FILE_COUNT];
    static String paths[FILE_COUNT];
    static uint64_t added_counts[FILE_COUNT];
    static uint64_t removed_counts[FILE_COUNT];
    static bool is_compared[FILE_COUNT];
    static NumstatLine numstat[FILE_COUNT];
    for (uint32_t index = 0; index < FILE_COUNT; index += 1) {
        snprintf(name, sizeof(name), "f%u", index);
        // Every eighth file is not in the base: every line of it is added.
        is_tracked[index] = index % 8 != 7;
        base_texts[index] = is_tracked[index] ? random_text(terminator, random_next(&seed) % 2 == 0) : String{};
        paths[index] = path_in(directory, name);
        if (is_tracked[index]) CHECK(test_file_write(paths[index], base_texts[index]));
        CHECK(test_file_write(path_join(base_directory, string_from_c_string(name), &git_arena), base_texts[index]));
    }
    commit_all(directory, "first");
    for (uint32_t index = 0; index < FILE_COUNT; index += 1) {
        CHECK(test_file_write(paths[index], random_text_near(base_texts[index], terminator)));
    }

    app_begin(1200, 500, 1.0f, &directory, 1);
    CHECK(platform_write_clipboard_text(string_literal("p\nq")) == ClipboardResult::Ok);
    app_run_until_idle(&app);
    for (uint32_t step = 0; step <= STEP_COUNT; step += 1) {
        for (uint32_t index = 0; index < FILE_COUNT; index += 1) {
            char place[96];
            uint32_t kind = step == 0 ? 0 : (uint32_t)(random_next(&seed) % (STEP_KIND_COUNT + 2));
            snprintf(place, sizeof(place), "round %u, f%u, step %u (kind %u)", round, index, step, kind);
            open_path(paths[index]);
            tab_indices[index] = tab_of(paths[index]);
            uint32_t tab_index = tab_indices[index];
            CHECK(tab_index != INVALID_INDEX && app_active_tab(&app) == tab_index);
            if (tab_index == INVALID_INDEX) continue;
            const Document *document = &app.documents[app.tabs[tab_index].document_index].document;
            uint64_t used_size = git_arena.used_size;
            if (step > 0 && kind < STEP_KIND_COUNT) {
                CHECK(run(STEPS[kind]));
                // Right after the step the hunks have only followed the edit.
                String followed_text = document_bytes(document, &git_arena);
                if (terminators_are_uniform(base_texts[index], followed_text)) {
                    uint64_t added_count = 0;
                    uint64_t removed_count = 0;
                    CHECK(tab_tells_one_story(tab_index, base_texts[index], followed_text, place, &added_count,
                                              &removed_count));
                }
            } else if (step > 0) {
                CHECK(run("key Command+S\nwait") && !app.question.is_open);
                if (kind == STEP_RELOAD) {
                    CHECK(test_file_write(paths[index], random_text_near(base_texts[index], terminator)));
                    app_report_change(paths[index]);
                }
            }
            CHECK(run("wait") && !app.question.is_open);
            String document_text = document_bytes(document, &git_arena);
            snprintf(name, sizeof(name), "f%u", index);
            CHECK(test_file_write(path_join(document_directory, string_from_c_string(name), &git_arena), document_text));
            is_compared[index] = terminators_are_uniform(base_texts[index], document_text);
            if (is_compared[index]) {
                CHECK(tab_tells_one_story(tab_index, base_texts[index], document_text, place, &added_counts[index],
                                          &removed_counts[index]));
            } else {
                mixed_terminator_count += 1;
            }
            arena_rewind(&git_arena, used_size);
        }
        git_numstat(sides, numstat);
        for (uint32_t index = 0; index < FILE_COUNT; index += 1) {
            if (!is_compared[index]) continue;
            compared_count += 1;
            bool is_equal =
                numstat[index].added_count == added_counts[index] && numstat[index].removed_count == removed_counts[index];
            CHECK(is_equal);
            if (!is_equal) {
                uint64_t used_size = git_arena.used_size;
                const Document *document = &app.documents[app.tabs[tab_indices[index]].document_index].document;
                char place[96];
                snprintf(place, sizeof(place), "round %u, f%u, step %u", round, index, step);
                print_state(place, tab_indices[index], base_texts[index], document_bytes(document, &git_arena));
                fprintf(stderr, "  git counts %llu added and %llu removed lines, the hunks %llu and %llu\n",
                        (unsigned long long)numstat[index].added_count, (unsigned long long)numstat[index].removed_count,
                        (unsigned long long)added_counts[index], (unsigned long long)removed_counts[index]);
                arena_rewind(&git_arena, used_size);
            }
        }
    }
    app_end();
    snprintf(name, sizeof(name), "random_file_ends %u", round);
    end_test(name);
}

int32_t main() {
    project_git_tests_begin();
    seed = 0x66696C65656E6473ull;
    for (uint32_t round = 0; round < ROUND_COUNT; round += 1) test_random_file_ends(round, round % 4 == 3 ? "\r\n" : "\n");
    printf("%llu states compared with git, %llu left out for mixed line terminators\n", (unsigned long long)compared_count,
           (unsigned long long)mixed_terminator_count);
    CHECK(compared_count > 8 * mixed_terminator_count);
    project_git_tests_end();
    return test_finish("app_git_oracle_random_file_ends");
}
