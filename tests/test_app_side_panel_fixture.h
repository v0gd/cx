#pragma once

#include <time.h>

#include "app_test_helpers.h"
#include "test_git_fixture.h"
#include "text/unicode.h"

// What the tests of the side panel share: a project directory on disk, the model of the files
// tree, and the rows read back from the panel's state and from the draw list.
//
// The model is a naive walk of the index: every directory asks a plain list of expanded paths, by
// its whole path, whether it is expanded. How a path differs from the base is what the git program
// says (model_read_changes); a project without a repository has no changes.

static String project_directory;

static inline void make_directory(const char *relative_path) {
    CHECK(mkdir(test_c_string(join(project_directory, relative_path)), 0755) == 0);
}

static inline void make_file(const char *relative_path, const char *content) {
    CHECK(test_file_write(join(project_directory, relative_path), string_from_c_string(content)));
}

static inline SidePanel *panel() {
    return &app.projects[app.active_project_index].side_panel;
}

static inline SidePanelTree *files_tree() {
    return &panel()->trees[(uint32_t)SidePanelTreeKind::Files];
}

static inline SidePanelTree *changes_tree() {
    return &panel()->trees[(uint32_t)SidePanelTreeKind::Changes];
}

static inline SidePanelTree *shown_tree() {
    return &panel()->trees[(uint32_t)panel()->shown_tree];
}

static inline const ProjectFileIndex *files_index() {
    return project_files_index(&app, app.active_project_index);
}

// Lists the project again and waits until the panel shows the new index.
static inline void rebuild_and_wait() {
    project_files_rebuild(&app, app.active_project_index);
    app_run_until_idle(&app);
    CHECK(!side_panel_is_deriving(&app, app.active_project_index));
}

constexpr uint32_t MODEL_ROW_LIMIT = 4096;
constexpr uint32_t MODEL_PATH_LIMIT = 256;
constexpr uint32_t MODEL_PATH_SIZE_LIMIT = 512;

struct ModelRow {
    uint32_t item_index;
    uint32_t parent_row;
    uint32_t depth;
    SidePanelRowKind kind;
    bool is_directory;
    bool is_expanded;
    bool is_ignored;
};

struct Model {
    uint8_t expanded[MODEL_PATH_LIMIT][MODEL_PATH_SIZE_LIMIT];
    uint32_t expanded_sizes[MODEL_PATH_LIMIT];
    uint32_t expanded_count;
    ModelRow rows[MODEL_ROW_LIMIT];
    uint32_t row_count;
};

static Model model;

static inline uint32_t model_find_expanded(String path) {
    for (uint32_t index = 0; index < model.expanded_count; index += 1) {
        if (string_equals({model.expanded[index], model.expanded_sizes[index]}, path)) return index;
    }
    return INVALID_INDEX;
}

static inline void model_expand(String path) {
    if (model_find_expanded(path) != INVALID_INDEX) return;
    ASSERT(model.expanded_count < MODEL_PATH_LIMIT && path.size <= MODEL_PATH_SIZE_LIMIT);
    memcpy(model.expanded[model.expanded_count], path.data, path.size);
    model.expanded_sizes[model.expanded_count] = (uint32_t)path.size;
    model.expanded_count += 1;
}

static inline void model_collapse(String path) {
    uint32_t index = model_find_expanded(path);
    if (index == INVALID_INDEX) return;
    model.expanded_count -= 1;
    memcpy(model.expanded[index], model.expanded[model.expanded_count], MODEL_PATH_SIZE_LIMIT);
    model.expanded_sizes[index] = model.expanded_sizes[model.expanded_count];
}

static inline void model_add_row(uint32_t item_index, uint32_t parent_row, uint32_t depth, SidePanelRowKind kind,
                                 bool is_directory, bool is_expanded, bool is_ignored) {
    ASSERT(model.row_count < MODEL_ROW_LIMIT);
    model.rows[model.row_count] = {item_index, parent_row, depth, kind, is_directory, is_expanded, is_ignored};
    model.row_count += 1;
}

