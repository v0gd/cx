#include "view/view_internal.h"

// A run of lines that selections touch.
struct LineBlock {
    uint64_t first_line;
    uint64_t last_line;
};

// Indent at carets: an edit and a selection for every caret, and the rows.
static_assert(VIEW_SELECTION_LIMIT * (sizeof(DocumentEdit) + sizeof(Selection)) + sizeof(CaretRows) +
                  VIEW_SCRATCH_SHARED_SIZE <=
              VIEW_SCRATCH_SIZE);
// Indent with a selection, Outdent and ToggleLineComment: a block and a selection for every
// selection, an edit and a line range for every line.
static_assert(VIEW_SELECTION_LIMIT * (sizeof(LineBlock) + sizeof(Selection)) +
                  DOCUMENT_EDITS_PER_CALL_LIMIT * (sizeof(DocumentEdit) + sizeof(LineRange)) + VIEW_SCRATCH_SHARED_SIZE <=
              VIEW_SCRATCH_SIZE);
// MoveLinesUp, MoveLinesDown and DuplicateLines: a block, two edits and a selection for every
// selection, and the copied bytes.
static_assert(VIEW_SELECTION_LIMIT * (sizeof(LineBlock) + 2 * sizeof(DocumentEdit) + sizeof(Selection)) +
                  VIEW_COPIED_SIZE_LIMIT + VIEW_SCRATCH_SHARED_SIZE <=
              VIEW_SCRATCH_SIZE);

static bool is_indentation_byte(uint8_t byte) {
    return byte == ' ' || byte == '\t';
}

static LineBlock selection_touched_lines(const Document *document, const Selection *selection) {
    uint64_t start_offset = selection_start_offset(selection);
    uint64_t end_offset = selection_end_offset(selection);
    // A line lookup is what a caret costs here when its line is long.
    uint64_t first_line = document_line_at_offset(document, start_offset);
    LineBlock block = {first_line, end_offset == start_offset ? first_line : document_line_at_offset(document, end_offset)};
    if (block.last_line > block.first_line && document_line_range(document, block.last_line).start_offset == end_offset) {
        block.last_line -= 1;
    }
    return block;
}

// The lines the selections touch as ascending blocks in view->scratch, each line in one block.
// Blocks that follow each other without a line between them are one block when
// `should_join_adjacent_blocks`. `line_count` receives the number of lines in all blocks, which may
// be anything: the caller compares it with what it can edit before it walks the lines.
static LineBlock *view_collect_line_blocks(View *view, const Document *document, bool should_join_adjacent_blocks,
                                           uint64_t *block_count, uint64_t *line_count) {
    LineBlock *blocks = arena_allocate_array<LineBlock>(&view->scratch, view->selections.count);
    ASSERT(blocks != nullptr);
    *block_count = 0;
    *line_count = 0;
    for (uint64_t index = 0; index < view->selections.count; index += 1) {
        LineBlock touched = selection_touched_lines(document, &view->selections.items[index]);
        LineBlock *last = *block_count > 0 ? &blocks[*block_count - 1] : nullptr;
        if (last != nullptr && touched.first_line <= last->last_line + (should_join_adjacent_blocks ? 1 : 0)) {
            if (touched.last_line > last->last_line) {
                *line_count += touched.last_line - last->last_line;
                last->last_line = touched.last_line;
            }
            continue;
        }
        blocks[*block_count] = touched;
        *block_count += 1;
        *line_count += touched.last_line - touched.first_line + 1;
    }
    return blocks;
}

