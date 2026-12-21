#include "test_view_contract_model.h"

#include <cmath>
#include <time.h>

// Every time this file measures is processor time of this thread, which a busy machine leaves alone.
static uint64_t thread_time_nanoseconds() {
    return clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
}

#if defined(__OPTIMIZE__)
constexpr bool IS_OPTIMIZED = true;
#else
constexpr bool IS_OPTIMIZED = false;
#endif

// Fewer rounds where the build is slow: not optimized, or every allocation a guarded block.
static uint64_t scaled(uint64_t count) {
    const char *rounds = getenv("CX_TEST_ROUNDS");
    if (rounds != nullptr) return (uint64_t)atoll(rounds);
    if (memory_is_guarded()) return maximum<uint64_t>(count / 64, 1);
    return IS_OPTIMIZED ? count : maximum<uint64_t>(count / 8, 1);
}

static uint64_t first_seed() {
    const char *seed = getenv("CX_TEST_SEED");
    return seed != nullptr ? (uint64_t)atoll(seed) : 1;
}

static const float ODD_NUMBERS[] = {0.0f,   -0.0f,   0.5f,  -0.5f, 1.0f,     -1.0f,     2.5f,
                                    7.0f,   -7.0f,   40.0f, 1e9f,  -1e9f,    3.4e38f,   -3.4e38f,
                                    1e-30f, 4096.0f, 1e5f,  -1e5f, INFINITY, -INFINITY, NAN};

static float random_number(uint64_t *state) {
    if (random_below(state, 3) == 0) return ODD_NUMBERS[random_below(state, sizeof(ODD_NUMBERS) / sizeof(float))];
    return (float)random_below(state, 2000) / 16.0f - 30.0f;
}

static uint32_t random_row_count(uint64_t *state) {
    static const uint32_t counts[] = {0, 1, 2, 3, 4, 7, 8, 20, 50, 4095, 4096, 4097, UINT32_MAX};
    return counts[random_below(state, 13)];
}

static uint64_t random_offset(Harness *harness, uint64_t *state) {
    uint64_t kind = random_below(state, 20);
    if (kind == 0) return UINT64_MAX;
    if (kind == 1) return harness->document.size + random_below(state, 3);
    return random_below(state, harness->document.size + 1);
}

static RowPosition random_row(Harness *harness, uint64_t *state) {
    if (harness->rows.count > 0 && random_below(state, 4) != 0) {
        return harness->rows.items[random_below(state, harness->rows.count)].position;
    }
    RowPosition position = {};
    position.line = random_below(state, 4) == 0 ? UINT64_MAX : random_below(state, harness->document.newline_count + 3);
    position.segment = random_below(state, 3) == 0 ? UINT32_MAX : (uint32_t)random_below(state, 4);
    position.row = random_below(state, 3) == 0 ? UINT32_MAX : (uint32_t)random_below(state, 40);
    position.is_ghost = random_below(state, 2) == 0;
    return position;
}

static const char *const TYPED[] = {"a",
                                    "b ",
                                    "\t",
                                    "\n",
                                    "\r",
                                    "\r\n",
                                    "\xCC\x81",
                                    "\xE6\xBC",
                                    "\xA2",
                                    "\xE6\xBC\xA2",
                                    "{",
                                    "x\ny",
                                    "\xE2\x80\x8D",
                                    "",
                                    "\xF0\x9F\x92\xBB",
                                    "\xF0\x9F\x87\xA8",
                                    "  ",
                                    "//"};

static String random_typed(uint64_t *state) {
    return string_from_c_string(TYPED[random_below(state, sizeof(TYPED) / sizeof(TYPED[0]))]);
}

// The limits of scrolling, as view.h states them, for a call with `viewport_row_count`.
static void check_scroll_limits(Harness *harness, uint32_t viewport_row_count) {
    uint32_t middle_row = clamp<uint32_t>(viewport_row_count, 1, VIEW_ROW_COUNT_LIMIT) / 2;
    uint64_t top_index = harness_row_index(harness, view_top_row(&harness->view, &harness->layout));
    CHECK(top_index != INVALID_OFFSET);
    if (top_index == INVALID_OFFSET) return;
    uint64_t row_count_below = harness->rows.count - 1 - top_index;
    bool is_within = top_index == 0 || row_count_below > middle_row ||
                     (row_count_below == middle_row && harness->view.scroll.top_row_fraction == 0.0f);
    CHECK(is_within);
    if (top_index == 0 && row_count_below < middle_row) CHECK(harness->view.scroll.top_row_fraction == 0.0f);
    if (harness->layout.wrap_cell_count != 0) CHECK(harness->view.scroll.first_cell == 0.0f);
    if (!is_within) harness_report(harness, "scrolled beyond a limit");
}

// One random call of any function of the view; false when the view is broken afterwards.
static bool random_step(Harness *harness, uint64_t *state) {
    View *view = &harness->view;
    Document *document = &harness->document;
    const Layout *layout = &harness->layout;
    uint64_t kind = random_below(state, 100);
    bool is_scroll = false;
    uint32_t viewport_row_count = 0;
    if (kind < 40) {
        harness->action = "command";
        ViewCommand command = (ViewCommand)random_below(state, (uint64_t)ViewCommand::Count + 1);
        view_execute_command(view, document, layout, &harness->options, command, random_below(state, 3) == 0,
                             random_row_count(state));
    } else if (kind < 52) {
        harness->action = "insert";
        view_insert_text(view, document, &harness->options, random_typed(state));
    } else if (kind < 56) {
        harness->action = "paste";
        uint64_t used_size = harness->arena.used_size;
        view_paste_text(view, document, &harness->options, random_typed(state), &harness->arena);
        CHECK(harness->arena.used_size == used_size);
    } else if (kind < 60) {
        harness->action = "select range";
        view_select_range(view, document, random_offset(harness, state), random_offset(harness, state));
    } else if (kind < 68) {
        harness->action = "add selection";
        uint64_t offset = random_offset(harness, state);
        view_add_selection(view, document, offset, random_below(state, 2) == 0 ? offset : random_offset(harness, state));
    } else if (kind < 74) {
        harness->action = "press";
        view_press_pointer(view, document, layout, random_row(harness, state), random_number(state),
                           (uint8_t)random_below(state, 6), random_below(state, 4) == 0, random_below(state, 2) == 0);
    } else if (kind < 80) {
        harness->action = "move pointer";
        view_move_pointer(view, document, layout, random_row(harness, state), random_number(state));
    } else if (kind < 84) {
        harness->action = "scroll by";
        is_scroll = true;
        viewport_row_count = random_row_count(state);
        view_scroll_by(view, layout, random_number(state), random_number(state), viewport_row_count,
                       random_row_count(state));
    } else if (kind < 86) {
        harness->action = "scroll to fraction";
        is_scroll = true;
        viewport_row_count = random_row_count(state);
        view_scroll_to_fraction(view, layout, (double)random_number(state) / 30.0, viewport_row_count);
    } else if (kind < 89) {
        harness->action = "scroll to caret";
        is_scroll = true;
        viewport_row_count = random_row_count(state);
        view_scroll_to_caret(view, layout, viewport_row_count, random_row_count(state));
    } else if (kind < 92) {
        harness->action = "layout";
        harness_set_random_layout(harness, state);
    } else if (kind < 94) {
        harness->action = "base";
        if (random_below(state, 3) == 0) {
            // Nothing is compared any more.
            array_clear(&harness->hunks);
            harness->layout.base_document = nullptr;
        } else {
            harness_create_random_base(harness, state);
        }
    } else {
        harness->action = "other view";
        View *other = &harness->other_view;
        uint64_t other_kind = random_below(state, 6);
        if (other_kind == 0) {
            view_select_range(other, document, random_offset(harness, state), random_offset(harness, state));
        } else if (other_kind == 1) {
            view_add_selection(other, document, random_offset(harness, state), random_offset(harness, state));
        } else if (other_kind == 2) {
            view_insert_text(other, document, &harness->options, random_typed(state));
        } else {
            ViewCommand command = (ViewCommand)random_below(state, (uint64_t)ViewCommand::Count);
            view_execute_command(other, document, layout, &harness->options, command, false, 3);
        }
    }
    if (getenv("CX_TEST_TRACE") != nullptr) {
        printf("seed %llu step %llu %s\n", (unsigned long long)harness->seed, (unsigned long long)harness->step,
               harness->action);
        fflush(stdout);
    }
    harness_follow_hunks(harness);
    harness_list_rows(harness);
    if (getenv("CX_TEST_TRACE") != nullptr) {
        printf("  listed\n");
        fflush(stdout);
    }
    if (is_scroll) check_scroll_limits(harness, viewport_row_count);
    // The other view is used as it is: only what it holds after following has to be right.
    if (random_below(state, 4) == 0) view_follow_document(&harness->other_view, document);
    bool is_right = true;
    if (harness->other_view.followed_change_sequence == document->change_sequence) {
        is_right = harness_check_view(harness, &harness->other_view);
    }
    view_follow_document(view, document);
    return harness_check_view(harness, view) && is_right;
}

// Every function with every kind of argument on every kind of text: whatever is called, the view
// stays as view.h says it always is.
static void test_view_always_holds() {
    Harness harness;
    harness_create(&harness);
    uint64_t seed_count = scaled(3000);
    for (uint64_t seed = first_seed(); seed < first_seed() + seed_count; seed += 1) {
        uint64_t state = seed * 0x9E3779B97F4A7C15ull + 1;
        harness.seed = seed;
        harness_open_random(&harness, &state, seed % 5 == 0 ? 400 : 60, seed % 3 == 0);
        harness_set_random_layout(&harness, &state);
        if (random_below(&state, 2) == 0) harness_create_random_base(&harness, &state);
        for (harness.step = 0; harness.step < 120; harness.step += 1) {
            if (!random_step(&harness, &state)) break;
        }
    }
    harness_destroy(&harness);
}

static bool document_equals(Harness *harness, const char *expected) {
    return string_equals(harness_read_document(harness), string_from_c_string(expected));
}

