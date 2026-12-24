#include "app/app.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "app/script.h"
#include "app/tab_strip.h"
#include "app/title_strip.h"
#include "base/string.h"
#include "text/line_hash.h"
#include "text/unicode.h"

constexpr uint64_t APP_SETTINGS_ARENA_SIZE = 1ull << 20;
constexpr uint64_t APP_MAIN_LOOP_STACK_SIZE = 16ull << 20;
constexpr uint32_t APP_FETCHED_EVENT_LIMIT = 256;
constexpr uint64_t APP_SYNTAX_BUDGET_NANOSECONDS = 1500000;
constexpr uint64_t APP_SYNTAX_DRAWN_BUDGET_NANOSECONDS = 250000;
// How often the progress of a running job is drawn anew, and the editor area while the syntax
// states of its document are still being computed.
constexpr uint64_t APP_PROGRESS_INTERVAL_NANOSECONDS = 100000000;

static bool option_parse_size(String text, uint32_t *width, uint32_t *height) {
    uint64_t separator = string_find_byte(text, 'x', 0);
    if (separator == INVALID_OFFSET) return false;
    uint64_t parsed_width = 0;
    uint64_t parsed_height = 0;
    if (!string_parse_uint64(string_slice(text, 0, separator), &parsed_width)) return false;
    if (!string_parse_uint64(string_slice(text, separator + 1, text.size), &parsed_height)) return false;
    if (parsed_width < 1 || parsed_width > 16384 || parsed_height < 1 || parsed_height > 16384) return false;
    *width = (uint32_t)parsed_width;
    *height = (uint32_t)parsed_height;
    return true;
}

static void option_report(StringBuilder *message, String problem, String argument) {
    string_builder_append(message, problem);
    string_builder_append(message, argument);
}

bool app_options_parse(AppOptions *options, const char *const *arguments, uint32_t argument_count, StringBuilder *message) {
    *options = {};
    options->headless_width = 1280;
    options->headless_height = 800;
    options->headless_scale_factor = 2.0f;
    bool is_path_only = false;
    for (uint32_t index = 1; index < argument_count; index += 1) {
        String argument = string_from_c_string(arguments[index]);
        bool is_option = !is_path_only && string_starts_with(argument, string_literal("--"));
        if (!is_option) {
            if (options->path_count == APP_ARGUMENT_PATH_LIMIT) {
                option_report(message, string_literal("too many paths; the first one that is not opened: "), argument);
                return false;
            }
            options->paths[options->path_count] = argument;
            options->path_count += 1;
            continue;
        }
        if (argument.size == 2) {
            is_path_only = true;
            continue;
        }
        if (string_equals(argument, string_literal("--headless"))) {
            options->is_headless = true;
            continue;
        }
        bool is_size = string_equals(argument, string_literal("--size"));
        bool is_scale = string_equals(argument, string_literal("--scale"));
        bool is_script = string_equals(argument, string_literal("--script"));
        if (!is_size && !is_scale && !is_script) {
            option_report(message, string_literal("unknown option: "), argument);
            return false;
        }
        if (index + 1 == argument_count) {
            option_report(message, string_literal("missing value for "), argument);
            return false;
        }
        index += 1;
        String value = string_from_c_string(arguments[index]);
        double scale_factor = 0.0;
        if (is_size && !option_parse_size(value, &options->headless_width, &options->headless_height)) {
            option_report(message, string_literal("--size needs <width>x<height> of 1 to 16384 pixels each, not "), value);
            return false;
        }
        if (is_scale) {
            if (!string_parse_double(value, &scale_factor) || !(scale_factor >= 1.0 && scale_factor <= 4.0)) {
                option_report(message, string_literal("--scale needs a factor from 1 to 4, not "), value);
                return false;
            }
            options->headless_scale_factor = (float)scale_factor;
        }
        if (is_script) options->script_path = value;
    }
    if (options->script_path.size > 0 && !options->is_headless) {
        string_builder_append(message, string_literal("--script needs --headless"));
        return false;
    }
    return true;
}

uint64_t app_time_nanoseconds(const App *app) {
    return app->is_headless ? app->headless_time_nanoseconds : time_now_nanoseconds();
}

// A job that ends wakes the main loop, so the paths that wait need no frame of their own.
static void app_open_argument_paths(App *app) {
    while (app->opened_argument_path_count < app->options.path_count &&
           JOB_LIMIT - minimum(app->jobs.started_count, JOB_LIMIT) >= APP_ARGUMENT_JOB_RESERVE_COUNT) {
        quick_open_open_path_at_place(app, app->options.paths[app->opened_argument_path_count]);
        app->opened_argument_path_count += 1;
    }
}

