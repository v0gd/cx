#include "test.h"

#include <math.h>
#include <time.h>
#include <cstdio>

#include "base/string.h"
#include "text/utf8.h"
#include "view/layout.h"

#ifdef NDEBUG
constexpr bool IS_OPTIMIZED_BUILD = true;
#else
constexpr bool IS_OPTIMIZED_BUILD = false;
#endif

// How many of the rows of a large layout a check looks at: all of `full_count` in the optimized
// plain run, a quarter in the debug and guarded runs, which are ten times slower.
static uint32_t scaled_count(uint32_t full_count) {
    return IS_OPTIMIZED_BUILD && !memory_is_guarded() ? full_count : full_count / 4;
}

// An oracle written from view/layout.h alone: it lays out a whole document naively into one flat
// list of rows, and every function of the layout is compared with what that list says.

struct OracleLine {
    uint64_t start_offset;
    uint64_t content_end_offset;
    uint64_t end_offset;
};

struct OracleText {
    String text;
    uint8_t *is_step_start;   // for every offset from 0 to text.size
    Array<OracleLine> lines;
};

struct OracleRow {
    Row row;
    double place;
};

struct Oracle {
    OracleText document;
    OracleText base;
    bool has_base;
    Array<DiffHunk> hunks;
    bool are_ghost_rows_shown;
    uint32_t wrap_cell_count;   // as it counts: 0 or at least WRAP_CELL_COUNT_MINIMUM
    uint32_t tab_width;         // as it counts: 1 to LAYOUT_TAB_WIDTH_LIMIT
    Array<OracleRow> rows;
    Array<uint64_t> document_line_first_rows;
    Array<uint64_t> base_line_first_rows;   // UINT64_MAX for a base line without ghost rows
};

constexpr uint64_t ORACLE_LINE_CAPACITY = 1 << 16;
constexpr uint64_t ORACLE_ROW_CAPACITY = 1 << 21;
constexpr uint64_t ORACLE_HUNK_CAPACITY = 1 << 12;

static void oracle_create(Oracle *oracle) {
    *oracle = {};
    oracle->document.lines = array_create<OracleLine>(ORACLE_LINE_CAPACITY);
    oracle->base.lines = array_create<OracleLine>(ORACLE_LINE_CAPACITY);
    oracle->hunks = array_create<DiffHunk>(ORACLE_HUNK_CAPACITY);
    oracle->rows = array_create<OracleRow>(ORACLE_ROW_CAPACITY);
    oracle->document_line_first_rows = array_create<uint64_t>(ORACLE_LINE_CAPACITY);
    oracle->base_line_first_rows = array_create<uint64_t>(ORACLE_LINE_CAPACITY);
}

static void oracle_destroy(Oracle *oracle) {
    array_destroy(&oracle->document.lines);
    array_destroy(&oracle->base.lines);
    array_destroy(&oracle->hunks);
    array_destroy(&oracle->rows);
    array_destroy(&oracle->document_line_first_rows);
    array_destroy(&oracle->base_line_first_rows);
    *oracle = {};
}

static void oracle_text_set(OracleText *oracle_text, String text, Arena *arena) {
    oracle_text->text = text;
    oracle_text->is_step_start = arena_allocate(arena, text.size + 1, 1);
    ASSERT(oracle_text->is_step_start != nullptr);
    for (uint64_t offset = 0; offset < text.size;) {
        oracle_text->is_step_start[offset] = 1;
        offset += utf8_decode(text.data + offset, text.size - offset).size;
    }
    oracle_text->is_step_start[text.size] = 1;
    array_clear(&oracle_text->lines);
    uint64_t line_start_offset = 0;
    for (uint64_t offset = 0; offset <= text.size; offset++) {
        if (offset < text.size && text.data[offset] != '\n') continue;
        OracleLine *line = array_append(&oracle_text->lines);
        ASSERT(line != nullptr);
        line->start_offset = line_start_offset;
        line->content_end_offset = offset;
        if (offset < text.size && offset > line_start_offset && text.data[offset - 1] == '\r') {
            line->content_end_offset = offset - 1;
        }
        line->end_offset = offset < text.size ? offset + 1 : offset;
        line_start_offset = offset + 1;
    }
}

static uint32_t oracle_cluster_cell_count(const Oracle *oracle, Cluster cluster, uint64_t cell) {
    if (cluster.kind != ClusterKind::TabCharacter) return cluster.cell_count;
    uint64_t cell_count = oracle->tab_width - cell % oracle->tab_width;
    if (oracle->wrap_cell_count != 0) {
        uint64_t cells_left = cell < oracle->wrap_cell_count ? oracle->wrap_cell_count - cell : 0;
        if (cell_count > cells_left) cell_count = cells_left;
    }
    return cell_count < 1 ? 1 : (uint32_t)cell_count;
}

static uint64_t oracle_segment_count(OracleLine line) {
    uint64_t content_size = line.content_end_offset - line.start_offset;
    return content_size == 0 ? 1 : (content_size + SEGMENT_STRIDE - 1) / SEGMENT_STRIDE;
}

static uint64_t oracle_segment_start_offset(const OracleText *oracle_text, OracleLine line, uint64_t segment) {
    if (segment >= oracle_segment_count(line)) return line.content_end_offset;
    uint64_t offset = line.start_offset + segment * SEGMENT_STRIDE;
    while (!oracle_text->is_step_start[offset]) offset -= 1;
    return offset;
}

// The end of the row that starts at `row_start_offset` inside the segment that ends at `segment_end_offset`.
static uint64_t oracle_row_end_offset(const Oracle *oracle, String text, uint64_t row_start_offset,
                                      uint64_t segment_end_offset) {
    if (oracle->wrap_cell_count == 0) return segment_end_offset;
    uint64_t cell = 0;
    uint64_t offset = row_start_offset;
    uint64_t last_place = UINT64_MAX;
    while (offset < segment_end_offset) {
        Cluster cluster = cluster_next(text.data + offset, segment_end_offset - offset);
        uint32_t cell_count = oracle_cluster_cell_count(oracle, cluster, cell);
        bool is_first_cluster = offset == row_start_offset;
        if (cell_count == 2 && !is_first_cluster) last_place = offset;
        if (!is_first_cluster && cell + cell_count > oracle->wrap_cell_count) {
            return last_place != UINT64_MAX ? last_place : offset;
        }
        cell += cell_count;
        offset += cluster.size;
        if (cell_count == 2 || cluster_class(cluster) == CodePointClass::Whitespace) last_place = offset;
    }
    return segment_end_offset;
}

static void oracle_append_line_rows(Oracle *oracle, const OracleText *oracle_text, uint64_t line_index, bool is_ghost,
                                    double line_place, double line_count) {
    OracleLine line = oracle_text->lines.items[line_index];
    uint64_t segment_count = oracle_segment_count(line);
    double content_size = (double)(line.content_end_offset - line.start_offset);
    for (uint64_t segment = 0; segment < segment_count; segment++) {
        uint64_t segment_start_offset = oracle_segment_start_offset(oracle_text, line, segment);
        uint64_t segment_end_offset = oracle_segment_start_offset(oracle_text, line, segment + 1);
        uint64_t row_start_offset = segment_start_offset;
        uint32_t row_index = 0;
        do {
            uint64_t row_end_offset = oracle_row_end_offset(oracle, oracle_text->text, row_start_offset, segment_end_offset);
            OracleRow *oracle_row = array_append(&oracle->rows);
            ASSERT(oracle_row != nullptr);
            oracle_row->row.position = {line_index, (uint32_t)segment, row_index, is_ghost};
            oracle_row->row.start_offset = row_start_offset;
            oracle_row->row.end_offset = row_end_offset;
            oracle_row->row.is_line_start = row_start_offset == line.start_offset;
            oracle_row->row.is_line_end = row_end_offset == line.content_end_offset;
            oracle_row->place = line_place;
            if (!is_ghost && content_size > 0) {
                oracle_row->place =
                    ((double)line_index + (double)(row_start_offset - line.start_offset) / content_size) / line_count;
            }
            row_start_offset = row_end_offset;
            row_index += 1;
        } while (row_start_offset < segment_end_offset);
    }
}

// `hunks` must already be in oracle->hunks; the texts stay valid while the oracle is used.
static void oracle_set(Oracle *oracle, String document_text, const String *base_text, bool should_show_ghost_rows,
                       uint32_t wrap_cell_count, uint32_t tab_width, Arena *arena) {
    oracle_text_set(&oracle->document, document_text, arena);
    oracle->has_base = base_text != nullptr;
    if (oracle->has_base) oracle_text_set(&oracle->base, *base_text, arena);
    oracle->are_ghost_rows_shown = should_show_ghost_rows && oracle->has_base;
    oracle->wrap_cell_count =
        wrap_cell_count != 0 && wrap_cell_count < WRAP_CELL_COUNT_MINIMUM ? WRAP_CELL_COUNT_MINIMUM : wrap_cell_count;
    oracle->tab_width = tab_width == 0 ? 1 : (tab_width > LAYOUT_TAB_WIDTH_LIMIT ? LAYOUT_TAB_WIDTH_LIMIT : tab_width);
    array_clear(&oracle->rows);
    array_clear(&oracle->document_line_first_rows);
    array_clear(&oracle->base_line_first_rows);
    if (oracle->has_base) {
        uint64_t *first_rows = array_append(&oracle->base_line_first_rows, oracle->base.lines.count);
        ASSERT(first_rows != nullptr);
        for (uint64_t line = 0; line < oracle->base.lines.count; line++) first_rows[line] = UINT64_MAX;
    }
    uint64_t line_count = oracle->document.lines.count;
    for (uint64_t line = 0; line <= line_count; line++) {
        for (uint64_t hunk_index = 0; hunk_index < oracle->hunks.count && oracle->are_ghost_rows_shown; hunk_index++) {
            DiffHunk hunk = oracle->hunks.items[hunk_index];
            if (hunk.document_first_line != line) continue;
            for (uint64_t base_line = hunk.base_first_line; base_line < hunk.base_first_line + hunk.base_line_count;
                 base_line++) {
                oracle->base_line_first_rows.items[base_line] = oracle->rows.count;
                oracle_append_line_rows(oracle, &oracle->base, base_line, true, (double)line / (double)line_count,
                                        (double)line_count);
            }
        }
        if (line == line_count) break;
        *array_append(&oracle->document_line_first_rows) = oracle->rows.count;
        oracle_append_line_rows(oracle, &oracle->document, line, false, (double)line / (double)line_count,
                                (double)line_count);
    }
}

static uint64_t oracle_line_row_count(const Oracle *oracle, uint64_t first_row) {
    uint64_t row_count = 1;
    while (!oracle->rows.items[first_row + row_count - 1].row.is_line_end) row_count += 1;
    return row_count;
}

// The index of the row that row_iterator_set must go to.
static uint64_t oracle_row_at_position(const Oracle *oracle, RowPosition position) {
    uint64_t document_line_count = oracle->document.lines.count;
    uint64_t first_row;
    if (position.is_ghost) {
        uint64_t line = position.line;
        if (oracle->has_base && line >= oracle->base.lines.count) line = oracle->base.lines.count - 1;
        uint64_t document_line = line;
        bool is_inside_hunk = false;
        for (uint64_t hunk_index = 0; hunk_index < oracle->hunks.count; hunk_index++) {
            DiffHunk hunk = oracle->hunks.items[hunk_index];
            if (hunk.base_first_line > line) break;
            if (line < hunk.base_first_line + hunk.base_line_count) {
                is_inside_hunk = true;
                document_line = hunk.document_first_line;
                break;
            }
            // Without a base document the line is not clamped and the sum may leave 64 bits.
            uint64_t line_count_behind_hunk = line - hunk.base_first_line - hunk.base_line_count;
            document_line = hunk.document_first_line + hunk.document_line_count;
            document_line =
                line_count_behind_hunk > UINT64_MAX - document_line ? UINT64_MAX : document_line + line_count_behind_hunk;
        }
        if (!is_inside_hunk || !oracle->are_ghost_rows_shown) {
            if (document_line >= document_line_count) document_line = document_line_count - 1;
            return oracle->document_line_first_rows.items[document_line];
        }
        first_row = oracle->base_line_first_rows.items[line];
    } else {
        first_row = oracle->document_line_first_rows
                        .items[position.line < document_line_count ? position.line : document_line_count - 1];
    }
    uint64_t row_count = oracle_line_row_count(oracle, first_row);
    uint32_t last_segment = oracle->rows.items[first_row + row_count - 1].row.position.segment;
    uint32_t segment = position.segment < last_segment ? position.segment : last_segment;
    uint64_t row = first_row;
    while (oracle->rows.items[row].row.position.segment != segment) row += 1;
    uint64_t last_row = row;
    while (last_row + 1 < first_row + row_count && oracle->rows.items[last_row + 1].row.position.segment == segment)
        last_row += 1;
    return row + position.row < last_row ? row + position.row : last_row;
}

static uint64_t oracle_row_at_offset(const Oracle *oracle, uint64_t offset, bool should_prefer_row_end) {
    const OracleText *document = &oracle->document;
    uint64_t line = document->lines.count - 1;
    if (offset < document->text.size) {
        line = 0;
        while (offset >= document->lines.items[line].end_offset) line += 1;
    }
    uint64_t row = oracle->document_line_first_rows.items[line];
    while (!oracle->rows.items[row].row.is_line_end && offset >= oracle->rows.items[row].row.end_offset) row += 1;
    bool is_row_start = offset == oracle->rows.items[row].row.start_offset && !oracle->rows.items[row].row.is_line_start;
    return is_row_start && should_prefer_row_end ? row - 1 : row;
}