// view.h: each "\r\n", "\r" and "\n" of a pasted text becomes options->line_terminator, and with
// several selections and as many lines each selection receives one line.
static void test_paste_converts_line_terminators() {
    struct Case {
        const char *pasted;
        const char *with_newline;
        const char *with_carriage_return_newline;
        uint32_t line_count;
    };
    static const Case cases[] = {
        {"", "", "", 0},
        {"a", "a", "a", 1},
        {"a\rb", "a\nb", "a\r\nb", 2},
        {"a\rb\r\nc", "a\nb\nc", "a\r\nb\r\nc", 3},
        {"\r", "\n", "\r\n", 1},
        {"\r\r", "\n\n", "\r\n\r\n", 2},
        {"x\r\r\ny\n\rz", "x\n\ny\n\nz", "x\r\n\r\ny\r\n\r\nz", 5},
        {"\n\r", "\n\n", "\r\n\r\n", 2},
        {"\r\n\r", "\n\n", "\r\n\r\n", 2},
        {"one\r", "one\n", "one\r\n", 1},
        {"\xFF\r\xE6\xBC\n\xCC\x81", "\xFF\n\xE6\xBC\n\xCC\x81", "\xFF\r\n\xE6\xBC\r\n\xCC\x81", 3},
    };
    Harness harness;
    harness_create(&harness);
    for (uint64_t index = 0; index < sizeof(cases) / sizeof(cases[0]); index += 1) {
        const Case *test_case = &cases[index];
        for (uint32_t pass = 0; pass < 2; pass += 1) {
            const char *expected = pass == 0 ? test_case->with_newline : test_case->with_carriage_return_newline;
            harness_open_c_string(&harness, "");
            harness.options.line_terminator = pass == 0 ? string_literal("\n") : string_literal("\r\n");
            ViewResult result = view_paste_text(&harness.view, &harness.document, &harness.options,
                                                string_from_c_string(test_case->pasted), &harness.arena);
            CHECK(result == (test_case->pasted[0] == 0 ? ViewResult::NothingToDo : ViewResult::Ok));
            CHECK(document_equals(&harness, expected));
            CHECK(harness.view.selections.items[0].caret_offset == strlen(expected));

            // As many carets as lines, each in front of a line "|": every caret gets its line.
            if (test_case->line_count < 2) continue;
            array_clear(&harness.text);
            for (uint32_t line = 0; line < test_case->line_count; line += 1) text_append(&harness.text, "|\n");
            harness_open(&harness, {harness.text.items, harness.text.count});
            harness.options.line_terminator = pass == 0 ? string_literal("\n") : string_literal("\r\n");
            for (uint32_t line = 1; line < test_case->line_count; line += 1) {
                view_add_selection(&harness.view, &harness.document, line * 2, line * 2);
            }
            // Lines that are all empty leave every caret as it is.
            bool has_content = strspn(test_case->with_newline, "\n") < strlen(test_case->with_newline);
            CHECK(view_paste_text(&harness.view, &harness.document, &harness.options,
                                  string_from_c_string(test_case->pasted),
                                  &harness.arena) == (has_content ? ViewResult::Ok : ViewResult::NothingToDo));
            if (!has_content) continue;
            String text = harness_read_document(&harness);
            CHECK(text.size == strlen(test_case->with_newline) + test_case->line_count + 1);
            // Taking the "|" out again leaves the pasted lines, each ended by "\n".
            uint64_t kept_size = 0;
            uint64_t bar_count = 0;
            for (uint64_t offset = 0; offset < text.size; offset += 1) {
                if (text.data[offset] == '|') {
                    bar_count += 1;
                } else {
                    harness.text.items[kept_size] = text.data[offset];
                    kept_size += 1;
                }
            }
            CHECK(bar_count == test_case->line_count);
            CHECK(kept_size == strlen(test_case->with_newline) + 1);
            CHECK(kept_size > 0 && memcmp(harness.text.items, test_case->with_newline, kept_size - 1) == 0);
            CHECK(harness.view.selections.count == test_case->line_count);
        }
    }
    harness_destroy(&harness);
}

// The index among the rows of the document, ghost rows left out, of every row; INVALID_OFFSET for
// ghost rows. And the rows of the document in order.
static Array<uint64_t> document_row_indices;
static Array<uint64_t> document_rows;

static void list_document_rows(Harness *harness) {
    harness_list_rows(harness);
    if (document_rows.items == nullptr) {
        document_row_indices = array_create<uint64_t>(HARNESS_ROW_LIMIT);
        document_rows = array_create<uint64_t>(HARNESS_ROW_LIMIT);
    }
    array_clear(&document_row_indices);
    array_clear(&document_rows);
    for (uint64_t index = 0; index < harness->rows.count; index += 1) {
        bool is_ghost = harness->rows.items[index].position.is_ghost;
        *array_append(&document_row_indices) = is_ghost ? INVALID_OFFSET : document_rows.count;
        if (!is_ghost) *array_append(&document_rows) = index;
    }
}

// The document row that shows a caret, by a search through the rows in order.
static uint64_t caret_document_row(Harness *harness, const Selection *selection) {
    RowPosition position = layout_row_at_offset(&harness->layout, selection->caret_offset, selection->is_caret_at_row_end);
    uint64_t low = 0;
    uint64_t high = document_rows.count;
    while (high - low > 1) {
        uint64_t middle = low + (high - low) / 2;
        RowPosition middle_position = harness->rows.items[document_rows.items[middle]].position;
        bool is_at_or_before = middle_position.line != position.line ? middle_position.line < position.line
                                                                     : (middle_position.segment != position.segment
                                                                            ? middle_position.segment < position.segment
                                                                            : middle_position.row <= position.row);
        if (is_at_or_before) {
            low = middle;
        } else {
            high = middle;
        }
    }
    CHECK(row_positions_equal(harness->rows.items[document_rows.items[low]].position, position));
    return low;
}

static uint64_t slowest_page_nanoseconds;

// MovePageUp or MovePageDown with the carets the view has: the page view.h defines, worked out
// from the rows, and every caret that many rows on at its cell, or at the end it ran into.
static void check_page_movement(Harness *harness, bool is_down, bool should_extend_selection, uint32_t page_row_count) {
    static uint64_t caret_rows[VIEW_SELECTION_LIMIT];
    static uint32_t distances[VIEW_SELECTION_LIMIT];
    static Selection expected[VIEW_SELECTION_LIMIT];
    View *view = &harness->view;
    const Layout *layout = &harness->layout;
    view_follow_document(view, &harness->document);
    list_document_rows(harness);
    uint64_t count = view->selections.count;
    uint32_t wanted_row_count = clamp<uint32_t>(page_row_count, 1, VIEW_ROW_COUNT_LIMIT);
    uint64_t work_left = VIEW_PAGE_WORK_LIMIT / 2;
    for (uint64_t index = 0; index < count; index += 1) {
        caret_rows[index] = caret_document_row(harness, &view->selections.items[index]);
        distances[index] = wanted_row_count;
        if (index == 0) continue;
        uint64_t row_distance = caret_rows[index] - caret_rows[index - 1];
        uint64_t line_distance = harness->rows.items[document_rows.items[caret_rows[index]]].position.line -
                                 harness->rows.items[document_rows.items[caret_rows[index - 1]]].position.line;
        uint64_t walk_limit = minimum<uint64_t>(wanted_row_count, work_left / (count - index));
        if (line_distance >= walk_limit) continue;
        work_left -= minimum(row_distance, walk_limit);
        if (row_distance <= walk_limit) distances[index] = (uint32_t)row_distance;
    }
    uint32_t page = wanted_row_count;
    for (; page > 1; page -= 1) {
        uint64_t work = 0;
        for (uint64_t index = 0; index < count; index += 1) work += minimum(distances[index], page);
        if (work <= VIEW_PAGE_WORK_LIMIT / 2) break;
    }

    static uint8_t buffer[SEGMENT_SIZE_LIMIT];
    uint64_t expected_count = 0;
    uint32_t expected_main_index = 0;
    for (uint64_t index = 0; index < count; index += 1) {
        const Selection *selection = &view->selections.items[index];
        const Row *row = &harness->rows.items[document_rows.items[caret_rows[index]]];
        uint32_t cell = selection->preferred_cell;
        if (!selection->has_preferred_cell) {
            cell = layout_cell_at_offset(layout, layout_row_text(layout, row, buffer),
                                         (uint32_t)(selection->caret_offset - row->start_offset));
        }
        Selection moved = {};
        bool is_at_edge = is_down ? caret_rows[index] + page >= document_rows.count : caret_rows[index] < page;
        if (is_at_edge) {
            moved.caret_offset = is_down ? harness->document.size : 0;
        } else {
            const Row *target =
                &harness->rows.items[document_rows.items[is_down ? caret_rows[index] + page : caret_rows[index] - page]];
            moved.caret_offset =
                target->start_offset + layout_offset_at_cell(layout, layout_row_text(layout, target, buffer), (float)cell);
            moved.is_caret_at_row_end = moved.caret_offset == target->end_offset && !target->is_line_end;
            moved.preferred_cell = cell;
            moved.has_preferred_cell = true;
        }
        moved.anchor_offset = should_extend_selection ? selection->anchor_offset : moved.caret_offset;
        // Joined with the one before it when they overlap or touch.
        uint64_t start_offset = minimum(moved.anchor_offset, moved.caret_offset);
        uint64_t end_offset = maximum(moved.anchor_offset, moved.caret_offset);
        if (expected_count > 0) {
            Selection *last = &expected[expected_count - 1];
            uint64_t last_end_offset = maximum(last->anchor_offset, last->caret_offset);
            if (start_offset <= last_end_offset) {
                bool is_main = index == view->main_selection_index;
                bool is_caret_at_end =
                    is_main ? moved.caret_offset >= moved.anchor_offset : last->caret_offset >= last->anchor_offset;
                uint64_t joined_start_offset = minimum(minimum(last->anchor_offset, last->caret_offset), start_offset);
                uint64_t joined_end_offset = maximum(last_end_offset, end_offset);
                Selection source = is_main ? moved : *last;
                Selection joined = {};
                joined.anchor_offset = is_caret_at_end ? joined_start_offset : joined_end_offset;
                joined.caret_offset = is_caret_at_end ? joined_end_offset : joined_start_offset;
                if (joined.caret_offset == source.caret_offset) {
                    joined.is_caret_at_row_end = source.is_caret_at_row_end;
                    joined.preferred_cell = source.preferred_cell;
                    joined.has_preferred_cell = source.has_preferred_cell;
                }
                *last = joined;
                if (is_main) expected_main_index = (uint32_t)(expected_count - 1);
                continue;
            }
        }
        if (index == view->main_selection_index) expected_main_index = (uint32_t)expected_count;
        expected[expected_count] = moved;
        expected_count += 1;
    }
    uint64_t top_index = harness_row_index(harness, view_top_row(view, layout));
    float top_row_fraction = view->scroll.top_row_fraction;

    uint64_t start_nanoseconds = thread_time_nanoseconds();
    ViewResult result = view_execute_command(view, &harness->document, layout, &harness->options,
                                             is_down ? ViewCommand::MovePageDown : ViewCommand::MovePageUp,
                                             should_extend_selection, page_row_count);
    slowest_page_nanoseconds = maximum(slowest_page_nanoseconds, thread_time_nanoseconds() - start_nanoseconds);
    uint64_t failure_count = test_failure_count;
    CHECK(result != ViewResult::Refused);
    CHECK(view->selections.count == expected_count);
    CHECK(view->main_selection_index == expected_main_index);
    for (uint64_t index = 0; index < expected_count && index < view->selections.count; index += 1) {
        const Selection *selection = &view->selections.items[index];
        CHECK(selection->anchor_offset == expected[index].anchor_offset);
        CHECK(selection->caret_offset == expected[index].caret_offset);
        CHECK(selection->is_caret_at_row_end == expected[index].is_caret_at_row_end);
        CHECK(selection->has_preferred_cell == expected[index].has_preferred_cell);
        CHECK(!selection->has_preferred_cell || selection->preferred_cell == expected[index].preferred_cell);
    }
    // The view scrolls by the same rows, as far as the limits of scrolling let it.
    uint64_t new_top_index = harness_row_index(harness, view_top_row(view, layout));
    uint64_t middle_row = wanted_row_count / 2;
    uint64_t last_top_index = harness->rows.count - 1 > middle_row ? harness->rows.count - 1 - middle_row : 0;
    uint64_t moved_top_index =
        is_down ? minimum(top_index + page, harness->rows.count - 1) : top_index - minimum<uint64_t>(top_index, page);
    uint64_t expected_top_index = minimum(moved_top_index, last_top_index);
    CHECK(new_top_index == expected_top_index);
    if (expected_top_index == top_index + page) CHECK(view->scroll.top_row_fraction == top_row_fraction);
    if (getenv("CX_TEST_TRACE") != nullptr) {
        printf("  %llu carets, page_row_count %u: page %u\n", (unsigned long long)count, page_row_count, page);
    }
    if (test_failure_count != failure_count) {
        printf("  page movement: %llu carets, page_row_count %u, page %u, %s, top %llu -> %llu, expected %llu\n",
               (unsigned long long)count, page_row_count, page, is_down ? "down" : "up", (unsigned long long)top_index,
               (unsigned long long)new_top_index, (unsigned long long)expected_top_index);
        harness_report(harness, "page movement");
    }
}

