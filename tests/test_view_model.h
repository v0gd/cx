#pragma once

#include <cstdio>
#include <cstdlib>
#include <time.h>

#include "base/memory.h"
#include "base/string.h"
#include "test.h"
#include "text/unicode.h"
#include "text/utf8.h"
#include "view/view.h"

// The oracle of the view tests: the text as a flat byte array and the selections as a list, with
// every command written in the most naive way: whole-text scans, and all places a caret may stand
// listed by iterating cluster_next over every segment of every line. Rows come from the layout
// functions, which have their own tests.

#ifdef NDEBUG
constexpr bool IS_OPTIMIZED_BUILD = true;
#else
constexpr bool IS_OPTIMIZED_BUILD = false;
#endif

constexpr uint64_t MODEL_TEXT_SIZE_LIMIT = 64ull << 20;
constexpr uint64_t MODEL_BOUNDARY_LIMIT = 8ull << 20;
constexpr uint64_t MODEL_SELECTION_LIMIT = 1ull << 16;
constexpr uint8_t MODEL_CLASS_LINE_END = 3;

struct ModelBoundary {
    uint64_t offset;
    uint64_t line;
    uint64_t segment_id;     // counts the segments of the whole text
    uint8_t cluster_class;   // CodePointClass of the cluster that starts here, or MODEL_CLASS_LINE_END
};

struct ModelLine {
    uint64_t start_offset;
    uint64_t content_end_offset;
    uint64_t end_offset;
    // Used while lines are moved: where the line is afterwards.
    uint64_t moved_index;
};

constexpr uint64_t MODEL_LINE_LIMIT = 1ull << 22;

// One undo group: the text and the selections before its first edit and after its last one.
struct ModelHistoryEntry {
    String text_before;
    String text_after;
    Selection *selections_before;
    Selection *selections_after;
    uint64_t selection_count_before;
    uint64_t selection_count_after;
    uint32_t main_selection_index_before;
    uint32_t main_selection_index_after;
    uint64_t edit_count;
};

constexpr uint64_t MODEL_HISTORY_SIZE_LIMIT = 3ull << 30;
constexpr uint64_t MODEL_HISTORY_ENTRY_LIMIT = 1ull << 20;

struct Model {
    Arena history_arena;
    Array<ModelHistoryEntry> history;
    uint64_t applied_history_count;
    ModelHistoryEntry pending;       // the state before the command that is running
    ViewEditKind last_edit_kind;
    uint64_t group_edit_count;
    // Of the model_apply_edits call of the command that is running.
    uint64_t applied_edit_count;
    Array<uint8_t> text;
    Array<Selection> selections;
    uint32_t main_selection_index;
    // Every place a caret may stand, ascending; rebuilt after the text changed.
    Array<ModelBoundary> boundaries;
    bool has_boundaries;
    // The texts a command inserts, while it runs.
    Array<uint8_t> inserted_bytes;
    // The lines of the text and which of them the selections touch, while a line command runs.
    Array<ModelLine> lines;
    Array<uint8_t> touched_lines;
};

// A failed randomized check prints its seed; CX_TEST_SEED=<seed> then runs that seed alone.
inline bool test_seed_is_selected(uint64_t seed) {
    const char *selected = getenv("CX_TEST_SEED");
    return selected == nullptr || strtoull(selected, nullptr, 10) == seed;
}

inline uint64_t random_below(uint64_t *random_state, uint64_t limit) {
    return random_next(random_state) % limit;
}

inline void model_create(Model *model) {
    *model = {};
    model->text = array_create<uint8_t>(MODEL_TEXT_SIZE_LIMIT);
    model->selections = array_create<Selection>(MODEL_SELECTION_LIMIT);
    model->boundaries = array_create<ModelBoundary>(MODEL_BOUNDARY_LIMIT);
    model->inserted_bytes = array_create<uint8_t>(MODEL_TEXT_SIZE_LIMIT);
    model->lines = array_create<ModelLine>(MODEL_LINE_LIMIT);
    model->touched_lines = array_create<uint8_t>(MODEL_LINE_LIMIT);
    model->history_arena = arena_create(MODEL_HISTORY_SIZE_LIMIT);
    model->history = array_create<ModelHistoryEntry>(MODEL_HISTORY_ENTRY_LIMIT);
    array_append(&model->selections);
}

inline void model_destroy(Model *model) {
    array_destroy(&model->inserted_bytes);
    array_destroy(&model->lines);
    array_destroy(&model->touched_lines);
    arena_destroy(&model->history_arena);
    array_destroy(&model->history);
    array_destroy(&model->text);
    array_destroy(&model->selections);
    array_destroy(&model->boundaries);
    *model = {};
}

inline String model_text(const Model *model) {
    return {model->text.items, model->text.count};
}

inline void text_append_string(Array<uint8_t> *text, String bytes) {
    uint8_t *target = array_append(text, bytes.size);
    ASSERT(target != nullptr);
    if (bytes.size > 0) memcpy(target, bytes.data, bytes.size);
}

inline void model_set_text(Model *model, String text) {
    array_clear(&model->text);
    uint8_t *bytes = array_append(&model->text, text.size);
    ASSERT(bytes != nullptr);
    if (text.size > 0) memcpy(bytes, text.data, text.size);
    model->has_boundaries = false;
}

// Replaces bytes [offset, offset + removed_size) with `inserted`.
inline void model_replace(Model *model, uint64_t offset, uint64_t removed_size, String inserted) {
    ASSERT(offset + removed_size <= model->text.count);
    array_remove(&model->text, offset, removed_size);
    uint8_t *bytes = array_insert(&model->text, offset, inserted.size);
    ASSERT(bytes != nullptr);
    if (inserted.size > 0) memcpy(bytes, inserted.data, inserted.size);
    model->has_boundaries = false;
}

inline uint64_t model_line_start_offset(const Model *model, uint64_t offset) {
    while (offset > 0 && model->text.items[offset - 1] != '\n') offset -= 1;
    return offset;
}

// The start of the next line, or the text size in the last line.
inline uint64_t model_line_end_offset(const Model *model, uint64_t offset) {
    while (offset < model->text.count && model->text.items[offset] != '\n') offset += 1;
    return offset < model->text.count ? offset + 1 : offset;
}

inline uint64_t model_line_content_end_offset(const Model *model, uint64_t offset) {
    uint64_t line_start_offset = model_line_start_offset(model, offset);
    uint64_t end_offset = model_line_end_offset(model, offset);
    if (end_offset > line_start_offset && model->text.items[end_offset - 1] == '\n') {
        end_offset -= 1;
        if (end_offset > line_start_offset && model->text.items[end_offset - 1] == '\r') end_offset -= 1;
    }
    return end_offset;
}

inline void model_build_boundaries(Model *model) {
    if (model->has_boundaries) return;
    array_clear(&model->boundaries);
    String text = model_text(model);
    uint64_t line = 0;
    uint64_t segment_id = 0;
    uint64_t line_start_offset = 0;
    for (;;) {
        uint64_t content_end_offset = model_line_content_end_offset(model, line_start_offset);
        String content = {text.data + line_start_offset, content_end_offset - line_start_offset};
        uint64_t segment_start_offset = 0;
        for (uint64_t segment = 0;; segment += 1) {
            uint64_t nominal_end_offset = (segment + 1) * SEGMENT_STRIDE;
            uint64_t segment_end_offset =
                nominal_end_offset < content.size ? utf8_step_start(content, nominal_end_offset) : content.size;
            uint64_t offset = segment_start_offset;
            while (offset < segment_end_offset) {
                Cluster cluster = cluster_next(content.data + offset, segment_end_offset - offset);
                ModelBoundary *boundary = array_append(&model->boundaries);
                ASSERT(boundary != nullptr);
                *boundary = {line_start_offset + offset, line, segment_id, (uint8_t)cluster_class(cluster)};
                offset += cluster.size;
            }
            if (segment_end_offset == content.size) break;
            segment_start_offset = segment_end_offset;
            segment_id += 1;
        }
        ModelBoundary *boundary = array_append(&model->boundaries);
        ASSERT(boundary != nullptr);
        *boundary = {content_end_offset, line, segment_id, MODEL_CLASS_LINE_END};
        segment_id += 1;
        uint64_t line_end_offset = model_line_end_offset(model, line_start_offset);
        if (line_end_offset == text.size &&
            (text.size == 0 || text.data[text.size - 1] != '\n' || line_end_offset == line_start_offset)) {
            break;
        }
        line_start_offset = line_end_offset;
        line += 1;
    }
    model->has_boundaries = true;
}

// The index of the last boundary at or before `offset`.
inline uint64_t model_boundary_index(Model *model, uint64_t offset) {
    model_build_boundaries(model);
    uint64_t low = 0;
    uint64_t high = model->boundaries.count;
    while (high - low > 1) {
        uint64_t middle = low + (high - low) / 2;
        if (model->boundaries.items[middle].offset <= offset) {
            low = middle;
        } else {
            high = middle;
        }
    }
    return low;
}

inline bool model_is_boundary(Model *model, uint64_t offset) {
    return model->boundaries.items[model_boundary_index(model, offset)].offset == offset;
}

inline uint64_t model_boundary_at_or_before(Model *model, uint64_t offset) {
    return model->boundaries.items[model_boundary_index(model, offset)].offset;
}

inline uint64_t model_boundary_at_or_behind(Model *model, uint64_t offset) {
    uint64_t index = model_boundary_index(model, offset);
    const ModelBoundary *boundaries = model->boundaries.items;
    if (boundaries[index].offset >= offset || index + 1 == model->boundaries.count) return boundaries[index].offset;
    return boundaries[index + 1].offset;
}

inline uint64_t model_word_end_behind(Model *model, uint64_t offset) {
    uint64_t index = model_boundary_index(model, offset);
    const ModelBoundary *boundaries = model->boundaries.items;
    if (boundaries[index].cluster_class == MODEL_CLASS_LINE_END) {
        if (index + 1 == model->boundaries.count) return offset;
        index += 1;
    }
    uint64_t line = boundaries[index].line;
    uint64_t last_segment_id = boundaries[index].segment_id + 1;
    while (boundaries[index].cluster_class == (uint8_t)CodePointClass::Whitespace && boundaries[index].line == line &&
           boundaries[index].segment_id <= last_segment_id) {
        index += 1;
    }
    uint8_t word_class = boundaries[index].cluster_class;
    while (boundaries[index].cluster_class == word_class && word_class != MODEL_CLASS_LINE_END &&
           boundaries[index].line == line && boundaries[index].segment_id <= last_segment_id) {
        index += 1;
    }
    return boundaries[index].offset;
}

inline uint64_t model_word_start_before(Model *model, uint64_t offset) {
    uint64_t index = model_boundary_index(model, offset);
    const ModelBoundary *boundaries = model->boundaries.items;
    if (index == 0) return offset;
    if (boundaries[index - 1].line != boundaries[index].line) index -= 1;
    if (index == 0 || boundaries[index - 1].line != boundaries[index].line) return boundaries[index].offset;
    uint64_t line = boundaries[index].line;
    uint64_t segment_id = boundaries[index - 1].segment_id;
    uint64_t first_segment_id = segment_id == 0 ? 0 : segment_id - 1;
    while (index > 0 && boundaries[index - 1].line == line && boundaries[index - 1].segment_id >= first_segment_id &&
           boundaries[index - 1].cluster_class == (uint8_t)CodePointClass::Whitespace) {
        index -= 1;
    }
    if (index > 0 && boundaries[index - 1].line == line && boundaries[index - 1].segment_id >= first_segment_id) {
        uint8_t word_class = boundaries[index - 1].cluster_class;
        while (index > 0 && boundaries[index - 1].line == line && boundaries[index - 1].segment_id >= first_segment_id &&
               boundaries[index - 1].cluster_class == word_class) {
            index -= 1;
        }
    }
    return boundaries[index].offset;
}

