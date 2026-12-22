#include <sys/stat.h>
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

// A save asks whether a read-only file is replaced while a replace all searches, and the user
// presses "Replace" in the frame that takes the job of the replace all: the save writes the text
// as it was, not the text with the matches of the first frame replaced. Returns false when the
// job ended too early for that frame to be the one.
static bool save_allowed_in_the_frame_of_the_job(uint64_t padding_line_count) {
    constexpr uint32_t MATCH_COUNT = 3 * FIND_STRIP_APPLIED_EDIT_LIMIT;
    uint64_t used_size = files.arena.used_size;
    String untouched = numbered_lines(MATCH_COUNT, "ab");
    String replaced = numbered_lines(MATCH_COUNT, "wxyz");
    String path = test_path(&files, "pressed.txt");
    unlink(test_c_string(path));
    write_padded_file(path, untouched, padding_line_count);
    CHECK(chmod(test_c_string(path), 0444) == 0);
    app_begin(900, 400, 1.0f, &path, 1);
    CHECK(run("key Command+Down\ntext x\nkey Option+Command+F\ntext ab\nkey Tab\ntext wxyz\nwait"));
    CHECK(app_document_is_unsaved(&app, active_document()));
    press_key(Key::Return, MODIFIER_OPTION | MODIFIER_COMMAND);
    press_key(Key::S, MODIFIER_COMMAND);
    uint64_t save_start = time_now_nanoseconds();
    while (!app.question.is_open && strip()->replace_state == FindStripReplaceState::Searching &&
           !is_replace_job_finished() && test_seconds_since(save_start) < TEST_PATIENCE_SECONDS) {
        usleep(200);
        app_run_frame(&app, nullptr, 0);
    }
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
        // The save wrote one of the two texts, and the document knows which.
        bool is_file_replaced = padded_file_is(path, replaced, padding_line_count, string_literal("x"));
        CHECK(is_file_replaced || padded_file_is(path, untouched, padding_line_count, string_literal("x")));
        CHECK(app_document_is_unsaved(&app, active_document()) == !is_file_replaced && !app.question.is_open);
    }
    app_end();
    unlink(test_c_string(path));
    arena_rewind(&files.arena, used_size);
    return is_reached;
}

static void test_save_allowed_in_the_frame_of_the_job() {
    bool is_reached = false;
    for (uint64_t padding_line_count = 1 << 18; !is_reached && padding_line_count <= 1 << 24; padding_line_count *= 4) {
        is_reached = save_allowed_in_the_frame_of_the_job(padding_line_count);
    }
    CHECK(is_reached);
}

// What can come between the press that asks for a replace all and its last frame.
enum struct Interruption : uint8_t {
    None,
    Escape,               // in the strip: cancels the search, or closes the strip
    PatternText,          // typed into the pattern field
    DocumentText,         // typed into the document
    DocumentTextInEveryFrame,   // from the frame on that is named: no key is lost, and none overtakes another
    Undo,
    Save,
    Quit,
    QuitWithNothingUnsaved,
    FileChange,           // another text in the file, reported by the watch
    FileChangeWithNothingUnsaved,
    Reload,
    PathOpen,
    TabClose,             // at once, as when its file cannot be loaded
    TabCloseRequest,      // as the key and the button of the tab ask for it
    TabCloseRequestWithNothingUnsaved,
    ProjectCloseRequest,
    ProjectCloseRequestWithNothingUnsaved,
    Count,
};

static const char *const INTERRUPTION_NAMES[] = {
    "nothing",
    "Escape",
    "text for the pattern",
    "text for the document",
    "text for the document in every frame",
    "undo",
    "save",
    "quit",
    "quit with nothing unsaved",
    "another file",
    "another file with nothing unsaved",
    "reload",
    "another path opened",
    "tab closed",
    "a request to close the tab",
    "a request to close the tab with nothing unsaved",
    "a request to close the project",
    "a request to close the project with nothing unsaved",
};

struct Outcomes {
    uint32_t replaced_count;
    uint32_t untouched_count;
    uint32_t gone_count;       // the document was closed or replaced by the file as it is on disk
};

static String concatenated(String first, const char *second) {
    StringBuilder text = string_builder_create(first.size + strlen(second) + 1, &files.arena);
    string_builder_append(&text, first);
    string_builder_append(&text, string_from_c_string(second));
    return string_builder_string(&text);
}

