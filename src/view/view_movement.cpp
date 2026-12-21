#include "view/view_internal.h"

void view_work_spend_segment(ViewWork *work, const RowIterator *iterator) {
    const Layout *layout = iterator->layout;
    if (layout->wrap_cell_count == 0) return;
    const Document *document = iterator->row.position.is_ghost ? layout->base_document : layout->document;
    uint64_t size = iterator->segment_row_offsets[iterator->segment_row_count];
    uint8_t buffer[SEGMENT_SIZE_LIMIT];
    String text = document_contiguous_bytes(document, iterator->segment_start_offset);
    if (text.size < size) {
        document_read(document, iterator->segment_start_offset, buffer, size);
        text.data = buffer;
    }
    uint64_t control_byte_count = 0;
    uint64_t high_byte_count = 0;
    for (uint64_t offset = 0; offset < size; offset += 1) {
        uint8_t byte = text.data[offset];
        control_byte_count += byte < 0x20 || byte == 0x7F;
        high_byte_count += byte >= 0x80;
    }
    view_work_spend(work, size + control_byte_count * (VIEW_WORK_PER_LAID_OUT_CONTROL_BYTE - 1) +
                              high_byte_count * (VIEW_WORK_PER_LAID_OUT_HIGH_BYTE - 1));
}

void view_caret_row(const Layout *layout, const Selection *selection, RowIterator *iterator, bool *is_set, ViewWork *work) {
    uint64_t segment_start_offset = iterator->segment_start_offset;
    bool is_in_document = *is_set && !iterator->row.position.is_ghost;
    if (*is_set) {
        row_iterator_move_to_offset(iterator, selection->caret_offset, selection->is_caret_at_row_end);
    } else {
        row_iterator_set_at_offset(iterator, layout, selection->caret_offset, selection->is_caret_at_row_end);
    }
    *is_set = true;
    if (!is_in_document || iterator->segment_start_offset != segment_start_offset) view_work_spend_segment(work, iterator);
}

void row_scan_open(RowScan *scan, const Layout *layout, const Row *row) {
    if (scan->is_set && scan->row_start_offset == row->start_offset && scan->row_end_offset == row->end_offset &&
        scan->is_ghost == row->position.is_ghost) {
        return;
    }
    scan->is_set = true;
    scan->row_start_offset = row->start_offset;
    scan->row_end_offset = row->end_offset;
    scan->is_ghost = row->position.is_ghost;
    scan->text = layout_row_text(layout, row, scan->buffer);
    scan->offset = 0;
    scan->cell = 0;
    scan->has_content_start = false;
}

uint32_t row_scan_cell_at_offset(RowScan *scan, const Layout *layout, uint32_t offset_in_row, ViewWork *work) {
    if (offset_in_row < scan->offset) {
        scan->offset = 0;
        scan->cell = 0;
    }
    String text = scan->text;
    while (scan->offset < text.size && !work->is_exhausted) {
        Cluster cluster = cluster_next(text.data + scan->offset, text.size - scan->offset);
        if (scan->offset + cluster.size > offset_in_row) break;
        scan->cell += layout_cluster_cell_count(layout, cluster, scan->cell);
        scan->offset += cluster.size;
        view_work_spend_cluster(work, cluster);
    }
    return scan->cell;
}

uint32_t row_scan_offset_at_cell(RowScan *scan, const Layout *layout, float cell, ViewWork *work) {
    // Also true for a NaN.
    if (!(cell > 0.0f)) return 0;
    // Every cluster in front of a cell that is not below the one the scan has come to lies in
    // front of the wanted place too.
    if ((double)cell < (double)scan->cell) {
        scan->offset = 0;
        scan->cell = 0;
    }
    String text = scan->text;
    while (scan->offset < text.size && !work->is_exhausted) {
        Cluster cluster = cluster_next(text.data + scan->offset, text.size - scan->offset);
        uint32_t cell_count = layout_cluster_cell_count(layout, cluster, scan->cell);
        if ((double)cell < (double)scan->cell + (double)cell_count * 0.5) break;
        scan->cell += cell_count;
        scan->offset += cluster.size;
        view_work_spend_cluster(work, cluster);
    }
    return scan->offset;
}

