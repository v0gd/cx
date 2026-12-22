#include "base/job_control.h"
#include "base/string.h"
#include "git/git_file.h"
#include "git/git_list.h"
#include "git/git_object_reader.h"
#include "git/git_repository.h"
#include "git/git_sort.h"

// A longer name cannot be a file below a git directory on this system.
constexpr uint64_t GIT_REF_NAME_SIZE_LIMIT = 1024;
// git_refs_list looks at this many directory entries per ref it may return, then gives up.
constexpr uint64_t GIT_REF_SCAN_FACTOR = 4;
constexpr uint32_t GIT_REFS_LIST_ATTEMPT_LIMIT = 3;

// The rules of git-check-ref-format(1), which keep a name from leaving the directory of the refs.
static bool git_ref_name_is_valid(String name) {
    if (name.size == 0 || name.size > GIT_REF_NAME_SIZE_LIMIT || name.data[name.size - 1] == '.') return false;
    uint64_t component_offset = 0;
    for (uint64_t offset = 0; offset <= name.size; offset += 1) {
        if (offset == name.size || name.data[offset] == '/') {
            String component = string_slice(name, component_offset, offset);
            if (component.size == 0 || component.data[0] == '.' || string_ends_with(component, string_literal(".lock"))) {
                return false;
            }
            component_offset = offset + 1;
            continue;
        }
        uint8_t byte = name.data[offset];
        uint8_t next_byte = offset + 1 < name.size ? name.data[offset + 1] : 0;
        if (byte <= ' ' || byte == 0x7f || byte == '~' || byte == '^' || byte == ':' || byte == '?' || byte == '*' ||
            byte == '[' || byte == '\\') {
            return false;
        }
        if ((byte == '.' && next_byte == '.') || (byte == '@' && next_byte == '{')) return false;
    }
    return true;
}

// HEAD and the refs git keeps per work tree lie in the git directory, all others in the common directory.
static bool git_ref_is_per_work_tree(String name) {
    return !string_starts_with(name, string_literal("refs/")) || string_starts_with(name, string_literal("refs/bisect/")) ||
           string_starts_with(name, string_literal("refs/worktree/")) ||
           string_starts_with(name, string_literal("refs/rewritten/"));
}

static String git_ref_kind_prefix(GitRefKind kind) {
    if (kind == GitRefKind::LocalBranch) return string_literal("refs/heads/");
    if (kind == GitRefKind::RemoteBranch) return string_literal("refs/remotes/");
    return string_literal("refs/tags/");
}

struct GitRefValue {
    bool is_symbolic;
    GitObjectId id;
    GitPathBuffer target;   // the name a symbolic ref leads to
};

static bool git_ref_value_set_target(GitRefValue *value, String target) {
    if (!string_starts_with(target, string_literal("refs/")) || !git_ref_name_is_valid(target)) return false;
    value->is_symbolic = true;
    git_path_buffer_set(&value->target, target);
    return true;
}

// The first line of a ref file: "ref: <name>", or an object id that white space may follow.
static GitResult git_ref_value_parse(String text, uint32_t object_id_size, GitRefValue *value) {
    String keyword = string_literal("ref:");
    if (string_starts_with(text, keyword)) {
        String target = string_trim(string_slice(text, keyword.size, text.size));
        return git_ref_value_set_target(value, target) ? GitResult::Ok : GitResult::Corrupt;
    }
    uint64_t digit_count = 2 * (uint64_t)object_id_size;
    if (!git_object_id_parse(string_slice(text, 0, digit_count), object_id_size, &value->id)) return GitResult::Corrupt;
    String rest = string_slice(text, digit_count, text.size);
    if (rest.size > 0 && string_trim(string_slice(rest, 0, 1)).size != 0) return GitResult::Corrupt;
    value->is_symbolic = false;
    return GitResult::Ok;
}

