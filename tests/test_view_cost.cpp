// What the calls of the view cost on the worst documents there are: every command at every kind of
// selections in every kind of text, against the limit view.h states. Times are processor time of
// this thread, so that a busy machine does not change them. CX_TEST_MEASURE=1 runs the whole table
// and prints every call of 2 ms or more and every call that is Refused; CX_TEST_TEXT_KIND=<index>
// runs one kind of text.

#include <cstdio>
#include <cstdlib>
#include <time.h>

#include "base/string.h"
#include "test.h"
#include "view/view.h"

#if defined(__OPTIMIZE__)
constexpr bool IS_OPTIMIZED_BUILD = true;
#else
constexpr bool IS_OPTIMIZED_BUILD = false;
#endif

// What view.h promises for one call, and how far above it a call may be measured before a CHECK
// fails: an order of magnitude, which no other load on the machine explains.
constexpr double COMMAND_MILLISECOND_LIMIT = 20.0;
constexpr double FAILURE_FACTOR = 10.0;

static uint64_t thread_time_nanoseconds() {
    return clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
}

static double milliseconds_since(uint64_t start_nanoseconds) {
    return (double)(thread_time_nanoseconds() - start_nanoseconds) / 1e6;
}

struct TextKind {
    const char *name;
    const char *unit;      // repeated to fill the text
    bool is_one_line;      // otherwise the unit ends its lines itself
};

static const TextKind TEXT_KINDS[] = {
    {"lines of source code", "    result = compute(index, offset);   \n", false},
    {"empty lines", "\n", false},
    {"a long and a short line in turns", nullptr, false},
    {"one line of clusters of every kind", "a\xCC\x81\xE4\xB8\xAD wor_d\t\xF0\x9F\x91\x8D\x01x, \xCE\xB1\xCE\xB2 (y) ",
     true},
    {"one line of letters", "x", true},
    {"one line of spaces", " ", true},
    {"one line of tab characters", "\t", true},
    {"one line of wide clusters", "\xE4\xB8\xAD", true},
    {"one line of invalid bytes", "\xFF", true},
    {"one line of control codes", "\x01", true},
    {"one line of combining marks", "\xCC\x81", true},
    {"one line of regional indicators", "\xF0\x9F\x87\xA6", true},
    {"one line of joined pictographs", "\xF0\x9F\x91\xA9\xE2\x80\x8D", true},
};
constexpr uint32_t TEXT_KIND_COUNT = sizeof(TEXT_KINDS) / sizeof(TEXT_KINDS[0]);
constexpr uint32_t TEXT_KIND_LONG_AND_SHORT = 2;

struct SelectionKind {
    const char *name;
    uint64_t stride;   // bytes from one selection to the next
    uint64_t size;
};

static const SelectionKind SELECTION_KINDS[] = {
    {"carets, a segment each", SEGMENT_SIZE_LIMIT + 809, 0},
    {"carets side by side", 8, 0},
    {"selections, a segment each", SEGMENT_SIZE_LIMIT + 809, 40},
    {"selections of 3 segments", 3 * SEGMENT_SIZE_LIMIT + 811, 3 * SEGMENT_SIZE_LIMIT},
};
constexpr uint32_t SELECTION_KIND_COUNT = sizeof(SELECTION_KINDS) / sizeof(SELECTION_KINDS[0]);

