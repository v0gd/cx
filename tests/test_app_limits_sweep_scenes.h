#pragma once

#include "test_app_limits_sweep.h"

// The scenes of the sweep (test_app_limits_sweep.h): what a user does with the application, from
// its start to its end. Every test_app_limits_sweep_<k>_of_<n>.cpp runs all of them without a
// refusal and its own share of the runs with one.

enum Scene : uint32_t {
    SCENE_TYPE,
    SCENE_CARETS,
    SCENE_CLIPBOARD,
    SCENE_FIND,
    SCENE_REPLACE,
    SCENE_GO_TO_LINE,
    SCENE_SOFT_WRAP,
    SCENE_GLYPHS,
    SCENE_SESSION_START,
    SCENE_COMMAND_LINE,
    SCENE_OPEN_PROJECT,
    SCENE_TREE_OPEN,
    SCENE_QUICK_OPEN,
    SCENE_SAVE_AS,
    SCENE_CHANGE_ON_DISK,
    SCENE_CLOSE_TAB,
    SCENE_CLOSE_PROJECT,
    SCENE_HUNKS,
    SCENE_BASE_PICKER,
    SCENE_KEY_LIST,
    SCENE_SIDE_PANEL,
    SCENE_SETTINGS,
    SCENE_SESSION_WRITE,
    SCENE_QUIT,
    SCENE_COUNT,
};

static const char *const SCENE_NAMES[SCENE_COUNT] = {
    "type",          "carets",       "clipboard",    "find",      "replace",    "go to line", "soft wrap",      "glyphs",
    "session start", "command line", "open project", "tree open", "quick open", "save as",    "change on disk", "close tab",
    "close project", "hunks",        "base picker",  "key list",  "side panel", "settings",   "session write",  "quit",
};

static String settings_path;
static String theme_path;
static String session_path;

static void scene_start(uint32_t scene) {
    unlink(test_c_string(settings_path));
    unlink(test_c_string(theme_path));
    switch (scene) {
    case SCENE_SESSION_START: {
        // A run that leaves a session of two projects and five tabs, then the start that restores it.
        sweep_start(sweep.projects, 2, false, false);
        const char *names[] = {"alpha/main.cpp", "alpha/long.txt", "alpha/notes.txt", "beta/readme.txt", "beta/script.py"};
        for (const char *name : names)
            CHECK(app_open_path(&app, sweep_path(name)) && run("wait\nkey Command+Down\nkey Shift+Up"));
        CHECK(run("key Command+1\nkey Control+Tab\nwait"));
        app_destroy(&app);
        test_platform_destroy();
        sweep_start(nullptr, 0, true, true);
        break;
    }
    case SCENE_COMMAND_LINE: {
        String paths[3] = {sweep.projects[1], sweep_path("alpha/main.cpp:4:5"), sweep_path("alpha/notes.txt")};
        sweep_start(paths, 3, false, true);
        break;
    }
    case SCENE_OPEN_PROJECT: sweep_start(&sweep.projects[1], 1, false, false); break;
    default: sweep_start(sweep.projects, 2, false, false); break;
    }
}

static void write_user_file(String path, const char *text) {
    CHECK(file_write_all(path, string_from_c_string(text)) == FileResult::Ok);
}

// The settings directory changed: the application reads the settings and the theme again.
static void act_report_settings() {
    app_report_change(settings_path);
    sweep_begin_step();
    app_run_platform_frame(0.0);
    app_run_until_idle(&app);
    sweep_end_step();
}

static void act_pass_session_delay() {
    sweep_begin_step();
    app.headless_time_nanoseconds += SESSION_WRITE_DELAY_NANOSECONDS;
    app_run_frame(&app, nullptr, 0);
    app_run_until_idle(&app);
    sweep_end_step();
}

static void act_quit_request() {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::QuitRequest;
    act_event(&event);
}

static void act_close_project(String directory) {
    uint32_t project_index = project_find_containing(&app, directory);
    if (project_index == INVALID_INDEX) return;
    sweep_begin_step();
    project_close(&app, project_index);
    app_run_until_idle(&app);
    sweep_end_step();
}

