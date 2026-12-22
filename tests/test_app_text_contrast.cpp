#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "app/app.h"
#include "test_app_project_git_fixture.h"

// What the user reads in the editor area, judged from the frames themselves: every glyph that the
// area draws, in a page of each language with hunks, ghost rows, emphasis, selections of both
// kinds, matches and the current match, has the WCAG contrast THEME_TEXT_CONTRAST_MINIMUM on the
// rectangle that lies under it, in both built-in themes. The background is whatever the draw list
// holds there, not a list of theme colors, so a background that nobody thought of counts too.

// The WCAG 2 definition, written once more: relative luminance of sRGB with the threshold the
// recommendation prints, 0.03928.
static double wcag_channel(uint8_t value) {
    double encoded = (double)value / 255.0;
    return encoded <= 0.03928 ? encoded / 12.92 : pow((encoded + 0.055) / 1.055, 2.4);
}

static double wcag_contrast(Color a, Color b) {
    double luminance_a = 0.2126 * wcag_channel(a.red) + 0.7152 * wcag_channel(a.green) + 0.0722 * wcag_channel(a.blue);
    double luminance_b = 0.2126 * wcag_channel(b.red) + 0.7152 * wcag_channel(b.green) + 0.0722 * wcag_channel(b.blue);
    double lighter = luminance_a > luminance_b ? luminance_a : luminance_b;
    double darker = luminance_a > luminance_b ? luminance_b : luminance_a;
    return (lighter + 0.05) / (darker + 0.05);
}

static Color gray(uint8_t value) {
    return {value, value, value, 255};
}

// color_contrast is that formula: pairs whose ratios are published with the recommendation's
// techniques and tools, and every pair of grays.
static void test_formula() {
    Color white = gray(255);
    CHECK(fabs(color_contrast(gray(0), white) - 21.0) < 1e-9);
    CHECK(fabs(color_contrast(gray(0x76), white) - 4.542) < 0.001);   // the lightest gray that passes on white
    CHECK(fabs(color_contrast(gray(0x77), white) - 4.478) < 0.001);   // the first that fails
    CHECK(fabs(color_contrast({0, 0, 255, 255}, white) - 8.592) < 0.001);
    CHECK(fabs(color_contrast({255, 0, 0, 255}, white) - 3.998) < 0.001);
    CHECK(fabs(color_contrast({0, 128, 0, 255}, white) - 5.137) < 0.001);
    CHECK(color_contrast(white, gray(0)) == color_contrast(gray(0), white));
    CHECK(color_contrast({10, 20, 30, 0}, white) == color_contrast({10, 20, 30, 255}, white));
    for (uint32_t a = 0; a < 256; a += 1) {
        for (uint32_t b = 0; b < 256; b += 5) {
            double expected = wcag_contrast(gray((uint8_t)a), gray((uint8_t)b));
            CHECK(fabs(color_contrast(gray((uint8_t)a), gray((uint8_t)b)) - expected) < 1e-9);
        }
    }
    uint64_t seed = 7;
    for (uint32_t round = 0; round < 20000; round += 1) {
        uint64_t bits = random_next(&seed);
        Color a = {(uint8_t)bits, (uint8_t)(bits >> 8), (uint8_t)(bits >> 16), 255};
        Color b = {(uint8_t)(bits >> 24), (uint8_t)(bits >> 32), (uint8_t)(bits >> 40), 255};
        CHECK(fabs(color_contrast(a, b) - wcag_contrast(a, b)) < 1e-9);
    }
}

