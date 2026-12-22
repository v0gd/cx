#include <sys/stat.h>

#include "app/app.h"
#include "app/session_internal.h"

// The bytes of a path that a question shows: its end, which names the file.
constexpr uint64_t SESSION_QUESTION_PATH_SIZE_LIMIT = 120;

enum struct RecoveryAnswer : uint32_t {
    OpenBoth,
    Discard,
    Later,
};

// The answers about the recovery file of an unsaved document.
enum struct DocumentRecoveryAnswer : uint32_t {
    Restore,
    Discard,
    Later,
};

void session_begin_start(App *app) {
    uint32_t job_index = job_allocate(app, (uint8_t)SessionJobKind::Owner);
    if (job_index == INVALID_INDEX) return;
    app->session.start_job_index = job_index;
    app->session.document_recovery.is_waiting_for_start = true;
    job_start(app, job_index, JOB_LANE_NONE);
}

void session_execute_owner(Job *job) {
    // A recovery directory that does not let an owner be opened is told by the listing of the
    // start, which tries again.
    file_recovery_owner_open(&job->session_result.owner);
}

void session_handle_owner(App *app, uint32_t job_index) {
    Session *session = &app->session;
    SessionJobResult *result = &app->jobs.items[job_index].session_result;
    if (!session->is_created) {
        file_recovery_owner_close(&result->owner);
        return;
    }
    document_recovery_take_owner(app, &result->owner);
    session->start_job_index = job_allocate(app, (uint8_t)SessionJobKind::Start);
    if (session->start_job_index == INVALID_INDEX) {
        session->document_recovery.is_waiting_for_start = false;
        return;
    }
    app->jobs.items[session->start_job_index].session_parameters.owner = session->document_recovery.owner;
    job_start(app, session->start_job_index, JOB_LANE_NONE);
}

void session_execute_start(Job *job) {
    SessionJobResult *result = &job->session_result;
    result->owner = job->session_parameters.owner;
    // First, so that what a save left is listed with the other recovery files.
    result->save_result = file_save_recover_leftovers(&job->arena, &result->save_leftovers, &job->control);
    result->document_recovery_result = file_document_recovery_list(&result->owner, SESSION_DOCUMENT_RECOVERY_LIMIT,
                                                                   &job->arena, &result->document_recoveries, &job->control);
    result->recovery_result =
        file_recovery_list(SESSION_RECOVERY_LIMIT + 1, &job->arena, &result->recoveries, &result->recovery_count);
    result->leftover_result = file_private_copy_remove_leftovers(&job->control);
}

// What the start found among the recovery files of unsaved documents and could not offer.
static void session_report_document_recoveries(App *app, const SessionJobResult *result) {
    Session *session = &app->session;
    const FileDocumentRecoveryList *list = &result->document_recoveries;
    const FileSaveLeftovers *leftovers = &result->save_leftovers;
    if (result->save_result != FileResult::Ok && result->save_result != FileResult::Cancelled) {
        session_report(app, MessageKind::Warning, string_literal("what unfinished saves left was not looked for: "),
                       result->save_result);
    }
    if (result->document_recovery_result != FileResult::Ok && result->document_recovery_result != FileResult::Cancelled) {
        session_report(app, MessageKind::Warning,
                       string_literal("recovery files of unsaved documents were not looked for: "),
                       result->document_recovery_result);
    }
    if (leftovers->kept_count > 0) {
        StringBuilder message = status_line_begin_message(app, MessageKind::Warning);
        string_builder_append(&message, string_literal("a save that did not finish left all of its text in "));
        status_line_append_path(&message, leftovers->kept_path);
        status_line_end_message(app, &message);
    }
    uint32_t set_aside_count = list->set_aside_count;
    if (set_aside_count > 0 || list->set_aside_failure_count > 0) {
        StringBuilder message = status_line_begin_message(app, MessageKind::Warning);
        if (set_aside_count > 0) {
            string_builder_append_uint64(&message, set_aside_count);
            string_builder_append(&message, set_aside_count == 1
                                                ? string_literal(" recovery file cannot be read and was set aside in ")
                                                : string_literal(" recovery files cannot be read and were set aside in "));
            status_line_append_path(&message, session->unused_directory);
        } else {
            string_builder_append_uint64(&message, list->set_aside_failure_count);
            string_builder_append(&message, string_literal(" recovery files cannot be read, and could not be set aside"));
        }
        status_line_end_message(app, &message);
    }
}

