#include "test_app_project_git_model.h"

// The added, modified and removed lines the status line shows are those git counts in its own
// hunks, also where the two texts end differently: with and without a last line terminator, with
// empty lines at the end, with nothing at all.

static void draw() {
    app.is_draw_needed = true;
    app_run_frame(&app, nullptr, 0);
    app_run_until_idle(&app);
}

// The three numbers the status line shows; false when it shows none.
static bool status_counts(ProjectGitLineCounts *counts) {
    *counts = {};
    for (uint32_t index = 0; index + 3 <= app.status_line.item_count; index += 1) {
        const StatusItem *items = &app.status_line.items[index];
        if (items[0].text_size < 2 || items[0].text[0] != '+' || items[1].text_size < 3 || items[2].text_size < 3) continue;
        if (!string_starts_with({items[1].text, items[1].text_size}, string_literal(" ~"))) continue;
        if (!string_starts_with({items[2].text, items[2].text_size}, string_literal(" -"))) continue;
        return string_parse_uint64({items[0].text + 1, items[0].text_size - 1u}, &counts->added_count) &&
               string_parse_uint64({items[1].text + 2, items[1].text_size - 2u}, &counts->modified_count) &&
               string_parse_uint64({items[2].text + 2, items[2].text_size - 2u}, &counts->removed_count);
    }
    return false;
}

