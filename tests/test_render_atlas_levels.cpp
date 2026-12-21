#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <CoreText/CoreText.h>
#include <cstdio>
#include <math.h>

#include "base/string.h"
#include "render/glyph_atlas.h"
#include "test.h"
#include "text/utf8.h"

// The smoothing levels of glyph_atlas.h. The oracle is Core Graphics: it draws text in a color
// onto nothing, with the fonts of the atlas and the smoothing settings glyph_atlas.h names, and
// the alpha it leaves is the coverage the atlas has to hold for the level of that color.

constexpr uint32_t LEVEL_COUNT = GLYPH_ATLAS_SMOOTHING_LEVEL_COUNT;
constexpr uint32_t STYLE_COUNT = (uint32_t)FontStyle::Count;

struct TextColor {
    uint8_t red;
    uint8_t green;
    uint8_t blue;
};

// A color of every level that is no gray: the text of the light theme, the comments of the dark
// one, two colors between, and white.
constexpr TextColor LEVEL_COLORS[LEVEL_COUNT] = {
    {0x1F, 0x23, 0x28}, {0x7A, 0x7E, 0x85}, {0xD0, 0xA8, 0xC8}, {0xDF, 0xE1, 0xE5}, {0xFF, 0xFF, 0xFF}};

static uint32_t level_of(TextColor color) {
    return text_color_smoothing_level(color.red, color.green, color.blue);
}

struct Oracle {
    uint8_t *texels;   // rows of blue, green, red, alpha from the top
    uint32_t width;
    uint32_t height;
    CGContextRef context;
};

static Oracle oracle_create(uint32_t width, uint32_t height) {
    Oracle oracle = {};
    oracle.width = width;
    oracle.height = height;
    oracle.texels = memory_reserve((uint64_t)width * height * 4);
    CGColorSpaceRef color_space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    oracle.context = CGBitmapContextCreate(oracle.texels, width, height, 8, (uint64_t)width * 4, color_space,
                                           (uint32_t)kCGImageAlphaPremultipliedFirst | (uint32_t)kCGBitmapByteOrder32Little);
    CGColorSpaceRelease(color_space);
    CHECK(oracle.context != nullptr);
    CGContextSetShouldAntialias(oracle.context, true);
    CGContextSetAllowsFontSmoothing(oracle.context, true);
    CGContextSetShouldSmoothFonts(oracle.context, true);
    CGContextSetAllowsFontSubpixelPositioning(oracle.context, false);
    CGContextSetShouldSubpixelPositionFonts(oracle.context, false);
    CGContextSetAllowsFontSubpixelQuantization(oracle.context, false);
    CGContextSetShouldSubpixelQuantizeFonts(oracle.context, false);
    return oracle;
}

static void oracle_destroy(Oracle *oracle) {
    CGContextRelease(oracle->context);
    memory_release(oracle->texels, (uint64_t)oracle->width * oracle->height * 4);
    *oracle = {};
}

static CTLineRef oracle_line_create(CTFontRef font, String text) {
    CFStringRef string =
        CFStringCreateWithBytes(kCFAllocatorDefault, text.data, (CFIndex)text.size, kCFStringEncodingUTF8, false);
    const void *keys[] = {kCTFontAttributeName, kCTForegroundColorFromContextAttributeName};
    const void *values[] = {font, kCFBooleanTrue};
    CFDictionaryRef attributes = CFDictionaryCreate(kCFAllocatorDefault, keys, values, 2, &kCFTypeDictionaryKeyCallBacks,
                                                    &kCFTypeDictionaryValueCallBacks);
    CFAttributedStringRef attributed_string = CFAttributedStringCreate(kCFAllocatorDefault, string, attributes);
    CTLineRef line = CTLineCreateWithAttributedString(attributed_string);
    CFRelease(attributed_string);
    CFRelease(attributes);
    CFRelease(string);
    return line;
}

// Draws `line` in `color` onto nothing, its origin `origin_x` pixels from the left on a baseline
// `baseline` pixels from the top, `scale` pixels per point.
static void oracle_draw(const Oracle *oracle, CTLineRef line, TextColor color, double origin_x, double baseline,
                        double scale) {
    memset(oracle->texels, 0, (uint64_t)oracle->width * oracle->height * 4);
    CGContextRef context = oracle->context;
    CGContextSaveGState(context);
    CGContextSetRGBFillColor(context, color.red / 255.0, color.green / 255.0, color.blue / 255.0, 1.0);
    CGContextTranslateCTM(context, origin_x, (double)oracle->height - baseline);
    CGContextScaleCTM(context, scale, scale);
    CGContextSetTextMatrix(context, CGAffineTransformIdentity);
    CGContextSetTextPosition(context, 0.0, 0.0);
    CTLineDraw(line, context);
    CGContextRestoreGState(context);
}