static void run_frame_with_event(PlatformEventKind kind, Key key, uint8_t modifiers, String text) {
    PlatformEvent event = {};
    event.kind = kind;
    event.key = key;
    event.modifiers = modifiers;
    event.text = text;
    run_frame_with(&event, 1);
}

// A replace all of INTERRUPTED_MATCH_COUNT matches, whose edits go in over four frames, with
// `interruption` in the frame `point` behind the press: 0 is a frame while the job may still
// search, 1 the frame that takes the job, 2 the second frame that only holds the input, 3 to 6
// the frames that put edits in, 7 the frame behind the last. Whatever comes, the document holds
// the text with every match replaced or the text as it was, or it is gone as a whole, and so does
// the file. A quit request and a request to close the tab or its project wait for the replace
// all, say so in the status line, and then ask about the document, which is unsaved now.
constexpr uint32_t INTERRUPTED_MATCH_COUNT = 3 * FIND_STRIP_APPLIED_EDIT_LIMIT + 5;
constexpr uint32_t INTERRUPTED_POINT_COUNT = 8;

static void replace_all_interrupted(Interruption interruption, uint32_t point, Outcomes *outcomes) {
    uint64_t used_size = files.arena.used_size;
    uint64_t failure_count = test_failure_count;
    bool is_unsaved_at_start = interruption != Interruption::QuitWithNothingUnsaved &&
                               interruption != Interruption::FileChangeWithNothingUnsaved &&
                               interruption != Interruption::TabCloseRequestWithNothingUnsaved &&
                               interruption != Interruption::ProjectCloseRequestWithNothingUnsaved;
    bool is_typed_into_document = interruption == Interruption::DocumentText ||
                                  interruption == Interruption::DocumentTextInEveryFrame ||
                                  interruption == Interruption::Undo;
    bool is_quit = interruption == Interruption::Quit || interruption == Interruption::QuitWithNothingUnsaved;
    bool is_tab_close_request =
        interruption == Interruption::TabCloseRequest || interruption == Interruption::TabCloseRequestWithNothingUnsaved;
    bool is_project_close_request = interruption == Interruption::ProjectCloseRequest ||
                                    interruption == Interruption::ProjectCloseRequestWithNothingUnsaved;
    bool is_closing = is_quit || is_tab_close_request || is_project_close_request;
    const char *waiting_message_start =
        is_quit ? "before cx quits: "
                : (is_tab_close_request ? "before its tab is closed: " : "before its project is closed: ");
    bool is_file_change =
        interruption == Interruption::FileChange || interruption == Interruption::FileChangeWithNothingUnsaved;
    const char *typed_at_start = is_unsaved_at_start ? "x" : "";
    String file_text = numbered_lines(INTERRUPTED_MATCH_COUNT, "ab");
    String untouched = concatenated(file_text, typed_at_start);
    String replaced = concatenated(numbered_lines(INTERRUPTED_MATCH_COUNT, "wxyz"), typed_at_start);
    String other_text = numbered_lines(100, "ab of another file");
    String path = test_path(&files, "interrupted.txt");
    String other_path = test_path(&files, "opened.txt");
    CHECK(test_file_write(path, file_text) && test_file_write(other_path, other_text));
    app_begin(900, 400, 1.0f, &path, 1);
    CHECK(run("key Option+Command+F\ntext ab\nkey Tab\ntext wxyz\nkey Escape\nkey Command+Down\nwait"));
    if (is_unsaved_at_start) CHECK(run("text x\nwait"));
    CHECK(document_is(untouched) && app_document_is_unsaved(&app, active_document()) == is_unsaved_at_start);
    if (!is_typed_into_document) CHECK(run("key Option+Command+F\nwait") && app.focus == Focus::FindStrip);
    uint32_t document_index = active_document();
    uint32_t tab_index = app_active_tab(&app);
    AppDocument *entry = &app.documents[document_index];
    uint32_t generation = entry->generation;

    // As the press on the button does when the strip is drawn.
    find_strip_replace_all(&app);
    CHECK(strip()->replace_state == FindStripReplaceState::Searching);
    uint8_t typed[64] = {};
    uint32_t typed_size = 0;
    bool has_quit = false;
    uint32_t waiting_frame_count = 0;
    uint32_t wrong_waiting_frame_count = 0;
    bool is_delivered = interruption == Interruption::None;
    uint32_t held_frame_count = 0;
    uint32_t applying_frame_count = 0;
    for (uint32_t frame = 0; frame < 48 && !has_quit; frame += 1) {
        for (uint32_t wait_count = 0; frame > 0 && strip()->replace_state == FindStripReplaceState::Searching &&
                                      !is_replace_job_finished() && wait_count < 120000;
             wait_count += 1) {
            usleep(1000);
        }
        // Which of the frames named above the next one is: the job may have ended early.
        uint32_t applied_edit_count = strip()->replace_applied_edit_count;
        uint64_t record_count = entry->is_loaded ? entry->document.applied_undo_record_count : 0;
        uint32_t now = INTERRUPTED_POINT_COUNT - 1;
        if (frame == 0) {
            now = 0;
        } else if (strip()->replace_state == FindStripReplaceState::Searching) {
            now = 1;
        } else if (strip()->replace_state == FindStripReplaceState::Applying) {
            bool is_held = strip()->replace_held_frame_count < FIND_STRIP_HELD_FRAME_COUNT;
            now = is_held ? 1 + strip()->replace_held_frame_count : 3 + applied_edit_count / FIND_STRIP_APPLIED_EDIT_LIMIT;
            CHECK(app.is_input_held);
        }
        if (is_delivered && now == INTERRUPTED_POINT_COUNT - 1) break;
        bool is_now = !is_delivered && now >= point;
        if (is_now && (interruption != Interruption::DocumentTextInEveryFrame || now == INTERRUPTED_POINT_COUNT - 1)) {
            is_delivered = true;
        }
        if (!is_now || interruption == Interruption::None) {
            app_run_frame(&app, nullptr, 0);
        } else if (interruption == Interruption::Escape) {
            run_frame_with_event(PlatformEventKind::KeyPress, Key::Escape, 0, {});
        } else if (interruption == Interruption::PatternText || interruption == Interruption::DocumentText) {
            run_frame_with_event(PlatformEventKind::TextInput, Key::None, 0, string_literal("Q"));
        } else if (interruption == Interruption::DocumentTextInEveryFrame) {
            typed[typed_size] = (uint8_t)('0' + typed_size);
            run_frame_with_event(PlatformEventKind::TextInput, Key::None, 0, {typed + typed_size, 1});
            typed_size += 1;
        } else if (interruption == Interruption::Undo) {
            run_frame_with_event(PlatformEventKind::KeyPress, Key::Z, MODIFIER_COMMAND, {});
        } else if (interruption == Interruption::Save) {
            run_frame_with_event(PlatformEventKind::KeyPress, Key::S, MODIFIER_COMMAND, {});
        } else if (is_quit) {
            run_frame_with_event(PlatformEventKind::QuitRequest, Key::None, 0, {});
            has_quit = app.should_quit;
        } else if (is_tab_close_request) {
            CHECK(!tab_close(&app, tab_index));
            app_run_frame(&app, nullptr, 0);
        } else if (is_project_close_request) {
            CHECK(!project_close(&app, app.tabs[tab_index].project_index));
            app_run_frame(&app, nullptr, 0);
        } else if (is_file_change) {
            CHECK(test_file_write(path, other_text));
            platform_test_add_watch_change(app.projects[app.active_project_index].watch_id, {}, false);
            PlatformEvent events[16];
            uint32_t event_count = platform_wait_events(events, 16, 0.0);
            CHECK(event_count > 0);
            run_frame_with(events, event_count);
        } else if (interruption == Interruption::Reload) {
            CHECK(app_document_reload(&app, document_index));
            app_run_frame(&app, nullptr, 0);
        } else if (interruption == Interruption::PathOpen) {
            run_frame_with_event(PlatformEventKind::PathOpen, Key::None, 0, other_path);
        } else if (interruption == Interruption::TabClose) {
            tab_destroy(&app, tab_index);
            app_run_frame(&app, nullptr, 0);
        }
        has_quit = has_quit || app.should_quit;
        if (is_closing && is_delivered && strip()->replace_state != FindStripReplaceState::Idle) {
            // The closing waits: nothing is asked or closed, and the message of the replace all says so.
            String message = status_line_message(&app);
            String start = string_from_c_string(waiting_message_start);
            bool is_said = message.size > start.size && string_equals({message.data, start.size}, start) &&
                           app.status_line.message_kind == MessageKind::Information;
            bool is_kept = !app.question.is_open && !app.should_quit && entry->is_used && app.tabs[tab_index].is_used;
            waiting_frame_count += 1;
            wrong_waiting_frame_count += is_said && is_kept ? 0 : 1;
        }
        bool is_applying = strip()->replace_state == FindStripReplaceState::Applying;
        held_frame_count += is_applying && strip()->replace_applied_edit_count == 0 ? 1 : 0;
        applying_frame_count += entry->is_loaded && entry->document.applied_undo_record_count > record_count ? 1 : 0;
    }
    if (interruption == Interruption::None) {
        CHECK(held_frame_count == FIND_STRIP_HELD_FRAME_COUNT);
        CHECK(applying_frame_count ==
              (INTERRUPTED_MATCH_COUNT + FIND_STRIP_APPLIED_EDIT_LIMIT - 1) / FIND_STRIP_APPLIED_EDIT_LIMIT);
    }
    if (!has_quit) {
        wait_until_idle();
        CHECK(strip()->replace_state == FindStripReplaceState::Idle && !app.is_input_held);
        CHECK(strip()->replace_arena.memory == nullptr && !strip()->has_replace_document_job);
    }
    bool is_gone = !entry->is_used || entry->generation != generation;
    String file_now = is_file_change ? other_text : file_text;
    if (is_closing) {
        // The request met the replace all and waited for it, unless it came in the frame that put
        // the last edits in or behind it.
        CHECK(wrong_waiting_frame_count == 0 && (waiting_frame_count > 0 || point >= INTERRUPTED_POINT_COUNT - 2));
        CHECK(waiting_frame_count == 0 || point < INTERRUPTED_POINT_COUNT - 1);
    }
    if (has_quit) {
        // No request to quit is answered while a replace all is under way, unsaved or not.
        CHECK(!has_quit);
        outcomes->gone_count += 1;
    } else if (interruption == Interruption::TabClose) {
        CHECK(is_gone && !entry->is_used && test_file_equals(path, file_text));
        outcomes->gone_count += 1;
    } else if (is_gone) {
        // Replaced by the file as it is on disk: nothing of the replace all is in it.
        CHECK(interruption == Interruption::Reload || interruption == Interruption::FileChangeWithNothingUnsaved);
        CHECK(entry->is_loaded && string_equals(document_bytes(&entry->document, &files.arena), file_now));
        CHECK(!app_document_is_unsaved(&app, document_index) && test_file_equals(path, file_now));
        outcomes->gone_count += 1;
    } else {
        CHECK(entry->is_loaded);
        String text = document_bytes(&entry->document, &files.arena);
        String expected_replaced = replaced;
        String expected_untouched = untouched;
        if (interruption == Interruption::DocumentText) {
            expected_replaced = concatenated(replaced, "Q");
            expected_untouched = concatenated(untouched, "Q");
        } else if (interruption == Interruption::DocumentTextInEveryFrame) {
            expected_replaced = concatenated(replaced, (const char *)typed);
            expected_untouched = concatenated(untouched, (const char *)typed);
        } else if (interruption == Interruption::Undo) {
            // The undo is never lost: it takes back the replace all, or what was typed before it.
            expected_replaced = untouched;
            expected_untouched = file_text;
        }
        bool is_replaced = string_equals(text, expected_replaced);
        bool is_untouched = string_equals(text, expected_untouched);
        CHECK(is_replaced || is_untouched);
        if (interruption == Interruption::Undo) is_replaced = false;
        outcomes->replaced_count += is_replaced ? 1 : 0;
        outcomes->untouched_count += is_replaced ? 0 : 1;
        // The pattern was selected when the strip opened: the text takes its place, and what the
        // job replaces is the pattern of the press.
        if (interruption == Interruption::PatternText) CHECK(string_equals(pattern_text(), string_literal("Q")));
        // Nothing but a cancelled search, a changed document and a document that went away keeps
        // the matches from being replaced.
        bool is_document_text =
            interruption == Interruption::DocumentText || interruption == Interruption::DocumentTextInEveryFrame;
        bool may_be_untouched =
            ((interruption == Interruption::Escape || is_document_text) && point <= 1) || interruption == Interruption::Undo;
        CHECK(is_replaced || may_be_untouched);

        if (interruption == Interruption::Save) {
            // The save wrote one of the two texts, and the document knows which.
            bool is_file_replaced = test_file_equals(path, replaced);
            CHECK(is_file_replaced || test_file_equals(path, untouched));
            CHECK(app_document_is_unsaved(&app, document_index) == !is_file_replaced);
        } else if (is_closing) {
            // The question came behind the last edit; its answer saves all of them.
            CHECK(is_replaced && app.question.is_open && test_file_equals(path, file_text));
            CHECK(string_find({app.question.text, app.question.text_size},
                              string_literal("interrupted.txt is unsaved. Save it before "), 0) == 0);
            CHECK(run("answer Save\nwait") && test_file_equals(path, replaced));
            CHECK(is_quit ? app.should_quit : !entry->is_used && !app.should_quit);
            CHECK(app.project_count == (is_project_close_request ? 0u : 1u));
        } else {
            CHECK(test_file_equals(path, file_now));
            CHECK(app_document_is_unsaved(&app, document_index) == !string_equals(text, file_text));
        }
        if (is_replaced && !is_closing && interruption != Interruption::PathOpen && interruption != Interruption::Save) {
            // One undo brings every byte back, one redo replaces again.
            uint32_t typed_run_count = expected_replaced.size > replaced.size ? 1 : 0;
            app.focus = Focus::EditorArea;
            for (uint32_t index = 0; index < typed_run_count; index += 1) CHECK(run("key Command+Z\nwait"));
            CHECK(document_is(replaced) && run("key Command+Z\nwait") && document_is(untouched));
            CHECK(app_document_is_unsaved(&app, document_index) == is_unsaved_at_start);
            CHECK(run("key Shift+Command+Z\nwait") && document_is(replaced));
        }
    }
    if (test_failure_count != failure_count) {
        fprintf(stderr, "replace all interrupted by %s in frame %u\n", INTERRUPTION_NAMES[(uint32_t)interruption], point);
    }
    app_end();
    arena_rewind(&files.arena, used_size);
}

