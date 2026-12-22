#include <cmath>
#include <cstdio>
#include <time.h>

#include "base/memory.h"
#include "test.h"
#include "text/utf8.h"
#include "view/layout.h"

#ifdef NDEBUG
constexpr bool IS_OPTIMIZED_BUILD = true;
#else
constexpr bool IS_OPTIMIZED_BUILD = false;
#endif

constexpr uint64_t MODEL_ROW_LIMIT = 1ull << 24;
constexpr uint64_t MODEL_LINE_LIMIT = 1ull << 23;
constexpr uint64_t MODEL_HUNK_LIMIT = 1ull << 21;
constexpr uint64_t MODEL_TEXT_SIZE_LIMIT = 1100ull << 20;
// Above this many rows a check looks at a random sample of them instead of at each one.
constexpr uint64_t MODEL_SAMPLED_ROW_COUNT = 400;
// Nanoseconds of processor time no call on a huge line may take on average: a gross bound that only
// a cost growing with the line would reach.
constexpr double HUGE_LINE_TIME_BOUND = 1e6;

// The oracle: the whole layout as one flat list of rows in the order they are shown, built by
// splitting each text into lines, each line into segments and each segment into rows with the
// rules of view/layout.h written down naively.
struct ModelLine {
    uint64_t start_offset;
    uint64_t content_end_offset;
};

struct ModelRow {
    Row row;
    uint64_t document_line;   // the line itself, or the document line a ghost row stands above
};

struct Model {
    String text;
    String base_text;
    Array<ModelLine> lines;
    Array<ModelLine> base_lines;
    Array<ModelRow> rows;
    // The index in `rows` of the first row of each document line, and the row count last.
    Array<uint64_t> line_first_rows;
};

static void model_create(Model *model) {
    model->lines = array_create<ModelLine>(MODEL_LINE_LIMIT);
    model->base_lines = array_create<ModelLine>(MODEL_LINE_LIMIT);
    model->rows = array_create<ModelRow>(MODEL_ROW_LIMIT);
    model->line_first_rows = array_create<uint64_t>(MODEL_LINE_LIMIT + 1);
}

static void model_destroy(Model *model) {
    array_destroy(&model->lines);
    array_destroy(&model->base_lines);
    array_destroy(&model->rows);
    array_destroy(&model->line_first_rows);
    *model = {};
}

static void model_split_lines(String text, Array<ModelLine> *lines) {
    array_clear(lines);
    uint64_t line_start_offset = 0;
    for (uint64_t offset = 0; offset <= text.size; offset += 1) {
        if (offset < text.size && text.data[offset] != '\n') continue;
        ModelLine *line = array_append(lines);
        ASSERT(line != nullptr);
        line->start_offset = line_start_offset;
        line->content_end_offset = offset;
        if (offset < text.size && offset > line_start_offset && text.data[offset - 1] == '\r') line->content_end_offset -= 1;
        line_start_offset = offset + 1;
    }
}

static uint32_t model_wrap_cell_count(const Layout *layout) {
    if (layout->wrap_cell_count == 0) return 0;
    return layout->wrap_cell_count < 6 ? 6 : layout->wrap_cell_count;
}

static uint64_t model_cluster_cell_count(const Layout *layout, Cluster cluster, uint64_t cell) {
    if (cluster.kind != ClusterKind::TabCharacter) return cluster.cell_count;
    uint64_t tab_width = layout->tab_width > 1024 ? 1024 : (layout->tab_width == 0 ? 1 : layout->tab_width);
    uint64_t cell_count = 0;
    do {
        cell_count += 1;
    } while ((cell + cell_count) % tab_width != 0);
    uint64_t wrap_cell_count = model_wrap_cell_count(layout);
    if (wrap_cell_count != 0 && cell + cell_count > wrap_cell_count) {
        cell_count = cell < wrap_cell_count ? wrap_cell_count - cell : 1;
    }
    return cell_count;
}

// The end of the row of `segment` that starts at `row_start_offset`.
static uint64_t model_row_end_offset(const Layout *layout, String segment, uint64_t row_start_offset) {
    uint64_t wrap_cell_count = model_wrap_cell_count(layout);
    if (wrap_cell_count == 0) return segment.size;
    uint64_t cell = 0;
    uint64_t offset = row_start_offset;
    uint64_t last_place = INVALID_OFFSET;
    bool is_previous_place = false;   // the row may end after the cluster before `offset`
    while (offset < segment.size) {
        Cluster cluster = cluster_next(segment.data + offset, segment.size - offset);
        uint64_t cell_count = model_cluster_cell_count(layout, cluster, cell);
        bool is_first_cluster = offset == row_start_offset;
        if (!is_first_cluster && (is_previous_place || cell_count == 2)) last_place = offset;
        if (!is_first_cluster && cell + cell_count > wrap_cell_count)
            return last_place != INVALID_OFFSET ? last_place : offset;
        is_previous_place = cell_count == 2 || cluster_class(cluster) == CodePointClass::Whitespace;
        cell += cell_count;
        offset += cluster.size;
    }
    return segment.size;
}

static void model_append_line_rows(Model *model, const Layout *layout, String text, const ModelLine *line,
                                   uint64_t line_index, bool is_ghost, uint64_t document_line) {
    String content = {text.data + line->start_offset, line->content_end_offset - line->start_offset};
    uint32_t segment = 0;
    uint64_t segment_start_offset = 0;
    for (;;) {
        uint64_t nominal_end_offset = (uint64_t)(segment + 1) * SEGMENT_STRIDE;
        uint64_t segment_end_offset =
            nominal_end_offset < content.size ? utf8_step_start(content, nominal_end_offset) : content.size;
        String segment_text = {content.data + segment_start_offset, segment_end_offset - segment_start_offset};
        CHECK(segment_text.size <= SEGMENT_SIZE_LIMIT);
        uint32_t row = 0;
        uint64_t row_start_offset = 0;
        for (;;) {
            uint64_t row_end_offset = model_row_end_offset(layout, segment_text, row_start_offset);
            ModelRow *model_row = array_append(&model->rows);
            ASSERT(model_row != nullptr);
            model_row->document_line = document_line;
            model_row->row.position = {line_index, segment, row, is_ghost};
            model_row->row.start_offset = line->start_offset + segment_start_offset + row_start_offset;
            model_row->row.end_offset = line->start_offset + segment_start_offset + row_end_offset;
            model_row->row.is_line_start = segment == 0 && row == 0;
            model_row->row.is_line_end = segment_end_offset == content.size && row_end_offset == segment_text.size;
            if (row_end_offset == segment_text.size) break;
            CHECK(row_end_offset > row_start_offset);
            row_start_offset = row_end_offset;
            row += 1;
        }
        if (segment_end_offset == content.size) break;
        segment_start_offset = segment_end_offset;
        segment += 1;
    }
}

static bool model_shows_ghost_rows(const Layout *layout) {
    return layout->should_show_ghost_rows && layout->base_document != nullptr;
}

// Appends the base lines of the hunks that start at `document_line`. Hunks ascend, so `hunk_index`
// only moves on.
static void model_append_ghost_rows(Model *model, const Layout *layout, uint64_t document_line, uint32_t *hunk_index) {
    while (*hunk_index < layout->hunk_count && layout->hunks[*hunk_index].document_first_line <= document_line) {
        const DiffHunk *hunk = &layout->hunks[*hunk_index];
        *hunk_index += 1;
        if (!model_shows_ghost_rows(layout) || hunk->document_first_line != document_line) continue;
        for (uint64_t line = hunk->base_first_line; line < hunk->base_first_line + hunk->base_line_count; line += 1) {
            model_append_line_rows(model, layout, model->base_text, &model->base_lines.items[line], line, true,
                                   document_line);
        }
    }
}

// `text` and `base_text` are the bytes of the layout's documents.
static void model_build(Model *model, const Layout *layout, String text, String base_text) {
    model->text = text;
    model->base_text = base_text;
    model_split_lines(text, &model->lines);
    model_split_lines(base_text, &model->base_lines);
    array_clear(&model->rows);
    array_clear(&model->line_first_rows);
    uint32_t hunk_index = 0;
    for (uint64_t line = 0; line < model->lines.count; line += 1) {
        model_append_ghost_rows(model, layout, line, &hunk_index);
        *array_append(&model->line_first_rows) = model->rows.count;
        model_append_line_rows(model, layout, text, &model->lines.items[line], line, false, line);
    }
    model_append_ghost_rows(model, layout, model->lines.count, &hunk_index);
    *array_append(&model->line_first_rows) = model->rows.count;
}

static uint64_t random_below(uint64_t *random_state, uint64_t limit) {
    return random_next(random_state) % limit;
}

static void text_append_bytes(Array<uint8_t> *text, const uint8_t *bytes, uint64_t size) {
    uint8_t *target = array_append(text, size);
    ASSERT(target != nullptr);
    memcpy(target, bytes, size);
}

static void text_append_code_point(Array<uint8_t> *text, uint32_t code_point) {
    uint8_t bytes[4];
    uint32_t size = utf8_encode(code_point, bytes, sizeof(bytes));
    text_append_bytes(text, bytes, size);
}

// One random piece of line content: never a newline. It may be a '\r', which becomes part of the
// line terminator when it ends up directly in front of the newline.
static void text_append_random_atom(Array<uint8_t> *text, uint64_t *random_state, uint32_t flavor) {
    static const uint32_t EMOJI[] = {0x1F600, 0x1F44D, 0x2764, 0x1F3F4, 0x1F1E9, 0x1F1EA, 0x1F468, 0x1F469, 0x1F467, 0x263A};
    static const uint32_t MARKS[] = {0x0301, 0x0308, 0x20DD, 0x0E31, 0x093F};
    static const uint32_t INVISIBLE[] = {0x200B, 0xFEFF, 0x00A0, 0x2028, 0xE0001, 0x00AD, 0xFFFE};
    uint64_t kind = random_below(random_state, 20);
    if (flavor == 0 && kind >= 8) kind = random_below(random_state, 8);
    if (flavor == 1 && kind < 6) kind = 8;
    switch (kind) {
    case 0:
    case 1:
    case 2:
    case 3: {
        uint64_t letter_count = 1 + random_below(random_state, 10);
        for (uint64_t letter = 0; letter < letter_count; letter += 1) {
            *array_append(text) = (uint8_t)('a' + random_below(random_state, 26));
        }
        break;
    }
    case 4:
    case 5: {
        uint64_t space_count = 1 + random_below(random_state, 3);
        for (uint64_t space = 0; space < space_count; space += 1) *array_append(text) = ' ';
        break;
    }
    case 6: *array_append(text) = '\t'; break;
    case 7: *array_append(text) = (uint8_t)("(){};,.-+=<>"[random_below(random_state, 12)]); break;
    case 8:
    case 9: {
        uint64_t count = 1 + random_below(random_state, 6);
        for (uint64_t index = 0; index < count; index += 1) {
            text_append_code_point(text, 0x4E00 + (uint32_t)random_below(random_state, 500));
        }
        break;
    }
    case 10:
    case 11: {
        text_append_code_point(text, EMOJI[random_below(random_state, 10)]);
        if (random_below(random_state, 3) == 0) text_append_code_point(text, 0xFE0F);
        while (random_below(random_state, 3) == 0) {
            text_append_code_point(text, 0x200D);
            text_append_code_point(text, EMOJI[random_below(random_state, 10)]);
        }
        break;
    }
    case 12:
    case 13: {
        if (random_below(random_state, 4) != 0) *array_append(text) = (uint8_t)('a' + random_below(random_state, 26));
        uint64_t mark_count = 1 + random_below(random_state, random_below(random_state, 8) == 0 ? 40 : 4);
        for (uint64_t mark = 0; mark < mark_count; mark += 1) {
            text_append_code_point(text, MARKS[random_below(random_state, 5)]);
        }
        break;
    }
    case 14: {
        static const uint8_t CONTROL_CODES[] = {0x00, 0x01, 0x08, 0x0B, 0x0C, 0x1B, 0x1F, 0x7F};
        *array_append(text) = CONTROL_CODES[random_below(random_state, 8)];
        break;
    }
    case 15: text_append_code_point(text, 0x80 + (uint32_t)random_below(random_state, 0x20)); break;
    case 16:
    case 17: {
        static const uint8_t INVALID_BYTES[] = {0x80, 0xBF, 0xC0, 0xFF, 0xE4, 0xB8, 0xF0, 0x9F, 0x98, 0xED, 0xA0, 0xC3};
        uint64_t count = 1 + random_below(random_state, 4);
        for (uint64_t index = 0; index < count; index += 1)
            *array_append(text) = INVALID_BYTES[random_below(random_state, 12)];
        break;
    }
    case 18: text_append_code_point(text, INVISIBLE[random_below(random_state, 7)]); break;
    default: *array_append(text) = '\r'; break;
    }
}

