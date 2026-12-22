#include "test_app_document_recovery.h"

// What the start after a kill does with the recovery files it finds: it asks, and each answer
// does what it says, without ever writing to a file of the user.

static String project;

static String make_file(const char *name, const char *text) {
    String path = join(project, name);
    CHECK(test_file_write(path, string_from_c_string(text)));
    return path;
}

// An application that had `path` open with "typed " in front of its text, and was killed.
static void kill_with_typed_text(String path) {
    app_begin(900, 600, 1.0f, &path, 1);
    type_and_kill("text typed \nwait");
    CHECK(recovery_file_count() == 1);
}

static void start_again(String path) {
    app_begin_again(900, 600, 1.0f, &path, 1);
    recovery_settle();
}

static void test_restore_is_one_edit_of_the_unchanged_file() {
    String path = make_file("restore.txt", "saved\n");
    kill_with_typed_text(path);
    CHECK(test_file_equals(path, string_literal("saved\n")));

    start_again(path);
    CHECK(app.question.is_open && app.question.owner == QuestionOwner::Session);
    CHECK(question_mentions("restore.txt had unsaved text when an earlier run of cx ended without a quit."));
    CHECK(question_mentions("12 bytes") && question_mentions("Restore the text?"));
    // Nothing is applied unasked.
    CHECK(string_equals(active_text(), string_literal("saved\n")) && !app_document_is_unsaved(&app, active_document()));
    CHECK(recovery_file_count() == 1);

    CHECK(run("answer Restore"));
    recovery_settle();
    CHECK(!app.question.is_open && active_file_is("restore.txt"));
    CHECK(string_equals(active_text(), string_literal("typed saved\n")));
    CHECK(app_document_is_unsaved(&app, active_document()));
    CHECK(message_is("restored the unsaved text of restore.txt: undo takes it back"));
    CHECK(test_file_equals(path, string_literal("saved\n")));
    // The recovery file stays, as the one of this document now.
    CHECK(recovery_file_holds(string_literal("typed saved\n")));

    // One undo group: one undo is the text of the file, and the document is not unsaved then.
    CHECK(run("key Command+Z\nwait"));
    CHECK(string_equals(active_text(), string_literal("saved\n")) && !app_document_is_unsaved(&app, active_document()));
    recovery_settle();
    CHECK(recovery_file_count() == 0);
    CHECK(run("key Shift+Command+Z\nwait"));
    CHECK(string_equals(active_text(), string_literal("typed saved\n")) && app_document_is_unsaved(&app, active_document()));
    recovery_pass(DOCUMENT_RECOVERY_IDLE_NANOSECONDS);
    CHECK(recovery_file_holds(string_literal("typed saved\n")));

    // Saved by the ordinary rule: the file is what the document expects, so no question.
    CHECK(run("key Command+S\nwait"));
    recovery_settle();
    CHECK(!app.question.is_open && test_file_equals(path, string_literal("typed saved\n")));
    CHECK(recovery_file_count() == 0);
    app_end();
    CHECK(!test_path_exists(recovery_directory()));

    // And nothing is offered by the start after.
    start_again(path);
    CHECK(!app.question.is_open && message_is(""));
    app_end();
}

