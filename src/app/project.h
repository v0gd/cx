#pragma once

#include "app/app_document.h"
#include "app/document_diff.h"
#include "app/editor_area.h"
#include "app/project_files.h"
#include "app/project_git.h"
#include "app/side_panel.h"
#include "base/base.h"
#include "base/string.h"
#include "view/view.h"

struct App;

// Projects and tabs. A project is a directory opened in the editor; it has its own tabs, each
// showing one entry of the document table. Projects and tabs live in App.projects and App.tabs
// and are referred to by their index there, which stays the same for as long as they are used.
// The order of the project buttons is App.project_order, the order of a project's tabs is
// Project.tab_indices.

constexpr uint32_t APP_PROJECT_LIMIT = 16;
constexpr uint32_t APP_TAB_LIMIT = 1024;
constexpr uint32_t PROJECT_TAB_LIMIT = 256;

struct Tab {
    bool is_used;
    uint32_t project_index;
    uint32_t document_index;
    // Selections and scroll position. Until the document is loaded (AppDocument.is_loaded) the
    // view has its one caret at offset 0 and no view function is called with the document.
    View view;
    // The hunks against the base of the project; DiffBaseKind::None until project_git sets a base.
    DocumentDiff diff;
    HunkDetails hunk_details;
    ProjectGitTab git;
    // The main caret moved in this frame: before the tab is drawn it is brought into the viewport.
    bool should_scroll_to_caret;
    // The main caret was put somewhere by line: before the tab is drawn its row goes to the middle
    // of the viewport.
    bool should_center_caret;
    // The tab is the preview tab of its project (tab_open_preview); at most one tab of a project is.
    bool is_preview;
    // Document.change_sequence when the tab began to follow its document or became the preview
    // tab, whichever was last: the document of a preview tab that has another one was edited.
    uint64_t preview_change_sequence;
};

struct Project {
    bool is_used;
    // Incremented whenever the entry is taken for another project, so that a job that was started
    // for a project recognizes that its project is gone.
    uint32_t generation;
    uint8_t path[APP_PATH_SIZE_LIMIT];   // the resolved directory
    uint32_t path_size;
    // The watch on the directory (platform_watch_directory), which the core starts and stops with
    // the project; INVALID_INDEX when the platform gave none. Every part that wants to know what
    // changed below the directory compares the watch_id of DirectoryChange events with this.
    uint32_t watch_id;
    // The watch reports nothing because the platform refused it (platform_watch_is_refused): until
    // it is started the directory counts as one without a watch. Kept by projects_update_watches.
    bool is_watch_refused;
    // StatusLine.message_sequence of the message that said so; 0 when none did.
    uint32_t watch_message_sequence;
    uint32_t tab_indices[PROJECT_TAB_LIMIT];
    uint32_t tab_count;
    uint32_t active_tab_position;        // in tab_indices; meaningless while tab_count is 0
    float tab_strip_scroll_x;            // pixels of the tab strip scrolled out at the left
    bool should_show_active_tab;         // the tab strip scrolls the active tab into view when it is drawn next
    ProjectFiles files;
    ProjectGit git;
    SidePanel side_panel;
};

String project_path(const App *app, uint32_t project_index);
// The project whose directory contains `resolved_path`, the innermost when several do;
// INVALID_INDEX when none does.
uint32_t project_find_containing(const App *app, String resolved_path);
// The project of the directory `resolved_directory`, which is added behind the others when it is
// not open yet; it becomes the active project. INVALID_INDEX with a message at APP_PROJECT_LIMIT.
uint32_t project_add(App *app, String resolved_directory);
// Asks the platform which watches of projects are refused. The status line says once for each such
// project that changes in its directory are not reported, and when its watch is started after all,
// or the project is closed, the message is taken back while it is still shown, in favour of a
// project that is still without.
void projects_update_watches(App *app);
// Closes the tabs of the project and removes it. False when it is not closed yet: one of its tabs
// shows a document that no other project shows and that is unsaved or has a replace all under
// way, so the closing waits or the user is asked first (save, discard, cancel; app/closing.h) and
// the project is closed when the answers allow it.
bool project_close(App *app, uint32_t project_index);
// Closes the tabs of the project and removes it at once, unsaved or not.
void project_destroy(App *app, uint32_t project_index);
void project_select(App *app, uint32_t project_index);

