#include "app/project_files.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

#include "base/string.h"
#include "git/git_ignore.h"
#include "git/git_repository.h"

ProjectFileLimits project_file_limits_default() {
    ProjectFileLimits limits = {};
    limits.entry_limit = PROJECT_FILE_ENTRY_LIMIT;
    limits.names_size_limit = PROJECT_FILE_NAMES_SIZE_LIMIT;
    limits.directory_entry_limit = PROJECT_FILE_DIRECTORY_ENTRY_LIMIT;
    limits.depth_limit = PROJECT_FILE_DEPTH_LIMIT;
    limits.build_nanoseconds_limit = PROJECT_FILE_BUILD_NANOSECONDS_LIMIT;
    return limits;
}

String project_file_index_name(const ProjectFileIndex *index, uint32_t entry_index) {
    const ProjectFileEntry *entry = &index->entries[entry_index];
    return {index->names + entry->name_offset, entry->name_size};
}

uint32_t project_file_index_first_child(const ProjectFileIndex *index, uint32_t entry_index) {
    return index->entries[entry_index].end_index > entry_index + 1 ? entry_index + 1 : INVALID_INDEX;
}

uint32_t project_file_index_next_sibling(const ProjectFileIndex *index, uint32_t entry_index) {
    const ProjectFileEntry *entry = &index->entries[entry_index];
    if (entry->parent_index == INVALID_INDEX) return INVALID_INDEX;
    return entry->end_index < index->entries[entry->parent_index].end_index ? entry->end_index : INVALID_INDEX;
}

bool project_file_index_path(const ProjectFileIndex *index, uint32_t entry_index, uint8_t *path, uint64_t path_capacity,
                             uint64_t *path_size) {
    uint64_t size = 0;
    for (uint32_t at = entry_index; at != PROJECT_FILE_ROOT_INDEX; at = index->entries[at].parent_index) {
        size += index->entries[at].name_size + (size > 0 ? 1u : 0u);
    }
    *path_size = 0;
    if (size > path_capacity) return false;
    uint64_t offset = size;
    for (uint32_t at = entry_index; at != PROJECT_FILE_ROOT_INDEX; at = index->entries[at].parent_index) {
        if (offset < size) {
            offset -= 1;
            path[offset] = '/';
        }
        String name = project_file_index_name(index, at);
        offset -= name.size;
        memcpy(path + offset, name.data, name.size);
    }
    *path_size = size;
    return true;
}

// The order of the entries of one directory.
static int32_t entry_order_compare(bool a_is_directory, String a, bool b_is_directory, String b) {
    if (a_is_directory != b_is_directory) return a_is_directory ? -1 : 1;
    uint64_t common_size = minimum(a.size, b.size);
    for (uint64_t offset = 0; offset < common_size; offset += 1) {
        uint8_t a_byte = ascii_to_lower(a.data[offset]);
        uint8_t b_byte = ascii_to_lower(b.data[offset]);
        if (a_byte != b_byte) return a_byte < b_byte ? -1 : 1;
    }
    if (a.size != b.size) return a.size < b.size ? -1 : 1;
    return string_compare(a, b);
}

static uint32_t index_find_child(const ProjectFileIndex *index, uint32_t directory_index, String name, bool is_directory) {
    uint32_t low = directory_index + 1;
    uint32_t high = index->entries[directory_index].end_index;
    while (low < high) {
        uint32_t child = low + (high - low) / 2;
        while (index->entries[child].parent_index != directory_index) child = index->entries[child].parent_index;
        const ProjectFileEntry *entry = &index->entries[child];
        int32_t order = entry_order_compare(is_directory, name, entry->kind == ProjectFileKind::Directory,
                                            project_file_index_name(index, child));
        if (order == 0) return child;
        if (order < 0) {
            high = child;
        } else {
            low = entry->end_index;
        }
    }
    return INVALID_INDEX;
}

uint32_t project_file_index_find(const ProjectFileIndex *index, String relative_path) {
    if (index->entry_count == 0) return INVALID_INDEX;
    uint32_t entry_index = PROJECT_FILE_ROOT_INDEX;
    uint64_t offset = 0;
    while (offset < relative_path.size || offset > 0) {
        uint64_t end_offset = string_find_byte(relative_path, '/', offset);
        if (end_offset == INVALID_OFFSET) end_offset = relative_path.size;
        String name = string_slice(relative_path, offset, end_offset);
        uint32_t child = index_find_child(index, entry_index, name, true);
        if (child == INVALID_INDEX && end_offset == relative_path.size)
            child = index_find_child(index, entry_index, name, false);
        if (child == INVALID_INDEX) return INVALID_INDEX;
        entry_index = child;
        if (end_offset == relative_path.size) break;
        offset = end_offset + 1;
    }
    return entry_index;
}

void project_file_index_destroy(ProjectFileIndex *index) {
    if (index->arena.memory != nullptr) arena_destroy(&index->arena);
    *index = {};
}

// One entry of a directory that was read and whose entries are being added to the index.
struct ListedEntry {
    uint64_t file_id;
    uint32_t name_offset;      // in IndexBuilder.listed_names
    uint32_t previous_index;   // of the same directory in the previous index; INVALID_INDEX without
    uint16_t name_size;
    ProjectFileKind kind;
    bool is_ignored;
};

// A directory whose entries are being added.
struct WalkFrame {
    uint32_t entry_index;
    bool is_reused;            // its entries come from the previous index instead of `listed`
    bool has_entered_ignore;
    bool has_work_tree;        // it is a work tree nested in the project, whose rules are in force below it
    uint64_t scratch_used_size;
    uint32_t previous_child;   // reused: the next entry to take, and where they end
    uint32_t previous_end;
    uint64_t listed_position;
    uint64_t listed_end;
    uint64_t listed_first;         // what `listed` and `listed_names` held before this directory
    uint64_t listed_names_first;
    uint32_t parent_path_size;     // IndexBuilder.path_size without this directory
};

struct IgnoreContext {
    GitRepository repository;
    GitIgnore ignore;
};

struct IndexBuilder {
    const ProjectFileIndexRequest *request;
    const ProjectFileIndex *previous;   // null when nothing is taken over
    Arena *scratch;
    JobControl *control;
    ProjectFileLimits limits;

    Array<ProjectFileEntry> entries;
    Array<uint64_t> file_ids;
    Array<uint8_t> names;
    Array<ProjectFileIgnoreFile> ignore_files;
    uint32_t directory_count;
    bool is_incomplete;
    bool is_truncated;
    // Cancelled or ScratchFull once the walk must stop; Built until then.
    ProjectFileBuildResult stop_result;

