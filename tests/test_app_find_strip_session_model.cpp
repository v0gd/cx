#include "test_app_find_strip_fixture.h"
#include "text/unicode.h"
#include "text/utf8.h"

// Random sessions of the find strip against a model written from app/find_strip.h and
// text/search.h: the documents are flat arrays of bytes, a match is found by trying every offset,
// the undo history is a list of whole texts. After every step, once the application is idle, the
// text, the main selection, the text of the count, the unsaved mark and the matches marked in the
// viewport (read back from the draw list) are those of the model.

constexpr uint64_t MODEL_TEXT_CAPACITY = 4096;
constexpr uint32_t MODEL_STATE_CAPACITY = 512;
constexpr uint32_t MODEL_DOCUMENT_COUNT = 2;
constexpr uint32_t MODEL_MARK_CAPACITY = 4096;

struct ModelState {
    uint8_t bytes[MODEL_TEXT_CAPACITY];
    uint64_t size;
    bool is_typed;            // made by typing in the editor area, which shares undo groups
    uint64_t view_undo_group;
};

struct ModelDocument {
    // states[state_index] is the text; the ones behind it can be redone.
    ModelState *states;
    uint32_t state_count;
    uint32_t state_index;
    uint32_t saved_state_index;
};

struct Model {
    ModelDocument documents[MODEL_DOCUMENT_COUNT];
    uint32_t document_index;
    uint8_t pattern[UI_TEXT_FIELD_SIZE_LIMIT];
    uint64_t pattern_size;
    uint8_t replacement[UI_TEXT_FIELD_SIZE_LIMIT];
    uint64_t replacement_size;
    bool is_case_sensitive;
    bool is_whole_word;
    bool has_selected_match;
    uint64_t selected_match_offset;
    uint64_t selection_start_offset;
    uint64_t selection_end_offset;
};

struct ModelMark {
    uint32_t row;
    float start_x;
    float end_x;
};

static Model model;
static uint64_t random_state;
static uint32_t tab_indices[MODEL_DOCUMENT_COUNT];

static uint32_t random_below(uint32_t limit) {
    random_state ^= random_state << 13;
    random_state ^= random_state >> 7;
    random_state ^= random_state << 17;
    return (uint32_t)((random_state >> 11) % limit);
}

static ModelState *model_state() {
    ModelDocument *document = &model.documents[model.document_index];
    return &document->states[document->state_index];
}

static uint8_t folded(uint8_t byte) {
    return byte >= 'A' && byte <= 'Z' ? (uint8_t)(byte + 32) : byte;
}

// Whether utf8_decode, applied from the start of the text, begins a step at `offset`.
static bool model_is_step_start(const ModelState *state, uint64_t offset) {
    uint64_t step_offset = 0;
    while (step_offset < offset) step_offset += utf8_decode(state->bytes + step_offset, state->size - step_offset).size;
    return step_offset == offset;
}

static bool is_word_code_point(uint32_t code_point) {
    return code_point != INVALID_CODE_POINT && code_point_class(code_point) == CodePointClass::Word;
}

static bool model_is_match(const ModelState *state, uint64_t offset) {
    uint64_t size = model.pattern_size;
    if (size == 0 || offset + size > state->size) return false;
    for (uint64_t index = 0; index < size; index += 1) {
        uint8_t byte = state->bytes[offset + index];
        uint8_t pattern_byte = model.pattern[index];
        bool is_equal = model.is_case_sensitive ? byte == pattern_byte : folded(byte) == folded(pattern_byte);
        if (!is_equal) return false;
    }
    if (!model_is_step_start(state, offset) || !model_is_step_start(state, offset + size)) return false;
    if (!model.is_whole_word) return true;

    uint32_t first_code_point = utf8_decode(model.pattern, size).code_point;
    uint32_t last_code_point = first_code_point;
    for (uint64_t pattern_offset = 0; pattern_offset < size;) {
        DecodedCodePoint decoded = utf8_decode(model.pattern + pattern_offset, size - pattern_offset);
        last_code_point = decoded.code_point;
        pattern_offset += decoded.size;
    }
    if (is_word_code_point(first_code_point) && offset > 0) {
        uint64_t step_offset = 0;
        uint32_t code_point_before = INVALID_CODE_POINT;
        while (step_offset < offset) {
            DecodedCodePoint decoded = utf8_decode(state->bytes + step_offset, state->size - step_offset);
            code_point_before = decoded.code_point;
            step_offset += decoded.size;
        }
        if (is_word_code_point(code_point_before)) return false;
    }
    if (is_word_code_point(last_code_point) && offset + size < state->size) {
        uint32_t code_point_after = utf8_decode(state->bytes + offset + size, state->size - offset - size).code_point;
        if (is_word_code_point(code_point_after)) return false;
    }
    return true;
}

