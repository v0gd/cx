#include "test_app_editor_area_model.h"

// Frames of random documents, hunks, selections and scroll positions, compared with the model of
// test_app_editor_area_model.h.

static const char *const TEXT_FRAGMENTS[] = {
    "int ",
    "x",
    " = ",
    "42",
    ";",
    "// note ",
    "/* ",
    " */",
    "\"text\\n\"",
    "'c'",
    "return ",
    "(",
    ")",
    "{",
    "}",
    "0x1F",
    "#include <a>",
    " ",
    "    ",
    "\t",
    "name_of_it",
    "if (true) ",
    "`",
    "\"",
    "# ",
    "$x",
    "\xE5\x90\x8D\xE5\x89\x8D",           // two wide clusters
    "\xE6\xBC\xA2",                       // one wide cluster
    "\xF0\x9F\x99\x82",                   // an emoji
    "e\xCC\x81",                          // a combining mark
    "a\xCC\x88\xCC\x81",                  // two combining marks
    "\x01",                               // a control code
    "\x7F",
    "\xE2\x80\x8B",                       // an invisible code point
    "\xFF",                               // invalid bytes
    "\xC0\x80",
    "\xED\xA0\x80",
    "\r",
};
constexpr uint32_t TEXT_FRAGMENT_COUNT = sizeof(TEXT_FRAGMENTS) / sizeof(TEXT_FRAGMENTS[0]);

static uint32_t random_below(uint64_t *seed, uint32_t limit) {
    return (uint32_t)(random_next(seed) % limit);
}

static void append_fragments(StringBuilder *text, uint64_t *seed, uint64_t size) {
    uint64_t end_size = string_builder_string(text).size + size;
    while (string_builder_string(text).size < end_size) {
        if (random_below(seed, 64) == 0) {
            string_builder_append_byte(text, 0);
        } else {
            string_builder_append(text, string_from_c_string(TEXT_FRAGMENTS[random_below(seed, TEXT_FRAGMENT_COUNT)]));
        }
    }
}

// The content of one line: often short, sometimes empty, now and then longer than one segment or two.
static void append_line_content(StringBuilder *text, uint64_t *seed, bool may_be_long) {
    uint32_t choice = random_below(seed, 60);
    if (choice < 8) return;
    if (choice == 8 && may_be_long) {
        append_fragments(text, seed, SEGMENT_SIZE_LIMIT - 60 + random_below(seed, 120));
    } else if (choice == 9 && may_be_long) {
        append_fragments(text, seed, 2 * SEGMENT_SIZE_LIMIT + random_below(seed, 600));
    } else {
        append_fragments(text, seed, random_below(seed, 90));
    }
}

static void append_line_terminator(StringBuilder *text, uint64_t *seed) {
    string_builder_append(text, random_below(seed, 5) == 0 ? string_literal("\r\n") : string_literal("\n"));
}

static String random_document_text(uint64_t *seed, Arena *arena) {
    StringBuilder text = string_builder_create(1 << 20, arena);
    uint32_t line_count = random_below(seed, 8) == 0 ? random_below(seed, 3) : 1 + random_below(seed, 70);
    for (uint32_t line = 0; line < line_count; line += 1) {
        append_line_content(&text, seed, true);
        if (line + 1 < line_count || random_below(seed, 2) == 0) append_line_terminator(&text, seed);
    }
    CHECK(!text.is_truncated);
    return string_builder_string(&text);
}

