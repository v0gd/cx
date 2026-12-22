#include <cmath>
#include <time.h>

#include "test_view_model.h"

// The oracle of scrolling: every row of the layout in one list, and the scroll position as a number,
// the index of the top row plus the part of it that is scrolled out.
constexpr uint64_t SCROLL_ROW_LIMIT = 1ull << 20;

struct ScrollModel {
    Array<Row> rows;
    double position;
    float first_cell;
};

static uint32_t counted_row_count(uint32_t row_count) {
    return row_count == 0 ? 1 : (row_count > VIEW_ROW_COUNT_LIMIT ? VIEW_ROW_COUNT_LIMIT : row_count);
}

// The first row is not below the top of the viewport and the last row not above its middle.
static void scroll_model_limit(ScrollModel *model, uint32_t viewport_row_count) {
    double last_position = (double)(model->rows.count - 1) - (double)(counted_row_count(viewport_row_count) / 2);
    if (model->position > last_position) model->position = last_position;
    if (model->position < 0.0) model->position = 0.0;
}

static void scroll_model_scroll_rows(ScrollModel *model, double row_delta, uint32_t viewport_row_count) {
    if (std::isnan(row_delta)) row_delta = 0.0;
    if (row_delta > (double)VIEW_ROW_COUNT_LIMIT) row_delta = (double)VIEW_ROW_COUNT_LIMIT;
    if (row_delta < -(double)VIEW_ROW_COUNT_LIMIT) row_delta = -(double)VIEW_ROW_COUNT_LIMIT;
    model->position += row_delta;
    // Past the last row the part that is scrolled out is lost before the limit is applied.
    if (model->position > (double)(model->rows.count - 1)) model->position = (double)(model->rows.count - 1);
    scroll_model_limit(model, viewport_row_count);
}

static void scroll_model_scroll_cells(ScrollModel *model, const Layout *layout, float cell_delta) {
    float first_cell = model->first_cell + cell_delta;
    if (std::isnan(first_cell) || first_cell < 0.0f || layout->wrap_cell_count != 0) first_cell = 0.0f;
    if (first_cell > (float)VIEW_FIRST_CELL_LIMIT) first_cell = (float)VIEW_FIRST_CELL_LIMIT;
    model->first_cell = first_cell;
}

static void scroll_model_scroll_to_caret(ScrollModel *model, const Layout *layout, const Selection *selection,
                                         uint32_t viewport_row_count, uint32_t viewport_cell_count) {
    static RowIterator iterator;
    static uint8_t buffer[SEGMENT_SIZE_LIMIT];
    double row_count = (double)counted_row_count(viewport_row_count);
    double margin = (double)(((uint32_t)row_count - 1) / 2 < 3 ? ((uint32_t)row_count - 1) / 2 : 3);
    model_caret_row(layout, selection, &iterator);
    double caret_row = (double)model_row_index(&model->rows, iterator.row.position);
    double top_row = std::floor(model->position);
    double wanted_top_row = top_row;
    bool is_changed = false;
    if (caret_row < top_row + margin || (caret_row == top_row + margin && model->position != top_row)) {
        wanted_top_row = caret_row - margin;
        is_changed = true;
    } else if (caret_row > top_row + row_count - 1.0 - margin) {
        wanted_top_row = caret_row - (row_count - 1.0 - margin);
        is_changed = true;
    }
    // Further than one viewport is too far to scroll: the caret row goes to the middle.
    if (std::fabs(wanted_top_row - top_row) > row_count) wanted_top_row = caret_row - (double)((uint32_t)row_count / 2);
    if (is_changed) model->position = wanted_top_row < 0.0 ? 0.0 : wanted_top_row;
    scroll_model_limit(model, viewport_row_count);

    if (layout->wrap_cell_count != 0) {
        model->first_cell = 0.0f;
        return;
    }
    String text = layout_row_text(layout, &iterator.row, buffer);
    float cell = (float)layout_cell_at_offset(layout, text, (uint32_t)(selection->caret_offset - iterator.row.start_offset));
    uint32_t cell_count = viewport_cell_count == 0 ? 1 : viewport_cell_count;
    float cell_margin = (float)((cell_count - 1) / 2 < 4 ? (cell_count - 1) / 2 : 4);
    if (cell < model->first_cell + cell_margin) model->first_cell = cell > cell_margin ? cell - cell_margin : 0.0f;
    if (cell > model->first_cell + (float)(cell_count - 1) - cell_margin) {
        model->first_cell = cell - ((float)(cell_count - 1) - cell_margin);
    }
}

