#include "git/git_repository.h"

#include <iconv.h>

#include "base/string.h"
#include "git/git_config.h"
#include "git/git_file.h"
#include "git/git_pack.h"

constexpr uint64_t GIT_CONFIG_SIZE_LIMIT = 16ull << 20;
constexpr uint32_t GIT_CONFIG_INCLUDE_DEPTH_LIMIT = 10;
constexpr uint32_t GIT_CONFIG_FILE_LIMIT = 256;
constexpr uint64_t GIT_ALTERNATES_SIZE_LIMIT = 1ull << 20;
// git reads the alternates of alternates down to this depth and ignores what lies deeper.
constexpr uint32_t GIT_ALTERNATES_DEPTH_LIMIT = 5;
// Every line costs a few system calls, whether it names a directory or not.
constexpr uint32_t GIT_ALTERNATES_LINE_LIMIT = 1024;
constexpr uint64_t GIT_UNSUPPORTED_REASON_SIZE_LIMIT = 96;

bool git_object_id_equals(GitObjectId a, GitObjectId b) {
    return memcmp(a.bytes, b.bytes, sizeof(a.bytes)) == 0;
}

bool git_object_id_is_zero(GitObjectId id) {
    GitObjectId zero = {};
    return git_object_id_equals(id, zero);
}

static bool git_hexadecimal_digit_parse(uint8_t digit, uint8_t *value) {
    if (digit >= '0' && digit <= '9') {
        *value = (uint8_t)(digit - '0');
    } else if (digit >= 'a' && digit <= 'f') {
        *value = (uint8_t)(digit - 'a' + 10);
    } else if (digit >= 'A' && digit <= 'F') {
        *value = (uint8_t)(digit - 'A' + 10);
    } else {
        return false;
    }
    return true;
}

bool git_object_id_parse(String digits, uint32_t id_size, GitObjectId *id) {
    ASSERT(id_size <= GIT_SHA256_SIZE);
    *id = {};
    if (digits.size != 2 * (uint64_t)id_size) return false;
    GitObjectId parsed = {};
    for (uint32_t byte_index = 0; byte_index < id_size; byte_index += 1) {
        uint8_t high;
        uint8_t low;
        if (!git_hexadecimal_digit_parse(digits.data[2 * byte_index], &high)) return false;
        if (!git_hexadecimal_digit_parse(digits.data[2 * byte_index + 1], &low)) return false;
        parsed.bytes[byte_index] = (uint8_t)(high << 4 | low);
    }
    *id = parsed;
    return true;
}

void git_object_id_format(GitObjectId id, uint32_t id_size, uint8_t *digits) {
    ASSERT(id_size <= GIT_SHA256_SIZE);
    String alphabet = string_literal("0123456789abcdef");
    for (uint32_t byte_index = 0; byte_index < id_size; byte_index += 1) {
        digits[2 * byte_index] = alphabet.data[id.bytes[byte_index] >> 4];
        digits[2 * byte_index + 1] = alphabet.data[id.bytes[byte_index] & 15];
    }
}

uint64_t git_index_fingerprint(const GitRepository *repository) {
    GitPathBuffer path;
    git_path_buffer_set(&path, repository->git_directory_path);
    git_path_buffer_append(&path, string_literal("/index"));
    GitFileStatus status;
    if (git_file_read_status(&path, &status) != GitResult::Ok) return 0;
    return git_file_status_fingerprint(&status);
}

// The directory above `path`, both absolute. False for the root, which has none.
static bool git_path_buffer_remove_last_component(GitPathBuffer *path) {
    String text = git_path_buffer_string(path);
    while (text.size > 1 && text.data[text.size - 1] == '/') text.size -= 1;
    if (text.size <= 1) return false;
    uint64_t separator_offset = string_find_last_byte(text, '/');
    if (separator_offset == INVALID_OFFSET) return false;
    path->size = separator_offset == 0 ? 1 : separator_offset;
    path->bytes[path->size] = 0;
    return true;
}

// Resolves the longest part of an absolute path that exists. NotFound when the path is not absolute.
static GitResult git_path_resolve_existing(String path, GitPathBuffer *resolved_path) {
    GitPathBuffer candidate;
    git_path_buffer_set(&candidate, path);
    git_path_buffer_set(resolved_path, String{});
    if (candidate.is_invalid || candidate.size == 0 || candidate.bytes[0] != '/') return GitResult::NotFound;
    for (;;) {
        GitResult result = git_path_resolve(git_path_buffer_string(&candidate), resolved_path);
        if (result != GitResult::NotFound) return result;
        if (!git_path_buffer_remove_last_component(&candidate)) return GitResult::NotFound;
    }
}

