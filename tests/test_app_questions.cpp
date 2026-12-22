#include <cstdio>
#include <cstdlib>
#include <sys/acl.h>
#include <sys/xattr.h>

#include "app/app.h"
#include "app/script.h"
#include "app_test_helpers.h"

static String tree;

static bool ask(uint32_t topic, uint32_t button_count, uint32_t default_button_index) {
    QuestionOptions options = {};
    options.owner = QuestionOwner::FindStrip;
    options.topic = topic;
    options.text = string_literal("notes-for-the-meeting.txt has unsaved changes. Save them before the tab is closed? "
                                  "What is not saved is lost.");
    options.button_labels[0] = string_literal("Save");
    options.button_labels[1] = button_count == 3 ? string_literal("Discard") : string_literal("Cancel");
    options.button_labels[2] = string_literal("Cancel");
    options.button_count = button_count;
    options.default_button_index = default_button_index;
    return question_open(&app, &options);
}

static bool answer_is(uint32_t expected_topic, uint32_t expected_button_index) {
    uint32_t topic = 0;
    uint32_t button_index = 0;
    if (question_take_answer(&app, QuestionOwner::Core, &topic, &button_index)) return false;
    if (!question_take_answer(&app, QuestionOwner::FindStrip, &topic, &button_index)) return false;
    return topic == expected_topic && button_index == expected_button_index &&
           !question_take_answer(&app, QuestionOwner::FindStrip, &topic, &button_index);
}

static void test_question_popup() {
    String paths[] = {join(tree, "one.txt")};
    app_begin(1200, 600, 2.0f, paths, 1);
    uint32_t document_index = active_document();
    const Document *document = &app.documents[document_index].document;
    uint64_t state_id = document->state_id;
    uint32_t topic = 0;
    uint32_t button_index = 0;
    CHECK(!question_take_answer(&app, QuestionOwner::FindStrip, &topic, &button_index));
    CHECK(question_open_topic(&app, QuestionOwner::FindStrip) == INVALID_INDEX);

    // Keys: Return is the default button, Escape the last one, a letter the button it begins.
    CHECK(ask(7, 3, 0) && app.focus == Focus::Question && !ask(8, 3, 0));
    CHECK(question_open_topic(&app, QuestionOwner::FindStrip) == 7);
    CHECK(question_open_topic(&app, QuestionOwner::Core) == INVALID_INDEX);
    // Everything else is swallowed: no text reaches the document and no command runs.
    CHECK(run("text x\nkey Command+B\nkey Command+W\nkey Left\nwait") && document->state_id == state_id);
    CHECK(app.is_side_panel_visible && app_active_tab(&app) != INVALID_INDEX && app.question.is_open);
    save_frame("question_2x");
    CHECK(run("key Return\nwait") && !app.question.is_open && app.focus == Focus::EditorArea);
    // An answer that was not taken keeps the next question from opening.
    CHECK(!ask(8, 3, 0) && answer_is(7, 0));
    CHECK(ask(8, 3, 2) && run("key Return\nwait") && answer_is(8, 2));
    CHECK(ask(9, 3, 0) && run("key Escape\nwait") && answer_is(9, 2));
    CHECK(ask(10, 2, 0) && run("key Escape\nwait") && answer_is(10, 1));
    CHECK(ask(11, 3, 0) && run("text d\nwait") && answer_is(11, 1));
    CHECK(ask(12, 3, 0) && run("text S\nwait") && answer_is(12, 0));
    CHECK(ask(13, 3, 0) && run("text q\ntext sc\nkey Command+S\nkey Command+Return\nwait") && app.question.is_open);
    PlatformEvent key = {};
    key.kind = PlatformEventKind::KeyPress;
    key.key = Key::C;
    app_run_frame(&app, &key, 1);
    CHECK(answer_is(13, 2));

    // The `answer` step of a script, and a press on a button.
    CHECK(ask(14, 3, 0) && run_fails_with("answer Overwrite", "line 1: no open question has the button: Overwrite"));
    CHECK(run("answer Discard") && answer_is(14, 1));
    CHECK(ask(15, 3, 0));
    press_item(ui_id(string_literal("question button"), 2), PointerButton::Left);
    CHECK(answer_is(15, 2));
    // Nothing underneath reacts to the pointer, and a press beside the popup changes nothing.
    CHECK(ask(16, 3, 0) && run("wait"));
    float x = 0.0f;
    float y = 0.0f;
    CHECK(!item_center(ui_id(string_literal("tab"), app_active_tab(&app)), &x, &y) || true);
    CHECK(run("move 30 590\npress 30 590\nrelease 30 590\nwait") && app.question.is_open);
    send(PlatformEventKind::PointerMove, app.layout.tab_strip.x + 20.0f, app.layout.tab_strip.y + 10.0f,
         PointerButton::Left);
    send(PlatformEventKind::PointerPress, app.layout.tab_strip.x + 20.0f, app.layout.tab_strip.y + 10.0f,
         PointerButton::Middle);
    app_run_until_idle(&app);
    CHECK(app.question.is_open && app_active_tab(&app) != INVALID_INDEX);
    question_close(&app, QuestionOwner::Core);
    CHECK(app.question.is_open);
    question_close(&app, QuestionOwner::FindStrip);
    CHECK(!app.question.is_open && app.focus == Focus::EditorArea);
    CHECK(!question_take_answer(&app, QuestionOwner::FindStrip, &topic, &button_index));
    CHECK(run("text y\nwait") && document->state_id != state_id);
    app_end();
}