// Appends `line_count` lines. Lines are short, sometimes a few hundred bytes and, when
// `long_line_size` is not 0, sometimes about that long.
static void text_append_random_lines(Array<uint8_t> *text, uint64_t *random_state, uint64_t line_count,
                                     uint64_t long_line_size) {
    for (uint64_t line = 0; line < line_count; line += 1) {
        uint32_t flavor = (uint32_t)random_below(random_state, 4);
        uint64_t shape = random_below(random_state, 20);
        uint64_t content_size = random_below(random_state, 40);
        if (shape == 0) content_size = 0;
        if (shape >= 17) content_size = random_below(random_state, 400);
        if (shape == 19 && long_line_size != 0)
            content_size = long_line_size / 2 + random_below(random_state, long_line_size);
        uint64_t content_start = text->count;
        while (text->count - content_start < content_size) text_append_random_atom(text, random_state, flavor);
        if (line + 1 < line_count) {
            if (random_below(random_state, 4) == 0) *array_append(text) = '\r';
            *array_append(text) = '\n';
        }
    }
}

// Hunks that ascend without touching, and the line counts of two documents they lie inside.
static void hunks_fill_random(Array<DiffHunk> *hunks, uint64_t *random_state, uint64_t hunk_count, bool has_base,
                              uint64_t *document_line_count, uint64_t *base_line_count) {
    array_clear(hunks);
    uint64_t document_line = 0;
    uint64_t base_line = 0;
    for (uint64_t index = 0; index < hunk_count; index += 1) {
        uint64_t equal_line_count = random_below(random_state, 4) + (index > 0 ? 1 : 0);
        DiffHunk *hunk = array_append(hunks);
        ASSERT(hunk != nullptr);
        hunk->base_first_line = base_line + equal_line_count;
        hunk->document_first_line = document_line + equal_line_count;
        hunk->base_line_count = has_base ? random_below(random_state, 4) : 0;
        hunk->document_line_count = random_below(random_state, 4);
        if (hunk->base_line_count + hunk->document_line_count == 0) {
            if (has_base && random_below(random_state, 2) == 0) {
                hunk->base_line_count = 1;
            } else {
                hunk->document_line_count = 1;
            }
        }
        base_line = hunk->base_first_line + hunk->base_line_count;
        document_line = hunk->document_first_line + hunk->document_line_count;
    }
    uint64_t equal_line_count = random_below(random_state, 3);
    if (document_line + equal_line_count == 0 || base_line + equal_line_count == 0) equal_line_count = 1;
    *document_line_count = document_line + equal_line_count;
    *base_line_count = base_line + equal_line_count;
}

// Cuts the document into pieces without changing its bytes: ranges are replaced by themselves.
static void document_cut_into_pieces(Document *document, String text, uint64_t *random_state, uint64_t cut_count) {
    for (uint64_t cut = 0; cut < cut_count && text.size > 0; cut += 1) {
        DocumentEdit edit = {};
        edit.offset = random_below(random_state, text.size);
        edit.removed_size = 1 + random_below(random_state, minimum<uint64_t>(text.size - edit.offset, 12));
        edit.inserted = {text.data + edit.offset, edit.removed_size};
        CHECK(document_apply_edits(document, &edit, 1, cut));
    }
}

static bool row_equals(const Row *a, const Row *b) {
    return a->position.line == b->position.line && a->position.segment == b->position.segment &&
           a->position.row == b->position.row && a->position.is_ghost == b->position.is_ghost &&
           a->start_offset == b->start_offset && a->end_offset == b->end_offset && a->is_line_start == b->is_line_start &&
           a->is_line_end == b->is_line_end;
}

static bool position_equals(RowPosition a, RowPosition b) {
    return a.line == b.line && a.segment == b.segment && a.row == b.row && a.is_ghost == b.is_ghost;
}

// Identifies the randomized case a failed check belongs to, so that it can be replayed.
static uint64_t failure_count_reported = 0;
static void report_case(const char *test_name, uint64_t seed, uint64_t round) {
    if (test_failure_count == failure_count_reported) return;
    failure_count_reported = test_failure_count;
    fprintf(stderr, "  in %s, seed %llu, round %llu\n", test_name, (unsigned long long)seed, (unsigned long long)round);
}

static void check_row_text(const Model *model, const Layout *layout, const Row *row) {
    uint8_t scratch[SEGMENT_SIZE_LIMIT];
    String text = layout_row_text(layout, row, scratch);
    String model_text = row->position.is_ghost ? model->base_text : model->text;
    CHECK(text.size == row->end_offset - row->start_offset);
    CHECK(text.size == 0 || memcmp(text.data, model_text.data + row->start_offset, text.size) == 0);
}

static void check_iterator_walk(const Model *model, const Layout *layout, RowIterator *iterator, uint64_t first_row) {
    uint64_t row_count = model->rows.count;
    row_iterator_set(iterator, layout, model->rows.items[first_row].row.position);
    CHECK(row_equals(&iterator->row, &model->rows.items[first_row].row));
    uint64_t index = first_row;
    while (row_iterator_next(iterator)) {
        index += 1;
        if (index >= row_count) break;
        CHECK(row_equals(&iterator->row, &model->rows.items[index].row));
    }
    CHECK(index == row_count - 1);
    if (index != row_count - 1) return;
    CHECK(row_equals(&iterator->row, &model->rows.items[index].row));
    while (row_iterator_previous(iterator)) {
        if (index == 0) {
            CHECK(false);
            return;
        }
        index -= 1;
        CHECK(row_equals(&iterator->row, &model->rows.items[index].row));
    }
    CHECK(index == 0);
    CHECK(row_equals(&iterator->row, &model->rows.items[0].row));
    while (index < first_row && row_iterator_next(iterator)) index += 1;
    CHECK(index == first_row);
    CHECK(row_equals(&iterator->row, &model->rows.items[first_row].row));
}

static void check_iterator(const Model *model, const Layout *layout, uint64_t *random_state) {
    static RowIterator iterator;
    uint64_t row_count = model->rows.count;
    CHECK(row_count > 0);
    for (uint64_t index = 0; index < row_count; index += 1) {
        const Row *row = &model->rows.items[index].row;
        // A sample always includes the rows at both ends of each segment.
        bool is_segment_start = row->position.row == 0;
        bool is_segment_end = index + 1 == row_count || model->rows.items[index + 1].row.position.row == 0;
        if (row_count > MODEL_SAMPLED_ROW_COUNT && random_below(random_state, row_count / MODEL_SAMPLED_ROW_COUNT) != 0 &&
            (row_count > 100 * MODEL_SAMPLED_ROW_COUNT || (!is_segment_start && !is_segment_end))) {
            continue;
        }
        row_iterator_set(&iterator, layout, row->position);
        CHECK(row_equals(&iterator.row, row));
        check_row_text(model, layout, &iterator.row);
        bool has_previous = row_iterator_previous(&iterator);
        CHECK(has_previous == (index > 0));
        CHECK(row_equals(&iterator.row, &model->rows.items[index - (has_previous ? 1 : 0)].row));
        row_iterator_set(&iterator, layout, row->position);
        bool has_next = row_iterator_next(&iterator);
        CHECK(has_next == (index + 1 < row_count));
        CHECK(row_equals(&iterator.row, &model->rows.items[index + (has_next ? 1 : 0)].row));
    }
    if (row_count <= 150) {
        for (uint64_t index = 0; index < row_count; index += 1) check_iterator_walk(model, layout, &iterator, index);
    } else {
        check_iterator_walk(model, layout, &iterator, random_below(random_state, row_count));
        if (row_count <= 100 * MODEL_SAMPLED_ROW_COUNT) {
            check_iterator_walk(model, layout, &iterator, 0);
            check_iterator_walk(model, layout, &iterator, row_count - 1);
        }
    }
}

// The index in model->rows of the row that row_iterator_set must choose for any position.
static uint64_t model_row_at_position(const Model *model, const Layout *layout, RowPosition position) {
    if (position.is_ghost) {
        if (layout->base_document != nullptr) position.line = minimum(position.line, model->base_lines.count - 1);
        // Far behind every line already; keeps the sums below from overflowing.
        position.line = minimum<uint64_t>(position.line, 1ull << 62);
        bool is_shown = false;
        uint64_t document_line = position.line;
        for (uint32_t hunk_index = 0; hunk_index < layout->hunk_count; hunk_index += 1) {
            const DiffHunk *hunk = &layout->hunks[hunk_index];
            if (hunk->base_first_line > position.line) break;
            if (position.line < hunk->base_first_line + hunk->base_line_count) {
                is_shown = model_shows_ghost_rows(layout);
                document_line = hunk->document_first_line;
            } else {
                document_line = hunk->document_first_line + hunk->document_line_count +
                                (position.line - hunk->base_first_line - hunk->base_line_count);
            }
        }
        if (!is_shown) return model->line_first_rows.items[minimum(document_line, model->lines.count - 1)];
    } else {
        position.line = minimum(position.line, model->lines.count - 1);
    }
    uint64_t best = INVALID_OFFSET;
    for (uint64_t index = 0; index < model->rows.count; index += 1) {
        const RowPosition *candidate = &model->rows.items[index].row.position;
        if (candidate->is_ghost != position.is_ghost || candidate->line != position.line) continue;
        if (candidate->segment > position.segment) break;
        if (best != INVALID_OFFSET && candidate->segment > model->rows.items[best].row.position.segment)
            best = INVALID_OFFSET;
        if (best == INVALID_OFFSET || candidate->row <= position.row) best = index;
    }
    return best;
}

static void check_iterator_set_anywhere(const Model *model, const Layout *layout, uint64_t *random_state,
                                        uint32_t round_count) {
    static RowIterator iterator;
    for (uint32_t round = 0; round < round_count; round += 1) {
        RowPosition position = {};
        position.is_ghost = random_below(random_state, 2) == 0;
        uint64_t line_count = position.is_ghost ? model->base_lines.count : model->lines.count;
        position.line = random_below(random_state, line_count + 3);
        position.segment = (uint32_t)random_below(random_state, 5);
        position.row = (uint32_t)random_below(random_state, 12);
        if (random_below(random_state, 8) == 0) position.line = UINT64_MAX - random_below(random_state, 2);
        if (random_below(random_state, 8) == 0) position.segment = UINT32_MAX - (uint32_t)random_below(random_state, 2);
        if (random_below(random_state, 4) == 0) position.row = UINT32_MAX - (uint32_t)random_below(random_state, 2);
        uint64_t expected = model_row_at_position(model, layout, position);
        row_iterator_set(&iterator, layout, position);
        CHECK(expected != INVALID_OFFSET && row_equals(&iterator.row, &model->rows.items[expected].row));
        // Setting the position that was chosen is a fixed point.
        RowPosition chosen = iterator.row.position;
        row_iterator_set(&iterator, layout, chosen);
        CHECK(position_equals(iterator.row.position, chosen));
    }
}

