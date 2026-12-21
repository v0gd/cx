#include <cstdio>
#include <cstdlib>

#include "app/app.h"
#include "app/script.h"
#include "app_test_helpers.h"

// Documents that have no file yet, save as, and the ways a path reaches the application: the open
// panel and PathOpen events.

static String tree;

static AppDocument *active_entry() {
    return &app.documents[active_document()];
}

static bool document_is(String expected) {
    return string_equals(document_bytes(&active_entry()->document, &files.arena), expected);
}

static bool is_unsaved() {
    return app_document_is_unsaved(&app, active_document());
}

static bool choose_and_run(String path, const char *steps) {
    StringBuilder script = string_builder_create(path.size + 512, &files.arena);
    string_builder_append(&script, string_literal("choose "));
    string_builder_append(&script, path);
    string_builder_append_byte(&script, '\n');
    string_builder_append(&script, string_from_c_string(steps));
    string_builder_append_byte(&script, 0);
    return run((const char *)script.data);
}

static uint32_t active_tab_count() {
    return app.projects[app.active_project_index].tab_count;
}

static void test_new_document() {
    app_begin(1000, 500, 1.0f, &tree, 1);
    CHECK(active_tab_count() == 0 && run("key Command+N\nwait") && active_tab_count() == 1);
    AppDocument *entry = active_entry();
    CHECK(entry->is_loaded && entry->path_size == 0 && active_file_is("untitled") && !is_unsaved());
    CHECK(status_has_item("line 1, column 1") && status_has_item("LF") && status_has_item("UTF-8"));
    CHECK(status_has_item("Plain Text") && app.focus == Focus::EditorArea && app_wait_timeout_seconds(&app) < 0.0);
    // Empty and never edited, it closes without a question; the next one takes its name again.
    CHECK(run("key Command+W\nwait") && active_tab_count() == 0 && !app.question.is_open);
    CHECK(run("key Command+N\nkey Command+N\nkey Command+N\nwait") && active_tab_count() == 3 &&
          active_file_is("untitled 3"));
    CHECK(run("key Control+Shift+Tab\nwait") && active_file_is("untitled 2") && run("key Command+W\nwait"));
    CHECK(run("key Command+N\nwait") && active_file_is("untitled 2") && active_tab_count() == 3);
    save_frame("untitled_tabs_1x");

    // Typed text makes it unsaved; a save asks for the path; a cancelled panel changes nothing.
    CHECK(run("text int main() {}\nkey Return\nwait") && is_unsaved());
    CHECK(run("key Command+S\nwait") && is_unsaved() && active_file_is("untitled 2"));
    String path = join(tree, "made.cpp");
    CHECK(choose_and_run(path, "key Command+S\nwait") && message_is("saved made.cpp") && !is_unsaved());
    CHECK(test_file_equals(path, string_literal("int main() {}\n")) && active_file_is("made.cpp"));
    entry = active_entry();
    CHECK(string_equals(app_document_path(&app, active_document()), path) && entry->language == Language::Cpp);
    CHECK(status_has_item("C++") && entry->save_path_size == 0 && entry->identity.is_present);
    // From now on it is a document like any other: saved in place, found by its path.
    CHECK(run("text // more\nkey Command+S\nwait") && test_file_equals(path, string_literal("int main() {}\n// more")));
    uint32_t tab_count = active_tab_count();
    CHECK(app_open_path(&app, path) && active_tab_count() == tab_count && active_file_is("made.cpp"));
    // Undo goes back through the save as.
    CHECK(run("key Command+Z\nwait") && document_is(string_literal("int main() {}\n")) && is_unsaved());

    // Closing an unsaved document without a file: "save" asks for the path, and a cancelled panel
    // cancels the closing.
    CHECK(run("key Command+N\ntext keep me\nkey Command+W\nwait") && app.question.is_open);
    CHECK(run("answer Save\nwait") && !app.question.is_open && app.closing.kind == ClosingKind::None);
    CHECK(active_file_is("untitled 2") && is_unsaved());
    String kept = join(tree, "kept.txt");
    tab_count = active_tab_count();
    CHECK(choose_and_run(kept, "key Command+W\nwait\nanswer Save\nwait") && active_tab_count() == tab_count - 1);
    CHECK(test_file_equals(kept, string_literal("keep me")));
    app_end();

    // Without a project there is nowhere to put the tab.
    app_begin(1000, 500, 1.0f, nullptr, 0);
    CHECK(run("key Command+N\nwait") && message_is("a new document needs a project: add one first (Shift+Command+O)"));
    CHECK(app.status_line.message_kind == MessageKind::Warning && app.project_count == 0);
    app_end();
}

