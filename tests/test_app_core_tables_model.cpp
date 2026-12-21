#include <cstdio>
#include <cstdlib>

#include "app/app.h"
#include "app/script.h"
#include "app_test_helpers.h"

// Random sessions of opening, closing and selecting projects and tabs against a model, with more
// directories than APP_PROJECT_LIMIT and more files than APP_DOCUMENT_LIMIT, so that every table
// of the application is full again and again and every slot is used many times.
//
// The model knows projects and tabs by what they show (a directory, a file, the n-th untitled
// document), never by an index of the application. After every step the application must show
// the same projects in the same order, the same tabs in the same order and the same active ones,
// and every refusal must be the one the model expects.

constexpr uint32_t DIRECTORY_COUNT = APP_PROJECT_LIMIT + 2;
constexpr uint32_t FILES_PER_DIRECTORY = 18;
constexpr uint32_t FILE_COUNT = DIRECTORY_COUNT * FILES_PER_DIRECTORY;

struct ModelProject {
    uint32_t directory;
    uint32_t tab_count;
    uint32_t active_position;
    // A file is its number; an untitled document is FILE_COUNT + its serial number.
    uint32_t documents[PROJECT_TAB_LIMIT];
};

struct Model {
    ModelProject projects[APP_PROJECT_LIMIT];   // in the order of the project buttons
    uint32_t project_count;
    uint32_t active_position;
    uint32_t untitled_count;
    // Documents that lost their last tab since the application was idle: each may still occupy
    // its entry until its load job has ended.
    uint32_t released_count;
};

struct Refusals {
    uint32_t project_tabs;
    uint32_t tabs;
    uint32_t documents;
    uint32_t projects;
};

static Model model;
static Refusals refusals;
static uint64_t seed;
static uint32_t step_number;
static String directories[DIRECTORY_COUNT];
static String file_paths[FILE_COUNT];
// Which untitled document an entry of the document table holds.
static uint32_t untitled_of_entry[APP_DOCUMENT_LIMIT];

static uint32_t random_below(uint32_t limit) {
    return (uint32_t)((random_next(&seed) >> 16) % limit);
}

static void fail(const char *what) {
    fprintf(stderr, "step %u: %s\n", step_number, what);
    CHECK(false);
}

static uint32_t model_tab_count() {
    uint32_t count = 0;
    for (uint32_t position = 0; position < model.project_count; position += 1) count += model.projects[position].tab_count;
    return count;
}

static uint32_t model_document_tab_count(uint32_t document) {
    uint32_t count = 0;
    for (uint32_t position = 0; position < model.project_count; position += 1) {
        const ModelProject *project = &model.projects[position];
        for (uint32_t tab = 0; tab < project->tab_count; tab += 1) count += project->documents[tab] == document ? 1 : 0;
    }
    return count;
}

static uint32_t model_document_count() {
    static bool is_counted[FILE_COUNT];
    memset(is_counted, 0, sizeof(is_counted));
    uint32_t count = 0;
    for (uint32_t position = 0; position < model.project_count; position += 1) {
        const ModelProject *project = &model.projects[position];
        for (uint32_t tab = 0; tab < project->tab_count; tab += 1) {
            uint32_t document = project->documents[tab];
            // Every tab of an untitled document shows a document of its own.
            if (document >= FILE_COUNT || !is_counted[document]) count += 1;
            if (document < FILE_COUNT) is_counted[document] = true;
        }
    }
    return count;
}

static uint32_t model_find_project(uint32_t directory) {
    for (uint32_t position = 0; position < model.project_count; position += 1) {
        if (model.projects[position].directory == directory) return position;
    }
    return INVALID_INDEX;
}

static uint32_t model_find_tab(const ModelProject *project, uint32_t document) {
    for (uint32_t tab = 0; tab < project->tab_count; tab += 1) {
        if (project->documents[tab] == document) return tab;
    }
    return INVALID_INDEX;
}

// The last two directories lie inside the first: 0 contains DIRECTORY_COUNT - 2, which contains
// DIRECTORY_COUNT - 1.
static bool directory_contains(uint32_t outer, uint32_t inner) {
    if (outer == inner) return true;
    if (outer == 0) return inner >= DIRECTORY_COUNT - 2;
    return outer == DIRECTORY_COUNT - 2 && inner == DIRECTORY_COUNT - 1;
}

