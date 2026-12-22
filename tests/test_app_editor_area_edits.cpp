#include "test_app_editor_area_model.h"

// The area between a change of the document and the next document_diff_follow: view commands with
// the layout the area hands out, walks over all rows, frames with pointer and scroll input. Then,
// with the hunks following again, refined, computed anew or computed against another base, frames
// against the model of test_app_editor_area_model.h, which pairs and compares the lines of every
// hunk itself: nothing is drawn from details of a text that is no longer there.

static uint32_t random_below(uint64_t *seed, uint32_t limit) {
    return (uint32_t)(random_next(seed) % limit);
}

static const char *const CODE_LINES[] = {
    "int value = compute(alpha, beta);",
    "/* a comment that stays open",
    "   and closes here */ return value;",
    "",
    "\tif (value > 42) { // note",
    "\t\tvalue = value * 2 + offset_of(name);",
    "\t}",
    "const char *text = \"a string\";",
    "wide \xE6\xBC\xA2\xE5\xAD\x97 = e\xCC\x81;",
    "#include <cstdint>",
    "}",
    "x",
};
constexpr uint32_t CODE_LINE_COUNT = sizeof(CODE_LINES) / sizeof(CODE_LINES[0]);

static String random_text(uint64_t *seed, Arena *arena, uint32_t line_count) {
    StringBuilder builder = string_builder_create((uint64_t)line_count * 64 + 1, arena);
    for (uint32_t line = 0; line < line_count; line += 1) {
        string_builder_append(&builder, string_from_c_string(CODE_LINES[random_below(seed, CODE_LINE_COUNT)]));
        if (random_below(seed, 3) == 0) string_builder_append_uint64(&builder, random_below(seed, 50));
        if (line + 1 < line_count || random_below(seed, 2) == 0) string_builder_append(&builder, string_literal("\n"));
    }
    ASSERT(!builder.is_truncated);
    return string_builder_string(&builder);
}

// `text` with lines left out, changed and added, and sometimes with more lines at the end.
static String random_base_text(String text, uint64_t *seed, Arena *arena) {
    StringBuilder builder = string_builder_create(text.size * 2 + 4096, arena);
    uint64_t offset = 0;
    while (offset < text.size) {
        uint64_t end_offset = offset;
        while (end_offset < text.size && text.data[end_offset] != '\n') end_offset += 1;
        if (end_offset < text.size) end_offset += 1;
        uint32_t choice = random_below(seed, 12);
        if (choice == 0) string_builder_append(&builder, string_literal("removed /* line\n"));
        if (choice == 1) string_builder_append(&builder, string_literal("int value = compute(alpha, gamma);\n"));
        if (choice > 2) string_builder_append(&builder, {text.data + offset, end_offset - offset});
        offset = end_offset;
    }
    uint32_t end_line_count = random_below(seed, 3) == 0 ? 1 + random_below(seed, 30) : 0;
    for (uint32_t line = 0; line < end_line_count; line += 1) {
        string_builder_append(&builder, string_literal("\nremoved at the end"));
    }
    ASSERT(!builder.is_truncated);
    return string_builder_string(&builder);
}

static void compute_hunks(Fixture *fixture) {
    Arena arena = arena_create(64 << 20);
    DocumentSnapshot snapshot = {};
    CHECK(document_snapshot_create(&snapshot, &fixture->document, &arena));
    Array<DiffHunk> hunks = array_create<DiffHunk>(DOCUMENT_DIFF_HUNK_LIMIT);
    CHECK(document_diff_compute(&snapshot, &fixture->diff_base, UINT64_MAX, &hunks, nullptr) == DocumentDiffResult::Ok);
    CHECK(document_diff_set_hunks(&fixture->diff, &fixture->document, hunks.items, hunks.count, snapshot.change_sequence));
    array_destroy(&hunks);
    arena_destroy(&arena);
}

// What the application does for the token colors once it has caught up with the document.
static void lex_document_again(Fixture *fixture) {
    syntax_states_reset(&fixture->syntax_states, document_line_count(&fixture->document));
    fixture_lex_all(fixture);
}

