#include <cstdio>
#include <cstdlib>

#include "app/app.h"
#include "app/script.h"
#include "app_test_helpers.h"

// Saving as the whole application does it: what the unsaved mark says after saves that failed,
// saves that follow each other, and saves onto paths that cannot take them.

static String tree;

static String write_file(const char *name, String content) {
    String path = join(tree, name);
    CHECK(test_file_write(path, content));
    return path;
}

static bool asks(DocumentQuestion question) {
    return app.question.is_open && question_open_topic(&app, QuestionOwner::Core) == (uint32_t)question;
}

// After an in-place rewrite that did not finish the file is neither the old nor the new content:
// no state of the document is what is on disk, so undo back to the state saved last leaves the
// document unsaved, and closing its tab asks.
static void test_incomplete_rewrite_stays_unsaved() {
    String path = write_file("linked.txt", string_literal("linked\n"));
    String link_path = join(tree, "linked-second-name.txt");
    String paths[] = {path};
    app_begin(1200, 600, 2.0f, paths, 1);
    uint32_t document_index = active_document();
    CHECK(link(test_c_string(path), test_c_string(link_path)) == 0);
    CHECK(run("text a\nkey Command+S\nwait\nanswer Rewrite in place\nwait") && message_is("saved linked.txt"));
    uint64_t operation_count = file_fault_operation_count.load();
    bool is_incomplete = false;
    uint32_t typed_since_save_count = 0;
    for (uint64_t back = 1; back < operation_count && !is_incomplete; back += 1) {
        CHECK(run("text b\nkey Command+S\nwait") && asks(DocumentQuestion::InPlaceRewrite));
        typed_since_save_count += 1;
        file_fault = {FileFaultKind::Fail, operation_count - back};
        CHECK(run("answer Rewrite in place\nwait"));
        file_fault = {};
        is_incomplete = string_starts_with(status_line_message(&app), string_literal("linked.txt is damaged on disk"));
        if (string_equals(status_line_message(&app), string_literal("saved linked.txt"))) typed_since_save_count = 0;
    }
    CHECK(is_incomplete && run("key Return\nwait") && !app.question.is_open);
    CHECK(app_document_is_unsaved(&app, document_index));
    // Undo takes the document back to what the last save that succeeded wrote.
    uint64_t saved_state_id = app.documents[document_index].saved_state_id;
    for (uint32_t index = 0; index < typed_since_save_count; index += 1) CHECK(run("key Command+Z\nwait"));
    CHECK(saved_state_id == 0 || app.documents[document_index].document.state_id == saved_state_id);
    CHECK(app_document_is_unsaved(&app, document_index));
    CHECK(run("key Command+W\nwait") && asks(DocumentQuestion::CloseUnsaved) && run("answer Cancel\nwait"));
    // A save that succeeds makes the file whole and the document saved again.
    CHECK(run("key Command+S\nwait\nanswer Rewrite in place\nwait") && message_is("saved linked.txt"));
    CHECK(!app_document_is_unsaved(&app, document_index));
    CHECK(test_file_equals(path, document_bytes(&app.documents[document_index].document, &files.arena)));

    // The tab is closed while a rewrite of the saved document runs, and that rewrite does not
    // finish: nobody is left to ask, but the damaged file and its recovery file are still named.
    bool is_reported = false;
    for (uint64_t back = 1; back < operation_count && !is_reported; back += 1) {
        if (app_active_tab(&app) == INVALID_INDEX) {
            CHECK(test_file_write(path, string_literal("linked\n")) && app_open_path(&app, path) && run("wait"));
        }
        CHECK(run("key Command+S\nwait") && asks(DocumentQuestion::InPlaceRewrite));
        file_fault = {FileFaultKind::Fail, operation_count - back};
        CHECK(run("answer Rewrite in place\nkey Command+W\nwait") && app_active_tab(&app) == INVALID_INDEX);
        file_fault = {};
        is_reported = string_starts_with(status_line_message(&app), string_literal("linked.txt is damaged on disk"));
    }
    CHECK(is_reported && asks(DocumentQuestion::RewriteIncomplete) && used_document_count() == 0);
    CHECK(run("key Return\nwait") && !app.question.is_open);
    app_end();
    CHECK(unlink(test_c_string(link_path)) == 0);
}

