#pragma once

#include "base/base.h"
#include "base/memory.h"

// Glyphs for a monospace cell grid. A cluster is rasterized once with CoreText (which also
// substitutes a fallback font for characters the chosen font lacks) and is afterwards drawn as a
// textured instance. Coverage glyphs and color glyphs (emoji) live in two textures.
//
// The layout never asks a font how wide anything is: a cluster occupies the cells Unicode says it
// does (text/unicode.h) and its glyph is fitted to them. A cluster whose advance exceeds its cells
// is scaled down horizontally until it fits (a color glyph uniformly); a narrower one is centered.
// An advance that exceeds its cells by at most half a pixel per cell, which is what rounding the
// cell width to whole pixels leaves of the font's own glyphs, is not scaled.
// Ink above or below the row is cut off, and so is ink more than one cell to the left or right of
// the cluster's cells, so a glyph never reaches into another row.

enum struct FontStyle : uint8_t {
    Regular,
    Bold,
    Italic,
    BoldItalic,
    Count,
};

struct AtlasGlyph {
    uint16_t atlas_x;    // top-left texel in its texture
    uint16_t atlas_y;
    uint16_t width;      // texels; 0 for a cluster without ink, such as a space
    uint16_t height;     // at most cell_height
    int16_t offset_x;    // from the top-left corner of the cluster's first cell to the top-left of the glyph;
    int16_t offset_y;    // offset_x is at least -cell_width, offset_y at least 0
    bool is_color;       // in the color texture, with its own colors, instead of coverage to be tinted
    bool is_left_out;    // without ink only because the budget was used up or the glyph did not fit
};

constexpr uint32_t GLYPH_ATLAS_COVERAGE_WIDTH = 8192;        // one byte per texel
constexpr uint32_t GLYPH_ATLAS_COVERAGE_HEIGHT_LIMIT = 8192;
constexpr uint32_t GLYPH_ATLAS_COLOR_WIDTH = 2048;           // four bytes per texel
constexpr uint32_t GLYPH_ATLAS_COLOR_HEIGHT_LIMIT = 2048;
// The rows both textures start with: a megabyte in memory and as much on the GPU. Source text in
// the colors of a theme needs fewer (printable ASCII in the four styles at 13 points and scale 2
// takes 28 rows for a smoothing level, of which a theme uses what its colors differ in).
constexpr uint32_t GLYPH_ATLAS_HEIGHT_MINIMUM = 64;
constexpr uint32_t GLYPH_ATLAS_CLUSTER_LIMIT = 1u << 16;
constexpr uint32_t GLYPH_ATLAS_CLUSTER_SIZE_LIMIT = 64;      // bytes: CLUSTER_SIZE_LIMIT (text/unicode.h)
// Clusters that may share a key. Chance gives two clusters one key about once in 2^64 pairs; only
// text made for it gives more, and must not make a lookup slow.
constexpr uint32_t GLYPH_ATLAS_SAME_KEY_LIMIT = 4;
constexpr uint32_t GLYPH_ATLAS_CELL_COUNT_LIMIT = 2;         // cells of one Text cluster (text/unicode.h)
constexpr uint32_t GLYPH_ATLAS_SMOOTHING_LEVEL_COUNT = 5;    // text_color_smoothing_level
constexpr uint32_t GLYPH_ATLAS_CELL_WIDTH_LIMIT = 512;       // pixels
constexpr uint32_t GLYPH_ATLAS_CELL_HEIGHT_LIMIT = 2048;
constexpr float FONT_SIZE_MINIMUM = 6.0f;
constexpr float FONT_SIZE_MAXIMUM = 96.0f;
constexpr float GLYPH_ATLAS_SCALE_FACTOR_MINIMUM = 1.0f;
constexpr float GLYPH_ATLAS_SCALE_FACTOR_MAXIMUM = 4.0f;
constexpr float GLYPH_ATLAS_ROW_HEIGHT_FACTOR_MINIMUM = 1.0f;
constexpr float GLYPH_ATLAS_ROW_HEIGHT_FACTOR_MAXIMUM = 4.0f;

