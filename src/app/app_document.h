#pragma once

#include "app/indentation.h"
#include "base/base.h"
#include "base/memory.h"
#include "base/string.h"
#include "file/file.h"
#include "platform/platform.h"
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
//   a reload              replaces the Document and the FileContent by new ones made from the file
//                         as it is now (see "Changes on disk" below); `generation` tells.
//   closing               Cancellation is requested for the jobs that read the entry; when the
//                         last of them was taken (job_count is 0) the Document and the FileContent
//                         are destroyed and the entry is free again. A save is not cancelled.
//
// Jobs of other parts. A part that gives a job a DocumentSnapshot of an entry, or anything else
// that lives as long as its Document, calls app_document_begin_job before it starts the job and
// app_document_end_job when it handles it: the Document is neither destroyed nor replaced before.

constexpr uint32_t APP_DOCUMENT_LIMIT = 256;
// Documents that wait for a free job to destroy them (App.waiting_disposals).
constexpr uint32_t APP_WAITING_DISPOSAL_LIMIT = 16;
constexpr uint32_t APP_PATH_SIZE_LIMIT = 4096;
constexpr uint32_t APP_UNTITLED_NAME_SIZE_LIMIT = 16;
// The bytes of a document that language and indentation are detected from.
constexpr uint64_t APP_DOCUMENT_SAMPLE_SIZE = 64 * 1024;

// What a document asks the user: the topic of a question of QuestionOwner::Core (app/question.h)
// about the document App.asked_document_index.
enum struct DocumentQuestion : uint8_t {
    None,
    ChangedOnDisk,       // a save found another file than it expected: overwrite, reload, cancel
    // A save found a file the process may not write to: replace, cancel. Of a file it may not read
    // either, the question says that it would lose its extended attributes and its access control
    // list (file/file.h, file_save), and a file it may read keeps both. The one loss that no
    // question tells of, asked or not: extended attributes that an entry of the list keeps from
    // being read apart from the content (readextattr) are not kept, which the message of the save
    // says afterwards as a warning (tests/test_app_question_read_only.cpp).
    ReadOnlyFile,
    InPlaceRewrite,      // a save can only rewrite the file in place: rewrite in place, cancel
    RewriteIncomplete,   // a notice with one button that names the recovery file
    CloseUnsaved,        // the document is about to lose its last tab: save, discard, cancel (app/closing.h)
};

struct AppDocument {
    bool is_used;
    bool is_loaded;
    bool is_closing;
    // The file is kept byte for byte although it starts with a UTF-16 or UTF-32 byte order mark
    // (FileText.is_unconverted): editing commands are refused.
    bool is_read_only;
    // The entry stands for a file that is removed from disk and that project_git shows as it is at
    // a base (app_document_open_removed): empty, read-only, never saved.
    bool is_removed_file;
    // Resolved. Empty for a document that has no file yet (app_document_create_untitled): it is
    // loaded from the start, is called `untitled_name`, and its first save asks for a path.
    uint8_t path[APP_PATH_SIZE_LIMIT];
    uint32_t path_size;
    uint8_t untitled_name[APP_UNTITLED_NAME_SIZE_LIMIT];   // "untitled", "untitled 2", …
    uint32_t untitled_name_size;
    uint32_t untitled_number;                              // the smallest that no other document without a file has
    // The path a save as writes to, from the moment the user chose it until that save has ended;
    // it becomes `path` when the save succeeds. No other document is opened for it meanwhile.
    uint8_t save_path[APP_PATH_SIZE_LIMIT];
    uint32_t save_path_size;

    Document document;
    FileContent content;                 // what `document` was created from
    // Incremented whenever `document` becomes another Document: a reload, and the entry being
    // taken for another document after it was closed. Whoever derives
    // something from the document (a diff, a list of matches) remembers the generation it was
    // derived from and starts over when it has moved on; change sequences go on across a reload
    // (text/document.h), but offsets and lines of the old document mean nothing in the new one.
    uint32_t generation;
    // What the next save expects on disk and writes with.
    FileIdentity identity;
    FileEncoding encoding;
    bool has_byte_order_mark;
    LineTerminator line_terminator;
    bool is_valid_utf8;
    // The state_id of the content that is on disk; the document is unsaved while it has another.
    // 0, which no state has, after an in-place rewrite that did not finish: the file is damaged.
    uint64_t saved_state_id;
    // The file was removed from disk: the document is unsaved whatever its state_id.
    bool is_file_missing;
    // The file may have changed: the next check job looks at it (app_documents_update_reload).
    bool should_check_file;
    // What a check found on disk in place of `identity` while the document had unsaved changes,
    // so that the status line says so once per change and not once per check.
    FileIdentity noticed_identity;
    // What was on disk in place of `identity` when a reload that nobody asked for failed: the
    // file is not read again, and the failure not reported again, until it is something else or
    // has other permissions.
    FileIdentity unreadable_identity;
    // StatusLine.message_sequence of the message that said a reload failed, 0 when there is none:
    // the reload that succeeds takes that message back when it is still shown.
    uint32_t reload_failure_message_sequence;
    // An edit was refused because the document is at DOCUMENT_PIECE_LIMIT or its added store is
    // nearly full: the next save that leaves nothing unsaved is followed by a reload, which gives
    // the document a new piece list and an empty added store.
    bool should_reload_after_save;
    // The load job that runs is a reload, and it replaces the document even when it is unsaved.
    bool is_reload_forced;
    // The document was saved while its reload was reading the file or waiting: what was read is
    // older than the file, so it is dropped and the file is looked at again.
    bool is_reload_outdated;
    // A reload has finished and waits for the jobs that read the old document (job_count).
    bool has_reloaded_document;
    Document reloaded_document;
    FileContent reloaded_content;
    IndentationStyle reloaded_indentation;

