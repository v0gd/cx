#pragma once

#include <dirent.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "app/project_files.h"
#include "app_test_helpers.h"
#include "test_git_fixture.h"

// A model of ProjectFileIndex, written from app/project_files.h alone: the entries an index must
// hold for a directory tree. The tree is walked with opendir and lstat, the order of a directory
// is the one the header states, and what is ignored is asked of the git program, once per work
// tree, for every path of the tree.

constexpr uint32_t FILE_MODEL_ENTRY_LIMIT = 1u << 16;

struct FileModelEntry {
    String name;
    String path;   // relative to the project directory
    ProjectFileKind kind;
    uint32_t parent_index;
    uint32_t end_index;
    uint32_t depth;
    // The directory whose rules judge the entry: a work tree nested in the project, entry 0 for the
    // work tree the project directory lies in, INVALID_INDEX when no rules apply.
    uint32_t work_tree_index;
    // Of a directory: whose rules judge its entries, and how many work trees with rules of their
    // own lie around them.
    uint32_t rules_index;
    uint32_t rules_depth;
    bool has_git_entry;
    bool is_ignored;
    bool is_listed;
};

struct FileModel {
    FileModelEntry *entries;
    uint32_t entry_count;
};

static inline uint8_t file_model_fold(uint8_t byte) {
    return byte >= 'A' && byte <= 'Z' ? (uint8_t)(byte - 'A' + 'a') : byte;
}

// Directories first, then names ignoring ASCII case, then names by bytes.
static inline bool file_model_is_before(const FileModelEntry *a, const FileModelEntry *b) {
    bool a_is_directory = a->kind == ProjectFileKind::Directory;
    bool b_is_directory = b->kind == ProjectFileKind::Directory;
    if (a_is_directory != b_is_directory) return a_is_directory;
    uint64_t offset = 0;
    while (offset < a->name.size && offset < b->name.size &&
           file_model_fold(a->name.data[offset]) == file_model_fold(b->name.data[offset])) {
        offset += 1;
    }
    if (offset == a->name.size || offset == b->name.size) {
        if (a->name.size != b->name.size) return a->name.size < b->name.size;
        return string_compare(a->name, b->name) < 0;
    }
    return file_model_fold(a->name.data[offset]) < file_model_fold(b->name.data[offset]);
}

static inline String file_model_absolute_path(String root, String relative_path, Arena *arena) {
    return relative_path.size > 0 ? path_join(root, relative_path, arena) : string_copy(root, arena);
}

static inline void file_model_walk(FileModel *model, String root, uint32_t directory_index, Arena *arena) {
    String directory_path = file_model_absolute_path(root, model->entries[directory_index].path, arena);
    DIR *directory = opendir(string_to_c_string(directory_path, arena));
    if (directory == nullptr) return;
    uint32_t child_capacity = 0;
    for (const struct dirent *item = readdir(directory); item != nullptr; item = readdir(directory)) child_capacity += 1;
    rewinddir(directory);
    FileModelEntry *children = arena_allocate_array<FileModelEntry>(arena, child_capacity + 1);
    uint32_t child_count = 0;
    for (const struct dirent *item = readdir(directory); item != nullptr; item = readdir(directory)) {
        String name = string_copy(string_from_c_string(item->d_name), arena);
        if (string_equals(name, string_literal(".")) || string_equals(name, string_literal(".."))) continue;
        struct stat status;
        if (lstat(string_to_c_string(path_join(directory_path, name, arena), arena), &status) != 0) continue;
        // The entry the system opens for the name ".git" is the git directory, however it is
        // spelled: on a volume that ignores case that is ".GIT" as well.
        struct stat git_status;
        bool is_git_entry = string_equals(name, string_literal(".git"));
        if (!is_git_entry && string_equals_ignoring_ascii_case(name, string_literal(".git")) &&
            lstat(string_to_c_string(path_join(directory_path, string_literal(".git"), arena), arena), &git_status) == 0) {
            is_git_entry = git_status.st_ino == status.st_ino && git_status.st_dev == status.st_dev;
        }
        if (is_git_entry) {
            model->entries[directory_index].has_git_entry = true;
            continue;
        }
        if (child_count == child_capacity) break;
        FileModelEntry child = {};
        child.name = name;
        child.kind = ProjectFileKind::File;
        if (S_ISDIR(status.st_mode)) child.kind = ProjectFileKind::Directory;
        if (S_ISLNK(status.st_mode)) child.kind = ProjectFileKind::SymbolicLink;
        uint32_t position = child_count;
        while (position > 0 && file_model_is_before(&child, &children[position - 1])) {
            children[position] = children[position - 1];
            position -= 1;
        }
        children[position] = child;
        child_count += 1;
    }
    closedir(directory);
    for (uint32_t index = 0; index < child_count; index += 1) {
        ASSERT(model->entry_count < FILE_MODEL_ENTRY_LIMIT);
        uint32_t child_index = model->entry_count;
        model->entry_count += 1;
        FileModelEntry *child = &model->entries[child_index];
        const FileModelEntry *parent = &model->entries[directory_index];
        *child = children[index];
        child->path = parent->path.size > 0 ? path_join(parent->path, child->name, arena) : child->name;
        child->parent_index = directory_index;
        child->depth = parent->depth + 1;
        if (child->kind == ProjectFileKind::Directory) file_model_walk(model, root, child_index, arena);
        model->entries[child_index].end_index = model->entry_count;
    }
}

