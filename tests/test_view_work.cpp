// The work the view shares between carets and the limit it puts on it (VIEW_WORK_LIMIT): many
// carets get what each of them gets alone, a command above the limit is Refused and changes
// nothing, and a view that cannot refuse gives up selections and says so.

#include <cstdio>
#include <cstdlib>

#include "base/string.h"
#include "test.h"
#include "view/view.h"

#ifdef NDEBUG
constexpr bool IS_OPTIMIZED_BUILD = true;
#else
constexpr bool IS_OPTIMIZED_BUILD = false;
#endif

constexpr uint64_t TEXT_CAPACITY = 4ull << 20;
constexpr uint32_t CARET_LIMIT = 400;

struct Range {
    uint64_t start_offset;
    uint64_t end_offset;
};

struct Fixture {
    Arena arena;
    uint8_t *text;
    uint64_t text_size;
    uint8_t *expected_text;
    uint8_t *read_text;
    Document document;
    View view;          // the one with many carets
    View single_view;   // the one that gets each of them alone
    Layout layout;
    ViewOptions options;
    uint64_t caret_offsets[CARET_LIMIT];
    uint32_t caret_count;
    Range expected[CARET_LIMIT];
    uint32_t expected_count;
    uint64_t random_state;
};

static uint64_t random_next(Fixture *fixture) {
    uint64_t state = fixture->random_state;
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    fixture->random_state = state;
    return state;
}

static uint64_t random_between(Fixture *fixture, uint64_t first, uint64_t last) {
    return first + random_next(fixture) % (last - first + 1);
}

static void text_append(Fixture *fixture, const char *bytes, uint64_t count) {
    uint64_t size = strlen(bytes);
    for (uint64_t index = 0; index < count && fixture->text_size + size < TEXT_CAPACITY; index += 1) {
        memcpy(fixture->text + fixture->text_size, bytes, size);
        fixture->text_size += size;
    }
}

// A run that is mostly short and sometimes longer than what the view looks back over before it
// walks a segment from its start, or longer than a segment.
static uint64_t random_run_size(Fixture *fixture, uint64_t short_limit) {
    uint64_t choice = random_next(fixture) % 100;
    if (choice < 80) return random_between(fixture, 1, short_limit);
    if (choice < 92) return random_between(fixture, 30, 120);
    if (choice < 99) return random_between(fixture, 250, 900);
    return random_between(fixture, 6000, 10000);
}

// Words, whitespace, punctuation and every kind of cluster whose start the bytes in front of it do
// not tell, in lines that are short or longer than a segment.
static void fixture_fill_text(Fixture *fixture, uint64_t size, uint32_t newline_percentage) {
    fixture->text_size = 0;
    while (fixture->text_size < size) {
        if (random_next(fixture) % 1000 < newline_percentage * 10) {
            text_append(fixture, random_next(fixture) % 4 == 0 ? "\r\n" : "\n", 1);
            continue;
        }
        switch (random_next(fixture) % 12) {
        case 0:
        case 1:
        case 2: text_append(fixture, "w", random_run_size(fixture, 12)); break;
        case 3:
        case 4: text_append(fixture, " ", random_run_size(fixture, 3)); break;
        case 5: text_append(fixture, random_next(fixture) % 2 == 0 ? "." : "(", random_run_size(fixture, 3)); break;
        case 6:
            text_append(fixture, "e", 1);
            text_append(fixture, "\xCC\x81", random_run_size(fixture, 3));
            break;
        case 7: text_append(fixture, "\xF0\x9F\x87\xA6", random_run_size(fixture, 6)); break;
        case 8:
            text_append(fixture, "\xF0\x9F\x91\xA9\xE2\x80\x8D", random_run_size(fixture, 4));
            text_append(fixture, "\xF0\x9F\x91\xA7", 1);
            break;
        case 9: text_append(fixture, "\xE4\xB8\xAD", random_run_size(fixture, 20)); break;
        case 10: text_append(fixture, "\t", random_between(fixture, 1, 3)); break;
        default: text_append(fixture, random_next(fixture) % 2 == 0 ? "\xFF" : "\x01", random_between(fixture, 1, 3)); break;
        }
    }
}

