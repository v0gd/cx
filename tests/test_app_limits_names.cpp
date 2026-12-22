#include "test_app_limits_sweep.h"
#include "text/utf8.h"

// The limits of the application by name: each test reaches one limit that no other test reaches
// in the running application, with data where data can reach it and otherwise by refusing every
// allocation from the container the limit belongs to (memory_test_start, base/memory.h), and
// checks what the user is told and that the application goes on. The sweep
// (test_app_limits_sweep.h) refuses single allocations; here a whole arena or array is full for
// as long as the steps of a test take.

static void scene_start(uint32_t) {}
static void scene_act(uint32_t) {}
static void scene_end(uint32_t) {}

static const void *named_containers[SWEEP_CONTAINER_LIMIT];
static uint32_t named_container_count;
static const void **swept_containers;
static uint32_t swept_container_count;

// The containers of the limit that is tested next.
static void named_begin(const char *name) {
    sweep.scene_name = name;
    sweep.mode = SweepMode::Refuse;
    sweep.message_count = 0;
    sweep.has_new_message = false;
    sweep.failed_step_count = 0;
    sweep.asked_count = 0;
    sweep.is_start_swept = false;
    named_container_count = 0;
    sweep_restore_files(false);
}

static void named_add(const void *container) {
    ASSERT(named_container_count < SWEEP_CONTAINER_LIMIT);
    uint32_t place = named_container_count;
    while (place > 0 && (uint64_t)named_containers[place - 1] > (uint64_t)container) {
        named_containers[place] = named_containers[place - 1];
        place -= 1;
    }
    named_containers[place] = container;
    named_container_count += 1;
}

// From now on every allocation from the named containers fails, on every thread.
static void named_refuse() {
    sweep.plan = {};
    sweep.plan.own.refused_count = UINT64_MAX;
    sweep.plan.others.refused_count = UINT64_MAX;
    sweep.containers = named_containers;
    sweep.container_count = named_container_count;
    sweep_arm();
}

// Starts the application with every allocation from the named containers failing from its
// first one on.
static void named_start_refused(const String *paths, uint32_t path_count, bool is_next_start) {
    sweep.plan = {};
    sweep.plan.own.refused_count = UINT64_MAX;
    sweep.plan.others.refused_count = UINT64_MAX;
    sweep.containers = named_containers;
    sweep.container_count = named_container_count;
    sweep_start(paths, path_count, is_next_start, true);
}

// The containers have room again. `least_refusal_count`: the test is void when the steps did not
// come to the limit that often.
static void named_allow(uint64_t least_refusal_count) {
    sweep_disarm();
    sweep.containers = swept_containers;
    sweep.container_count = swept_container_count;
    uint64_t refusal_count = sweep.own.refusal_count + sweep.others.refusal_count;
    printf("%-34s %7llu allocations refused", sweep.scene_name, refusal_count);
    const char *separator = "; said: ";
    for (uint32_t index = 0; index < sweep.message_count; index += 1) {
        printf("%s%.*s", separator, (int)sweep.messages[index].text_size, (const char *)sweep.messages[index].text);
        separator = " | ";
    }
    printf("\n");
    if (getenv("CX_LIMITS_TRACE") != nullptr) {
        const void *callers[MEMORY_TEST_REFUSAL_CALLER_LIMIT];
        uint32_t caller_count = memory_test_read_first_refusal(callers, MEMORY_TEST_REFUSAL_CALLER_LIMIT);
        for (uint32_t index = 0; index < caller_count; index += 1) {
            Dl_info info = {};
            if (dladdr(callers[index], &info) != 0 && info.dli_sname != nullptr) printf("    %s\n", info.dli_sname);
        }
    }
    if (refusal_count < least_refusal_count) fprintf(stderr, "%s: the limit was not reached\n", sweep.scene_name);
    CHECK(refusal_count >= least_refusal_count);
}

// Whether a step said something that holds `part`, in the status line or where the sweep looks too.
static bool named_said(const char *part) {
    String wanted = string_from_c_string(part);
    for (uint32_t index = 0; index < sweep.message_count; index += 1) {
        String text = {sweep.messages[index].text, sweep.messages[index].text_size};
        for (uint64_t offset = 0; offset + wanted.size <= text.size; offset += 1) {
            if (memcmp(text.data + offset, wanted.data, wanted.size) == 0) return true;
        }
    }
    fprintf(stderr, "%s: nothing said \"%s\"\n", sweep.scene_name, part);
    return false;
}

