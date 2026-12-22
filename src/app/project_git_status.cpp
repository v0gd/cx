#include "app/app.h"
#include "app/project_git_internal.h"

// Appends a branch or ref name, cut to PROJECT_GIT_STATUS_NAME_CODE_POINT_LIMIT code points and
// PROJECT_GIT_STATUS_NAME_SIZE_LIMIT bytes.
static void project_git_append_name(StringBuilder *text, String name) {
    uint64_t end_offset = 0;
    uint32_t code_point_count = 0;
    while (end_offset < name.size && code_point_count < PROJECT_GIT_STATUS_NAME_CODE_POINT_LIMIT) {
        uint64_t next_offset = end_offset + 1;
        while (next_offset < name.size && (name.data[next_offset] & 0xC0) == 0x80) next_offset += 1;
        if (next_offset > PROJECT_GIT_STATUS_NAME_SIZE_LIMIT) break;
        end_offset = next_offset;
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
    ThemeColor color = git->problem != ProjectGitProblem::None ? ThemeColor::WarningText : ThemeColor::TextDim;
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
    case ProjectGitProblem::OutsideWorkTree: return string_literal("no diff: outside the work tree");
    case ProjectGitProblem::OtherRepository: return string_literal("no diff: in another repository");
    case ProjectGitProblem::SymbolicLink: return string_literal("no diff: symbolic link at the base");
    case ProjectGitProblem::Submodule: return string_literal("no diff: submodule at the base");
    case ProjectGitProblem::StoredInLfs: return string_literal("no diff: stored in Git LFS");
    case ProjectGitProblem::TooLarge: return string_literal("no diff: the base version is too large");
    case ProjectGitProblem::TooManyLines: return string_literal("no diff: too many lines");
    }
    return {};
}

// 1 when the last line of the document is the empty line behind its last line terminator, which is
// no line as git counts.
static uint64_t project_git_uncounted_line_count(const Document *document) {
    LineRange last_line = document_line_range(document, document_line_count(document) - 1);
    return last_line.start_offset == last_line.end_offset ? 1 : 0;
}

// The lines of the last hunk as git counts them; `base_document` is null for a file that is not at
// the base. Only a hunk that reaches the ends of the two documents is counted differently. Where
// it has lines on one side only, the equal lines in front of it are the last line of one text and
// a line with a line terminator of the other, which differ for git: they are counted with the hunk.
static void project_git_count_last_hunk(const DiffHunk *hunk, const Document *document, const Document *base_document,
                                        uint64_t *base_count, uint64_t *document_count) {
    *base_count = hunk->base_line_count;
    *document_count = hunk->document_line_count;
    if (hunk->document_first_line + hunk->document_line_count != document_line_count(document)) return;
    if (base_document == nullptr) {
        *document_count -= project_git_uncounted_line_count(document);
        return;
    }
    if (hunk->base_first_line + hunk->base_line_count != document_line_count(base_document)) return;
    bool is_one_sided = hunk->base_line_count == 0 || hunk->document_line_count == 0;
    if (is_one_sided && hunk->base_first_line > 0 && hunk->document_first_line > 0) {
        *base_count += 1;
        *document_count += 1;
    }
    if (*document_count > 0) *document_count -= project_git_uncounted_line_count(document);
    if (*base_count > 0) *base_count -= project_git_uncounted_line_count(base_document);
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
        uint64_t base_count = hunk->base_line_count;
        uint64_t document_count = hunk->document_line_count;
        // Only the last hunk can reach the ends of the two documents.
        if (index + 1 == diff->hunks.count && diff->followed_change_sequence == document->change_sequence) {
            project_git_count_last_hunk(hunk, document, diff_base != nullptr ? &diff_base->document : nullptr, &base_count,
                                        &document_count);
        }
        uint64_t modified_count = minimum(base_count, document_count);
        counts->modified_count += modified_count;
        counts->added_count += document_count - modified_count;
        counts->removed_count += base_count - modified_count;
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
    if (git->problem != ProjectGitProblem::None) {
        status_line_add_item(app, project_git_problem_item(git->problem), ThemeColor::WarningText);
        return;
    }
    if (diff->base_kind != DiffBaseKind::None && diff->has_hunks) {
        if (!project_git_tab_count_lines(app, tab_index)) {
            status_line_add_item(app, waiting, ThemeColor::TextDim);
            return;
        }
        // Why every line counts as added.
        if (diff->base_kind == DiffBaseKind::Absent) {
            status_line_add_item(app, string_literal("not in the base"), ThemeColor::TextDim);
        }
        const ProjectGitLineCounts *counts = &tab_git->line_counts;
        project_git_add_count_part(app, '+', counts->added_count, ThemeColor::DiffAddedMarker, true);
        project_git_add_count_part(app, '~', counts->modified_count, ThemeColor::DiffModifiedMarker, false);
        project_git_add_count_part(app, '-', counts->removed_count, ThemeColor::DiffRemovedMarker, false);
        return;
    }
    tab_git->has_line_counts = false;
    tab_git->is_counting = false;
    // A problem that may mend stays in its item while the file is looked up again.
    bool is_looked_up = (tab_git->base_generation == git->base_generation && tab_git->load_job_index == INVALID_INDEX) ||
                        project_git_problem_may_mend(tab_git->problem);
    if (git->base_index == INVALID_INDEX || !is_looked_up) {
        status_line_add_item(app, waiting, ThemeColor::TextDim);
    } else if (tab_git->problem != ProjectGitProblem::None) {
        ThemeColor color = project_git_problem_is_warning(tab_git->problem) ? ThemeColor::WarningText : ThemeColor::TextDim;
        status_line_add_item(app, project_git_problem_item(tab_git->problem), color);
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
        } else if (project_git_shown_repository_state(git) == ProjectGitRepositoryState::Absent) {
            status_line_add_item(app, string_literal("no diff: no repository"), ThemeColor::TextDim);
        }
        return;
    }
    project_git_add_head_item(app, git);
    project_git_add_base_item(app, git);
    uint32_t tab_index = app_active_tab(app);
    if (tab_index != INVALID_INDEX) project_git_add_tab_item(app, git, tab_index);
}
