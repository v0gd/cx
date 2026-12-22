#include <cstdio>
#include <mach/mach.h>
#include <sys/mman.h>
#include <unistd.h>

#include "base/string.h"
#include "platform/platform.h"
#include "render/draw.h"
#include "render/glyph_atlas.h"
#include "test.h"

// Frames built with the real draw list and glyph atlas, rendered headless. Two oracles:
// a software rasterizer that applies the formulas of render/draw.h to the list and to the atlas
// textures as the atlas holds them in memory, and a comparison of the renderer's whole copy of a
// texture, shown texel by texel in frames, with that memory.

constexpr uint32_t FRAME_WIDTH = 2048;
constexpr uint32_t FRAME_HEIGHT = 1024;
constexpr Color BACKGROUND = {24, 32, 48, 255};
constexpr Color BLACK = {0, 0, 0, 255};
constexpr Color WHITE = {255, 255, 255, 255};

static Arena arena;
static DrawList list;
static DrawList tile_list;
static GlyphAtlas atlas;

static void platform_begin() {
    PlatformOptions options = {};
    options.is_headless = true;
    options.headless_width = FRAME_WIDTH;
    options.headless_height = FRAME_HEIGHT;
    options.headless_scale_factor = 2.0f;
    CHECK(platform_create(&options));
}

static String text_of_code_point(uint32_t code_point, uint8_t *bytes) {
    if (code_point < 0x10000) {
        bytes[0] = (uint8_t)(0xE0 | (code_point >> 12));
        bytes[1] = (uint8_t)(0x80 | ((code_point >> 6) & 0x3F));
        bytes[2] = (uint8_t)(0x80 | (code_point & 0x3F));
        return {bytes, 3};
    }
    bytes[0] = (uint8_t)(0xF0 | (code_point >> 18));
    bytes[1] = (uint8_t)(0x80 | ((code_point >> 12) & 0x3F));
    bytes[2] = (uint8_t)(0x80 | ((code_point >> 6) & 0x3F));
    bytes[3] = (uint8_t)(0x80 | (code_point & 0x3F));
    return {bytes, 4};
}

// "A pixel belongs to a rectangle ... when its center lies inside it, from the left and top edges
// up to, but not including, the right and bottom ones, which are x + width and y + height as float
// adds them."
static bool span_has_pixel(float start, float size, uint32_t pixel) {
    float center = (float)pixel + 0.5f;
    float end = start + size;
    return center >= start && center < end;
}

static bool pixel_is_drawn(float start, float size, float clip_start, float clip_size, uint32_t pixel) {
    return span_has_pixel(start, size, pixel) && span_has_pixel(clip_start, clip_size, pixel);
}

static uint8_t byte_of(double value) {
    return (uint8_t)clamp(__builtin_floor(value * 255.0 + 0.5), 0.0, 255.0);
}

