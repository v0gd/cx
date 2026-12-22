#include <cstdio>
#include <cstdlib>
#include <sys/xattr.h>

#include "app/app.h"
#include "app/script.h"
#include "app_test_helpers.h"

// The world changes what is at the path of an open document while the user edits, saves, looks
// away and quits, in random order, against a model of what the user is owed:
//   - what is on disk is what the world put there, or what a save wrote that the user allowed:
//     nothing else changes, appears or goes away, and a file keeps its mode, its attribute, its
//     second name and its being a link;
//   - a save writes over what the world changed only after the user answered that it may;
//   - what the user typed stays in the document until it is saved or the user gives it up, and a
//     document that holds it counts as unsaved, so that closing asks.
// The world's changes fall between the frames of the application, never into a running job: that
// race is the subject of test_file_save_foreign_writes.

constexpr char ATTRIBUTE_NAME[] = "cx.test.kept";
constexpr char ATTRIBUTE_VALUE[] = "kept";
constexpr uint32_t STEP_COUNT = 40;

enum struct Place : uint8_t {
    File,
    Gone,
    Directory,
    Link,   // to "target.txt" beside it
};

struct World {
    Place place;
    uint32_t mode;                // of the file
    bool has_attribute;           // the file, or the target of the link, carries ATTRIBUTE_NAME
    bool is_directory_away;       // the directory of the file was renamed
    bool has_second_name;         // "second name.txt" exists
    bool is_second_name_linked;   // and is the same file as the path
    String content;               // of the file, or of the target of the link
    String second_content;        // of the second name once it is a file of its own
    uint32_t change_count;        // how often the world gave the path another file or other bytes
};

struct Model {
    World world;
    String document;
    bool has_edits;                 // typed since the document and the file last agreed
    uint32_t synced_change_count;   // World.change_count when they last agreed
};

struct Answers {
    bool has_overwrite;
    bool has_reload;
    bool has_replace;
    bool has_rewrite;
};

static String home;        // holds the directory of the file, and where the world moves it
static String tree;
static String tree_away;
static uint64_t world_text_count;
static uint64_t save_count;
static uint64_t question_counts[8];
static uint64_t reload_count;

static bool asks(DocumentQuestion question) {
    return app.question.is_open && question_open_topic(&app, QuestionOwner::Core) == (uint32_t)question;
}

static String world_path(const Model *model, const char *name) {
    return join(model->world.is_directory_away ? tree_away : tree, name);
}

static String world_text(uint64_t *seed) {
    StringBuilder text = string_builder_create(256, &files.arena);
    world_text_count += 1;
    string_builder_append(&text, string_literal("the world wrote this as number "));
    string_builder_append_uint64(&text, world_text_count);
    string_builder_append_byte(&text, '\n');
    for (uint64_t line = random_next(seed) % 4; line > 0; line -= 1)
        string_builder_append(&text, string_literal("and this\n"));
    return string_builder_string(&text);
}

static void write_new_file(String path, String content) {
    int32_t descriptor = open(test_c_string(path), O_WRONLY | O_CREAT | O_EXCL, 0644);
    CHECK(descriptor >= 0);
    CHECK(write(descriptor, content.data, content.size) == (int64_t)content.size);
    CHECK(fsetxattr(descriptor, ATTRIBUTE_NAME, ATTRIBUTE_VALUE, sizeof(ATTRIBUTE_VALUE), 0, 0) == 0);
    CHECK(close(descriptor) == 0);
}

// Whatever is at the path goes away; a second name keeps the file.
static void world_remove(Model *model) {
    World *world = &model->world;
    String path = world_path(model, "file.txt");
    if (world->place == Place::Directory) {
        CHECK(unlink(test_c_string(join(path, "inside.txt"))) == 0 && rmdir(test_c_string(path)) == 0);
    } else if (world->place != Place::Gone) {
        CHECK(unlink(test_c_string(path)) == 0);
    }
    if (world->place == Place::Link) CHECK(unlink(test_c_string(world_path(model, "target.txt"))) == 0);
    if (world->place == Place::File && world->is_second_name_linked) {
        world->is_second_name_linked = false;
        world->second_content = world->content;
    }
    world->place = Place::Gone;
    world->has_attribute = false;
    world->mode = 0;
    world->change_count += 1;
}

