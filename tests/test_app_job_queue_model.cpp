#include "app/job_queue.h"

#include <atomic>
#include <cstdio>
#include <sched.h>
#include <sys/resource.h>
#include <unistd.h>

#include "base/memory.h"
#include "test.h"

// What the header promises, restated as lists: the Queued jobs in the order they were started and
// the Finished jobs in the order they finished. Every test here makes each call on the queue and on
// this model and compares what the two say.
struct TestModel {
    JobState states[JOB_LIMIT];
    uint32_t in_use_count;   // jobs that are not Free
    uint32_t preparing_count;
    uint32_t taken_count;
    uint32_t lanes[JOB_LIMIT];
    uint32_t queued_indices[JOB_LIMIT];
    uint32_t queued_count;
    uint32_t running_indices[JOB_LIMIT];
    uint32_t running_count;
    uint32_t finished_indices[JOB_LIMIT];
    uint32_t finished_count;
    bool is_closed;
    // The queue answered what the model cannot follow. From then on the checked calls do nothing,
    // so that a test fails with what was reported instead of running into an ASSERT.
    bool has_diverged;
};

// A call that the model says cannot block, but that does not return, would hang the test: the
// watchdog ends the process when no checked call has returned for this long.
constexpr uint64_t TEST_WATCHDOG_NANOSECONDS = (uint64_t)(TEST_PATIENCE_SECONDS * 1e9);
static std::atomic<uint64_t> test_progress_time;
static std::atomic<bool> test_is_finished;

[[noreturn]] static void test_abandon(const char *reason) {
    fprintf(stderr, "test_app_job_queue_model: giving up: %s\n", reason);
    fflush(nullptr);
    _exit(1);
}

static void *test_watchdog_run(void *) {
    while (!test_is_finished.load()) {
        // Read in this order, the difference cannot be negative.
        uint64_t progress_time = test_progress_time.load();
        if (time_now_nanoseconds() - progress_time > TEST_WATCHDOG_NANOSECONDS) {
            test_abandon("a call that must not block did not return");
        }
        usleep(100000);
    }
    return nullptr;
}

static void test_list_remove(uint32_t *indices, uint32_t *count, uint32_t job_index) {
    uint32_t position = 0;
    while (position < *count && indices[position] != job_index) position += 1;
    ASSERT(position < *count);
    memmove(indices + position, indices + position + 1, (*count - position - 1) * sizeof(uint32_t));
    *count -= 1;
}

static void test_model_set_state(TestModel *model, uint32_t job_index, JobState state) {
    JobState old_state = model->states[job_index];
    if (old_state != JobState::Free) model->in_use_count -= 1;
    if (old_state == JobState::Preparing) model->preparing_count -= 1;
    if (old_state == JobState::Taken) model->taken_count -= 1;
    if (state != JobState::Free) model->in_use_count += 1;
    if (state == JobState::Preparing) model->preparing_count += 1;
    if (state == JobState::Taken) model->taken_count += 1;
    model->states[job_index] = state;
}

// The `choice`-th job in `state`, counted by index; INVALID_INDEX when there are fewer.
static uint32_t test_model_job_in_state(const TestModel *model, JobState state, uint32_t choice) {
    for (uint32_t job_index = 0; job_index < JOB_LIMIT; job_index += 1) {
        if (model->states[job_index] != state) continue;
        if (choice == 0) return job_index;
        choice -= 1;
    }
    return INVALID_INDEX;
}

// The job that job_queue_wait must make Running now; INVALID_INDEX when it must block.
static uint32_t test_model_runnable_job(const TestModel *model) {
    for (uint32_t position = 0; position < model->queued_count; position += 1) {
        uint32_t job_index = model->queued_indices[position];
        bool has_running_job_of_lane = false;
        for (uint32_t running = 0; running < model->running_count; running += 1) {
            if (model->lanes[model->running_indices[running]] == model->lanes[job_index]) has_running_job_of_lane = true;
        }
        if (model->lanes[job_index] == JOB_LANE_NONE || !has_running_job_of_lane) return job_index;
    }
    return INVALID_INDEX;
}

static void test_model_run(TestModel *model, uint32_t job_index) {
    test_list_remove(model->queued_indices, &model->queued_count, job_index);
    model->running_indices[model->running_count] = job_index;
    model->running_count += 1;
    test_model_set_state(model, job_index, JobState::Running);
}

static void test_model_finish(TestModel *model, uint32_t job_index) {
    test_list_remove(model->running_indices, &model->running_count, job_index);
    model->finished_indices[model->finished_count] = job_index;
    model->finished_count += 1;
    test_model_set_state(model, job_index, JobState::Finished);
}

static void test_checked_counts_and_states(JobQueue *queue, TestModel *model) {
    if (model->has_diverged) return;
    bool is_equal = job_queue_unfinished_count(queue) == model->queued_count + model->running_count;
    pthread_mutex_lock(&queue->mutex);
    is_equal = is_equal && memcmp(queue->states, model->states, sizeof(model->states)) == 0;
    pthread_mutex_unlock(&queue->mutex);
    CHECK(is_equal);
    if (!is_equal) model->has_diverged = true;
}

