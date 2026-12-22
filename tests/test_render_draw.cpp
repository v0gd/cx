#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#include <cstdio>
#include <mach-o/dyld.h>
#include <math.h>

#include "base/string.h"
#include "render/draw.h"
#include "render/glyph_atlas.h"
#include "test.h"
#include "text/utf8.h"

// A frame as the render target holds it: rows of BGRA from the top.
struct Frame {
    uint8_t *pixels;
    uint32_t width;
    uint32_t height;
};

static Frame frame_create(Arena *arena, uint32_t width, uint32_t height, Color background) {
    Frame frame = {};
    frame.pixels = arena_allocate(arena, maximum<uint64_t>((uint64_t)width * height * 4, 1), 4);
    ASSERT(frame.pixels != nullptr);
    frame.width = width;
    frame.height = height;
    for (uint64_t index = 0; index < (uint64_t)width * height; index += 1) {
        frame.pixels[index * 4 + 0] = background.blue;
        frame.pixels[index * 4 + 1] = background.green;
        frame.pixels[index * 4 + 2] = background.red;
        frame.pixels[index * 4 + 3] = background.alpha;
    }
    return frame;
}

static uint8_t *frame_pixel(const Frame *frame, uint32_t x, uint32_t y) {
    ASSERT(x < frame->width && y < frame->height);
    return frame->pixels + ((uint64_t)y * frame->width + x) * 4;
}

static uint8_t channel_from_float(float value) {
    return (uint8_t)(clamp(value, 0.0f, 1.0f) * 255.0f + 0.5f);
}

// result = source + destination * (1 - source.alpha) on the four channels of an 8-bit BGRA pixel.
static void pixel_blend(uint8_t *pixel, float source_blue, float source_green, float source_red, float source_alpha) {
    float kept = 1.0f - source_alpha;
    pixel[0] = channel_from_float(source_blue + (float)pixel[0] / 255.0f * kept);
    pixel[1] = channel_from_float(source_green + (float)pixel[1] / 255.0f * kept);
    pixel[2] = channel_from_float(source_red + (float)pixel[2] / 255.0f * kept);
    pixel[3] = channel_from_float(source_alpha + (float)pixel[3] / 255.0f * kept);
}

// Rectangle: source = (color.rgb, 1) * color.alpha
static void pixel_blend_rectangle(uint8_t *pixel, Color color) {
    float alpha = (float)color.alpha / 255.0f;
    pixel_blend(pixel, (float)color.blue / 255.0f * alpha, (float)color.green / 255.0f * alpha,
                (float)color.red / 255.0f * alpha, alpha);
}

// Glyph: source = (color.rgb, 1) * color.alpha * coverage
static void pixel_blend_glyph(uint8_t *pixel, Color color, uint8_t coverage) {
    float strength = (float)color.alpha / 255.0f * ((float)coverage / 255.0f);
    pixel_blend(pixel, (float)color.blue / 255.0f * strength, (float)color.green / 255.0f * strength,
                (float)color.red / 255.0f * strength, strength);
}

// ColorGlyph: source = texel * color.alpha, the texel being BGRA premultiplied by its alpha.
static void pixel_blend_color_glyph(uint8_t *pixel, Color color, const uint8_t *texel) {
    float alpha = (float)color.alpha / 255.0f;
    pixel_blend(pixel, (float)texel[0] / 255.0f * alpha, (float)texel[1] / 255.0f * alpha, (float)texel[2] / 255.0f * alpha,
                (float)texel[3] / 255.0f * alpha);
}

static uint32_t pixel_bound(float value, uint32_t limit) {
    if (!(value > 0.0f)) return 0;
    if (value >= (float)limit) return limit;
    return (uint32_t)value;
}

// Composites a draw list the way draw.h tells the renderer to: batches and instances in order, a
// pixel drawn when its center lies inside the instance and inside the clip of its batch, a glyph
// texel read without filtering, one texel per pixel.
static void frame_render(Frame *frame, const DrawList *list, const GlyphAtlas *atlas) {
    for (uint64_t batch_index = 0; batch_index < list->batches.count; batch_index += 1) {
        const DrawBatch *batch = &list->batches.items[batch_index];
        for (uint32_t offset = 0; offset < batch->instance_count; offset += 1) {
            const DrawInstance *instance = &list->instances.items[batch->first_instance + offset];
            // One pixel of margin around the instance; the center tests below decide.
            uint32_t first_x = pixel_bound(instance->x - 1.0f, frame->width);
            uint32_t first_y = pixel_bound(instance->y - 1.0f, frame->height);
            uint32_t end_x = pixel_bound(instance->x + instance->width + 2.0f, frame->width);
            uint32_t end_y = pixel_bound(instance->y + instance->height + 2.0f, frame->height);
            for (uint32_t pixel_y = first_y; pixel_y < end_y; pixel_y += 1) {
                float center_y = (float)pixel_y + 0.5f;
                if (!(center_y >= instance->y && center_y < instance->y + instance->height)) continue;
                if (!(center_y >= batch->clip.y && center_y < batch->clip.y + batch->clip.height)) continue;
                for (uint32_t pixel_x = first_x; pixel_x < end_x; pixel_x += 1) {
                    float center_x = (float)pixel_x + 0.5f;
                    if (!(center_x >= instance->x && center_x < instance->x + instance->width)) continue;
                    if (!(center_x >= batch->clip.x && center_x < batch->clip.x + batch->clip.width)) continue;
                    uint8_t *pixel = frame_pixel(frame, pixel_x, pixel_y);
                    if (instance->kind == DrawKind::Rectangle) {
                        pixel_blend_rectangle(pixel, instance->color);
                        continue;
                    }
                    uint32_t texel_x = (uint32_t)(instance->atlas_x + (center_x - instance->x));
                    uint32_t texel_y = (uint32_t)(instance->atlas_y + (center_y - instance->y));
                    const AtlasTexture *texture = instance->kind == DrawKind::Glyph ? &atlas->coverage : &atlas->color;
                    ASSERT(texel_x < texture->width && texel_y < texture->height);
                    const uint8_t *texel =
                        texture->pixels + ((uint64_t)texel_y * texture->width + texel_x) * texture->texel_size;
                    if (instance->kind == DrawKind::Glyph) {
                        pixel_blend_glyph(pixel, instance->color, texel[0]);
                    } else {
                        pixel_blend_color_glyph(pixel, instance->color, texel);
                    }
                }
            }
        }
    }
}

static bool frame_write_png(const Frame *frame, String path) {
    CGColorSpaceRef color_space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGDataProviderRef provider =
        CGDataProviderCreateWithData(nullptr, frame->pixels, (uint64_t)frame->width * frame->height * 4, nullptr);
    CGImageRef image = CGImageCreate(frame->width, frame->height, 8, 32, (uint64_t)frame->width * 4, color_space,
                                     (uint32_t)kCGImageAlphaNoneSkipFirst | (uint32_t)kCGBitmapByteOrder32Little, provider,
                                     nullptr, false, kCGRenderingIntentDefault);
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(kCFAllocatorDefault, path.data, (CFIndex)path.size, false);
    CGImageDestinationRef destination = CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, nullptr);
    bool is_written = false;
    if (destination != nullptr) {
        CGImageDestinationAddImage(destination, image, nullptr);
        is_written = CGImageDestinationFinalize(destination);
        CFRelease(destination);
    }
    CFRelease(url);
    CGImageRelease(image);
    CGDataProviderRelease(provider);
    CGColorSpaceRelease(color_space);
    return is_written;
}

// The directory of this executable, which is the build directory.
static String build_directory(Arena *arena) {
    char path[4096];
    uint32_t path_capacity = sizeof(path);
    if (_NSGetExecutablePath(path, &path_capacity) != 0) return string_literal(".");
    return string_copy(path_directory(string_from_c_string(path)), arena);
}

static uint32_t random_below(uint64_t *state, uint32_t limit) {
    return (uint32_t)(random_next(state) % limit);
}

// A multiple of a quarter in [low, high], so that edges fall on pixel centers as often as beside them.
static float random_quarter(uint64_t *state, int32_t low, int32_t high) {
    return (float)low + (float)random_below(state, (uint32_t)(high - low) * 4 + 1) / 4.0f;
}

static Color random_color(uint64_t *state) {
    static const uint8_t ALPHAS[] = {255, 255, 255, 0, 1, 127, 128, 254};
    uint64_t bits = random_next(state);
    uint32_t alpha_choice = random_below(state, 12);
    uint8_t alpha = alpha_choice < 8 ? ALPHAS[alpha_choice] : (uint8_t)(bits >> 24);
    return {(uint8_t)bits, (uint8_t)(bits >> 8), (uint8_t)(bits >> 16), alpha};
}

static bool float_is_whole(float value) {
    return value == floorf(value);
}

static bool rectangles_are_equal(Rectangle a, Rectangle b) {
    return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height;
}

// What every list must satisfy, whatever was put into it.
static void draw_list_check(const DrawList *list, const GlyphAtlas *atlas) {
    CHECK(list->instances.count <= DRAW_INSTANCE_LIMIT);
    CHECK(list->batches.count <= DRAW_BATCH_LIMIT);
    CHECK(list->clip_depth <= DRAW_CLIP_DEPTH_LIMIT);
    uint64_t next_instance = 0;
    bool is_valid = true;
    for (uint64_t batch_index = 0; batch_index < list->batches.count; batch_index += 1) {
        const DrawBatch *batch = &list->batches.items[batch_index];
        Rectangle clip = batch->clip;
        is_valid = is_valid && batch->first_instance == next_instance && batch->instance_count > 0;
        is_valid = is_valid && float_is_whole(clip.x) && float_is_whole(clip.y) && float_is_whole(clip.width) &&
                   float_is_whole(clip.height);
        is_valid = is_valid && clip.x >= 0.0f && clip.y >= 0.0f && clip.width > 0.0f && clip.height > 0.0f &&
                   clip.x + clip.width <= list->width && clip.y + clip.height <= list->height;
        if (batch_index > 0) is_valid = is_valid && !rectangles_are_equal(list->batches.items[batch_index - 1].clip, clip);
        for (uint32_t offset = 0; offset < batch->instance_count && next_instance + offset < list->instances.count;
             offset += 1) {
            const DrawInstance *instance = &list->instances.items[next_instance + offset];
            is_valid = is_valid && float_is_whole(instance->x) && float_is_whole(instance->y) && instance->width >= 1.0f &&
                       instance->height >= 1.0f && float_is_whole(instance->width) && float_is_whole(instance->height);
            bool is_overlapping = instance->x < clip.x + clip.width && instance->x + instance->width > clip.x &&
                                  instance->y < clip.y + clip.height && instance->y + instance->height > clip.y;
            is_valid = is_valid && is_overlapping;
            if (instance->kind == DrawKind::Rectangle) {
                is_valid = is_valid && instance->x >= clip.x && instance->y >= clip.y &&
                           instance->x + instance->width <= clip.x + clip.width &&
                           instance->y + instance->height <= clip.y + clip.height;
            } else {
                is_valid = is_valid && (instance->kind == DrawKind::Glyph || instance->kind == DrawKind::ColorGlyph);
                const AtlasTexture *texture = instance->kind == DrawKind::Glyph ? &atlas->coverage : &atlas->color;
                is_valid = is_valid && float_is_whole(instance->atlas_x) && float_is_whole(instance->atlas_y) &&
                           instance->atlas_x >= 0.0f && instance->atlas_y >= 0.0f &&
                           instance->atlas_x + instance->width <= (float)texture->width &&
                           instance->atlas_y + instance->height <= (float)texture->height;
            }
        }
        next_instance += batch->instance_count;
    }
    CHECK(is_valid);
    CHECK(next_instance == list->instances.count);
}

// An independent model of the draw list: it never looks at instances or batches. Every operation
// is applied at once to a frame, pixel by pixel, from the words of draw.h: a pixel is touched when
// its center lies inside the shape, inside the frame and inside every clip that is pushed.
struct Model {
    Frame frame;
    Rectangle clips[DRAW_CLIP_DEPTH_LIMIT];
    uint32_t clip_count;
    uint32_t ignored_push_count;
    bool has_ignored_push;
};

static bool point_is_inside(Rectangle rectangle, float x, float y) {
    return x >= rectangle.x && x < rectangle.x + rectangle.width && y >= rectangle.y && y < rectangle.y + rectangle.height;
}

static bool model_shows_pixel(const Model *model, uint32_t pixel_x, uint32_t pixel_y) {
    for (uint32_t index = 0; index < model->clip_count; index += 1) {
        if (!point_is_inside(model->clips[index], (float)pixel_x + 0.5f, (float)pixel_y + 0.5f)) return false;
    }
    return true;
}

static void model_push_clip(Model *model, Rectangle clip) {
    if (model->clip_count == DRAW_CLIP_DEPTH_LIMIT) {
        model->ignored_push_count += 1;
        model->has_ignored_push = true;
        return;
    }
    model->clips[model->clip_count] = clip;
    model->clip_count += 1;
}

static void model_pop_clip(Model *model) {
    if (model->ignored_push_count > 0) {
        model->ignored_push_count -= 1;
    } else if (model->clip_count > 0) {
        model->clip_count -= 1;
    }
}

static void model_add_rectangle(Model *model, Rectangle rectangle, Color color) {
    for (uint32_t pixel_y = 0; pixel_y < model->frame.height; pixel_y += 1) {
        for (uint32_t pixel_x = 0; pixel_x < model->frame.width; pixel_x += 1) {
            if (!point_is_inside(rectangle, (float)pixel_x + 0.5f, (float)pixel_y + 0.5f)) continue;
            if (!model_shows_pixel(model, pixel_x, pixel_y)) continue;
            pixel_blend_rectangle(frame_pixel(&model->frame, pixel_x, pixel_y), color);
        }
    }
}

