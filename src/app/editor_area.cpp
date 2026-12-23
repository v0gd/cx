#include "app/editor_area_internal.h"

#include <math.h>

#include "base/string.h"
#include "text/unicode.h"

constexpr uint32_t LINE_NUMBER_CELL_COUNT_MINIMUM = 3;
constexpr uint32_t LINE_NUMBER_DIGIT_LIMIT = 20;

// The whole multiples of `unit` in `size`, at most `limit`; 0 for a size that is not a number.
static uint32_t whole_unit_count(float size, float unit, uint32_t limit) {
    if (!(size > 0.0f && unit > 0.0f)) return 0;
    float count = floorf(size / unit);
    return count >= (float)limit ? limit : (uint32_t)count;
}

static uint32_t decimal_digit_count(uint64_t value) {
    uint32_t digit_count = 1;
    while (value >= 10) {
        value /= 10;
        digit_count += 1;
    }
    return digit_count;
}

EditorAreaGeometry editor_area_geometry(const UiMetrics *metrics, Rectangle rectangle, uint64_t line_count,
                                        const Settings *settings) {
    EditorAreaGeometry geometry = {};
    // Also 0 for a size that is not a number.
    float width = rectangle.width > 0.0f ? rectangle.width : 0.0f;
    float height = rectangle.height > 0.0f ? rectangle.height : 0.0f;
    geometry.rectangle = {rectangle.x, rectangle.y, width, height};
    if (settings->should_show_line_numbers) {
        geometry.line_number_cell_count = maximum(decimal_digit_count(line_count), LINE_NUMBER_CELL_COUNT_MINIMUM);
    }
    float cell_width = metrics->cell_width > 0.0f ? metrics->cell_width : 0.0f;
    float gutter_width = minimum((float)(geometry.line_number_cell_count + 2) * cell_width, width);
    float scrollbar_width = minimum(floorf(cell_width * 1.5f), width - gutter_width);
    float horizontal_scrollbar_height = floorf(cell_width * 1.5f);
    bool has_horizontal_scrollbar =
        !settings->should_wrap_lines && height >= metrics->cell_height + horizontal_scrollbar_height;
    if (!has_horizontal_scrollbar) horizontal_scrollbar_height = 0.0f;
    geometry.gutter = {rectangle.x, rectangle.y, gutter_width, height};
    geometry.viewport = {rectangle.x + gutter_width, rectangle.y, width - gutter_width - scrollbar_width,
                         height - horizontal_scrollbar_height};
    geometry.scrollbar = {geometry.viewport.x + geometry.viewport.width, rectangle.y, scrollbar_width, height};
    geometry.horizontal_scrollbar = {geometry.viewport.x, geometry.viewport.y + geometry.viewport.height,
                                     geometry.viewport.width, horizontal_scrollbar_height};
    geometry.viewport_row_count = whole_unit_count(geometry.viewport.height, metrics->cell_height, EDITOR_AREA_ROW_LIMIT);
    geometry.viewport_cell_count = whole_unit_count(geometry.viewport.width, cell_width, EDITOR_AREA_CELL_LIMIT);
    return geometry;
}

Layout editor_area_layout(const EditorArea *area, const EditorAreaGeometry *geometry) {
    const Document *document = area->document;
    const DocumentDiff *diff = area->diff;
    Layout layout = {};
    layout.document = document;
    layout.tab_width = area->settings->tab_width;
    if (area->settings->should_wrap_lines) layout.wrap_cell_count = maximum<uint32_t>(geometry->viewport_cell_count, 2) - 1;
    if (diff == nullptr || !diff->has_hunks || diff->hunks.count == 0 || diff->hunks.count > UINT32_MAX) return layout;
    if (diff->followed_change_sequence != document->change_sequence) return layout;

    // The hunks ascend, so the last one reaches furthest into both documents.
    const DiffHunk *last_hunk = &diff->hunks.items[diff->hunks.count - 1];
    uint64_t line_count = document_line_count(document);
    if (last_hunk->document_first_line > line_count ||
        last_hunk->document_line_count > line_count - last_hunk->document_first_line) {
        return layout;
    }
    const Document *base_document = area->diff_base != nullptr ? &area->diff_base->document : nullptr;
    if (base_document != nullptr) {
        uint64_t base_line_count = document_line_count(base_document);
        if (last_hunk->base_first_line > base_line_count ||
            last_hunk->base_line_count > base_line_count - last_hunk->base_first_line) {
            return layout;
        }
    }
    layout.base_document = base_document;
    layout.hunks = diff->hunks.items;
    layout.hunk_count = (uint32_t)diff->hunks.count;
    layout.should_show_ghost_rows = area->settings->should_show_ghost_rows;
    return layout;
}

// A row of the viewport with what the frame needs to know about its line.
struct VisibleRow {
    Row row;
    uint64_t line_start_offset;   // of the content of the row's line
    uint64_t line_end_offset;
    uint32_t hunk_index;          // the hunk the line lies in; INVALID_INDEX for none
    // Lines were removed above this row, or below it at the end of the document, and no ghost rows show them.
    bool has_removed_above;
    bool has_removed_below;
};

// One cluster of a row that reaches into the visible cells.
struct RowCluster {
    uint32_t offset;   // in the row
    uint32_t size;
    uint32_t cell;     // in the row
    uint32_t cell_count;
    ClusterKind kind;
};

// The clusters of one row from the first that is not scrolled out at the left up to the right edge
// of the viewport. Offsets and cells in front of them count as the start, those behind as the end.
struct RowCells {
    RowCluster *clusters;
    uint32_t cluster_count;
    uint32_t start_offset;
    uint32_t end_offset;
    uint32_t start_cell;
    uint32_t end_cell;
    bool is_row_end_reached;
};

// The tokens of the line that is being drawn, at the top of the scratch arena.
struct LineTokens {
    uint64_t line;
    bool is_ghost;
    bool is_loaded;
    Token *tokens;
    uint32_t token_count;
    uint64_t scratch_used_size;
    // The state behind the ghost line that was lexed to its end last: where the next ghost line starts.
    bool has_ghost_end_state;
    uint64_t ghost_end_line;
    SyntaxState ghost_end_state;
    // Ghost lines above the viewport are lexed once per frame.
    bool has_lexed_ghost_lines_above;
};

struct AreaFrame {
    Ui *ui;
    const EditorArea *area;
    const EditorAreaGeometry *geometry;
    Layout layout;
    float cell_width;
    float cell_height;
    float border;
    uint32_t viewport_row_count;
    uint32_t viewport_cell_count;

    VisibleRow *rows;
    uint32_t row_capacity;
    uint32_t row_count;
    float top_y;                   // of the first row, at or above the top of the viewport
    double top_scroll_fraction;    // the place of the first row
    double next_scroll_fraction;   // the place of the row below the first row; that of the first row when there is none

    uint32_t first_cell;           // the first cell that is at least partly visible
    double scroll_x;               // pixels scrolled out at the left
    uint32_t visible_cell_count;   // cells that are at least partly visible
    RowCluster *clusters;
    uint32_t cluster_capacity;

    uint64_t main_caret_line;      // INVALID_LINE without a main selection
    bool is_main_selection_empty;
};

static Color area_color(const AreaFrame *frame, ThemeColor color) {
    return frame->ui->theme->colors[(uint32_t)color];
}

// The first hunk that ends behind document line `line`; a hunk without document lines counts as
// ending behind the line it stands above. The hunk count when there is none. O(log hunks).
static uint32_t layout_first_hunk_ending_behind(const Layout *layout, uint64_t line) {
    uint32_t low = 0;
    uint32_t high = layout->hunk_count;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        const DiffHunk *hunk = &layout->hunks[middle];
        if (hunk->document_first_line + maximum<uint64_t>(hunk->document_line_count, 1) > line) {
            high = middle;
        } else {
            low = middle + 1;
        }
    }
    return low;
}

static bool layout_shows_ghost_rows(const Layout *layout) {
    return layout->should_show_ghost_rows && layout->base_document != nullptr;
}