inline void model_word_range(Model *model, uint64_t offset, uint64_t *start_offset, uint64_t *end_offset) {
    uint64_t index = model_boundary_index(model, offset);
    const ModelBoundary *boundaries = model->boundaries.items;
    uint64_t line = boundaries[index].line;
    uint64_t segment_id = boundaries[index].segment_id;
    uint64_t first_segment_id = segment_id == 0 ? 0 : segment_id - 1;
    uint64_t first_index = index;
    uint64_t last_index = index;
    uint8_t word_class = boundaries[index].cluster_class;
    if (word_class != MODEL_CLASS_LINE_END && word_class != (uint8_t)CodePointClass::Whitespace) {
        while (boundaries[last_index].cluster_class == word_class && boundaries[last_index].line == line &&
               boundaries[last_index].segment_id <= segment_id + 1) {
            last_index += 1;
        }
    } else if (index > 0 && boundaries[index - 1].line == line) {
        word_class = boundaries[index - 1].cluster_class;
        if (word_class == (uint8_t)CodePointClass::Whitespace) word_class = MODEL_CLASS_LINE_END;
        if (boundaries[index - 1].segment_id != segment_id) first_segment_id = boundaries[index - 1].segment_id;
    }
    while (first_index > 0 && boundaries[first_index - 1].line == line &&
           boundaries[first_index - 1].segment_id >= first_segment_id &&
           boundaries[first_index - 1].cluster_class == word_class) {
        first_index -= 1;
    }
    *start_offset = boundaries[first_index].offset;
    *end_offset = boundaries[last_index].offset;
}

inline uint64_t model_selection_start(const Selection *selection) {
    return selection->anchor_offset < selection->caret_offset ? selection->anchor_offset : selection->caret_offset;
}

inline uint64_t model_selection_end(const Selection *selection) {
    return selection->anchor_offset > selection->caret_offset ? selection->anchor_offset : selection->caret_offset;
}

// Sorts by start, then joins neighbours that overlap or touch until none is left.
inline bool model_join_selection_list(Array<Selection> *list, uint32_t *main_selection_index);

inline bool model_join_selections(Model *model) {
    return model_join_selection_list(&model->selections, &model->main_selection_index);
}

inline bool model_join_selection_list(Array<Selection> *list, uint32_t *main_selection_index) {
    Selection *selections = list->items;
    for (uint64_t index = 1; index < list->count; index += 1) {
        for (uint64_t other = index; other > 0; other -= 1) {
            if (model_selection_start(&selections[other - 1]) <= model_selection_start(&selections[other])) break;
            Selection swapped = selections[other];
            selections[other] = selections[other - 1];
            selections[other - 1] = swapped;
            if (*main_selection_index == other) {
                *main_selection_index = (uint32_t)(other - 1);
            } else if (*main_selection_index == other - 1) {
                *main_selection_index = (uint32_t)other;
            }
        }
    }
    bool has_joined = false;
    for (uint64_t index = 0; index + 1 < list->count;) {
        Selection *first = &selections[index];
        Selection *second = &selections[index + 1];
        if (model_selection_start(second) > model_selection_end(first)) {
            index += 1;
            continue;
        }
        uint64_t start_offset = model_selection_start(first);
        uint64_t end_offset = model_selection_end(first) > model_selection_end(second) ? model_selection_end(first)
                                                                                       : model_selection_end(second);
        Selection source = *main_selection_index == index + 1 ? *second : *first;
        bool is_caret_at_end = source.caret_offset >= source.anchor_offset;
        Selection joined = {};
        joined.anchor_offset = is_caret_at_end ? start_offset : end_offset;
        joined.caret_offset = is_caret_at_end ? end_offset : start_offset;
        if (joined.caret_offset == source.caret_offset) {
            joined.preferred_cell = source.preferred_cell;
            joined.has_preferred_cell = source.has_preferred_cell;
            joined.is_caret_at_row_end = source.is_caret_at_row_end;
        }
        *first = joined;
        if (*main_selection_index > index) *main_selection_index -= 1;
        array_remove(list, index + 1);
        has_joined = true;
    }
    return has_joined;
}

inline void model_caret_row(const Layout *layout, const Selection *selection, RowIterator *iterator) {
    row_iterator_set(iterator, layout,
                     layout_row_at_offset(layout, selection->caret_offset, selection->is_caret_at_row_end));
}

inline bool model_is_movement(ViewCommand command) {
    return command <= ViewCommand::MoveDocumentEnd;
}

inline bool model_is_vertical_movement(ViewCommand command) {
    return command == ViewCommand::MoveUp || command == ViewCommand::MoveDown || command == ViewCommand::MovePageUp ||
           command == ViewCommand::MovePageDown;
}

// Moves one caret by a movement command that is not vertical.
inline void model_move_caret(Model *model, const Layout *layout, Selection *selection, ViewCommand command,
                             bool should_extend_selection) {
    uint64_t caret_offset = selection->caret_offset;
    uint64_t index = model_boundary_index(model, caret_offset);
    const ModelBoundary *boundaries = model->boundaries.items;
    bool is_selection_empty = selection->anchor_offset == selection->caret_offset;
    uint64_t target_offset = caret_offset;
    bool is_at_row_end = false;
    RowIterator iterator;
    switch (command) {
    case ViewCommand::MoveLeft:
        if (!should_extend_selection && !is_selection_empty) {
            target_offset = model_selection_start(selection);
        } else if (index > 0) {
            target_offset = boundaries[index - 1].offset;
        }
        break;
    case ViewCommand::MoveRight:
        if (!should_extend_selection && !is_selection_empty) {
            target_offset = model_selection_end(selection);
        } else if (index + 1 < model->boundaries.count) {
            target_offset = boundaries[index + 1].offset;
        }
        break;
    case ViewCommand::MoveWordLeft: target_offset = model_word_start_before(model, caret_offset); break;
    case ViewCommand::MoveWordRight: target_offset = model_word_end_behind(model, caret_offset); break;
    case ViewCommand::MoveRowStart: {
        model_caret_row(layout, selection, &iterator);
        uint64_t content_start_offset = iterator.row.start_offset;
        while (content_start_offset < iterator.row.end_offset) {
            const ModelBoundary *boundary = &boundaries[model_boundary_index(model, content_start_offset)];
            if (boundary->cluster_class != (uint8_t)CodePointClass::Whitespace) break;
            content_start_offset = boundary[1].offset;
        }
        if (content_start_offset == caret_offset) {
            target_offset = iterator.row.start_offset;
        } else {
            target_offset = content_start_offset;
            is_at_row_end = content_start_offset == iterator.row.end_offset && !iterator.row.is_line_end;
        }
        break;
    }
    case ViewCommand::MoveRowEnd:
        model_caret_row(layout, selection, &iterator);
        target_offset = iterator.row.end_offset;
        is_at_row_end = !iterator.row.is_line_end;
        break;
    case ViewCommand::MoveLineStart: target_offset = model_line_start_offset(model, caret_offset); break;
    case ViewCommand::MoveLineEnd: target_offset = model_line_content_end_offset(model, caret_offset); break;
    case ViewCommand::MoveDocumentStart: target_offset = 0; break;
    case ViewCommand::MoveDocumentEnd: target_offset = model->text.count; break;
    default: ASSERT(false);
    }
    uint64_t anchor_offset = should_extend_selection ? selection->anchor_offset : target_offset;
    *selection = {};
    selection->anchor_offset = anchor_offset;
    selection->caret_offset = target_offset;
    selection->is_caret_at_row_end = is_at_row_end;
}

// Moves one caret up or down by `row_count` rows of the document, one row at a time.
inline void model_move_caret_vertically(Model *model, const Layout *layout, Selection *selection, bool is_down,
                                        uint64_t row_count, bool should_extend_selection) {
    static RowIterator iterator;
    static uint8_t buffer[SEGMENT_SIZE_LIMIT];
    model_caret_row(layout, selection, &iterator);
    String text = layout_row_text(layout, &iterator.row, buffer);
    uint32_t cell =
        selection->has_preferred_cell
            ? selection->preferred_cell
            : layout_cell_at_offset(layout, text, (uint32_t)(selection->caret_offset - iterator.row.start_offset));
    bool has_reached_edge = false;
    for (uint64_t index = 0; index < row_count && !has_reached_edge; index += 1) {
        RowPosition position = iterator.row.position;
        do {
            bool has_moved = is_down ? row_iterator_next(&iterator) : row_iterator_previous(&iterator);
            if (!has_moved) {
                has_reached_edge = true;
                row_iterator_set(&iterator, layout, position);
                break;
            }
        } while (iterator.row.position.is_ghost);
    }
    uint64_t target_offset = is_down ? model->text.count : 0;
    bool is_at_row_end = false;
    if (!has_reached_edge) {
        text = layout_row_text(layout, &iterator.row, buffer);
        target_offset = iterator.row.start_offset + layout_offset_at_cell(layout, text, (float)cell);
        is_at_row_end = target_offset == iterator.row.end_offset && !iterator.row.is_line_end;
    }
    uint64_t anchor_offset = should_extend_selection ? selection->anchor_offset : target_offset;
    *selection = {};
    selection->anchor_offset = anchor_offset;
    selection->caret_offset = target_offset;
    selection->is_caret_at_row_end = is_at_row_end;
    selection->preferred_cell = cell;
    selection->has_preferred_cell = !has_reached_edge;
}

inline bool model_selections_equal(const Selection *a, const Selection *b) {
    return a->anchor_offset == b->anchor_offset && a->caret_offset == b->caret_offset &&
           a->is_caret_at_row_end == b->is_caret_at_row_end && a->has_preferred_cell == b->has_preferred_cell &&
           (!a->has_preferred_cell || a->preferred_cell == b->preferred_cell);
}

// What a command that only moves or selects returns: Ok when a selection differs from `saved`.
inline ViewResult model_selection_result(const Model *model, const Selection *saved, uint64_t saved_count,
                                         uint32_t saved_main_index) {
    if (model->selections.count != saved_count || model->main_selection_index != saved_main_index) return ViewResult::Ok;
    for (uint64_t index = 0; index < saved_count; index += 1) {
        const Selection *selection = &model->selections.items[index];
        if (selection->anchor_offset != saved[index].anchor_offset || selection->caret_offset != saved[index].caret_offset ||
            selection->is_caret_at_row_end != saved[index].is_caret_at_row_end) {
            return ViewResult::Ok;
        }
    }
    return ViewResult::NothingToDo;
}

inline void model_drop_preferred_cells(Model *model) {
    for (uint64_t index = 0; index < model->selections.count; index += 1) {
        model->selections.items[index].has_preferred_cell = false;
    }
}

inline void model_order_range(Model *model, uint64_t *start_offset, uint64_t *end_offset) {
    if (*start_offset > *end_offset) {
        uint64_t swapped_offset = *start_offset;
        *start_offset = *end_offset;
        *end_offset = swapped_offset;
    }
    *start_offset = model_boundary_at_or_before(model, *start_offset);
    *end_offset = model_boundary_at_or_behind(model, *end_offset);
}

inline void model_select_range(Model *model, uint64_t start_offset, uint64_t end_offset) {
    model_order_range(model, &start_offset, &end_offset);
    model->last_edit_kind = ViewEditKind::None;
    array_clear(&model->selections);
    Selection *selection = array_append(&model->selections);
    selection->anchor_offset = start_offset;
    selection->caret_offset = end_offset;
    model->main_selection_index = 0;
}

inline ViewResult model_add_selection(Model *model, uint64_t start_offset, uint64_t end_offset) {
    if (model->selections.count >= VIEW_SELECTION_LIMIT) return ViewResult::Refused;
    model_order_range(model, &start_offset, &end_offset);
    model->last_edit_kind = ViewEditKind::None;
    model_drop_preferred_cells(model);
    Selection *selection = array_append(&model->selections);
    selection->anchor_offset = start_offset;
    selection->caret_offset = end_offset;
    model->main_selection_index = (uint32_t)(model->selections.count - 1);
    model_join_selections(model);
    return ViewResult::Ok;
}

