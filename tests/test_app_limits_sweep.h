#pragma once

#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <execinfo.h>
#include <signal.h>
#include <sys/stat.h>

#include "app_test_helpers.h"
#include "test_app_project_git_fixture.h"

// The sweep: what the application does when memory runs out at any place it asks for some.
//
// A test file defines scenes: scene_start starts the application and scene_act does what a user
// does, through act, act_open and the other act_ functions, which alone run with the allocations
// of the application counted. sweep_scene runs a scene twice to note every allocation it makes
// (memory_test_start, base/memory.h), on the main loop thread and in its jobs, and its outcome:
// the projects, tabs, documents, selections, hunks and rows the application ends with and the
// bytes of every file of the fixture (sweep_outcome). Then it runs the scene once for each
// allocation it picked, with that one refused, and checks that
//   - the process is alive (an ASSERT or a fault ends the test);
//   - every file of the fixture holds its old bytes, the bytes the scene saves without a refusal,
//     or what a document held before a step of this run, which is all a save can have been asked
//     to write, and no directory of the fixture has an entry more or less than before or than the
//     scene makes;
//   - where the outcome is another one, a step left a message that the scene without a refusal
//     does not leave: the user was told (a run in which the status line had more messages than
//     without a refusal, none of them left at the end of a step, is counted and printed: the
//     status line shows one message, and a later one of the same weight had replaced it);
//   - nothing is stuck: no job is unfinished, no event waits, the frame arena is empty, the
//     tables agree, every question can be answered and every tab closed;
//   - the same scene, acted again in the same application without a refusal, has the outcome of
//     the scene without a refusal and no message of a problem, and a character typed into the
//     probe file arrives in the file with a save.
//
// Which containers. Those the application owns and fills with what the user controls
// (sweep_collect_containers names them): the frame arena, the arenas of the jobs, of the session,
// of the base picker and so on, the tables of the Ui and of the side panel, the
// scratch of every GitRepository. Not those whose room the code makes sure of before it appends
// (the draw list, which looks at the room for an instance and for its batch first; the waiting
// events and their text, the toggled paths of the side panel and the matches of the base picker,
// which hold the result to an ASSERT; the arena of quick open, which is created for its rows and
// a pasted text, and whose paste test_app_limits_names.cpp refuses), not those that hold exactly what they were
// created for (the hashes of a base, the room of the side panel's merge, which takes no more than
// the children it sorts), and not what a module below the application keeps for itself (a View, a
// Document, the glyph atlas): their limits are reached with data, by test_app_limits_names.cpp
// and by the tests of those modules.
//
// Which allocations. Every site (base/memory.h) the scene allocates at is refused in one run: at
// its first allocation, or at its next SWEEP_EVERY_COUNT allocations, which is what a full arena
// or array does, in turn from site to site. A run that uses up all of those refusals at a site the
// scene comes to a few times has found the application trying again without end, and fails. A
// site that an earlier scene has swept is left out, so that what every frame does is swept once.
// The runs are shared out among the executables test_app_limits_sweep_<k>_of_<n>, each of which
// runs every scene without a refusal and every n-th run with one; under Guard Malloc, and in a
// build that is not optimized, every SWEEP_GUARDED_STRIDE-th and SWEEP_SLOW_BUILD_STRIDE-th of its
// share, so that no executable takes a minute. With CX_SOAK=1 no site and no allocation is left
// out: every site is refused in both ways and every allocation by its number as well, shared out
// among the executables in the same way; that takes three minutes for each executable, so they
// are started by hand and not by ctest.
//
// A site is told by the nearest callers of an allocation, SWEEP_SITE_DEPTH of them, and an
// allocation that the start of the application makes has few: so every run of a scene, with and
// without a refusal, is started by one call in sweep_scene, and the callers are the same up to
// main. The optimized build inlines, and an allocation whose result is used without a check does
// not fault there when it is refused; the build that is not optimized is the one that shows it.
//
// An allocation that cannot fail for any data, in a container that counts because others from it
// can, is refused like every other; where the application then shows less without a word, the
// function it was made in stands in SWEEP_KNOWN_REFUSALS with the reason, and the run is counted
// and printed instead of failing. With CX_LIMITS_KNOWN=1 such a run fails.
//
// For looking at one run: CX_LIMITS_SCENE=<name> runs one scene, CX_LIMITS_PLAN=<number> one plan
// of it, CX_LIMITS_FIRST_PLAN=<number> that plan and those behind it, and CX_LIMITS_TRACE=1 prints
// every plan before it runs and the callers of what it refuses. CX_LIMITS_ALL_CONTAINERS=1 counts
// the allocations from every container: such a run ends at the first ASSERT that holds an
// allocation to what its code made sure of, and shows what else does not check a result.

constexpr uint64_t SWEEP_SITE_CAPACITY = 1ull << 22;
// A build that does not inline has the functions of base/memory.h among the nearest callers.
#ifdef __OPTIMIZE__
constexpr uint32_t SWEEP_SITE_DEPTH = 8;
#else
constexpr uint32_t SWEEP_SITE_DEPTH = 12;
#endif
constexpr uint32_t SWEEP_SITE_LIMIT = 1 << 16;
constexpr uint32_t SWEEP_FILE_LIMIT = 256;
constexpr uint32_t SWEEP_MESSAGE_LIMIT = 256;
constexpr uint32_t SWEEP_GUARDED_STRIDE = 2;
#ifdef __OPTIMIZE__
constexpr uint32_t SWEEP_SLOW_BUILD_STRIDE = 1;
#else
constexpr uint32_t SWEEP_SLOW_BUILD_STRIDE = 2;
#endif
constexpr uint32_t SWEEP_CONTAINER_LIMIT = 16384;
constexpr uint64_t SWEEP_SAVED_SIZE_LIMIT = 1 << 20;
// A step of a scene that runs longer than this does not come to rest: the test ends.
constexpr double SWEEP_STEP_SECONDS_LIMIT = 60.0;
constexpr uint32_t SWEEP_ASKED_LIMIT = 1024;
// "Every allocation at a site" is this many: more than a scene makes at a site that it does not
// reach in every frame, and few enough for an application that tries again without end to come
// out of it, so that the run can say so instead of never ending.
constexpr uint64_t SWEEP_EVERY_COUNT = 4096;

struct SweepKnownRefusal {
    const char *function; // part of the name, as the linker has it, of a function among the callers
    const char *reason;
};

static const SweepKnownRefusal SWEEP_KNOWN_REFUSALS[] = {
    {"document_diff_set_base",
     "the one hunk of a file that the base lacks is appended to hunks that were emptied just before, "
     "with room for at least one: no document makes this append fail, and without it the tab "
     "shows no added lines and says nothing"},
    {"document_diff_follow",
     "the same hunk, which follow puts anew after a change of the document and while it is missing: with every "
     "allocation at that place refused the tab shows no added lines to the end of the scene and says nothing"},
    {"git_refs_list",
     "a ref whose object cannot be read is left out of the list like one that leads to no commit, which is the contract of "
     "git_refs_list: the base picker lists fewer refs and does not say that any is missing"},
    {"app_document_start_reload",
     "the path of a document is copied into the arena of a job that was allocated just before, where it always fits; "
     "when it fails all the same, the file is checked again at once, and the main loop goes round until the copy fits"},
    {"project_git_start_resolving",
     "the name of the chosen ref, at most PROJECT_GIT_REF_NAME_SIZE_LIMIT bytes, is copied into the arena of a job that "
     "was allocated just before, where it always fits; when it fails all the same, a later frame resolves the base, as "
     "when no job is free, and until then the tabs have no hunks and nothing says why"},
    {"app_choose_open_path",
     "a system panel returns false when the user cancels it and when the chosen path does not fit into the arena "
     "(platform/platform.h), and the application takes both for a cancel: nothing is opened and nothing says why; a path "
     "has at most PATH_MAX bytes, and the frame arena is empty when a command starts"},
    {"_Z10diff_lines",
     "with its hunks or its scratch full, diff_lines ends with coarser hunks that are still a correct difference "
     "(diff/diff.h), the last of them over every line below the others (DOCUMENT_DIFF_HUNK_LIMIT, "
     "app/document_diff.h): by that contract nothing says so"},
};