static uint32_t directory_depth(uint32_t directory) {
    return directory < DIRECTORY_COUNT - 2 ? 0 : directory - (DIRECTORY_COUNT - 3);
}

static uint32_t app_project_at(uint32_t position) {
    return app.project_order[position];
}

static bool message_ends_with(const char *text) {
    bool is_expected = string_ends_with(status_line_message(&app), string_from_c_string(text));
    if (!is_expected) {
        String message = status_line_message(&app);
        fprintf(stderr, "the status line says: %.*s\n", (int)message.size, (const char *)message.data);
    }
    return is_expected;
}

// Mostly one of a few more files than there are entries for documents, so that the entries fill
// up and most files that are asked for are open already.
static uint32_t random_file() {
    return random_below(10) < 8 ? random_below(APP_DOCUMENT_LIMIT + 4) : random_below(FILE_COUNT);
}

static void model_check() {
    if (app.project_count != model.project_count) return fail("the number of projects");
    uint32_t expected_active = model.project_count > 0 ? app_project_at(model.active_position) : INVALID_INDEX;
    if (app.active_project_index != expected_active) return fail("the active project");
    static uint32_t entry_tab_counts[APP_DOCUMENT_LIMIT];
    memset(entry_tab_counts, 0, sizeof(entry_tab_counts));
    uint32_t listed_tab_count = 0;
    for (uint32_t position = 0; position < model.project_count; position += 1) {
        const ModelProject *expected = &model.projects[position];
        uint32_t project_index = app_project_at(position);
        const Project *project = &app.projects[project_index];
        if (!project->is_used || !string_equals(project_path(&app, project_index), directories[expected->directory]))
            return fail("the directory of a project");
        if (project->tab_count != expected->tab_count) return fail("the number of tabs of a project");
        if (project->tab_count > 0 && project->active_tab_position != expected->active_position)
            return fail("the active tab of a project");
        for (uint32_t tab_position = 0; tab_position < project->tab_count; tab_position += 1) {
            uint32_t tab_index = project->tab_indices[tab_position];
            const Tab *tab = &app.tabs[tab_index];
            if (tab_index >= APP_TAB_LIMIT || !tab->is_used || tab->project_index != project_index)
                return fail("a tab that its project lists");
            const AppDocument *entry = &app.documents[tab->document_index];
            if (tab->document_index >= APP_DOCUMENT_LIMIT || !entry->is_used || entry->is_closing)
                return fail("the document of a tab");
            uint32_t document = expected->documents[tab_position];
            if (document < FILE_COUNT) {
                if (!string_equals(app_document_path(&app, tab->document_index), file_paths[document]))
                    return fail("the file a tab shows");
            } else if (entry->path_size != 0 || untitled_of_entry[tab->document_index] != document) {
                return fail("the untitled document a tab shows");
            }
            entry_tab_counts[tab->document_index] += 1;
            listed_tab_count += 1;
        }
    }
    uint32_t used_tab_count = 0;
    for (uint32_t index = 0; index < APP_TAB_LIMIT; index += 1) used_tab_count += app.tabs[index].is_used ? 1 : 0;
    if (used_tab_count != listed_tab_count) return fail("a tab that no project lists");
    uint32_t open_document_count = 0;
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT; index += 1) {
        const AppDocument *entry = &app.documents[index];
        if (!entry->is_used) continue;
        if (entry->is_closing ? entry_tab_counts[index] != 0 : entry->tab_count != entry_tab_counts[index])
            return fail("the number of tabs a document counts");
        if (!entry->is_closing && entry->tab_count == 0) return fail("a document without a tab");
        open_document_count += entry->is_closing ? 0 : 1;
    }
    if (open_document_count != model_document_count()) return fail("the number of documents");
    for (uint32_t index = 0; index < APP_PROJECT_LIMIT; index += 1) {
        if (!app.projects[index].is_used) continue;
        bool is_ordered = false;
        for (uint32_t position = 0; position < app.project_count; position += 1)
            is_ordered |= app_project_at(position) == index;
        if (!is_ordered) return fail("a project that has no button");
    }
}

