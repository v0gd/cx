#pragma once

// The harness of the tests of the contract in view.h: a document, a view on it and a second view, a layout
// with hunks, and what holds after every call. Nothing here knows how the view is implemented: the
// cluster boundaries come from a walk over the rows of the layout without soft wrap, the rows from a
// walk over the layout as it is.

#include <cstdio>
#include <cstdlib>

#include "base/string.h"
#include "test.h"
#include "text/unicode.h"
#include "view/view.h"

constexpr uint64_t HARNESS_TEXT_LIMIT = 1ull << 24;
constexpr uint64_t HARNESS_ROW_LIMIT = 1ull << 22;

struct Harness {
    Arena arena;
    Document document;
    Document base_document;
    Array<DiffHunk> hunks;
    uint64_t hunks_change_sequence;
    Layout layout;
    ViewOptions options;
    View view;
    View other_view;
    Array<uint8_t> text;          // for building texts
    Array<uint64_t> boundaries;   // every offset a caret may stand at, ascending
    Array<Row> rows;              // every row of the layout, in order
    uint64_t seed;
    uint64_t step;
    const char *action;
};

inline uint64_t random_below(uint64_t *state, uint64_t limit) {
    return random_next(state) % limit;
}

inline void harness_create(Harness *harness) {
    *harness = {};
    harness->arena = arena_create(HARNESS_TEXT_LIMIT * 8);
    harness->hunks = array_create<DiffHunk>(1 << 16);
    harness->text = array_create<uint8_t>(HARNESS_TEXT_LIMIT);
    harness->boundaries = array_create<uint64_t>(HARNESS_TEXT_LIMIT + 1);
    harness->rows = array_create<Row>(HARNESS_ROW_LIMIT);
}

inline void harness_close(Harness *harness) {
    view_destroy(&harness->view);
    view_destroy(&harness->other_view);
    document_destroy(&harness->document);
    document_destroy(&harness->base_document);
    array_clear(&harness->hunks);
    arena_rewind(&harness->arena, 0);
}

inline void harness_destroy(Harness *harness) {
    harness_close(harness);
    arena_destroy(&harness->arena);
    array_destroy(&harness->hunks);
    array_destroy(&harness->text);
    array_destroy(&harness->boundaries);
    array_destroy(&harness->rows);
}

inline String harness_copy(Harness *harness, String text) {
    uint8_t *bytes = arena_allocate(&harness->arena, text.size, 1);
    ASSERT(bytes != nullptr);
    if (text.size > 0) memcpy(bytes, text.data, text.size);
    return {bytes, text.size};
}

inline void harness_open(Harness *harness, String text) {
    harness_close(harness);
    ASSERT(document_create(&harness->document, harness_copy(harness, text), 0, nullptr));
    view_create(&harness->view);
    view_create(&harness->other_view);
    harness->layout = {};
    harness->layout.document = &harness->document;
    harness->layout.tab_width = 4;
    harness->options = {};
    harness->options.indent_width = 4;
    harness->options.should_indent_with_spaces = true;
    harness->options.line_terminator = string_literal("\n");
    harness->options.line_comment_prefix = string_literal("//");
    harness->options.indent_increasing_characters = string_literal("{[(");
    harness->hunks_change_sequence = harness->document.change_sequence;
}

inline void harness_open_c_string(Harness *harness, const char *text) {
    harness_open(harness, string_from_c_string(text));
}

// Keeps the hunks inside the document, as the Layout demands of its caller.
inline void harness_follow_hunks(Harness *harness) {
    const DocumentChange *changes = nullptr;
    uint64_t change_count = 0;
    if (harness->layout.base_document == nullptr) {
        array_clear(&harness->hunks);
    } else if (document_changes_since(&harness->document, harness->hunks_change_sequence, &changes, &change_count)) {
        for (uint64_t index = 0; index < change_count; index += 1) {
            if (!diff_hunks_apply_change(&harness->hunks, changes[index].first_line, changes[index].removed_newline_count,
                                         changes[index].inserted_newline_count)) {
                array_clear(&harness->hunks);
                break;
            }
        }
    } else {
        array_clear(&harness->hunks);
    }
    harness->hunks_change_sequence = harness->document.change_sequence;
    harness->layout.hunks = harness->hunks.items;
    harness->layout.hunk_count = (uint32_t)harness->hunks.count;
}

inline void text_append(Array<uint8_t> *text, const char *bytes) {
    uint64_t size = strlen(bytes);
    uint8_t *appended = array_append(text, size);
    ASSERT(appended != nullptr);
    memcpy(appended, bytes, size);
}

