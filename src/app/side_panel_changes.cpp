#include "app/app.h"
#include "app/side_panel_internal.h"

static String changes_item_path(const ProjectGitChangedList *list, uint32_t item_index) {
    String path = list->items[item_index].path;
    uint64_t prefix_size = list->directory_path.size > 0 ? list->directory_path.size + 1 : 0;
    return string_slice(path, minimum(prefix_size, path.size), path.size);
}

// The bytes of `path` in which a "/" ends a directory: an untracked directory that is listed as
// a whole is an item of its own, whose path ends in a "/" that belongs to its name.
static uint64_t changes_directory_part_size(const ProjectGitChangedList *list, uint32_t item_index, String path) {
    return path.size - (list->items[item_index].is_directory && path.size > 0 ? 1 : 0);
}

uint64_t side_panel_changes_generation(const App *app, uint32_t project_index) {
    return project_git_changed_files(app, project_index).generation;
}

void side_panel_changes_return_list(App *app, const ProjectGitChangedList **list) {
    if (*list != nullptr) project_git_return_changed_list(app, *list);
    *list = nullptr;
}

void side_panel_changes_begin_deriving(App *app, uint32_t project_index, SidePanelTree *tree) {
    side_panel_changes_return_list(app, &tree->derived_changes);
    tree->derived_changes = project_git_lend_changed_list(app, project_index);
    tree->derived_generation = tree->derived_changes != nullptr ? tree->derived_changes->generation : 0;
    tree->derived_next_item = 0;
    tree->derived_open_count = 1;
    tree->derived_open_rows[0] = INVALID_INDEX;
    tree->derived_open_end_items[0] = tree->derived_changes != nullptr ? tree->derived_changes->count : 0;
    tree->derived_path_sizes[0] = 0;
}

// The directory row through which a changed file is reached from an open directory.
struct ChangesDirectory {
    uint32_t end_item;    // one behind the last changed file below it
    uint64_t path_size;   // of the whole chain, relative to the project directory
    bool is_collapsed;
    uint32_t cost;        // what finding it takes from the budget
};

// Whether the changed file `item_index` lies below a directory of the open directory whose names
// begin at `name_offset` and whose files end in front of `end_item`. That directory, and with it
// every directory below it that is the only thing its directory holds, is one row: the chain ends
// where the first and the last file below it part, at the last "/" both have. It is collapsed
// when the set holds any directory of the chain. False for a file of the open directory itself,
// and for one below a directory whose path is longer than PROJECT_FILE_PATH_SIZE_LIMIT, which is
// then a row of the open directory with the rest of its path as its name.
static bool changes_find_directory(SidePanelTree *tree, const ProjectGitChangedList *list, uint32_t item_index,
                                   uint32_t end_item, uint64_t name_offset, ChangesDirectory *directory) {
    String path = changes_item_path(list, item_index);
    uint64_t part_size = changes_directory_part_size(list, item_index, path);
    if (name_offset >= part_size) return false;
    const uint8_t *slash = (const uint8_t *)memchr(path.data + name_offset, '/', part_size - name_offset);
    if (slash == nullptr) return false;
    uint64_t first_size = (uint64_t)(slash - path.data);
    if (first_size > PROJECT_FILE_PATH_SIZE_LIMIT) return false;

    // The files below the directory follow one another. Their end is searched for in steps that
    // double, and then by bisection between the last two: O(log2(files below it)) comparisons,
    // so that many small directories do not each pay for the length of the list.
    String start = string_slice(path, name_offset, first_size + 1);
    uint32_t low = item_index + 1;
    uint32_t high = maximum(end_item, low);
    uint32_t step_count = 0;
    for (uint32_t stride = 1; high - low >= stride; stride *= 2) {
        uint32_t probe = low + stride - 1;
        String other = changes_item_path(list, probe);
        step_count += 1;
        if (other.size > first_size && memcmp(other.data + name_offset, start.data, start.size) == 0) {
            low = probe + 1;
        } else {
            high = probe;
            break;
        }
    }
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        String other = changes_item_path(list, middle);
        bool is_below = other.size > first_size && memcmp(other.data + name_offset, start.data, start.size) == 0;
        if (is_below) {
            low = middle + 1;
        } else {
            high = middle;
        }
        step_count += 1;
    }
    directory->end_item = low;

    String last = changes_item_path(list, low - 1);
    uint64_t common_limit =
        minimum(minimum(part_size, changes_directory_part_size(list, low - 1, last)), PROJECT_FILE_PATH_SIZE_LIMIT + 1);
    uint64_t common_size = first_size + 1;
    while (common_size < common_limit && path.data[common_size] == last.data[common_size]) common_size += 1;
    uint64_t chain_size = first_size;
    for (uint64_t offset = minimum(common_size, common_limit); offset > first_size + 1; offset -= 1) {
        if (path.data[offset - 1] != '/') continue;
        chain_size = offset - 1;
        break;
    }
    directory->path_size = chain_size;

    uint64_t hashed_size = 0;
    uint32_t lookup_count = 0;
    directory->is_collapsed = false;
    for (uint64_t size = first_size; size <= chain_size && tree->toggled.path_count > 0; size += 1) {
        if (size < chain_size && path.data[size] != '/') continue;
        hashed_size += size;
        lookup_count += 1;
        if (side_panel_path_set_use(&tree->toggled, string_slice(path, 0, size))) directory->is_collapsed = true;
    }
    uint64_t compared_size = (uint64_t)step_count * start.size + (common_size - first_size) + hashed_size;
    directory->cost = step_count + lookup_count * SIDE_PANEL_DIRECTORY_COST +
                      (uint32_t)minimum<uint64_t>(compared_size / SIDE_PANEL_PATH_BYTES_PER_ENTRY, UINT32_MAX / 2);
    return true;
}