enum struct SweepMode : uint8_t {
    Count, // no refusal: the sites and the messages of the scene are noted
    Refuse,
    Verify, // the scene again, after a refusal, in the same application
};

struct SweepFile {
    String path;
    String original;
    // What the file holds after the scene without a refusal, when that is not `original`; in
    // memory_reserve'd memory of SWEEP_SAVED_SIZE_LIMIT bytes.
    uint8_t *saved;
    uint64_t saved_size;
    bool is_saved;
    bool is_added; // the file does not exist before the scene: the scene makes it
    // The scene itself wrote the file in this run, as another program does (act_write_file): its
    // bytes are the scene's own.
    bool is_written_by_scene;
};

struct SweepMessage {
    uint8_t text[STATUS_MESSAGE_SIZE_LIMIT];
    uint32_t text_size;
    MessageKind kind;
    bool is_of_count_run; // the scene shows it without a refusal
};

struct Sweep {
    SweepMode mode;
    const char *scene_name;
    bool is_armed;
    bool should_arm_end; // app_destroy runs armed: for a scene that quits
    // The start of the application is what the scene sweeps: it cannot be acted again in the
    // same application.
    bool is_start_swept;
    MemoryTest plan;
    MemoryTestCounts own; // of the armed part of the last run
    MemoryTestCounts others;
    MemoryTestCounts counted_own; // of the scene without a refusal
    MemoryTestCounts counted_others;
    // Hashes of the bytes every loaded document held before a step of this run.
    uint64_t asked_hashes[SWEEP_ASKED_LIMIT];
    uint32_t asked_count;
    bool has_new_message; // a step of this run left a message the count run has not
    uint32_t failed_step_count;
    uint64_t outcome; // of the scene without a refusal
    uint32_t added_entry_count; // entries the scene without a refusal adds to the directories

    SweepFile files[SWEEP_FILE_LIMIT];
    uint32_t file_count;
    String directories[APP_PROJECT_LIMIT];
    uint32_t directory_entry_counts[APP_PROJECT_LIMIT];
    uint32_t directory_count;
    String probe_path;
    String projects[2]; // of the fixture: "alpha", a repository, and "beta", none

    const void **containers;
    uint32_t container_count;
    std::atomic<uint64_t> step_start_nanoseconds; // 0 while no step of the application runs
    pthread_t watchdog;

    SweepMessage *messages;
    uint32_t message_count;
    uint64_t *own_sites;
    uint64_t *other_sites;
    // Sites an earlier scene has swept.
    uint64_t *swept_sites;
    uint32_t swept_site_count;

    bool is_soak;
    bool should_trace;
    const char *only_scene;
    int64_t only_plan;
    bool has_all_containers;
    uint64_t first_plan;

    uint64_t scene_count;
    uint64_t plan_count;
    uint64_t unreached_count; // runs with a refusal that did not reach the scene and said so
    uint64_t missed_plan_count; // runs that did not come to the allocation they were to refuse
    char plan_text[96]; // the plan of the run, for a failure
    uint32_t counted_message_sequence; // StatusLine.message_sequence at the end of the scene without a refusal
    uint64_t replaced_message_count;
    // The executable runs the plans whose number among all that are offered, counted across the
    // scenes, is shard_index modulo shard_count; all plans of a scene that CX_LIMITS_SCENE names.
    uint32_t shard_index;
    uint32_t shard_count;
    uint64_t offered_plan_count;
    bool should_fail_known;
    uint64_t known_counts[sizeof(SWEEP_KNOWN_REFUSALS) / sizeof(SWEEP_KNOWN_REFUSALS[0])];
};

static Sweep sweep;

// What a test file defines. scene_end is called when the application of a run is destroyed.
static void scene_start(uint32_t scene);
static void scene_act(uint32_t scene);
static void scene_end(uint32_t scene);

static inline void sweep_add_container(const void *container) {
    ASSERT(sweep.container_count < SWEEP_CONTAINER_LIMIT);
    sweep.containers[sweep.container_count] = container;
    sweep.container_count += 1;
}

static inline void sweep_collect_containers() {
    sweep.container_count = 0;
    sweep_add_container(&app.frame_arena);
    sweep_add_container(&app.settings_arena);
    sweep_add_container(&app.ui.items);
    sweep_add_container(&app.ui.previous_items);
    sweep_add_container(&app.editing.clipboard_arena);
    sweep_add_container(&app.find_strip.clipboard_arena);
    sweep_add_container(&app.find_strip.replace_arena);
    sweep_add_container(&app.session.text_arena);
    sweep_add_container(&app.session.scratch);
    sweep_add_container(&app.session.restore_arena);
    sweep_add_container(&app.session.recovery_arena);
    for (Job &job : app.jobs.items) {
        sweep_add_container(&job.arena);
        sweep_add_container(&job.find_strip_result.arena);
        sweep_add_container(&job.project_git_result.hunks);
    }
    for (Tab &tab : app.tabs) {
        sweep_add_container(&tab.diff.hunks);
        sweep_add_container(&tab.diff.staged_hunks);
        sweep_add_container(&tab.diff.refine_hashes);
        sweep_add_container(&tab.diff.refine_hunks);
        sweep_add_container(&tab.hunk_details.arena);
        sweep_add_container(&tab.hunk_details.details);
    }
    for (Project &project : app.projects) {
        for (SidePanelTree &tree : project.side_panel.trees) {
            sweep_add_container(&tree.rows[0]);
            sweep_add_container(&tree.rows[1]);
            sweep_add_container(&tree.derived_children);
        }
    }
    for (ProjectGitRepository &repository : app.git_tables.repositories) {
        for (GitRepository &value : repository.values) sweep_add_container(&value.scratch);
    }
    for (ProjectGitBase &base : app.git_tables.bases) sweep_add_container(&base.arena);
    for (ProjectGitChangedList &list : app.git_tables.changed_lists) sweep_add_container(&list.arena);
    sweep_add_container(&app.git_tables.base_picker.arena);
    // Ascending by address, as memory_test_start takes them.
    for (uint32_t index = 1; index < sweep.container_count; index += 1) {
        const void *container = sweep.containers[index];
        uint32_t place = index;
        while (place > 0 && (uint64_t)sweep.containers[place - 1] > (uint64_t)container) {
            sweep.containers[place] = sweep.containers[place - 1];
            place -= 1;
        }
        sweep.containers[place] = container;
    }
}

static void *sweep_watchdog_run(void *) {
    for (;;) {
        usleep(200000);
        uint64_t start = sweep.step_start_nanoseconds.load();
        if (start == 0 || test_seconds_since(start) < SWEEP_STEP_SECONDS_LIMIT) continue;
        fprintf(stderr, "%s: a step has not come to rest for %.0f s: the application is stuck\n", sweep.scene_name,
                SWEEP_STEP_SECONDS_LIMIT);
        _exit(1);
    }
    return nullptr;
}

// With CX_LIMITS_TRACE: where a fault happened, since the run ends there.
static void sweep_fault_print(int32_t) {
    void *callers[32];
    backtrace_symbols_fd(callers, backtrace(callers, 32), 2);
    _exit(139);
}

