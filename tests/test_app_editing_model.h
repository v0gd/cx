#pragma once

#include "app_test_helpers.h"
#include "text/unicode.h"

// A model of editing as the user asks for it with keys, text, the pointer and the clipboard: the
// text as one byte string, the selections as a list, and every command in the most naive way,
// by scanning the whole text. Written from app/command.h, app/editing.h, view/view.h and
// view/layout.h; of the code under test it uses only cluster_next and cluster_class, which the
// tests of the text module judge. Lines stay shorter than a segment (view/layout.h), so that a
// line is laid out as a whole.

constexpr uint64_t EDIT_MODEL_TEXT_CAPACITY = 1 << 17;
constexpr uint32_t EDIT_MODEL_SELECTION_CAPACITY = 512;
constexpr uint32_t EDIT_MODEL_GROUP_CAPACITY = 1 << 15;
constexpr uint32_t EDIT_MODEL_ROW_CAPACITY = 2048;
constexpr uint32_t EDIT_MODEL_EDIT_CAPACITY = 4096;
constexpr uint64_t EDIT_MODEL_LINE_SIZE_LIMIT = 4096;

struct EditSelection {
    uint64_t anchor_offset;
    uint64_t caret_offset;
    uint32_t preferred_cell;
    bool has_preferred_cell;
    bool is_caret_at_row_end;
};

struct EditState {
    String text;
    EditSelection *selections;
    uint32_t selection_count;
    uint32_t main_selection_index;
};

// One undo group: the state before its first edit and after its last one.
struct EditGroup {
    EditState before;
    EditState after;
};

enum struct EditRun : uint8_t {
    None,
    Typing,
    DeletingLeft,
    DeletingRight,
};

struct EditRow {
    uint64_t start_offset;
    uint64_t end_offset;
    bool is_line_end;
};

struct EditChange {
    uint64_t offset;
    uint64_t removed_size;
    String inserted;
};

struct EditModel {
    Arena arena;     // the states of the undo groups
    Arena scratch;   // what a command needs while it runs
    uint8_t *text;
    uint64_t size;
    EditSelection selections[EDIT_MODEL_SELECTION_CAPACITY];
    uint32_t selection_count;
    uint32_t main_selection_index;

    EditGroup *groups;
    uint32_t applied_group_count;
    uint32_t group_count;
    EditRun run;
    uint64_t run_edit_count;
    uint64_t last_text_nanoseconds;

    uint8_t *clipboard;
    uint64_t clipboard_size;

    String line_terminator;
    String line_comment_prefix;
    String indent_increasing_characters;
    uint32_t indent_width;
    bool should_indent_with_spaces;
    uint32_t tab_width;
    uint32_t wrap_cell_count;   // 0 without soft wrap
    uint32_t page_row_count;

    uint64_t pointer_anchor_start_offset;
    uint64_t pointer_anchor_end_offset;
    uint8_t pointer_press_count;

    EditRow rows[EDIT_MODEL_ROW_CAPACITY];
    uint32_t row_count;
    EditChange changes[EDIT_MODEL_EDIT_CAPACITY];
    uint32_t change_count;

    // How often the brackets did something: a closing bracket took a level of indentation along,
    // a line terminator between two brackets put the closing one on its own line.
    uint64_t outdenting_bracket_count;
    uint64_t opened_bracket_pair_count;
};

static inline void edit_model_create(EditModel *model, String text) {
    *model = {};
    model->arena = arena_create(1ull << 30);
    model->scratch = arena_create(64ull << 20);
    model->text = arena_allocate(&model->arena, EDIT_MODEL_TEXT_CAPACITY, 1);
    model->clipboard = arena_allocate(&model->arena, EDIT_MODEL_TEXT_CAPACITY, 1);
    model->groups = arena_allocate_array<EditGroup>(&model->arena, EDIT_MODEL_GROUP_CAPACITY);
    ASSERT(model->groups != nullptr && text.size <= EDIT_MODEL_TEXT_CAPACITY);
    memcpy(model->text, text.data, text.size);
    model->size = text.size;
    model->selection_count = 1;
}

static inline void edit_model_destroy(EditModel *model) {
    arena_destroy(&model->arena);
    arena_destroy(&model->scratch);
}

static inline uint64_t edit_selection_start(const EditSelection *selection) {
    return minimum(selection->anchor_offset, selection->caret_offset);
}

static inline uint64_t edit_selection_end(const EditSelection *selection) {
    return maximum(selection->anchor_offset, selection->caret_offset);
}

// The start of the line that `offset` lies in; the document size lies in the last line.
static inline uint64_t edit_line_start(const EditModel *model, uint64_t offset) {
    while (offset > 0 && model->text[offset - 1] != '\n') offset -= 1;
    return offset;
}

// Behind the line terminator of the line that starts at `line_start`.
static inline uint64_t edit_line_end(const EditModel *model, uint64_t line_start) {
    uint64_t offset = line_start;
    while (offset < model->size && model->text[offset] != '\n') offset += 1;
    return offset < model->size ? offset + 1 : offset;
}

// In front of the line terminator, which is "\n" or "\r\n".
static inline uint64_t edit_line_content_end(const EditModel *model, uint64_t line_start) {
    uint64_t offset = line_start;
    while (offset < model->size && model->text[offset] != '\n') offset += 1;
    if (offset < model->size && offset > line_start && model->text[offset - 1] == '\r') offset -= 1;
    return offset;
}

static inline Cluster edit_cluster_at(const EditModel *model, uint64_t offset, uint64_t content_end) {
    return cluster_next(model->text + offset, content_end - offset);
}

// The largest place a caret may stand at or before `offset`.
static inline uint64_t edit_boundary_at_or_before(const EditModel *model, uint64_t offset) {
    offset = minimum(offset, model->size);
    uint64_t boundary = edit_line_start(model, offset);
    uint64_t content_end = edit_line_content_end(model, boundary);
    while (boundary < content_end) {
        uint64_t size = edit_cluster_at(model, boundary, content_end).size;
        if (boundary + size > offset) break;
        boundary += size;
    }
    return boundary;
}

static inline uint64_t edit_boundary_at_or_behind(const EditModel *model, uint64_t offset) {
    offset = minimum(offset, model->size);
    uint64_t boundary = edit_line_start(model, offset);
    uint64_t content_end = edit_line_content_end(model, boundary);
    if (offset > content_end) return edit_line_end(model, boundary);
    while (boundary < offset) boundary += edit_cluster_at(model, boundary, content_end).size;
    return boundary;
}

// One cluster back or on; a line terminator counts as one.
static inline uint64_t edit_boundary_before(const EditModel *model, uint64_t offset) {
    uint64_t line_start = edit_line_start(model, offset);
    if (offset == line_start) return offset == 0 ? 0 : edit_line_content_end(model, edit_line_start(model, offset - 1));
    return edit_boundary_at_or_before(model, offset - 1);
}

static inline uint64_t edit_boundary_behind(const EditModel *model, uint64_t offset) {
    uint64_t line_start = edit_line_start(model, offset);
    uint64_t content_end = edit_line_content_end(model, line_start);
    if (offset >= content_end) return edit_line_end(model, line_start);
    return offset + edit_cluster_at(model, offset, content_end).size;
}

static inline uint32_t edit_cluster_cell_count(const EditModel *model, Cluster cluster, uint32_t cell) {
    if (cluster.kind != ClusterKind::TabCharacter) return cluster.cell_count;
    uint32_t tab_width = maximum(model->tab_width, 1u);
    uint32_t cell_count = tab_width - cell % tab_width;
    if (model->wrap_cell_count == 0) return cell_count;
    // Never more than the cells left in the row, and never less than one.
    return cell >= model->wrap_cell_count ? 1 : minimum(cell_count, model->wrap_cell_count - cell);
}