// What theme.h says of dim text, pair by pair: where it has the contrast of text and where it
// does not.
static void test_dim_text() {
    const ThemeColor readable[] = {ThemeColor::PanelBackground,   ThemeColor::EditorBackground,
                                   ThemeColor::InputBackground,   ThemeColor::ListRowBackgroundHovered,
                                   ThemeColor::ControlBackground, ThemeColor::CurrentLineBackground};
    const ThemeColor weak[] = {ThemeColor::ControlBackgroundHovered,       ThemeColor::ControlBackgroundPressed,
                               ThemeColor::ControlBackgroundActive,        ThemeColor::ControlBackgroundActiveHovered,
                               ThemeColor::ControlBackgroundActivePressed, ThemeColor::ListRowBackgroundSelected};
    for (uint32_t built_in = 0; built_in < THEME_BUILT_IN_COUNT; built_in += 1) {
        Theme theme = {};
        CHECK(theme_set_built_in(&theme, theme_built_in_name(built_in)));
        Color dim = theme.colors[(uint32_t)ThemeColor::TextDim];
        for (uint32_t index = 0; index < sizeof(readable) / sizeof(readable[0]); index += 1) {
            CHECK(wcag_contrast(dim, theme.colors[(uint32_t)readable[index]]) >= 4.5);
        }
        for (uint32_t index = 0; index < sizeof(weak) / sizeof(weak[0]); index += 1) {
            double contrast = wcag_contrast(dim, theme.colors[(uint32_t)weak[index]]);
            CHECK(contrast >= 2.6 && contrast < 4.5);
        }
        Color disabled = theme.colors[(uint32_t)ThemeColor::TextDisabled];
        CHECK(wcag_contrast(disabled, theme.colors[(uint32_t)ThemeColor::PanelBackground]) < 4.5);
        CHECK(wcag_contrast(disabled, theme.colors[(uint32_t)ThemeColor::ControlBackground]) < 4.5);
    }
}

static void draw() {
    app.is_draw_needed = true;
    app_run_until_idle(&app);
}

static bool colors_equal(Color a, Color b) {
    return a.red == b.red && a.green == b.green && a.blue == b.blue;
}

constexpr uint32_t COLOR_NAME_COUNT = (uint32_t)ThemeColor::Count + (uint32_t)TokenKind::Count;

// Index of the theme color or token color `color` is, tokens behind the theme colors; the first
// of several that are equal. COLOR_NAME_COUNT for a color the theme does not have.
static uint32_t color_name_index(Color color, bool is_text) {
    if (is_text) {
        for (uint32_t kind = 0; kind < (uint32_t)TokenKind::Count; kind += 1) {
            if (colors_equal(color, app.theme.token_colors[kind])) return (uint32_t)ThemeColor::Count + kind;
        }
    }
    for (uint32_t index = 0; index < (uint32_t)ThemeColor::Count; index += 1) {
        if (colors_equal(color, app.theme.colors[index])) return index;
    }
    return COLOR_NAME_COUNT;
}

static void print_color_name(uint32_t index) {
    static const char *const token_names[(uint32_t)TokenKind::Count] = {
        "token text", "token comment",  "token string",   "token string escape", "token number",   "token keyword",
        "token type", "token constant", "token function", "token preprocessor",  "token variable", "token operator"};
    if (index >= COLOR_NAME_COUNT) {
        printf("a color of no name");
    } else if (index >= (uint32_t)ThemeColor::Count) {
        printf("%s", token_names[index - (uint32_t)ThemeColor::Count]);
    } else {
        String key = theme_color_key((ThemeColor)index);
        printf("%.*s", (int)key.size, (const char *)key.data);
    }
}

// Pairs of a text color and the background under it that frames showed.
static bool seen_pairs[COLOR_NAME_COUNT + 1][COLOR_NAME_COUNT + 1];
static uint64_t glyph_count;
static uint64_t low_pair_count;

constexpr uint32_t FRAME_RECTANGLE_LIMIT = 1 << 16;
static uint32_t rectangle_indices[FRAME_RECTANGLE_LIMIT];
static Rectangle rectangle_clips[FRAME_RECTANGLE_LIMIT];

