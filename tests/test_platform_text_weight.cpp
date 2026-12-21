#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <CoreText/CoreText.h>
#include <cstdio>

#include "base/string.h"
#include "platform/platform.h"
#include "render/draw.h"
#include "render/glyph_atlas.h"
#include "test.h"

// The weight of text: rows of text in many colors on many backgrounds, rendered headless, against
// what Core Graphics draws for the same text in the same colors. The oracle draws with CTLineDraw
// into a bitmap context that holds the background color, with the fonts of the atlas and the
// smoothing settings glyph_atlas.h names. It draws every row twice: cluster by cluster on the cell
// grid, which has to give the pixels of the frame, and as one line, which Core Text sets with the
// font's own advances, so that only the amount of ink can be compared.

constexpr uint32_t FRAME_WIDTH = 2720;
constexpr uint32_t FRAME_HEIGHT = 2560;
constexpr Color FRAME_BACKGROUND = {128, 128, 128, 255};
constexpr uint32_t FIRST_CELL = 1;

// What a pixel of the frame may differ by from the oracle on the cell grid, per channel: the
// rounding of two blenders.
constexpr int32_t PIXEL_TOLERANCE = 2;
// Ink is the sum over the pixels of a row, per channel, of the distance from the background.
// Core Graphics rounds every blended channel down and the renderer to the nearest value, which
// shifts each channel with ink by half a unit on average; between colors that are close that is
// several percent of the ink, so it is taken out before the ink is compared.
constexpr double CHANNEL_ROUNDING_TOLERANCE = 0.75;
constexpr double GRID_INK_TOLERANCE = 0.001;
// Against the row set as one line. There the advance of the font is not a whole number of pixels,
// so neighbours stand a pixel closer in places and their ink overlaps.
constexpr double LINE_INK_TOLERANCE = 0.005;

static const char ROW_TEXT[] = "The quick brown fox jumps over the lazy dog 0123456789 {}[]()<>#@&%$*+=/|;:,.?!~^_";

struct ColorPair {
    Color text;
    Color background;
};

constexpr Color BLACK = {0, 0, 0, 255};
constexpr Color WHITE = {255, 255, 255, 255};

// The built-in themes (src/app/theme.cpp): text, token_comment and text_disabled, which is the
// dimmest text there is, on editor_background, selection_background, diff_added_background,
// diff_removed_background, diff_added_emphasis and diff_removed_emphasis.
constexpr uint32_t THEME_TEXT_COUNT = 3;
constexpr uint32_t THEME_BACKGROUND_COUNT = 6;
constexpr Color DARK_TEXTS[THEME_TEXT_COUNT] = {{0xDF, 0xE1, 0xE5, 255}, {0x7A, 0x7E, 0x85, 255}, {0x6F, 0x73, 0x7A, 255}};
constexpr Color DARK_BACKGROUNDS[THEME_BACKGROUND_COUNT] = {{0x1E, 0x1F, 0x22, 255}, {0x21, 0x42, 0x83, 255},
                                                            {0x1F, 0x3A, 0x29, 255}, {0x40, 0x25, 0x2A, 255},
                                                            {0x2F, 0x6B, 0x43, 255}, {0x7A, 0x33, 0x40, 255}};
constexpr Color LIGHT_TEXTS[THEME_TEXT_COUNT] = {{0x1F, 0x23, 0x28, 255}, {0x7A, 0x80, 0x8A, 255}, {0x9A, 0xA0, 0xAB, 255}};
constexpr Color LIGHT_BACKGROUNDS[THEME_BACKGROUND_COUNT] = {{0xFF, 0xFF, 0xFF, 255}, {0xB5, 0xD0, 0xFB, 255},
                                                             {0xE0, 0xF5, 0xE3, 255}, {0xFB, 0xE4, 0xE4, 255},
                                                             {0xA6, 0xE3, 0xB0, 255}, {0xF5, 0xB0, 0xB0, 255}};

constexpr uint32_t PAIR_COUNT = 2 + 2 * THEME_TEXT_COUNT * THEME_BACKGROUND_COUNT;
constexpr uint32_t GROUP_COUNT = 4;
static const char *const GROUP_NAMES[GROUP_COUNT] = {"black on white", "white on black", "dark theme", "light theme"};