bool side_panel_changes_derive_rows(SidePanelTree *tree, uint32_t budget, bool *is_cut) {
    const ProjectGitChangedList *list = tree->derived_changes;
    Array<SidePanelRow> *rows = &tree->rows[1 - tree->shown_list];
    *is_cut = false;
    if (list == nullptr) return true;
    uint32_t next_item = tree->derived_next_item;
    bool is_full = false;
    while (budget > 0 && next_item < list->count && !is_full) {
        budget -= minimum(budget, SIDE_PANEL_CHANGED_FILE_COST);
        while (tree->derived_open_count > 1 && tree->derived_open_end_items[tree->derived_open_count - 1] <= next_item) {
            tree->derived_open_count -= 1;
        }
        uint32_t depth = tree->derived_open_count - 1;
        SidePanelRow row = {};
        row.item_index = next_item;
        row.parent_row = tree->derived_open_rows[depth];
        row.depth = (uint8_t)depth;
        row.kind = SidePanelRowKind::Item;
        // The name of a row is searched for its first "/", whether or not it has one.
        uint64_t path_size = changes_item_path(list, next_item).size;
        uint64_t name_size = path_size - minimum<uint64_t>(path_size, tree->derived_path_sizes[depth]);
        budget -= minimum(budget, (uint32_t)(name_size / SIDE_PANEL_PATH_BYTES_PER_ENTRY));
        ChangesDirectory directory = {};
        bool is_below_directory = tree->derived_open_count <= SIDE_PANEL_DEPTH_LIMIT &&
                                  changes_find_directory(tree, list, next_item, tree->derived_open_end_items[depth],
                                                         tree->derived_path_sizes[depth], &directory);
        if (!is_below_directory) {
            is_full = !side_panel_rows_append(rows, row);
            next_item += is_full ? 0 : 1;
            continue;
        }
        budget -= minimum(budget, directory.cost);
        row.is_directory = true;
        row.is_expanded = !directory.is_collapsed;
        row.path_size = (uint16_t)directory.path_size;
        uint32_t row_index = (uint32_t)rows->count;
        is_full = !side_panel_rows_append(rows, row);
        if (is_full) continue;
        if (directory.is_collapsed) {
            next_item = directory.end_item;
            continue;
        }
        tree->derived_open_rows[depth + 1] = row_index;
        tree->derived_open_end_items[depth + 1] = directory.end_item;
        tree->derived_path_sizes[depth + 1] = (uint16_t)(directory.path_size + 1);
        tree->derived_open_count += 1;
    }
    tree->derived_next_item = next_item;
    if (next_item < list->count && !is_full) return false;
    if (list->is_truncated && !is_full) {
        SidePanelRow row = {};
        row.item_index = list->count > 0 ? list->count - 1 : 0;
        row.parent_row = INVALID_INDEX;
        row.kind = SidePanelRowKind::MoreEntries;
        is_full = !side_panel_rows_append(rows, row);
    }
    *is_cut = is_full;
    return true;
}

