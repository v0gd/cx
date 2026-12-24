#pragma once

#include "file/file.h"
#include "test_app_project_git_fixture.h"

// The git state of a project as the application shows it, against the git program: what HEAD names,
// the base commit and its files, the changed files and the colors of the Files tree, the refs of the
// base picker, and for a file the text at the base and the hunks of its saved document. A check
// prints what differs and returns false.

struct OracleBase {
    ProjectGitBaseKind kind;
    GitRefKind ref_kind;
    const char *ref_name;
};

constexpr OracleBase ORACLE_HEAD = {ProjectGitBaseKind::Head, GitRefKind::LocalBranch, ""};

static inline OracleBase oracle_tip(GitRefKind ref_kind, const char *ref_name) {
    return {ProjectGitBaseKind::RefTip, ref_kind, ref_name};
}

static inline OracleBase oracle_merge_base(GitRefKind ref_kind, const char *ref_name) {
    return {ProjectGitBaseKind::MergeBase, ref_kind, ref_name};
}

static inline const char *oracle_ref_prefix(GitRefKind kind) {
    if (kind == GitRefKind::LocalBranch) return "refs/heads/";
    return kind == GitRefKind::RemoteBranch ? "refs/remotes/" : "refs/tags/";
}

// The commit the git program compares with for `base`, as digits; for a HEAD without a commit the
// empty tree, against which `git diff` shows every line as added.
static inline String oracle_revision(String directory, OracleBase base) {
    if (base.kind == ProjectGitBaseKind::Head) {
        if (test_git_status(&git_arena, directory, "git rev-parse -q --verify HEAD") != 0) {
            return git(directory, "git hash-object -t tree /dev/null");
        }
        return git(directory, "git rev-parse HEAD");
    }
    if (base.kind == ProjectGitBaseKind::RefTip) {
        return git(directory, "git rev-parse '%s%s^{commit}'", oracle_ref_prefix(base.ref_kind), base.ref_name);
    }
    return git(directory, "git merge-base HEAD '%s%s'", oracle_ref_prefix(base.ref_kind), base.ref_name);
}

// Tells the application what the watches of the project would: something changed below the project
// directory and in the git directories; the window gets the focus; then everything that follows runs.
static inline void oracle_settle(uint32_t project_index) {
    const Project *project = &app.projects[project_index];
    PlatformEvent event = {};
    event.kind = PlatformEventKind::DirectoryChange;
    event.is_subtree_changed = true;
    uint32_t watch_ids[1 + PROJECT_GIT_WATCH_LIMIT] = {project->watch_id, project->git.watch_ids[0],
                                                       project->git.watch_ids[1]};
    for (uint32_t index = 0; index < 1 + PROJECT_GIT_WATCH_LIMIT; index += 1) {
        if (watch_ids[index] == INVALID_INDEX) continue;
        event.watch_id = watch_ids[index];
        app_run_frame(&app, &event, 1);
    }
    notice();
}

static inline bool oracle_head_is_expected(uint32_t project_index, String directory) {
    const ProjectGitHead *head = &app.projects[project_index].git.head;
    uint64_t used_size = git_arena.used_size;
    String branch = {};
    bool is_detached = test_git_command_run(&git_arena, directory, string_literal("git symbolic-ref -q HEAD"),
                                            GIT_SMALL_OUTPUT_CAPACITY, &branch) != 0;
    while (branch.size > 0 && branch.data[branch.size - 1] == '\n') branch.size -= 1;
    bool is_equal = head->is_known && head->is_detached == is_detached;
    if (is_equal && !is_detached) {
        String prefix = string_literal("refs/heads/");
        is_equal = string_starts_with(branch, prefix) && string_equals({head->branch_name, head->branch_name_size},
                                                                       string_slice(branch, prefix.size, branch.size));
    }
    bool has_commit = test_git_status(&git_arena, directory, "git rev-parse -q --verify HEAD") == 0;
    if (is_equal && has_commit) {
        const GitRepository *repository = project_repository(project_index);
        GitObjectId expected = test_git_id(git(directory, "git rev-parse HEAD"), repository->object_id_size);
        is_equal = git_object_id_equals(head->commit_id, expected);
    }
    if (is_equal && !has_commit) is_equal = git_object_id_is_zero(head->commit_id);
    if (!is_equal) {
        fprintf(stderr, "HEAD: git says %s %.*s, the project %s %.*s\n", is_detached ? "detached" : "branch",
                (int)branch.size, (const char *)branch.data, head->is_detached ? "detached" : "branch",
                (int)head->branch_name_size, (const char *)head->branch_name);
    }
    arena_rewind(&git_arena, used_size);
    return is_equal;
}