static void fixture_open(Fixture *fixture) {
    view_destroy(&fixture->view);
    view_destroy(&fixture->single_view);
    document_destroy(&fixture->document);
    ASSERT(document_create(&fixture->document, {fixture->text, fixture->text_size}, 0, nullptr));
    view_create(&fixture->view);
    view_create(&fixture->single_view);
    fixture->layout = {};
    fixture->layout.document = &fixture->document;
    fixture->layout.tab_width = 4;
    fixture->options = {};
    fixture->options.indent_width = 4;
    fixture->options.should_indent_with_spaces = true;
    fixture->options.line_terminator = string_literal("\n");
    fixture->options.line_comment_prefix = string_literal("//");
}

// The cluster boundary at or before an offset, from a view that has only this one offset to place:
// a range that is given to a view starts there.
static uint64_t boundary_at_or_before(Fixture *fixture, uint64_t offset) {
    view_select_range(&fixture->single_view, &fixture->document, offset, offset);
    return fixture->single_view.selections.items[0].anchor_offset;
}

// Gives the view a caret at each of the offsets, which are cluster boundaries.
static void fixture_place_carets(Fixture *fixture) {
    View *view = &fixture->view;
    const Document *document = &fixture->document;
    view_select_range(view, document, fixture->caret_offsets[0], fixture->caret_offsets[0]);
    for (uint32_t index = 1; index < fixture->caret_count; index += 1) {
        view_add_selection(view, document, fixture->caret_offsets[index], fixture->caret_offsets[index]);
    }
}

// Carets spread over the document, or side by side, or about a third of a segment apart.
static void fixture_choose_carets(Fixture *fixture, uint32_t caret_limit) {
    View *view = &fixture->view;
    const Document *document = &fixture->document;
    uint32_t wanted_count = (uint32_t)random_between(fixture, 2, caret_limit);
    uint32_t arrangement = (uint32_t)(random_next(fixture) % 3);
    uint64_t offset = arrangement == 0 ? 0 : random_between(fixture, 0, document->size / 2);
    view_select_range(view, document, offset, offset);
    for (uint32_t index = 1; index < wanted_count; index += 1) {
        if (arrangement == 0) offset += random_between(fixture, 1, 2 * document->size / wanted_count);
        if (arrangement == 1) offset += random_between(fixture, 1, 12);
        if (arrangement == 2) offset += random_between(fixture, SEGMENT_SIZE_LIMIT / 4, SEGMENT_SIZE_LIMIT / 2);
        if (offset > document->size) break;
        view_add_selection(view, document, offset, offset);
    }
    // An offset inside a cluster became a selection of that cluster: its end is a boundary.
    fixture->caret_count = (uint32_t)view->selections.count;
    for (uint32_t index = 0; index < fixture->caret_count; index += 1) {
        fixture->caret_offsets[index] = view->selections.items[index].caret_offset;
    }
    fixture_place_carets(fixture);
}

static void expected_add(Fixture *fixture, uint64_t start_offset, uint64_t end_offset) {
    fixture->expected[fixture->expected_count] = {start_offset, end_offset};
    fixture->expected_count += 1;
}

// Orders the expected ranges and joins the ones that overlap or touch, as the view joins selections.
static void expected_join(Fixture *fixture) {
    Range *ranges = fixture->expected;
    for (uint32_t index = 1; index < fixture->expected_count; index += 1) {
        Range range = ranges[index];
        uint32_t place = index;
        for (; place > 0 && ranges[place - 1].start_offset > range.start_offset; place -= 1)
            ranges[place] = ranges[place - 1];
        ranges[place] = range;
    }
    uint32_t joined_count = 0;
    for (uint32_t index = 0; index < fixture->expected_count; index += 1) {
        if (joined_count > 0 && ranges[index].start_offset <= ranges[joined_count - 1].end_offset) {
            ranges[joined_count - 1].end_offset = maximum(ranges[joined_count - 1].end_offset, ranges[index].end_offset);
        } else {
            ranges[joined_count] = ranges[index];
            joined_count += 1;
        }
    }
    fixture->expected_count = joined_count;
}