static bool choose(String path) {
    StringBuilder step = string_builder_create(path.size + 16, &files.arena);
    string_builder_append(&step, string_literal("choose "));
    string_builder_append(&step, path);
    string_builder_append_byte(&step, 0);
    return run((const char *)step.data);
}

static String active_bytes() {
    return document_bytes(&app.documents[active_document()].document, &files.arena);
}

static void send_focus() {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::WindowFocus;
    event.is_focused = true;
    app_run_frame(&app, &event, 1);
}

// A second save while the first one runs is refused; what was typed in between is unsaved until
// the next save, and the file always holds what one of the saves took.
static void test_saves_in_a_row() {
    String path = write_file("twice.txt", string_literal("twice\n"));
    app_begin(1000, 500, 1.0f, &path, 1);
    uint32_t document_index = active_document();
    CHECK(run("text a") && app_document_save(&app, document_index));
    CHECK(!app_document_save(&app, document_index) && message_is("twice.txt is still being saved"));
    CHECK(!app_document_save_as(&app, document_index) && app.documents[document_index].save_job_index != INVALID_INDEX);
    CHECK(run("text b\nwait") && test_file_equals(path, string_literal("atwice\n")));
    CHECK(app_document_is_unsaved(&app, document_index) && message_is("saved twice.txt"));
    CHECK(run("key Command+S\nwait") && test_file_equals(path, string_literal("abtwice\n")));
    CHECK(!app_document_is_unsaved(&app, document_index));
    // Many saves, each with something typed behind it before its result is taken.
    for (uint32_t round = 0; round < 40; round += 1) {
        CHECK(run("text c\nkey Command+S\ntext d"));
        if (round % 4 == 0) CHECK(run("wait"));
    }
    CHECK(run("wait\nkey Command+S\nwait") && !app_document_is_unsaved(&app, document_index));
    CHECK(test_file_equals(path, active_bytes()) && active_bytes().size == 8 + 80);
    CHECK(test_directory_entry_count(tree) >= 1 && app_wait_timeout_seconds(&app) < 0.0);
    app_end();
}

// Save as onto things that are no place for a file.
static void test_save_as_onto_other_things() {
    String path = write_file("source.txt", string_literal("source\n"));
    String directory = join(tree, "a directory");
    String inside = join(directory, "kept.txt");
    CHECK(mkdir(test_c_string(directory), 0755) == 0 && test_file_write(inside, string_literal("kept\n")));
    app_begin(1000, 500, 1.0f, &path, 1);
    uint32_t document_index = active_document();
    const AppDocument *entry = &app.documents[document_index];
    // A directory: refused, and nothing in it is touched.
    CHECK(run("text x\nwait") && choose(directory) && run("key Shift+Command+S\nwait"));
    CHECK(app.status_line.message_kind == MessageKind::Error && message_is("a directory was not saved: it is a directory"));
    CHECK(active_file_is("source.txt") && app_document_is_unsaved(&app, document_index) && entry->save_path_size == 0);
    CHECK(test_file_equals(inside, string_literal("kept\n")) && test_directory_entry_count(directory) == 1);
    CHECK(test_file_equals(path, string_literal("source\n")));
    // A name inside a file, and a directory that cannot be written to.
    CHECK(choose(join(path, "below a file.txt")) && run("key Shift+Command+S\nwait"));
    CHECK(app.status_line.message_kind == MessageKind::Error && active_file_is("source.txt"));
    CHECK(chmod(test_c_string(directory), 0555) == 0);
    CHECK(choose(join(directory, "new.txt")) && run("key Shift+Command+S\nwait"));
    CHECK(app.status_line.message_kind == MessageKind::Error && active_file_is("source.txt") && !app.question.is_open);
    CHECK(test_directory_entry_count(directory) == 1 && chmod(test_c_string(directory), 0755) == 0);
    // A symbolic link: the file it names is written, and the link stays one.
    String link_path = join(tree, "a link.txt");
    CHECK(symlink("a directory/kept.txt", test_c_string(link_path)) == 0);
    CHECK(choose(link_path) && run("key Shift+Command+S\nwait") && active_file_is("kept.txt"));
    struct stat status;
    CHECK(lstat(test_c_string(link_path), &status) == 0 && S_ISLNK(status.st_mode));
    CHECK(test_file_equals(inside, string_literal("xsource\n")) && test_file_equals(path, string_literal("source\n")));
    CHECK(!app_document_is_unsaved(&app, document_index));
    app_end();
    CHECK(unlink(test_c_string(link_path)) == 0);
}

