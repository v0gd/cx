#include "app/app.h"

#include <sys/stat.h>

float app_font_size(const App *app) {
    float font_size = app->settings.font_size > 0.0f ? app->settings.font_size : app->theme.font_size;
    if (app->chosen_font_size > 0.0f) font_size = app->chosen_font_size;
    return minimum(maximum(font_size, FONT_SIZE_MINIMUM), FONT_SIZE_MAXIMUM);
}

void app_create_glyph_atlas(App *app) {
    glyph_atlas_destroy(&app->atlas);
    glyph_atlas_create(&app->atlas, app->settings.font_family, app_font_size(app), app->window.scale_factor,
                       app->settings.row_height_factor);
    app->ui.metrics = ui_metrics(&app->atlas);
    app->is_draw_needed = true;
}

// What was wrong with the settings and the theme, one part per file or failure, with "; " between
// the parts.
struct SettingsReport {
    uint8_t text[STATUS_MESSAGE_SIZE_LIMIT];
    uint64_t text_size;
};

static StringBuilder settings_report_begin(SettingsReport *report) {
    StringBuilder text = {report->text, report->text_size, sizeof(report->text), false};
    if (text.size > 0) string_builder_append(&text, string_literal("; "));
    return text;
}

static void settings_report_end(SettingsReport *report, const StringBuilder *text) {
    report->text_size = text->size;
}

static void settings_report_add_problems(SettingsReport *report, String file_name, const KeyValueProblems *problems) {
    if (problems->count == 0) return;
    StringBuilder text = settings_report_begin(report);
    string_builder_append(&text, file_name);
    if (problems->count + problems->dropped_count > 1) {
        string_builder_append(&text, string_literal(": lines "));
        for (uint32_t index = 0; index < problems->count; index += 1) {
            if (index > 0) string_builder_append(&text, string_literal(", "));
            string_builder_append_uint64(&text, problems->items[index].line_number);
        }
        if (problems->dropped_count > 0) {
            string_builder_append(&text, string_literal(" and "));
            string_builder_append_uint64(&text, problems->dropped_count);
            string_builder_append(&text, string_literal(" more"));
        }
        string_builder_append(&text, string_literal(" cannot be used;"));
    }
    string_builder_append(&text, string_literal(" line "));
    string_builder_append_uint64(&text, problems->items[0].line_number);
    string_builder_append(&text, string_literal(": "));
    string_builder_append(&text, problems->items[0].text);
    settings_report_end(report, &text);
}

static void settings_report_add_failure(SettingsReport *report, String prefix, String name, FileResult result) {
    StringBuilder text = settings_report_begin(report);
    string_builder_append(&text, prefix);
    string_builder_append(&text, name);
    string_builder_append(&text, string_literal(": "));
    file_result_append_message(&text, result);
    settings_report_end(report, &text);
}

// A theme name becomes a file name: it must not lead out of the themes directory.
static bool theme_name_is_file_name(String name) {
    if (name.size == 0 || name.size > 128 || name.data[0] == '.') return false;
    for (uint64_t index = 0; index < name.size; index += 1) {
        if (name.data[index] == '/' || name.data[index] == 0) return false;
    }
    return true;
}

// `*text_hash` tells one theme file from another: the bytes that were read, or why none were.
static void app_read_theme(App *app, String settings_directory, SettingsReport *report, uint64_t *text_hash) {
    Arena *scratch = &app->frame_arena;
    String name = app->settings.theme_name;
    *text_hash = 0;
    if (theme_set_built_in(&app->theme, name)) return;
    bool has_dark_theme = theme_set_built_in(&app->theme, string_literal("dark"));
    ASSERT(has_dark_theme);
    FileResult result = theme_name_is_file_name(name) ? FileResult::Ok : FileResult::NotFound;
    String text = {};
    if (result == FileResult::Ok) {
        StringBuilder path = string_builder_create(settings_directory.size + name.size + 32, scratch);
        string_builder_append(&path, settings_directory);
        string_builder_append(&path, string_literal("/themes/"));
        string_builder_append(&path, name);
        string_builder_append(&path, string_literal(".theme"));
        result = path.is_truncated || path.capacity == 0
                     ? FileResult::ArenaFull
                     : file_read_all(string_builder_string(&path), THEME_FILE_SIZE_LIMIT, scratch, &text);
    }
    *text_hash = hash_bytes(text.data, text.size) + (uint64_t)result + 1;
    if (result != FileResult::Ok) {
        settings_report_add_failure(report, string_literal("the dark theme is used, cannot read theme "), name, result);
        return;
    }
    KeyValueProblems problems = {};
    theme_parse(&app->theme, string_copy(name, &app->settings_arena), text, &app->settings_arena, &problems);
    StringBuilder file_name = string_builder_create(name.size + 16, scratch);
    string_builder_append(&file_name, string_literal("theme "));
    string_builder_append(&file_name, name);
    settings_report_add_problems(report, string_builder_string(&file_name), &problems);
}

