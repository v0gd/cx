#include "view/view_internal.h"

void view_caret_row(const Layout *layout, const Selection *selection, RowIterator *iterator) {
    RowPosition position = layout_row_at_offset(layout, selection->caret_offset, selection->is_caret_at_row_end);
    row_iterator_set(iterator, layout, position);
}

// The offset of the first cluster of a row that is not whitespace; the row's end when there is none.
static uint64_t row_content_start_offset(const Layout *layout, const Row *row) {
    uint8_t buffer[SEGMENT_SIZE_LIMIT];
    String text = layout_row_text(layout, row, buffer);
    uint64_t offset = 0;
    while (offset < text.size) {
        Cluster cluster = cluster_next(text.data + offset, text.size - offset);
        if (cluster_class(cluster) != CodePointClass::Whitespace) break;
        offset += cluster.size;
    }
    return row->start_offset + offset;
}

static CaretPlace caret_target(const Document *document, const Layout *layout, const Selection *selection,
                               ViewCommand command, bool should_extend_selection, RowIterator *iterator) {
    uint64_t caret_offset = selection->caret_offset;
    bool should_collapse = !should_extend_selection && selection->anchor_offset != caret_offset;
    switch (command) {
    case ViewCommand::MoveLeft:
        if (should_collapse) return {selection_start_offset(selection), false};
        return {view_boundary_before(document, caret_offset), false};
    case ViewCommand::MoveRight:
        if (should_collapse) return {selection_end_offset(selection), false};
        return {view_boundary_behind(document, caret_offset), false};
    case ViewCommand::MoveWordLeft: return {view_word_start_before(document, caret_offset), false};
    case ViewCommand::MoveWordRight: return {view_word_end_behind(document, caret_offset), false};
    case ViewCommand::MoveRowStart: {
        view_caret_row(layout, selection, iterator);
        const Row *row = &iterator->row;
        uint64_t content_start_offset = row_content_start_offset(layout, row);
        if (content_start_offset == caret_offset) return {row->start_offset, false};
        return {content_start_offset, content_start_offset == row->end_offset && !row->is_line_end};
    }
    case ViewCommand::MoveRowEnd:
        view_caret_row(layout, selection, iterator);
        return {iterator->row.end_offset, !iterator->row.is_line_end};
    case ViewCommand::MoveLineStart:
        return {document_line_range(document, document_line_at_offset(document, caret_offset)).start_offset, false};
    case ViewCommand::MoveLineEnd:
        return {document_line_range(document, document_line_at_offset(document, caret_offset)).content_end_offset, false};
    case ViewCommand::MoveDocumentStart: return {0, false};
    case ViewCommand::MoveDocumentEnd: return {document->size, false};
    default: return {caret_offset, selection->is_caret_at_row_end};
    }
}

bool view_row_iterator_move_document_row(RowIterator *iterator, bool is_down) {
    const Layout *layout = iterator->layout;
    uint64_t line = iterator->row.position.line;
    if (is_down) {
        if (iterator->row.is_line_end && line >= layout->document->newline_count) return false;
        row_iterator_next(iterator);
        if (iterator->row.position.is_ghost) row_iterator_set(iterator, layout, {line + 1, 0, 0, false});
        return true;
    }
    if (iterator->row.is_line_start && line == 0) return false;
    row_iterator_previous(iterator);
    if (iterator->row.position.is_ghost) row_iterator_set(iterator, layout, {line - 1, UINT32_MAX, UINT32_MAX, false});
    return true;
}

uint32_t view_caret_cell(const Layout *layout, const Selection *selection, const Row *row) {
    if (selection->has_preferred_cell) return selection->preferred_cell;
    uint8_t buffer[SEGMENT_SIZE_LIMIT];
    String text = layout_row_text(layout, row, buffer);
    uint64_t offset_in_row = clamp(selection->caret_offset, row->start_offset, row->end_offset) - row->start_offset;
    return layout_cell_at_offset(layout, text, (uint32_t)offset_in_row);
}