// Where the ends of the selections are after ascending `edits` that are no two at one offset. An
// empty selection at an offset where bytes are only inserted goes behind them; the ends of other
// selections stay in front. O(selections + edits).
static void view_move_selections_through_edits(const View *view, const DocumentEdit *edits, uint64_t edit_count,
                                               Selection *selections_after) {
    uint64_t edit_index = 0;
    uint64_t inserted_size = 0;
    uint64_t removed_size = 0;
    for (uint64_t index = 0; index < view->selections.count; index += 1) {
        const Selection *selection = &view->selections.items[index];
        bool is_empty = selection->anchor_offset == selection->caret_offset;
        uint64_t offsets[2] = {selection_start_offset(selection), selection_end_offset(selection)};
        for (uint32_t end = 0; end < 2; end += 1) {
            uint64_t offset = offsets[end];
            while (edit_index < edit_count) {
                const DocumentEdit *edit = &edits[edit_index];
                uint64_t removed_end_offset = edit->offset + edit->removed_size;
                bool is_edit_in_front =
                    removed_end_offset < offset || (removed_end_offset == offset && (edit->removed_size > 0 || is_empty));
                if (!is_edit_in_front) break;
                inserted_size += edit->inserted.size;
                removed_size += edit->removed_size;
                edit_index += 1;
            }
            if (edit_index < edit_count && edits[edit_index].offset < offset) offset = edits[edit_index].offset;
            offsets[end] = offset + inserted_size - removed_size;
        }
        bool is_caret_at_end = selection->caret_offset >= selection->anchor_offset;
        selections_after[index] = {};
        selections_after[index].anchor_offset = offsets[is_caret_at_end ? 0 : 1];
        selections_after[index].caret_offset = offsets[is_caret_at_end ? 1 : 0];
    }
}

// The first bytes of a line's content, at most `capacity`.
static String line_read_start(const Document *document, const LineRange *line_range, uint8_t *bytes, uint64_t capacity) {
    uint64_t size = minimum(line_range->content_end_offset - line_range->start_offset, capacity);
    document_read(document, line_range->start_offset, bytes, size);
    return {bytes, size};
}

static uint64_t text_indentation_size(String text) {
    uint64_t size = 0;
    while (size < text.size && size < VIEW_INDENTATION_SIZE_LIMIT && is_indentation_byte(text.data[size])) size += 1;
    return size;
}

// Inserts at every caret a tab character, or the spaces that reach the next indentation level.
static ViewResult view_indent_carets(View *view, Document *document, const Layout *layout, const ViewOptions *options) {
    uint64_t selection_count = view->selections.count;
    DocumentEdit *edits = arena_allocate_array<DocumentEdit>(&view->scratch, selection_count);
    Selection *selections_after = arena_allocate_array<Selection>(&view->scratch, selection_count);
    ASSERT(edits != nullptr && selections_after != nullptr);
    uint8_t unit[VIEW_INDENT_WIDTH_LIMIT];
    uint32_t indent_width = view_indentation_unit(options, unit);
    // Without soft wrap a row is a segment, and the cell of a caret the one it has in its segment.
    Layout unwrapped_layout = *layout;
    unwrapped_layout.wrap_cell_count = 0;
    CaretRows *rows = view_allocate_caret_rows(view);
    ViewWork work = {VIEW_WORK_LIMIT, false};
    uint64_t inserted_size = 0;
    for (uint64_t index = 0; index < selection_count && !work.is_exhausted; index += 1) {
        uint64_t caret_offset = view->selections.items[index].caret_offset;
        uint64_t size = 1;
        if (options->should_indent_with_spaces) {
            if (rows->is_source_set) {
                row_iterator_move_to_offset(&rows->source, caret_offset, true);
            } else {
                row_iterator_set_at_offset(&rows->source, &unwrapped_layout, caret_offset, true);
            }
            rows->is_source_set = true;
            const Row *row = &rows->source.row;
            row_scan_open(&rows->source_scan, &unwrapped_layout, row);
            uint32_t offset_in_row = (uint32_t)(minimum(caret_offset, row->end_offset) - row->start_offset);
            uint32_t cell = row_scan_cell_at_offset(&rows->source_scan, &unwrapped_layout, offset_in_row, &work);
            size = indent_width - cell % indent_width;
        }
        edits[index] = {caret_offset, 0, {unit, size}};
        inserted_size += size;
        selections_after[index].caret_offset = caret_offset + inserted_size;
        selections_after[index].anchor_offset = selections_after[index].caret_offset;
    }
    if (work.is_exhausted) return ViewResult::Refused;
    return view_apply_edits(view, document, edits, selection_count, ViewEditKind::Other, selections_after, selection_count,
                            view->main_selection_index, true);
}

