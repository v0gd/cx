#include "view/layout.h"

constexpr uint64_t NEXT_LINE_SCAN_SIZE = 512;
constexpr uint64_t PREVIOUS_LINE_SCAN_SIZE = 512;

static uint32_t layout_wrap_cell_count(const Layout *layout) {
    if (layout->wrap_cell_count == 0) return 0;
    return maximum(layout->wrap_cell_count, WRAP_CELL_COUNT_MINIMUM);
}

uint32_t layout_cluster_cell_count(const Layout *layout, Cluster cluster, uint32_t cell) {
    if (cluster.kind != ClusterKind::TabCharacter) return maximum<uint32_t>(cluster.cell_count, 1);
    uint32_t tab_width = clamp<uint32_t>(layout->tab_width, 1, LAYOUT_TAB_WIDTH_LIMIT);
    uint32_t cell_count = tab_width - cell % tab_width;
    uint32_t wrap_cell_count = layout_wrap_cell_count(layout);
    if (wrap_cell_count == 0) return cell_count;
    if (cell >= wrap_cell_count) return 1;
    return minimum(cell_count, wrap_cell_count - cell);
}

static uint32_t line_segment_count(uint64_t content_size) {
    uint64_t segment_count = (content_size + SEGMENT_STRIDE - 1) / SEGMENT_STRIDE;
    return (uint32_t)clamp<uint64_t>(segment_count, 1, LINE_SEGMENT_LIMIT);
}

// `segment` may be the segment count, which gives the end of the last segment.
static uint64_t line_segment_start_offset(const Document *document, uint64_t content_start_offset,
                                          uint64_t content_end_offset, uint32_t segment) {
    if (segment == 0) return content_start_offset;
    uint64_t nominal_size = (uint64_t)segment * SEGMENT_STRIDE;
    if (nominal_size >= content_end_offset - content_start_offset) return content_end_offset;
    // A step never reaches across a newline, so stepping from the start of the document and from
    // the start of the line agree.
    return document_utf8_step_start(document, content_start_offset + nominal_size);
}

// True when cluster_next is known to return a Text cluster of one byte and one cell: nothing joins
// a printable ASCII byte that the end of the text or another ASCII byte follows.
static bool is_printable_ascii_cluster(const uint8_t *data, uint64_t available_size) {
    return data[0] >= 0x20 && data[0] < 0x7F && (available_size == 1 || data[1] < 0x80);
}

// Writes the start of each row of a segment and the segment size last; returns the number of rows.
// `row_offsets` has room for text.size + 1 offsets.
static uint32_t layout_measure_segment_rows(const Layout *layout, String text, uint16_t *row_offsets) {
    ASSERT(text.size <= SEGMENT_SIZE_LIMIT);
    uint32_t size = (uint32_t)text.size;
    uint32_t wrap_cell_count = layout_wrap_cell_count(layout);
    row_offsets[0] = 0;
    if (wrap_cell_count == 0 || size <= 1) {
        row_offsets[1] = (uint16_t)size;
        return 1;
    }
    uint32_t row_count = 0;
    uint32_t row_start_offset = 0;
    uint32_t offset = 0;
    uint32_t cell = 0;
    uint32_t place_offset = INVALID_INDEX;
    uint32_t place_cell = 0;
    while (offset < size) {
        uint32_t cluster_size = 1;
        uint32_t cell_count = 1;
        bool is_whitespace = text.data[offset] == ' ';
        if (!is_printable_ascii_cluster(text.data + offset, size - offset)) {
            Cluster cluster = cluster_next(text.data + offset, size - offset);
            cluster_size = cluster.size;
            cell_count = layout_cluster_cell_count(layout, cluster, cell);
            is_whitespace = cluster_class(cluster) == CodePointClass::Whitespace;
        }
        if (offset > row_start_offset && (cell >= wrap_cell_count || cell_count > wrap_cell_count - cell)) {
            // A row may end before a cluster of two cells, and for the one that does not fit that
            // is the last place there is. Before one that fits it never matters, because the place
            // after it is a later one.
            if (cell_count != 2 && place_offset != INVALID_INDEX) {
                // No tab character lies between that place and this cluster, because a row may end
                // after every tab character. The clusters in between therefore keep their cell
                // counts in the next row and need not be measured again.
                row_start_offset = place_offset;
                cell -= place_cell;
            } else {
                row_start_offset = offset;
                cell = 0;
            }
            row_count += 1;
            row_offsets[row_count] = (uint16_t)row_start_offset;
            place_offset = INVALID_INDEX;
            continue;
        }
        cell += cell_count;
        offset += cluster_size;
        if (cell_count == 2 || is_whitespace) {
            place_offset = offset;
            place_cell = cell;
        }
    }
    row_count += 1;
    row_offsets[row_count] = (uint16_t)size;
    return row_count;
}

