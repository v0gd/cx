#include "app/session.h"

#include "app/app.h"

void session_create(App *) {}

void session_destroy(App *app) {
    app->session = {};
}

void session_update(App *) {}

void session_execute_job(Job *) {}

void session_handle_job(App *, uint32_t) {}

void session_handle_directory_change(App *, const PlatformEvent *) {}
