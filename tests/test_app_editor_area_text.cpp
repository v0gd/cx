#include "test_app_editor_area_fixture.h"

// Token colors, selections, carets, escapes, search matches and the composition, as instances of
// the draw list.

struct TokenExpectation {
    uint32_t row;
    uint32_t cell;
    const char *text;
    TokenKind kind;
};

static Color token_color(const Fixture *fixture, TokenKind kind) {
    return kind == TokenKind::Text ? fixture_color(fixture, ThemeColor::Text) : fixture->theme.token_colors[(uint32_t)kind];
}

static FontStyle token_style(const Fixture *fixture, TokenKind kind) {
    return kind == TokenKind::Text ? FontStyle::Regular : fixture->theme.token_styles[(uint32_t)kind];
}

static void check_token_expectations(Fixture *fixture, const TokenExpectation *expectations, uint32_t expectation_count) {
    fixture_frame(fixture);
    for (uint32_t index = 0; index < expectation_count; index += 1) {
        TokenExpectation expectation = expectations[index];
        CHECK(fixture_has_text(fixture, expectation.row, expectation.cell, expectation.text,
                               token_style(fixture, expectation.kind), token_color(fixture, expectation.kind)));
    }
}

struct LanguageSample {
    Language language;
    const char *text;
    TokenExpectation expectations[6];
    uint32_t expectation_count;
};

// clang-format off
static const LanguageSample LANGUAGE_SAMPLES[] = {
    {Language::Cpp, "return 42; // done\nchar *s = \"hi\";\n/* open\nstill */ while (1) {}",
     {{0, 0, "return", TokenKind::Keyword}, {0, 7, "42", TokenKind::Number}, {0, 11, "// done", TokenKind::Comment},
      {1, 10, "\"hi\"", TokenKind::String}, {3, 0, "still */", TokenKind::Comment}, {3, 9, "while", TokenKind::Keyword}}, 6},
    {Language::Python, "def f():\n    return \"s\"  # note\n'''doc\nstring'''",
     {{0, 0, "def", TokenKind::Keyword}, {1, 4, "return", TokenKind::Keyword}, {1, 11, "\"s\"", TokenKind::String},
      {1, 16, "# note", TokenKind::Comment}, {3, 0, "string'''", TokenKind::String}}, 5},
    {Language::Bash, "if true; then\n  echo \"x\" # note\nfi",
     {{0, 0, "if", TokenKind::Keyword}, {0, 9, "then", TokenKind::Keyword}, {1, 7, "\"x\"", TokenKind::String},
      {1, 11, "# note", TokenKind::Comment}, {2, 0, "fi", TokenKind::Keyword}}, 5},
    {Language::Go, "func main() {\n\treturn 1 // note\n}",
     {{0, 0, "func", TokenKind::Keyword}, {1, 4, "return", TokenKind::Keyword}, {1, 11, "1", TokenKind::Number},
      {1, 13, "// note", TokenKind::Comment}}, 4},
    {Language::JavaScript, "const a = 'x'; // note\nlet n = 5;",
     {{0, 0, "const", TokenKind::Keyword}, {0, 10, "'x'", TokenKind::String}, {0, 15, "// note", TokenKind::Comment},
      {1, 0, "let", TokenKind::Keyword}, {1, 8, "5", TokenKind::Number}}, 5},
    {Language::TypeScript, "let n = 5; // note\nconst s = \"t\";",
     {{0, 0, "let", TokenKind::Keyword}, {0, 8, "5", TokenKind::Number}, {0, 11, "// note", TokenKind::Comment},
      {1, 10, "\"t\"", TokenKind::String}}, 4},
    {Language::PlainText, "return 42; // done\n\"hi\"",
     {{0, 0, "return 42; // done", TokenKind::Text}, {1, 0, "\"hi\"", TokenKind::Text}}, 2},
};
// clang-format on

static void test_token_colors_per_language() {
    for (const LanguageSample &sample : LANGUAGE_SAMPLES) {
        Fixture fixture = {};
        fixture_create(&fixture, 1.0f, string_from_c_string(sample.text), sample.language);
        fixture.settings.tab_width = 4;
        check_token_expectations(&fixture, sample.expectations, sample.expectation_count);
        CHECK(theme_set_built_in(&fixture.theme, string_literal("light")));
        check_token_expectations(&fixture, sample.expectations, sample.expectation_count);
        fixture_destroy(&fixture);
    }
}

