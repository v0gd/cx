#pragma once

#include "app/command.h"
#include "app/find_replace.h"
#include "app/job_kind.h"
#include "app/status_line.h"
#include "app/ui.h"
#include "base/base.h"
#include "base/memory.h"
#include "platform/platform.h"
#include "render/draw.h"
#include "text/search.h"

struct App;
struct Job;
enum struct Focus : uint8_t;

// Find and replace in the active tab, and go to line.
//
// The find strip stands between the editor area and the status line while it is open:
//
//     | pattern field              | Aa | word | < | > | 3 of 17        | x |
//     | replacement field          | Replace | Replace all |
//
// "Aa" is the toggle for matching case and "word" the one for whole words (SearchOptions); "<"
// and ">" go to the previous and the next match; "x" closes the strip. The second row is there
// after Command::Replace. The text between ">" and "x" is one of "3 of 17", "17 matches" (no
// match is selected, or one that overlaps a counted one), "no matches", "more than 9999",
// "searching" and, while a replace all works, "replacing 43%"; it is empty without a pattern and
// while no tab with a loaded document is active, in which case the strip stays open and its
// buttons say in the status line that there is no document. In a strip that is too narrow for all
// of this the count gives up its cells first, then the two fields shrink to 8 cells, and what
// still does not fit is cut off at the right; the keys do everything the cut controls did.
//
// Keys while a field of the strip has the keyboard focus (Focus::FindStrip): Return and
// Shift+Return go to the next and the previous match, Command+Return replaces the selected match,
// Option+Command+Return replaces all, Option+Command+C and Option+Command+W turn "Aa" and "word"
// on and off, a Tab key and Shift with it move between the two fields,
// Command+X, C and V cut, copy and paste in the field (a field holds one line, so the line
// terminators and tab characters of a pasted text become spaces, and a message says so, since
// the pattern then is not the text that was copied), Escape closes the strip and gives the
// focus back to the editor area (while a replace all searches, Escape cancels that instead).
// Closing the strip ends a search that still runs: no match is selected behind it.
// The other keys edit the field (ui_text_field_handle_key); a key with Command or Control that
// the field does not take is left to the key table.
//
// The pattern is the text of the pattern field, so it is valid UTF-8 without control codes and at
// most UI_TEXT_FIELD_SIZE_LIMIT bytes. Command::Find and Command::Replace take it from the main
// selection when that is not empty, lies within one line and is text a field holds unchanged;
// another selection leaves the pattern as it was. The pattern and the options stay when the strip
// closes: Command::FindNext and Command::FindPrevious work without the strip.
//
// Matches. A match is what document_search_forward reports, and the matches that are counted
// and that replace all replaces are found from the start of the document, each at or behind the
// end of the one before it: none overlaps another. Going to a match selects it with
// view_select_range, so a match that starts or ends inside a cluster is shown as a selection of
// the whole clusters it touches. A replacement always replaces exactly the bytes of the match,
// also where that divides a cluster or the two bytes of a line terminator: replacing "e" in
// "e" + U+0301 leaves the accent on the replacement, as every byte-wise search and replace does.
//   - A changed pattern or option selects the first match that starts at or behind the start of
//     the main selection, and when there is none behind it, the first of the document. Text typed
//     or pasted over the pattern and a pattern taken from the selection count as changed, also
//     when the text is the same: a selection that is a match becomes the selected match.
//   - Next: the first match that starts at or behind the end of the selected match, or, when the
//     main selection is not a match this part selected, at or behind its end. Previous: the last
//     match that ends at or in front of the start of the selected match or of the main selection.
//     Both go on at the other end of the document, with a message, when they find none.
//   - The selected match is the one this part selected last, for as long as neither the
//     document nor the selections of the view nor the pattern changed since. Replace replaces
//     it and goes to the next; without a selected match it only goes to the next.
// Nothing here keeps an offset across a change of the document: a change, another pattern,
// another option, another active tab or a reload drops the selected match, starts the count
// anew and starts a search that was running anew from the main selection.
//
// Work per frame. Every search runs in find_strip_update, cut into ranges of
// FIND_STRIP_RANGE_SIZE bytes: ranges are searched until FIND_STRIP_BUDGET_NANOSECONDS have
// passed (in a headless run, whose frames must not depend on time: FIND_STRIP_HEADLESS_STEP_SIZE
// bytes), then the update asks for another frame; the search and the count share the budget. The
// worst case of an update is the budget plus one range at the lowest speed of text/search.h
// (60 MB per second, where every piece of the document is a single byte): 2 ms. A search looks at
// every offset of the document at most once, and once more at the ranges around its start. The
// count stops at FIND_STRIP_COUNT_LIMIT matches, and each of its matches costs one more call of
// the search, which prepares the pattern (4 microseconds for the longest a field holds). While
// a search runs the window is drawn every FIND_STRIP_PROGRESS_INTERVAL_NANOSECONDS, so the other
// frames cost little more than the budget. While nothing is searched, counted or replaced the
// strip asks for no frame, open or closed. Measured on an M3 Max
// (tests/test_app_find_strip_limits.cpp with CX_MEASURE_FULL=1): a frame passes 16 MB of ordinary
// text forward and 8 MB backward, and 0.25 MB of the slowest text a document in few pieces can
// have (a whole word that is a candidate at every offset); a key press in the pattern field of a
// document of 1 GB whose only match is at its end shows the match after 60 ms and 60 frames,
// Previous from the start of that document after 120 ms, a pattern without a match says so
// after 60 to 330 ms, and that slowest text takes 5 s; the longest update took 1.3 ms of
// processor time. Drawing the strip costs O(its cells), handling a key
// O(UI_TEXT_FIELD_SIZE_LIMIT).
//
// Replace all is a job on a snapshot of the document (app/find_replace.h), so that ten million
// matches do not become ten million pieces: whatever the number of matches and wherever they
// lie, it has at most FIND_REPLACE_EDIT_CAPACITY edits (FIND_REPLACE_EDIT_LIMIT and those that
// the size of an edit's text adds), which leave at most two pieces each, or it is refused as a
// whole because their text would be larger than FIND_REPLACE_TEXT_SIZE_LIMIT. That text is the
// replacements and, where matches were joined into one edit, the bytes between them. So more than
// FIND_REPLACE_EDIT_LIMIT matches that are spread evenly through a document larger than
// FIND_REPLACE_TEXT_SIZE_LIMIT cannot be replaced at once, although the document would have room
// for an edit of each: all of them are joined, and the message says how much of the document
// the edits would have rewritten. Making the snapshot
// costs the main loop thread O(pieces of the document): 5 ms at DOCUMENT_PIECE_LIMIT. While the
// job searches, the document stays editable, Escape in the
// strip cancels the job, and so does a document that is about to be closed or reloaded. The
// edits are applied only if the document still has the state id of the snapshot and has room for
// them, counted as two pieces for each edit; otherwise a message says that nothing was replaced.
// They go in from the last edit to the first, in one undo group, over several frames: per frame
// at most FIND_STRIP_APPLIED_SIZE bytes of inserted text and FIND_STRIP_APPLIED_EDIT_LIMIT edits,
// with App.is_input_held set and the progress in the status line. The frame that takes the job
// and the one after it only hold the input (FIND_STRIP_HELD_FRAME_COUNT): what the input before
// the hold set off (a press on a control acts when its frame is drawn, an answer to a question
// in the update after that, the save of a document without a file at the end of that frame) is
// over before the first edit goes in, and it sees the document as the snapshot had it. Between
// the frames that put edits in the document has only some of its matches replaced, and nobody
// holds it: each frame checks that it is still the document with the state id the frame before
// left. No input arrives then, so nothing saves or edits it; what can happen is that the document
// goes away as a whole, closed or replaced by a reload that was asked for before, and then a
// message says so and the rest is dropped. Keys that were typed during the hold are handled when
// it ends, and each of them would take a warning or an error away that it was not an answer to:
// a replace all that ends with one shows it again once they are handled, unless another message
// has come since.
//
// The room that was checked is all the calls need: an edit adds at most two pieces, the added
// store takes the text of all edits, and the undo history makes room for a group of this size by
// forgetting older groups, so with the state id unchanged no call is refused. Should the
// document refuse the first of the calls all the same, nothing has changed, and a message says
// so; should it refuse a later one, the whole undo group is reverted in steps of
// VIEW_UNDO_STEP_EDIT_LIMIT edits per frame and what could be redone is discarded
// (document_discard_redo), so that no state of the document that an undo or redo reaches has only
// some of the matches replaced. The edits and their text, up to
// FIND_REPLACE_TEXT_SIZE_LIMIT bytes, are given back to the system by a job (Release). A
// document that is read-only refuses Replace and Replace all with a message.
//
// The update of a frame that puts edits in copies at most FIND_STRIP_APPLIED_SIZE bytes into the
// added store and replaces the pieces its edits cover, which can be every piece of the document:
// its worst case is FIND_STRIP_APPLYING_UPDATE_NANOSECONDS, of which 14 ms were measured for the
// edits that replace a million pieces and 1 ms for 4 MB of text; where the document has few
// pieces it took 0.3 to 0.9 ms on average and 2.6 ms at most. Measured as above, from the press
// to the last frame: 60 thousand matches 10 ms (12 thousand edits in 6 frames); ten million
// matches in 1 GB 0.7 s, of which the job takes 0.5 s and about 240 frames put in about 950
// edits; a thousand clusters of ten thousand matches in 1 GB 0.3 s and a thousand edits; a
// gigabyte of matches of one byte 12 s, nearly all of it the job, which the strip shows in
// percent and Escape cancels.
//
// Go to line (Command::GoToLine) is a popup with one text field that takes "line" or
// "line:column", both counted from 1. Return puts the caret there and scrolls it to the middle
// of the viewport; Escape, the key of the command or a press outside the popup closes it. The two
// numbers are what the status line shows for a caret, also where it shows a byte
// (status_line_place_offset). Text that is not one or two decimal numbers above 0, with spaces
// around them or not, is refused: the popup stays open and says so. A number of any size is a
// number: one that is too large for 64 bits is behind every line and every column.
// O(SEGMENT_SIZE_LIMIT) for every input.
//
// State: FindStrip, one for the application (App.find_strip). Only this part writes it. Of the
// core's state it writes App.focus (Focus::FindStrip and back), the view and the document of the
// active tab (selecting matches, replacing), Tab.should_scroll_to_caret and
// Tab.should_center_caret, App.is_input_held while it applies a replace all over several frames
// (see the frame in app/app.h), and AppDocument.should_reload_after_save when a replacement is
// refused because the document is at its piece limit or its added store has no room, which the
// message then says: the next save is followed by a reload, as after a refused edit in the editor.
// A composition of the input method in one of its three fields ends when the field loses the
// focus, in whatever way: its text is not inserted.

