#pragma once

#include "base/base.h"
#include "base/memory.h"
#include "base/string.h"
#include "file/file.h"
#include "syntax/syntax.h"
#include "text/document.h"
#include "view/view.h"

struct App;

// The document table: one entry per file that is open, however many tabs of however many projects
// show it. Paths are compared after file_path_resolve. An entry is referred to by its index in
// App.documents, which stays the same for as long as the entry is used.
//
// Life of an entry:
//   app_document_open     finds the entry of a path or takes a free one and starts its load job.
//                         Tabs can show it at once; until the job is taken it is not is_loaded
//                         and has no Document: nothing may read `document` or `content`.
//   the load job is taken Ok: the entry owns the FileContent and the Document made from it.
//                         Anything else: the message says why and the tabs of the entry are closed.
//   app_document_retain / app_document_release
//                         count the tabs. The entry is closed with its last tab.
//   closing               Cancellation is requested for the jobs that read the entry; when the
//                         last of them was taken (job_count is 0) the Document and the FileContent
//                         are destroyed and the entry is free again. A save is not cancelled.

constexpr uint32_t APP_DOCUMENT_LIMIT = 256;
constexpr uint32_t APP_PATH_SIZE_LIMIT = 4096;
// The bytes of a document that language and indentation are detected from.
constexpr uint64_t APP_DOCUMENT_SAMPLE_SIZE = 64 * 1024;

struct AppDocument {
    bool is_used;
    bool is_loaded;
    bool is_closing;
    // The file is kept byte for byte although it starts with a UTF-16 or UTF-32 byte order mark
    // (FileText.is_unconverted): editing commands are refused.
    bool is_read_only;
    uint8_t path[APP_PATH_SIZE_LIMIT];   // resolved
    uint32_t path_size;

    Document document;
    FileContent content;                 // what `document` was created from
    // What the next save expects on disk and writes with.
    FileIdentity identity;
    FileEncoding encoding;
    bool has_byte_order_mark;
    LineTerminator line_terminator;
    bool is_valid_utf8;
    // The state_id of the content that is on disk; the document is unsaved while it has another.
    uint64_t saved_state_id;

    Language language;
    SyntaxStates syntax_states;
    // The document changes up to here are reflected in syntax_states.
    uint64_t syntax_change_sequence;
    // The indentation of this document: the settings, or what was detected in it.
    uint32_t indent_width;
    bool should_indent_with_spaces;

    uint32_t tab_count;
    // Jobs that read this entry (its path, a snapshot of its document) and were not taken yet.
    uint32_t job_count;
    uint32_t load_job_index;             // INVALID_INDEX when no load is running
    uint32_t save_job_index;             // INVALID_INDEX when no save is running
};

String app_document_path(const App *app, uint32_t document_index);
// The entry that holds `resolved_path`, or INVALID_INDEX. O(APP_DOCUMENT_LIMIT).
uint32_t app_document_find(const App *app, String resolved_path);
// The entry of `resolved_path`, which is created and starts loading when there is none.
// INVALID_INDEX, with a message in the status line, when the path is longer than
// APP_PATH_SIZE_LIMIT, the table is full or no job is free.
uint32_t app_document_open(App *app, String resolved_path);
void app_document_retain(App *app, uint32_t document_index);
void app_document_release(App *app, uint32_t document_index);
bool app_document_is_unsaved(const App *app, uint32_t document_index);
// What view commands need to know about the document; the strings are literals.
ViewOptions app_document_view_options(const App *app, uint32_t document_index);

// Starts the save job of a loaded document that has a file: a snapshot of the document as it is
// now is written while the document stays editable. Returns false with a message when the
// document is still being saved, when the snapshot does not fit or when no job is free.
bool app_document_save(App *app, uint32_t document_index);

// Follows the changes of every loaded document in its syntax states and advances the unfinished
// passes, the document of the active tab first, until `budget_nanoseconds` are used (in a headless
// run, whose frames must not depend on time: until 1 MB or 16,384 lines were lexed). Returns true
// when the pass of the active tab's document is unfinished, which asks for another frame; the
// other documents advance in the frames that come anyway. PlainText has no states and no pass.
//
// Worst case of a call: the budget, plus the line that uses it up, of at most
// SYNTAX_LINE_SIZE_LIMIT bytes (0.5 ms); plus, per document that changed, the changes it follows,
// at most DOCUMENT_EDITS_PER_CALL_LIMIT (about 3 ms): when the change log does not reach back, or
// holds more changes than that or than the document has lines, the states are reset and lexed
// again within the budget of the frames that follow. O(APP_DOCUMENT_LIMIT) otherwise.
bool app_documents_update_syntax(App *app, uint64_t budget_nanoseconds);

// SECOND HALF: notices that the file of a document changed on disk and reloads the document, or
// asks when it is unsaved. Called once per frame from the update; does nothing yet, so a file that
// changed is only noticed by the save that finds it changed (FileResult::ChangedOnDisk).
void app_documents_update_reload(App *app);

// The handler of the core's job kinds (app/job.h).
void app_document_handle_job(App *app, uint32_t job_index);
// Destroys every entry; the jobs were taken already.
void app_documents_destroy(App *app);

// Appends the words for a FileResult that is not Ok: "permission denied", "no space left".
void file_result_append_message(StringBuilder *message, FileResult result);
