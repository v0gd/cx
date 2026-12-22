#include "test_app_editor_area_model.h"
#include "test_app_file_ends.h"

// Moving through a document whose hunks have ghost rows, with soft wrap off and on: scrolling row
// by row, the caret going up and down by rows and by pages, and the thumb of the scrollbar. A model
// made from the hunks alone says in which order the lines come; the model of the editor area
// (test_app_editor_area_model.h) checks every frame on the way. Random documents and bases with
// fixed seeds, each ending in one of the pairs of test_app_file_ends.h.

static uint32_t random_below(uint64_t *seed, uint32_t limit) {
    *seed = *seed * 6364136223846793005ull + 1442695040888963407ull;
    return (uint32_t)((*seed >> 33) % limit);
}

static const char *const BODY_LINES[] = {
    "alpha",
    "beta = gamma + delta;",
    "",
    "a line that is long enough to take several rows of a narrow viewport when soft wrap is on, word by word",
    "\tindented with a tab character",
    "wide \xE6\xBC\xA2\xE5\xAD\x97 and a control code \x01",
    "x",
};
constexpr uint32_t BODY_LINE_COUNT = sizeof(BODY_LINES) / sizeof(BODY_LINES[0]);

// Lines in front of the end: the document's, and the base's with lines removed, added and modified.
static void append_random_bodies(StringBuilder *document_text, StringBuilder *base_text, uint64_t *seed) {
    uint32_t line_count = random_below(seed, 3) == 0 ? 0 : 1 + random_below(seed, 24);
    for (uint32_t line = 0; line < line_count; line += 1) {
        String content = string_from_c_string(BODY_LINES[random_below(seed, BODY_LINE_COUNT)]);
        uint32_t number = random_below(seed, 1000);
        uint32_t change = random_below(seed, 8);
        if (change != 0) {
            string_builder_append(document_text, content);
            string_builder_append_uint64(document_text, number);
            string_builder_append(document_text, string_literal("\n"));
        }
        if (change == 1) continue;
        // More base lines than document lines now and then: ghost rows that fill a viewport.
        uint32_t base_copy_count = change == 2 ? 1 + random_below(seed, 9) : 1;
        for (uint32_t copy = 0; copy < base_copy_count; copy += 1) {
            string_builder_append(base_text, content);
            string_builder_append_uint64(base_text, change == 3 ? number + 1000 : number + copy);
            string_builder_append(base_text, string_literal("\n"));
        }
    }
}

struct LineKey {
    uint64_t line;
    bool is_ghost;
};

constexpr uint32_t LINE_KEY_CAPACITY = 1024;

struct Order {
    LineKey keys[LINE_KEY_CAPACITY];
    uint32_t key_count;
    uint32_t ghost_key_count;
};

// The lines a view shows from top to bottom, from the hunks alone: the base lines of a hunk stand
// above the document line the hunk begins at.
static void order_fill(Order *order, const Fixture *fixture) {
    order->key_count = 0;
    order->ghost_key_count = 0;
    const DocumentDiff *diff = &fixture->diff;
    uint64_t hunk_index = 0;
    uint64_t line_count = document_line_count(&fixture->document);
    for (uint64_t line = 0; line < line_count; line += 1) {
        if (fixture->has_diff && hunk_index < diff->hunks.count &&
            diff->hunks.items[hunk_index].document_first_line == line) {
            const DiffHunk *hunk = &diff->hunks.items[hunk_index];
            for (uint64_t base_line = 0; fixture->settings.should_show_ghost_rows && base_line < hunk->base_line_count;
                 base_line += 1) {
                ASSERT(order->key_count < LINE_KEY_CAPACITY);
                order->keys[order->key_count] = {hunk->base_first_line + base_line, true};
                order->key_count += 1;
                order->ghost_key_count += 1;
            }
            hunk_index += 1;
        }
        ASSERT(order->key_count < LINE_KEY_CAPACITY);
        order->keys[order->key_count] = {line, false};
        order->key_count += 1;
    }
    // The lines of a diff give no hunk behind the last line of the document (diff/diff.h).
    CHECK(!fixture->has_diff || hunk_index == diff->hunks.count);
}

static uint32_t order_find(const Order *order, RowPosition position) {
    for (uint32_t index = 0; index < order->key_count; index += 1) {
        if (order->keys[index].line == position.line && order->keys[index].is_ghost == position.is_ghost) return index;
    }
    return INVALID_INDEX;
}