// True when the base in use is the commit `revision` with the files `git ls-tree -r` lists for it.
static inline bool oracle_base_is_expected(uint32_t project_index, String directory, String revision) {
    const ProjectGit *project_git = &app.projects[project_index].git;
    const GitRepository *repository = project_repository(project_index);
    if (repository == nullptr || project_base(project_index) == nullptr) {
        fprintf(stderr, "the project has no base\n");
        return false;
    }
    uint64_t used_size = git_arena.used_size;
    const char *digits = string_to_c_string(revision, &git_arena);
    bool is_tree = string_equals(git(directory, "git cat-file -t %s", digits), string_literal("tree"));
    bool is_equal = project_git->has_base_commit != is_tree;
    if (is_equal && !is_tree) {
        is_equal = git_object_id_equals(project_git->base_commit_id, test_git_id(revision, repository->object_id_size));
    }
    if (!is_equal) fprintf(stderr, "the base commit is not %s\n", digits);
    if (is_equal && !base_files_are(project_index, directory, digits)) {
        fprintf(stderr, "the files of the base are not those of %s\n", digits);
        is_equal = false;
    }
    arena_rewind(&git_arena, used_size);
    return is_equal;
}

// The ignored paths `git status --ignored` reports; a directory that is ignored as a whole ends in "/".
static String oracle_ignored_paths[4096];
static uint32_t oracle_ignored_path_count;

// What `git diff --name-status --no-renames <revision>` reports below `pathspec`, and the
// untracked files of `git status --porcelain --untracked-files=all --ignored`.
static inline void oracle_expect_changes(String directory, String revision, const char *pathspec) {
    char command[1024];
    snprintf(command, sizeof(command), "git diff --name-status --no-renames -z %.*s -- '%s'", (int)revision.size,
             (const char *)revision.data, pathspec);
    String output = git_bytes(directory, command, 64ull << 20);
    expected_change_count = 0;
    oracle_ignored_path_count = 0;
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
    // A path with unmerged entries is conflicted, as `git status` has it; `git diff` calls it modified.
    snprintf(command, sizeof(command), "git diff --name-only --diff-filter=U -z -- '%s'", pathspec);
    output = git_bytes(directory, command, 64ull << 20);
    for (offset = 0; offset < output.size;) {
        uint64_t end_offset = string_find_byte(output, 0, offset);
        ASSERT(end_offset != INVALID_OFFSET);
        String path = string_slice(output, offset, end_offset);
        offset = end_offset + 1;
        bool is_expected = false;
        for (uint32_t index = 0; index < expected_change_count; index += 1) {
            if (!string_equals(expected_changes[index].path, path)) continue;
            expected_changes[index].kind = GitChangeKind::Conflicted;
            is_expected = true;
        }
        if (!is_expected) expect_change(path, GitChangeKind::Conflicted);
    }
    snprintf(command, sizeof(command), "git status --porcelain=v1 -z --untracked-files=all --ignored -- '%s'", pathspec);
    output = git_bytes(directory, command, 64ull << 20);
    offset = 0;
    while (offset + 3 < output.size) {
        uint8_t index_state = output.data[offset];
        uint64_t end_offset = string_find_byte(output, 0, offset + 3);
        ASSERT(end_offset != INVALID_OFFSET);
        String path = string_slice(output, offset + 3, end_offset);
        offset = end_offset + 1;
        if (index_state == 'R' || index_state == 'C') {
            end_offset = string_find_byte(output, 0, offset);
            ASSERT(end_offset != INVALID_OFFSET);
            offset = end_offset + 1;
        }
        if (index_state == '?') expect_change(path, GitChangeKind::Untracked);
        if (index_state == '!' && oracle_ignored_path_count < 4096) {
            oracle_ignored_paths[oracle_ignored_path_count] = path;
            oracle_ignored_path_count += 1;
        }
    }
}

