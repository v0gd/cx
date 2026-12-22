#include <cstdio>
#include <cstdlib>

#include "app/app.h"
#include "app/script.h"
#include "app_test_helpers.h"
#include "text/unicode.h"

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

// The cells of `text` as the status line counts them.
static uint32_t cells_of(String text) {
    return text_cell_count(text);
}

static bool text_is_cluster_boundary(String text, uint64_t boundary_offset) {
    uint64_t offset = 0;
    while (offset < boundary_offset) offset += cluster_next(text.data + offset, text.size - offset).size;
    return offset == boundary_offset;
}

// A message that does not fit gives up its path, not its reason: every cell limit for random
// paths against the rule of app/status_line.h.
static void test_message_path_gives_way() {
    String path = test_path(&files, "paths.txt");
    CHECK(test_file_write(path, string_literal("x\n")));
    app_begin(1000, 300, 1.0f, &path, 1);
    StatusLine *line = &app.status_line;
    const char *pieces[] = {"/",
                            "a",
                            "long_directory_name",
                            "\xC3\xA9t\xC3\xA9",
                            "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E",
                            ".txt",
                            "e\xCC\x81",
                            "\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x92\xBB",
                            " ",
                            "src"};
    const char *prefixes[] = {"cannot open ", "", "saved "};
    const char *suffixes[] = {": permission denied", "", " is not a changed file any more"};
    uint64_t seed = 20261222;
    for (uint32_t round = 0; round < 300; round += 1) {
        uint8_t path_bytes[512];
        StringBuilder random_path = {path_bytes, 0, sizeof(path_bytes), false};
        uint32_t piece_count = 1 + (uint32_t)(hash_uint64(seed += 1) % 14);
        for (uint32_t index = 0; index < piece_count; index += 1) {
            string_builder_append(&random_path, string_from_c_string(pieces[hash_uint64(seed += 1) % 10]));
        }
        String prefix = string_from_c_string(prefixes[round % 3]);
        String suffix = string_from_c_string(suffixes[(round / 3) % 3]);
        String shown_path = string_builder_string(&random_path);
        StringBuilder message = status_line_begin_message(&app, MessageKind::Error);
        string_builder_append(&message, prefix);
        status_line_append_path(&message, shown_path);
        string_builder_append(&message, suffix);
        status_line_end_message(&app, &message);

        // The marks around the path are gone, and the status line knows where the path is.
        String whole = status_line_message(&app);
        CHECK(whole.size == prefix.size + shown_path.size + suffix.size && string_find_byte(whole, 0, 0) == INVALID_OFFSET);
        CHECK(line->message_path_offset == prefix.size && line->message_path_size == shown_path.size);
        uint32_t path_cell_count = cells_of(shown_path);
        uint32_t rest_cell_count = cells_of(prefix) + cells_of(suffix);
        for (uint32_t cell_limit = 0; cell_limit <= rest_cell_count + path_cell_count + 2; cell_limit += 1) {
            uint8_t bytes[STATUS_MESSAGE_FITTED_SIZE_LIMIT];
            String fitted = status_line_fit_message(line, cell_limit, bytes, sizeof(bytes));
            if (cell_limit >= rest_cell_count + path_cell_count) {
                CHECK(string_equals(fitted, whole));
                continue;
            }
            // Down to the "…" alone.
            uint32_t path_room = maximum<uint32_t>(cell_limit - minimum(cell_limit, rest_cell_count), 1);
            if (path_room >= path_cell_count) {
                CHECK(string_equals(fitted, whole));
                continue;
            }
            // The rest is whole, and the path is its start, "…" and its end, cut at cluster boundaries.
            CHECK(string_starts_with(fitted, prefix) && string_ends_with(fitted, suffix));
            String middle = string_slice(fitted, prefix.size, fitted.size - suffix.size);
            uint64_t ellipsis_offset = INVALID_OFFSET;
            for (uint64_t offset = 0; offset + 3 <= middle.size && ellipsis_offset == INVALID_OFFSET; offset += 1) {
                String head = string_slice(middle, 0, offset);
                String tail = string_slice(middle, offset + 3, middle.size);
                bool is_ellipsis = memcmp(middle.data + offset, "\xE2\x80\xA6", 3) == 0;
                if (is_ellipsis && string_starts_with(shown_path, head) && string_ends_with(shown_path, tail) &&
                    text_is_cluster_boundary(shown_path, head.size) &&
                    text_is_cluster_boundary(shown_path, shown_path.size - tail.size)) {
                    ellipsis_offset = offset;
                }
            }
            CHECK(ellipsis_offset != INVALID_OFFSET);
            if (ellipsis_offset == INVALID_OFFSET) continue;
            uint32_t head_cell_count = cells_of(string_slice(middle, 0, ellipsis_offset));
            uint32_t tail_cell_count = cells_of(string_slice(middle, ellipsis_offset + 3, middle.size));
            // The widest cluster of the pieces has two cells: each side wastes at most one.
            CHECK(head_cell_count <= (path_room - 1) / 3 && head_cell_count + 2 > (path_room - 1) / 3);
            CHECK(head_cell_count + 1 + tail_cell_count <= path_room &&
                  head_cell_count + 1 + tail_cell_count + 3 > path_room);
            if (cell_limit > rest_cell_count) CHECK(cells_of(fitted) <= cell_limit);
        }
    }

    // A path beyond STATUS_MESSAGE_PATH_SIZE_LIMIT keeps its end, a message that is cut inside its
    // path ends with it, and text with marks that is set as a message later loses them too.
    uint8_t long_bytes[2 * STATUS_MESSAGE_SIZE_LIMIT];
    memset(long_bytes, 'p', sizeof(long_bytes));
    StringBuilder message = status_line_begin_message(&app, MessageKind::Error);
    string_builder_append(&message, string_literal("cannot open "));
    status_line_append_path(&message, {long_bytes, 600});
    string_builder_append(&message, string_literal(": no such file"));
    status_line_end_message(&app, &message);
    CHECK(line->message_path_offset == 12 && line->message_path_size == 3 + STATUS_MESSAGE_PATH_SIZE_LIMIT);
    CHECK(string_ends_with(status_line_message(&app), string_literal("ppp: no such file")));
    message = status_line_begin_message(&app, MessageKind::Error);
    for (uint32_t index = 0; index < 5; index += 1) status_line_append_path(&message, {long_bytes, 250});
    status_line_end_message(&app, &message);
    CHECK(line->message_size <= STATUS_MESSAGE_SIZE_LIMIT && line->message_path_size == 250);
    CHECK(string_find_byte(status_line_message(&app), 0, 0) == INVALID_OFFSET);
    uint8_t other_bytes[128];
    StringBuilder other = {other_bytes, 0, sizeof(other_bytes), false};
    status_line_append_path(&other, string_literal("docs/notes.md"));
    string_builder_append(&other, string_literal(": modified"));
    status_line_set_message(&app, MessageKind::Information, {});
    status_line_set_message(&app, MessageKind::Information, string_builder_string(&other));
    CHECK(message_is("docs/notes.md: modified") && line->message_path_offset == 0 && line->message_path_size == 13);
    status_line_set_message(&app, MessageKind::Information, string_literal("no path"));
    CHECK(message_is("no path") && line->message_path_size == 0);
    app_end();
}

