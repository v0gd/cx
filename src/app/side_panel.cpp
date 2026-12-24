#include "app/side_panel.h"

#include <limits.h>
#include <math.h>
#include <sys/stat.h>
#include <unistd.h>

#include "app/app.h"
#include "app/key_value.h"
#include "app/side_panel_internal.h"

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

bool side_panel_path_set_use(SidePanelPathSet *set, String path) {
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
    side_panel_changes_return_list(app, &tree->shown_changes);
    side_panel_changes_return_list(app, &tree->derived_changes);
    path_set_destroy(&tree->toggled);
    array_destroy(&tree->rows[0]);
    array_destroy(&tree->rows[1]);
    array_destroy(&tree->derived_children);
    array_destroy(&tree->derived_merged);
    *tree = {};
}

const Array<SidePanelRow> *side_panel_tree_shown_rows(const SidePanelTree *tree) {
    return &tree->rows[tree->shown_list];
}

uint32_t side_panel_rows_lower_bound(const Array<SidePanelRow> *rows, uint32_t item_index) {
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
    uint32_t row_index = side_panel_rows_lower_bound(rows, item_index);
    if (row_index == rows->count) return INVALID_INDEX;
    const SidePanelRow *row = &rows->items[row_index];
    return row->item_index == item_index && row->kind == SidePanelRowKind::Item ? row_index : INVALID_INDEX;
}

static bool files_row_path(const SidePanelTree *tree, uint32_t row_index, uint8_t *path, uint64_t path_capacity,
                           uint64_t *path_size) {
    const Array<SidePanelRow> *rows = side_panel_tree_shown_rows(tree);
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
    if (kind == SidePanelTreeKind::Changes)
        return side_panel_changes_row_path(tree, row_index, path, path_capacity, path_size);
    return files_row_path(tree, row_index, path, path_capacity, path_size);
}

static void tree_set_reference(const SidePanelTree *tree, SidePanelTreeKind kind, uint32_t row_index,
                               SidePanelRowReference *reference) {
    uint64_t path_size = 0;
    *reference = {};
    if (!tree_row_path(tree, kind, row_index, reference->path, sizeof(reference->path), &path_size)) return;
    reference->path_size = (uint32_t)path_size;
    reference->kind = side_panel_tree_shown_rows(tree)->items[row_index].kind;
    reference->is_directory = side_panel_tree_shown_rows(tree)->items[row_index].is_directory;
}

// The shown row that `reference` names, or INVALID_INDEX. Files: one project_file_index_find, a
// bisection, and at most SIDE_PANEL_DEPTH_LIMIT rows behind the last entry of a directory.
static uint32_t files_find_reference(const SidePanelTree *tree, const SidePanelRowReference *reference) {
    const ProjectFileIndex *index = tree->shown_index;
    const Array<SidePanelRow> *rows = side_panel_tree_shown_rows(tree);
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
    for (uint32_t row_index = side_panel_rows_lower_bound(rows, last_item);
         row_index < rows->count && rows->items[row_index].item_index == last_item; row_index += 1) {
        const SidePanelRow *row = &rows->items[row_index];
        if (row->kind == reference->kind && row->parent_row == parent_row) return row_index;
    }
    return INVALID_INDEX;
}

static uint32_t tree_find_reference(const SidePanelTree *tree, SidePanelTreeKind kind,
                                    const SidePanelRowReference *reference) {
    if (kind == SidePanelTreeKind::Changes) return side_panel_changes_find_reference(tree, reference);
    return files_find_reference(tree, reference);
}

static void tree_select_row(SidePanelTree *tree, SidePanelTreeKind kind, uint32_t row_index) {
    tree->selected_row = row_index < side_panel_tree_shown_rows(tree)->count ? row_index : INVALID_INDEX;
    tree->selected = {};
    if (tree->selected_row != INVALID_INDEX) tree_set_reference(tree, kind, row_index, &tree->selected);
}

bool side_panel_rows_append(Array<SidePanelRow> *rows, SidePanelRow row) {
    SidePanelRow *appended = array_append(rows);
    if (appended == nullptr) return false;
    *appended = row;
    return true;
}

static bool rows_append(Array<SidePanelRow> *rows, uint32_t item_index, uint32_t parent_row, uint32_t depth,
                        SidePanelRowKind kind, bool is_directory, bool is_expanded) {
    SidePanelRow row = {};
    row.item_index = item_index;
    row.parent_row = parent_row;
    row.depth = (uint8_t)depth;
    row.kind = kind;
    row.is_directory = is_directory;
    row.is_expanded = is_expanded;
    return side_panel_rows_append(rows, row);
}