// The rows of the line that starts at `line_start`, into model->rows.
static inline void edit_lay_out_line(EditModel *model, uint64_t line_start) {
    uint64_t content_end = edit_line_content_end(model, line_start);
    ASSERT(content_end - line_start <= EDIT_MODEL_LINE_SIZE_LIMIT);
    uint32_t wrap_cell_count = model->wrap_cell_count;
    model->row_count = 0;
    uint64_t row_start = line_start;
    while (true) {
        uint64_t offset = row_start;
        uint64_t break_offset = 0;
        bool has_break = false;
        uint32_t cell = 0;
        uint64_t row_end = content_end;
        while (offset < content_end) {
            Cluster cluster = edit_cluster_at(model, offset, content_end);
            uint32_t cell_count = edit_cluster_cell_count(model, cluster, cell);
            bool is_first = offset == row_start;
            if (wrap_cell_count > 0 && !is_first && cell + cell_count > wrap_cell_count) {
                // In front of a cluster of two cells a row may end as well.
                row_end = has_break && cell_count != 2 ? break_offset : offset;
                break;
            }
            if (cell_count == 2 && !is_first) {
                has_break = true;
                break_offset = offset;
            }
            cell += cell_count;
            offset += cluster.size;
            if (cell_count == 2 || cluster_class(cluster) == CodePointClass::Whitespace) {
                has_break = true;
                break_offset = offset;
            }
        }
        ASSERT(model->row_count < EDIT_MODEL_ROW_CAPACITY);
        model->rows[model->row_count] = {row_start, row_end, row_end == content_end};
        model->row_count += 1;
        if (row_end == content_end) break;
        row_start = row_end;
    }
}

// Lays out the line of the caret and returns the index of the row that shows it.
static inline uint32_t edit_caret_row(EditModel *model, const EditSelection *selection) {
    edit_lay_out_line(model, edit_line_start(model, selection->caret_offset));
    uint64_t offset = selection->caret_offset;
    for (uint32_t index = 0; index < model->row_count; index += 1) {
        const EditRow *row = &model->rows[index];
        if (offset > row->end_offset) continue;
        if (offset == row->end_offset && !row->is_line_end && !selection->is_caret_at_row_end) continue;
        return index;
    }
    return model->row_count - 1;
}

static inline uint32_t edit_cell_at_offset(const EditModel *model, const EditRow *row, uint64_t offset) {
    uint32_t cell = 0;
    uint64_t walked = row->start_offset;
    while (walked < row->end_offset) {
        Cluster cluster = edit_cluster_at(model, walked, row->end_offset);
        if (walked + cluster.size > offset) break;
        cell += edit_cluster_cell_count(model, cluster, cell);
        walked += cluster.size;
    }
    return cell;
}

// The cluster boundary of the row nearest to `cell`, the later one when both are as near.
static inline uint64_t edit_offset_at_cell(const EditModel *model, const EditRow *row, double cell) {
    uint32_t walked_cell = 0;
    uint64_t offset = row->start_offset;
    while (offset < row->end_offset) {
        Cluster cluster = edit_cluster_at(model, offset, row->end_offset);
        uint32_t cell_count = edit_cluster_cell_count(model, cluster, walked_cell);
        if (cell < (double)walked_cell + (double)cell_count * 0.5) break;
        walked_cell += cell_count;
        offset += cluster.size;
    }
    return offset;
}

// Orders the selections by their start and joins those that overlap or touch. The joined one has
// the direction of the main selection when that is part of it, else of the first.
static inline void edit_join_selections(EditModel *model) {
    EditSelection *selections = model->selections;
    for (uint32_t index = 1; index < model->selection_count; index += 1) {
        for (uint32_t moved = index;
             moved > 0 && edit_selection_start(&selections[moved]) < edit_selection_start(&selections[moved - 1]);
             moved -= 1) {
            EditSelection swapped = selections[moved];
            selections[moved] = selections[moved - 1];
            selections[moved - 1] = swapped;
            if (model->main_selection_index == moved) {
                model->main_selection_index = moved - 1;
            } else if (model->main_selection_index == moved - 1) {
                model->main_selection_index = moved;
            }
        }
    }
    uint32_t main_selection_index = model->main_selection_index;
    uint32_t joined_count = 0;
    for (uint32_t index = 0; index < model->selection_count; index += 1) {
        EditSelection selection = selections[index];
        EditSelection *last = joined_count > 0 ? &selections[joined_count - 1] : nullptr;
        if (last == nullptr || edit_selection_start(&selection) > edit_selection_end(last)) {
            if (index == main_selection_index) model->main_selection_index = joined_count;
            selections[joined_count] = selection;
            joined_count += 1;
            continue;
        }
        EditSelection source = index == main_selection_index ? selection : *last;
        uint64_t start_offset = minimum(edit_selection_start(last), edit_selection_start(&selection));
        uint64_t end_offset = maximum(edit_selection_end(last), edit_selection_end(&selection));
        bool is_caret_at_end = source.caret_offset >= source.anchor_offset;
        EditSelection joined = {};
        joined.anchor_offset = is_caret_at_end ? start_offset : end_offset;
        joined.caret_offset = is_caret_at_end ? end_offset : start_offset;
        if (joined.caret_offset == source.caret_offset) {
            joined.preferred_cell = source.preferred_cell;
            joined.has_preferred_cell = source.has_preferred_cell;
            joined.is_caret_at_row_end = source.is_caret_at_row_end;
        }
        *last = joined;
        if (index == main_selection_index) model->main_selection_index = joined_count - 1;
    }
    model->selection_count = joined_count;
}

static inline void edit_drop_preferred_cells(EditModel *model) {
    for (uint32_t index = 0; index < model->selection_count; index += 1) model->selections[index].has_preferred_cell = false;
}

static inline EditState edit_save_state(EditModel *model) {
    EditState state = {};
    uint8_t *text = arena_allocate(&model->arena, maximum<uint64_t>(model->size, 1), 1);
    state.selections = arena_allocate_array<EditSelection>(&model->arena, model->selection_count);
    ASSERT(text != nullptr && state.selections != nullptr);
    memcpy(text, model->text, model->size);
    memcpy(state.selections, model->selections, model->selection_count * sizeof(EditSelection));
    state.text = {text, model->size};
    state.selection_count = model->selection_count;
    state.main_selection_index = model->main_selection_index;
    return state;
}

static inline void edit_restore_state(EditModel *model, const EditState *state) {
    memcpy(model->text, state->text.data, state->text.size);
    model->size = state->text.size;
    memcpy(model->selections, state->selections, state->selection_count * sizeof(EditSelection));
    model->selection_count = state->selection_count;
    model->main_selection_index = state->main_selection_index;
}

static inline void edit_add_change(EditModel *model, uint64_t offset, uint64_t removed_size, String inserted) {
    ASSERT(model->change_count < EDIT_MODEL_EDIT_CAPACITY);
    model->changes[model->change_count] = {offset, removed_size, inserted};
    model->change_count += 1;
}

