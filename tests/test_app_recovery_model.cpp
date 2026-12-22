#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include "app/session.h"
#include "app_test_helpers.h"

// The application against a model of what its recovery files owe the user. Random steps with
// fixed seeds: typing, pauses, saves, undo, closing tabs with each answer, changes on disk made by
// another program, a second editor that starts over the same user directory, kills at any
// frame, quits, starts, and each answer to each question. After every step:
//   - the files of the project are, byte for byte and with the inode, mode and times they had,
//     what the model made them: only a save the model asked for changes one;
//   - the recovery directory holds exactly one recovery file for every text the model owes (an
//     unsaved document whose text was left alone for the idle delay, a text an earlier editor left
//     that was not restored or discarded yet), with exactly its bytes, and none for anything else;
//   - the state directory lets no other user in, and holds no link and nothing half written.
// The model reads the recovery files itself, by the format file/file_document_recovery.cpp states.

constexpr uint32_t TEXT_CAPACITY = 4608;
constexpr uint32_t MODEL_FILE_COUNT = 4;
constexpr uint32_t NO_FILE = MODEL_FILE_COUNT;
constexpr uint32_t OWED_LIMIT = 96;
constexpr uint32_t ALLOWED_LIMIT = 48;
constexpr uint32_t MODEL_DOCUMENT_LIMIT = 48;
constexpr uint32_t FOUND_LIMIT = 256;

struct Text {
    uint8_t bytes[TEXT_CAPACITY];
    uint32_t size;
};

struct ModelFile {
    String path;
    bool is_file;       // a regular file is at the path
    bool is_directory;
    Text bytes;
    uint32_t version;   // counts every change of what the path holds
    struct stat status;
};

// A text that an editor which runs no more left in a recovery file.
struct Owed {
    uint32_t id;
    uint32_t file_index;     // NO_FILE for the text of a document without a file
    Text text;
    uint32_t file_version;   // of the file the text was written against
    bool is_taken;           // the editor that runs has made the recovery file its own
};

// What the model knows of App.documents[index].
struct ModelDocument {
    bool is_known;
    uint32_t generation;
    uint32_t file_index;
    uint32_t loaded_version;    // of the file the document expects on disk
    bool is_unsaved;
    // The texts its recovery file may hold: every text since it was last seen in one.
    Text allowed[ALLOWED_LIMIT];
    uint32_t allowed_count;
    bool is_protected;          // a recovery file was seen or is due: one has to be there
    // A text restored beside its file may still be in the recovery file that names that file.
    uint32_t record_file_index;
    uint32_t record_file_version;
};

struct Found {
    String name;
    String path;
    String text;
    bool is_matched;
};

struct Counts {
    uint32_t kills, quits, starts, offered, restored_into, restored_beside, discarded, later, second_editors, saves;
};

static String project;
static Arena scratch;
static ModelFile model_files[MODEL_FILE_COUNT];
static Owed owed[OWED_LIMIT];
static uint32_t owed_count;
static ModelDocument model_documents[MODEL_DOCUMENT_LIMIT];
static uint32_t next_owed_id;
static Found found[FOUND_LIMIT];
static uint32_t found_count;
static Counts counts;
static uint64_t random_state;
static uint32_t step_number;

static uint32_t random_below(uint32_t limit) {
    random_state ^= random_state << 13;
    random_state ^= random_state >> 7;
    random_state ^= random_state << 17;
    return (uint32_t)((random_state >> 16) % limit);
}

static Text text_from(String bytes) {
    Text text = {};
    ASSERT(bytes.size <= TEXT_CAPACITY);
    if (bytes.size > 0) memcpy(text.bytes, bytes.data, bytes.size);
    text.size = (uint32_t)bytes.size;
    return text;
}

static bool text_is(const Text *text, String bytes) {
    return string_equals({text->bytes, text->size}, bytes);
}

static void settle() {
    for (uint32_t round = 0; round < 3; round += 1) {
        app_run_frame(&app, nullptr, 0);
        app_run_until_idle(&app);
    }
}

static String recovery_directory_path() {
    return test_user_path(&files, "state/recovery");
}