// Copies the coverage Core Graphics left behind: one byte per texel.
static void oracle_copy_coverage(const Oracle *oracle, uint8_t *coverage) {
    for (uint64_t index = 0; index < (uint64_t)oracle->width * oracle->height; index += 1)
        coverage[index] = oracle->texels[index * 4 + 3];
}

static uint64_t oracle_coverage_sum(const Oracle *oracle) {
    uint64_t sum = 0;
    for (uint64_t index = 0; index < (uint64_t)oracle->width * oracle->height; index += 1)
        sum += oracle->texels[index * 4 + 3];
    return sum;
}

static const uint8_t *glyph_row(const GlyphAtlas *atlas, AtlasGlyph glyph, uint32_t row) {
    const AtlasTexture *texture = glyph.is_color ? &atlas->color : &atlas->coverage;
    return texture->pixels + ((uint64_t)(glyph.atlas_y + row) * texture->width + glyph.atlas_x) * texture->texel_size;
}

static bool glyphs_are_equal(AtlasGlyph a, AtlasGlyph b) {
    return a.atlas_x == b.atlas_x && a.atlas_y == b.atlas_y && a.width == b.width && a.height == b.height &&
           a.offset_x == b.offset_x && a.offset_y == b.offset_y && a.is_color == b.is_color &&
           a.is_left_out == b.is_left_out;
}

// Whether two glyphs, each in its own atlas, show the same image at the same place of their cells.
static bool glyph_images_are_equal(const GlyphAtlas *atlas_a, AtlasGlyph a, const GlyphAtlas *atlas_b, AtlasGlyph b) {
    if (a.width != b.width || a.height != b.height || a.offset_x != b.offset_x || a.offset_y != b.offset_y ||
        a.is_color != b.is_color || a.is_left_out != b.is_left_out) {
        return false;
    }
    uint64_t row_size = (uint64_t)a.width * (a.is_color ? 4u : 1u);
    for (uint32_t row = 0; row < a.height; row += 1) {
        if (memcmp(glyph_row(atlas_a, a, row), glyph_row(atlas_b, b, row), row_size) != 0) return false;
    }
    return true;
}

static double linear_value(uint32_t byte) {
    double value = byte / 255.0;
    return value <= 0.04045 ? value / 12.92 : pow((value + 0.055) / 1.055, 2.4);
}