static void model_add_border(Model *model, Rectangle rectangle, float thickness, Color color) {
    if (!(thickness > 0.0f)) return;
    float right = rectangle.x + rectangle.width;
    float bottom = rectangle.y + rectangle.height;
    for (uint32_t pixel_y = 0; pixel_y < model->frame.height; pixel_y += 1) {
        for (uint32_t pixel_x = 0; pixel_x < model->frame.width; pixel_x += 1) {
            float center_x = (float)pixel_x + 0.5f;
            float center_y = (float)pixel_y + 0.5f;
            if (!point_is_inside(rectangle, center_x, center_y)) continue;
            // Inside the hole that the four sides leave open.
            if (center_x >= rectangle.x + thickness && center_x < right - thickness && center_y >= rectangle.y + thickness &&
                center_y < bottom - thickness) {
                continue;
            }
            if (!model_shows_pixel(model, pixel_x, pixel_y)) continue;
            pixel_blend_rectangle(frame_pixel(&model->frame, pixel_x, pixel_y), color);
        }
    }
}

// `x` and `y` are finite.
static void model_add_cluster(Model *model, GlyphAtlas *atlas, float x, float y, String cluster_text, uint32_t cell_count,
                              FontStyle style, Color color) {
    AtlasGlyph glyph = glyph_atlas_get_at_level(atlas, cluster_text, cell_count, style,
                                                text_color_smoothing_level(color.red, color.green, color.blue));
    if (glyph.width == 0) return;
    // The first pixel whose center is not before the corner, in more precision than the list has.
    int64_t glyph_x = (int64_t)ceil((double)x - 0.5) + glyph.offset_x;
    int64_t glyph_y = (int64_t)ceil((double)y - 0.5) + glyph.offset_y;
    const AtlasTexture *texture = glyph.is_color ? &atlas->color : &atlas->coverage;
    for (uint32_t row = 0; row < glyph.height; row += 1) {
        for (uint32_t column = 0; column < glyph.width; column += 1) {
            int64_t pixel_x = glyph_x + column;
            int64_t pixel_y = glyph_y + row;
            if (pixel_x < 0 || pixel_y < 0 || pixel_x >= model->frame.width || pixel_y >= model->frame.height) continue;
            if (!model_shows_pixel(model, (uint32_t)pixel_x, (uint32_t)pixel_y)) continue;
            const uint8_t *texel =
                texture->pixels +
                ((uint64_t)(glyph.atlas_y + row) * texture->width + glyph.atlas_x + column) * texture->texel_size;
            uint8_t *pixel = frame_pixel(&model->frame, (uint32_t)pixel_x, (uint32_t)pixel_y);
            if (glyph.is_color) {
                pixel_blend_color_glyph(pixel, color, texel);
            } else {
                pixel_blend_glyph(pixel, color, texel[0]);
            }
        }
    }
}

// Renders `list` and compares it with the frame of the model. Prints the first pixel that differs.
static bool model_matches_list(const Model *model, const DrawList *list, const GlyphAtlas *atlas, Color background,
                               Arena *arena) {
    uint64_t arena_mark = arena->used_size;
    Frame rendered = frame_create(arena, model->frame.width, model->frame.height, background);
    frame_render(&rendered, list, atlas);
    bool is_equal = true;
    for (uint32_t pixel_y = 0; pixel_y < rendered.height && is_equal; pixel_y += 1) {
        for (uint32_t pixel_x = 0; pixel_x < rendered.width && is_equal; pixel_x += 1) {
            const uint8_t *expected = frame_pixel(&model->frame, pixel_x, pixel_y);
            const uint8_t *actual = frame_pixel(&rendered, pixel_x, pixel_y);
            if (memcmp(expected, actual, 4) != 0) {
                is_equal = false;
                printf("pixel (%u, %u): the model has BGRA %u %u %u %u, the draw list %u %u %u %u\n", pixel_x, pixel_y,
                       expected[0], expected[1], expected[2], expected[3], actual[0], actual[1], actual[2], actual[3]);
            }
        }
    }
    arena_rewind(arena, arena_mark);
    return is_equal;
}

// The instance that adding `rectangle` leaves, all zero when it leaves none.
static Rectangle list_added_rectangle(DrawList *list, Rectangle rectangle) {
    uint64_t instance_count = list->instances.count;
    draw_list_add_rectangle(list, rectangle, {0, 0, 0, 0});
    if (list->instances.count == instance_count) return {};
    DrawInstance instance = list->instances.items[instance_count];
    return {instance.x, instance.y, instance.width, instance.height};
}

// The clip that is in force, read off a rectangle larger than any frame of these tests.
static Rectangle list_visible_clip(DrawList *list) {
    return list_added_rectangle(list, {-1.0e6f, -1.0e6f, 4.0e6f, 4.0e6f});
}

constexpr Color TEST_BACKGROUND = {30, 31, 34, 255};

static void test_blend_formulas() {
    uint8_t pixel[4] = {255, 0, 0, 255};
    pixel_blend_rectangle(pixel, {255, 0, 0, 128});
    CHECK(pixel[0] == 127 && pixel[1] == 0 && pixel[2] == 128 && pixel[3] == 255);

    uint8_t opaque[4] = {10, 20, 30, 40};
    pixel_blend_rectangle(opaque, {1, 2, 3, 255});
    CHECK(opaque[0] == 3 && opaque[1] == 2 && opaque[2] == 1 && opaque[3] == 255);

    uint8_t untouched[4] = {10, 20, 30, 40};
    pixel_blend_rectangle(untouched, {200, 100, 50, 0});
    CHECK(untouched[0] == 10 && untouched[1] == 20 && untouched[2] == 30 && untouched[3] == 40);
    pixel_blend_glyph(untouched, {200, 100, 50, 255}, 0);
    CHECK(untouched[0] == 10 && untouched[1] == 20 && untouched[2] == 30 && untouched[3] == 40);

    uint8_t covered[4] = {255, 0, 0, 255};
    pixel_blend_glyph(covered, {255, 0, 0, 255}, 128);
    CHECK(covered[0] == 127 && covered[1] == 0 && covered[2] == 128 && covered[3] == 255);
    uint8_t faded[4] = {255, 0, 0, 255};
    pixel_blend_glyph(faded, {255, 0, 0, 128}, 255);
    CHECK(faded[0] == 127 && faded[1] == 0 && faded[2] == 128 && faded[3] == 255);
    uint8_t quarter[4] = {0, 0, 0, 255};
    pixel_blend_glyph(quarter, {255, 255, 255, 128}, 128);
    CHECK(quarter[0] == 64 && quarter[1] == 64 && quarter[2] == 64 && quarter[3] == 255);

    // A color texel is already premultiplied: half-transparent pure red is (0, 0, 128, 128).
    const uint8_t texel[4] = {0, 0, 128, 128};
    uint8_t tinted[4] = {255, 0, 0, 255};
    pixel_blend_color_glyph(tinted, {9, 9, 9, 255}, texel);
    CHECK(tinted[0] == 127 && tinted[1] == 0 && tinted[2] == 128 && tinted[3] == 255);
    uint8_t half[4] = {255, 0, 0, 255};
    pixel_blend_color_glyph(half, {9, 9, 9, 128}, texel);
    CHECK(half[0] == 191 && half[1] == 0 && half[2] == 64 && half[3] == 255);

    // The rasterizer reads both textures at the texel that belongs to the pixel.
    Arena arena = arena_create(1 << 20);
    GlyphAtlas atlas = {};
    atlas.coverage.pixels = arena_allocate(&arena, 16, 1);
    atlas.coverage.width = 4;
    atlas.coverage.height = 4;
    atlas.coverage.texel_size = 1;
    atlas.color.pixels = arena_allocate(&arena, 64, 1);
    atlas.color.width = 4;
    atlas.color.height = 4;
    atlas.color.texel_size = 4;
    for (uint32_t index = 0; index < 16; index += 1) {
        atlas.coverage.pixels[index] = (uint8_t)(index * 17);
        atlas.color.pixels[index * 4 + 1] = (uint8_t)(index * 17);
        atlas.color.pixels[index * 4 + 3] = 255;
    }
    DrawList list = {};
    draw_list_create(&list);
    draw_list_begin(&list, 8.0f, 8.0f);
    *array_append(&list.batches) = {{1.0f, 0.0f, 7.0f, 8.0f}, 0, 2};
    *array_append(&list.instances) = {0.0f, 1.0f, 2.0f, 2.0f, 2.0f, 1.0f, {255, 255, 255, 255}, DrawKind::Glyph};
    *array_append(&list.instances) = {4.0f, 4.0f, 2.0f, 2.0f, 1.0f, 2.0f, {0, 0, 0, 255}, DrawKind::ColorGlyph};
    Frame frame = frame_create(&arena, 8, 8, {0, 0, 0, 255});
    frame_render(&frame, &list, &atlas);
    for (uint32_t pixel_y = 0; pixel_y < 8; pixel_y += 1) {
        for (uint32_t pixel_x = 0; pixel_x < 8; pixel_x += 1) {
            uint8_t expected_gray = 0;
            uint8_t expected_green = 0;
            // The clip of the batch hides the left column of the first glyph.
            if (pixel_x == 1 && pixel_y >= 1 && pixel_y < 3) expected_gray = (uint8_t)((pixel_y * 4 + 3) * 17);
            if (pixel_x >= 4 && pixel_x < 6 && pixel_y >= 4 && pixel_y < 6) {
                expected_green = (uint8_t)(((pixel_y - 2) * 4 + (pixel_x - 3)) * 17);
            }
            const uint8_t *rendered = frame_pixel(&frame, pixel_x, pixel_y);
            CHECK(rendered[0] == expected_gray && rendered[2] == expected_gray && rendered[3] == 255);
            CHECK(rendered[1] == (expected_gray != 0 ? expected_gray : expected_green));
        }
    }
    draw_list_destroy(&list);
    arena_destroy(&arena);
}

static void test_rectangle_functions() {
    Rectangle rectangle = {2.0f, 3.0f, 4.0f, 5.0f};
    CHECK(rectangle_contains(rectangle, 2.0f, 3.0f));
    CHECK(rectangle_contains(rectangle, 5.75f, 7.75f));
    CHECK(!rectangle_contains(rectangle, 6.0f, 3.0f));
    CHECK(!rectangle_contains(rectangle, 2.0f, 8.0f));
    CHECK(!rectangle_contains(rectangle, 1.99f, 3.0f));
    CHECK(!rectangle_contains(rectangle, 2.0f, 2.99f));
    CHECK(!rectangle_contains({2.0f, 3.0f, 0.0f, 5.0f}, 2.0f, 3.0f));
    CHECK(!rectangle_contains({2.0f, 3.0f, -4.0f, 5.0f}, 1.0f, 4.0f));
    CHECK(!rectangle_contains({}, 0.0f, 0.0f));
    CHECK(!rectangle_contains(rectangle, NAN, 4.0f));
    CHECK(!rectangle_contains({NAN, 3.0f, 4.0f, 5.0f}, 3.0f, 4.0f));
    CHECK(!rectangle_contains({2.0f, 3.0f, NAN, 5.0f}, 3.0f, 4.0f));
    CHECK(rectangle_contains({2.0f, 3.0f, INFINITY, INFINITY}, 1.0e30f, 1.0e30f));

    Rectangle overlap = rectangle_intersect(rectangle, {4.0f, 0.0f, 10.0f, 5.0f});
    CHECK(rectangles_are_equal(overlap, {4.0f, 3.0f, 2.0f, 2.0f}));
    CHECK(rectangles_are_equal(rectangle_intersect(rectangle, {3.0f, 4.0f, 1.0f, 1.0f}), {3.0f, 4.0f, 1.0f, 1.0f}));
    CHECK(rectangles_are_equal(rectangle_intersect(rectangle, rectangle), rectangle));
    Rectangle touching = rectangle_intersect(rectangle, {6.0f, 3.0f, 4.0f, 5.0f});
    CHECK(touching.width == 0.0f && touching.height == 0.0f);
    Rectangle apart = rectangle_intersect(rectangle, {20.0f, 30.0f, 4.0f, 5.0f});
    CHECK(apart.width == 0.0f && apart.height == 0.0f);
    Rectangle below = rectangle_intersect(rectangle, {3.0f, 30.0f, 1.0f, 1.0f});
    CHECK(below.width == 0.0f && below.height == 0.0f);
    Rectangle negative = rectangle_intersect(rectangle, {5.0f, 6.0f, -2.0f, -2.0f});
    CHECK(negative.width == 0.0f && negative.height == 0.0f);
    Rectangle not_a_number = rectangle_intersect(rectangle, {NAN, 3.0f, 4.0f, 5.0f});
    CHECK(not_a_number.width == 0.0f && not_a_number.height == 0.0f);
    not_a_number = rectangle_intersect({2.0f, 3.0f, 4.0f, NAN}, rectangle);
    CHECK(not_a_number.width == 0.0f && not_a_number.height == 0.0f);
    CHECK(rectangles_are_equal(rectangle_intersect({0.0f, 0.0f, INFINITY, INFINITY}, rectangle), rectangle));

    // Against the points of a grid: the overlap contains exactly the points both rectangles contain.
    uint64_t seed = 11;
    uint64_t state = seed;
    for (uint32_t round = 0; round < 2000; round += 1) {
        uint64_t failure_count = test_failure_count;
        Rectangle a = {random_quarter(&state, -4, 12), random_quarter(&state, -4, 12), random_quarter(&state, -2, 10),
                       random_quarter(&state, -2, 10)};
        Rectangle b = {random_quarter(&state, -4, 12), random_quarter(&state, -4, 12), random_quarter(&state, -2, 10),
                       random_quarter(&state, -2, 10)};
        Rectangle both = rectangle_intersect(a, b);
        CHECK(rectangles_are_equal(both, rectangle_intersect(b, a)));
        CHECK(both.width >= 0.0f && both.height >= 0.0f && (both.width > 0.0f) == (both.height > 0.0f));
        bool is_equal = true;
        for (int32_t step_y = -24; step_y < 96; step_y += 1) {
            for (int32_t step_x = -24; step_x < 96; step_x += 1) {
                float x = (float)step_x / 4.0f;
                float y = (float)step_y / 4.0f;
                bool is_in_both = rectangle_contains(a, x, y) && rectangle_contains(b, x, y);
                if (rectangle_contains(both, x, y) != is_in_both) is_equal = false;
            }
        }
        CHECK(is_equal);
        if (test_failure_count != failure_count) {
            printf("test_rectangle_functions: seed %llu round %u\n", (unsigned long long)seed, round);
        }
    }
}

