#pragma once

#include "app/document_recovery.h"
#include "app/job_kind.h"
#include "base/base.h"
#include "base/memory.h"
#include "base/string.h"
#include "file/file.h"
#include "platform/platform.h"

struct App;
struct Job;

// The session: what the next start restores. And what a start does besides: it offers the
// in-place rewrites that did not finish (file_recovery_list) and removes the private copies an
// earlier run left behind (file_private_copy_remove_leftovers).
//
// What is kept: the projects in the order of their buttons and which one is active; per project
// its tabs in order, which one is active, and what project_git and side_panel keep for it as text
// (see "Texts of other parts" below); per tab the file, the selections and the scroll position of
// its view; the width of the side panel and whether it is shown; the font size the font size
// commands chose; and the soft wrap the user toggled, for as long as it differs from the settings.
// A document without a file has no tab in the session, and unsaved text is never part of it: a
// tab is kept as its file.
//
// The session file is "session" in the user's state directory (user_directory_path), replaced as
// a whole by file_write_all and given mode 0600 after every write, because it names the user's
// files. It is written SESSION_WRITE_DELAY_NANOSECONDS after the last
// session_request_write and once more when the application ends; never when its text would be
// what the file holds already, so an idle editor writes nothing. While a session is still being
// restored, the tabs of it that wait to be opened are part of what is written, at the places they
// are opened at: a write then, the one at the end included, loses none of them. For a write
// the main loop thread copies what is kept and what the file holds into the arena of a job
// (paths, texts and the positions of SessionTabState: no document is read), and the job makes
// the text, compares it and writes it. A write that fails is an error in the status line,
// once for as long as the reason stays the same; the editor goes on, and the next change tries
// again. The positions of a tab are those its view had when the tab was the active one last:
// a view that follows edits made through another tab of its document is written where it was.
// Two editors with the same user directories each write their own whole session; the file is
// that of the one that wrote last. In a headless run no timer is armed for the delay, so the
// session is written by the first frame that runs after the delay has passed, and at the end.
//
// The format is the key = value text of app/key_value.h, in blocks. A block is a run of lines that
// ends with a `check` line; a block whose check does not hold is left out with everything that
// depends on it, and what the other blocks say is used.
//
//     version = 1                      the first line of the file; a file with another version, or
//     font_size = 41700000             without this line, is not used at all
//     soft_wrap = true
//     side_panel_visible = true
//     side_panel_cells = 30
//     check = 0F1E2D3C4B5A6978
//     project = /Users/me/cx           a block per project, in the order of the buttons
//     active = true                    on the active project only
//     project_git = base main
//     side_panel = files
//     check = ...
//     tab = /Users/me/cx/src/a.cpp     a block per tab of the project above, in the order of the tabs
//     active = true                    on the active tab of the project only
//     preview = true                   on the preview tab of the project only (app/project.h)
//     used = 12                        larger for the tab that was shown more recently
//     scroll = 120 0 3F000000 0        line, byte in the line, part of the top row scrolled out, first cell
//     selection = 130 4 131 0          anchor line, byte in the line, caret line, byte in the line;
//     selection = 140 0 140 0          ascending, one line per selection
//     main_selection = 1               index of the main selection; left out when it is 0
//     check = ...
//     end = 1 1                        the last block: how many project blocks and how many tab
//     check = ...                      blocks the file has
//
// Lines are 0-based, bytes count from the start of the line. The two fractions of `scroll` and
// `font_size` are the bit patterns of 32-bit floats in hexadecimal, so that they read back
// exactly. A path or a text of another part may hold any byte: '%', every byte below 0x20, 0x7F,
// and a space at the start or the end are written as '%' and two hexadecimal digits, everything
// else as it is; reading turns every such triple back and refuses a '%' that is not followed by
// two hexadecimal digits, and a path that is empty, holds a zero byte or does not start with '/'
// (every path that is written is a resolved one, and no start depends on the working directory).
// `check` is the FNV-1a hash (64 bits, 16 hexadecimal digits) of the lines of its block as the
// reader sees them: key, '=', value, '\n' for each. The hash of a tab block starts from the check
// of its project, so that a tab is never restored into another project than its own. A file
// without its `end` block is cut off, which counts as one block that cannot be used; and when
// fewer project and tab blocks can be used than the `end` block says, the ones that are missing
// count as well.
//
// Limits. A view with more than SESSION_SELECTION_LIMIT selections keeps its main one. A session
// whose text would be larger than SESSION_FILE_SIZE_LIMIT leaves out tabs, least recently shown
// first, until it fits, and says so in the status line. A path cannot be too long for the file
// (APP_PATH_SIZE_LIMIT is what a tab can have). A file that is larger than the limit is not read.
//
// Restoring happens in session_create, on the main loop thread and before the first frame, when
// Settings.should_restore_session is set: one file of at most SESSION_FILE_SIZE_LIMIT is read and
// parsed, and every project and tab is opened as a command of the user would open it
// (file_path_resolve, file_identity_read, project_add, tab_open: a few system calls each, whatever
// the size of the file), so documents load in jobs. The paths of the command line are opened
// after it, on top. Projects whose directory and tabs whose file no longer exist are left out.
// What a restore has to say it says in one message, "restored without: …", which counts them, the
// blocks that could not be read, the tabs that a limit of the application refused, the files of
// its tabs that could not be loaded (session_take_load_failure) and the projects that have no
// diff because their repository or their base cannot be read. Of the files that are gone and of
// those that could not be loaded it names the first that was found, by its name without the
// directory: "2 files gone (notes.txt and 1 more)". What project_add and tab_open said
// about each of those is taken back, and the message is written when the tabs are opened and no
// job runs any more: behind what the jobs of the restored projects said meanwhile, each about its
// own project, so that the one message is what the status line shows when the restore is over,
// whichever project is shown. Only an error that is shown then stays (status_line.h), and the
// message waits behind it: it is written in the first frame that finds no error shown, which is
// the one of the next thing the user does. A file that cannot be
// read, is larger than the limit, is from another version or has no version is not used, with a
// message, and stays as it is until the session is written again. That write first
// renames what was not used, or not as a whole because blocks of it could not be read, to
// "session.unused" beside it, in place of an older one: one start of this version does not
// destroy the session of another, and what was damaged can still be looked at. What is renamed is
// the name: a pipe, a directory or a symbolic link, not what a link leads to.
//
// Before the first frame the projects are added, SESSION_PROJECT_LIMIT at most (4 ms each where
// it was measured), and tabs are opened for SESSION_RESTORE_START_NANOSECONDS and while
// SESSION_JOB_RESERVE_COUNT jobs are free; the remaining tabs wait: session_update opens them in
// later frames, in each at most SESSION_RESTORE_TABS_PER_FRAME and for
// SESSION_RESTORE_FRAME_NANOSECONDS, behind whatever was opened meanwhile and without taking the
// active tab away. The tabs are opened in the order in which the user looks at them: the active
// tab of the active project (the one the file calls active or, when that is not restored, the
// last one), the other tabs of that project, then the tabs of the other projects, each group in
// the order of the file. A tab that the file has in front of the active tab of the
// active project is placed directly in front of that tab, so that the project gets its tabs in
// the order of the file; once the user closed that tab, such a tab comes behind the others. A
// time limit is looked at between two tabs and lets the first one through; a
// headless run has none, so that it does the same on every machine. Selections and scroll
// position are applied when the document of a tab has loaded, clamped to the lines and bytes the
// file has now and moved to where a caret can be; a tab whose file cannot be loaded is closed by
// the core as any other. `used` may be any number: when one is too large to count on from, the
// tabs are numbered anew in the order it gives them.
//
// At a start, restoring or not, one job lists the unfinished rewrites and removes the private
// copies that an earlier run left behind; a failure of either is a message in the status line.
// The content file of a rewrite whose path file is missing is never removed: it is set aside
// with the recovery files that cannot be read (below).
// For each unfinished rewrite, at most SESSION_RECOVERY_LIMIT per start, a question
// (QuestionOwner::Session) offers to open the file and its recovery file side by side as two
// tabs, to discard the recovery file (file_recovery_discard, in a job), or to decide later, which
// leaves everything for the next start to ask again. A quit request is "later" for every rewrite
// that has no answer yet: the open question is closed and no further one is asked while the
// application is about to quit, and when the quit is cancelled the asking goes on. Nothing is
// ever written to the user's file.
//
// Before that job a first one opens the owner of this editor's recovery files
// (file_recovery_owner_open, which app/document_recovery.h keeps): a handful of system calls,
// whatever the recovery directory holds, so that a save has its record (file_save) from the
// first frames on and not only when everything below was read. The job of the start then turns
// what killed saves left into recovery files or removes it (file_save_recover_leftovers) and
// lists the recovery files of unsaved documents that editors left which run no more
// (file_document_recovery_list, which makes them this editor's, so that no other start is
// offered them while this one runs). All of that is the job's: it reads at most
// FILE_RECOVERY_DIRECTORY_ENTRY_LIMIT names and FILE_DOCUMENT_RECOVERY_LIST_READ_SIZE_LIMIT
// bytes, whatever the recovery directory holds, and the main loop thread copies at most
// SESSION_DOCUMENT_RECOVERY_LIMIT records: a start is not held up by any of it, and the
// questions come when the job has ended. Nothing is applied unasked: after the questions about
// rewrites, one question per recovery file, at most SESSION_DOCUMENT_RECOVERY_LIMIT per start
// (a message says when there are more: the next start asks about the rest), names the file, the
// size of the text and its age, and offers:
//   - "Restore": a job loads the recovery file. When the file at its path is the one the text
//     was written against (FileIdentity) and its document, opened as app_open_path opens it, has
//     no other unsaved text, the document gets the text as one edit and one undo group: it is
//     unsaved by the ordinary rule, undo goes back to the text of the file, and a save asks
//     whatever "Changes on disk" asks. When the file changed, is gone, is no file any more or
//     cannot be loaded, when the document has other unsaved text by now, and when the text is
//     larger than SESSION_RESTORE_EDIT_SIZE_LIMIT (one edit holds no more: the limit of a
//     paste), the text opens as an unsaved document without a file in a tab of the file's
//     project, and the status line says why. The text of a document without a file is restored
//     as one. The recovery file stays, as the one of that document, until the document is saved
//     or discarded, so that a second kill loses nothing.
//   - "Discard": the recovery file is removed at once and never offered again.
//   - "Later", Escape, and a quit request: everything stays for the next start to ask again.
// A recovery file that does not read back as the text its record describes is never shown as
// text: it is moved to FileDocumentRecoveryList.unused_directory, never removed unasked, and the
// status line says so, with the directory. One restore runs at a time; the next question waits
// for it.
//
// State: Session, one for the application (App.session). Only this part writes it. Of the core's
// state it opens projects and tabs through the functions of app/project.h, sets the selections
// and the scroll position of tabs it restored, and, when it restores, the place of a tab it
// opened in Project.tab_indices, App.is_side_panel_visible, App.side_panel_cell_count and
// App.chosen_font_size, for which the core has no function.
//
// Texts of other parts. project_git and side_panel each keep one text per project in the session,
// which the session neither reads nor changes: any bytes, at most SESSION_PART_TEXT_SIZE_LIMIT.
// <part>_append_session_text appends the text of a project to `text`; a text that is empty or
// does not fit is not kept. <part>_restore_session_text gets the text back, right after the
// project was added (<part>_create has run, no tab exists yet); it is called only when a text was
// kept, and the text is valid during the call. A part calls session_request_write when its text
// changes other than by a key, text, press or scroll of the user.
void project_git_append_session_text(const App *app, uint32_t project_index, StringBuilder *text);
void project_git_restore_session_text(App *app, uint32_t project_index, String text);
void side_panel_append_session_text(const App *app, uint32_t project_index, StringBuilder *text);
void side_panel_restore_session_text(App *app, uint32_t project_index, String text);

