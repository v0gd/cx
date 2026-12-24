#include <dirent.h>
#include <sys/stat.h>

#include "git/git_file.h"
#include "platform/platform_test.h"
#include "test_app_side_panel_fixture.h"

// The side panel against a model that knows nothing of how the panel is built. The rows of the
// files tree come from a walk of the directory on disk, those of the changes tree from the paths
// the git program lists; what is expanded, selected and active is kept as paths. After every step
// (a press, a key, a scroll event, a resize, a change on disk or in the repository) the rows the
// panel holds and the rows it drew must be the rows of the model.

constexpr uint32_t EXPECTED_ROW_LIMIT = 4096;
constexpr uint64_t EXPECTED_TEXT_SIZE = 4u << 20;
constexpr uint32_t TOGGLED_PATH_LIMIT = 512;
constexpr uint32_t TOGGLED_PATH_SIZE = 512;
constexpr uint32_t TREE_KIND_COUNT = 2;

struct ExpectedRow {
    String path;              // relative to the project directory; of a note, the directory it speaks about
    String name;              // as it is drawn, without the "/" behind a directory
    uint32_t depth;
    uint32_t parent_row;
    bool is_note;             // "more changed files not shown" and its like
    bool is_directory;
    bool is_expanded;
    bool is_whole_directory;  // changes tree: an untracked directory listed as a whole
    String marker;
    ThemeColor marker_color;
    ThemeColor name_color;
    FontStyle name_style;
    String note;
    bool has_mark;
    bool is_active;
};

static ExpectedRow expected_rows[EXPECTED_ROW_LIMIT];
static uint32_t expected_row_count;
static uint8_t expected_text[EXPECTED_TEXT_SIZE];
static uint64_t expected_text_size;

struct PathList {
    uint8_t paths[TOGGLED_PATH_LIMIT][TOGGLED_PATH_SIZE];
    uint32_t sizes[TOGGLED_PATH_LIMIT];
    uint32_t count;
};

// What the user toggled: the expanded directories of the files tree, the collapsed ones of the
// changes tree.
static PathList toggled_paths[TREE_KIND_COUNT];
static uint8_t active_path_bytes[TOGGLED_PATH_SIZE];
static String active_path;

static uint32_t path_list_find(const PathList *list, String path) {
    for (uint32_t index = 0; index < list->count; index += 1) {
        if (string_equals({list->paths[index], list->sizes[index]}, path)) return index;
    }
    return INVALID_INDEX;
}

static void path_list_add(PathList *list, String path) {
    if (path_list_find(list, path) != INVALID_INDEX) return;
    ASSERT(list->count < TOGGLED_PATH_LIMIT && path.size <= TOGGLED_PATH_SIZE);
    memcpy(list->paths[list->count], path.data, path.size);
    list->sizes[list->count] = (uint32_t)path.size;
    list->count += 1;
}

static void path_list_remove(PathList *list, String path) {
    uint32_t index = path_list_find(list, path);
    if (index == INVALID_INDEX) return;
    list->count -= 1;
    memcpy(list->paths[index], list->paths[list->count], TOGGLED_PATH_SIZE);
    list->sizes[index] = list->sizes[list->count];
}

static String expected_copy(String text) {
    ASSERT(text.size <= EXPECTED_TEXT_SIZE - expected_text_size);
    uint8_t *bytes = expected_text + expected_text_size;
    if (text.size > 0) memcpy(bytes, text.data, text.size);
    expected_text_size += text.size;
    return {bytes, text.size};
}

static String expected_join(String directory, String name) {
    uint8_t *bytes = expected_text + expected_text_size;
    String joined = expected_copy(directory);
    if (directory.size > 0) expected_copy(string_literal("/"));
    expected_copy(name);
    joined.data = bytes;
    joined.size = (uint64_t)(expected_text + expected_text_size - bytes);
    return joined;
}

static ExpectedRow *expected_add_row() {
    ASSERT(expected_row_count < EXPECTED_ROW_LIMIT);
    ExpectedRow *row = &expected_rows[expected_row_count];
    *row = {};
    row->parent_row = INVALID_INDEX;
    row->marker_color = ThemeColor::Text;
    row->name_color = ThemeColor::Text;
    row->name_style = FontStyle::Regular;
    expected_row_count += 1;
    return row;
}

// The order of what one directory holds, in both trees: directories first, then names without
// regard to the case of ASCII letters, then by their bytes.
static bool name_stands_before(bool a_is_directory, String a, bool b_is_directory, String b) {
    if (a_is_directory != b_is_directory) return a_is_directory;
    uint64_t common_size = minimum(a.size, b.size);
    for (uint64_t offset = 0; offset < common_size; offset += 1) {
        uint8_t a_byte = a.data[offset] >= 'A' && a.data[offset] <= 'Z' ? (uint8_t)(a.data[offset] + 32) : a.data[offset];
        uint8_t b_byte = b.data[offset] >= 'A' && b.data[offset] <= 'Z' ? (uint8_t)(b.data[offset] + 32) : b.data[offset];
        if (a_byte != b_byte) return a_byte < b_byte;
    }
    if (a.size != b.size) return a.size < b.size;
    return memcmp(a.data, b.data, a.size) < 0;
}

struct ExpectedChild {
    String name;
    bool is_directory;
    uint32_t first_change;   // changes tree: the changes below a directory, or the one of a file
    uint32_t change_count;
    bool has_rows_below;     // changes tree: a directory that is not listed as a whole
};

