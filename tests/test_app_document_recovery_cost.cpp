#include "file/file_internal.h"
#include "test_app_document_recovery.h"

// What recovery files cost: an editor with unsaved documents that is left alone, the main loop
// thread per recovery file, a document of exactly the largest size that gets one, and a save with
// and without its record. CX_MEASURE_FULL=1 runs the counts of the report: a document of
// DOCUMENT_RECOVERY_SIZE_LIMIT edited without a pause for a minute, and a hundred saves of 4096
// bytes and of 64 MB each way (13 GB written).

static String project;
static bool is_full_run;

constexpr uint32_t RECOVERY_FILE_LIMIT = 8;

struct RecoveryFiles {
    String paths[RECOVERY_FILE_LIMIT];
    FileIdentity identities[RECOVERY_FILE_LIMIT];
    uint32_t count;
    FileIdentity directory_identity;
};

static RecoveryFiles recovery_files_read() {
    RecoveryFiles found = {};
    found.directory_identity = test_identity(recovery_directory());
    DIR *directory = opendir(test_c_string(recovery_directory()));
    if (directory == nullptr) return found;
    for (struct dirent *entry = readdir(directory); entry != nullptr; entry = readdir(directory)) {
        String name = {(const uint8_t *)entry->d_name, entry->d_namlen};
        if (!string_ends_with(name, string_literal(".unsaved")) || found.count == RECOVERY_FILE_LIMIT) continue;
        found.paths[found.count] = path_join(recovery_directory(), name, &files.arena);
        found.identities[found.count] = test_identity(found.paths[found.count]);
        found.count += 1;
    }
    closedir(directory);
    return found;
}

// Released with memory_release.
static String filled_bytes(uint64_t size) {
    uint8_t *bytes = memory_reserve(size);
    memset(bytes, 'c', size);
    for (uint64_t offset = 79; offset < size; offset += 80) bytes[offset] = '\n';
    return {bytes, size};
}

static void filled_bytes_release(String bytes) {
    memory_release((uint8_t *)bytes.data, bytes.size);
}

static bool message_is_about_a_missing_recovery_file() {
    return string_find(status_line_message(&app), string_literal("has no recovery file"), 0) != UINT64_MAX;
}

// Unsaved documents whose recovery files are written cost nothing while nobody touches them: no
// frame is drawn, no job starts, nothing in the state directory changes, and the main loop
// would wait without limit.
static void test_editor_left_alone_with_unsaved_documents_does_nothing() {
    String paths[3] = {join(project, "one.txt"), join(project, "two.txt"), join(project, "three.txt")};
    for (uint32_t index = 0; index < 3; index += 1) CHECK(test_file_write(paths[index], string_literal("saved\n")));
    app_begin(900, 600, 1.0f, paths, 3);
    for (uint32_t index = 0; index < 3; index += 1) CHECK(run("text x\nkey Control+Tab\nwait"));
    recovery_pass(DOCUMENT_RECOVERY_LATEST_NANOSECONDS);
    recovery_pass(2 * SESSION_WRITE_DELAY_NANOSECONDS);
    CHECK(app_wait_timeout_seconds(&app) < 0.0 && app.jobs.started_count == 0);

    RecoveryFiles before = recovery_files_read();
    CHECK(before.count == 3);
    String session_path = test_user_path(&files, "state/session");
    FileIdentity session_before = test_identity(session_path);
    uint64_t drawn_before = app.drawn_frame_count;
    PlatformEvent wake = {};
    wake.kind = PlatformEventKind::Wake;
    uint64_t update_nanoseconds = 0;
    constexpr uint32_t FRAME_COUNT = 600;
    for (uint32_t frame = 0; frame < FRAME_COUNT; frame += 1) {
        app.headless_time_nanoseconds += 100000000;
        app_run_frame(&app, &wake, frame % 2);
        CHECK(app_wait_timeout_seconds(&app) < 0.0 && app.jobs.started_count == 0);
        uint64_t start_nanoseconds = test_thread_time_nanoseconds();
        document_recovery_update(&app);
        update_nanoseconds += test_thread_time_nanoseconds() - start_nanoseconds;
    }
    CHECK(app.drawn_frame_count == drawn_before && !app.is_work_outstanding && !app.is_draw_needed);
    RecoveryFiles after = recovery_files_read();
    CHECK(after.count == 3 && test_identity_is_exactly(&before.directory_identity, &after.directory_identity));
    for (uint32_t index = 0; index < before.count; index += 1) {
        FileIdentity identity = test_identity(before.paths[index]);
        CHECK(test_identity_is_exactly(&before.identities[index], &identity));
    }
    FileIdentity session_after = test_identity(session_path);
    CHECK(test_identity_is_exactly(&session_before, &session_after));
    double update_microseconds = (double)update_nanoseconds / 1.0e3 / FRAME_COUNT;
    printf("an editor with 3 unsaved documents left alone for a minute: 0 frames drawn, 0 jobs, 0 files written; the look "
           "at %u documents per frame: %.2f microseconds of the main loop thread\n",
           APP_DOCUMENT_LIMIT, update_microseconds);
    CHECK(update_microseconds < 200.0);
    app_end();
}

