#pragma once

#include <cstdarg>
#include <sys/stat.h>

#include "app_test_helpers.h"
#include "platform/platform_test.h"
#include "test_git_fixture.h"

// What the tests of project_git share: fixture repositories made by the git program below the
// directory of the test, the application running headless beside them, and the git program as the
// oracle for bases and hunks. The git program and the reader under test see no configuration of
// the user or the system.

constexpr uint64_t GIT_OUTPUT_ARENA_SIZE = 4ull << 30;
constexpr uint64_t GIT_SMALL_OUTPUT_CAPACITY = 1ull << 16;

// As test_git_end_test, for tests that end watches. A watch holds a descriptor per directory of its
// path. The platform gives a removed watch back to the system on a thread of its own, and the
// system closes the descriptors on another: some milliseconds after platform_unwatch_directory
// returned, and many seconds after on a busy machine. So the count waits for them, up to two
// minutes and up to 3 s once a test has left descriptors open, and when it falls below what was
// counted first (the watches of the first run were still open then), the lower count is what the
// tests after it are held to.
static inline void end_test(const char *test_name) {
    static uint64_t last_nanoseconds = 0;
    static uint32_t descriptor_count = 0;
    static uint64_t wait_nanoseconds = 120000000000ull;
    uint64_t start_nanoseconds = time_now_nanoseconds();
    if (last_nanoseconds == 0) {
        // The first count is taken when the number has stayed the same for a fifth of a second.
        descriptor_count = test_git_descriptor_count();
        uint64_t stable_nanoseconds = time_now_nanoseconds();
        while (time_now_nanoseconds() - stable_nanoseconds < 200000000ull &&
               time_now_nanoseconds() - start_nanoseconds < 3000000000ull) {
            usleep(1000);
            uint32_t count = test_git_descriptor_count();
            if (count != descriptor_count) stable_nanoseconds = time_now_nanoseconds();
            descriptor_count = count;
        }
    } else {
        printf("%-44s %8.0f ms\n", test_name, (double)(start_nanoseconds - last_nanoseconds) / 1e6);
        uint32_t count = test_git_descriptor_count();
        while (count > descriptor_count && time_now_nanoseconds() - start_nanoseconds < wait_nanoseconds) {
            usleep(1000);
            count = test_git_descriptor_count();
        }
        CHECK(count <= descriptor_count);
        if (count > descriptor_count) {
            printf("  %s left %u descriptors open\n", test_name, count - descriptor_count);
            wait_nanoseconds = 3000000000ull;
        }
        descriptor_count = minimum(descriptor_count, count);
    }
    last_nanoseconds = time_now_nanoseconds();
}

static Arena git_arena;

static inline void project_git_tests_begin() {
    app_tests_begin();
    git_arena = arena_create(GIT_OUTPUT_ARENA_SIZE);
    String home = test_path(&files, "home");
    CHECK(mkdir(test_c_string(home), 0755) == 0);
    test_git_environment_set(home);
    // The system frameworks keep descriptors of their own from the first window on: they are open
    // before test_git_end_test counts for the first time.
    app_begin(320, 200, 1.0f, nullptr, 0);
    app_end();
    end_test("");
}

static inline void project_git_tests_end() {
    arena_destroy(&git_arena);
    test_files_end(&files);
}

// Runs a shell command in `directory` that must succeed; returns what it printed without the
// newlines at its end.
__attribute__((format(printf, 2, 3))) static inline String git(String directory, const char *format, ...) {
    char command[TEST_GIT_COMMAND_SIZE_LIMIT];
    va_list arguments;
    va_start(arguments, format);
    int32_t size = vsnprintf(command, sizeof(command), format, arguments);
    va_end(arguments);
    ASSERT(size >= 0 && (uint64_t)size < sizeof(command));
    String output = {};
    int32_t status =
        test_git_command_run(&git_arena, directory, string_from_c_string(command), GIT_SMALL_OUTPUT_CAPACITY, &output);
    test_check_count += 1;
    if (status != 0) {
        fprintf(stderr, "command failed with status %d: %s\n", status, command);
        test_report_failure("fixture command", __FILE__, __LINE__);
    }
    arena_rewind(&git_arena, git_arena.used_size - (GIT_SMALL_OUTPUT_CAPACITY - output.size));
    while (output.size > 0 && output.data[output.size - 1] == '\n') output.size -= 1;
    return output;
}