// Walks the rows of the viewport from the top row of the view. O(rows), and O(SEGMENT_SIZE_LIMIT)
// for every segment entered with soft wrap.
static void area_collect_rows(AreaFrame *frame) {
    const Layout *layout = &frame->layout;
    const View *view = frame->area->view;
    Rectangle viewport = frame->geometry->viewport;
    float top_row_fraction = view->scroll.top_row_fraction;
    // Also true for a NaN.
    if (!(top_row_fraction >= 0.0f && top_row_fraction < 1.0f)) top_row_fraction = 0.0f;
    frame->top_y = viewport.y - floorf(top_row_fraction * frame->cell_height + 0.5f);
    float covered_height = viewport.y + viewport.height - frame->top_y;
    uint32_t wanted_row_count = whole_unit_count(covered_height, frame->cell_height, frame->row_capacity);
    if ((float)wanted_row_count * frame->cell_height < covered_height && wanted_row_count < frame->row_capacity) {
        wanted_row_count += 1;
    }

    RowIterator iterator;
    row_iterator_set(&iterator, layout, view_top_row(view, layout));
    uint32_t walked_hunk_index = 0;
    if (iterator.row.position.is_ghost) {
        walked_hunk_index = minimum(layout_hunk_at_base_line(layout, iterator.row.position.line), layout->hunk_count);
    } else {
        walked_hunk_index = layout_first_hunk_ending_behind(layout, iterator.row.position.line);
    }
    bool has_ghost_rows = layout_shows_ghost_rows(layout);
    uint64_t last_line = layout->document->newline_count;
    frame->row_count = 0;
    frame->top_scroll_fraction = layout_scroll_fraction_of_row(layout, &iterator.row);
    frame->next_scroll_fraction = frame->top_scroll_fraction;
    while (frame->row_count < wanted_row_count) {
        VisibleRow *visible = &frame->rows[frame->row_count];
        frame->row_count += 1;
        *visible = {};
        visible->row = iterator.row;
        visible->line_start_offset = iterator.line_content_start_offset;
        visible->line_end_offset = iterator.line_content_end_offset;
        visible->hunk_index = INVALID_INDEX;
        uint64_t line = iterator.row.position.line;
        if (iterator.row.position.is_ghost) {
            while (walked_hunk_index < layout->hunk_count && line >= layout->hunks[walked_hunk_index].base_first_line +
                                                                         layout->hunks[walked_hunk_index].base_line_count) {
                walked_hunk_index += 1;
            }
            if (walked_hunk_index < layout->hunk_count) visible->hunk_index = walked_hunk_index;
        } else {
            while (walked_hunk_index < layout->hunk_count) {
                const DiffHunk *hunk = &layout->hunks[walked_hunk_index];
                if (hunk->document_first_line + hunk->document_line_count > line) break;
                // Only a hunk without document lines ends at the line it starts at.
                if (hunk->document_first_line == line && iterator.row.is_line_start && !has_ghost_rows) {
                    visible->has_removed_above = true;
                }
                walked_hunk_index += 1;
            }
            if (walked_hunk_index < layout->hunk_count) {
                const DiffHunk *hunk = &layout->hunks[walked_hunk_index];
                if (hunk->document_line_count > 0 && hunk->document_first_line <= line)
                    visible->hunk_index = walked_hunk_index;
                if (hunk->document_line_count == 0 && line == last_line && iterator.row.is_line_end && !has_ghost_rows) {
                    visible->has_removed_below = true;
                }
            }
        }
        if (!row_iterator_next(&iterator)) break;
        if (frame->row_count == 1) frame->next_scroll_fraction = layout_scroll_fraction_of_row(layout, &iterator.row);
    }

    float first_cell = view->scroll.first_cell;
    // Also true for a NaN.
    if (!(first_cell > 0.0f) || layout->wrap_cell_count != 0) first_cell = 0.0f;
    first_cell = minimum(first_cell, (float)VIEW_FIRST_CELL_LIMIT);
    frame->scroll_x = floor((double)first_cell * (double)frame->cell_width + 0.5);
    frame->first_cell = (uint32_t)(frame->scroll_x / (double)frame->cell_width);
}

static bool is_printable_ascii_cluster(const uint8_t *data, uint64_t available_size) {
    return data[0] >= 0x20 && data[0] < 0x7F && (available_size == 1 || data[1] < 0x80);
}

// Lays out `text`, the bytes of one row. O(text.size) at worst: the clusters scrolled out at the
// left are passed, a run of printable ASCII at one comparison per byte, and the walk ends at the
// right edge of the viewport.
static RowCells area_measure_row(const AreaFrame *frame, String text) {
    const Layout *layout = &frame->layout;
    uint32_t size = (uint32_t)text.size;
    uint32_t first_cell = frame->first_cell;
    uint32_t offset = 0;
    uint32_t cell = 0;
    while (offset < size) {
        if (is_printable_ascii_cluster(text.data + offset, size - offset)) {
            if (cell + 1 > first_cell) break;
            cell += 1;
            offset += 1;
            continue;
        }
        Cluster cluster = cluster_next(text.data + offset, size - offset);
        uint32_t cell_count = layout_cluster_cell_count(layout, cluster, cell);
        if (cell + cell_count > first_cell) break;
        cell += cell_count;
        offset += cluster.size;
    }
    RowCells cells = {};
    cells.clusters = frame->clusters;
    cells.start_offset = offset;
    cells.start_cell = cell;
    uint32_t end_cell = first_cell + frame->visible_cell_count;
    while (offset < size && cell < end_cell && cells.cluster_count < frame->cluster_capacity) {
        RowCluster *row_cluster = &cells.clusters[cells.cluster_count];
        cells.cluster_count += 1;
        row_cluster->offset = offset;
        row_cluster->cell = cell;
        if (is_printable_ascii_cluster(text.data + offset, size - offset)) {
            row_cluster->size = 1;
            row_cluster->cell_count = 1;
            row_cluster->kind = ClusterKind::Text;
        } else {
            Cluster cluster = cluster_next(text.data + offset, size - offset);
            row_cluster->size = cluster.size;
            row_cluster->cell_count = layout_cluster_cell_count(layout, cluster, cell);
            row_cluster->kind = cluster.kind;
        }
        cell += row_cluster->cell_count;
        offset += row_cluster->size;
    }
    cells.end_offset = offset;
    cells.end_cell = cell;
    cells.is_row_end_reached = offset == size;
    return cells;
}

// The cell at which the cluster that contains the byte at `offset` of the row starts.
static uint32_t row_cells_start_cell(const RowCells *cells, uint64_t offset) {
    if (offset <= cells->start_offset) return cells->start_cell;
    if (offset >= cells->end_offset) return cells->end_cell;
    uint32_t low = 0;
    uint32_t high = cells->cluster_count;
    while (high - low > 1) {
        uint32_t middle = low + (high - low) / 2;
        if (cells->clusters[middle].offset <= offset) {
            low = middle;
        } else {
            high = middle;
        }
    }
    return cells->clusters[low].cell;
}

// The cell behind the cluster that contains the byte in front of `offset` of the row.
static uint32_t row_cells_end_cell(const RowCells *cells, uint64_t offset) {
    if (offset <= cells->start_offset) return cells->start_cell;
    if (offset >= cells->end_offset) return cells->end_cell;
    uint32_t low = 0;
    uint32_t high = cells->cluster_count;
    while (high - low > 1) {
        uint32_t middle = low + (high - low) / 2;
        if (cells->clusters[middle].offset < offset) {
            low = middle;
        } else {
            high = middle;
        }
    }
    return cells->clusters[low].cell + cells->clusters[low].cell_count;
}

// The pixel at which `cell` of a row starts.
static float area_cell_x(const AreaFrame *frame, uint32_t cell) {
    return frame->geometry->viewport.x + (float)((double)cell * (double)frame->cell_width - frame->scroll_x);
}

static void area_add_cells(const AreaFrame *frame, float y, uint32_t start_cell, uint32_t end_cell, ThemeColor color) {
    if (start_cell >= end_cell) return;
    float left = area_cell_x(frame, start_cell);
    draw_list_add_rectangle(frame->ui->draw_list, {left, y, area_cell_x(frame, end_cell) - left, frame->cell_height},
                            area_color(frame, color));
}

static void area_add_current_match_border(const AreaFrame *frame, float y, uint32_t start_cell, uint32_t end_cell) {
    if (start_cell >= end_cell) return;
    float left = area_cell_x(frame, start_cell);
    draw_list_add_border(frame->ui->draw_list, {left, y, area_cell_x(frame, end_cell) - left, frame->cell_height},
                         frame->border, area_color(frame, ThemeColor::SearchMatchCurrentBorder));
}

bool document_range_text(const Document *document, uint64_t start_offset, uint64_t end_offset, Arena *scratch,
                         String *text) {
    uint64_t size = end_offset - start_offset;
    *text = {};
    if (size == 0) return true;
    String contiguous = document_contiguous_bytes(document, start_offset);
    if (contiguous.size >= size) {
        *text = {contiguous.data, size};
        return true;
    }
    uint8_t *bytes = arena_allocate(scratch, size, 1);
    if (bytes == nullptr) return false;
    document_read(document, start_offset, bytes, size);
    *text = {bytes, size};
    return true;
}

// Bytes lexed behind the visible part of a line at first; doubled until the tokens are known to be
// those of the whole line.
constexpr uint64_t LEXED_MARGIN_SIZE = 64;
// A token that ends this far in front of the end of the lexed bytes is a token of the whole line (syntax/syntax.h).
constexpr uint64_t LEXED_LOOKAHEAD_SIZE = 16;

static bool visible_rows_share_line(const VisibleRow *a, const VisibleRow *b) {
    return a->row.position.line == b->row.position.line && a->row.position.is_ghost == b->row.position.is_ghost;
}