// Lines "<number> text", every `long_line_interval`th one long enough for a hundred wrapped rows, or
// each one for three with an interval of 1.
static void open_numbered_lines(Harness *harness, uint64_t line_count, uint64_t long_line_interval) {
    array_clear(&harness->text);
    char line[64];
    for (uint64_t index = 0; index < line_count; index += 1) {
        snprintf(line, sizeof(line), "%llu some text\n", (unsigned long long)index);
        text_append(&harness->text, line);
        if (long_line_interval != 0 && index % long_line_interval == long_line_interval - 1) {
            harness->text.count -= 1;
            for (uint32_t word = 0; word < (long_line_interval == 1 ? 6u : 400u); word += 1) {
                text_append(&harness->text, " word");
            }
            text_append(&harness->text, "\n");
        }
    }
    harness_open(harness, {harness->text.items, harness->text.count});
}

static void add_carets(Harness *harness, uint64_t first_offset, uint64_t distance, uint64_t count) {
    view_select_range(&harness->view, &harness->document, first_offset, first_offset);
    for (uint64_t index = 1; index < count; index += 1) {
        uint64_t offset = first_offset + index * distance;
        if (view_add_selection(&harness->view, &harness->document, offset, offset) != ViewResult::Ok) break;
    }
}

// The page that VIEW_PAGE_WORK_LIMIT leaves: whole for carets that stand close together, shortened
// for carets that are far apart, in lines and in the rows of wrapped lines.
static void test_page_work_limit() {
    Harness harness;
    harness_create(&harness);
    bool is_slow = !IS_OPTIMIZED || memory_is_guarded();
    uint64_t line_count = is_slow ? 30000 : 120000;
    uint64_t caret_limit = is_slow ? 2500 : VIEW_SELECTION_LIMIT;
    static const uint32_t page_row_counts[] = {50, 4096, 0, 1, 7, 600, UINT32_MAX};
    uint32_t page_count = IS_OPTIMIZED ? 7 : 3;
    static const char *const scenario_names[] = {
        "a column of carets, line by line",   "carets spread over all lines",          "700 carets, each 61 lines on",
        "several carets in each wrapped row", "carets with wrapped rows between them", "40 carets far apart, then a column",
        "the most rows walked, wrapped",
    };
    for (uint32_t scenario = 0; scenario < 7; scenario += 1) {
        slowest_page_nanoseconds = 0;
        uint64_t row_nanoseconds = 0;
        for (uint32_t page_index = 0; page_index < page_count; page_index += 1) {
            for (uint32_t direction = 0; direction < 2; direction += 1) {
                open_numbered_lines(&harness, line_count, scenario == 4 || scenario == 5 ? 50 : (scenario == 6 ? 1 : 0));
                harness.seed = scenario;
                harness.step = page_index;
                if (scenario >= 3) harness.layout.wrap_cell_count = 20;
                uint64_t middle_offset = harness.document.size / 2;
                if (scenario == 0) add_carets(&harness, middle_offset, 16, caret_limit);       // a column, line by line
                if (scenario == 1) add_carets(&harness, 1000, harness.document.size / (caret_limit + 1), caret_limit);
                if (scenario == 2) add_carets(&harness, middle_offset, 16 * 61, 700);          // 61 lines apart
                if (scenario == 3) add_carets(&harness, middle_offset, 7, caret_limit);        // several in a row
                // Wrapped rows between: a long line to lay out for most carets, which is work that
                // VIEW_WORK_LIMIT leaves room for at an eighth of the carets.
                if (scenario == 4) add_carets(&harness, 2000, 1500, caret_limit / 8);
                // Fewer lines than a page apart, and more rows: walked for in vain, and then a page each.
                if (scenario == 6) add_carets(&harness, 1000, 1410, 600);
                if (scenario == 5) {
                    add_carets(&harness, 1000, 30000, 40);
                    for (uint64_t index = 0; index < caret_limit / 2; index += 1) {
                        uint64_t offset = middle_offset + index * 16;
                        view_add_selection(&harness.view, &harness.document, offset, offset);
                    }
                }
                view_scroll_to_caret(&harness.view, &harness.layout, 50, 80);
                if (page_index == 0 && direction == 0) {
                    uint64_t start_nanoseconds = thread_time_nanoseconds();
                    view_execute_command(&harness.view, &harness.document, &harness.layout, &harness.options,
                                         ViewCommand::MoveDown, false, 0);
                    row_nanoseconds = thread_time_nanoseconds() - start_nanoseconds;
                }
                check_page_movement(&harness, direction == 0, page_index % 3 == 2, page_row_counts[page_index]);
                check_page_movement(&harness, direction == 0, false, page_row_counts[page_index]);
                check_page_movement(&harness, direction != 0, false, page_row_counts[page_index]);
            }
        }
        if (IS_OPTIMIZED && !memory_is_guarded()) {
            printf("  measured: slowest page movement, %-40s %8.2f ms, MoveDown %8.2f ms\n", scenario_names[scenario],
                   (double)slowest_page_nanoseconds / 1e6, (double)row_nanoseconds / 1e6);
        }
    }
    harness_destroy(&harness);
}

static Model model;

static void print_selections(const char *name, const Selection *selections, uint64_t count, uint32_t main_index) {
    printf("    %s (main %u):", name, main_index);
    for (uint64_t index = 0; index < count && index < 10; index += 1) {
        printf(" %llu-%llu%s", (unsigned long long)selections[index].anchor_offset,
               (unsigned long long)selections[index].caret_offset, selections[index].is_caret_at_row_end ? "e" : "");
    }
    printf("\n");
}

// The view against the model: the bytes of the document, every selection, the main one.
static bool check_against_model(Harness *harness, ViewResult result, ViewResult expected) {
    uint64_t failure_count = test_failure_count;
    const View *view = &harness->view;
    const ModelState *state = &model.state;
    CHECK(result == expected);
    String text = harness_read_document(harness);
    CHECK(string_equals(text, {state->text.items, state->text.count}));
    CHECK(view->selections.count == state->selections.count);
    CHECK(view->main_selection_index == state->main_index);
    for (uint64_t index = 0; index < state->selections.count && index < view->selections.count; index += 1) {
        const Selection *selection = &view->selections.items[index];
        const Selection *modelled = &state->selections.items[index];
        CHECK(selection_start(selection) == selection_start(modelled));
        CHECK(selection_end(selection) == selection_end(modelled));
        if (model.has_joined) continue;
        CHECK(selection->caret_offset == modelled->caret_offset);
        CHECK(selection->has_preferred_cell == modelled->has_preferred_cell);
        CHECK(!selection->has_preferred_cell || selection->preferred_cell == modelled->preferred_cell);
        RowPosition row = layout_row_at_offset(&harness->layout, selection->caret_offset, selection->is_caret_at_row_end);
        RowPosition modelled_row =
            layout_row_at_offset(&harness->layout, modelled->caret_offset, modelled->is_caret_at_row_end);
        CHECK(row_positions_equal(row, modelled_row));
    }
    // view.h leaves open which way a joined selection points and what its caret keeps.
    if (model.has_joined && test_failure_count == failure_count) {
        memcpy(model.state.selections.items, view->selections.items, view->selections.count * sizeof(Selection));
    }
    if (test_failure_count != failure_count) {
        harness_report(harness, "the view differs from the model");
        printf("    result %u, expected %u; document %llu bytes, model %llu\n", (uint32_t)result, (uint32_t)expected,
               (unsigned long long)text.size, (unsigned long long)state->text.count);
        print_selections("view ", view->selections.items, view->selections.count, view->main_selection_index);
        print_selections("model", state->selections.items, state->selections.count, state->main_index);
    }
    return test_failure_count == failure_count;
}

static bool is_edit_command(ViewCommand command) {
    return command >= ViewCommand::DeleteLeft && command <= ViewCommand::DuplicateLines;
}

static char action_name[64];

// One random call on the view and on the model; false when they differ afterwards.
static bool model_step(Harness *harness, uint64_t *state) {
    static ModelState before;
    View *view = &harness->view;
    Document *document = &harness->document;
    const ViewOptions *options = &harness->options;
    model_state_copy(&before, &model.state);
    ViewResult result = ViewResult::Ok;
    ViewResult expected = ViewResult::Ok;
    ViewEditKind edit_kind = ViewEditKind::None;   // of an edit that the model applied
    ViewEditKind run_kind = model.run_kind;
    bool should_snap_carets_behind = false;
    model.has_joined = false;
    model.run_kind = ViewEditKind::None;
    uint64_t kind = random_below(state, 100);
    if (kind < 62) {
        ViewCommand command = (ViewCommand)random_below(state, (uint64_t)ViewCommand::Count + 1);
        if (kind < 12) command = (ViewCommand)(random_below(state, 14));
        bool should_extend_selection = random_below(state, 3) == 0;
        uint32_t page_row_count = (uint32_t)random_below(state, 6);
        snprintf(action_name, sizeof(action_name), "command %u%s", (uint32_t)command,
                 should_extend_selection ? " extending" : "");
        if (command <= ViewCommand::MoveDocumentEnd) {
            expected = model_move(&model, harness, command, should_extend_selection, page_row_count);
        } else if (command <= ViewCommand::KeepMainSelection) {
            expected = model_change_selections(&model, harness, command);
        } else if (command <= ViewCommand::DeleteToLineEnd) {
            expected = model_delete(&model, harness, command);
            edit_kind = command == ViewCommand::DeleteLeft
                            ? ViewEditKind::DeletingLeft
                            : (command == ViewCommand::DeleteRight ? ViewEditKind::DeletingRight : ViewEditKind::Other);
            // A command that finds nothing to remove does not end the run of its own kind.
            if (expected == ViewResult::NothingToDo && run_kind == edit_kind && edit_kind != ViewEditKind::Other) {
                model.run_kind = run_kind;
            }
        } else if (command == ViewCommand::InsertLineTerminator) {
            expected = model_insert_line_terminator(&model, options);
            edit_kind = ViewEditKind::Other;
            should_snap_carets_behind = true;
        } else if (command <= ViewCommand::ToggleLineComment) {
            bool has_only_carets = true;
            for (uint64_t index = 0; index < model.state.selections.count; index += 1) {
                has_only_carets &=
                    model.state.selections.items[index].anchor_offset == model.state.selections.items[index].caret_offset;
            }
            if (command == ViewCommand::Indent && has_only_carets) {
                expected = model_indent_carets(&model, harness, options);
                should_snap_carets_behind = true;
            } else {
                expected = model_change_line_starts(&model, options, command);
            }
            edit_kind = ViewEditKind::Other;
        } else if (command <= ViewCommand::DuplicateLines) {
            expected = model_move_lines(&model, options, command);
            edit_kind = ViewEditKind::Other;
        } else if (command == ViewCommand::Undo || command == ViewCommand::Redo) {
            expected = model_undo(&model, command == ViewCommand::Redo);
        } else {
            expected = ViewResult::NothingToDo;
            model.run_kind = run_kind;
        }
        if (is_edit_command(command) || command <= ViewCommand::KeepMainSelection) {
            bool keeps_preferred_cells = command == ViewCommand::MoveUp || command == ViewCommand::MoveDown ||
                                         command == ViewCommand::MovePageUp || command == ViewCommand::MovePageDown ||
                                         command == ViewCommand::AddCaretAbove || command == ViewCommand::AddCaretBelow;
            for (uint64_t index = 0; index < model.state.selections.count && !keeps_preferred_cells; index += 1) {
                model.state.selections.items[index].has_preferred_cell = false;
            }
        }
        result = view_execute_command(view, document, &harness->layout, options, command, should_extend_selection,
                                      page_row_count);
    } else if (kind < 78) {
        String text = random_typed(state);
        snprintf(action_name, sizeof(action_name), "insert of %llu bytes", (unsigned long long)text.size);
        expected = model_insert_text(&model, text);
        edit_kind = text.size > 0 ? ViewEditKind::Typing : ViewEditKind::Other;
        should_snap_carets_behind = true;
        result = view_insert_text(view, document, options, text);
    } else if (kind < 84) {
        static const char *const pasted[] = {"",        "one",         "one\ntwo", "a\rb\r\nc", "\n",     "\r",
                                             "1\n2\n3", "1\r2\r\n3\n", "x\r\r\ny", "\r\n\r\n",  "p\nq\n", "\xCC\x81\n\xE6"};
        String text = string_from_c_string(pasted[random_below(state, 12)]);
        snprintf(action_name, sizeof(action_name), "paste of %llu bytes", (unsigned long long)text.size);
        String copied = {};
        uint64_t used_size = harness->arena.used_size;
        CHECK(view_copy_text(view, document, options, &harness->arena, &copied));
        CHECK(string_equals(copied, model_copy(&model, options)));
        arena_rewind(&harness->arena, used_size);
        expected = model_paste(&model, options, text);
        edit_kind = ViewEditKind::Other;
        should_snap_carets_behind = true;
        result = view_paste_text(view, document, options, text, &harness->arena);
        CHECK(harness->arena.used_size == used_size);
    } else if (kind < 92) {
        bool should_add = random_below(state, 3) != 0;
        uint64_t start_offset = random_offset(harness, state);
        uint64_t end_offset = random_below(state, 2) == 0 ? start_offset : random_offset(harness, state);
        snprintf(action_name, sizeof(action_name), "%s %llu-%llu", should_add ? "add" : "select",
                 (unsigned long long)start_offset, (unsigned long long)end_offset);
        model_select(&model, harness, start_offset, end_offset, should_add);
        if (should_add) {
            result = view_add_selection(view, document, start_offset, end_offset);
        } else {
            view_select_range(view, document, start_offset, end_offset);
        }
    } else if (kind < 97) {
        snprintf(action_name, sizeof(action_name), "layout");
        harness_set_random_layout(harness, state);
        if (random_below(state, 3) == 0) harness_create_random_base(harness, state);
        model.run_kind = run_kind;
    } else {
        snprintf(action_name, sizeof(action_name), "begin undo group");
        view_begin_undo_group(view, document);
    }
    harness->action = action_name;
    harness_follow_hunks(harness);
    harness_list_rows(harness);
    bool is_applied = expected == ViewResult::Ok && edit_kind != ViewEditKind::None;
    if (is_applied) model_snap(&model, harness, should_snap_carets_behind);
    bool is_right = check_against_model(harness, result, expected) && harness_check_view(harness, view);
    if (is_applied) {
        bool is_run = edit_kind != ViewEditKind::Other;
        model_history_record(&model, &before, is_run && edit_kind == run_kind);
        model.run_kind = edit_kind;
    }
    return is_right;
}

