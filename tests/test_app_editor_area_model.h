#pragma once

#include "test_app_editor_area_fixture.h"

// A model of what a frame of the editor area must show, written from app/editor_area.h,
// view/layout.h and view/view.h: the rows of the viewport from the top row of the view, and for
// every visible cell of every row the rectangles that lie over it from back to front, the glyph in
// it with the color and style of its token, the carets, and in the gutter the hunk marker and the
// line number. Only the Layout functions are taken from the code under test; everything else is
// computed here from the document bytes: hunk membership by a walk over all hunks, tokens by lexing
// every line of the document in sequence, emphasis by pairing and comparing the lines of a hunk,
// search matches by comparing the pattern at every offset.

constexpr uint32_t MODEL_STACK_CAPACITY = 12;
constexpr uint32_t MODEL_CLUSTER_CAPACITY = SEGMENT_SIZE_LIMIT;
constexpr uint32_t MODEL_GLYPH_CAPACITY = 4096;
constexpr uint64_t MODEL_LINE_LIMIT = 1 << 16;

// The rectangles over one pixel, from back to front.
struct ModelStack {
    Color colors[MODEL_STACK_CAPACITY];
    uint32_t count;
};

struct ModelCluster {
    uint32_t offset;   // in the row
    uint32_t size;
    uint32_t cell;
    uint32_t cell_count;
    ClusterKind kind;
};

struct ModelGlyph {
    float x;
    float y;
    float atlas_x;
    float atlas_y;
    Color color;
    bool is_required;   // its cells lie wholly inside the viewport
    bool is_matched;
};

// What the model knows about one hunk: its pairs and what diff_intraline says about each.
struct ModelHunk {
    uint32_t hunk_index;
    uint32_t pair_count;
    DiffLinePair *pairs;
    IntralineDiff *pair_diffs;
};

struct Model {
    Fixture *fixture;
    Arena arena;           // rewound for every frame
    Layout layout;
    // The start state of every document line, from lexing the lines in sequence.
    SyntaxState *line_states;
    uint64_t line_state_count;
    uint64_t line_states_change_sequence;
    // The kind of every byte of the line that was lexed last.
    uint8_t *token_kinds;
    uint64_t token_line;
    bool is_token_line_ghost;
    bool has_token_line;
    uint64_t token_line_size;
    ModelCluster *clusters;
    ModelGlyph *glyphs;
    ModelHunk hunk;
    bool has_hunk;
    // The non-overlapping matches of the search pattern, counted from the start of the document.
    uint64_t *match_offsets;
    uint64_t match_count;

    uint64_t checked_row_count;
    uint64_t checked_cell_count;
    uint64_t checked_glyph_count;
    uint64_t checked_caret_count;
    uint64_t emphasized_cell_count;
    uint64_t matched_cell_count;
    uint64_t selected_cell_count;
    uint64_t ghost_row_count;
    uint64_t colored_ghost_glyph_count;
    uint64_t no_newline_row_count;
};

static inline void model_create(Model *model) {
    *model = {};
    model->arena = arena_create(256ull << 20);
}

// The fixture whose frames are checked from now on.
static inline void model_set_fixture(Model *model, Fixture *fixture) {
    model->fixture = fixture;
    model->line_states = nullptr;
}

static inline void model_destroy(Model *model) {
    arena_destroy(&model->arena);
    *model = {};
}

// Theme colors that differ from each other in every pair, so that a rectangle tells its purpose.
static inline void fixture_set_distinct_colors(Fixture *fixture) {
    for (uint32_t index = 0; index < (uint32_t)ThemeColor::Count; index += 1) {
        fixture->theme.colors[index] = {(uint8_t)(10 + index * 6), (uint8_t)(250 - index * 5), (uint8_t)(index * 3), 255};
    }
    for (uint32_t index = 0; index < (uint32_t)TokenKind::Count; index += 1) {
        fixture->theme.token_colors[index] = {(uint8_t)(200 - index * 7), (uint8_t)(index * 11), (uint8_t)(90 + index * 9),
                                              255};
    }
}

static inline String model_document_text(Arena *arena, const Document *document, uint64_t start_offset,
                                         uint64_t end_offset) {
    uint64_t size = end_offset - start_offset;
    uint8_t *bytes = arena_allocate(arena, maximum<uint64_t>(size, 1), 1);
    ASSERT(bytes != nullptr);
    document_read(document, start_offset, bytes, size);
    return {bytes, size};
}

// The content of a line, at most `size_limit` bytes of it.
static inline String model_line_text(Arena *arena, const Document *document, uint64_t line, uint64_t size_limit) {
    LineRange range = document_line_range(document, line);
    uint64_t size = minimum(range.content_end_offset - range.start_offset, size_limit);
    return model_document_text(arena, document, range.start_offset, range.start_offset + size);
}

// The layout as editor_area.h describes it: wrapped one cell short of the viewport, hunks and base
// document while the diff has followed the document and has hunks.
static inline Layout model_layout(const Fixture *fixture) {
    Layout layout = {};
    layout.document = &fixture->document;
    layout.tab_width = fixture->settings.tab_width;
    if (fixture->settings.should_wrap_lines) {
        layout.wrap_cell_count = fixture->geometry.viewport_cell_count > 2 ? fixture->geometry.viewport_cell_count - 1 : 1;
    }
    const DocumentDiff *diff = fixture->area.diff;
    if (diff != nullptr && diff->has_hunks && diff->hunks.count > 0 &&
        diff->followed_change_sequence == fixture->document.change_sequence) {
        layout.hunks = diff->hunks.items;
        layout.hunk_count = (uint32_t)diff->hunks.count;
        layout.base_document = fixture->area.diff_base != nullptr ? &fixture->area.diff_base->document : nullptr;
        layout.should_show_ghost_rows = fixture->settings.should_show_ghost_rows;
    }
    return layout;
}

