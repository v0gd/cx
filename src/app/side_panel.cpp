#include "app/side_panel.h"

#include "app/app.h"

void side_panel_create(App *, uint32_t) {}

void side_panel_destroy(App *app, uint32_t project_index) {
    app->projects[project_index].side_panel = {};
}

void side_panel_update(App *) {}

void side_panel_execute_job(Job *) {}

void side_panel_handle_job(App *, uint32_t) {}

bool side_panel_handle_key(App *, const PlatformEvent *) {
    return false;
}

bool side_panel_handle_command(App *, Command) {
    return false;
}

void side_panel_draw(App *, Rectangle) {}

void side_panel_append_session_text(const App *, uint32_t, StringBuilder *) {}

void side_panel_restore_session_text(App *, uint32_t, String) {}