// The popup at scale 1 in a narrow window and in the light theme.
static void test_question_pictures() {
    String paths[] = {join(tree, "one.txt")};
    app_begin(420, 300, 1.0f, paths, 1);
    CHECK(ask(1, 3, 0) && run("wait"));
    save_frame("question_narrow_1x");
    CHECK(!app.draw_list.is_truncated && app.draw_list.clip_depth == 0);
    CHECK(run("answer Cancel") && answer_is(1, 2));
    CHECK(run("resize 60 40\nwait") && ask(2, 3, 0) && run("wait\nkey Escape\nwait") && answer_is(2, 2));
    app_end();
}

static bool asks(DocumentQuestion question) {
    return app.question.is_open && question_open_topic(&app, QuestionOwner::Core) == (uint32_t)question;
}

static bool mode_is(String path, uint32_t mode) {
    struct stat status;
    return stat(test_c_string(path), &status) == 0 && (status.st_mode & 07777) == mode;
}

// A save that finds another file than it expected asks: overwrite, reload, cancel.
static void test_save_changed_on_disk() {
    String path = join(tree, "changed.txt");
    CHECK(test_file_write(path, string_literal("first\n")));
    String paths[] = {path};
    app_begin(1200, 600, 2.0f, paths, 1);
    uint32_t document_index = active_document();
    const AppDocument *entry = &app.documents[document_index];
    CHECK(run("text mine \nwait") && app_document_is_unsaved(&app, document_index));
    CHECK(test_file_write(path, string_literal("written by another program\n")));
    CHECK(run("key Command+S\nwait") && asks(DocumentQuestion::ChangedOnDisk));
    CHECK(app.asked_document_index == document_index && entry->save_job_index == INVALID_INDEX);
    save_frame("question_changed_on_disk_2x");
    // Cancel is the default: Return changes neither the file nor the document.
    CHECK(run("key Return\nwait") && !app.question.is_open && message_is("changed.txt was not saved"));
    CHECK(test_file_equals(path, string_literal("written by another program\n")));
    CHECK(app_document_is_unsaved(&app, document_index) && !entry->should_overwrite_changed_file);
    CHECK(run("key Command+S\nwait") && asks(DocumentQuestion::ChangedOnDisk) && run("key Escape\nwait"));
    CHECK(test_file_equals(path, string_literal("written by another program\n")));
    CHECK(run("key Command+S\nwait\nanswer Overwrite\nwait") && message_is("saved changed.txt"));
    CHECK(test_file_equals(path, string_literal("mine first\n")) && !app_document_is_unsaved(&app, document_index));
    CHECK(!entry->should_overwrite_changed_file && entry->pending_question == DocumentQuestion::None);
    // The allowance was for that one save: the next change on disk is asked about again.
    CHECK(run("text more \nwait") && test_file_write(path, string_literal("and again\n")));
    CHECK(run("key Command+S\nwait") && asks(DocumentQuestion::ChangedOnDisk) && run("text o\nwait"));
    CHECK(test_file_equals(path, string_literal("mine more first\n")));

    // A file that is gone is written again without a question.
    CHECK(run("text x\nwait") && unlink(test_c_string(path)) == 0);
    CHECK(run("key Command+S\nwait") && !app.question.is_open && message_is("saved changed.txt"));
    CHECK(test_file_equals(path, string_literal("mine more xfirst\n")) && !app_document_is_unsaved(&app, document_index));
    app_end();
}