// The offset of the first cluster of a row that is not whitespace; the row's end when there is none.
static uint64_t row_content_start_offset(const Layout *layout, const Row *row, RowScan *scan, ViewWork *work) {
    row_scan_open(scan, layout, row);
    if (!scan->has_content_start) {
        String text = scan->text;
        uint32_t offset = 0;
        while (offset < text.size && !work->is_exhausted) {
            Cluster cluster = cluster_next(text.data + offset, text.size - offset);
            if (cluster_class(cluster) != CodePointClass::Whitespace) break;
            offset += cluster.size;
            view_work_spend_cluster(work, cluster);
        }
        scan->has_content_start = true;
        scan->content_start_offset = offset;
    }
    return row->start_offset + scan->content_start_offset;
}

static CaretPlace caret_target(const Document *document, const Layout *layout, const Selection *selection,
                               ViewCommand command, bool should_extend_selection, CaretRows *rows, ViewWork *work) {
    uint64_t caret_offset = selection->caret_offset;
    bool should_collapse = !should_extend_selection && selection->anchor_offset != caret_offset;
    switch (command) {
    case ViewCommand::MoveLeft:
        if (should_collapse) return {selection_start_offset(selection), false};
        return {segment_scan_boundary_before(&rows->segments, document, caret_offset, work), false};
    case ViewCommand::MoveRight:
        if (should_collapse) return {selection_end_offset(selection), false};
        return {segment_scan_boundary_behind(&rows->segments, document, caret_offset, work), false};
    case ViewCommand::MoveWordLeft:
        return {segment_scan_word_start_before(&rows->segments, document, caret_offset, work), false};
    case ViewCommand::MoveWordRight:
        return {segment_scan_word_end_behind(&rows->segments, document, caret_offset, work), false};
    case ViewCommand::MoveRowStart: {
        view_caret_row(layout, selection, &rows->source, &rows->is_source_set, work);
        const Row *row = &rows->source.row;
        uint64_t content_start_offset = row_content_start_offset(layout, row, &rows->source_scan, work);
        if (content_start_offset == caret_offset) return {row->start_offset, false};
        return {content_start_offset, content_start_offset == row->end_offset && !row->is_line_end};
    }
    case ViewCommand::MoveRowEnd:
        view_caret_row(layout, selection, &rows->source, &rows->is_source_set, work);
        return {rows->source.row.end_offset, !rows->source.row.is_line_end};
    case ViewCommand::MoveLineStart:
        return {document_line_range(document, document_line_at_offset(document, caret_offset)).start_offset, false};
    case ViewCommand::MoveLineEnd:
        return {document_line_range(document, document_line_at_offset(document, caret_offset)).content_end_offset, false};
    case ViewCommand::MoveDocumentStart: return {0, false};
    case ViewCommand::MoveDocumentEnd: return {document->size, false};
    default: return {caret_offset, selection->is_caret_at_row_end};
    }
}

bool view_row_iterator_move_document_row(RowIterator *iterator, bool is_down, ViewWork *work) {
    const Layout *layout = iterator->layout;
    uint64_t line = iterator->row.position.line;
    uint64_t segment_start_offset = iterator->segment_start_offset;
    if (is_down) {
        if (iterator->row.is_line_end && line >= layout->document->newline_count) return false;
        row_iterator_next(iterator);
    } else {
        if (iterator->row.is_line_start && line == 0) return false;
        row_iterator_previous(iterator);
    }
    if (iterator->row.position.is_ghost) {
        view_work_spend_segment(work, iterator);
        row_iterator_set(iterator, layout,
                         is_down ? RowPosition{line + 1, 0, 0, false}
                                 : RowPosition{line - 1, UINT32_MAX, UINT32_MAX, false});
    }
    if (iterator->segment_start_offset != segment_start_offset) view_work_spend_segment(work, iterator);
    return true;
}