static void test_discard_and_later_do_what_they_say() {
    String path = make_file("answers.txt", "saved\n");
    kill_with_typed_text(path);

    // Later: everything stays, through an end in order too, and the next start asks again.
    start_again(path);
    CHECK(app.question.is_open);
    CHECK(run("answer Later"));
    recovery_settle();
    CHECK(!app.question.is_open && recovery_file_count() == 1);
    CHECK(string_equals(active_text(), string_literal("saved\n")));
    app_end();
    CHECK(recovery_file_count() == 1 && recovery_entry_count(".owner", nullptr) == 0);

    // A quit request is "later".
    start_again(path);
    CHECK(app.question.is_open);
    PlatformEvent quit = {};
    quit.kind = PlatformEventKind::QuitRequest;
    app_run_frame(&app, &quit, 1);
    app_run_until_idle(&app);
    CHECK(!app.question.is_open && app.should_quit);
    app_end();
    CHECK(recovery_file_holds(string_literal("typed saved\n")));

    // Escape is the last button.
    start_again(path);
    CHECK(app.question.is_open);
    CHECK(run("key Escape"));
    recovery_settle();
    CHECK(!app.question.is_open && recovery_file_count() == 1);
    app_end();

    // Discard: the recovery file is gone at once, the document and the file are what they were.
    start_again(path);
    CHECK(app.question.is_open);
    CHECK(run("answer Discard"));
    CHECK(recovery_file_count() == 0);
    recovery_settle();
    CHECK(message_is("discarded the unsaved text of answers.txt"));
    CHECK(string_equals(active_text(), string_literal("saved\n")) && !app_document_is_unsaved(&app, active_document()));
    CHECK(test_file_equals(path, string_literal("saved\n")));
    // A kill right after the answer: what was discarded is not offered again.
    app_kill();
    start_again(path);
    CHECK(!app.question.is_open && recovery_file_count() == 0);
    app_end();
}

// The text is in a recovery file at every moment between the first kill and the save.
static void test_second_kill_after_restore_loses_nothing() {
    String path = make_file("twice.txt", "saved\n");
    kill_with_typed_text(path);

    start_again(path);
    CHECK(run("answer Restore"));
    recovery_settle();
    CHECK(string_equals(active_text(), string_literal("typed saved\n")));
    // Killed at once, before the restored document wrote anything of its own.
    app_kill();
    CHECK(recovery_file_holds(string_literal("typed saved\n")));

    start_again(path);
    CHECK(app.question.is_open);
    CHECK(run("answer Restore"));
    recovery_settle();
    CHECK(string_equals(active_text(), string_literal("typed saved\n")));
    // Edited further and killed: the later text is what the next start offers.
    type_and_kill("text more \nwait");
    CHECK(recovery_file_holds(string_literal("more typed saved\n")));

    start_again(path);
    CHECK(app.question.is_open && question_mentions("twice.txt"));
    CHECK(run("answer Restore"));
    recovery_settle();
    CHECK(string_equals(active_text(), string_literal("more typed saved\n")));
    CHECK(run("key Command+Z\nwait"));
    CHECK(string_equals(active_text(), string_literal("saved\n")));
    CHECK(test_file_equals(path, string_literal("saved\n")));
    app_end();
    CHECK(!test_path_exists(recovery_directory()));
}

enum struct FileFate : uint8_t {
    Changed,
    Gone,
    Directory,
};

// The file is not what the text was written against: the text comes back as a document without
// a file, beside what is there, and the status line says why.
static void test_restore_beside_a_file_that_is_no_longer_the_same() {
    for (uint32_t fate_index = 0; fate_index < 3; fate_index += 1) {
        FileFate fate = (FileFate)fate_index;
        String path = make_file("beside.txt", "saved\n");
        kill_with_typed_text(path);
        const char *message = "";
        if (fate == FileFate::Changed) {
            CHECK(test_file_write(path, string_literal("written by another program\n")));
            message = "beside.txt changed on disk: its unsaved text is in untitled";
        } else {
            CHECK(unlink(test_c_string(path)) == 0);
            message = "beside.txt is gone from disk: its unsaved text is in untitled";
        }
        if (fate == FileFate::Directory) {
            CHECK(mkdir(test_c_string(path), 0755) == 0);
            message = "beside.txt is not a file any more: its unsaved text is in untitled";
        }

        app_begin_again(900, 600, 1.0f, &project, 1);
        recovery_settle();
        CHECK(app.question.is_open && question_mentions("beside.txt"));
        CHECK(run("answer Restore"));
        recovery_settle();
        CHECK(message_is(message));
        CHECK(active_file_is("untitled") && app.documents[active_document()].path_size == 0);
        CHECK(string_equals(active_text(), string_literal("typed saved\n")));
        CHECK(app_document_is_unsaved(&app, active_document()));
        // Undo does not make it saved: no file holds this text.
        CHECK(run("key Command+Z\nwait"));
        CHECK(app_document_is_unsaved(&app, active_document()));
        CHECK(recovery_file_holds(string_literal("typed saved\n")));
        if (fate == FileFate::Changed) {
            CHECK(test_file_equals(path, string_literal("written by another program\n")));
            // The tab of the file, which the session restored, shows the file.
            uint32_t file_document = app_document_find(&app, path);
            CHECK(file_document != INVALID_INDEX && !app_document_is_unsaved(&app, file_document));
            CHECK(string_equals(document_bytes(&app.documents[file_document].document, &files.arena),
                                string_literal("written by another program\n")));
        } else if (fate == FileFate::Gone) {
            CHECK(!test_path_exists(path));
        } else {
            CHECK(test_directory_entry_count(path) == 0);
        }
        // A second kill: the text is offered again, and restored beside again.
        app_kill();
        app_begin_again(900, 600, 1.0f, &project, 1);
        recovery_settle();
        CHECK(app.question.is_open);
        CHECK(run("answer Restore"));
        recovery_settle();
        CHECK(string_equals(active_text(), string_literal("typed saved\n")) &&
              app.documents[active_document()].path_size == 0);
        // Closed with "Discard": nothing is left.
        CHECK(run("key Command+W\nwait\nanswer Discard\nwait"));
        recovery_settle();
        CHECK(recovery_file_count() == 0);
        app_end();
        if (fate == FileFate::Directory) CHECK(rmdir(test_c_string(path)) == 0);
        unlink(test_c_string(path));
    }
}

