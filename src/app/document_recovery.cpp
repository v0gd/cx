#include "app/document_recovery.h"

#include <cstring>
#include <stdlib.h>
#include <unistd.h>

#include "app/app.h"

constexpr uint32_t DOCUMENT_RECOVERY_JOB_POLL_MICROSECONDS = 500;

static DocumentRecovery *document_recovery(App *app) {
    return &app->session.document_recovery;
}

// A warning of `name`, `start`, the message of `result` unless that is Ok, and `end`. False when
// the status line keeps a heavier message and dropped this one.
static bool document_recovery_report(App *app, String name, String start, FileResult result, String end) {
    StringBuilder message = status_line_begin_message(app, MessageKind::Warning);
    if (message.capacity == 0) return false;
    status_line_append_path(&message, name);
    string_builder_append(&message, start);
    if (result != FileResult::Ok) file_result_append_message(&message, result);
    string_builder_append(&message, end);
    status_line_end_message(app, &message);
    app->is_draw_needed = true;
    return true;
}

void document_recovery_create(App *app) {
    DocumentRecovery *recovery = document_recovery(app);
    *recovery = {};
    recovery->is_created = true;
    recovery->total_size_limit = DOCUMENT_RECOVERY_TOTAL_SIZE_LIMIT;
}

void document_recovery_take_owner(App *app, FileRecoveryOwner *owner) {
    DocumentRecovery *recovery = document_recovery(app);
    if (recovery->is_abandoned) {
        // The descriptor of an owner that a job still carried went with the abandoning.
        if (owner->id != recovery->owner.id) file_recovery_owner_abandon(owner);
    } else if (recovery->owner.id == 0) {
        recovery->owner = *owner;
    } else if (owner->id != recovery->owner.id) {
        file_recovery_owner_close(owner);
    }
    *owner = {};
}

void document_recovery_abandon(App *app) {
    DocumentRecovery *recovery = document_recovery(app);
    uint64_t owner_id = recovery->owner.id;
    file_recovery_owner_abandon(&recovery->owner);
    recovery->owner.id = owner_id;
    recovery->is_abandoned = true;
}

bool document_recovery_remove(App *app, uint64_t id) {
    DocumentRecovery *recovery = document_recovery(app);
    if (recovery->removed_id_count == DOCUMENT_RECOVERY_REMOVAL_LIMIT) return false;
    recovery->removed_ids[recovery->removed_id_count] = id;
    recovery->removed_id_count += 1;
    if (!recovery->is_abandoned) file_document_recovery_remove_name(&recovery->owner, id);
    return true;
}

// Removes the recovery file of the document and stops a job that is writing it. False when the
// removals have no room: the entry stays for a later frame.
static bool document_recovery_forget(App *app, uint32_t document_index) {
    DocumentRecovery *recovery = document_recovery(app);
    DocumentRecoveryEntry *entry = &recovery->entries[document_index];
    if (entry->recovery_id != 0 && recovery->removed_id_count == DOCUMENT_RECOVERY_REMOVAL_LIMIT) return false;
    // Before the names go (file_document_recovery_remove_name says why).
    if (recovery->is_job_running && recovery->is_writing && recovery->writing_document_index == document_index) {
        job_request_cancel(app, recovery->job_index);
    }
    if (entry->recovery_id != 0) {
        document_recovery_remove(app, entry->recovery_id);
        recovery->total_size -= entry->held_size;
    }
    DocumentRecoveryEntry kept = {};
    kept.generation = entry->generation;
    kept.is_limit_reported = entry->is_limit_reported;
    kept.reported_write_result = entry->reported_write_result;
    // The bound on the bytes per second holds across an undo to the saved state and the next edit.
    kept.has_written = entry->has_written;
    kept.write_start_nanoseconds = entry->write_start_nanoseconds;
    *entry = kept;
    return true;
}

