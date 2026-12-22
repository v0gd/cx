#include "app/app.h"
#include "app/project_git_internal.h"

// Appends a branch or ref name, cut to PROJECT_GIT_STATUS_NAME_CODE_POINT_LIMIT code points.
static void project_git_append_name(StringBuilder *text, String name) {
    uint64_t end_offset = 0;
    uint32_t code_point_count = 0;
    while (end_offset < name.size && code_point_count < PROJECT_GIT_STATUS_NAME_CODE_POINT_LIMIT) {
        end_offset += 1;
        while (end_offset < name.size && (name.data[end_offset] & 0xC0) == 0x80) end_offset += 1;
        code_point_count += 1;
    }
    string_builder_append(text, string_slice(name, 0, end_offset));
    if (end_offset < name.size) string_builder_append(text, string_literal("\xE2\x80\xA6"));
}

static void project_git_add_head_item(App *app, const ProjectGit *git) {
    const ProjectGitHead *head = &git->head;
    if (!head->is_known) return;
    uint8_t bytes[STATUS_ITEM_SIZE_LIMIT];
    StringBuilder text = {bytes, 0, STATUS_ITEM_SIZE_LIMIT, false};
    if (head->is_detached) {
        string_builder_append(&text, string_literal("detached "));
        for (uint32_t index = 0; index < 7; index += 1) {
            uint8_t byte = head->commit_id.bytes[index / 2];
            uint8_t digit = index % 2 == 0 ? byte >> 4 : byte & 15;
            string_builder_append_byte(&text, (uint8_t)(digit < 10 ? '0' + digit : 'a' + digit - 10));
        }
    } else {
        project_git_append_name(&text, {head->branch_name, head->branch_name_size});
    }
    status_line_add_item(app, string_builder_string(&text), ThemeColor::TextDim);
}

static void project_git_add_base_item(App *app, const ProjectGit *git) {
    const ProjectGitBaseChoice *choice = &git->base_choice;
    uint8_t bytes[STATUS_ITEM_SIZE_LIMIT];
    StringBuilder text = {bytes, 0, STATUS_ITEM_SIZE_LIMIT, false};
    string_builder_append(&text, string_literal("base: "));
    if (choice->kind == ProjectGitBaseKind::Head) {
        string_builder_append(&text, string_literal("HEAD"));
        if (git->base_state == ProjectGitBaseState::Resolved && !git->has_base_commit) {
            string_builder_append(&text, string_literal(" (no commit yet)"));
        }
    } else {
        project_git_append_name(&text, {choice->ref_name, choice->ref_name_size});
        if (choice->kind == ProjectGitBaseKind::MergeBase) string_builder_append(&text, string_literal(" (merge base)"));
    }
    ThemeColor color = git->base_state == ProjectGitBaseState::Failed ? ThemeColor::WarningText : ThemeColor::TextDim;
    status_line_add_button_item(app, string_builder_string(&text), color, Command::ChooseBase);
}

static String project_git_problem_item(ProjectGitProblem problem) {
    switch (problem) {
    case ProjectGitProblem::None: break;
    case ProjectGitProblem::RefGone: return string_literal("no diff: the base ref is gone");
    case ProjectGitProblem::NoCommonCommit: return string_literal("no diff: no common commit");
    case ProjectGitProblem::MergeBaseTooFar: return string_literal("no diff: the merge base is too far");
    case ProjectGitProblem::TooManyFiles: return string_literal("no diff: too many files at the base");
    case ProjectGitProblem::ObjectMissing: return string_literal("no diff: an object is missing");
    case ProjectGitProblem::Unreadable: return string_literal("no diff: the base is unreadable");
    case ProjectGitProblem::SymbolicLink: return string_literal("no diff: symbolic link at the base");
    case ProjectGitProblem::Submodule: return string_literal("no diff: submodule at the base");
    case ProjectGitProblem::StoredInLfs: return string_literal("no diff: stored in Git LFS");
    case ProjectGitProblem::TooLarge: return string_literal("no diff: the base version is too large");
    case ProjectGitProblem::TooManyLines: return string_literal("no diff: too many lines");
    }
    return {};
}

// 1 when the lines [first_line, first_line + line_count) end with the empty line behind the last
// line terminator of the document, which is no line as git counts.
static uint64_t project_git_uncounted_line_count(const Document *document, uint64_t first_line, uint64_t line_count) {
    uint64_t document_lines = document_line_count(document);
    if (line_count == 0 || first_line + line_count != document_lines) return 0;
    LineRange last_line = document_line_range(document, document_lines - 1);
    return last_line.start_offset == last_line.end_offset ? 1 : 0;
}

