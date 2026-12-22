#pragma once

#include "app/command.h"
#include "app/job_kind.h"
#include "app/project.h"
#include "app/project_files.h"
#include "app/ui.h"
#include "base/base.h"
#include "base/job_control.h"
#include "base/memory.h"
#include "platform/platform.h"
#include "render/draw.h"

struct App;
enum struct Focus : uint8_t;
struct Job;

// Quick open: the popup that opens a file of the active project by typing a part of its path.
// Command+P opens it: a text field and below it the best matches, one row each, the file name
// first and its directory behind it in dim text, the matched bytes emphasized. With an empty field
// the rows are the tabs of the project, the one shown most recently first and without the active
// one, so that Command+P, Return goes back to the previous file; tabs that were never shown follow
// in the order of the tab strip. More rows than QUICK_OPEN_VISIBLE_ROW_LIMIT scroll, with the
// wheel, the scrollbar and the selected row.
//
// The popup stands where every popup stands (app_popup_rectangle), at the place of the popup with
// all the rows the window has room for below the title strip: the field keeps its place while
// rows come and go, and a popup with few rows ends higher than its place does.
//
// Beside the field, in a popup wide enough for both, stands what the rows are: "231 of 48,210
// files", the files that match of those that were searched; "searching" while the rows are not
// those of the pattern yet; "listing files" while the project has no complete index yet. A
// pattern that matches nothing has the row "no file matches".
//
// Keys while it is open: Up, Down, PageUp and PageDown move the selected row (Command+Up and
// Command+Down to the first and the last); Return, or a press on a row, opens the file of the row
// in a tab (app_open_path), or shows its tab, and closes the popup; Escape, the key of the command
// QuickOpen (Command+P) and a press beside the popup close it. A file that cannot be opened, or
// has no room in the tab strip, leaves the popup open under the message that says why. Return
// while the search for the pattern still runs opens the first row when the rows arrive, so that
// typing and Return never opens a row of the pattern before. Command+X, Command+C and Command+V
// are the clipboard of the field. Every other key is the field's or does nothing: what lies below
// a popup reacts to no key until the popup is dismissed, as it reacts to no press (ui_popup_begin).
//
// A text that ends in ":<line>" or ":<line>:<column>" opens the file at that place: the two
// numbers are what the status line shows for a caret, also where it shows a byte
// (status_line_place_offset). The colon, the numbers and a suffix that is still being typed ("name:",
// "name:12:") are not part of the pattern; of more than two numbers the last two are the place
// ("a:1:2:3" is the pattern "a:1"), and what else holds a colon is pattern ("a:b", ":x"). With an
// empty pattern and a line the rows begin with the active tab, so that ":12" goes to line 12 of
// the file that is shown.
//
// The pattern matches a path, relative to the project directory, when every byte of the pattern
// occurs in the path in order; ASCII letters match in either case. A path longer than
// QUICK_OPEN_SCORED_PATH_SIZE_LIMIT is matched on its last bytes alone, as if they were the path.
//
// The score of a match is the largest sum, over all ways to place the pattern in the path, of
// these points per placed byte:
//   QUICK_OPEN_SCORE_CONSECUTIVE  when it stands directly behind the byte placed before it,
//   QUICK_OPEN_SCORE_BOUNDARY     when it is the first byte of the path, stands behind one of
//                                 "/", "_", "-", ".", " ", or is an ASCII upper case letter behind
//                                 an ASCII lower case letter,
//   QUICK_OPEN_SCORE_FILE_NAME    when it lies in the file name, behind the last "/".
// A higher score comes first; of equal scores the shorter path, and of equal sizes the path that
// sorts first by bytes (string_compare), both of the whole path, also where only its last bytes
// are scored. So the order of the rows depends on the pattern and the paths alone: not on the
// order of the entries of an index, and not on the case of the pattern.
//
// The work for one path is bounded. Each byte of the pattern has a first and a last place it can
// have in a placement of the whole pattern, and the sums are compared for the places from the one
// to the other. When that is more than QUICK_OPEN_PLACE_LIMIT places for all bytes of the pattern
// together, the path matches all the same, but its score is the sum of one placement alone, the
// one that puts every byte at its last place, where the file name is; these are then the
// emphasized bytes. No pattern of up to 8 bytes reaches the limit, none of up to 32 bytes in a
// path of up to 128, and none that a path holds in few ways, whatever their sizes: what reaches it
// is a long pattern of bytes that the path repeats over and over.
//
// Files and symbolic links are searched, directories are not. Ignored files
// (ProjectFileEntry.is_ignored) are left out unless no other file matches; the count then says
// "ignored files". What an index does not list is not found: the content of an ignored directory,
// unless the side panel asked for it, and what its limits kept out (app/project_files.h).
//
// A search reads a whole index, so it is a job. A change of the pattern requests cancellation of
// the search that runs, and the next one starts when that job was taken: at most one job of this
// part exists at any time, and when the job table has none free the search starts as soon as one
// is. The rows of the previous search stay until the new ones arrive, under the note "searching";
// what a search found for a pattern that the field does not hold any more is never shown. A new
// index of the project (ProjectFileIndex.generation) starts a search as well, without cancelling
// the one that runs, so that rows keep arriving while the index is replaced again and again; the
// selected row stays on its path when that is still among the rows.
//
// Measured in the optimized build (tests/test_app_quick_open.cpp and
// tests/test_app_quick_open_popup.cpp print the numbers): in a project of 100,000 files, from a
// key press to the frame that shows its rows 3 to 7 ms, and 8 to 13 ms for a pattern of one
// letter; a frame of a window of 1440 by 900 points at scale 2 costs 0.4 to 0.6 ms with the popup
// and its 16 rows, and 0.35 to 0.55 ms without the popup. Typed at ten letters a second, the rows
// of each pattern stand there before the next letter comes: 2.5 to 8 ms after the key press in
// 100,000 files, 20 to 65 ms in a million. A search that outlasts the pause between two letters
// is ended by the second and never shown: in a million files only a pattern of one byte that
// every path holds takes that long (quick_open_search_index), and the popup says "searching" over
// the rows before until the rows of the two letters come.
//
// State: QuickOpen, one for the application (App.quick_open). Only this part writes it. Of the
// core's state it writes App.focus (Focus::QuickOpen while the popup is open; when it closes,
// Focus::EditorArea after a row was opened and else whoever had it before, the side panel or the
// find strip as well), and the selection and the scroll request of a tab it opened at a place
// (Tab.view, Tab.should_scroll_to_caret). A composition of the input method that is in progress
// when it closes is ended. The popup closes by itself when another part
// takes the focus, and when the project it was opened for is not the active one any more.

