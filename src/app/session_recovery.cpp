#include "app/app.h"
#include "app/session_internal.h"

// The bytes of a path that a question shows: its end, which names the file.
constexpr uint64_t SESSION_QUESTION_PATH_SIZE_LIMIT = 120;

enum struct RecoveryAnswer : uint32_t {
    OpenBoth,
    Discard,
    Later,
};

void session_begin_start(App *app) {
    uint32_t job_index = job_allocate(app, (uint8_t)SessionJobKind::Start);
    if (job_index == INVALID_INDEX) return;
    job_start(app, job_index, JOB_LANE_NONE);
}

void session_execute_start(Job *job) {
    SessionJobResult *result = &job->session_result;
    result->recovery_result =
        file_recovery_list(SESSION_RECOVERY_LIMIT + 1, &job->arena, &result->recoveries, &result->recovery_count);
    result->leftover_result = file_private_copy_remove_leftovers(&job->control);
}

void session_handle_start(App *app, uint32_t job_index) {
    Session *session = &app->session;
    const SessionJobResult *result = &app->jobs.items[job_index].session_result;
    if (app->is_closing) return;
    if (result->leftover_result != FileResult::Ok && result->leftover_result != FileResult::Cancelled) {
        session_report(app, MessageKind::Warning,
                       string_literal("private copies that an earlier run left behind were not removed: "),
                       result->leftover_result);
    }
    if (result->recovery_result != FileResult::Ok) {
        if (result->recovery_result != FileResult::Cancelled) {
            session_report(app, MessageKind::Warning, string_literal("unfinished rewrites were not looked for: "),
                           result->recovery_result);
        }
        return;
    }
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
    string_builder_append(&message, path_file_name(recovery->path));
    status_line_end_message(app, &message);
}

void session_update_recoveries(App *app) {
    Session *session = &app->session;
    uint32_t recovery_index = 0;
    uint32_t button_index = 0;
    if (question_take_answer(app, QuestionOwner::Session, &recovery_index, &button_index)) {
        session->is_recovery_asked = false;
        session->next_recovery = recovery_index + 1;
        const SessionRecovery *recovery = &session->recoveries[recovery_index];
        if (button_index == (uint32_t)RecoveryAnswer::OpenBoth) session_open_recovery(app, recovery);
        if (button_index == (uint32_t)RecoveryAnswer::Discard) session_discard_recovery(app, recovery);
        app->is_draw_needed = true;
    }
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
    if (session->is_recovery_asked) return;
    if (session->next_recovery < session->recovery_count) {
        session->is_recovery_asked = session_ask_recovery(app, session->next_recovery);
    } else if (session->has_more_recoveries && !app->question.is_open) {
        session->has_more_recoveries = false;
        session_report(
            app, MessageKind::Warning,
            string_literal("more rewrites did not finish than one start asks about: the next start asks about the rest"),
            FileResult::Ok);
    }
}