void app_create(App *app, const AppOptions *options) {
    memset((void *)app, 0, sizeof(*app));
    app->options = *options;
    app->is_headless = options->is_headless;
    app->settings_arena = arena_create(APP_SETTINGS_ARENA_SIZE);
    app->frame_arena = arena_create(APP_FRAME_ARENA_SIZE);
    app->waiting_events = array_create<PlatformEvent>(APP_WAITING_EVENT_LIMIT);
    app->waiting_text = arena_create(APP_WAITING_TEXT_SIZE_LIMIT);
    app->settings_watch_id = INVALID_INDEX;
    app->active_project_index = INVALID_INDEX;
    app->asked_document_index = INVALID_INDEX;
    app->check_job_index = INVALID_INDEX;
    app->is_side_panel_visible = true;
    app->side_panel_cell_count = SIDE_PANEL_CELL_COUNT_DEFAULT;
    app->next_due_nanoseconds = UINT64_MAX;
    jobs_create(app);
    app->window = platform_window_state();
    draw_list_create(&app->draw_list);
    ui_create(&app->ui);
    app_read_settings(app);
    app->pointer_shape = PointerShape::Arrow;
    app->is_draw_needed = true;
    app->is_caret_visible = true;
    editing_create(app);
    find_strip_create(app);
    quick_open_create(app);
    session_create(app);
    app_open_argument_paths(app);
}

void app_destroy(App *app) {
    app->is_closing = true;
    if (app->settings_watch_id != INVALID_INDEX) platform_unwatch_directory(app->settings_watch_id);
    session_destroy(app);
    jobs_destroy(app);
    projects_destroy(app);
    quick_open_destroy(app);
    find_strip_destroy(app);
    editing_destroy(app);
    app_documents_destroy(app);
    glyph_atlas_destroy(&app->atlas);
    ui_destroy(&app->ui);
    draw_list_destroy(&app->draw_list);
    arena_destroy(&app->waiting_text);
    array_destroy(&app->waiting_events);
    arena_destroy(&app->frame_arena);
    arena_destroy(&app->settings_arena);
    memset((void *)app, 0, sizeof(*app));
}

uint32_t app_draw_text(App *app, float x, float y, String text, ThemeColor color, FontStyle style, uint32_t cell_limit) {
    if (cell_limit == 0) return 0;
    uint32_t cell = 0;
    uint64_t offset = 0;
    uint64_t cut_offset = 0;
    while (offset < text.size) {
        Cluster cluster = cluster_next(text.data + offset, text.size - offset);
        uint32_t cell_count = maximum<uint32_t>(cluster.cell_count, 1);
        if (cell + cell_count > cell_limit) break;
        if (cell + cell_count <= cell_limit - 1) cut_offset = offset + cluster.size;
        cell += cell_count;
        offset += cluster.size;
    }
    if (offset == text.size) return ui_text(&app->ui, x, y, text, color, style, cell_limit);
    uint32_t used_cell_count = ui_text(&app->ui, x, y, string_slice(text, 0, cut_offset), color, style, cell_limit - 1);
    float ellipsis_x = x + (float)used_cell_count * app->ui.metrics.cell_width;
    ui_text(&app->ui, ellipsis_x, y, string_literal("\xE2\x80\xA6"), color, style, 1);
    return used_cell_count + 1;
}

static bool app_take_chosen_path(App *app, Arena *arena, String *path) {
    ScriptState *script = &app->script;
    if (!script->has_chosen_path) return false;
    script->has_chosen_path = false;
    script->panel_drawn_frame_count = app->drawn_frame_count;
    *path = string_copy({script->chosen_path, script->chosen_path_size}, arena);
    return path->data != nullptr;
}

bool app_choose_open_path(App *app, Arena *arena, String *path) {
    *path = {};
    if (app->script.has_chosen_path) return app_take_chosen_path(app, arena, path);
    return platform_choose_open_path(arena, path);
}

bool app_choose_save_path(App *app, String suggested_directory, String suggested_name, Arena *arena, String *path) {
    *path = {};
    if (app->script.has_chosen_path) return app_take_chosen_path(app, arena, path);
    return platform_choose_save_path(suggested_directory, suggested_name, arena, path);
}

void app_defer_command(App *app, Command command) {
    if (app->deferred_command_count == APP_DEFERRED_COMMAND_LIMIT) return;
    app->deferred_commands[app->deferred_command_count] = command;
    app->deferred_command_count += 1;
    app->is_draw_needed = true;
}