static void children_sort(ExpectedChild *children, uint32_t count) {
    for (uint32_t index = 1; index < count; index += 1) {
        ExpectedChild child = children[index];
        uint32_t position = index;
        while (position > 0 && name_stands_before(child.is_directory, child.name, children[position - 1].is_directory,
                                                  children[position - 1].name)) {
            children[position] = children[position - 1];
            position -= 1;
        }
        children[position] = child;
    }
}

// What the fixture's .gitignore says: "build/" and "*.log".
static bool name_is_ignored(String name, bool is_directory) {
    if (is_directory && string_equals(name, string_literal("build"))) return true;
    return string_ends_with(name, string_literal(".log"));
}

static const ModelChange *change_of_file(String path) {
    for (uint32_t index = 0; index < model_change_count; index += 1) {
        if (string_equals(model_changes[index].path, path)) return &model_changes[index];
    }
    return nullptr;
}

static bool directory_holds_changes(String path) {
    for (uint32_t index = 0; index < model_change_count; index += 1) {
        String changed = model_changes[index].path;
        if (changed.size > path.size && changed.data[path.size] == '/' && string_starts_with(changed, path)) return true;
    }
    return false;
}

// The rows of the files tree below `directory`, read from disk.
static void expect_files_below(String directory, uint32_t depth, uint32_t parent_row, bool is_parent_ignored) {
    static ExpectedChild all_children[EXPECTED_ROW_LIMIT];
    static uint32_t all_child_count;
    uint32_t first_child = all_child_count;
    uint64_t used_size = files.arena.used_size;
    DIR *stream = opendir(
        test_c_string(directory.size > 0 ? path_join(project_directory, directory, &files.arena) : project_directory));
    arena_rewind(&files.arena, used_size);
    CHECK(stream != nullptr);
    if (stream == nullptr) return;
    for (struct dirent *entry = readdir(stream); entry != nullptr; entry = readdir(stream)) {
        String name = string_from_c_string(entry->d_name);
        bool is_listed = !string_equals(name, string_literal(".")) && !string_equals(name, string_literal("..")) &&
                         !string_equals(name, string_literal(".git"));
        if (!is_listed) continue;
        ASSERT(all_child_count < EXPECTED_ROW_LIMIT);
        all_children[all_child_count] = {expected_copy(name), entry->d_type == DT_DIR, 0, 0, false};
        all_child_count += 1;
    }
    closedir(stream);
    uint32_t child_count = all_child_count - first_child;
    children_sort(all_children + first_child, child_count);
    for (uint32_t index = 0; index < child_count; index += 1) {
        ExpectedChild child = all_children[first_child + index];
        ExpectedRow *row = expected_add_row();
        uint32_t row_index = expected_row_count - 1;
        row->path = expected_join(directory, child.name);
        row->name = child.name;
        row->depth = depth;
        row->parent_row = parent_row;
        row->is_directory = child.is_directory;
        bool is_ignored = is_parent_ignored || name_is_ignored(child.name, child.is_directory);
        const ModelChange *change = change_of_file(row->path);
        if (change != nullptr) {
            row->name_color = change_kind_color(change->kind);
        } else if (is_ignored) {
            row->name_color = ThemeColor::TextDim;
        }
        row->is_active = !child.is_directory && string_equals(row->path, active_path);
        if (row->is_active) row->name_style = FontStyle::Bold;
        if (!child.is_directory) continue;
        row->has_mark = directory_holds_changes(row->path);
        row->is_expanded = path_list_find(&toggled_paths[0], row->path) != INVALID_INDEX;
        row->marker = row->is_expanded ? string_literal("\xE2\x96\xBE") : string_literal("\xE2\x96\xB8");
        row->marker_color = is_ignored ? ThemeColor::TextDim : ThemeColor::Text;
        if (row->is_expanded) expect_files_below(row->path, depth + 1, row_index, is_ignored);
    }
    all_child_count = first_child;
}

static void expect_files_rows() {
    expected_row_count = 0;
    expected_text_size = 0;
    expect_files_below({}, 0, INVALID_INDEX, false);
}

// The name of what the change `index` reaches first below a directory whose path with its "/" is
// `prefix_size` bytes, and whether that is a directory with rows of its own.
static String change_component(uint32_t index, uint64_t prefix_size, bool *is_directory) {
    const ModelChange *change = &model_changes[index];
    String rest = string_slice(change->path, prefix_size, change->path.size);
    uint64_t slash = string_find_byte(rest, '/', 0);
    *is_directory = slash != INVALID_OFFSET && !(change->is_directory && slash + 1 == rest.size);
    if (*is_directory) return string_slice(rest, 0, slash);
    return change->is_directory ? string_slice(rest, 0, rest.size - 1) : rest;
}

static ThemeColor expected_kind_color(GitChangeKind kind) {
    if (kind == GitChangeKind::Added || kind == GitChangeKind::Untracked) return ThemeColor::DiffAddedText;
    if (kind == GitChangeKind::Modified) return ThemeColor::DiffModifiedText;
    return kind == GitChangeKind::Removed ? ThemeColor::DiffRemovedText : ThemeColor::ErrorText;
}

static String expected_kind_marker(GitChangeKind kind) {
    if (kind == GitChangeKind::Added) return string_literal("+");
    if (kind == GitChangeKind::Untracked) return string_literal("?");
    if (kind == GitChangeKind::Modified) return string_literal("~");
    return kind == GitChangeKind::Removed ? string_literal("-") : string_literal("!");
}