inline ViewResult model_move_carets(Model *model, const Layout *layout, ViewCommand command, bool should_extend_selection,
                                    uint32_t page_row_count, Array<Selection> *saved_selections) {
    array_clear(saved_selections);
    Selection *saved = array_append(saved_selections, model->selections.count);
    memcpy(saved, model->selections.items, model->selections.count * sizeof(Selection));
    uint64_t saved_count = model->selections.count;
    uint32_t saved_main_index = model->main_selection_index;
    uint64_t row_count = 1;
    if (command == ViewCommand::MovePageUp || command == ViewCommand::MovePageDown) {
        row_count =
            page_row_count == 0 ? 1 : (page_row_count > VIEW_ROW_COUNT_LIMIT ? VIEW_ROW_COUNT_LIMIT : page_row_count);
    }
    for (uint64_t index = 0; index < model->selections.count; index += 1) {
        Selection *selection = &model->selections.items[index];
        if (model_is_vertical_movement(command)) {
            bool is_down = command == ViewCommand::MoveDown || command == ViewCommand::MovePageDown;
            model_move_caret_vertically(model, layout, selection, is_down, row_count, should_extend_selection);
        } else {
            model_move_caret(model, layout, selection, command, should_extend_selection);
        }
    }
    model_join_selections(model);
    return model_selection_result(model, saved, saved_count, saved_main_index);
}

struct ModelEdit {
    uint64_t offset;
    uint64_t removed_size;
    String inserted;
};

constexpr uint64_t MODEL_EDIT_LIMIT = 1ull << 17;

// The edits ascend and refer to the text before any of them; the last is applied first.
inline void model_apply_edits(Model *model, const ModelEdit *edits, uint64_t edit_count) {
    model->applied_edit_count = edit_count;
    for (uint64_t index = edit_count; index > 0; index -= 1) {
        model_replace(model, edits[index - 1].offset, edits[index - 1].removed_size, edits[index - 1].inserted);
    }
}

// Every selection end goes to a place a caret may stand.
inline void model_snap_selection_list(Model *model, Array<Selection> *list, uint32_t *main_selection_index,
                                      bool should_snap_carets_behind) {
    for (uint64_t index = 0; index < list->count; index += 1) {
        Selection *selection = &list->items[index];
        selection->has_preferred_cell = false;
        selection->is_caret_at_row_end = false;
        uint64_t start_offset = model_selection_start(selection);
        uint64_t end_offset = model_selection_end(selection);
        bool is_caret_at_end = selection->caret_offset >= selection->anchor_offset;
        if (start_offset == end_offset) {
            start_offset = should_snap_carets_behind ? model_boundary_at_or_behind(model, start_offset)
                                                     : model_boundary_at_or_before(model, start_offset);
            end_offset = start_offset;
        } else {
            start_offset = model_boundary_at_or_before(model, start_offset);
            end_offset = model_boundary_at_or_behind(model, end_offset);
        }
        selection->anchor_offset = is_caret_at_end ? start_offset : end_offset;
        selection->caret_offset = is_caret_at_end ? end_offset : start_offset;
    }
    model_join_selection_list(list, main_selection_index);
}

inline void model_snap_selections(Model *model, bool should_snap_carets_behind) {
    model_snap_selection_list(model, &model->selections, &model->main_selection_index, should_snap_carets_behind);
}

// Where view_follow_document takes an offset for one change: an offset behind the change moves with
// the text, an offset inside removed text goes to where it was.
inline uint64_t model_offset_after_change(const DocumentChange *change, uint64_t offset) {
    if (offset <= change->offset) return offset;
    if (offset - change->offset < change->removed_size) return change->offset;
    return offset - change->removed_size + change->inserted_size;
}

// What view_follow_document makes of a list of selections: every end is taken through every change
// on its own, then moved to a place a caret may stand.
inline void model_follow_changes(Model *model, const DocumentChange *changes, uint64_t change_count, Array<Selection> *list,
                                 uint32_t *main_selection_index) {
    if (change_count == 0) return;
    for (uint64_t index = 0; index < list->count; index += 1) {
        Selection *selection = &list->items[index];
        for (uint64_t change_index = 0; change_index < change_count; change_index += 1) {
            selection->anchor_offset = model_offset_after_change(&changes[change_index], selection->anchor_offset);
            selection->caret_offset = model_offset_after_change(&changes[change_index], selection->caret_offset);
        }
    }
    model_snap_selection_list(model, list, main_selection_index, false);
}

// A command without effect leaves the selections as they were, apart from their preferred cells.
inline Selection model_saved_selections[MODEL_SELECTION_LIMIT];

inline void model_save_selections(Model *model) {
    model_drop_preferred_cells(model);
    memcpy(model_saved_selections, model->selections.items, model->selections.count * sizeof(Selection));
}

inline ViewResult model_restore_selections(Model *model) {
    memcpy(model->selections.items, model_saved_selections, model->selections.count * sizeof(Selection));
    return ViewResult::NothingToDo;
}

// The opening bracket of a closing one that takes a level of indentation with it when it is typed,
// or 0: `text` is no closing bracket, or its opening bracket does not indent with these options.
inline uint8_t model_typed_bracket_opening(const ViewOptions *options, String text) {
    if (text.size != 1) return 0;
    uint8_t opening = text.data[0] == '}' ? '{' : (text.data[0] == ')' ? '(' : (text.data[0] == ']' ? '[' : 0));
    for (uint64_t index = 0; index < options->indent_increasing_characters.size; index += 1) {
        if (opening != 0 && options->indent_increasing_characters.data[index] == opening) return opening;
    }
    return 0;
}

// The end of the indentation that stays in front of a closing bracket typed at `offset`: one level
// less than there is, when there is nothing but indentation in front of it in its line.
inline uint64_t model_outdented_offset(const Model *model, const ViewOptions *options, uint64_t offset) {
    const uint8_t *text = model->text.items;
    uint64_t line_start_offset = model_line_start_offset(model, offset);
    if (offset == line_start_offset || offset - line_start_offset > 1024) return offset;
    for (uint64_t at = line_start_offset; at < offset; at += 1) {
        if (text[at] != ' ' && text[at] != '\t') return offset;
    }
    if (text[offset - 1] == '\t') return offset - 1;
    uint32_t indent_width = options->indent_width == 0 ? 1 : (options->indent_width > 64 ? 64 : options->indent_width);
    uint64_t kept_end_offset = offset;
    while (kept_end_offset > line_start_offset && offset - kept_end_offset < indent_width &&
           text[kept_end_offset - 1] == ' ') {
        kept_end_offset -= 1;
    }
    return kept_end_offset;
}

inline ViewResult model_insert_text(Model *model, const ViewOptions *options, String text) {
    static ModelEdit edits[MODEL_EDIT_LIMIT];
    uint64_t edit_count = 0;
    uint64_t size_change = 0;
    uint64_t previous_end_offset = 0;
    bool is_closing_bracket = model_typed_bracket_opening(options, text) != 0;
    model_save_selections(model);
    for (uint64_t index = 0; index < model->selections.count; index += 1) {
        Selection *selection = &model->selections.items[index];
        uint64_t start_offset = model_selection_start(selection);
        uint64_t end_offset = model_selection_end(selection);
        if (is_closing_bracket) {
            uint64_t kept_end_offset = model_outdented_offset(model, options, start_offset);
            start_offset = kept_end_offset > previous_end_offset ? kept_end_offset : previous_end_offset;
        }
        previous_end_offset = end_offset;
        if (end_offset > start_offset || text.size > 0) {
            edits[edit_count] = {start_offset, end_offset - start_offset, text};
            edit_count += 1;
        }
        *selection = {};
        selection->caret_offset = start_offset + size_change + text.size;
        selection->anchor_offset = selection->caret_offset;
        size_change += text.size - (end_offset - start_offset);
    }
    if (edit_count == 0) return model_restore_selections(model);
    model_apply_edits(model, edits, edit_count);
    model_snap_selections(model, true);
    return ViewResult::Ok;
}

inline ViewResult model_delete(Model *model, const Layout *layout, ViewCommand command) {
    static ModelEdit edits[MODEL_EDIT_LIMIT];
    static RowIterator iterator;
    model_build_boundaries(model);
    uint64_t edit_count = 0;
    uint64_t removed_size = 0;
    uint64_t previous_end_offset = 0;
    model_save_selections(model);
    for (uint64_t index = 0; index < model->selections.count; index += 1) {
        Selection *selection = &model->selections.items[index];
        uint64_t start_offset = model_selection_start(selection);
        uint64_t end_offset = model_selection_end(selection);
        uint64_t caret_offset = selection->caret_offset;
        uint64_t boundary_index = model_boundary_index(model, caret_offset);
        if (start_offset == end_offset) {
            switch (command) {
            case ViewCommand::DeleteLeft:
                if (boundary_index > 0) start_offset = model->boundaries.items[boundary_index - 1].offset;
                break;
            case ViewCommand::DeleteRight:
                if (boundary_index + 1 < model->boundaries.count)
                    end_offset = model->boundaries.items[boundary_index + 1].offset;
                break;
            case ViewCommand::DeleteWordLeft: start_offset = model_word_start_before(model, caret_offset); break;
            case ViewCommand::DeleteWordRight: end_offset = model_word_end_behind(model, caret_offset); break;
            case ViewCommand::DeleteToRowStart:
                model_caret_row(layout, selection, &iterator);
                if (iterator.row.start_offset < caret_offset) {
                    start_offset = iterator.row.start_offset;
                } else if (boundary_index > 0) {
                    start_offset = model->boundaries.items[boundary_index - 1].offset;
                }
                break;
            case ViewCommand::DeleteToLineEnd:
                end_offset = model_line_content_end_offset(model, caret_offset);
                if (end_offset == caret_offset) end_offset = model_line_end_offset(model, caret_offset);
                break;
            default: ASSERT(false);
            }
        }
        if (start_offset < previous_end_offset) start_offset = previous_end_offset;
        if (end_offset < start_offset) end_offset = start_offset;
        if (end_offset > start_offset) {
            edits[edit_count] = {start_offset, end_offset - start_offset, {}};
            edit_count += 1;
        }
        *selection = {};
        selection->caret_offset = start_offset - removed_size;
        selection->anchor_offset = selection->caret_offset;
        removed_size += end_offset - start_offset;
        previous_end_offset = end_offset;
    }
    if (edit_count == 0) return model_restore_selections(model);
    model_apply_edits(model, edits, edit_count);
    model_snap_selections(model, false);
    return ViewResult::Ok;
}

inline String model_line_terminator(const ViewOptions *options) {
    if (options->line_terminator.size == 2 && options->line_terminator.data[0] == '\r' &&
        options->line_terminator.data[1] == '\n') {
        return options->line_terminator;
    }
    return string_literal("\n");
}

inline bool model_is_indentation_byte(uint8_t byte) {
    return byte == ' ' || byte == '\t';
}

inline void model_append_inserted(Model *model, String text) {
    uint8_t *bytes = array_append(&model->inserted_bytes, text.size);
    ASSERT(bytes != nullptr);
    if (text.size > 0) memcpy(bytes, text.data, text.size);
}

inline void model_append_indentation_unit(Model *model, const ViewOptions *options) {
    if (!options->should_indent_with_spaces) {
        model_append_inserted(model, string_literal("\t"));
        return;
    }
    uint32_t indent_width = options->indent_width == 0 ? 1 : (options->indent_width > 64 ? 64 : options->indent_width);
    for (uint32_t index = 0; index < indent_width; index += 1) model_append_inserted(model, string_literal(" "));
}

