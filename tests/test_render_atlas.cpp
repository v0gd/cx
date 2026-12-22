#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <CoreText/CoreText.h>
#include <cstdio>
#include <mach/mach.h>
#include <math.h>

#include "base/string.h"
#include "render/glyph_atlas.h"
#include "test.h"
#include "text/unicode.h"
#include "text/utf8.h"

constexpr float TEST_FONT_SIZE = 13.0f;
constexpr uint32_t STYLE_COUNT = (uint32_t)FontStyle::Count;

static uint32_t random_below(uint64_t *state, uint32_t limit) {
    return (uint32_t)(random_next(state) % limit);
}

// The UTF-8 form of a code point in `bytes`, which has room for 4.
static String text_of_code_point(uint32_t code_point, uint8_t *bytes) {
    return {bytes, utf8_encode(code_point, bytes, 4)};
}

// A copy in a block of its own, so that under Guard Malloc a read past the text faults.
static String text_in_block(Arena *arena, String text) {
    uint8_t *bytes = arena_allocate(arena, maximum<uint64_t>(text.size, 1), 1);
    ASSERT(bytes != nullptr);
    if (text.size > 0) memcpy(bytes, text.data, text.size);
    return {bytes, text.size};
}

static const AtlasTexture *glyph_texture(const GlyphAtlas *atlas, AtlasGlyph glyph) {
    return glyph.is_color ? &atlas->color : &atlas->coverage;
}

static const uint8_t *glyph_texel(const GlyphAtlas *atlas, AtlasGlyph glyph, uint32_t column, uint32_t row) {
    const AtlasTexture *texture = glyph_texture(atlas, glyph);
    return texture->pixels +
           ((uint64_t)(glyph.atlas_y + row) * texture->width + glyph.atlas_x + column) * texture->texel_size;
}

// How much of the pixel the glyph covers: the coverage, or the alpha of a color texel.
static uint8_t glyph_alpha(const GlyphAtlas *atlas, AtlasGlyph glyph, uint32_t column, uint32_t row) {
    const uint8_t *texel = glyph_texel(atlas, glyph, column, row);
    return glyph.is_color ? texel[3] : texel[0];
}

static uint64_t glyph_ink_sum(const GlyphAtlas *atlas, AtlasGlyph glyph) {
    uint64_t sum = 0;
    for (uint32_t row = 0; row < glyph.height; row += 1) {
        for (uint32_t column = 0; column < glyph.width; column += 1) sum += glyph_alpha(atlas, glyph, column, row);
    }
    return sum;
}

static bool glyph_has_no_ink(AtlasGlyph glyph) {
    return glyph.width == 0 && glyph.height == 0 && glyph.atlas_x == 0 && glyph.atlas_y == 0 && glyph.offset_x == 0 &&
           glyph.offset_y == 0 && !glyph.is_color;
}

// What the header promises of every glyph: no ink at all, or an image inside its texture whose
// bounding box is tight, lies in the row and reaches at most one cell beside the cluster's cells.
static bool glyph_is_valid(const GlyphAtlas *atlas, AtlasGlyph glyph, uint32_t cell_count) {
    if (glyph.width == 0 || glyph.height == 0) return glyph_has_no_ink(glyph);
    if (glyph.is_left_out) return false;
    int32_t cell_width = (int32_t)atlas->cell_width;
    int32_t cell_height = (int32_t)atlas->cell_height;
    const AtlasTexture *texture = glyph_texture(atlas, glyph);
    bool is_inside =
        glyph.offset_x >= -cell_width && glyph.offset_x + glyph.width <= ((int32_t)cell_count + 1) * cell_width &&
        glyph.offset_y >= 0 && glyph.offset_y + glyph.height <= cell_height &&
        (uint32_t)glyph.atlas_x + glyph.width <= texture->width && (uint32_t)glyph.atlas_y + glyph.height <= texture->height;
    if (!is_inside) return false;

    bool has_top = false;
    bool has_bottom = false;
    bool has_left = false;
    bool has_right = false;
    for (uint32_t column = 0; column < glyph.width; column += 1) {
        has_top = has_top || glyph_alpha(atlas, glyph, column, 0) != 0;
        has_bottom = has_bottom || glyph_alpha(atlas, glyph, column, glyph.height - 1u) != 0;
    }
    for (uint32_t row = 0; row < glyph.height; row += 1) {
        has_left = has_left || glyph_alpha(atlas, glyph, 0, row) != 0;
        has_right = has_right || glyph_alpha(atlas, glyph, glyph.width - 1u, row) != 0;
    }
    bool is_premultiplied = true;
    if (glyph.is_color) {
        for (uint32_t row = 0; row < glyph.height; row += 1) {
            for (uint32_t column = 0; column < glyph.width; column += 1) {
                const uint8_t *texel = glyph_texel(atlas, glyph, column, row);
                if (texel[0] > texel[3] || texel[1] > texel[3] || texel[2] > texel[3]) is_premultiplied = false;
            }
        }
    }
    return has_top && has_bottom && has_left && has_right && is_premultiplied;
}

// A value that two glyphs, of one atlas or of two, share exactly when they show the same image at
// the same place of their cells.
static uint64_t glyph_image_hash(const GlyphAtlas *atlas, AtlasGlyph glyph) {
    uint64_t hash = hash_uint64((uint64_t)glyph.width | (uint64_t)glyph.height << 16 |
                                (uint64_t)(uint16_t)glyph.offset_x << 32 | (uint64_t)(uint16_t)glyph.offset_y << 48);
    hash = hash_uint64(hash ^ (glyph.is_color ? 1u : 0u) ^ (glyph.is_left_out ? 2u : 0u));
    uint64_t row_size = (uint64_t)glyph.width * glyph_texture(atlas, glyph)->texel_size;
    for (uint32_t row = 0; row < glyph.height; row += 1) {
        hash = hash_uint64(hash ^ hash_bytes(glyph_texel(atlas, glyph, 0, row), row_size));
    }
    return hash;
}

// The image hash that an atlas which holds nothing else gives a cluster.
static uint64_t fresh_glyph_image_hash(float font_size, float scale_factor, String text, uint32_t cell_count,
                                       FontStyle style) {
    GlyphAtlas atlas = {};
    glyph_atlas_create(&atlas, {}, font_size, scale_factor, 1.0f);
    AtlasGlyph glyph = glyph_atlas_get(&atlas, text, cell_count, style);
    uint64_t hash = glyph_image_hash(&atlas, glyph);
    glyph_atlas_destroy(&atlas);
    return hash;
}

static bool glyphs_are_equal(AtlasGlyph a, AtlasGlyph b) {
    return a.atlas_x == b.atlas_x && a.atlas_y == b.atlas_y && a.width == b.width && a.height == b.height &&
           a.offset_x == b.offset_x && a.offset_y == b.offset_y && a.is_color == b.is_color &&
           a.is_left_out == b.is_left_out;
}

static bool texture_changed_is_empty(const AtlasTexture *texture) {
    return texture->changed_start_x == texture->changed_end_x && texture->changed_start_y == texture->changed_end_y;
}

static bool texture_is_valid(const AtlasTexture *texture) {
    bool has_valid_height = false;
    for (uint32_t height = GLYPH_ATLAS_HEIGHT_MINIMUM; height <= texture->height_limit; height *= 2) {
        if (texture->height == height) has_valid_height = true;
    }
    return has_valid_height && texture->shelf_x <= texture->width &&
           texture->shelf_y + texture->shelf_height <= texture->height &&
           texture->changed_start_x <= texture->changed_end_x && texture->changed_end_x <= texture->width &&
           texture->changed_start_y <= texture->changed_end_y && texture->changed_end_y <= texture->height;
}

// The copy of a texture that a renderer keeps, updated the way AtlasTexture tells it to.
struct RendererTexture {
    uint8_t *pixels;
    uint64_t reserved_size;
    uint32_t height;   // 0 before the first copy
};

static RendererTexture renderer_texture_create(const AtlasTexture *texture) {
    RendererTexture renderer = {};
    renderer.reserved_size = (uint64_t)texture->width * texture->height_limit * texture->texel_size;
    renderer.pixels = memory_reserve(renderer.reserved_size);
    return renderer;
}

static void renderer_texture_destroy(RendererTexture *renderer) {
    memory_release(renderer->pixels, renderer->reserved_size);
    *renderer = {};
}

static void renderer_texture_copy(RendererTexture *renderer, AtlasTexture *texture) {
    uint64_t row_size = (uint64_t)texture->width * texture->texel_size;
    if (renderer->height != texture->height) {
        memcpy(renderer->pixels, texture->pixels, row_size * texture->height);
        renderer->height = texture->height;
    } else {
        for (uint32_t row = texture->changed_start_y; row < texture->changed_end_y; row += 1) {
            uint64_t offset = row * row_size + (uint64_t)texture->changed_start_x * texture->texel_size;
            memcpy(renderer->pixels + offset, texture->pixels + offset,
                   (uint64_t)(texture->changed_end_x - texture->changed_start_x) * texture->texel_size);
        }
    }
    texture->changed_start_x = 0;
    texture->changed_start_y = 0;
    texture->changed_end_x = 0;
    texture->changed_end_y = 0;
}

static bool renderer_texture_matches(const RendererTexture *renderer, const AtlasTexture *texture) {
    if (renderer->height != texture->height) return false;
    return memcmp(renderer->pixels, texture->pixels, (uint64_t)texture->width * texture->texel_size * texture->height) == 0;
}

// The system monospaced font as Core Text gives it, asked here without the atlas.
static CTFontRef system_font_create(float font_size) {
    return CTFontCreateUIFontForLanguage(kCTFontUIFontUserFixedPitch, font_size, nullptr);
}

static double font_advance(CTFontRef font, UniChar character) {
    CGGlyph glyph = 0;
    CGSize advance = {};
    CTFontGetGlyphsForCharacters(font, &character, &glyph, 1);
    CTFontGetAdvancesForGlyphs(font, kCTFontOrientationHorizontal, &glyph, &advance, 1);
    return advance.width;
}

// Whether a family of this name is installed, asked another way than the atlas asks.
static bool family_is_installed(const char *family) {
    CFStringRef name = CFStringCreateWithCString(kCFAllocatorDefault, family, kCFStringEncodingUTF8);
    CTFontRef font = CTFontCreateWithName(name, 12.0, nullptr);
    CFStringRef found_name = CTFontCopyFamilyName(font);
    bool is_installed = CFStringCompare(name, found_name, 0) == kCFCompareEqualTo;
    CFRelease(found_name);
    CFRelease(font);
    CFRelease(name);
    return is_installed;
}

static uint64_t process_physical_memory() {
    task_vm_info_data_t memory_information = {};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&memory_information, &count) != KERN_SUCCESS) return 0;
    return memory_information.phys_footprint;
}

struct TestCluster {
    const char *text;
    uint32_t cell_count;
};

static const TestCluster TEST_CLUSTERS[] = {
    {"g", 1},
    {"W", 2},
    {"\xC3\xA9", 1},                                                              // e with acute
    {"e\xCC\x81", 1},                                                             // e, combining acute
    {"a\xCC\xA3\xCC\x8A", 1},                                                     // a, dot below, ring above
    {"Z\xCC\xA4\xCD\xA4", 1},                                                     // marks that need a fallback font
    {"\xE2\x82\xAC", 1},                                                          // euro sign
    {"\xE2\x94\xBC", 1},                                                          // box drawing cross
    {"\xE2\x96\x88", 1},                                                          // full block
    {"\xE2\x86\x92", 1},                                                          // arrow
    {"\xE4\xB8\xAD", 2},                                                          // CJK ideograph
    {"\xE9\xBE\x98", 2},                                                          // a dense CJK ideograph
    {"\xED\x95\x9C", 2},                                                          // Hangul syllable
    {"\xE3\x81\x82", 2},                                                          // Hiragana
    {"\xEF\xBC\xA1", 2},                                                          // fullwidth A
    {"\xF0\x9F\x98\x80", 2},                                                      // grinning face
    {"\xF0\x9F\x87\xA9\xF0\x9F\x87\xAA", 2},                                      // flag
    {"\xF0\x9F\x91\x8D\xF0\x9F\x8F\xBD", 2},                                      // thumbs up with a skin tone
    {"\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA7", 2},   // family joined by ZWJ
    {"1\xEF\xB8\x8F\xE2\x83\xA3", 2},                                             // keycap
    {"\xE2\x9D\xA4\xEF\xB8\x8F", 2},                                              // heart with emoji presentation
    {"\xE2\x9D\xA4", 1},                                                          // heart without it
    {"\xEF\xB7\xBD", 1},                                                          // a ligature far wider than a cell
    {"\xE0\xA4\x95\xE0\xA5\x8D\xE0\xA4\xB7\xE0\xA4\xBF", 1},                      // Devanagari conjunct
    {"\xD8\xB3\xD9\x84\xD8\xA7\xD9\x85", 2},                                      // Arabic letters
    {"\xF0\x9F\x98\x80", 1},                                                      // an emoji squeezed into one cell
    {"\xF0\xA0\x80\x80", 2},                                                      // CJK extension B
    {"\xEF\xBF\xBD", 1},                                                          // replacement character
    {"\xEE\x80\x80", 1},                                                          // private use
    {"\xFF", 1},                                                                  // not UTF-8
};
constexpr uint32_t TEST_CLUSTER_COUNT = sizeof(TEST_CLUSTERS) / sizeof(TEST_CLUSTERS[0]);

static void test_metrics() {
    GlyphAtlas previous = {};
    for (uint32_t scale = 1; scale <= 3; scale += 1) {
        GlyphAtlas atlas = {};
        glyph_atlas_create(&atlas, {}, TEST_FONT_SIZE, (float)scale, 1.0f);
        CHECK(!atlas.is_fallback_font);
        CHECK(atlas.font_size == TEST_FONT_SIZE && atlas.scale_factor == (float)scale);

        // The cell is as wide as the advance of an ordinary glyph, rounded to whole pixels.
        CTFontRef font = system_font_create(TEST_FONT_SIZE);
        double advance = font_advance(font, 'M');
        CHECK(advance > 0.0 && font_advance(font, 'i') == advance && font_advance(font, '0') == advance);
        CHECK(atlas.cell_width == (float)floor(advance * scale + 0.5));
        double line_height = CTFontGetAscent(font) + CTFontGetDescent(font) + CTFontGetLeading(font);
        CHECK(atlas.cell_height == (float)floor(line_height * scale + 0.5));
        CFRelease(font);

        float metrics[5] = {atlas.cell_width, atlas.cell_height, atlas.baseline, atlas.underline_offset,
                            atlas.stroke_thickness};
        for (uint32_t index = 0; index < 5; index += 1) {
            CHECK(metrics[index] == floorf(metrics[index]) && metrics[index] >= 1.0f);
        }
        CHECK(atlas.baseline < atlas.cell_height);
        CHECK(atlas.underline_offset >= atlas.baseline &&
              atlas.underline_offset + atlas.stroke_thickness <= atlas.cell_height);
        CHECK(atlas.stroke_thickness >= (float)scale && atlas.stroke_thickness <= 2.0f * (float)scale);

        // The baseline is where the letters stand: a flat letter ends on it, a descender passes it.
        AtlasGlyph flat = glyph_atlas_get(&atlas, string_literal("H"), 1, FontStyle::Regular);
        AtlasGlyph descender = glyph_atlas_get(&atlas, string_literal("g"), 1, FontStyle::Regular);
        float flat_bottom = (float)(flat.offset_y + flat.height);
        CHECK(flat.width > 0 && flat_bottom >= atlas.baseline && flat_bottom <= atlas.baseline + 1.0f);
        CHECK((float)(descender.offset_y + descender.height) >= atlas.baseline + (float)scale);
        // A capital letter is most of the ascent, so its top is the first quarter of the row.
        CHECK(flat.offset_y >= 1 && (float)flat.offset_y < atlas.cell_height / 3.0f);

        // The metrics never change.
        for (uint32_t index = 0; index < TEST_CLUSTER_COUNT; index += 1) {
            glyph_atlas_get(&atlas, string_from_c_string(TEST_CLUSTERS[index].text), TEST_CLUSTERS[index].cell_count,
                            FontStyle::Bold);
        }
        glyph_atlas_begin_frame(&atlas, UINT64_MAX);
        CHECK(metrics[0] == atlas.cell_width && metrics[1] == atlas.cell_height && metrics[2] == atlas.baseline &&
              metrics[3] == atlas.underline_offset && metrics[4] == atlas.stroke_thickness);

        if (scale > 1) {
            float ratio = (float)scale / (float)(scale - 1);
            CHECK(fabsf(atlas.cell_width - previous.cell_width * ratio) <= 1.0f);
            CHECK(fabsf(atlas.cell_height - previous.cell_height * ratio) <= 1.0f);
            CHECK(fabsf(atlas.baseline - previous.baseline * ratio) <= 1.5f);
        }
        previous = atlas;
        glyph_atlas_destroy(&atlas);
        CHECK(atlas.coverage.pixels == nullptr && atlas.color.pixels == nullptr && atlas.bitmap_pixels == nullptr &&
              atlas.bitmap_context == nullptr && atlas.fonts[0] == nullptr && atlas.clusters.items == nullptr &&
              atlas.cell_width == 0.0f);
    }

    // The row height factor adds its space half above and half below the letters.
    GlyphAtlas tight = {};
    GlyphAtlas loose = {};
    glyph_atlas_create(&tight, {}, TEST_FONT_SIZE, 2.0f, 1.0f);
    glyph_atlas_create(&loose, {}, TEST_FONT_SIZE, 2.0f, 1.5f);
    CHECK(loose.cell_width == tight.cell_width && loose.stroke_thickness == tight.stroke_thickness);
    CHECK(fabsf(loose.cell_height - tight.cell_height * 1.5f) <= 1.0f);
    float added = loose.cell_height - tight.cell_height;
    CHECK(fabsf(loose.baseline - tight.baseline - added / 2.0f) <= 1.0f);
    CHECK(loose.underline_offset - loose.baseline == tight.underline_offset - tight.baseline);
    AtlasGlyph tight_glyph = glyph_atlas_get(&tight, string_literal("H"), 1, FontStyle::Regular);
    AtlasGlyph loose_glyph = glyph_atlas_get(&loose, string_literal("H"), 1, FontStyle::Regular);
    CHECK(glyph_is_valid(&loose, loose_glyph, 1) && loose_glyph.width == tight_glyph.width &&
          loose_glyph.height == tight_glyph.height);
    CHECK((float)loose_glyph.offset_y - (float)tight_glyph.offset_y == loose.baseline - tight.baseline);
    glyph_atlas_destroy(&tight);
    glyph_atlas_destroy(&loose);
}

