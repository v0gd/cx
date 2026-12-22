#include "test_app_project_git_fixture.h"

// Shift+Command+W closes the active project exactly as a press on the x of its button does: from
// every state the two leave the same projects, tabs, question and focus behind, with each answer
// to the question about unsaved documents. The key under a popup, at the limit of projects, and
// while the application still restores a session or runs the jobs of the project.

constexpr uint32_t PLAIN_PROJECT_COUNT = APP_PROJECT_LIMIT - 1;

static String repository_directory;
static String plain_directories[PLAIN_PROJECT_COUNT];

static bool document_text_is(String path, const char *expected) {
    uint64_t used_size = files.arena.used_size;
    String bytes = {};
    test_file_read(path, &files.arena, &bytes);
    bool is_equal = bytes.data != nullptr && string_equals(bytes, string_from_c_string(expected));
    arena_rewind(&files.arena, used_size);
    return is_equal;
}

// Two plain projects and behind them the project of the repository, active, with two tabs.
static void begin_state() {
    write_file(repository_directory, "main.cpp", "int main() {\n    return 0;\n}\n");
    write_file(repository_directory, "other.txt", "other\n");
    unlink(test_c_string(path_in(repository_directory, "untitled.txt")));
    String paths[5] = {plain_directories[0], plain_directories[1], repository_directory,
                       path_in(repository_directory, "other.txt"), path_in(repository_directory, "main.cpp")};
    app_begin(1400, 800, 1.0f, paths, 5);
    CHECK(app.project_count == 3 && app.active_project_index == project_of(repository_directory));
    CHECK(active_file_is("main.cpp") && app.focus == Focus::EditorArea);
}

enum struct CloseBy : uint8_t {
    Key,
    Press,   // the middle button on the button of the project, which is what the x is (strip_button.h)
};

static void close_active_project(CloseBy close_by) {
    if (close_by == CloseBy::Key) {
        CHECK(run("key Shift+Command+W\nwait"));
    } else {
        press_item(ui_id(string_literal("project"), app.active_project_index), PointerButton::Middle);
    }
}

// What a close leaves behind, as far as the user can tell.
struct Outcome {
    uint32_t project_count;
    uint32_t active_project_position;
    uint32_t active_tab_count;
    uint32_t document_count;
    bool is_question_open;
    uint32_t question_topic;
    ClosingKind closing_kind;
    Focus focus;
    bool is_quick_open_open;
    bool is_find_strip_open;
    uint64_t message_hash;
};

static Outcome outcome_take() {
    Outcome outcome = {};
    app.is_draw_needed = true;
    app_run_until_idle(&app);
    outcome.project_count = app.project_count;
    outcome.active_project_position = INVALID_INDEX;
    for (uint32_t position = 0; position < app.project_count; position += 1) {
        if (app.project_order[position] == app.active_project_index) outcome.active_project_position = position;
    }
    if (app.active_project_index != INVALID_INDEX)
        outcome.active_tab_count = app.projects[app.active_project_index].tab_count;
    outcome.document_count = used_document_count();
    outcome.is_question_open = app.question.is_open;
    outcome.question_topic = app.question.is_open ? app.question.topic : 0;
    outcome.closing_kind = app.closing.kind;
    outcome.focus = app.focus;
    outcome.is_quick_open_open = app.quick_open.is_open;
    outcome.is_find_strip_open = app.find_strip.is_open;
    outcome.message_hash = line_hash({app.status_line.message, app.status_line.message_size});
    return outcome;
}

static bool outcomes_are_equal(const Outcome *by_key, const Outcome *by_press, const char *scenario, const char *moment) {
    bool is_equal =
        by_key->project_count == by_press->project_count &&
        by_key->active_project_position == by_press->active_project_position &&
        by_key->active_tab_count == by_press->active_tab_count && by_key->document_count == by_press->document_count &&
        by_key->is_question_open == by_press->is_question_open && by_key->question_topic == by_press->question_topic &&
        by_key->closing_kind == by_press->closing_kind && by_key->focus == by_press->focus &&
        by_key->is_quick_open_open == by_press->is_quick_open_open &&
        by_key->is_find_strip_open == by_press->is_find_strip_open && by_key->message_hash == by_press->message_hash;
    if (!is_equal) {
        fprintf(stderr,
                "%s, %s: the key leaves %u projects (active %u, %u tabs), %u documents, question %d, closing %u, "
                "focus %u; the press %u projects (active %u, %u tabs), %u documents, question %d, closing %u, focus %u\n",
                scenario, moment, by_key->project_count, by_key->active_project_position, by_key->active_tab_count,
                by_key->document_count, by_key->is_question_open, (uint32_t)by_key->closing_kind, (uint32_t)by_key->focus,
                by_press->project_count, by_press->active_project_position, by_press->active_tab_count,
                by_press->document_count, by_press->is_question_open, (uint32_t)by_press->closing_kind,
                (uint32_t)by_press->focus);
    }
    return is_equal;
}