// The frame the formulas of render/draw.h give for `drawn`, as rows of BGRA pixels from the top.
static uint8_t *software_render(const DrawList *drawn, Color background) {
    uint8_t *pixels = arena_allocate(&arena, (uint64_t)FRAME_WIDTH * FRAME_HEIGHT * 4, 16);
    for (uint64_t index = 0; index < (uint64_t)FRAME_WIDTH * FRAME_HEIGHT; index += 1) {
        pixels[index * 4 + 0] = background.blue;
        pixels[index * 4 + 1] = background.green;
        pixels[index * 4 + 2] = background.red;
        pixels[index * 4 + 3] = 255;
    }
    for (uint64_t batch_index = 0; batch_index < drawn->batches.count; batch_index += 1) {
        const DrawBatch *batch = &drawn->batches.items[batch_index];
        for (uint32_t offset = 0; offset < batch->instance_count; offset += 1) {
            const DrawInstance *instance = &drawn->instances.items[batch->first_instance + offset];
            // The pixels of the instance inside the clip: a run of columns and a run of rows.
            uint32_t first_x = (uint32_t)clamp(instance->x - 1.0f, 0.0f, (float)FRAME_WIDTH);
            uint32_t first_y = (uint32_t)clamp(instance->y - 1.0f, 0.0f, (float)FRAME_HEIGHT);
            uint32_t end_x = (uint32_t)clamp(instance->x + instance->width + 1.0f, 0.0f, (float)FRAME_WIDTH);
            uint32_t end_y = (uint32_t)clamp(instance->y + instance->height + 1.0f, 0.0f, (float)FRAME_HEIGHT);
            while (first_x < end_x &&
                   !pixel_is_drawn(instance->x, instance->width, batch->clip.x, batch->clip.width, first_x))
                first_x += 1;
            while (first_x < end_x &&
                   !pixel_is_drawn(instance->x, instance->width, batch->clip.x, batch->clip.width, end_x - 1))
                end_x -= 1;
            while (first_y < end_y &&
                   !pixel_is_drawn(instance->y, instance->height, batch->clip.y, batch->clip.height, first_y))
                first_y += 1;
            while (first_y < end_y &&
                   !pixel_is_drawn(instance->y, instance->height, batch->clip.y, batch->clip.height, end_y - 1))
                end_y -= 1;
            double alpha = instance->color.alpha / 255.0;
            double color[4] = {instance->color.blue / 255.0 * alpha, instance->color.green / 255.0 * alpha,
                               instance->color.red / 255.0 * alpha, alpha};
            for (uint32_t y = first_y; y < end_y; y += 1) {
                uint64_t texel_y = (uint64_t)((double)instance->atlas_y + ((double)y + 0.5 - (double)instance->y));
                uint8_t *pixel = pixels + ((uint64_t)y * FRAME_WIDTH + first_x) * 4;
                for (uint32_t x = first_x; x < end_x; x += 1, pixel += 4) {
                    uint64_t texel_x = (uint64_t)((double)instance->atlas_x + ((double)x + 0.5 - (double)instance->x));
                    double source[4] = {color[0], color[1], color[2], color[3]};
                    if (instance->kind == DrawKind::Glyph) {
                        uint8_t coverage = atlas.coverage.pixels[texel_y * atlas.coverage.width + texel_x];
                        // Nothing over the pixel leaves the pixel.
                        if (coverage == 0) continue;
                        for (double &channel : source) channel *= coverage / 255.0;
                    } else if (instance->kind == DrawKind::ColorGlyph) {
                        const uint8_t *texel = atlas.color.pixels + (texel_y * atlas.color.width + texel_x) * 4;
                        for (uint32_t channel = 0; channel < 4; channel += 1)
                            source[channel] = texel[channel] / 255.0 * alpha;
                    }
                    for (uint32_t channel = 0; channel < 4; channel += 1) {
                        pixel[channel] = byte_of(source[channel] + pixel[channel] / 255.0 * (1.0 - source[3]));
                    }
                }
            }
        }
    }
    return pixels;
}

static uint8_t *frame_read() {
    uint8_t *pixels = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    bool is_read = platform_read_frame(&arena, &pixels, &width, &height);
    CHECK(is_read && width == FRAME_WIDTH && height == FRAME_HEIGHT);
    return is_read ? pixels : nullptr;
}

static bool texture_changes_are_empty(const AtlasTexture *texture) {
    return texture->changed_start_x == texture->changed_end_x && texture->changed_start_y == texture->changed_end_y;
}

// Whether platform_render left a texture as the atlas keeps it, apart from the changed rectangle,
// which it has to reset.
static bool texture_is_untouched(const AtlasTexture *texture, const AtlasTexture *before) {
    return texture->pixels == before->pixels && texture->width == before->width && texture->height == before->height &&
           texture->height_limit == before->height_limit && texture->texel_size == before->texel_size &&
           texture->shelf_x == before->shelf_x && texture->shelf_y == before->shelf_y &&
           texture->shelf_height == before->shelf_height && texture->discarded_height == before->discarded_height;
}