// The hunk that document line `line` lies in, or that base line `line` lies in when `is_ghost`.
static inline uint32_t model_hunk_of_line(const Layout *layout, uint64_t line, bool is_ghost) {
    for (uint32_t index = 0; index < layout->hunk_count; index += 1) {
        const DiffHunk *hunk = &layout->hunks[index];
        uint64_t first_line = is_ghost ? hunk->base_first_line : hunk->document_first_line;
        uint64_t line_count = is_ghost ? hunk->base_line_count : hunk->document_line_count;
        if (line >= first_line && line - first_line < line_count) return index;
    }
    return INVALID_INDEX;
}

// Lexes every line of the document in sequence when the document has changed since the last call.
static inline void model_update_line_states(Model *model) {
    const Document *document = &model->fixture->document;
    uint64_t line_count = document_line_count(document);
    if (model->line_states != nullptr && model->line_states_change_sequence == document->change_sequence &&
        model->line_state_count == line_count + 1) {
        return;
    }
    ASSERT(line_count <= MODEL_LINE_LIMIT);
    // The states outlive the frames: they are kept in memory of their own.
    static SyntaxState states[MODEL_LINE_LIMIT + 2];
    model->line_states = states;
    model->line_state_count = line_count + 1;
    model->line_states_change_sequence = document->change_sequence;
    Arena arena = arena_create(SYNTAX_LINE_SIZE_LIMIT + 4096);
    SyntaxState state = {};
    for (uint64_t line = 0; line < line_count; line += 1) {
        states[line] = state;
        arena_rewind(&arena, 0);
        String text = model_line_text(&arena, document, line, SYNTAX_LINE_SIZE_LIMIT);
        uint32_t token_count = 0;
        state = syntax_lex_line(model->fixture->area.language, state, text, nullptr, 0, &token_count);
    }
    states[line_count] = state;
    arena_destroy(&arena);
}

static inline SyntaxState model_lex_line(Model *model, const Document *document, uint64_t line, SyntaxState state) {
    uint64_t used_size = model->arena.used_size;
    String text = model_line_text(&model->arena, document, line, SYNTAX_LINE_SIZE_LIMIT);
    uint32_t token_count = 0;
    state = syntax_lex_line(model->fixture->area.language, state, text, nullptr, 0, &token_count);
    arena_rewind(&model->arena, used_size);
    return state;
}

// The start state of ghost line `line`, the first line of `hunk` that the viewport shows: the state
// the document line at the hunk has, carried through the ghost lines above `line`; when those are
// more than EDITOR_AREA_GHOST_LEXED_LINE_LIMIT lines or EDITOR_AREA_GHOST_LEXED_SIZE_LIMIT bytes,
// the all-zero state at that distance.
static inline SyntaxState model_first_ghost_line_state(Model *model, const DiffHunk *hunk, uint64_t line) {
    const Document *base_document = model->layout.base_document;
    uint64_t first_line = line;
    uint64_t size = 0;
    while (first_line > hunk->base_first_line && line - first_line < EDITOR_AREA_GHOST_LEXED_LINE_LIMIT) {
        LineRange range = document_line_range(base_document, first_line - 1);
        uint64_t line_size = minimum<uint64_t>(range.content_end_offset - range.start_offset, SYNTAX_LINE_SIZE_LIMIT);
        if (size + line_size > EDITOR_AREA_GHOST_LEXED_SIZE_LIMIT) break;
        size += line_size;
        first_line -= 1;
    }
    SyntaxState state = {};
    bool has_states = model->fixture->area.syntax_states != nullptr;
    if (first_line == hunk->base_first_line && has_states && hunk->document_first_line + 1 < model->line_state_count) {
        state = model->line_states[hunk->document_first_line];
    }
    for (; first_line < line; first_line += 1) state = model_lex_line(model, base_document, first_line, state);
    return state;
}

// Lexes the whole line from `state` and remembers the kind of each of its bytes; returns the state
// behind the line.
static inline SyntaxState model_load_tokens(Model *model, const Document *document, uint64_t line, bool is_ghost,
                                            SyntaxState state) {
    if (model->token_kinds == nullptr) {
        static uint8_t kinds[SYNTAX_LINE_SIZE_LIMIT];
        model->token_kinds = kinds;
    }
    uint64_t used_size = model->arena.used_size;
    String text = model_line_text(&model->arena, document, line, SYNTAX_LINE_SIZE_LIMIT);
    Token *tokens = arena_allocate_array<Token>(&model->arena, text.size + 1);
    uint32_t token_count = 0;
    state = syntax_lex_line(model->fixture->area.language, state, text, tokens, (uint32_t)text.size + 1, &token_count);
    memset(model->token_kinds, (int32_t)TokenKind::Text, SYNTAX_LINE_SIZE_LIMIT);
    for (uint32_t index = 0; index < token_count; index += 1) {
        for (uint32_t offset = tokens[index].start_offset; offset < tokens[index].end_offset; offset += 1) {
            model->token_kinds[offset] = (uint8_t)tokens[index].kind;
        }
    }
    model->token_line = line;
    model->is_token_line_ghost = is_ghost;
    model->has_token_line = true;
    model->token_line_size = text.size;
    arena_rewind(&model->arena, used_size);
    return state;
}

