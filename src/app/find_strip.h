#pragma once

#include "app/command.h"
#include "app/job_kind.h"
#include "base/base.h"
#include "platform/platform.h"
#include "render/draw.h"
#include "text/search.h"

struct App;
struct Job;

// LATER PART: find and replace in the active tab, and go to line. A strip between the editor
// area and the status line that is shown while the user searches. Until the part is written the
// strip has no height and no pattern is highlighted.
//
// State: FindStrip, one for the application (App.find_strip). Only this part writes it. Of the
// core's state it writes App.focus (Focus::FindStrip and back), the view and the document of the
// active tab (selecting matches, replacing), and App.is_input_held while it applies a replace-all
// over several frames (see the frame in app/app.h).

enum struct FindStripJobKind : uint8_t {
    First = JOB_KIND_FIND_STRIP_FIRST,
};

struct FindStripJobParameters {
    uint8_t unused;
};

struct FindStripJobResult {
    uint8_t unused;
};

struct FindStrip {
    uint8_t unused;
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
// What the editor area highlights in the tab `tab_index`: `pattern` is empty for nothing, and
// valid for the frame.
void find_strip_search_pattern(const App *app, uint32_t tab_index, String *pattern, SearchOptions *options);