    // The entries of the directories on the way down that are not added yet, as a stack, and room
    // in the index is kept for each of them: a directory is cut where it is read, never later.
    Array<ListedEntry> listed;
    Array<uint8_t> listed_names;
    Array<ListedEntry> sort_buffer;
    uint64_t pending_entry_count;
    uint64_t pending_names_size;

    // Directories of the previous index that are not taken over as they are, ascending: those that
    // every build looks at again, and those the request names.
    Array<uint32_t> attention;
    Array<uint32_t> named_attention;
    Array<uint32_t> subtree_attention;

    WalkFrame frames[PROJECT_FILE_DEPTH_LIMIT + 1];
    uint32_t frame_count;
    // The absolute path of the directory that is being walked, zero-terminated.
    uint8_t path[PATH_MAX];
    uint32_t path_size;
    uint32_t project_path_size;

    uint64_t start_nanoseconds;
    uint64_t listed_directory_count;

    // The rules of the work trees on the way down: the one the project directory lies in, when
    // there is one, and those nested inside it.
    IgnoreContext *contexts[PROJECT_FILE_WORK_TREE_DEPTH_LIMIT];
    uint32_t context_count;
    bool has_ignore_rules;
    bool is_ignore_truncated;
    bool is_repository_unreadable;
    uint64_t ignore_fingerprint;
    // The volume of the project directory ignores case in names: ".GIT" is a git directory too.
    bool is_case_insensitive;
    String root_ignore_name;   // what the project directory is entered as: its name, or empty for the work tree
};

// What project_files.h says a build takes of its scratch.
static_assert(sizeof(IndexBuilder) <= 16 * 1024);
static_assert(sizeof(IgnoreContext) <= 17 * 1024);

static uint64_t fingerprint_mix(uint64_t fingerprint, uint64_t value) {
    return hash_uint64(fingerprint ^ hash_uint64(value + 0x9E3779B97F4A7C15ull));
}

// Never 0, which stands for a file that is not there.
static uint64_t fingerprint_from_status(const struct stat *status) {
    uint64_t fingerprint = fingerprint_mix(1, (uint64_t)status->st_dev);
    fingerprint = fingerprint_mix(fingerprint, (uint64_t)status->st_ino);
    fingerprint = fingerprint_mix(fingerprint, (uint64_t)status->st_size);
    fingerprint = fingerprint_mix(fingerprint, (uint64_t)status->st_mtimespec.tv_sec);
    fingerprint = fingerprint_mix(fingerprint, (uint64_t)status->st_mtimespec.tv_nsec);
    fingerprint = fingerprint_mix(fingerprint, (uint64_t)status->st_mode);
    return fingerprint | 1;
}

static uint64_t fingerprint_from_path(String path, bool should_follow_link, Arena *scratch) {
    uint64_t used_size = scratch->used_size;
    const char *c_string = path.size > 0 && path.size < PATH_MAX ? string_to_c_string(path, scratch) : nullptr;
    struct stat status;
    uint64_t fingerprint = 0;
    if (c_string != nullptr && (should_follow_link ? stat(c_string, &status) : lstat(c_string, &status)) == 0) {
        fingerprint = fingerprint_from_status(&status);
    }
    arena_rewind(scratch, used_size);
    return fingerprint;
}

// Never 0, and none that fingerprint_from_status makes: a work tree whose repository cannot be opened.
constexpr uint64_t UNREADABLE_REPOSITORY_FINGERPRINT = 2;

static bool builder_is_git_name(const IndexBuilder *builder, String name) {
    String git_name = string_literal(".git");
    return builder->is_case_insensitive ? string_equals_ignoring_ascii_case(name, git_name) : string_equals(name, git_name);
}

static IgnoreContext *builder_context(const IndexBuilder *builder) {
    return builder->contexts[builder->context_count - 1];
}

// The spelling the ignore rules are asked with; in `scratch` when it differs from `name`.
static String builder_git_name(IndexBuilder *builder, String name) {
    String git_name = name;
    if (!git_path_precompose(&builder_context(builder)->repository, name, builder->scratch, &git_name)) return name;
    return git_name;
}

// Opens the repository of the work tree `path` lies in, which must be `path` itself with
// `is_work_tree`, and makes its rules the ones in force. `fingerprint` tells what the rules that
// do not come from a .gitignore are made of. It is taken before the files are read, like every
// fingerprint here: a file that changes in between is then read again by the next build, never missed.
static bool builder_push_context(IndexBuilder *builder, String path, bool is_work_tree, uint64_t *fingerprint) {
    Arena *scratch = builder->scratch;
    if (builder->context_count == PROJECT_FILE_WORK_TREE_DEPTH_LIMIT) return false;
    uint64_t used_size = scratch->used_size;
    IgnoreContext *context = arena_allocate_array<IgnoreContext>(scratch, 1);
    if (context == nullptr) {
        builder->stop_result = ProjectFileBuildResult::ScratchFull;
        return false;
    }
    GitRepository *repository = &context->repository;
    bool is_open = git_repository_open(repository, path) == GitResult::Ok;
    is_open = is_open && (is_work_tree ? string_equals(repository->work_tree_path, path)
                                       : path_is_inside(repository->work_tree_path, path));
    if (!is_open) {
        git_repository_close(repository);
        arena_rewind(scratch, used_size);
        return false;
    }
    uint64_t value = fingerprint_mix(2, hash_bytes(repository->work_tree_path.data, repository->work_tree_path.size));
    value = fingerprint_mix(value, repository->is_case_insensitive ? 1 : 0);
    value = fingerprint_mix(value, repository->is_precomposing_unicode ? 1 : 0);
    value = fingerprint_mix(value, fingerprint_from_path(repository->info_exclude_path, true, scratch));
    value = fingerprint_mix(value, hash_bytes(repository->global_excludes_path.data, repository->global_excludes_path.size));
    value = fingerprint_mix(value, fingerprint_from_path(repository->global_excludes_path, true, scratch));
    *fingerprint = value;
    git_ignore_create(&context->ignore, repository->work_tree_path, repository->info_exclude_path,
                      repository->global_excludes_path, repository->is_case_insensitive);
    builder->contexts[builder->context_count] = context;
    builder->context_count += 1;
    return true;
}

static void builder_pop_context(IndexBuilder *builder) {
    IgnoreContext *context = builder_context(builder);
    builder->is_ignore_truncated = builder->is_ignore_truncated || context->ignore.is_truncated;
    git_ignore_destroy(&context->ignore);
    git_repository_close(&context->repository);
    builder->context_count -= 1;
}