// Renders `list` with the atlas and returns the number of pixels that differ from the software
// frame by more than one unit of rounding.
static uint64_t scene_render() {
    uint64_t arena_mark = arena.used_size;
    AtlasTexture coverage_before = atlas.coverage;
    AtlasTexture color_before = atlas.color;
    platform_render(&list, &atlas, BACKGROUND);
    CHECK(texture_changes_are_empty(&atlas.coverage) && texture_changes_are_empty(&atlas.color));
    CHECK(texture_is_untouched(&atlas.coverage, &coverage_before) && texture_is_untouched(&atlas.color, &color_before));
    uint8_t *frame = frame_read();
    uint8_t *expected = software_render(&list, BACKGROUND);
    uint64_t wrong_count = 0;
    for (uint64_t index = 0; frame != nullptr && index < (uint64_t)FRAME_WIDTH * FRAME_HEIGHT * 4; index += 1) {
        int32_t difference = (int32_t)frame[index] - (int32_t)expected[index];
        if (difference > 1 || difference < -1) wrong_count += 1;
    }
    arena_rewind(&arena, arena_mark);
    return frame == nullptr ? UINT64_MAX : wrong_count;
}

// Shows every texel of the renderer's copy of a texture, one frame-sized tile at a time and
// without handing over the atlas, so that nothing is copied now, and counts the texels that differ
// from the atlas's memory. White coverage over black is the coverage itself; a color texel over
// black is its premultiplied color, and over white that color plus what its alpha lets through.
static uint64_t texture_wrong_texel_count(const AtlasTexture *texture, DrawKind kind) {
    uint64_t wrong_count = 0;
    for (uint32_t tile_y = 0; tile_y < texture->height; tile_y += FRAME_HEIGHT) {
        for (uint32_t tile_x = 0; tile_x < texture->width; tile_x += FRAME_WIDTH) {
            uint32_t tile_width = minimum(FRAME_WIDTH, texture->width - tile_x);
            uint32_t tile_height = minimum(FRAME_HEIGHT, texture->height - tile_y);
            array_clear(&tile_list.instances);
            array_clear(&tile_list.batches);
            *array_append(&tile_list.batches) = {{0, 0, (float)FRAME_WIDTH, (float)FRAME_HEIGHT}, 0, 1};
            *array_append(&tile_list.instances) = {
                0, 0, (float)tile_width, (float)tile_height, (float)tile_x, (float)tile_y, WHITE, kind};
            for (uint32_t pass = 0; pass < (kind == DrawKind::ColorGlyph ? 2u : 1u); pass += 1) {
                uint64_t arena_mark = arena.used_size;
                platform_render(&tile_list, nullptr, pass == 0 ? BLACK : WHITE);
                uint8_t *frame = frame_read();
                if (frame == nullptr) return UINT64_MAX;
                for (uint32_t y = 0; y < tile_height; y += 1) {
                    const uint8_t *row = frame + (uint64_t)y * FRAME_WIDTH * 4;
                    const uint8_t *texels =
                        texture->pixels + ((uint64_t)(tile_y + y) * texture->width + tile_x) * texture->texel_size;
                    for (uint32_t x = 0; x < tile_width; x += 1) {
                        const uint8_t *pixel = row + (uint64_t)x * 4;
                        bool is_right = false;
                        if (kind == DrawKind::Glyph) {
                            is_right = pixel[0] == texels[x] && pixel[1] == texels[x] && pixel[2] == texels[x];
                        } else {
                            const uint8_t *texel = texels + (uint64_t)x * 4;
                            uint32_t through = pass == 0 ? 0 : 255u - texel[3];
                            is_right = pixel[0] == texel[0] + through && pixel[1] == texel[1] + through &&
                                       pixel[2] == texel[2] + through;
                        }
                        if (!is_right) wrong_count += 1;
                    }
                }
                arena_rewind(&arena, arena_mark);
            }
        }
    }
    return wrong_count;
}

static uint64_t textures_wrong_texel_count() {
    uint64_t coverage_count = texture_wrong_texel_count(&atlas.coverage, DrawKind::Glyph);
    uint64_t color_count = texture_wrong_texel_count(&atlas.color, DrawKind::ColorGlyph);
    if (coverage_count != 0 || color_count != 0) {
        printf(
            "  the renderer's textures differ from the atlas: %llu coverage texels of %u x %u, %llu color texels of %u x %u\n",
            (unsigned long long)coverage_count, atlas.coverage.width, atlas.coverage.height, (unsigned long long)color_count,
            atlas.color.width, atlas.color.height);
    }
    return coverage_count + color_count;
}

static uint32_t texture_used_height(const AtlasTexture *texture) {
    return texture->shelf_y + texture->shelf_height;
}