// The bytes [start_offset, end_offset) of a document, at most SEGMENT_SIZE_LIMIT; copied to
// `scratch` only when they are not contiguous in memory.
static String document_segment_text(const Document *document, uint64_t start_offset, uint64_t end_offset, uint8_t *scratch) {
    uint64_t size = end_offset - start_offset;
    ASSERT(size <= SEGMENT_SIZE_LIMIT);
    String contiguous = document_contiguous_bytes(document, start_offset);
    if (contiguous.size >= size) return {contiguous.data, size};
    document_read(document, start_offset, scratch, size);
    return {scratch, size};
}

String layout_row_text(const Layout *layout, const Row *row, uint8_t *scratch) {
    const Document *document = row->position.is_ghost ? layout->base_document : layout->document;
    return document_segment_text(document, row->start_offset, row->end_offset, scratch);
}

// The last hunk whose document_first_line is at most `line`, or INVALID_INDEX.
static uint32_t layout_last_hunk_at_or_before_document_line(const Layout *layout, uint64_t line) {
    uint32_t low = 0;
    uint32_t high = layout->hunk_count;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        if (layout->hunks[middle].document_first_line <= line) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return low == 0 ? INVALID_INDEX : low - 1;
}

// The last hunk whose base_first_line is at most `line`, or INVALID_INDEX.
static uint32_t layout_last_hunk_at_or_before_base_line(const Layout *layout, uint64_t line) {
    uint32_t low = 0;
    uint32_t high = layout->hunk_count;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        if (layout->hunks[middle].base_first_line <= line) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return low == 0 ? INVALID_INDEX : low - 1;
}

uint32_t layout_hunk_at_document_line(const Layout *layout, uint64_t line) {
    uint32_t hunk_index = layout_last_hunk_at_or_before_document_line(layout, line);
    if (hunk_index == INVALID_INDEX) return INVALID_INDEX;
    const DiffHunk *hunk = &layout->hunks[hunk_index];
    uint64_t line_in_hunk = line - hunk->document_first_line;
    if (line_in_hunk < hunk->document_line_count) return hunk_index;
    return line_in_hunk == 0 && hunk->base_line_count > 0 ? hunk_index : INVALID_INDEX;
}

uint32_t layout_hunk_at_base_line(const Layout *layout, uint64_t line) {
    uint32_t hunk_index = layout_last_hunk_at_or_before_base_line(layout, line);
    if (hunk_index == INVALID_INDEX) return INVALID_INDEX;
    const DiffHunk *hunk = &layout->hunks[hunk_index];
    return line - hunk->base_first_line < hunk->base_line_count ? hunk_index : INVALID_INDEX;
}

static bool layout_has_ghost_rows(const Layout *layout) {
    return layout->should_show_ghost_rows && layout->base_document != nullptr && layout->hunk_count > 0;
}

// The hunk whose ghost lines stand directly above document line `line`, which may be the line
// count; INVALID_INDEX when no ghost rows are shown there.
static uint32_t layout_ghost_hunk_above_document_line(const Layout *layout, uint64_t line) {
    if (!layout_has_ghost_rows(layout)) return INVALID_INDEX;
    uint32_t hunk_index = layout_last_hunk_at_or_before_document_line(layout, line);
    if (hunk_index == INVALID_INDEX) return INVALID_INDEX;
    const DiffHunk *hunk = &layout->hunks[hunk_index];
    return hunk->document_first_line == line && hunk->base_line_count > 0 ? hunk_index : INVALID_INDEX;
}

// The hunk whose ghost lines include base line `line`; INVALID_INDEX when that line is not shown.
static uint32_t layout_ghost_hunk_at_base_line(const Layout *layout, uint64_t line) {
    if (!layout_has_ghost_rows(layout)) return INVALID_INDEX;
    return layout_hunk_at_base_line(layout, line);
}