// "choose <first>", the keys, "choose <second>" and more keys, as one script.
static void act_choose(const char *first_name, const char *keys, const char *second_name, const char *more_keys) {
    uint64_t used_size = git_arena.used_size;
    StringBuilder script = string_builder_create(16384, &git_arena);
    string_builder_append(&script, string_literal("choose "));
    string_builder_append(&script, sweep_path(first_name));
    string_builder_append(&script, string_from_c_string(keys));
    if (second_name != nullptr) {
        string_builder_append(&script, string_literal("choose "));
        string_builder_append(&script, sweep_path(second_name));
        string_builder_append(&script, string_from_c_string(more_keys));
    }
    string_builder_append_byte(&script, 0);
    act((const char *)script.data);
    arena_rewind(&git_arena, used_size);
}

static void scene_act(uint32_t scene) {
    switch (scene) {
    case SCENE_TYPE:
        act_open(sweep_path("alpha/main.cpp"));
        act("key Command+Up\ntext // typed\nkey Return\ntext int value = 0;\nkey Return\nkey Command+S\nwait");
        break;
    case SCENE_CARETS:
        act_open(sweep_path("alpha/main.cpp"));
        act("key Command+Up\nkey Shift+Down\nkey Shift+Right\nkey Command+L\nkey Command+D\nkey Left");
        act("key Option+Command+Down\nkey Option+Command+Down\nkey Option+Command+Down\nkey Option+Command+Down");
        act("text ab\nkey Tab\nkey Shift+Option+Right\nkey Backspace\nkey Command+/\nkey Shift+Command+D");
        act("key Command+Z\nkey Command+Z\nkey Shift+Command+Z\nkey Option+Up\nkey Escape\nkey Command+S\nwait");
        break;
    case SCENE_CLIPBOARD:
        act_open(sweep_path("alpha/main.cpp"));
        act("key Command+Down\nkey Shift+Command+Up\nkey Command+C\nkey Command+Down\nkey Command+V\nkey Command+V");
        act("key Command+Up\nkey Shift+Down\nkey Shift+Down\nkey Command+X\nkey Command+Down\nkey Command+V");
        act("key Command+S\nwait");
        break;
    case SCENE_FIND:
        act_open(sweep_path("alpha/long.txt"));
        act("key Command+F\ntext fox\nwait\nkey Return\nkey Return\nkey Shift+Return\nkey Option+Command+W\nwait");
        act("key Option+Command+C\nwait\nkey Command+G\nkey Shift+Command+G\nkey Escape\nwait");
        break;
    case SCENE_REPLACE:
        act_open(sweep_path("alpha/long.txt"));
        act("key Option+Command+F\ntext lazy\nkey Tab\ntext idle\nwait\nkey Command+Return\nwait");
        act("key Option+Command+Return\nwait\nkey Escape\nkey Command+S\nwait");
        break;
    case SCENE_GO_TO_LINE:
        act_open(sweep_path("alpha/long.txt"));
        act("key Control+G\ntext 250:7\nkey Return\nwait\nkey Control+G\ntext 12\nkey Return\nwait\ntext here");
        act("key Command+S\nwait");
        break;
    case SCENE_SOFT_WRAP:
        act_open(sweep_path("alpha/long.txt"));
        act("key Option+Command+Z\nwait\nresize 420 300\nwait\nkey PageDown\nkey PageDown\nkey Command+Down\nwait");
        act("resize 1400 900\nwait\nkey Command+Up\nkey Option+Command+Z\nwait\nresize 1000 600\nwait");
        break;
    case SCENE_GLYPHS:
        act_open(sweep_path("alpha/unicode.txt"));
        act("key Command+=\nwait\nkey Command+=\nwait\nkey Command+Down");
        act("text \xE2\x82\xAC\xE2\x80\xA0\xE2\x99\xA5\nwait\nkey Command+0\nwait");
        break;
    case SCENE_SESSION_START: act("key Control+Tab\nwait\nkey Command+2\nwait\nkey Command+1\nwait"); break;
    case SCENE_COMMAND_LINE:
        act_open(sweep_path("alpha/main.cpp"));
        act("text typed\nkey Command+S\nwait");
        break;
    case SCENE_OPEN_PROJECT:
        act_choose("alpha", "\nkey Shift+Command+O\nwait\n", "alpha/notes.txt", "\nkey Command+O\nwait");
        break;
    case SCENE_TREE_OPEN:
        act("key Command+1\nwait\nkey Shift+Command+E\nkey Home\nkey Right\nwait\nkey Down\nkey Down\nkey Down");
        act("key Return\nwait\npress 60 127\nrelease 60 127\nwait\nkey Shift+Command+E\nkey Home\nkey Left\nwait");
        act("key Command+N\nwait");
        break;
    case SCENE_QUICK_OPEN:
        act("key Command+1\nwait\nkey Command+P\nwait\ntext part_07\nwait\nkey Down\nkey Return\nwait");
        act("key Command+P\ntext notes:2\nwait\nkey Return\nwait\nkey Command+P\ntext :3\nkey Escape\nwait");
        break;
    case SCENE_SAVE_AS:
        act_open(sweep_path("alpha/notes.txt"));
        act("text first");
        act_choose("alpha/copy.txt", "\nkey Shift+Command+S\nwait\ntext second\nkey Command+S\nwait", nullptr, nullptr);
        break;
    case SCENE_CHANGE_ON_DISK:
        act_open(sweep_path("alpha/notes.txt"));
        // Without unsaved text the document follows its file.
        act_write_file(sweep_path("alpha/notes.txt"), "changed by another program\n");
        act("text kept \nwait");
        // With unsaved text it stays, and a save asks.
        act_write_file(sweep_path("alpha/notes.txt"), "changed again\n");
        act("key Command+S\nwait\nanswer Reload\nwait\ntext overwrites \nwait");
        act_write_file(sweep_path("alpha/notes.txt"), "changed a third time\n");
        act("key Command+S\nwait\nanswer Overwrite\nwait");
        break;
    case SCENE_CLOSE_TAB:
        act_open(sweep_path("alpha/notes.txt"));
        act("text saved at closing \nkey Command+W\nwait\nanswer Cancel\nwait\nkey Command+W\nwait\nanswer Save\nwait");
        act_open(sweep_path("alpha/long.txt"));
        act("text discarded\nkey Command+W\nwait\nanswer Discard\nwait");
        act_open(sweep_path("alpha/main.cpp"));
        act("key Command+Down\nkey Command+W\nwait");
        break;
    case SCENE_CLOSE_PROJECT:
        act_open(sweep_path("beta/readme.txt"));
        act_open(sweep_path("beta/script.py"));
        act("text # saved at closing\nkey Return\nwait");
        act_close_project(sweep.projects[1]);
        act("answer Cancel\nwait");
        act_close_project(sweep.projects[1]);
        act("answer Save\nwait");
        act_open(sweep_path("alpha/notes.txt"));
        act_close_project(sweep.projects[0]);
        act("wait");
        break;
    case SCENE_HUNKS:
        act_open(sweep_path("alpha/main.cpp"));
        act("key F7\nkey F7\nkey F7\nkey Shift+F7\nwait");
        // A line typed inside a hunk and one outside: the hunks follow, then they are computed again.
        act("key Command+Up\nkey Return\ntext // another line\nwait\nkey Command+Z\nkey Command+Z\nwait");
        // A file that the base lacks, and one that only the base has, from the Changes tree.
        act_open(sweep_path("alpha/src/view/added.cpp"));
        act("key F7\nkey Shift+Command+K\nwait\nkey End\nkey Up\nkey Up\nkey Return\nwait\nkey F7");
        act("key Shift+Command+E\nwait");
        break;
    case SCENE_BASE_PICKER:
        act_open(sweep_path("alpha/main.cpp"));
        act("key Shift+Command+B\nwait\ntext oth\nwait\nkey Return\nwait");
        act("key Shift+Command+B\nwait\ntext v1\nwait\nkey Tab\nkey Return\nwait\nkey F7");
        act("key Shift+Command+B\nwait\nkey Down\nkey Up\nkey Escape\nwait");
        break;
    case SCENE_KEY_LIST:
        act_open(sweep_path("alpha/main.cpp"));
        // Commands chosen from the list, a word copied in the editor area, and the clipboard of
        // the field: pasted, cut and pasted again. Soft wrap ends as it began.
        act("key F1\nwait\ntext soft wrap\nwait\nkey Return\nwait\nkey F1\nwait\ntext duplicate\nwait\nkey Return");
        act("key Command+Down\ntext wrap\nkey Shift+Option+Left\nkey Command+C\nkey Command+Z\nkey Command+Z\nwait");
        act("key F1\nwait\nkey Command+V\nwait\nkey Command+A\nkey Command+X\nkey Command+V\nkey Down\nkey Escape");
        act("key F1\nwait\ntext soft wrap\nwait\nkey Return\nwait");
        break;
    case SCENE_SIDE_PANEL:
        act("key Command+1\nwait\nkey Shift+Command+E\nkey Home\nkey Right\nkey Right\nkey Right\nwait");
        act("key Down\nkey Right\nwait\nkey End\nkey PageUp\nkey PageDown\nwait");
        act("move 100 300\nscroll 0 -400\nwait\nscroll 0 150\nwait\nresize 1000 300\nwait\nresize 1000 600\nwait");
        act("key Shift+Command+K\nwait\nkey Home\nkey Left\nwait\nkey Right\nkey End\nkey Left\nwait");
        act("scroll 0 -200\nwait\nkey Command+B\nwait\nkey Command+B\nwait\nkey Shift+Command+E\nkey Home\nkey Left");
        act("wait");
        break;
    case SCENE_SETTINGS:
        act_open(sweep_path("alpha/main.cpp"));
        write_user_file(settings_path, "theme = light\ntab_width = 3\nwrap_lines = true\n");
        act_report_settings();
        write_user_file(theme_path, "inherits = light\neditor_background = #102030\ntext = #F0F0F0\nfont_size = 17\n");
        write_user_file(settings_path, "theme = mine\n");
        act_report_settings();
        write_user_file(theme_path, "editor_background = #405060\nkeyword = bold #FF8000\nfont_size = 12\n");
        act_report_settings();
        act("key Command+,\nwait\nkey Command+W\nwait");
        break;
    case SCENE_SESSION_WRITE:
        act_open(sweep_path("alpha/long.txt"));
        act_open(sweep_path("beta/readme.txt"));
        act("key Command+1\nkey PageDown\nkey Shift+Down\nkey Shift+Command+K\nwait");
        act_pass_session_delay();
        act_open(sweep_path("alpha/notes.txt"));
        act("key Command+F\ntext line\nkey Escape\nkey Command+Down\nwait");
        act_pass_session_delay();
        break;
    case SCENE_QUIT:
        sweep.should_arm_end = true;
        act_open(sweep_path("alpha/long.txt"));
        act_open(sweep_path("alpha/notes.txt"));
        act("text saved at the end \nwait");
        act_quit_request();
        act("answer Cancel\nwait");
        act_quit_request();
        act("answer Save\nwait");
        break;
    }
}