static uint32_t test_checked_allocate(JobQueue *queue, TestModel *model) {
    if (model->has_diverged) return INVALID_INDEX;
    uint32_t job_index = job_queue_allocate(queue);
    test_progress_time.store(time_now_nanoseconds());
    bool is_expected = model->in_use_count == JOB_LIMIT
                           ? job_index == INVALID_INDEX
                           : job_index < JOB_LIMIT && model->states[job_index] == JobState::Free;
    CHECK(is_expected);
    if (!is_expected) model->has_diverged = true;
    if (!is_expected || job_index == INVALID_INDEX) return INVALID_INDEX;
    test_model_set_state(model, job_index, JobState::Preparing);
    return job_index;
}

static void test_checked_start(JobQueue *queue, TestModel *model, uint32_t job_index, uint32_t lane) {
    if (model->has_diverged) return;
    ASSERT(model->states[job_index] == JobState::Preparing);
    job_queue_start(queue, job_index, lane);
    test_model_set_state(model, job_index, JobState::Queued);
    model->lanes[job_index] = lane;
    model->queued_indices[model->queued_count] = job_index;
    model->queued_count += 1;
}

// Only when the model says that job_queue_wait does not block.
static uint32_t test_checked_wait(JobQueue *queue, TestModel *model) {
    if (model->has_diverged) return INVALID_INDEX;
    uint32_t expected_index = model->is_closed ? INVALID_INDEX : test_model_runnable_job(model);
    ASSERT(model->is_closed || expected_index != INVALID_INDEX);
    uint32_t job_index = job_queue_wait(queue);
    test_progress_time.store(time_now_nanoseconds());
    CHECK(job_index == expected_index);
    if (job_index != expected_index) {
        model->has_diverged = true;
    } else if (job_index != INVALID_INDEX) {
        test_model_run(model, job_index);
    }
    return job_index;
}

static void test_checked_finish(JobQueue *queue, TestModel *model, uint32_t job_index) {
    if (model->has_diverged) return;
    ASSERT(model->states[job_index] == JobState::Running);
    job_queue_finish(queue, job_index);
    test_model_finish(model, job_index);
}

static uint32_t test_checked_take(JobQueue *queue, TestModel *model) {
    if (model->has_diverged) return INVALID_INDEX;
    uint32_t expected_index = model->finished_count > 0 ? model->finished_indices[0] : INVALID_INDEX;
    uint32_t job_index = job_queue_take_finished(queue);
    CHECK(job_index == expected_index);
    if (job_index != expected_index) {
        model->has_diverged = true;
    } else if (job_index != INVALID_INDEX) {
        test_list_remove(model->finished_indices, &model->finished_count, job_index);
        test_model_set_state(model, job_index, JobState::Taken);
    }
    return job_index;
}

static void test_checked_release(JobQueue *queue, TestModel *model, uint32_t job_index) {
    if (model->has_diverged) return;
    ASSERT(model->states[job_index] == JobState::Taken || model->states[job_index] == JobState::Preparing);
    job_queue_release(queue, job_index);
    test_model_set_state(model, job_index, JobState::Free);
}

static void test_checked_close(JobQueue *queue, TestModel *model) {
    if (model->has_diverged) return;
    job_queue_close(queue);
    model->is_closed = true;
}

// Finishes what is Running, so that the queue may be destroyed, and destroys it. A queue that
// diverged from the model is left alone, as every checked call leaves it alone.
static void test_checked_destroy(JobQueue *queue, TestModel *model) {
    if (model->has_diverged) return;
    while (model->running_count > 0) test_checked_finish(queue, model, model->running_indices[0]);
    test_checked_close(queue, model);
    test_checked_counts_and_states(queue, model);
    job_queue_destroy(queue);
}

// The search below moves three jobs, at both ends and in the middle of the table, through every
// state the model can reach; the rest of the table stays Preparing, so that allocation is at the
// limit whenever the three are in use.
constexpr uint32_t TEST_SEARCH_JOB_COUNT = 3;
constexpr uint32_t TEST_SEARCH_JOB_INDICES[TEST_SEARCH_JOB_COUNT] = {0, 100, JOB_LIMIT - 1};
constexpr uint32_t TEST_SEARCH_LANE_COUNT = 3;
constexpr uint32_t TEST_SEARCH_LANES[TEST_SEARCH_LANE_COUNT] = {0, UINT32_MAX - 1, JOB_LANE_NONE};
constexpr uint32_t TEST_OPERATION_LIMIT = 4 + TEST_SEARCH_JOB_COUNT * (TEST_SEARCH_LANE_COUNT + 2);

enum struct TestOperationKind : uint8_t {
    Allocate,
    Start,
    Wait,
    Finish,
    Take,
    Release,
    Close,
};

struct TestOperation {
    TestOperationKind kind;
    uint8_t job_choice;    // Start, Finish, Release: which of TEST_SEARCH_JOB_INDICES
    uint8_t lane_choice;   // Start: which of TEST_SEARCH_LANES
};

static uint32_t test_operations_list(TestOperation *operations, uint32_t operation_capacity) {
    ASSERT(operation_capacity >= TEST_OPERATION_LIMIT);
    uint32_t count = 0;
    TestOperationKind kinds_without_job[4] = {TestOperationKind::Allocate, TestOperationKind::Wait, TestOperationKind::Take,
                                              TestOperationKind::Close};
    for (uint32_t kind = 0; kind < 4; kind += 1, count += 1) operations[count] = {kinds_without_job[kind], 0, 0};
    for (uint8_t job_choice = 0; job_choice < TEST_SEARCH_JOB_COUNT; job_choice += 1) {
        for (uint8_t lane_choice = 0; lane_choice < TEST_SEARCH_LANE_COUNT; lane_choice += 1, count += 1) {
            operations[count] = {TestOperationKind::Start, job_choice, lane_choice};
        }
        operations[count] = {TestOperationKind::Finish, job_choice, 0};
        operations[count + 1] = {TestOperationKind::Release, job_choice, 0};
        count += 2;
    }
    return count;
}

