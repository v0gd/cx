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
// first cluster of a segment starts at its first byte. A boundary falls wherever utf8_decode begins
// a step, also between a code point and a combining mark that follows it; each part is then laid
// out as cluster_next sees it on its own, and so are the bytes of every row. An empty line has one
// empty segment, and a segment is at most SEGMENT_SIZE_LIMIT bytes long.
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
// "Occupies two cells" is meant as layout_cluster_cell_count gives it for the cluster where it
// stands in the row: a Text cluster of two cells, an escape of two digits, or a tab character two
// cells in front of its tab stop. An empty segment has one empty row, so every line has at least
// one row, also the last line of a document that ends with a newline.
//
// The narrowest wrap width is WRAP_CELL_COUNT_MINIMUM, the cells of the widest cluster: an escape
// of 6 digits (text/unicode.h). What the minimum protects is that no row has more cells than the
// wrap width, which is what lets a view that wraps do without horizontal scrolling; narrower, an
// escape would reach out of its row. Nothing else depends on it. A row holds at least one cluster
// at every width, so a segment has at most SEGMENT_STRIDE rows whatever the width is (a segment
// longer than SEGMENT_STRIDE bytes begins with a code point of as many bytes more), and that
// worst case is reached at every width by tab characters as wide as the row. A segment of letters
// alone has SEGMENT_STRIDE / wrap width rows, rounded up: 1365 at the minimum. The work does not
// grow with narrower rows: laying a segment out is O(SEGMENT_SIZE_LIMIT) at every width, and a
// frame of n rows lays out at most n segments, fewer the more rows a segment has.
// A line terminator is never part of a row: the rows of a line cover its bytes up to
// LineRange.content_end_offset, which excludes the "\n" and a "\r" directly before it. Any other
// "\r" is content and is shown as an escape.
//
// Order. A view shows the lines of the document in order. When ghost rows are shown, the base lines
// of a hunk stand directly above the hunk's first document line (or after the last document line,
// for lines removed at the end; these are then the last rows). Ghost lines are cut into segments
// and rows by the same rules. Ghost rows are shown when should_show_ghost_rows is set and there is
// a base document; otherwise the hunks only serve the two hunk lookups.
//
// Cost. No function looks at more than one segment or at more of a line than a few bytes around a
// segment boundary. With p pieces in the document and h hunks, every function is O(log p + log h +
// SEGMENT_SIZE_LIMIT) at worst, plus the scans document_line_range makes (text/document.h); where a
// function is cheaper, its comment says so. Nothing depends on the size of the document or of a line.

constexpr uint32_t SEGMENT_SIZE_LIMIT = 8192;
constexpr uint32_t SEGMENT_STRIDE = SEGMENT_SIZE_LIMIT - 3;
constexpr uint32_t WRAP_CELL_COUNT_MINIMUM = 6;
// A line has at most this many segments (35 TB); bytes of a line behind them are not shown.
constexpr uint32_t LINE_SEGMENT_LIMIT = UINT32_MAX;
// A larger Layout.tab_width counts as this. It keeps the cells of a row at or below 2^23, which a
// float still tells apart to half a cell.
constexpr uint32_t LAYOUT_TAB_WIDTH_LIMIT = 1024;