void session_handle_start(App *app, uint32_t job_index) {
    Session *session = &app->session;
    SessionJobResult *result = &app->jobs.items[job_index].session_result;
    if (!session->is_created) {
        // The session ended before its start did: what the job took goes back to the next start.
        file_recovery_owner_close(&result->owner);
        return;
    }
    session->start_job_index = INVALID_INDEX;
    session->document_recovery.is_waiting_for_start = false;
    document_recovery_take_owner(app, &result->owner);
    if (app->is_closing) return;
    if (result->document_recovery_result == FileResult::Ok) {
        const FileDocumentRecoveryList *list = &result->document_recoveries;
        session->has_more_document_recoveries = list->has_more;
        session->unused_directory = string_copy(list->unused_directory, &session->recovery_arena);
        for (uint32_t index = 0; index < list->recovery_count; index += 1) {
            FileDocumentRecovery *recovery = &session->document_recoveries[session->document_recovery_count];
            *recovery = list->recoveries[index];
            recovery->path = string_copy(recovery->path, &session->recovery_arena);
            recovery->recovery_path = string_copy(recovery->recovery_path, &session->recovery_arena);
            if (recovery->path.data == nullptr || recovery->recovery_path.data == nullptr) {
                session->has_more_document_recoveries = true;
                break;
            }
            session->document_recovery_count += 1;
        }
    }
    if (result->leftover_result != FileResult::Ok && result->leftover_result != FileResult::Cancelled) {
        session_report(app, MessageKind::Warning,
                       string_literal("private copies that an earlier run left behind were not removed: "),
                       result->leftover_result);
    }
    if (result->recovery_result != FileResult::Ok && result->recovery_result != FileResult::Cancelled) {
        session_report(app, MessageKind::Warning, string_literal("unfinished rewrites were not looked for: "),
                       result->recovery_result);
    }
    // Last, so that of several messages the one about text of the user is the one that stays.
    session_report_document_recoveries(app, result);
    if (result->recovery_result != FileResult::Ok) return;
    session->has_more_recoveries = result->recovery_count > SESSION_RECOVERY_LIMIT;
    uint32_t recovery_count = minimum(result->recovery_count, SESSION_RECOVERY_LIMIT);
    for (uint32_t index = 0; index < recovery_count; index += 1) {
        SessionRecovery *recovery = &session->recoveries[session->recovery_count];
        recovery->path = string_copy(result->recoveries[index].path, &session->recovery_arena);
        recovery->recovery_path = string_copy(result->recoveries[index].recovery_path, &session->recovery_arena);
        if (recovery->path.data == nullptr || recovery->recovery_path.data == nullptr) {
            session->has_more_recoveries = true;
            break;
        }
        session->recovery_count += 1;
    }
}

static void session_append_path_end(StringBuilder *text, String path) {
    if (path.size > SESSION_QUESTION_PATH_SIZE_LIMIT) {
        uint64_t start_offset = path.size - SESSION_QUESTION_PATH_SIZE_LIMIT;
        while (start_offset < path.size && (path.data[start_offset] & 0xC0) == 0x80) start_offset += 1;
        string_builder_append(text, string_literal("\xE2\x80\xA6"));
        path = string_slice(path, start_offset, path.size);
    }
    string_builder_append(text, path);
}

