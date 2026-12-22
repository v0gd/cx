#pragma once

#include "base/base.h"
#include "base/memory.h"
#include "platform/platform.h"
#include "render/draw.h"
#include "view/view.h"

struct App;

// Editing is what the keyboard does to the active tab while the editor area has the focus: the
// commands of its view, typed text, the composition of an input method and the clipboard. And it
// is the place where the editor area of the active tab is drawn.
//
// Every function here does nothing when there is no active tab or its document is not loaded. A
// document that is read-only (AppDocument.is_read_only) refuses whatever would change it, with a
// message. What a view refuses or cannot finish is said in the status line as well.

// More text than this is not copied, cut or pasted in one step: the clipboard is read and written
// on the main loop thread and the text goes into the document in one edit. At the limit a cut
// takes 0.7 ms and a paste 5 ms with the clipboard of a headless run (tests/test_app_editing.cpp
// prints both), and a paste of source text, whose line terminators are converted, 10 to 12 ms
// (tests/test_app_huge_files.cpp): the one frame of the application that a key of the user can
// make this long besides a key at VIEW_SELECTION_LIMIT carets (9 to 35 ms, view/view.h). The
// clipboard of the system adds its own copy of the text on the first thread.
constexpr uint64_t EDITING_CLIPBOARD_SIZE_LIMIT = 8ull << 20;
// The clipboard arena holds the text of a copy, cut or paste during the call. A text larger than
// this gives its memory back to the OS when the call ends, and so does what its paste used of the
// frame's arena.
constexpr uint64_t EDITING_CLIPBOARD_KEPT_SIZE = 1ull << 20;
constexpr uint32_t EDITING_COMPOSITION_SIZE_LIMIT = 4096;
constexpr uint64_t EDITING_TYPING_PAUSE_NANOSECONDS = 1000000000;

struct Editing {
    // An Undo or Redo of this tab returned Unfinished: it is executed again once per frame, and
    // until it has finished every other command and text is refused (view/view.h).
    uint32_t unfinished_tab_index;       // INVALID_INDEX when nothing is unfinished
    ViewCommand unfinished_command;
    bool has_stepped_this_frame;         // the command began in this frame: its next step is in the next one
    // When text was typed last (app_time_nanoseconds): text typed after a pause of
    // EDITING_TYPING_PAUSE_NANOSECONDS begins an undo group of its own.
    uint64_t last_text_nanoseconds;
    // The uncommitted text of an input method, shown at the main caret of the active tab.
    uint8_t composition[EDITING_COMPOSITION_SIZE_LIMIT];
    uint32_t composition_size;
    uint32_t composition_selection_offset;
    uint32_t composition_selection_size;
    Arena clipboard_arena;
    // Where the main caret of the active tab was drawn last, in front of a composition: what the
    // input method is told while no text field has the focus (App.text_input_rectangle). It stays
    // while the caret is outside the viewport.
    Rectangle main_caret_rectangle;
    // When editing_draw drew an editor area last (app_time_nanoseconds); 0 before the first time.
    // The time since then is what a drag held outside the viewport scrolls by (app/editor_area.h).
    uint64_t editor_area_drawn_nanoseconds;
    // The frame drawn last showed the main caret of the active tab inside its viewport.
    bool is_main_caret_shown;
};

void editing_create(App *app);
void editing_destroy(App *app);

void editing_execute_view_command(App *app, ViewCommand command, bool should_extend_selection);
// Inserts typed or committed text at the carets; ends a composition.
void editing_insert_text(App *app, String text);
// Takes the uncommitted text of an input method from a TextComposition event; text beyond
// EDITING_COMPOSITION_SIZE_LIMIT bytes is cut where a code point ends.
void editing_set_composition(App *app, const PlatformEvent *event);
// Drops the uncommitted text and tells the input method (platform_end_text_composition).
void editing_end_composition(App *app);
// A cut removes nothing unless the clipboard took the text, and says that the text is still there.
// A copy or cut of more than EDITING_CLIPBOARD_SIZE_LIMIT is refused with a message that names what
// was too large: the selected text, or with nothing selected the lines of the carets.
void editing_cut(App *app);
void editing_copy(App *app);
void editing_paste(App *app);

// Once per frame: continues an unfinished Undo or Redo by one step and asks for another frame
// while it stays unfinished. One step reverts at most VIEW_UNDO_STEP_EDIT_LIMIT edits, about 2 ms.
void editing_update(App *app);
// Draws the editor area of the active tab into `rectangle`: follows the document with the view and
// the diff (view_follow_document, document_diff_follow, document_diff_refine), brings the caret
// into the viewport when it moved, then editor_area_update. Per frame: what the editor area costs
// (app/editor_area.h) plus at most EDITING_REFINE_LINE_LIMIT lines of refining.
void editing_draw(App *app, uint32_t tab_index, Rectangle rectangle);