// The first match that starts at or behind `offset`, or INVALID_OFFSET.
static uint64_t model_match_from(const ModelState *state, uint64_t offset) {
    for (; offset < state->size; offset += 1) {
        if (model_is_match(state, offset)) return offset;
    }
    return INVALID_OFFSET;
}

// The last match that ends at or in front of `offset`, or INVALID_OFFSET.
static uint64_t model_match_before(const ModelState *state, uint64_t offset) {
    for (uint64_t start = offset; start > 0;) {
        start -= 1;
        if (start + model.pattern_size <= offset && model_is_match(state, start)) return start;
    }
    return INVALID_OFFSET;
}

// The matches that are counted: from the start of the text, none overlapping another.
static uint32_t model_counted_matches(const ModelState *state, uint64_t *offsets, uint32_t capacity) {
    uint32_t count = 0;
    for (uint64_t offset = model_match_from(state, 0); offset != INVALID_OFFSET;
         offset = model_match_from(state, offset + model.pattern_size)) {
        if (count < capacity) offsets[count] = offset;
        count += 1;
    }
    return count;
}

struct ModelLine {
    uint64_t start_offset;
    uint64_t content_end_offset;
    uint64_t end_offset;
    uint32_t index;
};

static ModelLine model_line_at(const ModelState *state, uint64_t offset) {
    ModelLine line = {};
    for (uint64_t index = 0; index < offset; index += 1) {
        if (state->bytes[index] != '\n') continue;
        line.start_offset = index + 1;
        line.index += 1;
    }
    line.end_offset = line.start_offset;
    while (line.end_offset < state->size && state->bytes[line.end_offset] != '\n') line.end_offset += 1;
    line.content_end_offset = line.end_offset;
    if (line.end_offset < state->size) {
        if (line.content_end_offset > line.start_offset && state->bytes[line.content_end_offset - 1] == '\r')
            line.content_end_offset -= 1;
        line.end_offset += 1;
    }
    return line;
}

// The cluster boundaries around `offset`: the selection of a match covers whole clusters, and a
// line terminator counts as one.
static uint64_t model_cluster_start(const ModelState *state, uint64_t offset) {
    ModelLine line = model_line_at(state, offset);
    if (offset >= line.content_end_offset)
        return offset == line.end_offset && offset > line.content_end_offset ? offset : line.content_end_offset;
    String content = {state->bytes + line.start_offset, line.content_end_offset - line.start_offset};
    return line.start_offset + cluster_start_at_or_before(content, offset - line.start_offset);
}

static uint64_t model_cluster_end(const ModelState *state, uint64_t offset) {
    ModelLine line = model_line_at(state, offset);
    if (offset > line.content_end_offset) return line.end_offset;
    uint64_t cluster_offset = line.start_offset;
    while (cluster_offset < offset)
        cluster_offset += cluster_next(state->bytes + cluster_offset, line.content_end_offset - cluster_offset).size;
    return cluster_offset;
}

static void model_select_match(uint64_t offset) {
    const ModelState *state = model_state();
    model.has_selected_match = true;
    model.selected_match_offset = offset;
    model.selection_start_offset = model_cluster_start(state, offset);
    model.selection_end_offset = model_cluster_end(state, offset + model.pattern_size);
}

// A changed pattern or option.
static void model_search_first() {
    const ModelState *state = model_state();
    model.has_selected_match = false;
    uint64_t offset = model_match_from(state, model.selection_start_offset);
    if (offset == INVALID_OFFSET) offset = model_match_from(state, 0);
    if (offset != INVALID_OFFSET) model_select_match(offset);
}

static void model_search_next_from(uint64_t start_offset) {
    const ModelState *state = model_state();
    model.has_selected_match = false;
    uint64_t offset = model_match_from(state, start_offset);
    if (offset == INVALID_OFFSET) offset = model_match_from(state, 0);
    if (offset != INVALID_OFFSET) model_select_match(offset);
}

static void model_search_next() {
    model_search_next_from(model.has_selected_match ? model.selected_match_offset + model.pattern_size
                                                    : model.selection_end_offset);
}

static void model_search_previous() {
    const ModelState *state = model_state();
    uint64_t end_offset = model.has_selected_match ? model.selected_match_offset : model.selection_start_offset;
    model.has_selected_match = false;
    uint64_t offset = model_match_before(state, end_offset);
    if (offset == INVALID_OFFSET) offset = model_match_before(state, state->size);
    if (offset != INVALID_OFFSET) model_select_match(offset);
}

// Makes `state`, a new text, the state behind the current one; what could be redone is gone.
static ModelState *model_push_state() {
    ModelDocument *document = &model.documents[model.document_index];
    CHECK(document->state_index + 1 < MODEL_STATE_CAPACITY);
    ModelState *state = &document->states[document->state_index + 1];
    *state = document->states[document->state_index];
    state->is_typed = false;
    // The saved state was undone and cannot be redone any more.
    if (document->saved_state_index > document->state_index) document->saved_state_index = INVALID_INDEX;
    document->state_index += 1;
    document->state_count = document->state_index + 1;
    return state;
}