static inline ProjectGitPathState oracle_path_state_of(GitChangeKind kind) {
    switch (kind) {
    case GitChangeKind::Added: return ProjectGitPathState::Added;
    case GitChangeKind::Untracked: return ProjectGitPathState::Untracked;
    case GitChangeKind::Modified: return ProjectGitPathState::Modified;
    case GitChangeKind::Removed: return ProjectGitPathState::Removed;
    case GitChangeKind::Conflicted: return ProjectGitPathState::Conflicted;
    }
    return ProjectGitPathState::Unchanged;
}

// True when the list shown for the project is what git reports against `revision` below the
// project directory, no item of it is ignored, and project_git_path_state gives every changed
// path its kind, every directory above one HoldsChanges and every other tracked file Unchanged.
// `project_pathspec` is the project directory relative to `top_directory`, "." for the work tree.
static inline bool oracle_changed_files_are_expected(uint32_t project_index, String top_directory, String revision,
                                                     const char *project_pathspec) {
    uint64_t used_size = git_arena.used_size;
    oracle_expect_changes(top_directory, revision, project_pathspec);
    bool is_equal = changed_files_are_expected(project_index);
    ProjectGitChangedFiles shown = project_git_changed_files(&app, project_index);
    for (uint32_t index = 0; index < shown.count && is_equal; index += 1) {
        for (uint32_t ignored_index = 0; ignored_index < oracle_ignored_path_count; ignored_index += 1) {
            String ignored = oracle_ignored_paths[ignored_index];
            bool is_below = ignored.size > 0 && ignored.data[ignored.size - 1] == '/' &&
                            string_starts_with(shown.items[index].path, ignored);
            if (shown.items[index].kind != GitChangeKind::Untracked) continue;
            if (!is_below && !string_equals(shown.items[index].path, ignored)) continue;
            fprintf(stderr, "listed although git ignores it: %s\n", (const char *)shown.items[index].path.data);
            is_equal = false;
        }
    }
    uint64_t prefix_size = shown.directory_path.size > 0 ? shown.directory_path.size + 1 : 0;
    for (uint32_t index = 0; index < expected_change_count && is_equal; index += 1) {
        String path = string_slice(expected_changes[index].path, prefix_size, expected_changes[index].path.size);
        ProjectGitPathState state = project_git_path_state(&app, project_index, path, &git_arena);
        is_equal = state == oracle_path_state_of(expected_changes[index].kind);
        for (uint64_t offset = 0; offset < path.size && is_equal; offset += 1) {
            if (path.data[offset] != '/' || offset + 1 == path.size) continue;
            ProjectGitPathState above =
                project_git_path_state(&app, project_index, string_slice(path, 0, offset), &git_arena);
            is_equal = above == ProjectGitPathState::HoldsChanges || above == ProjectGitPathState::Untracked ||
                       above == ProjectGitPathState::Modified;
        }
        if (!is_equal)
            fprintf(stderr, "the state of the path %.*s is not that of the list\n", (int)path.size, (const char *)path.data);
    }
    char command[1024];
    snprintf(command, sizeof(command), "git ls-files -z -- '%s'", project_pathspec);
    String tracked = git_bytes(top_directory, command, 64ull << 20);
    for (uint64_t offset = 0; offset < tracked.size && is_equal;) {
        uint64_t end_offset = string_find_byte(tracked, 0, offset);
        String path = string_slice(tracked, offset, end_offset);
        offset = end_offset + 1;
        bool is_changed = false;
        for (uint32_t index = 0; index < expected_change_count && !is_changed; index += 1) {
            String changed = expected_changes[index].path;
            is_changed = string_equals(changed, path) ||
                         (string_starts_with(changed, path) && changed.data[path.size] == '/') ||
                         (string_starts_with(path, changed) &&
                          (path.data[changed.size] == '/' || changed.data[changed.size - 1] == '/'));
        }
        if (is_changed || path.size < prefix_size) continue;
        ProjectGitPathState state =
            project_git_path_state(&app, project_index, string_slice(path, prefix_size, path.size), &git_arena);
        is_equal = state == ProjectGitPathState::Unchanged;
        if (!is_equal) fprintf(stderr, "the unchanged file %.*s has a state\n", (int)path.size, (const char *)path.data);
    }
    arena_rewind(&git_arena, used_size);
    return is_equal;
}

