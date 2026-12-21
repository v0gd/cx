#pragma once

#include "base/base.h"
#include "base/memory.h"
#include "render/glyph_atlas.h"

// A frame is described as a flat list of quads, rebuilt from scratch every frame and drawn in the
// order it was built (later quads cover earlier ones). Coordinates are pixels with the origin at
// the top-left corner of the window. The platform layer turns the list into one instanced draw call
// per batch.

struct Color {   // sRGB, alpha not premultiplied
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
Rectangle rectangle_intersection(Rectangle a, Rectangle b);

enum struct DrawKind : uint32_t {
    Rectangle,    // a solid color
    Glyph,        // atlas coverage tinted with `color`
    ColorGlyph,   // atlas colors, faded by color.alpha
};

// The GPU instance format: 32 bytes, read by the shader in src/platform.
struct DrawInstance {
    float x;
    float y;
    float width;
    float height;
    float atlas_x;   // top-left texel of the image, which has the size of the quad
    float atlas_y;
    Color color;
    DrawKind kind;
};

// A run of instances that share a clip rectangle.
struct DrawBatch {
    Rectangle clip;
    uint32_t first_instance;
    uint32_t instance_count;
};

constexpr uint32_t DRAW_INSTANCE_LIMIT = 1u << 20;
constexpr uint32_t DRAW_BATCH_LIMIT = 1u << 14;
constexpr uint32_t DRAW_CLIP_DEPTH_LIMIT = 32;

struct DrawList {
    Array<DrawInstance> instances;
    Array<DrawBatch> batches;
    Rectangle clip_stack[DRAW_CLIP_DEPTH_LIMIT];
    uint32_t clip_depth;
    float width;
    float height;
    // An instance or batch did not fit and was dropped: the frame is incomplete but valid.
    bool is_truncated;
};

void draw_list_create(DrawList *list);
void draw_list_destroy(DrawList *list);
// Empties the list for a frame of the given size. The clip is the whole frame.
void draw_list_begin(DrawList *list, float width, float height);

// Restricts drawing to the overlap of `clip` and the current clip until the matching draw_pop_clip.
void draw_push_clip(DrawList *list, Rectangle clip);
void draw_pop_clip(DrawList *list);

// Quads that lie entirely outside the current clip are not added.
void draw_rectangle(DrawList *list, Rectangle rectangle, Color color);
// A frame `thickness` pixels wide along the inside of `rectangle`.
void draw_border(DrawList *list, Rectangle rectangle, float thickness, Color color);
// One Text cluster whose first cell has its top-left corner at (x, y).
void draw_cluster(DrawList *list, GlyphAtlas *atlas, float x, float y, String cluster_text, uint32_t cell_count,
                  FontStyle style, Color color);

// Draws `text` as one row of cells starting at (x, y), for labels and other single-line UI text.
// Every cluster kind is handled: escapes are drawn as their digits and a tab takes one cell.
// Stops before the first cluster that would pass `cell_limit` cells. Returns the cells used.
uint32_t draw_text(DrawList *list, GlyphAtlas *atlas, float x, float y, String text, FontStyle style, Color color,
                   uint32_t cell_limit);
// The cells draw_text would use for `text` without a limit.
uint32_t draw_text_cell_count(String text);