// The state in which the ghost line of `visible` starts ("Ghost lines" in app/editor_area.h): the
// one the ghost line above it left, or else what lexing the ghost lines above the viewport gives.
// O(EDITOR_AREA_GHOST_LEXED_LINE_LIMIT lookups + EDITOR_AREA_GHOST_LEXED_SIZE_LIMIT bytes), once per frame.
static SyntaxState area_ghost_line_start_state(const AreaFrame *frame, const VisibleRow *visible, LineTokens *tokens) {
    uint64_t line = visible->row.position.line;
    if (tokens->has_ghost_end_state && tokens->ghost_end_line + 1 == line) return tokens->ghost_end_state;
    if (visible->hunk_index == INVALID_INDEX) return {};
    const DiffHunk *hunk = &frame->layout.hunks[visible->hunk_index];
    if (line > hunk->base_first_line && tokens->has_lexed_ghost_lines_above) return {};

    const Document *base_document = frame->layout.base_document;
    uint64_t start_offsets[EDITOR_AREA_GHOST_LEXED_LINE_LIMIT];
    uint32_t sizes[EDITOR_AREA_GHOST_LEXED_LINE_LIMIT];
    uint32_t line_count = 0;
    uint64_t size = 0;
    while (line - line_count > hunk->base_first_line && line_count < EDITOR_AREA_GHOST_LEXED_LINE_LIMIT) {
        LineRange range = document_line_range(base_document, line - line_count - 1);
        uint64_t line_size = minimum<uint64_t>(range.content_end_offset - range.start_offset, SYNTAX_LINE_SIZE_LIMIT);
        if (size + line_size > EDITOR_AREA_GHOST_LEXED_SIZE_LIMIT) break;
        size += line_size;
        start_offsets[line_count] = range.start_offset;
        sizes[line_count] = (uint32_t)line_size;
        line_count += 1;
    }
    SyntaxState state = {};
    const SyntaxStates *states = frame->area->syntax_states;
    if (line - line_count == hunk->base_first_line && states != nullptr && hunk->document_first_line < states->line_count) {
        state = syntax_states_at_line(states, hunk->document_first_line);
    }
    if (line_count == 0) return state;
    tokens->has_lexed_ghost_lines_above = true;
    Arena *scratch = frame->area->scratch;
    uint64_t scratch_used_size = scratch->used_size;
    for (uint32_t index = line_count; index > 0; index -= 1) {
        String text = {};
        uint64_t start_offset = start_offsets[index - 1];
        if (!document_range_text(base_document, start_offset, start_offset + sizes[index - 1], scratch, &text)) return {};
        uint32_t token_count = 0;
        state = syntax_lex_line(frame->area->language, state, text, nullptr, 0, &token_count);
        arena_rewind(scratch, scratch_used_size);
    }
    return state;
}

// The tokens of the line of row `row_index`, unless they are loaded already. Only as much of the
// line is lexed as the viewport shows of it: O(the bytes of its visible rows) for ordinary lines
// and at most twice SYNTAX_LINE_SIZE_LIMIT. Without tokens, also when scratch is full, the line is
// plain text.
static void area_load_line_tokens(const AreaFrame *frame, uint32_t row_index, LineTokens *tokens) {
    const VisibleRow *visible = &frame->rows[row_index];
    RowPosition position = visible->row.position;
    if (tokens->is_loaded && tokens->line == position.line && tokens->is_ghost == position.is_ghost) return;
    Arena *scratch = frame->area->scratch;
    arena_rewind(scratch, tokens->scratch_used_size);
    tokens->is_loaded = true;
    tokens->line = position.line;
    tokens->is_ghost = position.is_ghost;
    tokens->tokens = nullptr;
    tokens->token_count = 0;

    Language language = frame->area->language;
    if (language == Language::PlainText || (uint32_t)language >= (uint32_t)Language::Count) return;
    uint64_t line_start_offset = visible->line_start_offset;
    uint64_t line_size = minimum<uint64_t>(visible->line_end_offset - line_start_offset, SYNTAX_LINE_SIZE_LIMIT);
    // An empty line has no tokens, but it can end what the line above left open.
    bool is_row_lexed = visible->row.start_offset - line_start_offset < line_size || line_size == 0;
    SyntaxState state = {};
    if (!is_row_lexed) {
        // Nothing of the line is lexed, so its state is not known to the ghost line below it.
    } else if (position.is_ghost) {
        state = area_ghost_line_start_state(frame, visible, tokens);
    } else if (frame->area->syntax_states != nullptr) {
        state = syntax_states_at_line(frame->area->syntax_states, position.line);
    }
    tokens->has_ghost_end_state = false;
    if (!is_row_lexed) return;
    uint32_t last_row_index = row_index;
    while (last_row_index + 1 < frame->row_count && visible_rows_share_line(visible, &frame->rows[last_row_index + 1])) {
        last_row_index += 1;
    }
    uint64_t visible_size = minimum(frame->rows[last_row_index].row.end_offset - line_start_offset, line_size);
    const Document *document = position.is_ghost ? frame->layout.base_document : frame->layout.document;

    uint64_t size = minimum(line_size, visible_size + LEXED_MARGIN_SIZE);
    while (true) {
        arena_rewind(scratch, tokens->scratch_used_size);
        Token *items = arena_allocate_array<Token>(scratch, size);
        String text = {};
        if (items == nullptr ||
            !document_range_text(document, line_start_offset, line_start_offset + size, scratch, &text)) {
            arena_rewind(scratch, tokens->scratch_used_size);
            return;
        }
        uint32_t token_count = 0;
        SyntaxState end_state = syntax_lex_line(language, state, text, items, (uint32_t)size, &token_count);
        bool is_exact = size == line_size;
        if (is_exact && position.is_ghost) {
            // A ghost line with a visible ghost line below it is visible to its end, so it is lexed whole here.
            tokens->has_ghost_end_state = true;
            tokens->ghost_end_line = position.line;
            tokens->ghost_end_state = end_state;
        }
        if (!is_exact) {
            // The lexer makes one pass forward, so everything up to a token of the whole line is exact.
            uint32_t low = 0;
            uint32_t high = token_count;
            while (low < high) {
                uint32_t middle = low + (high - low) / 2;
                if (items[middle].end_offset >= visible_size) {
                    high = middle;
                } else {
                    low = middle + 1;
                }
            }
            is_exact = low < token_count && items[low].end_offset + LEXED_LOOKAHEAD_SIZE <= size;
        }
        if (is_exact) {
            tokens->tokens = items;
            tokens->token_count = token_count;
            return;
        }
        size = minimum(line_size, size * 2);
    }
}

// The index of the first token that ends behind `offset` of the line.
static uint32_t line_tokens_index_at(const LineTokens *tokens, uint64_t offset) {
    uint32_t low = 0;
    uint32_t high = tokens->token_count;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        if (tokens->tokens[middle].end_offset > offset) {
            high = middle;
        } else {
            low = middle + 1;
        }
    }
    return low;
}

// The kind of the byte at `offset` of the line; `token_index` moves on with ascending offsets.
static TokenKind line_tokens_kind_at(const LineTokens *tokens, uint64_t offset, uint32_t *token_index) {
    while (*token_index < tokens->token_count && tokens->tokens[*token_index].end_offset <= offset) *token_index += 1;
    if (*token_index == tokens->token_count || tokens->tokens[*token_index].start_offset > offset) return TokenKind::Text;
    TokenKind kind = tokens->tokens[*token_index].kind;
    return (uint32_t)kind < (uint32_t)TokenKind::Count ? kind : TokenKind::Text;
}

// What the rows of one frame are drawn with.
struct AreaDrawing {
    LineTokens tokens;
    // The search for the pattern goes through the document rows from top to bottom. It stands at
    // `match_offset` once is_match_known: no match starts between the matches drawn and this one,
    // and INVALID_OFFSET means that none starts in front of search_end_offset either.
    uint64_t match_offset;
    bool is_match_known;
    uint64_t search_end_offset;   // the end of the last document row of the viewport
    uint32_t match_count;         // drawn so far
    EditorAreaResult *result;
};

static uint64_t selection_start(const Selection *selection) {
    return minimum(selection->anchor_offset, selection->caret_offset);
}

static uint64_t selection_end(const Selection *selection) {
    return maximum(selection->anchor_offset, selection->caret_offset);
}

// The index of the first selection that ends at or behind `offset`. O(log selections).
static uint64_t view_first_selection_ending_at_or_behind(const View *view, uint64_t offset) {
    uint64_t low = 0;
    uint64_t high = view->selections.count;
    while (low < high) {
        uint64_t middle = low + (high - low) / 2;
        if (selection_end(&view->selections.items[middle]) >= offset) {
            high = middle;
        } else {
            low = middle + 1;
        }
    }
    return low;
}

// The offset in the row of document offset `offset`, which may lie in front of the row.
static uint64_t row_offset_of(const Row *row, uint64_t offset) {
    return offset > row->start_offset ? offset - row->start_offset : 0;
}

// The emphasis of a line that is paired: the ranges diff_intraline found, widened to whole clusters.
static void area_draw_emphasis(const AreaFrame *frame, const VisibleRow *visible, const RowCells *cells, float y) {
    const HunkDetails *details = frame->area->hunk_details;
    if (visible->hunk_index == INVALID_INDEX || details == nullptr || frame->layout.base_document == nullptr) return;
    const HunkDetail *detail = hunk_details_find(details, &frame->layout.hunks[visible->hunk_index]);
    if (detail == nullptr) return;
    bool is_ghost = visible->row.position.is_ghost;
    uint64_t line_in_hunk =
        visible->row.position.line - (is_ghost ? detail->hunk.base_first_line : detail->hunk.document_first_line);
    uint32_t low = 0;
    uint32_t high = detail->compared_pair_count;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        uint32_t pair_line = is_ghost ? detail->pairs[middle].base_line : detail->pairs[middle].document_line;
        if (pair_line >= line_in_hunk) {
            high = middle;
        } else {
            low = middle + 1;
        }
    }
    if (low == detail->compared_pair_count) return;
    if ((is_ghost ? detail->pairs[low].base_line : detail->pairs[low].document_line) != line_in_hunk) return;
    const IntralineDiff *diff = &detail->pair_diffs[low];
    const ByteRange *ranges = is_ghost ? diff->base_ranges : diff->document_ranges;
    uint32_t range_count = is_ghost ? diff->base_range_count : diff->document_range_count;

    // The ranges count from the start of the line, the cells from the start of the row.
    uint64_t row_offset_in_line = visible->row.start_offset - visible->line_start_offset;
    uint64_t visible_start_offset = row_offset_in_line + cells->start_offset;
    uint64_t visible_end_offset = row_offset_in_line + cells->end_offset;
    uint32_t range_index = 0;
    high = range_count;
    while (range_index < high) {
        uint32_t middle = range_index + (high - range_index) / 2;
        if (ranges[middle].end_offset > visible_start_offset) {
            high = middle;
        } else {
            range_index = middle + 1;
        }
    }
    ThemeColor color = is_ghost ? ThemeColor::DiffRemovedEmphasis : ThemeColor::DiffAddedEmphasis;
    for (; range_index < range_count && ranges[range_index].start_offset < visible_end_offset; range_index += 1) {
        uint64_t start_offset = maximum<uint64_t>(ranges[range_index].start_offset, row_offset_in_line) - row_offset_in_line;
        uint64_t end_offset = ranges[range_index].end_offset - row_offset_in_line;
        area_add_cells(frame, y, row_cells_start_cell(cells, start_offset), row_cells_end_cell(cells, end_offset), color);
    }
}