static inline void model_walk(const ProjectFileIndex *index, uint32_t directory_index, uint32_t directory_row,
                              uint32_t depth) {
    uint8_t path[PROJECT_FILE_PATH_SIZE_LIMIT];
    for (uint32_t child = project_file_index_first_child(index, directory_index); child != INVALID_INDEX;
         child = project_file_index_next_sibling(index, child)) {
        const ProjectFileEntry *entry = &index->entries[child];
        bool is_directory = entry->kind == ProjectFileKind::Directory;
        uint64_t path_size = 0;
        CHECK(project_file_index_path(index, child, path, sizeof(path), &path_size));
        bool is_in_set = is_directory && model_find_expanded({path, path_size}) != INVALID_INDEX;
        SidePanelRowKind below = SidePanelRowKind::Item;
        if (is_in_set && !entry->is_listed) {
            if (entry->is_unreadable) {
                below = SidePanelRowKind::Unreadable;
            } else if (entry->is_truncated) {
                below = SidePanelRowKind::MoreEntries;
            } else if (entry->is_ignored) {
                bool is_requested = project_files_is_directory_requested(&app, app.active_project_index, {path, path_size});
                if (is_requested) below = SidePanelRowKind::Listing;
            } else if (!index->is_complete) {
                below = SidePanelRowKind::Listing;
            }
        }
        bool is_expanded = is_in_set && (entry->is_listed || below != SidePanelRowKind::Item);
        uint32_t row = model.row_count;
        model_add_row(child, directory_row, depth, SidePanelRowKind::Item, is_directory, is_expanded, entry->is_ignored);
        if (is_expanded && entry->is_listed) {
            model_walk(index, child, row, depth + 1);
            if (entry->is_truncated) {
                model_add_row(entry->end_index - 1, row, depth + 1, SidePanelRowKind::MoreEntries, false, false, false);
            }
        } else if (below != SidePanelRowKind::Item) {
            model_add_row(child, row, depth + 1, below, false, false, false);
        }
    }
}

static inline void model_derive_rows(const ProjectFileIndex *index) {
    model.row_count = 0;
    if (index->entry_count == 0) return;
    model_walk(index, PROJECT_FILE_ROOT_INDEX, INVALID_INDEX, 0);
    const ProjectFileEntry *root = &index->entries[PROJECT_FILE_ROOT_INDEX];
    uint32_t last_item = index->entry_count - 1;
    if (index->is_truncated) {
        model_add_row(last_item, INVALID_INDEX, 0, SidePanelRowKind::MoreEntries, false, false, false);
    } else if (root->is_unreadable) {
        model_add_row(last_item, INVALID_INDEX, 0, SidePanelRowKind::Unreadable, false, false, false);
    } else if (!index->is_complete) {
        model_add_row(last_item, INVALID_INDEX, 0, SidePanelRowKind::Listing, false, false, false);
    }
}

// The rows of the panel are the rows of the model.
static inline bool rows_equal_model() {
    uint32_t row_count = 0;
    const SidePanelRow *rows = side_panel_rows(&app, app.active_project_index, SidePanelTreeKind::Files, &row_count);
    if (row_count != model.row_count) {
        fprintf(stderr, "the panel has %u rows, the model %u\n", row_count, model.row_count);
        return false;
    }
    for (uint32_t index = 0; index < row_count; index += 1) {
        const SidePanelRow *row = &rows[index];
        const ModelRow *expected = &model.rows[index];
        bool is_equal = row->item_index == expected->item_index && row->parent_row == expected->parent_row &&
                        row->depth == expected->depth && row->kind == expected->kind &&
                        row->is_directory == expected->is_directory && row->is_expanded == expected->is_expanded;
        if (!is_equal) {
            fprintf(stderr, "row %u differs: item %u/%u depth %u/%u kind %u/%u expanded %u/%u\n", index, row->item_index,
                    expected->item_index, row->depth, expected->depth, (uint32_t)row->kind, (uint32_t)expected->kind,
                    (uint32_t)row->is_expanded, (uint32_t)expected->is_expanded);
            return false;
        }
    }
    return true;
}

static inline bool color_equals(Color a, Color b) {
    return a.red == b.red && a.green == b.green && a.blue == b.blue && a.alpha == b.alpha;
}

static inline Color theme_color(ThemeColor color) {
    return app.theme.colors[(uint32_t)color];
}

// The changed files of the project directory as `git status` tells them, ascending by path as
// unsigned bytes; paths relative to the project directory.
constexpr uint32_t MODEL_CHANGE_LIMIT = 1u << 17;

struct ModelChange {
    String path;
    GitChangeKind kind;
    bool is_directory;    // an untracked directory that is listed as a whole; its path ends in "/"
    bool is_unverified;   // only a list a test makes says so
};

static ModelChange model_changes[MODEL_CHANGE_LIMIT];
static uint32_t model_change_count;
static uint8_t model_change_text[8u << 20];
static uint64_t model_change_text_size;

// Adds a change at its place in the order; the path is copied.
static inline void model_add_change(String path, GitChangeKind kind, bool is_directory) {
    ASSERT(model_change_count < MODEL_CHANGE_LIMIT && path.size <= sizeof(model_change_text) - model_change_text_size);
    memcpy(model_change_text + model_change_text_size, path.data, path.size);
    path.data = model_change_text + model_change_text_size;
    model_change_text_size += path.size;
    uint32_t index = model_change_count;
    while (index > 0 && string_compare(model_changes[index - 1].path, path) > 0) {
        model_changes[index] = model_changes[index - 1];
        index -= 1;
    }
    model_changes[index] = {path, kind, is_directory, false};
    model_change_count += 1;
}

// Runs a shell command in the project directory that must succeed.
static inline void run_in_project(const char *command) {
    uint64_t used_size = files.arena.used_size;
    test_git_run(&files.arena, project_directory, "%s", command);
    arena_rewind(&files.arena, used_size);
}

