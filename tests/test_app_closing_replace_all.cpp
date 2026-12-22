#include <sys/stat.h>
#include <unistd.h>

#include "test_app_find_strip_fixture.h"

// A closing that meets a replace all (app/closing.h): a quit request, a close of the tab and a
// close of its project in any frame of a replace all, alone and together with what else the user
// and the system do meanwhile. The oracle is the rule itself: while the replace all is under way
// nothing is asked and nothing is closed; when it is over the closing goes on, so no request is
// lost and none hangs; and the file holds what the answer says.

constexpr uint32_t MATCH_COUNT = 2 * FIND_STRIP_APPLIED_EDIT_LIMIT + 7;

enum struct Request : uint8_t {
    None,
    Quit,
    TabClose,
    ProjectClose,
};

enum struct Extra : uint8_t {
    None,
    Escape,            // in any frame, before or behind the request
    SameRequestAgain,  // the request a second and a third time
    OtherRequest,      // another closing behind the first
    FileChange,        // the file is written by another program and the change is reported
    PatternText,       // text typed into the find strip
    Count,
};

static uint64_t random_state;

static uint32_t random_below(uint32_t limit) {
    random_state ^= random_state << 13;
    random_state ^= random_state >> 7;
    random_state ^= random_state << 17;
    return (uint32_t)((random_state >> 11) % limit);
}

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

static String concatenated(String text, const char *tail) {
    StringBuilder whole = string_builder_create(text.size + strlen(tail) + 1, &files.arena);
    string_builder_append(&whole, text);
    string_builder_append(&whole, string_from_c_string(tail));
    return string_builder_string(&whole);
}

static bool file_is(String path, String expected) {
    uint64_t used_size = files.arena.used_size;
    String bytes = test_file_bytes(&files, path);
    bool is_equal = bytes.data != nullptr && string_equals(bytes, expected);
    arena_rewind(&files.arena, used_size);
    return is_equal;
}

static bool is_replace_job_running() {
    if (strip()->replace_state != FindStripReplaceState::Searching) return false;
    JobQueue *queue = &app.jobs.queue;
    pthread_mutex_lock(&queue->mutex);
    bool is_finished = queue->states[strip()->replace_job_index] == JobState::Finished;
    pthread_mutex_unlock(&queue->mutex);
    return !is_finished;
}

static void run_frame_with_event(PlatformEventKind kind, Key key, uint8_t modifiers, String text) {
    PlatformEvent event = {};
    event.kind = kind;
    event.key = key;
    event.modifiers = modifiers;
    event.text = text;
    CHECK(app_event_capacity(&app) > 0);
    app_run_frame(&app, &event, 1);
}

enum struct Delivery : uint8_t {
    Nothing,   // what was to be closed is gone
    Waiting,   // a closing runs
    Closed,    // closed at once
};

// Asks for the closing as the user does: the system's quit request, the close button of the tab,
// the close button of the project.
static Delivery deliver(Request request, uint32_t tab_index, uint32_t project_index) {
    if (request == Request::Quit) {
        run_frame_with_event(PlatformEventKind::QuitRequest, Key::None, 0, {});
        return app.should_quit ? Delivery::Closed : Delivery::Waiting;
    }
    Delivery delivery = Delivery::Nothing;
    if (request == Request::TabClose && app.tabs[tab_index].is_used) {
        delivery = tab_close(&app, tab_index) ? Delivery::Closed : Delivery::Waiting;
    } else if (request == Request::ProjectClose && app.projects[project_index].is_used) {
        delivery = project_close(&app, project_index) ? Delivery::Closed : Delivery::Waiting;
    }
    app_run_frame(&app, nullptr, 0);
    return delivery;
}

// What the status line draws of its message in a window of 700 points when every item that can
// make room does: STATUS_MESSAGE_WIDTH_SHARE of the row is what a message is sure of.
static String message_in_sight() {
    String message = status_line_message(&app);
    float room = 700.0f * STATUS_MESSAGE_WIDTH_SHARE - 2.0f * app.ui.metrics.padding_x;
    uint64_t cell_count = (uint64_t)(room / app.ui.metrics.cell_width);
    return {message.data, minimum(message.size, cell_count)};
}

