#include "app/job_queue.h"

#include <atomic>
#include <cstdio>
#include <sched.h>
#include <unistd.h>

#include "base/memory.h"
#include "test.h"

// The application's side of the queue, reduced to what the checks need: a job table addressed by
// the queue's indices, worker threads, and a record per started job that outlives its table entry.
// Times are values of one atomic counter that every event increments, so all threads agree on the
// order of two events.

// More than the machine has cores, so that workers are also descheduled in the middle of a call.
constexpr uint32_t TEST_WORKER_LIMIT = 48;
constexpr uint32_t TEST_COUNTER_COUNT = 8;
constexpr uint64_t TEST_TIMEOUT_NANOSECONDS = (uint64_t)(TEST_PATIENCE_SECONDS * 1e9);

struct TestJob {
    uint32_t record_index;
    uint32_t spin_count;
    bool should_yield;
    uint32_t sleep_microseconds;
    // Counter the job increments when it begins; INVALID_INDEX for none.
    uint32_t arrival_counter_index;
    // Counter the job waits for until it reaches gate_target; INVALID_INDEX for none.
    uint32_t gate_counter_index;
    uint32_t gate_target;
    // Counter the worker waits for after job_queue_finish, before it returns to job_queue_wait,
    // until it reaches 1; INVALID_INDEX for none.
    uint32_t idle_gate_counter_index;
};

struct TestRecord {
    uint32_t job_index;
    uint32_t lane;
    uint32_t worker_index;
    uint32_t run_count;
    uint32_t take_count;
    bool has_timed_out;
    uint64_t wait_time;       // taken by the worker before the job_queue_wait that returned the job
    uint64_t begin_time;      // taken by the worker after job_queue_wait returned the job
    uint64_t end_time;        // taken by the worker before job_queue_finish
    uint64_t finished_time;   // taken by the worker after job_queue_finish returned
    uint64_t take_sequence;   // 0 for the first job the main thread took
    uint64_t work_result;
};

struct TestPool;

struct TestWorker {
    pthread_t thread;
    TestPool *pool;
    uint32_t worker_index;
    uint64_t executed_count;
};

struct TestPool {
    JobQueue queue;
    TestJob jobs[JOB_LIMIT];
    Arena arena;
    TestRecord *records;
    uint32_t record_count;
    uint32_t record_capacity;
    uint64_t taken_count;
    std::atomic<uint64_t> clock;
    std::atomic<uint32_t> counters[TEST_COUNTER_COUNT];
    std::atomic<uint32_t> ended_worker_count;
    TestWorker workers[TEST_WORKER_LIMIT];
    uint32_t worker_count;
};

[[noreturn]] static void test_abandon(const char *reason) {
    // Threads that are stuck cannot be joined, and the queue cannot be destroyed under them.
    fprintf(stderr, "test_app_job_queue: giving up: %s\n", reason);
    fflush(nullptr);
    _exit(1);
}

static std::atomic<bool> test_has_timed_out;

// The time at which a wait that begins now gives up. After the first timeout the run has failed,
// and every later wait gives up at once so that the run also ends soon.
static uint64_t test_deadline_begin(uint64_t timeout_nanoseconds) {
    return time_now_nanoseconds() + (test_has_timed_out.load() ? 0 : timeout_nanoseconds);
}

static bool test_deadline_has_passed(uint64_t deadline) {
    if (time_now_nanoseconds() <= deadline) return false;
    test_has_timed_out.store(true);
    return true;
}

static bool test_counter_wait_with_timeout(TestPool *pool, uint32_t counter_index, uint32_t target,
                                           uint64_t timeout_nanoseconds) {
    uint64_t deadline = test_deadline_begin(timeout_nanoseconds);
    while (pool->counters[counter_index].load() < target) {
        if (test_deadline_has_passed(deadline)) return false;
        sched_yield();
    }
    return true;
}

static bool test_counter_wait(TestPool *pool, uint32_t counter_index, uint32_t target) {
    return test_counter_wait_with_timeout(pool, counter_index, target, TEST_TIMEOUT_NANOSECONDS);
}

static void *test_worker_run(void *parameter) {
    TestWorker *worker = (TestWorker *)parameter;
    TestPool *pool = worker->pool;
    for (;;) {
        uint64_t wait_time = pool->clock.fetch_add(1);
        uint32_t job_index = job_queue_wait(&pool->queue);
        if (job_index == INVALID_INDEX) break;
        TestJob *job = &pool->jobs[job_index];
        TestRecord *record = &pool->records[job->record_index];
        record->wait_time = wait_time;
        record->begin_time = pool->clock.fetch_add(1);
        record->run_count += 1;
        record->worker_index = worker->worker_index;
        if (job->arrival_counter_index != INVALID_INDEX) pool->counters[job->arrival_counter_index].fetch_add(1);
        if (job->gate_counter_index != INVALID_INDEX) {
            record->has_timed_out = !test_counter_wait(pool, job->gate_counter_index, job->gate_target);
        }
        uint64_t work_state = job->record_index;
        for (uint32_t spin = 0; spin < job->spin_count; spin += 1) random_next(&work_state);
        record->work_result = work_state;
        if (job->should_yield) sched_yield();
        if (job->sleep_microseconds != 0) usleep(job->sleep_microseconds);
        worker->executed_count += 1;
        // After job_queue_finish the table entry may belong to the main thread again. The record's
        // finished_time is read only after the workers ended.
        uint32_t idle_gate_counter_index = job->idle_gate_counter_index;
        record->end_time = pool->clock.fetch_add(1);
        job_queue_finish(&pool->queue, job_index);
        record->finished_time = pool->clock.fetch_add(1);
        if (idle_gate_counter_index != INVALID_INDEX) {
            // Longer than the main thread waits for what this worker must not do meanwhile.
            test_counter_wait_with_timeout(pool, idle_gate_counter_index, 1, 3 * TEST_TIMEOUT_NANOSECONDS);
        }
    }
    pool->ended_worker_count.fetch_add(1);
    return nullptr;
}

static void test_pool_create(TestPool *pool, uint32_t record_capacity) {
    job_queue_create(&pool->queue);
    memset((void *)pool->jobs, 0, sizeof(pool->jobs));
    // Room for the records and for one uint32_t per record that a test may want beside them.
    pool->arena = arena_create((uint64_t)record_capacity * (sizeof(TestRecord) + sizeof(uint32_t)) + 4096);
    pool->records = arena_allocate_array<TestRecord>(&pool->arena, record_capacity);
    ASSERT(pool->records != nullptr);
    pool->record_count = 0;
    pool->record_capacity = record_capacity;
    pool->taken_count = 0;
    pool->clock.store(1);
    for (uint32_t counter_index = 0; counter_index < TEST_COUNTER_COUNT; counter_index += 1) {
        pool->counters[counter_index].store(0);
    }
    pool->ended_worker_count.store(0);
    memset((void *)pool->workers, 0, sizeof(pool->workers));
    pool->worker_count = 0;
}

static void test_pool_start_workers(TestPool *pool, uint32_t worker_count) {
    ASSERT(pool->worker_count == 0 && worker_count <= TEST_WORKER_LIMIT);
    pool->worker_count = worker_count;
    for (uint32_t worker_index = 0; worker_index < worker_count; worker_index += 1) {
        TestWorker *worker = &pool->workers[worker_index];
        worker->pool = pool;
        worker->worker_index = worker_index;
        int32_t result = pthread_create(&worker->thread, nullptr, test_worker_run, worker);
        ASSERT(result == 0);
    }
}

// Waits until every worker left its loop, which job_queue_close must bring about.
static void test_pool_join_workers(TestPool *pool) {
    uint64_t deadline = test_deadline_begin(TEST_TIMEOUT_NANOSECONDS);
    while (pool->ended_worker_count.load() < pool->worker_count) {
        if (test_deadline_has_passed(deadline)) test_abandon("worker threads did not end after job_queue_close");
        usleep(50);
    }
    for (uint32_t worker_index = 0; worker_index < pool->worker_count; worker_index += 1) {
        int32_t result = pthread_join(pool->workers[worker_index].thread, nullptr);
        ASSERT(result == 0);
    }
}