static void state_replace(ModelState *state, uint64_t offset, uint64_t removed_size, const uint8_t *inserted,
                          uint64_t inserted_size) {
    CHECK(state->size - removed_size + inserted_size <= MODEL_TEXT_CAPACITY);
    memmove(state->bytes + offset + inserted_size, state->bytes + offset + removed_size,
            state->size - offset - removed_size);
    memcpy(state->bytes + offset, inserted, inserted_size);
    state->size = state->size - removed_size + inserted_size;
}

// False when the model cannot tell the selection that follows.
static bool model_replace() {
    if (model.pattern_size == 0) return true;
    if (!model.has_selected_match) {
        model_search_next();
        return true;
    }
    uint64_t offset = model.selected_match_offset;
    ModelState *state = model_push_state();
    state_replace(state, offset, model.pattern_size, model.replacement, model.replacement_size);
    model_search_next_from(offset + model.replacement_size);
    return model.has_selected_match;
}

// Returns the number of matches replaced.
static uint32_t model_replace_all() {
    static uint64_t offsets[MODEL_TEXT_CAPACITY];
    if (model.pattern_size == 0) return 0;
    uint32_t count = model_counted_matches(model_state(), offsets, MODEL_TEXT_CAPACITY);
    if (count == 0) return 0;
    ModelState *state = model_push_state();
    for (uint32_t index = count; index > 0; index -= 1)
        state_replace(state, offsets[index - 1], model.pattern_size, model.replacement, model.replacement_size);
    model.has_selected_match = false;
    return count;
}

static void model_count_text(uint8_t *buffer, uint64_t buffer_capacity) {
    static uint64_t offsets[MODEL_TEXT_CAPACITY];
    buffer[0] = 0;
    if (model.pattern_size == 0) return;
    uint32_t count = model_counted_matches(model_state(), offsets, MODEL_TEXT_CAPACITY);
    if (count == 0) {
        snprintf((char *)buffer, buffer_capacity, "no matches");
        return;
    }
    if (count > FIND_STRIP_COUNT_LIMIT) {
        snprintf((char *)buffer, buffer_capacity, "more than %u", FIND_STRIP_COUNT_LIMIT);
        return;
    }
    if (model.has_selected_match) {
        for (uint32_t index = 0; index < count; index += 1) {
            if (offsets[index] != model.selected_match_offset) continue;
            snprintf((char *)buffer, buffer_capacity, "%u of %u", index + 1, count);
            return;
        }
    }
    snprintf((char *)buffer, buffer_capacity, count == 1 ? "%u match" : "%u matches", count);
}

// The cells [*first_cell, *end_cell) of the clusters that bytes [start_offset, end_offset) of a
// line touch.
static void model_cells(const ModelState *state, ModelLine line, uint64_t start_offset, uint64_t end_offset,
                        uint32_t *first_cell, uint32_t *end_cell) {
    uint32_t cell = 0;
    uint32_t tab_width = app.settings.tab_width;
    bool has_first_cell = false;
    for (uint64_t offset = line.start_offset; offset < line.content_end_offset && offset < end_offset;) {
        Cluster cluster = cluster_next(state->bytes + offset, line.content_end_offset - offset);
        uint32_t cell_count = cluster.kind == ClusterKind::TabCharacter ? tab_width - cell % tab_width : cluster.cell_count;
        if (!has_first_cell && offset + cluster.size > start_offset) {
            *first_cell = cell;
            has_first_cell = true;
        }
        cell += cell_count;
        offset += cluster.size;
    }
    *end_cell = cell;
}

static EditorAreaGeometry viewport_geometry() {
    const Document *document = &active_entry()->document;
    return editor_area_geometry(&app.ui.metrics, app.layout.editor_area, document_line_count(document), &app.settings);
}

static void sort_marks(ModelMark *marks, uint32_t count) {
    for (uint32_t index = 1; index < count; index += 1) {
        ModelMark mark = marks[index];
        uint32_t place = index;
        for (; place > 0; place -= 1) {
            const ModelMark *other = &marks[place - 1];
            if (other->row < mark.row || (other->row == mark.row && other->start_x <= mark.start_x)) break;
            marks[place] = *other;
        }
        marks[place] = mark;
    }
}