static void test_ink_inside_allowed_area() {
    Arena arena = arena_create(1 << 20);
    for (uint32_t scale = 1; scale <= 3; scale += 1) {
        GlyphAtlas atlas = {};
        glyph_atlas_create(&atlas, {}, TEST_FONT_SIZE, (float)scale, scale == 2 ? 1.0f : 1.2f);
        for (uint32_t style_index = 0; style_index < STYLE_COUNT; style_index += 1) {
            FontStyle style = (FontStyle)style_index;
            bool is_valid = true;
            uint32_t ink_count = 0;
            for (uint8_t byte = 0x21; byte < 0x7F; byte += 1) {
                AtlasGlyph glyph = glyph_atlas_get(&atlas, text_in_block(&arena, {&byte, 1}), 1, style);
                is_valid = is_valid && glyph_is_valid(&atlas, glyph, 1) && !glyph.is_color;
                if (glyph.width > 0) ink_count += 1;
            }
            CHECK(is_valid);
            // Every printable ASCII character but the space leaves a mark.
            CHECK(ink_count == 94);
            for (uint32_t index = 0; index < TEST_CLUSTER_COUNT; index += 1) {
                String text = text_in_block(&arena, string_from_c_string(TEST_CLUSTERS[index].text));
                // In its own cells and in the other count, where it is squeezed or has room to spare.
                for (uint32_t cell_count = 1; cell_count <= 2; cell_count += 1) {
                    AtlasGlyph glyph = glyph_atlas_get(&atlas, text, cell_count, style);
                    bool is_cluster_valid = glyph_is_valid(&atlas, glyph, cell_count) && glyph.width > 0;
                    CHECK(is_cluster_valid);
                    if (!is_cluster_valid) {
                        printf("test_ink_inside_allowed_area: cluster %u, %u cells, style %u, scale %u\n", index, cell_count,
                               style_index, scale);
                    }
                }
            }
            arena_rewind(&arena, 0);
        }
        CHECK(!atlas.is_full && !atlas.is_frame_incomplete && texture_is_valid(&atlas.coverage) &&
              texture_is_valid(&atlas.color));
        glyph_atlas_destroy(&atlas);
    }
    arena_destroy(&arena);
}

static void test_space_has_no_ink() {
    static const char *const INKLESS_TEXTS[] = {
        " ", "\t", "\n", "\r", "\x01", "\x1F", "\xC2\xA0", "\xE2\x80\x83", "\xE2\x80\x8B", "\xE3\x80\x80", "  ", " \t ",
    };
    GlyphAtlas atlas = {};
    glyph_atlas_create(&atlas, {}, TEST_FONT_SIZE, 2.0f, 1.0f);
    for (uint32_t style_index = 0; style_index < STYLE_COUNT; style_index += 1) {
        for (uint32_t index = 0; index < sizeof(INKLESS_TEXTS) / sizeof(INKLESS_TEXTS[0]); index += 1) {
            for (uint32_t cell_count = 1; cell_count <= 2; cell_count += 1) {
                AtlasGlyph glyph =
                    glyph_atlas_get(&atlas, string_from_c_string(INKLESS_TEXTS[index]), cell_count, (FontStyle)style_index);
                CHECK(glyph_has_no_ink(glyph) && !glyph.is_left_out);
            }
        }
        uint8_t zero_byte = 0;
        CHECK(glyph_has_no_ink(glyph_atlas_get(&atlas, {&zero_byte, 1}, 1, (FontStyle)style_index)));
    }
    // A glyph without ink is a glyph the atlas holds, and takes no texels.
    CHECK(atlas.glyph_count > 0 && atlas.used_glyph_count == atlas.glyph_count);
    CHECK(atlas.coverage.shelf_x == 0 && atlas.coverage.shelf_height == 0 && atlas.color.shelf_x == 0);
    CHECK(!atlas.is_full && !atlas.is_frame_incomplete);
    glyph_atlas_destroy(&atlas);
}

static void test_ink_widths() {
    for (uint32_t scale = 1; scale <= 3; scale += 1) {
        GlyphAtlas atlas = {};
        glyph_atlas_create(&atlas, {}, TEST_FONT_SIZE, (float)scale, 1.0f);
        int32_t cell_width = (int32_t)atlas.cell_width;
        AtlasGlyph wide = glyph_atlas_get(&atlas, string_literal("M"), 1, FontStyle::Regular);
        AtlasGlyph narrow = glyph_atlas_get(&atlas, string_literal("i"), 1, FontStyle::Regular);
        AtlasGlyph period = glyph_atlas_get(&atlas, string_literal("."), 1, FontStyle::Regular);
        CHECK(glyph_is_valid(&atlas, wide, 1) && glyph_is_valid(&atlas, narrow, 1) && glyph_is_valid(&atlas, period, 1));
        CHECK(wide.width > narrow.width && narrow.width > period.width && period.width > 0);
        // Both occupy one cell: their ink stays in it, give or take the pixel that smoothing adds.
        CHECK(wide.offset_x >= -1 && wide.offset_x + wide.width <= cell_width + 1);
        CHECK(narrow.offset_x >= 0 && narrow.offset_x + narrow.width <= cell_width);
        CHECK(wide.width >= cell_width * 3 / 4);
        // Each is centered on its advance, so the centers of their ink are close.
        CHECK(abs((2 * wide.offset_x + wide.width) - (2 * narrow.offset_x + narrow.width)) <= 2 * (int32_t)scale + 1);
        CHECK(wide.height > period.height * 2 && period.offset_y > wide.offset_y);
        CHECK(glyph_ink_sum(&atlas, wide) > glyph_ink_sum(&atlas, narrow) &&
              glyph_ink_sum(&atlas, narrow) > glyph_ink_sum(&atlas, period));
        // Stems are solid: text is not washed out.
        uint8_t strongest = 0;
        for (uint32_t row = 0; row < narrow.height; row += 1) {
            for (uint32_t column = 0; column < narrow.width; column += 1) {
                strongest = maximum(strongest, glyph_alpha(&atlas, narrow, column, row));
            }
        }
        CHECK(strongest >= 240);
        glyph_atlas_destroy(&atlas);
    }
}

// The horizontal center of the ink in rows [start_row, end_row) of a glyph, in pixels from the left
// edge of its first cell.
static double glyph_ink_center(const GlyphAtlas *atlas, AtlasGlyph glyph, uint32_t start_row, uint32_t end_row) {
    double weighted_sum = 0.0;
    double sum = 0.0;
    for (uint32_t row = start_row; row < end_row; row += 1) {
        for (uint32_t column = 0; column < glyph.width; column += 1) {
            double alpha = glyph_alpha(atlas, glyph, column, row);
            weighted_sum += alpha * ((double)column + 0.5 + glyph.offset_x);
            sum += alpha;
        }
    }
    return sum > 0.0 ? weighted_sum / sum : 0.0;
}

// How far the ink of the upper third of a glyph lies to the right of the ink of its lower third.
static double glyph_lean(const GlyphAtlas *atlas, AtlasGlyph glyph) {
    uint32_t third = glyph.height / 3u;
    return glyph_ink_center(atlas, glyph, 0, third) - glyph_ink_center(atlas, glyph, glyph.height - third, glyph.height);
}

// Whether the four styles of a few letters differ, the bold ones have more ink, and the italic
// ones lean to the right while the upright ones stand straight.
static void atlas_check_styles(GlyphAtlas *atlas) {
    // Letters whose bold and italic forms differ from the regular one in every font of the test:
    // Menlo, for one, draws the same '#' and '|' upright and italic.
    static const char *const LETTERS[] = {"M", "a", "g", "8", "H", "I"};
    constexpr uint32_t SYMMETRIC_LETTER_FIRST = 4;
    for (uint32_t letter = 0; letter < sizeof(LETTERS) / sizeof(LETTERS[0]); letter += 1) {
        AtlasGlyph glyphs[STYLE_COUNT];
        uint64_t hashes[STYLE_COUNT];
        uint64_t ink_sums[STYLE_COUNT];
        for (uint32_t style_index = 0; style_index < STYLE_COUNT; style_index += 1) {
            glyphs[style_index] = glyph_atlas_get(atlas, string_from_c_string(LETTERS[letter]), 1, (FontStyle)style_index);
            CHECK(glyph_is_valid(atlas, glyphs[style_index], 1) && glyphs[style_index].width > 0);
            hashes[style_index] = glyph_image_hash(atlas, glyphs[style_index]);
            ink_sums[style_index] = glyph_ink_sum(atlas, glyphs[style_index]);
            for (uint32_t other = 0; other < style_index; other += 1) CHECK(hashes[other] != hashes[style_index]);
        }
        uint64_t regular = ink_sums[(uint32_t)FontStyle::Regular];
        uint64_t bold = ink_sums[(uint32_t)FontStyle::Bold];
        uint64_t italic = ink_sums[(uint32_t)FontStyle::Italic];
        uint64_t bold_italic = ink_sums[(uint32_t)FontStyle::BoldItalic];
        CHECK(bold * 10 > regular * 11 && bold_italic * 10 > italic * 11);
        CHECK(bold < regular * 3 && bold_italic < italic * 3);
        CHECK(italic * 10 > regular * 7 && italic * 10 < regular * 14);
        if (letter < SYMMETRIC_LETTER_FIRST) continue;
        // An italic leans by about a fifth of its height; between the thirds that is 0.13 of it.
        for (uint32_t pair = 0; pair < 2; pair += 1) {
            AtlasGlyph upright_glyph = glyphs[pair == 0 ? (uint32_t)FontStyle::Regular : (uint32_t)FontStyle::Bold];
            AtlasGlyph italic_glyph = glyphs[pair == 0 ? (uint32_t)FontStyle::Italic : (uint32_t)FontStyle::BoldItalic];
            CHECK(fabs(glyph_lean(atlas, upright_glyph)) < 0.25);
            CHECK(glyph_lean(atlas, italic_glyph) > 0.08 * italic_glyph.height);
            CHECK(glyph_lean(atlas, italic_glyph) < 0.25 * italic_glyph.height);
        }
    }
}

static void test_styles_differ() {
    // Menlo and Courier have all four fonts, Monaco only the regular one, PT Mono no italic: what
    // the family lacks is synthesized and must show just the same.
    static const char *const FAMILIES[] = {"", "Menlo", "Courier", "Monaco", "PT Mono", "Andale Mono"};
    for (uint32_t family_index = 0; family_index < sizeof(FAMILIES) / sizeof(FAMILIES[0]); family_index += 1) {
        const char *family = FAMILIES[family_index];
        if (family[0] != 0 && !family_is_installed(family)) {
            printf("test_styles_differ: the family %s is not installed and was not tested\n", family);
            continue;
        }
        for (uint32_t scale = 1; scale <= 2; scale += 1) {
            GlyphAtlas atlas = {};
            glyph_atlas_create(&atlas, string_from_c_string(family), 14.0f, (float)scale, 1.0f);
            CHECK(!atlas.is_fallback_font);
            uint64_t failure_count = test_failure_count;
            atlas_check_styles(&atlas);
            if (test_failure_count != failure_count) printf("test_styles_differ: family %s, scale %u\n", family, scale);
            glyph_atlas_destroy(&atlas);
        }
    }
}

// The number of different colors among the texels of a glyph that are fully opaque.
static uint32_t glyph_color_count(const GlyphAtlas *atlas, AtlasGlyph glyph, Arena *arena) {
    uint64_t arena_mark = arena->used_size;
    uint32_t *colors = arena_allocate_array<uint32_t>(arena, (uint64_t)glyph.width * glyph.height + 1);
    uint32_t color_count = 0;
    for (uint32_t row = 0; row < glyph.height; row += 1) {
        for (uint32_t column = 0; column < glyph.width; column += 1) {
            const uint8_t *texel = glyph_texel(atlas, glyph, column, row);
            if (texel[3] != 255) continue;
            uint32_t color = (uint32_t)texel[0] | (uint32_t)texel[1] << 8 | (uint32_t)texel[2] << 16;
            bool is_known = false;
            for (uint32_t index = 0; index < color_count && !is_known; index += 1) is_known = colors[index] == color;
            if (!is_known) {
                colors[color_count] = color;
                color_count += 1;
            }
        }
    }
    arena_rewind(arena, arena_mark);
    return color_count;
}

static void test_wide_clusters() {
    Arena arena = arena_create(16 << 20);
    for (uint32_t scale = 1; scale <= 3; scale += 1) {
        GlyphAtlas atlas = {};
        glyph_atlas_create(&atlas, {}, TEST_FONT_SIZE, (float)scale, 1.0f);
        int32_t cell_width = (int32_t)atlas.cell_width;

        // A CJK ideograph gets two cells, uses more than one of them and fits them.
        AtlasGlyph ideograph = glyph_atlas_get(&atlas, string_literal("\xE9\xBE\x98"), 2, FontStyle::Regular);
        CHECK(glyph_is_valid(&atlas, ideograph, 2) && !ideograph.is_color);
        CHECK(ideograph.width > cell_width && ideograph.offset_x >= -1 &&
              ideograph.offset_x + ideograph.width <= 2 * cell_width + 1);
        // It is centered in its two cells.
        CHECK(abs(2 * ideograph.offset_x + ideograph.width - 2 * cell_width) <= 2 * (int32_t)scale + 1);
        CHECK(atlas.color.shelf_x == 0);

        // An emoji gets two cells too, fits them and keeps its own colors.
        uint32_t coverage_shelf_x = atlas.coverage.shelf_x;
        AtlasGlyph emoji = glyph_atlas_get(&atlas, string_literal("\xF0\x9F\x98\x80"), 2, FontStyle::Regular);
        CHECK(glyph_is_valid(&atlas, emoji, 2) && emoji.is_color);
        CHECK(emoji.width > cell_width && emoji.offset_x >= -1 && emoji.offset_x + emoji.width <= 2 * cell_width + 1);
        CHECK(glyph_color_count(&atlas, emoji, &arena) >= 8);
        CHECK(atlas.color.shelf_x == emoji.width && atlas.coverage.shelf_x == coverage_shelf_x);
        // Round, so its corners are empty and its middle is solid.
        CHECK(glyph_alpha(&atlas, emoji, 0, 0) == 0 && glyph_alpha(&atlas, emoji, emoji.width - 1u, emoji.height - 1u) == 0);
        CHECK(glyph_alpha(&atlas, emoji, emoji.width / 2u, emoji.height / 2u) == 255);

        // Every style of an emoji is the same picture.
        uint64_t emoji_hash = glyph_image_hash(&atlas, emoji);
        for (uint32_t style_index = 1; style_index < STYLE_COUNT; style_index += 1) {
            AtlasGlyph styled = glyph_atlas_get(&atlas, string_literal("\xF0\x9F\x98\x80"), 2, (FontStyle)style_index);
            CHECK(styled.is_color && glyph_is_valid(&atlas, styled, 2));
            CHECK(style_index == (uint32_t)FontStyle::Bold ? glyph_image_hash(&atlas, styled) == emoji_hash
                                                           : styled.width > 0);
        }
        // A heart is text until U+FE0F asks for the emoji.
        AtlasGlyph text_heart = glyph_atlas_get(&atlas, string_literal("\xE2\x9D\xA4"), 1, FontStyle::Regular);
        AtlasGlyph emoji_heart = glyph_atlas_get(&atlas, string_literal("\xE2\x9D\xA4\xEF\xB8\x8F"), 2, FontStyle::Regular);
        CHECK(text_heart.width > 0 && !text_heart.is_color && emoji_heart.is_color);
        CHECK(glyph_is_valid(&atlas, text_heart, 1) && glyph_is_valid(&atlas, emoji_heart, 2));
        glyph_atlas_destroy(&atlas);
    }
    arena_destroy(&arena);
}

static void test_combining_marks() {
    GlyphAtlas atlas = {};
    glyph_atlas_create(&atlas, {}, TEST_FONT_SIZE, 2.0f, 1.0f);
    AtlasGlyph letter = glyph_atlas_get(&atlas, string_literal("e"), 1, FontStyle::Regular);
    AtlasGlyph accented = glyph_atlas_get(&atlas, string_literal("e\xCC\x81"), 1, FontStyle::Regular);
    AtlasGlyph dotted = glyph_atlas_get(&atlas, string_literal("e\xCC\xA3"), 1, FontStyle::Regular);
    CHECK(glyph_is_valid(&atlas, letter, 1) && glyph_is_valid(&atlas, accented, 1) && glyph_is_valid(&atlas, dotted, 1));
    CHECK(glyph_image_hash(&atlas, letter) != glyph_image_hash(&atlas, accented));
    CHECK(glyph_image_hash(&atlas, letter) != glyph_image_hash(&atlas, dotted));
    // The accent stands above the letter, the dot below it, and neither moves the letter.
    CHECK(accented.offset_y + 2 < letter.offset_y && accented.offset_y + accented.height == letter.offset_y + letter.height);
    CHECK(dotted.offset_y == letter.offset_y && dotted.offset_y + dotted.height > letter.offset_y + letter.height + 2);
    CHECK(glyph_ink_sum(&atlas, accented) > glyph_ink_sum(&atlas, letter));
    CHECK(glyph_ink_sum(&atlas, dotted) > glyph_ink_sum(&atlas, letter));

    // Marks stacked beyond the row are cut off at the row, never drawn into the next one.
    uint8_t stacked[CLUSTER_SIZE_LIMIT];
    stacked[0] = 'a';
    for (uint32_t offset = 1; offset + 1 < CLUSTER_SIZE_LIMIT; offset += 2) {
        stacked[offset] = 0xCC;
        stacked[offset + 1] = 0x81;
    }
    AtlasGlyph tower = glyph_atlas_get(&atlas, {stacked, CLUSTER_SIZE_LIMIT - 1}, 1, FontStyle::Regular);
    CHECK(glyph_is_valid(&atlas, tower, 1) && tower.width > 0 && tower.offset_y == 0);
    CHECK(tower.offset_y + tower.height == letter.offset_y + letter.height);
    glyph_atlas_destroy(&atlas);
}

