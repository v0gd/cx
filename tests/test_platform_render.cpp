#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#include <cstdio>
#include <cstdlib>

#include "base/string.h"
#include "platform/platform.h"
#include "platform/platform_test.h"
#include "test.h"

// Frames rendered in headless mode are compared with a reference renderer that applies the
// formulas of render/draw.h pixel by pixel. Draw lists and atlas textures are filled by hand.

constexpr uint32_t FRAME_WIDTH = 256;
constexpr uint32_t FRAME_HEIGHT = 160;
constexpr uint32_t COVERAGE_WIDTH = 512;
constexpr uint32_t COLOR_WIDTH = 256;
constexpr uint32_t ATLAS_HEIGHT = 256;
constexpr Color BACKGROUND = {30, 60, 90, 255};

static Arena arena;
static DrawList list;
static GlyphAtlas atlas;

static double milliseconds_since(uint64_t start_nanoseconds) {
    return (double)(time_now_nanoseconds() - start_nanoseconds) / 1.0e6;
}

static void platform_begin(uint32_t width, uint32_t height) {
    PlatformOptions options = {};
    options.is_headless = true;
    options.headless_width = width;
    options.headless_height = height;
    options.headless_scale_factor = 2.0f;
    CHECK(platform_create(&options));
}

static void list_begin(float width, float height) {
    array_clear(&list.instances);
    array_clear(&list.batches);
    list.width = width;
    list.height = height;
}

static void list_add_batch(Rectangle clip) {
    DrawBatch *batch = array_append(&list.batches);
    batch->clip = clip;
    batch->first_instance = (uint32_t)list.instances.count;
}

static void list_add_instance(DrawKind kind, Rectangle rectangle, float atlas_x, float atlas_y, Color color) {
    DrawInstance *instance = array_append(&list.instances);
    *instance = {rectangle.x, rectangle.y, rectangle.width, rectangle.height, atlas_x, atlas_y, color, kind};
    list.batches.items[list.batches.count - 1].instance_count += 1;
}

static void list_add_rectangle(Rectangle rectangle, Color color) {
    list_add_instance(DrawKind::Rectangle, rectangle, 0, 0, color);
}

static uint8_t coverage_texel(uint32_t x, uint32_t y) {
    return (uint8_t)((x * 7 + y * 13) & 0xFF);
}

// Premultiplied BGRA whose alpha varies along x.
static void color_texel(uint32_t x, uint32_t y, uint8_t *texel) {
    uint32_t alpha = (x * 5 + 40) & 0xFF;
    texel[0] = (uint8_t)(((y * 3) & 0xFF) * alpha / 255);
    texel[1] = (uint8_t)(((x * 11) & 0xFF) * alpha / 255);
    texel[2] = (uint8_t)(((x + y) & 0xFF) * alpha / 255);
    texel[3] = (uint8_t)alpha;
}

static void atlas_texture_create(AtlasTexture *texture, uint32_t width, uint32_t height, uint32_t texel_size) {
    *texture = {};
    texture->pixels = arena_allocate(&arena, (uint64_t)width * height * texel_size, 16);
    texture->width = width;
    texture->height = height;
    texture->height_limit = height * 4;
    texture->texel_size = texel_size;
    texture->changed_end_x = width;
    texture->changed_end_y = height;
}

static void atlas_paint(uint32_t start_y, uint32_t end_y) {
    for (uint32_t y = start_y; y < end_y; y += 1) {
        for (uint32_t x = 0; x < atlas.coverage.width; x += 1)
            atlas.coverage.pixels[(uint64_t)y * atlas.coverage.width + x] = coverage_texel(x, y);
        for (uint32_t x = 0; x < atlas.color.width; x += 1)
            color_texel(x, y, atlas.color.pixels + ((uint64_t)y * atlas.color.width + x) * 4);
    }
}

static void atlas_create() {
    atlas = {};
    atlas_texture_create(&atlas.coverage, COVERAGE_WIDTH, ATLAS_HEIGHT, 1);
    atlas_texture_create(&atlas.color, COLOR_WIDTH, ATLAS_HEIGHT, 4);
    atlas_paint(0, ATLAS_HEIGHT);
}

static bool atlas_changes_are_reset() {
    const AtlasTexture *textures[2] = {&atlas.coverage, &atlas.color};
    bool is_reset = true;
    for (const AtlasTexture *texture : textures) {
        is_reset = is_reset && texture->changed_start_x == texture->changed_end_x &&
                   texture->changed_start_y == texture->changed_end_y;
    }
    return is_reset;
}

static uint8_t byte_from_unit(double value) {
    return (uint8_t)clamp(__builtin_floor(value * 255.0 + 0.5), 0.0, 255.0);
}

static bool span_contains_pixel(float start, float size, uint32_t pixel) {
    double center = (double)pixel + 0.5;
    // The end is "x + width as float adds them" (render/draw.h).
    float end = start + size;
    return center >= (double)start && center < (double)end;
}

// The pixels that two spans can both contain, generously: span_contains_pixel decides about each.
static void spans_pixel_range(float first_start, float first_size, float second_start, float second_size, uint32_t limit,
                              uint32_t *start, uint32_t *end) {
    double low = maximum((double)first_start, (double)second_start) - 1.0;
    double high = minimum((double)first_start + (double)first_size, (double)second_start + (double)second_size) + 1.0;
    *start = 0;
    *end = 0;
    // Written so that a span with a NaN is empty.
    if (!(low < high)) return;
    *start = (uint32_t)clamp(low, 0.0, (double)limit);
    *end = (uint32_t)clamp(high, 0.0, (double)limit);
}

static uint32_t atlas_texel_index(const AtlasTexture *texture, float atlas_x, float atlas_y, float instance_x,
                                  float instance_y, uint32_t x, uint32_t y) {
    double texel_x = __builtin_floor((double)atlas_x + ((double)x + 0.5 - (double)instance_x));
    double texel_y = __builtin_floor((double)atlas_y + ((double)y + 0.5 - (double)instance_y));
    uint32_t clamped_x = (uint32_t)clamp(texel_x, 0.0, (double)(texture->width - 1));
    uint32_t clamped_y = (uint32_t)clamp(texel_y, 0.0, (double)(texture->height - 1));
    return clamped_y * texture->width + clamped_x;
}