bool side_panel_changes_row_path(const SidePanelTree *tree, uint32_t row_index, uint8_t *path, uint64_t path_capacity,
                                 uint64_t *path_size) {
    const Array<SidePanelRow> *rows = side_panel_tree_shown_rows(tree);
    const ProjectGitChangedList *list = tree->shown_changes;
    *path_size = 0;
    if (row_index >= rows->count || list == nullptr) return false;
    const SidePanelRow *row = &rows->items[row_index];
    if (row->kind != SidePanelRowKind::Item) return true;
    String item_path = changes_item_path(list, row->item_index);
    uint64_t size = row->is_directory ? minimum<uint64_t>(row->path_size, item_path.size) : item_path.size;
    if (size > path_capacity) return false;
    if (size > 0) memcpy(path, item_path.data, size);
    *path_size = size;
    return true;
}

// Compares the path of a changed file with `path`, or with `path` and a "/" behind it.
static int32_t changes_compare_path(String item_path, String path, bool has_slash) {
    uint64_t common_size = minimum(item_path.size, path.size);
    int32_t order = common_size > 0 ? memcmp(item_path.data, path.data, common_size) : 0;
    if (order != 0) return order;
    if (item_path.size <= path.size) return item_path.size < path.size || has_slash ? -1 : 0;
    if (!has_slash) return 1;
    if (item_path.data[path.size] != '/') return item_path.data[path.size] < '/' ? -1 : 1;
    return item_path.size > path.size + 1 ? 1 : 0;
}

// The first changed file whose path, relative to the project directory, does not stand in front
// of `path` (and a "/" behind it). O(log2(count)) comparisons of paths.
static uint32_t changes_lower_bound(const ProjectGitChangedList *list, String path, bool has_slash) {
    uint32_t low = 0;
    uint32_t high = list->count;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        if (changes_compare_path(changes_item_path(list, middle), path, has_slash) < 0) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return low;
}

static uint32_t changes_find_file_row(const SidePanelTree *tree, String path) {
    const Array<SidePanelRow> *rows = side_panel_tree_shown_rows(tree);
    const ProjectGitChangedList *list = tree->shown_changes;
    uint32_t item_index = changes_lower_bound(list, path, false);
    if (item_index == list->count || !string_equals(changes_item_path(list, item_index), path)) return INVALID_INDEX;
    for (uint32_t row_index = side_panel_rows_lower_bound(rows, item_index);
         row_index < rows->count && rows->items[row_index].item_index == item_index; row_index += 1) {
        const SidePanelRow *row = &rows->items[row_index];
        if (row->kind == SidePanelRowKind::Item && !row->is_directory) return row_index;
    }
    return INVALID_INDEX;
}

static uint32_t changes_find_directory_row(const SidePanelTree *tree, String path) {
    const Array<SidePanelRow> *rows = side_panel_tree_shown_rows(tree);
    const ProjectGitChangedList *list = tree->shown_changes;
    uint32_t item_index = changes_lower_bound(list, path, true);
    if (item_index == list->count) return INVALID_INDEX;
    String item_path = changes_item_path(list, item_index);
    bool is_below = item_path.size > path.size && item_path.data[path.size] == '/' && string_starts_with(item_path, path);
    if (!is_below) return INVALID_INDEX;
    for (uint32_t row_index = side_panel_rows_lower_bound(rows, item_index);
         row_index < rows->count && rows->items[row_index].item_index == item_index; row_index += 1) {
        const SidePanelRow *row = &rows->items[row_index];
        if (row->kind == SidePanelRowKind::Item && row->is_directory && row->path_size == path.size) return row_index;
    }
    return INVALID_INDEX;
}

