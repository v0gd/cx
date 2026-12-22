#include "app/app.h"
#include "app/app_document_internal.h"

void app_documents_check_files(App *app) {
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT; index += 1) {
        AppDocument *entry = &app->documents[index];
        if (entry->is_used) entry->should_check_file = true;
    }
}

void app_documents_handle_directory_change(App *app, const PlatformEvent *event) {
    uint32_t project_index = INVALID_INDEX;
    for (uint32_t index = 0; index < APP_PROJECT_LIMIT && project_index == INVALID_INDEX; index += 1) {
        if (app->projects[index].is_used && app->projects[index].watch_id == event->watch_id) project_index = index;
    }
    if (project_index == INVALID_INDEX) return;
    String project_directory = project_path(app, project_index);
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT; index += 1) {
        AppDocument *entry = &app->documents[index];
        if (!entry->is_used) continue;
        String path = app_document_path(app, index);
        if (!path_is_inside(project_directory, path)) continue;
        String directory = path_directory(path_relative_to(project_directory, path));
        bool is_reported = string_equals(directory, event->text) ||
                           (event->is_subtree_changed && (event->text.size == 0 || path_is_inside(event->text, directory)));
        if (is_reported) entry->should_check_file = true;
    }
}

static bool app_document_can_be_checked(const App *app, uint32_t document_index) {
    const AppDocument *entry = &app->documents[document_index];
    bool is_asked_about = entry->pending_question != DocumentQuestion::None ||
                          (app->question.is_open && app->asked_document_index == document_index);
    return entry->is_used && entry->is_loaded && !entry->is_closing && entry->path_size > 0 &&
           entry->load_job_index == INVALID_INDEX && entry->save_job_index == INVALID_INDEX &&
           !entry->has_reloaded_document && !is_asked_about;
}

static void app_documents_start_check(App *app) {
    uint32_t item_count = 0;
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT; index += 1) {
        const AppDocument *entry = &app->documents[index];
        if (entry->should_check_file && app_document_can_be_checked(app, index)) item_count += 1;
    }
    if (item_count == 0) return;
    uint32_t job_index = job_allocate(app, (uint8_t)JobKind::DocumentCheck);
    if (job_index == INVALID_INDEX) return;
    // A check that holds the last free job finds a changed file and no job to load it with, and
    // would be started again at once, round after round: it waits until a second job is free.
    uint32_t spare_job_index = job_allocate(app, (uint8_t)JobKind::DocumentLoad);
    if (spare_job_index == INVALID_INDEX) {
        job_discard(app, job_index);
        return;
    }
    job_discard(app, spare_job_index);
    Job *job = &app->jobs.items[job_index];
    DocumentCheckItem *items = arena_allocate_array<DocumentCheckItem>(&job->arena, item_count);
    bool has_room = items != nullptr;
    item_count = 0;
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT && has_room; index += 1) {
        const AppDocument *entry = &app->documents[index];
        if (!entry->should_check_file || !app_document_can_be_checked(app, index)) continue;
        items[item_count].document_index = index;
        items[item_count].expected_identity = entry->identity;
        items[item_count].path = string_copy(app_document_path(app, index), &job->arena);
        has_room = items[item_count].path.data != nullptr;
        item_count += 1;
    }
    if (!has_room) {
        job_discard(app, job_index);
        return;
    }
    for (uint32_t index = 0; index < item_count; index += 1)
        app->documents[items[index].document_index].should_check_file = false;
    job->document_check_parameters = {items, item_count};
    app->check_job_index = job_index;
    job_start(app, job_index, JOB_LANE_NONE);
}

