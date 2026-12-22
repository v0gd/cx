#include "app/app.h"
#include "app/app_document_internal.h"
#include "app/closing.h"

void app_document_report(App *app, MessageKind kind, String prefix, uint32_t document_index, String suffix) {
    StringBuilder message = app_document_begin_message(app, kind, document_index);
    string_builder_append(&message, prefix);
    status_line_append_path(&message, app_document_name(app, document_index));
    string_builder_append(&message, suffix);
    status_line_end_message(app, &message);
}

static void app_document_clear_save_allowances(AppDocument *entry) {
    entry->should_overwrite_changed_file = false;
    entry->should_replace_read_only_file = false;
    entry->should_rewrite_in_place = false;
}

// The save did not happen and nobody is asked: whatever waited for it is told.
static void app_document_give_up_save(App *app, uint32_t document_index) {
    app_document_clear_save_allowances(&app->documents[document_index]);
    app->documents[document_index].save_path_size = 0;
    closing_cancel(app);
}

// The name of the file the save that runs or is asked about writes.
static String app_document_save_name(const App *app, uint32_t document_index) {
    const AppDocument *entry = &app->documents[document_index];
    if (entry->save_path_size > 0) return path_file_name({entry->save_path, entry->save_path_size});
    return app_document_name(app, document_index);
}

// Starts the save job with what the user allowed so far. False with a message when it cannot start.
static bool app_document_start_save(App *app, uint32_t document_index) {
    AppDocument *entry = &app->documents[document_index];
    uint32_t job_index = job_allocate(app, (uint8_t)JobKind::DocumentSave);
    if (job_index == INVALID_INDEX) {
        app_document_report(app, MessageKind::Error, string_literal("cannot save "), document_index,
                            string_literal(": too many jobs are running; try again"));
        return false;
    }
    Job *job = &app->jobs.items[job_index];
    DocumentSaveParameters *parameters = &job->document_save_parameters;
    FileSaveRequest *request = &parameters->request;
    bool is_save_as = entry->save_path_size > 0;
    request->path = string_copy(
        is_save_as ? String{entry->save_path, entry->save_path_size} : app_document_path(app, document_index), &job->arena);
    if (request->path.data == nullptr || !document_snapshot_create(&parameters->snapshot, &entry->document, &job->arena)) {
        job_discard(app, job_index);
        app_document_report(app, MessageKind::Error, string_literal("cannot save "), document_index,
                            string_literal(": not enough memory is set aside for its pieces"));
        return false;
    }
    // Typing that goes on after the save is undone apart from what was typed before it, so that
    // undo stops at the saved state.
    for (uint32_t tab_index = 0; tab_index < APP_TAB_LIMIT; tab_index += 1) {
        Tab *tab = &app->tabs[tab_index];
        if (tab->is_used && tab->document_index == document_index) view_begin_undo_group(&tab->view, &entry->document);
    }
    request->snapshot = &parameters->snapshot;
    request->encoding = entry->encoding;
    request->has_byte_order_mark = entry->has_byte_order_mark;
    // The save panel has asked about a file that is in the way of a save as.
    request->expected_identity = is_save_as ? FileIdentity{} : entry->identity;
    request->should_overwrite_changed_file = is_save_as || entry->should_overwrite_changed_file;
    request->should_replace_read_only_file = entry->should_replace_read_only_file;
    request->recovery_owner_id = app->session.document_recovery.owner.id;
    request->should_rewrite_in_place = entry->should_rewrite_in_place;
    job->document_index = document_index;
    entry->save_job_index = job_index;
    entry->job_count += 1;
    if (entry->document.size > FILE_MEMORY_LOAD_SIZE_LIMIT) job_set_background(app, job_index);
    job_start(app, job_index, JOB_LANE_NONE);
    app->is_draw_needed = true;
    return true;
}

static bool app_document_can_begin_save(App *app, uint32_t document_index) {
    AppDocument *entry = &app->documents[document_index];
    if (!entry->is_loaded) return false;
    if (entry->save_job_index != INVALID_INDEX) {
        app_document_report(app, MessageKind::Warning, {}, document_index, string_literal(" is still being saved"));
        return false;
    }
    app_document_clear_save_allowances(entry);
    entry->save_path_size = 0;
    entry->pending_question = DocumentQuestion::None;
    return true;
}

// True, with a message, for the document of a removed file: it has nothing to save, at its path
// or at another one.
static bool app_document_is_refused_as_removed(App *app, uint32_t document_index) {
    if (!app->documents[document_index].is_removed_file) return false;
    app_document_report(app, MessageKind::Warning, {}, document_index,
                        string_literal(" is removed from disk: there is nothing to save"));
    return true;
}