// Every glyph of the last frame whose middle lies in the editor area against the rectangle drawn
// last before it at that place.
static void check_frame(const char *what) {
    const DrawList *list = &app.draw_list;
    Rectangle area = app.layout.editor_area;
    CHECK(!list->is_truncated);
    uint32_t rectangle_count = 0;
    for (uint64_t batch_index = 0; batch_index < list->batches.count; batch_index += 1) {
        const DrawBatch *batch = &list->batches.items[batch_index];
        for (uint32_t index = batch->first_instance; index < batch->first_instance + batch->instance_count; index += 1) {
            const DrawInstance *instance = &list->instances.items[index];
            if (instance->kind == DrawKind::Rectangle) {
                if (rectangle_count == FRAME_RECTANGLE_LIMIT) continue;
                rectangle_indices[rectangle_count] = index;
                rectangle_clips[rectangle_count] = batch->clip;
                rectangle_count += 1;
                continue;
            }
            if (instance->kind != DrawKind::Glyph) continue;
            float x = instance->x + instance->width / 2.0f;
            float y = instance->y + instance->height / 2.0f;
            if (!rectangle_contains(area, x, y) || !rectangle_contains(batch->clip, x, y)) continue;
            Color background = {};
            bool has_background = false;
            for (uint32_t earlier = rectangle_count; earlier > 0 && !has_background; earlier -= 1) {
                const DrawInstance *rectangle = &list->instances.items[rectangle_indices[earlier - 1]];
                Rectangle bounds = {rectangle->x, rectangle->y, rectangle->width, rectangle->height};
                if (!rectangle_contains(bounds, x, y) || !rectangle_contains(rectangle_clips[earlier - 1], x, y)) continue;
                background = rectangle->color;
                has_background = true;
            }
            CHECK(has_background);
            if (!has_background) continue;
            // Every color of text and of what lies under text in the editor area is opaque.
            CHECK(instance->color.alpha == 255 && background.alpha == 255);
            glyph_count += 1;
            uint32_t text_index = color_name_index(instance->color, true);
            uint32_t background_index = color_name_index(background, false);
            double contrast = wcag_contrast(instance->color, background);
            bool is_new_pair = !seen_pairs[text_index][background_index];
            seen_pairs[text_index][background_index] = true;
            if (contrast >= THEME_TEXT_CONTRAST_MINIMUM || !is_new_pair) continue;
            low_pair_count += 1;
            CHECK(contrast >= THEME_TEXT_CONTRAST_MINIMUM);
            printf("%.*s, %s: ", (int)app.theme.name.size, (const char *)app.theme.name.data, what);
            print_color_name(text_index);
            printf(" #%02X%02X%02X on ", instance->color.red, instance->color.green, instance->color.blue);
            print_color_name(background_index);
            printf(" #%02X%02X%02X has %.2f\n", background.red, background.green, background.blue, contrast);
        }
    }
}

struct Sample {
    const char *name;
    const char *base;
    const char *changed;
};