static void test_pool_destroy(TestPool *pool) {
    job_queue_destroy(&pool->queue);
    arena_destroy(&pool->arena);
}

static uint32_t test_queue_waiting_worker_count(JobQueue *queue) {
    pthread_mutex_lock(&queue->mutex);
    uint32_t waiting_worker_count = queue->waiting_worker_count;
    pthread_mutex_unlock(&queue->mutex);
    return waiting_worker_count;
}

static JobState test_queue_state(JobQueue *queue, uint32_t job_index) {
    pthread_mutex_lock(&queue->mutex);
    JobState state = queue->states[job_index];
    pthread_mutex_unlock(&queue->mutex);
    return state;
}

static bool test_queue_wait_for_waiting_workers(JobQueue *queue, uint32_t worker_count) {
    uint64_t deadline = test_deadline_begin(TEST_TIMEOUT_NANOSECONDS);
    while (test_queue_waiting_worker_count(queue) != worker_count) {
        if (test_deadline_has_passed(deadline)) return false;
        sched_yield();
    }
    return true;
}

static bool test_queue_wait_for_unfinished_count(JobQueue *queue, uint32_t unfinished_count) {
    uint64_t deadline = test_deadline_begin(TEST_TIMEOUT_NANOSECONDS);
    while (job_queue_unfinished_count(queue) != unfinished_count) {
        if (test_deadline_has_passed(deadline)) return false;
        sched_yield();
    }
    return true;
}

// Describes and starts one job; returns the index of its record.
static uint32_t test_pool_start_job(TestPool *pool, uint32_t lane, TestJob job) {
    uint32_t job_index = job_queue_allocate(&pool->queue);
    ASSERT(job_index != INVALID_INDEX && pool->record_count < pool->record_capacity);
    uint32_t record_index = pool->record_count;
    pool->record_count += 1;
    pool->records[record_index].job_index = job_index;
    pool->records[record_index].lane = lane;
    job.record_index = record_index;
    pool->jobs[job_index] = job;
    job_queue_start(&pool->queue, job_index, lane);
    return record_index;
}

// Takes one finished job without waiting, counts and releases it; returns the index of its record,
// or INVALID_INDEX when no job is finished.
static uint32_t test_pool_take_job(TestPool *pool) {
    uint32_t job_index = job_queue_take_finished(&pool->queue);
    if (job_index == INVALID_INDEX) return INVALID_INDEX;
    uint32_t record_index = pool->jobs[job_index].record_index;
    TestRecord *record = &pool->records[record_index];
    CHECK(record->job_index == job_index);
    CHECK(test_queue_state(&pool->queue, job_index) == JobState::Taken);
    record->take_count += 1;
    record->take_sequence = pool->taken_count;
    pool->taken_count += 1;
    job_queue_release(&pool->queue, job_index);
    return record_index;
}

// As test_pool_take_job, but waits for a job to finish; INVALID_INDEX after the timeout.
static uint32_t test_pool_wait_and_take_job(TestPool *pool) {
    uint64_t deadline = test_deadline_begin(TEST_TIMEOUT_NANOSECONDS);
    for (;;) {
        uint32_t record_index = test_pool_take_job(pool);
        if (record_index != INVALID_INDEX) return record_index;
        if (test_deadline_has_passed(deadline)) return INVALID_INDEX;
        sched_yield();
    }
}

constexpr TestJob TEST_JOB_EMPTY = {0, 0, false, 0, INVALID_INDEX, INVALID_INDEX, 0, INVALID_INDEX};

static TestJob test_job_gated(uint32_t arrival_counter_index, uint32_t gate_counter_index, uint32_t gate_target) {
    TestJob job = TEST_JOB_EMPTY;
    job.arrival_counter_index = arrival_counter_index;
    job.gate_counter_index = gate_counter_index;
    job.gate_target = gate_target;
    return job;
}

static bool test_queue_is_zero_filled(const JobQueue *queue) {
    const uint8_t *bytes = (const uint8_t *)queue;
    for (uint64_t offset = 0; offset < sizeof(*queue); offset += 1) {
        if (bytes[offset] != 0) return false;
    }
    return true;
}

static void test_create_and_destroy() {
    JobQueue queue;
    memset((void *)&queue, 0, sizeof(queue));
    job_queue_destroy(&queue);
    CHECK(test_queue_is_zero_filled(&queue));

    job_queue_create(&queue);
    CHECK(queue.is_created);
    CHECK(job_queue_unfinished_count(&queue) == 0);
    CHECK(job_queue_take_finished(&queue) == INVALID_INDEX);
    for (uint32_t job_index = 0; job_index < JOB_LIMIT; job_index += 1) {
        CHECK(test_queue_state(&queue, job_index) == JobState::Free);
    }
    job_queue_close(&queue);
    job_queue_destroy(&queue);
    CHECK(test_queue_is_zero_filled(&queue));
    job_queue_destroy(&queue);
    CHECK(test_queue_is_zero_filled(&queue));
}

static void test_allocation_limit() {
    JobQueue queue;
    job_queue_create(&queue);
    bool is_allocated[JOB_LIMIT] = {};
    for (uint32_t count = 0; count < JOB_LIMIT; count += 1) {
        uint32_t job_index = job_queue_allocate(&queue);
        CHECK(job_index < JOB_LIMIT);
        if (job_index >= JOB_LIMIT) break;
        CHECK(!is_allocated[job_index]);
        is_allocated[job_index] = true;
        CHECK(test_queue_state(&queue, job_index) == JobState::Preparing);
    }
    CHECK(job_queue_allocate(&queue) == INVALID_INDEX);
    CHECK(job_queue_allocate(&queue) == INVALID_INDEX);
    CHECK(job_queue_unfinished_count(&queue) == 0);

    job_queue_release(&queue, 100);
    CHECK(test_queue_state(&queue, 100) == JobState::Free);
    CHECK(job_queue_allocate(&queue) == 100);
    CHECK(job_queue_allocate(&queue) == INVALID_INDEX);

    job_queue_start(&queue, 7, JOB_LANE_NONE);
    job_queue_start(&queue, 255, 3);
    job_queue_start(&queue, 0, 3);
    CHECK(job_queue_unfinished_count(&queue) == 3);
    CHECK(job_queue_allocate(&queue) == INVALID_INDEX);
    CHECK(job_queue_take_finished(&queue) == INVALID_INDEX);
    for (uint32_t job_index = 0; job_index < JOB_LIMIT; job_index += 1) {
        if (job_index != 7 && job_index != 255 && job_index != 0) job_queue_release(&queue, job_index);
    }
    CHECK(job_queue_unfinished_count(&queue) == 3);
    uint32_t free_index = job_queue_allocate(&queue);
    CHECK(free_index < JOB_LIMIT && free_index != 7 && free_index != 255 && free_index != 0);
    if (free_index < JOB_LIMIT) job_queue_release(&queue, free_index);
    job_queue_close(&queue);
    job_queue_destroy(&queue);
}

