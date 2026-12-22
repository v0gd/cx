#pragma once

#include <mach/mach.h>
#include <time.h>

#include "test_app_project_git_fixture.h"

// What the measurements of the whole application share: frames whose processor time is kept, the
// fixtures of ordinary work at scale (a large source file with hunks, projects of many files) and
// the memory of the process. A time that is judged is processor time of the calling thread; the
// elapsed times are only printed.

static inline uint64_t thread_processor_nanoseconds() {
    return clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
}

static inline uint64_t process_processor_nanoseconds() {
    return clock_gettime_nsec_np(CLOCK_PROCESS_CPUTIME_ID);
}

static inline uint64_t physical_footprint() {
    task_vm_info_data_t info = {};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) != KERN_SUCCESS) return 0;
    return info.phys_footprint;
}

// The footprint once it has stopped moving: the graphics driver of the system takes some 230 MB
// for the process while frames are rendered and gives them back a second or two after the last
// one, later on a busy machine. Waits at most 6 s, so a value may still hold them: what judges a
// row of these values takes their median.
static inline uint64_t settled_footprint() {
    uint64_t footprint = physical_footprint();
    uint32_t unchanged_count = 0;
    for (uint32_t round = 0; round < 60 && unchanged_count < 20; round += 1) {
        usleep(100000);
        uint64_t next = physical_footprint();
        uint64_t difference = next > footprint ? next - footprint : footprint - next;
        unchanged_count = difference < (1ull << 20) ? unchanged_count + 1 : 0;
        footprint = next;
    }
    return footprint;
}

// CX_MEASURE_FULL=1 asks for the sizes and the frame counts of the report (minutes of time and
// some gigabytes of disk); without it a measurement only has to reach the same code.
static inline bool measure_is_full() {
    const char *value = getenv("CX_MEASURE_FULL");
    return value != nullptr && value[0] == '1' && test_is_measuring();
}

// `full` with CX_MEASURE_FULL, `ordinary` in the plain run of the optimized build, `reduced` in
// the debug build and under Guard Malloc.
static inline uint64_t measure_scale(uint64_t full, uint64_t ordinary, uint64_t reduced) {
    if (measure_is_full()) return full;
    return test_is_measuring() ? ordinary : reduced;
}

struct MeasuredFrame {
    uint32_t nanoseconds;   // processor time of the calling thread in app_run_frame
    uint32_t events_nanoseconds;
    uint32_t update_nanoseconds;
    uint32_t draw_nanoseconds;
    uint32_t render_nanoseconds;
    uint32_t instance_count;   // 0 when the frame was not drawn
};

constexpr uint32_t MEASURED_FRAME_LIMIT = 1u << 21;

static MeasuredFrame measured_frames[MEASURED_FRAME_LIMIT];
static uint32_t measured_frame_count;

static inline void measure_begin() {
    measured_frame_count = 0;
}

// One app_run_frame call, measured.
static inline void measure_frame(const PlatformEvent *events, uint32_t event_count) {
    uint64_t drawn_frame_count = app.drawn_frame_count;
    uint64_t start = thread_processor_nanoseconds();
    app_run_frame(&app, events, event_count);
    uint64_t nanoseconds = thread_processor_nanoseconds() - start;
    if (measured_frame_count == MEASURED_FRAME_LIMIT) return;
    MeasuredFrame *frame = &measured_frames[measured_frame_count];
    measured_frame_count += 1;
    frame->nanoseconds = (uint32_t)minimum<uint64_t>(nanoseconds, UINT32_MAX);
    frame->events_nanoseconds = (uint32_t)minimum<uint64_t>(app.frame_times.events_nanoseconds, UINT32_MAX);
    frame->update_nanoseconds = (uint32_t)minimum<uint64_t>(app.frame_times.update_nanoseconds, UINT32_MAX);
    frame->draw_nanoseconds = (uint32_t)minimum<uint64_t>(app.frame_times.draw_nanoseconds, UINT32_MAX);
    frame->render_nanoseconds = (uint32_t)minimum<uint64_t>(app.frame_times.render_nanoseconds, UINT32_MAX);
    frame->instance_count = app.drawn_frame_count > drawn_frame_count ? (uint32_t)app.draw_list.instances.count : 0;
}

