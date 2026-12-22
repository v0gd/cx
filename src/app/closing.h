#pragma once

#include "base/base.h"
#include "base/string.h"

struct App;

// Closing what may hold unsaved documents: a tab, a project, the application. A document that
// would lose its last tab while it is unsaved is asked about first (save, discard, cancel), one
// document after the other, and nothing is closed before every answer allows it.
//
// A closing is a state that the update of every frame moves on, because an answer comes in a
// later frame and "save" takes a job:
//   - a document that is unsaved and was not discarded is asked about, in the tab that shows it;
//   - "save" starts its save, which may ask further questions (app/app_document.h); the closing
//     waits for it, and a save that fails or is cancelled cancels the closing;
//   - "discard" lets this closing close the document as it is;
//   - "cancel" cancels the closing: nothing is closed, and a quit request is answered with no.
// When nothing is left to ask and no save of an affected document is running, the tab or the
// project is closed, or the quit request is answered with yes and the main loop ends. Quitting
// also waits for every other save that is running, because the process must not end during
// file_save.
//
// While a closing waits for a save the user can go on editing; a document that is unsaved again
// when its turn comes is asked about again. One closing runs at a time: a quit request takes the
// place of a tab or project that is being closed, and a tab or project that is closed while
// another closing runs takes its place unless that is a quit, which goes on. The closing of a tab
// ends, with nothing closed, when its tab is closed by other means while it waits.
//
// A closing waits for a replace all that is under way in a document it would close
// (find_strip_replace_all_document): nothing is asked and nothing is closed before the replace
// all has ended by itself, with its matches replaced, refused, or cancelled by Escape in the find
// strip. Until then the message of the replace all in the status line begins with what happens
// then (closing_append_waiting_text). After it the closing goes on as above, and so asks about the
// document that is unsaved now. A quit request, a close of the tab and a close of its project
// behave alike in this: tab_close and project_close begin a closing also for a document that is
// not unsaved while its replace all is under way.

enum struct ClosingKind : uint8_t {
    None,
    Tab,
    Project,
    Quit,
};

struct Closing {
    ClosingKind kind;
    uint32_t tab_index;       // of ClosingKind::Tab
    uint32_t project_index;   // of ClosingKind::Project
    uint32_t project_generation;
    bool is_waiting_for_replace_all;
    // "Save" was the answer for this document, which has no file yet: its save panel is asked at
    // the end of the frame (closing_save_untitled_document), and nothing else is asked before.
    bool should_save_untitled_document;
    uint32_t untitled_document_index;
    uint32_t untitled_document_generation;
};

// Begin a closing; closing_update carries it out or asks. For the tab or project whose closing
// would lose something: tab_close and project_close (app/project.h) call these.
void closing_begin_tab(App *app, uint32_t tab_index);
void closing_begin_project(App *app, uint32_t project_index);
void closing_begin_quit(App *app);
// Nothing is closed after all. Called when a save fails, when the user cancels a question a save
// asked, and by the closing itself. Does nothing when no closing runs.
void closing_cancel(App *app);
// The answer to DocumentQuestion::CloseUnsaved for `document_index`: 0 save, 1 discard, 2 cancel.
void closing_handle_answer(App *app, uint32_t document_index, uint32_t button_index);
// Once per frame. O(APP_TAB_LIMIT) while a closing runs.
void closing_update(App *app);
// Appends what the closing that waits for a replace all does when that has ended ("before cx
// quits: "), for the message of the replace all to follow; nothing when no closing waits for
// one. It comes first because the status line cuts a message at its end, and a window of 1000
// points has no room for both (status_line.h): what the user asked for stays in sight.
void closing_append_waiting_text(const App *app, StringBuilder *message);
// Once per frame, when it has been drawn: starts the save that the answer "save" asked for when
// the document has no file yet. That save begins with the save panel, which blocks until the user
// answers, so the frame that takes the question off the screen is drawn first.
void closing_save_untitled_document(App *app);
