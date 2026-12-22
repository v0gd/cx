#include "view/view_internal.h"

static bool view_is_run_kind(ViewEditKind kind) {
    return kind == ViewEditKind::Typing || kind == ViewEditKind::DeletingLeft || kind == ViewEditKind::DeletingRight;
}

// Forgets the oldest half of the undo records, at least one.
static void view_forget_undo_records(View *view) {
    uint64_t forgotten_count = (view->undo_records.count + 1) / 2;
    uint64_t forgotten_selection_count = forgotten_count < view->undo_records.count
                                             ? view->undo_records.items[forgotten_count].first_selection
                                             : view->undo_selections.count;
    array_remove(&view->undo_records, 0, forgotten_count);
    array_remove(&view->undo_selections, 0, forgotten_selection_count);
    for (uint64_t index = 0; index < view->undo_records.count; index += 1) {
        view->undo_records.items[index].first_selection -= (uint32_t)forgotten_selection_count;
    }
}

// Writes the selections of the view behind the selections the last undo record holds already.
static void view_append_undo_selections(View *view) {
    Selection *selections = array_append(&view->undo_selections, view->selections.count);
    ASSERT(selections != nullptr);
    memcpy(selections, view->selections.items, view->selections.count * sizeof(Selection));
}

// Opens the record of a new undo group with the selections of the view, which are the ones from
// before its first edit.
static void view_begin_undo_record(View *view, uint64_t undo_group, bool has_earlier_group, uint64_t earlier_group) {
    // The groups that were undone are gone from the document with this edit, and so are their records.
    while (view->undo_records.count > 0) {
        const ViewUndoRecord *last = &view->undo_records.items[view->undo_records.count - 1];
        if (has_earlier_group && last->undo_group <= earlier_group) break;
        view->undo_selections.count = last->first_selection;
        view->undo_records.count -= 1;
    }
    while (view->undo_records.count == view->undo_records.capacity ||
           view->undo_selections.capacity - view->undo_selections.count < 2 * (uint64_t)VIEW_SELECTION_LIMIT) {
        view_forget_undo_records(view);
    }
    ViewUndoRecord *record = array_append(&view->undo_records);
    record->undo_group = undo_group;
    record->first_selection = (uint32_t)view->undo_selections.count;
    record->selection_count = (uint32_t)view->selections.count;
    record->main_selection_index = view->main_selection_index;
    view_append_undo_selections(view);
}

// Replaces the selections from after the group in the last record by the selections of the view.
static void view_finish_undo_record(View *view) {
    ViewUndoRecord *record = &view->undo_records.items[view->undo_records.count - 1];
    view->undo_selections.count = (uint64_t)record->first_selection + record->selection_count;
    record->selection_count_after = (uint32_t)view->selections.count;
    record->main_selection_index_after = view->main_selection_index;
    view_append_undo_selections(view);
}

static Selection selection_snap(const Selection *selection, const Document *document, bool should_snap_carets_behind,
                                SegmentScan *scan, ViewWork *work) {
    Selection snapped = {};
    if (selection->anchor_offset == selection->caret_offset) {
        snapped.caret_offset = should_snap_carets_behind
                                   ? segment_scan_boundary_at_or_behind(scan, document, selection->caret_offset, work)
                                   : segment_scan_boundary_at_or_before(scan, document, selection->caret_offset, work);
        snapped.anchor_offset = snapped.caret_offset;
    } else if (selection->anchor_offset < selection->caret_offset) {
        snapped.anchor_offset = segment_scan_boundary_at_or_before(scan, document, selection->anchor_offset, work);
        snapped.caret_offset = segment_scan_boundary_at_or_behind(scan, document, selection->caret_offset, work);
    } else {
        snapped.caret_offset = segment_scan_boundary_at_or_before(scan, document, selection->caret_offset, work);
        snapped.anchor_offset = segment_scan_boundary_at_or_behind(scan, document, selection->anchor_offset, work);
    }
    return snapped;
}

