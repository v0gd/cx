#pragma once

#include "app/command.h"
#include "app/job_kind.h"
#include "base/base.h"
#include "platform/platform.h"
#include "render/draw.h"

struct App;
struct Job;

// LATER PART: the popup that opens a file of the active project by typing a part of its path. It
// searches Project.files and opens what the user chooses through app_open_path. Until the part
// is written the command does nothing.
//
// State: QuickOpen, one for the application (App.quick_open). Only this part writes it. Of the
// core's state it writes App.focus (Focus::QuickOpen while the popup is open, Focus::EditorArea
// when it closes).

enum struct QuickOpenJobKind : uint8_t {
    First = JOB_KIND_QUICK_OPEN_FIRST,
};

struct QuickOpenJobParameters {
    uint8_t unused;
};

struct QuickOpenJobResult {
    uint8_t unused;
};

struct QuickOpen {
    uint8_t unused;
};

// Called once when the application starts and once when it ends.
void quick_open_create(App *app);
void quick_open_destroy(App *app);
// As the functions of the same names in app/project_files.h.
void quick_open_update(App *app);
void quick_open_execute_job(Job *job);
void quick_open_handle_job(App *app, uint32_t job_index);
// A KeyPress, TextInput or TextComposition, before the core looks at it. True when the part took
// it, which it does only while App.focus is Focus::QuickOpen.
bool quick_open_handle_key(App *app, const PlatformEvent *event);
// QuickOpen. False when the command is not carried out.
bool quick_open_handle_command(App *app, Command command);
// The popup, when it is open: `rectangle` is the whole window, and the call comes after
// everything the popup covers was drawn (ui_popup_begin).
void quick_open_draw(App *app, Rectangle rectangle);