// Reads what `git status` says about the project directory, which lies in a work tree whose base
// is HEAD. A path of the base whose file is gone counts as removed whatever the git index says.
static inline void model_read_changes() {
    model_change_count = 0;
    model_change_text_size = 0;
    uint64_t used_size = files.arena.used_size;
    String prefix = test_git_run(&files.arena, project_directory, "git rev-parse --show-prefix");
    String output = {};
    int32_t status = test_git_command_run(&files.arena, project_directory,
                                          string_literal("git status --porcelain=v1 -z --untracked-files=all -- ."),
                                          TEST_GIT_OUTPUT_CAPACITY, &output);
    CHECK(status == 0);
    uint64_t offset = 0;
    while (offset + 3 < output.size) {
        uint8_t index_state = output.data[offset];
        uint8_t tree_state = output.data[offset + 1];
        uint64_t end_offset = string_find_byte(output, 0, offset + 3);
        ASSERT(end_offset != INVALID_OFFSET && index_state != 'R' && index_state != 'C');
        String path = string_slice(output, offset + 3, end_offset);
        ASSERT(string_starts_with(path, prefix));
        path = string_slice(path, prefix.size, path.size);
        offset = end_offset + 1;
        bool is_conflict = index_state == 'U' || tree_state == 'U' || (index_state == 'A' && tree_state == 'A') ||
                           (index_state == 'D' && tree_state == 'D');
        GitChangeKind kind = GitChangeKind::Modified;
        if (index_state == '?') {
            kind = GitChangeKind::Untracked;
        } else if (is_conflict) {
            kind = GitChangeKind::Conflicted;
        } else if (index_state == 'A') {
            if (tree_state == 'D') continue;
            kind = GitChangeKind::Added;
        } else if (index_state == 'D' || tree_state == 'D') {
            kind = GitChangeKind::Removed;
        }
        model_add_change(path, kind, false);
    }
    arena_rewind(&files.arena, used_size);
}

static inline void model_reset() {
    memset((void *)&model, 0, sizeof(model));
    model_change_count = 0;
}

// The change of the file `path`, or the untracked directory that `path` is or lies below.
static inline const ModelChange *model_find_change(String path) {
    for (uint32_t index = 0; index < model_change_count; index += 1) {
        const ModelChange *change = &model_changes[index];
        if (string_equals(change->path, path)) return change;
        if (!change->is_directory) continue;
        String directory = string_slice(change->path, 0, change->path.size - 1);
        if (string_equals(directory, path) || string_starts_with(path, change->path)) return change;
    }
    return nullptr;
}

static inline bool model_directory_has_changes(String path) {
    if (model_find_change(path) != nullptr) return false;
    for (uint32_t index = 0; index < model_change_count; index += 1) {
        String changed = model_changes[index].path;
        if (changed.size > path.size && changed.data[path.size] == '/' && string_starts_with(changed, path)) return true;
    }
    return false;
}

static inline ThemeColor change_kind_color(GitChangeKind kind) {
    switch (kind) {
    case GitChangeKind::Added:
    case GitChangeKind::Untracked: return ThemeColor::DiffAddedMarker;
    case GitChangeKind::Modified: return ThemeColor::DiffModifiedMarker;
    case GitChangeKind::Removed: return ThemeColor::DiffRemovedMarker;
    case GitChangeKind::Conflicted: return ThemeColor::ErrorText;
    }
    return ThemeColor::Text;
}

// The glyph the atlas holds for a cluster drawn as text of `color`.
static inline AtlasGlyph glyph_of_color(String cluster, uint32_t cell_count, FontStyle style, Color color) {
    uint32_t smoothing_level = text_color_smoothing_level(color.red, color.green, color.blue);
    return glyph_atlas_get_at_level(&app.atlas, cluster, cell_count, style, smoothing_level);
}

// Whether the glyph of `cluster` is drawn in `color` with its first cell at (x, y). A cluster
// without ink counts as drawn.
static inline bool has_glyph(float x, float y, String cluster, uint32_t cell_count, FontStyle style, Color color) {
    AtlasGlyph glyph = glyph_of_color(cluster, cell_count, style, color);
    if (glyph.width == 0) return true;
    for (uint64_t index = 0; index < app.draw_list.instances.count; index += 1) {
        const DrawInstance *instance = &app.draw_list.instances.items[index];
        if (instance->kind == DrawKind::Rectangle || !color_equals(instance->color, color)) continue;
        if (instance->x == x + (float)glyph.offset_x && instance->y == y + (float)glyph.offset_y &&
            instance->atlas_x == (float)glyph.atlas_x && instance->atlas_y == (float)glyph.atlas_y) {
            return true;
        }
    }
    return false;
}