// The level of a color is the level Core Graphics uses for it: for every color whose luminance
// lies near the middle between two quarters, where the levels change, and for a sample of all
// others, the coverage Core Graphics gives a word in that color is the coverage it gives the same
// word in a gray of that level.
static void test_levels_of_colors() {
    CHECK(text_color_smoothing_level(0, 0, 0) == 0 && text_color_smoothing_level(255, 255, 255) == LEVEL_COUNT - 1);
    uint32_t gray_level = 0;
    uint32_t first_grays[LEVEL_COUNT] = {};
    for (uint32_t gray = 0; gray < 256; gray += 1) {
        uint32_t level = text_color_smoothing_level((uint8_t)gray, (uint8_t)gray, (uint8_t)gray);
        CHECK(level == gray_level || level == gray_level + 1);
        if (level == gray_level + 1 && level < LEVEL_COUNT) first_grays[level] = gray;
        gray_level = level;
    }
    CHECK(gray_level == LEVEL_COUNT - 1);
    for (uint32_t level = 0; level < LEVEL_COUNT; level += 1) CHECK(level_of(LEVEL_COLORS[level]) == level);
    // More of a channel never lowers the level, and green counts most, blue least.
    for (uint32_t value = 0; value < 255; value += 1) {
        uint8_t low = (uint8_t)value;
        uint8_t high = (uint8_t)(value + 1);
        CHECK(text_color_smoothing_level(high, 90, 200) >= text_color_smoothing_level(low, 90, 200));
        CHECK(text_color_smoothing_level(90, high, 200) >= text_color_smoothing_level(90, low, 200));
        CHECK(text_color_smoothing_level(90, 200, high) >= text_color_smoothing_level(90, 200, low));
    }
    CHECK(text_color_smoothing_level(0, 255, 0) > text_color_smoothing_level(255, 0, 0));
    CHECK(text_color_smoothing_level(255, 0, 0) > text_color_smoothing_level(0, 0, 255));

    GlyphAtlas atlas = {};
    glyph_atlas_create(&atlas, {}, 13.0f, 1.0f, 1.0f);
    Oracle oracle = oracle_create(64, 32);
    CTLineRef line = oracle_line_create(atlas.fonts[0], string_literal("mgH8"));
    uint64_t coverage_size = (uint64_t)oracle.width * oracle.height;
    uint8_t *level_coverages = memory_reserve((LEVEL_COUNT + 1) * coverage_size);
    uint8_t *coverage = level_coverages + LEVEL_COUNT * coverage_size;
    bool has_distinct_levels = true;
    for (uint32_t level = 0; level < LEVEL_COUNT; level += 1) {
        uint8_t gray = (uint8_t)((first_grays[level] + (level + 1 < LEVEL_COUNT ? first_grays[level + 1] : 256)) / 2);
        if (level == 0) gray = 0;
        oracle_draw(&oracle, line, {gray, gray, gray}, 4.0, 22.0, 1.0);
        oracle_copy_coverage(&oracle, level_coverages + level * coverage_size);
        CHECK(oracle_coverage_sum(&oracle) > 0);
        if (level > 0 && memcmp(level_coverages + level * coverage_size, level_coverages + (level - 1) * coverage_size,
                                coverage_size) == 0) {
            has_distinct_levels = false;
        }
    }
    if (!has_distinct_levels) {
        printf("test_levels_of_colors: Core Graphics draws 13 pixel text alike in every color (font smoothing is off?), "
               "the levels of colors are not compared\n");
    }
    double linear_values[256];
    for (uint32_t byte = 0; byte < 256; byte += 1) linear_values[byte] = linear_value(byte);
    // Under Guard Malloc a narrower band and a thinner sample, for the time Core Graphics takes there.
    double band = memory_is_guarded() ? 0.00002 : 0.0006;
    uint32_t sample_step = memory_is_guarded() ? 400009 : 4099;
    uint64_t compared_count = 0;
    uint64_t wrong_count = 0;
    for (uint32_t color = 0; has_distinct_levels && color < 1u << 24; color += 1) {
        uint8_t red = (uint8_t)(color >> 16);
        uint8_t green = (uint8_t)(color >> 8);
        uint8_t blue = (uint8_t)color;
        double quarters = 4.0 * (0.2126 * linear_values[red] + 0.7152 * linear_values[green] + 0.0722 * linear_values[blue]);
        bool is_near_change = fabs(quarters - floor(quarters) - 0.5) <= band;
        if (!is_near_change && color % sample_step != 0) continue;
        oracle_draw(&oracle, line, {red, green, blue}, 4.0, 22.0, 1.0);
        uint32_t level = text_color_smoothing_level(red, green, blue);
        compared_count += 1;
        oracle_copy_coverage(&oracle, coverage);
        if (level >= LEVEL_COUNT || memcmp(coverage, level_coverages + level * coverage_size, coverage_size) != 0) {
            wrong_count += 1;
            if (wrong_count <= 8)
                printf("test_levels_of_colors: Core Graphics draws #%06X at another level than %u\n", color, level);
        }
    }
    CHECK(wrong_count == 0);
    printf("levels of colors: %llu colors compared with Core Graphics, %llu at another level\n",
           (unsigned long long)compared_count, (unsigned long long)wrong_count);
    memory_release(level_coverages, (LEVEL_COUNT + 1) * coverage_size);
    CFRelease(line);
    oracle_destroy(&oracle);
    glyph_atlas_destroy(&atlas);
}