// A longer pattern is not searched: the popup says so and shows no rows.
constexpr uint32_t QUICK_OPEN_PATTERN_SIZE_LIMIT = 128;
// The best matches a search keeps and the popup can show; the others are only counted.
constexpr uint32_t QUICK_OPEN_MATCH_LIMIT = 256;
constexpr uint32_t QUICK_OPEN_SCORED_PATH_SIZE_LIMIT = 512;
constexpr uint32_t QUICK_OPEN_PLACE_LIMIT = 4096;
// Rows of the popup that are visible at once; a low window shows fewer.
constexpr uint32_t QUICK_OPEN_VISIBLE_ROW_LIMIT = 16;
// The cells of text in a row of the popup; a narrow window has fewer.
constexpr uint32_t QUICK_OPEN_CELL_LIMIT = 96;

constexpr int32_t QUICK_OPEN_SCORE_CONSECUTIVE = 5;
constexpr int32_t QUICK_OPEN_SCORE_BOUNDARY = 4;
constexpr int32_t QUICK_OPEN_SCORE_FILE_NAME = 2;

// Whether `pattern` matches `path`, and the score when it does. `offsets`, unless it is null,
// receives for each byte of the pattern the offset in `path` of the byte it is placed on in one
// placement that has the score; which one of several depends on the pattern and the path alone.
// An empty pattern matches with the score 0; a pattern longer than QUICK_OPEN_PATTERN_SIZE_LIMIT
// matches nothing. False as well when `offsets` are asked for and `offset_capacity` is below
// pattern.size, or `scratch` has no room for the table of the sums, 2 bytes for each byte of the
// pattern times each scored byte of the path (a path beyond QUICK_OPEN_PLACE_LIMIT needs none);
// `scratch` is left as it was found and may be null without `offsets`.
// A path that does not match costs one pass over its scored bytes; one that matches two more, and
// O(places) for the sums, at most QUICK_OPEN_PLACE_LIMIT of them: 7 to 8 us at the limit.
bool quick_open_path_match(String pattern, String path, Arena *scratch, int32_t *score, uint32_t *offsets,
                           uint32_t offset_capacity);