// The document line that base line `line` stands above when it is in a hunk, and the document line
// it equals otherwise; clamped to the last line of the document.
static uint64_t layout_document_line_at_base_line(const Layout *layout, uint64_t line) {
    uint64_t document_line = line;
    uint32_t hunk_index = layout_last_hunk_at_or_before_base_line(layout, line);
    if (hunk_index != INVALID_INDEX) {
        const DiffHunk *hunk = &layout->hunks[hunk_index];
        uint64_t line_in_hunk = line - hunk->base_first_line;
        document_line = hunk->document_first_line;
        if (line_in_hunk >= hunk->base_line_count) {
            uint64_t line_count_behind_hunk = line_in_hunk - hunk->base_line_count;
            if (__builtin_add_overflow(document_line, hunk->document_line_count, &document_line) ||
                __builtin_add_overflow(document_line, line_count_behind_hunk, &document_line)) {
                document_line = UINT64_MAX;
            }
        }
    }
    return minimum(document_line, layout->document->newline_count);
}

static const Document *row_iterator_document(const RowIterator *iterator) {
    return iterator->row.position.is_ghost ? iterator->layout->base_document : iterator->layout->document;
}

Row row_iterator_segment_row(const RowIterator *iterator, uint32_t row) {
    Row segment_row = iterator->row;
    segment_row.position.row = row;
    segment_row.start_offset = iterator->segment_start_offset + iterator->segment_row_offsets[row];
    segment_row.end_offset = iterator->segment_start_offset + iterator->segment_row_offsets[row + 1];
    segment_row.is_line_start = segment_row.position.segment == 0 && row == 0;
    segment_row.is_line_end =
        segment_row.position.segment + 1 == iterator->segment_count && row + 1 == iterator->segment_row_count;
    return segment_row;
}

static void row_iterator_select_row(RowIterator *iterator, uint32_t row) {
    iterator->row = row_iterator_segment_row(iterator, row);
}

static void row_iterator_load_segment(RowIterator *iterator, uint32_t segment) {
    const Document *document = row_iterator_document(iterator);
    uint64_t start_offset =
        line_segment_start_offset(document, iterator->line_content_start_offset, iterator->line_content_end_offset, segment);
    uint64_t end_offset = line_segment_start_offset(document, iterator->line_content_start_offset,
                                                    iterator->line_content_end_offset, segment + 1);
    iterator->row.position.segment = segment;
    iterator->segment_start_offset = start_offset;
    if (layout_wrap_cell_count(iterator->layout) == 0) {
        iterator->segment_row_offsets[0] = 0;
        iterator->segment_row_offsets[1] = (uint16_t)(end_offset - start_offset);
        iterator->segment_row_count = 1;
        return;
    }
    uint8_t scratch[SEGMENT_SIZE_LIMIT];
    String text = document_segment_text(document, start_offset, end_offset, scratch);
    iterator->segment_row_count = layout_measure_segment_rows(iterator->layout, text, iterator->segment_row_offsets);
}

static void row_iterator_load_line(RowIterator *iterator, uint64_t line, bool is_ghost) {
    iterator->row.position.line = line;
    iterator->row.position.is_ghost = is_ghost;
    LineRange range = document_line_range(row_iterator_document(iterator), line);
    iterator->line_content_start_offset = range.start_offset;
    iterator->line_content_end_offset = range.content_end_offset;
    iterator->segment_count = line_segment_count(range.content_end_offset - range.start_offset);
}