// Random calls on texts with clusters of every kind, each compared with the model.
static void test_view_against_model() {
    Harness harness;
    harness_create(&harness);
    uint64_t seed_count = scaled(4000);
    for (uint64_t seed = first_seed(); seed < first_seed() + seed_count; seed += 1) {
        uint64_t state = seed * 0x9E3779B97F4A7C15ull + 7;
        harness.seed = seed;
        harness_open_random(&harness, &state, seed % 4 == 0 ? 300 : 40, false);
        harness_set_random_layout(&harness, &state);
        if (random_below(&state, 3) == 0) harness_create_random_base(&harness, &state);
        harness.options.should_indent_with_spaces = random_below(&state, 3) != 0;
        harness.options.indent_width = (uint32_t)random_below(&state, 6);
        if (random_below(&state, 4) == 0) harness.options.line_terminator = string_literal("\r\n");
        if (random_below(&state, 6) == 0) harness.options.line_comment_prefix = string_literal("#");
        if (random_below(&state, 12) == 0) harness.options.line_comment_prefix = {};
        model_open(&model, harness_read_document(&harness));
        harness_list_rows(&harness);
        for (harness.step = 0; harness.step < 150; harness.step += 1) {
            if (!model_step(&harness, &state)) break;
        }
    }
    harness_destroy(&harness);
}

static uint64_t hash_bytes(uint64_t hash, const void *bytes, uint64_t size) {
    const uint8_t *data = (const uint8_t *)bytes;
    for (uint64_t index = 0; index < size; index += 1) hash = (hash ^ data[index]) * 0x100000001B3ull;
    return hash;
}

// Everything a Refused call must leave alone, as one number: the document's bytes and counters, the
// selections, the undo records with their selections, the scroll position and the rest of the view.
static uint64_t hash_everything(Harness *harness) {
    const View *view = &harness->view;
    const Document *document = &harness->document;
    uint64_t hash = 0xCBF29CE484222325ull;
    static uint8_t buffer[1 << 16];
    for (uint64_t offset = 0; offset < document->size; offset += sizeof(buffer)) {
        uint64_t size = minimum<uint64_t>(sizeof(buffer), document->size - offset);
        document_read(document, offset, buffer, size);
        hash = hash_bytes(hash, buffer, size);
    }
    uint64_t numbers[] = {document->size,
                          document->newline_count,
                          document->change_sequence,
                          document->state_id,
                          document->piece_count,
                          document->applied_undo_record_count,
                          document->undo_records.count,
                          document->undo_pieces.count,
                          document->changes.count,
                          document->added.size,
                          (uint64_t)document->is_undo_unfinished,
                          (uint64_t)document->is_redo_unfinished,
                          view->selections.count,
                          view->main_selection_index,
                          view->scroll.top_offset,
                          view->scroll.top_ghost_offset,
                          (uint64_t)view->scroll.is_top_ghost,
                          view->followed_change_sequence,
                          view->undo_group,
                          view->undo_group_edit_count,
                          (uint64_t)view->last_edit_kind,
                          view->last_edit_nanoseconds,
                          view->undo_records.count,
                          view->undo_selections.count,
                          view->pointer_anchor_start_offset,
                          view->pointer_anchor_end_offset,
                          view->pointer_press_count,
                          view->scratch.used_size};
    hash = hash_bytes(hash, numbers, sizeof(numbers));
    hash = hash_bytes(hash, &view->scroll.top_row_fraction, sizeof(float));
    hash = hash_bytes(hash, &view->scroll.first_cell, sizeof(float));
    for (uint64_t index = 0; index < view->selections.count; index += 1) {
        const Selection *selection = &view->selections.items[index];
        uint64_t fields[] = {selection->anchor_offset, selection->caret_offset, selection->preferred_cell,
                             selection->has_preferred_cell, selection->is_caret_at_row_end};
        hash = hash_bytes(hash, fields, sizeof(fields));
    }
    for (uint64_t index = 0; index < view->undo_selections.count; index += 1) {
        const Selection *selection = &view->undo_selections.items[index];
        uint64_t fields[] = {selection->anchor_offset, selection->caret_offset, selection->is_caret_at_row_end};
        hash = hash_bytes(hash, fields, sizeof(fields));
    }
    for (uint64_t index = 0; index < view->undo_records.count; index += 1) {
        const ViewUndoRecord *record = &view->undo_records.items[index];
        uint64_t fields[] = {
            record->undo_group,           record->first_selection,       record->selection_count,
            record->main_selection_index, record->selection_count_after, record->main_selection_index_after};
        hash = hash_bytes(hash, fields, sizeof(fields));
    }
    return hash;
}

static uint64_t hash_selection_offsets(const View *view) {
    uint64_t hash = view->main_selection_index;
    for (uint64_t index = 0; index < view->selections.count; index += 1) {
        hash = hash_bytes(hash, &view->selections.items[index].anchor_offset, sizeof(uint64_t));
        hash = hash_bytes(hash, &view->selections.items[index].caret_offset, sizeof(uint64_t));
    }
    return hash;
}

// Calls every command and every other function that can answer Refused; returns how many did, and
// checks for each of those that nothing at all has changed. `first_command` leaves the movement and
// selection commands out where they would succeed.
static uint32_t check_refused_calls(Harness *harness, ViewCommand first_command, bool is_undo_refused) {
    View *view = &harness->view;
    Document *document = &harness->document;
    uint32_t refused_count = 0;
    view_follow_document(view, document);
    for (uint32_t number = (uint32_t)first_command; number < (uint32_t)ViewCommand::Count + 2; number += 1) {
        ViewCommand command = (ViewCommand)number;
        if ((command == ViewCommand::Undo || command == ViewCommand::Redo) && !is_undo_refused) continue;
        uint64_t hash = hash_everything(harness);
        uint64_t used_size = harness->arena.used_size;
        ViewResult result = ViewResult::Ok;
        if (number < (uint32_t)ViewCommand::Count) {
            result = view_execute_command(view, document, &harness->layout, &harness->options, command, number % 2 == 0, 3);
        } else if (number == (uint32_t)ViewCommand::Count) {
            result = view_insert_text(view, document, &harness->options, string_literal("x"));
        } else {
            result = view_paste_text(view, document, &harness->options, string_literal("y\nz"), &harness->arena);
        }
        CHECK(harness->arena.used_size == used_size);
        if (result != ViewResult::Refused) continue;
        refused_count += 1;
        bool is_unchanged = hash_everything(harness) == hash;
        CHECK(is_unchanged);
        if (!is_unchanged) printf("  call %u was Refused and changed something\n", number);
    }
    return refused_count;
}