// Pairs the lines of hunk `hunk_index` and compares each pair, as editor_area.h says the area does:
// nothing with more than DIFF_PAIRING_LINE_LIMIT lines on a side, no ranges for a pair with a line
// above DIFF_INTRALINE_SIZE_LIMIT or with more than HUNK_DETAIL_RANGE_LIMIT ranges on a side. The
// two lines of a hunk of one line and one line are a pair in any case, without ranges when
// the ranges would cover both lines whole.
static inline void model_load_hunk(Model *model, uint32_t hunk_index) {
    if (model->has_hunk && model->hunk.hunk_index == hunk_index) return;
    const Layout *layout = &model->layout;
    const DiffHunk *hunk = &layout->hunks[hunk_index];
    model->has_hunk = true;
    model->hunk = {};
    model->hunk.hunk_index = hunk_index;
    if (layout->base_document == nullptr || model->fixture->area.hunk_details == nullptr) return;
    if (hunk->base_line_count == 0 || hunk->document_line_count == 0) return;
    if (hunk->base_line_count > DIFF_PAIRING_LINE_LIMIT || hunk->document_line_count > DIFF_PAIRING_LINE_LIMIT) return;
    Arena *arena = &model->arena;
    uint32_t base_line_count = (uint32_t)hunk->base_line_count;
    uint32_t document_line_count = (uint32_t)hunk->document_line_count;
    String *base_lines = arena_allocate_array<String>(arena, base_line_count);
    String *document_lines = arena_allocate_array<String>(arena, document_line_count);
    for (uint32_t line = 0; line < base_line_count; line += 1) {
        base_lines[line] =
            model_line_text(arena, layout->base_document, hunk->base_first_line + line, DIFF_PAIRING_LINE_SIZE_LIMIT);
    }
    for (uint32_t line = 0; line < document_line_count; line += 1) {
        document_lines[line] =
            model_line_text(arena, layout->document, hunk->document_first_line + line, DIFF_PAIRING_LINE_SIZE_LIMIT);
    }
    uint32_t pair_capacity = minimum(base_line_count, document_line_count);
    model->hunk.pairs = arena_allocate_array<DiffLinePair>(arena, pair_capacity);
    model->hunk.pair_count = diff_pair_lines(base_lines, base_line_count, document_lines, document_line_count, arena,
                                             model->hunk.pairs, pair_capacity);
    bool is_one_line_hunk = base_line_count == 1 && document_line_count == 1;
    if (is_one_line_hunk) {
        model->hunk.pairs[0] = {0, 0};
        model->hunk.pair_count = 1;
    }
    model->hunk.pair_diffs = arena_allocate_array<IntralineDiff>(arena, maximum<uint32_t>(model->hunk.pair_count, 1));
    for (uint32_t index = 0; index < model->hunk.pair_count; index += 1) {
        DiffLinePair pair = model->hunk.pairs[index];
        String base_line = model_line_text(arena, layout->base_document, hunk->base_first_line + pair.base_line, UINT64_MAX);
        String document_line =
            model_line_text(arena, layout->document, hunk->document_first_line + pair.document_line, UINT64_MAX);
        if (base_line.size > DIFF_INTRALINE_SIZE_LIMIT || document_line.size > DIFF_INTRALINE_SIZE_LIMIT) continue;
        IntralineDiff diff = {};
        CHECK(diff_intraline(base_line, document_line, arena, &diff));
        if (diff.base_range_count > HUNK_DETAIL_RANGE_LIMIT || diff.document_range_count > HUNK_DETAIL_RANGE_LIMIT) continue;
        uint64_t base_marked_size = 0;
        uint64_t document_marked_size = 0;
        for (uint32_t range = 0; range < diff.base_range_count; range += 1) {
            base_marked_size += diff.base_ranges[range].end_offset - diff.base_ranges[range].start_offset;
        }
        for (uint32_t range = 0; range < diff.document_range_count; range += 1) {
            document_marked_size += diff.document_ranges[range].end_offset - diff.document_ranges[range].start_offset;
        }
        if (is_one_line_hunk && base_marked_size == base_line.size && document_marked_size == document_line.size) continue;
        model->hunk.pair_diffs[index] = diff;
    }
}

// Whether bytes [start_offset, end_offset) of line `line_in_hunk` of the loaded hunk overlap a
// range that diff_intraline reported for the line.
static inline bool model_is_emphasized(const Model *model, uint64_t line_in_hunk, bool is_ghost, uint64_t start_offset,
                                       uint64_t end_offset) {
    for (uint32_t index = 0; index < model->hunk.pair_count; index += 1) {
        DiffLinePair pair = model->hunk.pairs[index];
        if ((is_ghost ? pair.base_line : pair.document_line) != line_in_hunk) continue;
        const IntralineDiff *diff = &model->hunk.pair_diffs[index];
        const ByteRange *ranges = is_ghost ? diff->base_ranges : diff->document_ranges;
        uint32_t range_count = is_ghost ? diff->base_range_count : diff->document_range_count;
        for (uint32_t range = 0; range < range_count; range += 1) {
            if (ranges[range].start_offset < end_offset && ranges[range].end_offset > start_offset) return true;
        }
    }
    return false;
}

static inline uint8_t model_fold(uint8_t byte, bool is_case_sensitive) {
    return !is_case_sensitive && byte >= 'A' && byte <= 'Z' ? (uint8_t)(byte + 32) : byte;
}

// The matches of the area's pattern in the whole document, each starting at or behind the end of
// the one before it. For patterns of ASCII bytes without the whole-word option.
static inline void model_find_matches(Model *model) {
    const Fixture *fixture = model->fixture;
    String pattern = fixture->area.search_pattern;
    model->match_count = 0;
    model->match_offsets = nullptr;
    if (pattern.size == 0 || pattern.size > SEARCH_PATTERN_SIZE_LIMIT || pattern.size > fixture->document.size) return;
    ASSERT(!fixture->area.search_options.is_whole_word);
    bool is_case_sensitive = fixture->area.search_options.is_case_sensitive;
    String text = model_document_text(&model->arena, &fixture->document, 0, fixture->document.size);
    model->match_offsets = arena_allocate_array<uint64_t>(&model->arena, text.size / pattern.size + 1);
    uint64_t offset = 0;
    while (offset + pattern.size <= text.size) {
        uint64_t index = 0;
        while (index < pattern.size && model_fold(text.data[offset + index], is_case_sensitive) ==
                                           model_fold(pattern.data[index], is_case_sensitive)) {
            index += 1;
        }
        if (index < pattern.size) {
            offset += 1;
            continue;
        }
        model->match_offsets[model->match_count] = offset;
        model->match_count += 1;
        offset += pattern.size;
    }
}

static inline bool model_is_matched(const Model *model, uint64_t start_offset, uint64_t end_offset) {
    uint64_t pattern_size = model->fixture->area.search_pattern.size;
    uint64_t low = 0;
    uint64_t high = model->match_count;
    while (low < high) {
        uint64_t middle = low + (high - low) / 2;
        if (model->match_offsets[middle] + pattern_size > start_offset) {
            high = middle;
        } else {
            low = middle + 1;
        }
    }
    return low < model->match_count && model->match_offsets[low] < end_offset;
}

