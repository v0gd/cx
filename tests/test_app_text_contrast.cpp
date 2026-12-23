#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "app/app.h"
#include "test_app_project_git_fixture.h"

// What the user reads, judged from the frames themselves: every glyph that a frame draws has the
// WCAG contrast THEME_TEXT_CONTRAST_MINIMUM on what lies under it, in both built-in themes. The
// background is whatever the draw list holds there, not a list of theme colors, so a background
// that nobody thought of counts too. The editor area shows a page of each language with hunks,
// ghost rows, emphasis, selections of both kinds, matches and the current match; the rest of the
// window shows its strips, the side panel with both trees, the status line and every popup, each
// with the pointer over every control and the left button held on it. The one exception is the
// one theme.h states: disabled text.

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

// Pairs of a text color and the background under it that frames showed: in the editor area, and
// in the rest of the window.
static bool seen_pairs[COLOR_NAME_COUNT + 1][COLOR_NAME_COUNT + 1];
static bool seen_window_pairs[COLOR_NAME_COUNT + 1][COLOR_NAME_COUNT + 1];
static uint64_t glyph_count;
static uint64_t low_pair_count;

constexpr uint32_t FRAME_RECTANGLE_LIMIT = 1 << 16;
static uint32_t rectangle_indices[FRAME_RECTANGLE_LIMIT];
static Rectangle rectangle_clips[FRAME_RECTANGLE_LIMIT];

static Color color_over(Color top, Color bottom) {
    uint32_t alpha = top.alpha;
    return {(uint8_t)((top.red * alpha + bottom.red * (255 - alpha) + 127) / 255),
            (uint8_t)((top.green * alpha + bottom.green * (255 - alpha) + 127) / 255),
            (uint8_t)((top.blue * alpha + bottom.blue * (255 - alpha) + 127) / 255), 255};
}

static uint64_t window_glyph_count;
static uint64_t disabled_glyph_count;

