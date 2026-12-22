#include <mach-o/dyld.h>

#include "test_app_session_fixture.h"

// What a start does besides restoring: it asks about every in-place rewrite that did not finish
// and removes the private copies an earlier run left behind.

static uint64_t incomplete_operation_index = UINT64_MAX;

// Leaves `path` behind as an in-place rewrite with `content` that failed while it overwrote the
// file, as file_save does it: the file is a mixture and a recovery file holds `content`.
static bool make_unfinished_rewrite(String path, String content) {
    uint64_t used_size = files.arena.used_size;
    StringBuilder link_path = string_builder_create(path.size + 16, &files.arena);
    string_builder_append(&link_path, path);
    string_builder_append(&link_path, string_literal(".second"));
    string_builder_append_byte(&link_path, 0);
    link(test_c_string(path), (const char *)link_path.data);
    Piece piece;
    DocumentSnapshot snapshot = test_snapshot_of_bytes(content, &piece);
    FileResult result = FileResult::Ok;
    uint64_t first_index = incomplete_operation_index != UINT64_MAX ? incomplete_operation_index : 0;
    for (uint64_t index = first_index; index < 200 && result != FileResult::InPlaceRewriteIncomplete; index += 1) {
        FileSaveRequest request = test_save_request(path, &snapshot, test_identity(path));
        request.should_rewrite_in_place = true;
        FileSaveOutcome outcome = {};
        file_fault = {FileFaultKind::Fail, index};
        result = file_save(&request, &outcome, nullptr);
        file_fault = {};
        if (result == FileResult::Ok) break;
        if (result == FileResult::InPlaceRewriteIncomplete) incomplete_operation_index = index;
    }
    arena_rewind(&files.arena, used_size);
    return result == FileResult::InPlaceRewriteIncomplete;
}

// The entries of the recovery directory, apart from the lock file that an editor holds there
// while it runs (FileRecoveryOwner).
static uint32_t recovery_file_count() {
    DirectoryEntry *entries = nullptr;
    uint32_t entry_count = 0;
    bool is_truncated = false;
    uint64_t used_size = files.arena.used_size;
    FileResult result =
        directory_list(test_user_path(&files, "state/recovery"), 4096, &files.arena, &entries, &entry_count, &is_truncated);
    uint32_t count = 0;
    for (uint32_t index = 0; result == FileResult::Ok && index < entry_count; index += 1) {
        count += string_ends_with(entries[index].name, string_literal(".owner")) ? 0 : 1;
    }
    arena_rewind(&files.arena, used_size);
    return count;
}

static bool asks_about(const char *name) {
    const Question *question = &app.question;
    String text = {question->text, question->text_size};
    return question->is_open && question->owner == QuestionOwner::Session && question->button_count == 3 &&
           string_find(text, string_from_c_string(name), 0) != INVALID_OFFSET &&
           string_find(text, string_literal("/state/recovery/"), 0) != INVALID_OFFSET;
}

