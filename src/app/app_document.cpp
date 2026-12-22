#include "app/app_document.h"

#include "app/app.h"
#include "app/app_document_internal.h"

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
    case FileResult::TooManyOpenFiles: text = string_literal("too many files are open; close a project first"); break;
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
        bool is_candidate = entry->is_used && !entry->is_closing && entry->path_size > 0;
        if (is_candidate && string_equals(app_document_path(app, index), resolved_path)) return index;
    }
    return INVALID_INDEX;
}

// A limit of the application is in the way, not the path: the name is enough to say which file
// or directory is meant, and leaves room for the reason.
StringBuilder app_document_begin_message(App *app, MessageKind kind, uint32_t document_index) {
    StringBuilder message = status_line_begin_message(app, kind);
    uint32_t tab_index = tab_find_for_document(app, document_index);
    if (tab_index != INVALID_INDEX && app->tabs[tab_index].project_index != app->active_project_index) {
        string_builder_append(&message, path_file_name(project_path(app, app->tabs[tab_index].project_index)));
        string_builder_append(&message, string_literal(": "));
    }
    return message;
}

static void app_document_report_path(App *app, String problem, String path, String reason) {
    StringBuilder message = status_line_begin_message(app, MessageKind::Error);
    string_builder_append(&message, problem);
    String name = path_file_name(path);
    status_line_append_path(&message, name.size > 0 ? name : path);
    string_builder_append(&message, reason);
    status_line_end_message(app, &message);
}

// The generation goes on from the entry's last use, so that nobody takes the new document for the
// one that was here before.
static void app_document_begin_entry(const App *app, AppDocument *entry) {
    uint32_t generation = entry->generation;
    *entry = {};
    entry->generation = generation;
    entry->is_used = true;
    entry->indent_width = app->settings.indent_width;
    entry->should_indent_with_spaces = app->settings.should_indent_with_spaces;
    entry->save_job_index = INVALID_INDEX;
    entry->load_job_index = INVALID_INDEX;
}

uint32_t app_document_create_untitled(App *app) {
    uint32_t document_index = INVALID_INDEX;
    bool is_number_used[APP_DOCUMENT_LIMIT + 2] = {};
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT; index += 1) {
        const AppDocument *other = &app->documents[index];
        if (!other->is_used && document_index == INVALID_INDEX) document_index = index;
        if (other->is_used && other->path_size == 0) is_number_used[other->untitled_number] = true;
    }
    if (document_index == INVALID_INDEX) {
        status_line_set_message(app, MessageKind::Error,
                                string_literal("cannot create a document: too many documents are open; close one first"));
        return INVALID_INDEX;
    }
    AppDocument *entry = &app->documents[document_index];
    app_document_begin_entry(app, entry);
    entry->untitled_number = 1;
    while (is_number_used[entry->untitled_number]) entry->untitled_number += 1;
    StringBuilder name = {entry->untitled_name, 0, sizeof(entry->untitled_name), false};
    string_builder_append(&name, string_literal("untitled"));
    if (entry->untitled_number > 1) {
        string_builder_append_byte(&name, ' ');
        string_builder_append_uint64(&name, entry->untitled_number);
    }
    entry->untitled_name_size = (uint32_t)name.size;
    Document document = {};
    FileContent content = {};
    content.text.is_valid_utf8 = true;
    bool is_created = document_create(&document, {}, 1, nullptr);
    ASSERT(is_created);
    app_document_install(app, document_index, &document, &content, {});
    entry->is_loaded = true;
    app->is_draw_needed = true;
    return document_index;
}

uint32_t app_document_create_unsaved(App *app, Document *document, FileContent *content, IndentationStyle indentation) {
    uint32_t document_index = app_document_create_untitled(app);
    if (document_index == INVALID_INDEX) return INVALID_INDEX;
    AppDocument *entry = &app->documents[document_index];
    syntax_states_destroy(&entry->syntax_states);
    app_document_dispose(app, &entry->document, &entry->content);
    app_document_install(app, document_index, document, content, indentation);
    // 0 is the state of no document: nothing the user does makes this one saved but a save.
    entry->saved_state_id = 0;
    return document_index;
}

