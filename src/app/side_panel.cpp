#include "app/side_panel.h"

#include <math.h>
#include <sys/stat.h>

#include "app/app.h"
#include "app/key_value.h"

constexpr uint32_t TREE_COUNT = (uint32_t)SidePanelTreeKind::Count;

static void path_set_create(SidePanelPathSet *set) {
    *set = {};
    set->index = hash_index_create(SIDE_PANEL_TOGGLED_PATH_LIMIT);
    set->paths = array_create<SidePanelPath>(2 * SIDE_PANEL_TOGGLED_PATH_LIMIT);
    set->text = array_create<uint8_t>(SIDE_PANEL_TOGGLED_TEXT_SIZE_LIMIT);
    set->use_stamp = 1;
}

static void path_set_destroy(SidePanelPathSet *set) {
    hash_index_destroy(&set->index);
    array_destroy(&set->paths);
    array_destroy(&set->text);
    *set = {};
}

static String path_set_path(const SidePanelPathSet *set, uint32_t path_index) {
    const SidePanelPath *path = &set->paths.items[path_index];
    return {set->text.items + path->text_offset, path->size};
}

static uint32_t path_set_find(const SidePanelPathSet *set, String path, uint64_t hash) {
    HashProbe probe;
    for (uint32_t path_index = hash_index_first(&set->index, hash, &probe); path_index != INVALID_INDEX;
         path_index = hash_index_next(&set->index, hash, &probe)) {
        if (string_equals(path_set_path(set, path_index), path)) return path_index;
    }
    return INVALID_INDEX;
}

// Closes the gaps that removed paths left, and with `should_drop_unused` also removes the paths
// that the rows derived last did not use.
static void path_set_pack(SidePanelPathSet *set, bool should_drop_unused) {
    hash_index_clear(&set->index);
    uint64_t kept_count = 0;
    uint64_t text_size = 0;
    for (uint64_t path_index = 0; path_index < set->paths.count; path_index += 1) {
        SidePanelPath path = set->paths.items[path_index];
        if (path.is_removed || (should_drop_unused && path.use_stamp < set->use_stamp)) continue;
        memmove(set->text.items + text_size, set->text.items + path.text_offset, path.size);
        path.text_offset = (uint32_t)text_size;
        set->paths.items[kept_count] = path;
        bool is_inserted =
            hash_index_insert(&set->index, hash_bytes(set->text.items + text_size, path.size), (uint32_t)kept_count);
        ASSERT(is_inserted);
        text_size += path.size;
        kept_count += 1;
    }
    if (kept_count != set->path_count) set->change_count += 1;
    if (should_drop_unused) set->dropped_use_stamp = set->use_stamp;
    set->paths.count = kept_count;
    set->text.count = text_size;
    set->path_count = (uint32_t)kept_count;
}

static bool path_set_has_room(const SidePanelPathSet *set, String path) {
    return set->path_count < SIDE_PANEL_TOGGLED_PATH_LIMIT && set->paths.count < set->paths.capacity &&
           path.size <= set->text.capacity - set->text.count;
}

// Whether rows that are being derived find `path` in the set, which marks it as used by them.
static bool path_set_use(SidePanelPathSet *set, String path) {
    uint32_t path_index = path_set_find(set, path, hash_bytes(path.data, path.size));
    if (path_index == INVALID_INDEX) return false;
    set->paths.items[path_index].use_stamp = set->use_stamp + 1;
    return true;
}

bool side_panel_path_set_contains(const SidePanelPathSet *set, String path) {
    return path_set_find(set, path, hash_bytes(path.data, path.size)) != INVALID_INDEX;
}

bool side_panel_path_set_insert(SidePanelPathSet *set, String path) {
    if (set->paths.capacity == 0 || path.size > PROJECT_FILE_PATH_SIZE_LIMIT) return false;
    uint64_t hash = hash_bytes(path.data, path.size);
    uint32_t found_index = path_set_find(set, path, hash);
    if (found_index != INVALID_INDEX) {
        set->paths.items[found_index].use_stamp = set->use_stamp + 1;
        return true;
    }
    if (!path_set_has_room(set, path) && set->paths.count > set->path_count) path_set_pack(set, false);
    // Dropping again makes no room before other rows were derived: a full set refuses in O(1).
    if (!path_set_has_room(set, path) && set->dropped_use_stamp != set->use_stamp) path_set_pack(set, true);
    if (!path_set_has_room(set, path)) return false;
    uint32_t path_index = (uint32_t)set->paths.count;
    SidePanelPath *added = array_append(&set->paths);
    uint8_t *text = array_append(&set->text, path.size);
    added->text_offset = (uint32_t)(set->text.count - path.size);
    added->size = (uint16_t)path.size;
    added->use_stamp = set->use_stamp + 1;
    if (path.size > 0) memcpy(text, path.data, path.size);
    bool is_inserted = hash_index_insert(&set->index, hash, path_index);
    ASSERT(is_inserted);
    set->path_count += 1;
    set->change_count += 1;
    return true;
}

bool side_panel_path_set_remove(SidePanelPathSet *set, String path) {
    uint64_t hash = hash_bytes(path.data, path.size);
    uint32_t path_index = path_set_find(set, path, hash);
    if (path_index == INVALID_INDEX) return false;
    hash_index_remove(&set->index, hash, path_index);
    set->paths.items[path_index].is_removed = true;
    set->path_count -= 1;
    set->change_count += 1;
    return true;
}

static void tree_create(SidePanelTree *tree) {
    *tree = {};
    tree->is_created = true;
    path_set_create(&tree->toggled);
    tree->rows[0] = array_create<SidePanelRow>(SIDE_PANEL_ROW_LIMIT);
    tree->rows[1] = array_create<SidePanelRow>(SIDE_PANEL_ROW_LIMIT);
    tree->selected_row = INVALID_INDEX;
    tree->row_to_show = INVALID_INDEX;
}

static void tree_return_index(App *app, const ProjectFileIndex **index) {
    if (*index != nullptr) project_files_return_index(app, *index);
    *index = nullptr;
}

static void tree_destroy(App *app, SidePanelTree *tree) {
    tree_return_index(app, &tree->shown_index);
    tree_return_index(app, &tree->derived_index);
    path_set_destroy(&tree->toggled);
    array_destroy(&tree->rows[0]);
    array_destroy(&tree->rows[1]);
    *tree = {};
}

static const Array<SidePanelRow> *tree_shown_rows(const SidePanelTree *tree) {
    return &tree->rows[tree->shown_list];
}

