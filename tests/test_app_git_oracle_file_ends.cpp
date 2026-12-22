#include "test_app_file_ends.h"
#include "test_app_git_oracle.h"

// The end of a file: the hunks of a tab and the counts of the status line are those of `git diff`,
// whatever the base and the document end with (diff/diff.h), for a file as it is loaded and for a
// document as it is edited at its end.

constexpr uint32_t FILE_END_HUNK_CAPACITY = 16;

static void print_text(const char *label, String text) {
    fprintf(stderr, "%s\"", label);
    for (uint64_t offset = 0; offset < text.size; offset += 1) {
        uint8_t byte = text.data[offset];
        if (byte == '\n' || byte == '\r') {
            fprintf(stderr, byte == '\n' ? "\\n" : "\\r");
        } else {
            fprintf(stderr, "%c", byte);
        }
    }
    fprintf(stderr, "\"");
}

// The hunks `command` prints in `directory` as "@@ -a[,b] +c[,d] @@" lines, with the line numbers of a DiffHunk.
static uint32_t git_hunks(String directory, const char *command, DiffHunk *hunks) {
    uint64_t used_size = git_arena.used_size;
    String output = git_bytes(directory, command, GIT_SMALL_OUTPUT_CAPACITY);
    uint32_t hunk_count = 0;
    for (uint64_t offset = 0; offset < output.size;) {
        uint64_t end_offset = string_find_byte(output, '\n', offset);
        if (end_offset == INVALID_OFFSET) end_offset = output.size;
        uint64_t numbers[4] = {0, 1, 0, 1};
        uint64_t position = offset + 4;
        for (uint32_t side = 0; side < 2; side += 1) {
            uint64_t space_offset = string_find_byte(output, ' ', position);
            String range = string_slice(output, position, space_offset);
            uint64_t comma_offset = string_find_byte(range, ',', 0);
            bool is_parsed =
                string_parse_uint64(string_slice(range, 0, minimum(comma_offset, range.size)), &numbers[side * 2]);
            if (comma_offset != INVALID_OFFSET) {
                is_parsed = is_parsed &&
                            string_parse_uint64(string_slice(range, comma_offset + 1, range.size), &numbers[side * 2 + 1]);
            }
            CHECK(is_parsed);
            position = space_offset + 2;
        }
        ASSERT(hunk_count < FILE_END_HUNK_CAPACITY);
        // git names the line in front of a side without lines, and counts from 1.
        hunks[hunk_count] = {numbers[1] == 0 ? numbers[0] : numbers[0] - 1, numbers[1],
                             numbers[3] == 0 ? numbers[2] : numbers[2] - 1, numbers[3]};
        hunk_count += 1;
        offset = end_offset + 1;
    }
    arena_rewind(&git_arena, used_size);
    return hunk_count;
}

// True when a line of `text` occurs in it a second time: then git and the tab may pair equal lines
// differently, and both are right.
static bool text_repeats_a_line(String text) {
    uint64_t line_count = 0;
    const uint64_t *offsets = line_offsets(text, &line_count);
    for (uint64_t line = 0; line < line_count; line += 1) {
        for (uint64_t other = 0; other < line; other += 1) {
            if (string_equals(string_slice(text, offsets[line], offsets[line + 1]),
                              string_slice(text, offsets[other], offsets[other + 1]))) {
                return true;
            }
        }
    }
    return false;
}