// The rows for the changes [first_change, first_change + change_count), which lie below one directory.
static void expect_changes_below(uint32_t first_change, uint32_t change_count, uint64_t prefix_size, uint32_t depth,
                                 uint32_t parent_row) {
    static ExpectedChild all_children[EXPECTED_ROW_LIMIT];
    static uint32_t all_child_count;
    uint32_t first_child = all_child_count;
    for (uint32_t index = first_change; index < first_change + change_count; index += 1) {
        bool is_directory = false;
        String name = change_component(index, prefix_size, &is_directory);
        ExpectedChild *last = all_child_count > first_child ? &all_children[all_child_count - 1] : nullptr;
        if (is_directory && last != nullptr && last->has_rows_below && string_equals(last->name, name)) {
            last->change_count += 1;
            continue;
        }
        ASSERT(all_child_count < EXPECTED_ROW_LIMIT);
        // An untracked directory that git lists as a whole stands among the directories.
        all_children[all_child_count] = {name, is_directory || model_changes[index].is_directory, index, 1, is_directory};
        all_child_count += 1;
    }
    uint32_t child_count = all_child_count - first_child;
    children_sort(all_children + first_child, child_count);
    for (uint32_t child_index = 0; child_index < child_count; child_index += 1) {
        ExpectedChild child = all_children[first_child + child_index];
        const ModelChange *change = &model_changes[child.first_change];
        ExpectedRow *row = expected_add_row();
        uint32_t row_index = expected_row_count - 1;
        row->depth = depth;
        row->parent_row = parent_row;
        if (!child.has_rows_below) {
            row->path = change->path;
            row->name = child.name;
            row->is_whole_directory = change->is_directory;
            row->marker = expected_kind_marker(change->kind);
            row->marker_color = expected_kind_color(change->kind);
            if (change->is_unverified) row->note = string_literal("unverified");
            row->is_active = string_equals(change->path, active_path);
            if (row->is_active) row->name_style = FontStyle::Bold;
            continue;
        }
        // A directory that holds nothing but one directory shares its row with it.
        uint64_t chain_size = prefix_size + child.name.size;
        bool is_collapsed = path_list_find(&toggled_paths[1], string_slice(change->path, 0, chain_size)) != INVALID_INDEX;
        for (;;) {
            bool is_only_directory = true;
            String only_name = {};
            for (uint32_t index = child.first_change; index < child.first_change + child.change_count; index += 1) {
                bool is_directory = false;
                String name = change_component(index, chain_size + 1, &is_directory);
                if (index == child.first_change) only_name = name;
                is_only_directory = is_only_directory && is_directory && string_equals(name, only_name);
            }
            if (!is_only_directory) break;
            chain_size += 1 + only_name.size;
            is_collapsed = is_collapsed ||
                           path_list_find(&toggled_paths[1], string_slice(change->path, 0, chain_size)) != INVALID_INDEX;
        }
        row->path = string_slice(change->path, 0, chain_size);
        row->name = string_slice(change->path, prefix_size, chain_size);
        row->is_directory = true;
        row->is_expanded = !is_collapsed;
        row->marker = is_collapsed ? string_literal("\xE2\x96\xB8") : string_literal("\xE2\x96\xBE");
        if (!is_collapsed)
            expect_changes_below(child.first_change, child.change_count, chain_size + 1, depth + 1, row_index);
    }
    all_child_count = first_child;
}

static void expect_changes_rows() {
    expected_row_count = 0;
    expected_text_size = 0;
    expect_changes_below(0, model_change_count, 0, 0, INVALID_INDEX);
}

static void expect_rows(SidePanelTreeKind kind) {
    if (kind == SidePanelTreeKind::Files) {
        expect_files_rows();
    } else {
        expect_changes_rows();
    }
}

// The row that is selected in each tree, as the model has it: found again by what it shows, and
// by its number when that is gone.
struct ExpectedSelection {
    bool has_row;
    uint32_t row_index;
    uint8_t path[TOGGLED_PATH_SIZE];
    uint32_t path_size;
    bool is_directory;
    bool is_note;
};

static ExpectedSelection selections[TREE_KIND_COUNT];

static void selection_set(SidePanelTreeKind kind, uint32_t row_index) {
    ExpectedSelection *selection = &selections[(uint32_t)kind];
    *selection = {};
    if (row_index >= expected_row_count) return;
    const ExpectedRow *row = &expected_rows[row_index];
    ASSERT(row->path.size <= TOGGLED_PATH_SIZE);
    selection->has_row = true;
    selection->row_index = row_index;
    memcpy(selection->path, row->path.data, row->path.size);
    selection->path_size = (uint32_t)row->path.size;
    selection->is_directory = row->is_directory;
    selection->is_note = row->is_note;
}

// After the rows changed: the selected row is the one with the same path, or the one that stands
// at its number now.
static void selection_follow_rows(SidePanelTreeKind kind) {
    ExpectedSelection *selection = &selections[(uint32_t)kind];
    if (!selection->has_row) return;
    for (uint32_t row_index = 0; row_index < expected_row_count; row_index += 1) {
        const ExpectedRow *row = &expected_rows[row_index];
        bool is_same = string_equals(row->path, {selection->path, selection->path_size}) &&
                       row->is_directory == selection->is_directory && row->is_note == selection->is_note;
        if (!is_same) continue;
        selection->row_index = row_index;
        return;
    }
    selection_set(kind, expected_row_count > 0 ? minimum(selection->row_index, expected_row_count - 1) : INVALID_INDEX);
}