static void test_document_without_a_file_is_restored_as_one() {
    app_begin(900, 600, 1.0f, &project, 1);
    CHECK(run("key Command+N\nwait"));
    type_and_kill("text never saved anywhere\nwait");
    CHECK(recovery_file_holds(string_literal("never saved anywhere")));

    app_begin_again(900, 600, 1.0f, &project, 1);
    recovery_settle();
    CHECK(app.question.is_open);
    CHECK(question_mentions("A document without a file had unsaved text when an earlier run of cx ended without a quit."));
    CHECK(run("answer Restore"));
    recovery_settle();
    CHECK(message_is("restored unsaved text without a file as untitled"));
    // Nothing went another way than the user asked: no warning.
    CHECK(app.status_line.message_kind == MessageKind::Information);
    CHECK(active_file_is("untitled") && string_equals(active_text(), string_literal("never saved anywhere")));
    CHECK(app_document_is_unsaved(&app, active_document()));
    CHECK(recovery_file_holds(string_literal("never saved anywhere")));
    app_end();
    CHECK(!test_path_exists(recovery_directory()));
}

// More unsaved documents than one start asks about: each start asks about its share, in turn,
// and every text comes back to its own file.
static void test_several_documents_and_more_than_one_start_asks_about() {
    constexpr uint32_t FILE_COUNT = SESSION_DOCUMENT_RECOVERY_LIMIT + 3;
    String directory = join(project, "many");
    CHECK(mkdir(test_c_string(directory), 0755) == 0);
    String paths[FILE_COUNT];
    char name[32];
    for (uint32_t index = 0; index < FILE_COUNT; index += 1) {
        snprintf(name, sizeof(name), "file %02u.txt", index);
        paths[index] = path_join(directory, string_from_c_string(name), &files.arena);
        snprintf(name, sizeof(name), "saved %02u\n", index);
        CHECK(test_file_write(paths[index], string_from_c_string(name)));
    }
    app_begin(900, 600, 1.0f, paths, FILE_COUNT);
    for (uint32_t index = 0; index < FILE_COUNT; index += 1) {
        CHECK(run("text unsaved \nwait\nkey Control+Tab\nwait"));
    }
    // One job at a time writes them, one after the other.
    for (uint32_t round = 0; round < 4 * FILE_COUNT && recovery_file_count() < FILE_COUNT; round += 1) {
        recovery_pass(DOCUMENT_RECOVERY_IDLE_NANOSECONDS);
    }
    CHECK(recovery_file_count() == FILE_COUNT);
    app_kill();

    uint32_t restored_count = 0;
    bool is_restored[FILE_COUNT] = {};
    for (uint32_t start = 0; start < 2; start += 1) {
        app_begin_again(900, 600, 1.0f, &directory, 1);
        recovery_settle();
        uint32_t question_count = 0;
        while (app.question.is_open && question_count < FILE_COUNT) {
            question_count += 1;
            CHECK(run("answer Restore"));
            recovery_settle();
            uint32_t document_index = active_document();
            String path = app_document_path(&app, document_index);
            for (uint32_t index = 0; index < FILE_COUNT; index += 1) {
                if (!string_equals(path, paths[index])) continue;
                snprintf(name, sizeof(name), "unsaved saved %02u\n", index);
                CHECK(!is_restored[index] && string_equals(active_text(), string_from_c_string(name)));
                is_restored[index] = true;
                restored_count += 1;
            }
        }
        if (start == 0) {
            CHECK(question_count == SESSION_DOCUMENT_RECOVERY_LIMIT);
            CHECK(message_is("more recovery files than one start asks about: the next start asks about the rest"));
            // Those of the restored documents and those that wait for the next start.
            CHECK(recovery_file_count() == FILE_COUNT);
        } else {
            CHECK(question_count == FILE_COUNT - SESSION_DOCUMENT_RECOVERY_LIMIT);
        }
        for (uint32_t tab = 0; tab < FILE_COUNT; tab += 1) {
            // Only what was restored is saved: a save of the others would change the files that
            // the recovery files of the next start were written against.
            if (app_document_is_unsaved(&app, active_document())) CHECK(run("key Command+S\nwait"));
            CHECK(run("key Control+Tab\nwait"));
        }
        recovery_settle();
        CHECK(recovery_file_count() == (start == 0 ? FILE_COUNT - SESSION_DOCUMENT_RECOVERY_LIMIT : 0));
        app_end();
    }
    CHECK(restored_count == FILE_COUNT && !test_path_exists(recovery_directory()));
    for (uint32_t index = 0; index < FILE_COUNT; index += 1) {
        snprintf(name, sizeof(name), "unsaved saved %02u\n", index);
        CHECK(test_file_equals(paths[index], string_from_c_string(name)));
    }
}

