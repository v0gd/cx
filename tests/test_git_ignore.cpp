#include <cstdio>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "base/string.h"
#include "git/git_ignore.h"
#include "test.h"
#include "test_git_index_ignore.h"

// The model: the ignore rules written down once more in the most direct way, without any bound on
// the work. Pattern files are parsed the way git's dir.c does it and a pattern is matched by trying
// every way a wildcard can match, the way git's wildmatch.c is defined. The model is checked against
// the git program itself, and git_ignore against both.

constexpr uint32_t MODEL_PATTERN_LIMIT = 4096;
constexpr uint32_t MODEL_FILE_LIMIT = 64;
constexpr uint64_t MODEL_STEP_LIMIT = 2000000;

enum struct ModelFileKind : uint8_t {
    GlobalExcludes,
    InfoExclude,
    DirectoryFile,
};

struct ModelPattern {
    String text;         // without "!" and without the trailing "/", still with a leading "/"
    bool is_negated;
    bool is_directory_only;
    bool has_separator;
};

struct ModelFile {
    ModelFileKind kind;
    String directory_path;   // of a DirectoryFile, relative to the work tree
    uint32_t first_pattern_index;
    uint32_t pattern_count;
};

struct Model {
    Arena arena;
    ModelPattern patterns[MODEL_PATTERN_LIMIT];
    uint32_t pattern_count;
    ModelFile files[MODEL_FILE_LIMIT];
    uint32_t file_count;
    bool is_case_insensitive;
    // On such a file system the .gitignore of "a" is also the one of "A", whatever core.ignorecase says.
    bool is_file_system_case_insensitive;
    uint64_t step_count;   // of the match in progress; beyond MODEL_STEP_LIMIT the model gives up
    bool has_given_up;
};

static void model_reset(Model *model, bool is_case_insensitive) {
    arena_rewind(&model->arena, 0);
    model->pattern_count = 0;
    model->file_count = 0;
    model->is_case_insensitive = is_case_insensitive;
    model->has_given_up = false;
}

static bool model_is_special(uint8_t byte) {
    return byte == '*' || byte == '?' || byte == '[' || byte == '\\';
}

static void model_add_file(Model *model, ModelFileKind kind, String directory_path, String content) {
    ASSERT(model->file_count < MODEL_FILE_LIMIT);
    ModelFile *file = &model->files[model->file_count];
    model->file_count += 1;
    file->kind = kind;
    file->directory_path = string_copy(directory_path, &model->arena);
    file->first_pattern_index = model->pattern_count;

    // git appends a line terminator to what it read, so the last line is a line like the others.
    uint8_t *buffer = arena_allocate(&model->arena, content.size + 1, 1);
    if (content.size > 0) memcpy(buffer, content.data, content.size);
    buffer[content.size] = '\n';
    uint64_t size = content.size + 1;
    uint64_t line_offset = 0;
    if (content.size >= 3 && buffer[0] == 0xEF && buffer[1] == 0xBB && buffer[2] == 0xBF) line_offset = 3;
    for (uint64_t offset = line_offset; offset < size; offset += 1) {
        if (buffer[offset] != '\n') continue;
        uint8_t *line = buffer + line_offset;
        uint64_t line_size = offset - line_offset;
        line_offset = offset + 1;
        if (line_size == 0 || line[0] == '#') continue;
        if (line[line_size - 1] == '\r') line_size -= 1;
        for (uint64_t zero_offset = 0; zero_offset < line_size; zero_offset += 1) {
            if (line[zero_offset] == 0) line_size = zero_offset;
        }
        // Trailing spaces go unless a backslash stands in front of them.
        bool is_escaped[GIT_IGNORE_PATTERN_SIZE_LIMIT + 1] = {};
        if (line_size > GIT_IGNORE_PATTERN_SIZE_LIMIT) continue;
        for (uint64_t escape_offset = 0; escape_offset + 1 < line_size; escape_offset += 1) {
            if (line[escape_offset] == '\\') {
                is_escaped[escape_offset + 1] = true;
                escape_offset += 1;
            }
        }
        while (line_size > 0 && line[line_size - 1] == ' ' && !is_escaped[line_size - 1]) line_size -= 1;

        ModelPattern pattern = {};
        if (line_size > 0 && line[0] == '!') {
            pattern.is_negated = true;
            line += 1;
            line_size -= 1;
        }
        if (line_size > 0 && line[line_size - 1] == '/') {
            pattern.is_directory_only = true;
            line_size -= 1;
        }
        for (uint64_t separator_offset = 0; separator_offset < line_size; separator_offset += 1) {
            if (line[separator_offset] == '/') pattern.has_separator = true;
        }
        pattern.text = {line, line_size};
        ASSERT(model->pattern_count < MODEL_PATTERN_LIMIT);
        model->patterns[model->pattern_count] = pattern;
        model->pattern_count += 1;
    }
    file->pattern_count = model->pattern_count - file->first_pattern_index;
}

static bool model_is_lower(uint8_t byte) {
    return byte >= 'a' && byte <= 'z';
}

static bool model_is_upper(uint8_t byte) {
    return byte >= 'A' && byte <= 'Z';
}

static bool model_is_digit(uint8_t byte) {
    return byte >= '0' && byte <= '9';
}

static bool model_class_name_equals(String pattern, uint64_t offset, uint64_t size, const char *class_name) {
    return strlen(class_name) == size && memcmp(pattern.data + offset, class_name, size) == 0;
}

// 1 when the bracket expression at `offset` holds `byte`, 0 when it does not, -1 when it is malformed.
static int32_t model_bracket(const Model *model, String pattern, uint64_t offset, uint8_t byte, uint64_t *end_offset) {
    uint64_t position = offset + 1;
    bool is_negated = position < pattern.size && (pattern.data[position] == '!' || pattern.data[position] == '^');
    if (is_negated) position += 1;
    bool is_first = true;
    bool is_member = false;
    uint8_t range_start = 0;
    for (;;) {
        if (position >= pattern.size) return -1;
        uint8_t current = pattern.data[position];
        if (current == ']' && !is_first) break;
        is_first = false;
        if (current == '\\') {
            if (position + 1 >= pattern.size) return -1;
            if (pattern.data[position + 1] == byte) is_member = true;
            range_start = pattern.data[position + 1];
            position += 2;
        } else if (current == '-' && range_start != 0 && position + 1 < pattern.size && pattern.data[position + 1] != ']') {
            uint8_t range_end = pattern.data[position + 1];
            position += 2;
            if (range_end == '\\') {
                if (position >= pattern.size) return -1;
                range_end = pattern.data[position];
                position += 1;
            }
            if (range_start <= byte && byte <= range_end) is_member = true;
            if (model->is_case_insensitive && model_is_lower(byte)) {
                uint8_t upper = (uint8_t)(byte - 32);
                if (range_start <= upper && upper <= range_end) is_member = true;
            }
            range_start = 0;
        } else if (current == '[' && position + 1 < pattern.size && pattern.data[position + 1] == ':') {
            uint64_t close_offset = position + 2;
            while (close_offset < pattern.size && pattern.data[close_offset] != ']') close_offset += 1;
            if (close_offset >= pattern.size) return -1;
            if (close_offset == position + 2 || pattern.data[close_offset - 1] != ':') {
                if (byte == '[') is_member = true;
                range_start = '[';
                position += 1;
                continue;
            }
            uint64_t name_offset = position + 2;
            uint64_t name_size = close_offset - 1 - name_offset;
            bool is_letter = model_is_lower(byte) || model_is_upper(byte);
            bool is_punctuation = (byte >= 33 && byte <= 47) || (byte >= 58 && byte <= 64) || (byte >= 91 && byte <= 96) ||
                                  (byte >= 123 && byte <= 126);
            if (model_class_name_equals(pattern, name_offset, name_size, "alnum")) {
                if (is_letter || model_is_digit(byte)) is_member = true;
            } else if (model_class_name_equals(pattern, name_offset, name_size, "alpha")) {
                if (is_letter) is_member = true;
            } else if (model_class_name_equals(pattern, name_offset, name_size, "blank")) {
                if (byte == ' ' || byte == '\t') is_member = true;
            } else if (model_class_name_equals(pattern, name_offset, name_size, "cntrl")) {
                if (byte < 32 || byte == 127) is_member = true;
            } else if (model_class_name_equals(pattern, name_offset, name_size, "digit")) {
                if (model_is_digit(byte)) is_member = true;
            } else if (model_class_name_equals(pattern, name_offset, name_size, "graph")) {
                if (byte >= 33 && byte <= 126) is_member = true;
            } else if (model_class_name_equals(pattern, name_offset, name_size, "lower")) {
                if (model_is_lower(byte)) is_member = true;
            } else if (model_class_name_equals(pattern, name_offset, name_size, "print")) {
                if (byte >= 32 && byte <= 126) is_member = true;
            } else if (model_class_name_equals(pattern, name_offset, name_size, "punct")) {
                if (is_punctuation) is_member = true;
            } else if (model_class_name_equals(pattern, name_offset, name_size, "space")) {
                if (byte == ' ' || byte == '\t' || byte == '\n' || byte == '\r') is_member = true;
            } else if (model_class_name_equals(pattern, name_offset, name_size, "upper")) {
                if (model_is_upper(byte) || (model->is_case_insensitive && model_is_lower(byte))) is_member = true;
            } else if (model_class_name_equals(pattern, name_offset, name_size, "xdigit")) {
                if (model_is_digit(byte) || (byte >= 'a' && byte <= 'f') || (byte >= 'A' && byte <= 'F')) is_member = true;
            } else {
                return -1;
            }
            range_start = 0;
            position = close_offset + 1;
        } else {
            if (current == byte) is_member = true;
            range_start = current;
            position += 1;
        }
    }
    *end_offset = position + 1;
    return is_member != is_negated ? 1 : 0;
}

// Whether pattern[pattern_offset..] matches text[text_offset..] by trying everything. With
// `is_path_name` a '/' is matched only by a '/' and by "**" between separators.
static bool model_match(Model *model, String pattern, uint64_t pattern_offset, String text, uint64_t text_offset,
                        bool is_path_name) {
    model->step_count += 1;
    if (model->step_count > MODEL_STEP_LIMIT) {
        model->has_given_up = true;
        return false;
    }
    if (pattern_offset == pattern.size) return text_offset == text.size;
    uint8_t first = pattern.data[pattern_offset];
    if (first == '*') {
        uint64_t run_end_offset = pattern_offset;
        while (run_end_offset < pattern.size && pattern.data[run_end_offset] == '*') run_end_offset += 1;
        bool is_spanning = true;
        if (is_path_name) {
            bool is_behind_separator = pattern_offset == 0 || pattern.data[pattern_offset - 1] == '/';
            bool is_before_separator = run_end_offset < pattern.size && pattern.data[run_end_offset] == '/';
            bool is_before_escaped_separator = run_end_offset + 1 < pattern.size && pattern.data[run_end_offset] == '\\' &&
                                               pattern.data[run_end_offset + 1] == '/';
            is_spanning = run_end_offset - pattern_offset >= 2 && is_behind_separator &&
                          (run_end_offset == pattern.size || is_before_separator || is_before_escaped_separator);
            if (is_spanning && is_before_separator &&
                model_match(model, pattern, run_end_offset + 1, text, text_offset, true)) {
                return true;
            }
        }
        for (uint64_t rest_offset = text_offset;; rest_offset += 1) {
            if (model_match(model, pattern, run_end_offset, text, rest_offset, is_path_name)) return true;
            if (rest_offset == text.size) return false;
            if (!is_spanning && text.data[rest_offset] == '/') return false;
        }
    }
    if (text_offset == text.size) return false;
    uint8_t byte = text.data[text_offset];
    if (model->is_case_insensitive && model_is_upper(byte)) byte = (uint8_t)(byte + 32);
    if (first == '\\') {
        if (pattern_offset + 1 == pattern.size || pattern.data[pattern_offset + 1] != byte) return false;
        return model_match(model, pattern, pattern_offset + 2, text, text_offset + 1, is_path_name);
    }
    if (first == '?') {
        if (is_path_name && byte == '/') return false;
        return model_match(model, pattern, pattern_offset + 1, text, text_offset + 1, is_path_name);
    }
    if (first == '[') {
        uint64_t end_offset = 0;
        if (model_bracket(model, pattern, pattern_offset, byte, &end_offset) != 1) return false;
        if (is_path_name && byte == '/') return false;
        return model_match(model, pattern, end_offset, text, text_offset + 1, is_path_name);
    }
    if (model->is_case_insensitive && model_is_upper(first)) first = (uint8_t)(first + 32);
    return first == byte && model_match(model, pattern, pattern_offset + 1, text, text_offset + 1, is_path_name);
}

static bool model_bytes_equal(bool is_case_insensitive, const uint8_t *a, const uint8_t *b, uint64_t size) {
    for (uint64_t offset = 0; offset < size; offset += 1) {
        uint8_t first = a[offset];
        uint8_t second = b[offset];
        if (is_case_insensitive) {
            if (model_is_upper(first)) first = (uint8_t)(first + 32);
            if (model_is_upper(second)) second = (uint8_t)(second + 32);
        }
        if (first != second) return false;
    }
    return true;
}

// `path` is relative to the directory of the pattern's file.
static bool model_pattern_matches(Model *model, const ModelPattern *pattern, String path, bool is_directory) {
    if (pattern->is_directory_only && !is_directory) return false;
    model->step_count = 0;
    if (!pattern->has_separator) {
        uint64_t separator_offset = string_find_last_byte(path, '/');
        String name = separator_offset == INVALID_OFFSET ? path : string_slice(path, separator_offset + 1, path.size);
        return model_match(model, pattern->text, 0, name, 0, false);
    }
    String text = pattern->text;
    if (text.size > 0 && text.data[0] == '/') text = string_slice(text, 1, text.size);
    // git compares the part in front of the first wildcard directly and hands only the rest to its
    // matcher, for which that rest is a whole pattern.
    uint64_t literal_size = 0;
    while (literal_size < text.size && !model_is_special(text.data[literal_size])) literal_size += 1;
    if (path.size < literal_size || !model_bytes_equal(model->is_case_insensitive, text.data, path.data, literal_size))
        return false;
    return model_match(model, string_slice(text, literal_size, text.size), 0, string_slice(path, literal_size, path.size), 0,
                       true);
}

enum struct ModelDecision : uint8_t {
    Undecided,
    Ignored,
    Included,
};

static ModelDecision model_decide(Model *model, String path, bool is_directory) {
    // Files apply from the one nearest to the path outwards, then info/exclude, then the global file.
    bool is_file_done[MODEL_FILE_LIMIT] = {};
    for (;;) {
        uint32_t best_file_index = INVALID_INDEX;
        for (uint32_t file_index = 0; file_index < model->file_count; file_index += 1) {
            const ModelFile *file = &model->files[file_index];
            if (is_file_done[file_index]) continue;
            if (file->kind == ModelFileKind::DirectoryFile && file->directory_path.size > 0) {
                bool is_above_path = path.size > file->directory_path.size + 1 &&
                                     model_bytes_equal(model->is_file_system_case_insensitive, path.data,
                                                       file->directory_path.data, file->directory_path.size) &&
                                     path.data[file->directory_path.size] == '/';
                if (!is_above_path) {
                    is_file_done[file_index] = true;
                    continue;
                }
            }
            if (best_file_index == INVALID_INDEX) {
                best_file_index = file_index;
                continue;
            }
            const ModelFile *best_file = &model->files[best_file_index];
            bool is_nearer = (uint8_t)file->kind > (uint8_t)best_file->kind ||
                             (file->kind == best_file->kind && file->directory_path.size > best_file->directory_path.size);
            if (is_nearer) best_file_index = file_index;
        }
        if (best_file_index == INVALID_INDEX) return ModelDecision::Undecided;
        is_file_done[best_file_index] = true;
        const ModelFile *file = &model->files[best_file_index];
        String path_below_file = path;
        if (file->directory_path.size > 0) path_below_file = string_slice(path, file->directory_path.size + 1, path.size);
        for (uint32_t pattern_index = file->pattern_count; pattern_index > 0; pattern_index -= 1) {
            const ModelPattern *pattern = &model->patterns[file->first_pattern_index + pattern_index - 1];
            if (model_pattern_matches(model, pattern, path_below_file, is_directory)) {
                return pattern->is_negated ? ModelDecision::Included : ModelDecision::Ignored;
            }
        }
    }
}

static bool model_is_path_ignored(Model *model, String path, bool is_directory) {
    for (uint64_t offset = 0; offset < path.size; offset += 1) {
        if (path.data[offset] != '/') continue;
        if (model_decide(model, string_slice(path, 0, offset), true) == ModelDecision::Ignored) return true;
    }
    return model_decide(model, path, is_directory) == ModelDecision::Ignored;
}

struct IgnoreFixture {
    GitFixture git;
    Arena arena;                   // scratch of one test; every test rewinds it to 0 when it starts
    Model *model;
    String work_tree_path;
    String info_exclude_path;
    String global_excludes_path;   // what core.excludesFile of the fixture's repository names
    bool is_file_system_case_insensitive;
};

static const char *fixture_c_path(IgnoreFixture *fixture, String path) {
    return git_fixture_c_path(&fixture->git, path, &fixture->arena);
}

static String work_tree_file_path(IgnoreFixture *fixture, String relative_path) {
    return path_join(fixture->work_tree_path, relative_path, &fixture->arena);
}

static void work_tree_create_directory(IgnoreFixture *fixture, String relative_path) {
    git_fixture_create_directories(&fixture->git, fixture->work_tree_path, relative_path, &fixture->arena);
}

static void work_tree_write_file(IgnoreFixture *fixture, String relative_path, String content) {
    git_fixture_write_file(&fixture->git, work_tree_file_path(fixture, relative_path), content);
}

static void work_tree_remove_file(IgnoreFixture *fixture, String relative_path) {
    unlink(fixture_c_path(fixture, work_tree_file_path(fixture, relative_path)));
}

static IgnoreFixture ignore_fixture_create() {
    IgnoreFixture fixture = {};
    fixture.git = git_fixture_create();
    fixture.arena = arena_create(256 << 20);
    fixture.model = (Model *)memory_reserve(sizeof(Model));
    fixture.model->arena = arena_create(64 << 20);
    Arena *paths = &fixture.git.arena;
    fixture.work_tree_path = path_join(fixture.git.root_path, string_literal("work"), paths);
    fixture.info_exclude_path = path_join(fixture.work_tree_path, string_literal(".git/info/exclude"), paths);
    fixture.global_excludes_path = path_join(fixture.git.root_path, string_literal("global-excludes"), paths);

    StringBuilder arguments = string_builder_create(8192, &fixture.arena);
    string_builder_append(&arguments, string_literal("init -q work"));
    CHECK(git_fixture_run(&fixture.git, fixture.git.root_path, string_builder_string(&arguments), &fixture.arena, 0,
                          nullptr) == 0);
    arguments = string_builder_create(8192, &fixture.arena);
    string_builder_append(&arguments, string_literal("config core.excludesFile "));
    shell_append_quoted(&arguments, fixture.global_excludes_path);
    CHECK(git_fixture_run(&fixture.git, fixture.work_tree_path, string_builder_string(&arguments), &fixture.arena, 0,
                          nullptr) == 0);
    // Names reach git through its standard input exactly as the test wrote them.
    CHECK(git_fixture_run(&fixture.git, fixture.work_tree_path, string_literal("config core.precomposeunicode false"),
                          &fixture.arena, 0, nullptr) == 0);

    work_tree_write_file(&fixture, string_literal("case-probe"), string_literal("x"));
    struct stat status;
    fixture.is_file_system_case_insensitive =
        lstat(fixture_c_path(&fixture, work_tree_file_path(&fixture, string_literal("CASE-PROBE"))), &status) == 0;
    work_tree_remove_file(&fixture, string_literal("case-probe"));
    fixture.model->is_file_system_case_insensitive = fixture.is_file_system_case_insensitive;
    return fixture;
}

