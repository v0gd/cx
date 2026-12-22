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

// Where in the paths of the changed files [first_item, end_item) of a directory, whose names
// begin at `name_offset`, the names part: the list is in the order of its bytes, so what its
// first and its last path share, all of them share. O(one name).
static uint32_t changes_key_offset(const ProjectGitChangedList *list, uint32_t first_item, uint32_t end_item,
                                   uint64_t name_offset) {
    if (end_item - first_item < 2) return (uint32_t)name_offset;
    String first = changes_item_path(list, first_item);
    String last = changes_item_path(list, end_item - 1);
    uint64_t limit = minimum(first.size, last.size);
    uint64_t offset = name_offset;
    while (offset < limit && first.data[offset] == last.data[offset] && first.data[offset] != '/') offset += 1;
    return (uint32_t)offset;
}

void side_panel_changes_begin_deriving(App *app, uint32_t project_index, SidePanelTree *tree) {
    side_panel_changes_return_list(app, &tree->derived_changes);
    tree->derived_changes = project_git_lend_changed_list(app, project_index);
    tree->derived_generation = tree->derived_changes != nullptr ? tree->derived_changes->generation : 0;
    tree->derived_next_item = 0;
    tree->derived_open_count = 1;
    tree->derived_open_rows[0] = INVALID_INDEX;
    tree->derived_open_items[0] = 0;
    tree->derived_open_end_items[0] = tree->derived_changes != nullptr ? tree->derived_changes->count : 0;
    tree->derived_path_sizes[0] = 0;
    tree->derived_step = SidePanelDeriveStep::Collect;
    tree->derived_key_offset =
        tree->derived_changes != nullptr ? changes_key_offset(tree->derived_changes, 0, tree->derived_changes->count, 0) : 0;
    array_clear(&tree->derived_children);
    array_clear(&tree->derived_merged);
}

// The path that the order of the rows goes by, and whether its last name is that of a directory:
// an untracked directory that the list holds as a whole is one, without the "/" its path ends in.
static String changes_order_path(String path, bool is_directory, bool *is_last_name_directory) {
    bool has_slash = path.size > 0 && path.data[path.size - 1] == '/';
    *is_last_name_directory = is_directory || has_slash;
    return string_slice(path, 0, path.size - (has_slash ? 1 : 0));
}

// The order of the rows, which is the order of a ProjectFileIndex (app/project_files.h): negative,
// zero or positive as the path `a` stands before, at the place of, or after `b`. Paths are
// compared name by name. Of two names in one directory the directory comes first, then the name
// that is first without regard to the case of ASCII letters, then the one that is first by its
// bytes; a directory stands before everything below it. `…_is_directory` says what the last
// name of a path is. O(the bytes both paths begin with, and one name).
static int32_t changes_compare_order(String a, bool a_is_directory, String b, bool b_is_directory) {
    uint64_t limit = minimum(a.size, b.size);
    uint64_t common_size = 0;
    while (common_size < limit && a.data[common_size] == b.data[common_size]) common_size += 1;
    bool is_a_at_end = common_size == a.size;
    bool is_b_at_end = common_size == b.size;
    if (is_a_at_end && is_b_at_end) return a_is_directory == b_is_directory ? 0 : (a_is_directory ? -1 : 1);
    // One path ends where the other goes on below a directory of the same name.
    if (is_a_at_end && b.data[common_size] == '/') return a_is_directory ? -1 : 1;
    if (is_b_at_end && a.data[common_size] == '/') return b_is_directory ? 1 : -1;
    uint64_t a_end = common_size;
    uint64_t b_end = common_size;
    while (a_end < a.size && a.data[a_end] != '/') a_end += 1;
    while (b_end < b.size && b.data[b_end] != '/') b_end += 1;
    bool is_a_name_directory = a_end < a.size || a_is_directory;
    bool is_b_name_directory = b_end < b.size || b_is_directory;
    if (is_a_name_directory != is_b_name_directory) return is_a_name_directory ? -1 : 1;
    for (uint64_t offset = common_size; offset < a_end && offset < b_end; offset += 1) {
        uint8_t a_byte = ascii_to_lower(a.data[offset]);
        uint8_t b_byte = ascii_to_lower(b.data[offset]);
        if (a_byte != b_byte) return a_byte < b_byte ? -1 : 1;
    }
    if (a_end != b_end) return a_end < b_end ? -1 : 1;
    return a.data[common_size] < b.data[common_size] ? -1 : 1;
}