// Whether `text` is drawn cluster by cluster from (x, y) on, an escape as its digits in the escape
// color. `ink_count`, when it is not null, receives the number of glyphs with ink that makes.
static inline bool has_text(float x, float y, String text, FontStyle style, Color color, uint32_t *ink_count = nullptr) {
    uint32_t cell = 0;
    uint32_t count = 0;
    float cell_width = app.ui.metrics.cell_width;
    for (uint64_t offset = 0; offset < text.size;) {
        Cluster cluster = cluster_next(text.data + offset, text.size - offset);
        float cluster_x = x + (float)cell * cell_width;
        if (cluster.kind == ClusterKind::Text) {
            String bytes = {text.data + offset, cluster.size};
            if (!has_glyph(cluster_x, y, bytes, cluster.cell_count, style, color)) return false;
            count += glyph_of_color(bytes, cluster.cell_count, style, color).width > 0 ? 1 : 0;
        } else if (cluster.kind != ClusterKind::TabCharacter) {
            uint8_t digits[6];
            uint32_t digit_count = cluster_write_escape_digits(cluster, digits, sizeof(digits));
            for (uint32_t digit = 0; digit < digit_count; digit += 1) {
                if (!has_glyph(cluster_x + (float)digit * cell_width, y, {digits + digit, 1}, 1, style,
                               theme_color(ThemeColor::EscapeText))) {
                    return false;
                }
            }
            count += digit_count;
        }
        cell += cluster.kind == ClusterKind::TabCharacter ? 1 : cluster.cell_count;
        offset += cluster.size;
    }
    if (ink_count != nullptr) *ink_count += count;
    return true;
}

// Whether a rectangle of exactly this place and color is in the draw list.
static inline bool has_rectangle(Rectangle rectangle, Color color) {
    for (uint64_t index = 0; index < app.draw_list.instances.count; index += 1) {
        const DrawInstance *instance = &app.draw_list.instances.items[index];
        if (instance->kind != DrawKind::Rectangle || !color_equals(instance->color, color)) continue;
        if (instance->x == rectangle.x && instance->y == rectangle.y && instance->width == rectangle.width &&
            instance->height == rectangle.height) {
            return true;
        }
    }
    return false;
}

// The button of the changes tree that shows the base, as the panel lays it out; without a height
// while it is not shown.
static inline Rectangle base_button_rectangle() {
    Rectangle side = app.layout.side_panel;
    const UiMetrics *metrics = &app.ui.metrics;
    float gap = floorf(metrics->cell_width / 2.0f);
    bool is_shown = panel()->shown_tree == SidePanelTreeKind::Changes &&
                    app.projects[app.active_project_index].git.repository_state == ProjectGitRepositoryState::Open;
    return {side.x + gap, side.y + metrics->row_height + gap, side.width - app.layout.side_panel_divider.width - 2.0f * gap,
            is_shown ? metrics->row_height : 0.0f};
}

// The inside of the panel below its buttons, as the panel lays it out.
static inline Rectangle list_rectangle() {
    Rectangle side = app.layout.side_panel;
    float row_height = app.ui.metrics.row_height;
    float base_height = base_button_rectangle().height;
    if (base_height > 0.0f) base_height += 2.0f * floorf(app.ui.metrics.cell_width / 2.0f);
    return {side.x, side.y + row_height + base_height, side.width - app.layout.side_panel_divider.width,
            side.height - row_height - base_height};
}

static inline uint32_t glyph_count_in(Rectangle rectangle) {
    uint32_t count = 0;
    for (uint64_t index = 0; index < app.draw_list.instances.count; index += 1) {
        const DrawInstance *instance = &app.draw_list.instances.items[index];
        if (instance->kind == DrawKind::Rectangle) continue;
        if (rectangle_contains(rectangle, instance->x + instance->width / 2.0f, instance->y + instance->height / 2.0f)) {
            count += 1;
        }
    }
    return count;
}

static inline void run_idle() {
    app.is_draw_needed = true;
    app_run_until_idle(&app);
}

static inline void press_key(Key key, uint8_t modifiers) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::KeyPress;
    event.key = key;
    event.modifiers = modifiers;
    CHECK(app_event_capacity(&app) > 0);
    app_run_frame(&app, &event, 1);
    app_run_until_idle(&app);
}

// Where the list is scrolled to and which rows it shows whole, as the last frame drew them.
struct ListView {
    Rectangle list;
    Rectangle rows;        // without the scrollbar
    float row_height;
    double scroll_y;       // a million rows are more pixels than a float counts
    uint32_t cell_count;   // cells a row has for indentation, marker and name
};

static inline ListView list_view(uint32_t row_count) {
    const UiMetrics *metrics = &app.ui.metrics;
    ListView view = {};
    view.list = list_rectangle();
    view.rows = view.list;
    view.row_height = metrics->row_height;
    view.scroll_y = floor(shown_tree()->scroll_y);
    if ((float)row_count * view.row_height > view.list.height) view.rows.width -= floorf(metrics->cell_width * 1.5f);
    float cell_count = floorf((view.rows.width - metrics->cell_width) / metrics->cell_width);
    view.cell_count = cell_count >= 1.0f ? (uint32_t)cell_count : 0;
    return view;
}