static void ignore_fixture_destroy(IgnoreFixture *fixture) {
    arena_destroy(&fixture->model->arena);
    memory_release((uint8_t *)fixture->model, sizeof(Model));
    arena_destroy(&fixture->arena);
    git_fixture_destroy(&fixture->git);
}

static GitIgnore ignore_create(const IgnoreFixture *fixture, bool is_case_insensitive) {
    GitIgnore ignore = {};
    git_ignore_create(&ignore, fixture->work_tree_path, fixture->info_exclude_path, fixture->global_excludes_path,
                      is_case_insensitive);
    return ignore;
}

// What `git check-ignore` says about each of `paths`, which are relative to the work tree. A path is
// ignored when a pattern decided for it and that pattern does not begin with "!".
static void git_check_ignore(IgnoreFixture *fixture, const String *paths, uint32_t path_count, bool is_case_insensitive,
                             bool *is_ignored) {
    uint64_t input_size = 0;
    for (uint32_t path_index = 0; path_index < path_count; path_index += 1) input_size += paths[path_index].size + 1;
    StringBuilder input = string_builder_create(input_size, &fixture->arena);
    for (uint32_t path_index = 0; path_index < path_count; path_index += 1) {
        string_builder_append(&input, paths[path_index]);
        string_builder_append_byte(&input, 0);
    }
    String input_path = path_join(fixture->git.root_path, string_literal("check-ignore-input"), &fixture->arena);
    git_fixture_write_file(&fixture->git, input_path, string_builder_string(&input));

    StringBuilder arguments = string_builder_create(8192, &fixture->arena);
    string_builder_append(&arguments, is_case_insensitive ? string_literal("-c core.ignorecase=true")
                                                          : string_literal("-c core.ignorecase=false"));
    string_builder_append(&arguments, string_literal(" check-ignore --no-index -v -n -z --stdin < "));
    shell_append_quoted(&arguments, input_path);
    String output = {};
    // The exit status is 1 when no path is ignored.
    // A record holds the path, the path of a pattern file that lies beside or above it, and a pattern line.
    int32_t status = git_fixture_run(&fixture->git, fixture->work_tree_path, string_builder_string(&arguments),
                                     &fixture->arena, input_size * 3 + (uint64_t)path_count * 512 + 65536, &output);
    CHECK(status == 0 || status == 1);

    // Each record is: source, line number, pattern, path, every one followed by a zero byte.
    uint64_t offset = 0;
    uint32_t record_count = 0;
    while (offset < output.size && record_count < path_count) {
        String fields[4] = {};
        bool is_complete = true;
        for (uint32_t field_index = 0; field_index < 4; field_index += 1) {
            uint64_t end_offset = string_find_byte(output, 0, offset);
            if (end_offset == INVALID_OFFSET) {
                is_complete = false;
                break;
            }
            fields[field_index] = string_slice(output, offset, end_offset);
            offset = end_offset + 1;
        }
        if (!is_complete) break;
        if (!string_equals(fields[3], paths[record_count])) break;
        is_ignored[record_count] = fields[2].size > 0 && fields[2].data[0] != '!';
        record_count += 1;
    }
    CHECK(record_count == path_count && offset == output.size);
}

struct RuleSet {
    const char *patterns;
    // Paths separated by '|'. In front of each: '+' when it is ignored, '-' when it is not. Behind it:
    // '/' for a directory, '@' for a symbolic link to a directory.
    const char *queries;
    bool is_case_insensitive;
};

static const RuleSet RULE_SETS[] = {
    // A pattern without a slash matches at every depth; an ignored directory hides what is below it.
    {"foo\n", "+foo|+a/foo|+a/b/foo|-foox|-xfoo|+d/foo/|+foo/bar|-bar/x", false},
    // A slash at the beginning or in the middle anchors the pattern to the directory of its file.
    {"a/foo\n", "+a/foo|-foo|-b/a/foo|-x/a/foo|-a/b/foo", false},
    {"/foo\n", "+foo|-a/foo|+foo/x|-a/b/foo", false},
    {"doc/frotz/\n", "+doc/frotz/|-a/doc/frotz/|-b/doc/frotz", false},
    // A trailing slash matches directories only, and never a symbolic link.
    {"frotz/\n", "+frotz/|+a/frotz/|-b/frotz|-link@|+frotz/x", false},
    {"link/\nlonk\n", "-link@|+lonk@", false},
    {"*/\n", "+d/|-f|-l@|+d/f", false},
    {"**/\n", "+d/|-f|+d/e/", false},
    // Leading "**/".
    {"**/foo\n", "+foo|+a/foo|+a/b/foo|-afoo|-foo2", false},
    {"**/foo/bar\n", "+foo/bar|+a/foo/bar|+a/b/foo/bar|-bar|-a/bar|-foo/x/bar", false},
    // Trailing "/**".
    {"abc/**\n", "+abc/x|+abc/x/y|-abc/|-x/abc/y|-abcd", false},
    {"a/**/\n", "+a/d/|-a/f|-a/", false},
    // "/**/" matches zero or more directories.
    {"a/**/b\n", "+a/b|+a/x/b|+a/x/y/b|-a/xb|-b|-c/a/b|-a/b2", false},
    {"a/**/b/**/c\n", "+a/b/c|+a/x/b/c|+a/b/y/c|+a/x/b/y/z/c|-a/c|-a/b/cc", false},
    // Other runs of asterisks are plain asterisks.
    {"a**b\n", "+ab|+axb|+axyb|-a/b|+d/axb|-ba", false},
    {"x/a**b\n", "+x/ab|+x/axyb|-x/a/b|-x/a/yb", false},
    {"x/**a\n", "+x/a|+x/ba|-x/b/a", false},
    {"***\n", "+a|+b/c", false},
    {"/**\n", "+a|+b/c", false},
    // "*" and "?" never match a slash.
    {"a/*\n!a/b\n", "+a/x|-a/b/|-a/b/c|+a/x/y", false},
    {"x/a?b\n", "+x/axb|-x/a/b|-x/ab|-x/axxb", false},
    {"a?b\n", "+axb|+d/a-b|-ab|-a/b", false},
    {"*.o\n", "+a.o|+.o|+d/b.o|-a.oo|-o", false},
    {"a*\n", "+a|+ab|+abc|-ba|+d/ab", false},
    {"*a*b*\n", "+ab|+xaxbx|-ba|+aab|-a", false},
    // Bracket expressions: sets, ranges, negation, classes, and the places where ']' and '-' are ordinary.
    {"[abc].txt\n", "+a.txt|+b.txt|-d.txt|-ab.txt|-.txt", false},
    {"[a-c]x\n[!a-c]y\n[^a-c]z\n", "+ax|+cx|-dx|+dy|-ay|+dz|-bz", false},
    {"[[:digit:]]f\n[[:alpha:][:digit:]]g\n", "+1f|-af|+ag|+7g|--g", false},
    {"[]]x\n[!]]y\n", "+]x|-ax|+ay|-]y", false},
    {"[a\\]]x\n[\\a\\-c]y\n", "+ax|+]x|-\\x|+ay|+-y|+cy|-by", false},
    {"x[a-]\nx[-a]y\n", "+xa|+x-|-xb|+x-y|+xay|-xby", false},
    {"[a-c-e]k\n", "+ak|+bk|+ck|+-k|+ek|-dk", false},
    {"[[:alpha:]\n[a\nx[\n", "-a|-[a|-x[|-[|-[[:alpha:]", false},
    {"[[:nope:]]x\n[[:alpha:]y\n", "-ax|-[x|-:x|-ay", false},
    {"[[:]x\n[[:a]y\n", "+[x|+:x|-ax|+[y|+:y|+ay|-by", false},
    {"[a/b]\n", "+a|+b|-x/a|-/", false},
    {"x/[!a]\n", "+x/b|-x/a|+x/b/c|-x/bb", false},
    {"x[a-z/]y\n", "+xcy|-x/y|-d/xcy", false},
    // Backslash escapes.
    {"\\#x\n\\!y\n", "+#x|+!y|-x|-y", false},
    {"a\\*b\na\\?\n\\[a]\n", "+a*b|-axb|+a?|-ab|+[a]|-a", false},
    {"foo\\\n", "-foo|-foo\\", false},
    {"a\\\\b\n\\a\\b\n", "+a\\b|+ab", false},
    {"a\\/b\n", "+a/b|-d/a/b", false},
    // Trailing spaces are dropped unless a backslash protects them; other spaces count.
    {"foo  \nbar\\ \nbaz\\  \n lead\nmid dle\n", "+foo|-foo  |+bar |-bar|+baz |-baz  |-baz|+ lead|-lead|+mid dle", false},
    {"tab\t\n", "+tab\t|-tab", false},
    // Comments, blank lines, line terminators, the byte order mark.
    {"# c\n\n#x\nfoo\n", "+foo|-#x|-# c", false},
    {"foo\r\nbar\r\nba\rz\n", "+foo|+bar|-foo\r|+ba\rz", false},
    {"\xEF\xBB\xBF"
     "foo\nbar",
     "+foo|+bar", false},
    {"\xEF\xBB\xBF#foo\nbar\n", "-foo|-#foo|+bar", false},
    // Negation, and the order of lines.
    {"*.o\n!keep.o\n", "+a.o|-keep.o|-d/keep.o|+d/x.o", false},
    {"foo\n!foo\n", "-foo", false},
    {"!foo\nfoo\n", "+foo", false},
    {"!!x\n\\!!y\n", "-x|-!x|+!!y", false},
    // What is below an ignored directory cannot be included again.
    {"d/\n!d/keep\n!keep\n", "+d/|+d/keep|+d/e/keep|-keep", false},
    {"/*\n!/foo\n/foo/*\n!/foo/bar\n", "+x|-foo/|+foo/x|-foo/bar/|-foo/bar/y", false},
    {"*\n!*/\n", "-d/|+f|+d/f|-d/e/", false},
    // Patterns that match nothing.
    {"/\n!\n//\n!/\n \n", "-a|-d/|- ", false},
    // Where git departs from its documentation.
    {"ab**/c\n", "+abc|+abx/c|+ab/c|+abx/y/c|-xabc|-ab", false},
    {"/z**\n", "+z|+zz|+zz/k|-a/z", false},
    // Comparison ignoring case.
    {"Foo\n*.TXT\nd/Bar\n[a-c]x\n", "+foo|+FOO|+a.txt|+A.Txt|+d/bar|+D/BAR|+Ax|+cX|-dx", true},
    {"Foo\n*.TXT\nd/Bar\n", "-foo|+Foo|-a.txt|+a.TXT|-d/bar|+d/Bar", false},
    {"\\Abc\n[A]x\n[A-C]y\n[[:upper:]]u\ne\\a\n", "-Abc|-abc|-ax|-Ax|+ay|+By|+Ku|+ku|+ea|+EA", true},
    {"\\Abc\n[A]x\n[[:upper:]]u\n", "+Abc|-abc|-ax|+Ax|+Ku|-ku", false},
};

constexpr uint32_t RULE_QUERY_LIMIT = 2048;

// Every rule of gitignore(5), each with paths that it decides. The expectations are checked three
// times: against git_ignore, against the model, and against the git program.
static void test_rules(IgnoreFixture *fixture) {
    arena_rewind(&fixture->arena, 0);
    String *paths = arena_allocate_array<String>(&fixture->arena, RULE_QUERY_LIMIT);
    bool *is_directory = arena_allocate_array<bool>(&fixture->arena, RULE_QUERY_LIMIT);
    bool *is_expected_ignored = arena_allocate_array<bool>(&fixture->arena, RULE_QUERY_LIMIT);
    bool *is_ignored_by_git = arena_allocate_array<bool>(&fixture->arena, RULE_QUERY_LIMIT);
    uint32_t *rule_set_of_query = arena_allocate_array<uint32_t>(&fixture->arena, RULE_QUERY_LIMIT);
    uint32_t query_count = 0;
    uint32_t rule_set_count = sizeof(RULE_SETS) / sizeof(RULE_SETS[0]);

    for (uint32_t rule_set_index = 0; rule_set_index < rule_set_count; rule_set_index += 1) {
        const RuleSet *rule_set = &RULE_SETS[rule_set_index];
        StringBuilder directory = string_builder_create(32, &fixture->arena);
        string_builder_append(&directory, string_literal("rule"));
        string_builder_append_uint64(&directory, rule_set_index);
        String directory_path = string_builder_string(&directory);
        work_tree_create_directory(fixture, directory_path);
        work_tree_write_file(fixture, path_join(directory_path, string_literal(".gitignore"), &fixture->arena),
                             string_from_c_string(rule_set->patterns));

        String queries = string_from_c_string(rule_set->queries);
        uint64_t offset = 0;
        while (offset < queries.size) {
            uint64_t end_offset = string_find_byte(queries, '|', offset);
            if (end_offset == INVALID_OFFSET) end_offset = queries.size;
            String query = string_slice(queries, offset, end_offset);
            offset = end_offset + 1;
            ASSERT(query_count < RULE_QUERY_LIMIT && query.size >= 2);
            is_expected_ignored[query_count] = query.data[0] == '+';
            uint8_t kind = query.data[query.size - 1];
            String relative_path = string_slice(query, 1, kind == '/' || kind == '@' ? query.size - 1 : query.size);
            String path = path_join(directory_path, relative_path, &fixture->arena);
            is_directory[query_count] = kind == '/';
            if (kind == '/') work_tree_create_directory(fixture, path);
            if (kind == '@') {
                work_tree_create_directory(fixture, path_directory(path));
                CHECK(symlink(".", fixture_c_path(fixture, work_tree_file_path(fixture, path))) == 0);
            }
            paths[query_count] = path;
            rule_set_of_query[query_count] = rule_set_index;
            query_count += 1;
        }
    }

    for (uint32_t pass = 0; pass < 2; pass += 1) {
        bool is_case_insensitive = pass == 1;
        git_check_ignore(fixture, paths, query_count, is_case_insensitive, is_ignored_by_git);
        GitIgnore ignore = ignore_create(fixture, is_case_insensitive);
        for (uint32_t query_index = 0; query_index < query_count; query_index += 1) {
            const RuleSet *rule_set = &RULE_SETS[rule_set_of_query[query_index]];
            if (rule_set->is_case_insensitive != is_case_insensitive) continue;
            String path = paths[query_index];
            model_reset(fixture->model, is_case_insensitive);
            model_add_file(fixture->model, ModelFileKind::DirectoryFile,
                           string_slice(path, 0, string_find_byte(path, '/', 0)), string_from_c_string(rule_set->patterns));
            bool is_ignored = git_ignore_is_path_ignored(&ignore, path, is_directory[query_index]);
            bool is_ignored_by_model = model_is_path_ignored(fixture->model, path, is_directory[query_index]);
            bool is_as_expected = is_ignored == is_expected_ignored[query_index] &&
                                  is_ignored_by_model == is_expected_ignored[query_index] &&
                                  is_ignored_by_git[query_index] == is_expected_ignored[query_index];
            CHECK(is_as_expected);
            if (!is_as_expected) {
                fprintf(stderr, "rule set %u, path '", rule_set_of_query[query_index]);
                test_print_bytes(path);
                fprintf(stderr, "': expected %d, git_ignore %d, model %d, git %d\n", is_expected_ignored[query_index],
                        is_ignored, is_ignored_by_model, is_ignored_by_git[query_index]);
            }
        }
        CHECK(!ignore.is_truncated && ignore.depth == 0 && ignore.directory_path_size == 0);
        git_ignore_destroy(&ignore);
    }
}

// Random pattern files and paths over a small alphabet, so that patterns meet paths often.

constexpr uint32_t SCENARIO_FILE_LIMIT = 8;
constexpr uint32_t SCENARIO_QUERY_LIMIT = 48;

struct ScenarioFile {
    ModelFileKind kind;
    String directory_path;   // of a DirectoryFile, relative to the directory of the scenario; empty for that directory
    String content;
};

struct Scenario {
    ScenarioFile files[SCENARIO_FILE_LIMIT];
    uint32_t file_count;
    String paths[SCENARIO_QUERY_LIMIT];   // relative to the directory of the scenario
    bool is_directory[SCENARIO_QUERY_LIMIT];
    uint32_t query_count;
};

static uint32_t random_below(uint64_t *random_state, uint32_t limit) {
    return (uint32_t)(random_next(random_state) % limit);
}

static bool random_chance(uint64_t *random_state, uint32_t percent) {
    return random_below(random_state, 100) < percent;
}

static void random_append_name(StringBuilder *builder, uint64_t *random_state) {
    static const char NAME_BYTES[] = "aaaaaabbbbbAAB..--]*?[\\ !#^:";
    for (;;) {
        uint64_t size_before = builder->size;
        uint32_t roll = random_below(random_state, 100);
        uint32_t size = roll < 50 ? 1 : (roll < 85 ? 2 : 3);
        for (uint32_t index = 0; index < size; index += 1) {
            string_builder_append_byte(builder, (uint8_t)NAME_BYTES[random_below(random_state, sizeof(NAME_BYTES) - 1)]);
        }
        String name = {builder->data + size_before, builder->size - size_before};
        if (!string_equals(name, string_literal(".")) && !string_equals(name, string_literal(".."))) return;
        builder->size = size_before;
    }
}

static uint32_t path_depth(String path) {
    uint32_t depth = 1;
    for (uint64_t offset = 0; offset < path.size; offset += 1) {
        if (path.data[offset] == '/') depth += 1;
    }
    return depth;
}

// Often a sibling, a child or the parent of a path the scenario already has.
static String random_path(uint64_t *random_state, const Scenario *scenario, Arena *arena) {
    StringBuilder builder = string_builder_create(64, arena);
    String other = {};
    if (scenario->query_count > 0 && random_chance(random_state, 45)) {
        other = scenario->paths[random_below(random_state, scenario->query_count)];
    }
    uint32_t roll = random_below(random_state, 3);
    if (other.size > 0 && roll == 0 && path_depth(other) < 5) {
        string_builder_append(&builder, other);
        string_builder_append_byte(&builder, '/');
        random_append_name(&builder, random_state);
    } else if (other.size > 0 && roll == 1 && path_directory(other).size > 0) {
        string_builder_append(&builder, path_directory(other));
    } else if (other.size > 0) {
        if (path_directory(other).size > 0) {
            string_builder_append(&builder, path_directory(other));
            string_builder_append_byte(&builder, '/');
        }
        random_append_name(&builder, random_state);
    } else {
        uint32_t depth_roll = random_below(random_state, 100);
        uint32_t depth = depth_roll < 30 ? 1 : (depth_roll < 65 ? 2 : (depth_roll < 90 ? 3 : 4));
        for (uint32_t index = 0; index < depth; index += 1) {
            if (index > 0) string_builder_append_byte(&builder, '/');
            random_append_name(&builder, random_state);
        }
    }
    return string_builder_string(&builder);
}

static const char *const PATTERN_TOKENS[] = {
    "a",
    "a",
    "a",
    "b",
    "b",
    "A",
    "B",
    ".",
    "-",
    "ab",
    "*",
    "*",
    "*",
    "?",
    "?",
    "**",
    "/",
    "/",
    "/",
    "**/",
    "/**",
    "/**/",
    "*/",
    "/*",
    "[ab]",
    "[!a]",
    "[^b]",
    "[a-b]",
    "[A-B]",
    "[!a-b]",
    "[]a]",
    "[a-]",
    "[-a]",
    "[a\\]]",
    "[\\a]",
    "[a/b]",
    "[.-b]",
    "[[:alpha:]]",
    "[[:upper:]]",
    "[[:lower:]]",
    "[[:digit:].]",
    "[![:alpha:]]",
    "[[:punct:]]",
    "[[:alnum:]-]",
    "[[:alpha:]",
    "[[:nope:]]",
    "[a",
    "[",
    "]",
    "[]",
    "[!]",
    "[[:]",
    "[[:a]",
    "\\a",
    "\\A",
    "\\*",
    "\\?",
    "\\[",
    "\\\\",
    "\\/",
    "\\ ",
    "\\!",
    "\\#",
    "\\-",
    " ",
    "!",
    "#",
    "^",
    ":",
};