static const char *const CALL_NAMES[] = {
    "MoveLeft",
    "MoveRight",
    "MoveWordLeft",
    "MoveWordRight",
    "MoveUp",
    "MoveDown",
    "MovePageUp",
    "MovePageDown",
    "MoveRowStart",
    "MoveRowEnd",
    "MoveLineStart",
    "MoveLineEnd",
    "MoveDocumentStart",
    "MoveDocumentEnd",
    "SelectAll",
    "SelectLines",
    "SelectWord",
    "AddCaretAbove",
    "AddCaretBelow",
    "KeepMainSelection",
    "DeleteLeft",
    "DeleteRight",
    "DeleteWordLeft",
    "DeleteWordRight",
    "DeleteToRowStart",
    "DeleteToLineEnd",
    "InsertLineTerminator",
    "Indent",
    "Outdent",
    "ToggleLineComment",
    "MoveLinesUp",
    "MoveLinesDown",
    "DuplicateLines",
    "Undo",
    "Redo",
    "MovePageUp of 4096 rows",
    "MovePageDown of 4096 rows",
    "extending MoveUp",
    "view_insert_text",
    "view_paste_text",
    "view_copy_text",
    "view_press_pointer",
    "view_press_pointer twice",
    "view_move_pointer",
    "view_scroll_to_caret",
    "view_scroll_by",
    "view_scroll_to_fraction",
    "view_top_row",
    "view_select_range",
    "view_add_selection",
    "view_follow_document",
};
constexpr uint32_t CALL_COUNT = sizeof(CALL_NAMES) / sizeof(CALL_NAMES[0]);
constexpr uint32_t FIRST_OTHER_CALL = (uint32_t)ViewCommand::Count;
static_assert(CALL_COUNT == FIRST_OTHER_CALL + 16);

struct Fixture {
    Arena arena;
    uint8_t *text;
    uint64_t text_capacity;
    Document document;
    View view;
    View probe_view;
    Layout layout;
    ViewOptions options;
    Selection *saved_selections;
    uint64_t saved_count;
    uint32_t saved_main_index;
    DocumentEdit *edits;
    double slowest_milliseconds;
    double slowest_undo_milliseconds;
    char slowest_what[256];
    uint64_t call_count;
    uint64_t refused_count;
    uint64_t dropped_selection_count;
    uint64_t selection_limit;
    bool has_all_wraps;
    bool has_one_wrap;
};

static uint64_t fixture_fill_text(Fixture *fixture, uint32_t text_kind, uint64_t size) {
    const TextKind *kind = &TEXT_KINDS[text_kind];
    uint8_t *text = fixture->text;
    uint64_t filled_size = 0;
    if (kind->is_one_line) {
        memcpy(text, "    first {\n", 12);
        filled_size = 12;
    }
    if (text_kind == TEXT_KIND_LONG_AND_SHORT) {
        const char *unit = TEXT_KINDS[3].unit;
        uint64_t unit_size = strlen(unit);
        while (filled_size < size) {
            for (uint64_t line_size = 0; line_size + unit_size < SEGMENT_STRIDE - 4; line_size += unit_size) {
                memcpy(text + filled_size, unit, unit_size);
                filled_size += unit_size;
            }
            memcpy(text + filled_size, "\nab\n", 4);
            filled_size += 4;
        }
        return filled_size;
    }
    uint64_t unit_size = strlen(kind->unit);
    while (filled_size < size) {
        memcpy(text + filled_size, kind->unit, unit_size);
        filled_size += unit_size;
    }
    if (kind->is_one_line) {
        memcpy(text + filled_size, "\n    last\n", 10);
        filled_size += 10;
    }
    return filled_size;
}

static void fixture_open(Fixture *fixture, uint32_t text_kind, uint64_t size) {
    view_destroy(&fixture->view);
    view_destroy(&fixture->probe_view);
    document_destroy(&fixture->document);
    uint64_t filled_size = fixture_fill_text(fixture, text_kind, size);
    ASSERT(document_create(&fixture->document, {fixture->text, filled_size}, 0, nullptr));
    view_create(&fixture->view);
    view_create(&fixture->probe_view);
    fixture->layout = {};
    fixture->layout.document = &fixture->document;
    fixture->layout.tab_width = 4;
    fixture->options = {};
    fixture->options.indent_width = 4;
    fixture->options.should_indent_with_spaces = true;
    fixture->options.line_terminator = string_literal("\n");
    fixture->options.line_comment_prefix = string_literal("//");
    fixture->options.indent_increasing_characters = string_literal("{[(");
}