void document_recovery_adopt(App *app, uint32_t document_index, uint64_t id, uint64_t size, bool is_record_current) {
    DocumentRecovery *recovery = document_recovery(app);
    DocumentRecoveryEntry *entry = &recovery->entries[document_index];
    const AppDocument *document = &app->documents[document_index];
    // What the entry knew is about another file, or about another document that had this index.
    if (entry->recovery_id != 0 && entry->recovery_id != id) document_recovery_forget(app, document_index);
    bool is_same_document = entry->generation == document->generation;
    bool is_limit_reported = entry->is_limit_reported && is_same_document;
    FileResult reported_write_result = is_same_document ? entry->reported_write_result : FileResult::Ok;
    *entry = {};
    entry->generation = document->generation;
    entry->is_limit_reported = is_limit_reported;
    entry->reported_write_result = reported_write_result;
    entry->is_unsaved = true;
    entry->recovery_id = id;
    entry->held_state_id = is_record_current ? document->document.state_id : 0;
    entry->held_size = size;
    entry->noted_state_id = document->document.state_id;
    entry->changed_nanoseconds = app_time_nanoseconds(app);
    entry->has_unheld_state = !is_record_current;
    entry->unheld_nanoseconds = entry->changed_nanoseconds;
    recovery->total_size += size;
}

// Starts the job: it removes everything that waits to be removed and, when `document_index` is
// not INVALID_INDEX, writes that document. False when it could not start; nothing has changed then.
static bool document_recovery_start_job(App *app, uint32_t document_index, uint64_t now) {
    DocumentRecovery *recovery = document_recovery(app);
    if (document_index != INVALID_INDEX && !app_document_begin_job(app, document_index)) document_index = INVALID_INDEX;
    if (document_index == INVALID_INDEX && recovery->removed_id_count == 0) return false;
    uint32_t job_index = job_allocate(app, (uint8_t)SessionJobKind::DocumentRecovery);
    Job *job = job_index != INVALID_INDEX ? &app->jobs.items[job_index] : nullptr;
    DocumentRecoveryJobParameters *parameters = job != nullptr ? &job->session_parameters.document_recovery : nullptr;
    bool is_ready = job != nullptr;
    if (is_ready) {
        parameters->owner = recovery->owner;
        parameters->removed_ids = arena_allocate_array<uint64_t>(&job->arena, recovery->removed_id_count);
        is_ready = parameters->removed_ids != nullptr;
    }
    if (is_ready) {
        memcpy(parameters->removed_ids, recovery->removed_ids, recovery->removed_id_count * sizeof(uint64_t));
        parameters->removed_id_count = recovery->removed_id_count;
    }
    if (is_ready && document_index != INVALID_INDEX) {
        const AppDocument *document = &app->documents[document_index];
        parameters->has_write = true;
        parameters->path = string_copy(app_document_path(app, document_index), &job->arena);
        parameters->expected_identity = document->identity;
        is_ready = parameters->path.data != nullptr &&
                   document_snapshot_create(&parameters->snapshot, &document->document, &job->arena);
    }
    if (!is_ready) {
        if (job != nullptr) job_discard(app, job_index);
        if (document_index != INVALID_INDEX) app_document_end_job(app, document_index);
        return false;
    }

    recovery->removed_id_count = 0;
    recovery->is_job_running = true;
    recovery->job_index = job_index;
    recovery->is_writing = document_index != INVALID_INDEX;
    if (recovery->is_writing) {
        DocumentRecoveryEntry *entry = &recovery->entries[document_index];
        while (entry->recovery_id == 0) entry->recovery_id = ((uint64_t)arc4random() << 32) | arc4random();
        parameters->recovery_id = entry->recovery_id;
        entry->has_written = true;
        entry->write_start_nanoseconds = now;
        entry->has_unheld_state = false;
        recovery->writing_document_index = document_index;
        recovery->writing_recovery_id = entry->recovery_id;
        recovery->writing_state_id = parameters->snapshot.state_id;
        recovery->writing_size = parameters->snapshot.size;
        job->document_index = document_index;
    }
    job_set_background(app, job_index);
    job_start(app, job_index, JOB_LANE_NONE);
    return true;
}