void view_snap_selections(View *view, const Document *document, bool should_snap_carets_behind) {
    uint64_t scratch_used_size = view->scratch.used_size;
    SegmentScan *scan = arena_allocate_array<SegmentScan>(&view->scratch, 1);
    ASSERT(scan != nullptr);
    ViewWork work = {VIEW_WORK_LIMIT, false};
    uint64_t count = view->selections.count;
    uint64_t kept_count = 0;
    for (; kept_count < count; kept_count += 1) {
        Selection *selection = &view->selections.items[kept_count];
        Selection snapped = selection_snap(selection, document, should_snap_carets_behind, scan, &work);
        if (work.is_exhausted) break;
        *selection = snapped;
    }
    if (kept_count < count) {
        uint64_t dropped_count = count - kept_count;
        if (view->main_selection_index >= kept_count) {
            ViewWork main_work = {UINT64_MAX, false};
            view->selections.items[kept_count] = selection_snap(&view->selections.items[view->main_selection_index],
                                                                document, should_snap_carets_behind, scan, &main_work);
            view->main_selection_index = (uint32_t)kept_count;
            kept_count += 1;
            dropped_count -= 1;
        }
        view->selections.count = kept_count;
        view->dropped_selection_count += dropped_count;
    }
    arena_rewind(&view->scratch, scratch_used_size);
    view_join_selections(view);
}

bool view_can_snap_selections(View *view, const Document *document) {
    bool is_ordinary = true;
    for (uint64_t index = 0; index < view->selections.count && is_ordinary; index += 1) {
        const Selection *selection = &view->selections.items[index];
        is_ordinary = view_offset_is_near_certain_start(document, selection->anchor_offset) &&
                      (selection->caret_offset == selection->anchor_offset ||
                       view_offset_is_near_certain_start(document, selection->caret_offset));
    }
    if (is_ordinary) return true;
    uint64_t scratch_used_size = view->scratch.used_size;
    SegmentScan *scan = arena_allocate_array<SegmentScan>(&view->scratch, 1);
    ASSERT(scan != nullptr);
    ViewWork work = {VIEW_WORK_LIMIT / 2, false};
    for (uint64_t index = 0; index < view->selections.count && !work.is_exhausted; index += 1) {
        selection_snap(&view->selections.items[index], document, false, scan, &work);
    }
    arena_rewind(&view->scratch, scratch_used_size);
    return !work.is_exhausted;
}

ViewResult view_apply_edits(View *view, Document *document, const DocumentEdit *edits, uint64_t edit_count,
                            ViewEditKind kind, const Selection *selections_after, uint64_t selection_count_after,
                            uint32_t main_selection_index_after, bool should_snap_carets_behind) {
    if (edit_count > DOCUMENT_EDITS_PER_CALL_LIMIT) return ViewResult::Refused;
    if (!view_can_snap_selections(view, document)) return ViewResult::Refused;
    bool has_earlier_group = document->applied_undo_record_count > 0;
    uint64_t earlier_group =
        has_earlier_group ? document->undo_records.items[document->applied_undo_record_count - 1].undo_group : 0;
    bool is_same_group =
        view_is_run_kind(kind) && kind == view->last_edit_kind && has_earlier_group && earlier_group == view->undo_group &&
        view->undo_group_edit_count + edit_count <= DOCUMENT_EDITS_PER_CALL_LIMIT && view->undo_records.count > 0 &&
        view->undo_records.items[view->undo_records.count - 1].undo_group == view->undo_group;
    uint64_t change_sequence_before = document->change_sequence;
    uint64_t undo_group = is_same_group ? view->undo_group : change_sequence_before + 1;
    if (!document_apply_edits(document, edits, edit_count, undo_group)) return ViewResult::Refused;

    if (!is_same_group) {
        view_begin_undo_record(view, undo_group, has_earlier_group, earlier_group);
        view->undo_group = undo_group;
        view->undo_group_edit_count = 0;
    }
    view->undo_group_edit_count += edit_count;
    view->last_edit_kind = kind;
    view->last_edit_nanoseconds = time_now_nanoseconds();
    view->followed_change_sequence = document->change_sequence;

    // From the change log and not from `edits`, so that these offsets are where they would be in
    // a view that only followed the document.
    view_move_scroll_and_pointer(view, document, change_sequence_before);

    view->selections.count = 0;
    Selection *selections = array_append(&view->selections, selection_count_after);
    ASSERT(selections != nullptr);
    memcpy(selections, selections_after, selection_count_after * sizeof(Selection));
    view->main_selection_index = main_selection_index_after;
    view_snap_selections(view, document, should_snap_carets_behind);
    view_finish_undo_record(view);
    return ViewResult::Ok;
}

String view_options_line_terminator(const ViewOptions *options) {
    return string_equals(options->line_terminator, string_literal("\r\n")) ? string_literal("\r\n") : string_literal("\n");
}