// The message says what the closing does, where a narrow window still shows it.
static bool message_tells(const char *waiting_text) {
    String told = string_from_c_string(waiting_text);
    String shown = message_in_sight();
    for (uint64_t offset = 0; offset + told.size <= shown.size; offset += 1) {
        if (string_equals({shown.data + offset, told.size}, told)) return true;
    }
    return false;
}

static const char *waiting_text(ClosingKind kind) {
    return kind == ClosingKind::Quit ? "cx quits"
                                     : (kind == ClosingKind::Project ? "its project is closed" : "its tab is closed");
}

struct Trial {
    Request request;
    uint32_t request_frame;
    Extra extra;
    uint32_t extra_frame;
    Request other_request;
    bool is_unsaved;           // the document has a change of the user before the replace all
    bool has_other_unsaved;    // another tab of the project shows an unsaved document
    bool has_match;
    bool is_refused;           // the document has no room for the new text
    uint32_t answer;           // to every question of the closing: 0 save, 1 discard, 2 cancel
};

// How many trials had a closing that waited for the replace all, and how many of those were then
// carried out.
static uint32_t waiting_trial_count;
static uint32_t carried_out_trial_count;

static void run_trial(const Trial *trial, uint64_t seed) {
    uint64_t used_size = files.arena.used_size;
    uint64_t failure_count = test_failure_count;
    const char *typed = trial->is_unsaved ? "x" : "";
    String file_text = numbered_lines(MATCH_COUNT, trial->has_match ? "ab" : "cd");
    String untouched = concatenated(file_text, typed);
    String replaced = concatenated(numbered_lines(MATCH_COUNT, trial->has_match ? "wxyz" : "cd"), typed);
    String other_file_text = numbered_lines(20, "other");
    String changed_file_text = numbered_lines(30, "ab of another program");
    String paths[2] = {test_path(&files, "other.txt"), test_path(&files, "replaced.txt")};
    CHECK(test_file_write(paths[0], other_file_text) && test_file_write(paths[1], file_text));
    app_begin(900, 400, 1.0f, paths, 2);
    CHECK(active_file_is("replaced.txt") && app.project_count == 1);
    if (trial->has_other_unsaved) CHECK(run("key Control+Tab\nwait\ntext o\nkey Control+Tab\nwait"));
    CHECK(active_file_is("replaced.txt"));
    CHECK(run("key Option+Command+F\ntext ab\nkey Tab\ntext wxyz\nkey Escape\nkey Command+Down\nwait"));
    if (trial->is_unsaved) CHECK(run("text x\nwait"));
    uint32_t tab_index = app_active_tab(&app);
    uint32_t document_index = active_document();
    uint32_t project_index = app.active_project_index;
    AppDocument *entry = &app.documents[document_index];
    CHECK(document_is(untouched) && app_document_is_unsaved(&app, document_index) == trial->is_unsaved);
    if (trial->is_refused) {
        // The size of the added store is staged, as the tests of the document do it: nothing reads the gap.
        Document *document = &entry->document;
        uint64_t staged_size = DOCUMENT_ADDED_SIZE_LIMIT - 10;
        uint64_t block_count = staged_size / NEWLINE_BLOCK_SIZE + 1;
        CHECK(array_append(&document->added.newlines_before_block,
                           block_count - document->added.newlines_before_block.count) != nullptr);
        document->added.size = staged_size;
    }
    CHECK(run("key Option+Command+F\nwait") && app.focus == Focus::FindStrip);

    // The closing that runs, and what was closed at once because nothing stood in its way.
    Request final_request = Request::None;
    bool is_tab_closed = false;
    bool is_project_closed = false;
    bool has_file_changed = false;
    bool was_escape_in_time = false;
    uint32_t wrong_waiting_frame_count = 0;
    uint32_t waiting_frame_count = 0;
    uint32_t last_event_frame = maximum(trial->request_frame, trial->extra == Extra::None ? 0 : trial->extra_frame + 1);
    uint32_t frame = 0;
    for (; frame < 2000; frame += 1) {
        bool was_searching = strip()->replace_state == FindStripReplaceState::Searching;
        Request request = Request::None;
        if (frame == 0) {
            // A job that finds no match may have ended before this frame took the finished jobs.
            run_frame_with_event(PlatformEventKind::KeyPress, Key::Return, MODIFIER_OPTION | MODIFIER_COMMAND, {});
            CHECK(strip()->replace_state != FindStripReplaceState::Idle || !trial->has_match || trial->is_refused);
        } else if (frame == 1 + trial->request_frame) {
            request = trial->request;
        } else if (trial->extra != Extra::None && frame >= 1 + trial->extra_frame && frame <= 2 + trial->extra_frame) {
            bool is_first = frame == 1 + trial->extra_frame;
            if (trial->extra == Extra::Escape && is_first) {
                was_escape_in_time = was_searching && app.focus == Focus::FindStrip && app.waiting_events.count == 0;
                // Escape is "cancel" for the question that a closing asks once the replace all is over.
                if (app.question.is_open) final_request = Request::None;
                run_frame_with_event(PlatformEventKind::KeyPress, Key::Escape, 0, {});
            } else if (trial->extra == Extra::SameRequestAgain) {
                request = trial->request;
            } else if (trial->extra == Extra::OtherRequest && is_first) {
                request = trial->other_request;
            } else if (trial->extra == Extra::FileChange && is_first) {
                CHECK(test_file_write(paths[1], changed_file_text));
                app_report_change(paths[1]);
                app_run_platform_frame(0.0);
                has_file_changed = true;
            } else if (trial->extra == Extra::PatternText && is_first) {
                run_frame_with_event(PlatformEventKind::TextInput, Key::None, 0, string_literal("Q"));
            } else {
                app_run_frame(&app, nullptr, 0);
            }
        } else {
            app_run_frame(&app, nullptr, 0);
        }
        if (request != Request::None) {
            bool was_under_way = strip()->replace_state != FindStripReplaceState::Idle;
            Delivery delivery = deliver(request, tab_index, project_index);
            // Nothing is closed at once while the replace all is under way. A closing that went
            // through met one that the same frame saw end by itself, which one with matches to
            // replace does not do.
            bool ends_without_edits = !trial->has_match || trial->is_refused || was_escape_in_time || has_file_changed;
            CHECK(delivery != Delivery::Closed || strip()->replace_state == FindStripReplaceState::Idle);
            CHECK(delivery != Delivery::Closed || !was_under_way || ends_without_edits);
            // A quit request that runs is not replaced; a tab or a project takes the place of the other.
            if (delivery == Delivery::Waiting && final_request != Request::Quit) final_request = request;
            if (delivery == Delivery::Closed && request == Request::Quit) final_request = request;
            is_tab_closed = is_tab_closed || (delivery == Delivery::Closed && request == Request::TabClose);
            is_project_closed = is_project_closed || (delivery == Delivery::Closed && request == Request::ProjectClose);
        }
        bool is_under_way = strip()->replace_state != FindStripReplaceState::Idle;
        // A closing that waited is carried out when the replace all has ended. One that has
        // nothing to ask is over then, before a request of a later frame comes.
        if (final_request != Request::None && app.closing.kind == ClosingKind::None && !app.should_quit) {
            is_tab_closed = is_tab_closed || final_request == Request::TabClose;
            is_project_closed = is_project_closed || final_request == Request::ProjectClose;
            final_request = Request::None;
        }
        if (is_under_way && final_request != Request::None) {
            // The closing waits: nothing is asked, nothing is closed, and the status line says what
            // happens then, unless it shows a warning that came meanwhile.
            bool is_kept = !app.question.is_open && !app.should_quit && entry->is_used && app.tabs[tab_index].is_used &&
                           app.projects[project_index].is_used && app.closing.kind != ClosingKind::None;
            bool is_said =
                app.status_line.message_kind != MessageKind::Information || message_tells(waiting_text(app.closing.kind));
            waiting_frame_count += 1;
            wrong_waiting_frame_count += is_kept && is_said ? 0 : 1;
            if (!(is_kept && is_said)) {
                String message = status_line_message(&app);
                fprintf(stderr, "frame %u: kept %d, the status line says: %.*s\n", frame, is_kept, (int)message.size,
                        (const char *)message.data);
            }
        }
        if (app.should_quit || (!is_under_way && frame > last_event_frame + 2)) break;
        if (is_replace_job_running()) usleep(200);
    }
    CHECK(frame < 2000 && wrong_waiting_frame_count == 0);
    if (!app.should_quit) app_run_until_idle(&app);
    CHECK(strip()->replace_state == FindStripReplaceState::Idle);

    // What the replace all left: every match replaced, or the text as it was.
    bool is_gone = !entry->is_used;
    bool is_reloaded = false;
    bool is_replaced = false;
    String text = {};
    if (!is_gone && entry->is_loaded) {
        text = document_bytes(&entry->document, &files.arena);
        is_reloaded = has_file_changed && string_equals(text, changed_file_text);
        is_replaced = string_equals(text, replaced);
        CHECK(is_replaced || is_reloaded || string_equals(text, untouched));
        bool may_be_untouched = !trial->has_match || trial->is_refused || was_escape_in_time || has_file_changed;
        CHECK(is_replaced || may_be_untouched);
    }

    // The questions of the closing, one for every unsaved document it would close.
    bool is_document_unsaved = !is_gone && app_document_is_unsaved(&app, document_index);
    uint32_t expected_question_count = 0;
    if (final_request != Request::None && !app.should_quit) {
        expected_question_count += is_document_unsaved ? 1 : 0;
        expected_question_count += trial->has_other_unsaved && final_request != Request::TabClose ? 1 : 0;
    }
    uint32_t question_count = 0;
    const char *answers[3] = {"answer Save\nwait", "answer Discard\nwait", "answer Cancel\nwait"};
    while (app.question.is_open && !app.should_quit && question_count < 8) {
        CHECK(question_open_topic(&app, QuestionOwner::Core) == (uint32_t)DocumentQuestion::CloseUnsaved);
        question_count += 1;
        CHECK(run(answers[trial->answer]));
        if (trial->answer == 2) break;
    }
    bool is_cancelled = trial->answer == 2 && question_count > 0;
    CHECK(is_cancelled ? question_count == 1 : question_count == expected_question_count);
    // No request is lost, and none is carried out against the answer.
    CHECK(app.closing.kind == ClosingKind::None || app.should_quit);
    bool is_quit_expected = final_request == Request::Quit && !is_cancelled;
    is_project_closed = is_project_closed || (final_request == Request::ProjectClose && !is_cancelled);
    is_tab_closed = is_tab_closed || (final_request == Request::TabClose && !is_cancelled);
    CHECK(app.should_quit == is_quit_expected);
    if (!is_quit_expected) {
        CHECK(app.project_count == (is_project_closed ? 0u : 1u));
        CHECK(entry->is_used == (!is_project_closed && !is_tab_closed));
    }
    // The file holds what the document held when "save" was the answer, and is as it was otherwise.
    bool is_saved = final_request != Request::None && trial->answer == 0 && is_document_unsaved;
    String file_now = has_file_changed ? changed_file_text : file_text;
    CHECK(file_is(paths[1], is_saved ? text : file_now));
    bool is_other_saved =
        expected_question_count > (is_document_unsaved ? 1u : 0u) && trial->answer == 0 && final_request != Request::None;
    CHECK(file_is(paths[0],
                  is_other_saved ? concatenated(string_literal("o"), (const char *)other_file_text.data) : other_file_text));
    waiting_trial_count += waiting_frame_count > 0 ? 1 : 0;
    carried_out_trial_count += waiting_frame_count > 0 && (app.should_quit || !entry->is_used) ? 1 : 0;
    if (test_failure_count != failure_count) {
        fprintf(stderr,
                "seed %llu: request %u in frame %u, extra %u in frame %u, other request %u, unsaved %d, other unsaved %d, "
                "match %d, refused %d, answer %u; %u waiting frames, final request %u, %u questions of %u, tab closed %d, "
                "project closed %d\n",
                (unsigned long long)seed, (uint32_t)trial->request, trial->request_frame, (uint32_t)trial->extra,
                trial->extra_frame, (uint32_t)trial->other_request, trial->is_unsaved, trial->has_other_unsaved,
                trial->has_match, trial->is_refused, trial->answer, waiting_frame_count, (uint32_t)final_request,
                question_count, expected_question_count, is_tab_closed, is_project_closed);
    }
    app_end();
    arena_rewind(&files.arena, used_size);
}