constexpr uint64_t CHILD_IS_DIRECTORY_ROW = 1;
constexpr uint64_t CHILD_NAME_IS_READ = 2;
constexpr uint32_t CHILD_ORDER_SHIFT = 7;
constexpr uint32_t CHILD_KEY_BYTE_COUNT = 7;

// SidePanelChild.order_key of a name whose first `key_offset` bytes all names of its directory
// share. `has_directories_below` says that the name goes on behind a "/", which only the name of
// something that is no row of a directory does.
static uint64_t changes_order_key(String name, uint64_t key_offset, bool is_directory, bool is_directory_row,
                                  bool has_directories_below) {
    uint64_t key = is_directory ? 0 : 1ull << 63;
    for (uint32_t index = 0; index < CHILD_KEY_BYTE_COUNT && key_offset + index < name.size; index += 1) {
        key |= (uint64_t)ascii_to_lower(name.data[key_offset + index]) << (55 - 8 * index);
    }
    // Two names without a capital letter stand in the order of the rows as the list has them,
    // which is the order of their bytes; of two directories only when neither goes on, behind
    // what the key holds, with a byte that the order of the list puts in front of the "/" that
    // follows the shorter name there. A long name is not searched for that.
    constexpr uint64_t SEARCHED_SIZE_LIMIT = 256;
    uint8_t capital_letters = 0;
    uint8_t bytes_before_slash = 0;
    bool is_searched = name.size - minimum(name.size, key_offset) <= SEARCHED_SIZE_LIMIT;
    for (uint64_t offset = key_offset; offset < name.size && is_searched; offset += 1) {
        capital_letters |= (uint8_t)((uint8_t)(name.data[offset] - 'A') < 26);
        bytes_before_slash |= (uint8_t)(offset >= key_offset + CHILD_KEY_BYTE_COUNT && name.data[offset] < '/');
    }
    bool is_name_read =
        !is_searched || capital_letters != 0 || (is_directory && bytes_before_slash != 0) || has_directories_below;
    return key | (is_name_read ? CHILD_NAME_IS_READ : 0) | (is_directory_row ? CHILD_IS_DIRECTORY_ROW : 0);
}

// Compares two things of the open directory whose names begin at `name_offset`, as
// changes_compare_order does. `cost` gets what that takes from the budget.
static int32_t changes_compare_children(const ProjectGitChangedList *list, uint64_t name_offset, const SidePanelChild *a,
                                        const SidePanelChild *b, uint32_t *cost) {
    *cost = 1;
    uint64_t a_order = a->order_key >> CHILD_ORDER_SHIFT;
    uint64_t b_order = b->order_key >> CHILD_ORDER_SHIFT;
    if (a_order != b_order) return a_order < b_order ? -1 : 1;
    if (((a->order_key | b->order_key) & CHILD_NAME_IS_READ) == 0) return a->first_item < b->first_item ? -1 : 1;
    bool a_is_directory = false;
    bool b_is_directory = false;
    String a_path = changes_order_path(changes_item_path(list, a->first_item), false, &a_is_directory);
    String b_path = changes_order_path(changes_item_path(list, b->first_item), false, &b_is_directory);
    a_path = string_slice(a_path, name_offset, a_path.size);
    b_path = string_slice(b_path, name_offset, b_path.size);
    *cost +=
        SIDE_PANEL_NAME_COMPARISON_COST + (uint32_t)(minimum(a_path.size, b_path.size) / SIDE_PANEL_PATH_BYTES_PER_ENTRY);
    return changes_compare_order(a_path, a_is_directory, b_path, b_is_directory);
}