bool app_document_save(App *app, uint32_t document_index) {
    if (app_document_is_refused_as_removed(app, document_index)) return false;
    if (app->documents[document_index].path_size == 0) return app_document_save_as(app, document_index);
    return app_document_can_begin_save(app, document_index) && app_document_start_save(app, document_index);
}

static void app_report_save_as_problem(App *app, String path, String reason) {
    StringBuilder message = status_line_begin_message(app, MessageKind::Error);
    string_builder_append(&message, string_literal("cannot save as "));
    status_line_append_path(&message, path);
    string_builder_append(&message, string_literal(": "));
    string_builder_append(&message, reason);
    status_line_end_message(app, &message);
}

// `chosen_path` is what the save panel returned. Uses app->frame_arena as scratch.
static bool app_document_save_to(App *app, uint32_t document_index, String chosen_path) {
    AppDocument *entry = &app->documents[document_index];
    Arena *arena = &app->frame_arena;
    String resolved_path = {};
    FileResult result = file_path_resolve(chosen_path, arena, &resolved_path);
    if (result == FileResult::NotFound) {
        // The file does not exist yet: its directory is resolved, and the name is taken as it is.
        String resolved_directory = {};
        result = file_path_resolve(path_directory(chosen_path), arena, &resolved_directory);
        if (result == FileResult::Ok) resolved_path = path_join(resolved_directory, path_file_name(chosen_path), arena);
        if (result == FileResult::Ok && resolved_path.data == nullptr) result = FileResult::ArenaFull;
    }
    if (result == FileResult::Ok && path_file_name(chosen_path).size == 0) result = FileResult::IsDirectory;
    if (result != FileResult::Ok) {
        uint8_t reason_bytes[128];
        StringBuilder reason = {reason_bytes, 0, sizeof(reason_bytes), false};
        file_result_append_message(&reason, result);
        bool is_directory_missing = result == FileResult::NotFound;
        app_report_save_as_problem(app, chosen_path,
                                   is_directory_missing ? string_literal("its directory does not exist")
                                                        : string_builder_string(&reason));
        return false;
    }
    if (resolved_path.size > APP_PATH_SIZE_LIMIT) {
        app_report_save_as_problem(app, chosen_path, string_literal("the path is too long"));
        return false;
    }
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT; index += 1) {
        const AppDocument *other = &app->documents[index];
        if (!other->is_used || index == document_index) continue;
        bool is_same_file = (other->path_size > 0 && string_equals(app_document_path(app, index), resolved_path)) ||
                            string_equals({other->save_path, other->save_path_size}, resolved_path);
        if (!is_same_file) continue;
        app_report_save_as_problem(app, chosen_path,
                                   string_literal("that file is open as another document; close it first"));
        return false;
    }
    if (string_equals(resolved_path, app_document_path(app, document_index))) {
        entry->should_overwrite_changed_file = true;
    } else {
        memcpy(entry->save_path, resolved_path.data, resolved_path.size);
        entry->save_path_size = (uint32_t)resolved_path.size;
    }
    if (app_document_start_save(app, document_index)) return true;
    entry->save_path_size = 0;
    return false;
}

bool app_document_save_as(App *app, uint32_t document_index) {
    if (app_document_is_refused_as_removed(app, document_index)) return false;
    if (!app_document_can_begin_save(app, document_index)) return false;
    Arena *arena = &app->frame_arena;
    uint64_t used_size = arena->used_size;
    String directory = path_directory(app_document_path(app, document_index));
    uint32_t tab_index = tab_find_for_document(app, document_index);
    if (directory.size == 0 && tab_index != INVALID_INDEX) directory = project_path(app, app->tabs[tab_index].project_index);
    String chosen_path = {};
    bool is_started = app_choose_save_path(app, directory, app_document_name(app, document_index), arena, &chosen_path) &&
                      app_document_save_to(app, document_index, chosen_path);
    arena_rewind(arena, used_size);
    return is_started;
}