// What a command prints, byte for byte, up to `capacity` bytes.
static inline String git_bytes(String directory, const char *command, uint64_t capacity) {
    String output = {};
    int32_t status = test_git_command_run(&git_arena, directory, string_from_c_string(command), capacity, &output);
    CHECK(status == 0);
    return output;
}

static inline String path_in(String directory, const char *name) {
    String path = path_join(directory, string_from_c_string(name), &git_arena);
    ASSERT(path.data != nullptr);
    return path;
}

static inline void write_file(String directory, const char *name, const char *content) {
    CHECK(test_file_write(path_in(directory, name), string_from_c_string(content)));
}

// A new repository <test directory>/<name> on the branch main; the path is resolved, as the
// application sees it.
static inline String repository_create(const char *name, const char *init_options) {
    git(files.directory, "git init -q -b main %s '%s'", init_options, name);
    String resolved = {};
    CHECK(file_path_resolve(test_path(&files, name), &git_arena, &resolved) == FileResult::Ok);
    return resolved;
}

static inline void commit_all(String directory, const char *message) {
    git(directory, "git add -A && git commit -q --allow-empty -m '%s'", message);
}

// A shell command as git() runs it, and then the report of what it changed on disk at and below
// `directory` to the watches of the application, which are silent in a test: the directories the
// system would name (app_report_tree_changes). The application takes the report with the next
// frame that gets the events of the platform (pump_events, app_run_platform_frame).
__attribute__((format(printf, 2, 3))) static inline void git_reported(String directory, const char *format, ...) {
    char command[TEST_GIT_COMMAND_SIZE_LIMIT];
    va_list arguments;
    va_start(arguments, format);
    int32_t size = vsnprintf(command, sizeof(command), format, arguments);
    va_end(arguments);
    ASSERT(size >= 0 && (uint64_t)size < sizeof(command));
    uint64_t used_size = git_arena.used_size;
    AppTreeState state = app_tree_state_take(directory, &git_arena);
    git(directory, "%s", command);
    app_report_tree_changes(&state, &git_arena);
    arena_rewind(&git_arena, used_size);
}

static inline void commit_all_reported(String directory, const char *message) {
    git_reported(directory, "git add -A && git commit -q --allow-empty -m '%s'", message);
}

static inline uint32_t project_of(String directory) {
    for (uint32_t index = 0; index < APP_PROJECT_LIMIT; index += 1) {
        if (app.projects[index].is_used && string_equals(project_path(&app, index), directory)) return index;
    }
    return INVALID_INDEX;
}

static inline const GitRepository *project_repository(uint32_t project_index) {
    const ProjectGit *project_git = &app.projects[project_index].git;
    if (project_git->repository_state != ProjectGitRepositoryState::Open) return nullptr;
    return &app.git_tables.repositories[project_git->repository_index].values[0];
}

static inline uint32_t used_repository_count() {
    uint32_t count = 0;
    for (uint32_t index = 0; index < PROJECT_GIT_REPOSITORY_LIMIT; index += 1) {
        count += app.git_tables.repositories[index].is_used ? 1 : 0;
    }
    return count;
}

static inline uint32_t used_base_count() {
    uint32_t count = 0;
    for (uint32_t index = 0; index < PROJECT_GIT_BASE_LIMIT; index += 1)
        count += app.git_tables.bases[index].is_used ? 1 : 0;
    return count;
}