// Two names of one file are two documents. Neither loses anything: a save of one asks, because
// the file has several names, and the other follows the file like any change on disk.
static void test_two_names_of_one_file() {
    String path = write_file("first name.txt", string_literal("shared\n"));
    String other_path = join(tree, "second name.txt");
    CHECK(link(test_c_string(path), test_c_string(other_path)) == 0);
    String paths[] = {path, other_path};
    app_begin(1000, 500, 1.0f, paths, 2);
    CHECK(used_document_count() == 2 && active_file_is("second name.txt"));
    uint32_t second_document = active_document();
    uint32_t first_document = app_document_find(&app, path);
    CHECK(run("text b\nkey Command+S\nwait") && asks(DocumentQuestion::InPlaceRewrite));
    CHECK(run("answer Rewrite in place\nwait") && message_is("saved second name.txt"));
    CHECK(test_file_equals(path, string_literal("bshared\n")) && test_file_equals(other_path, string_literal("bshared\n")));
    // The other document has no unsaved changes: it takes the new content.
    send_focus();
    CHECK(run("wait") && app.documents[first_document].generation == 1);
    CHECK(string_equals(document_bytes(&app.documents[first_document].document, &files.arena), string_literal("bshared\n")));
    // Both are edited: the one that is saved second is asked which content to keep.
    CHECK(run("text c\nkey Control+Tab\ntext a\nkey Command+S\nwait\nanswer Rewrite in place\nwait"));
    CHECK(active_document() == first_document && test_file_equals(path, string_literal("abshared\n")));
    CHECK(run("key Control+Tab\nkey Command+S\nwait") && asks(DocumentQuestion::ChangedOnDisk));
    CHECK(app.asked_document_index == second_document && run("answer Cancel\nwait"));
    CHECK(test_file_equals(other_path, string_literal("abshared\n")) && app_document_is_unsaved(&app, second_document));
    struct stat status;
    CHECK(stat(test_c_string(path), &status) == 0 && status.st_nlink == 2);
    app_end();
    CHECK(unlink(test_c_string(other_path)) == 0);
}

static uint64_t bytes_hash(String bytes) {
    uint64_t hash = 0xCBF29CE484222325ull;
    for (uint64_t index = 0; index < bytes.size; index += 1) hash = (hash ^ bytes.data[index]) * 0x100000001B3ull;
    return hash;
}

static uint64_t typed_count_in(String bytes) {
    uint64_t count = 0;
    for (uint64_t index = 0; index < bytes.size; index += 1) count += bytes.data[index] == 'x' ? 1 : 0;
    return count;
}

// Text that another program writes: no 'x' in it, so that every 'x' of a document was typed.
static String other_text(uint32_t number, uint64_t line_count) {
    StringBuilder text = string_builder_create(line_count * 48 + 64, &files.arena);
    for (uint64_t line = 0; line < line_count; line += 1) {
        string_builder_append(&text, string_literal("version "));
        string_builder_append_uint64(&text, number);
        string_builder_append(&text, string_literal(" of the file, line "));
        string_builder_append_uint64(&text, line);
        string_builder_append_byte(&text, '\n');
    }
    return string_builder_string(&text);
}

struct FileLook {
    uint64_t inode;
    uint64_t size;
    int64_t modified_nanoseconds;
};

static FileLook file_look(String path) {
    struct stat status = {};
    if (stat(test_c_string(path), &status) != 0) return {};
    return {(uint64_t)status.st_ino, (uint64_t)status.st_size,
            (int64_t)status.st_mtimespec.tv_sec * 1000000000 + status.st_mtimespec.tv_nsec};
}