static void test_interrupted_in_every_frame() {
    for (uint32_t kind = 0; kind < (uint32_t)Interruption::Count; kind += 1) {
        Outcomes outcomes = {};
        for (uint32_t point = 0; point < INTERRUPTED_POINT_COUNT; point += 1) {
            replace_all_interrupted((Interruption)kind, point, &outcomes);
        }
        printf("  replace all with %s in each of %u frames: %u times every match replaced, %u times none, %u times the "
               "document gone as a whole\n",
               INTERRUPTION_NAMES[kind], INTERRUPTED_POINT_COUNT, outcomes.replaced_count, outcomes.untouched_count,
               outcomes.gone_count);
        CHECK(outcomes.replaced_count + outcomes.untouched_count + outcomes.gone_count == INTERRUPTED_POINT_COUNT);
    }
}

// A replace all ends with a warning while keys wait that were typed during its hold: each of them
// takes a warning away, as every key does, and this one is shown again behind them, until the
// next thing the user does.
static void test_warning_outlives_waiting_keys() {
    uint64_t used_size = files.arena.used_size;
    String path = test_path(&files, "waiting.txt");
    CHECK(test_file_write(path, numbered_lines(INTERRUPTED_MATCH_COUNT, "ab")));
    app_begin(900, 400, 1.0f, &path, 1);
    CHECK(run("key Option+Command+F\ntext ab\nkey Tab\ntext wxyz\nkey Tab\nwait"));
    uint32_t tab_index = app_active_tab(&app);
    find_strip_replace_all(&app);
    for (uint32_t frame = 0; frame < 48 && strip()->replace_applied_edit_count == 0; frame += 1) {
        for (uint32_t wait_count = 0;
             strip()->replace_state == FindStripReplaceState::Searching && !is_replace_job_finished() && wait_count < 120000;
             wait_count += 1) {
            usleep(1000);
        }
        app_run_frame(&app, nullptr, 0);
    }
    CHECK(strip()->replace_state == FindStripReplaceState::Applying && app.is_input_held);
    run_frame_with_event(PlatformEventKind::TextInput, Key::None, 0, string_literal("Q"));
    run_frame_with_event(PlatformEventKind::TextInput, Key::None, 0, string_literal("R"));
    CHECK(strip()->replace_state == FindStripReplaceState::Applying && app.waiting_events.count == 2);
    CHECK(string_equals(pattern_text(), string_literal("ab")));
    tab_destroy(&app, tab_index);
    app_run_frame(&app, nullptr, 0);
    const char *warning = "the document was closed or reloaded while its matches were replaced";
    CHECK(strip()->replace_state == FindStripReplaceState::Idle && message_is(warning));
    CHECK(app.waiting_events.count == 2 && strip()->waiting_problem_size > 0);
    wait_until_idle();
    CHECK(app.waiting_events.count == 0 && string_equals(pattern_text(), string_literal("QR")));
    CHECK(message_is(warning) && app.status_line.message_kind == MessageKind::Warning);
    CHECK(strip()->waiting_problem_size == 0);
    // The key behind them is an answer to it.
    run_frame_with_event(PlatformEventKind::TextInput, Key::None, 0, string_literal("S"));
    wait_until_idle();
    CHECK(message_is("") && string_equals(pattern_text(), string_literal("QRS")));
    CHECK(test_file_equals(path, numbered_lines(INTERRUPTED_MATCH_COUNT, "ab")));
    app_end();
    arena_rewind(&files.arena, used_size);
}

