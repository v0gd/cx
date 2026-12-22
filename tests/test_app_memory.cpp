#include "test_app_measure.h"

// What the editor keeps in memory: the physical footprint of the process, the number the
// `footprint` tool and the Activity Monitor show, scene by scene; what an edit adds to it; and a
// long session of random ordinary commands, over which it must stay where it was. The scenes run
// in one process one after another, so each also shows what the one before it left behind.
// CX_MEASURE_FULL=1 uses the sizes of the report and CX_SOAK=1 makes the session a million frames
// long. CX_MEASURE_SOURCES names a directory of sources that is copied and opened file by file;
// and when CX_MEASURE_DIRECTORY names a directory, `footprint` and `vmmap --summary` write there
// what they see of each scene.

constexpr uint32_t WINDOW_WIDTH = 2400;
constexpr uint32_t WINDOW_HEIGHT = 1600;
// What the footprint may gain from the first third of a session to its last.
constexpr uint64_t SESSION_GROWTH_SIZE_LIMIT = 8ull << 20;
// And what its largest footprint within a round may gain, with what the graphics driver holds.
constexpr uint64_t SESSION_PEAK_GROWTH_SIZE_LIMIT = 64ull << 20;

static uint64_t process_footprint;
static uint64_t empty_footprint;

static double megabytes(uint64_t size) {
    return (double)size / (double)(1ull << 20);
}

static uint64_t virtual_size() {
    task_vm_info_data_t info = {};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) != KERN_SUCCESS) return 0;
    return info.virtual_size;
}

// The settled footprint in a run that measures; a run that only has to reach the code does not
// wait for the graphics driver, and its numbers of the scenes are too high by what that holds.
static uint64_t scene_footprint() {
    return test_is_measuring() ? settled_footprint() : physical_footprint();
}

static uint64_t scene_report(const char *scene, const char *file_name) {
    app_run_until_idle(&app);
    uint64_t footprint = scene_footprint();
    printf("  %-58s %8.1f MB (%+8.1f MB against the empty editor); %7.1f GB of addresses reserved\n", scene,
           megabytes(footprint), megabytes(footprint) - megabytes(empty_footprint), megabytes(virtual_size()) / 1024.0);
    printf("    glyph atlas: %u glyphs in %u of %u rows of the coverage texture and %u of %u rows of the color texture\n",
           app.atlas.glyph_count, app.atlas.coverage.shelf_y + app.atlas.coverage.shelf_height, app.atlas.coverage.height,
           app.atlas.color.shelf_y + app.atlas.color.shelf_height, app.atlas.color.height);
    const char *directory = getenv("CX_MEASURE_DIRECTORY");
    if (directory != nullptr) {
        char command[2048];
        snprintf(command, sizeof(command),
                 "footprint %d > '%s/footprint-%s.txt' 2>&1; vmmap --summary %d > '%s/vmmap-%s.txt' 2>&1", getpid(),
                 directory, file_name, getpid(), directory, file_name);
        int32_t status = system(command);
        if (status != 0) printf("    (the tools did not run: status %d)\n", status);
    }
    fflush(stdout);
    return footprint;
}

static void scene_end() {
    app_end();
    printf("    after the application ended: %.1f MB\n", megabytes(scene_footprint()));
}

static void scene_empty() {
    process_footprint = scene_footprint();
    printf("  %-58s %8.1f MB\n", "the process before the application starts", megabytes(process_footprint));
    app_begin(WINDOW_WIDTH, WINDOW_HEIGHT, 2.0f, nullptr, 0);
    empty_footprint = scene_footprint();
    scene_report("the empty editor, 2400 x 1600 pixels at scale 2", "empty");
    const GlyphAtlas *atlas = &app.atlas;
    printf("    of it: glyph atlas %u x %u and %u x %u texels, %.1f MB; struct App %.1f MB, of which the tables of "
           "documents, tabs, projects and jobs are written only where used\n",
           atlas->coverage.width, atlas->coverage.height, atlas->color.width, atlas->color.height,
           megabytes((uint64_t)atlas->coverage.width * atlas->coverage.height +
                     (uint64_t)atlas->color.width * atlas->color.height * 4),
           megabytes(sizeof(App)));
    // The textures start no larger than ordinary text needs: a megabyte, in memory and on the GPU.
    CHECK((uint64_t)atlas->coverage.width * atlas->coverage.height +
              (uint64_t)atlas->color.width * atlas->color.height * 4 <=
          1ull << 20);
    scene_end();
}

