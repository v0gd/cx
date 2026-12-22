#include "app/job_queue.h"

static void job_queue_lock(JobQueue *queue) {
    int32_t result = pthread_mutex_lock(&queue->mutex);
    ASSERT(result == 0);
}

static void job_queue_unlock(JobQueue *queue) {
    int32_t result = pthread_mutex_unlock(&queue->mutex);
    ASSERT(result == 0);
}

// Called with the mutex held, once for each job that became runnable. That is enough, because
// whenever the mutex is free, no worker sleeps in pthread_cond_wait or at least as many workers are
// about to look for a job (woken and not yet looking, or entering job_queue_wait) as jobs are
// runnable. A job that becomes runnable keeps that true: it wakes a sleeping worker, and when none
// sleeps, which includes workers that count as waiting but are already woken, the signal is not
// needed. A worker that looks keeps it true: it takes a runnable job, or finds none and only then
// sleeps. Workers that neither sleep nor look run a job and look when they have finished it.
static void job_queue_wake_one_worker(JobQueue *queue) {
    if (queue->waiting_worker_count == 0) return;
    int32_t result = pthread_cond_signal(&queue->job_became_runnable);
    ASSERT(result == 0);
}

void job_queue_create(JobQueue *queue) {
    memset((void *)queue, 0, sizeof(*queue));
    int32_t mutex_result = pthread_mutex_init(&queue->mutex, nullptr);
    ASSERT(mutex_result == 0);
    int32_t condition_result = pthread_cond_init(&queue->job_became_runnable, nullptr);
    ASSERT(condition_result == 0);
    queue->background_limit = JOB_LIMIT;
    queue->is_created = true;
}

void job_queue_destroy(JobQueue *queue) {
    // A zero-filled queue has no mutex to lock, and no other thread uses a queue that is destroyed.
    if (queue->is_created) {
        job_queue_lock(queue);
        ASSERT(queue->is_closed);
        ASSERT(queue->waiting_worker_count == 0);
        for (uint32_t job_index = 0; job_index < JOB_LIMIT; job_index += 1) {
            ASSERT(queue->states[job_index] != JobState::Running);
        }
        job_queue_unlock(queue);
        int32_t condition_result = pthread_cond_destroy(&queue->job_became_runnable);
        ASSERT(condition_result == 0);
        int32_t mutex_result = pthread_mutex_destroy(&queue->mutex);
        ASSERT(mutex_result == 0);
    }
    memset((void *)queue, 0, sizeof(*queue));
}

uint32_t job_queue_allocate(JobQueue *queue) {
    job_queue_lock(queue);
    uint32_t allocated_index = INVALID_INDEX;
    for (uint32_t job_index = 0; job_index < JOB_LIMIT; job_index += 1) {
        if (queue->states[job_index] == JobState::Free) {
            queue->states[job_index] = JobState::Preparing;
            queue->is_background[job_index] = false;
            allocated_index = job_index;
            break;
        }
    }
    job_queue_unlock(queue);
    return allocated_index;
}

void job_queue_set_background_limit(JobQueue *queue, uint32_t background_limit) {
    job_queue_lock(queue);
    queue->background_limit = maximum<uint32_t>(background_limit, 1);
    // Background jobs that waited for the old limit may run now.
    int32_t result = pthread_cond_broadcast(&queue->job_became_runnable);
    ASSERT(result == 0);
    job_queue_unlock(queue);
}

void job_queue_set_background(JobQueue *queue, uint32_t job_index) {
    ASSERT(job_index < JOB_LIMIT);
    job_queue_lock(queue);
    ASSERT(queue->states[job_index] == JobState::Preparing);
    queue->is_background[job_index] = true;
    job_queue_unlock(queue);
}

void job_queue_start(JobQueue *queue, uint32_t job_index, uint32_t lane) {
    ASSERT(job_index < JOB_LIMIT);
    job_queue_lock(queue);
    ASSERT(queue->states[job_index] == JobState::Preparing);
    bool is_blocked = false;
    if (lane != JOB_LANE_NONE) {
        for (uint32_t other_index = 0; other_index < JOB_LIMIT; other_index += 1) {
            JobState other_state = queue->states[other_index];
            if ((other_state == JobState::Queued || other_state == JobState::Running) && queue->lanes[other_index] == lane) {
                is_blocked = true;
                break;
            }
        }
    }
    queue->states[job_index] = JobState::Queued;
    queue->lanes[job_index] = lane;
    queue->is_blocked[job_index] = is_blocked;
    queue->start_sequences[job_index] = queue->next_sequence;
    queue->next_sequence += 1;
    if (!is_blocked) job_queue_wake_one_worker(queue);
    job_queue_unlock(queue);
}