static bool test_operation_is_possible(const TestModel *model, TestOperation operation) {
    JobState state = model->states[TEST_SEARCH_JOB_INDICES[operation.job_choice]];
    switch (operation.kind) {
    case TestOperationKind::Allocate:
    case TestOperationKind::Take:
    case TestOperationKind::Close: return true;
    case TestOperationKind::Start: return state == JobState::Preparing;
    case TestOperationKind::Wait: return model->is_closed || test_model_runnable_job(model) != INVALID_INDEX;
    case TestOperationKind::Finish: return state == JobState::Running;
    case TestOperationKind::Release: return state == JobState::Preparing || state == JobState::Taken;
    }
    return false;
}

static void test_operation_apply(JobQueue *queue, TestModel *model, TestOperation operation) {
    uint32_t job_index = TEST_SEARCH_JOB_INDICES[operation.job_choice];
    switch (operation.kind) {
    case TestOperationKind::Allocate: test_checked_allocate(queue, model); break;
    case TestOperationKind::Start:
        test_checked_start(queue, model, job_index, TEST_SEARCH_LANES[operation.lane_choice]);
        break;
    case TestOperationKind::Wait: test_checked_wait(queue, model); break;
    case TestOperationKind::Finish: test_checked_finish(queue, model, job_index); break;
    case TestOperationKind::Take: test_checked_take(queue, model); break;
    case TestOperationKind::Release: test_checked_release(queue, model, job_index); break;
    case TestOperationKind::Close: test_checked_close(queue, model); break;
    }
    test_checked_counts_and_states(queue, model);
}

// Equal for two model states exactly when the header promises the same future for them.
static uint64_t test_model_search_key(const TestModel *model) {
    uint64_t key = model->is_closed ? 1 : 0;
    for (uint32_t job_choice = 0; job_choice < TEST_SEARCH_JOB_COUNT; job_choice += 1) {
        uint32_t job_index = TEST_SEARCH_JOB_INDICES[job_choice];
        JobState state = model->states[job_index];
        uint64_t lane_choice = 0;
        uint64_t queued_rank = 0;
        uint64_t finished_rank = 0;
        if (state == JobState::Queued || state == JobState::Running) {
            while (TEST_SEARCH_LANES[lane_choice] != model->lanes[job_index]) lane_choice += 1;
        }
        for (uint32_t position = 0; position < model->queued_count; position += 1) {
            if (model->queued_indices[position] == job_index) queued_rank = position + 1;
        }
        for (uint32_t position = 0; position < model->finished_count; position += 1) {
            if (model->finished_indices[position] == job_index) finished_rank = position + 1;
        }
        key = key << 9 | (uint64_t)state << 6 | lane_choice << 4 | queued_rank << 2 | finished_rank;
    }
    return key;
}

static void test_search_replay(JobQueue *queue, TestModel *model, const TestOperation *path, uint32_t path_count) {
    job_queue_create(queue);
    *model = {};
    for (uint32_t job_index = 0; job_index < JOB_LIMIT; job_index += 1) {
        job_queue_allocate(queue);
        test_model_set_state(model, job_index, JobState::Preparing);
    }
    test_checked_counts_and_states(queue, model);
    for (uint32_t job_choice = 0; job_choice < TEST_SEARCH_JOB_COUNT; job_choice += 1) {
        test_checked_release(queue, model, TEST_SEARCH_JOB_INDICES[job_choice]);
    }
    for (uint32_t step = 0; step < path_count && !model->has_diverged; step += 1)
        test_operation_apply(queue, model, path[step]);
}