// Applies model->changes, which ascend and do not overlap, as one edit of kind `run`: it continues
// the undo group of the edit before it when both belong to one run of typing or deleting.
// `selections` are the selections afterwards, which are then moved to cluster boundaries: an empty
// one on when `should_move_carets_on`, else back, and the ends of the others outward.
static inline void edit_apply_changes(EditModel *model, EditRun run, const EditSelection *selections,
                                      uint32_t selection_count, bool should_move_carets_on) {
    bool is_same_group = run != EditRun::None && run == model->run && model->applied_group_count > 0 &&
                         model->run_edit_count + model->change_count <= DOCUMENT_EDITS_PER_CALL_LIMIT;
    if (!is_same_group) {
        ASSERT(model->applied_group_count < EDIT_MODEL_GROUP_CAPACITY);
        model->groups[model->applied_group_count].before = edit_save_state(model);
        model->applied_group_count += 1;
        model->group_count = model->applied_group_count;
        model->run_edit_count = 0;
    }
    model->run_edit_count += model->change_count;
    model->run = run;

    uint64_t used_size = model->scratch.used_size;
    uint8_t *text = arena_allocate(&model->scratch, EDIT_MODEL_TEXT_CAPACITY, 1);
    ASSERT(text != nullptr);
    uint64_t size = 0;
    uint64_t offset = 0;
    for (uint32_t index = 0; index < model->change_count; index += 1) {
        const EditChange *change = &model->changes[index];
        ASSERT(change->offset >= offset && change->offset + change->removed_size <= model->size);
        ASSERT(size + (change->offset - offset) + change->inserted.size <= EDIT_MODEL_TEXT_CAPACITY);
        memcpy(text + size, model->text + offset, change->offset - offset);
        size += change->offset - offset;
        if (change->inserted.size > 0) memcpy(text + size, change->inserted.data, change->inserted.size);
        size += change->inserted.size;
        offset = change->offset + change->removed_size;
    }
    ASSERT(size + (model->size - offset) <= EDIT_MODEL_TEXT_CAPACITY);
    memcpy(text + size, model->text + offset, model->size - offset);
    size += model->size - offset;
    memcpy(model->text, text, size);
    model->size = size;
    arena_rewind(&model->scratch, used_size);
    model->change_count = 0;

    model->selection_count = selection_count;
    for (uint32_t index = 0; index < selection_count; index += 1) {
        EditSelection selection = {};
        uint64_t anchor_offset = selections[index].anchor_offset;
        uint64_t caret_offset = selections[index].caret_offset;
        if (anchor_offset == caret_offset) {
            selection.caret_offset = should_move_carets_on ? edit_boundary_at_or_behind(model, caret_offset)
                                                           : edit_boundary_at_or_before(model, caret_offset);
            selection.anchor_offset = selection.caret_offset;
        } else if (anchor_offset < caret_offset) {
            selection.anchor_offset = edit_boundary_at_or_before(model, anchor_offset);
            selection.caret_offset = edit_boundary_at_or_behind(model, caret_offset);
        } else {
            selection.caret_offset = edit_boundary_at_or_before(model, caret_offset);
            selection.anchor_offset = edit_boundary_at_or_behind(model, anchor_offset);
        }
        model->selections[index] = selection;
    }
    edit_join_selections(model);
    model->groups[model->applied_group_count - 1].after = edit_save_state(model);
}

// What a replacement does around one selection besides replacing it.
struct EditAround {
    uint64_t removed_size_before;   // bytes in front of the selection that go with it
    uint64_t size_behind_caret;     // bytes at the end of what is inserted that the caret stays in front of
};

// Replaces every selection: with `text`, or with one line of `lines` each when `lines` is not null.
// `around` has an element for each selection, or is null.
static inline void edit_replace_selections(EditModel *model, String text, const String *lines, const EditAround *around,
                                           EditRun run) {
    EditSelection after[EDIT_MODEL_SELECTION_CAPACITY];
    uint64_t inserted_size = 0;
    uint64_t removed_size = 0;
    for (uint32_t index = 0; index < model->selection_count; index += 1) {
        const EditSelection *selection = &model->selections[index];
        uint64_t start_offset =
            edit_selection_start(selection) - (around != nullptr ? around[index].removed_size_before : 0);
        uint64_t end_offset = edit_selection_end(selection);
        String inserted = lines != nullptr ? lines[index] : text;
        if (end_offset > start_offset || inserted.size > 0) {
            edit_add_change(model, start_offset, end_offset - start_offset, inserted);
        }
        inserted_size += inserted.size;
        after[index] = {};
        after[index].caret_offset =
            start_offset + inserted_size - removed_size - (around != nullptr ? around[index].size_behind_caret : 0);
        after[index].anchor_offset = after[index].caret_offset;
        removed_size += end_offset - start_offset;
    }
    if (model->change_count == 0) {
        model->run = EditRun::None;
    } else {
        edit_apply_changes(model, run, after, model->selection_count, true);
    }
    edit_drop_preferred_cells(model);
}

// Typed text. `now` is the time of the application: a pause ends a run of typing.
// The closing bracket of `opening` where that bracket indents, or 0: in plain text none does.
static inline uint8_t edit_closing_bracket(const EditModel *model, uint8_t opening) {
    bool is_indenting = false;
    String characters = model->indent_increasing_characters;
    for (uint64_t at = 0; at < characters.size; at += 1) is_indenting |= characters.data[at] == opening;
    if (!is_indenting) return 0;
    return opening == '{' ? '}' : (opening == '(' ? ')' : (opening == '[' ? ']' : 0));
}

// Typed text. `now` is the time of the application: a pause ends a run of typing. A closing bracket
// typed behind nothing but indentation takes one level of it away: the tab character in front of
// it, or the spaces in front of it, at most the indent width; of two carets in one indentation
// each takes what the one in front left.
static inline void edit_model_insert_text(EditModel *model, String text, uint64_t now) {
    if (now - minimum(now, model->last_text_nanoseconds) > EDITING_TYPING_PAUSE_NANOSECONDS) model->run = EditRun::None;
    model->last_text_nanoseconds = now;
    EditAround around[EDIT_MODEL_SELECTION_CAPACITY] = {};
    bool is_closing_bracket =
        text.size == 1 && text.data[0] != 0 &&
        (edit_closing_bracket(model, '{') == text.data[0] || edit_closing_bracket(model, '(') == text.data[0] ||
         edit_closing_bracket(model, '[') == text.data[0]);
    uint64_t previous_end = 0;
    for (uint32_t index = 0; index < model->selection_count && is_closing_bracket; index += 1) {
        uint64_t start_offset = edit_selection_start(&model->selections[index]);
        uint64_t line_start = edit_line_start(model, start_offset);
        uint64_t blank_start = start_offset;
        while (blank_start > line_start && (model->text[blank_start - 1] == ' ' || model->text[blank_start - 1] == '\t')) {
            blank_start -= 1;
        }
        uint64_t level_size = 0;
        if (blank_start == line_start && start_offset > line_start &&
            start_offset - line_start <= VIEW_INDENTATION_SIZE_LIMIT) {
            if (model->text[start_offset - 1] == '\t') {
                level_size = 1;
            } else {
                uint64_t indent_width = clamp<uint32_t>(model->indent_width, 1, VIEW_INDENT_WIDTH_LIMIT);
                while (level_size < indent_width && level_size < start_offset - line_start &&
                       model->text[start_offset - 1 - level_size] == ' ') {
                    level_size += 1;
                }
            }
        }
        around[index].removed_size_before = minimum(level_size, start_offset - previous_end);
        if (around[index].removed_size_before > 0) model->outdenting_bracket_count += 1;
        previous_end = edit_selection_end(&model->selections[index]);
    }
    edit_replace_selections(model, text, nullptr, around, EditRun::Typing);
}

static inline bool edit_has_selected_text(const EditModel *model) {
    for (uint32_t index = 0; index < model->selection_count; index += 1) {
        if (model->selections[index].anchor_offset != model->selections[index].caret_offset) return true;
    }
    return false;
}

static inline void edit_clipboard_append(EditModel *model, const uint8_t *bytes, uint64_t size) {
    ASSERT(model->clipboard_size + size <= EDIT_MODEL_TEXT_CAPACITY);
    memcpy(model->clipboard + model->clipboard_size, bytes, size);
    model->clipboard_size += size;
}

