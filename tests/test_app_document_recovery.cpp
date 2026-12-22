#include "test_app_document_recovery.h"

// Recovery files while the application runs: an unsaved document gets one after the stated
// delays, it holds the bytes of the document, and it goes when the document is no longer unsaved.

static String project;

static bool message_has_prefix(const char *prefix) {
    return string_starts_with(status_line_message(&app), string_from_c_string(prefix));
}

static String begin_with_file(const char *name, String text) {
    String path = join(project, name);
    CHECK(test_file_write(path, text));
    app_begin(900, 600, 1.0f, &path, 1);
    CHECK(active_file_is(name));
    return path;
}

static void test_text_left_alone_is_written_after_the_idle_delay() {
    begin_with_file("idle.txt", string_literal("saved line\n"));
    CHECK(run("text typed "));
    recovery_settle();
    CHECK(recovery_file_count() == 0);
    recovery_pass(DOCUMENT_RECOVERY_IDLE_NANOSECONDS / 2);
    CHECK(recovery_file_count() == 0);
    recovery_pass(DOCUMENT_RECOVERY_IDLE_NANOSECONDS / 2);
    CHECK(recovery_file_holds(string_literal("typed saved line\n")));
    CHECK(recovery_entry_count(".owner", nullptr) == 1 && recovery_entry_count(".partial", nullptr) == 0);
    String recovery_path = {};
    struct stat status;
    CHECK(recovery_entry_count(".unsaved", &recovery_path) == 1);
    CHECK(lstat(test_c_string(recovery_path), &status) == 0 && (status.st_mode & 07777) == 0600);
    CHECK(test_file_equals(join(project, "idle.txt"), string_literal("saved line\n")));

    // An idle editor with an unsaved document: nothing is due, nothing is written, nothing is drawn.
    FileIdentity identity = test_identity(recovery_path);
    uint64_t drawn_frame_count = app.drawn_frame_count;
    for (uint32_t round = 0; round < 20; round += 1) {
        app.headless_time_nanoseconds += 10 * DOCUMENT_RECOVERY_LATEST_NANOSECONDS;
        app_run_frame(&app, nullptr, 0);
        CHECK(app.jobs.started_count == 0 && app_wait_timeout_seconds(&app) < 0.0);
    }
    FileIdentity identity_now = test_identity(recovery_path);
    CHECK(test_identity_is_exactly(&identity, &identity_now) && app.drawn_frame_count == drawn_frame_count);

    // The next edit is held after the delay again, in the same file.
    CHECK(run("text more "));
    recovery_pass(DOCUMENT_RECOVERY_IDLE_NANOSECONDS);
    CHECK(recovery_file_holds(string_literal("typed more saved line\n")));
    app_end();
    // The application ended in order: nothing of it is left.
    CHECK(!test_path_exists(recovery_directory()));
}