static void test_random_trials() {
    uint32_t trial_count = memory_is_guarded() ? 60 : 240;
    for (uint64_t seed = 1; seed <= trial_count; seed += 1) {
        random_state = seed * 0x9E3779B97F4A7C15ull + 7;
        Trial trial = {};
        trial.request = (Request)(1 + random_below(3));
        trial.request_frame = random_below(9);
        trial.extra = (Extra)random_below((uint32_t)Extra::Count);
        trial.extra_frame = random_below(10);
        trial.other_request = (Request)(1 + random_below(3));
        trial.is_unsaved = random_below(2) == 0;
        trial.has_other_unsaved = random_below(3) == 0;
        trial.has_match = random_below(6) != 0;
        trial.is_refused = random_below(8) == 0;
        trial.answer = random_below(3);
        // A save of a file that another program wrote asks further questions, which are not this test's.
        if (trial.extra == Extra::FileChange && trial.answer == 0) trial.answer = 1;
        run_trial(&trial, seed);
    }
    CHECK(waiting_trial_count > trial_count / 4 && carried_out_trial_count > trial_count / 8);
}

// Opens the file with the pattern "ab" and the replacement "wxyz" in the find strip, which has
// the keyboard focus; with `is_unsaved` the document has a change of the user.
static void begin_with_strip(String path, bool is_unsaved) {
    app_begin(900, 400, 1.0f, &path, 1);
    CHECK(run("key Option+Command+F\ntext ab\nkey Tab\ntext wxyz\nkey Escape\nkey Command+Down\nwait"));
    if (is_unsaved) CHECK(run("text x\nwait"));
    CHECK(run("key Option+Command+F\nwait") && app.focus == Focus::FindStrip);
    CHECK(app_document_is_unsaved(&app, active_document()) == is_unsaved);
}