// Every way to Refused that view.h names, each with nothing changed.
static void test_refused_changes_nothing() {
    Harness harness;
    harness_create(&harness);
    View *view = &harness.view;
    Document *document = &harness.document;
    const uint32_t all_command_count = (uint32_t)ViewCommand::Count + 2;

    // An undo that is not finished: 10000 edits are more than one step reverts.
    open_numbered_lines(&harness, 20000, 0);
    add_carets(&harness, 3, 30, VIEW_SELECTION_LIMIT);
    CHECK(view->selections.count == VIEW_SELECTION_LIMIT);
    view_execute_command(view, document, &harness.layout, &harness.options, ViewCommand::MoveDown, false, 0);
    uint64_t selections_hash = hash_selection_offsets(view);
    CHECK(view_insert_text(view, document, &harness.options, string_literal("typed")) == ViewResult::Ok);
    uint64_t typed_selections_hash = hash_selection_offsets(view);
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        ViewCommand command = pass == 0 ? ViewCommand::Undo : ViewCommand::Redo;
        ViewCommand other = pass == 0 ? ViewCommand::Redo : ViewCommand::Undo;
        uint32_t step_count = 1;
        ViewResult result = view_execute_command(view, document, &harness.layout, &harness.options, command, false, 0);
        while (result == ViewResult::Unfinished && step_count < 10) {
            // Everything but the same command is Refused, the other of the two included.
            CHECK(check_refused_calls(&harness, ViewCommand::MoveLeft, false) == all_command_count - 2);
            uint64_t hash = hash_everything(&harness);
            CHECK(view_execute_command(view, document, &harness.layout, &harness.options, other, false, 0) ==
                  ViewResult::Refused);
            CHECK(hash_everything(&harness) == hash);
            harness_follow_hunks(&harness);
            harness_list_rows(&harness);
            CHECK(harness_check_view(&harness, view));
            result = view_execute_command(view, document, &harness.layout, &harness.options, command, false, 0);
            step_count += 1;
        }
        CHECK(result == ViewResult::Ok);
        CHECK(step_count == (VIEW_SELECTION_LIMIT + VIEW_UNDO_STEP_EDIT_LIMIT - 1) / VIEW_UNDO_STEP_EDIT_LIMIT);
        // The selections from before the group, and after the redo the ones from after it.
        CHECK(hash_selection_offsets(view) == (pass == 0 ? selections_hash : typed_selections_hash));
        CHECK(view->selections.count == VIEW_SELECTION_LIMIT);
    }

    // VIEW_SELECTION_LIMIT: no further selection, by command, by function or by the pointer.
    uint64_t hash = hash_everything(&harness);
    CHECK(view_execute_command(view, document, &harness.layout, &harness.options, ViewCommand::AddCaretBelow, false, 0) ==
          ViewResult::Refused);
    CHECK(view_execute_command(view, document, &harness.layout, &harness.options, ViewCommand::AddCaretAbove, false, 0) ==
          ViewResult::Refused);
    CHECK(view_add_selection(view, document, 0, 0) == ViewResult::Refused);
    CHECK(hash_everything(&harness) == hash);
    uint8_t press_count = view->pointer_press_count;
    view_press_pointer(view, document, &harness.layout, {0, 0, 0, false}, 0.0f, 1, false, true);
    view_move_pointer(view, document, &harness.layout, {5, 0, 0, false}, 3.0f);
    view->pointer_press_count = press_count;
    CHECK(hash_everything(&harness) == hash);

    // More lines than one call can edit, touched by VIEW_SELECTION_LIMIT selections of 7 lines each:
    // the three commands that edit every touched line are Refused, the others are not.
    open_numbered_lines(&harness, 90000, 0);
    view_select_range(view, document, 0, 16 * 6);
    for (uint64_t index = 1; index < VIEW_SELECTION_LIMIT; index += 1) {
        view_add_selection(view, document, index * 16 * 8, index * 16 * 8 + 16 * 6);
    }
    CHECK(view->selections.count == VIEW_SELECTION_LIMIT);
    static const ViewCommand line_commands[] = {ViewCommand::Indent, ViewCommand::Outdent, ViewCommand::ToggleLineComment};
    for (uint32_t index = 0; index < 3; index += 1) {
        hash = hash_everything(&harness);
        CHECK(view_execute_command(view, document, &harness.layout, &harness.options, line_commands[index], false, 0) ==
              ViewResult::Refused);
        CHECK(hash_everything(&harness) == hash);
    }
    CHECK(view_execute_command(view, document, &harness.layout, &harness.options, ViewCommand::MoveLinesDown, false, 0) ==
          ViewResult::Ok);
    CHECK(view_execute_command(view, document, &harness.layout, &harness.options, ViewCommand::DuplicateLines, false, 0) ==
          ViewResult::Ok);
    // One selection over exactly as many lines as a call can edit, and over one more.
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        open_numbered_lines(&harness, 80000, 0);
        uint64_t last_line = DOCUMENT_EDITS_PER_CALL_LIMIT - 1 + pass;
        view_select_range(view, document, 3, document_line_range(document, last_line).start_offset + 1);
        hash = hash_everything(&harness);
        ViewResult result =
            view_execute_command(view, document, &harness.layout, &harness.options, ViewCommand::Indent, false, 0);
        CHECK(result == (pass == 0 ? ViewResult::Ok : ViewResult::Refused));
        CHECK((hash_everything(&harness) == hash) == (pass == 1));
        if (pass == 0) CHECK(document->changes.count == DOCUMENT_EDITS_PER_CALL_LIMIT);
    }

    // A paste that does not fit the scratch, and a copy that does not fit the arena.
    open_numbered_lines(&harness, 100, 0);
    view_select_range(view, document, 5, 40);
    Arena small_arena = arena_create(1 << 16);
    uint64_t pasted_size = small_arena.reserved_size - 100;
    uint8_t *pasted = arena_allocate(&harness.arena, pasted_size + 200, 1);
    memset(pasted, '\n', pasted_size + 200);
    ASSERT(arena_allocate(&small_arena, 7, 1) != nullptr);
    harness.options.line_terminator = string_literal("\r\n");
    hash = hash_everything(&harness);
    uint64_t size_before = document->size;
    CHECK(view_paste_text(view, document, &harness.options, {pasted, pasted_size}, &small_arena) == ViewResult::Refused);
    CHECK(hash_everything(&harness) == hash && small_arena.used_size == 7);
    harness.options.line_terminator = string_literal("\n");
    CHECK(view_paste_text(view, document, &harness.options, {pasted, pasted_size}, &small_arena) == ViewResult::Ok);
    CHECK(small_arena.used_size == 7);
    CHECK(document->size == size_before - 35 + pasted_size);
    view_execute_command(view, document, &harness.layout, &harness.options, ViewCommand::SelectAll, false, 0);
    String copied = {(const uint8_t *)"?", 1};
    CHECK(!view_copy_text(view, document, &harness.options, &small_arena, &copied));
    CHECK(copied.size == 0 && small_arena.used_size == 7);
    CHECK(view_copy_text(view, document, &harness.options, &harness.arena, &copied) && copied.size == document->size);
    // Twice the room of line terminators that shrink to half still fits; one pair more is Refused
    // without a look at the text, which here is not even memory.
    view_select_range(view, document, 0, 0);
    uint64_t room = small_arena.reserved_size - small_arena.used_size;
    uint8_t *pairs = arena_allocate(&harness.arena, 2 * room, 1);
    ASSERT(pairs != nullptr);
    for (uint64_t index = 0; index < 2 * room; index += 1) pairs[index] = index % 2 == 0 ? '\r' : '\n';
    size_before = document->size;
    CHECK(view_paste_text(view, document, &harness.options, {pairs, 2 * room}, &small_arena) == ViewResult::Ok);
    CHECK(document->size == size_before + room && small_arena.used_size == 7);
    hash = hash_everything(&harness);
    CHECK(view_paste_text(view, document, &harness.options, {(const uint8_t *)4096, 2 * room + 2}, &small_arena) ==
          ViewResult::Refused);
    CHECK(hash_everything(&harness) == hash && small_arena.used_size == 7);
    arena_destroy(&small_arena);
    // A text that the document could never hold is not even looked at.
    hash = hash_everything(&harness);
    CHECK(view_insert_text(view, document, &harness.options, {pasted, DOCUMENT_ADDED_SIZE_LIMIT + 1}) ==
          ViewResult::Refused);
    CHECK(view_paste_text(view, document, &harness.options, {pasted, DOCUMENT_ADDED_SIZE_LIMIT + 1}, &harness.arena) ==
          ViewResult::Refused);
    CHECK(hash_everything(&harness) == hash);
    harness_destroy(&harness);
}

// The document at DOCUMENT_PIECE_LIMIT refuses edits that add pieces: the view passes that on and
// stays as it was.
static void test_refused_at_piece_limit() {
    Harness harness;
    harness_create(&harness);
    View *view = &harness.view;
    Document *document = &harness.document;
    open_numbered_lines(&harness, 30000, 0);
    // Insertions in the middle of pieces, two more pieces each, until one more call would not fit.
    DocumentEdit *edits = arena_allocate_array<DocumentEdit>(&harness.arena, DOCUMENT_EDITS_PER_CALL_LIMIT);
    ASSERT(edits != nullptr);
    uint64_t undo_group = view_begin_undo_group(view, document);
    while (document->piece_count + 6 * VIEW_SELECTION_LIMIT <= DOCUMENT_PIECE_LIMIT) {
        uint64_t edit_count = minimum<uint64_t>(
            (DOCUMENT_PIECE_LIMIT - 5 * VIEW_SELECTION_LIMIT - document->piece_count) / 2, DOCUMENT_EDITS_PER_CALL_LIMIT);
        uint64_t distance = document->size / (edit_count + 1);
        for (uint64_t index = 0; index < edit_count; index += 1)
            edits[index] = {1 + index * distance, 0, string_literal("p")};
        ASSERT(document_apply_edits(document, edits, edit_count, undo_group));
    }
    add_carets(&harness, 6, 40, VIEW_SELECTION_LIMIT);
    CHECK(view->selections.count == VIEW_SELECTION_LIMIT);
    uint32_t round_count = 0;
    for (; round_count < 40; round_count += 1) {
        uint64_t hash = hash_everything(&harness);
        ViewResult result = view_insert_text(view, document, &harness.options, string_literal("q"));
        if (result == ViewResult::Refused) {
            CHECK(hash_everything(&harness) == hash);
            break;
        }
        // Back in front of what was typed, so that the next round cannot extend its pieces.
        view_execute_command(view, document, &harness.layout, &harness.options, ViewCommand::MoveLeft, false, 0);
        view_execute_command(view, document, &harness.layout, &harness.options, ViewCommand::MoveLeft, false, 0);
    }
    CHECK(round_count > 0 && round_count < 40);
    CHECK(document->piece_count <= DOCUMENT_PIECE_LIMIT &&
          document->piece_count + 2 * VIEW_SELECTION_LIMIT > DOCUMENT_PIECE_LIMIT);
    CHECK(view->selections.count == VIEW_SELECTION_LIMIT);
    // Typing, pasting, a new line and an indentation at every caret all need pieces.
    uint32_t refused_count = check_refused_calls(&harness, ViewCommand::InsertLineTerminator, false);
    CHECK(refused_count >= 4);
    harness_follow_hunks(&harness);
    harness_list_rows(&harness);
    CHECK(harness_check_view(&harness, view));
    // Undo is the way back, and afterwards the view types again.
    ViewResult result = ViewResult::Unfinished;
    for (uint32_t group = 0; group < 3; group += 1) {
        do {
            result = view_execute_command(view, document, &harness.layout, &harness.options, ViewCommand::Undo, false, 0);
        } while (result == ViewResult::Unfinished);
        CHECK(result == ViewResult::Ok);
    }
    view_execute_command(view, document, &harness.layout, &harness.options, ViewCommand::KeepMainSelection, false, 0);
    CHECK(view_insert_text(view, document, &harness.options, string_literal("p")) == ViewResult::Ok);
    harness_destroy(&harness);
}

// MoveLinesUp, MoveLinesDown and DuplicateLines copy VIEW_COPIED_SIZE_LIMIT bytes and not one more.
static void test_refused_above_copied_size_limit() {
    Harness harness;
    harness_create(&harness);
    View *view = &harness.view;
    Document *document = &harness.document;
    // Line 0 is as large as the limit with its line terminator, line 2 one byte larger.
    uint64_t size = 2 * VIEW_COPIED_SIZE_LIMIT + 5;
    Arena text_arena = arena_create(size);
    uint8_t *text = arena_allocate(&text_arena, size, 1);
    memset(text, 'a', size);
    text[VIEW_COPIED_SIZE_LIMIT - 1] = '\n';
    text[VIEW_COPIED_SIZE_LIMIT] = 'b';
    text[VIEW_COPIED_SIZE_LIMIT + 1] = '\n';
    text[2 * VIEW_COPIED_SIZE_LIMIT + 2] = '\n';
    text[2 * VIEW_COPIED_SIZE_LIMIT + 3] = 'd';
    text[2 * VIEW_COPIED_SIZE_LIMIT + 4] = '\n';
    harness_close(&harness);
    ASSERT(document_create(document, {text, size}, 0, nullptr));
    view_create(view);
    view_create(&harness.other_view);
    harness.layout = {};
    harness.layout.document = document;
    harness.options.line_terminator = string_literal("\n");
    struct Case {
        uint64_t caret_offset;
        uint64_t second_caret_offset;
        ViewCommand command;
        ViewResult result;
    };
    const uint64_t b = VIEW_COPIED_SIZE_LIMIT;
    const uint64_t d = 2 * VIEW_COPIED_SIZE_LIMIT + 3;
    const Case cases[] = {
        {b, b, ViewCommand::MoveLinesUp, ViewResult::Ok},
        {b, b, ViewCommand::MoveLinesDown, ViewResult::Refused},
        {d, d, ViewCommand::MoveLinesUp, ViewResult::Refused},
        {5, 5, ViewCommand::DuplicateLines, ViewResult::Ok},
        {b + 5, b + 5, ViewCommand::DuplicateLines, ViewResult::Refused},
        {b, b, ViewCommand::DuplicateLines, ViewResult::Ok},
        {5, d, ViewCommand::DuplicateLines, ViewResult::Refused},        // two blocks, together too much
        {5, d + 2, ViewCommand::MoveLinesDown, ViewResult::Ok},          // the last line stays; "b" moves above line 0
    };
    for (uint64_t index = 0; index < sizeof(cases) / sizeof(cases[0]); index += 1) {
        view_select_range(view, document, cases[index].caret_offset, cases[index].caret_offset);
        view_add_selection(view, document, cases[index].second_caret_offset, cases[index].second_caret_offset);
        uint64_t hash = hash_everything(&harness);
        ViewResult result =
            view_execute_command(view, document, &harness.layout, &harness.options, cases[index].command, false, 0);
        CHECK(result == cases[index].result);
        CHECK((hash_everything(&harness) == hash) == (result == ViewResult::Refused));
        if (result == ViewResult::Ok) {
            CHECK(view_execute_command(view, document, &harness.layout, &harness.options, ViewCommand::Undo, false, 0) ==
                  ViewResult::Ok);
            CHECK(document->size == size);
        }
    }
    harness_destroy(&harness);
    arena_destroy(&text_arena);
}

