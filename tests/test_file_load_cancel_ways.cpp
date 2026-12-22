#include <atomic>

#include "file/file_internal.h"
#include "file_test_helpers.h"

// A load that is asked to stop, in every way a file is loaded: into memory, through a private
// copy that is a clone or a full copy, of a file that another program appends to meanwhile, and
// before it began. What is judged is the work the load reported behind the request
// (JobControl.done_size) and, for the pass over the text that reports none, the processor time of
// its thread against what the same pass of the same file took in the same run. The clock is only
// printed.

static TestFiles files;

constexpr uint64_t MEMORY_FILE_SIZE = 48ull << 20;
constexpr uint64_t MAPPED_FILE_SIZE = 96ull << 20;
constexpr uint32_t ATTEMPT_LIMIT = 16;

// Watches a load from another thread and asks it to stop.
struct Asker {
    JobControl *control;
    pthread_t load_thread;
    // It asks once the load has reported this much, in an attempt behind this many that started
    // over, and its thread has then worked this much longer.
    uint64_t wanted_done_size;
    uint32_t wanted_restart_count;
    uint64_t wanted_thread_nanoseconds;
    std::atomic<bool> is_load_over;
    std::atomic<bool> has_asked;
    // Read behind the request: the load had reported at most this when it could first see it.
    std::atomic<uint64_t> asked_done_size;
    // The processor time of the load's thread when it had reported the wanted size, and in front
    // of the request.
    std::atomic<uint64_t> reached_thread_nanoseconds;
    std::atomic<uint64_t> asked_thread_nanoseconds;
    std::atomic<uint64_t> asked_nanoseconds;
};

static void *asker_run(void *argument) {
    Asker *asker = (Asker *)argument;
    uint64_t last_done_size = 0;
    uint32_t restart_count = 0;
    // Without a sleep: the request comes within the transfer that reaches the wanted size.
    for (;;) {
        if (asker->is_load_over.load()) return nullptr;
        uint64_t done_size = asker->control->done_size.load();
        restart_count += done_size < last_done_size ? 1 : 0;
        last_done_size = done_size;
        if (restart_count >= asker->wanted_restart_count && done_size >= asker->wanted_done_size) break;
    }
    uint64_t reached = test_thread_time_nanoseconds_of(asker->load_thread);
    asker->reached_thread_nanoseconds.store(reached);
    uint64_t now = reached;
    while (asker->wanted_thread_nanoseconds > 0 && now - reached < asker->wanted_thread_nanoseconds) {
        if (asker->is_load_over.load()) return nullptr;
        now = test_thread_time_nanoseconds_of(asker->load_thread);
    }
    asker->asked_thread_nanoseconds.store(now);
    asker->asked_nanoseconds.store(time_now_nanoseconds());
    asker->control->is_cancel_requested.store(true);
    asker->asked_done_size.store(asker->control->done_size.load());
    asker->has_asked.store(true);
    return nullptr;
}

struct AskedLoad {
    bool is_cancelled;
    uint64_t asked_done_size;
    uint64_t end_done_size;
    // Of the load's thread: from the request to the end, and from the wanted size to the end.
    uint64_t thread_nanoseconds;
    uint64_t reached_thread_nanoseconds;
    double seconds;
};

static bool content_is_empty(const FileContent *content) {
    FileContent empty = {};
    return memcmp((const void *)content, (const void *)&empty, sizeof(empty)) == 0;
}

// Loads `path` and asks the load to stop as `asker` says. A load that ended before it was asked
// has loaded the file: its content is given back here.
static AskedLoad load_and_ask(String path, uint64_t wanted_done_size, uint32_t wanted_restart_count,
                              uint64_t wanted_thread_nanoseconds) {
    JobControl control = {};
    Asker asker = {};
    asker.control = &control;
    asker.load_thread = pthread_self();
    asker.wanted_done_size = wanted_done_size;
    asker.wanted_restart_count = wanted_restart_count;
    asker.wanted_thread_nanoseconds = wanted_thread_nanoseconds;
    pthread_t thread;
    ASSERT(pthread_create(&thread, nullptr, asker_run, &asker) == 0);
    FileContent content = {};
    FileResult result = file_load(path, UINT64_MAX, &content, &control);
    uint64_t end_nanoseconds = time_now_nanoseconds();
    uint64_t end_thread_nanoseconds = test_thread_time_nanoseconds();
    AskedLoad load = {};
    load.end_done_size = control.done_size.load();
    asker.is_load_over.store(true);
    pthread_join(thread, nullptr);
    load.reached_thread_nanoseconds = end_thread_nanoseconds - asker.reached_thread_nanoseconds.load();
    if (result != FileResult::Cancelled) {
        CHECK(result == FileResult::Ok);
        file_content_destroy(&content);
        return load;
    }
    CHECK(asker.has_asked.load() && content_is_empty(&content));
    load.is_cancelled = true;
    load.asked_done_size = asker.asked_done_size.load();
    load.thread_nanoseconds = end_thread_nanoseconds - asker.asked_thread_nanoseconds.load();
    load.seconds = (double)(end_nanoseconds - asker.asked_nanoseconds.load()) / 1e9;
    return load;
}