// The glyph of every level is, texel by texel, what Core Graphics draws in a color of that level:
// font's own glyphs, a narrower one that is centered, a wide one, and glyphs of fallback fonts.
static void test_level_glyphs_against_core_graphics() {
    struct Case {
        const char *text;
        uint32_t cell_count;
    };
    static const Case CASES[] = {{"H", 1},           {"g", 1}, {"@", 1},        {"m", 1},
                                 {"_", 1},           {"a", 2}, {"\xC3\x84", 1}, {"\xE4\xB8\xAD", 2},
                                 {"\xED\x95\x9C", 2}};
    struct Setup {
        float font_size;
        float scale_factor;
    };
    static const Setup SETUPS[] = {{13.0f, 1.0f}, {13.0f, 2.0f}, {9.0f, 1.0f}, {26.0f, 2.0f}, {11.0f, 1.5f}};
    uint64_t compared_count = 0;
    for (Setup setup : SETUPS) {
        GlyphAtlas atlas = {};
        glyph_atlas_create(&atlas, {}, setup.font_size, setup.scale_factor, 1.0f);
        uint32_t cell_width = (uint32_t)atlas.cell_width;
        Oracle oracle = oracle_create((GLYPH_ATLAS_CELL_COUNT_LIMIT + 2) * cell_width, (uint32_t)atlas.cell_height);
        uint64_t level_weights[LEVEL_COUNT] = {};
        for (uint32_t style_index = 0; style_index < STYLE_COUNT; style_index += 1) {
            for (Case test_case : CASES) {
                String text = string_from_c_string(test_case.text);
                CTLineRef line = oracle_line_create(atlas.fonts[style_index], text);
                double advance = CTLineGetTypographicBounds(line, nullptr, nullptr, nullptr) * atlas.scale_factor;
                double cells_width = test_case.cell_count * (double)cell_width;
                // A cluster that the atlas scales to its cells is drawn through another matrix:
                // test_render_atlas_frames.cpp compares those.
                if (advance > cells_width + test_case.cell_count * 0.5) {
                    CFRelease(line);
                    continue;
                }
                double origin_x = cell_width + floor((cells_width - advance) / 2.0 + 0.5);
                for (uint32_t level = 0; level < LEVEL_COUNT; level += 1) {
                    AtlasGlyph glyph =
                        glyph_atlas_get_at_level(&atlas, text, test_case.cell_count, (FontStyle)style_index, level);
                    CHECK(glyph.width > 0 && !glyph.is_color && !glyph.is_left_out);
                    oracle_draw(&oracle, line, LEVEL_COLORS[level], origin_x, atlas.baseline, atlas.scale_factor);
                    uint64_t differing_count = 0;
                    for (uint32_t y = 0; y < oracle.height; y += 1) {
                        for (uint32_t x = 0; x < (test_case.cell_count + 2) * cell_width; x += 1) {
                            int64_t column = (int64_t)x - cell_width - glyph.offset_x;
                            int64_t row = (int64_t)y - glyph.offset_y;
                            bool is_inside = column >= 0 && column < glyph.width && row >= 0 && row < glyph.height;
                            uint8_t texel = is_inside ? glyph_row(&atlas, glyph, (uint32_t)row)[column] : 0;
                            differing_count += texel != oracle.texels[((uint64_t)y * oracle.width + x) * 4 + 3] ? 1 : 0;
                            level_weights[level] += texel;
                        }
                    }
                    CHECK(differing_count == 0);
                    compared_count += 1;
                    if (differing_count != 0) {
                        printf("test_level_glyphs_against_core_graphics: %.0f pt x %.1f style %u \"%s\" level %u: %llu "
                               "texels differ\n",
                               (double)setup.font_size, (double)setup.scale_factor, style_index, test_case.text, level,
                               (unsigned long long)differing_count);
                    }
                }
                // The level of black text is the glyph the atlas has always made.
                CHECK(glyphs_are_equal(
                    glyph_atlas_get(&atlas, text, test_case.cell_count, (FontStyle)style_index),
                    glyph_atlas_get_at_level(&atlas, text, test_case.cell_count, (FontStyle)style_index, 0)));
                CFRelease(line);
            }
        }
        for (uint32_t level = 1; level < LEVEL_COUNT; level += 1) CHECK(level_weights[level] >= level_weights[level - 1]);
        printf("coverage of the levels at %2.0f pt x %.1f, of level 0: 100%%, %.1f%%, %.1f%%, %.1f%%, %.1f%%\n",
               (double)setup.font_size, (double)setup.scale_factor,
               100.0 * (double)level_weights[1] / (double)level_weights[0],
               100.0 * (double)level_weights[2] / (double)level_weights[0],
               100.0 * (double)level_weights[3] / (double)level_weights[0],
               100.0 * (double)level_weights[4] / (double)level_weights[0]);
        oracle_destroy(&oracle);
        glyph_atlas_destroy(&atlas);
    }
    CHECK(compared_count >= 5 * STYLE_COUNT * 6 * LEVEL_COUNT);
}

// Every level of a cluster is a glyph of its own, made when it is first asked for; a level above
// the last one is the last.
static void test_levels_are_glyphs_of_their_own() {
    static const char *const TEXTS[] = {"A", "\xC3\xA9", "\xE4\xB8\xAD"};
    GlyphAtlas atlas = {};
    glyph_atlas_create(&atlas, {}, 13.0f, 1.0f, 1.0f);
    uint32_t expected_glyph_count = 0;
    for (const char *c_text : TEXTS) {
        String text = string_from_c_string(c_text);
        uint32_t cell_count = text.size > 2 ? 2 : 1;
        AtlasGlyph glyphs[LEVEL_COUNT];
        for (uint32_t level = 0; level < LEVEL_COUNT; level += 1) {
            uint32_t made_before = atlas.made_glyph_count;
            glyphs[level] = glyph_atlas_get_at_level(&atlas, text, cell_count, FontStyle::Bold, level);
            expected_glyph_count += 1;
            CHECK(atlas.made_glyph_count == made_before + 1 && atlas.glyph_count == expected_glyph_count);
            CHECK(glyphs[level].width > 0);
            for (uint32_t other = 0; other < level; other += 1) {
                CHECK(glyphs[other].atlas_x != glyphs[level].atlas_x || glyphs[other].atlas_y != glyphs[level].atlas_y);
            }
        }
        for (uint32_t level = 0; level < LEVEL_COUNT; level += 1) {
            CHECK(
                glyphs_are_equal(glyph_atlas_get_at_level(&atlas, text, cell_count, FontStyle::Bold, level), glyphs[level]));
        }
        CHECK(glyphs_are_equal(glyph_atlas_get(&atlas, text, cell_count, FontStyle::Bold), glyphs[0]));
        CHECK(glyphs_are_equal(glyph_atlas_get_at_level(&atlas, text, cell_count, FontStyle::Bold, LEVEL_COUNT),
                               glyphs[LEVEL_COUNT - 1]));
        CHECK(glyphs_are_equal(glyph_atlas_get_at_level(&atlas, text, cell_count, FontStyle::Bold, UINT32_MAX),
                               glyphs[LEVEL_COUNT - 1]));
        CHECK(atlas.glyph_count == expected_glyph_count);
    }
    CHECK(atlas.clusters.count == 2 * LEVEL_COUNT && atlas.used_glyph_count == expected_glyph_count);
    // A cluster without ink has none at any level.
    for (uint32_t level = 0; level <= LEVEL_COUNT; level += 1) {
        CHECK(glyph_atlas_get_at_level(&atlas, string_literal(" "), 1, FontStyle::Regular, level).width == 0);
        CHECK(glyph_atlas_get_at_level(&atlas, {}, 1, FontStyle::Regular, level).width == 0);
    }
    glyph_atlas_destroy(&atlas);
}