static void test_fitting() {
    for (uint32_t scale = 1; scale <= 3; scale += 1) {
        GlyphAtlas atlas = {};
        glyph_atlas_create(&atlas, {}, TEST_FONT_SIZE, (float)scale, 1.0f);
        int32_t cell_width = (int32_t)atlas.cell_width;

        // A cluster far wider than its cells is scaled down to them, horizontally only.
        static const char *const WIDE_TEXTS[] = {"\xEF\xB7\xBD", "WWWW", "WWWWWWWWWWWWWWWW",
                                                 "\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD"};
        AtlasGlyph letter = glyph_atlas_get(&atlas, string_literal("W"), 1, FontStyle::Regular);
        for (uint32_t index = 0; index < 4; index += 1) {
            String text = string_from_c_string(WIDE_TEXTS[index]);
            AtlasGlyph in_one_cell = glyph_atlas_get(&atlas, text, 1, FontStyle::Regular);
            AtlasGlyph in_two_cells = glyph_atlas_get(&atlas, text, 2, FontStyle::Regular);
            CHECK(glyph_is_valid(&atlas, in_one_cell, 1) && glyph_is_valid(&atlas, in_two_cells, 2));
            CHECK(in_one_cell.width > 0 && in_one_cell.offset_x >= -1 &&
                  in_one_cell.offset_x + in_one_cell.width <= cell_width + 1);
            CHECK(in_two_cells.offset_x >= -1 && in_two_cells.offset_x + in_two_cells.width <= 2 * cell_width + 1);
            CHECK(in_two_cells.width > in_one_cell.width);
            // It fills what it was given.
            CHECK(in_one_cell.width >= cell_width / 2 && in_two_cells.width >= cell_width);
            if (index == 1 || index == 2) {
                CHECK(abs(in_one_cell.height - letter.height) <= 1 && abs(in_one_cell.offset_y - letter.offset_y) <= 1);
                CHECK(abs(in_two_cells.height - letter.height) <= 1);
            }
        }

        // A color glyph is scaled uniformly: in one cell it is about half as high as in two.
        AtlasGlyph emoji = glyph_atlas_get(&atlas, string_literal("\xF0\x9F\x98\x80"), 2, FontStyle::Regular);
        AtlasGlyph small_emoji = glyph_atlas_get(&atlas, string_literal("\xF0\x9F\x98\x80"), 1, FontStyle::Regular);
        CHECK(glyph_is_valid(&atlas, small_emoji, 1) && small_emoji.is_color);
        CHECK(small_emoji.offset_x >= -1 && small_emoji.offset_x + small_emoji.width <= cell_width + 1);
        CHECK(small_emoji.height * 3 < emoji.height * 2 && small_emoji.height * 3 > emoji.height);
        CHECK(abs(small_emoji.width * emoji.height - emoji.width * small_emoji.height) <= 2 * (emoji.width + emoji.height));

        // A cluster narrower than its cells is centered in them: half a cell further right in two.
        AtlasGlyph narrow = glyph_atlas_get(&atlas, string_literal("i"), 1, FontStyle::Regular);
        AtlasGlyph centered = glyph_atlas_get(&atlas, string_literal("i"), 2, FontStyle::Regular);
        CHECK(glyph_is_valid(&atlas, centered, 2) && centered.width == narrow.width && centered.height == narrow.height);
        CHECK(abs(centered.offset_x - narrow.offset_x - cell_width / 2) <= 1 && centered.offset_y == narrow.offset_y);

        // The font's own letters are not scaled, whatever rounding did to the width of the cell.
        CTFontRef font = system_font_create(TEST_FONT_SIZE);
        CGGlyph font_glyph = 0;
        UniChar character = 'H';
        CGRect bounds = {};
        CTFontGetGlyphsForCharacters(font, &character, &font_glyph, 1);
        CTFontGetBoundingRectsForGlyphs(font, kCTFontOrientationHorizontal, &font_glyph, &bounds, 1);
        CFRelease(font);
        AtlasGlyph plain = glyph_atlas_get(&atlas, string_literal("H"), 1, FontStyle::Regular);
        CHECK(fabs((double)plain.width - bounds.size.width * scale) <= 2.5);
        CHECK(fabs((double)plain.height - bounds.size.height * scale) <= 2.5);
        glyph_atlas_destroy(&atlas);
    }
}

static void test_same_request_twice() {
    Arena arena = arena_create(1 << 20);
    GlyphAtlas atlas = {};
    glyph_atlas_create(&atlas, {}, TEST_FONT_SIZE, 2.0f, 1.0f);
    AtlasGlyph first_glyphs[TEST_CLUSTER_COUNT + 1];
    uint64_t first_hashes[TEST_CLUSTER_COUNT + 1];
    uint64_t hashed_count = 0;
    for (uint32_t index = 0; index <= TEST_CLUSTER_COUNT; index += 1) {
        String text = index < TEST_CLUSTER_COUNT ? string_from_c_string(TEST_CLUSTERS[index].text) : string_literal("A");
        uint32_t cell_count = index < TEST_CLUSTER_COUNT ? TEST_CLUSTERS[index].cell_count : 1;
        first_glyphs[index] = glyph_atlas_get(&atlas, text, cell_count, FontStyle::Italic);
        first_hashes[index] = glyph_image_hash(&atlas, first_glyphs[index]);
        CHECK(atlas.glyph_count == index + 1 && atlas.used_glyph_count == index + 1 && atlas.made_glyph_count == index + 1);
        // One ASCII character in one cell is looked up in a table; everything else by its hash.
        if (text.size > 1 || text.data[0] >= 0x80 || cell_count > 1) hashed_count += 1;
    }
    AtlasTexture coverage = atlas.coverage;
    AtlasTexture color = atlas.color;
    uint64_t cluster_count = atlas.clusters.count;
    CHECK(cluster_count == hashed_count && atlas.cluster_index.entry_count == hashed_count &&
          hashed_count == TEST_CLUSTER_COUNT - 1);

    // Again in the same frame, from other memory, and in later frames: the same glyph, nothing new.
    for (uint32_t frame = 0; frame < 3; frame += 1) {
        if (frame > 0) {
            glyph_atlas_begin_frame(&atlas, frame == 1 ? UINT64_MAX : 0);
            CHECK(atlas.used_glyph_count == 0 && atlas.made_glyph_count == 0);
        }
        for (uint32_t repeat = 0; repeat < 2; repeat += 1) {
            for (uint32_t index = 0; index <= TEST_CLUSTER_COUNT; index += 1) {
                String text =
                    index < TEST_CLUSTER_COUNT ? string_from_c_string(TEST_CLUSTERS[index].text) : string_literal("A");
                uint32_t cell_count = index < TEST_CLUSTER_COUNT ? TEST_CLUSTERS[index].cell_count : 1;
                AtlasGlyph glyph = glyph_atlas_get(&atlas, text_in_block(&arena, text), cell_count, FontStyle::Italic);
                CHECK(glyphs_are_equal(glyph, first_glyphs[index]) &&
                      glyph_image_hash(&atlas, glyph) == first_hashes[index]);
                // A glyph counts as used once per frame.
                CHECK(atlas.used_glyph_count == (repeat == 0 && frame > 0 ? index + 1 : TEST_CLUSTER_COUNT + 1));
            }
        }
        CHECK(atlas.glyph_count == TEST_CLUSTER_COUNT + 1 && atlas.clusters.count == cluster_count);
        CHECK(atlas.made_glyph_count == (frame == 0 ? TEST_CLUSTER_COUNT + 1 : 0));
        CHECK(memcmp(&coverage, &atlas.coverage, sizeof(AtlasTexture)) == 0 &&
              memcmp(&color, &atlas.color, sizeof(AtlasTexture)) == 0);
        CHECK(!atlas.is_frame_incomplete && !atlas.is_full && !glyph_atlas_needs_another_frame(&atlas));
        arena_rewind(&arena, 0);
    }

    // Another style or cell count is another glyph, of the hashed clusters as of the ASCII table.
    glyph_atlas_begin_frame(&atlas, UINT64_MAX);
    AtlasGlyph other_style = glyph_atlas_get(&atlas, string_literal("A"), 1, FontStyle::Regular);
    AtlasGlyph other_cell_count = glyph_atlas_get(&atlas, string_literal("A"), 2, FontStyle::Italic);
    CHECK(atlas.glyph_count == TEST_CLUSTER_COUNT + 3 && atlas.made_glyph_count == 2);
    CHECK(!glyphs_are_equal(other_style, first_glyphs[TEST_CLUSTER_COUNT]) &&
          !glyphs_are_equal(other_cell_count, first_glyphs[TEST_CLUSTER_COUNT]));
    for (uint32_t index = 0; index < TEST_CLUSTER_COUNT; index += 1) {
        String text = string_from_c_string(TEST_CLUSTERS[index].text);
        uint32_t cell_count = TEST_CLUSTERS[index].cell_count;
        AtlasGlyph other = glyph_atlas_get(&atlas, text, 3 - cell_count, FontStyle::Italic);
        AtlasGlyph bold = glyph_atlas_get(&atlas, text, cell_count, FontStyle::BoldItalic);
        CHECK(other.width > 0 && bold.width > 0);
        CHECK(!glyphs_are_equal(other, first_glyphs[index]) && !glyphs_are_equal(bold, first_glyphs[index]) &&
              !glyphs_are_equal(other, bold));
        CHECK(glyphs_are_equal(glyph_atlas_get(&atlas, text, cell_count, FontStyle::Italic), first_glyphs[index]));
    }
    // TEST_CLUSTERS holds one emoji in two cells and in one, which were the other count of each other.
    CHECK(atlas.glyph_count == 3 * TEST_CLUSTER_COUNT + 1 && atlas.made_glyph_count == 2 * TEST_CLUSTER_COUNT);
    glyph_atlas_destroy(&atlas);
    arena_destroy(&arena);
}

struct HeldGlyph {
    AtlasGlyph glyph;
    uint64_t image_hash;
};

// Asks for a run of code points, in the four styles by turns, and appends what has ink to `glyphs`.
static void atlas_fill_with_text(GlyphAtlas *atlas, Array<HeldGlyph> *glyphs, uint32_t first_code_point,
                                 uint32_t code_point_count, uint32_t cell_count) {
    for (uint32_t index = 0; index < code_point_count; index += 1) {
        uint8_t bytes[4];
        AtlasGlyph glyph = glyph_atlas_get(atlas, text_of_code_point(first_code_point + index, bytes), cell_count,
                                           (FontStyle)(index % STYLE_COUNT));
        if (glyph.width > 0) *array_append(glyphs) = {glyph, glyph_image_hash(atlas, glyph)};
    }
}

static void test_glyphs_do_not_overlap() {
    // Under Guard Malloc fewer and larger glyphs, which fill as many shelves.
    bool is_guarded = memory_is_guarded();
    GlyphAtlas atlas = {};
    glyph_atlas_create(&atlas, {}, is_guarded ? 60.0f : 20.0f, 2.0f, 1.0f);
    Array<HeldGlyph> glyphs = array_create<HeldGlyph>(8192);
    for (uint32_t style_index = 0; style_index < STYLE_COUNT; style_index += 1) {
        for (uint8_t byte = 0x20; byte < 0x7F; byte += 1) {
            AtlasGlyph glyph = glyph_atlas_get(&atlas, {&byte, 1}, 1, (FontStyle)style_index);
            if (glyph.width > 0) *array_append(&glyphs) = {glyph, glyph_image_hash(&atlas, glyph)};
        }
    }
    atlas_fill_with_text(&atlas, &glyphs, 0x4E00, is_guarded ? 200 : 1500, 2);
    atlas_fill_with_text(&atlas, &glyphs, 0x1F600, is_guarded ? 40 : 80, 2);
    atlas_fill_with_text(&atlas, &glyphs, 0x1F400, is_guarded ? 20 : 240, 2);
    atlas_fill_with_text(&atlas, &glyphs, 0x00A1, is_guarded ? 100 : 500, 1);
    CHECK(glyphs.count > (is_guarded ? 600u : 2000u) && !atlas.is_full);
    CHECK(atlas.coverage.height > GLYPH_ATLAS_HEIGHT_MINIMUM && atlas.color.height > GLYPH_ATLAS_HEIGHT_MINIMUM);
    CHECK(texture_is_valid(&atlas.coverage) && texture_is_valid(&atlas.color));

    // One mark per texel of both textures: no texel belongs to two glyphs.
    uint64_t coverage_size = (uint64_t)atlas.coverage.width * atlas.coverage.height;
    uint64_t color_size = (uint64_t)atlas.color.width * atlas.color.height;
    uint8_t *masks = memory_reserve(coverage_size + color_size);
    uint64_t overlap_count = 0;
    uint64_t color_glyph_count = 0;
    for (uint64_t index = 0; index < glyphs.count; index += 1) {
        AtlasGlyph glyph = glyphs.items[index].glyph;
        const AtlasTexture *texture = glyph_texture(&atlas, glyph);
        uint8_t *mask = glyph.is_color ? masks + coverage_size : masks;
        if (glyph.is_color) color_glyph_count += 1;
        for (uint32_t row = 0; row < glyph.height; row += 1) {
            for (uint32_t column = 0; column < glyph.width; column += 1) {
                uint8_t *mark = mask + (uint64_t)(glyph.atlas_y + row) * texture->width + glyph.atlas_x + column;
                overlap_count += *mark;
                *mark = 1;
            }
        }
    }
    CHECK(overlap_count == 0 && color_glyph_count >= (is_guarded ? 50u : 300u));

    // Nothing was written outside the glyphs, and no glyph was overwritten by a later one.
    uint64_t stray_count = 0;
    for (uint64_t index = 0; index < coverage_size; index += 1) {
        if (masks[index] == 0 && atlas.coverage.pixels[index] != 0) stray_count += 1;
    }
    for (uint64_t index = 0; index < color_size; index += 1) {
        const uint8_t *texel = atlas.color.pixels + index * 4;
        if (masks[coverage_size + index] == 0 && (texel[0] | texel[1] | texel[2] | texel[3]) != 0) stray_count += 1;
    }
    CHECK(stray_count == 0);
    uint64_t changed_count = 0;
    for (uint64_t index = 0; index < glyphs.count; index += 1) {
        if (glyph_image_hash(&atlas, glyphs.items[index].glyph) != glyphs.items[index].image_hash) changed_count += 1;
    }
    CHECK(changed_count == 0);

    // The shelves fill the width before a new one starts, so the texture is not much larger than its glyphs.
    CHECK(atlas.coverage.shelf_y > 0 && atlas.coverage.shelf_y + atlas.coverage.shelf_height > atlas.coverage.height / 2);
    memory_release(masks, coverage_size + color_size);
    array_destroy(&glyphs);
    glyph_atlas_destroy(&atlas);
}

struct ChangedBounds {
    uint32_t start_x;
    uint32_t start_y;
    uint32_t end_x;
    uint32_t end_y;
};

static void changed_bounds_add(ChangedBounds *bounds, AtlasGlyph glyph) {
    if (glyph.width == 0) return;
    if (bounds->start_x == bounds->end_x) {
        *bounds = {glyph.atlas_x, glyph.atlas_y, (uint32_t)glyph.atlas_x + glyph.width,
                   (uint32_t)glyph.atlas_y + glyph.height};
        return;
    }
    bounds->start_x = minimum<uint32_t>(bounds->start_x, glyph.atlas_x);
    bounds->start_y = minimum<uint32_t>(bounds->start_y, glyph.atlas_y);
    bounds->end_x = maximum<uint32_t>(bounds->end_x, (uint32_t)glyph.atlas_x + glyph.width);
    bounds->end_y = maximum<uint32_t>(bounds->end_y, (uint32_t)glyph.atlas_y + glyph.height);
}

static bool texture_changed_equals(const AtlasTexture *texture, ChangedBounds bounds) {
    if (bounds.start_x == bounds.end_x) return texture_changed_is_empty(texture);
    return texture->changed_start_x == bounds.start_x && texture->changed_start_y == bounds.start_y &&
           texture->changed_end_x == bounds.end_x && texture->changed_end_y == bounds.end_y;
}

// The smallest rectangle around the texels of the first `row_count` rows that are not zero.
static ChangedBounds texture_ink_bounds(const AtlasTexture *texture, uint32_t row_count) {
    ChangedBounds bounds = {};
    for (uint32_t row = 0; row < row_count; row += 1) {
        const uint8_t *texels = texture->pixels + (uint64_t)row * texture->width * texture->texel_size;
        for (uint32_t column = 0; column < texture->width; column += 1) {
            bool has_ink = false;
            for (uint32_t byte = 0; byte < texture->texel_size; byte += 1) {
                has_ink = has_ink || texels[(uint64_t)column * texture->texel_size + byte] != 0;
            }
            if (!has_ink) continue;
            if (bounds.start_x == bounds.end_x) {
                bounds = {column, row, column + 1, row + 1};
                continue;
            }
            bounds.start_x = minimum(bounds.start_x, column);
            bounds.end_x = maximum(bounds.end_x, column + 1);
            bounds.end_y = row + 1;
        }
    }
    return bounds;
}

static bool texture_changed_covers(const AtlasTexture *texture, ChangedBounds bounds) {
    if (bounds.start_x == bounds.end_x) return true;
    return texture->changed_start_x <= bounds.start_x && texture->changed_start_y <= bounds.start_y &&
           texture->changed_end_x >= bounds.end_x && texture->changed_end_y >= bounds.end_y;
}