// Reads every recovery file of an unsaved document into `found`, and checks on the way that the
// recovery directory holds nothing else than lock files and those, each for its user only.
static void read_recovery_directory(bool should_be_settled) {
    found_count = 0;
    struct stat status;
    String state_path = test_user_path(&files, "state");
    if (lstat(test_c_string(state_path), &status) == 0) CHECK(S_ISDIR(status.st_mode) && (status.st_mode & 0077) == 0);
    String directory_path = recovery_directory_path();
    if (lstat(test_c_string(directory_path), &status) != 0) return;
    CHECK(S_ISDIR(status.st_mode) && (status.st_mode & 0777) == 0700);
    DIR *directory = opendir(test_c_string(directory_path));
    CHECK(directory != nullptr);
    if (directory == nullptr) return;
    for (struct dirent *entry = readdir(directory); entry != nullptr; entry = readdir(directory)) {
        String name = string_copy({(const uint8_t *)entry->d_name, entry->d_namlen}, &scratch);
        if (string_equals(name, string_literal(".")) || string_equals(name, string_literal(".."))) continue;
        String path = path_join(directory_path, name, &scratch);
        CHECK(lstat(test_c_string(path), &status) == 0);
        CHECK(S_ISREG(status.st_mode) && (status.st_mode & 0777) == 0600 && status.st_nlink == 1);
        if (string_ends_with(name, string_literal(".owner"))) continue;
        bool is_unsaved_file = string_ends_with(name, string_literal(".unsaved"));
        if (!is_unsaved_file) {
            // A partial file or the record of a save, while a job is at work.
            CHECK(!should_be_settled);
            if (should_be_settled) printf("step %u: left in the recovery directory: %s\n", step_number, entry->d_name);
            continue;
        }
        String bytes;
        test_file_read(path, &scratch, &bytes);
        CHECK(bytes.data != nullptr && bytes.size >= 96);
        if (bytes.data == nullptr || bytes.size < 96 || found_count == FOUND_LIMIT) continue;
        uint32_t path_size = 0;
        uint64_t content_size = 0;
        memcpy(&path_size, bytes.data + 20, sizeof(path_size));
        memcpy(&content_size, bytes.data + 72, sizeof(content_size));
        bool is_whole = string_starts_with(bytes, string_literal("cx unsaved text\n")) &&
                        88 + (uint64_t)path_size + 8 + content_size == bytes.size;
        CHECK(is_whole);
        if (!is_whole) continue;
        Found *item = &found[found_count];
        item->name = name;
        item->path = string_slice(bytes, 88, 88 + path_size);
        item->text = string_slice(bytes, 88 + path_size + 8, bytes.size);
        item->is_matched = false;
        found_count += 1;
    }
    closedir(directory);
}

static Found *find_unmatched(String path, String text) {
    for (uint32_t index = 0; index < found_count; index += 1) {
        Found *item = &found[index];
        if (!item->is_matched && string_equals(item->path, path) && string_equals(item->text, text)) return item;
    }
    return nullptr;
}

static String model_file_path(uint32_t file_index) {
    return file_index == NO_FILE ? String{} : model_files[file_index].path;
}

static uint32_t model_file_find(String path) {
    for (uint32_t index = 0; index < MODEL_FILE_COUNT; index += 1) {
        if (string_equals(model_files[index].path, path)) return index;
    }
    return NO_FILE;
}

// The files of the project are what the model made them, and nothing else is in the project.
static void check_project_files() {
    uint32_t entry_count = 0;
    for (uint32_t index = 0; index < MODEL_FILE_COUNT; index += 1) {
        const ModelFile *file = &model_files[index];
        struct stat status;
        bool is_present = lstat(test_c_string(file->path), &status) == 0;
        CHECK(is_present == (file->is_file || file->is_directory));
        if (!is_present) continue;
        entry_count += 1;
        CHECK(S_ISDIR(status.st_mode) == file->is_directory && S_ISREG(status.st_mode) == file->is_file);
        if (!file->is_file || !S_ISREG(status.st_mode)) continue;
        bool is_untouched = status.st_ino == file->status.st_ino && status.st_mode == file->status.st_mode &&
                            status.st_size == file->status.st_size && status.st_nlink == 1 &&
                            status.st_mtimespec.tv_sec == file->status.st_mtimespec.tv_sec &&
                            status.st_mtimespec.tv_nsec == file->status.st_mtimespec.tv_nsec;
        CHECK(is_untouched);
        CHECK(test_file_equals(file->path, {file->bytes.bytes, file->bytes.size}));
        if (!is_untouched) printf("step %u: %s was touched\n", step_number, test_c_string(file->path));
    }
    CHECK(test_directory_entry_count(project) == entry_count);
}

static void model_file_note(uint32_t file_index) {
    ModelFile *file = &model_files[file_index];
    file->version += 1;
    file->is_file = false;
    file->is_directory = false;
    if (lstat(test_c_string(file->path), &file->status) != 0) return;
    file->is_directory = S_ISDIR(file->status.st_mode);
    file->is_file = S_ISREG(file->status.st_mode);
    if (file->is_file) file->bytes = text_from(test_file_bytes(&files, file->path));
}

