#pragma once

#include "base/base.h"
#include "base/string.h"
#include "platform/platform.h"
#include "render/draw.h"

struct App;
enum struct Focus : uint8_t;

// The question popup: one sentence or two and up to three buttons, drawn over the window. While it
// is open it has the keyboard focus (Focus::Question) and nothing underneath reacts. At most one
// question is open; who wants to ask while another is open waits and asks in a later frame.
//
// Nobody is called back with the answer. Whoever asks names itself and its topic, and takes the
// answer in its own update:
//
//     QuestionOptions options = {};
//     options.owner = QuestionOwner::FindStrip;
//     options.topic = MY_TOPIC_REPLACE_ALL;
//     options.text = string_literal("Replace 12,000 matches?");
//     options.button_labels[0] = string_literal("Replace");
//     options.button_labels[1] = string_literal("Cancel");
//     options.button_count = 2;
//     if (!question_open(app, &options)) { /* another question is open: ask again next frame */ }
//     ...
//     uint32_t topic, button_index;                      // in <part>_update, every frame
//     if (question_take_answer(app, QuestionOwner::FindStrip, &topic, &button_index)) { ... }
//
// Buttons and keys. The last button is the one that cancels: Escape answers with it. Return
// answers with the default button, which is drawn with the accent border. The first letter of a
// label answers with that button, typed in either case; labels of one question start with
// different letters. Every other key and all text is swallowed while the question is open.
//
// An answer waits until its owner takes it; until then no other question can be opened, so that
// no answer is ever lost or overwritten.

constexpr uint32_t QUESTION_BUTTON_LIMIT = 3;
constexpr uint32_t QUESTION_TEXT_SIZE_LIMIT = 768;
constexpr uint32_t QUESTION_LABEL_SIZE_LIMIT = 32;
// The cells of text in one row of the popup; a narrow window has fewer.
constexpr uint32_t QUESTION_TEXT_CELL_LIMIT = 64;
constexpr uint32_t QUESTION_TEXT_ROW_LIMIT = 8;

enum struct QuestionOwner : uint8_t {
    None,
    Core,
    ProjectFiles,
    ProjectGit,
    SidePanel,
    FindStrip,
    QuickOpen,
    Session,
};

struct QuestionOptions {
    QuestionOwner owner;
    uint32_t topic;                  // the owner's own number for what it asks
    // Cut to QUESTION_TEXT_SIZE_LIMIT bytes where a code point ends. Wrapped at spaces into rows
    // of at most QUESTION_TEXT_CELL_LIMIT cells, of which QUESTION_TEXT_ROW_LIMIT are shown.
    String text;
    String button_labels[QUESTION_BUTTON_LIMIT];   // each cut to QUESTION_LABEL_SIZE_LIMIT bytes
    uint32_t button_count;           // 1 to QUESTION_BUTTON_LIMIT
    uint32_t default_button_index;   // answers Return; may be the last button
};

struct Question {
    bool is_open;
    bool has_answer;                 // answered and not taken yet
    QuestionOwner owner;
    uint32_t topic;
    uint8_t text[QUESTION_TEXT_SIZE_LIMIT];
    uint32_t text_size;
    uint8_t button_labels[QUESTION_BUTTON_LIMIT][QUESTION_LABEL_SIZE_LIMIT];
    uint32_t button_label_sizes[QUESTION_BUTTON_LIMIT];
    uint32_t button_count;
    uint32_t default_button_index;
    uint32_t answer_button_index;
    Focus focus_before;              // who gets the keys back when the question closes
};

// Opens the popup and gives it the keyboard focus; an input method's uncommitted text is dropped.
// False, with nothing changed, while a question is open or an answer has not been taken.
bool question_open(App *app, const QuestionOptions *options);
// True once for a question of `owner` that was answered: `topic` is what was asked and
// `button_index` the button that was chosen.
bool question_take_answer(App *app, QuestionOwner owner, uint32_t *topic, uint32_t *button_index);
// Closes the open question of `owner` without an answer, for an owner whose question has lost
// its subject, and drops an answer of it that was not taken. Does nothing when there is neither.
void question_close(App *app, QuestionOwner owner);
// The topic of the question of `owner` that is open, or INVALID_INDEX.
uint32_t question_open_topic(const App *app, QuestionOwner owner);

// The core calls these.
// A KeyPress, TextInput or TextComposition: true while a question is open, which takes them all.
bool question_handle_key(App *app, const PlatformEvent *event);
// Answers the open question with the button whose label is `label`; false when there is none.
// What the `answer` step of a script does.
bool question_answer(App *app, String label);
// Draws the popup over `window` when a question is open; a press on a button answers.
// O(QUESTION_TEXT_SIZE_LIMIT).
void question_draw(App *app, Rectangle window);

// The rectangle of a popup with room for `cell_count` by `row_count` cells of content inside its
// border and one cell (half a row) of padding: centered between the left and the right edge of the
// window, its upper edge on the lower edge of the tab strip. In a window too low for that it
// stands higher, at most directly below the title strip, which no popup covers, and is cut to the
// room below the title strip. For every popup, so that they all hang from the same line.
Rectangle app_popup_rectangle(const App *app, uint32_t cell_count, uint32_t row_count);