// The work tree `directory_path` is the top of, as the git program sees it; false when it is none.
static inline bool file_model_is_work_tree(String directory_path, Arena *arena, String *top_path) {
    String output = {};
    int32_t status =
        test_git_command_run(arena, directory_path, string_literal("git rev-parse --show-toplevel"), 4096, &output);
    while (output.size > 0 && output.data[output.size - 1] == '\n') output.size -= 1;
    char resolved[PATH_MAX];
    if (status != 0 || realpath(string_to_c_string(directory_path, arena), resolved) == nullptr) return false;
    *top_path = output;
    return string_equals(output, string_from_c_string(resolved));
}

// The path in the spelling the git program gives the names it reads from a directory of this
// system (core.precomposeunicode): composed. Only the one decomposed letter the trees of these
// tests use is known here.
static inline String file_model_git_spelling(String path, Arena *arena) {
    StringBuilder spelling = string_builder_create(path.size + 1, arena);
    for (uint64_t offset = 0; offset < path.size; offset += 1) {
        if (offset + 2 < path.size && path.data[offset] == 'e' && path.data[offset + 1] == 0xCC &&
            path.data[offset + 2] == 0x81) {
            string_builder_append(&spelling, string_literal("\xC3\xA9"));
            offset += 2;
        } else {
            string_builder_append_byte(&spelling, path.data[offset]);
        }
    }
    return string_builder_string(&spelling);
}

// Asks the git program about every entry that is judged by the rules of `work_tree_index`.
// `prefix` is the path of that directory relative to the top of its work tree.
static inline void file_model_ask_git(FileModel *model, String work_tree_path, String prefix, uint32_t work_tree_index,
                                      String list_path, Arena *arena) {
    String base_path = model->entries[work_tree_index].path;
    StringBuilder paths = string_builder_create(8ull << 20, arena);
    uint32_t asked_count = 0;
    for (uint32_t index = 1; index < model->entry_count; index += 1) {
        const FileModelEntry *entry = &model->entries[index];
        if (entry->work_tree_index != work_tree_index) continue;
        if (prefix.size > 0) {
            string_builder_append(&paths, prefix);
            string_builder_append_byte(&paths, '/');
        }
        String asked = string_slice(entry->path, base_path.size > 0 ? base_path.size + 1 : 0, entry->path.size);
        string_builder_append(&paths, file_model_git_spelling(asked, arena));
        string_builder_append_byte(&paths, 0);
        asked_count += 1;
    }
    CHECK(!paths.is_truncated);
    if (asked_count == 0) return;
    CHECK(test_file_write(list_path, string_builder_string(&paths)));
    StringBuilder command = string_builder_create(4096, arena);
    string_builder_append(&command, string_literal("git check-ignore -z --stdin --no-index < '"));
    string_builder_append(&command, list_path);
    string_builder_append(&command, string_literal("'"));
    String output = {};
    int32_t status = test_git_command_run(arena, work_tree_path, string_builder_string(&command), 8ull << 20, &output);
    CHECK(status == 0 || status == 1);
    // The answers come in the order of the questions.
    uint64_t offset = 0;
    uint64_t skipped_size = (prefix.size > 0 ? prefix.size + 1 : 0);
    for (uint32_t index = 1; index < model->entry_count && offset < output.size; index += 1) {
        FileModelEntry *entry = &model->entries[index];
        if (entry->work_tree_index != work_tree_index) continue;
        uint64_t end_offset = string_find_byte(output, 0, offset);
        String answer = string_slice(output, offset + skipped_size, end_offset);
        String asked = string_slice(entry->path, base_path.size > 0 ? base_path.size + 1 : 0, entry->path.size);
        if (!string_equals(answer, file_model_git_spelling(asked, arena))) continue;
        entry->is_ignored = true;
        offset = end_offset + 1;
    }
    CHECK(offset >= output.size);
}

