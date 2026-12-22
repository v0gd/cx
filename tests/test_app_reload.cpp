#include <cstdio>
#include <cstdlib>

#include "app/app.h"
#include "app/script.h"
#include "app_test_helpers.h"

// Changes on disk behind the editor's back: reloading, the notice for an unsaved document, a file
// that was removed, and the checks that find them (focus, a watch, a save).

static String tree;

static AppDocument *active_entry() {
    return &app.documents[active_document()];
}

static bool document_is(String expected) {
    return string_equals(document_bytes(&active_entry()->document, &files.arena), expected);
}

static void send_focus() {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::WindowFocus;
    event.is_focused = true;
    app_run_frame(&app, &event, 1);
}

static void send_directory_change(uint32_t watch_id, const char *directory, bool is_subtree_changed) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::DirectoryChange;
    event.watch_id = watch_id;
    event.text = string_from_c_string(directory);
    event.is_subtree_changed = is_subtree_changed;
    app_run_frame(&app, &event, 1);
}

static uint64_t main_caret_line(const Tab *tab, const Document *document) {
    return document_line_at_offset(document, tab->view.selections.items[tab->view.main_selection_index].caret_offset);
}

// Changes the file of the active document and runs frames until a reload of it is being read, so
// that what the test does next meets a reload job that has not been taken. A worker can finish the
// reload before the frame that started it has ended; the application takes it in that same frame,
// the document is reloaded, and the same is tried with the next change of the file, for as long as a
// busy machine can keep that up. False when no reload was ever met while it was read.
static bool reload_begin_reading(String path) {
    AppDocument *entry = active_entry();
    uint64_t start = time_now_nanoseconds();
    for (uint32_t attempt = 0; test_seconds_since(start) < TEST_PATIENCE_SECONDS; attempt += 1) {
        StringBuilder content = string_builder_create(64, &files.arena);
        string_builder_append(&content, string_literal("changed on disk "));
        string_builder_append_uint64(&content, attempt);
        string_builder_append_byte(&content, '\n');
        uint32_t generation = entry->generation;
        if (!test_file_write(path, string_builder_string(&content))) return false;
        send_focus();
        while (entry->load_job_index == INVALID_INDEX && app.jobs.started_count > 0) app_run_frame(&app, nullptr, 0);
        if (entry->load_job_index != INVALID_INDEX) return true;
        // No reload at all would be a failure of its own: the document must have followed the file.
        if (!run("wait") || entry->generation != generation + 1 || !document_is(string_builder_string(&content)))
            return false;
    }
    return false;
}

// The bytes of the active document with `text` inserted at the caret of the active tab.
static String document_with_typed(const char *text) {
    AppDocument *entry = active_entry();
    const Tab *tab = &app.tabs[app_active_tab(&app)];
    uint64_t caret_offset = tab->view.selections.items[tab->view.main_selection_index].caret_offset;
    String bytes = document_bytes(&entry->document, &files.arena);
    StringBuilder typed = string_builder_create(bytes.size + strlen(text) + 1, &files.arena);
    string_builder_append(&typed, string_slice(bytes, 0, caret_offset));
    string_builder_append(&typed, string_from_c_string(text));
    string_builder_append(&typed, string_slice(bytes, caret_offset, bytes.size));
    return string_builder_string(&typed);
}

static String numbered_lines(uint32_t first, uint32_t count) {
    StringBuilder text = string_builder_create(16ull * count + 16, &files.arena);
    for (uint32_t line = 0; line < count; line += 1) {
        string_builder_append(&text, string_literal("line "));
        string_builder_append_uint64(&text, first + line);
        string_builder_append_byte(&text, '\n');
    }
    return string_builder_string(&text);
}