static uint64_t oracle_row_at_scroll_fraction(const Oracle *oracle, double scroll_fraction) {
    if (!(scroll_fraction > 0)) scroll_fraction = 0;
    if (scroll_fraction > 1) scroll_fraction = 1;
    uint64_t nearest_row = 0;
    for (uint64_t row = 1; row < oracle->rows.count; row++) {
        if (fabs(oracle->rows.items[row].place - scroll_fraction) <
            fabs(oracle->rows.items[nearest_row].place - scroll_fraction)) {
            nearest_row = row;
        }
    }
    return nearest_row;
}

static uint32_t oracle_hunk_at_document_line(const Oracle *oracle, uint64_t line) {
    for (uint32_t hunk_index = 0; hunk_index < oracle->hunks.count; hunk_index++) {
        DiffHunk hunk = oracle->hunks.items[hunk_index];
        if (line >= hunk.document_first_line && line - hunk.document_first_line < hunk.document_line_count)
            return hunk_index;
        if (hunk.document_line_count == 0 && line == hunk.document_first_line) return hunk_index;
    }
    return INVALID_INDEX;
}

static uint32_t oracle_hunk_at_base_line(const Oracle *oracle, uint64_t line) {
    for (uint32_t hunk_index = 0; hunk_index < oracle->hunks.count; hunk_index++) {
        DiffHunk hunk = oracle->hunks.items[hunk_index];
        if (line >= hunk.base_first_line && line - hunk.base_first_line < hunk.base_line_count) return hunk_index;
    }
    return INVALID_INDEX;
}

static uint64_t random_below(uint64_t *random_state, uint64_t limit) {
    return random_next(random_state) % limit;
}

static void text_append(Array<uint8_t> *text, const uint8_t *bytes, uint64_t size) {
    uint8_t *target = array_append(text, size);
    ASSERT(target != nullptr);
    memcpy(target, bytes, size);
}

static void text_append_code_point(Array<uint8_t> *text, uint32_t code_point) {
    uint8_t bytes[4];
    text_append(text, bytes, utf8_encode(code_point, bytes, sizeof(bytes)));
}

constexpr uint32_t WIDE_CODE_POINTS[] = {0x4E2D, 0x6587, 0x3042, 0xFF21, 0xAC00, 0x1F600, 0x1F469, 0x3000};
constexpr uint32_t MARK_CODE_POINTS[] = {0x0301, 0x0308, 0x20DD, 0x0E31, 0x094D, 0xFE0F, 0xFE0E, 0x1F3FD};
constexpr uint32_t ESCAPE_CODE_POINTS[] = {0x01,   0x1B,   0x7F,    0x0D,   0x85,     0x9F,   0x200B, 0x00A0, 0xFEFF,
                                           0x2028, 0x200D, 0xE0001, 0xFFFE, 0x10FFFF, 0x2003, 0x00AD, 0x200C};
constexpr uint32_t OTHER_CODE_POINTS[] = {0xE9,    0x3B1,   0x915,  0x1100, 0x1161,  0x11A8,  0x1F1E9, 0x1F1EA, 0x1F3F4,
                                          0xE0067, 0xE007F, 0x0600, 0x2764, 0x1F468, 0x1F467, 0x05D0,  0x0E01,  0x1680};
constexpr uint8_t INVALID_BYTES[] = {0x80, 0xBF, 0xC0, 0xC1, 0xF5, 0xFF, 0xE4, 0xF0, 0xC3, 0xED, 0xA0, 0xF4, 0x90};

template <typename T, uint64_t N> static T random_item(uint64_t *random_state, const T (&items)[N]) {
    return items[random_below(random_state, N)];
}

// Styles: 0 words, 1 everything, 2 wide clusters, 3 tab characters, 4 marks, 5 invalid bytes, 6 escapes.
constexpr uint32_t TEXT_STYLE_COUNT = 7;

static void text_append_random_cluster(Array<uint8_t> *text, uint32_t style, uint64_t *random_state) {
    uint64_t choice = random_below(random_state, 100);
    uint64_t favoured = style == 0 ? 100 : (style == 1 ? 0 : 55);
    if (choice < favoured) {
        choice = style == 0 ? random_below(random_state, 30) : 30 + (style - 2) * 12;
    } else {
        choice = random_below(random_state, 100);
    }
    if (choice < 24) {
        uint8_t byte = (uint8_t)('a' + random_below(random_state, 26));
        text_append(text, &byte, 1);
    } else if (choice < 30) {
        uint8_t byte = random_below(random_state, 3) == 0 ? (uint8_t)(0x21 + random_below(random_state, 15)) : ' ';
        text_append(text, &byte, 1);
    } else if (choice < 42) {
        text_append_code_point(text, random_item(random_state, WIDE_CODE_POINTS));
    } else if (choice < 54) {
        uint8_t byte = '\t';
        text_append(text, &byte, 1);
    } else if (choice < 66) {
        text_append_code_point(text, random_item(random_state, MARK_CODE_POINTS));
    } else if (choice < 78) {
        uint8_t byte = random_item(random_state, INVALID_BYTES);
        text_append(text, &byte, 1);
    } else if (choice < 90) {
        text_append_code_point(text, random_item(random_state, ESCAPE_CODE_POINTS));
    } else {
        text_append_code_point(text, random_item(random_state, OTHER_CODE_POINTS));
    }
}

// Appends line content of about `size` bytes; never a newline.
static void text_append_random_line(Array<uint8_t> *text, uint64_t size, uint32_t style, uint64_t *random_state) {
    uint64_t end_offset = text->count + size;
    while (text->count < end_offset) text_append_random_cluster(text, style, random_state);
    // A cut inside a code point leaves invalid bytes, which is input like any other.
    if (random_below(random_state, 2) == 0) text->count = end_offset;
}

static uint64_t random_line_size(uint64_t *random_state, bool has_long_lines) {
    uint64_t choice = random_below(random_state, 100);
    if (choice < 15) return 0;
    if (choice < 70 || !has_long_lines) return random_below(random_state, 70);
    if (choice < 85) return random_below(random_state, 700);
    uint64_t multiple = 1 + random_below(random_state, choice < 97 ? 2 : 4);
    return multiple * SEGMENT_STRIDE + random_below(random_state, 9) - 4;
}

static void text_append_random_lines(Array<uint8_t> *text, uint64_t line_count, uint32_t style, bool has_long_lines,
                                     uint64_t *random_state) {
    for (uint64_t line = 0; line < line_count; line++) {
        text_append_random_line(text, random_line_size(random_state, has_long_lines), style, random_state);
        if (line + 1 == line_count) break;
        uint64_t terminator = random_below(random_state, 8);
        if (terminator == 0 || terminator == 1) text_append(text, (const uint8_t *)"\r", 1);
        if (terminator == 1) text_append(text, (const uint8_t *)"\r", 1);
        text_append(text, (const uint8_t *)"\n", 1);
    }
}

// Hunks for documents that do not exist yet; the line counts they need are returned.
static void hunks_append_random(Array<DiffHunk> *hunks, uint32_t hunk_count, bool has_base, uint64_t *random_state,
                                uint64_t *base_line_count, uint64_t *document_line_count) {
    array_clear(hunks);
    uint64_t base_line = 0;
    uint64_t document_line = 0;
    uint64_t equal_line_count = random_below(random_state, 3);
    for (uint32_t hunk_index = 0; hunk_index < hunk_count; hunk_index++) {
        base_line += equal_line_count;
        document_line += equal_line_count;
        DiffHunk *hunk = array_append(hunks);
        ASSERT(hunk != nullptr);
        hunk->base_first_line = base_line;
        hunk->document_first_line = document_line;
        hunk->base_line_count = has_base ? random_below(random_state, 4) : 0;
        hunk->document_line_count = random_below(random_state, 4);
        if (hunk->base_line_count == 0 && hunk->document_line_count == 0) {
            if (has_base && random_below(random_state, 2) == 0) {
                hunk->base_line_count = 1 + random_below(random_state, 2);
            } else {
                hunk->document_line_count = 1 + random_below(random_state, 2);
            }
        }
        base_line += hunk->base_line_count;
        document_line += hunk->document_line_count;
        equal_line_count = 1 + random_below(random_state, 5) / 3;
    }
    equal_line_count = random_below(random_state, 3);
    if (base_line + equal_line_count == 0 || document_line + equal_line_count == 0) equal_line_count = 1;
    *base_line_count = base_line + equal_line_count;
    *document_line_count = document_line + equal_line_count;
}

// A document that holds `text`, cut into up to `piece_count` pieces. `text` is an allocation of
// exactly its size, so that the guarded run faults on a read behind the end of the document.
static void test_document_create(Document *document, String text, uint32_t piece_count, uint64_t *random_state) {
    CHECK(document_create(document, text, 1, nullptr));
    for (uint32_t piece = 1; piece < piece_count && text.size > 0; piece++) {
        uint64_t offset = random_below(random_state, text.size);
        uint64_t size = 1 + random_below(random_state, minimum<uint64_t>(text.size - offset, 40));
        DocumentEdit edit = {offset, size, {text.data + offset, size}};
        CHECK(document_apply_edits(document, &edit, 1, piece));
    }
    CHECK(document->size == text.size);
}

static String text_copy_exact(Array<uint8_t> *text, Arena *arena) {
    uint8_t *data = arena_allocate(arena, text->count, 1);
    ASSERT(data != nullptr);
    if (text->count > 0) memcpy(data, text->items, text->count);
    return {data, text->count};
}

static bool row_positions_equal(RowPosition a, RowPosition b) {
    return a.line == b.line && a.segment == b.segment && a.row == b.row && a.is_ghost == b.is_ghost;
}

static bool rows_equal(const Row *a, const Row *b) {
    return row_positions_equal(a->position, b->position) && a->start_offset == b->start_offset &&
           a->end_offset == b->end_offset && a->is_line_start == b->is_line_start && a->is_line_end == b->is_line_end;
}

static bool iterator_is_at(const RowIterator *iterator, const Oracle *oracle, uint64_t row) {
    return rows_equal(&iterator->row, &oracle->rows.items[row].row);
}

static uint64_t test_failure_count_before;

// Prints the case once when a check of it has failed, so that it can be reproduced.
static void case_report(const char *name, uint64_t seed, const Layout *layout) {
    if (test_failure_count == test_failure_count_before) return;
    test_failure_count_before = test_failure_count;
    printf("  failed: %s seed %llu, wrap %u, tab width %u, ghost rows %d, %u hunks, %llu bytes\n", name,
           (unsigned long long)seed, layout->wrap_cell_count, layout->tab_width, (int32_t)layout->should_show_ghost_rows,
           layout->hunk_count, (unsigned long long)(layout->document != nullptr ? layout->document->size : 0));
}

static void check_iterator_at_row(const Layout *layout, const Oracle *oracle, uint64_t row) {
    static RowIterator iterator;
    row_iterator_set(&iterator, layout, oracle->rows.items[row].row.position);
    CHECK(iterator_is_at(&iterator, oracle, row));
    bool has_next = row + 1 < oracle->rows.count;
    CHECK(row_iterator_next(&iterator) == has_next);
    CHECK(iterator_is_at(&iterator, oracle, has_next ? row + 1 : row));
    if (has_next) {
        CHECK(row_iterator_previous(&iterator));
        CHECK(iterator_is_at(&iterator, oracle, row));
    }
    bool has_previous = row > 0;
    CHECK(row_iterator_previous(&iterator) == has_previous);
    CHECK(iterator_is_at(&iterator, oracle, has_previous ? row - 1 : row));
    if (has_previous) {
        CHECK(row_iterator_next(&iterator));
        CHECK(iterator_is_at(&iterator, oracle, row));
    }
}

static void check_iterator(const Layout *layout, const Oracle *oracle, uint64_t *random_state) {
    static RowIterator iterator;
    uint64_t row_count = oracle->rows.count;
    row_iterator_set(&iterator, layout, oracle->rows.items[0].row.position);
    for (uint64_t row = 0; row < row_count; row++) {
        CHECK(iterator_is_at(&iterator, oracle, row));
        CHECK(row_iterator_next(&iterator) == (row + 1 < row_count));
    }
    for (uint64_t row = row_count; row-- > 0;) {
        CHECK(iterator_is_at(&iterator, oracle, row));
        CHECK(row_iterator_previous(&iterator) == (row > 0));
    }
    CHECK(iterator_is_at(&iterator, oracle, 0));

    uint64_t row = random_below(random_state, row_count);
    row_iterator_set(&iterator, layout, oracle->rows.items[row].row.position);
    for (uint32_t step = 0; step < 600; step++) {
        bool is_forward = random_below(random_state, 16) < (step / 100 % 2 == 0 ? 10u : 6u);
        if (is_forward) {
            CHECK(row_iterator_next(&iterator) == (row + 1 < row_count));
            if (row + 1 < row_count) row += 1;
        } else {
            CHECK(row_iterator_previous(&iterator) == (row > 0));
            if (row > 0) row -= 1;
        }
        CHECK(iterator_is_at(&iterator, oracle, row));
    }

    if (row_count <= 300) {
        for (row = 0; row < row_count; row++) check_iterator_at_row(layout, oracle, row);
    } else {
        for (uint32_t sample = 0; sample < scaled_count(200); sample++) {
            check_iterator_at_row(layout, oracle, random_below(random_state, row_count));
        }
        for (row = 0; row < row_count; row++) {
            const Row *oracle_row = &oracle->rows.items[row].row;
            bool is_segment_edge =
                oracle_row->position.row == 0 || row + 1 == row_count || oracle->rows.items[row + 1].row.position.row == 0;
            if (is_segment_edge && random_below(random_state, 8) == 0) check_iterator_at_row(layout, oracle, row);
        }
    }
}