static float app_side_panel_divider_width(const UiMetrics *metrics) {
    return maximum(floorf(metrics->cell_width / 2.0f), 2.0f * metrics->border);
}

static void app_update_layout(App *app) {
    const UiMetrics *metrics = &app->ui.metrics;
    AppLayout *layout = &app->layout;
    float width = (float)app->window.width;
    float height = (float)app->window.height;
    *layout = {};
    layout->window = {0.0f, 0.0f, width, height};
    float strip_height = metrics->row_height + metrics->border;
    float title_height = minimum(maximum(ceilf(app->window.title_strip_height), strip_height), height);
    layout->title_strip = {0.0f, 0.0f, width, title_height};
    float status_height = minimum(strip_height, height - title_height);
    layout->status_line = {0.0f, height - status_height, width, status_height};
    float body_y = title_height;
    float body_height = height - title_height - status_height;

    float panel_width = 0.0f;
    if (app->is_side_panel_visible) {
        float divider_width = app_side_panel_divider_width(metrics);
        float wanted_width = (float)app->side_panel_cell_count * metrics->cell_width + divider_width;
        panel_width = minimum(wanted_width, floorf(width / 2.0f));
        layout->side_panel = {0.0f, body_y, panel_width, body_height};
        layout->side_panel_divider = {panel_width - minimum(divider_width, panel_width), body_y,
                                      minimum(divider_width, panel_width), body_height};
    }
    float column_x = panel_width;
    float column_width = width - panel_width;
    float tab_strip_height = minimum(strip_height, body_height);
    layout->tab_strip = {column_x, body_y, column_width, tab_strip_height};
    float find_height = minimum(maximum(find_strip_height(app), 0.0f), body_height - tab_strip_height);
    layout->find_strip = {column_x, body_y + body_height - find_height, column_width, find_height};
    layout->editor_area = {column_x, body_y + tab_strip_height, column_width, body_height - tab_strip_height - find_height};
}

// The side panel as the core draws it: background, the divider at its right edge, and the drag
// that resizes it. What is shown inside belongs to side_panel_draw.
static void app_draw_side_panel(App *app) {
    Ui *ui = &app->ui;
    const UiMetrics *metrics = &ui->metrics;
    Rectangle panel = app->layout.side_panel;
    Rectangle divider = app->layout.side_panel_divider;
    if (!(panel.width > 0.0f && panel.height > 0.0f)) return;
    draw_list_add_rectangle(ui->draw_list, panel, app->theme.colors[(uint32_t)ThemeColor::PanelBackground]);
    Rectangle inside = {panel.x, panel.y, panel.width - divider.width, panel.height};
    if (app->active_project_index != INVALID_INDEX && inside.width > 0.0f) {
        draw_list_push_clip(ui->draw_list, inside);
        side_panel_draw(app, inside);
        draw_list_pop_clip(ui->draw_list);
    }

    uint64_t divider_id = ui_id(string_literal("side panel divider"), 0);
    UiItemState state = ui_item(ui, divider_id, divider, false);
    UiPointerEvent events[UI_POINTER_EVENT_LIMIT];
    uint32_t event_count = ui_item_pointer_events(ui, divider_id, events, UI_POINTER_EVENT_LIMIT);
    uint32_t cell_count_before = app->side_panel_cell_count;
    // Whether the button is held as each event finds it: a move in front of the release of the
    // same frame still drags.
    bool is_held = state.is_pressed;
    for (uint32_t index = event_count; index > 0; index -= 1) {
        const UiPointerEvent *event = &events[index - 1];
        if (event->button != PointerButton::Left) continue;
        if (event->kind == UiPointerEventKind::Press) is_held = false;
        if (event->kind == UiPointerEventKind::Release) is_held = true;
    }
    for (uint32_t index = 0; index < event_count; index += 1) {
        const UiPointerEvent *event = &events[index];
        if (event->kind == UiPointerEventKind::Press && event->button == PointerButton::Left) {
            app->side_panel_drag_offset = divider.x - event->x;
            is_held = true;
        } else if (event->kind == UiPointerEventKind::Release && event->button == PointerButton::Left) {
            is_held = false;
        } else if (event->kind == UiPointerEventKind::Move && is_held) {
            float wanted_cell_count =
                floorf((event->x + app->side_panel_drag_offset - panel.x) / metrics->cell_width + 0.5f);
            float cell_limit = floorf(app->layout.window.width / 2.0f / metrics->cell_width);
            float cell_count = clamp(wanted_cell_count, (float)SIDE_PANEL_CELL_COUNT_MINIMUM,
                                     maximum(cell_limit, (float)SIDE_PANEL_CELL_COUNT_MINIMUM));
            if ((uint32_t)cell_count != app->side_panel_cell_count) {
                app->side_panel_cell_count = (uint32_t)cell_count;
                app->is_draw_needed = true;
            }
        }
    }
    if (state.is_hovered || state.is_pressed) ui->pointer_shape = PointerShape::ResizeHorizontal;
    ThemeColor color =
        state.is_pressed ? ThemeColor::Accent : (state.is_hovered ? ThemeColor::ControlBorder : ThemeColor::Border);
    draw_list_add_rectangle(ui->draw_list, divider, app->theme.colors[(uint32_t)color]);
    // After a drag that resized the panel in this frame the pointer is judged by the layout of the next one.
    if (app->side_panel_cell_count == cell_count_before) side_panel_follow_pointer(app);
}