// Every glyph of the last frame against what was drawn before it at its middle: the last opaque
// rectangle there with the translucent ones that follow it laid over it, on the encoded values as
// the renderer does (render/draw.h). What a popup's veil is drawn over afterwards is judged as it
// was drawn: the page behind a popup is dimmed on purpose and reacts to nothing.
static void check_frame(const char *what) {
    const DrawList *list = &app.draw_list;
    Rectangle area = app.layout.editor_area;
    Rectangle window = app.layout.window;
    Color disabled = app.theme.colors[(uint32_t)ThemeColor::TextDisabled];
    Color veil = app.theme.colors[(uint32_t)ThemeColor::PopupVeil];
    CHECK(!list->is_truncated);
    // What follows the veil of a popup belongs to the popup, wherever it stands.
    bool is_popup_begun = false;
    uint32_t rectangle_count = 0;
    for (uint64_t batch_index = 0; batch_index < list->batches.count; batch_index += 1) {
        const DrawBatch *batch = &list->batches.items[batch_index];
        for (uint32_t index = batch->first_instance; index < batch->first_instance + batch->instance_count; index += 1) {
            const DrawInstance *instance = &list->instances.items[index];
            if (instance->kind == DrawKind::Rectangle) {
                CHECK(rectangle_count < FRAME_RECTANGLE_LIMIT);
                if (rectangle_count == FRAME_RECTANGLE_LIMIT) continue;
                rectangle_indices[rectangle_count] = index;
                rectangle_clips[rectangle_count] = batch->clip;
                rectangle_count += 1;
                if (colors_equal(instance->color, veil) && instance->color.alpha == veil.alpha &&
                    instance->width >= window.width && instance->height >= window.height) {
                    is_popup_begun = true;
                }
                continue;
            }
            if (instance->kind != DrawKind::Glyph) continue;
            float x = instance->x + instance->width / 2.0f;
            float y = instance->y + instance->height / 2.0f;
            if (!rectangle_contains(batch->clip, x, y) || !rectangle_contains(window, x, y)) continue;
            bool is_in_editor_area = !is_popup_begun && rectangle_contains(area, x, y);
            // Where no rectangle is, the color the frame was cleared to shows (app_run_frame).
            Color background = app.theme.colors[(uint32_t)ThemeColor::EditorBackground];
            uint32_t first_later = 0;
            for (uint32_t earlier = rectangle_count; earlier > 0 && first_later == 0; earlier -= 1) {
                const DrawInstance *rectangle = &list->instances.items[rectangle_indices[earlier - 1]];
                Rectangle bounds = {rectangle->x, rectangle->y, rectangle->width, rectangle->height};
                if (rectangle->color.alpha != 255) continue;
                if (!rectangle_contains(bounds, x, y) || !rectangle_contains(rectangle_clips[earlier - 1], x, y)) continue;
                background = rectangle->color;
                first_later = earlier;
            }
            bool is_background_plain = true;
            for (uint32_t later = first_later; later < rectangle_count; later += 1) {
                const DrawInstance *rectangle = &list->instances.items[rectangle_indices[later]];
                Rectangle bounds = {rectangle->x, rectangle->y, rectangle->width, rectangle->height};
                if (rectangle->color.alpha == 0 || rectangle->color.alpha == 255) continue;
                if (!rectangle_contains(bounds, x, y) || !rectangle_contains(rectangle_clips[later], x, y)) continue;
                background = color_over(rectangle->color, background);
                is_background_plain = false;
            }
            // Every color of text and of what lies under text in the editor area is opaque.
            if (is_in_editor_area) CHECK(instance->color.alpha == 255 && is_background_plain);
            Color text = instance->color.alpha == 255 ? instance->color : color_over(instance->color, background);
            if (is_in_editor_area) {
                glyph_count += 1;
            } else {
                window_glyph_count += 1;
            }
            if (!is_in_editor_area && colors_equal(instance->color, disabled)) {
                disabled_glyph_count += 1;
                continue;
            }
            uint32_t text_index = color_name_index(instance->color, is_in_editor_area);
            uint32_t background_index = is_background_plain ? color_name_index(background, false) : COLOR_NAME_COUNT;
            double contrast = wcag_contrast(text, background);
            bool *is_pair_seen = is_in_editor_area ? &seen_pairs[text_index][background_index]
                                                   : &seen_window_pairs[text_index][background_index];
            bool is_new_pair = !*is_pair_seen;
            *is_pair_seen = true;
            if (contrast >= THEME_TEXT_CONTRAST_MINIMUM || !is_new_pair) continue;
            low_pair_count += 1;
            CHECK(contrast >= THEME_TEXT_CONTRAST_MINIMUM);
            printf("%.*s, %s, at %.0f %.0f: ", (int)app.theme.name.size, (const char *)app.theme.name.data, what, (double)x,
                   (double)y);
            print_color_name(text_index);
            printf(" #%02X%02X%02X on ", text.red, text.green, text.blue);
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

static void send_focus(bool is_focused) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::WindowFocus;
    event.is_focused = is_focused;
    CHECK(app_event_capacity(&app) > 0);
    app_run_frame(&app, &event, 1);
}

// The item of the last frame that a pointer at that place is over: the last one registered there.
static uint64_t topmost_item_at(float x, float y) {
    for (uint64_t index = app.ui.items.count; index > 0; index -= 1) {
        const UiItem *item = &app.ui.items.items[index - 1];
        if (rectangle_contains(item->rectangle, x, y)) return item->id;
    }
    return 0;
}

static uint64_t visited_control_count;

// Shows every control of the frame as it is under the pointer and as it is while the left button
// is held on it, and judges both frames. The button comes up as it does when the window loses its
// focus, over nothing, so that no control is activated. What a control does on the press itself (a
// tab is shown, a row takes the selection) changes the frame, and the walk goes on with the items
// of the new one. The item of an open popup lies over the whole window, and a press on it outside
// the popup would close the popup: it is not pressed.
static void visit_controls(const char *what) {
    Rectangle window = app.layout.window;
    for (uint64_t index = 0;; index += 1) {
        draw();
        if (index >= app.ui.items.count) break;
        UiItem item = app.ui.items.items[index];
        float x = floorf(item.rectangle.x + item.rectangle.width / 2.0f);
        float y = floorf(item.rectangle.y + item.rectangle.height / 2.0f);
        if (item.id == 0 || topmost_item_at(x, y) != item.id) continue;
        send(PlatformEventKind::PointerMove, x, y, PointerButton::Left);
        draw();
        check_frame(what);
        if (item.rectangle.width >= window.width && item.rectangle.height >= window.height) continue;
        send(PlatformEventKind::PointerPress, x, y, PointerButton::Left);
        draw();
        check_frame(what);
        send_focus(false);
        send_focus(true);
        visited_control_count += 1;
    }
    send(PlatformEventKind::PointerMove, 0.0f, 0.0f, PointerButton::Left);
    draw();
    check_frame(what);
}

static void keys(const char *what, const char *script, uint32_t repeat_count) {
    for (uint32_t repeat = 0; repeat < repeat_count; repeat += 1) {
        CHECK(run(script));
        draw();
        check_frame(what);
    }
}

// Colors that are equal go by the name of the first of them.
static bool window_text_was_seen(ThemeColor text) {
    uint32_t text_index = color_name_index(app.theme.colors[(uint32_t)text], false);
    for (uint32_t background_index = 0; background_index <= COLOR_NAME_COUNT; background_index += 1) {
        if (seen_window_pairs[text_index][background_index]) return true;
    }
    return false;
}

static bool window_background_was_under_text(ThemeColor background) {
    uint32_t background_index = color_name_index(app.theme.colors[(uint32_t)background], false);
    for (uint32_t text_index = 0; text_index <= COLOR_NAME_COUNT; text_index += 1) {
        if (seen_window_pairs[text_index][background_index]) return true;
    }
    return false;
}

// Everything outside the editor area: both trees of the side panel with rows of every kind
// selected, the strips with tabs and projects that are shown and that are not, the find strip with
// toggles on and with nothing found, the status line with a message of each kind, every popup, and
// a window too narrow for its strips.
static void test_window(const char *theme_name, String repository, String other_project) {
    String settings_path = test_user_path(&files, "settings/settings");
    StringBuilder settings = string_builder_create(256, &files.arena);
    string_builder_append(&settings, string_literal("theme = "));
    string_builder_append(&settings, string_from_c_string(theme_name));
    string_builder_append(&settings, string_literal("\n"));
    CHECK(file_write_all(settings_path, string_builder_string(&settings)) == FileResult::Ok);
    memset(seen_window_pairs, 0, sizeof(seen_window_pairs));
    uint64_t glyph_count_before = window_glyph_count;
    uint64_t disabled_glyph_count_before = disabled_glyph_count;
    uint64_t low_pair_count_before = low_pair_count;
    uint64_t visited_control_count_before = visited_control_count;

    String paths[] = {other_project,
                      repository,
                      path_in(repository, "kept.txt"),
                      path_in(repository, "modified.cpp"),
                      path_in(repository, "nested/deeper/inner.py"),
                      path_in(repository, "added.txt")};
    app_begin(1500, 1000, 1.0f, paths, sizeof(paths) / sizeof(paths[0]));
    CHECK(string_equals(app.theme.name, string_from_c_string(theme_name)));
    CHECK(run("wait\n") && wait_for_changed_count(app.active_project_index, 4));
    draw();
    check_frame("page");
    visit_controls("page");

    // Rows of every kind with the selection, in both trees, and a document that is unsaved.
    CHECK(run("key Shift+Command+E\nwait\n") && app.focus == Focus::SidePanel);
    keys("files tree", "key Home\nwait\n", 1);
    keys("files tree", "key Right\nwait\n", 4);
    keys("files tree", "key Down\nwait\n", 12);
    visit_controls("files tree");
    CHECK(run("key Shift+Command+K\nwait\n") && app.focus == Focus::SidePanel);
    keys("changes tree", "key Home\nwait\n", 1);
    keys("changes tree", "key Down\nwait\n", 8);
    visit_controls("changes tree");
    // The presses have shown other tabs: the file that is edited is one that can be.
    open_path(path_in(repository, "kept.txt"));
    CHECK(run("key Escape\nwait\n") && app.focus == Focus::EditorArea && active_file_is("kept.txt"));
    CHECK(run("text unsaved \nwait\n") && app_document_is_unsaved(&app, active_document()));

    for (uint32_t kind = 0; kind < 3; kind += 1) {
        const MessageKind kinds[] = {MessageKind::Information, MessageKind::Warning, MessageKind::Error};
        status_line_set_message(&app, MessageKind::Information, {});
        status_line_set_message(&app, kinds[kind], string_literal("a message of its kind"));
        draw();
        check_frame("status line");
    }
    status_line_set_message(&app, MessageKind::Information, {});

    // The find strip: with matches, with both toggles on, and with nothing found.
    CHECK(run("key Option+Command+F\ntext e\nkey Tab\ntext other\nwait\n") && app.find_strip.is_open);
    visit_controls("find strip");
    keys("find strip", "key Option+Command+C\nwait\n", 1);
    keys("find strip", "key Option+Command+W\nwait\n", 1);
    visit_controls("find strip with toggles on");
    CHECK(run("key Command+F\nkey Command+A\ntext nothing has this\nwait\n"));
    visit_controls("find strip without matches");
    CHECK(run("key Command+A\nkey Backspace\nwait\n"));
    visit_controls("find strip without text");
    keys("find strip", "key Option+Command+C\nkey Option+Command+W\nwait\n", 1);
    CHECK(run("key Escape\nwait\n") && !app.find_strip.is_open);

    CHECK(run("key Control+G\nwait\n") && app.find_strip.is_line_popup_open);
    visit_controls("go to line");
    keys("go to line", "text 3:x\nwait\n", 1);
    CHECK(app.find_strip.is_line_popup_open && run("key Escape\nwait\n") && !app.find_strip.is_line_popup_open);

    CHECK(run("key Command+P\nwait\n") && app.quick_open.is_open);
    visit_controls("quick open");
    keys("quick open", "text e\nwait\n", 1);
    keys("quick open", "key Down\nwait\n", 3);
    visit_controls("quick open with rows");
    keys("quick open", "text  nothing has this\nwait\n", 1);
    CHECK(app.quick_open.is_open && run("key Escape\nwait\n") && !app.quick_open.is_open);

    CHECK(run("key Shift+Command+B\nwait\n") && app.git_tables.base_picker.is_open);
    visit_controls("base picker");
    keys("base picker", "key Down\nwait\n", 3);
    keys("base picker", "key Tab\nwait\n", 1);
    visit_controls("base picker with the merge base");
    keys("base picker", "text nothing has this\nwait\n", 1);
    CHECK(app.git_tables.base_picker.is_open && run("key Escape\nwait\n") && !app.git_tables.base_picker.is_open);

    // The key list: rows of commands and hints, each of them selected once, and no row.
    CHECK(run("key F1\nwait\n") && app.key_list.is_open);
    visit_controls("key list");
    keys("key list", "key Down\nwait\n", 12);
    visit_controls("key list with a hint selected");
    keys("key list", "text find\nwait\n", 1);
    keys("key list", "key Down\nwait\n", 3);
    keys("key list", "text  nothing has this\nwait\n", 1);
    CHECK(app.key_list.is_open && app.key_list.match_count == 0 && run("key Escape\nwait\n") && !app.key_list.is_open);

    open_path(path_in(repository, "kept.txt"));
    CHECK(run("key Escape\nwait\n") && app.focus == Focus::EditorArea && active_file_is("kept.txt"));
    CHECK(app_document_is_unsaved(&app, active_document()) && run("key Command+W\nwait\n") && app.question.is_open);
    visit_controls("question");
    CHECK(app.question.is_open && run("answer Cancel\nwait\n") && !app.question.is_open);

    // Strips that do not hold their buttons, and a side panel at its narrowest.
    CHECK(run("resize 640 480\nwait\n"));
    visit_controls("narrow window");
    CHECK(run("resize 1500 1000\nwait\n"));

    printf("%s: %llu glyphs outside the editor area, %llu of them disabled, %llu controls visited, %llu pairs below %.1f\n",
           theme_name, (unsigned long long)(window_glyph_count - glyph_count_before),
           (unsigned long long)(disabled_glyph_count - disabled_glyph_count_before),
           (unsigned long long)(visited_control_count - visited_control_count_before),
           (unsigned long long)(low_pair_count - low_pair_count_before), THEME_TEXT_CONTRAST_MINIMUM);
    CHECK(window_glyph_count - glyph_count_before > 100000);
    CHECK(disabled_glyph_count > disabled_glyph_count_before);
    CHECK(visited_control_count - visited_control_count_before > 200);
    // The frames put text on every background that a control or a row can have.
    const ThemeColor backgrounds[] = {
        ThemeColor::PanelBackground,
        ThemeColor::ControlBackground,
        ThemeColor::ControlBackgroundHovered,
        ThemeColor::ControlBackgroundPressed,
        ThemeColor::ControlBackgroundActive,
        ThemeColor::ControlBackgroundActiveHovered,
        ThemeColor::ControlBackgroundActivePressed,
        ThemeColor::InputBackground,
        ThemeColor::ListRowBackgroundHovered,
        ThemeColor::ListRowBackgroundSelected,
    };
    for (uint32_t index = 0; index < sizeof(backgrounds) / sizeof(backgrounds[0]); index += 1) {
        bool was_under_text = window_background_was_under_text(backgrounds[index]);
        CHECK(was_under_text);
        if (!was_under_text) {
            String key = theme_color_key(backgrounds[index]);
            printf("  no text was seen on %.*s\n", (int)key.size, (const char *)key.data);
        }
    }
    const ThemeColor texts[] = {
        ThemeColor::Text,          ThemeColor::TextDim,          ThemeColor::AccentText,
        ThemeColor::DiffAddedText, ThemeColor::DiffModifiedText, ThemeColor::DiffRemovedText,
        ThemeColor::WarningText,   ThemeColor::ErrorText,
    };
    for (uint32_t index = 0; index < sizeof(texts) / sizeof(texts[0]); index += 1) {
        bool was_seen = window_text_was_seen(texts[index]);
        CHECK(was_seen);
        if (!was_seen) {
            String key = theme_color_key(texts[index]);
            printf("  no text was seen in %.*s\n", (int)key.size, (const char *)key.data);
        }
    }
    save_frame(theme_name[0] == 'd' ? "window_contrast_dark" : "window_contrast_light");
    app_end();
}

int main() {
    project_git_tests_begin();
    test_formula();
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

    // A repository with a file of each kind of change, directories, an ignored file, a branch and
    // a tag; and a second project, so that one project button is of a project that is not shown.
    String window_repository = repository_create("window", "");
    write_file(window_repository, ".gitignore", "*.log\n");
    write_file(window_repository, "kept.txt", "kept\n");
    write_file(window_repository, "modified.cpp", "int value = 1;\nint other = 2;\n");
    write_file(window_repository, "removed.txt", "removed\n");
    git(window_repository, "mkdir -p nested/deeper empty");
    write_file(window_repository, "nested/deeper/inner.py", "value = 1\n");
    write_file(window_repository, "nested/other.txt", "other\n");
    commit_all(window_repository, "base");
    git(window_repository, "git branch other && git tag v1");
    write_file(window_repository, "modified.cpp", "int value = 3;\nint other = 2;\nint added = 4;\n");
    write_file(window_repository, "nested/deeper/inner.py", "value = 2\n");
    write_file(window_repository, "added.txt", "added\n");
    write_file(window_repository, "ignored.log", "ignored\n");
    CHECK(unlink(test_c_string(path_in(window_repository, "removed.txt"))) == 0);
    String other_project = test_path(&files, "other project");
    CHECK(mkdir(test_c_string(other_project), 0755) == 0);
    CHECK(test_file_write(join(other_project, "note.txt"), string_literal("note\n")));
    test_window("dark", window_repository, other_project);
    test_window("light", window_repository, other_project);
    CHECK(low_pair_count == 0);
    CHECK(unlink(test_c_string(test_user_path(&files, "settings/settings"))) == 0);
    project_git_tests_end();
    return test_finish("app_text_contrast");
}
