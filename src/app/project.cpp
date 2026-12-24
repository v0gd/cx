#include "app/project.h"

#include <sys/stat.h>

#include "app/app.h"

String project_path(const App *app, uint32_t project_index) {
    const Project *project = &app->projects[project_index];
    return {project->path, project->path_size};
}

uint32_t project_find_containing(const App *app, String resolved_path) {
    uint32_t found_index = INVALID_INDEX;
    uint64_t found_size = 0;
    for (uint32_t index = 0; index < APP_PROJECT_LIMIT; index += 1) {
        if (!app->projects[index].is_used) continue;
        String directory = project_path(app, index);
        if (!path_is_inside(directory, resolved_path)) continue;
        if (found_index != INVALID_INDEX && directory.size <= found_size) continue;
        found_index = index;
        found_size = directory.size;
    }
    return found_index;
}

// A limit of the application is in the way, not the path: the name is enough to say which file
// or directory is meant, and leaves room for the reason.
static void app_report_path(App *app, String problem, String path, String reason) {
    StringBuilder message = status_line_begin_message(app, MessageKind::Error);
    string_builder_append(&message, problem);
    String name = path_file_name(path);
    status_line_append_path(&message, name.size > 0 ? name : path);
    string_builder_append(&message, reason);
    status_line_end_message(app, &message);
}

void project_select(App *app, uint32_t project_index) {
    if (app->active_project_index == project_index) return;
    editing_end_composition(app);
    app->active_project_index = project_index;
    app->should_show_active_project = true;
    app->projects[project_index].should_show_active_tab = true;
    app->is_draw_needed = true;
    session_request_write(app);
}

uint32_t project_add(App *app, String resolved_directory) {
    uint32_t free_index = INVALID_INDEX;
    for (uint32_t index = 0; index < APP_PROJECT_LIMIT; index += 1) {
        if (!app->projects[index].is_used) {
            if (free_index == INVALID_INDEX) free_index = index;
        } else if (string_equals(project_path(app, index), resolved_directory)) {
            project_select(app, index);
            return index;
        }
    }
    if (resolved_directory.size > APP_PATH_SIZE_LIMIT) {
        app_report_path(app, string_literal("cannot open "), resolved_directory, string_literal(": the path is too long"));
        return INVALID_INDEX;
    }
    if (free_index == INVALID_INDEX) {
        app_report_path(app, string_literal("cannot open "), resolved_directory,
                        string_literal(": too many projects are open; close one first"));
        return INVALID_INDEX;
    }
    Project *project = &app->projects[free_index];
    uint32_t generation = project->generation + 1;
    *project = {};
    project->is_used = true;
    project->generation = generation;
    memcpy(project->path, resolved_directory.data, resolved_directory.size);
    project->path_size = (uint32_t)resolved_directory.size;
    project->watch_id = platform_watch_directory(resolved_directory);
    app->project_order[app->project_count] = free_index;
    app->project_count += 1;
    project_files_create(app, free_index);
    project_git_create(app, free_index);
    side_panel_create(app, free_index);
    project_select(app, free_index);
    return free_index;
}

static void project_report_refused_watch(App *app, uint32_t project_index) {
    uint32_t sequence_before = app->status_line.message_sequence;
    StringBuilder message = status_line_begin_message(app, MessageKind::Warning);
    string_builder_append(&message, string_literal("changes in "));
    status_line_append_path(&message, project_path(app, project_index));
    string_builder_append(&message, string_literal(" are not reported: its files are listed again every few seconds"));
    status_line_end_message(app, &message);
    // The same when the status line shows something heavier and dropped the message.
    uint32_t sequence = app->status_line.message_sequence;
    app->projects[project_index].watch_message_sequence = sequence != sequence_before ? sequence : 0;
}