// The selected text joined with the line terminator, or with nothing selected the lines of the
// carets, each once and with a line terminator.
static inline void edit_model_copy(EditModel *model) {
    model->clipboard_size = 0;
    String terminator = model->line_terminator;
    bool has_selected_text = edit_has_selected_text(model);
    uint64_t previous_line_start = UINT64_MAX;
    for (uint32_t index = 0; index < model->selection_count; index += 1) {
        const EditSelection *selection = &model->selections[index];
        uint64_t start_offset = edit_selection_start(selection);
        uint64_t end_offset = edit_selection_end(selection);
        if (has_selected_text) {
            if (start_offset == end_offset) continue;
            if (model->clipboard_size > 0) edit_clipboard_append(model, terminator.data, terminator.size);
            edit_clipboard_append(model, model->text + start_offset, end_offset - start_offset);
            continue;
        }
        uint64_t line_start = edit_line_start(model, start_offset);
        if (line_start == previous_line_start) continue;
        previous_line_start = line_start;
        uint64_t line_end = edit_line_end(model, line_start);
        edit_clipboard_append(model, model->text + line_start, line_end - line_start);
        if (line_end == edit_line_content_end(model, line_start))
            edit_clipboard_append(model, terminator.data, terminator.size);
    }
}

// Clipboard text with every "\r\n", "\r" and "\n" as the line terminator of the document; one line
// for each selection when there are several selections and as many lines.
static inline void edit_model_paste(EditModel *model, String text) {
    uint64_t used_size = model->scratch.used_size;
    uint8_t *bytes = arena_allocate(&model->scratch, text.size * 2 + 1, 1);
    String *lines = arena_allocate_array<String>(&model->scratch, text.size + 1);
    ASSERT(bytes != nullptr && lines != nullptr);
    uint64_t size = 0;
    uint64_t line_count = 0;
    uint64_t offset = 0;
    while (offset < text.size) {
        uint64_t line_start = size;
        while (offset < text.size && text.data[offset] != '\n' && text.data[offset] != '\r') {
            bytes[size] = text.data[offset];
            size += 1;
            offset += 1;
        }
        lines[line_count] = {bytes + line_start, size - line_start};
        line_count += 1;
        if (offset == text.size) break;
        offset += text.data[offset] == '\r' && offset + 1 < text.size && text.data[offset + 1] == '\n' ? 2 : 1;
        memcpy(bytes + size, model->line_terminator.data, model->line_terminator.size);
        size += model->line_terminator.size;
    }
    bool is_line_per_selection = model->selection_count > 1 && line_count == model->selection_count;
    model->run = EditRun::None;
    edit_replace_selections(model, {bytes, size}, is_line_per_selection ? lines : nullptr, nullptr, EditRun::None);
    arena_rewind(&model->scratch, used_size);
}

static inline bool edit_model_undo(EditModel *model, bool is_redo) {
    model->run = EditRun::None;
    edit_drop_preferred_cells(model);
    if (is_redo) {
        if (model->applied_group_count == model->group_count) return false;
        edit_restore_state(model, &model->groups[model->applied_group_count].after);
        model->applied_group_count += 1;
    } else {
        if (model->applied_group_count == 0) return false;
        model->applied_group_count -= 1;
        edit_restore_state(model, &model->groups[model->applied_group_count].before);
    }
    edit_drop_preferred_cells(model);
    return true;
}

static inline bool edit_line_has_terminator(const EditModel *model, uint64_t line_start) {
    return edit_line_end(model, line_start) > edit_line_content_end(model, line_start);
}

// The previous start of a word: of the last run of clusters of one class that is not whitespace in
// front of `offset` in its line, else the line start; from a line start, in the line before.
static inline uint64_t edit_word_start_before(const EditModel *model, uint64_t offset) {
    uint64_t line_start = edit_line_start(model, offset);
    if (offset == line_start) {
        if (offset == 0) return 0;
        line_start = edit_line_start(model, offset - 1);
        offset = edit_line_content_end(model, line_start);
    }
    uint64_t word_start = line_start;
    bool has_cluster = false;
    CodePointClass previous_class = CodePointClass::Whitespace;
    for (uint64_t walked = line_start; walked < offset;) {
        Cluster cluster = edit_cluster_at(model, walked, offset);
        CodePointClass cluster_class_here = cluster_class(cluster);
        if (cluster_class_here != CodePointClass::Whitespace && (!has_cluster || cluster_class_here != previous_class)) {
            word_start = walked;
        }
        has_cluster = true;
        previous_class = cluster_class_here;
        walked += cluster.size;
    }
    return word_start;
}

// The next end of a word: behind the whitespace at `offset`, the end of the run of one class; from
// the end of a line, in the line behind it.
static inline uint64_t edit_word_end_behind(const EditModel *model, uint64_t offset) {
    uint64_t line_start = edit_line_start(model, offset);
    uint64_t content_end = edit_line_content_end(model, line_start);
    if (offset >= content_end) {
        if (!edit_line_has_terminator(model, line_start)) return content_end;
        offset = edit_line_end(model, line_start);
        content_end = edit_line_content_end(model, offset);
    }
    bool is_in_word = false;
    CodePointClass word_class = CodePointClass::Whitespace;
    while (offset < content_end) {
        Cluster cluster = edit_cluster_at(model, offset, content_end);
        CodePointClass cluster_class_here = cluster_class(cluster);
        if (!is_in_word && cluster_class_here != CodePointClass::Whitespace) {
            is_in_word = true;
            word_class = cluster_class_here;
        } else if (is_in_word && cluster_class_here != word_class) {
            break;
        }
        offset += cluster.size;
    }
    return offset;
}

// The word at the boundary `offset`: the run that starts there or contains it, else the one that
// ends there, else nothing.
static inline void edit_word_range(const EditModel *model, uint64_t offset, uint64_t *start_offset, uint64_t *end_offset) {
    uint64_t line_start = edit_line_start(model, offset);
    uint64_t content_end = edit_line_content_end(model, line_start);
    *start_offset = offset;
    *end_offset = offset;
    uint64_t run_start = line_start;
    while (run_start < content_end) {
        CodePointClass run_class = cluster_class(edit_cluster_at(model, run_start, content_end));
        uint64_t run_end = run_start;
        while (run_end < content_end && cluster_class(edit_cluster_at(model, run_end, content_end)) == run_class) {
            run_end += edit_cluster_at(model, run_end, content_end).size;
        }
        bool is_word = run_class != CodePointClass::Whitespace;
        if (is_word && run_start <= offset && offset < run_end) {
            *start_offset = run_start;
            *end_offset = run_end;
            return;
        }
        if (is_word && run_end == offset) *start_offset = run_start;
        run_start = run_end;
    }
}

// Moves from row `*row_index` of the line that is laid out to the document row above or below it;
// false at the first or last row of the document.
static inline bool edit_step_row(EditModel *model, bool is_down, uint32_t *row_index) {
    uint64_t line_start = model->rows[0].start_offset;
    if (is_down) {
        if (*row_index + 1 < model->row_count) {
            *row_index += 1;
            return true;
        }
        if (!edit_line_has_terminator(model, line_start)) return false;
        edit_lay_out_line(model, edit_line_end(model, line_start));
        *row_index = 0;
        return true;
    }
    if (*row_index > 0) {
        *row_index -= 1;
        return true;
    }
    if (line_start == 0) return false;
    edit_lay_out_line(model, edit_line_start(model, line_start - 1));
    *row_index = model->row_count - 1;
    return true;
}

// The caret of `selection` moved by `row_count` document rows at its cell. False when there are not
// that many rows.
static inline bool edit_place_on_row(EditModel *model, const EditSelection *selection, bool is_down, uint32_t row_count,
                                     EditSelection *placed) {
    uint32_t row_index = edit_caret_row(model, selection);
    const EditRow *row = &model->rows[row_index];
    uint32_t cell =
        selection->has_preferred_cell
            ? selection->preferred_cell
            : edit_cell_at_offset(model, row, clamp(selection->caret_offset, row->start_offset, row->end_offset));
    for (uint32_t step = 0; step < row_count; step += 1) {
        if (!edit_step_row(model, is_down, &row_index)) return false;
    }
    row = &model->rows[row_index];
    *placed = {};
    placed->caret_offset = edit_offset_at_cell(model, row, (double)cell);
    placed->anchor_offset = placed->caret_offset;
    placed->is_caret_at_row_end = placed->caret_offset == row->end_offset && !row->is_line_end;
    placed->preferred_cell = cell;
    placed->has_preferred_cell = true;
    return true;
}