static String make_sparse_file(const char *name, uint64_t size) {
    String path = test_path(&files, name);
    int32_t descriptor = open(test_c_string(path), O_CREAT | O_WRONLY | O_TRUNC, 0644);
    CHECK(descriptor >= 0 && ftruncate(descriptor, (off_t)size) == 0);
    if (descriptor >= 0) close(descriptor);
    return path;
}

static bool cache_is_empty() {
    uint32_t count = test_directory_entry_count(test_user_path(&files, "cache"));
    return count == 0 || count == UINT32_MAX;
}

// The file is read in transfers, and the request is looked at between two of them: behind the
// request the load reads one transfer at most, however it reads.
static void check_read_stops(const char *what, String path, uint64_t size, uint32_t wanted_restart_count) {
    uint64_t wanted_done_sizes[2] = {size / 4, size / 2};
    for (uint32_t index = 0; index < 2; index += 1) {
        AskedLoad load = {};
        for (uint32_t attempt = 0; attempt < ATTEMPT_LIMIT && !load.is_cancelled; attempt += 1) {
            load = load_and_ask(path, wanted_done_sizes[index], wanted_restart_count, 0);
        }
        CHECK(load.is_cancelled);
        if (!load.is_cancelled) continue;
        printf("  %s, asked at %llu MB of %llu MB: %llu MB read at the request, %llu MB at the end; %.2f ms of its thread "
               "behind the request, %.2f ms on the clock\n",
               what, (unsigned long long)(wanted_done_sizes[index] >> 20), (unsigned long long)(size >> 20),
               (unsigned long long)(load.asked_done_size >> 20), (unsigned long long)(load.end_done_size >> 20),
               (double)load.thread_nanoseconds / 1e6, load.seconds * 1e3);
        CHECK(load.end_done_size <= load.asked_done_size + FILE_TRANSFER_SIZE);
        CHECK(cache_is_empty());
    }
}

static void test_load_into_memory() {
    String path = make_sparse_file("memory.txt", MEMORY_FILE_SIZE);
    check_read_stops("into memory", path, MEMORY_FILE_SIZE, 0);
    unlink(test_c_string(path));
}

// CX_MEASURE_FULL=1 also copies 2 GB, to print what giving back a full copy of that size costs;
// a full copy is written to storage, a clone is not.
static void test_private_copies() {
    String path = make_sparse_file("mapped.txt", MAPPED_FILE_SIZE);
    check_read_stops("a clone", path, MAPPED_FILE_SIZE, 0);
    file_fault_is_clone_refused = true;
    check_read_stops("a full copy", path, MAPPED_FILE_SIZE, 0);
    unlink(test_c_string(path));
    const char *full = getenv("CX_MEASURE_FULL");
    if (full != nullptr && full[0] == '1' && test_is_measuring()) {
        path = make_sparse_file("large.txt", 2ull << 30);
        check_read_stops("a full copy", path, 2ull << 30, 0);
        unlink(test_c_string(path));
    }
    file_fault_is_clone_refused = false;
}

// Another program that appends to the file for as long as it is loaded.
struct Appender {
    int32_t descriptor;
    uint64_t offset;
    std::atomic<bool> should_stop;
};

static void *appender_run(void *argument) {
    Appender *appender = (Appender *)argument;
    while (!appender->should_stop.load()) {
        uint8_t byte = 'x';
        if (pwrite(appender->descriptor, &byte, 1, (off_t)appender->offset) == 1) appender->offset += 1;
        usleep(50);
    }
    return nullptr;
}