static bool view_shows(Harness *harness, const View *view, const char *text, const uint64_t *offsets,
                       uint64_t selection_count, uint32_t main_selection_index) {
    String document_text = harness_read_document(harness);
    bool is_right = string_equals(document_text, {(const uint8_t *)text, strlen(text)}) &&
                    view->selections.count == selection_count && view->main_selection_index == main_selection_index;
    for (uint64_t index = 0; is_right && index < selection_count; index += 1) {
        is_right = view->selections.items[index].anchor_offset == offsets[2 * index] &&
                   view->selections.items[index].caret_offset == offsets[2 * index + 1];
    }
    if (!is_right) {
        printf("  document \"%.*s\", expected \"%s\"; selections (main %u):", (int)document_text.size,
               (const char *)document_text.data, text, view->main_selection_index);
        for (uint64_t index = 0; index < view->selections.count; index += 1) {
            printf(" %llu-%llu", (unsigned long long)view->selections.items[index].anchor_offset,
                   (unsigned long long)view->selections.items[index].caret_offset);
        }
        printf("\n");
    }
    return is_right;
}

static ViewResult execute(Harness *harness, View *view, ViewCommand command, bool should_extend_selection = false) {
    return view_execute_command(view, &harness->document, &harness->layout, &harness->options, command,
                                should_extend_selection, 3);
}

// Two views of one document: each undoes and redoes whatever group is next, with its own selections
// for a group it made and one caret for a group of the other view.
static void test_undo_of_two_views() {
    Harness harness;
    harness_create(&harness);
    View *view = &harness.view;
    View *other = &harness.other_view;
    Document *document = &harness.document;
    harness_open_c_string(&harness, "one two\nthree four\n");
    view_select_range(view, document, 4, 7);
    view_add_selection(view, document, 3, 3);
    view_add_selection(view, document, 14, 18);
    view_select_range(other, document, 9, 9);
    CHECK(view->main_selection_index == 2);
    CHECK(view_insert_text(view, document, &harness.options, string_literal("X")) == ViewResult::Ok);
    CHECK(view_insert_text(view, document, &harness.options, string_literal("Y")) == ViewResult::Ok);
    const uint64_t typed[] = {5, 5, 8, 8, 17, 17};
    CHECK(view_shows(&harness, view, "oneXY XY\nthree XY\n", typed, 3, 2));
    // The other view takes the group back: one caret behind the hindmost text that came back.
    CHECK(execute(&harness, other, ViewCommand::Undo) == ViewResult::Ok);
    const uint64_t taken[] = {18, 18};
    CHECK(view_shows(&harness, other, "one two\nthree four\n", taken, 1, 0));
    // The view that made it only follows: its carets stay behind what replaced its text.
    view_follow_document(view, document);
    const uint64_t followed[] = {3, 3, 7, 7, 18, 18};
    CHECK(view_shows(&harness, view, "one two\nthree four\n", followed, 3, 2));
    // Its own redo brings back the selections from after the group, whoever undid it.
    CHECK(execute(&harness, view, ViewCommand::Redo) == ViewResult::Ok);
    CHECK(view_shows(&harness, view, "oneXY XY\nthree XY\n", typed, 3, 2));
    CHECK(execute(&harness, view, ViewCommand::Redo) == ViewResult::NothingToDo);
    // And its own undo the ones from before it.
    CHECK(execute(&harness, view, ViewCommand::Undo) == ViewResult::Ok);
    const uint64_t before[] = {3, 3, 4, 7, 14, 18};
    CHECK(view_shows(&harness, view, "one two\nthree four\n", before, 3, 2));
    CHECK(execute(&harness, view, ViewCommand::Redo) == ViewResult::Ok);

    // A group of the other view on top: the first view undoes it with one caret behind the text
    // that came back, then its own group with its own selections, and redoes both.
    view_select_range(other, document, 0, 3);
    CHECK(execute(&harness, other, ViewCommand::DeleteLeft) == ViewResult::Ok);
    const uint64_t deleted[] = {0, 0};
    CHECK(view_shows(&harness, other, "XY XY\nthree XY\n", deleted, 1, 0));
    // A run of the first view does not go on across the group of the other view.
    CHECK(view_insert_text(view, document, &harness.options, string_literal("Z")) == ViewResult::Ok);
    const uint64_t typed_more[] = {3, 3, 7, 7, 17, 17};
    CHECK(view_shows(&harness, view, "XYZ XYZ\nthree XYZ\n", typed_more, 3, 2));
    CHECK(execute(&harness, view, ViewCommand::Undo) == ViewResult::Ok);
    const uint64_t typed_less[] = {2, 2, 5, 5, 14, 14};
    CHECK(view_shows(&harness, view, "XY XY\nthree XY\n", typed_less, 3, 2));
    CHECK(execute(&harness, view, ViewCommand::Undo) == ViewResult::Ok);
    const uint64_t restored[] = {3, 3};
    CHECK(view_shows(&harness, view, "oneXY XY\nthree XY\n", restored, 1, 0));
    CHECK(execute(&harness, view, ViewCommand::Undo) == ViewResult::Ok);
    CHECK(view_shows(&harness, view, "one two\nthree four\n", before, 3, 2));
    CHECK(execute(&harness, view, ViewCommand::Undo) == ViewResult::NothingToDo);
    CHECK(execute(&harness, view, ViewCommand::Redo) == ViewResult::Ok);
    CHECK(view_shows(&harness, view, "oneXY XY\nthree XY\n", typed, 3, 2));
    CHECK(execute(&harness, view, ViewCommand::Redo) == ViewResult::Ok);
    CHECK(view_shows(&harness, view, "XY XY\nthree XY\n", deleted, 1, 0));
    CHECK(execute(&harness, view, ViewCommand::Redo) == ViewResult::Ok);
    CHECK(view_shows(&harness, view, "XYZ XYZ\nthree XYZ\n", typed_more, 3, 2));
    // The other view redoes nothing more, and its undo of the first view's group leaves one caret.
    CHECK(execute(&harness, other, ViewCommand::Redo) == ViewResult::NothingToDo);
    CHECK(execute(&harness, other, ViewCommand::Undo) == ViewResult::Ok);
    const uint64_t taken_again[] = {14, 14};
    CHECK(view_shows(&harness, other, "XY XY\nthree XY\n", taken_again, 1, 0));
    CHECK(execute(&harness, other, ViewCommand::Undo) == ViewResult::Ok);
    const uint64_t selected[] = {0, 3};
    CHECK(view_shows(&harness, other, "oneXY XY\nthree XY\n", selected, 1, 0));

    // A new edit discards what could be redone, in both views.
    CHECK(view_insert_text(other, document, &harness.options, string_literal("!")) == ViewResult::Ok);
    CHECK(execute(&harness, view, ViewCommand::Redo) == ViewResult::NothingToDo);
    CHECK(execute(&harness, other, ViewCommand::Redo) == ViewResult::NothingToDo);
    harness_list_rows(&harness);
    CHECK(harness_check_view(&harness, view) && harness_check_view(&harness, other));

    // A group of more edits than one step reverts, undone by the view that did not make it: the
    // one caret is the hindmost place in every step, and the view that made it redoes it whole.
    open_numbered_lines(&harness, 12000, 0);
    add_carets(&harness, 2, 12, 9000);
    CHECK(view->selections.count == 9000);
    CHECK(view_insert_text(view, document, &harness.options, string_literal("ab")) == ViewResult::Ok);
    uint64_t typed_hash = hash_selection_offsets(view);
    uint64_t typed_size = document->size;
    ViewResult result = ViewResult::Unfinished;
    uint32_t step_count = 0;
    while (result == ViewResult::Unfinished) {
        result = execute(&harness, other, ViewCommand::Undo);
        step_count += 1;
        CHECK(other->selections.count == 1);
        if (result == ViewResult::Unfinished) CHECK(execute(&harness, view, ViewCommand::Redo) == ViewResult::Refused);
    }
    CHECK(result == ViewResult::Ok);
    result = ViewResult::Unfinished;
    while (result == ViewResult::Unfinished) {
        result = execute(&harness, view, ViewCommand::Redo);
        if (result == ViewResult::Unfinished) CHECK(execute(&harness, other, ViewCommand::Undo) == ViewResult::Refused);
    }
    CHECK(step_count == 3 && result == ViewResult::Ok);
    CHECK(document->size == typed_size && hash_selection_offsets(view) == typed_hash);
    result = ViewResult::Unfinished;
    while (result == ViewResult::Unfinished) result = execute(&harness, other, ViewCommand::Undo);
    // Where the hindmost caret stood before it typed.
    CHECK(other->selections.count == 1 && other->selections.items[0].caret_offset == 2 + 8999 * 12 &&
          other->selections.items[0].anchor_offset == other->selections.items[0].caret_offset);
    harness_destroy(&harness);
}

static const char *const COMMAND_NAMES[] = {"MoveLeft",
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
                                            "view_insert_text",
                                            "view_paste_text"};
static_assert(sizeof(COMMAND_NAMES) / sizeof(COMMAND_NAMES[0]) == (uint64_t)ViewCommand::Count + 2);

struct Slowest {
    double milliseconds;
    const char *name;
};

static double milliseconds_since(uint64_t start_nanoseconds) {
    return (double)(thread_time_nanoseconds() - start_nanoseconds) / 1e6;
}