// What the place of the editor area shows while there is nothing to edit.
static void app_draw_editor_placeholder(App *app, Rectangle rectangle, const String *lines, uint32_t line_count) {
    Ui *ui = &app->ui;
    const UiMetrics *metrics = &ui->metrics;
    draw_list_push_clip(ui->draw_list, rectangle);
    float x = rectangle.x + 2.0f * metrics->cell_width;
    float y = rectangle.y + metrics->row_height;
    float cell_limit = (rectangle.width - 4.0f * metrics->cell_width) / metrics->cell_width;
    for (uint32_t index = 0; index < line_count && cell_limit >= 1.0f; index += 1) {
        app_draw_text(app, x, y, lines[index], ThemeColor::TextDim, FontStyle::Regular,
                      (uint32_t)minimum(cell_limit, 4096.0f));
        y += metrics->row_height;
    }
    draw_list_pop_clip(ui->draw_list);
}

static void app_draw_editor_area(App *app) {
    Rectangle rectangle = app->layout.editor_area;
    if (!(rectangle.width > 0.0f && rectangle.height > 0.0f)) return;
    uint32_t tab_index = app_active_tab(app);
    if (tab_index == INVALID_INDEX) {
        const String lines[] = {
            string_literal("No file is open."),
            string_literal(""),
            string_literal("Command+O          open a file or a directory"),
            string_literal("Shift+Command+O    add a project"),
            string_literal("Command+N          new document"),
        };
        app_draw_editor_placeholder(app, rectangle, lines, 5);
        return;
    }
    const Tab *tab = &app->tabs[tab_index];
    if (!app->documents[tab->document_index].is_loaded) {
        const String lines[] = {string_literal("loading"), app_document_path(app, tab->document_index)};
        app_draw_editor_placeholder(app, rectangle, lines, 2);
        return;
    }
    editing_draw(app, tab_index, rectangle);
}

static bool event_can_wait(PlatformEventKind kind) {
    switch (kind) {
    case PlatformEventKind::KeyPress:
    case PlatformEventKind::TextInput:
    case PlatformEventKind::TextComposition:
    case PlatformEventKind::PointerPress:
    case PlatformEventKind::PointerRelease:
    case PlatformEventKind::PointerMove:
    case PlatformEventKind::PointerLeave:
    case PlatformEventKind::Scroll:
    case PlatformEventKind::WindowFocus: return true;
    default: return false;
    }
}

uint32_t app_event_capacity(const App *app) {
    uint64_t text_room = app->waiting_text.reserved_size - app->waiting_text.used_size;
    if (text_room < PLATFORM_EVENT_TEXT_SIZE_LIMIT) return 0;
    uint64_t room = app->waiting_events.capacity - app->waiting_events.count;
    return (uint32_t)minimum<uint64_t>(room, APP_FETCHED_EVENT_LIMIT);
}

static void app_keep_event(App *app, const PlatformEvent *event) {
    PlatformEvent *kept = array_append(&app->waiting_events);
    ASSERT(kept != nullptr);
    *kept = *event;
    kept->text = {};
    if (event->text.size == 0) return;
    uint8_t *text = arena_allocate(&app->waiting_text, event->text.size, 1);
    ASSERT(text != nullptr);
    memcpy(text, event->text.data, event->text.size);
    kept->text = {text, event->text.size};
}

static void app_begin_ui_frame(App *app) {
    if (app->is_ui_frame_begun) return;
    ui_begin_frame(&app->ui, &app->draw_list, &app->atlas, &app->theme);
    app->is_ui_frame_begun = true;
    app->is_draw_needed = true;
}