// Finished and Taken jobs still occupy their table entries.
static void test_allocation_limit_with_finished_jobs() {
    TestPool pool;
    test_pool_create(&pool, JOB_LIMIT + 1);
    test_pool_start_workers(&pool, 4);
    for (uint32_t count = 0; count < JOB_LIMIT; count += 1)
        test_pool_start_job(&pool, count % 3 == 0 ? 9 : JOB_LANE_NONE, TEST_JOB_EMPTY);
    CHECK(job_queue_allocate(&pool.queue) == INVALID_INDEX);
    CHECK(test_queue_wait_for_unfinished_count(&pool.queue, 0));
    CHECK(job_queue_allocate(&pool.queue) == INVALID_INDEX);

    uint32_t taken_index = job_queue_take_finished(&pool.queue);
    CHECK(taken_index != INVALID_INDEX);
    CHECK(job_queue_allocate(&pool.queue) == INVALID_INDEX);
    if (taken_index != INVALID_INDEX) {
        job_queue_release(&pool.queue, taken_index);
        CHECK(job_queue_allocate(&pool.queue) == taken_index);
        CHECK(job_queue_allocate(&pool.queue) == INVALID_INDEX);
        job_queue_release(&pool.queue, taken_index);
    }
    for (uint32_t count = 1; count < JOB_LIMIT; count += 1) CHECK(test_pool_take_job(&pool) != INVALID_INDEX);
    CHECK(job_queue_take_finished(&pool.queue) == INVALID_INDEX);
    for (uint32_t record_index = 0; record_index < pool.record_count; record_index += 1) {
        CHECK(pool.records[record_index].run_count == 1);
    }
    job_queue_close(&pool.queue);
    test_pool_join_workers(&pool);
    test_pool_destroy(&pool);
}

static void test_release_preparing_job() {
    JobQueue queue;
    job_queue_create(&queue);
    uint32_t first_index = job_queue_allocate(&queue);
    uint32_t second_index = job_queue_allocate(&queue);
    CHECK(first_index != INVALID_INDEX && second_index != INVALID_INDEX && first_index != second_index);
    job_queue_release(&queue, first_index);
    CHECK(test_queue_state(&queue, first_index) == JobState::Free);
    CHECK(test_queue_state(&queue, second_index) == JobState::Preparing);
    CHECK(job_queue_unfinished_count(&queue) == 0);
    CHECK(job_queue_take_finished(&queue) == INVALID_INDEX);
    uint32_t third_index = job_queue_allocate(&queue);
    CHECK(third_index != INVALID_INDEX && third_index != second_index);
    job_queue_release(&queue, third_index);
    job_queue_release(&queue, second_index);
    CHECK(test_queue_state(&queue, second_index) == JobState::Free);
    job_queue_close(&queue);
    job_queue_destroy(&queue);
}

// One worker is busy while jobs of several lanes are started: it must run them in start order,
// whatever their lanes and table indices are.
static void test_single_worker_runs_in_start_order() {
    constexpr uint32_t JOB_COUNT = 60;
    TestPool pool;
    test_pool_create(&pool, JOB_COUNT + 1);
    test_pool_start_workers(&pool, 1);
    test_pool_start_job(&pool, JOB_LANE_NONE, test_job_gated(1, 0, 1));
    CHECK(test_counter_wait(&pool, 1, 1));
    CHECK(job_queue_unfinished_count(&pool.queue) == 1);

    // Table entries that are held back and released halfway give the later jobs the lower indices.
    constexpr uint32_t HELD_COUNT = 20;
    uint32_t held_indices[HELD_COUNT];
    for (uint32_t held = 0; held < HELD_COUNT; held += 1) held_indices[held] = job_queue_allocate(&pool.queue);
    uint64_t random_state = 11;
    for (uint32_t count = 0; count < JOB_COUNT; count += 1) {
        if (count == JOB_COUNT / 2) {
            for (uint32_t held = 0; held < HELD_COUNT; held += 1) job_queue_release(&pool.queue, held_indices[held]);
        }
        uint64_t random = random_next(&random_state);
        uint32_t lane = random % 3 == 0 ? JOB_LANE_NONE : (uint32_t)(random >> 8) % 4;
        test_pool_start_job(&pool, lane, TEST_JOB_EMPTY);
    }
    CHECK(pool.records[JOB_COUNT / 2 + 1].job_index < pool.records[1].job_index);
    CHECK(job_queue_unfinished_count(&pool.queue) == JOB_COUNT + 1);
    CHECK(job_queue_take_finished(&pool.queue) == INVALID_INDEX);
    pool.counters[0].store(1);

    for (uint32_t count = 0; count < JOB_COUNT + 1; count += 1) {
        uint32_t record_index = test_pool_wait_and_take_job(&pool);
        CHECK(record_index == count);
    }
    CHECK(job_queue_unfinished_count(&pool.queue) == 0);
    job_queue_close(&pool.queue);
    test_pool_join_workers(&pool);
    for (uint32_t record_index = 0; record_index < pool.record_count; record_index += 1) {
        TestRecord *record = &pool.records[record_index];
        CHECK(record->run_count == 1 && record->take_count == 1 && !record->has_timed_out);
        if (record_index > 0) CHECK(pool.records[record_index - 1].finished_time < record->begin_time);
    }
    CHECK(pool.workers[0].executed_count == JOB_COUNT + 1);
    test_pool_destroy(&pool);
}

// Jobs without a lane must all be Running at the same time: each waits until all have begun.
static void test_jobs_without_lane_run_in_parallel() {
    TestPool pool;
    test_pool_create(&pool, TEST_WORKER_LIMIT);
    test_pool_start_workers(&pool, TEST_WORKER_LIMIT);
    for (uint32_t count = 0; count < TEST_WORKER_LIMIT; count += 1) {
        test_pool_start_job(&pool, JOB_LANE_NONE, test_job_gated(0, 0, TEST_WORKER_LIMIT));
    }
    for (uint32_t count = 0; count < TEST_WORKER_LIMIT; count += 1)
        CHECK(test_pool_wait_and_take_job(&pool) != INVALID_INDEX);
    job_queue_close(&pool.queue);
    test_pool_join_workers(&pool);
    bool has_worker_run[TEST_WORKER_LIMIT] = {};
    uint64_t last_begin_time = 0;
    uint64_t first_end_time = UINT64_MAX;
    for (uint32_t record_index = 0; record_index < pool.record_count; record_index += 1) {
        TestRecord *record = &pool.records[record_index];
        CHECK(record->run_count == 1 && record->take_count == 1 && !record->has_timed_out);
        CHECK(!has_worker_run[record->worker_index]);
        has_worker_run[record->worker_index] = true;
        last_begin_time = maximum(last_begin_time, record->begin_time);
        first_end_time = minimum(first_end_time, record->end_time);
    }
    CHECK(last_begin_time < first_end_time);
    test_pool_destroy(&pool);
}

// Jobs that end in an order the test dictates must be taken in that order, whatever their indices.
static void test_take_order_is_finish_order() {
    constexpr uint32_t JOB_COUNT = 6;
    constexpr uint32_t ROUND_COUNT = 20;
    TestPool pool;
    test_pool_create(&pool, JOB_COUNT * ROUND_COUNT);
    test_pool_start_workers(&pool, JOB_COUNT);
    uint64_t random_state = 5;
    for (uint32_t round = 0; round < ROUND_COUNT; round += 1) {
        for (uint32_t counter_index = 0; counter_index < TEST_COUNTER_COUNT; counter_index += 1)
            pool.counters[counter_index].store(0);
        uint32_t record_indices[JOB_COUNT];
        for (uint32_t count = 0; count < JOB_COUNT; count += 1) {
            record_indices[count] = test_pool_start_job(&pool, JOB_LANE_NONE, test_job_gated(JOB_COUNT, count, 1));
        }
        CHECK(test_counter_wait(&pool, JOB_COUNT, JOB_COUNT));
        CHECK(job_queue_unfinished_count(&pool.queue) == JOB_COUNT);

        uint32_t finish_order[JOB_COUNT];
        for (uint32_t count = 0; count < JOB_COUNT; count += 1) finish_order[count] = count;
        for (uint32_t count = JOB_COUNT - 1; count > 0; count -= 1) {
            uint32_t other = (uint32_t)(random_next(&random_state) % (count + 1));
            uint32_t swapped = finish_order[count];
            finish_order[count] = finish_order[other];
            finish_order[other] = swapped;
        }
        for (uint32_t count = 0; count < JOB_COUNT; count += 1) {
            pool.counters[finish_order[count]].store(1);
            CHECK(test_queue_wait_for_unfinished_count(&pool.queue, JOB_COUNT - 1 - count));
        }
        for (uint32_t count = 0; count < JOB_COUNT; count += 1) {
            uint32_t record_index = test_pool_take_job(&pool);
            CHECK(record_index == record_indices[finish_order[count]]);
            if (record_index != record_indices[finish_order[count]]) printf("  seed 5 round %u\n", round);
        }
        CHECK(job_queue_take_finished(&pool.queue) == INVALID_INDEX);
    }
    job_queue_close(&pool.queue);
    test_pool_join_workers(&pool);
    for (uint32_t record_index = 0; record_index < pool.record_count; record_index += 1) {
        CHECK(pool.records[record_index].run_count == 1 && !pool.records[record_index].has_timed_out);
    }
    test_pool_destroy(&pool);
}