// The base in use of a project that has resolved one, else null.
static inline const ProjectGitBase *project_base(uint32_t project_index) {
    const ProjectGit *project_git = &app.projects[project_index].git;
    if (project_git->base_state != ProjectGitBaseState::Resolved || project_git->base_index == INVALID_INDEX) return nullptr;
    return &app.git_tables.bases[project_git->base_index];
}

// True when the base commit of the project is what the git program calls `revision`.
static inline bool base_commit_is(uint32_t project_index, String directory, const char *revision) {
    const ProjectGit *project_git = &app.projects[project_index].git;
    const GitRepository *repository = project_repository(project_index);
    if (repository == nullptr || project_base(project_index) == nullptr || !project_git->has_base_commit) return false;
    GitObjectId expected = test_git_id(git(directory, "git rev-parse '%s^{commit}'", revision), repository->object_id_size);
    return git_object_id_equals(project_git->base_commit_id, expected);
}

// True when the files of the base are those the git program lists for `revision`, with their
// object ids and in its order.
static inline bool base_files_are(uint32_t project_index, String directory, const char *revision) {
    const ProjectGitBase *base = project_base(project_index);
    const GitRepository *repository = project_repository(project_index);
    if (base == nullptr || repository == nullptr) return false;
    uint64_t used_size = git_arena.used_size;
    StringBuilder command = string_builder_create(1024, &git_arena);
    string_builder_append(&command,
                          string_literal("git -c core.quotePath=false ls-tree -r -z --format='%(objectname) %(path)' "));
    string_builder_append(&command, string_from_c_string(revision));
    string_builder_append_byte(&command, 0);
    String listing = git_bytes(directory, (const char *)command.data, 64ull << 20);
    uint64_t offset = 0;
    uint32_t file_index = 0;
    bool is_equal = true;
    uint64_t digit_count = 2 * (uint64_t)repository->object_id_size;
    while (offset < listing.size && is_equal) {
        uint64_t end_offset = string_find_byte(listing, 0, offset);
        if (end_offset == INVALID_OFFSET || file_index == base->file_count) {
            is_equal = false;
            break;
        }
        String line = string_slice(listing, offset, end_offset);
        const GitTreeFile *file = &base->files[file_index];
        GitObjectId id = test_git_id(string_slice(line, 0, digit_count), repository->object_id_size);
        is_equal =
            git_object_id_equals(file->id, id) && string_equals(file->path, string_slice(line, digit_count + 1, line.size));
        offset = end_offset + 1;
        file_index += 1;
    }
    arena_rewind(&git_arena, used_size);
    return is_equal && file_index == base->file_count;
}

static inline uint32_t used_diff_base_count() {
    uint32_t count = 0;
    for (uint32_t index = 0; index < PROJECT_GIT_DIFF_BASE_LIMIT; index += 1) {
        count += app.git_tables.diff_bases[index].is_used ? 1 : 0;
    }
    return count;
}

// The tab of the active project that shows `path`, or INVALID_INDEX.
static inline uint32_t tab_of(String path) {
    if (app.active_project_index == INVALID_INDEX) return INVALID_INDEX;
    const Project *project = &app.projects[app.active_project_index];
    for (uint32_t position = 0; position < project->tab_count; position += 1) {
        uint32_t tab_index = project->tab_indices[position];
        if (string_equals(app_document_path(&app, app.tabs[tab_index].document_index), path)) return tab_index;
    }
    return INVALID_INDEX;
}