static void test_typing_without_pause_is_written_after_the_latest_delay() {
    begin_with_file("typing.txt", string_literal("\n"));
    uint64_t start_nanoseconds = app.headless_time_nanoseconds;
    uint64_t step_nanoseconds = DOCUMENT_RECOVERY_IDLE_NANOSECONDS / 4;
    uint32_t written_step = 0;
    for (uint32_t step = 1; step <= 40 && written_step == 0; step += 1) {
        // A key every quarter of the idle delay: the document is never left alone for it.
        app.headless_time_nanoseconds += step_nanoseconds - APP_HEADLESS_FRAME_NANOSECONDS;
        CHECK(run("text x"));
        app_run_until_idle(&app);
        if (recovery_file_count() == 1) written_step = step;
    }
    uint64_t passed_nanoseconds = app.headless_time_nanoseconds - start_nanoseconds;
    CHECK(written_step > 0 && passed_nanoseconds >= DOCUMENT_RECOVERY_LATEST_NANOSECONDS);
    CHECK(passed_nanoseconds <= DOCUMENT_RECOVERY_LATEST_NANOSECONDS + 2 * step_nanoseconds);
    recovery_settle();
    String text = active_text();
    CHECK(text.size == written_step + 1);
    // What was written holds every key but the ones typed since its snapshot was taken.
    String recovery_path = {};
    CHECK(recovery_entry_count(".unsaved", &recovery_path) == 1);
    String bytes = test_file_bytes(&files, recovery_path);
    CHECK(bytes.size > 0 && bytes.data[bytes.size - 1] == '\n' && bytes.data[bytes.size - 2] == 'x');

    // And again, at the latest that long after the first key the file does not hold.
    FileIdentity identity = test_identity(recovery_path);
    start_nanoseconds = app.headless_time_nanoseconds;
    bool is_written_again = false;
    for (uint32_t step = 1; step <= 40 && !is_written_again; step += 1) {
        app.headless_time_nanoseconds += step_nanoseconds - APP_HEADLESS_FRAME_NANOSECONDS;
        CHECK(run("text y"));
        app_run_until_idle(&app);
        FileIdentity identity_now = test_identity(recovery_path);
        is_written_again = !test_identity_is_exactly(&identity, &identity_now);
    }
    passed_nanoseconds = app.headless_time_nanoseconds - start_nanoseconds;
    CHECK(is_written_again && passed_nanoseconds <= DOCUMENT_RECOVERY_LATEST_NANOSECONDS + 2 * step_nanoseconds);
    CHECK(passed_nanoseconds >= DOCUMENT_RECOVERY_LATEST_NANOSECONDS - 2 * step_nanoseconds);
    app_end();
}

static void test_recovery_file_goes_when_the_document_is_no_longer_unsaved() {
    String path = begin_with_file("gone.txt", string_literal("one\n"));

    // Saved.
    CHECK(run("text saved \nwait"));
    recovery_pass(DOCUMENT_RECOVERY_IDLE_NANOSECONDS);
    CHECK(recovery_file_count() == 1);
    CHECK(run("key Command+S\nwait"));
    recovery_settle();
    CHECK(recovery_file_count() == 0 && test_file_equals(path, string_literal("saved one\n")));

    // Undone back to the saved state, and unsaved again by a redo.
    CHECK(run("text undone \nwait"));
    recovery_pass(DOCUMENT_RECOVERY_IDLE_NANOSECONDS);
    CHECK(recovery_file_holds(string_literal("saved undone one\n")) && recovery_file_holds(active_text()));
    CHECK(run("key Command+Z\nwait"));
    CHECK(!app_document_is_unsaved(&app, active_document()));
    recovery_settle();
    CHECK(recovery_file_count() == 0);
    CHECK(run("key Shift+Command+Z\nwait"));
    recovery_pass(DOCUMENT_RECOVERY_IDLE_NANOSECONDS);
    CHECK(recovery_file_holds(string_literal("saved undone one\n")));

    // Reloaded from the file that another program wrote: "Reload" is an answer of the save.
    CHECK(test_file_write(path, string_literal("written by another program\n")));
    app_report_change(path);
    app_run_platform_frame(0.0);
    app_run_until_idle(&app);
    CHECK(run("key Command+S\nwait\nanswer Reload\nwait"));
    recovery_settle();
    CHECK(string_equals(active_text(), string_literal("written by another program\n")));
    CHECK(recovery_file_count() == 0);

    // Closed with "Discard".
    CHECK(run("text discarded \nwait"));
    recovery_pass(DOCUMENT_RECOVERY_IDLE_NANOSECONDS);
    CHECK(recovery_file_count() == 1);
    CHECK(run("key Command+W\nwait\nanswer Cancel\nwait"));
    recovery_settle();
    CHECK(recovery_file_count() == 1);
    CHECK(run("key Command+W\nwait\nanswer Discard\nwait"));
    recovery_settle();
    CHECK(recovery_file_count() == 0 && used_document_count() == 0);
    CHECK(test_file_equals(path, string_literal("written by another program\n")));

    // A document without a file has one too, and it goes with a quit the user went through.
    CHECK(run("key Command+N\nwait\ntext no file yet\nwait"));
    recovery_pass(DOCUMENT_RECOVERY_IDLE_NANOSECONDS);
    CHECK(recovery_file_holds(string_literal("no file yet")));
    PlatformEvent quit = {};
    quit.kind = PlatformEventKind::QuitRequest;
    app_run_frame(&app, &quit, 1);
    app_run_until_idle(&app);
    CHECK(run("answer Discard"));
    app_run_until_idle(&app);
    CHECK(app.should_quit);
    app_end();
    CHECK(!test_path_exists(recovery_directory()));
}