static void test_begin() {
    DrawList list = {};
    draw_list_create(&list);
    CHECK(list.instances.capacity == DRAW_INSTANCE_LIMIT && list.batches.capacity == DRAW_BATCH_LIMIT);
    draw_list_begin(&list, 100.0f, 50.0f);
    CHECK(list.width == 100.0f && list.height == 50.0f);
    CHECK(list.instances.count == 0 && list.batches.count == 0 && list.clip_depth == 0 && !list.is_truncated);

    // The clip is the whole frame.
    draw_list_add_rectangle(&list, {-10.0f, -10.0f, 500.0f, 500.0f}, {1, 2, 3, 4});
    CHECK(list.instances.count == 1 && list.batches.count == 1);
    DrawInstance instance = list.instances.items[0];
    CHECK(instance.x == 0.0f && instance.y == 0.0f && instance.width == 100.0f && instance.height == 50.0f);
    CHECK(instance.kind == DrawKind::Rectangle && instance.color.red == 1 && instance.color.green == 2 &&
          instance.color.blue == 3 && instance.color.alpha == 4);
    DrawBatch batch = list.batches.items[0];
    CHECK(rectangles_are_equal(batch.clip, {0.0f, 0.0f, 100.0f, 50.0f}));
    CHECK(batch.first_instance == 0 && batch.instance_count == 1);

    for (uint32_t index = 0; index < DRAW_CLIP_DEPTH_LIMIT + 3; index += 1) {
        draw_list_push_clip(&list, {1.0f, 1.0f, 5.0f, 5.0f});
    }
    CHECK(list.is_truncated && list.ignored_clip_push_count == 3 && list.clip_depth == DRAW_CLIP_DEPTH_LIMIT);
    draw_list_begin(&list, 7.0f, 9.0f);
    CHECK(list.width == 7.0f && list.height == 9.0f);
    CHECK(list.instances.count == 0 && list.batches.count == 0 && list.clip_depth == 0 &&
          list.ignored_clip_push_count == 0 && !list.is_truncated);
    CHECK(rectangles_are_equal(list_visible_clip(&list), {0.0f, 0.0f, 7.0f, 9.0f}));

    // A frame has whole pixels, at most DRAW_FRAME_SIZE_LIMIT of them each way.
    draw_list_begin(&list, 10.9f, 20.2f);
    CHECK(list.width == 10.0f && list.height == 20.0f);
    draw_list_begin(&list, -5.0f, NAN);
    CHECK(list.width == 0.0f && list.height == 0.0f);
    draw_list_begin(&list, 0.5f, 1.0f);
    CHECK(list.width == 0.0f && list.height == 1.0f);
    draw_list_begin(&list, INFINITY, 1.0e30f);
    CHECK(list.width == DRAW_FRAME_SIZE_LIMIT && list.height == DRAW_FRAME_SIZE_LIMIT);
    draw_list_begin(&list, -INFINITY, 3.0f);
    CHECK(list.width == 0.0f && list.height == 3.0f);
    draw_list_destroy(&list);
    CHECK(list.instances.items == nullptr && list.batches.items == nullptr && list.instances.capacity == 0);
}

static void test_empty_frame() {
    GlyphAtlas atlas = {};
    glyph_atlas_create(&atlas, {}, 13.0f, 1.0f, 1.0f);
    DrawList list = {};
    draw_list_create(&list);
    const float SIZES[][2] = {{0.0f, 0.0f}, {0.0f, 40.0f}, {40.0f, 0.0f}};
    for (uint32_t index = 0; index < 3; index += 1) {
        draw_list_begin(&list, SIZES[index][0], SIZES[index][1]);
        draw_list_add_rectangle(&list, {-5.0f, -5.0f, 100.0f, 100.0f}, {1, 2, 3, 255});
        draw_list_add_border(&list, {-5.0f, -5.0f, 100.0f, 100.0f}, 2.0f, {1, 2, 3, 255});
        draw_list_add_cluster(&list, &atlas, 0.0f, 0.0f, string_literal("M"), 1, FontStyle::Regular, {1, 2, 3, 255});
        draw_list_add_cluster(&list, &atlas, -3.0f, -3.0f, string_literal("M"), 1, FontStyle::Regular, {1, 2, 3, 255});
        draw_list_push_clip(&list, {-5.0f, -5.0f, 100.0f, 100.0f});
        draw_list_add_rectangle(&list, {-5.0f, -5.0f, 100.0f, 100.0f}, {1, 2, 3, 255});
        draw_list_add_cluster(&list, &atlas, -3.0f, -3.0f, string_literal("M"), 1, FontStyle::Regular, {1, 2, 3, 255});
        draw_list_pop_clip(&list);
        CHECK(list.instances.count == 0 && list.batches.count == 0 && !list.is_truncated);
    }
    // Nothing was visible, so nothing was asked of the atlas.
    CHECK(atlas.glyph_count == 0 && atlas.used_glyph_count == 0);
    draw_list_destroy(&list);
    glyph_atlas_destroy(&atlas);
}

static void test_zero_value_list() {
    DrawList list = {};
    draw_list_push_clip(&list, {0.0f, 0.0f, 5.0f, 5.0f});
    draw_list_add_rectangle(&list, {0.0f, 0.0f, 5.0f, 5.0f}, {1, 2, 3, 255});
    draw_list_add_border(&list, {0.0f, 0.0f, 5.0f, 5.0f}, 1.0f, {1, 2, 3, 255});
    draw_list_pop_clip(&list);
    draw_list_pop_clip(&list);
    CHECK(list.instances.count == 0 && list.batches.count == 0 && list.clip_depth == 0);

    // Without storage every instance is one that does not fit.
    draw_list_begin(&list, 10.0f, 10.0f);
    CHECK(!list.is_truncated);
    draw_list_add_rectangle(&list, {0.0f, 0.0f, 5.0f, 5.0f}, {1, 2, 3, 255});
    CHECK(list.instances.count == 0 && list.batches.count == 0 && list.is_truncated);
    draw_list_destroy(&list);
    CHECK(list.width == 0.0f && !list.is_truncated);
}

static void test_clip_nesting() {
    DrawList list = {};
    draw_list_create(&list);
    draw_list_begin(&list, 100.0f, 80.0f);
    CHECK(rectangles_are_equal(list_visible_clip(&list), {0.0f, 0.0f, 100.0f, 80.0f}));

    draw_list_push_clip(&list, {10.0f, 10.0f, 50.0f, 50.0f});
    CHECK(list.clip_depth == 1);
    CHECK(rectangles_are_equal(list_visible_clip(&list), {10.0f, 10.0f, 50.0f, 50.0f}));
    // The overlap with the clip in force, not the new rectangle alone.
    draw_list_push_clip(&list, {40.0f, 0.0f, 100.0f, 30.0f});
    CHECK(list.clip_depth == 2);
    CHECK(rectangles_are_equal(list_visible_clip(&list), {40.0f, 10.0f, 20.0f, 20.0f}));
    // A clip that does not overlap hides everything, also for the clips pushed inside it.
    draw_list_push_clip(&list, {0.0f, 0.0f, 5.0f, 5.0f});
    CHECK(list_visible_clip(&list).width == 0.0f);
    draw_list_push_clip(&list, {0.0f, 0.0f, 100.0f, 80.0f});
    CHECK(list.clip_depth == 4 && list_visible_clip(&list).width == 0.0f);
    draw_list_pop_clip(&list);
    draw_list_pop_clip(&list);
    CHECK(rectangles_are_equal(list_visible_clip(&list), {40.0f, 10.0f, 20.0f, 20.0f}));
    draw_list_pop_clip(&list);
    CHECK(rectangles_are_equal(list_visible_clip(&list), {10.0f, 10.0f, 50.0f, 50.0f}));
    draw_list_pop_clip(&list);
    CHECK(list.clip_depth == 0);
    CHECK(rectangles_are_equal(list_visible_clip(&list), {0.0f, 0.0f, 100.0f, 80.0f}));

    // A clip never reaches beyond the frame, and holds the pixels whose centers lie inside it.
    draw_list_push_clip(&list, {-20.0f, -20.0f, 500.0f, 500.0f});
    CHECK(rectangles_are_equal(list_visible_clip(&list), {0.0f, 0.0f, 100.0f, 80.0f}));
    draw_list_pop_clip(&list);
    draw_list_push_clip(&list, {10.5f, 10.25f, 5.0f, 5.5f});
    CHECK(rectangles_are_equal(list_visible_clip(&list), {10.0f, 10.0f, 5.0f, 6.0f}));
    draw_list_pop_clip(&list);
    draw_list_push_clip(&list, {10.75f, 10.75f, 5.0f, 5.5f});
    CHECK(rectangles_are_equal(list_visible_clip(&list), {11.0f, 11.0f, 5.0f, 5.0f}));
    draw_list_pop_clip(&list);
    draw_list_push_clip(&list, {10.75f, 10.5f, 0.5f, 1.0f});
    CHECK(list_visible_clip(&list).width == 0.0f);
    draw_list_pop_clip(&list);
    draw_list_push_clip(&list, {10.0f, 10.0f, 0.0f, 10.0f});
    CHECK(list_visible_clip(&list).width == 0.0f);
    draw_list_pop_clip(&list);
    draw_list_push_clip(&list, {30.0f, 30.0f, -10.0f, -10.0f});
    CHECK(list_visible_clip(&list).width == 0.0f);
    draw_list_pop_clip(&list);
    CHECK(list.clip_depth == 0 && !list.is_truncated);
    draw_list_destroy(&list);
}

static Rectangle nested_clip(uint32_t depth) {
    return {(float)depth, (float)depth, 100.0f - 2.0f * (float)depth, 100.0f - 2.0f * (float)depth};
}

static void test_clip_depth_limit() {
    constexpr uint32_t PUSH_COUNT = DRAW_CLIP_DEPTH_LIMIT + 8;
    DrawList list = {};
    draw_list_create(&list);
    draw_list_begin(&list, 100.0f, 100.0f);
    for (uint32_t index = 0; index < PUSH_COUNT; index += 1) {
        draw_list_push_clip(&list, nested_clip(index));
        uint32_t honoured = minimum(index, DRAW_CLIP_DEPTH_LIMIT - 1);
        CHECK(list.clip_depth == honoured + 1);
        CHECK(list.ignored_clip_push_count == index - honoured);
        CHECK(list.is_truncated == (index >= DRAW_CLIP_DEPTH_LIMIT));
        // A push beyond the limit leaves the clip as it is.
        CHECK(rectangles_are_equal(list_visible_clip(&list), nested_clip(honoured)));
    }
    // The pops of the ignored pushes match them and change nothing either.
    for (uint32_t remaining = PUSH_COUNT; remaining > 0; remaining -= 1) {
        draw_list_pop_clip(&list);
        uint32_t depth = minimum(remaining - 1, DRAW_CLIP_DEPTH_LIMIT);
        CHECK(list.clip_depth == depth && list.ignored_clip_push_count == remaining - 1 - depth);
        CHECK(rectangles_are_equal(list_visible_clip(&list),
                                   depth == 0 ? Rectangle{0.0f, 0.0f, 100.0f, 100.0f} : nested_clip(depth - 1)));
    }
    CHECK(list.is_truncated);

    // Exactly the limit is not a truncation.
    draw_list_begin(&list, 100.0f, 100.0f);
    for (uint32_t index = 0; index < DRAW_CLIP_DEPTH_LIMIT; index += 1) {
        draw_list_push_clip(&list, {1.0f, 1.0f, 50.0f, 50.0f});
    }
    CHECK(!list.is_truncated && list.clip_depth == DRAW_CLIP_DEPTH_LIMIT && list.ignored_clip_push_count == 0);
    draw_list_push_clip(&list, {2.0f, 2.0f, 5.0f, 5.0f});
    CHECK(list.is_truncated && list.clip_depth == DRAW_CLIP_DEPTH_LIMIT && list.ignored_clip_push_count == 1);
    CHECK(rectangles_are_equal(list_visible_clip(&list), {1.0f, 1.0f, 50.0f, 50.0f}));
    draw_list_destroy(&list);
}

static void test_unbalanced_pops() {
    DrawList list = {};
    draw_list_create(&list);
    draw_list_begin(&list, 30.0f, 20.0f);
    for (uint32_t index = 0; index < 5; index += 1) draw_list_pop_clip(&list);
    CHECK(list.clip_depth == 0 && list.ignored_clip_push_count == 0 && !list.is_truncated);
    CHECK(rectangles_are_equal(list_visible_clip(&list), {0.0f, 0.0f, 30.0f, 20.0f}));
    draw_list_push_clip(&list, {5.0f, 5.0f, 10.0f, 10.0f});
    draw_list_pop_clip(&list);
    draw_list_pop_clip(&list);
    draw_list_push_clip(&list, {6.0f, 6.0f, 10.0f, 10.0f});
    CHECK(list.clip_depth == 1);
    CHECK(rectangles_are_equal(list_visible_clip(&list), {6.0f, 6.0f, 10.0f, 10.0f}));
    draw_list_destroy(&list);
}