static uint64_t random_coordinate(uint64_t *random_state, uint64_t count) {
    uint64_t choice = random_below(random_state, 10);
    if (choice < 6) return random_below(random_state, count + 1);
    if (choice < 8) return count + random_below(random_state, 3);
    if (choice < 9) return UINT64_MAX - random_below(random_state, 2);
    return UINT32_MAX - random_below(random_state, 2);
}

static void check_iterator_set_clamps(const Layout *layout, const Oracle *oracle, uint64_t *random_state) {
    static RowIterator iterator;
    for (uint32_t sample = 0; sample < 300; sample++) {
        RowPosition position = {};
        position.is_ghost = random_below(random_state, 2) == 0;
        uint64_t line_count =
            position.is_ghost && oracle->has_base ? oracle->base.lines.count : oracle->document.lines.count;
        position.line = random_coordinate(random_state, line_count);
        position.segment = (uint32_t)random_coordinate(random_state, 3);
        position.row = (uint32_t)random_coordinate(random_state, random_below(random_state, 2) == 0 ? 3 : 600);
        row_iterator_set(&iterator, layout, position);
        CHECK(iterator_is_at(&iterator, oracle, oracle_row_at_position(oracle, position)));
    }
}

static void check_row_at_offset(const Layout *layout, const Oracle *oracle, uint64_t offset) {
    for (uint32_t preference = 0; preference < 2; preference++) {
        RowPosition position = layout_row_at_offset(layout, offset, preference == 1);
        uint64_t row = oracle_row_at_offset(oracle, offset, preference == 1);
        CHECK(row_positions_equal(position, oracle->rows.items[row].row.position));

        // An iterator positioned at the offset stands on that row, and so does one that is moved
        // there from a row nearby, which is mostly a row of the same segment, or from any other.
        static RowIterator iterator;
        static uint64_t random_state = 4711;
        row_iterator_set_at_offset(&iterator, layout, offset, preference == 1);
        CHECK(iterator_is_at(&iterator, oracle, row));
        uint64_t from_row = random_below(&random_state, oracle->rows.count);
        if (random_below(&random_state, 4) != 0) {
            from_row = minimum(row + random_below(&random_state, 5), oracle->rows.count + 1) - minimum<uint64_t>(row, 2);
            from_row = minimum(from_row, oracle->rows.count - 1);
        }
        row_iterator_set(&iterator, layout, oracle->rows.items[from_row].row.position);
        row_iterator_move_to_offset(&iterator, offset, preference == 1);
        CHECK(iterator_is_at(&iterator, oracle, row));
        // And it walks on from there like any other.
        if (row + 1 < oracle->rows.count) {
            CHECK(row_iterator_next(&iterator) && iterator_is_at(&iterator, oracle, row + 1));
            CHECK(row_iterator_previous(&iterator) && iterator_is_at(&iterator, oracle, row));
        }
        if (row > 0) {
            CHECK(row_iterator_previous(&iterator) && iterator_is_at(&iterator, oracle, row - 1));
            CHECK(row_iterator_next(&iterator) && iterator_is_at(&iterator, oracle, row));
        }
        row_iterator_move_to_offset(&iterator, offset, preference == 0);
        CHECK(iterator_is_at(&iterator, oracle, oracle_row_at_offset(oracle, offset, preference == 0)));
    }
}

static void check_rows_at_offsets(const Layout *layout, const Oracle *oracle, uint64_t *random_state) {
    uint64_t size = oracle->document.text.size;
    if (size <= 2500) {
        for (uint64_t offset = 0; offset <= size + 2; offset++) check_row_at_offset(layout, oracle, offset);
    } else {
        for (uint32_t sample = 0; sample < scaled_count(500); sample++) {
            const Row *row = &oracle->rows.items[random_below(random_state, oracle->rows.count)].row;
            if (row->position.is_ghost) continue;
            for (uint64_t offset = row->start_offset > 2 ? row->start_offset - 2 : 0; offset <= row->start_offset + 2;
                 offset++) {
                check_row_at_offset(layout, oracle, offset);
            }
            check_row_at_offset(layout, oracle, row->end_offset);
            check_row_at_offset(layout, oracle, random_below(random_state, size + 1));
        }
        for (uint64_t line = 0; line < oracle->document.lines.count; line++) {
            OracleLine oracle_line = oracle->document.lines.items[line];
            for (uint64_t offset = oracle_line.content_end_offset; offset <= oracle_line.end_offset; offset++) {
                check_row_at_offset(layout, oracle, offset);
            }
        }
        // Where two segments of a line meet, and inside a code point that the boundary was moved for.
        for (uint64_t row_index = 0; row_index < oracle->rows.count; row_index++) {
            const Row *row = &oracle->rows.items[row_index].row;
            if (row->position.is_ghost || row->position.segment == 0 || row->position.row != 0) continue;
            for (uint64_t offset = row->start_offset - 4; offset <= row->start_offset + 4; offset++) {
                check_row_at_offset(layout, oracle, offset);
            }
        }
    }
    check_row_at_offset(layout, oracle, size);
    check_row_at_offset(layout, oracle, size + 1);
    check_row_at_offset(layout, oracle, UINT64_MAX);
    check_row_at_offset(layout, oracle, UINT64_MAX - SEGMENT_STRIDE);
    check_row_at_offset(layout, oracle, (uint64_t)UINT32_MAX + random_below(random_state, 3));
}

constexpr uint32_t ROW_CLUSTER_CAPACITY = SEGMENT_SIZE_LIMIT;

// Only for positions a float holds exactly: above 2^21 cells it no longer tells quarters apart.
static void check_offset_at_cell(const Layout *layout, String row_text, double cell, uint32_t offset_in_row) {
    if ((double)(float)cell != cell) return;
    CHECK(layout_offset_at_cell(layout, row_text, (float)cell) == offset_in_row);
}

static void check_row_cells(const Layout *layout, const Oracle *oracle, uint64_t row_index, uint64_t *random_state) {
    static uint8_t scratch[SEGMENT_SIZE_LIMIT];
    static uint32_t cluster_offsets[ROW_CLUSTER_CAPACITY + 1];
    static uint64_t cluster_cells[ROW_CLUSTER_CAPACITY + 1];
    const Row *row = &oracle->rows.items[row_index].row;
    String text = row->position.is_ghost ? oracle->base.text : oracle->document.text;
    uint32_t row_size = (uint32_t)(row->end_offset - row->start_offset);
    memset(scratch, 0xEE, sizeof(scratch));
    String row_text = layout_row_text(layout, row, scratch);
    CHECK(row_text.size == row_size);
    if (row_text.size != row_size) return;
    CHECK(row_size == 0 || memcmp(row_text.data, text.data + row->start_offset, row_size) == 0);
    // The row as an allocation of exactly its size: in the guarded run a read behind it faults.
    static Arena row_arena = arena_create(SEGMENT_SIZE_LIMIT);
    arena_rewind(&row_arena, 0);
    uint8_t *row_bytes = arena_allocate(&row_arena, row_size, 1);
    ASSERT(row_bytes != nullptr || row_size == 0);
    if (row_size > 0) memcpy(row_bytes, row_text.data, row_size);
    row_text.data = row_bytes;

    // The clusters of a row are those cluster_next finds in the bytes of the row alone.
    uint32_t cluster_count = 0;
    uint64_t cell = 0;
    for (uint32_t offset = 0; offset < row_size;) {
        Cluster cluster = cluster_next(text.data + row->start_offset + offset, row_size - offset);
        uint32_t cell_count = oracle_cluster_cell_count(oracle, cluster, cell);
        CHECK(layout_cluster_cell_count(layout, cluster, (uint32_t)cell) == cell_count);
        cluster_offsets[cluster_count] = offset;
        cluster_cells[cluster_count] = cell;
        cluster_count += 1;
        offset += cluster.size;
        cell += cell_count;
    }
    cluster_offsets[cluster_count] = row_size;
    cluster_cells[cluster_count] = cell;
    CHECK(oracle->wrap_cell_count == 0 || cell <= oracle->wrap_cell_count);

    uint32_t step = cluster_count > 300 ? cluster_count / scaled_count(120) + (uint32_t)random_below(random_state, 3) : 1;
    for (uint32_t cluster = (uint32_t)random_below(random_state, step); cluster <= cluster_count; cluster += step) {
        uint32_t end_offset = cluster < cluster_count ? cluster_offsets[cluster + 1] : row_size + 3;
        for (uint32_t offset = cluster_offsets[cluster]; offset < end_offset; offset++) {
            CHECK(layout_cell_at_offset(layout, row_text, offset) == cluster_cells[cluster]);
        }
        if (cluster == cluster_count) break;
        double start_cell = (double)cluster_cells[cluster];
        double end_cell = (double)cluster_cells[cluster + 1];
        double middle_cell = (start_cell + end_cell) / 2;
        check_offset_at_cell(layout, row_text, start_cell, cluster_offsets[cluster]);
        check_offset_at_cell(layout, row_text, middle_cell, cluster_offsets[cluster + 1]);
        check_offset_at_cell(layout, row_text, middle_cell - 0.25, cluster_offsets[cluster]);
        check_offset_at_cell(layout, row_text, middle_cell + 0.25, cluster_offsets[cluster + 1]);
        check_offset_at_cell(layout, row_text, end_cell - 0.125, cluster_offsets[cluster + 1]);
        check_offset_at_cell(layout, row_text, start_cell + 0.125, cluster_offsets[cluster]);
    }
    CHECK(layout_cell_at_offset(layout, row_text, UINT32_MAX) == cell);
    CHECK(layout_offset_at_cell(layout, row_text, (float)cell) == row_size);
    CHECK(layout_offset_at_cell(layout, row_text, (float)cell + 0.5f) == row_size);
    CHECK(layout_offset_at_cell(layout, row_text, (float)cell + 1000.0f) == row_size);
    CHECK(layout_offset_at_cell(layout, row_text, 3.0e38f) == row_size);
    CHECK(layout_offset_at_cell(layout, row_text, (float)INFINITY) == row_size);
    CHECK(layout_offset_at_cell(layout, row_text, -0.0f) == 0);
    CHECK(layout_offset_at_cell(layout, row_text, -0.5f) == 0);
    CHECK(layout_offset_at_cell(layout, row_text, -3.0e38f) == 0);
    CHECK(layout_offset_at_cell(layout, row_text, -(float)INFINITY) == 0);
    CHECK(layout_offset_at_cell(layout, row_text, (float)NAN) == 0);
}

static void check_scroll_fractions(const Layout *layout, const Oracle *oracle, uint64_t *random_state) {
    uint64_t row_count = oracle->rows.count;
    double previous_fraction = 0;
    uint64_t step = row_count > scaled_count(1200) ? row_count / scaled_count(1200) + random_below(random_state, 3) : 1;
    for (uint64_t row = 0; row < row_count; row += step) {
        const OracleRow *oracle_row = &oracle->rows.items[row];
        double fraction = layout_scroll_fraction_of_row(layout, &oracle_row->row);
        CHECK(fabs(fraction - oracle_row->place) <= 1e-12);
        CHECK(fraction >= previous_fraction && fraction <= 1);
        CHECK(row > 0 || fraction == 0);
        previous_fraction = fraction;

        double next_place = row + 1 < row_count ? oracle->rows.items[row + 1].place : 1;
        double fractions[5] = {oracle_row->place, fraction, (oracle_row->place + next_place) / 2,
                               oracle_row->place * 0.75 + next_place * 0.25, oracle_row->place * 0.25 + next_place * 0.75};
        for (uint32_t index = 0; index < 5; index++) {
            RowPosition position = layout_row_at_scroll_fraction(layout, fractions[index]);
            uint64_t found_row = oracle_row_at_position(oracle, position);
            CHECK(row_positions_equal(position, oracle->rows.items[found_row].row.position));
            uint64_t nearest_row = oracle_row_at_scroll_fraction(oracle, fractions[index]);
            if (found_row == nearest_row) continue;
            // Rounding may decide between two rows that are equally near; the first of a place it must be.
            double found_distance = fabs(oracle->rows.items[found_row].place - fractions[index]);
            double nearest_distance = fabs(oracle->rows.items[nearest_row].place - fractions[index]);
            CHECK(fabs(found_distance - nearest_distance) <= 1e-12);
            CHECK(found_row == 0 || oracle->rows.items[found_row - 1].place < oracle->rows.items[found_row].place);
            CHECK(index >= 2);
        }
    }
    double outside_fractions[8] = {0, 1, -0.0, -1, 2, (double)NAN, (double)INFINITY, -(double)INFINITY};
    for (uint32_t index = 0; index < 8; index++) {
        RowPosition position = layout_row_at_scroll_fraction(layout, outside_fractions[index]);
        uint64_t nearest_row = oracle_row_at_scroll_fraction(oracle, outside_fractions[index]);
        CHECK(row_positions_equal(position, oracle->rows.items[nearest_row].row.position));
    }
}

static void check_hunk_lookups(const Layout *layout, const Oracle *oracle) {
    uint64_t line_limit = maximum(oracle->document.lines.count, oracle->has_base ? oracle->base.lines.count : 0) + 3;
    for (uint64_t line = 0; line < line_limit; line++) {
        CHECK(layout_hunk_at_document_line(layout, line) == oracle_hunk_at_document_line(oracle, line));
        CHECK(layout_hunk_at_base_line(layout, line) == oracle_hunk_at_base_line(oracle, line));
    }
    uint64_t far_lines[4] = {UINT64_MAX, UINT64_MAX - 1, (uint64_t)UINT32_MAX, (uint64_t)UINT32_MAX + 1};
    for (uint32_t index = 0; index < 4; index++) {
        CHECK(layout_hunk_at_document_line(layout, far_lines[index]) == INVALID_INDEX);
        CHECK(layout_hunk_at_base_line(layout, far_lines[index]) == INVALID_INDEX);
    }
}