uint32_t side_panel_changes_find_reference(const SidePanelTree *tree, const SidePanelRowReference *reference) {
    const Array<SidePanelRow> *rows = side_panel_tree_shown_rows(tree);
    if (tree->shown_changes == nullptr || rows->count == 0) return INVALID_INDEX;
    if (reference->kind != SidePanelRowKind::Item) {
        uint32_t last_row = (uint32_t)rows->count - 1;
        return rows->items[last_row].kind == reference->kind ? last_row : INVALID_INDEX;
    }
    String path = {reference->path, reference->path_size};
    uint32_t file_row = changes_find_file_row(tree, path);
    if (file_row != INVALID_INDEX && !reference->is_directory) return file_row;
    uint32_t directory_row = changes_find_directory_row(tree, path);
    return directory_row != INVALID_INDEX ? directory_row : file_row;
}

static String changes_kind_marker(GitChangeKind kind) {
    switch (kind) {
    case GitChangeKind::Added: return string_literal("+");
    case GitChangeKind::Untracked: return string_literal("?");
    case GitChangeKind::Modified: return string_literal("~");
    case GitChangeKind::Removed: return string_literal("-");
    case GitChangeKind::Conflicted: return string_literal("!");
    }
    return {};
}

static ThemeColor changes_kind_color(GitChangeKind kind) {
    switch (kind) {
    case GitChangeKind::Added:
    case GitChangeKind::Untracked: return ThemeColor::DiffAddedMarker;
    case GitChangeKind::Modified: return ThemeColor::DiffModifiedMarker;
    case GitChangeKind::Removed: return ThemeColor::DiffRemovedMarker;
    case GitChangeKind::Conflicted: return ThemeColor::ErrorText;
    }
    return ThemeColor::Text;
}

static String changes_kind_name(GitChangeKind kind) {
    switch (kind) {
    case GitChangeKind::Added: return string_literal("added");
    case GitChangeKind::Untracked: return string_literal("untracked");
    case GitChangeKind::Modified: return string_literal("modified");
    case GitChangeKind::Removed: return string_literal("removed");
    case GitChangeKind::Conflicted: return string_literal("conflicted");
    }
    return {};
}

SidePanelRowContent side_panel_changes_row_content(const SidePanelTree *tree, uint32_t row_index, String active_path) {
    const Array<SidePanelRow> *rows = side_panel_tree_shown_rows(tree);
    const ProjectGitChangedList *list = tree->shown_changes;
    const SidePanelRow *row = &rows->items[row_index];
    SidePanelRowContent content = {};
    content.name_color = ThemeColor::TextDim;
    content.name_style = FontStyle::Italic;
    content.name = string_literal("more changed files not shown");
    if (row->kind != SidePanelRowKind::Item) return content;
    const GitChangedFile *item = &list->items[row->item_index];
    String path = changes_item_path(list, row->item_index);
    uint64_t name_offset = row->parent_row != INVALID_INDEX ? rows->items[row->parent_row].path_size + 1 : 0;
    uint64_t end_offset = row->is_directory ? minimum<uint64_t>(row->path_size, path.size) : path.size;
    content.name = string_slice(path, minimum(name_offset, end_offset), end_offset);
    content.name_color = ThemeColor::Text;
    content.name_style = FontStyle::Regular;
    content.marker_color = ThemeColor::Text;
    if (row->is_directory) {
        content.marker = row->is_expanded ? string_literal("\xE2\x96\xBE") : string_literal("\xE2\x96\xB8");
        content.name_suffix = string_literal("/");
        return content;
    }
    content.marker = changes_kind_marker(item->kind);
    content.marker_color = changes_kind_color(item->kind);
    if (item->is_unverified) content.note = string_literal("unverified");
    content.is_active = active_path.size > 0 && string_equals(item->path, active_path);
    if (content.is_active) content.name_style = FontStyle::Bold;
    return content;
}