// The application after a limit was reached: nothing is stuck, everything can be closed, a typed
// character arrives in a file with a save; then it ends.
static void named_end() {
    sweep_check_files();
    sweep_check_application();
    sweep_reset();
    sweep_probe();
    app_destroy(&app);
    test_platform_destroy();
    sweep_check_files();
}

static void pass_session_delay() {
    sweep_begin_step();
    app.headless_time_nanoseconds += SESSION_WRITE_DELAY_NANOSECONDS;
    app_run_frame(&app, nullptr, 0);
    app_run_until_idle(&app);
    sweep_end_step();
}

// APP_FRAME_ARENA_SIZE: what a frame needs for a moment. No data fills 64 MB in one frame, so
// the arena is full by refusal: what needs it says so or shows less, and the frame is drawn.
static void test_frame_arena() {
    named_begin("APP_FRAME_ARENA_SIZE");
    named_add(&app.frame_arena);
    sweep_start(sweep.projects, 2, false, false);
    named_refuse();
    CHECK(!act_open(sweep_path("alpha/main.cpp")));
    act("key Command+P\ntext part\nwait\nkey Return\nkey Escape\nwait\nkey Shift+Command+E\nkey Home\nkey Right\nwait");
    act("key Command+N\ntext typed\nkey Command+F\ntext yp\nkey Escape\nkey Command+W\nwait\nanswer Discard\nwait");
    named_allow(8);
    CHECK(named_said("cannot open ") && named_said("not enough memory is set aside for it"));
    CHECK(app.draw_list.instances.count > 0);
    CHECK(act_open(sweep_path("alpha/main.cpp")) && active_file_is("main.cpp"));
    named_end();
}

// JOB_ARENA_SIZE: the arena of every job. A file of DOCUMENT_FILE_SIZE_LIMIT does not fill it (its
// bytes are mapped), so it is full by refusal: nothing that a job does for the user happens, each
// says so, and the main loop comes to rest.
static void test_job_arenas() {
    named_begin("JOB_ARENA_SIZE");
    for (Job &job : app.jobs.items) named_add(&job.arena);
    sweep_start(sweep.projects, 2, false, false);
    named_refuse();
    act_open(sweep_path("alpha/main.cpp"));
    act("key Command+P\ntext part\nwait\nkey Escape\nkey Shift+Command+B\nwait\nkey Escape\nwait");
    pass_session_delay();
    named_allow(3);
    CHECK(named_said("cannot open main.cpp") &&
          named_said("cannot search the files: not enough memory is set aside for it"));
    CHECK(named_said("the session was not written: not enough memory is set aside for it"));
    CHECK(act_open(sweep_path("alpha/main.cpp")) && active_file_is("main.cpp"));
    named_end();
}

// HUNK_DETAILS_ARENA_SIZE: the ranges that differ inside the lines of the hunks a tab shows.
// HUNK_DETAIL_LIMIT details of HUNK_DETAIL_RANGE_LIMIT ranges stay far below 64 MB, so it is full
// by refusal: the hunks are drawn without ranges inside their lines, and nothing else changes.
static void test_hunk_details_arena() {
    named_begin("HUNK_DETAILS_ARENA_SIZE");
    for (Tab &tab : app.tabs) {
        named_add(&tab.hunk_details.arena);
        named_add(&tab.hunk_details.details);
    }
    sweep_start(sweep.projects, 2, false, false);
    named_refuse();
    CHECK(act_open(sweep_path("alpha/main.cpp")));
    act("key F7\nkey F7\nwait\nkey Command+Up\ntext x\nwait\nkey Command+Z\nwait");
    named_allow(1);
    uint32_t tab_index = app_active_tab(&app);
    CHECK(tab_index != INVALID_INDEX && app.tabs[tab_index].diff.has_hunks && app.tabs[tab_index].diff.hunks.count == 3);
    CHECK(app.tabs[tab_index].hunk_details.details.count == 0 && status_has_item("+1"));
    // With room again the next frame has the ranges.
    act("key F7\nwait");
    CHECK(app.tabs[tab_index].hunk_details.details.count > 0);
    named_end();
}

// PROJECT_GIT_BASE_ARENA_SIZE: the files of a base. A base of GIT_TREE_FILE_LIMIT files with the
// longest paths stays below 1 GB, so it is full by refusal: no diff, and the status line says why.
static void test_base_arenas() {
    named_begin("PROJECT_GIT_BASE_ARENA_SIZE");
    for (ProjectGitBase &base : app.git_tables.bases) named_add(&base.arena);
    named_start_refused(sweep.projects, 2, false);
    act_open(sweep_path("alpha/main.cpp"));
    act("key F7\nwait");
    named_allow(1);
    CHECK(named_said("no diff"));
    uint32_t tab_index = app_active_tab(&app);
    CHECK(tab_index != INVALID_INDEX && !app.tabs[tab_index].diff.has_hunks);
    named_end();
}