// Times every command, view_insert_text and view_paste_text from the selections the view has, the
// shortest of `run_count` runs each, and the steps of the Undo that takes each edit back.
static void measure_commands(Harness *harness, const char *what, uint32_t run_count, Slowest *slowest_of_all) {
    View *view = &harness->view;
    Document *document = &harness->document;
    uint64_t saved_count = view->selections.count;
    uint32_t saved_main_index = view->main_selection_index;
    Selection *saved = arena_allocate_array<Selection>(&harness->arena, saved_count);
    ASSERT(saved != nullptr);
    memcpy(saved, view->selections.items, saved_count * sizeof(Selection));
    uint64_t document_size = document->size;
    Slowest slowest = {};
    Slowest slowest_edit = {};
    double typing_milliseconds = 0.0;
    double undo_step_milliseconds = 0.0;
    bool should_print_all = getenv("CX_TEST_MEASURE") != nullptr;
    for (uint32_t number = 0; number < (uint32_t)ViewCommand::Count + 2; number += 1) {
        ViewCommand command = (ViewCommand)number;
        if (command == ViewCommand::Undo || command == ViewCommand::Redo) continue;
        double milliseconds = 1e30;
        ViewResult result = ViewResult::Ok;
        for (uint32_t run = 0; run < run_count; run += 1) {
            view->selections.count = 0;
            memcpy(array_append(&view->selections, saved_count), saved, saved_count * sizeof(Selection));
            view->main_selection_index = saved_main_index;
            view_begin_undo_group(view, document);
            uint64_t change_sequence = document->change_sequence;
            uint64_t start_nanoseconds = thread_time_nanoseconds();
            if (number < (uint32_t)ViewCommand::Count) {
                result = view_execute_command(view, document, &harness->layout, &harness->options, command, false, 50);
            } else if (number == (uint32_t)ViewCommand::Count) {
                result = view_insert_text(view, document, &harness->options, string_literal("x"));
            } else {
                result = view_paste_text(view, document, &harness->options, string_literal("y\nz"), &harness->arena);
            }
            milliseconds = minimum(milliseconds, milliseconds_since(start_nanoseconds));
            if (document->change_sequence == change_sequence) continue;
            ViewResult undo_result = ViewResult::Unfinished;
            while (undo_result == ViewResult::Unfinished) {
                start_nanoseconds = thread_time_nanoseconds();
                undo_result =
                    view_execute_command(view, document, &harness->layout, &harness->options, ViewCommand::Undo, false, 0);
                undo_step_milliseconds = maximum(undo_step_milliseconds, milliseconds_since(start_nanoseconds));
            }
            CHECK(undo_result == ViewResult::Ok && document->size == document_size);
        }
        if (should_print_all) {
            printf("    %-22s %-52s %9.3f ms%s\n", COMMAND_NAMES[number], what, milliseconds,
                   result == ViewResult::Refused ? " (Refused)"
                                                 : (result == ViewResult::NothingToDo ? " (NothingToDo)" : ""));
        }
        if (number == (uint32_t)ViewCommand::Count) typing_milliseconds = milliseconds;
        Slowest *kind = number >= (uint32_t)ViewCommand::DeleteLeft ? &slowest_edit : &slowest;
        if (milliseconds > kind->milliseconds) *kind = {milliseconds, COMMAND_NAMES[number]};
    }
    printf("  measured: %-50s typed character %8.3f ms; slowest edit %-20s %8.3f ms; slowest other command %-17s %8.3f ms; "
           "slowest Undo step %8.3f ms\n",
           what, typing_milliseconds, slowest_edit.name, slowest_edit.milliseconds, slowest.name, slowest.milliseconds,
           undo_step_milliseconds);
    if (slowest.milliseconds > slowest_of_all->milliseconds) *slowest_of_all = slowest;
    if (slowest_edit.milliseconds > slowest_of_all->milliseconds) *slowest_of_all = slowest_edit;
    view->selections.count = 0;
    memcpy(array_append(&view->selections, saved_count), saved, saved_count * sizeof(Selection));
    view->main_selection_index = saved_main_index;
}

// What the calls of the view cost in the optimized build, for the figures that view.h states.
// Ordinary text is lines of source code; the worst text is one line of 100 MB, so that every caret
// has a whole segment of its own to read, made of clusters of every kind. With CX_TEST_MEASURE set
// it prints every command at 1, 100 and VIEW_SELECTION_LIMIT carets and selections, with and
// without soft wrap, and nothing else runs; without it, the two ends of that table.
static void test_measurements() {
    if (!IS_OPTIMIZED || memory_is_guarded()) return;
    Harness harness;
    harness_create(&harness);
    View *view = &harness.view;
    Document *document = &harness.document;
    static const char *const UNIT = "a\xCC\x81\xE4\xB8\xAD wor_d\t\xF0\x9F\x91\x8D\x01x, \xCE\xB1\xCE\xB2 (y) ";
    const uint64_t unit_size = strlen(UNIT);
    const uint64_t worst_size = 100ull << 20;
    Arena text_arena = arena_create(worst_size + 4096);
    uint8_t *worst_text = arena_allocate(&text_arena, worst_size + 4096, 1);
    uint64_t size = 0;
    memcpy(worst_text, "    first {\n", 12);
    size = 12;
    while (size < worst_size) {
        memcpy(worst_text + size, UNIT, unit_size);
        size += unit_size;
    }
    memcpy(worst_text + size, "\n    last\n", 10);
    size += 10;
    Slowest slowest = {};
    static const uint64_t caret_counts[] = {1, 100, VIEW_SELECTION_LIMIT};
    bool is_whole_table = getenv("CX_TEST_MEASURE") != nullptr;
    for (uint32_t text_kind = 0; text_kind < 2; text_kind += 1) {
        for (uint32_t wrap = 0; wrap < 2; wrap += 1) {
            for (uint32_t count_index = 0; count_index < 3; count_index += 1) {
                for (uint32_t selection_kind = 0; selection_kind < 2; selection_kind += 1) {
                    uint64_t caret_count = caret_counts[count_index];
                    if (!is_whole_table && (wrap != text_kind || count_index != 2 || selection_kind != 0)) continue;
                    if (text_kind == 0) {
                        array_clear(&harness.text);
                        for (uint64_t line = 0; line < 200000; line += 1) {
                            text_append(&harness.text, "    result = compute(index, offset);   \n");
                        }
                        harness_open(&harness, {harness.text.items, harness.text.count});
                    } else {
                        harness_open(&harness, {worst_text, size});
                    }
                    harness.layout.wrap_cell_count = wrap == 0 ? 0 : 100;
                    for (uint64_t index = 0; index < caret_count; index += 1) {
                        uint64_t offset = text_kind == 0 ? (index * 7 + 5001) * 40 + 14 : 20000 + index * 9001;
                        uint64_t end_offset = offset + (selection_kind == 0 ? 0 : 3 * unit_size);
                        if (index == 0) view_select_range(view, document, offset, end_offset);
                        if (index != 0) view_add_selection(view, document, offset, end_offset);
                    }
                    CHECK(view->selections.count == caret_count);
                    char what[128];
                    snprintf(what, sizeof(what), "%s, %s, %llu %s", text_kind == 0 ? "ordinary text" : "one line of 100 MB",
                             wrap == 0 ? "no wrap" : "wrapped", (unsigned long long)caret_count,
                             selection_kind == 0 ? "carets" : "selections");
                    measure_commands(&harness, what, is_whole_table ? 3 : 1, &slowest);
                }
            }
        }
    }
    printf("  measured: the slowest command of all these: %s, %.2f ms\n", slowest.name, slowest.milliseconds);

    // Following 65536 changes with VIEW_SELECTION_LIMIT selections that each have a segment to read.
    harness_open(&harness, {worst_text, size});
    for (uint64_t index = 0; index < VIEW_SELECTION_LIMIT; index += 1) {
        view_add_selection(&harness.other_view, document, 20000 + index * 9001, 20000 + index * 9001 + 40);
    }
    DocumentEdit *edits = arena_allocate_array<DocumentEdit>(&harness.arena, DOCUMENT_EDITS_PER_CALL_LIMIT);
    ASSERT(edits != nullptr);
    for (uint64_t index = 0; index < DOCUMENT_EDITS_PER_CALL_LIMIT; index += 1) {
        edits[index] = {30000 + index * 1373, index % 3 == 0 ? 50u : 0u, string_literal("+")};
    }
    CHECK(document_apply_edits(document, edits, DOCUMENT_EDITS_PER_CALL_LIMIT, view_begin_undo_group(view, document)));
    uint64_t start_nanoseconds = thread_time_nanoseconds();
    view_follow_document(&harness.other_view, document);
    printf("  measured: view_follow_document, 65536 changes, 10000 selections in one line of 100 MB %8.3f ms\n",
           milliseconds_since(start_nanoseconds));
    CHECK(harness.other_view.selections.count > VIEW_SELECTION_LIMIT / 2);

    // Scrolling by the most rows a call scrolls, through the rows of the wrapped line.
    harness_open(&harness, {worst_text, size});
    harness.layout.wrap_cell_count = 100;
    // The middle of the second of four lines.
    view_scroll_to_fraction(view, &harness.layout, 0.375, 50);
    RowPosition top_row = view_top_row(view, &harness.layout);
    start_nanoseconds = thread_time_nanoseconds();
    view_scroll_by(view, &harness.layout, (float)VIEW_ROW_COUNT_LIMIT, 0.0f, 50, 100);
    double down_milliseconds = milliseconds_since(start_nanoseconds);
    RowPosition scrolled_row = view_top_row(view, &harness.layout);
    CHECK(top_row.line == 1 && scrolled_row.line == 1 && scrolled_row.segment > top_row.segment + 10);
    start_nanoseconds = thread_time_nanoseconds();
    view_scroll_by(view, &harness.layout, -(float)VIEW_ROW_COUNT_LIMIT, 0.0f, 50, 100);
    CHECK(row_positions_equal(view_top_row(view, &harness.layout), top_row));
    printf("  measured: view_scroll_by %u rows of a wrapped line of 100 MB: down %8.3f ms, up %8.3f ms\n",
           VIEW_ROW_COUNT_LIMIT, down_milliseconds, milliseconds_since(start_nanoseconds));
    view_select_range(view, document, size / 2, size / 2);
    view_scroll_to_fraction(view, &harness.layout, 0.0, 50);
    start_nanoseconds = thread_time_nanoseconds();
    view_scroll_to_caret(view, &harness.layout, VIEW_ROW_COUNT_LIMIT, 100);
    double far_milliseconds = milliseconds_since(start_nanoseconds);
    CHECK(view_top_row(view, &harness.layout).segment > 1000);
    view_execute_command(view, document, &harness.layout, &harness.options, ViewCommand::MovePageDown, false, 3000);
    view_scroll_by(view, &harness.layout, -100.0f, 0.0f, VIEW_ROW_COUNT_LIMIT, 100);
    start_nanoseconds = thread_time_nanoseconds();
    view_scroll_to_caret(view, &harness.layout, VIEW_ROW_COUNT_LIMIT, 100);
    printf("  measured: view_scroll_to_caret with a viewport of %u rows: caret far away %8.3f ms, caret near %8.3f ms\n",
           VIEW_ROW_COUNT_LIMIT, far_milliseconds, milliseconds_since(start_nanoseconds));

    // The most rows a page command walks, where a row costs the most: rows of a wrapped long line,
    // and the wider the rows, the fewer of them share the layout of one segment.
    for (uint32_t wrap_cell_count = 100; wrap_cell_count <= 500; wrap_cell_count += 400) {
        harness.layout.wrap_cell_count = wrap_cell_count;
        for (uint64_t index = 0; index < 16; index += 1) {
            uint64_t offset = 20000 + index * 4096 * 2 * wrap_cell_count;
            if (index == 0) view_select_range(view, document, offset, offset);
            if (index != 0) view_add_selection(view, document, offset, offset);
        }
        start_nanoseconds = thread_time_nanoseconds();
        view_execute_command(view, document, &harness.layout, &harness.options, ViewCommand::MovePageDown, false,
                             VIEW_ROW_COUNT_LIMIT);
        double page_milliseconds = milliseconds_since(start_nanoseconds);
        view_scroll_to_fraction(view, &harness.layout, 0.3, 50);
        start_nanoseconds = thread_time_nanoseconds();
        view_scroll_by(view, &harness.layout, (float)VIEW_ROW_COUNT_LIMIT, 0.0f, 50, 100);
        printf("  measured: in a line of 100 MB wrapped at %u cells: MovePageDown by %u rows at 16 carets %8.3f ms, "
               "view_scroll_by as many rows %8.3f ms\n",
               wrap_cell_count, VIEW_ROW_COUNT_LIMIT, page_milliseconds, milliseconds_since(start_nanoseconds));
    }
    harness.layout.wrap_cell_count = 100;

    // And through a million ghost rows.
    array_clear(&harness.text);
    for (uint64_t line = 0; line < 1000000; line += 1) text_append(&harness.text, "removed\n");
    ASSERT(document_create(&harness.base_document, harness_copy(&harness, {harness.text.items, harness.text.count}), 0,
                           nullptr));
    DiffHunk hunk = {};
    hunk.base_line_count = 1000000;
    hunk.document_first_line = 1;
    *array_append(&harness.hunks) = hunk;
    harness.layout.base_document = &harness.base_document;
    harness.layout.hunks = harness.hunks.items;
    harness.layout.hunk_count = 1;
    harness.layout.should_show_ghost_rows = true;
    view_scroll_to_fraction(view, &harness.layout, 0.0, 50);
    view_scroll_by(view, &harness.layout, 500000.0f, 0.0f, 50, 100);
    start_nanoseconds = thread_time_nanoseconds();
    view_scroll_by(view, &harness.layout, (float)VIEW_ROW_COUNT_LIMIT, 0.0f, 50, 100);
    down_milliseconds = milliseconds_since(start_nanoseconds);
    CHECK(view->scroll.is_top_ghost);
    start_nanoseconds = thread_time_nanoseconds();
    view_scroll_by(view, &harness.layout, -(float)VIEW_ROW_COUNT_LIMIT, 0.0f, 50, 100);
    double up_milliseconds = milliseconds_since(start_nanoseconds);
    view_select_range(view, document, 0, 0);
    start_nanoseconds = thread_time_nanoseconds();
    view_execute_command(view, document, &harness.layout, &harness.options, ViewCommand::MoveDown, false, 0);
    printf(
        "  measured: view_scroll_by %u of 1000000 ghost rows: down %8.3f ms, up %8.3f ms; MoveDown across them %8.3f ms\n",
        VIEW_ROW_COUNT_LIMIT, down_milliseconds, up_milliseconds, milliseconds_since(start_nanoseconds));
    CHECK(view->selections.items[0].caret_offset == 12);

    // The calls whose cost is the size of a text: a paste and a copy as large as the scratch
    // takes, and a line as large as DuplicateLines copies.
    uint64_t pasted_size = 40ull << 20;
    for (uint64_t index = 0; index < pasted_size; index += 80) worst_text[12 + index] = '\r';
    harness_open_c_string(&harness, "text\n");
    harness.options.line_terminator = string_literal("\r\n");
    Arena paste_arena = arena_create(64ull << 20);
    start_nanoseconds = thread_time_nanoseconds();
    CHECK(view_paste_text(view, document, &harness.options, {worst_text + 12, pasted_size}, &paste_arena) == ViewResult::Ok);
    double paste_milliseconds = milliseconds_since(start_nanoseconds);
    view_execute_command(view, document, &harness.layout, &harness.options, ViewCommand::SelectAll, false, 0);
    String copied = {};
    start_nanoseconds = thread_time_nanoseconds();
    CHECK(view_copy_text(view, document, &harness.options, &paste_arena, &copied) && copied.size == document->size);
    CHECK(document->size == pasted_size + pasted_size / 80 + 5);
    printf("  measured: view_paste_text of 40 MB with 524288 line terminators %8.3f ms; view_copy_text of them %8.3f ms\n",
           paste_milliseconds, milliseconds_since(start_nanoseconds));
    arena_destroy(&paste_arena);
    harness_open(&harness, {worst_text + 12 + pasted_size, VIEW_COPIED_SIZE_LIMIT - 1});
    start_nanoseconds = thread_time_nanoseconds();
    CHECK(view_execute_command(view, document, &harness.layout, &harness.options, ViewCommand::DuplicateLines, false, 0) ==
          ViewResult::Ok);
    printf("  measured: DuplicateLines of a line of 16 MB %8.3f ms\n", milliseconds_since(start_nanoseconds));
    harness_destroy(&harness);
    arena_destroy(&text_arena);
}