static bool is_indentation_byte(uint8_t byte) {
    return byte == ' ' || byte == '\t';
}

uint32_t view_indentation_unit(const ViewOptions *options, uint8_t *unit) {
    if (!options->should_indent_with_spaces) {
        unit[0] = '\t';
        return 1;
    }
    uint32_t indent_width = clamp<uint32_t>(options->indent_width, 1, VIEW_INDENT_WIDTH_LIMIT);
    memset(unit, ' ', indent_width);
    return indent_width;
}

// The bracket that closes `byte`, or 0 when `byte` is no opening bracket that indents in a
// document with these options.
static uint8_t view_closing_bracket(const ViewOptions *options, uint8_t byte) {
    uint8_t closing = byte == '{' ? '}' : (byte == '(' ? ')' : (byte == '[' ? ']' : 0));
    if (closing == 0 || string_find_byte(options->indent_increasing_characters, byte, 0) == INVALID_OFFSET) return 0;
    return closing;
}

// The bytes of indentation a closing bracket typed at `offset` takes away in front of it: none
// unless everything between the start of the line and `offset` is indentation.
static uint64_t view_outdented_size(const Document *document, const ViewOptions *options, uint64_t offset) {
    LineRange line_range = document_line_range(document, document_line_at_offset(document, offset));
    uint64_t size_before = offset - line_range.start_offset;
    if (size_before == 0 || size_before > VIEW_INDENTATION_SIZE_LIMIT) return 0;
    uint8_t bytes_before[VIEW_INDENTATION_SIZE_LIMIT];
    document_read(document, line_range.start_offset, bytes_before, size_before);
    for (uint64_t index = 0; index < size_before; index += 1) {
        if (!is_indentation_byte(bytes_before[index])) return 0;
    }
    if (bytes_before[size_before - 1] == '\t') return 1;
    uint64_t indent_width = clamp<uint32_t>(options->indent_width, 1, VIEW_INDENT_WIDTH_LIMIT);
    uint64_t size = 0;
    while (size < size_before && size < indent_width && bytes_before[size_before - 1 - size] == ' ') size += 1;
    return size;
}

ViewResult view_insert_text(View *view, Document *document, const ViewOptions *options, String text) {
    view_follow_document(view, document);
    if (document->is_undo_unfinished || document->is_redo_unfinished) return ViewResult::Refused;
    if (text.size > DOCUMENT_ADDED_SIZE_LIMIT) return ViewResult::Refused;
    uint64_t selection_count = view->selections.count;
    DocumentEdit *edits = arena_allocate_array<DocumentEdit>(&view->scratch, selection_count);
    Selection *selections_after = arena_allocate_array<Selection>(&view->scratch, selection_count);
    ASSERT(edits != nullptr && selections_after != nullptr);
    bool is_closing_bracket = false;
    if (text.size == 1) {
        const uint8_t opening_brackets[] = {'{', '(', '['};
        for (uint8_t opening : opening_brackets) {
            uint8_t closing = view_closing_bracket(options, opening);
            is_closing_bracket |= closing != 0 && closing == text.data[0];
        }
    }
    uint64_t edit_count = 0;
    uint64_t inserted_size = 0;
    uint64_t removed_size = 0;
    uint64_t previous_end_offset = 0;
    for (uint64_t index = 0; index < selection_count; index += 1) {
        const Selection *selection = &view->selections.items[index];
        uint64_t start_offset = selection_start_offset(selection);
        uint64_t end_offset = selection_end_offset(selection);
        if (is_closing_bracket) {
            // A caret further in front in the same indentation has taken its level already.
            uint64_t outdented_size = view_outdented_size(document, options, start_offset);
            start_offset -= minimum(outdented_size, start_offset - previous_end_offset);
        }
        if (end_offset > start_offset || text.size > 0) {
            edits[edit_count] = {start_offset, end_offset - start_offset, text};
            edit_count += 1;
        }
        inserted_size += text.size;
        selections_after[index].caret_offset = start_offset + inserted_size - removed_size;
        selections_after[index].anchor_offset = selections_after[index].caret_offset;
        removed_size += end_offset - start_offset;
        previous_end_offset = end_offset;
    }
    ViewResult result = ViewResult::NothingToDo;
    if (edit_count > 0) {
        result =
            view_apply_edits(view, document, edits, edit_count, text.size > 0 ? ViewEditKind::Typing : ViewEditKind::Other,
                             selections_after, selection_count, view->main_selection_index, true);
    }
    if (result == ViewResult::NothingToDo) view->last_edit_kind = ViewEditKind::None;
    if (result != ViewResult::Refused) view_drop_preferred_cells(view);
    arena_rewind(&view->scratch, 0);
    return result;
}

