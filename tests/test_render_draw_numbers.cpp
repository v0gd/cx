#include <cstdio>
#include <math.h>

#include "base/string.h"
#include "render/draw.h"
#include "test.h"
#include "text/utf8.h"

// The draw list against a model that is written from draw.h alone and counts in whole pixels:
// random frames of rectangles, borders, clips and clusters whose numbers are often ones that
// floats handle badly, in small frames and in the far corner of the largest one.

constexpr int64_t WINDOW_WIDTH = 24;
constexpr int64_t WINDOW_HEIGHT = 16;
constexpr int64_t PIXEL_FAR_AWAY = 1ll << 26;   // beyond every frame

struct PixelArea {
    int64_t left;
    int64_t top;
    int64_t right;
    int64_t bottom;
};

static bool pixel_area_is_empty(PixelArea area) {
    return area.left >= area.right || area.top >= area.bottom;
}

static PixelArea pixel_area_intersect(PixelArea a, PixelArea b) {
    PixelArea area = {maximum(a.left, b.left), maximum(a.top, b.top), minimum(a.right, b.right),
                      minimum(a.bottom, b.bottom)};
    return pixel_area_is_empty(area) ? PixelArea{} : area;
}

// The first pixel whose center lies at or after an edge that is a number.
static int64_t model_first_pixel(double edge) {
    if (edge >= (double)PIXEL_FAR_AWAY) return PIXEL_FAR_AWAY;
    if (edge <= -(double)PIXEL_FAR_AWAY) return -PIXEL_FAR_AWAY;
    double whole = floor(edge);
    return (int64_t)whole + (whole + 0.5 < edge ? 1 : 0);
}

// The pixels whose centers lie between the edges; none when an edge is not a number.
static PixelArea model_pixels_between(double left, double top, double right, double bottom) {
    if (isnan(left) || isnan(top) || isnan(right) || isnan(bottom)) return {};
    PixelArea area = {model_first_pixel(left), model_first_pixel(top), model_first_pixel(right),
                      model_first_pixel(bottom)};
    return pixel_area_is_empty(area) ? PixelArea{} : area;
}

static PixelArea model_rectangle_pixels(Rectangle rectangle) {
    // The right and bottom edges "as float adds them".
    float right = rectangle.x + rectangle.width;
    float bottom = rectangle.y + rectangle.height;
    return model_pixels_between(rectangle.x, rectangle.y, right, bottom);
}

static int64_t model_frame_size(float size) {
    if (!(size >= 1.0f)) return 0;
    return (int64_t)floor(minimum((double)size, (double)DRAW_FRAME_SIZE_LIMIT));
}

// How often each pixel of two windows of the frame, at its top-left and at its bottom-right corner,
// is covered by a rectangle instance.
struct Coverage {
    int64_t window_x[2];
    int64_t window_y[2];
    uint16_t counts[2][WINDOW_WIDTH * WINDOW_HEIGHT];
};

static void coverage_add(Coverage *coverage, PixelArea area, PixelArea hole) {
    for (uint32_t window = 0; window < 2; window += 1) {
        for (int64_t row = 0; row < WINDOW_HEIGHT; row += 1) {
            for (int64_t column = 0; column < WINDOW_WIDTH; column += 1) {
                int64_t x = coverage->window_x[window] + column;
                int64_t y = coverage->window_y[window] + row;
                bool is_in_area = x >= area.left && x < area.right && y >= area.top && y < area.bottom;
                bool is_in_hole = x >= hole.left && x < hole.right && y >= hole.top && y < hole.bottom;
                if (is_in_area && !is_in_hole) coverage->counts[window][row * WINDOW_WIDTH + column] += 1;
            }
        }
    }
}

struct Model {
    PixelArea frame;
    PixelArea clips[DRAW_CLIP_DEPTH_LIMIT];
    uint32_t clip_depth;
    uint32_t ignored_push_count;
    bool is_truncated;
    Coverage coverage;
};

static PixelArea model_clip(const Model *model) {
    return model->clip_depth > 0 ? model->clips[model->clip_depth - 1] : model->frame;
}

