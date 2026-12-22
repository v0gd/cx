#include <fcntl.h>
#include <libproc.h>
#include <sys/resource.h>
#include <time.h>

#include "platform/platform_test.h"
#include "test_app_project_git_fixture.h"

// The application while the system has not answered its watches yet: what changes on disk before
// the answer is shown once the answer is there, without any other event, and nothing waits for it.
// The delay of the tests stands for the busy system.

// A delay that does not end by itself: the test ends it.
constexpr uint64_t DELAY_HELD = 3600ull * 1000000000ull;
// For what only the system can make happen. A wait ends the moment its condition holds.
constexpr uint64_t DEADLINE_NANOSECONDS = 120ull * 1000000000ull;

static String settings_path;

// Takes the events of the platform for `milliseconds` and lets the application work on them: no
// event is made up, so what the application shows afterwards it learned from its watches.
static void run_for(uint64_t milliseconds) {
    pump_events(milliseconds);
}

// Every test runs twice. With `is_system_asked` the starts of the watches are held, the change is
// made on disk, and the delay ends: the system is asked and answers late. The system may tell a new
// watch of a change made just before it was asked, so that time passes first. Without it the
// watches are silent and each reports what a late answer makes it report, which shows what the
// application does with exactly that report and with nothing else.
static void starts_begin(bool is_system_asked) {
    app_watches_with_system = is_system_asked;
    platform_test_silence_watches(!is_system_asked);
    platform_test_set_watch_start_delay(is_system_asked ? DELAY_HELD : 0);
}

static void starts_release(bool is_system_asked) {
    run_for(is_system_asked ? 500 : 50);
    if (is_system_asked) {
        platform_test_set_watch_start_delay(0);
        return;
    }
    for (uint32_t watch_id = 0; watch_id < PLATFORM_WATCH_LIMIT; watch_id += 1)
        platform_test_add_watch_change(watch_id, {}, true);
}

// Ends the application, which has not asked the system when its watches were silent. The starts it leaves behind are answered before the next test counts on
// an idle platform, and before end_test counts file descriptors.
static void app_end_and_settle(bool is_system_asked) {
    CHECK(is_system_asked || platform_test_asked_watch_start_count() == 0);
    app_end();
    platform_test_set_watch_start_delay(0);
    platform_test_silence_watches(false);
    uint64_t start = time_now_nanoseconds();
    while (platform_test_unfinished_watch_start_count() > 0 && time_now_nanoseconds() - start < DEADLINE_NANOSECONDS)
        usleep(1000);
    CHECK(platform_test_unfinished_watch_start_count() == 0);
}

static void test_settings_edited_during_start(bool is_system_asked) {
    String path = path_in(files.directory, "plain.txt");
    CHECK(test_file_write(path, string_literal("text\n")));
    CHECK(file_write_all(settings_path, string_literal("tab_width = 3\n")) == FileResult::Ok);
    starts_begin(is_system_asked);
    app_begin(800, 480, 1.0f, &path, 1);
    CHECK(app.settings_watch_id != INVALID_INDEX && platform_test_is_watch_late(app.settings_watch_id) == is_system_asked);
    CHECK(app.settings.tab_width == 3 && app.theme.is_dark);

    CHECK(file_write_all(settings_path, string_literal("tab_width = 7\ntheme = light\n")) == FileResult::Ok);
    starts_release(is_system_asked);
    CHECK(app.settings.tab_width == 3 && app.theme.is_dark);
    uint64_t start = time_now_nanoseconds();
    while (app.settings.tab_width != 7 && time_now_nanoseconds() - start < DEADLINE_NANOSECONDS) run_for(5);
    CHECK(app.settings.tab_width == 7 && !app.theme.is_dark);
    CHECK(file_write_all(settings_path, string_literal("")) == FileResult::Ok);
    app_end_and_settle(is_system_asked);
}

static bool project_lists(uint32_t project_index, const char *relative_path) {
    return project_file_index_find(project_files_index(&app, project_index), string_from_c_string(relative_path)) !=
           INVALID_INDEX;
}