// A document that stops being unsaved while its recovery file is being written: wherever the
// write is at that moment, no recovery file is left afterwards.
// How many operations the write of a recovery file has: of one that another editor writes here,
// while no job of the application runs.
static uint64_t recovery_write_operation_count() {
    FileRecoveryOwner owner = {};
    CHECK(file_recovery_owner_open(&owner) == FileResult::Ok);
    Piece piece;
    DocumentSnapshot snapshot = test_snapshot_of_bytes(string_literal("text\n"), &piece);
    FileDocumentRecoveryRequest request = {};
    request.owner = &owner;
    request.id = 1;
    request.snapshot = &snapshot;
    CHECK(file_document_recovery_write(&request, nullptr) == FileResult::Ok);
    uint64_t operation_count = file_fault_operation_count.load();
    CHECK(file_document_recovery_remove(&owner, &request.id, 1) == FileResult::Ok);
    file_recovery_owner_close(&owner);
    return operation_count;
}

static void test_running_write_does_not_bring_the_file_back() {
    for (uint32_t round = 0; round < 2; round += 1) {
        begin_with_file("running.txt", string_literal("saved\n"));
        CHECK(run("text a\nwait"));
        recovery_pass(DOCUMENT_RECOVERY_IDLE_NANOSECONDS);
        CHECK(recovery_file_count() == 1);
        uint64_t operation_count = recovery_write_operation_count();
        CHECK(operation_count >= 8);

        int32_t arrived[2];
        int32_t go_on[2];
        ASSERT(pipe(arrived) == 0 && pipe(go_on) == 0);
        file_fault_wait_descriptors[0] = arrived[1];
        file_fault_wait_descriptors[1] = go_on[0];
        // Stopped at the first write of the text, when the partial file exists, and at its last
        // operation, when the new file is in place. Every job that writes a file stops there, the
        // one of the session too: each waits for a byte.
        file_fault = {FileFaultKind::Wait, round == 0 ? 5 : operation_count - 1};
        CHECK(run("text b"));
        String text = active_text();
        app.headless_time_nanoseconds += DOCUMENT_RECOVERY_IDLE_NANOSECONDS;
        app_run_frame(&app, nullptr, 0);
        CHECK(app.session.document_recovery.is_job_running);
        uint64_t wait_start = time_now_nanoseconds();
        bool has_arrived = false;
        while (!has_arrived && (double)(time_now_nanoseconds() - wait_start) < TEST_PATIENCE_SECONDS * 1.0e9) {
            has_arrived = round == 0 ? recovery_entry_count(".partial", nullptr) == 1 : recovery_file_holds(text);
            if (!has_arrived) usleep(1000);
        }
        CHECK(has_arrived);

        // Two undos reach the saved state while the job waits in the file system.
        CHECK(run("key Command+Z\nkey Command+Z"));
        CHECK(!app_document_is_unsaved(&app, active_document()));
        CHECK(app.session.document_recovery.is_job_running);
        // The frame that saw it took the file away, without a job: a kill now finds none.
        CHECK(recovery_file_count() == 0 && recovery_entry_count(".partial", nullptr) == 0);
        file_fault = {};
        uint8_t go_on_bytes[16] = {};
        CHECK(write(go_on[1], go_on_bytes, sizeof(go_on_bytes)) == (ssize_t)sizeof(go_on_bytes));
        recovery_settle();
        CHECK(!app.session.document_recovery.is_job_running);
        CHECK(recovery_file_count() == 0 && recovery_entry_count(".partial", nullptr) == 0);
        close(arrived[0]);
        close(arrived[1]);
        close(go_on[0]);
        close(go_on[1]);
        file_fault_wait_descriptors[0] = -1;
        file_fault_wait_descriptors[1] = -1;

        // The same document is protected again when it is edited again.
        CHECK(run("text c\nwait"));
        recovery_pass(DOCUMENT_RECOVERY_IDLE_NANOSECONDS);
        CHECK(recovery_file_holds(string_literal("csaved\n")));
        app_end();
        CHECK(!test_path_exists(recovery_directory()));
    }
}