// Reads the file of the ref `name`, a valid name or "HEAD". NotFound when there is no such file.
static GitResult git_ref_read_file(const GitRepository *repository, String name, GitRefValue *value) {
    value->is_symbolic = false;
    value->id = {};
    GitPathBuffer path;
    git_path_buffer_set(&path,
                        git_ref_is_per_work_tree(name) ? repository->git_directory_path : repository->common_directory_path);
    git_path_buffer_append_component(&path, name);
    uint8_t line[GIT_REF_NAME_SIZE_LIMIT + 64];
    uint64_t line_size = 0;
    bool is_symbolic_link = false;
    GitResult result = git_file_read_first_line(&path, false, line, sizeof(line), &line_size, &is_symbolic_link);
    if (result == GitResult::Ok && is_symbolic_link) {
        // A link into the refs is the oldest form of a symbolic ref; any other link is followed.
        if (git_ref_value_set_target(value, String{line, line_size})) return GitResult::Ok;
        result = git_file_read_first_line(&path, true, line, sizeof(line), &line_size, &is_symbolic_link);
    }
    if (result == GitResult::TooLarge) return GitResult::Corrupt;
    if (result != GitResult::Ok) return result;
    return git_ref_value_parse(String{line, line_size}, repository->object_id_size, value);
}

// One ref of packed-refs: a line "<object id> <name>", and for an annotated tag a second line
// "^<object id>" with the object the tag leads to.
struct GitPackedRef {
    String name;
    String line;          // without its line terminator
    String peeled_line;   // empty when there is none
    GitObjectId id;
    GitObjectId peeled_id;
    bool has_peeled_id;
    bool has_valid_name;
    uint64_t end_offset;
};

enum struct GitPackedRefsStep : uint8_t {
    Ref,
    End,
    Corrupt,
};

// Reads the ref at `*offset` of the text of a packed-refs file and moves `*offset` behind it.
// Lines that start with '#' are skipped while `*offset` is 0 or behind such a line: the header.
static GitPackedRefsStep git_packed_refs_text_read_ref(String text, uint32_t object_id_size, uint64_t *offset,
                                                       GitPackedRef *ref) {
    uint64_t digit_count = 2 * (uint64_t)object_id_size;
    bool is_in_header = *offset == 0;
    for (;;) {
        if (*offset >= text.size) return GitPackedRefsStep::End;
        uint64_t line_end_offset = string_find_byte(text, '\n', *offset);
        if (line_end_offset == INVALID_OFFSET) line_end_offset = text.size;
        String line = string_slice(text, *offset, line_end_offset);
        *offset = minimum(line_end_offset + 1, text.size);
        if (is_in_header && line.size > 0 && line.data[0] == '#') continue;

        *ref = {};
        if (line.size < digit_count + 2 || line.data[digit_count] != ' ') return GitPackedRefsStep::Corrupt;
        if (!git_object_id_parse(string_slice(line, 0, digit_count), object_id_size, &ref->id))
            return GitPackedRefsStep::Corrupt;
        ref->line = line;
        ref->name = string_slice(line, digit_count + 1, line.size);
        ref->has_valid_name = string_starts_with(ref->name, string_literal("refs/")) && git_ref_name_is_valid(ref->name);
        if (*offset < text.size && text.data[*offset] == '^') {
            line_end_offset = string_find_byte(text, '\n', *offset);
            if (line_end_offset == INVALID_OFFSET) line_end_offset = text.size;
            ref->peeled_line = string_slice(text, *offset, line_end_offset);
            *offset = minimum(line_end_offset + 1, text.size);
            String digits = string_slice(ref->peeled_line, 1, ref->peeled_line.size);
            if (!git_object_id_parse(digits, object_id_size, &ref->peeled_id)) return GitPackedRefsStep::Corrupt;
            ref->has_peeled_id = true;
        }
        ref->end_offset = *offset;
        return GitPackedRefsStep::Ref;
    }
}