// Breadth-first over the states of the model: from every state it can reach, every call the state
// machine allows is made once, after the shortest sequence of calls that leads there.
static void test_every_order_of_three_jobs() {
    constexpr uint32_t STATE_CAPACITY = 1 << 16;
    constexpr uint32_t PATH_CAPACITY = 64;
    Arena arena = arena_create((uint64_t)STATE_CAPACITY * 16 + 4096);
    uint64_t *keys = arena_allocate_array<uint64_t>(&arena, STATE_CAPACITY);
    uint32_t *parents = arena_allocate_array<uint32_t>(&arena, STATE_CAPACITY);
    TestOperation *arrivals = arena_allocate_array<TestOperation>(&arena, STATE_CAPACITY);
    HashIndex known_states = hash_index_create(STATE_CAPACITY);
    ASSERT(keys != nullptr && parents != nullptr && arrivals != nullptr);
    TestOperation operations[TEST_OPERATION_LIMIT];
    uint32_t operation_count = test_operations_list(operations, TEST_OPERATION_LIMIT);

    JobQueue queue;
    TestModel model;
    test_search_replay(&queue, &model, nullptr, 0);
    keys[0] = test_model_search_key(&model);
    parents[0] = INVALID_INDEX;
    hash_index_insert(&known_states, keys[0], 0);
    test_checked_destroy(&queue, &model);
    uint32_t state_count = 1;
    uint64_t call_count = 0;
    uint32_t longest_path_count = 0;
    bool has_failed = false;
    for (uint32_t state_index = 0; state_index < state_count && !has_failed; state_index += 1) {
        TestOperation path[PATH_CAPACITY];
        uint32_t path_count = 0;
        for (uint32_t ancestor = state_index; parents[ancestor] != INVALID_INDEX; ancestor = parents[ancestor])
            path_count += 1;
        ASSERT(path_count < PATH_CAPACITY);
        uint32_t step = path_count;
        for (uint32_t ancestor = state_index; parents[ancestor] != INVALID_INDEX; ancestor = parents[ancestor]) {
            step -= 1;
            path[step] = arrivals[ancestor];
        }
        longest_path_count = maximum(longest_path_count, path_count);

        bool is_possible[TEST_OPERATION_LIMIT];
        test_search_replay(&queue, &model, path, path_count);
        CHECK(test_model_search_key(&model) == keys[state_index]);
        for (uint32_t choice = 0; choice < operation_count; choice += 1) {
            is_possible[choice] = test_operation_is_possible(&model, operations[choice]);
        }
        test_checked_destroy(&queue, &model);

        for (uint32_t choice = 0; choice < operation_count && !has_failed; choice += 1) {
            if (!is_possible[choice]) continue;
            test_search_replay(&queue, &model, path, path_count);
            if (!model.has_diverged) test_operation_apply(&queue, &model, operations[choice]);
            call_count += 1;
            if (model.has_diverged || test_failure_count > 0) {
                has_failed = true;
                printf("  every order: failed at call %llu, after %u calls, kind %u, job %u, lane %u\n",
                       (unsigned long long)call_count, path_count, (uint32_t)operations[choice].kind,
                       TEST_SEARCH_JOB_INDICES[operations[choice].job_choice],
                       TEST_SEARCH_LANES[operations[choice].lane_choice]);
            }
            uint64_t key = test_model_search_key(&model);
            HashProbe probe;
            if (!has_failed && hash_index_first(&known_states, key, &probe) == INVALID_INDEX) {
                ASSERT(state_count < STATE_CAPACITY);
                keys[state_count] = key;
                parents[state_count] = state_index;
                arrivals[state_count] = operations[choice];
                hash_index_insert(&known_states, key, state_count);
                state_count += 1;
            }
            test_checked_destroy(&queue, &model);
        }
    }
    // Ten states per job (Queued and Running once per lane choice), without the 144 combinations in
    // which two Running jobs share a lane, times the orders of the Queued and of the Finished jobs,
    // times two for a closed queue.
    CHECK(state_count == 2600 && longest_path_count >= 3 * TEST_SEARCH_JOB_COUNT);
    printf("every order of three jobs: %u states, %llu calls checked, longest sequence %u calls\n", state_count,
           (unsigned long long)call_count, longest_path_count);
    hash_index_destroy(&known_states);
    arena_destroy(&arena);
}

static uint32_t test_lane_from_choice(uint32_t lane_choice, uint32_t lane_count) {
    if (lane_choice >= lane_count) return JOB_LANE_NONE;
    if (lane_choice == 0) return 0;
    if (lane_choice == 1) return UINT32_MAX - 1;
    return (uint32_t)(hash_uint64(lane_choice) % (UINT32_MAX - 1));
}

// One thread makes every call, over the whole table, for long enough that sequence numbers, table
// indices and lanes come in every relation to each other. `lane_count` of the 2 * lane_count lane
// choices are lanes, the others JOB_LANE_NONE.
static void test_random_walk(uint64_t seed, uint32_t lane_count, uint32_t running_limit, uint32_t step_count) {
    JobQueue queue;
    TestModel model = {};
    job_queue_create(&queue);
    uint64_t random_state = seed;
    uint32_t fill_target = JOB_LIMIT;
    uint32_t most_in_use_count = 0;
    for (uint32_t step = 0; step < step_count && !model.has_diverged; step += 1) {
        uint64_t random = random_next(&random_state);
        if (step % 2000 == 0)
            fill_target = (uint32_t)(random >> 40) % 4 == 0 ? JOB_LIMIT : (uint32_t)(random >> 44) % (JOB_LIMIT + 1);
        uint32_t in_use_count = model.in_use_count;
        most_in_use_count = maximum(most_in_use_count, in_use_count);
        uint32_t preparing_count = model.preparing_count;
        uint32_t taken_count = model.taken_count;
        uint32_t choice = (uint32_t)(random >> 8);
        switch (random % 8) {
        case 0:
        case 1:
            if (in_use_count < fill_target || random % 64 == 0) test_checked_allocate(&queue, &model);
            break;
        case 2:
        case 3:
            if (preparing_count > 0 && choice % 8 != 0) {
                uint32_t job_index = test_model_job_in_state(&model, JobState::Preparing, choice % preparing_count);
                test_checked_start(&queue, &model, job_index,
                                   test_lane_from_choice((choice >> 8) % (2 * lane_count), lane_count));
            } else if (preparing_count > 0) {
                test_checked_release(&queue, &model,
                                     test_model_job_in_state(&model, JobState::Preparing, choice % preparing_count));
            }
            break;
        case 4:
            if (model.running_count < running_limit && test_model_runnable_job(&model) != INVALID_INDEX) {
                test_checked_wait(&queue, &model);
            }
            break;
        case 5:
            if (model.running_count > 0)
                test_checked_finish(&queue, &model, model.running_indices[choice % model.running_count]);
            break;
        case 6: test_checked_take(&queue, &model); break;
        default:
            if (taken_count > 0)
                test_checked_release(&queue, &model, test_model_job_in_state(&model, JobState::Taken, choice % taken_count));
            break;
        }
        test_checked_counts_and_states(&queue, &model);
    }
    if (model.has_diverged || test_failure_count > 0)
        printf("  random walk: seed %llu, %u lanes\n", (unsigned long long)seed, lane_count);
    CHECK(most_in_use_count == JOB_LIMIT);
    test_checked_destroy(&queue, &model);
}

