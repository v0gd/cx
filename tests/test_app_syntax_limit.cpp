#include "app_test_helpers.h"

// A document with more comments and strings that span lines than SYNTAX_RUN_LIMIT runs describe:
// the status line says up to which line the colors are right, and lexing goes on after a change.

static AppDocument *active_entry() {
    return &app.documents[active_document()];
}

static void test_run_limit() {
    // Every line starts in another state than the line in front of it, which takes a run per line.
    uint64_t line_count = SYNTAX_RUN_LIMIT + 20000;
    String open_line = string_literal("/* open\n");
    String close_line = string_literal("close */ x\n");
    uint64_t size = line_count / 2 * (open_line.size + close_line.size);
    uint8_t *bytes = memory_reserve(size);
    uint64_t offset = 0;
    for (uint64_t line = 0; line < line_count; line += 2) {
        memcpy(bytes + offset, open_line.data, open_line.size);
        memcpy(bytes + offset + open_line.size, close_line.data, close_line.size);
        offset += open_line.size + close_line.size;
    }
    String path = test_path(&files, "many.cpp");
    CHECK(test_file_write(path, {bytes, size}));
    memory_release(bytes, size);

    app_begin(1200, 600, 1.0f, &path, 1);
    CHECK(active_document() != INVALID_INDEX && active_entry()->is_loaded);
    AppDocument *entry = active_entry();
    app_run_until_idle(&app);
    CHECK(entry->syntax_states.is_truncated && entry->syntax_states.stale_ranges[0].first_line == SYNTAX_RUN_LIMIT);
    CHECK(message_is(
        "many.cpp has too many comments and strings that span lines: the colors are right up to line 262145 only"));

    // A change in front of that line is lexed all the same: the comment it opens reaches the line behind it.
    CHECK(run("text /* new\nkey Return\nwait"));
    CHECK(syntax_states_at_line(&entry->syntax_states, 1).mode != 0);
    CHECK(entry->syntax_states.is_truncated && entry->syntax_states.stale_ranges[0].first_line == SYNTAX_RUN_LIMIT + 1);
    // Said once for the document, not once per change.
    CHECK(run("key Escape\nwait") && message_is(""));
    CHECK(run("text y\nwait") && message_is(""));

    // With the constructs gone the pass reaches the last line again.
    CHECK(run("key Command+A\ntext int value = 1;\nkey Return\ntext /* a comment\nkey Return\nwait"));
    CHECK(!entry->syntax_states.is_truncated && syntax_states_next_line(&entry->syntax_states) == INVALID_LINE);
    CHECK(syntax_states_at_line(&entry->syntax_states, 2).mode != 0 && message_is(""));
    app_end();
}

int main() {
    app_tests_begin();
    test_run_limit();
    test_files_end(&files);
    return test_finish("app_syntax_limit");
}