// A read-only file asks (replace, cancel); one that changed as well asks twice.
static void test_save_read_only() {
    String path = join(tree, "locked.txt");
    CHECK(test_file_write(path, string_literal("locked\n")) && chmod(test_c_string(path), 0444) == 0);
    String paths[] = {path};
    app_begin(1200, 600, 2.0f, paths, 1);
    uint32_t document_index = active_document();
    CHECK(app.documents[document_index].content.is_read_only);
    CHECK(run("text a\nkey Command+S\nwait") && asks(DocumentQuestion::ReadOnlyFile));
    save_frame("question_read_only_2x");
    CHECK(run("answer Cancel\nwait") && test_file_equals(path, string_literal("locked\n")) && mode_is(path, 0444));
    CHECK(app_document_is_unsaved(&app, document_index) && message_is("locked.txt was not saved"));
    CHECK(run("key Command+S\nwait") && asks(DocumentQuestion::ReadOnlyFile) && run("key Return\nwait"));
    CHECK(test_file_equals(path, string_literal("alocked\n")) && mode_is(path, 0444));
    CHECK(message_is("saved locked.txt") && !app_document_is_unsaved(&app, document_index));

    CHECK(run("text b\nwait") && chmod(test_c_string(path), 0644) == 0);
    CHECK(test_file_write(path, string_literal("changed and locked\n")) && chmod(test_c_string(path), 0400) == 0);
    CHECK(run("key Command+S\nwait") && asks(DocumentQuestion::ChangedOnDisk) && run("answer Overwrite\nwait"));
    CHECK(asks(DocumentQuestion::ReadOnlyFile) && test_file_equals(path, string_literal("changed and locked\n")));
    CHECK(run("answer Replace\nwait") && test_file_equals(path, string_literal("ablocked\n")) && mode_is(path, 0400));
    // Cancelled at the second question, nothing of the first answer stays.
    CHECK(run("text c\nwait") && chmod(test_c_string(path), 0644) == 0);
    CHECK(test_file_write(path, string_literal("once more\n")) && chmod(test_c_string(path), 0400) == 0);
    CHECK(run("key Command+S\nwait\nanswer Overwrite\nwait") && asks(DocumentQuestion::ReadOnlyFile));
    CHECK(run("answer Cancel\nwait") && test_file_equals(path, string_literal("once more\n")));
    CHECK(!app.documents[document_index].should_overwrite_changed_file);
    CHECK(run("key Command+S\nwait") && asks(DocumentQuestion::ChangedOnDisk) && run("key Escape\nwait"));
    CHECK(chmod(test_c_string(path), 0644) == 0);
    app_end();
}

static bool question_is(const char *expected) {
    String text = {app.question.text, app.question.text_size};
    bool is_expected = app.question.is_open && string_equals(text, string_from_c_string(expected));
    if (!is_expected) fprintf(stderr, "the question says: %.*s\n", (int)text.size, (const char *)text.data);
    return is_expected;
}

static bool has_attribute(String path) {
    return getxattr(test_c_string(path), "cx.test", nullptr, 0, 0, 0) == 3;
}

static bool has_access_control_list(String path) {
    acl_t list = acl_get_file(test_c_string(path), ACL_TYPE_EXTENDED);
    acl_entry_t entry = nullptr;
    bool has_entry = list != nullptr && acl_get_entry(list, ACL_FIRST_ENTRY, &entry) == 0;
    if (list != nullptr) acl_free(list);
    return has_entry;
}

// What the question about a read-only file says goes by what the process may do with the file,
// and what it says the file loses is what the file loses (file/file.h): a file that may be
// neither read nor written loses its extended attributes and its access control list, a file
// that may be read keeps both, and a file that may be written is not asked about.
static void test_read_only_question_text() {
    const uint32_t modes[4] = {0000, 0200, 0400, 0444};
    for (uint32_t index = 0; index < 4; index += 1) {
        String path = join(tree, "kept.txt");
        CHECK(test_file_write(path, string_literal("kept\n")));
        CHECK(setxattr(test_c_string(path), "cx.test", "one", 3, 0, 0) == 0);
        test_command_run_with_path(&files, "/bin/chmod +a 'everyone deny execute'", path);
        CHECK(has_attribute(path) && has_access_control_list(path));
        String paths[] = {path};
        app_begin(1200, 600, 2.0f, paths, 1);
        CHECK(run("text a\nwait") && chmod(test_c_string(path), (mode_t)modes[index]) == 0);
        CHECK(run("key Command+S\nwait"));
        if (modes[index] == 0200) {
            CHECK(!app.question.is_open);
        } else if (modes[index] == 0000) {
            CHECK(question_is("kept.txt is a read-only file that cannot be read either, so it would lose its extended "
                              "attributes and its access control list. Replace it with this document all the same?"));
            save_frame("question_read_only_unreadable_2x");
            CHECK(run("answer Replace\nwait"));
        } else {
            CHECK(question_is("kept.txt is a read-only file. Replace it with this document all the same?"));
            CHECK(run("answer Replace\nwait"));
        }
        CHECK(message_is("saved kept.txt") && mode_is(path, modes[index]));
        app_end();
        CHECK(chmod(test_c_string(path), 0644) == 0 && test_file_equals(path, string_literal("akept\n")));
        bool is_kept = modes[index] != 0000;
        CHECK(has_attribute(path) == is_kept && has_access_control_list(path) == is_kept);
        CHECK(unlink(test_c_string(path)) == 0);
    }
}