inline ViewResult model_insert_line_terminator(Model *model, const ViewOptions *options) {
    static ModelEdit edits[MODEL_EDIT_LIMIT];
    array_clear(&model->inserted_bytes);
    const uint8_t *text = model->text.items;
    uint64_t size_change = 0;
    for (uint64_t index = 0; index < model->selections.count; index += 1) {
        Selection *selection = &model->selections.items[index];
        uint64_t start_offset = model_selection_start(selection);
        uint64_t end_offset = model_selection_end(selection);
        uint64_t line_start_offset = model_line_start_offset(model, start_offset);
        uint64_t looked_at_size = start_offset - line_start_offset > 1024 ? 1024 : start_offset - line_start_offset;
        uint64_t inserted_start = model->inserted_bytes.count;
        model_append_inserted(model, model_line_terminator(options));
        for (uint64_t offset = line_start_offset; offset < line_start_offset + looked_at_size; offset += 1) {
            if (!model_is_indentation_byte(text[offset])) break;
            model_append_inserted(model, {text + offset, 1});
        }
        uint64_t offset_before = start_offset;
        while (offset_before > start_offset - looked_at_size && model_is_indentation_byte(text[offset_before - 1])) {
            offset_before -= 1;
        }
        if (offset_before > start_offset - looked_at_size && text[offset_before - 1] < 0x80) {
            for (uint64_t character = 0; character < options->indent_increasing_characters.size; character += 1) {
                if (options->indent_increasing_characters.data[character] != text[offset_before - 1]) continue;
                model_append_indentation_unit(model, options);
                break;
            }
        }
        // Between a bracket that indents and its closing bracket: the closing one gets its own
        // line with the indentation of the line, behind the line of the caret.
        uint64_t caret_line_size = model->inserted_bytes.count - inserted_start;
        uint8_t byte_before = start_offset > line_start_offset ? text[start_offset - 1] : 0;
        uint8_t closing = byte_before == '{' ? '}' : (byte_before == '(' ? ')' : (byte_before == '[' ? ']' : 0));
        bool is_indenting = false;
        for (uint64_t character = 0; character < options->indent_increasing_characters.size; character += 1) {
            is_indenting |= options->indent_increasing_characters.data[character] == byte_before;
        }
        if (closing != 0 && is_indenting && end_offset < model->text.count && text[end_offset] == closing) {
            model_append_inserted(model, model_line_terminator(options));
            for (uint64_t offset = line_start_offset; offset < line_start_offset + looked_at_size; offset += 1) {
                if (!model_is_indentation_byte(text[offset])) break;
                model_append_inserted(model, {text + offset, 1});
            }
        }
        String inserted = {model->inserted_bytes.items + inserted_start, model->inserted_bytes.count - inserted_start};
        edits[index] = {start_offset, end_offset - start_offset, inserted};
        *selection = {};
        selection->caret_offset = start_offset + size_change + caret_line_size;
        selection->anchor_offset = selection->caret_offset;
        size_change += inserted.size - (end_offset - start_offset);
    }
    model_apply_edits(model, edits, model->selections.count);
    model_snap_selections(model, true);
    return ViewResult::Ok;
}

inline String model_history_copy_text(Model *model) {
    uint8_t *bytes = arena_allocate(&model->history_arena, model->text.count, 1);
    ASSERT(bytes != nullptr || model->text.count == 0);
    if (model->text.count > 0) memcpy(bytes, model->text.items, model->text.count);
    return {bytes, model->text.count};
}

inline Selection *model_history_copy_selections(Model *model) {
    Selection *selections = arena_allocate_array<Selection>(&model->history_arena, model->selections.count);
    ASSERT(selections != nullptr);
    memcpy(selections, model->selections.items, model->selections.count * sizeof(Selection));
    return selections;
}

// Called before a command or an insertion: remembers the state an undo of it would bring back.
inline void model_history_begin(Model *model) {
    model->applied_edit_count = 0;
    model->pending = {};
    model->pending.text_before = model_history_copy_text(model);
    model->pending.selections_before = model_history_copy_selections(model);
    model->pending.selection_count_before = model->selections.count;
    model->pending.main_selection_index_before = model->main_selection_index;
}

// Called after it, with the kind of edit it was: consecutive typing shares an undo group, and so do
// consecutive DeleteLeft and consecutive DeleteRight commands; everything else starts a new one.
inline void model_history_end(Model *model, ViewEditKind kind) {
    bool is_run_kind =
        kind == ViewEditKind::Typing || kind == ViewEditKind::DeletingLeft || kind == ViewEditKind::DeletingRight;
    if (model->applied_edit_count == 0) {
        if (!is_run_kind || kind == ViewEditKind::Typing || kind != model->last_edit_kind)
            model->last_edit_kind = ViewEditKind::None;
        return;
    }
    bool is_same_group = is_run_kind && kind == model->last_edit_kind &&
                         model->group_edit_count + model->applied_edit_count <= DOCUMENT_EDITS_PER_CALL_LIMIT;
    ModelHistoryEntry *entry = nullptr;
    if (is_same_group) {
        entry = &model->history.items[model->applied_history_count - 1];
    } else {
        model->history.count = model->applied_history_count;
        entry = array_append(&model->history);
        ASSERT(entry != nullptr);
        *entry = model->pending;
        model->applied_history_count += 1;
        model->group_edit_count = 0;
    }
    model->group_edit_count += model->applied_edit_count;
    entry->edit_count = model->group_edit_count;
    entry->text_after = model_history_copy_text(model);
    entry->selections_after = model_history_copy_selections(model);
    entry->selection_count_after = model->selections.count;
    entry->main_selection_index_after = model->main_selection_index;
    model->last_edit_kind = kind;
}

// Undo or redo of a whole group. `has_record` is whether the view that asks made the group; without
// one the selections are left to the caller, who knows the changes.
inline ViewResult model_undo(Model *model, bool is_redo, bool has_record) {
    model->last_edit_kind = ViewEditKind::None;
    model_drop_preferred_cells(model);
    if (is_redo ? model->applied_history_count == model->history.count : model->applied_history_count == 0) {
        return ViewResult::NothingToDo;
    }
    const ModelHistoryEntry *entry = &model->history.items[model->applied_history_count - (is_redo ? 0 : 1)];
    model->applied_history_count = is_redo ? model->applied_history_count + 1 : model->applied_history_count - 1;
    model_set_text(model, is_redo ? entry->text_after : entry->text_before);
    array_clear(&model->selections);
    if (has_record) {
        uint64_t selection_count = is_redo ? entry->selection_count_after : entry->selection_count_before;
        memcpy(array_append(&model->selections, selection_count),
               is_redo ? entry->selections_after : entry->selections_before, selection_count * sizeof(Selection));
        model->main_selection_index = is_redo ? entry->main_selection_index_after : entry->main_selection_index_before;
        model_drop_preferred_cells(model);
    } else {
        array_append(&model->selections);
        model->main_selection_index = 0;
    }
    return ViewResult::Ok;
}

// Lists the lines of the text and marks the ones a selection touches: the line of its start, and
// every later line that starts before its end.
inline uint64_t model_mark_touched_lines(Model *model) {
    array_clear(&model->lines);
    array_clear(&model->touched_lines);
    uint64_t line_start_offset = 0;
    for (;;) {
        ModelLine *line = array_append(&model->lines);
        ASSERT(line != nullptr);
        line->start_offset = line_start_offset;
        line->content_end_offset = model_line_content_end_offset(model, line_start_offset);
        line->end_offset = model_line_end_offset(model, line_start_offset);
        if (line->end_offset == line->content_end_offset) break;
        line_start_offset = line->end_offset;
    }
    uint64_t touched_count = 0;
    for (uint64_t index = 0; index < model->lines.count; index += 1) {
        const ModelLine *line = &model->lines.items[index];
        bool is_touched = false;
        for (uint64_t selection_index = 0; selection_index < model->selections.count && !is_touched; selection_index += 1) {
            uint64_t start_offset = model_selection_start(&model->selections.items[selection_index]);
            uint64_t end_offset = model_selection_end(&model->selections.items[selection_index]);
            is_touched = (line->start_offset <= start_offset && start_offset <= line->content_end_offset) ||
                         (start_offset < line->start_offset && line->start_offset < end_offset);
        }
        *array_append(&model->touched_lines) = is_touched;
        touched_count += is_touched ? 1 : 0;
    }
    return touched_count;
}

// Where an end of a selection is after `edits`: behind the edits in front of it, at the start of an
// edit that removed it. Bytes inserted exactly there stand in front of an empty selection only.
inline uint64_t model_offset_through_edits(const ModelEdit *edits, uint64_t edit_count, uint64_t offset, bool is_empty) {
    uint64_t moved_offset = offset;
    for (uint64_t index = 0; index < edit_count; index += 1) {
        uint64_t removed_end_offset = edits[index].offset + edits[index].removed_size;
        if (removed_end_offset < offset || (removed_end_offset == offset && (edits[index].removed_size > 0 || is_empty))) {
            moved_offset = moved_offset + edits[index].inserted.size - edits[index].removed_size;
        } else if (edits[index].offset < offset) {
            moved_offset -= offset - edits[index].offset;
        }
    }
    return moved_offset;
}

inline uint32_t model_indent_width(const ViewOptions *options) {
    return options->indent_width == 0 ? 1 : (options->indent_width > 64 ? 64 : options->indent_width);
}

// Indent with only empty selections: a tab character or spaces up to the next level at each caret.
inline ViewResult model_indent_carets(Model *model, const Layout *layout, const ViewOptions *options) {
    static ModelEdit edits[MODEL_EDIT_LIMIT];
    static const uint8_t spaces[64] = {' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ',
                                       ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ',
                                       ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ',
                                       ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' '};
    Layout unwrapped_layout = *layout;
    unwrapped_layout.wrap_cell_count = 0;
    uint64_t size_change = 0;
    for (uint64_t index = 0; index < model->selections.count; index += 1) {
        Selection *selection = &model->selections.items[index];
        uint64_t caret_offset = selection->caret_offset;
        String inserted = string_literal("\t");
        if (options->should_indent_with_spaces) {
            // The cell of the caret is counted from the start of the segment that ends at it or contains it.
            uint64_t boundary_index = model_boundary_index(model, caret_offset);
            const ModelBoundary *boundaries = model->boundaries.items;
            uint64_t first_index = boundary_index;
            while (first_index > 0 && boundaries[first_index - 1].line == boundaries[boundary_index].line &&
                   boundaries[first_index - 1].segment_id == boundaries[boundary_index - 1].segment_id) {
                first_index -= 1;
            }
            uint32_t cell = 0;
            for (uint64_t cluster_index = first_index; cluster_index < boundary_index; cluster_index += 1) {
                uint64_t offset = boundaries[cluster_index].offset;
                Cluster cluster = cluster_next(model->text.items + offset, boundaries[cluster_index + 1].offset - offset);
                cell += layout_cluster_cell_count(&unwrapped_layout, cluster, cell);
            }
            uint32_t indent_width = model_indent_width(options);
            inserted = {spaces, indent_width - cell % indent_width};
        }
        edits[index] = {caret_offset, 0, inserted};
        *selection = {};
        selection->caret_offset = caret_offset + size_change + inserted.size;
        selection->anchor_offset = selection->caret_offset;
        size_change += inserted.size;
    }
    model_apply_edits(model, edits, model->selections.count);
    model_snap_selections(model, true);
    return ViewResult::Ok;
}