constexpr uint32_t SESSION_VERSION = 1;
constexpr uint64_t SESSION_FILE_SIZE_LIMIT = 4ull << 20;
constexpr uint32_t SESSION_PROJECT_LIMIT = 16;
constexpr uint32_t SESSION_TAB_LIMIT = 1024;
constexpr uint32_t SESSION_SELECTION_LIMIT = 16;
constexpr uint64_t SESSION_PATH_SIZE_LIMIT = 4096;
constexpr uint64_t SESSION_PART_TEXT_SIZE_LIMIT = 16 * 1024;
// A wider side panel is read as this many cells.
constexpr uint32_t SESSION_SIDE_PANEL_CELL_LIMIT = 1024;
constexpr uint64_t SESSION_WRITE_DELAY_NANOSECONDS = 1000000000;
constexpr uint32_t SESSION_JOB_RESERVE_COUNT = 64;
// A file name the system allows fits; a longer one is counted and not named.
constexpr uint32_t SESSION_REPORTED_NAME_SIZE_LIMIT = 256;
constexpr uint32_t SESSION_RESTORE_TABS_PER_FRAME = 8;
constexpr uint64_t SESSION_RESTORE_START_NANOSECONDS = 50000000;
constexpr uint64_t SESSION_RESTORE_FRAME_NANOSECONDS = 2000000;
// How long the end of the application waits for a write job that it asked to stop.
constexpr uint64_t SESSION_END_WAIT_NANOSECONDS = 1000000000;
// Unfinished rewrites that one start offers; further ones are offered by the next start.
constexpr uint32_t SESSION_RECOVERY_LIMIT = 16;
// Recovery files of unsaved documents that one start asks about.
constexpr uint32_t SESSION_DOCUMENT_RECOVERY_LIMIT = 16;
// The largest recovered text that a document takes as one edit: what a paste may be
// (EDITING_CLIPBOARD_SIZE_LIMIT), and with the same cost on the main loop thread.
constexpr uint64_t SESSION_RESTORE_EDIT_SIZE_LIMIT = 8ull << 20;