static SidePanelTreeKind shown_kind() {
    return panel()->shown_tree;
}

// The rows the panel holds are the rows of the model: path, depth, directory, parent and state.
static bool rows_equal_expected() {
    SidePanelTreeKind kind = shown_kind();
    uint32_t row_count = 0;
    const SidePanelRow *rows = side_panel_rows(&app, app.active_project_index, kind, &row_count);
    if (row_count != expected_row_count) {
        fprintf(stderr, "the panel has %u rows, the model %u\n", row_count, expected_row_count);
        return false;
    }
    for (uint32_t row_index = 0; row_index < row_count; row_index += 1) {
        const SidePanelRow *row = &rows[row_index];
        const ExpectedRow *expected = &expected_rows[row_index];
        uint8_t path[GIT_PATH_SIZE_LIMIT];
        uint64_t path_size = 0;
        bool has_path = side_panel_row_path(&app, app.active_project_index, kind, row_index, path, sizeof(path), &path_size);
        bool is_equal = has_path && string_equals({path, path_size}, expected->path) && row->depth == expected->depth &&
                        row->parent_row == expected->parent_row && row->is_directory == expected->is_directory &&
                        row->is_expanded == expected->is_expanded &&
                        (row->kind != SidePanelRowKind::Item) == expected->is_note;
        if (!is_equal) {
            fprintf(stderr, "row %u is %.*s (depth %u, parent %u, expanded %u), the model has %.*s (%u, %u, %u)\n",
                    row_index, (int)path_size, (const char *)path, row->depth, row->parent_row, (uint32_t)row->is_expanded,
                    (int)expected->path.size, (const char *)expected->path.data, expected->depth, expected->parent_row,
                    (uint32_t)expected->is_expanded);
            return false;
        }
    }
    return true;
}

// Every glyph that is drawn where the list is lies inside the list: nothing of a row reaches
// over the buttons, the divider or the status line.
static bool list_glyphs_are_clipped(Rectangle rows_rectangle) {
    Rectangle side = app.layout.side_panel;
    for (uint64_t batch_index = 0; batch_index < app.draw_list.batches.count; batch_index += 1) {
        const DrawBatch *batch = &app.draw_list.batches.items[batch_index];
        Rectangle clip = batch->clip;
        bool is_inside = clip.x >= rows_rectangle.x && clip.y >= rows_rectangle.y &&
                         clip.x + clip.width <= rows_rectangle.x + rows_rectangle.width &&
                         clip.y + clip.height <= rows_rectangle.y + rows_rectangle.height;
        for (uint32_t offset = 0; offset < batch->instance_count && !is_inside; offset += 1) {
            const DrawInstance *instance = &app.draw_list.instances.items[batch->first_instance + offset];
            if (instance->kind == DrawKind::Rectangle) continue;
            float center_x = instance->x + instance->width / 2.0f;
            float center_y = instance->y + instance->height / 2.0f;
            bool is_in_list = center_x < side.x + side.width && center_y >= rows_rectangle.y &&
                              center_y < rows_rectangle.y + rows_rectangle.height;
            if (is_in_list) return false;
        }
    }
    return true;
}

