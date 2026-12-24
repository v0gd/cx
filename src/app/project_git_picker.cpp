#include <math.h>

#include "app/app.h"
#include "app/project_git_internal.h"

static uint32_t project_git_picker_row_count(const ProjectGitBasePicker *picker) {
    return picker->is_listing ? 1 : picker->ref_count + 1;
}

// The ref of a row; null for the row of HEAD.
static const GitRef *project_git_picker_row_ref(const ProjectGitBasePicker *picker, uint32_t row) {
    if (row == picker->leading_ref_count) return nullptr;
    return &picker->refs[row < picker->leading_ref_count ? row : row - 1];
}

static String project_git_picker_row_name(const ProjectGitBasePicker *picker, uint32_t row) {
    const GitRef *ref = project_git_picker_row_ref(picker, row);
    return ref == nullptr ? string_literal("HEAD") : ref->name;
}

static bool project_git_ref_is_leading(const GitRef *ref) {
    String name = ref->name;
    if (ref->kind == GitRefKind::RemoteBranch) {
        uint64_t slash_offset = string_find_byte(name, '/', 0);
        if (slash_offset == INVALID_OFFSET) return false;
        name = string_slice(name, slash_offset + 1, name.size);
    } else if (ref->kind != GitRefKind::LocalBranch) {
        return false;
    }
    return string_equals(name, string_literal("main")) || string_equals(name, string_literal("master"));
}

uint32_t project_git_picker_order_refs(GitRef *refs, uint32_t ref_count) {
    GitRef leading_refs[PROJECT_GIT_PICKER_LEADING_REF_LIMIT];
    uint32_t leading_indices[PROJECT_GIT_PICKER_LEADING_REF_LIMIT];
    uint32_t leading_count = 0;
    for (uint32_t index = 0; index < ref_count && leading_count < PROJECT_GIT_PICKER_LEADING_REF_LIMIT; index += 1) {
        if (!project_git_ref_is_leading(&refs[index])) continue;
        leading_refs[leading_count] = refs[index];
        leading_indices[leading_count] = index;
        leading_count += 1;
    }
    if (leading_count == 0) return 0;
    // The others move back over the places of the leading ones, from the end.
    uint32_t next_index = ref_count;
    uint32_t skipped_count = 0;
    for (uint32_t index = ref_count; index > 0; index -= 1) {
        if (skipped_count < leading_count && leading_indices[leading_count - 1 - skipped_count] == index - 1) {
            skipped_count += 1;
            continue;
        }
        next_index -= 1;
        refs[next_index] = refs[index - 1];
    }
    for (uint32_t index = 0; index < leading_count; index += 1) refs[index] = leading_refs[index];
    return leading_count;
}

static void project_git_picker_start_filtering(ProjectGitBasePicker *picker) {
    String text = ui_text_field_text(&picker->field);
    for (uint64_t offset = 0; offset < text.size; offset += 1) {
        uint8_t byte = text.data[offset];
        picker->pattern[offset] = byte >= 'A' && byte <= 'Z' ? (uint8_t)(byte + 32) : byte;
    }
    picker->pattern_size = (uint32_t)text.size;
    picker->filtered_text_generation = picker->field.text_generation;
    picker->filter_next_row = 0;
    array_clear(&picker->matches);
    picker->selected_match_index = 0;
    picker->scroll_y = 0.0;
    picker->should_show_selection = true;
}

// True when `name` contains `pattern`, which is in lower case, ASCII letters compared without
// case. Adds the bytes it compared to `work`.
static bool project_git_name_contains(String name, String pattern, uint64_t *work) {
    if (pattern.size > name.size) return false;
    for (uint64_t start = 0; start + pattern.size <= name.size; start += 1) {
        uint64_t size = 0;
        while (size < pattern.size) {
            uint8_t byte = name.data[start + size];
            if (byte >= 'A' && byte <= 'Z') byte = (uint8_t)(byte + 32);
            if (byte != pattern.data[size]) break;
            size += 1;
        }
        *work += size + 1;
        if (size == pattern.size) return true;
    }
    return false;
}

static bool project_git_picker_row_is_choice(const ProjectGitBasePicker *picker, const ProjectGitBaseChoice *choice,
                                             uint32_t row) {
    const GitRef *ref = project_git_picker_row_ref(picker, row);
    if (ref == nullptr) return choice->kind == ProjectGitBaseKind::Head;
    return choice->kind != ProjectGitBaseKind::Head && ref->kind == choice->ref_kind &&
           string_equals(ref->name, {choice->ref_name, choice->ref_name_size});
}

