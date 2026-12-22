#include "app/key_value.h"
#include "app/settings.h"
#include "app/theme.h"
#include "base/string.h"
#include "render/glyph_atlas.h"
#include "test.h"

static void test_key_value_reader() {
    String text = string_literal("# comment\n"
                                 "\n"
                                 "  name = value with = and # inside  \r\n"
                                 "empty =\n"
                                 "\t# indented comment\n"
                                 "no separator\n"
                                 "= no key\n"
                                 "last=1");
    KeyValueReader reader = {text, 0, 0};
    KeyValueEntry entry = {};

    CHECK(key_value_reader_next(&reader, &entry) == KeyValueLineKind::Entry);
    CHECK(string_equals(entry.key, string_literal("name")));
    CHECK(string_equals(entry.value, string_literal("value with = and # inside")));
    CHECK(entry.line_number == 3);

    CHECK(key_value_reader_next(&reader, &entry) == KeyValueLineKind::Entry);
    CHECK(string_equals(entry.key, string_literal("empty")));
    CHECK(entry.value.size == 0);
    CHECK(entry.line_number == 4);

    CHECK(key_value_reader_next(&reader, &entry) == KeyValueLineKind::Invalid);
    CHECK(string_equals(entry.key, string_literal("no separator")));
    CHECK(entry.line_number == 6);

    CHECK(key_value_reader_next(&reader, &entry) == KeyValueLineKind::Invalid);
    CHECK(string_equals(entry.key, string_literal("= no key")));
    CHECK(entry.line_number == 7);

    CHECK(key_value_reader_next(&reader, &entry) == KeyValueLineKind::Entry);
    CHECK(string_equals(entry.key, string_literal("last")));
    CHECK(string_equals(entry.value, string_literal("1")));
    CHECK(entry.line_number == 8);

    CHECK(key_value_reader_next(&reader, &entry) == KeyValueLineKind::End);
    CHECK(key_value_reader_next(&reader, &entry) == KeyValueLineKind::End);

    KeyValueReader empty_reader = {};
    CHECK(key_value_reader_next(&empty_reader, &entry) == KeyValueLineKind::End);
}

static void test_problem_list() {
    Arena arena = arena_create(1 << 20);
    KeyValueProblems problems = {};
    for (uint32_t index = 0; index < KEY_VALUE_PROBLEM_LIMIT + 5; index += 1) {
        key_value_problems_add(&problems, index + 1, string_literal("unknown key"), string_literal("abc"), &arena);
    }
    CHECK(problems.count == KEY_VALUE_PROBLEM_LIMIT);
    CHECK(problems.dropped_count == 5);
    CHECK(string_equals(problems.items[0].text, string_literal("unknown key 'abc'")));
    CHECK(problems.items[3].line_number == 4);

    // A long detail is cut on a code point boundary.
    KeyValueProblems cut = {};
    uint8_t long_detail[200];
    long_detail[0] = 'x';
    for (uint32_t index = 1; index + 1 < 200; index += 2) {
        long_detail[index] = 0xC3;
        long_detail[index + 1] = 0xA9;
    }
    long_detail[199] = 'y';
    key_value_problems_add(&cut, 1, string_literal("m"), {long_detail, 200}, &arena);
    // "m '" + 63 bytes ('x' and 31 two-byte characters) + "'"
    CHECK(cut.items[0].text.size == 3 + 63 + 1);

    // A message that ends in "found" names what was found also when that is nothing.
    KeyValueProblems empty = {};
    Settings settings = {};
    settings_set_defaults(&settings);
    settings_parse(&settings, string_literal("wrap_lines =\ntab_width =\nrow_height =\n"), &arena, &empty);
    CHECK(empty.count == 3 && string_equals(empty.items[0].text, string_literal("expected true or false, found ''")));
    CHECK(string_equals(empty.items[1].text, string_literal("expected a whole number, found ''")));
    CHECK(string_equals(empty.items[2].text, string_literal("expected a number, found ''")));

    key_value_problems_add(nullptr, 1, string_literal("ignored"), {}, nullptr);
    arena_destroy(&arena);
}

static bool settings_equal(const Settings *a, const Settings *b) {
    return string_equals(a->theme_name, b->theme_name) && string_equals(a->font_family, b->font_family) &&
           a->font_size == b->font_size && a->row_height_factor == b->row_height_factor && a->tab_width == b->tab_width &&
           a->indent_width == b->indent_width && a->should_indent_with_spaces == b->should_indent_with_spaces &&
           a->should_detect_indentation == b->should_detect_indentation && a->should_wrap_lines == b->should_wrap_lines &&
           a->should_show_line_numbers == b->should_show_line_numbers &&
           a->should_show_ghost_rows == b->should_show_ghost_rows && a->should_blink_caret == b->should_blink_caret &&
           a->should_restore_session == b->should_restore_session;
}