static void world_change(Model *model, uint64_t *seed) {
    World *world = &model->world;
    if (world->is_directory_away) {
        CHECK(rename(test_c_string(tree_away), test_c_string(tree)) == 0);
        world->is_directory_away = false;
        return;
    }
    String path = world_path(model, "file.txt");
    uint64_t choice = random_next(seed) % 12;
    if (choice < 3) {
        // Another file takes the place, as a save of another program does.
        String incoming = world_path(model, "incoming");
        String content = world_text(seed);
        write_new_file(incoming, content);
        if (world->place == Place::Directory || world->place == Place::Link) world_remove(model);
        if (world->place == Place::File && world->is_second_name_linked) {
            world->is_second_name_linked = false;
            world->second_content = world->content;
        }
        CHECK(rename(test_c_string(incoming), test_c_string(path)) == 0);
        world->place = Place::File;
        world->mode = 0644;
        world->has_attribute = true;
        world->content = content;
        world->change_count += 1;
    } else if (choice < 5 && (world->place == Place::File || world->place == Place::Link)) {
        // The same file gets more bytes, in one write so that nobody reads half of it.
        if (world->place == Place::File && world->mode != 0644) CHECK(chmod(test_c_string(path), 0644) == 0);
        StringBuilder content = string_builder_create(world->content.size + 256, &files.arena);
        string_builder_append(&content, world_text(seed));
        string_builder_append(&content, world->content);
        int32_t descriptor = open(test_c_string(path), O_WRONLY);
        CHECK(descriptor >= 0 && pwrite(descriptor, content.data, content.size, 0) == (int64_t)content.size);
        CHECK(close(descriptor) == 0);
        if (world->place == Place::File && world->mode != 0644) CHECK(chmod(test_c_string(path), (mode_t)world->mode) == 0);
        world->content = string_builder_string(&content);
        world->change_count += 1;
    } else if (choice == 5) {
        if (world->place != Place::Gone) world_remove(model);
    } else if (choice == 6) {
        world_remove(model);
        CHECK(mkdir(test_c_string(path), 0755) == 0);
        CHECK(test_file_write(join(path, "inside.txt"), string_literal("inside a directory\n")));
        world->place = Place::Directory;
    } else if (choice == 7) {
        world_remove(model);
        String content = world_text(seed);
        write_new_file(world_path(model, "target.txt"), content);
        CHECK(symlink("target.txt", test_c_string(path)) == 0);
        world->place = Place::Link;
        world->has_attribute = true;
        world->content = content;
    } else if (choice == 8 && world->place == Place::File) {
        static const uint32_t MODES[] = {0644, 0000, 0200, 0444};
        world->mode = MODES[random_next(seed) % 4];
        CHECK(chmod(test_c_string(path), (mode_t)world->mode) == 0);
    } else if (choice == 9 && world->place == Place::File && !world->has_second_name) {
        CHECK(link(test_c_string(path), test_c_string(world_path(model, "second name.txt"))) == 0);
        world->has_second_name = true;
        world->is_second_name_linked = true;
    } else if (choice == 10) {
        CHECK(rename(test_c_string(tree), test_c_string(tree_away)) == 0);
        world->is_directory_away = true;
    }
}

// The bytes and the attribute of a file whatever its mode is; looking does not change the
// identity of the file.
static String file_bytes(String path, bool *has_attribute) {
    struct stat status;
    if (lstat(test_c_string(path), &status) != 0 || !S_ISREG(status.st_mode)) return {};
    bool is_readable = (status.st_mode & 0400) != 0;
    if (!is_readable) CHECK(chmod(test_c_string(path), 0600) == 0);
    String bytes = test_file_bytes(&files, path);
    char value[16];
    *has_attribute = getxattr(test_c_string(path), ATTRIBUTE_NAME, value, sizeof(value), 0, 0) == sizeof(ATTRIBUTE_VALUE);
    if (!is_readable) CHECK(chmod(test_c_string(path), status.st_mode & 07777) == 0);
    return bytes;
}

