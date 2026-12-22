#include <sys/stat.h>

#include "platform/platform_test.h"
#include "test_app_side_panel_changes.h"

// The changes tree of a project whose base cannot be read says so, and goes on saying so in every
// frame while the base is read again, which every look at the repository starts.

static void send_focus(bool is_focused) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::WindowFocus;
    event.is_focused = is_focused;
    app_run_frame(&app, &event, 1);
}

static void test_unreadable_base() {
    project_directory = test_path(&files, "unreadable-base");
    CHECK(mkdir(test_c_string(project_directory), 0755) == 0);
    String resolved = {};
    CHECK(file_path_resolve(project_directory, &files.arena, &resolved) == FileResult::Ok);
    project_directory = resolved;
    run_in_project(
        "git init -q -b main . && echo one > one.txt && git add -A && git commit -q -m one && echo two > two.txt");
    // The tree of the commit is cut to nothing.
    run_in_project(
        "tree=$(git rev-parse 'HEAD^{tree}') && path=.git/objects/$(echo $tree | cut -c1-2)/$(echo $tree | cut -c3-) && "
        "cp $path ../tree.saved && echo $path > ../tree.path && chmod u+w $path && : > $path");
    app_begin(1200, 700, 1.0f, &project_directory, 1);
    CHECK(app.active_project_index != INVALID_INDEX);
    model_reset();
    model_change_count = 0;
    press_key(Key::K, MODIFIER_SHIFT | MODIFIER_COMMAND);
    app_run_until_idle(&app);
    const ProjectGit *git = &app.projects[app.active_project_index].git;
    CHECK(git->base_state == ProjectGitBaseState::Failed && git->problem == ProjectGitProblem::Unreadable);
    CHECK(list_says("no base to compare with"));

    send_focus(false);
    send_focus(true);
    bool is_read_again = false;
    static PlatformEvent events[8];
    for (uint32_t frame = 0; frame < 1000 && (app.jobs.started_count > 0 || frame < 4); frame += 1) {
        is_read_again = is_read_again || git->base_state != ProjectGitBaseState::Failed;
        app.is_draw_needed = true;
        uint32_t event_count = platform_wait_events(events, 8, 0.01);
        app_run_frame(&app, events, event_count);
        CHECK(list_says("no base to compare with"));
    }
    CHECK(is_read_again && git->base_state == ProjectGitBaseState::Failed);

    run_in_project("cp ../tree.saved $(cat ../tree.path)");
    send_focus(false);
    send_focus(true);
    app_run_until_idle(&app);
    CHECK(git->base_state == ProjectGitBaseState::Resolved && panel_row_count() == 1);
    app_end();
}

int main() {
    platform_test_silence_watches(true);
    app_tests_begin();
    test_git_environment_set(files.user_directory);
    test_unreadable_base();
    test_files_end(&files);
    return test_finish("app_side_panel_unreadable_base");
}