// Moves from a line that is not the last one of its document to the line behind it. The newline of
// an ordinary line is found by looking at the bytes behind the current line, which costs a fraction
// of the general lookup by line number.
static void row_iterator_load_next_line(RowIterator *iterator) {
    const Document *document = row_iterator_document(iterator);
    uint64_t line = iterator->row.position.line + 1;
    String bytes = document_contiguous_bytes(document, iterator->line_content_end_offset);
    if (bytes.size == 0) {
        row_iterator_load_line(iterator, line, iterator->row.position.is_ghost);
        return;
    }
    uint64_t terminator_size = bytes.data[0] == '\n' ? 1 : 2;
    uint64_t start_offset = iterator->line_content_end_offset + terminator_size;
    if (bytes.size > terminator_size) {
        bytes = {bytes.data + terminator_size, bytes.size - terminator_size};
    } else {
        bytes = document_contiguous_bytes(document, start_offset);
    }
    uint64_t scanned_size = minimum(bytes.size, NEXT_LINE_SCAN_SIZE);
    // At the end of the document there are no bytes, and memchr must not be given a null pointer.
    const uint8_t *newline = scanned_size > 0 ? (const uint8_t *)memchr(bytes.data, '\n', scanned_size) : nullptr;
    uint64_t content_size = scanned_size;
    if (newline != nullptr) {
        content_size = (uint64_t)(newline - bytes.data);
        if (content_size > 0 && newline[-1] == '\r') content_size -= 1;
    } else if (start_offset + scanned_size != document->size) {
        row_iterator_load_line(iterator, line, iterator->row.position.is_ghost);
        return;
    }
    iterator->row.position.line = line;
    iterator->line_content_start_offset = start_offset;
    iterator->line_content_end_offset = start_offset + content_size;
    iterator->segment_count = line_segment_count(content_size);
}

// Moves from a line that is not the first one of its document to the line in front of it. The start
// of an ordinary line is found by looking at the bytes in front of the current line: without this a
// step back would read a block of the document's newline table for every line, 50 times the bytes
// of a short line.
static void row_iterator_load_previous_line(RowIterator *iterator) {
    const Document *document = row_iterator_document(iterator);
    uint64_t line = iterator->row.position.line - 1;
    uint64_t end_offset = iterator->line_content_start_offset;
    uint64_t scanned_size = minimum(end_offset, PREVIOUS_LINE_SCAN_SIZE);
    uint64_t scan_start_offset = end_offset - scanned_size;
    uint8_t scratch[PREVIOUS_LINE_SCAN_SIZE];
    String bytes = document_contiguous_bytes(document, scan_start_offset);
    if (bytes.size < scanned_size) {
        document_read(document, scan_start_offset, scratch, scanned_size);
        bytes.data = scratch;
    }
    // The last byte scanned is the newline of the line looked for.
    uint64_t start = scanned_size - 1;
    while (start > 0 && bytes.data[start - 1] != '\n') start -= 1;
    if (start == 0 && scan_start_offset != 0) {
        row_iterator_load_line(iterator, line, iterator->row.position.is_ghost);
        return;
    }
    uint64_t content_end = scanned_size - 1;
    if (content_end > start && bytes.data[content_end - 1] == '\r') content_end -= 1;
    iterator->row.position.line = line;
    iterator->line_content_start_offset = scan_start_offset + start;
    iterator->line_content_end_offset = scan_start_offset + content_end;
    iterator->segment_count = line_segment_count(content_end - start);
}

void row_iterator_set(RowIterator *iterator, const Layout *layout, RowPosition position) {
    iterator->layout = layout;
    if (position.is_ghost) {
        if (layout->base_document != nullptr) position.line = minimum(position.line, layout->base_document->newline_count);
        if (layout_ghost_hunk_at_base_line(layout, position.line) == INVALID_INDEX) {
            position = {layout_document_line_at_base_line(layout, position.line), 0, 0, false};
        }
    }
    if (!position.is_ghost) position.line = minimum(position.line, layout->document->newline_count);
    row_iterator_load_line(iterator, position.line, position.is_ghost);
    row_iterator_load_segment(iterator, minimum(position.segment, iterator->segment_count - 1));
    row_iterator_select_row(iterator, minimum(position.row, iterator->segment_row_count - 1));
}

