#include <cstdio>
#include <fcntl.h>
#include <mach/mach.h>
#include <unistd.h>

#include "base/string.h"
#include "platform/platform.h"
#include "platform/platform_test.h"
#include "platform_test_helpers.h"
#include "test.h"

// A platform is created and destroyed many times in one process and leaves nothing behind, and
// every function can be called while no platform exists. Headless; the window check of
// test_platform_events creates a platform with a window twice.

constexpr uint32_t EVENT_CAPACITY = 64;
constexpr uint32_t ATLAS_SIZE = 64;

static Arena arena;
static PlatformEvent events[EVENT_CAPACITY];
static DrawList list;
static GlyphAtlas atlas;

// What a process holds that a platform could forget to give back.
struct ProcessCounts {
    uint32_t thread_count;
    uint32_t descriptor_count;
    uint32_t port_count;
    uint64_t footprint_size;
};

static ProcessCounts process_counts() {
    ProcessCounts counts = {};
    thread_act_array_t threads = nullptr;
    mach_msg_type_number_t thread_count = 0;
    if (task_threads(mach_task_self(), &threads, &thread_count) == KERN_SUCCESS) {
        counts.thread_count = thread_count;
        for (mach_msg_type_number_t index = 0; index < thread_count; index += 1)
            mach_port_deallocate(mach_task_self(), threads[index]);
        vm_deallocate(mach_task_self(), (vm_address_t)threads, thread_count * sizeof(thread_act_t));
    }
    int32_t descriptor_limit = getdtablesize();
    for (int32_t descriptor = 0; descriptor < descriptor_limit; descriptor += 1) {
        if (fcntl(descriptor, F_GETFD) != -1) counts.descriptor_count += 1;
    }
    mach_port_name_array_t names = nullptr;
    mach_port_type_array_t types = nullptr;
    mach_msg_type_number_t name_count = 0;
    mach_msg_type_number_t type_count = 0;
    if (mach_port_names(mach_task_self(), &names, &name_count, &types, &type_count) == KERN_SUCCESS) {
        counts.port_count = name_count;
        vm_deallocate(mach_task_self(), (vm_address_t)names, name_count * sizeof(mach_port_name_t));
        vm_deallocate(mach_task_self(), (vm_address_t)types, type_count * sizeof(mach_port_type_t));
    }
    task_vm_info_data_t info = {};
    mach_msg_type_number_t info_count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &info_count) == KERN_SUCCESS)
        counts.footprint_size = info.phys_footprint;
    return counts;
}

static void atlas_texture_create(AtlasTexture *texture, uint32_t texel_size) {
    *texture = {};
    texture->pixels = arena_allocate(&arena, (uint64_t)ATLAS_SIZE * ATLAS_SIZE * texel_size, 16);
    memset(texture->pixels, 0xFF, (uint64_t)ATLAS_SIZE * ATLAS_SIZE * texel_size);
    texture->width = ATLAS_SIZE;
    texture->height = ATLAS_SIZE;
    texture->height_limit = ATLAS_SIZE;
    texture->texel_size = texel_size;
}