static uint32_t oracle_listed_ref_count;

// Whether the base picker shows the ref `name` ("refs/...") in front of HEAD: the local branches
// main and master, and the branches of those names of a remote whose name has no "/".
static inline bool oracle_ref_is_leading(String name) {
    if (string_equals(name, string_literal("refs/heads/main")) || string_equals(name, string_literal("refs/heads/master"))) {
        return true;
    }
    String remotes = string_literal("refs/remotes/");
    if (!string_starts_with(name, remotes)) return false;
    uint64_t slash_count = 0;
    for (uint64_t offset = remotes.size; offset < name.size; offset += 1) slash_count += name.data[offset] == '/' ? 1 : 0;
    return slash_count == 1 &&
           (string_ends_with(name, string_literal("/main")) || string_ends_with(name, string_literal("/master")));
}

// True when the base picker lists the branches, remote branches and tags of `git for-each-ref`
// that lead to a commit, with those commits: the ones it shows in front of HEAD first, then the
// others, each group in git's order.
static inline bool oracle_refs_are_expected(uint32_t project_index, String directory) {
    const GitRepository *repository = project_repository(project_index);
    if (repository == nullptr || !project_git_open_base_picker(&app, project_index)) {
        fprintf(stderr, "the base picker does not open\n");
        return false;
    }
    app_run_until_idle(&app);
    const ProjectGitBasePicker *picker = &app.git_tables.base_picker;
    uint64_t used_size = git_arena.used_size;
    const char *names_command = "git for-each-ref --format='%(refname) %(symref)' refs/heads refs/remotes refs/tags";
    const char *commits_command = "git for-each-ref --format='%(refname)^{commit}' refs/heads refs/remotes refs/tags | "
                                  "git cat-file --batch-check='%(objectname)'";
    String names = git_bytes(directory, names_command, 64ull << 20);
    String commits = git_bytes(directory, commits_command, 64ull << 20);
    uint64_t digit_count = 2 * (uint64_t)repository->object_id_size;
    uint32_t ref_index = 0;
    uint32_t leading_ref_count = 0;
    bool is_equal = !picker->is_listing && picker->list_result == GitResult::Ok;
    if (!is_equal) fprintf(stderr, "the refs were not listed: result %u\n", (uint32_t)picker->list_result);
    for (uint32_t pass = 0; pass < 2 && is_equal; pass += 1) {
        uint64_t name_offset = 0;
        uint64_t commit_offset = 0;
        uint32_t leading_count = 0;
        while (name_offset < names.size && is_equal) {
            uint64_t name_end_offset = string_find_byte(names, '\n', name_offset);
            uint64_t commit_end_offset = string_find_byte(commits, '\n', commit_offset);
            ASSERT(name_end_offset != INVALID_OFFSET && commit_end_offset != INVALID_OFFSET);
            String line = string_slice(names, name_offset, name_end_offset);
            String commit = string_slice(commits, commit_offset, commit_end_offset);
            name_offset = name_end_offset + 1;
            commit_offset = commit_end_offset + 1;
            uint64_t space_offset = string_find_byte(line, ' ', 0);
            String full_name = string_slice(line, 0, space_offset);
            bool is_symbolic = space_offset + 1 < line.size;
            GitRefKind kind = GitRefKind::Tag;
            if (string_starts_with(full_name, string_literal("refs/heads/"))) kind = GitRefKind::LocalBranch;
            if (string_starts_with(full_name, string_literal("refs/remotes/"))) kind = GitRefKind::RemoteBranch;
            String name = string_slice(full_name, string_from_c_string(oracle_ref_prefix(kind)).size, full_name.size);
            bool is_remote_head =
                kind == GitRefKind::RemoteBranch && is_symbolic && string_ends_with(name, string_literal("/HEAD"));
            // "<expression> missing" for a ref that leads to no commit.
            if (is_remote_head || commit.size != digit_count) continue;
            bool is_leading = oracle_ref_is_leading(full_name) && leading_count < PROJECT_GIT_PICKER_LEADING_REF_LIMIT;
            if (is_leading) leading_count += 1;
            if (is_leading != (pass == 0)) continue;
            const GitRef *ref = ref_index < picker->ref_count ? &picker->refs[ref_index] : nullptr;
            is_equal = ref != nullptr && ref->kind == kind && string_equals(ref->name, name) &&
                       git_object_id_equals(ref->commit_id, test_git_id(commit, repository->object_id_size));
            if (!is_equal) {
                fprintf(stderr, "ref %u: git lists %.*s at %.*s, the base picker %.*s\n", ref_index, (int)line.size,
                        (const char *)line.data, (int)commit.size, (const char *)commit.data,
                        ref != nullptr ? (int)ref->name.size : 7, ref != nullptr ? (const char *)ref->name.data : "nothing");
            }
            ref_index += 1;
        }
        if (pass == 0) leading_ref_count = ref_index;
    }
    if (is_equal && ref_index != picker->ref_count) {
        fprintf(stderr, "git lists %u refs, the base picker %u; its first beyond: %.*s\n", ref_index, picker->ref_count,
                (int)picker->refs[ref_index].name.size, (const char *)picker->refs[ref_index].name.data);
        is_equal = false;
    }
    if (is_equal && leading_ref_count != picker->leading_ref_count) {
        fprintf(stderr, "%u refs stand in front of HEAD, the base picker has %u there\n", leading_ref_count,
                picker->leading_ref_count);
        is_equal = false;
    }
    oracle_listed_ref_count = picker->ref_count;
    arena_rewind(&git_arena, used_size);
    project_git_close_base_picker(&app);
    app_run_until_idle(&app);
    return is_equal;
}