static bool app_document_start_reload(App *app, uint32_t document_index, bool is_forced) {
    AppDocument *entry = &app->documents[document_index];
    if (entry->load_job_index != INVALID_INDEX) {
        entry->is_reload_forced = entry->is_reload_forced || is_forced;
        return true;
    }
    uint32_t job_index = job_allocate(app, (uint8_t)JobKind::DocumentLoad);
    Job *job = job_index != INVALID_INDEX ? &app->jobs.items[job_index] : nullptr;
    if (job != nullptr)
        job->document_load_parameters.path = string_copy(app_document_path(app, document_index), &job->arena);
    if (job == nullptr || job->document_load_parameters.path.data == nullptr) {
        if (job != nullptr) job_discard(app, job_index);
        return false;
    }
    job->document_load_parameters.first_change_sequence = entry->document.change_sequence + 1;
    job->document_index = document_index;
    entry->load_job_index = job_index;
    entry->job_count += 1;
    entry->is_reload_forced = is_forced;
    if (entry->identity.size > FILE_MEMORY_LOAD_SIZE_LIMIT) job_set_background(app, job_index);
    job_start(app, job_index, JOB_LANE_NONE);
    app->is_draw_needed = true;
    return true;
}

bool app_document_reload(App *app, uint32_t document_index) {
    AppDocument *entry = &app->documents[document_index];
    if (!entry->is_loaded || entry->path_size == 0) return false;
    if (entry->save_job_index != INVALID_INDEX) {
        app_document_report(app, MessageKind::Warning, {}, document_index,
                            string_literal(" is still being saved and is not reloaded"));
        return false;
    }
    if (entry->has_reloaded_document) {
        entry->is_reload_forced = true;
        return true;
    }
    if (app_document_start_reload(app, document_index, true)) return true;
    app_document_report(app, MessageKind::Error, string_literal("cannot reload "), document_index,
                        string_literal(": too many jobs are running; try again"));
    return false;
}

static bool app_document_has_unsaved_changes(const AppDocument *entry) {
    return entry->document.state_id != entry->saved_state_id;
}

void app_document_reload_for_room(App *app, uint32_t document_index) {
    AppDocument *entry = &app->documents[document_index];
    if (!entry->should_reload_after_save || app_document_has_unsaved_changes(entry)) return;
    app_document_start_reload(app, document_index, false);
}

// What is on disk is not what the document was loaded from or saved as.
static void app_document_handle_other_file(App *app, uint32_t document_index, const FileIdentity *identity) {
    AppDocument *entry = &app->documents[document_index];
    if (!identity->is_present) {
        if (entry->is_file_missing) return;
        entry->is_file_missing = true;
        app_document_report(app, MessageKind::Warning, {}, document_index,
                            string_literal(" was removed from disk; the document is unsaved now"));
        return;
    }
    if (!app_document_has_unsaved_changes(entry)) {
        if (file_identity_equals(&entry->unreadable_identity, identity) && entry->unreadable_identity.mode == identity->mode)
            return;
        // Without a free job the document is looked at again by the next check.
        if (app_document_start_reload(app, document_index, false)) {
            entry->unreadable_identity = *identity;
        } else {
            entry->should_check_file = true;
        }
        return;
    }
    if (file_identity_equals(&entry->noticed_identity, identity)) return;
    entry->noticed_identity = *identity;
    app_document_report(app, MessageKind::Warning, {}, document_index,
                        string_literal(" changed on disk and has unsaved changes here: the next save asks which to keep"));
}

void app_document_handle_check_job(App *app, uint32_t job_index) {
    const DocumentCheckParameters *parameters = &app->jobs.items[job_index].document_check_parameters;
    app->check_job_index = INVALID_INDEX;
    if (app->is_closing) return;
    for (uint32_t index = 0; index < parameters->item_count; index += 1) {
        const DocumentCheckItem *item = &parameters->items[index];
        AppDocument *entry = &app->documents[item->document_index];
        // The entry may hold another file by now, and a save or load that began meanwhile has
        // made what the job saw out of date.
        if (!entry->is_used || !entry->is_loaded || entry->is_closing) continue;
        if (!string_equals(app_document_path(app, item->document_index), item->path)) continue;
        if (!app_document_can_be_checked(app, item->document_index) ||
            !file_identity_equals(&entry->identity, &item->expected_identity)) {
            entry->should_check_file = true;
            continue;
        }
        if (item->result != FileResult::Ok) continue;
        if (!file_identity_equals(&entry->identity, &item->identity)) {
            app_document_handle_other_file(app, item->document_index, &item->identity);
        } else if (entry->is_file_missing) {
            // Moved away and back: the file is what the document was loaded from.
            entry->is_file_missing = false;
            app->is_draw_needed = true;
        }
    }
}