// The frame the formulas of render/draw.h give, as rows of BGRA pixels from the top. The frame
// buffer holds 8 bits per channel, so every instance blends with rounded values.
static uint8_t *reference_render(Color background, uint32_t width, uint32_t height) {
    uint8_t *pixels = arena_allocate(&arena, (uint64_t)width * height * 4, 16);
    for (uint64_t index = 0; index < (uint64_t)width * height; index += 1) {
        pixels[index * 4 + 0] = background.blue;
        pixels[index * 4 + 1] = background.green;
        pixels[index * 4 + 2] = background.red;
        pixels[index * 4 + 3] = 255;
    }
    for (uint64_t batch_index = 0; batch_index < list.batches.count; batch_index += 1) {
        const DrawBatch *batch = &list.batches.items[batch_index];
        for (uint64_t offset = 0; offset < batch->instance_count; offset += 1) {
            uint64_t instance_index = (uint64_t)batch->first_instance + offset;
            if (instance_index >= list.instances.count) break;
            const DrawInstance *instance = &list.instances.items[instance_index];
            uint32_t start_x = 0;
            uint32_t start_y = 0;
            uint32_t end_x = 0;
            uint32_t end_y = 0;
            spans_pixel_range(batch->clip.x, batch->clip.width, instance->x, instance->width, width, &start_x, &end_x);
            spans_pixel_range(batch->clip.y, batch->clip.height, instance->y, instance->height, height, &start_y, &end_y);
            for (uint32_t y = start_y; y < end_y; y += 1) {
                if (!span_contains_pixel(batch->clip.y, batch->clip.height, y) ||
                    !span_contains_pixel(instance->y, instance->height, y))
                    continue;
                for (uint32_t x = start_x; x < end_x; x += 1) {
                    if (!span_contains_pixel(batch->clip.x, batch->clip.width, x) ||
                        !span_contains_pixel(instance->x, instance->width, x))
                        continue;
                    double alpha = instance->color.alpha / 255.0;
                    double source[4] = {instance->color.blue / 255.0, instance->color.green / 255.0,
                                        instance->color.red / 255.0, 1.0};
                    double factor = alpha;
                    if (instance->kind == DrawKind::Glyph) {
                        uint32_t texel = atlas_texel_index(&atlas.coverage, instance->atlas_x, instance->atlas_y,
                                                           instance->x, instance->y, x, y);
                        factor = alpha * (atlas.coverage.pixels[texel] / 255.0);
                    } else if (instance->kind == DrawKind::ColorGlyph) {
                        uint32_t texel = atlas_texel_index(&atlas.color, instance->atlas_x, instance->atlas_y, instance->x,
                                                           instance->y, x, y);
                        for (uint32_t channel = 0; channel < 4; channel += 1)
                            source[channel] = atlas.color.pixels[texel * 4 + channel] / 255.0;
                    } else if (instance->kind != DrawKind::Rectangle) {
                        factor = 0.0;
                    }
                    uint8_t *pixel = pixels + ((uint64_t)y * width + x) * 4;
                    double source_alpha = source[3] * factor;
                    for (uint32_t channel = 0; channel < 4; channel += 1) {
                        pixel[channel] =
                            byte_from_unit(source[channel] * factor + (pixel[channel] / 255.0) * (1.0 - source_alpha));
                    }
                }
            }
        }
    }
    return pixels;
}

// The largest difference of a channel between two frames.
static uint32_t frames_difference(const uint8_t *a, const uint8_t *b, uint32_t width, uint32_t height) {
    uint32_t difference = 0;
    for (uint64_t index = 0; index < (uint64_t)width * height * 4; index += 1) {
        difference = maximum(difference, (uint32_t)(a[index] > b[index] ? a[index] - b[index] : b[index] - a[index]));
    }
    return difference;
}

static uint8_t *frame_render(Color background, uint32_t expected_width, uint32_t expected_height) {
    platform_render(&list, &atlas, background);
    uint8_t *pixels = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    CHECK(platform_read_frame(&arena, &pixels, &width, &height));
    CHECK(width == expected_width && height == expected_height);
    return pixels;
}

// Renders the list and returns its largest difference from the reference.
static uint32_t frame_compare(Color background, uint32_t width, uint32_t height) {
    uint64_t arena_mark = arena.used_size;
    uint8_t *frame = frame_render(background, width, height);
    uint32_t difference = UINT32_MAX;
    if (frame != nullptr) difference = frames_difference(frame, reference_render(background, width, height), width, height);
    arena_rewind(&arena, arena_mark);
    return difference;
}

static bool pixel_equals(const uint8_t *frame, uint32_t width, uint32_t x, uint32_t y, Color color) {
    const uint8_t *pixel = frame + ((uint64_t)y * width + x) * 4;
    return pixel[0] == color.blue && pixel[1] == color.green && pixel[2] == color.red && pixel[3] == 255;
}

static void test_create_refuses_bad_options() {
    PlatformOptions options = {};
    options.is_headless = true;
    options.headless_width = 0;
    options.headless_height = 100;
    options.headless_scale_factor = 1.0f;
    CHECK(!platform_create(&options));
    options.headless_width = 100;
    options.headless_height = 1u << 20;
    CHECK(!platform_create(&options));
    options.headless_height = 100;
    options.headless_scale_factor = 0.0f;
    CHECK(!platform_create(&options));
    options.headless_scale_factor = __builtin_nanf("");
    CHECK(!platform_create(&options));
    options.headless_scale_factor = 1.0f;
    CHECK(platform_create(&options));
    CHECK(!platform_create(&options));
    platform_destroy();
    platform_destroy();
}

static void test_frame_before_rendering() {
    platform_begin(FRAME_WIDTH, FRAME_HEIGHT);
    uint8_t *pixels = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    CHECK(!platform_read_frame(&arena, &pixels, &width, &height));
    String directory = test_directory_create(&arena);
    CHECK(!platform_save_frame(path_join(directory, string_literal("frame.png"), &arena)));
    test_directory_remove(directory);
    platform_destroy();
}

static void test_empty_list() {
    platform_begin(FRAME_WIDTH, FRAME_HEIGHT);
    list_begin(FRAME_WIDTH, FRAME_HEIGHT);
    Color backgrounds[] = {BACKGROUND, {0, 0, 0, 255}, {255, 255, 255, 255}, {1, 127, 254, 0}};
    for (Color background : backgrounds) {
        uint64_t arena_mark = arena.used_size;
        uint8_t *frame = frame_render(background, FRAME_WIDTH, FRAME_HEIGHT);
        bool is_background = true;
        for (uint32_t y = 0; y < FRAME_HEIGHT; y += 1) {
            for (uint32_t x = 0; x < FRAME_WIDTH; x += 1)
                is_background = is_background && pixel_equals(frame, FRAME_WIDTH, x, y, background);
        }
        CHECK(is_background);
        arena_rewind(&arena, arena_mark);
    }
    platform_render(nullptr, nullptr, BACKGROUND);
    CHECK(frame_compare(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT) == 0);

    Arena small_arena = arena_create(1024);
    uint8_t *pixels = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    CHECK(!platform_read_frame(&small_arena, &pixels, &width, &height));
    arena_destroy(&small_arena);
    platform_destroy();
}

static void test_solid_rectangles() {
    platform_begin(FRAME_WIDTH, FRAME_HEIGHT);
    list_begin(FRAME_WIDTH, FRAME_HEIGHT);
    list_add_batch({0, 0, FRAME_WIDTH, FRAME_HEIGHT});
    Color red = {255, 0, 0, 255};
    Color odd = {37, 111, 201, 255};
    Color white = {255, 255, 255, 255};
    list_add_rectangle({10, 20, 30, 40}, red);
    list_add_rectangle({0, 0, 1, 1}, odd);
    list_add_rectangle({FRAME_WIDTH - 1, FRAME_HEIGHT - 1, 1, 1}, white);
    // Edges between pixel centers: the pixels whose centers are inside are covered.
    list_add_rectangle({100.25f, 50.75f, 10.5f, 4.0f}, odd);
    // Partly and wholly outside the frame.
    list_add_rectangle({-20, 100, 30, 10}, white);
    list_add_rectangle({FRAME_WIDTH - 5, -5, 50, 10}, red);
    list_add_rectangle({FRAME_WIDTH + 10, 10, 20, 20}, red);
    list_add_rectangle({50, 120, 0, 10}, red);

    uint8_t *frame = frame_render(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT);
    CHECK(pixel_equals(frame, FRAME_WIDTH, 10, 20, red));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 39, 59, red));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 9, 20, BACKGROUND));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 10, 19, BACKGROUND));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 40, 59, BACKGROUND));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 39, 60, BACKGROUND));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 0, 0, odd));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 1, 0, BACKGROUND));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 0, 1, BACKGROUND));
    CHECK(pixel_equals(frame, FRAME_WIDTH, FRAME_WIDTH - 1, FRAME_HEIGHT - 1, white));
    CHECK(pixel_equals(frame, FRAME_WIDTH, FRAME_WIDTH - 2, FRAME_HEIGHT - 1, BACKGROUND));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 99, 51, BACKGROUND));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 100, 51, odd));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 100, 50, BACKGROUND));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 110, 54, odd));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 111, 54, BACKGROUND));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 110, 55, BACKGROUND));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 0, 100, white));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 9, 109, white));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 10, 109, BACKGROUND));
    CHECK(pixel_equals(frame, FRAME_WIDTH, FRAME_WIDTH - 5, 4, red));
    CHECK(pixel_equals(frame, FRAME_WIDTH, FRAME_WIDTH - 6, 4, BACKGROUND));
    CHECK(pixel_equals(frame, FRAME_WIDTH, FRAME_WIDTH - 5, 5, BACKGROUND));
    CHECK(frames_difference(frame, reference_render(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT), FRAME_WIDTH, FRAME_HEIGHT) == 0);
    platform_destroy();
}