static void print_text(const char *label, String text) {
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

// True when the status line shows for the active tab what git counts between the two texts.
static bool counts_are_those_of_git(String base_text, String document_text, const char *step) {
    ProjectGitLineCounts expected = model_git_line_counts(base_text, document_text);
    ProjectGitLineCounts shown = {};
    ProjectGitLineCounts kept = {};
    bool has_counts = status_counts(&shown) && project_git_tab_line_counts(&app, app_active_tab(&app), &kept);
    bool is_equal = has_counts && shown.added_count == expected.added_count &&
                    shown.modified_count == expected.modified_count && shown.removed_count == expected.removed_count &&
                    memcmp(&shown, &kept, sizeof(shown)) == 0;
    if (!is_equal) {
        fprintf(stderr, "%s: ", step);
        print_text("base ", base_text);
        print_text(", document ", document_text);
        fprintf(stderr, ": +%llu ~%llu -%llu is shown%s, git counts +%llu ~%llu -%llu\n",
                (unsigned long long)shown.added_count, (unsigned long long)shown.modified_count,
                (unsigned long long)shown.removed_count, has_counts ? "" : " (nothing)",
                (unsigned long long)expected.added_count, (unsigned long long)expected.modified_count,
                (unsigned long long)expected.removed_count);
    }
    return is_equal;
}

struct EndCase {
    const char *base;
    const char *document;
};

static const EndCase END_CASES[] = {
    {"a\n", "a\n\n"},
    {"a\n\n", "a\n"},
    {"a\nb", "a\nb\n"},
    {"a\nb\n", "a\nb"},
    {"a\nb", "a\nb\nc"},
    {"a\nb", "a\nb\nc\n"},
    {"a\nb\n", "a\nb\nc"},
    {"a\nb\n", "a\nb\nc\n"},
    {"a\nb\nc", "a\nb"},
    {"a\nb\nc\n", "a\nb"},
    {"a\nb\nc", "a\nb\n"},
    {"a\n\nb", "a\n"},
    {"a\n", "a\n\nb"},
    {"a\n", "a\n\n\n"},
    {"a\n\n\n", "a\n"},
    {"a", "a\n\n"},
    {"a\n\n", "a"},
    {"a\n", "b\n"},
    {"a", "b"},
    {"a", "b\n"},
    {"a\n", "b"},
    {"", "a"},
    {"", "a\n"},
    {"", "\n"},
    {"", "\n\n"},
    {"a", ""},
    {"a\n", ""},
    {"\n", ""},
    {"\n\n", ""},
    {"\n\n", "a"},
    {"x\na\nb\n", "y\na\nb"},
    {"x\na\nb", "y\na\nb\n"},
    {"a\r\nb\r\n", "a\r\nb\r\nc\r\n"},
    {"a\r\nb", "a\r\nb\r\n"},
    {"one\ntwo\nthree\n", "one\nTWO\nthree\nfour"},
};
constexpr uint32_t END_CASE_COUNT = sizeof(END_CASES) / sizeof(END_CASES[0]);

// Each pair as the base version of a file and the file that is loaded.
static void test_loaded_files() {
    String directory = repository_create("loaded", "");
    char name[32];
    for (uint32_t index = 0; index < END_CASE_COUNT; index += 1) {
        snprintf(name, sizeof(name), "case-%u.txt", index);
        write_file(directory, name, END_CASES[index].base);
    }
    // The line terminators of the files are what is compared.
    git(directory, "git config core.autocrlf false");
    commit_all(directory, "first");
    for (uint32_t index = 0; index < END_CASE_COUNT; index += 1) {
        snprintf(name, sizeof(name), "case-%u.txt", index);
        write_file(directory, name, END_CASES[index].document);
    }
    app_begin(1800, 400, 1.0f, &directory, 1);
    for (uint32_t index = 0; index < END_CASE_COUNT; index += 1) {
        snprintf(name, sizeof(name), "case-%u.txt", index);
        uint32_t tab_index = open_file(directory, name);
        String base_text = string_from_c_string(END_CASES[index].base);
        String document_text = string_from_c_string(END_CASES[index].document);
        CHECK(app_active_tab(&app) == tab_index && app.tabs[tab_index].diff.has_hunks);
        CHECK(model_hunks_apply(app.tabs[tab_index].diff.hunks.items, app.tabs[tab_index].diff.hunks.count, base_text,
                                document_text));
        draw();
        CHECK(counts_are_those_of_git(base_text, document_text, name));
    }
    app_end();
    end_test("loaded_files");
}

// The same ends reached by typing, where the hunks follow the document before they are computed.
static void test_typed_ends() {
    String directory = repository_create("typed", "");
    String base_text = string_literal("one\ntwo\nthree\n");
    write_file(directory, "a.txt", "one\ntwo\nthree\n");
    commit_all(directory, "first");
    app_begin(1800, 400, 1.0f, &directory, 1);
    uint32_t tab_index = open_file(directory, "a.txt");
    const Document *document = &app.documents[app.tabs[tab_index].document_index].document;
    const char *steps[] = {
        "key Command+Down\nkey Return",
        "key Return",
        "text four",
        "key Return",
        "key Backspace",
        "key Command+Z",
        "key Command+Z",
        "key Command+Z",
        "key Command+Z",
        "key Backspace",
        "key Backspace",
        "key Shift+Command+Z",
        "key Command+A\nkey Backspace",
        "text x",
        "key Return",
        "key Command+Z",
        "key Command+Z\nkey Command+Z",
        "key Command+Down\ntext four",
        "key Command+Up\nkey Return",
        "key Command+Down\nkey Shift+Up\nkey Backspace",
    };
    for (uint32_t index = 0; index < sizeof(steps) / sizeof(steps[0]); index += 1) {
        // Right after the edit, when the hunks have only followed it, and when they are computed.
        CHECK(run(steps[index]));
        uint64_t used_size = git_arena.used_size;
        String document_text = document_bytes(document, &git_arena);
        bool has_difference = !string_equals(document_text, base_text);
        if (has_difference) CHECK(counts_are_those_of_git(base_text, document_text, steps[index]));
        CHECK(run("wait"));
        if (has_difference) CHECK(counts_are_those_of_git(base_text, document_text, steps[index]));
        arena_rewind(&git_arena, used_size);
    }
    app_end();
    end_test("typed_ends");
}

int main() {
    project_git_tests_begin();
    test_loaded_files();
    test_typed_ends();
    project_git_tests_end();
    return test_finish("app_project_git_counts");
}
