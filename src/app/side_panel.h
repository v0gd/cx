#pragma once

#include "app/command.h"
#include "app/job_kind.h"
#include "app/project_files.h"
#include "app/theme.h"
#include "base/base.h"
#include "base/memory.h"
#include "base/string.h"
#include "platform/platform.h"
#include "render/draw.h"

struct App;
struct Job;

// The side panel shows one of two trees of the active project: its files (Project.files) or its
// changed files, and has the keyboard focus while the user moves through a tree.
//
//     | Files     | Changes 12 |      two buttons; the tree that is shown has the active one
//     | ▾ src/                 |      a directory: its marker tells whether it is expanded
//     |   ▸ app/               |
//     |   main.cpp             |      the row of the active tab's file: accent bar, bold name
//     | ▸ tests/               |
//     | CMakeLists.txt         |
//
// The core owns the panel's place: whether it is shown (App.is_side_panel_visible, Command+B), its
// width (App.side_panel_cell_count, the divider), its background and its border. This part draws
// inside the rectangle it gets.
//
// State: SidePanel, one per project (Project.side_panel). Only this part writes it. Of the core's
// state it writes App.focus (to Focus::SidePanel and back to Focus::EditorArea), sets
// App.is_side_panel_visible when ShowFiles or ShowChanges find the panel hidden, writes the path
// under the pointer to the status line, and opens files through tab_open. It requests ignored
// directories from project_files when the user expands them, and calls session_request_write
// when what the session keeps of it changed without an event of the user: when it went to the
// active tab's file, and when rows of another index took the place of the shown ones.
//
// Pointer. A press on a directory row expands or collapses it and gives the panel the keyboard
// focus; a press on a file row opens the file in a tab and gives the focus to the editor area.
// While the pointer is over a row the status line shows the path of the row, relative to the
// project directory, unless it shows a warning or an error.
//
// Keys, while the panel has the focus (Focus::SidePanel), each without a modifier: Up and Down
// move the selected row, PageUp and PageDown by the rows that fit, Home and End to the ends; Right
// expands a directory or goes to its first row; Left collapses it or goes to the row of its
// directory; Return opens a file (the focus goes to the editor area) or toggles a directory;
// Escape gives the focus back to the editor area. Every other key is left to the key table, and
// text is dropped. The selected row is scrolled into view whenever a key moved it. While the panel
// has the focus, the list has a border in the accent color and so has the selected row, and a
// tree that has rows has a selected one: the first, when none was selected.
//
// How it is built. A tree is a list of rows, SidePanelRow, derived from a source (for Files the
// ProjectFileIndex of the project) and from the set of directories the user toggled (for Files
// the expanded ones), which is kept by path so that it outlives every index. The rows are derived
// anew whenever the generation of the source or the change count of the set differs from what the
// shown rows were derived from: in steps, one per frame and each within SidePanel.row_budget, into
// a second list that takes the place of the shown one when it is complete. Until then the shown
// rows stay as they are, with their source: the panel holds the index they came from
// (project_files_lend_index) and gives it back when the next rows are complete, so an index that
// is replaced in every frame neither empties the tree nor keeps it from being drawn. A new index
// that arrives while rows are derived waits for them to be complete; a toggle starts over.
// When rows take the place of others, the row at the top of the list stays where it is (found
// again by its path), and so does the selected row. The panel of a project that is not the
// active one, or of a hidden panel, derives nothing and gives up rows that are out of date.
//
// Rows stand in the order of their items, so the row of an item is found by bisection, and each
// row knows the row of its directory. Drawing takes the rows in view from ui_list_layout.
//
// Worst cases, per frame, on the main loop thread (the times are those of the optimized build on
// the machine the part was written on; tests/test_app_side_panel_numbers.cpp prints them):
//   side_panel_update    O(APP_PROJECT_LIMIT) when nothing changed (40 ns for one project).
//                        Deriving rows: one step of row_budget, in which a file is O(1) and a
//                        directory is one hash of its path, at most PROJECT_FILE_PATH_SIZE_LIMIT
//                        bytes, and one look into the set, both counted by the budget; a
//                        collapsed directory is one entry however much lies below it. A step
//                        takes 0.5 to 0.9 ms, whether the entries are files, directories or
//                        directories with paths at the limit; an index of a million entries with
//                        every directory expanded has its rows after 5 steps, a directory of
//                        100 thousand files after one. Rows taking the place of others: three
//                        paths, three project_file_index_find and three bisections. Showing the
//                        active tab's file: one project_file_index_find and one insert into the
//                        set per directory above it, at most PROJECT_FILE_DEPTH_LIMIT.
//   side_panel_draw      O(rows in view), each one path of at most PROJECT_FILE_PATH_SIZE_LIMIT
//                        bytes and the cells of the panel's width. Nothing depends on the size of
//                        the tree: 10 us with 66 rows in view, for a thousand entries as for a
//                        million.
//   a toggle             one hash and one insert or remove. An insert into a full set packs it
//                        first, which moves at most SIDE_PANEL_TOGGLED_TEXT_SIZE_LIMIT bytes and
//                        inserts every path again (1 ms for SIDE_PANEL_TOGGLED_PATH_LIMIT paths),
//                        at most twice per derived rows; after that a full set refuses in
//                        O(path).
//   a key                O(1) and a bisection.
//
// Limits. A tree has at most SIDE_PANEL_ROW_LIMIT rows, which is more than an index at its limits
// can give: each row is 12 bytes, and the two lists of a tree reserve address space for that many
// and use memory for the rows there are (12 MB for a million; the list that is not shown is
// emptied when its rows are replaced). The set of toggled directories holds
// SIDE_PANEL_TOGGLED_PATH_LIMIT paths and SIDE_PANEL_TOGGLED_TEXT_SIZE_LIMIT bytes; when it is
// full, the paths that the rows shown last did not use (directories that are gone, or lie inside
// a collapsed one) are dropped, and when that makes no room the toggle is refused with a message
// in the status line. Indentation is
// SIDE_PANEL_INDENT_CELL_COUNT cells per level until it would take more than half of the cells of
// a row or leave fewer than SIDE_PANEL_NAME_CELL_MINIMUM for the name: rows deeper than that all
// start at the same cell, and the path in the status line tells them apart. A name that does not
// fit is cut and ends in "…". An index goes PROJECT_FILE_DEPTH_LIMIT directories deep and says
// "more entries not shown" below the deepest; a directory whose entries are in no index says why
// in a row of its own: "listing", "cannot be read" or "more entries not shown".