// The first of `rows` whose item_index is not below `item_index`. O(log2(rows)).
static uint32_t rows_lower_bound(const Array<SidePanelRow> *rows, uint32_t item_index) {
    uint64_t low = 0;
    uint64_t high = rows->count;
    while (low < high) {
        uint64_t middle = low + (high - low) / 2;
        if (rows->items[middle].item_index < item_index) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return (uint32_t)low;
}

static uint32_t rows_find_item(const Array<SidePanelRow> *rows, uint32_t item_index) {
    uint32_t row_index = rows_lower_bound(rows, item_index);
    if (row_index == rows->count) return INVALID_INDEX;
    const SidePanelRow *row = &rows->items[row_index];
    return row->item_index == item_index && row->kind == SidePanelRowKind::Item ? row_index : INVALID_INDEX;
}

static bool files_row_path(const SidePanelTree *tree, uint32_t row_index, uint8_t *path, uint64_t path_capacity,
                           uint64_t *path_size) {
    const Array<SidePanelRow> *rows = tree_shown_rows(tree);
    *path_size = 0;
    if (row_index >= rows->count || tree->shown_index == nullptr) return false;
    const SidePanelRow *row = &rows->items[row_index];
    uint32_t item_index = row->item_index;
    if (row->kind != SidePanelRowKind::Item) {
        item_index = row->parent_row != INVALID_INDEX ? rows->items[row->parent_row].item_index : PROJECT_FILE_ROOT_INDEX;
    }
    return project_file_index_path(tree->shown_index, item_index, path, path_capacity, path_size);
}

static bool tree_row_path(const SidePanelTree *tree, SidePanelTreeKind kind, uint32_t row_index, uint8_t *path,
                          uint64_t path_capacity, uint64_t *path_size) {
    *path_size = 0;
    if (kind != SidePanelTreeKind::Files) return false;
    return files_row_path(tree, row_index, path, path_capacity, path_size);
}

static void tree_set_reference(const SidePanelTree *tree, SidePanelTreeKind kind, uint32_t row_index,
                               SidePanelRowReference *reference) {
    uint64_t path_size = 0;
    *reference = {};
    if (!tree_row_path(tree, kind, row_index, reference->path, sizeof(reference->path), &path_size)) return;
    reference->path_size = (uint32_t)path_size;
    reference->kind = tree_shown_rows(tree)->items[row_index].kind;
}

// The shown row that `reference` names, or INVALID_INDEX. Files: one project_file_index_find, a
// bisection, and at most SIDE_PANEL_DEPTH_LIMIT rows behind the last entry of a directory.
static uint32_t files_find_reference(const SidePanelTree *tree, const SidePanelRowReference *reference) {
    const ProjectFileIndex *index = tree->shown_index;
    const Array<SidePanelRow> *rows = tree_shown_rows(tree);
    if (index == nullptr || index->entry_count == 0) return INVALID_INDEX;
    uint32_t item_index = project_file_index_find(index, {reference->path, reference->path_size});
    if (item_index == INVALID_INDEX) return INVALID_INDEX;
    if (reference->kind == SidePanelRowKind::Item) return rows_find_item(rows, item_index);
    uint32_t parent_row = INVALID_INDEX;
    if (item_index != PROJECT_FILE_ROOT_INDEX) {
        parent_row = rows_find_item(rows, item_index);
        if (parent_row == INVALID_INDEX) return INVALID_INDEX;
    }
    uint32_t last_item = index->entries[item_index].end_index - 1;
    for (uint32_t row_index = rows_lower_bound(rows, last_item);
         row_index < rows->count && rows->items[row_index].item_index == last_item; row_index += 1) {
        const SidePanelRow *row = &rows->items[row_index];
        if (row->kind == reference->kind && row->parent_row == parent_row) return row_index;
    }
    return INVALID_INDEX;
}

static uint32_t tree_find_reference(const SidePanelTree *tree, SidePanelTreeKind kind,
                                    const SidePanelRowReference *reference) {
    if (kind != SidePanelTreeKind::Files) return INVALID_INDEX;
    return files_find_reference(tree, reference);
}

static void tree_select_row(SidePanelTree *tree, SidePanelTreeKind kind, uint32_t row_index) {
    tree->selected_row = row_index < tree_shown_rows(tree)->count ? row_index : INVALID_INDEX;
    tree->selected = {};
    if (tree->selected_row != INVALID_INDEX) tree_set_reference(tree, kind, row_index, &tree->selected);
}

static bool rows_append(Array<SidePanelRow> *rows, uint32_t item_index, uint32_t parent_row, uint32_t depth,
                        SidePanelRowKind kind, bool is_directory, bool is_expanded) {
    SidePanelRow *row = array_append(rows);
    if (row == nullptr) return false;
    row->item_index = item_index;
    row->parent_row = parent_row;
    row->depth = (uint8_t)depth;
    row->kind = kind;
    row->is_directory = is_directory;
    row->is_expanded = is_expanded;
    return true;
}

static void files_begin_deriving(App *app, uint32_t project_index, SidePanelTree *tree) {
    tree_return_index(app, &tree->derived_index);
    tree->derived_index = project_files_lend_index(app, project_index);
    tree->is_deriving = true;
    tree->derived_generation = tree->derived_index != nullptr ? tree->derived_index->generation : 0;
    tree->derived_change_count = tree->toggled.change_count;
    tree->derived_next_item = 1;
    tree->derived_open_count = 1;
    tree->derived_open_items[0] = PROJECT_FILE_ROOT_INDEX;
    tree->derived_open_rows[0] = INVALID_INDEX;
    tree->derived_path_sizes[0] = 0;
    array_clear(&tree->rows[1 - tree->shown_list]);
}

// Leaves the open directories deeper than `open_count`; one that a limit cut says so behind its rows.
static bool files_close_directories(SidePanelTree *tree, Array<SidePanelRow> *rows, uint32_t open_count) {
    const ProjectFileIndex *index = tree->derived_index;
    while (tree->derived_open_count > open_count) {
        tree->derived_open_count -= 1;
        uint32_t depth = tree->derived_open_count;
        uint32_t item_index = tree->derived_open_items[depth];
        const ProjectFileEntry *entry = &index->entries[item_index];
        SidePanelRowKind kind = SidePanelRowKind::Item;
        if (entry->is_truncated || (depth == 0 && index->is_truncated)) {
            kind = SidePanelRowKind::MoreEntries;
        } else if (depth == 0 && entry->is_unreadable) {
            kind = SidePanelRowKind::Unreadable;
        } else if (depth == 0 && !index->is_complete) {
            kind = SidePanelRowKind::Listing;
        }
        if (kind == SidePanelRowKind::Item) continue;
        if (!rows_append(rows, entry->end_index - 1, tree->derived_open_rows[depth], depth, kind, false, false))
            return false;
    }
    return true;
}

// What stands below an expanded directory whose entries are not in the index.
static SidePanelRowKind files_unlisted_row_kind(const App *app, uint32_t project_index, const ProjectFileIndex *index,
                                                const ProjectFileEntry *entry, String path) {
    if (entry->is_unreadable) return SidePanelRowKind::Unreadable;
    if (entry->is_truncated) return SidePanelRowKind::MoreEntries;
    if (!entry->is_ignored) return index->is_complete ? SidePanelRowKind::Item : SidePanelRowKind::Listing;
    return project_files_is_directory_requested(app, project_index, path) ? SidePanelRowKind::Listing
                                                                          : SidePanelRowKind::Item;
}

// Derives rows from entries until `budget` is used up. True when the rows are complete. At
// SIDE_PANEL_ROW_LIMIT the rows end there and count as complete, and `is_cut` says so.
static bool files_derive_rows(App *app, uint32_t project_index, SidePanelTree *tree, uint32_t budget, bool *is_cut) {
    const ProjectFileIndex *index = tree->derived_index;
    Array<SidePanelRow> *rows = &tree->rows[1 - tree->shown_list];
    *is_cut = false;
    if (index == nullptr || index->entry_count == 0) return true;
    uint32_t next_item = tree->derived_next_item;
    while (budget > 0 && next_item < index->entry_count) {
        budget -= 1;
        const ProjectFileEntry *entry = &index->entries[next_item];
        uint32_t depth = entry->depth;
        bool is_entry_valid = depth > 0 && depth <= SIDE_PANEL_DEPTH_LIMIT && depth <= tree->derived_open_count &&
                              entry->end_index > next_item;
        if (!is_entry_valid) break;
        if (!files_close_directories(tree, rows, depth)) break;
        uint32_t parent_row = tree->derived_open_rows[depth - 1];
        if (entry->kind != ProjectFileKind::Directory) {
            if (!rows_append(rows, next_item, parent_row, depth - 1, SidePanelRowKind::Item, false, false)) break;
            next_item += 1;
            continue;
        }
        uint64_t path_size = tree->derived_path_sizes[depth - 1];
        String name = project_file_index_name(index, next_item);
        bool has_path = path_size + 1 + name.size <= sizeof(tree->derived_path);
        if (has_path) {
            if (depth > 1) {
                tree->derived_path[path_size] = '/';
                path_size += 1;
            }
            memcpy(tree->derived_path + path_size, name.data, name.size);
            path_size += name.size;
        }
        String path = {tree->derived_path, path_size};
        // A directory is looked up in the set by its whole path, which costs what several files do.
        budget -= minimum(budget, SIDE_PANEL_DIRECTORY_COST - 1 + (uint32_t)(path_size / SIDE_PANEL_PATH_BYTES_PER_ENTRY));
        bool is_expanded = has_path && path_set_use(&tree->toggled, path);
        bool has_rows = is_expanded && entry->is_listed && depth < SIDE_PANEL_DEPTH_LIMIT;
        SidePanelRowKind unlisted_kind = SidePanelRowKind::Item;
        if (is_expanded && !has_rows) {
            unlisted_kind = entry->is_listed ? SidePanelRowKind::MoreEntries
                                             : files_unlisted_row_kind(app, project_index, index, entry, path);
            is_expanded = unlisted_kind != SidePanelRowKind::Item;
        }
        uint32_t row_index = (uint32_t)rows->count;
        if (!rows_append(rows, next_item, parent_row, depth - 1, SidePanelRowKind::Item, true, is_expanded)) break;
        if (has_rows) {
            tree->derived_open_items[depth] = next_item;
            tree->derived_open_rows[depth] = row_index;
            tree->derived_path_sizes[depth] = (uint16_t)path_size;
            tree->derived_open_count = depth + 1;
            next_item += 1;
            continue;
        }
        if (unlisted_kind != SidePanelRowKind::Item &&
            !rows_append(rows, entry->end_index - 1, row_index, depth, unlisted_kind, false, false)) {
            break;
        }
        next_item = entry->end_index;
    }
    tree->derived_next_item = next_item;
    if (next_item < index->entry_count && budget == 0) return false;
    // Complete, or cut: by the row limit, or by an index that is not what its contract says.
    *is_cut = next_item < index->entry_count || !files_close_directories(tree, rows, 0);
    return true;
}

static uint64_t files_generation(const App *app, uint32_t project_index) {
    return project_files_index(app, project_index)->generation;
}

// Remembers the row at the top of the shown rows, so that the rows that follow them keep it there.
static void tree_keep_top(const App *app, SidePanelTree *tree, SidePanelTreeKind kind) {
    double row_height = app->ui.metrics.row_height;
    const Array<SidePanelRow> *rows = tree_shown_rows(tree);
    if (tree->has_top || !tree->has_shown_rows || !(tree->scroll_y > 0.0) || !(row_height > 0.0)) return;
    double top_row = floor(tree->scroll_y / row_height);
    if (!(top_row < (double)rows->count)) return;
    tree_set_reference(tree, kind, (uint32_t)top_row, &tree->top);
    tree->top_offset = (float)(tree->scroll_y - top_row * row_height);
    tree->has_top = true;
}

// The derived rows are complete: they become the shown rows, with the same row at the top and the
// same row selected where those are still there.
static void tree_show_derived_rows(App *app, SidePanelTree *tree, SidePanelTreeKind kind) {
    tree_keep_top(app, tree, kind);
    tree_return_index(app, &tree->shown_index);
    tree->shown_index = tree->derived_index;
    tree->derived_index = nullptr;
    array_clear(&tree->rows[tree->shown_list]);
    array_release_unused(&tree->rows[tree->shown_list]);
    tree->shown_list = 1 - tree->shown_list;
    // Rows of another index may have another selected row and another one at the top.
    if (tree->shown_generation != tree->derived_generation) session_request_write(app);
    tree->shown_generation = tree->derived_generation;
    tree->shown_change_count = tree->derived_change_count;
    tree->has_shown_rows = true;
    tree->is_deriving = false;
    tree->toggled.use_stamp += 1;
    tree->row_to_show = INVALID_INDEX;
    const Array<SidePanelRow> *rows = tree_shown_rows(tree);
    // Before the first index there is nothing to find a row in: what the session named waits.
    bool has_selected = tree->selected.path_size > 0 || tree->selected.kind != SidePanelRowKind::Item;
    if (has_selected && tree->shown_generation != 0) {
        uint32_t found_row = tree_find_reference(tree, kind, &tree->selected);
        uint32_t near_row = rows->count > 0 ? minimum(tree->selected_row, (uint32_t)rows->count - 1) : INVALID_INDEX;
        if (found_row != INVALID_INDEX) {
            tree->selected_row = found_row;
        } else {
            tree_select_row(tree, kind, tree->selected_row != INVALID_INDEX ? near_row : INVALID_INDEX);
        }
    } else if (!has_selected) {
        tree->selected_row = INVALID_INDEX;
    }
    if (tree->has_top && tree->shown_generation != 0) {
        uint32_t top_row = tree_find_reference(tree, kind, &tree->top);
        if (top_row != INVALID_INDEX) tree->scroll_y = (double)top_row * app->ui.metrics.row_height + tree->top_offset;
        tree->has_top = false;
    }
    app->is_draw_needed = true;
}

// Gives up the shown rows of a tree that is not drawn and whose source moved on, with the index
// they hold; they are derived anew when the tree is drawn again.
static void tree_drop_rows(App *app, SidePanelTree *tree, SidePanelTreeKind kind) {
    if (tree->is_deriving) {
        tree_return_index(app, &tree->derived_index);
        tree->is_deriving = false;
    }
    if (!tree->has_shown_rows) return;
    tree_keep_top(app, tree, kind);
    tree_return_index(app, &tree->shown_index);
    tree->has_shown_rows = false;
    tree->shown_generation = 0;
    array_clear(&tree->rows[0]);
    array_clear(&tree->rows[1]);
    array_release_unused(&tree->rows[0]);
    array_release_unused(&tree->rows[1]);
    tree->row_to_show = INVALID_INDEX;
}

static void files_update_rows(App *app, uint32_t project_index) {
    SidePanel *panel = &app->projects[project_index].side_panel;
    SidePanelTree *tree = &panel->trees[(uint32_t)SidePanelTreeKind::Files];
    uint64_t generation = files_generation(app, project_index);
    uint64_t change_count = tree->toggled.change_count;
    bool is_current =
        tree->has_shown_rows && tree->shown_generation == generation && tree->shown_change_count == change_count;
    if (tree->is_deriving && tree->derived_change_count != change_count) {
        tree_return_index(app, &tree->derived_index);
        tree->is_deriving = false;
    }
    if (is_current) return;
    if (!tree->is_deriving) files_begin_deriving(app, project_index, tree);
    bool is_cut = false;
    panel->derive_step_count += 1;
    if (!files_derive_rows(app, project_index, tree, panel->row_budget, &is_cut)) {
        app_request_frame(app);
        return;
    }
    tree_show_derived_rows(app, tree, SidePanelTreeKind::Files);
    if (is_cut && !tree->is_row_limit_reported) {
        status_line_set_message(app, MessageKind::Warning,
                                string_literal("the side panel does not show all files: there are too many rows"));
    }
    tree->is_row_limit_reported = is_cut;
    // A newer index arrived, or the set dropped paths, while these rows were derived.
    if (tree->shown_generation != generation || tree->shown_change_count != tree->toggled.change_count) {
        app_request_frame(app);
    }
}

static SidePanelTree *panel_files_tree(SidePanel *panel) {
    return &panel->trees[(uint32_t)SidePanelTreeKind::Files];
}

static bool files_are_rows_current(const App *app, uint32_t project_index) {
    const SidePanelTree *tree = &app->projects[project_index].side_panel.trees[(uint32_t)SidePanelTreeKind::Files];
    return tree->has_shown_rows && !tree->is_deriving && tree->shown_generation == files_generation(app, project_index) &&
           tree->shown_change_count == tree->toggled.change_count;
}

// Follows the active tab: finds the entry of its file and, when another file became active,
// expands the directories above it and asks the draw to bring its row into view.
static void files_update_active_file(App *app, uint32_t project_index) {
    SidePanel *panel = &app->projects[project_index].side_panel;
    SidePanelTree *tree = panel_files_tree(panel);
    uint32_t tab_index = app_active_tab(app);
    String path = {};
    if (tab_index != INVALID_INDEX) path = app_document_path(app, app->tabs[tab_index].document_index);
    String directory = project_path(app, project_index);
    bool is_inside = path.size > directory.size && path_is_inside(directory, path);
    String relative_path = is_inside ? path_relative_to(directory, path) : String{};
    uint64_t path_hash = is_inside ? (hash_bytes(path.data, path.size) | 1) : 0;
    if (path_hash != panel->active_path_hash) {
        panel->active_path_hash = path_hash;
        panel->should_show_active_file = is_inside && !panel->is_view_restored;
        panel->active_item_generation = UINT64_MAX;
    }
    panel->is_view_restored = false;
    if (!tree->has_shown_rows) return;
    if (panel->active_item_generation != tree->shown_generation) {
        panel->active_item_generation = tree->shown_generation;
        panel->active_item = INVALID_INDEX;
        if (is_inside && tree->shown_index != nullptr && tree->shown_index->entry_count > 0) {
            panel->active_item = project_file_index_find(tree->shown_index, relative_path);
        }
        app->is_draw_needed = true;
    }
    if (!panel->should_show_active_file || panel->active_item == INVALID_INDEX) return;
    if (!files_are_rows_current(app, project_index)) return;
    uint64_t change_count = tree->toggled.change_count;
    for (uint64_t offset = string_find_byte(relative_path, '/', 0); offset != INVALID_OFFSET;
         offset = string_find_byte(relative_path, '/', offset + 1)) {
        if (!side_panel_path_set_insert(&tree->toggled, string_slice(relative_path, 0, offset))) {
            panel->should_show_active_file = false;
            return;
        }
    }
    if (tree->toggled.change_count != change_count) return;
    panel->should_show_active_file = false;
    uint32_t row_index = rows_find_item(tree_shown_rows(tree), panel->active_item);
    if (row_index == INVALID_INDEX) return;
    tree_select_row(tree, SidePanelTreeKind::Files, row_index);
    tree->row_to_show = row_index;
    app->is_draw_needed = true;
    session_request_write(app);
}

// Takes back the path that the status line shows for the row under the pointer.
static void panel_clear_hover_message(App *app, SidePanel *panel) {
    if (panel->hover_message_hash == 0) return;
    String message = status_line_message(app);
    bool is_shown = app->status_line.message_kind == MessageKind::Information &&
                    (hash_bytes(message.data, message.size) | 1) == panel->hover_message_hash;
    if (is_shown) status_line_set_message(app, MessageKind::Information, {});
    panel->hover_message_hash = 0;
    panel->hover_path_hash = 0;
}

void side_panel_create(App *app, uint32_t project_index) {
    SidePanel *panel = &app->projects[project_index].side_panel;
    *panel = {};
    panel->is_created = true;
    panel->row_budget = SIDE_PANEL_ROW_BUDGET;
    panel->active_item = INVALID_INDEX;
    panel->active_item_generation = UINT64_MAX;
    tree_create(panel_files_tree(panel));
}

void side_panel_destroy(App *app, uint32_t project_index) {
    SidePanel *panel = &app->projects[project_index].side_panel;
    panel_clear_hover_message(app, panel);
    for (uint32_t kind = 0; kind < TREE_COUNT; kind += 1) {
        if (panel->trees[kind].is_created) tree_destroy(app, &panel->trees[kind]);
    }
    *panel = {};
}

void side_panel_update(App *app) {
    bool is_panel_shown = app->is_side_panel_visible && app->active_project_index != INVALID_INDEX;
    if (app->focus == Focus::SidePanel && !is_panel_shown) app->focus = Focus::EditorArea;
    for (uint32_t project_index = 0; project_index < APP_PROJECT_LIMIT; project_index += 1) {
        SidePanel *panel = &app->projects[project_index].side_panel;
        if (!app->projects[project_index].is_used || !panel->is_created) continue;
        SidePanelTree *tree = panel_files_tree(panel);
        if (!is_panel_shown || project_index != app->active_project_index) {
            panel_clear_hover_message(app, panel);
            bool is_stale = tree->has_shown_rows && tree->shown_generation != files_generation(app, project_index);
            if (tree->is_deriving || is_stale) tree_drop_rows(app, tree, SidePanelTreeKind::Files);
            continue;
        }
        files_update_rows(app, project_index);
        uint64_t change_count = tree->toggled.change_count;
        files_update_active_file(app, project_index);
        if (tree->toggled.change_count != change_count) {
            files_update_rows(app, project_index);
            files_update_active_file(app, project_index);
        }
        // The focus came before the rows did, or the selected row went away with its entry.
        bool has_selected = tree->selected.path_size > 0 || tree->selected.kind != SidePanelRowKind::Item;
        bool is_focused = app->focus == Focus::SidePanel && panel->shown_tree == SidePanelTreeKind::Files;
        if (is_focused && !has_selected && tree->selected_row == INVALID_INDEX && tree_shown_rows(tree)->count > 0) {
            tree_select_row(tree, SidePanelTreeKind::Files, 0);
            app->is_draw_needed = true;
        }
    }
}

void side_panel_execute_job(Job *) {}

void side_panel_handle_job(App *, uint32_t) {}

const SidePanelRow *side_panel_rows(const App *app, uint32_t project_index, SidePanelTreeKind kind, uint32_t *row_count) {
    const SidePanelTree *tree = &app->projects[project_index].side_panel.trees[(uint32_t)kind];
    const Array<SidePanelRow> *rows = tree_shown_rows(tree);
    *row_count = (uint32_t)rows->count;
    return rows->items;
}

bool side_panel_row_path(const App *app, uint32_t project_index, SidePanelTreeKind kind, uint32_t row_index, uint8_t *path,
                         uint64_t path_capacity, uint64_t *path_size) {
    const SidePanelTree *tree = &app->projects[project_index].side_panel.trees[(uint32_t)kind];
    return tree_row_path(tree, kind, row_index, path, path_capacity, path_size);
}

bool side_panel_is_deriving(const App *app, uint32_t project_index) {
    const SidePanel *panel = &app->projects[project_index].side_panel;
    if (!panel->is_created || panel->shown_tree != SidePanelTreeKind::Files) return false;
    return !files_are_rows_current(app, project_index);
}

uint32_t side_panel_index_hold_count(const App *app, const ProjectFileIndex *index) {
    uint32_t count = 0;
    if (index == nullptr) return 0;
    for (uint32_t project_index = 0; project_index < APP_PROJECT_LIMIT; project_index += 1) {
        const SidePanelTree *tree = &app->projects[project_index].side_panel.trees[(uint32_t)SidePanelTreeKind::Files];
        count += (tree->shown_index == index ? 1 : 0) + (tree->derived_index == index ? 1 : 0);
    }
    return count;
}

SidePanelChange side_panel_file_change(const App *, uint32_t, String) {
    return {};
}

bool side_panel_changed_file_count(const App *, uint32_t, uint64_t *count) {
    *count = 0;
    return false;
}

static void panel_report_path(App *app, String problem, String path, String reason) {
    StringBuilder message = status_line_begin_message(app, MessageKind::Error);
    string_builder_append(&message, problem);
    status_line_append_path(&message, path);
    string_builder_append(&message, reason);
    status_line_end_message(app, &message);
}

// An index keeps every path within PROJECT_FILE_PATH_SIZE_LIMIT; for one that does not, the row
// says so instead of doing nothing.
static void files_report_long_path(App *app, const SidePanelTree *tree, uint32_t row_index, String problem) {
    uint32_t item_index = tree_shown_rows(tree)->items[row_index].item_index;
    panel_report_path(app, problem, project_file_index_name(tree->shown_index, item_index),
                      string_literal(": its path is too long"));
}

static void files_toggle_row(App *app, uint32_t project_index, uint32_t row_index) {
    SidePanelTree *tree = panel_files_tree(&app->projects[project_index].side_panel);
    const SidePanelRow *row = &tree_shown_rows(tree)->items[row_index];
    uint8_t path_bytes[PROJECT_FILE_PATH_SIZE_LIMIT];
    uint64_t path_size = 0;
    if (!files_row_path(tree, row_index, path_bytes, sizeof(path_bytes), &path_size)) {
        files_report_long_path(app, tree, row_index, string_literal("cannot expand "));
        return;
    }
    String path = {path_bytes, path_size};
    const ProjectFileEntry *entry = &tree->shown_index->entries[row->item_index];
    app->is_draw_needed = true;
    if (row->is_expanded) {
        side_panel_path_set_remove(&tree->toggled, path);
        if (entry->is_ignored) project_files_remove_requested_directory(app, project_index, path);
        return;
    }
    if (!side_panel_path_set_insert(&tree->toggled, path)) {
        panel_report_path(app, string_literal("cannot expand "), path,
                          string_literal(": too many directories are expanded; collapse one first"));
        return;
    }
    bool is_request_needed = entry->is_ignored && !entry->is_listed && !entry->is_unreadable && !entry->is_truncated;
    if (is_request_needed && !project_files_add_requested_directory(app, project_index, path)) {
        side_panel_path_set_remove(&tree->toggled, path);
    }
}

// Opens the file of a row in a tab of the project. A few system calls on the calling thread,
// whatever the size of the file.
static void files_open_row(App *app, uint32_t project_index, uint32_t row_index) {
    SidePanelTree *tree = panel_files_tree(&app->projects[project_index].side_panel);
    uint8_t path_bytes[PROJECT_FILE_PATH_SIZE_LIMIT];
    uint64_t path_size = 0;
    if (!files_row_path(tree, row_index, path_bytes, sizeof(path_bytes), &path_size)) {
        files_report_long_path(app, tree, row_index, string_literal("cannot open "));
        return;
    }
    String relative_path = {path_bytes, path_size};
    Arena *arena = &app->frame_arena;
    uint64_t used_size = arena->used_size;
    String path = path_join(project_path(app, project_index), relative_path, arena);
    String resolved_path = {};
    FileIdentity identity = {};
    FileResult result = path.data != nullptr ? file_path_resolve(path, arena, &resolved_path) : FileResult::ArenaFull;
    if (result == FileResult::Ok) result = file_identity_read(resolved_path, &identity);
    if (result == FileResult::Ok && !identity.is_present) result = FileResult::NotFound;
    if (result != FileResult::Ok) {
        StringBuilder message = status_line_begin_message(app, MessageKind::Error);
        string_builder_append(&message, string_literal("cannot open "));
        status_line_append_path(&message, relative_path);
        string_builder_append(&message, string_literal(": "));
        file_result_append_message(&message, result);
        status_line_end_message(app, &message);
    } else if ((identity.mode & S_IFMT) == S_IFDIR) {
        panel_report_path(app, string_literal("cannot open "), relative_path,
                          string_literal(": it is a symbolic link to a directory"));
    } else if (tab_open(app, project_index, resolved_path) != INVALID_INDEX) {
        editing_end_composition(app);
        app->focus = Focus::EditorArea;
    }
    arena_rewind(arena, used_size);
    app->is_draw_needed = true;
}

// What a press or Return does to a row of the shown tree.
static void panel_activate_row(App *app, uint32_t project_index, uint32_t row_index) {
    SidePanel *panel = &app->projects[project_index].side_panel;
    if (panel->shown_tree != SidePanelTreeKind::Files) return;
    const Array<SidePanelRow> *rows = tree_shown_rows(panel_files_tree(panel));
    if (row_index >= rows->count || rows->items[row_index].kind != SidePanelRowKind::Item) return;
    if (rows->items[row_index].is_directory) {
        files_toggle_row(app, project_index, row_index);
    } else {
        files_open_row(app, project_index, row_index);
    }
}

static void panel_take_focus(App *app) {
    if (app->focus == Focus::SidePanel) return;
    editing_end_composition(app);
    app->focus = Focus::SidePanel;
    app->is_draw_needed = true;
}

bool side_panel_handle_command(App *app, Command command) {
    if (command != Command::ShowFiles && command != Command::ShowChanges) return false;
    if (app->active_project_index == INVALID_INDEX) {
        status_line_set_message(app, MessageKind::Warning,
                                string_literal("the side panel needs a project: add one first (Shift+Command+O)"));
        return false;
    }
    SidePanel *panel = &app->projects[app->active_project_index].side_panel;
    panel->shown_tree = command == Command::ShowFiles ? SidePanelTreeKind::Files : SidePanelTreeKind::Changes;
    app->is_side_panel_visible = true;
    panel_take_focus(app);
    SidePanelTree *tree = &panel->trees[(uint32_t)panel->shown_tree];
    if (tree->is_created && tree->selected_row == INVALID_INDEX) tree_select_row(tree, panel->shown_tree, 0);
    tree->should_show_selected_row = true;
    app->is_draw_needed = true;
    return true;
}

bool side_panel_handle_key(App *app, const PlatformEvent *event) {
    if (app->focus != Focus::SidePanel) return false;
    if (app->active_project_index == INVALID_INDEX || !app->is_side_panel_visible) return false;
    if (event->kind != PlatformEventKind::KeyPress) return true;
    if (event->modifiers != 0) return false;
    bool is_panel_key = event->key == Key::Escape || event->key == Key::Return || event->key == Key::Up ||
                        event->key == Key::Down || event->key == Key::Left || event->key == Key::Right ||
                        event->key == Key::PageUp || event->key == Key::PageDown || event->key == Key::Home ||
                        event->key == Key::End;
    if (!is_panel_key) return false;
    status_line_dismiss_problem(app);
    uint32_t project_index = app->active_project_index;
    SidePanel *panel = &app->projects[project_index].side_panel;
    SidePanelTree *tree = &panel->trees[(uint32_t)panel->shown_tree];
    if (event->key == Key::Escape) {
        app->focus = Focus::EditorArea;
        return true;
    }
    const Array<SidePanelRow> *rows = tree_shown_rows(tree);
    int64_t row_count = (int64_t)rows->count;
    // Rows that were given up leave the number of the selected row behind until there are rows again.
    int64_t selected_row = tree->selected_row < rows->count ? (int64_t)tree->selected_row : -1;
    int64_t page_row_count = maximum<int64_t>((int64_t)panel->page_row_count - 1, 1);
    const SidePanelRow *row = selected_row >= 0 ? &rows->items[selected_row] : nullptr;
    int64_t wanted_row = selected_row;
    bool should_toggle = false;
    switch (event->key) {
    case Key::Up: wanted_row = selected_row - 1; break;
    case Key::Down: wanted_row = selected_row + 1; break;
    case Key::PageUp: wanted_row = selected_row - page_row_count; break;
    case Key::PageDown: wanted_row = selected_row + page_row_count; break;
    case Key::Home: wanted_row = 0; break;
    case Key::End: wanted_row = row_count - 1; break;
    case Key::Right:
        if (row == nullptr || !row->is_directory) break;
        if (!row->is_expanded) {
            should_toggle = true;
        } else if (selected_row + 1 < row_count && rows->items[selected_row + 1].parent_row == (uint32_t)selected_row) {
            wanted_row = selected_row + 1;
        }
        break;
    case Key::Left:
        if (row == nullptr) break;
        if (row->is_directory && row->is_expanded) {
            should_toggle = true;
        } else if (row->parent_row != INVALID_INDEX) {
            wanted_row = row->parent_row;
        }
        break;
    case Key::Return:
        if (row != nullptr) panel_activate_row(app, project_index, (uint32_t)selected_row);
        break;
    default: return false;
    }
    if (should_toggle) panel_activate_row(app, project_index, (uint32_t)selected_row);
    if (row_count > 0 && tree->is_created) {
        wanted_row = clamp<int64_t>(wanted_row, 0, row_count - 1);
        if (wanted_row != selected_row) tree_select_row(tree, panel->shown_tree, (uint32_t)wanted_row);
    }
    tree->should_show_selected_row = true;
    panel->should_show_active_file = false;
    app->is_draw_needed = true;
    return true;
}

// What one row shows; the tree it belongs to fills this in.
struct RowContent {
    String marker;            // one cell in front of the name; empty for none
    ThemeColor marker_color;
    String name;
    String name_suffix;       // drawn behind a name that was not cut: "/" for a directory
    ThemeColor name_color;
    FontStyle name_style;
    bool has_mark;            // a small square behind the name, in mark_color
    ThemeColor mark_color;
    bool is_active;           // the row of the active tab's file
};

static String row_kind_text(SidePanelRowKind kind) {
    switch (kind) {
    case SidePanelRowKind::Listing: return string_literal("listing");
    case SidePanelRowKind::Unreadable: return string_literal("cannot be read");
    case SidePanelRowKind::MoreEntries: return string_literal("more entries not shown");
    default: return {};
    }
}

static RowContent files_row_content(const App *app, uint32_t project_index, const SidePanelRow *row, String path) {
    const SidePanel *panel = &app->projects[project_index].side_panel;
    const ProjectFileIndex *index = panel->trees[(uint32_t)SidePanelTreeKind::Files].shown_index;
    RowContent content = {};
    content.name_color = ThemeColor::TextDim;
    content.name_style = FontStyle::Italic;
    content.name = row_kind_text(row->kind);
    if (row->kind != SidePanelRowKind::Item) return content;
    const ProjectFileEntry *entry = &index->entries[row->item_index];
    SidePanelChange change = side_panel_file_change(app, project_index, path);
    content.name = project_file_index_name(index, row->item_index);
    content.name_style = FontStyle::Regular;
    content.name_color = ThemeColor::Text;
    if (entry->is_ignored) {
        content.name_color = ThemeColor::TextDim;
    } else if (change.is_changed) {
        content.name_color = change.color;
    }
    content.has_mark = row->is_directory && change.has_changed_files;
    content.mark_color = ThemeColor::DiffModifiedMarker;
    if (row->is_directory) {
        content.marker = row->is_expanded ? string_literal("\xE2\x96\xBE") : string_literal("\xE2\x96\xB8");
        content.marker_color = entry->is_ignored ? ThemeColor::TextDim : ThemeColor::Text;
        content.name_suffix = string_literal("/");
    }
    content.is_active = panel->active_item == row->item_index &&
                        panel->active_item_generation == panel->trees[(uint32_t)SidePanelTreeKind::Files].shown_generation;
    if (content.is_active) content.name_style = FontStyle::Bold;
    return content;
}

// Draws the content of a row: indentation, marker, name, mark. O(cells of the row).
static void panel_draw_row(App *app, Rectangle rectangle, uint32_t depth, const RowContent *content) {
    Ui *ui = &app->ui;
    const UiMetrics *metrics = &ui->metrics;
    float cell_count_exact = floorf((rectangle.width - metrics->cell_width) / metrics->cell_width);
    uint32_t cell_count = cell_count_exact >= 1.0f ? (uint32_t)minimum(cell_count_exact, 4096.0f) : 0;
    uint32_t indent_limit =
        cell_count > SIDE_PANEL_NAME_CELL_MINIMUM + 2 ? cell_count - SIDE_PANEL_NAME_CELL_MINIMUM - 2 : 0;
    uint32_t indent = minimum(depth * SIDE_PANEL_INDENT_CELL_COUNT, minimum(indent_limit, cell_count / 2));
    float x = rectangle.x + floorf(metrics->cell_width / 2.0f) + (float)indent * metrics->cell_width;
    float y = rectangle.y + metrics->padding_y;
    if (content->is_active) {
        float bar_width = maximum(floorf(metrics->cell_width / 4.0f), 2.0f * metrics->border);
        draw_list_add_rectangle(ui->draw_list, {rectangle.x, rectangle.y, bar_width, rectangle.height},
                                app->theme.colors[(uint32_t)ThemeColor::Accent]);
    }
    if (cell_count < indent + 3) return;
    if (content->marker.size > 0) ui_text(ui, x, y, content->marker, content->marker_color, FontStyle::Regular, 1);
    x += 2.0f * metrics->cell_width;
    uint32_t name_cell_limit = cell_count - indent - 2;
    uint32_t used_cell_count =
        app_draw_text(app, x, y, content->name, content->name_color, content->name_style, name_cell_limit);
    x += (float)used_cell_count * metrics->cell_width;
    if (content->name_suffix.size > 0 && used_cell_count < name_cell_limit) {
        used_cell_count += ui_text(ui, x, y, content->name_suffix, content->name_color, content->name_style,
                                   name_cell_limit - used_cell_count);
        x = rectangle.x + floorf(metrics->cell_width / 2.0f) + (float)(indent + 2 + used_cell_count) * metrics->cell_width;
    }
    if (content->has_mark && used_cell_count + 2 <= name_cell_limit) {
        float size = maximum(floorf(metrics->cell_width / 2.0f), 2.0f * metrics->border);
        Rectangle mark = {x + metrics->cell_width, rectangle.y + floorf((rectangle.height - size) / 2.0f), size, size};
        draw_list_add_rectangle(ui->draw_list, mark, app->theme.colors[(uint32_t)content->mark_color]);
    }
}

static void panel_draw_line(App *app, Rectangle list, String text) {
    const UiMetrics *metrics = &app->ui.metrics;
    float cell_count = floorf((list.width - metrics->cell_width) / metrics->cell_width);
    if (cell_count < 1.0f) return;
    app_draw_text(app, list.x + floorf(metrics->cell_width / 2.0f), list.y + metrics->padding_y, text, ThemeColor::TextDim,
                  FontStyle::Regular, (uint32_t)minimum(cell_count, 4096.0f));
}

// Shows the path of the row under the pointer in the status line, once per row and only where no
// warning or error stands.
static void panel_set_hover_message(App *app, SidePanel *panel, String path) {
    uint64_t path_hash = path.size > 0 ? (hash_bytes(path.data, path.size) | 1) : 0;
    if (path_hash == panel->hover_path_hash) return;
    panel_clear_hover_message(app, panel);
    StatusLine *status_line = &app->status_line;
    if (path_hash == 0 || (status_line->message_size > 0 && status_line->message_kind != MessageKind::Information)) return;
    status_line_set_message(app, MessageKind::Information, path);
    String shown = status_line_message(app);
    panel->hover_path_hash = path_hash;
    panel->hover_message_hash = hash_bytes(shown.data, shown.size) | 1;
}

// Scrolls so that a row is in view: by as little as it takes, or to the middle of the list.
static void tree_scroll_to_row(SidePanelTree *tree, uint32_t row_index, double row_height, double list_height,
                               bool should_center) {
    double row_y = (double)row_index * row_height;
    bool is_in_view = row_y >= tree->scroll_y && row_y + row_height <= tree->scroll_y + list_height;
    if (is_in_view) return;
    if (should_center) {
        tree->scroll_y = row_y - floor((list_height - row_height) / 2.0);
    } else if (row_y < tree->scroll_y) {
        tree->scroll_y = row_y;
    } else {
        tree->scroll_y = row_y + row_height - list_height;
    }
}

// The rows of the shown tree in `list`, with the scrollbar when they do not fit. O(rows in view).
static void panel_draw_tree(App *app, uint32_t project_index, Rectangle list) {
    Ui *ui = &app->ui;
    const UiMetrics *metrics = &ui->metrics;
    SidePanel *panel = &app->projects[project_index].side_panel;
    SidePanelTreeKind kind = panel->shown_tree;
    SidePanelTree *tree = &panel->trees[(uint32_t)kind];
    const Array<SidePanelRow> *rows = tree_shown_rows(tree);
    bool is_focused = app->focus == Focus::SidePanel;
    double row_height = metrics->row_height;
    double list_height = list.height > 0.0f ? (double)list.height : 0.0;
    double content_height = (double)rows->count * row_height;
    panel->page_row_count = (uint32_t)maximum(floor(list_height / maximum(row_height, 1.0)), 1.0);

    uint64_t list_id = ui_id(string_literal("side panel list"), (uint64_t)project_index * TREE_COUNT + (uint64_t)kind);
    UiItemState list_state = ui_item(ui, list_id, list, true);
    if (list_state.was_pressed) panel_take_focus(app);
    float delta_x = 0.0f;
    float delta_y = 0.0f;
    if (ui_item_scroll(ui, list_id, &delta_x, &delta_y) && delta_y != 0.0f) {
        tree->scroll_y -= (double)delta_y;
        tree->should_show_selected_row = false;
        tree->row_to_show = INVALID_INDEX;
        panel->should_show_active_file = false;
    }
    if (tree->should_show_selected_row && tree->selected_row < rows->count) {
        tree_scroll_to_row(tree, tree->selected_row, row_height, list_height, false);
    }
    if (tree->row_to_show < rows->count) tree_scroll_to_row(tree, tree->row_to_show, row_height, list_height, true);
    tree->should_show_selected_row = false;
    tree->row_to_show = INVALID_INDEX;

    Rectangle rows_rectangle = list;
    bool has_scrollbar = content_height > list_height && list_height > 0.0;
    if (has_scrollbar) {
        float track_width = minimum(floorf(metrics->cell_width * 1.5f), list.width);
        rows_rectangle.width -= track_width;
        Rectangle track = {list.x + rows_rectangle.width, list.y, track_width, list.height};
        // The scrollbar reads the place as the rows will be laid out, so the layout clamps first.
        ui_list_layout(ui, rows_rectangle, rows->count, &tree->scroll_y);
        double scroll_limit = content_height - list_height;
        double scroll_fraction = tree->scroll_y / scroll_limit;
        if (ui_scrollbar(ui, ui_id(string_literal("side panel scrollbar"), list_id), track, list_height / content_height,
                         &scroll_fraction)) {
            tree->scroll_y = scroll_fraction * scroll_limit;
            panel->should_show_active_file = false;
            app->is_draw_needed = true;
        }
    }
    UiListLayout layout = ui_list_layout(ui, rows_rectangle, rows->count, &tree->scroll_y);

    uint32_t pressed_row = INVALID_INDEX;
    uint8_t hovered_path[PROJECT_FILE_PATH_SIZE_LIMIT];
    uint64_t hovered_path_size = 0;
    draw_list_push_clip(ui->draw_list, rows_rectangle);
    for (uint32_t offset = 0; offset < layout.row_count; offset += 1) {
        uint32_t row_index = (uint32_t)layout.first_row + offset;
        const SidePanelRow *row = &rows->items[row_index];
        Rectangle rectangle = {rows_rectangle.x, layout.first_row_y + (float)offset * metrics->row_height,
                               rows_rectangle.width, metrics->row_height};
        uint8_t path_bytes[PROJECT_FILE_PATH_SIZE_LIMIT];
        uint64_t path_size = 0;
        bool has_path = tree_row_path(tree, kind, row_index, path_bytes, sizeof(path_bytes), &path_size);
        String path = {path_bytes, path_size};
        // Named by what it shows, so that a press meant for one row never reaches the row that
        // took its place when the rows changed under the pointer.
        uint64_t row_id = ui_id(string_literal("side panel row"), hash_bytes(path.data, path.size) + (uint64_t)row->kind);
        if (!has_path) row_id = ui_id(string_literal("side panel row without path"), row->item_index);
        UiItemState state = ui_list_row(ui, row_id, rectangle, row_index == tree->selected_row);
        if (state.was_pressed) pressed_row = row_index;
        if (state.is_hovered && row->kind == SidePanelRowKind::Item) {
            memcpy(hovered_path, path_bytes, path_size);
            hovered_path_size = path_size;
        }
        RowContent content = files_row_content(app, project_index, row, path);
        panel_draw_row(app, rectangle, row->depth, &content);
        if (row_index == tree->selected_row && is_focused) {
            draw_list_add_border(ui->draw_list, rectangle, metrics->border, app->theme.colors[(uint32_t)ThemeColor::Accent]);
        }
    }
    draw_list_pop_clip(ui->draw_list);
    panel_set_hover_message(app, panel, {hovered_path, hovered_path_size});

    if (rows->count == 0) {
        const ProjectFileIndex *index = tree->shown_index;
        bool is_listed = index != nullptr && index->entry_count > 0;
        panel_draw_line(app, list, is_listed ? string_literal("no files") : string_literal("listing"));
    }
    // Applied after the loop: a press changes the rows the loop walks.
    if (pressed_row != INVALID_INDEX) {
        status_line_dismiss_problem(app);
        panel->should_show_active_file = false;
        tree_select_row(tree, kind, pressed_row);
        panel_take_focus(app);
        panel_activate_row(app, project_index, pressed_row);
    }
}

void side_panel_draw(App *app, Rectangle rectangle) {
    Ui *ui = &app->ui;
    const UiMetrics *metrics = &ui->metrics;
    uint32_t project_index = app->active_project_index;
    SidePanel *panel = &app->projects[project_index].side_panel;
    if (!panel->is_created) return;

    // The two buttons share the border between them.
    float button_height = minimum(metrics->row_height, rectangle.height);
    float files_width = floorf((rectangle.width + metrics->border) / 2.0f);
    Rectangle files_button = {rectangle.x, rectangle.y, files_width, button_height};
    Rectangle changes_button = {rectangle.x + files_width - metrics->border, rectangle.y,
                                rectangle.width - files_width + metrics->border, button_height};
    uint8_t label_bytes[32];
    StringBuilder label = {label_bytes, 0, sizeof(label_bytes), false};
    string_builder_append(&label, string_literal("Changes"));
    uint64_t changed_file_count = 0;
    if (side_panel_changed_file_count(app, project_index, &changed_file_count)) {
        string_builder_append_byte(&label, ' ');
        string_builder_append_uint64(&label, changed_file_count);
    }
    UiButtonOptions files_options = {};
    files_options.is_active = panel->shown_tree == SidePanelTreeKind::Files;
    UiButtonOptions changes_options = {};
    changes_options.is_active = panel->shown_tree == SidePanelTreeKind::Changes;
    SidePanelTreeKind wanted_tree = panel->shown_tree;
    // The active button is drawn last: its accent border covers the border it shares.
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        bool is_files = (pass == 0) != files_options.is_active;
        if (is_files) {
            if (ui_button(ui, ui_id(string_literal("side panel files"), 0), files_button, string_literal("Files"),
                          files_options)) {
                wanted_tree = SidePanelTreeKind::Files;
            }
        } else if (ui_button(ui, ui_id(string_literal("side panel changes"), 0), changes_button,
                             string_builder_string(&label), changes_options)) {
            wanted_tree = SidePanelTreeKind::Changes;
        }
    }

    Rectangle list = {rectangle.x, rectangle.y + button_height, rectangle.width, rectangle.height - button_height};
    if (list.height > 0.0f) {
        draw_list_push_clip(ui->draw_list, list);
        if (panel->shown_tree == SidePanelTreeKind::Files) {
            panel_draw_tree(app, project_index, list);
        } else {
            panel_clear_hover_message(app, panel);
            ui_item(ui, ui_id(string_literal("side panel list"), (uint64_t)project_index * TREE_COUNT + 1), list, true);
            panel_draw_line(app, list, string_literal("changed files are not available yet"));
        }
        draw_list_pop_clip(ui->draw_list);
    }
    if (app->focus == Focus::SidePanel) {
        draw_list_add_border(ui->draw_list, list, metrics->border, app->theme.colors[(uint32_t)ThemeColor::Accent]);
    }
    if (wanted_tree != panel->shown_tree) {
        panel->shown_tree = wanted_tree;
        app->is_draw_needed = true;
    }
}