static void check_disk(const Model *model, const char *when) {
    const World *world = &model->world;
    uint64_t failure_count = test_failure_count;
    String directory = world->is_directory_away ? tree_away : tree;
    String path = world_path(model, "file.txt");
    struct stat status;
    bool is_present = lstat(test_c_string(path), &status) == 0;
    bool has_attribute = false;
    uint32_t expected_entry_count = world->has_second_name ? 1 : 0;
    if (world->place == Place::Gone) {
        CHECK(!is_present);
    } else if (world->place == Place::Directory) {
        expected_entry_count += 1;
        CHECK(is_present && S_ISDIR(status.st_mode));
        CHECK(test_file_equals(join(path, "inside.txt"), string_literal("inside a directory\n")));
    } else if (world->place == Place::Link) {
        expected_entry_count += 2;
        char target[32] = {};
        CHECK(is_present && S_ISLNK(status.st_mode) && readlink(test_c_string(path), target, sizeof(target)) == 10);
        CHECK(strcmp(target, "target.txt") == 0);
        CHECK(string_equals(file_bytes(world_path(model, "target.txt"), &has_attribute), world->content));
        CHECK(has_attribute == world->has_attribute);
    } else {
        expected_entry_count += 1;
        CHECK(is_present && S_ISREG(status.st_mode) && (status.st_mode & 07777) == world->mode);
        CHECK(string_equals(file_bytes(path, &has_attribute), world->content));
        CHECK(has_attribute == world->has_attribute);
    }
    if (world->has_second_name) {
        struct stat second_status;
        String second_path = world_path(model, "second name.txt");
        CHECK(lstat(test_c_string(second_path), &second_status) == 0 && S_ISREG(second_status.st_mode));
        if (world->is_second_name_linked) {
            CHECK(is_present && second_status.st_ino == status.st_ino && second_status.st_nlink == 2);
        } else {
            bool has_second_attribute = false;
            CHECK(string_equals(file_bytes(second_path, &has_second_attribute), world->second_content));
        }
    }
    // Nothing of a save is left beside the file, and nothing in the place the directory left.
    CHECK(test_directory_entry_count(directory) == expected_entry_count);
    CHECK(test_directory_entry_count(home) == 1);
    if (test_failure_count != failure_count) fprintf(stderr, "  the disk is not what the model holds %s\n", when);
}

static void send_event(PlatformEventKind kind) {
    PlatformEvent event = {};
    event.kind = kind;
    event.is_focused = true;
    event.watch_id = app.project_count > 0 ? app.projects[app.active_project_index].watch_id : 0;
    event.text = string_literal("");
    app_run_frame(&app, &event, 1);
}

static bool world_file_is_readable(const Model *model) {
    const World *world = &model->world;
    if (world->is_directory_away) return false;
    return world->place == Place::Link || (world->place == Place::File && (world->mode & 0400) != 0);
}

// The document holds what the model holds; it may have followed the file when nothing typed was
// in it, or when the user asked for that.
static void check_document(Model *model, uint32_t document_index, bool is_reload_allowed, const char *when) {
    uint64_t failure_count = test_failure_count;
    String bytes = document_bytes(&app.documents[document_index].document, &files.arena);
    if (!string_equals(bytes, model->document)) {
        CHECK(!model->has_edits || is_reload_allowed);
        if (!string_equals(bytes, model->world.content)) {
            // A report of the watch may have started a reload between two changes of the world.
            send_event(PlatformEventKind::WindowFocus);
            CHECK(run("wait"));
            bytes = document_bytes(&app.documents[document_index].document, &files.arena);
        }
        CHECK(world_file_is_readable(model) && string_equals(bytes, model->world.content));
        model->document = bytes;
        model->has_edits = false;
        model->synced_change_count = model->world.change_count;
        reload_count += 1;
    }
    CHECK(!model->has_edits || app_document_is_unsaved(&app, document_index));
    if (test_failure_count != failure_count) fprintf(stderr, "  the document is not what the model holds %s\n", when);
}

