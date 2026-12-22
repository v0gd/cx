#include "test_app_editor_area_fixture.h"

// Pictures of the editor area for a person to look at: every case in both built-in themes at scale
// 2 and scale 1, written next to the test executable.

static const char DIFF_DOCUMENT[] = "#include <cstdint>\n"
                                    "#include <cstdio>\n"
                                    "\n"
                                    "// Counts the lines of a buffer.\n"
                                    "struct LineCounter {\n"
                                    "    uint64_t line_count;\n"
                                    "};\n"
                                    "\n"
                                    "static uint64_t count_lines(const char *text, uint64_t size) {\n"
                                    "    uint64_t line_count = 0;\n"
                                    "    for (uint64_t offset = 0; offset < size; offset += 1) {\n"
                                    "        if (text[offset] == '\\n') line_count += 1;\n"
                                    "    }\n"
                                    "    // The last line needs no newline.\n"
                                    "    if (size > 0 && text[size - 1] != '\\n') line_count += 1;\n"
                                    "    const char *message = \"lines:\\t%llu\\n\";\n"
                                    "    printf(message, line_count);\n"
                                    "    return line_count;\n"
                                    "}\n";

static const char WRAP_TEXT[] =
    "// A comment that is much longer than the viewport is wide, so that soft wrap cuts it into rows at the cells where "
    "words end, and a_very_long_identifier_without_any_break_in_it_that_goes_on_and_on_and_on_until_it_must_be_cut.\n"
    "const char *japanese = "
    "\"\xE6\xBC\xA2\xE5\xAD\x97\xE3\x81\xA8\xE3\x81\x8B\xE3\x81\xAA\xE3\x81\x8C\xE6\xB7\xB7\xE3\x81\x96"
    "\xE3\x81\xA3\xE3\x81\x9F\xE9\x95\xB7\xE3\x81\x84\xE8\xA1\x8C\xE3\x81\xAF\xE3\x80\x81\xE5\x8D\x98\xE8\xAA\x9E\xE3\x81"
    "\xAE"
    "\xE5\xA2\x83\xE7\x95\x8C\xE3\x81\xAA\xE3\x81\x97\xE3\x81\xA7\xE6\x8A\x98\xE3\x82\x8A\xE8\xBF\x94\xE3\x81\x95\xE3\x82"
    "\x8C"
    "\xE3\x81\xBE\xE3\x81\x99\xE3\x80\x82\xE6\xBC\xA2\xE5\xAD\x97\xE3\x81\xA8\xE3\x81\x8B\xE3\x81\xAA\xE3\x81\x8C\xE6\xB7"
    "\xB7"
    "\xE3\x81\x96\xE3\x81\xA3\xE3\x81\x9F\xE9\x95\xB7\xE3\x81\x84\xE8\xA1\x8C\xE3\x80\x82\";\n"
    "const char *emoji = \"\xF0\x9F\x98\x80 \xF0\x9F\x8E\x89 \xF0\x9F\x9A\x80 \xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x92\xBB "
    "\xF0\x9F\x87\xA9\xF0\x9F\x87\xAA \xF0\x9F\x91\x8D\xF0\x9F\x8F\xBD e\xCC\x81 "
    "\xF0\x9F\x98\x80\xF0\x9F\x8E\x89\xF0\x9F\x9A\x80"
    "\xF0\x9F\x98\x80\xF0\x9F\x8E\x89\xF0\x9F\x9A\x80\xF0\x9F\x98\x80\xF0\x9F\x8E\x89\xF0\x9F\x9A\x80\xF0\x9F\x98\x80\xF0"
    "\x9F\x8E\x89"
    "\xF0\x9F\x9A\x80\xF0\x9F\x98\x80\xF0\x9F\x8E\x89\xF0\x9F\x9A\x80\xF0\x9F\x98\x80\xF0\x9F\x8E\x89\xF0\x9F\x9A\x80\xF0"
    "\x9F\x98\x80"
    "\xF0\x9F\x8E\x89\xF0\x9F\x9A\x80\xF0\x9F\x98\x80\xF0\x9F\x8E\x89\xF0\x9F\x9A\x80\";\n"
    "\n"
    "int main() {\n"
    "\treturn 0;\t// tab characters\n"
    "}\n";

static const char ESCAPE_TEXT[] = "control codes: \x01 \x02 \x1B[0m \x7F and a NUL \0 inside\n"
                                  "invalid bytes: \xFF \xFE\xFD \xC0\x80 \xED\xA0\x80 \xF5 end\n"
                                  "invisible: [\xE2\x80\x8B] [\xEF\xBB\xBF] [\xE2\x80\xAE] [\xC2\x85]\n"
                                  "a carriage return \r inside a line, and one before the newline\r\n"
                                  "\ttab\tcharacters\tare\tempty\tcells\n"
                                  "plain text again\n";

static const char END_BASE[] = "static int32_t answer() {\n"
                               "    return 42;\n"
                               "}\n";
static const char END_TYPED[] = "static int32_t answer() {\n"
                                "    return 42;\n"
                                "}\n"
                                "// the end";
constexpr uint32_t PICTURE_COUNT = 10;