// Every glyph of the C++ sample has the color and style of the token the lexer gives its byte, the
// lexer being run here over the whole lines with the states carried from line to line.
static void test_token_colors_against_lexer() {
    Fixture fixture = {};
    fixture_create(&fixture, 2.0f, string_literal(CPP_SAMPLE), Language::Cpp);
    fixture_frame(&fixture);
    Arena arena = arena_create(1 << 20);
    Token *tokens = arena_allocate_array<Token>(&arena, 4096);
    uint8_t *bytes = arena_allocate(&arena, 4096, 1);
    SyntaxState state = {};
    uint32_t glyph_count = 0;
    uint32_t colored_glyph_count = 0;
    for (uint64_t line = 0; line < document_line_count(&fixture.document); line += 1) {
        LineRange range = document_line_range(&fixture.document, line);
        uint64_t size = range.content_end_offset - range.start_offset;
        document_read(&fixture.document, range.start_offset, bytes, size);
        uint32_t token_count = 0;
        state = syntax_lex_line(Language::Cpp, state, {bytes, size}, tokens, 4096, &token_count);
        for (uint32_t offset = 0; offset < size; offset += 1) {
            if (bytes[offset] == ' ') continue;
            TokenKind kind = TokenKind::Text;
            for (uint32_t index = 0; index < token_count; index += 1) {
                if (tokens[index].start_offset <= offset && offset < tokens[index].end_offset) kind = tokens[index].kind;
            }
            CHECK(fixture_has_glyph(&fixture, fixture_cell_x(&fixture, offset), fixture_row_y(&fixture, (uint32_t)line),
                                    {bytes + offset, 1}, 1, token_style(&fixture, kind), token_color(&fixture, kind)));
            glyph_count += 1;
            if (kind != TokenKind::Text) colored_glyph_count += 1;
        }
    }
    CHECK(colored_glyph_count > 150);
    // Besides the text only the line numbers: 9 of one digit and 11 of two.
    CHECK(fixture_count_glyphs(&fixture) == glyph_count + 9 + 22);

    // Without start states every line is lexed from the all-zero state: the second line of the
    // block comment is code.
    fixture.area.syntax_states = nullptr;
    fixture_frame(&fixture);
    CHECK(fixture_has_text(&fixture, 8, 0, "/* A block comment", token_style(&fixture, TokenKind::Comment),
                           token_color(&fixture, TokenKind::Comment)));
    CHECK(fixture_has_text(&fixture, 9, 3, "over two lines", FontStyle::Regular, fixture_color(&fixture, ThemeColor::Text)));
    arena_destroy(&arena);
    fixture_destroy(&fixture);
}