static void test_unfinished_rewrite() {
    app_forget_last_run();
    String directory = make_directory("rewrite");
    String damaged = make_file(directory, "damaged.txt", make_lines("the old content", 200));
    String other = make_file(directory, "other.txt", make_lines("other", 20));
    String new_content = make_lines("the new content that was being saved", 150);
    CHECK(make_unfinished_rewrite(damaged, new_content));
    CHECK(recovery_file_count() == 2);
    String damaged_bytes = test_file_bytes(&files, damaged);
    CHECK(!string_equals(damaged_bytes, new_content));

    // The question waits over a session that is restored underneath; nothing reaches the editor.
    String paths[] = {other};
    app_begin_again(1200, 700, 2.0f, paths, 1);
    CHECK(asks_about("/rewrite/damaged.txt") && app.focus == Focus::Question);
    save_frame("session_question_rewrite_2x");
    CHECK(run("text x\nkey Command+W\nwait") && asks_about("damaged.txt") && active_file_is("other.txt"));
    CHECK(!app_document_is_unsaved(&app, active_document()));
    // Later: nothing happens, and the next start asks again.
    CHECK(run("answer Later\nwait") && !app.question.is_open && app.focus == Focus::EditorArea);
    CHECK(recovery_file_count() == 2 && test_file_equals(damaged, damaged_bytes));
    app_end();

    CHECK(test_file_write(test_user_path(&files, "settings/settings"), string_literal("theme = light\n")));
    app_begin_again(700, 420, 1.0f, nullptr, 0);
    CHECK(asks_about("damaged.txt"));
    save_frame("session_question_rewrite_1x_light");
    // Escape is the last button, Later.
    CHECK(run("key Escape\nwait") && !app.question.is_open && recovery_file_count() == 2);
    app_end();
    unlink(test_c_string(test_user_path(&files, "settings/settings")));

    // Open both: the file as it is and the recovery file, each in a tab of the file's project.
    app_begin_again(1800, 700, 2.0f, nullptr, 0);
    CHECK(asks_about("damaged.txt") && run("key Return\nwait") && !app.question.is_open);
    CHECK(app.project_count == 1 && app.projects[app.active_project_index].tab_count == 3);
    const Project *project = &app.projects[app.active_project_index];
    const AppDocument *file_entry = &app.documents[app.tabs[project->tab_indices[1]].document_index];
    const AppDocument *recovery_entry = &app.documents[app.tabs[project->tab_indices[2]].document_index];
    CHECK(string_equals({file_entry->path, file_entry->path_size}, damaged) && file_entry->is_loaded);
    CHECK(string_ends_with({recovery_entry->path, recovery_entry->path_size}, string_literal(".content")));
    CHECK(recovery_entry->is_loaded && project->active_tab_position == 2);
    String recovery_path = string_copy({recovery_entry->path, recovery_entry->path_size}, &files.arena);
    CHECK(string_equals(document_bytes(&file_entry->document, &files.arena), damaged_bytes));
    CHECK(string_equals(document_bytes(&recovery_entry->document, &files.arena), new_content));
    CHECK(message_is("the recovery file is kept: the next start asks again whether to discard it"));
    CHECK(recovery_file_count() == 2 && test_file_equals(damaged, damaged_bytes));
    save_frame("session_recovery_open_both");
    app_end();

    // Discard the recovery file: it is removed, and the user's file is still not touched.
    app_begin_again(1200, 700, 2.0f, nullptr, 0);
    CHECK(asks_about("damaged.txt") && run("text d\nwait") && !app.question.is_open);
    CHECK(message_is("discarded the recovery file of damaged.txt"));
    CHECK(recovery_file_count() == 0 && test_file_equals(damaged, damaged_bytes));
    app_end();

    // Nothing is unfinished any more; the tab of the recovery file has lost its file.
    app_begin_again(1200, 700, 2.0f, nullptr, 0);
    CHECK(!app.question.is_open && message_is_naming("restored without: 1 file gone (<name>)", &recovery_path, 1));
    CHECK(app.projects[app.active_project_index].tab_count == 2);
    app_end();
}

// More unfinished rewrites than one start asks about: it asks about SESSION_RECOVERY_LIMIT, one
// after the other, says that there are more, and the next start asks about the rest.
static void test_recovery_list_full() {
    app_forget_last_run();
    String directory = make_directory("many_rewrites");
    uint32_t rewrite_count = SESSION_RECOVERY_LIMIT + 3;
    for (uint32_t index = 0; index < rewrite_count; index += 1) {
        char name[32];
        snprintf(name, sizeof(name), "rewritten %u.txt", index);
        String path = make_file(directory, name, make_lines("old", 30));
        CHECK(make_unfinished_rewrite(path, make_lines("new", 40)));
    }
    CHECK(recovery_file_count() == 2 * rewrite_count);
    app_begin_again(1000, 600, 2.0f, nullptr, 0);
    for (uint32_t index = 0; index < SESSION_RECOVERY_LIMIT; index += 1) {
        CHECK(asks_about("rewritten ") && app.question.topic == index);
        CHECK(run(index % 2 == 0 ? "answer Discard the recovery file\nwait" : "answer Later\nwait"));
    }
    CHECK(!app.question.is_open);
    CHECK(message_is("more rewrites did not finish than one start asks about: the next start asks about the rest"));
    CHECK(app.status_line.message_kind == MessageKind::Warning && app.project_count == 0);
    CHECK(recovery_file_count() == 2 * (rewrite_count - SESSION_RECOVERY_LIMIT / 2));
    app_end();

    uint32_t left_count = rewrite_count - SESSION_RECOVERY_LIMIT / 2;
    app_begin_again(1000, 600, 2.0f, nullptr, 0);
    for (uint32_t index = 0; index < left_count; index += 1) {
        CHECK(asks_about("rewritten ") && run("answer Discard the recovery file\nwait"));
    }
    CHECK(!app.question.is_open && recovery_file_count() == 0);
    CHECK(message_starts_with("discarded the recovery file of rewritten "));
    app_end();
}

