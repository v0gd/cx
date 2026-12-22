#pragma once

#include "test_app_side_panel_fixture.h"

// The model of the changes tree: a naive walk of the changed files the git program reports
// (model_changes), which looks at every path of a directory to find where it ends and how far its
// chain goes. The plain list of paths of the model (model_expand, model_collapse) holds the
// directories that are collapsed here.

struct ChangesModelRow {
    uint32_t item_index;
    uint32_t parent_row;
    uint32_t depth;
    SidePanelRowKind kind;
    bool is_directory;
    bool is_expanded;
    uint64_t name_offset;   // in the path of the item
    uint64_t path_size;     // of a directory
};

constexpr uint32_t CHANGES_MODEL_ROW_LIMIT = 1u << 18;
static ChangesModelRow changes_model_rows[CHANGES_MODEL_ROW_LIMIT];
static uint32_t changes_model_row_count;

static inline uint32_t changes_model_add_row(ChangesModelRow row) {
    ASSERT(changes_model_row_count < CHANGES_MODEL_ROW_LIMIT);
    changes_model_rows[changes_model_row_count] = row;
    changes_model_row_count += 1;
    return changes_model_row_count - 1;
}

static inline bool model_change_is_below(uint32_t index, String directory) {
    String path = model_changes[index].path;
    return path.size > directory.size + 1 && path.data[directory.size] == '/' && string_starts_with(path, directory);
}

// One thing a directory of the model holds: a changed file, or a directory with the changed
// files [first, end) below it.
struct ChangesModelChild {
    uint32_t first;
    uint32_t end;
    bool is_directory_row;
};

constexpr uint32_t CHANGES_MODEL_CHILD_LIMIT = (1u << 20) + SIDE_PANEL_DEPTH_LIMIT + 1;
static ChangesModelChild changes_model_children[CHANGES_MODEL_CHILD_LIMIT];
static ChangesModelChild changes_model_merged[CHANGES_MODEL_CHILD_LIMIT];
static uint32_t changes_model_child_count;

// Whether the path `a` stands before `b` in the order of the rows, from `offset` on, where both
// begin a name: name by name, a directory before a file, then without regard to the case of
// ASCII letters, then by bytes. An untracked directory that is listed as a whole is a directory.
static inline bool changes_model_stands_before(String a, String b, uint64_t offset) {
    for (;;) {
        uint64_t a_end = offset;
        uint64_t b_end = offset;
        while (a_end < a.size && a.data[a_end] != '/') a_end += 1;
        while (b_end < b.size && b.data[b_end] != '/') b_end += 1;
        bool a_is_directory = a_end < a.size;
        bool b_is_directory = b_end < b.size;
        if (a_is_directory != b_is_directory) return a_is_directory;
        String a_name = string_slice(a, offset, a_end);
        String b_name = string_slice(b, offset, b_end);
        if (!string_equals(a_name, b_name)) {
            for (uint64_t index = 0; index < a_name.size && index < b_name.size; index += 1) {
                uint8_t a_byte = ascii_to_lower(a_name.data[index]);
                uint8_t b_byte = ascii_to_lower(b_name.data[index]);
                if (a_byte != b_byte) return a_byte < b_byte;
            }
            if (a_name.size != b_name.size) return a_name.size < b_name.size;
            return string_compare(a_name, b_name) < 0;
        }
        if (!a_is_directory) return false;
        offset = a_end + 1;
    }
}

// Sorts the things [first, first + count) of changes_model_children by the paths of their first
// changed files.
static inline void changes_model_sort(uint32_t first, uint32_t count, uint64_t name_offset) {
    if (count < 2) return;
    uint32_t left_count = count / 2;
    changes_model_sort(first, left_count, name_offset);
    changes_model_sort(first + left_count, count - left_count, name_offset);
    uint32_t left = first;
    uint32_t right = first + left_count;
    for (uint32_t index = 0; index < count; index += 1) {
        bool is_right_next =
            left == first + left_count ||
            (right < first + count &&
             changes_model_stands_before(model_changes[changes_model_children[right].first].path,
                                         model_changes[changes_model_children[left].first].path, name_offset));
        changes_model_merged[index] = changes_model_children[is_right_next ? right : left];
        left += is_right_next ? 0 : 1;
        right += is_right_next ? 1 : 0;
    }
    memcpy((void *)(changes_model_children + first), changes_model_merged, count * sizeof(ChangesModelChild));
}