// PROJECT_GIT_PICKER_ARENA_SIZE: the refs the base picker lists. GIT_REF_LIMIT refs with names of
// PROJECT_GIT_REF_NAME_SIZE_LIMIT bytes stay below 256 MB, so it is full by refusal: the picker
// says in its bottom row that it has no refs or not all, and HEAD can still be chosen.
static void test_base_picker_arena() {
    named_begin("PROJECT_GIT_PICKER_ARENA_SIZE");
    named_add(&app.git_tables.base_picker.arena);
    sweep_start(sweep.projects, 2, false, false);
    CHECK(act_open(sweep_path("alpha/main.cpp")));
    named_refuse();
    act("key Shift+Command+B\nwait\ntext oth\nwait\nkey Return\nwait\nkey Escape\nwait");
    named_allow(1);
    CHECK(named_said("refs"));
    CHECK(app.projects[app.active_project_index].git.base_choice.kind == ProjectGitBaseKind::Head);
    // With room again the branch is listed and chosen.
    act("key Shift+Command+B\nwait\ntext oth\nwait\nkey Return\nwait");
    CHECK(app.projects[app.active_project_index].git.base_choice.kind != ProjectGitBaseKind::Head);
    named_end();
}

// QUICK_OPEN_ARENA_SIZE holds exactly the rows of QUICK_OPEN_MATCH_LIMIT matches, which are
// allocated when the application starts, and a text of CLIPBOARD_SIZE_LIMIT that is pasted into
// the field: nothing fills it, so it is full by refusal while text is pasted, and the paste says
// that it cannot be done.
static void test_quick_open_arena() {
    named_begin("QUICK_OPEN_ARENA_SIZE");
    named_add(&app.quick_open.arena);
    sweep_start(sweep.projects, 2, false, false);
    CHECK(act_open(sweep_path("alpha/notes.txt")));
    act("key Command+A\nkey Command+C\nkey Command+1\nwait\nkey Command+P\nwait");
    named_refuse();
    act("key Command+V\nwait\ntext part_07\nwait\nkey Return\nwait");
    named_allow(1);
    CHECK(named_said("the clipboard"));
    CHECK(active_file_is("part_07.cpp"));
    named_end();
}

// SESSION_TEXT_ARENA_SIZE, SESSION_SCRATCH_SIZE, SESSION_RESTORE_ARENA_SIZE and
// SESSION_RECOVERY_ARENA_SIZE: a session file is at most SESSION_FILE_SIZE_LIMIT bytes
// (test_app_session_limits.cpp), which they are sized for, so they are full by refusal, at the
// start that restores a session and while the session is written: nothing is restored and the
// status line says so, the session file of the last run is not replaced by an empty one, and
// what the user opens afterwards is written.
static void test_session_arenas() {
    named_begin("SESSION_*_ARENA_SIZE");
    named_add(&app.session.text_arena);
    named_add(&app.session.scratch);
    named_add(&app.session.restore_arena);
    named_add(&app.session.recovery_arena);
    sweep_start(sweep.projects, 2, false, false);
    CHECK(act_open(sweep_path("alpha/long.txt")));
    act("key PageDown\nwait");
    pass_session_delay();
    app_destroy(&app);
    test_platform_destroy();
    String session_path = test_user_path(&files, "state/session");
    String written = test_file_bytes(&files, session_path);
    CHECK(written.data != nullptr && written.size > 0);

    named_start_refused(nullptr, 0, true);
    pass_session_delay();
    bool is_restored = app.project_count == 2;
    String kept = test_file_bytes(&files, session_path);
    printf("%-34s the start with a session: %s, the session file %s\n", sweep.scene_name,
           is_restored ? "restored" : "not restored", string_equals(kept, written) ? "is kept" : "is another one");
    CHECK(is_restored || string_equals(kept, written));
    for (uint32_t index = 0; index < 2 && !is_restored; index += 1) CHECK(app_open_path(&app, sweep.projects[index]));
    act("wait");
    CHECK(act_open(sweep_path("alpha/main.cpp")));
    act("key PageDown\nkey Shift+Down\nwait");
    pass_session_delay();
    named_allow(1);
    CHECK(is_restored || named_said("session"));
    String rewritten = test_file_bytes(&files, session_path);
    CHECK(rewritten.size > 0 && !string_equals(rewritten, written));
    named_end();
}