// The main loop thread per recovery file: the frame that starts the write (a snapshot,
// O(pieces)), the frame that takes its result, and the frame that sees the document saved (the
// names of the recovery file go: four system calls).
static void test_main_loop_thread_per_recovery_file() {
    String path = join(project, "pieces.txt");
    String text = filled_bytes(memory_is_guarded() ? 1ull << 20 : 16ull << 20);
    CHECK(test_file_write(path, text));
    filled_bytes_release(text);
    app_begin(900, 600, 1.0f, &path, 1);
    // Edits in many lines: each leaves pieces.
    uint32_t edit_count = memory_is_guarded() ? 200 : 2000;
    for (uint32_t edit = 0; edit < edit_count; edit += 1) CHECK(run("key Down\nkey Right\ntext e"));
    uint32_t document_index = active_document();
    uint64_t piece_count = app.documents[document_index].document.piece_count;
    CHECK(piece_count >= edit_count);
    recovery_pass(DOCUMENT_RECOVERY_LATEST_NANOSECONDS);
    CHECK(recovery_file_count() == 1);

    uint64_t start_frame_nanoseconds = 0;
    uint64_t result_frame_nanoseconds = 0;
    uint64_t write_count = 0;
    uint64_t job_nanoseconds = 0;
    for (uint32_t round = 0; round < 10; round += 1) {
        CHECK(run("text r\nwait"));
        app.headless_time_nanoseconds += maximum<uint64_t>(DOCUMENT_RECOVERY_IDLE_NANOSECONDS, 3000000000);
        uint64_t frame_start = test_thread_time_nanoseconds();
        app_run_frame(&app, nullptr, 0);
        uint64_t frame_nanoseconds = test_thread_time_nanoseconds() - frame_start;
        if (!app.session.document_recovery.is_job_running) continue;
        write_count += 1;
        start_frame_nanoseconds = maximum(start_frame_nanoseconds, frame_nanoseconds);
        uint64_t job_start = time_now_nanoseconds();
        while (app.session.document_recovery.is_job_running) {
            frame_start = test_thread_time_nanoseconds();
            app_run_frame(&app, nullptr, 0);
            frame_nanoseconds = test_thread_time_nanoseconds() - frame_start;
            if (!app.session.document_recovery.is_job_running) {
                result_frame_nanoseconds = maximum(result_frame_nanoseconds, frame_nanoseconds);
            }
            if (time_now_nanoseconds() - job_start > (uint64_t)TEST_PATIENCE_SECONDS * 1000000000) break;
        }
        job_nanoseconds = maximum(job_nanoseconds, time_now_nanoseconds() - job_start);
        app_run_until_idle(&app);
    }
    CHECK(write_count == 10 && recovery_file_count() == 1);

    // The frame that sees the document saved takes the names of the recovery file away.
    const DocumentRecoveryEntry *entry = &app.session.document_recovery.entries[document_index];
    CHECK(entry->recovery_id != 0 && run("key Command+S"));
    uint64_t forget_frame_nanoseconds = 0;
    uint64_t save_start = time_now_nanoseconds();
    while (entry->recovery_id != 0 && time_now_nanoseconds() - save_start < (uint64_t)TEST_PATIENCE_SECONDS * 1000000000) {
        uint64_t frame_start = test_thread_time_nanoseconds();
        app_run_frame(&app, nullptr, 0);
        forget_frame_nanoseconds = test_thread_time_nanoseconds() - frame_start;
    }
    CHECK(entry->recovery_id == 0 && recovery_file_count() == 0);
    recovery_settle();
    CHECK(recovery_file_count() == 0);
    printf("the main loop thread per recovery file of a document of %.0f MB in %llu pieces: %.3f ms in the frame that "
           "starts the write (%llu pieces copied), %.3f ms in the frame that takes its result, %.3f ms in the frame "
           "that sees the document saved; the job itself took %.0f ms on the clock at most\n",
           test_megabytes(app.documents[document_index].document.size), (unsigned long long)piece_count,
           (double)start_frame_nanoseconds / 1.0e6, (unsigned long long)piece_count,
           (double)result_frame_nanoseconds / 1.0e6, (double)forget_frame_nanoseconds / 1.0e6,
           (double)job_nanoseconds / 1.0e6);
    // Frames that draw are part of the first two; 4 ms is a quarter of a frame at 60 per second.
    uint64_t bound_nanoseconds = memory_is_guarded() ? 400000000 : 4000000;
    CHECK(start_frame_nanoseconds < bound_nanoseconds && result_frame_nanoseconds < bound_nanoseconds);
    CHECK(forget_frame_nanoseconds < bound_nanoseconds);
    app_end();
}