void projects_update_watches(App *app) {
    uint32_t refused_project_index = INVALID_INDEX;
    bool is_message_taken_back = false;
    for (uint32_t position = 0; position < app->project_count; position += 1) {
        uint32_t project_index = app->project_order[position];
        Project *project = &app->projects[project_index];
        bool is_refused = platform_watch_is_refused(project->watch_id);
        if (is_refused && !project->is_watch_refused) project_report_refused_watch(app, project_index);
        if (!is_refused && project->is_watch_refused) {
            if (project->watch_message_sequence == app->status_line.message_sequence) {
                status_line_set_message(app, MessageKind::Information, {});
                is_message_taken_back = true;
            }
            project->watch_message_sequence = 0;
        }
        project->is_watch_refused = is_refused;
        if (is_refused) refused_project_index = project_index;
    }
    if (is_message_taken_back && refused_project_index != INVALID_INDEX) {
        project_report_refused_watch(app, refused_project_index);
    }
}

static uint32_t project_tab_position(const Project *project, uint32_t tab_index) {
    for (uint32_t position = 0; position < project->tab_count; position += 1) {
        if (project->tab_indices[position] == tab_index) return position;
    }
    return INVALID_INDEX;
}

uint32_t app_active_tab(const App *app) {
    if (app->active_project_index == INVALID_INDEX) return INVALID_INDEX;
    const Project *project = &app->projects[app->active_project_index];
    return project->tab_count > 0 ? project->tab_indices[project->active_tab_position] : INVALID_INDEX;
}

uint32_t tab_find_for_document(const App *app, uint32_t document_index) {
    uint32_t found_index = INVALID_INDEX;
    for (uint32_t tab_index = 0; tab_index < APP_TAB_LIMIT; tab_index += 1) {
        const Tab *tab = &app->tabs[tab_index];
        if (!tab->is_used || tab->document_index != document_index) continue;
        if (tab->project_index == app->active_project_index) return tab_index;
        if (found_index == INVALID_INDEX) found_index = tab_index;
    }
    return found_index;
}

static void tab_begin_following(App *app, uint32_t tab_index) {
    Tab *tab = &app->tabs[tab_index];
    const Document *document = &app->documents[tab->document_index].document;
    tab->view.followed_change_sequence = document->change_sequence;
    tab->preview_change_sequence = document->change_sequence;
    document_diff_set_base(&tab->diff, document, DiffBaseKind::None, 0);
}

void tabs_handle_document_loaded(App *app, uint32_t document_index) {
    for (uint32_t tab_index = 0; tab_index < APP_TAB_LIMIT; tab_index += 1) {
        const Tab *tab = &app->tabs[tab_index];
        if (tab->is_used && tab->document_index == document_index) tab_begin_following(app, tab_index);
    }
}

void tab_select(App *app, uint32_t tab_index) {
    const Tab *tab = &app->tabs[tab_index];
    Project *project = &app->projects[tab->project_index];
    uint32_t position = project_tab_position(project, tab_index);
    ASSERT(position != INVALID_INDEX);
    project_select(app, tab->project_index);
    if (project->active_tab_position != position) editing_end_composition(app);
    project->active_tab_position = position;
    project->should_show_active_tab = true;
    app->is_draw_needed = true;
    session_request_write(app);
}

void tab_select_relative(App *app, int32_t step) {
    if (app->active_project_index == INVALID_INDEX) return;
    const Project *project = &app->projects[app->active_project_index];
    if (project->tab_count == 0) return;
    int64_t count = project->tab_count;
    int64_t position = (((int64_t)project->active_tab_position + step) % count + count) % count;
    tab_select(app, project->tab_indices[position]);
}

// tab_open without what it does to a preview tab; `*is_created` says whether the tab is a new one.
static uint32_t tab_find_or_open(App *app, uint32_t project_index, String resolved_path, bool *is_created) {
    Project *project = &app->projects[project_index];
    *is_created = false;
    uint32_t known_document_index = app_document_find(app, resolved_path);
    for (uint32_t position = 0; position < project->tab_count && known_document_index != INVALID_INDEX; position += 1) {
        uint32_t tab_index = project->tab_indices[position];
        if (app->tabs[tab_index].document_index != known_document_index) continue;
        tab_select(app, tab_index);
        return tab_index;
    }
    if (!project_has_room_for_tab(app, project_index)) {
        app_report_path(app, string_literal("cannot open "), resolved_path,
                        string_literal(": too many tabs are open; close one first"));
        return INVALID_INDEX;
    }
    uint32_t document_index = app_document_open(app, resolved_path);
    if (document_index == INVALID_INDEX) return INVALID_INDEX;
    *is_created = true;
    return tab_open_document(app, project_index, document_index);
}

