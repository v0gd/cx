#pragma once

// A model of the view written from view.h alone: the text as a flat array of bytes, the selections
// as pairs of offsets, every command as the simplest code that does what the header says. Lines
// are found by scanning, cluster boundaries and rows come from the harness, and the line commands
// work on a list of lines and on places (line, column) instead of on offsets and edits.
//
// The texts it is used on have no line longer than a segment, so a word is a whole run of clusters.

#include "test_view_contract.h"

constexpr uint64_t MODEL_TEXT_LIMIT = 1 << 20;
constexpr uint64_t MODEL_SELECTION_LIMIT = 4096;
constexpr uint64_t MODEL_HISTORY_LIMIT = 512;
constexpr uint64_t MODEL_LINE_LIMIT = 1 << 16;

struct ModelState {
    Array<uint8_t> text;
    Array<Selection> selections;
    uint32_t main_index;
};

struct ModelHistoryEntry {
    ModelState before;
    ModelState after;
};

struct Model {
    ModelState state;
    // What a command made of the selections, in case it turns out to have done nothing.
    ModelState saved;
    bool has_joined;   // by the last normalization: then only the ranges are compared, not their direction
    ViewEditKind run_kind;
    ModelHistoryEntry history[MODEL_HISTORY_LIMIT];
    uint64_t history_count;
    uint64_t applied_count;
    Array<uint8_t> scratch;
};

inline void model_state_create(ModelState *state) {
    state->text = array_create<uint8_t>(MODEL_TEXT_LIMIT);
    state->selections = array_create<Selection>(MODEL_SELECTION_LIMIT);
    state->main_index = 0;
}

inline void model_state_copy(ModelState *to, const ModelState *from) {
    if (to->text.items == nullptr) model_state_create(to);
    to->text.count = from->text.count;
    memcpy(to->text.items, from->text.items, from->text.count);
    to->selections.count = from->selections.count;
    memcpy(to->selections.items, from->selections.items, from->selections.count * sizeof(Selection));
    to->main_index = from->main_index;
}

inline void model_open(Model *model, String text) {
    if (model->state.text.items == nullptr) {
        model_state_create(&model->state);
        model_state_create(&model->saved);
        model->scratch = array_create<uint8_t>(MODEL_TEXT_LIMIT);
    }
    model->state.text.count = text.size;
    memcpy(model->state.text.items, text.data, text.size);
    model->state.selections.count = 1;
    model->state.selections.items[0] = {};
    model->state.main_index = 0;
    model->run_kind = ViewEditKind::None;
    model->history_count = 0;
    model->applied_count = 0;
}

inline uint64_t model_size(const Model *model) {
    return model->state.text.count;
}

inline uint64_t selection_start(const Selection *selection) {
    return minimum(selection->anchor_offset, selection->caret_offset);
}

inline uint64_t selection_end(const Selection *selection) {
    return maximum(selection->anchor_offset, selection->caret_offset);
}

inline uint64_t model_line_start(const Model *model, uint64_t offset) {
    while (offset > 0 && model->state.text.items[offset - 1] != '\n') offset -= 1;
    return offset;
}

// The start of the next line, or the size of the text in the last line.
inline uint64_t model_line_end(const Model *model, uint64_t offset) {
    while (offset < model_size(model) && model->state.text.items[offset] != '\n') offset += 1;
    return minimum(offset + 1, model_size(model));
}

inline uint64_t model_content_end(const Model *model, uint64_t offset) {
    const uint8_t *text = model->state.text.items;
    while (offset < model_size(model) && text[offset] != '\n') offset += 1;
    if (offset < model_size(model) && offset > 0 && text[offset - 1] == '\r' && model_line_start(model, offset) < offset) {
        offset -= 1;
    }
    return offset;
}

inline void model_replace(Model *model, uint64_t offset, uint64_t removed_size, String inserted) {
    Array<uint8_t> *text = &model->state.text;
    uint64_t tail_size = text->count - offset - removed_size;
    ASSERT(text->count - removed_size + inserted.size <= text->capacity);
    memmove(text->items + offset + inserted.size, text->items + offset + removed_size, tail_size);
    if (inserted.size > 0) memcpy(text->items + offset, inserted.data, inserted.size);
    text->count = text->count - removed_size + inserted.size;
}

// The index of the first boundary at or behind `offset`.
inline uint64_t boundary_index(const Harness *harness, uint64_t offset) {
    uint64_t index = 0;
    while (index + 1 < harness->boundaries.count && harness->boundaries.items[index] < offset) index += 1;
    return index;
}

inline uint64_t boundary_before(const Harness *harness, uint64_t offset) {
    uint64_t index = boundary_index(harness, offset);
    return index > 0 ? harness->boundaries.items[index - 1] : 0;
}

inline uint64_t boundary_behind(const Harness *harness, uint64_t offset) {
    uint64_t index = boundary_index(harness, offset);
    if (harness->boundaries.items[index] > offset) return harness->boundaries.items[index];
    return index + 1 < harness->boundaries.count ? harness->boundaries.items[index + 1] : offset;
}

inline uint64_t boundary_at_or_before(const Harness *harness, uint64_t offset) {
    uint64_t index = boundary_index(harness, offset);
    if (harness->boundaries.items[index] <= offset) return harness->boundaries.items[index];
    return index > 0 ? harness->boundaries.items[index - 1] : 0;
}

inline uint64_t boundary_at_or_behind(const Harness *harness, uint64_t offset) {
    return harness->boundaries.items[boundary_index(harness, offset)];
}

// The class of the cluster that starts at the boundary `offset`, which lies in front of the end of
// its line's content.
inline CodePointClass model_class_at(const Model *model, uint64_t offset) {
    uint64_t content_end = model_content_end(model, offset);
    return cluster_class(cluster_next(model->state.text.items + offset, content_end - offset));
}