static bool session_ask_recovery(App *app, uint32_t recovery_index) {
    const SessionRecovery *recovery = &app->session.recoveries[recovery_index];
    uint8_t text_bytes[QUESTION_TEXT_SIZE_LIMIT];
    StringBuilder text = {text_bytes, 0, sizeof(text_bytes), false};
    session_append_path_end(&text, recovery->path);
    string_builder_append(&text, string_literal(" may be damaged: rewriting it in place did not finish in an earlier run. "
                                                "What was being saved is kept in the recovery file "));
    session_append_path_end(&text, recovery->recovery_path);
    QuestionOptions options = {};
    options.owner = QuestionOwner::Session;
    options.topic = recovery_index;
    options.text = string_builder_string(&text);
    options.button_labels[(uint32_t)RecoveryAnswer::OpenBoth] = string_literal("Open both");
    options.button_labels[(uint32_t)RecoveryAnswer::Discard] = string_literal("Discard the recovery file");
    options.button_labels[(uint32_t)RecoveryAnswer::Later] = string_literal("Later");
    options.button_count = 3;
    options.default_button_index = (uint32_t)RecoveryAnswer::OpenBoth;
    return question_open(app, &options);
}

// The file as it is and the recovery file, each in a tab of the project of the file.
static void session_open_recovery(App *app, const SessionRecovery *recovery) {
    Arena *arena = &app->session.scratch;
    uint64_t used_size = arena->used_size;
    bool is_file_open = app_open_path(app, recovery->path);
    String resolved_path = {};
    bool is_recovery_open = false;
    FileResult resolve_result = FileResult::Ok;
    if (is_file_open) {
        resolve_result = file_path_resolve(recovery->recovery_path, arena, &resolved_path);
        is_recovery_open =
            resolve_result == FileResult::Ok && tab_open(app, app->active_project_index, resolved_path) != INVALID_INDEX;
    } else {
        is_recovery_open = app_open_path(app, recovery->recovery_path);
    }
    arena_rewind(arena, used_size);
    if (is_file_open && is_recovery_open) {
        session_report(app, MessageKind::Information,
                       string_literal("the recovery file is kept: the next start asks again whether to discard it"),
                       FileResult::Ok);
    } else if (resolve_result != FileResult::Ok) {
        // Whatever else fails to open has its message from the core.
        session_report(app, MessageKind::Warning, string_literal("the recovery file was not opened: "), resolve_result);
    }
}

static void session_append_age(StringBuilder *text, uint64_t age_seconds) {
    uint64_t count = age_seconds;
    String unit = string_literal(" second");
    if (age_seconds >= 2 * 24 * 3600) {
        count = age_seconds / (24 * 3600);
        unit = string_literal(" day");
    } else if (age_seconds >= 2 * 3600) {
        count = age_seconds / 3600;
        unit = string_literal(" hour");
    } else if (age_seconds >= 120) {
        count = age_seconds / 60;
        unit = string_literal(" minute");
    }
    string_builder_append_uint64(text, count);
    string_builder_append(text, unit);
    if (count != 1) string_builder_append_byte(text, 's');
    string_builder_append(text, string_literal(" ago"));
}

static void session_append_size(StringBuilder *text, uint64_t size) {
    if (size >= 1ull << 20) {
        string_builder_append_double(text, (double)size / (double)(1ull << 20), 1);
        string_builder_append(text, string_literal(" MB"));
    } else if (size >= 1ull << 10) {
        string_builder_append_uint64(text, size >> 10);
        string_builder_append(text, string_literal(" KB"));
    } else {
        string_builder_append_uint64(text, size);
        string_builder_append(text, size == 1 ? string_literal(" byte") : string_literal(" bytes"));
    }
}

static bool session_ask_document_recovery(App *app, uint32_t recovery_index) {
    const FileDocumentRecovery *recovery = &app->session.document_recoveries[recovery_index];
    uint8_t text_bytes[QUESTION_TEXT_SIZE_LIMIT];
    StringBuilder text = {text_bytes, 0, sizeof(text_bytes), false};
    if (recovery->path.size > 0) {
        session_append_path_end(&text, recovery->path);
        string_builder_append(&text, string_literal(" had unsaved text when an earlier run of cx ended without a quit. "));
    } else {
        string_builder_append(
            &text,
            string_literal("A document without a file had unsaved text when an earlier run of cx ended without a quit. "));
    }
    string_builder_append(&text, string_literal("A recovery file holds it: "));
    session_append_size(&text, recovery->size);
    string_builder_append(&text, string_literal(", written "));
    session_append_age(&text, recovery->age_seconds);
    string_builder_append(&text, string_literal(". Restore the text? Nothing is written to a file."));
    QuestionOptions options = {};
    options.owner = QuestionOwner::Session;
    options.topic = app->session.recovery_count + recovery_index;
    options.text = string_builder_string(&text);
    options.button_labels[(uint32_t)DocumentRecoveryAnswer::Restore] = string_literal("Restore");
    options.button_labels[(uint32_t)DocumentRecoveryAnswer::Discard] = string_literal("Discard");
    options.button_labels[(uint32_t)DocumentRecoveryAnswer::Later] = string_literal("Later");
    options.button_count = 3;
    options.default_button_index = (uint32_t)DocumentRecoveryAnswer::Restore;
    return question_open(app, &options);
}