static void app_handle_window_event(App *app, const PlatformEvent *event) {
    switch (event->kind) {
    case PlatformEventKind::WindowResize: {
        bool is_scale_changed = event->scale_factor != app->window.scale_factor;
        WindowState state = platform_window_state();
        state.width = event->width;
        state.height = event->height;
        state.scale_factor = event->scale_factor;
        state.is_focused = app->window.is_focused;
        app->window = state;
        if (is_scale_changed) app_create_glyph_atlas(app);
        app->is_draw_needed = true;
        break;
    }
    case PlatformEventKind::QuitRequest: closing_begin_quit(app); break;
    case PlatformEventKind::PathOpen:
        app_open_path(app, event->text);
        app->is_draw_needed = true;
        break;
    case PlatformEventKind::DirectoryChange:
        app_handle_settings_directory_change(app, event);
        app_documents_handle_directory_change(app, event);
        project_files_handle_directory_change(app, event);
        project_git_handle_directory_change(app, event);
        session_handle_directory_change(app, event);
        break;
    default: break;
    }
}

// A KeyPress, TextInput or TextComposition goes to whoever has the keyboard focus; what nobody
// takes is a command of the key table or text for the editor area.
static void app_handle_key(App *app, const PlatformEvent *event) {
    app->is_draw_needed = true;
    app->caret_blink_start_nanoseconds = app_time_nanoseconds(app);
    if (question_handle_key(app, event)) return;
    if (quick_open_handle_key(app, event)) return;
    if (project_git_handle_key(app, event)) return;
    if (key_list_handle_key(app, event)) return;
    if (find_strip_handle_key(app, event)) return;
    if (side_panel_handle_key(app, event)) return;
    if (event->kind == PlatformEventKind::KeyPress) {
        const KeyBinding *binding = command_find_key_binding(event->key, event->modifiers);
        if (binding != nullptr) command_execute(app, binding->command, binding->should_extend_selection);
    } else if (app->focus != Focus::EditorArea) {
        // Text that the part with the focus did not take is nobody's.
    } else if (event->kind == PlatformEventKind::TextInput) {
        status_line_dismiss_problem(app);
        editing_insert_text(app, event->text);
    } else {
        editing_set_composition(app, event);
    }
}

// False when the event has to wait for the next frame.
static bool app_handle_input_event(App *app, const PlatformEvent *event) {
    app_begin_ui_frame(app);
    switch (event->kind) {
    case PlatformEventKind::KeyPress:
    case PlatformEventKind::TextInput:
    case PlatformEventKind::TextComposition:
        // What the pointer did earlier in this frame reaches the controls only when they are
        // drawn, so a key behind it waits for the next frame to stay behind it.
        if (app->has_frame_pointer_events) return false;
        app_handle_key(app, event);
        session_request_write(app);
        return true;
    case PlatformEventKind::WindowFocus:
        if (!ui_handle_event(&app->ui, event)) return false;
        app->window.is_focused = event->is_focused;
        if (event->is_focused) app_documents_check_files(app);
        app->caret_blink_start_nanoseconds = app_time_nanoseconds(app);
        app->is_draw_needed = true;
        return true;
    default:
        if (!ui_handle_event(&app->ui, event)) return false;
        app->has_frame_pointer_events = true;
        if (event->kind == PlatformEventKind::PointerPress) {
            app->caret_blink_start_nanoseconds = app_time_nanoseconds(app);
            status_line_dismiss_problem(app);
        }
        if (event->kind == PlatformEventKind::PointerPress || event->kind == PlatformEventKind::PointerRelease ||
            event->kind == PlatformEventKind::Scroll ||
            (event->kind == PlatformEventKind::PointerMove && app->ui.pressed_item_id != 0)) {
            session_request_write(app);
        }
        return true;
    }
}

static void app_handle_events(App *app, const PlatformEvent *events, uint32_t event_count) {
    bool is_blocked = app->is_input_held;
    if (!is_blocked) {
        uint64_t handled_count = 0;
        // A command may begin a hold itself (an undo that is unfinished): what is behind it waits.
        while (handled_count < app->waiting_events.count && !app->is_input_held &&
               app_handle_input_event(app, &app->waiting_events.items[handled_count])) {
            handled_count += 1;
        }
        array_remove(&app->waiting_events, 0, handled_count);
        is_blocked = app->waiting_events.count > 0;
        if (!is_blocked) arena_rewind(&app->waiting_text, 0);
    }
    for (uint32_t index = 0; index < event_count; index += 1) {
        const PlatformEvent *event = &events[index];
        if (!event_can_wait(event->kind)) {
            app_handle_window_event(app, event);
        } else if (is_blocked || app->is_input_held || !app_handle_input_event(app, event)) {
            is_blocked = true;
            app_keep_event(app, event);
        }
    }
}