// While a job of lane 7 is Running, the other worker runs the jobs of other lanes in start order
// and leaves the later jobs of lane 7 alone.
static void test_lane_blocks_only_its_own_jobs() {
    TestPool pool;
    test_pool_create(&pool, 6);
    test_pool_start_workers(&pool, 2);
    uint32_t first_of_lane = test_pool_start_job(&pool, 7, test_job_gated(1, 0, 1));
    CHECK(test_counter_wait(&pool, 1, 1));
    uint32_t second_of_lane = test_pool_start_job(&pool, 7, TEST_JOB_EMPTY);
    uint32_t first_of_other_lane = test_pool_start_job(&pool, 8, TEST_JOB_EMPTY);
    uint32_t without_lane = test_pool_start_job(&pool, JOB_LANE_NONE, TEST_JOB_EMPTY);
    uint32_t second_of_other_lane = test_pool_start_job(&pool, 8, TEST_JOB_EMPTY);
    uint32_t third_of_lane = test_pool_start_job(&pool, 7, TEST_JOB_EMPTY);

    CHECK(test_pool_wait_and_take_job(&pool) == first_of_other_lane);
    CHECK(test_pool_wait_and_take_job(&pool) == without_lane);
    CHECK(test_pool_wait_and_take_job(&pool) == second_of_other_lane);
    CHECK(test_queue_wait_for_waiting_workers(&pool.queue, 1));
    CHECK(job_queue_unfinished_count(&pool.queue) == 3);
    CHECK(job_queue_take_finished(&pool.queue) == INVALID_INDEX);
    CHECK(test_queue_state(&pool.queue, pool.records[first_of_lane].job_index) == JobState::Running);
    CHECK(test_queue_state(&pool.queue, pool.records[second_of_lane].job_index) == JobState::Queued);
    CHECK(test_queue_state(&pool.queue, pool.records[third_of_lane].job_index) == JobState::Queued);
    CHECK(pool.records[second_of_lane].run_count == 0 && pool.records[third_of_lane].run_count == 0);

    pool.counters[0].store(1);
    CHECK(test_pool_wait_and_take_job(&pool) == first_of_lane);
    CHECK(test_pool_wait_and_take_job(&pool) == second_of_lane);
    CHECK(test_pool_wait_and_take_job(&pool) == third_of_lane);
    job_queue_close(&pool.queue);
    test_pool_join_workers(&pool);

    TestRecord *records = pool.records;
    uint32_t free_worker_index = records[first_of_other_lane].worker_index;
    CHECK(free_worker_index != records[first_of_lane].worker_index);
    CHECK(records[without_lane].worker_index == free_worker_index);
    CHECK(records[second_of_other_lane].worker_index == free_worker_index);
    CHECK(records[first_of_other_lane].finished_time < records[without_lane].begin_time);
    CHECK(records[without_lane].finished_time < records[second_of_other_lane].begin_time);
    CHECK(records[second_of_other_lane].end_time < records[first_of_lane].end_time);
    CHECK(records[first_of_lane].end_time < records[second_of_lane].begin_time);
    CHECK(records[second_of_lane].end_time < records[third_of_lane].begin_time);
    for (uint32_t record_index = 0; record_index < pool.record_count; record_index += 1) {
        CHECK(records[record_index].run_count == 1 && records[record_index].take_count == 1 &&
              !records[record_index].has_timed_out);
    }
    test_pool_destroy(&pool);
}

// TEST_WORKER_LIMIT workers and one lane: the jobs still run one at a time, in start order.
static void test_one_lane_with_many_workers() {
    constexpr uint32_t JOB_COUNT = 200;
    TestPool pool;
    test_pool_create(&pool, JOB_COUNT);
    test_pool_start_workers(&pool, TEST_WORKER_LIMIT);
    for (uint32_t count = 0; count < JOB_COUNT; count += 1) {
        TestJob job = TEST_JOB_EMPTY;
        job.should_yield = count % 2 == 0;
        job.spin_count = count % 7;
        test_pool_start_job(&pool, UINT32_MAX - 1, job);
    }
    for (uint32_t count = 0; count < JOB_COUNT; count += 1) CHECK(test_pool_wait_and_take_job(&pool) == count);
    job_queue_close(&pool.queue);
    test_pool_join_workers(&pool);
    for (uint32_t record_index = 0; record_index < pool.record_count; record_index += 1) {
        CHECK(pool.records[record_index].run_count == 1 && pool.records[record_index].take_count == 1);
        if (record_index > 0) CHECK(pool.records[record_index - 1].end_time < pool.records[record_index].begin_time);
    }
    test_pool_destroy(&pool);
}

// The worker that finished a job is kept from returning to job_queue_wait, so the job that the
// finish unblocked can only run if the finish woke the worker that was waiting.
static void test_finish_wakes_waiting_worker() {
    TestPool pool;
    test_pool_create(&pool, 2);
    test_pool_start_workers(&pool, 2);
    // Both workers wait before the first job is started, so its start wakes one of them and the
    // other one stays asleep. A worker that was woken but found the job gone would count as waiting
    // until it has looked at the queue again, and could then pick up the second job on its own.
    CHECK(test_queue_wait_for_waiting_workers(&pool.queue, 2));
    TestJob job = test_job_gated(1, 0, 1);
    job.idle_gate_counter_index = 2;
    uint32_t first_of_lane = test_pool_start_job(&pool, 4, job);
    CHECK(test_counter_wait(&pool, 1, 1));
    uint32_t second_of_lane = test_pool_start_job(&pool, 4, TEST_JOB_EMPTY);
    CHECK(test_queue_wait_for_waiting_workers(&pool.queue, 1));
    usleep(20000);
    CHECK(job_queue_unfinished_count(&pool.queue) == 2);
    pool.counters[0].store(1);
    CHECK(test_pool_wait_and_take_job(&pool) == first_of_lane);
    CHECK(test_pool_wait_and_take_job(&pool) == second_of_lane);
    CHECK(pool.records[second_of_lane].run_count == 1);
    CHECK(pool.records[second_of_lane].worker_index != pool.records[first_of_lane].worker_index);
    pool.counters[2].store(1);
    job_queue_close(&pool.queue);
    test_pool_join_workers(&pool);
    CHECK(pool.records[first_of_lane].end_time < pool.records[second_of_lane].begin_time);
    test_pool_destroy(&pool);
}

// As test_pool_start_job, for a background job.
static uint32_t test_pool_start_background_job(TestPool *pool, uint32_t lane, TestJob job) {
    uint32_t job_index = job_queue_allocate(&pool->queue);
    ASSERT(job_index != INVALID_INDEX && pool->record_count < pool->record_capacity);
    uint32_t record_index = pool->record_count;
    pool->record_count += 1;
    pool->records[record_index].job_index = job_index;
    pool->records[record_index].lane = lane;
    job.record_index = record_index;
    pool->jobs[job_index] = job;
    job_queue_set_background(&pool->queue, job_index);
    job_queue_start(&pool->queue, job_index, lane);
    return record_index;
}