static void scene_small_file() {
    String directory = test_path(&files, "small");
    CHECK(mkdir(test_c_string(directory), 0755) == 0);
    uint64_t used_size = git_arena.used_size;
    String path = path_in(directory, "small.cpp");
    CHECK(test_file_write(path, measure_source_text(&git_arena, 200, 0)));
    String paths[] = {directory, path};
    app_begin(WINDOW_WIDTH, WINDOW_HEIGHT, 2.0f, paths, 2);
    arena_rewind(&git_arena, used_size);
    scene_report("one file of 200 lines in a project of one file", "small-file");
    scene_end();
}

// Every file of a source tree open in tabs: this editor's sources when CX_MEASURE_SOURCES names
// them, else two hundred files of six hundred lines.
static void scene_sources() {
    String directory = test_path(&files, "sources");
    const char *sources = getenv("CX_MEASURE_SOURCES");
    if (sources != nullptr) {
        git(files.directory, "cp -R '%s' sources", sources);
    } else {
        CHECK(mkdir(test_c_string(directory), 0755) == 0);
        uint64_t used_size = git_arena.used_size;
        String text = measure_source_text(&git_arena, 600, 0);
        char name[32];
        for (uint32_t index = 0; index < 200; index += 1) {
            snprintf(name, sizeof(name), "source%03u.cpp", index);
            CHECK(test_file_write(path_in(directory, name), text));
        }
        arena_rewind(&git_arena, used_size);
    }
    String resolved = {};
    CHECK(file_path_resolve(directory, &git_arena, &resolved) == FileResult::Ok);
    app_begin(WINDOW_WIDTH, WINDOW_HEIGHT, 2.0f, &resolved, 1);
    uint32_t project_index = project_of(resolved);
    const ProjectFileIndex *index = project_files_index(&app, project_index);
    uint32_t file_count = 0;
    uint32_t opened_count = 0;
    uint64_t file_size = 0;
    for (uint32_t entry_index = 0; entry_index < index->entry_count; entry_index += 1) {
        if (index->entries[entry_index].kind != ProjectFileKind::File || index->entries[entry_index].is_ignored) continue;
        file_count += 1;
        uint64_t used_size = git_arena.used_size;
        uint8_t relative_path[PROJECT_FILE_PATH_SIZE_LIMIT];
        uint64_t relative_size = 0;
        CHECK(project_file_index_path(index, entry_index, relative_path, sizeof(relative_path), &relative_size));
        String path = path_join(resolved, {relative_path, relative_size}, &git_arena);
        FileIdentity identity = {};
        if (file_identity_read(path, &identity) == FileResult::Ok) file_size += identity.size;
        opened_count += tab_open(&app, project_index, path) != INVALID_INDEX ? 1 : 0;
        arena_rewind(&git_arena, used_size);
        if (file_count % 32 == 0) app_run_until_idle(&app);
    }
    app_run_until_idle(&app);
    uint64_t line_count = 0;
    for (uint32_t document_index = 0; document_index < APP_DOCUMENT_LIMIT; document_index += 1) {
        if (app.documents[document_index].is_used && app.documents[document_index].is_loaded) {
            line_count += document_line_count(&app.documents[document_index].document);
        }
    }
    char scene[128];
    snprintf(scene, sizeof(scene), "%s: %u of %u files open, %.1f MB, %llu lines",
             sources != nullptr ? "the sources of this editor" : "generated sources", opened_count, file_count,
             megabytes(file_size), (unsigned long long)line_count);
    uint64_t footprint = scene_report(scene, "sources");
    CHECK(opened_count == minimum<uint32_t>(file_count, APP_DOCUMENT_LIMIT) && used_document_count() == opened_count);
    if (opened_count > 0) {
        printf("    per open file: %.0f KB\n", (megabytes(footprint) - megabytes(empty_footprint)) * 1024.0 / opened_count);
    }
    // Every tab shown once: each then has its layout and its syntax states.
    for (uint32_t count = 0; count < opened_count; count += 1) {
        PlatformEvent event = key_event(Key::Tab, MODIFIER_CONTROL, false);
        app_run_frame(&app, &event, 1);
        measure_owed_frames(4);
    }
    footprint = scene_report("the same after every tab was shown once", "sources-shown");
    // Source text in the colors of the theme fits into the rows the textures start with.
    CHECK(app.atlas.coverage.height == GLYPH_ATLAS_HEIGHT_MINIMUM && app.atlas.color.height == GLYPH_ATLAS_HEIGHT_MINIMUM);
    if (opened_count > 0) {
        printf("    per open file: %.0f KB\n", (megabytes(footprint) - megabytes(empty_footprint)) * 1024.0 / opened_count);
    }
    scene_end();
}