// The bytes a Delete command removes at an empty selection.
static void caret_deleted_range(const Document *document, const Layout *layout, const Selection *selection,
                                ViewCommand command, CaretRows *rows, ViewWork *work, uint64_t *start_offset,
                                uint64_t *end_offset) {
    uint64_t caret_offset = selection->caret_offset;
    *start_offset = caret_offset;
    *end_offset = caret_offset;
    switch (command) {
    case ViewCommand::DeleteLeft:
        *start_offset = segment_scan_boundary_before(&rows->segments, document, caret_offset, work);
        break;
    case ViewCommand::DeleteRight:
        *end_offset = segment_scan_boundary_behind(&rows->segments, document, caret_offset, work);
        break;
    case ViewCommand::DeleteWordLeft:
        *start_offset = segment_scan_word_start_before(&rows->segments, document, caret_offset, work);
        break;
    case ViewCommand::DeleteWordRight:
        *end_offset = segment_scan_word_end_behind(&rows->segments, document, caret_offset, work);
        break;
    case ViewCommand::DeleteToRowStart:
        view_caret_row(layout, selection, &rows->source, &rows->is_source_set, work);
        *start_offset = rows->source.row.start_offset < caret_offset
                            ? rows->source.row.start_offset
                            : segment_scan_boundary_before(&rows->segments, document, caret_offset, work);
        break;
    case ViewCommand::DeleteToLineEnd: {
        LineRange line_range = document_line_range(document, document_line_at_offset(document, caret_offset));
        *end_offset = caret_offset < line_range.content_end_offset ? line_range.content_end_offset : line_range.end_offset;
        break;
    }
    default: break;
    }
}

ViewResult view_delete(View *view, Document *document, const Layout *layout, ViewCommand command) {
    uint64_t selection_count = view->selections.count;
    DocumentEdit *edits = arena_allocate_array<DocumentEdit>(&view->scratch, selection_count);
    Selection *selections_after = arena_allocate_array<Selection>(&view->scratch, selection_count);
    ASSERT(edits != nullptr && selections_after != nullptr);
    CaretRows *rows = view_allocate_caret_rows(view);
    ViewWork work = {VIEW_WORK_LIMIT, false};
    uint64_t edit_count = 0;
    uint64_t removed_size = 0;
    uint64_t previous_end_offset = 0;
    for (uint64_t index = 0; index < selection_count && !work.is_exhausted; index += 1) {
        const Selection *selection = &view->selections.items[index];
        uint64_t start_offset = selection_start_offset(selection);
        uint64_t end_offset = selection_end_offset(selection);
        if (start_offset == end_offset) {
            caret_deleted_range(document, layout, selection, command, rows, &work, &start_offset, &end_offset);
        }
        // Two carets in one word would both remove the part of it that lies before the first.
        start_offset = maximum(start_offset, previous_end_offset);
        end_offset = maximum(end_offset, start_offset);
        if (end_offset > start_offset) {
            edits[edit_count] = {start_offset, end_offset - start_offset, {}};
            edit_count += 1;
        }
        selections_after[index].caret_offset = start_offset - removed_size;
        selections_after[index].anchor_offset = selections_after[index].caret_offset;
        removed_size += end_offset - start_offset;
        previous_end_offset = end_offset;
    }
    ViewEditKind kind = command == ViewCommand::DeleteLeft
                            ? ViewEditKind::DeletingLeft
                            : (command == ViewCommand::DeleteRight ? ViewEditKind::DeletingRight : ViewEditKind::Other);
    ViewResult result = ViewResult::NothingToDo;
    if (work.is_exhausted) {
        result = ViewResult::Refused;
    } else if (edit_count > 0) {
        result = view_apply_edits(view, document, edits, edit_count, kind, selections_after, selection_count,
                                  view->main_selection_index, false);
    }
    arena_rewind(&view->scratch, 0);
    return result;
}