static void test_changed_rectangles() {
    GlyphAtlas atlas = {};
    glyph_atlas_create(&atlas, {}, 18.0f, 2.0f, 1.0f);
    RendererTexture coverage = renderer_texture_create(&atlas.coverage);
    RendererTexture color = renderer_texture_create(&atlas.color);
    CHECK(atlas.coverage.height == GLYPH_ATLAS_HEIGHT_MINIMUM && atlas.color.height == GLYPH_ATLAS_HEIGHT_MINIMUM);
    CHECK(atlas.coverage.width == GLYPH_ATLAS_COVERAGE_WIDTH && atlas.coverage.texel_size == 1 &&
          atlas.coverage.height_limit == GLYPH_ATLAS_COVERAGE_HEIGHT_LIMIT);
    CHECK(atlas.color.width == GLYPH_ATLAS_COLOR_WIDTH && atlas.color.texel_size == 4 &&
          atlas.color.height_limit == GLYPH_ATLAS_COLOR_HEIGHT_LIMIT);
    // Nothing is written yet. The renderer has no texture, which is not the height of the atlas's.
    CHECK(texture_changed_is_empty(&atlas.coverage) && texture_changed_is_empty(&atlas.color));

    // The rectangle is exactly the smallest one around the glyphs written since it was reset.
    ChangedBounds coverage_bounds = {};
    ChangedBounds color_bounds = {};
    static const char *const TEXTS[] = {
        "A", " ", "j", "A", "\xE4\xB8\xAD", "\xF0\x9F\xA6\x80", "_", "\xF0\x9F\xA6\x90", "\xE3\x80\x80", "W",
    };
    for (uint32_t index = 0; index < sizeof(TEXTS) / sizeof(TEXTS[0]); index += 1) {
        String text = string_from_c_string(TEXTS[index]);
        AtlasGlyph glyph = glyph_atlas_get(&atlas, text, text.size > 1 ? 2 : 1, FontStyle::Regular);
        changed_bounds_add(glyph.is_color ? &color_bounds : &coverage_bounds, glyph);
        CHECK(texture_changed_equals(&atlas.coverage, coverage_bounds) &&
              texture_changed_equals(&atlas.color, color_bounds));
        CHECK(texture_is_valid(&atlas.coverage) && texture_is_valid(&atlas.color));
        if (index == 4) {
            // The renderer copies in the middle of a frame as well as between frames.
            renderer_texture_copy(&coverage, &atlas.coverage);
            coverage_bounds = {};
            CHECK(renderer_texture_matches(&coverage, &atlas.coverage) && texture_changed_is_empty(&atlas.coverage));
        }
    }
    CHECK(!texture_changed_is_empty(&atlas.coverage) && !texture_changed_is_empty(&atlas.color));
    CHECK(!renderer_texture_matches(&coverage, &atlas.coverage) && !renderer_texture_matches(&color, &atlas.color));
    renderer_texture_copy(&coverage, &atlas.coverage);
    renderer_texture_copy(&color, &atlas.color);
    CHECK(renderer_texture_matches(&coverage, &atlas.coverage) && renderer_texture_matches(&color, &atlas.color));

    // Glyphs the atlas already holds change nothing, in this frame or a later one.
    glyph_atlas_begin_frame(&atlas, UINT64_MAX);
    for (uint32_t index = 0; index < sizeof(TEXTS) / sizeof(TEXTS[0]); index += 1) {
        String text = string_from_c_string(TEXTS[index]);
        glyph_atlas_get(&atlas, text, text.size > 1 ? 2 : 1, FontStyle::Regular);
    }
    CHECK(texture_changed_is_empty(&atlas.coverage) && texture_changed_is_empty(&atlas.color));

    // Through growth of both textures the rectangles stay exact, and the renderer's copies stay
    // equal though it copies only what it is told to. Under Guard Malloc fewer glyphs, and no growth.
    uint32_t round_count = memory_is_guarded() ? 6 : 50;
    coverage_bounds = {};
    color_bounds = {};
    for (uint32_t round = 0; round < round_count; round += 1) {
        for (uint32_t index = 0; index < 60; index += 1) {
            uint8_t bytes[4];
            uint32_t code_point = index % 4 == 0 ? 0x1F400 + round * 15 + index / 4 : 0x5000 + round * 60 + index;
            uint32_t glyph_count = atlas.glyph_count;
            AtlasGlyph glyph = glyph_atlas_get(&atlas, text_of_code_point(code_point, bytes), 2, FontStyle::Regular);
            CHECK(atlas.glyph_count == glyph_count + 1);
            changed_bounds_add(glyph.is_color ? &color_bounds : &coverage_bounds, glyph);
        }
        CHECK(texture_changed_equals(&atlas.coverage, coverage_bounds) &&
              texture_changed_equals(&atlas.color, color_bounds));
        if (round % 3 == 2) glyph_atlas_begin_frame(&atlas, UINT64_MAX);
        if (round % 2 == 0) {
            renderer_texture_copy(&coverage, &atlas.coverage);
            coverage_bounds = {};
            CHECK(renderer_texture_matches(&coverage, &atlas.coverage));
        }
        if (round % 5 != 1) {
            renderer_texture_copy(&color, &atlas.color);
            color_bounds = {};
            CHECK(renderer_texture_matches(&color, &atlas.color));
        }
        CHECK(texture_is_valid(&atlas.coverage) && texture_is_valid(&atlas.color));
    }
    CHECK(memory_is_guarded() ||
          (atlas.coverage.height > GLYPH_ATLAS_HEIGHT_MINIMUM && atlas.color.height > GLYPH_ATLAS_HEIGHT_MINIMUM));
    renderer_texture_copy(&coverage, &atlas.coverage);
    renderer_texture_copy(&color, &atlas.color);
    CHECK(renderer_texture_matches(&coverage, &atlas.coverage) && renderer_texture_matches(&color, &atlas.color));
    CHECK(atlas.coverage.discarded_height == 0 && atlas.color.discarded_height == 0);
    renderer_texture_destroy(&coverage);
    renderer_texture_destroy(&color);
    glyph_atlas_destroy(&atlas);
}

static void test_texture_growth() {
    // Glyphs so large that the first shelf of the coverage texture is higher than the texture starts.
    GlyphAtlas atlas = {};
    glyph_atlas_create(&atlas, {}, FONT_SIZE_MAXIMUM, 3.0f, 1.0f);
    Array<HeldGlyph> glyphs = array_create<HeldGlyph>(1024);
    uint32_t heights[8] = {};
    uint32_t height_count = 0;
    heights[height_count++] = atlas.coverage.height;
    CHECK(atlas.coverage.height == GLYPH_ATLAS_HEIGHT_MINIMUM);
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        for (uint8_t byte = 0x21; byte < 0x7F; byte += 1) {
            AtlasGlyph glyph = glyph_atlas_get(&atlas, {&byte, 1}, 1, pass == 0 ? FontStyle::Regular : FontStyle::Bold);
            CHECK(glyph.width > 0 && glyph_is_valid(&atlas, glyph, 1));
            *array_append(&glyphs) = {glyph, glyph_image_hash(&atlas, glyph)};
            if (atlas.coverage.height != heights[height_count - 1] && height_count < 8) {
                heights[height_count++] = atlas.coverage.height;
            }
            // The texture is as high as its shelves need, doubled from the minimum, and no higher.
            uint32_t used_height = atlas.coverage.shelf_y + atlas.coverage.shelf_height;
            CHECK(texture_is_valid(&atlas.coverage) && used_height <= atlas.coverage.height &&
                  (atlas.coverage.height == GLYPH_ATLAS_HEIGHT_MINIMUM || used_height > atlas.coverage.height / 2));
        }
    }
    CHECK(height_count >= 3);
    // The first shelf may take several doublings at once; after it every growth is one.
    for (uint32_t index = 1; index < height_count; index += 1) {
        uint32_t factor = heights[index] / heights[index - 1];
        CHECK(heights[index] == heights[index - 1] * factor && (factor & (factor - 1)) == 0 && (factor == 2 || index == 1));
    }
    CHECK(!atlas.is_full && !glyph_atlas_needs_another_frame(&atlas));

    // Growing keeps the content: every glyph is where it was and shows what it showed.
    uint64_t changed_count = 0;
    uint32_t index = 0;
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        for (uint8_t byte = 0x21; byte < 0x7F; byte += 1) {
            AtlasGlyph glyph = glyph_atlas_get(&atlas, {&byte, 1}, 1, pass == 0 ? FontStyle::Regular : FontStyle::Bold);
            if (!glyphs_are_equal(glyph, glyphs.items[index].glyph) ||
                glyph_image_hash(&atlas, glyph) != glyphs.items[index].image_hash) {
                changed_count += 1;
            }
            index += 1;
        }
    }
    CHECK(changed_count == 0);

    // The color texture grows the same way.
    CHECK(atlas.color.height == GLYPH_ATLAS_HEIGHT_MINIMUM && atlas.color.shelf_height == 0);
    AtlasGlyph emoji = glyph_atlas_get(&atlas, string_literal("\xF0\x9F\x98\x80"), 2, FontStyle::Regular);
    CHECK(emoji.is_color && glyph_is_valid(&atlas, emoji, 2) && emoji.height > GLYPH_ATLAS_HEIGHT_MINIMUM);
    uint32_t emoji_texture_height = GLYPH_ATLAS_HEIGHT_MINIMUM;
    while (emoji_texture_height < emoji.height) emoji_texture_height *= 2;
    CHECK(atlas.color.height == emoji_texture_height && texture_is_valid(&atlas.color));
    array_destroy(&glyphs);
    glyph_atlas_destroy(&atlas);
}

// Text number `index` of a family of distinct clusters without ink, which cost little to make:
// sixteen characters, each a space or a tab.
static String inkless_text(uint32_t index, uint8_t *bytes) {
    for (uint32_t bit = 0; bit < 16; bit += 1) bytes[bit] = (index >> bit & 1) != 0 ? '\t' : ' ';
    return {bytes, 16};
}

// Cluster number `index` of GLYPH_ATLAS_CLUSTER_LIMIT and more distinct ones. Without Guard Malloc
// most of them are CJK ideographs in the four styles, which fill the coverage texture as well.
static AtlasGlyph numbered_cluster_get(GlyphAtlas *atlas, uint32_t index) {
    constexpr uint32_t IDEOGRAPH_COUNT = 20000;
    uint8_t bytes[16];
    uint32_t ideograph_limit = memory_is_guarded() ? 512 : IDEOGRAPH_COUNT * STYLE_COUNT;
    if (index < ideograph_limit) {
        return glyph_atlas_get(atlas, text_of_code_point(0x4E00 + index % IDEOGRAPH_COUNT, bytes), 2,
                               (FontStyle)(index / IDEOGRAPH_COUNT % STYLE_COUNT));
    }
    return glyph_atlas_get(atlas, inkless_text(index - ideograph_limit, bytes), 1, FontStyle::Regular);
}

static void test_cluster_limit() {
    constexpr uint32_t KEPT_COUNT = 300;
    GlyphAtlas atlas = {};
    GlyphAtlas reference = {};
    glyph_atlas_create(&atlas, {}, 8.0f, 1.0f, 1.0f);
    glyph_atlas_create(&reference, {}, 8.0f, 1.0f, 1.0f);
    Array<uint64_t> hashes = array_create<uint64_t>(GLYPH_ATLAS_CLUSTER_LIMIT);

    // More distinct clusters than `clusters` holds: the first ones are made, the others left out.
    uint64_t start = time_now_nanoseconds();
    uint32_t invalid_count = 0;
    for (uint32_t index = 0; index < GLYPH_ATLAS_CLUSTER_LIMIT; index += 1) {
        AtlasGlyph glyph = numbered_cluster_get(&atlas, index);
        if (!glyph_is_valid(&atlas, glyph, 2) || glyph.is_left_out || atlas.is_full) invalid_count += 1;
        *array_append(&hashes) = glyph_image_hash(&atlas, glyph);
    }
    printf("measure: %u distinct clusters fill the atlas in %.2f s; its coverage texture is then %u rows high\n",
           GLYPH_ATLAS_CLUSTER_LIMIT, (double)(time_now_nanoseconds() - start) / 1.0e9, atlas.coverage.height);
    CHECK(invalid_count == 0);
    CHECK(atlas.clusters.count == GLYPH_ATLAS_CLUSTER_LIMIT && atlas.glyph_count == GLYPH_ATLAS_CLUSTER_LIMIT &&
          atlas.used_glyph_count == GLYPH_ATLAS_CLUSTER_LIMIT);
    CHECK(!atlas.is_full && !glyph_atlas_needs_another_frame(&atlas));
    CHECK(memory_is_guarded() || atlas.coverage.height > GLYPH_ATLAS_HEIGHT_MINIMUM);

    for (uint32_t index = GLYPH_ATLAS_CLUSTER_LIMIT; index < GLYPH_ATLAS_CLUSTER_LIMIT + 50; index += 1) {
        uint32_t made_glyph_count = atlas.made_glyph_count;
        AtlasGlyph glyph = numbered_cluster_get(&atlas, index);
        CHECK(glyph.is_left_out && glyph.width == 0 && atlas.is_full);
        // Nothing is rasterized for a cluster that cannot be held.
        CHECK(atlas.made_glyph_count == made_glyph_count && atlas.clusters.count == GLYPH_ATLAS_CLUSTER_LIMIT);
    }
    CHECK(atlas.glyph_count == GLYPH_ATLAS_CLUSTER_LIMIT && atlas.used_glyph_count == GLYPH_ATLAS_CLUSTER_LIMIT);
    // ASCII has its own table and is still made.
    AtlasGlyph letter = glyph_atlas_get(&atlas, string_literal("A"), 1, FontStyle::Regular);
    CHECK(letter.width > 0 && glyph_is_valid(&atlas, letter, 1) && atlas.glyph_count == GLYPH_ATLAS_CLUSTER_LIMIT + 1);
    // Everything the atlas holds was asked for in this frame: a discard would not help, so the
    // frame is not repeated and the next one discards nothing.
    CHECK(atlas.is_full && !atlas.is_frame_incomplete && !glyph_atlas_needs_another_frame(&atlas));
    glyph_atlas_begin_frame(&atlas, UINT64_MAX);
    CHECK(atlas.glyph_count == GLYPH_ATLAS_CLUSTER_LIMIT + 1 && atlas.clusters.count == GLYPH_ATLAS_CLUSTER_LIMIT);
    CHECK(!atlas.is_full && atlas.used_glyph_count == 0);

    // A frame that asks for less, all of it held: complete, and still nothing to discard.
    uint32_t wrong_count = 0;
    for (uint32_t index = 0; index < KEPT_COUNT; index += 1) {
        AtlasGlyph glyph = numbered_cluster_get(&atlas, index * 211 % GLYPH_ATLAS_CLUSTER_LIMIT);
        if (glyph_image_hash(&atlas, glyph) != hashes.items[index * 211 % GLYPH_ATLAS_CLUSTER_LIMIT]) wrong_count += 1;
    }
    CHECK(wrong_count == 0 && atlas.used_glyph_count == KEPT_COUNT && atlas.made_glyph_count == 0);
    CHECK(!atlas.is_full && !glyph_atlas_needs_another_frame(&atlas));
    glyph_atlas_begin_frame(&atlas, UINT64_MAX);
    CHECK(atlas.glyph_count == GLYPH_ATLAS_CLUSTER_LIMIT + 1 && atlas.clusters.count == GLYPH_ATLAS_CLUSTER_LIMIT);

    // A frame that asks for a new cluster while the atlas holds glyphs it does not ask for: full,
    // and worth repeating, because the next frame discards them.
    for (uint32_t index = 0; index < KEPT_COUNT; index += 1) {
        numbered_cluster_get(&atlas, index * 211 % GLYPH_ATLAS_CLUSTER_LIMIT);
    }
    AtlasGlyph new_glyph = numbered_cluster_get(&atlas, GLYPH_ATLAS_CLUSTER_LIMIT + 7);
    CHECK(new_glyph.is_left_out && atlas.is_full && !atlas.is_frame_incomplete && glyph_atlas_needs_another_frame(&atlas));
    AtlasTexture coverage_before = atlas.coverage;
    ChangedBounds ink_before = texture_ink_bounds(&atlas.coverage, GLYPH_ATLAS_HEIGHT_MINIMUM);
    glyph_atlas_begin_frame(&atlas, UINT64_MAX);
    CHECK(atlas.glyph_count == 0 && atlas.clusters.count == 0 && atlas.cluster_index.entry_count == 0 &&
          atlas.used_glyph_count == 0);
    CHECK(!atlas.is_full && !glyph_atlas_needs_another_frame(&atlas));
    CHECK(atlas.coverage.height == GLYPH_ATLAS_HEIGHT_MINIMUM && atlas.coverage.shelf_x == 0 &&
          atlas.coverage.shelf_y == 0 && atlas.coverage.shelf_height == 0);
    // The renderer is told of every texel that held ink in the rows the texture keeps.
    CHECK(ink_before.end_x > ink_before.start_x && texture_changed_covers(&atlas.coverage, ink_before));
    CHECK(texture_is_valid(&atlas.coverage) && texture_changed_is_empty(&atlas.color));
    uint64_t stale_count = 0;
    for (uint64_t index = 0; index < (uint64_t)coverage_before.width * coverage_before.height; index += 1) {
        if (atlas.coverage.pixels[index] != 0) stale_count += 1;
    }
    CHECK(stale_count == 0);

    // Drawing goes on correctly: the same content is whole now, and shows what a new atlas shows.
    wrong_count = 0;
    for (uint32_t index = 0; index <= KEPT_COUNT; index += 1) {
        uint32_t number = index < KEPT_COUNT ? index * 211 % GLYPH_ATLAS_CLUSTER_LIMIT : GLYPH_ATLAS_CLUSTER_LIMIT + 7;
        AtlasGlyph glyph = numbered_cluster_get(&atlas, number);
        AtlasGlyph expected = numbered_cluster_get(&reference, number);
        bool is_right = glyph_is_valid(&atlas, glyph, 2) && !glyph.is_left_out &&
                        glyph_image_hash(&atlas, glyph) == glyph_image_hash(&reference, expected) &&
                        (index == KEPT_COUNT || glyph_image_hash(&atlas, glyph) == hashes.items[number]);
        if (!is_right) wrong_count += 1;
    }
    CHECK(wrong_count == 0);
    CHECK(atlas.glyph_count == KEPT_COUNT + 1 && atlas.used_glyph_count == KEPT_COUNT + 1 && !atlas.is_full &&
          !glyph_atlas_needs_another_frame(&atlas));
    letter = glyph_atlas_get(&atlas, string_literal("A"), 1, FontStyle::Regular);
    CHECK(letter.width > 0 && glyph_is_valid(&atlas, letter, 1));

    // Glyphs that go unused do not make an atlas discard anything while it is not full.
    glyph_atlas_begin_frame(&atlas, UINT64_MAX);
    numbered_cluster_get(&atlas, 0);
    CHECK(!glyph_atlas_needs_another_frame(&atlas) && atlas.used_glyph_count == 1);
    glyph_atlas_begin_frame(&atlas, UINT64_MAX);
    CHECK(atlas.glyph_count == KEPT_COUNT + 2);
    array_destroy(&hashes);
    glyph_atlas_destroy(&atlas);
    glyph_atlas_destroy(&reference);
}