// "A color glyph is the same picture at every level and is held once", whichever level asks first.
static void test_color_glyph_is_held_once() {
    String emoji = string_literal("\xF0\x9F\x98\x80");
    static const uint32_t ORDERS[][LEVEL_COUNT] = {{3, 0, 4, 1, 2}, {0, 4, 2, 3, 1}, {4, 3, 2, 1, 0}};
    for (const uint32_t *order : ORDERS) {
        GlyphAtlas atlas = {};
        glyph_atlas_create(&atlas, {}, 13.0f, 2.0f, 1.0f);
        AtlasGlyph first = glyph_atlas_get_at_level(&atlas, emoji, 2, FontStyle::Regular, order[0]);
        CHECK(first.is_color && first.width > 0 && atlas.glyph_count == 1 && atlas.made_glyph_count == 1);
        uint32_t shelf_x = atlas.color.shelf_x;
        for (uint32_t index = 1; index < LEVEL_COUNT; index += 1) {
            CHECK(glyphs_are_equal(glyph_atlas_get_at_level(&atlas, emoji, 2, FontStyle::Regular, order[index]), first));
        }
        CHECK(atlas.glyph_count == 1 && atlas.clusters.count == 1 && atlas.made_glyph_count == 1 &&
              atlas.used_glyph_count == 1);
        CHECK(atlas.color.shelf_x == shelf_x && atlas.coverage.shelf_x == 0);
        // In a later frame every level uses the one glyph, and using it at any level keeps it.
        glyph_atlas_begin_frame(&atlas, 0);
        CHECK(glyphs_are_equal(glyph_atlas_get_at_level(&atlas, emoji, 2, FontStyle::Regular, order[2]), first));
        CHECK(glyphs_are_equal(glyph_atlas_get_at_level(&atlas, emoji, 2, FontStyle::Regular, order[4]), first));
        CHECK(atlas.used_glyph_count == 1 && atlas.glyph_count == 1 && atlas.made_glyph_count == 0);
        CHECK(!atlas.is_frame_incomplete && !glyph_atlas_needs_another_frame(&atlas));
        // The styles of a color glyph are glyphs of their own (the same picture), each held once.
        AtlasGlyph italic = glyph_atlas_get_at_level(&atlas, emoji, 2, FontStyle::Italic, order[1]);
        CHECK(italic.is_color && atlas.glyph_count == 2);
        CHECK(glyphs_are_equal(glyph_atlas_get_at_level(&atlas, emoji, 2, FontStyle::Italic, order[3]), italic));
        CHECK(atlas.glyph_count == 2 && atlas.clusters.count == 2);
        glyph_atlas_destroy(&atlas);
    }
}

// Text number `index` of a family of 16-byte texts that hash_bytes gives one hash (see
// test_render_atlas_frames.cpp): eight of its bytes do not count. With `emoji` four of those are
// an emoji, which makes the cluster a color glyph.
static String colliding_text(uint32_t index, bool has_emoji, uint8_t *bytes) {
    static const uint8_t ZERO_FACTOR_BYTES[8] = {0xD1, 0x7E, 0x03, 0xE7, 0xDB, 0x28, 0xB4, 0xA0};
    static const char *const LETTERS[] = {"AAAAAAAA", "WWWW....", "....WWWW", "||||____", "____||||", "#######."};
    memcpy(bytes, ZERO_FACTOR_BYTES, 4);
    memcpy(bytes + 4, has_emoji ? "\xF0\x9F\x98\x80" : LETTERS[index], 4);
    memcpy(bytes + 8, ZERO_FACTOR_BYTES + 4, 4);
    memcpy(bytes + 12, LETTERS[index] + 4, 4);
    return {bytes, 16};
}