// Typing, saves, writes of another program, looks at the file and a job of a part that reads the
// document follow each other without a wait, so that saves, checks and reloads overlap as the
// threads happen to run. Whatever the order: the file is always, whole, what another program wrote
// or what the document was when one of its saves began; the document is replaced without a
// question only when nothing typed is unsaved; and once everything has ended, a document without
// the unsaved mark equals its file.
static void test_saves_and_reloads_overlap(uint64_t first_seed, uint32_t round_count) {
    uint64_t seed = first_seed;
    constexpr uint64_t LINE_COUNT = 20000;
    constexpr uint32_t WRITTEN_LIMIT = 8192;
    static uint64_t written_hashes[WRITTEN_LIMIT];
    uint32_t written_count = 0;
    String path = join(tree, "overlap.txt");
    String temporary_path = join(tree, "overlap.txt.other");
    uint64_t arena_start = files.arena.used_size;
    String text = other_text(0, LINE_COUNT);
    CHECK(test_file_write(path, text));
    written_hashes[written_count++] = bytes_hash(text);
    uint64_t file_hash = bytes_hash(text);
    FileLook look = file_look(path);
    arena_rewind(&files.arena, arena_start);

    app_begin(1000, 500, 1.0f, &path, 1);
    platform_unwatch_directory(app.projects[app.active_project_index].watch_id);
    uint32_t document_index = active_document();
    AppDocument *entry = &app.documents[document_index];
    CHECK(entry->is_loaded);
    uint64_t typed_count = 0;        // the 'x' bytes of the document
    uint64_t safe_typed_count = 0;   // of them, how many the document was loaded with or a save of it has written
    bool is_read_by_job = false;     // a job of a part reads the document: a reloaded document waits for its end
    bool is_reload_asked = false;    // the answer was "reload": the reload under way may drop what is unsaved
    uint32_t other_version = 0;
    uint32_t reload_count = 0;
    uint32_t question_count = 0;
    uint32_t save_count = 0;
    uint32_t typed_while_saving_count = 0;
    uint32_t typed_while_reloading_count = 0;
    uint32_t saved_while_reloading_count = 0;
    uint64_t failure_count = test_failure_count;
    uint32_t round = 0;
    for (; round < round_count && test_failure_count == failure_count && written_count + 2 < WRITTEN_LIMIT; round += 1) {
        uint32_t generation = entry->generation;
        uint32_t choice = (uint32_t)(random_next(&seed) % 100);
        bool was_saving = entry->save_job_index != INVALID_INDEX;
        bool was_reloading = entry->load_job_index != INVALID_INDEX || entry->has_reloaded_document;
        bool is_save_expected = false;
        bool is_last = round + 1 == round_count;
        bool is_settled = false;
        if (app.question.is_open) {
            CHECK(asks(DocumentQuestion::ChangedOnDisk));
            question_count += 1;
            if (choice < 40) {
                is_save_expected = true;
                written_hashes[written_count++] = bytes_hash(document_bytes(&entry->document, &files.arena));
                CHECK(run("answer Overwrite"));
            } else if (choice < 70) {
                is_reload_asked = true;
                CHECK(run("answer Reload"));
            } else {
                CHECK(run("answer Cancel"));
            }
        } else if (choice < 32) {
            uint64_t size = entry->document.size;
            CHECK(run("text x"));
            typed_count += entry->generation == generation && entry->document.size == size + 1 ? 1 : 0;
            typed_while_saving_count += was_saving ? 1 : 0;
            typed_while_reloading_count += was_reloading ? 1 : 0;
        } else if (choice < 46) {
            is_save_expected = true;
            written_hashes[written_count++] = bytes_hash(document_bytes(&entry->document, &files.arena));
            CHECK(run("key Command+S"));
        } else if (choice < 58 && was_saving) {
            // Which of the two would win is a race that no bookkeeping here could follow.
            app_run_frame(&app, nullptr, 0);
        } else if (choice < 58) {
            other_version += 1;
            text = other_text(other_version, LINE_COUNT + other_version % 7);
            if (choice % 2 == 0) {
                CHECK(test_file_write(temporary_path, text));
                CHECK(rename(test_c_string(temporary_path), test_c_string(path)) == 0);
            } else {
                CHECK(test_file_write(path, text));
            }
            written_hashes[written_count++] = bytes_hash(text);
            file_hash = bytes_hash(text);
            look = file_look(path);
            arena_rewind(&files.arena, arena_start);
        } else if (choice < 70) {
            send_focus();
        } else if (choice < 78) {
            if (is_read_by_job) {
                app_document_end_job(&app, document_index);
                app_request_frame(&app);
                is_read_by_job = false;
            } else {
                is_read_by_job = app_document_begin_job(&app, document_index);
            }
        } else if (choice < 92) {
            app_run_frame(&app, nullptr, 0);
        } else {
            is_settled = true;
        }
        if (is_save_expected && !was_saving && entry->save_job_index != INVALID_INDEX) {
            save_count += 1;
            saved_while_reloading_count += was_reloading ? 1 : 0;
        }
        arena_rewind(&files.arena, arena_start);
        if ((is_settled || is_last) && !app.question.is_open) {
            if (is_read_by_job) app_document_end_job(&app, document_index);
            is_read_by_job = false;
            send_focus();
            CHECK(run("wait"));
            is_settled = !app.question.is_open;
        }
        // The file is another one than at the last look: a save has written it.
        FileLook found = file_look(path);
        if (found.inode != look.inode || found.size != look.size ||
            found.modified_nanoseconds != look.modified_nanoseconds) {
            text = test_file_bytes(&files, path);
            uint64_t found_hash = bytes_hash(text);
            bool is_written_content = false;
            for (uint32_t index = 0; index < written_count; index += 1) {
                is_written_content = is_written_content || written_hashes[index] == found_hash;
            }
            CHECK(is_written_content);
            file_hash = found_hash;
            look = found;
            if (entry->generation == generation) safe_typed_count = typed_count_in(text);
            arena_rewind(&files.arena, arena_start);
        }
        if (entry->generation != generation) {
            reload_count += 1;
            // Nothing that was typed and not saved went away, unless the answer was "reload".
            if (!is_reload_asked) CHECK(typed_count == safe_typed_count);
            text = document_bytes(&entry->document, &files.arena);
            typed_count = typed_count_in(text);
            safe_typed_count = typed_count;
            arena_rewind(&files.arena, arena_start);
        }
        if (entry->load_job_index == INVALID_INDEX && !entry->has_reloaded_document) is_reload_asked = false;
        if (is_settled) {
            CHECK(app.jobs.started_count == 0 && app_wait_timeout_seconds(&app) < 0.0 && !entry->has_reloaded_document);
            text = document_bytes(&entry->document, &files.arena);
            CHECK(typed_count_in(text) == typed_count);
            if (!app_document_is_unsaved(&app, document_index)) {
                CHECK(bytes_hash(text) == file_hash && typed_count == safe_typed_count);
            } else {
                CHECK(bytes_hash(text) != file_hash);
            }
            arena_rewind(&files.arena, arena_start);
        }
    }
    if (test_failure_count != failure_count) {
        fprintf(stderr, "saves and reloads that overlap: seed %llu failed in step %u\n", (unsigned long long)first_seed,
                round);
    }
    printf("saves and reloads that overlap, seed %llu: %u steps, %u saves begun (%u while a reload was under way), %u "
           "questions, the document replaced %u times, typed %u times while a save ran and %u times while a reload was "
           "under way\n",
           (unsigned long long)first_seed, round_count, save_count, saved_while_reloading_count, question_count,
           reload_count, typed_while_saving_count, typed_while_reloading_count);
    if (is_read_by_job) app_document_end_job(&app, document_index);
    if (app.question.is_open) CHECK(run("answer Cancel\nwait"));
    app_end();
    unlink(test_c_string(path));
}

int main(int argument_count, char **arguments) {
    app_tests_begin();
    tree = files.directory;

    test_incomplete_rewrite_stays_unsaved();
    test_saves_in_a_row();
    test_save_as_onto_other_things();
    test_two_names_of_one_file();
    uint64_t seed = argument_count > 1 ? strtoull(arguments[1], nullptr, 10) : 20261221;
    uint32_t session_count = argument_count > 2 ? (uint32_t)strtoul(arguments[2], nullptr, 10) : 3;
    uint32_t round_count =
        argument_count > 3 ? (uint32_t)strtoul(arguments[3], nullptr, 10) : (memory_is_guarded() ? 300 : 1500);
    for (uint32_t session = 0; session < session_count; session += 1)
        test_saves_and_reloads_overlap(seed + session, round_count);

    test_files_end(&files);
    return test_finish("app_core_saving");
}