uint32_t tab_open(App *app, uint32_t project_index, String resolved_path) {
    bool is_created = false;
    uint32_t tab_index = tab_find_or_open(app, project_index, resolved_path, &is_created);
    if (tab_index != INVALID_INDEX) tab_keep(app, tab_index);
    return tab_index;
}

uint32_t tab_open_preview(App *app, uint32_t project_index, String resolved_path) {
    bool is_created = false;
    uint32_t tab_index = tab_find_or_open(app, project_index, resolved_path, &is_created);
    if (is_created) tab_make_preview(app, tab_index);
    return tab_index;
}

uint32_t project_preview_tab(const App *app, uint32_t project_index) {
    const Project *project = &app->projects[project_index];
    for (uint32_t position = 0; position < project->tab_count; position += 1) {
        if (app->tabs[project->tab_indices[position]].is_preview) return project->tab_indices[position];
    }
    return INVALID_INDEX;
}

static bool tab_is_edited_preview(const App *app, uint32_t tab_index) {
    const Tab *tab = &app->tabs[tab_index];
    const AppDocument *entry = &app->documents[tab->document_index];
    return tab->is_preview && entry->is_loaded && entry->document.change_sequence != tab->preview_change_sequence;
}

void tab_keep(App *app, uint32_t tab_index) {
    Tab *tab = &app->tabs[tab_index];
    if (!tab->is_preview) return;
    tab->is_preview = false;
    app->is_draw_needed = true;
    session_request_write(app);
}

void tabs_update_preview(App *app) {
    for (uint32_t project_index = 0; project_index < APP_PROJECT_LIMIT; project_index += 1) {
        if (!app->projects[project_index].is_used) continue;
        uint32_t tab_index = project_preview_tab(app, project_index);
        if (tab_index != INVALID_INDEX && tab_is_edited_preview(app, tab_index)) tab_keep(app, tab_index);
    }
}

void tab_make_preview(App *app, uint32_t tab_index) {
    Tab *tab = &app->tabs[tab_index];
    if (tab->is_preview) return;
    Project *project = &app->projects[tab->project_index];
    uint32_t replaced_tab_index = project_preview_tab(app, tab->project_index);
    const AppDocument *entry = &app->documents[tab->document_index];
    tab->is_preview = true;
    if (entry->is_loaded) tab->preview_change_sequence = entry->document.change_sequence;
    app->is_draw_needed = true;
    session_request_write(app);
    if (replaced_tab_index == INVALID_INDEX) return;

    uint32_t replaced_document_index = app->tabs[replaced_tab_index].document_index;
    bool is_closing_needed = app_document_is_unsaved(app, replaced_document_index) ||
                             find_strip_replace_all_document(app) == replaced_document_index;
    bool would_closing_ask = is_closing_needed && app->documents[replaced_document_index].tab_count == 1;
    if (tab_is_edited_preview(app, replaced_tab_index) || would_closing_ask) {
        tab_keep(app, replaced_tab_index);
        return;
    }
    // The new tab goes behind the one it replaces, and takes its place when that one is closed.
    uint32_t active_tab_index = project->tab_indices[project->active_tab_position];
    uint32_t position = project_tab_position(project, tab_index);
    memmove(&project->tab_indices[position], &project->tab_indices[position + 1],
            (project->tab_count - position - 1) * sizeof(uint32_t));
    uint32_t place = project_tab_position(project, replaced_tab_index) + 1;
    memmove(&project->tab_indices[place + 1], &project->tab_indices[place],
            (project->tab_count - 1 - place) * sizeof(uint32_t));
    project->tab_indices[place] = tab_index;
    project->active_tab_position = project_tab_position(project, active_tab_index);
    tab_destroy(app, replaced_tab_index);
}