static void project_git_picker_filter(App *app) {
    ProjectGitBasePicker *picker = &app->git_tables.base_picker;
    if (picker->filtered_text_generation != picker->field.text_generation) project_git_picker_start_filtering(picker);
    uint32_t row_count = project_git_picker_row_count(picker);
    if (picker->filter_next_row >= row_count) return;
    const ProjectGitBaseChoice *choice = &app->projects[picker->project_index].git.base_choice;
    String pattern = {picker->pattern, picker->pattern_size};
    uint64_t work = 0;
    while (picker->filter_next_row < row_count && work < PROJECT_GIT_PICKER_FILTER_WORK_LIMIT) {
        uint32_t row = picker->filter_next_row;
        work += 16;
        if (project_git_name_contains(project_git_picker_row_name(picker, row), pattern, &work)) {
            if (picker->should_select_choice && project_git_picker_row_is_choice(picker, choice, row)) {
                picker->selected_match_index = (uint32_t)picker->matches.count;
                picker->should_show_selection = true;
            }
            uint32_t *match = array_append(&picker->matches);
            ASSERT(match != nullptr);
            *match = row;
        }
        picker->filter_next_row += 1;
    }
    app->is_draw_needed = true;
    if (picker->filter_next_row < row_count) {
        app_request_frame(app);
    } else if (!picker->is_listing && !picker->is_list_wanted) {
        picker->should_select_choice = false;
    }
}

static void project_git_picker_start_listing(App *app) {
    ProjectGitBasePicker *picker = &app->git_tables.base_picker;
    const ProjectGit *git = &app->projects[picker->project_index].git;
    uint32_t job_index = job_allocate(app, (uint8_t)ProjectGitJobKind::RefsList);
    // No frame is asked for: a job is missing only while jobs run, and the frame that takes one
    // of them comes here again.
    if (job_index == INVALID_INDEX) return;
    Job *job = &app->jobs.items[job_index];
    ProjectGitJobParameters *parameters = &job->project_git_parameters;
    job->project_index = picker->project_index;
    parameters->repository_index = git->repository_index;
    parameters->repository = &app->git_tables.repositories[git->repository_index];
    parameters->refs_arena = &picker->arena;
    project_git_repository_add_job(app, git->repository_index);
    picker->refs = nullptr;
    picker->ref_count = 0;
    picker->leading_ref_count = 0;
    picker->is_listing = true;
    picker->list_job_index = job_index;
    picker->is_list_wanted = false;
    job_start(app, job_index, project_git_lane(git->repository_index, ProjectGitCalls::Short));
}

void project_git_picker_update(App *app) {
    ProjectGitBasePicker *picker = &app->git_tables.base_picker;
    if (!picker->is_open) return;
    const ProjectGit *git = &app->projects[picker->project_index].git;
    if (git->repository_state != ProjectGitRepositoryState::Open) {
        project_git_close_base_picker(app);
        return;
    }
    if (picker->is_list_wanted && !picker->is_listing) project_git_picker_start_listing(app);
    project_git_picker_filter(app);
}

void project_git_handle_refs_list(App *app, uint32_t job_index) {
    const Job *job = &app->jobs.items[job_index];
    const ProjectGitJobParameters *parameters = &job->project_git_parameters;
    const ProjectGitJobResult *result = &job->project_git_result;
    ProjectGitBasePicker *picker = &app->git_tables.base_picker;
    picker->is_listing = false;
    // A popup that was closed, or opened again for another project, has no use for the list.
    bool is_wanted = picker->is_open && !picker->is_list_wanted && !app->is_closing;
    bool has_list = result->result == GitResult::Ok || result->result == GitResult::LimitExceeded;
    if (is_wanted) {
        picker->refs = has_list ? result->refs : nullptr;
        picker->ref_count = has_list ? result->ref_count : 0;
        picker->leading_ref_count = has_list ? result->leading_ref_count : 0;
        picker->list_result = result->result;
        // The filter starts over with the rows there are now.
        picker->filtered_text_generation = picker->field.text_generation - 1;
        app->is_draw_needed = true;
    }
    project_git_repository_remove_job(app, parameters->repository_index);
    if (picker->is_destroy_wanted) {
        project_git_picker_destroy(app);
    } else if (!picker->is_open) {
        // What project_git_close_base_picker had to leave to the job.
        arena_rewind(&picker->arena, 0);
        arena_release_unused(&picker->arena);
    }
}