// JOB_LIMIT jobs of one lane, started in an order that is not the order of their indices, run one at
// a time in start order; JOB_LIMIT jobs of JOB_LIMIT lanes can all be Running at once.
static void test_job_limit_on_one_lane_and_on_as_many_lanes(bool has_one_lane) {
    JobQueue queue;
    TestModel model = {};
    job_queue_create(&queue);
    for (uint32_t count = 0; count < JOB_LIMIT; count += 1) test_checked_allocate(&queue, &model);
    CHECK(test_checked_allocate(&queue, &model) == INVALID_INDEX);
    for (uint32_t count = 0; count < JOB_LIMIT; count += 1) {
        uint32_t job_index = (count * 77 + 5) % JOB_LIMIT;
        test_checked_start(&queue, &model, job_index,
                           has_one_lane ? UINT32_MAX - 1 : test_lane_from_choice(count, JOB_LIMIT));
    }
    test_checked_counts_and_states(&queue, &model);
    for (uint32_t count = 0; count < JOB_LIMIT && !model.has_diverged; count += 1) {
        CHECK(test_checked_wait(&queue, &model) == (count * 77 + 5) % JOB_LIMIT);
        if (has_one_lane) {
            CHECK(test_model_runnable_job(&model) == INVALID_INDEX);
            test_checked_finish(&queue, &model, model.running_indices[0]);
        }
    }
    CHECK(model.running_count == (has_one_lane ? 0 : JOB_LIMIT));
    for (uint32_t count = 0; count < JOB_LIMIT && !has_one_lane; count += 1) {
        test_checked_finish(&queue, &model, (count * 33 + 250) % JOB_LIMIT);
    }
    CHECK(test_checked_allocate(&queue, &model) == INVALID_INDEX);
    for (uint32_t count = 0; count < JOB_LIMIT && !model.has_diverged; count += 1) {
        uint32_t job_index = test_checked_take(&queue, &model);
        CHECK(job_index == (has_one_lane ? (count * 77 + 5) % JOB_LIMIT : (count * 33 + 250) % JOB_LIMIT));
        if (job_index != INVALID_INDEX && count % 2 == 0) test_checked_release(&queue, &model, job_index);
    }
    CHECK(test_checked_take(&queue, &model) == INVALID_INDEX);
    test_checked_counts_and_states(&queue, &model);
    test_checked_destroy(&queue, &model);
}

constexpr uint32_t TEST_WORKER_LIMIT = 48;
constexpr uint64_t TEST_TIMEOUT_NANOSECONDS = (uint64_t)(TEST_PATIENCE_SECONDS * 1e9);

enum struct TestCommand : uint8_t {
    None,
    Wait,
    Finish,
    End,
};

// A worker thread that makes one call on the queue when the test's first thread tells it to, and
// nothing in between: the first thread decides the order of all calls of all threads.
struct TestWorker {
    pthread_t thread;
    JobQueue *queue;
    pthread_mutex_t mutex;
    pthread_cond_t command_changed;
    TestCommand command;
    uint32_t command_job_index;
    std::atomic<uint32_t> completed_count;
    std::atomic<uint32_t> waited_job_index;   // what the last job_queue_wait returned

    // What the first thread knows about the worker.
    uint32_t sent_count;
    bool is_in_wait;              // told to call job_queue_wait and not seen to have returned
    uint32_t running_job_index;   // INVALID_INDEX for none
};

struct TestSchedule {
    JobQueue queue;
    TestModel model;
    TestWorker workers[TEST_WORKER_LIMIT];
    uint32_t worker_count;
};

static void *test_worker_run(void *parameter) {
    TestWorker *worker = (TestWorker *)parameter;
    for (;;) {
        pthread_mutex_lock(&worker->mutex);
        while (worker->command == TestCommand::None) pthread_cond_wait(&worker->command_changed, &worker->mutex);
        TestCommand command = worker->command;
        uint32_t job_index = worker->command_job_index;
        worker->command = TestCommand::None;
        pthread_mutex_unlock(&worker->mutex);
        if (command == TestCommand::End) break;
        if (command == TestCommand::Wait) worker->waited_job_index.store(job_queue_wait(worker->queue));
        if (command == TestCommand::Finish) job_queue_finish(worker->queue, job_index);
        worker->completed_count.fetch_add(1);
    }
    return nullptr;
}

static void test_worker_send(TestWorker *worker, TestCommand command, uint32_t job_index) {
    pthread_mutex_lock(&worker->mutex);
    ASSERT(worker->command == TestCommand::None);
    worker->command = command;
    worker->command_job_index = job_index;
    worker->sent_count += 1;
    pthread_cond_signal(&worker->command_changed);
    pthread_mutex_unlock(&worker->mutex);
}

static bool test_worker_has_completed(const TestWorker *worker) {
    return worker->completed_count.load() == worker->sent_count;
}