// The rows in view are drawn as the model says: marker, name, "/", note and mark at their cells
// in their colors and styles, the selected row and the active row marked, and no other glyph.
static bool drawn_rows_equal_expected() {
    const UiMetrics *metrics = &app.ui.metrics;
    SidePanelTreeKind kind = shown_kind();
    ListView view = list_view(expected_row_count);
    const ExpectedSelection *selection = &selections[(uint32_t)kind];
    uint32_t expected_glyph_count = 0;
    bool is_exact = true;
    float first_y = 0.0f;
    float end_y = 0.0f;
    for (uint32_t row_index = 0; row_index < expected_row_count; row_index += 1) {
        if (!row_is_in_view(&view, row_index)) continue;
        const ExpectedRow *row = &expected_rows[row_index];
        float y = row_y(&view, row_index);
        if (end_y == 0.0f) first_y = y;
        end_y = y + view.row_height;
        uint32_t indent_limit =
            view.cell_count > SIDE_PANEL_NAME_CELL_MINIMUM + 2 ? view.cell_count - SIDE_PANEL_NAME_CELL_MINIMUM - 2 : 0;
        uint32_t indent = minimum(row->depth * SIDE_PANEL_INDENT_CELL_COUNT, minimum(indent_limit, view.cell_count / 2));
        float x = view.rows.x + floorf(metrics->cell_width / 2.0f) + (float)indent * metrics->cell_width;
        float text_y = y + metrics->padding_y;
        bool has_suffix = row->is_directory || row->is_whole_directory;
        uint32_t name_cell_count = text_cell_count(row->name) + (has_suffix ? 1 : 0);
        Rectangle rectangle = {view.rows.x, y, view.rows.width, view.row_height};
        bool is_selected = selection->has_row && selection->row_index == row_index;
        if (is_selected != has_rectangle(rectangle, theme_color(ThemeColor::ListRowBackgroundSelected))) {
            fprintf(stderr, "row %u: the background of the selected row is %s\n", row_index,
                    is_selected ? "missing" : "drawn");
            return false;
        }
        float bar_width = maximum(floorf(metrics->cell_width / 4.0f), 2.0f * metrics->border);
        if (row->is_active != has_rectangle({rectangle.x, y, bar_width, view.row_height}, theme_color(ThemeColor::Accent))) {
            fprintf(stderr, "row %u: the bar of the active row is %s\n", row_index, row->is_active ? "missing" : "drawn");
            return false;
        }
        if (view.cell_count < indent + 3 || name_cell_count > view.cell_count - indent - 2) {
            is_exact = false;
            continue;
        }
        uint32_t name_cell_limit = view.cell_count - indent - 2;
        if (row->marker.size > 0) {
            if (!has_text(x, text_y, row->marker, FontStyle::Regular, theme_color(row->marker_color),
                          &expected_glyph_count)) {
                fprintf(stderr, "row %u: the marker is not drawn\n", row_index);
                return false;
            }
        }
        float name_x = x + 2.0f * metrics->cell_width;
        Color name_color = theme_color(row->name_color);
        bool is_name_drawn = has_text(name_x, text_y, row->name, row->name_style, name_color, &expected_glyph_count);
        if (is_name_drawn && has_suffix) {
            is_name_drawn = has_text(name_x + (float)(name_cell_count - 1) * metrics->cell_width, text_y,
                                     string_literal("/"), row->name_style, name_color, &expected_glyph_count);
        }
        if (!is_name_drawn) {
            fprintf(stderr, "row %u is not drawn as %.*s\n", row_index, (int)row->name.size, (const char *)row->name.data);
            return false;
        }
        uint32_t used_cell_count = name_cell_count;
        uint32_t note_cell_count = text_cell_count(row->note);
        if (note_cell_count > 0 && used_cell_count + 1 + note_cell_count <= name_cell_limit) {
            if (!has_text(name_x + (float)(used_cell_count + 1) * metrics->cell_width, text_y, row->note, FontStyle::Italic,
                          theme_color(ThemeColor::TextDim), &expected_glyph_count)) {
                return false;
            }
            used_cell_count += 1 + note_cell_count;
        }
        float mark_size = maximum(floorf(metrics->cell_width / 2.0f), 2.0f * metrics->border);
        Rectangle mark = {name_x + (float)(used_cell_count + 1) * metrics->cell_width,
                          y + floorf((view.row_height - mark_size) / 2.0f), mark_size, mark_size};
        bool is_mark_expected = row->has_mark && used_cell_count + 2 <= name_cell_limit;
        if (is_mark_expected != has_rectangle(mark, theme_color(ThemeColor::DiffModifiedMarker))) {
            fprintf(stderr, "row %u: the mark of changed files is %s\n", row_index, is_mark_expected ? "missing" : "drawn");
            return false;
        }
    }
    if (!list_glyphs_are_clipped(view.rows)) {
        fprintf(stderr, "a glyph of the list is drawn outside its clip\n");
        return false;
    }
    if (!is_exact) return true;
    uint32_t glyph_count = glyph_count_in({view.rows.x, first_y, view.rows.width, end_y - first_y});
    if (glyph_count != expected_glyph_count) {
        fprintf(stderr, "%u glyphs are drawn in the rows, the model has %u\n", glyph_count, expected_glyph_count);
    }
    return glyph_count == expected_glyph_count;
}

static bool selection_equals_expected() {
    SidePanelTreeKind kind = shown_kind();
    const ExpectedSelection *selection = &selections[(uint32_t)kind];
    uint32_t selected_row = shown_tree()->selected_row;
    bool is_equal = selection->has_row ? selected_row == selection->row_index : selected_row >= expected_row_count;
    if (!is_equal) {
        fprintf(stderr, "row %u is selected, the model has %u\n", selected_row,
                selection->has_row ? selection->row_index : INVALID_INDEX);
    }
    return is_equal;
}

static bool is_panel_focused;
// A press gave the panel the focus it has: it goes back once the pointer is over the panel no more.
static bool is_focus_from_press;
// What the files tree saw as the active tab's file last, and whether it still has to go there.
static uint8_t seen_active_bytes[TOGGLED_PATH_SIZE];
static String seen_active_path;
static bool is_reveal_pending;

static void active_path_set(String path) {
    ASSERT(path.size <= TOGGLED_PATH_SIZE);
    memcpy(active_path_bytes, path.data, path.size);
    active_path = {active_path_bytes, path.size};
}

static bool path_is_listed_file(String path) {
    struct stat status;
    uint64_t used_size = files.arena.used_size;
    bool is_file =
        lstat(test_c_string(path_join(project_directory, path, &files.arena)), &status) == 0 && !S_ISDIR(status.st_mode);
    arena_rewind(&files.arena, used_size);
    for (uint64_t start = 0; is_file && start < path.size;) {
        uint64_t slash = string_find_byte(path, '/', start);
        if (slash == INVALID_OFFSET) break;
        if (name_is_ignored(string_slice(path, start, slash), true)) return false;
        start = slash + 1;
    }
    return is_file;
}

// What the files tree does when it is shown and another file became the active tab's: it expands
// the directories above the file and selects its row.
static void model_follow_active_file() {
    if (shown_kind() != SidePanelTreeKind::Files) return;
    if (!string_equals(seen_active_path, active_path)) {
        memcpy(seen_active_bytes, active_path.data, active_path.size);
        seen_active_path = {seen_active_bytes, active_path.size};
        is_reveal_pending = active_path.size > 0;
    }
    if (!is_reveal_pending || !path_is_listed_file(active_path)) return;
    is_reveal_pending = false;
    for (uint64_t slash = string_find_byte(active_path, '/', 0); slash != INVALID_OFFSET;
         slash = string_find_byte(active_path, '/', slash + 1)) {
        path_list_add(&toggled_paths[0], string_slice(active_path, 0, slash));
    }
    expect_files_rows();
    for (uint32_t row_index = 0; row_index < expected_row_count; row_index += 1) {
        if (string_equals(expected_rows[row_index].path, active_path)) selection_set(SidePanelTreeKind::Files, row_index);
    }
}