constexpr uint32_t SIDE_PANEL_ROW_LIMIT = 2 * PROJECT_FILE_ENTRY_LIMIT;
constexpr uint32_t SIDE_PANEL_TOGGLED_PATH_LIMIT = 1u << 16;
constexpr uint64_t SIDE_PANEL_TOGGLED_TEXT_SIZE_LIMIT = 4ull << 20;
// What one frame spends on deriving rows, counted in files: a file counts 1, a directory, which
// is looked up in the set by its path, SIDE_PANEL_DIRECTORY_COST and 1 more for every
// SIDE_PANEL_PATH_BYTES_PER_ENTRY bytes of its path.
constexpr uint32_t SIDE_PANEL_ROW_BUDGET = 1u << 18;
constexpr uint32_t SIDE_PANEL_DIRECTORY_COST = 4;
constexpr uint32_t SIDE_PANEL_PATH_BYTES_PER_ENTRY = 64;
constexpr uint32_t SIDE_PANEL_INDENT_CELL_COUNT = 2;
constexpr uint32_t SIDE_PANEL_NAME_CELL_MINIMUM = 8;
constexpr uint32_t SIDE_PANEL_DEPTH_LIMIT = PROJECT_FILE_DEPTH_LIMIT + 1;

enum struct SidePanelJobKind : uint8_t {
    First = JOB_KIND_SIDE_PANEL_FIRST,
};