// A save of the application has its record in the recovery directory while its temporary file
// exists, under the lock of this editor, and none when it has ended (file_save).
static void test_save_has_a_record_while_it_runs() {
    String path = begin_with_file("recorded.txt", string_literal("saved\n"));
    CHECK(run("text a\nwait"));
    CHECK(app.session.document_recovery.owner.id != 0 && recovery_entry_count(".save", nullptr) == 0);
    int32_t arrived[2];
    int32_t go_on[2];
    ASSERT(pipe(arrived) == 0 && pipe(go_on) == 0);
    file_fault_wait_descriptors[0] = arrived[1];
    file_fault_wait_descriptors[1] = go_on[0];
    // Stopped in the middle of its operations, when the temporary file is made and not yet in place.
    file_fault = {FileFaultKind::Wait, 12};
    CHECK(run("key Command+S"));
    String name = {};
    uint64_t wait_start = time_now_nanoseconds();
    while (test_directory_find(&files, project, ".cx-save-", &name) == 0 &&
           (double)(time_now_nanoseconds() - wait_start) < TEST_PATIENCE_SECONDS * 1.0e9) {
        usleep(1000);
    }
    CHECK(name.size > 0);
    String record_path = {};
    CHECK(recovery_entry_count(".save", &record_path) == 1);
    StringBuilder owner_digits = string_builder_create(32, &files.arena);
    string_builder_append_hexadecimal(&owner_digits, app.session.document_recovery.owner.id, 16);
    CHECK(string_starts_with(path_file_name(record_path), string_builder_string(&owner_digits)));
    struct stat status;
    CHECK(lstat(test_c_string(record_path), &status) == 0 && (status.st_mode & 07777) == 0600);
    // The record names the temporary file.
    String record = test_file_bytes(&files, record_path);
    CHECK(string_find(record, name, 0) != UINT64_MAX && string_find(record, path, 0) != UINT64_MAX);

    file_fault = {};
    uint8_t go_on_bytes[64] = {};
    CHECK(write(go_on[1], go_on_bytes, sizeof(go_on_bytes)) == (ssize_t)sizeof(go_on_bytes));
    app_run_until_idle(&app);
    recovery_settle();
    CHECK(message_is("saved recorded.txt") && test_file_equals(path, string_literal("asaved\n")));
    CHECK(recovery_entry_count(".save", nullptr) == 0 && test_directory_find(&files, project, ".cx-save-", &name) == 0);
    close(arrived[0]);
    close(arrived[1]);
    close(go_on[0]);
    close(go_on[1]);
    file_fault_wait_descriptors[0] = -1;
    file_fault_wait_descriptors[1] = -1;
    app_end();
    CHECK(!test_path_exists(recovery_directory()));
}