ViewResult view_change_line_starts(View *view, Document *document, const Layout *layout, const ViewOptions *options,
                                   ViewCommand command) {
    bool has_only_carets = true;
    for (uint64_t index = 0; index < view->selections.count && has_only_carets; index += 1) {
        has_only_carets = view->selections.items[index].anchor_offset == view->selections.items[index].caret_offset;
    }
    if (command == ViewCommand::Indent && has_only_carets) return view_indent_carets(view, document, layout, options);
    String prefix = options->line_comment_prefix;
    bool is_comment = command == ViewCommand::ToggleLineComment;
    if (is_comment && (prefix.size == 0 || prefix.size > VIEW_LINE_COMMENT_PREFIX_SIZE_LIMIT))
        return ViewResult::NothingToDo;

    uint64_t block_count = 0;
    uint64_t line_count = 0;
    const LineBlock *blocks = view_collect_line_blocks(view, document, false, &block_count, &line_count);
    if (line_count > DOCUMENT_EDITS_PER_CALL_LIMIT) return ViewResult::Refused;
    DocumentEdit *edits = arena_allocate_array<DocumentEdit>(&view->scratch, line_count);
    Selection *selections_after = arena_allocate_array<Selection>(&view->scratch, view->selections.count);
    ASSERT(edits != nullptr && selections_after != nullptr);
    uint8_t unit[VIEW_INDENT_WIDTH_LIMIT];
    uint32_t unit_size = view_indentation_unit(options, unit);
    uint32_t indent_width = clamp<uint32_t>(options->indent_width, 1, VIEW_INDENT_WIDTH_LIMIT);
    uint8_t comment_start[VIEW_LINE_COMMENT_PREFIX_SIZE_LIMIT + 1];
    if (is_comment) {
        memcpy(comment_start, prefix.data, prefix.size);
        comment_start[prefix.size] = ' ';
    }

    // For ToggleLineComment the first pass decides between commenting out and in, and the second
    // makes the edits; the other commands need only the second. The first pass keeps where the
    // lines are, which is most of what a pass costs in long lines.
    LineRange *line_ranges = is_comment ? arena_allocate_array<LineRange>(&view->scratch, line_count) : nullptr;
    ASSERT(!is_comment || line_ranges != nullptr);
    bool has_text = false;
    bool is_all_commented = true;
    uint64_t edit_count = 0;
    for (uint32_t pass = is_comment ? 0 : 1; pass < 2; pass += 1) {
        uint64_t line_index = 0;
        for (uint64_t block_index = 0; block_index < block_count; block_index += 1) {
            for (uint64_t line = blocks[block_index].first_line; line <= blocks[block_index].last_line; line += 1) {
                LineRange line_range =
                    is_comment && pass == 1 ? line_ranges[line_index] : document_line_range(document, line);
                if (is_comment) line_ranges[line_index] = line_range;
                line_index += 1;
                uint8_t bytes[VIEW_INDENTATION_SIZE_LIMIT + VIEW_LINE_COMMENT_PREFIX_SIZE_LIMIT + 1];
                String start = line_read_start(document, &line_range, bytes, sizeof(bytes));
                uint64_t indentation_size = text_indentation_size(start);
                String text = {start.data + indentation_size, start.size - indentation_size};
                bool is_blank = indentation_size == line_range.content_end_offset - line_range.start_offset;
                bool is_commented = is_comment && string_starts_with(text, prefix);
                if (pass == 0) {
                    has_text |= !is_blank;
                    is_all_commented &= is_blank || is_commented;
                    continue;
                }
                DocumentEdit edit = {};
                if (command == ViewCommand::Indent) {
                    if (start.size > 0) edit = {line_range.start_offset, 0, {unit, unit_size}};
                } else if (command == ViewCommand::Outdent) {
                    uint64_t removed_size = 0;
                    if (start.size > 0 && start.data[0] == '\t') {
                        removed_size = 1;
                    } else {
                        while (removed_size < start.size && removed_size < indent_width && start.data[removed_size] == ' ') {
                            removed_size += 1;
                        }
                    }
                    edit = {line_range.start_offset, removed_size, {}};
                } else if (is_blank && has_text) {
                    continue;
                } else if (has_text && is_all_commented) {
                    bool has_space = text.size > prefix.size && text.data[prefix.size] == ' ';
                    edit = {line_range.start_offset + indentation_size, prefix.size + (has_space ? 1 : 0), {}};
                } else {
                    edit = {line_range.start_offset + indentation_size, 0, {comment_start, prefix.size + 1}};
                }
                if (edit.removed_size == 0 && edit.inserted.size == 0) continue;
                edits[edit_count] = edit;
                edit_count += 1;
            }
        }
    }
    if (edit_count == 0) return ViewResult::NothingToDo;
    view_move_selections_through_edits(view, edits, edit_count, selections_after);
    return view_apply_edits(view, document, edits, edit_count, ViewEditKind::Other, selections_after, view->selections.count,
                            view->main_selection_index, false);
}