static inline bool file_model_is_requested(String path, const String *requested, uint32_t requested_count) {
    for (uint32_t index = 0; index < requested_count; index += 1) {
        if (string_equals(requested[index], path)) return true;
    }
    return false;
}

// The model of the tree below `root`. `list_path` names a file the model may write.
static inline FileModel file_model_create(String root, const String *requested, uint32_t requested_count, String list_path,
                                          Arena *arena) {
    FileModel model = {};
    model.entries = arena_allocate_array<FileModelEntry>(arena, FILE_MODEL_ENTRY_LIMIT);
    model.entry_count = 1;
    model.entries[0].kind = ProjectFileKind::Directory;
    model.entries[0].parent_index = INVALID_INDEX;
    model.entries[0].work_tree_index = INVALID_INDEX;
    model.entries[0].rules_index = INVALID_INDEX;
    file_model_walk(&model, root, 0, arena);
    model.entries[0].end_index = model.entry_count;

    // The work tree around the project directory, unless the project directory is ignored in it.
    String top_path = {};
    char resolved_root[PATH_MAX];
    ASSERT(realpath(string_to_c_string(root, arena), resolved_root) != nullptr);
    String outer_prefix = {};
    int32_t top_status = test_git_command_run(arena, root, string_literal("git rev-parse --show-toplevel"), 4096, &top_path);
    while (top_path.size > 0 && top_path.data[top_path.size - 1] == '\n') top_path.size -= 1;
    bool has_outer_work_tree = top_status == 0 && top_path.size > 0;
    if (has_outer_work_tree) {
        outer_prefix = string_copy(path_relative_to(top_path, string_from_c_string(resolved_root)), arena);
        if (outer_prefix.size > 0) {
            StringBuilder command = string_builder_create(8192, arena);
            string_builder_append(&command, string_literal("git check-ignore -q --no-index '"));
            string_builder_append(&command, outer_prefix);
            string_builder_append(&command, string_literal("'"));
            has_outer_work_tree = test_git_command_run(arena, top_path, string_builder_string(&command), 0, nullptr) != 0;
        }
    }
    if (has_outer_work_tree) {
        model.entries[0].rules_index = 0;
        model.entries[0].rules_depth = 1;
    }

    // Whose rules judge an entry: those of the nearest directory above it that is a work tree with
    // its own rules, which a work tree has down to PROJECT_FILE_WORK_TREE_DEPTH_LIMIT. The work
    // tree itself is judged from outside.
    for (uint32_t index = 1; index < model.entry_count; index += 1) {
        FileModelEntry *entry = &model.entries[index];
        const FileModelEntry *parent = &model.entries[entry->parent_index];
        entry->work_tree_index = parent->rules_index;
        entry->rules_index = parent->rules_index;
        entry->rules_depth = parent->rules_depth;
        String nested_top = {};
        if (entry->has_git_entry && entry->rules_depth < PROJECT_FILE_WORK_TREE_DEPTH_LIMIT &&
            file_model_is_work_tree(file_model_absolute_path(root, entry->path, arena), arena, &nested_top)) {
            entry->rules_index = index;
            entry->rules_depth += 1;
        }
    }
    for (uint32_t index = 0; index < model.entry_count; index += 1) {
        const FileModelEntry *entry = &model.entries[index];
        if (entry->rules_index != index) continue;
        String work_tree_path = index == 0 ? top_path : file_model_absolute_path(root, entry->path, arena);
        file_model_ask_git(&model, work_tree_path, index == 0 ? outer_prefix : String{}, index, list_path, arena);
    }

    // Everything below an ignored directory is ignored, and is in the index only when the
    // directory is requested.
    uint32_t kept_count = 0;
    uint32_t *kept_indices = arena_allocate_array<uint32_t>(arena, model.entry_count);
    for (uint32_t index = 0; index < model.entry_count;) {
        FileModelEntry entry = model.entries[index];
        uint32_t next_index = index + 1;
        if (index > 0 && model.entries[kept_indices[entry.parent_index]].is_ignored) entry.is_ignored = true;
        if (entry.kind == ProjectFileKind::Directory) {
            entry.is_listed = !entry.is_ignored || file_model_is_requested(entry.path, requested, requested_count);
            if (!entry.is_listed) next_index = entry.end_index;
        }
        kept_indices[index] = kept_count;
        if (index > 0) entry.parent_index = kept_indices[entry.parent_index];
        model.entries[kept_count] = entry;
        kept_count += 1;
        index = next_index;
    }
    model.entry_count = kept_count;
    for (uint32_t index = model.entry_count; index > 0; index -= 1) {
        FileModelEntry *entry = &model.entries[index - 1];
        entry->end_index = index;
        while (entry->end_index < model.entry_count && model.entries[entry->end_index].depth > entry->depth)
            entry->end_index = model.entries[entry->end_index].end_index;
    }
    return model;
}