// `relative_path` as seen from `directory`; an absolute one stands for itself.
static void git_path_buffer_set_relative(GitPathBuffer *path, String directory, String relative_path) {
    if (relative_path.size > 0 && relative_path.data[0] == '/') {
        git_path_buffer_set(path, relative_path);
        return;
    }
    git_path_buffer_set(path, directory);
    git_path_buffer_append_component(path, relative_path);
}

static bool git_path_is_directory(String directory, String name) {
    GitPathBuffer path;
    git_path_buffer_set(&path, directory);
    git_path_buffer_append_component(&path, name);
    GitFileStatus status;
    return git_file_read_status(&path, &status) == GitResult::Ok && status.is_directory;
}

static bool git_path_exists(String directory, String name) {
    GitPathBuffer path;
    git_path_buffer_set(&path, directory);
    git_path_buffer_append_component(&path, name);
    GitFileStatus status;
    return git_file_read_status(&path, &status) == GitResult::Ok;
}

// Whether `path` is laid out as a git directory: HEAD, and either the file that names a common
// directory or "objects" and "refs" of its own. Uses stat() only.
static bool git_path_is_git_directory(String path) {
    if (!git_path_exists(path, string_literal("HEAD"))) return false;
    if (git_path_exists(path, string_literal("commondir"))) return true;
    return git_path_is_directory(path, string_literal("objects")) && git_path_is_directory(path, string_literal("refs"));
}

// The common directory of the git directory at `git_directory_path`: named in its "commondir" file,
// relative to it, or else the git directory itself. Not Ok when it has no "objects" and "refs".
// `is_linked_work_tree` says whether the file is there, which is what makes a git directory that
// of a linked work tree.
static GitResult git_common_directory_find(String git_directory_path, GitPathBuffer *common_directory_path,
                                           bool *is_linked_work_tree) {
    GitPathBuffer path;
    git_path_buffer_set(&path, git_directory_path);
    git_path_buffer_append(&path, string_literal("/commondir"));
    uint8_t line[GIT_PATH_SIZE_LIMIT];
    uint64_t line_size = 0;
    bool is_symbolic_link = false;
    GitResult result = git_file_read_first_line(&path, true, line, sizeof(line), &line_size, &is_symbolic_link);
    *is_linked_work_tree = result != GitResult::NotFound;
    if (result == GitResult::NotFound) {
        git_path_buffer_set(common_directory_path, git_directory_path);
    } else if (result == GitResult::Ok) {
        GitPathBuffer unresolved_path;
        git_path_buffer_set_relative(&unresolved_path, git_directory_path, string_trim(String{line, line_size}));
        result = git_path_resolve(git_path_buffer_string(&unresolved_path), common_directory_path);
        if (result != GitResult::Ok) return result == GitResult::SystemError ? result : GitResult::NotARepository;
    } else {
        return result == GitResult::SystemError ? result : GitResult::NotARepository;
    }
    String common = git_path_buffer_string(common_directory_path);
    bool is_complete =
        git_path_is_directory(common, string_literal("objects")) && git_path_is_directory(common, string_literal("refs"));
    return is_complete ? GitResult::Ok : GitResult::NotARepository;
}

struct GitDiscovery {
    GitPathBuffer work_tree_path;
    GitPathBuffer git_directory_path;
    GitPathBuffer common_directory_path;
    bool is_linked_work_tree;
};

// Reads the ".git" file of a linked work tree or submodule: "gitdir: <path>", relative to the
// directory the file is in.
static GitResult git_discovery_read_git_file(String directory, GitDiscovery *discovery) {
    GitPathBuffer path;
    git_path_buffer_set(&path, directory);
    git_path_buffer_append_component(&path, string_literal(".git"));
    uint8_t line[GIT_PATH_SIZE_LIMIT + 16];
    uint64_t line_size = 0;
    bool is_symbolic_link = false;
    GitResult result = git_file_read_first_line(&path, true, line, sizeof(line), &line_size, &is_symbolic_link);
    if (result == GitResult::SystemError) return result;
    String keyword = string_literal("gitdir: ");
    String text = {line, line_size};
    if (result != GitResult::Ok || !string_starts_with(text, keyword)) return GitResult::NotARepository;
    String target = string_slice(text, keyword.size, text.size);
    while (target.size > 0 && target.data[target.size - 1] == '\r') target.size -= 1;
    if (target.size == 0) return GitResult::NotARepository;
    GitPathBuffer unresolved_path;
    git_path_buffer_set_relative(&unresolved_path, directory, target);
    result = git_path_resolve(git_path_buffer_string(&unresolved_path), &discovery->git_directory_path);
    if (result == GitResult::SystemError) return result;
    if (result != GitResult::Ok) return GitResult::NotARepository;
    String git_directory_path = git_path_buffer_string(&discovery->git_directory_path);
    if (!git_path_exists(git_directory_path, string_literal("HEAD"))) return GitResult::NotARepository;
    return git_common_directory_find(git_directory_path, &discovery->common_directory_path, &discovery->is_linked_work_tree);
}

