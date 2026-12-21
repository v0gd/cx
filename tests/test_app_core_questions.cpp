#include <cstdio>
#include <cstdlib>

#include "app/app.h"
#include "app/script.h"
#include "app_test_helpers.h"

// Questions and closings with what happens while they are open or wait: tabs that go away, slots
// that are used again, further questions that become due, events of the window.

static String tree;
static String second_tree;

static String write_file(String directory, const char *name, String content) {
    String path = join(directory, name);
    CHECK(test_file_write(path, content));
    return path;
}

static bool asks(DocumentQuestion question) {
    return app.question.is_open && question_open_topic(&app, QuestionOwner::Core) == (uint32_t)question;
}

static void send_event(PlatformEventKind kind, String text) {
    PlatformEvent event = {};
    event.kind = kind;
    event.text = text;
    event.width = 1000;
    event.height = 640;
    event.scale_factor = app.window.scale_factor;
    app_run_frame(&app, &event, 1);
}

// The closing of a tab waits for a save. Its tab is closed by other means meanwhile and the slot
// is taken by a new tab: the closing must not close that one.
static void test_closing_survives_its_tab() {
    String path = write_file(tree, "shared.txt", string_literal("shared\n"));
    String paths[] = {path, second_tree};
    app_begin(1000, 500, 1.0f, paths, 2);
    uint32_t first_project = app.project_order[0];
    uint32_t second_project = app.project_order[1];
    CHECK(run("key Command+1\ntext a\nkey Command+W\nwait") && asks(DocumentQuestion::CloseUnsaved));
    uint32_t tab_index = app.closing.tab_index;
    uint32_t document_index = app.tabs[tab_index].document_index;
    // One frame: the save has started and the closing waits for it.
    CHECK(run("answer Save") && app.closing.kind == ClosingKind::Tab);
    CHECK(app.documents[document_index].save_job_index != INVALID_INDEX);
    // The document gets a tab in the other project, so its first tab closes at once.
    CHECK(tab_open(&app, second_project, path) != INVALID_INDEX);
    CHECK(tab_close(&app, tab_index) && !app.tabs[tab_index].is_used);
    project_select(&app, first_project);
    uint32_t new_tab_index = tab_open_untitled(&app, first_project);
    CHECK(new_tab_index == tab_index);
    CHECK(run("wait") && app.tabs[new_tab_index].is_used && active_file_is("untitled"));
    CHECK(app.closing.kind == ClosingKind::None && !app.question.is_open);
    CHECK(test_file_equals(path, string_literal("ashared\n")) && !app_document_is_unsaved(&app, document_index));
    app_end();
}

static uint64_t active_state_id() {
    return app.documents[active_document()].document.state_id;
}

// Two saves need an answer each: the second question waits until the first is answered, and each
// is asked in front of its own tab.
static void test_questions_wait_for_each_other() {
    String first = write_file(tree, "first.txt", string_literal("first\n"));
    String second = write_file(tree, "second.txt", string_literal("second\n"));
    String paths[] = {first, second};
    app_begin(1000, 500, 1.0f, paths, 2);
    CHECK(run("text b\nkey Control+Tab\ntext a\nkey Control+Tab\nwait") && active_file_is("second.txt"));
    uint32_t second_document = active_document();
    uint32_t first_document = app_document_find(&app, first);
    CHECK(test_file_write(first, string_literal("first, changed\n")) &&
          test_file_write(second, string_literal("second, changed\n")));
    CHECK(run("key Command+S\nwait") && asks(DocumentQuestion::ChangedOnDisk) &&
          app.asked_document_index == second_document);
    // The save of the other document comes to its question while this one is open.
    CHECK(app_document_save(&app, first_document) && run("wait"));
    CHECK(asks(DocumentQuestion::ChangedOnDisk) && app.asked_document_index == second_document &&
          active_file_is("second.txt"));
    CHECK(app.documents[first_document].pending_question == DocumentQuestion::ChangedOnDisk);
    CHECK(run("answer Cancel\nwait") && asks(DocumentQuestion::ChangedOnDisk) && active_file_is("first.txt"));
    CHECK(app.asked_document_index == first_document && test_file_equals(second, string_literal("second, changed\n")));
    CHECK(run("answer Overwrite\nwait") && !app.question.is_open && test_file_equals(first, string_literal("afirst\n")));
    CHECK(app_document_is_unsaved(&app, second_document) && !app_document_is_unsaved(&app, first_document));
    CHECK(app_wait_timeout_seconds(&app) < 0.0);
    app_end();
}

