#pragma once

#include <dirent.h>
#include <sys/stat.h>

#include "app/editor_area.h"
#include "test_app_project_git_fixture.h"
#include "view/layout.h"

// A model of what project_git shows, made from the answers of the git program alone: the lines of
// two texts, hunks applied to them, the hunks git finds, and a listing of a git directory that
// tells whether anything below it was written.

struct ModelLines {
    String *items;   // the content of each line without its line terminator
    uint64_t count;
    bool has_unterminated_line;   // the last line has no newline behind it
};

// The lines of git: what a newline ends, and what follows the last newline when that is not empty.
// "\r\n" ends a line as "\n" does.
static inline ModelLines model_lines(String text) {
    ModelLines lines = {};
    uint64_t newline_count = 0;
    for (uint64_t offset = 0; offset < text.size; offset += 1) newline_count += text.data[offset] == '\n' ? 1 : 0;
    lines.items = arena_allocate_array<String>(&git_arena, newline_count + 1);
    ASSERT(lines.items != nullptr);
    uint64_t start_offset = 0;
    for (uint64_t offset = 0; offset < text.size; offset += 1) {
        if (text.data[offset] != '\n') continue;
        uint64_t end_offset = offset;
        if (end_offset > start_offset && text.data[end_offset - 1] == '\r') end_offset -= 1;
        lines.items[lines.count] = string_slice(text, start_offset, end_offset);
        lines.count += 1;
        start_offset = offset + 1;
    }
    lines.has_unterminated_line = start_offset < text.size;
    if (lines.has_unterminated_line) {
        lines.items[lines.count] = string_slice(text, start_offset, text.size);
        lines.count += 1;
    }
    return lines;
}

static inline bool model_line_is_unterminated(const ModelLines *lines, uint64_t line) {
    return lines->has_unterminated_line && line + 1 == lines->count;
}

// Replaces the base lines of every hunk by its document lines and compares what comes out with the
// document, line by line. Prints why when it differs.
static inline bool model_hunks_apply(const DiffHunk *hunks, uint64_t hunk_count, String base_text, String document_text) {
    uint64_t used_size = git_arena.used_size;
    ModelLines base = model_lines(base_text);
    ModelLines document = model_lines(document_text);
    String *made = arena_allocate_array<String>(&git_arena, base.count + document.count + 1);
    bool *is_made_unterminated = arena_allocate_array<bool>(&git_arena, base.count + document.count + 1);
    ASSERT(made != nullptr && is_made_unterminated != nullptr);
    uint64_t made_count = 0;
    uint64_t base_line = 0;
    uint64_t document_end_line = 0;
    const char *problem = nullptr;
    for (uint64_t index = 0; index < hunk_count && problem == nullptr; index += 1) {
        const DiffHunk *hunk = &hunks[index];
        if (hunk->base_line_count + hunk->document_line_count == 0) problem = "a hunk without lines";
        if (hunk->base_first_line < base_line || (index > 0 && hunk->base_first_line == base_line))
            problem = "hunks that touch or descend in the base";
        if (hunk->document_first_line < document_end_line || (index > 0 && hunk->document_first_line == document_end_line))
            problem = "hunks that touch or descend in the document";
        if (hunk->base_first_line > base.count || hunk->base_line_count > base.count - hunk->base_first_line)
            problem = "a hunk outside the base";
        if (hunk->document_first_line > document.count ||
            hunk->document_line_count > document.count - hunk->document_first_line)
            problem = "a hunk outside the document";
        if (problem != nullptr) break;
        while (base_line < hunk->base_first_line) {
            is_made_unterminated[made_count] = model_line_is_unterminated(&base, base_line);
            made[made_count++] = base.items[base_line++];
        }
        if (made_count != hunk->document_first_line)
            problem = "a hunk whose document lines are not where the base lines put them";
        for (uint64_t line = 0; line < hunk->document_line_count; line += 1) {
            is_made_unterminated[made_count] = model_line_is_unterminated(&document, hunk->document_first_line + line);
            made[made_count++] = document.items[hunk->document_first_line + line];
        }
        base_line += hunk->base_line_count;
        document_end_line = hunk->document_first_line + hunk->document_line_count;
    }
    while (problem == nullptr && base_line < base.count) {
        is_made_unterminated[made_count] = model_line_is_unterminated(&base, base_line);
        made[made_count++] = base.items[base_line++];
    }
    if (problem == nullptr && made_count != document.count) problem = "another number of lines than the document has";
    for (uint64_t line = 0; problem == nullptr && line < made_count; line += 1) {
        if (!string_equals(made[line], document.items[line])) problem = "a line that differs from the document";
        if (is_made_unterminated[line] != model_line_is_unterminated(&document, line))
            problem = "a line that has a newline on one side only";
    }
    if (problem != nullptr) fprintf(stderr, "the hunks give %s (%llu hunks)\n", problem, (unsigned long long)hunk_count);
    arena_rewind(&git_arena, used_size);
    return problem == nullptr;
}

