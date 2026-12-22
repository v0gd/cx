#include "view/view_internal.h"

// Positions `iterator` on the ghost row that shows `offset` of the base document; false when that
// row is not shown.
static bool row_iterator_set_at_ghost_offset(RowIterator *iterator, const Layout *layout, uint64_t offset) {
    const Document *base_document = layout->base_document;
    if (base_document == nullptr || !layout->should_show_ghost_rows) return false;
    offset = minimum(offset, base_document->size);
    uint64_t line = document_line_at_offset(base_document, offset);
    if (layout_hunk_at_base_line(layout, line) == INVALID_INDEX) return false;
    LineRange line_range = document_line_range(base_document, line);
    offset = minimum(offset, line_range.content_end_offset);
    uint32_t segment =
        (uint32_t)minimum<uint64_t>((offset - line_range.start_offset) / SEGMENT_STRIDE, LINE_SEGMENT_LIMIT - 1);
    row_iterator_set(iterator, layout, {line, segment, 0, true});
    // A segment starts up to three bytes before its nominal start, so the offset may lie in the next one.
    uint64_t segment_end_offset =
        iterator->segment_start_offset + iterator->segment_row_offsets[iterator->segment_row_count];
    if (offset >= segment_end_offset && iterator->row.position.segment + 1 < iterator->segment_count) {
        row_iterator_set(iterator, layout, {line, iterator->row.position.segment + 1, 0, true});
    }
    uint32_t offset_in_segment = (uint32_t)(offset - minimum(offset, iterator->segment_start_offset));
    uint32_t low = 0;
    uint32_t high = iterator->segment_row_count;
    while (high - low > 1) {
        uint32_t middle = low + (high - low) / 2;
        if (iterator->segment_row_offsets[middle] <= offset_in_segment) {
            low = middle;
        } else {
            high = middle;
        }
    }
    if (low > 0) row_iterator_set(iterator, layout, {line, iterator->row.position.segment, low, true});
    return true;
}

void view_top_row_iterator(const View *view, const Layout *layout, RowIterator *iterator) {
    if (view->scroll.is_top_ghost && row_iterator_set_at_ghost_offset(iterator, layout, view->scroll.top_ghost_offset))
        return;
    row_iterator_set_at_offset(iterator, layout, view->scroll.top_offset, false);
}

RowPosition view_top_row(const View *view, const Layout *layout) {
    RowIterator iterator;
    view_top_row_iterator(view, layout, &iterator);
    return iterator.row.position;
}

uint64_t view_document_line_below_ghost_row(const Layout *layout, const Row *row) {
    uint32_t hunk_index = layout_hunk_at_base_line(layout, row->position.line);
    return hunk_index != INVALID_INDEX ? layout->hunks[hunk_index].document_first_line
                                       : document_line_count(layout->document);
}

static void view_set_top_row(View *view, const Layout *layout, const Row *row, float top_row_fraction) {
    const Document *document = layout->document;
    view->scroll.is_top_ghost = row->position.is_ghost;
    view->scroll.top_ghost_offset = row->position.is_ghost ? row->start_offset : 0;
    view->scroll.top_offset = row->start_offset;
    if (row->position.is_ghost) {
        uint64_t line = view_document_line_below_ghost_row(layout, row);
        view->scroll.top_offset =
            line <= document->newline_count ? document_line_range(document, line).start_offset : document->size;
    }
    view->scroll.top_row_fraction = top_row_fraction;
}

// Moves `iterator` by up to `row_count` rows; returns how many it could move. It stops where
// `work` is exhausted by the segments it had to lay out.
static uint32_t row_iterator_move_rows(RowIterator *iterator, bool is_down, uint32_t row_count, ViewWork *work) {
    uint32_t moved_count = 0;
    while (moved_count < row_count && !work->is_exhausted) {
        uint64_t segment_start_offset = iterator->segment_start_offset;
        bool is_ghost = iterator->row.position.is_ghost;
        if (!(is_down ? row_iterator_next(iterator) : row_iterator_previous(iterator))) break;
        if (iterator->segment_start_offset != segment_start_offset || iterator->row.position.is_ghost != is_ghost) {
            view_work_spend_segment(work, iterator);
        }
        moved_count += 1;
    }
    return moved_count;
}