// One pattern line without its terminator: tokens strung together, or a path of the scenario with
// some of it replaced by wildcards, so that it matches more often than chance would have it.
static void random_append_pattern(StringBuilder *line, uint64_t *random_state, const Scenario *scenario,
                                  String directory_path) {
    static const char RAW_BYTES[] = "ab*?[]!-/\\ #^:.A";
    static const char *const REPLACEMENTS[] = {"*", "?", "[ab]", "**", "", "[!a]", "[a-b]", "[[:alpha:]]"};
    if (random_chance(random_state, 8)) {
        uint32_t size = 1 + random_below(random_state, 8);
        for (uint32_t index = 0; index < size; index += 1) {
            string_builder_append_byte(line, (uint8_t)RAW_BYTES[random_below(random_state, sizeof(RAW_BYTES) - 1)]);
        }
        return;
    }
    if (random_chance(random_state, 20)) string_builder_append_byte(line, '!');
    if (scenario->query_count > 0 && random_chance(random_state, 45)) {
        String path = scenario->paths[random_below(random_state, scenario->query_count)];
        if (directory_path.size > 0 && path.size > directory_path.size + 1 && string_starts_with(path, directory_path) &&
            path.data[directory_path.size] == '/') {
            path = string_slice(path, directory_path.size + 1, path.size);
        }
        uint32_t part_roll = random_below(random_state, 4);
        if (part_roll == 1) path = path_file_name(path);
        if (part_roll == 2) {
            uint64_t separator_offset = string_find_byte(path, '/', random_below(random_state, (uint32_t)path.size));
            if (separator_offset != INVALID_OFFSET) path = string_slice(path, separator_offset + 1, path.size);
        }
        if (part_roll == 3 && path_directory(path).size > 0) path = path_directory(path);

        uint32_t prefix_roll = random_below(random_state, 100);
        if (prefix_roll < 12) string_builder_append_byte(line, '/');
        if (prefix_roll >= 12 && prefix_roll < 22) string_builder_append(line, string_literal("**/"));
        if (prefix_roll >= 22 && prefix_roll < 27) string_builder_append(line, string_literal("*/"));
        bool should_escape = random_chance(random_state, 50);
        uint64_t replaced_offset =
            random_chance(random_state, 40) ? random_below(random_state, (uint32_t)path.size) : INVALID_OFFSET;
        for (uint64_t offset = 0; offset < path.size; offset += 1) {
            uint8_t byte = path.data[offset];
            if (offset == replaced_offset) {
                string_builder_append(line, string_from_c_string(REPLACEMENTS[random_below(random_state, 8)]));
                continue;
            }
            if (should_escape && memchr("*?[]\\!# ", byte, 8) != nullptr) string_builder_append_byte(line, '\\');
            string_builder_append_byte(line, byte);
        }
        uint32_t suffix_roll = random_below(random_state, 100);
        if (suffix_roll < 12) string_builder_append_byte(line, '/');
        if (suffix_roll >= 12 && suffix_roll < 17) string_builder_append(line, string_literal("/**"));
        if (suffix_roll >= 17 && suffix_roll < 22) string_builder_append(line, string_literal("/*"));
    } else {
        if (random_chance(random_state, 15)) string_builder_append_byte(line, '/');
        uint32_t token_count = 1 + random_below(random_state, 5);
        for (uint32_t index = 0; index < token_count; index += 1) {
            uint32_t token_index = random_below(random_state, sizeof(PATTERN_TOKENS) / sizeof(PATTERN_TOKENS[0]));
            string_builder_append(line, string_from_c_string(PATTERN_TOKENS[token_index]));
        }
        if (random_chance(random_state, 15)) string_builder_append_byte(line, '/');
    }
    if (random_chance(random_state, 4))
        string_builder_append(line, random_chance(random_state, 50) ? string_literal(" ") : string_literal("  "));
    if (random_chance(random_state, 2)) string_builder_append_byte(line, '\\');
    if (random_chance(random_state, 3)) string_builder_append_byte(line, '\r');
}

// The content of a pattern file with up to `line_limit` lines for the directory `directory_path` of the scenario.
static String random_pattern_file(uint64_t *random_state, const Scenario *scenario, String directory_path,
                                  uint32_t line_limit, Arena *arena) {
    StringBuilder content = string_builder_create(1024, arena);
    if (random_chance(random_state, 3)) string_builder_append(&content, string_literal("\xEF\xBB\xBF"));
    uint32_t line_count = 1 + random_below(random_state, line_limit);
    for (uint32_t line_index = 0; line_index < line_count; line_index += 1) {
        uint32_t roll = random_below(random_state, 100);
        if (roll < 4) {
            string_builder_append_byte(&content, '\n');
        } else if (roll < 7) {
            string_builder_append(&content, string_literal("#a\n"));
        } else {
            random_append_pattern(&content, random_state, scenario, directory_path);
            if (line_index + 1 < line_count || !random_chance(random_state, 15)) string_builder_append_byte(&content, '\n');
        }
    }
    return string_builder_string(&content);
}

static void scenario_add_file(Scenario *scenario, ModelFileKind kind, String directory_path, String content) {
    ASSERT(scenario->file_count < SCENARIO_FILE_LIMIT);
    scenario->files[scenario->file_count] = {kind, directory_path, content};
    scenario->file_count += 1;
}

static void scenario_generate(Scenario *scenario, uint64_t *random_state, uint32_t query_count, bool has_repository_files,
                              Arena *arena) {
    *scenario = {};
    ASSERT(query_count <= SCENARIO_QUERY_LIMIT);
    for (uint32_t query_index = 0; query_index < query_count; query_index += 1) {
        scenario->paths[query_index] = random_path(random_state, scenario, arena);
        scenario->is_directory[query_index] = random_chance(random_state, 30);
        scenario->query_count += 1;
    }
    if (random_chance(random_state, 85)) {
        scenario_add_file(scenario, ModelFileKind::DirectoryFile, String{},
                          random_pattern_file(random_state, scenario, String{}, 5, arena));
    }
    uint32_t nested_file_count = random_below(random_state, 3);
    for (uint32_t nested_file_index = 0; nested_file_index < nested_file_count; nested_file_index += 1) {
        String path = scenario->paths[random_below(random_state, query_count)];
        uint64_t separator_offset = string_find_byte(path, '/', random_below(random_state, (uint32_t)path.size));
        if (separator_offset == INVALID_OFFSET) continue;
        String directory_path = string_slice(path, 0, separator_offset);
        // On a file system that ignores case, two directories that differ in case only are one.
        bool is_known = false;
        for (uint32_t file_index = 0; file_index < scenario->file_count; file_index += 1) {
            if (string_equals_ignoring_ascii_case(scenario->files[file_index].directory_path, directory_path))
                is_known = true;
        }
        if (is_known) continue;
        scenario_add_file(scenario, ModelFileKind::DirectoryFile, directory_path,
                          random_pattern_file(random_state, scenario, directory_path, 3, arena));
    }
    if (has_repository_files && random_chance(random_state, 45)) {
        scenario_add_file(scenario, ModelFileKind::InfoExclude, String{},
                          random_pattern_file(random_state, scenario, String{}, 3, arena));
    }
    if (has_repository_files && random_chance(random_state, 45)) {
        scenario_add_file(scenario, ModelFileKind::GlobalExcludes, String{},
                          random_pattern_file(random_state, scenario, String{}, 3, arena));
    }
}

static void scenario_print(const Scenario *scenario) {
    static const char *const KIND_NAMES[] = {"global excludes", "info/exclude", ".gitignore"};
    for (uint32_t file_index = 0; file_index < scenario->file_count; file_index += 1) {
        const ScenarioFile *file = &scenario->files[file_index];
        fprintf(stderr, "  %s in '", KIND_NAMES[(uint8_t)file->kind]);
        test_print_bytes(file->directory_path);
        fprintf(stderr, "': '");
        test_print_bytes(file->content);
        fprintf(stderr, "'\n");
    }
}

// Thousands of random pattern files and paths, decided by git_ignore and by the model. The directory
// of each scenario is the work tree, so its info/exclude and global excludes file meet the
// .gitignore files with nothing in between.
static void test_random_patterns_against_model(IgnoreFixture *fixture) {
    uint64_t seed = 0x1D0C5EED0001ull;
    uint64_t random_state = seed;
    uint32_t round_count = memory_is_guarded() ? 300 : 4000;
    Arena *arena = &fixture->arena;
    arena_rewind(arena, 0);
    String work_tree_path = path_join(fixture->git.root_path, string_literal("model-work"), arena);
    String info_exclude_path = path_join(fixture->git.root_path, string_literal("model-info-exclude"), arena);
    String global_excludes_path = path_join(fixture->git.root_path, string_literal("model-global-excludes"), arena);
    git_fixture_create_directories(&fixture->git, work_tree_path, String{}, arena);
    uint64_t used_size_before_rounds = arena->used_size;
    uint64_t decision_count = 0;
    uint64_t ignored_count = 0;

    for (uint32_t round = 0; round < round_count; round += 1) {
        arena_rewind(arena, used_size_before_rounds);
        Scenario *scenario = arena_allocate_array<Scenario>(arena, 1);
        scenario_generate(scenario, &random_state, 32, true, arena);
        String info_exclude_content = {};
        String global_excludes_content = {};
        for (uint32_t file_index = 0; file_index < scenario->file_count; file_index += 1) {
            const ScenarioFile *file = &scenario->files[file_index];
            if (file->kind == ModelFileKind::InfoExclude) info_exclude_content = file->content;
            if (file->kind == ModelFileKind::GlobalExcludes) global_excludes_content = file->content;
            if (file->kind != ModelFileKind::DirectoryFile) continue;
            git_fixture_create_directories(&fixture->git, work_tree_path, file->directory_path, arena);
            String directory_path = path_join(work_tree_path, file->directory_path, arena);
            git_fixture_write_file(&fixture->git, path_join(directory_path, string_literal(".gitignore"), arena),
                                   file->content);
        }
        git_fixture_write_file(&fixture->git, info_exclude_path, info_exclude_content);
        git_fixture_write_file(&fixture->git, global_excludes_path, global_excludes_content);

        for (uint32_t pass = 0; pass < 2; pass += 1) {
            bool is_case_insensitive = pass == 1;
            model_reset(fixture->model, is_case_insensitive);
            for (uint32_t file_index = 0; file_index < scenario->file_count; file_index += 1) {
                const ScenarioFile *file = &scenario->files[file_index];
                model_add_file(fixture->model, file->kind, file->directory_path, file->content);
            }
            GitIgnore ignore = {};
            git_ignore_create(&ignore, work_tree_path, info_exclude_path, global_excludes_path, is_case_insensitive);
            uint64_t pattern_count = ignore.patterns.count;
            uint64_t arena_used_size = ignore.arena.used_size;
            for (uint32_t query_index = 0; query_index < scenario->query_count; query_index += 1) {
                String path = scenario->paths[query_index];
                bool is_directory = scenario->is_directory[query_index];
                bool is_ignored_by_model = model_is_path_ignored(fixture->model, path, is_directory);
                bool is_ignored = git_ignore_is_path_ignored(&ignore, path, is_directory);
                decision_count += 1;
                if (is_ignored) ignored_count += 1;
                CHECK(is_ignored == is_ignored_by_model);
                if (is_ignored != is_ignored_by_model) {
                    fprintf(stderr, "seed %llx, round %u, case-insensitive %d, path '", (unsigned long long)seed, round,
                            is_case_insensitive);
                    test_print_bytes(path);
                    fprintf(stderr, "' (directory %d): git_ignore %d, model %d\n", is_directory, is_ignored,
                            is_ignored_by_model);
                    scenario_print(scenario);
                }
            }
            CHECK(!fixture->model->has_given_up);
            CHECK(ignore.depth == 0 && ignore.directory_path_size == 0 && !ignore.is_truncated);
            CHECK(ignore.patterns.count == pattern_count && ignore.arena.used_size == arena_used_size);
            git_ignore_destroy(&ignore);
        }

        for (uint32_t file_index = 0; file_index < scenario->file_count; file_index += 1) {
            const ScenarioFile *file = &scenario->files[file_index];
            if (file->kind != ModelFileKind::DirectoryFile) continue;
            String directory_path = path_join(work_tree_path, file->directory_path, arena);
            unlink(fixture_c_path(fixture, path_join(directory_path, string_literal(".gitignore"), arena)));
        }
    }
    printf("git_ignore: %llu random decisions against the model, %llu of them ignored\n", (unsigned long long)decision_count,
           (unsigned long long)ignored_count);
}

// path_join for two paths relative to the work tree, either of which may be empty.
static String relative_path_join(String directory_path, String path, Arena *arena) {
    if (directory_path.size == 0) return path;
    if (path.size == 0) return directory_path;
    return path_join(directory_path, path, arena);
}

static bool path_is_below_ignoring_case(String directory_path, String path) {
    return path.size > directory_path.size && path.data[directory_path.size] == '/' &&
           string_equals_ignoring_ascii_case(string_slice(path, 0, directory_path.size), directory_path);
}

constexpr uint32_t GIT_ROUND_SET_COUNT = 24;
constexpr uint32_t GIT_ROUND_QUERY_COUNT = 30;

// What one round of test_random_patterns_against_git puts into the work tree.
struct GitRound {
    Scenario scenarios[GIT_ROUND_SET_COUNT];
    String set_directory_paths[GIT_ROUND_SET_COUNT];
    ScenarioFile repository_files[3];   // the global excludes file, info/exclude, the .gitignore of the work tree
    uint32_t repository_file_count;
    String paths[GIT_ROUND_SET_COUNT * GIT_ROUND_QUERY_COUNT];   // relative to the work tree
    bool is_directory[GIT_ROUND_SET_COUNT * GIT_ROUND_QUERY_COUNT];
    bool is_ignored_by_git[GIT_ROUND_SET_COUNT * GIT_ROUND_QUERY_COUNT];
};

// Makes some paths of a scenario directories, files or symbolic links. git refuses a path that
// leads through a symbolic link, and nothing can lie below a file, so those two are made only where
// no other path and no .gitignore of the scenario lies below.
static void scenario_create_entries(IgnoreFixture *fixture, const Scenario *scenario, String set_directory_path,
                                    uint64_t *random_state) {
    Arena *arena = &fixture->arena;
    String base_path = work_tree_file_path(fixture, set_directory_path);
    for (uint32_t query_index = 0; query_index < scenario->query_count; query_index += 1) {
        String path = scenario->paths[query_index];
        uint32_t roll = random_below(random_state, 100);
        if (roll < 15) {
            git_fixture_create_directories(&fixture->git, base_path, path, arena);
            continue;
        }
        if (roll >= 25) continue;
        bool has_entry_below = false;
        for (uint32_t other_index = 0; other_index < scenario->query_count; other_index += 1) {
            if (path_is_below_ignoring_case(path, scenario->paths[other_index])) has_entry_below = true;
        }
        for (uint32_t file_index = 0; file_index < scenario->file_count; file_index += 1) {
            String directory_path = scenario->files[file_index].directory_path;
            if (path_is_below_ignoring_case(path, directory_path) ||
                string_equals_ignoring_ascii_case(path, directory_path)) {
                has_entry_below = true;
            }
        }
        if (has_entry_below) continue;
        if (path_directory(path).size > 0)
            git_fixture_create_directories(&fixture->git, base_path, path_directory(path), arena);
        const char *entry_path = fixture_c_path(fixture, path_join(base_path, path, arena));
        if (roll < 18) {
            symlink(".", entry_path);
        } else if (roll < 20) {
            symlink("nowhere", entry_path);
        } else {
            int32_t descriptor = open(entry_path, O_WRONLY | O_CREAT | O_EXCL, 0644);
            if (descriptor >= 0) close(descriptor);
        }
    }
}

// A pattern line for a pattern file of the work tree that is meant for the scenario in `set_directory_path`.
static void random_append_repository_pattern(StringBuilder *content, uint64_t *random_state, const Scenario *scenario,
                                             String set_directory_path, Arena *arena) {
    StringBuilder line = string_builder_create(256, arena);
    random_append_pattern(&line, random_state, scenario, String{});
    String pattern = string_builder_string(&line);
    uint32_t roll = random_below(random_state, 100);
    if (roll < 40) {
        string_builder_append(content, pattern);
        return;
    }
    if (pattern.size > 0 && pattern.data[0] == '!') {
        string_builder_append_byte(content, '!');
        pattern = string_slice(pattern, 1, pattern.size);
    }
    if (pattern.size > 0 && pattern.data[0] == '/') pattern = string_slice(pattern, 1, pattern.size);
    if (roll < 80) {
        if (roll >= 65) string_builder_append_byte(content, '/');
        string_builder_append(content, set_directory_path);
        string_builder_append_byte(content, '/');
    } else {
        string_builder_append(content, roll < 90 ? string_literal("**/") : string_literal("*/"));
    }
    string_builder_append(content, pattern);
}

static void git_round_print(const GitRound *git_round, uint32_t set_index) {
    static const char *const KIND_NAMES[] = {"global excludes", "info/exclude", ".gitignore of the work tree"};
    for (uint32_t file_index = 0; file_index < git_round->repository_file_count; file_index += 1) {
        const ScenarioFile *file = &git_round->repository_files[file_index];
        fprintf(stderr, "  %s: '", KIND_NAMES[(uint8_t)file->kind]);
        test_print_bytes(file->content);
        fprintf(stderr, "'\n");
    }
    scenario_print(&git_round->scenarios[set_index]);
}