static void model_toggle(SidePanelTreeKind kind, uint32_t row_index) {
    const ExpectedRow *row = &expected_rows[row_index];
    PathList *list = &toggled_paths[(uint32_t)kind];
    if (kind == SidePanelTreeKind::Files) {
        if (row->is_expanded) {
            path_list_remove(list, row->path);
        } else {
            path_list_add(list, row->path);
        }
        return;
    }
    if (row->is_expanded) {
        path_list_add(list, row->path);
        return;
    }
    uint64_t name_offset = row->parent_row != INVALID_INDEX ? expected_rows[row->parent_row].path.size + 1 : 0;
    for (uint64_t size = name_offset + 1; size <= row->path.size; size += 1) {
        if (size == row->path.size || row->path.data[size] == '/') path_list_remove(list, string_slice(row->path, 0, size));
    }
}

// What a press or Return does to a row. The file that Return opens gets the focus with it.
static void model_activate(SidePanelTreeKind kind, uint32_t row_index, bool is_return) {
    const ExpectedRow *row = &expected_rows[row_index];
    if (row->is_note) return;
    if (row->is_directory) {
        model_toggle(kind, row_index);
    } else if (!row->is_whole_directory) {
        active_path_set(row->path);
        if (is_return) is_panel_focused = false;
    }
}

static void model_press(uint32_t row_index) {
    SidePanelTreeKind kind = shown_kind();
    selection_set(kind, row_index);
    is_panel_focused = true;
    is_focus_from_press = true;
    is_reveal_pending = false;
    model_activate(kind, row_index, false);
}

static uint32_t page_row_count() {
    Rectangle list = list_rectangle();
    float count = floorf(list.height / app.ui.metrics.row_height);
    return count >= 2.0f ? (uint32_t)count - 1 : 1;
}

// A key while the panel has the focus.
static void model_key(Key key) {
    SidePanelTreeKind kind = shown_kind();
    is_reveal_pending = false;
    if (key == Key::Escape) {
        is_panel_focused = false;
        return;
    }
    const ExpectedSelection *selection = &selections[(uint32_t)kind];
    int64_t row_count = expected_row_count;
    int64_t selected = selection->has_row ? (int64_t)selection->row_index : -1;
    const ExpectedRow *row = selected >= 0 ? &expected_rows[selected] : nullptr;
    int64_t wanted = selected;
    if (key == Key::Up) wanted = selected - 1;
    if (key == Key::Down) wanted = selected + 1;
    if (key == Key::PageUp) wanted = selected - page_row_count();
    if (key == Key::PageDown) wanted = selected + page_row_count();
    if (key == Key::Home) wanted = 0;
    if (key == Key::End) wanted = row_count - 1;
    if (key == Key::Right && row != nullptr && row->is_directory) {
        if (!row->is_expanded) {
            model_toggle(kind, (uint32_t)selected);
        } else if (selected + 1 < row_count && expected_rows[selected + 1].parent_row == (uint32_t)selected) {
            wanted = selected + 1;
        }
    }
    if (key == Key::Left && row != nullptr) {
        if (row->is_directory && row->is_expanded) {
            model_toggle(kind, (uint32_t)selected);
        } else if (row->parent_row != INVALID_INDEX) {
            wanted = row->parent_row;
        }
    }
    if (key == Key::Return && row != nullptr) model_activate(kind, (uint32_t)selected, true);
    if (row_count == 0) return;
    wanted = clamp<int64_t>(wanted, 0, row_count - 1);
    if (wanted == selected) return;
    selection_set(kind, (uint32_t)wanted);
    // The row of a file that a key reached is shown, held or not: the model is asked when the
    // application is idle, which is behind the rest of a held key.
    const ExpectedRow *reached = &expected_rows[wanted];
    if (!reached->is_note && !reached->is_directory && !reached->is_whole_directory) active_path_set(reached->path);
}

static String active_relative_file() {
    uint32_t document_index = active_document();
    if (document_index == INVALID_INDEX) return {};
    String path = app_document_path(&app, document_index);
    if (path.size <= project_directory.size || !path_is_inside(project_directory, path)) return {};
    return path_relative_to(project_directory, path);
}

// Everything the model knows is what the panel shows.
static bool state_equals_expected() {
    run_idle();
    // Where the platform reported the pointer last, against where the panel lies now.
    bool is_pointer_over_panel =
        app.ui.is_pointer_inside && rectangle_contains(app.layout.side_panel, app.ui.pointer_x, app.ui.pointer_y);
    if (is_focus_from_press && !is_pointer_over_panel) is_panel_focused = false;
    model_follow_active_file();
    SidePanelTreeKind kind = shown_kind();
    expect_rows(kind);
    selection_follow_rows(kind);
    if (is_panel_focused && !selections[(uint32_t)kind].has_row && expected_row_count > 0) selection_set(kind, 0);
    bool is_equal = rows_equal_expected() && selection_equals_expected() && drawn_rows_equal_expected();
    if ((app.focus == Focus::SidePanel) != is_panel_focused) {
        fprintf(stderr, "the focus is %u\n", (uint32_t)app.focus);
        is_equal = false;
    }
    if (!string_equals(active_relative_file(), active_path)) {
        String path = active_relative_file();
        fprintf(stderr, "the active tab shows %.*s, the model has %.*s\n", (int)path.size, (const char *)path.data,
                (int)active_path.size, (const char *)active_path.data);
        is_equal = false;
    }
    return is_equal;
}

