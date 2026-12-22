#include "app/closing.h"

#include "app/app.h"

static void closing_end(App *app) {
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT; index += 1) app->documents[index].is_discard_allowed = false;
    bool was_waiting_for_replace_all = app->closing.is_waiting_for_replace_all;
    app->closing = {};
    app->is_draw_needed = true;
    if (was_waiting_for_replace_all) find_strip_report_replace_all(app);
}

void closing_cancel(App *app) {
    if (app->closing.kind == ClosingKind::None) return;
    if (question_open_topic(app, QuestionOwner::Core) == (uint32_t)DocumentQuestion::CloseUnsaved) {
        question_close(app, QuestionOwner::Core);
        app->asked_document_index = INVALID_INDEX;
    }
    if (app->closing.kind == ClosingKind::Quit) platform_answer_quit_request(false);
    closing_end(app);
}

// Marks the documents that lose their last tab when the closing is carried out. False when what
// was to be closed is gone.
static bool closing_find_documents(const App *app, bool *is_affected) {
    const Closing *closing = &app->closing;
    memset(is_affected, 0, APP_DOCUMENT_LIMIT * sizeof(bool));
    if (closing->kind == ClosingKind::Quit) {
        for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT; index += 1) is_affected[index] = app->documents[index].is_used;
    } else if (closing->kind == ClosingKind::Tab) {
        const Tab *tab = &app->tabs[closing->tab_index];
        if (!tab->is_used) return false;
        is_affected[tab->document_index] = app->documents[tab->document_index].tab_count == 1;
    } else {
        const Project *project = &app->projects[closing->project_index];
        if (!project->is_used || project->generation != closing->project_generation) return false;
        uint32_t tab_counts[APP_DOCUMENT_LIMIT] = {};
        for (uint32_t position = 0; position < project->tab_count; position += 1) {
            tab_counts[app->tabs[project->tab_indices[position]].document_index] += 1;
        }
        for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT; index += 1) {
            is_affected[index] = tab_counts[index] > 0 && tab_counts[index] == app->documents[index].tab_count;
        }
    }
    return true;
}

static bool closing_ask(App *app, uint32_t document_index) {
    uint8_t text_bytes[QUESTION_TEXT_SIZE_LIMIT];
    StringBuilder text = {text_bytes, 0, sizeof(text_bytes), false};
    string_builder_append(&text, app_document_name(app, document_index));
    string_builder_append(&text, string_literal(" is unsaved. Save it before "));
    ClosingKind kind = app->closing.kind;
    string_builder_append(&text, kind == ClosingKind::Quit
                                     ? string_literal("cx quits?")
                                     : (kind == ClosingKind::Project ? string_literal("its project is closed?")
                                                                     : string_literal("its tab is closed?")));
    string_builder_append(&text, string_literal(" What is discarded cannot be brought back."));
    QuestionOptions options = {};
    options.owner = QuestionOwner::Core;
    options.topic = (uint32_t)DocumentQuestion::CloseUnsaved;
    options.text = string_builder_string(&text);
    options.button_labels[0] = string_literal("Save");
    options.button_labels[1] = string_literal("Discard");
    options.button_labels[2] = string_literal("Cancel");
    options.button_count = 3;
    if (!question_open(app, &options)) return false;
    app->asked_document_index = document_index;
    uint32_t tab_index = kind == ClosingKind::Tab ? app->closing.tab_index : tab_find_for_document(app, document_index);
    if (tab_index != INVALID_INDEX) tab_select(app, tab_index);
    return true;
}

