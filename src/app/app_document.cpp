#include "app/app_document.h"

#include "app/app.h"

void file_result_append_message(StringBuilder *message, FileResult result) {
    String text = {};
    switch (result) {
    case FileResult::Ok: text = string_literal("no error"); break;
    case FileResult::NotFound: text = string_literal("no such file"); break;
    case FileResult::AccessDenied: text = string_literal("permission denied"); break;
    case FileResult::IsDirectory: text = string_literal("it is a directory"); break;
    case FileResult::NotRegularFile: text = string_literal("it is not a regular file"); break;
    case FileResult::TooLarge: text = string_literal("it is too large"); break;
    case FileResult::NoSpace: text = string_literal("no space left on the volume"); break;
    case FileResult::SystemError: text = string_literal("the system reported an error"); break;
    case FileResult::ArenaFull: text = string_literal("not enough memory is set aside for it"); break;
    case FileResult::ChangedOnDisk: text = string_literal("the file changed on disk"); break;
    case FileResult::VerifyFailed: text = string_literal("what was written does not read back as it should"); break;
    case FileResult::NotEncodable:
        text = string_literal("the text is not valid UTF-8 and cannot be written as UTF-16");
        break;
    case FileResult::NeedsInPlaceRewrite: text = string_literal("the file can only be rewritten in place"); break;
    case FileResult::InPlaceRewriteIncomplete: text = string_literal("the rewrite in place did not finish"); break;
    case FileResult::Cancelled: text = string_literal("cancelled"); break;
    }
    string_builder_append(message, text);
}

String app_document_path(const App *app, uint32_t document_index) {
    const AppDocument *entry = &app->documents[document_index];
    return {entry->path, entry->path_size};
}

uint32_t app_document_find(const App *app, String resolved_path) {
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT; index += 1) {
        const AppDocument *entry = &app->documents[index];
        if (entry->is_used && !entry->is_closing && string_equals(app_document_path(app, index), resolved_path))
            return index;
    }
    return INVALID_INDEX;
}

static void app_document_report(App *app, String problem, String path, String reason) {
    StringBuilder message = status_line_begin_message(app, MessageKind::Error);
    string_builder_append(&message, problem);
    status_line_append_path(&message, path);
    string_builder_append(&message, reason);
    status_line_end_message(app, &message);
}

uint32_t app_document_open(App *app, String resolved_path) {
    uint32_t document_index = app_document_find(app, resolved_path);
    if (document_index != INVALID_INDEX) return document_index;
    if (resolved_path.size > APP_PATH_SIZE_LIMIT) {
        app_document_report(app, string_literal("cannot open "), resolved_path, string_literal(": the path is too long"));
        return INVALID_INDEX;
    }
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT && document_index == INVALID_INDEX; index += 1) {
        if (!app->documents[index].is_used) document_index = index;
    }
    if (document_index == INVALID_INDEX) {
        app_document_report(app, string_literal("cannot open "), resolved_path,
                            string_literal(": too many documents are open; close one first"));
        return INVALID_INDEX;
    }
    // An entry that is closing may still be saving this path; two saves of one path never overlap.
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT; index += 1) {
        const AppDocument *other = &app->documents[index];
        bool is_same_path = other->is_used && string_equals(app_document_path(app, index), resolved_path);
        if (!is_same_path || other->save_job_index == INVALID_INDEX) continue;
        app_document_report(app, string_literal("cannot open "), resolved_path,
                            string_literal(": it is still being saved; try again"));
        return INVALID_INDEX;
    }
    uint32_t job_index = job_allocate(app, (uint8_t)JobKind::DocumentLoad);
    Job *job = job_index != INVALID_INDEX ? &app->jobs.items[job_index] : nullptr;
    if (job != nullptr) job->document_load_parameters.path = string_copy(resolved_path, &job->arena);
    if (job == nullptr || job->document_load_parameters.path.data == nullptr) {
        if (job != nullptr) job_discard(app, job_index);
        app_document_report(app, string_literal("cannot open "), resolved_path,
                            string_literal(": too many jobs are running; try again"));
        return INVALID_INDEX;
    }
    AppDocument *entry = &app->documents[document_index];
    *entry = {};
    entry->is_used = true;
    memcpy(entry->path, resolved_path.data, resolved_path.size);
    entry->path_size = (uint32_t)resolved_path.size;
    entry->indent_width = app->settings.indent_width;
    entry->should_indent_with_spaces = app->settings.should_indent_with_spaces;
    entry->save_job_index = INVALID_INDEX;
    entry->load_job_index = job_index;
    entry->job_count = 1;
    job->document_index = document_index;
    job_start(app, job_index, JOB_LANE_NONE);
    app->is_draw_needed = true;
    return document_index;
}