// Walks every row of the layout the area hands out, down and up again; returns their number.
static uint64_t walk_all_rows(Fixture *fixture) {
    Layout layout = editor_area_layout(&fixture->area, &fixture->geometry);
    RowIterator iterator;
    row_iterator_set(&iterator, &layout, {0, 0, 0, layout.hunk_count > 0});
    while (row_iterator_previous(&iterator)) {}
    uint64_t row_count = 1;
    double place = layout_scroll_fraction_of_row(&layout, &iterator.row);
    while (row_iterator_next(&iterator)) {
        double next_place = layout_scroll_fraction_of_row(&layout, &iterator.row);
        CHECK(next_place >= place && next_place <= 1.0);
        place = next_place;
        row_count += 1;
    }
    uint64_t row_count_back = 1;
    while (row_iterator_previous(&iterator)) row_count_back += 1;
    CHECK(row_count == row_count_back && row_count >= document_line_count(&fixture->document));
    return row_count;
}

static const ViewCommand EDIT_COMMANDS[] = {
    ViewCommand::DeleteLeft,
    ViewCommand::DeleteRight,
    ViewCommand::DeleteWordLeft,
    ViewCommand::DeleteToRowStart,
    ViewCommand::DeleteToLineEnd,
    ViewCommand::InsertLineTerminator,
    ViewCommand::Indent,
    ViewCommand::Outdent,
    ViewCommand::ToggleLineComment,
    ViewCommand::MoveLinesUp,
    ViewCommand::MoveLinesDown,
    ViewCommand::DuplicateLines,
    ViewCommand::Undo,
    ViewCommand::Undo,
    ViewCommand::Redo,
    ViewCommand::MoveDown,
    ViewCommand::MovePageDown,
    ViewCommand::MoveDocumentEnd,
    ViewCommand::AddCaretBelow,
    ViewCommand::SelectLines,
};
constexpr uint32_t EDIT_COMMAND_COUNT = sizeof(EDIT_COMMANDS) / sizeof(EDIT_COMMANDS[0]);

// One thing the user does between two frames, with a layout from the area as the application gets it.
static void apply_random_command(Fixture *fixture, const ViewOptions *options, uint64_t *seed, Arena *arena) {
    View *view = &fixture->view;
    Document *document = &fixture->document;
    Layout layout = editor_area_layout(&fixture->area, &fixture->geometry);
    uint32_t row_count = fixture->geometry.viewport_row_count;
    uint32_t choice = random_below(seed, 20);
    if (choice < 4) {
        uint64_t start_offset = random_next(seed) % (document->size + 1);
        view_select_range(view, document, start_offset, start_offset + random_below(seed, 3) * random_below(seed, 200));
        if (choice == 0) view_add_selection(view, document, random_next(seed) % (document->size + 1), document->size / 2);
    } else if (choice < 11) {
        ViewCommand command = EDIT_COMMANDS[random_below(seed, EDIT_COMMAND_COUNT)];
        ViewResult result = view_execute_command(view, document, &layout, options, command, false, row_count);
        for (uint32_t step = 0; result == ViewResult::Unfinished && step < 100; step += 1) {
            layout = editor_area_layout(&fixture->area, &fixture->geometry);
            fixture_frame(fixture);
            result = view_execute_command(view, document, &layout, options, command, false, row_count);
        }
        CHECK(result != ViewResult::Unfinished);
    } else if (choice < 15) {
        const char *texts[] = {"x", "/*", "*/", "\n", "\t", "\xE6\xBC\xA2", "\"", "value = compute(alpha, delta);\n"};
        view_insert_text(view, document, options, string_from_c_string(texts[random_below(seed, 8)]));
    } else if (choice == 15) {
        // The whole document replaced by a paste.
        view_execute_command(view, document, &layout, options, ViewCommand::SelectAll, false, row_count);
        String text = random_text(seed, arena, random_below(seed, 80));
        Arena scratch = arena_create(1 << 20);
        CHECK(view_paste_text(view, document, options, text, &scratch) != ViewResult::Refused);
        arena_destroy(&scratch);
    } else if (choice == 16) {
        // The last lines removed, which is where a hunk of lines removed at the end stands.
        uint64_t line_count = document_line_count(document);
        uint64_t first_line = line_count - minimum<uint64_t>(line_count, 1 + random_below(seed, 12));
        uint64_t start_offset = document_line_range(document, first_line).start_offset;
        view_select_range(view, document, start_offset - minimum<uint64_t>(start_offset, random_below(seed, 2)),
                          document->size);
        view_execute_command(view, document, &layout, options, ViewCommand::DeleteLeft, false, row_count);
    } else if (choice == 17) {
        view_execute_command(view, document, &layout, options, ViewCommand::SelectAll, false, row_count);
        view_execute_command(view, document, &layout, options, ViewCommand::DeleteLeft, false, row_count);
    } else {
        layout = editor_area_layout(&fixture->area, &fixture->geometry);
        view_scroll_to_caret(view, &layout, row_count, fixture->geometry.viewport_cell_count);
        view_scroll_by(view, &layout, (float)random_below(seed, 4000) / 100.0f - 20.0f, 0.0f, row_count,
                       fixture->geometry.viewport_cell_count);
    }
}