// Every job is taken: a replace all says so and leaves nothing behind, and the next one works.
static void test_without_a_free_job() {
    uint64_t used_size = files.arena.used_size;
    String text = numbered_lines(100, "ab");
    String path = test_path(&files, "jobs.txt");
    CHECK(test_file_write(path, text));
    app_begin(900, 400, 1.0f, &path, 1);
    CHECK(run("key Option+Command+F\ntext ab\nkey Tab\ntext wxyz\nwait"));
    static uint32_t taken_jobs[JOB_LIMIT];
    uint32_t taken_job_count = 0;
    for (uint32_t job_index = job_allocate(&app, 0); job_index != INVALID_INDEX; job_index = job_allocate(&app, 0)) {
        taken_jobs[taken_job_count] = job_index;
        taken_job_count += 1;
    }
    CHECK(taken_job_count == JOB_LIMIT);
    press_key(Key::Return, MODIFIER_OPTION | MODIFIER_COMMAND);
    CHECK(message_is("nothing was replaced: too many jobs are running; try again"));
    CHECK(app.status_line.message_kind == MessageKind::Warning && strip()->replace_state == FindStripReplaceState::Idle);
    CHECK(active_entry()->job_count == 0 && !strip()->has_replace_document_job && document_is(text));
    for (uint32_t index = 0; index < taken_job_count; index += 1) job_discard(&app, taken_jobs[index]);
    press_key(Key::Return, MODIFIER_OPTION | MODIFIER_COMMAND);
    wait_until_idle();
    CHECK(message_is("replaced 100 matches") && document_is(numbered_lines(100, "wxyz")));
    app_end();
    arena_rewind(&files.arena, used_size);
}

