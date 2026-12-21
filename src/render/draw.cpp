#include "render/draw.h"

#include <math.h>

static_assert(sizeof(DrawInstance) == 32, "the shader in src/platform reads instances of 32 bytes");

bool rectangle_contains(Rectangle rectangle, float x, float y) {
    return x >= rectangle.x && x < rectangle.x + rectangle.width && y >= rectangle.y && y < rectangle.y + rectangle.height;
}

Rectangle rectangle_intersect(Rectangle a, Rectangle b) {
    float a_right = a.x + a.width;
    float a_bottom = a.y + a.height;
    float b_right = b.x + b.width;
    float b_bottom = b.y + b.height;
    float left = maximum(a.x, b.x);
    float top = maximum(a.y, b.y);
    float right = minimum(a_right, b_right);
    float bottom = minimum(a_bottom, b_bottom);
    // Every edge of both rectangles takes part in a comparison, so a NaN anywhere means no overlap.
    bool is_overlapping =
        a.x < b_right && b.x < a_right && a.y < b_bottom && b.y < a_bottom && left < right && top < bottom;
    if (!is_overlapping) return {};
    return {left, top, right - left, bottom - top};
}

static bool rectangle_equals(Rectangle a, Rectangle b) {
    return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height;
}

// The first pixel whose center lies at or after `edge`: the pixels of the span [start, end) are
// those from pixel_edge(start) up to, but not including, pixel_edge(end).
static float pixel_edge(float edge) {
    // Not ceilf(edge - 0.5f): above 2^23 the subtraction rounds to an even number.
    float whole = floorf(edge);
    return edge - whole > 0.5f ? whole + 1.0f : whole;
}

static bool rectangle_is_empty(Rectangle rectangle) {
    return !(rectangle.width > 0.0f && rectangle.height > 0.0f);
}

// The pixels of the span between the four edges that lie inside `clip`, which is on whole pixels;
// all zero when there are none. Takes edges instead of a Rectangle so that two spans which share an
// edge share its pixel boundary exactly, which x + (edge - x) does not promise.
static Rectangle clip_pixels_of_span(Rectangle clip, float left, float top, float right, float bottom) {
    float clip_right = clip.x + clip.width;
    float clip_bottom = clip.y + clip.height;
    float pixel_left = pixel_edge(left);
    float pixel_top = pixel_edge(top);
    float pixel_right = pixel_edge(right);
    float pixel_bottom = pixel_edge(bottom);
    // False as well when an edge is NaN, which every comparison with it is.
    bool is_visible = pixel_left < pixel_right && pixel_top < pixel_bottom && !rectangle_is_empty(clip) &&
                      pixel_left < clip_right && pixel_right > clip.x && pixel_top < clip_bottom && pixel_bottom > clip.y;
    if (!is_visible) return {};
    float visible_left = maximum(pixel_left, clip.x);
    float visible_top = maximum(pixel_top, clip.y);
    return {visible_left, visible_top, minimum(pixel_right, clip_right) - visible_left,
            minimum(pixel_bottom, clip_bottom) - visible_top};
}

static float frame_size_sanitize(float size) {
    if (!(size >= 1.0f)) return 0.0f;
    return floorf(minimum(size, DRAW_FRAME_SIZE_LIMIT));
}

static Rectangle draw_list_clip(const DrawList *list) {
    if (list->clip_depth > 0) return list->clip_stack[list->clip_depth - 1];
    return {0.0f, 0.0f, list->width, list->height};
}

static void draw_list_append(DrawList *list, Rectangle clip, DrawInstance instance) {
    DrawBatch *batch = list->batches.count > 0 ? &list->batches.items[list->batches.count - 1] : nullptr;
    bool is_batch_missing = batch == nullptr || !rectangle_equals(batch->clip, clip);
    if (list->instances.count == list->instances.capacity ||
        (is_batch_missing && list->batches.count == list->batches.capacity)) {
        list->is_truncated = true;
        return;
    }
    if (is_batch_missing) {
        batch = array_append(&list->batches);
        batch->clip = clip;
        batch->first_instance = (uint32_t)list->instances.count;
    }
    *array_append(&list->instances) = instance;
    batch->instance_count += 1;
}

static void draw_list_add_span(DrawList *list, float left, float top, float right, float bottom, Color color) {
    Rectangle clip = draw_list_clip(list);
    Rectangle visible = clip_pixels_of_span(clip, left, top, right, bottom);
    if (visible.width == 0.0f) return;
    draw_list_append(list, clip,
                     {visible.x, visible.y, visible.width, visible.height, 0.0f, 0.0f, color, DrawKind::Rectangle});
}

void draw_list_create(DrawList *list) {
    *list = {};
    list->instances = array_create<DrawInstance>(DRAW_INSTANCE_LIMIT);
    list->batches = array_create<DrawBatch>(DRAW_BATCH_LIMIT);
}