struct Moving {
    Fixture fixture;
    Model model;
    Order order;
    uint64_t frame_count;
    uint64_t top_ghost_frame_count;
    uint64_t caret_step_count;
    uint64_t failure_count;
};

static void moving_fail(Moving *moving, const char *what) {
    CHECK(false);
    moving->failure_count += 1;
    if (moving->failure_count <= 5) printf("  %s\n", what);
}

// One frame, checked against the model of the editor area; returns the index of the line at the top.
static uint32_t moving_frame(Moving *moving, const PlatformEvent *events, uint32_t event_count, EditorAreaResult *result) {
    Fixture *fixture = &moving->fixture;
    *result = fixture_frame_with_events(fixture, events, event_count);
    model_check_frame(&moving->model, result);
    Layout layout = fixture_layout(fixture);
    RowPosition top = view_top_row(&fixture->view, &layout);
    uint32_t top_index = order_find(&moving->order, top);
    if (top_index == INVALID_INDEX) moving_fail(moving, "the row at the top is no row of the model");
    moving->frame_count += 1;
    moving->top_ghost_frame_count += top.is_ghost ? 1 : 0;
    return top_index;
}

static PlatformEvent scroll_rows_event(const Fixture *fixture, float row_count) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::Scroll;
    event.x = fixture->geometry.viewport.x + 5.0f;
    event.y = fixture->geometry.viewport.y + 5.0f;
    event.delta_y = -row_count;
    event.is_delta_in_rows = true;
    event.scroll_phase = ScrollPhase::Single;
    return event;
}

// Scrolls from the first row to the last and back, one row per frame: the lines come to the top in
// the order of the model, every one of them, ghost lines included, and none twice. Returns whether
// the row at the end of the scrolling is a row of the document behind its first one, or a ghost row
// above such a row.
static bool check_scrolling_row_by_row(Moving *moving) {
    Fixture *fixture = &moving->fixture;
    const Order *order = &moving->order;
    EditorAreaResult result = {};
    // The first frame gives the fixture its geometry, which places the events.
    moving_frame(moving, nullptr, 0, &result);
    PlatformEvent to_top = scroll_rows_event(fixture, -1.0e6f);
    uint32_t top_index = moving_frame(moving, &to_top, 1, &result);
    if (top_index != 0) moving_fail(moving, "scrolled to the top, the first line of the model is not at the top");
    Layout layout = fixture_layout(fixture);
    bool is_wrapped = layout.wrap_cell_count > 0;
    uint32_t row_limit = 64 * LINE_KEY_CAPACITY;
    uint32_t step_count = 0;
    bool has_places = false;
    for (uint32_t direction = 0; direction < 2; direction += 1) {
        PlatformEvent one_row = scroll_rows_event(fixture, direction == 0 ? 1.0f : -1.0f);
        for (uint32_t step = 0; step < row_limit; step += 1) {
            uint32_t next_index = moving_frame(moving, &one_row, 1, &result);
            if (next_index == INVALID_INDEX) return false;
            if (!result.did_scroll) {
                if (next_index != top_index) moving_fail(moving, "the top changed in a frame that did not scroll");
                break;
            }
            // A row down is the next row of the same line or the first row of the next line.
            bool is_same = next_index == top_index;
            bool is_neighbour = direction == 0 ? next_index == top_index + 1 : next_index + 1 == top_index;
            if (!(is_neighbour || (is_same && is_wrapped))) {
                moving_fail(moving, "a row further is neither the same line nor the next one of the model");
            }
            top_index = next_index;
            step_count += 1;
        }
        if (direction == 0) has_places = fixture->view.scroll.top_offset > 0;
        if (direction == 0 && !is_wrapped) {
            // The last row cannot be scrolled above the row in the middle of the viewport.
            uint32_t rows_below = order->key_count - 1 - top_index;
            uint32_t expected_rows_below = minimum(fixture->geometry.viewport_row_count / 2, order->key_count - 1);
            if (rows_below != expected_rows_below) moving_fail(moving, "the end of the scrolling is not the model's");
        }
        if (direction == 1 && top_index != 0) moving_fail(moving, "scrolled back up, the first line is not at the top");
    }
    if (!is_wrapped &&
        step_count != 2 * (order->key_count - 1 - minimum(fixture->geometry.viewport_row_count / 2, order->key_count - 1))) {
        moving_fail(moving, "the rows scrolled over are not the rows of the model");
    }
    return has_places;
}

