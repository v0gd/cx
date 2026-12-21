#include "render/glyph_atlas.h"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <CoreText/CoreText.h>
#include <math.h>

#include "text/unicode.h"
#include "text/utf8.h"

constexpr uint32_t BITMAP_CELL_COUNT = GLYPH_ATLAS_CELL_COUNT_LIMIT + 2;
constexpr uint32_t BITMAP_TEXEL_SIZE = 4;
constexpr uint32_t BITMAP_ALPHA_INDEX = 3;

static_assert(BITMAP_CELL_COUNT * GLYPH_ATLAS_CELL_WIDTH_LIMIT <= GLYPH_ATLAS_COVERAGE_WIDTH &&
                  BITMAP_CELL_COUNT * GLYPH_ATLAS_CELL_WIDTH_LIMIT <= GLYPH_ATLAS_COLOR_WIDTH,
              "the widest glyph fits into an empty shelf");
static_assert(GLYPH_ATLAS_CELL_HEIGHT_LIMIT <= GLYPH_ATLAS_COVERAGE_HEIGHT_LIMIT &&
                  GLYPH_ATLAS_CELL_HEIGHT_LIMIT <= GLYPH_ATLAS_COLOR_HEIGHT_LIMIT,
              "the tallest glyph fits into an empty texture");
static_assert(GLYPH_ATLAS_CLUSTER_SIZE_LIMIT == CLUSTER_SIZE_LIMIT && CLUSTER_SIZE_LIMIT <= UINT8_MAX,
              "AtlasCluster holds the bytes of a cluster and their count as uint8_t");
static_assert(GLYPH_ATLAS_COVERAGE_WIDTH <= 1u << 16 && GLYPH_ATLAS_COVERAGE_HEIGHT_LIMIT <= 1u << 16 &&
                  GLYPH_ATLAS_COLOR_WIDTH <= 1u << 16 && GLYPH_ATLAS_COLOR_HEIGHT_LIMIT <= 1u << 16,
              "AtlasGlyph holds texels as uint16_t");

constexpr uint64_t FONT_FAMILY_SIZE_LIMIT = 255;
constexpr uint32_t PRINTABLE_ASCII_FIRST = 0x20;
constexpr uint32_t PRINTABLE_ASCII_COUNT = 95;
// Points. Fonts give advances in whole font units, so those of a monospaced font are equal exactly.
constexpr double MONOSPACED_ADVANCE_TOLERANCE = 0.001;
// Of the font size, for a family whose regular font cannot be measured.
constexpr double CELL_ADVANCE_FALLBACK = 0.6;
constexpr double SYNTHESIZED_ITALIC_SLANT = 0.2;
// Percent of the font size, drawn around the outline: about what separates Menlo Bold from Menlo.
constexpr double SYNTHESIZED_BOLD_STROKE_WIDTH = 4.5;
constexpr double FIT_SLACK_PER_CELL = 0.5;
constexpr double FIT_MINIMUM = 1.0 / 4096.0;
// Text inside a color glyph cannot be tinted later; a middle gray stays visible on dark and on light.
constexpr double COLOR_GLYPH_TEXT_GRAY = 0.5;

// A text color of each smoothing level: grays in the middle of the level.
constexpr double SMOOTHING_LEVEL_GRAYS[GLYPH_ATLAS_SMOOTHING_LEVEL_COUNT] = {0.0, 132.0 / 255.0, 186.0 / 255.0,
                                                                             224.0 / 255.0, 1.0};
// The linear value of every sRGB byte, 2^31 for 1.
constexpr uint32_t LINEAR_VALUES[256] = {
    0,          651819,     1303638,    1955458,    2607277,    3259096,    3910915,    4562735,    5214554,    5866373,
    6518192,    7186631,    7895239,    8643014,    9430550,    10258429,   11127222,   12037487,   12989770,   13984608,
    15022529,   16104049,   17229676,   18399910,   19615242,   20876155,   22183126,   23536623,   24937107,   26385033,
    27880850,   29424999,   31017918,   32660036,   34351778,   36093565,   37885809,   39728920,   41623303,   43569357,
    45567478,   47618055,   49721475,   51878121,   54088369,   56352595,   58671168,   61044455,   63472819,   65956618,
    68496209,   71091945,   73744174,   76453242,   79219492,   82043263,   84924894,   87864716,   90863062,   93920260,
    97036635,   100212510,  103448205,  106744038,  110100324,  113517375,  116995503,  120535015,  124136216,  127799411,
    131524900,  135312983,  139163956,  143078114,  147055750,  151097155,  155202618,  159372425,  163606861,  167906210,
    172270752,  176700768,  181196535,  185758328,  190386422,  195081089,  199842601,  204671226,  209567232,  214530885,
    219562450,  224662189,  229830364,  235067234,  240373058,  245748094,  251192596,  256706819,  262291016,  267945438,
    273670335,  279465956,  285332548,  291270358,  297279630,  303360608,  309513534,  315738651,  322036196,  328406411,
    334849531,  341365794,  347955435,  354618687,  361355785,  368166960,  375052444,  382012464,  389047252,  396157034,
    403342037,  410602487,  417938608,  425350625,  432838759,  440403233,  448044267,  455762081,  463556894,  471428924,
    479378388,  487405502,  495510481,  503693540,  511954891,  520294749,  528713323,  537210826,  545787467,  554443455,
    563178999,  571994306,  580889583,  589865036,  598920870,  608057290,  617274499,  626572699,  635952094,  645412884,
    654955270,  664579451,  674285628,  684073997,  693944758,  703898106,  713934238,  724053350,  734255637,  744541292,
    754910509,  765363482,  775900401,  786521460,  797226848,  808016756,  818891374,  829850890,  840895493,  852025370,
    863240709,  874541696,  885928517,  897401356,  908960400,  920605832,  932337834,  944156592,  956062285,  968055097,
    980135209,  992302801,  1004558053, 1016901145, 1029332255, 1041851563, 1054459246, 1067155481, 1079940445, 1092814315,
    1105777266, 1118829474, 1131971113, 1145202357, 1158523381, 1171934357, 1185435458, 1199026857, 1212708724, 1226481232,
    1240344551, 1254298852, 1268344303, 1282481075, 1296709336, 1311029255, 1325441000, 1339944738, 1354540636, 1369228861,
    1384009579, 1398882955, 1413849154, 1428908343, 1444060684, 1459306342, 1474645480, 1490078261, 1505604849, 1521225404,
    1536940089, 1552749066, 1568652495, 1584650537, 1600743351, 1616931098, 1633213938, 1649592028, 1666065528, 1682634595,
    1699299388, 1716060063, 1732916778, 1749869689, 1766918953, 1784064726, 1801307162, 1818646417, 1836082645, 1853616002,
    1871246640, 1888974714, 1906800376, 1924723781, 1942745079, 1960864424, 1979081967, 1997397859, 2015812252, 2034325297,
    2052937144, 2071647943, 2090457843, 2109366995, 2128375547, 2147483648,
};
constexpr uint64_t LUMINANCE_RED = 2126;
constexpr uint64_t LUMINANCE_GREEN = 7152;
constexpr uint64_t LUMINANCE_BLUE = 722;
constexpr uint64_t LUMINANCE_QUARTER = (LUMINANCE_RED + LUMINANCE_GREEN + LUMINANCE_BLUE) << 29;
// Core Graphics rounds a luminance 1e-8 of a quarter above the middle between two levels down
// (#7CB52A) and one 1e-7 above it up (#1167A4): the step lies between them.
constexpr uint64_t LUMINANCE_ROUNDING = LUMINANCE_QUARTER / 2 - LUMINANCE_QUARTER / 20000000;