// The frames the main loop runs without waiting for an event: at most `frame_limit` of them.
static inline void measure_owed_frames(uint32_t frame_limit) {
    for (uint32_t frame = 0; frame < frame_limit && app_wait_timeout_seconds(&app) == 0.0; frame += 1) {
        measure_frame(nullptr, 0);
    }
}

// One event in a frame of its own, then the frames that follow without an event.
static inline void measure_event(const PlatformEvent *event) {
    CHECK(app_event_capacity(&app) > 0);
    measure_frame(event, 1);
    measure_owed_frames(4);
}

// What app_run_until_idle does, with every frame measured: the jobs that run are waited for and
// what is due later is made due now.
static inline void measure_until_idle() {
    static PlatformEvent events[64];
    while (!app.should_quit) {
        double timeout_seconds = app_wait_timeout_seconds(&app);
        bool has_jobs = app.jobs.started_count > 0;
        if (timeout_seconds < 0.0 && !has_jobs) break;
        if (timeout_seconds > 0.0 && !has_jobs) {
            app.headless_time_nanoseconds = maximum(app.headless_time_nanoseconds, app.next_due_nanoseconds);
        }
        double wait_seconds = timeout_seconds != 0.0 && has_jobs ? -1.0 : 0.0;
        uint32_t event_count = platform_wait_events(events, minimum<uint32_t>(app_event_capacity(&app), 64), wait_seconds);
        measure_frame(events, event_count);
    }
}

static inline PlatformEvent key_event(Key key, uint8_t modifiers, bool is_repeat) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::KeyPress;
    event.key = key;
    event.modifiers = modifiers;
    event.is_repeat = is_repeat;
    return event;
}

static inline PlatformEvent text_event(const char *text) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::TextInput;
    event.text = string_from_c_string(text);
    return event;
}

static inline PlatformEvent pointer_event(PlatformEventKind kind, float x, float y) {
    PlatformEvent event = {};
    event.kind = kind;
    event.x = x;
    event.y = y;
    event.button = PointerButton::Left;
    event.press_count = 1;
    return event;
}

static inline PlatformEvent scroll_event(float x, float y, float delta_y, ScrollPhase phase) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::Scroll;
    event.x = x;
    event.y = y;
    event.delta_y = delta_y;
    event.scroll_phase = phase;
    return event;
}

static inline int32_t measured_frame_compare(const void *a, const void *b) {
    uint32_t value_a = ((const MeasuredFrame *)a)->nanoseconds;
    uint32_t value_b = ((const MeasuredFrame *)b)->nanoseconds;
    return value_a < value_b ? -1 : (value_a > value_b ? 1 : 0);
}

struct MeasuredSummary {
    uint32_t frame_count;
    uint32_t drawn_count;
    uint64_t median_nanoseconds;
    uint64_t percentile_99_nanoseconds;
    uint64_t worst_nanoseconds;
    MeasuredFrame worst;
    uint32_t worst_index;         // among the frames in the order they ran
    uint64_t instance_count_mean; // over the drawn frames
    uint32_t instance_count_maximum;
};