static void scene_many_projects() {
    static String directories[APP_PROJECT_LIMIT];
    uint32_t project_count = (uint32_t)measure_scale(APP_PROJECT_LIMIT, 4, 2);
    uint32_t file_count = (uint32_t)measure_scale(100000, 2000, 100);
    measure_many_projects(project_count, file_count, directories);
    uint64_t start = time_now_nanoseconds();
    app_begin(WINDOW_WIDTH, WINDOW_HEIGHT, 2.0f, directories, project_count);
    CHECK(run("wait"));
    char scene[128];
    snprintf(scene, sizeof(scene), "%u projects of %u files, each a repository (listed in %.1f s)", project_count,
             file_count, test_seconds_since(start));
    uint64_t footprint = scene_report(scene, "many-projects");
    uint64_t index_size = 0;
    uint64_t index_reserved_size = 0;
    uint64_t entry_count = 0;
    uint32_t listed_count = 0;
    for (uint32_t project_index = 0; project_index < APP_PROJECT_LIMIT; project_index += 1) {
        if (!app.projects[project_index].is_used) continue;
        const ProjectFileIndex *index = project_files_index(&app, project_index);
        index_size += index->arena.used_size;
        index_reserved_size += index->arena.reserved_size;
        entry_count += index->entry_count;
        listed_count += app.projects[project_index].git.has_listed ? 1 : 0;
    }
    CHECK(listed_count == project_count && entry_count >= (uint64_t)project_count * file_count);
    printf("    per project: %.1f MB; the lists of files hold %llu entries in %.1f MB (%.1f MB reserved)\n",
           (megabytes(footprint) - megabytes(empty_footprint)) / project_count, (unsigned long long)entry_count,
           megabytes(index_size), megabytes(index_reserved_size));
    // The side panel of every project shown once, with its changed files.
    for (uint32_t count = 0; count < project_count; count += 1) {
        project_select(&app, project_of(directories[count]));
        CHECK(run("wait\nkey Shift+Command+K\nwait\nkey Shift+Command+E\nwait"));
    }
    scene_report("the same after every project showed both of its trees", "many-projects-shown");
    scene_end();
}