// True when the tab has exactly the hunks of git, and the status line and the tab count their
// lines as modified, added and removed. Where a text repeats a line, hunks that turn the base into
// the document and change as many lines as git's are as good, and the counts are those of the
// tab's hunks; while the hunks have only followed an edit (`is_followed`) they may change more
// lines there. `place` names the case in what is printed.
static bool tab_shows_git_hunks(uint32_t tab_index, const DiffHunk *hunks, uint32_t hunk_count, String base_text,
                                String document_text, bool is_followed, const char *place) {
    const Tab *tab = &app.tabs[tab_index];
    const DocumentDiff *diff = &tab->diff;
    uint64_t used_size = git_arena.used_size;
    bool is_equal = diff->has_hunks && diff->hunks.count == hunk_count &&
                    (hunk_count == 0 || memcmp(diff->hunks.items, hunks, hunk_count * sizeof(DiffHunk)) == 0);
    if (!is_equal && diff->has_hunks && (text_repeats_a_line(base_text) || text_repeats_a_line(document_text))) {
        uint64_t git_line_count = 0;
        uint64_t tab_line_count = 0;
        for (uint32_t index = 0; index < hunk_count; index += 1) {
            git_line_count += hunks[index].base_line_count + hunks[index].document_line_count;
        }
        for (uint64_t index = 0; index < diff->hunks.count; index += 1) {
            tab_line_count += diff->hunks.items[index].base_line_count + diff->hunks.items[index].document_line_count;
        }
        is_equal = (is_followed || tab_line_count == git_line_count) &&
                   hunks_turn_into(diff->hunks.items, diff->hunks.count, oracle_without_carriage_returns(base_text),
                                   oracle_without_carriage_returns(document_text));
        if (is_equal) {
            hunks = diff->hunks.items;
            hunk_count = (uint32_t)diff->hunks.count;
            oracle_equally_minimal_count += 1;
        }
    }
    ProjectGitLineCounts expected = {};
    for (uint32_t index = 0; index < hunk_count; index += 1) {
        uint64_t modified_count = minimum(hunks[index].base_line_count, hunks[index].document_line_count);
        expected.modified_count += modified_count;
        expected.added_count += hunks[index].document_line_count - modified_count;
        expected.removed_count += hunks[index].base_line_count - modified_count;
    }
    app.is_draw_needed = true;
    app_run_frame(&app, nullptr, 0);
    ProjectGitLineCounts shown = {};
    ProjectGitLineCounts kept = {};
    bool has_counts = status_line_counts(&shown) && project_git_tab_line_counts(&app, tab_index, &kept);
    // A file that equals its base shows no counts or zeros.
    bool are_counts_equal =
        has_counts ? memcmp(&shown, &expected, sizeof(shown)) == 0 && memcmp(&kept, &expected, sizeof(kept)) == 0
                   : hunk_count == 0;
    if (!is_equal || !are_counts_equal) {
        fprintf(stderr, "%s: ", place);
        print_text("base ", base_text);
        print_text(", document ", document_text);
        fprintf(stderr, "\n  git:");
        for (uint32_t index = 0; index < hunk_count; index += 1) {
            fprintf(stderr, " {%llu,%llu,%llu,%llu}", (unsigned long long)hunks[index].base_first_line,
                    (unsigned long long)hunks[index].base_line_count, (unsigned long long)hunks[index].document_first_line,
                    (unsigned long long)hunks[index].document_line_count);
        }
        fprintf(stderr, "\n  tab:");
        for (uint64_t index = 0; index < diff->hunks.count; index += 1) {
            const DiffHunk *hunk = &diff->hunks.items[index];
            fprintf(stderr, " {%llu,%llu,%llu,%llu}", (unsigned long long)hunk->base_first_line,
                    (unsigned long long)hunk->base_line_count, (unsigned long long)hunk->document_first_line,
                    (unsigned long long)hunk->document_line_count);
        }
        fprintf(stderr, "\n  counts shown%s: +%llu ~%llu -%llu, of the hunks: +%llu ~%llu -%llu\n",
                has_counts ? "" : " (none)", (unsigned long long)shown.added_count, (unsigned long long)shown.modified_count,
                (unsigned long long)shown.removed_count, (unsigned long long)expected.added_count,
                (unsigned long long)expected.modified_count, (unsigned long long)expected.removed_count);
    }
    arena_rewind(&git_arena, used_size);
    return is_equal && are_counts_equal;
}

static const char HUNK_HEADERS[] = "| grep -a -o '^@@ [^@]*@@' || true";

// Every pair as the base version of a file and the file that is loaded: `git diff -U0 HEAD`.
static void test_loaded_file_ends() {
    String directory = repository_create("loaded-ends", "");
    // The line terminators of the files are what git compares.
    git(directory, "git config core.autocrlf false");
    char name[32];
    for (uint32_t index = 0; index < file_end_count; index += 1) {
        snprintf(name, sizeof(name), "end-%u.txt", index);
        write_file(directory, name, file_ends[index].base_text);
    }
    commit_all(directory, "first");
    for (uint32_t index = 0; index < file_end_count; index += 1) {
        snprintf(name, sizeof(name), "end-%u.txt", index);
        write_file(directory, name, file_ends[index].document_text);
    }
    app_begin(1800, 400, 1.0f, &directory, 1);
    for (uint32_t index = 0; index < file_end_count; index += 1) {
        snprintf(name, sizeof(name), "end-%u.txt", index);
        uint32_t tab_index = open_file(directory, name);
        CHECK(app_active_tab(&app) == tab_index);
        char command[512];
        snprintf(command, sizeof(command), "git diff --no-color --no-ext-diff --text -U0 HEAD -- '%s' %s", name,
                 HUNK_HEADERS);
        DiffHunk hunks[FILE_END_HUNK_CAPACITY];
        uint32_t hunk_count = git_hunks(directory, command, hunks);
        CHECK(tab_shows_git_hunks(tab_index, hunks, hunk_count, string_from_c_string(file_ends[index].base_text),
                                  string_from_c_string(file_ends[index].document_text), false, name));
        CHECK(run("key Command+W\nwait"));
    }
    app_end();
    end_test("loaded_file_ends");
}