static Arena arena;
static DrawList list;
static ColorPair pairs[PAIR_COUNT];

static uint32_t pair_group(uint32_t pair_index) {
    if (pair_index < 2) return pair_index;
    return pair_index < 2 + THEME_TEXT_COUNT * THEME_BACKGROUND_COUNT ? 2 : 3;
}

static void pairs_fill() {
    uint32_t count = 0;
    pairs[count++] = {BLACK, WHITE};
    pairs[count++] = {WHITE, BLACK};
    for (uint32_t text = 0; text < THEME_TEXT_COUNT; text += 1) {
        for (uint32_t background = 0; background < THEME_BACKGROUND_COUNT; background += 1) {
            pairs[count++] = {DARK_TEXTS[text], DARK_BACKGROUNDS[background]};
        }
    }
    for (uint32_t text = 0; text < THEME_TEXT_COUNT; text += 1) {
        for (uint32_t background = 0; background < THEME_BACKGROUND_COUNT; background += 1) {
            pairs[count++] = {LIGHT_TEXTS[text], LIGHT_BACKGROUNDS[background]};
        }
    }
    CHECK(count == PAIR_COUNT);
}

struct Oracle {
    uint8_t *pixels;   // rows of BGRA from the top, like a frame
    CGContextRef context;
};