struct SidePanelJobParameters {
    uint8_t unused;
};

struct SidePanelJobResult {
    uint8_t unused;
};

enum struct SidePanelTreeKind : uint8_t {
    Files,
    Changes,
    Count,
};

enum struct SidePanelRowKind : uint8_t {
    Item,          // a file or a directory of the tree
    Listing,       // below an expanded directory, or at the end of the tree: entries are still being listed
    Unreadable,    // below an expanded directory that cannot be read
    MoreEntries,   // behind the entries of a directory, or at the end of the tree: a limit left entries out
};

// 12 bytes. Rows stand in ascending order of item_index, an Item in front of the other rows that
// carry its number.
struct SidePanelRow {
    // An Item: its number in the source. Files: the entry in the ProjectFileIndex the rows were
    // derived from. Any other row: the number of the last item in front of it; the directory it
    // speaks about is the one of parent_row.
    uint32_t item_index;
    uint32_t parent_row;   // the row of the directory the row lies in; INVALID_INDEX at depth 0
    uint8_t depth;         // 0 for what lies in the project directory
    SidePanelRowKind kind;
    bool is_directory : 1;
    bool is_expanded : 1;
};

static_assert(sizeof(SidePanelRow) == 12);

struct SidePanelPath {
    uint32_t text_offset;   // in SidePanelPathSet.text
    uint16_t size;
    bool is_removed;
    // What SidePanelPathSet.use_stamp was, or was about to become, when rows last used the path
    // or it was inserted.
    uint64_t use_stamp;
};

// A set of paths relative to the project directory, found by the hash of their bytes and compared
// byte for byte. A zero-filled set holds nothing and refuses every insert.
struct SidePanelPathSet {
    HashIndex index;                // hash_bytes of a path -> its index in `paths`
    Array<SidePanelPath> paths;     // in the order of their text; removed ones stay until the set is packed
    Array<uint8_t> text;
    uint32_t path_count;            // paths that are not removed
    uint64_t use_stamp;             // incremented whenever rows derived from the set are complete
    uint64_t dropped_use_stamp;     // what use_stamp was when unused paths were dropped last
    // Incremented whenever a path joins or leaves the set.
    uint64_t change_count;
};

// O(path.size), and once per derived rows O(SIDE_PANEL_TOGGLED_TEXT_SIZE_LIMIT) to drop what the
// rows shown last did not use, when the set is full. False when it is still full then, or when
// `path` is longer than PROJECT_FILE_PATH_SIZE_LIMIT bytes.
bool side_panel_path_set_insert(SidePanelPathSet *set, String path);
// O(path.size). False when the set does not hold the path.
bool side_panel_path_set_remove(SidePanelPathSet *set, String path);
bool side_panel_path_set_contains(const SidePanelPathSet *set, String path);

// Names a row beyond the rows it was found in: by the path of its item, or for a row that is not
// an Item by the path of the directory it speaks about.
struct SidePanelRowReference {
    SidePanelRowKind kind;
    uint32_t path_size;
    uint8_t path[PROJECT_FILE_PATH_SIZE_LIMIT];
};

// One tree of one project.
struct SidePanelTree {
    bool is_created;
    // The directories that are not in the state they start in: for Files, which start collapsed,
    // the expanded ones; for Changes, which start expanded, the collapsed ones.
    SidePanelPathSet toggled;
    // Two lists: rows[shown_list] is drawn, the other one is being derived.
    Array<SidePanelRow> rows[2];
    uint32_t shown_list;
    // What the shown rows were derived from. Files: the index is held (project_files_lend_index);
    // null before the first rows are complete.
    const ProjectFileIndex *shown_index;
    uint64_t shown_generation;
    uint64_t shown_change_count;
    bool has_shown_rows;