static void scene_begin() {
    glyph_atlas_begin_frame(&atlas, UINT64_MAX);
    draw_list_begin(&list, (float)FRAME_WIDTH, (float)FRAME_HEIGHT);
    draw_list_add_rectangle(&list, {0, 0, (float)FRAME_WIDTH, atlas.cell_height}, {70, 80, 100, 255});
    draw_list_add_rectangle(&list, {100, 40, 900, 500}, {200, 60, 40, 90});
}

// Places wide clusters number `first` to `first + count` of a row of code points, cell by cell
// over the frame and over each other, in changing colors and styles.
static void scene_add_wide_clusters(uint32_t first_code_point, uint32_t first, uint32_t count) {
    uint32_t column_count = maximum(FRAME_WIDTH / (2 * (uint32_t)atlas.cell_width), 1u);
    uint32_t row_count = maximum(FRAME_HEIGHT / (uint32_t)atlas.cell_height, 1u);
    for (uint32_t index = first; index < first + count; index += 1) {
        uint8_t bytes[4];
        float x = (float)(index % column_count) * 2.0f * atlas.cell_width;
        float y = (float)(index / column_count % row_count) * atlas.cell_height;
        Color color = {(uint8_t)(index * 37), (uint8_t)(255 - index * 11), (uint8_t)(index * 5 + 90),
                       (uint8_t)(index % 5 == 0 ? 140 : 255)};
        draw_list_add_cluster(&list, &atlas, x, y, text_of_code_point(first_code_point + index, bytes), 2,
                              (FontStyle)(index / 7 % 4), color);
    }
}

constexpr uint32_t IDEOGRAPH_FIRST = 0x4E00;
constexpr uint32_t EMOJI_FIRST = 0x1F600;

// One row of cells from valid UTF-8: every code point is a cluster, of two cells from U+2E80 on.
static void scene_add_line(float x, float y, String text, FontStyle style, Color color) {
    uint64_t offset = 0;
    while (offset < text.size) {
        uint8_t lead = text.data[offset];
        uint64_t size = lead < 0x80 ? 1 : (lead < 0xE0 ? 2 : (lead < 0xF0 ? 3 : 4));
        uint32_t cell_count = lead >= 0xF0 || (lead >= 0xE2 && !(lead == 0xE2 && text.data[offset + 1] < 0xBA)) ? 2 : 1;
        draw_list_add_cluster(&list, &atlas, x, y, {text.data + offset, size}, cell_count, style, color);
        x += (float)cell_count * atlas.cell_width;
        offset += size;
    }
}

