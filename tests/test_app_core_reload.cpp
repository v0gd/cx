#include <cstdio>
#include <cstdlib>

#include "app/app.h"
#include "app/script.h"
#include "app_test_helpers.h"

// Files that change behind the editor in ways a reload cannot follow, and many reports of the
// watch at once.

static String tree;

static AppDocument *active_entry() {
    return &app.documents[active_document()];
}

static bool document_is(String expected) {
    return string_equals(document_bytes(&active_entry()->document, &files.arena), expected);
}

static void send_focus() {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::WindowFocus;
    event.is_focused = true;
    app_run_frame(&app, &event, 1);
}

// What is at the path of a document cannot be read: the status line says so once for each thing
// that is found there, not at every look.
static void test_reload_that_fails() {
    String path = join(tree, "replaced.txt");
    CHECK(test_file_write(path, string_literal("loaded\n")));
    app_begin(1000, 500, 1.0f, &path, 1);
    AppDocument *entry = active_entry();
    uint32_t document_index = active_document();

    // A directory takes the place of the file.
    CHECK(unlink(test_c_string(path)) == 0 && mkdir(test_c_string(path), 0755) == 0);
    send_focus();
    CHECK(run("wait") && message_starts_with("cannot reload replaced.txt: ") &&
          app.status_line.message_kind == MessageKind::Error);
    CHECK(document_is(string_literal("loaded\n")) && entry->generation == 0 && !entry->is_file_missing);
    for (uint32_t round = 0; round < 3; round += 1) {
        uint32_t sequence = app.status_line.message_sequence;
        send_focus();
        CHECK(run("wait") && app.status_line.message_sequence == sequence && entry->load_job_index == INVALID_INDEX);
    }
    CHECK(app_wait_timeout_seconds(&app) < 0.0 && entry->job_count == 0);
    // The command asks again, and is answered again.
    CHECK(app_document_reload(&app, document_index) && run("wait") && message_starts_with("cannot reload replaced.txt: "));
    // The document is still whole, and a save does not touch what is in its place.
    CHECK(run("text x\nkey Command+S\nwait") && message_is("replaced.txt was not saved: it is a directory"));
    CHECK(run("key Command+Z\nwait") && !app_document_is_unsaved(&app, document_index));

    // A file is there again, and cannot be read.
    CHECK(rmdir(test_c_string(path)) == 0 && test_file_write(path, string_literal("not to be read\n")));
    CHECK(chmod(test_c_string(path), 0000) == 0);
    send_focus();
    CHECK(run("wait") && message_starts_with("cannot reload replaced.txt: ") && document_is(string_literal("loaded\n")));
    uint32_t sequence = app.status_line.message_sequence;
    send_focus();
    CHECK(run("wait") && app.status_line.message_sequence == sequence);
    // The same file with other permissions is read at the next look, and the reload takes back
    // what the status line still says about the one that failed.
    CHECK(chmod(test_c_string(path), 0644) == 0);
    send_focus();
    CHECK(run("wait") && document_is(string_literal("not to be read\n")) && entry->generation == 1);
    CHECK(message_is("reloaded replaced.txt: it changed on disk") && !app_document_is_unsaved(&app, document_index));

    // Replaced by another file through a rename.
    String other = join(tree, "other.txt");
    CHECK(test_file_write(other, string_literal("renamed over it\n")));
    CHECK(rename(test_c_string(other), test_c_string(path)) == 0);
    send_focus();
    CHECK(run("wait") && document_is(string_literal("renamed over it\n")) && entry->generation == 2);
    app_end();
}