static inline void sweep_tests_begin(uint32_t shard_index, uint32_t shard_count) {
    sweep.shard_index = shard_index;
    sweep.shard_count = shard_count;
    app_tests_begin();
    git_arena = arena_create(GIT_OUTPUT_ARENA_SIZE);
    String home = test_path(&files, "home");
    CHECK(mkdir(test_c_string(home), 0755) == 0);
    test_git_environment_set(home);
    sweep.containers = arena_allocate_array<const void *>(&git_arena, SWEEP_CONTAINER_LIMIT);
    ASSERT(sweep.containers != nullptr);
    sweep_collect_containers();
    CHECK(pthread_create(&sweep.watchdog, nullptr, sweep_watchdog_run, nullptr) == 0);
    sweep.messages = arena_allocate_array<SweepMessage>(&git_arena, SWEEP_MESSAGE_LIMIT);
    sweep.own_sites = arena_allocate_array<uint64_t>(&git_arena, SWEEP_SITE_CAPACITY);
    sweep.other_sites = arena_allocate_array<uint64_t>(&git_arena, SWEEP_SITE_CAPACITY);
    sweep.swept_sites = arena_allocate_array<uint64_t>(&git_arena, SWEEP_SITE_LIMIT);
    ASSERT(sweep.messages != nullptr && sweep.own_sites != nullptr && sweep.other_sites != nullptr &&
           sweep.swept_sites != nullptr);
    const char *soak = getenv("CX_SOAK");
    const char *trace = getenv("CX_LIMITS_TRACE");
    const char *plan = getenv("CX_LIMITS_PLAN");
    sweep.is_soak = soak != nullptr && soak[0] != 0;
    sweep.should_trace = trace != nullptr && trace[0] != 0;
    sweep.only_scene = getenv("CX_LIMITS_SCENE");
    sweep.only_plan = plan != nullptr && plan[0] != 0 ? atoll(plan) : -1;
    const char *first_plan = getenv("CX_LIMITS_FIRST_PLAN");
    sweep.first_plan = first_plan != nullptr ? (uint64_t)atoll(first_plan) : 0;
    const char *known = getenv("CX_LIMITS_KNOWN");
    sweep.should_fail_known = known != nullptr && known[0] != 0;
    const char *all_containers = getenv("CX_LIMITS_ALL_CONTAINERS");
    sweep.has_all_containers = all_containers != nullptr && all_containers[0] != 0;
    setvbuf(stdout, nullptr, _IOLBF, 0);
    if (sweep.should_trace) {
        signal(SIGSEGV, sweep_fault_print);
        signal(SIGBUS, sweep_fault_print);
    }
}

static inline void sweep_tests_end() {
    printf("%llu scenes, %llu runs with a refusal: after %llu the scene was not what it is without one, and a step said so; "
           "%llu did not come to the allocation they were to refuse\n",
           sweep.scene_count, sweep.plan_count, sweep.unreached_count, sweep.missed_plan_count);
    if (sweep.replaced_message_count > 0) {
        printf("after %llu of them the status line had more messages than without a refusal and showed none of them at the "
               "end of a step: a later message had replaced what was said\n",
               sweep.replaced_message_count);
    }
    for (uint32_t known = 0; known < sizeof(SWEEP_KNOWN_REFUSALS) / sizeof(SWEEP_KNOWN_REFUSALS[0]); known += 1) {
        if (sweep.known_counts[known] == 0) continue;
        printf("not held to a message, %llu times: a refusal in %s (%s)\n", sweep.known_counts[known],
               SWEEP_KNOWN_REFUSALS[known].function, SWEEP_KNOWN_REFUSALS[known].reason);
    }
    arena_destroy(&git_arena);
    test_files_end(&files);
}

// A file of the fixture: written now, and held to `original` after every run.
static inline String sweep_add_file(String directory, const char *name, const char *original) {
    ASSERT(sweep.file_count < SWEEP_FILE_LIMIT);
    SweepFile *file = &sweep.files[sweep.file_count];
    sweep.file_count += 1;
    file->path = path_in(directory, name);
    file->original = string_copy(string_from_c_string(original), &git_arena);
    file->saved = memory_reserve(SWEEP_SAVED_SIZE_LIMIT);
    CHECK(test_file_write(file->path, file->original));
    return file->path;
}

// A file that a scene makes: it does not exist before the scene and is removed after it.
static inline String sweep_add_new_file(String directory, const char *name) {
    String path = sweep_add_file(directory, name, "");
    sweep.files[sweep.file_count - 1].is_added = true;
    unlink(test_c_string(path));
    return path;
}

static inline uint32_t sweep_count_entries(String directory) {
    uint32_t count = 0;
    DIR *stream = opendir(test_c_string(directory));
    if (stream == nullptr) return 0;
    for (struct dirent *entry = readdir(stream); entry != nullptr; entry = readdir(stream)) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0 || strcmp(entry->d_name, ".git") == 0)
            continue;
        count += 1;
        if (entry->d_type == DT_DIR) {
            uint64_t used_size = git_arena.used_size;
            count += sweep_count_entries(path_in(directory, entry->d_name));
            arena_rewind(&git_arena, used_size);
        }
    }
    closedir(stream);
    return count;
}

// A directory of the fixture whose entries, at any depth, are counted now and after every run.
static inline void sweep_add_directory(String directory) {
    ASSERT(sweep.directory_count < APP_PROJECT_LIMIT);
    sweep.directories[sweep.directory_count] = directory;
    sweep.directory_entry_counts[sweep.directory_count] = sweep_count_entries(directory);
    sweep.directory_count += 1;
}

static inline String sweep_path(const char *name) {
    return path_in(files.directory, name);
}

static inline bool sweep_file_exists(String path) {
    return access(test_c_string(path), F_OK) == 0;
}

static inline bool sweep_file_is_original(const SweepFile *file) {
    return file->is_added ? !sweep_file_exists(file->path) : test_file_equals(file->path, file->original);
}

// Gives every file its original bytes again, removes what a scene added, and reports both to the
// application when one runs.
static inline void sweep_restore_files(bool should_report) {
    for (uint32_t index = 0; index < sweep.file_count; index += 1) {
        SweepFile *file = &sweep.files[index];
        file->is_written_by_scene = false;
        if (sweep_file_is_original(file)) continue;
        if (file->is_added) {
            CHECK(unlink(test_c_string(file->path)) == 0);
        } else {
            CHECK(test_file_write(file->path, file->original));
        }
        if (should_report) app_report_change(file->path);
    }
}

static inline uint32_t sweep_entry_count() {
    uint32_t count = 0;
    for (uint32_t index = 0; index < sweep.directory_count; index += 1)
        count += sweep_count_entries(sweep.directories[index]);
    return count;
}

static inline uint32_t sweep_original_entry_count() {
    uint32_t count = 0;
    for (uint32_t index = 0; index < sweep.directory_count; index += 1) count += sweep.directory_entry_counts[index];
    return count;
}

static inline void sweep_mix(uint64_t *hash, const void *bytes, uint64_t size) {
    for (uint64_t index = 0; index < size; index += 1) *hash = (*hash ^ ((const uint8_t *)bytes)[index]) * 0x100000001b3ull;
}

static inline void sweep_mix_number(uint64_t *hash, uint64_t number) {
    sweep_mix(hash, &number, sizeof(number));
}

// After the scene without a refusal: what it left in the files is what a later run may leave.
static inline void sweep_note_saved_files() {
    for (uint32_t index = 0; index < sweep.file_count; index += 1) {
        SweepFile *file = &sweep.files[index];
        file->is_saved = false;
        if (sweep_file_is_original(file)) continue;
        uint64_t used_size = git_arena.used_size;
        String content = {};
        test_file_read(file->path, &git_arena, &content);
        CHECK(content.data != nullptr && content.size <= SWEEP_SAVED_SIZE_LIMIT);
        if (content.data != nullptr && content.size <= SWEEP_SAVED_SIZE_LIMIT) {
            memcpy(file->saved, content.data, content.size);
            file->saved_size = content.size;
            file->is_saved = true;
        }
        arena_rewind(&git_arena, used_size);
    }
    sweep.added_entry_count = sweep_entry_count() - sweep_original_entry_count();
}