struct SessionSelection {
    uint64_t anchor_line;
    uint64_t anchor_line_offset;   // bytes from the start of the line
    uint64_t caret_line;
    uint64_t caret_line_offset;
};

// The selections and the scroll position of a view, by line.
struct SessionPositions {
    uint64_t top_line;
    uint64_t top_line_offset;
    float top_row_fraction;
    float first_cell;
    uint32_t selection_count;        // 0: no positions are known, and the others are 0
    uint32_t main_selection_index;
    SessionSelection selections[SESSION_SELECTION_LIMIT];
};

struct SessionTab {
    String path;
    bool is_active;
    bool is_preview;
    uint64_t use_sequence;
    SessionPositions positions;
};

struct SessionProject {
    String path;
    bool is_active;
    String project_git_text;
    String side_panel_text;
    uint32_t first_tab;   // in SessionContent.tabs
    uint32_t tab_count;
};

// What a session file holds. The tabs of a project are contiguous and the projects are in order.
struct SessionContent {
    float chosen_font_size;      // 0 when none was chosen
    bool has_soft_wrap;          // the user toggled soft wrap away from the settings
    bool should_wrap_lines;
    bool has_side_panel;         // the two members below are known
    bool is_side_panel_visible;
    uint32_t side_panel_cell_count;
    SessionProject *projects;
    uint32_t project_count;
    SessionTab *tabs;
    uint32_t tab_count;
};