static void test_clip() {
    platform_begin(FRAME_WIDTH, FRAME_HEIGHT);
    list_begin(FRAME_WIDTH, FRAME_HEIGHT);
    Color green = {0, 200, 0, 255};
    Color blue = {0, 0, 250, 255};
    Rectangle whole_frame = {0, 0, FRAME_WIDTH, FRAME_HEIGHT};
    list_add_batch({20, 30, 40, 50});
    list_add_rectangle(whole_frame, green);
    // A clip between pixel centers cuts like a rectangle does.
    list_add_batch({100.5f, 10.25f, 20.25f, 9.5f});
    list_add_rectangle(whole_frame, blue);
    // Clips that reach beyond the frame, and clips without pixels.
    list_add_batch({-50, 120, 60, 100});
    list_add_rectangle(whole_frame, blue);
    list_add_batch({FRAME_WIDTH - 3, -10, 1000, 13});
    list_add_rectangle(whole_frame, green);
    list_add_batch({200, 100, 0, 20});
    list_add_rectangle(whole_frame, green);
    list_add_batch({200, 100, -20, -20});
    list_add_rectangle(whole_frame, green);
    list_add_batch({FRAME_WIDTH, 0, 10, 10});
    list_add_rectangle(whole_frame, green);
    list_add_batch({__builtin_nanf(""), 0, 10, 10});
    list_add_rectangle(whole_frame, green);
    list_add_batch({0, 0, __builtin_inff(), __builtin_nanf("")});
    list_add_rectangle(whole_frame, green);
    list_add_batch({150.6f, 80.6f, 0.8f, 0.8f});
    list_add_rectangle(whole_frame, green);
    // The smallest clip that still holds a pixel center.
    list_add_batch({160.4f, 80.4f, 0.2f, 0.2f});
    list_add_rectangle(whole_frame, green);
    // Edges that float adds to exactly a pixel center, 222.5 and 142.5, and exact arithmetic to
    // just above it: the pixel with that center is outside.
    list_add_batch({220.1f, 140.1f, 2.4f, 2.4f});
    list_add_rectangle(whole_frame, green);
    // A batch without instances and one whose instances lie outside its clip.
    list_add_batch(whole_frame);
    list_add_batch({60, 100, 10, 10});
    list_add_rectangle({80, 100, 10, 10}, green);

    uint8_t *frame = frame_render(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT);
    CHECK(pixel_equals(frame, FRAME_WIDTH, 20, 30, green));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 59, 79, green));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 19, 30, BACKGROUND));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 20, 29, BACKGROUND));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 60, 79, BACKGROUND));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 59, 80, BACKGROUND));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 100, 10, blue));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 99, 10, BACKGROUND));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 100, 9, BACKGROUND));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 120, 19, blue));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 121, 19, BACKGROUND));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 120, 20, BACKGROUND));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 0, 120, blue));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 9, FRAME_HEIGHT - 1, blue));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 10, 120, BACKGROUND));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 0, 119, BACKGROUND));
    CHECK(pixel_equals(frame, FRAME_WIDTH, FRAME_WIDTH - 3, 0, green));
    CHECK(pixel_equals(frame, FRAME_WIDTH, FRAME_WIDTH - 1, 2, green));
    CHECK(pixel_equals(frame, FRAME_WIDTH, FRAME_WIDTH - 4, 2, BACKGROUND));
    CHECK(pixel_equals(frame, FRAME_WIDTH, FRAME_WIDTH - 1, 3, BACKGROUND));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 200, 100, BACKGROUND));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 150, 80, BACKGROUND));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 151, 81, BACKGROUND));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 160, 80, green));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 161, 80, BACKGROUND));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 160, 81, BACKGROUND));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 159, 80, BACKGROUND));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 221, 141, green));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 222, 141, BACKGROUND));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 221, 142, BACKGROUND));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 65, 105, BACKGROUND));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 85, 105, BACKGROUND));
    CHECK(frames_difference(frame, reference_render(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT), FRAME_WIDTH, FRAME_HEIGHT) == 0);
    platform_destroy();
}

static void test_instance_order() {
    platform_begin(FRAME_WIDTH, FRAME_HEIGHT);
    list_begin(FRAME_WIDTH, FRAME_HEIGHT);
    Color first = {200, 10, 10, 255};
    Color second = {10, 200, 10, 255};
    Color third = {10, 10, 200, 255};
    list_add_batch({0, 0, FRAME_WIDTH, FRAME_HEIGHT});
    list_add_rectangle({10, 10, 60, 60}, first);
    list_add_rectangle({40, 40, 60, 60}, second);
    list_add_batch({0, 0, FRAME_WIDTH, FRAME_HEIGHT});
    list_add_rectangle({60, 20, 20, 100}, third);
    list_add_batch({0, 0, 50, FRAME_HEIGHT});
    list_add_rectangle({30, 50, 100, 5}, first);

    uint8_t *frame = frame_render(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT);
    CHECK(pixel_equals(frame, FRAME_WIDTH, 20, 20, first));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 45, 45, second));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 65, 45, third));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 65, 25, third));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 45, 52, first));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 55, 52, second));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 65, 52, third));
    CHECK(frames_difference(frame, reference_render(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT), FRAME_WIDTH, FRAME_HEIGHT) == 0);
    platform_destroy();
}

static void test_translucent_rectangles() {
    platform_begin(FRAME_WIDTH, FRAME_HEIGHT);
    list_begin(FRAME_WIDTH, FRAME_HEIGHT);
    list_add_batch({0, 0, FRAME_WIDTH, FRAME_HEIGHT});
    for (uint32_t index = 0; index < 16; index += 1) {
        uint8_t alpha = (uint8_t)(index * 17);
        list_add_rectangle({(float)(index * 16), 0, 16, 40}, {255, 255, 255, alpha});
        list_add_rectangle({(float)(index * 16), 40, 16, 40}, {0, 0, 0, alpha});
        list_add_rectangle({(float)(index * 16), 80, 16, 40}, {200, 40, 120, alpha});
    }
    // Layers of translucent colors over each other.
    list_add_rectangle({0, 100, FRAME_WIDTH, 30}, {20, 240, 80, 128});
    list_add_rectangle({40, 90, 100, 60}, {250, 250, 10, 77});
    list_add_rectangle({60, 95, 100, 60}, {10, 20, 250, 201});
    list_add_rectangle({0, 0, 8, 8}, {9, 99, 199, 1});
    list_add_rectangle({8, 0, 8, 8}, {9, 99, 199, 254});

    uint8_t *frame = frame_render(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT);
    // Half white over the background, by the formula: 255 * a + destination * (1 - a) with a = 136 / 255.
    const uint8_t *pixel = frame + ((uint64_t)20 * FRAME_WIDTH + 8 * 16 + 4) * 4;
    double alpha = 136.0 / 255.0;
    CHECK(pixel[2] == byte_from_unit(alpha + BACKGROUND.red / 255.0 * (1.0 - alpha)));
    CHECK(pixel[1] == byte_from_unit(alpha + BACKGROUND.green / 255.0 * (1.0 - alpha)));
    CHECK(pixel[0] == byte_from_unit(alpha + BACKGROUND.blue / 255.0 * (1.0 - alpha)));
    CHECK(pixel[3] == 255);
    CHECK(pixel_equals(frame, FRAME_WIDTH, 250, 20, {255, 255, 255, 255}));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 250, 60, {0, 0, 0, 255}));
    CHECK(frames_difference(frame, reference_render(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT), FRAME_WIDTH, FRAME_HEIGHT) <= 1);
    platform_destroy();
}