void document_recovery_execute_job(Job *job) {
    const DocumentRecoveryJobParameters *parameters = &job->session_parameters.document_recovery;
    DocumentRecoveryJobResult *result = &job->session_result.document_recovery;
    result->owner = parameters->owner;
    if (result->owner.id == 0) result->owner_result = file_recovery_owner_open(&result->owner);
    if (result->owner.id == 0) {
        result->write_result = result->owner_result;
        return;
    }
    result->remove_result =
        file_document_recovery_remove(&result->owner, parameters->removed_ids, parameters->removed_id_count);
    if (!parameters->has_write) return;
    FileDocumentRecoveryRequest request = {};
    request.owner = &result->owner;
    request.id = parameters->recovery_id;
    request.path = parameters->path;
    request.expected_identity = parameters->expected_identity;
    request.snapshot = &parameters->snapshot;
    result->write_result = file_document_recovery_write(&request, &job->control);
}

void document_recovery_handle_job(App *app, uint32_t job_index) {
    DocumentRecovery *recovery = document_recovery(app);
    Job *job = &app->jobs.items[job_index];
    DocumentRecoveryJobResult *result = &job->session_result.document_recovery;
    bool has_write = job->session_parameters.document_recovery.has_write;
    if (!recovery->is_created) {
        // The session ended while the job was held up: what it wrote is not wanted any more.
        if (has_write)
            file_document_recovery_remove(&result->owner, &job->session_parameters.document_recovery.recovery_id, 1);
        file_recovery_owner_close(&result->owner);
        return;
    }
    document_recovery_take_owner(app, &result->owner);
    recovery->is_job_running = false;
    recovery->is_writing = false;
    if (has_write) app_document_end_job(app, job->document_index);
    job_set_unchanged(app, job_index);
    if (app->is_closing) return;

    if (result->remove_result != FileResult::Ok && result->remove_result != recovery->last_remove_result) {
        document_recovery_report(app, {}, string_literal("a recovery file was not removed, and the next start offers it: "),
                                 result->remove_result, {});
    }
    recovery->last_remove_result = result->remove_result;
    if (!has_write) return;

    uint32_t document_index = job->document_index;
    DocumentRecoveryEntry *entry = &recovery->entries[document_index];
    // A document that was forgotten while the job ran has its file removed by the next job.
    bool is_current = entry->recovery_id == recovery->writing_recovery_id && entry->recovery_id != 0;
    FileResult write_result = result->write_result;
    if (write_result == FileResult::Ok && is_current) {
        recovery->total_size = recovery->total_size - entry->held_size + recovery->writing_size;
        entry->held_state_id = recovery->writing_state_id;
        entry->held_size = recovery->writing_size;
    }
    // The document was forgotten while the job ran: nobody waits for that file.
    if (!is_current) return;
    if (write_result == FileResult::Ok) {
        entry->reported_write_result = FileResult::Ok;
        // The notice that the document has none is void, whether it is owed or was said.
        DocumentRecoveryNotice not_written = DocumentRecoveryNotice::NotWritten;
        if (entry->owed_notice == not_written) entry->owed_notice = DocumentRecoveryNotice::None;
        if (entry->reported_notice == not_written) entry->reported_notice = DocumentRecoveryNotice::None;
    }
    if (write_result == FileResult::Ok || write_result == FileResult::Cancelled) return;
    recovery->retry_nanoseconds = app_time_nanoseconds(app) + DOCUMENT_RECOVERY_RETRY_NANOSECONDS;
    recovery->failed_write_result = write_result;
    // What the write should have held is unheld again.
    if (!entry->has_unheld_state) entry->unheld_nanoseconds = entry->write_start_nanoseconds;
    entry->has_unheld_state = true;
    if (write_result != entry->reported_write_result) {
        entry->owed_notice = DocumentRecoveryNotice::NotWritten;
        entry->owed_write_result = write_result;
    }
}