static void model_add_border(const Model *model, Rectangle rectangle, float thickness, Coverage *coverage) {
    if (!(thickness > 0.0f)) return;
    PixelArea area = pixel_area_intersect(model_rectangle_pixels(rectangle), model_clip(model));
    // The inner edges as float adds them, like the outer ones: near 2^23 pixels a float has no
    // room for half a pixel, and an exact sum would put the edge a pixel away from where float does.
    float right = rectangle.x + rectangle.width;
    float bottom = rectangle.y + rectangle.height;
    float inner_left = rectangle.x + thickness;
    float inner_top = rectangle.y + thickness;
    float inner_right = right - thickness;
    float inner_bottom = bottom - thickness;
    PixelArea hole = {};
    if (inner_left < inner_right && inner_top < inner_bottom) {
        hole = model_pixels_between(inner_left, inner_top, inner_right, inner_bottom);
    }
    coverage_add(coverage, area, hole);
}

static bool number_is_whole(float value) {
    return floorf(value) == value && fabsf(value) <= DRAW_FRAME_SIZE_LIMIT;
}

// What draw.h says of batches and instances, and the coverage of the rectangle instances.
static bool list_is_valid(const DrawList *list, const Model *model, Coverage *coverage) {
    bool is_valid = true;
    uint64_t instance_count = 0;
    for (uint64_t batch_index = 0; batch_index < list->batches.count; batch_index += 1) {
        const DrawBatch *batch = &list->batches.items[batch_index];
        Rectangle clip = batch->clip;
        is_valid = is_valid && number_is_whole(clip.x) && number_is_whole(clip.y) && number_is_whole(clip.width) &&
                   number_is_whole(clip.height) && clip.x >= 0.0f && clip.y >= 0.0f && clip.width >= 1.0f &&
                   clip.height >= 1.0f && (int64_t)clip.x + (int64_t)clip.width <= model->frame.right &&
                   (int64_t)clip.y + (int64_t)clip.height <= model->frame.bottom;
        is_valid = is_valid && batch->instance_count >= 1 && batch->first_instance == instance_count;
        if (batch_index > 0) {
            Rectangle previous = list->batches.items[batch_index - 1].clip;
            is_valid = is_valid && !(previous.x == clip.x && previous.y == clip.y && previous.width == clip.width &&
                                     previous.height == clip.height);
        }
        if (!is_valid) return false;
        instance_count += batch->instance_count;
        if (instance_count > list->instances.count) return false;
        for (uint32_t index = 0; index < batch->instance_count; index += 1) {
            const DrawInstance *instance = &list->instances.items[batch->first_instance + index];
            is_valid = is_valid && number_is_whole(instance->x) && number_is_whole(instance->y) &&
                       number_is_whole(instance->width) && number_is_whole(instance->height) &&
                       instance->width >= 1.0f && instance->height >= 1.0f;
            if (!is_valid) return false;
            if (instance->kind != DrawKind::Rectangle) continue;
            PixelArea area = {(int64_t)instance->x, (int64_t)instance->y,
                              (int64_t)instance->x + (int64_t)instance->width,
                              (int64_t)instance->y + (int64_t)instance->height};
            is_valid = is_valid && area.left >= (int64_t)clip.x && area.top >= (int64_t)clip.y &&
                       area.right <= (int64_t)clip.x + (int64_t)clip.width &&
                       area.bottom <= (int64_t)clip.y + (int64_t)clip.height;
            coverage_add(coverage, area, {});
        }
    }
    return is_valid && instance_count == list->instances.count;
}

static const float SPECIAL_NUMBERS[] = {NAN,        INFINITY,    -INFINITY,     3.0e38f,       -3.0e38f,
                                        1.0e30f,    -1.0e30f,    16777216.0f,   33554432.0f,   -16777216.0f,
                                        8388607.5f, 4194304.25f, 1.0e-40f,      -0.0f,         0.5f,
                                        -0.5f,      16777215.0f, 2147483648.0f, 4294967296.0f, 1.0e19f};

static float random_number(uint64_t *state, float base, uint32_t low_eighths, uint32_t eighth_count) {
    uint64_t pick = random_next(state);
    if (pick % 12 == 0) return SPECIAL_NUMBERS[(pick >> 8) % (sizeof(SPECIAL_NUMBERS) / sizeof(SPECIAL_NUMBERS[0]))];
    float number = base + ((float)((pick >> 8) % eighth_count) - (float)low_eighths) / 8.0f;
    // Sometimes on whole pixels, as most of a user interface is.
    return (pick >> 40) % 3 == 0 ? floorf(number) : number;
}

struct Place {
    float x;
    float y;
};

static Rectangle random_rectangle(uint64_t *state, Place base) {
    return {random_number(state, base.x, 80, 400), random_number(state, base.y, 80, 300),
            random_number(state, 0.0f, 16, 300), random_number(state, 0.0f, 16, 200)};
}