bool row_iterator_next(RowIterator *iterator) {
    const Layout *layout = iterator->layout;
    RowPosition position = iterator->row.position;
    if (position.row + 1 < iterator->segment_row_count) {
        row_iterator_select_row(iterator, position.row + 1);
        return true;
    }
    if (position.segment + 1 < iterator->segment_count) {
        row_iterator_load_segment(iterator, position.segment + 1);
        row_iterator_select_row(iterator, 0);
        return true;
    }
    uint64_t next_line;
    bool is_next_ghost;
    if (position.is_ghost) {
        uint32_t hunk_index = layout_ghost_hunk_at_base_line(layout, position.line);
        if (hunk_index == INVALID_INDEX) return false;
        const DiffHunk *hunk = &layout->hunks[hunk_index];
        if (position.line - hunk->base_first_line + 1 < hunk->base_line_count) {
            next_line = position.line + 1;
            is_next_ghost = true;
        } else if (hunk->document_first_line <= layout->document->newline_count) {
            next_line = hunk->document_first_line;
            is_next_ghost = false;
        } else {
            return false;
        }
    } else {
        uint32_t hunk_index = layout_ghost_hunk_above_document_line(layout, position.line + 1);
        if (hunk_index != INVALID_INDEX) {
            next_line = layout->hunks[hunk_index].base_first_line;
            is_next_ghost = true;
        } else if (position.line < layout->document->newline_count) {
            next_line = position.line + 1;
            is_next_ghost = false;
        } else {
            return false;
        }
    }
    if (is_next_ghost == position.is_ghost && next_line == position.line + 1) {
        row_iterator_load_next_line(iterator);
    } else {
        row_iterator_load_line(iterator, next_line, is_next_ghost);
    }
    row_iterator_load_segment(iterator, 0);
    row_iterator_select_row(iterator, 0);
    return true;
}

bool row_iterator_previous(RowIterator *iterator) {
    const Layout *layout = iterator->layout;
    RowPosition position = iterator->row.position;
    if (position.row > 0) {
        row_iterator_select_row(iterator, position.row - 1);
        return true;
    }
    if (position.segment > 0) {
        row_iterator_load_segment(iterator, position.segment - 1);
        row_iterator_select_row(iterator, iterator->segment_row_count - 1);
        return true;
    }
    uint64_t previous_line;
    bool is_previous_ghost;
    uint32_t hunk_index = position.is_ghost ? layout_ghost_hunk_at_base_line(layout, position.line)
                                            : layout_ghost_hunk_above_document_line(layout, position.line);
    if (position.is_ghost && hunk_index == INVALID_INDEX) return false;
    if (hunk_index != INVALID_INDEX && (!position.is_ghost || position.line > layout->hunks[hunk_index].base_first_line)) {
        const DiffHunk *hunk = &layout->hunks[hunk_index];
        previous_line = position.is_ghost ? position.line - 1 : hunk->base_first_line + hunk->base_line_count - 1;
        is_previous_ghost = true;
    } else {
        uint64_t document_line = position.is_ghost ? layout->hunks[hunk_index].document_first_line : position.line;
        if (document_line == 0) return false;
        previous_line = document_line - 1;
        is_previous_ghost = false;
    }
    if (is_previous_ghost == position.is_ghost && previous_line + 1 == position.line) {
        row_iterator_load_previous_line(iterator);
    } else {
        row_iterator_load_line(iterator, previous_line, is_previous_ghost);
    }
    row_iterator_load_segment(iterator, iterator->segment_count - 1);
    row_iterator_select_row(iterator, iterator->segment_row_count - 1);
    return true;
}

// The row of a segment that shows the byte at `offset_in_segment`, by the rule of layout_row_at_offset.
static uint32_t segment_row_at_offset(const uint16_t *row_offsets, uint32_t row_count, uint32_t offset_in_segment,
                                      bool should_prefer_row_end) {
    uint32_t low = 0;
    uint32_t high = row_count;
    while (high - low > 1) {
        uint32_t middle = low + (high - low) / 2;
        if (row_offsets[middle] <= offset_in_segment) {
            low = middle;
        } else {
            high = middle;
        }
    }
    if (low > 0 && row_offsets[low] == offset_in_segment && should_prefer_row_end) low -= 1;
    return low;
}

// Loads the segment of the line the iterator has loaded that shows `offset`, which lies in the
// line's content or at its end, and selects the row that shows it.
static void row_iterator_load_row_at_offset(RowIterator *iterator, uint64_t offset, bool should_prefer_row_end) {
    const Document *document = iterator->layout->document;
    uint64_t content_start_offset = iterator->line_content_start_offset;
    uint64_t content_end_offset = iterator->line_content_end_offset;
    uint32_t segment_count = iterator->segment_count;
    // Segment k starts at most 3 bytes in front of its nominal start, so the offset is in the
    // segment its nominal position names or at the start of the one behind it.
    uint32_t segment = (uint32_t)minimum<uint64_t>((offset - content_start_offset) / SEGMENT_STRIDE, segment_count - 1);
    uint64_t segment_start_offset = line_segment_start_offset(document, content_start_offset, content_end_offset, segment);
    uint64_t segment_end_offset = line_segment_start_offset(document, content_start_offset, content_end_offset, segment + 1);
    if (segment > 0 && offset == segment_start_offset && should_prefer_row_end) {
        segment -= 1;
    } else if (segment + 1 < segment_count &&
               (offset > segment_end_offset || (offset == segment_end_offset && !should_prefer_row_end))) {
        segment += 1;
    }
    row_iterator_load_segment(iterator, segment);
    // Only a line above LINE_SEGMENT_LIMIT has offsets behind its last segment.
    uint64_t segment_size = iterator->segment_row_offsets[iterator->segment_row_count];
    uint32_t offset_in_segment = (uint32_t)minimum(offset - iterator->segment_start_offset, segment_size);
    row_iterator_select_row(iterator, segment_row_at_offset(iterator->segment_row_offsets, iterator->segment_row_count,
                                                            offset_in_segment, should_prefer_row_end));
}

