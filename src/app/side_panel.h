#pragma once

#include "app/app_document.h"
#include "app/command.h"
#include "app/job_kind.h"
#include "app/project_files.h"
#include "app/project_git.h"
#include "app/theme.h"
#include "base/base.h"
#include "base/memory.h"
#include "base/string.h"
#include "git/git_file.h"
#include "platform/platform.h"
#include "render/draw.h"

struct App;
struct Job;

// The side panel shows one of two trees of the active project: its files (Project.files) or its
// changed files (project_git_changed_files), and has the keyboard focus while the user moves
// through a tree.
//
//     | Files     | Changes 12 |      two buttons; the tree that is shown has the active one, and
//     | ▾ src/               ▪ |      Changes says how many changed files the list holds
//     |   ▸ app/             ▪ |      a directory: its marker tells whether it is expanded, and
//     |   main.cpp             |      the mark behind its name that changed files lie below it
//     | ▸ tests/               |      the row of the active tab's file: accent bar, bold name
//     | CMakeLists.txt         |      a changed file: its name in the color of its change
//
//     | Files     | Changes 12 |
//     | [    base: HEAD      ] |      the base, a button that opens the base picker
//     | ! README.md            |      a changed file: "+" added, "?" untracked, "~" modified,
//     | ▾ src/app/             |      "-" removed, "!" conflicted, in the color of the change
//     |   ~ side_panel.cpp     |      directories that hold nothing but one directory share a row
//     |   ~ ui.cpp unverified  |      modified by its stat() values, but not read (a limit)
//
// The core owns the panel's place: whether it is shown (App.is_side_panel_visible, Command+B), its
// width (App.side_panel_cell_count, the divider), its background and its border. This part draws
// inside the rectangle it gets.
//
// State: SidePanel, one per project (Project.side_panel). Only this part writes it. Of the core's
// state it writes App.focus (to Focus::SidePanel and back to Focus::EditorArea) and
// App.is_side_panel_focus_from_press, sets App.is_side_panel_visible when ShowFiles or ShowChanges
// find the panel hidden, writes the path under the pointer to the status line, and opens files
// through tab_open and changed files through project_git_open_changed_file. It requests ignored
// directories from project_files when the user expands them, defers Command::ChooseBase when the
// base button is pressed, and calls session_request_write when what the session keeps of it
// changed without an event of the user: when it went to the active tab's file, and when rows of
// another source took the place of the shown ones and the text it keeps is not the one of the last
// such time (told by a hash of the text, at the cost of side_panel_append_session_text), so that
// an index that changes many times a second does not push the write of the session off. Of the
// session it reads nothing but session_restored_active_tab, to tell the tab the session left
// active from one that the command line or the user chose.
//
// Pointer. A press on a row selects it and gives the panel the keyboard focus, so that Up and Down
// go on from that row: on a directory row it expands or collapses the directory, on a file row it
// shows the file, in the tab the file has or else in the preview tab of the project
// (app/project.h), and a double press opens the file, which keeps that tab. A changed file that
// is removed opens as project_git opens it, as ghost rows; an untracked directory that the list
// holds as a whole is no file, and the status line says so. The focus that a press gave the
// panel follows the pointer: it goes back to the editor area as soon as the pointer is not over
// the panel (AppLayout.side_panel) while the left button is not held, so when the pointer leaves
// the panel or the window, and at once when it has left by the time the press is applied. The
// focus that ShowFiles or ShowChanges gave the panel stays wherever the pointer is, until a press
// in the panel. While the pointer is over a row the status line shows the path of the row,
// relative to the project directory, and for a changed file what its marker means, unless it
// shows a warning or an error.
//
// Keys, while the panel has the focus (Focus::SidePanel), each without a modifier: Up and Down
// move the selected row, PageUp and PageDown by one row less than fit, Home and End to the ends; Right
// expands a directory or goes to its first row; Left collapses it or goes to the row of its
// directory; Return opens a file (its tab is kept, and the focus goes to the editor area) or
// toggles a directory; Escape gives the focus back to the editor area. Every other key is left to
// the key table, and text is dropped. The selected row is scrolled into view whenever a key moved
// it. A key that moved the selected row to the row of a file shows the file as a press on the row
// does, in the tab it has or else in the preview tab, and the focus stays with the panel; a row
// of anything else shows nothing. While a key is held the rows only move, and the file of the row
// at which the key comes to rest is shown SIDE_PANEL_KEY_REST_NANOSECONDS after the last move, so
// that a held key loads no file for every row it passes. While the panel has the focus, the list
// has a border in the accent color and so has the selected row, and a tree that has rows has a
// selected one: the first, when none was selected.
//
// How it is built. A tree is a list of rows, SidePanelRow, derived from a source and from the set
// of directories the user toggled, which is kept by path so that it outlives every source. Files:
// the source is the ProjectFileIndex of the project, the set holds the expanded directories.
// Changes: the source is the list of changed files that project_git shows, the set holds the
// collapsed directories, so that a directory that appears is expanded. The rows are derived anew
// whenever the generation of the source or the change count of the set differs from what the
// shown rows were derived from: in steps, one per frame and each within SidePanel.row_budget, into
// a second list that takes the place of the shown one when it is complete. Until then the shown
// rows stay as they are, with their source: the panel holds the index or the list they came from
// (project_files_lend_index, project_git_lend_changed_list) and gives it back when the next rows
// are complete, so a source that is replaced in every frame neither empties the tree nor keeps
// it from being drawn. A new source that arrives while rows are derived waits for them to be
// complete; a toggle starts over. When rows take the place of others, the row at the top of the
// list stays where it is (found again by its path), and so does the selected row. A tree that is
// not the shown one of the shown panel of the active project derives nothing and gives up rows
// that are out of date, with what they hold.
//
// The order of the rows is one for both trees, so that a file stands in the changes tree where
// it stands in the files tree. It is the order of a ProjectFileIndex (app/project_files.h): in
// every directory the directories first and the files behind them, each group by its names
// without regard to the case of ASCII letters, a name in front of a longer one that begins with
// it, and names that differ in nothing else by their bytes. The rows of the files tree stand as
// their items do; the list of changed files is in the order of the bytes of its paths, and its
// rows are sorted. In both trees the row of a path is found by bisection, and each row knows the
// row of its directory. Drawing takes the rows in view from ui_list_layout.
//
// The changes tree. The changed files below a directory follow one another in the list, and a
// directory is found where the next path has a "/". What a directory holds is collected in the
// order of the list, sorted into the order of the rows, and given its rows; a directory among
// them that is expanded is done in the same way before the row behind it. The row of a directory
// stands for the longest path that all changed files below it begin with and that ends where a
// directory does, so a chain of directories that hold nothing else is one row ("src/app/"). Such
// a row is collapsed when the set holds any directory of its chain: collapsing puts in the path
// of the whole chain, expanding takes out every directory of it, and a chain that grows or parts
// in a later list stays as the user left it. A directory whose path is longer than
// PROJECT_FILE_PATH_SIZE_LIMIT, or that lies deeper than SIDE_PANEL_DEPTH_LIMIT, is no row: the
// files below it are rows of the last directory above that is one, with the rest of their paths
// as names, which says where they are, and in the order of those paths name by name. An
// untracked directory that the list holds as a whole is a row like a file, with a "/" behind its
// name, and stands among the directories. A file of the base in whose place a directory is now
// has its row among the files, and the directory its own.
//
// What stands in the list of the changes tree in place of rows, in a dim line: "looking for a
// repository", "no repository", "the repository cannot be read", "no base to compare with",
// "listing changed files" before the first list, "no changed files"; and behind the rows of a
// list that ends at a limit of git/git_changed_files.h, in a row, "more changed files not
// shown". The base button stands above the list whenever the repository is open.
//
// Worst cases, per frame, on the main loop thread (the times are those of the optimized build on
// the machine the part was written on; tests/test_app_side_panel_numbers.cpp and
// tests/test_app_side_panel_changes_limits.cpp print them):
//   side_panel_update    O(APP_PROJECT_LIMIT) when nothing changed (25 ns for one project).
//                        Deriving rows: one step a frame, which takes row_budget and at most
//                        SIDE_PANEL_ROW_COST_LIMIT more. Files: a file is O(1) and a
//                        directory is one hash of its path, at most PROJECT_FILE_PATH_SIZE_LIMIT
//                        bytes, and one look into the set, both counted by the budget; a
//                        collapsed directory is one entry however much lies below it. Changes: a
//                        changed file is one search of its name for a "/", and a directory is
//                        the search for the end of its files, in steps that double and a
//                        bisection between the last two (O(log2(files below it)) comparisons of
//                        one name), one comparison of the paths of its first and last file, and
//                        one look into the set per directory of its chain when the set holds
//                        anything. Sorting the n things a directory holds is a merge sort that
//                        passes over runs that are in order: n - 1 comparisons when the list has
//                        the names in the order of the rows, as it has names without capital
//                        letters, and O(n log2 n) at worst. A comparison is one of two numbers
//                        (SidePanelChild.order_key) and reads the two names only when they agree
//                        in the seven bytes behind what all names of the directory begin with
//                        and one of them has a capital letter, or is a directory's and goes on
//                        with a byte in front of "/", or is longer than 256 bytes. Every step,
//                        look, comparison, thing moved and 64 bytes read are counted by the
//                        budget, and a collapsed directory is one row however much lies below
//                        it. A step takes 0.5 to 1.4 ms, whatever the entries are; an index of a
//                        million entries with every directory expanded has its rows after 5
//                        steps, a directory of 100 thousand files after one, a list of 100
//                        thousand changed files after 3, one of a million in a million and a
//                        half directories (2 million rows) after 58. The worst list for the sort
//                        is one directory of names that differ in the case of their letters
//                        first and stand in the order of the rows as far from the order of the
//                        list as can be: 2^18 of them have their rows after 390 steps, a million
//                        after 1,740, half a minute of frames during which the rows of the list
//                        before stay, and a step of the last merges, whose names lie anywhere in
//                        56 MB, takes up to 2.7 ms. Rows taking the place of others: three paths
//                        and three searches (project_file_index_find and a bisection of the rows,
//                        or a bisection of the rows by their paths), and when the selected row or
//                        the row at the top is gone, a path and a search for each row behind it
//                        until one is found, at most SIDE_PANEL_FOLLOWING_ROW_LIMIT: 1.5 ms when
//                        both look in vain among changed files with paths of 2 kilobytes
//                        (tests/test_app_side_panel_work.cpp prints it). Showing the active
//                        tab's file: one project_file_index_find and one insert into the set per
//                        directory above it, at most PROJECT_FILE_DEPTH_LIMIT.
//   side_panel_draw      O(rows in view), each one path of at most PROJECT_FILE_PATH_SIZE_LIMIT
//                        bytes (GIT_PATH_SIZE_LIMIT for a changed file) and the cells of the
//                        panel's width. Nothing depends on the size of the tree: 11 us with 66
//                        rows in view, for a thousand entries as for a million, and 12 us for
//                        the changes tree. The files tree asks side_panel_file_change once per
//                        row in view, see there: 25 us for 66 rows when every one of a million
//                        files is changed, 0.17 ms when each row has a path of 2 KB with a
//                        hundred directories above it in a list that holds untracked directories.
//   a toggle             one hash and one insert or remove; expanding a row of the changes tree
//                        one remove per directory of its chain. An insert into a full set packs
//                        it first, which moves at most SIDE_PANEL_TOGGLED_TEXT_SIZE_LIMIT bytes
//                        and inserts every path again (1 ms for SIDE_PANEL_TOGGLED_PATH_LIMIT
//                        paths), at most twice per derived rows; after that a full set refuses
//                        in O(path).
//   a key                O(1) and a bisection. Return on a changed file whose rows are older
//                        than the list that is shown: one bisection of that list by its path.
//                        A key that shows a file costs what the press on its row costs: a few
//                        system calls, and the job that loads a file no tab has yet.
//
// What happens to a row that is gone. When rows take the place of others and the selected row is
// in them no more, the row that stood behind it is the selected one: the first that is still
// there of as many as fit into the list, at most SIDE_PANEL_FOLLOWING_ROW_LIMIT, and when none of
// them is, the row at its number (the last row, when there are fewer), so that the keys go on
// where they were. When the row at the top of the list is gone, the first row behind it that is
// still there stays where it is drawn, found in the same way, and when none is, the list stays
// scrolled as far as it was. An index that its build left incomplete may get the row yet: until
// a complete one has taken its place, the row at its number is the selected one and the row is
// looked for by its path in the rows of every index that follows. A changed file whose path is
// longer than PROJECT_FILE_PATH_SIZE_LIMIT has no path to be found by, and the row at its number
// follows it. A press on a row whose file is gone, or is a directory by now, shows the tab the
// file has, since its document may be all that is left of it; when it has none, the press opens
// nothing, and the status line says why. A symbolic link is a file row: a press opens the file
// it leads to, wherever that is, and one that leads to a directory or nowhere opens nothing
// ("cannot open <path>: it is a symbolic link to a directory").
//
// Limits. A tree has at most SIDE_PANEL_ROW_LIMIT rows. That is more than an index at its limits
// can give; a list of changed files at its limit (GIT_CHANGED_FILE_LIMIT) can need more, five
// rows for every two files when each file has two directories of its own, and then the rows end
// at the limit and the status line says once that not all changed files are shown. Each row is
// 12 bytes, and the two lists of a tree reserve address space for that many and use memory for
// the rows there are (12 MB for a million; the list that is not shown is emptied when its rows
// are replaced). While the rows of the changes tree are derived, what the open directories hold
// takes 16 bytes per changed file, and as much again while a merge runs (32 MB for a list at its
// limit, given back when the rows are complete). The set of toggled directories holds
// SIDE_PANEL_TOGGLED_PATH_LIMIT paths and SIDE_PANEL_TOGGLED_TEXT_SIZE_LIMIT bytes; when it is
// full, the paths that the rows shown last did not use (directories that are gone, or lie inside
// a collapsed one) are dropped without a word, so that such a directory is as it starts when it
// is next seen, and when that makes no room the toggle is refused with a message in the status
// line ("cannot expand <path>: too many directories are expanded; collapse one first"), and so
// is going to the active tab's file ("cannot show <path> in the side panel: …"). Every path of
// the set is one press of the user or a directory above a file the panel went to.
//
// Indentation is SIDE_PANEL_INDENT_CELL_COUNT cells per level until it would take more than half
// of the cells of a row or leave fewer than SIDE_PANEL_NAME_CELL_MINIMUM for the name: rows
// deeper than that all start at the same cell, and the path in the status line tells them
// apart. A name that does not fit is cut and ends in "…"; a note or a mark behind a name is left
// out when it does not fit.
//
// An index goes PROJECT_FILE_DEPTH_LIMIT directories deep and says "more entries not shown" below
// the deepest; a directory whose entries are in no index says why in a row of its own: "listing",
// "cannot be read" or "more entries not shown". The Changes button keeps the room its number
// needs: in a narrow panel the Files button gives up what it has beyond its label.