// GLYPH_ATLAS_SAME_KEY_LIMIT counts for every level by itself, and a color glyph whose place at
// level 0 is taken by that many others is held at the level that asked, once per level.
static void test_levels_and_the_same_key_limit() {
    uint8_t bytes[8][16];
    uint8_t emoji_bytes[16];
    CHECK(hash_bytes(colliding_text(0, false, bytes[0]).data, 16) ==
          hash_bytes(colliding_text(5, false, bytes[5]).data, 16));
    CHECK(hash_bytes(colliding_text(0, false, bytes[0]).data, 16) ==
          hash_bytes(colliding_text(0, true, emoji_bytes).data, 16));
    for (uint32_t held_count = GLYPH_ATLAS_SAME_KEY_LIMIT - 1; held_count <= GLYPH_ATLAS_SAME_KEY_LIMIT; held_count += 1) {
        GlyphAtlas atlas = {};
        glyph_atlas_create(&atlas, {}, 13.0f, 1.0f, 1.0f);
        // At level 2 the limit is reached and exceeded by one, and level 0 still has all its room.
        for (uint32_t index = 0; index <= GLYPH_ATLAS_SAME_KEY_LIMIT; index += 1) {
            AtlasGlyph glyph =
                glyph_atlas_get_at_level(&atlas, colliding_text(index, false, bytes[index]), 1, FontStyle::Regular, 2);
            CHECK(glyph.is_left_out == (index == GLYPH_ATLAS_SAME_KEY_LIMIT) && atlas.is_full == glyph.is_left_out);
        }
        CHECK(atlas.glyph_count == GLYPH_ATLAS_SAME_KEY_LIMIT);
        glyph_atlas_begin_frame(&atlas, UINT64_MAX);
        for (uint32_t index = 0; index < held_count; index += 1) {
            AtlasGlyph glyph = glyph_atlas_get(&atlas, colliding_text(index, false, bytes[index]), 1, FontStyle::Regular);
            CHECK(!glyph.is_left_out && glyph.width > 0 && !atlas.is_full);
        }
        uint32_t glyph_count = GLYPH_ATLAS_SAME_KEY_LIMIT + held_count;
        CHECK(atlas.glyph_count == glyph_count);

        String emoji_text = colliding_text(0, true, emoji_bytes);
        AtlasGlyph first = glyph_atlas_get_at_level(&atlas, emoji_text, 1, FontStyle::Regular, 3);
        AtlasGlyph second = glyph_atlas_get_at_level(&atlas, emoji_text, 1, FontStyle::Regular, 1);
        CHECK(first.is_color && second.is_color && !first.is_left_out && !second.is_left_out && !atlas.is_full);
        bool has_room_at_level_0 = held_count < GLYPH_ATLAS_SAME_KEY_LIMIT;
        CHECK(glyphs_are_equal(first, second) == has_room_at_level_0);
        CHECK(atlas.glyph_count == glyph_count + (has_room_at_level_0 ? 1u : 2u));
        CHECK(glyphs_are_equal(glyph_atlas_get_at_level(&atlas, emoji_text, 1, FontStyle::Regular, 3), first));
        CHECK(glyphs_are_equal(glyph_atlas_get_at_level(&atlas, emoji_text, 1, FontStyle::Regular, 1), second));
        // Asking at level 0 itself finds the glyph, or the limit.
        AtlasGlyph dark = glyph_atlas_get(&atlas, emoji_text, 1, FontStyle::Regular);
        CHECK(has_room_at_level_0 ? glyphs_are_equal(dark, first) : dark.is_left_out);
        CHECK(atlas.is_full == !has_room_at_level_0);
        CHECK(atlas.glyph_count == glyph_count + (has_room_at_level_0 ? 1u : 2u));
        glyph_atlas_destroy(&atlas);
    }
}