static void app_draw(App *app) {
    app_begin_ui_frame(app);
    app->is_draw_needed = false;
    app_update_layout(app);
    glyph_atlas_begin_frame(&app->atlas, app->is_headless ? UINT64_MAX : APP_RASTERIZATION_BUDGET_NANOSECONDS);
    draw_list_begin(&app->draw_list, app->layout.window.width, app->layout.window.height);
    app->ui.is_caret_visible = app->is_caret_visible;

    title_strip_draw(app, app->layout.title_strip);
    app_draw_side_panel(app);
    tab_strip_draw(app, app->layout.tab_strip);
    app_draw_editor_area(app);
    if (app->layout.find_strip.height > 0.0f) find_strip_draw(app, app->layout.find_strip);
    status_line_draw(app, app->layout.status_line);
    quick_open_draw(app, app->layout.window);
    project_git_draw(app, app->layout.window);
    key_list_draw(app, app->layout.window);
    find_strip_draw_popup(app, app->layout.window);
    question_draw(app, app->layout.window);

    ui_end_frame(&app->ui);
    uint64_t render_start = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
    platform_render(&app->draw_list, &app->atlas, app->theme.colors[(uint32_t)ThemeColor::EditorBackground]);
    app->frame_times.render_nanoseconds = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - render_start;
    app->drawn_frame_count += 1;
    if (app->ui.pointer_shape != app->pointer_shape) {
        app->pointer_shape = app->ui.pointer_shape;
        platform_set_pointer_shape(app->pointer_shape);
    }
    Rectangle text_input = app->ui.text_input_rectangle;
    if (text_input.height <= 0.0f) text_input = app->editing.main_caret_rectangle;
    Rectangle told = app->text_input_rectangle;
    bool is_told = text_input.x == told.x && text_input.y == told.y && text_input.width == told.width &&
                   text_input.height == told.height;
    if (!is_told && text_input.height > 0.0f) {
        app->text_input_rectangle = text_input;
        platform_set_text_input_rectangle(text_input);
    }
    app->needs_another_frame = glyph_atlas_needs_another_frame(&app->atlas) || app->ui.needs_another_frame;
}

void app_request_frame(App *app) {
    app->is_work_outstanding = true;
}

void app_request_frame_at(App *app, uint64_t time_nanoseconds) {
    app->next_due_nanoseconds = minimum(app->next_due_nanoseconds, time_nanoseconds);
}

static void app_update_window_title(App *app) {
    uint8_t title_bytes[PLATFORM_TITLE_SIZE_LIMIT];
    StringBuilder title = {title_bytes, 0, sizeof(title_bytes), false};
    uint32_t tab_index = app_active_tab(app);
    if (tab_index != INVALID_INDEX) {
        string_builder_append(&title, app_document_name(app, app->tabs[tab_index].document_index));
        string_builder_append(&title, string_literal(" - "));
    }
    if (app->active_project_index != INVALID_INDEX) {
        string_builder_append(&title, path_file_name(project_path(app, app->active_project_index)));
    } else {
        string_builder_append(&title, string_literal("cx"));
    }
    bool is_same = title.size == app->window_title_size && memcmp(title_bytes, app->window_title, title.size) == 0;
    if (is_same) return;
    memcpy(app->window_title, title_bytes, title.size);
    app->window_title_size = (uint32_t)title.size;
    platform_set_window_title(string_builder_string(&title));
}

// The caret blinks only where one is shown and the window has the focus, and never in a headless
// run, whose frames must not depend on time and whose `wait` step would never end.
static void app_update_caret(App *app) {
    uint32_t tab_index = app_active_tab(app);
    bool is_tab_loaded = tab_index != INVALID_INDEX && app->documents[app->tabs[tab_index].document_index].is_loaded;
    bool has_caret =
        app->focus == Focus::EditorArea ? is_tab_loaded : app->focus != Focus::SidePanel && app->focus != Focus::Question;
    bool is_visible = true;
    if (has_caret && !app->is_headless && app->settings.should_blink_caret && app->window.is_focused) {
        uint64_t now = app_time_nanoseconds(app);
        uint64_t elapsed = now - minimum(now, app->caret_blink_start_nanoseconds);
        uint64_t phase = elapsed / APP_CARET_BLINK_NANOSECONDS;
        is_visible = phase % 2 == 0;
        app_request_frame_at(app, app->caret_blink_start_nanoseconds + (phase + 1) * APP_CARET_BLINK_NANOSECONDS);
    }
    if (is_visible != app->is_caret_visible) app->is_draw_needed = true;
    app->is_caret_visible = is_visible;
}