static inline bool model_is_selected(const View *view, uint64_t start_offset, uint64_t end_offset) {
    for (uint64_t index = 0; index < view->selections.count; index += 1) {
        const Selection *selection = &view->selections.items[index];
        uint64_t selection_start = minimum(selection->anchor_offset, selection->caret_offset);
        uint64_t selection_end = maximum(selection->anchor_offset, selection->caret_offset);
        if (selection_start < end_offset && selection_end > start_offset) return true;
    }
    return false;
}

static uint32_t model_report_count = 0;

// Says where the frame differs from the model, for the first differences of a run.
static inline bool model_should_report() {
    model_report_count += 1;
    return model_report_count <= 12;
}

// The instances of the frame that were drawn under `clip`, by kind.
struct ModelInstances {
    const DrawInstance **rectangles;
    uint32_t rectangle_count;
    const DrawInstance **glyphs;
    uint32_t glyph_count;
    bool *is_glyph_matched;
    bool *is_rectangle_matched;
};

static inline bool model_rectangle_equals(Rectangle a, Rectangle b) {
    return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height;
}

static inline ModelInstances model_collect_instances(Model *model, Rectangle clip) {
    const DrawList *list = &model->fixture->list;
    ModelInstances instances = {};
    instances.rectangles = arena_allocate_array<const DrawInstance *>(&model->arena, list->instances.count + 1);
    instances.glyphs = arena_allocate_array<const DrawInstance *>(&model->arena, list->instances.count + 1);
    instances.is_glyph_matched = arena_allocate_array<bool>(&model->arena, list->instances.count + 1);
    instances.is_rectangle_matched = arena_allocate_array<bool>(&model->arena, list->instances.count + 1);
    for (uint64_t batch_index = 0; batch_index < list->batches.count; batch_index += 1) {
        const DrawBatch *batch = &list->batches.items[batch_index];
        if (!model_rectangle_equals(batch->clip, clip)) continue;
        for (uint32_t offset = 0; offset < batch->instance_count; offset += 1) {
            const DrawInstance *instance = &list->instances.items[batch->first_instance + offset];
            if (instance->kind == DrawKind::Rectangle) {
                instances.rectangles[instances.rectangle_count] = instance;
                instances.rectangle_count += 1;
            } else {
                instances.glyphs[instances.glyph_count] = instance;
                instances.glyph_count += 1;
            }
        }
    }
    return instances;
}

static inline void model_stack_push(ModelStack *stack, Color color) {
    if (stack->count < MODEL_STACK_CAPACITY) stack->colors[stack->count] = color;
    stack->count += 1;
}

static inline bool model_stack_equals(const ModelStack *a, const ModelStack *b) {
    if (a->count != b->count || a->count > MODEL_STACK_CAPACITY) return false;
    for (uint32_t index = 0; index < a->count; index += 1) {
        if (!color_equals(a->colors[index], b->colors[index])) return false;
    }
    return true;
}

static inline const char *model_color_name(const Fixture *fixture, Color color) {
    static char names[8][64];
    static uint32_t next_name = 0;
    for (uint32_t index = 0; index < (uint32_t)ThemeColor::Count; index += 1) {
        if (!color_equals(fixture->theme.colors[index], color)) continue;
        String key = theme_color_key((ThemeColor)index);
        char *name = names[next_name % 8];
        next_name += 1;
        snprintf(name, 64, "%.*s", (int)key.size, key.data);
        return name;
    }
    return "?";
}

static inline void model_print_stack(const Fixture *fixture, const char *label, const ModelStack *stack) {
    printf("    %s:", label);
    for (uint32_t index = 0; index < stack->count && index < MODEL_STACK_CAPACITY; index += 1) {
        printf(" %s", model_color_name(fixture, stack->colors[index]));
    }
    printf("\n");
}

// Adds the glyph the model expects for `text` at pixel (x, y) unless the cluster has no ink.
static inline void model_expect_glyph(Model *model, uint32_t *glyph_count, float x, float y, String text,
                                      uint32_t cell_count, FontStyle style, Color color, bool is_required) {
    uint32_t smoothing_level = text_color_smoothing_level(color.red, color.green, color.blue);
    AtlasGlyph glyph = glyph_atlas_get_at_level(&model->fixture->atlas, text, cell_count, style, smoothing_level);
    if (glyph.width == 0) return;
    ASSERT(*glyph_count < MODEL_GLYPH_CAPACITY);
    ModelGlyph *expected = &model->glyphs[*glyph_count];
    *glyph_count += 1;
    *expected = {x + (float)glyph.offset_x,
                 y + (float)glyph.offset_y,
                 (float)glyph.atlas_x,
                 (float)glyph.atlas_y,
                 color,
                 is_required,
                 false};
}

// Matches the glyph instances whose top lies in [y, y + height) with the expected ones, one to one.
static inline void model_match_glyphs(Model *model, ModelInstances *instances, uint32_t glyph_count, float y, float height,
                                      const char *what, uint32_t row_index) {
    const Fixture *fixture = model->fixture;
    for (uint32_t index = 0; index < instances->glyph_count; index += 1) {
        const DrawInstance *instance = instances->glyphs[index];
        if (instances->is_glyph_matched[index] || !(instance->y >= y && instance->y < y + height)) continue;
        instances->is_glyph_matched[index] = true;
        bool is_found = false;
        for (uint32_t expected_index = 0; expected_index < glyph_count && !is_found; expected_index += 1) {
            ModelGlyph *expected = &model->glyphs[expected_index];
            if (expected->is_matched || expected->x != instance->x || expected->y != instance->y) continue;
            if (expected->atlas_x != instance->atlas_x || expected->atlas_y != instance->atlas_y) continue;
            if (!color_equals(expected->color, instance->color)) continue;
            expected->is_matched = true;
            is_found = true;
        }
        CHECK(is_found);
        if (!is_found && model_should_report()) {
            printf("  %s row %u: a glyph at x %.0f in color %u,%u,%u that the model does not have\n", what, row_index,
                   (double)(instance->x - fixture->geometry.viewport.x), instance->color.red, instance->color.green,
                   instance->color.blue);
        }
        model->checked_glyph_count += 1;
    }
    for (uint32_t expected_index = 0; expected_index < glyph_count; expected_index += 1) {
        const ModelGlyph *expected = &model->glyphs[expected_index];
        bool is_missing = expected->is_required && !expected->is_matched;
        CHECK(!is_missing);
        if (is_missing && model_should_report()) {
            printf("  %s row %u: no glyph at x %.0f in color %u,%u,%u\n", what, row_index,
                   (double)(expected->x - fixture->geometry.viewport.x), expected->color.red, expected->color.green,
                   expected->color.blue);
        }
    }
}