struct QuickOpenMatch {
    uint32_t path_offset;      // in QuickOpenSearch.text; relative to the project directory
    uint16_t path_size;
    uint16_t name_offset;      // where the file name begins in the path
    int32_t score;
    uint32_t offsets_index;    // the first of the pattern.size offsets of this match in QuickOpenSearch.offsets
};

struct QuickOpenSearch {
    QuickOpenMatch *matches;        // the best first
    uint32_t match_count;           // at most QUICK_OPEN_MATCH_LIMIT
    uint8_t *text;
    uint32_t *offsets;              // as quick_open_path_match gives them
    // The files that were searched and those of them that match: the files that are not ignored,
    // or, when none of those matches and an ignored one does (is_ignored), the ignored files.
    uint64_t file_count;
    uint64_t matching_file_count;
    bool is_ignored;
};

enum struct QuickOpenSearchResult : uint8_t {
    Done,
    Cancelled,
    ArenaFull,
};

// Searches the files of `index` for `pattern`; for jobs. A pattern longer than
// QUICK_OPEN_PATTERN_SIZE_LIMIT matches no file. The matches, their paths and offsets are in
// `arena`, which also serves as scratch: it needs 1.3 MB at most, for the two tables of the best
// matches (files, ignored files) with their paths and for the offsets. After every result but
// Done `search` is zero-filled and `arena` as it was found.
// One pass over the entries in order, with the path of the current directory kept in a buffer: an
// entry that does not match costs its name, one that matches quick_open_path_match, and one that
// is among the best so far a copy of its path and O(log QUICK_OPEN_MATCH_LIMIT) comparisons of
// paths. Measured in the optimized build (tests/test_app_quick_open_search.cpp prints the
// numbers): a million files of a source tree take 28 to 48 ms for patterns of several letters that
// few files match, 70 to 76 ms for one that a fifth of them match, and 130 to 190 ms for one byte
// that every path holds; a hundred thousand files take 2.5 to 7 ms, 7 to 10 ms and 13 to 18 ms. The
// worst case is a tree in which every path has exactly QUICK_OPEN_PLACE_LIMIT places for a pattern
// at its size limit: 7 to 8 us a file, 7 to 8 s for a million of them, during which the popup
// says "searching" and the next key press ends the search (tests/test_app_quick_open_model.cpp
// reaches it and prints the numbers). Cancellation is looked at every 0.5 ms of such work at most,
// and before the first entry.
QuickOpenSearchResult quick_open_search_index(const ProjectFileIndex *index, String pattern, Arena *arena,
                                              QuickOpenSearch *search, JobControl *control);

enum struct QuickOpenJobKind : uint8_t {
    Search = JOB_KIND_QUICK_OPEN_FIRST,
};

// What a search job reads beside Job.arena: the index, which is lent to the job
// (project_files_lend_index) until its handler gives it back, and the pattern.
struct QuickOpenJobParameters {
    const ProjectFileIndex *index;
    uint32_t project_generation;    // Project.generation when the job was started
    uint8_t pattern[QUICK_OPEN_PATTERN_SIZE_LIMIT];
    uint32_t pattern_size;
};

struct QuickOpenJobResult {
    QuickOpenSearchResult result;
    QuickOpenSearch search;         // in the job's arena
};

// One row of the popup: a tab of the project, or a match of the last search.
struct QuickOpenRow {
    uint32_t path_offset;      // in QuickOpen.row_text
    uint16_t path_size;
    uint16_t name_offset;
    uint32_t tab_index;        // the tab the row stands for; INVALID_INDEX for a match
};

// What stands beside the field, where the popup is wide enough for it.
enum struct QuickOpenNote : uint8_t {
    None,              // the rows are tabs
    ListingFiles,      // the index of the project is being built for the first time, or is incomplete
    Searching,         // the rows are not those of the pattern yet
    Count,             // "231 of 48,210 files": the files that match, of those that were searched
    PatternTooLong,    // said in place of the rows
};

struct QuickOpen {
    bool is_open;
    Focus focus_before;             // who gets the keys back when the popup is dismissed
    uint32_t project_index;         // the project the popup was opened for
    uint32_t project_generation;
    UiTextField field;
    // What was taken from the text of the field when it last changed (field.text_generation).
    uint64_t text_generation;
    uint8_t pattern[QUICK_OPEN_PATTERN_SIZE_LIMIT];
    uint32_t pattern_size;
    bool is_pattern_too_long;
    bool has_line;
    uint64_t line;                  // from 1
    uint64_t column;                // from 1; 0 when the text names none