// Says what the entry owes the user about its document: the fact first, then the reason, then
// what it means, because a narrow status line cuts a message at its end. It stays owed while the
// status line keeps a heavier message: the frame after that one went says it.
static void document_recovery_report_notice(App *app, uint32_t document_index) {
    DocumentRecoveryEntry *entry = &document_recovery(app)->entries[document_index];
    bool is_write = entry->owed_notice == DocumentRecoveryNotice::NotWritten;
    String start = string_literal(" has no recovery file (");
    if (entry->owed_notice == DocumentRecoveryNotice::TooLarge) {
        start = string_literal(" has no recovery file (it is too large");
    } else if (entry->owed_notice == DocumentRecoveryNotice::TotalTooLarge) {
        start = string_literal(" has no recovery file (all recovery files together would be too large");
    }
    FileResult result = is_write ? entry->owed_write_result : FileResult::Ok;
    String end = string_literal("): a crash loses its unsaved text");
    if (!document_recovery_report(app, app_document_name(app, document_index), start, result, end)) return;
    if (is_write) {
        entry->reported_write_result = result;
    } else {
        entry->is_limit_reported = true;
    }
    entry->reported_notice = entry->owed_notice;
    entry->reported_message_sequence = app->status_line.message_sequence;
    entry->owed_notice = DocumentRecoveryNotice::None;
}

void document_recovery_update(App *app) {
    DocumentRecovery *recovery = document_recovery(app);
    if (app->is_closing || recovery->is_abandoned || !recovery->is_created) return;
    uint64_t now = app_time_nanoseconds(app);
    uint64_t next_due_nanoseconds = UINT64_MAX;
    uint64_t due_nanoseconds = UINT64_MAX;
    uint32_t due_document_index = INVALID_INDEX;
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT; index += 1) {
        const AppDocument *document = &app->documents[index];
        DocumentRecoveryEntry *entry = &recovery->entries[index];
        bool has_entry = entry->is_unsaved || entry->recovery_id != 0;
        bool is_same_document = document->is_used && document->generation == entry->generation;
        bool is_unsaved = document->is_used && document->is_loaded && !document->is_closing && !document->is_removed_file &&
                          app_document_is_unsaved(app, index);
        if (has_entry && (!is_same_document || !is_unsaved) && !document_recovery_forget(app, index)) continue;
        if (!document->is_used) {
            *entry = {};
            continue;
        }
        if (!is_same_document) {
            *entry = {};
            entry->generation = document->generation;
        }
        if (!is_unsaved) continue;

        uint64_t state_id = document->document.state_id;
        if (!entry->is_unsaved || state_id != entry->noted_state_id) {
            entry->is_unsaved = true;
            entry->noted_state_id = state_id;
            entry->changed_nanoseconds = now;
            if (!entry->has_unheld_state) {
                entry->has_unheld_state = true;
                entry->unheld_nanoseconds = now;
            }
        }
        if (entry->reported_notice != DocumentRecoveryNotice::None &&
            entry->reported_message_sequence != app->status_line.message_sequence) {
            // A notice that became owed since then says what is true now.
            if (entry->owed_notice == DocumentRecoveryNotice::None &&
                status_line_is_message_replaced(app, entry->reported_message_sequence, MessageKind::Warning)) {
                entry->owed_notice = entry->reported_notice;
                entry->owed_write_result = entry->reported_write_result;
            }
            entry->reported_notice = DocumentRecoveryNotice::None;
        }
        bool is_held = entry->held_state_id == state_id && entry->recovery_id != 0;
        bool is_being_written = recovery->is_job_running && recovery->is_writing &&
                                recovery->writing_document_index == index && recovery->writing_state_id == state_id;
        uint64_t size = document->document.size;
        bool is_too_large = size > DOCUMENT_RECOVERY_SIZE_LIMIT;
        bool is_total_too_large = recovery->total_size - entry->held_size + size > recovery->total_size_limit;
        bool is_refused = !is_held && !is_being_written && (is_too_large || is_total_too_large);
        if (is_refused && !entry->is_limit_reported) {
            entry->owed_notice = is_too_large ? DocumentRecoveryNotice::TooLarge : DocumentRecoveryNotice::TotalTooLarge;
        } else if (!is_refused && entry->owed_notice != DocumentRecoveryNotice::NotWritten) {
            entry->owed_notice = DocumentRecoveryNotice::None;
        }
        uint64_t idle_nanoseconds = entry->changed_nanoseconds + DOCUMENT_RECOVERY_IDLE_NANOSECONDS;
        if (is_held || is_being_written) {
            entry->has_unheld_state = false;
        } else if (!is_refused) {
            uint64_t document_due =
                minimum(idle_nanoseconds, entry->unheld_nanoseconds + DOCUMENT_RECOVERY_LATEST_NANOSECONDS);
            if (entry->has_written) {
                uint64_t interval = (uint64_t)((double)size / (double)DOCUMENT_RECOVERY_BYTES_PER_SECOND * 1.0e9);
                document_due = maximum(document_due, entry->write_start_nanoseconds + interval);
            }
            if (document_due <= now && recovery->retry_nanoseconds > now &&
                recovery->failed_write_result != entry->reported_write_result) {
                entry->owed_notice = DocumentRecoveryNotice::NotWritten;
                entry->owed_write_result = recovery->failed_write_result;
            }
            document_due = maximum(document_due, recovery->retry_nanoseconds);
            if (document_due > now) {
                next_due_nanoseconds = minimum(next_due_nanoseconds, document_due);
            } else if (document_due < due_nanoseconds) {
                due_nanoseconds = document_due;
                due_document_index = index;
            }
        }
        if (entry->owed_notice != DocumentRecoveryNotice::None) {
            if (idle_nanoseconds <= now) {
                document_recovery_report_notice(app, index);
            } else {
                next_due_nanoseconds = minimum(next_due_nanoseconds, idle_nanoseconds);
            }
        }
    }
    if (recovery->is_job_running || (recovery->is_waiting_for_start && recovery->owner.id == 0)) return;
    if (due_document_index != INVALID_INDEX || recovery->removed_id_count > 0) {
        document_recovery_start_job(app, due_document_index, now);
    } else if (next_due_nanoseconds != UINT64_MAX && !app->is_headless) {
        app_request_frame_at(app, next_due_nanoseconds);
    }
}