static void test_file_added_during_start(bool is_system_asked) {
    String directory = {};
    const char *name = is_system_asked ? "listed-asked" : "listed-silent";
    git(files.directory, "mkdir -p %s/sub && touch %s/first.txt %s/sub/second.txt", name, name, name);
    CHECK(file_path_resolve(path_in(files.directory, name), &git_arena, &directory) == FileResult::Ok);
    starts_begin(is_system_asked);
    app_begin(800, 480, 1.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    CHECK(project_index != INVALID_INDEX);
    CHECK(app.projects[project_index].watch_id != INVALID_INDEX &&
          platform_test_is_watch_late(app.projects[project_index].watch_id) == is_system_asked);
    CHECK(project_lists(project_index, "first.txt") && project_lists(project_index, "sub/second.txt"));
    CHECK(message_is(""));

    git(directory, "touch added.txt sub/added.txt && rm first.txt");
    starts_release(is_system_asked);
    CHECK(project_lists(project_index, "first.txt") && !project_lists(project_index, "added.txt"));
    uint64_t start = time_now_nanoseconds();
    while (!project_lists(project_index, "sub/added.txt") && time_now_nanoseconds() - start < DEADLINE_NANOSECONDS)
        run_for(5);
    CHECK(project_lists(project_index, "added.txt") && project_lists(project_index, "sub/added.txt"));
    CHECK(!project_lists(project_index, "first.txt"));
    app_end_and_settle(is_system_asked);
}

// The git directory lies in the project's directory, where the project's watch covers it, or
// above it, where the git state has watches of its own.
static void test_commit_during_start(bool is_system_asked, bool is_git_directory_in_project) {
    const char *names[] = {"commit-above-silent", "commit-inside-silent", "commit-above-asked", "commit-inside-asked"};
    String top = repository_create(names[(is_system_asked ? 2 : 0) + (is_git_directory_in_project ? 1 : 0)], "");
    git(top, "mkdir sub && printf 'one\\n' > sub/notes.txt");
    commit_all(top, "first");
    String directory = is_git_directory_in_project ? top : path_in(top, "sub");
    starts_begin(is_system_asked);
    app_begin(800, 480, 1.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    CHECK(project_index != INVALID_INDEX);
    const ProjectGit *project_git = &app.projects[project_index].git;
    CHECK(base_commit_is(project_index, top, "HEAD"));
    bool has_own_watch = project_git->watch_ids[0] != INVALID_INDEX || project_git->watch_ids[1] != INVALID_INDEX;
    CHECK(has_own_watch == !is_git_directory_in_project);
    CHECK(message_is(""));

    git(top, "printf 'two\\n' >> sub/notes.txt");
    commit_all(top, "second");
    starts_release(is_system_asked);
    CHECK(base_commit_is(project_index, top, "HEAD~1"));
    uint64_t start = time_now_nanoseconds();
    while (!base_commit_is(project_index, top, "HEAD") && time_now_nanoseconds() - start < DEADLINE_NANOSECONDS) run_for(5);
    CHECK(base_commit_is(project_index, top, "HEAD") && base_files_are(project_index, top, "HEAD"));
    app_end_and_settle(is_system_asked);
}

static void test_document_rewritten_during_start(bool is_system_asked) {
    String directory = {};
    const char *name = is_system_asked ? "reloaded-asked" : "reloaded-silent";
    git(files.directory, "mkdir -p %s/sub && printf 'as loaded\\n' > %s/sub/notes.txt", name, name);
    CHECK(file_path_resolve(path_in(files.directory, name), &git_arena, &directory) == FileResult::Ok);
    String path = path_in(directory, "sub/notes.txt");
    starts_begin(is_system_asked);
    app_begin(800, 480, 1.0f, &directory, 1);
    open_path(path);
    uint32_t document_index = active_document();
    CHECK(document_index != INVALID_INDEX && active_file_is("notes.txt"));
    const AppDocument *entry = &app.documents[document_index];
    CHECK(string_equals(document_bytes(&entry->document, &git_arena), string_literal("as loaded\n")));

    CHECK(test_file_write(path, string_literal("rewritten behind the editor\n")));
    starts_release(is_system_asked);
    CHECK(string_equals(document_bytes(&entry->document, &git_arena), string_literal("as loaded\n")));
    uint64_t start = time_now_nanoseconds();
    while (entry->generation == 0 && time_now_nanoseconds() - start < DEADLINE_NANOSECONDS) run_for(5);
    CHECK(string_equals(document_bytes(&entry->document, &git_arena), string_literal("rewritten behind the editor\n")));
    CHECK(message_is("reloaded notes.txt: it changed on disk"));
    app_end_and_settle(is_system_asked);
}

// A system that takes ten seconds for every answer costs the start of the application nothing.
static void test_start_cost() {
    String top = repository_create("cost", "");
    git(top, "mkdir sub && printf 'one\\n' > sub/notes.txt");
    commit_all(top, "first");
    // A project whose git directory lies above it has three watches with the one of the settings.
    String directory = path_in(top, "sub");
    constexpr uint32_t ROUND_COUNT = 5;
    uint64_t processor_times[2][ROUND_COUNT];
    uint64_t elapsed_times[2][ROUND_COUNT];
    for (uint32_t round = 0; round < ROUND_COUNT; round += 1) {
        for (uint32_t is_delayed = 0; is_delayed < 2; is_delayed += 1) {
            platform_test_set_watch_start_delay(is_delayed != 0 ? 10ull * 1000000000ull : 0);
            uint64_t start = time_now_nanoseconds();
            uint64_t processor_start = test_thread_time_nanoseconds();
            app_begin(800, 480, 1.0f, &directory, 1);
            processor_times[is_delayed][round] = test_thread_time_nanoseconds() - processor_start;
            elapsed_times[is_delayed][round] = time_now_nanoseconds() - start;
            CHECK(project_of(directory) != INVALID_INDEX && base_commit_is(project_of(directory), top, "HEAD"));
            if (is_delayed != 0) CHECK(platform_test_asked_watch_start_count() == 0);
            app_end_and_settle(true);
        }
    }
    uint64_t lowest_processor[2] = {UINT64_MAX, UINT64_MAX};
    uint64_t lowest_elapsed[2] = {UINT64_MAX, UINT64_MAX};
    for (uint32_t round = 0; round < ROUND_COUNT; round += 1) {
        for (uint32_t is_delayed = 0; is_delayed < 2; is_delayed += 1) {
            lowest_processor[is_delayed] = minimum(lowest_processor[is_delayed], processor_times[is_delayed][round]);
            lowest_elapsed[is_delayed] = minimum(lowest_elapsed[is_delayed], elapsed_times[is_delayed][round]);
        }
    }
    printf("measure: creating the application with a project, the lowest of %u: %.1f ms (%.1f ms of processor time of the "
           "thread) "
           "when the system answers a watch at once, %.1f ms (%.1f ms) when it takes ten seconds\n",
           ROUND_COUNT, (double)lowest_elapsed[0] / 1.0e6, (double)lowest_processor[0] / 1.0e6,
           (double)lowest_elapsed[1] / 1.0e6, (double)lowest_processor[1] / 1.0e6);
    CHECK(lowest_processor[1] <= lowest_processor[0] + lowest_processor[0] / 4 + 2000000);
}

constexpr uint64_t RETRY_NANOSECONDS = 5000000;

static bool wait_until_no_watch_is_refused() {
    uint64_t start = time_now_nanoseconds();
    bool is_any_refused = true;
    while (is_any_refused && time_now_nanoseconds() - start < DEADLINE_NANOSECONDS) {
        run_for(5);
        is_any_refused = app.is_settings_watch_refused;
        for (uint32_t index = 0; index < APP_PROJECT_LIMIT; index += 1) {
            const Project *project = &app.projects[index];
            if (!project->is_used) continue;
            is_any_refused = is_any_refused || project->is_watch_refused;
            for (uint32_t watch_id : project->git.watch_ids)
                is_any_refused = is_any_refused || platform_watch_is_refused(watch_id);
        }
    }
    return !is_any_refused;
}

static void refused_starts_begin() {
    app_watches_with_system = true;
    platform_test_silence_watches(false);
    platform_test_set_watch_start_delay(0);
    platform_test_refuse_watch_starts(UINT32_MAX, RETRY_NANOSECONDS);
}

static void refused_starts_end() {
    app_end_and_settle(true);
    platform_test_refuse_watch_starts(0, PLATFORM_WATCH_RETRY_NANOSECONDS);
}

// The window loses the focus and gets it again.
static void send_focus() {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::WindowFocus;
    app_run_frame(&app, &event, 1);
    event.is_focused = true;
    app_run_frame(&app, &event, 1);
    app_run_until_idle(&app);
}

// The watch on the settings directory is refused: the status line says so once, the settings are
// read when the window gets the focus, and the message is taken back when the watch is started.
static void test_settings_watch_refused() {
    CHECK(file_write_all(settings_path, string_literal("tab_width = 3\n")) == FileResult::Ok);
    refused_starts_begin();
    app_begin(800, 480, 1.0f, nullptr, 0);
    CHECK(app.settings_watch_id != INVALID_INDEX && app.is_settings_watch_refused && app.settings.tab_width == 3);
    CHECK(message_is("changes of the settings are not reported: they are read when the window gets the focus"));
    CHECK(app.status_line.message_kind == MessageKind::Warning);
    uint32_t sequence = app.status_line.message_sequence;
    CHECK(file_write_all(settings_path, string_literal("tab_width = 7\n")) == FileResult::Ok);
    run_for(100);
    CHECK(app.status_line.message_sequence == sequence && app.is_settings_watch_refused && app.settings.tab_width == 3);
    CHECK(platform_test_asked_watch_start_count() == 0);
    send_focus();
    CHECK(app.settings.tab_width == 7 && app.status_line.message_sequence == sequence);

    CHECK(file_write_all(settings_path, string_literal("tab_width = 5\n")) == FileResult::Ok);
    platform_test_refuse_watch_starts(0, RETRY_NANOSECONDS);
    CHECK(wait_until_no_watch_is_refused());
    CHECK(message_is("") && platform_test_asked_watch_start_count() == 1);
    // The start reports what changed meanwhile, and the watch every change from then on.
    uint64_t start = time_now_nanoseconds();
    while (app.settings.tab_width != 5 && time_now_nanoseconds() - start < DEADLINE_NANOSECONDS) run_for(5);
    CHECK(app.settings.tab_width == 5);
    CHECK(file_write_all(settings_path, string_literal("tab_width = 2\n")) == FileResult::Ok);
    while (app.settings.tab_width != 2 && time_now_nanoseconds() - start < DEADLINE_NANOSECONDS) run_for(5);
    CHECK(app.settings.tab_width == 2);
    refused_starts_end();

    // A message that took the place of the one about the watch is not what is taken back.
    refused_starts_begin();
    app_begin(800, 480, 1.0f, nullptr, 0);
    CHECK(app.is_settings_watch_refused && message_starts_with("changes of the settings are not reported"));
    status_line_set_message(&app, MessageKind::Warning, string_literal("something else"));
    platform_test_refuse_watch_starts(0, RETRY_NANOSECONDS);
    CHECK(wait_until_no_watch_is_refused());
    CHECK(message_is("something else"));
    CHECK(file_write_all(settings_path, string_literal("")) == FileResult::Ok);
    refused_starts_end();
}

// The watch of a project and the watch of its git directory above it are refused: the status line
// says once that the project's changes are not reported, the files are listed when the window gets
// the focus, and the message is taken back when the watches are started, which report from then on.
static void test_project_watch_refused() {
    String top = repository_create("refused", "");
    git(top, "mkdir sub && printf 'one\\n' > sub/notes.txt");
    commit_all(top, "first");
    String directory = path_in(top, "sub");
    refused_starts_begin();
    app_begin(800, 480, 1.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    CHECK(project_index != INVALID_INDEX && base_commit_is(project_index, top, "HEAD"));
    const Project *project = &app.projects[project_index];
    CHECK(project->watch_id != INVALID_INDEX && project->is_watch_refused && app.is_settings_watch_refused);
    bool is_git_watch_refused =
        platform_watch_is_refused(project->git.watch_ids[0]) || platform_watch_is_refused(project->git.watch_ids[1]);
    CHECK(is_git_watch_refused && project->git.has_reported_watch);
    // The note about the git directory is lighter than the warning about the project and is dropped.
    uint64_t used_size = git_arena.used_size;
    StringBuilder expected = string_builder_create(2 * APP_PATH_SIZE_LIMIT, &git_arena);
    string_builder_append(&expected, string_literal("changes in "));
    string_builder_append(&expected, directory);
    string_builder_append(&expected, string_literal(" are not reported: its files are listed again every few seconds"));
    CHECK(string_equals(status_line_message(&app), string_builder_string(&expected)));
    CHECK(app.status_line.message_kind == MessageKind::Warning &&
          project->watch_message_sequence == app.status_line.message_sequence);
    uint32_t sequence = app.status_line.message_sequence;

    git(directory, "touch added.txt");
    run_for(100);
    CHECK(app.status_line.message_sequence == sequence && project->is_watch_refused);
    CHECK(!project_lists(project_index, "added.txt") && platform_test_asked_watch_start_count() == 0);
    send_focus();
    uint64_t start = time_now_nanoseconds();
    while (!project_lists(project_index, "added.txt") && time_now_nanoseconds() - start < DEADLINE_NANOSECONDS) run_for(5);
    CHECK(project_lists(project_index, "added.txt") && app.status_line.message_sequence == sequence);

    git(directory, "touch meanwhile.txt");
    platform_test_refuse_watch_starts(0, RETRY_NANOSECONDS);
    CHECK(wait_until_no_watch_is_refused());
    CHECK(message_is("") && project->watch_message_sequence == 0 && project->git.watch_message_sequence == 0);
    CHECK(platform_test_asked_watch_start_count() == 3);
    start = time_now_nanoseconds();
    while (!project_lists(project_index, "meanwhile.txt") && time_now_nanoseconds() - start < DEADLINE_NANOSECONDS)
        run_for(5);
    CHECK(project_lists(project_index, "meanwhile.txt"));
    git(directory, "touch reported.txt");
    while (!project_lists(project_index, "reported.txt") && time_now_nanoseconds() - start < DEADLINE_NANOSECONDS)
        run_for(5);
    CHECK(project_lists(project_index, "reported.txt") && message_is(""));
    arena_rewind(&git_arena, used_size);
    refused_starts_end();
}

// Only the watch of the git directory above the project is refused: the note that a git directory
// without a watch gets is said, and taken back when the watch is started.
static void test_git_watch_refused() {
    String top = repository_create("refused-git", "");
    git(top, "mkdir sub && printf 'one\\n' > sub/notes.txt");
    commit_all(top, "first");
    String directory = path_in(top, "sub");
    app_watches_with_system = true;
    platform_test_silence_watches(false);
    platform_test_set_watch_start_delay(0);
    platform_test_refuse_watch_starts(0, RETRY_NANOSECONDS);
    should_wait_for_watch_answers = true;
    app_begin(800, 480, 1.0f, nullptr, 0);
    should_wait_for_watch_answers = false;
    // The settings directory and the project are watched; from then on starts are refused.
    CHECK(app_open_path(&app, directory));
    platform_test_refuse_watch_starts(UINT32_MAX, RETRY_NANOSECONDS);
    app_run_until_idle(&app);
    uint32_t project_index = project_of(directory);
    CHECK(project_index != INVALID_INDEX);
    const Project *project = &app.projects[project_index];
    uint64_t start = time_now_nanoseconds();
    while (!project->git.has_reported_watch && time_now_nanoseconds() - start < DEADLINE_NANOSECONDS) run_for(5);
    CHECK(!project->is_watch_refused && !app.is_settings_watch_refused && project->git.has_reported_watch);
    CHECK(message_is("sub: the git directory cannot be watched: what git commands change is noticed every few seconds and "
                     "when the window gets the focus"));
    CHECK(project->git.watch_message_sequence == app.status_line.message_sequence);
    uint32_t sequence = app.status_line.message_sequence;
    run_for(100);
    CHECK(app.status_line.message_sequence == sequence);
    platform_test_refuse_watch_starts(0, RETRY_NANOSECONDS);
    CHECK(wait_until_no_watch_is_refused());
    CHECK(message_is("") && project->git.watch_message_sequence == 0 && project->git.has_reported_watch);
    refused_starts_end();
}

// The file descriptors the process can still open under the limit `limit`: every descriptor below
// the limit takes a place.
static uint64_t free_descriptor_count(uint64_t limit) {
    static struct proc_fdinfo infos[8192];
    int32_t size = proc_pidinfo(getpid(), PROC_PIDLISTFDS, 0, infos, sizeof(infos));
    uint64_t used_count = 0;
    for (uint32_t index = 0; size > 0 && index < (uint32_t)size / sizeof(struct proc_fdinfo); index += 1) {
        used_count += (uint64_t)infos[index].proc_fd < limit ? 1 : 0;
    }
    return limit - minimum(limit, used_count);
}

// Sixteen projects under a limit of open files that has room for a few of their watches: the
// watches that would take the reserve are refused, the status line says so, a save and a load work
// as always, and with a higher limit the refused watches are started and the message is taken back.
static void test_saves_beside_refused_watches() {
    constexpr uint32_t PROJECT_COUNT = 16;
    String base = {};
    git(files.directory, "mkdir sixteen && for n in 0 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do mkdir sixteen/p$n; done");
    CHECK(file_path_resolve(path_in(files.directory, "sixteen"), &git_arena, &base) == FileResult::Ok);
    String directories[PROJECT_COUNT];
    for (uint32_t index = 0; index < PROJECT_COUNT; index += 1) {
        char name[16];
        snprintf(name, sizeof(name), "p%u", index);
        directories[index] = path_in(base, name);
    }
    String path = path_in(directories[0], "file.txt");
    String other_path = path_in(directories[0], "other.txt");
    CHECK(test_file_write(path, string_literal("old\n")) && test_file_write(other_path, string_literal("other\n")));
    app_watches_with_system = true;
    platform_test_silence_watches(false);
    platform_test_set_watch_start_delay(0);
    platform_test_refuse_watch_starts(0, RETRY_NANOSECONDS);
    should_wait_for_watch_answers = true;
    app_begin(1000, 500, 1.0f, &path, 1);
    should_wait_for_watch_answers = false;
    uint32_t document_index = active_document();
    CHECK(run("text new \nwait") && app_document_is_unsaved(&app, document_index));
    CHECK(!app.projects[project_of(directories[0])].is_watch_refused && !app.is_settings_watch_refused && message_is(""));

    // Room for four more watches above the reserve; a platform without the reserve would start
    // watches until one descriptor is left.
    uint64_t watch_descriptor_count = 4;
    for (uint64_t index = 0; index < directories[1].size; index += 1)
        watch_descriptor_count += directories[1].data[index] == '/' ? 1 : 0;
    uint64_t wanted_free_count = PLATFORM_WATCH_DESCRIPTOR_RESERVE + 4 * watch_descriptor_count;
    while (wanted_free_count % watch_descriptor_count != 1) wanted_free_count += 1;
    struct rlimit old_limit;
    CHECK(getrlimit(RLIMIT_NOFILE, &old_limit) == 0);
    struct rlimit low_limit = old_limit;
    low_limit.rlim_cur = 0;
    while (free_descriptor_count(low_limit.rlim_cur) < wanted_free_count) low_limit.rlim_cur += 1;
    CHECK(setrlimit(RLIMIT_NOFILE, &low_limit) == 0);
    bool is_opened = true;
    for (uint32_t index = 1; index < PROJECT_COUNT; index += 1) {
        is_opened = is_opened && app_open_path(&app, directories[index]);
        app_run_until_idle(&app);
    }
    run_for(100);
    uint32_t refused_count = 0;
    uint32_t last_refused_index = INVALID_INDEX;
    for (uint32_t index = 0; index < PROJECT_COUNT; index += 1) {
        uint32_t project_index = project_of(directories[index]);
        if (project_index == INVALID_INDEX || !app.projects[project_index].is_watch_refused) continue;
        refused_count += 1;
        last_refused_index = index;
    }
    uint64_t free_count = free_descriptor_count(low_limit.rlim_cur);
    uint64_t asked_count = platform_test_asked_watch_start_count();
    uint32_t sequence = app.status_line.message_sequence;
    uint64_t used_size = git_arena.used_size;
    StringBuilder expected = string_builder_create(2 * APP_PATH_SIZE_LIMIT, &git_arena);
    string_builder_append(&expected, string_literal("changes in "));
    string_builder_append(&expected, directories[last_refused_index != INVALID_INDEX ? last_refused_index : 0]);
    string_builder_append(&expected, string_literal(" are not reported: its files are listed again every few seconds"));
    bool is_said = string_equals(status_line_message(&app), string_builder_string(&expected));
    run_for(100);
    bool is_said_once = app.status_line.message_sequence == sequence;
    tab_select(&app, tab_find_for_document(&app, document_index));
    bool is_saved = run("key Command+S\nwait") && message_is("saved file.txt");
    bool is_loaded = app_open_path(&app, other_path) && run("wait") && active_file_is("other.txt") &&
                     app.documents[active_document()].is_loaded;
    CHECK(setrlimit(RLIMIT_NOFILE, &old_limit) == 0);
    printf("measure: sixteen projects under a limit of %llu open files: %u watches of %llu descriptors each refused, %llu "
           "descriptors free (the reserve is %u)\n",
           (unsigned long long)low_limit.rlim_cur, refused_count, (unsigned long long)watch_descriptor_count,
           (unsigned long long)free_count, PLATFORM_WATCH_DESCRIPTOR_RESERVE);
    CHECK(is_opened && app.project_count == PROJECT_COUNT);
    CHECK(refused_count >= PROJECT_COUNT - 5 && refused_count < PROJECT_COUNT - 1);
    CHECK(asked_count == 2 + (PROJECT_COUNT - 1 - refused_count));
    CHECK(free_count >= PLATFORM_WATCH_DESCRIPTOR_RESERVE);
    CHECK(is_said && is_said_once);
    CHECK(is_saved && is_loaded);
    CHECK(test_file_equals(path, string_literal("new old\n")) && !app_document_is_unsaved(&app, document_index));

    CHECK(wait_until_no_watch_is_refused());
    CHECK(message_is("saved file.txt") && platform_test_asked_watch_start_count() == PROJECT_COUNT + 1);
    uint32_t last_project_index = project_of(directories[PROJECT_COUNT - 1]);
    git(directories[PROJECT_COUNT - 1], "touch reported.txt");
    uint64_t start = time_now_nanoseconds();
    while (!project_lists(last_project_index, "reported.txt") && time_now_nanoseconds() - start < DEADLINE_NANOSECONDS)
        run_for(5);
    CHECK(project_lists(last_project_index, "reported.txt"));
    arena_rewind(&git_arena, used_size);
    refused_starts_end();
}

// Sixteen projects twelve directories below "/", every second one with its git directory outside
// the project, opened under a limit of open files: the watches that start leave the reserve free,
// by a count that walks the descriptor table; a save, a save in place with its recovery file, the
// load of a file too large for memory and the write of the session succeed; a project says once
// that its changes are not reported; and when the limit returns every watch is started, the
// message is taken back and every project reports what changes.
constexpr uint32_t DEEP_PROJECT_COUNT = APP_PROJECT_LIMIT;
constexpr uint64_t DEEP_LARGE_FILE_SIZE = FILE_MEMORY_LOAD_SIZE_LIMIT + (1ull << 20);
constexpr uint64_t DEEP_TABLE_WALK_END = 4096;

static String deep_directories[DEEP_PROJECT_COUNT];
static String deep_git_directories[DEEP_PROJECT_COUNT]; // empty: inside the project
static String deep_large_path;

static uint64_t slash_count(String path) {
    uint64_t count = 0;
    for (uint64_t index = 0; index < path.size; index += 1) count += path.data[index] == '/' ? 1 : 0;
    return count;
}

// The descriptors below `limit` that are open, found by asking for every number.
static uint64_t table_used_count(uint64_t limit) {
    uint64_t used_count = 0;
    for (uint64_t descriptor = 0; descriptor < minimum(limit, DEEP_TABLE_WALK_END); descriptor += 1)
        used_count += fcntl((int32_t)descriptor, F_GETFD) != -1 ? 1 : 0;
    return used_count;
}

static void deep_projects_make() {
    String resolved = {};
    CHECK(file_path_resolve(files.directory, &git_arena, &resolved) == FileResult::Ok);
    // "deep/pNN" lies two directories below the directory of the test.
    char filler[64] = "";
    for (uint64_t level = slash_count(resolved) + 2; level < 12; level += 1) strlcat(filler, "l/", sizeof(filler));
    for (uint32_t index = 0; index < DEEP_PROJECT_COUNT; index += 1) {
        char name[128];
        char options[2 * 1024] = "";
        snprintf(name, sizeof(name), "deep/%sp%02u", filler, index);
        if (index % 2 == 1) {
            char git_name[128];
            snprintf(git_name, sizeof(git_name), "deep-git/%sg%02u", filler, index);
            git(files.directory, "mkdir -p 'deep-git/%s'", filler);
            snprintf(options, sizeof(options), "--separate-git-dir '%s/%s'", (const char *)resolved.data, git_name);
            deep_git_directories[index] = path_in(resolved, git_name);
        }
        deep_directories[index] = repository_create(name, options);
        write_file(deep_directories[index], "file.txt", "old\n");
        write_file(deep_directories[index], ".gitignore", "large.txt\n");
        commit_all(deep_directories[index], "first");
    }
    CHECK(slash_count(deep_directories[0]) == 12 && slash_count(deep_git_directories[1]) == 12);
    write_file(deep_directories[0], "linked.txt", "linked\n");
    CHECK(link(test_c_string(path_in(deep_directories[0], "linked.txt")),
               test_c_string(path_in(deep_directories[0], "second name.txt"))) == 0);
    deep_large_path = path_in(deep_directories[0], "large.txt");
    int32_t descriptor = open(test_c_string(deep_large_path), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    CHECK(descriptor >= 0);
    static uint8_t block[1 << 20];
    for (uint64_t index = 0; index < sizeof(block); index += 1)
        block[index] = index % 64 == 63 ? '\n' : (uint8_t)('a' + index % 26);
    bool is_written = true;
    for (uint64_t size = 0; size < DEEP_LARGE_FILE_SIZE; size += sizeof(block))
        is_written = is_written && write(descriptor, block, sizeof(block)) == (ssize_t)sizeof(block);
    CHECK(is_written && close(descriptor) == 0);
}

struct DeepWatches {
    uint32_t refused_project_count;
    uint32_t refused_git_count;
    uint32_t started_count;
    uint32_t last_refused_project; // an index into deep_directories
    // The fewest descriptors a refused watch would hold.
    uint64_t smallest_refused_descriptor_count;
};

static DeepWatches deep_watches_read() {
    DeepWatches watches = {};
    watches.last_refused_project = INVALID_INDEX;
    watches.smallest_refused_descriptor_count = UINT64_MAX;
    for (uint32_t index = 0; index < DEEP_PROJECT_COUNT; index += 1) {
        uint32_t project_index = project_of(deep_directories[index]);
        if (project_index == INVALID_INDEX) continue;
        const Project *project = &app.projects[project_index];
        if (platform_watch_is_refused(project->watch_id)) {
            watches.refused_project_count += 1;
            watches.last_refused_project = index;
            watches.smallest_refused_descriptor_count =
                minimum(watches.smallest_refused_descriptor_count, slash_count(deep_directories[index]) + 4);
        } else {
            watches.started_count += project->watch_id != INVALID_INDEX ? 1 : 0;
        }
        for (uint32_t watch_id : project->git.watch_ids) {
            if (watch_id == INVALID_INDEX) continue;
            if (platform_watch_is_refused(watch_id)) {
                watches.refused_git_count += 1;
                watches.smallest_refused_descriptor_count =
                    minimum(watches.smallest_refused_descriptor_count, slash_count(deep_git_directories[index]) + 4);
            } else {
                watches.started_count += 1;
            }
        }
    }
    return watches;
}

static bool message_names_refused_project(String directory) {
    uint64_t used_size = git_arena.used_size;
    StringBuilder expected = string_builder_create(2 * APP_PATH_SIZE_LIMIT, &git_arena);
    string_builder_append(&expected, string_literal("changes in "));
    string_builder_append(&expected, directory);
    string_builder_append(&expected, string_literal(" are not reported: its files are listed again every few seconds"));
    bool is_named = string_equals(status_line_message(&app), string_builder_string(&expected));
    arena_rewind(&git_arena, used_size);
    return is_named;
}

static void test_sixteen_deep_projects_under_limit(uint64_t limit) {
    uint64_t used_size = git_arena.used_size;
    app_watches_with_system = true;
    platform_test_silence_watches(false);
    platform_test_set_watch_start_delay(0);
    platform_test_refuse_watch_starts(0, RETRY_NANOSECONDS);
    should_wait_for_watch_answers = true;
    app_begin(1000, 500, 1.0f, nullptr, 0);
    should_wait_for_watch_answers = false;
    CHECK(test_file_write(path_in(deep_directories[0], "file.txt"), string_literal("old\n")));
    CHECK(test_file_write(path_in(deep_directories[0], "linked.txt"), string_literal("linked\n")));
    struct rlimit old_limit;
    CHECK(getrlimit(RLIMIT_NOFILE, &old_limit) == 0);
    struct rlimit low_limit = old_limit;
    low_limit.rlim_cur = limit;
    uint64_t used_before = table_used_count(DEEP_TABLE_WALK_END);
    uint64_t asked_before = platform_test_asked_watch_start_count();
    CHECK(setrlimit(RLIMIT_NOFILE, &low_limit) == 0);

    bool is_opened = true;
    for (uint32_t index = 0; index < DEEP_PROJECT_COUNT; index += 1) {
        is_opened = app_open_path(&app, deep_directories[index]) && is_opened;
        app_run_until_idle(&app);
    }
    // Every refused watch has asked again many times by then.
    run_for(150);
    DeepWatches watches = deep_watches_read();
    uint64_t free_count = limit - minimum(limit, table_used_count(limit));
    uint64_t asked_count = platform_test_asked_watch_start_count() - asked_before;
    bool is_last_named = watches.last_refused_project != INVALID_INDEX &&
                         message_names_refused_project(deep_directories[watches.last_refused_project]) &&
                         app.status_line.message_kind == MessageKind::Warning;
    uint32_t sequence = app.status_line.message_sequence;
    run_for(100);
    bool is_said_once = app.status_line.message_sequence == sequence;

    uint64_t lowest_free_count = free_count;
    open_path(path_in(deep_directories[0], "file.txt"));
    bool is_saved = run("wait\ntext new \nkey Command+S\nwait") && message_is("saved file.txt");
    lowest_free_count = minimum(lowest_free_count, limit - minimum(limit, table_used_count(limit)));
    open_path(path_in(deep_directories[0], "linked.txt"));
    bool is_saved_in_place =
        run("wait\ntext a\nkey Command+S\nwait\nanswer Rewrite in place\nwait") && message_is("saved linked.txt");
    lowest_free_count = minimum(lowest_free_count, limit - minimum(limit, table_used_count(limit)));
    bool is_loaded = app_open_path(&app, deep_large_path) && run("wait") && active_file_is("large.txt") &&
                     app.documents[active_document()].is_loaded &&
                     app.documents[active_document()].document.size == DEEP_LARGE_FILE_SIZE;
    lowest_free_count = minimum(lowest_free_count, limit - minimum(limit, table_used_count(limit)));
    unlink(test_c_string(test_user_path(&files, "state/session")));
    app.headless_time_nanoseconds += SESSION_WRITE_DELAY_NANOSECONDS;
    app_run_frame(&app, nullptr, 0);
    app_run_until_idle(&app);
    SessionContent session = {};
    uint32_t left_out_block_count = 0;
    String session_text = test_file_bytes(&files, test_user_path(&files, "state/session"));
    bool is_session_written =
        session_text.data != nullptr &&
        session_content_parse(session_text, &files.arena, &session, &left_out_block_count) == SessionParseResult::Ok &&
        left_out_block_count == 0 && session.project_count == DEEP_PROJECT_COUNT && session.tab_count == 3;
    FileRecovery *recoveries = nullptr;
    uint32_t recovery_count = 0;
    bool is_nothing_unfinished =
        file_recovery_list(16, &files.arena, &recoveries, &recovery_count) == FileResult::Ok && recovery_count == 0;

    // A project whose watch is refused is closed and opened again: it says so again, and that is
    // the message the status line shows when the limit returns.
    DeepWatches watches_after = deep_watches_read();
    uint32_t reopened = watches_after.last_refused_project;
    bool is_reopened = false;
    if (reopened != INVALID_INDEX && reopened != 0) {
        is_reopened = project_close(&app, project_of(deep_directories[reopened]));
        app_run_until_idle(&app);
        is_reopened = is_reopened && app_open_path(&app, deep_directories[reopened]);
        app_run_until_idle(&app);
        run_for(50);
        is_reopened = is_reopened && message_names_refused_project(deep_directories[reopened]);
    }
    CHECK(setrlimit(RLIMIT_NOFILE, &old_limit) == 0);

    printf("measure: sixteen projects twelve directories deep under a limit of %llu open files (%llu were open): %u watches "
           "started, %u of projects and %u of git directories refused, %llu descriptors free then and %llu at least after "
           "each save and the load\n",
           (unsigned long long)limit, (unsigned long long)used_before, watches.started_count, watches.refused_project_count,
           watches.refused_git_count, (unsigned long long)free_count, (unsigned long long)lowest_free_count);
    CHECK(is_opened && app.project_count == DEEP_PROJECT_COUNT);
    CHECK(watches.started_count + watches.refused_project_count + watches.refused_git_count == DEEP_PROJECT_COUNT * 3 / 2);
    CHECK(asked_count == watches.started_count);
    // Whatever started left the reserve, and nothing that had room was refused.
    CHECK(watches.started_count == 0 || free_count >= PLATFORM_WATCH_DESCRIPTOR_RESERVE);
    CHECK(watches.refused_project_count + watches.refused_git_count == 0 ||
          free_count < PLATFORM_WATCH_DESCRIPTOR_RESERVE + watches.smallest_refused_descriptor_count);
    CHECK(watches.refused_project_count >= DEEP_PROJECT_COUNT - (limit - minimum(limit, used_before)) / 16);
    CHECK(is_last_named && is_said_once);
    CHECK(is_saved && is_saved_in_place && is_loaded && is_session_written && is_nothing_unfinished);
    CHECK(test_file_equals(path_in(deep_directories[0], "file.txt"), string_literal("new old\n")));
    CHECK(test_file_equals(path_in(deep_directories[0], "second name.txt"), string_literal("alinked\n")));
    CHECK(is_reopened);

    CHECK(wait_until_no_watch_is_refused());
    DeepWatches watches_at_end = deep_watches_read();
    CHECK(watches_at_end.started_count == DEEP_PROJECT_COUNT * 3 / 2 && message_is(""));
    run_for(100);
    for (uint32_t index = 0; index < DEEP_PROJECT_COUNT; index += 1)
        write_file(deep_directories[index], "reported.txt", "x\n");
    uint64_t start = time_now_nanoseconds();
    uint32_t listing_count = 0;
    while (listing_count < DEEP_PROJECT_COUNT && time_now_nanoseconds() - start < DEADLINE_NANOSECONDS) {
        run_for(5);
        listing_count = 0;
        for (uint32_t index = 0; index < DEEP_PROJECT_COUNT; index += 1)
            listing_count += project_lists(project_of(deep_directories[index]), "reported.txt") ? 1 : 0;
    }
    CHECK(listing_count == DEEP_PROJECT_COUNT);
    for (uint32_t index = 0; index < DEEP_PROJECT_COUNT; index += 1)
        unlink(test_c_string(path_in(deep_directories[index], "reported.txt")));
    arena_rewind(&git_arena, used_size);
    refused_starts_end();
}

// Two projects without a watch, of which the one that needs fewer descriptors gets its watch
// first. When its message is the one shown it is taken back in favour of the project that is still
// without; when the other's message is shown, that stays. Either way the last one is taken back
// when both report.
static void test_message_passes_to_refused_project(bool is_first_started_shown) {
    uint64_t used_size = git_arena.used_size;
    String base = {};
    CHECK(file_path_resolve(files.directory, &git_arena, &base) == FileResult::Ok);
    const char *names[2] = {is_first_started_shown ? "passed-on/shallow" : "kept/shallow",
                            is_first_started_shown ? "passed-on/deep/a/b/c" : "kept/deep/a/b/c"};
    String shallow = path_in(base, names[0]);
    String deep = path_in(base, names[1]);
    git(base, "mkdir -p '%s' '%s'", names[0], names[1]);
    app_watches_with_system = true;
    platform_test_silence_watches(false);
    platform_test_set_watch_start_delay(0);
    platform_test_refuse_watch_starts(0, RETRY_NANOSECONDS);
    should_wait_for_watch_answers = true;
    app_begin(1000, 500, 1.0f, nullptr, 0);
    should_wait_for_watch_answers = false;
    struct rlimit old_limit;
    CHECK(getrlimit(RLIMIT_NOFILE, &old_limit) == 0);
    struct rlimit low_limit = old_limit;
    // No room for either, then room for the shallow one and the reserve and not one descriptor more.
    uint64_t shallow_descriptor_count = slash_count(shallow) + 4;
    low_limit.rlim_cur = table_used_count(DEEP_TABLE_WALK_END) + PLATFORM_WATCH_DESCRIPTOR_RESERVE;
    CHECK(setrlimit(RLIMIT_NOFILE, &low_limit) == 0);
    bool is_opened = app_open_path(&app, is_first_started_shown ? deep : shallow);
    app_run_until_idle(&app);
    is_opened = app_open_path(&app, is_first_started_shown ? shallow : deep) && is_opened;
    app_run_until_idle(&app);
    run_for(50);
    uint32_t shallow_index = project_of(shallow);
    uint32_t deep_index = project_of(deep);
    bool are_refused = shallow_index != INVALID_INDEX && deep_index != INVALID_INDEX &&
                       app.projects[shallow_index].is_watch_refused && app.projects[deep_index].is_watch_refused;
    bool is_last_named = message_names_refused_project(is_first_started_shown ? shallow : deep);

    uint64_t limit = low_limit.rlim_cur;
    while (limit - table_used_count(limit) < PLATFORM_WATCH_DESCRIPTOR_RESERVE + shallow_descriptor_count) limit += 1;
    low_limit.rlim_cur = limit;
    CHECK(setrlimit(RLIMIT_NOFILE, &low_limit) == 0);
    uint64_t start = time_now_nanoseconds();
    while (are_refused && app.projects[shallow_index].is_watch_refused &&
           time_now_nanoseconds() - start < DEADLINE_NANOSECONDS)
        run_for(5);
    bool is_shallow_started = are_refused && !app.projects[shallow_index].is_watch_refused;
    bool is_deep_named = are_refused && app.projects[deep_index].is_watch_refused && message_names_refused_project(deep) &&
                         app.status_line.message_kind == MessageKind::Warning;
    uint32_t sequence = app.status_line.message_sequence;
    run_for(100);
    bool is_said_once =
        app.status_line.message_sequence == sequence && are_refused && app.projects[deep_index].is_watch_refused;
    CHECK(setrlimit(RLIMIT_NOFILE, &old_limit) == 0);
    CHECK(is_opened && are_refused && is_last_named);
    CHECK(is_shallow_started && is_deep_named && is_said_once);
    CHECK(wait_until_no_watch_is_refused() && message_is(""));
    arena_rewind(&git_arena, used_size);
    refused_starts_end();
}

// A project without a watch is closed while the status line says so of it: the message is taken
// back in favour of the project that is still without a watch, and when that one is closed too
// nothing is said of either.
static void test_message_of_closed_project() {
    uint64_t used_size = git_arena.used_size;
    String base = {};
    CHECK(file_path_resolve(files.directory, &git_arena, &base) == FileResult::Ok);
    String first = path_in(base, "closed/first");
    String second = path_in(base, "closed/second");
    git(base, "mkdir -p closed/first closed/second");
    app_watches_with_system = true;
    platform_test_silence_watches(false);
    platform_test_set_watch_start_delay(0);
    platform_test_refuse_watch_starts(0, RETRY_NANOSECONDS);
    should_wait_for_watch_answers = true;
    app_begin(1000, 500, 1.0f, nullptr, 0);
    should_wait_for_watch_answers = false;
    // The settings directory is watched; from then on starts are refused.
    platform_test_refuse_watch_starts(UINT32_MAX, RETRY_NANOSECONDS);
    bool is_opened = app_open_path(&app, first);
    app_run_until_idle(&app);
    is_opened = app_open_path(&app, second) && is_opened;
    app_run_until_idle(&app);
    run_for(50);
    uint32_t first_index = project_of(first);
    uint32_t second_index = project_of(second);
    bool are_refused = is_opened && first_index != INVALID_INDEX && second_index != INVALID_INDEX &&
                       app.projects[first_index].is_watch_refused && app.projects[second_index].is_watch_refused;
    CHECK(are_refused && message_names_refused_project(second));
    if (are_refused) {
        CHECK(project_close(&app, second_index));
        app_run_until_idle(&app);
        run_for(20);
        CHECK(message_names_refused_project(first) && app.status_line.message_kind == MessageKind::Warning);
        uint32_t sequence = app.status_line.message_sequence;
        run_for(50);
        CHECK(app.status_line.message_sequence == sequence);
        CHECK(project_close(&app, project_of(first)));
        app_run_until_idle(&app);
        run_for(20);
        CHECK(message_is("") && app.project_count == 0);
    }
    arena_rewind(&git_arena, used_size);
    refused_starts_end();
}

int main() {
    project_git_tests_begin();
    should_wait_for_watch_answers = false;
    String settings_directory = {};
    CHECK(user_directory_path(UserDirectory::Settings, &files.arena, &settings_directory) == FileResult::Ok);
    // The settings test writes there, so it must be the directory of this test and nothing else.
    if (!string_starts_with(settings_directory, files.user_directory)) {
        fprintf(stderr, "the settings directory is not inside the test directory\n");
        return 1;
    }
    settings_path = join(settings_directory, "settings");

    for (uint32_t is_system_asked = 0; is_system_asked < 2; is_system_asked += 1) {
        test_settings_edited_during_start(is_system_asked != 0);
        end_test("settings_edited_during_start");
        test_file_added_during_start(is_system_asked != 0);
        end_test("file_added_during_start");
        test_commit_during_start(is_system_asked != 0, true);
        end_test("commit_during_start, git directory in the project");
        test_commit_during_start(is_system_asked != 0, false);
        end_test("commit_during_start, git directory above the project");
        test_document_rewritten_during_start(is_system_asked != 0);
        end_test("document_rewritten_during_start");
    }
    test_start_cost();
    end_test("start_cost");
    test_settings_watch_refused();
    end_test("settings_watch_refused");
    test_project_watch_refused();
    end_test("project_watch_refused");
    test_git_watch_refused();
    end_test("git_watch_refused");
    test_saves_beside_refused_watches();
    end_test("saves_beside_refused_watches");
    test_message_passes_to_refused_project(true);
    end_test("message_passes_to_refused_project");
    test_message_passes_to_refused_project(false);
    end_test("message_stays_with_refused_project");
    test_message_of_closed_project();
    end_test("message_of_closed_project");
    deep_projects_make();
    constexpr uint64_t DEEP_LIMITS[] = {256, 128, 64};
    for (uint64_t limit : DEEP_LIMITS) {
        test_sixteen_deep_projects_under_limit(limit);
        end_test("sixteen_deep_projects_under_limit");
    }

    project_git_tests_end();
    return test_finish("app_watch_start");
}
