#include "test_app_find_strip_fixture.h"

// The find strip is closed while its search still runs: the search ends with the strip, so that
// nothing selects a match later, under the hands of a user who has gone on typing.

static void test_close_ends_search() {
    uint64_t size = 5 * FIND_STRIP_HEADLESS_STEP_SIZE;
    uint8_t *bytes = memory_reserve(size);
    memset(bytes, '.', size);
    memcpy(bytes + size - 100, "needle", 6);
    begin_with_file("close.txt", {bytes, size}, 1200, 600, 1.0f);
    memory_release(bytes, size);

    press_key(Key::F, MODIFIER_COMMAND);
    type_text(string_literal("needle"));
    app_run_frame(&app, nullptr, 0);
    CHECK(strip()->search_kind == FindStripSearchKind::First && strip()->search_offset < size - 100);
    press_key(Key::Escape, 0);
    CHECK(!strip()->is_open && app.focus == Focus::EditorArea && strip()->search_kind == FindStripSearchKind::None);
    // What is typed now changes the document, which starts a search that was running anew.
    type_text(string_literal("typed"));
    wait_until_idle();
    CHECK(selection_is(5, 5) && active_entry()->document.size == size + 5);
    uint8_t first_bytes[5] = {};
    document_read(&active_entry()->document, 0, first_bytes, sizeof(first_bytes));
    CHECK(memcmp(first_bytes, "typed", 5) == 0);

    // The pattern stays: find next without the strip still searches, to its end.
    press_key(Key::G, MODIFIER_COMMAND);
    wait_until_idle();
    CHECK(!strip()->is_open && selection_is(size + 5 - 100, size + 5 - 94));
    app_end();
}

int main() {
    app_tests_begin();
    if (!find_tests_begin()) return 1;
    test_close_ends_search();
    test_files_end(&files);
    return test_finish("app_find_strip_close");
}