// A document of exactly DOCUMENT_RECOVERY_SIZE_LIMIT bytes gets its recovery file, whole; one
// byte more and it gets none, says so once, and keeps the one it has; the next start offers
// exactly the bytes of the file that was written.
static void test_document_of_exactly_the_size_limit() {
    String path = join(project, "limit.txt");
    String text = filled_bytes(DOCUMENT_RECOVERY_SIZE_LIMIT - 1);
    CHECK(test_file_write(path, text));
    app_begin(900, 600, 1.0f, &path, 1);
    uint32_t document_index = active_document();
    CHECK(app.documents[document_index].is_loaded && app.documents[document_index].document.size == text.size);

    CHECK(run("text L\nwait"));
    CHECK(app.documents[document_index].document.size == DOCUMENT_RECOVERY_SIZE_LIMIT);
    recovery_pass(DOCUMENT_RECOVERY_IDLE_NANOSECONDS);
    String recovery_path = {};
    CHECK(recovery_entry_count(".unsaved", &recovery_path) == 1);
    FileIdentity written = test_identity(recovery_path);
    CHECK(written.size > DOCUMENT_RECOVERY_SIZE_LIMIT && written.size < DOCUMENT_RECOVERY_SIZE_LIMIT + 4096);
    CHECK(!message_is_about_a_missing_recovery_file());

    CHECK(run("text M\nwait"));
    CHECK(app.documents[document_index].document.size == DOCUMENT_RECOVERY_SIZE_LIMIT + 1);
    recovery_pass(DOCUMENT_RECOVERY_LATEST_NANOSECONDS);
    CHECK(message_is("limit.txt has no recovery file (it is too large): a crash loses its unsaved text"));
    FileIdentity kept = test_identity(recovery_path);
    CHECK(test_identity_is_exactly(&written, &kept));
    app_kill();

    app_begin_again(900, 600, 1.0f, &path, 1);
    CHECK(app.question.is_open && question_mentions("limit.txt"));
    CHECK(run("answer Restore\nwait"));
    app_run_until_idle(&app);
    // Larger than one edit holds: beside the file, in a document without one.
    document_index = active_document();
    const Document *document = &app.documents[document_index].document;
    CHECK(document->size == DOCUMENT_RECOVERY_SIZE_LIMIT && app_document_is_unsaved(&app, document_index));
    CHECK(app_document_path(&app, document_index).size == 0);
    if (document->size == DOCUMENT_RECOVERY_SIZE_LIMIT) {
        uint8_t first = 0;
        document_read(document, 0, &first, 1);
        CHECK(first == 'L');
        uint64_t differing_count = 0;
        for (uint64_t offset = 0; offset < text.size && differing_count == 0;) {
            String bytes = document_contiguous_bytes(document, offset + 1);
            uint64_t size = minimum(bytes.size, text.size - offset);
            if (size == 0 || memcmp(bytes.data, text.data + offset, size) != 0) differing_count += 1;
            offset += size;
        }
        CHECK(differing_count == 0);
    }
    CHECK(test_file_equals(path, text));
    recovery_settle();
    CHECK(recovery_file_count() == 1);
    app_end();
    CHECK(!test_path_exists(recovery_directory()));
    filled_bytes_release(text);
}