static void check_layout(const Layout *layout, const Oracle *oracle, uint64_t *random_state) {
    check_iterator(layout, oracle, random_state);
    check_iterator_set_clamps(layout, oracle, random_state);
    check_rows_at_offsets(layout, oracle, random_state);
    uint64_t row_count = oracle->rows.count;
    if (row_count <= 150) {
        for (uint64_t row = 0; row < row_count; row++) check_row_cells(layout, oracle, row, random_state);
    } else {
        for (uint32_t sample = 0; sample < scaled_count(100); sample++) {
            check_row_cells(layout, oracle, random_below(random_state, row_count), random_state);
        }
    }
    check_scroll_fractions(layout, oracle, random_state);
    check_hunk_lookups(layout, oracle);
}

constexpr uint64_t TEXT_CAPACITY = 1 << 20;

static uint32_t random_wrap_cell_count(uint64_t *random_state) {
    uint64_t choice = random_below(random_state, 10);
    if (choice < 2) return 0;
    if (choice < 3) return 1 + (uint32_t)random_below(random_state, 5);
    if (choice < 6) return 6 + (uint32_t)random_below(random_state, 18);
    return 16 + (uint32_t)random_below(random_state, 185);
}

static uint32_t random_tab_width(uint64_t *random_state) {
    uint64_t choice = random_below(random_state, 12);
    if (choice < 1) return 0;
    if (choice < 6) return 1 + (uint32_t)random_below(random_state, 9);
    if (choice < 9) return 1 + (uint32_t)random_below(random_state, 40);
    if (choice < 11) return 1 + (uint32_t)random_below(random_state, 1024);
    return 1025 + (uint32_t)random_below(random_state, 5000) * (uint32_t)random_below(random_state, 800000);
}

// Random documents, base documents and hunks, each laid out with several wrap and tab widths.
static void test_random_layouts(const char *name, uint64_t first_seed, uint32_t round_count, bool has_long_lines) {
    Oracle oracle;
    oracle_create(&oracle);
    Arena arena = arena_create(64 << 20);
    Array<uint8_t> text = array_create<uint8_t>(TEXT_CAPACITY);
    uint64_t row_total = 0;
    for (uint32_t round = 0; round < round_count; round++) {
        uint64_t seed = first_seed + round;
        uint64_t random_state = seed * 0x9E3779B97F4A7C15ull + 1;
        arena_rewind(&arena, 0);
        uint32_t style = (uint32_t)random_below(&random_state, TEXT_STYLE_COUNT);
        bool has_base = random_below(&random_state, 4) != 0;
        uint32_t hunk_count =
            random_below(&random_state, 4) == 0 ? 0 : (uint32_t)random_below(&random_state, has_long_lines ? 4 : 7);
        uint64_t wanted_base_line_count;
        uint64_t wanted_document_line_count;
        hunks_append_random(&oracle.hunks, hunk_count, has_base, &random_state, &wanted_base_line_count,
                            &wanted_document_line_count);
        if (hunk_count == 0)
            wanted_base_line_count = wanted_document_line_count = random_below(&random_state, has_long_lines ? 4 : 9) + 1;
        bool has_final_newline = random_below(&random_state, 2) == 0;

        array_clear(&text);
        text_append_random_lines(&text, wanted_document_line_count, style, has_long_lines, &random_state);
        if (has_final_newline && text.count > 0 && text.items[text.count - 1] != '\n' && wanted_document_line_count > 1) {
            // The last line becomes empty: the document ends with a newline.
            while (text.items[text.count - 1] != '\n') text.count -= 1;
        }
        String document_text = text_copy_exact(&text, &arena);
        array_clear(&text);
        text_append_random_lines(&text, wanted_base_line_count, (uint32_t)random_below(&random_state, TEXT_STYLE_COUNT),
                                 has_long_lines, &random_state);
        String base_text = text_copy_exact(&text, &arena);

        Document document;
        Document base_document;
        test_document_create(&document, document_text, 1 + (uint32_t)random_below(&random_state, 8), &random_state);
        if (has_base)
            test_document_create(&base_document, base_text, 1 + (uint32_t)random_below(&random_state, 4), &random_state);
        CHECK(document_line_count(&document) == wanted_document_line_count);

        Layout layout = {};
        layout.document = &document;
        layout.base_document = has_base ? &base_document : nullptr;
        layout.hunks = oracle.hunks.items;
        layout.hunk_count = (uint32_t)oracle.hunks.count;
        uint64_t arena_used_size = arena.used_size;
        for (uint32_t variant = 0; variant < 4; variant++) {
            layout.should_show_ghost_rows = random_below(&random_state, 4) != 0;
            layout.wrap_cell_count = variant == 0 ? 0 : random_wrap_cell_count(&random_state);
            layout.tab_width = random_tab_width(&random_state);
            arena_rewind(&arena, arena_used_size);
            oracle_set(&oracle, document_text, has_base ? &base_text : nullptr, layout.should_show_ghost_rows,
                       layout.wrap_cell_count, layout.tab_width, &arena);
            check_layout(&layout, &oracle, &random_state);
            case_report(name, seed, &layout);
            row_total += oracle.rows.count;
        }
        document_destroy(&document);
        if (has_base) document_destroy(&base_document);
    }
    printf("%s: %u documents from seed %llu, %llu rows\n", name, round_count, (unsigned long long)first_seed,
           (unsigned long long)row_total);
    array_destroy(&text);
    arena_destroy(&arena);
    oracle_destroy(&oracle);
}

// What the tests with fixed inputs share: the oracle (with the hunks of the case), the texts while
// they are put together, and the arena that holds each text as an allocation of exactly its size.
struct Bench {
    Oracle oracle;
    Arena arena;
    Array<uint8_t> text;
    Array<uint8_t> base_text;
};

static void bench_create(Bench *bench) {
    oracle_create(&bench->oracle);
    bench->arena = arena_create(64 << 20);
    bench->text = array_create<uint8_t>(TEXT_CAPACITY);
    bench->base_text = array_create<uint8_t>(TEXT_CAPACITY);
}

static void bench_destroy(Bench *bench) {
    oracle_destroy(&bench->oracle);
    arena_destroy(&bench->arena);
    array_destroy(&bench->text);
    array_destroy(&bench->base_text);
    *bench = {};
}

static void bench_reset(Bench *bench) {
    arena_rewind(&bench->arena, 0);
    array_clear(&bench->text);
    array_clear(&bench->base_text);
    array_clear(&bench->oracle.hunks);
}

static void bench_append_hunk(Bench *bench, uint64_t base_first_line, uint64_t base_line_count, uint64_t document_first_line,
                              uint64_t document_line_count) {
    DiffHunk *hunk = array_append(&bench->oracle.hunks);
    ASSERT(hunk != nullptr);
    *hunk = {base_first_line, base_line_count, document_first_line, document_line_count};
}

static void text_append_literal(Array<uint8_t> *text, const char *literal) {
    text_append(text, (const uint8_t *)literal, strlen(literal));
}

static void text_append_repeated(Array<uint8_t> *text, const char *literal, uint64_t count) {
    for (uint64_t index = 0; index < count; index++) text_append_literal(text, literal);
}

// Checks every function against the oracle for documents that hold `document_text` and `base_text`
// (null without a base document) with the hunks of the bench: at each wrap width, with ghost rows
// shown and, when there are hunks, hidden.
static void check_documents(Bench *bench, const char *name, uint64_t seed, const Document *document, String document_text,
                            const Document *base_document, const String *base_text, const uint32_t *wrap_cell_counts,
                            uint32_t wrap_count, uint32_t tab_width) {
    uint64_t random_state = seed * 0x9E3779B97F4A7C15ull + 1;
    Layout layout = {};
    layout.document = document;
    layout.base_document = base_document;
    layout.hunks = bench->oracle.hunks.items;
    layout.hunk_count = (uint32_t)bench->oracle.hunks.count;
    layout.tab_width = tab_width;
    uint64_t arena_used_size = bench->arena.used_size;
    for (uint32_t index = 0; index < wrap_count; index++) {
        for (uint32_t ghost = 0; ghost < (layout.hunk_count > 0 ? 2u : 1u); ghost++) {
            layout.should_show_ghost_rows = ghost == 0;
            layout.wrap_cell_count = wrap_cell_counts[index];
            arena_rewind(&bench->arena, arena_used_size);
            oracle_set(&bench->oracle, document_text, base_text, layout.should_show_ghost_rows, layout.wrap_cell_count,
                       layout.tab_width, &bench->arena);
            check_layout(&layout, &bench->oracle, &random_state);
            case_report(name, seed, &layout);
        }
    }
    arena_rewind(&bench->arena, arena_used_size);
}

// The same for the texts of the bench. A piece of the document ends at each of `cut_offsets` and
// one byte behind it.
static void check_bench(Bench *bench, const char *name, uint64_t seed, bool has_base, const uint64_t *cut_offsets,
                        uint32_t cut_count, const uint32_t *wrap_cell_counts, uint32_t wrap_count, uint32_t tab_width) {
    String document_text = text_copy_exact(&bench->text, &bench->arena);
    String base_text = text_copy_exact(&bench->base_text, &bench->arena);
    Document document;
    Document base_document;
    CHECK(document_create(&document, document_text, 1, nullptr));
    for (uint32_t cut = 0; cut < cut_count; cut++) {
        if (cut_offsets[cut] >= document_text.size) continue;
        DocumentEdit edit = {cut_offsets[cut], 1, {document_text.data + cut_offsets[cut], 1}};
        CHECK(document_apply_edits(&document, &edit, 1, cut));
    }
    if (has_base) CHECK(document_create(&base_document, base_text, 1, nullptr));
    check_documents(bench, name, seed, &document, document_text, has_base ? &base_document : nullptr,
                    has_base ? &base_text : nullptr, wrap_cell_counts, wrap_count, tab_width);
    document_destroy(&document);
    if (has_base) document_destroy(&base_document);
}

static void test_small_documents(Bench *bench) {
    static RowIterator iterator;
    static const char *const TEXTS[] = {"",
                                        "\n",
                                        "\r\n",
                                        "\r",
                                        "\r\r\n",
                                        "a",
                                        "a\n",
                                        "a\r\n",
                                        "\n\n\n",
                                        "\na",
                                        "a\r\nb\r\n",
                                        "\t",
                                        "\xE4\xB8\x96\n\xCC\x81"};
    static const uint32_t WRAP_CELL_COUNTS[] = {0, 16, 17};
    for (uint32_t index = 0; index < 13; index++) {
        uint64_t line_count = 1;
        for (const char *byte = TEXTS[index]; *byte != 0; byte++) line_count += *byte == '\n';
        for (uint32_t shape = 0; shape < 5; shape++) {
            bench_reset(bench);
            if (shape == 1) {
                // The file is not in the base: every line is added.
                bench_append_hunk(bench, 0, 0, 0, line_count);
            } else if (shape == 2) {
                // The one empty line of an empty base was replaced by every line.
                bench_append_hunk(bench, 0, 1, 0, line_count);
            } else if (shape == 3) {
                text_append_literal(&bench->base_text, "x\ny\n");
                bench_append_hunk(bench, 0, 2, 0, 0);
            } else if (shape == 4) {
                // Lines removed above the first line and behind the last one.
                text_append_literal(&bench->base_text, "x\n");
                bench_append_hunk(bench, 0, 1, 0, 0);
                bench_append_hunk(bench, 1 + line_count, 2, line_count, 0);
            }
            text_append_literal(&bench->text, TEXTS[index]);
            if (shape >= 3) text_append_literal(&bench->base_text, TEXTS[index]);
            if (shape == 4) text_append_literal(&bench->base_text, "\ny\nz");
            check_bench(bench, "small documents", index * 10 + shape, shape >= 2, nullptr, 0, WRAP_CELL_COUNTS, 3, 4);
        }
    }

    // Nothing divides by the size of an empty line or of an empty document.
    for (uint32_t index = 0; index < 2; index++) {
        bench_reset(bench);
        text_append_literal(&bench->text, TEXTS[index]);
        String text = text_copy_exact(&bench->text, &bench->arena);
        Document document;
        CHECK(document_create(&document, text, 1, nullptr));
        Layout layout = {};
        layout.document = &document;
        layout.wrap_cell_count = 16;
        layout.tab_width = 4;
        row_iterator_set(&iterator, &layout, {0, 7, 7, true});
        CHECK(row_positions_equal(iterator.row.position, {0, 0, 0, false}));
        CHECK(iterator.row.start_offset == 0 && iterator.row.end_offset == 0);
        CHECK(iterator.row.is_line_start && iterator.row.is_line_end);
        CHECK(!row_iterator_previous(&iterator));
        CHECK(row_iterator_next(&iterator) == (index == 1));
        CHECK(layout_scroll_fraction_of_row(&layout, &iterator.row) == (index == 1 ? 0.5 : 0.0));
        row_iterator_set(&iterator, &layout, {0, 0, 0, false});
        CHECK(layout_scroll_fraction_of_row(&layout, &iterator.row) == 0);
        const double fractions[] = {0, 0.2, (double)NAN, -1};
        for (double fraction : fractions) {
            CHECK(row_positions_equal(layout_row_at_scroll_fraction(&layout, fraction), {0, 0, 0, false}));
        }
        CHECK(row_positions_equal(layout_row_at_scroll_fraction(&layout, 1), {index, 0, 0, false}));
        CHECK(row_positions_equal(layout_row_at_offset(&layout, 0, true), {0, 0, 0, false}));
        CHECK(row_positions_equal(layout_row_at_offset(&layout, 9, false), {index, 0, 0, false}));
        uint8_t scratch[SEGMENT_SIZE_LIMIT];
        String row_text = layout_row_text(&layout, &iterator.row, scratch);
        CHECK(row_text.size == 0);
        CHECK(layout_cell_at_offset(&layout, row_text, 0) == 0 && layout_cell_at_offset(&layout, row_text, 5) == 0);
        CHECK(layout_offset_at_cell(&layout, row_text, 3.5f) == 0);
        CHECK(layout_hunk_at_document_line(&layout, 0) == INVALID_INDEX &&
              layout_hunk_at_base_line(&layout, 0) == INVALID_INDEX);
        document_destroy(&document);
    }
}