// The session file is whole whenever a run ends: what the next start reads is a session, or
// there is none.
static void scene_end(uint32_t) {
    uint64_t used_size = git_arena.used_size;
    String text = {};
    test_file_read(session_path, &git_arena, &text);
    SessionContent content = {};
    uint32_t left_out_block_count = 0;
    bool is_whole = text.data == nullptr ||
                    (session_content_parse(text, &git_arena, &content, &left_out_block_count) == SessionParseResult::Ok &&
                     left_out_block_count == 0);
    if (!is_whole) fprintf(stderr, "%s: the session file is not a whole session\n", sweep.scene_name);
    CHECK(is_whole);
    arena_rewind(&git_arena, used_size);
}

// The main function of share `shard_index` of `shard_count`.
static inline int32_t sweep_scenes_run(uint32_t shard_index, uint32_t shard_count, const char *test_name) {
    sweep_tests_begin(shard_index, shard_count);
    sweep_fixture_create();
    sweep_add_new_file(sweep.projects[0], "copy.txt");
    String settings_directory = {};
    CHECK(user_directory_path(UserDirectory::Settings, &files.arena, &settings_directory) == FileResult::Ok);
    // The scenes write there, so it must be the directory of this test and nothing else.
    if (!string_starts_with(settings_directory, files.user_directory)) {
        fprintf(stderr, "the settings directory is not inside the test directory\n");
        return 1;
    }
    settings_path = path_join(settings_directory, string_literal("settings"), &files.arena);
    theme_path = path_join(settings_directory, string_literal("themes/mine.theme"), &files.arena);
    session_path = test_user_path(&files, "state/session");
    CHECK(mkdir(test_c_string(settings_directory), 0755) == 0 || errno == EEXIST);
    CHECK(mkdir(test_c_string(path_join(settings_directory, string_literal("themes"), &files.arena)), 0755) == 0 ||
          errno == EEXIST);
    for (uint32_t scene = 0; scene < SCENE_COUNT; scene += 1) sweep_scene(scene, SCENE_NAMES[scene]);
    sweep_tests_end();
    return test_finish(test_name);
}