CaretPlace view_caret_place_at_cell(const Layout *layout, const Row *row, float cell) {
    uint8_t buffer[SEGMENT_SIZE_LIMIT];
    String text = layout_row_text(layout, row, buffer);
    uint64_t offset = row->start_offset + layout_offset_at_cell(layout, text, cell);
    return {offset, offset == row->end_offset && !row->is_line_end};
}

static Selection selection_move_vertically(const Document *document, const Layout *layout, const Selection *selection,
                                           bool is_down, bool should_extend_selection, RowIterator *iterator) {
    view_caret_row(layout, selection, iterator);
    uint32_t cell = view_caret_cell(layout, selection, &iterator->row);
    bool has_reached_edge = !view_row_iterator_move_document_row(iterator, is_down);
    CaretPlace place = {is_down ? document->size : 0, false};
    if (!has_reached_edge) place = view_caret_place_at_cell(layout, &iterator->row, (float)cell);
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
    RowPosition position;   // the row that shows the caret
    uint32_t cell;
    uint32_t distance;      // in document rows from the row of the caret before it; page_row_count when far
};

// Every caret can be given a page of one row.
static_assert(VIEW_PAGE_WORK_LIMIT / 2 >= VIEW_SELECTION_LIMIT);

static uint64_t page_carets_work(const PageCaret *carets, uint64_t count, uint32_t row_count) {
    uint64_t work = 0;
    for (uint64_t index = 0; index < count; index += 1) work += minimum(carets[index].distance, row_count);
    return work;
}