// A base that differs from `document_text` by lines that are added, removed and modified.
static String random_base_text(String document_text, uint64_t *seed, Arena *arena) {
    StringBuilder base = string_builder_create(2 << 20, arena);
    uint32_t block_choice = random_below(seed, 3);
    uint64_t line_start = 0;
    uint32_t line = 0;
    while (line_start < document_text.size) {
        uint64_t line_end = line_start;
        while (line_end < document_text.size && document_text.data[line_end] != '\n') line_end += 1;
        if (line_end < document_text.size) line_end += 1;
        String line_text = string_slice(document_text, line_start, line_end);
        uint32_t choice = random_below(seed, 16);
        if (choice == 1 || choice == 3) {
            uint32_t removed_line_count = 1 + random_below(seed, 4);
            for (uint32_t index = 0; index < removed_line_count; index += 1) {
                append_line_content(&base, seed, random_below(seed, 4) == 0);
                append_line_terminator(&base, seed);
            }
        }
        if (line == 3 && block_choice == 0) {
            // More removed lines than are paired, and than are lexed above a viewport, inside a comment.
            uint32_t removed_line_count = 240 + random_below(seed, 400);
            string_builder_append(&base, string_literal("/* removed\n"));
            for (uint32_t index = 0; index < removed_line_count; index += 1) {
                if (index == removed_line_count / 2 && random_below(seed, 2) == 0) {
                    string_builder_append(&base, string_literal("*/ int "));
                }
                append_fragments(&base, seed, random_below(seed, 40));
                append_line_terminator(&base, seed);
            }
        }
        if (choice == 0) {
            // Only in the document.
        } else if (choice == 2 || choice == 3) {
            uint64_t cut_offset = random_below(seed, (uint32_t)line_text.size + 1);
            // Not inside a code point, so that the lines stay similar byte for byte.
            while (cut_offset > 0 && cut_offset < line_text.size && (line_text.data[cut_offset] & 0xC0) == 0x80) {
                cut_offset -= 1;
            }
            if (cut_offset > 0 && line_text.data[cut_offset - 1] == '\r') cut_offset -= 1;
            if (cut_offset == line_text.size && cut_offset > 0 && line_text.data[cut_offset - 1] == '\n') cut_offset -= 1;
            if (cut_offset > 0 && line_text.data[cut_offset - 1] == '\r') cut_offset -= 1;
            string_builder_append(&base, string_slice(line_text, 0, cut_offset));
            string_builder_append(&base, string_from_c_string(TEXT_FRAGMENTS[random_below(seed, TEXT_FRAGMENT_COUNT - 1)]));
            string_builder_append(&base, string_slice(line_text, cut_offset, line_text.size));
        } else {
            string_builder_append(&base, line_text);
        }
        line_start = line_end;
        line += 1;
    }
    if (random_below(seed, 4) == 0) {
        // Lines removed at the end of the document.
        if (base.size > 0 && string_builder_string(&base).data[base.size - 1] != '\n')
            string_builder_append_byte(&base, '\n');
        uint32_t removed_line_count = 1 + random_below(seed, 5);
        for (uint32_t index = 0; index < removed_line_count; index += 1) {
            string_builder_append(&base, string_literal("removed at the end /* "));
            append_fragments(&base, seed, random_below(seed, 30));
            if (index + 1 < removed_line_count) string_builder_append_byte(&base, '\n');
        }
    }
    CHECK(!base.is_truncated);
    return string_builder_string(&base);
}

static const char *const SEARCH_PATTERNS[] = {"x",      "int", "42",        "= ", "\xE5\x90\x8D\xE5\x89\x8D",
                                              "RETURN", "/*",  "name_of_it"};

static void set_random_selections(Fixture *fixture, uint64_t *seed) {
    uint32_t selection_count = 1 + random_below(seed, 6);
    for (uint32_t index = 0; index < selection_count; index += 1) {
        uint64_t start_offset = random_next(seed) % (fixture->document.size + 1);
        uint64_t size = random_below(seed, 3) == 0 ? 0 : random_below(seed, 200);
        if (index == 0) {
            view_select_range(&fixture->view, &fixture->document, start_offset, start_offset + size);
        } else {
            view_add_selection(&fixture->view, &fixture->document, start_offset, start_offset + size);
        }
        Selection *selection = &fixture->view.selections.items[fixture->view.main_selection_index];
        if (random_below(seed, 2) == 0) {
            uint64_t anchor_offset = selection->anchor_offset;
            selection->anchor_offset = selection->caret_offset;
            selection->caret_offset = anchor_offset;
        }
        selection->is_caret_at_row_end = random_below(seed, 2) == 0;
    }
}

// A rectangle on whole pixels inside the frame, from one that shows a single cell to an ordinary one.
static void set_random_rectangle(Fixture *fixture, uint64_t *seed) {
    UiMetrics metrics = ui_metrics(&fixture->atlas);
    uint32_t line_number_cell_count = fixture->settings.should_show_line_numbers ? 3 : 0;
    float gutter_width = (float)(line_number_cell_count + 2) * metrics.cell_width;
    float scrollbar_width = floorf(metrics.cell_width * 1.5f);
    uint32_t cell_count = random_below(seed, 4) == 0 ? 1 + random_below(seed, 20) : 20 + random_below(seed, 70);
    uint32_t row_count = random_below(seed, 4) == 0 ? random_below(seed, 4) : 4 + random_below(seed, 30);
    float width = gutter_width + scrollbar_width + (float)cell_count * metrics.cell_width +
                  (float)random_below(seed, (uint32_t)metrics.cell_width);
    float height =
        (float)row_count * metrics.cell_height + (float)(1 + random_below(seed, (uint32_t)metrics.cell_height - 1));
    fixture->rectangle = {(float)random_below(seed, 30), (float)random_below(seed, 20), width, height};
    ASSERT(fixture->rectangle.x + width <= fixture->frame_width && fixture->rectangle.y + height <= fixture->frame_height);
}