// Where the changed files below a directory end: the one at `item_index` lies below a directory
// of the open directory, the path of that directory has `directory_size` bytes, the names of the
// open directory begin at `name_offset` and its files end in front of `end_item`. The files
// below a directory follow one another in the list. Their end is searched for in steps that
// double, and then by bisection between the last two: O(log2(files below it)) comparisons, so
// that many small directories do not each pay for the length of the list.
static uint32_t changes_find_directory_end(const ProjectGitChangedList *list, uint32_t item_index, uint32_t end_item,
                                           uint64_t name_offset, uint64_t directory_size, uint32_t *cost) {
    String path = changes_item_path(list, item_index);
    String start = string_slice(path, name_offset, directory_size + 1);
    uint32_t low = item_index + 1;
    uint32_t high = maximum(end_item, low);
    uint32_t step_count = 0;
    for (uint32_t stride = 1; high - low >= stride; stride *= 2) {
        uint32_t probe = low + stride - 1;
        String other = changes_item_path(list, probe);
        step_count += 1;
        if (other.size > directory_size && memcmp(other.data + name_offset, start.data, start.size) == 0) {
            low = probe + 1;
        } else {
            high = probe;
            break;
        }
    }
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        String other = changes_item_path(list, middle);
        bool is_below = other.size > directory_size && memcmp(other.data + name_offset, start.data, start.size) == 0;
        if (is_below) {
            low = middle + 1;
        } else {
            high = middle;
        }
        step_count += 1;
    }
    *cost = step_count +
            (uint32_t)minimum<uint64_t>((uint64_t)step_count * start.size / SIDE_PANEL_PATH_BYTES_PER_ENTRY, UINT32_MAX / 2);
    return low;
}

// Notes the thing of the deepest open directory that begins at derived_next_item, and goes on
// behind it. False when derived_children has no room, which a list within its limit never causes.
static bool changes_collect_child(SidePanelTree *tree, const ProjectGitChangedList *list, uint32_t *budget) {
    uint32_t depth = tree->derived_open_count - 1;
    uint32_t item_index = tree->derived_next_item;
    uint64_t name_offset = tree->derived_path_sizes[depth];
    String path = changes_item_path(list, item_index);
    uint64_t part_size = changes_directory_part_size(list, item_index, path);
    // The name of a row is searched for its first "/", whether or not it has one.
    uint64_t name_size = path.size - minimum<uint64_t>(path.size, name_offset);
    uint32_t cost = SIDE_PANEL_CHANGED_FILE_COST + (uint32_t)(name_size / SIDE_PANEL_PATH_BYTES_PER_ENTRY);
    const uint8_t *slash =
        name_offset < part_size ? (const uint8_t *)memchr(path.data + name_offset, '/', part_size - name_offset) : nullptr;
    uint64_t name_end = slash != nullptr ? (uint64_t)(slash - path.data) : maximum(part_size, name_offset);
    SidePanelChild child = {};
    child.first_item = item_index;
    child.end_item = item_index + 1;
    // A directory that lies too deep, or whose path no row can carry, is no row: what lies below
    // it stays where the order has the directory.
    bool is_directory_row =
        slash != nullptr && tree->derived_open_count <= SIDE_PANEL_DEPTH_LIMIT && name_end <= PROJECT_FILE_PATH_SIZE_LIMIT;
    if (is_directory_row) {
        uint32_t search_cost = 0;
        child.end_item = changes_find_directory_end(list, item_index, tree->derived_open_end_items[depth], name_offset,
                                                    name_end, &search_cost);
        cost += search_cost;
    }
    child.order_key = changes_order_key(string_slice(path, name_offset, name_end), tree->derived_key_offset - name_offset,
                                        slash != nullptr || list->items[item_index].is_directory, is_directory_row,
                                        slash != nullptr && !is_directory_row);
    *budget -= minimum(*budget, cost);
    SidePanelChild *appended = array_append(&tree->derived_children);
    if (appended == nullptr) return false;
    *appended = child;
    tree->derived_next_item = child.end_item;
    return true;
}