// Another editor over the same user directory, as the file module sees one: it holds its own lock.
static void test_two_editors_share_one_state_directory() {
    String path = make_file("shared.txt", "saved\n");
    app_begin(900, 600, 1.0f, &path, 1);
    CHECK(run("text typed \nwait"));
    recovery_pass(DOCUMENT_RECOVERY_IDLE_NANOSECONDS);
    CHECK(recovery_file_count() == 1 && recovery_entry_count(".owner", nullptr) == 1);

    // While this editor runs, another one that starts finds nothing to offer and removes nothing.
    FileRecoveryOwner other = {};
    FileSaveLeftovers leftovers = {};
    FileDocumentRecoveryList list = {};
    CHECK(file_recovery_owner_open(&other) == FileResult::Ok);
    CHECK(file_save_recover_leftovers(&files.arena, &leftovers, nullptr) == FileResult::Ok);
    CHECK(file_document_recovery_list(&other, 16, &files.arena, &list, nullptr) == FileResult::Ok);
    CHECK(list.recovery_count == 0 && list.set_aside_count == 0 && recovery_file_holds(string_literal("typed saved\n")));
    CHECK(recovery_entry_count(".owner", nullptr) == 2);
    // And this editor goes on writing its own while the other runs.
    CHECK(run("text more \nwait"));
    recovery_pass(DOCUMENT_RECOVERY_IDLE_NANOSECONDS);
    CHECK(recovery_file_holds(string_literal("typed more saved\n")));

    // It dies: the other one, which runs, takes what it left. An editor that starts now is
    // offered nothing, for as long as the other runs.
    app_kill();
    CHECK(file_document_recovery_list(&other, 16, &files.arena, &list, nullptr) == FileResult::Ok);
    CHECK(list.recovery_count == 1 && string_equals(list.recoveries[0].path, path));
    start_again(path);
    CHECK(!app.question.is_open && message_is("") && recovery_file_count() == 1);
    // Its own unsaved text has its own recovery file beside the one of the other.
    CHECK(run("text mine \nwait"));
    recovery_pass(DOCUMENT_RECOVERY_IDLE_NANOSECONDS);
    CHECK(recovery_file_count() == 2);
    app_end();
    CHECK(recovery_file_count() == 1 && test_path_exists(list.recoveries[0].recovery_path));

    // The other dies too: the next start is offered the text once.
    file_recovery_owner_abandon(&other);
    start_again(path);
    CHECK(app.question.is_open && question_mentions("shared.txt"));
    CHECK(run("answer Restore"));
    recovery_settle();
    CHECK(!app.question.is_open && string_equals(active_text(), string_literal("typed more saved\n")));
    app_end();
    CHECK(!test_path_exists(recovery_directory()));
}