// One step of counting the lines of the hunks as they are now. Returns false while the tab has no
// counts to show.
static bool project_git_tab_count_lines(App *app, uint32_t tab_index) {
    Tab *tab = &app->tabs[tab_index];
    ProjectGitTab *tab_git = &tab->git;
    const DocumentDiff *diff = &tab->diff;
    const Document *document = &app->documents[tab->document_index].document;
    const DiffBase *diff_base =
        diff->base_kind == DiffBaseKind::Present ? project_git_tab_diff_base(app, tab_index) : nullptr;
    if (tab_git->has_line_counts && tab_git->counted_hunks_generation == diff->hunks_generation) return true;
    if (!tab_git->is_counting || tab_git->counting_hunks_generation != diff->hunks_generation) {
        tab_git->is_counting = true;
        tab_git->counting_hunks_generation = diff->hunks_generation;
        tab_git->counting_hunk_index = 0;
        tab_git->counting_line_counts = {};
    }
    ProjectGitLineCounts *counts = &tab_git->counting_line_counts;
    uint64_t end_index = minimum(diff->hunks.count, tab_git->counting_hunk_index + PROJECT_GIT_COUNTED_HUNK_LIMIT);
    for (uint64_t index = tab_git->counting_hunk_index; index < end_index; index += 1) {
        const DiffHunk *hunk = &diff->hunks.items[index];
        uint64_t base_line_count = hunk->base_line_count;
        uint64_t document_line_count = hunk->document_line_count;
        if (index + 1 == diff->hunks.count && diff->followed_change_sequence == document->change_sequence) {
            // Only the last hunk can reach the ends of the two documents.
            document_line_count -=
                project_git_uncounted_line_count(document, hunk->document_first_line, hunk->document_line_count);
            if (diff_base != nullptr) {
                base_line_count -=
                    project_git_uncounted_line_count(&diff_base->document, hunk->base_first_line, hunk->base_line_count);
            }
        }
        uint64_t modified_count = minimum(base_line_count, document_line_count);
        counts->modified_count += modified_count;
        counts->added_count += document_line_count - modified_count;
        counts->removed_count += base_line_count - modified_count;
    }
    tab_git->counting_hunk_index = end_index;
    if (end_index < diff->hunks.count) {
        // The next step is taken when the status line is drawn again.
        app->is_draw_needed = true;
        app_request_frame(app);
        return tab_git->has_line_counts;
    }
    tab_git->is_counting = false;
    tab_git->has_line_counts = true;
    tab_git->line_counts = *counts;
    tab_git->counted_hunks_generation = diff->hunks_generation;
    return true;
}

bool project_git_tab_line_counts(const App *app, uint32_t tab_index, ProjectGitLineCounts *counts) {
    const ProjectGitTab *tab_git = &app->tabs[tab_index].git;
    *counts = tab_git->has_line_counts ? tab_git->line_counts : ProjectGitLineCounts{};
    return tab_git->has_line_counts;
}

static void project_git_add_count_part(App *app, uint8_t sign, uint64_t count, ThemeColor color, bool is_first) {
    uint8_t bytes[32];
    StringBuilder text = {bytes, 0, sizeof(bytes), false};
    if (!is_first) string_builder_append_byte(&text, ' ');
    string_builder_append_byte(&text, sign);
    string_builder_append_uint64(&text, count);
    if (is_first) {
        status_line_add_item(app, string_builder_string(&text), color);
    } else {
        status_line_continue_item(app, string_builder_string(&text), color);
    }
}

static void project_git_add_tab_item(App *app, const ProjectGit *git, uint32_t tab_index) {
    Tab *tab = &app->tabs[tab_index];
    ProjectGitTab *tab_git = &tab->git;
    const AppDocument *entry = &app->documents[tab->document_index];
    const DocumentDiff *diff = &tab->diff;
    if (entry->path_size == 0 || !entry->is_loaded) return;
    String waiting = string_literal("comparing");
    if (git->base_state == ProjectGitBaseState::Failed) {
        status_line_add_item(app, project_git_problem_item(git->problem), ThemeColor::WarningText);
        return;
    }
    if (diff->base_kind != DiffBaseKind::None && diff->has_hunks) {
        if (!project_git_tab_count_lines(app, tab_index)) {
            status_line_add_item(app, waiting, ThemeColor::TextDim);
            return;
        }
        const ProjectGitLineCounts *counts = &tab_git->line_counts;
        project_git_add_count_part(app, '+', counts->added_count, ThemeColor::DiffAddedMarker, true);
        project_git_add_count_part(app, '~', counts->modified_count, ThemeColor::DiffModifiedMarker, false);
        project_git_add_count_part(app, '-', counts->removed_count, ThemeColor::DiffRemovedMarker, false);
        return;
    }
    tab_git->has_line_counts = false;
    tab_git->is_counting = false;
    bool is_looked_up = tab_git->base_generation == git->base_generation && tab_git->load_job_index == INVALID_INDEX;
    if (git->base_index == INVALID_INDEX || !is_looked_up) {
        status_line_add_item(app, waiting, ThemeColor::TextDim);
    } else if (tab_git->problem != ProjectGitProblem::None) {
        status_line_add_item(app, project_git_problem_item(tab_git->problem), ThemeColor::WarningText);
    } else if (tab_git->base_kind != DiffBaseKind::None) {
        status_line_add_item(app, waiting, ThemeColor::TextDim);
    }
}

void project_git_add_status_items(App *app) {
    uint32_t project_index = app->active_project_index;
    if (project_index == INVALID_INDEX) return;
    const ProjectGit *git = &app->projects[project_index].git;
    if (git->repository_state != ProjectGitRepositoryState::Open) {
        if (git->open_problem_size > 0) {
            status_line_add_button_item(app, string_literal("no diff: the repository is unreadable"),
                                        ThemeColor::WarningText, Command::ChooseBase);
        }
        return;
    }
    project_git_add_head_item(app, git);
    project_git_add_base_item(app, git);
    uint32_t tab_index = app_active_tab(app);
    if (tab_index != INVALID_INDEX) project_git_add_tab_item(app, git, tab_index);
}