// The bytes per second that an editor writes while a document of the largest size that gets a
// recovery file is edited without a pause.
static void test_bytes_per_second_at_the_size_limit() {
    String path = join(project, "largest.txt");
    String text = filled_bytes(DOCUMENT_RECOVERY_SIZE_LIMIT - 4096);
    CHECK(test_file_write(path, text));
    filled_bytes_release(text);
    app_begin(900, 600, 1.0f, &path, 1);
    uint64_t start_nanoseconds = app.headless_time_nanoseconds;
    uint64_t written_size = 0;
    uint64_t write_count = 0;
    uint64_t unprotected_nanoseconds = 0;
    uint64_t unheld_since = UINT64_MAX;
    uint64_t job_nanoseconds = 0;
    const DocumentRecoveryEntry *entry = &app.session.document_recovery.entries[active_document()];
    FileIdentity identity = {};
    String recovery_path = {};
    while (app.headless_time_nanoseconds - start_nanoseconds < 60ull * 1000000000) {
        app.headless_time_nanoseconds += 100000000;
        CHECK(run("text k"));
        if (unheld_since == UINT64_MAX) unheld_since = app.headless_time_nanoseconds;
        uint64_t job_start = time_now_nanoseconds();
        bool was_running = app.session.document_recovery.is_job_running;
        app_run_until_idle(&app);
        if (was_running) job_nanoseconds = maximum(job_nanoseconds, time_now_nanoseconds() - job_start);
        if (entry->held_state_id == app.documents[active_document()].document.state_id) {
            unprotected_nanoseconds = maximum(unprotected_nanoseconds, app.headless_time_nanoseconds - unheld_since);
            unheld_since = UINT64_MAX;
        }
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
    printf("a document of %.0f MB edited without a pause for %.0f s: %llu recovery files, %.2f MB per second; a key was "
           "in no recovery file for %.1f s at most; one write took %.0f ms on the clock at most\n",
           test_megabytes(text.size), seconds, (unsigned long long)write_count, bytes_per_second / (1024.0 * 1024.0),
           (double)unprotected_nanoseconds / 1.0e9, (double)job_nanoseconds / 1.0e6);
    CHECK(write_count >= 6);
    CHECK(bytes_per_second <= (double)DOCUMENT_RECOVERY_BYTES_PER_SECOND * 1.05);
    // What app/document_recovery.h promises the user for a document of this size.
    CHECK(unprotected_nanoseconds <= 8200000000);
    app_end();
}

struct SaveCost {
    double clock_milliseconds;
    double thread_milliseconds;
};

// `save_count` saves of `text` to one file, each over the one before, with the record of a save
// (an owner) or without.
static SaveCost saves_measure(String path, String text, uint32_t save_count, uint64_t owner_id) {
    Piece piece;
    DocumentSnapshot snapshot = test_snapshot_of_bytes(text, &piece);
    FileIdentity identity = test_identity(path);
    uint64_t clock_start = time_now_nanoseconds();
    uint64_t thread_start = test_thread_time_nanoseconds();
    for (uint32_t save = 0; save < save_count; save += 1) {
        FileSaveRequest request = test_save_request(path, &snapshot, identity);
        request.recovery_owner_id = owner_id;
        FileSaveOutcome outcome = {};
        CHECK(file_save(&request, &outcome, nullptr) == FileResult::Ok);
        identity = outcome.identity;
    }
    SaveCost cost = {};
    cost.clock_milliseconds = (double)(time_now_nanoseconds() - clock_start) / 1.0e6 / save_count;
    cost.thread_milliseconds = (double)(test_thread_time_nanoseconds() - thread_start) / 1.0e6 / save_count;
    return cost;
}

// What a save pays for its record: the same saves with and without one, in turns so that neither
// has the warmer cache.
static void test_cost_of_the_record_of_a_save() {
    FileRecoveryOwner owner = {};
    CHECK(file_recovery_owner_open(&owner) == FileResult::Ok);
    const uint64_t sizes[2] = {4096, is_full_run ? 64ull << 20 : 4ull << 20};
    const uint32_t counts[2] = {is_full_run ? 100u : 20u, is_full_run ? 100u : 2u};
    for (uint32_t size_index = 0; size_index < 2; size_index += 1) {
        String path = join(project, size_index == 0 ? "small-save.txt" : "large-save.txt");
        String text = filled_bytes(sizes[size_index]);
        CHECK(test_file_write(path, text));
        SaveCost without = {};
        SaveCost with = {};
        constexpr uint32_t TURN_COUNT = 4;
        uint32_t turn_save_count = counts[size_index] / TURN_COUNT > 0 ? counts[size_index] / TURN_COUNT : 1;
        uint32_t turn_count = counts[size_index] / turn_save_count;
        for (uint32_t turn = 0; turn < turn_count; turn += 1) {
            SaveCost cost = saves_measure(path, text, turn_save_count, 0);
            without.clock_milliseconds += cost.clock_milliseconds / turn_count;
            without.thread_milliseconds += cost.thread_milliseconds / turn_count;
            cost = saves_measure(path, text, turn_save_count, owner.id);
            with.clock_milliseconds += cost.clock_milliseconds / turn_count;
            with.thread_milliseconds += cost.thread_milliseconds / turn_count;
        }
        printf("%u saves of %llu bytes: %.3f ms each on the clock without a record and %.3f ms with one; of the thread "
               "%.3f ms and %.3f ms\n",
               turn_count * turn_save_count, (unsigned long long)text.size, without.clock_milliseconds,
               with.clock_milliseconds, without.thread_milliseconds, with.thread_milliseconds);
        // Thirteen system calls, none of which waits for storage.
        CHECK(with.thread_milliseconds - without.thread_milliseconds < (memory_is_guarded() ? 20.0 : 2.0));
        CHECK(recovery_entry_count(".save", nullptr) == 0);
        filled_bytes_release(text);
    }
    file_recovery_owner_close(&owner);
    CHECK(!test_path_exists(recovery_directory()));
}

int main() {
    app_tests_begin();
    project = files.directory;
    is_full_run = getenv("CX_MEASURE_FULL") != nullptr && !memory_is_guarded();
    test_editor_left_alone_with_unsaved_documents_does_nothing();
    test_main_loop_thread_per_recovery_file();
    test_document_of_exactly_the_size_limit();
    if (is_full_run) test_bytes_per_second_at_the_size_limit();
    test_cost_of_the_record_of_a_save();
    test_files_end(&files);
    return test_finish("app_document_recovery_cost");
}