struct WrapCase {
    const char *text;
    uint32_t repeat_count;   // `text` is repeated this many times
    const char *text_behind;
    uint32_t wrap_cell_count;
    uint32_t tab_width;
    uint32_t row_sizes[4];   // of the rows of the one line; 0 ends the list
};

// The wrap rules of view/layout.h applied by hand, independent of the oracle.
static void test_wrap_rules_by_hand(Bench *bench) {
    static RowIterator iterator;
    static const WrapCase CASES[] = {
        // The row ends after the last whitespace cluster.
        {"aaaa bbbb cccc dddd eeee", 1, "", 16, 4, {15, 9}},
        // No place at all: right before the cluster that does not fit.
        {"a", 17, "", 16, 4, {16, 1}},
        // Whitespace that does not fit is not a place for the row it does not fit into.
        {"a", 16, "    b", 16, 4, {16, 5}},
        // A cluster of two cells that does not fit: the row ends before it.
        {"a",
         15,
         "\xE4\xB8\x96"
         "b",
         16,
         4,
         {15, 4}},
        // After a cluster of two cells, also when it is the row's first cluster.
        {"\xE4\xB8\x96", 1, "aaaaaaaaaaaaaaa", 16, 4, {3, 15}},
        {"ab\xE4\xB8\x96"
         "cd\xE4\xB8\x96",
         1,
         "eeeeeeeeeeee",
         16,
         4,
         {10, 12}},
        // A tab character takes the one cell that is left.
        {"a", 15, "\tb", 16, 4, {16, 1}},
        // No cell is left: the tab character does not fit and starts the next row.
        {"a", 16, "\tb", 16, 4, {16, 2}},
        // A tab character never takes more than the cells of a row.
        {"\t", 2, "b", 16, 1024, {1, 1, 1}},
        {"\t", 2, "b", 16, UINT32_MAX, {1, 1, 1}},
        // Escapes of two digits are clusters of two cells.
        {"\x01", 9, "", 16, 4, {8, 1}},
        {"\x01", 9, "", 17, 4, {8, 1}},
        {"a",
         15,
         "\x01"
         "b",
         16,
         4,
         {15, 2}},
        {"\x01", 1, "aaaaaaaaaaaaaaa", 16, 4, {1, 15}},
        // Escapes of four digits are not; the row ends after the space in front of them.
        {" ", 1, "\xC2\x80\xC2\x80\xC2\x80\xC2\x80", 16, 4, {1, 8}},
        // A wrap width below the minimum counts as the minimum, which is the widest cluster: an
        // escape of six digits. From there on rows are as wide as they are asked to be.
        {"a", 17, "", 5, 4, {6, 6, 5}},
        {"a", 17, "", 1, 4, {6, 6, 5}},
        {"a", 17, "", 6, 4, {6, 6, 5}},
        {"a", 17, "", 7, 4, {7, 7, 3}},
        {"a", 17, "", 15, 4, {15, 2}},
        {"\xF3\xA0\x80\x81", 3, "", 6, 4, {4, 4, 4}},
        {"\xF3\xA0\x80\x81", 3, "", 3, 4, {4, 4, 4}},
        {"\xF3\xA0\x80\x81", 2, "a", 7, 4, {4, 5}},
        // Without soft wrap a segment is one row.
        {"a", 100, "", 0, 4, {100}},
        // A letter with a combining mark is one cluster of one cell.
        {"e\xCC\x81", 17, "", 16, 4, {48, 3}},
        {"aa ", 1, "bbbbbbbbbbbbbbbbbbbb", 16, 4, {3, 16, 4}},
        // A woman, a joiner and a girl are one cluster of two cells.
        {"\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA7", 9, "", 16, 4, {88, 11}},
    };
    uint32_t case_index = 0;
    for (const WrapCase &wrap_case : CASES) {
        bench_reset(bench);
        text_append_repeated(&bench->text, wrap_case.text, wrap_case.repeat_count);
        text_append_literal(&bench->text, wrap_case.text_behind);
        String text = text_copy_exact(&bench->text, &bench->arena);
        Document document;
        CHECK(document_create(&document, text, 1, nullptr));
        Layout layout = {};
        layout.document = &document;
        layout.wrap_cell_count = wrap_case.wrap_cell_count;
        layout.tab_width = wrap_case.tab_width;
        row_iterator_set(&iterator, &layout, {0, 0, 0, false});
        uint64_t offset = 0;
        for (uint32_t row = 0; row < 4 && wrap_case.row_sizes[row] != 0; row++) {
            CHECK(row_positions_equal(iterator.row.position, {0, 0, row, false}));
            CHECK(iterator.row.start_offset == offset);
            CHECK(iterator.row.end_offset == offset + wrap_case.row_sizes[row]);
            offset = iterator.row.end_offset;
            CHECK(row_iterator_next(&iterator) == (offset < text.size));
        }
        CHECK(offset == text.size);
        case_report("wrap rules by hand", case_index, &layout);
        case_index += 1;
        document_destroy(&document);
    }
}

// Three document lines, the second one of three segments, in front of it two ghost lines and
// behind the last line one more:
//   document  "a", 2 * SEGMENT_STRIDE + 5 letters, "c"
//   base      "a", "r1", "r2", "c", "r3"
static void test_positions_by_hand(Bench *bench) {
    static RowIterator iterator;
    bench_reset(bench);
    text_append_literal(&bench->text, "a\n");
    text_append_repeated(&bench->text, "x", 2 * SEGMENT_STRIDE + 5);
    text_append_literal(&bench->text, "\nc");
    text_append_literal(&bench->base_text, "a\nr1\nr2\nc\nr3");
    bench_append_hunk(bench, 1, 2, 1, 1);
    bench_append_hunk(bench, 4, 1, 3, 0);
    String text = text_copy_exact(&bench->text, &bench->arena);
    String base_text = text_copy_exact(&bench->base_text, &bench->arena);
    Document document;
    Document base_document;
    CHECK(document_create(&document, text, 1, nullptr));
    CHECK(document_create(&base_document, base_text, 1, nullptr));
    Layout layout = {};
    layout.document = &document;
    layout.base_document = &base_document;
    layout.hunks = bench->oracle.hunks.items;
    layout.hunk_count = 2;
    layout.should_show_ghost_rows = true;
    layout.tab_width = 4;

    // The order of the rows, forwards and backwards; the rows of lines removed at the end are last.
    const RowPosition order[] = {{0, 0, 0, false}, {1, 0, 0, true},  {2, 0, 0, true},  {1, 0, 0, false},
                                 {1, 1, 0, false}, {1, 2, 0, false}, {2, 0, 0, false}, {4, 0, 0, true}};
    const double places[] = {0,
                             1.0 / 3,
                             1.0 / 3,
                             1.0 / 3,
                             (1 + (double)SEGMENT_STRIDE / (2 * SEGMENT_STRIDE + 5)) / 3,
                             (1 + (double)(2 * SEGMENT_STRIDE) / (2 * SEGMENT_STRIDE + 5)) / 3,
                             2.0 / 3,
                             1};
    row_iterator_set(&iterator, &layout, order[0]);
    CHECK(!row_iterator_previous(&iterator));
    for (uint32_t index = 0; index < 8; index++) {
        CHECK(row_positions_equal(iterator.row.position, order[index]));
        CHECK(fabs(layout_scroll_fraction_of_row(&layout, &iterator.row) - places[index]) <= 1e-15);
        CHECK(row_iterator_next(&iterator) == (index < 7));
    }
    for (uint32_t index = 8; index-- > 0;) {
        CHECK(row_positions_equal(iterator.row.position, order[index]));
        CHECK(row_iterator_previous(&iterator) == (index > 0));
    }
    CHECK(layout_scroll_fraction_of_row(&layout, &iterator.row) == 0);
    // The first row of those that share a place, and the last rows for the place 1.
    CHECK(row_positions_equal(layout_row_at_scroll_fraction(&layout, 1.0 / 3), {1, 0, 0, true}));
    CHECK(row_positions_equal(layout_row_at_scroll_fraction(&layout, 0.3), {1, 0, 0, true}));
    CHECK(row_positions_equal(layout_row_at_scroll_fraction(&layout, 0.1), {0, 0, 0, false}));
    CHECK(row_positions_equal(layout_row_at_scroll_fraction(&layout, 0.45), {1, 1, 0, false}));
    CHECK(row_positions_equal(layout_row_at_scroll_fraction(&layout, 0.8), {2, 0, 0, false}));
    CHECK(row_positions_equal(layout_row_at_scroll_fraction(&layout, 0.9), {4, 0, 0, true}));
    CHECK(row_positions_equal(layout_row_at_scroll_fraction(&layout, 1), {4, 0, 0, true}));
    CHECK(row_positions_equal(layout_row_at_scroll_fraction(&layout, 7), {4, 0, 0, true}));

    // Each way a position can fail to exist, and where row_iterator_set goes then.
    struct ClampCase {
        RowPosition position;
        RowPosition chosen;
    };
    const ClampCase shown_cases[] = {
        {{3, 0, 0, false}, {2, 0, 0, false}},                           // a line behind the last one
        {{UINT64_MAX, UINT32_MAX, UINT32_MAX, false}, {2, 0, 0, false}},
        {{1, 3, 0, false}, {1, 2, 0, false}},                           // a segment behind the last one
        {{1, UINT32_MAX, 0, false}, {1, 2, 0, false}},
        {{1, 1, 1, false}, {1, 1, 0, false}},                           // a row behind the last one
        {{0, 9, 9, false}, {0, 0, 0, false}},
        {{2, 1, 1, true}, {2, 0, 0, true}},                             // the same for a ghost line
        {{5, 0, 0, true}, {4, 0, 0, true}},                             // a base line behind the last one
        {{UINT64_MAX, 0, 0, true}, {4, 0, 0, true}},
        {{0, 2, 2, true}, {0, 0, 0, false}},                            // a base line outside every hunk
        {{3, 2, 2, true}, {2, 0, 0, false}},
    };
    for (const ClampCase &clamp_case : shown_cases) {
        row_iterator_set(&iterator, &layout, clamp_case.position);
        CHECK(row_positions_equal(iterator.row.position, clamp_case.chosen));
    }
    layout.wrap_cell_count = 16;
    row_iterator_set(&iterator, &layout, {1, 0, UINT32_MAX, false});
    CHECK(row_positions_equal(iterator.row.position, {1, 0, (SEGMENT_STRIDE - 1) / 16, false}));
    row_iterator_set(&iterator, &layout, {1, 2, 1, false});
    CHECK(row_positions_equal(iterator.row.position, {1, 2, 0, false}) && iterator.row.is_line_end);
    layout.wrap_cell_count = 0;

    // Ghost rows are off: a ghost line becomes the first row of the line it would stand above.
    layout.should_show_ghost_rows = false;
    const ClampCase hidden_cases[] = {
        {{1, 0, 0, true}, {1, 0, 0, false}}, {{2, 2, 2, true}, {1, 0, 0, false}},
        {{4, 0, 0, true}, {2, 0, 0, false}},   // behind the last line: the first row of the last line
        {{9, 0, 0, true}, {2, 0, 0, false}}, {{3, 0, 0, true}, {2, 0, 0, false}},
        {{0, 0, 0, true}, {0, 0, 0, false}},
    };
    for (const ClampCase &clamp_case : hidden_cases) {
        row_iterator_set(&iterator, &layout, clamp_case.position);
        CHECK(row_positions_equal(iterator.row.position, clamp_case.chosen));
    }
    CHECK(row_positions_equal(layout_row_at_scroll_fraction(&layout, 1.0 / 3), {1, 0, 0, false}));
    CHECK(row_positions_equal(layout_row_at_scroll_fraction(&layout, 1), {2, 0, 0, false}));
    // The hunk lookups do not depend on ghost rows.
    CHECK(layout_hunk_at_document_line(&layout, 0) == INVALID_INDEX && layout_hunk_at_document_line(&layout, 1) == 0);
    CHECK(layout_hunk_at_document_line(&layout, 2) == INVALID_INDEX && layout_hunk_at_document_line(&layout, 3) == 1);
    CHECK(layout_hunk_at_document_line(&layout, 4) == INVALID_INDEX);
    CHECK(layout_hunk_at_base_line(&layout, 0) == INVALID_INDEX && layout_hunk_at_base_line(&layout, 1) == 0);
    CHECK(layout_hunk_at_base_line(&layout, 2) == 0 && layout_hunk_at_base_line(&layout, 3) == INVALID_INDEX);
    CHECK(layout_hunk_at_base_line(&layout, 4) == 1 && layout_hunk_at_base_line(&layout, 5) == INVALID_INDEX);

    // Without a base document a hunk has no base lines, and a ghost line is counted through the hunks.
    layout.should_show_ghost_rows = true;
    layout.base_document = nullptr;
    bench->oracle.hunks.items[0] = {1, 0, 1, 1};
    layout.hunk_count = 1;
    const ClampCase absent_cases[] = {
        {{0, 0, 0, true}, {0, 0, 0, false}},
        {{1, 1, 1, true}, {2, 0, 0, false}},
        {{2, 0, 0, true}, {2, 0, 0, false}},
        {{UINT64_MAX, 0, 0, true}, {2, 0, 0, false}},
    };
    for (const ClampCase &clamp_case : absent_cases) {
        row_iterator_set(&iterator, &layout, clamp_case.position);
        CHECK(row_positions_equal(iterator.row.position, clamp_case.chosen));
    }
    case_report("positions by hand", 0, &layout);
    document_destroy(&document);
    document_destroy(&base_document);
}