static void test_glyphs() {
    platform_begin(FRAME_WIDTH, FRAME_HEIGHT);
    atlas_create();
    list_begin(FRAME_WIDTH, FRAME_HEIGHT);
    list_add_batch({0, 0, FRAME_WIDTH, FRAME_HEIGHT});
    Color tint = {240, 180, 20, 255};
    list_add_instance(DrawKind::Glyph, {10, 10, 64, 32}, 0, 0, tint);
    list_add_instance(DrawKind::Glyph, {90, 10, 64, 32}, 100, 37, {255, 255, 255, 255});
    list_add_instance(DrawKind::Glyph, {170, 10, 64, 32}, 448, 224, {0, 0, 0, 255});
    list_add_instance(DrawKind::Glyph, {10, 50, 64, 32}, 0, 0, {240, 180, 20, 128});
    list_add_instance(DrawKind::Glyph, {90, 50, 64, 32}, 3, 5, {240, 180, 20, 0});
    // A glyph over a rectangle, and glyphs over each other.
    list_add_rectangle({170, 50, 70, 40}, {250, 250, 250, 255});
    list_add_instance(DrawKind::Glyph, {172, 52, 64, 32}, 17, 19, {10, 10, 10, 255});
    list_add_instance(DrawKind::Glyph, {180, 60, 64, 32}, 200, 100, {200, 0, 0, 200});
    // Partly outside the frame, and cut by a clip.
    list_add_instance(DrawKind::Glyph, {-10, 100, 40, 20}, 50, 50, tint);
    list_add_batch({60, 105, 20, 10});
    list_add_instance(DrawKind::Glyph, {50, 100, 40, 20}, 300, 200, tint);

    uint8_t *frame = frame_render(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT);
    // One pixel by hand: the tint over the background with the coverage of its texel.
    uint32_t x = 23;
    uint32_t y = 31;
    double coverage = coverage_texel(x - 10, y - 10) / 255.0;
    const uint8_t *pixel = frame + ((uint64_t)y * FRAME_WIDTH + x) * 4;
    uint8_t expected_red = byte_from_unit(tint.red / 255.0 * coverage + BACKGROUND.red / 255.0 * (1.0 - coverage));
    uint8_t expected_green = byte_from_unit(tint.green / 255.0 * coverage + BACKGROUND.green / 255.0 * (1.0 - coverage));
    uint8_t expected_blue = byte_from_unit(tint.blue / 255.0 * coverage + BACKGROUND.blue / 255.0 * (1.0 - coverage));
    CHECK(pixel[2] + 1 >= expected_red && pixel[2] <= expected_red + 1);
    CHECK(pixel[1] + 1 >= expected_green && pixel[1] <= expected_green + 1);
    CHECK(pixel[0] + 1 >= expected_blue && pixel[0] <= expected_blue + 1);
    // Coverage 0 leaves the background, coverage 255 gives the tint.
    CHECK(coverage_texel(0, 0) == 0 && pixel_equals(frame, FRAME_WIDTH, 10, 10, BACKGROUND));
    CHECK(coverage_texel(29, 4) == 255 && pixel_equals(frame, FRAME_WIDTH, 39, 14, tint));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 100, 60, BACKGROUND));
    CHECK(frames_difference(frame, reference_render(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT), FRAME_WIDTH, FRAME_HEIGHT) <= 1);
    CHECK(atlas_changes_are_reset());
    platform_destroy();
}

static void test_color_glyphs() {
    platform_begin(FRAME_WIDTH, FRAME_HEIGHT);
    atlas_create();
    list_begin(FRAME_WIDTH, FRAME_HEIGHT);
    list_add_batch({0, 0, FRAME_WIDTH, FRAME_HEIGHT});
    list_add_instance(DrawKind::ColorGlyph, {10, 10, 64, 32}, 0, 0, {255, 255, 255, 255});
    // The color of the instance does not tint; only its alpha fades.
    list_add_instance(DrawKind::ColorGlyph, {90, 10, 64, 32}, 0, 0, {0, 0, 0, 255});
    list_add_instance(DrawKind::ColorGlyph, {170, 10, 64, 32}, 0, 0, {255, 255, 255, 128});
    list_add_instance(DrawKind::ColorGlyph, {10, 50, 64, 32}, 100, 200, {255, 255, 255, 51});
    list_add_instance(DrawKind::ColorGlyph, {90, 50, 64, 32}, 100, 200, {255, 255, 255, 0});
    list_add_rectangle({170, 50, 70, 40}, {250, 250, 250, 255});
    list_add_instance(DrawKind::ColorGlyph, {172, 52, 64, 32}, 192, 224, {1, 2, 3, 230});
    list_add_batch({20, 100, 30, 12});
    list_add_instance(DrawKind::ColorGlyph, {10, 95, 64, 32}, 30, 60, {255, 255, 255, 255});

    uint8_t *frame = frame_render(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT);
    uint8_t *reference = reference_render(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT);
    // One pixel by hand: the texel over the background.
    uint32_t x = 43;
    uint32_t y = 17;
    uint8_t texel[4];
    color_texel(x - 10, y - 10, texel);
    const uint8_t *pixel = frame + ((uint64_t)y * FRAME_WIDTH + x) * 4;
    uint8_t expected_red = byte_from_unit(texel[2] / 255.0 + BACKGROUND.red / 255.0 * (1.0 - texel[3] / 255.0));
    CHECK(pixel[2] + 1 >= expected_red && pixel[2] <= expected_red + 1);
    // The first two instances differ only in a color that must not matter.
    bool is_same = true;
    for (uint32_t row = 10; row < 42; row += 1) {
        is_same = is_same && memcmp(frame + ((uint64_t)row * FRAME_WIDTH + 10) * 4,
                                    frame + ((uint64_t)row * FRAME_WIDTH + 90) * 4, 64 * 4) == 0;
    }
    CHECK(is_same);
    CHECK(pixel_equals(frame, FRAME_WIDTH, 100, 60, BACKGROUND));
    CHECK(frames_difference(frame, reference, FRAME_WIDTH, FRAME_HEIGHT) <= 1);
    platform_destroy();
}

