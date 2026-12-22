#include "file/file_internal.h"
#include "test_app_document_recovery.h"

// The job that writes a recovery file against what the main loop thread does meanwhile: a
// document that stops being unsaved at each step of the write, the job of the start that is
// still reading, and a document that is undone to its saved state and edited again.

static String project;

static String begin_with_file(const char *name, String text) {
    String path = join(project, name);
    CHECK(test_file_write(path, text));
    app_begin(900, 600, 1.0f, &path, 1);
    CHECK(active_file_is(name));
    return path;
}

static bool message_contains(const char *text) {
    return string_find(status_line_message(&app), string_from_c_string(text), 0) != UINT64_MAX;
}

// The operations of one file_document_recovery_write of a text of one transfer.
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

struct HeldJobs {
    int32_t arrived[2];
    int32_t go_on[2];
};

// From now on every job that counts file operations stops before its operation `operation_index`
// and before each later one, until held_jobs_release.
static void held_jobs_begin(HeldJobs *held, uint64_t operation_index) {
    ASSERT(pipe(held->arrived) == 0 && pipe(held->go_on) == 0);
    file_fault_wait_descriptors[0] = held->arrived[1];
    file_fault_wait_descriptors[1] = held->go_on[0];
    file_fault = {FileFaultKind::Wait, operation_index};
}

static void held_jobs_release(HeldJobs *held) {
    file_fault = {};
    uint8_t bytes[256] = {};
    CHECK(write(held->go_on[1], bytes, sizeof(bytes)) == (ssize_t)sizeof(bytes));
}

static void held_jobs_end(HeldJobs *held) {
    close(held->arrived[0]);
    close(held->arrived[1]);
    close(held->go_on[0]);
    close(held->go_on[1]);
    file_fault_wait_descriptors[0] = -1;
    file_fault_wait_descriptors[1] = -1;
}

// Whether the partial file of the one write that runs is there, and with `should_have_record`,
// whether its record is written, which is the last write before the sync.
static bool partial_file_is_written(bool should_have_record) {
    String partial_path = {};
    if (recovery_entry_count(".partial", &partial_path) != 1) return false;
    if (!should_have_record) return true;
    String bytes = test_file_bytes(&files, partial_path);
    return bytes.data != nullptr && string_starts_with(bytes, string_literal("cx unsaved text\n"));
}

// A document that is undone to its saved state while the job that writes its recovery file is at
// one of its last steps, past its last look at the cancel request: the job finds its partial
// file gone, or puts the file in place after its names were taken away. Neither is a failure to
// tell the user about, neither holds up the next recovery file, and no file is left.
static void test_document_no_longer_unsaved_during_the_last_steps_of_a_write() {
    // The last four operations of a write: the record, the sync, the rename, the sync of the directory.
    for (uint32_t step = 1; step <= 4; step += 1) {
        String path = begin_with_file("steps.txt", string_literal("saved\n"));
        uint64_t operation_count = recovery_write_operation_count();
        CHECK(operation_count >= 8);
        CHECK(run("text a\nwait"));
        recovery_pass(DOCUMENT_RECOVERY_IDLE_NANOSECONDS);
        CHECK(recovery_file_count() == 1);
        app_run_until_idle(&app);

        HeldJobs held;
        held_jobs_begin(&held, operation_count - step);
        CHECK(run("text b"));
        app.headless_time_nanoseconds += DOCUMENT_RECOVERY_IDLE_NANOSECONDS;
        app_run_frame(&app, nullptr, 0);
        CHECK(app.session.document_recovery.is_job_running);
        uint64_t wait_start = time_now_nanoseconds();
        bool has_arrived = false;
        while (!has_arrived && (double)(time_now_nanoseconds() - wait_start) < TEST_PATIENCE_SECONDS * 1.0e9) {
            has_arrived = step == 1 ? recovery_file_holds(string_literal("absaved\n")) : partial_file_is_written(step < 4);
            if (!has_arrived) usleep(1000);
        }
        CHECK(has_arrived);

        CHECK(run("key Command+Z\nkey Command+Z"));
        CHECK(!app_document_is_unsaved(&app, active_document()));
        CHECK(app.session.document_recovery.is_job_running);
        CHECK(recovery_file_count() == 0 && recovery_entry_count(".partial", nullptr) == 0);
        held_jobs_release(&held);
        recovery_settle();
        held_jobs_end(&held);

        CHECK(!app.session.document_recovery.is_job_running);
        CHECK(recovery_file_count() == 0 && recovery_entry_count(".partial", nullptr) == 0);
        if (message_contains("recover") || message_contains("crash")) {
            String message = status_line_message(&app);
            printf("step %u: \"%.*s\"\n", step, (int)message.size, (const char *)message.data);
        }
        CHECK(!message_contains("recover") && !message_contains("crash"));
        CHECK(app.session.document_recovery.retry_nanoseconds <= app.headless_time_nanoseconds);
        CHECK(test_file_equals(path, string_literal("saved\n")));

        // The next edit is protected after the idle delay, not after the delay of a failed write.
        CHECK(run("text c\nwait"));
        recovery_pass(DOCUMENT_RECOVERY_IDLE_NANOSECONDS);
        CHECK(recovery_file_holds(string_literal("csaved\n")));
        app_end();
        CHECK(!test_path_exists(recovery_directory()));
    }
}