static inline void edit_move_carets(EditModel *model, ViewCommand command, bool should_extend_selection) {
    bool is_down = command == ViewCommand::MoveDown || command == ViewCommand::MovePageDown;
    bool is_page = command == ViewCommand::MovePageUp || command == ViewCommand::MovePageDown;
    bool is_vertical = is_page || command == ViewCommand::MoveUp || command == ViewCommand::MoveDown;
    for (uint32_t index = 0; index < model->selection_count; index += 1) {
        EditSelection *selection = &model->selections[index];
        uint64_t caret_offset = selection->caret_offset;
        bool should_collapse = !should_extend_selection && selection->anchor_offset != caret_offset;
        EditSelection moved = {};
        if (is_vertical) {
            if (!edit_place_on_row(model, selection, is_down, is_page ? model->page_row_count : 1, &moved)) {
                moved = {};
                moved.caret_offset = is_down ? model->size : 0;
            }
        } else if (command == ViewCommand::MoveLeft) {
            moved.caret_offset =
                should_collapse ? edit_selection_start(selection) : edit_boundary_before(model, caret_offset);
        } else if (command == ViewCommand::MoveRight) {
            moved.caret_offset = should_collapse ? edit_selection_end(selection) : edit_boundary_behind(model, caret_offset);
        } else if (command == ViewCommand::MoveWordLeft) {
            moved.caret_offset = edit_word_start_before(model, caret_offset);
        } else if (command == ViewCommand::MoveWordRight) {
            moved.caret_offset = edit_word_end_behind(model, caret_offset);
        } else if (command == ViewCommand::MoveRowStart || command == ViewCommand::MoveRowEnd) {
            const EditRow *row = &model->rows[edit_caret_row(model, selection)];
            uint64_t content_start = row->start_offset;
            while (content_start < row->end_offset) {
                Cluster cluster = edit_cluster_at(model, content_start, row->end_offset);
                if (cluster_class(cluster) != CodePointClass::Whitespace) break;
                content_start += cluster.size;
            }
            if (command == ViewCommand::MoveRowEnd) {
                moved.caret_offset = row->end_offset;
            } else {
                moved.caret_offset = content_start == caret_offset ? row->start_offset : content_start;
            }
            moved.is_caret_at_row_end = moved.caret_offset == row->end_offset && !row->is_line_end &&
                                        (command == ViewCommand::MoveRowEnd || content_start != caret_offset);
        } else if (command == ViewCommand::MoveLineStart) {
            moved.caret_offset = edit_line_start(model, caret_offset);
        } else if (command == ViewCommand::MoveLineEnd) {
            moved.caret_offset = edit_line_content_end(model, edit_line_start(model, caret_offset));
        } else if (command == ViewCommand::MoveDocumentStart) {
            moved.caret_offset = 0;
        } else {
            moved.caret_offset = model->size;
        }
        moved.anchor_offset = should_extend_selection ? selection->anchor_offset : moved.caret_offset;
        *selection = moved;
    }
    edit_join_selections(model);
    if (!is_vertical) edit_drop_preferred_cells(model);
}

static inline void edit_add_caret(EditModel *model, bool is_down) {
    if (model->selection_count >= EDIT_MODEL_SELECTION_CAPACITY) return;
    EditSelection added;
    if (!edit_place_on_row(model, &model->selections[model->main_selection_index], is_down, 1, &added)) return;
    uint32_t index = model->main_selection_index + (is_down ? 1 : 0);
    memmove(&model->selections[index + 1], &model->selections[index],
            (model->selection_count - index) * sizeof(EditSelection));
    model->selections[index] = added;
    model->selection_count += 1;
    model->main_selection_index = index;
    edit_join_selections(model);
}

static inline void edit_select_lines(EditModel *model) {
    for (uint32_t index = 0; index < model->selection_count; index += 1) {
        EditSelection *selection = &model->selections[index];
        uint64_t start_offset = edit_selection_start(selection);
        uint64_t end_offset = edit_selection_end(selection);
        bool is_caret_at_end = selection->caret_offset >= selection->anchor_offset;
        // A selection that ends at the start of a line does not touch that line.
        if (end_offset == start_offset || end_offset > edit_line_start(model, end_offset)) {
            end_offset = edit_line_end(model, edit_line_start(model, end_offset));
        }
        start_offset = edit_line_start(model, start_offset);
        *selection = {};
        selection->anchor_offset = is_caret_at_end ? start_offset : end_offset;
        selection->caret_offset = is_caret_at_end ? end_offset : start_offset;
    }
    edit_join_selections(model);
}

static inline void edit_delete(EditModel *model, ViewCommand command) {
    EditSelection after[EDIT_MODEL_SELECTION_CAPACITY];
    uint64_t removed_size = 0;
    uint64_t previous_end_offset = 0;
    for (uint32_t index = 0; index < model->selection_count; index += 1) {
        const EditSelection *selection = &model->selections[index];
        uint64_t start_offset = edit_selection_start(selection);
        uint64_t end_offset = edit_selection_end(selection);
        uint64_t caret_offset = selection->caret_offset;
        if (start_offset == end_offset) {
            uint64_t line_start = edit_line_start(model, caret_offset);
            if (command == ViewCommand::DeleteLeft) start_offset = edit_boundary_before(model, caret_offset);
            if (command == ViewCommand::DeleteRight) end_offset = edit_boundary_behind(model, caret_offset);
            if (command == ViewCommand::DeleteWordLeft) start_offset = edit_word_start_before(model, caret_offset);
            if (command == ViewCommand::DeleteWordRight) end_offset = edit_word_end_behind(model, caret_offset);
            if (command == ViewCommand::DeleteToRowStart) {
                uint64_t row_start = model->rows[edit_caret_row(model, selection)].start_offset;
                start_offset = row_start < caret_offset ? row_start : edit_boundary_before(model, caret_offset);
            }
            if (command == ViewCommand::DeleteToLineEnd) {
                uint64_t content_end = edit_line_content_end(model, line_start);
                end_offset = caret_offset < content_end ? content_end : edit_line_end(model, line_start);
            }
        }
        // Two carets never remove the same bytes.
        start_offset = maximum(start_offset, previous_end_offset);
        end_offset = maximum(end_offset, start_offset);
        if (end_offset > start_offset) edit_add_change(model, start_offset, end_offset - start_offset, {});
        after[index] = {};
        after[index].caret_offset = start_offset - removed_size;
        after[index].anchor_offset = after[index].caret_offset;
        removed_size += end_offset - start_offset;
        previous_end_offset = end_offset;
    }
    EditRun run = command == ViewCommand::DeleteLeft
                      ? EditRun::DeletingLeft
                      : (command == ViewCommand::DeleteRight ? EditRun::DeletingRight : EditRun::None);
    // A delete that finds nothing to remove does not end a run of the same deletes.
    if (run == EditRun::None || run != model->run) model->run = EditRun::None;
    if (model->change_count > 0) edit_apply_changes(model, run, after, model->selection_count, false);
    edit_drop_preferred_cells(model);
}

static inline bool edit_is_indentation_byte(uint8_t byte) {
    return byte == ' ' || byte == '\t';
}

static inline String edit_indentation_unit(const EditModel *model) {
    static const uint8_t SPACES[VIEW_INDENT_WIDTH_LIMIT + 1] =
        "                                                                ";
    if (!model->should_indent_with_spaces) return string_literal("\t");
    return {SPACES, clamp<uint32_t>(model->indent_width, 1, VIEW_INDENT_WIDTH_LIMIT)};
}

