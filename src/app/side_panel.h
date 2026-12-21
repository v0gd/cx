#pragma once

#include "app/command.h"
#include "app/job_kind.h"
#include "base/base.h"
#include "platform/platform.h"
#include "render/draw.h"

struct App;
struct Job;

// LATER PART: the side panel shows the files tree or the changed files tree of the active
// project, drawn from Project.files and Project.git, and has the keyboard focus while the user
// moves through a tree. Until the part is written the panel is empty.
//
// The core owns the panel's place: whether it is shown (App.is_side_panel_visible, Command+B), its
// width (App.side_panel_cell_count, the divider), its background and its border. This part draws
// inside the rectangle it gets.
//
// State: SidePanel, one per project (Project.side_panel): which tree is shown, what is expanded,
// the scroll position. Only this part writes it. Of the core's state it writes App.focus (to
// Focus::SidePanel and back to Focus::EditorArea) and opens files through app_open_path.

enum struct SidePanelJobKind : uint8_t {
    First = JOB_KIND_SIDE_PANEL_FIRST,
};

struct SidePanelJobParameters {
    uint8_t unused;
};

struct SidePanelJobResult {
    uint8_t unused;
};

struct SidePanel {
    uint8_t unused;
};

// As project_files_create and project_files_destroy (app/project_files.h).
void side_panel_create(App *app, uint32_t project_index);
void side_panel_destroy(App *app, uint32_t project_index);
// As the functions of the same names in app/project_files.h.
void side_panel_update(App *app);
void side_panel_execute_job(Job *job);
void side_panel_handle_job(App *app, uint32_t job_index);
// A KeyPress, TextInput or TextComposition, before the core looks at it. True when the part took
// it, which it does only while App.focus is Focus::SidePanel.
bool side_panel_handle_key(App *app, const PlatformEvent *event);
// ShowFiles and ShowChanges. False when the command is not carried out.
bool side_panel_handle_command(App *app, Command command);
// Draws the trees of the active project into `rectangle`, the inside of the panel; the clip is
// set to it. Not called while the panel is hidden or no project is open. Controls are made with
// the functions of app/ui.h and App.ui; what a press does is done here, during the draw.
void side_panel_draw(App *app, Rectangle rectangle);