bool project_git_open_base_picker(App *app, uint32_t project_index) {
    ProjectGitBasePicker *picker = &app->git_tables.base_picker;
    const ProjectGit *git = &app->projects[project_index].git;
    if (git->repository_state != ProjectGitRepositoryState::Open) {
        StringBuilder message = project_git_begin_message(app, project_index, MessageKind::Warning);
        if (git->open_problem_size > 0) {
            string_builder_append(&message, string_literal("no base to choose, "));
            string_builder_append(&message, {git->open_problem, git->open_problem_size});
        } else {
            string_builder_append(&message, string_literal("no base to choose: the project is in no git repository"));
        }
        status_line_end_message(app, &message);
        return false;
    }
    if (picker->arena.memory == nullptr) picker->arena = arena_create(PROJECT_GIT_PICKER_ARENA_SIZE);
    if (picker->matches.items == nullptr) picker->matches = array_create<uint32_t>(PROJECT_GIT_PICKER_ROW_LIMIT);
    editing_end_composition(app);
    picker->is_open = true;
    picker->project_index = project_index;
    ui_text_field_set_text(&picker->field, {});
    picker->ref_base_kind =
        git->base_choice.kind == ProjectGitBaseKind::RefTip ? ProjectGitBaseKind::RefTip : ProjectGitBaseKind::MergeBase;
    picker->refs = nullptr;
    picker->ref_count = 0;
    picker->leading_ref_count = 0;
    picker->list_result = GitResult::Ok;
    picker->is_list_wanted = true;
    picker->is_destroy_wanted = false;
    if (picker->is_listing) job_request_cancel(app, picker->list_job_index);
    picker->should_select_choice = true;
    project_git_picker_start_filtering(picker);
    picker->focus_before = app->focus;
    app->focus = Focus::BasePicker;
    app->is_draw_needed = true;
    return true;
}

void project_git_close_base_picker(App *app) {
    ProjectGitBasePicker *picker = &app->git_tables.base_picker;
    if (!picker->is_open) return;
    picker->is_open = false;
    picker->is_list_wanted = false;
    if (picker->is_listing) {
        job_request_cancel(app, picker->list_job_index);
    } else {
        // The refs of a large repository are not kept for a popup that may never open again.
        picker->refs = nullptr;
        picker->ref_count = 0;
        picker->leading_ref_count = 0;
        arena_rewind(&picker->arena, 0);
        arena_release_unused(&picker->arena);
    }
    array_clear(&picker->matches);
    array_release_unused(&picker->matches);
    picker->filter_next_row = 0;
    if (picker->field.composition_size > 0) platform_end_text_composition();
    ui_text_field_set_composition(&picker->field, {});
    if (app->focus == Focus::BasePicker) {
        Focus focus = picker->focus_before;
        bool can_take = (focus == Focus::SidePanel && app->is_side_panel_visible) ||
                        (focus == Focus::FindStrip && app->find_strip.is_open);
        app->focus = can_take ? focus : Focus::EditorArea;
    }
    app->is_draw_needed = true;
}

void project_git_picker_destroy(App *app) {
    ProjectGitBasePicker *picker = &app->git_tables.base_picker;
    project_git_close_base_picker(app);
    // The arena is the job's until the job was taken; its handler comes back here.
    picker->is_destroy_wanted = picker->is_listing;
    if (picker->is_listing) return;
    arena_destroy(&picker->arena);
    array_destroy(&picker->matches);
    *picker = {};
}

static void project_git_picker_choose(App *app, uint32_t match_index) {
    ProjectGitBasePicker *picker = &app->git_tables.base_picker;
    if (match_index >= picker->matches.count) return;
    uint32_t row = picker->matches.items[match_index];
    uint32_t project_index = picker->project_index;
    ProjectGitBaseChoice choice = {};
    bool is_chosen = true;
    const GitRef *ref = project_git_picker_row_ref(picker, row);
    if (ref != nullptr) {
        choice.kind = picker->ref_base_kind;
        choice.ref_kind = ref->kind;
        is_chosen = ref->name.size <= PROJECT_GIT_REF_NAME_SIZE_LIMIT;
        if (is_chosen) memcpy(choice.ref_name, ref->name.data, ref->name.size);
        choice.ref_name_size = is_chosen ? (uint32_t)ref->name.size : 0;
    }
    is_chosen = is_chosen && project_git_set_base_choice(app, project_index, &choice);
    project_git_close_base_picker(app);
    if (!is_chosen) {
        StringBuilder message = project_git_begin_message(app, project_index, MessageKind::Warning);
        string_builder_append(&message, string_literal("the base stays as it is: the name of the ref is longer than "));
        string_builder_append_uint64(&message, PROJECT_GIT_REF_NAME_SIZE_LIMIT);
        string_builder_append(&message, string_literal(" bytes"));
        status_line_end_message(app, &message);
    }
}

