#pragma once

#include "base/base.h"
#include "base/memory.h"
#include "render/glyph_atlas.h"

// A frame is described as a flat list of instances, rebuilt from scratch every frame and drawn in
// the order it was built (later instances cover earlier ones). Coordinates are pixels with the
// origin at the top-left corner of the window. The platform layer turns the list into one
// instanced draw call per batch.
//
// A pixel belongs to a rectangle, a border or a clip when its center lies inside it, from the left
// and top edges up to, but not including, the right and bottom ones, which are x + width and
// y + height as float adds them. Nothing is antialiased. A rectangle or clip with an edge that is
// not a number has no pixels.

// sRGB, alpha not premultiplied.
//
// Compositing works on the encoded sRGB values, as Core Graphics and CSS do, never in linear light:
// the render target is 8-bit BGRA without sRGB conversion, shown as sRGB. With a premultiplied
// `source`, and `coverage` and `texel` read from the atlas textures without filtering, one texel
// per pixel:
//   Rectangle:   source = (color.rgb, 1) * color.alpha
//   Glyph:       source = (color.rgb, 1) * color.alpha * coverage
//   ColorGlyph:  source = texel * color.alpha
//   result = source + destination * (1 - source.alpha)
struct Color {
    uint8_t red;
    uint8_t green;
    uint8_t blue;
    uint8_t alpha;
};

struct Rectangle {
    float x;
    float y;
    float width;
    float height;
};

bool rectangle_contains(Rectangle rectangle, float x, float y);
// The overlap of two rectangles; zero width and height when they do not overlap.
Rectangle rectangle_intersect(Rectangle a, Rectangle b);

enum struct DrawKind : uint32_t {
    Rectangle,    // a solid color
    Glyph,        // coverage from the atlas, tinted with `color`
    ColorGlyph,   // colors from the atlas, faded by color.alpha
};

// The GPU instance format: 32 bytes, read by the shader in src/platform. Glyph and ColorGlyph
// instances lie on whole pixels and have the size of their glyph. A Rectangle instance is the
// pixels of its rectangle inside the clip it was added under, so it is never larger than the frame.
struct DrawInstance {
    float x;
    float y;
    float width;
    float height;
    float atlas_x;   // top-left texel of the glyph
    float atlas_y;
    Color color;
    DrawKind kind;
};

// A run of instances that share a clip rectangle. The clip is on whole pixels, inside the frame and
// not empty; a batch has at least one instance, and neighbouring batches differ in their clip.
struct DrawBatch {
    Rectangle clip;
    uint32_t first_instance;
    uint32_t instance_count;
};

constexpr uint32_t DRAW_INSTANCE_LIMIT = 1u << 20;
constexpr uint32_t DRAW_BATCH_LIMIT = 1u << 14;
constexpr uint32_t DRAW_CLIP_DEPTH_LIMIT = 32;
constexpr float DRAW_FRAME_SIZE_LIMIT = 16777216.0f;   // pixels; up to here a float holds every whole pixel

struct DrawList {
    Array<DrawInstance> instances;
    Array<DrawBatch> batches;
    // The clips pushed and not yet popped, each already cut to the one below it and to the frame,
    // which itself is not on the stack.
    Rectangle clip_stack[DRAW_CLIP_DEPTH_LIMIT];
    uint32_t clip_depth;
    // Pushes beyond DRAW_CLIP_DEPTH_LIMIT, which leave the clip as it is and are counted so that
    // their pops match.
    uint32_t ignored_clip_push_count;
    float width;
    float height;
    // The color of the cluster added last and its smoothing level (render/glyph_atlas.h).
    Color cluster_color;
    uint32_t cluster_smoothing_level;
    // An instance, a batch or a clip did not fit and was left out: the frame is incomplete but valid.
    bool is_truncated;
};

// Reserves the address space of `instances` and `batches` at their limits (33 MB); physical memory
// follows the largest frame drawn.
void draw_list_create(DrawList *list);
void draw_list_destroy(DrawList *list);
// Empties the list for a frame of the given size. The clip is the whole frame. The size is cut to
// whole pixels and to DRAW_FRAME_SIZE_LIMIT; one that is negative or not a number is 0.
void draw_list_begin(DrawList *list, float width, float height);

// Pushing and popping a clip and adding a rectangle, a border or a cluster cost O(1) each, apart
// from the glyph that draw_list_add_cluster may have to make (glyph_atlas_get_at_level).

// Restricts drawing to the overlap of `clip` and the current clip until the matching
// draw_list_pop_clip. A pop without a push does nothing.
void draw_list_push_clip(DrawList *list, Rectangle clip);
void draw_list_pop_clip(DrawList *list);

// Instances that lie entirely outside the current clip are not added.
void draw_list_add_rectangle(DrawList *list, Rectangle rectangle, Color color);
// A frame `thickness` pixels wide along the inside of `rectangle`: up to four instances, of which
// no two share a pixel. The whole rectangle when opposite sides meet; nothing when `thickness` is
// not above 0.
void draw_list_add_border(DrawList *list, Rectangle rectangle, float thickness, Color color);
// One Text cluster whose first cell has its top-left corner at (x, y), which are whole pixels (a
// corner between pixels is taken as the pixel where a rectangle with that corner starts). The atlas
// is asked for the glyph only when the area a glyph can cover, the cluster's cells and one cell to
// either side, overlaps the clip, and for the one of the smoothing level of `color`
// (text_color_smoothing_level). A glyph without ink is not an instance.
void draw_list_add_cluster(DrawList *list, GlyphAtlas *atlas, float x, float y, String cluster_text, uint32_t cell_count,
                           FontStyle style, Color color);

// Draws `text` as one row of cells starting at (x, y), for labels and other single-line UI text.
// Every cluster kind is handled: an escape is drawn as its digits in `escape_color`, so that UI
// text which hides a character cannot be taken for text that contains those digits, and a tab
// character takes one cell. Stops before the first cluster that would pass `cell_limit` cells.
// Returns the cells used. Costs O(1) per cluster up to the one it stops at, whatever the clip.
uint32_t draw_list_add_text(DrawList *list, GlyphAtlas *atlas, float x, float y, String text, FontStyle style, Color color,
                            Color escape_color, uint32_t cell_limit);
// The cells draw_list_add_text would use for `text` without a limit, or UINT32_MAX when they are
// more than that. O(text.size).
uint32_t text_cell_count(String text);