static uint8_t *git_packed_ref_write(const GitPackedRef *ref, uint8_t *target) {
    memcpy(target, ref->line.data, ref->line.size);
    target += ref->line.size;
    *target = '\n';
    target += 1;
    if (ref->has_peeled_id) {
        memcpy(target, ref->peeled_line.data, ref->peeled_line.size);
        target += ref->peeled_line.size;
        *target = '\n';
        target += 1;
    }
    return target;
}

static void git_packed_refs_clear(GitRepository *repository) {
    arena_rewind(&repository->packed_refs_arena, 0);
    repository->packed_refs = {};
    repository->packed_refs_fingerprint = 0;
}

// Reads the packed-refs file and keeps its refs in repository->packed_refs: every line checked,
// refs with names that are no ref names left out, the header left out, ascending by name. A file git
// wrote is in that order already; any other is sorted. O(size), and O(refs * log(refs)) to sort.
static GitResult git_packed_refs_load(GitRepository *repository, const GitPathBuffer *path) {
    Arena *scratch = &repository->scratch;
    uint64_t scratch_mark = scratch->used_size;
    uint32_t object_id_size = repository->object_id_size;
    git_packed_refs_clear(repository);
    String text;
    GitFileStatus status;
    GitResult result = git_file_read_all(path, GIT_PACKED_REFS_SIZE_LIMIT, scratch, &text, &status);
    if (result != GitResult::Ok) {
        arena_rewind(scratch, scratch_mark);
        if (result == GitResult::NotFound) return GitResult::Ok;
        return result == GitResult::ArenaFull ? GitResult::LimitExceeded : result;
    }
    // A file that was cut off inside a name would give a ref of a shorter name; git refuses it too.
    if (text.size > 0 && text.data[text.size - 1] != '\n') {
        arena_rewind(scratch, scratch_mark);
        return GitResult::Corrupt;
    }

    uint64_t ref_count = 0;
    uint64_t kept_size = 0;
    bool is_ascending = true;
    String previous_name = {};
    GitPackedRef ref;
    uint64_t offset = 0;
    GitPackedRefsStep step = git_packed_refs_text_read_ref(text, object_id_size, &offset, &ref);
    while (step == GitPackedRefsStep::Ref) {
        if (ref.has_valid_name) {
            if (ref_count > 0 && string_compare(previous_name, ref.name) >= 0) is_ascending = false;
            previous_name = ref.name;
            ref_count += 1;
            kept_size += ref.line.size + 1 + (ref.has_peeled_id ? ref.peeled_line.size + 1 : 0);
        }
        step = git_packed_refs_text_read_ref(text, object_id_size, &offset, &ref);
    }
    if (step == GitPackedRefsStep::Corrupt) {
        arena_rewind(scratch, scratch_mark);
        return GitResult::Corrupt;
    }

    uint8_t *kept = arena_allocate(&repository->packed_refs_arena, kept_size, 1);
    String *names = nullptr;
    uint64_t *offsets = nullptr;
    uint32_t *sorted_indices = nullptr;
    uint32_t *sort_temporary = nullptr;
    if (!is_ascending) {
        names = arena_allocate_array<String>(scratch, ref_count);
        offsets = arena_allocate_array<uint64_t>(scratch, ref_count);
        sorted_indices = arena_allocate_array<uint32_t>(scratch, ref_count);
        sort_temporary = arena_allocate_array<uint32_t>(scratch, ref_count);
    }
    bool has_memory =
        kept != nullptr &&
        (is_ascending || (names != nullptr && offsets != nullptr && sorted_indices != nullptr && sort_temporary != nullptr));
    if (!has_memory) {
        git_packed_refs_clear(repository);
        arena_rewind(scratch, scratch_mark);
        return GitResult::LimitExceeded;
    }
    uint8_t *target = kept;
    uint64_t ref_index = 0;
    offset = 0;
    uint64_t ref_offset = offset;
    while (git_packed_refs_text_read_ref(text, object_id_size, &offset, &ref) == GitPackedRefsStep::Ref) {
        if (ref.has_valid_name && is_ascending) target = git_packed_ref_write(&ref, target);
        if (ref.has_valid_name && !is_ascending) {
            names[ref_index] = ref.name;
            offsets[ref_index] = ref_offset;
            sorted_indices[ref_index] = (uint32_t)ref_index;
            ref_index += 1;
        }
        ref_offset = offset;
    }
    if (!is_ascending) {
        git_names_sort(names, sorted_indices, sort_temporary, ref_count);
        for (uint64_t sorted_position = 0; sorted_position < ref_count; sorted_position += 1) {
            // A ref that follows the header is read from the start of the header, which is skipped again.
            offset = offsets[sorted_indices[sorted_position]];
            git_packed_refs_text_read_ref(text, object_id_size, &offset, &ref);
            target = git_packed_ref_write(&ref, target);
        }
    }
    ASSERT(target == kept + kept_size);
    repository->packed_refs = String{kept, kept_size};
    repository->packed_refs_fingerprint = git_file_status_fingerprint(&status);
    arena_rewind(scratch, scratch_mark);
    return GitResult::Ok;
}