static void test_batches() {
    DrawList list = {};
    draw_list_create(&list);
    draw_list_begin(&list, 100.0f, 100.0f);
    Color color = {9, 8, 7, 255};
    for (uint32_t index = 0; index < 5; index += 1) draw_list_add_rectangle(&list, {(float)index, 0.0f, 1.0f, 1.0f}, color);
    CHECK(list.batches.count == 1 && list.batches.items[0].first_instance == 0 && list.batches.items[0].instance_count == 5);

    // Clips that no instance is drawn in leave no batch.
    draw_list_push_clip(&list, {10.0f, 10.0f, 20.0f, 20.0f});
    draw_list_push_clip(&list, {12.0f, 12.0f, 5.0f, 5.0f});
    draw_list_pop_clip(&list);
    draw_list_add_rectangle(&list, {90.0f, 90.0f, 5.0f, 5.0f}, color);
    CHECK(list.batches.count == 1 && list.instances.count == 5);

    for (uint32_t index = 0; index < 3; index += 1) {
        draw_list_add_rectangle(&list, {10.0f + (float)index, 10.0f, 1.0f, 1.0f}, color);
    }
    CHECK(list.batches.count == 2 && list.batches.items[1].first_instance == 5 && list.batches.items[1].instance_count == 3);
    CHECK(rectangles_are_equal(list.batches.items[1].clip, {10.0f, 10.0f, 20.0f, 20.0f}));

    // A pushed clip that leaves the same pixels visible continues the batch.
    draw_list_push_clip(&list, {0.0f, 0.0f, 100.0f, 100.0f});
    draw_list_add_rectangle(&list, {15.0f, 15.0f, 1.0f, 1.0f}, color);
    draw_list_push_clip(&list, {9.75f, 9.75f, 20.5f, 20.5f});
    draw_list_add_rectangle(&list, {16.0f, 15.0f, 1.0f, 1.0f}, color);
    draw_list_pop_clip(&list);
    draw_list_pop_clip(&list);
    CHECK(list.batches.count == 2 && list.batches.items[1].instance_count == 5);

    draw_list_pop_clip(&list);
    draw_list_add_rectangle(&list, {50.0f, 50.0f, 1.0f, 1.0f}, color);
    CHECK(list.batches.count == 3 && list.batches.items[2].first_instance == 10 &&
          list.batches.items[2].instance_count == 1);
    CHECK(rectangles_are_equal(list.batches.items[2].clip, {0.0f, 0.0f, 100.0f, 100.0f}));

    // The order of the instances is the order of the calls.
    CHECK(list.instances.count == 11);
    CHECK(list.instances.items[4].x == 4.0f && list.instances.items[5].x == 10.0f && list.instances.items[8].x == 15.0f &&
          list.instances.items[9].x == 16.0f && list.instances.items[10].x == 50.0f);
    GlyphAtlas no_atlas = {};
    draw_list_check(&list, &no_atlas);
    CHECK(!list.is_truncated);
    draw_list_destroy(&list);
}

static void test_rectangles() {
    DrawList list = {};
    draw_list_create(&list);
    draw_list_begin(&list, 40.0f, 30.0f);

    // A pixel belongs to a rectangle when its center lies inside it.
    CHECK(rectangles_are_equal(list_added_rectangle(&list, {2.0f, 3.0f, 4.0f, 5.0f}), {2.0f, 3.0f, 4.0f, 5.0f}));
    CHECK(rectangles_are_equal(list_added_rectangle(&list, {2.5f, 3.5f, 4.0f, 5.0f}), {2.0f, 3.0f, 4.0f, 5.0f}));
    CHECK(rectangles_are_equal(list_added_rectangle(&list, {2.25f, 3.75f, 4.5f, 5.0f}), {2.0f, 4.0f, 5.0f, 5.0f}));
    CHECK(rectangles_are_equal(list_added_rectangle(&list, {2.25f, 3.25f, 0.5f, 0.5f}), {2.0f, 3.0f, 1.0f, 1.0f}));
    CHECK(rectangles_are_equal(list_added_rectangle(&list, {2.5f, 3.5f, 0.25f, 0.25f}), {2.0f, 3.0f, 1.0f, 1.0f}));
    CHECK(rectangles_are_equal(list_added_rectangle(&list, {-0.25f, -0.25f, 1.0f, 1.0f}), {0.0f, 0.0f, 1.0f, 1.0f}));
    CHECK(rectangles_are_equal(list_added_rectangle(&list, {39.5f, 29.5f, 1.0f, 1.0f}), {39.0f, 29.0f, 1.0f, 1.0f}));
    CHECK(list.instances.count == 7 && list.batches.count == 1);

    // Rectangles that hold no pixel center, or none inside the frame, are not added.
    CHECK(list_added_rectangle(&list, {2.75f, 3.25f, 0.5f, 0.5f}).width == 0.0f);
    CHECK(list_added_rectangle(&list, {-0.5f, -0.5f, 1.0f, 1.0f}).width == 0.0f);
    CHECK(list_added_rectangle(&list, {39.75f, 29.75f, 1.0f, 1.0f}).width == 0.0f);
    CHECK(list_added_rectangle(&list, {5.0f, 5.0f, 0.0f, 10.0f}).width == 0.0f);
    CHECK(list_added_rectangle(&list, {5.0f, 5.0f, 10.0f, 0.0f}).width == 0.0f);
    CHECK(list_added_rectangle(&list, {5.0f, 5.0f, -3.0f, 10.0f}).width == 0.0f);
    CHECK(list_added_rectangle(&list, {5.0f, 5.0f, 10.0f, -3.0f}).width == 0.0f);
    CHECK(list_added_rectangle(&list, {5.6f, 5.0f, 0.8f, 10.0f}).width == 0.0f);
    CHECK(list_added_rectangle(&list, {}).width == 0.0f);
    CHECK(list_added_rectangle(&list, {-0.5f, 4.0f, 0.75f, 1.0f}).width == 0.0f);
    CHECK(list.instances.count == 7);

    // An invisible color is still an instance: the list does not judge colors.
    draw_list_add_rectangle(&list, {5.0f, 5.0f, 1.0f, 1.0f}, {0, 0, 0, 0});
    CHECK(list.instances.count == 8);
    GlyphAtlas no_atlas = {};
    draw_list_check(&list, &no_atlas);
    draw_list_destroy(&list);
}

static void test_rectangle_culling() {
    DrawList list = {};
    draw_list_create(&list);
    draw_list_begin(&list, 100.0f, 100.0f);
    draw_list_push_clip(&list, {20.0f, 30.0f, 40.0f, 50.0f});
    Color color = {1, 2, 3, 255};

    // Entirely outside the clip on each side, touching it, and outside the frame.
    draw_list_add_rectangle(&list, {0.0f, 40.0f, 20.0f, 10.0f}, color);
    draw_list_add_rectangle(&list, {60.0f, 40.0f, 20.0f, 10.0f}, color);
    draw_list_add_rectangle(&list, {30.0f, 0.0f, 10.0f, 30.0f}, color);
    draw_list_add_rectangle(&list, {30.0f, 80.0f, 10.0f, 10.0f}, color);
    draw_list_add_rectangle(&list, {-50.0f, -50.0f, 20.0f, 20.0f}, color);
    draw_list_add_rectangle(&list, {150.0f, 150.0f, 20.0f, 20.0f}, color);
    draw_list_add_rectangle(&list, {19.5f, 40.0f, 0.5f, 10.0f}, color);
    draw_list_add_border(&list, {0.0f, 0.0f, 15.0f, 15.0f}, 2.0f, color);
    CHECK(list.instances.count == 0 && list.batches.count == 0);

    // Partly inside: added, cut to the clip.
    CHECK(rectangles_are_equal(list_added_rectangle(&list, {10.0f, 20.0f, 20.0f, 20.0f}), {20.0f, 30.0f, 10.0f, 10.0f}));
    CHECK(rectangles_are_equal(list_added_rectangle(&list, {59.0f, 79.0f, 20.0f, 20.0f}), {59.0f, 79.0f, 1.0f, 1.0f}));
    CHECK(list.instances.count == 2);

    // A border around the clip has its sides outside; one that crosses the clip leaves the parts inside.
    draw_list_add_border(&list, {18.0f, 28.0f, 44.0f, 54.0f}, 2.0f, color);
    CHECK(list.instances.count == 2);
    draw_list_add_border(&list, {19.0f, 29.0f, 42.0f, 52.0f}, 2.0f, color);
    CHECK(list.instances.count == 6);
    GlyphAtlas no_atlas = {};
    draw_list_check(&list, &no_atlas);
    CHECK(!list.is_truncated);
    draw_list_destroy(&list);
}

struct BorderCase {
    Rectangle rectangle;
    float thickness;
    uint32_t expected_pixel_count;
};

static void test_borders() {
    Arena arena = arena_create(16 << 20);
    DrawList list = {};
    draw_list_create(&list);
    GlyphAtlas no_atlas = {};
    Color translucent = {255, 255, 255, 128};
    const BorderCase CASES[] = {
        {{4.0f, 4.0f, 10.0f, 8.0f}, 1.0f, 32},     // the outline of 10 x 8
        {{4.0f, 4.0f, 10.0f, 8.0f}, 2.0f, 56},     // 80 - 6 * 4
        {{4.0f, 4.0f, 10.0f, 8.0f}, 3.0f, 72},     // 80 - 4 * 2
        {{4.0f, 4.0f, 10.0f, 8.0f}, 4.0f, 80},     // the sides meet: the whole rectangle
        {{4.0f, 4.0f, 10.0f, 8.0f}, 100.0f, 80},
        {{4.0f, 4.0f, 10.0f, 8.0f}, INFINITY, 80},
        {{4.0f, 4.0f, 10.0f, 8.0f}, 0.0f, 0},
        {{4.0f, 4.0f, 10.0f, 8.0f}, -1.0f, 0},
        {{4.0f, 4.0f, 10.0f, 8.0f}, NAN, 0},
        {{4.0f, 4.0f, 1.0f, 8.0f}, 1.0f, 8},
        {{4.0f, 4.0f, 2.0f, 2.0f}, 1.0f, 4},
        {{4.0f, 4.0f, 3.0f, 3.0f}, 1.0f, 8},
        {{4.0f, 4.0f, 0.0f, 8.0f}, 1.0f, 0},
        {{4.0f, 4.0f, -5.0f, 8.0f}, 1.0f, 0},
        {{-3.0f, -3.0f, 30.0f, 26.0f}, 3.0f, 0},   // the frame of 24 x 20 lies in the hole
        {{-1.0f, -1.0f, 26.0f, 22.0f}, 2.0f, 84},  // one pixel of each side is inside the frame
    };
    for (uint32_t index = 0; index < sizeof(CASES) / sizeof(CASES[0]); index += 1) {
        uint64_t arena_mark = arena.used_size;
        draw_list_begin(&list, 24.0f, 20.0f);
        draw_list_add_border(&list, CASES[index].rectangle, CASES[index].thickness, translucent);
        Model model = {};
        model.frame = frame_create(&arena, 24, 20, {0, 0, 0, 255});
        model_add_border(&model, CASES[index].rectangle, CASES[index].thickness, translucent);
        CHECK(model_matches_list(&model, &list, &no_atlas, {0, 0, 0, 255}, &arena));
        draw_list_check(&list, &no_atlas);
        CHECK(list.instances.count <= 4);

        // Every pixel of a border is blended exactly once, which a translucent color shows.
        Frame frame = frame_create(&arena, 24, 20, {0, 0, 0, 255});
        frame_render(&frame, &list, &no_atlas);
        uint32_t pixel_count = 0;
        bool is_blended_once = true;
        for (uint32_t pixel_index = 0; pixel_index < 24 * 20; pixel_index += 1) {
            uint8_t value = frame.pixels[pixel_index * 4];
            if (value != 0) pixel_count += 1;
            if (value != 0 && value != 128) is_blended_once = false;
        }
        CHECK(is_blended_once);
        CHECK(pixel_count == CASES[index].expected_pixel_count);
        if (pixel_count != CASES[index].expected_pixel_count) {
            printf("test_borders: case %u has %u pixels\n", index, pixel_count);
        }
        arena_rewind(&arena, arena_mark);
    }
    draw_list_destroy(&list);
    arena_destroy(&arena);
}

static float random_coordinate(uint64_t *state, uint32_t frame_size) {
    static const float SPECIAL_VALUES[] = {NAN, INFINITY, -INFINITY, 1.0e30f, -1.0e30f, 16777216.0f, -16777216.0f, 0.0f};
    uint32_t choice = random_below(state, 64);
    if (choice == 0) return SPECIAL_VALUES[random_below(state, 8)];
    if (choice < 16) return (float)((int32_t)random_below(state, frame_size + 12) - 6);
    return random_quarter(state, -6, (int32_t)frame_size + 6);
}

static float random_size(uint64_t *state, uint32_t frame_size) {
    static const float SPECIAL_VALUES[] = {NAN, INFINITY, -INFINITY, 1.0e30f, -1.0e30f, 33554432.0f, 0.0f, 0.5f};
    uint32_t choice = random_below(state, 64);
    if (choice == 0) return SPECIAL_VALUES[random_below(state, 8)];
    if (choice < 16) return (float)random_below(state, frame_size + 12);
    return random_quarter(state, -2, (int32_t)frame_size + 10);
}

static Rectangle random_rectangle(uint64_t *state, uint32_t frame_width, uint32_t frame_height) {
    return {random_coordinate(state, frame_width), random_coordinate(state, frame_height), random_size(state, frame_width),
            random_size(state, frame_height)};
}

// Mostly one that leaves something to see.
static Rectangle random_clip(uint64_t *state, uint32_t frame_width, uint32_t frame_height) {
    if (random_below(state, 4) == 0) return random_rectangle(state, frame_width, frame_height);
    return {random_quarter(state, -2, (int32_t)frame_width / 2), random_quarter(state, -2, (int32_t)frame_height / 2),
            random_quarter(state, (int32_t)frame_width / 2, (int32_t)frame_width + 4),
            random_quarter(state, (int32_t)frame_height / 2, (int32_t)frame_height + 4)};
}