// The cells a row of `depth` is indented by: two per level, but never more than half of the cells
// and never so many that a name has fewer than SIDE_PANEL_NAME_CELL_MINIMUM.
static inline uint32_t row_indent(const ListView *view, uint32_t depth) {
    uint32_t cell_count = view->cell_count;
    uint32_t name_limit = cell_count > SIDE_PANEL_NAME_CELL_MINIMUM + 2 ? cell_count - SIDE_PANEL_NAME_CELL_MINIMUM - 2 : 0;
    return minimum(depth * 2, minimum(name_limit, cell_count / 2));
}

static inline float row_y(const ListView *view, uint32_t row_index) {
    return view->list.y + (float)((double)row_index * (double)view->row_height - view->scroll_y);
}

static inline bool row_is_in_view(const ListView *view, uint32_t row_index) {
    float y = row_y(view, row_index);
    return y >= view->list.y && y + view->row_height <= view->list.y + view->list.height;
}

static inline void send_pointer(PlatformEventKind kind, float x, float y) {
    send(kind, x, y, PointerButton::Left);
}

// Presses and releases the left button in the middle of a row that is in view.
static inline void press_row(uint32_t row_index) {
    run_idle();
    uint32_t row_count = 0;
    side_panel_rows(&app, app.active_project_index, panel()->shown_tree, &row_count);
    ListView view = list_view(row_count);
    CHECK(row_index < row_count && row_is_in_view(&view, row_index));
    float x = view.rows.x + view.rows.width / 2.0f;
    float y = row_y(&view, row_index) + view.row_height / 2.0f;
    send_pointer(PlatformEventKind::PointerMove, x, y);
    send_pointer(PlatformEventKind::PointerPress, x, y);
    send_pointer(PlatformEventKind::PointerRelease, x, y);
    app_run_until_idle(&app);
}

static inline void scroll_list(float delta_y) {
    run_idle();
    Rectangle list = list_rectangle();
    float x = list.x + list.width / 3.0f;
    float y = list.y + list.height / 2.0f;
    send_pointer(PlatformEventKind::PointerMove, x, y);
    PlatformEvent event = {};
    event.kind = PlatformEventKind::Scroll;
    event.x = x;
    event.y = y;
    event.delta_y = delta_y;
    app_run_frame(&app, &event, 1);
    app_run_until_idle(&app);
}

static inline String model_row_text(const ModelRow *row) {
    switch (row->kind) {
    case SidePanelRowKind::Listing: return string_literal("listing");
    case SidePanelRowKind::Unreadable: return string_literal("cannot be read");
    case SidePanelRowKind::MoreEntries: return string_literal("more entries not shown");
    default: return project_file_index_name(files_index(), row->item_index);
    }
}