// The watch reports ten thousand changed directories while every entry of the document table is
// used: each event costs the main loop thread a look at every document, no more, and all of them
// together end in one check of the files.
static void test_watch_flood() {
    String flooded = join(tree, "flooded");
    CHECK(mkdir(test_c_string(flooded), 0755) == 0);
    static String paths[APP_DOCUMENT_LIMIT];
    app_begin(1000, 500, 1.0f, &flooded, 1);
    uint32_t project_index = app.active_project_index;
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT; index += 1) {
        StringBuilder name = string_builder_create(64, &files.arena);
        string_builder_append(&name, string_literal("directory "));
        string_builder_append_uint64(&name, index % 64);
        String directory = path_join(flooded, string_builder_string(&name), &files.arena);
        mkdir(test_c_string(directory), 0755);
        name.size = 0;
        string_builder_append(&name, string_literal("file "));
        string_builder_append_uint64(&name, index);
        string_builder_append(&name, string_literal(".txt"));
        paths[index] = path_join(directory, string_builder_string(&name), &files.arena);
        CHECK(test_file_write(paths[index], string_literal("as loaded\n")));
        CHECK(tab_open(&app, project_index, paths[index]) != INVALID_INDEX);
    }
    CHECK(run("wait") && used_document_count() == APP_DOCUMENT_LIMIT);
    // The watches of this test are silent: the making of the files is not reported, and what
    // follows is counted alone.
    CHECK(run("wait"));
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT; index += 16) {
        CHECK(test_file_write(paths[index], string_literal("changed behind the editor\n")));
    }
    static PlatformEvent events[256];
    static uint8_t names[256][32];
    uint64_t events_nanoseconds = 0;
    uint64_t longest_nanoseconds = 0;
    uint32_t check_count = 0;
    for (uint32_t frame = 0; frame < 40; frame += 1) {
        uint32_t event_count = minimum<uint32_t>(app_event_capacity(&app), 250);
        for (uint32_t index = 0; index < event_count; index += 1) {
            events[index] = {};
            events[index].kind = PlatformEventKind::DirectoryChange;
            events[index].watch_id = app.projects[project_index].watch_id;
            int size = snprintf((char *)names[index], sizeof(names[index]), "directory %u", (frame * 250 + index) % 5000);
            events[index].text = {names[index], (uint64_t)size};
        }
        bool was_checking = app.check_job_index != INVALID_INDEX;
        app_run_frame(&app, events, event_count);
        check_count += !was_checking && app.check_job_index != INVALID_INDEX ? 1 : 0;
        events_nanoseconds += app.frame_times.events_nanoseconds;
        longest_nanoseconds = maximum(longest_nanoseconds, app.frame_times.events_nanoseconds);
    }
    printf("watch flood: 10000 directory changes with %u documents open cost the main loop thread %.2f ms in all, %.2f ms "
           "in the longest frame (250 events), all parts together\n",
           APP_DOCUMENT_LIMIT, (double)events_nanoseconds / 1.0e6, (double)longest_nanoseconds / 1.0e6);
    if (!memory_is_guarded()) CHECK(longest_nanoseconds < 200000000);
    CHECK(run("wait") && app_wait_timeout_seconds(&app) < 0.0);
    // The files that changed were reloaded, the others were left alone.
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT; index += 1) {
        uint32_t document_index = app_document_find(&app, paths[index]);
        CHECK(document_index != INVALID_INDEX);
        if (document_index == INVALID_INDEX) continue;
        const AppDocument *entry = &app.documents[document_index];
        uint64_t used_size = files.arena.used_size;
        CHECK(entry->generation == (index % 16 == 0 ? 1u : 0u));
        CHECK(
            string_equals(document_bytes(&entry->document, &files.arena),
                          index % 16 == 0 ? string_literal("changed behind the editor\n") : string_literal("as loaded\n")));
        arena_rewind(&files.arena, used_size);
    }
    printf("watch flood: %u checks of the files were started during the 40 frames\n", check_count);
    app_end();
}