static void app_wait_until_idle() {
    app_run_until_idle(&app);
    model.released_count = 0;
}

// A new document needs an entry: with the released ones possibly still in theirs, the model can
// only say whether there is room once the application is idle.
static bool model_has_room_for_document() {
    if (model_document_count() + model.released_count >= APP_DOCUMENT_LIMIT) app_wait_until_idle();
    return model_document_count() < APP_DOCUMENT_LIMIT;
}

static void model_select_tab(uint32_t project_position, uint32_t tab_position) {
    model.active_position = project_position;
    model.projects[project_position].active_position = tab_position;
}

// What tab_open and tab_open_untitled do when there is room: a tab behind the others, active.
static void model_append_tab(uint32_t project_position, uint32_t document) {
    ModelProject *project = &model.projects[project_position];
    project->documents[project->tab_count] = document;
    project->tab_count += 1;
    model_select_tab(project_position, project->tab_count - 1);
}

static void model_remove_tab(ModelProject *project, uint32_t tab_position) {
    uint32_t document = project->documents[tab_position];
    memmove(&project->documents[tab_position], &project->documents[tab_position + 1],
            (project->tab_count - tab_position - 1) * sizeof(uint32_t));
    project->tab_count -= 1;
    // The tab behind the closed one takes its place; behind the last one, the one in front of it.
    if (project->active_position > tab_position || project->active_position == project->tab_count) {
        project->active_position = project->active_position > 0 ? project->active_position - 1 : 0;
    }
    if (model_document_tab_count(document) == 0) model.released_count += 1;
}

enum struct TabRefusal : uint8_t {
    None,
    Tabs,
    Documents,
};

static TabRefusal model_tab_refusal(uint32_t project_position, bool needs_document) {
    if (model.projects[project_position].tab_count == PROJECT_TAB_LIMIT) {
        refusals.project_tabs += 1;
        return TabRefusal::Tabs;
    }
    if (model_tab_count() == APP_TAB_LIMIT) {
        refusals.tabs += 1;
        return TabRefusal::Tabs;
    }
    if (needs_document && !model_has_room_for_document()) {
        refusals.documents += 1;
        return TabRefusal::Documents;
    }
    return TabRefusal::None;
}

static void step_open_file(uint32_t project_position, uint32_t file) {
    ModelProject *project = &model.projects[project_position];
    uint32_t known_position = model_find_tab(project, file);
    TabRefusal refusal = TabRefusal::None;
    if (known_position == INVALID_INDEX) refusal = model_tab_refusal(project_position, model_document_tab_count(file) == 0);
    uint32_t tab_index = tab_open(&app, app_project_at(project_position), file_paths[file]);
    if (known_position != INVALID_INDEX) {
        model_select_tab(project_position, known_position);
        if (tab_index == INVALID_INDEX) fail("a file that has a tab was not opened");
    } else if (refusal == TabRefusal::None) {
        model_append_tab(project_position, file);
        if (tab_index == INVALID_INDEX) fail("a file was refused although there is room");
    } else {
        if (tab_index != INVALID_INDEX) fail("a file was opened beyond a limit");
        CHECK(message_ends_with(refusal == TabRefusal::Tabs ? ": too many tabs are open; close one first"
                                                            : ": too many documents are open; close one first"));
    }
}

static void step_open_untitled(uint32_t project_position, bool is_by_key) {
    TabRefusal refusal = model_tab_refusal(project_position, true);
    uint32_t tab_index = INVALID_INDEX;
    if (is_by_key) {
        // The command makes the document in the active project.
        project_select(&app, app_project_at(project_position));
        model.active_position = project_position;
        uint32_t tab_count_before = app.projects[app_project_at(project_position)].tab_count;
        CHECK(run("key Command+N"));
        if (app.projects[app_project_at(project_position)].tab_count > tab_count_before) tab_index = app_active_tab(&app);
    } else {
        tab_index = tab_open_untitled(&app, app_project_at(project_position));
    }
    if (refusal == TabRefusal::None) {
        if (tab_index == INVALID_INDEX) return fail("an untitled document was refused although there is room");
        untitled_of_entry[app.tabs[tab_index].document_index] = FILE_COUNT + model.untitled_count;
        model_append_tab(project_position, FILE_COUNT + model.untitled_count);
        model.untitled_count += 1;
    } else {
        if (tab_index != INVALID_INDEX) fail("an untitled document was made beyond a limit");
        CHECK(message_is(refusal == TabRefusal::Tabs
                             ? "cannot create a document: too many tabs are open; close one first"
                             : "cannot create a document: too many documents are open; close one first"));
    }
}