inline uint64_t model_word_start_before(const Model *model, const Harness *harness, uint64_t offset) {
    if (offset == 0) return 0;
    if (offset == model_line_start(model, offset)) offset = boundary_before(harness, offset);
    uint64_t line_start = model_line_start(model, offset);
    while (offset > line_start && model_class_at(model, boundary_before(harness, offset)) == CodePointClass::Whitespace) {
        offset = boundary_before(harness, offset);
    }
    if (offset == line_start) return offset;
    CodePointClass word_class = model_class_at(model, boundary_before(harness, offset));
    while (offset > line_start && model_class_at(model, boundary_before(harness, offset)) == word_class) {
        offset = boundary_before(harness, offset);
    }
    return offset;
}

inline uint64_t model_word_end_behind(const Model *model, const Harness *harness, uint64_t offset) {
    if (offset == model_size(model)) return offset;
    if (offset == model_content_end(model, offset)) offset = boundary_behind(harness, offset);
    uint64_t content_end = model_content_end(model, offset);
    while (offset < content_end && model_class_at(model, offset) == CodePointClass::Whitespace) {
        offset = boundary_behind(harness, offset);
    }
    if (offset == content_end) return offset;
    CodePointClass word_class = model_class_at(model, offset);
    while (offset < content_end && model_class_at(model, offset) == word_class) offset = boundary_behind(harness, offset);
    return offset;
}

// The word at a caret: the run of one class, not whitespace, that starts at the caret or contains
// it, otherwise the one that ends there, otherwise nothing.
inline void model_word_range(const Model *model, const Harness *harness, uint64_t offset, uint64_t *start_offset,
                             uint64_t *end_offset) {
    uint64_t line_start = model_line_start(model, offset);
    uint64_t content_end = model_content_end(model, offset);
    *start_offset = offset;
    *end_offset = offset;
    CodePointClass word_class = CodePointClass::Whitespace;
    if (offset < content_end) word_class = model_class_at(model, offset);
    if (word_class == CodePointClass::Whitespace && offset > line_start) {
        word_class = model_class_at(model, boundary_before(harness, offset));
    }
    if (word_class == CodePointClass::Whitespace) return;
    while (*start_offset > line_start && model_class_at(model, boundary_before(harness, *start_offset)) == word_class) {
        *start_offset = boundary_before(harness, *start_offset);
    }
    while (*end_offset < content_end && model_class_at(model, *end_offset) == word_class) {
        *end_offset = boundary_behind(harness, *end_offset);
    }
}

// Sorts the selections by their start, joins those that overlap or touch, and lets the main index follow.
inline void model_join(Model *model) {
    ModelState *state = &model->state;
    Selection main_selection = state->selections.items[state->main_index];
    for (uint64_t index = 1; index < state->selections.count; index += 1) {
        for (uint64_t back = index; back > 0; back -= 1) {
            Selection *a = &state->selections.items[back - 1];
            Selection *b = &state->selections.items[back];
            if (selection_start(a) <= selection_start(b)) break;
            Selection swapped = *a;
            *a = *b;
            *b = swapped;
        }
    }
    model->has_joined = false;
    uint64_t count = 0;
    for (uint64_t index = 0; index < state->selections.count; index += 1) {
        Selection selection = state->selections.items[index];
        if (count > 0 && selection_start(&selection) <= selection_end(&state->selections.items[count - 1])) {
            Selection *last = &state->selections.items[count - 1];
            uint64_t start_offset = selection_start(last);
            uint64_t end_offset = maximum(selection_end(last), selection_end(&selection));
            *last = {};
            last->anchor_offset = start_offset;
            last->caret_offset = end_offset;
            model->has_joined = true;
            continue;
        }
        state->selections.items[count] = selection;
        count += 1;
    }
    state->selections.count = count;
    for (uint64_t index = 0; index < count; index += 1) {
        const Selection *selection = &state->selections.items[index];
        if (selection_start(selection) <= selection_start(&main_selection) &&
            selection_end(selection) >= selection_end(&main_selection)) {
            state->main_index = (uint32_t)index;
        }
    }
}

// After an edit: every end on a cluster boundary, the start of a selection back and its end on,
// an empty selection on when `should_snap_carets_behind` and back otherwise; then joined.
inline void model_snap(Model *model, const Harness *harness, bool should_snap_carets_behind) {
    for (uint64_t index = 0; index < model->state.selections.count; index += 1) {
        Selection *selection = &model->state.selections.items[index];
        uint64_t start_offset = selection_start(selection);
        uint64_t end_offset = selection_end(selection);
        bool is_caret_at_end = selection->caret_offset >= selection->anchor_offset;
        if (start_offset == end_offset) {
            start_offset = should_snap_carets_behind ? boundary_at_or_behind(harness, start_offset)
                                                     : boundary_at_or_before(harness, start_offset);
            end_offset = start_offset;
        } else {
            start_offset = boundary_at_or_before(harness, start_offset);
            end_offset = boundary_at_or_behind(harness, end_offset);
        }
        *selection = {};
        selection->anchor_offset = is_caret_at_end ? start_offset : end_offset;
        selection->caret_offset = is_caret_at_end ? end_offset : start_offset;
    }
    model_join(model);
}

inline uint64_t model_caret_row(Harness *harness, const Selection *selection) {
    uint64_t row = harness_row_index(
        harness, layout_row_at_offset(&harness->layout, selection->caret_offset, selection->is_caret_at_row_end));
    ASSERT(row != INVALID_OFFSET);
    return row;
}

// The next or previous row that is not a ghost row; false when there is none.
inline bool model_move_document_row(const Harness *harness, uint64_t *row, bool is_down) {
    uint64_t index = *row;
    for (;;) {
        if (is_down ? index + 1 >= harness->rows.count : index == 0) return false;
        index = is_down ? index + 1 : index - 1;
        if (!harness->rows.items[index].position.is_ghost) break;
    }
    *row = index;
    return true;
}

inline uint32_t model_caret_cell(Harness *harness, const Selection *selection, const Row *row) {
    static uint8_t buffer[SEGMENT_SIZE_LIMIT];
    if (selection->has_preferred_cell) return selection->preferred_cell;
    String text = layout_row_text(&harness->layout, row, buffer);
    return layout_cell_at_offset(&harness->layout, text, (uint32_t)(selection->caret_offset - row->start_offset));
}

