#include "app/project_git.h"

#include "app/app.h"

void project_git_create(App *, uint32_t) {}

void project_git_destroy(App *app, uint32_t project_index) {
    app->projects[project_index].git = {};
}

void project_git_create_tab(App *, uint32_t) {}

void project_git_destroy_tab(App *app, uint32_t tab_index) {
    app->tabs[tab_index].git = {};
}

const DiffBase *project_git_tab_diff_base(const App *, uint32_t) {
    return nullptr;
}

void project_git_update(App *) {}

void project_git_execute_job(Job *) {}

void project_git_handle_job(App *, uint32_t) {}

void project_git_handle_directory_change(App *, const PlatformEvent *) {}

bool project_git_handle_key(App *, const PlatformEvent *) {
    return false;
}

bool project_git_handle_command(App *, Command) {
    return false;
}

void project_git_add_status_items(App *) {}

void project_git_draw(App *, Rectangle) {}

void project_git_append_session_text(const App *, uint32_t, StringBuilder *) {}

void project_git_restore_session_text(App *, uint32_t, String) {}
