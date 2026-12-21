#include "view/view_internal.h"

// What the pointer points at: where a caret goes, and the start of the cluster under the pointer,
// which is the last cluster of the row when the pointer is behind the row's end.
struct PointerPlace {
    CaretPlace caret;
    uint64_t cluster_start_offset;
    uint64_t line;
};

static PointerPlace view_pointer_place(const Layout *layout, RowPosition row_position, float cell) {
    const Document *document = layout->document;
    RowIterator iterator;
    row_iterator_set(&iterator, layout, row_position);
    if (iterator.row.position.is_ghost) {
        uint64_t line = view_document_line_below_ghost_row(layout, &iterator.row);
        // Below the lines removed at the end of the document there is no row; the last one stands in.
        RowPosition position = line <= document->newline_count ? RowPosition{line, 0, 0, false}
                                                               : layout_row_at_offset(layout, document->size, false);
        row_iterator_set(&iterator, layout, position);
    }
    const Row *row = &iterator.row;
    uint8_t buffer[SEGMENT_SIZE_LIMIT];
    String text = layout_row_text(layout, row, buffer);
    PointerPlace place = {};
    place.caret = {row->start_offset + layout_offset_at_cell(layout, text, cell), false};
    place.caret.is_at_row_end = place.caret.offset == row->end_offset && !row->is_line_end;
    place.line = row->position.line;

    uint32_t offset = 0;
    uint32_t cluster_cell = 0;
    while (offset < text.size) {
        Cluster cluster = cluster_next(text.data + offset, text.size - offset);
        cluster_cell += layout_cluster_cell_count(layout, cluster, cluster_cell);
        // Also false for a NaN, which counts as cell 0.
        if (!(cell >= (float)cluster_cell) || offset + cluster.size >= text.size) break;
        offset += cluster.size;
    }
    place.cluster_start_offset = row->start_offset + offset;
    return place;
}

// The bytes a press with `press_count` at `place` selects.
static void view_pointer_range(const Document *document, const PointerPlace *place, uint8_t press_count,
                               uint64_t *start_offset, uint64_t *end_offset) {
    *start_offset = place->caret.offset;
    *end_offset = place->caret.offset;
    if (press_count == 2) view_word_range(document, place->cluster_start_offset, start_offset, end_offset);
    if (press_count >= 3) {
        LineRange line_range = document_line_range(document, place->line);
        *start_offset = line_range.start_offset;
        *end_offset = line_range.end_offset;
    }
}

// Replaces the main selection, or adds `selection` as the main one when `should_add`. Selections it
// overlaps or touches are removed, so that it is exactly what the pointer selected. False, with
// nothing changed, when it would be one selection more than VIEW_SELECTION_LIMIT. O(selections).
static bool view_set_main_selection(View *view, Selection selection, bool should_add) {
    Selection *selections = view->selections.items;
    uint64_t count = view->selections.count;
    uint64_t start_offset = selection_start_offset(&selection);
    uint64_t end_offset = selection_end_offset(&selection);
    uint64_t kept_count = 0;
    for (uint64_t index = 0; index < count; index += 1) {
        bool is_replaced = !should_add && index == view->main_selection_index;
        bool is_covered = selection_start_offset(&selections[index]) <= end_offset &&
                          selection_end_offset(&selections[index]) >= start_offset;
        if (!is_replaced && !is_covered) kept_count += 1;
    }
    if (kept_count == VIEW_SELECTION_LIMIT) return false;
    uint64_t main_selection_index = view->main_selection_index;
    uint64_t write_index = 0;
    uint64_t insert_index = 0;
    for (uint64_t index = 0; index < count; index += 1) {
        bool is_replaced = !should_add && index == main_selection_index;
        bool is_covered = selection_start_offset(&selections[index]) <= end_offset &&
                          selection_end_offset(&selections[index]) >= start_offset;
        if (is_replaced || is_covered) continue;
        selections[write_index] = selections[index];
        write_index += 1;
        if (selection_start_offset(&selections[index]) < start_offset) insert_index = write_index;
    }
    view->selections.count = kept_count;
    array_append(&view->selections);
    selections = view->selections.items;
    memmove(&selections[insert_index + 1], &selections[insert_index], (kept_count - insert_index) * sizeof(Selection));
    selections[insert_index] = selection;
    view->main_selection_index = (uint32_t)insert_index;
    return true;
}

// The selection that reaches from the bytes the press selected to the bytes the pointer now selects.
static Selection view_pointer_selection(const View *view, const PointerPlace *place, uint64_t start_offset,
                                        uint64_t end_offset) {
    uint64_t anchor_start_offset = view->pointer_anchor_start_offset;
    uint64_t anchor_end_offset = view->pointer_anchor_end_offset;
    Selection selection = {};
    if (start_offset < anchor_start_offset) {
        selection.anchor_offset = maximum(anchor_end_offset, end_offset);
        selection.caret_offset = start_offset;
    } else {
        selection.anchor_offset = anchor_start_offset;
        selection.caret_offset = maximum(anchor_end_offset, end_offset);
    }
    selection.is_caret_at_row_end = place->caret.is_at_row_end && selection.caret_offset == place->caret.offset;
    return selection;
}

void view_press_pointer(View *view, const Document *document, const Layout *layout, RowPosition row, float cell,
                        uint8_t press_count, bool should_extend_selection, bool should_add_selection) {
    view_follow_document(view, document);
    press_count = clamp<uint8_t>(press_count, 1, 3);
    PointerPlace place = view_pointer_place(layout, row, cell);
    uint64_t start_offset = 0;
    uint64_t end_offset = 0;
    view_pointer_range(document, &place, press_count, &start_offset, &end_offset);
    uint64_t saved_anchor_start_offset = view->pointer_anchor_start_offset;
    uint64_t saved_anchor_end_offset = view->pointer_anchor_end_offset;
    if (should_extend_selection) {
        view->pointer_anchor_start_offset = view->selections.items[view->main_selection_index].anchor_offset;
        view->pointer_anchor_end_offset = view->pointer_anchor_start_offset;
    } else {
        view->pointer_anchor_start_offset = start_offset;
        view->pointer_anchor_end_offset = end_offset;
    }
    Selection selection = view_pointer_selection(view, &place, start_offset, end_offset);
    if (!should_extend_selection && !should_add_selection) view->selections.count = 0;
    if (view_set_main_selection(view, selection, !should_extend_selection)) {
        view->pointer_press_count = press_count;
        view->last_edit_kind = ViewEditKind::None;
        view_drop_preferred_cells(view);
    } else {
        view->pointer_anchor_start_offset = saved_anchor_start_offset;
        view->pointer_anchor_end_offset = saved_anchor_end_offset;
        view->pointer_press_count = 0;
    }
}

void view_move_pointer(View *view, const Document *document, const Layout *layout, RowPosition row, float cell) {
    view_follow_document(view, document);
    if (view->pointer_press_count == 0) return;
    view->last_edit_kind = ViewEditKind::None;
    view_drop_preferred_cells(view);
    PointerPlace place = view_pointer_place(layout, row, cell);
    uint64_t start_offset = 0;
    uint64_t end_offset = 0;
    view_pointer_range(document, &place, view->pointer_press_count, &start_offset, &end_offset);
    view_set_main_selection(view, view_pointer_selection(view, &place, start_offset, end_offset), false);
}
