#include <cstdio>
#include <cstdlib>

#include "app/app.h"
#include "app/script.h"
#include "app_test_helpers.h"

// The status line: which message stands when two meet, and which items a narrow row keeps.

static void draw() {
    app.is_draw_needed = true;
    app_run_until_idle(&app);
}

static const StatusItem *status_item(const char *text) {
    for (uint32_t index = 0; index < app.status_line.item_count; index += 1) {
        const StatusItem *item = &app.status_line.items[index];
        if (string_equals({item->text, item->text_size}, string_from_c_string(text))) return item;
    }
    return nullptr;
}

static bool item_is_shown(const char *text) {
    const StatusItem *item = status_item(text);
    return item != nullptr && !item->is_left_out;
}

static bool item_is_left_out(const char *text) {
    const StatusItem *item = status_item(text);
    return item != nullptr && item->is_left_out;
}

// The heavier message stays until the user does something: a note of something that happened by
// itself does not hide a failure the user has not seen.
static void test_message_order() {
    String directory = test_path(&files, "messages");
    CHECK(mkdir(test_c_string(directory), 0755) == 0);
    CHECK(test_file_write(join(directory, "notes.txt"), string_literal("notes\n")));
    String path = join(directory, "notes.txt");
    app_begin(1600, 600, 2.0f, &path, 1);

    const MessageKind kinds[3] = {MessageKind::Information, MessageKind::Warning, MessageKind::Error};
    const char *texts[3] = {"a note", "a warning", "an error"};
    for (uint32_t shown = 0; shown < 3; shown += 1) {
        for (uint32_t next = 0; next < 3; next += 1) {
            status_line_set_message(&app, MessageKind::Information, {});
            status_line_set_message(&app, kinds[shown], string_literal("shown first"));
            uint32_t sequence = app.status_line.message_sequence;
            // In one step and in two.
            status_line_set_message(&app, kinds[next], string_from_c_string(texts[next]));
            bool is_replaced = next >= shown;
            CHECK(message_is(is_replaced ? texts[next] : "shown first"));
            CHECK(app.status_line.message_kind == kinds[is_replaced ? next : shown]);
            CHECK((app.status_line.message_sequence != sequence) == is_replaced);
            sequence = app.status_line.message_sequence;
            StringBuilder message = status_line_begin_message(&app, kinds[next]);
            CHECK(is_replaced ? message_is("") : message_is("shown first"));
            string_builder_append(&message, string_literal("number "));
            string_builder_append_uint64(&message, 12);
            status_line_end_message(&app, &message);
            CHECK(message_is(is_replaced ? "number 12" : "shown first"));
            CHECK((app.status_line.message_sequence != sequence) == is_replaced);
        }
    }
    // An empty message removes whatever is shown.
    status_line_set_message(&app, MessageKind::Error, string_literal("an error"));
    status_line_set_message(&app, MessageKind::Information, {});
    CHECK(message_is(""));
    status_line_set_message(&app, MessageKind::Information, string_literal("a note"));
    CHECK(message_is("a note"));

    // What the user does makes room: a command, text, a press, an answer. A note stays.
    const char *steps[4] = {"key Right\nwait", "text a\nwait", "press 900 300\nrelease 900 300\nwait",
                            "answer Cancel\nwait"};
    for (uint32_t step = 0; step < 4; step += 1) {
        // The document is unsaved by now, so closing its tab asks.
        if (step == 3) CHECK(run("key Command+W\nwait") && app.question.is_open);
        status_line_set_message(&app, MessageKind::Error, string_literal("an error"));
        status_line_set_message(&app, MessageKind::Information, string_literal("a note"));
        CHECK(message_is("an error"));
        CHECK(run(steps[step]) && message_is(""));
        status_line_set_message(&app, MessageKind::Information, string_literal("a note"));
        CHECK(run(steps[step == 3 ? 0 : step]) && message_is("a note"));
    }
    CHECK(run("key Command+Z\nkey Command+Z\nwait"));

    // A save that fails stays in the status line under what happens by itself afterwards.
    CHECK(run("text more\nwait"));
    file_fault = {FileFaultKind::Fail, 0};
    CHECK(run("key Command+S\nwait"));
    file_fault = {};
    CHECK(message_starts_with("notes.txt was not saved: ") && app.status_line.message_kind == MessageKind::Error);
    status_line_set_message(&app, MessageKind::Information, string_literal("reloaded other.txt: it changed on disk"));
    status_line_set_message(&app, MessageKind::Warning, string_literal("no diff, the base ref no longer exists"));
    draw();
    CHECK(message_starts_with("notes.txt was not saved: ") && app.status_line.message_kind == MessageKind::Error);
    CHECK(run("key Command+S\nwait"));
    CHECK(message_starts_with("saved "));
    app_end();
}

