#pragma once

#include "app/app_document.h"
#include "app/closing.h"
#include "app/command.h"
#include "app/editing.h"
#include "app/find_strip.h"
#include "app/job.h"
#include "app/key_list.h"
#include "app/project.h"
#include "app/question.h"
#include "app/quick_open.h"
#include "app/script.h"
#include "app/session.h"
#include "app/settings.h"
#include "app/status_line.h"
#include "app/theme.h"
#include "app/ui.h"
#include "base/base.h"
#include "base/memory.h"
#include "platform/platform.h"
#include "render/draw.h"
#include "render/glyph_atlas.h"

// The application: one App struct holds all state and every function takes it as App *.

constexpr uint32_t APP_ARGUMENT_PATH_LIMIT = 256;
// A path of the command line is opened while at least this many jobs are free, so that nothing it
// starts is refused for want of a job.
constexpr uint32_t APP_ARGUMENT_JOB_RESERVE_COUNT = 64;
constexpr uint64_t APP_FRAME_ARENA_SIZE = 64ull << 20;
// A frame of a window makes new glyphs while it is younger than this and leaves the rest to the
// next frame, which follows at once (glyph_atlas_begin_frame). It is the one part of drawing that
// takes a frame above 2 ms of the main loop thread's processor time: a frame that shows text the
// atlas does not hold yet (the first text after the start or after a change of the font size,
// clusters not drawn before) takes this long and the glyph in the making on top, which the first
// use of a fallback font makes up to 15 ms. Measured with source text that holds emoji and CJK:
// 5 to 10 ms for the first such frame, 2 to 5 ms for the second; the clusters a frame leaves out
// have no ink until the next.
constexpr uint64_t APP_RASTERIZATION_BUDGET_NANOSECONDS = 4000000;
// Events the application holds back for a later frame, and the bytes of their text.
constexpr uint32_t APP_WAITING_EVENT_LIMIT = 4096;
constexpr uint64_t APP_WAITING_TEXT_SIZE_LIMIT = 2 * PLATFORM_EVENT_TEXT_SIZE_LIMIT;
// A headless run takes time from a counter: every frame advances it by this much.
constexpr uint64_t APP_HEADLESS_FRAME_NANOSECONDS = 8333333;

// What the command line asks for:
//     cx [--headless --size <width>x<height> --scale <factor> --script <file>] [paths...]
// A path is a directory, a file, or a file and a place (quick_open_open_path_at_place).
// Strings point into the arguments.
struct AppOptions {
    bool is_headless;
    uint32_t headless_width;        // pixels; 1280 x 800 unless --size says otherwise
    uint32_t headless_height;
    float headless_scale_factor;    // 2 unless --scale says otherwise
    String script_path;             // empty without --script
    String paths[APP_ARGUMENT_PATH_LIMIT];
    uint32_t path_count;
};

// False when an argument cannot be used; `message` then says which and why. Paths beyond
// APP_ARGUMENT_PATH_LIMIT are refused like any other unusable argument.
bool app_options_parse(AppOptions *options, const char *const *arguments, uint32_t argument_count, StringBuilder *message);

constexpr uint32_t APP_DEFERRED_COMMAND_LIMIT = 8;
constexpr uint64_t APP_CARET_BLINK_NANOSECONDS = 500000000;
constexpr uint32_t SIDE_PANEL_CELL_COUNT_MINIMUM = 16;
constexpr uint32_t SIDE_PANEL_CELL_COUNT_DEFAULT = 30;

// Where the parts of the window are in this frame, in whole pixels. A part that has no room, or
// is hidden, has no width or no height.
struct AppLayout {
    Rectangle window;
    Rectangle title_strip;
    Rectangle side_panel;           // with its border at the right
    Rectangle side_panel_divider;   // the right edge of the panel: what is dragged to resize it
    Rectangle tab_strip;
    Rectangle editor_area;
    Rectangle find_strip;
    Rectangle status_line;
};

// CPU time of the main loop thread in the phases of one frame, for measurements; reading the clock
// five times costs a frame about 1 us.
struct AppFrameTimes {
    uint64_t events_nanoseconds;
    uint64_t update_nanoseconds;   // with the handlers of finished jobs
    uint64_t draw_nanoseconds;     // building the draw list; 0 when the frame was not drawn
    uint64_t render_nanoseconds;   // platform_render, as far as it runs on this thread
};