// Many scenarios side by side in one work tree, each in a directory of its own, decided by git, by
// the model and by git_ignore. What a path is, git learns from the file system, so the entries exist.
static void test_random_patterns_against_git(IgnoreFixture *fixture) {
    uint64_t seed = 0x1D0C5EED0002ull;
    uint64_t random_state = seed;
    uint32_t round_count = memory_is_guarded() ? 6 : 60;
    Arena *arena = &fixture->arena;
    arena_rewind(arena, 0);
    uint64_t decision_count = 0;
    uint64_t ignored_count = 0;
    String work_tree_ignore_path = work_tree_file_path(fixture, string_literal(".gitignore"));
    uint64_t used_size_before_rounds = arena->used_size;

    for (uint32_t round = 0; round < round_count; round += 1) {
        arena_rewind(arena, used_size_before_rounds);
        GitRound *git_round = arena_allocate_array<GitRound>(arena, 1);
        uint32_t path_count = 0;
        for (uint32_t set_index = 0; set_index < GIT_ROUND_SET_COUNT; set_index += 1) {
            Scenario *scenario = &git_round->scenarios[set_index];
            scenario_generate(scenario, &random_state, GIT_ROUND_QUERY_COUNT, false, arena);
            StringBuilder name = string_builder_create(32, arena);
            string_builder_append_byte(&name, 'g');
            string_builder_append_uint64(&name, round);
            string_builder_append_byte(&name, '_');
            string_builder_append_uint64(&name, set_index);
            String set_directory_path = string_builder_string(&name);
            git_round->set_directory_paths[set_index] = set_directory_path;
            work_tree_create_directory(fixture, set_directory_path);
            for (uint32_t file_index = 0; file_index < scenario->file_count; file_index += 1) {
                String directory_path =
                    relative_path_join(set_directory_path, scenario->files[file_index].directory_path, arena);
                work_tree_create_directory(fixture, directory_path);
                work_tree_write_file(fixture, path_join(directory_path, string_literal(".gitignore"), arena),
                                     scenario->files[file_index].content);
            }
            scenario_create_entries(fixture, scenario, set_directory_path, &random_state);
            for (uint32_t query_index = 0; query_index < scenario->query_count; query_index += 1) {
                String path = path_join(set_directory_path, scenario->paths[query_index], arena);
                struct stat status;
                git_round->paths[path_count] = path;
                git_round->is_directory[path_count] =
                    lstat(fixture_c_path(fixture, work_tree_file_path(fixture, path)), &status) == 0 &&
                    S_ISDIR(status.st_mode);
                path_count += 1;
            }
        }

        String repository_file_contents[3] = {};
        if (random_chance(&random_state, 60)) {
            for (uint32_t kind_index = 0; kind_index < 3; kind_index += 1) {
                if (!random_chance(&random_state, 50)) continue;
                StringBuilder content = string_builder_create(1024, arena);
                uint32_t line_count = 1 + random_below(&random_state, 3);
                for (uint32_t line_index = 0; line_index < line_count; line_index += 1) {
                    uint32_t set_index = random_below(&random_state, GIT_ROUND_SET_COUNT);
                    random_append_repository_pattern(&content, &random_state, &git_round->scenarios[set_index],
                                                     git_round->set_directory_paths[set_index], arena);
                    string_builder_append_byte(&content, '\n');
                }
                repository_file_contents[kind_index] = string_builder_string(&content);
                git_round->repository_files[git_round->repository_file_count] = {(ModelFileKind)kind_index, String{},
                                                                                 repository_file_contents[kind_index]};
                git_round->repository_file_count += 1;
            }
        }
        git_fixture_write_file(&fixture->git, fixture->global_excludes_path, repository_file_contents[0]);
        git_fixture_write_file(&fixture->git, fixture->info_exclude_path, repository_file_contents[1]);
        git_fixture_write_file(&fixture->git, work_tree_ignore_path, repository_file_contents[2]);

        for (uint32_t pass = 0; pass < 2; pass += 1) {
            bool is_case_insensitive = pass == 1;
            git_check_ignore(fixture, git_round->paths, path_count, is_case_insensitive, git_round->is_ignored_by_git);
            GitIgnore ignore = ignore_create(fixture, is_case_insensitive);
            for (uint32_t path_index = 0; path_index < path_count; path_index += 1) {
                uint32_t set_index = path_index / GIT_ROUND_QUERY_COUNT;
                const Scenario *scenario = &git_round->scenarios[set_index];
                if (path_index % GIT_ROUND_QUERY_COUNT == 0) {
                    model_reset(fixture->model, is_case_insensitive);
                    for (uint32_t file_index = 0; file_index < git_round->repository_file_count; file_index += 1) {
                        const ScenarioFile *file = &git_round->repository_files[file_index];
                        model_add_file(fixture->model, file->kind, String{}, file->content);
                    }
                    for (uint32_t file_index = 0; file_index < scenario->file_count; file_index += 1) {
                        const ScenarioFile *file = &scenario->files[file_index];
                        model_add_file(
                            fixture->model, file->kind,
                            relative_path_join(git_round->set_directory_paths[set_index], file->directory_path, arena),
                            file->content);
                    }
                }
                String path = git_round->paths[path_index];
                bool is_directory = git_round->is_directory[path_index];
                bool is_ignored_by_git = git_round->is_ignored_by_git[path_index];
                bool is_ignored_by_model = model_is_path_ignored(fixture->model, path, is_directory);
                bool is_ignored = git_ignore_is_path_ignored(&ignore, path, is_directory);
                decision_count += 1;
                if (is_ignored_by_git) ignored_count += 1;
                bool is_agreed = is_ignored == is_ignored_by_git && is_ignored_by_model == is_ignored_by_git;
                CHECK(is_agreed);
                if (!is_agreed) {
                    fprintf(stderr, "seed %llx, round %u, case-insensitive %d, path '", (unsigned long long)seed, round,
                            is_case_insensitive);
                    test_print_bytes(path);
                    fprintf(stderr, "' (directory %d): git %d, git_ignore %d, model %d\n", is_directory, is_ignored_by_git,
                            is_ignored, is_ignored_by_model);
                    git_round_print(git_round, set_index);
                }
            }
            CHECK(!fixture->model->has_given_up);
            CHECK(ignore.depth == 0 && ignore.directory_path_size == 0 && !ignore.is_truncated);
            git_ignore_destroy(&ignore);
        }
    }
    git_fixture_write_file(&fixture->git, fixture->global_excludes_path, String{});
    git_fixture_write_file(&fixture->git, fixture->info_exclude_path, String{});
    unlink(fixture_c_path(fixture, work_tree_ignore_path));
    printf("git_ignore: %llu random decisions against git, %llu of them ignored\n", (unsigned long long)decision_count,
           (unsigned long long)ignored_count);
}

// Every character class and the other kinds of bracket expression against every byte a name can hold.
static void test_bracket_expressions_against_git(IgnoreFixture *fixture) {
    static const char *const EXPRESSIONS[] = {
        "[[:alnum:]]",
        "[[:alpha:]]",
        "[[:blank:]]",
        "[[:cntrl:]]",
        "[[:digit:]]",
        "[[:graph:]]",
        "[[:lower:]]",
        "[[:print:]]",
        "[[:punct:]]",
        "[[:space:]]",
        "[[:upper:]]",
        "[[:xdigit:]]",
        "[![:alnum:]]",
        "[^[:space:][:upper:]]",
        "[a-f]",
        "[!a-f]",
        "[A-F0-9]",
        "[--0]",
        "[\\]-a]",
        "[]-a]",
        "[a-\\z]",
        "[\x01-\x1f]",
        "[\x80-\xff]",
        "[!\x80-\xfe]",
        "[z-a]",
        "[%-%]",
        "[a-c-e]",
        "[\xe9\xc9]",
        "[!]]",
        "[^^]",
        "[*?]",
        "?",
        "*",
        "\\[",
        "[B-b]",
        "[b-B]",
        "[[:a[[:a]",
        "[[:alpha:[[:alpha:]",
        "[[:alpha:][[:digit:]]",
        "[[:alpha:][:nope:]]",
        "[[:alpha:]-z]",
        "[a-[:alpha:]]",
        "[[:]",
        "[[:]]",
        "[[::]]",
        "[[=a=]]",
        "[[.a.]]",
        "[\\]",
        "[\\-^]",
        "[!-/]",
        "[a-]",
        "[]-]",
        "[^]-]",
    };
    constexpr uint32_t EXPRESSION_COUNT = sizeof(EXPRESSIONS) / sizeof(EXPRESSIONS[0]);
    constexpr uint32_t BYTE_COUNT = 254;
    Arena *arena = &fixture->arena;
    arena_rewind(arena, 0);
    String *paths = arena_allocate_array<String>(arena, EXPRESSION_COUNT * BYTE_COUNT);
    String *directory_paths = arena_allocate_array<String>(arena, EXPRESSION_COUNT);
    String *contents = arena_allocate_array<String>(arena, EXPRESSION_COUNT);
    bool *is_ignored_by_git = arena_allocate_array<bool>(arena, EXPRESSION_COUNT * BYTE_COUNT);
    uint32_t path_count = 0;

    for (uint32_t expression_index = 0; expression_index < EXPRESSION_COUNT; expression_index += 1) {
        StringBuilder directory = string_builder_create(32, arena);
        string_builder_append(&directory, string_literal("bracket"));
        string_builder_append_uint64(&directory, expression_index);
        directory_paths[expression_index] = string_builder_string(&directory);
        StringBuilder content = string_builder_create(64, arena);
        string_builder_append(&content, string_from_c_string(EXPRESSIONS[expression_index]));
        string_builder_append(&content, string_literal("q\n"));
        contents[expression_index] = string_builder_string(&content);
        work_tree_create_directory(fixture, directory_paths[expression_index]);
        work_tree_write_file(fixture, path_join(directory_paths[expression_index], string_literal(".gitignore"), arena),
                             contents[expression_index]);
        for (uint32_t byte = 1; byte < 256; byte += 1) {
            if (byte == '/') continue;
            StringBuilder path = string_builder_create(48, arena);
            string_builder_append(&path, directory_paths[expression_index]);
            string_builder_append_byte(&path, '/');
            string_builder_append_byte(&path, (uint8_t)byte);
            string_builder_append_byte(&path, 'q');
            paths[path_count] = string_builder_string(&path);
            path_count += 1;
        }
    }
    ASSERT(path_count == EXPRESSION_COUNT * BYTE_COUNT);

    for (uint32_t pass = 0; pass < 2; pass += 1) {
        bool is_case_insensitive = pass == 1;
        git_check_ignore(fixture, paths, path_count, is_case_insensitive, is_ignored_by_git);
        GitIgnore ignore = ignore_create(fixture, is_case_insensitive);
        for (uint32_t path_index = 0; path_index < path_count; path_index += 1) {
            uint32_t expression_index = path_index / BYTE_COUNT;
            if (path_index % BYTE_COUNT == 0) {
                model_reset(fixture->model, is_case_insensitive);
                model_add_file(fixture->model, ModelFileKind::DirectoryFile, directory_paths[expression_index],
                               contents[expression_index]);
            }
            bool is_ignored = git_ignore_is_path_ignored(&ignore, paths[path_index], false);
            bool is_ignored_by_model = model_is_path_ignored(fixture->model, paths[path_index], false);
            bool is_agreed =
                is_ignored == is_ignored_by_git[path_index] && is_ignored_by_model == is_ignored_by_git[path_index];
            CHECK(is_agreed);
            if (!is_agreed) {
                fprintf(stderr, "expression '");
                test_print_bytes(string_from_c_string(EXPRESSIONS[expression_index]));
                fprintf(stderr, "', case-insensitive %d, path '", is_case_insensitive);
                test_print_bytes(paths[path_index]);
                fprintf(stderr, "': git %d, git_ignore %d, model %d\n", is_ignored_by_git[path_index], is_ignored,
                        is_ignored_by_model);
            }
        }
        git_ignore_destroy(&ignore);
    }
}

struct TreeFile {
    ModelFileKind kind;
    const char *directory_path;   // of a DirectoryFile
    const char *content;
};

// Decides the queries (written as in RuleSet) with git_ignore and with git and compares both with
// what the query expects. The pattern files are already in place.
static void check_queries(IgnoreFixture *fixture, const char *queries_text, bool is_case_insensitive) {
    Arena *arena = &fixture->arena;
    constexpr uint32_t QUERY_LIMIT = 256;
    String *paths = arena_allocate_array<String>(arena, QUERY_LIMIT);
    bool *is_directory = arena_allocate_array<bool>(arena, QUERY_LIMIT);
    bool *is_expected_ignored = arena_allocate_array<bool>(arena, QUERY_LIMIT);
    bool *is_ignored_by_git = arena_allocate_array<bool>(arena, QUERY_LIMIT);
    uint32_t query_count = 0;
    String queries = string_from_c_string(queries_text);
    uint64_t offset = 0;
    while (offset < queries.size) {
        uint64_t end_offset = string_find_byte(queries, '|', offset);
        if (end_offset == INVALID_OFFSET) end_offset = queries.size;
        String query = string_slice(queries, offset, end_offset);
        offset = end_offset + 1;
        ASSERT(query_count < QUERY_LIMIT && query.size >= 2);
        is_expected_ignored[query_count] = query.data[0] == '+';
        is_directory[query_count] = query.data[query.size - 1] == '/';
        paths[query_count] = string_slice(query, 1, is_directory[query_count] ? query.size - 1 : query.size);
        if (is_directory[query_count]) work_tree_create_directory(fixture, paths[query_count]);
        query_count += 1;
    }
    git_check_ignore(fixture, paths, query_count, is_case_insensitive, is_ignored_by_git);
    GitIgnore ignore = ignore_create(fixture, is_case_insensitive);
    for (uint32_t query_index = 0; query_index < query_count; query_index += 1) {
        bool is_ignored = git_ignore_is_path_ignored(&ignore, paths[query_index], is_directory[query_index]);
        bool is_as_expected = is_ignored == is_expected_ignored[query_index] &&
                              is_ignored_by_git[query_index] == is_expected_ignored[query_index];
        CHECK(is_as_expected);
        if (!is_as_expected) {
            fprintf(stderr, "path '");
            test_print_bytes(paths[query_index]);
            fprintf(stderr, "': expected %d, git_ignore %d, git %d\n", is_expected_ignored[query_index], is_ignored,
                    is_ignored_by_git[query_index]);
        }
    }
    CHECK(!ignore.is_truncated && ignore.depth == 0);
    git_ignore_destroy(&ignore);
}

// The nearest .gitignore decides before the ones above it, those before info/exclude, and that
// before the global excludes file; a pattern with a slash is anchored to the directory of its file.
static void test_precedence(IgnoreFixture *fixture) {
    static const TreeFile FILES[] = {
        {ModelFileKind::GlobalExcludes, "", "g1\ng2\ng3\n*.bak\n/top-global\n"},
        {ModelFileKind::InfoExclude, "", "!g2\ni1\ni2\n/top-info\nsub/anchored-info\n"},
        {ModelFileKind::DirectoryFile, "p", "!g3\n!i2\nr1\nr2\n/top\nmid/x\nout/\n*.log\n!keep.log\n"},
        {ModelFileKind::DirectoryFile, "p/sub", "!r2\ns1\n/top\nmid/x\n!*.log\n"},
        {ModelFileKind::DirectoryFile, "p/sub/deep", "!s1\nr1\n"},
        {ModelFileKind::DirectoryFile, "p/out", "!*\n"},
    };
    Arena *arena = &fixture->arena;
    arena_rewind(arena, 0);
    for (uint32_t file_index = 0; file_index < sizeof(FILES) / sizeof(FILES[0]); file_index += 1) {
        const TreeFile *file = &FILES[file_index];
        String content = string_from_c_string(file->content);
        if (file->kind == ModelFileKind::GlobalExcludes)
            git_fixture_write_file(&fixture->git, fixture->global_excludes_path, content);
        if (file->kind == ModelFileKind::InfoExclude)
            git_fixture_write_file(&fixture->git, fixture->info_exclude_path, content);
        if (file->kind != ModelFileKind::DirectoryFile) continue;
        String directory_path = string_from_c_string(file->directory_path);
        work_tree_create_directory(fixture, directory_path);
        work_tree_write_file(fixture, path_join(directory_path, string_literal(".gitignore"), arena), content);
    }
    check_queries(fixture,
                  "+g1|+p/g1|+p/sub/deep/g1|-g2|-p/g2|+g3|-p/g3|-p/sub/g3|+i1|+p/i1|+i2|-p/i2|+x.bak|+p/sub/x.bak"
                  "|+top-global|-p/top-global|+top-info|-p/top-info|+sub/anchored-info|-p/sub/anchored-info"
                  "|-r1|+p/r1|+p/sub/r1|+p/sub/deep/r1|+p/r2|-p/sub/r2|-p/sub/deep/r2"
                  "|+p/top|+p/sub/top|-p/sub/deep/top|-p/x/top|+p/mid/x|+p/sub/mid/x|-p/sub/deep/mid/x|-p/x/mid/x"
                  "|+p/out/|+p/out/anything|+p/out/keep.log|+p/a.log|-p/keep.log|-p/sub/a.log|-p/sub/deep/a.log"
                  "|+p/sub/s1|-p/s1|-p/sub/deep/s1|-p/sub/deep/x/s1",
                  false);
    git_fixture_write_file(&fixture->git, fixture->global_excludes_path, String{});
    git_fixture_write_file(&fixture->git, fixture->info_exclude_path, String{});
}

// A .gitignore is read only when it is a regular file; info/exclude and the global excludes file
// may be symbolic links. Nothing here may block, whatever stands in the place of a pattern file.
static void test_unusual_pattern_files(IgnoreFixture *fixture) {
    Arena *arena = &fixture->arena;
    arena_rewind(arena, 0);
    String patterns_path = path_join(fixture->git.root_path, string_literal("patterns"), arena);
    git_fixture_write_file(&fixture->git, patterns_path, string_literal("hidden\n"));
    const char *patterns_c_path = fixture_c_path(fixture, patterns_path);

    work_tree_create_directory(fixture, string_literal("u/linked"));
    CHECK(symlink(patterns_c_path,
                  fixture_c_path(fixture, work_tree_file_path(fixture, string_literal("u/linked/.gitignore")))) == 0);
    work_tree_create_directory(fixture, string_literal("u/directory/.gitignore"));
    work_tree_create_directory(fixture, string_literal("u/pipe"));
    CHECK(mkfifo(fixture_c_path(fixture, work_tree_file_path(fixture, string_literal("u/pipe/.gitignore"))), 0644) == 0);
    work_tree_create_directory(fixture, string_literal("u/empty"));
    work_tree_write_file(fixture, string_literal("u/empty/.gitignore"), String{});
    work_tree_create_directory(fixture, string_literal("u/regular"));
    work_tree_write_file(fixture, string_literal("u/regular/.gitignore"), string_literal("hidden\n"));

    // git itself would wait forever for a writer on the pipe, so it is asked about the others only.
    check_queries(fixture, "-u/linked/hidden|-u/directory/hidden|-u/empty/hidden|+u/regular/hidden", false);
    GitIgnore ignore = ignore_create(fixture, false);
    CHECK(!git_ignore_is_path_ignored(&ignore, string_literal("u/pipe/hidden"), false));
    CHECK(ignore.patterns.count == 0 && !ignore.is_truncated);
    git_ignore_destroy(&ignore);

    const char *global_excludes_c_path = fixture_c_path(fixture, fixture->global_excludes_path);
    CHECK(unlink(global_excludes_c_path) == 0);
    CHECK(symlink(patterns_c_path, global_excludes_c_path) == 0);
    check_queries(fixture, "+hidden|+u/linked/hidden|+u/directory/hidden|-u/linked/shown", false);
    CHECK(unlink(global_excludes_c_path) == 0);

    String pipe_path = path_join(fixture->git.root_path, string_literal("pipe"), arena);
    String directory_path = path_join(fixture->git.root_path, string_literal("home"), arena);
    String missing_path = path_join(fixture->git.root_path, string_literal("missing/file"), arena);
    String unreadable_path = path_join(fixture->git.root_path, string_literal("unreadable"), arena);
    CHECK(mkfifo(fixture_c_path(fixture, pipe_path), 0644) == 0);
    git_fixture_write_file(&fixture->git, unreadable_path, string_literal("hidden\n"));
    CHECK(chmod(fixture_c_path(fixture, unreadable_path), 0) == 0);
    String unusual_paths[] = {pipe_path,
                              directory_path,
                              missing_path,
                              unreadable_path,
                              String{},
                              string_literal("relative/\0path"),
                              fixture->work_tree_path};
    for (uint32_t path_index = 0; path_index < sizeof(unusual_paths) / sizeof(unusual_paths[0]); path_index += 1) {
        // The superuser reads a file whatever its mode says.
        if (path_index == 3 && geteuid() == 0) continue;
        git_ignore_create(&ignore, fixture->work_tree_path, unusual_paths[path_index], unusual_paths[path_index], false);
        CHECK(ignore.patterns.count == 0 && !ignore.is_truncated);
        CHECK(!git_ignore_is_ignored(&ignore, string_literal("hidden"), false));
        git_ignore_destroy(&ignore);
    }
    git_fixture_write_file(&fixture->git, fixture->global_excludes_path, String{});
}

// A new directory below the fixture's directory to serve as the work tree of one test.
static String test_work_tree_create(IgnoreFixture *fixture, String name) {
    String work_tree_path = path_join(fixture->git.root_path, name, &fixture->arena);
    git_fixture_create_directories(&fixture->git, work_tree_path, String{}, &fixture->arena);
    return work_tree_path;
}

static void test_work_tree_write_ignore_file(IgnoreFixture *fixture, String work_tree_path, String directory_path,
                                             String content) {
    Arena *arena = &fixture->arena;
    String absolute_directory_path = work_tree_path;
    if (directory_path.size > 0) {
        git_fixture_create_directories(&fixture->git, work_tree_path, directory_path, arena);
        absolute_directory_path = path_join(work_tree_path, directory_path, arena);
    }
    git_fixture_write_file(&fixture->git, path_join(absolute_directory_path, string_literal(".gitignore"), arena), content);
}