// Compares the scroll position of the view with the model. Returns false when they differ.
static bool scroll_check(Fixture *fixture, const ScrollModel *model, const char *action) {
    uint64_t failure_count_before = test_failure_count;
    const View *view = &fixture->view;
    uint64_t top_row = (uint64_t)model->position;
    RowPosition position = view_top_row(view, &fixture->layout);
    CHECK(top_row < model->rows.count);
    CHECK(model_row_positions_equal(position, model->rows.items[top_row].position));
    CHECK(view->scroll.top_row_fraction >= 0.0f && view->scroll.top_row_fraction < 1.0f);
    CHECK((double)view->scroll.top_row_fraction == model->position - (double)top_row);
    CHECK(view->scroll.first_cell == model->first_cell);
    CHECK(view->scroll.is_top_ghost || !position.is_ghost);
    CHECK(view->scratch.used_size == 0);
    if (test_failure_count == failure_count_before) return true;
    printf("  seed %llu round %llu: %s; view line %llu segment %u row %u ghost %u fraction %f, model row %llu of %llu "
           "(line %llu segment %u row %u ghost %u) position %f\n",
           (unsigned long long)fixture->seed, (unsigned long long)fixture->round, action, (unsigned long long)position.line,
           position.segment, position.row, (uint32_t)position.is_ghost, (double)view->scroll.top_row_fraction,
           (unsigned long long)top_row, (unsigned long long)model->rows.count,
           (unsigned long long)model->rows.items[top_row].position.line, model->rows.items[top_row].position.segment,
           model->rows.items[top_row].position.row, (uint32_t)model->rows.items[top_row].position.is_ghost, model->position);
    return false;
}

// Where the top row is after the rows changed under the scroll position: the ghost row that shows
// the remembered offset of the base document while it is shown, otherwise the row of `top_offset`.
static void scroll_model_find_top_row(ScrollModel *model, const Fixture *fixture, bool is_top_ghost,
                                      uint64_t top_ghost_offset, uint64_t top_offset) {
    const Layout *layout = &fixture->layout;
    double fraction = model->position - std::floor(model->position);
    model_list_rows(&model->rows, layout);
    if (is_top_ghost && layout->base_document != nullptr) {
        uint64_t line = document_line_at_offset(layout->base_document, top_ghost_offset);
        uint64_t found_index = INVALID_OFFSET;
        for (uint64_t index = 0; index < model->rows.count; index += 1) {
            const Row *row = &model->rows.items[index];
            if (row->position.is_ghost && row->position.line == line && row->start_offset <= top_ghost_offset)
                found_index = index;
        }
        if (found_index != INVALID_OFFSET) {
            model->position = (double)found_index + fraction;
            return;
        }
    }
    model->position = (double)model_row_index(&model->rows, layout_row_at_offset(layout, top_offset, false)) + fraction;
}

static float random_delta(uint64_t *random_state) {
    uint64_t choice = random_below(random_state, 40);
    if (choice == 0) return NAN;
    if (choice == 1) return INFINITY;
    if (choice == 2) return -INFINITY;
    if (choice == 3) return 1e30f;
    if (choice == 4) return -5000.0f;
    if (choice == 5) return 4097.0f;
    if (choice < 12) return 0.0f;
    // Sixty-fourths add up without rounding, so the model and the view agree to the last bit.
    float delta = (float)random_below(random_state, choice < 30 ? 200 : 3000) / 64.0f;
    return random_below(random_state, 2) == 0 ? delta : -delta;
}