static inline void sweep_check_files() {
    for (uint32_t index = 0; index < sweep.file_count; index += 1) {
        const SweepFile *file = &sweep.files[index];
        if (file->is_written_by_scene || sweep_file_is_original(file)) continue;
        if (file->is_saved && test_file_equals(file->path, {file->saved, file->saved_size})) continue;
        // What a save was asked to write is what the document held, which after a refusal may be
        // less than the scene typed.
        uint32_t document_index = app_document_find(&app, file->path);
        bool is_document = false;
        if (document_index != INVALID_INDEX && app.documents[document_index].is_loaded) {
            uint64_t used_size = git_arena.used_size;
            is_document = test_file_equals(file->path, document_bytes(&app.documents[document_index].document, &git_arena));
            arena_rewind(&git_arena, used_size);
        }
        if (is_document) continue;
        uint64_t used_size = git_arena.used_size;
        String content = {};
        test_file_read(file->path, &git_arena, &content);
        uint64_t hash = 0xcbf29ce484222325ull;
        sweep_mix(&hash, content.data, content.size);
        arena_rewind(&git_arena, used_size);
        bool is_asked = false;
        for (uint32_t asked = 0; asked < sweep.asked_count; asked += 1)
            is_asked = is_asked || sweep.asked_hashes[asked] == hash;
        if (content.data != nullptr && is_asked) continue;
        fprintf(stderr, "%s: the file %s holds neither its old bytes nor what a save was asked to write\n", sweep.scene_name,
                test_c_string(file->path));
        CHECK(false);
    }
    uint32_t entry_count = sweep_entry_count();
    uint32_t original_count = sweep_original_entry_count();
    if (entry_count < original_count || entry_count > original_count + sweep.added_entry_count) {
        fprintf(stderr, "%s: the directories of the fixture have %u entries instead of %u to %u\n", sweep.scene_name,
                entry_count, original_count, original_count + sweep.added_entry_count);
        CHECK(false);
    }
}

// The fixture of every sweep: the project "alpha", a repository whose work tree differs from its
// HEAD in a file with hunks and in added, modified and removed files of three directories, with a
// branch and a tag beside main; and the project "beta", a directory in no repository.
#define SWEEP_SOURCE_BASE                                                                                                   \
    "#include <cstdint>\n\nstatic uint32_t count_lines(const char *text) {\n    uint32_t count = 0;\n"                      \
    "    for (; *text != 0; text += 1) count += *text == '\\n';\n    return count;\n}\n\n"                                  \
    "int main() {\n    return (int)count_lines(\"one\\ntwo\\n\");\n}\n"
#define SWEEP_SOURCE_TEXT                                                                                                   \
    "#include <cstdint>\n#include <cstring>\n\nstatic uint32_t count_lines(const char *text) {\n    uint32_t line_count = " \
    "0;\n"                                                                                                                  \
    "    for (; *text != 0; text += 1) line_count += *text == '\\n';\n    return line_count;\n}\n\n"                        \
    "int main() {\n}\n"

static inline void sweep_fixture_create() {
    String alpha = repository_create("alpha", "");
    String beta = sweep_path("beta");
    CHECK(mkdir(test_c_string(beta), 0755) == 0 && mkdir(test_c_string(path_in(beta, "data")), 0755) == 0);
    sweep.projects[0] = alpha;
    sweep.projects[1] = beta;
    write_file(alpha, "main.cpp", SWEEP_SOURCE_BASE);
    sweep_add_file(alpha, "notes.txt", "notes\nabout the project\nand its files\n");
    sweep.probe_path = sweep_add_file(alpha, "probe.txt", "probe\n");
    sweep_add_file(
        alpha, "unicode.txt",
        "\xE6\xBC\xA2\xE5\xAD\x97\xE3\x81\x8B\xE3\x81\xAA \xCE\xB1\xCE\xB2\xCE\xB3 \xD0\x96\xD0\xB4 "
        "e\xCC\x81 \xF0\x9F\x99\x82 \xF0\x9F\x91\x8D\xF0\x9F\x8F\xBD \xEA\xB0\x80\xEB\x82\x98 \xE2\x88\x91\xE2\x88\x9E\n"
        "\xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D \xE0\xA4\x95\xE0\xA5\x8D\xE0\xA4\xB7 \xE2\x86\x92\xE2\x87\x92 "
        "\xC3\xA4\xC3\xB6\xC3\xBC\xC3\x9F \xFF\xFE \x01\n");
    StringBuilder text = string_builder_create(1 << 16, &git_arena);
    for (uint32_t line = 0; line < 300; line += 1) {
        string_builder_append(&text, string_literal("line "));
        string_builder_append_uint64(&text, line + 1);
        string_builder_append(
            &text, string_literal(": the quick brown fox jumps over the lazy dog, and the dog, being lazy, lets it; "
                                  "so the fox jumps again and again until the row has to wrap\n"));
        string_builder_append_byte(&text, 0);
        text.size -= 1;
    }
    sweep_add_file(alpha, "long.txt", (const char *)text.data);
    const char *directories[3] = {"src", "src/text", "src/view"};
    for (const char *directory : directories) {
        CHECK(mkdir(test_c_string(path_in(alpha, directory)), 0755) == 0);
        for (uint32_t index = 0; index < 16; index += 1) {
            char name[64];
            snprintf(name, sizeof(name), "%s/part_%02u.cpp", directory, index);
            write_file(alpha, name, "// a part\nint part() {\n    return 1;\n}\n");
        }
    }
    sweep_add_file(beta, "readme.txt", "read me\n");
    sweep_add_file(beta, "script.py", "import sys\n\ndef main():\n    return 0\n");
    sweep_add_file(beta, "data/one.txt", "one\n");
    commit_all(alpha, "first");
    git(alpha, "git branch other && git tag v1");
    write_file(alpha, "extra.txt", "extra\n");
    commit_all(alpha, "second");
    // The work tree against HEAD: a file with hunks, files that are modified, removed and added.
    sweep_add_file(alpha, "main.cpp", SWEEP_SOURCE_TEXT);
    sweep_add_file(alpha, "src/part_03.cpp", "// a part\nint part() {\n    return 3;\n}\n");
    sweep_add_file(alpha, "src/text/part_07.cpp", "// a part, modified\nint part() {\n    return 1;\n}\n");
    CHECK(unlink(test_c_string(path_in(alpha, "src/view/part_02.cpp"))) == 0);
    sweep_add_file(alpha, "src/view/added.cpp", "int added;\n");
    sweep_add_directory(alpha);
    sweep_add_directory(beta);
}

// What a scene has come to: the state of the application as the user sees it, and the files.
static inline uint64_t sweep_outcome() {
    uint64_t hash = 0xcbf29ce484222325ull;
    sweep_mix_number(&hash, app.should_quit ? 1 : 0);
    sweep_mix_number(&hash, app.project_count);
    for (uint32_t position = 0; position < app.project_count; position += 1) {
        uint32_t project_index = app.project_order[position];
        const Project *project = &app.projects[project_index];
        sweep_mix_number(&hash, project_index == app.active_project_index ? 1 : 0);
        sweep_mix(&hash, project->path, project->path_size);
        sweep_mix_number(&hash, project->tab_count);
        sweep_mix_number(&hash, project->tab_count > 0 ? project->active_tab_position : 0);
        sweep_mix_number(&hash, (uint64_t)project->git.base_choice.kind);
        sweep_mix(&hash, project->git.base_choice.ref_name, project->git.base_choice.ref_name_size);
        const SidePanelTree *tree = &project->side_panel.trees[(uint32_t)project->side_panel.shown_tree];
        sweep_mix_number(&hash, (uint64_t)project->side_panel.shown_tree);
        sweep_mix_number(&hash, tree->is_created ? tree->rows[tree->shown_list].count : 0);
        for (uint32_t tab_position = 0; tab_position < project->tab_count; tab_position += 1) {
            const Tab *tab = &app.tabs[project->tab_indices[tab_position]];
            const AppDocument *entry = &app.documents[tab->document_index];
            String name = app_document_name(&app, tab->document_index);
            sweep_mix(&hash, name.data, name.size);
            sweep_mix_number(&hash, entry->is_loaded ? 1 : 0);
            if (!entry->is_loaded) continue;
            sweep_mix_number(&hash, app_document_is_unsaved(&app, tab->document_index) ? 1 : 0);
            uint64_t used_size = git_arena.used_size;
            String bytes = document_bytes(&entry->document, &git_arena);
            sweep_mix(&hash, bytes.data, bytes.size);
            arena_rewind(&git_arena, used_size);
            sweep_mix_number(&hash, tab->view.selections.count);
            sweep_mix_number(&hash, tab->view.main_selection_index);
            for (uint64_t index = 0; index < tab->view.selections.count; index += 1) {
                sweep_mix_number(&hash, tab->view.selections.items[index].anchor_offset);
                sweep_mix_number(&hash, tab->view.selections.items[index].caret_offset);
            }
            sweep_mix_number(&hash, (uint64_t)tab->diff.base_kind);
            sweep_mix_number(&hash, tab->diff.has_hunks ? tab->diff.hunks.count : UINT64_MAX);
        }
    }
    sweep_mix_number(&hash, (uint64_t)app.focus);
    sweep_mix_number(&hash, app.question.is_open ? 1 : 0);
    sweep_mix_number(&hash, app.settings.should_wrap_lines ? 1 : 0);
    sweep_mix_number(&hash, app.is_side_panel_visible ? 1 : 0);
    sweep_mix(&hash, app.theme.colors, sizeof(app.theme.colors));
    sweep_mix(&hash, app.theme.token_colors, sizeof(app.theme.token_colors));
    sweep_mix(&hash, app.theme.token_styles, sizeof(app.theme.token_styles));
    sweep_mix_number(&hash, (uint64_t)(app_font_size(&app) * 16.0f));
    for (uint32_t index = 0; index < sweep.file_count; index += 1) {
        uint64_t used_size = git_arena.used_size;
        String content = {};
        test_file_read(sweep.files[index].path, &git_arena, &content);
        sweep_mix_number(&hash, content.data != nullptr ? content.size : UINT64_MAX);
        if (content.data != nullptr) sweep_mix(&hash, content.data, content.size);
        arena_rewind(&git_arena, used_size);
    }
    sweep_mix_number(&hash, sweep_entry_count());
    return hash;
}