bool caret_rows_find_target(CaretRows *rows, const Layout *layout, bool is_down, ViewWork *work, Row *target_row) {
    const RowIterator *source = &rows->source;
    RowPosition position = source->row.position;
    if (is_down ? position.row + 1 < source->segment_row_count : position.row > 0) {
        *target_row = row_iterator_segment_row(source, is_down ? position.row + 1 : position.row - 1);
        return true;
    }
    RowIterator *target = &rows->target;
    uint64_t segment_start_offset = target->segment_start_offset;
    bool is_in_document = rows->is_target_set && !target->row.position.is_ghost;
    if (is_down ? !source->row.is_line_end : !source->row.is_line_start) {
        // The row is in the segment behind or before this one, where the two segments meet.
        uint64_t offset = is_down ? source->row.end_offset : source->row.start_offset;
        if (rows->is_target_set) {
            row_iterator_move_to_offset(target, offset, !is_down);
        } else {
            row_iterator_set_at_offset(target, layout, offset, !is_down);
        }
    } else {
        if (is_down ? position.line >= layout->document->newline_count : position.line == 0) return false;
        uint64_t line = is_down ? position.line + 1 : position.line - 1;
        bool is_in_segment =
            is_in_document && target->row.position.line == line &&
            (is_down ? target->row.position.segment == 0 : target->row.position.segment + 1 == target->segment_count);
        if (is_in_segment) {
            row_iterator_move_to_offset(
                target, is_down ? target->line_content_start_offset : target->line_content_end_offset, !is_down);
        } else {
            row_iterator_set(target, layout,
                             is_down ? RowPosition{line, 0, 0, false} : RowPosition{line, UINT32_MAX, UINT32_MAX, false});
        }
    }
    rows->is_target_set = true;
    if (!is_in_document || target->segment_start_offset != segment_start_offset) view_work_spend_segment(work, target);
    *target_row = target->row;
    return true;
}

uint32_t caret_rows_caret_cell(CaretRows *rows, const Layout *layout, const Selection *selection, ViewWork *work) {
    if (selection->has_preferred_cell) return selection->preferred_cell;
    const Row *row = &rows->source.row;
    row_scan_open(&rows->source_scan, layout, row);
    uint64_t offset_in_row = clamp(selection->caret_offset, row->start_offset, row->end_offset) - row->start_offset;
    return row_scan_cell_at_offset(&rows->source_scan, layout, (uint32_t)offset_in_row, work);
}

CaretPlace caret_rows_place_at_cell(CaretRows *rows, const Layout *layout, const Row *row, float cell, ViewWork *work) {
    row_scan_open(&rows->target_scan, layout, row);
    uint64_t offset = row->start_offset + row_scan_offset_at_cell(&rows->target_scan, layout, cell, work);
    return {offset, offset == row->end_offset && !row->is_line_end};
}

static Selection selection_move_vertically(const Document *document, const Layout *layout, const Selection *selection,
                                           bool is_down, bool should_extend_selection, CaretRows *rows, ViewWork *work) {
    view_caret_row(layout, selection, &rows->source, &rows->is_source_set, work);
    uint32_t cell = caret_rows_caret_cell(rows, layout, selection, work);
    Row target_row;
    bool has_reached_edge = !caret_rows_find_target(rows, layout, is_down, work, &target_row);
    CaretPlace place = {is_down ? document->size : 0, false};
    if (!has_reached_edge) place = caret_rows_place_at_cell(rows, layout, &target_row, (float)cell, work);
    Selection moved = {};
    moved.caret_offset = place.offset;
    moved.anchor_offset = should_extend_selection ? selection->anchor_offset : place.offset;
    moved.is_caret_at_row_end = place.is_at_row_end;
    // A caret that went to the start or end of the document instead keeps no preferred cell: the
    // cell would not be the one it stands at, and carets could then pass each other.
    moved.preferred_cell = has_reached_edge ? 0 : cell;
    moved.has_preferred_cell = !has_reached_edge;
    return moved;
}

CaretRows *view_allocate_caret_rows(View *view) {
    CaretRows *rows = arena_allocate_array<CaretRows>(&view->scratch, 1);
    ASSERT(rows != nullptr);
    return rows;
}

Selection *view_save_selections(View *view) {
    Selection *saved = arena_allocate_array<Selection>(&view->scratch, view->selections.count);
    ASSERT(saved != nullptr);
    memcpy(saved, view->selections.items, view->selections.count * sizeof(Selection));
    return saved;
}

bool view_selections_differ(const View *view, const Selection *saved, uint64_t saved_count, uint32_t saved_main_index) {
    if (view->selections.count != saved_count || view->main_selection_index != saved_main_index) return true;
    for (uint64_t index = 0; index < saved_count; index += 1) {
        const Selection *selection = &view->selections.items[index];
        if (selection->anchor_offset != saved[index].anchor_offset || selection->caret_offset != saved[index].caret_offset ||
            selection->is_caret_at_row_end != saved[index].is_caret_at_row_end) {
            return true;
        }
    }
    return false;
}

// What the first pass of a page movement keeps of a caret.
struct PageCaret {
    uint64_t row_start_offset;   // of the row that shows the caret
    uint32_t cell;
    uint32_t distance;           // in document rows from the row of the caret before it; page_row_count when far
};