inline void model_place_caret_in_row(Harness *harness, Selection *selection, const Row *row, uint32_t cell) {
    static uint8_t buffer[SEGMENT_SIZE_LIMIT];
    String text = layout_row_text(&harness->layout, row, buffer);
    selection->caret_offset = row->start_offset + layout_offset_at_cell(&harness->layout, text, (float)cell);
    selection->is_caret_at_row_end = selection->caret_offset == row->end_offset && !row->is_line_end;
    selection->preferred_cell = cell;
    selection->has_preferred_cell = true;
}

inline bool model_states_differ(const ModelState *a, const ModelState *b) {
    if (a->selections.count != b->selections.count || a->main_index != b->main_index) return true;
    for (uint64_t index = 0; index < a->selections.count; index += 1) {
        const Selection *x = &a->selections.items[index];
        const Selection *y = &b->selections.items[index];
        if (x->anchor_offset != y->anchor_offset || x->caret_offset != y->caret_offset ||
            x->is_caret_at_row_end != y->is_caret_at_row_end) {
            return true;
        }
    }
    return false;
}

inline ViewResult model_move(Model *model, Harness *harness, ViewCommand command, bool should_extend_selection,
                             uint32_t page_row_count) {
    bool is_down = command == ViewCommand::MoveDown || command == ViewCommand::MovePageDown;
    bool is_page = command == ViewCommand::MovePageUp || command == ViewCommand::MovePageDown;
    bool is_vertical = is_page || command == ViewCommand::MoveUp || command == ViewCommand::MoveDown;
    uint32_t row_count = is_page ? clamp<uint32_t>(page_row_count, 1, VIEW_ROW_COUNT_LIMIT) : 1;
    model_state_copy(&model->saved, &model->state);
    static uint8_t buffer[SEGMENT_SIZE_LIMIT];
    for (uint64_t index = 0; index < model->state.selections.count; index += 1) {
        Selection *selection = &model->state.selections.items[index];
        Selection moved = *selection;
        moved.is_caret_at_row_end = false;
        uint64_t caret = selection->caret_offset;
        bool should_collapse = !should_extend_selection && selection->anchor_offset != caret;
        if (is_vertical) {
            uint64_t row = model_caret_row(harness, selection);
            uint32_t cell = model_caret_cell(harness, selection, &harness->rows.items[row]);
            bool has_reached_edge = false;
            for (uint32_t step = 0; step < row_count && !has_reached_edge; step += 1) {
                has_reached_edge = !model_move_document_row(harness, &row, is_down);
            }
            if (has_reached_edge) {
                moved.caret_offset = is_down ? model_size(model) : 0;
                moved.has_preferred_cell = false;
            } else {
                model_place_caret_in_row(harness, &moved, &harness->rows.items[row], cell);
            }
        } else if (command == ViewCommand::MoveLeft) {
            moved.caret_offset = should_collapse ? selection_start(selection) : boundary_before(harness, caret);
        } else if (command == ViewCommand::MoveRight) {
            moved.caret_offset = should_collapse ? selection_end(selection) : boundary_behind(harness, caret);
        } else if (command == ViewCommand::MoveWordLeft) {
            moved.caret_offset = model_word_start_before(model, harness, caret);
        } else if (command == ViewCommand::MoveWordRight) {
            moved.caret_offset = model_word_end_behind(model, harness, caret);
        } else if (command == ViewCommand::MoveRowStart || command == ViewCommand::MoveRowEnd) {
            const Row *row = &harness->rows.items[model_caret_row(harness, selection)];
            String text = layout_row_text(&harness->layout, row, buffer);
            uint64_t offset = 0;
            while (offset < text.size) {
                Cluster cluster = cluster_next(text.data + offset, text.size - offset);
                if (cluster_class(cluster) != CodePointClass::Whitespace) break;
                offset += cluster.size;
            }
            uint64_t target = row->start_offset + offset;
            if (command == ViewCommand::MoveRowEnd) target = row->end_offset;
            if (command == ViewCommand::MoveRowStart && target == caret) target = row->start_offset;
            moved.caret_offset = target;
            moved.is_caret_at_row_end = target == row->end_offset && !row->is_line_end;
        } else if (command == ViewCommand::MoveLineStart) {
            moved.caret_offset = model_line_start(model, caret);
        } else if (command == ViewCommand::MoveLineEnd) {
            moved.caret_offset = model_content_end(model, caret);
        } else if (command == ViewCommand::MoveDocumentStart) {
            moved.caret_offset = 0;
        } else if (command == ViewCommand::MoveDocumentEnd) {
            moved.caret_offset = model_size(model);
        }
        if (!should_extend_selection) moved.anchor_offset = moved.caret_offset;
        if (!is_vertical) moved.has_preferred_cell = false;
        *selection = moved;
    }
    model_join(model);
    return model_states_differ(&model->state, &model->saved) ? ViewResult::Ok : ViewResult::NothingToDo;
}

