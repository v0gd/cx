#import <CoreServices/CoreServices.h>
#include <sys/stat.h>

#include "base/string.h"
#include "platform/platform_internal.h"

// One FSEvents stream per watch, all on one serial dispatch queue. The main loop thread creates and
// removes them; `root` is written before the stream starts and is read by the stream's callback,
// which runs on the queue and cannot run any more once platform_unwatch_directory has returned.
struct WatchStream {
    FSEventStreamRef stream;
    uint64_t root_size;
    uint8_t root[PLATFORM_PATH_SIZE_LIMIT];
};

static WatchStream watch_streams[PLATFORM_WATCH_LIMIT];
static dispatch_queue_t watch_queue;

constexpr double WATCH_GROUPING_SECONDS = 0.25;
// Paths handed over per acquisition of the mutex, so that a large batch never holds up the first
// thread for longer than a few microseconds.
constexpr uint64_t WATCH_CHUNK_COUNT = 64;
constexpr FSEventStreamEventFlags WATCH_SUBTREE_FLAGS =
    kFSEventStreamEventFlagMustScanSubDirs | kFSEventStreamEventFlagUserDropped | kFSEventStreamEventFlagKernelDropped |
    kFSEventStreamEventFlagRootChanged | kFSEventStreamEventFlagMount | kFSEventStreamEventFlagUnmount;

static String path_without_trailing_separators(String path) {
    while (path.size > 1 && path.data[path.size - 1] == '/') path.size -= 1;
    return path;
}

static void watch_stream_receive(ConstFSEventStreamRef, void *info, size_t event_count, void *event_paths,
                                 const FSEventStreamEventFlags *event_flags, const FSEventStreamEventId *) {
    PlatformShared *shared = &platform_shared;
    uint32_t watch_id = (uint32_t)(uintptr_t)info;
    String root = {watch_streams[watch_id].root, watch_streams[watch_id].root_size};
    const char **paths = (const char **)event_paths;
    for (uint64_t chunk_start = 0; chunk_start < event_count; chunk_start += WATCH_CHUNK_COUNT) {
        uint64_t chunk_end = minimum<uint64_t>(event_count, chunk_start + WATCH_CHUNK_COUNT);
        pthread_mutex_lock(&shared->mutex);
        for (uint64_t index = chunk_start; index < chunk_end; index += 1) {
            String path = path_without_trailing_separators(string_from_c_string(paths[index]));
            bool is_subtree_changed = (event_flags[index] & WATCH_SUBTREE_FLAGS) != 0;
            bool is_root_changed = (event_flags[index] & kFSEventStreamEventFlagRootChanged) != 0;
            String relative_path = {};
            if (!is_root_changed && path_is_inside(root, path)) {
                relative_path = path_relative_to(root, path);
            } else {
                // The watched directory itself, or a path the system spells differently from the
                // caller, which cannot be mapped: everything is rechecked.
                is_subtree_changed = true;
            }
            platform_watch_add_change(watch_id, relative_path, is_subtree_changed);
        }
        pthread_cond_signal(&shared->condition);
        pthread_mutex_unlock(&shared->mutex);
    }
}

// Runs on the watch queue for platform_unwatch_directory, which only waits for it.
static void watch_queue_reach(void *) {
}

// Ends the stream of a watch and frees its id. The system allows only a stream that was started
// to be stopped.
static void watch_stream_remove(uint32_t watch_id, bool is_started) {
    PlatformShared *shared = &platform_shared;
    FSEventStreamRef stream = watch_streams[watch_id].stream;
    if (is_started) FSEventStreamStop(stream);
    FSEventStreamInvalidate(stream);
    // A callback that was already on the queue finishes before this returns, and none follows.
    dispatch_sync_f(watch_queue, nullptr, watch_queue_reach);
    FSEventStreamRelease(stream);
    watch_streams[watch_id].stream = nullptr;
    watch_streams[watch_id].root_size = 0;

    pthread_mutex_lock(&shared->mutex);
    Watch *watch = &shared->watches[watch_id];
    shared->pending_change_count -= watch->change_count - watch->delivered_change_count;
    *watch = {};
    pthread_mutex_unlock(&shared->mutex);
}

uint32_t platform_watch_directory(String path) {
    PlatformShared *shared = &platform_shared;
    path = path_without_trailing_separators(path);
    if (!shared->is_created || path.size == 0 || path.size >= PLATFORM_PATH_SIZE_LIMIT || path.data[0] != '/') return INVALID_INDEX;
    if (string_find_byte(path, 0, 0) != INVALID_OFFSET) return INVALID_INDEX;
    uint32_t watch_id = 0;
    while (watch_id < PLATFORM_WATCH_LIMIT && watch_streams[watch_id].stream != nullptr) watch_id += 1;
    if (watch_id == PLATFORM_WATCH_LIMIT) return INVALID_INDEX;

    WatchStream *watch_stream = &watch_streams[watch_id];
    memcpy(watch_stream->root, path.data, path.size);
    watch_stream->root[path.size] = 0;
    watch_stream->root_size = path.size;
    struct stat status;
    if (stat((const char *)watch_stream->root, &status) != 0 || !S_ISDIR(status.st_mode)) return INVALID_INDEX;
    CFStringRef root_string = CFStringCreateWithBytes(nullptr, path.data, (CFIndex)path.size, kCFStringEncodingUTF8, false);
    if (root_string == nullptr) return INVALID_INDEX;
    CFArrayRef roots = CFArrayCreate(nullptr, (const void **)&root_string, 1, &kCFTypeArrayCallBacks);
    FSEventStreamContext context = {0, (void *)(uintptr_t)watch_id, nullptr, nullptr, nullptr};
    FSEventStreamRef stream = FSEventStreamCreate(nullptr, watch_stream_receive, &context, roots, kFSEventStreamEventIdSinceNow,
                                                  WATCH_GROUPING_SECONDS, kFSEventStreamCreateFlagWatchRoot);
    CFRelease(roots);
    CFRelease(root_string);
    if (stream == nullptr) return INVALID_INDEX;

    if (watch_queue == nullptr) watch_queue = dispatch_queue_create("cx.watch", DISPATCH_QUEUE_SERIAL);
    FSEventStreamSetDispatchQueue(stream, watch_queue);
    pthread_mutex_lock(&shared->mutex);
    shared->watches[watch_id] = {};
    shared->watches[watch_id].is_active = true;
    pthread_mutex_unlock(&shared->mutex);
    watch_stream->stream = stream;
    if (!FSEventStreamStart(stream)) {
        watch_stream_remove(watch_id, false);
        return INVALID_INDEX;
    }
    return watch_id;
}

void platform_unwatch_directory(uint32_t watch_id) {
    if (watch_id >= PLATFORM_WATCH_LIMIT || watch_streams[watch_id].stream == nullptr) return;
    watch_stream_remove(watch_id, true);
}

void platform_watches_destroy() {
    for (uint32_t watch_id = 0; watch_id < PLATFORM_WATCH_LIMIT; watch_id += 1) platform_unwatch_directory(watch_id);
}