// CJK ideograph number `index` of 80000 distinct clusters in two cells: 20000 ideographs in the four styles.
static AtlasGlyph ideograph_get(GlyphAtlas *atlas, uint32_t index) {
    uint8_t bytes[4];
    return glyph_atlas_get(atlas, text_of_code_point(0x4E00 + index % 20000, bytes), 2,
                           (FontStyle)(index / 20000 % STYLE_COUNT));
}

// The clusters that an empty texture has room for whatever their ink: each at most a pixel wider
// than its two cells and no higher than a row.
static uint32_t texture_fitting_count(const GlyphAtlas *atlas, const AtlasTexture *texture) {
    return (texture->width / (2 * (uint32_t)atlas->cell_width + 2)) * (texture->height_limit / (uint32_t)atlas->cell_height);
}

static void test_coverage_texture_limit() {
    // Tens of thousands of distinct glyphs fill the coverage texture. Under Guard Malloc a few
    // hundred of the largest size do.
    bool is_guarded = memory_is_guarded();
    float font_size = is_guarded ? FONT_SIZE_MAXIMUM : 20.0f;
    float scale_factor = is_guarded ? GLYPH_ATLAS_SCALE_FACTOR_MAXIMUM : 2.0f;
    GlyphAtlas atlas = {};
    glyph_atlas_create(&atlas, {}, font_size, scale_factor, 1.0f);
    RendererTexture renderer = renderer_texture_create(&atlas.coverage);
    Array<HeldGlyph> glyphs = array_create<HeldGlyph>(GLYPH_ATLAS_CLUSTER_LIMIT);
    uint32_t fitting_count = texture_fitting_count(&atlas, &atlas.coverage);
    CHECK(is_guarded || fitting_count >= 20000);

    uint64_t start = time_now_nanoseconds();
    uint32_t invalid_count = 0;
    uint32_t first_left_out = 0;
    while (first_left_out < GLYPH_ATLAS_CLUSTER_LIMIT - 1) {
        AtlasGlyph glyph = ideograph_get(&atlas, first_left_out);
        if (glyph.is_left_out) break;
        if (glyph.width == 0 || glyph.is_color || !glyph_is_valid(&atlas, glyph, 2) || atlas.is_full) invalid_count += 1;
        *array_append(&glyphs) = {glyph, glyph_image_hash(&atlas, glyph)};
        first_left_out += 1;
    }
    printf("measure: %u distinct CJK glyphs of %.0f pt at scale %.0f fill the coverage texture in %.2f s\n", first_left_out,
           (double)font_size, (double)scale_factor, (double)(time_now_nanoseconds() - start) / 1.0e9);
    CHECK(invalid_count == 0);
    // At least what the sizes promise fits, and not everything.
    CHECK(first_left_out >= fitting_count && first_left_out < GLYPH_ATLAS_CLUSTER_LIMIT - 1);
    CHECK(atlas.is_full && atlas.coverage.height == GLYPH_ATLAS_COVERAGE_HEIGHT_LIMIT && texture_is_valid(&atlas.coverage));
    // What did not fit is held without ink, so that it is not rasterized in every frame.
    CHECK(atlas.glyph_count == first_left_out + 1 && atlas.clusters.count == first_left_out + 1);
    uint32_t made_glyph_count = atlas.made_glyph_count;
    AtlasGlyph left_out = ideograph_get(&atlas, first_left_out);
    CHECK(left_out.is_left_out && glyph_has_no_ink(left_out) && atlas.made_glyph_count == made_glyph_count);

    // Later glyphs still fit where there is room, and no glyph written before is touched.
    uint32_t late_count = is_guarded ? 20 : 200;
    for (uint32_t index = first_left_out + 1; index <= first_left_out + late_count; index += 1) {
        AtlasGlyph glyph = ideograph_get(&atlas, index);
        CHECK(glyph.is_left_out ? glyph_has_no_ink(glyph) : (glyph.width > 0 && glyph_is_valid(&atlas, glyph, 2)));
    }
    uint64_t changed_count = 0;
    for (uint64_t index = 0; index < glyphs.count; index += 1) {
        if (glyph_image_hash(&atlas, glyphs.items[index].glyph) != glyphs.items[index].image_hash) changed_count += 1;
    }
    CHECK(changed_count == 0);
    uint32_t held_count = first_left_out + 1 + late_count;
    CHECK(atlas.glyph_count == held_count && atlas.used_glyph_count == held_count);
    // The frame asked for everything the atlas holds: its content can never fit, a discard would
    // not help, and none follows.
    CHECK(atlas.is_full && !atlas.is_frame_incomplete && !glyph_atlas_needs_another_frame(&atlas));
    glyph_atlas_begin_frame(&atlas, UINT64_MAX);
    CHECK(atlas.glyph_count == held_count && !atlas.is_full && atlas.coverage.height == GLYPH_ATLAS_COVERAGE_HEIGHT_LIMIT);
    renderer_texture_copy(&renderer, &atlas.coverage);
    CHECK(renderer_texture_matches(&renderer, &atlas.coverage));

    // A frame with other content, of which one glyph was left out: the atlas is full and holds
    // glyphs the frame does not ask for, so the frame is worth repeating and the next one discards.
    left_out = ideograph_get(&atlas, first_left_out);
    AtlasGlyph kept = ideograph_get(&atlas, 3);
    CHECK(left_out.is_left_out && glyphs_are_equal(kept, glyphs.items[3].glyph) && atlas.made_glyph_count == 0);
    CHECK(atlas.is_full && atlas.used_glyph_count == 2 && glyph_atlas_needs_another_frame(&atlas));
    glyph_atlas_begin_frame(&atlas, UINT64_MAX);
    CHECK(atlas.glyph_count == 0 && atlas.clusters.count == 0 && !atlas.is_full);
    CHECK(atlas.coverage.height == GLYPH_ATLAS_HEIGHT_MINIMUM && atlas.coverage.shelf_x == 0 &&
          atlas.coverage.shelf_y == 0 && atlas.coverage.shelf_height == 0);
    // Every row the texture keeps has changed.
    CHECK(atlas.coverage.changed_start_x == 0 && atlas.coverage.changed_start_y == 0 &&
          atlas.coverage.changed_end_x == atlas.coverage.width &&
          atlas.coverage.changed_end_y == GLYPH_ATLAS_HEIGHT_MINIMUM);

    // Drawing goes on correctly. The frame is whole now and shows what it showed, and when the
    // texture has grown back to the height the renderer knows, the renderer's copy is right again
    // though it copies only what is marked as changed.
    AtlasGlyph fitted = ideograph_get(&atlas, first_left_out);
    uint8_t bytes[4];
    CHECK(fitted.width > 0 && glyph_is_valid(&atlas, fitted, 2));
    CHECK(glyph_image_hash(&atlas, fitted) ==
          fresh_glyph_image_hash(font_size, scale_factor, text_of_code_point(0x4E00 + first_left_out % 20000, bytes), 2,
                                 (FontStyle)(first_left_out / 20000 % STYLE_COUNT)));
    uint32_t wrong_count = 0;
    uint32_t refilled_count = first_left_out / 10 * 6;
    for (uint32_t index = 0; index < refilled_count; index += 1) {
        AtlasGlyph glyph = ideograph_get(&atlas, index);
        if (glyph_image_hash(&atlas, glyph) != glyphs.items[index].image_hash || !glyph_is_valid(&atlas, glyph, 2)) {
            wrong_count += 1;
        }
    }
    CHECK(wrong_count == 0 && !atlas.is_full && !glyph_atlas_needs_another_frame(&atlas));
    CHECK(atlas.glyph_count == refilled_count + 1 && atlas.used_glyph_count == refilled_count + 1);
    CHECK(atlas.coverage.height == GLYPH_ATLAS_COVERAGE_HEIGHT_LIMIT && renderer.height == atlas.coverage.height);
    renderer_texture_copy(&renderer, &atlas.coverage);
    CHECK(renderer_texture_matches(&renderer, &atlas.coverage));
    renderer_texture_destroy(&renderer);
    array_destroy(&glyphs);
    glyph_atlas_destroy(&atlas);
}

static void test_color_texture_limit() {
    constexpr uint32_t EMOJI_COUNT = 30;
    // So large that the color texture holds only a few emoji.
    GlyphAtlas atlas = {};
    glyph_atlas_create(&atlas, {}, FONT_SIZE_MAXIMUM, GLYPH_ATLAS_SCALE_FACTOR_MAXIMUM, 1.0f);
    RendererTexture renderer = renderer_texture_create(&atlas.color);
    uint32_t fitting_count = texture_fitting_count(&atlas, &atlas.color);
    CHECK(fitting_count >= 4 && fitting_count < EMOJI_COUNT - 4);

    AtlasGlyph glyphs[EMOJI_COUNT];
    uint64_t hashes[EMOJI_COUNT];
    uint64_t fresh_hashes[EMOJI_COUNT];
    uint32_t ink_count = 0;
    for (uint32_t index = 0; index < EMOJI_COUNT; index += 1) {
        uint8_t bytes[4];
        String text = text_of_code_point(0x1F600 + index, bytes);
        fresh_hashes[index] =
            fresh_glyph_image_hash(FONT_SIZE_MAXIMUM, GLYPH_ATLAS_SCALE_FACTOR_MAXIMUM, text, 2, FontStyle::Regular);
        glyphs[index] = glyph_atlas_get(&atlas, text, 2, FontStyle::Regular);
        hashes[index] = glyph_image_hash(&atlas, glyphs[index]);
        if (glyphs[index].width > 0) {
            ink_count += 1;
            CHECK(glyphs[index].is_color && glyph_is_valid(&atlas, glyphs[index], 2) && !atlas.is_full &&
                  hashes[index] == fresh_hashes[index]);
        } else {
            // What does not fit is without ink and says why.
            CHECK(glyphs[index].is_left_out && glyph_has_no_ink(glyphs[index]) && atlas.is_full);
        }
        CHECK(texture_is_valid(&atlas.color) && atlas.color.height <= GLYPH_ATLAS_COLOR_HEIGHT_LIMIT);
    }
    // What fits is kept: at least what the sizes promise, and the first glyphs, not the last.
    CHECK(ink_count >= fitting_count && ink_count < EMOJI_COUNT && glyphs[0].width > 0 &&
          glyphs[EMOJI_COUNT - 1].width == 0);
    CHECK(atlas.color.height == GLYPH_ATLAS_COLOR_HEIGHT_LIMIT);
    // Coverage glyphs are not affected by a full color texture.
    AtlasGlyph letter = glyph_atlas_get(&atlas, string_literal("A"), 1, FontStyle::Regular);
    CHECK(letter.width > 0 && glyph_is_valid(&atlas, letter, 1));
    // The content can never fit: the frame stays incomplete and is not repeated.
    CHECK(atlas.glyph_count == EMOJI_COUNT + 1 && atlas.used_glyph_count == EMOJI_COUNT + 1 &&
          atlas.made_glyph_count == EMOJI_COUNT + 1);
    CHECK(atlas.is_full && !atlas.is_frame_incomplete && !glyph_atlas_needs_another_frame(&atlas));

    // The same content again: nothing is discarded and nothing rasterized a second time.
    for (uint32_t frame = 0; frame < 3; frame += 1) {
        glyph_atlas_begin_frame(&atlas, frame == 1 ? 0 : UINT64_MAX);
        CHECK(atlas.glyph_count == EMOJI_COUNT + 1 && !atlas.is_full);
        bool is_same = true;
        for (uint32_t index = 0; index < EMOJI_COUNT; index += 1) {
            uint8_t bytes[4];
            AtlasGlyph glyph = glyph_atlas_get(&atlas, text_of_code_point(0x1F600 + index, bytes), 2, FontStyle::Regular);
            is_same = is_same && glyphs_are_equal(glyph, glyphs[index]) && glyph_image_hash(&atlas, glyph) == hashes[index];
        }
        glyph_atlas_get(&atlas, string_literal("A"), 1, FontStyle::Regular);
        CHECK(is_same && atlas.made_glyph_count == 0 && atlas.used_glyph_count == EMOJI_COUNT + 1);
        CHECK(atlas.is_full && !atlas.is_frame_incomplete && !glyph_atlas_needs_another_frame(&atlas));
    }
    renderer_texture_copy(&renderer, &atlas.color);
    CHECK(renderer_texture_matches(&renderer, &atlas.color));

    // Other content, of which one glyph was left out before: the atlas holds glyphs this frame does
    // not ask for, so the frame is worth repeating, and repeated it is whole.
    glyph_atlas_begin_frame(&atlas, UINT64_MAX);
    uint8_t bytes[4];
    AtlasGlyph left_out =
        glyph_atlas_get(&atlas, text_of_code_point(0x1F600 + EMOJI_COUNT - 1, bytes), 2, FontStyle::Regular);
    AtlasGlyph kept = glyph_atlas_get(&atlas, text_of_code_point(0x1F600, bytes), 2, FontStyle::Regular);
    CHECK(left_out.is_left_out && left_out.width == 0 && glyphs_are_equal(kept, glyphs[0]));
    CHECK(atlas.is_full && atlas.used_glyph_count == 2 && glyph_atlas_needs_another_frame(&atlas));
    glyph_atlas_begin_frame(&atlas, UINT64_MAX);
    CHECK(atlas.glyph_count == 0 && atlas.color.height == GLYPH_ATLAS_HEIGHT_MINIMUM && atlas.color.shelf_y == 0);
    // As many of the last emoji as fit for certain, the one that was left out first.
    for (uint32_t count = 0; count < fitting_count; count += 1) {
        uint32_t index = EMOJI_COUNT - 1 - count;
        AtlasGlyph fitted = glyph_atlas_get(&atlas, text_of_code_point(0x1F600 + index, bytes), 2, FontStyle::Regular);
        CHECK(fitted.width > 0 && fitted.is_color && glyph_is_valid(&atlas, fitted, 2) &&
              glyph_image_hash(&atlas, fitted) == fresh_hashes[index]);
    }
    CHECK(!atlas.is_full && atlas.glyph_count == fitting_count && !glyph_atlas_needs_another_frame(&atlas));
    // The texture is as high again as the renderer's, which copies only what is marked as changed.
    CHECK(atlas.color.height == GLYPH_ATLAS_COLOR_HEIGHT_LIMIT && renderer.height == atlas.color.height);
    renderer_texture_copy(&renderer, &atlas.color);
    CHECK(renderer_texture_matches(&renderer, &atlas.color));
    renderer_texture_destroy(&renderer);
    glyph_atlas_destroy(&atlas);
}