// The offsets at which the lines of `text` start, and behind them the size of the text. The lines
// are those of a diff (diff/diff.h): what a newline ends, and what follows the last newline when
// that is not empty.
static inline uint64_t *line_offsets(String text, uint64_t *line_count) {
    uint64_t count = text.size > 0 && text.data[text.size - 1] != '\n' ? 1 : 0;
    for (uint64_t offset = 0; offset < text.size; offset += 1) count += text.data[offset] == '\n' ? 1 : 0;
    uint64_t *offsets = arena_allocate_array<uint64_t>(&git_arena, count + 1);
    ASSERT(offsets != nullptr);
    uint64_t line = 1;
    offsets[0] = 0;
    for (uint64_t offset = 0; offset + 1 < text.size; offset += 1) {
        if (text.data[offset] != '\n') continue;
        offsets[line] = offset + 1;
        line += 1;
    }
    offsets[count] = text.size;
    *line_count = count;
    return offsets;
}

// True when `hunks` are valid for the two texts and replacing the base lines of every hunk by its
// document lines turns `base_text` into `document_text`: outside the hunks the lines are equal,
// newline for newline.
static inline bool hunks_turn_into(const DiffHunk *hunks, uint64_t hunk_count, String base_text, String document_text) {
    uint64_t used_size = git_arena.used_size;
    uint64_t base_line_count = 0;
    uint64_t document_line_count = 0;
    const uint64_t *base_offsets = line_offsets(base_text, &base_line_count);
    const uint64_t *document_offsets = line_offsets(document_text, &document_line_count);
    uint64_t base_line = 0;
    uint64_t document_line = 0;
    bool is_exact = true;
    for (uint64_t index = 0; index <= hunk_count && is_exact; index += 1) {
        uint64_t base_end_line = index < hunk_count ? hunks[index].base_first_line : base_line_count;
        uint64_t document_end_line = index < hunk_count ? hunks[index].document_first_line : document_line_count;
        is_exact = base_end_line >= base_line && base_end_line <= base_line_count &&
                   document_end_line <= document_line_count &&
                   base_end_line - base_line == document_end_line - document_line;
        // Hunks never touch: at least one equal line lies between two of them.
        if (is_exact && index > 0 && index < hunk_count) is_exact = base_end_line > base_line;
        if (!is_exact) break;
        String base_part = string_slice(base_text, base_offsets[base_line], base_offsets[base_end_line]);
        String document_part =
            string_slice(document_text, document_offsets[document_line], document_offsets[document_end_line]);
        is_exact = string_equals(base_part, document_part);
        if (index == hunk_count) break;
        is_exact = is_exact && hunks[index].base_line_count + hunks[index].document_line_count > 0 &&
                   hunks[index].base_line_count <= base_line_count - base_end_line &&
                   hunks[index].document_line_count <= document_line_count - document_end_line;
        base_line = base_end_line + hunks[index].base_line_count;
        document_line = document_end_line + hunks[index].document_line_count;
    }
    arena_rewind(&git_arena, used_size);
    return is_exact;
}

// What `git show <revision>:<path>` prints: the file at the base, byte for byte.
static inline String base_file_bytes(String directory, const char *revision, const char *path) {
    char command[1024];
    snprintf(command, sizeof(command), "git show '%s:%s'", revision, path);
    return git_bytes(directory, command, 64ull << 20);
}

// True when the tab compares with a file at the base and its hunks turn `base_text` into the
// document as it is now.
static inline bool tab_hunks_are_exact(uint32_t tab_index, String base_text) {
    const Tab *tab = &app.tabs[tab_index];
    const DiffBase *diff_base = project_git_tab_diff_base(&app, tab_index);
    if (diff_base == nullptr || tab->diff.base_kind != DiffBaseKind::Present || !tab->diff.has_hunks) return false;
    uint64_t used_size = git_arena.used_size;
    bool is_base_equal = string_equals(document_bytes(&diff_base->document, &git_arena), base_text);
    String document_text = document_bytes(&app.documents[tab->document_index].document, &git_arena);
    bool is_exact = is_base_equal && hunks_turn_into(tab->diff.hunks.items, tab->diff.hunks.count, base_text, document_text);
    arena_rewind(&git_arena, used_size);
    return is_exact;
}