static bool marks_are_as_in_model(bool is_strip_open) {
    static ModelMark drawn[MODEL_MARK_CAPACITY];
    static ModelMark expected[MODEL_MARK_CAPACITY];
    static uint64_t offsets[MODEL_TEXT_CAPACITY];
    app.is_draw_needed = true;
    app_run_frame(&app, nullptr, 0);
    EditorAreaGeometry geometry = viewport_geometry();
    float cell_width = app.ui.metrics.cell_width;
    float cell_height = app.ui.metrics.cell_height;
    Color mark_color = app.theme.colors[(uint32_t)ThemeColor::SearchMatchBackground];
    float viewport_end_x = geometry.viewport.x + geometry.viewport.width;

    uint32_t drawn_count = 0;
    for (uint64_t index = 0; index < app.draw_list.instances.count; index += 1) {
        const DrawInstance *instance = &app.draw_list.instances.items[index];
        if (instance->kind != DrawKind::Rectangle) continue;
        if (memcmp(&instance->color, &mark_color, sizeof(Color)) != 0) continue;
        if (!rectangle_contains(geometry.viewport, instance->x, instance->y)) continue;
        if (drawn_count == MODEL_MARK_CAPACITY) return false;
        drawn[drawn_count] = {(uint32_t)((instance->y - geometry.viewport.y) / cell_height + 0.5f), instance->x,
                              instance->x + instance->width};
        drawn_count += 1;
    }

    const ModelState *state = model_state();
    uint32_t expected_count = 0;
    uint32_t match_count = is_strip_open ? model_counted_matches(state, offsets, MODEL_TEXT_CAPACITY) : 0;
    for (uint32_t index = 0; index < match_count; index += 1) {
        ModelLine line = model_line_at(state, offsets[index]);
        uint32_t first_cell = 0;
        uint32_t end_cell = 0;
        model_cells(state, line, offsets[index], offsets[index] + model.pattern_size, &first_cell, &end_cell);
        // A replace all can make a line longer than the viewport is wide: what lies behind its
        // right edge is not drawn.
        float start_x = geometry.viewport.x + (float)first_cell * cell_width;
        if (start_x >= viewport_end_x) continue;
        expected[expected_count] = {line.index, start_x,
                                    minimum(geometry.viewport.x + (float)end_cell * cell_width, viewport_end_x)};
        expected_count += 1;
    }
    for (uint32_t index = 0; index < drawn_count; index += 1)
        drawn[index].end_x = minimum(drawn[index].end_x, viewport_end_x);
    sort_marks(drawn, drawn_count);
    sort_marks(expected, expected_count);
    bool is_equal = drawn_count == expected_count;
    for (uint32_t index = 0; is_equal && index < drawn_count; index += 1) {
        is_equal = drawn[index].row == expected[index].row && fabsf(drawn[index].start_x - expected[index].start_x) < 0.5f &&
                   fabsf(drawn[index].end_x - expected[index].end_x) < 0.5f;
    }
    if (!is_equal) {
        fprintf(stderr, "marks drawn: %u, expected: %u\n", drawn_count, expected_count);
        for (uint32_t index = 0; index < drawn_count && index < 8; index += 1)
            fprintf(stderr, "  drawn row %u cells %.2f to %.2f\n", drawn[index].row,
                    (double)((drawn[index].start_x - geometry.viewport.x) / cell_width),
                    (double)((drawn[index].end_x - geometry.viewport.x) / cell_width));
        for (uint32_t index = 0; index < expected_count && index < 8; index += 1)
            fprintf(stderr, "  expected row %u cells %.2f to %.2f\n", expected[index].row,
                    (double)((expected[index].start_x - geometry.viewport.x) / cell_width),
                    (double)((expected[index].end_x - geometry.viewport.x) / cell_width));
    }
    return is_equal;
}

static void model_take_selection() {
    const Selection *selection = main_selection();
    uint64_t start_offset = minimum(selection->anchor_offset, selection->caret_offset);
    uint64_t end_offset = maximum(selection->anchor_offset, selection->caret_offset);
    if (start_offset != model.selection_start_offset || end_offset != model.selection_end_offset)
        model.has_selected_match = false;
    model.selection_start_offset = start_offset;
    model.selection_end_offset = end_offset;
}

static const char *last_step = "";
static uint32_t step_number;
static uint64_t session_seed;

static void compare_with_model(bool is_selection_known) {
    wait_until_idle();
    uint64_t failure_count = test_failure_count;
    const ModelState *state = model_state();
    const ModelDocument *model_document = &model.documents[model.document_index];
    CHECK(app_active_tab(&app) == tab_indices[model.document_index]);
    CHECK(document_is({state->bytes, state->size}));
    if (is_selection_known) {
        CHECK(selection_is(model.selection_start_offset, model.selection_end_offset));
        CHECK(active_view()->selections.count == 1);
    }
    bool has_selected_match = model.has_selected_match;
    model_take_selection();
    model.has_selected_match = has_selected_match && model.has_selected_match;
    CHECK(app_document_is_unsaved(&app, active_document()) ==
          (model_document->state_index != model_document->saved_state_index));
    if (strip()->is_open) {
        uint8_t expected_count[64];
        model_count_text(expected_count, sizeof(expected_count));
        CHECK(count_text_is((const char *)expected_count));
    }
    CHECK(active_view()->scroll.top_offset == 0 && active_view()->scroll.first_cell == 0.0f);
    CHECK(marks_are_as_in_model(strip()->is_open));
    CHECK(!app.is_input_held);
    if (test_failure_count != failure_count) {
        uint8_t expected_count[64];
        model_count_text(expected_count, sizeof(expected_count));
        fprintf(stderr, "the model: selection [%llu, %llu), match %d at %llu, count \"%s\", size %llu\n",
                (unsigned long long)model.selection_start_offset, (unsigned long long)model.selection_end_offset,
                has_selected_match, (unsigned long long)model.selected_match_offset, (const char *)expected_count,
                (unsigned long long)state->size);
        fprintf(stderr, "session %llu, step %u (%s): pattern \"%.*s\", replacement \"%.*s\", case %d, word %d\n",
                (unsigned long long)session_seed, step_number, last_step, (int)model.pattern_size,
                (const char *)model.pattern, (int)model.replacement_size, (const char *)model.replacement,
                model.is_case_sensitive, model.is_whole_word);
    }
}