// A file with a second name can only be rewritten in place, which is asked; a rewrite that does
// not finish names the recovery file.
static void test_save_in_place() {
    String path = join(tree, "linked.txt");
    String link_path = join(tree, "linked-second-name.txt");
    CHECK(test_file_write(path, string_literal("linked\n")));
    String paths[] = {path};
    app_begin(1200, 600, 2.0f, paths, 1);
    uint32_t document_index = active_document();
    CHECK(link(test_c_string(path), test_c_string(link_path)) == 0);
    CHECK(run("text a\nkey Command+S\nwait") && asks(DocumentQuestion::InPlaceRewrite));
    save_frame("question_in_place_2x");
    CHECK(run("key Return\nwait") && message_is("linked.txt was not saved"));
    CHECK(test_file_equals(path, string_literal("linked\n")) && app_document_is_unsaved(&app, document_index));
    CHECK(run("key Command+S\nwait\nanswer Rewrite in place\nwait") && message_is("saved linked.txt"));
    CHECK(test_file_equals(path, string_literal("alinked\n")) && test_file_equals(link_path, string_literal("alinked\n")));
    CHECK(!app_document_is_unsaved(&app, document_index));
    uint64_t operation_count = file_fault_operation_count.load();
    CHECK(operation_count > 5);

    // Going back from the last operation of a rewrite: the first failure that is not survived is
    // one of those that overwrite, cut and sync the file.
    bool is_incomplete = false;
    for (uint64_t back = 1; back < operation_count && !is_incomplete; back += 1) {
        CHECK(run("text b\nkey Command+S\nwait") && asks(DocumentQuestion::InPlaceRewrite));
        file_fault = {FileFaultKind::Fail, operation_count - back};
        CHECK(run("answer Rewrite in place\nwait"));
        file_fault = {};
        is_incomplete = string_starts_with(status_line_message(&app), string_literal("linked.txt is damaged on disk"));
    }
    CHECK(is_incomplete && app.status_line.message_kind == MessageKind::Error);
    String message = status_line_message(&app);
    uint64_t recovery_offset = string_find(message, string_literal("/state/recovery/"), 0);
    CHECK(recovery_offset != INVALID_OFFSET && string_ends_with(message, string_literal(".content")));
    CHECK(app_document_is_unsaved(&app, document_index));
    // The recovery file holds what was being saved.
    uint64_t path_offset = string_find(message, files.user_directory, 0);
    CHECK(path_offset != INVALID_OFFSET);
    String recovery_path = string_copy(string_slice(message, path_offset, message.size), &files.arena);
    CHECK(test_file_equals(recovery_path, document_bytes(&app.documents[document_index].document, &files.arena)));
    // The popup says the same and has one button.
    CHECK(asks(DocumentQuestion::RewriteIncomplete) && app.question.button_count == 1);
    save_frame("question_rewrite_incomplete_2x");
    CHECK(run("key Return\nwait") && !app.question.is_open && app_document_is_unsaved(&app, document_index));
    app_end();
}

static void send_quit_request() {
    PlatformEvent quit = {};
    quit.kind = PlatformEventKind::QuitRequest;
    app_run_frame(&app, &quit, 1);
}

static bool closing_asks_about(const char *name) {
    return asks(DocumentQuestion::CloseUnsaved) && app.asked_document_index != INVALID_INDEX &&
           string_equals(app_document_name(&app, app.asked_document_index), string_from_c_string(name)) &&
           active_document() == app.asked_document_index;
}