// Makes the kept refs those of the packed-refs file as it is now: one stat(), and a load when the
// file is not the one that was kept. Offsets into the kept refs are stale afterwards.
static GitResult git_packed_refs_refresh(GitRepository *repository) {
    GitPathBuffer path;
    git_path_buffer_set(&path, repository->common_directory_path);
    git_path_buffer_append(&path, string_literal("/packed-refs"));
    GitFileStatus status;
    GitResult result = git_file_read_status(&path, &status);
    if (result == GitResult::NotFound) {
        git_packed_refs_clear(repository);
        return GitResult::Ok;
    }
    if (result != GitResult::Ok) return result;
    uint64_t fingerprint = git_file_status_fingerprint(&status);
    if (fingerprint == repository->packed_refs_fingerprint) return GitResult::Ok;
    return git_packed_refs_load(repository, &path);
}

// Whether the packed-refs file is still the one whose refs are kept. One stat().
static bool git_packed_refs_are_current(const GitRepository *repository) {
    GitPathBuffer path;
    git_path_buffer_set(&path, repository->common_directory_path);
    git_path_buffer_append(&path, string_literal("/packed-refs"));
    GitFileStatus status;
    GitResult result = git_file_read_status(&path, &status);
    if (result == GitResult::NotFound) return repository->packed_refs_fingerprint == 0;
    return result == GitResult::Ok && git_file_status_fingerprint(&status) == repository->packed_refs_fingerprint;
}

// The kept ref at `offset`, which is the start of one.
static void git_packed_refs_read_ref(const GitRepository *repository, uint64_t offset, GitPackedRef *ref) {
    // An offset of 0 would let a header be skipped; the kept refs have none.
    GitPackedRefsStep step =
        git_packed_refs_text_read_ref(repository->packed_refs, repository->object_id_size, &offset, ref);
    ASSERT(step == GitPackedRefsStep::Ref);
}

// The offset of the first kept ref whose name is not below `name`, by binary search over the bytes.
// O(log(size) * GIT_REF_NAME_SIZE_LIMIT).
static uint64_t git_packed_refs_find_first_not_below(const GitRepository *repository, String name) {
    String kept = repository->packed_refs;
    uint64_t low = 0;
    uint64_t high = kept.size;
    while (low < high) {
        uint64_t ref_offset = low + (high - low) / 2;
        while (ref_offset > low && kept.data[ref_offset - 1] != '\n') ref_offset -= 1;
        if (kept.data[ref_offset] == '^') {
            ref_offset -= 1;
            while (ref_offset > low && kept.data[ref_offset - 1] != '\n') ref_offset -= 1;
        }
        GitPackedRef ref;
        git_packed_refs_read_ref(repository, ref_offset, &ref);
        if (string_compare(ref.name, name) < 0) {
            low = ref.end_offset;
        } else {
            high = ref_offset;
        }
    }
    return low;
}