// While a question is open keys and text go nowhere else, and the events of the window are
// handled as always.
static void test_question_with_events() {
    String path = write_file(tree, "asked.txt", string_literal("asked\n"));
    String other = write_file(tree, "unasked.txt", string_literal("unasked\n"));
    String sent = write_file(second_tree, "sent.txt", string_literal("sent\n"));
    String paths[] = {other, path};
    app_begin(1000, 500, 1.0f, paths, 2);
    uint32_t document_index = active_document();
    CHECK(run("text a\nwait") && test_file_write(path, string_literal("changed once\n")));
    CHECK(run("key Command+S\nwait") && asks(DocumentQuestion::ChangedOnDisk));
    uint64_t state_id = active_state_id();
    uint32_t tab_count = app.projects[app.active_project_index].tab_count;
    CHECK(run("text x\nkey Command+W\nkey Command+S\nkey Command+Z\nkey Backspace\nkey Control+Tab\nkey Command+N\nwait"));
    CHECK(asks(DocumentQuestion::ChangedOnDisk) && active_state_id() == state_id && active_document() == document_index);
    CHECK(app.projects[app.active_project_index].tab_count == tab_count && app.closing.kind == ClosingKind::None);

    send_event(PlatformEventKind::WindowResize, {});
    CHECK(app.window.width == 1000 && app.window.height == 640 && asks(DocumentQuestion::ChangedOnDisk));
    // The file changes again and the window gets the focus: the question stays as it is.
    CHECK(test_file_write(path, string_literal("changed twice\n")));
    PlatformEvent focus = {};
    focus.kind = PlatformEventKind::WindowFocus;
    app_run_frame(&app, &focus, 1);
    focus.is_focused = true;
    app_run_frame(&app, &focus, 1);
    CHECK(run("wait") && asks(DocumentQuestion::ChangedOnDisk) && app.asked_document_index == document_index);
    CHECK(active_state_id() == state_id && app.focus == Focus::Question);
    // A path the system sends is opened behind the question.
    send_event(PlatformEventKind::PathOpen, sent);
    CHECK(run("wait") && active_file_is("sent.txt") && asks(DocumentQuestion::ChangedOnDisk) &&
          app.focus == Focus::Question);
    CHECK(app.asked_document_index == document_index && app.project_count == 2);
    // A quit request waits for the answer, and "cancel" answers it too.
    send_event(PlatformEventKind::QuitRequest, {});
    CHECK(app.closing.kind == ClosingKind::Quit && asks(DocumentQuestion::ChangedOnDisk) && !app.should_quit);
    CHECK(run("answer Cancel\nwait") && app.closing.kind == ClosingKind::None && !app.should_quit && !app.question.is_open);
    CHECK(test_file_equals(path, string_literal("changed twice\n")) && app_document_is_unsaved(&app, document_index));
    CHECK(app.focus == Focus::EditorArea);

    // "Overwrite" lets the quit go on: it writes the document over whatever is there by then.
    CHECK(tab_find_for_document(&app, document_index) != INVALID_INDEX);
    tab_select(&app, tab_find_for_document(&app, document_index));
    CHECK(run("key Command+S\nwait") && asks(DocumentQuestion::ChangedOnDisk));
    send_event(PlatformEventKind::QuitRequest, {});
    CHECK(test_file_write(path, string_literal("changed a third time\n")));
    CHECK(run("answer Overwrite\nwait") && app.should_quit && test_file_equals(path, string_literal("aasked\n")));
    app_end();
}