static void fixture_undo(Fixture *fixture, View *view) {
    ViewResult result = ViewResult::Unfinished;
    while (result == ViewResult::Unfinished) {
        result =
            view_execute_command(view, &fixture->document, &fixture->layout, &fixture->options, ViewCommand::Undo, false, 0);
    }
    CHECK(result == ViewResult::Ok);
}

static void report(const Fixture *fixture, uint64_t seed, ViewCommand command, bool should_extend_selection) {
    printf("  seed %llu, wrap %u, %u carets from offset %llu, command %u%s\n", (unsigned long long)seed,
           fixture->layout.wrap_cell_count, fixture->caret_count, (unsigned long long)fixture->caret_offsets[0],
           (uint32_t)command, should_extend_selection ? ", extending" : "");
}

// A command that changes only selections: the selections of all carets together are the selections
// each caret gets alone, joined.
static void check_selections_together_and_alone(Fixture *fixture, uint64_t seed, ViewCommand command,
                                                bool should_extend_selection) {
    Document *document = &fixture->document;
    const Layout *layout = &fixture->layout;
    View *single_view = &fixture->single_view;
    fixture->expected_count = 0;
    for (uint32_t index = 0; index < fixture->caret_count; index += 1) {
        view_select_range(single_view, document, fixture->caret_offsets[index], fixture->caret_offsets[index]);
        view_execute_command(single_view, document, layout, &fixture->options, command, should_extend_selection, 7);
        const Selection *selection = &single_view->selections.items[0];
        expected_add(fixture, minimum(selection->anchor_offset, selection->caret_offset),
                     maximum(selection->anchor_offset, selection->caret_offset));
    }
    expected_join(fixture);
    View *view = &fixture->view;
    fixture_place_carets(fixture);
    ViewResult result = view_execute_command(view, document, layout, &fixture->options, command, should_extend_selection, 7);
    uint64_t failure_count = test_failure_count;
    CHECK(result != ViewResult::Refused);
    CHECK(view->selections.count == fixture->expected_count);
    for (uint32_t index = 0; index < fixture->expected_count && index < view->selections.count; index += 1) {
        const Selection *selection = &view->selections.items[index];
        CHECK(minimum(selection->anchor_offset, selection->caret_offset) == fixture->expected[index].start_offset);
        CHECK(maximum(selection->anchor_offset, selection->caret_offset) == fixture->expected[index].end_offset);
    }
    if (test_failure_count != failure_count) report(fixture, seed, command, should_extend_selection);
}

// A command that deletes: the document after the command at all carets together is the document
// without the bytes that the command removes at each caret alone.
static void check_deletion_together_and_alone(Fixture *fixture, uint64_t seed, ViewCommand command) {
    Document *document = &fixture->document;
    const Layout *layout = &fixture->layout;
    View *single_view = &fixture->single_view;
    fixture->expected_count = 0;
    for (uint32_t index = 0; index < fixture->caret_count; index += 1) {
        view_select_range(single_view, document, fixture->caret_offsets[index], fixture->caret_offsets[index]);
        uint64_t change_sequence = document->change_sequence;
        ViewResult result = view_execute_command(single_view, document, layout, &fixture->options, command, false, 7);
        if (result != ViewResult::Ok) continue;
        const DocumentChange *changes = nullptr;
        uint64_t change_count = 0;
        ASSERT(document_changes_since(document, change_sequence, &changes, &change_count) && change_count == 1);
        expected_add(fixture, changes[0].offset, changes[0].offset + changes[0].removed_size);
        fixture_undo(fixture, single_view);
    }
    expected_join(fixture);
    uint64_t expected_size = 0;
    uint64_t copied_end_offset = 0;
    for (uint32_t index = 0; index <= fixture->expected_count; index += 1) {
        uint64_t start_offset = index < fixture->expected_count ? fixture->expected[index].start_offset : fixture->text_size;
        memcpy(fixture->expected_text + expected_size, fixture->text + copied_end_offset, start_offset - copied_end_offset);
        expected_size += start_offset - copied_end_offset;
        if (index < fixture->expected_count) copied_end_offset = fixture->expected[index].end_offset;
    }
    View *view = &fixture->view;
    fixture_place_carets(fixture);
    ViewResult result = view_execute_command(view, document, layout, &fixture->options, command, false, 7);
    uint64_t failure_count = test_failure_count;
    CHECK(result == (fixture->expected_count > 0 ? ViewResult::Ok : ViewResult::NothingToDo));
    CHECK(document->size == expected_size);
    if (document->size == expected_size) {
        document_read(document, 0, fixture->read_text, expected_size);
        CHECK(memcmp(fixture->read_text, fixture->expected_text, expected_size) == 0);
    }
    if (result == ViewResult::Ok) fixture_undo(fixture, view);
    CHECK(document->size == fixture->text_size);
    if (test_failure_count != failure_count) report(fixture, seed, command, false);
}