// The rows that are whole in view are drawn as the model says: marker, name and suffix at their
// cells in their colors, the selected row with its background, and no glyph beside them. Rows
// whose names do not fit are left to the tests of the ellipsis.
static inline bool drawn_rows_equal_model() {
    const UiMetrics *metrics = &app.ui.metrics;
    ListView view = list_view(model.row_count);
    uint32_t expected_glyph_count = 0;
    float first_y = 0.0f;
    float end_y = 0.0f;
    bool is_exact = true;
    for (uint32_t row_index = 0; row_index < model.row_count; row_index += 1) {
        if (!row_is_in_view(&view, row_index)) continue;
        const ModelRow *row = &model.rows[row_index];
        float y = row_y(&view, row_index);
        if (end_y == 0.0f) first_y = y;
        end_y = y + view.row_height;
        uint32_t indent = row_indent(&view, row->depth);
        float x = view.rows.x + floorf(metrics->cell_width / 2.0f) + (float)indent * metrics->cell_width;
        float text_y = y + metrics->padding_y;
        bool is_item = row->kind == SidePanelRowKind::Item;
        bool is_active = is_item && panel()->active_item == row->item_index;
        Color marker_color = theme_color(is_item && !row->is_ignored ? ThemeColor::Text : ThemeColor::TextDim);
        Color color = marker_color;
        bool has_mark = false;
        if (is_item) {
            uint8_t path[PROJECT_FILE_PATH_SIZE_LIMIT];
            uint64_t path_size = 0;
            CHECK(project_file_index_path(files_index(), row->item_index, path, sizeof(path), &path_size));
            const ModelChange *change = model_find_change({path, path_size});
            if (change != nullptr) color = theme_color(change_kind_color(change->kind));
            has_mark = row->is_directory && model_directory_has_changes({path, path_size});
        }
        FontStyle style = is_item ? (is_active ? FontStyle::Bold : FontStyle::Regular) : FontStyle::Italic;
        String name = model_row_text(row);
        uint32_t name_cell_count = text_cell_count(name) + (row->is_directory ? 1 : 0);
        if (view.cell_count < indent + 3 || name_cell_count > view.cell_count - indent - 2) {
            is_exact = false;
            continue;
        }
        if (row->is_directory) {
            String marker = row->is_expanded ? string_literal("\xE2\x96\xBE") : string_literal("\xE2\x96\xB8");
            if (!has_text(x, text_y, marker, FontStyle::Regular, marker_color)) return false;
            if (!has_text(x + (float)(1 + name_cell_count) * metrics->cell_width, text_y, string_literal("/"), style,
                          color)) {
                return false;
            }
            expected_glyph_count += 2;
        }
        if (!has_text(x + 2.0f * metrics->cell_width, text_y, name, style, color, &expected_glyph_count)) {
            fprintf(stderr, "row %u is not drawn: %.*s\n", row_index, (int)name.size, (const char *)name.data);
            return false;
        }
        Rectangle rectangle = {view.rows.x, y, view.rows.width, view.row_height};
        float mark_size = maximum(floorf(metrics->cell_width / 2.0f), 2.0f * metrics->border);
        Rectangle mark = {x + (float)(3 + name_cell_count) * metrics->cell_width,
                          y + floorf((view.row_height - mark_size) / 2.0f), mark_size, mark_size};
        bool has_room_for_mark = name_cell_count + 2 <= view.cell_count - indent - 2;
        if ((has_mark && has_room_for_mark) != has_rectangle(mark, theme_color(ThemeColor::DiffModifiedMarker))) {
            fprintf(stderr, "row %u: the mark of a directory with changed files is %s\n", row_index,
                    has_mark ? "missing" : "drawn");
            return false;
        }
        bool is_selected = row_index == files_tree()->selected_row;
        if (is_selected != has_rectangle(rectangle, theme_color(ThemeColor::ListRowBackgroundSelected))) return false;
        if (is_active != has_rectangle({rectangle.x, y, maximum(floorf(metrics->cell_width / 4.0f), 2.0f * metrics->border),
                                        view.row_height},
                                       theme_color(ThemeColor::Accent))) {
            return false;
        }
    }
    if (!is_exact) return true;
    uint32_t glyph_count = glyph_count_in({view.rows.x, first_y, view.rows.width, end_y - first_y});
    if (glyph_count != expected_glyph_count) {
        fprintf(stderr, "%u glyphs are drawn in the rows, the model has %u\n", glyph_count, expected_glyph_count);
    }
    return glyph_count == expected_glyph_count;
}

// The panel shows what the model derives from the index in use.
static inline bool panel_equals_model() {
    run_idle();
    model_derive_rows(files_index());
    return rows_equal_model() && drawn_rows_equal_model();
}

// An index made by the test instead of by a build: for trees that no file system holds (names that
// are not UTF-8, a million entries) and for the states only trouble produces.
struct MadeIndex {
    ProjectFileIndex index;
    ProjectFileEntry *entries;
    uint8_t *names;
    uint32_t entry_capacity;
    uint64_t names_capacity;
};

static inline void made_index_begin(MadeIndex *made, uint32_t entry_capacity, uint64_t names_capacity) {
    *made = {};
    made->index.arena = arena_create((uint64_t)entry_capacity * sizeof(ProjectFileEntry) + names_capacity + 64);
    made->entries = arena_allocate_array<ProjectFileEntry>(&made->index.arena, entry_capacity);
    made->names = arena_allocate(&made->index.arena, maximum<uint64_t>(names_capacity, 1), 1);
    ASSERT(made->entries != nullptr && made->names != nullptr);
    made->entry_capacity = entry_capacity;
    made->names_capacity = names_capacity;
    made->index.entries = made->entries;
    made->index.names = made->names;
    made->index.is_complete = true;
    ProjectFileEntry *root = &made->entries[0];
    root->parent_index = INVALID_INDEX;
    root->kind = ProjectFileKind::Directory;
    root->is_listed = true;
    made->index.entry_count = 1;
    made->index.directory_count = 1;
}

// Appends an entry behind the ones added so far, which is where a depth-first walk has it: the
// caller adds the entries of a directory in the order of the index, each followed by what lies
// below it. A directory counts as listed.
static inline uint32_t made_index_add(MadeIndex *made, uint32_t parent_index, String name, ProjectFileKind kind) {
    ASSERT(made->index.entry_count < made->entry_capacity && made->index.names_size + name.size <= made->names_capacity);
    uint32_t entry_index = made->index.entry_count;
    ProjectFileEntry *entry = &made->entries[entry_index];
    *entry = {};
    entry->name_offset = (uint32_t)made->index.names_size;
    entry->name_size = (uint16_t)name.size;
    entry->parent_index = parent_index;
    entry->depth = (uint8_t)(made->entries[parent_index].depth + 1);
    entry->kind = kind;
    entry->is_listed = kind == ProjectFileKind::Directory;
    entry->is_ignored = made->entries[parent_index].is_ignored;
    memcpy(made->names + made->index.names_size, name.data, name.size);
    made->index.names_size += name.size;
    made->index.entry_count += 1;
    made->index.directory_count += kind == ProjectFileKind::Directory ? 1 : 0;
    return entry_index;
}