inline ViewResult model_change_selections(Model *model, Harness *harness, ViewCommand command) {
    ModelState *state = &model->state;
    model_state_copy(&model->saved, state);
    Selection main_selection = state->selections.items[state->main_index];
    if (command == ViewCommand::SelectAll) {
        state->selections.count = 1;
        state->selections.items[0] = {};
        state->selections.items[0].caret_offset = model_size(model);
        state->main_index = 0;
    } else if (command == ViewCommand::KeepMainSelection) {
        if (state->selections.count == 1) main_selection.anchor_offset = main_selection.caret_offset;
        state->selections.count = 1;
        state->selections.items[0] = main_selection;
        state->main_index = 0;
    } else if (command == ViewCommand::AddCaretAbove || command == ViewCommand::AddCaretBelow) {
        uint64_t row = model_caret_row(harness, &main_selection);
        uint32_t cell = model_caret_cell(harness, &main_selection, &harness->rows.items[row]);
        if (model_move_document_row(harness, &row, command == ViewCommand::AddCaretBelow)) {
            Selection added = {};
            model_place_caret_in_row(harness, &added, &harness->rows.items[row], cell);
            added.anchor_offset = added.caret_offset;
            state->selections.items[state->selections.count] = added;
            state->main_index = (uint32_t)state->selections.count;
            state->selections.count += 1;
        }
    }
    for (uint64_t index = 0; index < state->selections.count; index += 1) {
        Selection *selection = &state->selections.items[index];
        uint64_t start_offset = selection_start(selection);
        uint64_t end_offset = selection_end(selection);
        bool is_caret_at_end = selection->caret_offset >= selection->anchor_offset;
        if (command == ViewCommand::SelectLines) {
            // The lines it touches: not a later line that it only reaches the start of.
            if (end_offset == start_offset || end_offset > model_line_start(model, end_offset)) {
                end_offset = model_line_end(model, end_offset);
            }
            start_offset = model_line_start(model, start_offset);
        } else if (command == ViewCommand::SelectWord && start_offset == end_offset) {
            model_word_range(model, harness, start_offset, &start_offset, &end_offset);
            if (start_offset == end_offset) continue;
        } else {
            continue;
        }
        *selection = {};
        selection->anchor_offset = is_caret_at_end ? start_offset : end_offset;
        selection->caret_offset = is_caret_at_end ? end_offset : start_offset;
    }
    model_join(model);
    bool keeps_preferred_cells = command == ViewCommand::AddCaretAbove || command == ViewCommand::AddCaretBelow;
    ViewResult result = model_states_differ(state, &model->saved) ? ViewResult::Ok : ViewResult::NothingToDo;
    for (uint64_t index = 0; index < state->selections.count && !keeps_preferred_cells; index += 1) {
        state->selections.items[index].has_preferred_cell = false;
    }
    return result;
}

// Replaces every selection by its string of `inserted` and leaves a caret behind each. False when
// there is nothing to replace and nothing to insert.
inline bool model_replace_selections(Model *model, const String *inserted) {
    ModelState *state = &model->state;
    bool has_edit = false;
    for (uint64_t index = state->selections.count; index > 0; index -= 1) {
        const Selection *selection = &state->selections.items[index - 1];
        uint64_t size = selection_end(selection) - selection_start(selection);
        has_edit |= size > 0 || inserted[index - 1].size > 0;
    }
    if (!has_edit) return false;
    for (uint64_t index = state->selections.count; index > 0; index -= 1) {
        Selection *selection = &state->selections.items[index - 1];
        uint64_t start_offset = selection_start(selection);
        model_replace(model, start_offset, selection_end(selection) - start_offset, inserted[index - 1]);
        *selection = {};
        selection->caret_offset = start_offset;   // of the text before; moved below
    }
    uint64_t moved_by = 0;
    uint64_t removed_before = 0;
    for (uint64_t index = 0; index < state->selections.count; index += 1) {
        Selection *selection = &state->selections.items[index];
        const Selection *saved = &model->saved.selections.items[index];
        moved_by += inserted[index].size;
        selection->caret_offset = selection->caret_offset + moved_by - removed_before;
        selection->anchor_offset = selection->caret_offset;
        removed_before += selection_end(saved) - selection_start(saved);
    }
    return true;
}

// The closing bracket of `byte` when `byte` is an opening bracket that indents, or 0.
inline uint8_t model_closing_bracket(const ViewOptions *options, uint8_t byte) {
    if (string_find_byte(options->indent_increasing_characters, byte, 0) == INVALID_OFFSET) return 0;
    return byte == '{' ? '}' : (byte == '(' ? ')' : (byte == '[' ? ']' : 0));
}

// A closing bracket whose opening bracket indents takes one level of the indentation in front of
// it along when the line has nothing else in front of it: view_insert_text in view/view.h.
inline ViewResult model_insert_text(Model *model, const ViewOptions *options, String text) {
    static String inserted[MODEL_SELECTION_LIMIT];
    static ModelState original;
    ModelState *state = &model->state;
    for (uint64_t index = 0; index < state->selections.count; index += 1) {
        state->selections.items[index].has_preferred_cell = false;
    }
    model_state_copy(&original, state);
    const uint8_t *bytes = state->text.items;
    bool is_closing_bracket = text.size == 1 && (model_closing_bracket(options, '{') == text.data[0] ||
                                                 model_closing_bracket(options, '(') == text.data[0] ||
                                                 model_closing_bracket(options, '[') == text.data[0]);
    uint64_t previous_end = 0;
    for (uint64_t index = 0; index < state->selections.count; index += 1) {
        Selection *selection = &state->selections.items[index];
        uint64_t start_offset = selection_start(selection);
        uint64_t end_offset = selection_end(selection);
        uint64_t line_start = model_line_start(model, start_offset);
        uint64_t indentation_end = line_start;
        while (indentation_end < start_offset && (bytes[indentation_end] == ' ' || bytes[indentation_end] == '\t')) {
            indentation_end += 1;
        }
        uint64_t size_before = start_offset - line_start;
        if (is_closing_bracket && indentation_end == start_offset && size_before > 0 &&
            size_before <= VIEW_INDENTATION_SIZE_LIMIT) {
            uint64_t level_size = 1;
            if (bytes[start_offset - 1] == ' ') {
                uint64_t width = clamp<uint32_t>(options->indent_width, 1, VIEW_INDENT_WIDTH_LIMIT);
                while (level_size < width && level_size < size_before && bytes[start_offset - 1 - level_size] == ' ') {
                    level_size += 1;
                }
            }
            start_offset = maximum(start_offset - level_size, previous_end);
        }
        previous_end = end_offset;
        inserted[index] = text;
        *selection = {};
        selection->anchor_offset = start_offset;
        selection->caret_offset = end_offset;
    }
    model_state_copy(&model->saved, state);
    bool has_edit = model_replace_selections(model, inserted);
    if (!has_edit) model_state_copy(state, &original);
    return has_edit ? ViewResult::Ok : ViewResult::NothingToDo;
}

