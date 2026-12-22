#include <atomic>

#include "file/file_internal.h"
#include "file_test_helpers.h"

// A load of a large file that is asked to stop: how much it still reads, and what giving back
// the private copy costs its thread, which is what a quit waits for (app/job.h). Elapsed times
// are the clock and are only printed; what is judged is the bytes the load reported and the
// processor time of its thread. CX_MEASURE_FULL=1 loads a sparse file of 8 GB.

static TestFiles files;

// What giving back a private copy may cost the thread of a load in the plain run of the optimized
// build: several times what app/job.h states, so that only another order of cost fails.
constexpr uint64_t CANCELLED_LOAD_NANOSECONDS_LIMIT = 20000000;
constexpr uint64_t CANCELLED_LOAD_NANOSECONDS_PER_GIGABYTE_LIMIT = 40000000;

// A thread that asks the load to stop once it has reported a given amount of work.
struct Canceller {
    JobControl *control;
    uint64_t wanted_done_size;
    std::atomic<bool> is_load_finished;
    pthread_t load_thread;
    std::atomic<uint64_t> request_nanoseconds;
    std::atomic<uint64_t> request_thread_nanoseconds;   // the processor time of the load's thread at the request
    // Read behind the request: the load had reported at most this when it was asked.
    std::atomic<uint64_t> request_done_size;
};

static void *canceller_run(void *argument) {
    Canceller *canceller = (Canceller *)argument;
    // Without a sleep: the request comes within the megabyte that reaches the wanted size.
    while (canceller->control->done_size.load() < canceller->wanted_done_size && !canceller->is_load_finished.load()) {}
    canceller->request_nanoseconds.store(time_now_nanoseconds());
    canceller->request_thread_nanoseconds.store(test_thread_time_nanoseconds_of(canceller->load_thread));
    canceller->control->is_cancel_requested.store(true);
    canceller->request_done_size.store(canceller->control->done_size.load());
    return nullptr;
}

static bool content_is_empty(const FileContent *content) {
    FileContent empty = {};
    return memcmp((const void *)content, (const void *)&empty, sizeof(empty)) == 0;
}

// Loads the file and asks the load to stop when it has read `wanted_done_size` bytes. False when
// the load had ended before it was asked.
static bool load_is_cancelled(String path, uint64_t size, uint64_t wanted_done_size) {
    JobControl control = {};
    Canceller canceller = {};
    canceller.control = &control;
    canceller.wanted_done_size = wanted_done_size;
    canceller.load_thread = pthread_self();
    pthread_t thread;
    ASSERT(pthread_create(&thread, nullptr, canceller_run, &canceller) == 0);
    FileContent content = {};
    FileResult result = file_load(path, size, &content, &control);
    uint64_t end_nanoseconds = time_now_nanoseconds();
    uint64_t end_thread_nanoseconds = test_thread_time_nanoseconds();
    uint64_t end_done_size = control.done_size.load();
    canceller.is_load_finished.store(true);
    pthread_join(thread, nullptr);
    if (result != FileResult::Cancelled) {
        CHECK(result == FileResult::Ok);
        file_content_destroy(&content);
        return false;
    }
    uint64_t request_done_size = canceller.request_done_size.load();
    uint64_t thread_nanoseconds = end_thread_nanoseconds - canceller.request_thread_nanoseconds.load();
    printf("  asked to stop at %5llu MB of %5llu MB: returned %.2f ms after the request, %.2f ms of its thread; "
           "%llu MB read at the request, %llu MB at the end\n",
           (unsigned long long)(wanted_done_size >> 20), (unsigned long long)(size >> 20),
           (double)(end_nanoseconds - canceller.request_nanoseconds.load()) / 1e6, (double)thread_nanoseconds / 1e6,
           (unsigned long long)(request_done_size >> 20), (unsigned long long)(end_done_size >> 20));
    // The flag is looked at between two transfers: one more is all the load reads.
    CHECK(end_done_size <= request_done_size + FILE_TRANSFER_SIZE);
    CHECK(content_is_empty(&content));
    uint64_t limit =
        CANCELLED_LOAD_NANOSECONDS_LIMIT + (end_done_size >> 20) * CANCELLED_LOAD_NANOSECONDS_PER_GIGABYTE_LIMIT / 1024;
    if (test_is_measuring()) CHECK(thread_nanoseconds < limit);
    return true;
}

static void test_cancelled_load() {
    const char *full = getenv("CX_MEASURE_FULL");
    bool is_full = full != nullptr && full[0] == '1' && test_is_measuring();
    // Larger than FILE_MEMORY_LOAD_SIZE_LIMIT in every build, so that the file gets a private copy.
    uint64_t size = is_full ? 8ull << 30 : (test_is_measuring() ? 1ull << 30 : 96ull << 20);
    String path = test_path(&files, "sparse.txt");
    int32_t descriptor = open(test_c_string(path), O_CREAT | O_WRONLY | O_TRUNC, 0644);
    CHECK(descriptor >= 0 && ftruncate(descriptor, (off_t)size) == 0);
    if (descriptor >= 0) close(descriptor);

    FileContent content = {};
    uint64_t start = time_now_nanoseconds();
    CHECK(file_load(path, size, &content, nullptr) == FileResult::Ok && content.is_mapped);
    double load_seconds = test_seconds_since(start);
    TestTimes destroy_start = {time_now_nanoseconds(), test_thread_time_nanoseconds()};
    file_content_destroy(&content);
    printf("a sparse file of %llu MB: loaded in %.1f ms; its content given back in %.2f ms (%.2f ms of the thread)\n",
           (unsigned long long)(size >> 20), load_seconds * 1e3,
           (double)(time_now_nanoseconds() - destroy_start.clock_nanoseconds) / 1e6,
           (double)(test_thread_time_nanoseconds() - destroy_start.thread_nanoseconds) / 1e6);

    // While the private copy is read, and when all of it is read. That request comes before the
    // pass over the text has gone far: test_file_load_cancel_ways.cpp asks in the middle of it.
    uint64_t wanted_done_sizes[3] = {size / 4, size / 2, size};
    for (uint32_t index = 0; index < 3; index += 1) {
        bool is_cancelled = false;
        for (uint32_t attempt = 0; attempt < 8 && !is_cancelled; attempt += 1) {
            is_cancelled = load_is_cancelled(path, size, wanted_done_sizes[index]);
        }
        CHECK(is_cancelled);
    }
    // Asked before it starts: nothing is read.
    JobControl control = {};
    control.is_cancel_requested.store(true);
    CHECK(file_load(path, size, &content, &control) == FileResult::Cancelled && content_is_empty(&content));
    CHECK(control.done_size.load() == 0);
    CHECK(test_directory_entry_count(test_user_path(&files, "cache")) == 0);
    unlink(test_c_string(path));
}

int main() {
    test_files_begin(&files, 1ull << 20);
    test_cancelled_load();
    test_files_end(&files);
    return test_finish("file_load_cancel");
}