// Text that is no text any more is never shown: it is set aside, said, and kept.
static void test_damaged_recovery_file_is_set_aside_and_said() {
    String path = make_file("damaged.txt", "saved\n");
    String unused = test_user_path(&files, "state/recovery/unused");
    for (uint32_t round = 0; round < 2; round += 1) {
        kill_with_typed_text(path);
        String recovery_path = {};
        CHECK(recovery_entry_count(".unsaved", &recovery_path) == 1);
        String bytes = test_file_bytes(&files, recovery_path);
        uint8_t *damaged = arena_allocate_array<uint8_t>(&files.arena, bytes.size);
        memcpy(damaged, bytes.data, bytes.size);
        damaged[bytes.size - 3] ^= 1;
        if (round == 0) {
            // Damaged before the start looks.
            CHECK(test_file_write(recovery_path, {damaged, bytes.size}));
            start_again(path);
            CHECK(!app.question.is_open);
            CHECK(message_starts_with("1 recovery file cannot be read and was set aside in "));
            CHECK(string_ends_with(status_line_message(&app), string_literal("/state/recovery/unused")));
            CHECK(app.status_line.message_kind == MessageKind::Warning);
        } else {
            // Damaged between the question and the answer.
            start_again(path);
            CHECK(app.question.is_open);
            CHECK(recovery_entry_count(".unsaved", &recovery_path) == 1);
            CHECK(test_file_write(recovery_path, {damaged, bytes.size}));
            CHECK(run("answer Restore"));
            recovery_settle();
            CHECK(message_starts_with("the recovery file of damaged.txt cannot be read as text and was set aside in "));
        }
        CHECK(string_equals(active_text(), string_literal("saved\n")) && !app_document_is_unsaved(&app, active_document()));
        CHECK(recovery_file_count() == 0 && test_directory_entry_count(unused) == 1);
        app_end();
        // Kept: an end in order does not remove what was set aside.
        CHECK(test_directory_entry_count(unused) == 1);
        test_directory_remove(recovery_directory());
    }
}

// The kill came between a save and the removal of the recovery file: the text is in the file,
// and nothing is offered.
static void test_text_that_the_file_holds_is_not_offered() {
    String path = make_file("held.txt", "saved\n");
    kill_with_typed_text(path);
    CHECK(test_file_write(path, string_literal("typed saved\n")));
    start_again(path);
    CHECK(!app.question.is_open && message_is("") && recovery_file_count() == 0);
    CHECK(string_equals(active_text(), string_literal("typed saved\n")) &&
          !app_document_is_unsaved(&app, active_document()));
    app_end();
}

// A recovery directory that is none: the start says so, asks nothing, and goes on.
static void test_start_with_a_hostile_recovery_directory() {
    String path = make_file("hostile.txt", "saved\n");
    app_forget_last_run();
    mkdir(test_c_string(test_user_path(&files, "state")), 0700);
    String elsewhere = join(project, "elsewhere");
    CHECK(mkdir(test_c_string(elsewhere), 0755) == 0);
    for (uint32_t round = 0; round < 2; round += 1) {
        if (round == 0) CHECK(test_file_write(recovery_directory(), string_literal("in the way")));
        if (round == 1) CHECK(symlink(test_c_string(elsewhere), test_c_string(recovery_directory())) == 0);
        uint64_t start_nanoseconds = test_thread_time_nanoseconds();
        app_begin_again(900, 600, 1.0f, &path, 1);
        recovery_settle();
        CHECK(test_thread_time_nanoseconds() - start_nanoseconds < 2000000000);
        CHECK(!app.question.is_open);
        CHECK(message_starts_with("recovery files of unsaved documents were not looked for: "));
        CHECK(run("text a\nwait\nkey Command+S\nwait"));
        CHECK(message_is("saved hostile.txt"));
        app_end();
        CHECK(test_directory_entry_count(elsewhere) == 0);
        CHECK(unlink(test_c_string(recovery_directory())) == 0);
    }
}