static void test_random_scrolling(Fixture *fixture, ScrollModel *model) {
    static const uint32_t viewport_row_counts[] = {0, 1, 2, 3, 4, 7, 8, 20, 50, 5000};
    uint64_t seed_count = scaled_count(1500);
    for (uint64_t seed = 1; seed <= seed_count; seed += 1) {
        uint64_t random_state = seed * 49979687;
        fixture->seed = seed;
        if (!test_seed_is_selected(seed)) continue;
        fixture_open_random(fixture, &random_state);
        if (random_below(&random_state, 3) == 0) {
            // More lines than the random text has, so that there is something to scroll.
            view_select_range(&fixture->view, &fixture->document, 0, 0);
            for (uint64_t index = 0; index < 40; index += 1) {
                view_insert_text(&fixture->view, &fixture->document, &fixture->options, string_literal("line of text\n\t"));
            }
            fixture_follow_hunks(fixture);
        }
        View *view = &fixture->view;
        const Layout *layout = &fixture->layout;
        model_list_rows(&model->rows, layout);
        // A view starts at the first row of the document, below ghost rows that stand above it.
        model->position =
            (double)model_row_index(&model->rows, layout_row_at_offset(layout, view->scroll.top_offset, false));
        model->first_cell = 0.0f;
        if (!scroll_check(fixture, model, "open")) return;
        for (uint64_t round = 0; round < 150; round += 1) {
            fixture->round = round;
            uint32_t viewport_row_count = viewport_row_counts[random_below(&random_state, 10)];
            uint32_t viewport_cell_count = (uint32_t)random_below(&random_state, 100);
            uint64_t choice = random_below(&random_state, 100);
            const char *action = "scroll by";
            if (choice < 45) {
                float row_delta = random_delta(&random_state);
                float cell_delta = random_below(&random_state, 3) == 0 ? random_delta(&random_state) : 0.0f;
                view_scroll_by(view, layout, row_delta, cell_delta, viewport_row_count, viewport_cell_count);
                scroll_model_scroll_rows(model, (double)row_delta, viewport_row_count);
                scroll_model_scroll_cells(model, layout, cell_delta);
            } else if (choice < 48) {
                action = "scroll to end";
                view_scroll_to_end(view, layout, viewport_row_count);
                model->position = (double)(model->rows.count - 1);
                scroll_model_limit(model, viewport_row_count);
                if (layout->wrap_cell_count != 0) model->first_cell = 0.0f;
            } else if (choice < 55) {
                action = "scroll to fraction";
                double scroll_fraction = (double)random_below(&random_state, 2001) / 1000.0 - 0.5;
                if (random_below(&random_state, 20) == 0) scroll_fraction = (double)NAN;
                view_scroll_to_fraction(view, layout, scroll_fraction, viewport_row_count);
                model->position =
                    (double)model_row_index(&model->rows, layout_row_at_scroll_fraction(layout, scroll_fraction));
                scroll_model_limit(model, viewport_row_count);
                if (layout->wrap_cell_count != 0) model->first_cell = 0.0f;
            } else if (choice < 70) {
                action = "scroll to caret";
                uint64_t offset = random_below(&random_state, fixture->document.size + 1);
                if (random_below(&random_state, 4) != 0) view_select_range(view, &fixture->document, offset, offset);
                if (random_below(&random_state, 3) == 0) {
                    view_execute_command(view, &fixture->document, layout, &fixture->options, ViewCommand::MoveRowEnd, false,
                                         0);
                }
                view_scroll_to_caret(view, layout, viewport_row_count, viewport_cell_count);
                scroll_model_scroll_to_caret(model, layout, &view->selections.items[view->main_selection_index],
                                             viewport_row_count, viewport_cell_count);
            } else if (choice < 80) {
                action = "page movement";
                bool is_down = random_below(&random_state, 2) == 0;
                view_execute_command(view, &fixture->document, layout, &fixture->options,
                                     is_down ? ViewCommand::MovePageDown : ViewCommand::MovePageUp, false,
                                     viewport_row_count);
                double row_count = (double)counted_row_count(viewport_row_count);
                scroll_model_scroll_rows(model, is_down ? row_count : -row_count, viewport_row_count);
            } else if (choice < 92) {
                action = "edit";
                ScrollPosition scroll = view->scroll;
                uint64_t change_sequence = fixture->document.change_sequence;
                uint64_t offset = random_below(&random_state, fixture->document.size + 1);
                view_select_range(view, &fixture->document, offset, offset + random_below(&random_state, 40));
                static const char *const texts[] = {
                    "", "x", "\n", "one\ntwo\nthree\n", "\t", "a long line of words that wraps"};
                view_insert_text(view, &fixture->document, &fixture->options,
                                 string_from_c_string(texts[random_below(&random_state, 6)]));
                const DocumentChange *changes = nullptr;
                uint64_t change_count = 0;
                ASSERT(document_changes_since(&fixture->document, change_sequence, &changes, &change_count));
                for (uint64_t index = 0; index < change_count; index += 1) {
                    scroll.top_offset = model_offset_after_change(&changes[index], scroll.top_offset);
                }
                CHECK(view->scroll.top_offset == scroll.top_offset);
                fixture_follow_hunks(fixture);
                scroll_model_find_top_row(model, fixture, scroll.is_top_ghost, scroll.top_ghost_offset, scroll.top_offset);
            } else {
                action = "layout change";
                static const uint32_t wrap_cell_counts[] = {0, 16, 23, 40};
                if (random_below(&random_state, 2) == 0)
                    fixture->layout.wrap_cell_count = wrap_cell_counts[random_below(&random_state, 4)];
                if (random_below(&random_state, 2) == 0)
                    fixture->layout.should_show_ghost_rows = !fixture->layout.should_show_ghost_rows;
                if (random_below(&random_state, 8) == 0) {
                    // Nothing is compared any more, as after a change of the base.
                    array_clear(&fixture->hunks);
                    fixture->layout.hunk_count = 0;
                    fixture->layout.base_document = nullptr;
                }
                scroll_model_find_top_row(model, fixture, view->scroll.is_top_ghost, view->scroll.top_ghost_offset,
                                          view->scroll.top_offset);
                // The stored state is as it was; only what it means has changed.
                RowPosition position = view_top_row(view, layout);
                CHECK(model_row_positions_equal(position, model->rows.items[(uint64_t)model->position].position));
                continue;
            }
            if (!scroll_check(fixture, model, action)) return;
        }
    }
}

