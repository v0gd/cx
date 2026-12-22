#pragma once

#include "app/app_document.h"
#include "base/base.h"
#include "file/file.h"
#include "text/document.h"

struct App;
struct Job;

// Recovery files of unsaved documents (file/file.h): while a document is unsaved
// (app_document_is_unsaved), the state directory holds its text, so that a kill, a crash or a
// power loss costs the user little; the next start offers what it finds (app/session.h).
//
// When one is written. A document that became unsaved or was edited since its recovery file was
// written gets a new one, under the same name, when it was left unchanged for
// DOCUMENT_RECOVERY_IDLE_NANOSECONDS, and at the latest DOCUMENT_RECOVERY_LATEST_NANOSECONDS
// after the first edit that no recovery file holds, also while the user keeps typing; but never
// sooner after the start of its last write than its size divided by
// DOCUMENT_RECOVERY_BYTES_PER_SECOND, so that a large document costs at most that many bytes per
// second, whether it is edited without a pause or goes back to its saved state between the
// edits. For the user: at most 4 seconds of typing are lost, 8 seconds in a document of 64 MB,
// and the time the write itself takes on top (two forced writes to storage, and the bytes).
// Documents are written one after the other, the one that is due longest first: with several
// that are edited at the same time, a document waits for the writes of the others on top
// (8 seconds for each of 64 MB at the bound above; a few milliseconds for each small one). After
// a write that failed the next one, of any document, waits DOCUMENT_RECOVERY_RETRY_NANOSECONDS.
// In a headless run no timer is armed for any of these times: the frame that runs after one has
// passed starts the write.
//
// How. One job of SessionJobKind::DocumentRecovery at a time for the whole application, a
// background job that takes no worker from a save or a load: it removes the recovery files that
// are no longer wanted, then writes one document from a DocumentSnapshot. The main loop thread
// gives it the snapshot (document_snapshot_create: O(pieces), 4 ms at DOCUMENT_PIECE_LIMIT, 40
// microseconds at 10,000 pieces) and the path, and looks at every document once per frame,
// O(APP_DOCUMENT_LIMIT); everything that touches the file system or grows with the size of the
// document is the job's. The owner (FileRecoveryOwner) is opened by the first job of the start
// (app/session.h), or by the first job here when that one could not, and is the one descriptor
// all of this holds.
//
// When one goes. As soon as its document is no longer unsaved, in whatever way: saved, reloaded,
// undone back to the saved state, closed with "Discard". The frame that sees it takes the names
// of the file away (file_document_recovery_remove_name: four system calls on the main loop
// thread, whatever the size), so that a kill right after it finds no recovery file of text the
// user saved or discarded; the next job forces that to stable storage. A job that is writing the
// file at that moment is asked to stop first, so that it puts nothing in place afterwards. What
// stays open: a save puts the file in place on a worker thread, and the frame that takes its
// result is the one that sees the document saved. A kill between the two (the forced write of
// the directory that ends the save, and one frame) leaves the recovery file, with the text as it
// was when that file was written, before the save. The next start drops it without a question
// when it holds the bytes of the file (file_document_recovery_list), and otherwise offers it;
// "Restore" then puts it beside the file, which is no longer the one the recovery file
// expected, and never over the saved text. When the application ends in order (the quit the
// user went through, the end of a headless run, which drops unsaved documents as it always did)
// every recovery file of this editor's documents is removed on the main loop thread, one system
// call per file and one forced write of the directory, after the job that runs was asked to
// stop and has ended (for which the end waits at most SESSION_END_WAIT_NANOSECONDS). Only an
// editor that dies leaves any behind, and a recovery file whose removal failed, which the
// status line said.
//
// Limits, each said once per document in the status line, as a warning that the document has no
// recovery file, why, and that a crash loses its unsaved text, in that order, because a narrow
// status line cuts a message at its end:
//   - A document larger than DOCUMENT_RECOVERY_SIZE_LIMIT gets no recovery file. Those are the
//     documents whose files are loaded through a private copy, and the ones that grew that large.
//   - All recovery files of this editor together hold at most DOCUMENT_RECOVERY_TOTAL_SIZE_LIMIT;
//     a document that would bring them above it gets none.
// A recovery file that such a document got while it was smaller stays, with the text it had then.
// A write that fails (no space, no descriptor, a state directory that cannot be written or does
// not support locks) is a warning in the status line as well, once per document for as long as
// the reason stays the same; a document whose write waits because the write of another one
// failed is told that reason. Each of these warnings is said when the unsaved document was left
// unchanged for DOCUMENT_RECOVERY_IDLE_NANOSECONDS, the moment its recovery file would have been
// there: the next key takes a warning away (app/status_line.h), so one that came with the first
// key of a word would be gone before it was read. While the status line keeps an error, which a
// warning does not replace, the warning waits for the frame after the error went; one that gave
// way to an error before the user did anything is said again then. A recovery
// file that could not be removed is a warning once for as long as the reason stays the same, and
// is not tried again in this run: the next start lists it. None of these is ever a question or
// a reason to refuse an edit or a save.