// The last tab of an unsaved document asks before it closes: save, discard, cancel.
static void test_close_tab() {
    String path = join(tree, "closed.txt");
    String other_path = join(tree, "other.txt");
    CHECK(test_file_write(path, string_literal("closed\n")) && test_file_write(other_path, string_literal("other\n")));
    String paths[] = {path, other_path};
    app_begin(1200, 600, 2.0f, paths, 2);
    CHECK(run("key Control+Tab\ntext a\nkey Control+Tab\nwait") && active_file_is("other.txt"));
    uint32_t tab_index = app.projects[app.active_project_index].tab_indices[0];
    uint32_t document_index = app.tabs[tab_index].document_index;
    // Closing a tab that is not shown brings it to the front for the question.
    CHECK(!tab_close(&app, tab_index) && run("wait") && closing_asks_about("closed.txt"));
    save_frame("question_close_unsaved_2x");
    CHECK(run("key Escape\nwait") && app.tabs[tab_index].is_used && app.closing.kind == ClosingKind::None);
    CHECK(app_document_is_unsaved(&app, document_index) && test_file_equals(path, string_literal("closed\n")));
    CHECK(run("key Command+W\nwait") && closing_asks_about("closed.txt") && run("answer Discard\nwait"));
    CHECK(!app.tabs[tab_index].is_used && !app.documents[document_index].is_used && active_file_is("other.txt"));
    CHECK(test_file_equals(path, string_literal("closed\n")) && app.closing.kind == ClosingKind::None);

    CHECK(app_open_path(&app, path) && run("wait\ntext b\nkey Command+W\nwait") && closing_asks_about("closed.txt"));
    CHECK(run("key Return\nwait") && !app.question.is_open && used_document_count() == 1 && active_file_is("other.txt"));
    CHECK(test_file_equals(path, string_literal("bclosed\n")) && app.closing.kind == ClosingKind::None);

    // The close button and a middle press ask as well.
    CHECK(app_open_path(&app, path) && run("wait\ntext c\nwait"));
    tab_index = app_active_tab(&app);
    press_item(ui_id(string_literal("strip button close"), ui_id(string_literal("tab"), tab_index)), PointerButton::Left);
    CHECK(closing_asks_about("closed.txt") && run("answer Cancel\nwait") && app.tabs[tab_index].is_used);
    CHECK(run("move 600 500\nwait"));
    press_item(ui_id(string_literal("tab"), tab_index), PointerButton::Middle);
    CHECK(closing_asks_about("closed.txt") && run("text d\nwait") && !app.tabs[tab_index].is_used);
    CHECK(test_file_equals(path, string_literal("bclosed\n")));

    // A save that the closing started and that asks itself: "cancel" there keeps the tab.
    CHECK(app_open_path(&app, path) && run("wait\ntext e\nwait"));
    tab_index = app_active_tab(&app);
    CHECK(test_file_write(path, string_literal("changed behind the editor\n")));
    CHECK(run("key Command+W\nwait\nanswer Save\nwait") && asks(DocumentQuestion::ChangedOnDisk));
    CHECK(app.closing.kind == ClosingKind::Tab && run("answer Cancel\nwait"));
    CHECK(app.tabs[tab_index].is_used && app.closing.kind == ClosingKind::None && !app.question.is_open);
    CHECK(test_file_equals(path, string_literal("changed behind the editor\n")));
    CHECK(run("key Command+W\nwait\nanswer Save\nwait\nanswer Overwrite\nwait") && !app.tabs[tab_index].is_used);
    CHECK(test_file_equals(path, string_literal("ebclosed\n")) && app.closing.kind == ClosingKind::None);

    // A document that is edited again while its save runs is asked about again.
    CHECK(app_open_path(&app, path) && run("wait\ntext f\nkey Command+W\nwait"));
    tab_index = app_active_tab(&app);
    CHECK(run("answer Save") && run("text g"));
    CHECK(run("wait") && closing_asks_about("closed.txt") && test_file_equals(path, string_literal("febclosed\n")));
    CHECK(run("answer Discard\nwait") && !app.tabs[tab_index].is_used);
    app_end();
}