// Lines as git counts them: the empty line behind the last line terminator is none.
static inline uint64_t oracle_line_count(String text) {
    uint64_t count = 0;
    for (uint64_t offset = 0; offset < text.size; offset += 1) count += text.data[offset] == '\n' ? 1 : 0;
    return count + (text.size > 0 && text.data[text.size - 1] != '\n' ? 1 : 0);
}

static inline void oracle_mark_lines(uint8_t *lines, uint64_t line_count, uint64_t first_line, uint64_t count) {
    for (uint64_t line = first_line; line < first_line + count && line < line_count; line += 1) lines[line] = 1;
}

// A copy of `text` with "\r\n" read as "\n": the hunks compare lines without their line terminators.
static inline String oracle_without_carriage_returns(String text) {
    uint8_t *bytes = arena_allocate(&git_arena, text.size + 1, 1);
    ASSERT(bytes != nullptr);
    uint64_t size = 0;
    for (uint64_t offset = 0; offset < text.size; offset += 1) {
        if (text.data[offset] == '\r' && offset + 1 < text.size && text.data[offset + 1] == '\n') continue;
        bytes[size] = text.data[offset];
        size += 1;
    }
    return {bytes, size};
}

enum struct OracleHunks : uint8_t {
    Equal,            // the changed lines of both sides are those of `git diff -U0`
    EquallyMinimal,   // other lines, as many of them, and the hunks turn the base into the document
    Different,
};

static uint32_t oracle_equally_minimal_count;