// Text as an editor draws it: rows of ASCII in the four styles, wide clusters, emoji, a selection
// behind and a translucent popup in front, and clips that cut glyphs.
static void test_text_frames() {
    platform_begin();
    glyph_atlas_create(&atlas, {}, 13.0f, 2.0f, 1.0f);
    String lines[] = {
        string_literal("static uint64_t texture_wrong_texel_count(const AtlasTexture *texture, DrawKind kind) {"),
        string_literal("    return a < b ? a : b;   // 0123456789 !\"#$%&'()*+,-./:;<=>?@[\\]^_`{|}~"),
        string_literal(
            "Gr\xC3\xBC\xC3\x9F"
            "e, na\xC3\xAFve caf\xC3\xA9, \xCE\xB1\xCE\xB2\xCE\xB3, \xD0\xB6\xD0\xB8\xD0\xB7\xD0\xBD\xD1\x8C, "
            "\xE4\xBD\xA0\xE5\xA5\xBD\xE4\xB8\x96\xE7\x95\x8C, \xF0\x9F\x99\x82\xF0\x9F\x9A\x80\xF0\x9F\x8C\x8D."),
    };
    for (uint32_t round = 0; round < 3; round += 1) {
        scene_begin();
        for (uint32_t row = 0; row < 24; row += 1) {
            float y = (float)(row + 1) * atlas.cell_height;
            Color color = {(uint8_t)(200 + row * 2), (uint8_t)(210 - row * 6), (uint8_t)(120 + row * 5),
                           (uint8_t)(row % 6 == 5 ? 128 : 255)};
            if (row % 4 == 1)
                draw_list_add_rectangle(&list, {atlas.cell_width * 4, y, atlas.cell_width * 30, atlas.cell_height},
                                        {40, 90, 200, 255});
            // A clip that cuts through cells and rows.
            Rectangle cutting_clip = {atlas.cell_width * 2.0f + 5.0f, y + 7.0f, atlas.cell_width * 40.0f + 3.0f,
                                      atlas.cell_height - 11.0f};
            if (row % 5 == 2) draw_list_push_clip(&list, cutting_clip);
            scene_add_line(atlas.cell_width * (float)(row % 3), y, lines[row % 3], (FontStyle)(row % 4), color);
            if (row % 5 == 2) draw_list_pop_clip(&list);
        }
        // More in every round, so that the second and third frames update textures that are kept.
        scene_add_wide_clusters(IDEOGRAPH_FIRST, 0, 60 + round * 400);
        scene_add_wide_clusters(EMOJI_FIRST, 0, 8 + round * 20);
        draw_list_push_clip(&list, {300, 200, 1200, 600});
        draw_list_add_rectangle(&list, {0, 0, (float)FRAME_WIDTH, (float)FRAME_HEIGHT}, {250, 250, 240, 200});
        draw_list_add_border(&list, {300, 200, 1200, 600}, atlas.stroke_thickness, {10, 10, 10, 255});
        scene_add_line(330, 230, lines[0], FontStyle::Bold, {20, 20, 20, 255});
        draw_list_pop_clip(&list);
        CHECK(!list.is_truncated && !atlas.is_full && !atlas.is_frame_incomplete);
        CHECK(list.instances.count > 1000 && list.batches.count > 5);
        CHECK(scene_render() == 0);
        CHECK(textures_wrong_texel_count() == 0);
        // The same frame again copies nothing and shows the same.
        CHECK(scene_render() == 0);
    }
    CHECK(atlas.color.shelf_x > 0);
    glyph_atlas_destroy(&atlas);
    platform_destroy();
}

// Glyphs arrive over many frames; the coverage texture doubles several times while the renderer
// keeps its copy in step: a new texture when the height changed, the changed rectangle otherwise.
static void test_texture_growth() {
    platform_begin();
    glyph_atlas_create(&atlas, {}, 40.0f, 2.0f, 1.0f);
    uint32_t cluster_count = 0;
    uint32_t growth_count = 0;
    uint32_t kept_update_count = 0;
    uint64_t wrong_pixel_count = 0;
    uint64_t wrong_texel_count = 0;
    while (atlas.coverage.height < 1024 && cluster_count < 20000) {
        uint32_t height_before = atlas.coverage.height;
        scene_begin();
        // What the frame before showed, and some more.
        scene_add_wide_clusters(IDEOGRAPH_FIRST, cluster_count >= 40 ? cluster_count - 40 : 0, 40 + 53);
        scene_add_wide_clusters(EMOJI_FIRST, cluster_count / 53, 3);
        cluster_count += 53;
        bool has_grown = atlas.coverage.height != height_before;
        wrong_pixel_count += scene_render();
        if (has_grown) {
            growth_count += 1;
            wrong_texel_count += textures_wrong_texel_count();
        } else {
            kept_update_count += 1;
        }
    }
    CHECK(growth_count >= 2 && kept_update_count >= 4);
    CHECK(wrong_pixel_count == 0 && wrong_texel_count == 0);
    CHECK(textures_wrong_texel_count() == 0);
    CHECK(!atlas.is_full && atlas.coverage.discarded_height == 0);
    glyph_atlas_destroy(&atlas);
    platform_destroy();
}

static uint32_t emoji_fill(uint32_t first, uint32_t limit) {
    uint32_t count = 0;
    for (; count < limit; count += 1) {
        uint8_t bytes[4];
        AtlasGlyph glyph =
            glyph_atlas_get(&atlas, text_of_code_point(EMOJI_FIRST + first + count, bytes), 2, FontStyle::Regular);
        if (glyph.is_left_out) break;
    }
    return count;
}