void draw_list_destroy(DrawList *list) {
    array_destroy(&list->instances);
    array_destroy(&list->batches);
    *list = {};
}

void draw_list_begin(DrawList *list, float width, float height) {
    array_clear(&list->instances);
    array_clear(&list->batches);
    list->clip_depth = 0;
    list->ignored_clip_push_count = 0;
    list->width = frame_size_sanitize(width);
    list->height = frame_size_sanitize(height);
    list->is_truncated = false;
}

void draw_list_push_clip(DrawList *list, Rectangle clip) {
    if (list->clip_depth == DRAW_CLIP_DEPTH_LIMIT) {
        if (list->ignored_clip_push_count < UINT32_MAX) list->ignored_clip_push_count += 1;
        list->is_truncated = true;
        return;
    }
    list->clip_stack[list->clip_depth] =
        clip_pixels_of_span(draw_list_clip(list), clip.x, clip.y, clip.x + clip.width, clip.y + clip.height);
    list->clip_depth += 1;
}

void draw_list_pop_clip(DrawList *list) {
    if (list->ignored_clip_push_count > 0) {
        list->ignored_clip_push_count -= 1;
    } else if (list->clip_depth > 0) {
        list->clip_depth -= 1;
    }
}

void draw_list_add_rectangle(DrawList *list, Rectangle rectangle, Color color) {
    draw_list_add_span(list, rectangle.x, rectangle.y, rectangle.x + rectangle.width, rectangle.y + rectangle.height, color);
}

void draw_list_add_border(DrawList *list, Rectangle rectangle, float thickness, Color color) {
    if (!(thickness > 0.0f)) return;
    float left = rectangle.x;
    float top = rectangle.y;
    float right = rectangle.x + rectangle.width;
    float bottom = rectangle.y + rectangle.height;
    float inner_left = left + thickness;
    float inner_top = top + thickness;
    float inner_right = right - thickness;
    float inner_bottom = bottom - thickness;
    if (!(inner_left < inner_right && inner_top < inner_bottom)) {
        // The sides meet: one rectangle, so that no pixel is blended twice.
        draw_list_add_span(list, left, top, right, bottom, color);
        return;
    }
    draw_list_add_span(list, left, top, right, inner_top, color);
    draw_list_add_span(list, left, inner_top, inner_left, inner_bottom, color);
    draw_list_add_span(list, inner_right, inner_top, right, inner_bottom, color);
    draw_list_add_span(list, left, inner_bottom, right, bottom, color);
}

void draw_list_add_cluster(DrawList *list, GlyphAtlas *atlas, float x, float y, String cluster_text, uint32_t cell_count,
                           FontStyle style, Color color) {
    Rectangle clip = draw_list_clip(list);
    if (rectangle_is_empty(clip)) return;
    float clip_right = clip.x + clip.width;
    float clip_bottom = clip.y + clip.height;
    // Where a rectangle with the same corner starts, should the corner not be on a whole pixel.
    float cell_x = pixel_edge(x);
    float cell_y = pixel_edge(y);

    // A glyph reaches at most one cell beyond its cells and never beyond its row, so a cluster
    // further outside the clip is skipped before it costs a lookup or a rasterization.
    float cells_width = (float)clamp<uint32_t>(cell_count, 1, GLYPH_ATLAS_CELL_COUNT_LIMIT) * atlas->cell_width;
    bool is_reaching_clip = cell_x - atlas->cell_width < clip_right && cell_x + cells_width + atlas->cell_width > clip.x &&
                            cell_y < clip_bottom && cell_y + atlas->cell_height > clip.y;
    if (!is_reaching_clip) return;

    // Neighbours mostly share their color.
    if (memcmp(&color, &list->cluster_color, sizeof(Color)) != 0) {
        list->cluster_color = color;
        list->cluster_smoothing_level = text_color_smoothing_level(color.red, color.green, color.blue);
    }
    AtlasGlyph glyph = glyph_atlas_get_at_level(atlas, cluster_text, cell_count, style, list->cluster_smoothing_level);
    if (glyph.width == 0) return;
    float glyph_x = cell_x + (float)glyph.offset_x;
    float glyph_y = cell_y + (float)glyph.offset_y;
    bool is_inside_clip = glyph_x < clip_right && glyph_x + (float)glyph.width > clip.x && glyph_y < clip_bottom &&
                          glyph_y + (float)glyph.height > clip.y;
    if (!is_inside_clip) return;
    draw_list_append(list, clip,
                     {glyph_x, glyph_y, (float)glyph.width, (float)glyph.height, (float)glyph.atlas_x, (float)glyph.atlas_y,
                      color, glyph.is_color ? DrawKind::ColorGlyph : DrawKind::Glyph});
}