static inline void sweep_note_text(String text, MessageKind kind) {
    if (text.size == 0) return;
    uint32_t index = 0;
    while (index < sweep.message_count &&
           !string_equals({sweep.messages[index].text, sweep.messages[index].text_size}, text)) {
        index += 1;
    }
    if (index == sweep.message_count) {
        if (sweep.message_count == SWEEP_MESSAGE_LIMIT) return;
        SweepMessage *message = &sweep.messages[sweep.message_count];
        sweep.message_count += 1;
        memcpy(message->text, text.data, text.size);
        message->text_size = (uint32_t)text.size;
        message->kind = kind;
        message->is_of_count_run = sweep.mode == SweepMode::Count;
    }
    if (!sweep.messages[index].is_of_count_run) sweep.has_new_message = true;
}

// What the application says after a step: the message of the status line, and the item with
// which project_git says why a tab has no diff.
static inline void sweep_note_message() {
    String text = status_line_message(&app);
    if (sweep.should_trace && sweep.mode != SweepMode::Count) {
        fprintf(stderr, "    outcome %016llx, the status line says \"%.*s\"\n", sweep_outcome(), (int)text.size,
                (const char *)text.data);
    }
    sweep_note_text(text, app.status_line.message_kind);
    for (uint32_t index = 0; index < app.status_line.item_count; index += 1) {
        String item = {app.status_line.items[index].text, app.status_line.items[index].text_size};
        if (string_starts_with(item, string_literal("no diff"))) sweep_note_text(item, MessageKind::Warning);
    }
    // The base picker says in its bottom row why it lists no refs, or not all of them.
    const ProjectGitBasePicker *picker = &app.git_tables.base_picker;
    if (picker->is_open && !picker->is_listing && !picker->is_list_wanted && picker->list_result != GitResult::Ok) {
        uint8_t bytes[STATUS_ITEM_SIZE_LIMIT];
        StringBuilder note = {bytes, 0, STATUS_ITEM_SIZE_LIMIT, false};
        if (picker->list_result == GitResult::LimitExceeded) {
            string_builder_append(&note, string_literal("more refs left out"));
        } else {
            string_builder_append(&note, string_literal("no refs: "));
            git_result_append_message(&note, picker->list_result);
        }
        sweep_note_text(string_builder_string(&note), MessageKind::Warning);
    }
}

static inline void sweep_arm() {
    ASSERT(!sweep.is_armed);
    sweep.is_armed = true;
    sweep.plan.containers = sweep.containers;
    sweep.plan.container_count = sweep.has_all_containers ? 0 : sweep.container_count;
    memory_test_start(&sweep.plan);
    memory_test_set_own_thread_exempt(true);
}

static inline void sweep_disarm() {
    if (!sweep.is_armed) return;
    sweep.is_armed = false;
    memory_test_stop();
    memory_test_read_counts(&sweep.own, &sweep.others);
}

// For a run that fails: what it refused first.
static inline void sweep_print_refusal() {
    const void *callers[MEMORY_TEST_REFUSAL_CALLER_LIMIT];
    uint32_t caller_count = memory_test_read_first_refusal(callers, MEMORY_TEST_REFUSAL_CALLER_LIMIT);
    fprintf(stderr, "    %s; the first refusal, from the allocation outwards:\n", sweep.plan_text);
    for (uint32_t index = 1; index < caller_count; index += 1) {
        Dl_info info = {};
        if (dladdr(callers[index], &info) != 0 && info.dli_sname != nullptr) fprintf(stderr, "        %s\n", info.dli_sname);
    }
}

// Whether the function of a known refusal is among the callers of the first allocation this run refused.
static inline bool sweep_refusal_is_known() {
    const void *callers[MEMORY_TEST_REFUSAL_CALLER_LIMIT];
    uint32_t caller_count = memory_test_read_first_refusal(callers, MEMORY_TEST_REFUSAL_CALLER_LIMIT);
    for (uint32_t index = 0; index < caller_count && !sweep.should_fail_known; index += 1) {
        Dl_info info = {};
        if (dladdr(callers[index], &info) == 0 || info.dli_sname == nullptr) continue;
        for (uint32_t known = 0; known < sizeof(SWEEP_KNOWN_REFUSALS) / sizeof(SWEEP_KNOWN_REFUSALS[0]); known += 1) {
            if (strstr(info.dli_sname, SWEEP_KNOWN_REFUSALS[known].function) == nullptr) continue;
            sweep.known_counts[known] += 1;
            return true;
        }
    }
    return false;
}

static inline void sweep_begin_step() {
    for (uint32_t document_index = 0; document_index < APP_DOCUMENT_LIMIT; document_index += 1) {
        const AppDocument *entry = &app.documents[document_index];
        if (!entry->is_used || !entry->is_loaded) continue;
        uint64_t used_size = git_arena.used_size;
        String bytes = document_bytes(&entry->document, &git_arena);
        uint64_t hash = 0xcbf29ce484222325ull;
        sweep_mix(&hash, bytes.data, bytes.size);
        arena_rewind(&git_arena, used_size);
        uint32_t index = 0;
        while (index < sweep.asked_count && sweep.asked_hashes[index] != hash) index += 1;
        if (index == sweep.asked_count && sweep.asked_count < SWEEP_ASKED_LIMIT) {
            sweep.asked_hashes[sweep.asked_count] = hash;
            sweep.asked_count += 1;
        }
    }
    memory_test_set_own_thread_exempt(false);
    sweep.step_start_nanoseconds.store(time_now_nanoseconds());
}

static inline void sweep_end_step() {
    sweep.step_start_nanoseconds.store(0);
    memory_test_set_own_thread_exempt(true);
    sweep_note_message();
}

// Runs the steps of a script (app/script.h), one after the other, with the allocations of the
// application counted, and notes the message each leaves. A step that fails is a failure of the
// test unless the run refuses an allocation; the steps behind it are run all the same.
static inline bool act(const char *script) {
    bool is_run = true;
    String rest = string_from_c_string(script);
    while (rest.size > 0 && !app.should_quit) {
        uint64_t line_size = 0;
        while (line_size < rest.size && rest.data[line_size] != '\n') line_size += 1;
        String line = {rest.data, line_size};
        rest = {rest.data + minimum(line_size + 1, rest.size), rest.size - minimum(line_size + 1, rest.size)};
        if (line.size == 0) continue;
        uint8_t message_bytes[512];
        StringBuilder message = {message_bytes, 0, sizeof(message_bytes), false};
        if (sweep.should_trace && sweep.mode != SweepMode::Count)
            fprintf(stderr, "  %.*s\n", (int)line.size, (const char *)line.data);
        sweep_begin_step();
        bool is_step_run = script_run_step(&app, line, &message);
        sweep_end_step();
        if (is_step_run) continue;
        is_run = false;
        sweep.failed_step_count += 1;
        if (sweep.mode == SweepMode::Refuse) continue;
        fprintf(stderr, "%s: step \"%.*s\" failed: %.*s\n", sweep.scene_name, (int)line.size, (const char *)line.data,
                (int)message.size, (const char *)message.data);
        CHECK(false);
    }
    return is_run;
}