// Indent with a selection that is not empty, Outdent and ToggleLineComment: one edit at the start of
// every touched line.
inline ViewResult model_change_line_starts(Model *model, const Layout *layout, const ViewOptions *options,
                                           ViewCommand command) {
    static ModelEdit edits[MODEL_EDIT_LIMIT];
    bool has_only_carets = true;
    for (uint64_t index = 0; index < model->selections.count; index += 1) {
        if (model->selections.items[index].anchor_offset != model->selections.items[index].caret_offset)
            has_only_carets = false;
    }
    if (command == ViewCommand::Indent && has_only_carets) return model_indent_carets(model, layout, options);
    String prefix = options->line_comment_prefix;
    if (command == ViewCommand::ToggleLineComment && (prefix.size == 0 || prefix.size > 16)) return ViewResult::NothingToDo;
    if (model_mark_touched_lines(model) > DOCUMENT_EDITS_PER_CALL_LIMIT) return ViewResult::Refused;
    array_clear(&model->inserted_bytes);
    model_append_indentation_unit(model, options);
    String unit = {model->inserted_bytes.items, model->inserted_bytes.count};
    model_append_inserted(model, prefix);
    model_append_inserted(model, string_literal(" "));
    String comment_start = {unit.data + unit.size, prefix.size + 1};
    const uint8_t *text = model->text.items;

    // Whether the lines are commented out: all touched lines that have text start with the prefix.
    bool has_text = false;
    bool is_all_commented = true;
    for (uint64_t index = 0; index < model->lines.count; index += 1) {
        const ModelLine *line = &model->lines.items[index];
        if (!model->touched_lines.items[index]) continue;
        uint64_t text_offset = line->start_offset;
        while (text_offset < line->content_end_offset && text_offset < line->start_offset + 1024 &&
               model_is_indentation_byte(text[text_offset])) {
            text_offset += 1;
        }
        if (text_offset == line->content_end_offset) continue;
        has_text = true;
        if (line->content_end_offset - text_offset < prefix.size ||
            memcmp(text + text_offset, prefix.data, prefix.size) != 0) {
            is_all_commented = false;
        }
    }
    uint64_t edit_count = 0;
    for (uint64_t index = 0; index < model->lines.count; index += 1) {
        const ModelLine *line = &model->lines.items[index];
        if (!model->touched_lines.items[index]) continue;
        uint64_t text_offset = line->start_offset;
        while (text_offset < line->content_end_offset && text_offset < line->start_offset + 1024 &&
               model_is_indentation_byte(text[text_offset])) {
            text_offset += 1;
        }
        ModelEdit edit = {};
        if (command == ViewCommand::Indent) {
            if (line->content_end_offset > line->start_offset) edit = {line->start_offset, 0, unit};
        } else if (command == ViewCommand::Outdent) {
            uint64_t removed_size = 0;
            if (line->content_end_offset > line->start_offset && text[line->start_offset] == '\t') {
                removed_size = 1;
            } else {
                while (removed_size < model_indent_width(options) &&
                       line->start_offset + removed_size < line->content_end_offset &&
                       text[line->start_offset + removed_size] == ' ') {
                    removed_size += 1;
                }
            }
            edit = {line->start_offset, removed_size, {}};
        } else if (text_offset == line->content_end_offset && has_text) {
            continue;
        } else if (has_text && is_all_commented) {
            uint64_t removed_size = prefix.size;
            if (text_offset + removed_size < line->content_end_offset && text[text_offset + removed_size] == ' ')
                removed_size += 1;
            edit = {text_offset, removed_size, {}};
        } else {
            edit = {text_offset, 0, comment_start};
        }
        if (edit.removed_size == 0 && edit.inserted.size == 0) continue;
        edits[edit_count] = edit;
        edit_count += 1;
    }
    if (edit_count == 0) return ViewResult::NothingToDo;
    for (uint64_t index = 0; index < model->selections.count; index += 1) {
        Selection *selection = &model->selections.items[index];
        bool is_empty = selection->anchor_offset == selection->caret_offset;
        uint64_t anchor_offset = model_offset_through_edits(edits, edit_count, selection->anchor_offset, is_empty);
        uint64_t caret_offset = model_offset_through_edits(edits, edit_count, selection->caret_offset, is_empty);
        *selection = {};
        selection->anchor_offset = anchor_offset;
        selection->caret_offset = caret_offset;
    }
    model_apply_edits(model, edits, edit_count);
    model_snap_selections(model, false);
    return ViewResult::Ok;
}

struct ModelLinePlace {
    uint64_t line;
    uint64_t offset_in_line;
    bool is_behind_block;   // the end of a selection at the start of the line behind its block
};

// MoveLinesUp, MoveLinesDown and DuplicateLines, on the text as a list of lines. A line keeps its
// line terminator, except that a last line without one and the line it changes places with
// exchange theirs, so that the last line stays the only one without.
inline ViewResult model_move_lines(Model *model, const ViewOptions *options, ViewCommand command) {
    struct Item {
        String content;
        String terminator;
    };
    static Item items[MODEL_EDIT_LIMIT];
    static Item moved_items[2 * MODEL_EDIT_LIMIT];
    static ModelLinePlace places[2 * MODEL_SELECTION_LIMIT];
    static uint64_t block_last_lines[MODEL_EDIT_LIMIT];   // per line: the last line of its block
    model_mark_touched_lines(model);
    uint64_t line_count = model->lines.count;
    ASSERT(line_count <= MODEL_EDIT_LIMIT);
    array_clear(&model->inserted_bytes);
    model_append_inserted(model, model_text(model));
    const uint8_t *old_text = model->inserted_bytes.items;
    for (uint64_t index = 0; index < line_count; index += 1) {
        const ModelLine *line = &model->lines.items[index];
        items[index].content = {old_text + line->start_offset, line->content_end_offset - line->start_offset};
        items[index].terminator = {old_text + line->content_end_offset, line->end_offset - line->content_end_offset};
    }
    for (uint64_t index = line_count; index > 0; index -= 1) {
        bool is_block_end = index == line_count || !model->touched_lines.items[index];
        block_last_lines[index - 1] = is_block_end ? index - 1 : block_last_lines[index];
    }
    // The selections ascend, so the search for the line of each goes on where the last one ended.
    uint64_t start_line = 0;
    for (uint64_t index = 0; index < model->selections.count; index += 1) {
        const Selection *selection = &model->selections.items[index];
        uint64_t offsets[2] = {selection->anchor_offset, selection->caret_offset};
        while (model->lines.items[start_line].content_end_offset < model_selection_start(selection)) start_line += 1;
        for (uint32_t end = 0; end < 2; end += 1) {
            uint64_t line = start_line;
            while (model->lines.items[line].content_end_offset < offsets[end]) line += 1;
            places[2 * index + end] = {line, offsets[end] - model->lines.items[line].start_offset,
                                       line > block_last_lines[start_line]};
            if (places[2 * index + end].is_behind_block) places[2 * index + end].line = block_last_lines[start_line];
        }
    }

    uint64_t moved_count = 0;
    bool has_changed = false;
    for (uint64_t first_line = 0; first_line < line_count;) {
        if (!model->touched_lines.items[first_line]) {
            model->lines.items[first_line].moved_index = moved_count;
            moved_items[moved_count++] = items[first_line];
            first_line += 1;
            continue;
        }
        uint64_t last_line = block_last_lines[first_line];
        if (command == ViewCommand::MoveLinesUp && first_line > 0) {
            Item above = moved_items[--moved_count];
            if (items[last_line].terminator.size == 0) {
                items[last_line].terminator = above.terminator;
                above.terminator = {};
            }
            for (uint64_t line = first_line; line <= last_line; line += 1) {
                model->lines.items[line].moved_index = moved_count;
                moved_items[moved_count++] = items[line];
            }
            model->lines.items[first_line - 1].moved_index = moved_count;
            moved_items[moved_count++] = above;
            has_changed = true;
        } else if (command == ViewCommand::MoveLinesDown && last_line + 1 < line_count) {
            if (items[last_line + 1].terminator.size == 0) {
                items[last_line + 1].terminator = items[last_line].terminator;
                items[last_line].terminator = {};
            }
            model->lines.items[last_line + 1].moved_index = moved_count;
            moved_items[moved_count++] = items[last_line + 1];
            for (uint64_t line = first_line; line <= last_line; line += 1) {
                model->lines.items[line].moved_index = moved_count;
                moved_items[moved_count++] = items[line];
            }
            has_changed = true;
            first_line = last_line + 2;
            continue;
        } else {
            for (uint64_t copy = 0; copy < (command == ViewCommand::DuplicateLines ? 2 : 1); copy += 1) {
                for (uint64_t line = first_line; line <= last_line; line += 1) {
                    model->lines.items[line].moved_index = moved_count;
                    moved_items[moved_count] = items[line];
                    // The first copy of the last line needs a line terminator to stand in front of the second.
                    if (command == ViewCommand::DuplicateLines && copy == 0 && line == last_line &&
                        items[line].terminator.size == 0) {
                        moved_items[moved_count].terminator = model_line_terminator(options);
                    }
                    moved_count += 1;
                }
            }
            has_changed |= command == ViewCommand::DuplicateLines;
        }
        first_line = last_line + 1;
    }
    if (!has_changed) return ViewResult::NothingToDo;

    array_clear(&model->text);
    static uint64_t moved_start_offsets[2 * MODEL_EDIT_LIMIT];
    for (uint64_t index = 0; index < moved_count; index += 1) {
        moved_start_offsets[index] = model->text.count;
        text_append_string(&model->text, moved_items[index].content);
        text_append_string(&model->text, moved_items[index].terminator);
    }
    model->has_boundaries = false;
    model->applied_edit_count = 1;
    for (uint64_t index = 0; index < 2 * model->selections.count; index += 1) {
        uint64_t moved_line = model->lines.items[places[index].line].moved_index;
        uint64_t offset = moved_start_offsets[moved_line] + places[index].offset_in_line;
        if (places[index].is_behind_block) {
            offset = moved_line + 1 < moved_count ? moved_start_offsets[moved_line + 1] : model->text.count;
        }
        Selection *selection = &model->selections.items[index / 2];
        if (index % 2 == 0) {
            *selection = {};
            selection->anchor_offset = offset;
        } else {
            selection->caret_offset = offset;
        }
    }
    model_snap_selections(model, false);
    return ViewResult::Ok;
}

inline ViewResult model_change_selections(Model *model, const Layout *layout, ViewCommand command,
                                          Array<Selection> *saved_selections) {
    bool is_adding = command == ViewCommand::AddCaretAbove || command == ViewCommand::AddCaretBelow;
    if (is_adding && model->selections.count >= VIEW_SELECTION_LIMIT) return ViewResult::Refused;
    if (!is_adding) model_drop_preferred_cells(model);
    array_clear(saved_selections);
    Selection *saved = array_append(saved_selections, model->selections.count);
    memcpy(saved, model->selections.items, model->selections.count * sizeof(Selection));
    uint64_t saved_count = model->selections.count;
    uint32_t saved_main_index = model->main_selection_index;
    Selection main_selection = model->selections.items[model->main_selection_index];
    if (command == ViewCommand::SelectAll) {
        model_select_range(model, 0, model->text.count);
    } else if (command == ViewCommand::KeepMainSelection) {
        if (model->selections.count == 1) main_selection.anchor_offset = main_selection.caret_offset;
        array_clear(&model->selections);
        *array_append(&model->selections) = main_selection;
        model->main_selection_index = 0;
    } else if (is_adding) {
        static RowIterator iterator;
        static uint8_t buffer[SEGMENT_SIZE_LIMIT];
        model_caret_row(layout, &main_selection, &iterator);
        String text = layout_row_text(layout, &iterator.row, buffer);
        uint32_t cell =
            main_selection.has_preferred_cell
                ? main_selection.preferred_cell
                : layout_cell_at_offset(layout, text, (uint32_t)(main_selection.caret_offset - iterator.row.start_offset));
        bool has_row = true;
        do {
            has_row =
                command == ViewCommand::AddCaretBelow ? row_iterator_next(&iterator) : row_iterator_previous(&iterator);
        } while (has_row && iterator.row.position.is_ghost);
        if (has_row) {
            text = layout_row_text(layout, &iterator.row, buffer);
            Selection *selection = array_append(&model->selections);
            selection->caret_offset = iterator.row.start_offset + layout_offset_at_cell(layout, text, (float)cell);
            selection->anchor_offset = selection->caret_offset;
            selection->is_caret_at_row_end = selection->caret_offset == iterator.row.end_offset && !iterator.row.is_line_end;
            selection->preferred_cell = cell;
            selection->has_preferred_cell = true;
            model->main_selection_index = (uint32_t)(model->selections.count - 1);
        }
    } else {
        for (uint64_t index = 0; index < model->selections.count; index += 1) {
            Selection *selection = &model->selections.items[index];
            uint64_t start_offset = model_selection_start(selection);
            uint64_t end_offset = model_selection_end(selection);
            bool is_caret_at_end = selection->caret_offset >= selection->anchor_offset;
            if (command == ViewCommand::SelectLines) {
                bool is_end_at_line_start =
                    end_offset > start_offset && model_line_start_offset(model, end_offset) == end_offset;
                if (!is_end_at_line_start) end_offset = model_line_end_offset(model, end_offset);
                start_offset = model_line_start_offset(model, start_offset);
            } else {
                if (start_offset != end_offset) continue;
                model_word_range(model, selection->caret_offset, &start_offset, &end_offset);
                if (start_offset == end_offset) continue;
                is_caret_at_end = true;
            }
            *selection = {};
            selection->anchor_offset = is_caret_at_end ? start_offset : end_offset;
            selection->caret_offset = is_caret_at_end ? end_offset : start_offset;
        }
    }
    model_join_selections(model);
    return model_selection_result(model, saved, saved_count, saved_main_index);
}