static void test_carets_together_and_alone(Fixture *fixture) {
    static const ViewCommand selection_commands[] = {
        ViewCommand::MoveLeft,     ViewCommand::MoveRight,   ViewCommand::MoveWordLeft,  ViewCommand::MoveWordRight,
        ViewCommand::MoveUp,       ViewCommand::MoveDown,    ViewCommand::MovePageUp,    ViewCommand::MovePageDown,
        ViewCommand::MoveRowStart, ViewCommand::MoveRowEnd,  ViewCommand::MoveLineStart, ViewCommand::MoveLineEnd,
        ViewCommand::SelectWord,   ViewCommand::SelectLines,
    };
    static const ViewCommand deletion_commands[] = {
        ViewCommand::DeleteLeft,      ViewCommand::DeleteRight,      ViewCommand::DeleteWordLeft,
        ViewCommand::DeleteWordRight, ViewCommand::DeleteToRowStart, ViewCommand::DeleteToLineEnd,
    };
    static const uint32_t wrap_cell_counts[] = {0, 17, 80};
    uint64_t round_count = memory_is_guarded() ? 3 : (IS_OPTIMIZED_BUILD ? 60 : 6);
    uint32_t caret_limit = IS_OPTIMIZED_BUILD && !memory_is_guarded() ? CARET_LIMIT : 60;
    for (uint64_t seed = 1; seed <= round_count; seed += 1) {
        fixture->random_state = seed * 0x9E3779B97F4A7C15ull;
        // Every third document is one line or a few; the others have lines of all sizes.
        fixture_fill_text(fixture, random_between(fixture, 20000, 60000), seed % 3 == 0 ? 0 : (uint32_t)(seed % 5));
        fixture_open(fixture);
        fixture->layout.wrap_cell_count = wrap_cell_counts[seed % 3];
        fixture_choose_carets(fixture, caret_limit);
        for (ViewCommand command : selection_commands) {
            check_selections_together_and_alone(fixture, seed, command, false);
            bool is_movement = command <= ViewCommand::MoveDocumentEnd;
            if (is_movement) check_selections_together_and_alone(fixture, seed, command, true);
        }
        for (ViewCommand command : deletion_commands) check_deletion_together_and_alone(fixture, seed, command);
    }
}

// One line of `size` bytes made of `unit`, between two short lines, and a caret near the end of
// each of the first `caret_count` segments of the long line; the last caret is the main one.
static void fixture_open_long_line(Fixture *fixture, const char *unit, uint64_t size, uint32_t caret_count) {
    fixture->text_size = 0;
    text_append(fixture, "first\ne", 1);
    text_append(fixture, unit, size / strlen(unit));
    text_append(fixture, "\nlast\n", 1);
    fixture_open(fixture);
    fixture->caret_count = 0;
    for (uint32_t index = 0; index < caret_count && index < CARET_LIMIT; index += 1) {
        uint64_t offset = 6 + (uint64_t)index * SEGMENT_STRIDE + SEGMENT_STRIDE - 200;
        if (offset + SEGMENT_STRIDE > size) break;
        fixture->caret_offsets[index] = boundary_at_or_before(fixture, offset);
        fixture->caret_count += 1;
    }
    fixture_place_carets(fixture);
}