// Frees the entry when it is closing and no job reads it any more.
static void app_document_finish_closing(App *app, uint32_t document_index) {
    AppDocument *entry = &app->documents[document_index];
    if (!entry->is_closing || entry->job_count > 0) return;
    if (entry->is_loaded) {
        syntax_states_destroy(&entry->syntax_states);
        document_destroy(&entry->document);
        file_content_destroy(&entry->content);
    }
    *entry = {};
}

void app_document_retain(App *app, uint32_t document_index) {
    app->documents[document_index].tab_count += 1;
}

void app_document_release(App *app, uint32_t document_index) {
    AppDocument *entry = &app->documents[document_index];
    ASSERT(entry->is_used && entry->tab_count > 0);
    entry->tab_count -= 1;
    if (entry->tab_count > 0) return;
    entry->is_closing = true;
    if (entry->load_job_index != INVALID_INDEX) job_request_cancel(app, entry->load_job_index);
    app_document_finish_closing(app, document_index);
}

bool app_document_is_unsaved(const App *app, uint32_t document_index) {
    const AppDocument *entry = &app->documents[document_index];
    return entry->is_loaded && entry->document.state_id != entry->saved_state_id;
}

// SECOND HALF: detects the indentation of a loaded document here, from its first
// APP_DOCUMENT_SAMPLE_SIZE bytes, when Settings.should_detect_indentation asks for it. Until then
// every document has the indentation of the settings.
static void app_document_detect_indentation(App *app, uint32_t document_index) {
    AppDocument *entry = &app->documents[document_index];
    entry->indent_width = app->settings.indent_width;
    entry->should_indent_with_spaces = app->settings.should_indent_with_spaces;
}

static void app_document_handle_load(App *app, uint32_t job_index) {
    Job *job = &app->jobs.items[job_index];
    uint32_t document_index = job->document_index;
    AppDocument *entry = &app->documents[document_index];
    DocumentLoadResult *result = &job->document_load_result;
    entry->load_job_index = INVALID_INDEX;
    entry->job_count -= 1;
    if (app->is_closing || entry->is_closing) {
        if (result->result == FileResult::Ok) {
            document_destroy(&result->document);
            file_content_destroy(&result->content);
        }
        entry->is_closing = true;
        app_document_finish_closing(app, document_index);
        return;
    }
    if (result->result != FileResult::Ok) {
        StringBuilder message = status_line_begin_message(app, MessageKind::Error);
        string_builder_append(&message, string_literal("cannot load "));
        status_line_append_path(&message, app_document_path(app, document_index));
        string_builder_append(&message, string_literal(": "));
        file_result_append_message(&message, result->result);
        status_line_end_message(app, &message);
        tabs_close_for_document(app, document_index);
        if (entry->is_used && entry->tab_count == 0) {
            entry->is_closing = true;
            app_document_finish_closing(app, document_index);
        }
        return;
    }
    entry->document = result->document;
    entry->content = result->content;
    result->document = {};
    result->content = {};
    const FileText *text = &entry->content.text;
    entry->identity = entry->content.identity;
    entry->encoding = text->encoding;
    entry->has_byte_order_mark = text->has_byte_order_mark;
    entry->line_terminator = text->line_terminator;
    entry->is_valid_utf8 = text->is_valid_utf8;
    entry->is_read_only = text->is_unconverted;
    entry->saved_state_id = entry->document.state_id;
    entry->is_loaded = true;

    LineRange first_line = document_line_range(&entry->document, 0);
    uint8_t first_line_bytes[LANGUAGE_FIRST_LINE_SIZE_LIMIT];
    uint64_t first_line_size = minimum(first_line.content_end_offset, LANGUAGE_FIRST_LINE_SIZE_LIMIT);
    document_read(&entry->document, 0, first_line_size, first_line_bytes);
    entry->language = language_detect(app_document_path(app, document_index), {first_line_bytes, first_line_size});
    syntax_states_create(&entry->syntax_states, document_line_count(&entry->document));
    entry->syntax_change_sequence = entry->document.change_sequence;
    app_document_detect_indentation(app, document_index);
    tabs_handle_document_loaded(app, document_index);
    app->is_draw_needed = true;
}