constexpr uint32_t MODEL_HUNK_LIMIT = 1u << 16;

// The hunks the git program finds between two texts, which are the hunks of the editor (diff/diff.h).
static inline uint32_t model_git_hunks(String base_text, String document_text, DiffHunk *hunks) {
    uint64_t used_size = git_arena.used_size;
    String directory = files.directory;
    String texts[2] = {base_text, document_text};
    const char *names[2] = {"model-base", "model-document"};
    for (uint32_t side = 0; side < 2; side += 1) {
        uint8_t *bytes = arena_allocate(&git_arena, texts[side].size + 1, 1);
        ASSERT(bytes != nullptr);
        uint64_t size = 0;
        // git compares the bytes: a "\r" in front of a newline is no part of a line here.
        for (uint64_t offset = 0; offset < texts[side].size; offset += 1) {
            bool is_terminator_part =
                texts[side].data[offset] == '\r' && offset + 1 < texts[side].size && texts[side].data[offset + 1] == '\n';
            if (!is_terminator_part) bytes[size++] = texts[side].data[offset];
        }
        CHECK(test_file_write(path_in(directory, names[side]), {bytes, size}));
    }
    String output = git_bytes(directory,
                              "git diff --no-index --no-color --no-ext-diff --minimal -U0 model-base model-document | "
                              "grep -o '^@@ [^@]*@@' || true",
                              32ull << 20);
    uint32_t hunk_count = 0;
    uint64_t offset = 0;
    while (offset < output.size) {
        uint64_t end_offset = string_find_byte(output, '\n', offset);
        if (end_offset == INVALID_OFFSET) end_offset = output.size;
        uint64_t numbers[4] = {0, 1, 0, 1};
        uint64_t range_offset = offset + 4;
        for (uint32_t side = 0; side < 2; side += 1) {
            uint64_t space_offset = string_find_byte(output, ' ', range_offset);
            String range = string_slice(output, range_offset, space_offset);
            uint64_t comma_offset = string_find_byte(range, ',', 0);
            bool is_parsed =
                string_parse_uint64(string_slice(range, 0, minimum(comma_offset, range.size)), &numbers[side * 2]);
            if (comma_offset != INVALID_OFFSET)
                is_parsed = is_parsed &&
                            string_parse_uint64(string_slice(range, comma_offset + 1, range.size), &numbers[side * 2 + 1]);
            CHECK(is_parsed);
            range_offset = space_offset + 2;
        }
        ASSERT(hunk_count < MODEL_HUNK_LIMIT);
        DiffHunk *hunk = &hunks[hunk_count];
        *hunk = {};
        hunk->base_line_count = numbers[1];
        hunk->base_first_line = numbers[1] == 0 ? numbers[0] : numbers[0] - 1;
        hunk->document_line_count = numbers[3];
        hunk->document_first_line = numbers[3] == 0 ? numbers[2] : numbers[2] - 1;
        hunk_count += 1;
        offset = end_offset + 1;
    }
    arena_rewind(&git_arena, used_size);
    return hunk_count;
}

// The lines git counts in its own hunks: a last line that gained or lost its newline is modified.
static inline ProjectGitLineCounts model_git_line_counts(String base_text, String document_text) {
    static DiffHunk hunks[MODEL_HUNK_LIMIT];
    uint32_t hunk_count = model_git_hunks(base_text, document_text, hunks);
    ProjectGitLineCounts counts = {};
    for (uint32_t index = 0; index < hunk_count; index += 1) {
        uint64_t modified_count = minimum(hunks[index].base_line_count, hunks[index].document_line_count);
        counts.modified_count += modified_count;
        counts.added_count += hunks[index].document_line_count - modified_count;
        counts.removed_count += hunks[index].base_line_count - modified_count;
    }
    return counts;
}