static const char *const TEXT_PARTS[] = {
    "a",
    "a",
    "b",
    "A",
    "B",
    "ab",
    "aa",
    " ",
    " ",
    "_",
    "\n",
    "\n",
    "\r\n",
    "\t",
    "e\xCC\x81",
    "\xC3\xA9",
    "\xCC\x81",
    "\xE4\xB8\xAD",
    "\xF0\x9F\x99\x82",
    "\xFF",
    "\xC3",
    "\xE4\xB8",
    "1",
    ".",
};
static const char *const PATTERNS[] = {
    "a", "b",        "A",        "ab",           "aa",  "aba", "ba", " ", "_", "a ",
    "e", "\xCC\x81", "\xC3\xA9", "\xE4\xB8\xAD", "aab", "B",   "1",  ".", "",
};
static const char *const REPLACEMENTS[] = {
    "", "", "a", "b", "aa", "ab", "xyz", "a a", "\xC3\xA9", "\xCC\x81", " ", "B", "aba",
};
static const char *const TYPED_TEXTS[] = {"a", "b", " ", "ab", "A", "\xC3\xA9", "aa"};

#define RANDOM_ITEM(items) string_from_c_string((items)[random_below((uint32_t)(sizeof(items) / sizeof((items)[0])))])

static void random_text(ModelState *state) {
    state->size = 0;
    uint32_t part_count = 20 + random_below(120);
    uint32_t line_size = 0;
    uint32_t line_count = 1;
    for (uint32_t index = 0; index < part_count; index += 1) {
        String part = RANDOM_ITEM(TEXT_PARTS);
        if (random_below(40) == 0) part = {(const uint8_t *)"\0", 1};
        bool is_newline = part.data[part.size - 1] == '\n';
        if (is_newline && line_count == 12) continue;
        if (!is_newline && line_size + part.size > 60) continue;
        memcpy(state->bytes + state->size, part.data, part.size);
        state->size += part.size;
        line_size = is_newline ? 0 : line_size + (uint32_t)part.size;
        line_count += is_newline ? 1 : 0;
    }
}

static bool is_strip_focused() {
    return app.focus == Focus::FindStrip;
}

static void open_strip(bool has_replacement_row) {
    press_key(Key::F, has_replacement_row ? (MODIFIER_OPTION | MODIFIER_COMMAND) : MODIFIER_COMMAND);
    CHECK(strip()->is_open && is_strip_focused());
    // The pattern comes from the main selection when that is text within one line.
    String pattern = pattern_text();
    const ModelState *state = model_state();
    String selected = {state->bytes + model.selection_start_offset,
                       model.selection_end_offset - model.selection_start_offset};
    bool is_selection_usable = selected.size > 0 && selected.size <= UI_TEXT_FIELD_SIZE_LIMIT && utf8_is_valid(selected);
    for (uint64_t offset = 0; is_selection_usable && offset < selected.size;) {
        DecodedCodePoint decoded = utf8_decode(selected.data + offset, selected.size - offset);
        bool is_control = decoded.code_point < 0x20 || (decoded.code_point >= 0x7F && decoded.code_point < 0xA0);
        if (is_control) is_selection_usable = false;
        offset += decoded.size;
    }
    if (is_selection_usable) {
        // A pattern taken from the selection is searched for like a changed one, also when it is the same text.
        CHECK(string_equals(pattern, selected));
        memcpy(model.pattern, pattern.data, pattern.size);
        model.pattern_size = pattern.size;
        model_search_first();
    } else {
        CHECK(string_equals(pattern, {model.pattern, model.pattern_size}));
    }
}

static void focus_field(FindStripField field) {
    if (!strip()->is_open || !is_strip_focused() || (field == FindStripField::Replacement && !strip()->has_replacement_row))
        open_strip(field == FindStripField::Replacement);
    if (strip()->focused_field != field) press_key(Key::Tab, 0);
    CHECK(strip()->focused_field == field);
}