// Escape pressed while the status line still says that replace all is searching, in the frame that
// takes the job which has just found its matches: nothing is replaced, as the message promised.
// Returns false when the job ended too early for that frame to be the one.
static bool escape_pressed_in_the_frame_of_the_job(uint64_t padding_line_count) {
    constexpr uint32_t MATCH_COUNT = 1000;
    uint64_t used_size = files.arena.used_size;
    String path = test_path(&files, "escape.txt");
    write_padded_file(path, numbered_lines(MATCH_COUNT, "ab"), padding_line_count);
    app_begin(900, 400, 1.0f, &path, 1);
    CHECK(run("wait\nkey Option+Command+F\ntext ab\nkey Tab\ntext wxyz\nwait"));
    uint64_t state_id = active_entry()->document.state_id;
    press_key(Key::Return, MODIFIER_OPTION | MODIFIER_COMMAND);
    bool is_reached = strip()->replace_state == FindStripReplaceState::Searching;
    if (is_reached) {
        CHECK(message_is("replace all is searching; Escape in the find strip cancels it"));
        for (uint32_t wait_count = 0; !is_replace_job_finished() && wait_count < 120000; wait_count += 1) usleep(1000);
        CHECK(is_replace_job_finished());
        press_key(Key::Escape, 0);
        wait_until_idle();
        CHECK(strip()->is_open && strip()->replace_state == FindStripReplaceState::Idle);
        CHECK(active_entry()->document.state_id == state_id && !app_document_is_unsaved(&app, active_document()));
        CHECK(message_is("replace all was cancelled: nothing was replaced"));
        CHECK(active_entry()->job_count == 0 && app.jobs.started_count == 0);
        // The next replace all is not held back by the cancelled one.
        press_key(Key::Return, MODIFIER_OPTION | MODIFIER_COMMAND);
        wait_until_idle();
        CHECK(active_entry()->document.state_id != state_id && message_is("replaced 1000 matches"));
    }
    app_end();
    arena_rewind(&files.arena, used_size);
    return is_reached;
}