// The index in model->rows of the row that shows a document offset.
static uint64_t model_row_at_offset(const Model *model, uint64_t offset, bool should_prefer_row_end) {
    uint64_t line = 0;
    while (line + 1 < model->lines.count && model->lines.items[line + 1].start_offset <= offset) {
        // Lines are skipped in bulk only to keep a document of millions of lines affordable.
        uint64_t step = 1;
        while (line + step * 2 < model->lines.count && model->lines.items[line + step * 2].start_offset <= offset) step *= 2;
        line += step;
    }
    uint64_t found = INVALID_OFFSET;
    uint64_t previous = INVALID_OFFSET;
    for (uint64_t index = model->line_first_rows.items[line]; index < model->rows.count; index += 1) {
        const Row *row = &model->rows.items[index].row;
        if (row->position.is_ghost || row->start_offset > offset) break;
        previous = found;
        found = index;
    }
    const Row *row = &model->rows.items[found].row;
    if (should_prefer_row_end && row->start_offset == offset && !row->is_line_start) return previous;
    return found;
}

static void check_row_at_offset(const Model *model, const Layout *layout, uint64_t offset) {
    for (uint32_t preference = 0; preference < 2; preference += 1) {
        uint64_t expected = model_row_at_offset(model, minimum(offset, model->text.size), preference == 1);
        RowPosition position = layout_row_at_offset(layout, offset, preference == 1);
        CHECK(position_equals(position, model->rows.items[expected].row.position));
    }
}

static void check_rows_at_offsets(const Model *model, const Layout *layout, uint64_t *random_state) {
    uint64_t size = model->text.size;
    if (size <= 1000) {
        for (uint64_t offset = 0; offset <= size + 2; offset += 1) check_row_at_offset(model, layout, offset);
    } else {
        for (uint32_t round = 0; round < 60; round += 1) {
            const Row *row = &model->rows.items[random_below(random_state, model->rows.count)].row;
            if (row->position.is_ghost) continue;
            check_row_at_offset(model, layout, row->start_offset);
            check_row_at_offset(model, layout, row->start_offset + 1);
            check_row_at_offset(model, layout, row->end_offset);
            if (row->start_offset > 0) check_row_at_offset(model, layout, row->start_offset - 1);
            check_row_at_offset(model, layout, random_below(random_state, size + 1));
        }
    }
    check_row_at_offset(model, layout, size);
    check_row_at_offset(model, layout, UINT64_MAX);
}

// Every cluster of every row: its cell against the model's cell counts, and the positions on and
// around it against the offsets they are nearest to.
// In a long row only some clusters are looked at, because each lookup walks the row.
static void check_row_cells(const Layout *layout, String text, uint64_t *random_state) {
    // An allocation of exactly the row, so that under Guard Malloc a read past the row faults.
    static Arena row_arena = arena_create(SEGMENT_SIZE_LIMIT);
    arena_rewind(&row_arena, 0);
    uint8_t *row_bytes = arena_allocate(&row_arena, text.size, 1);
    ASSERT(row_bytes != nullptr || text.size == 0);
    if (text.size > 0) memcpy(row_bytes, text.data, text.size);
    text.data = row_bytes;
    uint64_t wrap_cell_count = model_wrap_cell_count(layout);
    uint64_t cell = 0;
    uint64_t offset = 0;
    CHECK(layout_offset_at_cell(layout, text, -1.0f) == 0);
    CHECK(layout_offset_at_cell(layout, text, 0.0f) == 0);
    CHECK(layout_offset_at_cell(layout, text, -INFINITY) == 0);
    CHECK(layout_offset_at_cell(layout, text, NAN) == 0);
    while (offset < text.size) {
        Cluster cluster = cluster_next(text.data + offset, text.size - offset);
        uint64_t cell_count = model_cluster_cell_count(layout, cluster, cell);
        CHECK(cell_count >= 1);
        CHECK(layout_cluster_cell_count(layout, cluster, (uint32_t)cell) == cell_count);
        if (text.size > 200 && random_below(random_state, text.size / 20) != 0) {
            cell += cell_count;
            offset += cluster.size;
            continue;
        }
        CHECK(layout_cell_at_offset(layout, text, (uint32_t)offset) == cell);
        for (uint32_t inside = 1; inside < cluster.size; inside += 1) {
            CHECK(layout_cell_at_offset(layout, text, (uint32_t)offset + inside) == cell);
        }
        uint32_t end_offset = (uint32_t)offset + cluster.size;
        float start_cell = (float)cell;
        float middle_cell = start_cell + (float)cell_count * 0.5f;
        CHECK(layout_offset_at_cell(layout, text, start_cell) == offset);
        CHECK(layout_offset_at_cell(layout, text, middle_cell) == end_offset);
        // A float has no room for fractions of a cell this far out.
        if (cell < (1u << 20)) {
            CHECK(layout_offset_at_cell(layout, text, start_cell + 0.25f) == offset);
            CHECK(layout_offset_at_cell(layout, text, middle_cell - 0.125f) == offset);
            CHECK(layout_offset_at_cell(layout, text, middle_cell + 0.125f) == end_offset);
        }
        CHECK(layout_offset_at_cell(layout, text, start_cell + (float)cell_count) == end_offset);
        for (uint64_t cell_inside = 1; cell_inside < cell_count && cell_inside < 8; cell_inside += 1) {
            uint32_t nearest = cell_inside * 2 < cell_count ? (uint32_t)offset : end_offset;
            CHECK(layout_offset_at_cell(layout, text, start_cell + (float)cell_inside) == nearest);
        }
        cell += cell_count;
        offset += cluster.size;
    }
    CHECK(wrap_cell_count == 0 || cell <= wrap_cell_count);
    CHECK(layout_cell_at_offset(layout, text, (uint32_t)text.size) == cell);
    CHECK(layout_cell_at_offset(layout, text, UINT32_MAX) == cell);
    CHECK(layout_offset_at_cell(layout, text, (float)cell) == text.size);
    CHECK(layout_offset_at_cell(layout, text, (float)cell + 0.5f) == text.size);
    CHECK(layout_offset_at_cell(layout, text, (float)cell + 1000.0f) == text.size);
    CHECK(layout_offset_at_cell(layout, text, INFINITY) == text.size);
}

static void check_cells(const Model *model, const Layout *layout, uint64_t *random_state) {
    uint64_t row_count = model->rows.count;
    for (uint64_t index = 0; index < row_count; index += 1) {
        if (row_count > MODEL_SAMPLED_ROW_COUNT && random_below(random_state, row_count / MODEL_SAMPLED_ROW_COUNT) != 0)
            continue;
        const Row *row = &model->rows.items[index].row;
        String text = row->position.is_ghost ? model->base_text : model->text;
        check_row_cells(layout, {text.data + row->start_offset, row->end_offset - row->start_offset}, random_state);
    }
}

static double model_scroll_fraction(const Model *model, const ModelRow *model_row) {
    double line_count = (double)model->lines.count;
    if (model_row->row.position.is_ghost) return (double)model_row->document_line / line_count;
    const ModelLine *line = &model->lines.items[model_row->document_line];
    uint64_t content_size = line->content_end_offset - line->start_offset;
    double line_fraction =
        content_size == 0 ? 0.0 : (double)(model_row->row.start_offset - line->start_offset) / (double)content_size;
    return ((double)model_row->document_line + line_fraction) / line_count;
}

// `hint` is a row near the one that is looked for; the search spreads out from it.
static uint64_t model_row_index(const Model *model, RowPosition position, uint64_t hint) {
    for (uint64_t distance = 0; distance <= model->rows.count; distance += 1) {
        if (hint + distance < model->rows.count &&
            position_equals(model->rows.items[hint + distance].row.position, position)) {
            return hint + distance;
        }
        if (distance <= hint && position_equals(model->rows.items[hint - distance].row.position, position)) {
            return hint - distance;
        }
    }
    return INVALID_OFFSET;
}