// Every caret can be given a page of one row.
static_assert(VIEW_PAGE_WORK_LIMIT / 2 >= VIEW_SELECTION_LIMIT);

// The saved selections, the rows and the page carets of a movement command.
static_assert(VIEW_SELECTION_LIMIT * (sizeof(Selection) + sizeof(PageCaret)) + sizeof(CaretRows) +
                  VIEW_SCRATCH_SHARED_SIZE <=
              VIEW_SCRATCH_SIZE);

static uint64_t page_carets_work(const PageCaret *carets, uint64_t count, uint32_t row_count) {
    uint64_t work = 0;
    for (uint64_t index = 0; index < count; index += 1) work += minimum(carets[index].distance, row_count);
    return work;
}

// Whether a row of the document is the one layout_row_at_offset gives for the caret.
static bool row_shows_caret(const Row *row, const Selection *selection) {
    uint64_t offset = selection->caret_offset;
    if (row->position.is_ghost || offset < row->start_offset || offset > row->end_offset) return false;
    if (row->start_offset == row->end_offset) return true;
    if (offset == row->start_offset) return row->is_line_start || !selection->is_caret_at_row_end;
    if (offset == row->end_offset) return row->is_line_end || selection->is_caret_at_row_end;
    return true;
}

// Moves every caret by the page that view.h defines at VIEW_PAGE_WORK_LIMIT and returns its rows.
// The first pass walks one iterator from caret to caret to find their distances, the second walks
// one from target to target, so that carets closer together than the page cost their distance
// instead of a page each.
static uint32_t view_move_carets_by_page(View *view, const Document *document, const Layout *layout, bool is_down,
                                         bool should_extend_selection, uint32_t page_row_count, CaretRows *rows,
                                         ViewWork *work) {
    uint64_t count = view->selections.count;
    PageCaret *carets = arena_allocate_array<PageCaret>(&view->scratch, count);
    ASSERT(carets != nullptr);
    RowIterator *iterator = &rows->source;
    uint32_t work_left = VIEW_PAGE_WORK_LIMIT / 2;
    for (uint64_t index = 0; index < count && !work->is_exhausted; index += 1) {
        const Selection *selection = &view->selections.items[index];
        PageCaret *caret = &carets[index];
        caret->distance = page_row_count;
        uint32_t walk_limit = minimum(page_row_count, work_left / (uint32_t)(count - index));
        bool is_reached = false;
        // Rows are at least as many as lines, so a caret that many lines on needs no walk to be far.
        if (index > 0 &&
            document_line_at_offset(document, selection->caret_offset) - iterator->row.position.line < walk_limit) {
            uint32_t walked_count = 0;
            is_reached = row_shows_caret(&iterator->row, selection);
            while (!is_reached && walked_count < walk_limit && !work->is_exhausted &&
                   view_row_iterator_move_document_row(iterator, true, work)) {
                walked_count += 1;
                is_reached = row_shows_caret(&iterator->row, selection);
            }
            work_left -= walked_count;
            if (is_reached) caret->distance = walked_count;
        }
        if (!is_reached) view_caret_row(layout, selection, iterator, &rows->is_source_set, work);
        caret->row_start_offset = iterator->row.start_offset;
        caret->cell = caret_rows_caret_cell(rows, layout, selection, work);
    }
    if (work->is_exhausted) return 0;

    uint32_t row_count = page_row_count;
    if (page_carets_work(carets, count, row_count) > VIEW_PAGE_WORK_LIMIT / 2) {
        uint32_t low = 1;
        uint32_t high = page_row_count;
        while (low < high) {
            uint32_t middle = low + (high - low + 1) / 2;
            if (page_carets_work(carets, count, middle) <= VIEW_PAGE_WORK_LIMIT / 2) {
                low = middle;
            } else {
                high = middle - 1;
            }
        }
        row_count = low;
    }

    // From the first caret down, or from the last one up: once one has reached the first or last
    // row, all that follow have.
    bool has_reached_edge = false;
    for (uint64_t step = 0; step < count && !work->is_exhausted; step += 1) {
        uint64_t index = is_down ? step : count - 1 - step;
        uint32_t distance = step == 0 ? page_row_count : carets[is_down ? index : index + 1].distance;
        uint32_t wanted_row_count = distance;
        if (distance >= row_count && !has_reached_edge) {
            uint64_t segment_start_offset = iterator->segment_start_offset;
            row_iterator_move_to_offset(iterator, carets[index].row_start_offset, false);
            if (iterator->segment_start_offset != segment_start_offset) view_work_spend_segment(work, iterator);
            wanted_row_count = row_count;
        }
        for (uint32_t moved_count = 0; moved_count < wanted_row_count && !has_reached_edge && !work->is_exhausted;
             moved_count += 1) {
            has_reached_edge = !view_row_iterator_move_document_row(iterator, is_down, work);
        }
        Selection *selection = &view->selections.items[index];
        CaretPlace place = {is_down ? document->size : 0, false};
        if (!has_reached_edge) {
            place = caret_rows_place_at_cell(rows, layout, &iterator->row, (float)carets[index].cell, work);
        }
        Selection moved = {};
        moved.caret_offset = place.offset;
        moved.anchor_offset = should_extend_selection ? selection->anchor_offset : place.offset;
        moved.is_caret_at_row_end = place.is_at_row_end;
        moved.preferred_cell = has_reached_edge ? 0 : carets[index].cell;
        moved.has_preferred_cell = !has_reached_edge;
        *selection = moved;
    }
    return row_count;
}