// As many documents as the table holds: sixteen projects of sixteen tabs.
static void scene_documents() {
    static String directories[APP_PROJECT_LIMIT];
    constexpr uint32_t PROJECT_TAB_COUNT = APP_DOCUMENT_LIMIT / APP_PROJECT_LIMIT;
    uint32_t project_count = (uint32_t)measure_scale(APP_PROJECT_LIMIT, APP_PROJECT_LIMIT, 2);
    char name[32];
    for (uint32_t project = 0; project < project_count; project += 1) {
        snprintf(name, sizeof(name), "documents%02u", project);
        directories[project] = repository_create(name, "");
        uint64_t used_size = git_arena.used_size;
        String text = measure_source_text(&git_arena, 600, 0);
        String changed_text = measure_source_text(&git_arena, 600, 50);
        for (uint32_t file = 0; file < PROJECT_TAB_COUNT; file += 1) {
            snprintf(name, sizeof(name), "source%02u.cpp", file);
            CHECK(test_file_write(path_in(directories[project], name), text));
        }
        commit_all(directories[project], "first");
        for (uint32_t file = 0; file < PROJECT_TAB_COUNT; file += 2) {
            snprintf(name, sizeof(name), "source%02u.cpp", file);
            CHECK(test_file_write(path_in(directories[project], name), changed_text));
        }
        arena_rewind(&git_arena, used_size);
    }
    app_begin(WINDOW_WIDTH, WINDOW_HEIGHT, 2.0f, directories, project_count);
    for (uint32_t project = 0; project < project_count; project += 1) {
        for (uint32_t file = 0; file < PROJECT_TAB_COUNT; file += 1) {
            snprintf(name, sizeof(name), "source%02u.cpp", file);
            uint64_t used_size = git_arena.used_size;
            CHECK(app_open_path(&app, path_in(directories[project], name)));
            arena_rewind(&git_arena, used_size);
        }
        app_run_until_idle(&app);
    }
    CHECK(used_document_count() == project_count * PROJECT_TAB_COUNT);
    char scene[128];
    snprintf(scene, sizeof(scene), "%u documents of 600 lines with hunks in %u repositories", used_document_count(),
             project_count);
    uint64_t footprint = scene_report(scene, "documents");
    printf("    per document: %.0f KB\n",
           (megabytes(footprint) - megabytes(empty_footprint)) * 1024.0 / (project_count * PROJECT_TAB_COUNT));
    scene_end();
}

// What typing adds: every edit stays in the added store and in the undo history until the
// document is closed, which gives all of it back.
static void scene_editing() {
    String directory = test_path(&files, "editing");
    CHECK(mkdir(test_c_string(directory), 0755) == 0);
    uint64_t used_size = git_arena.used_size;
    String path = path_in(directory, "edited.cpp");
    CHECK(test_file_write(path, measure_source_text(&git_arena, 2000, 0)));
    String paths[] = {directory, path};
    app_begin(WINDOW_WIDTH, WINDOW_HEIGHT, 2.0f, paths, 2);
    arena_rewind(&git_arena, used_size);
    uint64_t before = scene_report("a file of 2000 lines before it is edited", "editing-before");
    uint32_t edit_count = (uint32_t)measure_scale(400000, 3000, 300);
    for (uint32_t edit = 0; edit < edit_count; edit += 1) {
        // Words and lines, with the caret moved now and then so that the edits are not one run.
        PlatformEvent event = edit % 64 == 63 ? key_event(Key::Return, 0, false) : text_event(edit % 9 == 8 ? " " : "x");
        app_run_frame(&app, &event, 1);
        if (edit % 1000 == 999) {
            event = key_event(Key::PageDown, 0, false);
            app_run_frame(&app, &event, 1);
        }
    }
    const Document *document = &app.documents[active_document()].document;
    char scene[128];
    snprintf(scene, sizeof(scene), "after %u edits typed into it", edit_count);
    uint64_t after = scene_report(scene, "editing-after");
    printf("    per edit: %.0f bytes; the undo history holds %llu edits and %llu pieces, the added store %llu bytes\n",
           (double)(after > before ? after - before : 0) / edit_count, (unsigned long long)document->undo_records.count,
           (unsigned long long)document->undo_pieces.count, (unsigned long long)document->added.size);
    CHECK(run("key Command+W\nwait\nanswer Discard\nwait"));
    uint64_t closed = scene_report("after its tab was closed", "editing-closed");
    // What the closed document held is given back, up to what one job's arena keeps.
    CHECK(closed < before + (4ull << 20) || !test_is_measuring());
    scene_end();
}

static uint64_t session_seed = 0x5E5510;

static uint32_t session_random(uint32_t count) {
    return (uint32_t)(random_next(&session_seed) % count);
}