static void app_update(App *app, uint64_t frame_start_nanoseconds) {
    app_open_argument_paths(app);
    app_update_settings_watch(app);
    projects_update_watches(app);
    if (app->should_read_settings) {
        app->should_read_settings = false;
        app_read_settings(app);
    }
    app_documents_update_questions(app);
    closing_update(app);
    editing_update(app);
    app_documents_update_reload(app);
    project_files_update(app);
    project_git_update(app);
    side_panel_update(app);
    find_strip_update(app);
    quick_open_update(app);
    key_list_update(app);
    tabs_update_preview(app);
    session_update(app);
    if (app->is_syntax_unfinished &&
        app_time_nanoseconds(app) >= app->syntax_drawn_nanoseconds + APP_PROGRESS_INTERVAL_NANOSECONDS) {
        app->syntax_drawn_nanoseconds = app_time_nanoseconds(app);
        app->is_draw_needed = true;
    }
    uint64_t used_nanoseconds = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - frame_start_nanoseconds;
    uint64_t syntax_budget = APP_SYNTAX_BUDGET_NANOSECONDS - minimum(used_nanoseconds, APP_SYNTAX_BUDGET_NANOSECONDS);
    if (app->is_draw_needed) syntax_budget = 0;
    bool is_syntax_pass_unfinished =
        app_documents_update_syntax(app, maximum(syntax_budget, APP_SYNTAX_DRAWN_BUDGET_NANOSECONDS));
    used_nanoseconds = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - frame_start_nanoseconds;
    // The pass that ends the work may have filled the frame up: the next frame draws the colors then.
    bool is_frame_full = !app->is_draw_needed && used_nanoseconds > APP_SYNTAX_DRAWN_BUDGET_NANOSECONDS;
    if (is_syntax_pass_unfinished || (app->is_syntax_unfinished && is_frame_full)) {
        app_request_frame(app);
        app->is_syntax_unfinished = true;
    } else if (app->is_syntax_unfinished) {
        app->is_syntax_unfinished = false;
        app->is_draw_needed = true;
    }
    app_update_caret(app);
    app_update_window_title(app);

    // The progress of the jobs the user waits for is drawn from time to time while they run.
    bool has_shown_job = false;
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT && !has_shown_job; index += 1) {
        const AppDocument *entry = &app->documents[index];
        has_shown_job = entry->is_used && (entry->load_job_index != INVALID_INDEX || entry->save_job_index != INVALID_INDEX);
    }
    if (has_shown_job && !app->is_headless) {
        uint64_t now = app_time_nanoseconds(app);
        if (now >= app->progress_drawn_nanoseconds + APP_PROGRESS_INTERVAL_NANOSECONDS) {
            app->progress_drawn_nanoseconds = now;
            app->is_draw_needed = true;
        }
        app_request_frame_at(app, app->progress_drawn_nanoseconds + APP_PROGRESS_INTERVAL_NANOSECONDS);
    }
}

void app_run_frame(App *app, const PlatformEvent *events, uint32_t event_count) {
    if (app->is_headless) app->headless_time_nanoseconds += APP_HEADLESS_FRAME_NANOSECONDS;
    app->is_ui_frame_begun = false;
    app->has_frame_pointer_events = false;
    if (app->needs_another_frame) app->is_draw_needed = true;
    app->needs_another_frame = false;
    app->frame_times = {};
    uint64_t events_start = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
    app_handle_events(app, events, event_count);
    uint64_t update_start = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
    jobs_take_finished(app);
    if (app->jobs.taken_changed_count > 0) app->is_draw_needed = true;
    app->is_input_held = false;
    app->is_work_outstanding = false;
    app->next_due_nanoseconds = UINT64_MAX;
    app_update(app, events_start);
    uint64_t draw_start = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
    if (app->is_draw_needed && !app->should_quit) {
        app_draw(app);
        uint64_t draw_end = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        app->frame_times.draw_nanoseconds = draw_end - draw_start - app->frame_times.render_nanoseconds;
    }
    app->frame_times.events_nanoseconds = update_start - events_start;
    app->frame_times.update_nanoseconds = draw_start - update_start;
    arena_rewind(&app->frame_arena, 0);
    Command commands[APP_DEFERRED_COMMAND_LIMIT];
    uint32_t command_count = app->deferred_command_count;
    memcpy(commands, app->deferred_commands, sizeof(commands));
    app->deferred_command_count = 0;
    for (uint32_t index = 0; index < command_count; index += 1) command_execute(app, commands[index], false);
    closing_save_untitled_document(app);
}

