#include <atomic>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>

#include "test_app_git_oracle.h"

// A directory whose listing breaks off with an error, as on a disk that goes away: every call of
// readdir() that the editor makes while it lists the work tree, the refs, the packs and the files
// of the project fails once. A listing that broke off is no listing: nothing it lacks is taken for
// removed, the user is told, and the next look mends it.

static std::atomic<int64_t> readdir_call_count;
static std::atomic<int64_t> readdir_failing_call;   // counted from 1; 0 for none

using SystemReaddir = struct dirent *(DIR *);
static SystemReaddir *system_readdir;

// Stands in front of the system's readdir() for everything that is linked into this test. The
// pointer is the one way to reach the function it stands in front of.
extern "C" struct dirent *readdir(DIR *directory) {
    int64_t call = readdir_call_count.fetch_add(1) + 1;
    if (call == readdir_failing_call.load()) {
        errno = EIO;
        return nullptr;
    }
    return system_readdir(directory);
}

static const char *const SHOWN_NAME = "changes.txt";

struct Told {
    uint32_t round_count;
    uint32_t failed_list_count;      // the run of the changed files said it failed
    uint32_t failed_refs_count;      // the base picker said its list failed
    uint32_t failed_base_count;      // the base or the file of the tab at the base could not be read
    uint32_t failed_files_count;     // the files of the project could not all be listed
    uint32_t unnoticed_count;        // the failing call changed nothing that is shown
};

static Told told;
// The look ended with the message that the rules that ignore files could not be read.
static bool has_said_rules;

// What one look of the user at the project asks of the directories: the changed files, the files
// of the project with the rules that ignore some, the refs of the base picker.
static void look(uint32_t project_index) {
    project_git_request_changed_files(&app, project_index);
    oracle_settle(project_index);
    has_said_rules = string_starts_with(status_line_message(&app), string_literal("the ignore rules of "));
    CHECK(run("key Shift+Command+B\nwait") && app.git_tables.base_picker.is_open);
    GitResult refs_result = app.git_tables.base_picker.list_result;
    if (refs_result != GitResult::Ok) told.failed_refs_count += 1;
    CHECK(refs_result == GitResult::Ok ? app.git_tables.base_picker.ref_count == 2 : refs_result == GitResult::SystemError);
    CHECK(run("key Escape\nwait") && !app.git_tables.base_picker.is_open);
}

// The changed files that are shown are those of HEAD, which expected_changes holds, and the tab
// has the hunks against the file at HEAD; or less is shown and the application knows a reason.
static void shown_is_honest(uint32_t project_index, uint32_t tab_index, String base_text, uint32_t entry_count,
                            int64_t failing_call) {
    const ProjectGit *project_git = &app.projects[project_index].git;
    const Tab *tab = &app.tabs[tab_index];
    uint32_t failure_count = told.failed_list_count + told.failed_base_count + told.failed_files_count;
    ProjectGitChangedFiles changed = project_git_changed_files(&app, project_index);
    bool is_list_whole = changed.generation != 0 && !changed.is_listing;
    if (changed.generation != 0) CHECK(changed_files_are_expected(project_index));
    if (!is_list_whole || project_git->reported_list_result != GitResult::Ok) {
        CHECK(project_git->reported_list_result == GitResult::SystemError);
        told.failed_list_count += 1;
    }
    bool is_tab_whole = tab->diff.base_kind == DiffBaseKind::Present && tab->diff.has_hunks;
    if (is_tab_whole) CHECK(tab_hunks_are_exact(tab_index, base_text));
    if (!is_tab_whole) {
        CHECK(tab->diff.base_kind == DiffBaseKind::None);
        CHECK(project_git->problem != ProjectGitProblem::None || tab->git.problem != ProjectGitProblem::None);
        told.failed_base_count += 1;
    }
    const ProjectFileIndex *index = project_files_index(&app, project_index);
    if (index->entry_count != entry_count) {
        // Entries are missing only below a directory that says it could not be read; and what is
        // ignored is listed only when the repository with the rules could not be read, which is said.
        bool has_unreadable = false;
        for (uint32_t entry = 0; entry < index->entry_count; entry += 1) {
            has_unreadable = has_unreadable || index->entries[entry].is_unreadable;
        }
        CHECK(index->entry_count < entry_count ? has_unreadable : index->is_repository_unreadable);
        if (index->is_repository_unreadable) CHECK(has_said_rules);
        told.failed_files_count += 1;
    }
    if (failure_count == told.failed_list_count + told.failed_base_count + told.failed_files_count)
        told.unnoticed_count += 1;
    if (test_failure_count != 0 && getenv("CX_VERBOSE") != nullptr) {
        String message = status_line_message(&app);
        printf("  call %lld: %.*s\n", (long long)failing_call, (int)message.size, (const char *)message.data);
    }
}

