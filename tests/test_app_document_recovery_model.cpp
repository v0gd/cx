#include "test_app_document_recovery.h"

// The user types, waits, saves, undoes and closes; the editor is killed or ends in order; another
// program changes files while no editor runs; the next start asks and gets random answers. All of
// it in random order, against a model of what the user is owed:
//   - a file holds what the user saved or what the other program put there, and nothing else
//     appears beside it: nothing of this part writes, renames or removes a file of the user;
//   - text that was typed and then left alone for the idle delay is offered by the start after a
//     kill, once, for the file it was typed into, whatever happened in between;
//   - text that the user saved, undid, discarded, or went through a quit with is never offered;
//   - what the user answered "Later" to is offered again, and what was restored stays offered
//     until its document is saved or discarded;
//   - restored text goes into the document of its file when that file is as the text expects it
//     and the document has no other unsaved text, and otherwise into a document without a file.
// Text that was typed less than the idle delay before a kill may be lost: the model allows a
// recovery file that holds any text the document had since the last wait.

constexpr uint32_t FILE_COUNT = 3;
constexpr uint32_t OFFER_LIMIT = 48;
constexpr uint32_t TEXT_LIMIT = 6;
constexpr uint32_t UNTITLED_LIMIT = 24;
constexpr uint32_t STEP_COUNT = 70;

// A recovery file as the model expects it.
struct Offer {
    bool is_used;
    bool has_file;              // the file was written for certain: the last wait saw its text
    bool is_seen;               // by the start that is being checked
    uint32_t file_index;        // of the path in its record; INVALID_INDEX for a document without a file
    uint32_t file_version;      // FileModel.version that its record expects
    String texts[TEXT_LIMIT];   // what it may hold; the last is what its document holds
    uint32_t text_count;
};

struct FileModel {
    String path;
    String content;
    uint32_t version;           // counts what was put at the path
    // Of its document, while an editor runs.
    String text;
    bool is_unsaved;
    uint32_t offer_index;
};

struct Model {
    FileModel files[FILE_COUNT];
    Offer offers[OFFER_LIMIT];
    // The offers of the documents without a file that the editor which runs holds.
    uint32_t untitled_offers[UNTITLED_LIMIT];
    uint32_t untitled_count;
    bool is_running;
    uint32_t token_count;
};

struct Counts {
    uint32_t kills;
    uint32_t quits;
    uint32_t starts;
    uint32_t offered;
    uint32_t restored_into_document;
    uint32_t restored_beside;
    uint32_t discarded;
    uint32_t later;
    uint32_t lost_before_the_delay;
};

static String directory;
static Model model;
static Counts counts;
static uint64_t random_state;

static uint32_t random_below(uint32_t limit) {
    return (uint32_t)(random_next(&random_state) % limit);
}

static String next_token(const char *kind) {
    char token[64];
    model.token_count += 1;
    // Of varying length, so that what another program writes differs in size as well.
    snprintf(token, sizeof(token), "%s%u%.*s ", kind, model.token_count, (int32_t)(model.token_count % 7), "xxxxxxx");
    return string_copy(string_from_c_string(token), &files.arena);
}

static String concatenate(String first, String second) {
    StringBuilder builder = string_builder_create(first.size + second.size + 1, &files.arena);
    string_builder_append(&builder, first);
    string_builder_append(&builder, second);
    return string_builder_string(&builder);
}

static uint32_t offer_allocate(uint32_t file_index, uint32_t file_version, String text) {
    for (uint32_t index = 0; index < OFFER_LIMIT; index += 1) {
        Offer *offer = &model.offers[index];
        if (offer->is_used) continue;
        *offer = {};
        offer->is_used = true;
        offer->file_index = file_index;
        offer->file_version = file_version;
        offer->texts[0] = text;
        offer->text_count = 1;
        return index;
    }
    return INVALID_INDEX;
}

static uint32_t offer_count() {
    uint32_t count = 0;
    for (uint32_t index = 0; index < OFFER_LIMIT; index += 1) count += model.offers[index].is_used ? 1 : 0;
    return count;
}

static String offer_text(const Offer *offer) {
    return offer->texts[offer->text_count - 1];
}

static void offer_add_text(Offer *offer, String text) {
    if (offer->text_count == TEXT_LIMIT) {
        // The oldest may only be forgotten when the file holds a later one for certain.
        ASSERT(offer->has_file);
        for (uint32_t index = 1; index < TEXT_LIMIT; index += 1) offer->texts[index - 1] = offer->texts[index];
        offer->text_count -= 1;
    }
    offer->texts[offer->text_count] = text;
    offer->text_count += 1;
}