// Lays out the bytes of a row cluster by cluster; returns the number of clusters.
static inline uint32_t model_measure_row(Model *model, String text) {
    uint32_t count = 0;
    uint32_t offset = 0;
    uint32_t cell = 0;
    while (offset < text.size) {
        Cluster cluster = cluster_next(text.data + offset, text.size - offset);
        uint32_t cell_count = layout_cluster_cell_count(&model->layout, cluster, cell);
        model->clusters[count] = {offset, cluster.size, cell, cell_count, cluster.kind};
        count += 1;
        cell += cell_count;
        offset += cluster.size;
    }
    return count;
}

static inline bool model_row_shows_caret(const Row *row, const Selection *selection) {
    uint64_t caret_offset = selection->caret_offset;
    if (row->position.is_ghost || caret_offset < row->start_offset || caret_offset > row->end_offset) return false;
    if (caret_offset == row->end_offset && !row->is_line_end) return selection->is_caret_at_row_end;
    if (caret_offset == row->start_offset && !row->is_line_start) return !selection->is_caret_at_row_end;
    return true;
}

// The cell at which the cluster that contains byte `offset` of the row starts; the cell behind the
// last cluster for the end of the row.
static inline uint32_t model_cell_at_offset(const Model *model, uint32_t cluster_count, uint64_t offset) {
    for (uint32_t index = 0; index < cluster_count; index += 1) {
        if (offset < model->clusters[index].offset + model->clusters[index].size) return model->clusters[index].cell;
    }
    return cluster_count == 0 ? 0 : model->clusters[cluster_count - 1].cell + model->clusters[cluster_count - 1].cell_count;
}

