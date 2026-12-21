#include "view/view_internal.h"

void view_create(View *view) {
    *view = {};
    view->selections = array_create<Selection>(VIEW_SELECTION_LIMIT);
    array_append(&view->selections);
    view->undo_records = array_create<ViewUndoRecord>(VIEW_UNDO_RECORD_LIMIT);
    view->undo_selections = array_create<Selection>(VIEW_UNDO_SELECTION_LIMIT);
    view->scratch = arena_create(VIEW_SCRATCH_SIZE);
}

void view_destroy(View *view) {
    array_destroy(&view->selections);
    array_destroy(&view->undo_records);
    array_destroy(&view->undo_selections);
    arena_destroy(&view->scratch);
    *view = {};
}

void view_order_selection(View *view, uint64_t index) {
    Selection *selections = view->selections.items;
    while (index > 0 && selection_start_offset(&selections[index]) < selection_start_offset(&selections[index - 1])) {
        Selection swapped = selections[index];
        selections[index] = selections[index - 1];
        selections[index - 1] = swapped;
        if (view->main_selection_index == index) {
            view->main_selection_index = (uint32_t)(index - 1);
        } else if (view->main_selection_index == index - 1) {
            view->main_selection_index = (uint32_t)index;
        }
        index -= 1;
    }
}

bool view_join_selections(View *view) {
    Selection *selections = view->selections.items;
    uint64_t count = view->selections.count;
    uint64_t main_selection_index = view->main_selection_index;
    uint64_t joined_count = 0;
    for (uint64_t index = 0; index < count; index += 1) {
        Selection selection = selections[index];
        Selection *last = joined_count > 0 ? &selections[joined_count - 1] : nullptr;
        if (last == nullptr || selection_start_offset(&selection) > selection_end_offset(last)) {
            if (index == main_selection_index) view->main_selection_index = (uint32_t)joined_count;
            selections[joined_count] = selection;
            joined_count += 1;
            continue;
        }
        uint64_t start_offset = minimum(selection_start_offset(last), selection_start_offset(&selection));
        uint64_t end_offset = maximum(selection_end_offset(last), selection_end_offset(&selection));
        // The joined selection keeps the direction of the main selection when that is part of it.
        Selection source = index == main_selection_index ? selection : *last;
        bool is_caret_at_end = source.caret_offset >= source.anchor_offset;
        Selection joined = {};
        joined.anchor_offset = is_caret_at_end ? start_offset : end_offset;
        joined.caret_offset = is_caret_at_end ? end_offset : start_offset;
        if (joined.caret_offset == source.caret_offset) {
            joined.preferred_cell = source.preferred_cell;
            joined.has_preferred_cell = source.has_preferred_cell;
            joined.is_caret_at_row_end = source.is_caret_at_row_end;
        }
        *last = joined;
        if (index == main_selection_index) view->main_selection_index = (uint32_t)(joined_count - 1);
    }
    view->selections.count = joined_count;
    return joined_count != count;
}

void view_drop_preferred_cells(View *view) {
    for (uint64_t index = 0; index < view->selections.count; index += 1) {
        view->selections.items[index].has_preferred_cell = false;
    }
}

void view_select_range(View *view, const Document *document, uint64_t start_offset, uint64_t end_offset) {
    view_follow_document(view, document);
    view->last_edit_kind = ViewEditKind::None;
    if (start_offset > end_offset) {
        uint64_t swapped_offset = start_offset;
        start_offset = end_offset;
        end_offset = swapped_offset;
    }
    array_clear(&view->selections);
    Selection *selection = array_append(&view->selections);
    selection->anchor_offset = view_boundary_at_or_before(document, start_offset);
    selection->caret_offset = view_boundary_at_or_behind(document, end_offset);
    view->main_selection_index = 0;
}