void row_iterator_set_at_offset(RowIterator *iterator, const Layout *layout, uint64_t offset, bool should_prefer_row_end) {
    const Document *document = layout->document;
    iterator->layout = layout;
    offset = minimum(offset, document->size);
    row_iterator_load_line(iterator, document_line_at_offset(document, offset), false);
    row_iterator_load_row_at_offset(iterator, minimum(offset, iterator->line_content_end_offset), should_prefer_row_end);
}

void row_iterator_move_to_offset(RowIterator *iterator, uint64_t offset, bool should_prefer_row_end) {
    uint64_t segment_start_offset = iterator->segment_start_offset;
    uint64_t segment_end_offset = segment_start_offset + iterator->segment_row_offsets[iterator->segment_row_count];
    bool is_first_segment = iterator->row.position.segment == 0;
    bool is_last_segment = iterator->row.position.segment + 1 == iterator->segment_count;
    // Where two segments meet, should_prefer_row_end says which of them shows the offset.
    bool is_in_segment =
        !iterator->row.position.is_ghost &&
        (offset > segment_start_offset ||
         (offset == segment_start_offset && (is_first_segment || !should_prefer_row_end))) &&
        (offset < segment_end_offset || (offset == segment_end_offset && (is_last_segment || should_prefer_row_end)));
    if (!is_in_segment) {
        row_iterator_set_at_offset(iterator, iterator->layout, offset, should_prefer_row_end);
        return;
    }
    row_iterator_select_row(iterator,
                            segment_row_at_offset(iterator->segment_row_offsets, iterator->segment_row_count,
                                                  (uint32_t)(offset - segment_start_offset), should_prefer_row_end));
}

// The row of document line `line` that shows `offset`, which lies in the line's content or at its end.
static void layout_find_row_in_line(const Layout *layout, uint64_t line, const LineRange *range, uint64_t offset,
                                    bool should_prefer_row_end, Row *row) {
    // An iterator is 16 KB; the caller's thread stack has room for it.
    RowIterator iterator;
    iterator.layout = layout;
    iterator.row.position.line = line;
    iterator.row.position.is_ghost = false;
    iterator.line_content_start_offset = range->start_offset;
    iterator.line_content_end_offset = range->content_end_offset;
    iterator.segment_count = line_segment_count(range->content_end_offset - range->start_offset);
    row_iterator_load_row_at_offset(&iterator, offset, should_prefer_row_end);
    *row = iterator.row;
}

RowPosition layout_row_at_offset(const Layout *layout, uint64_t offset, bool should_prefer_row_end) {
    const Document *document = layout->document;
    offset = minimum(offset, document->size);
    uint64_t line = document_line_at_offset(document, offset);
    LineRange range = document_line_range(document, line);
    Row row;
    layout_find_row_in_line(layout, line, &range, minimum(offset, range.content_end_offset), should_prefer_row_end, &row);
    return row.position;
}

uint32_t layout_cell_at_offset(const Layout *layout, String row_text, uint32_t offset_in_row) {
    uint32_t cell = 0;
    uint64_t offset = 0;
    while (offset < row_text.size) {
        Cluster cluster = cluster_next(row_text.data + offset, row_text.size - offset);
        if (offset + cluster.size > offset_in_row) break;
        cell += layout_cluster_cell_count(layout, cluster, cell);
        offset += cluster.size;
    }
    return cell;
}

