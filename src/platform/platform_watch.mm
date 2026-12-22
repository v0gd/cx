#import <CoreServices/CoreServices.h>
#include <libproc.h>
#include <sys/resource.h>
#include <sys/stat.h>

#include "base/string.h"
#include "platform/platform_internal.h"

// One FSEvents stream per watch, and three threads.
//
// Main loop thread: platform_watch_directory and platform_unwatch_directory. It never calls
// FSEvents: it hands a new watch to the start queue and a stream that is no longer wanted to the
// watch queue. Its only wait is the one of platform_watch_directory, on PlatformShared.condition
// with a deadline. platform_watches_destroy does what platform_unwatch_directory does on the thread
// that calls platform_destroy, which in a window is the first thread, after the main loop thread
// has ended.
//
// Start queue (serial): watch_start_run counts the free file descriptors, makes the stream of one
// watch and asks the system to start it, which is a request to the file event daemon that takes
// many seconds while the daemon is busy. A start in progress holds up only the starts behind it.
//
// Watch queue (serial): the streams report here (watch_stream_receive) and end here
// (watch_stream_end_started, watch_stream_end_unstarted), so a stream ends when its last report
// has returned. Nothing on this queue waits for the system.
//
// What each of them touches, and why that is safe:
//
// PlatformShared.mutex guards every variable of this file and PlatformShared.watches. It is
// initialized statically and never destroyed, so a start that is answered, a report that arrives
// and a stream that ends after platform_destroy, or after the next platform_create, find it valid.
// Nobody waits for another thread or for the system while holding it; the start queue lets it go
// while it waits for the delay of the tests. The two exceptions are watch_queue and
// watch_start_queue, which the main loop thread writes once, before it hands the first start to
// the start queue: every later reader runs on one of the two queues behind that start. They are
// kept for the life of the process.
//
// A stream belongs to one thread at a time. The start queue makes it and keeps it in a local
// variable until the system has answered. Then it either puts it into watch_streams under the
// mutex, from where only the main loop thread takes it, under the mutex, to hand it to the watch
// queue; or, when the watch is gone or the system refused, hands it to the watch queue itself.
// Whoever hands it over does not use it again, and the watch queue ends it.
//
// A watch is named by its key, which no other watch of the process ever has, whatever platform it
// belongs to. The start and the reports of a watch carry its key, not a pointer, and compare it
// under the mutex with the key that its id has at that moment: after platform_unwatch_directory or
// platform_destroy that is 0 or the key of a later watch, and then they change nothing. The
// comparison and what follows it are one step under the mutex, so the id cannot change hands in
// between. A report compares only the key, not the state: the stream reports from the moment the
// system has answered, which is before the start queue has noted the answer.
enum struct WatchState : uint8_t {
    Free,
    Silent,     // platform_test_silence_watches: the system is never asked
    Queued,     // its start has not begun
    Starting,   // the start queue asks the system
    Refused,    // the start is repeated when its time has come
    Started,
};

struct WatchStream {
    WatchState state;
    // platform_watch_directory returned before the watch was started, or the watch was refused:
    // it reports the change of its whole directory when it is started.
    bool is_late;
    // The last answer was a refusal; stays set while the start is repeated.
    bool is_refused;
    uint64_t key;
    FSEventStreamRef stream;   // while Started
    uint64_t root_size;
    uint8_t root[PLATFORM_PATH_SIZE_LIMIT];
};

constexpr uint64_t WATCH_KEY_ID_COUNT = 256;
static_assert(PLATFORM_WATCH_LIMIT <= WATCH_KEY_ID_COUNT);