static void test_settings() {
    Arena arena = arena_create(1 << 20);

    Settings defaults = {};
    settings_set_defaults(&defaults);
    Settings parsed = {};
    KeyValueProblems problems = {};
    settings_parse(&parsed, settings_default_text(), &arena, &problems);
    CHECK(problems.count == 0);
    CHECK(settings_equal(&defaults, &parsed));
    CHECK(defaults.font_size == 0);

    Settings settings = {};
    settings_set_defaults(&settings);
    problems = {};
    settings_parse(&settings,
                   string_literal("theme = light\n"
                                  "font_family = SF Mono\n"
                                  "font_size = 15.5\n"
                                  "tab_width = 8\n"
                                  "wrap_lines = true\n"
                                  "show_line_numbers = false\n"),
                   &arena, &problems);
    CHECK(problems.count == 0);
    CHECK(string_equals(settings.theme_name, string_literal("light")));
    CHECK(string_equals(settings.font_family, string_literal("SF Mono")));
    CHECK(settings.font_size == 15.5f);
    CHECK(settings.tab_width == 8);
    CHECK(settings.should_wrap_lines);
    CHECK(!settings.should_show_line_numbers);
    CHECK(settings.indent_width == 4);
    CHECK(settings.should_blink_caret);

    // Every kind of mistake is reported with its line and leaves the other lines in force.
    settings_set_defaults(&settings);
    problems = {};
    settings_parse(&settings,
                   string_literal("font_size = huge\n"
                                  "font_size = 1000\n"
                                  "tab_width = 0\n"
                                  "tab_width = -3\n"
                                  "wrap_lines = yes\n"
                                  "fnot_size = 12\n"
                                  "just some words\n"
                                  "indent_width = 2\n"),
                   &arena, &problems);
    CHECK(problems.count == 7);
    CHECK(problems.items[0].line_number == 1);
    CHECK(problems.items[5].line_number == 6);
    CHECK(string_equals(problems.items[5].text, string_literal("unknown key 'fnot_size'")));
    CHECK(settings.font_size == FONT_SIZE_MAXIMUM);
    problems = {};
    settings_parse(&settings, string_literal("font_size = 0\nrow_height = 9\n"), &arena, &problems);
    CHECK(settings.font_size == 0 && settings.row_height_factor == ROW_HEIGHT_FACTOR_MAXIMUM && problems.count == 1);
    CHECK(settings.tab_width == 1);
    CHECK(!settings.should_wrap_lines);
    CHECK(settings.indent_width == 2);
    arena_destroy(&arena);
}

static bool colors_equal(Color a, Color b) {
    return a.red == b.red && a.green == b.green && a.blue == b.blue && a.alpha == b.alpha;
}

static void test_color_parse() {
    Color color = {};
    CHECK(color_parse(string_literal("#1E1F22"), &color));
    CHECK(colors_equal(color, Color{0x1E, 0x1F, 0x22, 0xFF}));
    CHECK(color_parse(string_literal("#a0b0c0d0"), &color));
    CHECK(colors_equal(color, Color{0xA0, 0xB0, 0xC0, 0xD0}));
    CHECK(!color_parse(string_literal("1E1F22"), &color));
    CHECK(!color_parse(string_literal("#1E1F2"), &color));
    CHECK(!color_parse(string_literal("#1E1F2G"), &color));
    CHECK(!color_parse(string_literal("#1E1F22FF0"), &color));
    CHECK(!color_parse(string_literal(""), &color));
}