static void list_add_atlas_rows(uint32_t first_row) {
    list_begin(FRAME_WIDTH, FRAME_HEIGHT);
    list_add_batch({0, 0, FRAME_WIDTH, FRAME_HEIGHT});
    list_add_instance(DrawKind::Glyph, {0, 0, 128, 64}, 0, (float)first_row, {255, 255, 255, 255});
    list_add_instance(DrawKind::Glyph, {128, 0, 128, 64}, COVERAGE_WIDTH - 128, (float)first_row, {255, 255, 255, 255});
    list_add_instance(DrawKind::ColorGlyph, {0, 80, 128, 64}, 0, (float)first_row, {255, 255, 255, 255});
    list_add_instance(DrawKind::ColorGlyph, {128, 80, 128, 64}, COLOR_WIDTH - 128, (float)first_row, {255, 255, 255, 255});
}

static void test_atlas_update() {
    platform_begin(FRAME_WIDTH, FRAME_HEIGHT);
    atlas_create();
    list_add_atlas_rows(0);
    CHECK(frame_compare(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT) <= 1);
    CHECK(atlas_changes_are_reset());

    // A small change that is announced arrives, and its announcement is reset.
    for (uint32_t y = 8; y < 24; y += 1) {
        memset(atlas.coverage.pixels + (uint64_t)y * COVERAGE_WIDTH + 16, 0xFF, 40);
        memset(atlas.color.pixels + ((uint64_t)y * COLOR_WIDTH + 16) * 4, 0xFF, 40 * 4);
    }
    atlas.coverage.changed_start_x = 16;
    atlas.coverage.changed_end_x = 56;
    atlas.coverage.changed_start_y = 8;
    atlas.coverage.changed_end_y = 24;
    atlas.color.changed_start_x = 16;
    atlas.color.changed_end_x = 56;
    atlas.color.changed_start_y = 8;
    atlas.color.changed_end_y = 24;
    uint8_t *frame = frame_render(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT);
    CHECK(pixel_equals(frame, FRAME_WIDTH, 16, 8, {255, 255, 255, 255}));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 55, 23, {255, 255, 255, 255}));
    CHECK(pixel_equals(frame, FRAME_WIDTH, 16, 88, {255, 255, 255, 255}));
    CHECK(frames_difference(frame, reference_render(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT), FRAME_WIDTH, FRAME_HEIGHT) <= 1);
    CHECK(atlas_changes_are_reset());

    // Only the announced texels are copied: a change outside them stays unknown to the renderer.
    uint8_t *before = frame_render(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT);
    for (uint32_t y = 30; y < 50; y += 1) {
        memset(atlas.coverage.pixels + (uint64_t)y * COVERAGE_WIDTH, 0x80, 128);
        memset(atlas.color.pixels + (uint64_t)y * COLOR_WIDTH * 4, 0x80, 128 * 4);
    }
    atlas.coverage.changed_start_x = 100;
    atlas.coverage.changed_end_x = 101;
    atlas.coverage.changed_start_y = 60;
    atlas.coverage.changed_end_y = 61;
    atlas.coverage.pixels[60 * COVERAGE_WIDTH + 100] = 0xFF;
    uint8_t *after = frame_render(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT);
    CHECK(pixel_equals(after, FRAME_WIDTH, 100, 60, {255, 255, 255, 255}));
    after[((uint64_t)60 * FRAME_WIDTH + 100) * 4 + 0] = before[((uint64_t)60 * FRAME_WIDTH + 100) * 4 + 0];
    after[((uint64_t)60 * FRAME_WIDTH + 100) * 4 + 1] = before[((uint64_t)60 * FRAME_WIDTH + 100) * 4 + 1];
    after[((uint64_t)60 * FRAME_WIDTH + 100) * 4 + 2] = before[((uint64_t)60 * FRAME_WIDTH + 100) * 4 + 2];
    CHECK(frames_difference(before, after, FRAME_WIDTH, FRAME_HEIGHT) == 0);
    CHECK(frame_compare(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT) > 1);

    // A change rectangle that reaches beyond the texture is cut to it; announcing everything
    // brings the rest.
    atlas.coverage.changed_start_x = 0;
    atlas.coverage.changed_start_y = 0;
    atlas.coverage.changed_end_x = UINT32_MAX;
    atlas.coverage.changed_end_y = UINT32_MAX;
    atlas.color.changed_start_x = 0;
    atlas.color.changed_start_y = 0;
    atlas.color.changed_end_x = COLOR_WIDTH + 100;
    atlas.color.changed_end_y = ATLAS_HEIGHT + 100;
    CHECK(frame_compare(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT) <= 1);
    CHECK(atlas_changes_are_reset());

    // An empty or inverted announcement copies nothing and is reset as well.
    atlas.coverage.changed_start_x = 50;
    atlas.coverage.changed_end_x = 10;
    atlas.coverage.changed_start_y = 5;
    atlas.coverage.changed_end_y = 9;
    CHECK(frame_compare(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT) <= 1);
    CHECK(atlas_changes_are_reset());
    platform_destroy();
}

static void atlas_texture_grow(AtlasTexture *texture) {
    uint8_t *pixels = arena_allocate(&arena, (uint64_t)texture->width * texture->height * 2 * texture->texel_size, 16);
    memcpy(pixels, texture->pixels, (uint64_t)texture->width * texture->height * texture->texel_size);
    texture->pixels = pixels;
    texture->height *= 2;
}

static void test_atlas_growth() {
    platform_begin(FRAME_WIDTH, FRAME_HEIGHT);
    atlas_create();
    list_add_atlas_rows(0);
    CHECK(frame_compare(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT) <= 1);

    // The atlas doubles the height of a texture and announces only the new shelf. The renderer
    // has to notice the new height and take everything, also what changed without announcement.
    atlas_texture_grow(&atlas.coverage);
    atlas_texture_grow(&atlas.color);
    atlas_paint(ATLAS_HEIGHT, ATLAS_HEIGHT * 2);
    memset(atlas.coverage.pixels, 0x40, COVERAGE_WIDTH * 4);
    atlas.coverage.changed_start_x = 0;
    atlas.coverage.changed_end_x = 64;
    atlas.coverage.changed_start_y = ATLAS_HEIGHT;
    atlas.coverage.changed_end_y = ATLAS_HEIGHT + 32;
    atlas.color.changed_start_x = 0;
    atlas.color.changed_end_x = 64;
    atlas.color.changed_start_y = ATLAS_HEIGHT;
    atlas.color.changed_end_y = ATLAS_HEIGHT + 32;
    list_add_atlas_rows(ATLAS_HEIGHT * 2 - 64);
    CHECK(frame_compare(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT) <= 1);
    CHECK(atlas_changes_are_reset());
    list_add_atlas_rows(0);
    CHECK(frame_compare(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT) <= 1);
    list_add_atlas_rows(ATLAS_HEIGHT - 32);
    CHECK(frame_compare(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT) <= 1);
    platform_destroy();
}

static void test_atlas_real_size() {
    platform_begin(FRAME_WIDTH, FRAME_HEIGHT);
    atlas = {};
    atlas_texture_create(&atlas.coverage, GLYPH_ATLAS_COVERAGE_WIDTH, GLYPH_ATLAS_HEIGHT_MINIMUM, 1);
    atlas_texture_create(&atlas.color, GLYPH_ATLAS_COLOR_WIDTH, GLYPH_ATLAS_HEIGHT_MINIMUM, 4);
    atlas_paint(0, GLYPH_ATLAS_HEIGHT_MINIMUM);
    list_begin(FRAME_WIDTH, FRAME_HEIGHT);
    list_add_batch({0, 0, FRAME_WIDTH, FRAME_HEIGHT});
    list_add_instance(DrawKind::Glyph, {0, 0, 200, 60}, GLYPH_ATLAS_COVERAGE_WIDTH - 200, GLYPH_ATLAS_HEIGHT_MINIMUM - 60,
                      {255, 255, 255, 255});
    list_add_instance(DrawKind::ColorGlyph, {0, 80, 200, 60}, GLYPH_ATLAS_COLOR_WIDTH - 200, GLYPH_ATLAS_HEIGHT_MINIMUM - 60,
                      {255, 255, 255, 255});
    CHECK(frame_compare(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT) <= 1);
    platform_destroy();
}