static void test_listings_break_off() {
    String directory = repository_create("listing", "");
    commit_first(directory);
    git(directory, "git branch old && mkdir -p docs/deep && echo read > docs/read.md && echo deep > docs/deep/deep.md");
    commit_all(directory, "second");
    git(directory, "git gc -q --prune=now");
    write_file(directory, "docs/deep/third.md", "third\n");
    commit_all(directory, "third");
    change_work_tree(directory, " changed");
    git(directory, "mkdir -p untracked/deep && echo one > untracked/one.txt && echo two > untracked/deep/two.txt && "
                   "rm docs/read.md");
    String base_text = base_file_bytes(directory, "HEAD", SHOWN_NAME);

    app_begin(900, 500, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    uint32_t tab_index = open_file(directory, SHOWN_NAME);
    readdir_call_count.store(0);
    look(project_index);
    int64_t call_count = readdir_call_count.load();
    CHECK(call_count > 20);
    oracle_expect_changes(directory, oracle_revision(directory, ORACLE_HEAD), ".");
    CHECK(changed_files_are_expected(project_index) && tab_hunks_are_exact(tab_index, base_text));
    uint32_t entry_count = project_files_index(&app, project_index)->entry_count;
    CHECK(entry_count > 10);

    // A look makes more calls when one of them failed and something is read again; the calls of
    // a look without a failure are all tried.
    for (int64_t failing_call = 1; failing_call <= call_count + 8; failing_call += 1) {
        readdir_call_count.store(0);
        readdir_failing_call.store(failing_call);
        look(project_index);
        readdir_failing_call.store(0);
        told.round_count += 1;
        shown_is_honest(project_index, tab_index, base_text, entry_count, failing_call);

        look(project_index);
        CHECK(project_git_changed_files(&app, project_index).generation != 0 && changed_files_are_expected(project_index));
        CHECK(app.tabs[tab_index].diff.base_kind == DiffBaseKind::Present && tab_hunks_are_exact(tab_index, base_text));
        const ProjectFileIndex *index = project_files_index(&app, project_index);
        CHECK(index->entry_count == entry_count && index->is_complete);
        CHECK(app.projects[project_index].git.problem == ProjectGitProblem::None);
        if (test_failure_count != 0) break;
    }
    printf("  %u looks with one failing call of readdir() each (%lld calls a look): the changed files said so %u times, "
           "the base picker %u, the base %u, the files of the project %u; %u changed nothing that is shown\n",
           told.round_count, (long long)call_count, told.failed_list_count, told.failed_refs_count, told.failed_base_count,
           told.failed_files_count, told.unnoticed_count);
    CHECK(told.failed_list_count > 0 && told.failed_refs_count > 0 && told.failed_files_count > 0);
    app_end();
}

int main() {
    system_readdir = (SystemReaddir *)dlsym(RTLD_NEXT, "readdir");
    ASSERT(system_readdir != nullptr);
    platform_test_silence_watches(true);
    project_git_tests_begin();
    test_listings_break_off();
    end_test("listings break off");
    project_git_tests_end();
    return test_finish("app_git_oracle_listing_errors");
}