inline ViewResult model_delete(Model *model, Harness *harness, ViewCommand command) {
    ModelState *state = &model->state;
    static String nothing[MODEL_SELECTION_LIMIT];
    static ModelState original;
    model_state_copy(&original, state);
    uint64_t previous_end = 0;
    for (uint64_t index = 0; index < state->selections.count; index += 1) {
        Selection *selection = &state->selections.items[index];
        uint64_t start_offset = selection_start(selection);
        uint64_t end_offset = selection_end(selection);
        uint64_t caret = selection->caret_offset;
        if (start_offset == end_offset) {
            if (command == ViewCommand::DeleteLeft) start_offset = boundary_before(harness, caret);
            if (command == ViewCommand::DeleteRight) end_offset = boundary_behind(harness, caret);
            if (command == ViewCommand::DeleteWordLeft) start_offset = model_word_start_before(model, harness, caret);
            if (command == ViewCommand::DeleteWordRight) end_offset = model_word_end_behind(model, harness, caret);
            if (command == ViewCommand::DeleteToRowStart) {
                const Row *row = &harness->rows.items[model_caret_row(harness, selection)];
                start_offset = row->start_offset < caret ? row->start_offset : boundary_before(harness, caret);
            }
            if (command == ViewCommand::DeleteToLineEnd) {
                end_offset =
                    caret < model_content_end(model, caret) ? model_content_end(model, caret) : model_line_end(model, caret);
            }
        }
        // What an earlier caret removes already is not removed twice.
        start_offset = maximum(start_offset, previous_end);
        end_offset = maximum(end_offset, start_offset);
        previous_end = end_offset;
        *selection = {};
        selection->anchor_offset = start_offset;
        selection->caret_offset = end_offset;
    }
    model_state_copy(&model->saved, state);
    bool has_edit = model_replace_selections(model, nothing);
    if (!has_edit) model_state_copy(state, &original);
    return has_edit ? ViewResult::Ok : ViewResult::NothingToDo;
}

inline String model_options_terminator(const ViewOptions *options) {
    return string_equals(options->line_terminator, string_literal("\r\n")) ? string_literal("\r\n") : string_literal("\n");
}

// One level of indentation, appended to the model's scratch.
inline String model_indentation_unit(Model *model, const ViewOptions *options) {
    uint64_t start = model->scratch.count;
    if (!options->should_indent_with_spaces) {
        *array_append(&model->scratch) = '\t';
    } else {
        uint32_t width = clamp<uint32_t>(options->indent_width, 1, VIEW_INDENT_WIDTH_LIMIT);
        memset(array_append(&model->scratch, width), ' ', width);
    }
    return {model->scratch.items + start, model->scratch.count - start};
}

inline ViewResult model_insert_line_terminator(Model *model, const ViewOptions *options) {
    static String inserted[MODEL_SELECTION_LIMIT];
    static uint64_t size_behind_caret[MODEL_SELECTION_LIMIT];
    model_state_copy(&model->saved, &model->state);
    array_clear(&model->scratch);
    const uint8_t *text = model->state.text.items;
    String terminator = model_options_terminator(options);
    for (uint64_t index = 0; index < model->state.selections.count; index += 1) {
        uint64_t start_offset = selection_start(&model->state.selections.items[index]);
        uint64_t line_start = model_line_start(model, start_offset);
        uint64_t indentation_end = line_start;
        while (indentation_end < start_offset && (text[indentation_end] == ' ' || text[indentation_end] == '\t')) {
            indentation_end += 1;
        }
        uint64_t before = start_offset;
        while (before > line_start && (text[before - 1] == ' ' || text[before - 1] == '\t')) before -= 1;
        bool is_deeper = before > line_start &&
                         string_find_byte(options->indent_increasing_characters, text[before - 1], 0) != INVALID_OFFSET;
        uint64_t start = model->scratch.count;
        memcpy(array_append(&model->scratch, terminator.size), terminator.data, terminator.size);
        uint64_t indentation_size = indentation_end - line_start;
        if (indentation_size > 0)
            memcpy(array_append(&model->scratch, indentation_size), text + line_start, indentation_size);
        if (is_deeper) model_indentation_unit(model, options);
        // Directly between two brackets the closing one goes to a line of its own.
        uint64_t caret_line_end = model->scratch.count;
        uint64_t end_offset = selection_end(&model->state.selections.items[index]);
        uint8_t closing = start_offset > line_start ? model_closing_bracket(options, text[start_offset - 1]) : 0;
        if (closing != 0 && end_offset < model_size(model) && text[end_offset] == closing) {
            memcpy(array_append(&model->scratch, terminator.size), terminator.data, terminator.size);
            if (indentation_size > 0)
                memcpy(array_append(&model->scratch, indentation_size), text + line_start, indentation_size);
        }
        size_behind_caret[index] = model->scratch.count - caret_line_end;
        inserted[index] = {model->scratch.items + start, model->scratch.count - start};
    }
    model_replace_selections(model, inserted);
    for (uint64_t index = 0; index < model->state.selections.count; index += 1) {
        Selection *selection = &model->state.selections.items[index];
        selection->caret_offset -= size_behind_caret[index];
        selection->anchor_offset = selection->caret_offset;
    }
    return ViewResult::Ok;
}

// A tab character at every caret, or the spaces up to the next multiple of the indent width.
inline ViewResult model_indent_carets(Model *model, Harness *harness, const ViewOptions *options) {
    static String inserted[MODEL_SELECTION_LIMIT];
    static uint8_t spaces[VIEW_INDENT_WIDTH_LIMIT];
    memset(spaces, ' ', sizeof(spaces));
    model_state_copy(&model->saved, &model->state);
    Layout unwrapped = {};
    unwrapped.document = &harness->document;
    unwrapped.tab_width = harness->layout.tab_width;
    uint32_t width = clamp<uint32_t>(options->indent_width, 1, VIEW_INDENT_WIDTH_LIMIT);
    for (uint64_t index = 0; index < model->state.selections.count; index += 1) {
        uint64_t caret = model->state.selections.items[index].caret_offset;
        uint64_t line_start = model_line_start(model, caret);
        String line = {model->state.text.items + line_start, model_content_end(model, caret) - line_start};
        uint32_t cell = layout_cell_at_offset(&unwrapped, line, (uint32_t)(caret - line_start));
        inserted[index] = options->should_indent_with_spaces ? String{spaces, width - cell % width} : string_literal("\t");
    }
    model_replace_selections(model, inserted);
    return ViewResult::Ok;
}