static bool selected_row_is_in_view() {
    uint32_t selected_row = shown_tree()->selected_row;
    if (selected_row >= expected_row_count) return true;
    ListView view = list_view(expected_row_count);
    return view.list.height < view.row_height || row_is_in_view(&view, selected_row);
}

// Lists the files and the changed files again, as the watch has them listed when it reports
// `directory`, and reads what the git program says.
static void follow_disk(const char *directory) {
    uint32_t project_index = app.active_project_index;
    platform_test_add_watch_change(app.projects[project_index].watch_id, string_from_c_string(directory), false);
    PlatformEvent events[16];
    uint32_t event_count = platform_wait_events(events, 16, 0.0);
    app_run_frame(&app, events, event_count);
    project_git_request_check(&app, project_index);
    project_git_request_changed_files(&app, project_index);
    app_run_until_idle(&app);
    project_files_rebuild(&app, project_index);
    app_run_until_idle(&app);
    CHECK(!project_git_changed_files(&app, project_index).is_listing && !side_panel_is_deriving(&app, project_index));
    if (app.projects[project_index].git.repository_state == ProjectGitRepositoryState::Open) model_read_changes();
}

static void model_begin() {
    memset((void *)toggled_paths, 0, sizeof(toggled_paths));
    memset((void *)selections, 0, sizeof(selections));
    active_path = {};
    seen_active_path = {};
    is_reveal_pending = false;
    is_panel_focused = false;
    is_focus_from_press = false;
    model_change_count = 0;
    expected_row_count = 0;
}

static uint64_t random_state;

static uint32_t random_below(uint32_t limit) {
    random_state ^= random_state << 13;
    random_state ^= random_state >> 7;
    random_state ^= random_state << 17;
    return (uint32_t)((random_state >> 11) % limit);
}

// A repository with one commit whose names try the drawing: spaces, wide clusters, a combining
// mark, a newline, names that differ in case from their neighbours, ignored entries.
static void make_model_repository(const char *name) {
    project_directory = test_path(&files, name);
    CHECK(mkdir(test_c_string(project_directory), 0755) == 0);
    const char *directories[] = {"docs",     "docs/deep", "docs/deep/er", "src",          "src/app",
                                 "src/base", "Tests",     "build",        "build/objects"};
    for (const char *directory : directories) make_directory(directory);
    make_file(".gitignore", "build/\n*.log\n");
    make_file("CMakeLists.txt", "project(x)\n");
    make_file("README.md", "# x\n");
    make_file("a name with spaces.txt", "spaces\n");
    make_file("\xE6\xBC\xA2\xE5\xAD\x97 wide.md", "wide\n");
    make_file("e\xCC\x81"
              "cole.txt",
              "combining\n");
    make_file("new\nline.txt", "newline\n");
    make_file("trace.log", "ignored\n");
    make_file("docs/deep/er/notes.md", "notes\n");
    make_file("src/main.cpp", "int main() {}\n");
    make_file("src/_private.h", "// private\n");
    make_file("src/app/app.cpp", "// app\n");
    make_file("src/app/App.h", "// app\n");
    make_file("src/base/base.h", "// base\n");
    make_file("Tests/test_app.cpp", "// test\n");
    make_file("build/cx", "binary\n");
    make_file("build/objects/a.o", "object\n");
    run_in_project("git init -q -b main . && git add -A && git commit -q -m one");
    String resolved = {};
    CHECK(file_path_resolve(project_directory, &files.arena, &resolved) == FileResult::Ok);
    project_directory = resolved;
}

static void send_key(Key key, uint8_t modifiers, bool is_repeat = false) {
    PlatformEvent event = key_event(key, modifiers);
    event.is_repeat = is_repeat;
    CHECK(app_event_capacity(&app) > 0);
    app_run_frame(&app, &event, 1);
    app_run_until_idle(&app);
}

static void show_tree(SidePanelTreeKind kind) {
    send_key(kind == SidePanelTreeKind::Files ? Key::E : Key::K, MODIFIER_SHIFT | MODIFIER_COMMAND);
    is_panel_focused = true;
    is_focus_from_press = false;
}

static void drag_divider(uint32_t cell_count) {
    run_idle();
    Rectangle divider = app.layout.side_panel_divider;
    float x = divider.x + divider.width / 2.0f;
    float y = divider.y + divider.height / 2.0f;
    float wanted_x = app.layout.side_panel.x + (float)cell_count * app.ui.metrics.cell_width + divider.width / 2.0f;
    send_pointer(PlatformEventKind::PointerMove, x, y);
    send_pointer(PlatformEventKind::PointerPress, x, y);
    send_pointer(PlatformEventKind::PointerMove, wanted_x, y);
    send_pointer(PlatformEventKind::PointerRelease, wanted_x, y);
    app_run_until_idle(&app);
}

static void resize_window(uint32_t width, uint32_t height, float scale_factor) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::WindowResize;
    event.width = width;
    event.height = height;
    event.scale_factor = scale_factor;
    app_run_frame(&app, &event, 1);
    app_run_until_idle(&app);
}