// Asks the processor for the memory that comparing the things behind `child_index` of a run will
// read: the names of a run lie anywhere in the list, and a merge that waited for each of them
// would take five times as long as the budget counts for it.
static void changes_prefetch_names(const ProjectGitChangedList *list, const SidePanelChild *children, uint32_t child_index,
                                   uint32_t end_child, uint64_t name_offset) {
    constexpr uint32_t ITEM_DISTANCE = 12;
    constexpr uint32_t NAME_DISTANCE = 6;
    if (end_child - child_index > ITEM_DISTANCE &&
        (children[child_index + ITEM_DISTANCE].order_key & CHILD_NAME_IS_READ) != 0) {
        __builtin_prefetch(&list->items[children[child_index + ITEM_DISTANCE].first_item]);
    }
    if (end_child - child_index > NAME_DISTANCE &&
        (children[child_index + NAME_DISTANCE].order_key & CHILD_NAME_IS_READ) != 0) {
        __builtin_prefetch(list->items[children[child_index + NAME_DISTANCE].first_item].path.data + name_offset);
    }
}

// Brings the things of the deepest open directory into the order of the rows, for as long as
// the budget lasts: a merge sort from runs of one, which passes over two runs that stand in
// order already, so a directory whose names the list has in the order of the rows costs one
// comparison per thing and one of many names in any order O(n log2 n) of them. True when it is
// done.
static bool changes_sort_children(SidePanelTree *tree, const ProjectGitChangedList *list, uint32_t *budget) {
    uint32_t depth = tree->derived_open_count - 1;
    uint32_t first_child = tree->derived_open_items[depth];
    uint32_t count = (uint32_t)tree->derived_children.count - first_child;
    SidePanelChild *children = tree->derived_children.items + first_child;
    Array<SidePanelChild> *merged = &tree->derived_merged;
    uint64_t name_offset = tree->derived_path_sizes[depth];
    while (*budget > 0) {
        uint32_t width = tree->derived_sort_width;
        uint32_t position = tree->derived_sort_position;
        uint32_t cost = 1;
        if (tree->derived_step == SidePanelDeriveStep::Sort) {
            if (width >= count) return true;
            if (count - position <= width) {
                tree->derived_sort_width = width * 2;
                tree->derived_sort_position = 0;
                continue;
            }
            uint32_t middle = position + width;
            if (changes_compare_children(list, name_offset, &children[middle - 1], &children[middle], &cost) <= 0) {
                tree->derived_sort_position = position + minimum(2 * width, count - position);
            } else {
                tree->derived_sort_left = position;
                tree->derived_sort_right = middle;
                array_clear(merged);
                tree->derived_step = SidePanelDeriveStep::Merge;
            }
            *budget -= minimum(*budget, cost);
            continue;
        }
        uint32_t middle = position + width;
        uint32_t end = position + minimum(2 * width, count - position);
        if (tree->derived_step == SidePanelDeriveStep::Merge) {
            uint32_t left = tree->derived_sort_left;
            uint32_t right = tree->derived_sort_right;
            if (left < middle && right < end) {
                changes_prefetch_names(list, children, left, middle, name_offset);
                changes_prefetch_names(list, children, right, end, name_offset);
                bool is_left_next =
                    changes_compare_children(list, name_offset, &children[left], &children[right], &cost) <= 0;
                *array_append(merged) = children[is_left_next ? left : right];
                tree->derived_sort_left += is_left_next ? 1 : 0;
                tree->derived_sort_right += is_left_next ? 0 : 1;
            } else {
                // What is left of the right run stands where it belongs already.
                uint32_t moved_count = minimum(middle - left, *budget);
                if (moved_count > 0)
                    memcpy((void *)array_append(merged, moved_count), &children[left], moved_count * sizeof(SidePanelChild));
                tree->derived_sort_left += moved_count;
                cost += moved_count;
                if (tree->derived_sort_left == middle) {
                    tree->derived_sort_copied = 0;
                    tree->derived_step = SidePanelDeriveStep::CopyBack;
                }
            }
            *budget -= minimum(*budget, cost);
            continue;
        }
        uint32_t copied_count = tree->derived_sort_copied;
        uint32_t moved_count = minimum((uint32_t)merged->count - copied_count, *budget);
        memcpy((void *)&children[position + copied_count], &merged->items[copied_count],
               moved_count * sizeof(SidePanelChild));
        tree->derived_sort_copied += moved_count;
        *budget -= minimum(*budget, 1 + moved_count);
        if (tree->derived_sort_copied == merged->count) {
            array_clear(merged);
            tree->derived_sort_position = end;
            tree->derived_step = SidePanelDeriveStep::Sort;
        }
    }
    return false;
}