// Opens the repository the project directory lies in and enters the directories above the project
// directory. Leaves has_ignore_rules false when there is no work tree or the project directory is
// itself ignored.
static void builder_begin_ignore(IndexBuilder *builder) {
    Arena *scratch = builder->scratch;
    String project_path = builder->request->project_path;
    String work_tree_path = {};
    uint64_t used_size = scratch->used_size;
    bool is_inside_work_tree = git_work_tree_find(project_path, scratch, &work_tree_path) == GitResult::Ok;
    arena_rewind(scratch, used_size);
    uint64_t fingerprint = 0;
    if (!is_inside_work_tree) return;
    if (!builder_push_context(builder, project_path, false, &fingerprint)) {
        builder->is_repository_unreadable = builder->stop_result == ProjectFileBuildResult::Built;
        if (builder->is_repository_unreadable) builder->ignore_fingerprint = UNREADABLE_REPOSITORY_FINGERPRINT;
        return;
    }
    const GitRepository *repository = &builder_context(builder)->repository;
    GitIgnore *ignore = &builder_context(builder)->ignore;
    String below = path_relative_to(repository->work_tree_path, project_path);
    bool is_project_ignored = false;
    uint64_t offset = 0;
    String entered_name = {};
    uint64_t parent_end_offset = repository->work_tree_path.size;
    while (!is_project_ignored && offset < below.size) {
        String parent_path = string_slice(project_path, 0, parent_end_offset);
        uint64_t name_used_size = scratch->used_size;
        fingerprint =
            fingerprint_mix(fingerprint, fingerprint_from_path(path_join(parent_path, string_literal(".gitignore"), scratch),
                                                               false, scratch));
        arena_rewind(scratch, name_used_size);
        git_ignore_enter_directory(ignore, entered_name);
        uint64_t end_offset = string_find_byte(below, '/', offset);
        if (end_offset == INVALID_OFFSET) end_offset = below.size;
        // The last name stays in scratch for the walk, which enters the project directory with it.
        entered_name = builder_git_name(builder, string_slice(below, offset, end_offset));
        is_project_ignored = git_ignore_is_ignored(ignore, entered_name, true);
        parent_end_offset = repository->work_tree_path.size + 1 + end_offset;
        offset = end_offset + 1;
    }
    if (is_project_ignored) {
        builder_pop_context(builder);
        builder->is_ignore_truncated = false;
        return;
    }
    builder->root_ignore_name = entered_name;
    builder->has_ignore_rules = true;
    builder->ignore_fingerprint = fingerprint | 1;
}