// What view_copy_text gives, in model->inserted_bytes.
inline String model_copy_text(Model *model, const ViewOptions *options) {
    array_clear(&model->inserted_bytes);
    String terminator = model_line_terminator(options);
    bool has_only_carets = true;
    for (uint64_t index = 0; index < model->selections.count; index += 1) {
        if (model->selections.items[index].anchor_offset != model->selections.items[index].caret_offset)
            has_only_carets = false;
    }
    uint64_t previous_line_start_offset = INVALID_OFFSET;
    for (uint64_t index = 0; index < model->selections.count; index += 1) {
        uint64_t start_offset = model_selection_start(&model->selections.items[index]);
        uint64_t end_offset = model_selection_end(&model->selections.items[index]);
        if (has_only_carets) {
            uint64_t line_start_offset = model_line_start_offset(model, start_offset);
            if (line_start_offset == previous_line_start_offset) continue;
            previous_line_start_offset = line_start_offset;
            uint64_t content_end_offset = model_line_content_end_offset(model, start_offset);
            uint64_t line_end_offset = model_line_end_offset(model, start_offset);
            model_append_inserted(model, {model->text.items + line_start_offset, line_end_offset - line_start_offset});
            if (line_end_offset == content_end_offset) model_append_inserted(model, terminator);
        } else if (end_offset > start_offset) {
            if (model->inserted_bytes.count > 0) model_append_inserted(model, terminator);
            model_append_inserted(model, {model->text.items + start_offset, end_offset - start_offset});
        }
    }
    return {model->inserted_bytes.items, model->inserted_bytes.count};
}

inline ViewResult model_paste_text(Model *model, const ViewOptions *options, String text) {
    static ModelEdit edits[MODEL_EDIT_LIMIT];
    static String lines[MODEL_EDIT_LIMIT];
    array_clear(&model->inserted_bytes);
    String terminator = model_line_terminator(options);
    // The lines of the pasted text, without their line terminators, one after the other with the new ones.
    uint64_t line_count = 0;
    uint64_t line_start_offset = 0;
    for (uint64_t offset = 0; offset <= text.size; offset += 1) {
        // A "\r" in front of a "\n" is taken with it; any other one ends a line by itself.
        bool is_lone_carriage_return =
            offset < text.size && text.data[offset] == '\r' && !(offset + 1 < text.size && text.data[offset + 1] == '\n');
        if (offset < text.size && text.data[offset] != '\n' && !is_lone_carriage_return) continue;
        if (offset == text.size && line_start_offset == text.size) break;
        uint64_t content_end_offset = offset;
        if (offset < text.size && content_end_offset > line_start_offset && text.data[content_end_offset - 1] == '\r') {
            content_end_offset -= 1;
        }
        uint64_t converted_start = model->inserted_bytes.count;
        model_append_inserted(model, {text.data + line_start_offset, content_end_offset - line_start_offset});
        if (line_count < MODEL_EDIT_LIMIT) lines[line_count] = {nullptr, model->inserted_bytes.count - converted_start};
        line_count += 1;
        if (offset < text.size) model_append_inserted(model, terminator);
        line_start_offset = offset + 1;
    }
    String converted = {model->inserted_bytes.items, model->inserted_bytes.count};
    bool is_line_per_selection = model->selections.count > 1 && line_count == model->selections.count;
    if (is_line_per_selection) {
        uint64_t converted_offset = 0;
        for (uint64_t index = 0; index < line_count; index += 1) {
            lines[index].data = converted.data + converted_offset;
            converted_offset += lines[index].size + terminator.size;
        }
    }
    uint64_t edit_count = 0;
    uint64_t size_change = 0;
    model_save_selections(model);
    for (uint64_t index = 0; index < model->selections.count; index += 1) {
        Selection *selection = &model->selections.items[index];
        uint64_t start_offset = model_selection_start(selection);
        uint64_t end_offset = model_selection_end(selection);
        String inserted = is_line_per_selection ? lines[index] : converted;
        if (end_offset > start_offset || inserted.size > 0) {
            edits[edit_count] = {start_offset, end_offset - start_offset, inserted};
            edit_count += 1;
        }
        *selection = {};
        selection->caret_offset = start_offset + size_change + inserted.size;
        selection->anchor_offset = selection->caret_offset;
        size_change += inserted.size - (end_offset - start_offset);
    }
    if (edit_count == 0) return model_restore_selections(model);
    model_apply_edits(model, edits, edit_count);
    model_snap_selections(model, true);
    return ViewResult::Ok;
}

// Texts that exercise clusters: ASCII words, CJK, emoji sequences, combining marks, tab characters,
// both line terminators, lone carriage returns, control codes, invisible code points, invalid bytes.
inline void text_append(Array<uint8_t> *text, const char *bytes) {
    uint64_t size = strlen(bytes);
    uint8_t *target = array_append(text, size);
    ASSERT(target != nullptr);
    memcpy(target, bytes, size);
}

inline void text_append_random_atom(Array<uint8_t> *text, uint64_t *random_state, bool is_single_line) {
    static const char *const atoms[] = {
        "a",
        "b",
        "word",
        "Name_2",
        "x",
        " ",
        " ",
        "  ",
        "\t",
        "(",
        ");",
        "{",
        "}",
        "//",
        "# ",
        "+=",
        ".",
        "\xE6\xBC\xA2",
        "\xE5\xAD\x97\xE3\x81\x8B",
        "\xE3\x80\x80",
        "e\xCC\x81",
        "a\xCC\x8A\xCC\x81",
        "\xCC\x81",
        "\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA7",
        "\xF0\x9F\x87\xA9\xF0\x9F\x87\xAA",
        "\xF0\x9F\x87\xA9",
        "\xF0\x9F\x91\x8D\xF0\x9F\x8F\xBD",
        "#\xEF\xB8\x8F\xE2\x83\xA3",
        "\xE2\x9D\xA4\xEF\xB8\x8F",
        "\xE2\x80\x8D",
        "\xE2\x80\x8B",
        "\xC2\xA0",
        "\xC2\x85",
        "\x01",
        "\x7F",
        "\r",
        "\xFF",
        "\xC0",
        "\xE6\xBC",
        "\xF0\x9F",
        ("\xD8\x80"
         "1"),
        "\xE0\xA4\x95\xE0\xA5\x8D\xE0\xA4\xB7",
        "\xED\x95\x9C",
        "\xE1\x84\x92\xE1\x85\xA1\xE1\x86\xAB",
    };
    constexpr uint64_t ATOM_COUNT = sizeof(atoms) / sizeof(atoms[0]);
    uint64_t choice = random_below(random_state, 100);
    if (choice < 10 && !is_single_line) {
        text_append(text, random_below(random_state, 4) == 0 ? "\r\n" : "\n");
    } else if (choice < 60) {
        text_append(text, atoms[random_below(random_state, 17)]);
    } else {
        text_append(text, atoms[random_below(random_state, ATOM_COUNT)]);
    }
}

inline void text_append_random(Array<uint8_t> *text, uint64_t *random_state, uint64_t atom_count, bool is_single_line) {
    for (uint64_t index = 0; index < atom_count; index += 1) text_append_random_atom(text, random_state, is_single_line);
}

// A document, a view of it and the model that follows both.
// Everything a Refused command must leave alone: the state of the view, and of the document all
// that a command could change. The bytes of the document are compared by the caller where they
// are few; they cannot change without change_sequence and state_id.
struct ViewSnapshot {
    Array<Selection> selections;
    Array<ViewUndoRecord> undo_records;
    Array<Selection> undo_selections;
    View view;
    uint64_t document_size;
    uint64_t document_newline_count;
    uint64_t document_change_sequence;
    uint64_t document_state_id;
    uint64_t document_next_state_id;
    uint64_t document_piece_count;
    uint64_t document_undo_record_count;
    uint64_t document_applied_undo_record_count;
    bool is_undo_unfinished;
    bool is_redo_unfinished;
};

inline void view_snapshot_create(ViewSnapshot *snapshot) {
    *snapshot = {};
    snapshot->selections = array_create<Selection>(VIEW_SELECTION_LIMIT);
    snapshot->undo_records = array_create<ViewUndoRecord>(VIEW_UNDO_RECORD_LIMIT);
    snapshot->undo_selections = array_create<Selection>(VIEW_UNDO_SELECTION_LIMIT);
}

inline void view_snapshot_destroy(ViewSnapshot *snapshot) {
    array_destroy(&snapshot->selections);
    array_destroy(&snapshot->undo_records);
    array_destroy(&snapshot->undo_selections);
    *snapshot = {};
}

inline void view_snapshot_take(ViewSnapshot *snapshot, const View *view, const Document *document) {
    array_clear(&snapshot->selections);
    array_clear(&snapshot->undo_records);
    array_clear(&snapshot->undo_selections);
    for (uint64_t index = 0; index < view->selections.count; index += 1) {
        *array_append(&snapshot->selections) = view->selections.items[index];
    }
    for (uint64_t index = 0; index < view->undo_records.count; index += 1) {
        *array_append(&snapshot->undo_records) = view->undo_records.items[index];
    }
    for (uint64_t index = 0; index < view->undo_selections.count; index += 1) {
        *array_append(&snapshot->undo_selections) = view->undo_selections.items[index];
    }
    snapshot->view = *view;
    snapshot->document_size = document->size;
    snapshot->document_newline_count = document->newline_count;
    snapshot->document_change_sequence = document->change_sequence;
    snapshot->document_state_id = document->state_id;
    snapshot->document_next_state_id = document->next_state_id;
    snapshot->document_piece_count = document->piece_count;
    snapshot->document_undo_record_count = document->undo_records.count;
    snapshot->document_applied_undo_record_count = document->applied_undo_record_count;
    snapshot->is_undo_unfinished = document->is_undo_unfinished;
    snapshot->is_redo_unfinished = document->is_redo_unfinished;
}

inline bool view_snapshot_selections_equal(const Selection *a, const Selection *b, uint64_t count) {
    for (uint64_t index = 0; index < count; index += 1) {
        if (a[index].anchor_offset != b[index].anchor_offset || a[index].caret_offset != b[index].caret_offset ||
            a[index].preferred_cell != b[index].preferred_cell ||
            a[index].has_preferred_cell != b[index].has_preferred_cell ||
            a[index].is_caret_at_row_end != b[index].is_caret_at_row_end) {
            return false;
        }
    }
    return true;
}

// CHECKs that the view and the document are as they were when the snapshot was taken.
inline void view_snapshot_check(const ViewSnapshot *snapshot, const View *view, const Document *document) {
    const View *saved = &snapshot->view;
    CHECK(view->selections.count == snapshot->selections.count);
    CHECK(view->selections.count != snapshot->selections.count ||
          view_snapshot_selections_equal(view->selections.items, snapshot->selections.items, view->selections.count));
    CHECK(view->main_selection_index == saved->main_selection_index);
    CHECK(view->scroll.top_offset == saved->scroll.top_offset &&
          view->scroll.top_ghost_offset == saved->scroll.top_ghost_offset);
    CHECK(view->scroll.is_top_ghost == saved->scroll.is_top_ghost);
    CHECK(view->scroll.top_row_fraction == saved->scroll.top_row_fraction &&
          view->scroll.first_cell == saved->scroll.first_cell);
    CHECK(view->followed_change_sequence == saved->followed_change_sequence);
    CHECK(view->undo_group == saved->undo_group && view->undo_group_edit_count == saved->undo_group_edit_count);
    CHECK(view->last_edit_kind == saved->last_edit_kind);
    CHECK(view->last_edit_nanoseconds == saved->last_edit_nanoseconds);
    CHECK(view->undo_records.count == snapshot->undo_records.count);
    if (view->undo_records.count == snapshot->undo_records.count) {
        for (uint64_t index = 0; index < view->undo_records.count; index += 1) {
            const ViewUndoRecord *a = &view->undo_records.items[index];
            const ViewUndoRecord *b = &snapshot->undo_records.items[index];
            bool is_equal = a->undo_group == b->undo_group && a->first_selection == b->first_selection &&
                            a->selection_count == b->selection_count && a->main_selection_index == b->main_selection_index &&
                            a->selection_count_after == b->selection_count_after &&
                            a->main_selection_index_after == b->main_selection_index_after;
            CHECK(is_equal);
            if (!is_equal) break;
        }
    }
    CHECK(view->undo_selections.count == snapshot->undo_selections.count);
    CHECK(view->undo_selections.count != snapshot->undo_selections.count ||
          view_snapshot_selections_equal(view->undo_selections.items, snapshot->undo_selections.items,
                                         view->undo_selections.count));
    CHECK(view->pointer_anchor_start_offset == saved->pointer_anchor_start_offset);
    CHECK(view->pointer_anchor_end_offset == saved->pointer_anchor_end_offset);
    CHECK(view->pointer_press_count == saved->pointer_press_count);
    CHECK(view->scratch.used_size == 0);
    CHECK(document->size == snapshot->document_size && document->newline_count == snapshot->document_newline_count);
    CHECK(document->change_sequence == snapshot->document_change_sequence);
    CHECK(document->state_id == snapshot->document_state_id && document->next_state_id == snapshot->document_next_state_id);
    CHECK(document->piece_count == snapshot->document_piece_count);
    CHECK(document->undo_records.count == snapshot->document_undo_record_count);
    CHECK(document->applied_undo_record_count == snapshot->document_applied_undo_record_count);
    CHECK(document->is_undo_unfinished == snapshot->is_undo_unfinished);
    CHECK(document->is_redo_unfinished == snapshot->is_redo_unfinished);
}