static void test_close_project_and_quit() {
    String second = test_path(&files, "second");
    CHECK(mkdir(test_c_string(second), 0755) == 0);
    String paths[] = {join(tree, "p1.txt"), join(tree, "p2.txt"), join(second, "q1.txt")};
    for (String path : paths) CHECK(test_file_write(path, string_literal("x\n")));
    app_begin(1200, 600, 2.0f, paths, 3);
    uint32_t first_project = app.project_order[0];
    uint32_t second_project = app.project_order[1];
    // p1.txt is shown by both projects, so closing the first one loses nothing of it.
    CHECK(tab_open(&app, second_project, paths[0]) != INVALID_INDEX && run("key Command+1\nwait"));
    CHECK(active_file_is("p2.txt") && run("text a\nkey Control+Tab\ntext b\nwait") && active_file_is("p1.txt"));
    press_item(ui_id(string_literal("strip button close"), ui_id(string_literal("project"), first_project)),
               PointerButton::Left);
    CHECK(closing_asks_about("p2.txt") && app.closing.kind == ClosingKind::Project);
    CHECK(run("answer Cancel\nwait") && app.project_count == 2 && app.projects[first_project].tab_count == 2);
    CHECK(!project_close(&app, first_project) && run("wait\nanswer Save\nwait") && app.project_count == 1);
    CHECK(test_file_equals(paths[1], string_literal("ax\n")) && test_file_equals(paths[0], string_literal("x\n")));
    CHECK(used_document_count() == 2 && app.active_project_index == second_project);

    // Quitting asks about every unsaved document, one after the other.
    CHECK(run("key Control+Tab\nwait") && active_file_is("q1.txt") && run("text c\nwait"));
    send_quit_request();
    CHECK(app.closing.kind == ClosingKind::Quit && asks(DocumentQuestion::CloseUnsaved) && !app.should_quit);
    save_frame("question_quit_2x");
    // A second request and a tab that is closed meanwhile do not disturb the first.
    send_quit_request();
    CHECK(asks(DocumentQuestion::CloseUnsaved));
    uint32_t first_asked = app.asked_document_index;
    CHECK(run("answer Discard\nwait") && asks(DocumentQuestion::CloseUnsaved) && app.asked_document_index != first_asked);
    CHECK(run("answer Cancel\nwait") && !app.should_quit && app.closing.kind == ClosingKind::None);
    CHECK(!app.documents[first_asked].is_discard_allowed && app_document_is_unsaved(&app, first_asked));
    send_quit_request();
    CHECK(closing_asks_about("p1.txt") && run("answer Save\nwait") && closing_asks_about("q1.txt"));
    CHECK(test_file_equals(paths[0], string_literal("bx\n")));
    CHECK(run("answer Discard\nwait") && app.should_quit && test_file_equals(paths[2], string_literal("x\n")));
    app_end();

    // A save that fails cancels the quit; with nothing unsaved the quit is immediate.
    String locked = join(second, "q1.txt");
    app_begin(1200, 600, 2.0f, &locked, 1);
    CHECK(run("text z\nwait") && test_file_write(locked, string_literal("changed\n")));
    send_quit_request();
    CHECK(run("answer Save\nwait") && asks(DocumentQuestion::ChangedOnDisk) && run("answer Cancel\nwait"));
    CHECK(!app.should_quit && app.closing.kind == ClosingKind::None && app_wait_timeout_seconds(&app) < 0.0);
    send_quit_request();
    CHECK(run("answer Save\nwait\nanswer Overwrite\nwait") && app.should_quit);
    CHECK(test_file_equals(locked, string_literal("zx\n")));
    app_end();
    app_begin(1200, 600, 2.0f, &locked, 1);
    send_quit_request();
    CHECK(app.should_quit && !app.question.is_open);
    app_end();
    // A quit while a save runs waits for the save and asks nothing.
    app_begin(1200, 600, 2.0f, &locked, 1);
    CHECK(run("text q\nkey Command+S") && app.documents[active_document()].save_job_index != INVALID_INDEX);
    send_quit_request();
    CHECK(!app.should_quit && app.closing.kind == ClosingKind::Quit && !app.question.is_open);
    CHECK(run("wait") && app.should_quit && !app.question.is_open && test_file_equals(locked, string_literal("qzx\n")));
    app_end();
}

int main() {
    app_tests_begin();
    tree = test_path(&files, "tree");
    CHECK(mkdir(test_c_string(tree), 0755) == 0);
    CHECK(test_file_write(join(tree, "one.txt"), string_literal("one\ntwo\nthree\n")));

    test_question_popup();
    test_question_pictures();
    test_save_changed_on_disk();
    test_save_read_only();
    test_read_only_question_text();
    test_save_in_place();
    test_close_tab();
    test_close_project_and_quit();

    test_files_end(&files);
    return test_finish("app_questions");
}