// The tab of `project_index` that shows the file `resolved_path`, which is created behind the
// project's tabs when there is none; it becomes the active tab, and when it was the preview tab
// it is kept. The document starts loading when no other tab has it. INVALID_INDEX with a message
// at a limit.
uint32_t tab_open(App *app, uint32_t project_index, String resolved_path);

// The preview tab. A file that the side panel only shows (a single press on its row, a key that
// moved the selected row there) gets no tab of its own: it is shown in the preview tab of the
// project, and the next file shown that way takes the place of that tab, which is closed, so that
// looking through files leaves one tab behind. The tab strip writes the name of the preview tab
// in italics. The preview tab is kept, which makes it a tab like every other, when its document
// is edited (tabs_update_preview), by a double press on it in the tab strip or on the row of its
// file, by Return on that row, by a save as that was not cancelled, and by everything else that
// opens its file: tab_open.
//
// As tab_open, but a tab that is created is the preview tab (tab_make_preview), and a tab that
// shows the file already stays what it is, preview tab or not. The tab is created before the
// preview tab that it replaces is closed: at a limit the file is refused as tab_open refuses it.
uint32_t tab_open_preview(App *app, uint32_t project_index, String resolved_path);
// Makes a tab the preview tab of its project, in the place of the preview tab the project had:
// that one is closed, unless its document was edited or its closing would ask (tab_close), in
// which case it is kept and the new tab stays where it is.
void tab_make_preview(App *app, uint32_t tab_index);
// The preview tab becomes a tab like every other; nothing happens to any other tab.
void tab_keep(App *app, uint32_t tab_index);
// Once per frame: keeps every preview tab whose document was edited. O(tabs that are open).
void tabs_update_preview(App *app);
// The preview tab of the project, or INVALID_INDEX. O(tabs of the project).
uint32_t project_preview_tab(const App *app, uint32_t project_index);

// False when the project has PROJECT_TAB_LIMIT tabs or all APP_TAB_LIMIT tabs are used.
bool project_has_room_for_tab(const App *app, uint32_t project_index);
// A new tab of `project_index` for an open document, behind the project's tabs; it becomes the
// active tab. Requires project_has_room_for_tab.
uint32_t tab_open_document(App *app, uint32_t project_index, uint32_t document_index);
// A new tab with a new document that has no file yet (app_document_create_untitled).
// INVALID_INDEX with a message at a limit.
uint32_t tab_open_untitled(App *app, uint32_t project_index);
// False when the tab is not closed yet: it is the last tab of a document that is unsaved or has a
// replace all under way, so the closing waits or the user is asked first (save, discard, cancel;
// app/closing.h) and the tab is closed when the answer allows it.
bool tab_close(App *app, uint32_t tab_index);
// Closes the tab at once, unsaved or not.
void tab_destroy(App *app, uint32_t tab_index);
void tab_select(App *app, uint32_t tab_index);
// The tab `step` places behind the active one in the active project (negative: in front), wrapping.
void tab_select_relative(App *app, int32_t step);
// A tab that shows `document_index`, one of the active project when it has one; INVALID_INDEX
// when no tab shows it. O(APP_TAB_LIMIT).
uint32_t tab_find_for_document(const App *app, uint32_t document_index);
// The tab shown in the editor area, or INVALID_INDEX.
uint32_t app_active_tab(const App *app);
// Closes every tab that shows `document_index`, unsaved or not: its file could not be loaded.
void tabs_close_for_document(App *app, uint32_t document_index);

// The load job of a document was taken and the document is there: its tabs begin to follow it.
void tabs_handle_document_loaded(App *app, uint32_t document_index);

// Closes every tab and every project, unsaved or not: the application ends.
void projects_destroy(App *app);

// Opens a path the way the command line, the system panels and PathOpen events give them: a
// directory becomes a project; a file is opened in the project that contains it, or else in a new
// project for its parent directory. False with a message when the path cannot be opened.
// Resolves the path and looks at what it names on the calling thread: a few system calls,
// whatever the size of the file.
bool app_open_path(App *app, String path);