// The scroll functions on documents where a walk over rows or lines would show: a million lines,
// one line of 1 GB, and a hunk of a hundred thousand ghost rows. The top row must always be a row
// the layout knows, and no call may take long.
static void test_scrolling_in_huge_documents(Fixture *fixture) {
    static Document document;
    static Document base_document;
    static View view;
    static RowIterator iterator;
    bool is_full_size = IS_OPTIMIZED_BUILD && !memory_is_guarded();
    uint64_t line_count = is_full_size ? 1000000 : 20000;
    uint64_t huge_line_size = is_full_size ? 1ull << 30 : (memory_is_guarded() ? 4ull << 20 : 32ull << 20);
    Arena arena = arena_create(line_count * 40 + huge_line_size + (1 << 20));
    uint8_t *lines = arena_allocate(&arena, line_count * 40, 1);
    uint8_t *huge_line = arena_allocate(&arena, huge_line_size, 1);
    ASSERT(lines != nullptr && huge_line != nullptr);
    for (uint64_t line = 0; line < line_count; line += 1)
        memcpy(lines + line * 40, "    result = compute(index, offset);   \n", 40);
    memset(huge_line, 'a', huge_line_size);
    for (uint64_t offset = 7; offset < huge_line_size; offset += 8) huge_line[offset] = ' ';
    (void)fixture;

    for (uint32_t kind = 0; kind < 5; kind += 1) {
        static const char *const names[] = {"lines of 40 bytes", "lines of 40 bytes, soft wrap at 30", "one huge line",
                                            "one huge line, soft wrap at 80", "ghost rows of one hunk"};
        Layout layout = {};
        layout.document = &document;
        layout.tab_width = 4;
        DiffHunk hunk = {};
        if (kind < 2) {
            ASSERT(document_create(&document, {lines, line_count * 40}, 0, nullptr));
            layout.wrap_cell_count = kind == 1 ? 30 : 0;
        } else if (kind < 4) {
            ASSERT(document_create(&document, {huge_line, huge_line_size}, 0, nullptr));
            layout.wrap_cell_count = kind == 3 ? 80 : 0;
        } else {
            // Every line of the base but its first and last is removed.
            ASSERT(document_create(&document, {lines, 80}, 0, nullptr));
            ASSERT(document_create(&base_document, {lines, minimum<uint64_t>(line_count, 100000) * 40}, 0, nullptr));
            hunk = {1, base_document.newline_count - 2, 1, 0};
            layout.base_document = &base_document;
            layout.hunks = &hunk;
            layout.hunk_count = 1;
            layout.should_show_ghost_rows = true;
        }
        view_create(&view);
        uint64_t random_state = 77 + kind;
        uint64_t slowest_nanoseconds = 0;
        uint64_t total_nanoseconds = 0;
        uint64_t call_count = 0;
        double fraction_before = 0.0;
        for (uint64_t round = 0; round < scaled_count(4000); round += 1) {
            uint64_t choice = random_below(&random_state, 20);
            float row_delta = ((float)random_below(&random_state, 4096) - 2048.0f) / 64.0f;
            // The slowest call is judged by the processor time of this thread: on a busy machine a
            // call that waited for a processor is not a slow call.
            uint64_t thread_start_nanoseconds = test_thread_time_nanoseconds();
            uint64_t start_nanoseconds = time_now_nanoseconds();
            if (choice == 0) {
                view_scroll_to_fraction(&view, &layout, (double)random_below(&random_state, 1001) / 1000.0, 50);
            } else if (choice == 1) {
                uint64_t offset = random_below(&random_state, document.size + 1);
                view_select_range(&view, &document, offset, offset);
                view_scroll_to_caret(&view, &layout, 50, 120);
            } else if (choice == 2) {
                view_execute_command(&view, &document, &layout, &fixture->options,
                                     row_delta < 0 ? ViewCommand::MovePageUp : ViewCommand::MovePageDown, false, 50);
            } else {
                view_scroll_by(&view, &layout, choice == 3 ? row_delta * 200.0f : row_delta, 0.0f, 50, 120);
            }
            uint64_t nanoseconds = time_now_nanoseconds() - start_nanoseconds;
            uint64_t thread_nanoseconds = test_thread_time_nanoseconds() - thread_start_nanoseconds;
            if (choice > 2) {
                total_nanoseconds += nanoseconds;
                call_count += 1;
            }
            slowest_nanoseconds = maximum(slowest_nanoseconds, thread_nanoseconds);

            // The top row is a row of the layout, and scrolling down never takes it up.
            RowPosition position = view_top_row(&view, &layout);
            row_iterator_set(&iterator, &layout, position);
            CHECK(model_row_positions_equal(iterator.row.position, position));
            CHECK(view.scroll.top_row_fraction >= 0.0f && view.scroll.top_row_fraction < 1.0f);
            double fraction = layout_scroll_fraction_of_row(&layout, &iterator.row);
            if (choice > 3) CHECK(row_delta >= 0.0f ? fraction >= fraction_before : fraction <= fraction_before);
            fraction_before = fraction;
        }
        // At the end the last row stands in the middle of the viewport, and at the start the first one at the top.
        view_scroll_to_fraction(&view, &layout, 1.0, 50);
        for (uint32_t index = 0; index < 4; index += 1) view_scroll_by(&view, &layout, 4096.0f, 0.0f, 50, 120);
        row_iterator_set(&iterator, &layout, view_top_row(&view, &layout));
        uint32_t row_count_below = 0;
        while (row_count_below < 100 && row_iterator_next(&iterator)) row_count_below += 1;
        CHECK(row_count_below == 25);
        view_scroll_to_fraction(&view, &layout, 0.0, 50);
        for (uint32_t index = 0; index < 4; index += 1) view_scroll_by(&view, &layout, -4096.0f, 0.0f, 50, 120);
        row_iterator_set(&iterator, &layout, view_top_row(&view, &layout));
        CHECK(!row_iterator_previous(&iterator) && view.scroll.top_row_fraction == 0.0f);

        printf("  measured: view_scroll_by, %-36s %7.2f us per call, slowest call of any scroll function %8.2f us\n",
               names[kind], (double)total_nanoseconds / 1000.0 / (double)maximum<uint64_t>(call_count, 1),
               (double)slowest_nanoseconds / 1000.0);
        if (is_full_size) CHECK(slowest_nanoseconds < 50 * 1000000);
        view_destroy(&view);
        document_destroy(&document);
        document_destroy(&base_document);
    }
    arena_destroy(&arena);
}

int main() {
    static Fixture fixture;
    static ScrollModel model;
    fixture_create(&fixture);
    model.rows = array_create<Row>(SCROLL_ROW_LIMIT);
    test_random_scrolling(&fixture, &model);
    test_scrolling_in_huge_documents(&fixture);
    array_destroy(&model.rows);
    fixture_destroy(&fixture);
    return test_finish("view_scroll");
}