static void project_git_picker_move_selection(ProjectGitBasePicker *picker, int64_t row_delta) {
    if (picker->matches.count == 0) return;
    int64_t last_index = (int64_t)picker->matches.count - 1;
    int64_t index = clamp((int64_t)picker->selected_match_index + row_delta, (int64_t)0, last_index);
    picker->selected_match_index = (uint32_t)index;
    picker->should_show_selection = true;
}

static void project_git_picker_handle_clipboard_key(App *app, Key key) {
    ProjectGitBasePicker *picker = &app->git_tables.base_picker;
    if (key == Key::V) {
        uint64_t used_size = app->frame_arena.used_size;
        String text = {};
        if (platform_read_clipboard_text(&app->frame_arena, &text) == ClipboardResult::Ok) {
            ui_text_field_insert_text(&picker->field, text);
        }
        arena_rewind(&app->frame_arena, used_size);
        return;
    }
    String selected_text = ui_text_field_selected_text(&picker->field);
    if (selected_text.size == 0) return;
    if (platform_write_clipboard_text(selected_text) == ClipboardResult::Ok && key == Key::X) {
        ui_text_field_insert_text(&picker->field, {});
    }
}

bool project_git_picker_handle_key(App *app, const PlatformEvent *event) {
    ProjectGitBasePicker *picker = &app->git_tables.base_picker;
    if (!picker->is_open || app->focus != Focus::BasePicker) return false;
    app->is_draw_needed = true;
    if (event->kind == PlatformEventKind::TextInput) {
        ui_text_field_insert_text(&picker->field, event->text);
        return true;
    }
    if (event->kind == PlatformEventKind::TextComposition) {
        ui_text_field_set_composition_of_event(&picker->field, event);
        return true;
    }
    if (event->kind != PlatformEventKind::KeyPress) return false;
    Key key = event->key;
    bool is_plain = (event->modifiers & (MODIFIER_COMMAND | MODIFIER_CONTROL | MODIFIER_OPTION | MODIFIER_SHIFT)) == 0;
    bool is_command = event->modifiers == MODIFIER_COMMAND;
    int64_t page_row_count = PROJECT_GIT_PICKER_LIST_ROW_COUNT - 1;
    const KeyBinding *binding = command_find_key_binding(key, event->modifiers);
    if ((is_plain && key == Key::Escape) || (binding != nullptr && binding->command == Command::ChooseBase)) {
        project_git_close_base_picker(app);
    } else if (is_plain && key == Key::Return) {
        project_git_picker_choose(app, picker->selected_match_index);
    } else if (is_plain && key == Key::Tab) {
        picker->ref_base_kind = picker->ref_base_kind == ProjectGitBaseKind::MergeBase ? ProjectGitBaseKind::RefTip
                                                                                       : ProjectGitBaseKind::MergeBase;
    } else if (is_plain && key == Key::Up) {
        project_git_picker_move_selection(picker, -1);
    } else if (is_plain && key == Key::Down) {
        project_git_picker_move_selection(picker, 1);
    } else if (is_plain && key == Key::PageUp) {
        project_git_picker_move_selection(picker, -page_row_count);
    } else if (is_plain && key == Key::PageDown) {
        project_git_picker_move_selection(picker, page_row_count);
    } else if ((is_plain && key == Key::Home) || (is_command && key == Key::Up)) {
        project_git_picker_move_selection(picker, -(int64_t)PROJECT_GIT_PICKER_ROW_LIMIT);
    } else if ((is_plain && key == Key::End) || (is_command && key == Key::Down)) {
        project_git_picker_move_selection(picker, PROJECT_GIT_PICKER_ROW_LIMIT);
    } else if (is_command && (key == Key::V || key == Key::C || key == Key::X)) {
        project_git_picker_handle_clipboard_key(app, key);
    } else {
        ui_text_field_handle_key(&picker->field, key, event->modifiers);
    }
    return true;
}

static String project_git_picker_row_kind(const ProjectGitBasePicker *picker, uint32_t row) {
    const GitRef *ref = project_git_picker_row_ref(picker, row);
    if (ref == nullptr) return string_literal("the last commit");
    switch (ref->kind) {
    case GitRefKind::LocalBranch: return string_literal("branch");
    case GitRefKind::RemoteBranch: return string_literal("remote branch");
    case GitRefKind::Tag: return string_literal("tag");
    }
    return {};
}