// What the .gitignore of a directory of test_directory_stack holds; empty when it has none.
static String stack_file_content(String directory_path) {
    static const char *const CONTENTS[] = {
        "n1\n/a1\n*.o\n", "!n1\nx/a2\n!*.o\nkeep/\n", "**/a3\n/y\n!z\nx/**/n0\n", "*\n!x\n!y\n!z\n", "",
    };
    if (directory_path.size == 0) return string_literal("n0\n/a0\nz/x/y\ny/**\n!y/x\n");
    return string_from_c_string(CONTENTS[hash_bytes(directory_path.data, directory_path.size) % 5]);
}

constexpr uint32_t STACK_DEPTH_LIMIT = 7;

// Entering loads a .gitignore and leaving forgets it: after every step the patterns, the arena and
// the path are what a list kept beside them says, and names are decided as the model decides them.
static void test_directory_stack(IgnoreFixture *fixture) {
    static const char *const CHILD_NAMES[] = {"x", "y", "z", "w"};
    static const char *const ENTRY_NAMES[] = {"n0", "n1", "a0",  "a1",   "a2",   "a3",    "x",
                                              "y",  "z",  "f.o", "keep", "info", "global"};
    uint64_t seed = 0x1D0C5EED0003ull;
    uint64_t random_state = seed;
    Arena *arena = &fixture->arena;
    arena_rewind(arena, 0);
    String work_tree_path = test_work_tree_create(fixture, string_literal("stack-work"));
    String info_exclude_path = path_join(fixture->git.root_path, string_literal("stack-info-exclude"), arena);
    String global_excludes_path = path_join(fixture->git.root_path, string_literal("stack-global-excludes"), arena);
    String info_exclude_content = string_literal("info\n!a1\n");
    String global_excludes_content = string_literal("global\n!n0\nkeep\n");
    git_fixture_write_file(&fixture->git, info_exclude_path, info_exclude_content);
    git_fixture_write_file(&fixture->git, global_excludes_path, global_excludes_content);
    test_work_tree_write_ignore_file(fixture, work_tree_path, String{}, stack_file_content(String{}));
    // Every directory down to four levels that is named by x, y and z only.
    for (uint32_t depth = 1; depth <= 4; depth += 1) {
        uint32_t path_count = 1;
        for (uint32_t level = 0; level < depth; level += 1) path_count *= 3;
        for (uint32_t path_number = 0; path_number < path_count; path_number += 1) {
            StringBuilder path = string_builder_create(16, arena);
            uint32_t rest = path_number;
            for (uint32_t level = 0; level < depth; level += 1) {
                if (level > 0) string_builder_append_byte(&path, '/');
                string_builder_append(&path, string_from_c_string(CHILD_NAMES[rest % 3]));
                rest /= 3;
            }
            String directory_path = string_builder_string(&path);
            git_fixture_create_directories(&fixture->git, work_tree_path, directory_path, arena);
            String content = stack_file_content(directory_path);
            if (content.size > 0) test_work_tree_write_ignore_file(fixture, work_tree_path, directory_path, content);
        }
    }

    GitIgnore ignore = {};
    git_ignore_create(&ignore, work_tree_path, info_exclude_path, global_excludes_path, false);
    uint64_t pattern_count_at_depth[STACK_DEPTH_LIMIT] = {};
    uint64_t arena_used_size_at_depth[STACK_DEPTH_LIMIT] = {};
    uint64_t path_size_at_depth[STACK_DEPTH_LIMIT] = {};
    uint32_t depth = 0;
    StringBuilder path = string_builder_create(64, arena);
    uint64_t used_size_before_steps = arena->used_size;
    uint32_t step_count = memory_is_guarded() ? 400 : 4000;
    for (uint32_t step = 0; step < step_count; step += 1) {
        arena_rewind(arena, used_size_before_steps);
        bool should_enter = depth == 0 || (depth < STACK_DEPTH_LIMIT && random_chance(&random_state, 55));
        if (should_enter) {
            pattern_count_at_depth[depth] = ignore.patterns.count;
            arena_used_size_at_depth[depth] = ignore.arena.used_size;
            path_size_at_depth[depth] = path.size;
            String name = {};
            if (depth > 0) {
                name =
                    string_from_c_string(CHILD_NAMES[random_chance(&random_state, 10) ? 3 : random_below(&random_state, 3)]);
                if (path.size > 0) string_builder_append_byte(&path, '/');
                string_builder_append(&path, name);
            }
            git_ignore_enter_directory(&ignore, name);
            depth += 1;
            String content = stack_file_content(string_builder_string(&path));
            bool has_file = content.size > 0 && path_depth(string_builder_string(&path)) <= 4 &&
                            string_find_byte(string_builder_string(&path), 'w', 0) == INVALID_OFFSET;
            CHECK((ignore.patterns.count > pattern_count_at_depth[depth - 1]) == has_file);
            CHECK((ignore.arena.used_size > arena_used_size_at_depth[depth - 1]) == has_file);
        } else {
            git_ignore_leave_directory(&ignore);
            depth -= 1;
            path.size = path_size_at_depth[depth];
            CHECK(ignore.patterns.count == pattern_count_at_depth[depth]);
            CHECK(ignore.arena.used_size == arena_used_size_at_depth[depth]);
        }
        String directory_path = string_builder_string(&path);
        CHECK(ignore.depth == depth);
        CHECK(string_equals(String{ignore.directory_path, ignore.directory_path_size}, directory_path));
        CHECK(!ignore.is_truncated);

        model_reset(fixture->model, false);
        model_add_file(fixture->model, ModelFileKind::GlobalExcludes, String{}, global_excludes_content);
        model_add_file(fixture->model, ModelFileKind::InfoExclude, String{}, info_exclude_content);
        for (uint64_t offset = 0; depth > 0 && offset <= directory_path.size; offset += 1) {
            bool is_directory_end = offset == directory_path.size || (offset > 0 && directory_path.data[offset] == '/');
            if (offset > 0 && !is_directory_end) continue;
            String parent_path = string_slice(directory_path, 0, offset);
            String content = stack_file_content(parent_path);
            bool has_file =
                content.size > 0 && path_depth(parent_path) <= 4 && string_find_byte(parent_path, 'w', 0) == INVALID_OFFSET;
            if (has_file) model_add_file(fixture->model, ModelFileKind::DirectoryFile, parent_path, content);
            if (directory_path.size == 0) break;
        }
        for (uint32_t query = 0; query < 6; query += 1) {
            String name =
                string_from_c_string(ENTRY_NAMES[random_below(&random_state, sizeof(ENTRY_NAMES) / sizeof(ENTRY_NAMES[0]))]);
            bool is_directory = random_chance(&random_state, 40);
            String entry_path = relative_path_join(directory_path, name, arena);
            bool is_ignored_by_model = model_decide(fixture->model, entry_path, is_directory) == ModelDecision::Ignored;
            bool is_ignored = git_ignore_is_ignored(&ignore, name, is_directory);
            CHECK(is_ignored == is_ignored_by_model);
            if (is_ignored != is_ignored_by_model) {
                fprintf(stderr, "seed %llx, step %u, entry '", (unsigned long long)seed, step);
                test_print_bytes(entry_path);
                fprintf(stderr, "' (directory %d): git_ignore %d, model %d\n", is_directory, is_ignored,
                        is_ignored_by_model);
            }
        }
    }
    while (depth > 0) {
        git_ignore_leave_directory(&ignore);
        depth -= 1;
        CHECK(ignore.patterns.count == pattern_count_at_depth[depth] &&
              ignore.arena.used_size == arena_used_size_at_depth[depth]);
    }
    CHECK(ignore.depth == 0 && ignore.directory_path_size == 0);
    git_ignore_leave_directory(&ignore);
    CHECK(ignore.depth == 0 && ignore.patterns.count == pattern_count_at_depth[0] &&
          ignore.arena.used_size == arena_used_size_at_depth[0]);
    git_ignore_destroy(&ignore);
    CHECK(ignore.arena.memory == nullptr && ignore.patterns.items == nullptr && ignore.directory_path == nullptr);
}

// Beyond GIT_IGNORE_DEPTH_LIMIT nested directories nothing more is loaded and patterns with a slash
// are not applied; everything else goes on, and leaving brings every state back.
static void test_depth_limit(IgnoreFixture *fixture) {
    Arena *arena = &fixture->arena;
    arena_rewind(arena, 0);
    String work_tree_path = test_work_tree_create(fixture, string_literal("depth-work"));
    test_work_tree_write_ignore_file(fixture, work_tree_path, String{}, string_literal("plain\n**/anchored\n"));
    GitIgnore ignore = {};
    git_ignore_create(&ignore, work_tree_path, String{}, String{}, false);
    constexpr uint32_t ENTER_COUNT = GIT_IGNORE_DEPTH_LIMIT + 44;
    for (uint32_t enter_count = 1; enter_count <= ENTER_COUNT; enter_count += 1) {
        git_ignore_enter_directory(&ignore, enter_count == 1 ? String{} : string_literal("d"));
        bool is_held = enter_count <= GIT_IGNORE_DEPTH_LIMIT;
        CHECK(ignore.depth == enter_count);
        CHECK(ignore.is_truncated == !is_held);
        CHECK(ignore.patterns.count == 2);
        CHECK(git_ignore_is_ignored(&ignore, string_literal("plain"), false));
        CHECK(git_ignore_is_ignored(&ignore, string_literal("anchored"), false) == is_held);
    }
    CHECK(ignore.directory_path_size == (GIT_IGNORE_DEPTH_LIMIT - 1) * 2 - 1);
    for (uint32_t enter_count = ENTER_COUNT; enter_count > 1; enter_count -= 1) {
        git_ignore_leave_directory(&ignore);
        CHECK(ignore.depth == enter_count - 1);
        CHECK(ignore.patterns.count == 2);
        CHECK(git_ignore_is_ignored(&ignore, string_literal("anchored"), false) ==
              (enter_count - 1 <= GIT_IGNORE_DEPTH_LIMIT));
    }
    CHECK(ignore.directory_path_size == 0);
    git_ignore_leave_directory(&ignore);
    CHECK(ignore.depth == 0 && ignore.patterns.count == 0 && ignore.is_truncated);
    git_ignore_destroy(&ignore);

    // The same through a path with more components than the limit.
    git_ignore_create(&ignore, work_tree_path, String{}, String{}, false);
    StringBuilder path = string_builder_create(4096, arena);
    for (uint32_t component = 0; component < ENTER_COUNT; component += 1) string_builder_append(&path, string_literal("d/"));
    uint64_t directories_size = path.size;
    string_builder_append(&path, string_literal("plain"));
    CHECK(git_ignore_is_path_ignored(&ignore, string_builder_string(&path), false));
    CHECK(ignore.depth == 0 && ignore.patterns.count == 0 && ignore.is_truncated);
    path.size = directories_size;
    string_builder_append(&path, string_literal("anchored"));
    CHECK(!git_ignore_is_path_ignored(&ignore, string_builder_string(&path), false));
    CHECK(git_ignore_is_path_ignored(&ignore, string_literal("d/d/d/anchored"), false));
    git_ignore_destroy(&ignore);
}

// A directory whose path does not fit into GIT_IGNORE_PATH_SIZE_LIMIT bytes is entered and left
// like any other, but its path is not held.
static void test_path_size_limit(IgnoreFixture *fixture) {
    Arena *arena = &fixture->arena;
    arena_rewind(arena, 0);
    String work_tree_path = test_work_tree_create(fixture, string_literal("path-work"));
    test_work_tree_write_ignore_file(fixture, work_tree_path, String{}, string_literal("plain\n**/anchored\n"));
    uint8_t *name_bytes = arena_allocate(arena, 1024, 1);
    memset(name_bytes, 'n', 1024);
    GitIgnore ignore = {};
    git_ignore_create(&ignore, work_tree_path, String{}, String{}, false);
    git_ignore_enter_directory(&ignore, String{});
    // 63 names of 1023 bytes, their separators and one name of 1024 bytes are exactly the limit.
    for (uint32_t level = 0; level < 63; level += 1) git_ignore_enter_directory(&ignore, String{name_bytes, 1023});
    CHECK(ignore.directory_path_size == 63 * 1024 - 1);
    git_ignore_enter_directory(&ignore, String{name_bytes, 1024});
    CHECK(ignore.directory_path_size == GIT_IGNORE_PATH_SIZE_LIMIT && !ignore.is_truncated);
    CHECK(git_ignore_is_ignored(&ignore, string_literal("anchored"), false));
    for (uint32_t level = 0; level < 3; level += 1) {
        git_ignore_enter_directory(&ignore, string_literal("x"));
        CHECK(ignore.directory_path_size == GIT_IGNORE_PATH_SIZE_LIMIT && ignore.is_truncated);
        CHECK(ignore.depth == 66 + level);
        CHECK(git_ignore_is_ignored(&ignore, string_literal("plain"), false));
        CHECK(!git_ignore_is_ignored(&ignore, string_literal("anchored"), false));
    }
    for (uint32_t level = 0; level < 3; level += 1) git_ignore_leave_directory(&ignore);
    CHECK(ignore.depth == 65 && ignore.directory_path_size == GIT_IGNORE_PATH_SIZE_LIMIT);
    CHECK(git_ignore_is_ignored(&ignore, string_literal("anchored"), false));
    git_ignore_leave_directory(&ignore);
    CHECK(ignore.directory_path_size == 63 * 1024 - 1);
    for (uint32_t level = 0; level < 63; level += 1) git_ignore_leave_directory(&ignore);
    CHECK(ignore.depth == 1 && ignore.directory_path_size == 0 && ignore.patterns.count == 2);
    git_ignore_destroy(&ignore);
}

// A name that cannot be a directory entry does not become part of the path.
static void test_invalid_directory_names(IgnoreFixture *fixture) {
    Arena *arena = &fixture->arena;
    arena_rewind(arena, 0);
    String work_tree_path = test_work_tree_create(fixture, string_literal("names-work"));
    test_work_tree_write_ignore_file(fixture, work_tree_path, String{}, string_literal("plain\n**/anchored\n"));
    test_work_tree_write_ignore_file(fixture, work_tree_path, string_literal("a/b"), string_literal("below\n"));
    String names[] = {String{},
                      string_literal("."),
                      string_literal(".."),
                      string_literal("a/b"),
                      string_literal("a\0b"),
                      string_literal("/"),
                      string_literal("a/")};
    for (uint32_t name_index = 0; name_index < sizeof(names) / sizeof(names[0]); name_index += 1) {
        GitIgnore ignore = {};
        git_ignore_create(&ignore, work_tree_path, String{}, String{}, false);
        git_ignore_enter_directory(&ignore, String{});
        uint64_t arena_used_size = ignore.arena.used_size;
        git_ignore_enter_directory(&ignore, names[name_index]);
        CHECK(ignore.depth == 2 && ignore.is_truncated && ignore.directory_path_size == 0 && ignore.patterns.count == 2);
        CHECK(git_ignore_is_ignored(&ignore, string_literal("plain"), false));
        CHECK(!git_ignore_is_ignored(&ignore, string_literal("anchored"), false));
        // Nor does anything below it, whatever its name.
        git_ignore_enter_directory(&ignore, string_literal("a"));
        CHECK(ignore.depth == 3 && ignore.directory_path_size == 0 && ignore.patterns.count == 2);
        CHECK(!git_ignore_is_ignored(&ignore, string_literal("anchored"), false));
        git_ignore_leave_directory(&ignore);
        git_ignore_leave_directory(&ignore);
        CHECK(ignore.depth == 1 && ignore.patterns.count == 2 && ignore.arena.used_size == arena_used_size);
        CHECK(git_ignore_is_ignored(&ignore, string_literal("anchored"), false));
        git_ignore_enter_directory(&ignore, string_literal("a"));
        git_ignore_enter_directory(&ignore, string_literal("b"));
        CHECK(ignore.patterns.count == 3 && git_ignore_is_ignored(&ignore, string_literal("below"), false));
        git_ignore_destroy(&ignore);
    }
    GitIgnore ignore = {};
    git_ignore_create(&ignore, work_tree_path, String{}, String{}, false);
    CHECK(!git_ignore_is_ignored(&ignore, String{}, false) && !git_ignore_is_ignored(&ignore, String{}, true));
    CHECK(!git_ignore_is_path_ignored(&ignore, String{}, true));
    CHECK(!git_ignore_is_path_ignored(&ignore, string_literal("///"), true));
    CHECK(git_ignore_is_path_ignored(&ignore, string_literal("//a//b///below"), false));
    CHECK(git_ignore_is_path_ignored(&ignore, string_literal("a/b/below/"), false));
    CHECK(!ignore.is_truncated && ignore.depth == 0);
    git_ignore_destroy(&ignore);
}

// A buffer of `size` bytes: "first\n", comment lines, then `tail`, which ends exactly at `size`.
static String pattern_file_content_create(Arena *arena, uint64_t size, String tail) {
    String head = string_literal("first\n");
    ASSERT(size >= head.size + tail.size + 2);
    uint8_t *data = arena_allocate(arena, size, 1);
    ASSERT(data != nullptr);
    memcpy(data, head.data, head.size);
    uint64_t filler_end_offset = size - tail.size;
    for (uint64_t offset = head.size; offset < filler_end_offset; offset += 1) {
        uint64_t line_offset = (offset - head.size) % 64;
        data[offset] = line_offset == 0 ? '#' : (line_offset == 63 ? '\n' : 'c');
    }
    // The last comment line ends where the tail begins, however long that makes it.
    data[filler_end_offset - 1] = '\n';
    if (data[filler_end_offset - 2] == '\n') data[filler_end_offset - 2] = 'c';
    if (tail.size > 0) memcpy(data + filler_end_offset, tail.data, tail.size);
    return String{data, size};
}

// Only the first GIT_IGNORE_FILE_SIZE_LIMIT bytes of a pattern file are read, and of those only whole lines.
static void test_file_size_limit(IgnoreFixture *fixture) {
    Arena *arena = &fixture->arena;
    arena_rewind(arena, 0);
    String work_tree_path = test_work_tree_create(fixture, string_literal("size-work"));
    GitIgnore ignore = {};

    // The limit falls between "straddle" and "_tail".
    String content =
        pattern_file_content_create(arena, GIT_IGNORE_FILE_SIZE_LIMIT + 12, string_literal("straddle_tail\nafter\n"));
    test_work_tree_write_ignore_file(fixture, work_tree_path, String{}, content);
    git_ignore_create(&ignore, work_tree_path, String{}, String{}, false);
    git_ignore_enter_directory(&ignore, String{});
    CHECK(ignore.is_truncated && ignore.patterns.count == 1);
    CHECK(git_ignore_is_ignored(&ignore, string_literal("first"), false));
    CHECK(!git_ignore_is_ignored(&ignore, string_literal("straddle"), false));
    CHECK(!git_ignore_is_ignored(&ignore, string_literal("straddle_tail"), false));
    CHECK(!git_ignore_is_ignored(&ignore, string_literal("after"), false));
    git_ignore_destroy(&ignore);

    // The line terminator of the last line is the first byte that is not read.
    content = pattern_file_content_create(arena, GIT_IGNORE_FILE_SIZE_LIMIT + 1, string_literal("last\n"));
    test_work_tree_write_ignore_file(fixture, work_tree_path, String{}, content);
    git_ignore_create(&ignore, work_tree_path, String{}, String{}, false);
    git_ignore_enter_directory(&ignore, String{});
    CHECK(ignore.is_truncated && ignore.patterns.count == 1);
    CHECK(!git_ignore_is_ignored(&ignore, string_literal("last"), false));
    git_ignore_destroy(&ignore);

    // A file of exactly the limit is read whole, with or without a last line terminator.
    const char *const tails[] = {"last", "last\n"};
    for (uint32_t tail_index = 0; tail_index < 2; tail_index += 1) {
        content = pattern_file_content_create(arena, GIT_IGNORE_FILE_SIZE_LIMIT, string_from_c_string(tails[tail_index]));
        test_work_tree_write_ignore_file(fixture, work_tree_path, String{}, content);
        git_ignore_create(&ignore, work_tree_path, String{}, String{}, false);
        git_ignore_enter_directory(&ignore, String{});
        CHECK(!ignore.is_truncated && ignore.patterns.count == 2);
        CHECK(git_ignore_is_ignored(&ignore, string_literal("first"), false));
        CHECK(git_ignore_is_ignored(&ignore, string_literal("last"), false));
        git_ignore_leave_directory(&ignore);
        CHECK(ignore.patterns.count == 0);
        git_ignore_destroy(&ignore);
    }

    // The same limit holds for info/exclude and the global excludes file.
    content = pattern_file_content_create(arena, GIT_IGNORE_FILE_SIZE_LIMIT + 6, string_literal("after\n"));
    String excludes_path = path_join(fixture->git.root_path, string_literal("size-excludes"), arena);
    git_fixture_write_file(&fixture->git, excludes_path, content);
    git_ignore_create(&ignore, work_tree_path, excludes_path, excludes_path, false);
    CHECK(ignore.is_truncated && ignore.patterns.count == 2);
    CHECK(git_ignore_is_ignored(&ignore, string_literal("first"), false));
    CHECK(!git_ignore_is_ignored(&ignore, string_literal("after"), false));
    git_ignore_destroy(&ignore);
    git_fixture_write_file(&fixture->git, excludes_path, String{});
    test_work_tree_write_ignore_file(fixture, work_tree_path, String{}, String{});
}