constexpr uint64_t FIND_STRIP_RANGE_SIZE = 64 * 1024;
constexpr uint64_t FIND_STRIP_BUDGET_NANOSECONDS = 1000000;
constexpr uint64_t FIND_STRIP_HEADLESS_STEP_SIZE = 16ull << 20;
constexpr uint32_t FIND_STRIP_COUNT_LIMIT = 9999;
constexpr uint64_t FIND_STRIP_APPLIED_SIZE = 4ull << 20;
constexpr uint32_t FIND_STRIP_APPLIED_EDIT_LIMIT = 2048;
constexpr uint32_t FIND_STRIP_HELD_FRAME_COUNT = 2;
// The worst case of an update that puts edits of a replace all in, as processor time on the
// machine the numbers above are from.
constexpr uint64_t FIND_STRIP_APPLYING_UPDATE_NANOSECONDS = 25000000;
// How often the strip and the status line are drawn anew while a search or a replace all runs.
constexpr uint64_t FIND_STRIP_PROGRESS_INTERVAL_NANOSECONDS = 100000000;
constexpr uint32_t FIND_STRIP_LINE_FIELD_CELL_COUNT = 32;

enum struct FindStripJobKind : uint8_t {
    ReplaceAll = JOB_KIND_FIND_STRIP_FIRST,
    Release,   // arena_destroy of the edits of a replace all that is over: O(their size) of system calls
};