// An edit and a selection for every selection, the rows of the delete commands, and what
// InsertLineTerminator inserts at every caret: a line terminator, indentation and one level more,
// and between brackets a line terminator and the indentation again.
static_assert(VIEW_SELECTION_LIMIT * (sizeof(DocumentEdit) + sizeof(Selection) + 4 + 2 * VIEW_INDENTATION_SIZE_LIMIT +
                                      VIEW_INDENT_WIDTH_LIMIT) +
                  sizeof(CaretRows) + VIEW_SCRATCH_SHARED_SIZE <=
              VIEW_SCRATCH_SIZE);

ViewResult view_insert_line_terminator(View *view, Document *document, const ViewOptions *options) {
    uint64_t selection_count = view->selections.count;
    DocumentEdit *edits = arena_allocate_array<DocumentEdit>(&view->scratch, selection_count);
    Selection *selections_after = arena_allocate_array<Selection>(&view->scratch, selection_count);
    ASSERT(edits != nullptr && selections_after != nullptr);
    String terminator = view_options_line_terminator(options);
    uint8_t unit[VIEW_INDENT_WIDTH_LIMIT];
    uint32_t unit_size = view_indentation_unit(options, unit);
    uint64_t inserted_size = 0;
    uint64_t removed_size = 0;
    String previous_inserted = {};
    ViewResult result = ViewResult::Ok;
    for (uint64_t index = 0; index < selection_count; index += 1) {
        const Selection *selection = &view->selections.items[index];
        uint64_t start_offset = selection_start_offset(selection);
        uint64_t end_offset = selection_end_offset(selection);
        LineRange line_range = document_line_range(document, document_line_at_offset(document, start_offset));
        uint8_t line_start[VIEW_INDENTATION_SIZE_LIMIT];
        uint64_t line_start_size = minimum<uint64_t>(start_offset - line_range.start_offset, VIEW_INDENTATION_SIZE_LIMIT);
        document_read(document, line_range.start_offset, line_start, line_start_size);
        uint64_t indentation_size = 0;
        while (indentation_size < line_start_size && is_indentation_byte(line_start[indentation_size]))
            indentation_size += 1;

        uint8_t bytes_before[VIEW_INDENTATION_SIZE_LIMIT];
        uint64_t size_before = line_start_size;
        document_read(document, start_offset - size_before, bytes_before, size_before);
        while (size_before > 0 && is_indentation_byte(bytes_before[size_before - 1])) size_before -= 1;
        bool is_deeper =
            size_before > 0 && bytes_before[size_before - 1] < 0x80 &&
            string_find_byte(options->indent_increasing_characters, bytes_before[size_before - 1], 0) != INVALID_OFFSET;

        uint8_t closing_bracket =
            start_offset > line_range.start_offset && size_before == line_start_size && end_offset < document->size
                ? view_closing_bracket(options, bytes_before[size_before - 1])
                : 0;
        uint8_t byte_behind = 0;
        if (closing_bracket != 0) document_read(document, end_offset, &byte_behind, 1);
        bool is_between_brackets = closing_bracket != 0 && byte_behind == closing_bracket;

        uint64_t caret_line_size = terminator.size + indentation_size + (is_deeper ? unit_size : 0);
        uint64_t size = caret_line_size + (is_between_brackets ? terminator.size + indentation_size : 0);
        uint64_t used_size = view->scratch.used_size;
        uint8_t *bytes = arena_allocate(&view->scratch, size, 1);
        if (bytes == nullptr) {
            result = ViewResult::Refused;
            break;
        }
        memcpy(bytes, terminator.data, terminator.size);
        memcpy(bytes + terminator.size, line_start, indentation_size);
        if (is_deeper) memcpy(bytes + terminator.size + indentation_size, unit, unit_size);
        if (is_between_brackets) {
            memcpy(bytes + caret_line_size, terminator.data, terminator.size);
            memcpy(bytes + caret_line_size + terminator.size, line_start, indentation_size);
        }
        String inserted = {bytes, size};
        // Carets at the same depth share one copy, in the arena and in the document.
        if (string_equals(inserted, previous_inserted)) {
            arena_rewind(&view->scratch, used_size);
            inserted = previous_inserted;
        }
        previous_inserted = inserted;
        edits[index] = {start_offset, end_offset - start_offset, inserted};
        selections_after[index].caret_offset = start_offset + inserted_size - removed_size + caret_line_size;
        selections_after[index].anchor_offset = selections_after[index].caret_offset;
        inserted_size += size;
        removed_size += end_offset - start_offset;
    }
    if (result == ViewResult::Ok) {
        result = view_apply_edits(view, document, edits, selection_count, ViewEditKind::Other, selections_after,
                                  selection_count, view->main_selection_index, true);
    }
    arena_rewind(&view->scratch, 0);
    return result;
}