// A recovery file as an editor that died left it for `path`, written against the file as it is.
static void leave_recovery_file(String path, uint64_t id, String text) {
    FileRecoveryOwner owner = {};
    CHECK(file_recovery_owner_open(&owner) == FileResult::Ok);
    Piece piece;
    DocumentSnapshot snapshot = test_snapshot_of_bytes(text, &piece);
    FileDocumentRecoveryRequest request = {};
    request.owner = &owner;
    request.id = id;
    request.path = path;
    request.expected_identity = test_identity(path);
    request.snapshot = &snapshot;
    CHECK(file_document_recovery_write(&request, nullptr) == FileResult::Ok);
    file_recovery_owner_abandon(&owner);
}

// Text that one edit may not hold, and text for a document that has other unsaved text by now:
// both come back as documents without a file, and the document of the file is left as it is.
static void test_restore_beside_a_document_that_cannot_take_the_text() {
    String path = make_file("taken.txt", "saved\n");
    app_forget_last_run();
    uint64_t large_size = SESSION_RESTORE_EDIT_SIZE_LIMIT + 1;
    uint8_t *large = memory_reserve(large_size);
    memset(large, 'x', large_size);
    for (uint64_t offset = 99; offset < large_size; offset += 100) large[offset] = '\n';
    leave_recovery_file(path, 1, {large, large_size});
    app_begin_again(900, 600, 1.0f, &path, 1);
    recovery_settle();
    CHECK(app.question.is_open && question_mentions("taken.txt") && question_mentions(" MB, written "));
    CHECK(run("answer Restore"));
    recovery_settle();
    CHECK(message_is("taken.txt takes no edit above 8 MB: its unsaved text is in untitled"));
    CHECK(app.status_line.message_kind == MessageKind::Warning);
    uint32_t untitled_document = active_document();
    CHECK(app.documents[untitled_document].path_size == 0 && app.documents[untitled_document].document.size == large_size);
    CHECK(app_document_is_unsaved(&app, untitled_document));
    uint32_t file_document = app_document_find(&app, path);
    CHECK(file_document != INVALID_INDEX && file_document != untitled_document &&
          !app_document_is_unsaved(&app, file_document));
    CHECK(recovery_file_count() == 1);
    CHECK(run("key Command+W\nwait\nanswer Discard\nwait"));
    recovery_settle();
    CHECK(recovery_file_count() == 0);
    app_end();
    memory_release(large, large_size);

    // Two recovery files of one file, as two editors that died left them: the first goes into
    // the document, the second finds it unsaved.
    leave_recovery_file(path, 1, string_literal("first saved\n"));
    leave_recovery_file(path, 2, string_literal("second saved\n"));
    app_begin_again(900, 600, 1.0f, &path, 1);
    recovery_settle();
    CHECK(app.question.is_open && run("answer Restore"));
    recovery_settle();
    CHECK(app.question.is_open && message_is("restored the unsaved text of taken.txt: undo takes it back"));
    String first_text = string_copy(active_text(), &files.arena);
    CHECK(app_document_find(&app, path) == active_document());
    CHECK(run("answer Restore"));
    recovery_settle();
    CHECK(!app.question.is_open && message_is("taken.txt has other unsaved text: its unsaved text is in untitled"));
    CHECK(app.documents[active_document()].path_size == 0);
    String second_text = active_text();
    CHECK(!string_equals(first_text, second_text));
    CHECK(string_equals(first_text, string_literal("first saved\n")) ||
          string_equals(first_text, string_literal("second saved\n")));
    CHECK(string_equals(second_text, string_literal("first saved\n")) ||
          string_equals(second_text, string_literal("second saved\n")));
    CHECK(string_equals(document_bytes(&app.documents[app_document_find(&app, path)].document, &files.arena), first_text));
    CHECK(recovery_file_count() == 2 && test_file_equals(path, string_literal("saved\n")));
    app_end();
    CHECK(!test_path_exists(recovery_directory()));
}