// The glyphs of `color` in the status line of the frame drawn last, from left to right.
static uint32_t status_glyphs(Color color, DrawInstance *glyphs, uint32_t glyph_capacity) {
    uint32_t count = 0;
    for (uint64_t index = 0; index < app.draw_list.instances.count; index += 1) {
        const DrawInstance *instance = &app.draw_list.instances.items[index];
        bool has_color =
            instance->color.red == color.red && instance->color.green == color.green && instance->color.blue == color.blue;
        if (instance->kind != DrawKind::Glyph || !has_color || instance->y < app.layout.status_line.y) continue;
        if (count < glyph_capacity) glyphs[count] = *instance;
        count += 1;
    }
    return count;
}

// The same in a frame: a row too narrow for the message shows the whole reason, and what it shows
// is what status_line_fit_message says for the cells the items leave.
static void test_message_path_in_narrow_row() {
    String directory = test_path(&files, "narrow path");
    CHECK(mkdir(test_c_string(directory), 0755) == 0);
    String path = join(directory, "notes.txt");
    CHECK(test_file_write(path, string_literal("notes\n")));
    const MessageKind kinds[2] = {MessageKind::Error, MessageKind::Information};
    const ThemeColor colors[2] = {ThemeColor::ErrorText, ThemeColor::Text};
    for (uint32_t width = 300; width <= 1500; width += 150) {
        app_begin(width, 300, 1.0f, &path, 1);
        for (uint32_t round = 0; round < 2; round += 1) {
            Color color = app.theme.colors[(uint32_t)colors[round]];
            status_line_set_message(&app, MessageKind::Information, {});
            StringBuilder message = status_line_begin_message(&app, kinds[round]);
            string_builder_append(&message, string_literal("cannot open "));
            status_line_append_path(&message,
                                    string_literal("/private/var/folders/rw/a_directory_with_a_long_name/another_directory/"
                                                   "and_a_third_one_that_is_long/project_at_the_end/missing_file.txt"));
            string_builder_append(&message, string_literal(": no such file or directory"));
            status_line_end_message(&app, &message);
            draw();
            static DrawInstance shown[512];
            static DrawInstance expected[512];
            uint32_t shown_count = status_glyphs(color, shown, 512);
            bool is_caret_place_shown = item_is_shown("line 1, column 1");
            // A note is cut in front of the place of the caret; a failure takes the place too.
            CHECK(round == 0 || is_caret_place_shown);

            // The same row with the fitted text as a message without a path.
            float message_x = app.layout.status_line.x + app.ui.metrics.padding_x;
            float right = app.layout.status_line.x + app.layout.status_line.width;
            for (uint32_t index = 0; index < app.status_line.item_count; index += 1) {
                const StatusItem *item = &app.status_line.items[index];
                if (item->is_left_out) continue;
                if (!item->is_continuation) right -= 2.0f * app.ui.metrics.padding_x + app.ui.metrics.border;
                right -= (float)text_cell_count({item->text, item->text_size}) * app.ui.metrics.cell_width;
            }
            float message_width = right - app.ui.metrics.padding_x - message_x;
            uint32_t cell_limit =
                message_width >= app.ui.metrics.cell_width ? (uint32_t)(message_width / app.ui.metrics.cell_width) : 0;
            uint8_t bytes[STATUS_MESSAGE_FITTED_SIZE_LIMIT];
            String fitted = status_line_fit_message(&app.status_line, cell_limit, bytes, sizeof(bytes));
            uint32_t rest_cell_count = cells_of(string_literal("cannot open : no such file or directory"));
            bool has_room_for_reason = cell_limit >= rest_cell_count + STATUS_MESSAGE_PATH_CELL_MINIMUM;
            if (has_room_for_reason) {
                CHECK(string_starts_with(fitted, string_literal("cannot open /")) &&
                      string_ends_with(fitted, string_literal("missing_file.txt: no such file or directory")));
                CHECK(cells_of(fitted) <= cell_limit);
            }
            // At 600 pixels and more a failure has its whole reason, whatever the items would like.
            if (round == 0 && width >= 600) CHECK(has_room_for_reason);
            uint8_t fitted_copy[STATUS_MESSAGE_FITTED_SIZE_LIMIT];
            memcpy(fitted_copy, fitted.data, fitted.size);
            status_line_set_message(&app, MessageKind::Information, {});
            status_line_set_message(&app, kinds[round], {fitted_copy, fitted.size});
            // It leaves the items the same room only when the status line knows its path too.
            app.status_line.message_path_offset = 12;
            app.status_line.message_path_size = (uint32_t)(fitted.size - 12 - 27);
            draw();
            uint32_t expected_count = status_glyphs(color, expected, 512);
            CHECK(shown_count == expected_count && shown_count <= 512);
            for (uint32_t index = 0; index < minimum(shown_count, expected_count) && index < 512; index += 1) {
                CHECK(shown[index].x == expected[index].x && shown[index].atlas_x == expected[index].atlas_x &&
                      shown[index].atlas_y == expected[index].atlas_y);
            }
        }
        if (width == 600) save_frame("status_line_message_path_600");
        app_end();
    }
}

int main() {
    app_tests_begin();
    test_message_order();
    test_narrow_row();
    test_message_path_gives_way();
    test_message_path_in_narrow_row();
    test_files_end(&files);
    return test_finish("app_status_line");
}