static void test_random_rectangles_against_model() {
    static const float THICKNESSES[] = {1.0f, 1.0f, 2.0f, 3.0f, 0.5f, 1.5f, 0.25f, 0.0f, -1.0f, 7.75f, NAN, INFINITY};
    Arena arena = arena_create(64 << 20);
    DrawList list = {};
    draw_list_create(&list);
    GlyphAtlas no_atlas = {};
    uint32_t round_count = memory_is_guarded() ? 60 : 600;
    for (uint64_t seed = 1; seed <= 3; seed += 1) {
        uint64_t state = seed;
        for (uint32_t round = 0; round < round_count; round += 1) {
            uint64_t failure_count = test_failure_count;
            uint64_t arena_mark = arena.used_size;
            uint32_t frame_width = 1 + random_below(&state, 40);
            uint32_t frame_height = 1 + random_below(&state, 30);
            draw_list_begin(&list, (float)frame_width, (float)frame_height);
            Model model = {};
            model.frame = frame_create(&arena, frame_width, frame_height, TEST_BACKGROUND);
            uint32_t operation_count = random_below(&state, 60);
            for (uint32_t operation = 0; operation < operation_count; operation += 1) {
                uint32_t choice = random_below(&state, 100);
                if (choice < 50) {
                    Rectangle rectangle = random_rectangle(&state, frame_width, frame_height);
                    Color color = random_color(&state);
                    draw_list_add_rectangle(&list, rectangle, color);
                    model_add_rectangle(&model, rectangle, color);
                } else if (choice < 70) {
                    Rectangle rectangle = random_rectangle(&state, frame_width, frame_height);
                    float thickness = THICKNESSES[random_below(&state, 12)];
                    Color color = random_color(&state);
                    draw_list_add_border(&list, rectangle, thickness, color);
                    model_add_border(&model, rectangle, thickness, color);
                } else if (choice < 85) {
                    // Now and then far more clips than the stack holds.
                    uint32_t push_count = random_below(&state, 50) == 0 ? DRAW_CLIP_DEPTH_LIMIT + 5 : 1;
                    for (uint32_t push = 0; push < push_count; push += 1) {
                        Rectangle clip = random_clip(&state, frame_width, frame_height);
                        draw_list_push_clip(&list, clip);
                        model_push_clip(&model, clip);
                    }
                } else {
                    draw_list_pop_clip(&list);
                    model_pop_clip(&model);
                }
            }
            CHECK(list.clip_depth == model.clip_count && list.ignored_clip_push_count == model.ignored_push_count);
            CHECK(list.is_truncated == model.has_ignored_push);
            CHECK(model_matches_list(&model, &list, &no_atlas, TEST_BACKGROUND, &arena));
            draw_list_check(&list, &no_atlas);
            arena_rewind(&arena, arena_mark);
            if (test_failure_count != failure_count) {
                printf("test_random_rectangles_against_model: seed %llu round %u\n", (unsigned long long)seed, round);
            }
        }
    }
    draw_list_destroy(&list);
    arena_destroy(&arena);
}

struct TestCluster {
    const char *text;
    uint32_t cell_count;
};

static const TestCluster TEST_CLUSTERS[] = {
    {"A", 1},
    {"g", 1},
    {"j", 1},
    {"M", 1},
    {"_", 1},
    {"|", 1},
    {"@", 1},
    {" ", 1},
    {"f", 1},
    {"W", 2},
    {"\xC3\xA9", 1},                           // e with acute
    {"e\xCC\x81", 1},                          // e, combining acute
    {"a\xCC\xA3\xCC\x8A", 1},                  // a, dot below, ring above
    {"\xE2\x82\xAC", 1},                       // euro sign
    {"\xE2\x94\xBC", 1},                       // box drawing cross
    {"\xE2\x96\x88", 1},                       // full block
    {"\xE4\xB8\xAD", 2},                       // CJK ideograph
    {"\xE8\xAA\x9E", 2},                       // CJK ideograph
    {"\xED\x95\x9C", 2},                       // Hangul syllable
    {"\xEF\xBC\xA1", 2},                       // fullwidth A
    {"\xF0\x9F\x98\x80", 2},                   // grinning face
    {"\xF0\x9F\x87\xA9\xF0\x9F\x87\xAA", 2},   // flag
    {"\xF0\x9F\x91\x8D\xF0\x9F\x8F\xBD", 2},   // thumbs up with a skin tone
    {"\xE2\x9D\xA4\xEF\xB8\x8F", 2},           // heart with emoji presentation
    {"\xEF\xB7\xBD", 1},                       // a ligature far wider than a cell
    {"\xF0\x9F\x98\x80", 1},                   // an emoji squeezed into one cell
    {"\xE3\x80\x80", 2},                       // ideographic space
    {"\xFF", 1},                               // not UTF-8
};
constexpr uint32_t TEST_CLUSTER_COUNT = sizeof(TEST_CLUSTERS) / sizeof(TEST_CLUSTERS[0]);

static void test_cluster_instances() {
    GlyphAtlas atlas = {};
    glyph_atlas_create(&atlas, {}, 13.0f, 2.0f, 1.0f);
    DrawList list = {};
    draw_list_create(&list);
    draw_list_begin(&list, 400.0f, 300.0f);
    Color color = {10, 20, 30, 40};

    for (uint32_t index = 0; index < TEST_CLUSTER_COUNT; index += 1) {
        String text = string_from_c_string(TEST_CLUSTERS[index].text);
        uint64_t count_before = list.instances.count;
        draw_list_add_cluster(&list, &atlas, 100.0f, 120.0f, text, TEST_CLUSTERS[index].cell_count, FontStyle::Regular,
                              color);
        AtlasGlyph glyph = glyph_atlas_get(&atlas, text, TEST_CLUSTERS[index].cell_count, FontStyle::Regular);
        CHECK(!glyph.is_left_out);
        if (glyph.width == 0) {
            CHECK(list.instances.count == count_before);
            continue;
        }
        CHECK(list.instances.count == count_before + 1);
        if (list.instances.count != count_before + 1) continue;
        DrawInstance instance = list.instances.items[count_before];
        CHECK(instance.x == 100.0f + (float)glyph.offset_x && instance.y == 120.0f + (float)glyph.offset_y);
        CHECK(instance.width == (float)glyph.width && instance.height == (float)glyph.height);
        CHECK(instance.atlas_x == (float)glyph.atlas_x && instance.atlas_y == (float)glyph.atlas_y);
        CHECK(instance.kind == (glyph.is_color ? DrawKind::ColorGlyph : DrawKind::Glyph));
        CHECK(instance.color.red == 10 && instance.color.green == 20 && instance.color.blue == 30 &&
              instance.color.alpha == 40);
    }
    CHECK(list.batches.count == 1);
    CHECK(glyph_atlas_get(&atlas, string_literal(" "), 1, FontStyle::Regular).width == 0);
    CHECK(glyph_atlas_get(&atlas, string_literal("\xF0\x9F\x98\x80"), 2, FontStyle::Regular).is_color);
    CHECK(!glyph_atlas_get(&atlas, string_literal("M"), 1, FontStyle::Regular).is_color);

    // The style and the cell count reach the atlas, which bounds the cell count.
    uint64_t instance_count = list.instances.count;
    draw_list_add_cluster(&list, &atlas, 10.0f, 10.0f, string_literal("M"), 1, FontStyle::Regular, color);
    draw_list_add_cluster(&list, &atlas, 10.0f, 10.0f, string_literal("M"), 1, FontStyle::Bold, color);
    draw_list_add_cluster(&list, &atlas, 10.0f, 10.0f, string_literal("M"), 2, FontStyle::Regular, color);
    draw_list_add_cluster(&list, &atlas, 10.0f, 10.0f, string_literal("M"), 0, FontStyle::Regular, color);
    draw_list_add_cluster(&list, &atlas, 10.0f, 10.0f, string_literal("M"), UINT32_MAX, FontStyle::Regular, color);
    CHECK(list.instances.count == instance_count + 5);
    AtlasGlyph regular = glyph_atlas_get(&atlas, string_literal("M"), 1, FontStyle::Regular);
    AtlasGlyph bold = glyph_atlas_get(&atlas, string_literal("M"), 1, FontStyle::Bold);
    AtlasGlyph wide = glyph_atlas_get(&atlas, string_literal("M"), 2, FontStyle::Regular);
    const DrawInstance *added = list.instances.items + instance_count;
    CHECK(added[0].atlas_x == (float)regular.atlas_x && added[0].atlas_y == (float)regular.atlas_y);
    CHECK(added[1].atlas_x == (float)bold.atlas_x && added[1].atlas_y == (float)bold.atlas_y);
    CHECK(added[2].atlas_x == (float)wide.atlas_x && added[2].atlas_y == (float)wide.atlas_y);
    CHECK(added[3].atlas_x == added[0].atlas_x && added[3].atlas_y == added[0].atlas_y && added[3].x == added[0].x);
    CHECK(added[4].atlas_x == added[2].atlas_x && added[4].atlas_y == added[2].atlas_y && added[4].x == added[2].x);
    CHECK(added[0].atlas_x != added[1].atlas_x || added[0].atlas_y != added[1].atlas_y);
    CHECK(added[0].atlas_x != added[2].atlas_x || added[0].atlas_y != added[2].atlas_y);
    // Centered in two cells instead of one.
    CHECK(added[2].x > added[0].x);

    // Text that is no cluster: nothing, or the one glyph the atlas makes of it.
    instance_count = list.instances.count;
    draw_list_add_cluster(&list, &atlas, 10.0f, 10.0f, {}, 1, FontStyle::Regular, color);
    draw_list_add_cluster(&list, &atlas, 10.0f, 10.0f, {nullptr, 0}, 2, FontStyle::Bold, color);
    CHECK(list.instances.count == instance_count);
    uint8_t long_text[300];
    memset(long_text, 'x', sizeof(long_text));
    draw_list_add_cluster(&list, &atlas, 10.0f, 10.0f, {long_text, sizeof(long_text)}, 1, FontStyle::Regular, color);
    CHECK(list.instances.count == instance_count + 1);
    draw_list_add_cluster(&list, &atlas, 10.0f, 10.0f, string_literal("M"), 1, (FontStyle)200, color);
    CHECK(list.instances.count == instance_count + 2);
    CHECK(list.instances.items[instance_count + 1].atlas_x == (float)regular.atlas_x);

    // A corner that is not on a whole pixel goes to the pixel a rectangle with that corner starts at.
    const float OFFSETS[] = {0.0f, 0.25f, 0.5f, 0.75f, 1.0f};
    const float EXPECTED[] = {50.0f, 50.0f, 50.0f, 51.0f, 51.0f};
    for (uint32_t index = 0; index < 5; index += 1) {
        instance_count = list.instances.count;
        draw_list_add_cluster(&list, &atlas, 50.0f + OFFSETS[index], 60.0f + OFFSETS[index], string_literal("M"), 1,
                              FontStyle::Regular, color);
        draw_list_add_rectangle(&list, {50.0f + OFFSETS[index], 60.0f + OFFSETS[index], 10.0f, 10.0f}, color);
        CHECK(list.instances.count == instance_count + 2);
        CHECK(list.instances.items[instance_count].x == EXPECTED[index] + (float)regular.offset_x);
        CHECK(list.instances.items[instance_count].y == EXPECTED[index] + 10.0f + (float)regular.offset_y);
        CHECK(list.instances.items[instance_count + 1].x == EXPECTED[index]);
        CHECK(list.instances.items[instance_count + 1].y == EXPECTED[index] + 10.0f);
    }
    CHECK(!list.is_truncated);
    draw_list_check(&list, &atlas);
    draw_list_destroy(&list);
    glyph_atlas_destroy(&atlas);
}

static void test_cluster_culling() {
    static const TestCluster CULLED_CLUSTERS[] = {
        {"Q", 1}, {"j", 1}, {"_", 1}, {"'", 1}, {"\xE4\xB8\xAD", 2}, {"\xF0\x9F\x98\x80", 2},
    };
    GlyphAtlas atlas = {};
    glyph_atlas_create(&atlas, {}, 13.0f, 1.0f, 1.0f);
    DrawList list = {};
    draw_list_create(&list);
    Color color = {1, 2, 3, 255};
    Rectangle clip = {60.0f, 40.0f, 50.0f, 40.0f};
    float cell_width = atlas.cell_width;
    float cell_height = atlas.cell_height;

    // A cluster that cannot reach the clip is not even asked of the atlas.
    glyph_atlas_begin_frame(&atlas, UINT64_MAX);
    draw_list_begin(&list, 200.0f, 120.0f);
    draw_list_push_clip(&list, clip);
    draw_list_add_cluster(&list, &atlas, clip.x - 2.0f * cell_width, 50.0f, string_literal("Q"), 1, FontStyle::Regular,
                          color);
    draw_list_add_cluster(&list, &atlas, clip.x + clip.width + cell_width, 50.0f, string_literal("Q"), 1, FontStyle::Regular,
                          color);
    draw_list_add_cluster(&list, &atlas, 70.0f, clip.y - cell_height, string_literal("Q"), 1, FontStyle::Regular, color);
    draw_list_add_cluster(&list, &atlas, 70.0f, clip.y + clip.height, string_literal("Q"), 1, FontStyle::Regular, color);
    draw_list_add_cluster(&list, &atlas, clip.x - 4.0f * cell_width, 50.0f, string_literal("\xE4\xB8\xAD"), 2,
                          FontStyle::Regular, color);
    draw_list_add_cluster(&list, &atlas, -1.0e9f, 50.0f, string_literal("Q"), 1, FontStyle::Regular, color);
    draw_list_add_cluster(&list, &atlas, 70.0f, 1.0e9f, string_literal("Q"), 1, FontStyle::Regular, color);
    CHECK(list.instances.count == 0 && atlas.glyph_count == 0 && atlas.used_glyph_count == 0);
    draw_list_add_cluster(&list, &atlas, 70.0f, 50.0f, string_literal("Q"), 1, FontStyle::Regular, color);
    CHECK(list.instances.count == 1 && atlas.glyph_count == 1 && atlas.used_glyph_count == 1);

    // Around all four edges: an instance exactly when the glyph has a pixel inside the clip.
    for (uint32_t cluster_index = 0; cluster_index < 6; cluster_index += 1) {
        String text = string_from_c_string(CULLED_CLUSTERS[cluster_index].text);
        uint32_t cell_count = CULLED_CLUSTERS[cluster_index].cell_count;
        FontStyle style = cluster_index % 2 == 0 ? FontStyle::Regular : FontStyle::Italic;
        AtlasGlyph glyph = glyph_atlas_get(&atlas, text, cell_count, style);
        CHECK(glyph.width > 0);
        bool is_exact = true;
        for (int32_t y = (int32_t)(clip.y - cell_height) - 2; y <= (int32_t)(clip.y + clip.height) + 2; y += 1) {
            for (int32_t x = (int32_t)(clip.x - 3.0f * cell_width) - 2; x <= (int32_t)(clip.x + clip.width + cell_width) + 2;
                 x += 1) {
                uint64_t count_before = list.instances.count;
                draw_list_add_cluster(&list, &atlas, (float)x, (float)y, text, cell_count, style, color);
                float glyph_x = (float)(x + glyph.offset_x);
                float glyph_y = (float)(y + glyph.offset_y);
                bool is_visible = glyph_x < clip.x + clip.width && glyph_x + (float)glyph.width > clip.x &&
                                  glyph_y < clip.y + clip.height && glyph_y + (float)glyph.height > clip.y;
                if (list.instances.count != count_before + (is_visible ? 1 : 0)) is_exact = false;
            }
        }
        CHECK(is_exact);
    }
    CHECK(list.batches.count == 1 && !list.is_truncated);
    draw_list_check(&list, &atlas);

    // A glyph that the atlas leaves out is no instance, and no truncation of the list.
    glyph_atlas_begin_frame(&atlas, 0);
    draw_list_begin(&list, 200.0f, 120.0f);
    draw_list_add_cluster(&list, &atlas, 10.0f, 10.0f, string_literal("\xC3\x86"), 1, FontStyle::Regular, color);
    draw_list_add_cluster(&list, &atlas, 30.0f, 10.0f, string_literal("\xC3\x98"), 1, FontStyle::Regular, color);
    CHECK(list.instances.count == 1 && atlas.is_frame_incomplete && !list.is_truncated);
    draw_list_destroy(&list);
    glyph_atlas_destroy(&atlas);
}