static String document_text(uint32_t document_index) {
    return document_bytes(&app.documents[document_index].document, &scratch);
}

static void model_document_allow(ModelDocument *document, String text) {
    if (document->allowed_count > 0 && text_is(&document->allowed[document->allowed_count - 1], text)) return;
    ASSERT(document->allowed_count < ALLOWED_LIMIT);
    document->allowed[document->allowed_count] = text_from(text);
    document->allowed_count += 1;
}

// Brings the model's documents up to what the application holds now. Whether a document is
// unsaved is the application's word; what a save or a reload did to a file is checked elsewhere.
static void model_note_documents() {
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT; index += 1) {
        const AppDocument *entry = &app.documents[index];
        bool is_open = entry->is_used && entry->is_loaded && !entry->is_closing && !entry->is_removed_file;
        ASSERT(!is_open || index < MODEL_DOCUMENT_LIMIT);
        if (index >= MODEL_DOCUMENT_LIMIT) continue;
        ModelDocument *document = &model_documents[index];
        if (!is_open) {
            if (document->is_known) *document = {};
            continue;
        }
        uint32_t file_index = model_file_find(app_document_path(&app, index));
        if (!document->is_known || document->generation != entry->generation || document->file_index != file_index) {
            *document = {};
            document->is_known = true;
            document->generation = entry->generation;
            document->file_index = file_index;
            document->record_file_index = file_index;
            document->loaded_version = file_index == NO_FILE ? 0 : model_files[file_index].version;
            document->record_file_version = document->loaded_version;
        }
        bool is_unsaved = app_document_is_unsaved(&app, index);
        if (!is_unsaved) {
            document->allowed_count = 0;
            document->is_protected = false;
            document->record_file_index = file_index;
            // A document that holds what its file holds expects that file: it was loaded from it
            // or saved to it. One that was undone to an earlier saved state waits for its reload.
            if (file_index != NO_FILE && model_files[file_index].is_file &&
                text_is(&model_files[file_index].bytes, document_text(index))) {
                document->loaded_version = model_files[file_index].version;
            }
            document->record_file_version = document->loaded_version;
        } else {
            model_document_allow(document, document_text(index));
        }
        document->is_unsaved = is_unsaved;
    }
}

// Finds the recovery file of an unsaved document among what was read; `document` then knows which
// of its texts the file holds.
static Found *model_document_match(ModelDocument *document) {
    for (uint32_t allowed_index = document->allowed_count; allowed_index > 0; allowed_index -= 1) {
        String text = {document->allowed[allowed_index - 1].bytes, document->allowed[allowed_index - 1].size};
        Found *item = find_unmatched(model_file_path(document->file_index), text);
        if (item == nullptr && document->record_file_index != document->file_index) {
            item = find_unmatched(model_file_path(document->record_file_index), text);
        }
        if (item == nullptr) continue;
        item->is_matched = true;
        // A later recovery file never holds an earlier text.
        uint32_t kept_count = document->allowed_count - (allowed_index - 1);
        memmove(&document->allowed[0], &document->allowed[allowed_index - 1], kept_count * sizeof(Text));
        document->allowed_count = kept_count;
        document->is_protected = true;
        return item;
    }
    return nullptr;
}

// Takes the owed texts out of what was read. One that is gone is allowed to be gone only when
// no running editor had it and the file of its document holds exactly that text by now.
static void match_owed() {
    uint32_t kept_count = 0;
    for (uint32_t index = 0; index < owed_count; index += 1) {
        Owed *item = &owed[index];
        Found *file = find_unmatched(model_file_path(item->file_index), {item->text.bytes, item->text.size});
        if (file != nullptr) {
            file->is_matched = true;
            owed[kept_count] = *item;
            kept_count += 1;
            continue;
        }
        bool is_saved = !item->is_taken && item->file_index != NO_FILE && model_files[item->file_index].is_file &&
                        text_is(&model_files[item->file_index].bytes, {item->text.bytes, item->text.size});
        CHECK(is_saved);
        if (!is_saved) printf("step %u: an owed text of %u bytes is gone\n", step_number, item->text.size);
    }
    owed_count = kept_count;
}