    Language language;
    SyntaxStates syntax_states;
    // The document changes up to here are reflected in syntax_states.
    uint64_t syntax_change_sequence;
    // The status line has said that syntax_states is_truncated; it says so again only after a
    // pass has reached the last line in between, or for a document that was loaded again.
    bool is_syntax_limit_reported;
    // The indentation of this document: what was detected in it when the settings ask for that
    // and it has indented lines, and otherwise the settings (app_documents_apply_settings). A Go
    // document without indented lines is indented with tab characters, as gofmt writes it, when
    // the settings ask for detection.
    uint32_t indent_width;
    bool should_indent_with_spaces;
    IndentationStyle detected_indentation;

    // What the user allowed the save that is running or being asked about. Cleared when that save
    // succeeds, fails for good or is cancelled, and by every save the user asks for anew.
    bool should_overwrite_changed_file;
    bool should_replace_read_only_file;
    bool should_rewrite_in_place;
    // What a save of this document needs to know from the user; asked as soon as no other
    // question is open.
    DocumentQuestion pending_question;
    // With ReadOnlyFile: DocumentSaveResult.is_file_unreadable of the save that asks.
    bool is_pending_file_unreadable;
    // The user chose "discard" for this document in the closing that runs (app/closing.h).
    bool is_discard_allowed;

    uint32_t tab_count;
    // Jobs that read this entry (its path, a snapshot of its document) and were not taken yet.
    uint32_t job_count;
    uint32_t load_job_index;             // INVALID_INDEX when no load is running
    uint32_t save_job_index;             // INVALID_INDEX when no save is running
};

String app_document_path(const App *app, uint32_t document_index);
// What tabs, the window title and messages call the document: the name of its file, or its
// untitled name.
String app_document_name(const App *app, uint32_t document_index);
// A new, empty document without a file, loaded at once, with the line terminator "\n" and the
// indentation of the settings. INVALID_INDEX with a message when APP_DOCUMENT_LIMIT documents are
// open. The caller gives it a tab (tab_open_document) or closes it again.
uint32_t app_document_create_untitled(App *app);
// A new document without a file for text that no file holds (session.h, "Recovery files"): it
// takes `document` and `content`, which the caller made as a load job makes them, and is unsaved
// until it is saved somewhere. INVALID_INDEX with a message as app_document_create_untitled; the
// two stay the caller's then.
uint32_t app_document_create_unsaved(App *app, Document *document, FileContent *content, IndentationStyle indentation);
// Destroys a Document and its FileContent that nobody uses any more, and leaves both zero-filled.
// A job does it, because unmapping costs time in proportion to the size (about 10 ms for a file
// of 1 GB). While no job is free the two wait in App.waiting_disposals, and
// app_documents_update_reload gives them the first job that is. Only when
// APP_WAITING_DISPOSAL_LIMIT wait already, and while the application ends, are they destroyed here,
// on the main loop thread.
void app_document_dispose(App *app, Document *document, FileContent *content);
// The entry that holds `resolved_path`, or INVALID_INDEX. O(APP_DOCUMENT_LIMIT).
uint32_t app_document_find(const App *app, String resolved_path);
// The entry of `resolved_path`, which is created and starts loading when there is none.
// INVALID_INDEX, with a message in the status line, when the path is longer than
// APP_PATH_SIZE_LIMIT, the table is full or no job is free.
uint32_t app_document_open(App *app, String resolved_path);
// The entry of `resolved_path` for a file that is not on disk: when there is none, an empty,
// read-only document with that path, loaded at once (is_removed_file), for project_git, which
// shows the lines the file has at the base as ghost rows. It is never saved. When a file appears
// at the path, the document is loaded from it like any other whose file changed on disk, and is
// an ordinary document from then on. INVALID_INDEX with a message as app_document_open.
uint32_t app_document_open_removed(App *app, String resolved_path);
void app_document_retain(App *app, uint32_t document_index);
void app_document_release(App *app, uint32_t document_index);
bool app_document_is_unsaved(const App *app, uint32_t document_index);
// The settings were read: every document takes its indentation from them again.
// O(APP_DOCUMENT_LIMIT).
void app_documents_apply_settings(App *app);
// What view commands need to know about the document; the strings are literals.
ViewOptions app_document_view_options(const App *app, uint32_t document_index);