// The matches of the search pattern that reach into the visible cells of a document row; the rows
// come in ascending order. A search starts in front of the visible bytes of the row, or behind
// the match before, and runs to the end of the viewport, so that all rows together cost
// O(the bytes from the first row to the last), plus the pattern once per match.
static void area_draw_matches(const AreaFrame *frame, AreaDrawing *drawing, const VisibleRow *visible, const RowCells *cells,
                              float y) {
    String pattern = frame->area->search_pattern;
    if (pattern.size == 0 || pattern.size > SEARCH_PATTERN_SIZE_LIMIT) return;
    uint64_t visible_start_offset = visible->row.start_offset + cells->start_offset;
    uint64_t visible_end_offset = visible->row.start_offset + cells->end_offset;
    // A match that starts in front of the visible bytes can reach into them.
    uint64_t first_offset = visible_start_offset - minimum(visible_start_offset, pattern.size - 1);
    while (drawing->match_count < EDITOR_AREA_SEARCH_MATCH_LIMIT) {
        bool is_match_passed = drawing->is_match_known && drawing->match_offset < first_offset;
        if (!drawing->is_match_known || is_match_passed) {
            uint64_t search_offset =
                is_match_passed ? maximum(first_offset, drawing->match_offset + pattern.size) : first_offset;
            drawing->match_offset = document_search_forward(frame->layout.document, pattern, frame->area->search_options,
                                                            search_offset, drawing->search_end_offset);
            drawing->is_match_known = true;
        }
        uint64_t match_offset = drawing->match_offset;
        if (match_offset == INVALID_OFFSET || match_offset >= visible_end_offset) return;
        uint64_t start_offset = row_offset_of(&visible->row, match_offset);
        uint64_t end_offset = row_offset_of(&visible->row, match_offset + pattern.size);
        area_add_cells(frame, y, row_cells_start_cell(cells, start_offset), row_cells_end_cell(cells, end_offset),
                       ThemeColor::SearchMatchBackground);
        drawing->match_count += 1;
        // The rows below show the rest of a match that goes on behind this row.
        if (match_offset + pattern.size > visible_end_offset) return;
        first_offset = match_offset + pattern.size;
    }
}

// The selections that reach into the visible cells of a document row; returns the index of the first.
static uint64_t area_draw_selections(const AreaFrame *frame, const VisibleRow *visible, const RowCells *cells, float y) {
    const View *view = frame->area->view;
    const Row *row = &visible->row;
    uint64_t visible_end_offset = row->start_offset + cells->end_offset;
    uint64_t first_selection = view_first_selection_ending_at_or_behind(view, row->start_offset + cells->start_offset);
    ThemeColor color = frame->area->is_focused ? ThemeColor::SelectionBackground : ThemeColor::SelectionBackgroundUnfocused;
    for (uint64_t index = first_selection; index < view->selections.count; index += 1) {
        const Selection *selection = &view->selections.items[index];
        uint64_t start_offset = selection_start(selection);
        uint64_t end_offset = selection_end(selection);
        if (start_offset > visible_end_offset) break;
        if (start_offset == end_offset) continue;
        uint32_t start_cell = row_cells_start_cell(cells, row_offset_of(row, start_offset));
        uint32_t end_cell = row_cells_end_cell(cells, row_offset_of(row, minimum(end_offset, row->end_offset)));
        // The line terminator is selected too: one cell stands for it, also in an empty line.
        if (row->is_line_end && end_offset > row->end_offset && cells->is_row_end_reached) end_cell += 1;
        bool is_match = frame->area->is_main_selection_match && index == view->main_selection_index;
        area_add_cells(frame, y, start_cell, end_cell, is_match ? ThemeColor::SearchMatchCurrentBackground : color);
        if (is_match) area_add_current_match_border(frame, y, start_cell, end_cell);
    }
    return first_selection;
}

// Whether the caret of `selection` is shown in `row`, a row of the document.
static bool row_shows_caret(const Row *row, const Selection *selection) {
    uint64_t caret_offset = selection->caret_offset;
    if (caret_offset < row->start_offset || caret_offset > row->end_offset) return false;
    if (caret_offset == row->end_offset && !row->is_line_end) return selection->is_caret_at_row_end;
    if (caret_offset == row->start_offset && !row->is_line_start) return !selection->is_caret_at_row_end;
    return true;
}

// The cells of the clusters of `text` that start in front of `offset`, counted as draw_list_add_text
// draws them and no further than `cell_limit`. O(cell_limit).
static uint32_t text_cell_count_before(String text, uint64_t offset, uint32_t cell_limit) {
    uint32_t cell = 0;
    uint64_t text_offset = 0;
    while (text_offset < text.size && text_offset < offset && cell < cell_limit) {
        Cluster cluster = cluster_next(text.data + text_offset, text.size - text_offset);
        cell += cluster.kind == ClusterKind::TabCharacter ? 1 : cluster.cell_count;
        text_offset += cluster.size;
    }
    return minimum(cell, cell_limit);
}

// The uncommitted text of an input method over the cells at `caret_cell` of the row at `y`; it is
// moved left when it would reach the last cell of the viewport. Returns the cell of the place the
// input method works at, and its first cell in `start_cell`. O(cells of the viewport).
static uint32_t area_draw_composition(const AreaFrame *frame, float y, uint32_t caret_cell, uint32_t *start_cell) {
    const EditorArea *area = frame->area;
    DrawList *list = frame->ui->draw_list;
    GlyphAtlas *atlas = frame->ui->atlas;
    String text = area->composition;
    // One cell is kept for the caret behind it.
    uint32_t cell_limit = maximum<uint32_t>(frame->viewport_cell_count, 2) - 1;
    uint32_t cell_count = text_cell_count_before(text, UINT64_MAX, cell_limit);
    uint32_t right_cell = frame->first_cell + cell_limit;
    uint32_t first_cell = caret_cell;
    if (first_cell + cell_count > right_cell) first_cell = maximum(right_cell - cell_count, frame->first_cell);
    *start_cell = first_cell;

    area_add_cells(frame, y, first_cell, first_cell + cell_count, ThemeColor::EditorBackground);
    uint32_t drawn_cell_count =
        draw_list_add_text(list, atlas, area_cell_x(frame, first_cell), y, text, FontStyle::Regular,
                           area_color(frame, ThemeColor::Text), area_color(frame, ThemeColor::EscapeText), cell_count);
    float left = area_cell_x(frame, first_cell);
    float thickness = maximum(atlas->stroke_thickness, 1.0f);
    draw_list_add_rectangle(
        list, {left, y + atlas->underline_offset, area_cell_x(frame, first_cell + drawn_cell_count) - left, thickness},
        area_color(frame, ThemeColor::Text));
    uint64_t selection_start_offset = area->composition_selection_offset;
    uint64_t selection_end_offset = selection_start_offset + area->composition_selection_size;
    uint32_t selection_start_cell = first_cell + text_cell_count_before(text, selection_start_offset, drawn_cell_count);
    uint32_t selection_end_cell = first_cell + text_cell_count_before(text, selection_end_offset, drawn_cell_count);
    if (selection_start_cell < selection_end_cell) {
        // The part the input method works on is underlined twice as thick.
        left = area_cell_x(frame, selection_start_cell);
        draw_list_add_rectangle(
            list, {left, y + atlas->underline_offset, area_cell_x(frame, selection_end_cell) - left, 2.0f * thickness},
            area_color(frame, ThemeColor::Text));
    }
    return selection_end_cell;
}

// The carets of a document row, and at the main caret the composition. `first_selection` is what
// area_draw_selections returned for the row.
static void area_draw_carets(const AreaFrame *frame, AreaDrawing *drawing, const VisibleRow *visible, const RowCells *cells,
                             float y, uint64_t first_selection) {
    const EditorArea *area = frame->area;
    const View *view = area->view;
    const Row *row = &visible->row;
    uint64_t visible_end_offset = row->start_offset + cells->end_offset;
    for (uint64_t index = first_selection; index < view->selections.count; index += 1) {
        const Selection *selection = &view->selections.items[index];
        if (selection_start(selection) > visible_end_offset) break;
        if (!row_shows_caret(row, selection)) continue;
        uint64_t caret_offset = selection->caret_offset - row->start_offset;
        if (caret_offset < cells->start_offset || caret_offset > cells->end_offset) continue;
        uint32_t caret_cell = row_cells_start_cell(cells, caret_offset);
        if (index == view->main_selection_index) {
            uint32_t rectangle_cell = caret_cell;
            if (area->composition.size > 0) caret_cell = area_draw_composition(frame, y, caret_cell, &rectangle_cell);
            drawing->result->main_caret_rectangle = rectangle_intersect(
                {area_cell_x(frame, rectangle_cell), y, frame->border, frame->cell_height}, frame->geometry->viewport);
        }
        if (!area->is_focused || !area->is_caret_visible) continue;
        draw_list_add_rectangle(frame->ui->draw_list, {area_cell_x(frame, caret_cell), y, frame->border, frame->cell_height},
                                area_color(frame, ThemeColor::Caret));
    }
}