// A scroll fraction exactly between the places of two rows finds the earlier one. The places are
// quarters and halves, which doubles hold exactly.
static void test_scroll_fraction_ties(Bench *bench) {
    bench_reset(bench);
    Document document;
    Document base_document;
    CHECK(document_create(&document, string_literal("\n\n\n"), 1, nullptr));
    CHECK(document_create(&base_document, string_literal("\n\n\n\nremoved"), 1, nullptr));
    DiffHunk hunk = {4, 1, 4, 0};
    Layout layout = {};
    layout.document = &document;
    layout.tab_width = 4;
    for (uint32_t ghost = 0; ghost < 2; ghost++) {
        for (uint64_t line = 0; line < 4; line++) {
            double place = (double)line / 4;
            CHECK(row_positions_equal(layout_row_at_scroll_fraction(&layout, place), {line, 0, 0, false}));
            CHECK(row_positions_equal(layout_row_at_scroll_fraction(&layout, place + 0.125), {line, 0, 0, false}));
            CHECK(row_positions_equal(layout_row_at_scroll_fraction(&layout, place + 0.124), {line, 0, 0, false}));
        }
        CHECK(row_positions_equal(layout_row_at_scroll_fraction(&layout, 0.126), {1, 0, 0, false}));
        // Behind the last line stands a ghost row with the place 1 when ghost rows are shown.
        RowPosition last = ghost == 0 ? RowPosition{3, 0, 0, false} : RowPosition{4, 0, 0, true};
        CHECK(row_positions_equal(layout_row_at_scroll_fraction(&layout, 0.876), last));
        CHECK(row_positions_equal(layout_row_at_scroll_fraction(&layout, 1), last));
        case_report("scroll fraction ties", ghost, &layout);
        layout.base_document = &base_document;
        layout.hunks = &hunk;
        layout.hunk_count = 1;
        layout.should_show_ghost_rows = true;
    }
    document_destroy(&document);
    document_destroy(&base_document);

    // Two rows of one segment, and two segments of one line.
    text_append_repeated(&bench->text, "a", 2 * SEGMENT_STRIDE);
    String text = text_copy_exact(&bench->text, &bench->arena);
    CHECK(document_create(&document, {text.data, 32}, 1, nullptr));
    layout = {};
    layout.document = &document;
    layout.tab_width = 4;
    layout.wrap_cell_count = 16;
    CHECK(row_positions_equal(layout_row_at_scroll_fraction(&layout, 0.25), {0, 0, 0, false}));
    CHECK(row_positions_equal(layout_row_at_scroll_fraction(&layout, 0.26), {0, 0, 1, false}));
    CHECK(row_positions_equal(layout_row_at_scroll_fraction(&layout, 0.75), {0, 0, 1, false}));
    CHECK(row_positions_equal(layout_row_at_scroll_fraction(&layout, 1), {0, 0, 1, false}));
    case_report("scroll fraction ties", 2, &layout);
    document_destroy(&document);
    CHECK(document_create(&document, text, 1, nullptr));
    layout.wrap_cell_count = 0;
    CHECK(row_positions_equal(layout_row_at_scroll_fraction(&layout, 0.25), {0, 0, 0, false}));
    CHECK(row_positions_equal(layout_row_at_scroll_fraction(&layout, 0.26), {0, 1, 0, false}));
    CHECK(row_positions_equal(layout_row_at_scroll_fraction(&layout, 0.75), {0, 1, 0, false}));
    case_report("scroll fraction ties", 3, &layout);
    document_destroy(&document);
}

struct TabCase {
    uint32_t tab_width;
    uint32_t wrap_cell_count;
    uint32_t cell;
    uint32_t cell_count;
};

// The cells of a tab character by hand, also at cells that no row of a layout reaches.
static void test_cluster_cell_counts() {
    static const TabCase CASES[] = {
        {4, 0, 0, 4},
        {4, 0, 3, 1},
        {4, 0, 4, 4},
        {8, 0, 17, 7},
        {0, 0, 5, 1},
        {1, 0, 5, 1},
        {1024, 0, 1, 1023},
        {5000, 0, 0, 1024},
        {5000, 0, 1030, 1018},
        // Never more than the cells left in a wrapped row.
        {8, 20, 17, 3},
        {8, 20, 16, 4},
        {8, 20, 8, 8},
        {1024, 80, 0, 80},
        {1024, 80, 79, 1},
        // A wrap width below the minimum counts as 6.
        {8, 5, 0, 6},
        {8, 5, 4, 2},
        {8, 5, 9, 1},
        {8, 1, 5, 1},
        {8, 1, 15, 1},
        // Never less than one, at the wrap width and behind it.
        {4, 16, 16, 1},
        {4, 16, 17, 1},
        {4, 16, 18, 1},
        {4, 16, 1000, 1},
        {8, 5, 16, 1},
        {1024, 80, 80, 1},
        {4, 16, UINT32_MAX, 1},
    };
    Cluster tab_character = cluster_next((const uint8_t *)"\t", 1);
    CHECK(tab_character.kind == ClusterKind::TabCharacter && tab_character.size == 1);
    Layout layout = {};
    for (const TabCase &tab_case : CASES) {
        layout.tab_width = tab_case.tab_width;
        layout.wrap_cell_count = tab_case.wrap_cell_count;
        CHECK(layout_cluster_cell_count(&layout, tab_character, tab_case.cell) == tab_case.cell_count);
        case_report("cluster cell counts", tab_case.cell, &layout);
    }
    // Every other cluster occupies the cells cluster_next gives it, wherever it stands.
    static const char *const CLUSTERS[] = {"a",    " ",    "\xE4\xB8\x96", "e\xCC\x81",
                                           "\x01", "\xFF", "\xC2\x85",     "\xF0\x9F\x99\x82"};
    static const uint32_t CELL_COUNTS[] = {1, 1, 2, 1, 2, 2, 4, 2};
    layout.tab_width = 4;
    layout.wrap_cell_count = 16;
    for (uint32_t index = 0; index < 8; index++) {
        Cluster cluster = cluster_next((const uint8_t *)CLUSTERS[index], strlen(CLUSTERS[index]));
        CHECK(cluster.size == strlen(CLUSTERS[index]));
        static const uint32_t CELLS[] = {0, 1, 15, 16, 17, 1000};
        for (uint32_t cell : CELLS) CHECK(layout_cluster_cell_count(&layout, cluster, cell) == CELL_COUNTS[index]);
        case_report("cluster cell counts", 100 + index, &layout);
    }
}

// Lines whose size is a multiple of SEGMENT_STRIDE, and a few bytes less and more: where the last
// segment ends, whether there is one more, and code points of every size across every boundary.
static void test_segment_sizes(Bench *bench) {
    static const char *const CODE_POINTS[] = {"x", "\xC3\xA9", "\xE4\xB8\x96", "\xF0\x9F\x99\x82"};
    static const uint32_t WRAP_CELL_COUNTS[] = {0, 80};
    for (uint32_t style = 0; style < 4; style++) {
        uint64_t code_point_size = strlen(CODE_POINTS[style]);
        bench_reset(bench);
        uint32_t line = 0;
        for (uint64_t multiple = 1; multiple <= (style == 0 ? 3u : 2u); multiple++) {
            for (int64_t difference = -4; difference <= 4; difference++) {
                uint64_t size = multiple * SEGMENT_STRIDE + (uint64_t)difference;
                // The bytes in front shift the code points against the segment boundaries.
                uint64_t end_offset = bench->text.count + size;
                text_append_repeated(&bench->text, "a", line % code_point_size);
                while (bench->text.count + code_point_size <= end_offset)
                    text_append_literal(&bench->text, CODE_POINTS[style]);
                text_append_repeated(&bench->text, "b", end_offset - bench->text.count);
                text_append_literal(&bench->text, line % 3 == 0 ? "\r\n" : "\n");
                line += 1;
            }
        }
        // The last line is one of them too, and the document ends with it.
        text_append_repeated(&bench->text, CODE_POINTS[style], SEGMENT_STRIDE / code_point_size);
        text_append_repeated(&bench->text, "b", SEGMENT_STRIDE % code_point_size);
        check_bench(bench, "segment sizes", style, false, nullptr, 0, WRAP_CELL_COUNTS, 2, 4);

        // Without soft wrap each segment is a row: the rows of each line are counted by hand.
        String text = text_copy_exact(&bench->text, &bench->arena);
        Document document;
        CHECK(document_create(&document, text, 1, nullptr));
        Layout layout = {};
        layout.document = &document;
        layout.tab_width = 4;
        static RowIterator iterator;
        row_iterator_set(&iterator, &layout, {0, 0, 0, false});
        line = 0;
        for (uint64_t multiple = 1; multiple <= (style == 0 ? 3u : 2u); multiple++) {
            for (int64_t difference = -4; difference <= 4; difference++) {
                uint64_t size = multiple * SEGMENT_STRIDE + (uint64_t)difference;
                uint64_t row_count = multiple + (difference > 0 ? 1 : 0);
                uint64_t line_start_offset = iterator.row.start_offset;
                for (uint64_t row = 0; row < row_count; row++) {
                    CHECK(row_positions_equal(iterator.row.position, {line, (uint32_t)row, 0, false}));
                    CHECK(iterator.row.is_line_start == (row == 0) && iterator.row.is_line_end == (row + 1 == row_count));
                    CHECK(iterator.row.end_offset - iterator.row.start_offset <= SEGMENT_SIZE_LIMIT);
                    if (row + 1 == row_count) CHECK(iterator.row.end_offset == line_start_offset + size);
                    CHECK(row_iterator_next(&iterator));
                }
                line += 1;
            }
        }
        CHECK(row_positions_equal(iterator.row.position, {line, 0, 0, false}) && iterator.row.is_line_end);
        CHECK(iterator.row.end_offset == document.size && !row_iterator_next(&iterator));
        case_report("segment sizes", 10 + style, &layout);
        document_destroy(&document);
    }
}

// Steps of the iterator from line to line look for the newline in the bytes next to the line and
// ask the document only when it is further away than 512 bytes: lines around that size, every line
// terminator, and pieces that end inside and next to the terminators.
static void test_line_steps(Bench *bench) {
    static const uint64_t LINE_SIZES[] = {0, 1, 2, 3, 509, 510, 511, 512, 513, 514, 1023, 1024, 1025};
    static const uint32_t WRAP_CELL_COUNTS[] = {0, 100};
    for (uint64_t seed = 1; seed <= scaled_count(48); seed++) {
        uint64_t random_state = seed;
        bench_reset(bench);
        uint64_t cut_offsets[64];
        uint32_t cut_count = 0;
        uint32_t line_count = 14;
        for (uint32_t line = 0; line < line_count; line++) {
            uint64_t size = LINE_SIZES[random_below(&random_state, 13)];
            for (uint64_t index = 0; index < size; index++) {
                uint8_t byte =
                    random_below(&random_state, 64) == 0 ? '\r' : (uint8_t)('a' + random_below(&random_state, 26));
                text_append(&bench->text, &byte, 1);
            }
            // Every third document ends with a newline.
            if (line + 1 == line_count && seed % 3 != 0) break;
            uint64_t terminator = random_below(&random_state, 3);
            if (terminator > 0) text_append_literal(&bench->text, terminator == 1 ? "\r" : "\r\r");
            text_append_literal(&bench->text, "\n");
            for (uint32_t cut = 0; cut < 2; cut++) {
                uint64_t distance = random_below(&random_state, 6);
                if (distance <= bench->text.count && cut_count < 64) cut_offsets[cut_count++] = bench->text.count - distance;
            }
        }
        // The same lines stand in the base, and five of them are ghost lines.
        text_append(&bench->base_text, bench->text.items, bench->text.count);
        bench_append_hunk(bench, 3, 5, 3, 0);
        check_bench(bench, "line steps", seed, true, cut_offsets, cut_count, WRAP_CELL_COUNTS, 2, 4);
    }
}

// A document whose original store is exactly bytes [start_offset, end_offset) of `text`, as an
// allocation of that size; the bytes in front and behind are inserted and live in the added store.
static void document_create_around(Document *document, String text, uint64_t start_offset, uint64_t end_offset,
                                   Arena *arena) {
    uint64_t size = end_offset - start_offset;
    uint8_t *original = arena_allocate(arena, size, 1);
    ASSERT(original != nullptr);
    memcpy(original, text.data + start_offset, size);
    CHECK(document_create(document, {original, size}, 1, nullptr));
    DocumentEdit edits[2];
    uint64_t edit_count = 0;
    if (start_offset > 0) edits[edit_count++] = {0, 0, {text.data, start_offset}};
    if (end_offset < text.size) edits[edit_count++] = {size, 0, {text.data + end_offset, text.size - end_offset}};
    CHECK(document_apply_edits(document, edits, edit_count, 1));
    CHECK(document->size == text.size);
}