// Whether a recovery file holds `text` behind its record.
static bool recovery_files_hold(String text) {
    DIR *recovery = opendir(test_c_string(recovery_directory()));
    if (recovery == nullptr) return false;
    bool is_held = false;
    for (struct dirent *entry = readdir(recovery); entry != nullptr && !is_held; entry = readdir(recovery)) {
        String name = {(const uint8_t *)entry->d_name, entry->d_namlen};
        if (!string_ends_with(name, string_literal(".unsaved"))) continue;
        uint64_t used_size = files.arena.used_size;
        String bytes = test_file_bytes(&files, path_join(recovery_directory(), name, &files.arena));
        is_held = bytes.data != nullptr && bytes.size >= text.size &&
                  string_equals(string_slice(bytes, bytes.size - text.size, bytes.size), text);
        arena_rewind(&files.arena, used_size);
    }
    closedir(recovery);
    return is_held;
}

// What holds whatever the step was.
static void check_world() {
    CHECK(test_directory_entry_count(directory) == FILE_COUNT);
    for (uint32_t index = 0; index < FILE_COUNT; index += 1) {
        const FileModel *file = &model.files[index];
        CHECK(test_file_equals(file->path, file->content));
        if (!model.is_running) continue;
        uint32_t document_index = app_document_find(&app, file->path);
        CHECK(document_index != INVALID_INDEX);
        if (document_index == INVALID_INDEX) continue;
        uint64_t used_size = files.arena.used_size;
        CHECK(string_equals(document_bytes(&app.documents[document_index].document, &files.arena), file->text));
        arena_rewind(&files.arena, used_size);
        CHECK(app_document_is_unsaved(&app, document_index) == file->is_unsaved);
    }
    CHECK(!model.is_running || !app.question.is_open);
}

static void show_file(uint32_t file_index) {
    CHECK(app_open_path(&app, model.files[file_index].path));
    app_run_until_idle(&app);
    CHECK(app_document_find(&app, model.files[file_index].path) == active_document());
}

// Every unsaved document has been left alone for the idle delay: its recovery file holds its text.
static void step_wait() {
    for (uint32_t round = 0; round < FILE_COUNT + model.untitled_count + 2; round += 1) {
        recovery_pass(DOCUMENT_RECOVERY_IDLE_NANOSECONDS);
    }
    for (uint32_t index = 0; index < FILE_COUNT + model.untitled_count; index += 1) {
        bool is_file = index < FILE_COUNT;
        uint32_t offer_index = is_file ? model.files[index].offer_index : model.untitled_offers[index - FILE_COUNT];
        if (offer_index == INVALID_INDEX) continue;
        Offer *offer = &model.offers[offer_index];
        offer->texts[0] = offer_text(offer);
        offer->text_count = 1;
        offer->has_file = true;
        // The record of a document without a file names none, whatever file its text came from.
        if (!is_file) offer->file_index = INVALID_INDEX;
    }
    CHECK(recovery_file_count() == offer_count());
    for (uint32_t index = 0; index < OFFER_LIMIT; index += 1) {
        if (model.offers[index].is_used) CHECK(recovery_files_hold(offer_text(&model.offers[index])));
    }
}

static void step_type(uint32_t file_index) {
    FileModel *file = &model.files[file_index];
    if (file->offer_index == INVALID_INDEX && offer_count() >= SESSION_DOCUMENT_RECOVERY_LIMIT - 2) return;
    // Before the model would lose count of what the recovery file may hold.
    if (file->offer_index != INVALID_INDEX && model.offers[file->offer_index].text_count == TEXT_LIMIT) step_wait();
    show_file(file_index);
    String token = next_token("typed");
    char script[128];
    snprintf(script, sizeof(script), "key Command+Up\ntext %.*s\nwait", (int32_t)token.size, (const char *)token.data);
    CHECK(run(script));
    file->text = concatenate(token, file->text);
    file->is_unsaved = true;
    if (file->offer_index == INVALID_INDEX) {
        file->offer_index = offer_allocate(file_index, file->version, file->text);
    } else {
        offer_add_text(&model.offers[file->offer_index], file->text);
    }
}