static bool session_byte_is_plain(uint8_t byte) {
    return byte > 0x20 && byte < 0x7F && byte != '%';
}

// Appends "<key> = <path>\n" with the path written as the header says. False, with nothing
// appended, when the line does not fit whole.
static bool session_append_path(StringBuilder *text, String key, String path) {
    uint64_t size = key.size + 4;
    for (uint64_t offset = 0; offset < path.size; offset += 1) size += session_byte_is_plain(path.data[offset]) ? 1 : 3;
    if (text->is_truncated || size > text->capacity - text->size) return false;
    string_builder_append(text, key);
    string_builder_append(text, string_literal(" = "));
    for (uint64_t offset = 0; offset < path.size; offset += 1) {
        uint8_t byte = path.data[offset];
        if (session_byte_is_plain(byte)) {
            string_builder_append_byte(text, byte);
        } else {
            string_builder_append_byte(text, '%');
            string_builder_append_hexadecimal(text, byte, 2);
        }
    }
    string_builder_append_byte(text, '\n');
    return true;
}

void side_panel_append_session_text(const App *app, uint32_t project_index, StringBuilder *text) {
    const SidePanel *panel = &app->projects[project_index].side_panel;
    const SidePanelTree *tree = &panel->trees[(uint32_t)SidePanelTreeKind::Files];
    if (!panel->is_created) return;
    if (panel->shown_tree == SidePanelTreeKind::Changes) {
        session_append_path(text, string_literal("tree"), string_literal("changes"));
    }
    if (tree->selected.kind == SidePanelRowKind::Item && tree->selected.path_size > 0) {
        session_append_path(text, string_literal("files.selected"), {tree->selected.path, tree->selected.path_size});
    }
    SidePanelRowReference top = {};
    double row_height = app->ui.metrics.row_height;
    if (tree->has_top) {
        top = tree->top;
    } else if (tree->has_shown_rows && tree->scroll_y > 0.0 && row_height > 0.0) {
        double top_row = floor(tree->scroll_y / row_height);
        if (top_row < (double)tree_shown_rows(tree)->count) {
            tree_set_reference(tree, SidePanelTreeKind::Files, (uint32_t)top_row, &top);
        }
    }
    if (top.kind == SidePanelRowKind::Item && top.path_size > 0) {
        session_append_path(text, string_literal("files.top"), {top.path, top.path_size});
    }
    // The directories whose rows are shown first: they are what the user sees come back. A line
    // that does not fit ends them, so that the builder is never truncated: the session keeps no
    // truncated text.
    const SidePanelPathSet *set = &tree->toggled;
    bool has_room = true;
    for (uint32_t pass = 0; pass < 2 && has_room; pass += 1) {
        for (uint64_t path_index = 0; path_index < set->paths.count && has_room; path_index += 1) {
            const SidePanelPath *path = &set->paths.items[path_index];
            bool is_shown = path->use_stamp >= set->use_stamp;
            if (path->is_removed || is_shown != (pass == 0)) continue;
            has_room = session_append_path(text, string_literal("files.expanded"), path_set_path(set, (uint32_t)path_index));
        }
    }
}