// What the document of a recovery file is called in a message.
static void session_append_recovery_name(StringBuilder *message, const FileDocumentRecovery *recovery) {
    if (recovery->path.size > 0) {
        status_line_append_path(message, path_file_name(recovery->path));
    } else {
        string_builder_append(message, string_literal("a document without a file"));
    }
}

// A message about the recovery file: `prefix`, what its document is called, `suffix`, and the
// words for `result` unless it is Ok.
static void session_report_restore(App *app, MessageKind kind, const FileDocumentRecovery *recovery, String prefix,
                                   String suffix, FileResult result) {
    StringBuilder message = status_line_begin_message(app, kind);
    string_builder_append(&message, prefix);
    session_append_recovery_name(&message, recovery);
    string_builder_append(&message, suffix);
    if (result != FileResult::Ok) file_result_append_message(&message, result);
    status_line_end_message(app, &message);
    app->is_draw_needed = true;
}

static void session_discard_document_recovery(App *app, const FileDocumentRecovery *recovery) {
    if (document_recovery_remove(app, recovery->id)) {
        session_report_restore(app, MessageKind::Information, recovery, string_literal("discarded the unsaved text of "), {},
                               FileResult::Ok);
    } else {
        session_report_restore(app, MessageKind::Warning, recovery, string_literal("the recovery file of "),
                               string_literal(" was not discarded: the next start asks again"), FileResult::Ok);
    }
}

static void session_begin_restore(App *app, uint32_t recovery_index) {
    Session *session = &app->session;
    const FileDocumentRecovery *recovery = &session->document_recoveries[recovery_index];
    uint32_t job_index = job_allocate(app, (uint8_t)SessionJobKind::LoadDocumentRecovery);
    Job *job = job_index != INVALID_INDEX ? &app->jobs.items[job_index] : nullptr;
    if (job != nullptr) {
        FileDocumentRecovery *loaded = &job->session_parameters.loaded_recovery;
        *loaded = *recovery;
        loaded->path = string_copy(recovery->path, &job->arena);
        loaded->recovery_path = string_copy(recovery->recovery_path, &job->arena);
        if (loaded->path.data == nullptr || loaded->recovery_path.data == nullptr) {
            job_discard(app, job_index);
            job = nullptr;
        }
    }
    if (job == nullptr) {
        session_report_restore(app, MessageKind::Error, recovery, string_literal("the unsaved text of "),
                               string_literal(" was not restored: too many jobs are running; the next start asks again"),
                               FileResult::Ok);
        return;
    }
    session->restore_step = SessionRestoreStep::Loading;
    session->restore_recovery_index = recovery_index;
    session->restore_job_index = job_index;
    job_start(app, job_index, JOB_LANE_NONE);
}

void session_execute_load_recovery(Job *job) {
    const FileDocumentRecovery *recovery = &job->session_parameters.loaded_recovery;
    SessionJobResult *result = &job->session_result;
    result->load_result = file_document_recovery_load(recovery, &result->loaded_content, &job->control);
    if (result->load_result != FileResult::Ok) return;
    String bytes = result->loaded_content.text.bytes;
    if (!document_create(&result->loaded_document, bytes, 1, &job->control)) {
        file_content_destroy(&result->loaded_content);
        result->load_result = FileResult::Cancelled;
        return;
    }
    result->loaded_indentation = indentation_detect({bytes.data, minimum(bytes.size, APP_DOCUMENT_SAMPLE_SIZE)});
    if (recovery->path.size > 0 && file_identity_read(recovery->path, &result->file_identity) != FileResult::Ok) {
        result->file_identity = {};
    }
}