static void step_close_tab(uint32_t project_position, uint32_t tab_position, bool is_by_key) {
    ModelProject *project = &model.projects[project_position];
    uint32_t tab_index = app.projects[app_project_at(project_position)].tab_indices[tab_position];
    if (is_by_key) {
        tab_select(&app, tab_index);
        CHECK(run("key Command+W"));
        model_select_tab(project_position, tab_position);
    } else if (!tab_close(&app, tab_index)) {
        fail("a tab of a document without unsaved changes was not closed");
    }
    model_remove_tab(project, tab_position);
}

static void model_add_project(uint32_t directory, bool *is_refused) {
    *is_refused = false;
    uint32_t position = model_find_project(directory);
    if (position != INVALID_INDEX) {
        model.active_position = position;
        return;
    }
    if (model.project_count == APP_PROJECT_LIMIT) {
        refusals.projects += 1;
        *is_refused = true;
        return;
    }
    model.projects[model.project_count] = {};
    model.projects[model.project_count].directory = directory;
    model.active_position = model.project_count;
    model.project_count += 1;
}

static void step_add_project(uint32_t directory) {
    bool is_refused = false;
    model_add_project(directory, &is_refused);
    bool is_opened = app_open_path(&app, directories[directory]);
    if (is_opened == is_refused) fail(is_refused ? "a project was added beyond the limit" : "a project was refused");
    if (is_refused) CHECK(message_ends_with(": too many projects are open; close one first"));
}

static void step_close_project(uint32_t project_position) {
    ModelProject *project = &model.projects[project_position];
    while (project->tab_count > 0) model_remove_tab(project, project->tab_count - 1);
    if (!project_close(&app, app_project_at(project_position))) fail("a project without unsaved documents was not closed");
    memmove(&model.projects[project_position], &model.projects[project_position + 1],
            (model.project_count - project_position - 1) * sizeof(ModelProject));
    model.project_count -= 1;
    if (model.active_position == project_position) {
        // The project that took its place in the order, or the last one.
        model.active_position = model.project_count > 0 ? minimum(project_position, model.project_count - 1) : 0;
    } else if (model.active_position > project_position) {
        model.active_position -= 1;
    }
}

// A path as the command line or the system gives it: the innermost project that contains the
// file shows it, or else a new project for its directory.
static void step_open_path(uint32_t file) {
    uint32_t directory = file / FILES_PER_DIRECTORY;
    uint32_t project_position = INVALID_INDEX;
    for (uint32_t position = 0; position < model.project_count; position += 1) {
        uint32_t candidate = model.projects[position].directory;
        if (!directory_contains(candidate, directory)) continue;
        if (project_position == INVALID_INDEX ||
            directory_depth(candidate) > directory_depth(model.projects[project_position].directory)) {
            project_position = position;
        }
    }
    bool is_project_refused = false;
    if (project_position == INVALID_INDEX) {
        model_add_project(directory, &is_project_refused);
        project_position = model.project_count - 1;
    }
    TabRefusal refusal = TabRefusal::None;
    uint32_t known_position = INVALID_INDEX;
    if (!is_project_refused) {
        known_position = model_find_tab(&model.projects[project_position], file);
        if (known_position == INVALID_INDEX)
            refusal = model_tab_refusal(project_position, model_document_tab_count(file) == 0);
    }
    bool is_opened = app_open_path(&app, file_paths[file]);
    if (is_project_refused) {
        if (is_opened) fail("a file was opened although its project had no room");
        CHECK(message_ends_with(": too many projects are open; close one first"));
    } else if (known_position != INVALID_INDEX) {
        model_select_tab(project_position, known_position);
        if (!is_opened) fail("a path that has a tab was not opened");
    } else if (refusal == TabRefusal::None) {
        model_append_tab(project_position, file);
        if (!is_opened) fail("a path was refused although there is room");
    } else {
        if (is_opened) fail("a path was opened beyond a limit");
        CHECK(message_ends_with(refusal == TabRefusal::Tabs ? ": too many tabs are open; close one first"
                                                            : ": too many documents are open; close one first"));
    }
}