// With no free job the replace all is refused at once and says so: there is nothing to wait for,
// and a quit request quits, or asks about what is unsaved, as any other.
static void test_no_free_job() {
    String file_text = numbered_lines(MATCH_COUNT, "ab");
    String path = test_path(&files, "no job.txt");
    for (uint32_t round = 0; round < 2; round += 1) {
        bool is_unsaved = round == 1;
        CHECK(test_file_write(path, file_text));
        begin_with_strip(path, is_unsaved);
        static uint32_t job_indices[JOB_LIMIT];
        uint32_t job_count = 0;
        for (uint32_t index = 0; index < JOB_LIMIT; index += 1) {
            uint32_t job_index = job_allocate(&app, (uint8_t)JobKind::DocumentDispose);
            if (job_index == INVALID_INDEX) break;
            job_indices[job_count] = job_index;
            job_count += 1;
        }
        CHECK(job_count > 0 && job_allocate(&app, (uint8_t)JobKind::DocumentDispose) == INVALID_INDEX);
        run_frame_with_event(PlatformEventKind::KeyPress, Key::Return, MODIFIER_OPTION | MODIFIER_COMMAND, {});
        CHECK(strip()->replace_state == FindStripReplaceState::Idle &&
              find_strip_replace_all_document(&app) == INVALID_INDEX);
        CHECK(message_is("nothing was replaced: too many jobs are running; try again"));
        run_frame_with_event(PlatformEventKind::QuitRequest, Key::None, 0, {});
        CHECK(app.should_quit == !is_unsaved && app.question.is_open == is_unsaved &&
              !app.closing.is_waiting_for_replace_all);
        for (uint32_t index = 0; index < job_count; index += 1) job_discard(&app, job_indices[index]);
        if (is_unsaved) CHECK(run("answer Discard\nwait") && app.should_quit);
        app_end();
        CHECK(file_is(path, file_text));
    }
}