static inline String edit_concatenate(EditModel *model, String a, String b, String c) {
    uint8_t *bytes = arena_allocate(&model->scratch, a.size + b.size + c.size + 1, 1);
    ASSERT(bytes != nullptr);
    if (a.size > 0) memcpy(bytes, a.data, a.size);
    if (b.size > 0) memcpy(bytes + a.size, b.data, b.size);
    if (c.size > 0) memcpy(bytes + a.size + b.size, c.data, c.size);
    return {bytes, a.size + b.size + c.size};
}

// A line terminator, the indentation in front of the selection in its line, and one level more
// behind an indent-increasing character. Directly between a bracket that indents and its closing
// bracket, a line terminator and the indentation once more, behind the caret: the closing bracket
// stands on a line of its own, as far in as the line of the opening one.
static inline void edit_insert_line_terminator(EditModel *model) {
    uint64_t used_size = model->scratch.used_size;
    String *inserted = arena_allocate_array<String>(&model->scratch, model->selection_count);
    EditAround around[EDIT_MODEL_SELECTION_CAPACITY] = {};
    for (uint32_t index = 0; index < model->selection_count; index += 1) {
        uint64_t start_offset = edit_selection_start(&model->selections[index]);
        uint64_t line_start = edit_line_start(model, start_offset);
        uint64_t looked_size = minimum<uint64_t>(start_offset - line_start, VIEW_INDENTATION_SIZE_LIMIT);
        uint64_t indentation_size = 0;
        while (indentation_size < looked_size && edit_is_indentation_byte(model->text[line_start + indentation_size])) {
            indentation_size += 1;
        }
        uint64_t before = start_offset;
        while (before > start_offset - looked_size && edit_is_indentation_byte(model->text[before - 1])) before -= 1;
        bool is_deeper = false;
        if (before > start_offset - looked_size && model->text[before - 1] < 0x80) {
            String characters = model->indent_increasing_characters;
            for (uint64_t at = 0; at < characters.size; at += 1) is_deeper |= characters.data[at] == model->text[before - 1];
        }
        // The indentation is copied before the text changes: the bytes stay where they are until then.
        String indentation = {model->text + line_start, indentation_size};
        inserted[index] = edit_concatenate(model, model->line_terminator, indentation,
                                           is_deeper ? edit_indentation_unit(model) : String{});
        uint64_t end_offset = edit_selection_end(&model->selections[index]);
        uint8_t closing = start_offset > line_start ? edit_closing_bracket(model, model->text[start_offset - 1]) : 0;
        if (closing != 0 && end_offset < model->size && model->text[end_offset] == closing) {
            inserted[index] = edit_concatenate(model, inserted[index], model->line_terminator, indentation);
            around[index].size_behind_caret = model->line_terminator.size + indentation_size;
            model->opened_bracket_pair_count += 1;
        }
    }
    model->run = EditRun::None;
    edit_replace_selections(model, {}, inserted, around, EditRun::None);
    arena_rewind(&model->scratch, used_size);
}

// Where `offset`, an end of a selection, is after model->changes.
static inline uint64_t edit_offset_after_changes(const EditModel *model, uint64_t offset, bool is_selection_empty) {
    uint64_t inserted_size = 0;
    uint64_t removed_size = 0;
    for (uint32_t index = 0; index < model->change_count; index += 1) {
        const EditChange *change = &model->changes[index];
        uint64_t removed_end = change->offset + change->removed_size;
        bool is_in_front =
            removed_end < offset || (removed_end == offset && (change->removed_size > 0 || is_selection_empty));
        if (!is_in_front) {
            if (change->offset < offset) offset = change->offset;
            break;
        }
        inserted_size += change->inserted.size;
        removed_size += change->removed_size;
    }
    return offset + inserted_size - removed_size;
}

// The lines the selections touch, as line starts in ascending order without repeats.
static inline uint32_t edit_touched_lines(const EditModel *model, uint64_t *line_starts, uint32_t capacity) {
    uint32_t count = 0;
    for (uint32_t index = 0; index < model->selection_count; index += 1) {
        const EditSelection *selection = &model->selections[index];
        uint64_t start_offset = edit_selection_start(selection);
        uint64_t end_offset = edit_selection_end(selection);
        uint64_t line_start = edit_line_start(model, start_offset);
        while (true) {
            if (count == 0 || line_starts[count - 1] < line_start) {
                ASSERT(count < capacity);
                line_starts[count] = line_start;
                count += 1;
            }
            uint64_t line_end = edit_line_end(model, line_start);
            // A line that the selection only reaches the start of is not touched.
            if (line_end >= end_offset || !edit_line_has_terminator(model, line_start)) break;
            line_start = line_end;
        }
    }
    return count;
}

static inline void edit_change_line_starts(EditModel *model, ViewCommand command) {
    uint64_t used_size = model->scratch.used_size;
    String unit = edit_indentation_unit(model);
    model->run = EditRun::None;
    if (command == ViewCommand::Indent && !edit_has_selected_text(model)) {
        // A tab character at each caret, or spaces up to the next level, counted in the cells of
        // the line without soft wrap.
        uint32_t wrap_cell_count = model->wrap_cell_count;
        model->wrap_cell_count = 0;
        String *inserted = arena_allocate_array<String>(&model->scratch, model->selection_count);
        for (uint32_t index = 0; index < model->selection_count; index += 1) {
            uint64_t caret_offset = model->selections[index].caret_offset;
            uint64_t line_start = edit_line_start(model, caret_offset);
            EditRow line = {line_start, edit_line_content_end(model, line_start), true};
            uint32_t cell = edit_cell_at_offset(model, &line, caret_offset);
            inserted[index] = unit;
            if (model->should_indent_with_spaces) inserted[index].size = unit.size - cell % unit.size;
        }
        model->wrap_cell_count = wrap_cell_count;
        edit_replace_selections(model, {}, inserted, nullptr, EditRun::None);
        arena_rewind(&model->scratch, used_size);
        return;
    }
    String prefix = model->line_comment_prefix;
    bool is_comment = command == ViewCommand::ToggleLineComment;
    if (is_comment && prefix.size == 0) return;
    uint64_t *line_starts = arena_allocate_array<uint64_t>(&model->scratch, EDIT_MODEL_EDIT_CAPACITY);
    uint32_t line_count = edit_touched_lines(model, line_starts, EDIT_MODEL_EDIT_CAPACITY);
    String comment_start = edit_concatenate(model, prefix, string_literal(" "), {});
    bool has_text = false;
    bool is_all_commented = true;
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        for (uint32_t index = 0; index < line_count; index += 1) {
            uint64_t line_start = line_starts[index];
            uint64_t content_end = edit_line_content_end(model, line_start);
            uint64_t text_start = line_start;
            while (text_start < content_end && text_start - line_start < VIEW_INDENTATION_SIZE_LIMIT &&
                   edit_is_indentation_byte(model->text[text_start])) {
                text_start += 1;
            }
            bool is_blank = text_start == content_end;
            bool is_commented = content_end - text_start >= prefix.size && prefix.size > 0 &&
                                memcmp(model->text + text_start, prefix.data, prefix.size) == 0;
            if (pass == 0) {
                has_text |= !is_blank;
                is_all_commented &= is_blank || is_commented;
            } else if (command == ViewCommand::Indent) {
                if (content_end > line_start) edit_add_change(model, line_start, 0, unit);
            } else if (command == ViewCommand::Outdent) {
                uint64_t removed_size = 0;
                if (content_end > line_start && model->text[line_start] == '\t') {
                    removed_size = 1;
                } else {
                    uint32_t indent_width = clamp<uint32_t>(model->indent_width, 1, VIEW_INDENT_WIDTH_LIMIT);
                    while (line_start + removed_size < content_end && removed_size < indent_width &&
                           model->text[line_start + removed_size] == ' ') {
                        removed_size += 1;
                    }
                }
                if (removed_size > 0) edit_add_change(model, line_start, removed_size, {});
            } else if (is_blank && has_text) {
                continue;
            } else if (has_text && is_all_commented) {
                uint64_t prefix_end = text_start + prefix.size;
                bool has_space = prefix_end < content_end && model->text[prefix_end] == ' ';
                edit_add_change(model, text_start, prefix.size + (has_space ? 1 : 0), {});
            } else {
                edit_add_change(model, text_start, 0, comment_start);
            }
        }
    }
    if (model->change_count > 0) {
        EditSelection after[EDIT_MODEL_SELECTION_CAPACITY];
        for (uint32_t index = 0; index < model->selection_count; index += 1) {
            const EditSelection *selection = &model->selections[index];
            bool is_empty = selection->anchor_offset == selection->caret_offset;
            after[index] = {};
            after[index].anchor_offset = edit_offset_after_changes(model, selection->anchor_offset, is_empty);
            after[index].caret_offset = edit_offset_after_changes(model, selection->caret_offset, is_empty);
        }
        edit_apply_changes(model, EditRun::None, after, model->selection_count, false);
    }
    edit_drop_preferred_cells(model);
    arena_rewind(&model->scratch, used_size);
}