static void session_end_restore(App *app) {
    Session *session = &app->session;
    if (session->has_restore_text)
        app_document_dispose(app, &session->restore_text_document, &session->restore_text_content);
    session->has_restore_text = false;
    session->restore_step = SessionRestoreStep::None;
    session->restore_job_index = INVALID_INDEX;
    session->restore_document_index = INVALID_INDEX;
}

void session_destroy_restore(App *app) {
    session_end_restore(app);
}

// The recovered text becomes a document without a file of its own, in a tab of the project that
// has or would have the file. `reason` says why the document of the file did not take it.
static void session_restore_beside(App *app, String reason) {
    Session *session = &app->session;
    const FileDocumentRecovery *recovery = &session->document_recoveries[session->restore_recovery_index];
    uint32_t project_index = INVALID_INDEX;
    if (recovery->path.size > 0) {
        uint32_t file_document_index = app_document_find(app, recovery->path);
        uint32_t tab_index =
            file_document_index != INVALID_INDEX ? tab_find_for_document(app, file_document_index) : INVALID_INDEX;
        if (tab_index != INVALID_INDEX) project_index = app->tabs[tab_index].project_index;
        if (project_index == INVALID_INDEX) project_index = project_find_containing(app, recovery->path);
    }
    if (project_index == INVALID_INDEX) project_index = app->active_project_index;
    if (project_index == INVALID_INDEX && recovery->path.size > 0 && app_open_path(app, path_directory(recovery->path))) {
        project_index = app->active_project_index;
    }
    uint32_t document_index = INVALID_INDEX;
    if (project_index == INVALID_INDEX) {
        session_report_restore(app, MessageKind::Warning, recovery, string_literal("the unsaved text of "),
                               string_literal(" needs a project to be restored in: add one (Shift+Command+O); the next "
                                              "start asks again"),
                               FileResult::Ok);
    } else if (!project_has_room_for_tab(app, project_index)) {
        session_report_restore(app, MessageKind::Warning, recovery, string_literal("the unsaved text of "),
                               string_literal(" was not restored: too many tabs are open; the next start asks again"),
                               FileResult::Ok);
    } else {
        // Its message, when the table is full, is the one of every new document.
        document_index = app_document_create_unsaved(app, &session->restore_text_document, &session->restore_text_content,
                                                     session->restore_indentation);
    }
    if (document_index == INVALID_INDEX) {
        session_end_restore(app);
        return;
    }
    session->has_restore_text = false;
    tab_open_document(app, project_index, document_index);
    document_recovery_adopt(app, document_index, recovery->id, recovery->size, recovery->path.size == 0);
    // A warning only where the text did not go where the user would look for it.
    StringBuilder message =
        status_line_begin_message(app, recovery->path.size > 0 ? MessageKind::Warning : MessageKind::Information);
    if (recovery->path.size > 0) {
        status_line_append_path(&message, path_file_name(recovery->path));
        string_builder_append(&message, reason);
        string_builder_append(&message, string_literal(": its unsaved text is in "));
    } else {
        string_builder_append(&message, string_literal("restored unsaved text without a file as "));
    }
    status_line_append_path(&message, app_document_name(app, document_index));
    status_line_end_message(app, &message);
    app->is_draw_needed = true;
    session_request_write(app);
    session_end_restore(app);
}