static void test_unusable_input() {
    platform_begin(FRAME_WIDTH, FRAME_HEIGHT);
    atlas_create();
    list_add_atlas_rows(0);
    CHECK(frame_compare(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT) <= 1);

    // Glyphs whose texels lie outside their texture read its edge; an unknown kind draws nothing.
    list_begin(FRAME_WIDTH, FRAME_HEIGHT);
    list_add_batch({0, 0, FRAME_WIDTH, FRAME_HEIGHT});
    list_add_instance(DrawKind::Glyph, {10, 10, 64, 32}, COVERAGE_WIDTH - 10, ATLAS_HEIGHT - 10, {255, 255, 255, 255});
    list_add_instance(DrawKind::Glyph, {90, 10, 64, 32}, -20, -20, {255, 255, 255, 255});
    list_add_instance(DrawKind::ColorGlyph, {10, 50, 64, 32}, 1.0e9f, 1.0e9f, {255, 255, 255, 255});
    list_add_instance((DrawKind)7, {90, 50, 64, 32}, 0, 0, {255, 255, 255, 255});
    CHECK(frame_compare(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT) <= 1);

    // Batches that name instances the list does not have are cut to it.
    list_begin(FRAME_WIDTH, FRAME_HEIGHT);
    list_add_batch({0, 0, FRAME_WIDTH, FRAME_HEIGHT});
    list_add_rectangle({10, 10, 20, 20}, {255, 0, 0, 255});
    list_add_rectangle({40, 10, 20, 20}, {0, 255, 0, 255});
    list.batches.items[0].instance_count = 1000;
    list_add_batch({0, 0, FRAME_WIDTH, FRAME_HEIGHT});
    list.batches.items[1].first_instance = 5;
    list.batches.items[1].instance_count = 5;
    list_add_batch({0, 0, FRAME_WIDTH, FRAME_HEIGHT});
    list.batches.items[2].first_instance = UINT32_MAX;
    list.batches.items[2].instance_count = UINT32_MAX;
    list_add_batch({0, 0, FRAME_WIDTH, FRAME_HEIGHT});
    list.batches.items[3].first_instance = 1;
    list.batches.items[3].instance_count = UINT32_MAX;
    CHECK(frame_compare(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT) == 0);

    // A texture the renderer cannot take leaves the one it has; the frame is still drawn.
    list_add_atlas_rows(0);
    uint8_t *expected = frame_render(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT);
    AtlasTexture coverage = atlas.coverage;
    atlas.coverage.pixels = nullptr;
    atlas.color.texel_size = 3;
    atlas.color.changed_end_x = 10;
    atlas.color.changed_end_y = 10;
    CHECK(frames_difference(expected, frame_render(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT), FRAME_WIDTH, FRAME_HEIGHT) == 0);
    atlas.coverage = coverage;
    atlas.coverage.width = 0;
    CHECK(frames_difference(expected, frame_render(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT), FRAME_WIDTH, FRAME_HEIGHT) == 0);
    atlas.coverage.width = 1u << 20;
    CHECK(frames_difference(expected, frame_render(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT), FRAME_WIDTH, FRAME_HEIGHT) == 0);
    platform_render(&list, nullptr, BACKGROUND);
    platform_destroy();
}

// The list is drawn at its own scale whatever size the frame has: a pixel of the list is a pixel
// of the frame, counted from the top-left corner.
static void test_frame_sizes() {
    uint32_t sizes[][2] = {{1, 1}, {333, 77}, {64, 1000}, {1024, 768}};
    for (const uint32_t *size : sizes) {
        platform_begin(size[0], size[1]);
        WindowState state = platform_window_state();
        CHECK(state.width == size[0] && state.height == size[1] && state.scale_factor == 2.0f);
        CHECK(state.window_buttons_width == 0 && state.title_strip_height == 0 && state.corner_radius == 0 &&
              !state.is_fullscreen);
        list_begin(100, 50);
        list_add_batch({0, 0, 100, 50});
        list_add_rectangle({0, 0, 100, 50}, {200, 100, 50, 255});
        list_add_rectangle({90, 40, 10, 10}, {255, 255, 255, 255});
        CHECK(frame_compare(BACKGROUND, size[0], size[1]) == 0);
        uint8_t *frame = frame_render(BACKGROUND, size[0], size[1]);
        CHECK(pixel_equals(frame, size[0], 0, 0, {200, 100, 50, 255}));
        if (size[0] > 100 && size[1] > 50) {
            CHECK(pixel_equals(frame, size[0], 99, 49, {255, 255, 255, 255}));
            CHECK(pixel_equals(frame, size[0], 100, 49, BACKGROUND));
            CHECK(pixel_equals(frame, size[0], 99, 50, BACKGROUND));
        }
        platform_destroy();
    }
}

static void test_many_instances() {
    constexpr uint32_t INSTANCE_COUNT = 100000;
    constexpr uint32_t WIDTH = 640;
    constexpr uint32_t HEIGHT = 400;
    uint64_t seeds[] = {1, 0x5EEDull};
    for (uint64_t seed : seeds) {
        uint64_t random_state = seed;
        platform_begin(WIDTH, HEIGHT);
        atlas_create();
        list_begin(WIDTH, HEIGHT);
        // Every batch the list can hold, with clips of all sizes and instances of all kinds.
        while (list.instances.count < INSTANCE_COUNT) {
            if (list.batches.count < DRAW_BATCH_LIMIT) {
                float clip_x = (float)(random_next(&random_state) % WIDTH) - 20.0f;
                float clip_y = (float)(random_next(&random_state) % HEIGHT) - 20.0f;
                list_add_batch(
                    {clip_x, clip_y, (float)(random_next(&random_state) % 200), (float)(random_next(&random_state) % 120)});
            }
            uint32_t batch_instance_count = 1 + (uint32_t)(random_next(&random_state) % 11);
            for (uint32_t index = 0; index < batch_instance_count && list.instances.count < INSTANCE_COUNT; index += 1) {
                const Rectangle *clip = &list.batches.items[list.batches.count - 1].clip;
                DrawKind kind = (DrawKind)(random_next(&random_state) % 3);
                float x = clip->x + (float)(random_next(&random_state) % 200) - 20.0f;
                float y = clip->y + (float)(random_next(&random_state) % 120) - 20.0f;
                float width = 1.0f + (float)(random_next(&random_state) % 40);
                float height = 1.0f + (float)(random_next(&random_state) % 24);
                float atlas_x = (float)(random_next(&random_state) % (COLOR_WIDTH - 48));
                float atlas_y = (float)(random_next(&random_state) % (ATLAS_HEIGHT - 32));
                uint64_t color_bits = random_next(&random_state);
                Color color = {(uint8_t)color_bits, (uint8_t)(color_bits >> 8), (uint8_t)(color_bits >> 16),
                               (uint8_t)(color_bits >> 24)};
                if (random_next(&random_state) % 4 == 0) color.alpha = 255;
                list_add_instance(kind, {x, y, width, height}, atlas_x, atlas_y, color);
            }
        }
        CHECK(list.instances.count == INSTANCE_COUNT && list.batches.count == DRAW_BATCH_LIMIT);
        uint32_t difference = frame_compare(BACKGROUND, WIDTH, HEIGHT);
        // Up to a thousand layers lie on one pixel and each may round differently by one unit.
        CHECK(difference <= 2);
        if (difference > 2) printf("test_many_instances: seed %llu differs by %u\n", (unsigned long long)seed, difference);
        platform_destroy();
    }
}