// Walks up from `path` to the work tree it lies in, as git_repository_open describes.
static GitResult git_discovery_run(String path, GitDiscovery *discovery) {
    GitPathBuffer directory;
    GitResult result = git_path_resolve_existing(path, &directory);
    if (result != GitResult::Ok) return result == GitResult::SystemError ? result : GitResult::NotARepository;
    for (;;) {
        String directory_path = git_path_buffer_string(&directory);
        GitPathBuffer git_path;
        git_path_buffer_set(&git_path, directory_path);
        git_path_buffer_append_component(&git_path, string_literal(".git"));
        GitFileStatus status;
        result = git_file_read_status(&git_path, &status);
        if (result == GitResult::SystemError) return result;
        if (result == GitResult::Ok && status.is_regular_file) {
            discovery->work_tree_path = directory;
            return git_discovery_read_git_file(directory_path, discovery);
        }
        if (result == GitResult::Ok && status.is_directory && git_path_is_git_directory(git_path_buffer_string(&git_path))) {
            // A ".git" directory that is not a git directory is passed over, as git does.
            result = git_path_resolve(git_path_buffer_string(&git_path), &discovery->git_directory_path);
            if (result == GitResult::SystemError) return result;
            if (result == GitResult::Ok) {
                result = git_common_directory_find(git_path_buffer_string(&discovery->git_directory_path),
                                                   &discovery->common_directory_path, &discovery->is_linked_work_tree);
                if (result == GitResult::SystemError) return result;
            }
            if (result == GitResult::Ok) {
                discovery->work_tree_path = directory;
                return GitResult::Ok;
            }
        }
        // Inside a git directory, or in a bare repository: there is no work tree here.
        if (git_path_is_git_directory(directory_path)) return GitResult::NotARepository;
        if (!git_path_buffer_remove_last_component(&directory)) return GitResult::NotARepository;
    }
}

GitResult git_work_tree_find(String path, Arena *arena, String *work_tree_path) {
    *work_tree_path = {};
    GitPathBuffer directory;
    GitResult result = git_path_resolve_existing(path, &directory);
    if (result != GitResult::Ok) return result == GitResult::SystemError ? result : GitResult::NotARepository;
    for (;;) {
        String directory_path = git_path_buffer_string(&directory);
        GitPathBuffer git_path;
        git_path_buffer_set(&git_path, directory_path);
        git_path_buffer_append_component(&git_path, string_literal(".git"));
        GitFileStatus status;
        result = git_file_read_status(&git_path, &status);
        if (result == GitResult::SystemError) return result;
        bool is_git_file = result == GitResult::Ok && status.is_regular_file;
        bool is_git_directory =
            result == GitResult::Ok && status.is_directory && git_path_is_git_directory(git_path_buffer_string(&git_path));
        if (is_git_file || is_git_directory) {
            String copy = string_copy(directory_path, arena);
            if (copy.data == nullptr) return GitResult::ArenaFull;
            *work_tree_path = copy;
            return GitResult::Ok;
        }
        if (git_path_is_git_directory(directory_path)) return GitResult::NotARepository;
        if (!git_path_buffer_remove_last_component(&directory)) return GitResult::NotARepository;
    }
}

bool git_path_precompose(const GitRepository *repository, String path, Arena *arena, String *precomposed_path) {
    *precomposed_path = path;
    if (!repository->is_precomposing_unicode) return true;
    bool is_ascii = true;
    for (uint64_t offset = 0; offset < path.size && is_ascii; offset += 1) is_ascii = path.data[offset] < 0x80;
    if (is_ascii) return true;

    // Composing never makes text longer, so a buffer of the size of the path holds the result. A
    // path that fits the stack is converted there, so that the arena takes only a result that differs.
    uint8_t stack_buffer[GIT_PATH_SIZE_LIMIT];
    uint64_t arena_mark = arena->used_size;
    uint8_t *buffer = stack_buffer;
    if (path.size > sizeof(stack_buffer)) {
        buffer = arena_allocate(arena, path.size, 1);
        if (buffer == nullptr) return false;
    }
    iconv_t converter = iconv_open("UTF-8", "UTF-8-MAC");
    if (converter == (iconv_t)-1) {
        arena_rewind(arena, arena_mark);
        return true;
    }
    char *input = (char *)path.data;
    size_t input_size = path.size;
    char *output = (char *)buffer;
    size_t output_size = path.size;
    bool is_converted = iconv(converter, &input, &input_size, &output, &output_size) != (size_t)-1 && input_size == 0 &&
                        iconv(converter, nullptr, nullptr, &output, &output_size) != (size_t)-1;
    iconv_close(converter);
    String converted = {buffer, path.size - output_size};
    if (!is_converted || string_equals(converted, path)) {
        arena_rewind(arena, arena_mark);
        return true;
    }
    if (buffer == stack_buffer) {
        converted = string_copy(converted, arena);
        if (converted.data == nullptr) return false;
    }
    *precomposed_path = converted;
    return true;
}