static WatchStream watch_streams[PLATFORM_WATCH_LIMIT];
static dispatch_queue_t watch_queue;
static dispatch_queue_t watch_start_queue;
static uint64_t watch_key_count;
// Keys above this belong to watches of the platform that exists now.
static uint64_t watch_destroyed_key_count;
// Starts on the start queue that have not finished, whatever watch and platform they are for.
static uint32_t watch_queued_start_count;
// Those, and the repeated starts that wait for their time.
static uint32_t watch_unfinished_start_count;
// The start queue waits for the delay of the tests or for the system's answer.
static bool is_watch_start_in_progress;
static uint64_t watch_asked_start_count;
static uint64_t watch_unanswered_wait_count;
static uint64_t watch_start_wait_nanoseconds = PLATFORM_WATCH_START_WAIT_NANOSECONDS;
static uint64_t watch_start_delay_nanoseconds;
static uint64_t watch_report_delay_nanoseconds;
static uint32_t watch_starts_to_refuse_count;
static uint64_t watch_retry_nanoseconds = PLATFORM_WATCH_RETRY_NANOSECONDS;
static bool are_watches_silent;
// The start queue waits on it for the delay of the tests.
static pthread_cond_t watch_start_condition = PTHREAD_COND_INITIALIZER;
static struct proc_fdinfo watch_descriptor_infos[PLATFORM_WATCH_COUNTED_DESCRIPTOR_LIMIT];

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
    uint64_t key = (uint64_t)(uintptr_t)info;
    uint32_t watch_id = (uint32_t)(key % WATCH_KEY_ID_COUNT);
    const WatchStream *watch_stream = &watch_streams[watch_id];
    const char **paths = (const char **)event_paths;
    pthread_mutex_lock(&shared->mutex);
    uint64_t delay_nanoseconds = watch_report_delay_nanoseconds;
    pthread_mutex_unlock(&shared->mutex);
    if (delay_nanoseconds > 0) {
        struct timespec delay = {(time_t)(delay_nanoseconds / 1000000000ull), (long)(delay_nanoseconds % 1000000000ull)};
        nanosleep(&delay, nullptr);
    }
    for (uint64_t chunk_start = 0; chunk_start < event_count; chunk_start += WATCH_CHUNK_COUNT) {
        uint64_t chunk_end = minimum<uint64_t>(event_count, chunk_start + WATCH_CHUNK_COUNT);
        pthread_mutex_lock(&shared->mutex);
        if (watch_stream->key != key) {
            pthread_mutex_unlock(&shared->mutex);
            return;
        }
        String root = {watch_stream->root, watch_stream->root_size};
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

// The system allows only a stream that was started to be stopped.
static void watch_stream_end_started(void *context) {
    FSEventStreamRef stream = (FSEventStreamRef)context;
    FSEventStreamStop(stream);
    FSEventStreamInvalidate(stream);
    FSEventStreamRelease(stream);
}

static void watch_stream_end_unstarted(void *context) {
    FSEventStreamRef stream = (FSEventStreamRef)context;
    FSEventStreamInvalidate(stream);
    FSEventStreamRelease(stream);
}

// Creates the stream for `root` and asks the system to start it. Null when the system refuses.
static FSEventStreamRef watch_stream_start(uint64_t key, String root, bool should_ask_system) {
    CFStringRef root_string = CFStringCreateWithBytes(nullptr, root.data, (CFIndex)root.size, kCFStringEncodingUTF8, false);
    if (root_string == nullptr) return nullptr;
    CFArrayRef roots = CFArrayCreate(nullptr, (const void **)&root_string, 1, &kCFTypeArrayCallBacks);
    FSEventStreamContext context = {0, (void *)(uintptr_t)key, nullptr, nullptr, nullptr};
    FSEventStreamRef stream =
        FSEventStreamCreate(nullptr, watch_stream_receive, &context, roots, kFSEventStreamEventIdSinceNow,
                            WATCH_GROUPING_SECONDS, kFSEventStreamCreateFlagWatchRoot);
    CFRelease(roots);
    CFRelease(root_string);
    if (stream == nullptr) return nullptr;
    // A stream gives back all its file descriptors only when it had a queue and was invalidated.
    FSEventStreamSetDispatchQueue(stream, watch_queue);
    if (should_ask_system && FSEventStreamStart(stream)) return stream;
    dispatch_async_f(watch_queue, stream, watch_stream_end_unstarted);
    return nullptr;
}

// The number of file descriptors the process can still open. Called on the start queue only,
// which owns watch_descriptor_infos.
static uint64_t watch_free_descriptor_count() {
    struct rlimit limit;
    if (getrlimit(RLIMIT_NOFILE, &limit) != 0) return 0;
    int32_t size = proc_pidinfo(getpid(), PROC_PIDLISTFDS, 0, watch_descriptor_infos, sizeof(watch_descriptor_infos));
    if (size <= 0) return 0;
    uint64_t descriptor_count = (uint64_t)size / sizeof(struct proc_fdinfo);
    // The list may be cut off.
    if (descriptor_count >= PLATFORM_WATCH_COUNTED_DESCRIPTOR_LIMIT) return 0;
    uint64_t used_count = 0;
    for (uint64_t index = 0; index < descriptor_count; index += 1) {
        // A descriptor at or above a limit that was lowered since takes no place below it.
        if ((uint64_t)watch_descriptor_infos[index].proc_fd < limit.rlim_cur) used_count += 1;
    }
    return limit.rlim_cur - minimum<uint64_t>(limit.rlim_cur, used_count);
}

static bool watch_descriptor_reserve_is_kept(String root) {
    uint64_t directory_count = 1;
    for (uint64_t index = 1; index < root.size; index += 1) directory_count += root.data[index - 1] == '/' ? 1 : 0;
    return watch_free_descriptor_count() >= directory_count + 3 + PLATFORM_WATCH_DESCRIPTOR_RESERVE;
}

static void watch_start_repeat(void *context);

static void watch_start_run(void *context) {
    PlatformShared *shared = &platform_shared;
    uint64_t key = (uint64_t)(uintptr_t)context;
    WatchStream *watch_stream = &watch_streams[key % WATCH_KEY_ID_COUNT];
    uint8_t root_bytes[PLATFORM_PATH_SIZE_LIMIT];
    String root = {root_bytes, 0};
    bool should_ask_system = false;

    pthread_mutex_lock(&shared->mutex);
    bool is_wanted = watch_stream->key == key &&
                     (watch_stream->state == WatchState::Queued || watch_stream->state == WatchState::Refused);
    if (is_wanted) {
        watch_stream->state = WatchState::Starting;
        is_watch_start_in_progress = true;
        root.size = watch_stream->root_size;
        memcpy(root_bytes, watch_stream->root, root.size);
        uint64_t start_nanoseconds = time_now_nanoseconds();
        while (true) {
            uint64_t waited_nanoseconds = time_now_nanoseconds() - start_nanoseconds;
            if (waited_nanoseconds >= watch_start_delay_nanoseconds) break;
            uint64_t remaining = watch_start_delay_nanoseconds - waited_nanoseconds;
            struct timespec relative_time = {(time_t)(remaining / 1000000000ull), (long)(remaining % 1000000000ull)};
            pthread_cond_timedwait_relative_np(&watch_start_condition, &shared->mutex, &relative_time);
        }
        should_ask_system = watch_starts_to_refuse_count == 0;
        if (!should_ask_system) watch_starts_to_refuse_count -= 1;
    }
    pthread_mutex_unlock(&shared->mutex);

    // A stream holds its file descriptors from the moment it is made: without the reserve none is.
    bool is_reserve_kept = is_wanted && (!should_ask_system || watch_descriptor_reserve_is_kept(root));
    if (is_reserve_kept && should_ask_system) {
        pthread_mutex_lock(&shared->mutex);
        // Counted even when the watch was removed during the delay: the system is asked all the same,
        // as it is when a watch is removed while the system takes its time.
        if (key / WATCH_KEY_ID_COUNT > watch_destroyed_key_count) watch_asked_start_count += 1;
        pthread_mutex_unlock(&shared->mutex);
    }
    FSEventStreamRef stream = is_reserve_kept ? watch_stream_start(key, root, should_ask_system) : nullptr;

    pthread_mutex_lock(&shared->mutex);
    bool is_current = is_wanted && watch_stream->key == key;
    bool should_repeat = false;
    if (is_current && stream != nullptr) {
        watch_stream->state = WatchState::Started;
        watch_stream->stream = stream;
        stream = nullptr;
        if (watch_stream->is_late) platform_watch_add_change((uint32_t)(key % WATCH_KEY_ID_COUNT), {}, true);
        watch_stream->is_refused = false;
    } else if (is_current) {
        watch_stream->state = WatchState::Refused;
        // The call has returned: whoever asks in every frame gets a frame to ask in.
        if (watch_stream->is_late && !watch_stream->is_refused) shared->is_wake_pending.store(true);
        watch_stream->is_refused = true;
        watch_stream->is_late = true;
        should_repeat = true;
    }
    is_watch_start_in_progress = false;
    watch_queued_start_count -= 1;
    if (!should_repeat) watch_unfinished_start_count -= 1;
    uint64_t retry_nanoseconds = watch_retry_nanoseconds;
    pthread_cond_signal(&shared->condition);
    pthread_mutex_unlock(&shared->mutex);

    // The watch was removed while the system was asked.
    if (stream != nullptr) dispatch_async_f(watch_queue, stream, watch_stream_end_started);
    if (should_repeat) {
        dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, (int64_t)retry_nanoseconds), watch_start_queue, context,
                         watch_start_repeat);
    }
}