// A file that grows while it is read is read again from its start (file/file.h). The request is
// seen in whichever attempt it comes, and no attempt begins behind it.
static void test_files_that_grow() {
    const char *names[3] = {"growing in memory.txt", "growing clone.txt", "growing copy.txt"};
    uint64_t sizes[3] = {MEMORY_FILE_SIZE / 2, MAPPED_FILE_SIZE, MAPPED_FILE_SIZE};
    for (uint32_t index = 0; index < 3; index += 1) {
        String path = make_sparse_file(names[index], sizes[index]);
        Appender appender = {};
        appender.descriptor = open(test_c_string(path), O_WRONLY);
        appender.offset = sizes[index];
        CHECK(appender.descriptor >= 0);
        pthread_t thread;
        ASSERT(pthread_create(&thread, nullptr, appender_run, &appender) == 0);
        file_fault_is_clone_refused = index == 2;
        check_read_stops(names[index], path, sizes[index], 1);
        file_fault_is_clone_refused = false;
        appender.should_stop.store(true);
        pthread_join(thread, nullptr);
        close(appender.descriptor);
        unlink(test_c_string(path));
    }
}

// Asked before it begins: nothing is read and no private copy is made, whichever way the file
// would have been loaded.
static void test_asked_before_it_begins() {
    String paths[2] = {make_sparse_file("early memory.txt", MEMORY_FILE_SIZE),
                       make_sparse_file("early mapped.txt", MAPPED_FILE_SIZE)};
    for (uint32_t index = 0; index < 4; index += 1) {
        file_fault_is_clone_refused = index >= 2;
        JobControl control = {};
        control.is_cancel_requested.store(true);
        FileContent content = {};
        uint64_t start = test_thread_time_nanoseconds();
        CHECK(file_load(paths[index % 2], UINT64_MAX, &content, &control) == FileResult::Cancelled);
        uint64_t thread_nanoseconds = test_thread_time_nanoseconds() - start;
        CHECK(content_is_empty(&content) && control.done_size.load() == 0 && control.total_size.load() == 0);
        CHECK(cache_is_empty());
        // Not the reading of 48 MB, which takes milliseconds in every build.
        if (test_is_measuring()) CHECK(thread_nanoseconds < 1000000);
    }
    file_fault_is_clone_refused = false;
    unlink(test_c_string(paths[0]));
    unlink(test_c_string(paths[1]));
}

// The pass that looks at the text of a file that was read whole reports no work, so its thread
// is watched instead: asked an eighth of the way into that pass, the load must not go through the
// rest of it. What it still needs then is to give back the private copy, which costs a small part
// of what looking at all of it costs.
static void test_text_that_is_looked_at() {
    uint64_t size = test_is_measuring() ? 1ull << 30 : MAPPED_FILE_SIZE;
    String path = make_sparse_file("looked at.txt", size);
    // The whole pass, from the last byte that was read to the end of the load.
    uint64_t pass_nanoseconds = UINT64_MAX;
    for (uint32_t round = 0; round < 3; round += 1) {
        AskedLoad whole = load_and_ask(path, size, 0, UINT64_MAX);
        CHECK(!whole.is_cancelled);
        pass_nanoseconds = minimum(pass_nanoseconds, whole.reached_thread_nanoseconds);
    }
    AskedLoad load = {};
    for (uint32_t attempt = 0; attempt < ATTEMPT_LIMIT && !load.is_cancelled; attempt += 1) {
        load = load_and_ask(path, size, 0, pass_nanoseconds / 8);
    }
    CHECK(load.is_cancelled);
    printf("  the text of %llu MB is looked at in %.2f ms of its thread; asked %.2f ms into that, the load ended after "
           "%.2f ms of its thread (%.2f ms on the clock)\n",
           (unsigned long long)(size >> 20), (double)pass_nanoseconds / 1e6, (double)(pass_nanoseconds / 8) / 1e6,
           (double)load.thread_nanoseconds / 1e6, load.seconds * 1e3);
    if (test_is_measuring() && load.is_cancelled) CHECK(load.thread_nanoseconds < pass_nanoseconds / 2);
    CHECK(cache_is_empty());
    unlink(test_c_string(path));
}

int main() {
    test_files_begin(&files, 1ull << 20);
    test_load_into_memory();
    test_private_copies();
    test_files_that_grow();
    test_asked_before_it_begins();
    test_text_that_is_looked_at();
    test_files_end(&files);
    return test_finish("file_load_cancel_ways");
}