uint32_t text_color_smoothing_level(uint8_t red, uint8_t green, uint8_t blue) {
    uint64_t luminance =
        LUMINANCE_RED * LINEAR_VALUES[red] + LUMINANCE_GREEN * LINEAR_VALUES[green] + LUMINANCE_BLUE * LINEAR_VALUES[blue];
    return (uint32_t)((luminance + LUMINANCE_ROUNDING) / LUMINANCE_QUARTER);
}

static float number_clamp(float value, float low, float high) {
    // Not clamp(): a NaN must become `low`.
    if (!(value >= low)) return low;
    return value > high ? high : value;
}

static double pixel_round(double value, double low, double high) {
    double rounded = floor(value + 0.5);
    if (!(rounded >= low)) return low;
    return rounded > high ? high : rounded;
}

// Whether `font` has every printable ASCII character and gives them all the same advance.
// `advance` receives the advance of '0' in points, or 0 when the font has no such glyph.
static bool font_is_monospaced(CTFontRef font, double *advance) {
    UniChar characters[PRINTABLE_ASCII_COUNT];
    CGGlyph glyphs[PRINTABLE_ASCII_COUNT] = {};
    CGSize advances[PRINTABLE_ASCII_COUNT] = {};
    for (uint32_t index = 0; index < PRINTABLE_ASCII_COUNT; index += 1) {
        characters[index] = (UniChar)(PRINTABLE_ASCII_FIRST + index);
    }
    bool has_every_glyph = CTFontGetGlyphsForCharacters(font, characters, glyphs, PRINTABLE_ASCII_COUNT);
    CTFontGetAdvancesForGlyphs(font, kCTFontOrientationHorizontal, glyphs, advances, PRINTABLE_ASCII_COUNT);
    uint32_t zero_index = '0' - PRINTABLE_ASCII_FIRST;
    *advance = glyphs[zero_index] != 0 && advances[zero_index].width > 0.0 ? advances[zero_index].width : 0.0;
    if (!has_every_glyph || *advance == 0.0) return false;
    for (uint32_t index = 0; index < PRINTABLE_ASCII_COUNT; index += 1) {
        if (!(fabs(advances[index].width - *advance) <= MONOSPACED_ADVANCE_TOLERANCE)) return false;
    }
    return true;
}

// The regular font of a family, or null when the family does not exist or is not monospaced.
static CTFontRef font_create_from_family(String font_family, double font_size, double *advance) {
    if (font_family.size == 0 || font_family.size > FONT_FAMILY_SIZE_LIMIT) return nullptr;
    CFStringRef family = CFStringCreateWithBytes(kCFAllocatorDefault, font_family.data, (CFIndex)font_family.size,
                                                 kCFStringEncodingUTF8, false);
    if (family == nullptr) return nullptr;
    const void *keys[] = {kCTFontFamilyNameAttribute};
    const void *values[] = {family};
    CFDictionaryRef attributes = CFDictionaryCreate(kCFAllocatorDefault, keys, values, 1, &kCFTypeDictionaryKeyCallBacks,
                                                    &kCFTypeDictionaryValueCallBacks);
    CTFontDescriptorRef descriptor = CTFontDescriptorCreateWithAttributes(attributes);
    // Without a mandatory attribute Core Text answers every unknown family with Helvetica.
    CFSetRef mandatory_attributes = CFSetCreate(kCFAllocatorDefault, keys, 1, &kCFTypeSetCallBacks);
    CTFontDescriptorRef matching_descriptor = CTFontDescriptorCreateMatchingFontDescriptor(descriptor, mandatory_attributes);
    CTFontRef font = nullptr;
    if (matching_descriptor != nullptr) {
        font = CTFontCreateWithFontDescriptor(matching_descriptor, font_size, nullptr);
        CFRelease(matching_descriptor);
    }
    CFRelease(mandatory_attributes);
    CFRelease(descriptor);
    CFRelease(attributes);
    CFRelease(family);
    if (font != nullptr && !font_is_monospaced(font, advance)) {
        CFRelease(font);
        font = nullptr;
    }
    return font;
}