uint32_t app_document_open(App *app, String resolved_path) {
    uint32_t document_index = app_document_find(app, resolved_path);
    if (document_index != INVALID_INDEX) return document_index;
    if (resolved_path.size > APP_PATH_SIZE_LIMIT) {
        app_document_report_path(app, string_literal("cannot open "), resolved_path,
                                 string_literal(": the path is too long"));
        return INVALID_INDEX;
    }
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT && document_index == INVALID_INDEX; index += 1) {
        if (!app->documents[index].is_used) document_index = index;
    }
    if (document_index == INVALID_INDEX) {
        app_document_report_path(app, string_literal("cannot open "), resolved_path,
                                 string_literal(": too many documents are open; close one first"));
        return INVALID_INDEX;
    }
    // An entry that is closing may still be saving this path; two saves of one path never overlap.
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT; index += 1) {
        const AppDocument *other = &app->documents[index];
        if (!other->is_used) continue;
        bool is_saving_there = other->save_job_index != INVALID_INDEX && other->save_path_size == 0 &&
                               string_equals(app_document_path(app, index), resolved_path);
        bool is_saving_as = string_equals({other->save_path, other->save_path_size}, resolved_path);
        if (!is_saving_there && !is_saving_as) continue;
        app_document_report_path(app, string_literal("cannot open "), resolved_path,
                                 string_literal(": it is still being saved; try again"));
        return INVALID_INDEX;
    }
    uint32_t job_index = job_allocate(app, (uint8_t)JobKind::DocumentLoad);
    Job *job = job_index != INVALID_INDEX ? &app->jobs.items[job_index] : nullptr;
    if (job != nullptr) job->document_load_parameters.path = string_copy(resolved_path, &job->arena);
    if (job == nullptr || job->document_load_parameters.path.data == nullptr) {
        if (job != nullptr) job_discard(app, job_index);
        app_document_report_path(app, string_literal("cannot open "), resolved_path,
                                 string_literal(": too many jobs are running; try again"));
        return INVALID_INDEX;
    }
    AppDocument *entry = &app->documents[document_index];
    app_document_begin_entry(app, entry);
    memcpy(entry->path, resolved_path.data, resolved_path.size);
    entry->path_size = (uint32_t)resolved_path.size;
    entry->load_job_index = job_index;
    entry->job_count = 1;
    job->document_index = document_index;
    // One stat() of a path that whoever resolved it has just looked at.
    FileIdentity identity = {};
    bool is_large = file_identity_read(resolved_path, &identity) == FileResult::Ok &&
                    identity.size > FILE_MEMORY_LOAD_SIZE_LIMIT;
    if (is_large) job_set_background(app, job_index);
    job_start(app, job_index, JOB_LANE_NONE);
    app->is_draw_needed = true;
    return document_index;
}

uint32_t app_document_open_removed(App *app, String resolved_path) {
    uint32_t document_index = app_document_find(app, resolved_path);
    if (document_index != INVALID_INDEX) return document_index;
    if (resolved_path.size > APP_PATH_SIZE_LIMIT) {
        app_document_report_path(app, string_literal("cannot open "), resolved_path,
                                 string_literal(": the path is too long"));
        return INVALID_INDEX;
    }
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT && document_index == INVALID_INDEX; index += 1) {
        if (!app->documents[index].is_used) document_index = index;
    }
    if (document_index == INVALID_INDEX) {
        app_document_report_path(app, string_literal("cannot open "), resolved_path,
                                 string_literal(": too many documents are open; close one first"));
        return INVALID_INDEX;
    }
    AppDocument *entry = &app->documents[document_index];
    app_document_begin_entry(app, entry);
    memcpy(entry->path, resolved_path.data, resolved_path.size);
    entry->path_size = (uint32_t)resolved_path.size;
    Document document = {};
    FileContent content = {};
    content.text.is_valid_utf8 = true;
    bool is_created = document_create(&document, {}, 1, nullptr);
    ASSERT(is_created);
    app_document_install(app, document_index, &document, &content, {});
    entry->is_loaded = true;
    entry->is_read_only = true;
    entry->is_removed_file = true;
    app->is_draw_needed = true;
    return document_index;
}

String app_document_name(const App *app, uint32_t document_index) {
    const AppDocument *entry = &app->documents[document_index];
    if (entry->path_size == 0) return {entry->untitled_name, entry->untitled_name_size};
    return path_file_name(app_document_path(app, document_index));
}

void app_document_finish_closing(App *app, uint32_t document_index) {
    AppDocument *entry = &app->documents[document_index];
    if (!entry->is_closing) return;
    if (app->asked_document_index == document_index) {
        question_close(app, QuestionOwner::Core);
        app->asked_document_index = INVALID_INDEX;
    }
    if (entry->job_count > 0) return;
    if (entry->has_reloaded_document) app_document_dispose(app, &entry->reloaded_document, &entry->reloaded_content);
    if (entry->is_loaded) {
        syntax_states_destroy(&entry->syntax_states);
        app_document_dispose(app, &entry->document, &entry->content);
    }
    uint32_t generation = entry->generation + 1;
    *entry = {};
    entry->generation = generation;
}