static void test_save_as() {
    String path = join(tree, "source.txt");
    String other_path = join(tree, "open.txt");
    CHECK(test_file_write(path, string_literal("source\n")) && test_file_write(other_path, string_literal("open\n")));
    String paths[] = {other_path, path};
    app_begin(1000, 500, 1.0f, paths, 2);
    AppDocument *entry = active_entry();
    FileIdentity source_identity = entry->identity;
    // A cancelled panel.
    CHECK(run("text x\nkey Shift+Command+S\nwait") && is_unsaved() && active_file_is("source.txt"));
    // A new file beside the old one: the old one keeps its content.
    String copy = join(tree, "copy.py");
    CHECK(choose_and_run(copy, "key Shift+Command+S\nwait") && message_is("saved copy.py") && active_file_is("copy.py"));
    CHECK(test_file_equals(copy, string_literal("xsource\n")) && test_file_equals(path, string_literal("source\n")));
    CHECK(!is_unsaved() && !file_identity_equals(&entry->identity, &source_identity) && status_has_item("Python"));
    CHECK(app_document_find(&app, path) == INVALID_INDEX && app_document_find(&app, copy) == active_document());
    // Over an existing file: the panel has asked, so the save does not ask again.
    String existing = join(tree, "existing.txt");
    CHECK(test_file_write(existing, string_literal("in the way\n")));
    CHECK(choose_and_run(existing, "text y\nkey Shift+Command+S\nwait") && !app.question.is_open);
    CHECK(test_file_equals(existing, string_literal("xysource\n")) && active_file_is("existing.txt"));
    // To its own path it is a save that overwrites whatever is there.
    CHECK(test_file_write(existing, string_literal("changed behind the editor\n")));
    CHECK(choose_and_run(existing, "text z\nkey Shift+Command+S\nwait") && !app.question.is_open);
    CHECK(test_file_equals(existing, string_literal("xyzsource\n")) && message_is("saved existing.txt"));

    // The file of another open document is refused, and so is a directory that does not exist.
    CHECK(choose_and_run(other_path, "key Shift+Command+S\nwait"));
    CHECK(message_starts_with("cannot save as ") &&
          string_ends_with(status_line_message(&app),
                           string_literal("that file is open as another document; close it first")));
    CHECK(active_file_is("existing.txt") && test_file_equals(other_path, string_literal("open\n")));
    CHECK(choose_and_run(join(tree, "missing/inside.txt"), "key Shift+Command+S\nwait"));
    CHECK(string_ends_with(status_line_message(&app), string_literal("inside.txt: its directory does not exist")));
    CHECK(app.status_line.message_kind == MessageKind::Error && active_file_is("existing.txt") &&
          entry->save_path_size == 0);

    // A read-only file in the way is asked about under its own name; "cancel" leaves the document
    // what it was.
    String locked = join(tree, "locked.txt");
    CHECK(test_file_write(locked, string_literal("locked\n")) && chmod(test_c_string(locked), 0444) == 0);
    CHECK(choose_and_run(locked, "text w\nkey Shift+Command+S\nwait") && app.question.is_open);
    CHECK(string_starts_with({app.question.text, app.question.text_size}, string_literal("locked.txt is a read-only file")));
    // While the question is open no other document is opened for that path.
    CHECK(!app_open_path(&app, locked) &&
          string_ends_with(status_line_message(&app), string_literal("it is still being saved; try again")));
    CHECK(run("answer Cancel\nwait") && active_file_is("existing.txt") && is_unsaved() && entry->save_path_size == 0);
    CHECK(test_file_equals(locked, string_literal("locked\n")) && message_is("existing.txt was not saved"));
    CHECK(choose_and_run(locked, "key Shift+Command+S\nwait\nanswer Replace\nwait") && active_file_is("locked.txt"));
    CHECK(test_file_equals(locked, string_literal("xyzwsource\n")) && !is_unsaved());
    app_end();
}

