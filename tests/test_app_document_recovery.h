#pragma once

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include "app/session.h"
#include "app_test_helpers.h"

// What the tests of recovery files share: the recovery directory as the next start would find it.

static inline String recovery_directory() {
    return test_user_path(&files, "state/recovery");
}

// The entries of the recovery directory whose names end with `suffix`; `path` gets one of them.
static inline uint32_t recovery_entry_count(const char *suffix, String *path) {
    if (path != nullptr) *path = {};
    DIR *directory = opendir(test_c_string(recovery_directory()));
    if (directory == nullptr) return 0;
    uint32_t count = 0;
    String suffix_text = string_from_c_string(suffix);
    for (struct dirent *entry = readdir(directory); entry != nullptr; entry = readdir(directory)) {
        String name = {(const uint8_t *)entry->d_name, entry->d_namlen};
        if (!string_ends_with(name, suffix_text)) continue;
        count += 1;
        if (path != nullptr) *path = path_join(recovery_directory(), name, &files.arena);
    }
    closedir(directory);
    return count;
}

static inline uint32_t recovery_file_count() {
    return recovery_entry_count(".unsaved", nullptr);
}

// Whether the recovery directory holds exactly one recovery file of an unsaved document and its
// text, behind its record, is `text`.
static inline bool recovery_file_holds(String text) {
    String path = {};
    if (recovery_entry_count(".unsaved", &path) != 1) return false;
    String bytes = test_file_bytes(&files, path);
    return bytes.data != nullptr && bytes.size >= text.size &&
           string_equals(string_slice(bytes, bytes.size - text.size, bytes.size), text);
}

// Runs frames until the job of the recovery files has ended and nothing waits to be removed.
static inline void recovery_settle() {
    app_run_frame(&app, nullptr, 0);
    app_run_until_idle(&app);
    app_run_frame(&app, nullptr, 0);
    app_run_until_idle(&app);
}

// Lets `nanoseconds` pass and runs what is due then.
static inline void recovery_pass(uint64_t nanoseconds) {
    app.headless_time_nanoseconds += nanoseconds;
    recovery_settle();
}

static inline String active_text() {
    return document_bytes(&app.documents[active_document()].document, &files.arena);
}

// Ends the application as a kill does: none of its ending code touches the state directory, and
// its lock on the recovery directory goes as with a process that dies.
static inline void app_kill() {
    app_run_until_idle(&app);
    session_abandon(&app);
    app_end();
}

static inline String question_text() {
    return app.question.is_open ? String{app.question.text, app.question.text_size} : String{};
}

static inline bool question_mentions(const char *text) {
    return string_find(question_text(), string_from_c_string(text), 0) != UINT64_MAX;
}

// Edits the active document, waits until its recovery file is written, and kills the application.
static inline void type_and_kill(const char *script) {
    CHECK(run(script));
    recovery_pass(DOCUMENT_RECOVERY_IDLE_NANOSECONDS);
    app_kill();
}