static void watch_start_repeat(void *context) {
    PlatformShared *shared = &platform_shared;
    pthread_mutex_lock(&shared->mutex);
    watch_queued_start_count += 1;
    pthread_mutex_unlock(&shared->mutex);
    watch_start_run(context);
}

// Frees the id of a watch. The mutex must be held. Returns the stream that the caller has to end
// on the watch queue, or null.
static FSEventStreamRef watch_remove(uint32_t watch_id) {
    PlatformShared *shared = &platform_shared;
    WatchStream *watch_stream = &watch_streams[watch_id];
    FSEventStreamRef stream = watch_stream->stream;
    watch_stream->state = WatchState::Free;
    watch_stream->is_late = false;
    watch_stream->is_refused = false;
    watch_stream->key = 0;
    watch_stream->stream = nullptr;
    watch_stream->root_size = 0;
    Watch *watch = &shared->watches[watch_id];
    shared->pending_change_count -= watch->change_count - watch->delivered_change_count;
    watch->is_active = false;
    watch->change_count = 0;
    watch->delivered_change_count = 0;
    watch->text_size = 0;
    return stream;
}

uint32_t platform_watch_directory(String path) {
    PlatformShared *shared = &platform_shared;
    path = path_without_trailing_separators(path);
    if (!shared->is_created || path.size == 0 || path.size >= PLATFORM_PATH_SIZE_LIMIT || path.data[0] != '/')
        return INVALID_INDEX;
    if (string_find_byte(path, 0, 0) != INVALID_OFFSET) return INVALID_INDEX;
    uint8_t root[PLATFORM_PATH_SIZE_LIMIT];
    memcpy(root, path.data, path.size);
    root[path.size] = 0;
    struct stat status;
    if (stat((const char *)root, &status) != 0 || !S_ISDIR(status.st_mode)) return INVALID_INDEX;
    // The system takes no path that is not valid UTF-8, however often it is asked.
    CFStringRef root_string = CFStringCreateWithBytes(nullptr, path.data, (CFIndex)path.size, kCFStringEncodingUTF8, false);
    if (root_string == nullptr) return INVALID_INDEX;
    CFRelease(root_string);
    if (watch_queue == nullptr) {
        dispatch_queue_attr_t attributes =
            dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0);
        watch_queue = dispatch_queue_create("cx.watch", attributes);
        watch_start_queue = dispatch_queue_create("cx.watch.start", attributes);
    }

    pthread_mutex_lock(&shared->mutex);
    uint32_t watch_id = 0;
    while (watch_id < PLATFORM_WATCH_LIMIT && watch_streams[watch_id].state != WatchState::Free) watch_id += 1;
    if (watch_id == PLATFORM_WATCH_LIMIT) {
        pthread_mutex_unlock(&shared->mutex);
        return INVALID_INDEX;
    }
    WatchStream *watch_stream = &watch_streams[watch_id];
    watch_key_count += 1;
    uint64_t key = watch_key_count * WATCH_KEY_ID_COUNT + watch_id;
    watch_stream->key = key;
    watch_stream->is_late = false;
    watch_stream->is_refused = false;
    watch_stream->stream = nullptr;
    memcpy(watch_stream->root, root, path.size + 1);
    watch_stream->root_size = path.size;
    shared->watches[watch_id] = {};
    shared->watches[watch_id].is_active = true;
    if (are_watches_silent) {
        watch_stream->state = WatchState::Silent;
        pthread_mutex_unlock(&shared->mutex);
        return watch_id;
    }
    watch_stream->state = WatchState::Queued;
    // Starts are serial: behind an earlier one this one cannot be answered in time.
    bool should_wait = watch_queued_start_count == 0 || watch_start_wait_nanoseconds == UINT64_MAX;
    watch_queued_start_count += 1;
    watch_unfinished_start_count += 1;
    pthread_mutex_unlock(&shared->mutex);

    dispatch_async_f(watch_start_queue, (void *)(uintptr_t)key, watch_start_run);

    pthread_mutex_lock(&shared->mutex);
    uint64_t wait_start_nanoseconds = time_now_nanoseconds();
    uint64_t deadline_nanoseconds = UINT64_MAX;
    if (watch_start_wait_nanoseconds != UINT64_MAX) {
        uint64_t waited_nanoseconds = minimum(shared->watch_start_waited_nanoseconds, watch_start_wait_nanoseconds);
        if (waited_nanoseconds == watch_start_wait_nanoseconds) should_wait = false;
        deadline_nanoseconds = wait_start_nanoseconds + watch_start_wait_nanoseconds - waited_nanoseconds;
    }
    bool has_waited = false;
    while (should_wait && !watch_stream->is_refused &&
           (watch_stream->state == WatchState::Queued || watch_stream->state == WatchState::Starting)) {
        should_wait = platform_condition_wait(deadline_nanoseconds);
        has_waited = true;
    }
    if (has_waited) shared->watch_start_waited_nanoseconds += time_now_nanoseconds() - wait_start_nanoseconds;
    if (has_waited && !should_wait) watch_unanswered_wait_count += 1;
    if (watch_stream->state != WatchState::Started) watch_stream->is_late = true;
    pthread_mutex_unlock(&shared->mutex);
    return watch_id;
}