bool project_has_room_for_tab(const App *app, uint32_t project_index) {
    if (app->projects[project_index].tab_count == PROJECT_TAB_LIMIT) return false;
    for (uint32_t index = 0; index < APP_TAB_LIMIT; index += 1) {
        if (!app->tabs[index].is_used) return true;
    }
    return false;
}

uint32_t tab_open_document(App *app, uint32_t project_index, uint32_t document_index) {
    Project *project = &app->projects[project_index];
    uint32_t tab_index = INVALID_INDEX;
    for (uint32_t index = 0; index < APP_TAB_LIMIT && tab_index == INVALID_INDEX; index += 1) {
        if (!app->tabs[index].is_used) tab_index = index;
    }
    ASSERT(project->tab_count < PROJECT_TAB_LIMIT && tab_index != INVALID_INDEX);
    app_document_retain(app, document_index);

    Tab *tab = &app->tabs[tab_index];
    *tab = {};
    tab->is_used = true;
    tab->project_index = project_index;
    tab->document_index = document_index;
    view_create(&tab->view);
    document_diff_create(&tab->diff);
    hunk_details_create(&tab->hunk_details);
    if (app->documents[document_index].is_loaded) tab_begin_following(app, tab_index);
    project->tab_indices[project->tab_count] = tab_index;
    project->tab_count += 1;
    project_git_create_tab(app, tab_index);
    tab_select(app, tab_index);
    return tab_index;
}

uint32_t tab_open_untitled(App *app, uint32_t project_index) {
    if (!project_has_room_for_tab(app, project_index)) {
        status_line_set_message(app, MessageKind::Error,
                                string_literal("cannot create a document: too many tabs are open; close one first"));
        return INVALID_INDEX;
    }
    uint32_t document_index = app_document_create_untitled(app);
    if (document_index == INVALID_INDEX) return INVALID_INDEX;
    return tab_open_document(app, project_index, document_index);
}

void tab_destroy(App *app, uint32_t tab_index) {
    Tab *tab = &app->tabs[tab_index];
    Project *project = &app->projects[tab->project_index];
    uint32_t position = project_tab_position(project, tab_index);
    ASSERT(position != INVALID_INDEX);
    if (app_active_tab(app) == tab_index) editing_end_composition(app);
    session_forget_tab(app, tab_index);
    project_git_destroy_tab(app, tab_index);
    if (app->editing.unfinished_tab_index == tab_index) app->editing.unfinished_tab_index = INVALID_INDEX;
    // A closing that waits to close this tab has nothing left to close, and the slot may be another tab soon.
    if (app->closing.kind == ClosingKind::Tab && app->closing.tab_index == tab_index) closing_cancel(app);
    hunk_details_destroy(&tab->hunk_details);
    document_diff_destroy(&tab->diff);
    view_destroy(&tab->view);
    uint32_t document_index = tab->document_index;
    *tab = {};
    memmove(&project->tab_indices[position], &project->tab_indices[position + 1],
            (project->tab_count - position - 1) * sizeof(uint32_t));
    project->tab_count -= 1;
    if (project->active_tab_position > position || project->active_tab_position == project->tab_count) {
        project->active_tab_position = project->active_tab_position > 0 ? project->active_tab_position - 1 : 0;
    }
    project->should_show_active_tab = true;
    app_document_release(app, document_index);
    app->is_draw_needed = true;
    session_request_write(app);
}

bool tab_close(App *app, uint32_t tab_index) {
    uint32_t document_index = app->tabs[tab_index].document_index;
    bool is_closing_needed =
        app_document_is_unsaved(app, document_index) || find_strip_replace_all_document(app) == document_index;
    if (is_closing_needed && app->documents[document_index].tab_count == 1) {
        closing_begin_tab(app, tab_index);
        return false;
    }
    tab_destroy(app, tab_index);
    return true;
}

void tabs_close_for_document(App *app, uint32_t document_index) {
    for (uint32_t tab_index = 0; tab_index < APP_TAB_LIMIT; tab_index += 1) {
        const Tab *tab = &app->tabs[tab_index];
        if (tab->is_used && tab->document_index == document_index) tab_destroy(app, tab_index);
    }
}