// The path the open question is about, and the recovery file of it.
static String asked_path() {
    return app.session.recoveries[app.question.topic].path;
}

static String asked_recovery_path() {
    return app.session.recoveries[app.question.topic].recovery_path;
}

// The names in the directory of the recovery files, sorted, each followed by a newline; without
// the lock file of an editor that runs.
static String recovery_directory_names() {
    DirectoryEntry *entries = nullptr;
    uint32_t entry_count = 0;
    bool is_truncated = false;
    FileResult result =
        directory_list(test_user_path(&files, "state/recovery"), 4096, &files.arena, &entries, &entry_count, &is_truncated);
    StringBuilder names = string_builder_create(1 << 16, &files.arena);
    if (result != FileResult::Ok) return {};
    for (uint32_t index = 0; index < entry_count; index += 1) {
        uint32_t smallest = index;
        for (uint32_t other = index + 1; other < entry_count; other += 1) {
            if (string_compare(entries[other].name, entries[smallest].name) < 0) smallest = other;
        }
        DirectoryEntry entry = entries[smallest];
        entries[smallest] = entries[index];
        entries[index] = entry;
        if (string_ends_with(entry.name, string_literal(".owner"))) continue;
        string_builder_append(&names, entry.name);
        string_builder_append_byte(&names, '\n');
    }
    return string_builder_string(&names);
}