// A short value taken from a configuration file to be shown in unsupported_reason.
struct GitConfigText {
    uint8_t bytes[64];
    uint64_t size;
    bool is_set;
};

static void git_config_text_set(GitConfigText *text, String value) {
    text->size = minimum(value.size, (uint64_t)sizeof(text->bytes));
    for (uint64_t offset = 0; offset < text->size; offset += 1) {
        uint8_t byte = value.data[offset];
        text->bytes[offset] = byte >= 0x20 && byte < 0x7f ? byte : '?';
    }
    text->is_set = true;
}

struct GitConfigValues {
    uint64_t format_version;
    uint32_t object_id_size;
    bool is_bare;
    bool has_work_tree_configuration;
    bool is_case_insensitive;
    bool is_precomposing_unicode;
    bool is_partial_clone;
    bool is_sparse_checkout;
    bool has_links_as_files;
    bool has_excludes_file;
    GitPathBuffer excludes_file;               // as the configuration spells it
    GitConfigText unsupported_object_format;
    GitConfigText unsupported_ref_storage;
    GitConfigText unknown_extension;           // the first one found
};

// The variables that say how a repository is stored. git takes them from the repository's own
// configuration file only, never from an included or a user's file.
static GitResult git_config_values_apply_format(GitConfigValues *values, const GitConfigEntry *entry) {
    if (entry->subsection.size != 0) return GitResult::Ok;
    if (git_config_entry_is(entry, string_literal("core"), string_literal("repositoryformatversion"))) {
        int32_t version = 0;
        if (!git_config_parse_integer(entry->value, &version)) return GitResult::Corrupt;
        // git takes a negative version for one it can read.
        values->format_version = version < 0 ? 0 : (uint64_t)version;
        return GitResult::Ok;
    }
    if (git_config_entry_is(entry, string_literal("core"), string_literal("bare"))) {
        return git_config_parse_bool(entry, &values->is_bare) ? GitResult::Ok : GitResult::Corrupt;
    }
    if (!string_equals_ignoring_ascii_case(entry->section, string_literal("extensions"))) return GitResult::Ok;

    String name = entry->key;
    if (string_equals_ignoring_ascii_case(name, string_literal("objectformat"))) {
        values->unsupported_object_format.is_set = false;
        if (string_equals(entry->value, string_literal("sha1"))) {
            values->object_id_size = GIT_SHA1_SIZE;
        } else if (string_equals(entry->value, string_literal("sha256"))) {
            values->object_id_size = GIT_SHA256_SIZE;
        } else {
            git_config_text_set(&values->unsupported_object_format, entry->value);
        }
    } else if (string_equals_ignoring_ascii_case(name, string_literal("refstorage"))) {
        values->unsupported_ref_storage.is_set = false;
        if (!string_equals(entry->value, string_literal("files")))
            git_config_text_set(&values->unsupported_ref_storage, entry->value);
    } else if (string_equals_ignoring_ascii_case(name, string_literal("worktreeconfig"))) {
        if (!git_config_parse_bool(entry, &values->has_work_tree_configuration)) return GitResult::Corrupt;
    } else if (string_equals_ignoring_ascii_case(name, string_literal("partialclone"))) {
        if (entry->value.size > 0) values->is_partial_clone = true;
    } else if (!string_equals_ignoring_ascii_case(name, string_literal("preciousobjects")) &&
               !string_equals_ignoring_ascii_case(name, string_literal("noop")) &&
               !string_equals_ignoring_ascii_case(name, string_literal("relativeworktrees")) &&
               !string_equals_ignoring_ascii_case(name, string_literal("compatobjectformat"))) {
        if (!values->unknown_extension.is_set) git_config_text_set(&values->unknown_extension, name);
    }
    return GitResult::Ok;
}