void app_document_handle_reload_result(App *app, uint32_t document_index, DocumentLoadResult *result) {
    AppDocument *entry = &app->documents[document_index];
    bool is_unreadable = result->result != FileResult::Ok && result->result != FileResult::NotFound;
    if (entry->is_reload_outdated || entry->is_reload_forced || !is_unreadable) entry->unreadable_identity = {};
    if (entry->is_reload_outdated) {
        if (result->result == FileResult::Ok) app_document_dispose(app, &result->document, &result->content);
        entry->is_reload_outdated = false;
        entry->should_check_file = true;
    } else if (result->result == FileResult::NotFound) {
        FileIdentity missing = {};
        app_document_handle_other_file(app, document_index, &missing);
    } else if (result->result != FileResult::Ok) {
        StringBuilder message = status_line_begin_message(app, MessageKind::Error);
        string_builder_append(&message, string_literal("cannot reload "));
        status_line_append_path(&message, app_document_name(app, document_index));
        string_builder_append(&message, string_literal(": "));
        file_result_append_message(&message, result->result);
        status_line_end_message(app, &message);
        entry->reload_failure_message_sequence = message.capacity > 0 ? app->status_line.message_sequence : 0;
    } else {
        entry->reloaded_document = result->document;
        entry->reloaded_content = result->content;
        entry->reloaded_indentation = result->indentation;
        entry->has_reloaded_document = true;
        result->document = {};
        result->content = {};
        return;
    }
    entry->is_reload_forced = false;
}

struct ReloadPlace {
    uint64_t line;
    uint64_t offset_in_line;
};

static ReloadPlace reload_place_of_offset(const Document *document, uint64_t offset) {
    offset = minimum(offset, document->size);
    uint64_t line = document_line_at_offset(document, offset);
    return {line, offset - document_line_range(document, line).start_offset};
}

static uint64_t reload_offset_of_place(const Document *document, ReloadPlace place) {
    LineRange range = document_line_range(document, minimum(place.line, document_line_count(document) - 1));
    return minimum(range.start_offset + place.offset_in_line, range.content_end_offset);
}

// Gives the tab a new view of the new document at the lines the old view was at: the old one's
// undo records and offsets belong to the document that is gone.
static void tab_keep_place(Tab *tab, const Document *old_document, const Document *new_document) {
    View *old_view = &tab->view;
    view_follow_document(old_view, old_document);
    uint64_t kept_count = old_view->selections.count <= APP_RELOAD_SELECTION_LIMIT ? old_view->selections.count : 1;
    uint64_t first_kept = kept_count == old_view->selections.count ? 0 : old_view->main_selection_index;
    View new_view = {};
    view_create(&new_view);
    array_clear(&new_view.selections);
    Selection *selections = array_append(&new_view.selections, kept_count);
    ASSERT(selections != nullptr);
    for (uint64_t index = 0; index < kept_count; index += 1) {
        const Selection *old_selection = &old_view->selections.items[first_kept + index];
        ReloadPlace anchor = reload_place_of_offset(old_document, old_selection->anchor_offset);
        ReloadPlace caret = reload_place_of_offset(old_document, old_selection->caret_offset);
        selections[index].anchor_offset = reload_offset_of_place(new_document, anchor);
        selections[index].caret_offset = reload_offset_of_place(new_document, caret);
    }
    new_view.main_selection_index = (uint32_t)(old_view->main_selection_index - first_kept);
    ReloadPlace top = reload_place_of_offset(old_document, old_view->scroll.top_offset);
    top.offset_in_line = 0;
    new_view.scroll.top_offset = reload_offset_of_place(new_document, top);
    new_view.scroll.first_cell = old_view->scroll.first_cell;
    view_destroy(old_view);
    tab->view = new_view;
    // The view has followed nothing of the new document, so this puts every offset on a cluster
    // boundary and joins the selections that came to touch.
    view_follow_document(&tab->view, new_document);
}