static void check_row_at_scroll_fraction(const Model *model, const Layout *layout, double scroll_fraction) {
    double target =
        scroll_fraction != scroll_fraction || scroll_fraction < 0.0 ? 0.0 : (scroll_fraction > 1.0 ? 1.0 : scroll_fraction);
    // Fractions do not decrease along the rows, so the nearest one is next to where they pass the target.
    uint64_t low = 0;
    uint64_t high = model->rows.count;
    while (low < high) {
        uint64_t middle = low + (high - low) / 2;
        if (model_scroll_fraction(model, &model->rows.items[middle]) < target) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    double nearest_distance =
        low < model->rows.count ? fabs(model_scroll_fraction(model, &model->rows.items[low]) - target) : 2.0;
    if (low > 0)
        nearest_distance =
            minimum(nearest_distance, fabs(model_scroll_fraction(model, &model->rows.items[low - 1]) - target));

    RowPosition position = layout_row_at_scroll_fraction(layout, scroll_fraction);
    uint64_t found = model_row_index(model, position, minimum(low, model->rows.count - 1));
    CHECK(found != INVALID_OFFSET);
    if (found == INVALID_OFFSET) return;
    double found_fraction = model_scroll_fraction(model, &model->rows.items[found]);
    CHECK(fabs(found_fraction - target) <= nearest_distance + 1e-12);
    // Of the rows that share a place, the first one.
    CHECK(found == 0 || model_scroll_fraction(model, &model->rows.items[found - 1]) < found_fraction);
}

static void check_scroll_fractions(const Model *model, const Layout *layout, uint64_t *random_state) {
    uint64_t row_count = model->rows.count;
    double previous_fraction = 0.0;
    for (uint64_t index = 0; index < row_count; index += 1) {
        const ModelRow *model_row = &model->rows.items[index];
        double model_fraction = model_scroll_fraction(model, model_row);
        CHECK(model_fraction >= previous_fraction);
        previous_fraction = model_fraction;
        if (row_count > MODEL_SAMPLED_ROW_COUNT && random_below(random_state, row_count / MODEL_SAMPLED_ROW_COUNT) != 0)
            continue;
        double fraction = layout_scroll_fraction_of_row(layout, &model_row->row);
        CHECK(fraction >= 0.0 && fraction <= 1.0);
        CHECK(fabs(fraction - model_fraction) <= 1e-12);
        if (index > 0) CHECK(fraction >= layout_scroll_fraction_of_row(layout, &model->rows.items[index - 1].row));
    }
    static const double FIXED_FRACTIONS[] = {0.0, 1.0,      -0.0,     -1.0, 2.0, 0.5, 1e-300, 0.999999999999,
                                             NAN, INFINITY, -INFINITY};
    for (double fraction : FIXED_FRACTIONS) check_row_at_scroll_fraction(model, layout, fraction);
    for (uint32_t round = 0; round < 30; round += 1) {
        uint64_t index = random_below(random_state, row_count);
        double fraction = model_scroll_fraction(model, &model->rows.items[index]);
        check_row_at_scroll_fraction(model, layout, fraction);
        if (index + 1 < row_count) {
            double next_fraction = model_scroll_fraction(model, &model->rows.items[index + 1]);
            check_row_at_scroll_fraction(model, layout, (fraction + next_fraction) * 0.5);
            check_row_at_scroll_fraction(model, layout, fraction * 0.75 + next_fraction * 0.25);
            check_row_at_scroll_fraction(model, layout, fraction * 0.25 + next_fraction * 0.75);
        }
        check_row_at_scroll_fraction(model, layout, (double)random_below(random_state, 1000001) / 1000000.0);
    }
}

static void check_hunk_at_document_line(const Layout *layout, uint64_t line) {
    uint32_t expected = INVALID_INDEX;
    for (uint32_t hunk_index = 0; hunk_index < layout->hunk_count; hunk_index += 1) {
        const DiffHunk *hunk = &layout->hunks[hunk_index];
        bool is_inside = line >= hunk->document_first_line && line < hunk->document_first_line + hunk->document_line_count;
        bool is_below_removed_lines = line == hunk->document_first_line && hunk->base_line_count > 0;
        if (is_inside || is_below_removed_lines) expected = hunk_index;
    }
    CHECK(layout_hunk_at_document_line(layout, line) == expected);
}

static void check_hunk_at_base_line(const Layout *layout, uint64_t line) {
    uint32_t expected = INVALID_INDEX;
    for (uint32_t hunk_index = 0; hunk_index < layout->hunk_count; hunk_index += 1) {
        const DiffHunk *hunk = &layout->hunks[hunk_index];
        if (line >= hunk->base_first_line && line < hunk->base_first_line + hunk->base_line_count) expected = hunk_index;
    }
    CHECK(layout_hunk_at_base_line(layout, line) == expected);
}

static void check_hunk_lookups(const Model *model, const Layout *layout, uint64_t *random_state) {
    uint64_t document_line_count = model->lines.count + 3;
    uint64_t base_line_count = model->base_lines.count + 3;
    if ((document_line_count + base_line_count) * layout->hunk_count <= 1000000) {
        for (uint64_t line = 0; line < document_line_count; line += 1) check_hunk_at_document_line(layout, line);
        for (uint64_t line = 0; line < base_line_count; line += 1) check_hunk_at_base_line(layout, line);
    } else {
        for (uint32_t round = 0; round < 40; round += 1) {
            check_hunk_at_document_line(layout, random_below(random_state, document_line_count));
            check_hunk_at_base_line(layout, random_below(random_state, base_line_count));
        }
    }
    // Hunks do not touch, so the lines at and around the ends of each hunk are known without a scan.
    for (uint32_t hunk_index = 0; hunk_index < layout->hunk_count; hunk_index += 1) {
        const DiffHunk *hunk = &layout->hunks[hunk_index];
        uint64_t document_end_line = hunk->document_first_line + hunk->document_line_count;
        uint64_t base_end_line = hunk->base_first_line + hunk->base_line_count;
        bool is_at_first_line = hunk->document_line_count > 0 || hunk->base_line_count > 0;
        CHECK(layout_hunk_at_document_line(layout, hunk->document_first_line) ==
              (is_at_first_line ? hunk_index : INVALID_INDEX));
        if (hunk->document_line_count > 0) CHECK(layout_hunk_at_document_line(layout, document_end_line - 1) == hunk_index);
        if (hunk->document_line_count > 0) CHECK(layout_hunk_at_document_line(layout, document_end_line) == INVALID_INDEX);
        if (hunk->document_first_line > 0)
            CHECK(layout_hunk_at_document_line(layout, hunk->document_first_line - 1) != hunk_index);
        if (hunk->base_line_count > 0) CHECK(layout_hunk_at_base_line(layout, hunk->base_first_line) == hunk_index);
        if (hunk->base_line_count > 0) CHECK(layout_hunk_at_base_line(layout, base_end_line - 1) == hunk_index);
        CHECK(layout_hunk_at_base_line(layout, base_end_line) == INVALID_INDEX);
        if (hunk->base_first_line > 0) CHECK(layout_hunk_at_base_line(layout, hunk->base_first_line - 1) == INVALID_INDEX);
    }
    CHECK(layout_hunk_at_document_line(layout, UINT64_MAX) == INVALID_INDEX);
    CHECK(layout_hunk_at_base_line(layout, UINT64_MAX) == INVALID_INDEX);
}

static void check_layout(const Model *model, const Layout *layout, uint64_t *random_state) {
    check_iterator(model, layout, random_state);
    check_iterator_set_anywhere(model, layout, random_state, 40);
    check_rows_at_offsets(model, layout, random_state);
    check_cells(model, layout, random_state);
    check_scroll_fractions(model, layout, random_state);
    check_hunk_lookups(model, layout, random_state);
}

// Texts up to this size are handed to their document as an arena allocation of exactly their size,
// so that under Guard Malloc a read past the end of a document faults.
constexpr uint64_t FIXTURE_COPIED_TEXT_SIZE_LIMIT = 64ull << 20;

struct Fixture {
    Array<uint8_t> text;
    Array<uint8_t> base_text;
    Array<DiffHunk> hunks;
    Arena document_arena;
    Document document;
    Document base_document;
    Model model;
};

static void fixture_create(Fixture *fixture) {
    fixture->text = array_create<uint8_t>(MODEL_TEXT_SIZE_LIMIT);
    fixture->base_text = array_create<uint8_t>(MODEL_TEXT_SIZE_LIMIT);
    fixture->hunks = array_create<DiffHunk>(MODEL_HUNK_LIMIT);
    fixture->document_arena = arena_create(2 * FIXTURE_COPIED_TEXT_SIZE_LIMIT);
    model_create(&fixture->model);
}

static void fixture_destroy(Fixture *fixture) {
    array_destroy(&fixture->text);
    array_destroy(&fixture->base_text);
    array_destroy(&fixture->hunks);
    arena_destroy(&fixture->document_arena);
    model_destroy(&fixture->model);
    *fixture = {};
}

static String fixture_text(const Fixture *fixture) {
    return {fixture->text.items, fixture->text.count};
}

static String fixture_base_text(const Fixture *fixture) {
    return {fixture->base_text.items, fixture->base_text.count};
}

static String fixture_copy_text(Fixture *fixture, String text) {
    if (text.size == 0 || text.size > FIXTURE_COPIED_TEXT_SIZE_LIMIT) return text;
    uint8_t *copy = arena_allocate(&fixture->document_arena, text.size, 1);
    ASSERT(copy != nullptr);
    memcpy(copy, text.data, text.size);
    return {copy, text.size};
}

// Creates the documents from fixture->text and fixture->base_text.
static void fixture_open_documents(Fixture *fixture, uint64_t *random_state, uint64_t cut_count) {
    CHECK(document_create(&fixture->document, fixture_copy_text(fixture, fixture_text(fixture)), 0, nullptr));
    CHECK(document_create(&fixture->base_document, fixture_copy_text(fixture, fixture_base_text(fixture)), 0, nullptr));
    document_cut_into_pieces(&fixture->document, fixture_text(fixture), random_state, cut_count);
}

static void fixture_close_documents(Fixture *fixture) {
    document_destroy(&fixture->document);
    document_destroy(&fixture->base_document);
    arena_rewind(&fixture->document_arena, 0);
}

static Layout fixture_layout(const Fixture *fixture, bool has_base, bool should_show_ghost_rows, uint32_t wrap_cell_count,
                             uint32_t tab_width) {
    Layout layout = {};
    layout.document = &fixture->document;
    layout.base_document = has_base ? &fixture->base_document : nullptr;
    layout.hunks = fixture->hunks.items;
    layout.hunk_count = (uint32_t)fixture->hunks.count;
    layout.should_show_ghost_rows = should_show_ghost_rows;
    layout.wrap_cell_count = wrap_cell_count;
    layout.tab_width = tab_width;
    return layout;
}

static void fixture_check(Fixture *fixture, const Layout *layout, uint64_t *random_state) {
    String base_text = layout->base_document != nullptr ? fixture_base_text(fixture) : String{};
    model_build(&fixture->model, layout, fixture_text(fixture), base_text);
    check_layout(&fixture->model, layout, random_state);
}

static void text_append_literal(Array<uint8_t> *text, const char *literal) {
    text_append_bytes(text, (const uint8_t *)literal, strlen(literal));
}

static void text_append_repeated(Array<uint8_t> *text, const char *literal, uint64_t count) {
    for (uint64_t index = 0; index < count; index += 1) text_append_literal(text, literal);
}

static void fixture_reset(Fixture *fixture) {
    array_clear(&fixture->text);
    array_clear(&fixture->base_text);
    array_clear(&fixture->hunks);
}

static void fixture_append_hunk(Fixture *fixture, uint64_t base_first_line, uint64_t base_line_count,
                                uint64_t document_first_line, uint64_t document_line_count) {
    *array_append(&fixture->hunks) = {base_first_line, base_line_count, document_first_line, document_line_count};
}

// Opens the documents of the texts and hunks the caller has filled in and checks them against the
// model at each of the wrap widths with ghost rows shown, and at the first one with ghost rows hidden.
static void fixture_check_wraps(Fixture *fixture, const char *test_name, uint64_t seed, const uint32_t *wrap_cell_counts,
                                uint32_t wrap_count, uint32_t tab_width) {
    uint64_t random_state = seed;
    fixture_open_documents(fixture, &random_state, 6);
    for (uint32_t index = 0; index < wrap_count; index += 1) {
        for (uint32_t ghost = 0; ghost < (fixture->hunks.count > 0 && index == 0 ? 2u : 1u); ghost += 1) {
            Layout layout = fixture_layout(fixture, true, ghost == 0, wrap_cell_counts[index], tab_width);
            fixture_check(fixture, &layout, &random_state);
            report_case(test_name, seed, index);
        }
    }
    fixture_close_documents(fixture);
}

// The number of rows the layout shows, counted with the iterator from the first row.
static uint64_t layout_count_rows(const Layout *layout) {
    static RowIterator iterator;
    row_iterator_set(&iterator, layout, {0, 0, 0, layout->should_show_ghost_rows});
    while (row_iterator_previous(&iterator)) {}
    uint64_t row_count = 1;
    while (row_iterator_next(&iterator)) row_count += 1;
    return row_count;
}

static const uint32_t COMMON_WRAP_CELL_COUNTS[] = {0, 6, 17, 80};

static void test_empty_document(Fixture *fixture) {
    static RowIterator iterator;
    static const char *const TEXTS[] = {"",    "\n",    "\r\n",   "\r",  "\r\r\n",    "a",
                                        "a\n", "a\r\n", "\n\n\n", "\na", "a\r\nb\r\n"};
    static const uint64_t ROW_COUNTS[] = {1, 2, 2, 1, 2, 1, 2, 2, 4, 2, 3};
    for (uint32_t index = 0; index < 11; index += 1) {
        fixture_reset(fixture);
        text_append_literal(&fixture->text, TEXTS[index]);
        uint64_t random_state = index;
        fixture_open_documents(fixture, &random_state, 2);
        for (uint32_t wrap_cell_count : COMMON_WRAP_CELL_COUNTS) {
            Layout layout = fixture_layout(fixture, false, true, wrap_cell_count, 4);
            fixture_check(fixture, &layout, &random_state);
            CHECK(layout_count_rows(&layout) == ROW_COUNTS[index]);
            layout.base_document = &fixture->base_document;
            fixture_check(fixture, &layout, &random_state);
            report_case("test_empty_document", index, wrap_cell_count);
        }
        fixture_close_documents(fixture);
    }

    fixture_reset(fixture);
    uint64_t random_state = 1;
    fixture_open_documents(fixture, &random_state, 0);
    Layout layout = fixture_layout(fixture, false, true, 16, 4);
    row_iterator_set(&iterator, &layout, {5, 5, 5, true});
    CHECK(position_equals(iterator.row.position, {0, 0, 0, false}));
    CHECK(iterator.row.start_offset == 0 && iterator.row.end_offset == 0);
    CHECK(iterator.row.is_line_start && iterator.row.is_line_end);
    CHECK(!row_iterator_next(&iterator) && !row_iterator_previous(&iterator));
    uint8_t scratch[SEGMENT_SIZE_LIMIT];
    String text = layout_row_text(&layout, &iterator.row, scratch);
    CHECK(text.size == 0);
    CHECK(layout_cell_at_offset(&layout, text, 0) == 0 && layout_cell_at_offset(&layout, text, 7) == 0);
    CHECK(layout_offset_at_cell(&layout, text, 3.5f) == 0);
    CHECK(position_equals(layout_row_at_offset(&layout, 0, false), {0, 0, 0, false}));
    CHECK(position_equals(layout_row_at_offset(&layout, 99, true), {0, 0, 0, false}));
    CHECK(layout_scroll_fraction_of_row(&layout, &iterator.row) == 0.0);
    CHECK(position_equals(layout_row_at_scroll_fraction(&layout, 1.0), {0, 0, 0, false}));
    CHECK(layout_hunk_at_document_line(&layout, 0) == INVALID_INDEX &&
          layout_hunk_at_base_line(&layout, 0) == INVALID_INDEX);
    fixture_close_documents(fixture);
}

static void test_empty_base_document(Fixture *fixture) {
    // The one empty line of an empty base was replaced by two lines.
    fixture_reset(fixture);
    text_append_literal(&fixture->text, "first\nsecond");
    fixture_append_hunk(fixture, 0, 1, 0, 2);
    fixture_check_wraps(fixture, "test_empty_base_document", 1, COMMON_WRAP_CELL_COUNTS, 4, 4);
    uint64_t random_state = 1;
    fixture_open_documents(fixture, &random_state, 0);
    Layout layout = fixture_layout(fixture, true, true, 0, 4);
    static RowIterator iterator;
    row_iterator_set(&iterator, &layout, {0, 0, 0, true});
    CHECK(position_equals(iterator.row.position, {0, 0, 0, true}));
    CHECK(iterator.row.start_offset == 0 && iterator.row.end_offset == 0 && iterator.row.is_line_start &&
          iterator.row.is_line_end);
    CHECK(!row_iterator_previous(&iterator));
    CHECK(row_iterator_next(&iterator) && position_equals(iterator.row.position, {0, 0, 0, false}));
    CHECK(layout_count_rows(&layout) == 3);
    layout.should_show_ghost_rows = false;
    CHECK(layout_count_rows(&layout) == 2);
    fixture_close_documents(fixture);

    // The base is empty and so is the document, but nothing is compared.
    fixture_reset(fixture);
    fixture_check_wraps(fixture, "test_empty_base_document", 2, COMMON_WRAP_CELL_COUNTS, 4, 4);
}

static void test_lines_removed_at_document_end(Fixture *fixture) {
    static RowIterator iterator;
    fixture_reset(fixture);
    text_append_literal(&fixture->text, "kept");
    text_append_literal(&fixture->base_text, "kept\nremoved one\nremoved two\r\n");
    fixture_append_hunk(fixture, 1, 3, 1, 0);
    fixture_check_wraps(fixture, "test_lines_removed_at_document_end", 1, COMMON_WRAP_CELL_COUNTS, 4, 4);

    uint64_t random_state = 1;
    fixture_open_documents(fixture, &random_state, 0);
    Layout layout = fixture_layout(fixture, true, true, 0, 4);
    CHECK(layout_count_rows(&layout) == 4);
    row_iterator_set(&iterator, &layout, {UINT64_MAX, 0, 0, true});
    CHECK(position_equals(iterator.row.position, {3, 0, 0, true}));
    CHECK(!row_iterator_next(&iterator));
    CHECK(layout_scroll_fraction_of_row(&layout, &iterator.row) == 1.0);
    CHECK(row_iterator_previous(&iterator) && row_iterator_previous(&iterator) && row_iterator_previous(&iterator));
    CHECK(position_equals(iterator.row.position, {0, 0, 0, false}));
    CHECK(position_equals(layout_row_at_scroll_fraction(&layout, 1.0), {1, 0, 0, true}));
    CHECK(position_equals(layout_row_at_scroll_fraction(&layout, 0.4), {0, 0, 0, false}));
    CHECK(layout_hunk_at_document_line(&layout, 1) == 0 && layout_hunk_at_document_line(&layout, 0) == INVALID_INDEX);

    // Hidden ghost lines become the row they would stand above; behind the last line that is the last line.
    layout.should_show_ghost_rows = false;
    CHECK(layout_count_rows(&layout) == 1);
    row_iterator_set(&iterator, &layout, {2, 0, 0, true});
    CHECK(position_equals(iterator.row.position, {0, 0, 0, false}));
    CHECK(position_equals(layout_row_at_scroll_fraction(&layout, 1.0), {0, 0, 0, false}));
    fixture_close_documents(fixture);
}

static const uint32_t WRAP_CELL_COUNTS[] = {0, 0, 1, 6, 7, 16, 33, 80, 200, 100000, UINT32_MAX};
static const uint32_t TAB_WIDTHS[] = {0, 1, 2, 3, 4, 4, 8, 16, 100, 5000, UINT32_MAX};

static void test_wide_clusters_at_odd_wrap(Fixture *fixture) {
    static RowIterator iterator;
    static const uint32_t WRAP_CELL_COUNTS_AROUND_ODD[] = {7, 17, 19, 21, 33};
    fixture_reset(fixture);
    text_append_repeated(&fixture->text, "\xE4\xB8\x96", 1000);
    text_append_literal(&fixture->text, "\na");
    text_append_repeated(&fixture->text, "\xE7\x95\x8C", 40);
    text_append_literal(&fixture->text, "\n");
    text_append_repeated(&fixture->text,
                         "ab\xE4\xB8\x96"
                         "c\xE7\x95\x8C\xE7\x95\x8C"
                         "d \xF0\x9F\x98\x80",
                         60);
    fixture_check_wraps(fixture, "test_wide_clusters_at_odd_wrap", 1, WRAP_CELL_COUNTS_AROUND_ODD, 5, 4);

    uint64_t random_state = 1;
    fixture_open_documents(fixture, &random_state, 0);
    Layout layout = fixture_layout(fixture, false, false, 17, 4);
    // 17 cells hold 8 clusters of two cells; the last cell stays empty.
    row_iterator_set(&iterator, &layout, {0, 0, 0, false});
    for (uint32_t row = 0; row < 125; row += 1) {
        CHECK(iterator.row.position.row == row && iterator.row.end_offset - iterator.row.start_offset == 24);
        uint8_t scratch[SEGMENT_SIZE_LIMIT];
        String text = layout_row_text(&layout, &iterator.row, scratch);
        CHECK(layout_cell_at_offset(&layout, text, 24) == 16);
        CHECK(layout_offset_at_cell(&layout, text, 16.9f) == 24);
        CHECK(layout_offset_at_cell(&layout, text, 14.9f) == 21 && layout_offset_at_cell(&layout, text, 15.0f) == 24);
        CHECK(row_iterator_next(&iterator));
    }
    // One cell and 8 clusters of two cells fill the row exactly.
    CHECK(position_equals(iterator.row.position, {1, 0, 0, false}) &&
          iterator.row.end_offset - iterator.row.start_offset == 25);
    fixture_close_documents(fixture);
}

static void test_tab_character_at_row_end(Fixture *fixture) {
    static RowIterator iterator;
    static const uint32_t WRAP_CELL_COUNT[] = {16};
    static const uint32_t TAB_WIDTHS_CHECKED[] = {1, 4, 8, 16, 100};
    for (uint32_t tab_width : TAB_WIDTHS_CHECKED) {
        fixture_reset(fixture);
        text_append_literal(&fixture->text, "aaaaaaaaaaaaaaa\tb\n");
        text_append_literal(&fixture->text, "aaaaaaaaaaaaaaaa\tb\n");
        text_append_literal(&fixture->text, "aaaa aaaaaaaaaaa\tb\n");
        text_append_literal(&fixture->text, "\t\t\t\t\t\t\t\t\t\t\t\t\t\t\t\t\t\t\t\n");
        text_append_literal(&fixture->text, "aaaaaaaaaaaaaaa\t\t\tb");
        fixture_check_wraps(fixture, "test_tab_character_at_row_end", tab_width, WRAP_CELL_COUNT, 1, tab_width);

        uint64_t random_state = 1;
        fixture_open_documents(fixture, &random_state, 0);
        Layout layout = fixture_layout(fixture, false, false, 16, tab_width);
        uint8_t scratch[SEGMENT_SIZE_LIMIT];

        // The tab character takes the one cell that is left; the row ends behind it.
        row_iterator_set(&iterator, &layout, {0, 0, 0, false});
        String text = layout_row_text(&layout, &iterator.row, scratch);
        CHECK(text.size == 16 && text.data[15] == '\t');
        CHECK(layout_cell_at_offset(&layout, text, 15) == 15 && layout_cell_at_offset(&layout, text, 16) == 16);
        CHECK(layout_cluster_cell_count(&layout, cluster_next(text.data + 15, 1), 15) == 1);
        CHECK(row_iterator_next(&iterator) && iterator.row.end_offset - iterator.row.start_offset == 1);

        // No cell is left: the tab character starts the next row and reaches its first tab stop,
        // or the end of the row when that comes first, and then nothing fits behind it.
        row_iterator_set(&iterator, &layout, {1, 0, 0, false});
        CHECK(iterator.row.end_offset - iterator.row.start_offset == 16);
        CHECK(row_iterator_next(&iterator));
        text = layout_row_text(&layout, &iterator.row, scratch);
        CHECK(text.size == (tab_width < 16 ? 2u : 1u) && text.data[0] == '\t');
        CHECK(layout_cell_at_offset(&layout, text, 1) == minimum<uint32_t>(tab_width, 16));

        // The row ends after the last whitespace instead of in front of the tab character.
        row_iterator_set(&iterator, &layout, {2, 0, 0, false});
        CHECK(iterator.row.end_offset - iterator.row.start_offset == 5);
        fixture_close_documents(fixture);
        report_case("test_tab_character_at_row_end (rows)", tab_width, 0);
    }
}

// The longest segments and the segments with the most rows.
static void test_full_segment_wrapped(Fixture *fixture) {
    static RowIterator iterator;
    static const uint32_t WRAP_CELL_COUNTS_CHECKED[] = {16, 0};
    fixture_reset(fixture);
    text_append_repeated(&fixture->text, "a", SEGMENT_STRIDE + 100);
    text_append_literal(&fixture->text, "\n");
    // A code point of four bytes and one cell across the first boundary makes segment 1 start 3
    // bytes early and reach SEGMENT_SIZE_LIMIT.
    text_append_repeated(&fixture->text, "b", SEGMENT_STRIDE - 3);
    text_append_literal(&fixture->text, "\xF0\x90\x80\x80");
    text_append_repeated(&fixture->text, "c", SEGMENT_STRIDE + 50);
    text_append_literal(&fixture->text, "\n");
    text_append_repeated(&fixture->text, "\t", SEGMENT_STRIDE + 7);
    fixture_check_wraps(fixture, "test_full_segment_wrapped", 16, WRAP_CELL_COUNTS_CHECKED, 2, 16);
    fixture_check_wraps(fixture, "test_full_segment_wrapped", 1024, WRAP_CELL_COUNTS_CHECKED, 2, 1024);

    uint64_t random_state = 1;
    fixture_open_documents(fixture, &random_state, 0);
    Layout layout = fixture_layout(fixture, false, false, 16, 16);
    row_iterator_set(&iterator, &layout, {0, 0, UINT32_MAX, false});
    CHECK(iterator.segment_row_count == (SEGMENT_STRIDE + 15) / 16 &&
          iterator.row.position.row == iterator.segment_row_count - 1);
    row_iterator_set(&iterator, &layout, {1, 1, UINT32_MAX, false});
    CHECK(iterator.segment_row_offsets[iterator.segment_row_count] == SEGMENT_SIZE_LIMIT);
    CHECK(iterator.segment_row_count == (SEGMENT_STRIDE + 15) / 16);
    CHECK(iterator.segment_count == 3 && !iterator.row.is_line_end);
    // Every tab character fills a row of its own: the most rows a segment can have.
    row_iterator_set(&iterator, &layout, {2, 0, UINT32_MAX, false});
    CHECK(iterator.segment_row_count == SEGMENT_STRIDE && iterator.row.position.row == SEGMENT_STRIDE - 1);
    CHECK(iterator.row.end_offset - iterator.row.start_offset == 1);
    CHECK(row_iterator_next(&iterator) && position_equals(iterator.row.position, {2, 1, 0, false}));
    CHECK(row_iterator_previous(&iterator) && position_equals(iterator.row.position, {2, 0, SEGMENT_STRIDE - 1, false}));
    fixture_close_documents(fixture);
}

// The narrowest wrap width is the widest cluster, so that no row has more cells than the wrap
// width; narrower widths count as it. The rows of a segment stay within their bound there.
static void test_narrowest_wrap(Fixture *fixture) {
    static RowIterator iterator;
    // Every code point and every byte that is no UTF-8: none is wider, and the widest is as wide.
    uint32_t widest_cell_count = 0;
    for (uint32_t code_point = 0; code_point <= 0x10FFFF; code_point += 1) {
        if (code_point >= 0xD800 && code_point <= 0xDFFF) continue;
        uint8_t bytes[4];
        uint32_t size = 0;
        if (code_point < 0x80) {
            bytes[size++] = (uint8_t)code_point;
        } else if (code_point < 0x800) {
            bytes[size++] = (uint8_t)(0xC0 | (code_point >> 6));
            bytes[size++] = (uint8_t)(0x80 | (code_point & 0x3F));
        } else if (code_point < 0x10000) {
            bytes[size++] = (uint8_t)(0xE0 | (code_point >> 12));
            bytes[size++] = (uint8_t)(0x80 | ((code_point >> 6) & 0x3F));
            bytes[size++] = (uint8_t)(0x80 | (code_point & 0x3F));
        } else {
            bytes[size++] = (uint8_t)(0xF0 | (code_point >> 18));
            bytes[size++] = (uint8_t)(0x80 | ((code_point >> 12) & 0x3F));
            bytes[size++] = (uint8_t)(0x80 | ((code_point >> 6) & 0x3F));
            bytes[size++] = (uint8_t)(0x80 | (code_point & 0x3F));
        }
        Cluster cluster = cluster_next(bytes, size);
        widest_cell_count = maximum<uint32_t>(widest_cell_count, cluster.cell_count);
    }
    for (uint32_t byte = 0x80; byte <= 0xFF; byte += 1) {
        uint8_t bytes[1] = {(uint8_t)byte};
        widest_cell_count = maximum<uint32_t>(widest_cell_count, cluster_next(bytes, 1).cell_count);
    }
    CHECK(widest_cell_count == WRAP_CELL_COUNT_MINIMUM);

    static const uint32_t WRAP_CELL_COUNTS_CHECKED[] = {1, 5, 6, 7, 9, 15};
    fixture_reset(fixture);
    text_append_repeated(&fixture->text, "a", SEGMENT_STRIDE + 100);
    text_append_literal(&fixture->text, "\n");
    text_append_repeated(&fixture->text, "\t", SEGMENT_STRIDE + 7);
    text_append_literal(&fixture->text, "\n");
    // Escapes of 6, 4 and 2 digits, clusters of two cells, words longer than a row and short ones.
    text_append_repeated(&fixture->text,
                         "\xF3\xA0\x80\x81\xC2\x85"
                         "ab\x01 a\xE4\xB8\x96"
                         "cdefghij k\xF0\x9F\x98\x80 \xF3\xA0\x80\x81\xF3\xA0\x80\x81 l\t\tm ",
                         300);
    fixture_check_wraps(fixture, "test_narrowest_wrap", 4, WRAP_CELL_COUNTS_CHECKED, 6, 4);
    fixture_check_wraps(fixture, "test_narrowest_wrap", 8, WRAP_CELL_COUNTS_CHECKED, 6, 8);

    uint64_t random_state = 1;
    fixture_open_documents(fixture, &random_state, 0);
    for (uint32_t wrap_cell_count = 1; wrap_cell_count <= 9; wrap_cell_count += 1) {
        uint32_t counted_cell_count = maximum(wrap_cell_count, WRAP_CELL_COUNT_MINIMUM);
        Layout layout = fixture_layout(fixture, false, false, wrap_cell_count, 8);
        row_iterator_set(&iterator, &layout, {0, 0, UINT32_MAX, false});
        CHECK(iterator.segment_row_count == (SEGMENT_STRIDE + counted_cell_count - 1) / counted_cell_count);
        // A tab character of 8 cells fills a row of fewer by itself: one row for each byte.
        row_iterator_set(&iterator, &layout, {1, 0, UINT32_MAX, false});
        CHECK(iterator.segment_row_count == (counted_cell_count <= 8 ? SEGMENT_STRIDE : (SEGMENT_STRIDE + 1) / 2));
        // An escape of 6 digits has a row to itself where the row has 6 cells, and fits it.
        row_iterator_set(&iterator, &layout, {2, 0, 0, false});
        uint8_t scratch[SEGMENT_SIZE_LIMIT];
        String text = layout_row_text(&layout, &iterator.row, scratch);
        CHECK(layout_cell_at_offset(&layout, text, 4) == 6);
        CHECK(text.size == (counted_cell_count < 10 ? 4u : 6u));
    }
    fixture_close_documents(fixture);
}

static void test_combining_marks(Fixture *fixture) {
    static RowIterator iterator;
    static const uint32_t WRAP_CELL_COUNTS_CHECKED[] = {0, 16, 80};
    uint64_t mark_count = memory_is_guarded() ? 1 << 15 : 1 << 19;
    fixture_reset(fixture);
    text_append_repeated(&fixture->text, "\xCC\x81", mark_count);
    text_append_literal(&fixture->text, "\ne");
    text_append_repeated(&fixture->text, "\xCC\x88", 3 * SEGMENT_STRIDE);
    fixture_check_wraps(fixture, "test_combining_marks", 1, WRAP_CELL_COUNTS_CHECKED, 3, 4);

    uint64_t random_state = 1;
    fixture_open_documents(fixture, &random_state, 0);
    for (uint32_t wrap_cell_count : WRAP_CELL_COUNTS_CHECKED) {
        Layout layout = fixture_layout(fixture, false, false, wrap_cell_count, 4);
        uint64_t start_time = time_now_nanoseconds();
        row_iterator_set(&iterator, &layout, {0, 0, 0, false});
        uint64_t row_count = 1;
        while (row_iterator_next(&iterator) && iterator.row.position.line == 0) row_count += 1;
        uint64_t elapsed_time = time_now_nanoseconds() - start_time;
        printf("combining marks: %llu bytes in one line, wrap %u: %llu rows walked in %.2f ms\n",
               (unsigned long long)(mark_count * 2), wrap_cell_count, (unsigned long long)row_count,
               (double)elapsed_time / 1e6);
        CHECK(row_count >= mark_count * 2 / SEGMENT_STRIDE);
    }
    fixture_close_documents(fixture);
}

// One line of exactly `line_size` bytes: letters, and `sequence` written `bytes_before_boundary`
// bytes in front of every nominal segment boundary, cut off where the line ends.
static void text_append_boundary_line(Array<uint8_t> *text, uint64_t line_size, String sequence,
                                      uint64_t bytes_before_boundary) {
    uint64_t line_start = text->count;
    for (uint64_t offset = 0; offset < line_size; offset += 1) *array_append(text) = (uint8_t)('a' + offset % 23);
    for (uint64_t boundary = SEGMENT_STRIDE; boundary < line_size + bytes_before_boundary; boundary += SEGMENT_STRIDE) {
        for (uint64_t index = 0; index < sequence.size; index += 1) {
            uint64_t offset = boundary - bytes_before_boundary + index;
            if (offset < line_size) text->items[line_start + offset] = sequence.data[index];
        }
    }
}

static void test_segment_boundaries(Fixture *fixture) {
    static RowIterator iterator;
    static const uint32_t WRAP_CELL_COUNTS_CHECKED[] = {0, 16, 100};
    static const char *const SEQUENCES[] = {"\xC3\xA9", "\xE4\xB8\x96",     "\xF0\x9F\x98\x80", "\x80\x80\x80\x80\x80\x80",
                                            "\xE4\xB8", "e\xCC\x81\xCC\x88"};
    for (uint32_t multiple = 1; multiple <= 3; multiple += 1) {
        for (int32_t difference = -1; difference <= 1; difference += 1) {
            uint64_t line_size = (uint64_t)((int64_t)(multiple * SEGMENT_STRIDE) + difference);
            fixture_reset(fixture);
            uint64_t line_count = 0;
            for (const char *sequence_literal : SEQUENCES) {
                String sequence = {(const uint8_t *)sequence_literal, strlen(sequence_literal)};
                for (uint64_t bytes_before_boundary = 1; bytes_before_boundary < sequence.size; bytes_before_boundary += 1) {
                    text_append_boundary_line(&fixture->text, line_size, sequence, bytes_before_boundary);
                    text_append_literal(&fixture->text, line_count % 2 == 0 ? "\n" : "\r\n");
                    line_count += 1;
                }
            }
            text_append_boundary_line(&fixture->text, line_size, {}, 0);
            line_count += 1;
            // The same lines stand in the base, and the first three are ghost lines.
            text_append_bytes(&fixture->base_text, fixture->text.items, fixture->text.count);
            fixture_append_hunk(fixture, 0, 3, 0, 0);
            fixture_check_wraps(fixture, "test_segment_boundaries", line_size, WRAP_CELL_COUNTS_CHECKED,
                                memory_is_guarded() ? 2 : 3, 4);

            uint64_t random_state = line_size;
            fixture_open_documents(fixture, &random_state, 4);
            Layout layout = fixture_layout(fixture, false, false, 0, 4);
            uint32_t segment_count = (uint32_t)((line_size + SEGMENT_STRIDE - 1) / SEGMENT_STRIDE);
            for (uint64_t line = 0; line < line_count; line += 1) {
                row_iterator_set(&iterator, &layout, {line, UINT32_MAX, 0, false});
                CHECK(iterator.segment_count == segment_count && iterator.row.position.segment == segment_count - 1);
                CHECK(iterator.row.end_offset - iterator.line_content_start_offset == line_size && iterator.row.is_line_end);
                CHECK(iterator.row.end_offset - iterator.row.start_offset <= SEGMENT_SIZE_LIMIT);
            }
            // A valid code point of three bytes that starts one byte in front of the boundary takes
            // the boundary with it; without its last byte it is two invalid bytes and does not.
            uint64_t line = 1;
            LineRange range = document_line_range(&fixture->document, line);
            if (multiple > 1) {
                row_iterator_set(&iterator, &layout, {line, 1, 0, false});
                CHECK(iterator.row.start_offset == range.start_offset + SEGMENT_STRIDE - 1);
            }
            if (difference == 1) {
                row_iterator_set(&iterator, &layout, {line, multiple, 0, false});
                CHECK(iterator.row.start_offset == range.start_offset + multiple * SEGMENT_STRIDE);
                CHECK(iterator.row.end_offset - iterator.row.start_offset == 1);
            }
            fixture_close_documents(fixture);
            report_case("test_segment_boundaries (segments)", line_size, 0);
        }
    }
}

static void test_ghost_lines_longer_than_a_segment(Fixture *fixture) {
    static const uint32_t WRAP_CELL_COUNTS_CHECKED[] = {0, 16, 80};
    for (uint64_t seed = 1; seed <= (memory_is_guarded() ? 2u : (IS_OPTIMIZED_BUILD ? 8u : 3u)); seed += 1) {
        uint64_t random_state = seed;
        fixture_reset(fixture);
        text_append_literal(&fixture->text, "one\ntwo\nthree");
        text_append_literal(&fixture->base_text, "one\n");
        for (uint32_t line = 0; line < 3; line += 1) {
            uint64_t content_start = fixture->base_text.count;
            uint64_t content_size = SEGMENT_STRIDE * (1 + line) + random_below(&random_state, 2 * SEGMENT_STRIDE);
            while (fixture->base_text.count - content_start < content_size) {
                text_append_random_atom(&fixture->base_text, &random_state, (uint32_t)seed % 4);
            }
            text_append_literal(&fixture->base_text, line == 1 ? "\r\n" : "\n");
        }
        text_append_literal(&fixture->base_text, "three");
        fixture_append_hunk(fixture, 1, 3, 1, 1);
        fixture_check_wraps(fixture, "test_ghost_lines_longer_than_a_segment", seed, WRAP_CELL_COUNTS_CHECKED, 3, 4);

        // The same lines removed at the end of the document.
        fixture_reset(fixture);
        text_append_literal(&fixture->text, "one");
        text_append_literal(&fixture->base_text, "one\n");
        uint64_t content_size = 3 * SEGMENT_STRIDE + random_below(&random_state, SEGMENT_STRIDE);
        while (fixture->base_text.count < content_size) text_append_random_atom(&fixture->base_text, &random_state, 3);
        fixture_append_hunk(fixture, 1, 1, 1, 0);
        fixture_check_wraps(fixture, "test_ghost_lines_longer_than_a_segment", seed, WRAP_CELL_COUNTS_CHECKED, 3, 4);
    }
}

static void test_million_hunks(Fixture *fixture) {
    static RowIterator iterator;
    uint64_t hunk_count = memory_is_guarded() ? 100000 : (IS_OPTIMIZED_BUILD ? 1000000 : 150000);
    uint64_t seed = 77;
    uint64_t random_state = seed;
    fixture_reset(fixture);
    uint64_t document_line_count;
    uint64_t base_line_count;
    hunks_fill_random(&fixture->hunks, &random_state, hunk_count, true, &document_line_count, &base_line_count);
    for (uint64_t line = 0; line < document_line_count; line += 1) {
        text_append_bytes(&fixture->text, (const uint8_t *)"line\t\xE4\xB8\x96", line % 9);
        if (line + 1 < document_line_count) *array_append(&fixture->text) = '\n';
    }
    for (uint64_t line = 0; line < base_line_count; line += 1) {
        text_append_bytes(&fixture->base_text, (const uint8_t *)"base line", line % 10);
        if (line + 1 < base_line_count) *array_append(&fixture->base_text) = '\n';
    }
    fixture_open_documents(fixture, &random_state, 8);
    for (uint32_t variant = 0; variant < 2; variant += 1) {
        Layout layout = fixture_layout(fixture, true, true, variant == 0 ? 16 : 0, 4);
        fixture_check(fixture, &layout, &random_state);
        report_case("test_million_hunks", seed, variant);
    }

    Layout layout = fixture_layout(fixture, true, true, 0, 4);
    uint32_t lookup_count = 1000000;
    uint64_t found_count = 0;
    uint64_t start_time = time_now_nanoseconds();
    for (uint32_t lookup = 0; lookup < lookup_count; lookup += 1) {
        found_count +=
            layout_hunk_at_document_line(&layout, random_below(&random_state, document_line_count)) != INVALID_INDEX;
        found_count += layout_hunk_at_base_line(&layout, random_below(&random_state, base_line_count)) != INVALID_INDEX;
    }
    uint64_t lookup_time = time_now_nanoseconds() - start_time;
    CHECK(found_count > 0);
    row_iterator_set(&iterator, &layout, {0, 0, 0, true});
    while (row_iterator_previous(&iterator)) {}
    uint64_t row_count = 1;
    start_time = time_now_nanoseconds();
    while (row_iterator_next(&iterator)) row_count += 1;
    uint64_t walk_time = time_now_nanoseconds() - start_time;
    CHECK(row_count == fixture->model.rows.count);
    printf(
        "%llu hunks: hunk lookup %.1f ns, row_iterator_next over %llu rows of %llu lines with ghost rows %.1f ns per row\n",
        (unsigned long long)hunk_count, (double)lookup_time / (2.0 * lookup_count), (unsigned long long)row_count,
        (unsigned long long)document_line_count, (double)walk_time / (double)row_count);
    fixture_close_documents(fixture);
}

// Appends `size` bytes that repeat `pattern`.
static void text_append_pattern(Array<uint8_t> *text, String pattern, uint64_t size) {
    uint8_t *bytes = array_append(text, size);
    ASSERT(bytes != nullptr);
    uint64_t filled_size = minimum(pattern.size, size);
    memcpy(bytes, pattern.data, filled_size);
    while (filled_size < size) {
        uint64_t copied_size = minimum(filled_size, size - filled_size);
        memcpy(bytes + filled_size, bytes, copied_size);
        filled_size += copied_size;
    }
}

static uint64_t content_segment_start_offset(String content, uint64_t segment) {
    uint64_t nominal_offset = segment * SEGMENT_STRIDE;
    return nominal_offset < content.size ? utf8_step_start(content, nominal_offset) : content.size;
}

// One segment of line 0, which starts at offset 0 and has `content` as its content: every row
// against the rows of the model, through each function.
static void check_huge_line_segment(const Layout *layout, String content, uint32_t segment) {
    static RowIterator iterator;
    static uint64_t random_state = 11;
    uint32_t segment_count = (uint32_t)((content.size + SEGMENT_STRIDE - 1) / SEGMENT_STRIDE);
    uint64_t line_count = document_line_count(layout->document);
    uint64_t segment_start_offset = content_segment_start_offset(content, segment);
    uint64_t segment_end_offset = content_segment_start_offset(content, segment + 1);
    String segment_text = {content.data + segment_start_offset, segment_end_offset - segment_start_offset};
    row_iterator_set(&iterator, layout, {0, segment, 0, false});
    CHECK(iterator.segment_count == segment_count);
    uint32_t row = 0;
    uint64_t row_start_offset = 0;
    for (;;) {
        uint64_t row_end_offset = model_row_end_offset(layout, segment_text, row_start_offset);
        RowPosition position = {0, segment, row, false};
        CHECK(position_equals(iterator.row.position, position));
        CHECK(iterator.row.start_offset == segment_start_offset + row_start_offset);
        CHECK(iterator.row.end_offset == segment_start_offset + row_end_offset);
        CHECK(iterator.row.is_line_start == (segment == 0 && row == 0));
        CHECK(iterator.row.is_line_end == (segment + 1 == segment_count && row_end_offset == segment_text.size));
        uint8_t scratch[SEGMENT_SIZE_LIMIT];
        String text = layout_row_text(layout, &iterator.row, scratch);
        CHECK(text.size == row_end_offset - row_start_offset);
        CHECK(memcmp(text.data, segment_text.data + row_start_offset, text.size) == 0);
        check_row_cells(layout, text, &random_state);
        CHECK(position_equals(layout_row_at_offset(layout, iterator.row.start_offset, false), position));
        CHECK(position_equals(layout_row_at_offset(layout, iterator.row.end_offset - 1, false), position));
        CHECK(position_equals(layout_row_at_offset(layout, iterator.row.end_offset - 1, true), position));
        CHECK(position_equals(layout_row_at_offset(layout, iterator.row.end_offset, true), position));
        double fraction = layout_scroll_fraction_of_row(layout, &iterator.row);
        CHECK(fabs(fraction - (double)iterator.row.start_offset / (double)content.size / (double)line_count) <= 1e-15);
        CHECK(position_equals(layout_row_at_scroll_fraction(layout, fraction), position));
        if (row_end_offset == segment_text.size) break;
        CHECK(row_iterator_next(&iterator));
        row_start_offset = row_end_offset;
        row += 1;
    }
    if (segment + 1 < segment_count) {
        CHECK(row_iterator_next(&iterator) && position_equals(iterator.row.position, {0, segment + 1, 0, false}));
        CHECK(iterator.row.start_offset == segment_end_offset);
        CHECK(row_iterator_previous(&iterator) && position_equals(iterator.row.position, {0, segment, row, false}));
    } else {
        CHECK(position_equals(layout_row_at_offset(layout, content.size + 1, false), {0, segment, row, false}));
        CHECK(row_iterator_next(&iterator) && position_equals(iterator.row.position, {1, 0, 0, false}));
        CHECK(row_iterator_previous(&iterator) && position_equals(iterator.row.position, {0, segment, row, false}));
    }
}

struct HugeLineTimes {
    double set;
    double next;
    double row_at_offset;
    double scroll_fraction_of_row;
    double row_at_scroll_fraction;
    double row_text;
};

// Average nanoseconds of processor time per call at random places among the segments
// [first_segment, first_segment + segment_count).
static HugeLineTimes measure_huge_line(const Layout *layout, uint64_t content_size, uint32_t first_segment,
                                       uint32_t segment_count, uint64_t *random_state) {
    static RowIterator iterator;
    constexpr uint32_t CALL_COUNT = 400;
    HugeLineTimes times = {};
    uint64_t first_offset = (uint64_t)first_segment * SEGMENT_STRIDE;
    uint64_t region_size = minimum((uint64_t)segment_count * SEGMENT_STRIDE, content_size - first_offset);
    uint64_t checksum = 0;
    uint64_t start_time = test_thread_time_nanoseconds();
    for (uint32_t call = 0; call < CALL_COUNT; call += 1) {
        uint32_t segment = first_segment + (uint32_t)random_below(random_state, segment_count);
        row_iterator_set(&iterator, layout, {0, segment, (uint32_t)random_below(random_state, 4), false});
        checksum += iterator.row.start_offset;
    }
    times.set = (double)(test_thread_time_nanoseconds() - start_time) / CALL_COUNT;
    row_iterator_set(&iterator, layout, {0, first_segment, 0, false});
    start_time = test_thread_time_nanoseconds();
    for (uint32_t call = 0; call < CALL_COUNT; call += 1) {
        if (!row_iterator_next(&iterator)) row_iterator_set(&iterator, layout, {0, first_segment, 0, false});
        checksum += iterator.row.start_offset;
    }
    times.next = (double)(test_thread_time_nanoseconds() - start_time) / CALL_COUNT;
    start_time = test_thread_time_nanoseconds();
    for (uint32_t call = 0; call < CALL_COUNT; call += 1) {
        checksum += layout_row_at_offset(layout, first_offset + random_below(random_state, region_size), call % 2 == 0).row;
    }
    times.row_at_offset = (double)(test_thread_time_nanoseconds() - start_time) / CALL_COUNT;
    double fraction_sum = 0.0;
    start_time = test_thread_time_nanoseconds();
    for (uint32_t call = 0; call < CALL_COUNT; call += 1) {
        Row row = iterator.row;
        row.start_offset = first_offset + random_below(random_state, region_size);
        fraction_sum += layout_scroll_fraction_of_row(layout, &row);
    }
    times.scroll_fraction_of_row = (double)(test_thread_time_nanoseconds() - start_time) / CALL_COUNT;
    double line_count = (double)document_line_count(layout->document);
    start_time = test_thread_time_nanoseconds();
    for (uint32_t call = 0; call < CALL_COUNT; call += 1) {
        double fraction =
            (double)(first_offset + random_below(random_state, region_size)) / (double)content_size / line_count;
        checksum += layout_row_at_scroll_fraction(layout, fraction).row;
    }
    times.row_at_scroll_fraction = (double)(test_thread_time_nanoseconds() - start_time) / CALL_COUNT;
    start_time = test_thread_time_nanoseconds();
    for (uint32_t call = 0; call < CALL_COUNT; call += 1) {
        uint8_t scratch[SEGMENT_SIZE_LIMIT];
        checksum += layout_row_text(layout, &iterator.row, scratch).size;
    }
    times.row_text = (double)(test_thread_time_nanoseconds() - start_time) / CALL_COUNT;
    CHECK(checksum > 0 && fraction_sum >= 0.0);
    return times;
}

static void test_huge_line(Fixture *fixture) {
    uint64_t content_size = memory_is_guarded() ? 4ull << 20 : (IS_OPTIMIZED_BUILD ? 256ull << 20 : 64ull << 20);
    String pattern = {(const uint8_t *)"The quick brown fox\tjumps (over) \xE4\xB8\x96\xE7\x95\x8C the lazy dog; "
                                       "\xC3\xA9\xF0\x9F\x99\x82 x = y + 1; ",
                      67};
    fixture_reset(fixture);
    text_append_pattern(&fixture->text, pattern, content_size);
    text_append_literal(&fixture->text, "\r\nthe line behind it");
    uint64_t random_state = 5;
    fixture_open_documents(fixture, &random_state, 16);
    String content = {fixture->text.items, content_size};
    uint32_t segment_count = (uint32_t)((content_size + SEGMENT_STRIDE - 1) / SEGMENT_STRIDE);
    uint32_t moved_boundary_count = 0;
    for (uint32_t segment = 1; segment < segment_count; segment += 1) {
        moved_boundary_count += content_segment_start_offset(content, segment) != (uint64_t)segment * SEGMENT_STRIDE;
    }
    CHECK(moved_boundary_count > segment_count / 20 && moved_boundary_count < segment_count);

    static const uint32_t WRAP_CELL_COUNTS_CHECKED[] = {0, 80};
    for (uint32_t wrap_cell_count : WRAP_CELL_COUNTS_CHECKED) {
        Layout layout = fixture_layout(fixture, false, false, wrap_cell_count, 4);
        uint32_t middle_segment = segment_count / 2;
        const uint32_t segments[] = {0,
                                     1,
                                     2,
                                     middle_segment - 1,
                                     middle_segment,
                                     middle_segment + 1,
                                     segment_count - 3,
                                     segment_count - 2,
                                     segment_count - 1};
        for (uint32_t segment : segments) check_huge_line_segment(&layout, content, segment);
        for (uint32_t round = 0; round < 12; round += 1) {
            check_huge_line_segment(&layout, content, (uint32_t)random_below(&random_state, segment_count));
        }
        static RowIterator iterator;
        row_iterator_set(&iterator, &layout, {0, UINT32_MAX, UINT32_MAX, false});
        CHECK(iterator.row.position.segment == segment_count - 1 && iterator.row.end_offset == content_size &&
              iterator.row.is_line_end);
        CHECK(position_equals(layout_row_at_offset(&layout, content_size, false), iterator.row.position));

        uint32_t region_segment_count = minimum<uint32_t>(64, segment_count / 4);
        HugeLineTimes start_times = measure_huge_line(&layout, content_size, 0, region_segment_count, &random_state);
        HugeLineTimes middle_times =
            measure_huge_line(&layout, content_size, middle_segment, region_segment_count, &random_state);
        HugeLineTimes end_times = measure_huge_line(&layout, content_size, segment_count - region_segment_count,
                                                    region_segment_count, &random_state);
        const HugeLineTimes *regions[] = {&start_times, &middle_times, &end_times};
        static const char *const REGION_NAMES[] = {"start", "middle", "end"};
        for (uint32_t region = 0; region < 3; region += 1) {
            const HugeLineTimes *times = regions[region];
            printf("one line of %llu MB, wrap %u, near its %s, ns per call: row_iterator_set %.0f, row_iterator_next %.0f, "
                   "layout_row_at_offset %.0f, layout_scroll_fraction_of_row %.0f, layout_row_at_scroll_fraction %.0f, "
                   "layout_row_text %.0f\n",
                   (unsigned long long)(content_size >> 20), wrap_cell_count, REGION_NAMES[region], times->set, times->next,
                   times->row_at_offset, times->scroll_fraction_of_row, times->row_at_scroll_fraction, times->row_text);
            if (IS_OPTIMIZED_BUILD && !memory_is_guarded()) {
                CHECK(times->set < HUGE_LINE_TIME_BOUND && times->next < HUGE_LINE_TIME_BOUND);
                CHECK(times->row_at_offset < HUGE_LINE_TIME_BOUND && times->scroll_fraction_of_row < HUGE_LINE_TIME_BOUND);
                CHECK(times->row_at_scroll_fraction < HUGE_LINE_TIME_BOUND && times->row_text < HUGE_LINE_TIME_BOUND);
            }
        }
    }
    fixture_close_documents(fixture);
    report_case("test_huge_line", 5, 0);
}

// The shortcut layout takes for printable ASCII rests on this.
static void test_ascii_clusters() {
    for (uint32_t first = 0x20; first < 0x7F; first += 1) {
        for (uint32_t second = 0; second < 0x80; second += 1) {
            uint8_t bytes[2] = {(uint8_t)first, (uint8_t)second};
            for (uint64_t available_size = 1; available_size <= 2; available_size += 1) {
                Cluster cluster = cluster_next(bytes, available_size);
                CHECK(cluster.size == 1 && cluster.cell_count == 1 && cluster.kind == ClusterKind::Text);
                CHECK((cluster_class(cluster) == CodePointClass::Whitespace) == (first == ' '));
            }
        }
    }
}

// Prints the average cost of the calls a frame makes, on the document the fixture has open.
// `line_size` is the size of every line with its terminator when all lines are alike, which lets
// the results be checked by arithmetic; 0 otherwise.
static void measure_document(const Fixture *fixture, const char *document_name, uint32_t wrap_cell_count,
                             uint64_t line_size) {
    static RowIterator iterator;
    uint32_t call_count = IS_OPTIMIZED_BUILD && !memory_is_guarded() ? 200000 : 2000;
    Layout layout = fixture_layout(fixture, false, false, wrap_cell_count, 4);
    uint64_t line_count = document_line_count(&fixture->document);
    uint64_t size = fixture->document.size;
    uint64_t random_state = 99;
    uint64_t checksum = 0;

    uint64_t start_time = time_now_nanoseconds();
    for (uint32_t call = 0; call < call_count; call += 1) {
        uint64_t line = random_below(&random_state, line_count);
        row_iterator_set(&iterator, &layout, {line, 0, 0, false});
        checksum += iterator.row.end_offset;
        if (line_size != 0) CHECK(iterator.row.start_offset == line * line_size);
    }
    double set_time = (double)(time_now_nanoseconds() - start_time) / call_count;

    start_time = time_now_nanoseconds();
    for (uint32_t call = 0; call < call_count; call += 1) {
        uint64_t offset = random_below(&random_state, size + 1);
        RowPosition position = layout_row_at_offset(&layout, offset, false);
        checksum += position.row;
        if (line_size != 0) CHECK(position.line == offset / line_size);
    }
    double row_at_offset_time = (double)(time_now_nanoseconds() - start_time) / call_count;

    start_time = time_now_nanoseconds();
    for (uint32_t call = 0; call < call_count; call += 1) {
        double fraction = (double)random_below(&random_state, 1ull << 40) / (double)(1ull << 40);
        RowPosition position = layout_row_at_scroll_fraction(&layout, fraction);
        checksum += position.row;
        CHECK(position.line + 1 >= (uint64_t)(fraction * (double)line_count) &&
              position.line <= (uint64_t)(fraction * (double)line_count) + 1);
    }
    double row_at_scroll_fraction_time = (double)(time_now_nanoseconds() - start_time) / call_count;

    row_iterator_set(&iterator, &layout, {random_below(&random_state, line_count / 2), 0, 0, false});
    uint64_t row_count = 0;
    start_time = time_now_nanoseconds();
    while (row_count < 5ull * call_count && row_iterator_next(&iterator)) {
        row_count += 1;
        checksum += iterator.row.end_offset;
    }
    double next_time = (double)(time_now_nanoseconds() - start_time) / (double)maximum<uint64_t>(row_count, 1);

    uint32_t viewport_count = call_count / 100;
    start_time = time_now_nanoseconds();
    for (uint32_t viewport = 0; viewport < viewport_count; viewport += 1) {
        row_iterator_set(&iterator, &layout, {random_below(&random_state, line_count), 0, 0, false});
        for (uint32_t row = 0; row < 100; row += 1) {
            uint8_t scratch[SEGMENT_SIZE_LIMIT];
            checksum += layout_row_text(&layout, &iterator.row, scratch).size;
            if (!row_iterator_next(&iterator)) break;
        }
    }
    double viewport_time = (double)(time_now_nanoseconds() - start_time) / viewport_count;
    CHECK(checksum > 0);
    printf("%s, wrap %u: row_iterator_set %.0f ns, row_iterator_next %.1f ns per row, layout_row_at_offset %.0f ns, "
           "layout_row_at_scroll_fraction %.0f ns, viewport of 100 rows (set, next, layout_row_text) %.2f microseconds\n",
           document_name, wrap_cell_count, set_time, next_time, row_at_offset_time, row_at_scroll_fraction_time,
           viewport_time / 1000.0);
}

static void test_measurements(Fixture *fixture) {
    static const uint32_t WRAP_CELL_COUNTS_MEASURED[] = {0, 30, 100};
    bool is_full_size = IS_OPTIMIZED_BUILD && !memory_is_guarded();
    uint64_t random_state = 3;

    uint8_t line[40];
    memset(line, ' ', sizeof(line));
    memcpy(line + 4, "result = compute(index, offset);", 32);
    line[39] = '\n';
    fixture_reset(fixture);
    text_append_pattern(&fixture->text, {line, sizeof(line)}, is_full_size ? 1ull << 30 : 1ull << 20);
    fixture_open_documents(fixture, &random_state, 0);
    for (uint32_t wrap_cell_count : WRAP_CELL_COUNTS_MEASURED) {
        measure_document(fixture, is_full_size ? "1 GB of 40-byte lines" : "1 MB of 40-byte lines", wrap_cell_count, 40);
    }
    fixture_close_documents(fixture);

    fixture_reset(fixture);
    for (uint32_t block = 0; block < (is_full_size ? 2000u : 20u); block += 1) {
        uint64_t block_start = fixture->text.count;
        text_append_random_lines(&fixture->text, &random_state, 100, 0);
        *array_append(&fixture->text) = '\n';
        // Program text: mostly ASCII, with a line of anything now and then.
        for (uint64_t offset = block_start; offset < fixture->text.count; offset += 1) {
            uint8_t byte = fixture->text.items[offset];
            if (offset - block_start > 200 && byte != '\n' && (byte < 0x20 || byte > 0x7E))
                fixture->text.items[offset] = 'e';
        }
    }
    fixture_open_documents(fixture, &random_state, 200);
    for (uint32_t wrap_cell_count : WRAP_CELL_COUNTS_MEASURED)
        measure_document(fixture, "ordinary text in 200 pieces", wrap_cell_count, 0);
    fixture_close_documents(fixture);
    report_case("test_measurements", 3, 0);
}

static void test_random_layouts(Fixture *fixture) {
    uint32_t round_count = memory_is_guarded() ? 250 : (IS_OPTIMIZED_BUILD ? 2500 : 300);
    uint64_t seed = 20261221;
    uint64_t random_state = seed;
    for (uint32_t round = 0; round < round_count; round += 1) {
        bool has_base = random_below(&random_state, 5) != 0;
        uint64_t document_line_count;
        uint64_t base_line_count;
        hunks_fill_random(&fixture->hunks, &random_state, random_below(&random_state, 7), has_base, &document_line_count,
                          &base_line_count);
        uint64_t long_line_size = round % 16 == 3 ? SEGMENT_STRIDE * (1 + random_below(&random_state, 2)) : 0;
        array_clear(&fixture->text);
        array_clear(&fixture->base_text);
        text_append_random_lines(&fixture->text, &random_state, document_line_count, long_line_size);
        text_append_random_lines(&fixture->base_text, &random_state, base_line_count, round % 32 == 3 ? long_line_size : 0);
        fixture_open_documents(fixture, &random_state, random_below(&random_state, 12));
        for (uint32_t variant = 0; variant < 3; variant += 1) {
            Layout layout = fixture_layout(fixture, has_base, random_below(&random_state, 4) != 0,
                                           WRAP_CELL_COUNTS[random_below(&random_state, 11)],
                                           TAB_WIDTHS[random_below(&random_state, 11)]);
            fixture_check(fixture, &layout, &random_state);
            report_case("test_random_layouts", seed, round);
        }
        fixture_close_documents(fixture);
    }
}

int main() {
    static Fixture fixture;
    fixture_create(&fixture);
    test_ascii_clusters();
    test_empty_document(&fixture);
    test_empty_base_document(&fixture);
    test_lines_removed_at_document_end(&fixture);
    test_wide_clusters_at_odd_wrap(&fixture);
    test_tab_character_at_row_end(&fixture);
    test_full_segment_wrapped(&fixture);
    test_narrowest_wrap(&fixture);
    test_combining_marks(&fixture);
    test_segment_boundaries(&fixture);
    test_ghost_lines_longer_than_a_segment(&fixture);
    test_million_hunks(&fixture);
    test_huge_line(&fixture);
    test_measurements(&fixture);
    test_random_layouts(&fixture);
    fixture_destroy(&fixture);
    return test_finish("view_layout");
}