// Compares the frame that was drawn last with the model. The rectangle of the area lies on whole
// pixels, and gutter and viewport each have pixels inside the frame.
static inline void model_check_frame(Model *model, const EditorAreaResult *result) {
    Fixture *fixture = model->fixture;
    arena_rewind(&model->arena, 0);
    model->has_hunk = false;
    model->has_token_line = false;
    model->clusters = arena_allocate_array<ModelCluster>(&model->arena, MODEL_CLUSTER_CAPACITY);
    model->glyphs = arena_allocate_array<ModelGlyph>(&model->arena, MODEL_GLYPH_CAPACITY);
    model->layout = model_layout(fixture);
    model_update_line_states(model);
    model_find_matches(model);
    const Layout *layout = &model->layout;
    const View *view = &fixture->view;
    const EditorAreaGeometry *geometry = &fixture->geometry;
    const Theme *theme = &fixture->theme;
    double cell_width = (double)fixture->ui.metrics.cell_width;
    float cell_height = fixture->ui.metrics.cell_height;
    float border = fixture->ui.metrics.border;
    Rectangle frame_clip = {0.0f, 0.0f, fixture->frame_width, fixture->frame_height};
    Rectangle area_clip = rectangle_intersect(geometry->rectangle, frame_clip);
    Rectangle viewport_clip = rectangle_intersect(geometry->viewport, area_clip);
    // The gutter shows its rows as far down as the viewport shows them.
    Rectangle gutter_rows = {geometry->gutter.x, geometry->gutter.y, geometry->gutter.width, geometry->viewport.height};
    Rectangle gutter_clip = rectangle_intersect(gutter_rows, area_clip);
    ASSERT(viewport_clip.width > 0.0f && viewport_clip.height > 0.0f && gutter_clip.width > 0.0f);

    // The background of the area is the first thing drawn.
    const DrawInstance *first_instance = &fixture->list.instances.items[0];
    CHECK(fixture->list.instances.count > 0 && first_instance->kind == DrawKind::Rectangle);
    CHECK(model_rectangle_equals({first_instance->x, first_instance->y, first_instance->width, first_instance->height},
                                 area_clip));
    CHECK(color_equals(first_instance->color, theme->colors[(uint32_t)ThemeColor::EditorBackground]));

    ModelInstances viewport_instances = model_collect_instances(model, viewport_clip);
    ModelInstances gutter_instances = model_collect_instances(model, gutter_clip);
    Rectangle *gutter_rectangles = arena_allocate_array<Rectangle>(&model->arena, 4 * (EDITOR_AREA_ROW_LIMIT + 2));
    Color *gutter_colors = arena_allocate_array<Color>(&model->arena, 4 * (EDITOR_AREA_ROW_LIMIT + 2));
    uint32_t gutter_rectangle_count = 0;

    float top_row_fraction = view->scroll.top_row_fraction;
    float top_y = geometry->viewport.y - floorf(top_row_fraction * cell_height + 0.5f);
    double scroll_x = 0.0;
    if (layout->wrap_cell_count == 0) scroll_x = floor((double)view->scroll.first_cell * cell_width + 0.5);
    uint64_t first_visible_cell = (uint64_t)(scroll_x / cell_width);
    uint64_t end_visible_cell = (uint64_t)ceil((scroll_x + (double)viewport_clip.width) / cell_width);

    const Selection *main_selection = &view->selections.items[view->main_selection_index];
    uint64_t main_caret_line = document_line_at_offset(layout->document, main_selection->caret_offset);
    bool is_main_selection_empty = main_selection->anchor_offset == main_selection->caret_offset;
    bool are_ghost_rows_shown = layout->should_show_ghost_rows && layout->base_document != nullptr;
    uint64_t line_count = document_line_count(layout->document);
    Color caret_color = theme->colors[(uint32_t)ThemeColor::Caret];
    Color selection_color = theme->colors[(uint32_t)(fixture->area.is_focused ? ThemeColor::SelectionBackground
                                                                              : ThemeColor::SelectionBackgroundUnfocused)];
    Rectangle expected_main_caret = {};
    bool has_ghost_chain = false;
    uint64_t ghost_chain_line = 0;
    uint32_t ghost_chain_hunk = INVALID_INDEX;
    SyntaxState ghost_chain_state = {};

    RowIterator iterator;
    row_iterator_set(&iterator, layout, view_top_row(view, layout));
    for (uint32_t row_index = 0;; row_index += 1) {
        float y = top_y + (float)row_index * cell_height;
        if (y >= viewport_clip.y + viewport_clip.height) break;
        const Row *row = &iterator.row;
        bool is_ghost = row->position.is_ghost;
        const Document *document = is_ghost ? layout->base_document : layout->document;
        uint64_t line = row->position.line;
        uint64_t line_start_offset = document_line_range(document, line).start_offset;
        uint64_t row_offset_in_line = row->start_offset - line_start_offset;
        uint32_t hunk_index = model_hunk_of_line(layout, line, is_ghost);
        CHECK(!is_ghost || hunk_index != INVALID_INDEX);
        if (hunk_index != INVALID_INDEX) model_load_hunk(model, hunk_index);
        const DiffHunk *hunk = hunk_index != INVALID_INDEX ? &layout->hunks[hunk_index] : nullptr;
        uint64_t line_in_hunk = hunk == nullptr ? 0 : line - (is_ghost ? hunk->base_first_line : hunk->document_first_line);
        if (is_ghost) model->ghost_row_count += 1;

        if (!model->has_token_line || model->token_line != line || model->is_token_line_ghost != is_ghost) {
            LineRange line_range = document_line_range(document, line);
            uint64_t lexed_size =
                minimum<uint64_t>(line_range.content_end_offset - line_range.start_offset, SYNTAX_LINE_SIZE_LIMIT);
            // A line of which the viewport shows only bytes behind the limit is not lexed.
            bool is_lexed = row_offset_in_line < lexed_size || lexed_size == 0;
            SyntaxState state = {};
            if (!is_ghost) {
                if (fixture->area.syntax_states != nullptr) state = model->line_states[line];
            } else if (has_ghost_chain && ghost_chain_hunk == hunk_index && ghost_chain_line == line) {
                state = ghost_chain_state;
            } else if (is_lexed) {
                state = model_first_ghost_line_state(model, hunk, line);
            }
            state = model_load_tokens(model, document, line, is_ghost, state);
            if (!is_lexed) model->token_line_size = 0;
            if (is_ghost) {
                has_ghost_chain = is_lexed;
                ghost_chain_hunk = hunk_index;
                ghost_chain_line = line + 1;
                ghost_chain_state = state;
            }
        }

        uint8_t buffer[SEGMENT_SIZE_LIMIT];
        String text = layout_row_text(layout, row, buffer);
        uint32_t cluster_count = model_measure_row(model, text);
        uint32_t row_end_cell = model_cell_at_offset(model, cluster_count, text.size);
        float visible_top = maximum(y, viewport_clip.y);
        float visible_bottom = minimum(y + cell_height, viewport_clip.y + viewport_clip.height);
        // A last line without a newline says so behind its end when it is in a hunk.
        static const char NO_NEWLINE[] = "no newline";
        uint32_t no_newline_cell_count = sizeof(NO_NEWLINE) - 1;
        LineRange last_line_range = document_line_range(document, line);
        bool lacks_newline = (is_ghost || hunk != nullptr) && row->is_line_end &&
                             line + 1 == document_line_count(document) &&
                             last_line_range.content_end_offset > last_line_range.start_offset;
        if (lacks_newline) model->no_newline_row_count += 1;
        bool is_row_whole = y >= viewport_clip.y && y + cell_height <= viewport_clip.y + viewport_clip.height;

        // The gutter of the row.
        float marker_width = floorf((float)cell_width / 2.0f);
        ThemeColor marker = ThemeColor::Count;
        if (is_ghost) {
            marker = ThemeColor::DiffRemovedMarker;
        } else if (hunk != nullptr) {
            marker = hunk->base_line_count > 0 ? ThemeColor::DiffModifiedMarker : ThemeColor::DiffAddedMarker;
        }
        if (marker != ThemeColor::Count) {
            gutter_rectangles[gutter_rectangle_count] = {geometry->gutter.x, y, marker_width, cell_height};
            gutter_colors[gutter_rectangle_count] = theme->colors[(uint32_t)marker];
            gutter_rectangle_count += 1;
        }
        if (!is_ghost && !are_ghost_rows_shown) {
            for (uint32_t index = 0; index < layout->hunk_count; index += 1) {
                const DiffHunk *removed = &layout->hunks[index];
                if (removed->document_line_count != 0 || removed->base_line_count == 0) continue;
                bool is_above = removed->document_first_line == line && row->is_line_start;
                bool is_below = removed->document_first_line == line_count && line + 1 == line_count && row->is_line_end;
                if (!is_above && !is_below) continue;
                float bar_y = is_above ? y - border : y + cell_height - border;
                gutter_rectangles[gutter_rectangle_count] = {geometry->gutter.x, bar_y, (float)cell_width, 2.0f * border};
                gutter_colors[gutter_rectangle_count] = theme->colors[(uint32_t)ThemeColor::DiffRemovedMarker];
                gutter_rectangle_count += 1;
            }
        }
        uint32_t glyph_count = 0;
        uint32_t number_cell_count = geometry->line_number_cell_count;
        if (!is_ghost && row->is_line_start && number_cell_count > 0) {
            char digits[32];
            uint32_t digit_count = (uint32_t)snprintf(digits, sizeof(digits), "%llu", (unsigned long long)(line + 1));
            uint32_t drawn_count = minimum(digit_count, number_cell_count);
            Color color =
                theme->colors[(uint32_t)(line == main_caret_line ? ThemeColor::LineNumberCurrent : ThemeColor::LineNumber)];
            for (uint32_t digit = 0; digit < drawn_count; digit += 1) {
                float x = geometry->gutter.x + (float)(1 + number_cell_count - drawn_count + digit) * (float)cell_width;
                model_expect_glyph(model, &glyph_count, x, y,
                                   {(const uint8_t *)digits + digit_count - drawn_count + digit, 1}, 1, FontStyle::Regular,
                                   color, is_row_whole);
            }
        }
        model_match_glyphs(model, &gutter_instances, glyph_count, y, cell_height, "gutter", row_index);

        // The background of the row over the whole width of the viewport.
        ThemeColor background = ThemeColor::Count;
        if (is_ghost) {
            background = ThemeColor::DiffRemovedBackground;
        } else if (hunk != nullptr) {
            background = ThemeColor::DiffAddedBackground;
        } else if (line == main_caret_line && is_main_selection_empty) {
            background = ThemeColor::CurrentLineBackground;
        }

        // The rectangles over every visible cell, sampled at the first visible pixel of the cell.
        uint32_t cluster_index = 0;
        for (uint64_t cell = first_visible_cell; cell < end_visible_cell && visible_bottom > visible_top; cell += 1) {
            float cell_x = geometry->viewport.x + (float)((double)cell * cell_width - scroll_x);
            float visible_left = maximum(cell_x, viewport_clip.x);
            float visible_right = minimum(cell_x + (float)cell_width, viewport_clip.x + viewport_clip.width);
            if (visible_right <= visible_left) continue;
            while (cluster_index < cluster_count &&
                   model->clusters[cluster_index].cell + model->clusters[cluster_index].cell_count <= cell) {
                cluster_index += 1;
            }
            ModelStack expected = {};
            if (background != ThemeColor::Count) model_stack_push(&expected, theme->colors[(uint32_t)background]);
            if (cluster_index < cluster_count) {
                const ModelCluster *cluster = &model->clusters[cluster_index];
                uint64_t start_offset = row->start_offset + cluster->offset;
                uint64_t end_offset = start_offset + cluster->size;
                if (cluster->kind != ClusterKind::Text && cluster->kind != ClusterKind::TabCharacter) {
                    model_stack_push(&expected, theme->colors[(uint32_t)ThemeColor::EscapeBackground]);
                }
                if (hunk != nullptr && model_is_emphasized(model, line_in_hunk, is_ghost, start_offset - line_start_offset,
                                                           end_offset - line_start_offset)) {
                    model_stack_push(&expected, theme->colors[(uint32_t)(is_ghost ? ThemeColor::DiffRemovedEmphasis
                                                                                  : ThemeColor::DiffAddedEmphasis)]);
                    model->emphasized_cell_count += 1;
                }
                if (!is_ghost && model_is_matched(model, start_offset, end_offset)) {
                    model_stack_push(&expected, theme->colors[(uint32_t)ThemeColor::SearchMatchBackground]);
                    model->matched_cell_count += 1;
                }
                if (!is_ghost && model_is_selected(view, start_offset, end_offset)) {
                    model_stack_push(&expected, selection_color);
                    model->selected_cell_count += 1;
                }
            } else if (cell == row_end_cell && row->is_line_end && !is_ghost) {
                // One cell stands for a line terminator that is selected.
                if (model_is_selected(view, row->end_offset, row->end_offset + 1))
                    model_stack_push(&expected, selection_color);
            } else if (lacks_newline && cell > row_end_cell && cell <= row_end_cell + no_newline_cell_count) {
                model_stack_push(&expected, theme->colors[(uint32_t)ThemeColor::EscapeBackground]);
            }
            ModelStack actual = {};
            float sample_x = visible_left + 0.5f;
            float sample_y = visible_top + 0.5f;
            for (uint32_t index = 0; index < viewport_instances.rectangle_count; index += 1) {
                const DrawInstance *instance = viewport_instances.rectangles[index];
                if (color_equals(instance->color, caret_color)) continue;
                if (sample_x >= instance->x && sample_x < instance->x + instance->width && sample_y >= instance->y &&
                    sample_y < instance->y + instance->height) {
                    model_stack_push(&actual, instance->color);
                }
            }
            bool is_equal = model_stack_equals(&expected, &actual);
            CHECK(is_equal);
            if (!is_equal && model_should_report()) {
                printf("  row %u (%s line %llu, row offset %llu) cell %llu:\n", row_index, is_ghost ? "ghost" : "document",
                       (unsigned long long)line, (unsigned long long)row->start_offset, (unsigned long long)cell);
                model_print_stack(fixture, "model", &expected);
                model_print_stack(fixture, "frame", &actual);
            }
            model->checked_cell_count += 1;
        }

        // The glyphs of the row.
        glyph_count = 0;
        Color escape_color = theme->colors[(uint32_t)ThemeColor::EscapeText];
        for (uint32_t index = 0; index < cluster_count; index += 1) {
            const ModelCluster *cluster = &model->clusters[index];
            if (cluster->cell + cluster->cell_count + 2 <= first_visible_cell || cluster->cell >= end_visible_cell + 2)
                continue;
            if (cluster->kind == ClusterKind::TabCharacter) continue;
            float cell_x = geometry->viewport.x + (float)((double)cluster->cell * cell_width - scroll_x);
            bool is_required =
                is_row_whole && cell_x >= viewport_clip.x &&
                cell_x + (float)cluster->cell_count * (float)cell_width <= viewport_clip.x + viewport_clip.width;
            const uint8_t *bytes = text.data + cluster->offset;
            if (cluster->kind != ClusterKind::Text) {
                uint8_t digits[6];
                uint32_t digit_count =
                    cluster_write_escape_digits(cluster_next(bytes, text.size - cluster->offset), digits, sizeof(digits));
                for (uint32_t digit = 0; digit < digit_count; digit += 1) {
                    model_expect_glyph(model, &glyph_count, cell_x + (float)digit * (float)cell_width, y,
                                       {digits + digit, 1}, 1, FontStyle::Regular, escape_color, is_required);
                }
                continue;
            }
            uint64_t offset_in_line = row_offset_in_line + cluster->offset;
            TokenKind kind =
                offset_in_line < model->token_line_size ? (TokenKind)model->token_kinds[offset_in_line] : TokenKind::Text;
            Color color =
                kind == TokenKind::Text ? theme->colors[(uint32_t)ThemeColor::Text] : theme->token_colors[(uint32_t)kind];
            FontStyle style = kind == TokenKind::Text ? FontStyle::Regular : theme->token_styles[(uint32_t)kind];
            uint32_t count_before = glyph_count;
            model_expect_glyph(model, &glyph_count, cell_x, y, {bytes, cluster->size}, cluster->cell_count, style, color,
                               is_required);
            if (is_ghost && kind != TokenKind::Text && glyph_count > count_before) model->colored_ghost_glyph_count += 1;
        }
        for (uint32_t index = 0; lacks_newline && index < no_newline_cell_count; index += 1) {
            float cell_x = geometry->viewport.x + (float)((double)(row_end_cell + 1 + index) * cell_width - scroll_x);
            bool is_required = is_row_whole && cell_x >= viewport_clip.x &&
                               cell_x + (float)cell_width <= viewport_clip.x + viewport_clip.width;
            model_expect_glyph(model, &glyph_count, cell_x, y, {(const uint8_t *)NO_NEWLINE + index, 1}, 1,
                               FontStyle::Regular, escape_color, is_required);
        }
        model_match_glyphs(model, &viewport_instances, glyph_count, y, cell_height, is_ghost ? "ghost" : "document",
                           row_index);

        // The carets of the row.
        for (uint64_t index = 0; index < view->selections.count; index += 1) {
            const Selection *selection = &view->selections.items[index];
            if (!model_row_shows_caret(row, selection)) continue;
            uint32_t caret_cell = model_cell_at_offset(model, cluster_count, selection->caret_offset - row->start_offset);
            float caret_x = geometry->viewport.x + (float)((double)caret_cell * cell_width - scroll_x);
            Rectangle caret = rectangle_intersect({caret_x, y, border, cell_height}, viewport_clip);
            if (index == view->main_selection_index) {
                expected_main_caret = rectangle_intersect({caret_x, y, border, cell_height}, geometry->viewport);
            }
            if (!(caret.width > 0.0f && caret.height > 0.0f)) continue;
            if (!fixture->area.is_focused || !fixture->area.is_caret_visible) continue;
            bool is_found = false;
            for (uint32_t instance_index = 0; instance_index < viewport_instances.rectangle_count; instance_index += 1) {
                const DrawInstance *instance = viewport_instances.rectangles[instance_index];
                if (viewport_instances.is_rectangle_matched[instance_index] || !color_equals(instance->color, caret_color)) {
                    continue;
                }
                if (!model_rectangle_equals({instance->x, instance->y, instance->width, instance->height}, caret)) continue;
                viewport_instances.is_rectangle_matched[instance_index] = true;
                is_found = true;
                break;
            }
            CHECK(is_found);
            if (!is_found && model_should_report()) {
                printf("  row %u: no caret at cell %u (offset %llu)\n", row_index, caret_cell,
                       (unsigned long long)selection->caret_offset);
            }
            model->checked_caret_count += 1;
        }
        model->checked_row_count += 1;
        if (!row_iterator_next(&iterator)) break;
    }

    // No caret besides those of the model.
    for (uint32_t index = 0; index < viewport_instances.rectangle_count; index += 1) {
        bool is_caret = color_equals(viewport_instances.rectangles[index]->color, caret_color);
        CHECK(!is_caret || viewport_instances.is_rectangle_matched[index]);
    }
    // No glyph below the last row.
    for (uint32_t index = 0; index < viewport_instances.glyph_count; index += 1)
        CHECK(viewport_instances.is_glyph_matched[index]);
    for (uint32_t index = 0; index < gutter_instances.glyph_count; index += 1)
        CHECK(gutter_instances.is_glyph_matched[index]);

    // The rectangles of the gutter, each cut to the gutter, one to one.
    uint32_t expected_gutter_count = 0;
    for (uint32_t index = 0; index < gutter_rectangle_count; index += 1) {
        Rectangle expected = rectangle_intersect(gutter_rectangles[index], gutter_clip);
        if (!(expected.width > 0.0f && expected.height > 0.0f)) continue;
        expected_gutter_count += 1;
        bool is_found = false;
        for (uint32_t instance_index = 0; instance_index < gutter_instances.rectangle_count && !is_found;
             instance_index += 1) {
            const DrawInstance *instance = gutter_instances.rectangles[instance_index];
            if (gutter_instances.is_rectangle_matched[instance_index] ||
                !color_equals(instance->color, gutter_colors[index])) {
                continue;
            }
            if (!model_rectangle_equals({instance->x, instance->y, instance->width, instance->height}, expected)) continue;
            gutter_instances.is_rectangle_matched[instance_index] = true;
            is_found = true;
        }
        CHECK(is_found);
        if (!is_found && model_should_report()) {
            printf("  gutter: no %s rectangle at y %.0f\n", model_color_name(fixture, gutter_colors[index]),
                   (double)(expected.y - geometry->gutter.y));
        }
    }
    CHECK(gutter_instances.rectangle_count == expected_gutter_count);

    bool is_main_caret_visible = expected_main_caret.width > 0.0f && expected_main_caret.height > 0.0f;
    if (is_main_caret_visible) {
        CHECK(model_rectangle_equals(result->main_caret_rectangle, expected_main_caret));
    } else {
        CHECK(result->main_caret_rectangle.width == 0.0f && result->main_caret_rectangle.height == 0.0f);
    }
}
