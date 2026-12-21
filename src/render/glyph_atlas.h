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
};

constexpr uint32_t GLYPH_ATLAS_COVERAGE_WIDTH = 8192;        // one byte per texel
constexpr uint32_t GLYPH_ATLAS_COVERAGE_HEIGHT_LIMIT = 8192;
constexpr uint32_t GLYPH_ATLAS_COLOR_WIDTH = 2048;           // four bytes per texel
constexpr uint32_t GLYPH_ATLAS_COLOR_HEIGHT_LIMIT = 2048;
constexpr uint32_t GLYPH_ATLAS_HEIGHT_MINIMUM = 256;
constexpr uint32_t GLYPH_ATLAS_CLUSTER_LIMIT = 1u << 16;
constexpr float FONT_SIZE_MINIMUM = 6.0f;
constexpr float FONT_SIZE_MAXIMUM = 96.0f;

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
    // of its own texture.
    uint32_t changed_start_x;
    uint32_t changed_start_y;
    uint32_t changed_end_x;
    uint32_t changed_end_y;
};

struct AtlasCluster {
    uint64_t key;                // hash of the cluster bytes, cell count and style
    AtlasGlyph glyph;
    uint32_t last_used_frame;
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

    // A texel of the coverage texture is the coverage of the pixel. A texel of the color texture
    // is BGRA, sRGB, premultiplied by its alpha.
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

    AtlasGlyph ascii_glyphs[(uint32_t)FontStyle::Count][128];
    uint32_t ascii_last_used_frames[(uint32_t)FontStyle::Count][128];   // 0: the glyph has not been made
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
// and italic come from the family when it has them and are synthesized otherwise.
void glyph_atlas_create(GlyphAtlas *atlas, String font_family, float font_size, float scale_factor, float row_height_factor);
void glyph_atlas_destroy(GlyphAtlas *atlas);

// Call once at the start of every frame. New glyphs cost 30 to 500 microseconds each (the first
// use of a fallback font up to 15 ms), so glyph_atlas_get makes them only while the frame is
// younger than `rasterization_budget_nanoseconds`; UINT64_MAX for no limit, which keeps headless
// frames deterministic.
//
// Discards every glyph when the previous frame was is_full and the atlas held glyphs that frame had
// not asked for: the new frame then has more room. A frame that asks for more than the atlas can
// ever hold keeps what fits and stays incomplete.
void glyph_atlas_begin_frame(GlyphAtlas *atlas, uint64_t rasterization_budget_nanoseconds);

// The glyph of a Text cluster that occupies `cell_count` cells. When the budget of the frame is
// used up, or the glyph does not fit into its texture or `clusters` any more, returns a glyph
// without ink and sets is_frame_incomplete or is_full.
AtlasGlyph glyph_atlas_get(GlyphAtlas *atlas, String cluster_text, uint32_t cell_count, FontStyle style);

// At the end of a frame: whether drawing the same content again at once would show more of it.
// True when the budget ran out, or when the atlas is full and holds glyphs this frame did not ask
// for. False when everything was drawn, and when the content can never fit: the caller then waits
// for the next event like after any other frame.
bool glyph_atlas_needs_another_frame(const GlyphAtlas *atlas);