static void app_document_report_save_failure(App *app, uint32_t document_index, const DocumentSaveResult *result) {
    StringBuilder message = status_line_begin_message(app, MessageKind::Error);
    status_line_append_path(&message, app_document_save_name(app, document_index));
    if (result->result == FileResult::InPlaceRewriteIncomplete) {
        string_builder_append(&message, string_literal(" is damaged on disk: rewriting it in place did not finish. "));
        if (result->recovery_path.size > 0) {
            string_builder_append(&message, string_literal("Its complete content is in the recovery file "));
            status_line_append_path(&message, result->recovery_path);
        } else {
            string_builder_append(&message, string_literal("Save it again; the document here is complete"));
        }
    } else {
        string_builder_append(&message, string_literal(" was not saved: "));
        if (result->result == FileResult::NeedsInPlaceRewrite) {
            string_builder_append(&message, string_literal("it can only be rewritten in place"));
        } else if (result->result == FileResult::ChangedOnDisk) {
            string_builder_append(&message, string_literal("the file changed on disk again while it was being saved"));
        } else {
            file_result_append_message(&message, result->result);
        }
    }
    status_line_end_message(app, &message);
    if (result->result != FileResult::InPlaceRewriteIncomplete) return;
    // Too important for one row that the next command clears: the same words in a popup, when
    // none is open.
    QuestionOptions options = {};
    options.owner = QuestionOwner::Core;
    options.topic = (uint32_t)DocumentQuestion::RewriteIncomplete;
    options.text = status_line_message(app);
    options.button_labels[0] = string_literal("OK");
    options.button_count = 1;
    if (question_open(app, &options)) app->asked_document_index = document_index;
}

void app_document_handle_save_job(App *app, uint32_t job_index) {
    Job *job = &app->jobs.items[job_index];
    uint32_t document_index = job->document_index;
    AppDocument *entry = &app->documents[document_index];
    const DocumentSaveResult *result = &job->document_save_result;
    FileResult file_result = result->result;
    entry->save_job_index = INVALID_INDEX;
    entry->job_count -= 1;
    bool is_save_as = entry->save_path_size > 0;
    if (file_result == FileResult::Ok || (file_result == FileResult::InPlaceRewriteIncomplete && !is_save_as)) {
        entry->identity = result->outcome.identity;
    }
    // The file is neither the old nor the new content now: no state of the document is on disk.
    if (file_result == FileResult::InPlaceRewriteIncomplete && !is_save_as) entry->saved_state_id = 0;
    if (file_result == FileResult::Ok) {
        entry->saved_state_id = job->document_save_parameters.snapshot.state_id;
        entry->is_reload_outdated = entry->load_job_index != INVALID_INDEX || entry->has_reloaded_document;
        entry->is_file_missing = false;
        entry->noticed_identity = {};
        if (is_save_as) app_document_set_path(app, document_index, {entry->save_path, entry->save_path_size});
        entry->save_path_size = 0;
    }
    if (app->is_closing || entry->is_closing) {
        if (!app->is_closing && file_result == FileResult::InPlaceRewriteIncomplete) {
            app_document_report_save_failure(app, document_index, result);
            // The notice stays open although its document goes away: its answer changes nothing.
            if (app->asked_document_index == document_index) app->asked_document_index = INVALID_INDEX;
        }
        app_document_finish_closing(app, document_index);
        return;
    }
    if (file_result == FileResult::Ok) {
        app_document_clear_save_allowances(entry);
        bool has_changed_owner = result->outcome.has_changed_owner;
        bool has_unread_attributes = result->outcome.has_unread_extended_attributes;
        String loss = {};
        if (has_changed_owner && has_unread_attributes) {
            loss = string_literal("; its owner or group and its extended attributes could not be kept");
        } else if (has_changed_owner) {
            loss = string_literal("; its owner or group could not be kept");
        } else if (has_unread_attributes) {
            loss = string_literal("; its extended attributes cannot be read and were not kept");
        }
        app_document_report(app, loss.size > 0 ? MessageKind::Warning : MessageKind::Information, string_literal("saved "),
                            document_index, loss);
        app_document_reload_for_room(app, document_index);
        return;
    }
    if (file_result == FileResult::ChangedOnDisk && !entry->should_overwrite_changed_file && !is_save_as) {
        if (result->found_identity.is_present || !entry->identity.is_present) {
            entry->pending_question = DocumentQuestion::ChangedOnDisk;
            return;
        }
        // The file is gone: writing it again overwrites nothing, so nothing is asked.
        entry->identity = {};
        if (!app_document_start_save(app, document_index)) app_document_give_up_save(app, document_index);
        return;
    }
    if (file_result == FileResult::AccessDenied && result->is_file_read_only && !entry->should_replace_read_only_file) {
        entry->pending_question = DocumentQuestion::ReadOnlyFile;
        entry->is_pending_file_unreadable = result->is_file_unreadable;
        return;
    }
    if (file_result == FileResult::NeedsInPlaceRewrite && !entry->should_rewrite_in_place) {
        entry->pending_question = DocumentQuestion::InPlaceRewrite;
        return;
    }
    app_document_report_save_failure(app, document_index, result);
    app_document_give_up_save(app, document_index);
}