// Prints one row of the table of frame costs and returns it. The frames are sorted by this.
static inline MeasuredSummary measure_report(const char *scene) {
    MeasuredSummary summary = {};
    summary.frame_count = measured_frame_count;
    if (measured_frame_count == 0) return summary;
    uint64_t instance_sum = 0;
    for (uint32_t index = 0; index < measured_frame_count; index += 1) {
        const MeasuredFrame *frame = &measured_frames[index];
        if (frame->nanoseconds >= summary.worst.nanoseconds) {
            summary.worst = *frame;
            summary.worst_index = index;
        }
        if (frame->instance_count > 0) {
            summary.drawn_count += 1;
            instance_sum += frame->instance_count;
            summary.instance_count_maximum = maximum(summary.instance_count_maximum, frame->instance_count);
        }
    }
    summary.instance_count_mean = summary.drawn_count > 0 ? instance_sum / summary.drawn_count : 0;
    qsort(measured_frames, measured_frame_count, sizeof(MeasuredFrame), measured_frame_compare);
    summary.median_nanoseconds = measured_frames[measured_frame_count / 2].nanoseconds;
    summary.percentile_99_nanoseconds =
        measured_frames[minimum<uint64_t>((uint64_t)measured_frame_count * 99 / 100, measured_frame_count - 1)].nanoseconds;
    summary.worst_nanoseconds = measured_frames[measured_frame_count - 1].nanoseconds;
    printf("%-46s %6u frames %6u drawn  median %6.3f  99%% %6.3f  worst %6.3f ms (frame %u: events %.3f update %.3f "
           "draw %.3f render %.3f)  instances mean %llu max %u (%.0f KB)\n",
           scene, summary.frame_count, summary.drawn_count, (double)summary.median_nanoseconds / 1e6,
           (double)summary.percentile_99_nanoseconds / 1e6, (double)summary.worst_nanoseconds / 1e6, summary.worst_index,
           (double)summary.worst.events_nanoseconds / 1e6, (double)summary.worst.update_nanoseconds / 1e6,
           (double)summary.worst.draw_nanoseconds / 1e6, (double)summary.worst.render_nanoseconds / 1e6,
           (unsigned long long)summary.instance_count_mean, summary.instance_count_maximum,
           (double)summary.instance_count_maximum * sizeof(DrawInstance) / 1024.0);
    fflush(stdout);
    return summary;
}

// C++ source of `line_count` lines: functions of eight lines with a comment, keywords, numbers and
// strings, every line different. `variant` changes every `variant`-th body line, 0 none.
static inline String measure_source_text(Arena *arena, uint64_t line_count, uint64_t variant) {
    StringBuilder text = string_builder_create(line_count * 72 + 256, arena);
    for (uint64_t line = 0; line < line_count; line += 1) {
        uint64_t part = line % 8;
        bool is_changed = variant != 0 && line % variant == variant - 1;
        if (part == 0) {
            string_builder_append(&text, string_literal("// Returns what entry "));
            string_builder_append_uint64(&text, line);
            string_builder_append(&text, is_changed ? string_literal(" keeps now.\n") : string_literal(" holds.\n"));
        } else if (part == 1) {
            string_builder_append(&text, string_literal("static uint32_t table_value_"));
            string_builder_append_uint64(&text, line);
            string_builder_append(&text, string_literal("(const Table *table, uint32_t index) {\n"));
        } else if (part == 2) {
            string_builder_append(&text, string_literal("    uint32_t value = "));
            string_builder_append_uint64(&text, is_changed ? line + 1 : line);
            string_builder_append(&text, string_literal(";\n"));
        } else if (part == 6) {
            string_builder_append(&text, string_literal("    return value;\n"));
        } else if (part == 7) {
            string_builder_append(&text, string_literal("}\n"));
        } else {
            string_builder_append(&text, string_literal("    if (index < table->count) value += table->entries[index]."));
            string_builder_append(&text, is_changed ? string_literal("size") : string_literal("count"));
            string_builder_append(&text, string_literal(" * 3 + \"text "));
            string_builder_append_uint64(&text, line);
            string_builder_append(&text, string_literal("\"[0];\n"));
        }
    }
    ASSERT(!text.is_truncated);
    return string_builder_string(&text);
}

// `file_count` files "<prefix>NNNNNN.cpp" of one line each in `directory`, which exists.
static inline void measure_write_files(String directory, const char *prefix, uint32_t file_count, const char *content) {
    char path[1024];
    for (uint32_t index = 0; index < file_count; index += 1) {
        snprintf(path, sizeof(path), "%s/%s%06u.cpp", test_c_string(directory), prefix, index);
        FILE *file = fopen(path, "w");
        ASSERT(file != nullptr);
        fprintf(file, "// file %u\n%s", index, content);
        fclose(file);
    }
}

// `file_count` files of one line each in directories of `directory_file_count` below `directory`:
// "d0000/f000000.cpp".
static inline void measure_write_tree(String directory, uint32_t file_count, uint32_t directory_file_count,
                                      const char *content) {
    char path[1024];
    for (uint32_t index = 0; index < file_count; index += 1) {
        if (index % directory_file_count == 0) {
            snprintf(path, sizeof(path), "%s/d%04u", test_c_string(directory), index / directory_file_count);
            mkdir(path, 0755);
        }
        snprintf(path, sizeof(path), "%s/d%04u/f%06u.cpp", test_c_string(directory), index / directory_file_count, index);
        FILE *file = fopen(path, "w");
        ASSERT(file != nullptr);
        fprintf(file, "// file %u\n%s", index, content);
        fclose(file);
    }
}