// Unfinished rewrites whose file or recovery file is gone or cannot be read when the answer
// comes, and a quit request while the question is open: nothing is written to a file of the
// user, a recovery file goes away only by "Discard the recovery file", and then only that one.
static void test_unfinished_rewrites_that_changed() {
    app_forget_last_run();
    String directory = make_directory("rewrites that changed");
    String old_content = make_lines("the old content", 100);
    String new_content = make_lines("what was being saved", 80);
    const char *names[] = {"file gone.txt", "recovery gone.txt", "recovery unreadable.txt", "discarded.txt", "kept.txt"};
    String paths[5];
    String mixtures[5];
    for (uint32_t index = 0; index < 5; index += 1) {
        paths[index] = make_file(directory, names[index], old_content);
        CHECK(make_unfinished_rewrite(paths[index], new_content));
        mixtures[index] = test_file_bytes(&files, paths[index]);
    }
    CHECK(recovery_file_count() == 10);
    CHECK(unlink(test_c_string(paths[0])) == 0);

    app_begin_again(1400, 700, 2.0f, nullptr, 0);
    uint32_t asked_count = 0;
    uint32_t seen = 0;
    String unreadable_recovery_path = {};
    while (app.question.is_open && app.question.owner == QuestionOwner::Session && asked_count < 5) {
        asked_count += 1;
        String path = string_copy(asked_path(), &files.arena);
        String recovery_path = string_copy(asked_recovery_path(), &files.arena);
        uint32_t file = 0;
        while (file < 5 && !string_equals(path, paths[file])) file += 1;
        CHECK(file < 5 && (seen & (1u << file)) == 0);
        seen |= 1u << file;
        String names_before = recovery_directory_names();
        if (file == 0) {
            // The file is gone: its recovery file is shown alone, and nothing is put in its place.
            CHECK(run("answer Open both\nwait"));
            CHECK(!test_path_exists(paths[0]) && string_equals(recovery_directory_names(), names_before));
            const AppDocument *entry = &app.documents[active_document()];
            CHECK(string_ends_with({entry->path, entry->path_size}, string_literal(".content")) && entry->is_loaded);
            CHECK(string_equals(document_bytes(&entry->document, &files.arena), new_content));
        } else if (file == 1) {
            // The recovery file went away after the start listed it.
            CHECK(unlink(test_c_string(recovery_path)) == 0);
            names_before = recovery_directory_names();
            CHECK(run("answer Open both\nwait"));
            CHECK(message_is("the recovery file was not opened: no such file"));
            CHECK(app.status_line.message_kind == MessageKind::Warning && active_file_is("recovery gone.txt"));
            CHECK(string_equals(recovery_directory_names(), names_before));
        } else if (file == 2) {
            // A recovery file that cannot be read: its tab is closed again as that of any such file.
            CHECK(chmod(test_c_string(recovery_path), 0) == 0);
            unreadable_recovery_path = recovery_path;
            CHECK(run("answer Open both\nwait"));
            CHECK(message_starts_with("cannot load ") && active_file_is("recovery unreadable.txt"));
            const Project *project = &app.projects[app.active_project_index];
            for (uint32_t position = 0; position < project->tab_count; position += 1) {
                String tab_path = app_document_path(&app, app.tabs[project->tab_indices[position]].document_index);
                CHECK(!string_ends_with(tab_path, string_literal(".content")));
            }
            CHECK(string_equals(recovery_directory_names(), names_before));
        } else if (file == 3) {
            // Discarding removes the two files of this rewrite and no other.
            CHECK(run("answer Discard the recovery file\nwait"));
            CHECK(message_is("discarded the recovery file of discarded.txt") && !test_path_exists(recovery_path));
            String names_after = recovery_directory_names();
            CHECK(test_newline_count(names_after) + 2 == test_newline_count(names_before));
            uint64_t offset = 0;
            bool is_part = true;
            while (offset < names_after.size && is_part) {
                uint64_t end_offset = string_find_byte(names_after, '\n', offset) + 1;
                is_part = string_find(names_before, string_slice(names_after, offset, end_offset), 0) != INVALID_OFFSET;
                offset = end_offset;
            }
            CHECK(is_part);
        } else {
            CHECK(run("answer Later\nwait") && string_equals(recovery_directory_names(), names_before));
        }
    }
    CHECK(asked_count == 5 && seen == 31 && !app.question.is_open);
    app_end();
    // No file of the user was written: each is the mixture the rewrite left, or still gone.
    for (uint32_t index = 1; index < 5; index += 1) CHECK(test_file_equals(paths[index], mixtures[index]));
    CHECK(!test_path_exists(paths[0]));

    // A quit request while a question is open, with more to ask: the application quits, no
    // further question is asked, and nothing is discarded.
    app_begin_again(1400, 700, 2.0f, nullptr, 0);
    CHECK(app.question.is_open && app.question.owner == QuestionOwner::Session && app.session.recovery_count >= 2);
    String kept_names = recovery_directory_names();
    PlatformEvent quit = {};
    quit.kind = PlatformEventKind::QuitRequest;
    app_run_frame(&app, &quit, 1);
    app_run_until_idle(&app);
    CHECK(app.should_quit && !app.question.is_open && app.session.next_recovery == 0);
    app_end();
    CHECK(string_equals(recovery_directory_names(), kept_names));

    // A quit that is cancelled because a document is unsaved: the asking goes on.
    app_begin_again(1400, 700, 2.0f, nullptr, 0);
    CHECK(app.question.is_open && app.question.owner == QuestionOwner::Session);
    CHECK(run("answer Later\nwait") && app.question.is_open && app.session.next_recovery == 1);
    uint32_t untitled_tab = tab_open_untitled(&app, app.active_project_index);
    CHECK(untitled_tab != INVALID_INDEX);
    editing_insert_text(&app, string_literal("unsaved"));
    CHECK(app_document_is_unsaved(&app, app.tabs[untitled_tab].document_index));
    app_run_frame(&app, &quit, 1);
    app_run_until_idle(&app);
    CHECK(!app.should_quit && app.question.is_open && app.question.owner == QuestionOwner::Core);
    CHECK(run("answer Cancel\nwait") && !app.should_quit && app.closing.kind == ClosingKind::None);
    CHECK(app.question.is_open && app.question.owner == QuestionOwner::Session && app.question.topic == 1);
    CHECK(run("answer Later\nwait"));
    app_run_frame(&app, &quit, 1);
    app_run_until_idle(&app);
    CHECK(run("answer Discard\nwait") && app.should_quit);
    app_end();
    CHECK(string_equals(recovery_directory_names(), kept_names));

    // The next start asks about everything that was not discarded.
    app_begin_again(1400, 700, 2.0f, nullptr, 0);
    uint32_t asked_again = 0;
    while (app.question.is_open && app.question.owner == QuestionOwner::Session && asked_again < 6) {
        asked_again += 1;
        CHECK(!string_equals(asked_path(), paths[3]));
        CHECK(run("answer Discard the recovery file\nwait"));
    }
    CHECK(asked_again >= 2 && asked_again <= 4);
    app_end();
    if (unreadable_recovery_path.size > 0) chmod(test_c_string(unreadable_recovery_path), 0600);
    for (uint32_t index = 1; index < 5; index += 1) CHECK(test_file_equals(paths[index], mixtures[index]));
    app_forget_last_run();
    CHECK(recovery_file_count() == 0);
}