struct Fixture {
    Arena arena;
    Document document;
    Document base_document;
    Array<DiffHunk> hunks;
    uint64_t hunks_change_sequence;
    View view;
    Model model;
    Layout layout;
    ViewOptions options;
    Array<uint8_t> text; // for building texts
    Array<uint8_t> read_text;
    Array<Selection> saved_selections;
    // A second view of the document and what its selections must be.
    View second_view;
    Array<Selection> second_selections;
    uint32_t second_main_selection_index;
    // Taken before each call of the view, and compared when the call is Refused. A test with a long
    // history, where taking it costs too much, turns it off.
    ViewSnapshot snapshot;
    bool is_snapshot_off;
    // How long the view took for the last command fixture_execute gave it.
    uint64_t view_nanoseconds;
    uint64_t seed;
    uint64_t round;
    // What the test did last, for the report of a failure.
    const char *action;
    uint32_t action_command;
    uint64_t action_argument;
};

inline void fixture_create(Fixture *fixture) {
    *fixture = {};
    fixture->arena = arena_create(MODEL_TEXT_SIZE_LIMIT * 2);
    fixture->hunks = array_create<DiffHunk>(1 << 16);
    fixture->text = array_create<uint8_t>(MODEL_TEXT_SIZE_LIMIT);
    fixture->read_text = array_create<uint8_t>(MODEL_TEXT_SIZE_LIMIT);
    fixture->saved_selections = array_create<Selection>(MODEL_SELECTION_LIMIT);
    fixture->second_selections = array_create<Selection>(MODEL_SELECTION_LIMIT);
    view_snapshot_create(&fixture->snapshot);
    model_create(&fixture->model);
}

inline void fixture_close(Fixture *fixture) {
    view_destroy(&fixture->view);
    view_destroy(&fixture->second_view);
    document_destroy(&fixture->document);
    document_destroy(&fixture->base_document);
    array_clear(&fixture->hunks);
    arena_rewind(&fixture->arena, 0);
}

inline void fixture_destroy(Fixture *fixture) {
    fixture_close(fixture);
    arena_destroy(&fixture->arena);
    array_destroy(&fixture->hunks);
    array_destroy(&fixture->text);
    array_destroy(&fixture->read_text);
    array_destroy(&fixture->saved_selections);
    array_destroy(&fixture->second_selections);
    view_snapshot_destroy(&fixture->snapshot);
    model_destroy(&fixture->model);
    *fixture = {};
}

inline String fixture_copy_text(Fixture *fixture, String text) {
    // Allocated at its exact size, so that a guarded run faults on a read past the document.
    uint8_t *bytes = arena_allocate(&fixture->arena, text.size, 1);
    ASSERT(bytes != nullptr || text.size == 0);
    if (text.size > 0) memcpy(bytes, text.data, text.size);
    return {bytes, text.size};
}

// Opens `text` as the document, with a new view and soft wrap off.
inline void fixture_open(Fixture *fixture, String text) {
    fixture_close(fixture);
    ASSERT(document_create(&fixture->document, fixture_copy_text(fixture, text), 0, nullptr));
    view_create(&fixture->view);
    model_set_text(&fixture->model, text);
    arena_rewind(&fixture->model.history_arena, 0);
    array_clear(&fixture->model.history);
    fixture->model.applied_history_count = 0;
    fixture->model.last_edit_kind = ViewEditKind::None;
    fixture->model.group_edit_count = 0;
    array_clear(&fixture->model.selections);
    array_append(&fixture->model.selections);
    fixture->model.main_selection_index = 0;
    fixture->layout = {};
    fixture->layout.document = &fixture->document;
    fixture->layout.tab_width = 4;
    fixture->options = {};
    fixture->options.indent_width = 4;
    fixture->options.should_indent_with_spaces = true;
    fixture->options.line_terminator = string_literal("\n");
    fixture->options.line_comment_prefix = string_literal("//");
    fixture->options.indent_increasing_characters = string_literal("{[(");
    fixture->hunks_change_sequence = fixture->document.change_sequence;
    fixture->is_snapshot_off = false;
}

inline void fixture_print_selections(const char *name, const Selection *selections, uint64_t count, uint32_t main_index) {
    printf("    %s (main %u):", name, main_index);
    for (uint64_t index = 0; index < count && index < 12; index += 1) {
        printf(" [%llu,%llu%s%s]", (unsigned long long)selections[index].anchor_offset,
               (unsigned long long)selections[index].caret_offset, selections[index].is_caret_at_row_end ? " end" : "",
               selections[index].has_preferred_cell ? " cell" : "");
    }
    printf("%s\n", count > 12 ? " ..." : "");
}

// Compares the document and the view with the model and checks what must always hold of a view.
// Returns false when anything differed.
inline bool fixture_check(Fixture *fixture) {
    uint64_t failure_count_before = test_failure_count;
    Model *model = &fixture->model;
    const View *view = &fixture->view;
    CHECK(fixture->document.size == model->text.count);
    if (fixture->document.size == model->text.count) {
        array_clear(&fixture->read_text);
        uint8_t *bytes = array_append(&fixture->read_text, model->text.count);
        ASSERT(bytes != nullptr);
        document_read(&fixture->document, 0, bytes, model->text.count);
        CHECK(model->text.count == 0 || memcmp(bytes, model->text.items, model->text.count) == 0);
    }
    CHECK(view->followed_change_sequence == fixture->document.change_sequence);
    CHECK(view->scratch.used_size == 0);
    CHECK(view->selections.count >= 1 && view->selections.count <= VIEW_SELECTION_LIMIT);
    CHECK(view->main_selection_index < view->selections.count);
    model_build_boundaries(model);
    for (uint64_t index = 0; index < view->selections.count && test_failure_count == failure_count_before; index += 1) {
        const Selection *selection = &view->selections.items[index];
        CHECK(selection->anchor_offset <= fixture->document.size && selection->caret_offset <= fixture->document.size);
        CHECK(model_is_boundary(model, selection->anchor_offset));
        CHECK(model_is_boundary(model, selection->caret_offset));
        if (index > 0) CHECK(model_selection_start(selection) > model_selection_end(&selection[-1]));
    }
    CHECK(view->selections.count == model->selections.count);
    CHECK(view->main_selection_index == model->main_selection_index);
    if (view->selections.count == model->selections.count) {
        for (uint64_t index = 0; index < view->selections.count; index += 1) {
            bool is_equal = model_selections_equal(&view->selections.items[index], &model->selections.items[index]);
            CHECK(is_equal);
            if (!is_equal) break;
        }
    }
    if (test_failure_count == failure_count_before) return true;
    printf("  seed %llu round %llu: %s %u (%llu)\n", (unsigned long long)fixture->seed, (unsigned long long)fixture->round,
           fixture->action != nullptr ? fixture->action : "", fixture->action_command,
           (unsigned long long)fixture->action_argument);
    fixture_print_selections("view ", view->selections.items, view->selections.count, view->main_selection_index);
    fixture_print_selections("model", model->selections.items, model->selections.count, model->main_selection_index);
    return false;
}

// Carries the hunks across the changes of the document, as the application does.
inline void fixture_follow_hunks(Fixture *fixture) {
    const DocumentChange *changes = nullptr;
    uint64_t change_count = 0;
    if (document_changes_since(&fixture->document, fixture->hunks_change_sequence, &changes, &change_count)) {
        for (uint64_t index = 0; index < change_count; index += 1) {
            if (!diff_hunks_apply_change(&fixture->hunks, changes[index].first_line, changes[index].removed_newline_count,
                                         changes[index].inserted_newline_count)) {
                array_clear(&fixture->hunks);
                break;
            }
        }
    } else {
        array_clear(&fixture->hunks);
    }
    fixture->hunks_change_sequence = fixture->document.change_sequence;
    fixture->layout.hunks = fixture->hunks.items;
    fixture->layout.hunk_count = (uint32_t)fixture->hunks.count;
}

// A base document with hunks that fit the document: random runs of equal lines between hunks of up
// to three lines on either side.
inline void fixture_create_random_base(Fixture *fixture, uint64_t *random_state) {
    uint64_t document_line_count = fixture->document.newline_count + 1;
    uint64_t document_line = 0;
    uint64_t base_line = 0;
    array_clear(&fixture->hunks);
    for (;;) {
        uint64_t equal_line_count = random_below(random_state, 4) + (fixture->hunks.count > 0 ? 1 : 0);
        if (document_line + equal_line_count > document_line_count) break;
        document_line += equal_line_count;
        base_line += equal_line_count;
        DiffHunk hunk = {};
        hunk.base_first_line = base_line;
        hunk.base_line_count = random_below(random_state, 4);
        hunk.document_first_line = document_line;
        hunk.document_line_count = minimum(random_below(random_state, 4), document_line_count - document_line);
        if (hunk.base_line_count == 0 && hunk.document_line_count == 0) hunk.base_line_count = 1;
        *array_append(&fixture->hunks) = hunk;
        document_line += hunk.document_line_count;
        base_line += hunk.base_line_count;
    }
    base_line += document_line_count - document_line;
    array_clear(&fixture->read_text);
    for (uint64_t line = 0; line < base_line; line += 1) {
        if (line > 0) text_append(&fixture->read_text, random_below(random_state, 4) == 0 ? "\r\n" : "\n");
        text_append_random(&fixture->read_text, random_state, random_below(random_state, 12), true);
        if (random_below(random_state, 40) == 0) {
            while (fixture->read_text.count % SEGMENT_STRIDE < SEGMENT_STRIDE - 20)
                text_append(&fixture->read_text, "ghost ");
        }
    }
    String base_text = fixture_copy_text(fixture, {fixture->read_text.items, fixture->read_text.count});
    ASSERT(document_create(&fixture->base_document, base_text, 0, nullptr));
    fixture->layout.base_document = &fixture->base_document;
    fixture->layout.hunks = fixture->hunks.items;
    fixture->layout.hunk_count = (uint32_t)fixture->hunks.count;
}

inline void fixture_set_random_layout(Fixture *fixture, uint64_t *random_state) {
    static const uint32_t wrap_cell_counts[] = {0, 0, 0, 16, 17, 24, 60};
    static const uint32_t tab_widths[] = {1, 2, 4, 4, 8};
    fixture->layout.wrap_cell_count = wrap_cell_counts[random_below(random_state, 7)];
    fixture->layout.tab_width = tab_widths[random_below(random_state, 5)];
    if (random_below(random_state, 3) == 0) {
        fixture_create_random_base(fixture, random_state);
        fixture->layout.should_show_ghost_rows = random_below(random_state, 5) != 0;
    }
    fixture->options.indent_width = (uint32_t)random_below(random_state, 5) + (random_below(random_state, 8) == 0 ? 0 : 1);
    fixture->options.should_indent_with_spaces = random_below(random_state, 3) != 0;
    fixture->options.line_terminator = random_below(random_state, 4) == 0 ? string_literal("\r\n") : string_literal("\n");
    if (random_below(random_state, 8) == 0) fixture->options.line_comment_prefix = string_literal("#");
    if (random_below(random_state, 16) == 0) fixture->options.line_comment_prefix = {};
}