static void check_nothing_else_found() {
    for (uint32_t index = 0; index < found_count; index += 1) {
        CHECK(found[index].is_matched);
        if (!found[index].is_matched) {
            printf("step %u: a recovery file for nothing: %.*s, path \"%.*s\", %llu bytes\n", step_number,
                   (int)found[index].name.size, (const char *)found[index].name.data, (int)found[index].path.size,
                   (const char *)found[index].path.data, (unsigned long long)found[index].text.size);
        }
    }
}

// The invariants while the application runs and is idle. With `is_left_alone` every unsaved
// document was left unchanged for the idle delay.
static void check_running(bool is_left_alone) {
    uint64_t used_size = scratch.used_size;
    check_project_files();
    model_note_documents();
    read_recovery_directory(true);
    match_owed();
    for (uint32_t index = 0; index < MODEL_DOCUMENT_LIMIT; index += 1) {
        ModelDocument *document = &model_documents[index];
        if (!document->is_known || !document->is_unsaved) continue;
        bool was_protected = document->is_protected;
        const Found *file = model_document_match(document);
        CHECK(file != nullptr || (!was_protected && !is_left_alone));
        if (file == nullptr && (was_protected || is_left_alone)) {
            printf("step %u: no recovery file for the unsaved document %u\n", step_number, index);
        }
        if (!is_left_alone) continue;
        // Exactly its bytes, for the document it is in now.
        CHECK(file != nullptr && document->allowed_count == 1 && text_is(&document->allowed[0], document_text(index)));
        CHECK(file != nullptr && string_equals(file->path, model_file_path(document->file_index)));
        document->record_file_index = document->file_index;
        document->record_file_version = document->loaded_version;
    }
    check_nothing_else_found();
    arena_rewind(&scratch, used_size);
}

static void pass_idle_delay() {
    app.headless_time_nanoseconds += DOCUMENT_RECOVERY_IDLE_NANOSECONDS + APP_HEADLESS_FRAME_NANOSECONDS;
    settle();
    // A text restored beside its file gets its own record in a second write.
    app.headless_time_nanoseconds += DOCUMENT_RECOVERY_IDLE_NANOSECONDS + APP_HEADLESS_FRAME_NANOSECONDS;
    settle();
    check_running(true);
}

// After the application is gone, however it went: what its unsaved documents had in recovery
// files is owed from now on. `is_quit`: the user went through a quit, so nothing of them is left.
static void model_end_application(bool is_quit) {
    uint64_t used_size = scratch.used_size;
    check_project_files();
    read_recovery_directory(true);
    match_owed();
    for (uint32_t index = 0; index < owed_count; index += 1) owed[index].is_taken = false;
    for (uint32_t index = 0; index < MODEL_DOCUMENT_LIMIT; index += 1) {
        ModelDocument *document = &model_documents[index];
        if (!document->is_known || !document->is_unsaved || is_quit) continue;
        bool was_protected = document->is_protected;
        const Found *file = model_document_match(document);
        CHECK(file != nullptr || !was_protected);
        if (file == nullptr && was_protected)
            printf("step %u: the unsaved text of document %u is lost\n", step_number, index);
        if (file == nullptr) continue;
        ASSERT(owed_count < OWED_LIMIT);
        Owed *item = &owed[owed_count];
        *item = {};
        next_owed_id += 1;
        item->id = next_owed_id;
        item->text = document->allowed[0];
        // The file names the file of the document, or still the one its text was restored beside.
        bool is_own_record = string_equals(file->path, model_file_path(document->file_index));
        item->file_index = is_own_record ? document->file_index : document->record_file_index;
        item->file_version = is_own_record ? document->loaded_version : document->record_file_version;
        owed_count += 1;
    }
    check_nothing_else_found();
    memset(model_documents, 0, sizeof(model_documents));
    arena_rewind(&scratch, used_size);
}

static void kill_application() {
    model_note_documents();
    session_abandon(&app);
    app_end();
    counts.kills += 1;
    model_end_application(false);
}

// What a save of a document would write, taken before the step that may save it.
struct PossibleSave {
    uint32_t document_index;
    uint32_t generation;
    uint32_t file_index;
    Text text;
};

static PossibleSave possible_save_take(uint32_t document_index) {
    PossibleSave save = {};
    save.document_index = document_index;
    save.generation = app.documents[document_index].generation;
    save.file_index = model_file_find(app_document_path(&app, document_index));
    save.text = text_from(document_text(document_index));
    return save;
}