// The document of the file is loaded: it takes the recovered text as one edit when it is still
// what the text was written against, and otherwise the text is restored beside it.
static void session_restore_into_document(App *app) {
    Session *session = &app->session;
    const FileDocumentRecovery *recovery = &session->document_recoveries[session->restore_recovery_index];
    uint32_t document_index = session->restore_document_index;
    AppDocument *entry = &app->documents[document_index];
    String text = session->restore_text_content.text.bytes;
    if (entry->is_read_only || entry->is_removed_file || entry->is_file_missing ||
        !file_identity_equals(&entry->identity, &recovery->expected_identity)) {
        session_restore_beside(app, string_literal(" changed on disk"));
        return;
    }
    if (app_document_is_unsaved(app, document_index)) {
        session_restore_beside(app, string_literal(" has other unsaved text"));
        return;
    }
    if (text.size > SESSION_RESTORE_EDIT_SIZE_LIMIT) {
        session_restore_beside(app, string_literal(" takes no edit above 8 MB"));
        return;
    }
    DocumentEdit edit = {0, entry->document.size, text};
    if (!document_apply_edits(&entry->document, &edit, 1, entry->document.change_sequence + 1)) {
        session_restore_beside(app, string_literal(" has no room for the edit"));
        return;
    }
    document_recovery_adopt(app, document_index, recovery->id, recovery->size, true);
    session_report_restore(app, MessageKind::Information, recovery, string_literal("restored the unsaved text of "),
                           string_literal(": undo takes it back"), FileResult::Ok);
    session_request_write(app);
    session_end_restore(app);
}

void session_handle_load_recovery(App *app, uint32_t job_index) {
    Session *session = &app->session;
    SessionJobResult *result = &app->jobs.items[job_index].session_result;
    bool is_wanted = session->is_created && !app->is_closing && session->restore_step == SessionRestoreStep::Loading &&
                     session->restore_job_index == job_index;
    if (!is_wanted) {
        if (result->load_result == FileResult::Ok) {
            app_document_dispose(app, &result->loaded_document, &result->loaded_content);
        }
        return;
    }
    const FileDocumentRecovery *recovery = &session->document_recoveries[session->restore_recovery_index];
    session->restore_job_index = INVALID_INDEX;
    if (result->load_result != FileResult::Ok) {
        if (result->load_result == FileResult::VerifyFailed) {
            StringBuilder message = status_line_begin_message(app, MessageKind::Warning);
            string_builder_append(&message, string_literal("the recovery file of "));
            session_append_recovery_name(&message, recovery);
            string_builder_append(&message, string_literal(" cannot be read as text and was set aside in "));
            status_line_append_path(&message, session->unused_directory);
            status_line_end_message(app, &message);
        } else if (result->load_result == FileResult::NotFound) {
            session_report_restore(app, MessageKind::Warning, recovery, string_literal("the recovery file of "),
                                   string_literal(" is gone: nothing was restored"), FileResult::Ok);
        } else if (result->load_result != FileResult::Cancelled) {
            session_report_restore(app, MessageKind::Warning, recovery, string_literal("the unsaved text of "),
                                   string_literal(" was not restored, and the next start asks again: "),
                                   result->load_result);
        }
        app->is_draw_needed = true;
        session_end_restore(app);
        return;
    }
    session->restore_text_document = result->loaded_document;
    session->restore_text_content = result->loaded_content;
    session->restore_indentation = result->loaded_indentation;
    session->has_restore_text = true;
    result->loaded_document = {};
    result->loaded_content = {};

    if (recovery->path.size == 0) {
        session_restore_beside(app, {});
        return;
    }
    const FileIdentity *found = &result->file_identity;
    if (!found->is_present) {
        session_restore_beside(app, string_literal(" is gone from disk"));
    } else if ((found->mode & S_IFMT) != S_IFREG) {
        session_restore_beside(app, string_literal(" is not a file any more"));
    } else if (!file_identity_equals(found, &recovery->expected_identity)) {
        session_restore_beside(app, string_literal(" changed on disk"));
    } else if (!app_open_path(app, recovery->path)) {
        session_restore_beside(app, string_literal(" could not be opened"));
    } else {
        uint32_t document_index = app_document_find(app, recovery->path);
        if (document_index == INVALID_INDEX) {
            session_restore_beside(app, string_literal(" could not be opened"));
            return;
        }
        session->restore_step = SessionRestoreStep::Opening;
        session->restore_document_index = document_index;
    }
}