static void test_budget() {
    constexpr uint32_t CLUSTER_COUNT = 12;
    static const char *const TEXTS[CLUSTER_COUNT] = {
        "\xE4\xB8\xAD",     "A", "\xF0\x9F\x98\x80", "b", " ", "\xC3\xA9", "c", "\xE6\x96\x87", "d",
        "\xF0\x9F\x8E\x89", "e", "\xE3\x80\x80",
    };
    GlyphAtlas atlas = {};
    GlyphAtlas reference = {};
    glyph_atlas_create(&atlas, {}, TEST_FONT_SIZE, 2.0f, 1.0f);
    glyph_atlas_create(&reference, {}, TEST_FONT_SIZE, 2.0f, 1.0f);

    // Without time every frame makes one glyph, its first new one, and leaves the others out.
    for (uint32_t frame = 0; frame < CLUSTER_COUNT + 2; frame += 1) {
        glyph_atlas_begin_frame(&atlas, 0);
        CHECK(!atlas.is_frame_incomplete && atlas.rasterization_budget_nanoseconds == 0);
        uint32_t expected_count = minimum(frame + 1, CLUSTER_COUNT);
        for (uint32_t repeat = 0; repeat < 2; repeat += 1) {
            for (uint32_t index = 0; index < CLUSTER_COUNT; index += 1) {
                String text = string_from_c_string(TEXTS[index]);
                uint32_t cell_count = text.size > 2 ? 2 : 1;
                AtlasGlyph glyph = glyph_atlas_get(&atlas, text, cell_count, FontStyle::Regular);
                if (index < expected_count) {
                    AtlasGlyph expected = glyph_atlas_get(&reference, text, cell_count, FontStyle::Regular);
                    CHECK(!glyph.is_left_out && glyph_is_valid(&atlas, glyph, cell_count));
                    CHECK(glyph_image_hash(&atlas, glyph) == glyph_image_hash(&reference, expected));
                } else {
                    CHECK(glyph.is_left_out && glyph_has_no_ink(glyph) && atlas.is_frame_incomplete);
                }
            }
        }
        CHECK(atlas.glyph_count == expected_count && atlas.used_glyph_count == expected_count);
        CHECK(atlas.made_glyph_count == (frame < CLUSTER_COUNT ? 1u : 0u));
        // The frame is worth repeating until everything is there; then repeating converges.
        bool is_complete = frame + 1 >= CLUSTER_COUNT;
        CHECK(atlas.is_frame_incomplete == !is_complete && glyph_atlas_needs_another_frame(&atlas) == !is_complete);
        CHECK(!atlas.is_full);
    }

    // The smallest budget above none behaves the same; one that is not used up makes everything.
    static const uint64_t BUDGETS[] = {1, UINT64_MAX, 3600ull * 1000000000ull, UINT64_MAX - 1};
    for (uint32_t budget_index = 0; budget_index < 4; budget_index += 1) {
        GlyphAtlas other = {};
        glyph_atlas_create(&other, {}, TEST_FONT_SIZE, 2.0f, 1.0f);
        glyph_atlas_begin_frame(&other, BUDGETS[budget_index]);
        for (uint32_t index = 0; index < CLUSTER_COUNT; index += 1) {
            String text = string_from_c_string(TEXTS[index]);
            glyph_atlas_get(&other, text, text.size > 2 ? 2 : 1, FontStyle::Bold);
        }
        bool is_unlimited = budget_index > 0;
        CHECK(other.glyph_count == (is_unlimited ? CLUSTER_COUNT : 1u));
        CHECK(other.is_frame_incomplete == !is_unlimited && glyph_atlas_needs_another_frame(&other) == !is_unlimited);
        glyph_atlas_destroy(&other);
    }

    // A frame without new glyphs is complete whatever its budget.
    glyph_atlas_begin_frame(&atlas, 0);
    for (uint32_t index = 0; index < CLUSTER_COUNT; index += 1) {
        String text = string_from_c_string(TEXTS[index]);
        CHECK(!glyph_atlas_get(&atlas, text, text.size > 2 ? 2 : 1, FontStyle::Regular).is_left_out);
    }
    CHECK(!atlas.is_frame_incomplete && !glyph_atlas_needs_another_frame(&atlas) && atlas.made_glyph_count == 0);
    // An atlas that never began a frame has no budget.
    GlyphAtlas fresh = {};
    glyph_atlas_create(&fresh, {}, TEST_FONT_SIZE, 1.0f, 1.0f);
    for (uint32_t index = 0; index < CLUSTER_COUNT; index += 1) {
        String text = string_from_c_string(TEXTS[index]);
        CHECK(!glyph_atlas_get(&fresh, text, text.size > 2 ? 2 : 1, FontStyle::Regular).is_left_out);
    }
    CHECK(fresh.glyph_count == CLUSTER_COUNT && !glyph_atlas_needs_another_frame(&fresh));
    glyph_atlas_destroy(&fresh);
    glyph_atlas_destroy(&atlas);
    glyph_atlas_destroy(&reference);
}

static bool atlases_have_equal_metrics(const GlyphAtlas *a, const GlyphAtlas *b) {
    return a->cell_width == b->cell_width && a->cell_height == b->cell_height && a->baseline == b->baseline &&
           a->underline_offset == b->underline_offset && a->stroke_thickness == b->stroke_thickness &&
           a->scale_factor == b->scale_factor && a->font_size == b->font_size;
}

static bool atlases_draw_equal_letters(GlyphAtlas *a, GlyphAtlas *b) {
    bool is_equal = true;
    for (uint32_t style_index = 0; style_index < STYLE_COUNT; style_index += 1) {
        for (uint8_t byte = 0x21; byte < 0x7F; byte += 7) {
            AtlasGlyph glyph_a = glyph_atlas_get(a, {&byte, 1}, 1, (FontStyle)style_index);
            AtlasGlyph glyph_b = glyph_atlas_get(b, {&byte, 1}, 1, (FontStyle)style_index);
            is_equal = is_equal && glyph_a.width > 0 && glyph_image_hash(a, glyph_a) == glyph_image_hash(b, glyph_b);
        }
    }
    return is_equal;
}

static void test_font_fallback() {
    GlyphAtlas system_atlas = {};
    glyph_atlas_create(&system_atlas, {}, TEST_FONT_SIZE, 2.0f, 1.0f);
    CHECK(!system_atlas.is_fallback_font);
    GlyphAtlas null_atlas = {};
    glyph_atlas_create(&null_atlas, {nullptr, 0}, TEST_FONT_SIZE, 2.0f, 1.0f);
    CHECK(!null_atlas.is_fallback_font && atlases_have_equal_metrics(&null_atlas, &system_atlas));
    glyph_atlas_destroy(&null_atlas);

    // A family that does not exist, one that is not monospaced, one without letters, and names
    // that are no names: the system monospaced font, and the atlas says so.
    uint8_t long_name[300];
    memset(long_name, 'M', sizeof(long_name));
    const String UNUSABLE_FAMILIES[] = {
        string_literal("NoSuchFontFamily-cx-test"),
        string_literal("Helvetica"),
        string_literal("Times New Roman"),
        string_literal("Apple Color Emoji"),
        string_literal("Menlo-Bold"),
        string_literal(" "),
        string_literal("\xFF\xFE"),
        string_literal("Men\xC3"),
        {(const uint8_t *)"Menlo\0", 6},
        {long_name, sizeof(long_name)},
    };
    CHECK(family_is_installed("Helvetica"));
    for (uint32_t index = 0; index < sizeof(UNUSABLE_FAMILIES) / sizeof(UNUSABLE_FAMILIES[0]); index += 1) {
        GlyphAtlas atlas = {};
        glyph_atlas_create(&atlas, UNUSABLE_FAMILIES[index], TEST_FONT_SIZE, 2.0f, 1.0f);
        CHECK(atlas.is_fallback_font);
        CHECK(atlases_have_equal_metrics(&atlas, &system_atlas) && atlases_draw_equal_letters(&atlas, &system_atlas));
        if (!atlas.is_fallback_font) printf("test_font_fallback: unusable family %u was used\n", index);
        glyph_atlas_destroy(&atlas);
    }

    // Monospaced families that exist are used and not reported.
    static const char *const MONOSPACED_FAMILIES[] = {"Menlo", "Courier", "Monaco", "Courier New", "PT Mono", "Andale Mono"};
    uint32_t tested_count = 0;
    for (uint32_t index = 0; index < sizeof(MONOSPACED_FAMILIES) / sizeof(MONOSPACED_FAMILIES[0]); index += 1) {
        if (!family_is_installed(MONOSPACED_FAMILIES[index])) continue;
        tested_count += 1;
        GlyphAtlas atlas = {};
        glyph_atlas_create(&atlas, string_from_c_string(MONOSPACED_FAMILIES[index]), TEST_FONT_SIZE, 2.0f, 1.0f);
        CHECK(!atlas.is_fallback_font);
        // Its own cell: as wide as its own advance.
        CFStringRef name = CFStringCreateWithCString(kCFAllocatorDefault, MONOSPACED_FAMILIES[index], kCFStringEncodingUTF8);
        CTFontRef font = CTFontCreateWithName(name, TEST_FONT_SIZE, nullptr);
        CHECK(atlas.cell_width == (float)floor(font_advance(font, 'M') * 2.0 + 0.5));
        CFRelease(font);
        CFRelease(name);
        for (uint32_t style_index = 0; style_index < STYLE_COUNT; style_index += 1) {
            AtlasGlyph glyph = glyph_atlas_get(&atlas, string_literal("R"), 1, (FontStyle)style_index);
            CHECK(glyph.width > 0 && glyph_is_valid(&atlas, glyph, 1));
            CHECK(glyph.offset_x >= -2 && glyph.offset_x + glyph.width <= (int32_t)atlas.cell_width + 2);
        }
        glyph_atlas_destroy(&atlas);
    }
    CHECK(tested_count >= 2);
    glyph_atlas_destroy(&system_atlas);
}

static void test_limits_of_sizes() {
    Arena arena = arena_create(16 << 20);
    // Font sizes at both limits and beyond them.
    static const float FONT_SIZES[] = {FONT_SIZE_MINIMUM, FONT_SIZE_MAXIMUM, 5.99f,    1.0f,      0.0f, -13.0f, 96.01f,
                                       1000.0f,           1.0e30f,           INFINITY, -INFINITY, NAN};
    GlyphAtlas smallest = {};
    GlyphAtlas largest = {};
    glyph_atlas_create(&smallest, {}, FONT_SIZE_MINIMUM, 1.0f, 1.0f);
    glyph_atlas_create(&largest, {}, FONT_SIZE_MAXIMUM, 1.0f, 1.0f);
    CHECK(smallest.font_size == FONT_SIZE_MINIMUM && largest.font_size == FONT_SIZE_MAXIMUM);
    CHECK(largest.cell_width > smallest.cell_width * 12.0f && largest.cell_height > smallest.cell_height * 12.0f);
    for (uint32_t index = 0; index < sizeof(FONT_SIZES) / sizeof(FONT_SIZES[0]); index += 1) {
        GlyphAtlas atlas = {};
        glyph_atlas_create(&atlas, {}, FONT_SIZES[index], 1.0f, 1.0f);
        bool is_small = !(FONT_SIZES[index] > FONT_SIZE_MINIMUM);
        CHECK(atlases_have_equal_metrics(&atlas, is_small ? &smallest : &largest));
        CHECK(!atlas.is_fallback_font);
        for (uint32_t style_index = 0; style_index < STYLE_COUNT; style_index += 1) {
            AtlasGlyph letter = glyph_atlas_get(&atlas, string_literal("A"), 1, (FontStyle)style_index);
            CHECK(letter.width > 0 && glyph_is_valid(&atlas, letter, 1));
        }
        AtlasGlyph ideograph = glyph_atlas_get(&atlas, string_literal("\xE4\xB8\xAD"), 2, FontStyle::Regular);
        AtlasGlyph emoji = glyph_atlas_get(&atlas, string_literal("\xF0\x9F\x98\x80"), 2, FontStyle::Regular);
        CHECK(ideograph.width > 0 && glyph_is_valid(&atlas, ideograph, 2) && emoji.is_color &&
              glyph_is_valid(&atlas, emoji, 2));
        CHECK(glyph_color_count(&atlas, emoji, &arena) >= 4);
        glyph_atlas_destroy(&atlas);
    }
    glyph_atlas_destroy(&smallest);
    glyph_atlas_destroy(&largest);

    // Scale factors: 1, 2 and 3 as they are, others into the range.
    static const float SCALE_FACTORS[] = {1.0f,  2.0f, 3.0f,   4.0f,     1.5f,      0.0f, 0.5f,
                                          -2.0f, 4.5f, 100.0f, INFINITY, -INFINITY, NAN};
    static const float EXPECTED_SCALE_FACTORS[] = {1.0f, 2.0f, 3.0f, 4.0f, 1.5f, 1.0f, 1.0f,
                                                   1.0f, 4.0f, 4.0f, 4.0f, 1.0f, 1.0f};
    for (uint32_t index = 0; index < sizeof(SCALE_FACTORS) / sizeof(SCALE_FACTORS[0]); index += 1) {
        GlyphAtlas atlas = {};
        GlyphAtlas expected = {};
        glyph_atlas_create(&atlas, {}, TEST_FONT_SIZE, SCALE_FACTORS[index], 1.0f);
        glyph_atlas_create(&expected, {}, TEST_FONT_SIZE, EXPECTED_SCALE_FACTORS[index], 1.0f);
        CHECK(atlas.scale_factor == EXPECTED_SCALE_FACTORS[index] && atlases_have_equal_metrics(&atlas, &expected));
        CHECK(atlases_draw_equal_letters(&atlas, &expected));
        for (uint32_t cluster_index = 0; cluster_index < TEST_CLUSTER_COUNT; cluster_index += 1) {
            uint32_t cell_count = TEST_CLUSTERS[cluster_index].cell_count;
            AtlasGlyph glyph = glyph_atlas_get(&atlas, string_from_c_string(TEST_CLUSTERS[cluster_index].text), cell_count,
                                               (FontStyle)(cluster_index % STYLE_COUNT));
            CHECK(glyph.width > 0 && glyph_is_valid(&atlas, glyph, cell_count));
        }
        glyph_atlas_destroy(&atlas);
        glyph_atlas_destroy(&expected);
    }

    // Row height factors.
    static const float ROW_HEIGHT_FACTORS[] = {1.0f,  4.0f,    2.5f,     0.0f,      0.99f, -1.0f,
                                               4.01f, 1000.0f, INFINITY, -INFINITY, NAN};
    static const float EXPECTED_ROW_HEIGHT_FACTORS[] = {1.0f, 4.0f, 2.5f, 1.0f, 1.0f, 1.0f, 4.0f, 4.0f, 4.0f, 1.0f, 1.0f};
    for (uint32_t index = 0; index < sizeof(ROW_HEIGHT_FACTORS) / sizeof(ROW_HEIGHT_FACTORS[0]); index += 1) {
        GlyphAtlas atlas = {};
        GlyphAtlas expected = {};
        glyph_atlas_create(&atlas, {}, TEST_FONT_SIZE, 2.0f, ROW_HEIGHT_FACTORS[index]);
        glyph_atlas_create(&expected, {}, TEST_FONT_SIZE, 2.0f, EXPECTED_ROW_HEIGHT_FACTORS[index]);
        CHECK(atlases_have_equal_metrics(&atlas, &expected) && atlases_draw_equal_letters(&atlas, &expected));
        glyph_atlas_destroy(&atlas);
        glyph_atlas_destroy(&expected);
    }

    // The largest cell there is: every limit at once.
    GlyphAtlas huge = {};
    glyph_atlas_create(&huge, {}, 1.0e9f, 1.0e9f, 1.0e9f);
    CHECK(huge.font_size == FONT_SIZE_MAXIMUM && huge.scale_factor == GLYPH_ATLAS_SCALE_FACTOR_MAXIMUM);
    CHECK(huge.cell_width <= (float)GLYPH_ATLAS_CELL_WIDTH_LIMIT &&
          huge.cell_height <= (float)GLYPH_ATLAS_CELL_HEIGHT_LIMIT);
    CHECK(huge.cell_width >= 200.0f && huge.cell_height >= 1500.0f);
    CHECK(huge.baseline > 0.0f && huge.baseline < huge.cell_height &&
          huge.underline_offset + huge.stroke_thickness <= huge.cell_height);
    static const TestCluster HUGE_CLUSTERS[] = {
        {"M", 1}, {"g", 1}, {"\xE4\xB8\xAD", 2}, {"\xF0\x9F\x98\x80", 2}, {"\xEF\xB7\xBD", 1}, {"W", 2},
    };
    for (uint32_t index = 0; index < 6; index += 1) {
        AtlasGlyph glyph = glyph_atlas_get(&huge, string_from_c_string(HUGE_CLUSTERS[index].text),
                                           HUGE_CLUSTERS[index].cell_count, (FontStyle)(index % STYLE_COUNT));
        CHECK(glyph.width > 0 && glyph_is_valid(&huge, glyph, HUGE_CLUSTERS[index].cell_count) && !huge.is_full);
    }
    CHECK(texture_is_valid(&huge.coverage) && texture_is_valid(&huge.color));
    glyph_atlas_destroy(&huge);
    arena_destroy(&arena);
}