// Private copies that an earlier run left in the cache directory are removed by a job; a cache
// directory that cannot be read is a message and nothing else.
static void test_housekeeping() {
    String cache_directory = test_user_path(&files, "cache");
    mkdir(test_c_string(cache_directory), 0700);
    String leftover = path_join(cache_directory, string_literal("load-0123456789ABCDEF"), &files.arena);
    String other = path_join(cache_directory, string_literal("something else"), &files.arena);
    CHECK(test_file_write(leftover, make_lines("left behind", 10)) && test_file_write(other, string_literal("kept\n")));
    app_begin(800, 480, 2.0f, nullptr, 0);
    CHECK(test_path_exists(leftover) && status_line_message(&app).size == 0);
    app_end();
    file_fault_time_advance_seconds = 2 * FILE_PRIVATE_COPY_LEFTOVER_AGE_SECONDS;
    app_begin(800, 480, 2.0f, nullptr, 0);
    CHECK(!test_path_exists(leftover) && test_path_exists(other) && status_line_message(&app).size == 0);
    app_end();

    CHECK(test_file_write(leftover, string_literal("left behind\n")) && chmod(test_c_string(cache_directory), 0) == 0);
    app_begin(800, 480, 2.0f, nullptr, 0);
    CHECK(message_is("private copies that an earlier run left behind were not removed: permission denied"));
    CHECK(app.status_line.message_kind == MessageKind::Warning);
    String directory = make_directory("housekeeping");
    CHECK(app_open_path(&app, make_file(directory, "works.txt", string_literal("works\n"))));
    CHECK(run("wait\ntext still \nwait") && active_file_is("works.txt"));
    CHECK(string_equals(document_bytes(&app.documents[active_document()].document, &files.arena),
                        string_literal("still works\n")));
    CHECK(run("key Command+Z\nwait"));
    app_end();
    CHECK(chmod(test_c_string(cache_directory), 0700) == 0);
    file_fault_time_advance_seconds = 0;
    test_directory_empty(cache_directory);
}