// GIT_SCRATCH_SIZE: what a call into the git reader needs for a moment, 4 GB of address space per
// repository. Objects above GIT_OBJECT_SIZE_LIMIT are refused before they are read into it, so it
// is full by refusal, from the start of the application on: no repository is read, the status
// line says that there is no diff, and files are opened and saved as without a repository.
static void test_git_scratch() {
    named_begin("GIT_SCRATCH_SIZE");
    for (ProjectGitRepository &repository : app.git_tables.repositories) {
        for (GitRepository &value : repository.values) named_add(&value.scratch);
    }
    named_start_refused(sweep.projects, 2, false);
    CHECK(act_open(sweep_path("alpha/main.cpp")));
    act("key F7\nkey Shift+Command+K\nwait\nkey Shift+Command+B\nwait\nkey Escape\nkey Shift+Command+E\nwait");
    named_allow(1);
    CHECK(named_said("no diff") || named_said("could not be"));
    CHECK(active_file_is("main.cpp"));
    named_end();
}

// UI_ITEM_LIMIT: the controls of one frame. A window of the largest size has a few thousand, so
// the table is full by refusal: a control that is not in the table does not react, the frame is
// drawn, and with room again every control reacts.
static void test_ui_items() {
    named_begin("UI_ITEM_LIMIT");
    named_add(&app.ui.items);
    named_add(&app.ui.previous_items);
    sweep_start(sweep.projects, 2, false, false);
    CHECK(act_open(sweep_path("alpha/main.cpp")) && act_open(sweep_path("alpha/notes.txt")));
    float x = 0.0f;
    float y = 0.0f;
    CHECK(item_center(ui_id(string_literal("tab"), app.projects[app.active_project_index].tab_indices[0]), &x, &y));
    char script[128];
    snprintf(script, sizeof(script), "press %d %d\nrelease %d %d\nwait", (int32_t)x, (int32_t)y, (int32_t)x, (int32_t)y);
    named_refuse();
    act("key Command+P\nwait\nkey Escape\nwait");
    act(script);
    named_allow(8);
    CHECK(active_file_is("notes.txt") && app.ui.items.count == 0 && app.draw_list.instances.count > 0);
    // A press finds the control that the frame before it drew: one with room is drawn first.
    act("key Command+P\nwait\nkey Escape\nwait");
    act(script);
    CHECK(active_file_is("main.cpp"));
    named_end();
}

// DRAW_INSTANCE_LIMIT with data: the largest window a display has, 7680 x 4320 pixels, full of
// the smallest glyphs, every one of them selected. The editor area stops in front of its reserve
// (EDITOR_AREA_INSTANCE_RESERVE), so the strips and the status line are drawn whatever it shows.
static void test_draw_list_full_window(String dense_path) {
    named_begin("DRAW_INSTANCE_LIMIT with data");
    sweep_start(sweep.projects, 2, false, false);
    CHECK(app_open_path(&app, dense_path) && run("wait\nkey Command+B\nresize 7680 4320\nwait"));
    while (app_font_size(&app) > FONT_SIZE_MINIMUM) app_change_font_size(&app, -1);
    CHECK(run("wait\nkey Command+A\nwait"));
    uint64_t instance_count = app.draw_list.instances.count;
    float cell_height = app.ui.metrics.cell_height;
    float lowest_glyph_y = 0.0f;
    uint64_t glyph_count = 0;
    for (uint64_t index = 0; index < instance_count; index += 1) {
        const DrawInstance *instance = &app.draw_list.instances.items[index];
        if (instance->kind == DrawKind::Rectangle || instance->x < 3840.0f) continue;
        glyph_count += 1;
        if (instance->y < 4320.0f - 2.0f * cell_height) lowest_glyph_y = maximum(lowest_glyph_y, instance->y);
    }
    uint32_t left_out_row_count = (uint32_t)((4320.0f - cell_height - lowest_glyph_y) / cell_height) - 1;
    printf("%-34s %7llu instances and %llu batches of %u and %u in a window of 7680 x 4320 pixels at %.0f points: the last "
           "%u rows of the text are not drawn\n",
           sweep.scene_name, instance_count, app.draw_list.batches.count, DRAW_INSTANCE_LIMIT, DRAW_BATCH_LIMIT,
           (double)app_font_size(&app), left_out_row_count);
    // The area leaves out whole rows and stays in front of its reserve; the list is not cut.
    CHECK(instance_count + 2 * EDITOR_AREA_INSTANCE_RESERVE > DRAW_INSTANCE_LIMIT &&
          instance_count + EDITOR_AREA_INSTANCE_RESERVE <= DRAW_INSTANCE_LIMIT);
    CHECK(left_out_row_count > 0 && !app.draw_list.is_truncated && glyph_count > 400000);
    if (!string_equals(frame_directory, files.directory)) save_frame("draw list full");
    CHECK(status_has_item("UTF-8") && status_has_item("Plain Text"));
    CHECK(run("resize 1000 600\nkey Command+B\nkey Command+0\nwait\nkey Command+W\nwait"));
    named_end();
}

