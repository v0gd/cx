#pragma once

#include <atomic>

#include "base/base.h"

// What a job shares with the thread that started it: how far the job is, and the wish that it stops.
// A function that takes a JobControl looks at is_cancel_requested at least every few milliseconds
// of work and then returns its "cancelled" result, leaving everything it was asked to change as
// that result describes. That bounds the work it still does, not the time until it has returned:
// before it returns it gives back what it holds, and memory by the gigabyte costs the system
// milliseconds per gigabyte (the load of a document states its bound in app/job.h). The parameter
// may always be null.
//
// A JobControl is zero-filled before the job starts and is not copied or moved while the job runs.
struct JobControl {
    std::atomic<uint64_t> done_size;
    std::atomic<uint64_t> total_size;   // 0 while it is not known
    std::atomic<bool> is_cancel_requested;
};

inline bool job_control_is_cancel_requested(const JobControl *control) {
    return control != nullptr && control->is_cancel_requested.load(std::memory_order_relaxed);
}

inline void job_control_set_total_size(JobControl *control, uint64_t total_size) {
    if (control != nullptr) control->total_size.store(total_size, std::memory_order_relaxed);
}

inline void job_control_add_done_size(JobControl *control, uint64_t size) {
    if (control != nullptr) control->done_size.fetch_add(size, std::memory_order_relaxed);
}