static void area_draw_text(const AreaFrame *frame, AreaDrawing *drawing, uint32_t row_index, String text,
                           const RowCells *cells, float y) {
    const VisibleRow *visible = &frame->rows[row_index];
    const Theme *theme = frame->ui->theme;
    DrawList *list = frame->ui->draw_list;
    GlyphAtlas *atlas = frame->ui->atlas;
    area_load_line_tokens(frame, row_index, &drawing->tokens);
    uint64_t row_offset_in_line = visible->row.start_offset - visible->line_start_offset;
    uint32_t token_index = line_tokens_index_at(&drawing->tokens, row_offset_in_line + cells->start_offset);
    Color text_color = area_color(frame, ThemeColor::Text);
    Color escape_color = area_color(frame, ThemeColor::EscapeText);
    for (uint32_t index = 0; index < cells->cluster_count; index += 1) {
        const RowCluster *cluster = &cells->clusters[index];
        const uint8_t *bytes = text.data + cluster->offset;
        if (cluster->kind == ClusterKind::TabCharacter || (cluster->size == 1 && bytes[0] == ' ')) continue;
        float x = area_cell_x(frame, cluster->cell);
        if (cluster->kind != ClusterKind::Text) {
            uint8_t digits[6];
            uint32_t digit_count =
                cluster_write_escape_digits(cluster_next(bytes, text.size - cluster->offset), digits, sizeof(digits));
            for (uint32_t digit = 0; digit < digit_count; digit += 1) {
                draw_list_add_cluster(list, atlas, x + (float)digit * frame->cell_width, y, {digits + digit, 1}, 1,
                                      FontStyle::Regular, escape_color);
            }
            continue;
        }
        TokenKind kind = line_tokens_kind_at(&drawing->tokens, row_offset_in_line + cluster->offset, &token_index);
        Color color = kind == TokenKind::Text ? text_color : theme->token_colors[(uint32_t)kind];
        FontStyle style = kind == TokenKind::Text ? FontStyle::Regular : theme->token_styles[(uint32_t)kind];
        draw_list_add_cluster(list, atlas, x, y, {bytes, cluster->size}, cluster->cell_count, style, color);
    }
}

static const uint8_t NO_NEWLINE_WORDS[] = "no newline";
constexpr uint32_t NO_NEWLINE_CELL_COUNT = sizeof(NO_NEWLINE_WORDS) - 1;

// True for the last row of a last line that has no newline and lies in a hunk, as every ghost line does.
static bool area_row_lacks_newline(const AreaFrame *frame, const VisibleRow *visible) {
    const Row *row = &visible->row;
    bool is_ghost = row->position.is_ghost;
    const Document *document = is_ghost ? frame->layout.base_document : frame->layout.document;
    return (is_ghost || visible->hunk_index != INVALID_INDEX) && row->is_line_end &&
           row->position.line == document->newline_count && visible->line_end_offset > visible->line_start_offset;
}

// One row of the viewport: its rectangles from back to front, then its glyphs, then what covers them.
static void area_draw_row(const AreaFrame *frame, AreaDrawing *drawing, uint32_t row_index) {
    const VisibleRow *visible = &frame->rows[row_index];
    const Row *row = &visible->row;
    DrawList *list = frame->ui->draw_list;
    Rectangle viewport = frame->geometry->viewport;
    float y = frame->top_y + (float)row_index * frame->cell_height;
    uint8_t buffer[SEGMENT_SIZE_LIMIT];
    String text = layout_row_text(&frame->layout, row, buffer);
    RowCells cells = area_measure_row(frame, text);
    bool is_ghost = row->position.is_ghost;

    Rectangle row_rectangle = {viewport.x, y, viewport.width, frame->cell_height};
    if (is_ghost) {
        draw_list_add_rectangle(list, row_rectangle, area_color(frame, ThemeColor::DiffRemovedBackground));
    } else if (visible->hunk_index != INVALID_INDEX) {
        draw_list_add_rectangle(list, row_rectangle, area_color(frame, ThemeColor::DiffAddedBackground));
    } else if (row->position.line == frame->main_caret_line && frame->is_main_selection_empty) {
        draw_list_add_rectangle(list, row_rectangle, area_color(frame, ThemeColor::CurrentLineBackground));
    }
    // Under emphasis, matches and selections, which say more; the color of the digits still tells an escape.
    for (uint32_t index = 0; index < cells.cluster_count; index += 1) {
        const RowCluster *cluster = &cells.clusters[index];
        if (cluster->kind == ClusterKind::Text || cluster->kind == ClusterKind::TabCharacter) continue;
        area_add_cells(frame, y, cluster->cell, cluster->cell + cluster->cell_count, ThemeColor::EscapeBackground);
    }
    bool lacks_newline = cells.is_row_end_reached && area_row_lacks_newline(frame, visible);
    uint32_t words_cell = cells.end_cell + 1;
    if (lacks_newline)
        area_add_cells(frame, y, words_cell, words_cell + NO_NEWLINE_CELL_COUNT, ThemeColor::EscapeBackground);
    area_draw_emphasis(frame, visible, &cells, y);
    uint64_t first_selection = 0;
    if (!is_ghost) {
        area_draw_matches(frame, drawing, visible, &cells, y);
        first_selection = area_draw_selections(frame, visible, &cells, y);
    }
    area_draw_text(frame, drawing, row_index, text, &cells, y);
    for (uint32_t index = 0; lacks_newline && index < NO_NEWLINE_CELL_COUNT; index += 1) {
        if (NO_NEWLINE_WORDS[index] == ' ') continue;
        draw_list_add_cluster(list, frame->ui->atlas, area_cell_x(frame, words_cell + index), y,
                              {NO_NEWLINE_WORDS + index, 1}, 1, FontStyle::Regular,
                              area_color(frame, ThemeColor::EscapeText));
    }
    if (!is_ghost) area_draw_carets(frame, drawing, visible, &cells, y, first_selection);
}

static void area_draw_gutter(const AreaFrame *frame) {
    DrawList *list = frame->ui->draw_list;
    GlyphAtlas *atlas = frame->ui->atlas;
    Rectangle gutter = frame->geometry->gutter;
    uint32_t line_number_cell_count = frame->geometry->line_number_cell_count;
    float marker_width = floorf(frame->cell_width / 2.0f);
    Color removed_color = area_color(frame, ThemeColor::DiffRemovedMarker);
    draw_list_push_clip(list, {gutter.x, gutter.y, gutter.width, frame->geometry->viewport.height});
    for (uint32_t row_index = 0; row_index < frame->row_count; row_index += 1) {
        const VisibleRow *visible = &frame->rows[row_index];
        const Row *row = &visible->row;
        float y = frame->top_y + (float)row_index * frame->cell_height;
        if (row->position.is_ghost) {
            draw_list_add_rectangle(list, {gutter.x, y, marker_width, frame->cell_height}, removed_color);
            continue;
        }
        if (visible->hunk_index != INVALID_INDEX) {
            bool is_modified = frame->layout.hunks[visible->hunk_index].base_line_count > 0;
            draw_list_add_rectangle(
                list, {gutter.x, y, marker_width, frame->cell_height},
                area_color(frame, is_modified ? ThemeColor::DiffModifiedMarker : ThemeColor::DiffAddedMarker));
        }
        if (visible->has_removed_above) {
            draw_list_add_rectangle(list, {gutter.x, y - frame->border, frame->cell_width, 2.0f * frame->border},
                                    removed_color);
        }
        if (visible->has_removed_below) {
            draw_list_add_rectangle(
                list, {gutter.x, y + frame->cell_height - frame->border, frame->cell_width, 2.0f * frame->border},
                removed_color);
        }
        if (line_number_cell_count == 0 || !row->is_line_start) continue;

        uint8_t digits[LINE_NUMBER_DIGIT_LIMIT];
        uint32_t digit_count = 0;
        // The last line is UINT64_MAX - 1 at most, since a document has fewer bytes than that.
        for (uint64_t number = row->position.line + 1; digit_count == 0 || number > 0; number /= 10) {
            digit_count += 1;
            digits[LINE_NUMBER_DIGIT_LIMIT - digit_count] = (uint8_t)('0' + number % 10);
        }
        // Digits that the gutter has no cells for are those at the front.
        uint32_t drawn_count = minimum(digit_count, line_number_cell_count);
        Color color = area_color(frame, row->position.line == frame->main_caret_line ? ThemeColor::LineNumberCurrent
                                                                                     : ThemeColor::LineNumber);
        float x = gutter.x + (float)(1 + line_number_cell_count - drawn_count) * frame->cell_width;
        for (uint32_t digit = 0; digit < drawn_count; digit += 1) {
            draw_list_add_cluster(list, atlas, x + (float)digit * frame->cell_width, y,
                                  {digits + LINE_NUMBER_DIGIT_LIMIT - drawn_count + digit, 1}, 1, FontStyle::Regular, color);
        }
    }
    draw_list_pop_clip(list);
}