// The reverse: a replace all asked for while the question of a closing is open does not begin,
// by the key or by the button, and the question stays. Asked for while the closing waits for the
// save that the answer started, it begins, the closing waits for it too and then asks about the
// document again, which the replace all left unsaved.
static void test_replace_all_during_a_closing() {
    String file_text = numbered_lines(MATCH_COUNT, "ab");
    String saved_text = concatenated(file_text, "x");
    String replaced_text = concatenated(numbered_lines(MATCH_COUNT, "wxyz"), "x");
    String path = test_path(&files, "question.txt");
    CHECK(test_file_write(path, file_text));
    begin_with_strip(path, true);
    uint32_t document_index = active_document();
    run_frame_with_event(PlatformEventKind::QuitRequest, Key::None, 0, {});
    CHECK(app.question.is_open && !app.should_quit && app.closing.kind == ClosingKind::Quit);
    run_frame_with_event(PlatformEventKind::KeyPress, Key::Return, MODIFIER_OPTION | MODIFIER_COMMAND, {});
    CHECK(strip()->replace_state == FindStripReplaceState::Idle && app.question.is_open);
    float x = 0.0f;
    float y = 0.0f;
    app.is_draw_needed = true;
    app_run_frame(&app, nullptr, 0);
    if (item_center(ui_id(string_literal("find replace all"), 0), &x, &y)) {
        send(PlatformEventKind::PointerMove, x, y, PointerButton::Left);
        send(PlatformEventKind::PointerPress, x, y, PointerButton::Left);
        send(PlatformEventKind::PointerRelease, x, y, PointerButton::Left);
    }
    app_run_until_idle(&app);
    CHECK(strip()->replace_state == FindStripReplaceState::Idle && app.question.is_open && !app.should_quit);
    CHECK(document_is(saved_text) && file_is(path, file_text));

    // "Save" starts the save; the replace all begins before the frame that takes its job.
    PlatformEvent events[16];
    CHECK(run("answer Save"));
    CHECK(!app.question.is_open && app.closing.kind == ClosingKind::Quit && !app.should_quit);
    find_strip_replace_all(&app);
    CHECK(strip()->replace_state == FindStripReplaceState::Searching);
    uint32_t early_frame_count = 0;
    uint64_t start = time_now_nanoseconds();
    while (strip()->replace_state != FindStripReplaceState::Idle && test_seconds_since(start) < TEST_PATIENCE_SECONDS) {
        uint32_t event_count = platform_wait_events(events, 16, 0.0);
        app_run_frame(&app, events, event_count);
        early_frame_count += app.should_quit || app.question.is_open ? 1 : 0;
        if (is_replace_job_running()) usleep(200);
    }
    app_run_until_idle(&app);
    // The save wrote the text as it was when it began; the replace all came behind it.
    CHECK(early_frame_count == 0 && document_is(replaced_text) && file_is(path, saved_text));
    CHECK(app_document_is_unsaved(&app, document_index) && app.question.is_open && !app.should_quit);
    CHECK(run("answer Save\nwait") && app.should_quit && file_is(path, replaced_text));
    app_end();
}