static bool selections_are_equal(const View *a, const View *b) {
    if (a->selections.count != b->selections.count || a->main_selection_index != b->main_selection_index) return false;
    for (uint64_t index = 0; index < a->selections.count; index += 1) {
        const Selection *first = &a->selections.items[index];
        const Selection *second = &b->selections.items[index];
        if (first->anchor_offset != second->anchor_offset || first->caret_offset != second->caret_offset ||
            first->has_preferred_cell != second->has_preferred_cell ||
            (first->has_preferred_cell && first->preferred_cell != second->preferred_cell)) {
            return false;
        }
    }
    return true;
}

// The caret by rows and pages: ghost rows are skipped, so every caret is where the same commands
// take it in a view of the document alone; and after each of them the caret is inside the viewport.
static void check_caret_commands(Moving *moving, uint64_t *seed) {
    Fixture *fixture = &moving->fixture;
    View twin = {};
    view_create(&twin);
    view_follow_document(&twin, &fixture->document);
    ViewOptions options = {};
    uint64_t start_offset = random_below(seed, 2) == 0 ? 0 : fixture->document.size;
    view_select_range(&fixture->view, &fixture->document, start_offset, start_offset);
    view_select_range(&twin, &fixture->document, start_offset, start_offset);
    uint64_t line_count = document_line_count(&fixture->document);
    uint32_t walk_count = (uint32_t)minimum<uint64_t>(4 * line_count + 8, 400);
    for (uint32_t step = 0; step < walk_count + 40; step += 1) {
        // Down to the end row by row, up to the start, then whatever comes.
        ViewCommand command = start_offset == 0 ? ViewCommand::MoveDown : ViewCommand::MoveUp;
        if (step >= walk_count / 2) command = start_offset == 0 ? ViewCommand::MoveUp : ViewCommand::MoveDown;
        if (step >= walk_count) {
            const ViewCommand commands[] = {ViewCommand::MoveUp,       ViewCommand::MoveDown,     ViewCommand::MovePageUp,
                                            ViewCommand::MovePageDown, ViewCommand::MovePageDown, ViewCommand::MovePageUp};
            command = commands[random_below(seed, 6)];
        }
        bool should_extend = step >= walk_count && random_below(seed, 5) == 0;
        Layout layout = fixture_layout(fixture);
        Layout document_layout = layout;
        document_layout.hunks = nullptr;
        document_layout.hunk_count = 0;
        document_layout.base_document = nullptr;
        uint32_t row_count = fixture->geometry.viewport_row_count;
        ViewResult result =
            view_execute_command(&fixture->view, &fixture->document, &layout, &options, command, should_extend, row_count);
        ViewResult twin_result =
            view_execute_command(&twin, &fixture->document, &document_layout, &options, command, should_extend, row_count);
        if (result != twin_result || !selections_are_equal(&fixture->view, &twin)) {
            moving_fail(moving, "a caret is not where the command takes it in a view without ghost rows");
        }
        view_scroll_to_caret(&fixture->view, &layout, row_count, fixture->geometry.viewport_cell_count);
        EditorAreaResult frame_result = {};
        moving_frame(moving, nullptr, 0, &frame_result);
        Rectangle caret = frame_result.main_caret_rectangle;
        if (!(caret.width > 0.0f && caret.height > 0.0f && rectangle_is_inside(caret, fixture->geometry.viewport))) {
            moving_fail(moving, "the main caret is not inside the viewport after a command and view_scroll_to_caret");
        }
        moving->caret_step_count += 1;
    }
    view_destroy(&twin);
}

static bool find_thumb(const Fixture *fixture, Rectangle *thumb) {
    Rectangle track = fixture->geometry.scrollbar;
    for (uint64_t index = 0; index < fixture->list.instances.count; index += 1) {
        const DrawInstance *instance = &fixture->list.instances.items[index];
        // The thumb fills the track beside its edge.
        float edge = fixture->ui.metrics.border;
        if (instance->kind != DrawKind::Rectangle || instance->x != track.x + edge) continue;
        if (instance->width != track.width - edge) continue;
        if (!color_equals(instance->color, fixture_color(fixture, ThemeColor::ScrollbarThumb)) &&
            !color_equals(instance->color, fixture_color(fixture, ThemeColor::ScrollbarThumbHovered))) {
            continue;
        }
        *thumb = {instance->x, instance->y, instance->width, instance->height};
        return true;
    }
    return false;
}