static inline bool file_model_equals_index(const FileModel *model, const ProjectFileIndex *index) {
    if (index->entry_count != model->entry_count) {
        fprintf(stderr, "the index has %u entries, the model %u\n", index->entry_count, model->entry_count);
    }
    uint32_t directory_count = 0;
    uint8_t path[PROJECT_FILE_PATH_SIZE_LIMIT];
    for (uint32_t entry_index = 0; entry_index < model->entry_count && entry_index < index->entry_count; entry_index += 1) {
        const FileModelEntry *expected = &model->entries[entry_index];
        const ProjectFileEntry *entry = &index->entries[entry_index];
        directory_count += expected->kind == ProjectFileKind::Directory ? 1 : 0;
        uint64_t path_size = 0;
        bool has_path = project_file_index_path(index, entry_index, path, sizeof(path), &path_size);
        uint32_t first_child = expected->end_index > entry_index + 1 ? entry_index + 1 : INVALID_INDEX;
        uint32_t next_sibling = INVALID_INDEX;
        if (entry_index > 0 && expected->end_index < model->entries[expected->parent_index].end_index)
            next_sibling = expected->end_index;
        bool is_equal = has_path && string_equals({path, path_size}, expected->path) &&
                        string_equals(project_file_index_name(index, entry_index), expected->name) &&
                        entry->kind == expected->kind && entry->depth == expected->depth &&
                        entry->parent_index == expected->parent_index && entry->end_index == expected->end_index &&
                        entry->is_ignored == expected->is_ignored && entry->is_listed == expected->is_listed &&
                        !entry->is_truncated && !entry->is_unreadable &&
                        project_file_index_find(index, expected->path) == entry_index &&
                        project_file_index_first_child(index, entry_index) == first_child &&
                        project_file_index_next_sibling(index, entry_index) == next_sibling;
        if (!is_equal) {
            fprintf(stderr,
                    "entry %u differs:\n  index '%.*s' kind %u depth %u parent %u end %u ignored %u listed %u truncated %u "
                    "unreadable %u\n  model '%.*s' kind %u depth %u parent %u end %u ignored %u listed %u\n",
                    entry_index, (int)path_size, (const char *)path, (uint32_t)entry->kind, entry->depth,
                    entry->parent_index, entry->end_index, entry->is_ignored, entry->is_listed, entry->is_truncated,
                    entry->is_unreadable, (int)expected->path.size, (const char *)expected->path.data,
                    (uint32_t)expected->kind, expected->depth, expected->parent_index, expected->end_index,
                    expected->is_ignored, expected->is_listed);
            return false;
        }
    }
    return index->entry_count == model->entry_count && index->directory_count == directory_count && index->is_complete &&
           !index->is_truncated;
}

// Two indexes hold the same entries, whatever their generations and how they were built.
static inline bool file_index_equals_index(const ProjectFileIndex *a, const ProjectFileIndex *b) {
    return a->entry_count == b->entry_count && a->names_size == b->names_size && a->directory_count == b->directory_count &&
           a->is_complete == b->is_complete && a->is_truncated == b->is_truncated &&
           a->has_ignore_rules == b->has_ignore_rules && a->is_ignore_truncated == b->is_ignore_truncated &&
           memcmp((const void *)a->entries, (const void *)b->entries, a->entry_count * sizeof(ProjectFileEntry)) == 0 &&
           memcmp(a->names, b->names, a->names_size) == 0;
}