// APP_SETTINGS_ARENA_SIZE: the settings and the theme as they were read. Their files are at most
// SETTINGS_FILE_SIZE_LIMIT and THEME_FILE_SIZE_LIMIT, a quarter of it each, so it is full by
// refusal while a changed settings file is read: its strings are not taken, the status line names
// the line, and the next change of the file is read.
static void test_settings_arena(String settings_path) {
    named_begin("APP_SETTINGS_ARENA_SIZE");
    named_add(&app.settings_arena);
    sweep_start(sweep.projects, 2, false, false);
    CHECK(app.settings.tab_width != 3);
    CHECK(test_file_write(settings_path, string_literal("theme = light\nfont_family = Menlo\ntab_width = 3\n")));
    named_refuse();
    app_report_change(settings_path);
    sweep_begin_step();
    app_run_platform_frame(0.0);
    app_run_until_idle(&app);
    sweep_end_step();
    named_allow(1);
    // What fits is used, and the status line names the lines that did not. The reason of the first
    // is built in the same arena (key_value_problems_add) and is empty: with CX_LIMITS_KNOWN=1 that fails.
    CHECK(named_said("settings: lines 1, 2 cannot be used; line 1:"));
    if (getenv("CX_LIMITS_KNOWN") != nullptr) CHECK(named_said("value too long for"));
    CHECK(app.settings.tab_width == 3 && app.settings.font_family.size == 0);
    CHECK(test_file_write(settings_path, string_literal("tab_width = 5\n")));
    app_report_change(settings_path);
    app_run_platform_frame(0.0);
    CHECK(run("wait") && app.settings.tab_width == 5);
    unlink(test_c_string(settings_path));
    named_end();
}

// STATUS_MESSAGE_PATH_SIZE_LIMIT, QUESTION_TEXT_SIZE_LIMIT, QUESTION_TEXT_ROW_LIMIT and the labels
// of tabs: a file with the longest name a volume takes, 255 bytes of code points of 3 bytes, in a
// directory with such a name. A message names the end of the path behind "\xE2\x80\xA6" and keeps
// its reason, the question that closing asks is cut where a code point ends, and all of it is drawn.
static void test_long_names(String long_path) {
    named_begin("STATUS_MESSAGE_PATH_SIZE_LIMIT");
    named_add(&app.frame_arena);
    sweep_start(sweep.projects, 2, false, false);
    named_refuse();
    CHECK(!act_open(long_path));
    named_allow(1);
    String message = status_line_message(&app);
    CHECK(string_starts_with(message, string_literal("cannot open \xE2\x80\xA6")));
    CHECK(string_ends_with(message, string_literal(": not enough memory is set aside for it")));
    CHECK(utf8_is_valid(message) && message.size < STATUS_MESSAGE_PATH_SIZE_LIMIT + 64 && long_path.size > 500);

    CHECK(app_open_path(&app, long_path) && run("wait\ntext x\nwait\nkey Command+W\nwait"));
    CHECK(app.question.is_open && app.question.text_size <= QUESTION_TEXT_SIZE_LIMIT);
    String text = {app.question.text, app.question.text_size};
    printf("%-34s a path of %llu bytes: the message has %llu, the question that closing asks %u\n", sweep.scene_name,
           long_path.size, message.size, app.question.text_size);
    CHECK(utf8_is_valid(text) && app.draw_list.instances.count > 0 && !app.draw_list.is_truncated);
    if (!string_equals(frame_directory, files.directory)) save_frame("long names");
    CHECK(run("answer Discard\nwait") && !app.question.is_open);
    named_end();
}