// A page of each language with every kind of token; the changed version has lines that are
// modified (so that both versions carry emphasis under tokens of several kinds), added and removed.
static const Sample samples[] = {
    {"sample.cpp",
     "#include <cstdint>\n#define LIMIT 64\n// A comment about the value.\nstruct Value {\n    uint32_t count;\n"
     "    const char *name;\n};\nstatic uint32_t value_count(const Value *value) {\n    if (value == nullptr) return 0;\n"
     "    for (uint32_t index = 0; index < LIMIT; index += 1) value_print(\"value %u\\n\", index);\n"
     "    return value->count + 42 + 0x1F;\n}\n/* block comment */\nint main() { return (int)value_count(nullptr); }\n",
     "#include <cstddef>\n#define LIMIT 128\n// A remark about the value.\nstruct Value {\n    uint64_t count;\n"
     "    bool is_named;\n    const char *name;\n};\ninline uint64_t value_total(const Value *value) {\n"
     "    if (value == nullptr) return 1;\n"
     "    for (uint32_t index = 0; index < LIMIT; index += 1) value_print(\"total %u\\t\", index);\n"
     "    return other->count + 43 + 0x2F;\n}\nint main() { return (int)value_total(nullptr); }\n\xFF\x01 odd bytes\n"},
    {"sample.py",
     "import os\n# A comment about value.\nclass Value:\n    def __init__(self, value: int = 42) -> None:\n"
     "        self.value = value  # value again\n    @property\n    def name(self) -> str:\n"
     "        return f\"value {self.value}\\n\"\ndef value_count(values):\n"
     "    return sum(1 for value in values if value is not None and value > 0x1F)\nVALUE = None if os.environ else True\n",
     "import sys\n# A remark about value.\nclass Value:\n    def __init__(self, value: str = 43) -> None:\n"
     "        self.total = value  # total again\n    @staticmethod\n    def name(self) -> str:\n"
     "        return f\"total {self.value}\\t\"\n    pass\ndef value_total(values):\n"
     "    return max(2 for value in values if value is not True and value > 0x2F)\n"},
    {"sample.sh",
     "#!/bin/bash\n# A comment about value.\nvalue=\"value $HOME\\n\"\nfor value in 1 2 3; do\n"
     "    if [ \"$value\" -gt 1 ]; then echo \"value ${value}\"; fi\ndone\n"
     "function value_count() { local value=42; return $value; }\nexport VALUE=$(value_count)\n",
     "#!/bin/bash\n# A remark about value.\ntotal=\"total $USER\\t\"\nfor value in 1 2 4; do\n"
     "    while [ \"$total\" -lt 2 ]; do echo \"total ${total}\"; done\ndone\nexport TOTAL=$(value_total)\necho done\n"},
    {"sample.go",
     "package main\nimport \"fmt\"\n// A comment about value.\ntype Value struct {\n\tcount uint32\n\tname  string\n}\n"
     "func valueCount(value *Value) uint32 {\n\tif value == nil { return 0 }\n"
     "\tfor index := 0; index < 64; index++ { fmt.Printf(\"value %d\\n\", index) }\n"
     "\treturn value.count + 42 + 0x1F\n}\nconst VALUE = true\n",
     "package main\nimport \"os\"\n// A remark about value.\ntype Value struct {\n\tcount uint64\n\tname  string\n\tused  "
     "bool\n}\n"
     "func valueTotal(value *Value) uint64 {\n\tif value != nil { return 1 }\n"
     "\tfor index := 1; index < 65; index++ { fmt.Println(\"total %d\\t\", index) }\n"
     "\treturn other.count + 43 + 0x2F\n}\n"},
    {"sample.js",
     "import { value } from \"./value.js\";\n// A comment about value.\nconst VALUE = null;\n"
     "class Value extends Object {\n  constructor(value = 42) { super(); this.value = value; }\n"
     "  get name() { return `value ${this.value}\\n`; }\n}\nfunction valueCount(values) {\n"
     "  return values.filter((value) => value !== undefined && value > 0x1F).length;\n}\nexport default valueCount;\n",
     "import { total } from \"./total.js\";\n// A remark about value.\nlet VALUE = true;\n"
     "class Value extends Object {\n  constructor(value = 43) { super(); this.total = value; }\n"
     "  set name(text) { return `total ${this.total}\\t`; }\n  static count = 0;\n}\nfunction valueTotal(values) {\n"
     "  return values.map((value) => value === null || value < 0x2F).length;\n}\n"},
    {"sample.ts",
     "import { value } from \"./value\";\n// A comment about value.\ninterface Value { count: number; name: string; }\n"
     "type ValueKey = keyof Value;\nenum ValueKind { First = 1, Second }\n"
     "function valueCount<T extends Value>(values: T[]): number {\n"
     "  return values.filter((value) => value !== undefined && value.count > 0x1F).length;\n}\n"
     "export const VALUE: boolean = true;\ndeclare const valueName: string | null;\n",
     "import { total } from \"./total\";\n// A remark about value.\ninterface Value { count: bigint; name: symbol; }\n"
     "type ValueKey = typeof Value;\nenum ValueKind { First = 2, Third }\nabstract class Total {}\n"
     "function valueTotal<T extends Value>(values: T[]): string {\n"
     "  return values.filter((value) => value === null || value.total < 0x2F).length;\n}\n"
     "declare const valueName: number | undefined;\n"},
};
constexpr uint32_t SAMPLE_COUNT = sizeof(samples) / sizeof(samples[0]);