// Up to fixture->selection_limit selections of one kind from the middle of the first quarter of
// the document on. The view moves them to cluster boundaries itself, which joins some of them.
static void fixture_select(Fixture *fixture, uint32_t selection_kind) {
    const SelectionKind *kind = &SELECTION_KINDS[selection_kind];
    View *view = &fixture->view;
    const Document *document = &fixture->document;
    uint64_t first_offset = document->size / 8;
    for (uint64_t index = 0; index < fixture->selection_limit; index += 1) {
        uint64_t offset = first_offset + index * kind->stride;
        if (offset + kind->size + 16 > document->size) break;
        // A caret has to be given at a cluster boundary, or it becomes a selection of its cluster:
        // a range that is given to a view starts at the boundary at or before its start.
        view_select_range(&fixture->probe_view, document, offset, offset);
        if (kind->size == 0) offset = fixture->probe_view.selections.items[0].anchor_offset;
        if (index == 0) {
            view_select_range(view, document, offset, offset + kind->size);
        } else if (view_add_selection(view, document, offset, offset + kind->size) != ViewResult::Ok) {
            break;
        }
    }
    view->main_selection_index = (uint32_t)(view->selections.count / 2);
    fixture->saved_count = view->selections.count;
    fixture->saved_main_index = view->main_selection_index;
    memcpy(fixture->saved_selections, view->selections.items, fixture->saved_count * sizeof(Selection));
}

static void fixture_restore_selections(Fixture *fixture) {
    View *view = &fixture->view;
    view->selections.count = 0;
    memcpy(array_append(&view->selections, fixture->saved_count), fixture->saved_selections,
           fixture->saved_count * sizeof(Selection));
    view->main_selection_index = fixture->saved_main_index;
}