bool platform_watch_is_refused(uint32_t watch_id) {
    PlatformShared *shared = &platform_shared;
    if (watch_id >= PLATFORM_WATCH_LIMIT) return false;
    pthread_mutex_lock(&shared->mutex);
    bool is_refused = watch_streams[watch_id].is_refused;
    pthread_mutex_unlock(&shared->mutex);
    return is_refused;
}

void platform_unwatch_directory(uint32_t watch_id) {
    PlatformShared *shared = &platform_shared;
    if (watch_id >= PLATFORM_WATCH_LIMIT) return;
    pthread_mutex_lock(&shared->mutex);
    FSEventStreamRef stream = watch_streams[watch_id].state != WatchState::Free ? watch_remove(watch_id) : nullptr;
    pthread_mutex_unlock(&shared->mutex);
    if (stream != nullptr) dispatch_async_f(watch_queue, stream, watch_stream_end_started);
}

void platform_watches_destroy() {
    PlatformShared *shared = &platform_shared;
    FSEventStreamRef streams[PLATFORM_WATCH_LIMIT];
    pthread_mutex_lock(&shared->mutex);
    for (uint32_t watch_id = 0; watch_id < PLATFORM_WATCH_LIMIT; watch_id += 1) {
        streams[watch_id] = watch_streams[watch_id].state != WatchState::Free ? watch_remove(watch_id) : nullptr;
    }
    watch_destroyed_key_count = watch_key_count;
    watch_asked_start_count = 0;
    watch_unanswered_wait_count = 0;
    pthread_mutex_unlock(&shared->mutex);
    for (uint32_t watch_id = 0; watch_id < PLATFORM_WATCH_LIMIT; watch_id += 1) {
        if (streams[watch_id] != nullptr) dispatch_async_f(watch_queue, streams[watch_id], watch_stream_end_started);
    }
}