void app_read_settings(App *app) {
    Arena *scratch = &app->frame_arena;
    uint64_t used_size = scratch->used_size;
    SettingsReport report = {};
    // The atlas and its glyphs are kept when what is read asks for the font it was created for.
    bool has_atlas = app->atlas.cell_width > 0.0f;
    float atlas_font_size = app_font_size(app);
    float atlas_row_height_factor = app->settings.row_height_factor;
    String atlas_font_family = string_copy(app->settings.font_family, scratch);
    if (app->settings.font_family.size > 0 && atlas_font_family.data == nullptr) has_atlas = false;
    bool is_soft_wrap_toggled = app->settings.should_wrap_lines != app->should_wrap_lines_by_settings;
    arena_rewind(&app->settings_arena, 0);
    settings_set_defaults(&app->settings);
    String directory = {};
    String text = {};
    FileResult result = user_directory_path(UserDirectory::Settings, scratch, &directory);
    if (result == FileResult::Ok) {
        String resolved_directory = {};
        if (app->settings_watch_id == INVALID_INDEX &&
            file_path_resolve(directory, scratch, &resolved_directory) == FileResult::Ok) {
            app->settings_watch_id = platform_watch_directory(resolved_directory);
        }
        String path = path_join(directory, string_literal("settings"), scratch);
        result =
            path.data != nullptr ? file_read_all(path, SETTINGS_FILE_SIZE_LIMIT, scratch, &text) : FileResult::ArenaFull;
    }
    if (result == FileResult::Ok) {
        KeyValueProblems problems = {};
        settings_parse(&app->settings, text, &app->settings_arena, &problems);
        settings_report_add_problems(&report, string_literal("settings"), &problems);
    } else if (result != FileResult::NotFound) {
        settings_report_add_failure(&report, string_literal("the default settings are used, cannot read "),
                                    string_literal("settings"), result);
    }
    uint64_t text_hash = hash_bytes(text.data, text.size) + (uint64_t)result;
    app->should_wrap_lines_by_settings = app->settings.should_wrap_lines;
    if (is_soft_wrap_toggled && text_hash == app->settings_text_hash) {
        app->settings.should_wrap_lines = !app->settings.should_wrap_lines;
    }
    uint64_t theme_text_hash = 0;
    app_read_theme(app, directory, &report, &theme_text_hash);
    bool is_read_before =
        app->has_read_settings && text_hash == app->settings_text_hash && theme_text_hash == app->theme_text_hash;
    app->has_read_settings = true;
    app->settings_text_hash = text_hash;
    app->theme_text_hash = theme_text_hash;
    bool is_atlas_kept = has_atlas && atlas_font_size == app_font_size(app) &&
                         atlas_row_height_factor == app->settings.row_height_factor &&
                         string_equals(atlas_font_family, app->settings.font_family);
    arena_rewind(scratch, used_size);

    if (!is_atlas_kept) app_create_glyph_atlas(app);
    if (app->atlas.is_fallback_font && app->settings.font_family.size > 0) {
        StringBuilder problem = settings_report_begin(&report);
        string_builder_append(&problem, string_literal("settings: the font family '"));
        string_builder_append(&problem, app->settings.font_family);
        string_builder_append(&problem, string_literal("' does not exist or is not monospaced; the system font is used"));
        settings_report_end(&report, &problem);
    }
    platform_set_window_is_dark(app->theme.is_dark);
    app_documents_apply_settings(app);
    app->is_draw_needed = true;
    if (report.text_size == 0) {
        // What an earlier read reported is put right: its message goes, unless another took its place.
        bool is_report_shown =
            app->settings_message_sequence != 0 && app->settings_message_sequence == app->status_line.message_sequence;
        if (is_report_shown) status_line_set_message(app, MessageKind::Information, {});
        app->settings_message_sequence = 0;
        return;
    }
    if (is_read_before) return;
    uint32_t sequence_before = app->status_line.message_sequence;
    status_line_set_message(app, MessageKind::Warning, {report.text, report.text_size});
    // Under an error that is shown the report is dropped: then no message is this read's.
    uint32_t sequence = app->status_line.message_sequence;
    app->settings_message_sequence = sequence != sequence_before ? sequence : 0;
}