static bool sorted_contains(const Array<uint32_t> *values, uint32_t first, uint32_t end) {
    uint64_t low = 0;
    uint64_t high = values->count;
    while (low < high) {
        uint64_t middle = low + (high - low) / 2;
        if (values->items[middle] < first) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return low < values->count && values->items[low] < end;
}

static void sorted_insert(Array<uint32_t> *values, uint32_t value) {
    uint64_t position = values->count;
    while (position > 0 && values->items[position - 1] > value) position -= 1;
    uint32_t *item = array_insert(values, position);
    if (item != nullptr) *item = value;
}

static bool builder_is_requested(const IndexBuilder *builder, String relative_path) {
    for (uint32_t index = 0; index < builder->request->requested_directory_count; index += 1) {
        if (string_equals(builder->request->requested_directories[index], relative_path)) return true;
    }
    return false;
}

// Whether anything in entries [first, end) of the previous index must be looked at.
static bool builder_needs_attention(const IndexBuilder *builder, uint32_t first, uint32_t end) {
    return sorted_contains(&builder->attention, first, end) || sorted_contains(&builder->named_attention, first, end) ||
           sorted_contains(&builder->subtree_attention, first, end);
}

// Translates a change into the directory of the previous index that is listed again for it: the
// directory itself, the nearest one above it that the index has, or the one that holds the
// ".git" it happened in. A change inside an ignored directory that is not listed changes nothing
// that the index shows.
static void builder_note_change(IndexBuilder *builder, const ProjectFileChange *change) {
    const ProjectFileIndex *previous = builder->previous;
    uint32_t entry_index = PROJECT_FILE_ROOT_INDEX;
    bool is_exact = true;
    uint64_t offset = 0;
    while (offset < change->directory.size) {
        uint64_t end_offset = string_find_byte(change->directory, '/', offset);
        if (end_offset == INVALID_OFFSET) end_offset = change->directory.size;
        String name = string_slice(change->directory, offset, end_offset);
        const ProjectFileEntry *entry = &previous->entries[entry_index];
        if (!entry->is_listed && entry->is_ignored) return;
        if (builder_is_git_name(builder, name)) {
            // Whatever happened inside a git directory can at most change the rules of its work tree.
            sorted_insert(&builder->named_attention, entry_index);
            return;
        }
        uint32_t child = index_find_child(previous, entry_index, name, true);
        if (child == INVALID_INDEX) {
            is_exact = false;
            break;
        }
        entry_index = child;
        offset = end_offset + 1;
    }
    const ProjectFileEntry *entry = &previous->entries[entry_index];
    if (is_exact && !entry->is_listed && entry->is_ignored) return;
    sorted_insert(change->is_subtree_changed ? &builder->subtree_attention : &builder->named_attention, entry_index);
}

static void builder_collect_attention(IndexBuilder *builder) {
    const ProjectFileIndex *previous = builder->previous;
    const ProjectFileIndexRequest *request = builder->request;
    uint8_t path[PROJECT_FILE_PATH_SIZE_LIMIT];
    for (uint32_t entry_index = 0; entry_index < previous->entry_count; entry_index += 1) {
        const ProjectFileEntry *entry = &previous->entries[entry_index];
        if (entry->kind != ProjectFileKind::Directory) continue;
        bool needs_attention = entry->is_listed ? entry->is_truncated : !entry->is_ignored;
        if (entry->is_listed && entry->is_ignored) {
            uint64_t path_size = 0;
            needs_attention = needs_attention ||
                              !project_file_index_path(previous, entry_index, path, sizeof(path), &path_size) ||
                              !builder_is_requested(builder, {path, path_size});
        }
        if (needs_attention) *array_append(&builder->attention) = entry_index;
    }
    for (uint32_t index = 0; index < request->requested_directory_count; index += 1) {
        uint32_t entry_index = project_file_index_find(previous, request->requested_directories[index]);
        if (entry_index == INVALID_INDEX) continue;
        const ProjectFileEntry *entry = &previous->entries[entry_index];
        if (entry->kind == ProjectFileKind::Directory && !entry->is_listed)
            sorted_insert(&builder->named_attention, entry_index);
    }
    for (uint32_t index = 0; index < request->change_count; index += 1)
        builder_note_change(builder, &request->changes[index]);
}

static String listed_name(const IndexBuilder *builder, const ListedEntry *entry) {
    return {builder->listed_names.items + entry->name_offset, entry->name_size};
}

// Merge sort from the bottom up: O(n log n) comparisons whatever the order on disk.
static void builder_sort_listed(IndexBuilder *builder, uint64_t first, uint64_t count) {
    ListedEntry *source = builder->listed.items + first;
    ListedEntry *target = builder->sort_buffer.items;
    for (uint64_t width = 1; width < count; width *= 2) {
        for (uint64_t start = 0; start < count; start += 2 * width) {
            uint64_t middle = minimum(start + width, count);
            uint64_t end = minimum(start + 2 * width, count);
            uint64_t left = start;
            uint64_t right = middle;
            for (uint64_t position = start; position < end; position += 1) {
                bool takes_left = right == end;
                if (!takes_left && left < middle) {
                    takes_left = entry_order_compare(source[left].kind == ProjectFileKind::Directory,
                                                     listed_name(builder, &source[left]),
                                                     source[right].kind == ProjectFileKind::Directory,
                                                     listed_name(builder, &source[right])) <= 0;
                }
                target[position] = takes_left ? source[left++] : source[right++];
            }
        }
        ListedEntry *swapped = source;
        source = target;
        target = swapped;
    }
    if (source != builder->listed.items + first) memcpy(builder->listed.items + first, source, count * sizeof(ListedEntry));
}

static uint64_t builder_entry_room(const IndexBuilder *builder) {
    return builder->limits.entry_limit - builder->entries.count - builder->pending_entry_count;
}

static uint64_t builder_names_room(const IndexBuilder *builder) {
    return builder->limits.names_size_limit - builder->names.count - builder->pending_names_size;
}

enum struct ListResult : uint8_t {
    Listed,
    Unreadable,
    Cancelled,
};

// Reads the directory behind `descriptor`, which it closes, onto the stack of listed entries;
// with `keeps_nothing` it only finds out whether there is an entry to keep. `has_git_entry` tells
// that it holds a ".git", which is never listed.
static ListResult builder_read_directory(IndexBuilder *builder, int32_t descriptor, bool keeps_nothing, bool *is_truncated,
                                         bool *has_git_entry) {
    *is_truncated = false;
    *has_git_entry = false;
    DIR *directory = fdopendir(descriptor);
    if (directory == nullptr) {
        close(descriptor);
        return ListResult::Unreadable;
    }
    uint64_t listed_first = builder->listed.count;
    uint64_t listed_names_first = builder->listed_names.count;
    ListResult result = ListResult::Listed;
    uint64_t read_count = 0;
    for (;;) {
        errno = 0;
        const struct dirent *entry = readdir(directory);
        if (entry == nullptr) {
            if (errno != 0) result = ListResult::Unreadable;
            break;
        }
        read_count += 1;
        if (read_count % 1024 == 0 && job_control_is_cancel_requested(builder->control)) {
            result = ListResult::Cancelled;
            break;
        }
        String name = {(const uint8_t *)entry->d_name, entry->d_namlen};
        bool is_git_name = builder_is_git_name(builder, name);
        *has_git_entry = *has_git_entry || is_git_name;
        if (is_git_name || string_equals(name, string_literal(".")) || string_equals(name, string_literal(".."))) continue;
        if (keeps_nothing || builder->listed.count - listed_first == builder->limits.directory_entry_limit ||
            builder_entry_room(builder) == 0 || builder_names_room(builder) < name.size) {
            *is_truncated = true;
            break;
        }
        uint8_t type = entry->d_type;
        if (type == DT_UNKNOWN) {
            struct stat status;
            if (fstatat(descriptor, entry->d_name, &status, AT_SYMLINK_NOFOLLOW) == 0) {
                type = S_ISDIR(status.st_mode) ? DT_DIR : (S_ISLNK(status.st_mode) ? DT_LNK : DT_REG);
            }
        }
        ListedEntry *listed = array_append(&builder->listed);
        uint8_t *name_bytes = array_append(&builder->listed_names, name.size);
        ASSERT(listed != nullptr && name_bytes != nullptr);
        memcpy(name_bytes, name.data, name.size);
        listed->name_offset = (uint32_t)(builder->listed_names.count - name.size);
        listed->name_size = (uint16_t)name.size;
        listed->file_id = entry->d_ino;
        listed->previous_index = INVALID_INDEX;
        listed->kind = type == DT_DIR ? ProjectFileKind::Directory
                                      : (type == DT_LNK ? ProjectFileKind::SymbolicLink : ProjectFileKind::File);
        builder->pending_entry_count += 1;
        builder->pending_names_size += name.size;
    }
    closedir(directory);
    if (result != ListResult::Listed) {
        *has_git_entry = false;
        builder->pending_entry_count -= builder->listed.count - listed_first;
        builder->pending_names_size -= builder->listed_names.count - listed_names_first;
        builder->listed.count = listed_first;
        builder->listed_names.count = listed_names_first;
        *is_truncated = false;
    }
    return result;
}

static String builder_entry_name(const IndexBuilder *builder, uint32_t entry_index) {
    const ProjectFileEntry *entry = &builder->entries.items[entry_index];
    return {builder->names.items + entry->name_offset, entry->name_size};
}

// Room for the entry was kept by whoever calls.
static uint32_t builder_append_entry(IndexBuilder *builder, uint32_t parent_index, String name, ProjectFileKind kind,
                                     uint64_t file_id, bool is_ignored) {
    uint32_t entry_index = (uint32_t)builder->entries.count;
    ProjectFileEntry *entry = array_append(&builder->entries);
    uint64_t *entry_file_id = array_append(&builder->file_ids);
    uint8_t *name_bytes = array_append(&builder->names, name.size);
    ASSERT(entry != nullptr && entry_file_id != nullptr && name_bytes != nullptr);
    *entry_file_id = file_id;
    memcpy(name_bytes, name.data, name.size);
    entry->name_offset = (uint32_t)(builder->names.count - name.size);
    entry->name_size = (uint16_t)name.size;
    entry->parent_index = parent_index;
    entry->end_index = entry_index + 1;
    entry->depth = parent_index == INVALID_INDEX ? 0 : (uint8_t)(builder->entries.items[parent_index].depth + 1);
    entry->kind = kind;
    entry->is_ignored = is_ignored;
    if (kind == ProjectFileKind::Directory) builder->directory_count += 1;
    return entry_index;
}

static void builder_copy_ignore_files(IndexBuilder *builder, uint32_t previous_first, uint32_t previous_end,
                                      uint32_t first) {
    const ProjectFileIndex *previous = builder->previous;
    uint64_t low = 0;
    uint64_t high = previous->ignore_file_count;
    while (low < high) {
        uint64_t middle = low + (high - low) / 2;
        if (previous->ignore_files[middle].entry_index < previous_first) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    for (; low < previous->ignore_file_count && previous->ignore_files[low].entry_index < previous_end; low += 1) {
        ProjectFileIgnoreFile *ignore_file = array_append(&builder->ignore_files);
        ASSERT(ignore_file != nullptr);
        ignore_file->entry_index = previous->ignore_files[low].entry_index - previous_first + first;
        ignore_file->fingerprint = previous->ignore_files[low].fingerprint;
        ignore_file->is_work_tree = previous->ignore_files[low].is_work_tree;
    }
}

static const ProjectFileIgnoreFile *builder_previous_ignore_file(const IndexBuilder *builder, uint32_t previous_index) {
    const ProjectFileIndex *previous = builder->previous;
    uint64_t low = 0;
    uint64_t high = previous->ignore_file_count;
    while (low < high) {
        uint64_t middle = low + (high - low) / 2;
        if (previous->ignore_files[middle].entry_index < previous_index) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    bool is_found = low < previous->ignore_file_count && previous->ignore_files[low].entry_index == previous_index;
    return is_found ? &previous->ignore_files[low] : nullptr;
}

// Takes over everything below the directory `previous_index` for the directory `entry_index`,
// when nothing of it needs attention and all of it fits.
static bool builder_copy_subtree(IndexBuilder *builder, uint32_t entry_index, uint32_t previous_index) {
    const ProjectFileIndex *previous = builder->previous;
    uint32_t first = previous_index + 1;
    uint32_t end = previous->entries[previous_index].end_index;
    if (builder_needs_attention(builder, first, end)) return false;
    uint32_t count = end - first;
    uint32_t names_first = count > 0 ? previous->entries[first].name_offset : 0;
    uint64_t names_size = 0;
    if (count > 0)
        names_size = (uint64_t)previous->entries[end - 1].name_offset + previous->entries[end - 1].name_size - names_first;
    if (count > builder_entry_room(builder) || names_size > builder_names_room(builder)) return false;
    builder_copy_ignore_files(builder, previous_index, end, entry_index);
    if (count == 0) return true;
    uint32_t index_shift = entry_index - previous_index;
    uint32_t names_shift = (uint32_t)builder->names.count - names_first;
    ProjectFileEntry *entries = array_append(&builder->entries, count);
    uint64_t *file_ids = array_append(&builder->file_ids, count);
    uint8_t *names = array_append(&builder->names, names_size);
    ASSERT(entries != nullptr && file_ids != nullptr && names != nullptr);
    memcpy((void *)entries, (const void *)(previous->entries + first), count * sizeof(ProjectFileEntry));
    memcpy(file_ids, previous->file_ids + first, count * sizeof(uint64_t));
    memcpy(names, previous->names + names_first, names_size);
    for (uint32_t index = 0; index < count; index += 1) {
        entries[index].name_offset += names_shift;
        entries[index].parent_index += index_shift;
        entries[index].end_index += index_shift;
        if (entries[index].kind == ProjectFileKind::Directory) builder->directory_count += 1;
    }
    return true;
}

// Marks the directories of `listed` [first, end) that the previous directory `previous_index` has
// too: both are in the same order, so one pass over each finds them. A directory that was moved
// to the name of another one is not the one the previous index has under that name, and nothing
// reports what lies below it: its file id tells.
static void builder_match_previous(IndexBuilder *builder, uint64_t first, uint64_t end, uint32_t previous_index) {
    const ProjectFileIndex *previous = builder->previous;
    uint32_t previous_child = previous_index + 1;
    uint32_t previous_end = previous->entries[previous_index].end_index;
    for (uint64_t position = first; position < end; position += 1) {
        ListedEntry *listed = &builder->listed.items[position];
        if (listed->kind != ProjectFileKind::Directory) break;
        String name = listed_name(builder, listed);
        int32_t order = 1;
        while (previous_child < previous_end) {
            const ProjectFileEntry *entry = &previous->entries[previous_child];
            order = entry_order_compare(entry->kind == ProjectFileKind::Directory,
                                        project_file_index_name(previous, previous_child), true, name);
            if (order >= 0) break;
            previous_child = entry->end_index;
        }
        if (previous_child < previous_end && order == 0 && previous->file_ids[previous_child] == listed->file_id)
            listed->previous_index = previous_child;
    }
}

// The directory `entry_index` was just added as the last entry. Decides what the index gets of
// it: nothing, a copy of what the previous index has, or a frame through which the walk adds its
// entries one by one. `previous_index` is the same directory in the previous index, when its
// surroundings did not change, or INVALID_INDEX.
static void builder_begin_directory(IndexBuilder *builder, uint32_t entry_index, uint32_t previous_index) {
    const ProjectFileIndex *previous = builder->previous;
    ProjectFileEntry *entry = &builder->entries.items[entry_index];
    String name = builder_entry_name(builder, entry_index);
    uint32_t parent_path_size = builder->path_size;
    if (entry_index != PROJECT_FILE_ROOT_INDEX) {
        if (builder->path_size + 1 + name.size >= PATH_MAX) {
            entry->is_unreadable = true;
            return;
        }
        builder->path[builder->path_size] = '/';
        memcpy(builder->path + builder->path_size + 1, name.data, name.size);
        builder->path_size += 1 + (uint32_t)name.size;
        builder->path[builder->path_size] = 0;
    }
    String relative_path = {builder->path + builder->project_path_size + 1, 0};
    if (builder->path_size > builder->project_path_size)
        relative_path.size = builder->path_size - builder->project_path_size - 1;

    bool is_pushed = false;
    bool is_wanted = !entry->is_ignored || builder_is_requested(builder, relative_path);
    bool is_at_depth_limit = entry->depth >= builder->limits.depth_limit;
    String ignore_name = entry_index == PROJECT_FILE_ROOT_INDEX ? builder->root_ignore_name : name;
    bool can_be_work_tree = entry_index != PROJECT_FILE_ROOT_INDEX && !entry->is_ignored;
    String path = {builder->path, builder->path_size};
    uint64_t fingerprint = 0;
    uint64_t rules_fingerprint = 0;
    WalkFrame *frame = &builder->frames[builder->frame_count];
    *frame = {};
    frame->entry_index = entry_index;
    frame->scratch_used_size = builder->scratch->used_size;
    frame->parent_path_size = parent_path_size;
    frame->listed_first = builder->listed.count;
    frame->listed_names_first = builder->listed_names.count;
    frame->listed_position = builder->listed.count;
    frame->listed_end = builder->listed.count;

    bool is_reusable = false;
    if (is_wanted && previous_index != INVALID_INDEX) {
        const ProjectFileEntry *previous_entry = &previous->entries[previous_index];
        is_reusable = previous_entry->is_listed && previous_entry->is_ignored == entry->is_ignored &&
                      !builder_needs_attention(builder, previous_index, previous_index + 1);
    }
    bool is_copied = is_reusable && builder_copy_subtree(builder, entry_index, previous_index);
    if (is_reusable && !is_copied) {
        // Room is kept for the entries of the directory as if it had been read. When they do not
        // all fit, the directory is read again, so that it is cut where a build from nothing cuts it.
        uint64_t child_count = 0;
        uint64_t child_names_size = 0;
        uint32_t previous_end = previous->entries[previous_index].end_index;
        for (uint32_t child = previous_index + 1; child < previous_end; child = previous->entries[child].end_index) {
            child_count += 1;
            child_names_size += previous->entries[child].name_size;
        }
        is_reusable = child_count <= builder_entry_room(builder) && child_names_size <= builder_names_room(builder);
        if (is_reusable) {
            builder->pending_entry_count += child_count;
            builder->pending_names_size += child_names_size;
        }
    }
    if (is_reusable) {
        entry->is_listed = true;
        if (!is_copied) {
            builder_copy_ignore_files(builder, previous_index, previous_index + 1, entry_index);
            const ProjectFileIgnoreFile *ignore_file = builder_previous_ignore_file(builder, previous_index);
            if (can_be_work_tree && ignore_file != nullptr && ignore_file->is_work_tree) {
                frame->has_work_tree = builder_push_context(builder, path, true, &rules_fingerprint);
            }
            frame->is_reused = true;
            frame->previous_child = previous_index + 1;
            frame->previous_end = previous->entries[previous_index].end_index;
            is_pushed = true;
        }
        entry->end_index = (uint32_t)builder->entries.count;
    } else if (is_wanted) {
        bool is_out_of_time = builder->listed_directory_count > 0 &&
                              time_now_nanoseconds() - builder->start_nanoseconds >= builder->limits.build_nanoseconds_limit;
        if (job_control_is_cancel_requested(builder->control)) {
            builder->stop_result = ProjectFileBuildResult::Cancelled;
        } else if (is_out_of_time) {
            builder->is_incomplete = true;
        } else {
            builder->listed_directory_count += 1;
            int32_t descriptor = -1;
            do {
                descriptor = open((const char *)builder->path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            } while (descriptor < 0 && errno == EINTR);
            struct stat status;
            bool has_rules = builder->context_count > 0 && !entry->is_ignored;
            if (descriptor >= 0 && has_rules && fstatat(descriptor, ".gitignore", &status, AT_SYMLINK_NOFOLLOW) == 0) {
                fingerprint = fingerprint_from_status(&status);
            }
            bool is_truncated = false;
            bool has_git_entry = false;
            ListResult result = ListResult::Unreadable;
            if (descriptor >= 0)
                result = builder_read_directory(builder, descriptor, is_at_depth_limit, &is_truncated, &has_git_entry);
            if (result == ListResult::Cancelled) builder->stop_result = ProjectFileBuildResult::Cancelled;
            if (result == ListResult::Unreadable) entry->is_unreadable = true;
            entry->is_truncated = is_truncated;
            builder->is_truncated = builder->is_truncated || is_truncated;
            // A directory of which nothing fits is not listed; one that holds nothing is, at any limit.
            if (result == ListResult::Listed && !(is_truncated && builder->listed.count == frame->listed_first)) {
                entry->is_listed = true;
                frame->listed_end = builder->listed.count;
                builder_sort_listed(builder, frame->listed_first, frame->listed_end - frame->listed_first);
                // Nothing below a directory at the depth limit is listed, so its rules are not needed.
                if (has_git_entry && can_be_work_tree && !is_at_depth_limit) {
                    uint64_t used_size = builder->scratch->used_size;
                    String ignore_path = path_join(path, string_literal(".gitignore"), builder->scratch);
                    if (!has_rules) fingerprint = fingerprint_from_path(ignore_path, false, builder->scratch);
                    arena_rewind(builder->scratch, used_size);
                    frame->has_work_tree = builder_push_context(builder, path, true, &rules_fingerprint);
                    if (frame->has_work_tree)
                        fingerprint = fingerprint_mix(fingerprint_mix(3, fingerprint), rules_fingerprint) | 1;
                    if (!frame->has_work_tree && !has_rules) fingerprint = 0;
                }
                if (fingerprint != 0) {
                    ProjectFileIgnoreFile *ignore_file = array_append(&builder->ignore_files);
                    ASSERT(ignore_file != nullptr);
                    ignore_file->entry_index = entry_index;
                    ignore_file->fingerprint = fingerprint;
                    ignore_file->is_work_tree = frame->has_work_tree;
                }
                bool is_surrounding_same = previous_index != INVALID_INDEX && previous->entries[previous_index].is_listed &&
                                           !sorted_contains(&builder->subtree_attention, previous_index, previous_index + 1);
                if (is_surrounding_same && !entry->is_ignored) {
                    const ProjectFileIgnoreFile *ignore_file = builder_previous_ignore_file(builder, previous_index);
                    is_surrounding_same = (ignore_file != nullptr ? ignore_file->fingerprint : 0) == fingerprint;
                }
                if (is_surrounding_same)
                    builder_match_previous(builder, frame->listed_first, frame->listed_end, previous_index);
                is_pushed = true;
            }
        }
    }

    if (!is_pushed) {
        builder->path_size = parent_path_size;
        builder->path[builder->path_size] = 0;
        return;
    }
    builder->frame_count += 1;
    if (builder->context_count > 0 && !entry->is_ignored) {
        uint64_t used_size = builder->scratch->used_size;
        GitIgnore *ignore = &builder_context(builder)->ignore;
        git_ignore_enter_directory(ignore, frame->has_work_tree ? String{} : builder_git_name(builder, ignore_name));
        frame->has_entered_ignore = !frame->has_work_tree;
        for (uint64_t position = frame->listed_first; position < frame->listed_end; position += 1) {
            // One name can take milliseconds against rules that are made to be slow.
            if ((position - frame->listed_first) % 64 == 63 && job_control_is_cancel_requested(builder->control)) {
                builder->stop_result = ProjectFileBuildResult::Cancelled;
                break;
            }
            ListedEntry *listed = &builder->listed.items[position];
            arena_rewind(builder->scratch, used_size);
            listed->is_ignored = git_ignore_is_ignored(ignore, builder_git_name(builder, listed_name(builder, listed)),
                                                       listed->kind == ProjectFileKind::Directory);
        }
        arena_rewind(builder->scratch, used_size);
    } else if (entry->is_ignored) {
        for (uint64_t position = frame->listed_first; position < frame->listed_end; position += 1) {
            builder->listed.items[position].is_ignored = true;
        }
    }
}

static void builder_end_directory(IndexBuilder *builder) {
    WalkFrame *frame = &builder->frames[builder->frame_count - 1];
    builder->entries.items[frame->entry_index].end_index = (uint32_t)builder->entries.count;
    if (frame->has_entered_ignore) git_ignore_leave_directory(&builder_context(builder)->ignore);
    if (frame->has_work_tree) {
        builder_pop_context(builder);
        arena_rewind(builder->scratch, frame->scratch_used_size);
    }
    const ProjectFileIndex *previous = builder->previous;
    for (uint32_t child = frame->previous_child; child < frame->previous_end; child = previous->entries[child].end_index) {
        builder->pending_entry_count -= 1;
        builder->pending_names_size -= previous->entries[child].name_size;
    }
    for (uint64_t position = frame->listed_position; position < frame->listed_end; position += 1) {
        builder->pending_entry_count -= 1;
        builder->pending_names_size -= builder->listed.items[position].name_size;
    }
    builder->listed.count = frame->listed_first;
    builder->listed_names.count = frame->listed_names_first;
    builder->path_size = frame->parent_path_size;
    builder->path[builder->path_size] = 0;
    builder->frame_count -= 1;
}

static void builder_walk(IndexBuilder *builder) {
    const ProjectFileIndex *previous = builder->previous;
    uint32_t root_index = builder_append_entry(builder, INVALID_INDEX, {}, ProjectFileKind::Directory, 0, false);
    String project_path = builder->request->project_path;
    if (project_path.size == 0 || project_path.size >= PATH_MAX) {
        builder->entries.items[root_index].is_unreadable = true;
        return;
    }
    memcpy(builder->path, project_path.data, project_path.size);
    builder->path_size = (uint32_t)project_path.size;
    builder->project_path_size = builder->path_size;
    builder_begin_directory(builder, root_index, previous != nullptr ? PROJECT_FILE_ROOT_INDEX : INVALID_INDEX);
    while (builder->frame_count > 0) {
        if (builder->stop_result != ProjectFileBuildResult::Built) {
            builder_end_directory(builder);
            continue;
        }
        WalkFrame *frame = &builder->frames[builder->frame_count - 1];
        uint32_t entry_index = INVALID_INDEX;
        uint32_t previous_index = INVALID_INDEX;
        ProjectFileKind kind = ProjectFileKind::File;
        if (frame->is_reused && frame->previous_child < frame->previous_end) {
            const ProjectFileEntry *previous_entry = &previous->entries[frame->previous_child];
            String name = project_file_index_name(previous, frame->previous_child);
            builder->pending_entry_count -= 1;
            builder->pending_names_size -= name.size;
            kind = previous_entry->kind;
            entry_index = builder_append_entry(builder, frame->entry_index, name, kind,
                                               previous->file_ids[frame->previous_child], previous_entry->is_ignored);
            previous_index = frame->previous_child;
            frame->previous_child = previous_entry->end_index;
        } else if (!frame->is_reused && frame->listed_position < frame->listed_end) {
            const ListedEntry *listed = &builder->listed.items[frame->listed_position];
            frame->listed_position += 1;
            builder->pending_entry_count -= 1;
            builder->pending_names_size -= listed->name_size;
            kind = listed->kind;
            previous_index = listed->previous_index;
            entry_index = builder_append_entry(builder, frame->entry_index, listed_name(builder, listed), kind,
                                               listed->file_id, listed->is_ignored);
        }
        if (entry_index == INVALID_INDEX) {
            builder_end_directory(builder);
        } else if (kind == ProjectFileKind::Directory) {
            builder_begin_directory(builder, entry_index, previous_index);
        }
    }
}

static bool builder_is_ignore_truncated(const IndexBuilder *builder) {
    return builder->is_ignore_truncated || (builder->context_count > 0 && builder->contexts[0]->ignore.is_truncated);
}

// Whether the walk found exactly what the previous index holds.
static bool builder_equals_previous(const IndexBuilder *builder) {
    const ProjectFileIndex *previous = builder->previous;
    if (previous == nullptr) return false;
    uint64_t entries_size = builder->entries.count * sizeof(ProjectFileEntry);
    uint64_t ignore_files_size = builder->ignore_files.count * sizeof(ProjectFileIgnoreFile);
    return builder->entries.count == previous->entry_count && builder->names.count == previous->names_size &&
           builder->ignore_files.count == previous->ignore_file_count && builder->is_incomplete == !previous->is_complete &&
           builder->is_truncated == previous->is_truncated &&
           builder_is_ignore_truncated(builder) == previous->is_ignore_truncated &&
           memcmp((const void *)builder->entries.items, (const void *)previous->entries, entries_size) == 0 &&
           memcmp(builder->file_ids.items, previous->file_ids, builder->file_ids.count * sizeof(uint64_t)) == 0 &&
           memcmp(builder->names.items, previous->names, builder->names.count) == 0 &&
           (ignore_files_size == 0 ||
            memcmp((const void *)builder->ignore_files.items, (const void *)previous->ignore_files, ignore_files_size) == 0);
}

// Copies what the walk collected into an arena of exactly its size.
static void builder_finish_index(const IndexBuilder *builder, ProjectFileIndex *index) {
    uint64_t entries_size = builder->entries.count * sizeof(ProjectFileEntry);
    uint64_t ignore_files_size = builder->ignore_files.count * sizeof(ProjectFileIgnoreFile);
    uint64_t file_ids_size = builder->file_ids.count * sizeof(uint64_t);
    index->arena = arena_create(entries_size + file_ids_size + ignore_files_size + builder->names.count + 64);
    ProjectFileEntry *entries = arena_allocate_array<ProjectFileEntry>(&index->arena, builder->entries.count);
    uint64_t *file_ids = arena_allocate_array<uint64_t>(&index->arena, builder->file_ids.count);
    ProjectFileIgnoreFile *ignore_files =
        arena_allocate_array<ProjectFileIgnoreFile>(&index->arena, builder->ignore_files.count);
    uint8_t *names = arena_allocate(&index->arena, builder->names.count, 1);
    ASSERT(entries != nullptr && file_ids != nullptr && ignore_files != nullptr && names != nullptr);
    memcpy((void *)entries, (const void *)builder->entries.items, entries_size);
    memcpy(file_ids, builder->file_ids.items, file_ids_size);
    if (ignore_files_size > 0) memcpy((void *)ignore_files, (const void *)builder->ignore_files.items, ignore_files_size);
    if (builder->names.count > 0) memcpy(names, builder->names.items, builder->names.count);
    index->generation = builder->request->generation;
    index->entries = entries;
    index->file_ids = file_ids;
    index->entry_count = (uint32_t)builder->entries.count;
    index->names = names;
    index->names_size = builder->names.count;
    index->directory_count = builder->directory_count;
    index->read_directory_count = (uint32_t)builder->listed_directory_count;
    index->is_complete = !builder->is_incomplete;
    index->is_truncated = builder->is_truncated;
    index->has_ignore_rules = builder->has_ignore_rules;
    index->is_ignore_truncated = builder_is_ignore_truncated(builder);
    index->is_repository_unreadable = builder->is_repository_unreadable;
    index->ignore_fingerprint = builder->ignore_fingerprint;
    index->ignore_files = ignore_files;
    index->ignore_file_count = (uint32_t)builder->ignore_files.count;
}

ProjectFileBuildResult project_file_index_create(ProjectFileIndex *index, const ProjectFileIndexRequest *request,
                                                 Arena *scratch, JobControl *control) {
    *index = {};
    uint64_t scratch_used_size = scratch->used_size;
    IndexBuilder *builder = arena_allocate_array<IndexBuilder>(scratch, 1);
    if (builder == nullptr) return ProjectFileBuildResult::ScratchFull;
    builder->request = request;
    builder->scratch = scratch;
    builder->control = control;
    builder->start_nanoseconds = time_now_nanoseconds();
    ProjectFileLimits default_limits = project_file_limits_default();
    builder->limits.entry_limit = clamp<uint32_t>(request->limits.entry_limit, 1, default_limits.entry_limit);
    builder->limits.names_size_limit = minimum(request->limits.names_size_limit, default_limits.names_size_limit);
    builder->limits.directory_entry_limit =
        minimum(request->limits.directory_entry_limit, default_limits.directory_entry_limit);
    builder->limits.depth_limit = minimum(request->limits.depth_limit, default_limits.depth_limit);
    builder->limits.build_nanoseconds_limit = request->limits.build_nanoseconds_limit;

    if (request->project_path.size > 0 && request->project_path.size < PATH_MAX) {
        uint64_t used_size = scratch->used_size;
        const char *project_path = string_to_c_string(request->project_path, scratch);
        builder->is_case_insensitive = project_path != nullptr && pathconf(project_path, _PC_CASE_SENSITIVE) == 0;
        arena_rewind(scratch, used_size);
    }
    builder_begin_ignore(builder);
    const ProjectFileIndex *previous = request->previous;
    bool is_previous_usable = previous != nullptr && previous->entry_count > 0 &&
                              previous->has_ignore_rules == builder->has_ignore_rules &&
                              previous->ignore_fingerprint == builder->ignore_fingerprint;
    // Which rules were cut short is not kept with the directories that are taken over, so nothing
    // is taken over from an index that says is_ignore_truncated: it is only compared with.
    bool is_everything_changed = request->change_count > PROJECT_FILE_CHANGED_DIRECTORY_LIMIT ||
                                 (is_previous_usable && previous->is_ignore_truncated);
    builder->previous = is_previous_usable ? previous : nullptr;
    ProjectFileBuildResult result = builder->stop_result;
    if (result == ProjectFileBuildResult::Built && builder->previous != nullptr) {
        uint64_t change_count = is_everything_changed ? 1 : request->change_count;
        builder->attention = array_create<uint32_t>(previous->entry_count);
        builder->named_attention = array_create<uint32_t>(change_count + request->requested_directory_count);
        builder->subtree_attention = array_create<uint32_t>(change_count);
        if (is_everything_changed) {
            sorted_insert(&builder->subtree_attention, PROJECT_FILE_ROOT_INDEX);
        } else {
            builder_collect_attention(builder);
        }
        if (!builder_needs_attention(builder, 0, previous->entry_count)) result = ProjectFileBuildResult::Unchanged;
    }
    if (result == ProjectFileBuildResult::Built) {
        builder->entries = array_create<ProjectFileEntry>(builder->limits.entry_limit);
        builder->file_ids = array_create<uint64_t>(builder->limits.entry_limit);
        builder->names = array_create<uint8_t>(builder->limits.names_size_limit);
        builder->ignore_files = array_create<ProjectFileIgnoreFile>(builder->limits.entry_limit);
        builder->listed = array_create<ListedEntry>(builder->limits.entry_limit);
        builder->listed_names = array_create<uint8_t>(builder->limits.names_size_limit);
        builder->sort_buffer = array_create<ListedEntry>(builder->limits.directory_entry_limit);
        builder_walk(builder);
        result = builder->stop_result;
        if (result == ProjectFileBuildResult::Built && builder_equals_previous(builder))
            result = ProjectFileBuildResult::Unchanged;
        if (result == ProjectFileBuildResult::Built) builder_finish_index(builder, index);
        array_destroy(&builder->entries);
        array_destroy(&builder->file_ids);
        array_destroy(&builder->names);
        array_destroy(&builder->ignore_files);
        array_destroy(&builder->listed);
        array_destroy(&builder->listed_names);
        array_destroy(&builder->sort_buffer);
    }
    array_destroy(&builder->attention);
    array_destroy(&builder->named_attention);
    array_destroy(&builder->subtree_attention);
    while (builder->context_count > 0) builder_pop_context(builder);
    arena_rewind(scratch, scratch_used_size);
    return result;
}