// Goes on with a restore that waits for the document of the file to load.
static void session_update_restore_step(App *app) {
    Session *session = &app->session;
    if (session->restore_step != SessionRestoreStep::Opening) return;
    const FileDocumentRecovery *recovery = &session->document_recoveries[session->restore_recovery_index];
    uint32_t document_index = session->restore_document_index;
    const AppDocument *entry = &app->documents[document_index];
    bool is_same_document =
        entry->is_used && !entry->is_closing && string_equals(app_document_path(app, document_index), recovery->path);
    if (!is_same_document) {
        session_restore_beside(app, string_literal(" could not be loaded"));
    } else if (entry->is_loaded && entry->load_job_index == INVALID_INDEX && !entry->has_reloaded_document) {
        session_restore_into_document(app);
    }
}

static void session_discard_recovery(App *app, const SessionRecovery *recovery) {
    uint32_t job_index = job_allocate(app, (uint8_t)SessionJobKind::DiscardRecovery);
    Job *job = job_index != INVALID_INDEX ? &app->jobs.items[job_index] : nullptr;
    if (job != nullptr) job->session_parameters.recovery_path = string_copy(recovery->recovery_path, &job->arena);
    if (job == nullptr || job->session_parameters.recovery_path.data == nullptr) {
        if (job != nullptr) job_discard(app, job_index);
        session_report(
            app, MessageKind::Error,
            string_literal("the recovery file was not discarded: too many jobs are running; the next start asks again"),
            FileResult::Ok);
        return;
    }
    job_start(app, job_index, JOB_LANE_NONE);
    StringBuilder message = status_line_begin_message(app, MessageKind::Information);
    string_builder_append(&message, string_literal("discarded the recovery file of "));
    status_line_append_path(&message, path_file_name(recovery->path));
    status_line_end_message(app, &message);
}

void session_update_recoveries(App *app) {
    Session *session = &app->session;
    uint32_t recovery_index = 0;
    uint32_t button_index = 0;
    if (question_take_answer(app, QuestionOwner::Session, &recovery_index, &button_index)) {
        session->is_recovery_asked = false;
        session->next_recovery = recovery_index + 1;
        if (recovery_index < session->recovery_count) {
            const SessionRecovery *recovery = &session->recoveries[recovery_index];
            if (button_index == (uint32_t)RecoveryAnswer::OpenBoth) session_open_recovery(app, recovery);
            if (button_index == (uint32_t)RecoveryAnswer::Discard) session_discard_recovery(app, recovery);
        } else {
            uint32_t document_recovery_index = recovery_index - session->recovery_count;
            const FileDocumentRecovery *recovery = &session->document_recoveries[document_recovery_index];
            if (button_index == (uint32_t)DocumentRecoveryAnswer::Restore)
                session_begin_restore(app, document_recovery_index);
            if (button_index == (uint32_t)DocumentRecoveryAnswer::Discard) session_discard_document_recovery(app, recovery);
        }
        app->is_draw_needed = true;
    }
    session_update_restore_step(app);
    // A quit is "later" for every rewrite that has no answer yet: no question holds it up.
    if (app->closing.kind == ClosingKind::Quit || app->should_quit) {
        if (session->is_recovery_asked) {
            question_close(app, QuestionOwner::Session);
            session->is_recovery_asked = false;
            // The closing looked at the question earlier in this frame and waits for it.
            app_request_frame(app);
        }
        return;
    }
    // The job of the start and a restore that runs come first: one thing at a time.
    if (session->is_recovery_asked || session->start_job_index != INVALID_INDEX ||
        session->restore_step != SessionRestoreStep::None) {
        return;
    }
    if (session->next_recovery < session->recovery_count) {
        session->is_recovery_asked = session_ask_recovery(app, session->next_recovery);
    } else if (session->next_recovery < session->recovery_count + session->document_recovery_count) {
        session->is_recovery_asked = session_ask_document_recovery(app, session->next_recovery - session->recovery_count);
    } else if ((session->has_more_recoveries || session->has_more_document_recoveries) && !app->question.is_open) {
        session_report(app, MessageKind::Warning,
                       session->has_more_recoveries
                           ? string_literal("more rewrites did not finish than one start asks about: the next start "
                                            "asks about the rest")
                           : string_literal("more recovery files than one start asks about: the next start asks about "
                                            "the rest"),
                       FileResult::Ok);
        session->has_more_recoveries = false;
        session->has_more_document_recoveries = false;
    }
}