constexpr CTFontSymbolicTraits STYLE_TRAITS = kCTFontTraitBold | kCTFontTraitItalic;

// The font that Core Text finds for a family and `traits`, in the size of `regular`. It may be of
// another family or lack the traits.
static CTFontRef font_create_from_family_traits(CFStringRef family, CTFontRef regular, CTFontSymbolicTraits traits) {
    int32_t traits_value = (int32_t)traits;
    CFNumberRef traits_number = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &traits_value);
    const void *trait_keys[] = {kCTFontSymbolicTrait};
    const void *trait_values[] = {traits_number};
    CFDictionaryRef trait_dictionary = CFDictionaryCreate(kCFAllocatorDefault, trait_keys, trait_values, 1,
                                                          &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const void *keys[] = {kCTFontFamilyNameAttribute, kCTFontTraitsAttribute};
    const void *values[] = {family, trait_dictionary};
    CFDictionaryRef attributes = CFDictionaryCreate(kCFAllocatorDefault, keys, values, 2, &kCFTypeDictionaryKeyCallBacks,
                                                    &kCFTypeDictionaryValueCallBacks);
    CTFontDescriptorRef descriptor = CTFontDescriptorCreateWithAttributes(attributes);
    CTFontRef font = CTFontCreateWithFontDescriptor(descriptor, CTFontGetSize(regular), nullptr);
    CFRelease(descriptor);
    CFRelease(attributes);
    CFRelease(trait_dictionary);
    CFRelease(traits_number);
    return font;
}

// The font of the family of `regular` that has exactly `traits` of STYLE_TRAITS, or null when the
// family has none.
static CTFontRef font_create_with_traits(CTFontRef regular, CTFontSymbolicTraits traits) {
    CFStringRef family = CTFontCopyFamilyName(regular);
    // Core Text never frees some 700 bytes of every CTFontCreateCopyWithSymbolicTraits, so a family
    // is asked for by its name where it has one that can be asked for: the names of the system's
    // own families start with a period and are refused.
    bool is_named_family = family != nullptr && !CFStringHasPrefix(family, CFSTR("."));
    CTFontRef font = is_named_family ? font_create_from_family_traits(family, regular, traits)
                                     : CTFontCreateCopyWithSymbolicTraits(regular, 0.0, nullptr, traits, STYLE_TRAITS);
    bool is_found = font != nullptr && (CTFontGetSymbolicTraits(font) & STYLE_TRAITS) == traits;
    if (is_found && is_named_family) {
        CFStringRef found_family = CTFontCopyFamilyName(font);
        is_found = found_family != nullptr && CFEqual(found_family, family);
        if (found_family != nullptr) CFRelease(found_family);
    }
    if (!is_found && font != nullptr) {
        CFRelease(font);
        font = nullptr;
    }
    if (family != nullptr) CFRelease(family);
    return font;
}

// The font of the family of `regular` for a style. Where the family has no italic the upright font
// is slanted; where it has no bold the font returned lacks the bold trait, and font_needs_bold_stroke
// says so when a glyph is drawn.
static CTFontRef font_create_for_style(CTFontRef regular, FontStyle style) {
    if (style == FontStyle::Regular) return (CTFontRef)CFRetain(regular);
    bool is_bold = style == FontStyle::Bold || style == FontStyle::BoldItalic;
    bool is_italic = style == FontStyle::Italic || style == FontStyle::BoldItalic;
    CTFontSymbolicTraits bold_traits = is_bold ? (CTFontSymbolicTraits)kCTFontTraitBold : 0;
    CTFontSymbolicTraits italic_traits = is_italic ? (CTFontSymbolicTraits)kCTFontTraitItalic : 0;

    CTFontRef font = font_create_with_traits(regular, bold_traits | italic_traits);
    if (font != nullptr) return font;
    if (!is_italic) return (CTFontRef)CFRetain(regular);

    CTFontRef upright = is_bold ? font_create_with_traits(regular, bold_traits) : nullptr;
    if (upright == nullptr) upright = (CTFontRef)CFRetain(regular);
    CGAffineTransform slant = CGAffineTransformMake(1.0, 0.0, SYNTHESIZED_ITALIC_SLANT, 1.0, 0.0, 0.0);
    font = CTFontCreateCopyWithAttributes(upright, 0.0, &slant, nullptr);
    if (font == nullptr) return upright;
    CFRelease(upright);
    return font;
}

static bool font_needs_bold_stroke(CTFontRef font, uint32_t style_index) {
    bool is_bold = style_index == (uint32_t)FontStyle::Bold || style_index == (uint32_t)FontStyle::BoldItalic;
    return is_bold && (CTFontGetSymbolicTraits(font) & kCTFontTraitBold) == 0;
}

static void atlas_texture_mark_changed(AtlasTexture *texture, uint32_t start_x, uint32_t start_y, uint32_t end_x,
                                       uint32_t end_y) {
    bool is_empty = texture->changed_start_x >= texture->changed_end_x || texture->changed_start_y >= texture->changed_end_y;
    if (is_empty) {
        texture->changed_start_x = start_x;
        texture->changed_start_y = start_y;
        texture->changed_end_x = end_x;
        texture->changed_end_y = end_y;
        return;
    }
    texture->changed_start_x = minimum(texture->changed_start_x, start_x);
    texture->changed_start_y = minimum(texture->changed_start_y, start_y);
    texture->changed_end_x = maximum(texture->changed_end_x, end_x);
    texture->changed_end_y = maximum(texture->changed_end_y, end_y);
}