// The variables that every configuration file may set; a later file wins.
static GitResult git_config_values_apply(GitConfigValues *values, const GitConfigEntry *entry) {
    if (entry->subsection.size != 0) {
        if (git_config_entry_is(entry, string_literal("remote"), string_literal("promisor"))) {
            bool is_promisor = false;
            if (!git_config_parse_bool(entry, &is_promisor)) return GitResult::Corrupt;
            if (is_promisor) values->is_partial_clone = true;
        }
        return GitResult::Ok;
    }
    if (git_config_entry_is(entry, string_literal("core"), string_literal("ignorecase"))) {
        return git_config_parse_bool(entry, &values->is_case_insensitive) ? GitResult::Ok : GitResult::Corrupt;
    }
    if (git_config_entry_is(entry, string_literal("core"), string_literal("precomposeunicode"))) {
        return git_config_parse_bool(entry, &values->is_precomposing_unicode) ? GitResult::Ok : GitResult::Corrupt;
    }
    if (git_config_entry_is(entry, string_literal("core"), string_literal("symlinks"))) {
        bool has_symbolic_links = true;
        if (!git_config_parse_bool(entry, &has_symbolic_links)) return GitResult::Corrupt;
        values->has_links_as_files = !has_symbolic_links;
        return GitResult::Ok;
    }
    if (git_config_entry_is(entry, string_literal("core"), string_literal("sparsecheckout"))) {
        return git_config_parse_bool(entry, &values->is_sparse_checkout) ? GitResult::Ok : GitResult::Corrupt;
    }
    if (git_config_entry_is(entry, string_literal("core"), string_literal("excludesfile")) && entry->has_value) {
        git_path_buffer_set(&values->excludes_file, entry->value);
        values->has_excludes_file = entry->value.size > 0;
    }
    return GitResult::Ok;
}

// A path as a configuration file may write it: "~/" stands for the home directory, and a relative
// path starts at `directory`.
static void git_config_path_expand(String value, String directory, GitPathBuffer *path) {
    if (string_equals(value, string_literal("~")) || string_starts_with(value, string_literal("~/"))) {
        String home = git_environment_read("HOME");
        git_path_buffer_set(path, home);
        git_path_buffer_append(path, string_slice(value, 1, value.size));
        if (home.size == 0) path->is_invalid = true;
        return;
    }
    git_path_buffer_set_relative(path, directory, value);
}

struct GitConfigFrame {
    GitConfigReader reader;
    String directory;          // of the file, in scratch: where its relative include paths start
    uint64_t scratch_mark;
    bool is_repository_file;
};

// Reads configuration files. The files being read, one including the next, form a stack that is
// worked off in a loop; their text lies in scratch in the same order.
struct GitConfigLoad {
    Arena *scratch;
    GitConfigValues *values;
    GitConfigFrame frames[GIT_CONFIG_INCLUDE_DEPTH_LIMIT + 1];
    uint32_t frame_count;
    uint32_t file_count;
};

// Makes the file at `path` the innermost one being read. A file that does not exist is skipped, and
// so is one that would be included deeper than GIT_CONFIG_INCLUDE_DEPTH_LIMIT.
static GitResult git_config_load_push(GitConfigLoad *load, const GitPathBuffer *path, bool is_repository_file) {
    Arena *scratch = load->scratch;
    if (load->frame_count > GIT_CONFIG_INCLUDE_DEPTH_LIMIT) return GitResult::Ok;
    if (load->file_count == GIT_CONFIG_FILE_LIMIT) return GitResult::LimitExceeded;
    load->file_count += 1;
    uint64_t scratch_mark = scratch->used_size;
    String text;
    GitResult result = git_file_read_all(path, GIT_CONFIG_SIZE_LIMIT, scratch, &text, nullptr);
    if (result != GitResult::Ok) {
        arena_rewind(scratch, scratch_mark);
        if (result == GitResult::NotFound) return GitResult::Ok;
        return result == GitResult::ArenaFull ? GitResult::TooLarge : result;
    }
    GitConfigFrame *frame = &load->frames[load->frame_count];
    *frame = {};
    frame->scratch_mark = scratch_mark;
    frame->is_repository_file = is_repository_file;
    frame->directory = string_copy(path_directory(git_path_buffer_string(path)), scratch);
    if (frame->directory.data == nullptr || !git_config_reader_create(&frame->reader, text, scratch)) {
        arena_rewind(scratch, scratch_mark);
        return GitResult::TooLarge;
    }
    load->frame_count += 1;
    return GitResult::Ok;
}

// Reads the file at `path` and everything it includes. Corrupt for a file git would refuse.
static GitResult git_config_load_file(GitConfigLoad *load, const GitPathBuffer *path, bool is_repository_file) {
    GitResult result = git_config_load_push(load, path, is_repository_file);
    while (result == GitResult::Ok && load->frame_count > 0) {
        GitConfigFrame *frame = &load->frames[load->frame_count - 1];
        GitConfigEntry entry;
        GitConfigLineKind kind = git_config_reader_next(&frame->reader, &entry);
        if (kind == GitConfigLineKind::Invalid) {
            result = GitResult::Corrupt;
        } else if (kind == GitConfigLineKind::End) {
            arena_rewind(load->scratch, frame->scratch_mark);
            load->frame_count -= 1;
        } else if (entry.subsection.size == 0 &&
                   git_config_entry_is(&entry, string_literal("include"), string_literal("path"))) {
            if (entry.value.size == 0) continue;
            GitPathBuffer include_path;
            git_config_path_expand(entry.value, frame->directory, &include_path);
            result = git_config_load_push(load, &include_path, false);
        } else {
            if (frame->is_repository_file) result = git_config_values_apply_format(load->values, &entry);
            if (result == GitResult::Ok) result = git_config_values_apply(load->values, &entry);
        }
    }
    return result;
}