struct Scenario {
    const char *name;
    const char *steps;    // from begin_state to the state in which the project is closed
    const char *answer;   // to the question the close asks; null when it asks none
    uint32_t project_count_after;
};

static const Scenario SCENARIOS[] = {
    {"nothing unsaved", "wait", nullptr, 2},
    {"another project is active", "key Command+1\nwait", nullptr, 2},
    {"the focus in the find strip", "key Command+F\ntext main\nwait", nullptr, 2},
    {"the focus in the side panel", "key Shift+Command+E\nwait", nullptr, 2},
    {"unsaved, saved on request", "text unsaved \nwait", "Save", 2},
    {"unsaved, discarded", "text unsaved \nwait", "Discard", 2},
    {"unsaved, cancelled", "text unsaved \nwait", "Cancel", 3},
    {"unsaved in the tab that is not active", "text unsaved \nkey Control+Tab\nwait", "Discard", 2},
    {"two unsaved documents, both saved", "text unsaved \nkey Control+Tab\ntext also \nwait", "Save", 2},
    {"a document without a file, discarded", "key Command+N\ntext new text\nwait", "Discard", 2},
};

static void test_key_does_what_the_press_does() {
    for (uint32_t index = 0; index < sizeof(SCENARIOS) / sizeof(SCENARIOS[0]); index += 1) {
        const Scenario *scenario = &SCENARIOS[index];
        Outcome asked[2] = {};
        Outcome closed[2] = {};
        for (uint32_t close_by = 0; close_by < 2; close_by += 1) {
            begin_state();
            CHECK(run(scenario->steps));
            close_active_project((CloseBy)close_by);
            asked[close_by] = outcome_take();
            CHECK(asked[close_by].is_question_open == (scenario->answer != nullptr));
            // A question per unsaved document: each gets the same answer.
            for (uint32_t round = 0; round < 4 && app.question.is_open; round += 1) {
                char step[64];
                snprintf(step, sizeof(step), "answer %s\nwait", scenario->answer);
                CHECK(run(step));
            }
            closed[close_by] = outcome_take();
            CHECK(closed[close_by].project_count == scenario->project_count_after && !closed[close_by].is_question_open &&
                  closed[close_by].closing_kind == ClosingKind::None);
            bool is_saved = scenario->answer != nullptr && strcmp(scenario->answer, "Save") == 0;
            if (strstr(scenario->steps, "unsaved ") != nullptr) {
                CHECK(document_text_is(path_in(repository_directory, "main.cpp"),
                                       is_saved ? "unsaved int main() {\n    return 0;\n}\n"
                                                : "int main() {\n    return 0;\n}\n"));
            }
            if (strstr(scenario->steps, "also ") != nullptr) {
                CHECK(document_text_is(path_in(repository_directory, "other.txt"), is_saved ? "also other\n" : "other\n"));
            }
            app_end();
        }
        CHECK(outcomes_are_equal(&asked[0], &asked[1], scenario->name, "right after"));
        CHECK(outcomes_are_equal(&closed[0], &closed[1], scenario->name, "after the answers"));
    }
    end_test("key does what the press does");
}