struct FindStripJobParameters {
    FindReplaceRequest request;   // its snapshot, pattern and replacement are in the job's arena
    uint32_t document_generation;
    Arena released_arena;         // Release: what the job destroys
};

// After Ok the job hands over `arena`, which holds the edits of `plan`; after every other result
// the arena is destroyed already.
struct FindStripJobResult {
    FindReplaceResult result;
    FindReplacePlan plan;
    Arena arena;
};

enum struct FindStripField : uint8_t {
    Pattern,
    Replacement,
};

enum struct FindStripSearchKind : uint8_t {
    None,
    First,      // at or behind the start of the main selection: after a changed pattern or option
    Next,
    Previous,
};

enum struct FindStripReplaceState : uint8_t {
    Idle,
    Searching,   // the job runs
    Applying,    // the edits go into the document, some per frame
    Reverting,   // a call was refused after the first: the undo group is reverted, some edits per frame
};

struct FindStrip {
    bool is_open;
    bool has_replacement_row;
    // The field of the strip that has the keyboard focus while App.focus is Focus::FindStrip and
    // the go to line popup is closed; the popup's field has it while the popup is open.
    FindStripField focused_field;
    UiTextField pattern_field;
    UiTextField replacement_field;
    SearchOptions options;
    Arena clipboard_arena;   // what a field cuts, copies and pastes: UI_TEXT_FIELD_INSERT_SIZE_LIMIT bytes

    bool is_line_popup_open;
    bool is_line_refused;    // the text of the line field was refused: the popup says so
    UiTextField line_field;
    Focus line_focus_before; // who gets the keys back when the popup closes