// STATUS_MESSAGE_SIZE_LIMIT: no message of the application is that long, since a path in a
// message is cut to STATUS_MESSAGE_PATH_SIZE_LIMIT bytes; a part that builds a longer one gets it
// cut at a code point, and it is drawn.
static void test_status_message() {
    named_begin("STATUS_MESSAGE_SIZE_LIMIT");
    sweep_start(sweep.projects, 2, false, false);
    StringBuilder message = status_line_begin_message(&app, MessageKind::Warning);
    string_builder_append(&message, string_literal("a"));
    // 3 bytes each: the limit falls inside a code point.
    for (uint32_t index = 0; index < 600; index += 1) string_builder_append(&message, string_literal("\xE2\x82\xAC"));
    status_line_end_message(&app, &message);
    String shown = status_line_message(&app);
    CHECK(shown.size <= STATUS_MESSAGE_SIZE_LIMIT && shown.size > STATUS_MESSAGE_SIZE_LIMIT - 4);
    CHECK(utf8_is_valid(shown) && shown.size % 3 == 1);
    CHECK(run("wait") && app.draw_list.instances.count > 0);
    printf("%-34s a message of 1801 bytes is cut to %llu, at a code point\n", sweep.scene_name, shown.size);
    status_line_set_message(&app, MessageKind::Information, {});
    named_end();
}

// APP_WAITING_EVENT_LIMIT and APP_WAITING_TEXT_SIZE_LIMIT: presses on tabs that one frame cannot
// all handle make everything behind them wait, typed text included. The application takes
// events until the waiting ones are at the limit, then none (app_event_capacity), and what it
// took arrives whole and in order: no typed character is lost.
static void test_waiting_events() {
    named_begin("APP_WAITING_EVENT_LIMIT");
    sweep_start(sweep.projects, 2, false, false);
    CHECK(app_open_path(&app, sweep_path("alpha/notes.txt")) && app_open_path(&app, sweep_path("alpha/probe.txt")));
    CHECK(run("wait\nkey Command+N\nwait"));
    const Project *project = &app.projects[app.active_project_index];
    uint32_t typed_tab = project->tab_indices[project->active_tab_position];
    float x = 0.0f;
    float y = 0.0f;
    CHECK(item_center(ui_id(string_literal("tab"), typed_tab), &x, &y));
    static PlatformEvent events[256];
    static uint8_t digits[16384];
    uint64_t typed_count = 0;
    uint32_t waiting_count_maximum = 0;
    uint32_t frame_count = 0;
    uint32_t capacity_minimum = UINT32_MAX;
    uint32_t full_frame_count = 0;
    // Each batch: presses and releases on the tab that is typed into, with one character between
    // every two pairs.
    for (; frame_count < 4000; frame_count += 1) {
        uint32_t capacity = app_event_capacity(&app);
        capacity_minimum = minimum(capacity_minimum, capacity);
        if (capacity <= 3) full_frame_count += 1;
        if (full_frame_count == 16) break;
        uint32_t event_count = 0;
        while (event_count + 3 <= capacity) {
            PlatformEvent press = {};
            press.kind = PlatformEventKind::PointerPress;
            press.x = x;
            press.y = y;
            press.press_count = 1;
            events[event_count] = press;
            press.kind = PlatformEventKind::PointerRelease;
            events[event_count + 1] = press;
            PlatformEvent text = {};
            text.kind = PlatformEventKind::TextInput;
            digits[typed_count] = (uint8_t)('0' + typed_count % 10);
            text.text = {&digits[typed_count], 1};
            typed_count += 1;
            events[event_count + 2] = text;
            event_count += 3;
        }
        sweep.step_start_nanoseconds.store(time_now_nanoseconds());
        app_run_frame(&app, events, event_count);
        sweep.step_start_nanoseconds.store(0);
        waiting_count_maximum = maximum(waiting_count_maximum, (uint32_t)app.waiting_events.count);
    }
    printf("%-34s after %u frames the application takes %u events: %u wait, %llu characters were typed\n", sweep.scene_name,
           frame_count, capacity_minimum, waiting_count_maximum, typed_count);
    // A frame handles one press and release, so the room of the frame after it is what that left.
    CHECK(full_frame_count == 16 && capacity_minimum == 3 && waiting_count_maximum == APP_WAITING_EVENT_LIMIT - 3);
    CHECK(run("wait") && app.waiting_events.count == 0 && app.waiting_text.used_size == 0);
    uint64_t used_size = git_arena.used_size;
    String bytes = document_bytes(&app.documents[app.tabs[typed_tab].document_index].document, &git_arena);
    CHECK(bytes.size == typed_count && memcmp(bytes.data, digits, typed_count) == 0);
    arena_rewind(&git_arena, used_size);

    // Text: two events of 3 MB behind a pair that waits leave less than
    // PLATFORM_EVENT_TEXT_SIZE_LIMIT of the room for waiting text.
    sweep.scene_name = "APP_WAITING_TEXT_SIZE_LIMIT";
    CHECK(run("key Command+A\nkey Backspace\nwait"));
    uint64_t large_size = 3ull << 20;
    uint8_t *large = arena_allocate(&git_arena, large_size, 1);
    ASSERT(large != nullptr);
    for (uint64_t index = 0; index < large_size; index += 1)
        large[index] = (uint8_t)(index % 64 == 63 ? '\n' : 'a' + index % 26);
    uint32_t event_count = 0;
    for (uint32_t pair = 0; pair < 100; pair += 1) {
        PlatformEvent press = {};
        press.kind = PlatformEventKind::PointerPress;
        press.x = x;
        press.y = y;
        press.press_count = 1;
        events[event_count] = press;
        press.kind = PlatformEventKind::PointerRelease;
        events[event_count + 1] = press;
        event_count += 2;
        if (pair != 40 && pair != 70) continue;
        PlatformEvent text = {};
        text.kind = PlatformEventKind::TextInput;
        text.text = {large, large_size};
        events[event_count] = text;
        event_count += 1;
    }
    CHECK(event_count <= app_event_capacity(&app));
    app_run_frame(&app, events, event_count);
    printf("%-34s %llu bytes of text wait: the application takes %u events\n", sweep.scene_name, app.waiting_text.used_size,
           app_event_capacity(&app));
    CHECK(app.waiting_text.used_size == 2 * large_size && app_event_capacity(&app) == 0);
    CHECK(run("wait") && app.waiting_events.count == 0 && app.waiting_text.used_size == 0);
    CHECK(app.documents[app.tabs[typed_tab].document_index].document.size == 2 * large_size);
    arena_rewind(&git_arena, used_size);
    named_end();
}