static inline void changes_model_walk(uint32_t first, uint32_t end, uint64_t name_offset, uint32_t parent_row,
                                      uint32_t depth) {
    uint32_t first_child = changes_model_child_count;
    uint32_t index = first;
    while (index < end) {
        String path = model_changes[index].path;
        uint64_t part_size = path.size - (model_changes[index].is_directory ? 1 : 0);
        uint64_t slash = name_offset;
        while (slash < part_size && path.data[slash] != '/') slash += 1;
        // A directory whose path is no path of a project, or that lies deeper than the panel goes,
        // is no row: what lies below it is listed with the rest of its path as its name.
        bool is_directory_row = slash < part_size && slash <= PROJECT_FILE_PATH_SIZE_LIMIT && depth < SIDE_PANEL_DEPTH_LIMIT;
        uint32_t group_end = index + 1;
        while (is_directory_row && group_end < end && model_change_is_below(group_end, string_slice(path, 0, slash))) {
            group_end += 1;
        }
        ASSERT(changes_model_child_count < CHANGES_MODEL_CHILD_LIMIT);
        changes_model_children[changes_model_child_count] = {index, group_end, is_directory_row};
        changes_model_child_count += 1;
        index = group_end;
    }
    changes_model_sort(first_child, changes_model_child_count - first_child, name_offset);
    uint32_t end_child = changes_model_child_count;
    for (uint32_t child_index = first_child; child_index < end_child; child_index += 1) {
        ChangesModelChild child = changes_model_children[child_index];
        index = child.first;
        String path = model_changes[index].path;
        uint64_t part_size = path.size - (model_changes[index].is_directory ? 1 : 0);
        if (!child.is_directory_row) {
            changes_model_add_row({index, parent_row, depth, SidePanelRowKind::Item, false, false, name_offset, 0});
            continue;
        }
        uint64_t slash = name_offset;
        while (slash < part_size && path.data[slash] != '/') slash += 1;
        uint32_t group_end = child.end;
        uint64_t size = slash;
        for (;;) {
            uint64_t next = size + 1;
            while (next < part_size && path.data[next] != '/') next += 1;
            if (next == part_size || next > PROJECT_FILE_PATH_SIZE_LIMIT) break;
            bool is_shared = true;
            for (uint32_t other = index; other < group_end; other += 1) {
                is_shared = is_shared && model_change_is_below(other, string_slice(path, 0, next));
            }
            if (!is_shared) break;
            size = next;
        }
        bool is_collapsed = false;
        for (uint64_t prefix = slash; prefix <= size; prefix += 1) {
            if (prefix < size && path.data[prefix] != '/') continue;
            is_collapsed = is_collapsed || model_find_expanded(string_slice(path, 0, prefix)) != INVALID_INDEX;
        }
        uint32_t row = changes_model_add_row(
            {index, parent_row, depth, SidePanelRowKind::Item, true, !is_collapsed, name_offset, size});
        if (!is_collapsed) changes_model_walk(index, group_end, size + 1, row, depth + 1);
    }
    changes_model_child_count = first_child;
}

// A list that was cut at a limit says so in a last row; only a list a test makes is one.
static bool model_is_truncated;

static inline void changes_model_derive_rows() {
    changes_model_row_count = 0;
    changes_model_walk(0, model_change_count, 0, INVALID_INDEX, 0);
    if (model_is_truncated) {
        uint32_t last_item = model_change_count > 0 ? model_change_count - 1 : 0;
        changes_model_add_row({last_item, INVALID_INDEX, 0, SidePanelRowKind::MoreEntries, false, false, 0, 0});
    }
}