// A document without unsaved changes follows its file, and its views keep their place by line.
static void test_reload_quietly() {
    String path = join(tree, "followed.txt");
    CHECK(test_file_write(path, numbered_lines(0, 200)));
    app_begin(1000, 500, 1.0f, &path, 1);
    AppDocument *entry = active_entry();
    Tab *tab = &app.tabs[app_active_tab(&app)];
    uint32_t generation = entry->generation;
    CHECK(run("key Command+Down\nkey Up\nkey Up\nkey Right\nkey Right\nkey Shift+Right\nwait"));
    CHECK(main_caret_line(tab, &entry->document) == 198 && status_has_item("line 199, column 4"));
    uint64_t top_line = document_line_at_offset(&entry->document, tab->view.scroll.top_offset);
    CHECK(top_line > 150);

    // The same lines with other text: the caret and the top row stay on their lines.
    String changed = numbered_lines(1000, 200);
    CHECK(test_file_write(path, changed));
    send_focus();
    CHECK(run("wait") && document_is(changed) && entry->generation == generation + 1);
    CHECK(message_is("reloaded followed.txt: it changed on disk") && !app_document_is_unsaved(&app, active_document()));
    CHECK(main_caret_line(tab, &entry->document) == 198 && status_has_item("line 199, column 4"));
    CHECK(status_has_item("1 byte selected"));
    CHECK(document_line_at_offset(&entry->document, tab->view.scroll.top_offset) == top_line);
    CHECK(app_wait_timeout_seconds(&app) < 0.0 && entry->job_count == 0 && !entry->has_reloaded_document);
    // The undo history ended with the reload, and the new document is edited and saved as usual.
    CHECK(run("key Command+Z\nwait") && document_is(changed));
    CHECK(run("text !\nkey Command+S\nwait") && message_is("saved followed.txt"));
    CHECK(run("key Command+Z\nwait") && document_is(changed) && app_document_is_unsaved(&app, active_document()));
    CHECK(run("key Shift+Command+Z\nwait") && !app_document_is_unsaved(&app, active_document()));

    // A shorter file: places behind its end go to its last line. A focus without a change does nothing.
    String shorter = numbered_lines(0, 10);
    CHECK(test_file_write(path, shorter));
    send_focus();
    CHECK(run("wait") && document_is(shorter) && entry->generation == generation + 2);
    CHECK(main_caret_line(tab, &entry->document) == 10);
    status_line_set_message(&app, MessageKind::Information, string_literal("nothing happened"));
    send_focus();
    CHECK(run("wait") && entry->generation == generation + 2 && message_is("nothing happened"));
    // Two changes right behind each other end with the content of the last one.
    CHECK(test_file_write(path, numbered_lines(5, 20)));
    send_focus();
    String last = numbered_lines(7, 30);
    CHECK(test_file_write(path, last));
    send_focus();
    CHECK(run("wait") && document_is(last) && app_wait_timeout_seconds(&app) < 0.0);
    app_end();
}

// The watch of the project reports the directory of the file.
static void test_reload_from_watch() {
    String inner = join(tree, "inner");
    CHECK(mkdir(test_c_string(inner), 0755) == 0);
    String paths[] = {tree, join(tree, "top.txt"), join(inner, "deep.txt")};
    CHECK(test_file_write(paths[1], string_literal("top\n")) && test_file_write(paths[2], string_literal("deep\n")));
    app_begin(1000, 500, 1.0f, paths, 3);
    uint32_t watch_id = app.projects[app.active_project_index].watch_id;
    CHECK(watch_id != INVALID_INDEX && active_file_is("deep.txt"));
    AppDocument *deep = active_entry();
    AppDocument *top = &app.documents[app.tabs[app.projects[app.active_project_index].tab_indices[0]].document_index];
    CHECK(test_file_write(paths[1], string_literal("top 2\n")) && test_file_write(paths[2], string_literal("deep 2\n")));
    // Another watch, and another directory of this one, concern neither file.
    send_directory_change(watch_id + 1, "", true);
    send_directory_change(watch_id, "other", false);
    CHECK(run("wait") && deep->generation == 0 && top->generation == 0);
    send_directory_change(watch_id, "inner", false);
    CHECK(run("wait") && deep->generation == 1 && top->generation == 0 && document_is(string_literal("deep 2\n")));
    send_directory_change(watch_id, "", false);
    CHECK(run("wait") && deep->generation == 1 && top->generation == 1);
    CHECK(test_file_write(paths[1], string_literal("top 3\n")) && test_file_write(paths[2], string_literal("deep 3\n")));
    send_directory_change(watch_id, "", true);
    CHECK(run("wait") && deep->generation == 2 && top->generation == 2);
    CHECK(string_equals(document_bytes(&top->document, &files.arena), string_literal("top 3\n")));

    // The change reported as the system reports it to the watch of the project: the directory of
    // the file. What the system itself reports has tests/test_app_system_watches.cpp.
    CHECK(test_file_write(paths[2], string_literal("deep 4\n")));
    app_report_change(paths[2]);
    app_run_platform_frame(0.0);
    CHECK(run("wait") && top->generation == 2);
    CHECK(deep->generation == 3 && document_is(string_literal("deep 4\n")));
    app_end();
}