constexpr uint64_t DOCUMENT_RECOVERY_IDLE_NANOSECONDS = 1000000000;
constexpr uint64_t DOCUMENT_RECOVERY_LATEST_NANOSECONDS = 4000000000;
constexpr uint64_t DOCUMENT_RECOVERY_BYTES_PER_SECOND = 8ull << 20;
constexpr uint64_t DOCUMENT_RECOVERY_RETRY_NANOSECONDS = 10000000000;
constexpr uint64_t DOCUMENT_RECOVERY_SIZE_LIMIT = FILE_DOCUMENT_RECOVERY_SIZE_LIMIT;
constexpr uint64_t DOCUMENT_RECOVERY_TOTAL_SIZE_LIMIT = 1ull << 30;
// Recovery files that wait to be removed: one per document, and those of an earlier editor that
// the user discarded at this start (app/session.h).
constexpr uint32_t DOCUMENT_RECOVERY_REMOVAL_LIMIT = APP_DOCUMENT_LIMIT + 64;

// A warning about a document that waits for the document to be left unchanged.
enum struct DocumentRecoveryNotice : uint8_t {
    None,
    TooLarge,
    TotalTooLarge,
    NotWritten,
};

// What is known about the recovery file of the document at the same index of App.documents.
struct DocumentRecoveryEntry {
    uint32_t generation;             // AppDocument.generation this is about
    bool is_unsaved;                 // the document was unsaved when the update looked last
    bool is_limit_reported;
    FileResult reported_write_result; // the failure the user was told last; Ok after a write that succeeded
    DocumentRecoveryNotice owed_notice;
    FileResult owed_write_result; // NotWritten: why
    // The notice that was said last and its StatusLine.message_sequence, until the user has had it:
    // None once its message was dismissed or gave way to a heavier one, which makes it owed again.
    DocumentRecoveryNotice reported_notice;
    uint32_t reported_message_sequence;
    // The id of the recovery file that exists or is being written; 0 when the document has none.
    uint64_t recovery_id;
    uint64_t held_state_id;          // the state of the document that the recovery file holds; 0 when none does yet
    uint64_t held_size;
    uint64_t noted_state_id;         // the state of the document when the update looked last
    uint64_t changed_nanoseconds;    // when the update saw that state first
    // The update has seen a state that no recovery file holds, at unheld_nanoseconds first.
    bool has_unheld_state;
    uint64_t unheld_nanoseconds;
    bool has_written;                // a write has started, at write_start_nanoseconds last
    uint64_t write_start_nanoseconds;
};

struct DocumentRecovery {
    FileRecoveryOwner owner;
    bool is_created;
    bool is_abandoned;                   // document_recovery_abandon was called
    // The job of the start (app/session.h) has not been taken yet. While this editor has no owner
    // that job may open one, so no job of this part starts before; with an owner, the jobs of
    // this part do not wait for the start, however long it reads.
    bool is_waiting_for_start;
    DocumentRecoveryEntry entries[APP_DOCUMENT_LIMIT];
    bool is_job_running;
    uint32_t job_index;
    bool is_writing;                     // the job that runs writes the document below
    uint32_t writing_document_index;
    uint64_t writing_recovery_id;
    uint64_t writing_state_id;
    uint64_t writing_size;
    uint64_t removed_ids[DOCUMENT_RECOVERY_REMOVAL_LIMIT];   // the next job removes them
    uint32_t removed_id_count;
    uint64_t total_size;                 // of the recovery files of this editor's documents
    uint64_t total_size_limit;           // DOCUMENT_RECOVERY_TOTAL_SIZE_LIMIT, unless a test lowered it
    FileResult last_remove_result;       // so that a failure that repeats is reported once
    uint64_t retry_nanoseconds;          // no write starts before, after one that failed
    FileResult failed_write_result; // how that one failed
};

struct DocumentRecoveryJobParameters {
    FileRecoveryOwner owner;             // id 0: the job opens one first
    uint64_t *removed_ids;               // in the job's arena, as everything below
    uint32_t removed_id_count;
    bool has_write;
    uint64_t recovery_id;
    String path;
    FileIdentity expected_identity;
    DocumentSnapshot snapshot;
};

struct DocumentRecoveryJobResult {
    FileRecoveryOwner owner;             // as it is when the job ends
    FileResult owner_result;
    FileResult remove_result;
    FileResult write_result;
};

// The session calls these: document_recovery_create and document_recovery_destroy from
// session_create and session_destroy, the update once per frame from session_update, the other
// two for a job of SessionJobKind::DocumentRecovery.
void document_recovery_create(App *app);
void document_recovery_destroy(App *app);
// For session_abandon: gives up the owner as a process that dies does; from now on this part
// writes and removes nothing, and its end only frees its memory.
void document_recovery_abandon(App *app);
void document_recovery_update(App *app);
void document_recovery_execute_job(Job *job);
void document_recovery_handle_job(App *app, uint32_t job_index);
// The owner was opened elsewhere (the job of the start): this part takes it. An owner it has
// already is kept, and the new one is closed.
void document_recovery_take_owner(App *app, FileRecoveryOwner *owner);
// The document, which is loaded and unsaved, has the text of the recovery file `id` of this
// editor's owner, of `size` bytes, which the start listed (file_document_recovery_list): from now
// on that file is the recovery file of the document, replaced by its next write and removed when
// the document is no longer unsaved. So the text is in a recovery file at every moment between
// the kill that left it and the save or discard of the document it was restored to. With
// `is_record_current` false the record of the file names another path than the document has
// (the text was restored beside its file): the file is then written again, as after an edit, so
// that a later start offers the text for the document it is in now.
void document_recovery_adopt(App *app, uint32_t document_index, uint64_t id, uint64_t size, bool is_record_current);
// The recovery file `id` of this editor's owner is not wanted any more: its names go at once
// (file_document_recovery_remove_name) and the next job makes that last. False when
// DOCUMENT_RECOVERY_REMOVAL_LIMIT wait already; nothing has happened then.
bool document_recovery_remove(App *app, uint64_t id);