constexpr uint32_t SIDE_PANEL_ROW_LIMIT = 2 * PROJECT_FILE_ENTRY_LIMIT;
constexpr uint32_t SIDE_PANEL_TOGGLED_PATH_LIMIT = 1u << 16;
constexpr uint64_t SIDE_PANEL_TOGGLED_TEXT_SIZE_LIMIT = 4ull << 20;
// What one frame spends on deriving rows, counted in files of an index: such a file counts 1, a
// directory, which is looked up in the set by its path, SIDE_PANEL_DIRECTORY_COST and 1 more for
// every SIDE_PANEL_PATH_BYTES_PER_ENTRY bytes of its path. A row of the changes tree counts
// SIDE_PANEL_CHANGED_FILE_COST, since its path is read, and 1 more for every
// SIDE_PANEL_PATH_BYTES_PER_ENTRY bytes of its name; a directory of it besides that 1 for every
// step of the search for its end, SIDE_PANEL_DIRECTORY_COST for every look into the set, and 1
// for every SIDE_PANEL_PATH_BYTES_PER_ENTRY bytes compared or hashed. Sorting what a directory of
// the changes tree holds counts 1 for every comparison and for every thing a merge moves, and
// SIDE_PANEL_NAME_COMPARISON_COST more for a comparison that reads two names, which lie anywhere
// in the list.
constexpr uint32_t SIDE_PANEL_ROW_BUDGET = 1u << 18;
constexpr uint32_t SIDE_PANEL_DIRECTORY_COST = 4;
constexpr uint32_t SIDE_PANEL_CHANGED_FILE_COST = 4;
constexpr uint32_t SIDE_PANEL_NAME_COMPARISON_COST = 20;
constexpr uint32_t SIDE_PANEL_PATH_BYTES_PER_ENTRY = 64;
// The most one row costs, which is the most a step takes beyond its budget: the row that uses the
// budget up is finished. It is the row of a chain of directories of the changes tree with names
// of one byte, each of which is looked up in the set by its whole path, and the search for where
// the names below it part.
constexpr uint32_t SIDE_PANEL_ROW_COST_LIMIT =
    1 + (PROJECT_FILE_PATH_SIZE_LIMIT / 2) * SIDE_PANEL_DIRECTORY_COST +
    (PROJECT_FILE_PATH_SIZE_LIMIT + 1 + (PROJECT_FILE_PATH_SIZE_LIMIT / 2) * (PROJECT_FILE_PATH_SIZE_LIMIT / 2 + 1)) /
        SIDE_PANEL_PATH_BYTES_PER_ENTRY +
    1 + GIT_PATH_SIZE_LIMIT / SIDE_PANEL_PATH_BYTES_PER_ENTRY;