// APP_DEFERRED_COMMAND_LIMIT: commands that controls ask for while a frame is drawn. A control
// asks once per frame, and a frame has fewer controls with a command than the limit, so no frame
// defers more: all of them are pressed in one frame, and each command is executed.
static void test_deferred_commands() {
    named_begin("APP_DEFERRED_COMMAND_LIMIT");
    sweep_start(sweep.projects, 2, false, false);
    CHECK(app_open_path(&app, sweep_path("alpha/main.cpp")) && run("wait"));
    uint32_t command_item_count = 0;
    for (uint32_t index = 0; index < app.status_line.item_count; index += 1) {
        command_item_count += app.status_line.items[index].command != Command::None ? 1 : 0;
    }
    // Beside the items of the status line: "+" of the title strip and the button of an empty Changes tree.
    printf("%-34s %u items of the status line with a command, 2 other controls, the limit is %u\n", sweep.scene_name,
           command_item_count, APP_DEFERRED_COMMAND_LIMIT);
    CHECK(command_item_count >= 1 && command_item_count + 2 <= APP_DEFERRED_COMMAND_LIMIT);
    static PlatformEvent events[2 * STATUS_ITEM_LIMIT];
    uint32_t event_count = 0;
    for (uint64_t index = 0; index < app.ui.items.count; index += 1) {
        const UiItem *item = &app.ui.items.items[index];
        bool is_status_item = false;
        for (uint32_t status_index = 0; status_index < STATUS_ITEM_LIMIT; status_index += 1) {
            is_status_item = is_status_item || item->id == ui_id(string_literal("status item"), status_index);
        }
        if (!is_status_item || event_count + 2 > 2 * STATUS_ITEM_LIMIT) continue;
        PlatformEvent press = {};
        press.kind = PlatformEventKind::PointerPress;
        press.x = item->rectangle.x + item->rectangle.width / 2.0f;
        press.y = item->rectangle.y + item->rectangle.height / 2.0f;
        press.press_count = 1;
        events[event_count] = press;
        press.kind = PlatformEventKind::PointerRelease;
        events[event_count + 1] = press;
        event_count += 2;
    }
    CHECK(event_count >= 2);
    app_run_frame(&app, events, event_count);
    CHECK(app.deferred_command_count <= APP_DEFERRED_COMMAND_LIMIT);
    CHECK(run("wait") && app.deferred_command_count == 0);
    named_end();
}