uint32_t job_queue_take_finished(JobQueue *queue) {
    job_queue_lock(queue);
    uint32_t taken_index = INVALID_INDEX;
    for (uint32_t job_index = 0; job_index < JOB_LIMIT; job_index += 1) {
        if (queue->states[job_index] != JobState::Finished) continue;
        if (taken_index == INVALID_INDEX || queue->finish_sequences[job_index] < queue->finish_sequences[taken_index]) {
            taken_index = job_index;
        }
    }
    if (taken_index != INVALID_INDEX) queue->states[taken_index] = JobState::Taken;
    job_queue_unlock(queue);
    return taken_index;
}

void job_queue_release(JobQueue *queue, uint32_t job_index) {
    ASSERT(job_index < JOB_LIMIT);
    job_queue_lock(queue);
    ASSERT(queue->states[job_index] == JobState::Taken || queue->states[job_index] == JobState::Preparing);
    queue->states[job_index] = JobState::Free;
    job_queue_unlock(queue);
}

uint32_t job_queue_unfinished_count(JobQueue *queue) {
    job_queue_lock(queue);
    uint32_t unfinished_count = 0;
    for (uint32_t job_index = 0; job_index < JOB_LIMIT; job_index += 1) {
        JobState state = queue->states[job_index];
        if (state == JobState::Queued || state == JobState::Running) unfinished_count += 1;
    }
    job_queue_unlock(queue);
    return unfinished_count;
}

void job_queue_close(JobQueue *queue) {
    job_queue_lock(queue);
    queue->is_closed = true;
    int32_t result = pthread_cond_broadcast(&queue->job_became_runnable);
    ASSERT(result == 0);
    job_queue_unlock(queue);
}

uint32_t job_queue_wait(JobQueue *queue) {
    job_queue_lock(queue);
    uint32_t runnable_index = INVALID_INDEX;
    while (!queue->is_closed) {
        uint32_t background_index = INVALID_INDEX;
        bool has_background_room = queue->running_background_count < queue->background_limit;
        for (uint32_t job_index = 0; job_index < JOB_LIMIT; job_index += 1) {
            if (queue->states[job_index] != JobState::Queued || queue->is_blocked[job_index]) continue;
            if (queue->is_background[job_index] && !has_background_room) continue;
            uint32_t *earliest_index = queue->is_background[job_index] ? &background_index : &runnable_index;
            if (*earliest_index == INVALID_INDEX ||
                queue->start_sequences[job_index] < queue->start_sequences[*earliest_index]) {
                *earliest_index = job_index;
            }
        }
        if (runnable_index == INVALID_INDEX) runnable_index = background_index;
        if (runnable_index != INVALID_INDEX) {
            queue->states[runnable_index] = JobState::Running;
            queue->running_background_count += queue->is_background[runnable_index] ? 1 : 0;
            break;
        }
        queue->waiting_worker_count += 1;
        int32_t result = pthread_cond_wait(&queue->job_became_runnable, &queue->mutex);
        ASSERT(result == 0);
        queue->waiting_worker_count -= 1;
    }
    job_queue_unlock(queue);
    return runnable_index;
}

void job_queue_finish(JobQueue *queue, uint32_t job_index) {
    ASSERT(job_index < JOB_LIMIT);
    job_queue_lock(queue);
    ASSERT(queue->states[job_index] == JobState::Running);
    queue->states[job_index] = JobState::Finished;
    queue->finish_sequences[job_index] = queue->next_sequence;
    queue->next_sequence += 1;
    if (queue->is_background[job_index]) {
        // A background job that waited for the limit may run now; a worker that finds none sleeps again.
        queue->running_background_count -= 1;
        job_queue_wake_one_worker(queue);
    }
    uint32_t lane = queue->lanes[job_index];
    if (lane != JOB_LANE_NONE) {
        uint32_t next_index = INVALID_INDEX;
        for (uint32_t other_index = 0; other_index < JOB_LIMIT; other_index += 1) {
            if (queue->states[other_index] != JobState::Queued || queue->lanes[other_index] != lane) continue;
            if (next_index == INVALID_INDEX || queue->start_sequences[other_index] < queue->start_sequences[next_index]) {
                next_index = other_index;
            }
        }
        if (next_index != INVALID_INDEX) {
            ASSERT(queue->is_blocked[next_index]);
            queue->is_blocked[next_index] = false;
            job_queue_wake_one_worker(queue);
        }
    }
    job_queue_unlock(queue);
}