struct ModelLineEdit {
    uint64_t column;
    uint64_t removed_size;
    String inserted;
    bool has_edit;
};

inline uint64_t model_line_of(const Model *model, uint64_t offset) {
    uint64_t line = 0;
    for (uint64_t index = 0; index < offset; index += 1) line += model->state.text.items[index] == '\n' ? 1 : 0;
    return line;
}

// The size of the text for the line behind the last one.
inline uint64_t model_start_of_line(const Model *model, uint64_t line) {
    uint64_t offset = 0;
    while (line > 0) {
        while (offset < model_size(model) && model->state.text.items[offset] != '\n') offset += 1;
        if (offset == model_size(model)) return offset;
        offset += 1;
        line -= 1;
    }
    return offset;
}

// Marks the lines the selections touch; returns the number of lines of the text.
inline uint64_t model_mark_touched_lines(const Model *model, bool *is_touched) {
    uint64_t line_count = model_line_of(model, model_size(model)) + 1;
    ASSERT(line_count <= MODEL_LINE_LIMIT);
    memset(is_touched, 0, line_count);
    for (uint64_t index = 0; index < model->state.selections.count; index += 1) {
        const Selection *selection = &model->state.selections.items[index];
        uint64_t first_line = model_line_of(model, selection_start(selection));
        uint64_t last_line = model_line_of(model, selection_end(selection));
        if (last_line > first_line && model_line_start(model, selection_end(selection)) == selection_end(selection)) {
            last_line -= 1;
        }
        for (uint64_t line = first_line; line <= last_line; line += 1) is_touched[line] = true;
    }
    return line_count;
}

// Indent with a selection that is not empty, Outdent and ToggleLineComment: one edit at the start
// of each touched line, and every selection end stays at its place in its line.
inline ViewResult model_change_line_starts(Model *model, const ViewOptions *options, ViewCommand command) {
    static bool is_touched[MODEL_LINE_LIMIT];
    static ModelLineEdit edits[MODEL_LINE_LIMIT];
    static uint8_t comment_start[VIEW_LINE_COMMENT_PREFIX_SIZE_LIMIT + 1];
    ModelState *state = &model->state;
    const uint8_t *text = state->text.items;
    String prefix = options->line_comment_prefix;
    bool is_comment = command == ViewCommand::ToggleLineComment;
    if (is_comment && (prefix.size == 0 || prefix.size > VIEW_LINE_COMMENT_PREFIX_SIZE_LIMIT))
        return ViewResult::NothingToDo;
    if (is_comment) {
        memcpy(comment_start, prefix.data, prefix.size);
        comment_start[prefix.size] = ' ';
    }
    array_clear(&model->scratch);
    String unit = model_indentation_unit(model, options);
    uint32_t width = clamp<uint32_t>(options->indent_width, 1, VIEW_INDENT_WIDTH_LIMIT);
    uint64_t line_count = model_mark_touched_lines(model, is_touched);

    bool has_text = false;
    bool is_all_commented = true;
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        for (uint64_t line = 0; line < line_count; line += 1) {
            edits[line] = {};
            if (!is_touched[line]) continue;
            uint64_t line_start = model_start_of_line(model, line);
            uint64_t content_end = model_content_end(model, line_start);
            uint64_t indentation_end = line_start;
            while (indentation_end < content_end && (text[indentation_end] == ' ' || text[indentation_end] == '\t')) {
                indentation_end += 1;
            }
            bool is_blank = indentation_end == content_end;
            String rest = {text + indentation_end, content_end - indentation_end};
            bool is_commented = is_comment && string_starts_with(rest, prefix);
            if (pass == 0) {
                has_text |= !is_blank;
                is_all_commented &= is_blank || is_commented;
            } else if (command == ViewCommand::Indent) {
                if (content_end > line_start) edits[line] = {0, 0, unit, true};
            } else if (command == ViewCommand::Outdent) {
                uint64_t removed_size = 0;
                if (content_end > line_start && text[line_start] == '\t') {
                    removed_size = 1;
                } else {
                    while (removed_size < width && line_start + removed_size < content_end &&
                           text[line_start + removed_size] == ' ') {
                        removed_size += 1;
                    }
                }
                if (removed_size > 0) edits[line] = {0, removed_size, {}, true};
            } else if (has_text && is_all_commented) {
                if (is_blank) continue;
                bool has_space = rest.size > prefix.size && rest.data[prefix.size] == ' ';
                edits[line] = {indentation_end - line_start, prefix.size + (has_space ? 1 : 0), {}, true};
            } else if (!is_blank || !has_text) {
                edits[line] = {indentation_end - line_start, 0, {comment_start, prefix.size + 1}, true};
            }
        }
    }
    bool has_edit = false;
    for (uint64_t line = 0; line < line_count; line += 1) has_edit |= edits[line].has_edit;
    if (!has_edit) return ViewResult::NothingToDo;

    // Every selection end as (line, column), the column moved by the edit of its line.
    static uint64_t lines[MODEL_SELECTION_LIMIT * 2];
    static uint64_t columns[MODEL_SELECTION_LIMIT * 2];
    for (uint64_t index = 0; index < state->selections.count * 2; index += 1) {
        const Selection *selection = &state->selections.items[index / 2];
        bool is_empty = selection->anchor_offset == selection->caret_offset;
        uint64_t offset = index % 2 == 0 ? selection->anchor_offset : selection->caret_offset;
        uint64_t line = model_line_of(model, offset);
        uint64_t column = offset - model_start_of_line(model, line);
        const ModelLineEdit *edit = &edits[line];
        if (edit->has_edit && edit->removed_size > 0) {
            if (column >= edit->column + edit->removed_size) {
                column -= edit->removed_size;
            } else if (column > edit->column) {
                column = edit->column;
            }
        } else if (edit->has_edit && (column > edit->column || (column == edit->column && is_empty))) {
            // A caret goes behind what is inserted at its place; the ends of a selection that is
            // not empty stay in front of it.
            column += edit->inserted.size;
        }
        lines[index] = line;
        columns[index] = column;
    }
    for (uint64_t line = line_count; line > 0; line -= 1) {
        const ModelLineEdit *edit = &edits[line - 1];
        if (edit->has_edit) {
            model_replace(model, model_start_of_line(model, line - 1) + edit->column, edit->removed_size, edit->inserted);
        }
    }
    for (uint64_t index = 0; index < state->selections.count * 2; index += 1) {
        Selection *selection = &state->selections.items[index / 2];
        uint64_t offset = model_start_of_line(model, lines[index]) + columns[index];
        if (index % 2 == 0) {
            *selection = {};
            selection->anchor_offset = offset;
        } else {
            selection->caret_offset = offset;
        }
    }
    return ViewResult::Ok;
}