static void test_random_frames() {
    static const float FRAME_SIZES[][2] = {
        {24.0f, 16.0f},           {24.0f, 16.0f},      {40.5f, 30.9f}, {7.0f, 3.0f},   {16777216.0f, 16777216.0f},
        {8388613.0f, 5000000.0f}, {3.0e38f, INFINITY}, {1.0f, 1.0f},   {0.0f, 16.0f},  {NAN, 16.0f},
        {24.0f, -3.0f},           {16777217.0f, 9.0f}, {24.0f, 16.0f}, {30.0f, 20.0f}, {16777216.0f, 40.0f},
        {60.0f, 8388608.0f}};
    static const char *const CLUSTERS[] = {
        "a", "W", "_", " ", "\xC3\x84", "\xE4\xB8\xAD", "\xF0\x9F\x98\x80", "j", "\xE2\x96\x88", ""};
    uint32_t round_count = memory_is_guarded() ? 300 : 3000;
    DrawList list = {};
    draw_list_create(&list);
    GlyphAtlas atlas = {};
    glyph_atlas_create(&atlas, {}, 7.0f, 1.0f, 1.0f);
    int64_t cell_width = (int64_t)atlas.cell_width;
    int64_t cell_height = (int64_t)atlas.cell_height;
    Model *model = (Model *)memory_reserve(sizeof(Model));
    Coverage *coverage = (Coverage *)memory_reserve(sizeof(Coverage));
    Coverage *border_coverage = (Coverage *)memory_reserve(sizeof(Coverage));
    uint32_t fresh_code_point = 0x4E00;
    uint32_t mismatch_count = 0;
    uint64_t instance_total = 0;
    uint64_t covered_total = 0;
    uint64_t glyph_total = 0;
    uint64_t truncated_round_count = 0;

    for (uint64_t seed = 21; seed <= 23; seed += 1) {
        uint64_t state = seed * 0x1234567;
        for (uint32_t round = 0; round < round_count; round += 1) {
            const float *frame_size = FRAME_SIZES[random_next(&state) % (sizeof(FRAME_SIZES) / sizeof(FRAME_SIZES[0]))];
            draw_list_begin(&list, frame_size[0], frame_size[1]);
            glyph_atlas_begin_frame(&atlas, UINT64_MAX);
            *model = {};
            model->frame = {0, 0, model_frame_size(frame_size[0]), model_frame_size(frame_size[1])};
            if (pixel_area_is_empty(model->frame)) model->frame = {};
            model->coverage.window_x[1] = maximum<int64_t>(model->frame.right - WINDOW_WIDTH, 0);
            model->coverage.window_y[1] = maximum<int64_t>(model->frame.bottom - WINDOW_HEIGHT, 0);
            if (list.width != (float)model->frame.right && !pixel_area_is_empty(model->frame)) mismatch_count += 1;
            if (list.height != (float)model->frame.bottom && !pixel_area_is_empty(model->frame)) mismatch_count += 1;
            Place corners[2] = {{0.0f, 0.0f}, {(float)model->coverage.window_x[1], (float)model->coverage.window_y[1]}};
            bool has_deep_clips = random_next(&state) % 5 == 0;

            uint32_t operation_count = 20 + (uint32_t)(random_next(&state) % 40);
            for (uint32_t operation = 0; operation < operation_count; operation += 1) {
                Place base = corners[random_next(&state) % 2];
                uint64_t instance_count = list.instances.count;
                uint64_t kind = random_next(&state) % 16;
                Color color = {(uint8_t)operation, 2, 3, 255};
                if (kind < 4) {
                    Rectangle rectangle = random_rectangle(&state, base);
                    draw_list_add_rectangle(&list, rectangle, color);
                    PixelArea area = pixel_area_intersect(model_rectangle_pixels(rectangle), model_clip(model));
                    coverage_add(&model->coverage, area, {});
                    // Exactly the pixels, as one instance.
                    bool is_added = list.instances.count == instance_count + 1;
                    if (is_added != !pixel_area_is_empty(area)) mismatch_count += 1;
                    if (is_added && !pixel_area_is_empty(area)) {
                        DrawInstance instance = list.instances.items[instance_count];
                        if (instance.x != (float)area.left || instance.y != (float)area.top ||
                            instance.width != (float)(area.right - area.left) ||
                            instance.height != (float)(area.bottom - area.top) ||
                            instance.kind != DrawKind::Rectangle || instance.color.red != color.red ||
                            instance.color.alpha != 255) {
                            mismatch_count += 1;
                        }
                    }
                } else if (kind < 7) {
                    Rectangle rectangle = random_rectangle(&state, base);
                    float thickness = random_number(&state, 0.0f, 4, 60);
                    draw_list_add_border(&list, rectangle, thickness, color);
                    model_add_border(model, rectangle, thickness, &model->coverage);
                    if (list.instances.count > instance_count + 4) mismatch_count += 1;
                    // The pixels of this border alone, each of them once.
                    *coverage = {};
                    *border_coverage = {};
                    memcpy(coverage->window_x, model->coverage.window_x, sizeof(coverage->window_x));
                    memcpy(coverage->window_y, model->coverage.window_y, sizeof(coverage->window_y));
                    memcpy(border_coverage, coverage, sizeof(Coverage));
                    model_add_border(model, rectangle, thickness, border_coverage);
                    for (uint64_t index = instance_count; index < list.instances.count; index += 1) {
                        DrawInstance instance = list.instances.items[index];
                        coverage_add(coverage,
                                     {(int64_t)instance.x, (int64_t)instance.y,
                                      (int64_t)instance.x + (int64_t)instance.width,
                                      (int64_t)instance.y + (int64_t)instance.height},
                                     {});
                    }
                    if (memcmp(coverage->counts, border_coverage->counts, sizeof(coverage->counts)) != 0) {
                        mismatch_count += 1;
                        printf("test_random_frames: border of %.9g, %.9g, %.9g, %.9g with thickness %.9g in a frame of "
                               "%.9g by %.9g\n",
                               (double)rectangle.x, (double)rectangle.y, (double)rectangle.width,
                               (double)rectangle.height, (double)thickness, (double)list.width, (double)list.height);
                    }
                } else if (kind < 9) {
                    Rectangle clip = random_rectangle(&state, base);
                    uint64_t clip_kind = random_next(&state) % 4;
                    if (clip_kind == 0) clip = {-100.0f, -100.0f, 1.0e9f, 1.0e9f};
                    if (clip_kind == 1) clip = {base.x + 2.5f, base.y + 1.25f, 18.0f, 12.5f};
                    uint32_t push_count = has_deep_clips && random_next(&state) % 4 == 0 ? 20 : 1;
                    for (uint32_t push = 0; push < push_count; push += 1) {
                        draw_list_push_clip(&list, clip);
                        if (model->clip_depth == DRAW_CLIP_DEPTH_LIMIT) {
                            model->ignored_push_count += 1;
                            model->is_truncated = true;
                        } else {
                            model->clips[model->clip_depth] =
                                pixel_area_intersect(model_rectangle_pixels(clip), model_clip(model));
                            model->clip_depth += 1;
                        }
                    }
                } else if (kind < 12) {
                    uint32_t pop_count = has_deep_clips && random_next(&state) % 4 == 0 ? 20 : 1;
                    for (uint32_t pop = 0; pop < pop_count; pop += 1) {
                        draw_list_pop_clip(&list);
                        if (model->ignored_push_count > 0) {
                            model->ignored_push_count -= 1;
                        } else if (model->clip_depth > 0) {
                            model->clip_depth -= 1;
                        }
                    }
                } else {
                    float x = random_number(&state, base.x, 160, 480);
                    float y = random_number(&state, base.y, 160, 400);
                    uint8_t fresh_bytes[4];
                    String text =
                        string_from_c_string(CLUSTERS[random_next(&state) % (sizeof(CLUSTERS) / sizeof(CLUSTERS[0]))]);
                    bool is_fresh = random_next(&state) % 4 == 0 && fresh_code_point < 0x9000;
                    if (is_fresh) {
                        text = {fresh_bytes, utf8_encode(fresh_code_point, fresh_bytes, sizeof(fresh_bytes))};
                        fresh_code_point += 1;
                    }
                    uint32_t cell_count = (uint32_t)(random_next(&state) % 4);
                    int64_t cells = clamp<int64_t>(cell_count, 1, GLYPH_ATLAS_CELL_COUNT_LIMIT);
                    FontStyle style = (FontStyle)(random_next(&state) % 4);
                    uint32_t held_count = atlas.glyph_count;
                    uint32_t used_count = atlas.used_glyph_count;
                    draw_list_add_cluster(&list, &atlas, x, y, text, cell_count, style, color);
                    bool is_added = list.instances.count == instance_count + 1;
                    PixelArea clip = model_clip(model);
                    PixelArea reach = {};
                    int64_t cell_x = 0;
                    int64_t cell_y = 0;
                    if (!isnan(x) && !isnan(y)) {
                        cell_x = model_first_pixel(x);
                        cell_y = model_first_pixel(y);
                        reach = pixel_area_intersect(
                            {cell_x - cell_width, cell_y, cell_x + (cells + 1) * cell_width, cell_y + cell_height},
                            clip);
                    }
                    if (pixel_area_is_empty(reach)) {
                        // Not drawn and the atlas not asked.
                        if (is_added || atlas.glyph_count != held_count || atlas.used_glyph_count != used_count)
                            mismatch_count += 1;
                        continue;
                    }
                    if (is_fresh && atlas.glyph_count != held_count + 1) mismatch_count += 1;
                    AtlasGlyph glyph = glyph_atlas_get(&atlas, text, cell_count, style);
                    PixelArea glyph_area = {cell_x + glyph.offset_x, cell_y + glyph.offset_y,
                                            cell_x + glyph.offset_x + glyph.width,
                                            cell_y + glyph.offset_y + glyph.height};
                    bool is_expected = glyph.width > 0 && !pixel_area_is_empty(pixel_area_intersect(glyph_area, clip));
                    if (is_added != is_expected) mismatch_count += 1;
                    if (is_added && is_expected) {
                        DrawInstance instance = list.instances.items[instance_count];
                        DrawKind glyph_kind = glyph.is_color ? DrawKind::ColorGlyph : DrawKind::Glyph;
                        if (instance.x != (float)glyph_area.left || instance.y != (float)glyph_area.top ||
                            instance.width != (float)glyph.width || instance.height != (float)glyph.height ||
                            instance.atlas_x != (float)glyph.atlas_x || instance.atlas_y != (float)glyph.atlas_y ||
                            instance.kind != glyph_kind || instance.color.red != color.red) {
                            mismatch_count += 1;
                        }
                        glyph_total += 1;
                    }
                }
            }

            *coverage = {};
            memcpy(coverage->window_x, model->coverage.window_x, sizeof(coverage->window_x));
            memcpy(coverage->window_y, model->coverage.window_y, sizeof(coverage->window_y));
            if (!list_is_valid(&list, model, coverage)) mismatch_count += 1;
            if (memcmp(coverage->counts, model->coverage.counts, sizeof(coverage->counts)) != 0) mismatch_count += 1;
            if (list.is_truncated != model->is_truncated) mismatch_count += 1;
            if (list.clip_depth != model->clip_depth || list.ignored_clip_push_count != model->ignored_push_count) {
                mismatch_count += 1;
            }
            instance_total += list.instances.count;
            truncated_round_count += list.is_truncated ? 1 : 0;
            for (uint32_t index = 0; index < 2 * WINDOW_WIDTH * WINDOW_HEIGHT; index += 1) {
                covered_total +=
                    coverage->counts[index / (WINDOW_WIDTH * WINDOW_HEIGHT)][index % (WINDOW_WIDTH * WINDOW_HEIGHT)];
            }
            CHECK(mismatch_count == 0);
            if (mismatch_count != 0) {
                printf("test_random_frames: seed %llu, round %u\n", (unsigned long long)seed, round);
                mismatch_count = 0;
            }
        }
    }
    // The frames did draw: instances, covered pixels of both windows, glyphs, and clips beyond the limit.
    CHECK(instance_total > round_count * 6 && covered_total > round_count * 200 && glyph_total > round_count);
    CHECK(truncated_round_count > round_count / 100);
    printf(
        "test_random_frames: %llu instances, %llu of them glyphs, %llu pixels covered in the windows, %llu rounds with "
        "more clips than fit\n",
        (unsigned long long)instance_total, (unsigned long long)glyph_total, (unsigned long long)covered_total,
        (unsigned long long)truncated_round_count);

    memory_release((uint8_t *)border_coverage, sizeof(Coverage));
    memory_release((uint8_t *)coverage, sizeof(Coverage));
    memory_release((uint8_t *)model, sizeof(Model));
    glyph_atlas_destroy(&atlas);
    draw_list_destroy(&list);
}

int32_t main() {
    test_random_frames();
    return test_finish("render_draw_numbers");
}