// The subject of a question goes away while it is open.
static void test_question_loses_its_document() {
    String path = write_file(tree, "leaving.txt", string_literal("leaving\n"));
    app_begin(1000, 500, 1.0f, &path, 1);
    uint32_t document_index = active_document();
    // Saved without a change of its own, the file changed: the save asks, and the tab can close at once.
    CHECK(test_file_write(path, string_literal("changed\n")) && run("key Command+S\nwait"));
    CHECK(asks(DocumentQuestion::ChangedOnDisk) && !app_document_is_unsaved(&app, document_index));
    CHECK(tab_close(&app, app_active_tab(&app)) && run("wait"));
    CHECK(!app.question.is_open && !app.question.has_answer && app.asked_document_index == INVALID_INDEX);
    CHECK(app.focus == Focus::EditorArea && used_document_count() == 0 &&
          test_file_equals(path, string_literal("changed\n")));

    // An unsaved document: closing its project waits for the answer of the save.
    CHECK(app_open_path(&app, path) && run("wait\ntext a\nwait") &&
          test_file_write(path, string_literal("changed again\n")));
    uint32_t project_index = app.active_project_index;
    CHECK(run("key Command+S\nwait") && asks(DocumentQuestion::ChangedOnDisk));
    CHECK(!project_close(&app, project_index) && run("wait") && asks(DocumentQuestion::ChangedOnDisk));
    CHECK(app.closing.kind == ClosingKind::Project && run("answer Cancel\nwait"));
    CHECK(app.closing.kind == ClosingKind::None && app.projects[project_index].is_used && app.project_count == 1);
    CHECK(run("key Command+S\nwait") && asks(DocumentQuestion::ChangedOnDisk) && !project_close(&app, project_index));
    CHECK(run("wait\nanswer Overwrite\nwait") && app.project_count == 0 && used_document_count() == 0);
    CHECK(test_file_equals(path, string_literal("achanged\n")) && !app.question.is_open);
    CHECK(app.closing.kind == ClosingKind::None && app_wait_timeout_seconds(&app) < 0.0);
    app_end();
}

static bool choose(String path) {
    StringBuilder step = string_builder_create(path.size + 16, &files.arena);
    string_builder_append(&step, string_literal("choose "));
    string_builder_append(&step, path);
    string_builder_append_byte(&step, 0);
    return run((const char *)step.data);
}

// "Save" is the answer for a document that has no file yet: its save panel, which blocks the main
// loop thread until the user answers, is asked when the frame without the question was drawn.
static void test_closing_saves_untitled() {
    app_begin(1000, 500, 1.0f, &tree, 1);
    uint32_t project_index = app.active_project_index;
    CHECK(run("key Command+N\ntext words\nkey Command+W\nwait") && asks(DocumentQuestion::CloseUnsaved));
    String named = join(tree, "named.txt");
    CHECK(choose(named));
    uint64_t drawn_before = app.drawn_frame_count;
    // Return is the default button, "save": one frame takes the key, the answer and draws.
    CHECK(run("key Return") && !app.question.is_open && app.drawn_frame_count == drawn_before + 1);
    CHECK(app.script.panel_drawn_frame_count == drawn_before + 1 && !app.script.has_chosen_path);
    CHECK(app.closing.kind == ClosingKind::Tab && run("wait") && app.closing.kind == ClosingKind::None);
    CHECK(test_file_equals(named, string_literal("words")) && app.projects[project_index].tab_count == 0);

    // The panel is cancelled: nothing is closed.
    CHECK(run("key Command+N\ntext more\nkey Command+W\nwait\nanswer Save\nwait"));
    CHECK(app.closing.kind == ClosingKind::None && !app.question.is_open && app.projects[project_index].tab_count == 1);
    CHECK(app_document_is_unsaved(&app, active_document()) && active_file_is("untitled"));

    // Quitting with two such documents asks about each and saves each through a panel of its own.
    CHECK(run("key Command+N\ntext even more\nwait") && app.projects[project_index].tab_count == 2);
    send_event(PlatformEventKind::QuitRequest, {});
    String first = join(tree, "first of two.txt");
    String second = join(tree, "second of two.txt");
    CHECK(asks(DocumentQuestion::CloseUnsaved) && choose(first) && run("answer Save\nwait"));
    CHECK(asks(DocumentQuestion::CloseUnsaved) && !app.should_quit && choose(second) && run("answer Save\nwait"));
    CHECK(app.should_quit && !app.question.is_open);
    CHECK(test_file_equals(first, string_literal("more")) != test_file_equals(second, string_literal("more")));
    CHECK(test_file_equals(first, string_literal("even more")) != test_file_equals(second, string_literal("even more")));
    app_end();
}

int main() {
    app_tests_begin();
    tree = test_path(&files, "tree");
    second_tree = test_path(&files, "second");
    CHECK(mkdir(test_c_string(tree), 0755) == 0 && mkdir(test_c_string(second_tree), 0755) == 0);

    test_closing_survives_its_tab();
    test_questions_wait_for_each_other();
    test_question_with_events();
    test_question_loses_its_document();
    test_closing_saves_untitled();

    test_files_end(&files);
    return test_finish("app_core_questions");
}
