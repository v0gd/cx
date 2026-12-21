#pragma once

#include "base/base.h"
#include "diff/diff.h"
#include "text/document.h"
#include "text/unicode.h"

// Where text goes on the cell grid. Everything here is a pure function of a Layout: the document
// bytes, the hunks and two numbers (wrap width, tab width). No font is involved and nothing is
// stored, so there is nothing to invalidate and nothing that grows with the file.
//
// Segments. A line is cut into segments of at most SEGMENT_SIZE_LIMIT bytes, and no function here
// ever looks at more than one segment at a time: that is what keeps a line of a gigabyte as cheap
// as a line of eighty bytes. Segment k of a line nominally starts k * SEGMENT_STRIDE bytes into the
// line content and actually starts at utf8_step_start of that position, so a boundary never splits
// a code point and can be found without reading the line. A cluster never spans two segments: the
// first cluster of a segment starts at its first byte. An empty line has one empty segment.
//
// Rows. A segment occupies one row when soft wrap is off, so a line longer than one segment is
// always shown on several rows; that is the visible limit for huge lines. With soft wrap a segment
// occupies as many rows as it needs:
//   - A row holds clusters as long as their cells fit into the wrap width, and at least one.
//   - A row may end after a cluster of class Whitespace (cluster_class), and before or after a
//     cluster that occupies two cells. When a cluster does not fit, the row ends at the last such place
//     that lies after the row's first cluster and not after the start of the cluster that does not
//     fit; when there is none, it ends right before that cluster.
//   - A tab character occupies the cells up to the next multiple of the tab width, counted from
//     the start of its row, but never more than the cells left in a wrapped row and never less
//     than one.
// A line terminator is never part of a row.
//
// Order. A view shows the lines of the document in order. When ghost rows are shown, the base lines
// of a hunk stand directly above the hunk's first document line (or after the last document line,
// for lines removed at the end).

constexpr uint32_t SEGMENT_SIZE_LIMIT = 8192;
constexpr uint32_t SEGMENT_STRIDE = SEGMENT_SIZE_LIMIT - 3;
constexpr uint32_t WRAP_CELL_COUNT_MINIMUM = 16;

struct Layout {
    const Document *document;
    // The file as it is at the base, never edited; null when the file is not in the base or
    // nothing is compared.
    const Document *base_document;
    // Every hunk lies inside both documents, and hunks ascend without touching; without a base
    // document no hunk has base lines. The caller keeps this true with diff_hunks_apply_change and
    // passes no hunks when it missed a change.
    const DiffHunk *hunks;
    uint32_t hunk_count;
    bool should_show_ghost_rows;
    uint32_t wrap_cell_count;       // cells per row; 0 when soft wrap is off
    uint32_t tab_width;             // cells between tab stops, at least 1
};

struct RowPosition {
    uint64_t line;       // a line of the document, or of the base document when is_ghost
    uint32_t segment;    // index of the segment within the line
    uint32_t row;        // index of the row within the segment
    bool is_ghost;
};

struct Row {
    RowPosition position;
    uint64_t start_offset;   // in the document, or in the base document when position.is_ghost
    uint64_t end_offset;
    bool is_line_start;      // the first row of its line
    bool is_line_end;        // the last row of its line
};

// Walks rows in the order they are shown. It remembers the rows of the segment it is in, so a step
// inside a segment costs O(1) and a step into another segment costs O(SEGMENT_SIZE_LIMIT).
// It reads `layout` on every step; the layout and its documents must not change while the iterator
// is in use.
struct RowIterator {
    const Layout *layout;
    Row row;
    uint64_t line_content_start_offset;
    uint64_t line_content_end_offset;
    uint64_t segment_start_offset;
    uint32_t segment_count;       // of the line
    uint32_t segment_row_count;
    // Start of each row of the segment relative to segment_start_offset, and the segment size last.
    uint16_t segment_row_offsets[SEGMENT_SIZE_LIMIT + 1];
};

// Positions the iterator. A position that does not exist is moved to the nearest one that does:
// line, segment and row are each clamped, and a ghost line that is not shown (not inside a hunk,
// or ghost rows are off) becomes the first row of the document line it would stand above.
void row_iterator_set(RowIterator *iterator, const Layout *layout, RowPosition position);
// Moves one row on or back. Returns false, leaving the iterator where it is, at the last or first row.
bool row_iterator_next(RowIterator *iterator);
bool row_iterator_previous(RowIterator *iterator);

// The row that shows the document byte at `offset`. An offset that is the end of one row and the
// start of the next row of the same line belongs to the later row, or to the earlier one when
// `should_prefer_row_end`. The document size belongs to the last row.
RowPosition layout_row_at_offset(const Layout *layout, uint64_t offset, bool should_prefer_row_end);

// The bytes of a row. They are copied to `scratch` (room for SEGMENT_SIZE_LIMIT bytes) only when
// they are not contiguous in memory. Valid until the next change of the document.
String layout_row_text(const Layout *layout, const Row *row, uint8_t *scratch);

// The cells a cluster occupies when it starts at `cell` of its row.
uint32_t layout_cluster_cell_count(const Layout *layout, Cluster cluster, uint32_t cell);

// The cell at which the cluster that starts at `offset_in_row` starts; for row_text.size, the cell
// after the last cluster. `offset_in_row` is a cluster boundary of the row.
uint32_t layout_cell_at_offset(const Layout *layout, String row_text, uint32_t offset_in_row);

// The cluster boundary of the row nearest to the horizontal position `cell`, which is measured in
// cells from the start of the row and may lie between cells or outside the row. A position inside a
// cluster goes to the nearer side, the later one when exactly in the middle.
uint32_t layout_offset_at_cell(const Layout *layout, String row_text, float cell);

// Scrollbar arithmetic. A row's place in the content is expressed as a number in [0, 1]: the row's
// document line plus the fraction of the line's bytes that lie before the row, divided by the
// number of lines. Ghost rows share the place of the document line they stand above. A file that is
// one enormous line therefore still scrolls evenly.
double layout_scroll_fraction_of_row(const Layout *layout, const Row *row);
RowPosition layout_row_at_scroll_fraction(const Layout *layout, double scroll_fraction);

// The hunk that contains document line `line`, or whose removed lines stand directly above it;
// INVALID_INDEX when there is none.
uint32_t layout_hunk_at_document_line(const Layout *layout, uint64_t line);
// The hunk that contains base line `line`; INVALID_INDEX when there is none.
uint32_t layout_hunk_at_base_line(const Layout *layout, uint64_t line);