// Clusters of every class and kind, line terminators of every form, and now and then a run that
// brings a line near or over a segment boundary.
inline void text_append_random(Array<uint8_t> *text, uint64_t *state, uint64_t atom_count, bool has_long_lines) {
    static const char *const atoms[] = {
        "a",
        "word",
        "_x1",
        " ",
        "  ",
        "\t",
        ".",
        "+=",
        "(",
        "{",
        "//",
        "\n",
        "\n",
        "\n",
        "\r\n",
        "\r",
        "\xE6\xBC\xA2",                          // a wide cluster
        "\xE6\xBC\xA2\xE5\xAD\x97",              // two of them
        "e\xCC\x81",                             // a letter and a combining mark
        "\xCC\x81",                              // a combining mark alone
        "\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x92\xBB",   // an emoji joined to another
        "\xF0\x9F\x87\xA8\xF0\x9F\x87\xAD",      // a pair of regional indicators
        "\xE2\x80\x8D",                          // a joiner alone
        "\xC2\x85",                              // a C1 control
        "\x01",
        "\xFF",
        "\xE6\xBC",            // a control code and invalid bytes
        "\xE2\x80\x8B",                          // an invisible code point
        "\xC3\xA9",
        "\xD7\xA9",
        "\xE0\xA4\x95\xE0\xA5\x8D\xE0\xA4\xB7",
    };
    constexpr uint64_t ATOM_COUNT = sizeof(atoms) / sizeof(atoms[0]);
    for (uint64_t index = 0; index < atom_count; index += 1) {
        if (has_long_lines && random_below(state, 400) == 0) {
            uint64_t size = SEGMENT_STRIDE - 40 + random_below(state, 80);
            if (random_below(state, 3) == 0) size += SEGMENT_STRIDE + random_below(state, SEGMENT_STRIDE);
            uint64_t end = text->count + size;
            while (text->count < end) {
                const char *atom = atoms[random_below(state, ATOM_COUNT)];
                if (atom[0] != '\n' && !(atom[0] == '\r' && atom[1] == '\n')) text_append(text, atom);
            }
        }
        text_append(text, atoms[random_below(state, ATOM_COUNT)]);
    }
}

inline void harness_open_random(Harness *harness, uint64_t *state, uint64_t atom_limit, bool has_long_lines) {
    array_clear(&harness->text);
    uint64_t kind = random_below(state, 16);
    uint64_t atom_count = kind == 0 ? 0 : (kind == 1 ? 1 : random_below(state, atom_limit));
    text_append_random(&harness->text, state, atom_count, has_long_lines);
    harness_open(harness, {harness->text.items, harness->text.count});
}

// A base document and hunks that lie inside both documents.
inline void harness_create_random_base(Harness *harness, uint64_t *state) {
    document_destroy(&harness->base_document);
    uint64_t line_count = document_line_count(&harness->document);
    uint64_t document_line = 0;
    uint64_t base_line = 0;
    array_clear(&harness->hunks);
    for (;;) {
        uint64_t equal_line_count = random_below(state, 5) + (harness->hunks.count > 0 ? 1 : 0);
        if (document_line + equal_line_count > line_count) break;
        document_line += equal_line_count;
        base_line += equal_line_count;
        DiffHunk hunk = {};
        hunk.base_first_line = base_line;
        hunk.base_line_count = random_below(state, 5);
        hunk.document_first_line = document_line;
        hunk.document_line_count = minimum(random_below(state, 3), line_count - document_line);
        if (hunk.base_line_count == 0 && hunk.document_line_count == 0) hunk.base_line_count = 1;
        *array_append(&harness->hunks) = hunk;
        document_line += hunk.document_line_count;
        base_line += hunk.base_line_count;
    }
    base_line += line_count - document_line;
    array_clear(&harness->text);
    for (uint64_t line = 0; line < base_line; line += 1) {
        if (line > 0) text_append(&harness->text, "\n");
        uint64_t size = random_below(state, 30);
        if (random_below(state, 20) == 0) size += SEGMENT_STRIDE;
        for (uint64_t index = 0; index < size; index += 1) text_append(&harness->text, index % 7 == 6 ? " " : "g");
    }
    ASSERT(document_create(&harness->base_document, harness_copy(harness, {harness->text.items, harness->text.count}), 0,
                           nullptr));
    harness->layout.base_document = &harness->base_document;
    harness->layout.hunks = harness->hunks.items;
    harness->layout.hunk_count = (uint32_t)harness->hunks.count;
    harness->hunks_change_sequence = harness->document.change_sequence;
}

inline void harness_set_random_layout(Harness *harness, uint64_t *state) {
    static const uint32_t wrap_cell_counts[] = {0, 0, 1, 5, 16, 17, 23, 40, 200};
    static const uint32_t tab_widths[] = {0, 1, 3, 4, 8, 2000};
    harness->layout.wrap_cell_count = wrap_cell_counts[random_below(state, 9)];
    harness->layout.tab_width = tab_widths[random_below(state, 6)];
    harness->layout.should_show_ghost_rows = random_below(state, 3) != 0;
}