static bool background_was_under_text(ThemeColor background) {
    for (uint32_t text_index = 0; text_index <= COLOR_NAME_COUNT; text_index += 1) {
        if (seen_pairs[text_index][(uint32_t)background]) return true;
    }
    return false;
}

static uint32_t token_colors_seen_on(ThemeColor background) {
    uint32_t count = 0;
    for (uint32_t kind = 0; kind < (uint32_t)TokenKind::Count; kind += 1) {
        if (seen_pairs[(uint32_t)ThemeColor::Count + kind][(uint32_t)background]) count += 1;
    }
    return count;
}

// Token kinds that share a color count once, under the first of them.
static uint32_t token_color_count() {
    uint32_t count = 0;
    for (uint32_t kind = 0; kind < (uint32_t)TokenKind::Count; kind += 1) {
        if (color_name_index(app.theme.token_colors[kind], true) == (uint32_t)ThemeColor::Count + kind) count += 1;
    }
    return count;
}

static void test_pages(const char *theme_name, String repository) {
    String settings_path = test_user_path(&files, "settings/settings");
    StringBuilder settings = string_builder_create(256, &files.arena);
    string_builder_append(&settings, string_literal("theme = "));
    string_builder_append(&settings, string_from_c_string(theme_name));
    string_builder_append(&settings, string_literal("\n"));
    CHECK(file_write_all(settings_path, string_builder_string(&settings)) == FileResult::Ok);
    memset(seen_pairs, 0, sizeof(seen_pairs));
    uint64_t glyph_count_before = glyph_count;
    uint64_t low_pair_count_before = low_pair_count;

    String paths[1 + SAMPLE_COUNT] = {repository};
    for (uint32_t index = 0; index < SAMPLE_COUNT; index += 1) paths[1 + index] = path_in(repository, samples[index].name);
    app_begin(1500, 1300, 1.0f, paths, 1 + SAMPLE_COUNT);
    CHECK(string_equals(app.theme.name, string_from_c_string(theme_name)));
    static const char *const patterns[] = {"e", "a", "t", "u",  "o", "n", "1", "0", "4", "\"", "(", ")", "#", "$", "/",
                                           "=", "*", "@", "\\", ":", "<", "v", "x", "F", "{",  ";", "-", "l", "r"};
    for (uint32_t sample = 0; sample < SAMPLE_COUNT; sample += 1) {
        CHECK(run("key Control+Tab\nwait\n"));
        // The tab of the last path was shown first.
        const char *name = samples[sample].name;
        CHECK(active_file_is(name));
        // A caret alone, on the first line and on the last: the current line.
        CHECK(run("key Command+Up\nwait\n"));
        draw();
        check_frame(name);
        CHECK(run("key Command+Down\nkey Up\nwait\n"));
        draw();
        check_frame(name);
        // Everything selected, with the focus in the editor area and then in the side panel.
        CHECK(run("key Command+A\nwait\n"));
        draw();
        check_frame(name);
        CHECK(run("key Shift+Command+E\nwait\n"));
        CHECK(app.focus == Focus::SidePanel);
        draw();
        check_frame(name);
        CHECK(run("key Escape\nkey Command+Up\nwait\n"));
        CHECK(app.focus == Focus::EditorArea);
        // Matches of patterns that between them lie under every kind of token, and the current one.
        for (uint32_t pattern = 0; pattern < sizeof(patterns) / sizeof(patterns[0]); pattern += 1) {
            char script[128];
            snprintf(script, sizeof(script), "key Command+F\nkey Command+A\ntext %s\nwait\nkey Return\nwait\n",
                     patterns[pattern]);
            CHECK(run(script));
            draw();
            check_frame(name);
            CHECK(run("key Return\nkey Return\nwait\n"));
            draw();
            check_frame(name);
            CHECK(run("key Escape\nwait\n"));
        }
    }
    printf("%s: %llu glyphs in the editor area, %llu pairs below %.1f\n", theme_name,
           (unsigned long long)(glyph_count - glyph_count_before),
           (unsigned long long)(low_pair_count - low_pair_count_before), THEME_TEXT_CONTRAST_MINIMUM);
    CHECK(glyph_count - glyph_count_before > 100000);

    // The pages put text on every background the editor area has, and each kind of token on the
    // ones that can lie under any text.
    const ThemeColor backgrounds[] = {
        ThemeColor::EditorBackground,      ThemeColor::CurrentLineBackground,
        ThemeColor::SelectionBackground,   ThemeColor::SelectionBackgroundUnfocused,
        ThemeColor::SearchMatchBackground, ThemeColor::SearchMatchCurrentBackground,
        ThemeColor::DiffAddedBackground,   ThemeColor::DiffAddedEmphasis,
        ThemeColor::DiffRemovedBackground, ThemeColor::DiffRemovedEmphasis,
        ThemeColor::EscapeBackground,
    };
    for (uint32_t index = 0; index < sizeof(backgrounds) / sizeof(backgrounds[0]); index += 1) {
        bool was_under_text = background_was_under_text(backgrounds[index]);
        CHECK(was_under_text);
        String key = theme_color_key(backgrounds[index]);
        printf("  %-34.*s under %2u of %u token colors\n", (int)key.size, (const char *)key.data,
               token_colors_seen_on(backgrounds[index]), token_color_count());
    }
    const uint32_t all_kinds = token_color_count();
    CHECK(all_kinds >= 9);
    CHECK(token_colors_seen_on(ThemeColor::EditorBackground) == all_kinds);
    CHECK(token_colors_seen_on(ThemeColor::SelectionBackground) == all_kinds);
    CHECK(token_colors_seen_on(ThemeColor::SelectionBackgroundUnfocused) == all_kinds);
    CHECK(token_colors_seen_on(ThemeColor::SearchMatchBackground) == all_kinds);
    CHECK(token_colors_seen_on(ThemeColor::SearchMatchCurrentBackground) == all_kinds);
    CHECK(token_colors_seen_on(ThemeColor::DiffAddedBackground) == all_kinds);
    CHECK(token_colors_seen_on(ThemeColor::DiffRemovedBackground) == all_kinds);
    CHECK(token_colors_seen_on(ThemeColor::DiffAddedEmphasis) >= all_kinds - 2);
    CHECK(token_colors_seen_on(ThemeColor::DiffRemovedEmphasis) >= all_kinds - 2);
    CHECK(token_colors_seen_on(ThemeColor::CurrentLineBackground) >= 3);
    CHECK(seen_pairs[(uint32_t)ThemeColor::EscapeText][(uint32_t)ThemeColor::EscapeBackground]);
    CHECK(seen_pairs[(uint32_t)ThemeColor::LineNumber][(uint32_t)ThemeColor::EditorBackground]);
    CHECK(seen_pairs[(uint32_t)ThemeColor::LineNumberCurrent][(uint32_t)ThemeColor::EditorBackground]);
    save_frame(theme_name[0] == 'd' ? "text_contrast_dark" : "text_contrast_light");
    app_end();
}

int main() {
    project_git_tests_begin();
    test_formula();
    test_dim_text();
    // Each file is its page and, below it, the base version once more: lines of every kind that
    // lie in no hunk.
    String repository = repository_create("pages", "");
    static char content[16384];
    for (uint32_t index = 0; index < SAMPLE_COUNT; index += 1) {
        snprintf(content, sizeof(content), "%s%s", samples[index].base, samples[index].base);
        write_file(repository, samples[index].name, content);
    }
    commit_all(repository, "base");
    for (uint32_t index = 0; index < SAMPLE_COUNT; index += 1) {
        snprintf(content, sizeof(content), "%s%s", samples[index].changed, samples[index].base);
        CHECK(test_file_write(path_in(repository, samples[index].name), string_from_c_string(content)));
    }
    test_pages("dark", repository);
    test_pages("light", repository);
    CHECK(low_pair_count == 0);
    CHECK(unlink(test_c_string(test_user_path(&files, "settings/settings"))) == 0);
    project_git_tests_end();
    return test_finish("app_text_contrast");
}