// The row of a directory of an open directory.
struct ChangesDirectory {
    uint64_t path_size;   // of the whole chain, relative to the project directory
    bool is_collapsed;
    uint32_t cost;        // what reading it takes from the budget
};

// The row that stands for the directory `child` of the open directory whose names begin at
// `name_offset`. That directory, and with it every directory below it that is the only thing its
// directory holds, is one row: the chain ends where the first and the last file below it in the
// list part, at the last "/" both have. It is collapsed when the set holds any directory of the
// chain.
static ChangesDirectory changes_read_directory(SidePanelTree *tree, const ProjectGitChangedList *list,
                                               const SidePanelChild *child, uint64_t name_offset) {
    String path = changes_item_path(list, child->first_item);
    uint64_t part_size = changes_directory_part_size(list, child->first_item, path);
    uint64_t first_size = name_offset;
    while (first_size < part_size && path.data[first_size] != '/') first_size += 1;
    String last = changes_item_path(list, child->end_item - 1);
    uint64_t common_limit = minimum(minimum(part_size, changes_directory_part_size(list, child->end_item - 1, last)),
                                    PROJECT_FILE_PATH_SIZE_LIMIT + 1);
    uint64_t common_size = minimum(first_size + 1, common_limit);
    while (common_size < common_limit && path.data[common_size] == last.data[common_size]) common_size += 1;
    uint64_t chain_size = first_size;
    for (uint64_t offset = common_size; offset > first_size + 1; offset -= 1) {
        if (path.data[offset - 1] != '/') continue;
        chain_size = offset - 1;
        break;
    }
    ChangesDirectory directory = {};
    directory.path_size = chain_size;
    uint64_t hashed_size = 0;
    uint32_t lookup_count = 0;
    for (uint64_t size = first_size; size <= chain_size && tree->toggled.path_count > 0; size += 1) {
        if (size < chain_size && path.data[size] != '/') continue;
        hashed_size += size;
        lookup_count += 1;
        if (side_panel_path_set_use(&tree->toggled, string_slice(path, 0, size))) directory.is_collapsed = true;
    }
    uint64_t read_size = (common_size - name_offset) + hashed_size;
    directory.cost = 1 + lookup_count * SIDE_PANEL_DIRECTORY_COST +
                     (uint32_t)minimum<uint64_t>(read_size / SIDE_PANEL_PATH_BYTES_PER_ENTRY, UINT32_MAX / 2);
    return directory;
}

// Makes the row of the next thing of the deepest open directory, and opens the directory of a
// row that is expanded. False at SIDE_PANEL_ROW_LIMIT.
static bool changes_emit_child(SidePanelTree *tree, const ProjectGitChangedList *list, Array<SidePanelRow> *rows,
                               uint32_t *budget) {
    uint32_t depth = tree->derived_open_count - 1;
    SidePanelChild child = tree->derived_children.items[tree->derived_next_children[depth]];
    SidePanelRow row = {};
    row.item_index = child.first_item;
    row.parent_row = tree->derived_open_rows[depth];
    row.depth = (uint8_t)depth;
    row.kind = SidePanelRowKind::Item;
    uint32_t row_index = (uint32_t)rows->count;
    if ((child.order_key & CHILD_IS_DIRECTORY_ROW) == 0) {
        *budget -= minimum<uint32_t>(*budget, 1);
        if (!side_panel_rows_append(rows, row)) return false;
        tree->derived_next_children[depth] += 1;
        return true;
    }
    ChangesDirectory directory = changes_read_directory(tree, list, &child, tree->derived_path_sizes[depth]);
    *budget -= minimum(*budget, directory.cost);
    row.is_directory = true;
    row.is_expanded = !directory.is_collapsed;
    row.path_size = (uint16_t)directory.path_size;
    if (!side_panel_rows_append(rows, row)) return false;
    tree->derived_next_children[depth] += 1;
    if (directory.is_collapsed) return true;
    tree->derived_open_rows[depth + 1] = row_index;
    tree->derived_open_items[depth + 1] = (uint32_t)tree->derived_children.count;
    tree->derived_open_end_items[depth + 1] = child.end_item;
    tree->derived_path_sizes[depth + 1] = (uint16_t)(directory.path_size + 1);
    tree->derived_open_count += 1;
    tree->derived_next_item = child.first_item;
    tree->derived_step = SidePanelDeriveStep::Collect;
    tree->derived_key_offset = changes_key_offset(list, child.first_item, child.end_item, directory.path_size + 1);
    *budget -=
        minimum(*budget, 1 + (tree->derived_key_offset - (uint32_t)directory.path_size) / SIDE_PANEL_PATH_BYTES_PER_ENTRY);
    return true;
}