struct Layout {
    // Never null.
    const Document *document;
    // The file as it is at the base, never edited; null when the file is not in the base or
    // nothing is compared.
    const Document *base_document;
    // Every hunk lies inside both documents as they are at each call: its base lines end at or
    // below the line count of the base document, its document lines at or below that of the
    // document. Hunks ascend without touching; without a base document no hunk has base lines.
    // The caller keeps this true with diff_hunks_apply_change after every change of the document,
    // before it uses the layout again, and passes no hunks when it missed a change. A hunk that
    // reaches outside a document is a broken invariant: no function checks for it, and the first
    // one that needs a line which does not exist stops in the ASSERT of document_line_range.
    const DiffHunk *hunks;
    uint32_t hunk_count;
    bool should_show_ghost_rows;
    // Cells per row; 0 when soft wrap is off. A value from 1 to WRAP_CELL_COUNT_MINIMUM - 1 counts
    // as WRAP_CELL_COUNT_MINIMUM, the narrowest row that every cluster fits into: there the rows
    // are wider than the caller asked for, and a caller that shows fewer cells cuts them off.
    uint32_t wrap_cell_count;
    // Cells between tab stops, 1 to LAYOUT_TAB_WIDTH_LIMIT; 0 counts as 1.
    uint32_t tab_width;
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
// inside a segment costs O(1) and a step into another segment costs O(SEGMENT_SIZE_LIMIT) with soft
// wrap and O(1) without, plus O(log pieces + log hunks) when it is a step into another line.
// A step to the next or the previous line of the same document reads at most 512 bytes around
// that line when the line and its line terminator are shorter than that and, on the way forward,
// lie in one piece; any other step into another line costs at most a document_line_range on top.
// It reads `layout` on every step; the layout and its documents must not change while the iterator
// is in use. An iterator needs no initialization before row_iterator_set and no cleanup.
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
// line, segment and row are each clamped, in this order and each on its own, and a ghost line that
// is not shown (not inside a hunk, or ghost rows are off) becomes the first row of the document
// line it would stand above. For a base line outside every hunk that is the document line it
// equals, as the hunks in front of it tell; a line that would stand behind the last document line
// becomes the first row of the last line.
// O(log pieces + log hunks), plus O(SEGMENT_SIZE_LIMIT) with soft wrap.
void row_iterator_set(RowIterator *iterator, const Layout *layout, RowPosition position);
// Positions the iterator on the row layout_row_at_offset gives, for the cost of that call alone.
void row_iterator_set_at_offset(RowIterator *iterator, const Layout *layout, uint64_t offset, bool should_prefer_row_end);
// The same for an iterator that stands on a row of its layout: when the row is in the segment the
// iterator is in, nothing is read or laid out, and the step costs O(log rows of the segment). How
// a caller that has many offsets in one segment lays the segment out once.
void row_iterator_move_to_offset(RowIterator *iterator, uint64_t offset, bool should_prefer_row_end);
// Row `row` of the segment the iterator is in, which has segment_row_count rows. O(1).
Row row_iterator_segment_row(const RowIterator *iterator, uint32_t row);
// Moves one row on or back. Returns false, leaving the iterator where it is, at the last or first row.
bool row_iterator_next(RowIterator *iterator);
bool row_iterator_previous(RowIterator *iterator);

// The row that shows the document byte at `offset`; never a ghost row. An offset that is the end of
// one row and the start of the next row of the same line belongs to the later row, or to the
// earlier one when `should_prefer_row_end`: that is how a caret stays at the end of the wrapped row
// it was moved to. The same holds where two segments of a line meet. An offset inside a line
// terminator belongs to the last row of its line, and the document size, like every larger offset,
// to the last row of the document.
// O(log pieces), plus O(SEGMENT_SIZE_LIMIT) with soft wrap.
RowPosition layout_row_at_offset(const Layout *layout, uint64_t offset, bool should_prefer_row_end);

// The bytes of a row, which is a row of this layout as the iterator gives it. They are copied to
// `scratch` (room for SEGMENT_SIZE_LIMIT bytes) only when they are not contiguous in memory. Valid
// until the next change of the document.
// O(log pieces + the size of the row).
String layout_row_text(const Layout *layout, const Row *row, uint8_t *scratch);

// The cells a cluster occupies when it starts at `cell` of its row: at least 1. O(1).
uint32_t layout_cluster_cell_count(const Layout *layout, Cluster cluster, uint32_t cell);

// The cell at which the cluster that starts at `offset_in_row` starts; for row_text.size, the cell
// after the last cluster. `offset_in_row` is a cluster boundary of the row; an offset inside a
// cluster gives the cell of that cluster, and one above row_text.size counts as row_text.size.
// `row_text` is what layout_row_text returns for a row. O(row_text.size).
uint32_t layout_cell_at_offset(const Layout *layout, String row_text, uint32_t offset_in_row);

// The cluster boundary of the row nearest to the horizontal position `cell`, which is measured in
// cells from the start of the row and may lie between cells or outside the row. A position inside a
// cluster goes to the nearer side, the later one when exactly in the middle. A position that is
// not a number counts as 0. O(row_text.size).
uint32_t layout_offset_at_cell(const Layout *layout, String row_text, float cell);

// Scrollbar arithmetic. A row's place in the content is expressed as a number in [0, 1]: the row's
// document line plus the fraction of the line's bytes that lie before the row, divided by the
// number of lines. Ghost rows share the place of the document line they stand above. A file that is
// one enormous line therefore still scrolls evenly.
//
// The line's bytes are its content without the line terminator. Ghost rows behind the last
// document line have the place 1, which no other row has. Places never decrease along the rows.
//
// Places are doubles. As long as the number of lines times the size of a line is below 2^50, the
// rows of that line have different places and layout_row_at_scroll_fraction finds each of them
// again from its place: in a document of 2^40 bytes that is every line shorter than a kilobyte,
// and a line of 2^40 bytes with up to a thousand lines around it. Beyond that neighbouring rows of
// the line share a place, and the row returned is one of those at the nearest place, not always
// the first of them.
// `row` is a row of this layout. O(log pieces) for a row of the document, O(log hunks) for a ghost row.
double layout_scroll_fraction_of_row(const Layout *layout, const Row *row);
// The row whose place is nearest to `scroll_fraction`, which is clamped to [0, 1] (not a number
// counts as 0); the earlier row when two are equally near, and the first row of those that share
// the place, so the first ghost row above a line instead of the line's first row.
// O(log pieces + log hunks), plus O(SEGMENT_SIZE_LIMIT) with soft wrap.
RowPosition layout_row_at_scroll_fraction(const Layout *layout, double scroll_fraction);

// The hunk that contains document line `line`, or whose removed lines stand directly above it;
// INVALID_INDEX when there is none. `line` is any number; the document's line count finds the hunk
// whose lines were removed at the end of the document. Does not depend on should_show_ghost_rows.
// O(log hunks).
uint32_t layout_hunk_at_document_line(const Layout *layout, uint64_t line);
// The hunk that contains base line `line`, which is any number; INVALID_INDEX when there is none.
// O(log hunks).
uint32_t layout_hunk_at_base_line(const Layout *layout, uint64_t line);