void closing_update(App *app) {
    Closing *closing = &app->closing;
    if (closing->kind == ClosingKind::None || closing->should_save_untitled_document) return;
    if (app->question.is_open || app->question.has_answer) return;
    bool is_affected[APP_DOCUMENT_LIMIT];
    if (!closing_find_documents(app, is_affected)) {
        closing_end(app);
        return;
    }
    uint32_t replaced_document_index = find_strip_replace_all_document(app);
    bool is_waiting_for_replace_all = replaced_document_index != INVALID_INDEX && is_affected[replaced_document_index];
    if (is_waiting_for_replace_all != closing->is_waiting_for_replace_all) {
        closing->is_waiting_for_replace_all = is_waiting_for_replace_all;
        // The user asked for the closing: what it waits for is shown in place of an older problem.
        if (is_waiting_for_replace_all) status_line_dismiss_problem(app);
        find_strip_report_replace_all(app);
    }
    if (is_waiting_for_replace_all) return;
    bool is_waiting = false;
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT; index += 1) {
        const AppDocument *entry = &app->documents[index];
        if (!is_affected[index]) continue;
        if (entry->save_job_index != INVALID_INDEX || entry->pending_question != DocumentQuestion::None) {
            is_waiting = true;
        } else if (!entry->is_closing && !entry->is_discard_allowed && app_document_is_unsaved(app, index)) {
            closing_ask(app, index);
            return;
        }
    }
    if (is_waiting) return;
    ClosingKind kind = closing->kind;
    uint32_t tab_index = closing->tab_index;
    uint32_t project_index = closing->project_index;
    closing_end(app);
    if (kind == ClosingKind::Tab) {
        tab_destroy(app, tab_index);
    } else if (kind == ClosingKind::Project) {
        project_destroy(app, project_index);
    } else {
        platform_answer_quit_request(true);
        app->should_quit = true;
    }
}

// A quit that runs is not replaced: its answer to the system is still owed.
static bool closing_begin(App *app, ClosingKind kind) {
    if (app->closing.kind == ClosingKind::Quit) {
        if (kind != ClosingKind::Quit) {
            status_line_set_message(app, MessageKind::Warning,
                                    app->closing.is_waiting_for_replace_all
                                        ? string_literal("cx is about to quit and waits for replace all to end")
                                        : string_literal("cx is about to quit and waits for a document to be saved"));
        }
        return false;
    }
    if (app->closing.kind != ClosingKind::None) {
        if (question_open_topic(app, QuestionOwner::Core) == (uint32_t)DocumentQuestion::CloseUnsaved) {
            question_close(app, QuestionOwner::Core);
            app->asked_document_index = INVALID_INDEX;
        }
        closing_end(app);
    }
    app->closing.kind = kind;
    app->is_draw_needed = true;
    return true;
}

void closing_append_waiting_text(const App *app, StringBuilder *message) {
    const Closing *closing = &app->closing;
    if (!closing->is_waiting_for_replace_all) return;
    string_builder_append(message,
                          closing->kind == ClosingKind::Quit
                              ? string_literal("before cx quits: ")
                              : (closing->kind == ClosingKind::Project ? string_literal("before its project is closed: ")
                                                                       : string_literal("before its tab is closed: ")));
}

void closing_begin_tab(App *app, uint32_t tab_index) {
    if (closing_begin(app, ClosingKind::Tab)) app->closing.tab_index = tab_index;
}

void closing_begin_project(App *app, uint32_t project_index) {
    if (!closing_begin(app, ClosingKind::Project)) return;
    app->closing.project_index = project_index;
    app->closing.project_generation = app->projects[project_index].generation;
}

void closing_begin_quit(App *app) {
    closing_begin(app, ClosingKind::Quit);
}

void closing_handle_answer(App *app, uint32_t document_index, uint32_t button_index) {
    if (app->closing.kind == ClosingKind::None) return;
    if (button_index == 1) {
        app->documents[document_index].is_discard_allowed = true;
    } else if (button_index == 0 && app->documents[document_index].path_size == 0) {
        app->closing.should_save_untitled_document = true;
        app->closing.untitled_document_index = document_index;
        app->closing.untitled_document_generation = app->documents[document_index].generation;
        app->is_draw_needed = true;
    } else if (button_index != 0 || !app_document_save(app, document_index)) {
        closing_cancel(app);
    }
}

void closing_save_untitled_document(App *app) {
    Closing *closing = &app->closing;
    if (closing->kind == ClosingKind::None || !closing->should_save_untitled_document) return;
    closing->should_save_untitled_document = false;
    uint32_t document_index = closing->untitled_document_index;
    const AppDocument *entry = &app->documents[document_index];
    bool is_open = entry->is_used && entry->is_loaded && !entry->is_closing &&
                   entry->generation == closing->untitled_document_generation;
    // A document that went away while the frame was drawn needs no save: the closing goes on.
    if (is_open && !app_document_save(app, document_index)) closing_cancel(app);
    app_request_frame(app);
}