static void step_select() {
    uint32_t project_position = random_below(model.project_count);
    ModelProject *project = &model.projects[project_position];
    uint32_t choice = random_below(4);
    if (choice == 0 || project->tab_count == 0) {
        project_select(&app, app_project_at(project_position));
        model.active_position = project_position;
    } else if (choice == 1) {
        uint32_t tab_position = random_below(project->tab_count);
        tab_select(&app, app.projects[app_project_at(project_position)].tab_indices[tab_position]);
        model_select_tab(project_position, tab_position);
    } else {
        // Relative to the active tab of the active project, wrapping; by the function or by the key.
        ModelProject *active = &model.projects[model.active_position];
        if (active->tab_count == 0) return;
        int32_t step = choice == 2 ? (int32_t)random_below(600) - 300 : 1;
        if (choice == 2) {
            tab_select_relative(&app, step);
        } else {
            CHECK(run("key Control+Tab"));
        }
        int64_t count = active->tab_count;
        active->active_position = (uint32_t)((((int64_t)active->active_position + step) % count + count) % count);
    }
}

// Every document that is open holds the bytes of its file, and nothing is running.
static void check_documents_when_idle() {
    app_wait_until_idle();
    CHECK(app.jobs.started_count == 0);
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT; index += 1) {
        const AppDocument *entry = &app.documents[index];
        if (!entry->is_used) continue;
        CHECK(entry->is_loaded && !entry->is_closing && entry->job_count == 0 && entry->load_job_index == INVALID_INDEX);
        if (entry->path_size == 0) {
            CHECK(entry->document.size == 0);
            continue;
        }
        uint64_t used_size = files.arena.used_size;
        String path = app_document_path(&app, index);
        CHECK(test_file_equals(path, document_bytes(&entry->document, &files.arena)));
        arena_rewind(&files.arena, used_size);
    }
}

static void run_session(uint64_t session_seed, uint32_t step_count) {
    seed = session_seed;
    model = {};
    app_begin(900, 400, 1.0f, nullptr, 0);
    // Every second session gives tabs to its first project only: a project comes to its own limit
    // of tabs only when it shows every document that is open.
    bool has_one_project_with_tabs = session_seed % 2 == 1;
    // In turns the session mostly opens, until the tables are full, and mostly closes.
    bool is_filling = true;
    for (uint32_t step = 0; step < step_count && test_failure_count == 0; step += 1) {
        step_number = step + 1;
        bool is_full = model_tab_count() >= APP_TAB_LIMIT - 8 ||
                       (model.project_count > 0 && model.projects[0].tab_count >= PROJECT_TAB_LIMIT - 2);
        if (random_below(is_filling ? (is_full ? 300 : 20000) : 500) == 0) is_filling = !is_filling;
        uint32_t choice = random_below(100);
        uint32_t open_share = is_filling ? 72 : 20;
        uint32_t close_share = is_filling ? 5 : 55;
        if (model.project_count == 0 || choice >= 92) {
            if (choice % 2 == 0 || model.project_count == 0) {
                step_add_project(random_below(DIRECTORY_COUNT));
            } else if (random_below(is_filling ? 12 : 3) == 0) {
                step_close_project(random_below(model.project_count));
            }
        } else if (choice < open_share) {
            uint32_t project_position = has_one_project_with_tabs ? 0 : random_below(model.project_count);
            uint32_t kind = random_below(20);
            if (kind == 0) {
                step_open_untitled(project_position, random_below(2) == 0);
            } else if (kind < 4 && !has_one_project_with_tabs) {
                step_open_path(random_file());
            } else {
                step_open_file(project_position, random_file());
            }
        } else if (choice < open_share + close_share) {
            uint32_t project_position = random_below(model.project_count);
            uint32_t tab_count = model.projects[project_position].tab_count;
            if (tab_count > 0) step_close_tab(project_position, random_below(tab_count), random_below(4) == 0);
        } else {
            step_select();
        }
        if (random_below(64) == 0) {
            app_wait_until_idle();
        } else {
            app_run_frame(&app, nullptr, 0);
        }
        model_check();
    }
    if (test_failure_count == 0) check_documents_when_idle();
    // Everything is given back.
    while (model.project_count > 0 && test_failure_count == 0) {
        step_close_project(model.project_count - 1);
        model_check();
    }
    app_wait_until_idle();
    uint32_t used_tab_count = 0;
    for (uint32_t index = 0; index < APP_TAB_LIMIT; index += 1) used_tab_count += app.tabs[index].is_used ? 1 : 0;
    CHECK(used_tab_count == 0 && used_document_count() == 0 && app.project_count == 0 && app.jobs.started_count == 0);
    app_end();
    if (test_failure_count > 0) fprintf(stderr, "session with seed %llu failed\n", (unsigned long long)session_seed);
}