struct ViewState {
    Selection selections[CARET_LIMIT];
    uint64_t selection_count;
    uint32_t main_selection_index;
    ScrollPosition scroll;
    uint64_t change_sequence;
    uint64_t document_size;
};

static void view_state_save(const Fixture *fixture, ViewState *state) {
    const View *view = &fixture->view;
    state->selection_count = view->selections.count;
    memcpy(state->selections, view->selections.items, view->selections.count * sizeof(Selection));
    state->main_selection_index = view->main_selection_index;
    state->scroll = view->scroll;
    state->change_sequence = fixture->document.change_sequence;
    state->document_size = fixture->document.size;
}

static bool view_state_is_kept(const Fixture *fixture, const ViewState *state) {
    const View *view = &fixture->view;
    if (view->selections.count != state->selection_count || view->main_selection_index != state->main_selection_index) {
        return false;
    }
    for (uint64_t index = 0; index < state->selection_count; index += 1) {
        const Selection *selection = &view->selections.items[index];
        const Selection *saved = &state->selections[index];
        if (selection->anchor_offset != saved->anchor_offset || selection->caret_offset != saved->caret_offset ||
            selection->is_caret_at_row_end != saved->is_caret_at_row_end ||
            selection->has_preferred_cell != saved->has_preferred_cell) {
            return false;
        }
    }
    return view->scroll.top_offset == state->scroll.top_offset &&
           view->scroll.top_row_fraction == state->scroll.top_row_fraction &&
           fixture->document.change_sequence == state->change_sequence && fixture->document.size == state->document_size;
}

// With a caret in each of more segments than VIEW_WORK_LIMIT lets a command lay out or walk over,
// the commands that need them are Refused and neither the view nor the document has changed; with
// carets in few segments the same commands do their work.
static void test_work_limit_refuses(Fixture *fixture) {
    static const ViewCommand refused_commands[] = {
        ViewCommand::MoveUp,       ViewCommand::MoveDown,       ViewCommand::MovePageUp,      ViewCommand::MovePageDown,
        ViewCommand::MoveRowStart, ViewCommand::MoveRowEnd,     ViewCommand::MoveWordLeft,    ViewCommand::MoveWordRight,
        ViewCommand::SelectWord,   ViewCommand::DeleteWordLeft, ViewCommand::DeleteWordRight, ViewCommand::DeleteToRowStart,
    };
    static ViewState state;
    // A wide cluster of three bytes is a word character: a line of them is one word.
    const char *unit = "\xE4\xB8\xAD";
    uint64_t line_size = 3ull << 20;
    static_assert((3ull << 20) * 3 > VIEW_WORK_LIMIT, "laying out the line once has to exceed the limit");
    static const uint32_t wrap_cell_counts[] = {100, 500};
    for (uint32_t wrap_cell_count : wrap_cell_counts) {
        fixture_open_long_line(fixture, unit, line_size, CARET_LIMIT);
        fixture->layout.wrap_cell_count = wrap_cell_count;
        View *view = &fixture->view;
        Document *document = &fixture->document;
        CHECK(fixture->caret_count > 300);
        view_scroll_to_caret(view, &fixture->layout, 50, wrap_cell_count);
        view_state_save(fixture, &state);
        for (ViewCommand command : refused_commands) {
            ViewResult result =
                view_execute_command(view, document, &fixture->layout, &fixture->options, command, false, 50);
            CHECK(result == ViewResult::Refused);
            CHECK(view_state_is_kept(fixture, &state));
            CHECK(view->scratch.used_size == 0);
        }
        // Whatever a command answers at this many carets: Refused means that nothing has changed.
        for (uint32_t command = 0; command < (uint32_t)ViewCommand::Count; command += 1) {
            if (command == (uint32_t)ViewCommand::Undo || command == (uint32_t)ViewCommand::Redo) continue;
            ViewResult result =
                view_execute_command(view, document, &fixture->layout, &fixture->options, (ViewCommand)command, false, 50);
            if (result == ViewResult::Refused) CHECK(view_state_is_kept(fixture, &state));
            if (document->change_sequence != state.change_sequence) fixture_undo(fixture, view);
            CHECK(document->size == state.document_size);
            fixture_place_carets(fixture);
            view->scroll = state.scroll;
            view_state_save(fixture, &state);
        }
    }

    fixture_open_long_line(fixture, unit, line_size, 20);
    fixture->layout.wrap_cell_count = 100;
    CHECK(fixture->caret_count == 20);
    for (ViewCommand command : refused_commands) {
        fixture_place_carets(fixture);
        uint64_t change_sequence = fixture->document.change_sequence;
        ViewResult result = view_execute_command(&fixture->view, &fixture->document, &fixture->layout, &fixture->options,
                                                 command, false, 50);
        CHECK(result == ViewResult::Ok);
        if (fixture->document.change_sequence != change_sequence) fixture_undo(fixture, &fixture->view);
    }
}