// Who gets keys and text.
enum struct Focus : uint8_t {
    EditorArea,
    SidePanel,
    FindStrip,
    QuickOpen,
    BasePicker,
    Question,
    KeyList,
};

struct App {
    AppOptions options;
    uint32_t opened_argument_path_count;   // the paths of options that were opened; the rest wait for free jobs
    bool is_headless;
    bool should_quit;                 // the main loop ends after this frame
    int32_t exit_code;

    Settings settings;
    Theme theme;
    Arena settings_arena;             // the strings of `settings` and `theme`
    // The font size the font size commands chose, which stands in for the size of the settings and
    // the theme until it is reset; 0 when they chose none. The session keeps it (app/session.h).
    float chosen_font_size;
    // What the settings file said about soft wrap when it was read last, as opposed to what the
    // user toggled since, and the hash of the bytes it had then.
    bool should_wrap_lines_by_settings;
    uint64_t settings_text_hash;
    uint64_t theme_text_hash;         // the same for the theme file; 0 for a built-in theme
    bool has_read_settings;
    uint32_t settings_watch_id;       // the watch on the user's settings directory; INVALID_INDEX without one
    bool should_read_settings;        // the watch reported a change: the next update reads the settings again
    // The watch reports nothing because the platform refused it (app_update_settings_watch), and
    // StatusLine.message_sequence of the message that said so; 0 when none did.
    bool is_settings_watch_refused;
    uint32_t settings_watch_message_sequence;
    bool was_window_focused_for_settings;
    // StatusLine.message_sequence of the message in which app_read_settings last reported problems;
    // 0 when it found none. A read that finds none removes that message when it is still shown.
    uint32_t settings_message_sequence;
    WindowState window;               // as the events delivered so far describe it
    GlyphAtlas atlas;
    DrawList draw_list;
    Ui ui;
    AppLayout layout;
    Arena frame_arena;                // scratch of one frame; rewound when the frame ends
    StatusLine status_line;

    // Something that is drawn changed since the last frame was drawn.
    bool is_draw_needed;
    bool is_ui_frame_begun;           // ui_begin_frame was called in this frame, which is then drawn
    bool has_frame_pointer_events;    // the Ui was given a pointer or scroll event in this frame
    // The frame drawn last was incomplete (glyphs left out, a control that asks for another frame):
    // the main loop does not wait.
    bool needs_another_frame;
    // Asked for during the updates of the last frame: see app_request_frame and app_request_frame_at.
    bool is_work_outstanding;
    uint64_t next_due_nanoseconds;    // UINT64_MAX when nothing is due
    uint64_t headless_time_nanoseconds;
    uint64_t drawn_frame_count;
    AppFrameTimes frame_times;        // of the last frame
    uint64_t progress_drawn_nanoseconds;   // when the progress of running jobs was drawn last
    uint64_t syntax_drawn_nanoseconds;     // when the editor area was drawn last for new syntax states
    bool is_syntax_unfinished;             // the syntax pass has not ended, or it ended in a frame that left the drawing
    // The caret blinks from the last key, text, composition or press, whichever part took it, and
    // from when the window got the focus: visible for APP_CARET_BLINK_NANOSECONDS, hidden for as
    // long, and so on, in the editor area and in every text field alike. Always visible in a
    // headless run and when the settings turn blinking off.
    uint64_t caret_blink_start_nanoseconds;
    bool is_caret_visible;
    PointerShape pointer_shape;       // what the platform was told last
    // What the platform was told last (platform_set_text_input_rectangle): the caret of the text
    // field that has the focus, in front of a composition (Ui.text_input_rectangle), and without
    // such a field the main caret of the editor area (Editing.main_caret_rectangle).
    Rectangle text_input_rectangle;
    // What the platform was told last: "<file name> - <project name>" of the active tab, the name
    // of the active project without a tab, "cx" without a project.
    uint8_t window_title[PLATFORM_TITLE_SIZE_LIMIT];
    uint32_t window_title_size;
    Rectangle title_drag_rectangles[2];   // what the platform was told last
    float title_strip_scroll_x;           // pixels of the project buttons scrolled out at the left
    bool should_show_active_project;      // the title strip scrolls the active project into view when it is drawn next

    Focus focus;
    // A press gave the side panel the focus it has, which follows the pointer (app/side_panel.h).
    bool is_side_panel_focus_from_press;
    bool is_side_panel_visible;
    // The width the user gave the side panel; it is shown with at most half of the window.
    uint32_t side_panel_cell_count;
    float side_panel_drag_offset;     // while the divider is dragged: from the pointer to the divider
    // Commands that controls asked for while they were drawn; executed when the frame is complete.
    Command deferred_commands[APP_DEFERRED_COMMAND_LIMIT];
    uint32_t deferred_command_count;