// With unsaved changes the status line says once that the file changed, and the next save asks.
static void test_changed_with_unsaved_changes() {
    String path = join(tree, "edited.txt");
    CHECK(test_file_write(path, string_literal("one\ntwo\n")));
    app_begin(1000, 500, 1.0f, &path, 1);
    AppDocument *entry = active_entry();
    CHECK(run("key Down\ntext mine \nwait") && test_file_write(path, string_literal("theirs\nline\n")));
    send_focus();
    CHECK(run("wait") && document_is(string_literal("one\nmine two\n")) && entry->generation == 0);
    CHECK(message_is("edited.txt changed on disk and has unsaved changes here: the next save asks which to keep"));
    CHECK(app.status_line.message_kind == MessageKind::Warning);
    save_frame("status_line_warning_1x");
    status_line_dismiss_problem(&app);
    status_line_set_message(&app, MessageKind::Information, string_literal("said once"));
    send_focus();
    CHECK(run("wait") && message_is("said once"));
    // Another change is another notice.
    CHECK(test_file_write(path, string_literal("theirs\nagain\nlonger\n")));
    send_focus();
    CHECK(run("wait") && message_starts_with("edited.txt changed on disk and has unsaved changes here"));
    CHECK(run("key Command+S\nwait") &&
          question_open_topic(&app, QuestionOwner::Core) == (uint32_t)DocumentQuestion::ChangedOnDisk);
    // "Reload" gives up what is unsaved; the caret stays on its line.
    CHECK(run("answer Reload\nwait") && document_is(string_literal("theirs\nagain\nlonger\n")) && entry->generation == 1);
    CHECK(message_is("reloaded edited.txt") && !app_document_is_unsaved(&app, active_document()));
    CHECK(main_caret_line(&app.tabs[app_active_tab(&app)], &entry->document) == 1);
    CHECK(test_file_equals(path, string_literal("theirs\nagain\nlonger\n")));

    // Typed while the reload was reading the file: the document stays and the notice comes instead.
    CHECK(reload_begin_reading(path));
    uint32_t generation = entry->generation;
    String typed = document_with_typed("typed ");
    CHECK(run("text typed \nwait") && document_is(typed));
    CHECK(entry->generation == generation && message_starts_with("edited.txt changed on disk and has unsaved changes here"));
    CHECK(entry->job_count == 0 && !entry->has_reloaded_document && entry->reloaded_document.size == 0);
    // A check during a save does not take the save's own file for a change.
    CHECK(run("key Command+S\nwait\nanswer Overwrite") && entry->save_job_index != INVALID_INDEX);
    send_focus();
    CHECK(run("wait") && message_is("saved edited.txt") && entry->generation == generation);
    send_focus();
    CHECK(run("wait") && message_is("saved edited.txt") && entry->generation == generation && document_is(typed));
    app_end();
}