ViewResult view_move_carets(View *view, const Document *document, const Layout *layout, ViewCommand command,
                            bool should_extend_selection, uint32_t page_row_count, uint32_t *moved_page_row_count) {
    bool is_vertical = command == ViewCommand::MoveUp || command == ViewCommand::MoveDown;
    bool is_page = command == ViewCommand::MovePageUp || command == ViewCommand::MovePageDown;
    bool is_down = command == ViewCommand::MoveDown || command == ViewCommand::MovePageDown;
    uint64_t saved_count = view->selections.count;
    uint32_t saved_main_index = view->main_selection_index;
    Selection *saved = view_save_selections(view);
    CaretRows *rows = view_allocate_caret_rows(view);
    ViewWork work = {VIEW_WORK_LIMIT, false};
    *moved_page_row_count = 0;
    if (is_page) {
        *moved_page_row_count =
            view_move_carets_by_page(view, document, layout, is_down, should_extend_selection,
                                     clamp<uint32_t>(page_row_count, 1, VIEW_ROW_COUNT_LIMIT), rows, &work);
    }
    for (uint64_t index = 0; index < view->selections.count && !is_page && !work.is_exhausted; index += 1) {
        Selection *selection = &view->selections.items[index];
        Selection moved = {};
        if (is_vertical) {
            moved = selection_move_vertically(document, layout, selection, is_down, should_extend_selection, rows, &work);
        } else {
            CaretPlace place = caret_target(document, layout, selection, command, should_extend_selection, rows, &work);
            moved.caret_offset = place.offset;
            moved.anchor_offset = should_extend_selection ? selection->anchor_offset : place.offset;
            moved.is_caret_at_row_end = place.is_at_row_end;
        }
        *selection = moved;
        // Only MoveRowStart lets carets pass each other: the one at the first cluster that is not
        // whitespace goes to the row start, the ones before it go where it was.
        view_order_selection(view, index);
    }
    if (work.is_exhausted) {
        memcpy(view->selections.items, saved, saved_count * sizeof(Selection));
        view->main_selection_index = saved_main_index;
        *moved_page_row_count = 0;
        arena_rewind(&view->scratch, 0);
        return ViewResult::Refused;
    }
    view_join_selections(view);
    bool has_changed = view_selections_differ(view, saved, saved_count, saved_main_index);
    arena_rewind(&view->scratch, 0);
    return has_changed ? ViewResult::Ok : ViewResult::NothingToDo;
}

static void view_select_lines(View *view, const Document *document) {
    for (uint64_t index = 0; index < view->selections.count; index += 1) {
        Selection *selection = &view->selections.items[index];
        uint64_t start_offset = selection_start_offset(selection);
        uint64_t end_offset = selection_end_offset(selection);
        bool is_caret_at_end = selection->caret_offset >= selection->anchor_offset;
        LineRange first_range = document_line_range(document, document_line_at_offset(document, start_offset));
        LineRange last_range = end_offset <= first_range.content_end_offset
                                   ? first_range
                                   : document_line_range(document, document_line_at_offset(document, end_offset));
        // A selection that ends at the start of a line does not touch that line.
        if (end_offset == start_offset || end_offset > last_range.start_offset) end_offset = last_range.end_offset;
        start_offset = first_range.start_offset;
        *selection = {};
        selection->anchor_offset = is_caret_at_end ? start_offset : end_offset;
        selection->caret_offset = is_caret_at_end ? end_offset : start_offset;
    }
}