void app_document_dispose(App *app, Document *document, FileContent *content) {
    uint32_t job_index = app->is_closing ? INVALID_INDEX : job_allocate(app, (uint8_t)JobKind::DocumentDispose);
    if (job_index != INVALID_INDEX) {
        app->jobs.items[job_index].document_dispose_parameters = {*document, *content};
        job_set_background(app, job_index);
        job_start(app, job_index, JOB_LANE_NONE);
    } else if (!app->is_closing && app->waiting_disposal_count < APP_WAITING_DISPOSAL_LIMIT) {
        app->waiting_disposals[app->waiting_disposal_count] = {*document, *content};
        app->waiting_disposal_count += 1;
    } else {
        document_destroy(document);
        file_content_destroy(content);
    }
    *document = {};
    *content = {};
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
    return entry->is_loaded && (entry->document.state_id != entry->saved_state_id || entry->is_file_missing);
}

static void app_document_apply_indentation(App *app, uint32_t document_index) {
    AppDocument *entry = &app->documents[document_index];
    IndentationStyle detected = entry->detected_indentation;
    bool is_own = app->settings.should_detect_indentation && detected.is_detected;
    bool is_unindented_go =
        app->settings.should_detect_indentation && !detected.is_detected && entry->language == Language::Go;
    entry->should_indent_with_spaces =
        is_own ? detected.should_indent_with_spaces : !is_unindented_go && app->settings.should_indent_with_spaces;
    entry->indent_width = is_own && detected.should_indent_with_spaces ? detected.indent_width : app->settings.indent_width;
}

void app_documents_apply_settings(App *app) {
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT; index += 1) {
        if (app->documents[index].is_used) app_document_apply_indentation(app, index);
    }
    app->is_draw_needed = true;
}

// Said once, when the document is loaded: what is unusual about its bytes.
static void app_document_report_content(App *app, uint32_t document_index) {
    const AppDocument *entry = &app->documents[document_index];
    if (entry->is_read_only) {
        app_document_report(app, MessageKind::Warning, {}, document_index,
                            string_literal(" is read-only: it starts with a byte order mark and is kept byte for byte"));
    } else if (!entry->is_valid_utf8) {
        app_document_report(app, MessageKind::Warning, {}, document_index,
                            string_literal(" is not valid UTF-8: such bytes are shown as escapes and saved as they are"));
    }
}

void app_document_handle_load_job(App *app, uint32_t job_index) {
    Job *job = &app->jobs.items[job_index];
    uint32_t document_index = job->document_index;
    AppDocument *entry = &app->documents[document_index];
    DocumentLoadResult *result = &job->document_load_result;
    entry->load_job_index = INVALID_INDEX;
    entry->job_count -= 1;
    if (app->is_closing || entry->is_closing) {
        // While the application ends the entry still has its tabs: they close it (projects_destroy).
        if (result->result == FileResult::Ok) app_document_dispose(app, &result->document, &result->content);
        app_document_finish_closing(app, document_index);
        return;
    }
    if (entry->is_loaded) {
        app_document_handle_reload_result(app, document_index, result);
        return;
    }
    if (result->result != FileResult::Ok) {
        if (!session_take_load_failure(app, document_index)) {
            // As in app_document_report_path: a file that is too large is refused by a limit, not for its path.
            bool is_limit = result->result == FileResult::TooLarge;
            StringBuilder message = is_limit ? app_document_begin_message(app, MessageKind::Error, document_index)
                                             : status_line_begin_message(app, MessageKind::Error);
            string_builder_append(&message, string_literal("cannot load "));
            String path = app_document_path(app, document_index);
            status_line_append_path(&message, is_limit ? app_document_name(app, document_index) : path);
            string_builder_append(&message, string_literal(": "));
            file_result_append_message(&message, result->result);
            status_line_end_message(app, &message);
        }
        tabs_close_for_document(app, document_index);
        if (entry->is_used && entry->tab_count == 0) {
            entry->is_closing = true;
            app_document_finish_closing(app, document_index);
        }
        return;
    }
    app_document_install(app, document_index, &result->document, &result->content, result->indentation);
    entry->is_loaded = true;
    tabs_handle_document_loaded(app, document_index);
    app_document_report_content(app, document_index);
    app->is_draw_needed = true;
}