// A file that was removed leaves its document unsaved; saving writes it again.
static void test_removed_file() {
    String path = join(tree, "removed.txt");
    CHECK(test_file_write(path, string_literal("kept in memory\n")));
    app_begin(1000, 500, 1.0f, &path, 1);
    AppDocument *entry = active_entry();
    CHECK(unlink(test_c_string(path)) == 0);
    send_focus();
    CHECK(run("wait") && message_is("removed.txt was removed from disk; the document is unsaved now"));
    CHECK(app_document_is_unsaved(&app, active_document()) && entry->is_file_missing && entry->generation == 0);
    status_line_dismiss_problem(&app);
    status_line_set_message(&app, MessageKind::Information, string_literal("said once"));
    send_focus();
    CHECK(run("wait") && message_is("said once"));
    // Closing asks, because the document is all that is left of the text.
    CHECK(run("key Command+W\nwait") && app.question.is_open && run("answer Cancel\nwait"));
    CHECK(run("key Command+S\nwait") && !app.question.is_open && message_is("saved removed.txt"));
    CHECK(test_file_equals(path, string_literal("kept in memory\n")) && !app_document_is_unsaved(&app, active_document()));
    CHECK(!entry->is_file_missing);

    // Removed and back with other content, nothing edited here: reloaded like any other change.
    CHECK(unlink(test_c_string(path)) == 0);
    send_focus();
    CHECK(run("wait") && entry->is_file_missing && test_file_write(path, string_literal("back again\n")));
    send_focus();
    CHECK(run("wait") && document_is(string_literal("back again\n")) && !entry->is_file_missing);
    CHECK(!app_document_is_unsaved(&app, active_document()) && entry->generation == 1);
    // Moved away and back unchanged: the document is saved again without a reload.
    String aside = join(tree, "aside.txt");
    CHECK(rename(test_c_string(path), test_c_string(aside)) == 0);
    send_focus();
    CHECK(run("wait") && entry->is_file_missing && app_document_is_unsaved(&app, active_document()));
    CHECK(rename(test_c_string(aside), test_c_string(path)) == 0);
    send_focus();
    CHECK(run("wait") && !entry->is_file_missing && !app_document_is_unsaved(&app, active_document()) &&
          entry->generation == 1);
    // Removed while it is unsaved: "reload" has nothing to read and says so.
    CHECK(run("text x\nwait") && unlink(test_c_string(path)) == 0);
    CHECK(!app_document_reload(&app, active_document()) || run("wait"));
    CHECK(message_is("removed.txt was removed from disk; the document is unsaved now") &&
          document_is(string_literal("xback again\n")));
    app_end();
}

// One document in two projects, one view with more selections than a reload keeps.
static void test_reload_views() {
    String second = test_path(&files, "second");
    CHECK(mkdir(test_c_string(second), 0755) == 0);
    String path = join(tree, "shared.txt");
    CHECK(test_file_write(path, numbered_lines(0, 300)));
    String paths[] = {path, second};
    app_begin(1000, 500, 1.0f, paths, 2);
    uint32_t first_project = app.project_order[0];
    uint32_t second_project = app.project_order[1];
    uint32_t second_tab = tab_open(&app, second_project, path);
    uint32_t first_tab = app.projects[first_project].tab_indices[0];
    CHECK(second_tab != INVALID_INDEX && app.tabs[second_tab].document_index == app.tabs[first_tab].document_index);
    // The second view gets a column of carets, more than are kept; its main caret is the last.
    StringBuilder steps = string_builder_create(8192, &files.arena);
    string_builder_append(&steps, string_literal("wait\nkey Down\nkey Down\nkey Down\n"));
    for (uint32_t index = 0; index < APP_RELOAD_SELECTION_LIMIT + 6; index += 1) {
        string_builder_append(&steps, string_literal("key Option+Command+Down\n"));
    }
    string_builder_append(&steps, string_literal("key Command+1\nkey Command+Down\nkey Up\nkey Up\nkey Up\nkey Up\nwait\n"));
    string_builder_append_byte(&steps, 0);
    CHECK(run((const char *)steps.data));
    AppDocument *entry = active_entry();
    CHECK(app.tabs[second_tab].view.selections.count == APP_RELOAD_SELECTION_LIMIT + 7);
    CHECK(main_caret_line(&app.tabs[second_tab], &entry->document) == 3 + APP_RELOAD_SELECTION_LIMIT + 6);
    CHECK(main_caret_line(&app.tabs[first_tab], &entry->document) == 296);
    String changed = numbered_lines(5000, 300);
    CHECK(test_file_write(path, changed));
    send_focus();
    CHECK(run("wait") && document_is(changed) && entry->generation == 1);
    CHECK(app.tabs[first_tab].view.selections.count == 1 && app.tabs[second_tab].view.selections.count == 1);
    CHECK(main_caret_line(&app.tabs[first_tab], &entry->document) == 296);
    CHECK(main_caret_line(&app.tabs[second_tab], &entry->document) == 3 + APP_RELOAD_SELECTION_LIMIT + 6);
    // Up to the limit every selection is kept.
    CHECK(run("key Command+Up\nkey Option+Command+Down\nkey Option+Command+Down\nkey Shift+Right\nwait"));
    CHECK(test_file_write(path, numbered_lines(9000, 300)));
    send_focus();
    CHECK(run("wait") && entry->generation == 2 && app.tabs[first_tab].view.selections.count == 3);
    CHECK(status_has_item("3 selections") && status_has_item("3 bytes selected") && status_has_item("line 3, column 2"));
    app_end();
}