// What the bottom row says about the list, in `bytes` of STATUS_ITEM_SIZE_LIMIT.
static String project_git_picker_note(const ProjectGitBasePicker *picker, uint8_t *bytes) {
    StringBuilder note = {bytes, 0, STATUS_ITEM_SIZE_LIMIT, false};
    bool has_failed = picker->list_result != GitResult::Ok && picker->list_result != GitResult::LimitExceeded;
    if (picker->is_listing || picker->is_list_wanted) {
        string_builder_append(&note, string_literal("listing the refs"));
    } else if (has_failed) {
        string_builder_append(&note, string_literal("no refs: "));
        git_result_append_message(&note, picker->list_result);
    } else {
        string_builder_append_uint64(&note, picker->matches.count);
        string_builder_append(&note, string_literal(" of "));
        string_builder_append_uint64(&note, (uint64_t)picker->ref_count + 1);
        if (picker->list_result == GitResult::LimitExceeded)
            string_builder_append(&note, string_literal(", more refs left out"));
    }
    return string_builder_string(&note);
}

// The two buttons that say what a ref gives. Returns the width they take.
static float project_git_picker_draw_kind_buttons(App *app, float x, float y) {
    ProjectGitBasePicker *picker = &app->git_tables.base_picker;
    Ui *ui = &app->ui;
    const ProjectGitBaseKind kinds[2] = {ProjectGitBaseKind::MergeBase, ProjectGitBaseKind::RefTip};
    const String labels[2] = {string_literal("merge base"), string_literal("tip")};
    float button_x = x;
    for (uint32_t index = 0; index < 2; index += 1) {
        float width = ui_button_width(ui, labels[index]);
        UiButtonOptions options = {};
        options.is_active = picker->ref_base_kind == kinds[index];
        Rectangle rectangle = {button_x, y, width, ui->metrics.row_height};
        if (ui_button(ui, ui_id(string_literal("base picker kind"), index), rectangle, labels[index], options)) {
            picker->ref_base_kind = kinds[index];
            app->is_draw_needed = true;
        }
        button_x += width + ui->metrics.cell_width;
    }
    return button_x - x;
}

// The rows that are visible. Returns the index in `matches` of a row that was chosen with the
// pointer, or INVALID_INDEX.
static uint32_t project_git_picker_draw_list(App *app, Rectangle list) {
    ProjectGitBasePicker *picker = &app->git_tables.base_picker;
    Ui *ui = &app->ui;
    const UiMetrics *metrics = &ui->metrics;
    const ProjectGitBaseChoice *choice = &app->projects[picker->project_index].git.base_choice;
    uint64_t list_id = ui_id(string_literal("base picker list"), 0);
    uint64_t match_count = picker->matches.count;
    double content_height = (double)match_count * (double)metrics->row_height;
    double scroll_limit = maximum(content_height - (double)list.height, 0.0);

    ui_item(ui, list_id, list, true);
    float delta_x = 0.0f;
    float delta_y = 0.0f;
    if (ui_item_scroll(ui, list_id, &delta_x, &delta_y)) picker->scroll_y -= (double)delta_y;
    if (picker->should_show_selection && match_count > 0) {
        double row_y = (double)picker->selected_match_index * (double)metrics->row_height;
        picker->scroll_y = clamp(picker->scroll_y, row_y + (double)metrics->row_height - (double)list.height, row_y);
    }
    picker->should_show_selection = false;

    float scrollbar_width = floorf(metrics->cell_width * 1.5f);
    Rectangle track = {list.x + list.width - scrollbar_width, list.y, scrollbar_width, list.height};
    Rectangle rows = {list.x, list.y, list.width - scrollbar_width, list.height};
    double scroll_fraction = scroll_limit > 0.0 ? clamp(picker->scroll_y / scroll_limit, 0.0, 1.0) : 0.0;
    double visible_fraction = content_height > 0.0 ? (double)list.height / content_height : 1.0;
    if (ui_scrollbar(ui, ui_id(string_literal("base picker scrollbar"), 0), track, visible_fraction, &scroll_fraction)) {
        picker->scroll_y = scroll_fraction * scroll_limit;
    }

    uint32_t chosen_match_index = INVALID_INDEX;
    uint32_t cell_count = (uint32_t)maximum(rows.width / metrics->cell_width, 0.0f);
    draw_list_push_clip(ui->draw_list, rows);
    UiListLayout layout = ui_list_layout(ui, rows, match_count, &picker->scroll_y);
    for (uint32_t index = 0; index < layout.row_count; index += 1) {
        uint32_t match_index = (uint32_t)layout.first_row + index;
        uint32_t row = picker->matches.items[match_index];
        Rectangle rectangle = {rows.x, layout.first_row_y + (float)index * metrics->row_height, rows.width,
                               metrics->row_height};
        UiItemState state = ui_list_row(ui, ui_id(string_literal("base picker row"), row), rectangle,
                                        match_index == picker->selected_match_index);
        if (state.was_activated) chosen_match_index = match_index;
        float text_y = rectangle.y + metrics->padding_y;
        if (project_git_picker_row_is_choice(picker, choice, row)) {
            ui_text(ui, rectangle.x + metrics->padding_x, text_y, string_literal("\xE2\x80\xA2"), ThemeColor::AccentText,
                    FontStyle::Regular, 1);
        }
        // Two cells for the mark, the kind at the right, the name in what is between.
        String kind = project_git_picker_row_kind(picker, row);
        uint32_t kind_cell_count = text_cell_count(kind);
        if (cell_count < kind_cell_count + 8) continue;
        float kind_x = rectangle.x + rectangle.width - metrics->padding_x - (float)kind_cell_count * metrics->cell_width;
        ui_text(ui, kind_x, text_y, kind, ThemeColor::TextDim, FontStyle::Regular, kind_cell_count);
        app_draw_text(app, rectangle.x + metrics->padding_x + 2.0f * metrics->cell_width, text_y,
                      project_git_picker_row_name(picker, row), ThemeColor::Text, FontStyle::Regular,
                      cell_count - kind_cell_count - 5);
    }
    draw_list_pop_clip(ui->draw_list);
    return chosen_match_index;
}