// Replaces the untracked files below `directory` by one untracked directory, which is how a
// directory with more than GIT_UNTRACKED_DIRECTORY_FILE_LIMIT files is listed.
static inline void model_fold_untracked_directory(const char *directory) {
    String path = string_from_c_string(directory);
    uint32_t kept_count = 0;
    uint32_t folded_count = 0;
    for (uint32_t index = 0; index < model_change_count; index += 1) {
        if (model_change_is_below(index, path)) {
            CHECK(model_changes[index].kind == GitChangeKind::Untracked);
            folded_count += 1;
            // The first path below the directory begins with the path of the directory and a "/".
            if (folded_count == 1)
                model_changes[kept_count] = {string_slice(model_changes[index].path, 0, path.size + 1),
                                             GitChangeKind::Untracked, true, false};
            if (folded_count > 1) continue;
        } else {
            model_changes[kept_count] = model_changes[index];
        }
        kept_count += 1;
    }
    CHECK(folded_count > GIT_UNTRACKED_DIRECTORY_FILE_LIMIT);
    model_change_count = kept_count;
}

// The list of changed files that is shown is what the model holds.
static inline bool changed_files_equal_model() {
    ProjectGitChangedFiles shown = project_git_changed_files(&app, app.active_project_index);
    if (shown.generation == 0 || shown.count != model_change_count) {
        fprintf(stderr, "the list holds %u changed files, the model %u\n", shown.count, model_change_count);
        return false;
    }
    uint64_t prefix_size = shown.directory_path.size > 0 ? shown.directory_path.size + 1 : 0;
    for (uint32_t index = 0; index < shown.count; index += 1) {
        const GitChangedFile *item = &shown.items[index];
        const ModelChange *expected = &model_changes[index];
        bool is_equal = string_equals(string_slice(item->path, prefix_size, item->path.size), expected->path) &&
                        item->kind == expected->kind && item->is_directory == expected->is_directory;
        if (is_equal) continue;
        fprintf(stderr, "changed file %u is %.*s, the model has %.*s\n", index, (int)item->path.size,
                (const char *)item->path.data, (int)expected->path.size, (const char *)expected->path.data);
        return false;
    }
    return true;
}

static inline bool changes_rows_equal_model() {
    uint32_t row_count = 0;
    const SidePanelRow *rows = side_panel_rows(&app, app.active_project_index, SidePanelTreeKind::Changes, &row_count);
    if (row_count != changes_model_row_count) {
        fprintf(stderr, "the changes tree has %u rows, the model %u\n", row_count, changes_model_row_count);
        return false;
    }
    for (uint32_t index = 0; index < row_count; index += 1) {
        const SidePanelRow *row = &rows[index];
        const ChangesModelRow *expected = &changes_model_rows[index];
        bool is_equal = row->item_index == expected->item_index && row->parent_row == expected->parent_row &&
                        row->depth == expected->depth && row->kind == expected->kind &&
                        row->is_directory == expected->is_directory && row->is_expanded == expected->is_expanded &&
                        row->path_size == expected->path_size;
        if (is_equal) continue;
        fprintf(stderr, "changes row %u differs: item %u/%u depth %u/%u directory %u/%u expanded %u/%u size %u/%u\n", index,
                row->item_index, expected->item_index, row->depth, expected->depth, (uint32_t)row->is_directory,
                (uint32_t)expected->is_directory, (uint32_t)row->is_expanded, (uint32_t)expected->is_expanded,
                (uint32_t)row->path_size, (uint32_t)expected->path_size);
        return false;
    }
    return true;
}

static inline String change_kind_marker(GitChangeKind kind) {
    switch (kind) {
    case GitChangeKind::Added: return string_literal("+");
    case GitChangeKind::Untracked: return string_literal("?");
    case GitChangeKind::Modified: return string_literal("~");
    case GitChangeKind::Removed: return string_literal("-");
    case GitChangeKind::Conflicted: return string_literal("!");
    }
    return {};
}

// The path of the active tab's file relative to the project directory; empty when it has none there.
static inline String active_relative_path() {
    uint32_t document_index = active_document();
    if (document_index == INVALID_INDEX) return {};
    String path = app_document_path(&app, document_index);
    String directory = project_path(&app, app.active_project_index);
    return path_is_inside(directory, path) && path.size > directory.size ? path_relative_to(directory, path) : String{};
}