    // Set by a part in its update while it applies a result to a document over several frames; see
    // the comment on the frame below.
    bool is_input_held;
    Array<PlatformEvent> waiting_events;
    Arena waiting_text;

    ScriptState script;

    // Set while app_destroy takes the last jobs: handlers free what a result owns and start nothing.
    bool is_closing;
    Jobs jobs;
    AppDocument documents[APP_DOCUMENT_LIMIT];
    // The document the open question of the core is about; INVALID_INDEX when it asks nothing.
    uint32_t asked_document_index;
    // The job that looks at the files of documents (app_documents_update_reload); INVALID_INDEX
    // when none runs.
    uint32_t check_job_index;
    // Documents nobody uses any more that found no free job to destroy them (app_document_dispose).
    DocumentDisposeParameters waiting_disposals[APP_WAITING_DISPOSAL_LIMIT];
    uint32_t waiting_disposal_count;
    Project projects[APP_PROJECT_LIMIT];
    uint32_t project_order[APP_PROJECT_LIMIT];   // the projects in the order of their buttons
    uint32_t project_count;
    uint32_t active_project_index;               // INVALID_INDEX while no project is open
    Tab tabs[APP_TAB_LIMIT];
    ProjectFileIndexPool project_file_indexes;
    ProjectGitTables git_tables;

    Closing closing;
    Editing editing;
    Question question;
    FindStrip find_strip;
    QuickOpen quick_open;
    KeyList key_list;
    Session session;
};