static void test_open_panel_and_events() {
    String second = test_path(&files, "panel");
    CHECK(mkdir(test_c_string(second), 0755) == 0);
    String file_path = join(second, "chosen.txt");
    CHECK(test_file_write(file_path, string_literal("chosen\n")));
    app_begin(1000, 500, 1.0f, nullptr, 0);
    // Cancelled panels.
    CHECK(run("key Command+O\nkey Shift+Command+O\nwait") && app.project_count == 0 && message_is(""));
    // A file brings its directory as a project; a directory becomes a project.
    CHECK(choose_and_run(file_path, "key Command+O\nwait") && app.project_count == 1 && active_file_is("chosen.txt"));
    CHECK(string_equals(project_path(&app, app.active_project_index), second));
    CHECK(choose_and_run(tree, "key Command+O\nwait") && app.project_count == 2);
    CHECK(string_equals(project_path(&app, app.active_project_index), tree));
    // What the panel cannot give in practice, but a script can: a path that does not exist.
    CHECK(choose_and_run(join(tree, "nowhere.txt"), "key Command+O\nwait") && message_starts_with("cannot open "));
    CHECK(app.status_line.message_kind == MessageKind::Error && app.project_count == 2);

    // PathOpen: Finder, the Dock, a drop on the window.
    String dropped = join(tree, "dropped.txt");
    CHECK(test_file_write(dropped, string_literal("dropped\n")));
    PlatformEvent event = {};
    event.kind = PlatformEventKind::PathOpen;
    event.text = dropped;
    app_run_frame(&app, &event, 1);
    CHECK(run("wait") && active_file_is("dropped.txt") && document_is(string_literal("dropped\n")) &&
          app.project_count == 2);
    event.text = join(tree, "gone.txt");
    app_run_frame(&app, &event, 1);
    CHECK(run("wait") && message_starts_with("cannot open ") && active_file_is("dropped.txt"));
    String third = test_path(&files, "dropped directory");
    CHECK(mkdir(test_c_string(third), 0755) == 0);
    event.text = third;
    app_run_frame(&app, &event, 1);
    CHECK(run("wait") && app.project_count == 3 && string_equals(project_path(&app, app.active_project_index), third));
    app_end();
}

static void write_settings(const char *text) {
    String directory = {};
    CHECK(user_directory_path(UserDirectory::Settings, &files.arena, &directory) == FileResult::Ok);
    CHECK(string_starts_with(directory, files.user_directory));
    if (!string_starts_with(directory, files.user_directory)) return;
    CHECK(file_write_all(join(directory, "settings"), string_from_c_string(text)) == FileResult::Ok);
}

// A document goes on in the indentation its text has, when the settings ask for that.
static void test_indentation() {
    String paths[] = {join(tree, "two.txt"), join(tree, "tabs.txt"), join(tree, "flat.txt"), join(tree, "late.txt")};
    CHECK(test_file_write(paths[0], string_literal("a:\n  b:\n    c\n")));
    CHECK(test_file_write(paths[1], string_literal("a {\n\tb\n}\n")));
    CHECK(test_file_write(paths[2], string_literal("no\nindentation\n")));
    // Indentation that starts behind the sample is not looked for.
    StringBuilder late = string_builder_create(APP_DOCUMENT_SAMPLE_SIZE + 64, &files.arena);
    while (late.size < APP_DOCUMENT_SAMPLE_SIZE) string_builder_append(&late, string_literal("flat line\n"));
    string_builder_append(&late, string_literal("  indented\n  lines\n"));
    CHECK(test_file_write(paths[3], string_builder_string(&late)));
    app_begin(1000, 500, 1.0f, paths, 4);
    CHECK(active_file_is("late.txt") && status_has_item("4 spaces"));
    CHECK(run("key Control+Shift+Tab\nwait") && active_file_is("flat.txt") && status_has_item("4 spaces"));
    CHECK(run("key Tab\nkey Command+S\nwait") && test_file_equals(paths[2], string_literal("    no\nindentation\n")));
    CHECK(run("key Control+Shift+Tab\nwait") && active_file_is("tabs.txt") && status_has_item("tab characters"));
    CHECK(run("key Tab\nkey Command+S\nwait") && test_file_equals(paths[1], string_literal("\ta {\n\tb\n}\n")));
    CHECK(run("key Control+Shift+Tab\nwait") && active_file_is("two.txt") && status_has_item("2 spaces"));
    CHECK(run("key Tab\nkey Command+S\nwait") && test_file_equals(paths[0], string_literal("  a:\n  b:\n    c\n")));
    // A reload detects again.
    CHECK(test_file_write(paths[0], string_literal("a:\n\tb:\n\t\tc\n")));
    PlatformEvent focus = {};
    focus.kind = PlatformEventKind::WindowFocus;
    focus.is_focused = true;
    app_run_frame(&app, &focus, 1);
    CHECK(run("wait") && status_has_item("tab characters"));
    // A new document has the indentation of the settings.
    CHECK(run("key Command+N\nwait") && status_has_item("4 spaces"));
    app_end();

    write_settings("detect_indentation = false\nindent_width = 3\n");
    app_begin(1000, 500, 1.0f, paths, 2);
    CHECK(active_file_is("tabs.txt") && status_has_item("3 spaces") && message_is(""));
    CHECK(run("key Control+Shift+Tab\nwait") && active_file_is("two.txt") && status_has_item("3 spaces"));
    // Turned on while the documents are open, each gets the style that was found when it was loaded.
    write_settings("indent_width = 3\n");
    PlatformEvent change = {};
    change.kind = PlatformEventKind::DirectoryChange;
    change.watch_id = app.settings_watch_id;
    app_run_frame(&app, &change, 1);
    CHECK(run("wait") && status_has_item("tab characters") && run("key Control+Tab\nwait") &&
          status_has_item("tab characters"));
    app_end();
    write_settings("");
}