static PlatformEvent pointer_event(PlatformEventKind kind, float x, float y) {
    PlatformEvent event = {};
    event.kind = kind;
    event.button = PointerButton::Left;
    event.x = x;
    event.y = y;
    event.press_count = kind == PlatformEventKind::PointerPress ? 1 : 0;
    return event;
}

// The thumb dragged to the top of the track, to its bottom and back to its top: the scrolling ends
// at the bottom, the first line of the model is at the top of the viewport at the top, and on the
// way the lines at the top never go the other way. (A thumb that stands at an end of the track
// already does not move, and the view stays where it is among the rows of that place: so the first
// way up, after which the thumb has moved over the whole track.) There is a thumb where the row at the end of the
// scrolling has another place than the first row (`has_places`): ghost rows share the place of the
// line they stand above.
static void check_dragged_thumb(Moving *moving, bool has_places) {
    Fixture *fixture = &moving->fixture;
    EditorAreaResult result = {};
    uint32_t top_index = moving_frame(moving, nullptr, 0, &result);
    Rectangle track = fixture->geometry.scrollbar;
    Rectangle thumb = {};
    if (find_thumb(fixture, &thumb) != has_places) {
        moving_fail(moving, has_places ? "the view scrolls over places and the scrollbar has no thumb"
                                       : "the view scrolls over no places and the scrollbar has a thumb");
        return;
    }
    if (!has_places || top_index == INVALID_INDEX) return;
    float x = track.x + track.width / 2.0f;
    float press_y = thumb.y + floorf(thumb.height / 2.0f);
    PlatformEvent press = pointer_event(PlatformEventKind::PointerPress, x, press_y);
    moving_frame(moving, &press, 1, &result);
    float step = maximum(1.0f, floorf(track.height / 24.0f));
    float end_y = track.y + track.height + 20.0f;
    PlatformEvent to_top = pointer_event(PlatformEventKind::PointerMove, x, track.y - 20.0f);
    top_index = moving_frame(moving, &to_top, 1, &result);
    if (top_index == INVALID_INDEX) return;
    for (float y = track.y; y < end_y + step; y += step) {
        PlatformEvent move = pointer_event(PlatformEventKind::PointerMove, x, y);
        uint32_t next_index = moving_frame(moving, &move, 1, &result);
        if (next_index == INVALID_INDEX) return;
        if (next_index < top_index) moving_fail(moving, "the thumb went down and the line at the top went back");
        top_index = next_index;
    }
    // The end of the track is the end of the scrolling, also where more ghost rows than the
    // viewport has rows share the last place.
    Layout layout = fixture_layout(fixture);
    View view_at_end = fixture->view;
    view_scroll_by(&fixture->view, &layout, 1.0f, 0.0f, fixture->geometry.viewport_row_count,
                   fixture->geometry.viewport_cell_count);
    if (memcmp(&view_at_end.scroll, &fixture->view.scroll, sizeof(ScrollPosition)) != 0) {
        moving_fail(moving, "the thumb at the bottom of the track is not the end of the scrolling");
        fixture->view.scroll = view_at_end.scroll;
    }
    for (float y = end_y; y > track.y - 20.0f - step; y -= step) {
        PlatformEvent move = pointer_event(PlatformEventKind::PointerMove, x, y);
        uint32_t next_index = moving_frame(moving, &move, 1, &result);
        if (next_index == INVALID_INDEX) return;
        if (next_index > top_index) moving_fail(moving, "the thumb went up and the line at the top went on");
        top_index = next_index;
    }
    RowIterator iterator;
    row_iterator_set(&iterator, &layout, view_top_row(&fixture->view, &layout));
    if (top_index != 0 || row_iterator_previous(&iterator)) {
        moving_fail(moving, "the thumb at the top of the track, the first row is not at the top of the viewport");
    }
    PlatformEvent release = pointer_event(PlatformEventKind::PointerRelease, x, track.y - 20.0f);
    moving_frame(moving, &release, 1, &result);
}