void document_recovery_destroy(App *app) {
    DocumentRecovery *recovery = document_recovery(app);
    if (!recovery->is_created) return;
    if (recovery->is_job_running) job_request_cancel(app, recovery->job_index);
    // The job of the start is waited for as well: the owner it may have opened is closed here.
    uint64_t wait_start_nanoseconds = time_now_nanoseconds();
    while ((recovery->is_job_running || recovery->is_waiting_for_start) &&
           time_now_nanoseconds() - wait_start_nanoseconds < SESSION_END_WAIT_NANOSECONDS) {
        if (jobs_take_finished(app) == 0) usleep(DOCUMENT_RECOVERY_JOB_POLL_MICROSECONDS);
    }
    if (recovery->is_abandoned) {
        *recovery = {};
        return;
    }
    uint64_t ids[APP_DOCUMENT_LIMIT + DOCUMENT_RECOVERY_REMOVAL_LIMIT + 1];
    uint32_t id_count = 0;
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT; index += 1) {
        const DocumentRecoveryEntry *entry = &recovery->entries[index];
        if (entry->recovery_id == 0) continue;
        ids[id_count] = entry->recovery_id;
        id_count += 1;
    }
    for (uint32_t index = 0; index < recovery->removed_id_count; index += 1) {
        ids[id_count] = recovery->removed_ids[index];
        id_count += 1;
    }
    if (recovery->is_writing) {
        ids[id_count] = recovery->writing_recovery_id;
        id_count += 1;
    }
    file_document_recovery_remove(&recovery->owner, ids, id_count);
    // A job that is still held up in the file system uses the owner: its handler closes it.
    if (!recovery->is_job_running && !recovery->is_waiting_for_start) file_recovery_owner_close(&recovery->owner);
    *recovery = {};
}
