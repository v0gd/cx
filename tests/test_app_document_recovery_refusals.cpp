#include "test_app_document_recovery.h"

// What a start says when a recovery file cannot go where its answer sends it: no project to
// restore in, a recovery file that is gone when "Restore" is answered, and a recovery directory
// that lets nothing be removed. In each case the user's files are left alone, the status line
// says what happened, and what it promises about the next start is what the next start does.

static String project;

static String write_file(const char *name, const char *text) {
    String path = join(project, name);
    CHECK(test_file_write(path, string_from_c_string(text)));
    return path;
}

static bool question_is_open_about(const char *name) {
    return app.question.is_open && question_mentions(name);
}

// A text without a file needs a project for its tab. A start without one says so and keeps the
// recovery file; the start after it, with a project, asks again and restores.
static void test_restore_without_a_project() {
    String path = write_file("anchor.txt", "saved\n");
    app_begin(900, 600, 1.0f, &path, 1);
    CHECK(run("key Command+N\nwait\ntext never saved anywhere\nwait"));
    recovery_pass(DOCUMENT_RECOVERY_IDLE_NANOSECONDS);
    CHECK(recovery_file_holds(string_literal("never saved anywhere")));
    app_kill();

    // The next start has no session to restore a project from and is given no path.
    unlink(test_c_string(test_user_path(&files, "state/session")));
    app_begin_again(900, 600, 1.0f, nullptr, 0);
    CHECK(app.project_count == 0);
    CHECK(question_is_open_about("A document without a file had unsaved text"));
    CHECK(run("answer Restore"));
    recovery_settle();
    CHECK(message_is("the unsaved text of a document without a file needs a project to be restored in: add one "
                     "(Shift+Command+O); the next start asks again"));
    CHECK(app.status_line.message_kind == MessageKind::Warning && !app.question.is_open);
    CHECK(used_document_count() == 0);
    CHECK(recovery_file_holds(string_literal("never saved anywhere")));
    // Also after an end in order: the editor has not taken the text into a document.
    app_end();
    CHECK(recovery_file_holds(string_literal("never saved anywhere")));

    app_begin_again(900, 600, 1.0f, &path, 1);
    CHECK(question_is_open_about("A document without a file had unsaved text"));
    CHECK(run("answer Restore"));
    recovery_settle();
    CHECK(active_file_is("untitled") && string_equals(active_text(), string_literal("never saved anywhere")));
    CHECK(test_file_equals(path, string_literal("saved\n")));
    app_end();
    CHECK(!test_path_exists(recovery_directory()));
}

// The recovery file goes away between the question and its answer: nothing is restored, nothing
// is opened or changed, and the status line says that the file is gone.
static void test_recovery_file_gone_before_the_answer() {
    String path = write_file("gone.txt", "saved\n");
    app_begin(900, 600, 1.0f, &path, 1);
    type_and_kill("text unsaved \nwait");
    app_begin_again(900, 600, 1.0f, &path, 1);
    CHECK(question_is_open_about("gone.txt"));
    String recovery_path = {};
    CHECK(recovery_entry_count(".unsaved", &recovery_path) == 1);
    CHECK(unlink(test_c_string(recovery_path)) == 0);
    CHECK(run("answer Restore"));
    recovery_settle();
    CHECK(message_is("the recovery file of gone.txt is gone: nothing was restored"));
    CHECK(app.status_line.message_kind == MessageKind::Warning && !app.question.is_open);
    CHECK(string_equals(active_text(), string_literal("saved\n")) && !app_document_is_unsaved(&app, active_document()));
    CHECK(test_file_equals(path, string_literal("saved\n")));
    app_end();
    CHECK(!test_path_exists(recovery_directory()));
}

// "Discard" in a recovery directory that lets nothing be removed: the status line says that the
// recovery file stays and that the next start offers it, and the next start does.
static void test_discard_that_cannot_remove_the_recovery_file() {
    String path = write_file("kept.txt", "saved\n");
    app_begin(900, 600, 1.0f, &path, 1);
    type_and_kill("text unsaved \nwait");
    app_begin_again(900, 600, 1.0f, &path, 1);
    CHECK(question_is_open_about("kept.txt"));
    CHECK(chmod(test_c_string(recovery_directory()), 0500) == 0);
    CHECK(run("answer Discard"));
    recovery_settle();
    CHECK(message_starts_with("a recovery file was not removed, and the next start offers it: "));
    CHECK(app.status_line.message_kind == MessageKind::Warning);
    CHECK(string_equals(active_text(), string_literal("saved\n")));
    app_end();
    CHECK(chmod(test_c_string(recovery_directory()), 0700) == 0);
    CHECK(recovery_file_holds(string_literal("unsaved saved\n")));

    app_begin_again(900, 600, 1.0f, &path, 1);
    CHECK(question_is_open_about("kept.txt"));
    CHECK(run("answer Discard"));
    recovery_settle();
    CHECK(message_is("discarded the unsaved text of kept.txt"));
    CHECK(recovery_file_count() == 0);
    app_end();
    CHECK(!test_path_exists(recovery_directory()));
    // Never again.
    app_begin_again(900, 600, 1.0f, &path, 1);
    CHECK(!app.question.is_open);
    app_end();
}