// Takes the top row back to where the last row stands in the middle of the viewport when it is
// further down. `iterator` stands on the top row.
static void view_limit_scroll(View *view, const Layout *layout, RowIterator *iterator, uint32_t viewport_row_count) {
    uint32_t middle_row = clamp<uint32_t>(viewport_row_count, 1, VIEW_ROW_COUNT_LIMIT) / 2;
    const Row *row = &iterator->row;
    uint64_t line = row->position.is_ghost ? view_document_line_below_ghost_row(layout, row) : row->position.line;
    // Every line has a row, so with enough lines below there is nothing to count.
    if (line + middle_row < layout->document->newline_count) return;
    ViewWork work = {VIEW_SCROLL_WORK_LIMIT, false};
    uint32_t row_count_below = row_iterator_move_rows(iterator, true, middle_row + 1, &work);
    if (row_count_below > middle_row || work.is_exhausted) return;
    if (row_count_below == middle_row && view->scroll.top_row_fraction == 0.0f) return;
    work = {VIEW_SCROLL_WORK_LIMIT, false};
    row_iterator_move_rows(iterator, false, middle_row, &work);
    view_set_top_row(view, layout, &iterator->row, 0.0f);
}

void view_scroll_rows(View *view, const Layout *layout, double row_delta, uint32_t viewport_row_count) {
    // Also true for a NaN.
    if (!(row_delta >= -(double)VIEW_ROW_COUNT_LIMIT)) row_delta = row_delta < 0.0 ? -(double)VIEW_ROW_COUNT_LIMIT : 0.0;
    if (row_delta > (double)VIEW_ROW_COUNT_LIMIT) row_delta = (double)VIEW_ROW_COUNT_LIMIT;
    RowIterator iterator;
    view_top_row_iterator(view, layout, &iterator);
    float fraction_before = view->scroll.top_row_fraction;
    // Also true for a NaN.
    if (!(fraction_before >= 0.0f && fraction_before < 1.0f)) fraction_before = 0.0f;
    double position = (double)fraction_before + row_delta;
    int64_t whole_row_count = (int64_t)position;
    if ((double)whole_row_count > position) whole_row_count -= 1;
    float top_row_fraction = (float)(position - (double)whole_row_count);
    if (top_row_fraction >= 1.0f) {
        whole_row_count += 1;
        top_row_fraction = 0.0f;
    }
    bool is_down = whole_row_count > 0;
    uint32_t wanted_row_count = (uint32_t)(is_down ? whole_row_count : -whole_row_count);
    ViewWork work = {VIEW_SCROLL_WORK_LIMIT, false};
    if (row_iterator_move_rows(&iterator, is_down, wanted_row_count, &work) < wanted_row_count) top_row_fraction = 0.0f;
    view_set_top_row(view, layout, &iterator.row, top_row_fraction);
    view_limit_scroll(view, layout, &iterator, viewport_row_count);
}

void view_scroll_by(View *view, const Layout *layout, float row_delta, float cell_delta, uint32_t viewport_row_count,
                    uint32_t viewport_cell_count) {
    (void)viewport_cell_count;
    view_follow_document(view, layout->document);
    view_scroll_rows(view, layout, (double)row_delta, viewport_row_count);
    float first_cell = view->scroll.first_cell + cell_delta;
    // Also true for a NaN.
    if (!(first_cell > 0.0f) || layout->wrap_cell_count != 0) first_cell = 0.0f;
    view->scroll.first_cell = minimum(first_cell, (float)VIEW_FIRST_CELL_LIMIT);
}

void view_scroll_to_fraction(View *view, const Layout *layout, double scroll_fraction, uint32_t viewport_row_count) {
    view_follow_document(view, layout->document);
    RowIterator iterator;
    row_iterator_set(&iterator, layout, layout_row_at_scroll_fraction(layout, scroll_fraction));
    view_set_top_row(view, layout, &iterator.row, 0.0f);
    view_limit_scroll(view, layout, &iterator, viewport_row_count);
    if (layout->wrap_cell_count != 0) view->scroll.first_cell = 0.0f;
}

void view_scroll_to_end(View *view, const Layout *layout, uint32_t viewport_row_count) {
    view_follow_document(view, layout->document);
    RowPosition last_position = {layout->document->newline_count, LINE_SEGMENT_LIMIT - 1, UINT32_MAX, false};
    if (layout->should_show_ghost_rows && layout->base_document != nullptr && layout->hunk_count > 0) {
        const DiffHunk *last_hunk = &layout->hunks[layout->hunk_count - 1];
        if (last_hunk->document_first_line > layout->document->newline_count && last_hunk->base_line_count > 0) {
            last_position.line = last_hunk->base_first_line + last_hunk->base_line_count - 1;
            last_position.is_ghost = true;
        }
    }
    RowIterator iterator;
    row_iterator_set(&iterator, layout, last_position);
    ViewWork work = {VIEW_SCROLL_WORK_LIMIT, false};
    row_iterator_move_rows(&iterator, false, clamp<uint32_t>(viewport_row_count, 1, VIEW_ROW_COUNT_LIMIT) / 2, &work);
    view_set_top_row(view, layout, &iterator.row, 0.0f);
    if (layout->wrap_cell_count != 0) view->scroll.first_cell = 0.0f;
}