// The record of an undo group, or nullptr when the view has none: the group was not made by this
// view, or its record was forgotten.
static const ViewUndoRecord *view_find_undo_record(const View *view, uint64_t undo_group) {
    uint64_t low = 0;
    uint64_t high = view->undo_records.count;
    while (low < high) {
        uint64_t middle = low + (high - low) / 2;
        if (view->undo_records.items[middle].undo_group < undo_group) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    if (low == view->undo_records.count || view->undo_records.items[low].undo_group != undo_group) return nullptr;
    return &view->undo_records.items[low];
}

// Whether the selections a record holds for one side of its group fit the document. They do not
// when the group it names is not the one this view made.
static bool view_undo_record_is_usable(const Document *document, const Selection *selections, uint64_t selection_count,
                                       uint32_t main_selection_index) {
    if (selection_count == 0 || main_selection_index >= selection_count) return false;
    for (uint64_t index = 0; index < selection_count; index += 1) {
        if (selection_end_offset(&selections[index]) > document->size) return false;
        if (index > 0 && selection_start_offset(&selections[index]) <= selection_end_offset(&selections[index - 1]))
            return false;
    }
    return true;
}

ViewResult view_undo(View *view, Document *document, bool is_redo) {
    if (is_redo ? document->is_undo_unfinished : document->is_redo_unfinished) return ViewResult::Refused;
    bool is_continued = document->is_undo_unfinished || document->is_redo_unfinished;
    uint64_t undo_group = 0;
    DocumentUndoResult undo_result = is_redo ? document_redo(document, VIEW_UNDO_STEP_EDIT_LIMIT, &undo_group)
                                             : document_undo(document, VIEW_UNDO_STEP_EDIT_LIMIT, &undo_group);
    view->last_edit_kind = ViewEditKind::None;
    view_drop_preferred_cells(view);
    if (undo_result == DocumentUndoResult::NothingToDo) return ViewResult::NothingToDo;

    const ViewUndoRecord *record = view_find_undo_record(view, undo_group);
    const Selection *selections = nullptr;
    uint64_t selection_count = 0;
    uint32_t main_selection_index = 0;
    if (record != nullptr) {
        selections = view->undo_selections.items + record->first_selection + (is_redo ? record->selection_count : 0);
        selection_count = is_redo ? record->selection_count_after : record->selection_count;
        main_selection_index = is_redo ? record->main_selection_index_after : record->main_selection_index;
    }
    // Without a record the view is left with one caret at the end of the last text the steps
    // brought back; between the steps that caret holds the place.
    uint64_t restored_end_offset = is_continued && record == nullptr ? view->selections.items[0].caret_offset : 0;
    const DocumentChange *changes = nullptr;
    uint64_t change_count = 0;
    if (document_changes_since(document, view->followed_change_sequence, &changes, &change_count)) {
        for (uint64_t index = 0; index < change_count; index += 1) {
            restored_end_offset = maximum(view_offset_after_change(&changes[index], restored_end_offset),
                                          changes[index].offset + changes[index].inserted_size);
        }
    }
    // The selections that following leaves are replaced, at the last step at the latest, so none
    // that it gave up is missed.
    uint64_t dropped_selection_count = view->dropped_selection_count;
    view_follow_document(view, document);
    view->dropped_selection_count = dropped_selection_count;
    bool is_finished = undo_result == DocumentUndoResult::Finished;
    if (record != nullptr && is_finished &&
        view_undo_record_is_usable(document, selections, selection_count, main_selection_index)) {
        view->selections.count = 0;
        memcpy(array_append(&view->selections, selection_count), selections, selection_count * sizeof(Selection));
        view->main_selection_index = main_selection_index;
        view_drop_preferred_cells(view);
    } else if (record == nullptr || is_finished) {
        view->selections.count = 0;
        Selection *selection = array_append(&view->selections);
        selection->caret_offset = view_boundary_at_or_behind(document, restored_end_offset);
        selection->anchor_offset = selection->caret_offset;
        view->main_selection_index = 0;
    }
    return is_finished ? ViewResult::Ok : ViewResult::Unfinished;
}