// Opens a path as the command line and the system do, and waits for its load.
static inline bool act_open(String path) {
    sweep_begin_step();
    bool is_open = app_open_path(&app, path);
    sweep_end_step();
    act("wait");
    return is_open;
}

// One frame with an event that no step of a script makes, and the frames until the application
// is idle.
static inline void act_event(const PlatformEvent *event) {
    sweep_begin_step();
    if (app_event_capacity(&app) == 0) app_run_frame(&app, nullptr, 0);
    app_run_frame(&app, event, 1);
    if (!app.should_quit) app_run_until_idle(&app);
    sweep_end_step();
}

// Writes a file as another program does and tells the application's watches.
static inline void act_write_file(String path, const char *content) {
    for (uint32_t index = 0; index < sweep.file_count; index += 1) {
        if (string_equals(sweep.files[index].path, path)) sweep.files[index].is_written_by_scene = true;
    }
    CHECK(test_file_write(path, string_from_c_string(content)));
    app_report_change(path);
    sweep_begin_step();
    app_run_platform_frame(0.0);
    app_run_until_idle(&app);
    sweep_end_step();
}

// Starts the application for a scene: as its first start, or as the next start of the same user
// (`is_next_start`), which restores the session. With `is_armed` the allocations of the start are
// counted too.
static inline void sweep_start(const String *paths, uint32_t path_count, bool is_next_start, bool is_armed) {
    if (!is_next_start) app_forget_last_run();
    app_require_test_user_directory();
    PlatformOptions platform_options = {};
    platform_options.is_headless = true;
    platform_options.headless_width = 1000;
    platform_options.headless_height = 600;
    platform_options.headless_scale_factor = 1.0f;
    CHECK(platform_create(&platform_options));
    static AppOptions options;
    options = {};
    options.is_headless = true;
    options.headless_width = 1000;
    options.headless_height = 600;
    options.headless_scale_factor = 1.0f;
    for (uint32_t index = 0; index < path_count; index += 1) options.paths[index] = paths[index];
    options.path_count = path_count;
    if (is_armed) {
        sweep.is_start_swept = true;
        sweep_arm();
        memory_test_set_own_thread_exempt(false);
    }
    sweep.step_start_nanoseconds.store(time_now_nanoseconds());
    app_create(&app, &options);
    app_run_until_idle(&app);
    sweep.step_start_nanoseconds.store(0);
    if (is_armed) memory_test_set_own_thread_exempt(true);
    sweep_note_message();
}

// Every tab belongs to a project that lists it and to a document that counts it, no job is
// unfinished, no event waits and the frame arena is empty.
static inline void sweep_check_application() {
    static uint32_t tab_counts[APP_DOCUMENT_LIMIT];
    memset(tab_counts, 0, sizeof(tab_counts));
    uint32_t used_tab_count = 0;
    for (uint32_t tab_index = 0; tab_index < APP_TAB_LIMIT; tab_index += 1) {
        const Tab *tab = &app.tabs[tab_index];
        if (!tab->is_used) continue;
        used_tab_count += 1;
        CHECK(tab->project_index < APP_PROJECT_LIMIT && app.projects[tab->project_index].is_used);
        CHECK(tab->document_index < APP_DOCUMENT_LIMIT && app.documents[tab->document_index].is_used);
        tab_counts[tab->document_index] += 1;
    }
    uint32_t used_project_count = 0;
    uint32_t listed_tab_count = 0;
    for (uint32_t project_index = 0; project_index < APP_PROJECT_LIMIT; project_index += 1) {
        const Project *project = &app.projects[project_index];
        if (!project->is_used) continue;
        used_project_count += 1;
        listed_tab_count += project->tab_count;
        CHECK(project->tab_count == 0 || project->active_tab_position < project->tab_count);
        for (uint32_t position = 0; position < project->tab_count; position += 1) {
            const Tab *tab = &app.tabs[project->tab_indices[position]];
            CHECK(tab->is_used && tab->project_index == project_index);
        }
    }
    CHECK(used_project_count == app.project_count && listed_tab_count == used_tab_count);
    CHECK((app.project_count == 0) == (app.active_project_index == INVALID_INDEX));
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT; index += 1) {
        const AppDocument *entry = &app.documents[index];
        CHECK(entry->is_used || tab_counts[index] == 0);
        if (!entry->is_used) continue;
        CHECK(entry->tab_count == tab_counts[index] && (entry->tab_count > 0 || entry->is_closing));
        CHECK(entry->job_count == 0 && entry->load_job_index == INVALID_INDEX && entry->save_job_index == INVALID_INDEX);
    }
    CHECK(app.jobs.started_count == 0 && job_queue_unfinished_count(&app.jobs.queue) == 0);
    CHECK(app.waiting_events.count == 0 && !app.is_input_held);
    CHECK(app.frame_arena.used_size == 0);
}

// Brings the application back to where a scene starts: every question answered with the button
// that loses nothing on disk, every popup and strip closed, every tab closed without a save, the
// files as they were.
static inline void sweep_reset() {
    const char *labels[] = {"Discard", "Cancel", "Later"};
    for (uint32_t round = 0; round < 2 * APP_TAB_LIMIT; round += 1) {
        run("wait");
        if (app.question.is_open) {
            bool is_answered = false;
            for (const char *label : labels) is_answered = is_answered || question_answer(&app, string_from_c_string(label));
            if (!is_answered) run("key Escape");
            continue;
        }
        if (app.focus != Focus::EditorArea) {
            run("key Escape");
            if (app.focus != Focus::EditorArea) app.focus = Focus::EditorArea;
            continue;
        }
        uint32_t tab_index = 0;
        while (tab_index < APP_TAB_LIMIT && !app.tabs[tab_index].is_used) tab_index += 1;
        if (tab_index == APP_TAB_LIMIT) break;
        tab_close(&app, tab_index);
    }
    sweep_restore_files(true);
    run("wait");
    for (uint32_t position = app.project_count; position > 0; position -= 1) {
        String path = project_path(&app, app.project_order[position - 1]);
        bool is_of_fixture = string_equals(path, sweep.projects[0]) || string_equals(path, sweep.projects[1]);
        if (!is_of_fixture) project_close(&app, app.project_order[position - 1]);
    }
    for (String project : sweep.projects) {
        if (project_find_containing(&app, project) == INVALID_INDEX) CHECK(app_open_path(&app, project));
    }
    // A repository that could not be read and files that could not be listed stay so until
    // something changes; the pointer stays where a scene left it.
    for (uint32_t position = 0; position < app.project_count; position += 1) {
        project_git_request_check(&app, app.project_order[position]);
        app_report_directory_change(project_path(&app, app.project_order[position]), true);
    }
    run("wait\nkey Command+1\nmove 620 300\nwait");
    // Every directory of both trees goes back to the state it starts in. A list of rows that
    // was cut stays as it is until a directory is expanded or collapsed or the files change, as
    // the list of a tree with too many rows does, and a list that a refusal cut to no row at all
    // has no directory to press: both trees of every project are told that their rows are those
    // of other directories.
    for (uint32_t position = 0; position < app.project_count; position += 1) {
        Project *project = &app.projects[app.project_order[position]];
        for (SidePanelTree &tree : project->side_panel.trees) {
            SidePanelPathSet *set = &tree.toggled;
            for (uint64_t index = 0; index < set->paths.count; index += 1) {
                const SidePanelPath *path = &set->paths.items[index];
                if (!path->is_removed) side_panel_path_set_remove(set, {set->text.items + path->text_offset, path->size});
            }
            tree.shown_change_count = set->change_count - 1;
        }
        ProjectGitBaseChoice head = {};
        head.kind = ProjectGitBaseKind::Head;
        project_git_set_base_choice(&app, app.project_order[position], &head);
    }
    app.is_draw_needed = true;
    run("wait");
    status_line_set_message(&app, MessageKind::Information, {});
    bool has_tab = false;
    for (uint32_t tab_index = 0; tab_index < APP_TAB_LIMIT; tab_index += 1) has_tab = has_tab || app.tabs[tab_index].is_used;
    CHECK(!has_tab && !app.question.is_open && app.focus == Focus::EditorArea && app.closing.kind == ClosingKind::None);
    CHECK(used_document_count() == 0);
}