struct EditLine {
    uint64_t start_offset;
    uint64_t content_end_offset;
    uint64_t end_offset;
    uint32_t block;         // the block of touched lines it belongs to, from 1; 0 for none
    uint64_t new_offset;    // where it starts afterwards; for a duplicated line, where its copy starts
};

// MoveLinesUp, MoveLinesDown and DuplicateLines, on the lines of the text as a list: a block is a
// run of touched lines; the selections stay with their text, or go to its copy.
static inline void edit_move_lines(EditModel *model, ViewCommand command) {
    uint64_t used_size = model->scratch.used_size;
    model->run = EditRun::None;
    EditLine *lines = arena_allocate_array<EditLine>(&model->scratch, model->size + 2);
    uint32_t *order = arena_allocate_array<uint32_t>(&model->scratch, 2 * (model->size + 2));
    uint64_t *touched = arena_allocate_array<uint64_t>(&model->scratch, model->size + 2);
    uint8_t *text = arena_allocate(&model->scratch, EDIT_MODEL_TEXT_CAPACITY, 1);
    ASSERT(lines != nullptr && order != nullptr && touched != nullptr && text != nullptr);
    uint32_t line_count = 0;
    for (uint64_t line_start = 0;;) {
        lines[line_count] = {line_start, edit_line_content_end(model, line_start), edit_line_end(model, line_start), 0, 0};
        line_count += 1;
        if (!edit_line_has_terminator(model, line_start)) break;
        line_start = edit_line_end(model, line_start);
    }
    uint32_t touched_count = edit_touched_lines(model, touched, (uint32_t)model->size + 2);
    uint32_t block_count = 0;
    uint32_t touched_index = 0;
    for (uint32_t index = 0; index < line_count; index += 1) {
        if (touched_index == touched_count || touched[touched_index] != lines[index].start_offset) continue;
        touched_index += 1;
        if (index == 0 || lines[index - 1].block == 0) block_count += 1;
        lines[index].block = block_count;
    }
    // The new order of the lines; a line that is listed twice is duplicated. A block that moves up
    // lets the line above it follow it, one that moves down lets the line below it go first.
    uint32_t order_count = 0;
    for (uint32_t index = 0; index < line_count;) {
        if (lines[index].block == 0) {
            bool is_above_block = index + 1 < line_count && lines[index + 1].block != 0;
            bool is_below_block = index > 0 && lines[index - 1].block != 0;
            bool is_moved = (command == ViewCommand::MoveLinesUp && is_above_block) ||
                            (command == ViewCommand::MoveLinesDown && is_below_block);
            if (!is_moved) {
                order[order_count] = index;
                order_count += 1;
            }
            index += 1;
            continue;
        }
        uint32_t block_end = index;
        while (block_end < line_count && lines[block_end].block == lines[index].block) block_end += 1;
        if (command == ViewCommand::MoveLinesDown && block_end < line_count) {
            order[order_count] = block_end;
            order_count += 1;
        }
        for (uint32_t pass = 0; pass < (command == ViewCommand::DuplicateLines ? 2u : 1u); pass += 1) {
            for (uint32_t line = index; line < block_end; line += 1) {
                order[order_count] = line;
                order_count += 1;
            }
        }
        if (command == ViewCommand::MoveLinesUp && index > 0) {
            order[order_count] = index - 1;
            order_count += 1;
        }
        index = block_end;
    }
    bool is_changed = order_count != line_count;
    for (uint32_t index = 0; index < order_count && !is_changed; index += 1) is_changed = order[index] != index;
    if (!is_changed) {
        arena_rewind(&model->scratch, used_size);
        edit_drop_preferred_cells(model);
        return;
    }
    // Every line keeps its line terminator. Only the last line of the text can be without one:
    // when it is not last any more, it takes the terminator of the line that is, which then has
    // none; a copy of it is separated from it by the line terminator of the document.
    bool had_last_terminator = lines[line_count - 1].end_offset > lines[line_count - 1].content_end_offset;
    const EditLine *new_last = &lines[order[order_count - 1]];
    uint64_t size = 0;
    uint64_t *block_new_end = arena_allocate_array<uint64_t>(&model->scratch, block_count + 2);
    for (uint32_t index = 0; index < order_count; index += 1) {
        EditLine *line = &lines[order[index]];
        bool is_last = index + 1 == order_count;
        line->new_offset = size;
        memcpy(text + size, model->text + line->start_offset, line->content_end_offset - line->start_offset);
        size += line->content_end_offset - line->start_offset;
        String terminator = {model->text + line->content_end_offset, line->end_offset - line->content_end_offset};
        if (is_last && !had_last_terminator) {
            terminator = {};
        } else if (terminator.size == 0 && line != new_last) {
            terminator = {model->text + new_last->content_end_offset, new_last->end_offset - new_last->content_end_offset};
        } else if (terminator.size == 0) {
            terminator = model->line_terminator;
        }
        if (terminator.size > 0) memcpy(text + size, terminator.data, terminator.size);
        size += terminator.size;
        if (line->block != 0) block_new_end[line->block] = size;
    }
    // One change that replaces everything keeps the model simple.
    EditSelection after[EDIT_MODEL_SELECTION_CAPACITY];
    for (uint32_t index = 0; index < model->selection_count; index += 1) {
        const EditSelection *selection = &model->selections[index];
        uint64_t start_offset = edit_selection_start(selection);
        uint32_t first_line = 0;
        while (lines[first_line].end_offset <= start_offset && first_line + 1 < line_count) first_line += 1;
        uint32_t block = lines[first_line].block;
        uint32_t block_last_line = first_line;
        while (block_last_line + 1 < line_count && lines[block_last_line + 1].block == block) block_last_line += 1;
        uint64_t offsets[2] = {selection->anchor_offset, selection->caret_offset};
        for (uint32_t end = 0; end < 2; end += 1) {
            if (offsets[end] > lines[block_last_line].content_end_offset) {
                offsets[end] = block_new_end[block];
                continue;
            }
            uint32_t line = first_line;
            while (lines[line].content_end_offset < offsets[end]) line += 1;
            offsets[end] = lines[line].new_offset + (offsets[end] - lines[line].start_offset);
        }
        after[index] = {};
        after[index].anchor_offset = offsets[0];
        after[index].caret_offset = offsets[1];
    }
    edit_add_change(model, 0, model->size, {text, size});
    edit_apply_changes(model, EditRun::None, after, model->selection_count, false);
    edit_drop_preferred_cells(model);
    arena_rewind(&model->scratch, used_size);
}