static Oracle oracle_create() {
    Oracle oracle = {};
    oracle.pixels = arena_allocate(&arena, (uint64_t)FRAME_WIDTH * FRAME_HEIGHT * 4, 16);
    CGColorSpaceRef color_space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    oracle.context =
        CGBitmapContextCreate(oracle.pixels, FRAME_WIDTH, FRAME_HEIGHT, 8, (uint64_t)FRAME_WIDTH * 4, color_space,
                              (uint32_t)kCGImageAlphaNoneSkipFirst | (uint32_t)kCGBitmapByteOrder32Little);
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

static void oracle_fill(const Oracle *oracle, Color color, float x, float y, float width, float height) {
    CGContextSetRGBFillColor(oracle->context, color.red / 255.0, color.green / 255.0, color.blue / 255.0, 1.0);
    CGContextFillRect(oracle->context, CGRectMake(x, (double)FRAME_HEIGHT - y - height, width, height));
}

// Draws `text` in the font of the atlas with its baseline starting at the left edge of the cell
// whose top-left corner is (x, y), cut to the row of that cell.
static void oracle_draw_text(const Oracle *oracle, const GlyphAtlas *atlas, CTFontRef font, String text, Color color,
                             float x, float y) {
    CFStringRef string =
        CFStringCreateWithBytes(kCFAllocatorDefault, text.data, (CFIndex)text.size, kCFStringEncodingUTF8, false);
    const void *keys[] = {kCTFontAttributeName, kCTForegroundColorFromContextAttributeName};
    const void *values[] = {font, kCFBooleanTrue};
    CFDictionaryRef attributes = CFDictionaryCreate(kCFAllocatorDefault, keys, values, 2, &kCFTypeDictionaryKeyCallBacks,
                                                    &kCFTypeDictionaryValueCallBacks);
    CFAttributedStringRef attributed_string = CFAttributedStringCreate(kCFAllocatorDefault, string, attributes);
    CTLineRef line = CTLineCreateWithAttributedString(attributed_string);
    CGContextRef context = oracle->context;
    CGContextSaveGState(context);
    CGContextClipToRect(context,
                        CGRectMake(0.0, (double)FRAME_HEIGHT - y - atlas->cell_height, FRAME_WIDTH, atlas->cell_height));
    CGContextSetRGBFillColor(context, color.red / 255.0, color.green / 255.0, color.blue / 255.0, 1.0);
    CGContextTranslateCTM(context, x, (double)FRAME_HEIGHT - y - atlas->baseline);
    CGContextScaleCTM(context, atlas->scale_factor, atlas->scale_factor);
    CGContextSetTextMatrix(context, CGAffineTransformIdentity);
    CGContextSetTextPosition(context, 0.0, 0.0);
    CTLineDraw(line, context);
    CGContextRestoreGState(context);
    CFRelease(line);
    CFRelease(attributed_string);
    CFRelease(attributes);
    CFRelease(string);
}

struct RowInk {
    uint64_t ink;             // the sum over the pixels of a row, per channel, of the distance from the background
    uint64_t channel_count;   // the channels of pixels that differ from the background
};

static RowInk row_ink(const uint8_t *pixels, uint32_t row_y, uint32_t row_height, Color background) {
    RowInk result = {};
    int32_t background_channels[3] = {background.blue, background.green, background.red};
    for (uint32_t y = row_y; y < row_y + row_height; y += 1) {
        const uint8_t *pixel = pixels + (uint64_t)y * FRAME_WIDTH * 4;
        for (uint32_t x = 0; x < FRAME_WIDTH; x += 1, pixel += 4) {
            for (uint32_t channel = 0; channel < 3; channel += 1) {
                uint64_t distance = (uint64_t)__builtin_abs((int32_t)pixel[channel] - background_channels[channel]);
                result.ink += distance;
                result.channel_count += distance != 0;
            }
        }
    }
    return result;
}

struct WeightResult {
    // The largest of a row: |frame - oracle| / oracle, the same without the rounding of the
    // blenders, and |frame - oracle| per channel with ink.
    double grid_ink_difference;
    double grid_ink_excess;
    double grid_channel_difference;
    double line_ink_difference;
    double line_ink_excess;
    double line_channel_difference;
    int32_t pixel_difference;
};

static bool font_has_style(CTFontRef font, FontStyle style) {
    bool is_bold = style == FontStyle::Bold || style == FontStyle::BoldItalic;
    bool is_italic = style == FontStyle::Italic || style == FontStyle::BoldItalic;
    CTFontSymbolicTraits traits = CTFontGetSymbolicTraits(font);
    CGAffineTransform matrix = CTFontGetMatrix(font);
    return ((traits & kCTFontTraitBold) != 0) == is_bold && ((traits & kCTFontTraitItalic) != 0) == is_italic &&
           matrix.c == 0.0;
}

// One frame with a row for every pair of colors, and the same rows from the oracle.
static void weight_measure(GlyphAtlas *atlas, FontStyle style, const Oracle *grid_oracle, const Oracle *line_oracle,
                           WeightResult results[GROUP_COUNT], String png_path) {
    uint64_t arena_mark = arena.used_size;
    String text = string_literal(ROW_TEXT);
    float text_x = (float)FIRST_CELL * atlas->cell_width;
    CHECK((float)PAIR_COUNT * atlas->cell_height <= (float)FRAME_HEIGHT);
    CHECK(((float)text.size + 2.0f * (float)FIRST_CELL) * atlas->cell_width <= (float)FRAME_WIDTH);
    CTFontRef font = atlas->fonts[(uint32_t)style];

    // The font's own glyphs stand at the left edge of their cell (glyph_atlas.h): the oracle on the
    // grid relies on it.
    CGGlyph glyph = 0;
    UniChar character = 'M';
    CGSize advance = {};
    CTFontGetGlyphsForCharacters(font, &character, &glyph, 1);
    CTFontGetAdvancesForGlyphs(font, kCTFontOrientationHorizontal, &glyph, &advance, 1);
    double advance_difference = advance.width * atlas->scale_factor - atlas->cell_width;
    CHECK(advance_difference >= -0.5 && advance_difference <= 0.5);

    glyph_atlas_begin_frame(atlas, UINT64_MAX);
    draw_list_begin(&list, (float)FRAME_WIDTH, (float)FRAME_HEIGHT);
    oracle_fill(grid_oracle, FRAME_BACKGROUND, 0, 0, (float)FRAME_WIDTH, (float)FRAME_HEIGHT);
    oracle_fill(line_oracle, FRAME_BACKGROUND, 0, 0, (float)FRAME_WIDTH, (float)FRAME_HEIGHT);
    for (uint32_t pair_index = 0; pair_index < PAIR_COUNT; pair_index += 1) {
        ColorPair pair = pairs[pair_index];
        float row_y = (float)pair_index * atlas->cell_height;
        draw_list_add_rectangle(&list, {0, row_y, (float)FRAME_WIDTH, atlas->cell_height}, pair.background);
        uint32_t cell_count = draw_list_add_text(&list, atlas, text_x, row_y, text, style, pair.text, pair.text, UINT32_MAX);
        CHECK(cell_count == text.size);
        oracle_fill(grid_oracle, pair.background, 0, row_y, (float)FRAME_WIDTH, atlas->cell_height);
        oracle_fill(line_oracle, pair.background, 0, row_y, (float)FRAME_WIDTH, atlas->cell_height);
        for (uint64_t index = 0; index < text.size; index += 1) {
            oracle_draw_text(grid_oracle, atlas, font, {text.data + index, 1}, pair.text,
                             text_x + (float)index * atlas->cell_width, row_y);
        }
        oracle_draw_text(line_oracle, atlas, font, text, pair.text, text_x, row_y);
    }
    CHECK(!list.is_truncated && !atlas->is_frame_incomplete && !atlas->is_full);
    platform_render(&list, atlas, FRAME_BACKGROUND);
    if (png_path.size > 0) CHECK(platform_save_frame(png_path));

    uint8_t *frame = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    bool is_read = platform_read_frame(&arena, &frame, &width, &height);
    CHECK(is_read && width == FRAME_WIDTH && height == FRAME_HEIGHT);
    if (!is_read) return;

    uint32_t row_height = (uint32_t)atlas->cell_height;
    for (uint32_t pair_index = 0; pair_index < PAIR_COUNT; pair_index += 1) {
        WeightResult *result = &results[pair_group(pair_index)];
        uint32_t row_y = pair_index * row_height;
        RowInk frame_ink = row_ink(frame, row_y, row_height, pairs[pair_index].background);
        RowInk grid_ink = row_ink(grid_oracle->pixels, row_y, row_height, pairs[pair_index].background);
        RowInk line_ink = row_ink(line_oracle->pixels, row_y, row_height, pairs[pair_index].background);
        CHECK(grid_ink.ink > 0 && line_ink.ink > 0);
        double grid_difference = __builtin_fabs((double)frame_ink.ink - (double)grid_ink.ink);
        double line_difference = __builtin_fabs((double)frame_ink.ink - (double)line_ink.ink);
        double grid_rounding = CHANNEL_ROUNDING_TOLERANCE * (double)grid_ink.channel_count;
        double line_rounding = CHANNEL_ROUNDING_TOLERANCE * (double)line_ink.channel_count;
        result->grid_ink_excess = maximum(result->grid_ink_excess, (grid_difference - grid_rounding) / (double)grid_ink.ink);
        result->line_ink_excess = maximum(result->line_ink_excess, (line_difference - line_rounding) / (double)line_ink.ink);
        result->grid_ink_difference = maximum(result->grid_ink_difference, grid_difference / (double)grid_ink.ink);
        result->grid_channel_difference =
            maximum(result->grid_channel_difference, grid_difference / (double)grid_ink.channel_count);
        result->line_ink_difference = maximum(result->line_ink_difference, line_difference / (double)line_ink.ink);
        result->line_channel_difference =
            maximum(result->line_channel_difference, line_difference / (double)line_ink.channel_count);
        for (uint64_t index = (uint64_t)row_y * FRAME_WIDTH * 4; index < (uint64_t)(row_y + row_height) * FRAME_WIDTH * 4;
             index += 1) {
            if (index % 4 == 3) continue;
            result->pixel_difference = maximum(result->pixel_difference,
                                               __builtin_abs((int32_t)frame[index] - (int32_t)grid_oracle->pixels[index]));
        }
    }
    arena_rewind(&arena, arena_mark);
}

// Text of any color on any background has the weight Core Graphics gives it: on the cell grid
// every pixel is the one Core Graphics draws, within the rounding of the blenders, and the ink of
// a row is that of the row set as one line, within what the overlap of neighbours makes of it.
static void test_weight_matches_core_graphics(String png_directory) {
    constexpr float FONT_SIZES[] = {9.0f, 13.0f, 26.0f};
    constexpr float SCALE_FACTORS[] = {1.0f, 2.0f};
    static const char *const STYLE_NAMES[] = {"regular", "bold", "italic", "bold italic"};
    uint64_t arena_mark = arena.used_size;
    Oracle grid_oracle = oracle_create();
    Oracle line_oracle = oracle_create();
    printf("text weight against Core Graphics, per group of colors: the largest difference of a pixel (of 255), and the\n"
           "largest difference in the ink of a row (and per channel with ink), on the cell grid and against the row as one "
           "line\n");
    for (float font_size : FONT_SIZES) {
        for (float scale_factor : SCALE_FACTORS) {
            GlyphAtlas atlas = {};
            glyph_atlas_create(&atlas, {}, font_size, scale_factor, 1.0f);
            for (uint32_t style_index = 0; style_index < (uint32_t)FontStyle::Count; style_index += 1) {
                if (!font_has_style(atlas.fonts[style_index], (FontStyle)style_index)) {
                    printf("  %2.0f pt x %.0f %-11s: synthesized by the atlas, not compared\n", (double)font_size,
                           (double)scale_factor, STYLE_NAMES[style_index]);
                    continue;
                }
                WeightResult results[GROUP_COUNT] = {};
                uint8_t path_bytes[1024];
                String png_path = {};
                bool is_pictured = png_directory.size > 0 && style_index == 0;
                if (is_pictured) {
                    int32_t size = snprintf((char *)path_bytes, sizeof(path_bytes), "%.*s/weight-%.0fpt-x%.0f.png",
                                            (int32_t)png_directory.size, (const char *)png_directory.data, (double)font_size,
                                            (double)scale_factor);
                    if (size > 0 && (uint64_t)size < sizeof(path_bytes)) png_path = {path_bytes, (uint64_t)size};
                }
                weight_measure(&atlas, (FontStyle)style_index, &grid_oracle, &line_oracle, results, png_path);
                for (uint32_t group = 0; group < GROUP_COUNT; group += 1) {
                    const WeightResult *result = &results[group];
                    printf("  %2.0f pt x %.0f %-11s %-14s: pixel %3d, ink on the grid %5.2f%% (%.3f per channel), as one "
                           "line %5.2f%% (%.3f)\n",
                           (double)font_size, (double)scale_factor, STYLE_NAMES[style_index], GROUP_NAMES[group],
                           result->pixel_difference, result->grid_ink_difference * 100.0, result->grid_channel_difference,
                           result->line_ink_difference * 100.0, result->line_channel_difference);
                    CHECK(result->pixel_difference <= PIXEL_TOLERANCE);
                    CHECK(result->grid_ink_excess <= GRID_INK_TOLERANCE);
                    CHECK(result->line_ink_excess <= LINE_INK_TOLERANCE);
                    // Between black and white the rounding does not show.
                    if (group < 2) CHECK(result->grid_ink_difference <= GRID_INK_TOLERANCE);
                    if (group < 2) CHECK(result->line_ink_difference <= LINE_INK_TOLERANCE);
                }
            }
            glyph_atlas_destroy(&atlas);
        }
    }
    CGContextRelease(grid_oracle.context);
    CGContextRelease(line_oracle.context);
    arena_rewind(&arena, arena_mark);
}

// With a directory as its argument, also writes the regular frame of every size as a PNG file there.
int main(int argument_count, char **arguments) {
    arena = arena_create(1ull << 28);
    draw_list_create(&list);
    pairs_fill();
    PlatformOptions options = {};
    options.is_headless = true;
    options.headless_width = FRAME_WIDTH;
    options.headless_height = FRAME_HEIGHT;
    options.headless_scale_factor = 2.0f;
    CHECK(platform_create(&options));

    test_weight_matches_core_graphics(argument_count > 1 ? string_from_c_string(arguments[1]) : String{});

    platform_destroy();
    draw_list_destroy(&list);
    arena_destroy(&arena);
    return test_finish("platform_text_weight");
}