// Every pair again, and then the document edited at its end without being saved: git compares the
// base version with the bytes of the document, written to a file beside the repository
// (`git diff --no-index`). Right after an edit the hunks have followed it; after a wait they are
// computed. Left out: a base with "\r\n" whose document has none, where the lines that are typed
// end with "\n": the tab compares lines without their line terminators, git with them.
static void test_edited_file_ends() {
    String directory = repository_create("edited-ends", "");
    git(directory, "git config core.autocrlf false && mkdir ../sides");
    char name[32];
    for (uint32_t index = 0; index < file_end_count; index += 1) {
        snprintf(name, sizeof(name), "end-%u.txt", index);
        write_file(directory, name, file_ends[index].base_text);
    }
    commit_all(directory, "first");
    for (uint32_t index = 0; index < file_end_count; index += 1) {
        snprintf(name, sizeof(name), "end-%u.txt", index);
        write_file(directory, name, file_ends[index].document_text);
    }
    String sides = path_join(files.directory, string_literal("sides"), &git_arena);
    const char *steps[] = {
        "key Command+Down\nkey Backspace",
        "wait",
        "key Command+Z",
        "key Command+Down\nkey Return",
        "text x",
        "wait",
        "key Return",
        "key Backspace",
        "key Shift+Up\nkey Backspace",
        "wait",
    };
    uint32_t edited_count = 0;
    app_begin(1800, 400, 1.0f, &directory, 1);
    for (uint32_t index = 0; index < file_end_count; index += 1) {
        String base_text = string_from_c_string(file_ends[index].base_text);
        if (string_find_byte(base_text, '\r', 0) != INVALID_OFFSET &&
            string_find_byte(string_from_c_string(file_ends[index].document_text), '\r', 0) == INVALID_OFFSET) {
            continue;
        }
        edited_count += 1;
        snprintf(name, sizeof(name), "end-%u.txt", index);
        uint32_t tab_index = open_file(directory, name);
        CHECK(app_active_tab(&app) == tab_index);
        CHECK(test_file_write(path_join(sides, string_literal("base"), &git_arena), base_text));
        const Document *document = &app.documents[app.tabs[tab_index].document_index].document;
        DiffHunk hunks[FILE_END_HUNK_CAPACITY];
        uint32_t hunk_count = 0;
        for (uint32_t step = 0; step < sizeof(steps) / sizeof(steps[0]); step += 1) {
            CHECK(run(steps[step]));
            bool is_followed = strcmp(steps[step], "wait") != 0;
            uint64_t used_size = git_arena.used_size;
            String document_text = document_bytes(document, &git_arena);
            if (is_followed) {
                CHECK(test_file_write(path_join(sides, string_literal("document"), &git_arena), document_text));
                hunk_count = git_hunks(sides,
                                       "git diff --no-index --no-color --no-ext-diff --text -U0 base document "
                                       "| grep -a -o '^@@ [^@]*@@' || true",
                                       hunks);
            }
            char place[96];
            snprintf(place, sizeof(place), "%s, step %u", name, step);
            CHECK(tab_shows_git_hunks(tab_index, hunks, hunk_count, base_text, document_text, is_followed, place));
            arena_rewind(&git_arena, used_size);
        }
        CHECK(run("key Command+W\nwait") && (!app.question.is_open || run("answer Discard\nwait")));
    }
    app_end();
    // Other pairings are rare: most cases are compared hunk by hunk.
    printf("%u pairs loaded, %u edited, %u comparisons with other hunks of as many lines\n", file_end_count, edited_count,
           oracle_equally_minimal_count);
    CHECK(edited_count + 4 >= file_end_count && oracle_equally_minimal_count < edited_count);
    end_test("edited_file_ends");
}

int32_t main() {
    project_git_tests_begin();
    file_ends_fill();
    test_loaded_file_ends();
    test_edited_file_ends();
    project_git_tests_end();
    return test_finish("app_git_oracle_file_ends");
}