// Answers every question that is open or comes, each with one of its buttons.
static void answer_questions(Answers *answers, uint64_t *seed) {
    for (uint32_t round = 0; round < 8 && app.question.is_open; round += 1) {
        DocumentQuestion topic = (DocumentQuestion)question_open_topic(&app, QuestionOwner::Core);
        uint32_t button_index = (uint32_t)(random_next(seed) % app.question.button_count);
        question_counts[(uint32_t)topic] += 1;
        if (topic == DocumentQuestion::ChangedOnDisk && button_index == 0) answers->has_overwrite = true;
        if (topic == DocumentQuestion::ChangedOnDisk && button_index == 1) answers->has_reload = true;
        if (topic == DocumentQuestion::ReadOnlyFile && button_index == 0) answers->has_replace = true;
        if (topic == DocumentQuestion::InPlaceRewrite && button_index == 0) answers->has_rewrite = true;
        StringBuilder step = string_builder_create(128, &files.arena);
        string_builder_append(&step, string_literal("answer "));
        string_builder_append(&step,
                              {app.question.button_labels[button_index], app.question.button_label_sizes[button_index]});
        string_builder_append(&step, string_literal("\nwait"));
        string_builder_append_byte(&step, 0);
        CHECK(run((const char *)step.data));
    }
    CHECK(!app.question.is_open);
}

// A save has ended: when it says that it saved, it was allowed to, and the file is the document.
static bool take_save(Model *model, const Answers *answers) {
    World *world = &model->world;
    if (!string_starts_with(status_line_message(&app), string_literal("saved file.txt"))) return false;
    save_count += 1;
    CHECK(!world->is_directory_away && world->place != Place::Directory);
    CHECK(world->change_count == model->synced_change_count || world->place == Place::Gone || answers->has_overwrite);
    if (world->place == Place::File && (world->mode & 0200) == 0) CHECK(answers->has_replace);
    if (world->place == Place::File && world->is_second_name_linked) CHECK(answers->has_rewrite);
    // A file that the process may open neither for reading nor for writing hands nothing on (file/file.h).
    if (world->place == Place::File && (world->mode & 0600) == 0 && !world->is_second_name_linked)
        world->has_attribute = false;
    if (world->place == Place::Gone) {
        world->place = Place::File;
        world->mode = 0644;
        world->has_attribute = false;
    }
    world->content = model->document;
    model->has_edits = false;
    model->synced_change_count = world->change_count;
    return true;
}

static void send_quit_request() {
    PlatformEvent quit = {};
    quit.kind = PlatformEventKind::QuitRequest;
    app_run_frame(&app, &quit, 1);
}

// The user quits and answers what is asked. True when the application ends.
static bool quit(Model *model, uint32_t document_index, uint32_t forced_answer, uint64_t *seed) {
    send_quit_request();
    CHECK(run("wait"));
    if (!app.question.is_open) {
        CHECK(!model->has_edits && app.should_quit);
        return app.should_quit;
    }
    CHECK(asks(DocumentQuestion::CloseUnsaved) && !app.should_quit);
    question_counts[(uint32_t)DocumentQuestion::CloseUnsaved] += 1;
    uint32_t answer = forced_answer < 3 ? forced_answer : (uint32_t)(random_next(seed) % 3);
    if (answer == 0) {
        Answers answers = {};
        CHECK(run("answer Save\nwait"));
        answer_questions(&answers, seed);
        bool is_saved = take_save(model, &answers);
        if (!is_saved && !app.should_quit)
            check_document(model, document_index, answers.has_reload, "after a quit whose save did not save");
        // A save that did not save stops the quit, unless the user took the file's content instead.
        CHECK(app.should_quit == (is_saved || (answers.has_reload && !app_document_is_unsaved(&app, document_index))) ||
              (answers.has_reload && !app.should_quit));
        if (!app.should_quit) CHECK(app.closing.kind == ClosingKind::None);
    } else if (answer == 1) {
        CHECK(run("answer Discard\nwait") && app.should_quit);
    } else {
        CHECK(run("answer Cancel\nwait") && !app.should_quit && app.closing.kind == ClosingKind::None);
    }
    return app.should_quit;
}