// A pattern line of GIT_IGNORE_PATTERN_SIZE_LIMIT bytes is applied; a longer one is skipped.
static void test_pattern_size_limit(IgnoreFixture *fixture) {
    Arena *arena = &fixture->arena;
    arena_rewind(arena, 0);
    String work_tree_path = test_work_tree_create(fixture, string_literal("line-work"));
    for (uint32_t extra_size = 0; extra_size < 2; extra_size += 1) {
        uint64_t line_size = GIT_IGNORE_PATTERN_SIZE_LIMIT + extra_size;
        StringBuilder content = string_builder_create(line_size + 64, arena);
        string_builder_append(&content, string_literal("before\n"));
        for (uint64_t offset = 0; offset < line_size; offset += 1) string_builder_append_byte(&content, 'x');
        string_builder_append(&content, string_literal("\nafter\n"));
        test_work_tree_write_ignore_file(fixture, work_tree_path, String{}, string_builder_string(&content));
        String long_name = string_slice(string_builder_string(&content), 7, 7 + line_size);
        GitIgnore ignore = {};
        git_ignore_create(&ignore, work_tree_path, String{}, String{}, false);
        git_ignore_enter_directory(&ignore, String{});
        bool is_applied = extra_size == 0;
        CHECK(ignore.is_truncated == !is_applied);
        CHECK(ignore.patterns.count == (is_applied ? 3u : 2u));
        CHECK(git_ignore_is_ignored(&ignore, long_name, false) == is_applied);
        CHECK(git_ignore_is_ignored(&ignore, string_literal("before"), false));
        CHECK(git_ignore_is_ignored(&ignore, string_literal("after"), false));
        git_ignore_destroy(&ignore);
    }
    test_work_tree_write_ignore_file(fixture, work_tree_path, String{}, String{});
}

// A million identical lines fill `patterns` to its limit: what follows is not applied, and nothing breaks.
static void test_million_identical_lines(IgnoreFixture *fixture) {
    Arena *arena = &fixture->arena;
    arena_rewind(arena, 0);
    String work_tree_path = test_work_tree_create(fixture, string_literal("million-work"));
    String excludes_path = path_join(fixture->git.root_path, string_literal("million-excludes"), arena);
    test_work_tree_write_ignore_file(fixture, work_tree_path, String{}, string_literal("y\n"));
    for (uint32_t extra_count = 0; extra_count < 2; extra_count += 1) {
        uint64_t line_count = (uint64_t)GIT_IGNORE_PATTERN_LIMIT - 1 + extra_count * 6;
        uint8_t *data = arena_allocate(arena, line_count * 2, 1);
        ASSERT(data != nullptr);
        for (uint64_t line_index = 0; line_index < line_count; line_index += 1) {
            data[line_index * 2] = 'x';
            data[line_index * 2 + 1] = '\n';
        }
        git_fixture_write_file(&fixture->git, excludes_path, String{data, line_count * 2});
        GitIgnore ignore = {};
        git_ignore_create(&ignore, work_tree_path, String{}, excludes_path, false);
        bool is_full = extra_count == 1;
        CHECK(ignore.is_truncated == is_full);
        CHECK(ignore.patterns.count == (is_full ? GIT_IGNORE_PATTERN_LIMIT : GIT_IGNORE_PATTERN_LIMIT - 1));
        CHECK(git_ignore_is_ignored(&ignore, string_literal("x"), false));
        CHECK(!git_ignore_is_ignored(&ignore, string_literal("y"), false));
        if (!is_full) {
            // A name of the size of the patterns takes one step for each of them, a longer one takes none.
            constexpr uint32_t CALL_COUNT = 5;
            uint64_t call_nanoseconds[2] = {};
            for (uint32_t name_index = 0; name_index < 2; name_index += 1) {
                String name = name_index == 0 ? string_literal("y") : string_literal("yy");
                uint64_t start_time = time_now_nanoseconds();
                for (uint32_t call = 0; call < CALL_COUNT; call += 1) CHECK(!git_ignore_is_ignored(&ignore, name, false));
                call_nanoseconds[name_index] = (time_now_nanoseconds() - start_time) / CALL_COUNT;
            }
            CHECK(!ignore.is_truncated);
            printf("git_ignore: one name against %llu patterns: %llu ns at one step each, %llu ns without a step\n",
                   (unsigned long long)ignore.patterns.count, (unsigned long long)call_nanoseconds[0],
                   (unsigned long long)call_nanoseconds[1]);
        }
        uint64_t arena_used_size = ignore.arena.used_size;
        git_ignore_enter_directory(&ignore, String{});
        // One slot was left for the pattern of the .gitignore, or none.
        CHECK(ignore.patterns.count == GIT_IGNORE_PATTERN_LIMIT);
        CHECK(git_ignore_is_ignored(&ignore, string_literal("y"), false) == !is_full);
        CHECK(ignore.is_truncated == is_full);
        git_ignore_leave_directory(&ignore);
        CHECK(ignore.arena.used_size == arena_used_size);
        CHECK(ignore.patterns.count == (is_full ? GIT_IGNORE_PATTERN_LIMIT : GIT_IGNORE_PATTERN_LIMIT - 1));
        git_ignore_destroy(&ignore);
    }
    git_fixture_write_file(&fixture->git, excludes_path, String{});
}

// Pattern files that together are larger than the arena: the ones that do not fit are left out.
static void test_arena_limit(IgnoreFixture *fixture) {
    Arena *arena = &fixture->arena;
    arena_rewind(arena, 0);
    String work_tree_path = test_work_tree_create(fixture, string_literal("arena-work"));
    constexpr uint64_t LINE_SIZE = 4001;
    constexpr uint64_t LINE_COUNT = GIT_IGNORE_FILE_SIZE_LIMIT / LINE_SIZE;
    constexpr uint32_t LEVEL_COUNT = (uint32_t)(GIT_IGNORE_ARENA_SIZE / (LINE_COUNT * LINE_SIZE)) + 8;
    uint8_t *data = arena_allocate(arena, LINE_COUNT * LINE_SIZE, 1);
    ASSERT(data != nullptr);
    memset(data, 'q', LINE_COUNT * LINE_SIZE);
    for (uint64_t line_index = 0; line_index < LINE_COUNT; line_index += 1)
        data[line_index * LINE_SIZE + LINE_SIZE - 1] = '\n';
    String long_name = {data, LINE_SIZE - 1};
    test_work_tree_write_ignore_file(fixture, work_tree_path, String{}, String{data, LINE_COUNT * LINE_SIZE});
    // Every directory "n/n/.../n" gets the same file under another name, which costs no disk space.
    const char *first_file_path = fixture_c_path(fixture, path_join(work_tree_path, string_literal(".gitignore"), arena));
    StringBuilder directory_path = string_builder_create(LEVEL_COUNT * 2, arena);
    for (uint32_t level = 1; level < LEVEL_COUNT; level += 1) {
        if (level > 1) string_builder_append_byte(&directory_path, '/');
        string_builder_append_byte(&directory_path, 'n');
        git_fixture_create_directories(&fixture->git, work_tree_path, string_builder_string(&directory_path), arena);
        String file_path = path_join(path_join(work_tree_path, string_builder_string(&directory_path), arena),
                                     string_literal(".gitignore"), arena);
        CHECK(link(first_file_path, fixture_c_path(fixture, file_path)) == 0);
    }

    GitIgnore ignore = {};
    git_ignore_create(&ignore, work_tree_path, String{}, String{}, false);
    uint64_t pattern_count_at_level[LEVEL_COUNT] = {};
    uint64_t arena_used_size_at_level[LEVEL_COUNT] = {};
    for (uint32_t level = 0; level < LEVEL_COUNT; level += 1) {
        pattern_count_at_level[level] = ignore.patterns.count;
        arena_used_size_at_level[level] = ignore.arena.used_size;
        git_ignore_enter_directory(&ignore, level == 0 ? String{} : string_literal("n"));
        bool is_loaded = ignore.patterns.count == pattern_count_at_level[level] + LINE_COUNT;
        CHECK(is_loaded || ignore.patterns.count == pattern_count_at_level[level]);
        CHECK(is_loaded != ignore.is_truncated);
        CHECK(git_ignore_is_ignored(&ignore, long_name, false));
    }
    CHECK(ignore.is_truncated && ignore.depth == LEVEL_COUNT);
    CHECK(ignore.patterns.count >= (LEVEL_COUNT - 10) * LINE_COUNT && ignore.patterns.count < LEVEL_COUNT * LINE_COUNT);
    CHECK(ignore.arena.used_size <= GIT_IGNORE_ARENA_SIZE);
    for (uint32_t level = LEVEL_COUNT; level > 0; level -= 1) {
        git_ignore_leave_directory(&ignore);
        CHECK(ignore.patterns.count == pattern_count_at_level[level - 1]);
        CHECK(ignore.arena.used_size == arena_used_size_at_level[level - 1]);
    }
    CHECK(!git_ignore_is_ignored(&ignore, long_name, false));
    git_ignore_destroy(&ignore);
    test_work_tree_write_ignore_file(fixture, work_tree_path, String{}, String{});
}