static void test_random_clusters_against_model() {
    Arena arena = arena_create(64 << 20);
    DrawList list = {};
    draw_list_create(&list);
    uint32_t round_count = memory_is_guarded() ? 20 : 200;
    for (uint64_t seed = 1; seed <= 3; seed += 1) {
        uint64_t state = seed;
        GlyphAtlas atlas = {};
        glyph_atlas_create(&atlas, {}, seed == 3 ? 6.0f : 9.0f, seed == 2 ? 2.0f : 1.0f, seed == 1 ? 1.0f : 1.3f);
        int32_t cell_width = (int32_t)atlas.cell_width;
        int32_t cell_height = (int32_t)atlas.cell_height;
        for (uint32_t round = 0; round < round_count; round += 1) {
            uint64_t failure_count = test_failure_count;
            uint64_t arena_mark = arena.used_size;
            uint32_t frame_width = 1 + random_below(&state, (uint32_t)cell_width * 12);
            uint32_t frame_height = 1 + random_below(&state, (uint32_t)cell_height * 5);
            glyph_atlas_begin_frame(&atlas, UINT64_MAX);
            draw_list_begin(&list, (float)frame_width, (float)frame_height);
            Model model = {};
            model.frame = frame_create(&arena, frame_width, frame_height, TEST_BACKGROUND);
            uint32_t operation_count = random_below(&state, 80);
            for (uint32_t operation = 0; operation < operation_count; operation += 1) {
                uint32_t choice = random_below(&state, 100);
                if (choice < 70) {
                    const TestCluster *cluster = &TEST_CLUSTERS[random_below(&state, TEST_CLUSTER_COUNT)];
                    // The bytes in a block of their own, so that reading past them is caught.
                    String text = string_from_c_string(cluster->text);
                    uint8_t *bytes = arena_allocate(&arena, text.size, 1);
                    memcpy(bytes, text.data, text.size);
                    text.data = bytes;
                    float x =
                        (float)((int32_t)random_below(&state, frame_width + (uint32_t)cell_width * 6) - cell_width * 3);
                    float y =
                        (float)((int32_t)random_below(&state, frame_height + (uint32_t)cell_height * 3) - cell_height * 2);
                    if (random_below(&state, 8) == 0) {
                        x += (float)random_below(&state, 4) / 4.0f;
                        y += (float)random_below(&state, 4) / 4.0f;
                    }
                    FontStyle style = (FontStyle)random_below(&state, (uint32_t)FontStyle::Count);
                    Color color = random_color(&state);
                    draw_list_add_cluster(&list, &atlas, x, y, text, cluster->cell_count, style, color);
                    model_add_cluster(&model, &atlas, x, y, text, cluster->cell_count, style, color);
                } else if (choice < 80) {
                    Rectangle rectangle = random_rectangle(&state, frame_width, frame_height);
                    Color color = random_color(&state);
                    draw_list_add_rectangle(&list, rectangle, color);
                    model_add_rectangle(&model, rectangle, color);
                } else if (choice < 90) {
                    Rectangle clip = random_clip(&state, frame_width, frame_height);
                    draw_list_push_clip(&list, clip);
                    model_push_clip(&model, clip);
                } else {
                    draw_list_pop_clip(&list);
                    model_pop_clip(&model);
                }
            }
            CHECK(!glyph_atlas_needs_another_frame(&atlas) && !atlas.is_full);
            CHECK(list.is_truncated == model.has_ignored_push);
            CHECK(model_matches_list(&model, &list, &atlas, TEST_BACKGROUND, &arena));
            draw_list_check(&list, &atlas);
            arena_rewind(&arena, arena_mark);
            if (test_failure_count != failure_count) {
                printf("test_random_clusters_against_model: seed %llu round %u\n", (unsigned long long)seed, round);
            }
        }
        glyph_atlas_destroy(&atlas);
    }
    draw_list_destroy(&list);
    arena_destroy(&arena);
}

static void test_instance_limit() {
    GlyphAtlas atlas = {};
    glyph_atlas_create(&atlas, {}, 13.0f, 1.0f, 1.0f);
    DrawList list = {};
    draw_list_create(&list);
    draw_list_begin(&list, 64.0f, 64.0f);
    Color color = {1, 2, 3, 255};
    for (uint32_t index = 0; index < DRAW_INSTANCE_LIMIT; index += 1) {
        draw_list_add_rectangle(&list, {(float)(index % 64), (float)(index / 64 % 64), 1.0f, 1.0f}, color);
    }
    CHECK(list.instances.count == DRAW_INSTANCE_LIMIT && !list.is_truncated);
    CHECK(list.batches.count == 1 && list.batches.items[0].instance_count == DRAW_INSTANCE_LIMIT);
    CHECK(list.instances.items[DRAW_INSTANCE_LIMIT - 1].x == 63.0f &&
          list.instances.items[DRAW_INSTANCE_LIMIT - 1].y == 63.0f);
    draw_list_add_rectangle(&list, {5.0f, 5.0f, 1.0f, 1.0f}, color);
    CHECK(list.instances.count == DRAW_INSTANCE_LIMIT && list.is_truncated);

    // What is culled, or has no ink, is not left out.
    draw_list_begin(&list, 64.0f, 64.0f);
    for (uint32_t index = 0; index < DRAW_INSTANCE_LIMIT; index += 1) {
        draw_list_add_rectangle(&list, {1.0f, 1.0f, 1.0f, 1.0f}, color);
    }
    draw_list_add_rectangle(&list, {500.0f, 5.0f, 1.0f, 1.0f}, color);
    draw_list_add_cluster(&list, &atlas, 500.0f, 5.0f, string_literal("M"), 1, FontStyle::Regular, color);
    draw_list_add_cluster(&list, &atlas, 5.0f, 5.0f, string_literal(" "), 1, FontStyle::Regular, color);
    CHECK(list.instances.count == DRAW_INSTANCE_LIMIT && !list.is_truncated);

    draw_list_add_border(&list, {5.0f, 5.0f, 10.0f, 10.0f}, 1.0f, color);
    CHECK(list.instances.count == DRAW_INSTANCE_LIMIT && list.is_truncated);
    list.is_truncated = false;
    draw_list_add_cluster(&list, &atlas, 5.0f, 5.0f, string_literal("M"), 1, FontStyle::Regular, color);
    CHECK(list.instances.count == DRAW_INSTANCE_LIMIT && list.is_truncated);
    // A full list opens no batch for what it cannot hold.
    draw_list_push_clip(&list, {0.0f, 0.0f, 10.0f, 10.0f});
    draw_list_add_rectangle(&list, {5.0f, 5.0f, 1.0f, 1.0f}, color);
    CHECK(list.batches.count == 1 && list.batches.items[0].instance_count == DRAW_INSTANCE_LIMIT);
    draw_list_check(&list, &atlas);

    draw_list_begin(&list, 64.0f, 64.0f);
    CHECK(list.instances.count == 0 && list.batches.count == 0 && !list.is_truncated);
    draw_list_add_rectangle(&list, {5.0f, 5.0f, 1.0f, 1.0f}, color);
    CHECK(list.instances.count == 1 && !list.is_truncated);
    draw_list_destroy(&list);
    glyph_atlas_destroy(&atlas);
}

static void test_batch_limit() {
    DrawList list = {};
    draw_list_create(&list);
    draw_list_begin(&list, 10.0f, 10.0f);
    Color color = {1, 2, 3, 255};
    for (uint32_t index = 0; index < DRAW_BATCH_LIMIT; index += 1) {
        draw_list_push_clip(&list, index % 2 == 0 ? Rectangle{0.0f, 0.0f, 5.0f, 5.0f} : Rectangle{5.0f, 5.0f, 5.0f, 5.0f});
        draw_list_add_rectangle(&list, {0.0f, 0.0f, 10.0f, 10.0f}, color);
        draw_list_pop_clip(&list);
    }
    CHECK(list.batches.count == DRAW_BATCH_LIMIT && list.instances.count == DRAW_BATCH_LIMIT && !list.is_truncated);

    // An instance that needs one more batch is left out; one that fits the last batch is not.
    draw_list_add_rectangle(&list, {0.0f, 0.0f, 10.0f, 10.0f}, color);
    CHECK(list.batches.count == DRAW_BATCH_LIMIT && list.instances.count == DRAW_BATCH_LIMIT && list.is_truncated);
    draw_list_push_clip(&list, {5.0f, 5.0f, 5.0f, 5.0f});
    draw_list_add_rectangle(&list, {0.0f, 0.0f, 10.0f, 10.0f}, color);
    draw_list_add_rectangle(&list, {6.0f, 6.0f, 1.0f, 1.0f}, color);
    draw_list_pop_clip(&list);
    CHECK(list.batches.count == DRAW_BATCH_LIMIT && list.instances.count == DRAW_BATCH_LIMIT + 2);
    CHECK(list.batches.items[DRAW_BATCH_LIMIT - 1].instance_count == 3);
    GlyphAtlas no_atlas = {};
    draw_list_check(&list, &no_atlas);
    draw_list_destroy(&list);
}

static void test_non_finite_input() {
    static const float VALUES[] = {NAN, -NAN, INFINITY, -INFINITY, 3.0e38f, -3.0e38f, 1.0e-40f, -0.0f};
    constexpr uint32_t PLACELESS_VALUE_COUNT = 6;
    Arena arena = arena_create(16 << 20);
    GlyphAtlas atlas = {};
    glyph_atlas_create(&atlas, {}, 9.0f, 1.0f, 1.0f);
    DrawList list = {};
    draw_list_create(&list);
    Color color = {250, 128, 20, 200};
    Rectangle plain = {4.0f, 3.0f, 12.0f, 9.0f};
    for (uint32_t value_index = 0; value_index < 8; value_index += 1) {
        for (uint32_t member = 0; member < 4; member += 1) {
            uint64_t arena_mark = arena.used_size;
            float members[4] = {plain.x, plain.y, plain.width, plain.height};
            members[member] = VALUES[value_index];
            Rectangle rectangle = {members[0], members[1], members[2], members[3]};
            draw_list_begin(&list, 24.0f, 16.0f);
            Model model = {};
            model.frame = frame_create(&arena, 24, 16, TEST_BACKGROUND);

            draw_list_add_rectangle(&list, rectangle, color);
            model_add_rectangle(&model, rectangle, color);
            draw_list_add_border(&list, rectangle, 2.0f, color);
            model_add_border(&model, rectangle, 2.0f, color);
            draw_list_add_border(&list, plain, VALUES[value_index], color);
            model_add_border(&model, plain, VALUES[value_index], color);
            draw_list_push_clip(&list, rectangle);
            model_push_clip(&model, rectangle);
            draw_list_add_rectangle(&list, {0.0f, 0.0f, 24.0f, 16.0f}, color);
            model_add_rectangle(&model, {0.0f, 0.0f, 24.0f, 16.0f}, color);
            draw_list_add_cluster(&list, &atlas, 6.0f, 4.0f, string_literal("M"), 1, FontStyle::Regular, color);
            model_add_cluster(&model, &atlas, 6.0f, 4.0f, string_literal("M"), 1, FontStyle::Regular, color);
            draw_list_pop_clip(&list);
            model_pop_clip(&model);

            // A cluster at a corner that is no place is not drawn.
            uint64_t instance_count = list.instances.count;
            float corner[2] = {6.0f, 4.0f};
            corner[member % 2] = VALUES[value_index];
            draw_list_add_cluster(&list, &atlas, corner[0], corner[1], string_literal("M"), 1, FontStyle::Regular, color);
            if (value_index < PLACELESS_VALUE_COUNT) {
                CHECK(list.instances.count == instance_count);
            } else {
                model_add_cluster(&model, &atlas, corner[0], corner[1], string_literal("M"), 1, FontStyle::Regular, color);
            }
            CHECK(model_matches_list(&model, &list, &atlas, TEST_BACKGROUND, &arena));
            draw_list_check(&list, &atlas);
            CHECK(!list.is_truncated);
            arena_rewind(&arena, arena_mark);
        }
    }
    draw_list_destroy(&list);
    glyph_atlas_destroy(&atlas);
    arena_destroy(&arena);
}