// In a line of combining marks only the walk from the start of a segment tells where a cluster
// starts. A command that would insert at a caret in each of several hundred segments is Refused
// before it changes anything; a view that follows such a change made elsewhere cannot refuse and
// gives up the selections it has no work left for, never the main one, and counts them.
static void test_follow_gives_up_selections(Fixture *fixture) {
    static ViewState state;
    fixture_open_long_line(fixture, "\xCC\x81", 3ull << 20, CARET_LIMIT);
    View *view = &fixture->view;
    Document *document = &fixture->document;
    uint64_t caret_count = view->selections.count;
    CHECK(caret_count > 300);
    view->main_selection_index = (uint32_t)(caret_count - 1);
    view_state_save(fixture, &state);

    CHECK(view_insert_text(view, document, &fixture->options, string_literal("x")) == ViewResult::Refused);
    CHECK(view_state_is_kept(fixture, &state));
    ViewResult result =
        view_execute_command(view, document, &fixture->layout, &fixture->options, ViewCommand::DeleteLeft, false, 0);
    CHECK(result == ViewResult::Refused);
    CHECK(view_state_is_kept(fixture, &state));
    CHECK(view->dropped_selection_count == 0);

    // One byte inserted in front of all carets moves every cluster boundary of the line behind it.
    DocumentEdit edit = {7, 0, string_literal("x")};
    ASSERT(document_apply_edits(document, &edit, 1, document->change_sequence + 1));
    uint64_t main_offset = state.selections[caret_count - 1].caret_offset + 1;
    view_follow_document(view, document);
    CHECK(view->dropped_selection_count > 0);
    CHECK(view->dropped_selection_count < caret_count);
    CHECK(view->selections.count + view->dropped_selection_count == caret_count);
    CHECK(view->main_selection_index == view->selections.count - 1);
    CHECK(view->scratch.used_size == 0);
    uint64_t misplaced_count = 0;
    for (uint64_t index = 0; index < view->selections.count; index += 1) {
        const Selection *selection = &view->selections.items[index];
        bool is_main = index == view->main_selection_index;
        uint64_t followed_offset = (is_main ? main_offset : state.selections[index].caret_offset + 1);
        uint64_t boundary = boundary_at_or_before(fixture, followed_offset);
        if (selection->caret_offset != boundary || selection->anchor_offset != boundary) misplaced_count += 1;
    }
    CHECK(misplaced_count == 0);

    // Selections in ordinary text are never given up.
    fixture->random_state = 7;
    fixture_fill_text(fixture, 60000, 3);
    fixture_open(fixture);
    fixture_choose_carets(fixture, CARET_LIMIT);
    edit = {0, 0, string_literal("\xCC\x81")};
    ASSERT(document_apply_edits(&fixture->document, &edit, 1, fixture->document.change_sequence + 1));
    view_follow_document(&fixture->view, &fixture->document);
    CHECK(fixture->view.dropped_selection_count == 0);
}