static void files_begin_deriving(App *app, uint32_t project_index, SidePanelTree *tree) {
    tree_return_index(app, &tree->derived_index);
    tree->derived_index = project_files_lend_index(app, project_index);
    tree->derived_generation = tree->derived_index != nullptr ? tree->derived_index->generation : 0;
    tree->derived_next_item = 1;
    tree->derived_open_count = 1;
    tree->derived_open_items[0] = PROJECT_FILE_ROOT_INDEX;
    tree->derived_open_rows[0] = INVALID_INDEX;
    tree->derived_path_sizes[0] = 0;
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
static bool files_derive_rows(App *app, uint32_t project_index, SidePanelTree *tree, int64_t *budget, bool *is_cut) {
    const ProjectFileIndex *index = tree->derived_index;
    Array<SidePanelRow> *rows = &tree->rows[1 - tree->shown_list];
    *is_cut = false;
    if (index == nullptr || index->entry_count == 0) return true;
    uint32_t next_item = tree->derived_next_item;
    while (*budget > 0 && next_item < index->entry_count) {
        *budget -= 1;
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
        *budget -= SIDE_PANEL_DIRECTORY_COST - 1 + (uint32_t)(path_size / SIDE_PANEL_PATH_BYTES_PER_ENTRY);
        bool is_expanded = has_path && side_panel_path_set_use(&tree->toggled, path);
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
    if (next_item < index->entry_count && *budget <= 0) return false;
    // Complete, or cut: by the row limit, or by an index that is not what its contract says.
    *is_cut = next_item < index->entry_count || !files_close_directories(tree, rows, 0);
    return true;
}

static uint64_t files_generation(const App *app, uint32_t project_index) {
    return project_files_index(app, project_index)->generation;
}

// The generation of what the rows of a tree are derived from, as it is now.
static uint64_t tree_source_generation(const App *app, uint32_t project_index, SidePanelTreeKind kind) {
    if (kind == SidePanelTreeKind::Changes) return side_panel_changes_generation(app, project_index);
    return files_generation(app, project_index);
}

static void tree_stop_deriving(App *app, SidePanelTree *tree) {
    tree_return_index(app, &tree->derived_index);
    side_panel_changes_return_list(app, &tree->derived_changes);
    array_clear(&tree->derived_children);
    array_clear(&tree->derived_merged);
    array_release_unused(&tree->derived_children);
    array_release_unused(&tree->derived_merged);
    tree->is_deriving = false;
}

// Remembers the row at the top of the shown rows, so that the rows that follow them keep it there.
// False when a row is remembered already, or there is none to remember.
static bool tree_keep_top(const App *app, SidePanelTree *tree, SidePanelTreeKind kind) {
    double row_height = app->ui.metrics.row_height;
    const Array<SidePanelRow> *rows = side_panel_tree_shown_rows(tree);
    if (tree->has_top || !tree->has_shown_rows || !(tree->scroll_y > 0.0) || !(row_height > 0.0)) return false;
    double top_row = floor(tree->scroll_y / row_height);
    if (!(top_row < (double)rows->count)) return false;
    tree_set_reference(tree, kind, (uint32_t)top_row, &tree->top);
    tree->top_offset = (float)(tree->scroll_y - top_row * row_height);
    tree->has_top = true;
    return true;
}

// Makes the derived rows the shown ones and the shown ones the derived, each with its source.
static void tree_exchange_rows(SidePanelTree *tree) {
    const ProjectFileIndex *index = tree->shown_index;
    const ProjectGitChangedList *changes = tree->shown_changes;
    tree->shown_index = tree->derived_index;
    tree->shown_changes = tree->derived_changes;
    tree->derived_index = index;
    tree->derived_changes = changes;
    tree->shown_list = 1 - tree->shown_list;
}

// For a row that is gone: the shown row of the first of the `count` rows behind `row_index` of
// the rows that were shown before, which are the derived ones now, that is still there, and in
// `distance` how far behind it stood. INVALID_INDEX when none of them is. `looked_count` grows by
// the rows that were looked for.
static uint32_t tree_find_following_row(SidePanelTree *tree, SidePanelTreeKind kind, uint32_t row_index, uint32_t count,
                                        uint32_t *distance, uint64_t *looked_count) {
    SidePanelRowReference reference;
    uint64_t previous_count = tree->rows[1 - tree->shown_list].count;
    for (uint32_t step = 1; step <= count && (uint64_t)row_index + step < previous_count; step += 1) {
        *looked_count += 1;
        tree_exchange_rows(tree);
        tree_set_reference(tree, kind, row_index + step, &reference);
        tree_exchange_rows(tree);
        if (reference.path_size == 0 && reference.kind == SidePanelRowKind::Item) continue;
        uint32_t found_row = tree_find_reference(tree, kind, &reference);
        if (found_row == INVALID_INDEX) continue;
        *distance = step;
        return found_row;
    }
    return INVALID_INDEX;
}

// The derived rows are complete: they become the shown rows, with the same row at the top and the
// same row selected where those are still there.
static void tree_show_derived_rows(App *app, SidePanel *panel, SidePanelTree *tree, SidePanelTreeKind kind) {
    double row_height = app->ui.metrics.row_height;
    bool is_top_of_previous_rows = tree_keep_top(app, tree, kind);
    uint32_t previous_top_row = is_top_of_previous_rows ? (uint32_t)floor(tree->scroll_y / row_height) : INVALID_INDEX;
    uint32_t previous_selected_row = tree->has_shown_rows ? tree->selected_row : INVALID_INDEX;
    uint32_t following_count = minimum(panel->page_row_count + 1, SIDE_PANEL_FOLLOWING_ROW_LIMIT);
    tree_exchange_rows(tree);
    tree->shown_generation = tree->derived_generation;
    tree->shown_change_count = tree->derived_change_count;
    tree->has_shown_rows = true;
    tree->is_deriving = false;
    tree->toggled.use_stamp += 1;
    tree->row_to_show = INVALID_INDEX;
    const Array<SidePanelRow> *rows = side_panel_tree_shown_rows(tree);
    // Before the first index there is nothing to find a row in, and an index that its build left
    // incomplete may get the row yet: what is not found waits.
    bool is_source_complete =
        tree->shown_generation != 0 && (tree->shown_index == nullptr || tree->shown_index->is_complete);
    bool has_selected = tree->selected.path_size > 0 || tree->selected.kind != SidePanelRowKind::Item;
    uint32_t found_row =
        has_selected && tree->shown_generation != 0 ? tree_find_reference(tree, kind, &tree->selected) : INVALID_INDEX;
    if (found_row != INVALID_INDEX) {
        tree->selected_row = found_row;
    } else if (!has_selected || tree->shown_generation != 0) {
        // The row that stood behind it takes its place, or the row at its number.
        uint32_t distance = 0;
        uint32_t near_row = rows->count > 0 ? minimum(tree->selected_row, (uint32_t)rows->count - 1) : INVALID_INDEX;
        if (tree->selected_row == INVALID_INDEX) near_row = INVALID_INDEX;
        uint32_t following_row = INVALID_INDEX;
        // A row without a path may be there still, and one that an incomplete index may get yet
        // keeps its path to be found by: neither is followed by another row.
        if (has_selected && is_source_complete && previous_selected_row != INVALID_INDEX) {
            following_row = tree_find_following_row(tree, kind, previous_selected_row, following_count, &distance,
                                                    &panel->following_row_count);
        }
        if (following_row != INVALID_INDEX) near_row = following_row;
        if (has_selected && !is_source_complete) {
            tree->selected_row = near_row;
        } else {
            tree_select_row(tree, kind, near_row);
        }
    }
    if (tree->has_top && tree->shown_generation != 0) {
        uint32_t top_row = tree_find_reference(tree, kind, &tree->top);
        uint32_t distance = 0;
        if (top_row == INVALID_INDEX && is_top_of_previous_rows) {
            top_row = tree_find_following_row(tree, kind, previous_top_row, following_count, &distance,
                                              &panel->following_row_count);
        }
        if (top_row != INVALID_INDEX) {
            tree->scroll_y = ((double)top_row - (double)distance) * row_height + tree->top_offset;
        }
        tree->has_top = top_row == INVALID_INDEX && !is_source_complete;
    }
    tree_return_index(app, &tree->derived_index);
    side_panel_changes_return_list(app, &tree->derived_changes);
    array_clear(&tree->rows[1 - tree->shown_list]);
    array_release_unused(&tree->rows[1 - tree->shown_list]);
    app->is_draw_needed = true;
}

// Gives up the shown rows of a tree that is not drawn and whose source moved on, with the index
// they hold; they are derived anew when the tree is drawn again.
static void tree_drop_rows(App *app, SidePanelTree *tree, SidePanelTreeKind kind) {
    if (tree->is_deriving) tree_stop_deriving(app, tree);
    if (!tree->has_shown_rows) return;
    tree_keep_top(app, tree, kind);
    tree_return_index(app, &tree->shown_index);
    side_panel_changes_return_list(app, &tree->shown_changes);
    tree->has_shown_rows = false;
    tree->shown_generation = 0;
    array_clear(&tree->rows[0]);
    array_clear(&tree->rows[1]);
    array_release_unused(&tree->rows[0]);
    array_release_unused(&tree->rows[1]);
    tree->row_to_show = INVALID_INDEX;
}

static bool tree_are_rows_current(const App *app, uint32_t project_index, SidePanelTreeKind kind) {
    const SidePanelTree *tree = &app->projects[project_index].side_panel.trees[(uint32_t)kind];
    return tree->has_shown_rows && !tree->is_deriving &&
           tree->shown_generation == tree_source_generation(app, project_index, kind) &&
           tree->shown_change_count == tree->toggled.change_count;
}

// Requests a write of the session when the text the panel keeps there is another one than the
// last time this ran. Rows of another source may have another selected row and another one at
// the top, but mostly have not, and a request pushes the write off: a source that changes more
// often than the session waits would keep what the user did from being written.
static void panel_request_session_write(App *app, uint32_t project_index) {
    SidePanel *panel = &app->projects[project_index].side_panel;
    uint64_t used_size = app->frame_arena.used_size;
    StringBuilder text = string_builder_create(SESSION_PART_TEXT_SIZE_LIMIT, &app->frame_arena);
    side_panel_append_session_text(app, project_index, &text);
    uint64_t text_hash = hash_bytes(text.data, text.size);
    bool is_known = text.data != nullptr && panel->has_session_text_hash && text_hash == panel->session_text_hash;
    arena_rewind(&app->frame_arena, used_size);
    panel->session_text_hash = text_hash;
    panel->has_session_text_hash = text.data != nullptr;
    if (!is_known) session_request_write(app);
}

// Brings the rows of a tree up to its source and its set: one step of deriving, and the handover
// when the step completed them.
static void tree_update_rows(App *app, uint32_t project_index, SidePanelTreeKind kind) {
    SidePanel *panel = &app->projects[project_index].side_panel;
    SidePanelTree *tree = &panel->trees[(uint32_t)kind];
    uint64_t generation = tree_source_generation(app, project_index, kind);
    uint64_t change_count = tree->toggled.change_count;
    bool is_current =
        tree->has_shown_rows && tree->shown_generation == generation && tree->shown_change_count == change_count;
    // Rows that are derived for a source that was taken away again are not wanted either.
    bool is_derived_wanted = !is_current && tree->derived_change_count == change_count;
    if (tree->is_deriving && !is_derived_wanted) tree_stop_deriving(app, tree);
    if (is_current) return;
    if (!tree->is_deriving) {
        if (kind == SidePanelTreeKind::Changes) {
            side_panel_changes_begin_deriving(app, project_index, tree);
        } else {
            files_begin_deriving(app, project_index, tree);
        }
        tree->is_deriving = true;
        tree->derived_change_count = change_count;
        array_clear(&tree->rows[1 - tree->shown_list]);
    }
    bool is_cut = false;
    int64_t budget = panel->row_budget;
    bool is_complete = kind == SidePanelTreeKind::Changes ? side_panel_changes_derive_rows(tree, &budget, &is_cut)
                                                          : files_derive_rows(app, project_index, tree, &budget, &is_cut);
    panel->derive_step_count += 1;
    panel->derive_work_count += (uint64_t)((int64_t)panel->row_budget - budget);
    if (!is_complete) {
        app_request_frame(app);
        return;
    }
    uint64_t previous_generation = tree->shown_generation;
    tree_show_derived_rows(app, panel, tree, kind);
    if (tree->shown_generation != previous_generation) panel_request_session_write(app, project_index);
    if (is_cut && !tree->is_row_limit_reported) {
        status_line_set_message(
            app, MessageKind::Warning,
            kind == SidePanelTreeKind::Changes
                ? string_literal("the side panel does not show all changed files: there are too many rows")
                : string_literal("the side panel does not show all files: there are too many rows"));
    }
    tree->is_row_limit_reported = is_cut;
    // A newer source arrived, or the set dropped paths, while these rows were derived.
    if (tree->shown_generation != generation || tree->shown_change_count != tree->toggled.change_count) {
        app_request_frame(app);
    }
}

static SidePanelTree *panel_files_tree(SidePanel *panel) {
    return &panel->trees[(uint32_t)SidePanelTreeKind::Files];
}

// Whether the command line named the file `resolved_path`. A few system calls for each of at
// most APP_ARGUMENT_PATH_LIMIT paths: asked once, for the tab a restored panel finds active.
static bool panel_is_argument_file(App *app, String resolved_path) {
    Arena *arena = &app->frame_arena;
    bool is_named = false;
    for (uint32_t index = 0; index < app->options.path_count && !is_named; index += 1) {
        uint64_t used_size = arena->used_size;
        String argument_path = {};
        is_named = file_path_resolve(app->options.paths[index], arena, &argument_path) == FileResult::Ok &&
                   string_equals(argument_path, resolved_path);
        arena_rewind(arena, used_size);
    }
    return is_named;
}

// Takes note of the active tab's file. When it is another one than at the last call, the files
// tree is to go to its row (should_show_active_file), and its entry is looked up again.
static void files_note_active_file(App *app, uint32_t project_index) {
    SidePanel *panel = &app->projects[project_index].side_panel;
    uint32_t tab_index = app_active_tab(app);
    String path = {};
    if (tab_index != INVALID_INDEX) path = app_document_path(app, app->tabs[tab_index].document_index);
    String directory = project_path(app, project_index);
    bool is_inside = path.size > directory.size && path_is_inside(directory, path);
    String active_path = is_inside ? path : String{};
    bool is_restore_running = false;
    uint32_t restored_tab = session_restored_active_tab(app, project_index, &is_restore_running);
    if (!string_equals(active_path, {panel->active_path, panel->active_path_size})) {
        if (active_path.size > 0) memcpy(panel->active_path, active_path.data, active_path.size);
        panel->active_path_size = (uint32_t)active_path.size;
        // The tab the session left active stood there before: it is no reason to leave the place
        // the session restored, unless the command line asked for its file.
        bool is_restoring = panel->is_view_restored || is_restore_running || panel->was_session_restoring;
        bool is_restored = is_inside && is_restoring && restored_tab == tab_index && !panel_is_argument_file(app, path);
        panel->should_show_active_file = is_inside && !is_restored;
        panel->active_item_generation = UINT64_MAX;
    }
    panel->is_view_restored = false;
    panel->was_session_restoring = is_restore_running;
}

// Follows the active tab: finds the entry of its file and, when another file became active,
// expands the directories above it and asks the draw to bring its row into view.
static void files_update_active_file(App *app, uint32_t project_index) {
    files_note_active_file(app, project_index);
    SidePanel *panel = &app->projects[project_index].side_panel;
    SidePanelTree *tree = panel_files_tree(panel);
    String active_path = {panel->active_path, panel->active_path_size};
    bool is_inside = active_path.size > 0;
    String relative_path = is_inside ? path_relative_to(project_path(app, project_index), active_path) : String{};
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
    if (!tree_are_rows_current(app, project_index, SidePanelTreeKind::Files)) return;
    uint64_t change_count = tree->toggled.change_count;
    for (uint64_t offset = string_find_byte(relative_path, '/', 0); offset != INVALID_OFFSET;
         offset = string_find_byte(relative_path, '/', offset + 1)) {
        if (!side_panel_path_set_insert(&tree->toggled, string_slice(relative_path, 0, offset))) {
            panel->should_show_active_file = false;
            side_panel_report_path(
                app, string_literal("cannot show "), relative_path,
                string_literal(" in the side panel: too many directories are expanded; collapse one first"));
            return;
        }
    }
    if (tree->toggled.change_count != change_count) return;
    panel->should_show_active_file = false;
    uint32_t row_index = rows_find_item(side_panel_tree_shown_rows(tree), panel->active_item);
    if (row_index == INVALID_INDEX) return;
    tree_select_row(tree, SidePanelTreeKind::Files, row_index);
    tree->row_to_show = row_index;
    app->is_draw_needed = true;
    session_request_write(app);
}

// Takes back the path that the status line shows for the row under the pointer.
static void panel_clear_hover_message(App *app, SidePanel *panel) {
    if (panel->hover_message_sequence == 0) return;
    bool is_shown = app->status_line.message_sequence == panel->hover_message_sequence;
    if (is_shown) status_line_set_message(app, MessageKind::Information, {});
    panel->hover_message_sequence = 0;
}

void side_panel_create(App *app, uint32_t project_index) {
    SidePanel *panel = &app->projects[project_index].side_panel;
    *panel = {};
    panel->is_created = true;
    panel->row_budget = SIDE_PANEL_ROW_BUDGET;
    panel->active_item = INVALID_INDEX;
    panel->active_item_generation = UINT64_MAX;
    for (uint32_t kind = 0; kind < TREE_COUNT; kind += 1) tree_create(&panel->trees[kind]);
    SidePanelTree *changes = &panel->trees[(uint32_t)SidePanelTreeKind::Changes];
    changes->derived_children = array_create<SidePanelChild>(GIT_CHANGED_FILE_LIMIT + SIDE_PANEL_DEPTH_LIMIT + 1);
    changes->derived_merged = array_create<SidePanelChild>(GIT_CHANGED_FILE_LIMIT + SIDE_PANEL_DEPTH_LIMIT + 1);
}

void side_panel_destroy(App *app, uint32_t project_index) {
    SidePanel *panel = &app->projects[project_index].side_panel;
    panel_clear_hover_message(app, panel);
    for (uint32_t kind = 0; kind < TREE_COUNT; kind += 1) {
        if (panel->trees[kind].is_created) tree_destroy(app, &panel->trees[kind]);
    }
    *panel = {};
}

void side_panel_follow_pointer(App *app) {
    if (app->focus != Focus::SidePanel || !app->is_side_panel_focus_from_press || app->ui.pressed_item_id != 0) return;
    const Ui *ui = &app->ui;
    if (ui->is_pointer_inside && rectangle_contains(app->layout.side_panel, ui->pointer_x, ui->pointer_y)) return;
    app->focus = Focus::EditorArea;
    app->is_draw_needed = true;
}

static void panel_show_selected_file(App *app, uint32_t project_index);

void side_panel_update(App *app) {
    bool is_panel_shown = app->is_side_panel_visible && app->active_project_index != INVALID_INDEX;
    if (app->focus == Focus::SidePanel && !is_panel_shown) app->focus = Focus::EditorArea;
    for (uint32_t project_index = 0; project_index < APP_PROJECT_LIMIT; project_index += 1) {
        SidePanel *panel = &app->projects[project_index].side_panel;
        if (!app->projects[project_index].is_used || !panel->is_created) continue;
        bool is_shown = is_panel_shown && project_index == app->active_project_index;
        if (!is_shown) panel_clear_hover_message(app, panel);
        if (!is_shown || app->focus != Focus::SidePanel) panel->key_rest_time_nanoseconds = 0;
        for (uint32_t kind_index = 0; kind_index < TREE_COUNT; kind_index += 1) {
            SidePanelTreeKind kind = (SidePanelTreeKind)kind_index;
            SidePanelTree *tree = &panel->trees[kind_index];
            if (is_shown && kind == panel->shown_tree) continue;
            bool is_stale =
                tree->has_shown_rows && tree->shown_generation != tree_source_generation(app, project_index, kind);
            if (tree->is_deriving || is_stale) tree_drop_rows(app, tree, kind);
        }
        if (!is_shown) continue;
        uint64_t changes_generation = side_panel_changes_generation(app, project_index);
        if (panel->seen_changes_generation != changes_generation) {
            panel->seen_changes_generation = changes_generation;
            app->is_draw_needed = true;
        }
        SidePanelTreeKind kind = panel->shown_tree;
        SidePanelTree *tree = &panel->trees[(uint32_t)kind];
        uint64_t step_count = panel->derive_step_count;
        tree_update_rows(app, project_index, kind);
        if (kind == SidePanelTreeKind::Files) {
            uint64_t change_count = tree->toggled.change_count;
            files_update_active_file(app, project_index);
            bool is_set_changed = tree->toggled.change_count != change_count;
            if (is_set_changed && panel->derive_step_count == step_count) {
                tree_update_rows(app, project_index, kind);
                files_update_active_file(app, project_index);
            } else if (is_set_changed) {
                // The rows that show the file are another derivation, and a frame has one step.
                app_request_frame(app);
            }
        }
        // The focus came before the rows did, or the selected row went away with its item.
        bool has_selected = tree->selected.path_size > 0 || tree->selected.kind != SidePanelRowKind::Item;
        bool is_focused = app->focus == Focus::SidePanel;
        if (is_focused && !has_selected && tree->selected_row == INVALID_INDEX &&
            side_panel_tree_shown_rows(tree)->count > 0) {
            tree_select_row(tree, kind, 0);
            app->is_draw_needed = true;
        }
        if (panel->key_rest_time_nanoseconds == 0) continue;
        if (app_time_nanoseconds(app) < panel->key_rest_time_nanoseconds) {
            app_request_frame_at(app, panel->key_rest_time_nanoseconds);
        } else {
            panel->key_rest_time_nanoseconds = 0;
            panel_show_selected_file(app, project_index);
        }
    }
}

void side_panel_execute_job(Job *) {}

void side_panel_handle_job(App *, uint32_t) {}

const SidePanelRow *side_panel_rows(const App *app, uint32_t project_index, SidePanelTreeKind kind, uint32_t *row_count) {
    const SidePanelTree *tree = &app->projects[project_index].side_panel.trees[(uint32_t)kind];
    const Array<SidePanelRow> *rows = side_panel_tree_shown_rows(tree);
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
    if (!panel->is_created) return false;
    return !tree_are_rows_current(app, project_index, panel->shown_tree);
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

SidePanelChange side_panel_file_change(const App *app, uint32_t project_index, String relative_path, Arena *scratch) {
    SidePanelChange change = {};
    switch (project_git_path_state(app, project_index, relative_path, scratch)) {
    case ProjectGitPathState::Unchanged: break;
    case ProjectGitPathState::Added:
    case ProjectGitPathState::Untracked:
        change.is_changed = true;
        change.color = ThemeColor::DiffAddedText;
        break;
    case ProjectGitPathState::Modified:
        change.is_changed = true;
        change.color = ThemeColor::DiffModifiedText;
        break;
    case ProjectGitPathState::Removed:
        change.is_changed = true;
        change.color = ThemeColor::DiffRemovedText;
        break;
    case ProjectGitPathState::Conflicted:
        change.is_changed = true;
        change.color = ThemeColor::ErrorText;
        break;
    case ProjectGitPathState::HoldsChanges: change.has_changed_files = true; break;
    }
    return change;
}

bool side_panel_changed_file_count(const App *app, uint32_t project_index, uint64_t *count) {
    ProjectGitChangedFiles changed_files = project_git_changed_files(app, project_index);
    *count = changed_files.count;
    return changed_files.generation != 0;
}

void side_panel_report_path(App *app, String problem, String path, String reason) {
    StringBuilder message = status_line_begin_message(app, MessageKind::Error);
    string_builder_append(&message, problem);
    status_line_append_path(&message, path);
    string_builder_append(&message, reason);
    status_line_end_message(app, &message);
}

// An index keeps every path within PROJECT_FILE_PATH_SIZE_LIMIT; for one that does not, the row
// says so instead of doing nothing.
static void files_report_long_path(App *app, const SidePanelTree *tree, uint32_t row_index, String problem) {
    uint32_t item_index = side_panel_tree_shown_rows(tree)->items[row_index].item_index;
    side_panel_report_path(app, problem, project_file_index_name(tree->shown_index, item_index),
                           string_literal(": its path is too long"));
}

static void files_toggle_row(App *app, uint32_t project_index, uint32_t row_index) {
    SidePanelTree *tree = panel_files_tree(&app->projects[project_index].side_panel);
    const SidePanelRow *row = &side_panel_tree_shown_rows(tree)->items[row_index];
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
        side_panel_report_path(app, string_literal("cannot expand "), path,
                               string_literal(": too many directories are expanded; collapse one first"));
        return;
    }
    bool is_request_needed = entry->is_ignored && !entry->is_listed && !entry->is_unreadable && !entry->is_truncated;
    if (is_request_needed && !project_files_add_requested_directory(app, project_index, path)) {
        side_panel_path_set_remove(&tree->toggled, path);
    }
}

// The path the target of the symbolic link `path` has or had: the directory of the target as it is
// on disk and the target's name, which is the path of a document that was opened through the link.
// False when `path` is no symbolic link or the directory of its target does not exist. A target
// that is a symbolic link itself is not followed.
static bool files_link_target_path(String path, Arena *arena, String *target_path) {
    const char *c_path = string_to_c_string(path, arena);
    char target[PATH_MAX];
    if (c_path == nullptr) return false;
    ssize_t target_size = readlink(c_path, target, sizeof(target));
    if (target_size <= 0 || (uint64_t)target_size >= sizeof(target)) return false;
    String target_text = {(const uint8_t *)target, (uint64_t)target_size};
    String name = path_file_name(target_text);
    String directory = path_directory(target_text);
    if (target[0] != '/') {
        directory = directory.size > 0 ? path_join(path_directory(path), directory, arena) : path_directory(path);
    }
    String resolved_directory = {};
    if (name.size == 0 || directory.data == nullptr) return false;
    if (file_path_resolve(directory, arena, &resolved_directory) != FileResult::Ok) return false;
    *target_path = path_join(resolved_directory, name, arena);
    return target_path->data != nullptr;
}

// Opens the file of a row in a tab of the project, with `is_preview` in the preview tab: true
// when a tab shows it. A few system calls on the calling thread, whatever the size of the file.
static bool files_open_row(App *app, uint32_t project_index, uint32_t row_index, bool is_preview) {
    SidePanelTree *tree = panel_files_tree(&app->projects[project_index].side_panel);
    uint8_t path_bytes[PROJECT_FILE_PATH_SIZE_LIMIT];
    uint64_t path_size = 0;
    if (!files_row_path(tree, row_index, path_bytes, sizeof(path_bytes), &path_size)) {
        files_report_long_path(app, tree, row_index, string_literal("cannot open "));
        return false;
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
    bool is_directory = result == FileResult::Ok && (identity.mode & S_IFMT) == S_IFDIR;
    // The document of a file that is gone may be all that is left of it: its tab is still shown,
    // also by the row of a symbolic link to that file.
    if ((result != FileResult::Ok || is_directory) && path.data != nullptr) {
        String document_path = path;
        String target_path = {};
        if (app_document_find(app, path) == INVALID_INDEX && files_link_target_path(path, arena, &target_path)) {
            document_path = target_path;
        }
        if (app_document_find(app, document_path) != INVALID_INDEX) {
            resolved_path = document_path;
            result = FileResult::Ok;
            is_directory = false;
        }
    }
    bool is_opened = false;
    if (result != FileResult::Ok) {
        StringBuilder message = status_line_begin_message(app, MessageKind::Error);
        string_builder_append(&message, string_literal("cannot open "));
        status_line_append_path(&message, relative_path);
        string_builder_append(&message, string_literal(": "));
        file_result_append_message(&message, result);
        status_line_end_message(app, &message);
    } else if (is_directory) {
        uint32_t item_index = side_panel_tree_shown_rows(tree)->items[row_index].item_index;
        bool is_link = tree->shown_index->entries[item_index].kind == ProjectFileKind::SymbolicLink;
        side_panel_report_path(app, string_literal("cannot open "), relative_path,
                               is_link ? string_literal(": it is a symbolic link to a directory")
                                       : string_literal(": it is a directory now"));
    } else {
        uint32_t tab_index =
            is_preview ? tab_open_preview(app, project_index, resolved_path) : tab_open(app, project_index, resolved_path);
        is_opened = tab_index != INVALID_INDEX;
    }
    arena_rewind(arena, used_size);
    app->is_draw_needed = true;
    return is_opened;
}

// What a press or Return does to a row of the shown tree: a file that is only shown goes to the
// preview tab (`is_preview`). True when a tab shows the file of the row.
static bool panel_activate_row(App *app, uint32_t project_index, uint32_t row_index, bool is_preview) {
    SidePanel *panel = &app->projects[project_index].side_panel;
    if (panel->shown_tree == SidePanelTreeKind::Changes) {
        return side_panel_changes_activate_row(app, project_index, row_index, is_preview);
    }
    const Array<SidePanelRow> *rows = side_panel_tree_shown_rows(panel_files_tree(panel));
    if (row_index >= rows->count || rows->items[row_index].kind != SidePanelRowKind::Item) return false;
    if (rows->items[row_index].is_directory) {
        files_toggle_row(app, project_index, row_index);
        return false;
    }
    return files_open_row(app, project_index, row_index, is_preview);
}

// A tab shows the file of the selected row of the files tree: the row stays the selected one,
// whatever file that tab shows.
static void files_keep_selected_row(App *app, uint32_t project_index) {
    SidePanel *panel = &app->projects[project_index].side_panel;
    files_note_active_file(app, project_index);
    panel->should_show_active_file = false;
    panel_files_tree(panel)->should_show_selected_row = true;
    app->is_draw_needed = true;
}

static void panel_show_selected_file(App *app, uint32_t project_index) {
    SidePanel *panel = &app->projects[project_index].side_panel;
    SidePanelTree *tree = &panel->trees[(uint32_t)panel->shown_tree];
    const Array<SidePanelRow> *rows = side_panel_tree_shown_rows(tree);
    if (tree->selected_row >= rows->count) return;
    const SidePanelRow *row = &rows->items[tree->selected_row];
    if (row->kind != SidePanelRowKind::Item || row->is_directory) return;
    bool is_files = panel->shown_tree == SidePanelTreeKind::Files;
    // A directory of untracked files that the list holds as a whole: a press on its row says
    // that it is no file, a key that only passes it does not.
    if (!is_files && (tree->shown_changes == nullptr || tree->shown_changes->items[row->item_index].is_directory)) return;
    bool is_shown = panel_activate_row(app, project_index, tree->selected_row, true);
    if (is_shown && is_files) files_keep_selected_row(app, project_index);
}

static void panel_take_focus(App *app, bool is_from_press) {
    app->is_side_panel_focus_from_press = is_from_press;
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
    panel_take_focus(app, false);
    // The update of this frame selects the first row when the tree has none selected.
    panel->trees[(uint32_t)panel->shown_tree].should_show_selected_row = true;
    app->is_draw_needed = true;
    return true;
}

bool side_panel_handle_key(App *app, const PlatformEvent *event) {
    if (app->focus != Focus::SidePanel) return false;
    if (app->active_project_index == INVALID_INDEX || !app->is_side_panel_visible) {
        // Hidden by a key earlier in this frame: what follows it is the editor area's already.
        app->focus = Focus::EditorArea;
        return false;
    }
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
    const Array<SidePanelRow> *rows = side_panel_tree_shown_rows(tree);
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
        if (row != nullptr && panel_activate_row(app, project_index, (uint32_t)selected_row, false)) {
            app->focus = Focus::EditorArea;
        }
        break;
    default: return false;
    }
    if (should_toggle) panel_activate_row(app, project_index, (uint32_t)selected_row, true);
    bool is_row_moved = false;
    if (row_count > 0 && tree->is_created) {
        wanted_row = clamp<int64_t>(wanted_row, 0, row_count - 1);
        is_row_moved = wanted_row != selected_row;
        if (is_row_moved) tree_select_row(tree, panel->shown_tree, (uint32_t)wanted_row);
        tree->has_top = false;
    }
    tree->should_show_selected_row = true;
    panel->should_show_active_file = false;
    // A key that moved nothing leaves the row resting: a key held at the last row ends no wait.
    if (is_row_moved && event->is_repeat) {
        panel->key_rest_time_nanoseconds = app_time_nanoseconds(app) + SIDE_PANEL_KEY_REST_NANOSECONDS;
    } else if (is_row_moved) {
        panel->key_rest_time_nanoseconds = 0;
        panel_show_selected_file(app, project_index);
    }
    app->is_draw_needed = true;
    return true;
}

static String row_kind_text(SidePanelRowKind kind) {
    switch (kind) {
    case SidePanelRowKind::Listing: return string_literal("listing");
    case SidePanelRowKind::Unreadable: return string_literal("cannot be read");
    case SidePanelRowKind::MoreEntries: return string_literal("more entries not shown");
    default: return {};
    }
}

static SidePanelRowContent files_row_content(App *app, uint32_t project_index, const SidePanelRow *row, String path) {
    const SidePanel *panel = &app->projects[project_index].side_panel;
    const ProjectFileIndex *index = panel->trees[(uint32_t)SidePanelTreeKind::Files].shown_index;
    SidePanelRowContent content = {};
    content.name_color = ThemeColor::TextDim;
    content.name_style = FontStyle::Italic;
    content.name = row_kind_text(row->kind);
    if (row->kind != SidePanelRowKind::Item) return content;
    const ProjectFileEntry *entry = &index->entries[row->item_index];
    SidePanelChange change = side_panel_file_change(app, project_index, path, &app->frame_arena);
    content.name = project_file_index_name(index, row->item_index);
    content.name_style = FontStyle::Regular;
    content.name_color = ThemeColor::Text;
    // A changed file is one the base or the git index holds: that says more than an ignore rule.
    if (change.is_changed) {
        content.name_color = change.color;
    } else if (entry->is_ignored) {
        content.name_color = ThemeColor::TextDim;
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

// Draws the content of a row: indentation, marker, name, note, mark. O(cells of the row).
static void panel_draw_row(App *app, Rectangle rectangle, uint32_t depth, const SidePanelRowContent *content) {
    Ui *ui = &app->ui;
    const UiMetrics *metrics = &ui->metrics;
    float cell_count_exact = floorf((rectangle.width - metrics->cell_width) / metrics->cell_width);
    uint32_t cell_count = cell_count_exact >= 1.0f ? (uint32_t)minimum(cell_count_exact, 4096.0f) : 0;
    uint32_t indent_limit =
        cell_count > SIDE_PANEL_NAME_CELL_MINIMUM + 2 ? cell_count - SIDE_PANEL_NAME_CELL_MINIMUM - 2 : 0;
    uint32_t indent = minimum(depth * SIDE_PANEL_INDENT_CELL_COUNT, minimum(indent_limit, cell_count / 2));
    float first_x = rectangle.x + floorf(metrics->cell_width / 2.0f) + (float)indent * metrics->cell_width;
    float y = rectangle.y + metrics->padding_y;
    if (content->is_active) {
        float bar_width = maximum(floorf(metrics->cell_width / 4.0f), 2.0f * metrics->border);
        draw_list_add_rectangle(ui->draw_list, {rectangle.x, rectangle.y, bar_width, rectangle.height},
                                app->theme.colors[(uint32_t)ThemeColor::Accent]);
    }
    if (cell_count < indent + 3) return;
    if (content->marker.size > 0) ui_text(ui, first_x, y, content->marker, content->marker_color, FontStyle::Regular, 1);
    float name_x = first_x + 2.0f * metrics->cell_width;
    uint32_t name_cell_limit = cell_count - indent - 2;
    uint32_t used_cell_count =
        app_draw_text(app, name_x, y, content->name, content->name_color, content->name_style, name_cell_limit);
    if (content->name_suffix.size > 0 && used_cell_count < name_cell_limit) {
        used_cell_count += ui_text(ui, name_x + (float)used_cell_count * metrics->cell_width, y, content->name_suffix,
                                   content->name_color, content->name_style, name_cell_limit - used_cell_count);
    }
    uint32_t note_cell_count = text_cell_count(content->note);
    if (note_cell_count > 0 && used_cell_count + 1 + note_cell_count <= name_cell_limit) {
        ui_text(ui, name_x + (float)(used_cell_count + 1) * metrics->cell_width, y, content->note, ThemeColor::TextDim,
                FontStyle::Italic, note_cell_count);
        used_cell_count += 1 + note_cell_count;
    }
    if (content->has_mark && used_cell_count + 2 <= name_cell_limit) {
        float size = maximum(floorf(metrics->cell_width / 2.0f), 2.0f * metrics->border);
        Rectangle mark = {name_x + (float)(used_cell_count + 1) * metrics->cell_width,
                          rectangle.y + floorf((rectangle.height - size) / 2.0f), size, size};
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

// Shows `text`, which speaks about the row `row_index` of the shown rows of `tree`, the one under
// the pointer, in the status line: once for as long as that row is under the pointer, and only
// where no warning or error stands. INVALID_INDEX takes the text back.
static void panel_set_hover_message(App *app, SidePanel *panel, const SidePanelTree *tree, uint32_t row_index, String text) {
    bool has_text = row_index != INVALID_INDEX && text.size > 0;
    bool is_shown = panel->hover_message_sequence != 0 && panel->hover_row == row_index &&
                    panel->hover_tree == panel->shown_tree && panel->hover_generation == tree->shown_generation &&
                    panel->hover_change_count == tree->shown_change_count;
    if (has_text && is_shown) return;
    panel_clear_hover_message(app, panel);
    StatusLine *status_line = &app->status_line;
    if (!has_text || (status_line->message_size > 0 && status_line->message_kind != MessageKind::Information)) return;
    status_line_set_message(app, MessageKind::Information, text);
    panel->hover_message_sequence = status_line->message_sequence;
    panel->hover_row = row_index;
    panel->hover_tree = panel->shown_tree;
    panel->hover_generation = tree->shown_generation;
    panel->hover_change_count = tree->shown_change_count;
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

// The path of the active tab's file as the list of changed files spells it, in `arena`; empty
// when the tab has no file below the project directory. O(size of the path).
static String changes_active_path(const App *app, uint32_t project_index, const ProjectGitChangedList *list, Arena *arena) {
    const ProjectGit *git = &app->projects[project_index].git;
    uint32_t tab_index = app_active_tab(app);
    if (tab_index == INVALID_INDEX || list == nullptr || git->repository_state != ProjectGitRepositoryState::Open) return {};
    String path = app_document_path(app, app->tabs[tab_index].document_index);
    String directory = project_path(app, project_index);
    if (path.size <= directory.size || !path_is_inside(directory, path)) return {};
    const GitRepository *repository =
        &app->git_tables.repositories[git->repository_index].values[(uint32_t)ProjectGitCalls::Short];
    String spelled_path = {};
    if (!git_path_precompose(repository, path_relative_to(directory, path), arena, &spelled_path)) return {};
    if (list->directory_path.size == 0) return spelled_path;
    String joined_path = path_join(list->directory_path, spelled_path, arena);
    return joined_path.data != nullptr ? joined_path : String{};
}

// What the changes tree says in place of rows.
static String changes_state_text(const App *app, uint32_t project_index, const SidePanelTree *tree) {
    const ProjectGit *git = &app->projects[project_index].git;
    if (tree->has_shown_rows && tree->shown_generation != 0) return string_literal("no changed files");
    switch (project_git_shown_repository_state(git)) {
    case ProjectGitRepositoryState::Unopened:
    case ProjectGitRepositoryState::Opening: return string_literal("looking for a repository");
    case ProjectGitRepositoryState::Absent: return string_literal("no repository");
    case ProjectGitRepositoryState::Unreadable: return string_literal("the repository cannot be read");
    case ProjectGitRepositoryState::Open: break;
    }
    // The problem is kept while a base that could not be read is read again.
    if (git->base_state == ProjectGitBaseState::Failed || git->problem != ProjectGitProblem::None)
        return string_literal("no base to compare with");
    return string_literal("listing changed files");
}

// The rows of the shown tree in `list`, with the scrollbar when they do not fit. O(rows in view).
static void panel_draw_tree(App *app, uint32_t project_index, Rectangle list) {
    Ui *ui = &app->ui;
    const UiMetrics *metrics = &ui->metrics;
    SidePanel *panel = &app->projects[project_index].side_panel;
    SidePanelTreeKind kind = panel->shown_tree;
    SidePanelTree *tree = &panel->trees[(uint32_t)kind];
    const Array<SidePanelRow> *rows = side_panel_tree_shown_rows(tree);
    bool is_focused = app->focus == Focus::SidePanel;
    double row_height = metrics->row_height;
    double list_height = list.height > 0.0f ? (double)list.height : 0.0;
    double content_height = (double)rows->count * row_height;
    panel->page_row_count = (uint32_t)maximum(floor(list_height / maximum(row_height, 1.0)), 1.0);

    uint64_t list_id = ui_id(string_literal("side panel list"), (uint64_t)project_index * TREE_COUNT + (uint64_t)kind);
    UiItemState list_state = ui_item(ui, list_id, list, true);
    if (list_state.was_pressed) panel_take_focus(app, true);
    float delta_x = 0.0f;
    float delta_y = 0.0f;
    if (ui_item_scroll(ui, list_id, &delta_x, &delta_y) && delta_y != 0.0f) {
        tree->scroll_y -= (double)delta_y;
        tree->should_show_selected_row = false;
        tree->row_to_show = INVALID_INDEX;
        tree->has_top = false;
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
            tree->has_top = false;
            panel->should_show_active_file = false;
            app->is_draw_needed = true;
        }
    }
    UiListLayout layout = ui_list_layout(ui, rows_rectangle, rows->count, &tree->scroll_y);

    Arena *arena = &app->frame_arena;
    uint64_t used_size = arena->used_size;
    String active_path = {};
    if (kind == SidePanelTreeKind::Changes)
        active_path = changes_active_path(app, project_index, tree->shown_changes, arena);
    uint32_t pressed_row = INVALID_INDEX;
    uint8_t pressed_press_count = 0;
    uint32_t hovered_row = INVALID_INDEX;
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
        uint64_t row_id = ui_id(string_literal("side panel row"),
                                hash_bytes(path.data, path.size) + (uint64_t)row->kind + (row->is_directory ? 4 : 0));
        if (!has_path) row_id = ui_id(string_literal("side panel row without path"), row->item_index);
        UiItemState state = ui_list_row(ui, row_id, rectangle, row_index == tree->selected_row);
        if (state.was_pressed) {
            pressed_row = row_index;
            pressed_press_count = state.press_count;
        }
        if (state.is_hovered && row->kind == SidePanelRowKind::Item) hovered_row = row_index;
        SidePanelRowContent content = kind == SidePanelTreeKind::Changes
                                          ? side_panel_changes_row_content(tree, row_index, active_path)
                                          : files_row_content(app, project_index, row, path);
        panel->drawn_row_count += 1;
        panel_draw_row(app, rectangle, row->depth, &content);
        if (row_index == tree->selected_row && is_focused) {
            draw_list_add_border(ui->draw_list, rectangle, metrics->border, app->theme.colors[(uint32_t)ThemeColor::Accent]);
        }
    }
    draw_list_pop_clip(ui->draw_list);
    arena_rewind(arena, used_size);

    uint8_t hover_bytes[STATUS_MESSAGE_SIZE_LIMIT];
    StringBuilder hover_text = {hover_bytes, 0, sizeof(hover_bytes), false};
    if (hovered_row != INVALID_INDEX && kind == SidePanelTreeKind::Changes) {
        side_panel_changes_append_hover_text(tree, hovered_row, &hover_text);
    } else if (hovered_row != INVALID_INDEX) {
        uint8_t path_bytes[PROJECT_FILE_PATH_SIZE_LIMIT];
        uint64_t path_size = 0;
        if (tree_row_path(tree, kind, hovered_row, path_bytes, sizeof(path_bytes), &path_size)) {
            status_line_append_path(&hover_text, {path_bytes, path_size});
            if (rows->items[hovered_row].is_directory) string_builder_append_byte(&hover_text, '/');
        }
    }
    panel_set_hover_message(app, panel, tree, hovered_row, string_builder_string(&hover_text));

    if (rows->count == 0 && kind == SidePanelTreeKind::Changes) {
        panel_draw_line(app, list, changes_state_text(app, project_index, tree));
    } else if (rows->count == 0) {
        const ProjectFileIndex *index = tree->shown_index;
        bool is_listed = index != nullptr && index->entry_count > 0;
        panel_draw_line(app, list, is_listed ? string_literal("no files") : string_literal("listing"));
    }
    // Applied after the loop: a press changes the rows the loop walks.
    if (pressed_row != INVALID_INDEX) {
        status_line_dismiss_problem(app);
        panel->should_show_active_file = false;
        tree_select_row(tree, kind, pressed_row);
        panel_take_focus(app, true);
        panel->key_rest_time_nanoseconds = 0;
        bool is_shown = panel_activate_row(app, project_index, pressed_row, pressed_press_count < 2);
        if (is_shown && kind == SidePanelTreeKind::Files) files_keep_selected_row(app, project_index);
    }
}

// "base: main (merge base)": what the changed files are compared with.
static void changes_append_base_label(StringBuilder *label, const ProjectGit *git) {
    const ProjectGitBaseChoice *choice = &git->base_choice;
    string_builder_append(label, string_literal("base: "));
    if (choice->kind == ProjectGitBaseKind::Head) {
        string_builder_append(label, string_literal("HEAD"));
        if (git->base_state == ProjectGitBaseState::Resolved && !git->has_base_commit) {
            string_builder_append(label, string_literal(" (no commit yet)"));
        }
        return;
    }
    string_builder_append(label, {choice->ref_name, choice->ref_name_size});
    if (choice->kind == ProjectGitBaseKind::MergeBase) string_builder_append(label, string_literal(" (merge base)"));
}

void side_panel_draw(App *app, Rectangle rectangle) {
    Ui *ui = &app->ui;
    const UiMetrics *metrics = &ui->metrics;
    uint32_t project_index = app->active_project_index;
    SidePanel *panel = &app->projects[project_index].side_panel;
    if (!panel->is_created) return;

    uint8_t label_bytes[32];
    StringBuilder label = {label_bytes, 0, sizeof(label_bytes), false};
    string_builder_append(&label, string_literal("Changes"));
    uint64_t changed_file_count = 0;
    if (side_panel_changed_file_count(app, project_index, &changed_file_count)) {
        string_builder_append_byte(&label, ' ');
        string_builder_append_uint64(&label, changed_file_count);
    }
    // The two buttons share the border between them and the width in halves, unless that cuts
    // the number of changed files: then Files gives up what it has beyond its label.
    float button_height = minimum(metrics->row_height, rectangle.height);
    float files_width = floorf((rectangle.width + metrics->border) / 2.0f);
    float changes_width = ui_button_width(ui, string_builder_string(&label));
    float files_width_minimum = 5.0f * metrics->cell_width + 2.0f * metrics->border;
    if (rectangle.width - files_width + metrics->border < changes_width) {
        files_width = minimum(files_width, maximum(rectangle.width + metrics->border - changes_width, files_width_minimum));
    }
    Rectangle files_button = {rectangle.x, rectangle.y, files_width, button_height};
    Rectangle changes_button = {rectangle.x + files_width - metrics->border, rectangle.y,
                                rectangle.width - files_width + metrics->border, button_height};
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
    const ProjectGit *git = &app->projects[project_index].git;
    bool has_base_button = panel->shown_tree == SidePanelTreeKind::Changes &&
                           git->repository_state == ProjectGitRepositoryState::Open && list.height > metrics->row_height;
    if (has_base_button) {
        uint8_t base_bytes[PROJECT_GIT_REF_NAME_SIZE_LIMIT + 32];
        StringBuilder base_label = {base_bytes, 0, sizeof(base_bytes), false};
        changes_append_base_label(&base_label, git);
        // Half a cell of the panel's background stands between the button and what is around it.
        float gap = floorf(metrics->cell_width / 2.0f);
        Rectangle base_button = {list.x + gap, list.y + gap, list.width - 2.0f * gap, metrics->row_height};
        if (base_button.width > 0.0f && ui_button(ui, ui_id(string_literal("side panel base"), 0), base_button,
                                                  string_builder_string(&base_label), {})) {
            app_defer_command(app, Command::ChooseBase);
        }
        float used_height = metrics->row_height + 2.0f * gap;
        list.y += used_height;
        list.height -= used_height;
    }
    if (list.height > 0.0f) {
        draw_list_push_clip(ui->draw_list, list);
        panel_draw_tree(app, project_index, list);
        draw_list_pop_clip(ui->draw_list);
    }
    if (app->focus == Focus::SidePanel && list.height > 0.0f) {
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

struct SessionTreeKeys {
    String selected;
    String top;
    String toggled;
};

static SessionTreeKeys session_tree_keys(SidePanelTreeKind kind) {
    if (kind == SidePanelTreeKind::Changes) {
        return {string_literal("changes.selected"), string_literal("changes.top"), string_literal("changes.collapsed")};
    }
    return {string_literal("files.selected"), string_literal("files.top"), string_literal("files.expanded")};
}

// Appends the line that names the row of `reference`, when it is one of an item.
static void session_append_row(StringBuilder *text, String key, SidePanelTreeKind kind, SidePanelRowReference reference) {
    if (reference.kind != SidePanelRowKind::Item || reference.path_size == 0) return;
    bool is_changes_directory = kind == SidePanelTreeKind::Changes && reference.is_directory;
    if (is_changes_directory && reference.path_size < sizeof(reference.path)) {
        reference.path[reference.path_size] = '/';
        reference.path_size += 1;
    }
    session_append_path(text, key, {reference.path, reference.path_size});
}

static void session_append_tree_rows(const App *app, const SidePanelTree *tree, SidePanelTreeKind kind,
                                     StringBuilder *text) {
    SessionTreeKeys keys = session_tree_keys(kind);
    session_append_row(text, keys.selected, kind, tree->selected);
    SidePanelRowReference top = {};
    double row_height = app->ui.metrics.row_height;
    if (tree->has_top) {
        top = tree->top;
    } else if (tree->has_shown_rows && tree->scroll_y > 0.0 && row_height > 0.0) {
        double top_row = floor(tree->scroll_y / row_height);
        if (top_row < (double)side_panel_tree_shown_rows(tree)->count)
            tree_set_reference(tree, kind, (uint32_t)top_row, &top);
    }
    session_append_row(text, keys.top, kind, top);
}

// The directories whose rows are shown first: they are what the user sees come back. A line that
// does not fit ends them, so that the builder is never truncated: the session keeps no truncated
// text. False when a line did not fit.
static bool session_append_tree_set(const SidePanelTree *tree, SidePanelTreeKind kind, StringBuilder *text) {
    SessionTreeKeys keys = session_tree_keys(kind);
    const SidePanelPathSet *set = &tree->toggled;
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        for (uint64_t path_index = 0; path_index < set->paths.count; path_index += 1) {
            const SidePanelPath *path = &set->paths.items[path_index];
            bool is_shown = path->use_stamp >= set->use_stamp;
            if (path->is_removed || is_shown != (pass == 0)) continue;
            if (!session_append_path(text, keys.toggled, path_set_path(set, (uint32_t)path_index))) return false;
        }
    }
    return true;
}

void side_panel_append_session_text(const App *app, uint32_t project_index, StringBuilder *text) {
    const SidePanel *panel = &app->projects[project_index].side_panel;
    if (!panel->is_created) return;
    if (panel->shown_tree == SidePanelTreeKind::Changes) {
        session_append_path(text, string_literal("tree"), string_literal("changes"));
    }
    for (uint32_t kind = 0; kind < TREE_COUNT; kind += 1) {
        session_append_tree_rows(app, &panel->trees[kind], (SidePanelTreeKind)kind, text);
    }
    // The set of the tree that is shown has the room first.
    uint32_t first_kind = (uint32_t)panel->shown_tree;
    uint32_t second_kind = TREE_COUNT - 1 - first_kind;
    if (!session_append_tree_set(&panel->trees[first_kind], (SidePanelTreeKind)first_kind, text)) return;
    session_append_tree_set(&panel->trees[second_kind], (SidePanelTreeKind)second_kind, text);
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
    if (string_equals(key, string_literal("tree"))) {
        bool is_files = string_equals(value, string_literal("files"));
        if (!is_files && !string_equals(value, string_literal("changes"))) return false;
        panel->shown_tree = is_files ? SidePanelTreeKind::Files : SidePanelTreeKind::Changes;
        return true;
    }
    SidePanelRowReference reference = {};
    if (!session_parse_path(value, &reference)) return false;
    for (uint32_t kind = 0; kind < TREE_COUNT; kind += 1) {
        SidePanelTree *tree = &panel->trees[kind];
        SessionTreeKeys keys = session_tree_keys((SidePanelTreeKind)kind);
        if (string_equals(key, keys.toggled)) {
            return side_panel_path_set_insert(&tree->toggled, {reference.path, reference.path_size});
        }
        // The row a line names is looked for when the rows are next complete: setting
        // shown_change_count to a count the set never has makes that happen for rows that are shown.
        if (string_equals(key, keys.selected)) {
            tree->selected = reference;
            tree->selected_row = INVALID_INDEX;
            tree->shown_change_count = UINT64_MAX;
            return true;
        }
        if (string_equals(key, keys.top)) {
            tree->top = reference;
            tree->top_offset = 0.0f;
            tree->has_top = true;
            tree->shown_change_count = UINT64_MAX;
            return true;
        }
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
