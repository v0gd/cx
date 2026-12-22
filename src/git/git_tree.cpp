#include "base/string.h"
#include "git/git_list.h"
#include "git/git_object_reader.h"
#include "git/git_objects.h"

constexpr uint32_t GIT_TREE_MODE_DIGIT_LIMIT = 8;
constexpr uint64_t GIT_TREE_CANCEL_CHECK_INTERVAL = 4096;

// Reads the entry at `*offset` of a tree's content and moves `*offset` behind it. False when there is
// no well-formed entry: "<octal mode> <name>", a zero byte and the bytes of an object id, where the
// name is not empty, holds no '/' and is neither "." nor "..". `entry->name` is a slice of `content`.
static bool git_tree_content_read_entry(String content, uint32_t object_id_size, uint64_t *offset, GitTreeEntry *entry) {
    uint64_t position = *offset;
    uint32_t mode = 0;
    uint32_t digit_count = 0;
    while (position < content.size && content.data[position] != ' ') {
        uint8_t byte = content.data[position];
        if (byte < '0' || byte > '7' || digit_count == GIT_TREE_MODE_DIGIT_LIMIT) return false;
        mode = (mode << 3) | (uint32_t)(byte - '0');
        digit_count += 1;
        position += 1;
    }
    if (position >= content.size || digit_count == 0) return false;
    position += 1;
    uint64_t name_end_offset = string_find_byte(content, 0, position);
    if (name_end_offset == INVALID_OFFSET) return false;
    String name = string_slice(content, position, name_end_offset);
    if (name.size == 0 || string_find_byte(name, '/', 0) != INVALID_OFFSET) return false;
    if (string_equals(name, string_literal(".")) || string_equals(name, string_literal(".."))) return false;
    position = name_end_offset + 1;
    if (content.size - position < object_id_size) return false;
    *entry = {};
    entry->name = name;
    memcpy(entry->id.bytes, content.data + position, object_id_size);
    entry->mode = mode;
    *offset = position + object_id_size;
    return true;
}

static bool git_tree_entry_is_directory(const GitTreeEntry *entry) {
    return (entry->mode & GIT_MODE_KIND_MASK) == GIT_MODE_DIRECTORY;
}

// The order git_tree_read describes.
static int32_t git_tree_entry_compare(const GitTreeEntry *a, const GitTreeEntry *b) {
    uint64_t common_size = minimum(a->name.size, b->name.size);
    int32_t order = memcmp(a->name.data, b->name.data, common_size);
    if (order != 0) return order;
    uint8_t a_byte = git_tree_entry_is_directory(a) ? '/' : 0;
    uint8_t b_byte = git_tree_entry_is_directory(b) ? '/' : 0;
    if (a->name.size > common_size) a_byte = a->name.data[common_size];
    if (b->name.size > common_size) b_byte = b->name.data[common_size];
    return (int32_t)a_byte - (int32_t)b_byte;
}

// Walks the entries of one tree and checks them: every entry is well-formed and comes after the one
// before it. A tree that fails is not used at all, because a list of files built from it would not
// be in the order that searching it relies on.
struct GitTreeScan {
    String content;
    uint32_t object_id_size;
    uint64_t offset;
    GitTreeEntry previous_entry;
    bool has_previous_entry;
};

enum struct GitTreeStep : uint8_t {
    Entry,
    End,
    Corrupt,
};

static void git_tree_scan_create(GitTreeScan *scan, String content, uint32_t object_id_size) {
    *scan = {};
    scan->content = content;
    scan->object_id_size = object_id_size;
}

static GitTreeStep git_tree_scan_next(GitTreeScan *scan, GitTreeEntry *entry) {
    if (scan->offset == scan->content.size) return GitTreeStep::End;
    if (!git_tree_content_read_entry(scan->content, scan->object_id_size, &scan->offset, entry)) {
        return GitTreeStep::Corrupt;
    }
    if (scan->has_previous_entry && git_tree_entry_compare(&scan->previous_entry, entry) >= 0) return GitTreeStep::Corrupt;
    scan->previous_entry = *entry;
    scan->has_previous_entry = true;
    return GitTreeStep::Entry;
}

GitResult git_tree_read(GitRepository *repository, GitObjectId tree_id, Arena *arena, GitTreeEntry **entries,
                        uint32_t *entry_count) {
    ASSERT(arena != &repository->scratch);
    *entries = nullptr;
    *entry_count = 0;
    uint64_t arena_mark = arena->used_size;
    GitObjectReader reader;
    git_object_reader_create(&reader, repository, nullptr);
    String content;
    GitResult result =
        git_object_reader_read_kind(&reader, tree_id, GitObjectKind::Tree, GIT_TREE_SIZE_LIMIT, arena, &content);
    git_object_reader_destroy(&reader);
    if (result != GitResult::Ok) return result;

    GitTreeScan scan;
    git_tree_scan_create(&scan, content, repository->object_id_size);
    GitTreeEntry entry;
    uint32_t count = 0;
    GitTreeStep step = git_tree_scan_next(&scan, &entry);
    while (step == GitTreeStep::Entry) {
        count += 1;
        step = git_tree_scan_next(&scan, &entry);
    }
    GitTreeEntry *items = step == GitTreeStep::End ? arena_allocate_array<GitTreeEntry>(arena, count) : nullptr;
    if (items == nullptr) {
        arena_rewind(arena, arena_mark);
        return step == GitTreeStep::End ? GitResult::ArenaFull : GitResult::Corrupt;
    }
    git_tree_scan_create(&scan, content, repository->object_id_size);
    for (uint32_t entry_index = 0; entry_index < count; entry_index += 1) git_tree_scan_next(&scan, &items[entry_index]);
    *entries = items;
    *entry_count = count;
    return GitResult::Ok;
}