// The text of a session file for `content`, in `arena`. Tabs are left out, the one with the
// smallest use_sequence first, until the text is at most `size_limit` bytes; `left_out_tab_count`
// says how many. False, with the arena as it was, when the arena is full or the text without any
// tab is larger than the limit. O(size of the text), plus O(tabs * log tabs) when tabs are left out.
bool session_content_format(const SessionContent *content, uint64_t size_limit, Arena *arena, String *text,
                            uint32_t *left_out_tab_count);

enum struct SessionParseResult : uint8_t {
    Ok,
    Damaged,        // the first line is not a version
    OtherVersion,
    ArenaFull,
};

// Reads the text of a session file. `content`, its strings included, is in `arena`. Blocks that
// cannot be used (a check that does not hold, a line that means nothing, a tab without its
// project, more projects or tabs than the limits) are counted in `left_out_block_count` and
// skipped, and so are the blocks that are missing by what the `end` block says, or that block
// itself; numbers that are out of range are clamped. After every result but Ok the content is
// empty. O(text.size).
SessionParseResult session_content_parse(String text, Arena *arena, SessionContent *content, uint32_t *left_out_block_count);

enum struct SessionJobKind : uint8_t {
    Write = JOB_KIND_SESSION_FIRST,   // session_content_format and file_write_all of the session file
    Owner,                            // file_recovery_owner_open: the first job of a start
    Start,                            // what a start reads and removes in the state and cache directories
    DiscardRecovery,                  // file_recovery_discard
    DocumentRecovery,                 // app/document_recovery.h
    LoadDocumentRecovery,             // file_document_recovery_load, document_create, file_identity_read
};

