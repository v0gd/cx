#include "app/project_files.h"

#include "app/app.h"

void project_files_create(App *app, uint32_t project_index) {
    app->projects[project_index].files.watch_id = INVALID_INDEX;
}

void project_files_destroy(App *app, uint32_t project_index) {
    app->projects[project_index].files = {};
}

void project_files_update(App *) {}

void project_files_execute_job(Job *) {}

void project_files_handle_job(App *, uint32_t) {}

void project_files_handle_directory_change(App *, const PlatformEvent *) {}