// The document bytes, in harness->text.
inline String harness_read_document(Harness *harness) {
    array_clear(&harness->text);
    uint8_t *bytes = array_append(&harness->text, harness->document.size);
    ASSERT(bytes != nullptr || harness->document.size == 0);
    if (harness->document.size > 0) document_read(&harness->document, 0, harness->document.size, bytes);
    return {harness->text.items, harness->text.count};
}

// The rows of the layout and the offsets a caret may stand at: the cluster boundaries of every
// segment, which is a row when soft wrap is off.
inline void harness_list_rows(Harness *harness) {
    array_clear(&harness->rows);
    RowIterator iterator;
    row_iterator_set(&iterator, &harness->layout, {0, 0, 0, harness->layout.base_document != nullptr});
    while (row_iterator_previous(&iterator)) {}
    do {
        *array_append(&harness->rows) = iterator.row;
    } while (row_iterator_next(&iterator));

    array_clear(&harness->boundaries);
    Layout segments = {};
    segments.document = &harness->document;
    segments.tab_width = 4;
    row_iterator_set(&iterator, &segments, {0, 0, 0, false});
    static uint8_t buffer[SEGMENT_SIZE_LIMIT];
    do {
        String text = layout_row_text(&segments, &iterator.row, buffer);
        uint64_t offset = 0;
        for (;;) {
            uint64_t boundary = iterator.row.start_offset + offset;
            if (harness->boundaries.count == 0 || harness->boundaries.items[harness->boundaries.count - 1] != boundary) {
                *array_append(&harness->boundaries) = boundary;
            }
            if (offset >= text.size) break;
            offset += cluster_next(text.data + offset, text.size - offset).size;
        }
    } while (row_iterator_next(&iterator));
}

inline bool harness_is_boundary(const Harness *harness, uint64_t offset) {
    uint64_t low = 0;
    uint64_t high = harness->boundaries.count;
    while (low < high) {
        uint64_t middle = low + (high - low) / 2;
        if (harness->boundaries.items[middle] < offset) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return low < harness->boundaries.count && harness->boundaries.items[low] == offset;
}

inline bool row_positions_equal(RowPosition a, RowPosition b) {
    return a.line == b.line && a.segment == b.segment && a.row == b.row && a.is_ghost == b.is_ghost;
}

inline uint64_t harness_row_index(const Harness *harness, RowPosition position) {
    for (uint64_t index = 0; index < harness->rows.count; index += 1) {
        if (row_positions_equal(harness->rows.items[index].position, position)) return index;
    }
    return INVALID_OFFSET;
}

inline void harness_report(const Harness *harness, const char *what) {
    printf("  seed %llu step %llu after %s: %s\n", (unsigned long long)harness->seed, (unsigned long long)harness->step,
           harness->action != nullptr ? harness->action : "?", what);
}

// What holds for a view after any call. `view` has followed the document; harness_list_rows ran.
inline bool harness_check_view(Harness *harness, const View *view) {
    uint64_t failure_count = test_failure_count;
    CHECK(view->selections.count >= 1 && view->selections.count <= VIEW_SELECTION_LIMIT);
    CHECK(view->main_selection_index < view->selections.count);
    CHECK(view->scratch.used_size == 0);
    uint64_t previous_end_offset = 0;
    for (uint64_t index = 0; index < view->selections.count; index += 1) {
        const Selection *selection = &view->selections.items[index];
        uint64_t start_offset = minimum(selection->anchor_offset, selection->caret_offset);
        uint64_t end_offset = maximum(selection->anchor_offset, selection->caret_offset);
        CHECK(index == 0 || start_offset > previous_end_offset);
        CHECK(end_offset <= harness->document.size);
        CHECK(harness_is_boundary(harness, start_offset));
        CHECK(harness_is_boundary(harness, end_offset));
        previous_end_offset = end_offset;
    }
    CHECK(harness_is_boundary(harness, view->pointer_anchor_start_offset));
    CHECK(harness_is_boundary(harness, view->pointer_anchor_end_offset));
    CHECK(view->pointer_anchor_start_offset <= view->pointer_anchor_end_offset);
    CHECK(view->scroll.top_offset <= harness->document.size);
    CHECK(view->scroll.top_row_fraction >= 0.0f && view->scroll.top_row_fraction < 1.0f);
    CHECK(view->scroll.first_cell >= 0.0f && view->scroll.first_cell <= (float)VIEW_FIRST_CELL_LIMIT);
    RowPosition top = view_top_row(view, &harness->layout);
    CHECK(harness_row_index(harness, top) != INVALID_OFFSET);
    uint64_t previous_group = 0;
    for (uint64_t index = 0; index < view->undo_records.count; index += 1) {
        const ViewUndoRecord *record = &view->undo_records.items[index];
        CHECK(index == 0 || record->undo_group > previous_group);
        CHECK((uint64_t)record->first_selection + record->selection_count + record->selection_count_after <=
              view->undo_selections.count);
        previous_group = record->undo_group;
    }
    if (test_failure_count != failure_count) harness_report(harness, "the view is not as it must be");
    return test_failure_count == failure_count;
}