// One document and base in every setting of soft wrap and ghost rows.
static void check_moving(Moving *moving, String document_text, String base_text, uint64_t *seed) {
    for (uint32_t setting = 0; setting < 3; setting += 1) {
        Fixture *fixture = &moving->fixture;
        fixture_create(fixture, 1.0f, document_text, Language::PlainText);
        fixture_set_distinct_colors(fixture);
        fixture_set_base(fixture, base_text);
        fixture->settings.should_wrap_lines = setting == 1;
        fixture->settings.should_show_ghost_rows = setting != 2;
        float cell_height = ui_metrics(&fixture->atlas).cell_height;
        float cell_width = ui_metrics(&fixture->atlas).cell_width;
        // From three rows, where half a viewport is one row, to more rows than most of the documents have.
        float row_count = (float)(3 + random_below(seed, 3) * 5);
        fixture->rectangle = {24.0f, 16.0f, (float)(34 + random_below(seed, 30)) * cell_width, row_count * cell_height};
        model_set_fixture(&moving->model, fixture);
        order_fill(&moving->order, fixture);
        uint64_t failure_count = moving->failure_count;
        bool has_places = check_scrolling_row_by_row(moving);
        check_caret_commands(moving, seed);
        check_dragged_thumb(moving, has_places);
        if (moving->failure_count > failure_count && failure_count < 5) {
            printf("  with soft wrap %s, ghost rows %s, %u rows, base \"", setting == 1 ? "on" : "off",
                   setting != 2 ? "shown" : "hidden", fixture->geometry.viewport_row_count);
            for (uint64_t offset = 0; offset < base_text.size; offset += 1) {
                uint8_t byte = base_text.data[offset];
                printf(byte == '\n' ? "\\n" : byte == '\r' ? "\\r" : "%c", byte);
            }
            printf("\", document \"");
            for (uint64_t offset = 0; offset < document_text.size; offset += 1) {
                uint8_t byte = document_text.data[offset];
                printf(byte == '\n' ? "\\n" : byte == '\r' ? "\\r" : "%c", byte);
            }
            printf("\"\n");
        }
        fixture_destroy(fixture);
    }
}

static void test_moving_through_ghost_rows(uint64_t seed) {
    Arena arena = arena_create(4 << 20);
    static Moving moving;
    moving = {};
    model_create(&moving.model);
    file_ends_fill();
    uint64_t first_seed = seed;
    for (uint32_t round = 0; round < 2 * file_end_count; round += 1) {
        arena_rewind(&arena, 0);
        const FileEnd *file_end = &file_ends[round % file_end_count];
        StringBuilder document_text = string_builder_create(1 << 16, &arena);
        StringBuilder base_text = string_builder_create(1 << 16, &arena);
        // Every end once as it is, and once behind random lines.
        if (round >= file_end_count) append_random_bodies(&document_text, &base_text, &seed);
        string_builder_append(&document_text, string_from_c_string(file_end->document_text));
        string_builder_append(&base_text, string_from_c_string(file_end->base_text));
        ASSERT(!document_text.is_truncated && !base_text.is_truncated);
        check_moving(&moving, string_builder_string(&document_text), string_builder_string(&base_text), &seed);
    }
    // The test has seen what it is there for.
    CHECK(moving.model.ghost_row_count > 1000 && moving.top_ghost_frame_count > 100);
    CHECK(moving.model.no_newline_row_count > 100 && moving.caret_step_count > 1000);
    printf("moving through ghost rows, seed %llx: %llu frames, %llu with a ghost row at the top, %llu caret commands; "
           "the model saw %llu rows, %llu ghost rows, %llu rows that say \"no newline\"\n",
           (unsigned long long)first_seed, (unsigned long long)moving.frame_count,
           (unsigned long long)moving.top_ghost_frame_count, (unsigned long long)moving.caret_step_count,
           (unsigned long long)moving.model.checked_row_count, (unsigned long long)moving.model.ghost_row_count,
           (unsigned long long)moving.model.no_newline_row_count);
    model_destroy(&moving.model);
    arena_destroy(&arena);
}

int32_t main() {
    Arena arena = arena_create(1 << 16);
    String user_directory = test_user_directory_create(&arena);

    test_moving_through_ghost_rows(0x6E0A11);
    test_moving_through_ghost_rows(0x51DE5);

    test_directory_remove(user_directory);
    arena_destroy(&arena);
    return test_finish("app_editor_area_ghost_rows");
}