void view_scroll_to_caret(View *view, const Layout *layout, uint32_t viewport_row_count, uint32_t viewport_cell_count) {
    view_follow_document(view, layout->document);
    uint32_t row_count = clamp<uint32_t>(viewport_row_count, 1, VIEW_ROW_COUNT_LIMIT);
    uint32_t margin = minimum(VIEW_CARET_MARGIN_ROW_COUNT, (row_count - 1) / 2);
    const Selection *selection = &view->selections.items[view->main_selection_index];
    RowIterator caret_iterator;
    row_iterator_set_at_offset(&caret_iterator, layout, selection->caret_offset, selection->is_caret_at_row_end);
    RowPosition caret_position = caret_iterator.row.position;
    RowIterator iterator;
    view_top_row_iterator(view, layout, &iterator);
    RowPosition top_position = iterator.row.position;
    bool is_caret_above =
        top_position.is_ghost
            ? caret_position.line < view_document_line_below_ghost_row(layout, &iterator.row)
            : (caret_position.line != top_position.line
                   ? caret_position.line < top_position.line
                   : (caret_position.segment != top_position.segment ? caret_position.segment < top_position.segment
                                                                     : caret_position.row < top_position.row));
    // How many rows the top row has to move so that the caret row gets its margin, at most one viewport.
    bool is_down = false;
    uint32_t wanted_row_count = 0;
    bool is_far = false;
    bool should_show_whole_top_row = false;
    ViewWork work = {VIEW_SCROLL_WORK_LIMIT, false};
    if (is_caret_above) {
        uint32_t distance = 0;
        while (distance < row_count && !row_position_equals(iterator.row.position, caret_position)) {
            if (row_iterator_move_rows(&iterator, false, 1, &work) == 0) break;
            distance += 1;
        }
        is_far = !row_position_equals(iterator.row.position, caret_position) || distance + margin > row_count;
        wanted_row_count = distance + margin;
    } else {
        uint32_t last_row = row_count - 1 - margin;
        uint32_t distance = 0;
        while (distance < last_row + row_count && !row_position_equals(iterator.row.position, caret_position)) {
            if (row_iterator_move_rows(&iterator, true, 1, &work) == 0) break;
            distance += 1;
        }
        is_far = !row_position_equals(iterator.row.position, caret_position);
        if (distance <= margin) {
            wanted_row_count = margin - distance;
            should_show_whole_top_row = true;
        } else if (distance > last_row) {
            is_down = true;
            wanted_row_count = distance - last_row;
        }
    }
    work = {VIEW_SCROLL_WORK_LIMIT, false};
    if (is_far) {
        row_iterator_move_rows(&caret_iterator, false, row_count / 2, &work);
        iterator = caret_iterator;
        view_set_top_row(view, layout, &iterator.row, 0.0f);
    } else {
        view_top_row_iterator(view, layout, &iterator);
        if (wanted_row_count > 0 || should_show_whole_top_row) {
            row_iterator_move_rows(&iterator, is_down, wanted_row_count, &work);
            view_set_top_row(view, layout, &iterator.row, 0.0f);
        }
    }
    view_limit_scroll(view, layout, &iterator, row_count);

    if (layout->wrap_cell_count != 0) {
        view->scroll.first_cell = 0.0f;
        return;
    }
    row_iterator_set_at_offset(&caret_iterator, layout, selection->caret_offset, selection->is_caret_at_row_end);
    uint8_t buffer[SEGMENT_SIZE_LIMIT];
    String text = layout_row_text(layout, &caret_iterator.row, buffer);
    uint64_t offset_in_row = clamp(selection->caret_offset, caret_iterator.row.start_offset, caret_iterator.row.end_offset) -
                             caret_iterator.row.start_offset;
    float cell = (float)layout_cell_at_offset(layout, text, (uint32_t)offset_in_row);
    uint32_t cell_count = maximum<uint32_t>(viewport_cell_count, 1);
    float cell_margin = (float)minimum(VIEW_CARET_MARGIN_CELL_COUNT, (cell_count - 1) / 2);
    float last_cell = (float)(cell_count - 1) - cell_margin;
    float first_cell = clamp(view->scroll.first_cell, 0.0f, (float)VIEW_FIRST_CELL_LIMIT);
    if (cell < first_cell + cell_margin) first_cell = maximum(cell - cell_margin, 0.0f);
    if (cell > first_cell + last_cell) first_cell = cell - last_cell;
    view->scroll.first_cell = first_cell;
}