static void file_becomes_saved(FileModel *file) {
    file->is_unsaved = false;
    if (file->offer_index != INVALID_INDEX) model.offers[file->offer_index] = {};
    file->offer_index = INVALID_INDEX;
}

static void step_save(uint32_t file_index) {
    FileModel *file = &model.files[file_index];
    if (!file->is_unsaved) return;
    show_file(file_index);
    CHECK(run("key Command+S\nwait"));
    file->content = file->text;
    file->version += 1;
    file_becomes_saved(file);
    // At once: a kill right after the save finds no recovery file of the saved text.
    CHECK(!recovery_files_hold(file->text));
}

static void step_undo_to_saved_state(uint32_t file_index) {
    FileModel *file = &model.files[file_index];
    if (!file->is_unsaved) return;
    show_file(file_index);
    for (uint32_t press = 0; press < 64 && app_document_is_unsaved(&app, active_document()); press += 1) {
        CHECK(run("key Command+Z\nwait"));
    }
    file->text = file->content;
    file_becomes_saved(file);
}

static void step_close_with_discard(uint32_t file_index) {
    FileModel *file = &model.files[file_index];
    if (!file->is_unsaved) return;
    show_file(file_index);
    String discarded_text = file->text;
    CHECK(run("key Command+W\nwait\nanswer Discard\nwait"));
    CHECK(!recovery_files_hold(discarded_text));
    file->text = file->content;
    file_becomes_saved(file);
    show_file(file_index);
}

// A document without a file that the editor holds from now on, and is active.
static void untitled_add(uint32_t offer_index) {
    ASSERT(model.untitled_count < UNTITLED_LIMIT);
    model.untitled_offers[model.untitled_count] = offer_index;
    model.untitled_count += 1;
    CHECK(app.documents[active_document()].path_size == 0);
    CHECK(string_equals(active_text(), offer_text(&model.offers[offer_index])));
    // While it is in front, sometimes: more text, or closed with "Discard". Not while the next
    // question of the start is open, which takes the keys.
    uint32_t choice = app.question.is_open ? 2 : random_below(4);
    if (choice == 0) {
        String token = next_token("more");
        char script[128];
        snprintf(script, sizeof(script), "key Command+Up\ntext %.*s\nwait", (int32_t)token.size, (const char *)token.data);
        CHECK(run(script));
        Offer *offer = &model.offers[offer_index];
        offer_add_text(offer, concatenate(token, offer->texts[offer->text_count - 1]));
        CHECK(string_equals(active_text(), offer_text(offer)));
    } else if (choice == 1) {
        String discarded_text = offer_text(&model.offers[offer_index]);
        CHECK(run("key Command+W\nwait\nanswer Discard\nwait"));
        CHECK(!recovery_files_hold(discarded_text));
        model.offers[offer_index] = {};
        model.untitled_count -= 1;
    }
}

static void step_new_document() {
    if (model.untitled_count >= UNTITLED_LIMIT || offer_count() >= SESSION_DOCUMENT_RECOVERY_LIMIT - 2) return;
    String token = next_token("new");
    char script[128];
    snprintf(script, sizeof(script), "key Command+N\nwait\ntext %.*s\nwait", (int32_t)token.size, (const char *)token.data);
    CHECK(run(script));
    untitled_add(offer_allocate(INVALID_INDEX, 0, token));
}

static void editor_is_gone() {
    model.is_running = false;
    model.untitled_count = 0;
    for (uint32_t index = 0; index < FILE_COUNT; index += 1) {
        model.files[index].offer_index = INVALID_INDEX;
        model.files[index].is_unsaved = false;
    }
}

static void step_kill() {
    counts.kills += 1;
    app_kill();
    editor_is_gone();
}

// The quit the user went through: every unsaved document is given up with "Discard".
static void step_quit() {
    PlatformEvent quit = {};
    quit.kind = PlatformEventKind::QuitRequest;
    app_run_frame(&app, &quit, 1);
    app_run_until_idle(&app);
    for (uint32_t round = 0; round < 64 && app.question.is_open; round += 1) {
        CHECK(run("answer Discard\nwait"));
    }
    CHECK(app.should_quit);
    counts.quits += 1;
    for (uint32_t index = 0; index < FILE_COUNT + model.untitled_count; index += 1) {
        uint32_t offer_index =
            index < FILE_COUNT ? model.files[index].offer_index : model.untitled_offers[index - FILE_COUNT];
        if (offer_index != INVALID_INDEX) model.offers[offer_index] = {};
    }
    app_end();
    editor_is_gone();
    CHECK(recovery_file_count() == offer_count());
    if (offer_count() == 0) CHECK(!test_path_exists(recovery_directory()));
}