// Compares the hunks of a tab with the hunk headers ("@@ -a,b +c,d @@", one per line) that
// `command` prints in `directory`. `base_text` and `document_text` are the two texts as the tab
// holds them; `path` names the file in what is printed.
static inline OracleHunks oracle_compare_hunks_with(uint32_t tab_index, String directory, const char *command,
                                                    const char *path, String base_text, String document_text) {
    const DocumentDiff *diff = &app.tabs[tab_index].diff;
    uint64_t used_size = git_arena.used_size;
    uint64_t line_counts[2] = {oracle_line_count(base_text), oracle_line_count(document_text)};
    uint8_t *expected[2] = {};
    uint8_t *shown[2] = {};
    for (uint32_t side = 0; side < 2; side += 1) {
        expected[side] = arena_allocate(&git_arena, line_counts[side] + 1, 1);
        shown[side] = arena_allocate(&git_arena, line_counts[side] + 1, 1);
        ASSERT(expected[side] != nullptr && shown[side] != nullptr);
        memset(expected[side], 0, line_counts[side] + 1);
        memset(shown[side], 0, line_counts[side] + 1);
    }
    String output = git_bytes(directory, command, 64ull << 20);
    for (uint64_t offset = 0; offset < output.size;) {
        uint64_t end_offset = string_find_byte(output, '\n', offset);
        if (end_offset == INVALID_OFFSET) end_offset = output.size;
        uint64_t numbers[4] = {0, 1, 0, 1};
        uint64_t position = offset + 4;
        for (uint32_t side = 0; side < 2; side += 1) {
            uint64_t space_offset = string_find_byte(output, ' ', position);
            String range = string_slice(output, position, space_offset);
            uint64_t comma_offset = string_find_byte(range, ',', 0);
            bool is_parsed =
                string_parse_uint64(string_slice(range, 0, minimum(comma_offset, range.size)), &numbers[side * 2]);
            if (comma_offset != INVALID_OFFSET) {
                is_parsed = is_parsed &&
                            string_parse_uint64(string_slice(range, comma_offset + 1, range.size), &numbers[side * 2 + 1]);
            }
            CHECK(is_parsed);
            position = space_offset + 2;
            if (numbers[side * 2 + 1] > 0)
                oracle_mark_lines(expected[side], line_counts[side], numbers[side * 2] - 1, numbers[side * 2 + 1]);
        }
        offset = end_offset + 1;
    }
    for (uint64_t index = 0; index < diff->hunks.count; index += 1) {
        const DiffHunk *hunk = &diff->hunks.items[index];
        oracle_mark_lines(shown[0], line_counts[0], hunk->base_first_line, hunk->base_line_count);
        oracle_mark_lines(shown[1], line_counts[1], hunk->document_first_line, hunk->document_line_count);
    }
    uint64_t counts[2] = {0, 0};
    bool is_equal = diff->has_hunks;
    for (uint32_t side = 0; side < 2; side += 1) {
        for (uint64_t line = 0; line < line_counts[side]; line += 1) {
            counts[0] += expected[side][line];
            counts[1] += shown[side][line];
            if (expected[side][line] == shown[side][line] || !is_equal) continue;
            fprintf(stderr, "%s: %s line %llu is %s for git and %s in the tab\n", path, side == 0 ? "base" : "document",
                    (unsigned long long)line + 1, expected[side][line] ? "changed" : "equal",
                    shown[side][line] ? "changed" : "equal");
            is_equal = false;
        }
    }
    OracleHunks result = is_equal ? OracleHunks::Equal : OracleHunks::Different;
    if (!is_equal && diff->has_hunks && counts[0] == counts[1] &&
        hunks_turn_into(diff->hunks.items, diff->hunks.count, oracle_without_carriage_returns(base_text),
                        oracle_without_carriage_returns(document_text))) {
        fprintf(stderr, "%s: another diff of the same %llu changed lines\n", path, (unsigned long long)counts[0]);
        oracle_equally_minimal_count += 1;
        result = OracleHunks::EquallyMinimal;
    }
    arena_rewind(&git_arena, used_size);
    return result;
}