// The processor time of one call from the saved selections, in milliseconds. A call that edited is
// undone, and the slowest step of that is noted.
static double fixture_measure_call(Fixture *fixture, uint32_t call, ViewResult *result) {
    View *view = &fixture->view;
    Document *document = &fixture->document;
    const Layout *layout = &fixture->layout;
    const ViewOptions *options = &fixture->options;
    fixture_restore_selections(fixture);
    view_begin_undo_group(view, document);
    uint64_t change_sequence = document->change_sequence;
    uint64_t middle_offset = fixture->saved_selections[fixture->saved_main_index].caret_offset;
    RowPosition middle_row = layout_row_at_offset(layout, middle_offset, false);
    uint32_t viewport_cell_count = layout->wrap_cell_count == 0 ? 100 : layout->wrap_cell_count;
    Arena *arena = &fixture->arena;
    uint64_t arena_used_size = arena->used_size;
    String copied = {};
    *result = ViewResult::Ok;
    if (call == FIRST_OTHER_CALL + 9 || call == FIRST_OTHER_CALL + 10) {
        view_press_pointer(view, document, layout, middle_row, 30.0f, 1, false, false);
    }
    if (call == FIRST_OTHER_CALL + 15) {
        // As many changes as one document_apply_edits call makes, spread over the selections.
        uint64_t first_offset = fixture->saved_selections[0].caret_offset;
        uint64_t stride = maximum<uint64_t>((document->size - first_offset - 64) / DOCUMENT_EDITS_PER_CALL_LIMIT, 4);
        uint64_t edit_count = 0;
        for (; edit_count < DOCUMENT_EDITS_PER_CALL_LIMIT; edit_count += 1) {
            uint64_t offset = first_offset + edit_count * stride;
            if (offset + 4 > document->size) break;
            fixture->edits[edit_count] = {offset, edit_count % 3 == 0 ? 2u : 0u, string_literal("+")};
        }
        ASSERT(document_apply_edits(document, fixture->edits, edit_count, view_begin_undo_group(view, document)));
    }
    uint64_t start_nanoseconds = thread_time_nanoseconds();
    if (call < FIRST_OTHER_CALL) {
        *result = view_execute_command(view, document, layout, options, (ViewCommand)call, false, 50);
    } else {
        switch (call - FIRST_OTHER_CALL) {
        case 0:
            *result = view_execute_command(view, document, layout, options, ViewCommand::MovePageUp, false, UINT32_MAX);
            break;
        case 1:
            *result = view_execute_command(view, document, layout, options, ViewCommand::MovePageDown, true, UINT32_MAX);
            break;
        case 2: *result = view_execute_command(view, document, layout, options, ViewCommand::MoveUp, true, 0); break;
        case 3: *result = view_insert_text(view, document, options, string_literal("x")); break;
        case 4: *result = view_paste_text(view, document, options, string_literal("y\r\nz"), arena); break;
        case 5: view_copy_text(view, document, options, arena, &copied); break;
        case 6: view_press_pointer(view, document, layout, middle_row, 1e9f, 1, false, true); break;
        case 7: view_press_pointer(view, document, layout, middle_row, 40.0f, 2, false, true); break;
        case 8: view_move_pointer(view, document, layout, middle_row, 1e9f); break;
        case 9: view_scroll_to_caret(view, layout, VIEW_ROW_COUNT_LIMIT, viewport_cell_count); break;
        case 10: view_scroll_by(view, layout, (float)VIEW_ROW_COUNT_LIMIT, 1e9f, UINT32_MAX, viewport_cell_count); break;
        case 11: view_scroll_to_fraction(view, layout, 0.9999, UINT32_MAX); break;
        case 12: view_top_row(view, layout); break;
        case 13: view_select_range(view, document, middle_offset + 1, UINT64_MAX); break;
        case 14: *result = view_add_selection(view, document, middle_offset + 1, middle_offset + 3); break;
        case 15: view_follow_document(view, document); break;
        default: break;
        }
    }
    double milliseconds = milliseconds_since(start_nanoseconds);
    arena_rewind(arena, arena_used_size);
    CHECK(view->scratch.used_size == 0);
    // Only a view that follows changes made elsewhere gives up selections: a command is Refused instead.
    if (call != FIRST_OTHER_CALL + 15) CHECK(view->dropped_selection_count == 0);
    fixture->dropped_selection_count += view->dropped_selection_count;
    view->dropped_selection_count = 0;
    if (*result == ViewResult::Refused) {
        // A call that was refused has changed nothing.
        CHECK(document->change_sequence == change_sequence);
        CHECK(view->selections.count == fixture->saved_count && view->main_selection_index == fixture->saved_main_index);
        CHECK(view->selections.count != fixture->saved_count ||
              memcmp(view->selections.items, fixture->saved_selections, fixture->saved_count * sizeof(Selection)) == 0);
    }
    if (document->change_sequence != change_sequence) {
        ViewResult undo_result = ViewResult::Unfinished;
        while (undo_result == ViewResult::Unfinished) {
            start_nanoseconds = thread_time_nanoseconds();
            undo_result = view_execute_command(view, document, layout, options, ViewCommand::Undo, false, 0);
            fixture->slowest_undo_milliseconds =
                maximum(fixture->slowest_undo_milliseconds, milliseconds_since(start_nanoseconds));
        }
        CHECK(undo_result == ViewResult::Ok);
    }
    return milliseconds;
}

static const uint32_t WRAP_CELL_COUNTS[] = {0, 100, 500};