// The reload that gives a document room for edits again comes behind the first save that leaves
// nothing unsaved: an edit that arrives before the save has ended, or while the reloaded document
// waits, keeps the document as it is, and the save after it brings the reload.
static void test_reload_for_room_waits_for_a_save() {
    String path = join(tree, "room.txt");
    CHECK(test_file_write(path, string_literal("room\n")));
    app_begin(1000, 500, 1.0f, &path, 1);
    uint32_t document_index = active_document();
    AppDocument *entry = &app.documents[document_index];
    entry->should_reload_after_save = true;

    // Typed behind the save, before its result is taken.
    CHECK(run("text a") && app_document_save(&app, document_index) && run("text b\nwait"));
    CHECK(entry->generation == 0 && entry->should_reload_after_save && app_document_is_unsaved(&app, document_index));
    CHECK(document_is(string_literal("abroom\n")) && test_file_equals(path, string_literal("aroom\n")));
    CHECK(run("key Command+Z\nwait") && document_is(string_literal("aroom\n")));
    CHECK(!app_document_is_unsaved(&app, document_index) && entry->generation == 0);
    CHECK(run("key Shift+Command+Z\nwait") && document_is(string_literal("abroom\n")));

    // Typed while the reloaded document waits for a job that reads the old one.
    CHECK(app_document_begin_job(&app, document_index));
    CHECK(run("key Command+S\nwait") && entry->has_reloaded_document && entry->generation == 0);
    CHECK(test_file_equals(path, string_literal("abroom\n")) && run("text c\nwait"));
    app_document_end_job(&app, document_index);
    app_request_frame(&app);
    CHECK(run("wait") && !entry->has_reloaded_document && entry->generation == 0 && entry->should_reload_after_save);
    CHECK(document_is(string_literal("abcroom\n")) && app_document_is_unsaved(&app, document_index));
    CHECK(run("key Command+Z\nwait") && document_is(string_literal("abroom\n")));
    CHECK(run("key Shift+Command+Z\nwait") && document_is(string_literal("abcroom\n")));

    // Nothing typed behind the save: the document is a new one, with what was saved.
    CHECK(run("key Command+S\nwait") && entry->generation == 1 && !entry->should_reload_after_save);
    CHECK(message_is("saved and reloaded room.txt: there is room for edits again, and its undo history ended here"));
    CHECK(document_is(string_literal("abcroom\n")) && test_file_equals(path, string_literal("abcroom\n")));
    CHECK(!app_document_is_unsaved(&app, document_index) && run("key Command+Z\nwait"));
    CHECK(document_is(string_literal("abcroom\n")) && used_document_count() == 1);
    app_end();
}

// The file changes again before an earlier change has been looked at, while the check runs and
// while the reload reads it: once everything has ended, the document is what the file is.
static void test_changes_in_a_row() {
    String path = join(tree, "in a row.txt");
    CHECK(test_file_write(path, string_literal("as loaded\n")));
    app_begin(1000, 500, 1.0f, &path, 1);
    platform_unwatch_directory(app.projects[app.active_project_index].watch_id);
    AppDocument *entry = active_entry();
    uint64_t seed = 20261221;
    uint32_t version = 0;
    uint8_t content_bytes[256];
    String content = {};
    for (uint32_t round = 0; round < (memory_is_guarded() ? 40u : 200u); round += 1) {
        uint32_t generation = entry->generation;
        uint32_t change_count = 2 + (uint32_t)(random_next(&seed) % 3);
        for (uint32_t change = 0; change < change_count; change += 1) {
            version += 1;
            int size = snprintf((char *)content_bytes, sizeof(content_bytes), "version %u%.*s\n", version,
                                (int)(version % 40), "........................................");
            content = {content_bytes, (uint64_t)size};
            CHECK(test_file_write(path, content));
            uint32_t choice = (uint32_t)(random_next(&seed) % 4);
            if (choice == 0) send_focus();
            if (choice == 1) app_run_frame(&app, nullptr, 0);
            if (choice == 2) {
                send_focus();
                app_run_frame(&app, nullptr, 0);
            }
        }
        send_focus();
        CHECK(run("wait") && document_is(content) && entry->generation > generation);
        CHECK(!app_document_is_unsaved(&app, active_document()) && !entry->has_reloaded_document);
    }
    app_end();
}

int main() {
    app_tests_begin();
    tree = test_path(&files, "tree");
    CHECK(mkdir(test_c_string(tree), 0755) == 0);

    test_reload_that_fails();
    test_watch_flood();
    test_reload_for_room_waits_for_a_save();
    test_changes_in_a_row();

    test_files_end(&files);
    return test_finish("app_core_reload");
}