// A cluster never spans two segments, and no row holds bytes of the line terminator. Each segment
// of a long line in turn is the whole original store of its document, so that in the guarded run
// a read behind the segment faults; the bytes behind each segment would continue its last cluster
// if cluster_next were shown them.
static void test_segments_as_allocations(Bench *bench) {
    static const uint32_t WRAP_CELL_COUNTS[] = {0, 16, 80};
    bench_reset(bench);
    text_append_literal(&bench->text, "first\n");
    uint64_t line_start_offset = bench->text.count;
    // A letter in front of the first boundary and its combining marks behind it.
    text_append_repeated(&bench->text, "a", SEGMENT_STRIDE - 1);
    text_append_literal(&bench->text, "e\xCC\x81\xCC\x88");
    // A woman in front of the second boundary, the joiner and the girl behind it.
    text_append_repeated(&bench->text, "b", SEGMENT_STRIDE - 4 - 4);
    text_append_literal(&bench->text, "\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA7");
    // One regional indicator on each side of the third boundary.
    text_append_repeated(&bench->text, "c", SEGMENT_STRIDE - 7 - 4);
    text_append_literal(&bench->text, "\xF0\x9F\x87\xA9\xF0\x9F\x87\xAA");
    // An emoji in front of the fourth boundary and its variation selector behind it.
    text_append_repeated(&bench->text, "d", SEGMENT_STRIDE - 4 - 3);
    text_append_literal(&bench->text, "\xE2\x9D\xA4\xEF\xB8\x8F");
    // The line ends with a letter, and its line terminator begins with a combining mark's worth
    // of bytes that belong to the next line only by the newline between them.
    text_append_repeated(&bench->text, "f", 40);
    uint64_t line_content_end_offset = bench->text.count;
    text_append_literal(&bench->text, "\r\n\xCC\x81last");
    String text = text_copy_exact(&bench->text, &bench->arena);
    for (uint32_t segment = 0; segment < 5; segment++) {
        uint64_t start_offset = line_start_offset + segment * SEGMENT_STRIDE;
        uint64_t end_offset = minimum(start_offset + SEGMENT_STRIDE, line_content_end_offset);
        uint64_t arena_used_size = bench->arena.used_size;
        Document document;
        document_create_around(&document, text, start_offset, end_offset, &bench->arena);
        check_documents(bench, "segments as allocations", segment, &document, text, nullptr, nullptr, WRAP_CELL_COUNTS, 3,
                        4);
        static RowIterator iterator;
        Layout layout = {};
        layout.document = &document;
        layout.wrap_cell_count = 16;
        layout.tab_width = 4;
        row_iterator_set(&iterator, &layout, {1, segment, UINT32_MAX, false});
        CHECK(iterator.segment_start_offset == start_offset && iterator.row.end_offset == end_offset);
        document_destroy(&document);
        arena_rewind(&bench->arena, arena_used_size);
    }
}

static void test_walk_cost() {
    static RowIterator iterator;
    uint64_t line_count = memory_is_guarded() ? 20000 : (IS_OPTIMIZED_BUILD ? 1000000 : 100000);
    Array<uint8_t> text = array_create<uint8_t>(line_count * 40);
    for (uint64_t line = 0; line < line_count; line++) {
        text_append_literal(&text, "    result = compute(index, offset);   ");
        if (line + 1 < line_count) text_append_literal(&text, "\n");
    }
    Document document;
    CHECK(document_create(&document, {text.items, text.count}, 1, nullptr));
    Layout layout = {};
    layout.document = &document;
    layout.tab_width = 4;
    uint64_t forward_time = UINT64_MAX;
    uint64_t backward_time = UINT64_MAX;
    for (uint32_t round = 0; round < 3; round++) {
        row_iterator_set(&iterator, &layout, {0, 0, 0, false});
        uint64_t row_count = 1;
        uint64_t start_time = test_thread_time_nanoseconds();
        while (row_iterator_next(&iterator)) row_count += 1;
        forward_time = minimum(forward_time, test_thread_time_nanoseconds() - start_time);
        CHECK(row_count == line_count && iterator.row.end_offset == document.size);
        start_time = test_thread_time_nanoseconds();
        while (row_iterator_previous(&iterator)) row_count -= 1;
        backward_time = minimum(backward_time, test_thread_time_nanoseconds() - start_time);
        CHECK(row_count == 1 && iterator.row.start_offset == 0);
    }
    printf("walk over %llu lines of 40 bytes: %.1f ns per row forwards, %.1f ns per row backwards\n",
           (unsigned long long)line_count, (double)forward_time / (double)line_count,
           (double)backward_time / (double)line_count);
    // A step back that asks the document for every line costs twenty times a step on.
    if (IS_OPTIMIZED_BUILD && !memory_is_guarded()) CHECK(backward_time < 6 * forward_time);
    test_failure_count_before = test_failure_count;
    document_destroy(&document);
    array_destroy(&text);
}

// Inserts `unit_count` copies of `unit` at `offset`. The edits of one call share one copy of the
// unit in the added store, so a document of a terabyte costs the memory of its unit.
static void document_insert_repeated(Document *document, uint64_t offset, String unit, uint64_t unit_count) {
    static DocumentEdit edits[DOCUMENT_EDITS_PER_CALL_LIMIT];
    ASSERT(unit_count <= DOCUMENT_EDITS_PER_CALL_LIMIT);
    for (uint64_t index = 0; index < unit_count; index++) edits[index] = {offset, 0, unit};
    CHECK(document_apply_edits(document, edits, unit_count, 1));
}

static const uint8_t HUGE_LINE_PATTERN[] = "The quick brown fox\tjumps (over) \xE4\xB8\x96\xE7\x95\x8C the lazy dog; "
                                           "\xC3\xA9\xF0\x9F\x99\x82 x = y + 1; ";
constexpr uint64_t HUGE_LINE_PATTERN_SIZE = sizeof(HUGE_LINE_PATTERN) - 1;

// The start of segment `segment` of a line that repeats the pattern from its first byte on.
static uint64_t pattern_segment_start_offset(uint64_t content_size, uint64_t segment) {
    uint64_t nominal_offset = segment * SEGMENT_STRIDE;
    if (nominal_offset >= content_size) return content_size;
    uint64_t offset_in_pattern = nominal_offset % HUGE_LINE_PATTERN_SIZE;
    return nominal_offset - offset_in_pattern +
           utf8_step_start({HUGE_LINE_PATTERN, HUGE_LINE_PATTERN_SIZE}, offset_in_pattern);
}

// Every function on segment `segment` of line 0, which repeats the pattern for `content_size`
// bytes and is followed by one more line: the rows as the wrap rules give them for the bytes of the
// segment, and each row found again from its offsets and from its scroll fraction.
static void check_pattern_segment(const Layout *layout, Oracle *oracle, uint64_t content_size, uint64_t segment) {
    static RowIterator iterator;
    static uint8_t segment_bytes[SEGMENT_SIZE_LIMIT];
    uint64_t segment_start_offset = pattern_segment_start_offset(content_size, segment);
    uint64_t segment_end_offset = pattern_segment_start_offset(content_size, segment + 1);
    uint64_t segment_size = segment_end_offset - segment_start_offset;
    CHECK(segment_size > 0 && segment_size <= SEGMENT_SIZE_LIMIT);
    for (uint64_t index = 0; index < segment_size; index++) {
        segment_bytes[index] = HUGE_LINE_PATTERN[(segment_start_offset + index) % HUGE_LINE_PATTERN_SIZE];
    }
    oracle->wrap_cell_count = layout->wrap_cell_count;
    oracle->tab_width = layout->tab_width;
    bool is_last_segment = segment_end_offset == content_size;
    row_iterator_set(&iterator, layout, {0, (uint32_t)segment, 0, false});
    uint32_t row = 0;
    uint64_t row_start_offset = 0;
    double previous_fraction = -1;
    for (;;) {
        uint64_t row_end_offset =
            oracle_row_end_offset(oracle, {segment_bytes, segment_size}, row_start_offset, segment_size);
        RowPosition position = {0, (uint32_t)segment, row, false};
        CHECK(row_positions_equal(iterator.row.position, position));
        CHECK(iterator.row.start_offset == segment_start_offset + row_start_offset);
        CHECK(iterator.row.end_offset == segment_start_offset + row_end_offset);
        CHECK(iterator.row.is_line_start == (segment == 0 && row == 0));
        CHECK(iterator.row.is_line_end == (is_last_segment && row_end_offset == segment_size));
        uint8_t scratch[SEGMENT_SIZE_LIMIT];
        String row_text = layout_row_text(layout, &iterator.row, scratch);
        CHECK(row_text.size == row_end_offset - row_start_offset);
        CHECK(row_text.size <= SEGMENT_SIZE_LIMIT &&
              memcmp(row_text.data, segment_bytes + row_start_offset, row_text.size) == 0);

        bool is_segment_start = row == 0 && segment > 0;
        RowPosition row_in_front = position;
        if (row > 0) row_in_front.row = row - 1;
        CHECK(row_positions_equal(layout_row_at_offset(layout, iterator.row.start_offset, false), position));
        CHECK(row_positions_equal(layout_row_at_offset(layout, iterator.row.end_offset - 1, true), position));
        CHECK(row_positions_equal(layout_row_at_offset(layout, iterator.row.end_offset, true), position));
        if (!is_segment_start) {
            CHECK(row_positions_equal(layout_row_at_offset(layout, iterator.row.start_offset, true), row_in_front));
        } else {
            RowPosition found = layout_row_at_offset(layout, iterator.row.start_offset, true);
            CHECK(found.line == 0 && found.segment == segment - 1 && !found.is_ghost);
        }

        // The place is the offset in the line over the size of the line, halved by the two lines.
        double fraction = layout_scroll_fraction_of_row(layout, &iterator.row);
        double place = (double)iterator.row.start_offset / (double)content_size / 2;
        CHECK(fabs(fraction - place) <= place * 1e-15);
        CHECK(fraction > previous_fraction);
        previous_fraction = fraction;
        CHECK(row_positions_equal(layout_row_at_scroll_fraction(layout, fraction), position));

        if (row_end_offset == segment_size) break;
        CHECK(row_iterator_next(&iterator));
        row_start_offset = row_end_offset;
        row += 1;
    }
    CHECK(row_iterator_next(&iterator));
    if (is_last_segment) {
        CHECK(row_positions_equal(iterator.row.position, {1, 0, 0, false}) && iterator.row.start_offset == content_size + 1);
        CHECK(layout_scroll_fraction_of_row(layout, &iterator.row) == 0.5);
    } else {
        CHECK(row_positions_equal(iterator.row.position, {0, (uint32_t)segment + 1, 0, false}));
        CHECK(iterator.row.start_offset == segment_end_offset);
    }
    CHECK(row_iterator_previous(&iterator));
    CHECK(row_positions_equal(iterator.row.position, {0, (uint32_t)segment, row, false}));
}

// One line of a terabyte: the same answers at its start, in its middle and at its end.
static void test_terabyte_line(Bench *bench) {
    constexpr uint64_t UNIT_PATTERN_COUNT = ((1ull << 24) + HUGE_LINE_PATTERN_SIZE - 1) / HUGE_LINE_PATTERN_SIZE;
    bench_reset(bench);
    uint8_t *unit = arena_allocate(&bench->arena, UNIT_PATTERN_COUNT * HUGE_LINE_PATTERN_SIZE, 1);
    ASSERT(unit != nullptr);
    for (uint64_t index = 0; index < UNIT_PATTERN_COUNT; index++) {
        memcpy(unit + index * HUGE_LINE_PATTERN_SIZE, HUGE_LINE_PATTERN, HUGE_LINE_PATTERN_SIZE);
    }
    Document document;
    CHECK(document_create(&document, string_literal("\nthe line behind it"), 1, nullptr));
    document_insert_repeated(&document, 0, {unit, UNIT_PATTERN_COUNT * HUGE_LINE_PATTERN_SIZE},
                             DOCUMENT_EDITS_PER_CALL_LIMIT);
    uint64_t content_size = UNIT_PATTERN_COUNT * HUGE_LINE_PATTERN_SIZE * DOCUMENT_EDITS_PER_CALL_LIMIT;
    CHECK(content_size >= 1ull << 40 && document.size == content_size + 19 && document_line_count(&document) == 2);
    uint64_t segment_count = (content_size + SEGMENT_STRIDE - 1) / SEGMENT_STRIDE;
    uint64_t random_state = 40;
    static const uint32_t WRAP_CELL_COUNTS[] = {0, 16, 80};
    for (uint32_t wrap_cell_count : WRAP_CELL_COUNTS) {
        Layout layout = {};
        layout.document = &document;
        layout.wrap_cell_count = wrap_cell_count;
        layout.tab_width = 4;
        const uint64_t segments[] = {0, 1, segment_count / 2, segment_count / 2 + 1, segment_count - 2, segment_count - 1};
        for (uint64_t segment : segments) check_pattern_segment(&layout, &bench->oracle, content_size, segment);
        uint32_t sample_count = wrap_cell_count == 0 ? 2000 : (IS_OPTIMIZED_BUILD && !memory_is_guarded() ? 20 : 2);
        for (uint32_t sample = 0; sample < sample_count; sample++) {
            check_pattern_segment(&layout, &bench->oracle, content_size, random_below(&random_state, segment_count));
        }
        static RowIterator iterator;
        row_iterator_set(&iterator, &layout, {0, UINT32_MAX, UINT32_MAX, false});
        CHECK(iterator.row.position.segment == segment_count - 1 && iterator.row.end_offset == content_size);
        CHECK(row_positions_equal(layout_row_at_offset(&layout, content_size, false), iterator.row.position));
        CHECK(row_positions_equal(layout_row_at_offset(&layout, content_size + 1, false), {1, 0, 0, false}));
        CHECK(row_positions_equal(layout_row_at_scroll_fraction(&layout, 0.5), {1, 0, 0, false}));
        case_report("terabyte line", 40, &layout);
    }
    document_destroy(&document);
}