// Back to the state of a new texture: every texel zero, physical memory returned, nothing packed.
// The renderer may hold the texture at any height it had since its last copy, so every row that
// held a glyph then counts as changed: now if the texture keeps the row, otherwise when the texture
// grows back over it.
static void atlas_texture_discard(AtlasTexture *texture) {
    uint32_t used_width = texture->shelf_y > 0 ? texture->width : texture->shelf_x;
    uint32_t used_height = texture->shelf_y + texture->shelf_height;
    bool has_changes =
        texture->changed_start_x < texture->changed_end_x && texture->changed_start_y < texture->changed_end_y;
    uint32_t changed_height = has_changes ? texture->changed_end_y : 0;
    memory_discard(texture->pixels, (uint64_t)texture->width * texture->height * texture->texel_size);
    // The minimum keeps a texture that was never created at its zero value.
    texture->height = minimum(texture->height, GLYPH_ATLAS_HEIGHT_MINIMUM);
    texture->discarded_height = maximum(texture->discarded_height, maximum(used_height, changed_height));
    if (texture->discarded_height <= texture->height) texture->discarded_height = 0;
    texture->shelf_x = 0;
    texture->shelf_y = 0;
    texture->shelf_height = 0;
    if (has_changes && texture->changed_start_y < GLYPH_ATLAS_HEIGHT_MINIMUM) {
        texture->changed_end_y = minimum(texture->changed_end_y, GLYPH_ATLAS_HEIGHT_MINIMUM);
    } else {
        texture->changed_start_x = 0;
        texture->changed_start_y = 0;
        texture->changed_end_x = 0;
        texture->changed_end_y = 0;
    }
    if (used_height > 0) {
        atlas_texture_mark_changed(texture, 0, 0, used_width, minimum(used_height, GLYPH_ATLAS_HEIGHT_MINIMUM));
    }
}

static void atlas_texture_create(AtlasTexture *texture, uint32_t width, uint32_t height_limit, uint32_t texel_size) {
    texture->pixels = memory_reserve((uint64_t)width * height_limit * texel_size);
    texture->width = width;
    texture->height = GLYPH_ATLAS_HEIGHT_MINIMUM;
    texture->height_limit = height_limit;
    texture->texel_size = texel_size;
}

static void atlas_texture_destroy(AtlasTexture *texture) {
    memory_release(texture->pixels, (uint64_t)texture->width * texture->height_limit * texture->texel_size);
    *texture = {};
}

// Takes `width` by `height` texels from the current shelf, or from a new one below it when the
// current one is too short on the right. False, with the texture unchanged, when that would pass
// height_limit.
static bool atlas_texture_place(AtlasTexture *texture, uint32_t width, uint32_t height, uint32_t *x, uint32_t *y) {
    uint32_t shelf_x = texture->shelf_x;
    uint32_t shelf_y = texture->shelf_y;
    uint32_t shelf_height = texture->shelf_height;
    if (width > texture->width) return false;
    if (width > texture->width - shelf_x) {
        shelf_x = 0;
        shelf_y += shelf_height;
        shelf_height = 0;
    }
    // The current shelf is the lowest one, so it can still become taller.
    shelf_height = maximum(shelf_height, height);
    if (shelf_height > texture->height_limit - shelf_y) return false;

    uint32_t grown_height = texture->height;
    while (grown_height < shelf_y + shelf_height) grown_height = minimum(grown_height * 2, texture->height_limit);
    if (grown_height != texture->height) {
        if (texture->height < texture->discarded_height) {
            // A renderer whose texture has had the new height since before the discard copies only
            // what is marked, and these rows are empty now.
            atlas_texture_mark_changed(texture, 0, texture->height, texture->width,
                                       minimum(grown_height, texture->discarded_height));
        }
        if (grown_height >= texture->discarded_height) texture->discarded_height = 0;
        texture->height = grown_height;
    }
    *x = shelf_x;
    *y = shelf_y;
    texture->shelf_x = shelf_x + width;
    texture->shelf_y = shelf_y;
    texture->shelf_height = shelf_height;
    return true;
}

static void glyph_atlas_discard(GlyphAtlas *atlas) {
    atlas_texture_discard(&atlas->coverage);
    atlas_texture_discard(&atlas->color);
    memset(atlas->ascii_glyphs, 0, sizeof(atlas->ascii_glyphs));
    memset(atlas->ascii_last_used_frames, 0, sizeof(atlas->ascii_last_used_frames));
    array_clear(&atlas->clusters);
    array_release_unused(&atlas->clusters);
    hash_index_clear(&atlas->cluster_index);
    atlas->glyph_count = 0;
}