static void focus_editor_area() {
    if (app.focus == Focus::EditorArea) return;
    press_key(Key::Escape, 0);
    CHECK(app.focus == Focus::EditorArea && !strip()->is_open);
}

static String model_paths[MODEL_DOCUMENT_COUNT];

// Another text in the file of the active document, which has no unsaved changes: the change is
// reported as the watch of the project reports it, and the document is reloaded.
static void reload_with_new_text() {
    ModelDocument *document = &model.documents[model.document_index];
    static ModelState state_before;
    state_before = *model_state();
    ModelState *state = &document->states[0];
    do {
        random_text(state);
    } while (state->size == state_before.size && memcmp(state->bytes, state_before.bytes, state->size) == 0);
    state->is_typed = false;
    document->state_count = 1;
    document->state_index = 0;
    document->saved_state_index = 0;
    uint32_t generation = active_entry()->generation;
    CHECK(test_file_write(model_paths[model.document_index], {state->bytes, state->size}));
    CHECK(app.active_project_index != INVALID_INDEX);
    platform_test_add_watch_change(app.projects[app.active_project_index].watch_id, {}, false);
    PlatformEvent events[64];
    uint32_t event_count = platform_wait_events(events, minimum<uint32_t>(64, app_event_capacity(&app)), 0.0);
    app_run_frame(&app, events, event_count);
    wait_until_idle();
    CHECK(active_entry()->generation == generation + 1);
    model.has_selected_match = false;
}

static void save_document() {
    press_key(Key::S, MODIFIER_COMMAND);
    ModelDocument *document = &model.documents[model.document_index];
    document->saved_state_index = document->state_index;
    // A state that is on disk is not typed over by the run of typing that made it.
    model_state()->is_typed = false;
}

static void run_step() {
    bool is_selection_known = true;
    uint32_t choice = random_below(100);
    if (choice < 18) {
        last_step = "pattern";
        focus_field(FindStripField::Pattern);
        String pattern = RANDOM_ITEM(PATTERNS);
        // Text typed over the pattern searches anew, also when it is the same text.
        bool is_changed = pattern.size > 0 || model.pattern_size > 0;
        set_field_text(pattern);
        memcpy(model.pattern, pattern.data, pattern.size);
        model.pattern_size = pattern.size;
        if (is_changed) model_search_first();
    } else if (choice < 26) {
        last_step = "replacement";
        focus_field(FindStripField::Replacement);
        String replacement = RANDOM_ITEM(REPLACEMENTS);
        set_field_text(replacement);
        memcpy(model.replacement, replacement.data, replacement.size);
        model.replacement_size = replacement.size;
    } else if (choice < 34) {
        last_step = "option";
        if (!strip()->is_open) open_strip(false);
        bool is_case = random_below(2) == 0;
        press_item(ui_id(string_from_c_string(is_case ? "find match case" : "find whole word"), 0), PointerButton::Left);
        if (is_case) model.is_case_sensitive = !model.is_case_sensitive;
        if (!is_case) model.is_whole_word = !model.is_whole_word;
        CHECK(strip()->options.is_case_sensitive == model.is_case_sensitive);
        CHECK(strip()->options.is_whole_word == model.is_whole_word);
        if (model.pattern_size > 0) model_search_first();
    } else if (choice < 48) {
        last_step = "next";
        if (is_strip_focused() && random_below(2) == 0) {
            press_key(Key::Return, 0);
        } else {
            press_key(Key::G, MODIFIER_COMMAND);
        }
        if (model.pattern_size > 0) model_search_next();
    } else if (choice < 58) {
        last_step = "previous";
        if (is_strip_focused() && random_below(2) == 0) {
            press_key(Key::Return, MODIFIER_SHIFT);
        } else {
            press_key(Key::G, MODIFIER_SHIFT | MODIFIER_COMMAND);
        }
        if (model.pattern_size > 0) model_search_previous();
    } else if (choice < 68) {
        last_step = "replace";
        if (!strip()->is_open || !is_strip_focused()) open_strip(true);
        press_key(Key::Return, MODIFIER_COMMAND);
        is_selection_known = model_replace();
    } else if (choice < 74) {
        last_step = "replace all";
        if (!strip()->is_open || !is_strip_focused()) open_strip(true);
        press_key(Key::Return, MODIFIER_OPTION | MODIFIER_COMMAND);
        is_selection_known = model_replace_all() == 0;
    } else if (choice < 82) {
        last_step = "type";
        focus_editor_area();
        String typed = RANDOM_ITEM(TYPED_TEXTS);
        const ModelState *state_before = model_state();
        bool is_run = state_before->is_typed && state_before->view_undo_group == active_view()->undo_group;
        uint64_t start_offset = model.selection_start_offset;
        uint64_t removed_size = model.selection_end_offset - start_offset;
        type_text(typed);
        ModelDocument *document = &model.documents[model.document_index];
        bool is_same_run = is_run && active_view()->undo_group == state_before->view_undo_group;
        ModelState *state =
            is_same_run && document->state_index != document->saved_state_index ? model_state() : model_push_state();
        state_replace(state, start_offset, removed_size, typed.data, typed.size);
        state->is_typed = true;
        state->view_undo_group = active_view()->undo_group;
        model.has_selected_match = false;
        // The caret ends behind what was typed, or behind a combining mark that follows it there.
        is_selection_known = false;
    } else if (choice < 88) {
        last_step = "undo or redo";
        focus_editor_area();
        ModelDocument *document = &model.documents[model.document_index];
        if (random_below(3) != 0) {
            press_key(Key::Z, MODIFIER_COMMAND);
            if (document->state_index > 0) {
                document->state_index -= 1;
                model.has_selected_match = false;
            }
        } else {
            press_key(Key::Z, MODIFIER_SHIFT | MODIFIER_COMMAND);
            if (document->state_index + 1 < document->state_count) {
                document->state_index += 1;
                model.has_selected_match = false;
            }
        }
        is_selection_known = false;
    } else if (choice < 92) {
        last_step = "move the caret";
        focus_editor_area();
        static const Key keys[] = {Key::Left, Key::Right, Key::Up, Key::Down, Key::Home};
        press_key(keys[random_below(5)], random_below(2) == 0 ? MODIFIER_SHIFT : 0);
        is_selection_known = false;
    } else if (choice < 95) {
        last_step = "another tab";
        press_key(Key::Tab, MODIFIER_CONTROL);
        model.document_index = (model.document_index + 1) % MODEL_DOCUMENT_COUNT;
        model.has_selected_match = false;
        is_selection_known = false;
        wait_until_idle();
        const Selection *selection = main_selection();
        model.selection_start_offset = minimum(selection->anchor_offset, selection->caret_offset);
        model.selection_end_offset = maximum(selection->anchor_offset, selection->caret_offset);
    } else if (choice < 98) {
        last_step = "close or open";
        if (strip()->is_open && is_strip_focused()) {
            press_key(Key::Escape, 0);
            CHECK(!strip()->is_open && app.focus == Focus::EditorArea);
        } else {
            open_strip(random_below(2) == 0);
        }
    } else if (choice < 99) {
        last_step = "save";
        save_document();
    } else {
        last_step = "reload";
        save_document();
        wait_until_idle();
        reload_with_new_text();
        is_selection_known = false;
    }
    compare_with_model(is_selection_known);
}