// A document that two projects show stays when one of its tabs or projects is closed, so those
// go at once, at any moment of a replace all, which goes on in the document: at its end every
// match is replaced.
static void test_document_of_two_projects() {
    String file_text = numbered_lines(MATCH_COUNT, "ab");
    String replaced_text = numbered_lines(MATCH_COUNT, "wxyz");
    String directory = test_path(&files, "inner");
    mkdir(test_c_string(directory), 0755);
    String path = test_path(&files, "inner/shared.txt");
    String resolved_directory = {};
    String resolved_path = {};
    uint32_t frame_limit = FIND_STRIP_HELD_FRAME_COUNT + 6;
    for (uint32_t trial = 0; trial < 2 * frame_limit; trial += memory_is_guarded() ? 3 : 1) {
        bool is_project = trial % 2 == 1;
        uint32_t request_frame = trial / 2;
        CHECK(test_file_write(path, file_text));
        app_begin(900, 400, 1.0f, &path, 1);
        uint32_t document_index = active_document();
        CHECK(file_path_resolve(files.directory, &files.arena, &resolved_directory) == FileResult::Ok);
        CHECK(file_path_resolve(path, &files.arena, &resolved_path) == FileResult::Ok);
        uint32_t outer_project = project_add(&app, resolved_directory);
        CHECK(outer_project != INVALID_INDEX && app.project_count == 2);
        project_select(&app, outer_project);
        uint32_t tab_index = tab_open(&app, outer_project, resolved_path);
        CHECK(tab_index != INVALID_INDEX && app.documents[document_index].tab_count == 2);
        CHECK(run("wait\nkey Option+Command+F\ntext ab\nkey Tab\ntext wxyz\nwait"));
        CHECK(app_active_tab(&app) == tab_index && active_document() == document_index);
        run_frame_with_event(PlatformEventKind::KeyPress, Key::Return, MODIFIER_OPTION | MODIFIER_COMMAND, {});
        // The job may have ended before this frame took the finished jobs.
        CHECK(strip()->replace_state != FindStripReplaceState::Idle);
        bool was_under_way = false;
        for (uint32_t frame = 0; frame < 2000 && strip()->replace_state != FindStripReplaceState::Idle; frame += 1) {
            if (frame == request_frame) {
                was_under_way = true;
                CHECK(is_project ? project_close(&app, outer_project) : tab_close(&app, tab_index));
                CHECK(app.closing.kind == ClosingKind::None && app.documents[document_index].tab_count == 1);
            }
            app_run_frame(&app, nullptr, 0);
            if (is_replace_job_running()) usleep(200);
        }
        app_run_until_idle(&app);
        CHECK(strip()->replace_state == FindStripReplaceState::Idle && !app.question.is_open && !app.should_quit);
        AppDocument *entry = &app.documents[document_index];
        CHECK(entry->is_used && entry->is_loaded && app.project_count == (is_project && was_under_way ? 1u : 2u));
        uint64_t used_size = files.arena.used_size;
        String text = document_bytes(&entry->document, &files.arena);
        CHECK(string_equals(text, replaced_text));
        if (!string_equals(text, replaced_text)) {
            String message = status_line_message(&app);
            fprintf(stderr, "%s closed in frame %u: the document %s, the status line says: %.*s\n",
                    is_project ? "project" : "tab", request_frame,
                    string_equals(text, file_text) ? "is as it was" : "is replaced in part", (int)message.size,
                    (const char *)message.data);
        }
        arena_rewind(&files.arena, used_size);
        app_end();
    }
}