void glyph_atlas_create(GlyphAtlas *atlas, String font_family, float font_size, float scale_factor,
                        float row_height_factor) {
    *atlas = {};
    atlas->font_size = number_clamp(font_size, FONT_SIZE_MINIMUM, FONT_SIZE_MAXIMUM);
    atlas->scale_factor = number_clamp(scale_factor, GLYPH_ATLAS_SCALE_FACTOR_MINIMUM, GLYPH_ATLAS_SCALE_FACTOR_MAXIMUM);
    double scale = atlas->scale_factor;
    double row_height_scale = scale * number_clamp(row_height_factor, GLYPH_ATLAS_ROW_HEIGHT_FACTOR_MINIMUM,
                                                   GLYPH_ATLAS_ROW_HEIGHT_FACTOR_MAXIMUM);

    double advance = 0.0;
    CTFontRef regular = font_create_from_family(font_family, atlas->font_size, &advance);
    if (regular == nullptr) {
        atlas->is_fallback_font = font_family.size > 0;
        regular = CTFontCreateUIFontForLanguage(kCTFontUIFontUserFixedPitch, atlas->font_size, nullptr);
        ASSERT(regular != nullptr);
        font_is_monospaced(regular, &advance);
    }
    if (advance == 0.0) advance = atlas->font_size * CELL_ADVANCE_FALLBACK;
    for (uint32_t style_index = 0; style_index < (uint32_t)FontStyle::Count; style_index += 1) {
        atlas->fonts[style_index] = font_create_for_style(regular, (FontStyle)style_index);
    }

    double ascent = CTFontGetAscent(regular);
    double descent = CTFontGetDescent(regular);
    double line_height = ascent + descent + CTFontGetLeading(regular);
    double cell_height = pixel_round(line_height * row_height_scale, 1.0, GLYPH_ATLAS_CELL_HEIGHT_LIMIT);
    // The ascent and descent stand in the middle of the row, whatever the row height factor adds.
    double baseline = pixel_round((cell_height - (ascent + descent) * scale) / 2.0 + ascent * scale, 0.0, cell_height);
    // At least a point, so that a caret and a border stay visible beside text of any size.
    double stroke_thickness = pixel_round(maximum(CTFontGetUnderlineThickness(regular), 1.0) * scale, 1.0, cell_height);
    double underline_drop = pixel_round(-CTFontGetUnderlinePosition(regular) * scale, 1.0, cell_height);
    atlas->cell_width = (float)pixel_round(advance * scale, 1.0, GLYPH_ATLAS_CELL_WIDTH_LIMIT);
    atlas->cell_height = (float)cell_height;
    atlas->baseline = (float)baseline;
    atlas->stroke_thickness = (float)stroke_thickness;
    atlas->underline_offset = (float)minimum(baseline + underline_drop, cell_height - stroke_thickness);
    CFRelease(regular);

    atlas_texture_create(&atlas->coverage, GLYPH_ATLAS_COVERAGE_WIDTH, GLYPH_ATLAS_COVERAGE_HEIGHT_LIMIT, 1);
    atlas_texture_create(&atlas->color, GLYPH_ATLAS_COLOR_WIDTH, GLYPH_ATLAS_COLOR_HEIGHT_LIMIT, BITMAP_TEXEL_SIZE);
    atlas->clusters = array_create<AtlasCluster>(GLYPH_ATLAS_CLUSTER_LIMIT);
    atlas->cluster_index = hash_index_create(GLYPH_ATLAS_CLUSTER_LIMIT);

    atlas->bitmap_width = BITMAP_CELL_COUNT * (uint32_t)atlas->cell_width;
    atlas->bitmap_height = (uint32_t)atlas->cell_height;
    atlas->bitmap_pixels = memory_reserve((uint64_t)atlas->bitmap_width * atlas->bitmap_height * BITMAP_TEXEL_SIZE);
    CGColorSpaceRef color_space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    // In memory a texel is blue, green, red, alpha: the layout of the color texture.
    atlas->bitmap_context =
        CGBitmapContextCreate(atlas->bitmap_pixels, atlas->bitmap_width, atlas->bitmap_height, 8,
                              (uint64_t)atlas->bitmap_width * BITMAP_TEXEL_SIZE, color_space,
                              (uint32_t)kCGImageAlphaPremultipliedFirst | (uint32_t)kCGBitmapByteOrder32Little);
    CGColorSpaceRelease(color_space);
    ASSERT(atlas->bitmap_context != nullptr);
    CGContextSetShouldAntialias(atlas->bitmap_context, true);
    CGContextSetAllowsFontSmoothing(atlas->bitmap_context, true);
    CGContextSetShouldSmoothFonts(atlas->bitmap_context, true);
    CGContextSetAllowsFontSubpixelPositioning(atlas->bitmap_context, false);
    CGContextSetShouldSubpixelPositionFonts(atlas->bitmap_context, false);
    CGContextSetAllowsFontSubpixelQuantization(atlas->bitmap_context, false);
    CGContextSetShouldSubpixelQuantizeFonts(atlas->bitmap_context, false);
    CGContextSetTextMatrix(atlas->bitmap_context, CGAffineTransformIdentity);

    // A frame without a budget, so that an atlas also serves a caller that never begins one.
    atlas->frame_index = 1;
    atlas->frame_start_nanoseconds = time_now_nanoseconds();
    atlas->rasterization_budget_nanoseconds = UINT64_MAX;
}

void glyph_atlas_destroy(GlyphAtlas *atlas) {
    for (uint32_t style_index = 0; style_index < (uint32_t)FontStyle::Count; style_index += 1) {
        if (atlas->fonts[style_index] != nullptr) CFRelease(atlas->fonts[style_index]);
    }
    CGContextRelease(atlas->bitmap_context);
    memory_release(atlas->bitmap_pixels, (uint64_t)atlas->bitmap_width * atlas->bitmap_height * BITMAP_TEXEL_SIZE);
    atlas_texture_destroy(&atlas->coverage);
    atlas_texture_destroy(&atlas->color);
    array_destroy(&atlas->clusters);
    hash_index_destroy(&atlas->cluster_index);
    *atlas = {};
}

void glyph_atlas_begin_frame(GlyphAtlas *atlas, uint64_t rasterization_budget_nanoseconds) {
    if (atlas->is_full && atlas->used_glyph_count < atlas->glyph_count) glyph_atlas_discard(atlas);
    if (atlas->frame_index == UINT32_MAX) {
        // The counter is about to wrap. Every glyph held moves to frame 1, which keeps "made" apart
        // from 0 and "used in an earlier frame" apart from the frames that follow.
        for (uint32_t level = 0; level < GLYPH_ATLAS_SMOOTHING_LEVEL_COUNT; level += 1) {
            for (uint32_t style_index = 0; style_index < (uint32_t)FontStyle::Count; style_index += 1) {
                for (uint32_t byte = 0; byte < 128; byte += 1) {
                    uint32_t *last_used_frame = &atlas->ascii_last_used_frames[level][style_index][byte];
                    if (*last_used_frame != 0) *last_used_frame = 1;
                }
            }
        }
        for (uint64_t index = 0; index < atlas->clusters.count; index += 1) atlas->clusters.items[index].last_used_frame = 1;
        atlas->frame_index = 1;
    }
    atlas->frame_index += 1;
    atlas->frame_start_nanoseconds = time_now_nanoseconds();
    atlas->rasterization_budget_nanoseconds = rasterization_budget_nanoseconds;
    atlas->is_frame_incomplete = false;
    atlas->is_full = false;
    atlas->used_glyph_count = 0;
    atlas->made_glyph_count = 0;
}