// Every function that needs no platform to exist says so or does nothing.
static void test_calls_without_platform() {
    uint64_t arena_mark = arena.used_size;
    String directory = test_directory_create(&arena);
    for (uint32_t round = 0; round < 2; round += 1) {
        test_platform_destroy();
        platform_run_system_loop();
        platform_stop_system_loop();
        platform_wake();
        CHECK(platform_wait_events(events, EVENT_CAPACITY, 0.0) == 0);
        CHECK(platform_wait_events(events, EVENT_CAPACITY, 0.01) == 0);
        platform_answer_quit_request(true);
        platform_render(&list, &atlas, {1, 2, 3, 255});
        // The atlas was not looked at: its changes are still to be copied.
        CHECK(atlas.coverage.changed_end_x == ATLAS_SIZE && atlas.color.changed_end_y == ATLAS_SIZE);
        uint8_t *pixels = nullptr;
        uint32_t width = 0;
        uint32_t height = 0;
        uint64_t used_size = arena.used_size;
        CHECK(!platform_read_frame(&arena, &pixels, &width, &height) && arena.used_size == used_size);
        CHECK(!platform_save_frame(path_join(directory, string_literal("frame.png"), &arena)));
        String text = string_literal("untouched");
        CHECK(platform_write_clipboard_text(string_literal("text")) == ClipboardResult::Failed);
        CHECK(platform_read_clipboard_text(&arena, &text) == ClipboardResult::Failed && text.size == 0);
        platform_set_pointer_shape(PointerShape::Hand);
        platform_set_text_input_rectangle({1, 2, 3, 4});
        platform_end_text_composition();
        platform_set_window_title(string_literal("title"));
        platform_set_window_is_dark(true);
        Rectangle rectangle = {0, 0, 10, 10};
        platform_set_window_drag_rectangles(&rectangle, 1);
        String path = {};
        CHECK(!platform_choose_open_path(&arena, &path) && path.size == 0);
        CHECK(!platform_choose_save_path(directory, string_literal("name"), &arena, &path) && path.size == 0);
        CHECK(platform_watch_directory(directory) == INVALID_INDEX);
        platform_unwatch_directory(0);
        platform_unwatch_directory(INVALID_INDEX);
        PlatformEvent event = {};
        event.kind = PlatformEventKind::KeyPress;
        CHECK(!platform_test_push_event(&event));
        platform_test_add_watch_change(0, string_literal("a"), false);
        PlatformTestInput input = {};
        platform_test_send_input(&input);
        platform_test_use_private_clipboard(string_literal("other"));

        if (round == 1) break;
        // Once more after a platform existed.
        PlatformOptions options = {};
        options.is_headless = true;
        options.headless_width = 16;
        options.headless_height = 16;
        options.headless_scale_factor = 1.0f;
        CHECK(platform_create(&options));
        platform_render(&list, &atlas, {1, 2, 3, 255});
        CHECK(platform_write_clipboard_text(string_literal("text")) == ClipboardResult::Ok);
        CHECK(platform_watch_directory(directory) == 0);
        test_platform_destroy();
        atlas.coverage.changed_end_x = ATLAS_SIZE;
        atlas.coverage.changed_end_y = ATLAS_SIZE;
        atlas.color.changed_end_x = ATLAS_SIZE;
        atlas.color.changed_end_y = ATLAS_SIZE;
    }
    test_directory_remove(directory);
    arena_rewind(&arena, arena_mark);
}