void platform_test_set_watch_start_delay(uint64_t delay_nanoseconds) {
    PlatformShared *shared = &platform_shared;
    pthread_mutex_lock(&shared->mutex);
    watch_start_delay_nanoseconds = delay_nanoseconds;
    pthread_cond_broadcast(&watch_start_condition);
    pthread_mutex_unlock(&shared->mutex);
}

void platform_test_set_watch_start_wait(uint64_t wait_nanoseconds) {
    PlatformShared *shared = &platform_shared;
    pthread_mutex_lock(&shared->mutex);
    watch_start_wait_nanoseconds = wait_nanoseconds;
    pthread_mutex_unlock(&shared->mutex);
}

void platform_test_set_watch_report_delay(uint64_t delay_nanoseconds) {
    PlatformShared *shared = &platform_shared;
    pthread_mutex_lock(&shared->mutex);
    watch_report_delay_nanoseconds = delay_nanoseconds;
    pthread_mutex_unlock(&shared->mutex);
}

void platform_test_refuse_watch_starts(uint32_t start_count, uint64_t retry_nanoseconds) {
    PlatformShared *shared = &platform_shared;
    pthread_mutex_lock(&shared->mutex);
    watch_starts_to_refuse_count = start_count;
    watch_retry_nanoseconds = retry_nanoseconds;
    pthread_mutex_unlock(&shared->mutex);
}