static void test_schedule_begin(TestSchedule *schedule, uint32_t worker_count) {
    ASSERT(worker_count <= TEST_WORKER_LIMIT);
    job_queue_create(&schedule->queue);
    schedule->model = {};
    schedule->worker_count = worker_count;
    for (uint32_t worker_index = 0; worker_index < worker_count; worker_index += 1) {
        TestWorker *worker = &schedule->workers[worker_index];
        worker->queue = &schedule->queue;
        pthread_mutex_init(&worker->mutex, nullptr);
        pthread_cond_init(&worker->command_changed, nullptr);
        worker->command = TestCommand::None;
        worker->completed_count.store(0);
        worker->sent_count = 0;
        worker->is_in_wait = false;
        worker->running_job_index = INVALID_INDEX;
        int32_t result = pthread_create(&worker->thread, nullptr, test_worker_run, worker);
        ASSERT(result == 0);
    }
}

static uint32_t test_schedule_waiting_worker_count(const TestSchedule *schedule) {
    uint32_t count = 0;
    for (uint32_t worker_index = 0; worker_index < schedule->worker_count; worker_index += 1) {
        if (schedule->workers[worker_index].is_in_wait) count += 1;
    }
    return count;
}

// Waits until the queue has done what the header says follows from the calls made so far: the
// earliest jobs that may run were given to workers that are in job_queue_wait, one each, and with
// `should_wait_for_sleep` the other workers in job_queue_wait have gone to sleep. A worker that
// returns with anything else, or does not return, sets has_diverged.
static void test_schedule_settle(TestSchedule *schedule, bool should_wait_for_sleep) {
    TestModel *model = &schedule->model;
    uint32_t waiting_count = test_schedule_waiting_worker_count(schedule);
    uint32_t expected_job_indices[TEST_WORKER_LIMIT];
    uint32_t expected_count = 0;
    while (!model->is_closed && expected_count < waiting_count) {
        uint32_t job_index = test_model_runnable_job(model);
        if (job_index == INVALID_INDEX) break;
        test_model_run(model, job_index);
        expected_job_indices[expected_count] = job_index;
        expected_count += 1;
    }
    uint32_t return_count = model->is_closed ? waiting_count : expected_count;
    uint32_t returned_count = 0;
    uint64_t deadline = time_now_nanoseconds() + TEST_TIMEOUT_NANOSECONDS;
    bool has_timed_out = false;
    while (!model->has_diverged) {
        for (uint32_t worker_index = 0; worker_index < schedule->worker_count; worker_index += 1) {
            TestWorker *worker = &schedule->workers[worker_index];
            if (!worker->is_in_wait || !test_worker_has_completed(worker)) continue;
            uint32_t job_index = worker->waited_job_index.load();
            worker->is_in_wait = false;
            returned_count += 1;
            bool is_expected = model->is_closed && job_index == INVALID_INDEX;
            for (uint32_t expected = 0; expected < expected_count && job_index != INVALID_INDEX; expected += 1) {
                if (expected_job_indices[expected] != job_index) continue;
                expected_job_indices[expected] = INVALID_INDEX;
                worker->running_job_index = job_index;
                is_expected = true;
            }
            CHECK(is_expected);
            if (!is_expected) model->has_diverged = true;
        }
        if (returned_count == return_count) {
            if (!should_wait_for_sleep) break;
            pthread_mutex_lock(&schedule->queue.mutex);
            uint32_t sleeping_count = schedule->queue.waiting_worker_count;
            pthread_mutex_unlock(&schedule->queue.mutex);
            if (sleeping_count == waiting_count - returned_count) break;
        }
        has_timed_out = time_now_nanoseconds() > deadline;
        if (has_timed_out) model->has_diverged = true;
        sched_yield();
    }
    CHECK(!has_timed_out);
    test_progress_time.store(time_now_nanoseconds());
}

static void test_schedule_send_wait(TestSchedule *schedule, uint32_t worker_index, bool should_wait_for_sleep) {
    if (schedule->model.has_diverged) return;
    TestWorker *worker = &schedule->workers[worker_index];
    ASSERT(!worker->is_in_wait && worker->running_job_index == INVALID_INDEX);
    worker->is_in_wait = true;
    test_worker_send(worker, TestCommand::Wait, INVALID_INDEX);
    test_schedule_settle(schedule, should_wait_for_sleep);
}

static void test_schedule_send_finish(TestSchedule *schedule, uint32_t worker_index, bool should_wait_for_sleep) {
    if (schedule->model.has_diverged) return;
    TestWorker *worker = &schedule->workers[worker_index];
    ASSERT(worker->running_job_index != INVALID_INDEX);
    test_worker_send(worker, TestCommand::Finish, worker->running_job_index);
    uint64_t deadline = time_now_nanoseconds() + TEST_TIMEOUT_NANOSECONDS;
    while (!test_worker_has_completed(worker)) {
        if (time_now_nanoseconds() > deadline) test_abandon("job_queue_finish did not return");
        sched_yield();
    }
    test_model_finish(&schedule->model, worker->running_job_index);
    worker->running_job_index = INVALID_INDEX;
    test_schedule_settle(schedule, should_wait_for_sleep);
}

static void test_schedule_start(TestSchedule *schedule, uint32_t job_index, uint32_t lane, bool should_wait_for_sleep) {
    test_checked_start(&schedule->queue, &schedule->model, job_index, lane);
    test_schedule_settle(schedule, should_wait_for_sleep);
}

static void test_schedule_close(TestSchedule *schedule) {
    test_checked_close(&schedule->queue, &schedule->model);
    test_schedule_settle(schedule, true);
}