// One of the two textures as the atlas keeps it in memory. Glyphs are packed left to right into
// shelves that stack downwards and need no gap between them. The texture starts
// GLYPH_ATLAS_HEIGHT_MINIMUM rows high and doubles when a shelf does not fit, up to its limit, so
// memory follows what is drawn.
struct AtlasTexture {
    uint8_t *pixels;             // `height` rows of `width` texels
    uint32_t width;
    uint32_t height;
    uint32_t height_limit;
    uint32_t texel_size;         // bytes: 1 or 4
    uint32_t shelf_x;
    uint32_t shelf_y;
    uint32_t shelf_height;
    // The texels changed since the renderer last copied them: columns [changed_start_x,
    // changed_end_x) of rows [changed_start_y, changed_end_y); empty when the starts equal the ends.
    // The renderer resets them after copying, and copies everything when `height` is not the height
    // of its own texture, which it does not make before a glyph or a change is here. The rectangle
    // is the smallest one around the glyphs written since, except that a discard, which clears
    // every texel, adds the rows that held glyphs: at once those the texture keeps, and the others
    // when the texture grows back over them.
    uint32_t changed_start_x;
    uint32_t changed_start_y;
    uint32_t changed_end_x;
    uint32_t changed_end_y;
    uint32_t discarded_height;   // the end of those other rows; 0 when there are none
};

struct AtlasCluster {
    uint64_t key;                // hash of the cluster bytes with the cell count, style and smoothing level
    AtlasGlyph glyph;
    uint32_t last_used_frame;
    uint8_t cell_count;
    FontStyle style;
    uint8_t smoothing_level;
    uint8_t text_size;
    uint8_t text[GLYPH_ATLAS_CLUSTER_SIZE_LIMIT];
};

typedef const struct __CTFont *CTFontRef;
typedef struct CGContext *CGContextRef;

struct GlyphAtlas {
    // Whole pixels, fixed for the lifetime of the atlas.
    float cell_width;
    float cell_height;
    float baseline;              // from the top of a cell down to the text baseline
    float underline_offset;      // from the top of a cell down to the top of an underline
    float stroke_thickness;      // of underlines, borders and the caret
    float scale_factor;          // pixels per point
    float font_size;             // points
    bool is_fallback_font;       // the requested family was unusable and the system monospaced font is used

    CTFontRef fonts[(uint32_t)FontStyle::Count];

    // A texel of the coverage texture is the coverage of the pixel: what Core Graphics gives text
    // with font smoothing on, which follows the user's system setting and thickens stems more the
    // lighter the text is, in smoothing levels, and without gamma correction. A glyph is held
    // once for every level it is drawn at, so text of any color on any background has the weight
    // Core Graphics gives it, in every pixel to 2 of 255. A texel of the color texture is BGRA,
    // sRGB, premultiplied by its alpha.
    AtlasTexture coverage;
    AtlasTexture color;

    uint32_t frame_index;
    uint64_t frame_start_nanoseconds;
    uint64_t rasterization_budget_nanoseconds;
    // Set by glyph_atlas_get during a frame: a glyph was left out because the budget was used up,
    // or because it did not fit.
    bool is_frame_incomplete;
    bool is_full;
    // Glyphs asked for during this frame, and all glyphs held.
    uint32_t used_glyph_count;
    uint32_t glyph_count;
    uint32_t made_glyph_count;   // glyphs rasterized during this frame

    AtlasGlyph ascii_glyphs[GLYPH_ATLAS_SMOOTHING_LEVEL_COUNT][(uint32_t)FontStyle::Count][128];
    // 0: the glyph has not been made
    uint32_t ascii_last_used_frames[GLYPH_ATLAS_SMOOTHING_LEVEL_COUNT][(uint32_t)FontStyle::Count][128];
    Array<AtlasCluster> clusters;
    HashIndex cluster_index;     // AtlasCluster.key -> index in `clusters`

    CGContextRef bitmap_context;   // glyphs are drawn into it before being copied to a texture
    uint8_t *bitmap_pixels;
    uint32_t bitmap_width;
    uint32_t bitmap_height;
};

// Loads `font_family` (empty for the system monospaced font) at `font_size` points, clamped to
// [FONT_SIZE_MINIMUM, FONT_SIZE_MAXIMUM], for a display with `scale_factor` pixels per point.
// `row_height_factor` scales the font's natural line height into cell_height. A family that does
// not exist or is not monospaced is replaced by the system monospaced font (is_fallback_font). Bold
// and italic come from the family when it has them and are synthesized otherwise; a color glyph is
// the same picture in every style.
//
// `scale_factor` and `row_height_factor` are clamped to their ranges above, a value that is not a
// number to the minimum, and a cell to GLYPH_ATLAS_CELL_WIDTH_LIMIT by GLYPH_ATLAS_CELL_HEIGHT_LIMIT
// pixels. Reserves the address space of both textures at their limits (80 MB); physical memory
// follows what is drawn. Takes some 5 ms for the first atlas of a process, while Core Text loads the
// font, and less than a millisecond after that.
void glyph_atlas_create(GlyphAtlas *atlas, String font_family, float font_size, float scale_factor, float row_height_factor);
void glyph_atlas_destroy(GlyphAtlas *atlas);