static String git_repository_copy_path(GitRepository *repository, const GitPathBuffer *path) {
    return string_copy(git_path_buffer_string(path), &repository->arena);
}

static GitResult git_repository_set_unsupported_reason(GitRepository *repository, String label, String value) {
    StringBuilder reason = string_builder_create(GIT_UNSUPPORTED_REASON_SIZE_LIMIT, &repository->arena);
    string_builder_append(&reason, label);
    string_builder_append(&reason, value);
    repository->unsupported_reason = string_builder_string(&reason);
    return GitResult::UnsupportedFormat;
}

// Reads the configuration files in the order git_repository_open states and fills the members they
// decide. The path members are set already.
static GitResult git_repository_read_configuration(GitRepository *repository, bool is_linked_work_tree) {
    Arena *scratch = &repository->scratch;
    uint64_t scratch_mark = scratch->used_size;
    GitConfigValues *values = (GitConfigValues *)arena_allocate(scratch, sizeof(GitConfigValues), alignof(GitConfigValues));
    GitConfigLoad *load = (GitConfigLoad *)arena_allocate(scratch, sizeof(GitConfigLoad), alignof(GitConfigLoad));
    if (values == nullptr || load == nullptr) return GitResult::LimitExceeded;
    values->object_id_size = GIT_SHA1_SIZE;
    load->scratch = scratch;
    load->values = values;

    String home = git_environment_read("HOME");
    String user_configuration_home = git_environment_read("XDG_CONFIG_HOME");
    GitPathBuffer path;
    git_path_buffer_set(&path, user_configuration_home);
    if (user_configuration_home.size == 0) {
        git_path_buffer_set(&path, home);
        git_path_buffer_append_component(&path, string_literal(".config"));
        if (home.size == 0) path.is_invalid = true;
    }
    GitPathBuffer default_excludes_path = path;
    git_path_buffer_append_component(&default_excludes_path, string_literal("git/ignore"));
    git_path_buffer_append_component(&path, string_literal("git/config"));
    GitResult result = git_config_load_file(load, &path, false);
    if (result == GitResult::Ok && home.size > 0) {
        git_path_buffer_set(&path, home);
        git_path_buffer_append_component(&path, string_literal(".gitconfig"));
        result = git_config_load_file(load, &path, false);
    }
    if (result == GitResult::Ok) {
        git_path_buffer_set(&path, repository->common_directory_path);
        git_path_buffer_append(&path, string_literal("/config"));
        result = git_config_load_file(load, &path, true);
    }
    if (result == GitResult::Ok && values->has_work_tree_configuration) {
        git_path_buffer_set(&path, repository->git_directory_path);
        git_path_buffer_append(&path, string_literal("/config.worktree"));
        result = git_config_load_file(load, &path, false);
    }

    if (result == GitResult::Ok) {
        repository->object_id_size = values->object_id_size;
        repository->is_case_insensitive = values->is_case_insensitive;
        repository->is_precomposing_unicode = values->is_precomposing_unicode;
        repository->is_partial_clone = values->is_partial_clone;
        repository->is_sparse_checkout = values->is_sparse_checkout;
        repository->has_links_as_files = values->has_links_as_files;
        GitPathBuffer excludes_path = default_excludes_path;
        if (values->has_excludes_file) {
            git_config_path_expand(git_path_buffer_string(&values->excludes_file), repository->work_tree_path,
                                   &excludes_path);
            if (values->excludes_file.is_invalid) excludes_path.is_invalid = true;
        }
        // A path that cannot be used names no file, which is what an empty path says.
        if (!excludes_path.is_invalid) {
            repository->global_excludes_path = git_repository_copy_path(repository, &excludes_path);
            if (repository->global_excludes_path.data == nullptr) result = GitResult::LimitExceeded;
        }
    }
    // core.bare of a common directory speaks of the main work tree, as git reads it.
    if (result == GitResult::Ok && values->is_bare && !is_linked_work_tree) result = GitResult::NotARepository;
    if (result == GitResult::Ok && values->format_version > 1) {
        uint8_t digits[24];
        StringBuilder version = {digits, 0, sizeof(digits), false};
        string_builder_append_uint64(&version, values->format_version);
        result = git_repository_set_unsupported_reason(repository, string_literal("repository format version "),
                                                       string_builder_string(&version));
    }
    if (result == GitResult::Ok && values->unsupported_object_format.is_set) {
        String value = {values->unsupported_object_format.bytes, values->unsupported_object_format.size};
        result = git_repository_set_unsupported_reason(repository, string_literal("object format "), value);
    }
    if (result == GitResult::Ok && values->unsupported_ref_storage.is_set) {
        String value = {values->unsupported_ref_storage.bytes, values->unsupported_ref_storage.size};
        if (string_equals(value, string_literal("reftable"))) {
            repository->unsupported_reason = string_literal("reftable refs");
            result = GitResult::UnsupportedFormat;
        } else {
            result = git_repository_set_unsupported_reason(repository, string_literal("ref storage "), value);
        }
    }
    if (result == GitResult::Ok && values->format_version >= 1 && values->unknown_extension.is_set) {
        String name = {values->unknown_extension.bytes, values->unknown_extension.size};
        result = git_repository_set_unsupported_reason(repository, string_literal("extension "), name);
    }
    arena_rewind(scratch, scratch_mark);
    return result;
}