// The UTF-16 form of the text, which has at most as many units as the text has bytes; cut off
// before the first code point that does not fit into `units`.
static uint32_t cluster_text_to_utf16(String cluster_text, UniChar *units, uint32_t unit_capacity) {
    uint32_t unit_count = 0;
    uint64_t offset = 0;
    while (offset < cluster_text.size && unit_count + 2 <= unit_capacity) {
        DecodedCodePoint decoded = utf8_decode(cluster_text.data + offset, cluster_text.size - offset);
        uint32_t code_point = decoded.code_point == INVALID_CODE_POINT ? 0xFFFD : decoded.code_point;
        if (code_point >= 0x10000) {
            units[unit_count] = (UniChar)(0xD800 + ((code_point - 0x10000) >> 10));
            units[unit_count + 1] = (UniChar)(0xDC00 + ((code_point - 0x10000) & 0x3FF));
            unit_count += 2;
        } else {
            units[unit_count] = (UniChar)code_point;
            unit_count += 1;
        }
        offset += decoded.size;
    }
    return unit_count;
}

static CTLineRef cluster_line_create(CTFontRef font, String cluster_text, bool has_bold_stroke) {
    // One unit more than a cluster has, so that the room for a pair before each code point is no limit.
    UniChar units[CLUSTER_SIZE_LIMIT + 1];
    uint32_t unit_count = cluster_text_to_utf16(cluster_text, units, CLUSTER_SIZE_LIMIT + 1);
    CFStringRef string = CFStringCreateWithCharacters(kCFAllocatorDefault, units, (CFIndex)unit_count);
    // A negative stroke width strokes and fills.
    double stroke_width = -SYNTHESIZED_BOLD_STROKE_WIDTH;
    CFNumberRef stroke_width_number = CFNumberCreate(kCFAllocatorDefault, kCFNumberDoubleType, &stroke_width);
    const void *keys[] = {kCTFontAttributeName, kCTForegroundColorFromContextAttributeName, kCTStrokeWidthAttributeName};
    const void *values[] = {font, kCFBooleanTrue, stroke_width_number};
    CFDictionaryRef attributes = CFDictionaryCreate(kCFAllocatorDefault, keys, values, has_bold_stroke ? 3 : 2,
                                                    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFAttributedStringRef attributed_string = CFAttributedStringCreate(kCFAllocatorDefault, string, attributes);
    CTLineRef line = CTLineCreateWithAttributedString(attributed_string);
    CFRelease(attributed_string);
    CFRelease(attributes);
    CFRelease(stroke_width_number);
    CFRelease(string);
    return line;
}

static bool line_has_color_glyphs(CTLineRef line) {
    CFArrayRef runs = CTLineGetGlyphRuns(line);
    CFIndex run_count = CFArrayGetCount(runs);
    for (CFIndex run_index = 0; run_index < run_count; run_index += 1) {
        CTRunRef run = (CTRunRef)CFArrayGetValueAtIndex(runs, run_index);
        // The font of a run is the fallback font Core Text chose, not the one that was asked for.
        CTFontRef run_font = (CTFontRef)CFDictionaryGetValue(CTRunGetAttributes(run), kCTFontAttributeName);
        if (run_font != nullptr && (CTFontGetSymbolicTraits(run_font) & kCTFontTraitColorGlyphs) != 0) return true;
    }
    return false;
}

struct InkBounds {
    uint32_t start_x;
    uint32_t start_y;
    uint32_t end_x;
    uint32_t end_y;
};

// The smallest rectangle that holds every texel with ink in the first `column_count` columns of
// the bitmap; false when there is none.
static bool bitmap_find_ink(const GlyphAtlas *atlas, uint32_t column_count, InkBounds *bounds) {
    *bounds = {column_count, 0, 0, 0};
    bool has_ink = false;
    for (uint32_t row = 0; row < atlas->bitmap_height; row += 1) {
        // Premultiplied: a texel without alpha has no color either.
        const uint8_t *alphas =
            atlas->bitmap_pixels + (uint64_t)row * atlas->bitmap_width * BITMAP_TEXEL_SIZE + BITMAP_ALPHA_INDEX;
        uint32_t first_column = 0;
        while (first_column < column_count && alphas[(uint64_t)first_column * BITMAP_TEXEL_SIZE] == 0) first_column += 1;
        if (first_column == column_count) continue;
        uint32_t last_column = column_count - 1;
        while (alphas[(uint64_t)last_column * BITMAP_TEXEL_SIZE] == 0) last_column -= 1;
        if (!has_ink) bounds->start_y = row;
        has_ink = true;
        bounds->end_y = row + 1;
        bounds->start_x = minimum(bounds->start_x, first_column);
        bounds->end_x = maximum(bounds->end_x, last_column + 1);
    }
    return has_ink;
}

// Rasterizes a cluster. False when the budget of the frame is used up, so nothing was done.
// Otherwise `glyph` is what the atlas holds for the cluster from now on: its image, no ink, or a
// glyph that is left out because its texture has no room for the image.
static bool glyph_atlas_make(GlyphAtlas *atlas, String cluster_text, uint32_t cell_count, uint32_t style_index,
                             uint32_t smoothing_level, AtlasGlyph *glyph) {
    if (atlas->is_frame_incomplete) return false;
    // The first glyph of a frame is made whatever the time, or a frame that reaches its first new
    // cluster late would be repeated for ever without showing more.
    if (atlas->made_glyph_count > 0 && atlas->rasterization_budget_nanoseconds != UINT64_MAX &&
        time_now_nanoseconds() - atlas->frame_start_nanoseconds >= atlas->rasterization_budget_nanoseconds) {
        atlas->is_frame_incomplete = true;
        return false;
    }
    *glyph = {};
    CTFontRef font = atlas->fonts[style_index];
    if (font == nullptr) return true;
    atlas->made_glyph_count += 1;

    CTLineRef line = cluster_line_create(font, cluster_text, font_needs_bold_stroke(font, style_index));
    if (line == nullptr) return true;
    bool is_color = line_has_color_glyphs(line);
    if (is_color && style_index != (uint32_t)FontStyle::Regular) {
        // A picture is neither bold nor italic, and the slant of a synthesized italic would skew it.
        CFRelease(line);
        line = cluster_line_create(atlas->fonts[(uint32_t)FontStyle::Regular], cluster_text, false);
        if (line == nullptr) return true;
        is_color = line_has_color_glyphs(line);
    }
    double cell_width = atlas->cell_width;
    double cells_width = cell_count * cell_width;
    double advance = CTLineGetTypographicBounds(line, nullptr, nullptr, nullptr) * atlas->scale_factor;
    double fit = 1.0;
    double origin_x = 0.0;
    if (advance > cells_width + cell_count * FIT_SLACK_PER_CELL) {
        // Never 0, which an infinite advance would give and which no transformation survives.
        fit = maximum(cells_width / advance, FIT_MINIMUM);
    } else if (advance >= 0.0) {
        // On a whole pixel, where every stem of the font falls as it does at the start of a line.
        origin_x = floor((cells_width - advance) / 2.0 + 0.5);
    }

    memset(atlas->bitmap_pixels, 0, (uint64_t)atlas->bitmap_width * atlas->bitmap_height * BITMAP_TEXEL_SIZE);
    CGContextRef context = atlas->bitmap_context;
    // The alpha left behind is the coverage, whatever the color; the color only chooses the level.
    double gray = is_color ? COLOR_GLYPH_TEXT_GRAY : SMOOTHING_LEVEL_GRAYS[smoothing_level];
    CGContextSaveGState(context);
    CGContextSetRGBFillColor(context, gray, gray, gray, 1.0);
    CGContextSetRGBStrokeColor(context, gray, gray, gray, 1.0);
    // One cell of room on the left, and the baseline counted from the bottom as Core Graphics does.
    CGContextTranslateCTM(context, cell_width + origin_x, atlas->cell_height - atlas->baseline);
    CGContextScaleCTM(context, atlas->scale_factor * fit, atlas->scale_factor * (is_color ? fit : 1.0));
    // The text matrix is not part of the graphics state, and a slanted font leaves its own behind.
    CGContextSetTextMatrix(context, CGAffineTransformIdentity);
    CGContextSetTextPosition(context, 0.0, 0.0);
    CTLineDraw(line, context);
    CGContextRestoreGState(context);
    CFRelease(line);

    InkBounds ink = {};
    if (!bitmap_find_ink(atlas, (cell_count + 2) * (uint32_t)atlas->cell_width, &ink)) return true;
    uint32_t width = ink.end_x - ink.start_x;
    uint32_t height = ink.end_y - ink.start_y;
    AtlasTexture *texture = is_color ? &atlas->color : &atlas->coverage;
    uint32_t atlas_x = 0;
    uint32_t atlas_y = 0;
    if (!atlas_texture_place(texture, width, height, &atlas_x, &atlas_y)) {
        atlas->is_full = true;
        glyph->is_left_out = true;
        return true;
    }
    for (uint32_t row = 0; row < height; row += 1) {
        const uint8_t *source =
            atlas->bitmap_pixels + ((uint64_t)(ink.start_y + row) * atlas->bitmap_width + ink.start_x) * BITMAP_TEXEL_SIZE;
        uint8_t *target = texture->pixels + ((uint64_t)(atlas_y + row) * texture->width + atlas_x) * texture->texel_size;
        if (is_color) {
            memcpy(target, source, (uint64_t)width * BITMAP_TEXEL_SIZE);
        } else {
            for (uint32_t column = 0; column < width; column += 1) {
                target[column] = source[(uint64_t)column * BITMAP_TEXEL_SIZE + BITMAP_ALPHA_INDEX];
            }
        }
    }
    atlas_texture_mark_changed(texture, atlas_x, atlas_y, atlas_x + width, atlas_y + height);

    glyph->atlas_x = (uint16_t)atlas_x;
    glyph->atlas_y = (uint16_t)atlas_y;
    glyph->width = (uint16_t)width;
    glyph->height = (uint16_t)height;
    glyph->offset_x = (int16_t)((int32_t)ink.start_x - (int32_t)atlas->cell_width);
    glyph->offset_y = (int16_t)ink.start_y;
    glyph->is_color = is_color;
    return true;
}

static void glyph_atlas_count_use(GlyphAtlas *atlas, const AtlasGlyph *glyph) {
    atlas->used_glyph_count += 1;
    // What did not fit when it was made does not fit now: nothing leaves a texture but by a discard.
    if (glyph->is_left_out) atlas->is_full = true;
}

static uint64_t atlas_cluster_key(uint64_t text_hash, uint32_t cell_count, uint32_t style_index, uint32_t smoothing_level) {
    return text_hash ^ ((uint64_t)smoothing_level << 16 | (uint64_t)cell_count << 8 | style_index);
}

// The index of a cluster in `clusters`, or INVALID_INDEX. `same_key_count` receives the number of
// other clusters that have its key.
static uint32_t glyph_atlas_find(const GlyphAtlas *atlas, uint64_t key, String cluster_text, uint32_t cell_count,
                                 uint32_t style_index, uint32_t smoothing_level, uint32_t *same_key_count) {
    HashProbe probe = {};
    uint32_t cluster_index = hash_index_first(&atlas->cluster_index, key, &probe);
    *same_key_count = 0;
    while (cluster_index != INVALID_INDEX) {
        const AtlasCluster *cluster = &atlas->clusters.items[cluster_index];
        bool is_equal = cluster->text_size == cluster_text.size && cluster->cell_count == cell_count &&
                        (uint32_t)cluster->style == style_index && cluster->smoothing_level == smoothing_level &&
                        memcmp(cluster->text, cluster_text.data, cluster_text.size) == 0;
        if (is_equal) break;
        *same_key_count += 1;
        cluster_index = hash_index_next(&atlas->cluster_index, key, &probe);
    }
    return cluster_index;
}

AtlasGlyph glyph_atlas_get_at_level(GlyphAtlas *atlas, String cluster_text, uint32_t cell_count, FontStyle style,
                                    uint32_t smoothing_level) {
    uint32_t style_index = (uint32_t)style < (uint32_t)FontStyle::Count ? (uint32_t)style : (uint32_t)FontStyle::Regular;
    AtlasGlyph left_out = {};
    left_out.is_left_out = true;
    cell_count = clamp<uint32_t>(cell_count, 1, GLYPH_ATLAS_CELL_COUNT_LIMIT);
    smoothing_level = minimum(smoothing_level, GLYPH_ATLAS_SMOOTHING_LEVEL_COUNT - 1);

    if (cluster_text.size == 1 && cluster_text.data[0] < 128 && cell_count == 1) {
        AtlasGlyph *glyph = &atlas->ascii_glyphs[smoothing_level][style_index][cluster_text.data[0]];
        uint32_t *last_used_frame = &atlas->ascii_last_used_frames[smoothing_level][style_index][cluster_text.data[0]];
        if (*last_used_frame == atlas->frame_index) return *glyph;
        if (*last_used_frame == 0) {
            if (!glyph_atlas_make(atlas, cluster_text, 1, style_index, smoothing_level, glyph)) return left_out;
            atlas->glyph_count += 1;
        }
        *last_used_frame = atlas->frame_index;
        glyph_atlas_count_use(atlas, glyph);
        return *glyph;
    }

    if (cluster_text.size == 0) return {};
    if (cluster_text.size > CLUSTER_SIZE_LIMIT) cluster_text.size = utf8_step_start(cluster_text, CLUSTER_SIZE_LIMIT);
    uint64_t text_hash = hash_bytes(cluster_text.data, cluster_text.size);
    uint64_t key = atlas_cluster_key(text_hash, cell_count, style_index, smoothing_level);
    uint32_t same_key_count = 0;
    uint32_t cluster_index =
        glyph_atlas_find(atlas, key, cluster_text, cell_count, style_index, smoothing_level, &same_key_count);
    // A color glyph is held at level 0 for every level.
    uint64_t dark_key = key;
    uint32_t dark_same_key_count = same_key_count;
    bool has_dark_cluster = false;
    if (cluster_index == INVALID_INDEX && smoothing_level != 0) {
        dark_key = atlas_cluster_key(text_hash, cell_count, style_index, 0);
        uint32_t dark_index =
            glyph_atlas_find(atlas, dark_key, cluster_text, cell_count, style_index, 0, &dark_same_key_count);
        has_dark_cluster = dark_index != INVALID_INDEX;
        if (has_dark_cluster && atlas->clusters.items[dark_index].glyph.is_color) cluster_index = dark_index;
    }
    if (cluster_index == INVALID_INDEX) {
        if (atlas->clusters.count == atlas->clusters.capacity || same_key_count == GLYPH_ATLAS_SAME_KEY_LIMIT) {
            atlas->is_full = true;
            return left_out;
        }
        AtlasGlyph glyph = {};
        if (!glyph_atlas_make(atlas, cluster_text, cell_count, style_index, smoothing_level, &glyph)) return left_out;
        if (glyph.is_color && !has_dark_cluster && dark_same_key_count < GLYPH_ATLAS_SAME_KEY_LIMIT) {
            key = dark_key;
            smoothing_level = 0;
        }
        cluster_index = (uint32_t)atlas->clusters.count;
        AtlasCluster *made_cluster = array_append(&atlas->clusters);
        made_cluster->key = key;
        made_cluster->glyph = glyph;
        made_cluster->cell_count = (uint8_t)cell_count;
        made_cluster->style = (FontStyle)style_index;
        made_cluster->smoothing_level = (uint8_t)smoothing_level;
        made_cluster->text_size = (uint8_t)cluster_text.size;
        memcpy(made_cluster->text, cluster_text.data, cluster_text.size);
        bool is_inserted = hash_index_insert(&atlas->cluster_index, key, cluster_index);
        ASSERT(is_inserted);
        atlas->glyph_count += 1;
    }
    AtlasCluster *cluster = &atlas->clusters.items[cluster_index];
    if (cluster->last_used_frame != atlas->frame_index) {
        cluster->last_used_frame = atlas->frame_index;
        glyph_atlas_count_use(atlas, &cluster->glyph);
    }
    return cluster->glyph;
}

AtlasGlyph glyph_atlas_get(GlyphAtlas *atlas, String cluster_text, uint32_t cell_count, FontStyle style) {
    return glyph_atlas_get_at_level(atlas, cluster_text, cell_count, style, 0);
}

bool glyph_atlas_needs_another_frame(const GlyphAtlas *atlas) {
    return atlas->is_frame_incomplete || (atlas->is_full && atlas->used_glyph_count < atlas->glyph_count);
}