GitResult git_tree_find_path(GitRepository *repository, GitObjectId tree_id, String path, Arena *arena,
                             GitTreeEntry *entry) {
    Arena *scratch = &repository->scratch;
    ASSERT(arena != scratch);
    *entry = {};
    uint64_t scratch_mark = scratch->used_size;
    GitObjectReader reader;
    git_object_reader_create(&reader, repository, nullptr);
    GitObjectId directory_tree_id = tree_id;
    uint64_t component_offset = 0;
    GitResult result = GitResult::Ok;
    for (;;) {
        uint64_t component_end_offset = string_find_byte(path, '/', component_offset);
        bool is_last_component = component_end_offset == INVALID_OFFSET;
        if (is_last_component) component_end_offset = path.size;
        String component = string_slice(path, component_offset, component_end_offset);
        if (component.size == 0) {
            result = GitResult::NotFound;
            break;
        }
        String content;
        result = git_object_reader_read_kind(&reader, directory_tree_id, GitObjectKind::Tree, GIT_TREE_SIZE_LIMIT, scratch,
                                             &content);
        if (result != GitResult::Ok) break;

        GitTreeScan scan;
        git_tree_scan_create(&scan, content, repository->object_id_size);
        GitTreeEntry candidate;
        GitTreeEntry found = {};
        GitTreeEntry found_ignoring_case = {};
        bool is_found = false;
        uint64_t ignoring_case_count = 0;
        GitTreeStep step = git_tree_scan_next(&scan, &candidate);
        while (step == GitTreeStep::Entry) {
            if (string_equals(candidate.name, component)) {
                found = candidate;
                is_found = true;
            } else if (repository->is_case_insensitive && string_equals_ignoring_ascii_case(candidate.name, component)) {
                found_ignoring_case = candidate;
                ignoring_case_count += 1;
            }
            step = git_tree_scan_next(&scan, &candidate);
        }
        if (step == GitTreeStep::Corrupt) {
            result = GitResult::Corrupt;
            break;
        }
        if (!is_found && ignoring_case_count == 1) {
            found = found_ignoring_case;
            is_found = true;
        }
        if (!is_found) {
            result = GitResult::NotFound;
            break;
        }
        bool is_submodule = (found.mode & GIT_MODE_KIND_MASK) == GIT_MODE_SUBMODULE;
        if (is_last_component || is_submodule) {
            String name = string_copy(found.name, arena);
            if (name.data == nullptr) {
                result = GitResult::ArenaFull;
                break;
            }
            *entry = found;
            entry->name = name;
            result = is_last_component ? GitResult::Ok : GitResult::InSubmodule;
            break;
        }
        if (!git_tree_entry_is_directory(&found)) {
            result = GitResult::NotFound;
            break;
        }
        directory_tree_id = found.id;
        component_offset = component_end_offset + 1;
        arena_rewind(scratch, scratch_mark);
    }
    arena_rewind(scratch, scratch_mark);
    git_object_reader_destroy(&reader);
    return result;
}

// One directory of the tree that git_tree_list_files walks.
struct GitTreeNode {
    GitObjectId id;
    String content;              // in scratch, once the tree was read
    String name;                 // a slice of the parent's content
    uint64_t path_size;          // of the directory's path with its trailing '/'; 0 for the root
    uint64_t resume_offset;      // in `content`, of the entry to list next
    uint32_t parent_index;
    uint32_t next_child_index;   // the directories of a tree follow each other in the order of its entries
};

