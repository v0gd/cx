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

static uint32_t recovery_file_count() {
    uint32_t count = test_directory_entry_count(test_user_path(&files, "state/recovery"));
    return count == UINT32_MAX ? 0 : count;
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
    CHECK(string_equals(document_bytes(&file_entry->document, &files.arena), damaged_bytes));
    CHECK(string_equals(document_bytes(&recovery_entry->document, &files.arena), new_content));
    CHECK(message_is("the recovery file is kept: the next start asks again whether to discard it"));
    CHECK(recovery_file_count() == 2 && test_file_equals(damaged, damaged_bytes));
    save_frame("session_recovery_open_both");
    app_end();

    // Discard the copy: the recovery file is removed, and the user's file is still not touched.
    app_begin_again(1200, 700, 2.0f, nullptr, 0);
    CHECK(asks_about("damaged.txt") && run("text d\nwait") && !app.question.is_open);
    CHECK(message_is("discarded the recovery file of damaged.txt"));
    CHECK(recovery_file_count() == 0 && test_file_equals(damaged, damaged_bytes));
    app_end();

    // Nothing is unfinished any more; the tab of the recovery file has lost its file.
    app_begin_again(1200, 700, 2.0f, nullptr, 0);
    CHECK(!app.question.is_open && message_is("restored without: 1 file gone"));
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
        CHECK(run(index % 2 == 0 ? "answer Discard the copy\nwait" : "answer Later\nwait"));
    }
    CHECK(!app.question.is_open);
    CHECK(message_is("more rewrites did not finish than one start asks about: the next start asks about the rest"));
    CHECK(app.status_line.message_kind == MessageKind::Warning && app.project_count == 0);
    CHECK(recovery_file_count() == 2 * (rewrite_count - SESSION_RECOVERY_LIMIT / 2));
    app_end();

    uint32_t left_count = rewrite_count - SESSION_RECOVERY_LIMIT / 2;
    app_begin_again(1000, 600, 2.0f, nullptr, 0);
    for (uint32_t index = 0; index < left_count; index += 1) {
        CHECK(asks_about("rewritten ") && run("answer Discard the copy\nwait"));
    }
    CHECK(!app.question.is_open && recovery_file_count() == 0);
    CHECK(message_starts_with("discarded the recovery file of rewritten "));
    app_end();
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

int main() {
    app_tests_begin();
    test_unfinished_rewrite();
    test_recovery_list_full();
    test_housekeeping();
    test_files_end(&files);
    return test_finish("app_session_start");
}