void app_handle_settings_directory_change(App *app, const PlatformEvent *event) {
    if (app->settings_watch_id == INVALID_INDEX || event->watch_id != app->settings_watch_id) return;
    app->should_read_settings = true;
    app_request_frame(app);
}

void app_update_settings_watch(App *app) {
    bool is_refused = platform_watch_is_refused(app->settings_watch_id);
    bool has_gained_focus = app->window.is_focused && !app->was_window_focused_for_settings;
    app->was_window_focused_for_settings = app->window.is_focused;
    if (is_refused && has_gained_focus) app->should_read_settings = true;
    if (is_refused && !app->is_settings_watch_refused) {
        uint32_t sequence_before = app->status_line.message_sequence;
        status_line_set_message(app, MessageKind::Warning,
                                string_literal("changes of the settings are not reported: they are read when the window "
                                               "gets the focus"));
        // The same when the status line shows something heavier and dropped the message.
        uint32_t sequence = app->status_line.message_sequence;
        app->settings_watch_message_sequence = sequence != sequence_before ? sequence : 0;
    }
    if (!is_refused && app->is_settings_watch_refused) {
        if (app->settings_watch_message_sequence == app->status_line.message_sequence) {
            status_line_set_message(app, MessageKind::Information, {});
        }
        app->settings_watch_message_sequence = 0;
    }
    app->is_settings_watch_refused = is_refused;
}

void app_open_settings(App *app) {
    Arena *scratch = &app->frame_arena;
    uint64_t used_size = scratch->used_size;
    String directory = {};
    FileIdentity identity = {};
    FileResult result = user_directory_path(UserDirectory::Settings, scratch, &directory);
    String path = result == FileResult::Ok ? path_join(directory, string_literal("settings"), scratch) : String{};
    if (result == FileResult::Ok && path.data == nullptr) result = FileResult::ArenaFull;
    if (result == FileResult::Ok) result = file_identity_read(path, &identity);
    if (result == FileResult::Ok && !identity.is_present) result = file_write_all(path, settings_default_text());
    if (result == FileResult::Ok && (identity.mode & S_IFMT) == S_IFDIR) result = FileResult::IsDirectory;
    if (result == FileResult::Ok) {
        app_open_path(app, path);
    } else {
        StringBuilder message = status_line_begin_message(app, MessageKind::Error);
        string_builder_append(&message, string_literal("cannot open the settings file: "));
        file_result_append_message(&message, result);
        status_line_end_message(app, &message);
    }
    arena_rewind(scratch, used_size);
}

void app_change_font_size(App *app, int32_t step) {
    float font_size = app_font_size(app);
    app->chosen_font_size =
        step == 0 ? 0.0f : minimum(maximum(font_size + (float)step, FONT_SIZE_MINIMUM), FONT_SIZE_MAXIMUM);
    bool is_at_limit = step != 0 && app->chosen_font_size == font_size;
    if (app_font_size(app) != font_size) app_create_glyph_atlas(app);
    StringBuilder message = status_line_begin_message(app, MessageKind::Information);
    string_builder_append(&message, string_literal("font size "));
    float new_font_size = app_font_size(app);
    bool is_whole = (float)(uint32_t)new_font_size == new_font_size;
    string_builder_append_double(&message, (double)new_font_size, is_whole ? 0 : 1);
    if (is_at_limit) {
        string_builder_append(&message, font_size == FONT_SIZE_MINIMUM ? string_literal(", the smallest")
                                                                       : string_literal(", the largest"));
    }
    status_line_end_message(app, &message);
}

void app_toggle_soft_wrap(App *app) {
    app->settings.should_wrap_lines = !app->settings.should_wrap_lines;
    status_line_set_message(app, MessageKind::Information,
                            app->settings.should_wrap_lines ? string_literal("soft wrap on")
                                                            : string_literal("soft wrap off"));
    // Rows above the caret grow or shrink: a view that showed its caret goes on showing it, and
    // one that was scrolled away from it keeps the line at its top.
    uint32_t tab_index = app_active_tab(app);
    if (tab_index != INVALID_INDEX) app->tabs[tab_index].should_scroll_to_caret = app->editing.is_main_caret_shown;
    app->is_draw_needed = true;
}