// One random ordinary command as one frame.
static void session_step(uint32_t file_count) {
    static const char *const WORDS[] = {"value", " ", "index", "(", ");", " = ", "table",
                                        "\t",    "0", "a",     "é", "{",  "}",   "// "};
    static const Key MOVES[] = {Key::Left, Key::Right, Key::Up, Key::Down, Key::Home, Key::End, Key::PageUp, Key::PageDown};
    uint32_t choice = session_random(100);
    PlatformEvent event = {};
    if (choice < 40) {
        event = text_event(WORDS[session_random(sizeof(WORDS) / sizeof(WORDS[0]))]);
    } else if (choice < 46) {
        event = key_event(Key::Return, 0, false);
    } else if (choice < 54) {
        event = key_event(session_random(4) == 0 ? Key::Delete : Key::Backspace, 0, session_random(2) == 0);
    } else if (choice < 70) {
        uint8_t modifiers = session_random(4) == 0 ? MODIFIER_SHIFT : 0;
        if (session_random(8) == 0) modifiers |= MODIFIER_OPTION;
        event = key_event(MOVES[session_random(sizeof(MOVES) / sizeof(MOVES[0]))], modifiers, session_random(3) == 0);
    } else if (choice < 76) {
        event = key_event(Key::Z, session_random(3) == 0 ? MODIFIER_COMMAND | MODIFIER_SHIFT : MODIFIER_COMMAND, false);
    } else if (choice < 79) {
        static const Key CLIPBOARD_KEYS[] = {Key::C, Key::V, Key::X};
        event = key_event(CLIPBOARD_KEYS[session_random(3)], MODIFIER_COMMAND, false);
    } else if (choice < 84) {
        event = scroll_event(1500.0f, 800.0f, (float)((int32_t)session_random(1200) - 600), ScrollPhase::Single);
    } else if (choice < 89) {
        static const PlatformEventKind POINTER_KINDS[] = {PlatformEventKind::PointerPress, PlatformEventKind::PointerMove,
                                                          PlatformEventKind::PointerRelease};
        event = pointer_event(POINTER_KINDS[session_random(3)], 700.0f + (float)session_random(1600),
                              200.0f + (float)session_random(1300));
    } else if (choice < 92) {
        event = key_event(Key::Tab, MODIFIER_CONTROL, false);
    } else if (choice < 94) {
        event = key_event(Key::F7, session_random(2) == 0 ? MODIFIER_SHIFT : 0, false);
    } else if (choice < 95) {
        event = key_event(Key::S, MODIFIER_COMMAND, false);
    } else if (choice < 96) {
        event = key_event(Key::Z, MODIFIER_OPTION | MODIFIER_COMMAND, false);
    } else if (choice < 97) {
        event.kind = PlatformEventKind::WindowResize;
        event.width = 1600 + session_random(800);
        event.height = 1000 + session_random(600);
        event.scale_factor = 2.0f;
    } else if (choice < 98) {
        // The find strip: a pattern, a few matches, and back to the text.
        static const PlatformEvent FIND_EVENTS[] = {
            key_event(Key::F, MODIFIER_COMMAND, false), text_event("value"),
            key_event(Key::G, MODIFIER_COMMAND, false), key_event(Key::G, MODIFIER_COMMAND, false),
            key_event(Key::Escape, 0, false),
        };
        for (uint32_t index = 0; index + 1 < sizeof(FIND_EVENTS) / sizeof(FIND_EVENTS[0]); index += 1) {
            app_run_frame(&app, &FIND_EVENTS[index], 1);
        }
        event = FIND_EVENTS[4];
    } else if (choice < 99) {
        // Quick open: a pattern, its rows, and away.
        PlatformEvent open = key_event(Key::P, MODIFIER_COMMAND, false);
        app_run_frame(&app, &open, 1);
        char pattern[16];
        snprintf(pattern, sizeof(pattern), "s%u", session_random(file_count));
        PlatformEvent typed = text_event(pattern);
        app_run_frame(&app, &typed, 1);
        app_run_until_idle(&app);
        event = key_event(Key::Escape, 0, false);
    } else {
        event = key_event(session_random(2) == 0 ? Key::K : Key::E, MODIFIER_COMMAND | MODIFIER_SHIFT, false);
    }
    app_run_frame(&app, &event, 1);
}