static Language app_document_detect_language(const App *app, uint32_t document_index) {
    const AppDocument *entry = &app->documents[document_index];
    LineRange first_line = document_line_range(&entry->document, 0);
    uint8_t first_line_bytes[LANGUAGE_FIRST_LINE_SIZE_LIMIT];
    uint64_t first_line_size = minimum(first_line.content_end_offset, LANGUAGE_FIRST_LINE_SIZE_LIMIT);
    document_read(&entry->document, 0, first_line_bytes, first_line_size);
    return language_detect(app_document_path(app, document_index), {first_line_bytes, first_line_size});
}

void app_document_set_path(App *app, uint32_t document_index, String resolved_path) {
    AppDocument *entry = &app->documents[document_index];
    ASSERT(resolved_path.size <= APP_PATH_SIZE_LIMIT);
    memmove(entry->path, resolved_path.data, resolved_path.size);
    entry->path_size = (uint32_t)resolved_path.size;
    entry->untitled_name_size = 0;
    entry->untitled_number = 0;
    Language language = app_document_detect_language(app, document_index);
    if (language != entry->language) syntax_states_reset(&entry->syntax_states, document_line_count(&entry->document));
    entry->language = language;
    app_document_apply_indentation(app, document_index);
    session_request_write(app);
    app->is_draw_needed = true;
}

void app_document_install(App *app, uint32_t document_index, Document *document, FileContent *content,
                          IndentationStyle indentation) {
    AppDocument *entry = &app->documents[document_index];
    entry->detected_indentation = indentation;
    entry->document = *document;
    entry->content = *content;
    *document = {};
    *content = {};
    const FileText *text = &entry->content.text;
    entry->identity = entry->content.identity;
    entry->encoding = text->encoding;
    entry->has_byte_order_mark = text->has_byte_order_mark;
    entry->line_terminator = text->line_terminator;
    entry->is_valid_utf8 = text->is_valid_utf8;
    entry->is_read_only = text->is_unconverted;
    entry->is_removed_file = false;
    entry->saved_state_id = entry->document.state_id;
    entry->is_file_missing = false;
    entry->noticed_identity = {};
    entry->unreadable_identity = {};

    entry->language = app_document_detect_language(app, document_index);
    syntax_states_create(&entry->syntax_states, document_line_count(&entry->document));
    entry->is_syntax_limit_reported = false;
    entry->syntax_change_sequence = entry->document.change_sequence;
    app_document_apply_indentation(app, document_index);
}

void app_document_handle_job(App *app, uint32_t job_index) {
    uint8_t kind = app->jobs.items[job_index].kind;
    if (kind == (uint8_t)JobKind::DocumentLoad) app_document_handle_load_job(app, job_index);
    if (kind == (uint8_t)JobKind::DocumentSave) app_document_handle_save_job(app, job_index);
    if (kind == (uint8_t)JobKind::DocumentCheck) app_document_handle_check_job(app, job_index);
    // What a check finds asks for its own draw, and a disposal shows nothing.
    if (kind == (uint8_t)JobKind::DocumentCheck || kind == (uint8_t)JobKind::DocumentDispose)
        job_set_unchanged(app, job_index);
}

void app_documents_destroy(App *app) {
    for (uint32_t index = 0; index < APP_DOCUMENT_LIMIT; index += 1) {
        AppDocument *entry = &app->documents[index];
        if (!entry->is_used) continue;
        ASSERT(entry->job_count == 0);
        entry->is_closing = true;
        app_document_finish_closing(app, index);
    }
    for (uint32_t index = 0; index < app->waiting_disposal_count; index += 1) {
        document_destroy(&app->waiting_disposals[index].document);
        file_content_destroy(&app->waiting_disposals[index].content);
    }
    app->waiting_disposal_count = 0;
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
        document_read(document, range.start_offset, line_bytes, size);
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

static void app_document_report_syntax_limit(App *app, uint32_t document_index) {
    AppDocument *entry = &app->documents[document_index];
    const SyntaxStates *states = &entry->syntax_states;
    if (!states->is_truncated) {
        if (syntax_states_next_line(states) == INVALID_LINE) entry->is_syntax_limit_reported = false;
        return;
    }
    if (entry->is_syntax_limit_reported) return;
    entry->is_syntax_limit_reported = true;
    StringBuilder message = status_line_begin_message(app, MessageKind::Warning);
    string_builder_append(&message, app_document_name(app, document_index));
    // What the user needs comes first: a narrow status line cuts the end of a message off.
    string_builder_append(&message, string_literal(": the colors are right up to line "));
    string_builder_append_uint64(&message, states->stale_ranges[0].first_line + 1);
    string_builder_append(&message, string_literal(" only, too many comments and strings span lines"));
    status_line_end_message(app, &message);
}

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
        if (entry->language != Language::PlainText) app_document_report_syntax_limit(app, visible_document_index);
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