struct SessionJobParameters {
    // Write: what to write and what the session file holds as far as the session knows, both in
    // the job's arena, and whether the file is one to rename before it is replaced.
    SessionContent content;
    String written_text;
    bool should_set_file_aside;
    String recovery_path;   // DiscardRecovery: in the job's arena
    FileRecoveryOwner owner;   // Start: the owner of this editor; id 0 when none could be opened
    DocumentRecoveryJobParameters document_recovery;
    FileDocumentRecovery loaded_recovery;   // LoadDocumentRecovery: its strings are in the job's arena
};

struct SessionJobResult {
    // Write. Ok with is_written false: the text is what the file holds already. TooLarge: the
    // session does not fit into SESSION_FILE_SIZE_LIMIT even without a tab.
    FileResult write_result;
    bool is_written;
    bool is_file_set_aside;
    String text;                       // the text of the content, in the job's arena; empty unless Ok
    uint32_t left_out_tab_count;
    // Start.
    FileResult recovery_result;
    FileRecovery *recoveries;          // in the job's arena
    uint32_t recovery_count;           // one more than SESSION_RECOVERY_LIMIT when there are more
    FileResult leftover_result;
    // Owner: the owner that was opened. Start: the one it was given, or the one that the listing
    // opened when it was given none.
    FileRecoveryOwner owner;
    FileResult save_result;
    FileSaveLeftovers save_leftovers;
    FileResult document_recovery_result;
    FileDocumentRecoveryList document_recoveries;   // in the job's arena
    DocumentRecoveryJobResult document_recovery;
    // LoadDocumentRecovery. After Ok the result owns the content and the document made from it,
    // which the handler takes or destroys. `file_identity` is what is at the path of the
    // recovery file's document now; not present for a document without a file.
    FileResult load_result;
    FileContent loaded_content;
    Document loaded_document;
    IndentationStyle loaded_indentation;
    FileIdentity file_identity;
};

// What the session knows about the tab at the same index of App.tabs.
struct SessionTabState {
    uint64_t use_sequence;
    // The positions the session file gave the tab wait for its document to load.
    bool is_restore_pending;
    bool is_restored;        // the restore opened the tab
    // Where the view was when the tab was the active tab last, or what the session file said.
    SessionPositions positions;
};

struct SessionRecovery {
    String path;            // in Session.recovery_arena
    String recovery_path;
};

// What happens to the recovery file the user chose "Restore" for.
enum struct SessionRestoreStep : uint8_t {
    None,
    Loading,   // the job reads the recovery file
    Opening,   // the file of the document is being loaded, to take the text as an edit
};