// A save in a recovery directory that lets nothing be removed is a save like any other; the
// recovery file that stays is said once, and the next start does not offer the text the file has.
static void test_save_that_cannot_remove_the_recovery_file() {
    String path = write_file("saved.txt", "saved\n");
    app_begin(900, 600, 1.0f, &path, 1);
    CHECK(run("text now \nwait"));
    recovery_pass(DOCUMENT_RECOVERY_IDLE_NANOSECONDS);
    CHECK(recovery_file_holds(string_literal("now saved\n")));
    CHECK(chmod(test_c_string(recovery_directory()), 0500) == 0);
    CHECK(run("key Command+S\nwait"));
    recovery_settle();
    CHECK(test_file_equals(path, string_literal("now saved\n")) && !app_document_is_unsaved(&app, active_document()));
    CHECK(message_starts_with("a recovery file was not removed, and the next start offers it: "));
    CHECK(app.status_line.message_kind == MessageKind::Warning);
    // The same failure again is not said again.
    CHECK(run("text and \nwait"));
    CHECK(run("key Command+S\nwait"));
    recovery_settle();
    CHECK(test_file_equals(path, string_literal("now and saved\n")));
    CHECK(message_is("saved saved.txt"));
    app_kill();
    CHECK(chmod(test_c_string(recovery_directory()), 0700) == 0);

    // What stayed holds an earlier text of the file: offered, as the status line said, and
    // restored beside the file, never over the text that was saved after it.
    app_begin_again(900, 600, 1.0f, &path, 1);
    CHECK(question_is_open_about("saved.txt"));
    CHECK(run("answer Restore"));
    recovery_settle();
    CHECK(message_is("saved.txt changed on disk: its unsaved text is in untitled"));
    CHECK(active_file_is("untitled") && string_equals(active_text(), string_literal("now saved\n")));
    CHECK(test_file_equals(path, string_literal("now and saved\n")));
    CHECK(run("key Command+W\nwait\nanswer Discard\nwait"));
    recovery_settle();
    app_end();
    CHECK(!test_path_exists(recovery_directory()));
}

// Writes `text` into the file without giving it another inode, and gives it the time `status`
// has: the file is then the one `status` describes as far as a FileIdentity tells.
static void put_back(String path, const char *text, const struct stat *status) {
    int32_t descriptor = open(test_c_string(path), O_WRONLY | O_TRUNC);
    CHECK(descriptor >= 0);
    String bytes = string_from_c_string(text);
    CHECK(write(descriptor, bytes.data, bytes.size) == (ssize_t)bytes.size);
    struct timespec times[2] = {status->st_atimespec, status->st_mtimespec};
    CHECK(futimens(descriptor, times) == 0);
    close(descriptor);
}

// The file is the one the recovered text was written against, but its document in the editor
// was loaded while the file held something else and has not been reloaded: the text is not laid
// over what that document holds.
static void test_document_that_holds_another_text_than_its_file() {
    String path = write_file("other.txt", "saved\n");
    struct stat written_against;
    CHECK(stat(test_c_string(path), &written_against) == 0);
    app_begin(900, 600, 1.0f, &path, 1);
    type_and_kill("text unsaved \nwait");

    put_back(path, "of another program\n", &written_against);
    struct stat changed;
    CHECK(stat(test_c_string(path), &changed) == 0 && changed.st_ino == written_against.st_ino);
    CHECK(changed.st_size != written_against.st_size);
    app_begin_again(900, 600, 1.0f, &path, 1);
    CHECK(question_is_open_about("other.txt"));
    CHECK(string_equals(active_text(), string_literal("of another program\n")));
    uint32_t file_document_index = active_document();
    put_back(path, "saved\n", &written_against);
    FileIdentity identity_now = test_identity(path);
    FileIdentity identity_then = {};
    identity_then.device = (uint64_t)(uint32_t)written_against.st_dev;
    identity_then.inode = written_against.st_ino;
    identity_then.size = (uint64_t)written_against.st_size;
    identity_then.modified_nanoseconds =
        (int64_t)written_against.st_mtimespec.tv_sec * 1000000000 + written_against.st_mtimespec.tv_nsec;
    identity_then.is_present = true;
    CHECK(file_identity_equals(&identity_now, &identity_then));

    CHECK(run("answer Restore"));
    recovery_settle();
    CHECK(message_is("other.txt changed on disk: its unsaved text is in untitled"));
    CHECK(active_file_is("untitled") && string_equals(active_text(), string_literal("unsaved saved\n")));
    const AppDocument *file_document = &app.documents[file_document_index];
    CHECK(file_document->is_used && !app_document_is_unsaved(&app, file_document_index));
    CHECK(string_equals(document_bytes(&file_document->document, &files.arena), string_literal("of another program\n")));
    CHECK(test_file_equals(path, string_literal("saved\n")));
    CHECK(run("key Command+W\nwait\nanswer Discard\nwait"));
    recovery_settle();
    app_end();
    CHECK(!test_path_exists(recovery_directory()));
}

int main() {
    app_tests_begin();
    project = files.directory;
    test_restore_without_a_project();
    test_document_that_holds_another_text_than_its_file();
    test_recovery_file_gone_before_the_answer();
    test_discard_that_cannot_remove_the_recovery_file();
    test_save_that_cannot_remove_the_recovery_file();
    test_files_end(&files);
    return test_finish("app_document_recovery_refusals");
}