// Two documents of random text in two tabs, the first of which is active.
static void begin_session(uint64_t seed) {
    static ModelState states[MODEL_DOCUMENT_COUNT][MODEL_STATE_CAPACITY];
    session_seed = seed;
    random_state = seed * 0x9E3779B97F4A7C15ull + 1;
    model = {};
    for (uint32_t index = 0; index < MODEL_DOCUMENT_COUNT; index += 1) {
        model.documents[index].states = states[index];
        model.documents[index].state_count = 1;
        random_text(&states[index][0]);
        states[index][0].is_typed = false;
        model_paths[index] = test_path(&files, index == 0 ? "first.txt" : "second.txt");
        CHECK(test_file_write(model_paths[index], {states[index][0].bytes, states[index][0].size}));
    }
    app_begin(1600, 900, 1.0f, model_paths, MODEL_DOCUMENT_COUNT);
    CHECK(active_document() != INVALID_INDEX && active_entry()->is_loaded);
    // The tab that is active shows the file given last.
    model.document_index = MODEL_DOCUMENT_COUNT - 1;
    tab_indices[model.document_index] = app_active_tab(&app);
    press_key(Key::Tab, MODIFIER_CONTROL);
    wait_until_idle();
    model.document_index = 0;
    tab_indices[0] = app_active_tab(&app);
    CHECK(tab_indices[0] != tab_indices[1]);
    CHECK(active_file_is("first.txt"));
    step_number = 0;
    last_step = "start";
    compare_with_model(true);
}

static bool message_is_count(const char *before, uint32_t count, const char *after) {
    uint8_t bytes[128];
    StringBuilder text = {bytes, 0, sizeof(bytes), false};
    string_builder_append(&text, string_from_c_string(before));
    string_builder_append_uint64(&text, count);
    string_builder_append(&text, string_from_c_string(count == 1 ? " match" : " matches"));
    string_builder_append(&text, string_from_c_string(after));
    string_builder_append_byte(&text, 0);
    return message_is((const char *)bytes);
}

