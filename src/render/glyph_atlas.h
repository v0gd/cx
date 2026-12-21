#pragma once

#include "base/base.h"
#include "base/memory.h"

// Glyph images for a monospace cell grid. A cluster is rasterized once with CoreText (which also
// substitutes a fallback font for characters the chosen font lacks) into a single texture shared by
// all font styles, and is afterwards drawn as a textured quad.
//
// The layout never asks a font how wide anything is: a cluster occupies the cells Unicode says it
// does (text/unicode.h), and its image is made to fit them, shrunk if necessary.

enum struct FontStyle : uint8_t {
    Regular,
    Bold,
    Italic,
    BoldItalic,
    Count,
};

struct AtlasGlyph {
    uint16_t atlas_x;    // top-left texel of the image
    uint16_t atlas_y;
    uint16_t width;      // texels; 0 for a cluster without ink, such as a space
    uint16_t height;
    int16_t offset_x;    // from the top-left corner of the cluster's first cell to the top-left of the image
    int16_t offset_y;
    bool is_color;       // the image has its own colors (emoji) instead of coverage to be tinted
};

constexpr uint32_t GLYPH_ATLAS_SIZE = 4096;   // texels per side: 64 MB of premultiplied BGRA
constexpr uint32_t GLYPH_ATLAS_CLUSTER_LIMIT = 1u << 16;
constexpr float FONT_SIZE_MINIMUM = 6.0f;
constexpr float FONT_SIZE_MAXIMUM = 96.0f;

struct AtlasCluster {
    uint64_t key;          // hash of the cluster bytes, cell count and style
    AtlasGlyph glyph;
};

struct GlyphAtlas {
    // Whole pixels, fixed for the lifetime of the atlas.
    float cell_width;
    float cell_height;
    float baseline;              // from the top of a cell down to the text baseline
    float underline_offset;      // from the top of a cell down to the top of an underline
    float line_thickness;        // of underlines, borders and the caret
    float scale_factor;          // pixels per point
    float font_size;             // points
    bool is_fallback_font;       // the requested family was unusable and the system monospaced font is used

    void *fonts[(uint32_t)FontStyle::Count];   // CTFontRef

    uint8_t *pixels;             // GLYPH_ATLAS_SIZE rows of GLYPH_ATLAS_SIZE premultiplied BGRA texels
    // The texels changed since the renderer last copied them, as [minimum, maximum); empty when
    // minimum == maximum. The renderer resets it after copying.
    uint32_t changed_minimum_x;
    uint32_t changed_minimum_y;
    uint32_t changed_maximum_x;
    uint32_t changed_maximum_y;

    // Images are packed left to right into shelves that stack downwards.
    uint32_t shelf_x;
    uint32_t shelf_y;
    uint32_t shelf_height;
    // Set when an image did not fit: glyph_atlas_begin_frame then discards every image.
    bool is_full;

    AtlasGlyph ascii_glyphs[(uint32_t)FontStyle::Count][128];
    bool has_ascii_glyph[(uint32_t)FontStyle::Count][128];
    Array<AtlasCluster> clusters;
    HashIndex cluster_index;     // AtlasCluster.key -> index in `clusters`

    void *bitmap_context;        // CGContextRef that glyphs are drawn into before being copied to `pixels`
    uint8_t *bitmap_pixels;
    uint32_t bitmap_width;
    uint32_t bitmap_height;
};

// Loads `font_family` (empty for the system monospaced font) at `font_size` points, clamped to
// [FONT_SIZE_MINIMUM, FONT_SIZE_MAXIMUM], for a display with `scale_factor` pixels per point.
// `line_height_factor` scales the font's natural line height. A family that does not exist or is
// not monospaced is replaced by the system monospaced font (is_fallback_font). Bold and italic
// come from the family when it has them and are synthesized otherwise.
void glyph_atlas_create(GlyphAtlas *atlas, String font_family, float font_size, float scale_factor, float line_height_factor);
void glyph_atlas_destroy(GlyphAtlas *atlas);

// Call once at the start of every frame. Returns true when it had to discard every image because
// the atlas filled up during the previous frame; nothing drawn before is valid then, which is fine
// because a frame is always drawn from scratch.
bool glyph_atlas_begin_frame(GlyphAtlas *atlas);

// The image of a Text cluster that occupies `cell_count` cells. When it does not fit into the atlas
// any more, returns an image without ink and sets is_full: the caller finishes the frame and
// requests another one.
AtlasGlyph glyph_atlas_get(GlyphAtlas *atlas, String cluster_text, uint32_t cell_count, FontStyle style);