static void app_document_report_named(App *app, MessageKind kind, String prefix, uint32_t document_index, String suffix) {
    StringBuilder message = status_line_begin_message(app, kind);
    string_builder_append(&message, prefix);
    string_builder_append(&message, path_file_name(app_document_path(app, document_index)));
    string_builder_append(&message, suffix);
    status_line_end_message(app, &message);
}

bool app_document_save(App *app, uint32_t document_index) {
    AppDocument *entry = &app->documents[document_index];
    if (!entry->is_loaded) return false;
    if (entry->save_job_index != INVALID_INDEX) {
        app_document_report_named(app, MessageKind::Warning, {}, document_index, string_literal(" is still being saved"));
        return false;
    }
    uint32_t job_index = job_allocate(app, (uint8_t)JobKind::DocumentSave);
    if (job_index == INVALID_INDEX) {
        app_document_report_named(app, MessageKind::Error, string_literal("cannot save "), document_index,
                                  string_literal(": too many jobs are running; try again"));
        return false;
    }
    Job *job = &app->jobs.items[job_index];
    DocumentSaveParameters *parameters = &job->document_save_parameters;
    FileSaveRequest *request = &parameters->request;
    request->path = string_copy(app_document_path(app, document_index), &job->arena);
    if (request->path.data == nullptr || !document_snapshot_create(&parameters->snapshot, &entry->document, &job->arena)) {
        job_discard(app, job_index);
        app_document_report_named(app, MessageKind::Error, string_literal("cannot save "), document_index,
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
    request->expected_identity = entry->identity;
    job->document_index = document_index;
    entry->save_job_index = job_index;
    entry->job_count += 1;
    job_start(app, job_index, JOB_LANE_NONE);
    app->is_draw_needed = true;
    return true;
}

// SECOND HALF: asks here for the results the user can decide about: ChangedOnDisk
// (overwrite, reload, cancel), AccessDenied for a read-only file (replace, cancel) and
// NeedsInPlaceRewrite (rewrite in place, cancel), and names the recovery file after
// InPlaceRewriteIncomplete. Until then each of them says what happened and changes nothing.
static void app_document_handle_save(App *app, uint32_t job_index) {
    Job *job = &app->jobs.items[job_index];
    uint32_t document_index = job->document_index;
    AppDocument *entry = &app->documents[document_index];
    const DocumentSaveResult *result = &job->document_save_result;
    entry->save_job_index = INVALID_INDEX;
    entry->job_count -= 1;
    if (result->result == FileResult::Ok || result->result == FileResult::InPlaceRewriteIncomplete) {
        entry->identity = result->outcome.identity;
    }
    if (result->result == FileResult::Ok) entry->saved_state_id = job->document_save_parameters.snapshot.state_id;
    if (app->is_closing || entry->is_closing) {
        app_document_finish_closing(app, document_index);
        return;
    }
    if (result->result == FileResult::Ok) {
        bool has_changed_owner = result->outcome.has_changed_owner;
        app_document_report_named(app, has_changed_owner ? MessageKind::Warning : MessageKind::Information,
                                  string_literal("saved "), document_index,
                                  has_changed_owner ? string_literal("; its owner or group could not be kept") : String{});
        return;
    }
    StringBuilder message = status_line_begin_message(app, MessageKind::Error);
    string_builder_append(&message, path_file_name(app_document_path(app, document_index)));
    string_builder_append(&message, string_literal(" was not saved: "));
    if (result->result == FileResult::NeedsInPlaceRewrite) {
        string_builder_append(&message, string_literal("its directory does not allow new files or the file has several "
                                                       "names, so it can only be rewritten in place"));
    } else if (result->result == FileResult::InPlaceRewriteIncomplete) {
        string_builder_append(&message, string_literal("the rewrite in place did not finish and the file is damaged; "
                                                       "the complete content is in a recovery file"));
    } else if (result->result == FileResult::ChangedOnDisk) {
        string_builder_append(&message, string_literal("the file changed on disk since it was loaded"));
    } else {
        file_result_append_message(&message, result->result);
    }
    status_line_end_message(app, &message);
}

void app_document_handle_job(App *app, uint32_t job_index) {
    uint8_t kind = app->jobs.items[job_index].kind;
    if (kind == (uint8_t)JobKind::DocumentLoad) app_document_handle_load(app, job_index);
    if (kind == (uint8_t)JobKind::DocumentSave) app_document_handle_save(app, job_index);
}

void app_documents_destroy(App *app) {
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT; index += 1) {
        AppDocument *entry = &app->documents[index];
        if (!entry->is_used) continue;
        ASSERT(entry->job_count == 0);
        entry->is_closing = true;
        app_document_finish_closing(app, index);
    }
}

ViewOptions app_document_view_options(const App *app, uint32_t document_index) {
    const AppDocument *entry = &app->documents[document_index];
    ViewOptions options = {};
    options.indent_width = entry->indent_width;
    options.should_indent_with_spaces = entry->should_indent_with_spaces;
    bool is_line_feed = entry->line_terminator == LineTerminator::LineFeed;
    options.line_terminator = is_line_feed ? string_literal("\n") : string_literal("\r\n");
    options.line_comment_prefix = language_line_comment_prefix(entry->language);
    if (entry->language == Language::Python)
        options.indent_increasing_characters = string_literal("{[(:");
    else if (entry->language != Language::PlainText)
        options.indent_increasing_characters = string_literal("{[(");
    return options;
}

// A batch of more changes than this resets the states instead: following one change costs about
// as much as lexing a short line, and a reset is corrected within the budget of later frames.
constexpr uint64_t SYNTAX_FOLLOWED_CHANGE_LIMIT = DOCUMENT_EDITS_PER_CALL_LIMIT;
// The budget of a frame in a headless run, which must not depend on time: bytes lexed, and lines.
constexpr uint64_t SYNTAX_HEADLESS_SIZE_BUDGET = 1ull << 20;
constexpr uint64_t SYNTAX_HEADLESS_LINE_BUDGET = 1ull << 14;
constexpr uint64_t SYNTAX_LINES_PER_TIME_CHECK = 16;

static void app_document_follow_syntax(AppDocument *entry) {
    const Document *document = &entry->document;
    if (entry->syntax_change_sequence == document->change_sequence) return;
    const DocumentChange *changes = nullptr;
    uint64_t change_count = 0;
    bool is_followed = document_changes_since(document, entry->syntax_change_sequence, &changes, &change_count) &&
                       change_count <= minimum(SYNTAX_FOLLOWED_CHANGE_LIMIT, document_line_count(document));
    if (is_followed) {
        for (uint64_t index = 0; index < change_count; index += 1) {
            syntax_states_apply_change(&entry->syntax_states, changes[index].first_line,
                                       changes[index].removed_newline_count, changes[index].inserted_newline_count);
        }
    } else {
        syntax_states_reset(&entry->syntax_states, document_line_count(document));
    }
    entry->syntax_change_sequence = document->change_sequence;
}

struct SyntaxBudget {
    uint64_t end_nanoseconds;   // UINT64_MAX in a headless run, which counts the two below instead
    uint64_t size;
    uint64_t line_count;
    bool is_used_up;
};

// Lexes stale lines of one document until none is left or the budget is used up.
static void app_document_advance_syntax(AppDocument *entry, SyntaxBudget *budget, uint8_t *line_bytes) {
    // A language without tokens has no states to compute.
    if (entry->language == Language::PlainText) return;
    const Document *document = &entry->document;
    SyntaxStates *states = &entry->syntax_states;
    uint64_t lines_until_time_check = SYNTAX_LINES_PER_TIME_CHECK;
    while (!budget->is_used_up) {
        uint64_t line = syntax_states_next_line(states);
        if (line == INVALID_LINE) return;
        LineRange range = document_line_range(document, line);
        uint64_t size = minimum<uint64_t>(range.content_end_offset - range.start_offset, SYNTAX_LINE_SIZE_LIMIT);
        document_read(document, range.start_offset, size, line_bytes);
        uint32_t token_count = 0;
        SyntaxState state = syntax_lex_line(entry->language, syntax_states_at_line(states, line), {line_bytes, size},
                                            nullptr, 0, &token_count);
        syntax_states_set_line_end_state(states, state);
        if (budget->end_nanoseconds == UINT64_MAX) {
            budget->size -= minimum(budget->size, size);
            budget->line_count -= 1;
            budget->is_used_up = budget->size == 0 || budget->line_count == 0;
            continue;
        }
        lines_until_time_check -= 1;
        if (lines_until_time_check == 0 || size >= 1024) {
            lines_until_time_check = SYNTAX_LINES_PER_TIME_CHECK;
            budget->is_used_up = time_now_nanoseconds() >= budget->end_nanoseconds;
        }
    }
}

void app_documents_update_reload(App *) {}

bool app_documents_update_syntax(App *app, uint64_t budget_nanoseconds) {
    SyntaxBudget budget = {};
    budget.end_nanoseconds = app->is_headless ? UINT64_MAX : time_now_nanoseconds() + budget_nanoseconds;
    budget.size = SYNTAX_HEADLESS_SIZE_BUDGET;
    budget.line_count = SYNTAX_HEADLESS_LINE_BUDGET;
    uint8_t *line_bytes = arena_allocate(&app->frame_arena, SYNTAX_LINE_SIZE_LIMIT, 1);
    if (line_bytes == nullptr) return false;
    uint32_t visible_tab_index = app_active_tab(app);
    uint32_t visible_document_index =
        visible_tab_index != INVALID_INDEX ? app->tabs[visible_tab_index].document_index : INVALID_INDEX;
    bool is_visible_unfinished = false;
    if (visible_document_index != INVALID_INDEX && app->documents[visible_document_index].is_loaded) {
        AppDocument *entry = &app->documents[visible_document_index];
        app_document_follow_syntax(entry);
        app_document_advance_syntax(entry, &budget, line_bytes);
        is_visible_unfinished =
            entry->language != Language::PlainText && syntax_states_next_line(&entry->syntax_states) != INVALID_LINE;
    }
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT; index += 1) {
        AppDocument *entry = &app->documents[index];
        if (!entry->is_used || !entry->is_loaded || entry->is_closing || index == visible_document_index) continue;
        app_document_follow_syntax(entry);
        app_document_advance_syntax(entry, &budget, line_bytes);
    }
    return is_visible_unfinished;
}