// Reads a path written the way C writes a string, as git does for a line of an alternates file
// that starts with a quote. False when the text is not one quoted string.
static bool git_path_buffer_set_unquoted(GitPathBuffer *path, String quoted) {
    git_path_buffer_set(path, String{});
    if (quoted.size < 2 || quoted.data[0] != '"') return false;
    uint64_t offset = 1;
    while (offset < quoted.size && quoted.data[offset] != '"') {
        uint8_t byte = quoted.data[offset];
        offset += 1;
        if (byte == '\\') {
            if (offset == quoted.size) return false;
            uint8_t escape = quoted.data[offset];
            offset += 1;
            if (escape >= '0' && escape <= '3') {
                if (quoted.size - offset < 2) return false;
                uint8_t middle = quoted.data[offset];
                uint8_t low = quoted.data[offset + 1];
                if (middle < '0' || middle > '7' || low < '0' || low > '7') return false;
                byte = (uint8_t)((escape - '0') << 6 | (middle - '0') << 3 | (low - '0'));
                offset += 2;
            } else if (escape == 'a') {
                byte = '\a';
            } else if (escape == 'b') {
                byte = '\b';
            } else if (escape == 'f') {
                byte = '\f';
            } else if (escape == 'n') {
                byte = '\n';
            } else if (escape == 'r') {
                byte = '\r';
            } else if (escape == 't') {
                byte = '\t';
            } else if (escape == 'v') {
                byte = '\v';
            } else if (escape == '\\' || escape == '"') {
                byte = escape;
            } else {
                return false;
            }
        }
        git_path_buffer_append(path, String{&byte, 1});
    }
    return offset + 1 == quoted.size;
}