// Kills an editor of its own, in a child process, at the last operation of a save of `new_text`
// to `path` that leaves the complete temporary file beside the file, which keeps its text.
static void leave_complete_temporary_file(String path, String new_text) {
    String old_text = test_file_bytes(&files, path);
    uint64_t found_operation_index = UINT64_MAX;
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        for (uint64_t operation_index = pass == 0 ? 0 : found_operation_index; operation_index < 64; operation_index += 1) {
            String name = {};
            while (test_directory_find(&files, project, ".cx-save-", &name) > 0)
                unlink(test_c_string(join(project, test_c_string(name))));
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
            bool is_left = outcome.is_killed && test_directory_find(&files, project, ".cx-save-", &name) == 1 &&
                           test_file_equals(join(project, test_c_string(name)), new_text) &&
                           test_file_equals(path, old_text);
            if (pass == 1) {
                CHECK(is_left);
                return;
            }
            if (is_left) found_operation_index = operation_index;
            if (!outcome.is_killed) {
                CHECK(test_file_write(path, old_text));
                break;
            }
            // Only the last pass leaves its record behind.
            test_directory_empty(recovery_directory());
        }
        CHECK(found_operation_index != UINT64_MAX);
    }
}

// app_begin_again without its wait for the jobs of the start.
static void begin_again_without_waiting(const String *path) {
    app_require_test_user_directory();
    platform_test_silence_watches(true);
    PlatformOptions platform_options = {};
    platform_options.is_headless = true;
    platform_options.headless_width = 900;
    platform_options.headless_height = 600;
    platform_options.headless_scale_factor = 1.0f;
    CHECK(platform_create(&platform_options));
    AppOptions options = {};
    options.is_headless = true;
    options.headless_width = 900;
    options.headless_height = 600;
    options.headless_scale_factor = 1.0f;
    options.paths[0] = *path;
    options.path_count = 1;
    app_create(&app, &options);
}

// The job of a start can take long: it reads every recovery file an editor left and turns what
// killed saves left into recovery files. A document that is edited meanwhile gets its recovery
// file after the stated delay all the same, once this editor has its owner.
static void test_recovery_file_is_written_while_the_job_of_the_start_runs() {
    String path = join(project, "start.txt");
    CHECK(test_file_write(path, string_literal("saved\n")));
    String other_path = join(project, "killed save.txt");
    CHECK(test_file_write(other_path, string_literal("old\n")));
    uint64_t operation_count = recovery_write_operation_count();
    test_directory_empty(recovery_directory());
    leave_complete_temporary_file(other_path, string_literal("the text that the save was writing\n"));
    CHECK(recovery_entry_count(".save", nullptr) == 1);

    // The job of the start stops where it writes the recovery file of the killed save.
    HeldJobs held;
    held_jobs_begin(&held, operation_count - 3);
    begin_again_without_waiting(&path);
    uint64_t wait_start = time_now_nanoseconds();
    bool is_ready = false;
    while (!is_ready && (double)(time_now_nanoseconds() - wait_start) < TEST_PATIENCE_SECONDS * 1.0e9) {
        app_run_frame(&app, nullptr, 0);
        usleep(1000);
        uint32_t document_index = active_document();
        is_ready =
            partial_file_is_written(true) && document_index != INVALID_INDEX && app.documents[document_index].is_loaded;
    }
    CHECK(is_ready);
    CHECK(app.session.start_job_index != INVALID_INDEX && app.session.document_recovery.owner.id != 0);
    CHECK(active_file_is("start.txt") && app.documents[active_document()].is_loaded);

    CHECK(run("text typed while the start reads "));
    app.headless_time_nanoseconds += DOCUMENT_RECOVERY_IDLE_NANOSECONDS;
    app_run_frame(&app, nullptr, 0);
    CHECK(app.session.start_job_index != INVALID_INDEX);
    CHECK(app.session.document_recovery.is_job_running && app.session.document_recovery.is_writing);

    held_jobs_release(&held);
    recovery_settle();
    held_jobs_end(&held);
    CHECK(app.session.start_job_index == INVALID_INDEX);
    // The recovery file of the document that was typed into, and the one the killed save became.
    CHECK(recovery_file_count() == 2 && recovery_entry_count(".save", nullptr) == 0);
    CHECK(question_mentions("killed save.txt had unsaved text"));
    CHECK(run("answer Discard"));
    recovery_settle();
    CHECK(recovery_file_holds(string_literal("typed while the start reads saved\n")));
    CHECK(test_file_equals(path, string_literal("saved\n")) && test_file_equals(other_path, string_literal("old\n")));
    app_end();
    CHECK(!test_path_exists(recovery_directory()));
}