static void test_built_in_themes() {
    for (uint32_t built_in_index = 0; built_in_index < THEME_BUILT_IN_COUNT; built_in_index += 1) {
        String text = theme_built_in_text(built_in_index);
        // A built-in theme is complete: it names every key at the start of a line.
        Arena arena = arena_create(1 << 20);
        for (uint32_t color_index = 0; color_index < (uint32_t)ThemeColor::Count; color_index += 1) {
            StringBuilder line_start = string_builder_create(128, &arena);
            string_builder_append_byte(&line_start, '\n');
            string_builder_append(&line_start, theme_color_key((ThemeColor)color_index));
            string_builder_append(&line_start, string_literal(" = #"));
            CHECK(string_find(text, string_builder_string(&line_start), 0) != INVALID_OFFSET);
        }
        // Parsed as a theme file of its own, it reports nothing and equals the built-in theme.
        Theme built_in = {};
        CHECK(theme_set_built_in(&built_in, theme_built_in_name(built_in_index)));
        CHECK(built_in.is_dark == (built_in_index == 0));
        Theme parsed = {};
        KeyValueProblems problems = {};
        theme_parse(&parsed, string_literal("copy"), text, &arena, &problems);
        CHECK(problems.count == 0);
        CHECK(string_equals(parsed.name, string_literal("copy")));
        CHECK(parsed.is_dark == built_in.is_dark);
        CHECK(memcmp(parsed.colors, built_in.colors, sizeof(parsed.colors)) == 0);
        CHECK(memcmp(parsed.token_colors, built_in.token_colors, sizeof(parsed.token_colors)) == 0);
        CHECK(memcmp(parsed.token_styles, built_in.token_styles, sizeof(parsed.token_styles)) == 0);
        // No color is left at its zero value, and text can be told from its background. Only the
        // veil of a popup lets through what is under it.
        for (uint32_t color_index = 0; color_index < (uint32_t)ThemeColor::Count; color_index += 1) {
            if (color_index == (uint32_t)ThemeColor::PopupVeil) {
                CHECK(built_in.colors[color_index].alpha > 0 && built_in.colors[color_index].alpha < 0xFF);
                continue;
            }
            CHECK(built_in.colors[color_index].alpha == 0xFF);
        }
        for (uint32_t kind = 0; kind < (uint32_t)TokenKind::Count; kind += 1) {
            CHECK(built_in.token_colors[kind].alpha == 0xFF);
            CHECK(!colors_equal(built_in.token_colors[kind], built_in.colors[(uint32_t)ThemeColor::EditorBackground]));
        }
        CHECK(built_in.token_styles[(uint32_t)TokenKind::Keyword] == FontStyle::Bold);
        CHECK(built_in.token_styles[(uint32_t)TokenKind::Comment] == FontStyle::Italic);
        CHECK(built_in.token_styles[(uint32_t)TokenKind::Text] == FontStyle::Regular);
        arena_destroy(&arena);
    }
    Theme theme = {};
    CHECK(!theme_set_built_in(&theme, string_literal("missing")));
}

static void test_theme_file() {
    Arena arena = arena_create(1 << 20);
    Theme light = {};
    theme_set_built_in(&light, string_literal("light"));

    Theme theme = {};
    KeyValueProblems problems = {};
    theme_parse(&theme, string_literal("mine"),
                string_literal("\xEF\xBB\xBFinherits = light\n"
                               "font_size = 15\n"
                               "caret = #FF0000\n"
                               "token_keyword = #112233 bold italic\n"
                               "token_comment = #445566\n"),
                &arena, &problems);
    CHECK(problems.count == 0);
    CHECK(!theme.is_dark);
    CHECK(theme.font_size == 15.0f && light.font_size == 13.0f);
    CHECK(colors_equal(theme.colors[(uint32_t)ThemeColor::Caret], Color{0xFF, 0, 0, 0xFF}));
    CHECK(colors_equal(theme.colors[(uint32_t)ThemeColor::Border], light.colors[(uint32_t)ThemeColor::Border]));
    CHECK(colors_equal(theme.token_colors[(uint32_t)TokenKind::Keyword], Color{0x11, 0x22, 0x33, 0xFF}));
    CHECK(theme.token_styles[(uint32_t)TokenKind::Keyword] == FontStyle::BoldItalic);
    CHECK(theme.token_styles[(uint32_t)TokenKind::Comment] == FontStyle::Regular);

    // Changing `text` also changes the color of unclassified tokens.
    problems = {};
    theme_parse(&theme, string_literal("mine"), string_literal("text = #010203\n"), &arena, &problems);
    CHECK(theme.is_dark);
    CHECK(colors_equal(theme.token_colors[(uint32_t)TokenKind::Text], Color{1, 2, 3, 0xFF}));

    problems = {};
    theme_parse(&theme, string_literal("broken"),
                string_literal("inherits = sepia\n"
                               "font_size = 400\n"
                               "caret = red\n"
                               "token_keyword = #112233 underline\n"
                               "token_text = #112233\n"
                               "is_dark = maybe\n"
                               "nonsense\n"),
                &arena, &problems);
    CHECK(problems.count == 7);
    CHECK(theme.font_size == FONT_SIZE_MAXIMUM);
    Theme dark = {};
    theme_set_built_in(&dark, string_literal("dark"));
    CHECK(memcmp(theme.colors, dark.colors, sizeof(theme.colors)) == 0);
    CHECK(colors_equal(theme.token_colors[(uint32_t)TokenKind::Keyword], dark.token_colors[(uint32_t)TokenKind::Keyword]));
    arena_destroy(&arena);
}

int main() {
    test_key_value_reader();
    test_problem_list();
    test_settings();
    test_color_parse();
    test_built_in_themes();
    test_theme_file();
    return test_finish("app_settings");
}