// The place of the last row the view lets come to the top of the viewport (view_scroll_by): there
// the scrollbar is at its end. O(viewport rows), and 1 without a walk for a document of so many
// lines that the difference is less than half a pixel of the track.
static double area_scroll_fraction_limit(const AreaFrame *frame) {
    const Layout *layout = &frame->layout;
    uint64_t line_count = document_line_count(layout->document);
    uint32_t middle_row = clamp<uint32_t>(frame->viewport_row_count, 1, VIEW_ROW_COUNT_LIMIT) / 2;
    float track_height = frame->geometry->scrollbar.height;
    // The last row is within one line of the place 1, and each row above it within one line more.
    if (!(track_height > 0.0f) || (double)line_count > 2.0 * (double)(middle_row + 1) * (double)track_height) return 1.0;
    RowPosition last_position = {layout->document->newline_count, LINE_SEGMENT_LIMIT - 1, UINT32_MAX, false};
    if (layout_shows_ghost_rows(layout) && layout->hunk_count > 0) {
        const DiffHunk *last_hunk = &layout->hunks[layout->hunk_count - 1];
        if (last_hunk->document_first_line == line_count && last_hunk->base_line_count > 0) {
            last_position.line = last_hunk->base_first_line + last_hunk->base_line_count - 1;
            last_position.is_ghost = true;
        }
    }
    RowIterator iterator;
    row_iterator_set(&iterator, layout, last_position);
    for (uint32_t row = 0; row < middle_row && row_iterator_previous(&iterator); row += 1) {}
    return layout_scroll_fraction_of_row(layout, &iterator.row);
}

// How places stand on the track of the scrollbar ("Scrollbar" in app/editor_area.h).
struct AreaScrollbar {
    double limit;           // the place at which the thumb is at its end
    double track_extent;    // the places the track stands for: the limit and what a viewport shows behind it
    double track_height;
    double thumb_height;    // whole pixels
    bool has_thumb;
};

static AreaScrollbar area_scrollbar(const AreaFrame *frame) {
    AreaScrollbar scrollbar = {};
    float track_height = frame->geometry->scrollbar.height;
    scrollbar.track_height = track_height > 0.0f ? (double)track_height : 0.0;
    scrollbar.limit = clamp(area_scroll_fraction_limit(frame), 0.0, 1.0);
    // At its end the viewport shows the rows from the limit on, one more than half of its rows.
    uint32_t row_count = clamp<uint32_t>(frame->viewport_row_count, 1, VIEW_ROW_COUNT_LIMIT);
    double viewport_extent = (1.0 - scrollbar.limit) * (double)row_count / (double)(row_count / 2 + 1);
    scrollbar.track_extent = scrollbar.limit + viewport_extent;
    double thumb_height = floor(scrollbar.track_height * viewport_extent / scrollbar.track_extent + 0.5);
    scrollbar.thumb_height = maximum(thumb_height, ceil((double)frame->ui->metrics.row_height));
    scrollbar.has_thumb = scrollbar.limit > 0.0 && scrollbar.thumb_height < scrollbar.track_height;
    if (!scrollbar.has_thumb) scrollbar.thumb_height = scrollbar.track_height;
    return scrollbar;
}

// The pixel below the top of the track at which `place` stands, before rounding.
static double area_scrollbar_pixel(const AreaScrollbar *scrollbar, double place) {
    if (scrollbar->has_thumb) return (scrollbar->track_height - scrollbar->thumb_height) * (place / scrollbar->limit);
    return scrollbar->track_height * place / scrollbar->track_extent;
}

// Marks at the places of the hunks, over the right half of the track so that the thumb stays visible.
static void area_draw_scrollbar_marks(const AreaFrame *frame, const AreaScrollbar *scrollbar) {
    const Layout *layout = &frame->layout;
    Rectangle track = frame->geometry->scrollbar;
    if (layout->hunk_count == 0 || !(track.height > 0.0f)) return;
    DrawList *list = frame->ui->draw_list;
    double line_count = (double)document_line_count(layout->document);
    uint32_t step = (layout->hunk_count + EDITOR_AREA_SCROLLBAR_MARK_LIMIT - 1) / EDITOR_AREA_SCROLLBAR_MARK_LIMIT;
    float mark_x = track.x + floorf(track.width / 2.0f);
    float mark_width = track.x + track.width - mark_x;
    float height_minimum = minimum(2.0f * frame->border, track.height);
    float track_bottom = track.y + track.height;
    float previous_top = -1.0f;
    float previous_bottom = -1.0f;
    for (uint32_t hunk_index = 0; hunk_index < layout->hunk_count; hunk_index += step) {
        const DiffHunk *hunk = &layout->hunks[hunk_index];
        double start_fraction = minimum((double)hunk->document_first_line / line_count, 1.0);
        double end_fraction = minimum((double)(hunk->document_first_line + hunk->document_line_count) / line_count, 1.0);
        float top = track.y + (float)floor(area_scrollbar_pixel(scrollbar, start_fraction) + 0.5);
        float bottom = track.y + (float)floor(area_scrollbar_pixel(scrollbar, end_fraction) + 0.5);
        if (top > track_bottom - height_minimum) top = track_bottom - height_minimum;
        bottom = minimum(maximum(bottom, top + height_minimum), track_bottom);
        if (top == previous_top && bottom == previous_bottom) continue;
        previous_top = top;
        previous_bottom = bottom;
        ThemeColor color = hunk->base_line_count == 0       ? ThemeColor::DiffAddedMarker
                           : hunk->document_line_count == 0 ? ThemeColor::DiffRemovedMarker
                                                            : ThemeColor::DiffModifiedMarker;
        draw_list_add_rectangle(list, {mark_x, top, mark_width, bottom - top}, area_color(frame, color));
    }
}

// The place of the top of the viewport: that of the top row, moved on towards the place of the row
// below it by the part of the top row that is scrolled out.
static double area_top_place(const AreaFrame *frame) {
    float top_row_fraction = frame->area->view->scroll.top_row_fraction;
    // Also true for a NaN.
    if (!(top_row_fraction >= 0.0f && top_row_fraction < 1.0f)) top_row_fraction = 0.0f;
    return frame->top_scroll_fraction +
           (double)top_row_fraction * (frame->next_scroll_fraction - frame->top_scroll_fraction);
}

// The largest part of a row that the view is scrolled into a row for the scrollbar.
constexpr double THUMB_ROW_FRACTION_LIMIT = 1.0 - 1.0 / (double)(1 << 20);
// How near the place of the thumb may be to the edge of the pixel the thumb is drawn at, in pixels.
constexpr double THUMB_PIXEL_MARGIN = 1.0 / 1024.0;

// Scrolls the view to where the scrollbar has put the thumb, so that area_top_place gives the place
// of the thumb again: to the last row at or above that place, scrolled out by the part that the
// place lies between it and the row below. O(viewport rows) at the end of the track, else O(1) rows.
static void area_scroll_to_thumb(const AreaFrame *frame, const AreaScrollbar *scrollbar, double scroll_fraction) {
    const Layout *layout = &frame->layout;
    View *view = frame->area->view;
    uint32_t row_count = frame->viewport_row_count;
    double travel = scrollbar->track_height - scrollbar->thumb_height;
    // The thumb is drawn on whole pixels. A place that the rounding of a later frame could take
    // for the neighbouring pixel is moved away from the edge, so that a thumb that is held still
    // stands still.
    double pixel = travel * scroll_fraction;
    double whole_pixel = floor(pixel + 0.5);
    pixel = clamp(pixel, whole_pixel - 0.5 + THUMB_PIXEL_MARGIN, whole_pixel + 0.5 - THUMB_PIXEL_MARGIN);
    pixel = clamp(pixel, 0.0, travel);
    double place = pixel / travel * scrollbar->limit;

    RowIterator iterator;
    row_iterator_set(&iterator, layout, layout_row_at_scroll_fraction(layout, place));
    double row_place = layout_scroll_fraction_of_row(layout, &iterator.row);
    double next_place = row_place;
    if (row_place > place) {
        // The nearest row is the first of its place, so the row above is the last one of a place in front.
        next_place = row_place;
        if (row_iterator_previous(&iterator)) row_place = layout_scroll_fraction_of_row(layout, &iterator.row);
    } else {
        // Ghost rows share the place of the document line below them, whose row is the last of that place.
        if (iterator.row.position.is_ghost) {
            uint32_t hunk_index = layout_hunk_at_base_line(layout, iterator.row.position.line);
            uint64_t line = hunk_index != INVALID_INDEX ? layout->hunks[hunk_index].document_first_line : UINT64_MAX;
            if (line <= layout->document->newline_count) row_iterator_set(&iterator, layout, {line, 0, 0, false});
        }
        if (row_iterator_next(&iterator)) next_place = layout_scroll_fraction_of_row(layout, &iterator.row);
    }
    double row_fraction = next_place > row_place ? (place - row_place) / (next_place - row_place) : 0.0;
    row_fraction = clamp(row_fraction, 0.0, THUMB_ROW_FRACTION_LIMIT);
    if (row_fraction > 0.0) {
        view_scroll_to_fraction(view, layout, next_place, row_count);
        view_scroll_by(view, layout, (float)(row_fraction - 1.0), 0.0f, row_count, frame->viewport_cell_count);
    } else {
        view_scroll_to_fraction(view, layout, place, row_count);
    }
    // Rows at the end can share the place of the limit, more of them than a viewport has where
    // lines were removed there: the end of the track is the end of the scrolling.
    if (pixel >= travel) view_scroll_to_end(view, layout, row_count);
}