// The atlas runs full and discards. The renderer's coverage texture keeps its height across the
// discard, because the atlas grows back to it before the next frame is rendered: the rows that
// held glyphs before and are empty now have to arrive through the changed rectangle alone.
static void test_discard_and_full_atlas() {
    platform_begin();
    glyph_atlas_create(&atlas, {}, FONT_SIZE_MAXIMUM, GLYPH_ATLAS_SCALE_FACTOR_MAXIMUM, 1.0f);
    constexpr uint32_t KEPT_HEIGHT = 2048;

    // Ideographs until the coverage texture is KEPT_HEIGHT high and used far beyond half of that.
    scene_begin();
    uint32_t ideograph_count = 0;
    while (ideograph_count < 2000 &&
           !(atlas.coverage.height == KEPT_HEIGHT && texture_used_height(&atlas.coverage) > KEPT_HEIGHT / 4 * 3)) {
        scene_add_wide_clusters(IDEOGRAPH_FIRST, ideograph_count, 1);
        ideograph_count += 1;
    }
    uint32_t used_height_before = texture_used_height(&atlas.coverage);
    CHECK(atlas.coverage.height == KEPT_HEIGHT && used_height_before > KEPT_HEIGHT / 4 * 3 && !atlas.is_full);
    CHECK(scene_render() == 0);
    CHECK(textures_wrong_texel_count() == 0);

    // A frame that asks for more emoji than the color texture can ever hold: what fits is drawn,
    // the rest is left out, and the frame is not worth repeating.
    scene_begin();
    scene_add_wide_clusters(IDEOGRAPH_FIRST, 0, ideograph_count);
    uint32_t emoji_count = emoji_fill(0, 200);
    CHECK(emoji_count >= 4 && emoji_count < 200 && atlas.is_full);
    CHECK(atlas.color.height == GLYPH_ATLAS_COLOR_HEIGHT_LIMIT);
    scene_add_wide_clusters(EMOJI_FIRST, 0, emoji_count + 3);
    CHECK(!glyph_atlas_needs_another_frame(&atlas));
    CHECK(scene_render() == 0);
    CHECK(textures_wrong_texel_count() == 0);

    // A frame with other content that still does not fit: the next one discards. This frame is not
    // rendered, so the renderer never sees the textures at their smallest height.
    glyph_atlas_begin_frame(&atlas, UINT64_MAX);
    CHECK(emoji_fill(emoji_count, 1) == 0 && atlas.is_full && glyph_atlas_needs_another_frame(&atlas));
    scene_begin();
    CHECK(atlas.glyph_count == 0 && atlas.coverage.height == GLYPH_ATLAS_HEIGHT_MINIMUM &&
          atlas.coverage.discarded_height == used_height_before);
    uint32_t refilled_count = 0;
    while (refilled_count < 2000 && atlas.coverage.height < KEPT_HEIGHT) {
        scene_add_wide_clusters(IDEOGRAPH_FIRST, 5000 + refilled_count, 1);
        refilled_count += 1;
    }
    scene_add_wide_clusters(EMOJI_FIRST, emoji_count, 1);
    uint32_t used_height = texture_used_height(&atlas.coverage);
    CHECK(atlas.coverage.height == KEPT_HEIGHT && used_height < used_height_before);
    // Everything the renderer has to learn about lies in the changed rectangle.
    CHECK(atlas.coverage.changed_start_y == 0 && atlas.coverage.changed_end_y == used_height_before);
    CHECK(scene_render() == 0);
    CHECK(textures_wrong_texel_count() == 0);

    // Up to the limit of the coverage texture and beyond it, frame by frame.
    uint64_t wrong_pixel_count = 0;
    uint32_t frame_count = 0;
    for (; frame_count < 200 && !atlas.is_full; frame_count += 1) {
        scene_begin();
        scene_add_wide_clusters(IDEOGRAPH_FIRST, 5000 + refilled_count - 10, 50);
        refilled_count += 40;
        wrong_pixel_count += scene_render();
    }
    CHECK(atlas.is_full && atlas.coverage.height == GLYPH_ATLAS_COVERAGE_HEIGHT_LIMIT && wrong_pixel_count == 0);
    CHECK(glyph_atlas_needs_another_frame(&atlas));
    CHECK(textures_wrong_texel_count() == 0);
    // The discard that follows, from the highest texture to the lowest in one frame.
    scene_begin();
    scene_add_wide_clusters(IDEOGRAPH_FIRST, 9000, 30);
    scene_add_wide_clusters(EMOJI_FIRST, 100, 2);
    CHECK(!atlas.is_full && atlas.coverage.height < GLYPH_ATLAS_COVERAGE_HEIGHT_LIMIT);
    CHECK(scene_render() == 0);
    CHECK(textures_wrong_texel_count() == 0);
    glyph_atlas_destroy(&atlas);
    platform_destroy();
}