    // Rows are being derived, from this source.
    bool is_deriving;
    const ProjectFileIndex *derived_index;   // held
    uint64_t derived_generation;
    uint64_t derived_change_count;
    uint32_t derived_next_item;
    // The directories that are open on the way down to derived_next_item, by depth; index 0 is
    // the project directory.
    uint32_t derived_open_items[SIDE_PANEL_DEPTH_LIMIT + 1];
    uint32_t derived_open_rows[SIDE_PANEL_DEPTH_LIMIT + 1];
    uint16_t derived_path_sizes[SIDE_PANEL_DEPTH_LIMIT + 1];
    uint32_t derived_open_count;
    uint8_t derived_path[PROJECT_FILE_PATH_SIZE_LIMIT];
    // The shown rows end before the index does, at SIDE_PANEL_ROW_LIMIT or at an entry that is
    // not what the contract of the index says; said once in the status line.
    bool is_row_limit_reported;

    double scroll_y;            // pixels scrolled out at the top
    // INVALID_INDEX while no row is selected. `selected` finds the row again in new rows.
    uint32_t selected_row;
    SidePanelRowReference selected;
    bool should_show_selected_row;   // the next draw scrolls it into view
    // A row that the next draw brings to the middle of the list unless it is in view;
    // INVALID_INDEX for none.
    uint32_t row_to_show;
    // A row that the next complete rows put at the top of the list, `top_offset` pixels scrolled
    // out: what the session restored, or what was at the top when rows were given up.
    bool has_top;
    SidePanelRowReference top;
    float top_offset;
};

struct SidePanel {
    bool is_created;   // false in the zero-filled state
    SidePanelTreeKind shown_tree;
    SidePanelTree trees[(uint32_t)SidePanelTreeKind::Count];
    uint32_t row_budget;   // SIDE_PANEL_ROW_BUDGET unless a test changes it

    // The hash of the path of the active tab's file; 0 when it has none inside the project. When
    // it changes, the files tree expands and scrolls to the row of the file, as soon as an index
    // holds it and unless the user scrolled or moved the selected row meanwhile.
    uint64_t active_path_hash;
    bool should_show_active_file;
    bool is_view_restored;   // side_panel_restore_session_text ran and no update since
    // The entry of that file in the index of the shown rows of the files tree, which has
    // active_item_generation; INVALID_INDEX when it has none.
    uint32_t active_item;
    uint64_t active_item_generation;

    uint32_t page_row_count;        // rows that fit into the list as it was drawn last
    // The row under the pointer whose path the status line was given: the hash of the path and of
    // the message it became; both 0 while there is none.
    uint64_t hover_path_hash;
    uint64_t hover_message_hash;
    uint64_t derive_step_count;     // steps of deriving rows so far, for tests and measurements
};

// The rows that are drawn for `kind`, for tests and measurements. Valid until the next update.
const SidePanelRow *side_panel_rows(const App *app, uint32_t project_index, SidePanelTreeKind kind, uint32_t *row_count);
// The path of a row relative to the project directory: of its item, or for a row that is not an
// Item of the directory it speaks about (empty for the project directory). False when
// `path_capacity` is too small; PROJECT_FILE_PATH_SIZE_LIMIT always holds it. O(depth + size).
bool side_panel_row_path(const App *app, uint32_t project_index, SidePanelTreeKind kind, uint32_t row_index, uint8_t *path,
                         uint64_t path_capacity, uint64_t *path_size);
// True while the rows of the shown tree of the project are not derived from what is current.
bool side_panel_is_deriving(const App *app, uint32_t project_index);
// How many times the panels of all projects hold `index` at this moment
// (project_files_lend_index): a files tree holds the index of the rows it shows and the index of
// the rows it derives. For whoever counts the holders of the pool. O(APP_PROJECT_LIMIT).
uint32_t side_panel_index_hold_count(const App *app, const ProjectFileIndex *index);