static void test_escape_pressed_in_the_frame_of_the_job() {
    bool is_reached = false;
    for (uint64_t padding_line_count = 1 << 16; !is_reached && padding_line_count <= 1 << 24; padding_line_count *= 4) {
        is_reached = escape_pressed_in_the_frame_of_the_job(padding_line_count);
    }
    CHECK(is_reached);
}

// A quit request or the key that closes the tab arrives while a replace all searches in a document
// with nothing unsaved: the closing waits and the status line says so. Escape in the strip cancels
// the replace all as it always does, and the closing goes on: nothing is unsaved, so the
// application quits, or the tab is closed, without a question and with the file as it was.
// Returns false when the job ended before the Escape.
static bool closing_waits_for_cancelled_search(uint64_t padding_line_count, bool is_quit) {
    uint64_t used_size = files.arena.used_size;
    String path = test_path(&files, "waited for.txt");
    String head = numbered_lines(1000, "ab");
    write_padded_file(path, head, padding_line_count);
    app_begin(900, 400, 1.0f, &path, 1);
    CHECK(run("wait\nkey Option+Command+F\ntext ab\nkey Tab\ntext wxyz\nwait"));
    press_key(Key::Return, MODIFIER_OPTION | MODIFIER_COMMAND);
    if (is_quit) {
        run_frame_with_event(PlatformEventKind::QuitRequest, Key::None, 0, {});
    } else {
        press_key(Key::W, MODIFIER_COMMAND);
    }
    bool is_reached = strip()->replace_state == FindStripReplaceState::Searching && !is_replace_job_finished();
    if (is_reached) {
        CHECK(message_is(is_quit
                             ? "before cx quits: replace all is searching; Escape in the find strip cancels it"
                             : "before its tab is closed: replace all is searching; Escape in the find strip cancels it"));
        CHECK(!app.should_quit && !app.question.is_open && app_active_tab(&app) != INVALID_INDEX);
        CHECK(app.closing.kind == (is_quit ? ClosingKind::Quit : ClosingKind::Tab));
        // Frames that pass while it waits change nothing.
        app_run_frame(&app, nullptr, 0);
        CHECK(!app.should_quit && !app.question.is_open && app_active_tab(&app) != INVALID_INDEX);
        press_key(Key::Escape, 0);
        uint64_t start = time_now_nanoseconds();
        while (app.closing.kind != ClosingKind::None && !app.should_quit &&
               test_seconds_since(start) < TEST_PATIENCE_SECONDS) {
            usleep(200);
            app_run_frame(&app, nullptr, 0);
        }
        CHECK(strip()->replace_state == FindStripReplaceState::Idle && !app.question.is_open);
        CHECK(app.should_quit == is_quit && (app_active_tab(&app) == INVALID_INDEX) == !is_quit);
        CHECK(padded_file_is(path, head, padding_line_count, {}));
    }
    app_end();
    arena_rewind(&files.arena, used_size);
    return is_reached;
}

static void test_closing_waits_for_cancelled_search() {
    for (uint32_t kind = 0; kind < 2; kind += 1) {
        bool is_reached = false;
        for (uint64_t padding_line_count = 1 << 16; !is_reached && padding_line_count <= 1 << 24; padding_line_count *= 4) {
            is_reached = closing_waits_for_cancelled_search(padding_line_count, kind == 0);
        }
        CHECK(is_reached);
    }
}

int main() {
    app_tests_begin();
    if (!find_tests_begin()) return 1;
    test_save_allowed_in_the_frame_of_the_job();
    test_escape_pressed_in_the_frame_of_the_job();
    test_closing_waits_for_cancelled_search();
    // The change of a file is reported by the test itself.
    platform_test_silence_watches(true);
    test_interrupted_in_every_frame();
    test_warning_outlives_waiting_keys();
    test_without_a_free_job();
    test_files_end(&files);
    return test_finish("app_find_strip_replace_all");
}