// Closes the queue if it is open, lets every Running job finish, ends the workers and destroys the queue.
static void test_schedule_end(TestSchedule *schedule) {
    if (schedule->model.has_diverged) test_abandon("the queue did not do what the model expects");
    test_schedule_close(schedule);
    for (uint32_t worker_index = 0; worker_index < schedule->worker_count; worker_index += 1) {
        TestWorker *worker = &schedule->workers[worker_index];
        if (worker->running_job_index != INVALID_INDEX) test_schedule_send_finish(schedule, worker_index, true);
        test_worker_send(worker, TestCommand::End, INVALID_INDEX);
        pthread_join(worker->thread, nullptr);
        pthread_mutex_destroy(&worker->mutex);
        pthread_cond_destroy(&worker->command_changed);
    }
    while (schedule->model.finished_count > 0 && !schedule->model.has_diverged)
        test_checked_take(&schedule->queue, &schedule->model);
    test_checked_counts_and_states(&schedule->queue, &schedule->model);
    job_queue_destroy(&schedule->queue);
}

// The first thread makes its own calls and tells each worker when to call job_queue_wait and
// job_queue_finish, in a random order of all of them; after every call the workers must be where
// the model says. Nine tenths of the way through the queue is closed.
static void test_random_schedule(uint64_t seed, uint32_t worker_count, uint32_t lane_count, uint32_t job_limit,
                                 uint32_t step_count) {
    TestSchedule schedule;
    test_schedule_begin(&schedule, worker_count);
    TestModel *model = &schedule.model;
    uint64_t random_state = seed;
    uint32_t step = 0;
    uint32_t wait_count = 0;
    uint32_t finish_count = 0;
    for (; step < step_count && !model->has_diverged; step += 1) {
        if (step == step_count - step_count / 10) test_schedule_close(&schedule);
        uint64_t random = random_next(&random_state);
        bool should_wait_for_sleep = (random >> 4) % 2 == 0;
        uint32_t choice = (uint32_t)(random >> 8);
        uint32_t worker_index = choice % worker_count;
        uint32_t lane = test_lane_from_choice((choice >> 8) % (2 * lane_count), lane_count);
        uint32_t in_use_count = model->in_use_count;
        uint32_t preparing_count = model->preparing_count;
        uint32_t taken_count = model->taken_count;
        switch (random % 8) {
        case 0:
            if (in_use_count < job_limit) test_checked_allocate(&schedule.queue, model);
            break;
        case 1:
            if (preparing_count > 0 && choice % 4 == 0) {
                test_checked_release(&schedule.queue, model,
                                     test_model_job_in_state(model, JobState::Preparing, choice % preparing_count));
            } else if (preparing_count > 0) {
                uint32_t job_index = test_model_job_in_state(model, JobState::Preparing, choice % preparing_count);
                test_schedule_start(&schedule, job_index, lane, should_wait_for_sleep);
            }
            break;
        case 2:
            if (in_use_count < job_limit) {
                uint32_t job_index = test_checked_allocate(&schedule.queue, model);
                if (job_index != INVALID_INDEX) test_schedule_start(&schedule, job_index, lane, should_wait_for_sleep);
            }
            break;
        case 3:
        case 4:
        case 5:
            if (schedule.workers[worker_index].running_job_index != INVALID_INDEX) {
                test_schedule_send_finish(&schedule, worker_index, should_wait_for_sleep);
                finish_count += 1;
            } else if (!schedule.workers[worker_index].is_in_wait) {
                test_schedule_send_wait(&schedule, worker_index, should_wait_for_sleep);
                wait_count += 1;
            }
            break;
        case 6: test_checked_take(&schedule.queue, model); break;
        default:
            if (taken_count > 0)
                test_checked_release(&schedule.queue, model,
                                     test_model_job_in_state(model, JobState::Taken, choice % taken_count));
            break;
        }
        test_checked_counts_and_states(&schedule.queue, model);
    }
    if (model->has_diverged || test_failure_count > 0) {
        printf("  random schedule: seed %llu, %u workers, %u lanes, at most %u jobs, step %u\n", (unsigned long long)seed,
               worker_count, lane_count, job_limit, step);
    }
    // Fewer would mean that the steps no longer lead through the workers.
    CHECK(finish_count > step_count / 20);
    printf("random schedule: %u steps, %u calls of job_queue_wait and %u of job_queue_finish by %u workers, seed %llu\n",
           step, wait_count, finish_count, worker_count, (unsigned long long)seed);
    test_schedule_end(&schedule);
}

static uint64_t test_processor_time_microseconds() {
    struct rusage usage;
    int32_t result = getrusage(RUSAGE_SELF, &usage);
    ASSERT(result == 0);
    return (uint64_t)(usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) * 1000000 +
           (uint64_t)(usage.ru_utime.tv_usec + usage.ru_stime.tv_usec);
}