struct Session {
    bool is_created;
    bool is_abandoned;                   // session_abandon was called
    // The session differs from what was written, or may: it is written at write_due_nanoseconds.
    bool is_write_requested;
    uint64_t write_due_nanoseconds;
    uint32_t write_job_index;            // INVALID_INDEX when no write is running
    // What the session file holds: what was read from it at the start or written to it last.
    // Empty with null data when that is not known.
    Arena text_arena;
    String written_text;
    // The session file is one the start did not use, or not as a whole: the next write renames it.
    bool should_set_file_aside;
    FileResult last_write_result;        // so that a failure that repeats is reported once
    uint32_t last_left_out_tab_count;    // and so is a session that does not fit
    Arena scratch;                       // of one function call

    Array<SessionTabState> tab_states;   // APP_TAB_LIMIT of them
    // The tab whose view may have moved on from its positions in tab_states: the active tab at the
    // last session_request_write; INVALID_INDEX when there was none.
    uint32_t followed_tab_index;
    uint64_t use_sequence;
    bool should_read_wrap_setting;       // the settings are read again in this frame

    // The session that is being restored, while tabs of it are not opened yet.
    Arena restore_arena;
    SessionContent restore_content;
    bool is_restore_running;
    bool is_restore_step_running;        // tabs are being opened right now: nothing is followed
    // How long a frame goes on opening tabs after its first one; UINT64_MAX is no limit.
    uint64_t restore_step_nanoseconds;
    // The tabs of the active project are opened before the others, its active tab first:
    // restore_first_slot is that project in restore_content.projects and restore_first_tab that tab
    // in restore_content.tabs; INVALID_INDEX when the session has no active project with tabs.
    uint32_t restore_first_slot;
    uint32_t restore_first_tab;
    // The tab that was opened for restore_first_tab, in App.tabs: the tabs that the file has in
    // front of it are placed in front of it; INVALID_INDEX before it is opened and after it was closed.
    uint32_t restore_first_tab_index;
    uint32_t restore_next_tab;                               // how many tabs of restore_content were looked at
    uint32_t restore_project_indices[SESSION_PROJECT_LIMIT]; // in App.projects; INVALID_INDEX when it was not restored
    uint32_t restore_project_generations[SESSION_PROJECT_LIMIT];
    // The tab the restoring left active in each project, to see whether somebody else chose one
    // since; INVALID_INDEX before it left one and after that tab was closed.
    uint32_t restore_active_tab_indices[SESSION_PROJECT_LIMIT];
    uint32_t restore_pending_position_count; // tabs with is_restore_pending
    uint32_t restore_missing_project_count;
    uint32_t restore_missing_file_count;
    uint32_t restore_refused_tab_count;      // tabs that a limit of the application refused
    uint32_t restore_left_out_block_count;
    uint32_t restore_unloadable_file_count;  // session_take_load_failure
    // The names of the first file that was gone and of the first that could not be loaded.
    uint8_t restore_missing_file_name[SESSION_REPORTED_NAME_SIZE_LIMIT];
    uint32_t restore_missing_file_name_size;
    uint8_t restore_unloadable_file_name[SESSION_REPORTED_NAME_SIZE_LIMIT];
    uint32_t restore_unloadable_file_name_size;
    // The tabs are opened: the one message of the restore is written when no job runs any more
    // and no error is shown.
    bool is_restore_message_due;

    // The unfinished rewrites the user is asked about, one after the other.
    Arena recovery_arena;
    SessionRecovery recoveries[SESSION_RECOVERY_LIMIT];
    uint32_t recovery_count;
    uint32_t next_recovery; // the one to ask about next
    bool is_recovery_asked; // the question about recoveries[next_recovery] is open
    bool has_more_recoveries;
    uint32_t start_job_index;            // INVALID_INDEX once the job of the start was taken