// MoveLinesUp, MoveLinesDown and DuplicateLines on the list of lines: the lines are put into a new
// order, each with its line terminator, and every selection end keeps its column in its line.
inline ViewResult model_move_lines(Model *model, const ViewOptions *options, ViewCommand command) {
    static bool is_touched[MODEL_LINE_LIMIT];
    static uint64_t order[MODEL_LINE_LIMIT * 2];      // the line of the text that each new line shows
    static uint64_t terminators[MODEL_LINE_LIMIT * 2]; // and the line whose line terminator follows it
    static uint64_t new_lines[MODEL_LINE_LIMIT];      // where each line of the text is afterwards
    static uint64_t lines[MODEL_SELECTION_LIMIT * 2];
    static uint64_t columns[MODEL_SELECTION_LIMIT * 2];
    ModelState *state = &model->state;
    uint64_t line_count = model_mark_touched_lines(model, is_touched);
    uint64_t new_count = 0;
    bool has_edit = false;
    for (uint64_t line = 0; line < MODEL_LINE_LIMIT * 2; line += 1) terminators[line] = INVALID_LINE;
    for (uint64_t line = 0; line < line_count; line += 1) {
        order[new_count] = line;
        new_count += 1;
        bool is_block_end = is_touched[line] && (line + 1 == line_count || !is_touched[line + 1]);
        if (!is_block_end) continue;
        uint64_t first_line = line;
        while (first_line > 0 && is_touched[first_line - 1]) first_line -= 1;
        uint64_t block_size = line - first_line + 1;
        if (command == ViewCommand::DuplicateLines) {
            for (uint64_t copied = first_line; copied <= line; copied += 1) {
                order[new_count] = copied;
                new_count += 1;
            }
            has_edit = true;
        } else if (command == ViewCommand::MoveLinesUp && first_line > 0) {
            // The line above goes below the block. It was put down before the block's lines.
            for (uint64_t index = 0; index < block_size; index += 1)
                order[new_count - block_size - 1 + index] = first_line + index;
            order[new_count - 1] = first_line - 1;
            // A last line without a line terminator gets the one of the line that goes behind it.
            if (line + 1 == line_count) terminators[new_count - 2] = first_line - 1;
            has_edit = true;
        } else if (command == ViewCommand::MoveLinesDown && line + 1 < line_count) {
            // The line below goes above the block, and is not looked at again.
            for (uint64_t index = block_size; index > 0; index -= 1)
                order[new_count - block_size + index] = first_line + index - 1;
            order[new_count - block_size] = line + 1;
            terminators[new_count - block_size] = line + 2 == line_count ? line : line + 1;
            new_count += 1;
            line += 1;
            has_edit = true;
        }
    }
    if (!has_edit) return ViewResult::NothingToDo;
    for (uint64_t index = 0; index < new_count; index += 1) new_lines[order[index]] = index;

    for (uint64_t index = 0; index < state->selections.count * 2; index += 1) {
        const Selection *selection = &state->selections.items[index / 2];
        uint64_t offset = index % 2 == 0 ? selection->anchor_offset : selection->caret_offset;
        uint64_t line = model_line_of(model, offset);
        uint64_t column = offset - model_start_of_line(model, line);
        // The end of a selection that only reaches the start of a line stays behind its last line.
        bool is_behind_last_line =
            offset == selection_end(selection) && column == 0 && line > model_line_of(model, selection_start(selection));
        lines[index] = is_behind_last_line ? new_lines[line - 1] + 1 : new_lines[line];
        columns[index] = column;
    }

    array_clear(&model->scratch);
    String default_terminator = model_options_terminator(options);
    for (uint64_t index = 0; index < new_count; index += 1) {
        uint64_t line_start = model_start_of_line(model, order[index]);
        uint64_t content_end = model_content_end(model, line_start);
        if (content_end > line_start) {
            memcpy(array_append(&model->scratch, content_end - line_start), state->text.items + line_start,
                   content_end - line_start);
        }
        if (index + 1 == new_count) break;
        // Its own line terminator unless it was given another one; a line that has none only when
        // it is the first copy of the last line, which the default separates from the second.
        uint64_t terminator_line = terminators[index] != INVALID_LINE ? terminators[index] : order[index];
        uint64_t terminator_start = model_content_end(model, model_start_of_line(model, terminator_line));
        uint64_t terminator_end = model_line_end(model, terminator_start);
        String terminator = {state->text.items + terminator_start, terminator_end - terminator_start};
        if (terminator.size == 0) terminator = default_terminator;
        memcpy(array_append(&model->scratch, terminator.size), terminator.data, terminator.size);
    }
    state->text.count = model->scratch.count;
    memcpy(state->text.items, model->scratch.items, model->scratch.count);
    for (uint64_t index = 0; index < state->selections.count * 2; index += 1) {
        Selection *selection = &state->selections.items[index / 2];
        uint64_t offset = model_start_of_line(model, lines[index]) + columns[index];
        if (index % 2 == 0) {
            *selection = {};
            selection->anchor_offset = offset;
        } else {
            selection->caret_offset = offset;
        }
    }
    return ViewResult::Ok;
}