static void view_select_words(View *view, const Document *document, ViewWork *work) {
    SegmentScan *scan = arena_allocate_array<SegmentScan>(&view->scratch, 1);
    ASSERT(scan != nullptr);
    for (uint64_t index = 0; index < view->selections.count && !work->is_exhausted; index += 1) {
        Selection *selection = &view->selections.items[index];
        if (selection->anchor_offset != selection->caret_offset) continue;
        uint64_t start_offset = 0;
        uint64_t end_offset = 0;
        segment_scan_word_range(scan, document, selection->caret_offset, work, &start_offset, &end_offset);
        if (start_offset == end_offset) continue;
        *selection = {};
        selection->anchor_offset = start_offset;
        selection->caret_offset = end_offset;
        // A word that ends at its caret may start in front of the selections before it.
        view_order_selection(view, index);
    }
}

// False when there is no row of the document above or below the main caret, or `work` is exhausted.
static bool view_add_caret(View *view, const Layout *layout, bool is_down, ViewWork *work) {
    CaretRows *rows = view_allocate_caret_rows(view);
    const Selection *main_selection = &view->selections.items[view->main_selection_index];
    view_caret_row(layout, main_selection, &rows->source, &rows->is_source_set, work);
    uint32_t cell = caret_rows_caret_cell(rows, layout, main_selection, work);
    Row target_row;
    if (!caret_rows_find_target(rows, layout, is_down, work, &target_row)) return false;
    CaretPlace place = caret_rows_place_at_cell(rows, layout, &target_row, (float)cell, work);
    if (work->is_exhausted) return false;
    uint64_t index = view->main_selection_index + (is_down ? 1 : 0);
    Selection *selection = array_insert(&view->selections, index);
    ASSERT(selection != nullptr);
    selection->anchor_offset = place.offset;
    selection->caret_offset = place.offset;
    selection->is_caret_at_row_end = place.is_at_row_end;
    selection->preferred_cell = cell;
    selection->has_preferred_cell = true;
    view->main_selection_index = (uint32_t)index;
    // The new caret may lie inside the main selection or behind a later one.
    for (uint64_t later = index + 1; later < view->selections.count; later += 1) {
        if (selection_start_offset(&view->selections.items[later]) >= place.offset) break;
        view_order_selection(view, later);
    }
    view_order_selection(view, view->main_selection_index);
    return true;
}

ViewResult view_change_selections(View *view, const Document *document, const Layout *layout, ViewCommand command) {
    bool is_adding = command == ViewCommand::AddCaretAbove || command == ViewCommand::AddCaretBelow;
    if (is_adding && view->selections.count >= VIEW_SELECTION_LIMIT) return ViewResult::Refused;
    uint64_t saved_count = view->selections.count;
    uint32_t saved_main_index = view->main_selection_index;
    Selection *saved = view_save_selections(view);
    Selection *main_selection = &view->selections.items[view->main_selection_index];
    ViewWork work = {VIEW_WORK_LIMIT, false};
    switch (command) {
    case ViewCommand::SelectAll:
        view->selections.count = 1;
        view->selections.items[0] = {};
        view->selections.items[0].caret_offset = document->size;
        view->main_selection_index = 0;
        break;
    case ViewCommand::SelectLines: view_select_lines(view, document); break;
    case ViewCommand::SelectWord: view_select_words(view, document, &work); break;
    case ViewCommand::AddCaretAbove:
    case ViewCommand::AddCaretBelow: view_add_caret(view, layout, command == ViewCommand::AddCaretBelow, &work); break;
    case ViewCommand::KeepMainSelection:
        if (view->selections.count == 1) main_selection->anchor_offset = main_selection->caret_offset;
        view->selections.items[0] = *main_selection;
        view->selections.count = 1;
        view->main_selection_index = 0;
        break;
    default: break;
    }
    if (work.is_exhausted) {
        view->selections.count = saved_count;
        memcpy(view->selections.items, saved, saved_count * sizeof(Selection));
        view->main_selection_index = saved_main_index;
        return ViewResult::Refused;
    }
    view_join_selections(view);
    return view_selections_differ(view, saved, saved_count, saved_main_index) ? ViewResult::Ok : ViewResult::NothingToDo;
}