// As oracle_compare_hunks_with, for a tab whose document is saved, with
// `git diff -U0 <revision> -- <path>`.
static inline OracleHunks oracle_compare_hunks(uint32_t tab_index, String directory, String revision, const char *path,
                                               String base_text, String document_text) {
    char command[2048];
    snprintf(command, sizeof(command),
             "git diff --no-color --no-ext-diff --no-textconv --text -U0 %.*s -- '%s' | grep -a -o '^@@ [^@]*@@' || true",
             (int)revision.size, (const char *)revision.data, path);
    return oracle_compare_hunks_with(tab_index, directory, command, path, base_text, document_text);
}

// What the file `path` (relative to `directory`, the top of the work tree) is at `revision`:
// "blob", "tree", "commit" (a submodule), or empty when the revision has no such path.
static inline String oracle_base_kind(String directory, String revision, const char *path, bool *is_symbolic_link) {
    char command[2048];
    snprintf(command, sizeof(command), "git ls-tree %.*s -- '%s' | cut -f1", (int)revision.size, (const char *)revision.data,
             path);
    String entry = git_bytes(directory, command, GIT_SMALL_OUTPUT_CAPACITY);
    *is_symbolic_link = string_starts_with(entry, string_literal("120000"));
    if (entry.size < 12) return {};
    return string_slice(entry, 7, 11);
}

// Opens the file in a tab and compares it with git: the tab has a base exactly when `revision`
// holds a regular file at the path; the text of that base is the blob as file_text_decode gives
// it; the document is the file on disk; the hunks are those of `git diff -U0` (OracleHunks), and
// outside them the two texts are equal line by line, without their line terminators.
// Returns the tab, or INVALID_INDEX after a difference.
static inline uint32_t oracle_check_file(String directory, String revision, const char *path, OracleHunks *hunks_result) {
    uint32_t tab_index = open_file(directory, path);
    if (tab_index == INVALID_INDEX) return INVALID_INDEX;
    const Tab *tab = &app.tabs[tab_index];
    uint64_t used_size = git_arena.used_size;
    bool is_symbolic_link = false;
    String kind = oracle_base_kind(directory, revision, path, &is_symbolic_link);
    bool is_blob = string_equals(kind, string_literal("blob")) && !is_symbolic_link;
    DiffBaseKind expected_kind = is_blob          ? DiffBaseKind::Present
                                 : kind.size == 0 ? DiffBaseKind::Absent
                                                  : DiffBaseKind::None;
    bool is_equal = tab->diff.base_kind == expected_kind;
    if (!is_equal) {
        fprintf(stderr, "%s: git has %.*s at the base, the tab has base kind %u (problem %u)\n", path, (int)kind.size,
                (const char *)kind.data, (uint32_t)tab->diff.base_kind, (uint32_t)tab->git.problem);
    }
    *hunks_result = OracleHunks::Equal;
    if (is_equal && is_blob) {
        char command[2048];
        snprintf(command, sizeof(command), "git cat-file blob %.*s:'%s'", (int)revision.size, (const char *)revision.data,
                 path);
        String blob = git_bytes(directory, command, 512ull << 20);
        FileText base_text = {};
        CHECK(file_text_decode(blob, &git_arena, &base_text, nullptr) == FileResult::Ok);
        const DiffBase *diff_base = project_git_tab_diff_base(&app, tab_index);
        String shown_base = diff_base != nullptr ? document_bytes(&diff_base->document, &git_arena) : String{};
        String document_text = document_bytes(&app.documents[tab->document_index].document, &git_arena);
        is_equal = diff_base != nullptr && string_equals(shown_base, base_text.bytes);
        if (!is_equal) fprintf(stderr, "%s: the base text is not the blob of git\n", path);
        if (is_equal) {
            *hunks_result = oracle_compare_hunks(tab_index, directory, revision, path, base_text.bytes, document_text);
            is_equal =
                *hunks_result != OracleHunks::Different && hunks_turn_into(tab->diff.hunks.items, tab->diff.hunks.count,
                                                                           oracle_without_carriage_returns(base_text.bytes),
                                                                           oracle_without_carriage_returns(document_text));
            if (!is_equal) fprintf(stderr, "%s: the hunks are not those of git diff\n", path);
        }
    }
    arena_rewind(&git_arena, used_size);
    return is_equal ? tab_index : INVALID_INDEX;
}