static inline bool tab_matches_base(uint32_t tab_index, String directory, const char *revision, const char *path) {
    uint64_t used_size = git_arena.used_size;
    bool is_exact = tab_hunks_are_exact(tab_index, base_file_bytes(directory, revision, path));
    arena_rewind(&git_arena, used_size);
    return is_exact;
}

// True when the hunks of the tab are those of `git diff -U0 <revision> -- <path>`, which compares
// with the file on disk: the document is saved.
static inline bool tab_hunks_equal_git_diff(uint32_t tab_index, String directory, const char *revision, const char *path) {
    const DocumentDiff *diff = &app.tabs[tab_index].diff;
    uint64_t used_size = git_arena.used_size;
    char command[1024];
    snprintf(command, sizeof(command), "git diff --no-color --no-ext-diff -U0 '%s' -- '%s' | grep -o '^@@ [^@]*@@' || true",
             revision, path);
    String output = git_bytes(directory, command, 32ull << 20);
    uint64_t offset = 0;
    uint64_t hunk_index = 0;
    bool is_equal = true;
    while (offset < output.size && is_equal) {
        uint64_t end_offset = string_find_byte(output, '\n', offset);
        if (end_offset == INVALID_OFFSET) end_offset = output.size;
        // "@@ -<line>[,<count>] +<line>[,<count>] @@"
        uint64_t numbers[4] = {0, 1, 0, 1};
        uint64_t cursor = offset + 4;
        for (uint32_t side = 0; side < 2; side += 1) {
            uint64_t space_offset = string_find_byte(output, ' ', cursor);
            String range = string_slice(output, cursor, space_offset);
            uint64_t comma_offset = string_find_byte(range, ',', 0);
            bool is_parsed =
                string_parse_uint64(string_slice(range, 0, minimum(comma_offset, range.size)), &numbers[side * 2]);
            if (comma_offset != INVALID_OFFSET) {
                is_parsed = is_parsed &&
                            string_parse_uint64(string_slice(range, comma_offset + 1, range.size), &numbers[side * 2 + 1]);
            }
            CHECK(is_parsed);
            cursor = space_offset + 2;
        }
        DiffHunk expected = {};
        expected.base_line_count = numbers[1];
        expected.base_first_line = numbers[1] == 0 ? numbers[0] : numbers[0] - 1;
        expected.document_line_count = numbers[3];
        expected.document_first_line = numbers[3] == 0 ? numbers[2] : numbers[2] - 1;
        is_equal =
            hunk_index < diff->hunks.count && memcmp(&expected, &diff->hunks.items[hunk_index], sizeof(DiffHunk)) == 0;
        if (!is_equal) {
            fprintf(stderr, "hunk %llu of %llu differs from git diff: %.*s\n", (unsigned long long)hunk_index,
                    (unsigned long long)diff->hunks.count, (int)(end_offset - offset), (const char *)output.data + offset);
        }
        hunk_index += 1;
        offset = end_offset + 1;
    }
    if (is_equal && hunk_index != diff->hunks.count) {
        fprintf(stderr, "git diff has %llu hunks, the tab %llu\n", (unsigned long long)hunk_index,
                (unsigned long long)diff->hunks.count);
    }
    arena_rewind(&git_arena, used_size);
    return is_equal && hunk_index == diff->hunks.count && diff->has_hunks;
}

static inline void open_path(String path) {
    CHECK(app_open_path(&app, path));
    app_run_until_idle(&app);
}

// Sets the base choice of a project and runs what follows from it.
static inline bool choose_base(uint32_t project_index, ProjectGitBaseKind kind, GitRefKind ref_kind, const char *ref_name) {
    static ProjectGitBaseChoice choice;
    choice = {};
    choice.kind = kind;
    choice.ref_kind = ref_kind;
    String name = string_from_c_string(ref_name);
    if (name.size > sizeof(choice.ref_name)) return false;
    memcpy(choice.ref_name, name.data, name.size);
    choice.ref_name_size = (uint32_t)name.size;
    bool is_set = project_git_set_base_choice(&app, project_index, &choice);
    app_run_until_idle(&app);
    return is_set;
}