bool project_close(App *app, uint32_t project_index) {
    const Project *project = &app->projects[project_index];
    uint32_t tab_counts[APP_DOCUMENT_LIMIT] = {};
    for (uint32_t position = 0; position < project->tab_count; position += 1) {
        tab_counts[app->tabs[project->tab_indices[position]].document_index] += 1;
    }
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT; index += 1) {
        if (tab_counts[index] == 0 || tab_counts[index] < app->documents[index].tab_count) continue;
        if (!app_document_is_unsaved(app, index) && find_strip_replace_all_document(app) != index) continue;
        closing_begin_project(app, project_index);
        return false;
    }
    project_destroy(app, project_index);
    return true;
}

void project_destroy(App *app, uint32_t project_index) {
    Project *project = &app->projects[project_index];
    while (project->tab_count > 0) tab_destroy(app, project->tab_indices[project->tab_count - 1]);
    side_panel_destroy(app, project_index);
    project_git_destroy(app, project_index);
    project_files_destroy(app, project_index);
    platform_unwatch_directory(project->watch_id);
    uint32_t order_position = 0;
    while (app->project_order[order_position] != project_index) order_position += 1;
    memmove(&app->project_order[order_position], &app->project_order[order_position + 1],
            (app->project_count - order_position - 1) * sizeof(uint32_t));
    app->project_count -= 1;
    project->is_used = false;
    if (project->is_watch_refused && project->watch_message_sequence != 0 &&
        project->watch_message_sequence == app->status_line.message_sequence) {
        status_line_set_message(app, MessageKind::Information, {});
        for (uint32_t position = app->project_count; position > 0; position -= 1) {
            uint32_t other_project_index = app->project_order[position - 1];
            if (!app->projects[other_project_index].is_watch_refused) continue;
            project_report_refused_watch(app, other_project_index);
            break;
        }
    }
    if (app->active_project_index == project_index) {
        app->active_project_index = INVALID_INDEX;
        if (app->project_count > 0) project_select(app, app->project_order[minimum(order_position, app->project_count - 1)]);
    }
    app->is_draw_needed = true;
    session_request_write(app);
}

void projects_destroy(App *app) {
    for (uint32_t project_index = 0; project_index < APP_PROJECT_LIMIT; project_index += 1) {
        Project *project = &app->projects[project_index];
        if (!project->is_used) continue;
        while (project->tab_count > 0) tab_destroy(app, project->tab_indices[project->tab_count - 1]);
        side_panel_destroy(app, project_index);
        project_git_destroy(app, project_index);
        project_files_destroy(app, project_index);
        platform_unwatch_directory(project->watch_id);
        project->is_used = false;
    }
    app->project_count = 0;
    app->active_project_index = INVALID_INDEX;
}

bool app_open_path(App *app, String path) {
    Arena *arena = &app->frame_arena;
    uint64_t used_size = arena->used_size;
    String resolved_path = {};
    FileIdentity identity = {};
    FileResult result = file_path_resolve(path, arena, &resolved_path);
    if (result == FileResult::Ok) result = file_identity_read(resolved_path, &identity);
    if (result == FileResult::Ok && !identity.is_present) result = FileResult::NotFound;
    bool is_opened = false;
    if (result != FileResult::Ok) {
        StringBuilder message = status_line_begin_message(app, MessageKind::Error);
        string_builder_append(&message, string_literal("cannot open "));
        status_line_append_path(&message, path);
        string_builder_append(&message, string_literal(": "));
        file_result_append_message(&message, result);
        status_line_end_message(app, &message);
    } else if ((identity.mode & S_IFMT) == S_IFDIR) {
        is_opened = project_add(app, resolved_path) != INVALID_INDEX;
    } else {
        uint32_t project_index = project_find_containing(app, resolved_path);
        if (project_index == INVALID_INDEX) project_index = project_add(app, path_directory(resolved_path));
        is_opened = project_index != INVALID_INDEX && tab_open(app, project_index, resolved_path) != INVALID_INDEX;
    }
    arena_rewind(arena, used_size);
    return is_opened;
}