static void test_limits_refuse_visibly_once_per_document() {
    // A file that is loaded through a private copy is above the limit from the start.
    uint64_t large_size = DOCUMENT_RECOVERY_SIZE_LIMIT + 4096;
    uint8_t *large = memory_reserve(large_size);
    memset(large, 'a', large_size);
    for (uint64_t offset = 99; offset < large_size; offset += 100) large[offset] = '\n';
    String large_path = join(project, "large.txt");
    CHECK(test_file_write(large_path, {large, large_size}));
    memory_release(large, large_size);
    String small_path = join(project, "small.txt");
    String other_path = join(project, "other.txt");
    CHECK(test_file_write(small_path, string_literal("small\n")) && test_file_write(other_path, string_literal("other\n")));
    String paths[3] = {small_path, other_path, large_path};
    app_begin(900, 600, 1.0f, paths, 3);
    CHECK(active_file_is("large.txt"));

    // Said when the keys stop (app/document_recovery.h says why).
    CHECK(run("text x"));
    CHECK(!message_has_prefix("large.txt has no recovery file"));
    recovery_pass(DOCUMENT_RECOVERY_IDLE_NANOSECONDS);
    CHECK(message_is("large.txt has no recovery file (it is too large): a crash loses its unsaved text"));
    CHECK(app.status_line.message_kind == MessageKind::Warning);
    recovery_pass(DOCUMENT_RECOVERY_LATEST_NANOSECONDS);
    CHECK(recovery_file_count() == 0);
    // Once: the message that the next key takes away does not come back, also not after a save.
    CHECK(run("text y\nwait"));
    recovery_pass(DOCUMENT_RECOVERY_LATEST_NANOSECONDS);
    CHECK(!message_has_prefix("large.txt has no recovery file") && recovery_file_count() == 0);
    CHECK(run("key Command+Z\nkey Command+Z\nwait\ntext z\nwait"));
    CHECK(!message_has_prefix("large.txt has no recovery file"));
    CHECK(run("key Command+Z\nwait"));

    // All recovery files together: the second document would bring them above the limit.
    app.session.document_recovery.total_size_limit = 10;
    CHECK(run("key Control+Tab\nwait"));
    CHECK(active_file_is("small.txt"));
    CHECK(run("text 1\nwait"));
    recovery_pass(DOCUMENT_RECOVERY_IDLE_NANOSECONDS);
    CHECK(recovery_file_holds(string_literal("1small\n")));
    CHECK(app.session.document_recovery.total_size == 7);
    CHECK(run("key Control+Tab\nwait"));
    CHECK(active_file_is("other.txt"));
    CHECK(run("text 2"));
    recovery_pass(DOCUMENT_RECOVERY_IDLE_NANOSECONDS);
    CHECK(message_is("other.txt has no recovery file (all recovery files together would be too large): a crash loses its "
                     "unsaved text"));
    recovery_pass(DOCUMENT_RECOVERY_LATEST_NANOSECONDS);
    CHECK(recovery_file_count() == 1);
    CHECK(run("text 3\nwait"));
    CHECK(!message_has_prefix("other.txt has no recovery file"));
    // Room that the first document gives back is room for the second.
    CHECK(run("key Control+Shift+Tab\nwait\nkey Command+S\nwait"));
    recovery_pass(DOCUMENT_RECOVERY_LATEST_NANOSECONDS);
    CHECK(recovery_file_holds(string_literal("23other\n")));
    CHECK(app.session.document_recovery.total_size == 8);
    app_end();
    CHECK(!test_path_exists(recovery_directory()));
}

// A recovery file that cannot be written is a warning, once, and neither an edit nor a save is
// held up by it.
static void test_failed_write_is_a_warning_and_nothing_more() {
    String path = join(project, "failing.txt");
    CHECK(test_file_write(path, string_literal("saved\n")));
    app_forget_last_run();
    String state = test_user_path(&files, "state");
    mkdir(test_c_string(state), 0700);
    test_directory_remove(recovery_directory());
    CHECK(test_file_write(recovery_directory(), string_literal("in the way")));
    app_begin_again(900, 600, 1.0f, &path, 1);
    CHECK(run("text a\nwait"));
    recovery_pass(DOCUMENT_RECOVERY_IDLE_NANOSECONDS);
    CHECK(message_starts_with("failing.txt has no recovery file ("));
    CHECK(string_ends_with(status_line_message(&app), string_literal("): a crash loses its unsaved text")));
    CHECK(app.status_line.message_kind == MessageKind::Warning && !app.question.is_open);
    CHECK(run("text b\nwait"));
    CHECK(!message_has_prefix("failing.txt has no recovery file"));
    recovery_pass(DOCUMENT_RECOVERY_RETRY_NANOSECONDS);
    CHECK(!message_has_prefix("failing.txt has no recovery file"));
    CHECK(string_equals(active_text(), string_literal("absaved\n")));

    // The reason goes away: the next write succeeds without a word.
    CHECK(unlink(test_c_string(recovery_directory())) == 0);
    CHECK(run("text c\nwait"));
    recovery_pass(DOCUMENT_RECOVERY_RETRY_NANOSECONDS);
    CHECK(recovery_file_holds(string_literal("abcsaved\n")));
    CHECK(run("key Command+S\nwait"));
    CHECK(message_is("saved failing.txt") && test_file_equals(path, string_literal("abcsaved\n")));
    recovery_settle();
    CHECK(recovery_file_count() == 0);
    app_end();
}