// A second editor starts, and the housekeeping of a start runs with every leftover old enough,
// while this editor shows a file so large that its document is mapped from a private copy: the
// document keeps its bytes, and what is in the cache directory besides stays.
static void test_housekeeping_beside_a_mapped_file() {
    constexpr uint64_t BLOCK_SIZE = 1 << 20;
    constexpr uint64_t BLOCK_COUNT = FILE_MEMORY_LOAD_SIZE_LIMIT / BLOCK_SIZE + 2;
    String directory = make_directory("mapped");
    String path = join(directory, "large.txt");
    uint8_t *block = arena_allocate(&files.arena, BLOCK_SIZE, 1);
    CHECK(block != nullptr);
    for (uint64_t index = 0; index < BLOCK_SIZE; index += 1)
        block[index] = index % 64 == 63 ? '\n' : (uint8_t)('a' + index % 23);
    int32_t descriptor = open(test_c_string(path), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    CHECK(descriptor >= 0);
    for (uint64_t index = 0; index < BLOCK_COUNT; index += 1) {
        CHECK(write(descriptor, block, BLOCK_SIZE) == (int64_t)BLOCK_SIZE);
    }
    close(descriptor);
    String cache_directory = test_user_path(&files, "cache");
    mkdir(test_c_string(cache_directory), 0700);
    String foreign = path_join(cache_directory, string_literal("load-not a private copy"), &files.arena);
    String old_leftover = path_join(cache_directory, string_literal("load-00000000000000AA"), &files.arena);
    CHECK(test_file_write(foreign, string_literal("foreign\n")) && test_file_write(old_leftover, string_literal("old\n")));

    app_begin(900, 400, 2.0f, &path, 1);
    const AppDocument *entry = &app.documents[active_document()];
    CHECK(entry->is_loaded && entry->content.is_mapped && entry->document.size == BLOCK_COUNT * BLOCK_SIZE);
    // The private copy has no name any more: only what was there before is listed.
    CHECK(test_directory_entry_count(cache_directory) == 2);

    String script_path = test_path(&files, "second editor.script");
    CHECK(test_file_write(script_path, string_literal("key Down\nwait\n")));
    char executable[PATH_MAX];
    uint32_t capacity = sizeof(executable);
    CHECK(_NSGetExecutablePath(executable, &capacity) == 0);
    StringBuilder command = string_builder_create(4 * PATH_MAX, &files.arena);
    string_builder_append(&command, string_literal("CX_USER_DIRECTORY="));
    test_command_append_quoted(&command, files.user_directory);
    string_builder_append_byte(&command, ' ');
    test_command_append_quoted(&command, path_join(path_directory(string_from_c_string(executable)),
                                                   string_literal("cx.app/Contents/MacOS/cx"), &files.arena));
    string_builder_append(&command, string_literal(" --headless --size 800x480 --script "));
    test_command_append_quoted(&command, script_path);
    string_builder_append_byte(&command, ' ');
    test_command_append_quoted(&command, path);
    CHECK(!command.is_truncated && test_command_run(string_builder_string(&command), &files.arena, 0, nullptr) == 0);
    CHECK(test_directory_entry_count(cache_directory) == 2);

    file_fault_time_advance_seconds = 2 * FILE_PRIVATE_COPY_LEFTOVER_AGE_SECONDS;
    CHECK(file_private_copy_remove_leftovers(nullptr) == FileResult::Ok);
    file_fault_time_advance_seconds = 0;
    CHECK(!test_path_exists(old_leftover) && test_file_equals(foreign, string_literal("foreign\n")));
    CHECK(test_directory_entry_count(cache_directory) == 1);

    uint8_t *read_block = arena_allocate(&files.arena, BLOCK_SIZE, 1);
    CHECK(read_block != nullptr);
    bool is_same = true;
    for (uint64_t index = 0; index < BLOCK_COUNT && is_same; index += 7) {
        document_read(&entry->document, index * BLOCK_SIZE, read_block, BLOCK_SIZE);
        is_same = memcmp(block, read_block, BLOCK_SIZE) == 0;
    }
    CHECK(is_same && run("key Command+Down\nkey Up\nwait") && message_is(""));
    app_end();
    test_directory_empty(cache_directory);

    // No cache directory: the housekeeping makes none, and says nothing.
    CHECK(rmdir(test_c_string(cache_directory)) == 0);
    String small_path = make_file(directory, "small.txt", make_lines("small", 10));
    app_begin(900, 400, 2.0f, &small_path, 1);
    CHECK(message_is("") && !test_path_exists(cache_directory));
    app_end();

    // A cache directory that can be read and not written: the leftover stays, which is said.
    mkdir(test_c_string(cache_directory), 0700);
    CHECK(test_file_write(old_leftover, string_literal("old\n")) && test_file_write(foreign, string_literal("foreign\n")));
    CHECK(chmod(test_c_string(cache_directory), 0500) == 0);
    file_fault_time_advance_seconds = 2 * FILE_PRIVATE_COPY_LEFTOVER_AGE_SECONDS;
    app_begin(900, 400, 2.0f, &small_path, 1);
    CHECK(message_is("private copies that an earlier run left behind were not removed: permission denied"));
    CHECK(test_path_exists(old_leftover) && test_path_exists(foreign) && active_file_is("small.txt"));
    app_end();
    file_fault_time_advance_seconds = 0;
    CHECK(chmod(test_c_string(cache_directory), 0700) == 0);
    test_directory_empty(cache_directory);
}

int main() {
    app_tests_begin();
    test_unfinished_rewrite();
    test_recovery_list_full();
    test_unfinished_rewrites_that_changed();
    test_housekeeping();
    test_housekeeping_beside_a_mapped_file();
    test_files_end(&files);
    return test_finish("app_session_start");
}