// The bound on the bytes written per second holds for a document that goes back to its saved
// state between two edits as well: an edit, a pause, an undo, and the next edit, again and again.
static void test_edit_and_undo_keep_the_bound_of_bytes_per_second() {
    uint64_t size = 24ull << 20;
    uint8_t *bytes = memory_reserve(size);
    memset(bytes, 'b', size);
    for (uint64_t offset = 79; offset < size; offset += 80) bytes[offset] = '\n';
    String path = join(project, "undone.txt");
    CHECK(test_file_write(path, {bytes, size}));
    memory_release(bytes, size);
    app_begin(900, 600, 1.0f, &path, 1);

    uint64_t start_nanoseconds = app.headless_time_nanoseconds;
    uint64_t written_size = 0;
    uint64_t write_count = 0;
    uint64_t longest_unheld_nanoseconds = 0;
    while (app.headless_time_nanoseconds - start_nanoseconds < 40ull * 1000000000) {
        CHECK(run("text k"));
        uint64_t edit_nanoseconds = app.headless_time_nanoseconds;
        // Left alone until its recovery file is there, as long as that takes.
        String recovery_path = {};
        while (recovery_entry_count(".unsaved", &recovery_path) == 0 &&
               app.headless_time_nanoseconds - edit_nanoseconds < 20ull * 1000000000) {
            app.headless_time_nanoseconds += 100000000;
            app_run_frame(&app, nullptr, 0);
            app_run_until_idle(&app);
        }
        CHECK(recovery_entry_count(".unsaved", &recovery_path) == 1);
        longest_unheld_nanoseconds = maximum(longest_unheld_nanoseconds, app.headless_time_nanoseconds - edit_nanoseconds);
        written_size += test_identity(recovery_path).size;
        write_count += 1;
        CHECK(run("key Command+Z"));
        CHECK(!app_document_is_unsaved(&app, active_document()));
        recovery_settle();
        CHECK(recovery_file_count() == 0);
    }
    double seconds = (double)(app.headless_time_nanoseconds - start_nanoseconds) / 1.0e9;
    double bytes_per_second = (double)written_size / seconds;
    printf("a document of %.0f MB edited, left alone and undone for %.0f s: %llu recovery files, %.2f MB per second, "
           "an edit without a recovery file for %.1f s at most\n",
           test_megabytes(size), seconds, (unsigned long long)write_count, bytes_per_second / (1024.0 * 1024.0),
           (double)longest_unheld_nanoseconds / 1.0e9);
    CHECK(write_count >= 5);
    CHECK(bytes_per_second <= (double)DOCUMENT_RECOVERY_BYTES_PER_SECOND * 1.05);
    // The stated loss: the latest delay, or the time the bound asks for between two writes.
    double interval_seconds = (double)size / (double)DOCUMENT_RECOVERY_BYTES_PER_SECOND;
    CHECK((double)longest_unheld_nanoseconds / 1.0e9 <= maximum(interval_seconds, 4.0) + 0.5);
    app_end();
}

int main() {
    app_tests_begin();
    project = files.directory;
    test_document_no_longer_unsaved_during_the_last_steps_of_a_write();
    test_recovery_file_is_written_while_the_job_of_the_start_runs();
    test_edit_and_undo_keep_the_bound_of_bytes_per_second();
    test_files_end(&files);
    return test_finish("app_document_recovery_jobs");
}