constexpr uint32_t SIDE_PANEL_INDENT_CELL_COUNT = 2;
constexpr uint32_t SIDE_PANEL_NAME_CELL_MINIMUM = 8;
constexpr uint32_t SIDE_PANEL_DEPTH_LIMIT = PROJECT_FILE_DEPTH_LIMIT + 1;
// When the row at the top of the list or the selected row is gone from new rows, this many rows
// behind it at most are looked for in its place.
constexpr uint32_t SIDE_PANEL_FOLLOWING_ROW_LIMIT = 32;
// How long the selected row has rested when the file is shown that a held key moved it to: longer
// than the keys of a keyboard repeat at the rate the system starts with (90 ms).
constexpr uint64_t SIDE_PANEL_KEY_REST_NANOSECONDS = 150000000;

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

// 12 bytes. The rows of the files tree stand in ascending order of item_index, an Item in front
// of the other rows that carry its number; those of the changes tree stand in the order of the
// rows (see "The order of the rows"), which is not that of the list.
struct SidePanelRow {
    // An Item: its number in the source. Files: the entry in the ProjectFileIndex the rows were
    // derived from. Changes: the changed file in the list the rows were derived from, and for a
    // directory the changed file below it that the list has first. Any other row: Files: the
    // number of the last item in front of it; Changes: the last changed file of the list. The
    // directory such a row speaks about is the one of parent_row.
    uint32_t item_index;
    uint32_t parent_row;   // the row of the directory the row lies in; INVALID_INDEX at depth 0
    // Changes, a directory: the size of its path relative to the project directory, which is the
    // start of the path of every changed file below it. 0 in every other row.
    uint16_t path_size;
    uint8_t depth;         // 0 for what lies in the project directory
    SidePanelRowKind kind : 2;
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
// an Item by the path of the directory it speaks about. Changes: a file and a directory can have
// one path (a file of the base with a directory in its place), and is_directory says which is
// meant; the other one is taken when the one meant is gone.
struct SidePanelRowReference {
    SidePanelRowKind kind;
    bool is_directory;
    uint32_t path_size;
    uint8_t path[PROJECT_FILE_PATH_SIZE_LIMIT];
};

// Changes, while rows are derived: one thing an open directory holds, which becomes a row.
struct SidePanelChild {
    uint32_t first_item;   // the changed file, or of a directory the first one below it in the list
    uint32_t end_item;     // one behind the last changed file below it
    // What decides the order of most rows without a look at a path: bit 63 is clear for a
    // directory, and bits 62 to 7 are the seven bytes of the name, with ASCII letters in lower
    // case, behind what all names of the directory begin with. Names that agree in all of that
    // are compared, unless bit 1 is clear for both: then they stand as the list has them. Bit 0:
    // the row is that of a directory.
    uint64_t order_key;
};

// What deriving the rows of the changes tree does next for the deepest open directory.
enum struct SidePanelDeriveStep : uint8_t {
    Collect,    // finds what the directory holds, in the order of the list
    Sort,       // brings that into the order of the rows: looks for the next two runs to merge
    Merge,      // merges two runs into derived_merged
    CopyBack,   // and puts the result where the runs stood
    Emit,       // makes the rows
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
    // null before the first rows are complete. Changes: the list is held
    // (project_git_lend_changed_list); null while the rows are those of no list.
    const ProjectFileIndex *shown_index;
    const ProjectGitChangedList *shown_changes;
    uint64_t shown_generation;
    uint64_t shown_change_count;
    bool has_shown_rows;