// Scroll fractions are doubles. With 2^30 lines in front of a line of 2^19 rows of one byte each,
// line count times line size is 2^49, below the 2^50 that view/layout.h names, and every row is
// found again from its fraction.
static void test_scroll_fraction_precision(Bench *bench) {
    constexpr uint64_t TAB_COUNT = 1ull << 19;
    constexpr uint64_t NEWLINE_UNIT_SIZE = 1ull << 14;
    bench_reset(bench);
    uint8_t *newlines = arena_allocate(&bench->arena, NEWLINE_UNIT_SIZE, 1);
    uint8_t *tabs = arena_allocate(&bench->arena, TAB_COUNT, 1);
    ASSERT(newlines != nullptr && tabs != nullptr);
    memset(newlines, '\n', NEWLINE_UNIT_SIZE);
    memset(tabs, '\t', TAB_COUNT);
    for (uint32_t variant = 0; variant < 2; variant++) {
        // The line of tab characters is the last line, or stands in the middle of the document.
        uint64_t unit_count_in_front = variant == 0 ? DOCUMENT_EDITS_PER_CALL_LIMIT : DOCUMENT_EDITS_PER_CALL_LIMIT / 2;
        Document document;
        CHECK(document_create(&document, {tabs, TAB_COUNT}, 1, nullptr));
        document_insert_repeated(&document, 0, {newlines, NEWLINE_UNIT_SIZE}, unit_count_in_front);
        if (variant == 1) {
            document_insert_repeated(&document, document.size, {newlines, NEWLINE_UNIT_SIZE},
                                     DOCUMENT_EDITS_PER_CALL_LIMIT / 2);
        }
        uint64_t line = unit_count_in_front * NEWLINE_UNIT_SIZE;
        CHECK(document_line_count(&document) == (1ull << 30) + 1);
        Layout layout = {};
        layout.document = &document;
        layout.wrap_cell_count = 16;
        layout.tab_width = 16;
        uint64_t random_state = 49 + variant;
        uint32_t sample_count = memory_is_guarded() ? 200 : 3000;
        for (uint32_t sample = 0; sample < sample_count; sample++) {
            // The first two rows of the line, its last two, and rows anywhere.
            uint64_t tab =
                sample < 2 ? sample : (sample < 4 ? TAB_COUNT - 5 + sample : random_below(&random_state, TAB_COUNT - 1));
            // Every tab character fills a row of its own.
            Row rows[2];
            for (uint32_t index = 0; index < 2; index++) {
                rows[index].position = {line, (uint32_t)((tab + index) / SEGMENT_STRIDE),
                                        (uint32_t)((tab + index) % SEGMENT_STRIDE), false};
                rows[index].start_offset = line + tab + index;
                rows[index].end_offset = line + tab + index + 1;
                rows[index].is_line_start = tab + index == 0;
                rows[index].is_line_end = tab + index + 1 == TAB_COUNT;
            }
            if (sample % 64 == 0) {
                static RowIterator iterator;
                row_iterator_set(&iterator, &layout, rows[0].position);
                CHECK(rows_equal(&iterator.row, &rows[0]));
                CHECK(row_iterator_next(&iterator) && rows_equal(&iterator.row, &rows[1]));
            }
            double fraction = layout_scroll_fraction_of_row(&layout, &rows[0]);
            double next_fraction = layout_scroll_fraction_of_row(&layout, &rows[1]);
            CHECK(fraction < next_fraction);
            CHECK(row_positions_equal(layout_row_at_scroll_fraction(&layout, fraction), rows[0].position));
            CHECK(row_positions_equal(layout_row_at_scroll_fraction(&layout, next_fraction), rows[1].position));
        }
        case_report("scroll fraction precision", variant, &layout);
        document_destroy(&document);
    }

    // A document of 2^40 bytes at its worst: 2^39 lines in front of a line of 2^39 rows. Thousands
    // of neighbouring rows share a place then; the row found is one of those at the place asked for.
    constexpr uint64_t UNIT_SIZE = 1ull << 23;
    bench_reset(bench);
    newlines = arena_allocate(&bench->arena, UNIT_SIZE, 1);
    tabs = arena_allocate(&bench->arena, UNIT_SIZE, 1);
    ASSERT(newlines != nullptr && tabs != nullptr);
    memset(newlines, '\n', UNIT_SIZE);
    memset(tabs, '\t', UNIT_SIZE);
    Document document;
    CHECK(document_create(&document, {tabs, 0}, 1, nullptr));
    document_insert_repeated(&document, 0, {tabs, UNIT_SIZE}, DOCUMENT_EDITS_PER_CALL_LIMIT);
    document_insert_repeated(&document, 0, {newlines, UNIT_SIZE}, DOCUMENT_EDITS_PER_CALL_LIMIT);
    uint64_t line = 1ull << 39;
    CHECK(document.size == 1ull << 40 && document_line_count(&document) == line + 1);
    Layout layout = {};
    layout.document = &document;
    layout.wrap_cell_count = 16;
    layout.tab_width = 16;
    uint64_t random_state = 78;
    uint32_t shared_place_count = 0;
    uint32_t sample_count = memory_is_guarded() ? 100 : 1000;
    for (uint32_t sample = 0; sample < sample_count; sample++) {
        static RowIterator iterator;
        uint64_t tab = random_below(&random_state, line - 1);
        row_iterator_set(&iterator, &layout,
                         {line, (uint32_t)(tab / SEGMENT_STRIDE), (uint32_t)(tab % SEGMENT_STRIDE), false});
        CHECK(iterator.row.start_offset == line + tab && iterator.row.end_offset == line + tab + 1);
        double fraction = layout_scroll_fraction_of_row(&layout, &iterator.row);
        CHECK(row_iterator_next(&iterator) && iterator.row.start_offset == line + tab + 1);
        double next_fraction = layout_scroll_fraction_of_row(&layout, &iterator.row);
        CHECK(fraction <= next_fraction && next_fraction < 1);
        shared_place_count += fraction == next_fraction;
        RowPosition found = layout_row_at_scroll_fraction(&layout, fraction);
        CHECK(found.line == line && !found.is_ghost);
        row_iterator_set(&iterator, &layout, found);
        CHECK(row_positions_equal(iterator.row.position, found));
        CHECK(layout_scroll_fraction_of_row(&layout, &iterator.row) == fraction);
    }
    CHECK(shared_place_count > sample_count / 2);
    // A quarter of 2^39 + 1 lines is a quarter of a line behind line 2^37.
    CHECK(row_positions_equal(layout_row_at_scroll_fraction(&layout, 0.25), {line / 4, 0, 0, false}));
    CHECK(row_positions_equal(layout_row_at_offset(&layout, line / 2, false), {line / 2, 0, 0, false}));
    CHECK(row_positions_equal(
        layout_row_at_offset(&layout, document.size, false),
        {line, (uint32_t)((line - 1) / SEGMENT_STRIDE), (uint32_t)((line - 1) % SEGMENT_STRIDE), false}));
    case_report("scroll fraction precision", 2, &layout);
    document_destroy(&document);
}

// A line of more than LINE_SEGMENT_LIMIT segments: the bytes behind the last segment are not shown,
// and every function answers with the last row of the line for them.
static void test_line_segment_limit() {
    constexpr uint64_t UNIT_SIZE = 1ull << 26;
    constexpr uint64_t CALL_COUNT = 9;
    Arena arena = arena_create(UNIT_SIZE);
    uint8_t *unit = arena_allocate(&arena, UNIT_SIZE, 1);
    ASSERT(unit != nullptr);
    memset(unit, 'a', UNIT_SIZE);
    Document document;
    CHECK(document_create(&document, string_literal("\nlast"), 1, nullptr));
    for (uint64_t call = 0; call < CALL_COUNT; call++) {
        document_insert_repeated(&document, 0, {unit, UNIT_SIZE}, DOCUMENT_EDITS_PER_CALL_LIMIT);
    }
    uint64_t content_size = CALL_COUNT * DOCUMENT_EDITS_PER_CALL_LIMIT * UNIT_SIZE;
    uint64_t shown_size = (uint64_t)LINE_SEGMENT_LIMIT * SEGMENT_STRIDE;
    CHECK(content_size > shown_size && document.size == content_size + 5 && document_line_count(&document) == 2);
    static RowIterator iterator;
    static const uint32_t WRAP_CELL_COUNTS[] = {0, 80};
    for (uint32_t wrap_cell_count : WRAP_CELL_COUNTS) {
        Layout layout = {};
        layout.document = &document;
        layout.wrap_cell_count = wrap_cell_count;
        layout.tab_width = 4;
        // 8189 bytes are 102 rows of 80 cells and one of 29.
        uint32_t last_row = wrap_cell_count == 0 ? 0 : 102;
        RowPosition last = {0, LINE_SEGMENT_LIMIT - 1, last_row, false};
        uint64_t last_start_offset = shown_size - (wrap_cell_count == 0 ? SEGMENT_STRIDE : 29);
        row_iterator_set(&iterator, &layout, {0, UINT32_MAX, UINT32_MAX, false});
        CHECK(row_positions_equal(iterator.row.position, last));
        CHECK(iterator.row.start_offset == last_start_offset && iterator.row.end_offset == shown_size);
        CHECK(iterator.row.is_line_end && !iterator.row.is_line_start);
        uint8_t scratch[SEGMENT_SIZE_LIMIT];
        String row_text = layout_row_text(&layout, &iterator.row, scratch);
        CHECK(row_text.size == shown_size - last_start_offset && row_text.data[0] == 'a');
        double last_fraction = layout_scroll_fraction_of_row(&layout, &iterator.row);
        CHECK(fabs(last_fraction - (double)last_start_offset / (double)content_size / 2) < 1e-15);
        CHECK(row_positions_equal(layout_row_at_scroll_fraction(&layout, last_fraction), last));
        // The line behind it has the place 0.5; the bytes that are not shown have no row in between.
        CHECK(row_positions_equal(layout_row_at_scroll_fraction(&layout, 0.45), last));
        CHECK(row_positions_equal(layout_row_at_scroll_fraction(&layout, 0.49), {1, 0, 0, false}));

        CHECK(row_iterator_next(&iterator));
        CHECK(row_positions_equal(iterator.row.position, {1, 0, 0, false}));
        CHECK(iterator.row.start_offset == content_size + 1 && iterator.row.end_offset == document.size);
        CHECK(!row_iterator_next(&iterator));
        CHECK(row_iterator_previous(&iterator));
        CHECK(row_positions_equal(iterator.row.position, last) && iterator.row.end_offset == shown_size);
        CHECK(row_iterator_previous(&iterator));
        CHECK(iterator.row.end_offset == last_start_offset);

        for (uint32_t prefer = 0; prefer < 2; prefer++) {
            bool should_prefer_row_end = prefer == 1;
            CHECK(row_positions_equal(layout_row_at_offset(&layout, shown_size - 1, should_prefer_row_end), last));
            CHECK(row_positions_equal(layout_row_at_offset(&layout, shown_size, should_prefer_row_end), last));
            CHECK(row_positions_equal(layout_row_at_offset(&layout, shown_size + 1, should_prefer_row_end), last));
            CHECK(row_positions_equal(layout_row_at_offset(&layout, shown_size + SEGMENT_STRIDE, should_prefer_row_end),
                                      last));
            // 2^32 bytes behind the start of the last segment: the distance does not fit 32 bits.
            uint64_t far_offset = shown_size - SEGMENT_STRIDE + (1ull << 32) + 5;
            CHECK(row_positions_equal(layout_row_at_offset(&layout, far_offset, should_prefer_row_end), last));
            CHECK(row_positions_equal(layout_row_at_offset(&layout, content_size, should_prefer_row_end), last));
            CHECK(row_positions_equal(layout_row_at_offset(&layout, content_size + 1, should_prefer_row_end),
                                      {1, 0, 0, false}));
        }
        // The segment in the middle of the line starts where its number says.
        row_iterator_set(&iterator, &layout, {0, 1u << 31, 0, false});
        CHECK(iterator.row.start_offset == (1ull << 31) * SEGMENT_STRIDE);
        CHECK(row_positions_equal(layout_row_at_offset(&layout, (1ull << 31) * SEGMENT_STRIDE, false),
                                  {0, 1u << 31, 0, false}));
        case_report("line segment limit", wrap_cell_count, &layout);
    }
    document_destroy(&document);
    arena_destroy(&arena);
}

int main(int argc, char **argv) {
    // Other seeds and more rounds for a longer run: test_view_layout_model <first seed> <rounds>.
    uint64_t first_seed = 1;
    uint64_t round_count = scaled_count(400);
    if (argc > 1) string_parse_uint64(string_from_c_string(argv[1]), &first_seed);
    if (argc > 2) string_parse_uint64(string_from_c_string(argv[2]), &round_count);
    static Bench bench;
    bench_create(&bench);
    test_small_documents(&bench);
    test_wrap_rules_by_hand(&bench);
    test_positions_by_hand(&bench);
    test_scroll_fraction_ties(&bench);
    test_cluster_cell_counts();
    test_segment_sizes(&bench);
    test_line_steps(&bench);
    test_segments_as_allocations(&bench);
    test_walk_cost();
    test_terabyte_line(&bench);
    test_scroll_fraction_precision(&bench);
    test_line_segment_limit();
    bench_destroy(&bench);
    test_random_layouts("short lines", first_seed, (uint32_t)round_count, false);
    test_random_layouts("long lines", first_seed + 1000000, (uint32_t)(round_count / 8), true);
    return test_finish("view_layout_model");
}