// The budget, the discard and the renumbering of frames treat every level like any other glyph.
static void test_levels_across_frames() {
    GlyphAtlas atlas = {};
    glyph_atlas_create(&atlas, {}, 13.0f, 2.0f, 1.0f);
    String ascii = string_literal("k");
    String ideograph = string_literal("\xE4\xB8\xAD");

    // Without a budget a frame makes its first new glyph only: ten frames for ten glyphs.
    for (uint32_t frame = 0; frame < 2 * LEVEL_COUNT; frame += 1) {
        glyph_atlas_begin_frame(&atlas, 0);
        uint32_t with_ink_count = 0;
        for (uint32_t level = 0; level < LEVEL_COUNT; level += 1) {
            with_ink_count += glyph_atlas_get_at_level(&atlas, ascii, 1, FontStyle::Regular, level).width > 0 ? 1 : 0;
            with_ink_count += glyph_atlas_get_at_level(&atlas, ideograph, 2, FontStyle::Regular, level).width > 0 ? 1 : 0;
        }
        CHECK(with_ink_count == frame + 1 && atlas.made_glyph_count == 1 && atlas.glyph_count == frame + 1);
        CHECK(atlas.is_frame_incomplete == (frame + 1 < 2 * LEVEL_COUNT));
        CHECK(glyph_atlas_needs_another_frame(&atlas) == atlas.is_frame_incomplete);
    }
    AtlasGlyph ascii_glyphs[LEVEL_COUNT];
    AtlasGlyph ideograph_glyphs[LEVEL_COUNT];
    for (uint32_t level = 0; level < LEVEL_COUNT; level += 1) {
        ascii_glyphs[level] = glyph_atlas_get_at_level(&atlas, ascii, 1, FontStyle::Regular, level);
        ideograph_glyphs[level] = glyph_atlas_get_at_level(&atlas, ideograph, 2, FontStyle::Regular, level);
    }

    // Around the frame number that does not fit into 32 bits no level is forgotten or made again.
    atlas.frame_index = UINT32_MAX - 2;
    for (uint32_t frame = 0; frame < 5; frame += 1) {
        glyph_atlas_begin_frame(&atlas, 0);
        CHECK(atlas.frame_index != 0 && atlas.used_glyph_count == 0);
        for (uint32_t repeat = 0; repeat < 2; repeat += 1) {
            for (uint32_t level = frame % 2; level < LEVEL_COUNT; level += 2) {
                CHECK(glyphs_are_equal(glyph_atlas_get_at_level(&atlas, ascii, 1, FontStyle::Regular, level),
                                       ascii_glyphs[level]));
                CHECK(glyphs_are_equal(glyph_atlas_get_at_level(&atlas, ideograph, 2, FontStyle::Regular, level),
                                       ideograph_glyphs[level]));
            }
        }
        CHECK(atlas.made_glyph_count == 0 && atlas.glyph_count == 2 * LEVEL_COUNT);
        CHECK(atlas.used_glyph_count == 2 * (frame % 2 == 0 ? 3u : 2u));
    }
    CHECK(atlas.frame_index < 100);

    // A discard forgets every level: a full atlas that holds glyphs the frame did not ask for.
    glyph_atlas_begin_frame(&atlas, UINT64_MAX);
    glyph_atlas_get_at_level(&atlas, ascii, 1, FontStyle::Regular, 3);
    atlas.is_full = true;
    glyph_atlas_begin_frame(&atlas, UINT64_MAX);
    CHECK(atlas.glyph_count == 0 && atlas.clusters.count == 0 && atlas.coverage.shelf_x == 0);
    for (uint32_t level = 0; level < LEVEL_COUNT; level += 1) {
        AtlasGlyph glyph = glyph_atlas_get_at_level(&atlas, ascii, 1, FontStyle::Regular, level);
        CHECK(glyph.width == ascii_glyphs[level].width && glyph.height == ascii_glyphs[level].height);
        glyph = glyph_atlas_get_at_level(&atlas, ideograph, 2, FontStyle::Regular, level);
        CHECK(glyph.width == ideograph_glyphs[level].width && glyph.height == ideograph_glyphs[level].height);
    }
    CHECK(atlas.made_glyph_count == 2 * LEVEL_COUNT && atlas.glyph_count == 2 * LEVEL_COUNT);
    glyph_atlas_destroy(&atlas);
}