// A row that is whole in view, or INVALID_INDEX when there is none.
static uint32_t random_row_in_view() {
    ListView view = list_view(expected_row_count);
    uint32_t in_view_count = 0;
    uint32_t chosen_row = INVALID_INDEX;
    for (uint32_t row_index = 0; row_index < expected_row_count; row_index += 1) {
        if (!row_is_in_view(&view, row_index)) continue;
        in_view_count += 1;
        if (random_below(in_view_count) == 0) chosen_row = row_index;
    }
    return chosen_row;
}

static const char *const RANDOM_DIRECTORIES[] = {"",        "docs",  "docs/deep/er", "src",
                                                 "src/app", "Tests", "fresh",        "fresh/Inner"};
static const char *const RANDOM_NAMES[] = {"Alpha.txt", "beta file.c", "Gamma.md",  "\xE6\xBC\xA2.md", "_under.h",
                                           "ZED.log",   "zeta.cpp",    "README.md", "main.cpp",        "new\nline.txt"};

// Writes or removes a file, or lets the git program change the repository, and has the editor follow.
static void random_change_on_disk() {
    char path[256];
    const char *directory = RANDOM_DIRECTORIES[random_below(8)];
    snprintf(path, sizeof(path), "%s%s%s", directory, directory[0] != 0 ? "/" : "", RANDOM_NAMES[random_below(10)]);
    uint32_t kind = random_below(8);
    uint64_t used_size = files.arena.used_size;
    if (kind < 4) {
        char command[512];
        snprintf(command, sizeof(command), "mkdir -p './%s'", directory);
        run_in_project(command);
        char content[64];
        snprintf(content, sizeof(content), "content %u\n", random_below(1000));
        make_file(path, content);
    } else if (kind < 6) {
        unlink(test_c_string(join(project_directory, path)));
    } else if (kind == 6) {
        run_in_project("git add -A");
    } else {
        run_in_project("git add -A && git commit -q --allow-empty -m more");
    }
    arena_rewind(&files.arena, used_size);
    follow_disk(kind < 6 ? directory : ".git");
}

static void random_step() {
    SidePanelTreeKind kind = shown_kind();
    uint32_t choice = random_below(27);
    static const Key KEYS[] = {Key::Up,  Key::Down, Key::Down,  Key::PageUp, Key::PageDown, Key::Home,
                               Key::End, Key::Left, Key::Right, Key::Right,  Key::Return,   Key::Escape};
    if (choice < 5) {
        uint32_t row_index = random_row_in_view();
        if (row_index == INVALID_INDEX) return;
        press_row(row_index);
        model_press(row_index);
        CHECK(state_equals_expected());
    } else if (choice < 14) {
        Key key = KEYS[random_below(12)];
        if (!is_panel_focused) show_tree(kind);
        CHECK(state_equals_expected());
        send_key(key, 0, random_below(3) == 0);
        model_key(key);
        CHECK(state_equals_expected());
        CHECK(key == Key::Escape || selected_row_is_in_view());
    } else if (choice < 16) {
        float delta_y = (float)random_below(1200) - 600.0f;
        double scroll_y = shown_tree()->scroll_y;
        scroll_list(delta_y);
        if (shown_tree()->scroll_y != scroll_y) is_reveal_pending = false;
        CHECK(state_equals_expected());
    } else if (choice < 18) {
        show_tree(kind == SidePanelTreeKind::Files ? SidePanelTreeKind::Changes : SidePanelTreeKind::Files);
        CHECK(state_equals_expected());
    } else if (choice == 18) {
        drag_divider(10 + random_below(70));
        CHECK(state_equals_expected());
    } else if (choice == 19) {
        static const uint32_t SIZES[][2] = {{1400, 900}, {900, 500}, {2000, 1200}, {700, 260}};
        uint32_t size = random_below(4);
        resize_window(SIZES[size][0], SIZES[size][1], random_below(2) == 0 ? 1.0f : 2.0f);
        CHECK(state_equals_expected());
    } else if (choice < 24) {
        random_change_on_disk();
        CHECK(state_equals_expected());
    } else if (choice < 26) {
        // The pointer goes anywhere in the window, also to where no control is.
        Rectangle window = app.layout.window;
        send_pointer(PlatformEventKind::PointerMove, (float)random_below((uint32_t)window.width),
                     (float)random_below((uint32_t)window.height));
        CHECK(state_equals_expected());
    } else {
        send_pointer(PlatformEventKind::PointerLeave, 0.0f, 0.0f);
        CHECK(state_equals_expected());
    }
}

static void test_random_steps(uint64_t seed, uint32_t step_count) {
    char name[64];
    snprintf(name, sizeof(name), "random-%llu", (unsigned long long)seed);
    make_model_repository(name);
    app_begin(1400, 900, 2.0f, &project_directory, 1);
    model_begin();
    random_state = seed * 0x9E3779B97F4A7C15ull + 1;
    follow_disk("");
    CHECK(state_equals_expected() && expected_row_count == 12);
    for (uint32_t step = 0; step < step_count; step += 1) {
        uint64_t failure_count = test_failure_count;
        random_step();
        if (test_failure_count != failure_count) {
            fprintf(stderr, "seed %llu failed at step %u\n", (unsigned long long)seed, step);
            break;
        }
    }
    app_end();
}

int main() {
    app_tests_begin();
    test_git_environment_set(files.user_directory);
    for (uint64_t seed = 1; seed <= 6; seed += 1) test_random_steps(seed, 200);
    test_files_end(&files);
    return test_finish("app_side_panel_model");
}