// Every path at or below `path` with its kind, size, inode and modification time, one per line, in
// the order of the names: what tells whether anything was written there.
static inline void model_list_directory(String path, StringBuilder *listing) {
    struct stat status;
    if (lstat(test_c_string(path), &status) != 0) {
        string_builder_append(listing, path);
        string_builder_append(listing, string_literal(" is missing\n"));
        return;
    }
    string_builder_append(listing, path);
    string_builder_append_byte(listing, ' ');
    string_builder_append_uint64(listing, (uint64_t)(status.st_mode & S_IFMT));
    string_builder_append_byte(listing, ' ');
    // The size of a directory is the system's business; its modification time tells of every entry made or removed.
    string_builder_append_uint64(listing, S_ISDIR(status.st_mode) ? 0 : (uint64_t)status.st_size);
    string_builder_append_byte(listing, ' ');
    string_builder_append_uint64(listing, (uint64_t)status.st_ino);
    string_builder_append_byte(listing, ' ');
    string_builder_append_uint64(listing, (uint64_t)status.st_mtimespec.tv_sec);
    string_builder_append_byte(listing, '.');
    string_builder_append_uint64(listing, (uint64_t)status.st_mtimespec.tv_nsec);
    string_builder_append_byte(listing, '\n');
    if (!S_ISDIR(status.st_mode)) return;
    struct dirent **entries = nullptr;
    int count = scandir(test_c_string(path), &entries, nullptr, alphasort);
    for (int index = 0; index < count; index += 1) {
        const char *name = entries[index]->d_name;
        if (strcmp(name, ".") != 0 && strcmp(name, "..") != 0) model_list_directory(path_in(path, name), listing);
        free(entries[index]);
    }
    free(entries);
}

constexpr uint64_t MODEL_LISTING_CAPACITY = 8ull << 20;

// The listing of `directory` in `arena`, which holds nothing else.
static inline String model_listing(String directory, Arena *arena) {
    if (arena->memory == nullptr) *arena = arena_create(MODEL_LISTING_CAPACITY + 4096);
    arena_rewind(arena, 0);
    StringBuilder listing = string_builder_create(MODEL_LISTING_CAPACITY, arena);
    ASSERT(listing.data != nullptr);
    uint64_t used_size = git_arena.used_size;
    model_list_directory(directory, &listing);
    ASSERT(!listing.is_truncated);
    arena_rewind(&git_arena, used_size);
    return string_builder_string(&listing);
}

// True when the two listings are equal; prints the first line that differs.
static inline bool model_listings_equal(String before, String after, const char *step) {
    if (string_equals(before, after)) return true;
    uint64_t offset = 0;
    while (offset < before.size && offset < after.size && before.data[offset] == after.data[offset]) offset += 1;
    uint64_t start_offset = offset;
    while (start_offset > 0 && before.data[start_offset - 1] != '\n') start_offset -= 1;
    uint64_t before_end = string_find_byte(before, '\n', start_offset);
    uint64_t after_end = string_find_byte(after, '\n', start_offset);
    if (before_end == INVALID_OFFSET) before_end = before.size;
    if (after_end == INVALID_OFFSET) after_end = after.size;
    fprintf(stderr, "the git directory changed during %s:\n  before: %.*s\n  after:  %.*s\n", step,
            (int)(before_end - minimum(start_offset, before_end)), (const char *)before.data + start_offset,
            (int)(after_end - minimum(start_offset, after_end)), (const char *)after.data + start_offset);
    return false;
}

struct ModelRowCounts {
    uint64_t document_row_count;
    uint64_t ghost_row_count;
};

// The layout the editor area of the tab gets now, as the core makes it (editing.cpp), with the
// rows of a viewport of `viewport_cell_count` cells; `has_hunks` tells whether the guard of
// editor_area_layout handed the hunks out.
static inline Layout model_tab_layout(uint32_t tab_index, Settings *settings, bool *has_hunks) {
    Tab *tab = &app.tabs[tab_index];
    AppDocument *entry = &app.documents[tab->document_index];
    *settings = app.settings;
    settings->should_show_ghost_rows = project_git_tab_shows_ghost_rows(&app, tab_index);
    EditorArea area = {};
    area.view = &tab->view;
    area.document = &entry->document;
    area.diff_base = project_git_tab_diff_base(&app, tab_index);
    if (tab->diff.base_kind != DiffBaseKind::None) area.diff = &tab->diff;
    area.settings = settings;
    EditorAreaGeometry geometry =
        editor_area_geometry(&app.ui.metrics, app.layout.editor_area, document_line_count(&entry->document), settings);
    Layout layout = editor_area_layout(&area, &geometry);
    *has_hunks = layout.hunks != nullptr;
    return layout;
}

// Walks every row of the layout from the first to the last, which stops in an ASSERT of
// view/layout.cpp when a hunk reaches outside a document.
static inline ModelRowCounts model_walk_rows(const Layout *layout) {
    static RowIterator iterator;
    ModelRowCounts counts = {};
    row_iterator_set_at_offset(&iterator, layout, 0, false);
    while (row_iterator_previous(&iterator)) {}
    do {
        if (iterator.row.position.is_ghost) {
            counts.ghost_row_count += 1;
        } else {
            counts.document_row_count += 1;
        }
    } while (row_iterator_next(&iterator));
    return counts;
}