static inline void made_index_end(MadeIndex *made) {
    uint32_t count = made->index.entry_count;
    for (uint32_t index = count; index > 0; index -= 1) {
        ProjectFileEntry *entry = &made->entries[index - 1];
        entry->end_index = index;
        while (entry->end_index < count && made->entries[entry->end_index].depth > entry->depth) {
            entry->end_index = made->entries[entry->end_index].end_index;
        }
        made->index.is_truncated = made->index.is_truncated || entry->is_truncated;
    }
}

// Ends the watch of the active project, so that no build replaces an index the test installs.
static inline void stop_watch() {
    platform_unwatch_directory(app.projects[app.active_project_index].watch_id);
    PlatformEvent events[64];
    uint32_t event_count = platform_wait_events(events, 64, 0.0);
    app_run_frame(&app, events, event_count);
    app_run_until_idle(&app);
}

// Makes `made` the index in use of the active project, as a finished build does; the pool owns
// its memory from here on.
static inline void made_index_install(MadeIndex *made) {
    made_index_end(made);
    ProjectFiles *project_files = &app.projects[app.active_project_index].files;
    ProjectFileIndexPool *pool = &app.project_file_indexes;
    ASSERT(project_files->build_job_index == INVALID_INDEX && !project_files->has_changes);
    uint32_t pool_index = 0;
    while (pool_index < PROJECT_FILE_INDEX_LIMIT && pool->holder_counts[pool_index] != 0) pool_index += 1;
    ASSERT(pool_index < PROJECT_FILE_INDEX_LIMIT);
    pool->generation += 1;
    made->index.generation = pool->generation;
    pool->items[pool_index] = made->index;
    pool->holder_counts[pool_index] = 1;
    uint32_t previous_pool_index = project_files->pool_index;
    project_files->pool_index = pool_index;
    if (previous_pool_index != INVALID_INDEX) project_files_return_index(&app, &pool->items[previous_pool_index]);
    *made = {};
    app.is_draw_needed = true;
}

static inline uint32_t pool_holder_count() {
    uint32_t count = 0;
    for (uint32_t index = 0; index < PROJECT_FILE_INDEX_LIMIT; index += 1)
        count += app.project_file_indexes.holder_counts[index];
    return count;
}

// What the tests of limits and of numbers share.

static inline void begin_made_project(const char *name, uint32_t width, uint32_t height, float scale_factor) {
    project_directory = join(files.directory, name);
    CHECK(mkdir(test_c_string(project_directory), 0755) == 0);
    app_begin(width, height, scale_factor, &project_directory, 1);
    model_reset();
    stop_watch();
}

// The CPU time of the calling thread: what every timing here that a CHECK judges is measured
// with, so that a busy machine does not fail it.
static inline uint64_t thread_nanoseconds() {
    return clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
}

static inline double thread_seconds_since(uint64_t start_nanoseconds) {
    return (double)(thread_nanoseconds() - start_nanoseconds) / 1e9;
}

// What the panels of all projects did so far, by their own counts.
struct PanelWork {
    uint64_t step_count;
    uint64_t work_count;
    uint64_t drawn_row_count;
};

static inline PanelWork panel_work() {
    PanelWork work = {};
    for (uint32_t project_index = 0; project_index < APP_PROJECT_LIMIT; project_index += 1) {
        const SidePanel *side_panel = &app.projects[project_index].side_panel;
        if (!app.projects[project_index].is_used) continue;
        work.step_count += side_panel->derive_step_count;
        work.work_count += side_panel->derive_work_count;
        work.drawn_row_count += side_panel->drawn_row_count;
    }
    return work;
}

// Whether one frame, which began at `before`, kept what side_panel.h states for a frame: at most
// one step of deriving rows, which takes its budget and at most the cost of one row more, and a
// draw that reads the rows in view and none beside them. This is what judges the work of a frame:
// the times are printed, and checked only against a limit that a debug build under Guard Malloc
// on a busy machine keeps.
static inline bool frame_work_is_bounded(PanelWork before) {
    PanelWork after = panel_work();
    uint64_t budget = app.active_project_index != INVALID_INDEX ? panel()->row_budget : SIDE_PANEL_ROW_BUDGET;
    float row_height = maximum(app.ui.metrics.row_height, 1.0f);
    uint64_t rows_in_view = (uint64_t)ceilf(app.layout.side_panel.height / row_height) + 1;
    bool is_bounded = after.step_count - before.step_count <= 1 &&
                      after.work_count - before.work_count <= budget + SIDE_PANEL_ROW_COST_LIMIT &&
                      after.drawn_row_count - before.drawn_row_count <= rows_in_view;
    if (!is_bounded) {
        fprintf(stderr, "a frame of %llu steps, %llu units of work, %llu rows drawn (budget %llu, %llu rows in view)\n",
                (unsigned long long)(after.step_count - before.step_count),
                (unsigned long long)(after.work_count - before.work_count),
                (unsigned long long)(after.drawn_row_count - before.drawn_row_count), (unsigned long long)budget,
                (unsigned long long)rows_in_view);
    }
    return is_bounded;
}