// The window loses the focus and gets it back, which makes every project read HEAD and its base
// ref again; then everything that follows from it runs.
static inline void notice() {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::WindowFocus;
    event.is_focused = false;
    app_run_frame(&app, &event, 1);
    event.is_focused = true;
    app_run_frame(&app, &event, 1);
    app_run_until_idle(&app);
}

// The item of the frame drawn last whose text starts with `prefix`; null when there is none.
static inline const StatusItem *status_item_starting_with(const char *prefix) {
    for (uint32_t index = 0; index < app.status_line.item_count; index += 1) {
        const StatusItem *item = &app.status_line.items[index];
        if (string_starts_with({item->text, item->text_size}, string_from_c_string(prefix))) return item;
    }
    return nullptr;
}

// The rounds of pump_events(50) a test waits for what follows from a report of a watch: two
// minutes, for the jobs that a report starts on a busy machine. A wait ends when that is there.
constexpr uint32_t WATCH_WAIT_ROUND_COUNT = 2400;

// Runs frames with the events of the platform, the directory changes among them, for about
// `milliseconds` of real time.
static inline void pump_events(uint64_t milliseconds) {
    static PlatformEvent events[64];
    uint64_t end_nanoseconds = time_now_nanoseconds() + milliseconds * 1000000;
    while (time_now_nanoseconds() < end_nanoseconds) {
        uint32_t event_count = platform_wait_events(events, minimum<uint32_t>(app_event_capacity(&app), 64), 0.01);
        app_run_frame(&app, events, event_count);
        app_run_until_idle(&app);
    }
}

// The three numbers the status line shows; false when it shows none.
static inline bool status_line_counts(ProjectGitLineCounts *counts) {
    *counts = {};
    for (uint32_t index = 0; index + 3 <= app.status_line.item_count; index += 1) {
        const StatusItem *items = &app.status_line.items[index];
        if (items[0].text_size < 2 || items[0].text[0] != '+' || items[1].text_size < 3 || items[2].text_size < 3) continue;
        if (!string_starts_with({items[1].text, items[1].text_size}, string_literal(" ~"))) continue;
        if (!string_starts_with({items[2].text, items[2].text_size}, string_literal(" -"))) continue;
        return string_parse_uint64({items[0].text + 1, items[0].text_size - 1u}, &counts->added_count) &&
               string_parse_uint64({items[1].text + 2, items[1].text_size - 2u}, &counts->modified_count) &&
               string_parse_uint64({items[2].text + 2, items[2].text_size - 2u}, &counts->removed_count);
    }
    return false;
}

// Opens a file and returns its tab.
static inline uint32_t open_file(String directory, const char *name) {
    String path = path_in(directory, name);
    open_path(path);
    uint32_t tab_index = tab_of(path);
    CHECK(tab_index != INVALID_INDEX);
    return tab_index;
}

// The changed files the git program reports, to compare the list of a project with.
struct ExpectedChange {
    String path;
    GitChangeKind kind;
};

constexpr uint32_t EXPECTED_CHANGE_LIMIT = 1u << 18;
static ExpectedChange expected_changes[EXPECTED_CHANGE_LIMIT];
static uint32_t expected_change_count;

static inline void expect_change(String path, GitChangeKind kind) {
    ASSERT(expected_change_count < EXPECTED_CHANGE_LIMIT);
    expected_changes[expected_change_count] = {path, kind};
    expected_change_count += 1;
}

static inline bool path_is_directory(String directory, String path) {
    struct stat status;
    String absolute = path_join(directory, path, &git_arena);
    return lstat(test_c_string(absolute), &status) == 0 && S_ISDIR(status.st_mode);
}