// Random frames that ask for clusters at random levels, with and without a budget and with
// discards between them, against an atlas that is asked for every glyph once and keeps them all.
static void test_random_levels_against_fresh_glyphs() {
    static const char *const TEXTS[] = {"a",
                                        "W",
                                        "~",
                                        " ",
                                        "\xC3\xA9",
                                        "\xCE\xA9",
                                        "\xE4\xB8\xAD",
                                        "\xE9\xBE\x98",
                                        "\xF0\x9F\x98\x80",
                                        "e\xCC\x81",
                                        "\xE2\x9D\xA4\xEF\xB8\x8F"};
    constexpr uint32_t TEXT_COUNT = sizeof(TEXTS) / sizeof(TEXTS[0]);
    GlyphAtlas atlas = {};
    GlyphAtlas fresh = {};
    glyph_atlas_create(&atlas, {}, 11.0f, 1.0f, 1.0f);
    glyph_atlas_create(&fresh, {}, 11.0f, 1.0f, 1.0f);
    uint64_t state = 20261221;
    uint32_t frame_count = memory_is_guarded() ? 60 : 600;
    uint64_t compared_count = 0;
    uint64_t left_out_count = 0;
    uint64_t discard_count = 0;
    for (uint32_t frame = 0; frame < frame_count; frame += 1) {
        if (random_next(&state) % 16 == 0 && atlas.used_glyph_count < atlas.glyph_count) {
            atlas.is_full = true;
            discard_count += 1;
        }
        bool has_budget = random_next(&state) % 2 == 0;
        glyph_atlas_begin_frame(&atlas, has_budget ? UINT64_MAX : 0);
        uint32_t ask_count = (uint32_t)(random_next(&state) % 24);
        for (uint32_t ask = 0; ask < ask_count; ask += 1) {
            String text = string_from_c_string(TEXTS[random_next(&state) % TEXT_COUNT]);
            uint32_t cell_count = 1 + (uint32_t)(random_next(&state) % 2);
            FontStyle style = (FontStyle)(random_next(&state) % STYLE_COUNT);
            uint32_t level = (uint32_t)(random_next(&state) % (LEVEL_COUNT + 1));
            AtlasGlyph glyph = glyph_atlas_get_at_level(&atlas, text, cell_count, style, level);
            if (glyph.is_left_out) {
                left_out_count += 1;
                CHECK(!has_budget && atlas.is_frame_incomplete);
                continue;
            }
            AtlasGlyph expected = glyph_atlas_get_at_level(&fresh, text, cell_count, style, level);
            CHECK(glyph_images_are_equal(&atlas, glyph, &fresh, expected));
            compared_count += 1;
        }
        CHECK(!atlas.is_full && atlas.used_glyph_count <= atlas.glyph_count);
        CHECK(has_budget ? !atlas.is_frame_incomplete : atlas.made_glyph_count <= 1);
    }
    CHECK(compared_count > frame_count * 4 && left_out_count > 0 && discard_count > 0 && !fresh.is_full);
    glyph_atlas_destroy(&fresh);
    glyph_atlas_destroy(&atlas);
}

// What levels cost: the lookup of a held glyph at a level, the level of a color, and the memory
// of a screen of ASCII text in every level against one level.
static void test_measurements() {
    GlyphAtlas atlas = {};
    glyph_atlas_create(&atlas, {}, 13.0f, 2.0f, 1.0f);
    uint32_t level_rows[LEVEL_COUNT] = {};
    for (uint32_t level = 0; level < LEVEL_COUNT; level += 1) {
        for (uint32_t style_index = 0; style_index < STYLE_COUNT; style_index += 1) {
            for (uint8_t byte = 0x21; byte < 0x7F; byte += 1)
                glyph_atlas_get_at_level(&atlas, {&byte, 1}, 1, (FontStyle)style_index, level);
        }
        level_rows[level] = atlas.coverage.shelf_y + atlas.coverage.shelf_height;
    }
    CHECK(atlas.glyph_count == LEVEL_COUNT * STYLE_COUNT * 94 && !atlas.is_full);
    uint64_t used_texels = (uint64_t)atlas.coverage.shelf_y * atlas.coverage.width +
                           (uint64_t)atlas.coverage.shelf_x * atlas.coverage.shelf_height;
    printf("measure: printable ASCII in four styles at 13 pt x 2: %u glyphs and %llu KB of coverage for all %u levels "
           "(%u rows of the texture after the first level, %u after the last)\n",
           atlas.glyph_count, (unsigned long long)(used_texels >> 10), LEVEL_COUNT, level_rows[0],
           level_rows[LEVEL_COUNT - 1]);

    uint32_t lookup_count = memory_is_guarded() ? 100000 : 4000000;
    uint64_t sum = 0;
    uint64_t start = time_now_nanoseconds();
    for (uint32_t index = 0; index < lookup_count; index += 1) {
        uint8_t byte = (uint8_t)(0x21 + index % 94);
        sum += glyph_atlas_get_at_level(&atlas, {&byte, 1}, 1, (FontStyle)(index & 3), index % LEVEL_COUNT).width;
    }
    double lookup_nanoseconds = (double)(time_now_nanoseconds() - start) / lookup_count;
    start = time_now_nanoseconds();
    for (uint32_t index = 0; index < lookup_count; index += 1) {
        sum += text_color_smoothing_level((uint8_t)index, (uint8_t)(index >> 8), (uint8_t)(index >> 16));
    }
    double level_nanoseconds = (double)(time_now_nanoseconds() - start) / lookup_count;
    CHECK(sum > 0);
    printf("measure: %.1f ns per held ASCII glyph at changing levels, %.1f ns per level of a color\n", lookup_nanoseconds,
           level_nanoseconds);
    glyph_atlas_destroy(&atlas);
}

int32_t main() {
    test_levels_of_colors();
    test_level_glyphs_against_core_graphics();
    test_levels_are_glyphs_of_their_own();
    test_color_glyph_is_held_once();
    test_levels_and_the_same_key_limit();
    test_levels_across_frames();
    test_random_levels_against_fresh_glyphs();
    test_measurements();
    return test_finish("render_atlas_levels");
}