static bool session_parse_path(String value, SidePanelRowReference *reference) {
    *reference = {};
    uint32_t size = 0;
    for (uint64_t offset = 0; offset < value.size; offset += 1) {
        uint8_t byte = value.data[offset];
        if (byte == '%') {
            uint64_t parsed = 0;
            if (offset + 3 > value.size) return false;
            if (!string_parse_hexadecimal_uint64(string_slice(value, offset + 1, offset + 3), &parsed)) return false;
            byte = (uint8_t)parsed;
            offset += 2;
        } else if (!session_byte_is_plain(byte)) {
            return false;
        }
        if (size == sizeof(reference->path)) return false;
        reference->path[size] = byte;
        size += 1;
    }
    reference->path_size = size;
    return size > 0;
}

// Applies one line of the text. False, with nothing changed, when it is none that
// side_panel_append_session_text writes.
static bool session_apply_line(SidePanel *panel, String key, String value) {
    SidePanelTree *tree = &panel->trees[(uint32_t)SidePanelTreeKind::Files];
    if (string_equals(key, string_literal("tree"))) {
        bool is_files = string_equals(value, string_literal("files"));
        if (!is_files && !string_equals(value, string_literal("changes"))) return false;
        panel->shown_tree = is_files ? SidePanelTreeKind::Files : SidePanelTreeKind::Changes;
        return true;
    }
    SidePanelRowReference reference = {};
    if (!session_parse_path(value, &reference)) return false;
    // The row a line names is looked for when the rows are next complete: setting
    // shown_change_count to a count the set never has makes that happen for rows that are shown.
    if (string_equals(key, string_literal("files.expanded"))) {
        return side_panel_path_set_insert(&tree->toggled, {reference.path, reference.path_size});
    }
    if (string_equals(key, string_literal("files.selected"))) {
        tree->selected = reference;
        tree->selected_row = INVALID_INDEX;
        tree->shown_change_count = UINT64_MAX;
        return true;
    }
    if (string_equals(key, string_literal("files.top"))) {
        tree->top = reference;
        tree->top_offset = 0.0f;
        tree->has_top = true;
        tree->shown_change_count = UINT64_MAX;
        return true;
    }
    return false;
}

void side_panel_restore_session_text(App *app, uint32_t project_index, String text) {
    SidePanel *panel = &app->projects[project_index].side_panel;
    if (!panel->is_created) return;
    panel->shown_tree = SidePanelTreeKind::Files;
    KeyValueReader reader = {text, 0, 0};
    KeyValueEntry entry = {};
    for (KeyValueLineKind kind = key_value_reader_next(&reader, &entry); kind != KeyValueLineKind::End;
         kind = key_value_reader_next(&reader, &entry)) {
        if (kind == KeyValueLineKind::Entry) session_apply_line(panel, entry.key, entry.value);
    }
    panel->is_view_restored = true;
    app->is_draw_needed = true;
}