// The pointer, sentence by sentence of view.h, in a text small enough to say every offset.
static void test_pointer_by_the_header() {
    Harness harness;
    harness_create(&harness);
    View *view = &harness.view;
    Document *document = &harness.document;
    const Layout *layout = &harness.layout;
    const char *text = "one two three\nfour five\n";
    harness_open_c_string(&harness, text);
    const RowPosition first_row = {0, 0, 0, false};
    const RowPosition second_row = {1, 0, 0, false};
    // Nothing before the first press.
    view_move_pointer(view, document, layout, second_row, 3.0f);
    const uint64_t start[] = {0, 0};
    CHECK(view_shows(&harness, view, text, start, 1, 0));
    // One press places the caret at the nearer side of the cluster, 0 presses count as one.
    view_press_pointer(view, document, layout, first_row, 5.2f, 1, false, false);
    const uint64_t placed[] = {5, 5};
    CHECK(view_shows(&harness, view, text, placed, 1, 0));
    view_press_pointer(view, document, layout, first_row, 5.7f, 0, false, false);
    const uint64_t placed_behind[] = {6, 6};
    CHECK(view_shows(&harness, view, text, placed_behind, 1, 0));
    // A pointer behind the end of the row is on its last cluster: the caret goes behind it.
    view_press_pointer(view, document, layout, first_row, 500.0f, 1, false, false);
    const uint64_t row_end[] = {13, 13};
    CHECK(view_shows(&harness, view, text, row_end, 1, 0));
    // The move that follows selects from the place of the press.
    view_move_pointer(view, document, layout, second_row, 2.0f);
    const uint64_t dragged[] = {13, 16};
    CHECK(view_shows(&harness, view, text, dragged, 1, 0));
    // Extending keeps the anchor of the main selection; adding has no effect together with it.
    view_press_pointer(view, document, layout, first_row, 9.0f, 1, true, false);
    const uint64_t extended[] = {13, 9};
    CHECK(view_shows(&harness, view, text, extended, 1, 0));
    view_press_pointer(view, document, layout, second_row, 9.0f, 1, true, true);
    const uint64_t extended_on[] = {13, 23};
    CHECK(view_shows(&harness, view, text, extended_on, 1, 0));

    // Two presses select the word under the pointer, and the moves that follow whole words, on
    // either side of the pressed one.
    view_press_pointer(view, document, layout, first_row, 5.2f, 2, false, false);
    const uint64_t word[] = {4, 7};
    CHECK(view_shows(&harness, view, text, word, 1, 0));
    view_move_pointer(view, document, layout, second_row, 2.0f);
    const uint64_t words_on[] = {4, 18};
    CHECK(view_shows(&harness, view, text, words_on, 1, 0));
    view_move_pointer(view, document, layout, first_row, 1.0f);
    const uint64_t words_back[] = {7, 0};
    CHECK(view_shows(&harness, view, text, words_back, 1, 0));
    view_move_pointer(view, document, layout, first_row, 5.0f);
    CHECK(view_shows(&harness, view, text, word, 1, 0));
    // Three presses the line with its line terminator, more than three as well, and then lines.
    view_press_pointer(view, document, layout, second_row, 3.0f, 3, false, false);
    const uint64_t line[] = {14, 24};
    CHECK(view_shows(&harness, view, text, line, 1, 0));
    view_press_pointer(view, document, layout, second_row, 3.0f, 200, false, false);
    CHECK(view_shows(&harness, view, text, line, 1, 0));
    view_move_pointer(view, document, layout, first_row, 2.0f);
    const uint64_t lines_back[] = {24, 0};
    CHECK(view_shows(&harness, view, text, lines_back, 1, 0));

    // Adding keeps the selections and makes the new one the main one.
    view_press_pointer(view, document, layout, first_row, 1.0f, 1, false, false);
    view_press_pointer(view, document, layout, second_row, 2.0f, 2, false, true);
    const uint64_t added[] = {1, 1, 14, 18};
    CHECK(view_shows(&harness, view, text, added, 2, 1));
    view_press_pointer(view, document, layout, first_row, 9.0f, 1, false, true);
    const uint64_t added_between[] = {1, 1, 9, 9, 14, 18};
    CHECK(view_shows(&harness, view, text, added_between, 3, 1));
    // A selection that the pressed one touches is removed, not joined: the word is what was pressed.
    view_press_pointer(view, document, layout, first_row, 10.0f, 2, false, true);
    const uint64_t added_word[] = {1, 1, 8, 13, 14, 18};
    CHECK(view_shows(&harness, view, text, added_word, 3, 1));
    // A drag over the others takes them away as well.
    view_move_pointer(view, document, layout, second_row, 6.0f);
    const uint64_t dragged_over[] = {1, 1, 8, 23};
    CHECK(view_shows(&harness, view, text, dragged_over, 2, 1));
    view_move_pointer(view, document, layout, first_row, 0.0f);
    const uint64_t dragged_back[] = {13, 0};
    CHECK(view_shows(&harness, view, text, dragged_back, 1, 0));

    // A press on a ghost row acts on the first document row below it, and on the last row of the
    // document when the ghost rows stand behind it.
    ASSERT(document_create(&harness.base_document, harness_copy(&harness, string_literal("gone\nfour five\nlost\nlast\n")),
                           0, nullptr));
    DiffHunk above = {0, 1, 0, 1};
    DiffHunk behind = {2, 2, 3, 0};
    *array_append(&harness.hunks) = above;
    *array_append(&harness.hunks) = behind;
    harness.layout.base_document = &harness.base_document;
    harness.layout.hunks = harness.hunks.items;
    harness.layout.hunk_count = 2;
    harness.layout.should_show_ghost_rows = true;
    view_press_pointer(view, document, layout, {0, 0, 0, true}, 2.0f, 1, false, false);
    const uint64_t below_ghost[] = {2, 2};
    CHECK(view_shows(&harness, view, text, below_ghost, 1, 0));
    view_press_pointer(view, document, layout, {3, 0, 0, true}, 2.0f, 1, false, false);
    const uint64_t last_row[] = {24, 24};
    CHECK(view_shows(&harness, view, text, last_row, 1, 0));
    view_move_pointer(view, document, layout, {0, 0, 0, true}, 5.0f);
    const uint64_t to_ghost[] = {24, 5};
    CHECK(view_shows(&harness, view, text, to_ghost, 1, 0));
    harness_list_rows(&harness);
    CHECK(harness_check_view(&harness, view));
    harness_destroy(&harness);
}

// With CX_TEST_TIMES set: where the time of a run goes.
static void print_time(const char *name, uint64_t *start_nanoseconds) {
    if (getenv("CX_TEST_TIMES") != nullptr) printf("  %-40s %8.2f s\n", name, milliseconds_since(*start_nanoseconds) / 1e3);
    *start_nanoseconds = thread_time_nanoseconds();
}

int main() {
    uint64_t start_nanoseconds = thread_time_nanoseconds();
    test_measurements();
    if (getenv("CX_TEST_MEASURE") != nullptr) return test_finish("view_contract");
    test_pointer_by_the_header();
    test_undo_of_two_views();
    print_time("test_undo_of_two_views", &start_nanoseconds);
    test_refused_changes_nothing();
    print_time("test_refused_changes_nothing", &start_nanoseconds);
    test_refused_at_piece_limit();
    print_time("test_refused_at_piece_limit", &start_nanoseconds);
    test_refused_above_copied_size_limit();
    print_time("test_refused_above_copied_size_limit", &start_nanoseconds);
    test_view_against_model();
    print_time("test_view_against_model", &start_nanoseconds);
    // For a quick run of the tests above alone.
    if (getenv("CX_TEST_ONLY") != nullptr) return test_finish("view_contract");
    test_page_work_limit();
    print_time("test_page_work_limit", &start_nanoseconds);
    test_paste_converts_line_terminators();
    print_time("test_paste_converts_line_terminators", &start_nanoseconds);
    test_view_always_holds();
    print_time("test_view_always_holds", &start_nanoseconds);
    return test_finish("view_contract");
}
