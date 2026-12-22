#include <unistd.h>

#include "test_app_find_strip_fixture.h"

// Replace all is all or nothing: whatever happens between the press and the last frame, the
// document and its file hold the text with every match replaced or the text as it was.

static const char *const PADDING_LINE = "nothing to find in this line of the text\n";

// `line_count` lines "<index> <word>".
static String numbered_lines(uint32_t line_count, const char *word) {
    StringBuilder text = string_builder_create((uint64_t)line_count * 24 + 64, &files.arena);
    for (uint32_t index = 0; index < line_count; index += 1) {
        string_builder_append_uint64(&text, index);
        string_builder_append_byte(&text, ' ');
        string_builder_append(&text, string_from_c_string(word));
        string_builder_append_byte(&text, '\n');
    }
    return string_builder_string(&text);
}

// Writes `head` and `padding_line_count` lines without a match, which make the job last.
static void write_padded_file(String path, String head, uint64_t padding_line_count) {
    FILE *file = fopen(test_c_string(path), "wb");
    CHECK(file != nullptr);
    if (file == nullptr) return;
    CHECK(fwrite(head.data, 1, head.size, file) == head.size);
    uint64_t line_size = strlen(PADDING_LINE);
    bool is_written = true;
    for (uint64_t index = 0; index < padding_line_count; index += 1) {
        is_written = is_written && fwrite(PADDING_LINE, 1, line_size, file) == line_size;
    }
    CHECK(is_written && fclose(file) == 0);
}

// The file at `path` is `head`, the padding and `tail`.
static bool padded_file_is(String path, String head, uint64_t padding_line_count, String tail) {
    uint64_t line_size = strlen(PADDING_LINE);
    FILE *file = fopen(test_c_string(path), "rb");
    if (file == nullptr) return false;
    uint64_t used_size = files.arena.used_size;
    uint8_t *bytes = arena_allocate(&files.arena, head.size + line_size + tail.size, 1);
    bool is_equal = bytes != nullptr && fread(bytes, 1, head.size + line_size, file) == head.size + line_size &&
                    memcmp(bytes, head.data, head.size) == 0 && memcmp(bytes + head.size, PADDING_LINE, line_size) == 0;
    uint64_t tail_offset = head.size + padding_line_count * line_size;
    is_equal = is_equal && fseeko(file, (off_t)tail_offset, SEEK_SET) == 0;
    is_equal = is_equal && fread(bytes, 1, tail.size + 1, file) == tail.size && memcmp(bytes, tail.data, tail.size) == 0;
    fclose(file);
    arena_rewind(&files.arena, used_size);
    return is_equal;
}

static bool is_replace_job_finished() {
    JobQueue *queue = &app.jobs.queue;
    pthread_mutex_lock(&queue->mutex);
    bool is_finished = queue->states[strip()->replace_job_index] == JobState::Finished;
    pthread_mutex_unlock(&queue->mutex);
    return is_finished;
}

static void run_frame_with(const PlatformEvent *events, uint32_t event_count) {
    CHECK(app_event_capacity(&app) >= event_count);
    app_run_frame(&app, events, event_count);
}

// The user is asked whether a document is saved before its tab closes, and presses "Save" in the
// frame that takes the job of a replace all: the save writes the text as it was, not the text
// with the matches of the first frame replaced. Returns false when the job ended too early for
// that frame to be the one.
static bool save_pressed_in_the_frame_of_the_job(uint64_t padding_line_count) {
    constexpr uint32_t MATCH_COUNT = 3 * FIND_STRIP_APPLIED_EDIT_LIMIT;
    uint64_t used_size = files.arena.used_size;
    String untouched = numbered_lines(MATCH_COUNT, "ab");
    String replaced = numbered_lines(MATCH_COUNT, "wxyz");
    String path = test_path(&files, "pressed.txt");
    write_padded_file(path, untouched, padding_line_count);
    app_begin(900, 400, 1.0f, &path, 1);
    CHECK(run("key Command+Down\ntext x\nkey Option+Command+F\ntext ab\nkey Tab\ntext wxyz\nwait"));
    CHECK(app_document_is_unsaved(&app, active_document()));
    press_key(Key::Return, MODIFIER_OPTION | MODIFIER_COMMAND);
    press_key(Key::W, MODIFIER_COMMAND);
    app.is_draw_needed = true;
    app_run_frame(&app, nullptr, 0);
    float x = 0.0f;
    float y = 0.0f;
    bool is_asked = app.question.is_open && item_center(ui_id(string_literal("question button"), 0), &x, &y);
    send(PlatformEventKind::PointerMove, x, y, PointerButton::Left);
    bool is_reached = is_asked && strip()->replace_state == FindStripReplaceState::Searching;
    if (is_reached) {
        for (uint32_t wait_count = 0; !is_replace_job_finished() && wait_count < 120000; wait_count += 1) usleep(1000);
        CHECK(is_replace_job_finished());
        PlatformEvent events[2] = {};
        events[0].kind = PlatformEventKind::PointerPress;
        events[1].kind = PlatformEventKind::PointerRelease;
        for (uint32_t index = 0; index < 2; index += 1) {
            events[index].x = x;
            events[index].y = y;
            events[index].button = PointerButton::Left;
            events[index].press_count = 1;
        }
        run_frame_with(events, 2);
        CHECK(strip()->replace_state == FindStripReplaceState::Applying);
        wait_until_idle();
        CHECK(strip()->replace_state == FindStripReplaceState::Idle &&
              active_entry()->document.size == replaced.size + padding_line_count * strlen(PADDING_LINE) + 1);

        CHECK(padded_file_is(path, untouched, padding_line_count, string_literal("x")) ||
              padded_file_is(path, replaced, padding_line_count, string_literal("x")));
        // The document changed after the save began: the user is asked again.
        CHECK(app.question.is_open && app_document_is_unsaved(&app, active_document()));
        CHECK(run("answer Discard\nwait") && app_active_tab(&app) == INVALID_INDEX);
    }
    app_end();
    arena_rewind(&files.arena, used_size);
    return is_reached;
}

static void test_save_pressed_in_the_frame_of_the_job() {
    bool is_reached = false;
    for (uint64_t padding_line_count = 1 << 18; !is_reached && padding_line_count <= 1 << 24; padding_line_count *= 4) {
        is_reached = save_pressed_in_the_frame_of_the_job(padding_line_count);
    }
    CHECK(is_reached);
}

int main() {
    app_tests_begin();
    if (!find_tests_begin()) return 1;
    test_save_pressed_in_the_frame_of_the_job();
    return test_finish("app_find_strip_replace_all");
}