// Saving. The user asks for a save of a loaded document: a snapshot of the document as it is now
// is written by a job while the document stays editable. Returns false with a message when the
// document is still being saved, when the snapshot does not fit or when no job is free.
//
// Every FileResult ends in a message. The three the user can decide about are asked first
// (DocumentQuestion): ChangedOnDisk, unless the file is merely gone, which is written again
// without a question; AccessDenied for a file that exists and is read-only; NeedsInPlaceRewrite.
// An answer that allows the save starts it again with that allowance added to the ones given
// before, so that a file that is both changed and read-only is asked about twice and then saved.
// "Reload" reloads the document from the file (app_document_reload); "cancel" leaves document and
// file as they are. After InPlaceRewriteIncomplete the status line and a popup name the recovery
// file, and the document stays unsaved.
//
// A document without a file is saved through app_document_save_as.
bool app_document_save(App *app, uint32_t document_index);
// Asks for a path with the save panel (app_choose_save_path, so this blocks until the user
// answers) and saves the document there. The panel has asked already whether an existing file may
// be replaced, so ChangedOnDisk is not asked again; the other questions are. The document takes
// the path, and the language that goes with it, once the save has succeeded; until then, and when
// it fails, the document stays what it was. Returns false when the user cancels, and with a
// message when the path is the file of another open document or the save cannot start.
bool app_document_save_as(App *app, uint32_t document_index);
// Once per frame: takes the answer to a question of the core and asks the next one that waits.
// O(APP_DOCUMENT_LIMIT).
void app_documents_update_questions(App *app);

// Replaces the document with the file as it is on disk now, whatever is unsaved in it. False with
// a message when the reload cannot start: the document is being saved, or no job is free.
bool app_document_reload(App *app, uint32_t document_index);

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
//
// What the user sees of a pass: the rows in front of the line it has reached have their colors;
// the rows behind keep the colors of the start states recorded before, until it reaches them. A
// pass lexes 120 to 190 MB a second, so after a change that opens or closes a comment the last
// rows of a document of 500 MB are right 3 to 4 seconds later, those of 3 GB after 25. A pass that ends at
// SYNTAX_RUN_LIMIT (SyntaxStates.is_truncated) leaves the rows behind that line as they are: the
// status line says up to which line the colors are right, once, for the document of the active tab.
bool app_documents_update_syntax(App *app, uint64_t budget_nanoseconds);

// Changes on disk. The identity of a document's file is looked at by a job (one job for all
// documents that are due: a system call each) when the window gets the focus, when a watch
// reports the directory of the file (app_documents_handle_directory_change), and by every save.
//   - The file is another one and the document has no unsaved changes: it is reloaded quietly. A
//     load job reads the file while the old document stays in use; then the document is replaced,
//     and every view of it keeps its place by line (its scroll position and its selections, of
//     which only the main one is kept when there are more than APP_RELOAD_SELECTION_LIMIT).
//     The undo history ends there.
//   - The file is another one and the document has unsaved changes: the status line says so,
//     once, and the next save asks (DocumentQuestion::ChangedOnDisk).
//   - A save of a document that had no room left for edits (should_reload_after_save) is followed
//     by a reload as well, and the status line says that the undo history ended.
//   - The file is gone: the status line says so and the document counts as unsaved until it is
//     saved, which writes the file again without a question, or the file is back.
//   - What is there cannot be read (a directory, a file without permission): the status line says
//     so once for what was found, and the document stays what it is until something else is found.
// A document that is being saved or loaded, or that a question is open or waits about, is looked
// at when that has ended: what the user is asked about stays what it is until the answer. A document
// whose file lies in the directory of no project (after a save as) has no watch: it is looked at
// when the window gets the focus and by its saves only.
constexpr uint32_t APP_RELOAD_SELECTION_LIMIT = 64;

// Every document is due for a check.
void app_documents_check_files(App *app);
// A DirectoryChange event: the documents of that directory are due for a check. O(APP_DOCUMENT_LIMIT).
void app_documents_handle_directory_change(App *app, const PlatformEvent *event);
// Once per frame: starts the check job when documents are due and none runs, and replaces the
// documents whose reload has finished. O(APP_DOCUMENT_LIMIT); starting the check job copies the
// paths of the documents that are due, at most APP_DOCUMENT_LIMIT * APP_PATH_SIZE_LIMIT bytes;
// each document that is replaced costs, for each of its views (one per project at most), four line
// lookups per selection kept. The old Document is destroyed by a job. Documents that wait to be
// destroyed are given the jobs that have become free.
void app_documents_update_reload(App *app);
// False while the document is about to be replaced or closed: the part asks again in a later frame.
bool app_document_begin_job(App *app, uint32_t document_index);
void app_document_end_job(App *app, uint32_t document_index);

// The handler of the core's job kinds (app/job.h).
void app_document_handle_job(App *app, uint32_t job_index);
// Destroys every entry and every document that waits to be destroyed; the jobs were taken already.
void app_documents_destroy(App *app);

// Appends the words for a FileResult that is not Ok: "permission denied", "no space left".
void file_result_append_message(StringBuilder *message, FileResult result);