// Computes the details of the hunks in view; true when some are outstanding for the next frame.
static bool area_compute_hunk_details(const AreaFrame *frame) {
    const EditorArea *area = frame->area;
    const Layout *layout = &frame->layout;
    if (area->hunk_details == nullptr || area->diff == nullptr || layout->base_document == nullptr) return false;
    if (layout->hunk_count == 0) return false;
    hunk_details_follow(area->hunk_details, area->diff->hunks_generation);
    HunkDetailsFrame work = {};
    work.start_nanoseconds = time_now_nanoseconds();
    work.budget_nanoseconds = area->detail_budget_nanoseconds;
    // A drop on the way takes the details of the hunks above with it: once more for those.
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        bool had_dropped = work.has_dropped;
        uint32_t previous_hunk_index = INVALID_INDEX;
        for (uint32_t row_index = 0; row_index < frame->row_count; row_index += 1) {
            uint32_t hunk_index = frame->rows[row_index].hunk_index;
            if (hunk_index == INVALID_INDEX || hunk_index == previous_hunk_index) continue;
            previous_hunk_index = hunk_index;
            HunkDetailsResult result =
                hunk_details_compute(area->hunk_details, layout, &layout->hunks[hunk_index], area->scratch, &work);
            if (result == HunkDetailsResult::Outstanding) return true;
        }
        if (work.has_dropped == had_dropped) break;
    }
    return false;
}

// The index in frame->rows of the row that the pixel row `y` points at; a pixel above or below the
// rows counts as the first or the last of them. There is at least one row.
static uint32_t area_row_index_at_pixel(const AreaFrame *frame, float y) {
    float row = floorf((y - frame->top_y) / frame->cell_height);
    // Also true for a NaN.
    if (!(row > 0.0f)) return 0;
    return row >= (float)frame->row_count ? frame->row_count - 1 : (uint32_t)row;
}

// The row and the cell of the layout that the pixel (x, y) points at.
static void area_place_at_pixel(const AreaFrame *frame, float x, float y, RowPosition *position, float *cell) {
    *position = frame->rows[area_row_index_at_pixel(frame, y)].row.position;
    *cell = (float)(((double)x - (double)frame->geometry->viewport.x + frame->scroll_x) / (double)frame->cell_width);
}

static bool scroll_position_equals(const ScrollPosition *a, const ScrollPosition *b) {
    return a->top_offset == b->top_offset && a->top_ghost_offset == b->top_ghost_offset &&
           a->is_top_ghost == b->is_top_ghost && a->top_row_fraction == b->top_row_fraction &&
           a->first_cell == b->first_cell;
}

// Rows per second that a drag scrolls for every row height between the pointer and the viewport,
// and cells per second for every cell width.
constexpr double DRAG_SCROLL_SPEED = 15.0;
constexpr double DRAG_SCROLL_FRAME_SECONDS_DEFAULT = 1.0 / 120.0;
// A frame that comes later than this scrolls as if it came then: the first frame of a drag follows
// whenever an event arrived, and a frame that took long must not scroll out of sight what the
// pointer was aimed at.
constexpr uint64_t DRAG_SCROLL_FRAME_NANOSECONDS_LIMIT = 1000000000 / 30;

// How far `position` lies outside [start, start + size): negative in front of it, 0 inside it, and
// 1 at the first pixel behind it.
static float distance_outside(float position, float start, float size) {
    if (position < start) return position - start;
    if (position >= start + size) return position - (start + size) + 1.0f;
    return 0.0f;
}

// The most cells a drag scrolls to the right: as many as bring the end of the row under the pointer,
// with the cell behind it where the caret stands, into the viewport. O(SEGMENT_SIZE_LIMIT).
static float area_drag_cell_delta_limit(const AreaFrame *frame, float pointer_y) {
    uint8_t buffer[SEGMENT_SIZE_LIMIT];
    const Row *row = &frame->rows[area_row_index_at_pixel(frame, pointer_y)].row;
    String text = layout_row_text(&frame->layout, row, buffer);
    uint32_t row_cell_count = layout_cell_at_offset(&frame->layout, text, (uint32_t)text.size);
    float first_cell = frame->area->view->scroll.first_cell;
    // Also true for a NaN.
    if (!(first_cell > 0.0f)) first_cell = 0.0f;
    float first_cell_limit = (float)(row_cell_count + 1) - (float)maximum<uint32_t>(frame->viewport_cell_count, 1);
    return maximum(first_cell_limit - first_cell, 0.0f);
}

// The cells of the widest of the rows of the frame, as far as EDITOR_AREA_WIDEST_ROW_WORK_LIMIT
// lets them be measured; `are_all_rows_measured` tells whether that was all of them.
// O(bytes of the rows) within that limit.
static uint32_t area_widest_row_cell_count(const AreaFrame *frame, bool *are_all_rows_measured) {
    uint8_t buffer[SEGMENT_SIZE_LIMIT];
    uint32_t widest_cell_count = 0;
    uint64_t work = 0;
    *are_all_rows_measured = true;
    for (uint32_t row_index = 0; row_index < frame->row_count; row_index += 1) {
        if (work >= EDITOR_AREA_WIDEST_ROW_WORK_LIMIT) {
            *are_all_rows_measured = false;
            break;
        }
        String text = layout_row_text(&frame->layout, &frame->rows[row_index].row, buffer);
        uint32_t size = (uint32_t)text.size;
        uint32_t offset = 0;
        uint32_t cell = 0;
        while (offset < size) {
            if (is_printable_ascii_cluster(text.data + offset, size - offset)) {
                cell += 1;
                offset += 1;
                work += 1;
                continue;
            }
            Cluster cluster = cluster_next(text.data + offset, size - offset);
            cell += layout_cluster_cell_count(&frame->layout, cluster, cell);
            offset += cluster.size;
            work += 8 * (uint64_t)cluster.size;
        }
        widest_cell_count = maximum(widest_cell_count, cell);
    }
    return widest_cell_count;
}

// The most cells that scroll input scrolls to the right ("Scrolling" at editor_area_update).
// O(bytes of the rows) within EDITOR_AREA_WIDEST_ROW_WORK_LIMIT.
static float area_scroll_cell_delta_limit(const AreaFrame *frame) {
    bool are_all_rows_measured = false;
    uint32_t widest_cell_count = area_widest_row_cell_count(frame, &are_all_rows_measured);
    if (!are_all_rows_measured) return (float)VIEW_FIRST_CELL_LIMIT;
    float first_cell = frame->area->view->scroll.first_cell;
    // Also true for a NaN.
    if (!(first_cell > 0.0f)) first_cell = 0.0f;
    float first_cell_limit = (float)(widest_cell_count + 1) - (float)maximum<uint32_t>(frame->viewport_cell_count, 1);
    return maximum(first_cell_limit - first_cell, 0.0f);
}

// The horizontal scrollbar ("Horizontal scrollbar" in app/editor_area.h): decides whether it is
// shown, draws it and scrolls the view to where its thumb was dragged. True when the view scrolled.
static bool area_update_horizontal_scrollbar(const AreaFrame *frame, uint64_t id) {
    Rectangle track = frame->geometry->horizontal_scrollbar;
    if (!(track.width > 0.0f && track.height > 0.0f) || frame->layout.wrap_cell_count != 0) return false;
    Ui *ui = frame->ui;
    View *view = frame->area->view;
    uint64_t scrollbar_id = ui_id(string_literal("editor area horizontal scrollbar"), id);
    double first_cell = (double)view->scroll.first_cell;
    // Also true for a NaN.
    if (!(first_cell > 0.0)) first_cell = 0.0;
    first_cell = minimum(first_cell, (double)VIEW_FIRST_CELL_LIMIT);
    double viewport_cell_count = (double)maximum<uint32_t>(frame->viewport_cell_count, 1);

    // The extent a drag began with stays until its release has been applied, so that the thumb
    // keeps to the pointer while rows of other widths come into view.
    bool is_dragged = ui_scrollbar_is_dragged(ui, scrollbar_id);
    double extent = ui->pressed_scroll_extent;
    if (!is_dragged || !(extent > viewport_cell_count)) {
        bool are_all_rows_measured = false;
        uint32_t widest_cell_count = area_widest_row_cell_count(frame, &are_all_rows_measured);
        if (!is_dragged && !(first_cell > 0.0) && widest_cell_count <= frame->viewport_cell_count) return false;
        extent = maximum((double)widest_cell_count + 1.0, first_cell + viewport_cell_count);
        if (ui->pressed_item_id == scrollbar_id) ui->pressed_scroll_extent = extent;
    }
    double scroll_limit = maximum(extent - viewport_cell_count, 1.0);
    double scroll_fraction = minimum(first_cell / scroll_limit, 1.0);
    if (!ui_scrollbar_horizontal(ui, scrollbar_id, track, viewport_cell_count / extent, &scroll_fraction)) return false;
    ScrollPosition scroll_before = view->scroll;
    view_scroll_by(view, &frame->layout, 0.0f, (float)(scroll_fraction * scroll_limit - first_cell),
                   frame->viewport_row_count, frame->viewport_cell_count);
    return !scroll_position_equals(&scroll_before, &view->scroll);
}