// The rows of the changes tree that are whole in view are drawn as the model says: the marker of
// a file in the color of its kind, of a directory in the text color, the name behind it, the
// selected row with its background, the row of the active tab's file with its bar and in bold,
// and no glyph beside them. Rows whose names do not fit are left to the tests of the ellipsis.
static inline bool drawn_changes_equal_model() {
    const UiMetrics *metrics = &app.ui.metrics;
    ListView view = list_view(changes_model_row_count);
    String active_path = active_relative_path();
    uint32_t expected_glyph_count = 0;
    float first_y = 0.0f;
    float end_y = 0.0f;
    bool is_exact = true;
    for (uint32_t row_index = 0; row_index < changes_model_row_count; row_index += 1) {
        if (!row_is_in_view(&view, row_index)) continue;
        const ChangesModelRow *row = &changes_model_rows[row_index];
        const ModelChange *change = &model_changes[row->item_index];
        float y = row_y(&view, row_index);
        if (end_y == 0.0f) first_y = y;
        end_y = y + view.row_height;
        uint32_t indent = row_indent(&view, row->depth);
        float x = view.rows.x + floorf(metrics->cell_width / 2.0f) + (float)indent * metrics->cell_width;
        float text_y = y + metrics->padding_y;
        if (row->kind == SidePanelRowKind::MoreEntries) {
            if (view.cell_count < indent + 3 || 28 > view.cell_count - indent - 2) {
                is_exact = false;
                continue;
            }
            if (!has_text(x + 2.0f * metrics->cell_width, text_y, string_literal("more changed files not shown"),
                          FontStyle::Italic, theme_color(ThemeColor::TextDim), &expected_glyph_count)) {
                fprintf(stderr, "changes row %u does not say that the list was cut\n", row_index);
                return false;
            }
            continue;
        }
        String name = string_slice(change->path, row->name_offset, row->is_directory ? row->path_size : change->path.size);
        bool is_active = !row->is_directory && active_path.size > 0 && string_equals(active_path, change->path);
        FontStyle style = is_active ? FontStyle::Bold : FontStyle::Regular;
        uint32_t name_cell_count = text_cell_count(name) + (row->is_directory ? 1 : 0);
        if (view.cell_count < indent + 3 || name_cell_count > view.cell_count - indent - 2) {
            is_exact = false;
            continue;
        }
        String marker = change_kind_marker(change->kind);
        Color marker_color = theme_color(change_kind_color(change->kind));
        if (row->is_directory) {
            marker = row->is_expanded ? string_literal("\xE2\x96\xBE") : string_literal("\xE2\x96\xB8");
            marker_color = theme_color(ThemeColor::Text);
            if (!has_text(x + (float)(1 + name_cell_count) * metrics->cell_width, text_y, string_literal("/"), style,
                          theme_color(ThemeColor::Text))) {
                return false;
            }
            expected_glyph_count += 1;
        }
        if (!has_text(x, text_y, marker, FontStyle::Regular, marker_color, &expected_glyph_count)) {
            fprintf(stderr, "changes row %u: the marker is not drawn\n", row_index);
            return false;
        }
        if (!has_text(x + 2.0f * metrics->cell_width, text_y, name, style, theme_color(ThemeColor::Text),
                      &expected_glyph_count)) {
            fprintf(stderr, "changes row %u is not drawn: %.*s\n", row_index, (int)name.size, (const char *)name.data);
            return false;
        }
        String note = string_literal("unverified");
        if (!row->is_directory && change->is_unverified && name_cell_count + 1 + note.size <= view.cell_count - indent - 2) {
            if (!has_text(x + (float)(3 + name_cell_count) * metrics->cell_width, text_y, note, FontStyle::Italic,
                          theme_color(ThemeColor::TextDim), &expected_glyph_count)) {
                fprintf(stderr, "changes row %u: the note that it is unverified is not drawn\n", row_index);
                return false;
            }
        }
        Rectangle rectangle = {view.rows.x, y, view.rows.width, view.row_height};
        bool is_selected = row_index == changes_tree()->selected_row;
        if (is_selected != has_rectangle(rectangle, theme_color(ThemeColor::ListRowBackgroundSelected))) return false;
        if (is_active != has_rectangle({rectangle.x, y, maximum(floorf(metrics->cell_width / 4.0f), 2.0f * metrics->border),
                                        view.row_height},
                                       theme_color(ThemeColor::Accent))) {
            fprintf(stderr, "changes row %u: the bar of the active tab's file is %s\n", row_index,
                    is_active ? "missing" : "drawn");
            return false;
        }
    }
    if (!is_exact) return true;
    uint32_t glyph_count = glyph_count_in({view.rows.x, first_y, view.rows.width, end_y - first_y});
    if (glyph_count != expected_glyph_count) {
        fprintf(stderr, "%u glyphs are drawn in the rows of the changes tree, the model has %u\n", glyph_count,
                expected_glyph_count);
    }
    return glyph_count == expected_glyph_count;
}