// Replace alls of random texts with random patterns, replacements and options: each replaces
// what the model replaces and says how many, marks the document as unsaved, is taken back by one
// undo and brought again by one redo.
static void test_replace_alls(uint64_t seed, uint32_t round_count) {
    begin_session(seed);
    for (step_number = 1; step_number <= round_count && test_failure_count == 0; step_number += 1) {
        last_step = "another text";
        reload_with_new_text();
        compare_with_model(false);

        last_step = "pattern, replacement and options";
        focus_field(FindStripField::Replacement);
        String replacement = RANDOM_ITEM(REPLACEMENTS);
        set_field_text(replacement);
        memcpy(model.replacement, replacement.data, replacement.size);
        model.replacement_size = replacement.size;
        focus_field(FindStripField::Pattern);
        String pattern = RANDOM_ITEM(PATTERNS);
        while (pattern.size == 0) pattern = RANDOM_ITEM(PATTERNS);
        set_field_text(pattern);
        memcpy(model.pattern, pattern.data, pattern.size);
        model.pattern_size = pattern.size;
        wait_until_idle();
        model_search_first();
        for (uint32_t option = 0; option < 2; option += 1) {
            if (random_below(3) != 0) continue;
            press_item(ui_id(string_from_c_string(option == 0 ? "find match case" : "find whole word"), 0),
                       PointerButton::Left);
            if (option == 0) model.is_case_sensitive = !model.is_case_sensitive;
            if (option == 1) model.is_whole_word = !model.is_whole_word;
            wait_until_idle();
            model_search_first();
        }
        compare_with_model(true);

        last_step = "replace all";
        CHECK(is_strip_focused() && !app_document_is_unsaved(&app, active_document()));
        uint64_t state_id = active_entry()->document.state_id;
        uint64_t record_count = active_entry()->document.undo_records.count;
        press_key(Key::Return, MODIFIER_OPTION | MODIFIER_COMMAND);
        uint32_t count = model_replace_all();
        compare_with_model(count == 0);
        if (count == 0) {
            CHECK(message_is("the document has no match: nothing was replaced"));
            CHECK(active_entry()->document.state_id == state_id &&
                  active_entry()->document.undo_records.count == record_count);
            continue;
        }
        CHECK(message_is_count("replaced ", count, "") && app_document_is_unsaved(&app, active_document()));
        uint64_t replaced_state_id = active_entry()->document.state_id;

        last_step = "one undo";
        focus_editor_area();
        press_key(Key::Z, MODIFIER_COMMAND);
        model.documents[model.document_index].state_index -= 1;
        model.has_selected_match = false;
        compare_with_model(false);
        CHECK(active_entry()->document.state_id == state_id && !app_document_is_unsaved(&app, active_document()));
        CHECK(active_entry()->document.applied_undo_record_count == record_count);

        last_step = "one redo";
        press_key(Key::Z, MODIFIER_SHIFT | MODIFIER_COMMAND);
        model.documents[model.document_index].state_index += 1;
        compare_with_model(false);
        CHECK(active_entry()->document.state_id == replaced_state_id);
        CHECK(active_entry()->document.applied_undo_record_count == active_entry()->document.undo_records.count);

        // Back to the text of the file, which the next round replaces by another.
        last_step = "undo again";
        press_key(Key::Z, MODIFIER_COMMAND);
        model.documents[model.document_index].state_index -= 1;
        compare_with_model(false);
    }
    app_end();
}

static void test_session(uint64_t seed, uint32_t step_count) {
    begin_session(seed);
    for (step_number = 1; step_number <= step_count; step_number += 1) {
        uint64_t failure_count = test_failure_count;
        run_step();
        if (getenv("CX_FIND_STRIP_SESSION_TRACE") != nullptr) {
            fprintf(stderr, "%u %s: selection [%llu, %llu), match %d at %llu, pattern \"%.*s\", open %d, focus %d\n",
                    step_number, last_step, (unsigned long long)model.selection_start_offset,
                    (unsigned long long)model.selection_end_offset, model.has_selected_match,
                    (unsigned long long)model.selected_match_offset, (int)model.pattern_size, (const char *)model.pattern,
                    strip()->is_open, (int)app.focus);
        }
        if (test_failure_count != failure_count) break;
    }
    app_end();
}

int main() {
    app_tests_begin();
    if (!find_tests_begin()) return 1;
    // The change of a file is reported by the test itself (reload_with_new_text).
    platform_test_silence_watches(true);
    bool is_full = getenv("CX_MEASURE_FULL") != nullptr;
    const char *first_seed_text = getenv("CX_FIND_STRIP_SESSION_SEED");
    uint64_t first_seed = first_seed_text != nullptr ? strtoull(first_seed_text, nullptr, 10) : 1;
    uint32_t session_count = is_full ? 300 : 12;
    if (memory_is_guarded()) session_count = 4;
    for (uint32_t index = 0; index < session_count; index += 1) test_session(first_seed + index, 120);
    uint32_t round_count = memory_is_guarded() ? 100 : 1000;
    test_replace_alls(first_seed + 1000, round_count);
    test_files_end(&files);
    return test_finish("app_find_strip_session_model");
}