// What a document says once when it is loaded, and a document that must not be edited.
static void test_unusual_bytes() {
    String invalid = join(tree, "latin.txt");
    String unconverted = join(tree, "wide.txt");
    String plain = join(tree, "plain.txt");
    CHECK(test_file_write(invalid, string_literal("caf\xE9\n")) && test_file_write(plain, string_literal("plain\n")));
    // A UTF-16 byte order mark in front of an odd number of bytes: it cannot be converted.
    String wide_bytes = string_literal("\xFF\xFEh\x00i\x00\n");
    CHECK(test_file_write(unconverted, wide_bytes));
    app_begin(1000, 500, 1.0f, &invalid, 1);
    CHECK(message_is("latin.txt is not valid UTF-8: such bytes are shown as escapes and saved as they are"));
    CHECK(app.status_line.message_kind == MessageKind::Warning && !active_entry()->is_read_only);
    // Said once: neither a save nor a reload repeats it.
    CHECK(run("text x\nkey Command+S\nwait") && message_is("saved latin.txt") &&
          test_file_equals(invalid, string_literal("xcaf\xE9\n")));
    CHECK(app_open_path(&app, plain) && run("wait") && message_is("saved latin.txt"));

    CHECK(app_open_path(&app, unconverted) && run("wait") && active_entry()->is_read_only);
    CHECK(message_is("wide.txt is read-only: it starts with a byte order mark and is kept byte for byte"));
    save_frame("read_only_document_1x");
    AppDocument *entry = active_entry();
    uint64_t state_id = entry->document.state_id;
    CHECK(platform_write_clipboard_text(string_literal("pasted")) == ClipboardResult::Ok);
    const char *edits[] = {"text x",        "key Return",    "key Backspace", "key Delete",    "key Tab",
                           "key Command+V", "key Command+X", "key Command+/", "key Option+Up", "key Shift+Command+D"};
    for (const char *edit : edits) {
        status_line_set_message(&app, MessageKind::Information, {});
        CHECK(run("key Command+A") && run(edit) && run("wait"));
        CHECK(message_is("wide.txt is read-only: it starts with a byte order mark and is kept byte for byte"));
        CHECK(entry->document.state_id == state_id && !is_unsaved() && document_is(wide_bytes));
    }
    // Moving, selecting and copying work, and a save writes the same bytes.
    CHECK(run("key Command+A\nkey Command+C\nwait"));
    CHECK(run("key Command+Up\nkey Shift+Right\nkey Shift+Right\nwait") && status_has_item("2 bytes selected"));
    CHECK(run("key Command+S\nwait") && message_is("saved wide.txt") && test_file_equals(unconverted, wide_bytes));
    app_end();
}

int main() {
    app_tests_begin();
    tree = test_path(&files, "tree");
    CHECK(mkdir(test_c_string(tree), 0755) == 0);

    test_new_document();
    test_save_as();
    test_open_panel_and_events();
    test_indentation();
    test_unusual_bytes();

    test_files_end(&files);
    return test_finish("app_documents");
}