// Workers for which the only Queued jobs are blocked must sleep, not look again and again: while
// nothing happens, the whole process may use next to no processor time. A worker that spins uses a
// second of it per second.
static void test_workers_sleep_while_jobs_are_blocked() {
    constexpr uint32_t WORKER_COUNT = 16;
    constexpr uint32_t BLOCKED_JOB_COUNT = 100;
    TestSchedule schedule;
    test_schedule_begin(&schedule, WORKER_COUNT);
    test_schedule_send_wait(&schedule, 0, true);
    test_schedule_start(&schedule, test_checked_allocate(&schedule.queue, &schedule.model), 7, true);
    CHECK(schedule.workers[0].running_job_index != INVALID_INDEX);
    for (uint32_t count = 0; count < BLOCKED_JOB_COUNT; count += 1) {
        test_schedule_start(&schedule, test_checked_allocate(&schedule.queue, &schedule.model), 7, true);
    }
    for (uint32_t worker_index = 1; worker_index < WORKER_COUNT; worker_index += 1)
        test_schedule_send_wait(&schedule, worker_index, true);
    CHECK(test_schedule_waiting_worker_count(&schedule) == WORKER_COUNT - 1);

    uint64_t processor_time = test_processor_time_microseconds();
    usleep(1000000);
    processor_time = test_processor_time_microseconds() - processor_time;
    test_progress_time.store(time_now_nanoseconds());
    CHECK(processor_time < 50000);
    printf("%u workers waiting for one second while %u jobs are blocked: %llu microseconds of processor time\n",
           WORKER_COUNT - 1, BLOCKED_JOB_COUNT, (unsigned long long)processor_time);

    // The finish lets exactly one job run, so exactly one worker may wake up for good.
    test_schedule_send_finish(&schedule, 0, true);
    CHECK(test_schedule_waiting_worker_count(&schedule) == WORKER_COUNT - 2);
    CHECK(schedule.model.queued_count == BLOCKED_JOB_COUNT - 1 && schedule.model.running_count == 1);
    test_schedule_end(&schedule);
}

// What the header says about a closed queue, call by call.
static void test_closed_queue() {
    TestSchedule schedule;
    test_schedule_begin(&schedule, 3);
    JobQueue *queue = &schedule.queue;
    TestModel *model = &schedule.model;
    test_schedule_send_wait(&schedule, 0, true);
    uint32_t running_index = test_checked_allocate(queue, model);
    test_schedule_start(&schedule, running_index, 5, true);
    CHECK(schedule.workers[0].running_job_index == running_index);
    uint32_t blocked_index = test_checked_allocate(queue, model);
    test_schedule_start(&schedule, blocked_index, 5, true);
    test_schedule_send_wait(&schedule, 1, true);
    test_schedule_send_wait(&schedule, 2, true);
    CHECK(test_schedule_waiting_worker_count(&schedule) == 2);

    // Both waiting workers return INVALID_INDEX, which test_schedule_settle checks.
    test_schedule_close(&schedule);
    CHECK(test_schedule_waiting_worker_count(&schedule) == 0);
    test_schedule_close(&schedule);

    // The main loop thread's calls stay valid; a job that is started now is never run.
    uint32_t late_index = test_checked_allocate(queue, model);
    CHECK(late_index != INVALID_INDEX);
    test_schedule_start(&schedule, late_index, JOB_LANE_NONE, true);
    test_schedule_send_wait(&schedule, 1, true);
    CHECK(!schedule.workers[1].is_in_wait && schedule.workers[1].running_job_index == INVALID_INDEX);
    CHECK(job_queue_unfinished_count(queue) == 3);
    CHECK(test_checked_take(queue, model) == INVALID_INDEX);

    // The Running job finishes and is taken as usual; the job behind it in its lane stays Queued.
    test_schedule_send_finish(&schedule, 0, true);
    test_schedule_send_wait(&schedule, 0, true);
    CHECK(!schedule.workers[0].is_in_wait && schedule.workers[0].running_job_index == INVALID_INDEX);
    CHECK(test_checked_take(queue, model) == running_index);
    test_checked_release(queue, model, running_index);
    CHECK(test_checked_allocate(queue, model) != INVALID_INDEX);
    CHECK(job_queue_unfinished_count(queue) == 2);
    CHECK(model->states[blocked_index] == JobState::Queued && model->states[late_index] == JobState::Queued);
    test_checked_counts_and_states(queue, model);

    // Destroying with jobs that are Queued, Preparing and Free is allowed and leaves all zeros.
    test_schedule_end(&schedule);
    JobQueue zero_filled_queue;
    memset((void *)&zero_filled_queue, 0, sizeof(zero_filled_queue));
    CHECK(memcmp((void *)queue, (void *)&zero_filled_queue, sizeof(*queue)) == 0);
    job_queue_destroy(queue);
    CHECK(memcmp((void *)queue, (void *)&zero_filled_queue, sizeof(*queue)) == 0);
}

int32_t main() {
    test_progress_time.store(time_now_nanoseconds());
    pthread_t watchdog;
    int32_t watchdog_result = pthread_create(&watchdog, nullptr, test_watchdog_run, nullptr);
    ASSERT(watchdog_result == 0);

    test_every_order_of_three_jobs();
    test_job_limit_on_one_lane_and_on_as_many_lanes(true);
    test_job_limit_on_one_lane_and_on_as_many_lanes(false);
    test_random_walk(1, 1, 1, 200000);
    test_random_walk(2, 2, 3, 200000);
    test_random_walk(3, 3, 8, 200000);
    test_random_walk(4, 300, JOB_LIMIT, 200000);
    test_random_walk(5, 16, 16, 200000);

    test_closed_queue();
    test_workers_sleep_while_jobs_are_blocked();
    uint32_t step_count = memory_is_guarded() ? 50000 : 200000;
    test_random_schedule(11, 1, 1, 2, step_count);
    test_random_schedule(12, 2, 1, 3, step_count);
    test_random_schedule(13, 3, 2, 3, step_count);
    test_random_schedule(14, 2, 2, 3, step_count);
    test_random_schedule(15, 4, 2, 8, step_count);
    test_random_schedule(16, 16, 4, JOB_LIMIT, step_count);
    test_random_schedule(17, TEST_WORKER_LIMIT, 300, JOB_LIMIT, step_count);

    test_is_finished.store(true);
    pthread_join(watchdog, nullptr);
    return test_finish("app_job_queue_model");
}