// A popup has the keyboard: the key is its own until it is closed, and the project stays. Without
// the popup the same key closes the project, and nothing of the popup is left.
static void test_key_under_a_popup() {
    const char *popup_keys[] = {"key Command+P\ntext mai\nwait", "key Shift+Command+B\nwait", "key Control+G\nwait"};
    Focus popup_focus[] = {Focus::QuickOpen, Focus::BasePicker, Focus::FindStrip};
    for (uint32_t index = 0; index < 3; index += 1) {
        begin_state();
        CHECK(run(popup_keys[index]) && app.focus == popup_focus[index]);
        CHECK(run("key Shift+Command+W\nwait"));
        // Whatever the popup made of the key, the project and its popup go together.
        bool is_popup_open = app.focus == popup_focus[index];
        CHECK(is_popup_open ? app.project_count == 3 && app.active_project_index == project_of(repository_directory)
                            : app.focus == Focus::EditorArea || app.focus == Focus::SidePanel);
        if (is_popup_open) CHECK(run("key Escape\nwait") && app.focus == Focus::EditorArea && app.project_count == 3);
        if (app.project_count == 3) CHECK(run("key Shift+Command+W\nwait"));
        CHECK(app.project_count == 2 && !app.quick_open.is_open && app.focus != Focus::QuickOpen &&
              app.focus != Focus::BasePicker && app.focus != Focus::Question);
        CHECK(run("key Command+P\nwait\nkey Escape\nkey Shift+Command+B\nwait\nkey Escape\nwait"));
        app_end();
    }
    end_test("key under a popup");
}

// With an open question the key is the question's: nothing is closed until it is answered.
static void test_key_under_a_question() {
    begin_state();
    CHECK(run("text unsaved \nwait\nkey Command+W\nwait") && app.question.is_open && app.closing.kind == ClosingKind::Tab);
    CHECK(run("key Shift+Command+W\nwait") && app.question.is_open && app.closing.kind == ClosingKind::Tab);
    CHECK(app.project_count == 3 && app.projects[app.active_project_index].tab_count == 2);
    CHECK(run("answer Cancel\nwait\nkey Shift+Command+W\nwait") && app.question.is_open &&
          app.closing.kind == ClosingKind::Project);
    CHECK(run("answer Discard\nwait") && app.project_count == 2);
    app_end();
    end_test("key under a question");
}

// As many projects as the application holds: the key closes them one after the other, each time
// the neighbour becomes the active one, and without a project it does nothing.
static void test_every_project_of_the_limit() {
    String paths[APP_PROJECT_LIMIT];
    for (uint32_t index = 0; index < PLAIN_PROJECT_COUNT; index += 1) paths[index] = plain_directories[index];
    paths[PLAIN_PROJECT_COUNT] = repository_directory;
    app_begin(1400, 800, 1.0f, paths, APP_PROJECT_LIMIT);
    CHECK(app.project_count == APP_PROJECT_LIMIT);
    // From the middle: the project behind the closed one becomes active, at the end the one in front.
    CHECK(run("key Command+3\nwait") && app.active_project_index == app.project_order[2]);
    uint32_t next_project_index = app.project_order[3];
    CHECK(run("key Shift+Command+W\nwait") && app.project_count == APP_PROJECT_LIMIT - 1);
    CHECK(app.active_project_index == next_project_index && app.project_order[2] == next_project_index);
    for (uint32_t count = APP_PROJECT_LIMIT - 1; count > 0; count -= 1) {
        CHECK(app.project_count == count && app.active_project_index != INVALID_INDEX);
        CHECK(run("key Shift+Command+W\nwait"));
    }
    CHECK(app.project_count == 0 && app.active_project_index == INVALID_INDEX && used_document_count() == 0);
    CHECK(run("key Shift+Command+W\nwait") && app.project_count == 0 && message_is(""));
    // A project can be added again.
    open_path(repository_directory);
    CHECK(app.project_count == 1 && app.active_project_index == project_of(repository_directory));
    app_end();
    end_test("every project of the limit");
}

// The application as app_begin_again starts it, without the frames that follow: the session is
// still being restored, the files of the projects are being listed and the repository is being read.
static void begin_without_waiting(const String *paths, uint32_t path_count) {
    app_require_test_user_directory();
    platform_test_silence_watches(true);
    platform_test_set_watch_start_wait(UINT64_MAX);
    PlatformOptions platform_options = {};
    platform_options.is_headless = true;
    platform_options.headless_width = 1400;
    platform_options.headless_height = 800;
    platform_options.headless_scale_factor = 1.0f;
    CHECK(platform_create(&platform_options));
    AppOptions options = {};
    options.is_headless = true;
    options.headless_width = 1400;
    options.headless_height = 800;
    options.headless_scale_factor = 1.0f;
    for (uint32_t index = 0; index < path_count; index += 1) options.paths[index] = paths[index];
    options.path_count = path_count;
    app_create(&app, &options);
}