GitResult git_tree_list_files(GitRepository *repository, GitObjectId tree_id, Arena *arena, GitTreeFile **files,
                              uint32_t *file_count, JobControl *control) {
    Arena *scratch = &repository->scratch;
    ASSERT(arena != scratch);
    *files = nullptr;
    *file_count = 0;
    uint64_t scratch_mark = scratch->used_size;
    uint64_t arena_mark = arena->used_size;
    uint32_t object_id_size = repository->object_id_size;
    GitObjectReader reader;
    git_object_reader_create(&reader, repository, control);

    // First every tree is read, once, into scratch, which tells how many files there are and how
    // long their paths are; then the list is written into two allocations of exactly that size.
    GitList<GitTreeNode> nodes = {};
    uint64_t listed_file_count = 0;
    uint64_t path_total_size = 0;
    uint64_t directory_path_size_maximum = 0;
    GitResult result = GitResult::Ok;
    GitTreeNode *root = git_list_append(&nodes, scratch);
    if (root == nullptr) {
        result = GitResult::LimitExceeded;
    } else {
        root->id = tree_id;
        root->parent_index = INVALID_INDEX;
    }
    for (uint64_t node_index = 0; node_index < nodes.count && result == GitResult::Ok; node_index += 1) {
        if (job_control_is_cancel_requested(control)) {
            result = GitResult::Cancelled;
            break;
        }
        String content;
        result = git_object_reader_read_kind(&reader, nodes.items[node_index].id, GitObjectKind::Tree, GIT_TREE_SIZE_LIMIT,
                                             scratch, &content);
        if (result != GitResult::Ok) break;
        uint64_t directory_path_size = nodes.items[node_index].path_size;
        nodes.items[node_index].content = content;
        nodes.items[node_index].next_child_index = (uint32_t)nodes.count;
        directory_path_size_maximum = maximum(directory_path_size_maximum, directory_path_size);

        GitTreeScan scan;
        git_tree_scan_create(&scan, content, object_id_size);
        GitTreeEntry entry;
        GitTreeStep step = git_tree_scan_next(&scan, &entry);
        while (step == GitTreeStep::Entry && result == GitResult::Ok) {
            if (git_tree_entry_is_directory(&entry)) {
                // The same limit for directories keeps a tree that names itself a million times, level
                // after level, from being walked without end although it holds no file.
                GitTreeNode *child = nodes.count <= GIT_TREE_FILE_LIMIT ? git_list_append(&nodes, scratch) : nullptr;
                if (child == nullptr) {
                    result = GitResult::LimitExceeded;
                    break;
                }
                child->id = entry.id;
                child->name = entry.name;
                child->path_size = directory_path_size + entry.name.size + 1;
                child->parent_index = (uint32_t)node_index;
            } else if (listed_file_count == GIT_TREE_FILE_LIMIT) {
                result = GitResult::LimitExceeded;
                break;
            } else {
                listed_file_count += 1;
                path_total_size += directory_path_size + entry.name.size;
            }
            step = git_tree_scan_next(&scan, &entry);
        }
        if (result == GitResult::Ok && step == GitTreeStep::Corrupt) result = GitResult::Corrupt;
    }

    GitTreeFile *file_items = nullptr;
    uint8_t *path_bytes = nullptr;
    uint8_t *directory_path = nullptr;
    if (result == GitResult::Ok) {
        directory_path = arena_allocate(scratch, directory_path_size_maximum, 1);
        if (directory_path == nullptr) result = GitResult::LimitExceeded;
    }
    if (result == GitResult::Ok) {
        file_items = arena_allocate_array<GitTreeFile>(arena, listed_file_count);
        path_bytes = arena_allocate(arena, path_total_size, 1);
        if (file_items == nullptr || path_bytes == nullptr) result = GitResult::ArenaFull;
    }
    uint64_t file_index = 0;
    uint64_t path_offset = 0;
    uint32_t node_index = 0;
    while (result == GitResult::Ok) {
        GitTreeNode *node = &nodes.items[node_index];
        if (node->resume_offset == node->content.size) {
            if (node->parent_index == INVALID_INDEX) break;
            node_index = node->parent_index;
            continue;
        }
        GitTreeEntry entry;
        bool is_entry = git_tree_content_read_entry(node->content, object_id_size, &node->resume_offset, &entry);
        ASSERT(is_entry);
        if (git_tree_entry_is_directory(&entry)) {
            uint32_t child_index = node->next_child_index;
            node->next_child_index += 1;
            const GitTreeNode *child = &nodes.items[child_index];
            memcpy(directory_path + node->path_size, entry.name.data, entry.name.size);
            directory_path[child->path_size - 1] = '/';
            node_index = child_index;
            continue;
        }
        if (file_index % GIT_TREE_CANCEL_CHECK_INTERVAL == 0 && job_control_is_cancel_requested(control)) {
            result = GitResult::Cancelled;
            break;
        }
        uint8_t *file_path = path_bytes + path_offset;
        memcpy(file_path, directory_path, node->path_size);
        memcpy(file_path + node->path_size, entry.name.data, entry.name.size);
        GitTreeFile *file = &file_items[file_index];
        file->path = String{file_path, node->path_size + entry.name.size};
        file->id = entry.id;
        file->mode = entry.mode;
        file_index += 1;
        path_offset += file->path.size;
    }

    git_object_reader_note_scratch_use(&reader);
    arena_rewind(scratch, scratch_mark);
    git_object_reader_destroy(&reader);
    if (result != GitResult::Ok) {
        arena_rewind(arena, arena_mark);
        return result;
    }
    ASSERT(file_index == listed_file_count && path_offset == path_total_size);
    *files = file_items;
    *file_count = (uint32_t)listed_file_count;
    return GitResult::Ok;
}

uint32_t git_tree_files_find(const GitTreeFile *files, uint32_t file_count, String path) {
    uint32_t low = 0;
    uint32_t high = file_count;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        int32_t order = string_compare(files[middle].path, path);
        if (order == 0) return middle;
        if (order < 0) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return INVALID_INDEX;
}