// A frame with a press, moves and scrolling at random places of the area, and a frame with the release.
static void frames_with_input(Fixture *fixture, uint64_t *seed) {
    Rectangle rectangle = fixture->geometry.rectangle;
    PlatformEvent events[4] = {};
    for (uint32_t index = 0; index < 4; index += 1) {
        events[index].kind = index == 0 ? PlatformEventKind::PointerPress : PlatformEventKind::PointerMove;
        events[index].button = PointerButton::Left;
        events[index].press_count = index == 0 ? (uint8_t)(1 + random_below(seed, 3)) : 0;
        events[index].modifiers = random_below(seed, 4) == 0 ? MODIFIER_OPTION : 0;
        events[index].x = rectangle.x + (float)random_below(seed, 1000) / 1000.0f * (rectangle.width - 20.0f);
        events[index].y = rectangle.y - 40.0f + (float)random_below(seed, 1000) / 1000.0f * (rectangle.height + 80.0f);
    }
    events[0].y = clamp(events[0].y, rectangle.y, rectangle.y + rectangle.height - 1.0f);
    events[3].kind = PlatformEventKind::Scroll;
    events[3].scroll_phase = ScrollPhase::Single;
    events[3].x = rectangle.x + rectangle.width / 2.0f;
    events[3].y = rectangle.y + rectangle.height / 2.0f;
    events[3].delta_y = (float)random_below(seed, 2000) - 1000.0f;
    fixture_frame_with_events(fixture, events, 4);
    fixture_frame(fixture);
    events[0].kind = PlatformEventKind::PointerRelease;
    fixture_frame_with_events(fixture, events, 1);
}

static bool frame_shows_hunks(const Fixture *fixture) {
    const ThemeColor colors[] = {ThemeColor::DiffAddedBackground, ThemeColor::DiffRemovedBackground,
                                 ThemeColor::DiffAddedMarker,     ThemeColor::DiffModifiedMarker,
                                 ThemeColor::DiffRemovedMarker,   ThemeColor::DiffAddedEmphasis,
                                 ThemeColor::DiffRemovedEmphasis};
    for (ThemeColor color : colors) {
        if (fixture_count_color(fixture, fixture_color(fixture, color)) > 0) return true;
    }
    return false;
}

// Frames until the hunk details are complete, then the model.
static void check_frame_against_model(Fixture *fixture, Model *model, uint64_t *seed) {
    lex_document_again(fixture);
    fixture->area.detail_budget_nanoseconds = random_below(seed, 3) == 0 ? 0 : UINT64_MAX;
    EditorAreaResult result = fixture_frame(fixture);
    for (uint32_t frame = 0; result.needs_another_frame && frame < 100000; frame += 1) result = fixture_frame(fixture);
    CHECK(!result.needs_another_frame);
    model_check_frame(model, &result);
}

