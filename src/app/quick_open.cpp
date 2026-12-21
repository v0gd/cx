#include "app/quick_open.h"

#include "app/app.h"

void quick_open_create(App *) {}

void quick_open_destroy(App *app) {
    app->quick_open = {};
}

void quick_open_update(App *) {}

void quick_open_execute_job(Job *) {}

void quick_open_handle_job(App *, uint32_t) {}

bool quick_open_handle_key(App *, const PlatformEvent *) {
    return false;
}

bool quick_open_handle_command(App *, Command) {
    return false;
}

void quick_open_draw(App *, Rectangle) {}