// The bytes of the pages of a texture's memory that the process has read or written.
static uint64_t texture_touched_size(const AtlasTexture *texture) {
    uint64_t page_size = (uint64_t)getpagesize();
    uint64_t start = (uint64_t)texture->pixels / page_size * page_size;
    uint64_t end = (uint64_t)texture->pixels + (uint64_t)texture->width * texture->height * texture->texel_size;
    uint64_t touched_size = 0;
    for (uint64_t address = start; address < end; address += page_size) {
        char is_in_memory = 0;
        if (mincore((void *)address, page_size, &is_in_memory) != 0 || (is_in_memory & MINCORE_INCORE) != 0)
            touched_size += page_size;
    }
    return touched_size;
}

static double footprint_megabytes() {
    task_vm_info_data_t info;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) != KERN_SUCCESS) return 0.0;
    return (double)info.phys_footprint / 1048576.0;
}

// A texture that holds no glyph, the color texture of whoever writes no emoji, takes no memory:
// the renderer makes no copy of it and reads none of it. Its copy comes with the first glyph, and
// with a new renderer when the texture holds glyphs but nothing in it changed.
static void test_texture_without_glyphs() {
    double footprint_before = footprint_megabytes();
    platform_begin();
    glyph_atlas_create(&atlas, {}, 13.0f, 2.0f, 1.0f);
    String plain_line = string_literal("A window with no document");
    String emoji_line = string_literal("\xF0\x9F\x99\x82 and \xF0\x9F\x9A\x80");
    scene_begin();
    scene_add_line(atlas.cell_width, atlas.cell_height, plain_line, FontStyle::Regular, WHITE);
    CHECK(scene_render() == 0);
    CHECK(atlas.coverage.shelf_x > 0 && atlas.color.shelf_x == 0 && atlas.color.shelf_y == 0);
    uint64_t color_size = (uint64_t)atlas.color.width * atlas.color.height * 4;
    uint64_t touched_size = texture_touched_size(&atlas.color);
    CHECK(touched_size == 0);
    printf("measure: the first frame of %u x %u without a color glyph: footprint %.1f MB (%.1f MB before the renderer), "
           "%.2f of %.2f MB of the color texture touched\n",
           FRAME_WIDTH, FRAME_HEIGHT, footprint_megabytes(), footprint_before, (double)touched_size / 1048576.0,
           (double)color_size / 1048576.0);
    CHECK(textures_wrong_texel_count() == 0);

    scene_begin();
    scene_add_line(atlas.cell_width, atlas.cell_height, emoji_line, FontStyle::Regular, WHITE);
    CHECK(atlas.color.shelf_x > 0);
    CHECK(scene_render() == 0);
    CHECK(textures_wrong_texel_count() == 0);

    platform_destroy();
    platform_begin();
    scene_begin();
    scene_add_line(atlas.cell_width, atlas.cell_height, emoji_line, FontStyle::Regular, WHITE);
    CHECK(texture_changes_are_empty(&atlas.color) && texture_changes_are_empty(&atlas.coverage));
    CHECK(scene_render() == 0);
    CHECK(textures_wrong_texel_count() == 0);
    glyph_atlas_destroy(&atlas);
    platform_destroy();
}

int main() {
    arena = arena_create(1ull << 29);
    draw_list_create(&list);
    tile_list.instances = array_create<DrawInstance>(4);
    tile_list.batches = array_create<DrawBatch>(4);

    test_texture_without_glyphs();
    test_text_frames();
    test_texture_growth();
    test_discard_and_full_atlas();

    array_destroy(&tile_list.instances);
    array_destroy(&tile_list.batches);
    draw_list_destroy(&list);
    arena_destroy(&arena);
    return test_finish("platform_atlas");
}