void project_git_picker_draw(App *app, Rectangle) {
    ProjectGitBasePicker *picker = &app->git_tables.base_picker;
    if (!picker->is_open) return;
    Ui *ui = &app->ui;
    const UiMetrics *metrics = &ui->metrics;
    Rectangle popup = app_popup_rectangle(app, PROJECT_GIT_PICKER_CELL_COUNT, PROJECT_GIT_PICKER_LIST_ROW_COUNT + 4);

    bool was_pressed_outside = ui_popup_begin(ui, ui_id(string_literal("base picker"), 0), popup);
    float margin_y = floorf(metrics->row_height / 2.0f);
    Rectangle inside = {popup.x + metrics->border + metrics->padding_x, popup.y + metrics->border + margin_y,
                        popup.width - 2.0f * (metrics->border + metrics->padding_x),
                        popup.height - 2.0f * (metrics->border + margin_y)};

    Rectangle field = {inside.x, inside.y, inside.width, metrics->row_height};
    bool is_focused = app->focus == Focus::BasePicker;
    ui->is_caret_visible = app->is_caret_visible;
    if (ui_text_field(ui, ui_id(string_literal("base picker field"), 0), field, &picker->field, is_focused,
                      string_literal("compare with: a part of the name of a branch or tag"))) {
        app->focus = Focus::BasePicker;
        app->is_draw_needed = true;
    }

    float bottom_y = inside.y + inside.height - metrics->row_height;
    float list_y = field.y + field.height + margin_y;
    Rectangle list = {inside.x, list_y, inside.width, maximum(bottom_y - margin_y - list_y, 0.0f)};
    uint32_t chosen_match_index = project_git_picker_draw_list(app, list);

    float buttons_width = project_git_picker_draw_kind_buttons(app, inside.x, bottom_y);
    uint8_t note_bytes[STATUS_ITEM_SIZE_LIMIT];
    String note = project_git_picker_note(picker, note_bytes);
    float note_room = inside.width - buttons_width - metrics->cell_width;
    uint32_t note_cell_count = text_cell_count(note);
    if (note_room >= (float)note_cell_count * metrics->cell_width) {
        ui_text(ui, inside.x + inside.width - (float)note_cell_count * metrics->cell_width, bottom_y + metrics->padding_y,
                note, ThemeColor::TextDim, FontStyle::Regular, note_cell_count);
    }
    ui_popup_end(ui);

    if (chosen_match_index != INVALID_INDEX) {
        project_git_picker_choose(app, chosen_match_index);
    } else if (was_pressed_outside) {
        project_git_close_base_picker(app);
    }
}