// Commits `file_count` files as measure_write_tree writes them and checks them out, through
// `git fast-import`, which writes one pack.
static inline void measure_commit_tree(String directory, uint32_t file_count, uint32_t directory_file_count) {
    String stream_path = path_in(directory, ".git/fixture-stream");
    FILE *stream = fopen(test_c_string(stream_path), "w");
    ASSERT(stream != nullptr);
    fprintf(stream, "commit refs/heads/main\ncommitter Fixture <fixture@example.com> 1700000000 +0000\ndata 6\nfirst\n\n");
    for (uint32_t index = 0; index < file_count; index += 1) {
        char content[32];
        int32_t size = snprintf(content, sizeof(content), "// file %u\n", index);
        fprintf(stream, "M 100644 inline d%04u/f%06u.cpp\ndata %d\n%s", index / directory_file_count, index, size, content);
    }
    fclose(stream);
    git(directory, "git fast-import --quiet < .git/fixture-stream && rm .git/fixture-stream && git reset -q --hard main");
}

// `project_count` repositories of `file_count` committed files each, of which every hundredth
// differs from the commit and one is in no commit: `directories` gets their resolved paths. They
// are made below the directory that CX_MEASURE_FIXTURE names, where a later run finds them again,
// or else below the directory of the test.
static inline void measure_many_projects(uint32_t project_count, uint32_t file_count, String *directories) {
    const char *kept_root = getenv("CX_MEASURE_FIXTURE");
    String root = kept_root != nullptr ? string_from_c_string(kept_root) : files.directory;
    uint64_t start = time_now_nanoseconds();
    uint32_t made_count = 0;
    for (uint32_t project = 0; project < project_count; project += 1) {
        char name[64];
        snprintf(name, sizeof(name), "many%02u-%u", project, file_count);
        String directory = path_in(root, name);
        struct stat status;
        if (stat(test_c_string(path_in(directory, ".git/fixture-made")), &status) != 0) {
            git(root, "rm -rf '%s' && git init -q -b main '%s'", name, name);
            measure_commit_tree(directory, file_count, 100);
            char path[64];
            for (uint32_t index = 0; index < file_count; index += 100) {
                snprintf(path, sizeof(path), "d%04u/f%06u.cpp", index / 100, index);
                write_file(directory, path, "// another line\n");
            }
            write_file(directory, "added.cpp", "// in no commit\n");
            write_file(directory, ".git/fixture-made", "");
            made_count += 1;
        }
        CHECK(file_path_resolve(directory, &git_arena, &directories[project]) == FileResult::Ok);
    }
    printf("(the fixture: %u repositories of %u files, %u of them made now, in %.1f s)\n", project_count, file_count,
           made_count, test_seconds_since(start));
}

// As app_begin, but returns before the first frame: what the start does is still to come.
static inline void measure_app_begin_starting(uint32_t width, uint32_t height, const String *paths, uint32_t path_count,
                                              bool is_first_start) {
    if (is_first_start) app_forget_last_run();
    app_require_test_user_directory();
    PlatformOptions platform_options = {};
    platform_options.is_headless = true;
    platform_options.headless_width = width;
    platform_options.headless_height = height;
    platform_options.headless_scale_factor = 2.0f;
    CHECK(platform_create(&platform_options));
    AppOptions options = {};
    options.is_headless = true;
    options.headless_width = width;
    options.headless_height = height;
    options.headless_scale_factor = 2.0f;
    for (uint32_t index = 0; index < path_count; index += 1) options.paths[index] = paths[index];
    options.path_count = path_count;
    app_create(&app, &options);
}

static inline void measure_print_load() {
    double load[3] = {};
    getloadavg(load, 3);
    printf("load of the machine: %.1f %.1f %.1f (1, 5 and 15 minutes)\n", load[0], load[1], load[2]);
}