// The save may have happened: its file then holds its text, and nothing else is different.
static void model_note_possible_save(const PossibleSave *save) {
    if (save->file_index == NO_FILE) return;
    ModelFile *file = &model_files[save->file_index];
    struct stat status;
    bool is_present = lstat(test_c_string(file->path), &status) == 0;
    bool was_present = file->is_file || file->is_directory;
    bool is_changed = is_present != was_present ||
                      (is_present && (status.st_ino != file->status.st_ino || status.st_size != file->status.st_size ||
                                      status.st_mtimespec.tv_nsec != file->status.st_mtimespec.tv_nsec ||
                                      status.st_mtimespec.tv_sec != file->status.st_mtimespec.tv_sec));
    if (!is_changed) return;
    CHECK(test_file_equals(file->path, {save->text.bytes, save->text.size}));
    model_file_note(save->file_index);
    counts.saves += 1;
    ModelDocument *document = &model_documents[save->document_index];
    if (document->is_known && document->generation == save->generation) document->loaded_version = file->version;
}

static bool answer(const char *label) {
    char step[64];
    snprintf(step, sizeof(step), "answer %s", label);
    return run(step);
}

static bool question_has_button(const char *label) {
    for (uint32_t index = 0; app.question.is_open && index < app.question.button_count; index += 1) {
        String button = {app.question.button_labels[index], app.question.button_label_sizes[index]};
        if (string_equals(button, string_from_c_string(label))) return true;
    }
    return false;
}

// Answers what a save or a close asks until nothing is asked any more.
static void answer_document_questions(const PossibleSave *save, bool should_discard) {
    uint32_t document_index = save->document_index;
    for (uint32_t round = 0; round < 8 && app.question.is_open; round += 1) {
        if (question_has_button("Discard") && question_has_button("Save")) {
            bool has_file = app.documents[document_index].path_size > 0;
            CHECK(answer(should_discard || !has_file ? "Discard" : "Save"));
        } else if (question_has_button("Overwrite")) {
            uint32_t choice = random_below(3);
            CHECK(answer(choice == 0 ? "Overwrite" : choice == 1 ? "Reload" : "Cancel"));
        } else if (question_has_button("Cancel")) {
            CHECK(answer("Cancel"));
        } else {
            CHECK(answer("OK"));
        }
        settle();
        model_note_possible_save(save);
    }
}

static void quit_application() {
    model_note_documents();
    PlatformEvent quit = {};
    quit.kind = PlatformEventKind::QuitRequest;
    app_run_frame(&app, &quit, 1);
    settle();
    for (uint32_t round = 0; round < 64 && !app.should_quit; round += 1) {
        if (!app.question.is_open) {
            settle();
            continue;
        }
        uint32_t document_index = app.asked_document_index;
        CHECK(document_index != INVALID_INDEX && question_has_button("Discard"));
        if (document_index == INVALID_INDEX) break;
        const ModelDocument *document = &model_documents[document_index];
        // A save that would ask about the file on disk is not part of a quit here.
        bool is_file_as_loaded = document->file_index != NO_FILE && model_files[document->file_index].is_file &&
                                 model_files[document->file_index].version == document->loaded_version;
        bool should_discard = !is_file_as_loaded || random_below(2) == 0;
        PossibleSave save = possible_save_take(document_index);
        CHECK(answer(should_discard ? "Discard" : "Save"));
        settle();
        if (!should_discard) model_note_possible_save(&save);
    }
    CHECK(app.should_quit);
    app_end();
    counts.quits += 1;
    model_end_application(true);
}

// Another program changes a file of the project.
static void change_file_on_disk(bool should_report) {
    uint32_t file_index = random_below(MODEL_FILE_COUNT);
    ModelFile *file = &model_files[file_index];
    uint32_t choice = random_below(10);
    if (file->is_directory) {
        CHECK(rmdir(test_c_string(file->path)) == 0);
    } else if (file->is_file && choice == 0) {
        CHECK(unlink(test_c_string(file->path)) == 0);
    } else if (file->is_file && choice == 1) {
        CHECK(unlink(test_c_string(file->path)) == 0 && mkdir(test_c_string(file->path), 0755) == 0);
    } else {
        uint8_t bytes[96];
        uint32_t size = 8 + random_below(80);
        for (uint32_t offset = 0; offset < size; offset += 1) bytes[offset] = (uint8_t)('A' + random_below(26));
        bytes[size - 1] = '\n';
        // The size differs from before, so that the file is another one whatever its times say.
        if (file->is_file && size == file->bytes.size) size -= 1;
        CHECK(test_file_write(file->path, {bytes, size}));
    }
    model_file_note(file_index);
    if (should_report) {
        app_report_change(file->path);
        settle();
    }
}