static void test_frames_against_model(uint64_t seed, uint32_t round_count, float scale_factor) {
    Arena arena = arena_create(64 << 20);
    Model model = {};
    model_create(&model);
    uint64_t first_seed = seed;
    uint64_t ghost_frame_count = 0;
    uint64_t scrolled_right_frame_count = 0;
    for (uint32_t round = 0; round < round_count; round += 1) {
        arena_rewind(&arena, 0);
        String document_text = random_document_text(&seed, &arena);
        Language language = (Language)random_below(&seed, (uint32_t)Language::Count);
        Fixture fixture = {};
        fixture_create(&fixture, scale_factor, document_text, language);
        fixture_set_distinct_colors(&fixture);
        if (random_below(&seed, 5) != 0) fixture_set_base(&fixture, random_base_text(document_text, &seed, &arena));
        model_set_fixture(&model, &fixture);

        for (uint32_t frame_index = 0; frame_index < 6; frame_index += 1) {
            fixture.settings.should_wrap_lines = random_below(&seed, 2) == 0;
            fixture.settings.tab_width = 1 + random_below(&seed, TAB_WIDTH_LIMIT);
            fixture.settings.should_show_line_numbers = random_below(&seed, 4) != 0;
            fixture.settings.should_show_ghost_rows = random_below(&seed, 5) != 0;
            fixture.area.is_focused = random_below(&seed, 4) != 0;
            fixture.area.is_caret_visible = random_below(&seed, 4) != 0;
            fixture.area.syntax_states = random_below(&seed, 8) == 0 ? nullptr : &fixture.syntax_states;
            fixture.area.search_pattern = {};
            if (random_below(&seed, 2) == 0) {
                fixture.area.search_pattern = string_from_c_string(SEARCH_PATTERNS[random_below(&seed, 8)]);
                fixture.area.search_options.is_case_sensitive = random_below(&seed, 2) == 0;
            }
            set_random_rectangle(&fixture, &seed);
            set_random_selections(&fixture, &seed);

            Layout layout = fixture_layout(&fixture);
            uint32_t row_count = fixture.geometry.viewport_row_count;
            uint32_t cell_count = fixture.geometry.viewport_cell_count;
            uint32_t scroll_choice = random_below(&seed, 3);
            if (scroll_choice == 0 && layout.hunk_count > 0) {
                // To a hunk, and from there a few rows up or down: into its ghost rows or its lines.
                const DiffHunk *hunk = &layout.hunks[random_below(&seed, layout.hunk_count)];
                double line_count = (double)document_line_count(&fixture.document);
                view_scroll_to_fraction(&fixture.view, &layout, (double)hunk->document_first_line / line_count, row_count);
                view_scroll_by(&fixture.view, &layout, (float)random_below(&seed, 1200) / 100.0f - 2.0f, 0.0f, row_count,
                               cell_count);
            } else if (scroll_choice == 1) {
                view_scroll_to_caret(&fixture.view, &layout, row_count, cell_count);
                view_scroll_by(&fixture.view, &layout, (float)random_below(&seed, 100) / 100.0f, 0.0f, row_count,
                               cell_count);
            } else {
                view_scroll_to_fraction(&fixture.view, &layout, (double)random_below(&seed, 1001) / 1000.0, row_count);
                float row_delta = (float)random_below(&seed, 2000) / 100.0f - 10.0f;
                float cell_delta = 0.0f;
                uint32_t cell_choice = random_below(&seed, 4);
                if (cell_choice == 0) cell_delta = (float)random_below(&seed, 4000) / 16.0f;
                if (cell_choice == 1) cell_delta = (float)(SEGMENT_SIZE_LIMIT - 40 + random_below(&seed, 60));
                if (cell_choice == 2) cell_delta = 3.0e6f;
                view_scroll_by(&fixture.view, &layout, row_delta, cell_delta, row_count, cell_count);
            }

            EditorAreaResult result = fixture_frame(&fixture);
            CHECK(!result.did_scroll && !result.was_pressed);
            uint64_t ghost_row_count = model.ghost_row_count;
            model_check_frame(&model, &result);
            if (model.ghost_row_count > ghost_row_count) ghost_frame_count += 1;
            if (fixture.view.scroll.first_cell > 0.0f) scrolled_right_frame_count += 1;
        }
        fixture_destroy(&fixture);
    }
    // The model has seen what it is there for.
    CHECK(ghost_frame_count > round_count / 2 && scrolled_right_frame_count > round_count / 2);
    printf("frames against the model, seed %llx: %llu rows, %llu cells, %llu glyphs, %llu carets; %llu emphasized, "
           "%llu matched and %llu selected cells; %llu colored ghost glyphs\n",
           (unsigned long long)first_seed, (unsigned long long)model.checked_row_count,
           (unsigned long long)model.checked_cell_count, (unsigned long long)model.checked_glyph_count,
           (unsigned long long)model.checked_caret_count, (unsigned long long)model.emphasized_cell_count,
           (unsigned long long)model.matched_cell_count, (unsigned long long)model.selected_cell_count,
           (unsigned long long)model.colored_ghost_glyph_count);
    model_destroy(&model);
    arena_destroy(&arena);
}

int32_t main() {
    Arena arena = arena_create(1 << 16);
    String user_directory = test_user_directory_create(&arena);

    test_frames_against_model(0x5EED0101, 100, 1.0f);
    test_frames_against_model(0x5EED0102, 30, 2.0f);

    test_directory_remove(user_directory);
    arena_destroy(&arena);
    return test_finish("app_editor_area_model");
}