// Fills object_directory_paths: "objects" of the common directory, then the directories that the
// alternates files name, each once. An alternates file names one directory per line, relative to
// the object directory the file belongs to; a directory that does not exist is passed over.
static GitResult git_repository_find_object_directories(GitRepository *repository) {
    Arena *scratch = &repository->scratch;
    uint32_t depths[GIT_OBJECT_DIRECTORY_LIMIT] = {};
    GitPathBuffer path;
    git_path_buffer_set(&path, repository->common_directory_path);
    git_path_buffer_append(&path, string_literal("/objects"));
    GitPathBuffer resolved_path;
    if (git_path_resolve(git_path_buffer_string(&path), &resolved_path) != GitResult::Ok) resolved_path = path;
    repository->object_directory_paths[0] = git_repository_copy_path(repository, &resolved_path);
    if (repository->object_directory_paths[0].data == nullptr) return GitResult::LimitExceeded;
    repository->object_directory_count = 1;

    uint32_t line_count = 0;
    for (uint32_t directory_index = 0; directory_index < repository->object_directory_count; directory_index += 1) {
        if (depths[directory_index] > GIT_ALTERNATES_DEPTH_LIMIT) continue;
        String object_directory_path = repository->object_directory_paths[directory_index];
        git_path_buffer_set(&path, object_directory_path);
        git_path_buffer_append(&path, string_literal("/info/alternates"));
        uint64_t scratch_mark = scratch->used_size;
        String content;
        GitResult result = git_file_read_all(&path, GIT_ALTERNATES_SIZE_LIMIT, scratch, &content, nullptr);
        if (result == GitResult::ArenaFull) result = GitResult::LimitExceeded;
        uint64_t offset = 0;
        while (result == GitResult::Ok && offset < content.size) {
            uint64_t line_end_offset = string_find_byte(content, '\n', offset);
            if (line_end_offset == INVALID_OFFSET) line_end_offset = content.size;
            String line = string_slice(content, offset, line_end_offset);
            offset = line_end_offset + 1;
            if (line.size == 0 || line.data[0] == '#') continue;
            GitPathBuffer named_path;
            if (line.data[0] != '"' || !git_path_buffer_set_unquoted(&named_path, line))
                git_path_buffer_set(&named_path, line);
            if (named_path.is_invalid || named_path.size == 0) continue;
            if (line_count == GIT_ALTERNATES_LINE_LIMIT) {
                result = GitResult::LimitExceeded;
                break;
            }
            line_count += 1;
            GitPathBuffer alternate_path;
            git_path_buffer_set_relative(&alternate_path, object_directory_path, git_path_buffer_string(&named_path));
            GitFileStatus status;
            if (git_path_resolve(git_path_buffer_string(&alternate_path), &resolved_path) != GitResult::Ok) continue;
            if (git_file_read_status(&resolved_path, &status) != GitResult::Ok || !status.is_directory) continue;
            bool is_known = false;
            for (uint32_t known_index = 0; known_index < repository->object_directory_count && !is_known; known_index += 1) {
                is_known =
                    string_equals(repository->object_directory_paths[known_index], git_path_buffer_string(&resolved_path));
            }
            if (is_known) continue;
            if (repository->object_directory_count == GIT_OBJECT_DIRECTORY_LIMIT) {
                result = GitResult::LimitExceeded;
                break;
            }
            String stored_path = git_repository_copy_path(repository, &resolved_path);
            if (stored_path.data == nullptr) {
                result = GitResult::LimitExceeded;
                break;
            }
            depths[repository->object_directory_count] = depths[directory_index] + 1;
            repository->object_directory_paths[repository->object_directory_count] = stored_path;
            repository->object_directory_count += 1;
        }
        arena_rewind(scratch, scratch_mark);
        if (result != GitResult::Ok && result != GitResult::NotFound) return result;
    }
    return GitResult::Ok;
}

GitResult git_repository_open(GitRepository *repository, String path) {
    *repository = {};
    repository->arena = arena_create(GIT_REPOSITORY_ARENA_SIZE);
    repository->delta_cache_arena = arena_create(GIT_DELTA_CACHE_SIZE);
    repository->packed_refs_arena = arena_create(GIT_PACKED_REFS_SIZE_LIMIT);
    repository->scratch = arena_create(GIT_SCRATCH_SIZE);
    repository->packs = array_create<GitPack>(GIT_PACK_LIMIT);
    repository->object_id_size = GIT_SHA1_SIZE;

    GitDiscovery *discovery =
        (GitDiscovery *)arena_allocate(&repository->scratch, sizeof(GitDiscovery), alignof(GitDiscovery));
    if (discovery == nullptr) return GitResult::LimitExceeded;
    GitResult result = git_discovery_run(path, discovery);
    bool is_linked_work_tree = false;
    if (result == GitResult::Ok) {
        is_linked_work_tree = discovery->is_linked_work_tree;
        GitPathBuffer info_exclude_path = discovery->common_directory_path;
        git_path_buffer_append(&info_exclude_path, string_literal("/info/exclude"));
        repository->work_tree_path = git_repository_copy_path(repository, &discovery->work_tree_path);
        repository->git_directory_path = git_repository_copy_path(repository, &discovery->git_directory_path);
        repository->common_directory_path = git_repository_copy_path(repository, &discovery->common_directory_path);
        repository->info_exclude_path = git_repository_copy_path(repository, &info_exclude_path);
        if (info_exclude_path.is_invalid) result = GitResult::LimitExceeded;
    }
    arena_rewind(&repository->scratch, 0);
    if (result == GitResult::Ok) result = git_repository_read_configuration(repository, is_linked_work_tree);
    if (result == GitResult::Ok) result = git_repository_find_object_directories(repository);
    if (result == GitResult::Ok) {
        bool has_dropped_pack = false;
        result = git_packs_list(repository, &has_dropped_pack);
    }
    if (result == GitResult::Ok) {
        GitPathBuffer shallow_path;
        git_path_buffer_set(&shallow_path, repository->common_directory_path);
        git_path_buffer_append(&shallow_path, string_literal("/shallow"));
        GitFileStatus status;
        repository->is_shallow = git_file_read_status(&shallow_path, &status) == GitResult::Ok;
    }
    return result;
}

void git_repository_close(GitRepository *repository) {
    git_packs_close(repository);
    array_destroy(&repository->packs);
    arena_destroy(&repository->arena);
    arena_destroy(&repository->delta_cache_arena);
    arena_destroy(&repository->packed_refs_arena);
    arena_destroy(&repository->scratch);
    *repository = {};
}