// The frame.
//
// The main loop waits in platform_wait_events for app_wait_timeout_seconds and passes what it
// gets to app_run_frame, which is one pass in this order:
//
//   1. events    Waiting events of earlier frames first, then the new ones, in order.
//                  WindowResize, PathOpen: the core. QuitRequest: closing_begin_quit
//                  (app/closing.h). DirectoryChange: the core (the settings directory, the
//                  directories of open documents), then project_files, project_git and session,
//                  each of which looks for its own watch_id; the watch on a project's directory is
//                  Project.watch_id. Wake: nothing; it only ends the wait so that step 2 runs.
//                  Pointer, scroll, WindowFocus: to the Ui (ui_handle_event); the controls see
//                  them when they are drawn in step 4. A WindowFocus that gives the window the
//                  focus also makes every document due for a look at its file.
//                  KeyPress, TextInput, TextComposition: offered in turn to the question popup,
//                  quick_open, project_git (its base picker), key_list, find_strip and side_panel
//                  (<part>_handle_key; each takes them only while it has the focus or is open).
//                  What none takes is a command of the key table (app/command.h) or, while the
//                  editor area has the focus, text for it (app/editing.h). A key behind a pointer event of the same frame
//                  waits for the next frame, so that the press is applied first.
//   2. jobs      jobs_take_finished: every finished job goes to the handler of its part
//                (app/job.h), which applies the result and frees the job.
//   3. update    is_input_held is cleared, then: the paths of the command line that waited for
//                jobs, the watches that the platform refused
//                (app_update_settings_watch, projects_update_watches), the settings when their
//                directory changed (app_read_settings), the answer to the core's question and its next question
//                (app_documents_update_questions), the closing that waits for answers and saves
//                (closing_update), editing_update (an unfinished undo), the files of documents
//                and their reloads (app_documents_update_reload), then project_files,
//                project_git, side_panel, find_strip, quick_open, key_list and session, in this
//                order, the syntax states (app_documents_update_syntax), then the blinking caret. An
//                update starts jobs, applies results in steps and asks for frames
//                (app_request_frame, app_request_frame_at); it draws nothing. A part that asked a
//                question takes the answer in its update (question_take_answer). The syntax
//                states come last because their pass fills the frame up: it gets what the events,
//                the jobs and the updates before it have left of 1.5 ms of this thread's
//                processor time, and 0.25 ms in a frame that has used more or is going to draw.
//                The frame whose pass ends the work draws the colors, or the next one when that
//                frame was not going to draw and has used more than those 0.25 ms.
//   4. draw      Only when something changed (is_draw_needed) or a Ui frame was begun by an event:
//                layout, glyph_atlas_begin_frame, then the title strip, the side panel, the tab
//                strip, the editor area of the active tab (editing_draw), the find strip, the
//                status line, and the popups last: quick open, base picker, key list, go to
//                line, question. Controls react to the pointer events of this frame while they
//                are drawn, and what they change sets is_draw_needed again for the next frame.
//                Then platform_render.
//   5. deferred  The commands controls asked for while they were drawn (app_defer_command), then
//                the save panel of a closing (closing_save_untitled_document).
//
// Whose state is whose. A part writes only its own state and reaches everything else through the
// functions of the owner.
//   core           App except what is named below; AppDocument (app/app_document.h); Project and
//                  Tab except their part members (app/project.h); Jobs; StatusLine; Editing;
//                  Closing (app/closing.h); Settings and Theme, which everybody reads
//   project_files  Project.files
//   project_git    Project.git, Tab.git, App.git_tables, and the base and hunks of Tab.diff
//                  (document_diff_set_base, document_diff_take_hunks); the core only lets Tab.diff
//                  follow the document and refines it before drawing
//   side_panel     Project.side_panel; App.is_side_panel_focus_from_press; what is drawn inside
//                  AppLayout.side_panel. The core owns the panel's width, visibility and divider.
//   find_strip     App.find_strip; the height of AppLayout.find_strip (find_strip_height)
//   quick_open     App.quick_open
//   key_list       App.key_list
//   session        App.session
//   question       App.question (app/question.h); every part may ask
// Every part may set App.focus to its own value and back to EditorArea, set is_draw_needed, write
// the message of the status line (app/status_line.h), and open, select and close tabs and projects
// through app/project.h. Jobs of a part carry its JobKind range, its parameters and its result
// (app/job.h, app/job_kind.h).
//
// What a part must expect of a document. Its Document is replaced by a reload (app_document.h,
// "Changes on disk"): AppDocument.generation tells, the tab's view starts anew at the same lines
// and Tab.diff is back at DiffBaseKind::None, so project_git sets the base again. A job that reads
// the document is announced with app_document_begin_job. A document may have no file
// (path_size 0) and gets one, or another one, by a save as: a part that keys something by the
// path compares the path again.
//
// Events that wait. A key, text, pointer or scroll event or a WindowFocus that cannot be handled in
// this frame is copied to waiting_events, and so is every such event behind it; they are handled,
// in order, by the first later frame that can. That happens when ui_handle_event returns false
// (the frame holds as many presses and releases as it can) and in every frame in which
// is_input_held is set. Events of the window (WindowResize, QuitRequest, PathOpen, DirectoryChange,
// Wake) are handled at once whatever waits.
//
// When waiting_events is full or waiting_text has less than PLATFORM_EVENT_TEXT_SIZE_LIMIT bytes
// left, the main loop takes no further events from the platform (app_event_capacity is 0) until a
// frame has handled what waits. The platform then keeps them under its own rules
// (platform_wait_events): PLATFORM_EVENT_LIMIT events and PLATFORM_EVENT_TEXT_SIZE_LIMIT bytes of
// text more, after which it merges scrolls and drops keys and presses. For a user who types during
// a hold this means: the first APP_WAITING_EVENT_LIMIT + PLATFORM_EVENT_LIMIT keys, about 8000,
// arrive in order when the hold ends, and what is typed after them is lost; while the application
// takes no events, a resize or a quit request waits in the platform too and is handled when the
// hold ends.

// Reads the settings and the theme, creates everything that does not depend on a path, and opens
// options->paths in their order: each while APP_ARGUMENT_JOB_RESERVE_COUNT jobs are free, and the
// rest in the updates of the frames in which jobs have ended. The platform exists already.
// `options` is copied; its strings must stay valid.
void app_create(App *app, const AppOptions *options);
// Requests cancellation of every job, waits for the worker threads and frees everything.
void app_destroy(App *app);