// A path of the base that git calls deleted is listed as modified when a directory stands in its
// place: the list describes the disk (git/git_changed_files.h).
static inline GitChangeKind removed_or_replaced(String directory, String path) {
    return path_is_directory(directory, path) ? GitChangeKind::Modified : GitChangeKind::Removed;
}

// What `git status --porcelain=v1 -z --untracked-files=all [-- pathspec]` reports in `directory`,
// the top of the work tree, as the kinds of the list.
static inline void expect_status(String directory, const char *pathspec) {
    char command[1024];
    snprintf(command, sizeof(command), "git status --porcelain=v1 -z --untracked-files=all -- '%s'", pathspec);
    String output = git_bytes(directory, command, 64ull << 20);
    expected_change_count = 0;
    uint64_t offset = 0;
    while (offset + 3 < output.size) {
        uint8_t index_state = output.data[offset];
        uint8_t tree_state = output.data[offset + 1];
        uint64_t end_offset = string_find_byte(output, 0, offset + 3);
        ASSERT(end_offset != INVALID_OFFSET);
        String path = string_slice(output, offset + 3, end_offset);
        offset = end_offset + 1;
        bool is_conflict = index_state == 'U' || tree_state == 'U' || (index_state == 'A' && tree_state == 'A') ||
                           (index_state == 'D' && tree_state == 'D');
        if (index_state == '?') {
            expect_change(path, GitChangeKind::Untracked);
        } else if (is_conflict) {
            expect_change(path, GitChangeKind::Conflicted);
        } else if (index_state == 'R') {
            uint64_t from_end_offset = string_find_byte(output, 0, offset);
            ASSERT(from_end_offset != INVALID_OFFSET);
            String from_path = string_slice(output, offset, from_end_offset);
            offset = from_end_offset + 1;
            expect_change(from_path, removed_or_replaced(directory, from_path));
            if (tree_state != 'D') expect_change(path, GitChangeKind::Added);
        } else if (index_state == 'A') {
            if (tree_state != 'D') expect_change(path, GitChangeKind::Added);
        } else if (index_state == 'D' || tree_state == 'D') {
            expect_change(path, removed_or_replaced(directory, path));
        } else {
            expect_change(path, GitChangeKind::Modified);
        }
    }
}

// What `git diff --name-status <revision>` and the untracked files of `git ls-files` report.
static inline void expect_diff(String directory, const char *revision, const char *pathspec) {
    char command[1024];
    snprintf(command, sizeof(command), "git diff --name-status --no-renames -z '%s' -- '%s'", revision, pathspec);
    String output = git_bytes(directory, command, 64ull << 20);
    expected_change_count = 0;
    uint64_t offset = 0;
    while (offset + 2 < output.size) {
        uint8_t state = output.data[offset];
        uint64_t end_offset = string_find_byte(output, 0, offset + 2);
        ASSERT(end_offset != INVALID_OFFSET);
        String path = string_slice(output, offset + 2, end_offset);
        offset = end_offset + 1;
        GitChangeKind kind = GitChangeKind::Modified;
        if (state == 'A') kind = GitChangeKind::Added;
        if (state == 'D') kind = removed_or_replaced(directory, path);
        if (state == 'U') kind = GitChangeKind::Conflicted;
        expect_change(path, kind);
    }
    snprintf(command, sizeof(command), "git ls-files -z --others --exclude-standard -- '%s'", pathspec);
    output = git_bytes(directory, command, 64ull << 20);
    offset = 0;
    while (offset < output.size) {
        uint64_t end_offset = string_find_byte(output, 0, offset);
        ASSERT(end_offset != INVALID_OFFSET);
        expect_change(string_slice(output, offset, end_offset), GitChangeKind::Untracked);
        offset = end_offset + 1;
    }
}

static inline const char *change_kind_name(GitChangeKind kind) {
    switch (kind) {
    case GitChangeKind::Added: return "added";
    case GitChangeKind::Untracked: return "untracked";
    case GitChangeKind::Modified: return "modified";
    case GitChangeKind::Removed: return "removed";
    case GitChangeKind::Conflicted: return "conflicted";
    }
    return "?";
}