static void app_document_ask(App *app, uint32_t document_index) {
    AppDocument *entry = &app->documents[document_index];
    uint8_t text_bytes[QUESTION_TEXT_SIZE_LIMIT];
    StringBuilder text = {text_bytes, 0, sizeof(text_bytes), false};
    string_builder_append(&text, app_document_save_name(app, document_index));
    QuestionOptions options = {};
    options.owner = QuestionOwner::Core;
    options.topic = (uint32_t)entry->pending_question;
    options.button_count = 2;
    options.button_labels[1] = string_literal("Cancel");
    if (entry->pending_question == DocumentQuestion::ChangedOnDisk) {
        string_builder_append(&text, string_literal(" changed on disk since it was loaded. Overwrite the file with this "
                                                    "document, or reload the document from the file and lose what is "
                                                    "unsaved here?"));
        options.button_labels[0] = string_literal("Overwrite");
        options.button_labels[1] = string_literal("Reload");
        options.button_labels[2] = string_literal("Cancel");
        options.button_count = 3;
        options.default_button_index = 2;
    } else if (entry->pending_question == DocumentQuestion::ReadOnlyFile) {
        string_builder_append(&text, string_literal(" is a read-only file"));
        if (entry->is_pending_file_unreadable) {
            string_builder_append(&text, string_literal(" that cannot be read either, so it would lose its extended "
                                                        "attributes and its access control list"));
        }
        string_builder_append(&text, string_literal(". Replace it with this document all the same?"));
        options.button_labels[0] = string_literal("Replace");
    } else {
        string_builder_append(&text, string_literal(" cannot be replaced by a new file: its directory does not allow new "
                                                    "files, or the file has several names. Rewrite it in place? If that "
                                                    "is interrupted the file is damaged, and its complete content is "
                                                    "kept in a recovery file."));
        options.button_labels[0] = string_literal("Rewrite in place");
        options.default_button_index = 1;
    }
    options.text = string_builder_string(&text);
    if (!question_open(app, &options)) return;
    entry->pending_question = DocumentQuestion::None;
    app->asked_document_index = document_index;
    uint32_t tab_index = tab_find_for_document(app, document_index);
    if (tab_index != INVALID_INDEX) tab_select(app, tab_index);
}

static void app_document_handle_answer(App *app, DocumentQuestion question, uint32_t document_index, uint32_t button_index) {
    AppDocument *entry = &app->documents[document_index];
    if (question == DocumentQuestion::RewriteIncomplete) return;
    if (question == DocumentQuestion::CloseUnsaved) {
        closing_handle_answer(app, document_index, button_index);
        return;
    }
    bool is_reload = question == DocumentQuestion::ChangedOnDisk && button_index == 1;
    if (button_index == 0 && entry->save_job_index == INVALID_INDEX) {
        if (question == DocumentQuestion::ChangedOnDisk) entry->should_overwrite_changed_file = true;
        if (question == DocumentQuestion::ReadOnlyFile) entry->should_replace_read_only_file = true;
        if (question == DocumentQuestion::InPlaceRewrite) entry->should_rewrite_in_place = true;
        if (app_document_start_save(app, document_index)) return;
    }
    app_document_give_up_save(app, document_index);
    if (is_reload) {
        app_document_reload(app, document_index);
    } else if (button_index != 0) {
        app_document_report(app, MessageKind::Information, {}, document_index, string_literal(" was not saved"));
    }
}

void app_documents_update_questions(App *app) {
    uint32_t topic = 0;
    uint32_t button_index = 0;
    if (question_take_answer(app, QuestionOwner::Core, &topic, &button_index)) {
        uint32_t document_index = app->asked_document_index;
        app->asked_document_index = INVALID_INDEX;
        bool is_valid = document_index != INVALID_INDEX && app->documents[document_index].is_used &&
                        app->documents[document_index].is_loaded && !app->documents[document_index].is_closing;
        if (is_valid) app_document_handle_answer(app, (DocumentQuestion)topic, document_index, button_index);
    }
    if (app->question.is_open || app->question.has_answer) return;
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT; index += 1) {
        const AppDocument *entry = &app->documents[index];
        if (!entry->is_used || entry->is_closing || entry->pending_question == DocumentQuestion::None) continue;
        app_document_ask(app, index);
        return;
    }
}