    bool has_job;                   // a search job was started and not taken yet
    uint32_t job_index;
    // The pattern or the index is not the one of the search that runs or ran last.
    bool is_search_wanted;
    uint64_t searched_index_generation;
    // Return was pressed before the rows of the pattern arrived: their first row is opened when they do.
    bool is_choice_waiting;

    // Room for QUICK_OPEN_MATCH_LIMIT rows (rows of tabs: PROJECT_TAB_LIMIT, which is as many), the
    // text of their paths and the offsets of their matched bytes, and for the clipboard of the field.
    Arena arena;
    QuickOpenRow *rows;
    uint8_t *row_text;
    uint32_t *row_offsets;          // row_offset_count offsets for each row, ascending
    uint32_t row_count;
    uint32_t row_offset_count;      // the size of the pattern the rows were found for; 0 for rows of tabs
    uint8_t row_pattern[QUICK_OPEN_PATTERN_SIZE_LIMIT];
    bool are_rows_matches;          // the rows are the result of a search, not tabs
    bool is_active_tab_listed;      // the rows of tabs begin with the active tab, for a line
    uint64_t file_count;            // as in QuickOpenSearch, for the rows of a search
    uint64_t matching_file_count;
    bool is_ignored;
    uint32_t selected_row;
    double scroll_y;                // pixels of the rows scrolled out at the top
    bool should_show_selected_row;  // the selected row moved: the next frame scrolls it into view
    uint32_t visible_row_count;     // whole rows the popup had room for when it was drawn last
    QuickOpenNote note;             // as it was drawn last

    // When each tab was shown last: a tab is shown while it is the active tab of the active
    // project. A tab that was never seen counts as 0, the oldest.
    uint64_t tab_shown_sequences[APP_TAB_LIMIT];
    uint32_t tab_shown_documents[APP_TAB_LIMIT];   // the document the tab had then: an index that was reused tells
    uint64_t shown_sequence;
    uint32_t shown_tab_index;

    // The tab that was opened with a line and waits for its document to be loaded.
    bool has_target;
    uint32_t target_tab_index;
    uint32_t target_document_index;
    uint64_t target_line;
    uint64_t target_column;
};

// Called once when the application starts and once when it ends.
void quick_open_create(App *app);
void quick_open_destroy(App *app);
// As the functions of the same names in app/project_files.h.
// Here: O(1) while the popup is closed. While it is open and shows tabs, the tabs of the project
// are listed again: at most PROJECT_TAB_LIMIT paths are copied, and put in order by insertion,
// PROJECT_TAB_LIMIT squared comparisons of two numbers at worst. A search that starts copies the
// pattern.
void quick_open_update(App *app);
void quick_open_execute_job(Job *job);
// Here: reads the field as quick_open_update does, so that text of this frame counts, then copies
// the rows, at most QUICK_OPEN_MATCH_LIMIT paths and their offsets (0.6 MB at the limits, a few KB
// for ordinary paths), and looks for the path of the selected row among them.
void quick_open_handle_job(App *app, uint32_t job_index);
// A KeyPress, TextInput or TextComposition, before the core looks at it. True when the part took
// it, which it does with every such event while App.focus is Focus::QuickOpen, and with none
// otherwise. A key acts on the text as the events before it in the same frame left it; when its
// project was closed or left meanwhile, the event closes the popup and does nothing else.
// O(PROJECT_TAB_LIMIT) as quick_open_update, and for a paste O(UI_TEXT_FIELD_INSERT_SIZE_LIMIT).
bool quick_open_handle_key(App *app, const PlatformEvent *event);
// Opens a path of the command line as app_open_path does. A path that names nothing and ends in
// ":<line>" or ":<line>:<column>" is the file in front of that, opened at that place as a row
// with a line is: "cx main.cpp:120". Where both read a name, ":<line>" is tried first. Of several
// such paths the one opened last gets its place. A few system calls, whatever the size of the file.
bool quick_open_open_path_at_place(App *app, String path);
// QuickOpen: opens the popup, or closes it when it is open. False when the command is not carried
// out: without an active project, with a message, and while a question is open.
bool quick_open_handle_command(App *app, Command command);
// The popup, when it is open: `rectangle` is the whole window, and the call comes after
// everything the popup covers was drawn (ui_popup_begin). O(visible rows * cells of a row), for
// each visible row one pass over its path, and one pass over the text of the field.
void quick_open_draw(App *app, Rectangle rectangle);