// Call once at the start of every frame. New glyphs cost 30 to 500 microseconds each (the first
// use of a fallback font up to 15 ms), so glyph_atlas_get makes them only while the frame is
// younger than `rasterization_budget_nanoseconds`; UINT64_MAX for no limit, which keeps headless
// frames deterministic. The first new glyph of a frame is made whatever the age of the frame, so
// that repeating a frame always gets further, also with a budget of 0.
//
// Discards every glyph when the previous frame was is_full and the atlas held glyphs that frame had
// not asked for: the new frame then has more room. A frame that asks for more than the atlas can
// ever hold keeps what fits and stays incomplete.
//
// Costs O(1). A discard returns the memory of both textures to the OS, which takes up to a
// millisecond, and once in 2^32 frames the glyphs held are renumbered, O(glyph_count).
void glyph_atlas_begin_frame(GlyphAtlas *atlas, uint64_t rasterization_budget_nanoseconds);

// The smoothing level of text in an sRGB color: 0 for the darkest text up to
// GLYPH_ATLAS_SMOOTHING_LEVEL_COUNT - 1 for the lightest. It is the step by which Core Graphics
// thickens smoothed text of that color: the linear luminance of the color (Rec. 709) in quarters,
// rounded. Alpha does not count. How much a level thickens depends on the size of the text in
// pixels; from about 50 pixels on the levels do not differ. O(1), a few table lookups.
uint32_t text_color_smoothing_level(uint8_t red, uint8_t green, uint8_t blue);

// The glyph of a Text cluster that occupies `cell_count` cells, for text of a color with the given
// smoothing level; a level above the last one counts as the last. When the budget of the frame is
// used up, or the glyph does not fit into its texture or `clusters` any more, returns a glyph
// without ink and sets is_frame_incomplete or is_full.
//
// The levels of a cluster are glyphs of their own: each is made when it is first asked for, takes
// its own room and counts in glyph_count, so text in colors of every level takes up to five times
// the glyphs, texels and rasterizations of text in one color (printable ASCII in the four styles
// at 13 points and scale 2: 28 rows of the coverage texture for each level). A color glyph is the
// same picture at every level and is held once.
//
// A glyph that does not fit into its texture is held without ink (is_left_out) until the next
// discard, so that it is rasterized once and not in every frame; asking for it sets is_full.
// A `cell_count` of 0 counts as 1, one above GLYPH_ATLAS_CELL_COUNT_LIMIT as that limit, and a
// `style` that is none of the four as Regular. Of text longer than CLUSTER_SIZE_LIMIT
// (text/unicode.h) the code points that end within the limit are drawn; a byte that is not UTF-8 is
// drawn as U+FFFD; empty text has no ink. Clusters are told apart by their bytes, cell count and
// style, and their glyphs by the level, so no cluster ever gets the glyph of another one; a glyph
// whose key GLYPH_ATLAS_SAME_KEY_LIMIT others already have does not fit into `clusters`.
//
// Costs a comparison for one ASCII byte in one cell, which is not hashed, O(cluster_text.size) for
// another glyph the atlas holds, and one rasterization for a new glyph: O(cluster_text.size) work
// in Core Text plus the texels of four cells, which at the largest cell takes 1 to 2 ms.
AtlasGlyph glyph_atlas_get_at_level(GlyphAtlas *atlas, String cluster_text, uint32_t cell_count, FontStyle style,
                                    uint32_t smoothing_level);
// The same at smoothing level 0, that of black text.
AtlasGlyph glyph_atlas_get(GlyphAtlas *atlas, String cluster_text, uint32_t cell_count, FontStyle style);

// At the end of a frame: whether drawing the same content again at once would show more of it.
// True when the budget ran out, or when the atlas is full and holds glyphs this frame did not ask
// for. False when everything was drawn, and when the content can never fit: the caller then waits
// for the next event like after any other frame.
bool glyph_atlas_needs_another_frame(const GlyphAtlas *atlas);