// Jobs that read a document hold back its replacement, and a reload is refused during a save.
static void test_reload_waits() {
    String path = join(tree, "held.txt");
    CHECK(test_file_write(path, string_literal("first\n")));
    app_begin(1000, 500, 1.0f, &path, 1);
    uint32_t document_index = active_document();
    AppDocument *entry = active_entry();
    // What a part does around a job that holds a snapshot of the document.
    CHECK(app_document_begin_job(&app, document_index) && test_file_write(path, string_literal("second\n")));
    send_focus();
    CHECK(run("wait") && entry->has_reloaded_document && entry->generation == 0 && document_is(string_literal("first\n")));
    CHECK(!app_document_begin_job(&app, document_index) && entry->job_count == 1);
    app_document_end_job(&app, document_index);
    app_request_frame(&app);
    CHECK(run("wait") && !entry->has_reloaded_document && entry->generation == 1 && document_is(string_literal("second\n")));
    CHECK(entry->job_count == 0 && app_document_begin_job(&app, document_index));
    app_document_end_job(&app, document_index);

    // A reload that is asked for while the document is being saved is refused; the save goes on.
    CHECK(run("text x\nkey Command+S") && entry->save_job_index != INVALID_INDEX);
    CHECK(!app_document_reload(&app, document_index) && message_is("held.txt is still being saved and is not reloaded"));
    // The warning weighs more than the note that the save went well.
    CHECK(run("wait") && message_is("held.txt is still being saved and is not reloaded"));
    CHECK(entry->save_job_index == INVALID_INDEX && test_file_equals(path, string_literal("xsecond\n")));
    // Saved while a reload was reading the file: what the reload read is older than the file now,
    // so it is dropped, and the document stays what was saved.
    CHECK(reload_begin_reading(path));
    uint32_t generation_before = entry->generation;
    String saved = document_with_typed("y");
    CHECK(run("text y\nkey Command+S\nwait\nanswer Overwrite\nwait"));
    CHECK(document_is(saved) && test_file_equals(path, saved));
    CHECK(entry->generation == generation_before && !entry->has_reloaded_document && !entry->is_reload_outdated);
    CHECK(!app_document_is_unsaved(&app, document_index) && entry->job_count == 0 && message_is("saved held.txt"));
    // Asked for while the first load still runs, there is nothing to reload yet.
    String late = join(tree, "late.txt");
    CHECK(test_file_write(late, string_literal("late\n")) && app_open_path(&app, late));
    CHECK(!app_document_reload(&app, active_document()) && run("wait") && document_is(string_literal("late\n")));
    // A tab that closes while its reload is read: the reload is dropped with the document.
    CHECK(test_file_write(late, string_literal("later\n")));
    send_focus();
    CHECK(run("key Command+W\nwait") && used_document_count() == 1 && active_file_is("held.txt"));
    // A forced reload of a document that is not unsaved and whose file did not change.
    uint32_t generation = entry->generation;
    CHECK(app_document_reload(&app, document_index) && run("wait") && entry->generation == generation + 1);
    CHECK(message_is("reloaded held.txt") && document_is(saved));
    app_end();
}

int main() {
    app_tests_begin();
    tree = test_path(&files, "tree");
    CHECK(mkdir(test_c_string(tree), 0755) == 0);

    test_reload_quietly();
    test_reload_from_watch();
    test_changed_with_unsaved_changes();
    test_removed_file();
    test_reload_views();
    test_reload_waits();

    test_files_end(&files);
    return test_finish("app_reload");
}