static void step_other_program_writes(uint32_t file_index) {
    FileModel *file = &model.files[file_index];
    file->content = concatenate(next_token("written by another program"), string_literal("\n"));
    file->version += 1;
    CHECK(test_file_write(file->path, file->content));
}

// The offer that the recovery the start listed at `recovery_index` is, or INVALID_INDEX.
static uint32_t offer_find(uint32_t recovery_index, String *text) {
    const FileDocumentRecovery *recovery = &app.session.document_recoveries[recovery_index];
    uint32_t file_index = INVALID_INDEX;
    for (uint32_t index = 0; index < FILE_COUNT; index += 1) {
        if (string_equals(recovery->path, model.files[index].path)) file_index = index;
    }
    CHECK((file_index == INVALID_INDEX) == (recovery->path.size == 0));
    FileContent content = {};
    CHECK(file_document_recovery_load(recovery, &content, nullptr) == FileResult::Ok);
    *text = string_copy(content.text.bytes, &files.arena);
    file_content_destroy(&content);
    for (uint32_t index = 0; index < OFFER_LIMIT; index += 1) {
        Offer *offer = &model.offers[index];
        if (!offer->is_used || offer->is_seen || offer->file_index != file_index) continue;
        for (uint32_t text_index = 0; text_index < offer->text_count; text_index += 1) {
            if (string_equals(offer->texts[text_index], *text)) return index;
        }
    }
    return INVALID_INDEX;
}

static void step_start() {
    String paths[FILE_COUNT];
    for (uint32_t index = 0; index < FILE_COUNT; index += 1) {
        paths[index] = model.files[index].path;
        model.files[index].text = model.files[index].content;
    }
    app_begin_again(900, 600, 1.0f, paths, FILE_COUNT);
    recovery_settle();
    model.is_running = true;

    // What the start found is what the model expects: nothing more, and nothing less.
    uint32_t recovery_count = app.session.document_recovery_count;
    counts.starts += 1;
    counts.offered += recovery_count;
    uint32_t offers[SESSION_DOCUMENT_RECOVERY_LIMIT];
    CHECK(recovery_count <= SESSION_DOCUMENT_RECOVERY_LIMIT && !app.session.has_more_document_recoveries);
    for (uint32_t index = 0; index < recovery_count; index += 1) {
        String text = {};
        offers[index] = offer_find(index, &text);
        CHECK(offers[index] != INVALID_INDEX);
        if (offers[index] == INVALID_INDEX) {
            printf("offered and not owed: %.*s\n", (int32_t)text.size, (const char *)text.data);
            continue;
        }
        Offer *offer = &model.offers[offers[index]];
        offer->is_seen = true;
        offer->has_file = true;
        offer->texts[0] = text;
        offer->text_count = 1;
    }
    for (uint32_t index = 0; index < OFFER_LIMIT; index += 1) {
        Offer *offer = &model.offers[index];
        if (!offer->is_used) continue;
        if (!offer->is_seen) {
            CHECK(!offer->has_file);
            if (offer->has_file) {
                String text = offer_text(offer);
                printf("owed and not offered: %.*s\n", (int32_t)text.size, (const char *)text.data);
            }
            *offer = {};
            counts.lost_before_the_delay += 1;
        }
        offer->is_seen = false;
    }
    CHECK(recovery_file_count() == offer_count() && recovery_count == offer_count());

    for (uint32_t asked_count = 0; asked_count < recovery_count; asked_count += 1) {
        CHECK(app.question.is_open && app.question.owner == QuestionOwner::Session);
        if (!app.question.is_open) break;
        uint32_t recovery_index = app.question.topic - app.session.recovery_count;
        CHECK(recovery_index < recovery_count);
        if (recovery_index >= recovery_count || offers[recovery_index] == INVALID_INDEX) break;
        uint32_t offer_index = offers[recovery_index];
        Offer *offer = &model.offers[offer_index];
        String text = offer_text(offer);
        uint32_t answer = random_below(10);
        if (answer < 3) {
            counts.later += 1;
            CHECK(run("answer Later"));
            recovery_settle();
            CHECK(recovery_files_hold(text));
        } else if (answer < 5) {
            counts.discarded += 1;
            CHECK(run("answer Discard"));
            CHECK(!recovery_files_hold(text));
            recovery_settle();
            *offer = {};
        } else {
            CHECK(run("answer Restore"));
            recovery_settle();
            FileModel *file = offer->file_index != INVALID_INDEX ? &model.files[offer->file_index] : nullptr;
            bool is_into_document = file != nullptr && file->version == offer->file_version && !file->is_unsaved;
            CHECK(string_equals(active_text(), text) && app_document_is_unsaved(&app, active_document()));
            CHECK(recovery_files_hold(text));
            counts.restored_into_document += is_into_document ? 1 : 0;
            counts.restored_beside += is_into_document ? 0 : 1;
            if (is_into_document) {
                CHECK(app_document_find(&app, file->path) == active_document());
                file->text = text;
                file->is_unsaved = true;
                file->offer_index = offer_index;
            } else {
                untitled_add(offer_index);
            }
        }
        app_run_until_idle(&app);
    }
    CHECK(!app.question.is_open);
    CHECK(recovery_file_count() == offer_count());
}