static void test_instance_limit() {
    platform_begin(FRAME_WIDTH, FRAME_HEIGHT);
    list_begin(FRAME_WIDTH, FRAME_HEIGHT);
    list_add_batch({0, 0, FRAME_WIDTH, FRAME_HEIGHT});
    for (uint32_t index = 0; index < DRAW_INSTANCE_LIMIT; index += 1) {
        float x = (float)(index % FRAME_WIDTH);
        float y = (float)((index / FRAME_WIDTH) % FRAME_HEIGHT);
        list_add_rectangle({x, y, 1, 1}, {(uint8_t)index, (uint8_t)(index >> 8), (uint8_t)(index >> 16), 255});
    }
    CHECK(list.instances.count == DRAW_INSTANCE_LIMIT);
    uint8_t *frame = frame_render(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT);
    // The instance drawn last at each pixel is the one that shows.
    bool is_last = true;
    for (uint32_t index = DRAW_INSTANCE_LIMIT - FRAME_WIDTH * FRAME_HEIGHT; index < DRAW_INSTANCE_LIMIT; index += 1) {
        Color color = {(uint8_t)index, (uint8_t)(index >> 8), (uint8_t)(index >> 16), 255};
        is_last =
            is_last && pixel_equals(frame, FRAME_WIDTH, index % FRAME_WIDTH, (index / FRAME_WIDTH) % FRAME_HEIGHT, color);
    }
    CHECK(is_last);
    // Frames of very different sizes follow each other without disturbing one another.
    list_begin(FRAME_WIDTH, FRAME_HEIGHT);
    list_add_batch({0, 0, FRAME_WIDTH, FRAME_HEIGHT});
    list_add_rectangle({1, 1, 2, 2}, {255, 0, 0, 255});
    for (uint32_t round = 0; round < 8; round += 1) CHECK(frame_compare(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT) == 0);
    platform_destroy();
}

static void list_add_test_pattern() {
    list_begin(FRAME_WIDTH, FRAME_HEIGHT);
    list_add_batch({0, 0, FRAME_WIDTH, FRAME_HEIGHT});
    list_add_rectangle({8, 8, 48, 32}, {220, 50, 47, 255});
    list_add_rectangle({32, 24, 48, 32}, {133, 153, 0, 255});
    list_add_rectangle({56, 40, 48, 32}, {38, 139, 210, 128});
    for (uint32_t index = 0; index < 16; index += 1)
        list_add_rectangle({(float)(120 + index * 8), 8, 8, 24}, {255, 255, 255, (uint8_t)(index * 17)});
    list_add_instance(DrawKind::Glyph, {120, 40, 128, 32}, 0, 0, {253, 246, 227, 255});
    list_add_instance(DrawKind::ColorGlyph, {120, 80, 128, 32}, 0, 0, {255, 255, 255, 255});
    list_add_instance(DrawKind::ColorGlyph, {120, 116, 128, 32}, 0, 0, {255, 255, 255, 96});
    list_add_batch({16, 96, 64, 40});
    list_add_rectangle({0, 80, 120, 80}, {181, 137, 0, 255});
    list_add_instance(DrawKind::Glyph, {8, 88, 96, 64}, 64, 64, {0, 0, 0, 255});
}

static bool png_read(String path, uint8_t **pixels, uint32_t *width, uint32_t *height, bool *is_srgb) {
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(nullptr, path.data, (CFIndex)path.size, false);
    CGImageSourceRef source = CGImageSourceCreateWithURL(url, nullptr);
    CFRelease(url);
    if (source == nullptr) return false;
    CGImageRef image = CGImageSourceCreateImageAtIndex(source, 0, nullptr);
    CFRelease(source);
    if (image == nullptr) return false;
    *width = (uint32_t)CGImageGetWidth(image);
    *height = (uint32_t)CGImageGetHeight(image);
    CFStringRef color_space_name = CGColorSpaceCopyName(CGImageGetColorSpace(image));
    *is_srgb = color_space_name != nullptr && CFEqual(color_space_name, kCGColorSpaceSRGB);
    if (color_space_name != nullptr) CFRelease(color_space_name);

    // The decoded bytes as the file holds them, without a color conversion: R, G, B and possibly
    // one more byte per pixel, before or after them.
    uint64_t pixel_size = CGImageGetBitsPerPixel(image) / 8;
    uint64_t row_size = CGImageGetBytesPerRow(image);
    CGImageAlphaInfo alpha = CGImageGetAlphaInfo(image);
    bool is_layout_known =
        CGImageGetBitsPerComponent(image) == 8 && (pixel_size == 3 || pixel_size == 4) &&
        ((uint32_t)CGImageGetBitmapInfo(image) & (uint32_t)kCGBitmapByteOrderMask) == (uint32_t)kCGBitmapByteOrderDefault;
    uint64_t red_offset =
        alpha == kCGImageAlphaFirst || alpha == kCGImageAlphaPremultipliedFirst || alpha == kCGImageAlphaNoneSkipFirst ? 1
                                                                                                                       : 0;
    CFDataRef data = CGDataProviderCopyData(CGImageGetDataProvider(image));
    bool is_read = is_layout_known && data != nullptr;
    if (is_read) {
        const uint8_t *bytes = CFDataGetBytePtr(data);
        *pixels = arena_allocate(&arena, (uint64_t)*width * *height * 4, 16);
        for (uint32_t y = 0; y < *height; y += 1) {
            for (uint32_t x = 0; x < *width; x += 1) {
                const uint8_t *source_pixel = bytes + y * row_size + x * pixel_size + red_offset;
                uint8_t *pixel = *pixels + ((uint64_t)y * *width + x) * 4;
                pixel[0] = source_pixel[2];
                pixel[1] = source_pixel[1];
                pixel[2] = source_pixel[0];
                pixel[3] = 255;
            }
        }
    }
    if (data != nullptr) CFRelease(data);
    CGImageRelease(image);
    return is_read;
}

static void test_save_frame() {
    platform_begin(FRAME_WIDTH, FRAME_HEIGHT);
    atlas_create();
    list_add_test_pattern();
    uint8_t *frame = frame_render(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT);
    CHECK(frames_difference(frame, reference_render(BACKGROUND, FRAME_WIDTH, FRAME_HEIGHT), FRAME_WIDTH, FRAME_HEIGHT) <= 1);

    String directory = test_directory_create(&arena);
    String path = path_join(directory, string_literal("frame \xC3\xA4.png"), &arena);
    CHECK(platform_save_frame(path));
    uint8_t *png_pixels = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    bool is_srgb = false;
    CHECK(png_read(path, &png_pixels, &width, &height, &is_srgb));
    CHECK(width == FRAME_WIDTH && height == FRAME_HEIGHT);
    CHECK(is_srgb);
    if (png_pixels != nullptr && width == FRAME_WIDTH && height == FRAME_HEIGHT) {
        CHECK(frames_difference(frame, png_pixels, FRAME_WIDTH, FRAME_HEIGHT) == 0);
    }
    CHECK(!platform_save_frame(path_join(directory, string_literal("missing/frame.png"), &arena)));
    CHECK(!platform_save_frame({}));
    test_directory_remove(directory);

    // For looking at the frame: CX_TEST_FRAME_PATH names a file to keep.
    const char *kept_path = getenv("CX_TEST_FRAME_PATH");
    if (kept_path != nullptr) CHECK(platform_save_frame(string_from_c_string(kept_path)));
    platform_destroy();
}