// A document without a file: the quit waits for the replace all, then asks, and "save" asks for a
// name before cx quits.
static void test_untitled_document() {
    constexpr uint32_t LINE_COUNT = FIND_STRIP_APPLIED_EDIT_LIMIT + 7;
    String text = numbered_lines(LINE_COUNT, "ab");
    String replaced_text = numbered_lines(LINE_COUNT, "wxyz");
    String saved_path = test_path(&files, "named at last.txt");
    for (uint32_t answer = 0; answer < 2; answer += 1) {
        app_begin(900, 400, 1.0f, &files.directory, 1);
        CHECK(run("key Command+N\nwait"));
        type_text(text);
        CHECK(run("wait\nkey Option+Command+F\ntext ab\nkey Tab\ntext wxyz\nwait") && document_is(text));
        run_frame_with_event(PlatformEventKind::KeyPress, Key::Return, MODIFIER_OPTION | MODIFIER_COMMAND, {});
        CHECK(strip()->replace_state != FindStripReplaceState::Idle);
        run_frame_with_event(PlatformEventKind::QuitRequest, Key::None, 0, {});
        CHECK(!app.should_quit && !app.question.is_open && app.closing.is_waiting_for_replace_all);
        CHECK(message_tells("cx quits"));
        for (uint32_t frame = 0; frame < 2000 && strip()->replace_state != FindStripReplaceState::Idle; frame += 1) {
            app_run_frame(&app, nullptr, 0);
            CHECK(!app.should_quit && !app.question.is_open);
            if (is_replace_job_running()) usleep(200);
        }
        app_run_until_idle(&app);
        CHECK(document_is(replaced_text) && !app.should_quit);
        CHECK(question_open_topic(&app, QuestionOwner::Core) == (uint32_t)DocumentQuestion::CloseUnsaved);
        if (answer == 0) {
            StringBuilder script = string_builder_create(saved_path.size + 64, &files.arena);
            string_builder_append(&script, string_literal("choose "));
            string_builder_append(&script, saved_path);
            string_builder_append(&script, string_literal("\nanswer Save\nwait"));
            string_builder_append_byte(&script, 0);
            CHECK(run((const char *)script.data));
            CHECK(app.should_quit && file_is(saved_path, replaced_text));
        } else {
            CHECK(run("answer Discard\nwait") && app.should_quit);
        }
        app_end();
    }
}

int main() {
    app_tests_begin();
    if (!find_tests_begin()) return 1;
    test_random_trials();
    test_no_free_job();
    test_replace_all_during_a_closing();
    test_document_of_two_projects();
    test_untitled_document();
    test_files_end(&files);
    return test_finish("app_closing_replace_all");
}