// The whole of a project whose directory is the top of its work tree, against `base`, which is set
// first: HEAD, the base commit and its files, the changed files, the refs, and every file of
// `paths` through oracle_check_file.
static inline bool oracle_project_is_expected(String directory, OracleBase base, const char *const *paths,
                                              uint32_t path_count) {
    uint32_t project_index = project_of(directory);
    if (project_index == INVALID_INDEX || project_repository(project_index) == nullptr) {
        fprintf(stderr, "the project has no open repository\n");
        return false;
    }
    uint64_t used_size = git_arena.used_size;
    CHECK(choose_base(project_index, base.kind, base.ref_kind, base.ref_name));
    oracle_settle(project_index);
    String revision = oracle_revision(directory, base);
    bool is_equal = oracle_head_is_expected(project_index, directory);
    is_equal = oracle_base_is_expected(project_index, directory, revision) && is_equal;
    is_equal = oracle_changed_files_are_expected(project_index, directory, revision, ".") && is_equal;
    is_equal = oracle_refs_are_expected(project_index, directory) && is_equal;
    for (uint32_t index = 0; index < path_count; index += 1) {
        OracleHunks hunks_result = OracleHunks::Equal;
        is_equal = oracle_check_file(directory, revision, paths[index], &hunks_result) != INVALID_INDEX && is_equal;
    }
    arena_rewind(&git_arena, used_size);
    return is_equal;
}

// The fixture most tests start from.

static const char *const TEXT_PATHS[] = {"kept.txt", "changes.txt", "src/main.c", "added.txt", "untracked.txt"};
constexpr uint32_t TEXT_PATH_COUNT = 5;

static inline void write_numbered_lines(String directory, const char *name, uint32_t line_count, uint32_t changed_step,
                                        const char *mark) {
    StringBuilder text = string_builder_create(64 * (uint64_t)line_count + 64, &git_arena);
    for (uint32_t line = 0; line < line_count; line += 1) {
        char buffer[64];
        snprintf(buffer, sizeof(buffer), "line %u%s\n", line, changed_step != 0 && line % changed_step == 0 ? mark : "");
        string_builder_append(&text, string_from_c_string(buffer));
    }
    CHECK(test_file_write(path_in(directory, name), string_builder_string(&text)));
}

// The first commit of a fixture: a few files, one of them ignored.
static inline void commit_first(String directory) {
    git(directory, "mkdir -p src build");
    write_file(directory, ".gitignore", "build/\n*.log\n");
    write_file(directory, "kept.txt", "kept\n");
    write_numbered_lines(directory, "changes.txt", 40, 0, "");
    write_file(directory, "src/main.c", "int main() {\n    return 0;\n}\n");
    write_file(directory, "gone.txt", "gone\n");
    commit_all(directory, "first");
}

// What the user did since: every kind of change, saved and not committed.
static inline void change_work_tree(String directory, const char *mark) {
    git(directory, "mkdir -p src build");
    write_numbered_lines(directory, "changes.txt", 44, 7, mark);
    write_file(directory, "src/main.c", "#include <stdio.h>\n\nint main() {\n    return 1;\n}\n");
    write_file(directory, "added.txt", "added\n");
    git(directory, "git add added.txt && rm -f gone.txt");
    write_file(directory, "untracked.txt", "untracked\n");
    write_file(directory, "build/output.o", "ignored\n");
    write_file(directory, "debug.log", "ignored\n");
}

static inline bool project_is_expected(String directory, OracleBase base) {
    return oracle_project_is_expected(directory, base, TEXT_PATHS, TEXT_PATH_COUNT);
}