// Four workers of which two run background jobs: of six background jobs that do not end, two run
// and four wait, and the jobs started after them run at once, all of them, on the other workers.
// Then the background jobs run two at a time in the order they were started.
static void test_background_jobs_leave_workers() {
    constexpr uint32_t BACKGROUND_COUNT = 6;
    constexpr uint32_t OTHER_COUNT = 40;
    TestPool pool;
    test_pool_create(&pool, BACKGROUND_COUNT + OTHER_COUNT);
    job_queue_set_background_limit(&pool.queue, 2);
    test_pool_start_workers(&pool, 4);
    for (uint32_t count = 0; count < BACKGROUND_COUNT; count += 1) {
        TestJob job = test_job_gated(1, 0, 1);
        job.sleep_microseconds = 300;
        CHECK(test_pool_start_background_job(&pool, JOB_LANE_NONE, job) == count);
    }
    CHECK(test_counter_wait(&pool, 1, 2));
    CHECK(test_queue_wait_for_waiting_workers(&pool.queue, 2));
    CHECK(pool.counters[1].load() == 2 && job_queue_unfinished_count(&pool.queue) == BACKGROUND_COUNT);
    CHECK(pool.records[0].run_count == 1 && pool.records[1].run_count == 1);

    for (uint32_t count = 0; count < OTHER_COUNT; count += 1) {
        TestJob job = TEST_JOB_EMPTY;
        job.spin_count = count % 5;
        // Some belong to a lane of their own, which orders them and nothing else.
        test_pool_start_job(&pool, count % 4 == 0 ? 9 : JOB_LANE_NONE, job);
    }
    for (uint32_t count = 0; count < OTHER_COUNT; count += 1) CHECK(test_pool_wait_and_take_job(&pool) >= BACKGROUND_COUNT);
    CHECK(test_queue_wait_for_waiting_workers(&pool.queue, 2));
    CHECK(pool.counters[1].load() == 2 && job_queue_unfinished_count(&pool.queue) == BACKGROUND_COUNT);

    pool.counters[0].store(1);
    for (uint32_t count = 0; count < BACKGROUND_COUNT; count += 1)
        CHECK(test_pool_wait_and_take_job(&pool) < BACKGROUND_COUNT);
    job_queue_close(&pool.queue);
    test_pool_join_workers(&pool);
    TestRecord *records = pool.records;
    for (uint32_t record_index = 0; record_index < pool.record_count; record_index += 1) {
        CHECK(records[record_index].run_count == 1 && records[record_index].take_count == 1 &&
              !records[record_index].has_timed_out);
    }
    for (uint32_t record_index = BACKGROUND_COUNT; record_index < pool.record_count; record_index += 1) {
        CHECK(records[record_index].worker_index != records[0].worker_index);
        CHECK(records[record_index].worker_index != records[1].worker_index);
        CHECK(records[record_index].end_time < records[0].end_time && records[record_index].end_time < records[1].end_time);
    }
    for (uint32_t record_index = 0; record_index < BACKGROUND_COUNT; record_index += 1) {
        uint32_t running_count = 0;
        for (uint32_t other_index = 0; other_index < BACKGROUND_COUNT; other_index += 1) {
            bool is_running = records[other_index].begin_time < records[record_index].begin_time &&
                              records[record_index].begin_time < records[other_index].end_time;
            running_count += is_running ? 1 : 0;
        }
        CHECK(running_count <= 1);
        // A job begins only after all but one of the jobs started before it ended.
        uint32_t ended_count = 0;
        for (uint32_t other_index = 0; other_index < record_index; other_index += 1) {
            ended_count += records[other_index].end_time < records[record_index].begin_time ? 1 : 0;
        }
        CHECK(record_index < 2 || ended_count + 1 >= record_index);
    }
    test_pool_destroy(&pool);
}

// A worker that becomes free takes a job that is no background job first, although a background
// job was started before it and may run.
static void test_background_job_runs_after_others() {
    TestPool pool;
    test_pool_create(&pool, 4);
    job_queue_set_background_limit(&pool.queue, 2);
    test_pool_start_workers(&pool, 2);
    uint32_t running_background = test_pool_start_background_job(&pool, JOB_LANE_NONE, test_job_gated(1, 0, 1));
    uint32_t running_other = test_pool_start_job(&pool, JOB_LANE_NONE, test_job_gated(1, 2, 1));
    CHECK(test_counter_wait(&pool, 1, 2));
    uint32_t waiting_background = test_pool_start_background_job(&pool, JOB_LANE_NONE, TEST_JOB_EMPTY);
    uint32_t waiting_other = test_pool_start_job(&pool, JOB_LANE_NONE, TEST_JOB_EMPTY);
    pool.counters[2].store(1);
    CHECK(test_pool_wait_and_take_job(&pool) == running_other);
    CHECK(test_pool_wait_and_take_job(&pool) == waiting_other);
    CHECK(test_pool_wait_and_take_job(&pool) == waiting_background);
    pool.counters[0].store(1);
    CHECK(test_pool_wait_and_take_job(&pool) == running_background);
    job_queue_close(&pool.queue);
    test_pool_join_workers(&pool);
    CHECK(pool.records[waiting_other].end_time < pool.records[waiting_background].begin_time);
    test_pool_destroy(&pool);
}

// The limit is changed while background jobs wait for it: they run without another start.
static void test_background_limit_raised() {
    TestPool pool;
    test_pool_create(&pool, 3);
    job_queue_set_background_limit(&pool.queue, 0);
    test_pool_start_workers(&pool, 3);
    for (uint32_t count = 0; count < 3; count += 1)
        test_pool_start_background_job(&pool, JOB_LANE_NONE, test_job_gated(1, 0, 1));
    // A limit of 0 is taken as 1.
    CHECK(test_counter_wait(&pool, 1, 1));
    CHECK(test_queue_wait_for_waiting_workers(&pool.queue, 2));
    CHECK(pool.counters[1].load() == 1);
    job_queue_set_background_limit(&pool.queue, 3);
    CHECK(test_counter_wait(&pool, 1, 3));
    pool.counters[0].store(1);
    for (uint32_t count = 0; count < 3; count += 1) CHECK(test_pool_wait_and_take_job(&pool) != INVALID_INDEX);
    job_queue_close(&pool.queue);
    test_pool_join_workers(&pool);
    test_pool_destroy(&pool);
}

static void test_close_with_queued_jobs() {
    TestPool pool;
    test_pool_create(&pool, 4);
    test_pool_start_job(&pool, JOB_LANE_NONE, TEST_JOB_EMPTY);
    test_pool_start_job(&pool, 5, TEST_JOB_EMPTY);
    test_pool_start_job(&pool, 5, TEST_JOB_EMPTY);
    job_queue_close(&pool.queue);
    test_pool_start_job(&pool, JOB_LANE_NONE, TEST_JOB_EMPTY);
    test_pool_start_workers(&pool, 4);
    test_pool_join_workers(&pool);
    CHECK(job_queue_unfinished_count(&pool.queue) == 4);
    CHECK(job_queue_take_finished(&pool.queue) == INVALID_INDEX);
    for (uint32_t record_index = 0; record_index < pool.record_count; record_index += 1) {
        CHECK(pool.records[record_index].run_count == 0);
        CHECK(test_queue_state(&pool.queue, pool.records[record_index].job_index) == JobState::Queued);
    }
    for (uint32_t worker_index = 0; worker_index < pool.worker_count; worker_index += 1) {
        CHECK(pool.workers[worker_index].executed_count == 0);
    }
    test_pool_destroy(&pool);
}