ViewResult view_add_selection(View *view, const Document *document, uint64_t start_offset, uint64_t end_offset) {
    view_follow_document(view, document);
    if (view->selections.count >= VIEW_SELECTION_LIMIT) return ViewResult::Refused;
    view->last_edit_kind = ViewEditKind::None;
    view_drop_preferred_cells(view);
    if (start_offset > end_offset) {
        uint64_t swapped_offset = start_offset;
        start_offset = end_offset;
        end_offset = swapped_offset;
    }
    start_offset = view_boundary_at_or_before(document, start_offset);
    end_offset = view_boundary_at_or_behind(document, end_offset);
    uint64_t low = 0;
    uint64_t high = view->selections.count;
    while (low < high) {
        uint64_t middle = low + (high - low) / 2;
        if (selection_start_offset(&view->selections.items[middle]) < start_offset) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    Selection *selection = array_insert(&view->selections, low);
    selection->anchor_offset = start_offset;
    selection->caret_offset = end_offset;
    view->main_selection_index = (uint32_t)low;
    view_join_selections(view);
    return ViewResult::Ok;
}

uint64_t view_begin_undo_group(View *view, const Document *document) {
    view->last_edit_kind = ViewEditKind::None;
    return document->change_sequence + 1;
}

static ViewResult view_dispatch_command(View *view, Document *document, const Layout *layout, const ViewOptions *options,
                                        ViewCommand command, bool should_extend_selection, uint32_t page_row_count,
                                        ViewEditKind run_kind) {
    if (command <= ViewCommand::MoveDocumentEnd) {
        uint32_t moved_page_row_count = 0;
        ViewResult result = view_move_carets(view, document, layout, command, should_extend_selection, page_row_count,
                                             &moved_page_row_count);
        if (moved_page_row_count > 0) {
            view_scroll_rows(view, layout,
                             command == ViewCommand::MovePageDown ? (double)moved_page_row_count
                                                                  : -(double)moved_page_row_count,
                             clamp<uint32_t>(page_row_count, 1, VIEW_ROW_COUNT_LIMIT));
        }
        return result;
    }
    switch (command) {
    case ViewCommand::SelectAll:
    case ViewCommand::SelectLines:
    case ViewCommand::SelectWord:
    case ViewCommand::AddCaretAbove:
    case ViewCommand::AddCaretBelow:
    case ViewCommand::KeepMainSelection: return view_change_selections(view, document, layout, command);
    case ViewCommand::DeleteLeft:
    case ViewCommand::DeleteRight:
        // Only these two continue the undo group of the same command before them.
        if (run_kind == (command == ViewCommand::DeleteLeft ? ViewEditKind::DeletingLeft : ViewEditKind::DeletingRight)) {
            view->last_edit_kind = run_kind;
        }
        return view_delete(view, document, layout, command);
    case ViewCommand::DeleteWordLeft:
    case ViewCommand::DeleteWordRight:
    case ViewCommand::DeleteToRowStart:
    case ViewCommand::DeleteToLineEnd: return view_delete(view, document, layout, command);
    case ViewCommand::InsertLineTerminator: return view_insert_line_terminator(view, document, options);
    case ViewCommand::Indent:
    case ViewCommand::Outdent:
    case ViewCommand::ToggleLineComment: return view_change_line_starts(view, document, layout, options, command);
    case ViewCommand::MoveLinesUp:
    case ViewCommand::MoveLinesDown:
    case ViewCommand::DuplicateLines: return view_move_lines(view, document, options, command);
    default: return ViewResult::NothingToDo;
    }
}

ViewResult view_execute_command(View *view, Document *document, const Layout *layout, const ViewOptions *options,
                                ViewCommand command, bool should_extend_selection, uint32_t page_row_count) {
    if (command >= ViewCommand::Count) return ViewResult::NothingToDo;
    view_follow_document(view, document);
    if (command == ViewCommand::Undo || command == ViewCommand::Redo) {
        return view_undo(view, document, command == ViewCommand::Redo);
    }
    if (document->is_undo_unfinished || document->is_redo_unfinished) return ViewResult::Refused;
    ViewEditKind run_kind = view->last_edit_kind;
    view->last_edit_kind = ViewEditKind::None;
    ViewResult result =
        view_dispatch_command(view, document, layout, options, command, should_extend_selection, page_row_count, run_kind);
    arena_rewind(&view->scratch, 0);
    if (result == ViewResult::Refused) {
        view->last_edit_kind = run_kind;
        return result;
    }
    bool keeps_preferred_cells = command == ViewCommand::MoveUp || command == ViewCommand::MoveDown ||
                                 command == ViewCommand::MovePageUp || command == ViewCommand::MovePageDown ||
                                 command == ViewCommand::AddCaretAbove || command == ViewCommand::AddCaretBelow;
    if (!keeps_preferred_cells) view_drop_preferred_cells(view);
    return result;
}