static void test_bad_input() {
    Arena arena = arena_create(1 << 20);
    GlyphAtlas atlas = {};
    glyph_atlas_create(&atlas, {}, TEST_FONT_SIZE, 2.0f, 1.0f);

    // No text: no ink, and nothing the atlas would hold or count.
    AtlasGlyph empty = glyph_atlas_get(&atlas, {}, 1, FontStyle::Regular);
    CHECK(glyph_has_no_ink(empty) && !empty.is_left_out);
    empty = glyph_atlas_get(&atlas, {nullptr, 0}, 0, (FontStyle)77);
    CHECK(glyph_has_no_ink(empty) && !empty.is_left_out);
    empty = glyph_atlas_get(&atlas, text_in_block(&arena, {}), 2, FontStyle::Bold);
    CHECK(glyph_has_no_ink(empty) && !empty.is_left_out);
    CHECK(atlas.glyph_count == 0 && atlas.used_glyph_count == 0 && !atlas.is_full && !atlas.is_frame_incomplete);

    // A cell count outside 1 and 2 is taken as the nearer of them, a style that is none as Regular.
    static const char *const TEXTS[] = {"A", "\xE4\xB8\xAD", "\xF0\x9F\x98\x80", "e\xCC\x81"};
    for (uint32_t index = 0; index < 4; index += 1) {
        String text = string_from_c_string(TEXTS[index]);
        AtlasGlyph in_one_cell = glyph_atlas_get(&atlas, text, 1, FontStyle::Regular);
        AtlasGlyph in_two_cells = glyph_atlas_get(&atlas, text, 2, FontStyle::Regular);
        uint32_t glyph_count = atlas.glyph_count;
        CHECK(in_one_cell.width > 0 && in_two_cells.width > 0 && !glyphs_are_equal(in_one_cell, in_two_cells));
        CHECK(glyphs_are_equal(glyph_atlas_get(&atlas, text, 0, FontStyle::Regular), in_one_cell));
        CHECK(glyphs_are_equal(glyph_atlas_get(&atlas, text, 3, FontStyle::Regular), in_two_cells));
        CHECK(glyphs_are_equal(glyph_atlas_get(&atlas, text, 1000000, FontStyle::Regular), in_two_cells));
        CHECK(glyphs_are_equal(glyph_atlas_get(&atlas, text, UINT32_MAX, FontStyle::Regular), in_two_cells));
        CHECK(glyphs_are_equal(glyph_atlas_get(&atlas, text, 1, FontStyle::Count), in_one_cell));
        CHECK(glyphs_are_equal(glyph_atlas_get(&atlas, text, 2, (FontStyle)5), in_two_cells));
        CHECK(glyphs_are_equal(glyph_atlas_get(&atlas, text, 1, (FontStyle)255), in_one_cell));
        CHECK(atlas.glyph_count == glyph_count);
    }

    // Every byte alone, in both cell counts: a glyph or none, never a fault. The bytes that are not
    // UTF-8 show the replacement character.
    AtlasGlyph replacement = glyph_atlas_get(&atlas, string_literal("\xEF\xBF\xBD"), 1, FontStyle::Regular);
    uint64_t replacement_hash = glyph_image_hash(&atlas, replacement);
    CHECK(replacement.width > 0 && glyph_is_valid(&atlas, replacement, 1));
    bool is_valid = true;
    bool is_replaced = true;
    for (uint32_t value = 0; value < 256; value += 1) {
        uint8_t byte = (uint8_t)value;
        for (uint32_t cell_count = 1; cell_count <= 2; cell_count += 1) {
            AtlasGlyph glyph = glyph_atlas_get(&atlas, text_in_block(&arena, {&byte, 1}), cell_count, FontStyle::Regular);
            is_valid = is_valid && glyph_is_valid(&atlas, glyph, cell_count) && !glyph.is_left_out;
            if (value >= 0x80 && cell_count == 1) {
                is_replaced = is_replaced && glyph_image_hash(&atlas, glyph) == replacement_hash;
            }
            if (value < 0x20) is_valid = is_valid && glyph.width == 0;
        }
    }
    CHECK(is_valid);
    CHECK(is_replaced);
    arena_rewind(&arena, 0);

    // Sequences that are not UTF-8, or not text: cut off, overlong, surrogates, beyond Unicode,
    // noncharacters, lone marks and joiners, unpaired regional indicator, controls of all kinds.
    static const char *const MALFORMED_TEXTS[] = {
        "\xE4\xB8",         "\xE4",
        "\xF0\x9F\x98",     "\xF0\x9F",
        "\xC0\x80",         "\xE0\x80\x80",
        "\xED\xA0\x80",     "\xED\xBF\xBF",
        "\xF4\x90\x80\x80", "\xF8\x88\x80\x80\x80",
        "\xFE\xFF",         "\x80\x80\x80\x80",
        "x\xFFz",           "\xEF\xBF\xBE",
        "\xEF\xBF\xBF",     "\xF4\x8F\xBF\xBF",
        "\xCC\x81",         "\xE2\x80\x8D",
        "\xEF\xB8\x8F",     "\xEF\xBB\xBF",
        "\xF0\x9F\x87\xA9", "\xE2\x80\xAE",
        "\xE2\x80\xA8",     "\xC2\x85",
        "\x1B[31m",         "\r\n",
        "\xE2\x83\xA3",     "\xF3\xA0\x81\xA7",
        "\xEF\xBF\xBC",     "\xCD\x8F",
    };
    for (uint32_t index = 0; index < sizeof(MALFORMED_TEXTS) / sizeof(MALFORMED_TEXTS[0]); index += 1) {
        for (uint32_t cell_count = 1; cell_count <= 2; cell_count += 1) {
            String text = text_in_block(&arena, string_from_c_string(MALFORMED_TEXTS[index]));
            AtlasGlyph glyph = glyph_atlas_get(&atlas, text, cell_count, (FontStyle)(index % STYLE_COUNT));
            CHECK(glyph_is_valid(&atlas, glyph, cell_count) && !glyph.is_left_out);
            CHECK(glyphs_are_equal(glyph, glyph_atlas_get(&atlas, text, cell_count, (FontStyle)(index % STYLE_COUNT))));
        }
    }
    // A text cut off in the middle of a character shows as many replacement characters as it has bytes.
    AtlasGlyph cut_off = glyph_atlas_get(&atlas, string_literal("\xE4\xB8"), 2, FontStyle::Regular);
    AtlasGlyph two_replacements = glyph_atlas_get(&atlas, string_literal("\xEF\xBF\xBD\xEF\xBF\xBD"), 2, FontStyle::Regular);
    CHECK(cut_off.width > 0 && glyph_image_hash(&atlas, cut_off) == glyph_image_hash(&atlas, two_replacements));
    arena_rewind(&arena, 0);

    // Text longer than a cluster can be: what lies beyond CLUSTER_SIZE_LIMIT is not drawn, and a
    // character that straddles the limit is left out whole.
    static const char *const LONG_TEXT_UNITS[] = {"a", "\xC3\xA9", "\xE4\xB8\xAD", "\xF0\x9F\x98\x80", "\xFF", "a\xCC\x81"};
    static const uint64_t LONG_TEXT_SIZES[] = {64, 65, 66, 67, 68, 100, 1199, 1200};
    for (uint32_t unit_index = 0; unit_index < 6; unit_index += 1) {
        String unit = string_from_c_string(LONG_TEXT_UNITS[unit_index]);
        uint8_t long_bytes[1200];
        for (uint64_t offset = 0; offset < sizeof(long_bytes); offset += 1) {
            long_bytes[offset] = unit.data[offset % unit.size];
        }
        for (uint32_t size_index = 0; size_index < 8; size_index += 1) {
            String long_text = text_in_block(&arena, {long_bytes, LONG_TEXT_SIZES[size_index]});
            // The part that is drawn ends with the last character that ends within the limit.
            uint64_t drawn_size = 0;
            while (drawn_size < long_text.size) {
                DecodedCodePoint decoded = utf8_decode(long_text.data + drawn_size, long_text.size - drawn_size);
                if (drawn_size + decoded.size > CLUSTER_SIZE_LIMIT) break;
                drawn_size += decoded.size;
            }
            AtlasGlyph drawn =
                glyph_atlas_get(&atlas, text_in_block(&arena, {long_bytes, drawn_size}), 2, FontStyle::Regular);
            uint32_t glyph_count = atlas.glyph_count;
            AtlasGlyph glyph = glyph_atlas_get(&atlas, long_text, 2, FontStyle::Regular);
            CHECK(drawn.width > 0 && glyph_is_valid(&atlas, drawn, 2));
            CHECK(glyphs_are_equal(glyph, drawn) && atlas.glyph_count == glyph_count);
            CHECK(drawn_size + 4 > CLUSTER_SIZE_LIMIT && drawn_size <= CLUSTER_SIZE_LIMIT);
            // Of three-byte characters 21 fit. A 22nd that the text itself cuts short is bytes that are
            // not UTF-8, of which one more fits.
            if (unit_index == 2) CHECK(drawn_size == (LONG_TEXT_SIZES[size_index] <= 65 ? 64u : 63u));
        }
        arena_rewind(&arena, 0);
    }
    CHECK(!atlas.is_full && !atlas.is_frame_incomplete && !glyph_atlas_needs_another_frame(&atlas));
    CHECK(texture_is_valid(&atlas.coverage) && texture_is_valid(&atlas.color));
    CHECK(atlas.glyph_count == atlas.used_glyph_count);
    glyph_atlas_destroy(&atlas);
    arena_destroy(&arena);
}

static void test_frame_index_wrap() {
    static const char *const TEXTS[] = {"A", "b", " ", "\xE4\xB8\xAD", "\xF0\x9F\x98\x80", "\xC3\xA9"};
    GlyphAtlas atlas = {};
    glyph_atlas_create(&atlas, {}, TEST_FONT_SIZE, 2.0f, 1.0f);
    CHECK(atlas.frame_index != 0);
    AtlasGlyph glyphs[6];
    for (uint32_t index = 0; index < 6; index += 1) {
        String text = string_from_c_string(TEXTS[index]);
        glyphs[index] = glyph_atlas_get(&atlas, text, text.size > 2 ? 2 : 1, FontStyle::Regular);
    }
    glyph_atlas_get(&atlas, string_literal("unused"), 1, FontStyle::Regular);
    glyph_atlas_get(&atlas, string_literal("Z"), 1, FontStyle::Regular);

    // Around the frame number that does not fit into 32 bits nothing is forgotten, nothing made
    // again, and a glyph still counts once in every frame it is used in.
    atlas.frame_index = UINT32_MAX - 3;
    for (uint32_t frame = 0; frame < 8; frame += 1) {
        uint32_t previous_frame_index = atlas.frame_index;
        glyph_atlas_begin_frame(&atlas, 0);
        CHECK(atlas.frame_index != 0 && atlas.frame_index != previous_frame_index);
        CHECK(atlas.used_glyph_count == 0 && atlas.glyph_count == 8);
        for (uint32_t repeat = 0; repeat < 2; repeat += 1) {
            for (uint32_t index = 0; index < 6; index += 1) {
                if (frame % 2 == 1 && index % 2 == 1) continue;
                String text = string_from_c_string(TEXTS[index]);
                CHECK(glyphs_are_equal(glyph_atlas_get(&atlas, text, text.size > 2 ? 2 : 1, FontStyle::Regular),
                                       glyphs[index]));
            }
        }
        CHECK(atlas.used_glyph_count == (frame % 2 == 1 ? 3u : 6u) && atlas.glyph_count == 8 && atlas.made_glyph_count == 0);
        CHECK(!atlas.is_frame_incomplete && !glyph_atlas_needs_another_frame(&atlas));
    }
    CHECK(atlas.frame_index < 100);
    glyph_atlas_destroy(&atlas);
}

static void test_zero_value_atlas() {
    GlyphAtlas atlas = {};
    CHECK(!glyph_atlas_needs_another_frame(&atlas));
    AtlasGlyph glyph = glyph_atlas_get(&atlas, string_literal("A"), 1, FontStyle::Regular);
    CHECK(glyph_has_no_ink(glyph));
    glyph = glyph_atlas_get(&atlas, string_literal("\xE4\xB8\xAD"), 2, FontStyle::Bold);
    CHECK(glyph_has_no_ink(glyph) && glyph.is_left_out && atlas.is_full);
    CHECK(glyph_has_no_ink(glyph_atlas_get(&atlas, {}, 1, FontStyle::Regular)));
    CHECK(!glyph_atlas_needs_another_frame(&atlas));
    for (uint32_t frame = 0; frame < 3; frame += 1) {
        glyph_atlas_begin_frame(&atlas, frame == 0 ? 0 : UINT64_MAX);
        CHECK(glyph_has_no_ink(glyph_atlas_get(&atlas, string_literal("A"), 1, FontStyle::Regular)));
        CHECK(glyph_has_no_ink(glyph_atlas_get(&atlas, string_literal("B"), 1, FontStyle::Italic)));
        CHECK(glyph_has_no_ink(glyph_atlas_get(&atlas, string_literal("\xE4\xB8\xAD"), 2, FontStyle::Bold)));
        CHECK(glyph_has_no_ink(glyph_atlas_get(&atlas, string_literal("\xF0\x9F\x98\x80"), 2, FontStyle::Bold)));
        CHECK(!glyph_atlas_needs_another_frame(&atlas) || atlas.is_frame_incomplete);
    }
    glyph_atlas_destroy(&atlas);
    CHECK(atlas.glyph_count == 0 && atlas.frame_index == 0 && !atlas.is_full);
    glyph_atlas_destroy(&atlas);
}

// The clusters of the randomized tests: a code point in one of four styles and in one or two cells.
static const uint32_t UNIVERSE_RANGES[][2] = {
    {0x20, 95}, {0xA0, 96}, {0x391, 24}, {0x4E00, 64}, {0xAC00, 32}, {0x1F600, 32}, {0x2500, 16},
};
constexpr uint32_t UNIVERSE_RANGE_COUNT = sizeof(UNIVERSE_RANGES) / sizeof(UNIVERSE_RANGES[0]);
constexpr uint32_t UNIVERSE_CODE_POINT_COUNT = 95 + 96 + 24 + 64 + 32 + 32 + 16;
constexpr uint32_t UNIVERSE_KEY_COUNT = UNIVERSE_CODE_POINT_COUNT * STYLE_COUNT * 2;

static uint32_t universe_code_point(uint32_t index) {
    for (uint32_t range = 0; range < UNIVERSE_RANGE_COUNT; range += 1) {
        if (index < UNIVERSE_RANGES[range][1]) return UNIVERSE_RANGES[range][0] + index;
        index -= UNIVERSE_RANGES[range][1];
    }
    ASSERT(false);
    return 0;
}

static AtlasGlyph universe_get(GlyphAtlas *atlas, uint32_t key, Arena *arena) {
    uint8_t bytes[4];
    String text = text_of_code_point(universe_code_point(key / (STYLE_COUNT * 2)), bytes);
    if (arena != nullptr) text = text_in_block(arena, text);
    return glyph_atlas_get(atlas, text, 1 + key % 2, (FontStyle)(key / 2 % STYLE_COUNT));
}

struct ModelGlyph {
    bool is_held;
    bool has_reference;
    uint32_t last_used_frame;
    uint64_t reference_hash;
};

// Budgets, frames and repeated requests against a model that knows what the header promises: a
// glyph is made when it is new and the frame may still make one, is then held, counts as used once
// per frame, and always shows what an atlas that was asked nothing else shows.
static void test_random_frames_against_model() {
    Arena arena = arena_create(16 << 20);
    uint32_t round_count = memory_is_guarded() ? 40 : 400;
    for (uint64_t seed = 1; seed <= 3; seed += 1) {
        uint64_t state = seed;
        float font_size = seed == 1 ? 7.0f : 11.0f;
        float scale_factor = seed == 3 ? 2.0f : 1.0f;
        GlyphAtlas atlas = {};
        GlyphAtlas reference = {};
        glyph_atlas_create(&atlas, {}, font_size, scale_factor, 1.0f);
        glyph_atlas_create(&reference, {}, font_size, scale_factor, 1.0f);
        RendererTexture coverage = renderer_texture_create(&atlas.coverage);
        RendererTexture color = renderer_texture_create(&atlas.color);
        ModelGlyph *model = arena_allocate_array<ModelGlyph>(&arena, UNIVERSE_KEY_COUNT);
        uint64_t arena_mark = arena.used_size;
        uint32_t held_count = 0;
        uint32_t model_frame = 1;
        for (uint32_t round = 0; round < round_count; round += 1) {
            uint64_t failure_count = test_failure_count;
            uint32_t budget_choice = random_below(&state, 10);
            uint64_t budget = budget_choice < 5 ? UINT64_MAX : (budget_choice < 8 ? 0 : 3600ull * 1000000000ull);
            // The first round runs in the frame the atlas was created with, which has no budget.
            if (round > 0) {
                glyph_atlas_begin_frame(&atlas, budget);
                model_frame += 1;
            } else {
                budget = UINT64_MAX;
            }
            CHECK(atlas.glyph_count == held_count && atlas.used_glyph_count == 0);
            uint32_t used_count = 0;
            uint32_t made_count = 0;
            bool is_incomplete = false;
            uint32_t request_count = random_below(&state, 150);
            uint32_t hot_start = random_below(&state, UNIVERSE_KEY_COUNT);
            uint32_t mismatch_count = 0;
            for (uint32_t request = 0; request < request_count; request += 1) {
                // Mostly from a window of keys, so that requests repeat within a frame and across frames.
                uint32_t key = random_below(&state, 4) == 0 ? random_below(&state, UNIVERSE_KEY_COUNT)
                                                            : (hot_start + random_below(&state, 40)) % UNIVERSE_KEY_COUNT;
                ModelGlyph *expected = &model[key];
                if (!expected->has_reference) {
                    AtlasGlyph reference_glyph = universe_get(&reference, key, nullptr);
                    expected->reference_hash = glyph_image_hash(&reference, reference_glyph);
                    expected->has_reference = true;
                    if (!glyph_is_valid(&reference, reference_glyph, 1 + key % 2)) mismatch_count += 1;
                }
                bool is_made = false;
                if (!expected->is_held) {
                    is_made = !is_incomplete && (budget != 0 || made_count == 0);
                    if (is_made) {
                        expected->is_held = true;
                        held_count += 1;
                        made_count += 1;
                    } else {
                        is_incomplete = true;
                    }
                }
                if (expected->is_held && expected->last_used_frame != model_frame) {
                    expected->last_used_frame = model_frame;
                    used_count += 1;
                }
                AtlasGlyph glyph = universe_get(&atlas, key, &arena);
                if (expected->is_held) {
                    if (glyph.is_left_out || glyph_image_hash(&atlas, glyph) != expected->reference_hash) {
                        mismatch_count += 1;
                    }
                } else if (!glyph.is_left_out || !glyph_has_no_ink(glyph)) {
                    mismatch_count += 1;
                }
                if (atlas.glyph_count != held_count || atlas.used_glyph_count != used_count ||
                    atlas.made_glyph_count != made_count || atlas.is_frame_incomplete != is_incomplete || atlas.is_full) {
                    mismatch_count += 1;
                }
                if (random_below(&state, 64) == 0) {
                    renderer_texture_copy(&coverage, &atlas.coverage);
                    renderer_texture_copy(&color, &atlas.color);
                    if (!renderer_texture_matches(&coverage, &atlas.coverage) ||
                        !renderer_texture_matches(&color, &atlas.color)) {
                        mismatch_count += 1;
                    }
                }
            }
            CHECK(mismatch_count == 0);
            CHECK(glyph_atlas_needs_another_frame(&atlas) == is_incomplete);
            CHECK(texture_is_valid(&atlas.coverage) && texture_is_valid(&atlas.color));
            arena_rewind(&arena, arena_mark);
            if (test_failure_count != failure_count) {
                printf("test_random_frames_against_model: seed %llu round %u\n", (unsigned long long)seed, round);
            }
        }
        renderer_texture_copy(&coverage, &atlas.coverage);
        renderer_texture_copy(&color, &atlas.color);
        CHECK(renderer_texture_matches(&coverage, &atlas.coverage) && renderer_texture_matches(&color, &atlas.color));
        CHECK(held_count > 100);
        renderer_texture_destroy(&coverage);
        renderer_texture_destroy(&color);
        glyph_atlas_destroy(&atlas);
        glyph_atlas_destroy(&reference);
        arena_rewind(&arena, 0);
    }
    arena_destroy(&arena);
}

enum struct ModelHold : uint8_t {
    None,
    WithInk,
    LeftOut,
};