struct GitRefTarget {
    GitObjectId id;          // what the ref holds
    GitObjectId peeled_id;   // what packed-refs says an annotated tag leads to
    bool has_peeled_id;
};

// Follows the ref `name` through symbolic refs, of which `followed_link_count` were followed
// already, to an object id. NotFound when the ref at the end does not exist. The kept packed-refs
// are brought up to date first unless `should_use_kept_packed_refs`.
static GitResult git_ref_resolve(GitRepository *repository, String name, uint32_t followed_link_count,
                                 bool should_use_kept_packed_refs, GitRefTarget *target) {
    *target = {};
    GitRefValue value;
    GitPathBuffer current_name;
    git_path_buffer_set(&current_name, name);
    for (;;) {
        String current = git_path_buffer_string(&current_name);
        GitResult result = git_ref_read_file(repository, current, &value);
        if (result == GitResult::NotFound && string_starts_with(current, string_literal("refs/"))) {
            if (!should_use_kept_packed_refs) {
                result = git_packed_refs_refresh(repository);
                if (result != GitResult::Ok) return result;
            }
            uint64_t ref_offset = git_packed_refs_find_first_not_below(repository, current);
            if (ref_offset == repository->packed_refs.size) return GitResult::NotFound;
            GitPackedRef ref;
            git_packed_refs_read_ref(repository, ref_offset, &ref);
            if (!string_equals(ref.name, current)) return GitResult::NotFound;
            target->id = ref.id;
            target->peeled_id = ref.peeled_id;
            target->has_peeled_id = ref.has_peeled_id;
            return GitResult::Ok;
        }
        if (result != GitResult::Ok) return result;
        if (!value.is_symbolic) {
            target->id = value.id;
            return GitResult::Ok;
        }
        if (followed_link_count == GIT_SYMBOLIC_REF_DEPTH_LIMIT) return GitResult::Corrupt;
        followed_link_count += 1;
        current_name = value.target;
    }
}

static GitResult git_ref_target_peel(GitObjectReader *reader, const GitRefTarget *target, GitObjectId *commit_id) {
    return git_object_reader_peel_to_commit(reader, target->has_peeled_id ? target->peeled_id : target->id, commit_id);
}

GitResult git_ref_read(GitRepository *repository, GitRefKind kind, String name, GitObjectId *commit_id) {
    *commit_id = {};
    GitPathBuffer full_name;
    git_path_buffer_set(&full_name, git_ref_kind_prefix(kind));
    git_path_buffer_append(&full_name, name);
    if (full_name.is_invalid || !git_ref_name_is_valid(git_path_buffer_string(&full_name))) return GitResult::NotFound;
    GitRefTarget target;
    GitResult result = git_ref_resolve(repository, git_path_buffer_string(&full_name), 0, false, &target);
    if (result != GitResult::Ok) return result;
    GitObjectReader reader;
    git_object_reader_create(&reader, repository, nullptr);
    result = git_ref_target_peel(&reader, &target, commit_id);
    git_object_reader_destroy(&reader);
    return result;
}

GitResult git_head_read(GitRepository *repository, Arena *arena, GitHead *head) {
    *head = {};
    GitRefValue value;
    GitResult result = git_ref_read_file(repository, string_literal("HEAD"), &value);
    if (result != GitResult::Ok) return result;
    if (!value.is_symbolic) {
        head->commit_id = value.id;
        head->is_detached = true;
        return GitResult::Ok;
    }
    String target_name = git_path_buffer_string(&value.target);
    String branch_prefix = string_literal("refs/heads/");
    String branch_name = string_starts_with(target_name, branch_prefix)
                             ? string_slice(target_name, branch_prefix.size, target_name.size)
                             : target_name;
    GitRefTarget target;
    result = git_ref_resolve(repository, target_name, 1, false, &target);
    if (result != GitResult::Ok && result != GitResult::NotFound) return result;
    head->branch_name = string_copy(branch_name, arena);
    if (head->branch_name.data == nullptr) {
        *head = {};
        return GitResult::ArenaFull;
    }
    if (result == GitResult::NotFound) {
        head->is_unborn = true;
    } else {
        head->commit_id = target.has_peeled_id ? target.peeled_id : target.id;
    }
    return GitResult::Ok;
}