// A job that is Running when the queue is closed finishes and is taken as usual; the job of its
// lane behind it stays Queued.
static void test_close_with_running_job() {
    TestPool pool;
    test_pool_create(&pool, 3);
    test_pool_start_workers(&pool, 2);
    uint32_t running = test_pool_start_job(&pool, 3, test_job_gated(1, 0, 1));
    CHECK(test_counter_wait(&pool, 1, 1));
    uint32_t queued = test_pool_start_job(&pool, 3, TEST_JOB_EMPTY);
    CHECK(test_queue_wait_for_waiting_workers(&pool.queue, 1));
    job_queue_close(&pool.queue);
    CHECK(test_queue_wait_for_waiting_workers(&pool.queue, 0));
    uint32_t started_after_close = test_pool_start_job(&pool, JOB_LANE_NONE, TEST_JOB_EMPTY);
    CHECK(job_queue_unfinished_count(&pool.queue) == 3);
    pool.counters[0].store(1);
    test_pool_join_workers(&pool);
    CHECK(job_queue_unfinished_count(&pool.queue) == 2);
    CHECK(test_pool_take_job(&pool) == running);
    CHECK(job_queue_take_finished(&pool.queue) == INVALID_INDEX);
    CHECK(pool.records[running].run_count == 1 && !pool.records[running].has_timed_out);
    CHECK(pool.records[queued].run_count == 0 && pool.records[started_after_close].run_count == 0);
    CHECK(test_queue_state(&pool.queue, pool.records[queued].job_index) == JobState::Queued);
    CHECK(test_queue_state(&pool.queue, pool.records[started_after_close].job_index) == JobState::Queued);
    test_pool_destroy(&pool);
}

static void test_close_while_workers_wait() {
    uint32_t round_count = memory_is_guarded() ? 20 : 100;
    for (uint32_t round = 0; round < round_count; round += 1) {
        TestPool pool;
        test_pool_create(&pool, 1);
        test_pool_start_workers(&pool, TEST_WORKER_LIMIT);
        // Every other round closes at once, while some workers are still on their way into job_queue_wait.
        if (round % 2 == 0) CHECK(test_queue_wait_for_waiting_workers(&pool.queue, TEST_WORKER_LIMIT));
        job_queue_close(&pool.queue);
        test_pool_join_workers(&pool);
        CHECK(test_queue_waiting_worker_count(&pool.queue) == 0);
        test_pool_destroy(&pool);
    }
}

constexpr uint32_t TEST_LANE_COUNT = 8;
constexpr uint32_t TEST_LANES[TEST_LANE_COUNT] = {0, 1, 255, 256, 0x80000000u, UINT32_MAX - 1, 12345, 7};

enum struct TestTakeMode : uint8_t {
    Eager,     // take every finished job after each start
    Lazy,      // take only when the table is full
    Trickle,   // start one job and wait for it, so that workers go idle in between
    Mixed,
    Count,
};

static void test_random_check(bool condition, const char *what, uint32_t worker_count, uint64_t seed, uint64_t round) {
    CHECK(condition);
    if (!condition && test_failure_count <= 20) {
        printf("  %s: %u workers, seed %llu, round %llu\n", what, worker_count, (unsigned long long)seed,
               (unsigned long long)round);
    }
}

// The main thread starts `job_count` jobs with random lanes and durations and takes them in
// changing rhythms; afterwards the records must show a history the contract allows.
static void test_random_jobs(uint32_t worker_count, uint32_t job_count, uint64_t seed) {
    TestPool pool;
    test_pool_create(&pool, job_count);
    test_pool_start_workers(&pool, worker_count);
    uint32_t *taken_record_indices = arena_allocate_array<uint32_t>(&pool.arena, job_count);
    ASSERT(taken_record_indices != nullptr);

    uint64_t random_state = seed;
    uint32_t lane_count = 1 + (uint32_t)(random_next(&random_state) % TEST_LANE_COUNT);
    bool is_started[JOB_LIMIT] = {};
    uint32_t untaken_count = 0;
    TestTakeMode mode = TestTakeMode::Mixed;
    uint64_t mode_round_count = 0;
    uint64_t round = 0;
    while (pool.taken_count < job_count) {
        round += 1;
        if (mode_round_count == 0) {
            mode = (TestTakeMode)(random_next(&random_state) % (uint64_t)TestTakeMode::Count);
            mode_round_count = 50 + random_next(&random_state) % 2000;
        }
        mode_round_count -= 1;
        uint64_t random = random_next(&random_state);

        bool is_full = false;
        if (pool.record_count < job_count) {
            uint32_t job_index = job_queue_allocate(&pool.queue);
            if (job_index == INVALID_INDEX) {
                is_full = true;
                test_random_check(untaken_count == JOB_LIMIT, "allocation failed below JOB_LIMIT", worker_count, seed,
                                  round);
                if (untaken_count == 0)
                    test_abandon("no job can be allocated although every started job was taken and released");
            } else if (random % 16 == 0) {
                test_random_check(!is_started[job_index], "allocated a job that is in use", worker_count, seed, round);
                job_queue_release(&pool.queue, job_index);
            } else {
                // test_pool_start_job allocates for itself, which also exercises releasing a Preparing job.
                job_queue_release(&pool.queue, job_index);
                TestJob job = TEST_JOB_EMPTY;
                if ((random >> 8) % 4 == 0) job.spin_count = (uint32_t)(random >> 16) % 256;
                job.should_yield = (random >> 24) % 32 == 0;
                if ((random >> 24) % 128 == 1) job.sleep_microseconds = 20 + (uint32_t)(random >> 16) % 200;
                uint32_t lane_choice = (uint32_t)(random >> 32) % (2 * lane_count);
                uint32_t lane = lane_choice < lane_count ? TEST_LANES[lane_choice] : JOB_LANE_NONE;
                job_index = pool.records[test_pool_start_job(&pool, lane, job)].job_index;
                test_random_check(!is_started[job_index], "allocated a job that is in use", worker_count, seed, round);
                is_started[job_index] = true;
                untaken_count += 1;
            }
        }
        if ((random >> 40) % 64 == 0) {
            test_random_check(job_queue_unfinished_count(&pool.queue) <= untaken_count, "more unfinished jobs than started",
                              worker_count, seed, round);
        }

        bool has_started_all = pool.record_count == job_count;
        uint32_t take_limit = 0;
        bool should_wait = is_full || has_started_all;
        if (mode == TestTakeMode::Eager) take_limit = JOB_LIMIT;
        if (mode == TestTakeMode::Trickle) {
            take_limit = JOB_LIMIT;
            should_wait = true;
        }
        if (mode == TestTakeMode::Mixed) take_limit = (uint32_t)(random >> 48) % 4;
        if (should_wait) take_limit = maximum<uint32_t>(take_limit, 1);
        for (uint32_t take = 0; take < take_limit && untaken_count > 0; take += 1) {
            uint32_t record_index =
                should_wait && take == 0 ? test_pool_wait_and_take_job(&pool) : test_pool_take_job(&pool);
            if (record_index == INVALID_INDEX) {
                if (should_wait && take == 0) test_abandon("no job finished within the timeout");
                break;
            }
            TestRecord *record = &pool.records[record_index];
            test_random_check(is_started[record->job_index], "took a job that was not started", worker_count, seed, round);
            test_random_check(record->run_count == 1, "took a job that did not run once", worker_count, seed, round);
            is_started[record->job_index] = false;
            untaken_count -= 1;
            taken_record_indices[record->take_sequence] = record_index;
        }
    }
    CHECK(job_queue_unfinished_count(&pool.queue) == 0);
    CHECK(job_queue_take_finished(&pool.queue) == INVALID_INDEX);
    job_queue_close(&pool.queue);
    test_pool_join_workers(&pool);

    uint64_t executed_count = 0;
    uint32_t busy_worker_count = 0;
    for (uint32_t worker_index = 0; worker_index < worker_count; worker_index += 1) {
        executed_count += pool.workers[worker_index].executed_count;
        if (pool.workers[worker_index].executed_count > 0) busy_worker_count += 1;
    }
    CHECK(executed_count == job_count);
    CHECK(pool.record_count == job_count);
    for (uint32_t job_index = 0; job_index < JOB_LIMIT; job_index += 1) {
        CHECK(test_queue_state(&pool.queue, job_index) == JobState::Free);
    }

    // How many of the jobs started after a job are compared with it. A job that was passed over
    // was passed over by its neighbours in start order first.
    constexpr uint32_t ORDER_WINDOW_COUNT = 256;
    uint64_t lane_end_times[TEST_LANE_COUNT] = {};
    uint64_t lane_finished_times[TEST_LANE_COUNT] = {};
    uint64_t previous_begin_time = 0;
    for (uint32_t record_index = 0; record_index < pool.record_count; record_index += 1) {
        TestRecord *record = &pool.records[record_index];
        test_random_check(record->run_count == 1 && record->take_count == 1, "job did not run once or was not taken once",
                          worker_count, seed, record_index);
        test_random_check(record->wait_time < record->begin_time && record->begin_time < record->end_time &&
                              record->end_time < record->finished_time,
                          "times of a job are out of order", worker_count, seed, record_index);
        uint64_t blocked_until_time = 0;
        for (uint32_t lane_index = 0; lane_index < TEST_LANE_COUNT; lane_index += 1) {
            if (record->lane != TEST_LANES[lane_index]) continue;
            test_random_check(lane_end_times[lane_index] < record->begin_time,
                              "jobs of a lane overlapped or ran out of order", worker_count, seed, record_index);
            blocked_until_time = lane_finished_times[lane_index];
            lane_end_times[lane_index] = record->end_time;
            lane_finished_times[lane_index] = record->finished_time;
        }
        // A job started later was certainly made Running first when it began before this job's
        // worker even called job_queue_wait. That is an error when this job could have run at that
        // moment: when the job of its lane before it had finished before the other job's worker
        // called job_queue_wait.
        uint32_t window_end_index =
            (uint32_t)minimum<uint64_t>((uint64_t)record_index + 1 + ORDER_WINDOW_COUNT, pool.record_count);
        for (uint32_t later_index = record_index + 1; later_index < window_end_index; later_index += 1) {
            TestRecord *later = &pool.records[later_index];
            bool is_passed_over = later->begin_time < record->wait_time && blocked_until_time < later->wait_time;
            if (is_passed_over) {
                test_random_check(false, "a job ran before a job that was started earlier and could run", worker_count, seed,
                                  record_index);
                break;
            }
        }
        if (worker_count == 1) {
            test_random_check(previous_begin_time < record->begin_time, "one worker did not run in start order",
                              worker_count, seed, record_index);
            test_random_check(record->take_sequence == record_index, "one worker's jobs were not taken in start order",
                              worker_count, seed, record_index);
            previous_begin_time = record->begin_time;
        }
    }

    // A job whose job_queue_finish returned before another job even reached its own call finished
    // first, so it must have been taken first.
    uint64_t latest_end_time = 0;
    for (uint32_t take_sequence = 0; take_sequence < job_count; take_sequence += 1) {
        TestRecord *record = &pool.records[taken_record_indices[take_sequence]];
        test_random_check(record->finished_time > latest_end_time, "a job was taken after one that finished later",
                          worker_count, seed, take_sequence);
        latest_end_time = maximum(latest_end_time, record->end_time);
    }
    printf("random jobs: %u jobs, %u workers (%u ran jobs), seed %llu\n", job_count, worker_count, busy_worker_count,
           (unsigned long long)seed);
    test_pool_destroy(&pool);
}