int main(int argument_count, char **arguments) {
    line_hash_set_secret(0x7AB1E5);
    test_files_begin(&files, 64ull << 20);
    String tree = test_path(&files, "tree");
    CHECK(mkdir(test_c_string(tree), 0755) == 0);
    for (uint32_t directory = 0; directory < DIRECTORY_COUNT; directory += 1) {
        StringBuilder name = string_builder_create(32, &files.arena);
        string_builder_append(&name, string_literal("directory "));
        string_builder_append_uint64(&name, directory);
        String parent =
            directory < DIRECTORY_COUNT - 2 ? tree : directories[directory == DIRECTORY_COUNT - 2 ? 0 : directory - 1];
        directories[directory] = path_join(parent, string_builder_string(&name), &files.arena);
        CHECK(mkdir(test_c_string(directories[directory]), 0755) == 0);
        for (uint32_t file = 0; file < FILES_PER_DIRECTORY; file += 1) {
            StringBuilder file_name = string_builder_create(64, &files.arena);
            string_builder_append(&file_name, string_literal("file "));
            string_builder_append_uint64(&file_name, file);
            string_builder_append(&file_name, string_literal(".txt"));
            uint32_t number = directory * FILES_PER_DIRECTORY + file;
            file_paths[number] = path_join(directories[directory], string_builder_string(&file_name), &files.arena);
            StringBuilder content = string_builder_create(64, &files.arena);
            string_builder_append(&content, string_literal("the text of file "));
            string_builder_append_uint64(&content, number);
            string_builder_append_byte(&content, '\n');
            CHECK(test_file_write(file_paths[number], string_builder_string(&content)));
        }
    }

    // With arguments: <first seed> <session count> <steps>.
    uint64_t first_seed = argument_count > 1 ? strtoull(arguments[1], nullptr, 10) : 1;
    uint32_t session_count = argument_count > 2 ? (uint32_t)strtoul(arguments[2], nullptr, 10) : 2;
    uint32_t step_count =
        argument_count > 3 ? (uint32_t)strtoul(arguments[3], nullptr, 10) : (memory_is_guarded() ? 2500 : 12000);
    for (uint32_t session = 0; session < session_count && test_failure_count == 0; session += 1) {
        run_session(first_seed + session, step_count);
    }
    printf("refused: %u at the tab limit of a project, %u at the tab limit, %u at the document limit, %u at the project "
           "limit\n",
           refusals.project_tabs, refusals.tabs, refusals.documents, refusals.projects);
    // A run of the full length is worth something only when it came to the limits.
    if (session_count >= 2 && step_count >= 10000 && test_failure_count == 0) {
        CHECK(refusals.project_tabs > 0 && refusals.tabs > 0 && refusals.documents > 0 && refusals.projects > 0);
    }

    test_files_end(&files);
    return test_finish("app_core_tables_model");
}