// Every call at every kind of selections in one kind of text.
static void test_cost_in_text(Fixture *fixture, uint32_t text_kind, uint64_t size, bool should_print_all) {
    fixture_open(fixture, text_kind, size);
    for (uint32_t selection_kind = 0; selection_kind < SELECTION_KIND_COUNT; selection_kind += 1) {
        fixture->layout.wrap_cell_count = 0;
        fixture_select(fixture, selection_kind);
        for (uint32_t wrap_cell_count : WRAP_CELL_COUNTS) {
            if (wrap_cell_count == WRAP_CELL_COUNTS[2] && !fixture->has_all_wraps) continue;
            if (fixture->has_one_wrap && wrap_cell_count != WRAP_CELL_COUNTS[(text_kind + selection_kind) % 2]) continue;
            fixture->layout.wrap_cell_count = wrap_cell_count;
            double slowest_milliseconds = 0.0;
            uint32_t slowest_call = 0;
            for (uint32_t call = 0; call < CALL_COUNT; call += 1) {
                if (call == (uint32_t)ViewCommand::Undo || call == (uint32_t)ViewCommand::Redo) continue;
                ViewResult result = ViewResult::Ok;
                double milliseconds = fixture_measure_call(fixture, call, &result);
                fixture->call_count += 1;
                if (result == ViewResult::Refused) fixture->refused_count += 1;
                if (milliseconds > slowest_milliseconds) {
                    slowest_milliseconds = milliseconds;
                    slowest_call = call;
                }
                if (should_print_all && (milliseconds >= 2.0 || result == ViewResult::Refused)) {
                    printf("    %-34s wrap %3u, %5llu %-27s %-26s %9.3f ms%s\n", TEXT_KINDS[text_kind].name, wrap_cell_count,
                           (unsigned long long)fixture->saved_count, SELECTION_KINDS[selection_kind].name, CALL_NAMES[call],
                           milliseconds,
                           result == ViewResult::Refused ? " (Refused)"
                                                         : (result == ViewResult::NothingToDo ? " (NothingToDo)" : ""));
                }
                if (IS_OPTIMIZED_BUILD && !memory_is_guarded()) {
                    CHECK(milliseconds < COMMAND_MILLISECOND_LIMIT * FAILURE_FACTOR);
                }
            }
            if (slowest_milliseconds > fixture->slowest_milliseconds) {
                fixture->slowest_milliseconds = slowest_milliseconds;
                snprintf(fixture->slowest_what, sizeof(fixture->slowest_what), "%s in %s, wrap %u, %llu %s",
                         CALL_NAMES[slowest_call], TEXT_KINDS[text_kind].name, wrap_cell_count,
                         (unsigned long long)fixture->saved_count, SELECTION_KINDS[selection_kind].name);
            }
        }
    }
}

int main() {
    static Fixture fixture;
    bool is_full_size = IS_OPTIMIZED_BUILD && !memory_is_guarded();
    bool should_print_all = getenv("CX_TEST_MEASURE") != nullptr;
    // The whole table is for measuring; a test run leaves out the wider rows, and where the build
    // is slow, and no time is judged, most of the selections and every second cell of the table.
    fixture.has_all_wraps = should_print_all;
    fixture.has_one_wrap = !is_full_size && !should_print_all;
    fixture.selection_limit = is_full_size ? VIEW_SELECTION_LIMIT : (memory_is_guarded() ? 100 : 200);
    uint64_t size = is_full_size ? 100ull << 20 : (memory_is_guarded() ? 1ull << 18 : 2ull << 20);
    fixture.text_capacity = size + (1 << 16);
    fixture.arena = arena_create(fixture.text_capacity + (64ull << 20));
    fixture.text = arena_allocate(&fixture.arena, fixture.text_capacity, 1);
    fixture.saved_selections = arena_allocate_array<Selection>(&fixture.arena, VIEW_SELECTION_LIMIT);
    fixture.edits = arena_allocate_array<DocumentEdit>(&fixture.arena, DOCUMENT_EDITS_PER_CALL_LIMIT);
    ASSERT(fixture.text != nullptr && fixture.saved_selections != nullptr && fixture.edits != nullptr);
    const char *only = getenv("CX_TEST_TEXT_KIND");
    for (uint32_t text_kind = 0; text_kind < TEXT_KIND_COUNT; text_kind += 1) {
        if (only != nullptr && (uint32_t)atoi(only) != text_kind) continue;
        test_cost_in_text(&fixture, text_kind, text_kind < 2 ? minimum<uint64_t>(size, 8ull << 20) : size, should_print_all);
    }
    printf("  measured: %llu calls, %llu of them Refused, %llu selections given up by view_follow_document; the slowest: "
           "%s, %.3f ms; the slowest Undo step %.3f ms\n",
           (unsigned long long)fixture.call_count, (unsigned long long)fixture.refused_count,
           (unsigned long long)fixture.dropped_selection_count, fixture.slowest_what, fixture.slowest_milliseconds,
           fixture.slowest_undo_milliseconds);
    view_destroy(&fixture.view);
    view_destroy(&fixture.probe_view);
    document_destroy(&fixture.document);
    arena_destroy(&fixture.arena);
    return test_finish("view_cost");
}