static void test_round(uint64_t round_seed) {
    uint64_t seed = round_seed;
    uint64_t failure_count = test_failure_count;
    uint64_t used_size = files.arena.used_size;
    CHECK(mkdir(test_c_string(tree), 0755) == 0);
    Model model = {};
    model.world.place = Place::File;
    model.world.mode = 0644;
    model.world.has_attribute = true;
    model.world.content = world_text(&seed);
    model.document = model.world.content;
    String path = join(tree, "file.txt");
    write_new_file(path, model.world.content);
    app_begin(900, 400, 1.0f, &path, 1);
    uint32_t document_index = active_document();
    CHECK(document_index != INVALID_INDEX && app.documents[document_index].is_loaded);
    bool is_running = document_index != INVALID_INDEX;

    for (uint32_t step = 0; step < STEP_COUNT && is_running; step += 1) {
        uint64_t choice = random_next(&seed) % 20;
        const char *what = "";
        bool is_reload_allowed = false;
        bool is_looked_at = false;
        if (choice < 7) {
            what = "after a change of the world";
            world_change(&model, &seed);
        } else if (choice < 12) {
            what = "after typing";
            char script[64];
            uint8_t letter = (uint8_t)('a' + random_next(&seed) % 26);
            snprintf(script, sizeof(script), "key Command+Up\ntext %c\nwait", letter);
            CHECK(run(script));
            StringBuilder document = string_builder_create(model.document.size + 1, &files.arena);
            string_builder_append_byte(&document, letter);
            string_builder_append(&document, model.document);
            model.document = string_builder_string(&document);
            model.has_edits = true;
        } else if (choice < 15) {
            what = "after a save";
            Answers answers = {};
            CHECK(run("key Command+S\nwait"));
            answer_questions(&answers, &seed);
            take_save(&model, &answers);
            is_reload_allowed = answers.has_reload;
        } else if (choice < 18) {
            what = "after a look at the file";
            send_event(choice == 15 ? PlatformEventKind::DirectoryChange : PlatformEventKind::WindowFocus);
            CHECK(run("wait"));
            is_looked_at = true;
        } else if (choice == 18) {
            what = "after a quit";
            is_running = !quit(&model, document_index, 3, &seed);
        } else {
            CHECK(run("wait"));
        }
        check_disk(&model, what);
        if (!is_running) break;
        check_document(&model, document_index, is_reload_allowed, what);
        // A document without anything typed follows a file that can be read.
        if (is_looked_at && !model.has_edits && world_file_is_readable(&model)) {
            CHECK(string_equals(model.document, model.world.content));
        }
        if (test_failure_count != failure_count) {
            fprintf(stderr, "  seed %llu, step %u\n", (unsigned long long)round_seed, step);
            break;
        }
    }
    if (is_running) {
        // Whatever state the round ended in: the user gives up what is unsaved, and the end
        // writes nothing.
        CHECK(quit(&model, document_index, 1, &seed));
    }
    app_end();
    check_disk(&model, "after the end");
    if (test_failure_count != failure_count) fprintf(stderr, "  seed %llu\n", (unsigned long long)round_seed);

    if (model.world.is_directory_away) CHECK(rename(test_c_string(tree_away), test_c_string(tree)) == 0);
    model.world.is_directory_away = false;
    world_remove(&model);
    if (model.world.has_second_name) CHECK(unlink(test_c_string(join(tree, "second name.txt"))) == 0);
    CHECK(rmdir(test_c_string(tree)) == 0);
    arena_rewind(&files.arena, used_size);
}

static bool look_changes_nothing(const AppDocument *entry, DocumentQuestion question, String expected) {
    bool is_unchanged = true;
    for (uint32_t look = 0; look < 3; look += 1) {
        send_event(look == 1 ? PlatformEventKind::DirectoryChange : PlatformEventKind::WindowFocus);
        is_unchanged = is_unchanged && run("wait") && asks(question) &&
                       string_equals(document_bytes(&entry->document, &files.arena), expected);
    }
    return is_unchanged;
}