// The changes tree shows what the model derives from what the git program says.
static inline bool changes_equal_model() {
    run_idle();
    changes_model_derive_rows();
    return changed_files_equal_model() && changes_rows_equal_model() && drawn_changes_equal_model();
}

// Whether a button with this rectangle shows `label`, whole and centered.
static inline bool button_has_label(Rectangle rectangle, const char *label) {
    const UiMetrics *metrics = &app.ui.metrics;
    String text = string_from_c_string(label);
    Rectangle inside = {rectangle.x + metrics->border, rectangle.y + metrics->border,
                        rectangle.width - 2.0f * metrics->border, rectangle.height - 2.0f * metrics->border};
    float text_width = (float)text_cell_count(text) * metrics->cell_width;
    float x = floorf(inside.x + (inside.width - text_width) / 2.0f);
    float y = floorf(rectangle.y + (rectangle.height - metrics->cell_height) / 2.0f);
    return has_text(x, y, text, FontStyle::Regular, theme_color(ThemeColor::ControlText));
}

// The Changes button, the right one of the two at the top of the panel, as the last frame drew it.
static inline Rectangle changes_button_rectangle() {
    uint64_t id = ui_id(string_literal("side panel changes"), 0);
    for (uint64_t index = 0; index < app.ui.items.count; index += 1) {
        if (app.ui.items.items[index].id == id) return app.ui.items.items[index].rectangle;
    }
    return {};
}

// Whether the list says `text` in a dim line of its own, and nothing else.
static inline bool list_says(const char *text) {
    const UiMetrics *metrics = &app.ui.metrics;
    Rectangle list = list_rectangle();
    uint32_t ink_count = 0;
    bool is_drawn = has_text(list.x + floorf(metrics->cell_width / 2.0f), list.y + metrics->padding_y,
                             string_from_c_string(text), FontStyle::Regular, theme_color(ThemeColor::TextDim), &ink_count);
    return is_drawn && glyph_count_in(list) == ink_count;
}

// A list of changed files that a test makes and shows in place of the one project_git listed, as
// a finished run does. Its paths are relative to the project directory, which is the work tree.
struct MadeList {
    ProjectGitChangedList *list;
    uint32_t list_index;
    uint32_t capacity;
    uint8_t *text;
    uint64_t text_size;
    uint64_t text_capacity;
};

static inline void made_list_begin(MadeList *made, uint32_t capacity, uint64_t text_capacity) {
    *made = {};
    ProjectGitTables *tables = &app.git_tables;
    while (made->list_index < PROJECT_GIT_CHANGED_LIST_LIMIT && tables->changed_lists[made->list_index].is_used) {
        made->list_index += 1;
    }
    ASSERT(made->list_index < PROJECT_GIT_CHANGED_LIST_LIMIT);
    made->list = &tables->changed_lists[made->list_index];
    *made->list = {};
    made->list->is_used = true;
    made->list->arena = arena_create((uint64_t)capacity * sizeof(GitChangedFile) + text_capacity + capacity + 64);
    made->list->items = arena_allocate_array<GitChangedFile>(&made->list->arena, maximum<uint32_t>(capacity, 1));
    made->text = arena_allocate(&made->list->arena, text_capacity + capacity + 1, 1);
    ASSERT(made->list->items != nullptr && made->text != nullptr);
    made->capacity = capacity;
    made->text_capacity = text_capacity + capacity + 1;
}

