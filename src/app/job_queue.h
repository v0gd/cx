#pragma once

#include <pthread.h>

#include "base/base.h"

// Hands jobs from the main loop thread to worker threads and their results back. The queue moves
// job indices only. What a job is (its kind, parameters, results, memory and JobControl) lives in
// a table of the application that the same indices address; a worker thread is a loop in the
// application that waits for an index, executes that job and reports it finished:
//
//     main loop thread                                 worker thread
//     index = job_queue_allocate(&queue);              for (;;) {
//     <describe job `index` in the table>                  index = job_queue_wait(&queue);
//     job_queue_start(&queue, index, lane);                if (index == INVALID_INDEX) break;
//     ...                                                  <execute job `index`>
//     for (;;) {                                           job_queue_finish(&queue, index);
//         index = job_queue_take_finished(&queue);         <wake the main loop>
//         if (index == INVALID_INDEX) break;           }
//         <use the results of job `index`>
//         job_queue_release(&queue, index);
//     }
//
// The state of a job says which thread may touch its table entry: the main loop thread while it is
// Preparing or Taken, one worker thread while it is Running, nobody in between. That is the whole
// synchronization of job data; the queue's own members are guarded by its mutex.
//
// Background jobs. A job of long work that nobody waits for at the keyboard is marked with
// job_queue_set_background before it is started. At most `background_limit` of them are Running
// at a time, and a worker that is free takes the earliest job that is not one of them first: the
// other jobs wait for each other only, never for a background job, as long as the limit is below
// the number of worker threads.
//
// Every function is O(JOB_LIMIT) at worst; job_queue_wait is that each time it wakes up, which
// happens when a job may have become runnable or the queue was closed.

constexpr uint32_t JOB_LIMIT = 256;
constexpr uint32_t JOB_LANE_NONE = UINT32_MAX;

enum struct JobState : uint8_t {
    Free,
    Preparing,
    Queued,
    Running,
    Finished,
    Taken,
};

struct JobQueue {
    pthread_mutex_t mutex;
    pthread_cond_t job_became_runnable;
    JobState states[JOB_LIMIT];
    uint32_t lanes[JOB_LIMIT];
    // A Queued job is blocked while a job of its lane that was started earlier is Queued or Running.
    bool is_blocked[JOB_LIMIT];
    bool is_background[JOB_LIMIT];
    uint32_t background_limit;           // JOB_LIMIT unless job_queue_set_background_limit says otherwise
    uint32_t running_background_count;
    // Among the jobs that are and those that are not background jobs: run in the order they were
    // started. All jobs are taken in the order they finished.
    uint64_t start_sequences[JOB_LIMIT];
    uint64_t finish_sequences[JOB_LIMIT];
    uint64_t next_sequence;
    uint32_t waiting_worker_count;
    bool is_created;
    bool is_closed;
};

void job_queue_create(JobQueue *queue);
// Call after job_queue_close, once every worker thread has ended, so that no job is Running. Jobs
// in the other states need not be released first.
void job_queue_destroy(JobQueue *queue);

// Main loop thread. A Free job becomes Preparing; INVALID_INDEX when all JOB_LIMIT are in use, in
// which case the caller tries again in a later frame.
uint32_t job_queue_allocate(JobQueue *queue);
// How many background jobs run at a time: at least 1.
void job_queue_set_background_limit(JobQueue *queue, uint32_t background_limit);
// Makes a Preparing job a background job.
void job_queue_set_background(JobQueue *queue, uint32_t job_index);
// Preparing becomes Queued. Jobs with the same `lane` run one at a time, in the order they were
// started: a lane stands for something only one thread may use at a time, such as a GitRepository.
// Jobs with JOB_LANE_NONE run whenever a worker is free.
void job_queue_start(JobQueue *queue, uint32_t job_index, uint32_t lane);
// The job that finished first among those not yet taken becomes Taken; INVALID_INDEX when there is none.
uint32_t job_queue_take_finished(JobQueue *queue);
// Taken, or Preparing for a job that is not started after all, becomes Free.
void job_queue_release(JobQueue *queue, uint32_t job_index);
// Queued and Running jobs.
uint32_t job_queue_unfinished_count(JobQueue *queue);
// From now on job_queue_wait returns INVALID_INDEX, also to the workers waiting in it. Jobs that
// are Queued stay Queued and are never run, and so do jobs that are started later; Running jobs
// finish and are taken as usual. A job that must not be lost, such as a save, therefore has to be
// Finished before the queue is closed. Closing a closed queue does nothing.
//
// To shut down: close, wait until every worker thread has ended, then take what is Finished. Every
// job that was started and is not taken by then is Queued and was never run:
// job_queue_take_finished never returns it, job_queue_unfinished_count counts it for good, and its
// table entry belongs to the main loop thread again.
void job_queue_close(JobQueue *queue);

// Worker threads. Blocks until a Queued job may run (no Running job has its lane, and for a
// background job fewer than background_limit of them are Running), makes the earliest such job
// that is no background job Running, or else the earliest background job, and returns it;
// INVALID_INDEX once the queue is closed.
uint32_t job_queue_wait(JobQueue *queue);
// Running becomes Finished.
void job_queue_finish(JobQueue *queue, uint32_t job_index);