// What a pointer at `cell` of `row` points at: where a caret goes, and the start of the cluster
// under the pointer, which is the last cluster of the row behind the row's end.
struct EditPointerPlace {
    uint64_t caret_offset;
    uint64_t cluster_start_offset;
    bool is_at_row_end;
};

static inline EditPointerPlace edit_pointer_place(const EditModel *model, const EditRow *row, double cell) {
    EditPointerPlace place = {};
    place.caret_offset = edit_offset_at_cell(model, row, cell);
    place.is_at_row_end = place.caret_offset == row->end_offset && !row->is_line_end;
    uint64_t offset = row->start_offset;
    uint32_t walked_cell = 0;
    while (offset < row->end_offset) {
        Cluster cluster = edit_cluster_at(model, offset, row->end_offset);
        walked_cell += edit_cluster_cell_count(model, cluster, walked_cell);
        if (cell < (double)walked_cell || offset + cluster.size >= row->end_offset) break;
        offset += cluster.size;
    }
    place.cluster_start_offset = offset;
    return place;
}

// Makes the selection that reaches from what the press selected to what the pointer selects now
// the main one. Selections it overlaps or touches go, and the main one unless `should_add`.
static inline void edit_set_pointer_selection(EditModel *model, const EditRow *row, double cell, bool should_add) {
    EditPointerPlace place = edit_pointer_place(model, row, cell);
    uint64_t start_offset = place.caret_offset;
    uint64_t end_offset = place.caret_offset;
    if (model->pointer_press_count == 2) edit_word_range(model, place.cluster_start_offset, &start_offset, &end_offset);
    if (model->pointer_press_count == 3) {
        start_offset = edit_line_start(model, row->start_offset);
        end_offset = edit_line_end(model, start_offset);
    }
    if (model->pointer_anchor_start_offset == UINT64_MAX) {
        model->pointer_anchor_start_offset = start_offset;
        model->pointer_anchor_end_offset = end_offset;
    }
    EditSelection selection = {};
    if (start_offset < model->pointer_anchor_start_offset) {
        selection.anchor_offset = maximum(model->pointer_anchor_end_offset, end_offset);
        selection.caret_offset = start_offset;
    } else {
        selection.anchor_offset = model->pointer_anchor_start_offset;
        selection.caret_offset = maximum(model->pointer_anchor_end_offset, end_offset);
    }
    selection.is_caret_at_row_end = place.is_at_row_end && selection.caret_offset == place.caret_offset;
    uint32_t kept_count = 0;
    uint32_t insert_index = 0;
    for (uint32_t index = 0; index < model->selection_count; index += 1) {
        const EditSelection *other = &model->selections[index];
        bool is_replaced = !should_add && index == model->main_selection_index;
        bool is_covered = edit_selection_start(other) <= edit_selection_end(&selection) &&
                          edit_selection_end(other) >= edit_selection_start(&selection);
        if (is_replaced || is_covered) continue;
        model->selections[kept_count] = *other;
        kept_count += 1;
        if (edit_selection_start(other) < edit_selection_start(&selection)) insert_index = kept_count;
    }
    ASSERT(kept_count < EDIT_MODEL_SELECTION_CAPACITY);
    memmove(&model->selections[insert_index + 1], &model->selections[insert_index],
            (kept_count - insert_index) * sizeof(EditSelection));
    model->selections[insert_index] = selection;
    model->selection_count = kept_count + 1;
    model->main_selection_index = insert_index;
    model->run = EditRun::None;
    edit_drop_preferred_cells(model);
}

// A press on `row`, which is a row of the line that is laid out, at the horizontal position `cell`.
static inline void edit_model_press_pointer(EditModel *model, const EditRow *row, double cell, uint8_t press_count,
                                            bool should_extend_selection, bool should_add_selection) {
    model->pointer_press_count = press_count;
    model->pointer_anchor_start_offset = UINT64_MAX;
    if (should_extend_selection) {
        model->pointer_anchor_start_offset = model->selections[model->main_selection_index].anchor_offset;
        model->pointer_anchor_end_offset = model->pointer_anchor_start_offset;
    } else if (!should_add_selection) {
        model->selection_count = 0;
    }
    edit_set_pointer_selection(model, row, cell, !should_extend_selection);
}

static inline void edit_model_move_pointer(EditModel *model, const EditRow *row, double cell) {
    if (model->pointer_press_count == 0) return;
    edit_set_pointer_selection(model, row, cell, false);
}

static inline void edit_model_execute(EditModel *model, ViewCommand command, bool should_extend_selection) {
    if (command == ViewCommand::Undo || command == ViewCommand::Redo) {
        edit_model_undo(model, command == ViewCommand::Redo);
        edit_drop_preferred_cells(model);
        return;
    }
    bool is_delete = command >= ViewCommand::DeleteLeft && command <= ViewCommand::DeleteToLineEnd;
    if (!is_delete) model->run = EditRun::None;
    if (command <= ViewCommand::MoveDocumentEnd) {
        edit_move_carets(model, command, should_extend_selection);
    } else if (command == ViewCommand::SelectAll) {
        model->selections[0] = {};
        model->selections[0].caret_offset = model->size;
        model->selection_count = 1;
        model->main_selection_index = 0;
    } else if (command == ViewCommand::SelectLines) {
        edit_select_lines(model);
        edit_drop_preferred_cells(model);
    } else if (command == ViewCommand::SelectWord) {
        for (uint32_t index = 0; index < model->selection_count; index += 1) {
            EditSelection *selection = &model->selections[index];
            if (selection->anchor_offset != selection->caret_offset) continue;
            uint64_t start_offset = 0;
            uint64_t end_offset = 0;
            edit_word_range(model, selection->caret_offset, &start_offset, &end_offset);
            if (start_offset == end_offset) continue;
            *selection = {};
            selection->anchor_offset = start_offset;
            selection->caret_offset = end_offset;
        }
        edit_join_selections(model);
        edit_drop_preferred_cells(model);
    } else if (command == ViewCommand::AddCaretAbove || command == ViewCommand::AddCaretBelow) {
        edit_add_caret(model, command == ViewCommand::AddCaretBelow);
    } else if (command == ViewCommand::KeepMainSelection) {
        EditSelection main_selection = model->selections[model->main_selection_index];
        if (model->selection_count == 1) main_selection.anchor_offset = main_selection.caret_offset;
        main_selection.has_preferred_cell = false;
        model->selections[0] = main_selection;
        model->selection_count = 1;
        model->main_selection_index = 0;
    } else if (is_delete) {
        edit_delete(model, command);
    } else if (command == ViewCommand::InsertLineTerminator) {
        edit_insert_line_terminator(model);
    } else if (command == ViewCommand::Indent || command == ViewCommand::Outdent ||
               command == ViewCommand::ToggleLineComment) {
        edit_change_line_starts(model, command);
    } else {
        edit_move_lines(model, command);
    }
    // Only moving up and down, and the carets that these commands add, keep the preferred cell;
    // every other command drops it, also when it finds nothing to do.
    bool keeps_preferred_cells = command == ViewCommand::MoveUp || command == ViewCommand::MoveDown ||
                                 command == ViewCommand::MovePageUp || command == ViewCommand::MovePageDown ||
                                 command == ViewCommand::AddCaretAbove || command == ViewCommand::AddCaretBelow;
    if (!keeps_preferred_cells) edit_drop_preferred_cells(model);
}

// Cut: with nothing selected the lines of the carets are what is copied and removed.
static inline void edit_model_cut(EditModel *model) {
    bool has_selected_text = edit_has_selected_text(model);
    edit_model_copy(model);
    if (!has_selected_text) edit_model_execute(model, ViewCommand::SelectLines, false);
    edit_model_execute(model, ViewCommand::DeleteLeft, false);
}