// PLACES FOR WHAT NEEDS project_git: the changed files of a project. Each does nothing yet.
//
// How the file or directory `relative_path` of the project differs from the base, for the color
// of its name in the files tree: a file that is added or untracked draws in
// ThemeColor::DiffAddedMarker, a modified one in DiffModifiedMarker, and a directory that
// contains changed files carries a mark in DiffModifiedMarker behind its name. Called once per
// row in view and frame, so it must cost O(path) at most.
struct SidePanelChange {
    bool is_changed;            // the name is drawn in `color`
    ThemeColor color;
    bool has_changed_files;     // a directory with changed files below it
};
SidePanelChange side_panel_file_change(const App *app, uint32_t project_index, String relative_path);
// The number of changed files for the label of the Changes button; false while it is not known,
// and the button then says "Changes".
bool side_panel_changed_file_count(const App *app, uint32_t project_index, uint64_t *count);
// The changes tree, SidePanel.trees[Changes], is not created, and in its place the panel shows
// one dim line: "changed files are not available yet". It is to be built as the files tree is:
// rows derived in steps from the list of changed files and from `toggled` (there the collapsed
// directories), kept by path across lists, and drawn as the rows of the files tree are, with the
// kind of change as the marker in front of the name and a chain of directories that hold nothing
// else as one row. Its session lines are `changes.selected`, `changes.top`, `changes.collapsed`.

// For the session: side_panel_append_session_text and side_panel_restore_session_text, which
// app/session.h declares. The text of a project is lines of the format of app/key_value.h:
//     tree = changes               when the changes tree is the one shown
//     files.selected = <path>
//     files.top = <path>           the row at the top of the list
//     files.expanded = <path>      one line per expanded directory: first those whose rows are shown,
//                                  then the others, as many whole lines as the text has room for
//                                  (SESSION_PART_TEXT_SIZE_LIMIT, about 400 paths of 20 bytes);
//                                  the directories that are left out come back collapsed
// A panel that shows the files tree with nothing expanded, selected or scrolled has no text, and
// a text that was restored is appended as it was until something changes, so that the session
// sees no change where there is none. A path is relative to the project directory and written
// with every byte that is not printable ASCII, every '%' and every space as "%XX", so that any
// file name fits on a line. Appending is
// O(SIDE_PANEL_TOGGLED_PATH_LIMIT + what is written). Restoring takes every line it understands
// and passes over the others, O(text.size); the rows a text names are looked for when the first
// index is there, and a panel that was restored does not go to the active tab's file at its
// first update: it shows what the session had. An ignored directory comes back collapsed: its
// entries are listed when the user asks for them, by expanding it.

// As project_files_create and project_files_destroy (app/project_files.h). Create reserves the
// address space of the files tree: 48 MB for the rows and 8 MB for the set, of which only what the
// project needs is touched.
void side_panel_create(App *app, uint32_t project_index);
void side_panel_destroy(App *app, uint32_t project_index);
// As the functions of the same names in app/project_files.h.
void side_panel_update(App *app);
void side_panel_execute_job(Job *job);
void side_panel_handle_job(App *app, uint32_t job_index);
// A KeyPress, TextInput or TextComposition, before the core looks at it. True when the part took
// it, which it does only while App.focus is Focus::SidePanel.
bool side_panel_handle_key(App *app, const PlatformEvent *event);
// ShowFiles and ShowChanges: shows the panel and that tree and gives the panel the keyboard
// focus. False when the command is not carried out: no project is open.
bool side_panel_handle_command(App *app, Command command);
// Draws the trees of the active project into `rectangle`, the inside of the panel; the clip is
// set to it. Not called while the panel is hidden or no project is open. Controls are made with
// the functions of app/ui.h and App.ui; what a press does is done here, during the draw.
void side_panel_draw(App *app, Rectangle rectangle);