// Start to taken for one empty job while the only worker waits in job_queue_wait. The main thread
// polls job_queue_take_finished, where the application would be woken by the platform.
static void test_measure_round_trip() {
    uint32_t round_count = memory_is_guarded() ? 200 : 5000;
    TestPool pool;
    test_pool_create(&pool, round_count);
    test_pool_start_workers(&pool, 1);
    // 12 bytes per round for the two arrays and 12 more for sorting them.
    Arena arena = arena_create((uint64_t)round_count * 24 + 4096);
    uint64_t *durations = arena_allocate_array<uint64_t>(&arena, round_count);
    uint32_t *rounds = arena_allocate_array<uint32_t>(&arena, round_count);
    ASSERT(durations != nullptr && rounds != nullptr);
    uint64_t total_duration = 0;
    for (uint32_t round = 0; round < round_count; round += 1) {
        if (!test_queue_wait_for_waiting_workers(&pool.queue, 1))
            test_abandon("the worker did not return to job_queue_wait");
        uint64_t start_time = time_now_nanoseconds();
        uint32_t job_index = job_queue_allocate(&pool.queue);
        ASSERT(job_index != INVALID_INDEX);
        pool.jobs[job_index] = TEST_JOB_EMPTY;
        pool.jobs[job_index].record_index = round;
        job_queue_start(&pool.queue, job_index, JOB_LANE_NONE);
        uint32_t taken_index = INVALID_INDEX;
        uint64_t deadline = start_time + TEST_TIMEOUT_NANOSECONDS;
        while (taken_index == INVALID_INDEX) {
            taken_index = job_queue_take_finished(&pool.queue);
            if (taken_index == INVALID_INDEX && time_now_nanoseconds() > deadline)
                test_abandon("the job did not finish within the timeout");
        }
        durations[round] = time_now_nanoseconds() - start_time;
        total_duration += durations[round];
        rounds[round] = round;
        CHECK(taken_index == job_index);
        job_queue_release(&pool.queue, taken_index);
    }
    job_queue_close(&pool.queue);
    test_pool_join_workers(&pool);
    CHECK(pool.workers[0].executed_count == round_count);
    sort_pairs_by_key(durations, rounds, round_count, &arena);
    printf("round trip of an empty job with an idle worker: minimum %.2f, median %.2f, mean %.2f, 99th percentile %.2f, "
           "maximum %.2f microseconds (%u rounds)\n",
           (double)durations[0] / 1000.0, (double)durations[round_count / 2] / 1000.0,
           (double)total_duration / 1000.0 / (double)round_count,
           (double)durations[(uint64_t)round_count * 99 / 100] / 1000.0, (double)durations[round_count - 1] / 1000.0,
           round_count);
    arena_destroy(&arena);
    test_pool_destroy(&pool);
}

struct TestCountingWorker {
    pthread_t thread;
    JobQueue *queue;
    uint64_t executed_count;
    uint32_t spin_count;
};

static void *test_counting_worker_run(void *parameter) {
    TestCountingWorker *worker = (TestCountingWorker *)parameter;
    uint64_t work_state = 1;
    for (;;) {
        uint32_t job_index = job_queue_wait(worker->queue);
        if (job_index == INVALID_INDEX) break;
        for (uint32_t spin = 0; spin < worker->spin_count; spin += 1) random_next(&work_state);
        worker->executed_count += 1;
        job_queue_finish(worker->queue, job_index);
    }
    return nullptr;
}