// Settings and theme. Reads the settings file and the theme it names from the user's settings
// directory (user_directory_path), applies them to everything that depends on them (glyph atlas,
// appearance of the window, indentation of the documents) and reports in the status line, as one
// warning, what it found: for each of the two files the lines that cannot be used, the first
// KEY_VALUE_PROBLEM_LIMIT by number, and what is wrong with the first of them ("theme mine: lines
// 1, 4, 7 cannot be used; line 1: unknown built-in theme 'solarized'"). A file that does not exist
// is no problem: the defaults and the built-in dark theme are used. The glyph atlas is created
// anew only when the font family, the font size or the row height changed, and a read without
// problems removes the report of an earlier read while it is still shown. Called at start and
// whenever the watch on the settings directory reports a change, which it also does when nothing
// changed (platform_watch_directory): a read that finds the settings file with the bytes it had
// before leaves the soft wrap as the user toggled it, and one that finds both files so reports
// nothing again. A part may call it too. On the main loop thread it reads two files of at most
// SETTINGS_FILE_SIZE_LIMIT and THEME_FILE_SIZE_LIMIT bytes and loads the font.
void app_read_settings(App *app);
void app_handle_settings_directory_change(App *app, const PlatformEvent *event);
// Asks the platform whether the watch on the settings directory is refused
// (platform_watch_is_refused). While it is, the settings are read whenever the window gets the
// focus, and the status line says so once; when the watch is started after all, that message is
// taken back while it is still shown.
void app_update_settings_watch(App *app);
// Opens the settings file in a tab; a missing one is created from settings_default_text first
// (one small file written and forced to storage on the main loop thread). A directory in its
// place is not opened as a project: the status line says that it is one.
void app_open_settings(App *app);
// The size of the font in points: what the font size commands chose, else the settings, else the theme.
float app_font_size(const App *app);
// Makes the font one point larger (`step` 1) or smaller (-1) within FONT_SIZE_MINIMUM and
// FONT_SIZE_MAXIMUM, or gives it the size of the settings and the theme again (0); the glyph atlas
// is created anew and the status line shows the size.
void app_change_font_size(App *app, int32_t step);
// Creates the glyph atlas anew for the font of the settings, app_font_size and the scale factor
// of the window.
void app_create_glyph_atlas(App *app);
// Turns Settings.should_wrap_lines around until the settings file is read with other bytes.
void app_toggle_soft_wrap(App *app);

// The system panels, behind one function each so that a script can answer them: what `choose` left
// is returned once, and otherwise the panel of the platform is asked, which blocks until the user
// answers. False when the user cancels or `arena` is full. The path is not resolved yet.
bool app_choose_open_path(App *app, Arena *arena, String *path);
bool app_choose_save_path(App *app, String suggested_directory, String suggested_name, Arena *arena, String *path);

// For controls: executes `command` when the frame that is being drawn is complete, because a
// command may change what is being drawn or wait for a system panel. Dropped when
// APP_DEFERRED_COMMAND_LIMIT commands wait already.
void app_defer_command(App *app, Command command);

// Draws `text` as one row of cells at (x, y) and returns the cells used, at most `cell_limit`. Text
// that needs more is cut to `cell_limit` - 1 cells and ends in "…". O(cell_limit).
uint32_t app_draw_text(App *app, float x, float y, String text, ThemeColor color, FontStyle style, uint32_t cell_limit);

// Monotonic nanoseconds; in a headless run the counter that frames and script steps advance.
uint64_t app_time_nanoseconds(const App *app);
// For updates (of the core and of the parts): the next frame comes without waiting for an event,
// or no later than at `time_nanoseconds` of app_time_nanoseconds. Both hold for one frame: who
// still has work or a timer asks again in the update of that frame. Neither makes the frame draw;
// who changed something that is drawn sets App.is_draw_needed. A timer that renews itself forever
// (a blinking caret, a periodic check) is not armed in a headless run, whose `wait` step would
// never end.
void app_request_frame(App *app);
void app_request_frame_at(App *app, uint64_t time_nanoseconds);
// How long the main loop may wait for events: 0 when work is outstanding, the time until the next
// thing is due, and negative (no limit) when the application is idle.
double app_wait_timeout_seconds(const App *app);
// How many events the next app_run_frame can take.
uint32_t app_event_capacity(const App *app);
// One pass of the main loop over `events`, which are what platform_wait_events returned or what a
// script made; `event_count` is at most app_event_capacity.
void app_run_frame(App *app, const PlatformEvent *events, uint32_t event_count);
// Calls platform_wait_events and app_run_frame until should_quit. The main loop thread.
void app_run_main_loop(App *app);
// Headless: runs frames until app_wait_timeout_seconds has no limit and no job is unfinished.
// Where something is due later, the counter of the headless time is advanced instead of waiting.
void app_run_until_idle(App *app);

// The whole program: parses the arguments, creates the platform, runs windowed (two threads) or
// headless (a script, or frames until the application is idle) and returns the exit code.
int32_t app_main(const char *const *arguments, uint32_t argument_count);