bool side_panel_changes_derive_rows(SidePanelTree *tree, uint32_t budget, bool *is_cut) {
    const ProjectGitChangedList *list = tree->derived_changes;
    Array<SidePanelRow> *rows = &tree->rows[1 - tree->shown_list];
    *is_cut = false;
    if (list == nullptr) return true;
    bool is_full = false;
    bool is_complete = false;
    while (budget > 0 && !is_full && !is_complete) {
        uint32_t depth = tree->derived_open_count - 1;
        if (tree->derived_step == SidePanelDeriveStep::Collect) {
            if (tree->derived_next_item < tree->derived_open_end_items[depth]) {
                is_full = !changes_collect_child(tree, list, &budget);
            } else {
                tree->derived_sort_width = 1;
                tree->derived_sort_position = 0;
                tree->derived_step = SidePanelDeriveStep::Sort;
            }
        } else if (tree->derived_step != SidePanelDeriveStep::Emit) {
            if (!changes_sort_children(tree, list, &budget)) continue;
            tree->derived_next_children[depth] = tree->derived_open_items[depth];
            tree->derived_step = SidePanelDeriveStep::Emit;
        } else if (tree->derived_next_children[depth] < tree->derived_children.count) {
            is_full = !changes_emit_child(tree, list, rows, &budget);
        } else if (depth > 0) {
            uint32_t first_child = tree->derived_open_items[depth];
            array_remove(&tree->derived_children, first_child, tree->derived_children.count - first_child);
            tree->derived_open_count -= 1;
        } else {
            is_complete = true;
        }
    }
    if (!is_complete && !is_full) return false;
    array_clear(&tree->derived_children);
    array_clear(&tree->derived_merged);
    array_release_unused(&tree->derived_children);
    array_release_unused(&tree->derived_merged);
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

// The shown row with this path that is a directory's or not: the rows stand in the order of
// changes_compare_order, so it is found by bisection, O(log2(rows)) comparisons of paths.
static uint32_t changes_find_row(const SidePanelTree *tree, String path, bool is_directory) {
    const Array<SidePanelRow> *rows = side_panel_tree_shown_rows(tree);
    const ProjectGitChangedList *list = tree->shown_changes;
    bool is_path_directory = false;
    path = changes_order_path(path, is_directory, &is_path_directory);
    uint64_t low = 0;
    uint64_t high = rows->count;
    if (high > 0 && rows->items[high - 1].kind != SidePanelRowKind::Item) high -= 1;
    while (low < high) {
        uint64_t middle = low + (high - low) / 2;
        const SidePanelRow *row = &rows->items[middle];
        String row_path = changes_item_path(list, row->item_index);
        if (row->is_directory) row_path = string_slice(row_path, 0, row->path_size);
        bool is_row_directory = false;
        row_path = changes_order_path(row_path, row->is_directory, &is_row_directory);
        int32_t order = changes_compare_order(row_path, is_row_directory, path, is_path_directory);
        if (order == 0) return (uint32_t)middle;
        if (order < 0) {
            low = middle + 1;
        } else {
            high = middle;
        }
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
    uint32_t row_index = changes_find_row(tree, path, reference->is_directory);
    return row_index != INVALID_INDEX ? row_index : changes_find_row(tree, path, !reference->is_directory);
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