    // The recovery files of unsaved documents that an earlier editor left: asked about after the
    // rewrites, with next_recovery counting on from recovery_count. Strings in recovery_arena.
    FileDocumentRecovery document_recoveries[SESSION_DOCUMENT_RECOVERY_LIMIT];
    uint32_t document_recovery_count;
    bool has_more_document_recoveries;
    String unused_directory;             // where recovery files that cannot be read are set aside
    // The restore that runs; the next question waits for it.
    SessionRestoreStep restore_step;
    uint32_t restore_recovery_index;     // in document_recoveries
    uint32_t restore_job_index;          // Loading
    uint32_t restore_document_index;     // Opening: the document of the file
    bool has_restore_text;               // the two below are owned here
    FileContent restore_text_content;    // the text of the recovery file and the document made from it
    Document restore_text_document;
    IndentationStyle restore_indentation;

    DocumentRecovery document_recovery;
};

// Called once when the application starts, before the paths of the command line are opened, so
// that they come on top of the session that is restored here; and once when it ends, before the
// jobs are taken for the last time and the projects are closed: the last moment to write the
// session, which is done without a job (file_write_all of at most SESSION_FILE_SIZE_LIMIT bytes)
// after a write job that is running was asked to stop and has ended. For that it waits no longer
// than SESSION_END_WAIT_NANOSECONDS: a job that has not begun to write by then never does, and
// one that is held up in the file system replaces the file as a whole whenever it gets there,
// with a session that is one change older. A failure of this last write has nobody to tell.
void session_create(App *app);
void session_destroy(App *app);
// For tests, which have no other way to end an application as a kill ends it: from now on the
// session writes nothing, session_destroy leaves the state directory as it is, and the lock on
// the recovery files is given up at once, as it is when a process dies.
void session_abandon(App *app);
// Something the session keeps has changed, or may have: the session is written
// SESSION_WRITE_DELAY_NANOSECONDS later. The core calls this for every key, text, press, release
// and scroll, for a pointer move while the left button is held, whenever a project or a tab is
// opened, closed or selected, and when a job gave a document another file (save as) or other
// bytes (reload), which no event of the user accompanies; O(SESSION_SELECTION_LIMIT) when the
// active tab is another one than at the last call, O(1) otherwise.
void session_request_write(App *app);
// The tab is being closed: what the session knows about it is void. The core calls this from
// tab_destroy.
void session_forget_tab(App *app, uint32_t tab_index);
// The file of the document could not be loaded. True when the restore says so in its one message:
// every tab of the document is one that the restore opened, and that message is not written yet.
// Then the caller says nothing. O(APP_TAB_LIMIT).
bool session_take_load_failure(App *app, uint32_t document_index);
// Gives up the selections and the scroll position that the tab `tab_index` would still get from
// the restored session once its document is loaded: another part places its caret.
void session_drop_pending_positions(App *app, uint32_t tab_index);
// The tab that restoring the session left active in the project; INVALID_INDEX when it left none
// there (the session kept no tab of the project, or none of them is opened yet) and after that
// tab was closed. `is_restore_running` gets whether tabs of the session still wait to be opened.
// For the side panel, which stays where its text of the session put it while the active tab is
// this one. O(SESSION_PROJECT_LIMIT).
uint32_t session_restored_active_tab(const App *app, uint32_t project_index, bool *is_restore_running);
// As the functions of the same names in app/project_files.h. The update costs nothing while
// nothing is due. A write that is due copies what the session keeps and the text the file holds
// into the arena of its job on the main loop thread, O(projects + tabs + size of their paths and
// texts + SESSION_FILE_SIZE_LIMIT), which the measurement in tests/test_app_session_limits.cpp
// shows for the largest session (0.1 ms) and for the largest text of a file (0.3 ms); the job
// makes the text and writes it. While positions wait for documents to load the update looks at
// every tab, O(APP_TAB_LIMIT), and applying the positions of one tab is
// O(SESSION_SELECTION_LIMIT) lookups of a line in the document. While tabs wait to be opened it
// opens SESSION_RESTORE_TABS_PER_FRAME, and asks for a frame of its own only when it stopped at
// that limit or at the one of time.
void session_update(App *app);
void session_execute_job(Job *job);
void session_handle_job(App *app, uint32_t job_index);
void session_handle_directory_change(App *app, const PlatformEvent *event);