// Collects the names of the ref files below `root_name` ("refs/heads") into `names`, in no order.
// Directories are listed one after the other, a directory found in one waiting in `pending_names`.
// LimitExceeded when `*scanned_entry_count` reached `scanned_entry_limit`, scratch is full or
// `control` asks to stop, SystemError when the listing of a directory broke off: the names are
// incomplete then.
static GitResult git_refs_collect_files(const GitRepository *repository, String root_name, Arena *scratch,
                                        GitList<String> *names, uint64_t *scanned_entry_count, uint64_t scanned_entry_limit,
                                        const JobControl *control) {
    GitList<String> pending_names = {};
    String *root = git_list_append(&pending_names, scratch);
    if (root == nullptr) return GitResult::LimitExceeded;
    *root = root_name;
    while (pending_names.count > 0) {
        pending_names.count -= 1;
        String directory_name = pending_names.items[pending_names.count];
        GitPathBuffer path;
        git_path_buffer_set(&path, repository->common_directory_path);
        git_path_buffer_append_component(&path, directory_name);
        GitDirectory directory;
        if (git_directory_open(&directory, &path) != GitResult::Ok) continue;
        bool is_complete = true;
        bool has_entry = true;
        GitResult read_result = GitResult::Ok;
        GitDirectoryEntry entry;
        while (is_complete) {
            read_result = git_directory_read_next(&directory, &entry, &has_entry);
            if (read_result != GitResult::Ok || !has_entry) break;
            if (*scanned_entry_count == scanned_entry_limit || job_control_is_cancel_requested(control)) {
                is_complete = false;
                break;
            }
            *scanned_entry_count += 1;
            uint64_t name_size = directory_name.size + 1 + entry.name.size;
            if (entry.name.data[0] == '.' || string_ends_with(entry.name, string_literal(".lock"))) continue;
            if (name_size > GIT_REF_NAME_SIZE_LIMIT) continue;
            uint8_t *name_bytes = arena_allocate(scratch, name_size, 1);
            if (name_bytes == nullptr) {
                is_complete = false;
                break;
            }
            memcpy(name_bytes, directory_name.data, directory_name.size);
            name_bytes[directory_name.size] = '/';
            memcpy(name_bytes + directory_name.size + 1, entry.name.data, entry.name.size);
            String name = {name_bytes, name_size};
            if (!git_ref_name_is_valid(name)) continue;

            GitDirectoryEntryKind kind = entry.kind;
            if (kind == GitDirectoryEntryKind::Other) {
                // A symbolic link, or a file system that does not tell the kind: ask.
                GitPathBuffer entry_path;
                git_path_buffer_set(&entry_path, repository->common_directory_path);
                git_path_buffer_append_component(&entry_path, name);
                GitFileStatus status;
                if (git_file_read_status(&entry_path, &status) != GitResult::Ok) continue;
                if (status.is_directory) kind = GitDirectoryEntryKind::Directory;
                if (status.is_regular_file) kind = GitDirectoryEntryKind::File;
            }
            if (kind == GitDirectoryEntryKind::Other) continue;
            String *added = git_list_append(kind == GitDirectoryEntryKind::Directory ? &pending_names : names, scratch);
            if (added == nullptr) {
                is_complete = false;
                break;
            }
            *added = name;
        }
        git_directory_close(&directory);
        if (read_result != GitResult::Ok) return read_result;
        if (!is_complete) return GitResult::LimitExceeded;
    }
    return GitResult::Ok;
}