// True when the list shown for the project holds exactly the expected changes. Prints the first
// difference.
static inline bool changed_files_are_expected(uint32_t project_index) {
    ProjectGitChangedFiles shown = project_git_changed_files(&app, project_index);
    if (shown.generation == 0) {
        fprintf(stderr, "no list of changed files is shown\n");
        return false;
    }
    uint64_t used_size = git_arena.used_size;
    String *paths = arena_allocate_array<String>(&git_arena, expected_change_count + 1);
    uint32_t *order = arena_allocate_array<uint32_t>(&git_arena, expected_change_count + 1);
    ASSERT(paths != nullptr && order != nullptr);
    for (uint32_t index = 0; index < expected_change_count; index += 1) {
        paths[index] = expected_changes[index].path;
        order[index] = index;
    }
    sort_strings(paths, order, expected_change_count);
    bool is_equal = true;
    for (uint32_t index = 0; index < maximum(expected_change_count, shown.count) && is_equal; index += 1) {
        const ExpectedChange *expected = index < expected_change_count ? &expected_changes[order[index]] : nullptr;
        const GitChangedFile *item = index < shown.count ? &shown.items[index] : nullptr;
        is_equal = expected != nullptr && item != nullptr && string_equals(expected->path, item->path) &&
                   expected->kind == item->kind;
        if (is_equal) continue;
        fprintf(stderr, "changed file %u: git reports %s %.*s, the list holds %s %.*s\n", index,
                expected != nullptr ? change_kind_name(expected->kind) : "nothing",
                expected != nullptr ? (int)expected->path.size : 0,
                expected != nullptr ? (const char *)expected->path.data : "",
                item != nullptr ? change_kind_name(item->kind) : "nothing", item != nullptr ? (int)item->path.size : 0,
                item != nullptr ? (const char *)item->path.data : "");
    }
    arena_rewind(&git_arena, used_size);
    return is_equal;
}

static inline bool changed_files_equal_status(uint32_t project_index, String top_directory, const char *pathspec) {
    uint64_t used_size = git_arena.used_size;
    expect_status(top_directory, pathspec);
    bool is_equal = changed_files_are_expected(project_index);
    arena_rewind(&git_arena, used_size);
    return is_equal;
}

static inline bool changed_files_equal_diff(uint32_t project_index, String top_directory, const char *revision,
                                            const char *pathspec) {
    uint64_t used_size = git_arena.used_size;
    expect_diff(top_directory, revision, pathspec);
    bool is_equal = changed_files_are_expected(project_index);
    arena_rewind(&git_arena, used_size);
    return is_equal;
}

static inline uint32_t used_changed_list_count() {
    uint32_t count = 0;
    for (uint32_t index = 0; index < PROJECT_GIT_CHANGED_LIST_LIMIT; index += 1) {
        count += app.git_tables.changed_lists[index].is_used ? 1 : 0;
    }
    return count;
}

// Runs frames with the events of the platform until the list of the project holds `count` changed
// files, for two minutes at most: how a change in the work tree arrives, through the report of
// the watch and the pause.
static inline bool wait_for_changed_count(uint32_t project_index, uint32_t count) {
    uint64_t run_count = app.projects[project_index].git.list_run_count;
    for (uint32_t round = 0; round < WATCH_WAIT_ROUND_COUNT; round += 1) {
        ProjectGitChangedFiles shown = project_git_changed_files(&app, project_index);
        if (shown.generation != 0 && shown.count == count && !shown.is_listing) return true;
        pump_events(50);
    }
    printf("  %u changed files were awaited: there are %u after %llu runs\n", count,
           project_git_changed_files(&app, project_index).count,
           (unsigned long long)(app.projects[project_index].git.list_run_count - run_count));
    return false;
}