double app_wait_timeout_seconds(const App *app) {
    if (app->should_quit || app->is_draw_needed || app->needs_another_frame) return 0.0;
    if (app->waiting_events.count > 0 && !app->is_input_held) return 0.0;
    if (app->is_work_outstanding) return 0.0;
    if (app->next_due_nanoseconds == UINT64_MAX) return -1.0;
    uint64_t now = app_time_nanoseconds(app);
    return app->next_due_nanoseconds <= now ? 0.0 : (double)(app->next_due_nanoseconds - now) / 1.0e9;
}

void app_run_main_loop(App *app) {
    PlatformEvent events[APP_FETCHED_EVENT_LIMIT];
    while (!app->should_quit) {
        uint32_t event_count = platform_wait_events(events, app_event_capacity(app), app_wait_timeout_seconds(app));
        app_run_frame(app, events, event_count);
    }
}

void app_run_until_idle(App *app) {
    PlatformEvent events[APP_FETCHED_EVENT_LIMIT];
    while (!app->should_quit) {
        double timeout_seconds = app_wait_timeout_seconds(app);
        bool has_jobs = app->jobs.started_count > 0;
        if (timeout_seconds < 0.0 && !has_jobs) break;
        if (timeout_seconds > 0.0 && !has_jobs) {
            app->headless_time_nanoseconds = maximum(app->headless_time_nanoseconds, app->next_due_nanoseconds);
        }
        // With nothing to do before a job finishes, its worker wakes the wait.
        double wait_seconds = timeout_seconds != 0.0 && has_jobs ? -1.0 : 0.0;
        uint32_t event_count = platform_wait_events(events, app_event_capacity(app), wait_seconds);
        app_run_frame(app, events, event_count);
    }
}

static App main_app;
static AppOptions main_options;

static void *app_main_loop_thread_entry(void *) {
    app_create(&main_app, &main_options);
    app_run_main_loop(&main_app);
    app_destroy(&main_app);
    platform_stop_system_loop();
    return nullptr;
}

int32_t app_main(const char *const *arguments, uint32_t argument_count) {
    uint8_t message_bytes[1024];
    StringBuilder message = {message_bytes, 0, sizeof(message_bytes), false};
    if (!app_options_parse(&main_options, arguments, argument_count, &message)) {
        fprintf(stderr, "cx: %.*s\n", (int)message.size, (const char *)message.data);
        return 1;
    }

    // Lines with equal hashes can be constructed for a secret that is known (text/line_hash.h).
    uint64_t secret = 0;
    arc4random_buf(&secret, sizeof(secret));
    line_hash_set_secret(secret);

    PlatformOptions platform_options = {};
    platform_options.window_title = string_literal("cx");
    platform_options.is_headless = main_options.is_headless;
    platform_options.headless_width = main_options.headless_width;
    platform_options.headless_height = main_options.headless_height;
    platform_options.headless_scale_factor = main_options.headless_scale_factor;
    if (!platform_create(&platform_options)) {
        fprintf(stderr, "cx: the system gives no window or no Metal device\n");
        return 1;
    }

    int32_t exit_code = 0;
    if (main_options.is_headless) {
        app_create(&main_app, &main_options);
        app_run_until_idle(&main_app);
        message.size = 0;
        if (main_options.script_path.size > 0 && !script_run_file(&main_app, main_options.script_path, &message)) {
            fprintf(stderr, "cx: %.*s\n", (int)message.size, (const char *)message.data);
            exit_code = 1;
        }
        app_destroy(&main_app);
    } else {
        pthread_attr_t attributes;
        pthread_t thread;
        bool is_started = pthread_attr_init(&attributes) == 0 &&
                          pthread_attr_setstacksize(&attributes, APP_MAIN_LOOP_STACK_SIZE) == 0 &&
                          pthread_create(&thread, &attributes, app_main_loop_thread_entry, nullptr) == 0;
        if (is_started) {
            platform_run_system_loop();
            pthread_join(thread, nullptr);
        } else {
            fprintf(stderr, "cx: the main loop thread could not be started\n");
            exit_code = 1;
        }
    }
    platform_destroy();
    return exit_code;
}