    // Rows are being derived, from this source.
    bool is_deriving;
    const ProjectFileIndex *derived_index;   // held
    const ProjectGitChangedList *derived_changes;   // held
    uint64_t derived_generation;
    uint64_t derived_change_count;
    uint32_t derived_next_item;
    // The directories that are open on the way down to derived_next_item, by depth; index 0 is
    // the project directory. Files: the entry of each and the size of its path in derived_path.
    // Changes: where in derived_children the things it holds begin, one behind the last changed
    // file below each, where in a path relative to the project directory the names of what lies
    // in it begin, and which of its things gets the next row.
    uint32_t derived_open_items[SIDE_PANEL_DEPTH_LIMIT + 1];
    uint32_t derived_open_end_items[SIDE_PANEL_DEPTH_LIMIT + 1];
    uint32_t derived_open_rows[SIDE_PANEL_DEPTH_LIMIT + 1];
    uint16_t derived_path_sizes[SIDE_PANEL_DEPTH_LIMIT + 1];
    uint32_t derived_next_children[SIDE_PANEL_DEPTH_LIMIT + 1];
    uint32_t derived_open_count;
    uint8_t derived_path[PROJECT_FILE_PATH_SIZE_LIMIT];
    // Changes: what the open directories hold, the things of each behind those of the one above
    // it; never more than the list has changed files and SIDE_PANEL_DEPTH_LIMIT + 1, since all
    // that a deeper directory holds lies in one thing of the directory above. derived_merged is
    // the room of a merge. Both are empty while no rows are derived.
    Array<SidePanelChild> derived_children;
    Array<SidePanelChild> derived_merged;
    SidePanelDeriveStep derived_step;
    // Collect: where in their paths the names of the deepest open directory part; the keys of
    // its things begin there.
    uint32_t derived_key_offset;
    // Sort, Merge, CopyBack: the size of the runs that are merged, where among the things of the
    // directory the two runs begin, the next thing of each run, and how much was put back.
    uint32_t derived_sort_width;
    uint32_t derived_sort_position;
    uint32_t derived_sort_left;
    uint32_t derived_sort_right;
    uint32_t derived_sort_copied;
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