// A question about a document is open: the document stays what the question is about until the
// user has answered, however often the file is looked at meanwhile, so that "overwrite" and
// "save" write what the user saw behind the question. Afterwards a document that nothing was
// typed into follows its file as always.
static void test_document_waits_for_the_answer() {
    CHECK(mkdir(test_c_string(tree), 0755) == 0);
    String path = join(tree, "file.txt");
    String other_path = join(tree, "other.txt");
    CHECK(test_file_write(other_path, string_literal("other\n")));
    for (uint32_t round = 0; round < 8; round += 1) {
        bool is_typed = (round & 1) != 0;
        // The file was gone when the editor last looked: the document counts as unsaved although
        // nothing was typed.
        bool was_gone = (round & 2) != 0;
        bool is_closed = (round & 4) != 0;
        if (is_closed && !is_typed && !was_gone) continue;
        CHECK(test_file_write(path, string_literal("kept\n")));
        String paths[] = {other_path, path};
        app_begin(900, 400, 1.0f, paths, 2);
        uint32_t document_index = active_document();
        const AppDocument *entry = &app.documents[document_index];
        if (is_typed) CHECK(run("text my \nwait"));
        String mine = is_typed ? string_literal("my kept\n") : string_literal("kept\n");
        if (was_gone) {
            CHECK(unlink(test_c_string(path)) == 0);
            send_event(PlatformEventKind::WindowFocus);
            CHECK(run("wait") && app_document_is_unsaved(&app, document_index));
        }
        CHECK(test_file_write(path, string_literal("of the world\n")));
        if (is_closed) {
            CHECK(run("key Command+W\nwait") && look_changes_nothing(entry, DocumentQuestion::CloseUnsaved, mine));
            CHECK(run("answer Save\nwait"));
        } else {
            CHECK(run("key Command+S\nwait"));
        }
        CHECK(look_changes_nothing(entry, DocumentQuestion::ChangedOnDisk, mine));
        CHECK(run("answer Overwrite\nwait") && message_is("saved file.txt") && test_file_equals(path, mine));
        CHECK(entry->is_used != is_closed && used_document_count() == (is_closed ? 1u : 2u));
        if (!is_closed) CHECK(string_equals(document_bytes(&entry->document, &files.arena), mine));
        app_end();
    }

    CHECK(test_file_write(path, string_literal("kept\n")));
    app_begin(900, 400, 1.0f, &path, 1);
    const AppDocument *entry = &app.documents[active_document()];
    CHECK(test_file_write(path, string_literal("of the world\n")));
    CHECK(run("key Command+S\nwait") &&
          look_changes_nothing(entry, DocumentQuestion::ChangedOnDisk, string_literal("kept\n")));
    CHECK(run("answer Cancel\nwait") && message_is("reloaded file.txt: it changed on disk"));
    CHECK(string_equals(document_bytes(&entry->document, &files.arena), string_literal("of the world\n")));
    CHECK(test_file_equals(path, string_literal("of the world\n")));
    app_end();
    CHECK(unlink(test_c_string(path)) == 0 && unlink(test_c_string(other_path)) == 0 && rmdir(test_c_string(tree)) == 0);
}