// A character typed into the probe file arrives there with a save.
static inline void sweep_probe() {
    CHECK(app_open_path(&app, sweep.probe_path));
    CHECK(run("wait\nkey Command+Up\ntext +\nkey Command+S\nwait") && message_is("saved probe.txt"));
    CHECK(test_file_equals(sweep.probe_path, string_literal("+probe\n")));
    CHECK(run("key Command+W\nwait") && used_document_count() == 0);
    sweep_restore_files(true);
    run("wait");
}

// One run of a scene: with `plan` armed, then the checks, and after a refusal the scene again.
// Returns the outcome of the run.
static inline uint64_t sweep_run(uint32_t scene, SweepMode mode, const MemoryTest *plan) {
    sweep.mode = mode;
    sweep.plan = *plan;
    sweep.has_new_message = false;
    sweep.failed_step_count = 0;
    sweep.asked_count = 0;
    sweep.should_arm_end = false;
    sweep.is_start_swept = false;
    sweep_restore_files(false);
    scene_start(scene);
    if (!sweep.is_armed) sweep_arm();
    scene_act(scene);
    if (!app.should_quit) act("wait");
    // A scene that quits is counted to the end of the application; one that a refusal kept from
    // quitting is acted again like every other.
    if (!sweep.should_arm_end || !app.should_quit) sweep_disarm();

    uint64_t outcome = sweep_outcome();
    if (mode == SweepMode::Count) {
        sweep.counted_message_sequence = app.status_line.message_sequence;
        sweep_note_saved_files();
        // CX_FRAME_DIRECTORY: what the scene has come to, for looking at.
        if (!string_equals(frame_directory, files.directory) && !app.should_quit) save_frame(sweep.scene_name);
    } else if (outcome != sweep.outcome) {
        sweep.unreached_count += 1;
        // The status line shows one message: a warning that a later one of the same weight
        // replaced before the step ended was written, and nobody saw it.
        bool is_message_replaced =
            !sweep.has_new_message && app.status_line.message_sequence > sweep.counted_message_sequence;
        if (is_message_replaced) sweep.replaced_message_count += 1;
        if (!sweep.has_new_message && !is_message_replaced && !sweep_refusal_is_known()) {
            fprintf(stderr, "%s: the outcome is another one, and no step left a message\n", sweep.scene_name);
            sweep_print_refusal();
            CHECK(false);
        }
    }
    sweep_check_files();
    if (!app.should_quit) {
        sweep_check_application();
        if (mode == SweepMode::Refuse) {
            sweep_reset();
            sweep.mode = SweepMode::Verify;
            if (!sweep.is_start_swept) {
                sweep.has_new_message = false;
                scene_act(scene);
                if (!app.should_quit) act("wait");
                bool is_reached_again = sweep_outcome() == sweep.outcome;
                if ((!is_reached_again || sweep.has_new_message) && !sweep_refusal_is_known()) {
                    fprintf(stderr, "%s: acted again after the refusal, the outcome is %s, the status line says \"%.*s\"\n",
                            sweep.scene_name, is_reached_again ? "the same" : "another one",
                            (int)status_line_message(&app).size, (const char *)status_line_message(&app).data);
                    CHECK(false);
                }
                sweep_check_files();
            }
            if (!app.should_quit) {
                sweep_check_application();
                sweep_reset();
                sweep_probe();
            }
            sweep.mode = SweepMode::Refuse;
        }
    }
    if (sweep.is_armed) memory_test_set_own_thread_exempt(false);
    sweep.step_start_nanoseconds.store(time_now_nanoseconds());
    app_destroy(&app);
    sweep.step_start_nanoseconds.store(0);
    sweep_disarm();
    test_platform_destroy();
    sweep_check_files();
    scene_end(scene);
    return outcome;
}

static inline bool sweep_site_is_swept(uint64_t site) {
    for (uint32_t index = 0; index < sweep.swept_site_count; index += 1) {
        if (sweep.swept_sites[index] == site) return true;
    }
    return false;
}

// The sites of a count run that no scene has swept, in the order of their first allocation; all
// sites of the scene with CX_SOAK. Marks them as swept.
static inline uint32_t sweep_take_sites(const uint64_t *sites, uint64_t count, uint64_t *taken, uint32_t capacity) {
    uint32_t taken_count = 0;
    uint32_t first_new = sweep.swept_site_count;
    for (uint64_t number = 0; number < minimum(count, SWEEP_SITE_CAPACITY); number += 1) {
        bool is_known = false;
        for (uint32_t index = 0; index < taken_count && !is_known; index += 1) is_known = taken[index] == sites[number];
        for (uint32_t index = 0; index < first_new && !is_known && !sweep.is_soak; index += 1) {
            is_known = sweep.swept_sites[index] == sites[number];
        }
        if (is_known || taken_count == capacity) continue;
        taken[taken_count] = sites[number];
        taken_count += 1;
        if (!sweep_site_is_swept(sites[number]) && sweep.swept_site_count < SWEEP_SITE_LIMIT) {
            sweep.swept_sites[sweep.swept_site_count] = sites[number];
            sweep.swept_site_count += 1;
        }
    }
    return taken_count;
}

enum struct SweepPlanKind : uint8_t {
    FirstAtSite,
    EveryAtSite,
    FirstOfJobAtSite,
    EveryOfJobAtSite,
    Number,
    NumberOfJob,
};

static const char *const SWEEP_PLAN_NAMES[] = {
    "the first allocation at site",
    "every allocation at site",
    "the first allocation of a job at site",
    "every allocation of a job at site",
    "allocation",
    "allocation of a job",
};

// `which`: the index of the site among those the scene takes, or the number of the allocation.
struct SweepPlan {
    SweepPlanKind kind;
    uint64_t which;
};

constexpr uint32_t SWEEP_PLAN_LIMIT = 1 << 20;

// Whether the plan with this number in its scene is one of this executable's.
static inline bool sweep_plan_is_taken(uint64_t number, const SweepPlan *scene_plan) {
    if ((sweep.only_plan >= 0 && (uint64_t)sweep.only_plan != number) || number < sweep.first_plan) return false;
    uint64_t offered = sweep.offered_plan_count;
    sweep.offered_plan_count += 1;
    bool is_scene_named = sweep.only_scene != nullptr && sweep.only_scene[0] != 0;
    uint64_t stride = sweep.is_soak ? 1 : (memory_is_guarded() ? SWEEP_GUARDED_STRIDE : 1) * SWEEP_SLOW_BUILD_STRIDE;
    uint64_t share_count = sweep.shard_count * stride;
    if (!is_scene_named && offered % share_count != sweep.shard_index) return false;
    snprintf(sweep.plan_text, sizeof(sweep.plan_text), "plan %llu: %s %llu", number,
             SWEEP_PLAN_NAMES[(uint32_t)scene_plan->kind], scene_plan->which);
    if (sweep.should_trace) fprintf(stderr, "%s: %s\n", sweep.scene_name, sweep.plan_text);
    return true;
}