bool side_panel_changes_append_hover_text(const SidePanelTree *tree, uint32_t row_index, StringBuilder *text) {
    const Array<SidePanelRow> *rows = side_panel_tree_shown_rows(tree);
    const ProjectGitChangedList *list = tree->shown_changes;
    if (row_index >= rows->count || list == nullptr) return false;
    const SidePanelRow *row = &rows->items[row_index];
    if (row->kind != SidePanelRowKind::Item) return false;
    const GitChangedFile *item = &list->items[row->item_index];
    String path = changes_item_path(list, row->item_index);
    if (row->is_directory) {
        status_line_append_path(text, string_slice(path, 0, row->path_size));
        string_builder_append_byte(text, '/');
        return true;
    }
    status_line_append_path(text, path);
    string_builder_append(text, string_literal(": "));
    string_builder_append(text, changes_kind_name(item->kind));
    if (item->is_unverified) string_builder_append(text, string_literal(", unverified: it was touched but not read"));
    return true;
}

static void changes_toggle_row(App *app, SidePanelTree *tree, const SidePanelRow *row) {
    const Array<SidePanelRow> *rows = side_panel_tree_shown_rows(tree);
    String path = changes_item_path(tree->shown_changes, row->item_index);
    uint64_t path_size = minimum<uint64_t>(row->path_size, path.size);
    if (row->is_expanded) {
        if (!side_panel_path_set_insert(&tree->toggled, string_slice(path, 0, path_size))) {
            side_panel_report_path(app, string_literal("cannot collapse "), string_slice(path, 0, path_size),
                                   string_literal(": too many directories are collapsed; expand one first"));
        }
        return;
    }
    // Any directory of the chain keeps the row collapsed: all of them leave the set.
    uint64_t name_offset = row->parent_row != INVALID_INDEX ? rows->items[row->parent_row].path_size + 1 : 0;
    for (uint64_t size = name_offset + 1; size <= path_size; size += 1) {
        if (size < path_size && path.data[size] != '/') continue;
        side_panel_path_set_remove(&tree->toggled, string_slice(path, 0, size));
    }
}

void side_panel_changes_activate_row(App *app, uint32_t project_index, uint32_t row_index) {
    SidePanelTree *tree = &app->projects[project_index].side_panel.trees[(uint32_t)SidePanelTreeKind::Changes];
    const Array<SidePanelRow> *rows = side_panel_tree_shown_rows(tree);
    const ProjectGitChangedList *list = tree->shown_changes;
    if (row_index >= rows->count || list == nullptr || rows->items[row_index].kind != SidePanelRowKind::Item) return;
    const SidePanelRow *row = &rows->items[row_index];
    app->is_draw_needed = true;
    if (row->is_directory) {
        changes_toggle_row(app, tree, row);
        return;
    }
    // The rows may be those of an older list than the one project_git opens a file of.
    ProjectGitChangedFiles shown = project_git_changed_files(app, project_index);
    String path = list->items[row->item_index].path;
    uint32_t item_index = row->item_index;
    if (shown.generation != list->generation) {
        uint32_t low = 0;
        uint32_t high = shown.count;
        while (low < high) {
            uint32_t middle = low + (high - low) / 2;
            if (string_compare(shown.items[middle].path, path) < 0) {
                low = middle + 1;
            } else {
                high = middle;
            }
        }
        item_index = low < shown.count && string_equals(shown.items[low].path, path) ? low : INVALID_INDEX;
    }
    if (item_index == INVALID_INDEX) {
        StringBuilder message = status_line_begin_message(app, MessageKind::Warning);
        status_line_append_path(&message, changes_item_path(list, row->item_index));
        string_builder_append(&message, string_literal(" is not a changed file any more"));
        status_line_end_message(app, &message);
        return;
    }
    project_git_open_changed_file(app, project_index, item_index);
}