// The index of a row among the document's rows. The test walks as far as it has to.
static uint64_t row_index(const Fixture *fixture, RowPosition position) {
    static RowIterator iterator;
    row_iterator_set(&iterator, &fixture->layout, {});
    uint64_t index = 0;
    while ((iterator.row.position.line != position.line || iterator.row.position.segment != position.segment ||
            iterator.row.position.row != position.row) &&
           row_iterator_next(&iterator)) {
        index += 1;
    }
    return index;
}

// With soft wrap every segment of a line of combining marks is one cluster, and laying it out is
// counted with 4 for each byte: a walk of a scroll function passes the rows of few segments.
static void test_scroll_walks_end_early(Fixture *fixture) {
    fixture_open_long_line(fixture, "\xCC\x81", 3ull << 20, 1);
    fixture->layout.wrap_cell_count = 100;
    View *view = &fixture->view;
    const Layout *layout = &fixture->layout;
    // The rows of the segments a walk has room for, and of two more.
    uint64_t walk_size = VIEW_SCROLL_WORK_LIMIT / 4 + 2 * SEGMENT_SIZE_LIMIT;
    uint64_t walk_row_limit = row_index(fixture, layout_row_at_offset(layout, 6 + walk_size, false)) + 1;
    uint64_t last_row = row_index(fixture, layout_row_at_offset(layout, fixture->document.size, false));
    CHECK(last_row > 6 * walk_row_limit);

    // Scrolling by more rows than a walk passes goes a part of the way, and the next call goes on.
    uint64_t top_row = row_index(fixture, view_top_row(view, layout));
    CHECK(top_row == 0);
    uint64_t call_count = 0;
    for (; call_count <= last_row; call_count += 1) {
        view_scroll_by(view, layout, 1000.0f, 0.0f, 20, 100);
        uint64_t row = row_index(fixture, view_top_row(view, layout));
        CHECK(row >= top_row && row - top_row <= walk_row_limit);
        if (row == top_row) break;
        top_row = row;
    }
    CHECK(call_count >= 6 && call_count < last_row);
    CHECK(top_row == last_row - 10);

    // A caret further away than a walk passes counts as far and goes to the middle of the viewport.
    uint64_t caret_offset = boundary_at_or_before(fixture, fixture->document.size / 2);
    view_select_range(view, &fixture->document, caret_offset, caret_offset);
    uint64_t caret_row = row_index(fixture, layout_row_at_offset(layout, caret_offset, false));
    CHECK(top_row - caret_row > walk_row_limit);
    view_scroll_to_caret(view, layout, 20, 100);
    CHECK(row_index(fixture, view_top_row(view, layout)) == caret_row - 10);
    // In a viewport with more rows than a walk passes it is visible, above the middle.
    view_scroll_by(view, layout, 1000.0f, 0.0f, 20, 100);
    view_scroll_by(view, layout, 1000.0f, 0.0f, 20, 100);
    view_scroll_to_caret(view, layout, 400, 100);
    top_row = row_index(fixture, view_top_row(view, layout));
    CHECK(top_row < caret_row && caret_row - top_row <= walk_row_limit);
    CHECK(caret_row - top_row >= walk_row_limit / 2);
    CHECK(view->scratch.used_size == 0);
}

int main() {
    static Fixture fixture;
    fixture.arena = arena_create(4 * TEXT_CAPACITY);
    fixture.text = arena_allocate(&fixture.arena, TEXT_CAPACITY, 1);
    fixture.expected_text = arena_allocate(&fixture.arena, TEXT_CAPACITY, 1);
    fixture.read_text = arena_allocate(&fixture.arena, TEXT_CAPACITY, 1);
    ASSERT(fixture.text != nullptr && fixture.expected_text != nullptr && fixture.read_text != nullptr);
    test_carets_together_and_alone(&fixture);
    test_work_limit_refuses(&fixture);
    test_follow_gives_up_selections(&fixture);
    test_scroll_walks_end_early(&fixture);
    view_destroy(&fixture.view);
    view_destroy(&fixture.single_view);
    document_destroy(&fixture.document);
    arena_destroy(&fixture.arena);
    return test_finish("view_work");
}