// Applies the pointer events addressed to the area, in order. They were aimed at the rows of the
// previous frame, which are the rows collected before anything scrolls.
static void area_handle_pointer_events(const AreaFrame *frame, uint64_t id, bool is_pressed) {
    const EditorArea *area = frame->area;
    UiPointerEvent events[UI_POINTER_EVENT_LIMIT];
    uint32_t event_count = ui_item_pointer_events(frame->ui, id, events, UI_POINTER_EVENT_LIMIT);
    // Held at the start of the frame: a release comes before any press, or nothing changed.
    bool is_held = is_pressed;
    for (uint32_t index = 0; index < event_count; index += 1) {
        if (events[index].kind == UiPointerEventKind::Move || events[index].button != PointerButton::Left) continue;
        is_held = events[index].kind == UiPointerEventKind::Release;
        break;
    }
    for (uint32_t index = 0; index < event_count; index += 1) {
        const UiPointerEvent *event = &events[index];
        bool is_move = event->kind == UiPointerEventKind::Move;
        if (!is_move && event->button != PointerButton::Left) continue;
        RowPosition position = {};
        float cell = 0.0f;
        area_place_at_pixel(frame, event->x, event->y, &position, &cell);
        if (event->kind == UiPointerEventKind::Press) {
            bool is_in_gutter = event->x < frame->geometry->viewport.x;
            view_press_pointer(area->view, area->document, &frame->layout, position, is_in_gutter ? 0.0f : cell,
                               is_in_gutter ? 3 : event->press_count, (event->modifiers & MODIFIER_SHIFT) != 0,
                               (event->modifiers & MODIFIER_OPTION) != 0);
            is_held = true;
            continue;
        }
        // Of the moves between two presses only the last one decides where the selection ends.
        bool is_followed_by_move = index + 1 < event_count && events[index + 1].kind == UiPointerEventKind::Move;
        if (is_held && !(is_move && is_followed_by_move)) {
            view_move_pointer(area->view, area->document, &frame->layout, position, cell);
        }
        if (!is_move) is_held = false;
    }
}

EditorAreaResult editor_area_update(Ui *ui, uint64_t id, EditorArea *area, const EditorAreaGeometry *geometry) {
    EditorAreaResult result = {};
    DrawList *list = ui->draw_list;
    if (list == nullptr || !(ui->metrics.cell_width > 0.0f && ui->metrics.cell_height > 0.0f)) return result;
    View *view = area->view;
    Arena *scratch = area->scratch;
    uint64_t scratch_used_size = scratch->used_size;
    Rectangle viewport = geometry->viewport;

    AreaFrame frame = {};
    frame.ui = ui;
    frame.area = area;
    frame.geometry = geometry;
    frame.layout = editor_area_layout(area, geometry);
    frame.cell_width = ui->metrics.cell_width;
    frame.cell_height = ui->metrics.cell_height;
    frame.border = ui->metrics.border;
    frame.viewport_row_count = geometry->viewport_row_count;
    frame.viewport_cell_count = geometry->viewport_cell_count;
    frame.row_capacity =
        minimum(whole_unit_count(viewport.height, frame.cell_height, EDITOR_AREA_ROW_LIMIT) + 2, EDITOR_AREA_ROW_LIMIT);
    frame.visible_cell_count =
        minimum(whole_unit_count(viewport.width, frame.cell_width, EDITOR_AREA_CELL_LIMIT) + 2, EDITOR_AREA_CELL_LIMIT);
    frame.cluster_capacity = frame.visible_cell_count;
    frame.rows = arena_allocate_array<VisibleRow>(scratch, frame.row_capacity);
    frame.clusters = arena_allocate_array<RowCluster>(scratch, frame.cluster_capacity);

    draw_list_push_clip(list, geometry->rectangle);
    draw_list_add_rectangle(list, geometry->rectangle, area_color(&frame, ThemeColor::EditorBackground));
    UiItemState state = ui_item(ui, id, geometry->rectangle, true);
    result.was_pressed = state.was_pressed;
    if (frame.rows == nullptr || frame.clusters == nullptr) {
        draw_list_pop_clip(list);
        arena_rewind(scratch, scratch_used_size);
        return result;
    }

    area_collect_rows(&frame);
    ScrollPosition scroll_before = view->scroll;
    if (frame.row_count > 0) area_handle_pointer_events(&frame, id, state.is_pressed);
    float scroll_delta_x = 0.0f;
    float scroll_delta_y = 0.0f;
    if (ui_item_scroll(ui, id, &scroll_delta_x, &scroll_delta_y)) {
        float cell_delta = -scroll_delta_x / frame.cell_width;
        if (cell_delta > 0.0f && frame.layout.wrap_cell_count == 0) {
            cell_delta = minimum(cell_delta, area_scroll_cell_delta_limit(&frame));
        }
        view_scroll_by(view, &frame.layout, -scroll_delta_y / frame.cell_height, cell_delta, frame.viewport_row_count,
                       frame.viewport_cell_count);
    }
    bool is_dragging = state.is_pressed && view->pointer_press_count != 0 && frame.row_count > 0;
    if (is_dragging) {
        double seconds = DRAG_SCROLL_FRAME_SECONDS_DEFAULT;
        if (area->nanoseconds_since_previous_frame != 0) {
            seconds = (double)minimum(area->nanoseconds_since_previous_frame, DRAG_SCROLL_FRAME_NANOSECONDS_LIMIT) / 1e9;
        }
        float distance_factor = (float)(DRAG_SCROLL_SPEED * seconds);
        float row_limit = (float)maximum<uint32_t>(frame.viewport_row_count, 1);
        float row_distance = distance_outside(ui->pointer_y, viewport.y, viewport.height) / frame.cell_height;
        float row_delta = clamp(row_distance * distance_factor, -row_limit, row_limit);
        float cell_delta = 0.0f;
        // A press that selects lines does so wherever the pointer stands in them.
        if (frame.layout.wrap_cell_count == 0 && view->pointer_press_count < 3) {
            float cell_limit = (float)maximum<uint32_t>(frame.viewport_cell_count, 1);
            float cell_distance = distance_outside(ui->pointer_x, viewport.x, viewport.width) / frame.cell_width;
            cell_delta = clamp(cell_distance * distance_factor, -cell_limit, cell_limit);
            if (cell_delta > 0.0f) cell_delta = minimum(cell_delta, area_drag_cell_delta_limit(&frame, ui->pointer_y));
        }
        if (row_delta != 0.0f || cell_delta != 0.0f) {
            ScrollPosition scroll_before_drag = view->scroll;
            view_scroll_by(view, &frame.layout, row_delta, cell_delta, frame.viewport_row_count, frame.viewport_cell_count);
            if (!scroll_position_equals(&scroll_before_drag, &view->scroll)) result.needs_another_frame = true;
        }
    }
    if (!scroll_position_equals(&scroll_before, &view->scroll)) {
        area_collect_rows(&frame);
        if (is_dragging && frame.row_count > 0) {
            RowPosition position = {};
            float cell = 0.0f;
            area_place_at_pixel(&frame, ui->pointer_x, ui->pointer_y, &position, &cell);
            view_move_pointer(view, area->document, &frame.layout, position, cell);
        }
    }

    AreaScrollbar scrollbar = area_scrollbar(&frame);
    double scroll_fraction = scrollbar.has_thumb ? minimum(area_top_place(&frame) / scrollbar.limit, 1.0) : 0.0;
    double visible_fraction = scrollbar.has_thumb ? scrollbar.thumb_height / scrollbar.track_height : 1.0;
    uint64_t scrollbar_id = ui_id(string_literal("editor area scrollbar"), id);
    if (ui_scrollbar(ui, scrollbar_id, geometry->scrollbar, visible_fraction, &scroll_fraction)) {
        area_scroll_to_thumb(&frame, &scrollbar, scroll_fraction);
        area_collect_rows(&frame);
    }
    area_draw_scrollbar_marks(&frame, &scrollbar);
    if (area_update_horizontal_scrollbar(&frame, id)) area_collect_rows(&frame);
    result.did_scroll = !scroll_position_equals(&scroll_before, &view->scroll);
    if (state.is_pressed || (state.is_hovered && rectangle_contains(viewport, ui->pointer_x, ui->pointer_y))) {
        ui->pointer_shape = PointerShape::TextBeam;
    }

    frame.main_caret_line = INVALID_LINE;
    if (view->main_selection_index < view->selections.count) {
        const Selection *main_selection = &view->selections.items[view->main_selection_index];
        frame.main_caret_line =
            document_line_at_offset(area->document, minimum(main_selection->caret_offset, area->document->size));
        frame.is_main_selection_empty = main_selection->anchor_offset == main_selection->caret_offset;
    }
    if (area_compute_hunk_details(&frame)) result.needs_another_frame = true;

    area_draw_gutter(&frame);
    AreaDrawing drawing = {};
    drawing.result = &result;
    for (uint32_t row_index = 0; row_index < frame.row_count; row_index += 1) {
        const Row *row = &frame.rows[row_index].row;
        if (!row->position.is_ghost) drawing.search_end_offset = row->end_offset;
    }
    drawing.tokens.scratch_used_size = scratch->used_size;
    draw_list_push_clip(list, viewport);
    // What a row draws at most: per cell a glyph and one rectangle each of an escape, a selection
    // and a caret, twice that for the cells under a composition, and a few rectangles of its own;
    // emphasis ranges and matches can be many inside one cluster, so they count by their limits.
    uint64_t row_instance_limit =
        8 * (uint64_t)frame.visible_cell_count + 64 + HUNK_DETAIL_RANGE_LIMIT + EDITOR_AREA_SEARCH_MATCH_LIMIT;
    for (uint32_t row_index = 0; row_index < frame.row_count; row_index += 1) {
        if (list->instances.capacity - list->instances.count < row_instance_limit + EDITOR_AREA_INSTANCE_RESERVE) break;
        area_draw_row(&frame, &drawing, row_index);
    }
    draw_list_pop_clip(list);
    draw_list_pop_clip(list);
    arena_rewind(scratch, scratch_used_size);
    return result;
}