// Moves every caret by the page that view.h defines at VIEW_PAGE_WORK_LIMIT and returns its rows.
// The first pass walks one iterator from caret to caret to find their distances, the second walks
// one from target to target, so that carets closer together than the page cost their distance
// instead of a page each.
static uint32_t view_move_carets_by_page(View *view, const Document *document, const Layout *layout, bool is_down,
                                         bool should_extend_selection, uint32_t page_row_count) {
    uint64_t count = view->selections.count;
    PageCaret *carets = arena_allocate_array<PageCaret>(&view->scratch, count);
    ASSERT(carets != nullptr);
    RowIterator iterator;
    uint32_t work_left = VIEW_PAGE_WORK_LIMIT / 2;
    for (uint64_t index = 0; index < count; index += 1) {
        const Selection *selection = &view->selections.items[index];
        PageCaret *caret = &carets[index];
        caret->position = layout_row_at_offset(layout, selection->caret_offset, selection->is_caret_at_row_end);
        caret->distance = page_row_count;
        uint32_t walk_limit = minimum(page_row_count, work_left / (uint32_t)(count - index));
        bool is_reached = false;
        // Rows are at least as many as lines, so a caret that many lines on needs no walk to be far.
        if (index > 0 && caret->position.line - iterator.row.position.line < walk_limit) {
            uint32_t walked_count = 0;
            is_reached = row_position_equals(iterator.row.position, caret->position);
            while (!is_reached && walked_count < walk_limit && view_row_iterator_move_document_row(&iterator, true)) {
                walked_count += 1;
                is_reached = row_position_equals(iterator.row.position, caret->position);
            }
            work_left -= walked_count;
            if (is_reached) caret->distance = walked_count;
        }
        if (!is_reached) row_iterator_set(&iterator, layout, caret->position);
        caret->cell = view_caret_cell(layout, selection, &iterator.row);
    }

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
    for (uint64_t step = 0; step < count; step += 1) {
        uint64_t index = is_down ? step : count - 1 - step;
        uint32_t distance = step == 0 ? page_row_count : carets[is_down ? index : index + 1].distance;
        uint32_t wanted_row_count = distance;
        if (distance >= row_count && !has_reached_edge) {
            row_iterator_set(&iterator, layout, carets[index].position);
            wanted_row_count = row_count;
        }
        for (uint32_t moved_count = 0; moved_count < wanted_row_count && !has_reached_edge; moved_count += 1) {
            has_reached_edge = !view_row_iterator_move_document_row(&iterator, is_down);
        }
        Selection *selection = &view->selections.items[index];
        CaretPlace place = {is_down ? document->size : 0, false};
        if (!has_reached_edge) place = view_caret_place_at_cell(layout, &iterator.row, (float)carets[index].cell);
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
    *moved_page_row_count = 0;
    if (is_page) {
        *moved_page_row_count = view_move_carets_by_page(view, document, layout, is_down, should_extend_selection,
                                                         clamp<uint32_t>(page_row_count, 1, VIEW_ROW_COUNT_LIMIT));
    }
    RowIterator iterator;
    for (uint64_t index = 0; index < view->selections.count && !is_page; index += 1) {
        Selection *selection = &view->selections.items[index];
        Selection moved = {};
        if (is_vertical) {
            moved = selection_move_vertically(document, layout, selection, is_down, should_extend_selection, &iterator);
        } else {
            CaretPlace place = caret_target(document, layout, selection, command, should_extend_selection, &iterator);
            moved.caret_offset = place.offset;
            moved.anchor_offset = should_extend_selection ? selection->anchor_offset : place.offset;
            moved.is_caret_at_row_end = place.is_at_row_end;
        }
        *selection = moved;
        // Only MoveRowStart lets carets pass each other: the one at the first cluster that is not
        // whitespace goes to the row start, the ones before it go where it was.
        view_order_selection(view, index);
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
        LineRange last_range = document_line_range(document, document_line_at_offset(document, end_offset));
        // A selection that ends at the start of a line does not touch that line.
        if (end_offset == start_offset || end_offset > last_range.start_offset) end_offset = last_range.end_offset;
        start_offset = first_range.start_offset;
        *selection = {};
        selection->anchor_offset = is_caret_at_end ? start_offset : end_offset;
        selection->caret_offset = is_caret_at_end ? end_offset : start_offset;
    }
}

static void view_select_words(View *view, const Document *document) {
    for (uint64_t index = 0; index < view->selections.count; index += 1) {
        Selection *selection = &view->selections.items[index];
        if (selection->anchor_offset != selection->caret_offset) continue;
        uint64_t start_offset = 0;
        uint64_t end_offset = 0;
        view_word_range(document, selection->caret_offset, &start_offset, &end_offset);
        if (start_offset == end_offset) continue;
        *selection = {};
        selection->anchor_offset = start_offset;
        selection->caret_offset = end_offset;
        // A word that ends at its caret may start in front of the selections before it.
        view_order_selection(view, index);
    }
}

// False when there is no row of the document above or below the main caret.
static bool view_add_caret(View *view, const Layout *layout, bool is_down) {
    RowIterator iterator;
    const Selection *main_selection = &view->selections.items[view->main_selection_index];
    view_caret_row(layout, main_selection, &iterator);
    uint32_t cell = view_caret_cell(layout, main_selection, &iterator.row);
    if (!view_row_iterator_move_document_row(&iterator, is_down)) return false;
    CaretPlace place = view_caret_place_at_cell(layout, &iterator.row, (float)cell);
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
    switch (command) {
    case ViewCommand::SelectAll:
        view->selections.count = 1;
        view->selections.items[0] = {};
        view->selections.items[0].caret_offset = document->size;
        view->main_selection_index = 0;
        break;
    case ViewCommand::SelectLines: view_select_lines(view, document); break;
    case ViewCommand::SelectWord: view_select_words(view, document); break;
    case ViewCommand::AddCaretAbove:
    case ViewCommand::AddCaretBelow: view_add_caret(view, layout, command == ViewCommand::AddCaretBelow); break;
    case ViewCommand::KeepMainSelection:
        if (view->selections.count == 1) main_selection->anchor_offset = main_selection->caret_offset;
        view->selections.items[0] = *main_selection;
        view->selections.count = 1;
        view->main_selection_index = 0;
        break;
    default: break;
    }
    view_join_selections(view);
    return view_selections_differ(view, saved, saved_count, saved_main_index) ? ViewResult::Ok : ViewResult::NothingToDo;
}