inline ViewResult model_paste(Model *model, const ViewOptions *options, String text) {
    static String inserted[MODEL_SELECTION_LIMIT];
    static String pasted_lines[MODEL_SELECTION_LIMIT];
    model_state_copy(&model->saved, &model->state);
    array_clear(&model->scratch);
    String terminator = model_options_terminator(options);
    uint64_t line_count = 0;
    uint64_t line_start = 0;
    for (uint64_t offset = 0; offset < text.size; offset += 1) {
        uint8_t byte = text.data[offset];
        if (byte != '\r' && byte != '\n') {
            *array_append(&model->scratch) = byte;
            continue;
        }
        if (byte == '\r' && offset + 1 < text.size && text.data[offset + 1] == '\n') offset += 1;
        if (line_count < MODEL_SELECTION_LIMIT) pasted_lines[line_count] = {nullptr, model->scratch.count - line_start};
        line_count += 1;
        memcpy(array_append(&model->scratch, terminator.size), terminator.data, terminator.size);
        line_start = model->scratch.count;
    }
    if (line_start < model->scratch.count) {
        if (line_count < MODEL_SELECTION_LIMIT) pasted_lines[line_count] = {nullptr, model->scratch.count - line_start};
        line_count += 1;
    }
    uint64_t selection_count = model->state.selections.count;
    bool is_line_per_selection = selection_count > 1 && line_count == selection_count;
    uint64_t offset = 0;
    for (uint64_t index = 0; index < selection_count; index += 1) {
        model->state.selections.items[index].has_preferred_cell = false;
        inserted[index] = {model->scratch.items, model->scratch.count};
        if (is_line_per_selection) {
            inserted[index] = {model->scratch.items + offset, pasted_lines[index].size};
            offset += pasted_lines[index].size + terminator.size;
        }
    }
    return model_replace_selections(model, inserted) ? ViewResult::Ok : ViewResult::NothingToDo;
}

// What view_copy_text gives, in the model's scratch.
inline String model_copy(Model *model, const ViewOptions *options) {
    const ModelState *state = &model->state;
    String terminator = model_options_terminator(options);
    array_clear(&model->scratch);
    bool has_only_carets = true;
    for (uint64_t index = 0; index < state->selections.count; index += 1) {
        has_only_carets &= state->selections.items[index].anchor_offset == state->selections.items[index].caret_offset;
    }
    uint64_t previous_line_start = INVALID_OFFSET;
    for (uint64_t index = 0; index < state->selections.count; index += 1) {
        uint64_t start_offset = selection_start(&state->selections.items[index]);
        uint64_t end_offset = selection_end(&state->selections.items[index]);
        if (!has_only_carets && start_offset == end_offset) continue;
        if (!has_only_carets && model->scratch.count > 0) {
            memcpy(array_append(&model->scratch, terminator.size), terminator.data, terminator.size);
        }
        if (has_only_carets) {
            start_offset = model_line_start(model, start_offset);
            if (start_offset == previous_line_start) continue;
            previous_line_start = start_offset;
            end_offset = model_line_end(model, start_offset);
        }
        if (end_offset > start_offset) {
            memcpy(array_append(&model->scratch, end_offset - start_offset), state->text.items + start_offset,
                   end_offset - start_offset);
        }
        if (has_only_carets && (end_offset == start_offset || state->text.items[end_offset - 1] != '\n')) {
            memcpy(array_append(&model->scratch, terminator.size), terminator.data, terminator.size);
        }
    }
    return {model->scratch.items, model->scratch.count};
}

// view_select_range, and view_add_selection when `should_add`.
inline void model_select(Model *model, const Harness *harness, uint64_t start_offset, uint64_t end_offset, bool should_add) {
    ModelState *state = &model->state;
    if (start_offset > end_offset) {
        uint64_t swapped = start_offset;
        start_offset = end_offset;
        end_offset = swapped;
    }
    Selection selection = {};
    selection.anchor_offset = boundary_at_or_before(harness, minimum(start_offset, model_size(model)));
    selection.caret_offset = boundary_at_or_behind(harness, minimum(end_offset, model_size(model)));
    if (!should_add) state->selections.count = 0;
    for (uint64_t index = 0; index < state->selections.count; index += 1) {
        state->selections.items[index].has_preferred_cell = false;
    }
    state->selections.items[state->selections.count] = selection;
    state->main_index = (uint32_t)state->selections.count;
    state->selections.count += 1;
    model_join(model);
    // The joined selection is the main one, with its caret at its end.
    if (model->has_joined) model->has_joined = false;
}

inline void model_history_record(Model *model, const ModelState *before, bool is_continued) {
    if (is_continued) {
        model_state_copy(&model->history[model->applied_count - 1].after, &model->state);
        return;
    }
    ASSERT(model->applied_count < MODEL_HISTORY_LIMIT);
    ModelHistoryEntry *entry = &model->history[model->applied_count];
    model_state_copy(&entry->before, before);
    model_state_copy(&entry->after, &model->state);
    model->applied_count += 1;
    model->history_count = model->applied_count;
}

inline ViewResult model_undo(Model *model, bool is_redo) {
    for (uint64_t index = 0; index < model->state.selections.count; index += 1) {
        model->state.selections.items[index].has_preferred_cell = false;
    }
    if (is_redo ? model->applied_count == model->history_count : model->applied_count == 0) return ViewResult::NothingToDo;
    if (is_redo) {
        model_state_copy(&model->state, &model->history[model->applied_count].after);
        model->applied_count += 1;
    } else {
        model->applied_count -= 1;
        model_state_copy(&model->state, &model->history[model->applied_count].before);
    }
    for (uint64_t index = 0; index < model->state.selections.count; index += 1) {
        model->state.selections.items[index].has_preferred_cell = false;
    }
    return ViewResult::Ok;
}