// Another editor starts over the same user directory while this one runs, does what a start
// does, and dies. It gets nothing that the running editor has.
static void run_second_editor() {
    uint64_t used_size = scratch.used_size;
    FileRecoveryOwner other = {};
    CHECK(file_recovery_owner_open(&other) == FileResult::Ok);
    FileSaveLeftovers leftovers = {};
    CHECK(file_save_recover_leftovers(&scratch, &leftovers, nullptr) == FileResult::Ok);
    CHECK(leftovers.offered_count + leftovers.removed_count + leftovers.finished_count + leftovers.kept_count == 0);
    FileDocumentRecoveryList list = {};
    CHECK(file_document_recovery_list(&other, 64, &scratch, &list, nullptr) == FileResult::Ok);
    CHECK(list.set_aside_count == 0 && list.set_aside_failure_count == 0);
    uint32_t untaken_count = 0;
    for (uint32_t index = 0; index < owed_count; index += 1) untaken_count += owed[index].is_taken ? 0 : 1;
    CHECK(list.recovery_count <= untaken_count);
    for (uint32_t index = 0; index < list.recovery_count; index += 1) {
        const FileDocumentRecovery *recovery = &list.recoveries[index];
        bool is_owed = false;
        for (uint32_t owed_index = 0; owed_index < owed_count && !is_owed; owed_index += 1) {
            is_owed = !owed[owed_index].is_taken &&
                      string_equals(model_file_path(owed[owed_index].file_index), recovery->path) &&
                      owed[owed_index].text.size == recovery->size;
        }
        CHECK(is_owed);
    }
    file_recovery_owner_abandon(&other);
    counts.second_editors += 1;
    arena_rewind(&scratch, used_size);
}

static uint32_t next_untitled_document(const bool *was_used) {
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT; index += 1) {
        const AppDocument *entry = &app.documents[index];
        if (entry->is_used && entry->is_loaded && entry->path_size == 0 && !was_used[index]) return index;
    }
    return INVALID_INDEX;
}