    // What the searches below were made for. When one of these differs from the active tab, its
    // document or the pattern, everything derived is dropped.
    uint32_t tab_index;
    uint32_t document_index;
    uint32_t document_generation;
    uint64_t change_sequence;
    uint64_t pattern_generation;   // UiTextField.text_generation of the pattern field
    SearchOptions searched_options;

    // The search that is running: ranges from `search_offset` on, forward or backward, up to
    // `search_end_offset`; after that once more from the other end of the document.
    FindStripSearchKind search_kind;
    uint64_t search_origin_offset;
    uint64_t search_offset;
    uint64_t search_end_offset;
    bool has_search_wrapped;

    // The match this part selected, and the selection of the view that shows it.
    bool has_selected_match;
    uint64_t selected_match_offset;
    uint64_t selected_anchor_offset;
    uint64_t selected_caret_offset;

    // The count: the starts of the matches found so far, ascending, and how far the document is
    // searched. `match_count` is FIND_STRIP_COUNT_LIMIT + 1 when there are more.
    uint64_t match_offsets[FIND_STRIP_COUNT_LIMIT];
    uint32_t match_count;
    uint64_t count_offset;
    bool is_count_finished;
    bool has_no_match;   // the search that ran last found no match in the whole document

    FindStripReplaceState replace_state;
    uint32_t replace_job_index;         // while Searching
    uint32_t replace_document_index;
    uint32_t replace_document_generation;
    uint64_t replace_state_id;          // the state id the document has between two calls
    bool has_replace_document_job;      // app_document_begin_job was called and not yet ended
    Arena replace_arena;                // the edits and their text, from the job
    DocumentEdit *replace_edits;
    uint32_t replace_edit_count;
    uint32_t replace_applied_edit_count;   // edits [edit_count - applied, edit_count) are in the document
    uint32_t replace_held_frame_count;     // frames of Applying that held the input and put no edit in
    uint64_t replace_match_count;
    uint64_t replace_undo_group;
    // The warning or error that ended a replace all while input still waited: `waiting_problem_size`
    // bytes, 0 for none, and the StatusLine.message_sequence it had.
    uint8_t waiting_problem[STATUS_MESSAGE_SIZE_LIMIT];
    uint32_t waiting_problem_size;
    uint32_t waiting_problem_sequence;
    MessageKind waiting_problem_kind;
    uint64_t progress_drawn_nanoseconds;
};

// Called once when the application starts, after the settings were read, and once when it ends.
void find_strip_create(App *app);
void find_strip_destroy(App *app);
// As the functions of the same names in app/project_files.h.
void find_strip_update(App *app);
void find_strip_execute_job(Job *job);
void find_strip_handle_job(App *app, uint32_t job_index);
// A KeyPress, TextInput or TextComposition, before the core looks at it. True when the part took
// it, which it does only while App.focus is Focus::FindStrip.
bool find_strip_handle_key(App *app, const PlatformEvent *event);
// Find, FindNext, FindPrevious, Replace and GoToLine. False when the command is not carried out.
bool find_strip_handle_command(App *app, Command command);
// The height of the strip in pixels in this frame, a whole number; 0 while it is not shown. The
// core calls it when it lays out the window and takes that much from the bottom of the editor area.
float find_strip_height(const App *app);
// Draws the strip into `rectangle`, which has the height the part asked for; not called for a
// height of 0. Controls are made with the functions of app/ui.h and App.ui.
void find_strip_draw(App *app, Rectangle rectangle);
// The go to line popup, when it is open: `rectangle` is the whole window, and the call comes
// after everything the popup covers was drawn (ui_popup_begin).
void find_strip_draw_popup(App *app, Rectangle rectangle);
// What the editor area highlights in the tab `tab_index`: `pattern` is empty for nothing, and
// valid for the frame.
void find_strip_search_pattern(const App *app, uint32_t tab_index, String *pattern, SearchOptions *options);
// Whether the main selection of the tab `tab_index` is the selected match (see "Matches").
bool find_strip_is_main_selection_match(const App *app, uint32_t tab_index);

// What the buttons of the strip do; the keys above call them too. Each says in the status line
// why it cannot be carried out.
void find_strip_close(App *app);
void find_strip_replace(App *app);
void find_strip_replace_all(App *app);
// The document whose replace all is under way (it searches, holds the input, puts its edits in or
// takes them back); INVALID_INDEX while none is. A closing waits for it (app/closing.h).
uint32_t find_strip_replace_all_document(const App *app);
// Writes the message of the replace all that is under way to the status line anew, behind what
// the closing that waits for it does then (closing_append_waiting_text): for a closing that
// begins or ends to wait. Does nothing while no replace all is under way.
void find_strip_report_replace_all(App *app);
// The text between ">" and "x", in `buffer`.
String find_strip_count_text(const App *app, uint8_t *buffer, uint64_t buffer_capacity);