// After a run with a refusal: whether the run came to what it was to refuse, and whether the
// application tried the same again without end.
static inline void sweep_check_refusals(const MemoryTest *plan) {
    sweep.plan_count += 1;
    bool is_own = plan->own.refused_count != 0;
    const MemoryTestSequence *sequence = is_own ? &plan->own : &plan->others;
    uint64_t refusal_count = is_own ? sweep.own.refusal_count : sweep.others.refusal_count;
    if (refusal_count == 0) sweep.missed_plan_count += 1;
    // All of SWEEP_EVERY_COUNT refusals were used up at a site the scene comes to a few times:
    // what failed was tried again and again, with nothing in between that could have helped.
    if (sequence->refused_site == 0 || sequence->refused_count != SWEEP_EVERY_COUNT || refusal_count < SWEEP_EVERY_COUNT)
        return;
    const uint64_t *sites = is_own ? sweep.own_sites : sweep.other_sites;
    uint64_t site_count =
        minimum(is_own ? sweep.counted_own.allocation_count : sweep.counted_others.allocation_count, SWEEP_SITE_CAPACITY);
    uint64_t usual_count = 0;
    for (uint64_t index = 0; index < site_count; index += 1) usual_count += sites[index] == sequence->refused_site ? 1 : 0;
    if (usual_count >= SWEEP_EVERY_COUNT / 4 || sweep_refusal_is_known()) return;
    fprintf(
        stderr,
        "%s: an allocation that the scene makes %llu times was refused %llu times: what fails is tried again without end\n",
        sweep.scene_name, usual_count, refusal_count);
    sweep_print_refusal();
    CHECK(false);
}

// Sweeps one scene and prints how many allocations it has and how many runs refused one.
static inline void sweep_scene(uint32_t scene, const char *name) {
    if (sweep.only_scene != nullptr && sweep.only_scene[0] != 0 && strcmp(sweep.only_scene, name) != 0) return;
    uint64_t start = time_now_nanoseconds();
    sweep.scene_name = name;
    sweep.scene_count += 1;
    for (uint32_t index = 0; index < sweep.message_count;) {
        // Messages are told apart per scene.
        sweep.messages[index] = sweep.messages[sweep.message_count - 1];
        sweep.message_count -= 1;
    }

    MemoryTest count_plan = {};
    count_plan.site_depth = SWEEP_SITE_DEPTH;
    count_plan.own.sites = sweep.own_sites;
    count_plan.own.site_capacity = SWEEP_SITE_CAPACITY;
    count_plan.others.sites = sweep.other_sites;
    count_plan.others.site_capacity = SWEEP_SITE_CAPACITY;
    MemoryTest plan = {};
    plan.site_depth = SWEEP_SITE_DEPTH;
    plan.should_print_refusals = sweep.should_trace;

    static uint64_t own_sites[SWEEP_SITE_LIMIT];
    static uint64_t other_sites[SWEEP_SITE_LIMIT];
    static SweepPlan scene_plans[SWEEP_PLAN_LIMIT];
    uint32_t own_site_count = 0;
    uint32_t other_site_count = 0;
    uint64_t scene_plan_count = 0;
    MemoryTestCounts own = {};
    MemoryTestCounts others = {};
    uint64_t first_outcome = 0;
    uint64_t plans_before = sweep.plan_count;
    uint64_t missed_before = sweep.missed_plan_count;
    // Every run of the scene is started by the one call below, so that an allocation has the same
    // callers in each of them, however few it has: a site is told by its nearest callers, and
    // those of an allocation that the start of the application makes reach up to here.
    for (uint64_t run = 0; run < 2 + scene_plan_count; run += 1) {
        const MemoryTest *run_plan = &count_plan;
        if (run >= 2) {
            const SweepPlan *scene_plan = &scene_plans[run - 2];
            if (!sweep_plan_is_taken(run - 2, scene_plan)) continue;
            bool is_of_job = scene_plan->kind == SweepPlanKind::FirstOfJobAtSite ||
                             scene_plan->kind == SweepPlanKind::EveryOfJobAtSite ||
                             scene_plan->kind == SweepPlanKind::NumberOfJob;
            bool is_number = scene_plan->kind == SweepPlanKind::Number || scene_plan->kind == SweepPlanKind::NumberOfJob;
            bool is_every =
                scene_plan->kind == SweepPlanKind::EveryAtSite || scene_plan->kind == SweepPlanKind::EveryOfJobAtSite;
            MemoryTestSequence sequence = {};
            sequence.refused_count = is_every ? SWEEP_EVERY_COUNT : 1;
            if (is_number) {
                sequence.first_refused = scene_plan->which;
            } else {
                sequence.refused_site = is_of_job ? other_sites[scene_plan->which] : own_sites[scene_plan->which];
            }
            plan.site_depth = is_number && !sweep.should_trace ? 0 : SWEEP_SITE_DEPTH;
            plan.own = is_of_job ? MemoryTestSequence{} : sequence;
            plan.others = is_of_job ? sequence : MemoryTestSequence{};
            run_plan = &plan;
        }
        uint64_t outcome = sweep_run(scene, run < 2 ? SweepMode::Count : SweepMode::Refuse, run_plan);
        if (run == 0) first_outcome = outcome;
        if (run >= 2) sweep_check_refusals(run_plan);
        if (run != 1) continue;

        // Twice without a refusal: a scene whose outcome is not the same every time cannot be held to it.
        sweep.outcome = outcome;
        if (first_outcome != sweep.outcome) fprintf(stderr, "%s: two runs without a refusal have two outcomes\n", name);
        CHECK(first_outcome == sweep.outcome);
        own = sweep.own;
        others = sweep.others;
        sweep.counted_own = own;
        sweep.counted_others = others;
        own_site_count = sweep_take_sites(sweep.own_sites, own.allocation_count, own_sites, SWEEP_SITE_LIMIT);
        other_site_count = sweep_take_sites(sweep.other_sites, others.allocation_count, other_sites, SWEEP_SITE_LIMIT);
        for (uint32_t pass = 0; pass < 2; pass += 1) {
            for (uint32_t index = 0; index < own_site_count && scene_plan_count < SWEEP_PLAN_LIMIT; index += 1) {
                if (!sweep.is_soak && index % 2 != pass) continue;
                scene_plans[scene_plan_count] = {pass == 0 ? SweepPlanKind::FirstAtSite : SweepPlanKind::EveryAtSite, index};
                scene_plan_count += 1;
            }
            for (uint32_t index = 0; index < other_site_count && scene_plan_count < SWEEP_PLAN_LIMIT; index += 1) {
                if (!sweep.is_soak && index % 2 != pass) continue;
                scene_plans[scene_plan_count] = {
                    pass == 0 ? SweepPlanKind::FirstOfJobAtSite : SweepPlanKind::EveryOfJobAtSite, index};
                scene_plan_count += 1;
            }
        }
        for (uint64_t number = 0; sweep.is_soak && number < own.allocation_count + others.allocation_count; number += 1) {
            if (scene_plan_count == SWEEP_PLAN_LIMIT) break;
            bool is_of_job = number >= own.allocation_count;
            scene_plans[scene_plan_count] = {is_of_job ? SweepPlanKind::NumberOfJob : SweepPlanKind::Number,
                                             is_of_job ? number - own.allocation_count : number};
            scene_plan_count += 1;
        }
    }
    // A run that did not come to the allocation it was to refuse has checked nothing. That
    // happens where what a job does depends on when it runs, and must stay rare.
    uint64_t missed_count = sweep.missed_plan_count - missed_before;
    if (missed_count * 8 > sweep.plan_count - plans_before + 7) {
        fprintf(stderr, "%s: %llu of %llu runs did not come to the allocation they were to refuse\n", name, missed_count,
                sweep.plan_count - plans_before);
        CHECK(false);
    }

    printf("%-28s %7llu allocations at %4u new sites, in jobs %5llu at %3u; %5llu runs with a refusal, %llu of them "
           "without one, %6.1f s\n",
           name, own.allocation_count, own_site_count, others.allocation_count, other_site_count,
           sweep.plan_count - plans_before, missed_count, test_seconds_since(start));
    for (uint32_t index = 0; index < sweep.message_count; index += 1) {
        const SweepMessage *message = &sweep.messages[index];
        if (message->is_of_count_run) continue;
        printf("    said after a refusal: %.*s\n", (int)message->text_size, (const char *)message->text);
    }
}