// Starts the application over what the last one left and answers what it asks. False when the
// application was killed or quit in the middle of the questions.
static bool start_application() {
    String paths[1 + MODEL_FILE_COUNT];
    uint32_t path_count = 0;
    paths[path_count++] = project;
    for (uint32_t index = 0; index < MODEL_FILE_COUNT; index += 1) {
        if (model_files[index].is_file && random_below(3) != 0) paths[path_count++] = model_files[index].path;
    }
    app_begin_again(900, 600, 1.0f, paths, path_count);
    settle();
    counts.starts += 1;
    uint64_t used_size = scratch.used_size;

    // Nothing was applied unasked: every document holds what its file holds.
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT; index += 1) {
        if (app.documents[index].is_used && app.documents[index].is_loaded) CHECK(!app_document_is_unsaved(&app, index));
    }
    check_project_files();
    model_note_documents();

    // What is offered is owed, and what is owed is offered, as far as one start asks.
    const Session *session = &app.session;
    CHECK(session->recovery_count == 0);
    uint32_t offered_ids[SESSION_DOCUMENT_RECOVERY_LIMIT];
    for (uint32_t index = 0; index < session->document_recovery_count; index += 1) {
        const FileDocumentRecovery *recovery = &session->document_recoveries[index];
        String bytes;
        test_file_read(recovery->recovery_path, &scratch, &bytes);
        CHECK(bytes.data != nullptr && bytes.size >= recovery->size);
        String text = bytes.data != nullptr ? string_slice(bytes, bytes.size - recovery->size, bytes.size) : String{};
        offered_ids[index] = 0;
        for (uint32_t owed_index = 0; owed_index < owed_count; owed_index += 1) {
            Owed *item = &owed[owed_index];
            if (item->is_taken || !string_equals(model_file_path(item->file_index), recovery->path) ||
                !text_is(&item->text, text)) {
                continue;
            }
            item->is_taken = true;
            offered_ids[index] = item->id;
            break;
        }
        CHECK(offered_ids[index] != 0);
        if (offered_ids[index] == 0) {
            printf("step %u: offered and not owed: \"%.*s\", %llu bytes\n", step_number, (int)recovery->path.size,
                   (const char *)recovery->path.data, (unsigned long long)recovery->size);
        }
        counts.offered += 1;
    }
    if (session->document_recovery_count < SESSION_DOCUMENT_RECOVERY_LIMIT) {
        for (uint32_t owed_index = 0; owed_index < owed_count; owed_index += 1) {
            const Owed *item = &owed[owed_index];
            bool is_saved = item->file_index != NO_FILE && model_files[item->file_index].is_file &&
                            text_is(&model_files[item->file_index].bytes, {item->text.bytes, item->text.size});
            CHECK(item->is_taken || is_saved);
        }
    }
    arena_rewind(&scratch, used_size);
    check_running(false);

    for (uint32_t index = 0; index < session->document_recovery_count; index += 1) {
        CHECK(app.question.is_open && app.question.owner == QuestionOwner::Session);
        if (!app.question.is_open || offered_ids[index] == 0) break;
        uint32_t owed_index = INVALID_INDEX;
        const FileDocumentRecovery *recovery = &session->document_recoveries[index];
        for (uint32_t search_index = 0; search_index < owed_count; search_index += 1) {
            if (owed[search_index].id == offered_ids[index]) owed_index = search_index;
        }
        ASSERT(owed_index != INVALID_INDEX);
        Owed item = owed[owed_index];
        String question = {app.question.text, app.question.text_size};
        String mentioned = item.file_index == NO_FILE ? string_literal("without a file") : path_file_name(recovery->path);
        CHECK(string_find(question, mentioned, 0) != UINT64_MAX);
        uint32_t choice = random_below(20);
        if (choice == 0) {
            kill_application();
            return false;
        }
        if (choice == 1) {
            quit_application();
            return false;
        }
        if (choice < 6) {
            CHECK(answer("Later"));
            settle();
            counts.later += 1;
        } else if (choice < 10) {
            CHECK(answer("Discard"));
            settle();
            owed[owed_index] = owed[owed_count - 1];
            owed_count -= 1;
            counts.discarded += 1;
        } else {
            bool was_used[APP_DOCUMENT_LIMIT];
            for (uint32_t document_index = 0; document_index < APP_DOCUMENT_LIMIT; document_index += 1) {
                was_used[document_index] = app.documents[document_index].is_used;
            }
            const ModelFile *file = item.file_index != NO_FILE ? &model_files[item.file_index] : nullptr;
            uint32_t file_document_index = file != nullptr ? app_document_find(&app, file->path) : INVALID_INDEX;
            bool has_other_unsaved_text = file_document_index != INVALID_INDEX &&
                                          app.documents[file_document_index].is_loaded &&
                                          app_document_is_unsaved(&app, file_document_index);
            bool is_expected_file = file != nullptr && file->is_file && file->version == item.file_version;
            CHECK(answer("Restore"));
            settle();
            String text = {item.text.bytes, item.text.size};
            uint32_t document_index = INVALID_INDEX;
            if (is_expected_file && !has_other_unsaved_text) {
                // Into the document of the file, as one undo group over the text of the file.
                document_index = app_document_find(&app, file->path);
                CHECK(document_index != INVALID_INDEX && document_index == active_document());
                counts.restored_into += 1;
            } else {
                // Never laid over a file that is not the one the text was written against.
                document_index = next_untitled_document(was_used);
                CHECK(document_index != INVALID_INDEX && document_index == active_document());
                if (file != nullptr && file_document_index != INVALID_INDEX && !has_other_unsaved_text && file->is_file) {
                    CHECK(text_is(&file->bytes, document_text(file_document_index)));
                }
                counts.restored_beside += 1;
            }
            owed[owed_index] = owed[owed_count - 1];
            owed_count -= 1;
            if (document_index == INVALID_INDEX) continue;
            CHECK(string_equals(document_text(document_index), text) && app_document_is_unsaved(&app, document_index));
            model_note_documents();
            ModelDocument *document = &model_documents[document_index];
            document->allowed_count = 0;
            model_document_allow(document, text);
            // From the restore on, at every moment: a second kill loses nothing.
            document->is_protected = true;
            document->record_file_index = item.file_index;
            document->record_file_version = item.file_version;
            // While the next question is open the keys are the question's.
            if (is_expected_file && !has_other_unsaved_text && !app.question.is_open && random_below(2) == 0) {
                // One undo group: one undo is the text of the file, one redo the restored text.
                CHECK(run("key Command+Z"));
                CHECK(text_is(&file->bytes, document_text(document_index)) &&
                      !app_document_is_unsaved(&app, document_index));
                CHECK(run("key Shift+Command+Z"));
                CHECK(string_equals(document_text(document_index), text) && app_document_is_unsaved(&app, document_index));
                settle();
                // The undo took the recovery file away with the unsaved text; the redo owes a new one.
                document->is_protected = false;
            }
        }
        check_running(false);
    }
    CHECK(!app.question.is_open);
    return true;
}