// Each platform is used a little and destroyed with work left over: events and watch changes that
// were not delivered, a watch that was not removed, text on the clipboard.
static void test_headless_cycles() {
    constexpr uint32_t WARM_UP_COUNT = 10;
    constexpr uint32_t CYCLE_COUNT = 150;
    uint64_t arena_mark = arena.used_size;
    String directory = test_directory_create(&arena);
    uint8_t *large_text = arena_allocate(&arena, 1 << 20, 1);
    memset(large_text, 'x', 1 << 20);
    ProcessCounts before = {};
    uint64_t start = 0;
    bool is_working = true;
    for (uint32_t cycle = 0; cycle < WARM_UP_COUNT + CYCLE_COUNT; cycle += 1) {
        if (cycle == WARM_UP_COUNT) {
            before = process_counts();
            start = time_now_nanoseconds();
        }
        uint64_t cycle_mark = arena.used_size;
        PlatformOptions options = {};
        options.is_headless = true;
        options.headless_width = 64 + cycle % 7 * 100;
        options.headless_height = 48 + cycle % 5 * 90;
        options.headless_scale_factor = 2.0f;
        is_working = is_working && platform_create(&options) && !platform_create(&options);
        is_working = is_working && platform_wait_events(events, EVENT_CAPACITY, 0.0) == 1 &&
                     events[0].kind == PlatformEventKind::WindowResize && events[0].width == options.headless_width;
        uint32_t removed_watch_id = platform_watch_directory(directory);
        uint32_t kept_watch_id = platform_watch_directory(directory);
        is_working = is_working && removed_watch_id == 0 && kept_watch_id == 1;
        is_working = is_working && platform_write_clipboard_text({large_text, 1 << 20}) == ClipboardResult::Ok;

        atlas.coverage.changed_end_x = ATLAS_SIZE;
        atlas.coverage.changed_end_y = ATLAS_SIZE;
        platform_render(&list, &atlas, {10, 20, 30, 255});
        uint8_t *pixels = nullptr;
        uint32_t width = 0;
        uint32_t height = 0;
        is_working = is_working && platform_read_frame(&arena, &pixels, &width, &height) && width == options.headless_width;
        // The glyph instance shows the coverage of the atlas, the rest the background.
        is_working =
            is_working && pixels[0] == 200 && pixels[1] == 100 && pixels[2] == 50 && pixels[(uint64_t)(width - 1) * 4] == 30;

        PlatformEvent event = {};
        event.kind = PlatformEventKind::TextInput;
        event.text = {large_text, 1 << 20};
        is_working = is_working && platform_test_push_event(&event);
        event.kind = PlatformEventKind::KeyPress;
        for (uint32_t index = 0; index < 2 * PLATFORM_EVENT_LIMIT; index += 1) platform_test_push_event(&event);
        platform_test_add_watch_change(kept_watch_id, string_literal("left/over"), false);
        platform_wake();
        platform_unwatch_directory(removed_watch_id);
        test_platform_destroy();
        test_platform_destroy();
        arena_rewind(&arena, cycle_mark);
    }
    double milliseconds = (double)(time_now_nanoseconds() - start) / 1.0e6;
    ProcessCounts after = process_counts();
    // The system closes the descriptors of a removed watch and ends its own worker threads on threads
    // of its own, on a busy machine many seconds later: the counts are waited for. What is left
    // behind for good never goes away, however long the wait.
    uint64_t wait_start = time_now_nanoseconds();
    while ((after.thread_count >= before.thread_count + CYCLE_COUNT / 4 ||
            after.descriptor_count >= before.descriptor_count + 4 ||
            after.port_count >= before.port_count + CYCLE_COUNT / 4 ||
            after.footprint_size >= before.footprint_size + (8ull << 20)) &&
           (double)(time_now_nanoseconds() - wait_start) / 1.0e9 < TEST_PATIENCE_SECONDS) {
        usleep(10000);
        after = process_counts();
    }
    CHECK(is_working);
    printf(
        "measure: %u cycles of platform_create, a frame, two watches and platform_destroy took %.2f ms each; threads %u -> %u, file descriptors "
        "%u -> %u, Mach ports %u -> %u, memory footprint %.1f MB -> %.1f MB\n",
        CYCLE_COUNT, milliseconds / CYCLE_COUNT, before.thread_count, after.thread_count, before.descriptor_count,
        after.descriptor_count, before.port_count, after.port_count, (double)before.footprint_size / 1048576.0,
        (double)after.footprint_size / 1048576.0);
    // The system's own worker threads come and go; one of anything left behind per cycle shows.
    CHECK(after.thread_count < before.thread_count + CYCLE_COUNT / 4);
    CHECK(after.descriptor_count < before.descriptor_count + 4);
    CHECK(after.port_count < before.port_count + CYCLE_COUNT / 4);
    CHECK(after.footprint_size < before.footprint_size + (8ull << 20) || !test_is_footprint_judged());
    test_directory_remove(directory);
    arena_rewind(&arena, arena_mark);
}

int main() {
    arena = arena_create(1ull << 28);
    list.instances = array_create<DrawInstance>(4);
    list.batches = array_create<DrawBatch>(4);
    list.width = 64;
    list.height = 48;
    *array_append(&list.batches) = {{0, 0, 32, 32}, 0, 1};
    *array_append(&list.instances) = {0, 0, 32, 32, 0, 0, {50, 100, 200, 255}, DrawKind::Glyph};
    atlas_texture_create(&atlas.coverage, 1);
    atlas_texture_create(&atlas.color, 4);
    atlas.coverage.changed_end_x = ATLAS_SIZE;
    atlas.coverage.changed_end_y = ATLAS_SIZE;
    atlas.color.changed_end_x = ATLAS_SIZE;
    atlas.color.changed_end_y = ATLAS_SIZE;

    test_calls_without_platform();
    test_headless_cycles();

    array_destroy(&list.instances);
    array_destroy(&list.batches);
    arena_destroy(&arena);
    return test_finish("platform_lifecycle");
}