constexpr uint32_t SESSION_SAMPLE_LIMIT = 256;

static uint64_t session_samples_median(const uint64_t *values, uint32_t count) {
    static uint64_t sorted[SESSION_SAMPLE_LIMIT];
    for (uint32_t index = 0; index < count; index += 1) {
        uint32_t place = index;
        for (; place > 0 && sorted[place - 1] > values[index]; place -= 1) sorted[place] = sorted[place - 1];
        sorted[place] = values[index];
    }
    return count > 0 ? sorted[count / 2] : 0;
}

// A session of random ordinary commands in four files of a repository, in rounds: after each the
// tabs are closed without saving, the footprint is sampled once it has settled, and the files are
// opened again. Within a round the footprint is sampled as it is, with what the graphics driver
// holds for a moment.
static void scene_session() {
    constexpr uint32_t FILE_COUNT = 4;
    constexpr uint32_t SAMPLE_LIMIT = SESSION_SAMPLE_LIMIT;
    constexpr uint32_t PEAK_SAMPLE_FRAME_COUNT = 250;
    String directory = repository_create("session", "");
    char name[32];
    uint64_t used_size = git_arena.used_size;
    String text = measure_source_text(&git_arena, 3000, 0);
    String changed_text = measure_source_text(&git_arena, 3000, 50);
    String paths[FILE_COUNT + 1];
    paths[0] = directory;
    for (uint32_t file = 0; file < FILE_COUNT; file += 1) {
        snprintf(name, sizeof(name), "s%u.cpp", file);
        paths[1 + file] = path_in(directory, name);
        CHECK(test_file_write(paths[1 + file], text));
    }
    commit_all(directory, "first");
    for (uint32_t file = 0; file < FILE_COUNT; file += 1) CHECK(test_file_write(paths[1 + file], changed_text));

    const char *soak = getenv("CX_SOAK");
    bool is_soak = soak != nullptr && soak[0] == '1' && test_is_measuring();
    uint64_t frame_count = is_soak ? 1000000 : measure_scale(100000, 3000, 1000);
    const uint32_t ROUND_FRAME_COUNT = is_soak ? 10000 : 500;
    uint32_t round_count = minimum<uint32_t>((uint32_t)(frame_count / ROUND_FRAME_COUNT), SAMPLE_LIMIT);
    static uint64_t samples[SAMPLE_LIMIT];
    static uint64_t peaks[SAMPLE_LIMIT];
    app_begin(WINDOW_WIDTH, WINDOW_HEIGHT, 2.0f, paths, FILE_COUNT + 1);
    uint64_t start = time_now_nanoseconds();
    uint64_t processor_start = thread_processor_nanoseconds();
    uint64_t session_frame_count = 0;
    for (uint32_t round = 0; round < round_count; round += 1) {
        for (uint32_t frame = 0; frame < ROUND_FRAME_COUNT; frame += 1) {
            session_step(FILE_COUNT);
            session_frame_count += 1;
            if (frame % PEAK_SAMPLE_FRAME_COUNT == 0) peaks[round] = maximum(peaks[round], physical_footprint());
            // A question (a file that was saved and changed) is answered as a user would.
            if (app.question.is_open) CHECK(run("answer Cancel\nwait") || run("key Escape\nwait"));
        }
        app_run_until_idle(&app);
        if (app.question.is_open) CHECK(run("key Escape\nwait"));
        // Every tab is closed without saving, the files are as they were, and they are opened again.
        for (uint32_t count = 0; count < APP_TAB_LIMIT && app_active_tab(&app) != INVALID_INDEX; count += 1) {
            bool is_unsaved = app_document_is_unsaved(&app, active_document());
            CHECK(run(is_unsaved ? "key Command+W\nwait\nanswer Discard\nwait" : "key Command+W\nwait"));
        }
        CHECK(app_active_tab(&app) == INVALID_INDEX && used_document_count() == 0);
        samples[round] = settled_footprint();
        for (uint32_t file = 0; file < FILE_COUNT; file += 1) {
            CHECK(test_file_write(paths[1 + file], changed_text));
            CHECK(app_open_path(&app, paths[1 + file]));
        }
        app_run_until_idle(&app);
    }
    printf("  a session of %llu random commands, %llu drawn frames, in %.1f s (%.1f s of the main loop thread), %u rounds; "
           "footprint with every tab closed:\n",
           (unsigned long long)session_frame_count, (unsigned long long)app.drawn_frame_count, test_seconds_since(start),
           (double)(thread_processor_nanoseconds() - processor_start) / 1e9, round_count);
    uint32_t step = maximum<uint32_t>(round_count / 12, 1);
    printf("   ");
    for (uint32_t round = 0; round < round_count; round += step) printf(" %.1f", megabytes(samples[round]));
    printf(" MB (every %u rounds), the last %.1f MB\n", step, megabytes(samples[round_count - 1]));
    printf("    the largest footprint within a round, with what the graphics driver holds for a moment:\n   ");
    uint64_t peak_maximum = 0;
    for (uint32_t round = 0; round < round_count; round += 1) peak_maximum = maximum(peak_maximum, peaks[round]);
    for (uint32_t round = 0; round < round_count; round += step) printf(" %.1f", megabytes(peaks[round]));
    printf(" MB (every %u rounds), the largest of all %.1f MB\n", step, megabytes(peak_maximum));
    if (round_count >= 6) {
        uint32_t third = round_count / 3;
        // The first round is left out: it holds what every later round holds too. Medians, because
        // a value that was taken while the graphics driver still held its memory says nothing.
        uint64_t first = session_samples_median(samples + 1, third);
        uint64_t last = session_samples_median(samples + round_count - third, third);
        uint32_t held_count = 0;
        for (uint32_t round = 0; round < round_count; round += 1) {
            held_count += samples[round] > first + SESSION_PEAK_GROWTH_SIZE_LIMIT ? 1 : 0;
        }
        double growth = megabytes(last) - megabytes(first);
        printf("    median of the last third against the median of the first: %+.2f MB, %+.1f bytes per frame; %u of %u "
               "values were taken while the graphics driver held its memory\n",
               growth, growth * 1048576.0 / ((double)(round_count - third) * ROUND_FRAME_COUNT), held_count, round_count);
        CHECK(last < first + SESSION_GROWTH_SIZE_LIMIT);
        CHECK(held_count < third / 2 + 1);
        // What the driver holds for a moment does not grow with the session either.
        uint64_t first_peak = 0;
        uint64_t last_peak = 0;
        for (uint32_t round = 1; round <= third; round += 1) first_peak = maximum(first_peak, peaks[round]);
        for (uint32_t round = round_count - third; round < round_count; round += 1)
            last_peak = maximum(last_peak, peaks[round]);
        if (test_is_measuring()) CHECK(last_peak < first_peak + SESSION_PEAK_GROWTH_SIZE_LIMIT);
    }
    arena_rewind(&git_arena, used_size);
    scene_report("the session at its end", "session");
    scene_end();
}

int main(int argument_count, char **arguments) {
    project_git_tests_begin();
    const char *filter = argument_count > 1 ? arguments[1] : "";
    measure_print_load();
    scene_empty();
    if (strstr("small", filter) != nullptr) scene_small_file();
    if (strstr("sources", filter) != nullptr) scene_sources();
    if (strstr("projects", filter) != nullptr) scene_many_projects();
    if (strstr("documents", filter) != nullptr) scene_documents();
    if (strstr("editing", filter) != nullptr) scene_editing();
    if (strstr("session", filter) != nullptr) scene_session();
    measure_print_load();
    project_git_tests_end();
    return test_finish("app_memory");
}