static void edit_active_document() {
    uint32_t document_index = active_document();
    if (document_index == INVALID_INDEX || !app.documents[document_index].is_loaded) return;
    if (app.documents[document_index].is_read_only || app.documents[document_index].document.size > 4000) return;
    char step[48] = "text ";
    uint32_t size = 5;
    uint32_t letter_count = 1 + random_below(12);
    for (uint32_t index = 0; index < letter_count; index += 1) step[size++] = (char)('a' + random_below(26));
    step[size] = 0;
    CHECK(run(random_below(6) == 0 ? "key Return" : step));
}

static void run_steps(uint32_t step_count) {
    for (uint32_t step = 0; step < step_count; step += 1) {
        step_number += 1;
        uint32_t choice = random_below(100);
        uint32_t document_index = active_document();
        if (choice < 34) {
            edit_active_document();
        } else if (choice < 46) {
            pass_idle_delay();
            continue;
        } else if (choice < 52) {
            app.headless_time_nanoseconds += 300000000;
        } else if (choice < 60 && document_index != INVALID_INDEX && app.documents[document_index].path_size > 0) {
            PossibleSave save = possible_save_take(document_index);
            CHECK(run("key Command+S"));
            settle();
            model_note_possible_save(&save);
            answer_document_questions(&save, false);
        } else if (choice < 66 && document_index != INVALID_INDEX) {
            for (uint32_t round = 0; round < 40 && app_document_is_unsaved(&app, document_index); round += 1) {
                CHECK(run("key Command+Z"));
            }
        } else if (choice < 72) {
            CHECK(run("key Control+Tab"));
        } else if (choice < 77 && document_index != INVALID_INDEX) {
            PossibleSave save = possible_save_take(document_index);
            CHECK(run("key Command+W"));
            settle();
            answer_document_questions(&save, random_below(2) == 0);
        } else if (choice < 80) {
            CHECK(run("key Command+N"));
        } else if (choice < 88) {
            model_note_documents();
            change_file_on_disk(true);
        } else if (choice < 92) {
            settle();
            run_second_editor();
        } else if (choice < 97) {
            // A kill at whatever frame this is, with or without a job at work.
            kill_application();
            if (random_below(2) == 0) change_file_on_disk(false);
            while (!start_application()) {}
            continue;
        } else {
            quit_application();
            while (!start_application()) {}
            continue;
        }
        settle();
        check_running(false);
    }
}

static void run_model(uint64_t seed, uint32_t step_count) {
    random_state = seed * 0x9E3779B97F4A7C15ull + 1;
    step_number = 0;
    owed_count = 0;
    memset(model_documents, 0, sizeof(model_documents));
    project = test_directory_create(&files.arena);
    static const char *const names[MODEL_FILE_COUNT] = {"alpha.txt", "beta.py", "gamma.cpp", "delta.txt"};
    for (uint32_t index = 0; index < MODEL_FILE_COUNT; index += 1) {
        model_files[index] = {};
        model_files[index].path = join(project, names[index]);
        CHECK(test_file_write(model_files[index].path, string_literal("the saved text\nof a file\n")));
        model_file_note(index);
    }
    app_forget_last_run();
    while (!start_application()) {}
    run_steps(step_count);
    quit_application();
    // After a quit the user went through, a start is offered only what earlier editors left.
    uint32_t left_count = owed_count;
    while (!start_application()) {}
    CHECK(owed_count <= left_count);
    quit_application();
    app_forget_last_run();
    test_directory_remove(project);
}

int main(int argument_count, char **arguments) {
    app_tests_begin();
    scratch = arena_create(256ull << 20);
    uint64_t first_seed = argument_count > 1 ? strtoull(arguments[1], nullptr, 10) : 1;
    uint32_t seed_count = argument_count > 2 ? (uint32_t)strtoul(arguments[2], nullptr, 10) : 12;
    uint32_t step_count = argument_count > 3 ? (uint32_t)strtoul(arguments[3], nullptr, 10) : 80;
    for (uint64_t seed = first_seed; seed < first_seed + seed_count; seed += 1) {
        uint64_t failed_before = test_failure_count;
        run_model(seed, step_count);
        if (test_failure_count != failed_before) printf("seed %llu failed\n", (unsigned long long)seed);
    }
    printf("%u kills, %u quits, %u starts, %u second editors, %u saves; %u recovery files offered: %u restored into "
           "the document, %u beside it, %u discarded, %u later\n",
           counts.kills, counts.quits, counts.starts, counts.second_editors, counts.saves, counts.offered,
           counts.restored_into, counts.restored_beside, counts.discarded, counts.later);
    arena_destroy(&scratch);
    test_files_end(&files);
    return test_finish("app_recovery_model");
}