// A color texture that overflows again and again. The model does not predict which glyph fits; it
// holds the atlas to what follows from the header whichever fits: a glyph shows the right image or
// is left out with is_full set, nothing is left out while the texture holds fewer glyphs than fit
// into it for certain, what was left out stays so until a discard, and a discard happens exactly
// when the previous frame was full and left held glyphs unused.
static void test_random_discards_against_model() {
    constexpr uint32_t EMOJI_COUNT = 48;
    uint32_t round_count = memory_is_guarded() ? 12 : 90;
    uint64_t fresh_hashes[EMOJI_COUNT] = {};
    for (uint64_t seed = 1; seed <= 2; seed += 1) {
        uint64_t state = seed;
        GlyphAtlas atlas = {};
        glyph_atlas_create(&atlas, {}, FONT_SIZE_MAXIMUM, GLYPH_ATLAS_SCALE_FACTOR_MAXIMUM, 1.0f);
        RendererTexture renderer = renderer_texture_create(&atlas.color);
        uint32_t fitting_count = texture_fitting_count(&atlas, &atlas.color);
        ModelHold holds[EMOJI_COUNT] = {};
        uint32_t last_used_frames[EMOJI_COUNT] = {};
        uint32_t held_count = 0;
        uint32_t ink_count = 0;
        uint32_t discard_count = 0;
        uint32_t left_out_count = 0;
        bool was_full = false;
        uint32_t previous_used_count = 0;
        for (uint32_t round = 0; round < round_count; round += 1) {
            uint64_t failure_count = test_failure_count;
            uint32_t frame = round + 1;
            bool is_discarding = was_full && previous_used_count < held_count;
            glyph_atlas_begin_frame(&atlas, UINT64_MAX);
            if (is_discarding) {
                for (uint32_t index = 0; index < EMOJI_COUNT; index += 1) holds[index] = ModelHold::None;
                held_count = 0;
                ink_count = 0;
                discard_count += 1;
            }
            CHECK(atlas.glyph_count == held_count && !atlas.is_full && atlas.used_glyph_count == 0);
            // Frames that ask for little, so that glyphs go unused, and frames that ask for too much.
            uint32_t request_count = 1 + random_below(&state, random_below(&state, 3) == 0 ? EMOJI_COUNT : fitting_count);
            uint32_t window_start = random_below(&state, EMOJI_COUNT);
            uint32_t used_count = 0;
            uint32_t mismatch_count = 0;
            bool is_full = false;
            for (uint32_t request = 0; request < request_count; request += 1) {
                uint32_t index = (window_start + request * 7) % EMOJI_COUNT;
                uint8_t bytes[4];
                String text = text_of_code_point(0x1F600 + index, bytes);
                if (fresh_hashes[index] == 0) {
                    fresh_hashes[index] = fresh_glyph_image_hash(FONT_SIZE_MAXIMUM, GLYPH_ATLAS_SCALE_FACTOR_MAXIMUM, text,
                                                                 2, FontStyle::Regular);
                }
                AtlasGlyph glyph = glyph_atlas_get(&atlas, text, 2, FontStyle::Regular);
                if (holds[index] == ModelHold::None) {
                    holds[index] = glyph.is_left_out ? ModelHold::LeftOut : ModelHold::WithInk;
                    held_count += 1;
                    if (glyph.is_left_out && ink_count < fitting_count) mismatch_count += 1;
                    if (!glyph.is_left_out) ink_count += 1;
                }
                if (holds[index] == ModelHold::LeftOut) {
                    is_full = true;
                    left_out_count += 1;
                    if (!glyph.is_left_out || !glyph_has_no_ink(glyph) || !atlas.is_full) mismatch_count += 1;
                } else if (glyph.is_left_out || !glyph.is_color || !glyph_is_valid(&atlas, glyph, 2) ||
                           glyph_image_hash(&atlas, glyph) != fresh_hashes[index]) {
                    mismatch_count += 1;
                }
                if (last_used_frames[index] != frame) {
                    last_used_frames[index] = frame;
                    used_count += 1;
                }
                if (atlas.is_full != is_full || atlas.glyph_count != held_count || atlas.used_glyph_count != used_count) {
                    mismatch_count += 1;
                }
            }
            CHECK(mismatch_count == 0);
            CHECK(!atlas.is_frame_incomplete &&
                  glyph_atlas_needs_another_frame(&atlas) == (is_full && used_count < held_count));
            CHECK(texture_is_valid(&atlas.color));
            // The renderer copies after some frames only, so also across a discard and what follows it.
            if (random_below(&state, 3) == 0) {
                renderer_texture_copy(&renderer, &atlas.color);
                CHECK(renderer_texture_matches(&renderer, &atlas.color));
            }
            was_full = is_full;
            previous_used_count = used_count;
            if (test_failure_count != failure_count) {
                printf("test_random_discards_against_model: seed %llu round %u\n", (unsigned long long)seed, round);
            }
        }
        CHECK(memory_is_guarded() || (discard_count >= 3 && left_out_count >= 10));
        renderer_texture_copy(&renderer, &atlas.color);
        CHECK(renderer_texture_matches(&renderer, &atlas.color));
        renderer_texture_destroy(&renderer);
        glyph_atlas_destroy(&atlas);
    }
}

// The times by the clock are printed; a CHECK judges the processor time of this thread.
struct Timing {
    uint64_t total_nanoseconds;
    uint64_t largest_nanoseconds;
    uint64_t first_nanoseconds;
    uint64_t total_thread_nanoseconds;
    uint64_t largest_thread_nanoseconds;
    uint32_t count;
};

static void timing_add(Timing *timing, TestTimes times) {
    if (timing->count == 0) timing->first_nanoseconds = times.clock_nanoseconds;
    timing->total_nanoseconds += times.clock_nanoseconds;
    timing->largest_nanoseconds = maximum(timing->largest_nanoseconds, times.clock_nanoseconds);
    timing->total_thread_nanoseconds += times.thread_nanoseconds;
    timing->largest_thread_nanoseconds = maximum(timing->largest_thread_nanoseconds, times.thread_nanoseconds);
    timing->count += 1;
}

static void timing_print(const char *name, Timing timing) {
    printf("measure: %s: %.1f us per glyph over %u glyphs, the first %.1f us, the slowest %.1f us\n", name,
           (double)timing.total_nanoseconds / maximum(timing.count, 1u) / 1000.0, timing.count,
           (double)timing.first_nanoseconds / 1000.0, (double)timing.largest_nanoseconds / 1000.0);
}

// Times the first request of `count` code points from `first_code_point` on.
static Timing atlas_time_new_glyphs(GlyphAtlas *atlas, uint32_t first_code_point, uint32_t count, uint32_t cell_count,
                                    FontStyle style) {
    Timing timing = {};
    for (uint32_t index = 0; index < count; index += 1) {
        uint8_t bytes[4];
        String text = text_of_code_point(first_code_point + index, bytes);
        uint32_t glyph_count = atlas->glyph_count;
        TestTimes start = test_times_now();
        AtlasGlyph glyph = glyph_atlas_get(atlas, text, cell_count, style);
        TestTimes times = test_times_since(start);
        if (atlas->glyph_count == glyph_count + 1 && glyph.width > 0) timing_add(&timing, times);
    }
    return timing;
}

static void test_measurements() {
    bool is_bounded = !memory_is_guarded();
    uint32_t reduction = memory_is_guarded() ? 20 : 1;

    // Physical memory: of the process before and after, so the caches of Core Text count as well.
    uint64_t memory_start = process_physical_memory();
    TestTimes create_start = test_times_now();
    GlyphAtlas atlas = {};
    glyph_atlas_create(&atlas, {}, TEST_FONT_SIZE, 2.0f, 1.0f);
    TestTimes create_times = test_times_since(create_start);
    uint64_t create_nanoseconds = create_times.clock_nanoseconds;
    uint64_t memory_created = process_physical_memory();
    uint32_t held_glyph_count = 10000 / reduction;
    Timing ideographs = atlas_time_new_glyphs(&atlas, 0x4E00, held_glyph_count, 2, FontStyle::Regular);
    uint64_t memory_filled = process_physical_memory();
    uint64_t texture_size = (uint64_t)atlas.coverage.width * atlas.coverage.height;
    CHECK(atlas.glyph_count == held_glyph_count && ideographs.count == held_glyph_count && !atlas.is_full);
    printf("measure: physical memory of the process grew by %llu KB when a fresh atlas was created (13 pt, scale 2) "
           "and by %llu KB more when it held %u CJK glyphs; of that the coverage texture is %u rows = %llu KB, "
           "clusters and index about %llu KB\n",
           (unsigned long long)((memory_created - minimum(memory_start, memory_created)) / 1024),
           (unsigned long long)((memory_filled - minimum(memory_created, memory_filled)) / 1024), held_glyph_count,
           atlas.coverage.height, (unsigned long long)(texture_size / 1024),
           (unsigned long long)((atlas.clusters.count * sizeof(AtlasCluster) + atlas.cluster_index.slot_count * 12) / 1024));
    CHECK(!is_bounded || memory_filled - minimum(memory_created, memory_filled) < 512ull << 20);
    create_start = test_times_now();
    GlyphAtlas second = {};
    glyph_atlas_create(&second, {}, TEST_FONT_SIZE, 2.0f, 1.0f);
    TestTimes second_create_times = test_times_since(create_start);
    uint64_t second_create_nanoseconds = second_create_times.clock_nanoseconds;
    glyph_atlas_destroy(&second);
    printf("measure: glyph_atlas_create: %.2f ms for the first atlas of the process, %.2f ms for another\n",
           (double)create_nanoseconds / 1.0e6, (double)second_create_nanoseconds / 1.0e6);
    CHECK(!is_bounded ||
          (create_times.thread_nanoseconds < 1000000000 && second_create_times.thread_nanoseconds < 50000000));

    // New glyphs, none of which this process has drawn before. The first of each kind pays for a
    // font: the four styles, a CJK font, the emoji font.
    Timing ascii = {};
    for (uint32_t style_index = 0; style_index < STYLE_COUNT; style_index += 1) {
        Timing style_timing = atlas_time_new_glyphs(&atlas, 0x21, 94, 1, (FontStyle)style_index);
        if (style_index == 0) ascii.first_nanoseconds = style_timing.first_nanoseconds;
        ascii.total_nanoseconds += style_timing.total_nanoseconds;
        ascii.largest_nanoseconds = maximum(ascii.largest_nanoseconds, style_timing.largest_nanoseconds);
        ascii.total_thread_nanoseconds += style_timing.total_thread_nanoseconds;
        ascii.largest_thread_nanoseconds =
            maximum(ascii.largest_thread_nanoseconds, style_timing.largest_thread_nanoseconds);
        ascii.count += style_timing.count;
    }
    Timing hangul = atlas_time_new_glyphs(&atlas, 0xAC00, 2000 / reduction, 2, FontStyle::Regular);
    Timing emoji = atlas_time_new_glyphs(&atlas, 0x1F300, 0x250 / reduction, 2, FontStyle::Regular);
    timing_print("first request of printable ASCII in four styles", ascii);
    timing_print("first request of a CJK ideograph", ideographs);
    timing_print("first request of a Hangul syllable", hangul);
    timing_print("first request of an emoji", emoji);
    CHECK(ascii.count == 376 && emoji.count > 0x100 / reduction && !atlas.is_full);
    // Gross bounds only: 50 times what the header says a glyph costs.
    CHECK(!is_bounded || (ascii.total_thread_nanoseconds / ascii.count < 5000000 &&
                          ideographs.total_thread_nanoseconds / ideographs.count < 5000000 &&
                          hangul.total_thread_nanoseconds / maximum(hangul.count, 1u) < 5000000 &&
                          emoji.total_thread_nanoseconds / emoji.count < 25000000));
    CHECK(!is_bounded || maximum(maximum(ascii.largest_thread_nanoseconds, ideographs.largest_thread_nanoseconds),
                                 maximum(hangul.largest_thread_nanoseconds, emoji.largest_thread_nanoseconds)) < 750000000);

    // Glyphs the atlas holds.
    uint64_t lookup_count = 2000000 / reduction;
    uint64_t width_sum = 0;
    TestTimes start_times = test_times_now();
    for (uint64_t index = 0; index < lookup_count; index += 1) {
        uint8_t byte = (uint8_t)('!' + index % 94);
        width_sum += glyph_atlas_get(&atlas, {&byte, 1}, 1, FontStyle::Regular).width;
    }
    TestTimes ascii_times = test_times_since(start_times);
    double ascii_nanoseconds = (double)ascii_times.clock_nanoseconds / (double)lookup_count;
    uint8_t ideograph_texts[1024][3];
    for (uint32_t index = 0; index < 1024; index += 1) {
        utf8_encode(0x4E00 + index * 7 % held_glyph_count, ideograph_texts[index], sizeof(ideograph_texts[index]));
    }
    start_times = test_times_now();
    for (uint64_t index = 0; index < lookup_count; index += 1) {
        width_sum += glyph_atlas_get(&atlas, {ideograph_texts[index % 1024], 3}, 2, FontStyle::Regular).width;
    }
    TestTimes ideograph_times = test_times_since(start_times);
    double ideograph_nanoseconds = (double)ideograph_times.clock_nanoseconds / (double)lookup_count;
    // Every glyph anew in each frame: the first request of a frame marks the glyph as used.
    uint32_t frame_count = 20000 / reduction;
    start_times = test_times_now();
    for (uint32_t frame = 0; frame < frame_count; frame += 1) {
        glyph_atlas_begin_frame(&atlas, UINT64_MAX);
        for (uint8_t byte = 0x21; byte < 0x7F; byte += 1) {
            width_sum += glyph_atlas_get(&atlas, {&byte, 1}, 1, FontStyle::Regular).width;
        }
    }
    TestTimes first_use_times = test_times_since(start_times);
    double first_use_nanoseconds = (double)first_use_times.clock_nanoseconds / (double)(frame_count * 94);
    CHECK(width_sum > 0);
    printf("measure: glyph_atlas_get of a held glyph: ASCII %.1f ns, ASCII first in its frame (with "
           "glyph_atlas_begin_frame per 94) %.1f ns, CJK %.1f ns per call\n",
           ascii_nanoseconds, first_use_nanoseconds, ideograph_nanoseconds);
    CHECK(!is_bounded || ((double)ascii_times.thread_nanoseconds / (double)lookup_count < 1000.0 &&
                          (double)first_use_times.thread_nanoseconds / (double)(frame_count * 94) < 1000.0 &&
                          (double)ideograph_times.thread_nanoseconds / (double)lookup_count < 5000.0));
    glyph_atlas_destroy(&atlas);

    // The largest glyphs there are.
    GlyphAtlas huge = {};
    glyph_atlas_create(&huge, {}, FONT_SIZE_MAXIMUM, GLYPH_ATLAS_SCALE_FACTOR_MAXIMUM,
                       GLYPH_ATLAS_ROW_HEIGHT_FACTOR_MAXIMUM);
    glyph_atlas_get(&huge, string_literal("A"), 1, FontStyle::Regular);
    glyph_atlas_get(&huge, string_literal("\xE4\xB8\x80"), 2, FontStyle::Regular);
    glyph_atlas_get(&huge, string_literal("\xF0\x9F\x8C\x80"), 2, FontStyle::Regular);
    Timing huge_ascii = atlas_time_new_glyphs(&huge, 0x42, 24, 1, FontStyle::Regular);
    Timing huge_ideographs = atlas_time_new_glyphs(&huge, 0x4E01, 24, 2, FontStyle::Regular);
    Timing huge_emoji = atlas_time_new_glyphs(&huge, 0x1F600, 12, 2, FontStyle::Regular);
    printf("measure: at 96 pt, scale 4 and row height factor 4, a cell of %.0f x %.0f pixels:\n", (double)huge.cell_width,
           (double)huge.cell_height);
    timing_print("  first request of an ASCII letter", huge_ascii);
    timing_print("  first request of a CJK ideograph", huge_ideographs);
    timing_print("  first request of an emoji", huge_emoji);
    CHECK(!is_bounded || maximum(maximum(huge_ascii.largest_thread_nanoseconds, huge_ideographs.largest_thread_nanoseconds),
                                 huge_emoji.largest_thread_nanoseconds) < 2000000000);

    // A discard of an atlas whose coverage texture has grown.
    for (uint32_t index = 0; index < 400 / reduction; index += 1) {
        uint8_t bytes[4];
        glyph_atlas_get(&huge, text_of_code_point(0x5000 + index, bytes), 2, FontStyle::Regular);
    }
    uint32_t grown_height = huge.coverage.height;
    huge.is_full = true;
    huge.used_glyph_count = 0;
    uint64_t start = time_now_nanoseconds();
    glyph_atlas_begin_frame(&huge, UINT64_MAX);
    uint64_t discard_nanoseconds = time_now_nanoseconds() - start;
    CHECK(huge.glyph_count == 0 && huge.coverage.height == GLYPH_ATLAS_HEIGHT_MINIMUM);
    start = time_now_nanoseconds();
    glyph_atlas_begin_frame(&huge, UINT64_MAX);
    uint64_t begin_nanoseconds = time_now_nanoseconds() - start;
    printf("measure: glyph_atlas_begin_frame: %.2f us; when it discards an atlas whose coverage texture is %u rows high: "
           "%.2f ms\n",
           (double)begin_nanoseconds / 1000.0, grown_height, (double)discard_nanoseconds / 1.0e6);
    glyph_atlas_destroy(&huge);
}

int32_t main() {
    // First, while no other test has made Core Text load a font or a glyph.
    test_measurements();
    test_metrics();
    test_ink_inside_allowed_area();
    test_space_has_no_ink();
    test_ink_widths();
    test_styles_differ();
    test_wide_clusters();
    test_combining_marks();
    test_fitting();
    test_same_request_twice();
    test_glyphs_do_not_overlap();
    test_changed_rectangles();
    test_texture_growth();
    test_cluster_limit();
    test_coverage_texture_limit();
    test_color_texture_limit();
    test_budget();
    test_font_fallback();
    test_limits_of_sizes();
    test_bad_input();
    test_frame_index_wrap();
    test_zero_value_atlas();
    test_random_frames_against_model();
    test_random_discards_against_model();
    return test_finish("render_atlas");
}