static void test_largest_frame() {
    GlyphAtlas atlas = {};
    glyph_atlas_create(&atlas, {}, 13.0f, 1.0f, 1.0f);
    DrawList list = {};
    draw_list_create(&list);
    Color color = {1, 2, 3, 255};
    float limit = DRAW_FRAME_SIZE_LIMIT;
    draw_list_begin(&list, limit, limit);

    // Every pixel of the largest frame is a float, so nothing is off by one at its far corner.
    CHECK(rectangles_are_equal(list_added_rectangle(&list, {limit - 2.0f, limit - 3.0f, 2.0f, 3.0f}),
                               {limit - 2.0f, limit - 3.0f, 2.0f, 3.0f}));
    CHECK(rectangles_are_equal(list_added_rectangle(&list, {limit - 1.0f, limit - 1.0f, 50.0f, 50.0f}),
                               {limit - 1.0f, limit - 1.0f, 1.0f, 1.0f}));
    CHECK(rectangles_are_equal(list_added_rectangle(&list, {8388609.0f, 8388611.0f, 3.0f, 1.0f}),
                               {8388609.0f, 8388611.0f, 3.0f, 1.0f}));
    CHECK(rectangles_are_equal(list_added_rectangle(&list, {8388608.5f, 8388610.5f, 1.0f, 1.0f}),
                               {8388608.0f, 8388610.0f, 1.0f, 1.0f}));
    CHECK(list_added_rectangle(&list, {limit, 0.0f, 50.0f, 50.0f}).width == 0.0f);
    CHECK(rectangles_are_equal(list_added_rectangle(&list, {-5.0f, -5.0f, 3.0e7f, 3.0e7f}), {0.0f, 0.0f, limit, limit}));

    draw_list_push_clip(&list, {8388609.0f, 8388611.0f, 101.0f, 103.0f});
    CHECK(rectangles_are_equal(list_added_rectangle(&list, {-5.0f, -5.0f, 3.0e7f, 3.0e7f}),
                               {8388609.0f, 8388611.0f, 101.0f, 103.0f}));
    AtlasGlyph glyph = glyph_atlas_get(&atlas, string_literal("M"), 1, FontStyle::Regular);
    uint64_t instance_count = list.instances.count;
    draw_list_add_cluster(&list, &atlas, 8388621.0f, 8388631.0f, string_literal("M"), 1, FontStyle::Regular, color);
    CHECK(list.instances.count == instance_count + 1);
    DrawInstance instance = list.instances.items[instance_count];
    CHECK(instance.x == 8388621.0f + (float)glyph.offset_x && instance.y == 8388631.0f + (float)glyph.offset_y);
    draw_list_pop_clip(&list);

    // The last pixel of the frame still shows the corner of a glyph; one pixel further it does not.
    instance_count = list.instances.count;
    draw_list_add_cluster(&list, &atlas, limit - 1.0f - (float)glyph.offset_x, limit - 1.0f - (float)glyph.offset_y,
                          string_literal("M"), 1, FontStyle::Regular, color);
    CHECK(list.instances.count == instance_count + 1);
    draw_list_add_cluster(&list, &atlas, limit - (float)glyph.offset_x, limit - 20.0f, string_literal("M"), 1,
                          FontStyle::Regular, color);
    draw_list_add_cluster(&list, &atlas, limit - 20.0f, limit - (float)glyph.offset_y, string_literal("M"), 1,
                          FontStyle::Regular, color);
    CHECK(list.instances.count == instance_count + 1);
    draw_list_check(&list, &atlas);
    draw_list_destroy(&list);
    glyph_atlas_destroy(&atlas);
}

// A stand-in for cluster_next, which is not in this module's tree: enough of UAX #29 and of the
// cell rules to cut the sample texts of this file into clusters.
struct SampleCluster {
    uint32_t size;
    uint32_t cell_count;
};

static bool code_point_extends_cluster(uint32_t code_point) {
    return (code_point >= 0x0300 && code_point <= 0x036F) || (code_point >= 0x20D0 && code_point <= 0x20FF) ||
           (code_point >= 0xFE00 && code_point <= 0xFE0F) || (code_point >= 0x1F3FB && code_point <= 0x1F3FF) ||
           (code_point >= 0xE0020 && code_point <= 0xE007F);
}

static bool code_point_is_regional_indicator(uint32_t code_point) {
    return code_point >= 0x1F1E6 && code_point <= 0x1F1FF;
}

static bool code_point_is_wide(uint32_t code_point) {
    return (code_point >= 0x1100 && code_point <= 0x115F) || (code_point >= 0x2E80 && code_point <= 0xA4CF) ||
           (code_point >= 0xAC00 && code_point <= 0xD7A3) || (code_point >= 0xF900 && code_point <= 0xFAFF) ||
           (code_point >= 0xFF00 && code_point <= 0xFF60) || (code_point >= 0x1F300 && code_point <= 0x1FAFF) ||
           (code_point >= 0x20000 && code_point <= 0x3FFFD);
}

static SampleCluster sample_cluster_next(String text, uint64_t offset) {
    DecodedCodePoint first = utf8_decode(text.data + offset, text.size - offset);
    SampleCluster cluster = {first.size, code_point_is_wide(first.code_point) ? 2u : 1u};
    bool is_flag_open = code_point_is_regional_indicator(first.code_point);
    if (is_flag_open) cluster.cell_count = 2;
    while (offset + cluster.size < text.size) {
        uint64_t next_offset = offset + cluster.size;
        DecodedCodePoint next = utf8_decode(text.data + next_offset, text.size - next_offset);
        if (next.code_point == 0x200D && next_offset + next.size < text.size) {
            DecodedCodePoint joined = utf8_decode(text.data + next_offset + next.size, text.size - next_offset - next.size);
            cluster.size += next.size + joined.size;
            cluster.cell_count = 2;
        } else if (is_flag_open && code_point_is_regional_indicator(next.code_point)) {
            cluster.size += next.size;
            is_flag_open = false;
        } else if (code_point_extends_cluster(next.code_point)) {
            cluster.size += next.size;
            if (next.code_point == 0xFE0F) cluster.cell_count = 2;
        } else {
            break;
        }
    }
    return cluster;
}

// Draws `text` as cells from (x, y) on and returns the cells used.
static uint32_t sample_text_draw(DrawList *list, GlyphAtlas *atlas, float x, float y, String text, FontStyle style,
                                 Color color) {
    uint32_t cell = 0;
    for (uint64_t offset = 0; offset < text.size;) {
        SampleCluster cluster = sample_cluster_next(text, offset);
        draw_list_add_cluster(list, atlas, x + (float)cell * atlas->cell_width, y, {text.data + offset, cluster.size},
                              cluster.cell_count, style, color);
        cell += cluster.cell_count;
        offset += cluster.size;
    }
    return cell;
}

static Color color_from_rgb(uint32_t rgb, uint8_t alpha) {
    return {(uint8_t)(rgb >> 16), (uint8_t)(rgb >> 8), (uint8_t)rgb, alpha};
}

enum struct SampleToken : uint8_t {
    Text,
    Comment,
    Keyword,
    Type,
    String,
    Number,
    Function,
    Preprocessor,
    Count,
};

struct SampleTheme {
    Color background;
    Color panel_background;
    Color border;
    Color line_number;
    Color caret;
    Color selection_background;
    Color current_line_background;
    Color search_match_background;
    Color error_text;
    Color ghost_row_tint;
    Color shadow;
    Color token_colors[(uint32_t)SampleToken::Count];
};

// The colors of the built-in themes of src/app/theme.cpp.
static SampleTheme sample_theme(bool is_dark) {
    SampleTheme theme = {};
    theme.background = color_from_rgb(is_dark ? 0x1E1F22 : 0xFFFFFF, 255);
    theme.panel_background = color_from_rgb(is_dark ? 0x2B2D30 : 0xF2F3F5, 255);
    theme.border = color_from_rgb(is_dark ? 0x4E5157 : 0xB9BDC6, 255);
    theme.line_number = color_from_rgb(is_dark ? 0x6F737A : 0x9AA0AB, 255);
    theme.caret = color_from_rgb(is_dark ? 0xF0F0F0 : 0x000000, 255);
    theme.selection_background = color_from_rgb(is_dark ? 0x214283 : 0xB5D0FB, 255);
    theme.current_line_background = color_from_rgb(is_dark ? 0x26282E : 0xF5F7FA, 255);
    theme.search_match_background = color_from_rgb(is_dark ? 0x5A4A1E : 0xFFE9A6, 255);
    theme.error_text = color_from_rgb(is_dark ? 0xF26D6D : 0xC62828, 255);
    theme.ghost_row_tint = color_from_rgb(is_dark ? 0xF26D6D : 0xC62828, 40);
    theme.shadow = color_from_rgb(0x000000, is_dark ? 110 : 50);
    theme.token_colors[(uint32_t)SampleToken::Text] = color_from_rgb(is_dark ? 0xDFE1E5 : 0x1F2328, 255);
    theme.token_colors[(uint32_t)SampleToken::Comment] = color_from_rgb(is_dark ? 0x7A7E85 : 0x7A808A, 255);
    theme.token_colors[(uint32_t)SampleToken::Keyword] = color_from_rgb(is_dark ? 0xCF8E6D : 0x0033B3, 255);
    theme.token_colors[(uint32_t)SampleToken::Type] = color_from_rgb(is_dark ? 0xB189F5 : 0x7A3E9D, 255);
    theme.token_colors[(uint32_t)SampleToken::String] = color_from_rgb(is_dark ? 0x6AAB73 : 0x0A7D34, 255);
    theme.token_colors[(uint32_t)SampleToken::Number] = color_from_rgb(is_dark ? 0x2AACB8 : 0x0B6FA8, 255);
    theme.token_colors[(uint32_t)SampleToken::Function] = color_from_rgb(is_dark ? 0x56A8F5 : 0x00627A, 255);
    theme.token_colors[(uint32_t)SampleToken::Preprocessor] = color_from_rgb(is_dark ? 0xB3AE60 : 0x7A6A00, 255);
    return theme;
}

static FontStyle sample_token_style(SampleToken token) {
    if (token == SampleToken::Comment) return FontStyle::Italic;
    if (token == SampleToken::Keyword) return FontStyle::Bold;
    return FontStyle::Regular;
}

struct SampleRun {
    SampleToken token;
    const char *text;   // null ends a row
};

static const SampleRun SAMPLE_RUNS[] = {
    {SampleToken::Comment,
     "// na\xC3\xAFve caf\xC3\xA9, fa\xC3\xA7"
     "ade \xE2\x80\x94 \xC2\xBD \xC3\x97 \xC2\xBE \xE2\x89\xA0 \xCF\x80: the quick brown fox"},
    {SampleToken::Text, nullptr},
    {SampleToken::Preprocessor, "#include"},
    {SampleToken::String, " <cstdint>"},
    {SampleToken::Text, nullptr},
    {SampleToken::Keyword, "static"},
    {SampleToken::Type, " uint32_t"},
    {SampleToken::Function, " cluster_count"},
    {SampleToken::Text, "("},
    {SampleToken::Type, "String"},
    {SampleToken::Text, " text) {"},
    {SampleToken::Text, nullptr},
    {SampleToken::Type, "    uint32_t"},
    {SampleToken::Text, " count = "},
    {SampleToken::Number, "0"},
    {SampleToken::Text, ";   "},
    {SampleToken::Comment,
     "// \xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E\xE3\x81\xAE\xE3\x82\xB3\xE3\x83\xA1\xE3\x83\xB3\xE3\x83\x88 "
     "\xE4\xB8\xAD\xE6\x96\x87\xE6\xB3\xA8\xE9\x87\x8A \xED\x95\x9C\xEA\xB5\xAD\xEC\x96\xB4"},
    {SampleToken::Text, nullptr},
    {SampleToken::Keyword, "    for"},
    {SampleToken::Text, " ("},
    {SampleToken::Type, "uint64_t"},
    {SampleToken::Text, " offset = "},
    {SampleToken::Number, "0"},
    {SampleToken::Text, "; offset < text.size; offset += "},
    {SampleToken::Number, "1"},
    {SampleToken::Text, ") {"},
    {SampleToken::Text, nullptr},
    {SampleToken::Keyword, "        if"},
    {SampleToken::Text, " (text.data[offset] == "},
    {SampleToken::String, "'\\t'"},
    {SampleToken::Text, ") count += "},
    {SampleToken::Number, "4"},
    {SampleToken::Text, ";"},
    {SampleToken::Text, nullptr},
    {SampleToken::Text, "    }"},
    {SampleToken::Text, nullptr},
    {SampleToken::Keyword, "    return"},
    {SampleToken::Text, " count;   "},
    {SampleToken::Comment,
     "/* \xF0\x9F\x98\x80 \xF0\x9F\x91\x8D\xF0\x9F\x8F\xBD \xF0\x9F\x87\xA9\xF0\x9F\x87\xAA "
     "\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA7\xE2\x80\x8D\xF0\x9F\x91\xA6 "
     "1\xEF\xB8\x8F\xE2\x83\xA3 \xE2\x9D\xA4\xEF\xB8\x8F \xF0\x9F\x8E\x89 */"},
    {SampleToken::Text, nullptr},
    {SampleToken::Text, "}"},
    {SampleToken::Text, nullptr},
    {SampleToken::Keyword, "const"},
    {SampleToken::Type, " char"},
    {SampleToken::Text, " *greeting = "},
    {SampleToken::String,
     "\"h\xC3\xA9llo w\xC3\xB6rld n\xCC\x83 a\xCC\xA3\xCC\x8A e\xCC\x81 Z\xCC\xA4\xCD\xA4 "
     "\xCF\x89 \xE2\x86\x92 \xE2\x88\x91 \xE2\x89\xA4\""},
    {SampleToken::Text, ";"},
    {SampleToken::Text, nullptr},
    {SampleToken::Comment,
     "// \xE2\x94\x8C\xE2\x94\x80\xE2\x94\xAC\xE2\x94\x80\xE2\x94\x90 \xE2\x94\x82 "
     "\xE2\x94\x94\xE2\x94\x80\xE2\x94\xB4\xE2\x94\x80\xE2\x94\x98 "
     "\xE2\x96\x81\xE2\x96\x82\xE2\x96\x83\xE2\x96\x84\xE2\x96\x85\xE2\x96\x86\xE2\x96\x87\xE2\x96\x88 "
     "\xEF\xB7\xBD \xEF\xBD\x86\xEF\xBD\x95\xEF\xBD\x8C\xEF\xBD\x8C"},
    {SampleToken::Text, nullptr},
    {SampleToken::Text, "il1 O0 {}[]() <=> != -> :: /* mMwW */ "},
    {SampleToken::Keyword, "bold"},
    {SampleToken::Text, " "},
    {SampleToken::Comment, "italic"},
    {SampleToken::Text, nullptr},
};
constexpr uint32_t SAMPLE_RUN_COUNT = sizeof(SAMPLE_RUNS) / sizeof(SAMPLE_RUNS[0]);
constexpr uint32_t SAMPLE_ROW_COUNT = 12;
constexpr uint32_t SAMPLE_COLUMN_COUNT = 64;
constexpr uint32_t SAMPLE_GUTTER_CELL_COUNT = 5;
constexpr uint32_t SAMPLE_CARET_ROW = 5;
constexpr uint32_t SAMPLE_CARET_CELL = 29;