// A work tree path that open() cannot take has no .gitignore; a .gitignore whose path below the work
// tree fits into PATH_MAX is read although its whole path does not, exactly as git reads it.
static void test_long_paths(IgnoreFixture *fixture) {
    Arena *arena = &fixture->arena;
    arena_rewind(arena, 0);
    String excludes_path = path_join(fixture->git.root_path, string_literal("long-excludes"), arena);
    git_fixture_write_file(&fixture->git, excludes_path, string_literal("excluded\n"));
    uint8_t *long_bytes = arena_allocate(arena, 5000, 1);
    memset(long_bytes, 'w', 5000);
    long_bytes[0] = '/';
    String unusable_paths[] = {String{long_bytes, 5000}, String{long_bytes, 1024}, string_literal("/tmp/a\0b")};
    for (uint32_t path_index = 0; path_index < 3; path_index += 1) {
        GitIgnore ignore = {};
        git_ignore_create(&ignore, unusable_paths[path_index], excludes_path, String{}, false);
        CHECK(ignore.is_truncated && ignore.work_tree_path.size == 0 && ignore.patterns.count == 1);
        CHECK(git_ignore_is_path_ignored(&ignore, string_literal("a/b/excluded"), false));
        CHECK(!git_ignore_is_path_ignored(&ignore, string_literal("a/b/other"), false));
        git_ignore_enter_directory(&ignore, String{});
        git_ignore_enter_directory(&ignore, string_literal("a"));
        CHECK(ignore.patterns.count == 1 && ignore.depth == 2 && ignore.directory_path_size == 1);
        CHECK(git_ignore_is_ignored(&ignore, string_literal("excluded"), false));
        git_ignore_destroy(&ignore);
    }
    GitIgnore ignore = {};
    git_ignore_create(&ignore, String{}, excludes_path, String{}, false);
    git_ignore_enter_directory(&ignore, String{});
    CHECK(!ignore.is_truncated && ignore.patterns.count == 1 &&
          git_ignore_is_ignored(&ignore, string_literal("excluded"), false));
    git_ignore_destroy(&ignore);

    // Six nested directories with names of 200 bytes, each with a .gitignore that hides its level.
    // They can only be made step by step, relative to the directory above.
    String long_name = {long_bytes + 1, 200};
    int32_t parent_descriptor = open(fixture_c_path(fixture, fixture->work_tree_path), O_RDONLY | O_DIRECTORY);
    CHECK(parent_descriptor >= 0);
    StringBuilder path = string_builder_create(2048, arena);
    String queries[12];
    for (uint32_t level = 1; level <= 6 && parent_descriptor >= 0; level += 1) {
        const char *name = level == 1 ? "long-names" : string_to_c_string(long_name, arena);
        CHECK(mkdirat(parent_descriptor, name, 0755) == 0);
        int32_t descriptor = openat(parent_descriptor, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
        close(parent_descriptor);
        parent_descriptor = descriptor;
        if (descriptor < 0) break;
        int32_t file_descriptor = openat(descriptor, ".gitignore", O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644);
        CHECK(file_descriptor >= 0);
        char content[16] = "level0\n";
        content[5] = (char)('0' + level);
        if (file_descriptor >= 0) {
            CHECK(write(file_descriptor, content, 7) == 7);
            close(file_descriptor);
        }
        if (level > 1) string_builder_append_byte(&path, '/');
        string_builder_append(&path, string_from_c_string(name));
        for (uint32_t kind = 0; kind < 2; kind += 1) {
            StringBuilder query = string_builder_create(2048, arena);
            string_builder_append(&query, string_builder_string(&path));
            string_builder_append(&query, kind == 0 ? string_literal("/level") : string_literal("/other"));
            if (kind == 0) string_builder_append_byte(&query, (uint8_t)('0' + level));
            queries[(level - 1) * 2 + kind] = string_builder_string(&query);
        }
    }
    if (parent_descriptor >= 0) close(parent_descriptor);
    bool is_ignored_by_git[12] = {};
    git_check_ignore(fixture, queries, 12, false, is_ignored_by_git);
    ignore = ignore_create(fixture, false);
    for (uint32_t query_index = 0; query_index < 12; query_index += 1) {
        // The .gitignore of the sixth level has a path of more than PATH_MAX bytes even below the work tree.
        bool is_expected_ignored = query_index % 2 == 0 && query_index < 10;
        bool is_ignored = git_ignore_is_path_ignored(&ignore, queries[query_index], false);
        CHECK(is_ignored == is_expected_ignored);
        CHECK(is_ignored_by_git[query_index] == is_expected_ignored);
    }
    CHECK(!ignore.is_truncated);
    git_ignore_destroy(&ignore);
    git_fixture_write_file(&fixture->git, excludes_path, String{});
}

static String repeated_bytes(Arena *arena, uint8_t byte, uint64_t count, String suffix) {
    uint8_t *data = arena_allocate(arena, count + suffix.size, 1);
    ASSERT(data != nullptr);
    memset(data, byte, count);
    if (suffix.size > 0) memcpy(data + count, suffix.data, suffix.size);
    return String{data, count + suffix.size};
}

// "a*a*a*a*a*a*b" against a long run of "a" is one pass: were it more, the long run that does
// end in "b" would run into GIT_IGNORE_MATCH_WORK_LIMIT and count as no match.
static void test_many_stars_against_long_run(IgnoreFixture *fixture) {
    Arena *arena = &fixture->arena;
    arena_rewind(arena, 0);
    work_tree_create_directory(fixture, string_literal("stars"));
    work_tree_write_file(fixture, string_literal("stars/.gitignore"),
                         string_literal("a*a*a*a*a*a*b\n/x/a*a*a*a*a*a*c\n*a*a*a*a*a*a*a*d\n"));
    GitIgnore ignore = ignore_create(fixture, false);
    const char *const suffixes[] = {"b", "c", "d"};
    for (uint32_t suffix_index = 0; suffix_index < 3; suffix_index += 1) {
        String directory_path = suffix_index == 1 ? string_literal("stars/x") : string_literal("stars");
        String run = repeated_bytes(arena, 'a', 20000, String{});
        String run_with_suffix = repeated_bytes(arena, 'a', 20000, string_from_c_string(suffixes[suffix_index]));
        CHECK(!git_ignore_is_path_ignored(&ignore, path_join(directory_path, run, arena), false));
        CHECK(git_ignore_is_path_ignored(&ignore, path_join(directory_path, run_with_suffix, arena), false));
    }
    git_ignore_destroy(&ignore);
    // git agrees, on runs short enough for it: before version 2.41 it tries every way to split the run.
    String short_run = repeated_bytes(arena, 'a', 12, String{});
    StringBuilder queries = string_builder_create(2048, arena);
    string_builder_append(&queries, string_literal("-stars/"));
    string_builder_append(&queries, short_run);
    string_builder_append(&queries, string_literal("|+stars/"));
    string_builder_append(&queries, short_run);
    string_builder_append(&queries, string_literal("b|+stars/x/"));
    string_builder_append(&queries, short_run);
    string_builder_append(&queries, string_literal("c|-stars/"));
    string_builder_append(&queries, short_run);
    string_builder_append(&queries, string_literal("c|+stars/aaaaaaad|-stars/aaaaaad"));
    check_queries(fixture, string_to_c_string(string_builder_string(&queries), arena), false);
}

// "**/a/**/a/**/b" against a deep path of "a" is cheap for the same reason.
static void test_double_stars_against_deep_path(IgnoreFixture *fixture) {
    Arena *arena = &fixture->arena;
    arena_rewind(arena, 0);
    work_tree_create_directory(fixture, string_literal("deep"));
    work_tree_write_file(fixture, string_literal("deep/.gitignore"), string_literal("**/a/**/a/**/b\nx/**/a/**/a/**/c\n"));
    GitIgnore ignore = ignore_create(fixture, false);
    for (uint32_t component_count = 0; component_count <= 250; component_count += 1) {
        StringBuilder path = string_builder_create(1024, arena);
        string_builder_append(&path, string_literal("deep/x"));
        for (uint32_t component = 0; component < component_count; component += 1)
            string_builder_append(&path, string_literal("/a"));
        uint64_t directories_size = path.size;
        string_builder_append(&path, string_literal("/b"));
        CHECK(git_ignore_is_path_ignored(&ignore, string_builder_string(&path), false) == (component_count >= 2));
        path.size = directories_size;
        string_builder_append(&path, string_literal("/c"));
        CHECK(git_ignore_is_path_ignored(&ignore, string_builder_string(&path), false) == (component_count >= 2));
        path.size = directories_size;
        string_builder_append(&path, string_literal("/d"));
        CHECK(!git_ignore_is_path_ignored(&ignore, string_builder_string(&path), false));
    }
    git_ignore_destroy(&ignore);
    check_queries(fixture,
                  "-deep/a/b|+deep/a/a/b|+deep/x/a/y/a/z/b|-deep/a/a/c|+deep/x/a/a/c|-deep/y/a/a/c"
                  "|+deep/a/a/a/a/a/a/a/a/a/a/a/a/a/a/a/a/a/a/a/a/b|-deep/a/a/a/a/a/a/a/a/a/a/a/a/a/a/a/a/a/a/a/a/d"
                  "|+deep/x/a/a/a/a/a/a/a/a/a/a/a/a/a/a/a/a/a/a/a/a/c|-deep/x/a/a/a/a/a/a/a/a/a/a/a/a/a/a/a/a/a/a/a/a/d",
                  false);
}

// A match that needs more than GIT_IGNORE_MATCH_WORK_LIMIT steps counts as no match, and is given up in time.
static void test_work_limit(IgnoreFixture *fixture) {
    Arena *arena = &fixture->arena;
    arena_rewind(arena, 0);
    String work_tree_path = test_work_tree_create(fixture, string_literal("work-limit-work"));
    StringBuilder content = string_builder_create(8192, arena);
    string_builder_append_byte(&content, '*');
    string_builder_append(&content, repeated_bytes(arena, 'a', 2000, string_literal("b\n")));
    string_builder_append(&content, string_literal("x/*"));
    string_builder_append(&content, repeated_bytes(arena, 'a', 2000, string_literal("c\n")));
    test_work_tree_write_ignore_file(fixture, work_tree_path, String{}, string_builder_string(&content));
    GitIgnore ignore = {};
    git_ignore_create(&ignore, work_tree_path, String{}, String{}, false);
    git_ignore_enter_directory(&ignore, String{});
    CHECK(ignore.patterns.count == 2 && !ignore.is_truncated);
    // Within the limit: the star gives way thirty times, and two thousand bytes are compared each time.
    CHECK(git_ignore_is_ignored(&ignore, repeated_bytes(arena, 'a', 2030, string_literal("b")), false));
    CHECK(!git_ignore_is_ignored(&ignore, repeated_bytes(arena, 'a', 2030, string_literal("c")), false));
    CHECK(!ignore.is_truncated);
    // Beyond it: three thousand times two thousand bytes.
    CHECK(!git_ignore_is_ignored(&ignore, repeated_bytes(arena, 'a', 5000, string_literal("b")), false));
    CHECK(ignore.is_truncated);
    git_ignore_enter_directory(&ignore, string_literal("x"));
    CHECK(git_ignore_is_ignored(&ignore, repeated_bytes(arena, 'a', 2030, string_literal("c")), false));
    CHECK(!git_ignore_is_ignored(&ignore, repeated_bytes(arena, 'a', 5000, string_literal("c")), false));
    TestTimes start_times = test_times_now();
    constexpr uint32_t CALL_COUNT = 200;
    String long_name = repeated_bytes(arena, 'a', 5000, string_literal("c"));
    for (uint32_t call = 0; call < CALL_COUNT; call += 1) CHECK(!git_ignore_is_ignored(&ignore, long_name, false));
    TestTimes call_times = test_times_since(start_times);
    uint64_t call_nanoseconds = call_times.clock_nanoseconds / CALL_COUNT;
    printf("git_ignore: a match given up at the work limit takes %llu ns\n", (unsigned long long)call_nanoseconds);
    // Generous: a step is a few instructions, so fifty times the 100 thousand steps still fit.
    CHECK(call_times.thread_nanoseconds / CALL_COUNT < 50ull * 1000 * 1000);
    git_ignore_destroy(&ignore);
}

struct PatternFileFaultCase {
    uint64_t size_limit;
    uint32_t fault_call_index;
    uint32_t interrupt_count;
    bool should_fail;
    bool is_file_cut;
    uint64_t cut_size;
    bool is_loaded;
};

// A read() of a pattern file that is interrupted or returns less than was asked for is continued. A
// file that cannot be read to its end holds no patterns, as in git: not those of the part that was
// read either, whose last line may be cut.
static void test_pattern_file_read_faults(IgnoreFixture *fixture) {
    Arena *arena = &fixture->arena;
    arena_rewind(arena, 0);
    String work_tree_path = test_work_tree_create(fixture, string_literal("read-fault-work"));
    String content = string_literal("one\ntwo\nthree\n");
    String ignore_file_path = path_join(work_tree_path, string_literal(".gitignore"), arena);
    const char *ignore_file_c_path = fixture_c_path(fixture, ignore_file_path);
    const PatternFileFaultCase cases[] = {
        {0, 0, 0, false, false, 0, true},
        {1, 0, 0, false, false, 0, true},
        {5, 0, 3, false, false, 0, true},
        {5, 2, 1, false, false, 0, true},
        {0, 0, 0, true, false, 0, false},
        {5, 2, 0, true, false, 0, false},
        {5, 2, 2, true, false, 0, false},
        {0, 0, 0, false, true, 0, false},
        {0, 0, 0, false, true, 6, false},
        {5, 2, 0, false, true, 10, false},
        {5, 2, 0, false, true, 12, false},
        {5, 1, 0, false, true, 2, false},
        {0, 0, 0, false, true, content.size - 1, false},
    };
    for (uint32_t case_index = 0; case_index < sizeof(cases) / sizeof(cases[0]); case_index += 1) {
        const PatternFileFaultCase *fault_case = &cases[case_index];
        test_work_tree_write_ignore_file(fixture, work_tree_path, String{}, content);
        GitIgnore ignore = {};
        git_ignore_create(&ignore, work_tree_path, String{}, String{}, false);
        uint64_t arena_used_size = ignore.arena.used_size;
        test_read_faults = {};
        test_read_faults.size_limit = fault_case->size_limit;
        test_read_faults.fault_call_index = fault_case->fault_call_index;
        test_read_faults.interrupt_count = fault_case->interrupt_count;
        test_read_faults.should_fail = fault_case->should_fail;
        test_read_faults.cut_path = fault_case->is_file_cut ? ignore_file_c_path : nullptr;
        test_read_faults.cut_size = fault_case->cut_size;
        git_ignore_enter_directory(&ignore, String{});
        bool is_fault_reached =
            test_read_faults.call_count >= fault_case->fault_call_index && test_read_faults.interrupt_count == 0;
        test_read_faults = {};
        if (ignore.patterns.count != (fault_case->is_loaded ? 3u : 0u)) {
            fprintf(stderr, "pattern file read fault case %u: %llu patterns\n", case_index,
                    (unsigned long long)ignore.patterns.count);
        }
        CHECK(is_fault_reached && !ignore.is_truncated);
        CHECK(ignore.patterns.count == (fault_case->is_loaded ? 3u : 0u));
        CHECK(git_ignore_is_ignored(&ignore, string_literal("one"), false) == fault_case->is_loaded);
        CHECK(git_ignore_is_ignored(&ignore, string_literal("three"), false) == fault_case->is_loaded);
        CHECK(!git_ignore_is_ignored(&ignore, string_literal("tw"), false) &&
              !git_ignore_is_ignored(&ignore, string_literal("th"), false));
        if (!fault_case->is_loaded) CHECK(ignore.arena.used_size == arena_used_size);
        git_ignore_leave_directory(&ignore);
        CHECK(ignore.arena.used_size == arena_used_size);
        git_ignore_destroy(&ignore);
    }

    // An open() that a signal interrupts is repeated, for each of the three kinds of pattern file.
    String excludes_path = path_join(fixture->git.root_path, string_literal("read-fault-excludes"), arena);
    String info_path = path_join(fixture->git.root_path, string_literal("read-fault-info"), arena);
    git_fixture_write_file(&fixture->git, excludes_path, string_literal("global\n"));
    git_fixture_write_file(&fixture->git, info_path, string_literal("info\n"));
    test_work_tree_write_ignore_file(fixture, work_tree_path, String{}, content);
    GitIgnore ignore = {};
    test_open_interrupt_count = 2;
    git_ignore_create(&ignore, work_tree_path, info_path, excludes_path, false);
    CHECK(test_open_interrupt_count == 0 && ignore.patterns.count == 2);
    git_ignore_destroy(&ignore);
    test_open_interrupt_count = 3;
    git_ignore_create(&ignore, work_tree_path, info_path, excludes_path, false);
    CHECK(test_open_interrupt_count == 0 && ignore.patterns.count == 2);
    test_open_interrupt_count = 2;
    git_ignore_enter_directory(&ignore, String{});
    CHECK(test_open_interrupt_count == 0 && ignore.patterns.count == 5 && !ignore.is_truncated);
    CHECK(git_ignore_is_ignored(&ignore, string_literal("global"), false) &&
          git_ignore_is_ignored(&ignore, string_literal("info"), false));
    CHECK(git_ignore_is_ignored(&ignore, string_literal("two"), false));
    git_ignore_destroy(&ignore);
}

// However many patterns are in scope and whatever each costs, one call stops when
// GIT_IGNORE_CALL_WORK_LIMIT steps are spent: the name is then not ignored and is_truncated is set.
static void test_call_work_limit(IgnoreFixture *fixture) {
    Arena *arena = &fixture->arena;
    arena_rewind(arena, 0);
    String work_tree_path = test_work_tree_create(fixture, string_literal("call-limit-work"));
    String excludes_path = path_join(fixture->git.root_path, string_literal("call-limit-excludes"), arena);

    // Patterns without wildcards that are as long as the name cost its size each. The pattern that
    // is tried last is the name: the comparison with it is the last one the steps allow, or the
    // first one they do not.
    constexpr uint64_t NAME_SIZE = 1024;
    constexpr uint64_t COMPARISON_LIMIT = GIT_IGNORE_CALL_WORK_LIMIT / NAME_SIZE;
    String name = repeated_bytes(arena, 'n', NAME_SIZE, String{});
    String other_line = repeated_bytes(arena, 'n', NAME_SIZE - 1, string_literal("x\n"));
    for (uint32_t extra_count = 0; extra_count < 2; extra_count += 1) {
        uint64_t other_count = COMPARISON_LIMIT - 1 + extra_count;
        uint64_t excludes_other_count = other_count / 2;
        StringBuilder excludes = string_builder_create((excludes_other_count + 1) * (NAME_SIZE + 1), arena);
        string_builder_append(&excludes, name);
        string_builder_append_byte(&excludes, '\n');
        for (uint64_t line_index = 0; line_index < excludes_other_count; line_index += 1)
            string_builder_append(&excludes, other_line);
        git_fixture_write_file(&fixture->git, excludes_path, string_builder_string(&excludes));
        StringBuilder content = string_builder_create((other_count - excludes_other_count) * (NAME_SIZE + 1), arena);
        for (uint64_t line_index = excludes_other_count; line_index < other_count; line_index += 1) {
            string_builder_append(&content, other_line);
        }
        test_work_tree_write_ignore_file(fixture, work_tree_path, String{}, string_builder_string(&content));
        GitIgnore ignore = {};
        git_ignore_create(&ignore, work_tree_path, String{}, excludes_path, false);
        git_ignore_enter_directory(&ignore, String{});
        CHECK(ignore.patterns.count == other_count + 1 && !ignore.is_truncated);
        bool is_within_limit = extra_count == 0;
        CHECK(git_ignore_is_ignored(&ignore, name, false) == is_within_limit);
        CHECK(ignore.is_truncated == !is_within_limit);
        // A name of another size costs no step.
        ignore.is_truncated = false;
        CHECK(!git_ignore_is_ignored(&ignore, string_slice(name, 0, NAME_SIZE - 1), false) && !ignore.is_truncated);
        git_ignore_destroy(&ignore);
    }
    git_fixture_write_file(&fixture->git, excludes_path, String{});

    // Matches that each stay below GIT_IGNORE_MATCH_WORK_LIMIT, sixty thousand steps for the long
    // name, and that together would take two hundred million. The first line would ignore the name.
    constexpr uint32_t PATTERN_COUNT = 4000;
    StringBuilder content = string_builder_create(PATTERN_COUNT * 40, arena);
    string_builder_append(&content, string_literal("*b\n"));
    String pattern_line = repeated_bytes(arena, 'a', 30, string_literal("cb\n"));
    for (uint32_t pattern_index = 0; pattern_index < PATTERN_COUNT; pattern_index += 1) {
        string_builder_append_byte(&content, '*');
        string_builder_append(&content, pattern_line);
    }
    test_work_tree_write_ignore_file(fixture, work_tree_path, String{}, string_builder_string(&content));
    GitIgnore ignore = {};
    git_ignore_create(&ignore, work_tree_path, String{}, String{}, false);
    git_ignore_enter_directory(&ignore, String{});
    CHECK(ignore.patterns.count == PATTERN_COUNT + 1);
    CHECK(git_ignore_is_ignored(&ignore, string_literal("ab"), false));
    CHECK(git_ignore_is_ignored(&ignore, repeated_bytes(arena, 'a', 30, string_literal("b")), false));
    CHECK(!ignore.is_truncated);
    String long_name = repeated_bytes(arena, 'a', 2000, string_literal("b"));
    CHECK(!git_ignore_is_ignored(&ignore, long_name, false));
    CHECK(ignore.is_truncated);
    constexpr uint32_t CALL_COUNT = 5;
    TestTimes start_times = test_times_now();
    for (uint32_t call = 0; call < CALL_COUNT; call += 1) CHECK(!git_ignore_is_ignored(&ignore, long_name, false));
    TestTimes call_times = test_times_since(start_times);
    uint64_t call_nanoseconds = call_times.clock_nanoseconds / CALL_COUNT;
    printf("git_ignore: a call given up at the work limit, with %u patterns that take 60000 steps each, takes %llu ns\n",
           PATTERN_COUNT, (unsigned long long)call_nanoseconds);
    // Generous, as in test_work_limit: without the limit of a call this is fifty times as much.
    CHECK(call_times.thread_nanoseconds / CALL_COUNT < 2000ull * 1000 * 1000);
    git_ignore_destroy(&ignore);

    // A "**/" that finds no directory to span looks through the rest of the name for a '/', and
    // those bytes are steps as well: each line costs a little more than the size of the name. The
    // line that is tried last is the name: half the lines that the steps allow leave room for it,
    // twice as many do not.
    constexpr uint64_t SPANNED_NAME_SIZE = 4000;
    String spanned_name = repeated_bytes(arena, 'b', SPANNED_NAME_SIZE - 1, string_literal("a"));
    for (uint32_t case_index = 0; case_index < 2; case_index += 1) {
        bool is_within_limit = case_index == 0;
        uint64_t line_count = GIT_IGNORE_CALL_WORK_LIMIT / SPANNED_NAME_SIZE * (is_within_limit ? 1 : 4) / 2;
        StringBuilder lines = string_builder_create(SPANNED_NAME_SIZE + 1 + line_count * 5, arena);
        string_builder_append(&lines, spanned_name);
        string_builder_append_byte(&lines, '\n');
        for (uint64_t line_index = 0; line_index < line_count; line_index += 1) {
            string_builder_append(&lines, string_literal("**/a\n"));
        }
        test_work_tree_write_ignore_file(fixture, work_tree_path, String{}, string_builder_string(&lines));
        GitIgnore spanned = {};
        git_ignore_create(&spanned, work_tree_path, String{}, String{}, false);
        git_ignore_enter_directory(&spanned, String{});
        CHECK(spanned.patterns.count == line_count + 1 && !spanned.is_truncated);
        CHECK(git_ignore_is_ignored(&spanned, spanned_name, false) == is_within_limit);
        CHECK(spanned.is_truncated == !is_within_limit);
        // A short name costs few steps a line, and in a directory below, "**/" has a '/' to stop at.
        spanned.is_truncated = false;
        CHECK(!git_ignore_is_ignored(&spanned, string_literal("ba"), false));
        CHECK(git_ignore_is_ignored(&spanned, string_literal("a"), false));
        git_ignore_enter_directory(&spanned, string_literal("below"));
        CHECK(git_ignore_is_ignored(&spanned, string_literal("a"), false));
        CHECK(!git_ignore_is_ignored(&spanned, string_literal("ba"), false) && !spanned.is_truncated);
        git_ignore_destroy(&spanned);
    }
}

// One line that is far too long, alone in its file or followed by an ordinary one.
static void test_one_huge_line(IgnoreFixture *fixture) {
    Arena *arena = &fixture->arena;
    arena_rewind(arena, 0);
    String work_tree_path = test_work_tree_create(fixture, string_literal("huge-line-work"));
    const uint64_t sizes[] = {3ull << 20, GIT_IGNORE_FILE_SIZE_LIMIT, 5ull << 20};
    for (uint32_t size_index = 0; size_index < 3; size_index += 1) {
        String content = repeated_bytes(arena, '*', sizes[size_index], string_literal("\nafter\n"));
        test_work_tree_write_ignore_file(fixture, work_tree_path, String{}, content);
        GitIgnore ignore = {};
        git_ignore_create(&ignore, work_tree_path, String{}, String{}, false);
        git_ignore_enter_directory(&ignore, String{});
        bool is_after_read = size_index == 0;
        CHECK(ignore.is_truncated && ignore.patterns.count == (is_after_read ? 1u : 0u));
        CHECK(git_ignore_is_ignored(&ignore, string_literal("after"), false) == is_after_read);
        CHECK(!git_ignore_is_ignored(&ignore, string_literal("anything"), false));
        git_ignore_leave_directory(&ignore);
        CHECK(ignore.arena.used_size <= GIT_IGNORE_PATH_SIZE_LIMIT + work_tree_path.size + 64);
        git_ignore_destroy(&ignore);
    }
    test_work_tree_write_ignore_file(fixture, work_tree_path, String{}, String{});
}

// Brackets inside brackets, opened and never closed, thousands deep or in a row.
static void test_bracket_nesting(IgnoreFixture *fixture) {
    Arena *arena = &fixture->arena;
    arena_rewind(arena, 0);
    String work_tree_path = test_work_tree_create(fixture, string_literal("nesting-work"));
    StringBuilder content = string_builder_create(1 << 16, arena);
    string_builder_append(&content, repeated_bytes(arena, '[', 4000, string_literal("\n")));
    string_builder_append(&content, repeated_bytes(arena, '[', 2000, string_literal("]\n")));
    string_builder_append_byte(&content, '[');
    string_builder_append(&content, repeated_bytes(arena, 'a', 4000, string_literal("]z\n")));
    for (uint32_t index = 0; index < 1300; index += 1) string_builder_append(&content, string_literal("[a]"));
    string_builder_append(&content, string_literal("y\n"));
    for (uint32_t index = 0; index < 300; index += 1) string_builder_append(&content, string_literal("[[:alpha:]"));
    string_builder_append(&content, string_literal("]x\n"));
    for (uint32_t index = 0; index < 300; index += 1) string_builder_append(&content, string_literal("[[:alpha:"));
    string_builder_append(&content, string_literal("]v\n"));
    for (uint32_t index = 0; index < 1000; index += 1) string_builder_append(&content, string_literal("[[:a"));
    string_builder_append(&content, string_literal("]w\n"));
    for (uint32_t index = 0; index < 1000; index += 1) string_builder_append(&content, string_literal("*[!"));
    string_builder_append(&content, string_literal("\n"));
    CHECK(!content.is_truncated);
    test_work_tree_write_ignore_file(fixture, work_tree_path, String{}, string_builder_string(&content));
    GitIgnore ignore = {};
    git_ignore_create(&ignore, work_tree_path, String{}, String{}, false);
    git_ignore_enter_directory(&ignore, String{});
    CHECK(!ignore.is_truncated);
    // The first and the last line are bracket expressions without an end, and the one for "v" names
    // a class that does not exist: they match nothing.
    CHECK(ignore.patterns.count == 5);
    CHECK(git_ignore_is_ignored(&ignore, string_literal("["), false));
    CHECK(!git_ignore_is_ignored(&ignore, string_literal("]"), false));
    CHECK(git_ignore_is_ignored(&ignore, string_literal("az"), false));
    CHECK(!git_ignore_is_ignored(&ignore, string_literal("bz"), false));
    CHECK(git_ignore_is_ignored(&ignore, repeated_bytes(arena, 'a', 1300, string_literal("y")), false));
    CHECK(!git_ignore_is_ignored(&ignore, repeated_bytes(arena, 'a', 1299, string_literal("y")), false));
    CHECK(git_ignore_is_ignored(&ignore, string_literal("qx"), false));
    CHECK(git_ignore_is_ignored(&ignore, string_literal("[x"), false));
    CHECK(!git_ignore_is_ignored(&ignore, string_literal("1x"), false));
    CHECK(!git_ignore_is_ignored(&ignore, string_literal("av"), false));
    CHECK(git_ignore_is_ignored(&ignore, string_literal(":w"), false));
    CHECK(git_ignore_is_ignored(&ignore, string_literal("aw"), false));
    CHECK(git_ignore_is_ignored(&ignore, string_literal("[w"), false));
    CHECK(!git_ignore_is_ignored(&ignore, string_literal("pw"), false));
    // A thousand "[:" without a class behind them cost one pass each time a byte is tried, not a thousand.
    String long_pattern_name = repeated_bytes(arena, ':', 4000, string_literal("w"));
    uint64_t start_time = time_now_nanoseconds();
    for (uint32_t call = 0; call < 100; call += 1) CHECK(!git_ignore_is_ignored(&ignore, long_pattern_name, false));
    printf("git_ignore: a name of 4000 bytes against a bracket expression of 4000 bytes takes %llu ns\n",
           (unsigned long long)((time_now_nanoseconds() - start_time) / 100));
    CHECK(!git_ignore_is_ignored(&ignore, repeated_bytes(arena, '[', 4000, String{}), false));
    git_ignore_destroy(&ignore);
}

// Bytes that are no text: zero bytes, lone carriage returns, invalid and unusual UTF-8.
static void test_invalid_bytes(IgnoreFixture *fixture) {
    Arena *arena = &fixture->arena;
    arena_rewind(arena, 0);
    work_tree_create_directory(fixture, string_literal("bytes"));
    work_tree_write_file(
        fixture, string_literal("bytes/.gitignore"),
        string_literal("ab\0cd\n\xff\xfe*\n[\x80-\xbf]z\ncaf\xc3\xa9\n\xc3\x89t\xc3\xa9\nlone\rcr\n\r\n\0\n#\0x\n\0#y\n"
                       "\xc0\xaf\n\xed\xa0\x80?\n*\xf4\x90\x80\x80\n"));
    check_queries(
        fixture,
        "+bytes/ab|-bytes/abcd|-bytes/cd|+bytes/\xff\xfeX|+bytes/\xff\xfe|-bytes/\xff|+bytes/\x90z|-bytes/\xc0z"
        "|+bytes/caf\xc3\xa9|-bytes/cafe|-bytes/caf\xc3|+bytes/\xc3\x89t\xc3\xa9|-bytes/\xc3\xa9t\xc3\xa9"
        "|-bytes/\xc3\x89T\xc3\xa9|+bytes/lone\rcr|-bytes/lone|-bytes/y|-bytes/x|-bytes/#|-bytes/\r"
        "|+bytes/\xc0\xaf|+bytes/\xed\xa0\x80q|-bytes/\xed\xa0\x80|+bytes/q\xf4\x90\x80\x80|+bytes/\xf4\x90\x80\x80",
        false);
    // Case is folded for ASCII letters only, whatever the bytes around them are.
    check_queries(
        fixture,
        "+bytes/AB|+bytes/CAF\xc3\xa9|-bytes/caf\xc3\x89|+bytes/\xc3\x89T\xc3\xa9|-bytes/\xc3\xa9t\xc3\xa9|+bytes/LONE\rCR"
        "|+bytes/\xff\xfex|+bytes/\x90Z",
        true);
}

struct TreeNode {
    String name;
    String path;                  // relative to the work tree; empty for the work tree itself, which is node 0
    uint32_t parent_index;
    uint32_t first_child_index;   // the children of a directory follow one another
    uint32_t child_count;
    bool is_directory;
    bool is_ignored;              // as git_ignore says: itself, or a directory above it
};

struct WalkFrame {
    uint32_t node_index;
    uint32_t next_child;
};

// A tree that looks like a project: source directories, build output, and a .gitignore here and
// there. Returns the number of nodes; `ignore_file_contents[node]` is empty for a directory without one.
static uint32_t tree_generate(TreeNode *nodes, String *ignore_file_contents, uint32_t node_limit, uint32_t file_target,
                              uint64_t *random_state, Arena *arena) {
    static const char *const DIRECTORY_NAMES[] = {"src",  "lib", "build",       "out",    "node_modules", "test",
                                                  "docs", "tmp", "cache",       "vendor", "include",      "gen",
                                                  "obj",  "bin", "third_party", "assets"};
    static const char *const FILE_STEMS[] = {"main",  "util",   "test",  "data", "gen_parser",
                                             "index", "README", "notes", "core", "x"};
    static const char *const FILE_EXTENSIONS[] = {"c",   "h",  "o", "log", "tmp", "txt", "md",
                                                  "pyc", "py", "a", "d",   "bak", "swp"};
    static const char *const SPECIAL_NAMES[] = {"Makefile", ".DS_Store",   "core",  "tags",
                                                "keep.log", "important.o", "a.out", "#x#"};
    static const char *const FILE_PATTERNS[] = {
        "*.o",
        "*.log",
        "*.tmp",
        "*.py[co]",
        "!keep.log",
        "docs/**/*.md",
        "/src/*/gen_*",
        "test?.c",
        "!important.o",
        ".DS_Store",
        "*.sw?",
        "!/cache/data*.txt",
        "**/bin/*.a",
        "*.d",
        "tags",
        "[Mm]akefile",
        "!*.h",
        "core",
        "x[0-9].*",
        "/lib/**/test*",
        "*~",
        "\\#*#",
        "*.bak",
        "a.out",
        "include/**/x*.h",
        "/*.txt",
        "!*.o",
        "!*.log",
        "data*",
        "**/notes*.txt",
    };
    static const char *const DIRECTORY_PATTERNS[] = {"build/", "/out",    "**/tmp/", "node_modules/",
                                                     "/gen/",  "cache",   "obj/**",  "vendor/*/docs/",
                                                     "!src/",  "!/docs/", "!build/", "bin"};
    constexpr uint32_t FILE_PATTERN_COUNT = sizeof(FILE_PATTERNS) / sizeof(FILE_PATTERNS[0]);
    constexpr uint32_t DIRECTORY_PATTERN_COUNT = sizeof(DIRECTORY_PATTERNS) / sizeof(DIRECTORY_PATTERNS[0]);
    uint32_t directory_target = file_target / 22 + 1;
    uint32_t node_count = 1;
    uint32_t directory_count = 1;
    uint32_t file_count = 0;
    nodes[0] = {};
    nodes[0].parent_index = INVALID_INDEX;
    nodes[0].is_directory = true;
    for (uint32_t node_index = 0; node_index < node_count; node_index += 1) {
        if (!nodes[node_index].is_directory) continue;
        String directory_path = nodes[node_index].path;
        bool has_ignore_file = node_index == 0 || random_chance(random_state, 15);
        if (node_index == 0) {
            ignore_file_contents[0] = string_literal("*.o\n*.log\n!keep.log\n*.py[co]\n.DS_Store\n*.sw?\n[Mm]akefile\ncore\n"
                                                     "docs/**/*.md\n*~\n/out/*.txt\n**/gen/x*\n");
        } else if (has_ignore_file) {
            StringBuilder content = string_builder_create(512, arena);
            uint32_t line_count = 1 + random_below(random_state, 8);
            for (uint32_t line_index = 0; line_index < line_count; line_index += 1) {
                const char *pattern = random_chance(random_state, 12)
                                          ? DIRECTORY_PATTERNS[random_below(random_state, DIRECTORY_PATTERN_COUNT)]
                                          : FILE_PATTERNS[random_below(random_state, FILE_PATTERN_COUNT)];
                string_builder_append(&content, string_from_c_string(pattern));
                string_builder_append_byte(&content, '\n');
            }
            ignore_file_contents[node_index] = string_builder_string(&content);
        }
        uint32_t child_directory_count = directory_count < directory_target ? random_below(random_state, 6) : 0;
        if (node_index == 0) child_directory_count = 8;
        uint32_t child_file_count = file_count < file_target ? 5 + random_below(random_state, 36) : 0;
        if (node_count + child_directory_count + child_file_count > node_limit) break;
        nodes[node_index].first_child_index = node_count;
        nodes[node_index].child_count = child_directory_count + child_file_count;
        uint32_t first_name_index = random_below(random_state, 16);
        for (uint32_t child = 0; child < child_directory_count + child_file_count; child += 1) {
            StringBuilder name = string_builder_create(48, arena);
            bool is_directory = child < child_directory_count;
            if (is_directory) {
                string_builder_append(&name, string_from_c_string(DIRECTORY_NAMES[(first_name_index + child) % 16]));
            } else if (random_chance(random_state, 5)) {
                // A name may come up twice in one directory; the second one is told apart by a number.
                string_builder_append(&name, string_from_c_string(SPECIAL_NAMES[random_below(random_state, 8)]));
                if (random_chance(random_state, 50)) string_builder_append_uint64(&name, child);
            } else {
                string_builder_append(&name, string_from_c_string(FILE_STEMS[random_below(random_state, 10)]));
                string_builder_append_uint64(&name, child);
                string_builder_append_byte(&name, '.');
                string_builder_append(&name, string_from_c_string(FILE_EXTENSIONS[random_below(random_state, 13)]));
            }
            TreeNode *node = &nodes[node_count];
            *node = {};
            node->name = string_builder_string(&name);
            node->path = relative_path_join(directory_path, node->name, arena);
            node->parent_index = node_index;
            node->is_directory = is_directory;
            node_count += 1;
            if (is_directory) directory_count += 1;
            if (!is_directory) file_count += 1;
        }
    }
    return node_count;
}

// A walk over a generated tree the way the list of changed files will do it: enter a directory,
// ask about each entry, do not enter what is ignored, leave. Every entry is then put to git.
static void test_walk_against_git(IgnoreFixture *fixture) {
    uint64_t random_state = 0x1D0C5EED0004ull;
    Arena *arena = &fixture->arena;
    arena_rewind(arena, 0);
    uint32_t file_target = memory_is_guarded() ? 4000 : 100000;
    uint32_t node_limit = file_target + file_target / 4 + 1024;
    TreeNode *nodes = arena_allocate_array<TreeNode>(arena, node_limit);
    String *ignore_file_contents = arena_allocate_array<String>(arena, node_limit);
    String *paths = arena_allocate_array<String>(arena, node_limit);
    bool *is_ignored_by_git = arena_allocate_array<bool>(arena, node_limit);
    ASSERT(nodes != nullptr && ignore_file_contents != nullptr && paths != nullptr && is_ignored_by_git != nullptr);
    uint32_t node_count = tree_generate(nodes, ignore_file_contents, node_limit, file_target, &random_state, arena);

    // The work tree of the fixture is used, below one directory, so that git can be asked about it.
    String tree_path = string_literal("walk");
    uint32_t directory_count = 0;
    uint32_t ignore_file_count = 0;
    for (uint32_t node_index = 0; node_index < node_count; node_index += 1) {
        TreeNode *node = &nodes[node_index];
        node->path = relative_path_join(tree_path, node->path, arena);
        paths[node_index] = node->path;
        if (!node->is_directory) continue;
        directory_count += 1;
        work_tree_create_directory(fixture, node->path);
        if (ignore_file_contents[node_index].size == 0) continue;
        ignore_file_count += 1;
        work_tree_write_file(fixture, path_join(node->path, string_literal(".gitignore"), arena),
                             ignore_file_contents[node_index]);
    }
    git_fixture_write_file(&fixture->git, fixture->global_excludes_path, string_literal("*.swp\n.DS_Store\n"));
    git_fixture_write_file(&fixture->git, fixture->info_exclude_path, string_literal("*.bak\n/walk/assets/\n"));

    GitIgnore ignore = ignore_create(fixture, false);
    WalkFrame frames[GIT_IGNORE_DEPTH_LIMIT] = {};
    uint32_t frame_count = 0;
    uint64_t asked_count = 0;
    uint64_t entered_count = 0;
    uint64_t pattern_count_sum = 0;
    uint64_t start_time = time_now_nanoseconds();
    git_ignore_enter_directory(&ignore, String{});
    bool is_tree_ignored = git_ignore_is_ignored(&ignore, tree_path, true);
    git_ignore_enter_directory(&ignore, tree_path);
    frames[0] = {0, 0};
    frame_count = 1;
    while (frame_count > 0) {
        WalkFrame *frame = &frames[frame_count - 1];
        const TreeNode *directory = &nodes[frame->node_index];
        if (frame->next_child == directory->child_count) {
            git_ignore_leave_directory(&ignore);
            frame_count -= 1;
            continue;
        }
        uint32_t child_index = directory->first_child_index + frame->next_child;
        frame->next_child += 1;
        TreeNode *child = &nodes[child_index];
        child->is_ignored = git_ignore_is_ignored(&ignore, child->name, child->is_directory);
        asked_count += 1;
        pattern_count_sum += ignore.patterns.count;
        if (child->is_directory && !child->is_ignored && frame_count < GIT_IGNORE_DEPTH_LIMIT) {
            git_ignore_enter_directory(&ignore, child->name);
            entered_count += 1;
            frames[frame_count] = {child_index, 0};
            frame_count += 1;
        }
    }
    git_ignore_leave_directory(&ignore);
    uint64_t walk_nanoseconds = time_now_nanoseconds() - start_time;
    CHECK(!is_tree_ignored && ignore.depth == 0 && ignore.directory_path_size == 0 && !ignore.is_truncated);
    git_ignore_destroy(&ignore);
    // A parent comes before its children, so one pass carries "ignored" down the tree.
    for (uint32_t node_index = 1; node_index < node_count; node_index += 1) {
        if (nodes[nodes[node_index].parent_index].is_ignored) nodes[node_index].is_ignored = true;
    }

    git_check_ignore(fixture, paths + 1, node_count - 1, false, is_ignored_by_git + 1);
    uint64_t ignored_count = 0;
    uint64_t mismatch_count = 0;
    for (uint32_t node_index = 1; node_index < node_count; node_index += 1) {
        if (is_ignored_by_git[node_index]) ignored_count += 1;
        if (nodes[node_index].is_ignored == is_ignored_by_git[node_index]) continue;
        mismatch_count += 1;
        if (mismatch_count <= 10) {
            fprintf(stderr, "walk: '");
            test_print_bytes(nodes[node_index].path);
            fprintf(stderr, "' (directory %d): git_ignore %d, git %d\n", nodes[node_index].is_directory,
                    nodes[node_index].is_ignored, is_ignored_by_git[node_index]);
        }
    }
    CHECK(mismatch_count == 0);
    CHECK(ignored_count > node_count / 20 && ignored_count < node_count - node_count / 20);
    printf("git_ignore: walk over %u entries in %u directories with %u .gitignore files: %llu ms; %llu entries asked about, "
           "%llu ns each with %llu patterns in scope on average; %llu directories entered; git ignores %llu entries\n",
           node_count - 1, directory_count, ignore_file_count, (unsigned long long)(walk_nanoseconds / 1000000),
           (unsigned long long)asked_count, (unsigned long long)(walk_nanoseconds / maximum<uint64_t>(asked_count, 1)),
           (unsigned long long)(pattern_count_sum / maximum<uint64_t>(asked_count, 1)), (unsigned long long)entered_count,
           (unsigned long long)ignored_count);
    git_fixture_write_file(&fixture->git, fixture->global_excludes_path, String{});
    git_fixture_write_file(&fixture->git, fixture->info_exclude_path, String{});
}

// The cost of one git_ignore_is_ignored with 200 patterns in scope, none of which matches.
static void measure_patterns_in_scope(IgnoreFixture *fixture) {
    static const char *const KIND_NAMES[] = {"literal names", "names with wildcards", "literal paths",
                                             "paths with wildcards"};
    Arena *arena = &fixture->arena;
    arena_rewind(arena, 0);
    String work_tree_path = test_work_tree_create(fixture, string_literal("measure-work"));
    constexpr uint32_t PATTERN_COUNT = 200;
    constexpr uint32_t NAME_COUNT = 1000;
    String *names = arena_allocate_array<String>(arena, NAME_COUNT);
    for (uint32_t name_index = 0; name_index < NAME_COUNT; name_index += 1) {
        StringBuilder name = string_builder_create(32, arena);
        string_builder_append(&name, name_index % 2 == 0 ? string_literal("module_") : string_literal("test_"));
        string_builder_append_uint64(&name, name_index);
        string_builder_append(&name, name_index % 3 == 0 ? string_literal(".cpp") : string_literal(".h"));
        names[name_index] = string_builder_string(&name);
    }
    uint64_t used_size_before_kinds = arena->used_size;
    for (uint32_t kind = 0; kind < 4; kind += 1) {
        arena_rewind(arena, used_size_before_kinds);
        StringBuilder content = string_builder_create(PATTERN_COUNT * 64, arena);
        for (uint32_t pattern_index = 0; pattern_index < PATTERN_COUNT; pattern_index += 1) {
            if (kind == 0) {
                string_builder_append(&content,
                                      pattern_index % 2 == 0 ? string_literal("module_") : string_literal("generated_"));
                string_builder_append_uint64(&content, pattern_index + 5000);
                string_builder_append(&content, string_literal(".cpp\n"));
            } else if (kind == 1) {
                // A third each: an ending that no name has, an ending that every other name has, a beginning.
                if (pattern_index % 3 == 0) string_builder_append(&content, string_literal("*.o"));
                if (pattern_index % 3 == 1) string_builder_append(&content, string_literal("*_x[0-9].h"));
                if (pattern_index % 3 == 2) string_builder_append(&content, string_literal("module_*.gen"));
                string_builder_append_uint64(&content, pattern_index);
                string_builder_append_byte(&content, '\n');
            } else if (kind == 2) {
                string_builder_append(&content, string_literal("/src/core/module_"));
                string_builder_append_uint64(&content, pattern_index + 5000);
                string_builder_append(&content, string_literal(".cpp\n"));
            } else {
                if (pattern_index % 2 == 0) string_builder_append(&content, string_literal("src/**/generated_"));
                if (pattern_index % 2 == 1) string_builder_append(&content, string_literal("/src/*/module_*_"));
                string_builder_append_uint64(&content, pattern_index);
                string_builder_append(&content, string_literal(".h\n"));
            }
        }
        test_work_tree_write_ignore_file(fixture, work_tree_path, String{}, string_builder_string(&content));
        GitIgnore ignore = {};
        git_ignore_create(&ignore, work_tree_path, String{}, String{}, false);
        git_ignore_enter_directory(&ignore, String{});
        git_ignore_enter_directory(&ignore, string_literal("src"));
        git_ignore_enter_directory(&ignore, string_literal("core"));
        CHECK(ignore.patterns.count == PATTERN_COUNT && !ignore.is_truncated);
        uint32_t round_count = memory_is_guarded() ? 2 : 50;
        uint64_t ignored_count = 0;
        uint64_t start_time = time_now_nanoseconds();
        for (uint32_t round = 0; round < round_count; round += 1) {
            for (uint32_t name_index = 0; name_index < NAME_COUNT; name_index += 1) {
                if (git_ignore_is_ignored(&ignore, names[name_index], false)) ignored_count += 1;
            }
        }
        uint64_t call_nanoseconds = (time_now_nanoseconds() - start_time) / ((uint64_t)round_count * NAME_COUNT);
        CHECK(ignored_count == 0);
        printf("git_ignore: one name against %u patterns, %s: %llu ns\n", PATTERN_COUNT, KIND_NAMES[kind],
               (unsigned long long)call_nanoseconds);
        git_ignore_destroy(&ignore);
    }
    test_work_tree_write_ignore_file(fixture, work_tree_path, String{}, String{});
}

int32_t main() {
    IgnoreFixture fixture = ignore_fixture_create();
    test_rules(&fixture);
    test_bracket_expressions_against_git(&fixture);
    test_precedence(&fixture);
    test_unusual_pattern_files(&fixture);
    test_directory_stack(&fixture);
    test_depth_limit(&fixture);
    test_path_size_limit(&fixture);
    test_invalid_directory_names(&fixture);
    test_file_size_limit(&fixture);
    test_pattern_size_limit(&fixture);
    test_million_identical_lines(&fixture);
    test_arena_limit(&fixture);
    test_long_paths(&fixture);
    test_many_stars_against_long_run(&fixture);
    test_double_stars_against_deep_path(&fixture);
    test_work_limit(&fixture);
    test_call_work_limit(&fixture);
    test_pattern_file_read_faults(&fixture);
    test_one_huge_line(&fixture);
    test_bracket_nesting(&fixture);
    test_invalid_bytes(&fixture);
    test_random_patterns_against_model(&fixture);
    test_random_patterns_against_git(&fixture);
    test_walk_against_git(&fixture);
    measure_patterns_in_scope(&fixture);
    ignore_fixture_destroy(&fixture);
    return test_finish("git_ignore");
}