// Copies document bytes [start_offset, end_offset) to `bytes` and returns where the copy ends.
static uint8_t *document_copy_bytes(const Document *document, uint64_t start_offset, uint64_t end_offset, uint8_t *bytes) {
    document_read(document, start_offset, bytes, end_offset - start_offset);
    return bytes + (end_offset - start_offset);
}

ViewResult view_move_lines(View *view, Document *document, const ViewOptions *options, ViewCommand command) {
    uint64_t block_count = 0;
    uint64_t line_count = 0;
    const LineBlock *blocks = view_collect_line_blocks(view, document, true, &block_count, &line_count);
    DocumentEdit *edits = arena_allocate_array<DocumentEdit>(&view->scratch, block_count * 2);
    Selection *selections_after = arena_allocate_array<Selection>(&view->scratch, view->selections.count);
    ASSERT(edits != nullptr && selections_after != nullptr);
    String default_terminator = view_options_line_terminator(options);
    uint64_t copied_size_left = VIEW_COPIED_SIZE_LIMIT;
    uint64_t edit_count = 0;
    uint64_t selection_index = 0;
    uint64_t inserted_size = 0;
    for (uint64_t block_index = 0; block_index < block_count; block_index += 1) {
        LineBlock block = blocks[block_index];
        LineRange first_range = document_line_range(document, block.first_line);
        LineRange last_range =
            block.last_line == block.first_line ? first_range : document_line_range(document, block.last_line);
        // What the offsets of the block's selections change by, and where an end goes that lies
        // behind the block's last line terminator, at the start of the line behind the block.
        uint64_t added_to_offsets = 0;
        uint64_t removed_from_offsets = 0;
        uint64_t offset_behind_block = last_range.end_offset;
        if (command == ViewCommand::DuplicateLines) {
            bool has_terminator = last_range.end_offset > last_range.content_end_offset;
            uint64_t terminator_size =
                has_terminator ? last_range.end_offset - last_range.content_end_offset : default_terminator.size;
            uint64_t block_size = last_range.content_end_offset - first_range.start_offset;
            if (terminator_size + block_size > copied_size_left) return ViewResult::Refused;
            uint8_t *bytes = arena_allocate(&view->scratch, terminator_size + block_size, 1);
            if (bytes == nullptr) return ViewResult::Refused;
            if (has_terminator) {
                document_read(document, last_range.content_end_offset, bytes, terminator_size);
            } else {
                memcpy(bytes, default_terminator.data, terminator_size);
            }
            copied_size_left -= terminator_size + block_size;
            document_copy_bytes(document, first_range.start_offset, last_range.content_end_offset, bytes + terminator_size);
            edits[edit_count] = {last_range.content_end_offset, 0, {bytes, terminator_size + block_size}};
            edit_count += 1;
            added_to_offsets = inserted_size + terminator_size + block_size;
            inserted_size += terminator_size + block_size;
            offset_behind_block = last_range.end_offset + added_to_offsets;
        } else if (command == ViewCommand::MoveLinesUp && block.first_line > 0) {
            LineRange above_range = document_line_range(document, block.first_line - 1);
            uint64_t above_size = above_range.end_offset - above_range.start_offset;
            if (above_size > copied_size_left) return ViewResult::Refused;
            uint8_t *bytes = arena_allocate(&view->scratch, above_size, 1);
            if (bytes == nullptr) return ViewResult::Refused;
            copied_size_left -= above_size;
            if (last_range.end_offset > last_range.content_end_offset) {
                document_copy_bytes(document, above_range.start_offset, above_range.end_offset, bytes);
            } else {
                // Behind a last line without a line terminator the line gives it its own.
                uint8_t *content =
                    document_copy_bytes(document, above_range.content_end_offset, above_range.end_offset, bytes);
                document_copy_bytes(document, above_range.start_offset, above_range.content_end_offset, content);
            }
            edits[edit_count] = {above_range.start_offset, above_size, {}};
            edits[edit_count + 1] = {last_range.end_offset, 0, {bytes, above_size}};
            edit_count += 2;
            removed_from_offsets = above_size;
            offset_behind_block = last_range.end_offset - above_size;
        } else if (command == ViewCommand::MoveLinesDown && block.last_line < document->newline_count) {
            LineRange below_range = document_line_range(document, block.last_line + 1);
            bool has_terminator = below_range.end_offset > below_range.content_end_offset;
            // A last line without a line terminator takes the one of the block's last line with it.
            uint64_t removed_start_offset = has_terminator ? below_range.start_offset : last_range.content_end_offset;
            uint64_t below_size = below_range.end_offset - removed_start_offset;
            if (below_size > copied_size_left) return ViewResult::Refused;
            uint8_t *bytes = arena_allocate(&view->scratch, below_size, 1);
            if (bytes == nullptr) return ViewResult::Refused;
            copied_size_left -= below_size;
            uint8_t *terminator = document_copy_bytes(document, below_range.start_offset, below_range.end_offset, bytes);
            if (!has_terminator)
                document_copy_bytes(document, last_range.content_end_offset, last_range.end_offset, terminator);
            edits[edit_count] = {first_range.start_offset, 0, {bytes, below_size}};
            edits[edit_count + 1] = {removed_start_offset, below_size, {}};
            edit_count += 2;
            added_to_offsets = below_size;
            offset_behind_block = below_range.end_offset;
        }
        for (; selection_index < view->selections.count; selection_index += 1) {
            const Selection *selection = &view->selections.items[selection_index];
            if (selection_start_offset(selection) > last_range.content_end_offset) break;
            Selection *moved = &selections_after[selection_index];
            *moved = {};
            moved->anchor_offset = selection->anchor_offset > last_range.content_end_offset
                                       ? offset_behind_block
                                       : selection->anchor_offset + added_to_offsets - removed_from_offsets;
            moved->caret_offset = selection->caret_offset > last_range.content_end_offset
                                      ? offset_behind_block
                                      : selection->caret_offset + added_to_offsets - removed_from_offsets;
        }
    }
    if (edit_count == 0) return ViewResult::NothingToDo;
    return view_apply_edits(view, document, edits, edit_count, ViewEditKind::Other, selections_after, view->selections.count,
                            view->main_selection_index, false);
}