// A document whose file lies in the directory of no project has no watch: what another program
// does to the file is found when the window gets the focus, and by the save, which asks before it
// writes over it.
static void test_document_outside_every_project() {
    String elsewhere = join(home, "elsewhere");
    CHECK(mkdir(test_c_string(tree), 0755) == 0 && mkdir(test_c_string(elsewhere), 0755) == 0);
    String path = join(tree, "file.txt");
    String outside_path = join(elsewhere, "outside.txt");
    CHECK(test_file_write(path, string_literal("kept\n")));
    app_begin(900, 400, 1.0f, &path, 1);
    uint32_t document_index = active_document();
    const AppDocument *entry = &app.documents[document_index];
    StringBuilder steps = string_builder_create(2 * PATH_MAX, &files.arena);
    string_builder_append(&steps, string_literal("choose "));
    string_builder_append(&steps, outside_path);
    string_builder_append(&steps, string_literal("\nkey Shift+Command+S\nwait"));
    string_builder_append_byte(&steps, 0);
    CHECK(run((const char *)steps.data) && message_is("saved outside.txt"));
    CHECK(string_equals(app_document_path(&app, document_index), outside_path));

    // Typed into, then changed by the world: the report of the project's watch says nothing about
    // this file, and the save finds the change.
    CHECK(run("text my \nwait") && test_file_write(outside_path, string_literal("of the world\n")));
    send_event(PlatformEventKind::DirectoryChange);
    CHECK(run("wait\nkey Command+S\nwait") && asks(DocumentQuestion::ChangedOnDisk));
    CHECK(test_file_equals(outside_path, string_literal("of the world\n")));
    CHECK(run("answer Cancel\nwait") && test_file_equals(outside_path, string_literal("of the world\n")));
    CHECK(string_equals(document_bytes(&entry->document, &files.arena), string_literal("my kept\n")));
    CHECK(app_document_is_unsaved(&app, document_index));
    send_event(PlatformEventKind::WindowFocus);
    CHECK(run("wait") &&
          message_is("outside.txt changed on disk and has unsaved changes here: the next save asks which to keep"));

    // With nothing typed the document follows the file when the window gets the focus.
    CHECK(run("key Command+S\nwait\nanswer Reload\nwait"));
    CHECK(string_equals(document_bytes(&entry->document, &files.arena), string_literal("of the world\n")));
    CHECK(test_file_write(outside_path, string_literal("of the world, once more\n")));
    send_event(PlatformEventKind::DirectoryChange);
    CHECK(run("wait") && string_equals(document_bytes(&entry->document, &files.arena), string_literal("of the world\n")));
    send_event(PlatformEventKind::WindowFocus);
    CHECK(run("wait") && message_is("reloaded outside.txt: it changed on disk"));
    CHECK(string_equals(document_bytes(&entry->document, &files.arena), string_literal("of the world, once more\n")));
    CHECK(test_file_equals(outside_path, string_literal("of the world, once more\n")));
    app_end();
    CHECK(unlink(test_c_string(path)) == 0 && unlink(test_c_string(outside_path)) == 0);
    CHECK(rmdir(test_c_string(elsewhere)) == 0 && rmdir(test_c_string(tree)) == 0);
}

int main() {
    app_tests_begin();
    platform_test_silence_watches(true);
    umask(022);
    home = test_path(&files, "home");
    CHECK(mkdir(test_c_string(home), 0755) == 0);
    CHECK(file_path_resolve(home, &files.arena, &home) == FileResult::Ok);
    tree = join(home, "tree");
    tree_away = join(home, "tree moved away");
    const char *round_count_text = getenv("CX_SOAK");
    uint64_t round_count = round_count_text != nullptr && round_count_text[0] != 0 ? 3000 : 120;
    test_document_waits_for_the_answer();
    test_document_outside_every_project();
    for (uint64_t round = 0; round < round_count; round += 1) test_round(0xD15C0000 + round);
    printf("measure: %llu rounds, %llu saves that saved, %llu reloads; questions: %llu changed on disk, %llu read-only, "
           "%llu in place, %llu rewrite incomplete, %llu close unsaved\n",
           (unsigned long long)round_count, (unsigned long long)save_count, (unsigned long long)reload_count,
           (unsigned long long)question_counts[(uint32_t)DocumentQuestion::ChangedOnDisk],
           (unsigned long long)question_counts[(uint32_t)DocumentQuestion::ReadOnlyFile],
           (unsigned long long)question_counts[(uint32_t)DocumentQuestion::InPlaceRewrite],
           (unsigned long long)question_counts[(uint32_t)DocumentQuestion::RewriteIncomplete],
           (unsigned long long)question_counts[(uint32_t)DocumentQuestion::CloseUnsaved]);
    CHECK(rmdir(test_c_string(home)) == 0);
    test_files_end(&files);
    return test_finish("app_changes_on_disk_model");
}
