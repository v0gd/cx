#pragma once

#include "app/side_panel.h"

// What the files of side_panel share.

// Whether rows that are being derived find `path` in the set, which marks it as used by them.
// O(path.size).
bool side_panel_path_set_use(SidePanelPathSet *set, String path);

const Array<SidePanelRow> *side_panel_tree_shown_rows(const SidePanelTree *tree);
// The first of `rows` whose item_index is not below `item_index`. O(log2(rows)).
uint32_t side_panel_rows_lower_bound(const Array<SidePanelRow> *rows, uint32_t item_index);
// False at SIDE_PANEL_ROW_LIMIT.
bool side_panel_rows_append(Array<SidePanelRow> *rows, SidePanelRow row);

// "cannot expand src/app: too many directories are expanded", as an error.
void side_panel_report_path(App *app, String problem, String path, String reason);

// What one row shows; the tree it belongs to fills this in.
struct SidePanelRowContent {
    String marker;            // one cell in front of the name; empty for none
    ThemeColor marker_color;
    String name;
    String name_suffix;       // drawn behind a name that was not cut: "/" for a directory
    ThemeColor name_color;
    FontStyle name_style;
    String note;              // dim, one cell behind a name that was not cut, when it fits whole
    bool has_mark;            // a small square behind the name, in mark_color
    ThemeColor mark_color;
    bool is_active;           // the row of the active tab's file
};

// The changes tree (side_panel_changes.cpp): its rows are derived from a ProjectGitChangedList,
// which stands in ascending order of its paths, so everything below one directory is one run of
// it and a directory is a row in front of the rows of that run.

// The changed files that are shown now, which the tree compares its rows with.
uint64_t side_panel_changes_generation(const App *app, uint32_t project_index);
// Gives back a list the tree holds and clears the pointer; nothing for null.
void side_panel_changes_return_list(App *app, const ProjectGitChangedList **list);
// Holds the list that is shown now as tree->derived_changes and starts at its first item.
void side_panel_changes_begin_deriving(App *app, uint32_t project_index, SidePanelTree *tree);
// Derives rows until `budget` is used up; it is below 0 by what the last thing took beyond it.
// True when the rows are complete. At SIDE_PANEL_ROW_LIMIT the rows end there and count as
// complete, and `is_cut` says so.
bool side_panel_changes_derive_rows(SidePanelTree *tree, int64_t *budget, bool *is_cut);
// As side_panel_row_path, for a shown row.
bool side_panel_changes_row_path(const SidePanelTree *tree, uint32_t row_index, uint8_t *path, uint64_t path_capacity,
                                 uint64_t *path_size);
// The shown row that `reference` names, or INVALID_INDEX: one bisection of the rows, which
// compares paths in the order of the rows, and a second one for the row of the other kind (a
// file's or a directory's) when the one that is meant is not there.
uint32_t side_panel_changes_find_reference(const SidePanelTree *tree, const SidePanelRowReference *reference);
// `active_path` is the path of the active tab's file as the list spells it (relative to the work
// tree); empty when it has none there.
SidePanelRowContent side_panel_changes_row_content(const SidePanelTree *tree, uint32_t row_index, String active_path);
// What a press or Return does to a shown row: a directory is collapsed or expanded, a file is
// opened through project_git_open_changed_file, to which `is_preview` goes. True when a tab shows
// the file of the row.
bool side_panel_changes_activate_row(App *app, uint32_t project_index, uint32_t row_index, bool is_preview);
// What the status line shows while the pointer is over a shown row: its path, and for a file what
// kind of change it is. False when the row has nothing to say.
bool side_panel_changes_append_hover_text(const SidePanelTree *tree, uint32_t row_index, StringBuilder *text);