static void run_model(uint64_t seed) {
    uint64_t used_size = files.arena.used_size;
    random_state = seed;
    model = {};
    test_directory_empty(directory);
    app_forget_last_run();
    for (uint32_t index = 0; index < FILE_COUNT; index += 1) {
        char name[32];
        snprintf(name, sizeof(name), "file %u.txt", index);
        FileModel *file = &model.files[index];
        file->path = path_join(directory, string_from_c_string(name), &files.arena);
        file->content = concatenate(next_token("first"), string_literal("\n"));
        file->offer_index = INVALID_INDEX;
        CHECK(test_file_write(file->path, file->content));
    }
    uint64_t failure_count = test_failure_count;
    for (uint32_t step = 0; step < STEP_COUNT && test_failure_count == failure_count; step += 1) {
        uint32_t file_index = random_below(FILE_COUNT);
        uint32_t choice = random_below(100);
        const char *name = "";
        if (!model.is_running) {
            if (choice < 30) {
                name = "another program writes";
                step_other_program_writes(file_index);
            } else {
                name = "start";
                step_start();
            }
        } else if (choice < 38) {
            name = "type";
            step_type(file_index);
        } else if (choice < 58) {
            name = "wait";
            step_wait();
        } else if (choice < 66) {
            name = "save";
            step_save(file_index);
        } else if (choice < 73) {
            name = "undo to the saved state";
            step_undo_to_saved_state(file_index);
        } else if (choice < 78) {
            name = "close with Discard";
            step_close_with_discard(file_index);
        } else if (choice < 83) {
            name = "new document";
            step_new_document();
        } else if (choice < 95) {
            name = "kill";
            step_kill();
        } else {
            name = "quit";
            step_quit();
        }
        check_world();
        if (test_failure_count != failure_count) {
            printf("seed %llu failed at step %u: %s, file %u\n", (unsigned long long)seed, step, name, file_index);
        }
    }
    if (model.is_running) app_end();
    model.is_running = false;
    arena_rewind(&files.arena, used_size);
}

int main(int argument_count, char **arguments) {
    app_tests_begin();
    directory = join(files.directory, "model");
    CHECK(mkdir(test_c_string(directory), 0755) == 0);
    // With arguments: <first seed> <count of seeds>.
    uint64_t first_seed = argument_count > 1 ? strtoull(arguments[1], nullptr, 10) : 20261222;
    uint32_t seed_count = argument_count > 2 ? (uint32_t)strtoul(arguments[2], nullptr, 10) : (memory_is_guarded() ? 4 : 24);
    for (uint32_t index = 0; index < seed_count; index += 1) run_model(first_seed + index);
    printf("%u runs of %u steps: %u kills, %u quits, %u starts that were offered %u recovery files: %u restored into the "
           "document of the file, %u beside it or as a document without a file, %u discarded, %u left for later; %u "
           "texts were killed before the idle delay had passed\n",
           seed_count, STEP_COUNT, counts.kills, counts.quits, counts.starts, counts.offered, counts.restored_into_document,
           counts.restored_beside, counts.discarded, counts.later, counts.lost_before_the_delay);
    // The runs are worth something only when every way was gone.
    if (seed_count >= 4) {
        CHECK(counts.restored_into_document > 0 && counts.restored_beside > 0 && counts.discarded > 0 && counts.later > 0);
    }
    test_files_end(&files);
    return test_finish("app_document_recovery_model");
}