// Appends a changed file, which must stand behind the last one in the order of the list.
static inline void made_list_add(MadeList *made, String path, GitChangeKind kind, bool is_directory = false,
                                 bool is_unverified = false) {
    ProjectGitChangedList *list = made->list;
    ASSERT(list->count < made->capacity && made->text_size + path.size + 1 <= made->text_capacity);
    ASSERT(list->count == 0 || string_compare(list->items[list->count - 1].path, path) < 0);
    uint8_t *bytes = made->text + made->text_size;
    memcpy(bytes, path.data, path.size);
    bytes[path.size] = 0;
    made->text_size += path.size + 1;
    list->items[list->count] = {{bytes, path.size}, kind, is_directory, is_unverified, INVALID_INDEX};
    list->count += 1;
    list->directory_count += is_directory ? 1 : 0;
    list->unverified_count += is_unverified ? 1 : 0;
}

// Shows the list. No run of project_git may be under way or wanted, or its list would follow.
static inline void made_list_install(MadeList *made) {
    ProjectGitTables *tables = &app.git_tables;
    ProjectGit *git = &app.projects[app.active_project_index].git;
    ASSERT(git->repository_state == ProjectGitRepositoryState::Open && git->list_job_index == INVALID_INDEX);
    ASSERT(!git->is_list_wanted);
    if (git->changed_list_index != INVALID_INDEX) {
        ProjectGitChangedList *previous = &tables->changed_lists[git->changed_list_index];
        previous->is_released = true;
        if (previous->job_count == 0) {
            arena_destroy(&previous->arena);
            *previous = {};
        }
    }
    tables->last_changed_list_generation += 1;
    made->list->generation = tables->last_changed_list_generation;
    git->changed_list_index = made->list_index;
    app.is_draw_needed = true;
}

// Makes the model hold the changed files of the made list.
static inline void model_read_made_list(const MadeList *made) {
    model_is_truncated = made->list->is_truncated;
    model_change_count = 0;
    model_change_text_size = 0;
    for (uint32_t index = 0; index < made->list->count; index += 1) {
        const GitChangedFile *item = &made->list->items[index];
        model_add_change(item->path, item->kind, item->is_directory);
        // Appended in order: the change just added is the last one.
        model_changes[model_change_count - 1].is_unverified = item->is_unverified;
    }
}

static inline uint32_t used_changed_list_count() {
    uint32_t count = 0;
    for (uint32_t index = 0; index < PROJECT_GIT_CHANGED_LIST_LIMIT; index += 1) {
        count += app.git_tables.changed_lists[index].is_used ? 1 : 0;
    }
    return count;
}

// A repository with one commit, shown with the changes tree, whose changed files the test makes.
static inline void begin_made_changes(const char *name, uint32_t width, uint32_t height, float scale_factor) {
    project_directory = test_path(&files, name);
    CHECK(mkdir(test_c_string(project_directory), 0755) == 0);
    make_file("README.md", "read me\n");
    run_in_project("git init -q -b main . && git add -A && git commit -q -m one");
    String resolved = {};
    CHECK(file_path_resolve(project_directory, &files.arena, &resolved) == FileResult::Ok);
    project_directory = resolved;
    app_begin(width, height, scale_factor, &project_directory, 1);
    model_reset();
    model_change_count = 0;
    model_is_truncated = false;
    app_run_until_idle(&app);
    stop_watch();
    PlatformEvent show = key_event(Key::K, MODIFIER_SHIFT | MODIFIER_COMMAND);
    app_run_frame(&app, &show, 1);
    app_run_until_idle(&app);
    CHECK(panel()->shown_tree == SidePanelTreeKind::Changes && app.focus == Focus::SidePanel);
}