// One reading of all refs, as git_refs_list describes, from the packed-refs kept at its start.
static GitResult git_refs_list_once(GitRepository *repository, Arena *arena, GitRef **refs, uint32_t *ref_count,
                                    JobControl *control) {
    Arena *scratch = &repository->scratch;
    *refs = nullptr;
    *ref_count = 0;
    uint64_t scratch_mark = scratch->used_size;
    GitResult result = git_packed_refs_refresh(repository);
    if (result != GitResult::Ok) return result;
    GitObjectReader reader;
    git_object_reader_create(&reader, repository, control);

    bool is_limit_exceeded = false;
    GitList<String> loose_names = {};
    uint64_t scanned_entry_count = 0;
    for (uint8_t kind = 0; kind < 3 && !is_limit_exceeded; kind += 1) {
        String prefix = git_ref_kind_prefix((GitRefKind)kind);
        GitResult collect_result =
            git_refs_collect_files(repository, string_slice(prefix, 0, prefix.size - 1), scratch, &loose_names,
                                   &scanned_entry_count, GIT_REF_SCAN_FACTOR * GIT_REF_LIMIT, control);
        if (collect_result == GitResult::SystemError) {
            git_object_reader_note_scratch_use(&reader);
            arena_rewind(scratch, scratch_mark);
            git_object_reader_destroy(&reader);
            return collect_result;
        }
        is_limit_exceeded = collect_result != GitResult::Ok;
    }
    uint32_t *sorted_indices = arena_allocate_array<uint32_t>(scratch, loose_names.count);
    uint32_t *sort_temporary = arena_allocate_array<uint32_t>(scratch, loose_names.count);
    if (sorted_indices == nullptr || sort_temporary == nullptr) {
        loose_names.count = 0;
        is_limit_exceeded = true;
    }
    for (uint64_t name_index = 0; name_index < loose_names.count; name_index += 1)
        sorted_indices[name_index] = (uint32_t)name_index;
    git_names_sort(loose_names.items, sorted_indices, sort_temporary, loose_names.count);

    // Loose refs and packed refs are both in the order of their names, so one pass merges them. A
    // loose ref stands before the packed one of the same name and hides it. When the names of the
    // loose refs are incomplete, the file of every packed ref is looked for as well: a packed ref
    // must not be listed with what it held before its file was written.
    bool has_all_loose_names = !is_limit_exceeded;
    GitList<GitRef> found_refs = {};
    uint64_t name_total_size = 0;
    uint64_t loose_position = 0;
    for (uint8_t kind = 0; kind < 3; kind += 1) {
        String prefix = git_ref_kind_prefix((GitRefKind)kind);
        while (loose_position < loose_names.count &&
               string_compare(loose_names.items[sorted_indices[loose_position]], prefix) < 0) {
            loose_position += 1;
        }
        uint64_t packed_offset = git_packed_refs_find_first_not_below(repository, prefix);
        String previous_name = {};
        for (;;) {
            String loose_name = {};
            GitPackedRef packed_ref = {};
            bool has_loose = loose_position < loose_names.count;
            if (has_loose) loose_name = loose_names.items[sorted_indices[loose_position]];
            has_loose = has_loose && string_starts_with(loose_name, prefix);
            bool has_packed = packed_offset < repository->packed_refs.size;
            if (has_packed) git_packed_refs_read_ref(repository, packed_offset, &packed_ref);
            has_packed = has_packed && string_starts_with(packed_ref.name, prefix);
            if (!has_loose && !has_packed) break;
            if (job_control_is_cancel_requested(control)) break;
            int32_t order = !has_packed ? -1 : (!has_loose ? 1 : string_compare(loose_name, packed_ref.name));
            bool is_loose = order <= 0 || !has_all_loose_names;
            String name = order <= 0 ? loose_name : packed_ref.name;
            if (order <= 0) loose_position += 1;
            if (order >= 0) packed_offset = packed_ref.end_offset;
            if (string_equals(name, previous_name)) continue;
            previous_name = name;

            GitRefTarget target = {};
            if (is_loose) {
                GitRefValue value;
                GitResult file_result = git_ref_read_file(repository, name, &value);
                if (file_result == GitResult::Ok && !value.is_symbolic) {
                    target.id = value.id;
                } else if (file_result == GitResult::Ok) {
                    if (kind == (uint8_t)GitRefKind::RemoteBranch && string_ends_with(name, string_literal("/HEAD")))
                        continue;
                    if (git_ref_resolve(repository, git_path_buffer_string(&value.target), 1, true, &target) !=
                        GitResult::Ok)
                        continue;
                } else if (file_result == GitResult::NotFound && order >= 0) {
                    // No file, or it went away after its directory was listed: the packed ref of its name stands.
                    is_loose = false;
                } else {
                    continue;
                }
            }
            if (!is_loose) {
                target.id = packed_ref.id;
                target.peeled_id = packed_ref.peeled_id;
                target.has_peeled_id = packed_ref.has_peeled_id;
            }
            GitObjectId commit_id;
            if (git_ref_target_peel(&reader, &target, &commit_id) != GitResult::Ok) continue;
            if (found_refs.count == GIT_REF_LIMIT) {
                is_limit_exceeded = true;
                break;
            }
            GitRef *found = git_list_append(&found_refs, scratch);
            if (found == nullptr) {
                is_limit_exceeded = true;
                break;
            }
            found->name = string_slice(name, prefix.size, name.size);
            found->commit_id = commit_id;
            found->kind = (GitRefKind)kind;
            name_total_size += found->name.size;
        }
    }

    uint64_t arena_mark = arena->used_size;
    GitRef *items = arena_allocate_array<GitRef>(arena, found_refs.count);
    uint8_t *name_bytes = arena_allocate(arena, name_total_size, 1);
    if (job_control_is_cancel_requested(control)) {
        arena_rewind(arena, arena_mark);
        result = GitResult::Cancelled;
    } else if (items == nullptr || name_bytes == nullptr) {
        arena_rewind(arena, arena_mark);
        result = GitResult::ArenaFull;
    } else {
        for (uint64_t ref_index = 0; ref_index < found_refs.count; ref_index += 1) {
            items[ref_index] = found_refs.items[ref_index];
            memcpy(name_bytes, items[ref_index].name.data, items[ref_index].name.size);
            items[ref_index].name.data = name_bytes;
            name_bytes += items[ref_index].name.size;
        }
        *refs = items;
        *ref_count = (uint32_t)found_refs.count;
        result = is_limit_exceeded ? GitResult::LimitExceeded : GitResult::Ok;
    }
    git_object_reader_note_scratch_use(&reader);
    arena_rewind(scratch, scratch_mark);
    git_object_reader_destroy(&reader);
    return result;
}

GitResult git_refs_list(GitRepository *repository, Arena *arena, GitRef **refs, uint32_t *ref_count, JobControl *control) {
    ASSERT(arena != &repository->scratch);
    uint64_t arena_mark = arena->used_size;
    GitResult result = GitResult::Ok;
    for (uint32_t attempt = 0; attempt < GIT_REFS_LIST_ATTEMPT_LIMIT; attempt += 1) {
        arena_rewind(arena, arena_mark);
        result = git_refs_list_once(repository, arena, refs, ref_count, control);
        // A `git pack-refs` that ran meanwhile has moved refs out of the files that were listed into
        // a packed-refs file that was not read: the list may lack them, so it is read again.
        bool is_list = result == GitResult::Ok || result == GitResult::LimitExceeded;
        if (!is_list || git_packed_refs_are_current(repository)) break;
    }
    return result;
}