// A sample screen: a gutter with line numbers, rows of source code, search matches, two selections
// with their carets, an underline, a row under a translucent tint and a bordered box with a shadow.
static void sample_screen_build(DrawList *list, GlyphAtlas *atlas, const SampleTheme *theme) {
    float cell_width = atlas->cell_width;
    float cell_height = atlas->cell_height;
    float stroke = atlas->stroke_thickness;
    float padding = floorf(cell_height / 2.0f);
    float width = (float)(SAMPLE_GUTTER_CELL_COUNT + SAMPLE_COLUMN_COUNT) * cell_width + padding * 2.0f;
    float height = (float)(SAMPLE_ROW_COUNT + 3) * cell_height + padding * 2.0f;
    float gutter_right = padding + (float)(SAMPLE_GUTTER_CELL_COUNT - 1) * cell_width;
    float text_x = padding + (float)SAMPLE_GUTTER_CELL_COUNT * cell_width;
    float text_y = padding;
    Color text_color = theme->token_colors[(uint32_t)SampleToken::Text];

    glyph_atlas_begin_frame(atlas, UINT64_MAX);
    draw_list_begin(list, width, height);
    draw_list_add_rectangle(list, {0.0f, 0.0f, gutter_right, height}, theme->panel_background);
    draw_list_add_rectangle(list, {gutter_right, 0.0f, stroke, height}, theme->border);
    for (uint32_t row = 0; row < SAMPLE_ROW_COUNT; row += 1) {
        uint8_t digits[2] = {(uint8_t)('0' + (row + 1) / 10), (uint8_t)('0' + (row + 1) % 10)};
        String number = row + 1 < 10 ? String{digits + 1, 1} : String{digits, 2};
        sample_text_draw(list, atlas, padding + (float)(3 - number.size) * cell_width, text_y + (float)row * cell_height,
                         number, FontStyle::Regular, row == SAMPLE_CARET_ROW ? text_color : theme->line_number);
    }

    draw_list_push_clip(list, {gutter_right + stroke, 0.0f, width, height});
    draw_list_add_rectangle(list, {0.0f, text_y + (float)SAMPLE_CARET_ROW * cell_height, width, cell_height},
                            theme->current_line_background);
    draw_list_add_rectangle(list, {text_x + 13.0f * cell_width, text_y + 3.0f * cell_height, 5.0f * cell_width, cell_height},
                            theme->search_match_background);
    draw_list_add_rectangle(list, {text_x + 11.0f * cell_width, text_y + 7.0f * cell_height, 5.0f * cell_width, cell_height},
                            theme->search_match_background);
    draw_list_add_rectangle(list, {text_x + 12.0f * cell_width, text_y + (float)SAMPLE_CARET_ROW * cell_height,
                                   (float)(SAMPLE_CARET_CELL - 12) * cell_width, cell_height},
                            theme->selection_background);
    draw_list_add_rectangle(list, {text_x + 23.0f * cell_width, text_y + 7.0f * cell_height, 8.0f * cell_width, cell_height},
                            theme->selection_background);

    uint32_t row = 0;
    uint32_t cell = 0;
    for (uint32_t index = 0; index < SAMPLE_RUN_COUNT; index += 1) {
        const SampleRun *run = &SAMPLE_RUNS[index];
        if (run->text == nullptr) {
            CHECK(cell <= SAMPLE_COLUMN_COUNT);
            row += 1;
            cell = 0;
            continue;
        }
        cell += sample_text_draw(list, atlas, text_x + (float)cell * cell_width, text_y + (float)row * cell_height,
                                 string_from_c_string(run->text), sample_token_style(run->token),
                                 theme->token_colors[(uint32_t)run->token]);
    }
    CHECK(row == SAMPLE_ROW_COUNT);
    draw_list_add_rectangle(list,
                            {text_x + (float)SAMPLE_CARET_CELL * cell_width, text_y + (float)SAMPLE_CARET_ROW * cell_height,
                             stroke, cell_height},
                            theme->caret);
    draw_list_add_rectangle(list, {text_x + 31.0f * cell_width, text_y + 7.0f * cell_height, stroke, cell_height},
                            theme->caret);
    draw_list_add_rectangle(list, {text_x + 12.0f * cell_width, text_y + 9.0f * cell_height + atlas->underline_offset,
                                   8.0f * cell_width, stroke},
                            theme->error_text);
    draw_list_add_rectangle(list, {0.0f, text_y + 1.0f * cell_height, width, cell_height}, theme->ghost_row_tint);
    draw_list_pop_clip(list);

    Rectangle box = {text_x, text_y + (float)SAMPLE_ROW_COUNT * cell_height + padding, 44.0f * cell_width,
                     cell_height * 2.0f};
    draw_list_add_rectangle(list, {box.x + 2.0f * stroke, box.y + 2.0f * stroke, box.width, box.height}, theme->shadow);
    draw_list_add_rectangle(list, box, theme->panel_background);
    draw_list_add_border(list, box, stroke, theme->border);
    sample_text_draw(list, atlas, box.x + cell_width, box.y + floorf(cell_height / 2.0f),
                     string_literal("Bold italic 0123456789 \xE2\x9C\x93 fits its cells"), FontStyle::BoldItalic,
                     text_color);
}

static void test_sample_screens() {
    Arena arena = arena_create(256 << 20);
    DrawList list = {};
    draw_list_create(&list);
    String directory = build_directory(&arena);
    for (uint32_t scale = 1; scale <= 2; scale += 1) {
        GlyphAtlas atlas = {};
        glyph_atlas_create(&atlas, {}, 13.0f, (float)scale, 1.1f);
        for (uint32_t is_dark = 0; is_dark < 2; is_dark += 1) {
            uint64_t arena_mark = arena.used_size;
            SampleTheme theme = sample_theme(is_dark != 0);
            sample_screen_build(&list, &atlas, &theme);
            CHECK(!list.is_truncated && !glyph_atlas_needs_another_frame(&atlas) && !atlas.is_full);
            CHECK(list.batches.count == 3);
            draw_list_check(&list, &atlas);
            Frame frame = frame_create(&arena, (uint32_t)list.width, (uint32_t)list.height, theme.background);
            frame_render(&frame, &list, &atlas);

            // The caret is where it was put, over whatever lies there.
            float padding = floorf(atlas.cell_height / 2.0f);
            uint32_t caret_x =
                (uint32_t)(padding + (float)(SAMPLE_GUTTER_CELL_COUNT + SAMPLE_CARET_CELL) * atlas.cell_width);
            uint32_t caret_y = (uint32_t)(padding + ((float)SAMPLE_CARET_ROW + 0.5f) * atlas.cell_height);
            const uint8_t *caret_pixel = frame_pixel(&frame, caret_x, caret_y);
            CHECK(caret_pixel[0] == theme.caret.blue && caret_pixel[1] == theme.caret.green &&
                  caret_pixel[2] == theme.caret.red);

            StringBuilder name = string_builder_create(64, &arena);
            string_builder_append(&name, string_literal("render_sample_"));
            string_builder_append(&name, is_dark != 0 ? string_literal("dark_") : string_literal("light_"));
            string_builder_append_uint64(&name, scale);
            string_builder_append(&name, string_literal("x.png"));
            String path = path_join(directory, string_builder_string(&name), &arena);
            CHECK(frame_write_png(&frame, path));
            printf("sample screen: %.*s (%u x %u pixels, %llu instances, %llu batches)\n", (int)path.size, path.data,
                   frame.width, frame.height, (unsigned long long)list.instances.count,
                   (unsigned long long)list.batches.count);
            arena_rewind(&arena, arena_mark);
        }
        glyph_atlas_destroy(&atlas);
    }
    draw_list_destroy(&list);
    arena_destroy(&arena);
}

constexpr uint32_t MEASURED_COLUMN_COUNT = 200;
constexpr uint32_t MEASURED_ROW_COUNT = 100;
constexpr uint32_t MEASURED_CLUSTER_COUNT = MEASURED_COLUMN_COUNT * MEASURED_ROW_COUNT;
constexpr uint32_t MEASURED_TEXT_SIZE = 2;

static FontStyle measured_style(uint32_t index) {
    return index % 8 == 0 ? FontStyle::Bold : FontStyle::Regular;
}

constexpr Color MEASURED_COLOR = {223, 225, 229, 255};

// A screen of MEASURED_CLUSTER_COUNT one-cell clusters, the bytes of each at its index in `texts`.
// Returns what it took, by the clock and of processor time of this thread.
static TestTimes measured_screen_build(DrawList *list, GlyphAtlas *atlas, const uint8_t *texts, uint32_t text_size) {
    TestTimes start = test_times_now();
    glyph_atlas_begin_frame(atlas, UINT64_MAX);
    draw_list_begin(list, (float)MEASURED_COLUMN_COUNT * atlas->cell_width, (float)MEASURED_ROW_COUNT * atlas->cell_height);
    for (uint32_t row = 0; row < MEASURED_ROW_COUNT; row += 1) {
        float y = (float)row * atlas->cell_height;
        for (uint32_t column = 0; column < MEASURED_COLUMN_COUNT; column += 1) {
            uint32_t index = row * MEASURED_COLUMN_COUNT + column;
            draw_list_add_cluster(list, atlas, (float)column * atlas->cell_width, y,
                                  {texts + (uint64_t)index * MEASURED_TEXT_SIZE, text_size}, 1, measured_style(index),
                                  MEASURED_COLOR);
        }
    }
    return test_times_since(start);
}

static void test_measure_cluster_instances() {
    Arena arena = arena_create(1 << 20);
    uint8_t *texts = arena_allocate(&arena, (uint64_t)MEASURED_CLUSTER_COUNT * MEASURED_TEXT_SIZE, 1);
    DrawList list = {};
    draw_list_create(&list);
    for (uint32_t is_ascii = 0; is_ascii < 2; is_ascii += 1) {
        for (uint32_t index = 0; index < MEASURED_CLUSTER_COUNT; index += 1) {
            uint8_t bytes[4] = {(uint8_t)('!' + index % 94), 0, 0, 0};
            // Otherwise Latin, Greek and combining characters of two bytes each.
            if (is_ascii == 0) utf8_encode(0x00C0 + index % 0x0300, bytes, sizeof(bytes));
            memcpy(texts + (uint64_t)index * MEASURED_TEXT_SIZE, bytes, MEASURED_TEXT_SIZE);
        }
        uint32_t text_size = is_ascii != 0 ? 1 : MEASURED_TEXT_SIZE;
        GlyphAtlas atlas = {};
        glyph_atlas_create(&atlas, {}, 13.0f, 2.0f, 1.0f);
        uint64_t first_nanoseconds = measured_screen_build(&list, &atlas, texts, text_size).clock_nanoseconds;
        uint32_t made_glyph_count = atlas.glyph_count;
        uint64_t expected_instance_count = 0;
        for (uint32_t index = 0; index < MEASURED_CLUSTER_COUNT; index += 1) {
            AtlasGlyph glyph = glyph_atlas_get_at_level(
                &atlas, {texts + (uint64_t)index * MEASURED_TEXT_SIZE, text_size}, 1, measured_style(index),
                text_color_smoothing_level(MEASURED_COLOR.red, MEASURED_COLOR.green, MEASURED_COLOR.blue));
            if (glyph.width > 0) expected_instance_count += 1;
        }
        CHECK(list.instances.count == expected_instance_count && atlas.glyph_count == made_glyph_count);
        CHECK(is_ascii == 0 || expected_instance_count == MEASURED_CLUSTER_COUNT);

        uint64_t best_nanoseconds = UINT64_MAX;
        uint64_t best_thread_nanoseconds = UINT64_MAX;
        uint32_t repeat_count = memory_is_guarded() ? 3 : 30;
        for (uint32_t repeat = 0; repeat < repeat_count; repeat += 1) {
            TestTimes times = measured_screen_build(&list, &atlas, texts, text_size);
            best_nanoseconds = minimum(best_nanoseconds, times.clock_nanoseconds);
            best_thread_nanoseconds = minimum(best_thread_nanoseconds, times.thread_nanoseconds);
            CHECK(list.instances.count == expected_instance_count && atlas.glyph_count == made_glyph_count);
        }
        CHECK(!list.is_truncated && list.batches.count == 1 && !glyph_atlas_needs_another_frame(&atlas));
        printf("measure: draw list of %u %s clusters (%llu glyph instances) through draw_list_add_cluster: "
               "%.1f ns per cluster, %.0f us per frame; first frame, which made %u glyphs: %.2f ms\n",
               MEASURED_CLUSTER_COUNT, is_ascii != 0 ? "ASCII" : "two-byte", (unsigned long long)expected_instance_count,
               (double)best_nanoseconds / MEASURED_CLUSTER_COUNT, (double)best_nanoseconds / 1000.0, made_glyph_count,
               (double)first_nanoseconds / 1.0e6);
        // A gross bound only: some 50 times what an optimized build needs.
        CHECK(memory_is_guarded() || best_thread_nanoseconds < (uint64_t)MEASURED_CLUSTER_COUNT * 1500);
        glyph_atlas_destroy(&atlas);
    }
    draw_list_destroy(&list);
    arena_destroy(&arena);
}

int32_t main() {
    test_blend_formulas();
    test_rectangle_functions();
    test_begin();
    test_empty_frame();
    test_zero_value_list();
    test_clip_nesting();
    test_clip_depth_limit();
    test_unbalanced_pops();
    test_batches();
    test_rectangles();
    test_rectangle_culling();
    test_borders();
    test_random_rectangles_against_model();
    test_cluster_instances();
    test_cluster_culling();
    test_random_clusters_against_model();
    test_instance_limit();
    test_batch_limit();
    test_non_finite_input();
    test_largest_frame();
    test_sample_screens();
    test_measure_cluster_instances();
    return test_finish("render_draw");
}