static void press_key_now() {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::KeyPress;
    event.key = Key::W;
    event.modifiers = MODIFIER_SHIFT | MODIFIER_COMMAND;
    CHECK(app_event_capacity(&app) > 0);
    app_run_frame(&app, &event, 1);
}

// The key in each of the first frames of a start, while jobs of the project run and while a
// session restore still opens tabs: the project that is active then closes, its jobs end, and
// what is left works.
static void test_key_while_the_application_starts() {
    char name[32];
    for (uint32_t index = 0; index < 40; index += 1) {
        snprintf(name, sizeof(name), "file_%02u.txt", index);
        write_file(repository_directory, name, "one\ntwo\nthree\n");
    }
    // A session with two projects and many tabs in the one of the repository.
    String paths[APP_TAB_LIMIT];
    uint32_t path_count = 0;
    paths[path_count++] = plain_directories[0];
    paths[path_count++] = repository_directory;
    for (uint32_t index = 0; index < 40; index += 1) {
        snprintf(name, sizeof(name), "file_%02u.txt", index);
        paths[path_count++] = path_in(repository_directory, name);
    }
    app_begin(1400, 800, 1.0f, paths, path_count);
    CHECK(app.project_count == 2 && app.projects[project_of(repository_directory)].tab_count == 40);
    CHECK(run("wait"));
    app_end();

    for (uint32_t frame_count = 0; frame_count < 12; frame_count += 1) {
        for (uint32_t is_restored = 0; is_restored < 2; is_restored += 1) {
            if (is_restored == 0) app_forget_last_run();
            begin_without_waiting(paths, is_restored != 0 ? 0 : path_count);
            for (uint32_t frame = 0; frame < frame_count; frame += 1) app_run_frame(&app, nullptr, 0);
            uint32_t count_before = app.project_count;
            uint32_t active_before = app.active_project_index;
            press_key_now();
            CHECK(run("wait"));
            // Nothing was unsaved, so nothing is asked; a project that was there is gone.
            CHECK(!app.question.is_open && app.closing.kind == ClosingKind::None);
            CHECK(count_before == 0 ? app.project_count <= 2
                                    : app.project_count + 1 >= count_before && !app.projects[active_before].is_used);
            for (uint32_t tab_index = 0; tab_index < APP_TAB_LIMIT; tab_index += 1) {
                if (app.tabs[tab_index].is_used) CHECK(app.projects[app.tabs[tab_index].project_index].is_used);
            }
            // What is left takes keys and files as before.
            open_path(path_in(repository_directory, "main.cpp"));
            CHECK(run("key Command+P\nwait\nkey Escape\nwait") && active_file_is("main.cpp"));
            app_end();
            // The session the restore reads is the one of the first run.
            if (is_restored != 0) {
                app_begin(1400, 800, 1.0f, paths, path_count);
                app_end();
            }
        }
    }
    for (uint32_t index = 0; index < 40; index += 1) {
        snprintf(name, sizeof(name), "file_%02u.txt", index);
        unlink(test_c_string(path_in(repository_directory, name)));
    }
    end_test("key while the application starts");
}

int32_t main() {
    project_git_tests_begin();
    repository_directory = repository_create("closed", "");
    write_file(repository_directory, "main.cpp", "int main() {\n    return 0;\n}\n");
    write_file(repository_directory, "other.txt", "other\n");
    commit_all(repository_directory, "first");
    for (uint32_t index = 0; index < PLAIN_PROJECT_COUNT; index += 1) {
        char name[32];
        snprintf(name, sizeof(name), "plain_%02u", index + 1);
        plain_directories[index] = test_path(&files, name);
        CHECK(mkdir(test_c_string(plain_directories[index]), 0755) == 0);
    }

    test_key_does_what_the_press_does();
    test_key_under_a_popup();
    test_key_under_a_question();
    test_every_project_of_the_limit();
    test_key_while_the_application_starts();

    project_git_tests_end();
    return test_finish("app_close_project_key");
}