// Creates the fixture of one of the PICTURE_COUNT cases at `scale`; returns the name of the picture.
static const char *picture_prepare(Fixture *fixture, uint32_t picture, float scale, Arena *arena) {
    switch (picture) {
    case 0: {
        fixture_create(fixture, scale, string_literal(CPP_SAMPLE), Language::Cpp);
        fixture_set_picture_size(fixture, 600.0f, 360.0f);
        view_select_range(&fixture->view, &fixture->document, 61, 61);
        return "cpp";
    }
    case 1:
    case 6: {
        // Three copies, so that there is something to scroll and the scrollbar has marks.
        String document_text = string_literal(DIFF_DOCUMENT);
        String base_text = string_literal(CPP_SAMPLE);
        StringBuilder document_builder = string_builder_create(8192, arena);
        StringBuilder base_builder = string_builder_create(8192, arena);
        for (uint32_t copy = 0; copy < 3; copy += 1) {
            string_builder_append(&document_builder, copy == 1 ? base_text : document_text);
            string_builder_append(&base_builder, base_text);
        }
        fixture_create(fixture, scale, string_builder_string(&document_builder), Language::Cpp);
        fixture_set_base(fixture, string_builder_string(&base_builder));
        fixture_set_picture_size(fixture, 600.0f, 520.0f);
        view_select_range(&fixture->view, &fixture->document, 0, 0);
        if (picture == 1) return "diff";
        // The added line of the third copy at the top of the viewport: its mark begins where the thumb does.
        uint64_t line = document_line_count(&fixture->document) - 19;
        fixture->view.scroll.top_offset = document_line_range(&fixture->document, line).start_offset;
        return "diff_scrolled";
    }
    case 2: {
        fixture_create(fixture, scale, string_literal(WRAP_TEXT), Language::Cpp);
        fixture->settings.should_wrap_lines = true;
        fixture_set_picture_size(fixture, 520.0f, 360.0f);
        view_select_range(&fixture->view, &fixture->document, 150, 150);
        return "wrap";
    }
    case 3: {
        fixture_create(fixture, scale, string_literal(CPP_SAMPLE), Language::Cpp);
        fixture_set_picture_size(fixture, 600.0f, 360.0f);
        // A selection over lines with an empty one between, words, and a column of carets.
        view_select_range(&fixture->view, &fixture->document, 9, 98);
        for (uint64_t line = 10; line < 18; line += 1) {
            LineRange range = document_line_range(&fixture->document, line);
            uint64_t offset = minimum(range.start_offset + 12, range.content_end_offset);
            view_add_selection(&fixture->view, &fixture->document, offset, offset);
            if (line % 2 == 1 && range.content_end_offset > range.start_offset + 24) {
                view_add_selection(&fixture->view, &fixture->document, range.start_offset + 17, range.start_offset + 24);
            }
        }
        return "carets";
    }
    case 4: {
        fixture_create(fixture, scale, {(const uint8_t *)ESCAPE_TEXT, sizeof(ESCAPE_TEXT) - 1}, Language::PlainText);
        fixture->settings.tab_width = 8;
        fixture_set_picture_size(fixture, 600.0f, 200.0f);
        view_select_range(&fixture->view, &fixture->document, 10, 24);
        return "escapes";
    }
    case 5: {
        fixture_create(fixture, scale, string_literal(CPP_SAMPLE), Language::Cpp);
        fixture_set_picture_size(fixture, 600.0f, 360.0f);
        fixture->area.search_pattern = string_literal("count");
        LineRange range = document_line_range(&fixture->document, 11);
        view_select_range(&fixture->view, &fixture->document, range.start_offset + 13, range.start_offset + 18);
        return "search";
    }
    case 8: {
        // Text typed behind the final newline: an added line, which has no newline.
        fixture_create(fixture, scale, string_literal(END_TYPED), Language::Cpp);
        fixture_set_base(fixture, string_literal(END_BASE));
        fixture_set_picture_size(fixture, 420.0f, 150.0f);
        view_select_range(&fixture->view, &fixture->document, fixture->document.size, fixture->document.size);
        return "end_typed";
    }
    case 9: {
        // The final newline removed: the last line is modified, and only the words say how.
        fixture_create(fixture, scale, {(const uint8_t *)END_BASE, sizeof(END_BASE) - 2}, Language::Cpp);
        fixture_set_base(fixture, string_literal(END_BASE));
        fixture_set_picture_size(fixture, 420.0f, 150.0f);
        view_select_range(&fixture->view, &fixture->document, fixture->document.size, fixture->document.size);
        return "end_newline_removed";
    }
    default: {
        fixture_create(fixture, scale, string_literal(CPP_SAMPLE), Language::Cpp);
        fixture_set_picture_size(fixture, 600.0f, 360.0f);
        LineRange range = document_line_range(&fixture->document, 11);
        view_select_range(&fixture->view, &fixture->document, range.start_offset + 13, range.start_offset + 13);
        // "nihongo" being typed: the input method works on the last two clusters.
        fixture->area.composition = string_literal("\xE3\x81\xAB\xE3\x81\xBB\xE3\x82\x93\xE3\x81\x94");
        fixture->area.composition_selection_offset = 6;
        fixture->area.composition_selection_size = 6;
        return "composition";
    }
    }
}

static void test_pictures() {
    Arena arena = arena_create(1 << 20);
    for (uint32_t picture = 0; picture < PICTURE_COUNT; picture += 1) {
        for (uint32_t variant = 0; variant < THEME_BUILT_IN_COUNT * 2; variant += 1) {
            arena_rewind(&arena, 0);
            Fixture fixture = {};
            const char *name = picture_prepare(&fixture, picture, variant % 2 == 0 ? 2.0f : 1.0f, &arena);
            CHECK(theme_set_built_in(&fixture.theme, theme_built_in_name(variant / 2)));
            EditorAreaResult result = fixture_frame(&fixture);
            CHECK(!result.needs_another_frame);
            CHECK(fixture.list.instances.count > 40);
            fixture_write_picture(&fixture, name);
            fixture_destroy(&fixture);
        }
    }
    arena_destroy(&arena);
}

int32_t main() {
    Arena arena = arena_create(1 << 16);
    String user_directory = test_user_directory_create(&arena);

    test_pictures();

    test_directory_remove(user_directory);
    arena_destroy(&arena);
    return test_finish("app_editor_area_pictures");
}