// Opens a random text: usually a few short lines, sometimes nothing, sometimes a line of several segments.
inline void fixture_open_random(Fixture *fixture, uint64_t *random_state) {
    array_clear(&fixture->text);
    uint64_t kind = random_below(random_state, 24);
    uint64_t atom_count = kind == 0 ? 0 : (kind == 1 ? 2 : random_below(random_state, 150));
    text_append_random(&fixture->text, random_state, atom_count, false);
    if (kind >= 21) {
        uint64_t long_line_size = SEGMENT_STRIDE - 30 + random_below(random_state, 60);
        if (kind == 23) long_line_size += SEGMENT_STRIDE + random_below(random_state, SEGMENT_STRIDE);
        uint64_t target_size = fixture->text.count + long_line_size;
        while (fixture->text.count < target_size) text_append_random_atom(&fixture->text, random_state, true);
        text_append_random(&fixture->text, random_state, random_below(random_state, 40), false);
    }
    fixture_open(fixture, {fixture->text.items, fixture->text.count});
    fixture_set_random_layout(fixture, random_state);
}

inline ViewResult model_execute_command(Fixture *fixture, ViewCommand command, bool should_extend_selection,
                                        uint32_t page_row_count) {
    Model *model = &fixture->model;
    model_build_boundaries(model);
    if (command == ViewCommand::Undo || command == ViewCommand::Redo) {
        return model_undo(model, command == ViewCommand::Redo, true);
    }
    if (model_is_movement(command)) {
        model->last_edit_kind = ViewEditKind::None;
        return model_move_carets(model, &fixture->layout, command, should_extend_selection, page_row_count,
                                 &fixture->saved_selections);
    }
    if (command >= ViewCommand::SelectAll && command <= ViewCommand::KeepMainSelection) {
        ViewResult result = model_change_selections(model, &fixture->layout, command, &fixture->saved_selections);
        if (result != ViewResult::Refused) model->last_edit_kind = ViewEditKind::None;
        return result;
    }
    model_history_begin(model);
    model_drop_preferred_cells(model);
    ViewResult result = ViewResult::NothingToDo;
    ViewEditKind kind = ViewEditKind::Other;
    if (command >= ViewCommand::DeleteLeft && command <= ViewCommand::DeleteToLineEnd) {
        if (command == ViewCommand::DeleteLeft) kind = ViewEditKind::DeletingLeft;
        if (command == ViewCommand::DeleteRight) kind = ViewEditKind::DeletingRight;
        result = model_delete(model, &fixture->layout, command);
    } else if (command == ViewCommand::InsertLineTerminator) {
        result = model_insert_line_terminator(model, &fixture->options);
    } else if (command == ViewCommand::Indent || command == ViewCommand::Outdent ||
               command == ViewCommand::ToggleLineComment) {
        result = model_change_line_starts(model, &fixture->layout, &fixture->options, command);
    } else if (command == ViewCommand::MoveLinesUp || command == ViewCommand::MoveLinesDown ||
               command == ViewCommand::DuplicateLines) {
        model_save_selections(model);
        result = model_move_lines(model, &fixture->options, command);
        if (result == ViewResult::NothingToDo) model_restore_selections(model);
    }
    model_history_end(model, kind);
    return result;
}

inline ViewResult model_type_text(Fixture *fixture, String text) {
    Model *model = &fixture->model;
    model_history_begin(model);
    ViewResult result = model_insert_text(model, &fixture->options, text);
    model_history_end(model, text.size > 0 ? ViewEditKind::Typing : ViewEditKind::Other);
    return result;
}

inline ViewResult model_paste(Fixture *fixture, String text) {
    Model *model = &fixture->model;
    model_history_begin(model);
    ViewResult result = model_paste_text(model, &fixture->options, text);
    model_history_end(model, ViewEditKind::Other);
    return result;
}

// What the randomized tests do to a fixture: each runs the model first and then the view, and
// compares what they return.
inline ViewResult fixture_execute(Fixture *fixture, ViewCommand command, bool should_extend_selection,
                                  uint32_t page_row_count) {
    fixture->action = should_extend_selection ? "extending command" : "command";
    fixture->action_command = (uint32_t)command;
    fixture->action_argument = page_row_count;
    ViewResult expected = model_execute_command(fixture, command, should_extend_selection, page_row_count);
    if (!fixture->is_snapshot_off) view_snapshot_take(&fixture->snapshot, &fixture->view, &fixture->document);
    uint64_t start_nanoseconds = test_thread_time_nanoseconds();
    ViewResult result = view_execute_command(&fixture->view, &fixture->document, &fixture->layout, &fixture->options,
                                             command, should_extend_selection, page_row_count);
    fixture->view_nanoseconds = test_thread_time_nanoseconds() - start_nanoseconds;
    if (result == ViewResult::Refused && !fixture->is_snapshot_off)
        view_snapshot_check(&fixture->snapshot, &fixture->view, &fixture->document);
    fixture_follow_hunks(fixture);
    CHECK(result == expected);
    if (result != expected) {
        printf("  command %u extend %u: result %u, expected %u\n", (uint32_t)command, (uint32_t)should_extend_selection,
               (uint32_t)result, (uint32_t)expected);
    }
    return result;
}

inline void fixture_add_random_selection(Fixture *fixture, uint64_t *random_state) {
    uint64_t size = fixture->document.size;
    fixture->action = "selection";
    uint64_t start_offset = random_below(random_state, size + 2);
    uint64_t end_offset = start_offset;
    if (random_below(random_state, 3) == 0) end_offset = start_offset + random_below(random_state, 12);
    if (random_below(random_state, 8) == 0) end_offset = random_below(random_state, size + 2);
    if (random_below(random_state, 10) == 0) {
        model_select_range(&fixture->model, start_offset, end_offset);
        view_select_range(&fixture->view, &fixture->document, start_offset, end_offset);
        return;
    }
    ViewResult expected = model_add_selection(&fixture->model, start_offset, end_offset);
    if (!fixture->is_snapshot_off) view_snapshot_take(&fixture->snapshot, &fixture->view, &fixture->document);
    ViewResult result = view_add_selection(&fixture->view, &fixture->document, start_offset, end_offset);
    if (result == ViewResult::Refused && !fixture->is_snapshot_off)
        view_snapshot_check(&fixture->snapshot, &fixture->view, &fixture->document);
    CHECK(result == expected);
}

inline const char *const TYPED_TEXTS[] = {
    "a",
    "b",
    " ",
    "\t",
    "\n",
    "\r\n",
    "(",
    ")",
    "}",
    "word",
    "\xCC\x81",
    "\xE6\xBC\xA2",
    "\xF0\x9F\x87\xA9",
    "\xE2\x80\x8D",
    "\xF0\x9F\x91\xA9",
    "\xFF",
    "\xE6",
    "",
    "two words",
    "line\nline",
    "\r",
};

inline ViewResult fixture_insert_text(Fixture *fixture, String text) {
    fixture->action = "insert text";
    fixture->action_argument = text.size;
    ViewResult expected = model_type_text(fixture, text);
    if (!fixture->is_snapshot_off) view_snapshot_take(&fixture->snapshot, &fixture->view, &fixture->document);
    ViewResult result = view_insert_text(&fixture->view, &fixture->document, &fixture->options, text);
    if (result == ViewResult::Refused && !fixture->is_snapshot_off)
        view_snapshot_check(&fixture->snapshot, &fixture->view, &fixture->document);
    fixture_follow_hunks(fixture);
    CHECK(result == expected);
    return result;
}

inline void fixture_insert_random_text(Fixture *fixture, uint64_t *random_state) {
    constexpr uint64_t TEXT_COUNT = sizeof(TYPED_TEXTS) / sizeof(TYPED_TEXTS[0]);
    fixture_insert_text(fixture, string_from_c_string(TYPED_TEXTS[random_below(random_state, TEXT_COUNT)]));
}

inline const char *const PASTED_TEXTS[] = {
    "",
    "one",
    "one\ntwo",
    "one\r\ntwo\n",
    "\n",
    "\r\n\r\n",
    "a\rb\r\nc",
    "1\n2\n3",
    "1\n2\n3\n",
    "x\r\r\ny\n\rz",
    "\r",
    "a\n\nb\n\xE6\xBC\xA2\n\xCC\x81",
    "  indented\n\ttabbed\r\n",
};

inline void fixture_paste_random_text(Fixture *fixture, uint64_t *random_state) {
    constexpr uint64_t TEXT_COUNT = sizeof(PASTED_TEXTS) / sizeof(PASTED_TEXTS[0]);
    String text = string_from_c_string(PASTED_TEXTS[random_below(random_state, TEXT_COUNT)]);
    fixture->action = "paste";
    fixture->action_argument = text.size;
    ViewResult expected = model_paste(fixture, text);
    uint64_t used_size = fixture->arena.used_size;
    if (!fixture->is_snapshot_off) view_snapshot_take(&fixture->snapshot, &fixture->view, &fixture->document);
    ViewResult result = view_paste_text(&fixture->view, &fixture->document, &fixture->options, text, &fixture->arena);
    if (result == ViewResult::Refused && !fixture->is_snapshot_off)
        view_snapshot_check(&fixture->snapshot, &fixture->view, &fixture->document);
    fixture_follow_hunks(fixture);
    CHECK(result == expected);
    CHECK(fixture->arena.used_size == used_size);
}

inline void fixture_check_copy(Fixture *fixture) {
    fixture->action = "copy";
    String expected = model_copy_text(&fixture->model, &fixture->options);
    uint64_t used_size = fixture->arena.used_size;
    String text = {};
    CHECK(view_copy_text(&fixture->view, &fixture->document, &fixture->options, &fixture->arena, &text));
    CHECK(string_equals(text, expected));
    arena_rewind(&fixture->arena, used_size);
    // An arena that is one byte too small leaves the copy out and stays as it was.
    if (expected.size > 0 && expected.size <= 4096) {
        Arena small_arena = arena_create(4096);
        ASSERT(arena_allocate(&small_arena, small_arena.reserved_size - expected.size + 1, 1) != nullptr);
        uint64_t small_used_size = small_arena.used_size;
        CHECK(!view_copy_text(&fixture->view, &fixture->document, &fixture->options, &small_arena, &text));
        CHECK(small_arena.used_size == small_used_size && text.size == 0);
        arena_destroy(&small_arena);
    }
}

// How many seeds or rounds a test runs: fewer in the build that is not optimized, and far fewer
// when every allocation is its own guarded block.
inline uint64_t scaled_count(uint64_t count) {
    if (memory_is_guarded()) return maximum<uint64_t>(count / 16, 1);
    return IS_OPTIMIZED_BUILD ? count : maximum<uint64_t>(count / 8, 1);
}

// Every row of a layout in the order it is shown: the oracle for what is above and below a row.
inline void model_list_rows(Array<Row> *rows, const Layout *layout) {
    static RowIterator iterator;
    array_clear(rows);
    row_iterator_set(&iterator, layout, {0, 0, 0, false});
    while (row_iterator_previous(&iterator)) {}
    do {
        Row *row = array_append(rows);
        ASSERT(row != nullptr);
        *row = iterator.row;
    } while (row_iterator_next(&iterator));
}

inline bool model_row_positions_equal(RowPosition a, RowPosition b) {
    return a.line == b.line && a.segment == b.segment && a.row == b.row && a.is_ghost == b.is_ghost;
}

inline uint64_t model_row_index(const Array<Row> *rows, RowPosition position) {
    for (uint64_t index = 0; index < rows->count; index += 1) {
        if (model_row_positions_equal(rows->items[index].position, position)) return index;
    }
    CHECK(false);
    return 0;
}

// Prints how long the test function that just returned took, when CX_TEST_TIMES is set.
inline void test_print_time(const char *test_name, uint64_t *start_nanoseconds) {
    uint64_t now_nanoseconds = time_now_nanoseconds();
    if (getenv("CX_TEST_TIMES") != nullptr) {
        printf("  %-44s %8.2f s\n", test_name, (double)(now_nanoseconds - *start_nanoseconds) / 1e9);
    }
    *start_nanoseconds = now_nanoseconds;
}