static void app_document_replace(App *app, uint32_t document_index) {
    AppDocument *entry = &app->documents[document_index];
    bool was_forced = entry->is_reload_forced;
    entry->has_reloaded_document = false;
    entry->is_reload_forced = false;
    if (entry->is_reload_outdated) {
        entry->is_reload_outdated = false;
        app_document_dispose(app, &entry->reloaded_document, &entry->reloaded_content);
        entry->should_check_file = true;
        app_request_frame(app);
        return;
    }
    if (!was_forced && app_document_has_unsaved_changes(entry)) {
        // Edited while the file was being read: the document stays, and when the file is another
        // one the next save asks.
        FileIdentity identity = entry->reloaded_content.identity;
        app_document_dispose(app, &entry->reloaded_document, &entry->reloaded_content);
        if (!file_identity_equals(&entry->identity, &identity))
            app_document_handle_other_file(app, document_index, &identity);
        return;
    }
    bool was_for_room = entry->should_reload_after_save;
    entry->should_reload_after_save = false;
    if (app_active_tab(app) != INVALID_INDEX && app->tabs[app_active_tab(app)].document_index == document_index) {
        editing_end_composition(app);
    }
    for (uint32_t tab_index = 0; tab_index < APP_TAB_LIMIT; tab_index += 1) {
        Tab *tab = &app->tabs[tab_index];
        if (!tab->is_used || tab->document_index != document_index) continue;
        tab_keep_place(tab, &entry->document, &entry->reloaded_document);
        tab->should_scroll_to_caret = false;
    }
    syntax_states_destroy(&entry->syntax_states);
    app_document_dispose(app, &entry->document, &entry->content);
    app_document_install(app, document_index, &entry->reloaded_document, &entry->reloaded_content,
                         entry->reloaded_indentation);
    entry->generation += 1;
    entry->pending_question = DocumentQuestion::None;
    tabs_handle_document_loaded(app, document_index);
    session_request_write(app);
    if (was_for_room) {
        app_document_report(app, MessageKind::Warning, string_literal("saved and reloaded "), document_index,
                            string_literal(": there is room for edits again, and its undo history ended here"));
    } else {
        uint32_t failure_sequence = entry->reload_failure_message_sequence;
        if (failure_sequence != 0 && failure_sequence == app->status_line.message_sequence) {
            status_line_set_message(app, MessageKind::Information, {});
        }
        app_document_report(app, MessageKind::Information, string_literal("reloaded "), document_index,
                            was_forced ? String{} : string_literal(": it changed on disk"));
    }
    entry->reload_failure_message_sequence = 0;
    app->is_draw_needed = true;
}

void app_documents_update_reload(App *app) {
    while (app->waiting_disposal_count > 0) {
        uint32_t job_index = job_allocate(app, (uint8_t)JobKind::DocumentDispose);
        if (job_index == INVALID_INDEX) break;
        app->waiting_disposal_count -= 1;
        app->jobs.items[job_index].document_dispose_parameters = app->waiting_disposals[app->waiting_disposal_count];
        app->waiting_disposals[app->waiting_disposal_count] = {};
        job_set_background(app, job_index);
        job_start(app, job_index, JOB_LANE_NONE);
    }
    bool is_check_due = false;
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT; index += 1) {
        AppDocument *entry = &app->documents[index];
        if (!entry->is_used) continue;
        is_check_due = is_check_due || entry->should_check_file;
        bool is_between_states = entry->document.is_undo_unfinished || entry->document.is_redo_unfinished;
        if (entry->has_reloaded_document && !entry->is_closing && entry->job_count == 0 && !is_between_states) {
            app_document_replace(app, index);
        }
    }
    if (is_check_due && app->check_job_index == INVALID_INDEX) app_documents_start_check(app);
}

bool app_document_begin_job(App *app, uint32_t document_index) {
    AppDocument *entry = &app->documents[document_index];
    if (!entry->is_used || !entry->is_loaded || entry->is_closing || entry->has_reloaded_document) return false;
    entry->job_count += 1;
    return true;
}

void app_document_end_job(App *app, uint32_t document_index) {
    AppDocument *entry = &app->documents[document_index];
    ASSERT(entry->is_used && entry->job_count > 0);
    entry->job_count -= 1;
    app_document_finish_closing(app, document_index);
}