// A line longer than the viewport is lexed only as far as it is visible, and still every visible
// glyph has the color the whole line gives it: here the name of a function that reaches far behind
// the right edge, which only the '(' at its end makes a function.
static void test_token_colors_of_cut_lines() {
    Arena arena = arena_create(1 << 20);
    StringBuilder text = string_builder_create(200000, &arena);
    string_builder_append(&text, string_literal("int x = 1; "));
    for (uint32_t index = 0; index < 3000; index += 1) string_builder_append(&text, string_literal("name"));
    string_builder_append(&text, string_literal("(2); /* tail */\n"));
    // A line above SYNTAX_LINE_SIZE_LIMIT: a comment that begins behind the limit is plain text.
    for (uint32_t index = 0; index < SYNTAX_LINE_SIZE_LIMIT / 8; index += 1) {
        string_builder_append(&text, string_literal("a = 12; "));
    }
    string_builder_append(&text, string_literal("/* behind the limit */ return;"));
    Fixture fixture = {};
    fixture_create(&fixture, 1.0f, string_builder_string(&text), Language::Cpp);
    fixture_frame(&fixture);
    Color function_color = token_color(&fixture, TokenKind::Function);
    FontStyle function_style = token_style(&fixture, TokenKind::Function);
    Color number_color = token_color(&fixture, TokenKind::Number);
    FontStyle number_style = token_style(&fixture, TokenKind::Number);
    CHECK(fixture_has_text(&fixture, 0, 0, "int", token_style(&fixture, TokenKind::Type),
                           token_color(&fixture, TokenKind::Type)));
    CHECK(fixture_has_text(&fixture, 0, 8, "1", number_style, number_color));
    CHECK(fixture_has_text(&fixture, 0, 11, "namenamename", function_style, function_color));
    uint32_t last_cell = fixture.geometry.viewport_cell_count - 1;
    const char *name = "name";
    CHECK(fixture_has_glyph(&fixture, fixture_cell_x(&fixture, last_cell), fixture_row_y(&fixture, 0),
                            {(const uint8_t *)name + (last_cell - 11) % 4, 1}, 1, function_style, function_color));
    // The second row of the line is its second segment, which starts SEGMENT_STRIDE bytes into the
    // line: the name goes on in the same color.
    CHECK((SEGMENT_STRIDE - 11) % 4 == 2);
    CHECK(fixture_has_text(&fixture, 1, 0, "menamename", function_style, function_color));

    // The second line has 9 segments. Its numbers are colored up to the limit, also in the last
    // segment, and behind the limit comment and keyword are plain text.
    CHECK(fixture_has_text(&fixture, 2, 4, "12", number_style, number_color));
    CHECK(fixture_has_text(&fixture, 2, 0, "a =", FontStyle::Regular, fixture_color(&fixture, ThemeColor::Text)));
    CHECK(SYNTAX_LINE_SIZE_LIMIT - 8 * SEGMENT_STRIDE == 24);
    CHECK(fixture_has_text(&fixture, 10, 4, "12", number_style, number_color));
    CHECK(fixture_has_text(&fixture, 10, 20, "12", number_style, number_color));
    CHECK(fixture_has_text(&fixture, 10, 24, "/* behind the limit */ return;", FontStyle::Regular,
                           fixture_color(&fixture, ThemeColor::Text)));
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

static bool row_mask_is(const Fixture *fixture, uint32_t row, ThemeColor color, const char *cells, Arena *arena) {
    uint64_t used_size = arena->used_size;
    bool is_equal =
        string_equals(fixture_row_mask(fixture, row, fixture_color(fixture, color), arena), mask_expect(cells, arena));
    arena_rewind(arena, used_size);
    return is_equal;
}

// An escape is its digits in the escape color on the escape background; a tab character is empty
// cells up to the next tab stop.
static void test_escapes_and_tab_characters() {
    Fixture fixture = {};
    Arena arena = arena_create(1 << 20);
    fixture_create(&fixture, 1.0f,
                   string_literal("a\x01"
                                  "b\xFFz\n\tx\ty\n\xE2\x80\x8Bw\r\nend\rmid"),
                   Language::PlainText);
    fixture.settings.tab_width = 4;
    view_select_range(&fixture.view, &fixture.document, fixture.document.size, fixture.document.size);
    fixture_frame(&fixture);
    Color text_color = fixture_color(&fixture, ThemeColor::Text);
    Color escape_color = fixture_color(&fixture, ThemeColor::EscapeText);
    CHECK(fixture_has_text(&fixture, 0, 0, "a", FontStyle::Regular, text_color));
    CHECK(fixture_has_text(&fixture, 0, 1, "01", FontStyle::Regular, escape_color));
    CHECK(fixture_has_text(&fixture, 0, 3, "b", FontStyle::Regular, text_color));
    CHECK(fixture_has_text(&fixture, 0, 4, "FF", FontStyle::Regular, escape_color));
    CHECK(fixture_has_text(&fixture, 0, 6, "z", FontStyle::Regular, text_color));
    CHECK(row_mask_is(&fixture, 0, ThemeColor::EscapeBackground, ".##.##", &arena));
    CHECK(fixture_has_text(&fixture, 1, 4, "x", FontStyle::Regular, text_color));
    CHECK(fixture_has_text(&fixture, 1, 8, "y", FontStyle::Regular, text_color));
    CHECK(row_mask_is(&fixture, 1, ThemeColor::EscapeBackground, "", &arena));
    // U+200B has no width of its own: four digits. The "\r" of "\r\n" belongs to the line
    // terminator and is not shown; one inside a line is an escape.
    CHECK(fixture_has_text(&fixture, 2, 0, "200B", FontStyle::Regular, escape_color));
    CHECK(fixture_has_text(&fixture, 2, 4, "w", FontStyle::Regular, text_color));
    CHECK(row_mask_is(&fixture, 2, ThemeColor::EscapeBackground, "####", &arena));
    CHECK(fixture_has_text(&fixture, 3, 3, "0D", FontStyle::Regular, escape_color));
    CHECK(fixture_has_text(&fixture, 3, 5, "mid", FontStyle::Regular, text_color));
    CHECK(row_mask_is(&fixture, 3, ThemeColor::EscapeBackground, "...##", &arena));
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

static void test_search_matches() {
    Fixture fixture = {};
    Arena arena = arena_create(1 << 20);
    fixture_create(&fixture, 1.0f, string_literal("foo bar foo\nxfoo Foo\n\n\tfoofoo \xE6\xBC\xA2 foo"),
                   Language::PlainText);
    fixture.settings.tab_width = 4;
    ThemeColor match = ThemeColor::SearchMatchBackground;
    fixture_frame(&fixture);
    CHECK(fixture_count_color(&fixture, fixture_color(&fixture, match)) == 0);

    fixture.area.search_pattern = string_literal("foo");
    fixture_frame(&fixture);
    CHECK(row_mask_is(&fixture, 0, match, "###.....###", &arena));
    CHECK(row_mask_is(&fixture, 1, match, ".###.###", &arena));
    CHECK(row_mask_is(&fixture, 2, match, "", &arena));
    CHECK(row_mask_is(&fixture, 3, match, "....######....###", &arena));
    CHECK(fixture_count_color(&fixture, fixture_color(&fixture, match)) == 7);
    fixture.area.search_options.is_case_sensitive = true;
    fixture_frame(&fixture);
    CHECK(row_mask_is(&fixture, 1, match, ".###", &arena));
    fixture.area.search_options.is_whole_word = true;
    fixture_frame(&fixture);
    CHECK(row_mask_is(&fixture, 0, match, "###.....###", &arena));
    CHECK(row_mask_is(&fixture, 1, match, "", &arena));
    CHECK(row_mask_is(&fixture, 3, match, "..............###", &arena));
    fixture.area.search_options = {};

    // A match over a line terminator covers the text cells of both rows; one over a tab character
    // and a wide cluster covers their cells.
    fixture.area.search_pattern = string_literal("foo\nx");
    fixture_frame(&fixture);
    CHECK(row_mask_is(&fixture, 0, match, "........###", &arena));
    CHECK(row_mask_is(&fixture, 1, match, "#", &arena));
    fixture.area.search_pattern = string_literal("\tfoo");
    fixture_frame(&fixture);
    CHECK(row_mask_is(&fixture, 3, match, "#######", &arena));
    fixture.area.search_pattern = string_literal("\xE6\xBC\xA2 f");
    fixture_frame(&fixture);
    CHECK(row_mask_is(&fixture, 3, match, "...........####", &arena));

    // A match that begins above the first row reaches into it.
    fixture.area.search_pattern = string_literal("bar foo\nxfoo");
    fixture.rectangle.height = 2.0f * fixture.ui.metrics.cell_height;
    Layout layout = fixture_layout(&fixture);
    view_scroll_by(&fixture.view, &layout, 1.0f, 0.0f, 2, fixture.geometry.viewport_cell_count);
    fixture_frame(&fixture);
    CHECK(view_top_row(&fixture.view, &layout).line == 1);
    CHECK(row_mask_is(&fixture, 0, match, "####", &arena));
    // Selections are drawn over matches.
    fixture.area.search_pattern = string_literal("Foo");
    view_select_range(&fixture.view, &fixture.document, 12, 21);
    fixture_frame(&fixture);
    uint64_t match_index = 0;
    uint64_t selection_index = 0;
    for (uint64_t index = 0; index < fixture.list.instances.count; index += 1) {
        const DrawInstance *instance = &fixture.list.instances.items[index];
        if (instance->kind != DrawKind::Rectangle || instance->y != fixture_row_y(&fixture, 0)) continue;
        if (color_equals(instance->color, fixture_color(&fixture, match))) match_index = index;
        if (color_equals(instance->color, fixture_color(&fixture, ThemeColor::SelectionBackground)) &&
            selection_index == 0) {
            selection_index = index;
        }
    }
    CHECK(match_index != 0 && match_index < selection_index);
    fixture_destroy(&fixture);

    // More matches in view than the limit: the first EDITOR_AREA_SEARCH_MATCH_LIMIT are shown.
    StringBuilder text = string_builder_create(1 << 16, &arena);
    for (uint32_t line = 0; line < 100; line += 1) {
        for (uint32_t index = 0; index < 60; index += 1) string_builder_append(&text, string_literal("a "));
        string_builder_append_byte(&text, '\n');
    }
    fixture_create(&fixture, 1.0f, string_builder_string(&text), Language::PlainText);
    fixture.rectangle = {0.0f, 0.0f, 1200.0f, 2000.0f};
    fixture.frame_height = 2000.0f;
    fixture.area.search_pattern = string_literal("a");
    fixture_frame(&fixture);
    CHECK(fixture.geometry.viewport_row_count >= 100);
    CHECK(fixture_count_color(&fixture, fixture_color(&fixture, match)) == EDITOR_AREA_SEARCH_MATCH_LIMIT);
    // A pattern above the size limit of the search highlights nothing.
    uint8_t *long_pattern = arena_allocate(&arena, SEARCH_PATTERN_SIZE_LIMIT + 1, 1);
    memset(long_pattern, 'a', SEARCH_PATTERN_SIZE_LIMIT + 1);
    fixture.area.search_pattern = {long_pattern, SEARCH_PATTERN_SIZE_LIMIT + 1};
    fixture_frame(&fixture);
    CHECK(fixture_count_color(&fixture, fixture_color(&fixture, match)) == 0);
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

// Rows that are much longer than the viewport is wide: the matches in the visible cells of every
// row are shown, however many matches the rows hold outside them.
static void test_search_matches_of_long_rows() {
    Arena arena = arena_create(8 << 20);
    uint64_t size = 1 << 20;
    uint8_t *bytes = arena_allocate(&arena, size, 1);
    for (uint64_t index = 0; index < size; index += 1) bytes[index] = index % 2 == 0 ? 'a' : 'b';
    Fixture fixture = {};
    fixture_create_unlexed(&fixture, 1.0f, {bytes, size}, Language::PlainText);
    ThemeColor match = ThemeColor::SearchMatchBackground;
    const char *every_second = "#.#.#.#.#.#.#.#.#.#.#.#.#.#.#.#.#.#.#.#.#.#.#.#.#.#.#.#.#.#.#.#.";
    const char *every_other = ".#.#.#.#.#.#.#.#.#.#.#.#.#.#.#.#.#.#.#.#.#.#.#.#.#.#.#.#.#.#.#.#";
    fixture.area.search_pattern = string_literal("a");
    // A viewport of whole cells, so that no match is cut at its right edge.
    float cell_width = ui_metrics(&fixture.atlas).cell_width;
    fixture.rectangle.width = 105.0f * cell_width + floorf(1.5f * cell_width);
    fixture_frame(&fixture);
    uint32_t row_count = fixture.geometry.viewport_row_count;
    CHECK(row_count >= 40 && fixture.geometry.viewport_cell_count == 100);
    // The rows are segments of SEGMENT_STRIDE bytes, an odd number: every second row starts with "b".
    for (uint32_t row = 0; row < row_count; row += 1) {
        CHECK(row_mask_is(&fixture, row, match, row % 2 == 0 ? every_second : every_other, &arena));
    }
    fixture.view.scroll.first_cell = 4001.0f;
    fixture_frame(&fixture);
    for (uint32_t row = 0; row < row_count; row += 1) {
        CHECK(row_mask_is(&fixture, row, match, row % 2 == 0 ? every_other : every_second, &arena));
    }
    fixture_destroy(&fixture);

    // A match across the boundary of two segments shows in the first cells of the second one, and
    // with the first one scrolled to its end in its last cells too.
    memset(bytes, '-', 3 * SEGMENT_STRIDE);
    memcpy(bytes + SEGMENT_STRIDE - 2, "needle", 6);
    fixture_create_unlexed(&fixture, 1.0f, {bytes, 3 * SEGMENT_STRIDE}, Language::PlainText);
    fixture.area.search_pattern = string_literal("needle");
    fixture_frame(&fixture);
    CHECK(row_mask_is(&fixture, 0, match, "", &arena) && row_mask_is(&fixture, 1, match, "####", &arena));
    CHECK(fixture_count_color(&fixture, fixture_color(&fixture, match)) == 1);
    fixture.view.scroll.first_cell = (float)(SEGMENT_STRIDE - 10);
    fixture_frame(&fixture);
    CHECK(row_mask_is(&fixture, 0, match, "........##", &arena) && row_mask_is(&fixture, 1, match, "", &arena));
    CHECK(fixture_count_color(&fixture, fixture_color(&fixture, match)) == 1);
    fixture_destroy(&fixture);

    // With soft wrap a match across two rows shows in both.
    fixture_create(&fixture, 1.0f, string_literal("one two three four five six seven eight nine ten"), Language::PlainText);
    fixture.settings.should_wrap_lines = true;
    fixture.rectangle.width = ui_metrics(&fixture.atlas).cell_width * 30.0f;
    fixture.area.search_pattern = string_literal("four five six");
    fixture_frame(&fixture);
    Layout layout = fixture_layout(&fixture);
    RowIterator iterator;
    row_iterator_set(&iterator, &layout, {0, 0, 0, false});
    CHECK(iterator.row.end_offset > 14 && iterator.row.end_offset < 27);
    uint32_t first_row_cell_count = (uint32_t)iterator.row.end_offset;
    uint8_t expected[2][MASK_CELL_COUNT + 1] = {};
    for (uint32_t cell = 0; cell < MASK_CELL_COUNT; cell += 1) {
        expected[0][cell] = cell >= 14 && cell < first_row_cell_count ? '#' : '.';
        expected[1][cell] = cell + first_row_cell_count < 27 ? '#' : '.';
    }
    CHECK(row_mask_is(&fixture, 0, match, (const char *)expected[0], &arena));
    CHECK(row_mask_is(&fixture, 1, match, (const char *)expected[1], &arena));
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

static void test_composition() {
    Fixture fixture = {};
    Arena arena = arena_create(1 << 20);
    fixture_create(&fixture, 1.0f, string_literal("hello world\nsecond"), Language::PlainText);
    UiMetrics metrics = ui_metrics(&fixture.atlas);
    fixture.rectangle.width = 5.0f * metrics.cell_width + 20.0f * metrics.cell_width + floorf(1.5f * metrics.cell_width);
    view_select_range(&fixture.view, &fixture.document, 5, 5);
    // Two wide clusters and a letter: five cells. The input method works on the second cluster.
    fixture.area.composition = string_literal("\xE6\xBC\xA2\xE5\xAD\x97x");
    fixture.area.composition_selection_offset = 3;
    fixture.area.composition_selection_size = 3;
    EditorAreaResult result = fixture_frame(&fixture);
    CHECK(fixture.geometry.viewport_cell_count == 20);
    Color text_color = fixture_color(&fixture, ThemeColor::Text);
    Color background = fixture_color(&fixture, ThemeColor::EditorBackground);
    float y = fixture_row_y(&fixture, 0);
    CHECK(fixture_count_rectangles(
              &fixture, {fixture_cell_x(&fixture, 5), y, 5.0f * metrics.cell_width, metrics.cell_height}, background) == 1);
    CHECK(fixture_has_glyph(&fixture, fixture_cell_x(&fixture, 5), y, string_literal("\xE6\xBC\xA2"), 2, FontStyle::Regular,
                            text_color));
    CHECK(fixture_has_glyph(&fixture, fixture_cell_x(&fixture, 7), y, string_literal("\xE5\xAD\x97"), 2, FontStyle::Regular,
                            text_color));
    CHECK(
        fixture_has_glyph(&fixture, fixture_cell_x(&fixture, 9), y, string_literal("x"), 1, FontStyle::Regular, text_color));
    float thickness = maximum(fixture.atlas.stroke_thickness, 1.0f);
    float underline_y = y + fixture.atlas.underline_offset;
    CHECK(fixture_count_rectangles(
              &fixture, {fixture_cell_x(&fixture, 5), underline_y, 5.0f * metrics.cell_width, thickness}, text_color) == 1);
    CHECK(fixture_count_rectangles(&fixture,
                                   {fixture_cell_x(&fixture, 7), underline_y, 2.0f * metrics.cell_width, 2.0f * thickness},
                                   text_color) == 1);
    // The caret stands behind the part the input method works on; the candidate window belongs
    // to the start of the composition.
    Rectangle caret = {fixture_cell_x(&fixture, 9), y, metrics.border, metrics.cell_height};
    CHECK(fixture_count_rectangles(&fixture, caret, fixture_color(&fixture, ThemeColor::Caret)) == 1);
    CHECK(fixture_count_color(&fixture, fixture_color(&fixture, ThemeColor::Caret)) == 1);
    CHECK(result.main_caret_rectangle.x == fixture_cell_x(&fixture, 5) && result.main_caret_rectangle.y == y);
    CHECK(result.main_caret_rectangle.height == metrics.cell_height);
    // The composition is drawn after the text of its row, which it covers.
    uint64_t background_index = 0;
    uint64_t space_glyph_index = 0;
    for (uint64_t index = 0; index < fixture.list.instances.count; index += 1) {
        const DrawInstance *instance = &fixture.list.instances.items[index];
        if (instance->kind == DrawKind::Rectangle && instance->x == fixture_cell_x(&fixture, 5) && instance->y == y &&
            color_equals(instance->color, background) && instance->width == 5.0f * metrics.cell_width) {
            background_index = index;
        }
    }
    AtlasGlyph glyph =
        glyph_atlas_get_at_level(&fixture.atlas, string_literal("w"), 1, FontStyle::Regular,
                                 text_color_smoothing_level(text_color.red, text_color.green, text_color.blue));
    for (uint64_t index = 0; index < fixture.list.instances.count; index += 1) {
        const DrawInstance *instance = &fixture.list.instances.items[index];
        if (instance->kind != DrawKind::Rectangle && instance->atlas_x == (float)glyph.atlas_x &&
            instance->atlas_y == (float)glyph.atlas_y && instance->y == y + (float)glyph.offset_y) {
            space_glyph_index = index;
        }
    }
    CHECK(space_glyph_index != 0 && space_glyph_index < background_index);

    // At the end of the line with 20 cells of viewport and 11 of text, a composition of 12 cells
    // is moved left so that it ends in front of the last cell, which is left for the caret.
    view_select_range(&fixture.view, &fixture.document, 11, 11);
    fixture.area.composition = string_literal("abcdefghijkl");
    fixture.area.composition_selection_offset = 12;
    fixture.area.composition_selection_size = 0;
    result = fixture_frame(&fixture);
    CHECK(fixture_has_text(&fixture, 0, 7, "abcdefghijkl", FontStyle::Regular, text_color));
    CHECK(result.main_caret_rectangle.x == fixture_cell_x(&fixture, 7));
    caret.x = fixture_cell_x(&fixture, 19);
    CHECK(fixture_count_rectangles(&fixture, caret, fixture_color(&fixture, ThemeColor::Caret)) == 1);
    // One longer than the viewport shows its first cells.
    fixture.area.composition = string_literal("0123456789012345678901234567890123456789");
    fixture.area.composition_selection_offset = 40;
    result = fixture_frame(&fixture);
    CHECK(fixture_has_text(&fixture, 0, 0, "0123456789012345678", FontStyle::Regular, text_color));
    CHECK(!fixture_has_text(&fixture, 0, 19, "9", FontStyle::Regular, text_color));
    CHECK(result.main_caret_rectangle.x == fixture_cell_x(&fixture, 0));
    CHECK(fixture_count_rectangles(&fixture, caret, fixture_color(&fixture, ThemeColor::Caret)) == 1);
    // Offsets of the input method that lie outside the composition are clamped.
    fixture.area.composition = string_literal("ab");
    fixture.area.composition_selection_offset = 4000000000u;
    fixture.area.composition_selection_size = 4000000000u;
    result = fixture_frame(&fixture);
    CHECK(fixture_has_text(&fixture, 0, 11, "ab", FontStyle::Regular, text_color));
    // No composition is drawn when the main caret is not in view.
    view_select_range(&fixture.view, &fixture.document, 5, 5);
    fixture.view.scroll.first_cell = 8.0f;
    result = fixture_frame(&fixture);
    CHECK(result.main_caret_rectangle.width == 0.0f);
    CHECK(!fixture_has_text(&fixture, 0, 0, "ab", FontStyle::Regular, text_color));
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

// Whether "return" at the start of viewport row `row` has the color of `kind`.
static bool row_starts_with_return(Fixture *fixture, uint32_t row, TokenKind kind) {
    return fixture_has_text(fixture, row, 0, "return", token_style(fixture, kind), token_color(fixture, kind));
}

// A base whose lines 1 to 600 are removed in the document: a comment that opens in a line of
// `first_line_size` bytes and holds lines of `line_size` bytes that begin with "return".
static String ghost_comment_base(Arena *arena, uint32_t first_line_size, uint32_t line_size) {
    StringBuilder base = string_builder_create(1 << 20, arena);
    string_builder_append(&base, string_literal("int a;\n/*"));
    for (uint32_t index = 2; index < first_line_size; index += 1) string_builder_append_byte(&base, ' ');
    string_builder_append_byte(&base, '\n');
    for (uint32_t line = 0; line < 599; line += 1) {
        string_builder_append(&base, string_literal("return 1;"));
        for (uint32_t index = 9; index < line_size; index += 1) string_builder_append_byte(&base, ' ');
        string_builder_append_byte(&base, '\n');
    }
    string_builder_append(&base, string_literal("*/ return 2;\nint b;\n"));
    CHECK(!base.is_truncated);
    return string_builder_string(&base);
}

// Draws a frame with ghost line `ghost_line` of the hunk of ghost_comment_base at the top.
static void frame_at_ghost_line(Fixture *fixture, uint32_t ghost_line) {
    Layout layout = fixture_layout(fixture);
    view_scroll_to_fraction(&fixture->view, &layout, 0.0, fixture->geometry.viewport_row_count);
    view_scroll_by(&fixture->view, &layout, (float)(1 + ghost_line), 0.0f, fixture->geometry.viewport_row_count,
                   fixture->geometry.viewport_cell_count);
    fixture_frame(fixture);
    layout = fixture_layout(fixture);
    RowPosition top_row = view_top_row(&fixture->view, &layout);
    CHECK(top_row.is_ghost && top_row.line == 1 + ghost_line);
}

static void test_ghost_line_tokens() {
    // A removed comment: its later lines are comment only by the state the line above left.
    Fixture fixture = {};
    fixture_create(&fixture, 1.0f, string_literal("int a;\nint b;\n"), Language::Cpp);
    fixture_set_base(&fixture, string_literal("int a;\n/* removed\nreturn 1;\n\nreturn 2; */ return 3;\nint b;\n"));
    fixture_frame(&fixture);
    CHECK(fixture_has_text(&fixture, 1, 0, "/* removed", token_style(&fixture, TokenKind::Comment),
                           token_color(&fixture, TokenKind::Comment)));
    CHECK(row_starts_with_return(&fixture, 2, TokenKind::Comment));
    CHECK(row_starts_with_return(&fixture, 4, TokenKind::Comment));
    CHECK(fixture_has_text(&fixture, 4, 13, "return", token_style(&fixture, TokenKind::Keyword),
                           token_color(&fixture, TokenKind::Keyword)));
    CHECK(fixture_has_text(&fixture, 5, 0, "int", token_style(&fixture, TokenKind::Type),
                           token_color(&fixture, TokenKind::Type)));
    fixture_destroy(&fixture);

    // The first ghost line starts in the state of the document line its hunk stands at, as far as
    // there are states.
    fixture_create(&fixture, 1.0f, string_literal("/* open\nkept\n*/\n"), Language::Cpp);
    fixture_set_base(&fixture, string_literal("/* open\nkept\nreturn 1;\nreturn 2;\n*/\n"));
    fixture_frame(&fixture);
    CHECK(row_starts_with_return(&fixture, 2, TokenKind::Comment) &&
          row_starts_with_return(&fixture, 3, TokenKind::Comment));
    fixture.area.syntax_states = nullptr;
    fixture_frame(&fixture);
    CHECK(row_starts_with_return(&fixture, 2, TokenKind::Keyword) &&
          row_starts_with_return(&fixture, 3, TokenKind::Keyword));
    fixture_destroy(&fixture);

    // Lines removed at the end of the document stand at its empty last line and start in its state.
    fixture_create(&fixture, 1.0f, string_literal("/* open\nkept\n"), Language::Cpp);
    fixture_set_base(&fixture, string_literal("/* open\nkept\nreturn 1;\nreturn 2;\n"));
    CHECK(fixture.diff.hunks.count == 1 && fixture.diff.hunks.items[0].document_first_line == 2);
    fixture_frame(&fixture);
    CHECK(row_starts_with_return(&fixture, 2, TokenKind::Comment) &&
          row_starts_with_return(&fixture, 3, TokenKind::Comment));
    fixture_destroy(&fixture);

    // Hunks that stand behind the last line of the document stand at no document line: the all-zero
    // state. The lines of a diff (diff/diff.h) give no such hunk; the layout takes one all the same.
    fixture_create(&fixture, 1.0f, string_literal("/* open\nkept"), Language::Cpp);
    fixture_set_base(&fixture, string_literal("/* open\nkept\nreturn 1;\nreturn 2; /*\nreturn 3;"));
    CHECK(fixture.diff.hunks.count == 1);
    fixture.diff.hunks.items[0] = {2, 3, 2, 0};
    fixture_frame(&fixture);
    CHECK(row_starts_with_return(&fixture, 2, TokenKind::Keyword) &&
          row_starts_with_return(&fixture, 3, TokenKind::Keyword));
    CHECK(row_starts_with_return(&fixture, 4, TokenKind::Comment));
    fixture_destroy(&fixture);

    // Deep inside a hunk the ghost lines above the viewport are lexed for their state, as many as
    // the line limit allows: with one line more above, the lexing starts behind the opening of the
    // comment, in the all-zero state.
    Arena arena = arena_create(4 << 20);
    fixture_create(&fixture, 1.0f, string_literal("int a;\nint b;\n"), Language::Cpp);
    fixture_set_base(&fixture, ghost_comment_base(&arena, 2, 9));
    CHECK(fixture.diff.hunks.count == 1 && fixture.diff.hunks.items[0].base_line_count == 601);
    frame_at_ghost_line(&fixture, EDITOR_AREA_GHOST_LEXED_LINE_LIMIT);
    for (uint32_t row = 0; row < 20; row += 1) CHECK(row_starts_with_return(&fixture, row, TokenKind::Comment));
    frame_at_ghost_line(&fixture, EDITOR_AREA_GHOST_LEXED_LINE_LIMIT + 1);
    for (uint32_t row = 0; row < 20; row += 1) CHECK(row_starts_with_return(&fixture, row, TokenKind::Keyword));
    // The end of the hunk, from the state the lines in the viewport carry.
    frame_at_ghost_line(&fixture, 570);
    CHECK(row_starts_with_return(&fixture, 29, TokenKind::Keyword));
    CHECK(fixture_has_text(&fixture, 30, 0, "*/", token_style(&fixture, TokenKind::Text),
                           token_color(&fixture, TokenKind::Text)));
    CHECK(fixture_has_text(&fixture, 30, 3, "return", token_style(&fixture, TokenKind::Keyword),
                           token_color(&fixture, TokenKind::Keyword)));
    frame_at_ghost_line(&fixture, 400);
    CHECK(row_starts_with_return(&fixture, 0, TokenKind::Keyword));
    fixture_destroy(&fixture);

    // The size limit: 163 lines of 200 bytes and the first line fill it exactly.
    uint32_t first_line_size = (uint32_t)EDITOR_AREA_GHOST_LEXED_SIZE_LIMIT - 163 * 200;
    fixture_create(&fixture, 1.0f, string_literal("int a;\nint b;\n"), Language::Cpp);
    fixture_set_base(&fixture, ghost_comment_base(&arena, first_line_size, 200));
    frame_at_ghost_line(&fixture, 164);
    CHECK(row_starts_with_return(&fixture, 0, TokenKind::Comment) &&
          row_starts_with_return(&fixture, 19, TokenKind::Comment));
    frame_at_ghost_line(&fixture, 165);
    CHECK(row_starts_with_return(&fixture, 0, TokenKind::Keyword) &&
          row_starts_with_return(&fixture, 19, TokenKind::Keyword));
    fixture_destroy(&fixture);
    fixture_create(&fixture, 1.0f, string_literal("int a;\nint b;\n"), Language::Cpp);
    fixture_set_base(&fixture, ghost_comment_base(&arena, first_line_size + 1, 200));
    frame_at_ghost_line(&fixture, 164);
    CHECK(row_starts_with_return(&fixture, 0, TokenKind::Keyword));
    frame_at_ghost_line(&fixture, 163);
    CHECK(row_starts_with_return(&fixture, 0, TokenKind::Comment));
    fixture_destroy(&fixture);
    arena_destroy(&arena);
}

int32_t main() {
    Arena arena = arena_create(1 << 16);
    String user_directory = test_user_directory_create(&arena);

    test_token_colors_per_language();
    test_token_colors_against_lexer();
    test_token_colors_of_cut_lines();
    test_escapes_and_tab_characters();
    test_search_matches();
    test_search_matches_of_long_rows();
    test_composition();
    test_ghost_line_tokens();

    test_directory_remove(user_directory);
    arena_destroy(&arena);
    return test_finish("app_editor_area_text");
}