// What the main loop thread does for one recovery file, and what an editor writes while a large
// document is edited without a pause.
static void test_cost_of_recovery_files() {
    // Large enough that the bound on the bytes per second is what spaces the writes: up to 32 MB
    // the four seconds of the latest write keep an editor below it by themselves.
    uint64_t size = 40ull << 20;
    uint8_t *bytes = memory_reserve(size);
    memset(bytes, 'b', size);
    for (uint64_t offset = 79; offset < size; offset += 80) bytes[offset] = '\n';
    String path = join(project, "edited.txt");
    CHECK(test_file_write(path, {bytes, size}));
    memory_release(bytes, size);
    app_begin(900, 600, 1.0f, &path, 1);

    // Typing without a pause for forty seconds of the application's time.
    uint64_t start_nanoseconds = app.headless_time_nanoseconds;
    uint64_t written_size = 0;
    uint64_t write_count = 0;
    uint64_t start_frame_nanoseconds = 0;
    FileIdentity identity = {};
    String recovery_path = {};
    while (app.headless_time_nanoseconds - start_nanoseconds < 40ull * 1000000000) {
        app.headless_time_nanoseconds += 100000000;
        bool was_running = app.session.document_recovery.is_job_running;
        uint64_t frame_start = test_thread_time_nanoseconds();
        CHECK(run("text k"));
        uint64_t frame_nanoseconds = test_thread_time_nanoseconds() - frame_start;
        if (!was_running && app.session.document_recovery.is_job_running) {
            start_frame_nanoseconds = maximum(start_frame_nanoseconds, frame_nanoseconds);
        }
        app_run_until_idle(&app);
        if (recovery_path.size == 0) recovery_entry_count(".unsaved", &recovery_path);
        if (recovery_path.size == 0) continue;
        FileIdentity identity_now = test_identity(recovery_path);
        if (test_identity_is_exactly(&identity, &identity_now)) continue;
        identity = identity_now;
        written_size += identity_now.size;
        write_count += 1;
    }
    double seconds = (double)(app.headless_time_nanoseconds - start_nanoseconds) / 1.0e9;
    double bytes_per_second = (double)written_size / seconds;
    printf("a document of %.0f MB edited without a pause for %.0f s: %llu recovery files, %.2f MB per second; the frame "
           "that starts a write: %.3f ms of the main loop thread at most\n",
           test_megabytes(size), seconds, (unsigned long long)write_count, bytes_per_second / (1024.0 * 1024.0),
           (double)start_frame_nanoseconds / 1.0e6);
    CHECK(write_count >= 6);
    CHECK(bytes_per_second <= (double)DOCUMENT_RECOVERY_BYTES_PER_SECOND * 1.05);
    CHECK(start_frame_nanoseconds < 2000000 || !test_is_time_judged());
    app_end();
}

int main() {
    app_tests_begin();
    project = files.directory;
    test_text_left_alone_is_written_after_the_idle_delay();
    test_typing_without_pause_is_written_after_the_latest_delay();
    test_recovery_file_goes_when_the_document_is_no_longer_unsaved();
    test_running_write_does_not_bring_the_file_back();
    test_save_has_a_record_while_it_runs();
    test_limits_refuse_visibly_once_per_document();
    test_failed_write_is_a_warning_and_nothing_more();
    test_cost_of_recovery_files();
    test_files_end(&files);
    return test_finish("app_document_recovery");
}