static uint64_t median(uint64_t *values, uint32_t count) {
    for (uint32_t index = 1; index < count; index += 1) {
        uint64_t value = values[index];
        uint32_t target = index;
        for (; target > 0 && values[target - 1] > value; target -= 1) values[target] = values[target - 1];
        values[target] = value;
    }
    return values[count / 2];
}

// Timings for the report. Their only checks are bounds fifty times above what is expected.
static void test_measurements() {
    constexpr uint32_t ROUND_COUNT = 31;
    constexpr uint32_t WIDTH = 2560;
    constexpr uint32_t HEIGHT = 1600;
    constexpr uint32_t CREATE_COUNT = 5;
    uint64_t create_times[CREATE_COUNT];
    for (uint32_t index = 0; index < CREATE_COUNT; index += 1) {
        if (index > 0) platform_destroy();
        uint64_t start = time_now_nanoseconds();
        platform_begin(WIDTH, HEIGHT);
        create_times[index] = time_now_nanoseconds() - start;
    }
    uint64_t create_time = median(create_times, CREATE_COUNT);
    printf(
        "measure: platform_create with shader compilation, headless %ux%u, repeated in one process: %.1f ms (median of %u)\n",
        WIDTH, HEIGHT, (double)create_time / 1.0e6, CREATE_COUNT);
    // The shaders are compiled by a service of the system, so there is nothing but the clock to
    // judge this by; the limit is where only a creation that hangs gets.
    CHECK(create_time < 60000000000ull);

    atlas = {};
    atlas_texture_create(&atlas.coverage, GLYPH_ATLAS_COVERAGE_WIDTH, GLYPH_ATLAS_HEIGHT_MINIMUM, 1);
    atlas_texture_create(&atlas.color, GLYPH_ATLAS_COLOR_WIDTH, GLYPH_ATLAS_HEIGHT_MINIMUM, 4);
    atlas_paint(0, GLYPH_ATLAS_HEIGHT_MINIMUM);
    // A screen of text: 50 batches of 400 glyph instances of 16 x 32 pixels.
    list_begin(WIDTH, HEIGHT);
    for (uint32_t batch_index = 0; batch_index < 50; batch_index += 1) {
        list_add_batch({0, (float)(batch_index * 32), WIDTH, 32});
        for (uint32_t index = 0; index < 400; index += 1) {
            float atlas_x = (float)((index * 16) % (GLYPH_ATLAS_COVERAGE_WIDTH - 16));
            list_add_instance(DrawKind::Glyph, {(float)((index % 160) * 16), (float)(batch_index * 32), 16, 32}, atlas_x, 0,
                              {220, 220, 220, 255});
        }
    }
    uint64_t arena_mark = arena.used_size;
    frame_render(BACKGROUND, WIDTH, HEIGHT);
    arena_rewind(&arena, arena_mark);
    uint64_t render_times[ROUND_COUNT];
    uint64_t encode_times[ROUND_COUNT];
    // What a CHECK judges: the processor time the calling thread spent in platform_render, which
    // is the encoding and not the wait for the GPU.
    uint64_t thread_times[ROUND_COUNT];
    for (uint32_t round = 0; round < ROUND_COUNT; round += 1) {
        TestTimes start = test_times_now();
        platform_render(&list, &atlas, BACKGROUND);
        TestTimes times = test_times_since(start);
        render_times[round] = times.clock_nanoseconds;
        thread_times[round] = times.thread_nanoseconds;
        encode_times[round] = platform_test_render_encode_nanoseconds();
    }
    uint64_t encode_time = median(encode_times, ROUND_COUNT);
    printf(
        "measure: platform_render, 20000 instances in 50 batches, %ux%u: %.3f ms on the calling thread until the frame is committed, "
        "%.3f ms until the GPU has finished it (medians of %u)\n",
        WIDTH, HEIGHT, (double)encode_time / 1.0e6, (double)median(render_times, ROUND_COUNT) / 1.0e6, ROUND_COUNT);
    CHECK(median(thread_times, ROUND_COUNT) < 100000000ull);

    list_begin(WIDTH, HEIGHT);
    uint64_t idle_times[ROUND_COUNT];
    uint64_t update_times[ROUND_COUNT];
    for (uint32_t round = 0; round < ROUND_COUNT; round += 1) {
        platform_render(&list, &atlas, BACKGROUND);
        idle_times[round] = platform_test_render_encode_nanoseconds();
        atlas.coverage.changed_start_x = 1000;
        atlas.coverage.changed_end_x = 1256;
        atlas.coverage.changed_start_y = 0;
        atlas.coverage.changed_end_y = 256;
        uint64_t thread_start = test_thread_time_nanoseconds();
        platform_render(&list, &atlas, BACKGROUND);
        thread_times[round] = test_thread_time_nanoseconds() - thread_start;
        update_times[round] = platform_test_render_encode_nanoseconds();
    }
    uint64_t idle_time = median(idle_times, ROUND_COUNT);
    uint64_t update_time = median(update_times, ROUND_COUNT);
    printf(
        "measure: atlas update of 256 x 256 coverage texels: %.3f ms (an empty frame with it %.3f ms, without %.3f ms, medians of %u)\n",
        (double)(update_time > idle_time ? update_time - idle_time : 0) / 1.0e6, (double)update_time / 1.0e6,
        (double)idle_time / 1.0e6, ROUND_COUNT);
    CHECK(median(thread_times, ROUND_COUNT) < 100000000ull);

    uint64_t start = time_now_nanoseconds();
    atlas.coverage.changed_end_x = GLYPH_ATLAS_COVERAGE_WIDTH;
    atlas.coverage.changed_end_y = GLYPH_ATLAS_HEIGHT_MINIMUM;
    platform_render(&list, &atlas, BACKGROUND);
    printf("measure: atlas update of a whole %u x %u coverage texture: %.3f ms\n", GLYPH_ATLAS_COVERAGE_WIDTH,
           GLYPH_ATLAS_HEIGHT_MINIMUM, milliseconds_since(start));
    platform_destroy();
}

// The first platform_create of the process pays for what later ones find prepared.
static void test_first_create() {
    uint64_t start = time_now_nanoseconds();
    platform_begin(2560, 1600);
    printf("measure: first platform_create of the process with shader compilation, headless 2560x1600: %.1f ms\n",
           milliseconds_since(start));
    platform_destroy();
}

int main() {
    arena = arena_create(1ull << 30);
    list.instances = array_create<DrawInstance>(DRAW_INSTANCE_LIMIT);
    list.batches = array_create<DrawBatch>(DRAW_BATCH_LIMIT);

    test_first_create();
    test_create_refuses_bad_options();
    test_frame_before_rendering();
    test_empty_list();
    test_solid_rectangles();
    test_clip();
    test_instance_order();
    test_translucent_rectangles();
    test_glyphs();
    test_color_glyphs();
    test_atlas_update();
    test_atlas_growth();
    test_atlas_real_size();
    test_unusable_input();
    test_frame_sizes();
    test_many_instances();
    test_instance_limit();
    test_save_frame();
    test_measurements();

    array_destroy(&list.instances);
    array_destroy(&list.batches);
    arena_destroy(&arena);
    return test_finish("platform_render");
}