// A row without room for every item keeps the place of the caret and the items of the git state,
// and leaves out the properties of the document first.
static void test_narrow_row() {
    String directory = test_path(&files, "narrow");
    CHECK(mkdir(test_c_string(directory), 0755) == 0);
    CHECK(test_file_write(join(directory, "notes.txt"), string_literal("notes\n")));
    String path = join(directory, "notes.txt");
    app_begin(1400, 400, 1.0f, &path, 1);
    const char *git_item = "no diff: no repository";
    const char *caret_item = "line 1, column 1";
    const char *properties[4] = {"UTF-8", "LF", "4 spaces", "Plain Text"};
    draw();
    CHECK(item_is_shown(git_item) && item_is_shown(caret_item));
    for (uint32_t index = 0; index < 4; index += 1) CHECK(item_is_shown(properties[index]));

    bool was_caret_alone = false;
    bool were_properties_left_out = false;
    uint32_t shown_count_before = 6;
    for (uint32_t width = 1400; width >= 120; width -= 20) {
        char step[64];
        snprintf(step, sizeof(step), "resize %u 400\nwait", width);
        CHECK(run(step));
        draw();
        uint32_t property_shown_count = 0;
        for (uint32_t index = 0; index < 4; index += 1) property_shown_count += item_is_shown(properties[index]) ? 1 : 0;
        // The properties go first, from the left, then the git state, last the caret.
        for (uint32_t index = 0; index + 1 < 4; index += 1) {
            CHECK(!item_is_shown(properties[index]) || item_is_shown(properties[index + 1]));
        }
        if (property_shown_count < 4) CHECK(status_item(git_item) != nullptr && status_item(caret_item) != nullptr);
        if (item_is_left_out(git_item)) CHECK(property_shown_count == 0);
        if (item_is_left_out(caret_item)) CHECK(property_shown_count == 0 && item_is_left_out(git_item));
        uint32_t shown_count =
            property_shown_count + (item_is_shown(git_item) ? 1 : 0) + (item_is_shown(caret_item) ? 1 : 0);
        CHECK(shown_count <= shown_count_before);
        shown_count_before = shown_count;
        if (property_shown_count == 0 && item_is_shown(git_item) && item_is_shown(caret_item)) {
            were_properties_left_out = true;
        }
        if (item_is_left_out(git_item) && item_is_shown(caret_item)) was_caret_alone = true;
        CHECK(!app.draw_list.is_truncated && app.draw_list.clip_depth == 0);
    }
    CHECK(were_properties_left_out && was_caret_alone);

    // A message takes its room first, and the same order holds for what is left.
    CHECK(run("resize 700 400\nwait"));
    status_line_set_message(&app, MessageKind::Error, string_literal("cannot save notes.txt: permission denied"));
    draw();
    CHECK(item_is_shown(caret_item) && item_is_left_out("UTF-8") && item_is_left_out("LF"));
    save_frame("status_line_narrow_with_message");
    app_end();
}

int main() {
    app_tests_begin();
    test_message_order();
    test_narrow_row();
    test_files_end(&files);
    return test_finish("app_status_line");
}