void platform_test_silence_watches(bool should_silence) {
    PlatformShared *shared = &platform_shared;
    pthread_mutex_lock(&shared->mutex);
    are_watches_silent = should_silence;
    pthread_mutex_unlock(&shared->mutex);
}

bool platform_test_is_watch_late(uint32_t watch_id) {
    PlatformShared *shared = &platform_shared;
    pthread_mutex_lock(&shared->mutex);
    bool is_late = watch_id < PLATFORM_WATCH_LIMIT && watch_streams[watch_id].is_late;
    pthread_mutex_unlock(&shared->mutex);
    return is_late;
}

bool platform_test_is_watch_start_in_progress() {
    PlatformShared *shared = &platform_shared;
    pthread_mutex_lock(&shared->mutex);
    bool is_in_progress = is_watch_start_in_progress;
    pthread_mutex_unlock(&shared->mutex);
    return is_in_progress;
}

uint64_t platform_test_asked_watch_start_count() {
    PlatformShared *shared = &platform_shared;
    pthread_mutex_lock(&shared->mutex);
    uint64_t count = watch_asked_start_count;
    pthread_mutex_unlock(&shared->mutex);
    return count;
}

uint64_t platform_test_unanswered_watch_wait_count() {
    PlatformShared *shared = &platform_shared;
    pthread_mutex_lock(&shared->mutex);
    uint64_t count = watch_unanswered_wait_count;
    pthread_mutex_unlock(&shared->mutex);
    return count;
}

uint32_t platform_test_unfinished_watch_start_count() {
    PlatformShared *shared = &platform_shared;
    pthread_mutex_lock(&shared->mutex);
    uint32_t count = watch_unfinished_start_count;
    pthread_mutex_unlock(&shared->mutex);
    return count;
}