// Empty jobs without a lane through workers that do nothing but wait and finish; the main thread
// keeps the table as full as it can.
static void test_measure_throughput(uint32_t worker_count) {
    uint64_t job_count = memory_is_guarded() ? 50000 : 300000;
    JobQueue queue;
    job_queue_create(&queue);
    TestCountingWorker workers[TEST_WORKER_LIMIT] = {};
    for (uint32_t worker_index = 0; worker_index < worker_count; worker_index += 1) {
        workers[worker_index].queue = &queue;
        int32_t result =
            pthread_create(&workers[worker_index].thread, nullptr, test_counting_worker_run, &workers[worker_index]);
        ASSERT(result == 0);
    }
    uint64_t started_count = 0;
    uint64_t taken_count = 0;
    uint64_t start_time = time_now_nanoseconds();
    uint64_t progress_time = start_time;
    while (taken_count < job_count) {
        while (started_count < job_count) {
            uint32_t job_index = job_queue_allocate(&queue);
            if (job_index == INVALID_INDEX) break;
            job_queue_start(&queue, job_index, JOB_LANE_NONE);
            started_count += 1;
        }
        uint64_t taken_count_before = taken_count;
        for (;;) {
            uint32_t job_index = job_queue_take_finished(&queue);
            if (job_index == INVALID_INDEX) break;
            job_queue_release(&queue, job_index);
            taken_count += 1;
        }
        if (taken_count != taken_count_before) {
            progress_time = time_now_nanoseconds();
        } else if (time_now_nanoseconds() - progress_time > TEST_TIMEOUT_NANOSECONDS) {
            test_abandon("no job finished within the timeout");
        }
    }
    uint64_t duration = time_now_nanoseconds() - start_time;
    CHECK(job_queue_unfinished_count(&queue) == 0);
    job_queue_close(&queue);
    uint64_t executed_count = 0;
    for (uint32_t worker_index = 0; worker_index < worker_count; worker_index += 1) {
        int32_t result = pthread_join(workers[worker_index].thread, nullptr);
        ASSERT(result == 0);
        executed_count += workers[worker_index].executed_count;
    }
    CHECK(executed_count == job_count);
    job_queue_destroy(&queue);
    printf("throughput: %llu empty jobs through %u workers in %.1f milliseconds, %.0f jobs per second\n",
           (unsigned long long)job_count, worker_count, (double)duration / 1e6, (double)job_count * 1e9 / (double)duration);
}

constexpr uint32_t TEST_DURATION_BUCKET_COUNT = 8;

// Buckets of 250 nanoseconds, 1, 4, 16, 64, 256 and 1024 microseconds, and everything above.
struct TestDurations {
    uint64_t bucket_counts[TEST_DURATION_BUCKET_COUNT];
    uint64_t longest;
    uint64_t total;
    uint64_t count;
};

static void test_durations_add(TestDurations *durations, uint64_t start_time) {
    uint64_t duration = time_now_nanoseconds() - start_time;
    uint32_t bucket = 0;
    for (uint64_t limit = 250; bucket + 1 < TEST_DURATION_BUCKET_COUNT && duration >= limit; limit *= 4) bucket += 1;
    durations->bucket_counts[bucket] += 1;
    durations->longest = maximum(durations->longest, duration);
    durations->total += duration;
    durations->count += 1;
}

static void test_durations_print(const TestDurations *durations, const char *name) {
    printf("  %-24s %9llu calls, mean %6.0f ns, longest %8.1f us; below 250 ns, 1, 4, 16, 64, 256, 1024 us, above:", name,
           (unsigned long long)durations->count, (double)durations->total / (double)maximum<uint64_t>(durations->count, 1),
           (double)durations->longest / 1000.0);
    for (uint32_t bucket = 0; bucket < TEST_DURATION_BUCKET_COUNT; bucket += 1) {
        printf(" %llu", (unsigned long long)durations->bucket_counts[bucket]);
    }
    printf("\n");
}

// How long single calls of the main loop thread take while the workers take and finish jobs of
// `spin_count` steps as fast as they are started. With `frame_job_count` the main loop thread starts
// that many jobs, sleeps until the workers wait again and takes what is finished, as frames would;
// with 0 it keeps the table full without a pause, which is the most contention the queue can see.
static void test_measure_call_durations(uint32_t worker_count, uint32_t spin_count, uint32_t frame_job_count) {
    uint64_t job_count = frame_job_count != 0 ? 8000 : 300000;
    if (memory_is_guarded()) job_count /= 10;
    JobQueue queue;
    job_queue_create(&queue);
    TestCountingWorker workers[TEST_WORKER_LIMIT] = {};
    for (uint32_t worker_index = 0; worker_index < worker_count; worker_index += 1) {
        workers[worker_index].queue = &queue;
        workers[worker_index].spin_count = spin_count;
        int32_t result =
            pthread_create(&workers[worker_index].thread, nullptr, test_counting_worker_run, &workers[worker_index]);
        ASSERT(result == 0);
    }
    TestDurations allocate_durations = {};
    TestDurations start_durations = {};
    TestDurations take_durations = {};
    TestDurations release_durations = {};
    uint64_t started_count = 0;
    uint64_t taken_count = 0;
    uint64_t progress_time = time_now_nanoseconds();
    while (taken_count < job_count) {
        for (uint32_t count = 0; started_count < job_count && (frame_job_count == 0 || count < frame_job_count);
             count += 1) {
            uint64_t time = time_now_nanoseconds();
            uint32_t job_index = job_queue_allocate(&queue);
            test_durations_add(&allocate_durations, time);
            if (job_index == INVALID_INDEX) break;
            time = time_now_nanoseconds();
            job_queue_start(&queue, job_index, JOB_LANE_NONE);
            test_durations_add(&start_durations, time);
            started_count += 1;
        }
        if (frame_job_count != 0) usleep(300);
        uint64_t taken_count_before = taken_count;
        for (;;) {
            uint64_t time = time_now_nanoseconds();
            uint32_t job_index = job_queue_take_finished(&queue);
            test_durations_add(&take_durations, time);
            if (job_index == INVALID_INDEX) break;
            time = time_now_nanoseconds();
            job_queue_release(&queue, job_index);
            test_durations_add(&release_durations, time);
            taken_count += 1;
        }
        if (taken_count != taken_count_before) {
            progress_time = time_now_nanoseconds();
        } else if (time_now_nanoseconds() - progress_time > TEST_TIMEOUT_NANOSECONDS) {
            test_abandon("no job finished within the timeout");
        }
    }
    job_queue_close(&queue);
    for (uint32_t worker_index = 0; worker_index < worker_count; worker_index += 1) {
        int32_t result = pthread_join(workers[worker_index].thread, nullptr);
        ASSERT(result == 0);
    }
    job_queue_destroy(&queue);
    printf("calls of the main loop thread, %u workers, jobs of %u steps, %u jobs per frame (0: no frames):\n", worker_count,
           spin_count, frame_job_count);
    test_durations_print(&allocate_durations, "job_queue_allocate");
    test_durations_print(&start_durations, "job_queue_start");
    test_durations_print(&take_durations, "job_queue_take_finished");
    test_durations_print(&release_durations, "job_queue_release");
}

int32_t main() {
    test_create_and_destroy();
    test_allocation_limit();
    test_allocation_limit_with_finished_jobs();
    test_release_preparing_job();
    test_single_worker_runs_in_start_order();
    test_jobs_without_lane_run_in_parallel();
    test_take_order_is_finish_order();
    test_lane_blocks_only_its_own_jobs();
    test_one_lane_with_many_workers();
    test_finish_wakes_waiting_worker();
    test_background_jobs_leave_workers();
    test_background_job_runs_after_others();
    test_background_limit_raised();
    test_close_with_queued_jobs();
    test_close_with_running_job();
    test_close_while_workers_wait();

    constexpr uint32_t RANDOM_JOB_COUNT = 300000;
    test_random_jobs(1, RANDOM_JOB_COUNT, 1);
    test_random_jobs(2, RANDOM_JOB_COUNT, 2);
    test_random_jobs(16, RANDOM_JOB_COUNT, 3);
    test_random_jobs(16, RANDOM_JOB_COUNT / 4, 4);
    test_random_jobs(3, RANDOM_JOB_COUNT / 4, 5);
    test_random_jobs(TEST_WORKER_LIMIT, RANDOM_JOB_COUNT / 4, 6);

    test_measure_round_trip();
    test_measure_throughput(1);
    test_measure_throughput(8);
    test_measure_call_durations(8, 0, 0);
    test_measure_call_durations(8, 0, 4);
    test_measure_call_durations(8, 20000, 4);
    return test_finish("app_job_queue");
}