static void test_edits_between_frames(uint64_t seed, uint32_t round_count) {
    Arena arena = arena_create(64 << 20);
    Model model = {};
    model_create(&model);
    ViewOptions options = {};
    options.indent_width = 4;
    options.line_terminator = string_literal("\n");
    options.line_comment_prefix = string_literal("//");
    options.indent_increasing_characters = string_literal("{");
    uint64_t frame_without_hunks_count = 0;
    uint64_t frame_with_hunks_count = 0;
    uint64_t largest_row_count = 0;

    for (uint32_t round = 0; round < round_count; round += 1) {
        arena_rewind(&arena, 0);
        String text = random_text(&seed, &arena, 1 + random_below(&seed, 70));
        Fixture fixture = {};
        fixture_create(&fixture, 1.0f, text, Language::Cpp);
        fixture_set_distinct_colors(&fixture);
        fixture_set_base(&fixture, random_base_text(text, &seed, &arena));
        model_set_fixture(&model, &fixture);
        fixture.rectangle = {20.0f, 10.0f, 500.0f + (float)random_below(&seed, 400),
                             300.0f + (float)random_below(&seed, 300)};
        fixture.settings.should_wrap_lines = random_below(&seed, 2) == 0;
        fixture.settings.should_show_ghost_rows = random_below(&seed, 6) != 0;
        check_frame_against_model(&fixture, &model, &seed);

        for (uint32_t step = 0; step < 12; step += 1) {
            uint64_t change_sequence = fixture.document.change_sequence;
            uint32_t command_count = 1 + random_below(&seed, 4);
            for (uint32_t command = 0; command < command_count; command += 1) {
                apply_random_command(&fixture, &options, &seed, &arena);
                largest_row_count = maximum(largest_row_count, walk_all_rows(&fixture));
            }
            bool is_changed = fixture.document.change_sequence != change_sequence;

            // Frames before the hunks follow: with input, without the base, without start states.
            if (random_below(&seed, 4) == 0) fixture.area.diff_base = nullptr;
            if (random_below(&seed, 4) == 0) fixture.area.syntax_states = nullptr;
            fixture_frame(&fixture);
            if (is_changed) {
                CHECK(!frame_shows_hunks(&fixture));
                frame_without_hunks_count += 1;
            }
            frames_with_input(&fixture, &seed);
            walk_all_rows(&fixture);
            fixture.area.diff_base = &fixture.diff_base;
            fixture.area.syntax_states = &fixture.syntax_states;
            // The view has followed its own edits; the input of the frames above may have moved it.
            view_follow_document(&fixture.view, &fixture.document);

            document_diff_follow(&fixture.diff, &fixture.document);
            check_frame_against_model(&fixture, &model, &seed);
            if (frame_shows_hunks(&fixture)) frame_with_hunks_count += 1;
            uint32_t choice = random_below(&seed, 6);
            if (choice == 0) {
                Arena scratch = arena_create(16 << 20);
                document_diff_refine(&fixture.diff, &fixture.document, &fixture.diff_base, UINT64_MAX, &scratch);
                arena_destroy(&scratch);
                check_frame_against_model(&fixture, &model, &seed);
            } else if (choice == 1) {
                compute_hunks(&fixture);
                check_frame_against_model(&fixture, &model, &seed);
            } else if (choice == 2) {
                // Another base: no hunks until they are computed against it.
                String document_text = model_document_text(&arena, &fixture.document, 0, fixture.document.size);
                String base_text = random_base_text(document_text, &seed, &arena);
                diff_base_destroy(&fixture.diff_base);
                CHECK(diff_base_create(&fixture.diff_base, base_text, nullptr) == DiffBaseResult::Ok);
                document_diff_set_base(&fixture.diff, &fixture.document, DiffBaseKind::Present,
                                       fixture.diff_base.hashes.count);
                fixture_frame(&fixture);
                CHECK(!frame_shows_hunks(&fixture));
                compute_hunks(&fixture);
                check_frame_against_model(&fixture, &model, &seed);
            }
        }
        fixture_destroy(&fixture);
    }
    CHECK(frame_without_hunks_count > round_count && frame_with_hunks_count > round_count);
    printf("edits between frames: %llu frames before the hunks followed, %llu frames with hunks, up to %llu rows; "
           "%llu emphasized cells\n",
           (unsigned long long)frame_without_hunks_count, (unsigned long long)frame_with_hunks_count,
           (unsigned long long)largest_row_count, (unsigned long long)model.emphasized_cell_count);
    model_destroy(&model);
    arena_destroy(&arena);
}

int32_t main() {
    Arena arena = arena_create(1 << 16);
    String user_directory = test_user_directory_create(&arena);

    test_edits_between_frames(0xED175001, 60);

    test_directory_remove(user_directory);
    arena_destroy(&arena);
    return test_finish("app_editor_area_edits");
}