    // The path of the active tab's file; empty when it has none inside the project. When it
    // changes, the files tree expands and scrolls to the row of the file, as soon as an index
    // holds it and unless the user scrolled or moved the selected row meanwhile. A file that a
    // press on a row of the files tree or a key that moved the selected row there showed moves
    // nothing: that row stays the selected one.
    uint8_t active_path[APP_PATH_SIZE_LIMIT];
    uint32_t active_path_size;
    bool should_show_active_file;
    // The hash of the text the session keeps, as it was when rows of another source were last shown.
    uint64_t session_text_hash;
    bool has_session_text_hash;
    bool is_view_restored;   // side_panel_restore_session_text ran and no update since
    // Tabs of the session still waited to be opened at the last update: the tab the session
    // leaves active while it opens its tabs over several frames is not gone to either.
    bool was_session_restoring;
    // The entry of that file in the index of the shown rows of the files tree, which has
    // active_item_generation; INVALID_INDEX when it has none.
    uint32_t active_item;
    uint64_t active_item_generation;

    // ProjectGitChangedFiles.generation as the last update of the shown panel saw it: another one
    // is a frame, which draws the colors and marks of the files tree and the Changes button anew.
    uint64_t seen_changes_generation;

    uint32_t page_row_count;        // rows that fit into the list as it was drawn last
    // When the file of the selected row is shown because a held key moved the row there
    // (app_time_nanoseconds); 0 while none waits.
    uint64_t key_rest_time_nanoseconds;
    // The row under the pointer whose path the status line was given: StatusLine.message_sequence
    // of that message, 0 while there is none, and which row of which rows it is.
    uint32_t hover_message_sequence;
    uint32_t hover_row;
    SidePanelTreeKind hover_tree;
    uint64_t hover_generation;
    uint64_t hover_change_count;
    // For tests and measurements: the steps of deriving rows so far, what they took from their
    // budgets (the step that uses its budget up takes the whole cost of its last thing), the
    // rows the draws read, and the rows that were looked for in place of a row that was gone.
    uint64_t derive_step_count;
    uint64_t derive_work_count;
    uint64_t drawn_row_count;
    uint64_t following_row_count;
};

// The rows that are drawn for `kind`, for tests and measurements. Valid until the next update.
const SidePanelRow *side_panel_rows(const App *app, uint32_t project_index, SidePanelTreeKind kind, uint32_t *row_count);
// The path of a row relative to the project directory: of its item, or for a row that is not an
// Item of the directory it speaks about (empty for the project directory, and for such a row of
// the changes tree). False when `path_capacity` is too small; PROJECT_FILE_PATH_SIZE_LIMIT always
// holds it for the files tree and for a directory, GIT_PATH_SIZE_LIMIT for a changed file.
// O(depth + size).
bool side_panel_row_path(const App *app, uint32_t project_index, SidePanelTreeKind kind, uint32_t row_index, uint8_t *path,
                         uint64_t path_capacity, uint64_t *path_size);
// True while the rows of the shown tree of the project are not derived from what is current.
bool side_panel_is_deriving(const App *app, uint32_t project_index);
// How many times the panels of all projects hold `index` at this moment
// (project_files_lend_index): a files tree holds the index of the rows it shows and the index of
// the rows it derives. For whoever counts the holders of the pool. O(APP_PROJECT_LIMIT).
uint32_t side_panel_index_hold_count(const App *app, const ProjectFileIndex *index);

// How the file or directory `relative_path` of the project differs from the base, for its row in
// the files tree: the name of a file that is added or untracked draws in
// ThemeColor::DiffAddedMarker, of a modified one in DiffModifiedMarker, of a conflicted one in
// ErrorText (and of a removed one, should an index still hold it, in DiffRemovedMarker), and a
// directory that contains changed files carries a mark in DiffModifiedMarker behind its name. A
// directory that is untracked as a whole draws as an added file does, and so does everything
// below it. A changed file that an ignore rule matches is drawn as changed, not dim.
//
// Asked once per row in view and frame and never kept, also not for a directory: the answer is
// project_git_path_state of the list of changed files that is shown at that moment, which is two
// bisections of the list and, when the list holds untracked directories, one more per directory
// above the path: 0.2 us for a path in a list of a million changed files, 2.5 us for a path of
// 2 KB below a hundred directories in a list of 100 thousand that share them. So a mark is
// current in every frame without anything to keep current, and a new list is a frame:
// project_git asks for one when it shows a list, and side_panel_update when the generation it
// saw last differs. `scratch` holds the path in git's spelling during the call.
struct SidePanelChange {
    bool is_changed;            // the name is drawn in `color`: the text color of its kind of change
    ThemeColor color;
    bool has_changed_files;     // a directory with changed files below it
};
SidePanelChange side_panel_file_change(const App *app, uint32_t project_index, String relative_path, Arena *scratch);
// The number of changed files for the label of the Changes button; false while no list is shown,
// and the button then says "Changes". O(1).
bool side_panel_changed_file_count(const App *app, uint32_t project_index, uint64_t *count);

// For the session: side_panel_append_session_text and side_panel_restore_session_text, which
// app/session.h declares. The text of a project is lines of the format of app/key_value.h:
//     tree = changes                 when the changes tree is the one shown
//     files.selected = <path>        the selected row of each tree
//     files.top = <path>             the row at the top of its list
//     changes.selected = <path>      the row of a directory of the changes tree with a "/" behind
//     changes.top = <path>           its path, which tells it from a file of the base at that path
//     files.expanded = <path>        one line per directory of each set, the lines of the tree
//     changes.collapsed = <path>     that is shown first, and of each set first the directories
//                                    whose rows are shown, then the others: as many whole lines
//                                    as the text has room for (SESSION_PART_TEXT_SIZE_LIMIT, about
//                                    400 paths of 20 bytes). A directory that is left out comes
//                                    back as it starts: collapsed in the files tree, expanded in
//                                    the changes tree.
// A panel that shows the files tree with nothing toggled, selected or scrolled in either tree has
// no text, and a text that was restored is appended as it was until something changes, so that
// the session sees no change where there is none. A path is relative to the project directory and
// written with every byte that is not printable ASCII, every '%' and every space as "%XX", so
// that any file name fits on a line; a row whose path is longer than PROJECT_FILE_PATH_SIZE_LIMIT
// (a changed file can have one) is not kept. Appending is O(SIDE_PANEL_TOGGLED_PATH_LIMIT + what
// is written). Restoring takes every line it understands and passes over the others,
// O(text.size); the rows a text names are looked for in the first rows of their tree, and in
// those that follow until an index is complete (the first index of a large project is not), and
// a panel that was restored shows what the session had: it does not go to the tab the session
// leaves active, also not when the session opens its tabs over several frames, but it does go
// to a file that the command line names, also when that file is the one the session left active
// (to see that, the paths of the command line are resolved once, at most APP_ARGUMENT_PATH_LIMIT
// of them). An ignored directory comes back collapsed: its entries are listed when the user asks
// for them, by expanding it.

// As project_files_create and project_files_destroy (app/project_files.h). Create reserves the
// address space of both trees, for each 48 MB for the rows and 8 MB for the set, and 32 MB for
// sorting the rows of the changes tree, of which only what the project needs is touched. Destroy
// gives back the index and the lists the trees hold, so it runs while project_files and
// project_git of the project still exist.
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
// Gives the focus that a press gave the panel back to the editor area when the pointer is over
// the panel no more (Pointer, above). The core calls it while a frame is drawn, behind
// side_panel_draw and only when AppLayout.side_panel is where that frame leaves the panel.
void side_panel_follow_pointer(App *app);