// A save is killed at each of its steps (a process of its own, with the lock of an editor); the
// start after it leaves no temporary file behind, and when the temporary file held all the text
// and the file does not, the text is offered like any unsaved text.
static void test_killed_save_is_offered_or_cleaned_up() {
    String path = make_file("killed save.txt", "saved\n");
    String new_text = string_literal("the text that the save was writing\n");
    uint32_t offered_count = 0;
    uint32_t removed_count = 0;
    for (uint64_t operation_index = 0; operation_index < 64; operation_index += 1) {
        CHECK(test_file_write(path, string_literal("saved\n")));
        FileIdentity identity = test_identity(path);
        Piece piece;
        DocumentSnapshot snapshot = test_snapshot_of_bytes(new_text, &piece);
        FileSaveRequest request = test_save_request(path, &snapshot, identity);
        fflush(stdout);
        fflush(stderr);
        pid_t child = fork();
        ASSERT(child >= 0);
        if (child == 0) {
            FileRecoveryOwner owner = {};
            if (file_recovery_owner_open(&owner) != FileResult::Ok) _exit(99);
            request.recovery_owner_id = owner.id;
            file_fault = {FileFaultKind::Exit, operation_index};
            FileSaveOutcome outcome;
            _exit(100 + (int32_t)file_save(&request, &outcome, nullptr));
        }
        TestChildOutcome outcome = test_child_wait(child);
        if (!outcome.is_killed) {
            CHECK(outcome.exit_code == 100 + (int32_t)FileResult::Ok && operation_index >= 8);
            break;
        }
        String name = {};
        bool had_temporary_file = test_directory_find(&files, project, ".cx-save-", &name) > 0;
        bool is_saved = test_file_equals(path, new_text);

        app_begin_again(900, 600, 1.0f, &path, 1);
        recovery_settle();
        CHECK(test_directory_find(&files, project, ".cx-save-", &name) == 0);
        CHECK(recovery_entry_count(".save", nullptr) == 0);
        if (app.question.is_open) {
            CHECK(had_temporary_file && !is_saved);
            CHECK(question_mentions("killed save.txt had unsaved text when an earlier run of cx ended without a quit."));
            CHECK(test_file_equals(path, string_literal("saved\n")));
            CHECK(run("answer Restore"));
            recovery_settle();
            CHECK(string_equals(active_text(), new_text) && app_document_is_unsaved(&app, active_document()));
            CHECK(test_file_equals(path, string_literal("saved\n")));
            CHECK(run("key Command+Z\nwait"));
            CHECK(string_equals(active_text(), string_literal("saved\n")));
            offered_count += 1;
        } else {
            CHECK(message_is(""));
            CHECK(is_saved || test_file_equals(path, string_literal("saved\n")));
            CHECK(string_equals(active_text(), is_saved ? new_text : string_literal("saved\n")));
            removed_count += had_temporary_file ? 1 : 0;
        }
        app_end();
        CHECK(!test_path_exists(recovery_directory()));
    }
    CHECK(offered_count >= 1 && removed_count >= 3);
}

int main() {
    app_tests_begin();
    project = files.directory;
    test_restore_is_one_edit_of_the_unchanged_file();
    test_discard_and_later_do_what_they_say();
    test_second_kill_after_restore_loses_nothing();
    test_restore_beside_a_file_that_is_no_longer_the_same();
    test_document_without_a_file_is_restored_as_one();
    test_several_documents_and_more_than_one_start_asks_about();
    test_two_editors_share_one_state_directory();
    test_damaged_recovery_file_is_set_aside_and_said();
    test_text_that_the_file_holds_is_not_offered();
    test_start_with_a_hostile_recovery_directory();
    test_restore_beside_a_document_that_cannot_take_the_text();
    test_killed_save_is_offered_or_cleaned_up();
    test_files_end(&files);
    return test_finish("app_document_recovery_start");
}