static inline double frame_milliseconds(const PlatformEvent *event) {
    PanelWork work = panel_work();
    uint64_t start = thread_nanoseconds();
    app.is_draw_needed = true;
    app_run_frame(&app, event, event != nullptr ? 1 : 0);
    double milliseconds = (double)(thread_nanoseconds() - start) / 1e6;
    CHECK(frame_work_is_bounded(work));
    return milliseconds;
}

// Whether the rows of the shown tree are those of its source (the index in use, the changed files
// that are shown) and of its set.
static inline bool rows_are_current() {
    const SidePanelTree *tree = shown_tree();
    uint64_t generation = panel()->shown_tree == SidePanelTreeKind::Files
                              ? files_index()->generation
                              : project_git_changed_files(&app, app.active_project_index).generation;
    return !side_panel_is_deriving(&app, app.active_project_index) && tree->has_shown_rows &&
           tree->shown_generation == generation && tree->shown_change_count == tree->toggled.change_count;
}

struct FrameTimes {
    uint32_t frame_count;
    double total_milliseconds;
    double longest_milliseconds;
};

// Runs frames until the rows of the shown tree are current.
static inline FrameTimes run_until_rows_are_current(const PlatformEvent *first_event) {
    FrameTimes times = {};
    for (uint32_t frame = 0; frame < 1000; frame += 1) {
        double milliseconds = frame_milliseconds(frame == 0 ? first_event : nullptr);
        times.frame_count += 1;
        times.total_milliseconds += milliseconds;
        times.longest_milliseconds = maximum(times.longest_milliseconds, milliseconds);
        if (rows_are_current()) break;
    }
    CHECK(rows_are_current());
    return times;
}

static inline PlatformEvent key_event(Key key, uint8_t modifiers) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::KeyPress;
    event.key = key;
    event.modifiers = modifiers;
    return event;
}

static inline uint32_t panel_row_count() {
    uint32_t row_count = 0;
    side_panel_rows(&app, app.active_project_index, panel()->shown_tree, &row_count);
    return row_count;
}

static inline void scroll_event_set(PlatformEvent *event, float delta_y) {
    Rectangle list = list_rectangle();
    *event = {};
    event->kind = PlatformEventKind::Scroll;
    event->x = list.x + list.width / 3.0f;
    event->y = list.y + list.height / 2.0f;
    event->delta_y = delta_y;
}

// "<prefix><number in digit_count digits><suffix>", written without snprintf: the trees here have
// a million names and are made hundreds of times.
static inline String numbered_name(uint8_t *buffer, const char *prefix, uint32_t number, uint32_t digit_count,
                                   const char *suffix) {
    uint64_t size = strlen(prefix);
    memcpy(buffer, prefix, size);
    for (uint32_t digit = digit_count; digit > 0; digit -= 1) {
        buffer[size + digit - 1] = (uint8_t)('0' + number % 10);
        number /= 10;
    }
    size += digit_count;
    uint64_t suffix_size = strlen(suffix);
    memcpy(buffer + size, suffix, suffix_size);
    return {buffer, size + suffix_size};
}

// `top_count` directories, each with `middle_count` directories of `file_count` files.
static inline void made_index_add_tree(MadeIndex *made, uint32_t top_count, uint32_t middle_count, uint32_t file_count) {
    uint8_t name[32];
    for (uint32_t top = 0; top < top_count; top += 1) {
        uint32_t top_index = made_index_add(made, 0, numbered_name(name, "top", top, 4, ""), ProjectFileKind::Directory);
        for (uint32_t middle = 0; middle < middle_count; middle += 1) {
            uint32_t middle_index =
                made_index_add(made, top_index, numbered_name(name, "middle", middle, 2, ""), ProjectFileKind::Directory);
            for (uint32_t file = 0; file < file_count; file += 1) {
                made_index_add(made, middle_index, numbered_name(name, "file", file, 2, ".cpp"), ProjectFileKind::File);
            }
        }
    }
}

static inline void expand_all_directories() {
    const ProjectFileIndex *index = files_index();
    uint8_t path[PROJECT_FILE_PATH_SIZE_LIMIT];
    uint32_t inserted_count = 0;
    for (uint32_t entry_index = 1; entry_index < index->entry_count; entry_index += 1) {
        if (index->entries[entry_index].kind != ProjectFileKind::Directory) continue;
        uint64_t path_size = 0;
        CHECK(project_file_index_path(index, entry_index, path, sizeof(path), &path_size));
        inserted_count += side_panel_path_set_insert(&files_tree()->toggled, {path, path_size}) ? 1 : 0;
    }
    CHECK(inserted_count == index->directory_count - 1);
}