// JOB_LIMIT with one job left: a document without unsaved text whose file changed needs a job to
// look at the file and then one to load it. With every other job taken the main loop must come
// to rest all the same, and with jobs again the document follows its file.
static void test_one_free_job() {
    named_begin("JOB_LIMIT, one job free");
    sweep_start(sweep.projects, 2, false, false);
    CHECK(app_open_path(&app, sweep_path("alpha/notes.txt")) && run("wait"));
    static uint32_t taken_jobs[JOB_LIMIT];
    uint32_t taken_job_count = 0;
    for (uint32_t job_index = job_allocate(&app, 0); job_index != INVALID_INDEX; job_index = job_allocate(&app, 0)) {
        taken_jobs[taken_job_count] = job_index;
        taken_job_count += 1;
    }
    CHECK(taken_job_count > 1);
    taken_job_count -= 1;
    job_discard(&app, taken_jobs[taken_job_count]);
    for (uint32_t index = 0; index < sweep.file_count; index += 1) {
        if (string_equals(sweep.files[index].path, sweep_path("alpha/notes.txt")))
            sweep.files[index].is_written_by_scene = true;
    }
    CHECK(test_file_write(sweep_path("alpha/notes.txt"), string_literal("changed by another program\n")));
    app_report_change(sweep_path("alpha/notes.txt"));
    app_run_platform_frame(0.0);
    // Frames until nothing is left to do, counted: a main loop that goes round is no rest.
    uint32_t frame_count = 0;
    for (; frame_count < 10000; frame_count += 1) {
        bool has_job = app.jobs.started_count != 0;
        if (!has_job && app_wait_timeout_seconds(&app) != 0.0) break;
        if (has_job) usleep(200);
        app_run_frame(&app, nullptr, 0);
    }
    printf("%-34s the main loop rests after %u frames with %u of %u jobs taken\n", sweep.scene_name, frame_count,
           taken_job_count, JOB_LIMIT);
    CHECK(frame_count < 2000);
    for (uint32_t index = 0; index < taken_job_count; index += 1) job_discard(&app, taken_jobs[index]);
    app_documents_check_files(&app);
    CHECK(run("wait"));
    uint64_t used_size = git_arena.used_size;
    uint32_t document_index = app_document_find(&app, sweep_path("alpha/notes.txt"));
    CHECK(document_index != INVALID_INDEX);
    if (document_index != INVALID_INDEX) {
        String bytes = document_bytes(&app.documents[document_index].document, &git_arena);
        CHECK(string_equals(bytes, string_literal("changed by another program\n")));
    }
    arena_rewind(&git_arena, used_size);
    named_end();
}

int main() {
    sweep_tests_begin(0, 1);
    sweep_fixture_create();
    swept_containers = sweep.containers;
    swept_container_count = sweep.container_count;
    // Outside the projects: 600 lines of 2400 characters without a space.
    String extra = sweep_path("extra");
    CHECK(mkdir(test_c_string(extra), 0755) == 0);
    String dense_path = path_in(extra, "dense.txt");
    uint64_t dense_size = 600ull * 2401;
    uint8_t *dense = arena_allocate(&git_arena, dense_size, 1);
    ASSERT(dense != nullptr);
    for (uint64_t index = 0; index < dense_size; index += 1) {
        dense[index] = (uint8_t)(index % 2401 == 2400 ? '\n' : '!' + (index * 7 + index / 2401) % 94);
    }
    CHECK(test_file_write(dense_path, {dense, dense_size}));
    // 84 and 85 code points of 3 bytes: names of 255 bytes.
    static char long_name[600];
    uint32_t long_name_size = 0;
    for (uint32_t index = 0; index < 85; index += 1) {
        memcpy(long_name + long_name_size, index % 2 == 0 ? "\xE2\x82\xAC" : "\xE2\x99\xA5", 3);
        long_name_size += 3;
    }
    long_name[long_name_size] = 0;
    String long_directory = path_in(extra, long_name);
    CHECK(mkdir(test_c_string(long_directory), 0755) == 0);
    memcpy(long_name + 252, ".md", 4);
    String long_path = path_in(long_directory, long_name);
    CHECK(test_file_write(long_path, string_literal("long\n")));
    String settings_directory = {};
    CHECK(user_directory_path(UserDirectory::Settings, &files.arena, &settings_directory) == FileResult::Ok);
    // The test writes there, so it must be the directory of this test and nothing else.
    if (!string_starts_with(settings_directory, files.user_directory)) {
        fprintf(stderr, "the settings directory is not inside the test directory\n");
        return 1;
    }
    CHECK(mkdir(test_c_string(settings_directory), 0755) == 0 || errno == EEXIST);
    String settings_path = path_join(settings_directory, string_literal("settings"), &files.arena);

    test_frame_arena();
    test_job_arenas();
    test_hunk_details_arena();
    test_base_arenas();
    test_base_picker_arena();
    test_quick_open_arena();
    test_session_arenas();
    test_git_scratch();
    test_ui_items();
    test_draw_list_full_window(dense_path);
    test_settings_arena(settings_path);
    test_long_names(long_path);
    test_status_message();
    test_waiting_events();
    test_deferred_commands();
    test_one_free_job();

    sweep_tests_end();
    return test_finish("app_limits_names");
}
