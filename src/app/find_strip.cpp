#include "app/find_strip.h"

#include "app/app.h"

void find_strip_create(App *) {}

void find_strip_destroy(App *app) {
    app->find_strip = {};
}

void find_strip_update(App *) {}

void find_strip_execute_job(Job *) {}

void find_strip_handle_job(App *, uint32_t) {}

bool find_strip_handle_key(App *, const PlatformEvent *) {
    return false;
}

bool find_strip_handle_command(App *, Command) {
    return false;
}

float find_strip_height(const App *) {
    return 0.0f;
}

void find_strip_draw(App *, Rectangle) {}

void find_strip_search_pattern(const App *, uint32_t, String *pattern, SearchOptions *options) {
    *pattern = {};
    *options = {};
}