uint32_t layout_offset_at_cell(const Layout *layout, String row_text, float cell) {
    // Also true for a NaN.
    if (!(cell > 0.0f)) return 0;
    uint32_t cluster_cell = 0;
    uint64_t offset = 0;
    while (offset < row_text.size) {
        Cluster cluster = cluster_next(row_text.data + offset, row_text.size - offset);
        uint32_t cell_count = layout_cluster_cell_count(layout, cluster, cluster_cell);
        if ((double)cell < (double)cluster_cell + (double)cell_count * 0.5) break;
        cluster_cell += cell_count;
        offset += cluster.size;
    }
    return (uint32_t)offset;
}

static double layout_scroll_fraction_in_line(const Layout *layout, uint64_t line, const LineRange *range, uint64_t offset) {
    uint64_t content_size = range->content_end_offset - range->start_offset;
    double line_fraction = 0.0;
    if (content_size > 0) {
        line_fraction = (double)(clamp(offset, range->start_offset, range->content_end_offset) - range->start_offset) /
                        (double)content_size;
    }
    return ((double)line + line_fraction) / (double)document_line_count(layout->document);
}

double layout_scroll_fraction_of_row(const Layout *layout, const Row *row) {
    const Document *document = layout->document;
    if (row->position.is_ghost) {
        uint32_t hunk_index = layout_hunk_at_base_line(layout, row->position.line);
        uint64_t line = hunk_index != INVALID_INDEX ? layout->hunks[hunk_index].document_first_line
                                                    : layout_document_line_at_base_line(layout, row->position.line);
        uint64_t line_count = document_line_count(document);
        return (double)minimum(line, line_count) / (double)line_count;
    }
    uint64_t line = minimum(row->position.line, document->newline_count);
    LineRange range = document_line_range(document, line);
    return layout_scroll_fraction_in_line(layout, line, &range, row->start_offset);
}

static double scroll_fraction_distance(double a, double b) {
    return a < b ? b - a : a - b;
}

RowPosition layout_row_at_scroll_fraction(const Layout *layout, double scroll_fraction) {
    const Document *document = layout->document;
    // Also true for a NaN.
    if (!(scroll_fraction > 0.0)) scroll_fraction = 0.0;
    if (scroll_fraction > 1.0) scroll_fraction = 1.0;
    uint64_t line_count = document_line_count(document);
    double place = scroll_fraction * (double)line_count;
    uint64_t line = minimum((uint64_t)place, line_count - 1);
    LineRange range = document_line_range(document, line);
    uint64_t content_size = range.content_end_offset - range.start_offset;
    double line_fraction = clamp(place - (double)line, 0.0, 1.0);
    uint64_t offset = range.start_offset + minimum((uint64_t)(line_fraction * (double)content_size), content_size);

    // The place lies in the row that shows the offset, so that row or the one behind it is nearest.
    Row row;
    layout_find_row_in_line(layout, line, &range, offset, false, &row);
    double row_distance =
        scroll_fraction_distance(layout_scroll_fraction_in_line(layout, line, &range, row.start_offset), scroll_fraction);
    uint64_t next_line = line;
    double next_fraction = layout_scroll_fraction_in_line(layout, line, &range, row.end_offset);
    if (row.is_line_end) {
        next_line = line + 1;
        next_fraction = (double)next_line / (double)line_count;
    }
    RowPosition position = row.position;
    if (scroll_fraction_distance(next_fraction, scroll_fraction) < row_distance) {
        if (next_line == line_count) {
            uint32_t hunk_index = layout_ghost_hunk_above_document_line(layout, line_count);
            if (hunk_index != INVALID_INDEX) return {layout->hunks[hunk_index].base_first_line, 0, 0, true};
        } else if (next_line != line) {
            position = {next_line, 0, 0, false};
        } else {
            uint64_t segment_end_offset =
                line_segment_start_offset(document, range.start_offset, range.content_end_offset, position.segment + 1);
            position = row.end_offset == segment_end_offset ? RowPosition{line, position.segment + 1, 0, false}
                                                            : RowPosition{line, position.segment, position.row + 1, false};
        }
    }
    if (position.segment == 0 && position.row == 0) {
        uint32_t hunk_index = layout_ghost_hunk_above_document_line(layout, position.line);
        if (hunk_index != INVALID_INDEX) return {layout->hunks[hunk_index].base_first_line, 0, 0, true};
    }
    return position;
}
