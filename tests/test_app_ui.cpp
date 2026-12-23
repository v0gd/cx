#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#include <cstdio>
#include <mach-o/dyld.h>
#include <math.h>

#include "app/theme.h"
#include "app/ui.h"
#include "base/string.h"
#include "test.h"
#include "text/unicode.h"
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

constexpr float FRAME_WIDTH = 1200.0f;
constexpr float FRAME_HEIGHT = 800.0f;

struct Fixture {
    Ui ui;
    DrawList list;
    GlyphAtlas atlas;
    Theme theme;
};

static void fixture_create(Fixture *fixture, float scale_factor) {
    *fixture = {};
    glyph_atlas_create(&fixture->atlas, {}, 13.0f, scale_factor, 1.2f);
    draw_list_create(&fixture->list);
    CHECK(theme_set_built_in(&fixture->theme, string_literal("dark")));
    ui_create(&fixture->ui);
}

static void fixture_destroy(Fixture *fixture) {
    ui_destroy(&fixture->ui);
    draw_list_destroy(&fixture->list);
    glyph_atlas_destroy(&fixture->atlas);
}

static void frame_begin(Fixture *fixture) {
    glyph_atlas_begin_frame(&fixture->atlas, UINT64_MAX);
    draw_list_begin(&fixture->list, FRAME_WIDTH, FRAME_HEIGHT);
    ui_begin_frame(&fixture->ui, &fixture->list, &fixture->atlas, &fixture->theme);
}

static PlatformEvent event_press(float x, float y, PointerButton button, uint8_t press_count, uint8_t modifiers) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::PointerPress;
    event.x = x;
    event.y = y;
    event.button = button;
    event.press_count = press_count;
    event.modifiers = modifiers;
    return event;
}

static PlatformEvent event_release(float x, float y, PointerButton button) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::PointerRelease;
    event.x = x;
    event.y = y;
    event.button = button;
    return event;
}

static PlatformEvent event_move(float x, float y) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::PointerMove;
    event.x = x;
    event.y = y;
    return event;
}

static PlatformEvent event_leave() {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::PointerLeave;
    return event;
}

static PlatformEvent event_scroll(float x, float y, float delta_x, float delta_y, ScrollPhase phase, bool is_delta_in_rows) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::Scroll;
    event.x = x;
    event.y = y;
    event.delta_x = delta_x;
    event.delta_y = delta_y;
    event.scroll_phase = phase;
    event.is_delta_in_rows = is_delta_in_rows;
    return event;
}

static void press_left(Fixture *fixture, float x, float y) {
    PlatformEvent event = event_press(x, y, PointerButton::Left, 1, 0);
    CHECK(ui_handle_event(&fixture->ui, &event));
}

static void release_left(Fixture *fixture, float x, float y) {
    PlatformEvent event = event_release(x, y, PointerButton::Left);
    CHECK(ui_handle_event(&fixture->ui, &event));
}

static void move_pointer(Fixture *fixture, float x, float y) {
    PlatformEvent event = event_move(x, y);
    CHECK(ui_handle_event(&fixture->ui, &event));
}

static uint32_t random_below(uint64_t *state, uint32_t limit) {
    return (uint32_t)(random_next(state) % limit);
}

static bool float_is_whole(float value) {
    return value == floorf(value);
}

static bool colors_are_equal(Color a, Color b) {
    return a.red == b.red && a.green == b.green && a.blue == b.blue && a.alpha == b.alpha;
}

static Color theme_color(const Fixture *fixture, ThemeColor color) {
    return fixture->theme.colors[(uint32_t)color];
}

// The regular glyph of a one-cell cluster as text of `color` is drawn with it.
static AtlasGlyph glyph_of_color(Fixture *fixture, String cluster_text, Color color) {
    uint32_t smoothing_level = text_color_smoothing_level(color.red, color.green, color.blue);
    return glyph_atlas_get_at_level(&fixture->atlas, cluster_text, 1, FontStyle::Regular, smoothing_level);
}

// A scene of plain items, registered in order every frame: what most input tests need.
constexpr uint32_t SCENE_ITEM_LIMIT = 8;

struct Scene {
    uint64_t ids[SCENE_ITEM_LIMIT];
    Rectangle rectangles[SCENE_ITEM_LIMIT];
    bool is_scrollable[SCENE_ITEM_LIMIT];
    UiItemState states[SCENE_ITEM_LIMIT];
    uint32_t item_count;
};

static uint32_t scene_add(Scene *scene, uint64_t id, Rectangle rectangle, bool is_scrollable) {
    ASSERT(scene->item_count < SCENE_ITEM_LIMIT);
    scene->ids[scene->item_count] = id;
    scene->rectangles[scene->item_count] = rectangle;
    scene->is_scrollable[scene->item_count] = is_scrollable;
    scene->item_count += 1;
    return scene->item_count - 1;
}

static void scene_draw(Fixture *fixture, Scene *scene) {
    for (uint32_t index = 0; index < scene->item_count; index += 1) {
        scene->states[index] =
            ui_item(&fixture->ui, scene->ids[index], scene->rectangles[index], scene->is_scrollable[index]);
    }
}

// A frame without events, so that the scene's items are the previous items of the next one.
static void scene_show(Fixture *fixture, Scene *scene) {
    frame_begin(fixture);
    scene_draw(fixture, scene);
    ui_end_frame(&fixture->ui);
}

static void test_metrics() {
    const float FONT_SIZES[] = {6.0f, 9.0f, 11.0f, 13.0f, 14.5f, 18.0f, 32.0f, 96.0f};
    const float SCALE_FACTORS[] = {1.0f, 1.5f, 2.0f, 3.0f};
    for (uint32_t size_index = 0; size_index < 8; size_index += 1) {
        for (uint32_t scale_index = 0; scale_index < 4; scale_index += 1) {
            GlyphAtlas atlas = {};
            glyph_atlas_create(&atlas, {}, FONT_SIZES[size_index], SCALE_FACTORS[scale_index], 1.2f);
            UiMetrics metrics = ui_metrics(&atlas);
            CHECK(metrics.cell_width == atlas.cell_width && metrics.cell_height == atlas.cell_height);
            CHECK(metrics.border == atlas.stroke_thickness);
            CHECK(metrics.padding_x == atlas.cell_width);
            CHECK(float_is_whole(metrics.border) && float_is_whole(metrics.padding_x) && float_is_whole(metrics.padding_y) &&
                  float_is_whole(metrics.row_height));
            CHECK(metrics.border >= 1.0f);
            CHECK(metrics.padding_y > metrics.border);
            CHECK(metrics.row_height == metrics.cell_height + 2.0f * metrics.padding_y);
            glyph_atlas_destroy(&atlas);
        }
    }
}

static void test_ids() {
    CHECK(ui_id(string_literal("save"), 0) == ui_id(string_literal("save"), 0));
    CHECK(ui_id(string_literal("save"), 0) != ui_id(string_literal("save"), 1));
    CHECK(ui_id(string_literal("save"), 0) != ui_id(string_literal("open"), 0));
    CHECK(ui_id({}, 0) != 0);
    CHECK(ui_id({nullptr, 0}, 0) == ui_id(string_literal(""), 0));
    // No two of many ids agree, and none is 0.
    Arena arena = arena_create(1 << 20);
    uint32_t id_count = 20000;
    uint64_t *keys = arena_allocate_array<uint64_t>(&arena, id_count);
    uint32_t *values = arena_allocate_array<uint32_t>(&arena, id_count);
    for (uint32_t index = 0; index < id_count; index += 1) {
        keys[index] = index % 2 == 0 ? ui_id(string_literal("row"), index) : ui_id(string_literal("tab"), index - 1);
        values[index] = index;
        CHECK(keys[index] != 0);
    }
    sort_pairs_by_key(keys, values, id_count, &arena);
    bool is_unique = true;
    for (uint32_t index = 1; index < id_count; index += 1) is_unique = is_unique && keys[index] != keys[index - 1];
    CHECK(is_unique);
    CHECK(ui_id(string_literal("row"), UINT64_MAX) != 0);
    arena_destroy(&arena);
}

static void test_zero_value() {
    Ui ui = {};
    ui_destroy(&ui);
    Ui zero = {};
    CHECK(memcmp(&ui, &zero, sizeof(Ui)) == 0);
    ui_create(&ui);
    ui_destroy(&ui);
    CHECK(memcmp(&ui, &zero, sizeof(Ui)) == 0);

    // Events before the first frame meet no items.
    ui_create(&ui);
    PlatformEvent event = event_press(10.0f, 10.0f, PointerButton::Left, 1, 0);
    CHECK(ui_handle_event(&ui, &event));
    CHECK(ui.pressed_item_id == 0 && ui.hovered_item_id == 0 && ui.pointer_event_count == 1);
    ui_destroy(&ui);
}

static void test_press_and_release() {
    Fixture fixture = {};
    fixture_create(&fixture, 2.0f);
    Scene scene = {};
    uint32_t button = scene_add(&scene, ui_id(string_literal("button"), 0), {100.0f, 100.0f, 200.0f, 50.0f}, false);
    uint32_t other = scene_add(&scene, ui_id(string_literal("other"), 0), {400.0f, 100.0f, 200.0f, 50.0f}, false);
    scene_show(&fixture, &scene);

    // The press: pressed, not yet activated.
    frame_begin(&fixture);
    PlatformEvent press = event_press(150.0f, 120.0f, PointerButton::Left, 2, MODIFIER_SHIFT);
    CHECK(ui_handle_event(&fixture.ui, &press));
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    CHECK(scene.states[button].was_pressed && scene.states[button].is_pressed && scene.states[button].is_hovered);
    CHECK(!scene.states[button].was_activated);
    CHECK(scene.states[button].press_count == 2 && scene.states[button].modifiers == MODIFIER_SHIFT);
    CHECK(!scene.states[other].was_pressed && !scene.states[other].is_pressed && !scene.states[other].is_hovered);
    CHECK(fixture.ui.pressed_item_id == scene.ids[button] && fixture.ui.pressed_press_count == 2);

    // Held over a frame without events.
    scene_show(&fixture, &scene);
    CHECK(scene.states[button].is_pressed && !scene.states[button].was_pressed && !scene.states[button].was_activated);

    // The release over it: activated, with the press count of the press and the modifiers of the release.
    frame_begin(&fixture);
    PlatformEvent release = event_release(290.0f, 149.0f, PointerButton::Left);
    release.modifiers = MODIFIER_COMMAND;
    CHECK(ui_handle_event(&fixture.ui, &release));
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    CHECK(scene.states[button].was_activated && !scene.states[button].is_pressed && !scene.states[button].was_pressed);
    CHECK(scene.states[button].is_hovered);
    CHECK(scene.states[button].press_count == 2 && scene.states[button].modifiers == MODIFIER_COMMAND);
    CHECK(fixture.ui.pressed_item_id == 0);

    // Nothing lingers in the next frame.
    scene_show(&fixture, &scene);
    CHECK(!scene.states[button].was_activated && !scene.states[button].was_pressed && scene.states[button].is_hovered);

    // Released elsewhere: over the other item, which is not activated either, and over nothing.
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        frame_begin(&fixture);
        press_left(&fixture, 150.0f, 120.0f);
        scene_draw(&fixture, &scene);
        ui_end_frame(&fixture.ui);
        CHECK(scene.states[button].was_pressed);
        frame_begin(&fixture);
        move_pointer(&fixture, 350.0f, 120.0f);
        scene_draw(&fixture, &scene);
        ui_end_frame(&fixture.ui);
        CHECK(scene.states[button].is_pressed && !scene.states[button].is_hovered && !scene.states[other].is_hovered);
        frame_begin(&fixture);
        release_left(&fixture, pass == 0 ? 450.0f : 350.0f, 120.0f);
        scene_draw(&fixture, &scene);
        ui_end_frame(&fixture.ui);
        CHECK(!scene.states[button].was_activated && !scene.states[button].is_pressed);
        CHECK(!scene.states[other].was_activated && !scene.states[other].was_pressed);
        CHECK(scene.states[other].is_hovered == (pass == 0));
    }

    // Dragged off and back before the release: activated.
    frame_begin(&fixture);
    press_left(&fixture, 150.0f, 120.0f);
    move_pointer(&fixture, 450.0f, 120.0f);
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    CHECK(scene.states[button].is_pressed && !scene.states[other].is_hovered);
    frame_begin(&fixture);
    move_pointer(&fixture, 160.0f, 120.0f);
    release_left(&fixture, 160.0f, 120.0f);
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    CHECK(scene.states[button].was_activated);

    // A press on nothing that is released over an item does not activate it.
    frame_begin(&fixture);
    press_left(&fixture, 20.0f, 20.0f);
    release_left(&fixture, 150.0f, 120.0f);
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    CHECK(!scene.states[button].was_activated && !scene.states[button].was_pressed && scene.states[button].is_hovered);

    // The right button neither presses nor activates; its events are there to be read.
    frame_begin(&fixture);
    PlatformEvent right_press = event_press(150.0f, 120.0f, PointerButton::Right, 1, 0);
    PlatformEvent right_release = event_release(150.0f, 120.0f, PointerButton::Right);
    CHECK(ui_handle_event(&fixture.ui, &right_press));
    CHECK(ui_handle_event(&fixture.ui, &right_release));
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    CHECK(!scene.states[button].was_activated && !scene.states[button].was_pressed && !scene.states[button].is_pressed);
    UiPointerEvent events[4];
    CHECK(ui_item_pointer_events(&fixture.ui, scene.ids[button], events, 4) == 2);
    CHECK(events[0].kind == UiPointerEventKind::Press && events[0].button == PointerButton::Right && events[0].is_over_item);
    CHECK(events[1].kind == UiPointerEventKind::Release && events[1].button == PointerButton::Right);
    CHECK(ui_item_pointer_events(&fixture.ui, scene.ids[button], events, 1) == 1);
    CHECK(ui_item_pointer_events(&fixture.ui, scene.ids[other], events, 4) == 0);
    CHECK(ui_item_pointer_events(&fixture.ui, 0, events, 4) == 0);
    fixture_destroy(&fixture);
}

static void test_events_within_one_frame() {
    Fixture fixture = {};
    fixture_create(&fixture, 2.0f);
    Scene scene = {};
    uint32_t first = scene_add(&scene, ui_id(string_literal("first"), 0), {100.0f, 100.0f, 200.0f, 50.0f}, false);
    uint32_t second = scene_add(&scene, ui_id(string_literal("second"), 0), {400.0f, 100.0f, 200.0f, 50.0f}, false);
    scene_show(&fixture, &scene);

    // Press and release in one frame.
    frame_begin(&fixture);
    press_left(&fixture, 150.0f, 120.0f);
    release_left(&fixture, 150.0f, 120.0f);
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    CHECK(scene.states[first].was_pressed && scene.states[first].was_activated && !scene.states[first].is_pressed);
    CHECK(scene.states[first].press_count == 1);
    CHECK(!scene.states[second].was_pressed && !scene.states[second].was_activated);

    // Two items activated in one frame, and the events of each in order.
    frame_begin(&fixture);
    press_left(&fixture, 150.0f, 120.0f);
    release_left(&fixture, 151.0f, 121.0f);
    move_pointer(&fixture, 450.0f, 120.0f);
    press_left(&fixture, 450.0f, 120.0f);
    release_left(&fixture, 452.0f, 122.0f);
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    CHECK(scene.states[first].was_pressed && scene.states[first].was_activated && !scene.states[first].is_hovered);
    CHECK(scene.states[second].was_pressed && scene.states[second].was_activated && scene.states[second].is_hovered);
    CHECK(fixture.ui.pointer_event_count == 5);
    UiPointerEvent events[8];
    CHECK(ui_item_pointer_events(&fixture.ui, scene.ids[first], events, 8) == 2);
    CHECK(events[0].kind == UiPointerEventKind::Press && events[0].x == 150.0f && events[0].y == 120.0f);
    CHECK(events[1].kind == UiPointerEventKind::Release && events[1].x == 151.0f && events[1].y == 121.0f);
    CHECK(ui_item_pointer_events(&fixture.ui, scene.ids[second], events, 8) == 3);
    CHECK(events[0].kind == UiPointerEventKind::Move && events[1].kind == UiPointerEventKind::Press &&
          events[2].kind == UiPointerEventKind::Release && events[2].x == 452.0f);

    // A release of an earlier press and a new press in one frame: the item is activated and held again.
    frame_begin(&fixture);
    press_left(&fixture, 150.0f, 120.0f);
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    frame_begin(&fixture);
    release_left(&fixture, 150.0f, 120.0f);
    PlatformEvent second_press = event_press(150.0f, 120.0f, PointerButton::Left, 2, 0);
    CHECK(ui_handle_event(&fixture.ui, &second_press));
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    CHECK(scene.states[first].was_activated && scene.states[first].was_pressed && scene.states[first].is_pressed);
    CHECK(scene.states[first].press_count == 2);

    // While the first is held, a press and release of the pointer over the second go to the first.
    frame_begin(&fixture);
    move_pointer(&fixture, 450.0f, 120.0f);
    release_left(&fixture, 450.0f, 120.0f);
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    CHECK(!scene.states[first].was_activated && !scene.states[second].was_activated && !scene.states[second].was_pressed);
    CHECK(ui_item_pointer_events(&fixture.ui, scene.ids[first], events, 8) == 2);
    CHECK(events[0].kind == UiPointerEventKind::Move && !events[0].is_over_item);
    CHECK(events[1].kind == UiPointerEventKind::Release && !events[1].is_over_item);
    CHECK(ui_item_pointer_events(&fixture.ui, scene.ids[second], events, 8) == 0);
    fixture_destroy(&fixture);
}

static void test_hover() {
    Fixture fixture = {};
    fixture_create(&fixture, 2.0f);
    Scene scene = {};
    uint32_t first = scene_add(&scene, ui_id(string_literal("first"), 0), {100.0f, 100.0f, 200.0f, 50.0f}, false);
    uint32_t second = scene_add(&scene, ui_id(string_literal("second"), 0), {300.0f, 100.0f, 200.0f, 50.0f}, false);
    scene_show(&fixture, &scene);
    CHECK(!fixture.ui.is_pointer_inside && fixture.ui.hovered_item_id == 0);

    frame_begin(&fixture);
    move_pointer(&fixture, 299.0f, 120.0f);
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    CHECK(scene.states[first].is_hovered && !scene.states[second].is_hovered);
    CHECK(fixture.ui.is_pointer_inside && !fixture.ui.needs_another_frame);

    // The right edge belongs to the neighbour.
    frame_begin(&fixture);
    move_pointer(&fixture, 300.0f, 120.0f);
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    CHECK(!scene.states[first].is_hovered && scene.states[second].is_hovered);

    // Several moves in a frame: the last position counts.
    frame_begin(&fixture);
    move_pointer(&fixture, 150.0f, 120.0f);
    move_pointer(&fixture, 20.0f, 20.0f);
    move_pointer(&fixture, 450.0f, 149.5f);
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    CHECK(!scene.states[first].is_hovered && scene.states[second].is_hovered);

    frame_begin(&fixture);
    move_pointer(&fixture, 450.0f, 150.0f);
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    CHECK(!scene.states[first].is_hovered && !scene.states[second].is_hovered && fixture.ui.hovered_item_id == 0);

    // PointerLeave: nothing is hovered until the pointer is back.
    frame_begin(&fixture);
    move_pointer(&fixture, 150.0f, 120.0f);
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    CHECK(scene.states[first].is_hovered);
    frame_begin(&fixture);
    PlatformEvent leave = event_leave();
    CHECK(ui_handle_event(&fixture.ui, &leave));
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    CHECK(!scene.states[first].is_hovered && !fixture.ui.is_pointer_inside && !fixture.ui.needs_another_frame);
    scene_show(&fixture, &scene);
    CHECK(!scene.states[first].is_hovered && fixture.ui.hovered_item_id == 0);
    frame_begin(&fixture);
    move_pointer(&fixture, 150.0f, 120.0f);
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    CHECK(scene.states[first].is_hovered && fixture.ui.is_pointer_inside);

    // A held item stays pressed while the pointer is outside the window, and its release arrives.
    frame_begin(&fixture);
    press_left(&fixture, 150.0f, 120.0f);
    CHECK(ui_handle_event(&fixture.ui, &leave));
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    CHECK(scene.states[first].is_pressed && !scene.states[first].is_hovered);
    frame_begin(&fixture);
    release_left(&fixture, -50.0f, 120.0f);
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    CHECK(!scene.states[first].is_pressed && !scene.states[first].was_activated);

    // A position that is not a number leaves the pointer where it was.
    frame_begin(&fixture);
    move_pointer(&fixture, 150.0f, 120.0f);
    move_pointer(&fixture, NAN, NAN);
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    CHECK(scene.states[first].is_hovered && fixture.ui.pointer_x == 150.0f && fixture.ui.pointer_y == 120.0f);
    frame_begin(&fixture);
    move_pointer(&fixture, INFINITY, -INFINITY);
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    CHECK(!scene.states[first].is_hovered && !scene.states[second].is_hovered);
    fixture_destroy(&fixture);
}

static void test_overlapping_items() {
    Fixture fixture = {};
    fixture_create(&fixture, 2.0f);
    Scene scene = {};
    uint32_t below = scene_add(&scene, ui_id(string_literal("below"), 0), {100.0f, 100.0f, 300.0f, 100.0f}, false);
    uint32_t above = scene_add(&scene, ui_id(string_literal("above"), 0), {200.0f, 150.0f, 300.0f, 100.0f}, false);
    scene_show(&fixture, &scene);

    // In the overlap the later item gets everything.
    frame_begin(&fixture);
    press_left(&fixture, 250.0f, 170.0f);
    release_left(&fixture, 250.0f, 170.0f);
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    CHECK(scene.states[above].was_pressed && scene.states[above].was_activated && scene.states[above].is_hovered);
    CHECK(!scene.states[below].was_pressed && !scene.states[below].was_activated && !scene.states[below].is_hovered);

    // Beside the overlap the earlier one does.
    frame_begin(&fixture);
    press_left(&fixture, 150.0f, 170.0f);
    release_left(&fixture, 150.0f, 170.0f);
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    CHECK(scene.states[below].was_activated && !scene.states[above].was_pressed);

    // Pressed on the lower item, released where the upper one covers it: the pointer is not over it.
    frame_begin(&fixture);
    press_left(&fixture, 150.0f, 170.0f);
    release_left(&fixture, 250.0f, 170.0f);
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    CHECK(scene.states[below].was_pressed && !scene.states[below].was_activated && !scene.states[above].was_activated);

    // One id registered twice is one item with two rectangles.
    Scene twice = {};
    uint64_t id = ui_id(string_literal("twice"), 0);
    scene_add(&twice, id, {100.0f, 400.0f, 100.0f, 50.0f}, false);
    scene_add(&twice, id, {300.0f, 400.0f, 100.0f, 50.0f}, false);
    scene_show(&fixture, &twice);
    frame_begin(&fixture);
    press_left(&fixture, 150.0f, 420.0f);
    release_left(&fixture, 350.0f, 420.0f);
    scene_draw(&fixture, &twice);
    ui_end_frame(&fixture.ui);
    CHECK(twice.states[0].was_activated && twice.states[1].was_activated);

    // The id 0 is no item.
    frame_begin(&fixture);
    UiItemState none = ui_item(&fixture.ui, 0, {0.0f, 0.0f, FRAME_WIDTH, FRAME_HEIGHT}, true);
    CHECK(fixture.ui.items.count == 0);
    CHECK(!none.is_hovered && !none.is_pressed && !none.was_pressed && !none.was_activated);
    ui_end_frame(&fixture.ui);
    fixture_destroy(&fixture);
}

static void test_clipped_items() {
    Fixture fixture = {};
    fixture_create(&fixture, 2.0f);
    uint64_t below_id = ui_id(string_literal("below"), 0);
    uint64_t clipped_id = ui_id(string_literal("clipped"), 0);
    uint64_t hidden_id = ui_id(string_literal("hidden"), 0);
    UiItemState below = {};
    UiItemState clipped = {};
    for (uint32_t frame = 0; frame < 3; frame += 1) {
        frame_begin(&fixture);
        if (frame == 1) {
            press_left(&fixture, 350.0f, 120.0f);
            release_left(&fixture, 350.0f, 120.0f);
        }
        if (frame == 2) {
            press_left(&fixture, 250.0f, 120.0f);
            release_left(&fixture, 250.0f, 120.0f);
        }
        below = ui_item(&fixture.ui, below_id, {0.0f, 0.0f, 600.0f, 400.0f}, false);
        draw_list_push_clip(&fixture.list, {100.0f, 100.0f, 200.0f, 200.0f});
        clipped = ui_item(&fixture.ui, clipped_id, {200.0f, 50.0f, 400.0f, 100.0f}, false);
        ui_item(&fixture.ui, hidden_id, {400.0f, 100.0f, 100.0f, 100.0f}, false);
        ui_item(&fixture.ui, hidden_id, {NAN, 100.0f, 100.0f, 100.0f}, false);
        ui_item(&fixture.ui, hidden_id, {150.0f, 150.0f, 0.0f, 10.0f}, false);
        ui_item(&fixture.ui, hidden_id, {150.0f, 150.0f, -10.0f, 10.0f}, false);
        draw_list_pop_clip(&fixture.list);
        ui_end_frame(&fixture.ui);

        // Only the part inside the clip is registered, and what lies outside it not at all.
        CHECK(fixture.ui.items.count == 2);
        if (fixture.ui.items.count == 2) {
            Rectangle visible = fixture.ui.items.items[1].rectangle;
            CHECK(visible.x == 200.0f && visible.y == 100.0f && visible.width == 100.0f && visible.height == 50.0f);
        }
        if (frame == 1) {
            // A press on the hidden part goes to what is visible there.
            CHECK(below.was_activated && !clipped.was_pressed && !clipped.was_activated);
        }
        if (frame == 2) {
            CHECK(clipped.was_activated && !below.was_pressed);
        }
    }
    fixture_destroy(&fixture);
}

static void test_needs_another_frame() {
    Fixture fixture = {};
    fixture_create(&fixture, 2.0f);
    uint64_t first_id = ui_id(string_literal("row"), 0);
    uint64_t second_id = ui_id(string_literal("row"), 1);
    Rectangle upper = {100.0f, 100.0f, 200.0f, 50.0f};
    Rectangle lower = {100.0f, 150.0f, 200.0f, 50.0f};

    frame_begin(&fixture);
    ui_item(&fixture.ui, first_id, upper, false);
    ui_item(&fixture.ui, second_id, lower, false);
    ui_end_frame(&fixture.ui);
    frame_begin(&fixture);
    move_pointer(&fixture, 150.0f, 120.0f);
    CHECK(ui_item(&fixture.ui, first_id, upper, false).is_hovered);
    CHECK(!ui_item(&fixture.ui, second_id, lower, false).is_hovered);
    ui_end_frame(&fixture.ui);
    CHECK(!fixture.ui.needs_another_frame);

    // The content scrolls by a row under the resting pointer: the frame was drawn for the first
    // item, the pointer is now over the second, and the next frame shows that.
    frame_begin(&fixture);
    CHECK(ui_item(&fixture.ui, first_id, {100.0f, 50.0f, 200.0f, 50.0f}, false).is_hovered);
    CHECK(!ui_item(&fixture.ui, second_id, upper, false).is_hovered);
    ui_end_frame(&fixture.ui);
    CHECK(fixture.ui.needs_another_frame);
    frame_begin(&fixture);
    CHECK(!fixture.ui.needs_another_frame);
    CHECK(!ui_item(&fixture.ui, first_id, {100.0f, 50.0f, 200.0f, 50.0f}, false).is_hovered);
    CHECK(ui_item(&fixture.ui, second_id, upper, false).is_hovered);
    ui_end_frame(&fixture.ui);
    CHECK(!fixture.ui.needs_another_frame);

    // The item under the pointer goes away.
    frame_begin(&fixture);
    ui_item(&fixture.ui, first_id, {100.0f, 50.0f, 200.0f, 50.0f}, false);
    ui_end_frame(&fixture.ui);
    CHECK(fixture.ui.needs_another_frame && fixture.ui.hovered_item_id == 0);
    frame_begin(&fixture);
    ui_item(&fixture.ui, first_id, {100.0f, 50.0f, 200.0f, 50.0f}, false);
    ui_end_frame(&fixture.ui);
    CHECK(!fixture.ui.needs_another_frame);

    // An item appears under the pointer; while another item is pressed that changes nothing.
    frame_begin(&fixture);
    ui_item(&fixture.ui, second_id, upper, false);
    ui_end_frame(&fixture.ui);
    CHECK(fixture.ui.needs_another_frame && fixture.ui.hovered_item_id == second_id);
    frame_begin(&fixture);
    press_left(&fixture, 150.0f, 120.0f);
    CHECK(ui_item(&fixture.ui, second_id, upper, false).is_pressed);
    ui_end_frame(&fixture.ui);
    CHECK(!fixture.ui.needs_another_frame);
    frame_begin(&fixture);
    CHECK(ui_item(&fixture.ui, second_id, lower, false).is_pressed);
    CHECK(!ui_item(&fixture.ui, first_id, upper, false).is_hovered);
    ui_end_frame(&fixture.ui);
    CHECK(fixture.ui.needs_another_frame && fixture.ui.hovered_item_id == 0);
    frame_begin(&fixture);
    CHECK(!ui_item(&fixture.ui, second_id, lower, false).is_hovered);
    CHECK(!ui_item(&fixture.ui, first_id, upper, false).is_hovered);
    ui_end_frame(&fixture.ui);
    CHECK(!fixture.ui.needs_another_frame);

    // After PointerLeave nothing is under the pointer, whatever moves.
    frame_begin(&fixture);
    release_left(&fixture, 150.0f, 120.0f);
    PlatformEvent leave = event_leave();
    CHECK(ui_handle_event(&fixture.ui, &leave));
    ui_item(&fixture.ui, first_id, lower, false);
    ui_end_frame(&fixture.ui);
    CHECK(!fixture.ui.needs_another_frame);
    frame_begin(&fixture);
    ui_item(&fixture.ui, first_id, upper, false);
    ui_end_frame(&fixture.ui);
    CHECK(!fixture.ui.needs_another_frame && fixture.ui.hovered_item_id == 0);
    fixture_destroy(&fixture);
}

// More events than the frame holds: Move events give way, a Press or Release never does, and the
// order of what is kept is the order of arrival.
static void test_pointer_event_limit() {
    Fixture fixture = {};
    fixture_create(&fixture, 2.0f);
    Scene scene = {};
    uint32_t button = scene_add(&scene, ui_id(string_literal("button"), 0), {100.0f, 100.0f, 200.0f, 50.0f}, false);
    scene_show(&fixture, &scene);

    // A press, then far more moves than fit, then the release.
    frame_begin(&fixture);
    press_left(&fixture, 150.0f, 120.0f);
    for (uint32_t index = 0; index < UI_POINTER_EVENT_LIMIT * 4; index += 1) {
        move_pointer(&fixture, 150.0f + (float)(index % 100), 120.0f);
    }
    CHECK(fixture.ui.pointer_event_count == UI_POINTER_EVENT_LIMIT);
    CHECK(fixture.ui.pointer_events[UI_POINTER_EVENT_LIMIT - 1].x == 150.0f + 23.0f);
    release_left(&fixture, 160.0f, 120.0f);
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    CHECK(fixture.ui.pointer_event_count == UI_POINTER_EVENT_LIMIT);
    CHECK(fixture.ui.pointer_events[0].kind == UiPointerEventKind::Press);
    CHECK(fixture.ui.pointer_events[UI_POINTER_EVENT_LIMIT - 1].kind == UiPointerEventKind::Release);
    CHECK(scene.states[button].was_pressed && scene.states[button].was_activated && !scene.states[button].is_pressed);

    // Moves and presses mixed at random against a model that knows what must survive.
    for (uint32_t round = 0; round < 50; round += 1) {
        uint64_t seed = 0xE7E27 + round;
        uint64_t state = seed;
        frame_begin(&fixture);
        uint32_t event_count = UI_POINTER_EVENT_LIMIT + random_below(&state, UI_POINTER_EVENT_LIMIT * 3);
        uint32_t button_event_count = 0;
        float button_event_x[UI_POINTER_EVENT_LIMIT];
        bool is_held = false;
        bool is_held_on_button = false;
        bool is_every_event_taken = true;
        float last_x = 0.0f;
        for (uint32_t index = 0; index < event_count; index += 1) {
            last_x = (float)index;
            if (random_below(&state, 8) == 0 && button_event_count < UI_POINTER_EVENT_LIMIT) {
                PlatformEvent event = is_held ? event_release(last_x, 120.0f, PointerButton::Left)
                                              : event_press(last_x, 120.0f, PointerButton::Left, 1, 0);
                is_every_event_taken = is_every_event_taken && ui_handle_event(&fixture.ui, &event);
                is_held = !is_held;
                is_held_on_button = is_held && last_x >= 100.0f && last_x < 300.0f;
                button_event_x[button_event_count] = last_x;
                button_event_count += 1;
            } else {
                PlatformEvent event = event_move(last_x, 120.0f);
                is_every_event_taken = is_every_event_taken && ui_handle_event(&fixture.ui, &event);
            }
        }
        scene_draw(&fixture, &scene);
        ui_end_frame(&fixture.ui);
        bool is_matching = is_every_event_taken && fixture.ui.pointer_event_count == UI_POINTER_EVENT_LIMIT &&
                           fixture.ui.pointer_x == last_x && (fixture.ui.pressed_item_id != 0) == is_held_on_button &&
                           scene.states[button].is_pressed == is_held_on_button;
        uint32_t kept_button_event_count = 0;
        float previous_x = -1.0f;
        for (uint32_t index = 0; index < fixture.ui.pointer_event_count && is_matching; index += 1) {
            const UiPointerEvent *event = &fixture.ui.pointer_events[index];
            is_matching = event->x > previous_x;
            previous_x = event->x;
            if (event->kind == UiPointerEventKind::Move) continue;
            is_matching =
                is_matching && kept_button_event_count < button_event_count &&
                event->x == button_event_x[kept_button_event_count] &&
                event->kind == (kept_button_event_count % 2 == 0 ? UiPointerEventKind::Press : UiPointerEventKind::Release);
            kept_button_event_count += 1;
        }
        is_matching = is_matching && kept_button_event_count == button_event_count;
        CHECK(is_matching);
        if (!is_matching) {
            printf("test_pointer_event_limit: seed %llu round %u\n", (unsigned long long)seed, round);
            break;
        }
        // Leave the button up for the next round.
        if (is_held) {
            frame_begin(&fixture);
            release_left(&fixture, 0.0f, 0.0f);
            scene_draw(&fixture, &scene);
            ui_end_frame(&fixture.ui);
        }
    }

    // A frame of nothing but presses and releases: the one that does not fit is refused, nothing
    // has changed, and the next frame takes it.
    frame_begin(&fixture);
    for (uint32_t index = 0; index < UI_POINTER_EVENT_LIMIT / 2; index += 1) {
        press_left(&fixture, 150.0f, 120.0f);
        release_left(&fixture, 150.0f, 120.0f);
    }
    PlatformEvent press = event_press(160.0f, 130.0f, PointerButton::Left, 3, 0);
    CHECK(!ui_handle_event(&fixture.ui, &press));
    CHECK(!ui_handle_event(&fixture.ui, &press));
    CHECK(fixture.ui.pressed_item_id == 0 && fixture.ui.pointer_x == 150.0f && fixture.ui.pointer_y == 120.0f);
    CHECK(fixture.ui.pointer_event_count == UI_POINTER_EVENT_LIMIT);
    // A Move has no such claim: it is taken, moves the pointer, and is not recorded.
    move_pointer(&fixture, 170.0f, 140.0f);
    CHECK(fixture.ui.pointer_x == 170.0f && fixture.ui.pointer_event_count == UI_POINTER_EVENT_LIMIT);
    CHECK(fixture.ui.pointer_events[UI_POINTER_EVENT_LIMIT - 1].kind == UiPointerEventKind::Release);
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    CHECK(scene.states[button].was_activated && !scene.states[button].is_pressed);
    frame_begin(&fixture);
    CHECK(ui_handle_event(&fixture.ui, &press));
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    CHECK(scene.states[button].was_pressed && scene.states[button].is_pressed && scene.states[button].press_count == 3);
    fixture_destroy(&fixture);
}

// More items than a frame holds: those beyond the limit do not react, nothing else changes.
static void test_item_limit() {
    Fixture fixture = {};
    fixture_create(&fixture, 2.0f);
    uint32_t item_count = UI_ITEM_LIMIT + 1000;
    uint32_t column_count = 200;
    for (uint32_t frame = 0; frame < 3; frame += 1) {
        frame_begin(&fixture);
        // Over item 5 and over the last item, which did not fit.
        if (frame == 1) press_left(&fixture, 5.0f * 6.0f + 1.0f, 1.0f);
        if (frame == 2) {
            release_left(&fixture, 5.0f * 6.0f + 1.0f, 1.0f);
            move_pointer(&fixture, (float)((item_count - 1) % column_count) * 6.0f + 1.0f,
                         (float)((item_count - 1) / column_count) * 6.0f + 1.0f);
        }
        uint32_t pressed_count = 0;
        uint32_t activated_count = 0;
        uint32_t hovered_count = 0;
        for (uint32_t index = 0; index < item_count; index += 1) {
            Rectangle rectangle = {(float)(index % column_count) * 6.0f, (float)(index / column_count) * 6.0f, 6.0f, 6.0f};
            UiItemState state = ui_item(&fixture.ui, ui_id(string_literal("item"), index), rectangle, false);
            pressed_count += state.is_pressed ? 1 : 0;
            activated_count += state.was_activated ? 1 : 0;
            hovered_count += state.is_hovered ? 1 : 0;
            if (state.is_pressed || state.was_activated) CHECK(index == 5);
        }
        ui_end_frame(&fixture.ui);
        CHECK(fixture.ui.items.count == UI_ITEM_LIMIT);
        CHECK(pressed_count == (frame == 1 ? 1u : 0u));
        CHECK(activated_count == (frame == 2 ? 1u : 0u));
        CHECK(hovered_count == (frame == 1 ? 1u : 0u));
    }
    CHECK(fixture.ui.hovered_item_id == 0);
    fixture_destroy(&fixture);
}

static void test_scroll() {
    Fixture fixture = {};
    fixture_create(&fixture, 2.0f);
    Scene scene = {};
    uint32_t left_list = scene_add(&scene, ui_id(string_literal("left"), 0), {0.0f, 0.0f, 400.0f, 600.0f}, true);
    uint32_t right_list = scene_add(&scene, ui_id(string_literal("right"), 0), {400.0f, 0.0f, 400.0f, 600.0f}, true);
    scene_add(&scene, ui_id(string_literal("row"), 0), {0.0f, 100.0f, 400.0f, 50.0f}, false);
    uint32_t inner = scene_add(&scene, ui_id(string_literal("inner"), 0), {100.0f, 300.0f, 200.0f, 200.0f}, true);
    scene_show(&fixture, &scene);
    float cell_width = fixture.atlas.cell_width;
    float cell_height = fixture.atlas.cell_height;
    float delta_x = 0.0f;
    float delta_y = 0.0f;

    // A wheel counts rows and cells, which become pixels; it goes to the scrollable item under a
    // row that is not scrollable.
    frame_begin(&fixture);
    PlatformEvent wheel = event_scroll(50.0f, 120.0f, 1.5f, -2.0f, ScrollPhase::Single, true);
    CHECK(ui_handle_event(&fixture.ui, &wheel));
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    CHECK(ui_item_scroll(&fixture.ui, scene.ids[left_list], &delta_x, &delta_y));
    CHECK(delta_x == 1.5f * cell_width && delta_y == -2.0f * cell_height);
    CHECK(!ui_item_scroll(&fixture.ui, scene.ids[right_list], &delta_x, &delta_y));
    CHECK(delta_x == 0.0f && delta_y == 0.0f);
    CHECK(!ui_item_scroll(&fixture.ui, scene.ids[2], &delta_x, &delta_y));
    CHECK(!ui_item_scroll(&fixture.ui, 0, &delta_x, &delta_y));
    CHECK(fixture.ui.scroll_target_count == 1);

    // Pixels are summed over the frame, per item; the topmost scrollable item gets them.
    frame_begin(&fixture);
    PlatformEvent pixels = event_scroll(450.0f, 120.0f, 3.0f, 10.5f, ScrollPhase::Single, false);
    CHECK(ui_handle_event(&fixture.ui, &pixels));
    CHECK(ui_handle_event(&fixture.ui, &pixels));
    pixels = event_scroll(150.0f, 350.0f, 0.0f, -7.0f, ScrollPhase::Single, false);
    CHECK(ui_handle_event(&fixture.ui, &pixels));
    pixels = event_scroll(450.0f, 120.0f, -1.0f, 4.0f, ScrollPhase::Single, false);
    CHECK(ui_handle_event(&fixture.ui, &pixels));
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    CHECK(ui_item_scroll(&fixture.ui, scene.ids[right_list], &delta_x, &delta_y) && delta_x == 5.0f && delta_y == 25.0f);
    CHECK(ui_item_scroll(&fixture.ui, scene.ids[inner], &delta_x, &delta_y) && delta_x == 0.0f && delta_y == -7.0f);
    CHECK(!ui_item_scroll(&fixture.ui, scene.ids[left_list], &delta_x, &delta_y));
    // Scrolling does not move the pointer.
    CHECK(!fixture.ui.is_pointer_inside && fixture.ui.hovered_item_id == 0);

    // The next frame starts empty.
    scene_show(&fixture, &scene);
    CHECK(!ui_item_scroll(&fixture.ui, scene.ids[right_list], &delta_x, &delta_y) && fixture.ui.scroll_target_count == 0);

    // A gesture stays with the item it began on, wherever the pointer goes, through its momentum
    // and across frames.
    frame_begin(&fixture);
    PlatformEvent gesture = event_scroll(50.0f, 300.0f, 0.0f, -1.0f, ScrollPhase::Begin, false);
    CHECK(ui_handle_event(&fixture.ui, &gesture));
    gesture = event_scroll(450.0f, 300.0f, 0.0f, -2.0f, ScrollPhase::Continue, false);
    CHECK(ui_handle_event(&fixture.ui, &gesture));
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    CHECK(ui_item_scroll(&fixture.ui, scene.ids[left_list], &delta_x, &delta_y) && delta_y == -3.0f);
    CHECK(!ui_item_scroll(&fixture.ui, scene.ids[right_list], &delta_x, &delta_y));
    CHECK(fixture.ui.scroll_gesture_item_id == scene.ids[left_list]);
    frame_begin(&fixture);
    move_pointer(&fixture, 450.0f, 300.0f);
    gesture = event_scroll(450.0f, 300.0f, 0.0f, -4.0f, ScrollPhase::Continue, false);
    CHECK(ui_handle_event(&fixture.ui, &gesture));
    gesture = event_scroll(450.0f, 300.0f, 0.0f, 0.0f, ScrollPhase::End, false);
    CHECK(ui_handle_event(&fixture.ui, &gesture));
    gesture = event_scroll(150.0f, 350.0f, 0.0f, -8.0f, ScrollPhase::Momentum, false);
    CHECK(ui_handle_event(&fixture.ui, &gesture));
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    CHECK(ui_item_scroll(&fixture.ui, scene.ids[left_list], &delta_x, &delta_y) && delta_y == -12.0f);
    CHECK(!ui_item_scroll(&fixture.ui, scene.ids[right_list], &delta_x, &delta_y));
    CHECK(!ui_item_scroll(&fixture.ui, scene.ids[inner], &delta_x, &delta_y));

    // A wheel in between goes to what is under the pointer and leaves the gesture alone.
    frame_begin(&fixture);
    wheel = event_scroll(450.0f, 300.0f, 0.0f, 1.0f, ScrollPhase::Single, true);
    CHECK(ui_handle_event(&fixture.ui, &wheel));
    gesture = event_scroll(450.0f, 300.0f, 0.0f, -16.0f, ScrollPhase::Momentum, false);
    CHECK(ui_handle_event(&fixture.ui, &gesture));
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    CHECK(ui_item_scroll(&fixture.ui, scene.ids[right_list], &delta_x, &delta_y) && delta_y == cell_height);
    CHECK(ui_item_scroll(&fixture.ui, scene.ids[left_list], &delta_x, &delta_y) && delta_y == -16.0f);

    // The next gesture begins on what is under the pointer then.
    frame_begin(&fixture);
    gesture = event_scroll(150.0f, 350.0f, 0.0f, 2.0f, ScrollPhase::Begin, false);
    CHECK(ui_handle_event(&fixture.ui, &gesture));
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    CHECK(ui_item_scroll(&fixture.ui, scene.ids[inner], &delta_x, &delta_y) && delta_x == 0.0f && delta_y == 2.0f);
    CHECK(!ui_item_scroll(&fixture.ui, scene.ids[left_list], &delta_x, &delta_y));

    // A gesture that began on nothing scrollable goes nowhere, also when it comes over a list.
    frame_begin(&fixture);
    gesture = event_scroll(900.0f, 700.0f, 0.0f, -1.0f, ScrollPhase::Begin, false);
    CHECK(ui_handle_event(&fixture.ui, &gesture));
    gesture = event_scroll(450.0f, 300.0f, 0.0f, -2.0f, ScrollPhase::Continue, false);
    CHECK(ui_handle_event(&fixture.ui, &gesture));
    gesture = event_scroll(450.0f, 300.0f, 0.0f, -2.0f, ScrollPhase::Momentum, false);
    CHECK(ui_handle_event(&fixture.ui, &gesture));
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    CHECK(fixture.ui.scroll_target_count == 0 && fixture.ui.scroll_gesture_item_id == 0);

    // Deltas that are not numbers count as nothing; huge ones stay finite.
    frame_begin(&fixture);
    wheel = event_scroll(450.0f, 300.0f, NAN, NAN, ScrollPhase::Single, false);
    CHECK(ui_handle_event(&fixture.ui, &wheel));
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    CHECK(!ui_item_scroll(&fixture.ui, scene.ids[right_list], &delta_x, &delta_y) && delta_x == 0.0f && delta_y == 0.0f);
    frame_begin(&fixture);
    wheel = event_scroll(450.0f, 300.0f, INFINITY, -3.0e38f, ScrollPhase::Single, true);
    for (uint32_t index = 0; index < 10; index += 1) CHECK(ui_handle_event(&fixture.ui, &wheel));
    scene_draw(&fixture, &scene);
    ui_end_frame(&fixture.ui);
    CHECK(ui_item_scroll(&fixture.ui, scene.ids[right_list], &delta_x, &delta_y));
    CHECK(delta_x > 0.0f && delta_x < INFINITY && delta_y < 0.0f && delta_y > -INFINITY);
    wheel = event_scroll(NAN, NAN, 1.0f, 1.0f, ScrollPhase::Single, false);
    frame_begin(&fixture);
    CHECK(ui_handle_event(&fixture.ui, &wheel));
    CHECK(fixture.ui.scroll_target_count == 0);
    ui_end_frame(&fixture.ui);
    fixture_destroy(&fixture);
}

// One frame with the events of a scroll gesture over the list of the scene; what they scroll it by.
static void gesture_frame(Fixture *fixture, Scene *scene, const PlatformEvent *events, uint32_t event_count, float *delta_x,
                          float *delta_y) {
    frame_begin(fixture);
    for (uint32_t index = 0; index < event_count; index += 1) CHECK(ui_handle_event(&fixture->ui, &events[index]));
    scene_draw(fixture, scene);
    ui_end_frame(&fixture->ui);
    bool is_scrolled = ui_item_scroll(&fixture->ui, scene->ids[0], delta_x, delta_y);
    CHECK(is_scrolled == (*delta_x != 0.0f || *delta_y != 0.0f));
}

static PlatformEvent gesture_event(float delta_x, float delta_y, ScrollPhase phase) {
    return event_scroll(200.0f, 300.0f, delta_x, delta_y, phase, false);
}

// A scroll gesture keeps to one axis (ui_handle_event), at one pixel per point and at two.
static void test_scroll_gesture_axis(float scale_factor) {
    Fixture fixture = {};
    fixture_create(&fixture, scale_factor);
    Scene scene = {};
    scene_add(&scene, ui_id(string_literal("list"), 0), {0.0f, 0.0f, 400.0f, 600.0f}, true);
    scene_show(&fixture, &scene);
    const Ui *ui = &fixture.ui;
    float distance = UI_SCROLL_AXIS_DISTANCE * scale_factor;
    CHECK(distance >= 4.0f);
    float delta_x = 0.0f;
    float delta_y = 0.0f;
    PlatformEvent event = {};

    // Down with some movement sideways, as fingers on a trackpad do it: the vertical deltas scroll
    // at once, the horizontal ones never, however large they get once the axis is decided, and
    // the momentum keeps to the axis.
    event = gesture_event(-1.0f, -1.0f, ScrollPhase::Begin);
    gesture_frame(&fixture, &scene, &event, 1, &delta_x, &delta_y);
    CHECK(delta_x == 0.0f && delta_y == -1.0f && ui->scroll_gesture_axis == UiScrollAxis::Undecided);
    event = gesture_event(-2.0f, -distance, ScrollPhase::Continue);
    gesture_frame(&fixture, &scene, &event, 1, &delta_x, &delta_y);
    CHECK(delta_x == 0.0f && delta_y == -distance && ui->scroll_gesture_axis == UiScrollAxis::Vertical);
    PlatformEvent rest[4] = {gesture_event(-500.0f, -1.0f, ScrollPhase::Continue),
                             gesture_event(40.0f, 0.0f, ScrollPhase::Continue), gesture_event(0.0f, 0.0f, ScrollPhase::End),
                             gesture_event(-30.0f, -7.0f, ScrollPhase::Momentum)};
    gesture_frame(&fixture, &scene, rest, 4, &delta_x, &delta_y);
    CHECK(delta_x == 0.0f && delta_y == -8.0f && ui->scroll_gesture_axis == UiScrollAxis::Vertical);

    // Sideways: nothing moves sideways until the gesture has moved the distance that way; then it
    // scrolls by all of that at once and by its horizontal deltas alone, momentum included. The
    // vertical deltas in front of the decision have scrolled.
    event = gesture_event(1.0f, 0.0f, ScrollPhase::Begin);
    gesture_frame(&fixture, &scene, &event, 1, &delta_x, &delta_y);
    CHECK(delta_x == 0.0f && delta_y == 0.0f && ui->scroll_gesture_axis == UiScrollAxis::Undecided);
    event = gesture_event(distance - 2.0f, 1.0f, ScrollPhase::Continue);
    gesture_frame(&fixture, &scene, &event, 1, &delta_x, &delta_y);
    CHECK(delta_x == 0.0f && delta_y == 1.0f && ui->scroll_gesture_axis == UiScrollAxis::Undecided);
    event = gesture_event(1.0f, 0.5f, ScrollPhase::Continue);
    gesture_frame(&fixture, &scene, &event, 1, &delta_x, &delta_y);
    CHECK(delta_x == distance && delta_y == 0.0f && ui->scroll_gesture_axis == UiScrollAxis::Horizontal);
    rest[0] = gesture_event(3.0f, 900.0f, ScrollPhase::Continue);
    rest[1] = gesture_event(-1.0f, -20.0f, ScrollPhase::Continue);
    rest[2] = gesture_event(0.0f, 0.0f, ScrollPhase::End);
    rest[3] = gesture_event(2.0f, -5.0f, ScrollPhase::Momentum);
    gesture_frame(&fixture, &scene, rest, 4, &delta_x, &delta_y);
    CHECK(delta_x == 4.0f && delta_y == 0.0f && ui->scroll_gesture_axis == UiScrollAxis::Horizontal);

    // The next gesture decides anew, and its first vertical delta scrolls again.
    event = gesture_event(3.0f, -3.0f, ScrollPhase::Begin);
    gesture_frame(&fixture, &scene, &event, 1, &delta_x, &delta_y);
    CHECK(delta_x == 0.0f && delta_y == -3.0f && ui->scroll_gesture_axis == UiScrollAxis::Undecided);
    CHECK(ui->scroll_gesture_delta_x == 3.0f && ui->scroll_gesture_delta_y == -3.0f);

    // Equally far along both: the vertical axis.
    event = gesture_event(distance, -distance, ScrollPhase::Begin);
    gesture_frame(&fixture, &scene, &event, 1, &delta_x, &delta_y);
    CHECK(delta_x == 0.0f && delta_y == -distance && ui->scroll_gesture_axis == UiScrollAxis::Vertical);
    event = gesture_event(-distance, distance, ScrollPhase::Begin);
    gesture_frame(&fixture, &scene, &event, 1, &delta_x, &delta_y);
    CHECK(delta_x == 0.0f && delta_y == distance && ui->scroll_gesture_axis == UiScrollAxis::Vertical);
    // A little further sideways than down: the horizontal one, and the event that decides
    // scrolls sideways alone.
    event = gesture_event(-distance, distance - 0.5f, ScrollPhase::Begin);
    gesture_frame(&fixture, &scene, &event, 1, &delta_x, &delta_y);
    CHECK(delta_x == -distance && delta_y == 0.0f && ui->scroll_gesture_axis == UiScrollAxis::Horizontal);

    // The distance is reached, not passed, and it is a distance in points.
    event = gesture_event(distance - 0.5f, 0.0f, ScrollPhase::Begin);
    gesture_frame(&fixture, &scene, &event, 1, &delta_x, &delta_y);
    CHECK(delta_x == 0.0f && delta_y == 0.0f && ui->scroll_gesture_axis == UiScrollAxis::Undecided);
    event = gesture_event(0.5f, 0.0f, ScrollPhase::Continue);
    gesture_frame(&fixture, &scene, &event, 1, &delta_x, &delta_y);
    CHECK(delta_x == distance && delta_y == 0.0f && ui->scroll_gesture_axis == UiScrollAxis::Horizontal);
    event = gesture_event(4.0f, 0.0f, ScrollPhase::Begin);
    gesture_frame(&fixture, &scene, &event, 1, &delta_x, &delta_y);
    CHECK((delta_x == 4.0f) == (scale_factor == 1.0f) && delta_y == 0.0f);
    CHECK((ui->scroll_gesture_axis == UiScrollAxis::Horizontal) == (scale_factor == 1.0f));

    // What counts is where the gesture has got to, not how far the fingers went on the way:
    // there and back is no distance.
    PlatformEvent wiggle[5] = {gesture_event(distance - 1.0f, 0.0f, ScrollPhase::Begin),
                               gesture_event(1.0f - distance, 0.0f, ScrollPhase::Continue),
                               gesture_event(1.0f - distance, 0.0f, ScrollPhase::Continue),
                               gesture_event(distance - 1.0f, 0.0f, ScrollPhase::Continue),
                               gesture_event(distance - 1.0f, 0.0f, ScrollPhase::Continue)};
    gesture_frame(&fixture, &scene, wiggle, 5, &delta_x, &delta_y);
    CHECK(delta_x == 0.0f && delta_y == 0.0f && ui->scroll_gesture_axis == UiScrollAxis::Undecided);
    CHECK(ui->scroll_gesture_delta_x == distance - 1.0f);
    event = gesture_event(1.0f, 0.0f, ScrollPhase::Continue);
    gesture_frame(&fixture, &scene, &event, 1, &delta_x, &delta_y);
    CHECK(delta_x == distance && ui->scroll_gesture_axis == UiScrollAxis::Horizontal);

    // Neither the End nor the momentum decides for a gesture that has not moved the distance:
    // what it moved sideways is dropped, until the momentum takes it that far.
    PlatformEvent small[3] = {gesture_event(distance - 2.0f, 0.0f, ScrollPhase::Begin),
                              gesture_event(0.0f, 0.0f, ScrollPhase::End), gesture_event(1.0f, 0.0f, ScrollPhase::Momentum)};
    gesture_frame(&fixture, &scene, small, 3, &delta_x, &delta_y);
    CHECK(delta_x == 0.0f && delta_y == 0.0f && ui->scroll_gesture_axis == UiScrollAxis::Undecided);
    event = gesture_event(2.0f, 0.0f, ScrollPhase::Momentum);
    gesture_frame(&fixture, &scene, &event, 1, &delta_x, &delta_y);
    CHECK(delta_x == distance + 1.0f && delta_y == 0.0f && ui->scroll_gesture_axis == UiScrollAxis::Horizontal);

    // A Scroll that is no gesture scrolls by both deltas, also in the middle of a gesture, whose
    // axis it leaves alone.
    PlatformEvent mixed[3] = {gesture_event(0.0f, -distance, ScrollPhase::Begin),
                              gesture_event(7.0f, 3.0f, ScrollPhase::Single),
                              gesture_event(9.0f, -2.0f, ScrollPhase::Continue)};
    gesture_frame(&fixture, &scene, mixed, 3, &delta_x, &delta_y);
    CHECK(delta_x == 7.0f && delta_y == 1.0f - distance && ui->scroll_gesture_axis == UiScrollAxis::Vertical);

    // Deltas in rows become pixels before they count, and one that is not a number counts as 0.
    float cell_width = fixture.atlas.cell_width;
    event = event_scroll(200.0f, 300.0f, 1.0f, NAN, ScrollPhase::Begin, true);
    gesture_frame(&fixture, &scene, &event, 1, &delta_x, &delta_y);
    CHECK(cell_width >= distance && delta_x == cell_width && delta_y == 0.0f);
    CHECK(ui->scroll_gesture_axis == UiScrollAxis::Horizontal);
    PlatformEvent absurd[2] = {gesture_event(NAN, -1.0f, ScrollPhase::Begin),
                               gesture_event(INFINITY, -INFINITY, ScrollPhase::Continue)};
    gesture_frame(&fixture, &scene, absurd, 2, &delta_x, &delta_y);
    CHECK(delta_x == 0.0f && delta_y < -1.0e8f && delta_y > -INFINITY && ui->scroll_gesture_axis == UiScrollAxis::Vertical);

    // A gesture that began on nothing scrollable has no axis to decide.
    PlatformEvent nowhere[2] = {event_scroll(900.0f, 700.0f, 50.0f, 0.0f, ScrollPhase::Begin, false),
                                event_scroll(200.0f, 300.0f, 50.0f, 0.0f, ScrollPhase::Continue, false)};
    gesture_frame(&fixture, &scene, nowhere, 2, &delta_x, &delta_y);
    CHECK(delta_x == 0.0f && delta_y == 0.0f && ui->scroll_gesture_axis == UiScrollAxis::Undecided);
    fixture_destroy(&fixture);
}

// More scrolled items in one frame than there are targets: the first ones keep theirs.
static void test_scroll_target_limit() {
    Fixture fixture = {};
    fixture_create(&fixture, 2.0f);
    uint32_t item_count = UI_SCROLL_TARGET_LIMIT + 8;
    for (uint32_t frame = 0; frame < 2; frame += 1) {
        frame_begin(&fixture);
        if (frame == 1) {
            for (uint32_t pass = 0; pass < 2; pass += 1) {
                for (uint32_t index = 0; index < item_count; index += 1) {
                    PlatformEvent wheel = event_scroll((float)index * 40.0f + 5.0f, 10.0f, 0.0f, (float)(index + 1),
                                                       ScrollPhase::Single, false);
                    CHECK(ui_handle_event(&fixture.ui, &wheel));
                }
            }
        }
        for (uint32_t index = 0; index < item_count; index += 1) {
            uint64_t id = ui_id(string_literal("list"), index);
            ui_item(&fixture.ui, id, {(float)index * 40.0f, 0.0f, 40.0f, 100.0f}, true);
            float delta_x = 0.0f;
            float delta_y = 0.0f;
            bool is_scrolled = ui_item_scroll(&fixture.ui, id, &delta_x, &delta_y);
            CHECK(is_scrolled == (frame == 1 && index < UI_SCROLL_TARGET_LIMIT));
            if (is_scrolled) CHECK(delta_y == 2.0f * (float)(index + 1));
        }
        ui_end_frame(&fixture.ui);
        CHECK(fixture.ui.scroll_target_count == (frame == 1 ? UI_SCROLL_TARGET_LIMIT : 0u));
    }
    fixture_destroy(&fixture);
}

// A color no theme uses, so that a pixel nothing was drawn on is told apart from every control.
constexpr Color CANVAS_COLOR = {255, 0, 255, 255};

// What the draw list of the fixture looks like on screen, by the formulas of render/draw.h.
static Frame picture_create(const Fixture *fixture, Arena *arena) {
    Frame frame = frame_create(arena, (uint32_t)fixture->list.width, (uint32_t)fixture->list.height, CANVAS_COLOR);
    frame_render(&frame, &fixture->list, &fixture->atlas);
    return frame;
}

static bool picture_shows(const Frame *frame, float x, float y, Color color) {
    if (!(x >= 0.0f && y >= 0.0f && x < (float)frame->width && y < (float)frame->height)) return false;
    const uint8_t *pixel = frame_pixel(frame, (uint32_t)x, (uint32_t)y);
    return pixel[0] == color.blue && pixel[1] == color.green && pixel[2] == color.red;
}

// As picture_shows, for a color that was blended: each channel may be off by 2.
static bool picture_shows_nearly(const Frame *frame, float x, float y, Color color) {
    if (!(x >= 0.0f && y >= 0.0f && x < (float)frame->width && y < (float)frame->height)) return false;
    const uint8_t *pixel = frame_pixel(frame, (uint32_t)x, (uint32_t)y);
    return abs((int32_t)pixel[0] - color.blue) <= 2 && abs((int32_t)pixel[1] - color.green) <= 2 &&
           abs((int32_t)pixel[2] - color.red) <= 2;
}

// A box as ui.h describes it: `border` along the inside of the rectangle, `background` within, and
// nothing of it outside. Probes the corners and the middle of every side.
static bool picture_shows_box(const Frame *frame, Rectangle rectangle, float thickness, Color background, Color border) {
    float left = rectangle.x;
    float top = rectangle.y;
    float right = rectangle.x + rectangle.width - 1.0f;
    float bottom = rectangle.y + rectangle.height - 1.0f;
    float middle_x = floorf(rectangle.x + rectangle.width / 2.0f);
    float middle_y = floorf(rectangle.y + rectangle.height / 2.0f);
    float inset = thickness - 1.0f;
    bool is_bordered =
        picture_shows(frame, left, top, border) && picture_shows(frame, right, top, border) &&
        picture_shows(frame, left, bottom, border) && picture_shows(frame, right, bottom, border) &&
        picture_shows(frame, middle_x, top + inset, border) && picture_shows(frame, middle_x, bottom - inset, border) &&
        picture_shows(frame, left + inset, middle_y, border) && picture_shows(frame, right - inset, middle_y, border);
    bool is_filled = picture_shows(frame, left + thickness, top + thickness, background) &&
                     picture_shows(frame, right - thickness, top + thickness, background) &&
                     picture_shows(frame, left + thickness, bottom - thickness, background) &&
                     picture_shows(frame, right - thickness, bottom - thickness, background) &&
                     picture_shows(frame, middle_x, top + thickness, background) &&
                     picture_shows(frame, middle_x, bottom - thickness, background) &&
                     picture_shows(frame, left + thickness, middle_y, background) &&
                     picture_shows(frame, right - thickness, middle_y, background);
    bool is_bounded = picture_shows(frame, left - 1.0f, middle_y, CANVAS_COLOR) &&
                      picture_shows(frame, right + 1.0f, middle_y, CANVAS_COLOR) &&
                      picture_shows(frame, middle_x, top - 1.0f, CANVAS_COLOR) &&
                      picture_shows(frame, middle_x, bottom + 1.0f, CANVAS_COLOR);
    return is_bordered && is_filled && is_bounded;
}

// The part of an instance that its batch lets through.
static Rectangle instance_visible_rectangle(const DrawList *list, uint64_t instance_index) {
    const DrawInstance *instance = &list->instances.items[instance_index];
    for (uint64_t batch_index = 0; batch_index < list->batches.count; batch_index += 1) {
        const DrawBatch *batch = &list->batches.items[batch_index];
        if (instance_index < batch->first_instance ||
            instance_index >= (uint64_t)batch->first_instance + batch->instance_count)
            continue;
        return rectangle_intersect({instance->x, instance->y, instance->width, instance->height}, batch->clip);
    }
    return {};
}

// No instance from `first_instance` on shows a pixel outside `bounds`.
static bool instances_are_inside(const DrawList *list, uint64_t first_instance, Rectangle bounds) {
    for (uint64_t index = first_instance; index < list->instances.count; index += 1) {
        Rectangle visible = instance_visible_rectangle(list, index);
        if (visible.width == 0.0f) continue;
        bool is_inside = visible.x >= bounds.x && visible.y >= bounds.y &&
                         visible.x + visible.width <= bounds.x + bounds.width &&
                         visible.y + visible.height <= bounds.y + bounds.height;
        if (!is_inside) return false;
    }
    return true;
}

static uint32_t glyph_instance_count(const DrawList *list, uint64_t first_instance, Color color) {
    uint32_t count = 0;
    for (uint64_t index = first_instance; index < list->instances.count; index += 1) {
        const DrawInstance *instance = &list->instances.items[index];
        if (instance->kind != DrawKind::Rectangle && colors_are_equal(instance->color, color)) count += 1;
    }
    return count;
}

static uint32_t rectangle_instance_count(const DrawList *list, uint64_t first_instance, Color color) {
    uint32_t count = 0;
    for (uint64_t index = first_instance; index < list->instances.count; index += 1) {
        const DrawInstance *instance = &list->instances.items[index];
        if (instance->kind == DrawKind::Rectangle && colors_are_equal(instance->color, color)) count += 1;
    }
    return count;
}

// Where the first cell of a run of ASCII text was put, from its first glyph instance.
static bool text_origin_find(const Fixture *fixture, uint64_t first_instance, uint8_t first_letter, float *x, float *y) {
    Fixture *writable = (Fixture *)fixture;
    for (uint64_t index = first_instance; index < fixture->list.instances.count; index += 1) {
        const DrawInstance *instance = &fixture->list.instances.items[index];
        if (instance->kind != DrawKind::Glyph) continue;
        AtlasGlyph glyph = glyph_of_color(writable, {&first_letter, 1}, instance->color);
        *x = instance->x - (float)glyph.offset_x;
        *y = instance->y - (float)glyph.offset_y;
        return true;
    }
    return false;
}

static void test_text_and_box() {
    Fixture fixture = {};
    fixture_create(&fixture, 2.0f);
    Arena arena = arena_create(64 << 20);
    UiMetrics metrics = ui_metrics(&fixture.atlas);

    frame_begin(&fixture);
    CHECK(ui_text(&fixture.ui, 100.0f, 50.0f, string_literal("Find"), ThemeColor::Text, FontStyle::Regular, 100) == 4);
    CHECK(fixture.list.instances.count == 4);
    CHECK(glyph_instance_count(&fixture.list, 0, theme_color(&fixture, ThemeColor::Text)) == 4);
    float text_x = 0.0f;
    float text_y = 0.0f;
    CHECK(text_origin_find(&fixture, 0, 'F', &text_x, &text_y) && text_x == 100.0f && text_y == 50.0f);

    // Escapes in the theme's escape color; the limit cuts.
    uint64_t first_instance = fixture.list.instances.count;
    CHECK(ui_text(&fixture.ui, 100.0f, 100.0f,
                  string_literal("a\x01"
                                 "b"),
                  ThemeColor::TextDim, FontStyle::Bold, 100) == 4);
    CHECK(glyph_instance_count(&fixture.list, first_instance, theme_color(&fixture, ThemeColor::TextDim)) == 2);
    CHECK(glyph_instance_count(&fixture.list, first_instance, theme_color(&fixture, ThemeColor::EscapeText)) == 2);
    first_instance = fixture.list.instances.count;
    CHECK(ui_text(&fixture.ui, 100.0f, 150.0f, string_literal("abcdef"), ThemeColor::Text, FontStyle::Regular, 3) == 3);
    CHECK(fixture.list.instances.count == first_instance + 3);
    CHECK(ui_text(&fixture.ui, 100.0f, 150.0f, {}, ThemeColor::Text, FontStyle::Regular, 3) == 0);
    CHECK(ui_text(&fixture.ui, 100.0f, 150.0f, string_literal("abc"), ThemeColor::Text, FontStyle::Regular, 0) == 0);

    Rectangle box = {300.0f, 200.0f, 120.0f, 80.0f};
    first_instance = fixture.list.instances.count;
    ui_box(&fixture.ui, box, ThemeColor::PanelBackground, ThemeColor::Border);
    CHECK(instances_are_inside(&fixture.list, first_instance, box));
    // A box too small for an inside is all border; one without pixels is nothing.
    Rectangle small_box = {500.0f, 200.0f, metrics.border * 2.0f, metrics.border};
    ui_box(&fixture.ui, small_box, ThemeColor::PanelBackground, ThemeColor::Border);
    first_instance = fixture.list.instances.count;
    ui_box(&fixture.ui, {600.0f, 200.0f, 0.0f, 50.0f}, ThemeColor::PanelBackground, ThemeColor::Border);
    ui_box(&fixture.ui, {600.0f, 200.0f, -5.0f, 50.0f}, ThemeColor::PanelBackground, ThemeColor::Border);
    ui_box(&fixture.ui, {NAN, 200.0f, 50.0f, 50.0f}, ThemeColor::PanelBackground, ThemeColor::Border);
    CHECK(fixture.list.instances.count == first_instance);
    ui_end_frame(&fixture.ui);

    Frame picture = picture_create(&fixture, &arena);
    CHECK(picture_shows_box(&picture, box, metrics.border, theme_color(&fixture, ThemeColor::PanelBackground),
                            theme_color(&fixture, ThemeColor::Border)));
    CHECK(picture_shows(&picture, small_box.x, small_box.y, theme_color(&fixture, ThemeColor::Border)));
    CHECK(picture_shows(&picture, small_box.x + small_box.width - 1.0f, small_box.y + small_box.height - 1.0f,
                        theme_color(&fixture, ThemeColor::Border)));
    CHECK(picture_shows(&picture, small_box.x + small_box.width, small_box.y, CANVAS_COLOR));
    CHECK(fixture.ui.items.count == 0);
    arena_destroy(&arena);
    fixture_destroy(&fixture);
}

struct ButtonLook {
    ThemeColor background;
    ThemeColor border;
    ThemeColor text;
};

// One frame with one button over an item that fills the frame; reports what the button returned.
static bool button_frame(Fixture *fixture, Rectangle rectangle, String label, UiButtonOptions options,
                         const PlatformEvent *events, uint32_t event_count, UiItemState *below) {
    frame_begin(fixture);
    for (uint32_t index = 0; index < event_count; index += 1) CHECK(ui_handle_event(&fixture->ui, &events[index]));
    UiItemState below_state =
        ui_item(&fixture->ui, ui_id(string_literal("below"), 0), {0.0f, 0.0f, FRAME_WIDTH, FRAME_HEIGHT}, false);
    if (below != nullptr) *below = below_state;
    bool was_activated = ui_button(&fixture->ui, ui_id(string_literal("button"), 0), rectangle, label, options);
    ui_end_frame(&fixture->ui);
    return was_activated;
}

static void button_look_check(Fixture *fixture, Arena *arena, Rectangle rectangle, uint32_t glyph_count, ButtonLook look) {
    uint64_t arena_mark = arena->used_size;
    Frame picture = picture_create(fixture, arena);
    CHECK(picture_shows_box(&picture, rectangle, fixture->ui.metrics.border, theme_color(fixture, look.background),
                            theme_color(fixture, look.border)));
    CHECK(glyph_instance_count(&fixture->list, 0, theme_color(fixture, look.text)) == glyph_count);
    CHECK(instances_are_inside(&fixture->list, 0, rectangle));
    arena_rewind(arena, arena_mark);
}

static void test_button() {
    Fixture fixture = {};
    fixture_create(&fixture, 2.0f);
    Arena arena = arena_create(64 << 20);
    UiMetrics metrics = ui_metrics(&fixture.atlas);
    String label = string_literal("Save all");
    frame_begin(&fixture);
    float width = ui_button_width(&fixture.ui, label);
    ui_end_frame(&fixture.ui);
    CHECK(width == 8.0f * metrics.cell_width + 2.0f * metrics.padding_x + 2.0f * metrics.border);
    Rectangle rectangle = {100.0f, 100.0f, width, metrics.row_height};
    float inside_x = 150.0f;
    float inside_y = 120.0f;
    ButtonLook normal = {ThemeColor::ControlBackground, ThemeColor::ControlBorder, ThemeColor::ControlText};
    ButtonLook hovered = {ThemeColor::ControlBackgroundHovered, ThemeColor::ControlBorder, ThemeColor::ControlText};
    ButtonLook pressed = {ThemeColor::ControlBackgroundPressed, ThemeColor::ControlBorder, ThemeColor::ControlText};
    ButtonLook active = {ThemeColor::ControlBackgroundActive, ThemeColor::Accent, ThemeColor::ControlText};
    ButtonLook active_hovered = {ThemeColor::ControlBackgroundActiveHovered, ThemeColor::Accent, ThemeColor::ControlText};
    ButtonLook active_pressed = {ThemeColor::ControlBackgroundActivePressed, ThemeColor::Accent, ThemeColor::ControlText};
    ButtonLook disabled = {ThemeColor::ControlBackground, ThemeColor::Border, ThemeColor::TextDisabled};

    // At rest: the box, the label centered in it with the padding of the metrics, one batch.
    CHECK(!button_frame(&fixture, rectangle, label, {}, nullptr, 0, nullptr));
    button_look_check(&fixture, &arena, rectangle, 7, normal);
    CHECK(fixture.list.batches.count == 1);
    float text_x = 0.0f;
    float text_y = 0.0f;
    CHECK(text_origin_find(&fixture, 0, 'S', &text_x, &text_y));
    CHECK(text_x == rectangle.x + metrics.border + metrics.padding_x);
    CHECK(text_y == rectangle.y + metrics.padding_y);
    CHECK(fixture.ui.pointer_shape == PointerShape::Arrow);

    // Hovered, pressed, dragged off while held, and back.
    PlatformEvent events[4];
    events[0] = event_move(inside_x, inside_y);
    CHECK(!button_frame(&fixture, rectangle, label, {}, events, 1, nullptr));
    button_look_check(&fixture, &arena, rectangle, 7, hovered);
    events[0] = event_press(inside_x, inside_y, PointerButton::Left, 1, 0);
    CHECK(!button_frame(&fixture, rectangle, label, {}, events, 1, nullptr));
    button_look_check(&fixture, &arena, rectangle, 7, pressed);
    events[0] = event_move(20.0f, 20.0f);
    UiItemState below = {};
    CHECK(!button_frame(&fixture, rectangle, label, {}, events, 1, &below));
    button_look_check(&fixture, &arena, rectangle, 7, normal);
    CHECK(!below.is_hovered && !below.is_pressed);
    events[0] = event_move(inside_x, inside_y);
    CHECK(!button_frame(&fixture, rectangle, label, {}, events, 1, nullptr));
    button_look_check(&fixture, &arena, rectangle, 7, pressed);
    events[0] = event_release(inside_x, inside_y, PointerButton::Left);
    CHECK(button_frame(&fixture, rectangle, label, {}, events, 1, &below));
    button_look_check(&fixture, &arena, rectangle, 7, hovered);
    CHECK(!below.was_pressed && !below.was_activated);
    CHECK(!button_frame(&fixture, rectangle, label, {}, nullptr, 0, nullptr));

    // Press and release within one frame; a release elsewhere.
    events[0] = event_press(inside_x, inside_y, PointerButton::Left, 1, 0);
    events[1] = event_release(inside_x, inside_y, PointerButton::Left);
    CHECK(button_frame(&fixture, rectangle, label, {}, events, 2, nullptr));
    events[1] = event_release(20.0f, 20.0f, PointerButton::Left);
    CHECK(!button_frame(&fixture, rectangle, label, {}, events, 2, &below));
    CHECK(!below.was_activated && below.is_hovered);
    button_look_check(&fixture, &arena, rectangle, 7, normal);

    // Active: backgrounds of its own and the accent border in every state, none of them a
    // background that a button beside it which is not active can have.
    UiButtonOptions active_options = {};
    active_options.is_active = true;
    CHECK(!button_frame(&fixture, rectangle, label, active_options, nullptr, 0, nullptr));
    button_look_check(&fixture, &arena, rectangle, 7, active);
    events[0] = event_move(inside_x, inside_y);
    CHECK(!button_frame(&fixture, rectangle, label, active_options, events, 1, nullptr));
    button_look_check(&fixture, &arena, rectangle, 7, active_hovered);
    events[0] = event_press(inside_x, inside_y, PointerButton::Left, 1, 0);
    CHECK(!button_frame(&fixture, rectangle, label, active_options, events, 1, nullptr));
    button_look_check(&fixture, &arena, rectangle, 7, active_pressed);
    events[0] = event_move(20.0f, 20.0f);
    CHECK(!button_frame(&fixture, rectangle, label, active_options, events, 1, nullptr));
    button_look_check(&fixture, &arena, rectangle, 7, active);
    events[0] = event_release(20.0f, 20.0f, PointerButton::Left);
    CHECK(!button_frame(&fixture, rectangle, label, active_options, events, 1, nullptr));
    events[0] = event_press(inside_x, inside_y, PointerButton::Left, 1, 0);
    events[1] = event_release(inside_x, inside_y, PointerButton::Left);
    CHECK(button_frame(&fixture, rectangle, label, active_options, events, 2, nullptr));
    for (uint32_t theme_index = 0; theme_index < THEME_BUILT_IN_COUNT; theme_index += 1) {
        Theme theme = {};
        CHECK(theme_set_built_in(&theme, theme_built_in_name(theme_index)));
        const ThemeColor plain_colors[3] = {ThemeColor::ControlBackground, ThemeColor::ControlBackgroundHovered,
                                            ThemeColor::ControlBackgroundPressed};
        const ThemeColor active_colors[3] = {ThemeColor::ControlBackgroundActive, ThemeColor::ControlBackgroundActiveHovered,
                                             ThemeColor::ControlBackgroundActivePressed};
        for (uint32_t active_index = 0; active_index < 3; active_index += 1) {
            Color active_color = theme.colors[(uint32_t)active_colors[active_index]];
            for (uint32_t plain_index = 0; plain_index < 3; plain_index += 1) {
                CHECK(!colors_are_equal(active_color, theme.colors[(uint32_t)plain_colors[plain_index]]));
            }
            for (uint32_t other_index = 0; other_index < active_index; other_index += 1) {
                CHECK(!colors_are_equal(active_color, theme.colors[(uint32_t)active_colors[other_index]]));
            }
        }
    }

    // Disabled: dim, the same whatever the pointer does, never activated, and what lies under it
    // does not get the press either.
    UiButtonOptions disabled_options = {};
    disabled_options.is_disabled = true;
    events[0] = event_move(20.0f, 20.0f);
    CHECK(!button_frame(&fixture, rectangle, label, disabled_options, events, 1, nullptr));
    button_look_check(&fixture, &arena, rectangle, 7, disabled);
    events[0] = event_move(inside_x, inside_y);
    CHECK(!button_frame(&fixture, rectangle, label, disabled_options, events, 1, &below));
    button_look_check(&fixture, &arena, rectangle, 7, disabled);
    CHECK(!below.is_hovered);
    events[0] = event_press(inside_x, inside_y, PointerButton::Left, 1, 0);
    CHECK(!button_frame(&fixture, rectangle, label, disabled_options, events, 1, &below));
    button_look_check(&fixture, &arena, rectangle, 7, disabled);
    CHECK(!below.was_pressed && !below.is_pressed);
    events[0] = event_release(inside_x, inside_y, PointerButton::Left);
    CHECK(!button_frame(&fixture, rectangle, label, disabled_options, events, 1, &below));
    CHECK(!below.was_activated);
    disabled_options.is_active = true;
    CHECK(!button_frame(&fixture, rectangle, label, disabled_options, nullptr, 0, nullptr));
    CHECK(glyph_instance_count(&fixture.list, 0, theme_color(&fixture, ThemeColor::TextDisabled)) == 7);

    // A wider and higher button centers its label to the pixel.
    Rectangle large = {100.0f, 300.0f, width + 101.0f, metrics.row_height + 31.0f};
    events[0] = event_move(20.0f, 20.0f);
    CHECK(!button_frame(&fixture, large, label, {}, events, 1, nullptr));
    button_look_check(&fixture, &arena, large, 7, normal);
    CHECK(text_origin_find(&fixture, 0, 'S', &text_x, &text_y));
    float left_margin = text_x - large.x;
    float right_margin = large.x + large.width - (text_x + 8.0f * metrics.cell_width);
    float top_margin = text_y - large.y;
    float bottom_margin = large.y + large.height - (text_y + metrics.cell_height);
    CHECK(float_is_whole(text_x) && float_is_whole(text_y));
    CHECK(fabsf(left_margin - right_margin) <= 1.0f && fabsf(top_margin - bottom_margin) <= 1.0f);
    arena_destroy(&arena);
    fixture_destroy(&fixture);
}

// Labels that do not fit, and rectangles that hold nothing: never a pixel outside the button.
static void test_button_label_cut() {
    Fixture fixture = {};
    fixture_create(&fixture, 2.0f);
    Arena arena = arena_create(64 << 20);
    UiMetrics metrics = ui_metrics(&fixture.atlas);
    ButtonLook normal = {ThemeColor::ControlBackground, ThemeColor::ControlBorder, ThemeColor::ControlText};
    String label = string_literal("Longer label");

    // A label that fits inside the border is drawn whole, also where its padding has no room.
    Rectangle tight = {100.0f, 100.0f, 2.0f * metrics.border + 12.5f * metrics.cell_width, metrics.row_height};
    CHECK(!button_frame(&fixture, tight, label, {}, nullptr, 0, nullptr));
    button_look_check(&fixture, &arena, tight, 11, normal);

    // One that does not fit is cut to the cells that leave the padding free, the last of them an
    // ellipsis: every width from nothing to more than enough.
    AtlasGlyph ellipsis =
        glyph_of_color(&fixture, string_literal("\xE2\x80\xA6"), theme_color(&fixture, ThemeColor::ControlText));
    for (float width = 0.0f; width <= 16.0f * metrics.cell_width; width += 3.0f) {
        Rectangle rectangle = {100.0f, 100.0f, width, metrics.row_height};
        CHECK(!button_frame(&fixture, rectangle, label, {}, nullptr, 0, nullptr));
        CHECK(instances_are_inside(&fixture.list, 0, rectangle));
        float inside_cells = floorf((width - 2.0f * metrics.border) / metrics.cell_width);
        float padded_cells = floorf((width - 2.0f * (metrics.border + metrics.padding_x)) / metrics.cell_width);
        bool is_cut = inside_cells < 12.0f;
        uint32_t letter_cells = !is_cut ? 12 : padded_cells > 1.0f ? (uint32_t)padded_cells - 1 : 0;
        // The space of the label has no glyph.
        uint32_t expected = letter_cells > 6 ? letter_cells - 1 : letter_cells;
        if (is_cut && inside_cells >= 1.0f) expected += 1;
        CHECK(glyph_instance_count(&fixture.list, 0, theme_color(&fixture, ThemeColor::ControlText)) == expected);
        if (!is_cut || expected == 0) continue;
        DrawInstance last = fixture.list.instances.items[fixture.list.instances.count - 1];
        CHECK(last.kind == DrawKind::Glyph && last.atlas_x == (float)ellipsis.atlas_x &&
              last.atlas_y == (float)ellipsis.atlas_y);
        if (letter_cells == 0) continue;
        // The letters and the ellipsis leave the padding free on both sides, up to the part of a
        // cell that is left over, and sit in the middle.
        float text_x = 0.0f;
        float text_y = 0.0f;
        CHECK(text_origin_find(&fixture, 0, 'L', &text_x, &text_y));
        float text_end = text_x + (float)(letter_cells + 1) * metrics.cell_width;
        CHECK(text_x >= rectangle.x + metrics.border + metrics.padding_x);
        CHECK(text_end <= rectangle.x + rectangle.width - metrics.border - metrics.padding_x);
        CHECK(last.x - (float)ellipsis.offset_x == text_end - metrics.cell_width);
        CHECK(fabsf((text_x - rectangle.x) - (rectangle.x + rectangle.width - text_end)) <= 1.0f);
    }
    // A wide cluster is drawn whole or not at all; escapes keep their color.
    Rectangle four_cells = {100.0f, 100.0f, 2.0f * (metrics.border + metrics.padding_x) + 4.0f * metrics.cell_width,
                            metrics.row_height};
    CHECK(!button_frame(&fixture, four_cells,
                        string_literal("ab\xE4\xB8\xAD"
                                       "cdef"),
                        {}, nullptr, 0, nullptr));
    button_look_check(&fixture, &arena, four_cells, 3, normal);
    CHECK(!button_frame(&fixture, four_cells,
                        string_literal("a\xE4\xB8\xAD"
                                       "cdefg"),
                        {}, nullptr, 0, nullptr));
    button_look_check(&fixture, &arena, four_cells, 3, normal);
    Rectangle three_cells = {100.0f, 100.0f, 2.0f * metrics.border + 3.0f * metrics.cell_width, metrics.row_height};
    CHECK(!button_frame(&fixture, three_cells, string_literal("\x01z"), {}, nullptr, 0, nullptr));
    CHECK(glyph_instance_count(&fixture.list, 0, theme_color(&fixture, ThemeColor::EscapeText)) == 2);
    CHECK(glyph_instance_count(&fixture.list, 0, theme_color(&fixture, ThemeColor::ControlText)) == 1);
    CHECK(instances_are_inside(&fixture.list, 0, three_cells));
    // Too narrow for a letter beside the ellipsis: the ellipsis alone, without padding.
    CHECK(!button_frame(&fixture, three_cells, label, {}, nullptr, 0, nullptr));
    button_look_check(&fixture, &arena, three_cells, 1, normal);

    // Lower than a cell: the label is clipped to the inside of the border.
    Rectangle low = {100.0f, 100.0f, 300.0f, floorf(metrics.cell_height / 2.0f)};
    CHECK(!button_frame(&fixture, low, label, {}, nullptr, 0, nullptr));
    CHECK(glyph_instance_count(&fixture.list, 0, theme_color(&fixture, ThemeColor::ControlText)) == 11);
    CHECK(instances_are_inside(&fixture.list, 0, low));
    uint64_t arena_mark = arena.used_size;
    Frame picture = picture_create(&fixture, &arena);
    CHECK(picture_shows(&picture, low.x + 150.0f, low.y, theme_color(&fixture, ThemeColor::ControlBorder)));
    CHECK(picture_shows(&picture, low.x + 150.0f, low.y + low.height - 1.0f,
                        theme_color(&fixture, ThemeColor::ControlBorder)));
    CHECK(picture_shows(&picture, low.x + 150.0f, low.y + low.height, CANVAS_COLOR));
    arena_rewind(&arena, arena_mark);

    // Rectangles without pixels and an empty label.
    const Rectangle EMPTY_RECTANGLES[] = {
        {100.0f, 100.0f, 0.0f, 0.0f},     {100.0f, 100.0f, -50.0f, 40.0f}, {100.0f, 100.0f, 50.0f, -40.0f},
        {NAN, 100.0f, 50.0f, 40.0f},      {100.0f, 100.0f, NAN, 40.0f},    {-500.0f, -500.0f, 100.0f, 40.0f},
        {100.0f, 100.0f, INFINITY, 0.0f},
    };
    for (uint32_t index = 0; index < 7; index += 1) {
        CHECK(!button_frame(&fixture, EMPTY_RECTANGLES[index], label, {}, nullptr, 0, nullptr));
        CHECK(fixture.list.instances.count == 0);
        CHECK(fixture.ui.items.count == 1);
    }
    Rectangle plain = {100.0f, 100.0f, 200.0f, metrics.row_height};
    CHECK(!button_frame(&fixture, plain, {}, {}, nullptr, 0, nullptr));
    button_look_check(&fixture, &arena, plain, 0, normal);
    CHECK(!button_frame(&fixture, {100.0f, 100.0f, INFINITY, 40.0f}, label, {}, nullptr, 0, nullptr));
    CHECK(instances_are_inside(&fixture.list, 0, {0.0f, 0.0f, FRAME_WIDTH, FRAME_HEIGHT}));
    arena_destroy(&arena);
    fixture_destroy(&fixture);
}

static void test_list_row() {
    Fixture fixture = {};
    fixture_create(&fixture, 2.0f);
    UiMetrics metrics = ui_metrics(&fixture.atlas);
    uint64_t first_id = ui_id(string_literal("row"), 0);
    uint64_t second_id = ui_id(string_literal("row"), 1);
    Rectangle first = {0.0f, 100.0f, 400.0f, metrics.row_height};
    Rectangle second = {0.0f, 100.0f + metrics.row_height, 400.0f, metrics.row_height};
    Color hovered_color = theme_color(&fixture, ThemeColor::ListRowBackgroundHovered);
    Color selected_color = theme_color(&fixture, ThemeColor::ListRowBackgroundSelected);
    UiItemState first_state = {};
    UiItemState second_state = {};
    for (uint32_t frame = 0; frame < 5; frame += 1) {
        frame_begin(&fixture);
        if (frame == 1) move_pointer(&fixture, 50.0f, first.y + 5.0f);
        if (frame == 2) move_pointer(&fixture, 50.0f, second.y + 5.0f);
        if (frame == 3) {
            PlatformEvent press = event_press(50.0f, first.y + 5.0f, PointerButton::Left, 2, MODIFIER_COMMAND);
            CHECK(ui_handle_event(&fixture.ui, &press));
        }
        if (frame == 4) release_left(&fixture, 50.0f, first.y + 5.0f);
        first_state = ui_list_row(&fixture.ui, first_id, first, false);
        second_state = ui_list_row(&fixture.ui, second_id, second, frame >= 2);
        ui_end_frame(&fixture.ui);
        CHECK(instances_are_inside(&fixture.list, 0, {0.0f, 100.0f, 400.0f, 2.0f * metrics.row_height}));
        CHECK(fixture.ui.items.count == 2);
        // Neither hovered nor selected: nothing is drawn, the panel shows through.
        if (frame == 0) CHECK(fixture.list.instances.count == 0);
        if (frame == 1) {
            CHECK(first_state.is_hovered && !second_state.is_hovered);
            CHECK(fixture.list.instances.count == 1 && rectangle_instance_count(&fixture.list, 0, hovered_color) == 1);
            DrawInstance instance = fixture.list.instances.items[0];
            CHECK(instance.x == first.x && instance.y == first.y && instance.width == first.width &&
                  instance.height == first.height);
        }
        // Selected wins over hovered.
        if (frame == 2) {
            CHECK(second_state.is_hovered);
            CHECK(fixture.list.instances.count == 1 && rectangle_instance_count(&fixture.list, 0, selected_color) == 1);
            CHECK(fixture.list.instances.items[0].y == second.y);
        }
        if (frame == 3) {
            CHECK(first_state.was_pressed && first_state.is_pressed && first_state.press_count == 2);
            CHECK(first_state.modifiers == MODIFIER_COMMAND);
            CHECK(rectangle_instance_count(&fixture.list, 0, hovered_color) == 1);
            CHECK(rectangle_instance_count(&fixture.list, 0, selected_color) == 1);
        }
        if (frame == 4) CHECK(first_state.was_activated && !second_state.was_activated);
    }
    fixture_destroy(&fixture);
}

// The naive list: every row is placed, and the visible ones are those that share pixels with the
// rectangle.
static void test_list_layout_against_model() {
    Fixture fixture = {};
    fixture_create(&fixture, 2.0f);
    frame_begin(&fixture);
    double row_height = fixture.ui.metrics.row_height;
    uint32_t round_count = memory_is_guarded() ? 2000 : 20000;
    for (uint32_t round = 0; round < round_count; round += 1) {
        uint64_t seed = 0x115700 + round;
        uint64_t state = seed;
        uint64_t total_row_count = random_below(&state, 4) == 0 ? random_below(&state, 4) : random_below(&state, 300);
        Rectangle rectangle = {(float)random_below(&state, 400), (float)random_below(&state, 400) - 100.0f, 300.0f,
                               (float)random_below(&state, 900) - 50.0f};
        if (random_below(&state, 8) == 0) rectangle.height += 0.5f;
        double content_height = (double)total_row_count * row_height;
        double scroll = (double)random_below(&state, (uint32_t)content_height + 600) - 300.0;
        if (random_below(&state, 4) == 0) scroll += (double)random_below(&state, 100) / 100.0;
        if (random_below(&state, 50) == 0) scroll = (double)NAN;
        if (random_below(&state, 50) == 0) scroll = (double)INFINITY;
        if (random_below(&state, 50) == 0) scroll = (double)-INFINITY;

        double height = rectangle.height > 0.0f ? (double)rectangle.height : 0.0;
        double scroll_limit = content_height > height ? content_height - height : 0.0;
        double expected_scroll = scroll != scroll || scroll < 0.0 ? 0.0 : (scroll > scroll_limit ? scroll_limit : scroll);
        double whole_scroll = floor(expected_scroll);
        uint64_t expected_first_row = 0;
        uint32_t expected_row_count = 0;
        double expected_first_row_y = 0.0;
        for (uint64_t row = 0; row < total_row_count; row += 1) {
            double top = (double)rectangle.y + (double)row * row_height - whole_scroll;
            bool is_visible = height > 0.0 && top < (double)rectangle.y + height && top + row_height > (double)rectangle.y;
            if (!is_visible) continue;
            if (expected_row_count == 0) {
                expected_first_row = row;
                expected_first_row_y = top;
            }
            expected_row_count += 1;
        }

        double scroll_y = scroll;
        UiListLayout layout = ui_list_layout(&fixture.ui, rectangle, total_row_count, &scroll_y);
        bool is_matching = scroll_y == expected_scroll && layout.row_count == expected_row_count;
        if (expected_row_count > 0) {
            is_matching = is_matching && layout.first_row == expected_first_row &&
                          (double)layout.first_row_y == expected_first_row_y && float_is_whole(layout.first_row_y);
        }
        is_matching = is_matching && (total_row_count == 0 || layout.first_row < total_row_count) &&
                      layout.first_row + layout.row_count <= total_row_count;
        // Clamping again changes nothing.
        double scroll_again = scroll_y;
        UiListLayout again = ui_list_layout(&fixture.ui, rectangle, total_row_count, &scroll_again);
        is_matching = is_matching && scroll_again == scroll_y && again.first_row == layout.first_row &&
                      again.row_count == layout.row_count && again.first_row_y == layout.first_row_y;
        CHECK(is_matching);
        if (!is_matching) {
            printf("test_list_layout_against_model: seed %llu round %u\n", (unsigned long long)seed, round);
            break;
        }
    }
    ui_end_frame(&fixture.ui);
    fixture_destroy(&fixture);
}

// A billion rows, and more rows than fit into any number of pixels: the same answers, computed
// here in whole numbers.
static void test_list_layout_of_huge_lists() {
    Fixture fixture = {};
    fixture_create(&fixture, 2.0f);
    frame_begin(&fixture);
    int64_t row_height = (int64_t)fixture.ui.metrics.row_height;
    int64_t total_row_count = 1000000000;
    int64_t content_height = total_row_count * row_height;
    Rectangle rectangle = {0.0f, 100.0f, 300.0f, 601.0f};
    int64_t height = 601;
    for (uint32_t round = 0; round < 20000; round += 1) {
        uint64_t seed = 0xB1110 + round;
        uint64_t state = seed;
        int64_t whole_scroll = (int64_t)(random_next(&state) % (uint64_t)(content_height + 2000)) - 1000;
        if (round % 5 == 0) whole_scroll = content_height - height - (int64_t)random_below(&state, 2000);
        if (round % 7 == 0) whole_scroll = (int64_t)random_below(&state, 2000);
        double fraction = (double)random_below(&state, 4) / 4.0;
        double scroll_y = (double)whole_scroll + fraction;
        int64_t expected_scroll = clamp<int64_t>(whole_scroll, 0, content_height - height);
        double expected_scroll_y = whole_scroll < 0                          ? 0.0
                                   : whole_scroll >= content_height - height ? (double)(content_height - height)
                                                                             : scroll_y;
        int64_t expected_first_row = expected_scroll / row_height;
        int64_t expected_first_row_y = 100 - expected_scroll % row_height;
        int64_t expected_row_count = 0;
        while (expected_first_row + expected_row_count < total_row_count &&
               expected_first_row_y + expected_row_count * row_height < 100 + height) {
            expected_row_count += 1;
        }
        UiListLayout layout = ui_list_layout(&fixture.ui, rectangle, (uint64_t)total_row_count, &scroll_y);
        bool is_matching = scroll_y == expected_scroll_y && layout.first_row == (uint64_t)expected_first_row &&
                           layout.first_row_y == (float)expected_first_row_y &&
                           layout.row_count == (uint32_t)expected_row_count;
        CHECK(is_matching);
        if (!is_matching) {
            printf("test_list_layout_of_huge_lists: seed %llu round %u\n", (unsigned long long)seed, round);
            break;
        }
    }

    // Scrolled as far as it goes, the last row ends at the bottom of the rectangle.
    double scroll_y = 1.0e300;
    UiListLayout layout = ui_list_layout(&fixture.ui, rectangle, (uint64_t)total_row_count, &scroll_y);
    CHECK(scroll_y == (double)(content_height - height));
    CHECK(layout.first_row + layout.row_count == (uint64_t)total_row_count);
    CHECK(layout.first_row_y + (float)layout.row_count * (float)row_height == 701.0f);
    // Every pixel of scrolling moves the rows, at the far end too.
    scroll_y -= 1.0;
    UiListLayout moved = ui_list_layout(&fixture.ui, rectangle, (uint64_t)total_row_count, &scroll_y);
    CHECK(moved.first_row_y == layout.first_row_y + 1.0f || moved.first_row == layout.first_row - 1);

    // Row counts beyond what pixels can address: nothing overflows, and the answer stays a list.
    const uint64_t ROW_COUNTS[] = {1ull << 40, 1ull << 52, 1ull << 62, UINT64_MAX};
    const double SCROLLS[] = {0.0, 12345.0, 1.0e15, 1.0e19, 1.0e30, 1.7e308, (double)INFINITY};
    for (uint32_t count_index = 0; count_index < 4; count_index += 1) {
        for (uint32_t scroll_index = 0; scroll_index < 7; scroll_index += 1) {
            scroll_y = SCROLLS[scroll_index];
            layout = ui_list_layout(&fixture.ui, rectangle, ROW_COUNTS[count_index], &scroll_y);
            CHECK(scroll_y >= 0.0 && scroll_y <= SCROLLS[scroll_index] && scroll_y < (double)INFINITY);
            CHECK(layout.first_row < ROW_COUNTS[count_index]);
            CHECK(layout.row_count <= (uint32_t)(height / row_height) + 2);
            CHECK(layout.row_count <= ROW_COUNTS[count_index] - layout.first_row);
            if (scroll_index < 2) CHECK(layout.first_row == (uint64_t)SCROLLS[scroll_index] / (uint64_t)row_height);
        }
    }
    // A rectangle without height, or one that is not a number, shows no rows.
    const float HEIGHTS[] = {0.0f, -10.0f, NAN};
    for (uint32_t index = 0; index < 3; index += 1) {
        scroll_y = 100.0;
        layout = ui_list_layout(&fixture.ui, {0.0f, 100.0f, 300.0f, HEIGHTS[index]}, 50, &scroll_y);
        CHECK(layout.row_count == 0 && scroll_y == 100.0);
    }
    scroll_y = 100.0;
    layout = ui_list_layout(&fixture.ui, {0.0f, 100.0f, 300.0f, INFINITY}, 50, &scroll_y);
    CHECK(layout.row_count == 50 && layout.first_row == 0 && scroll_y == 0.0);
    ui_end_frame(&fixture.ui);
    fixture_destroy(&fixture);
}

struct ThumbLook {
    float y;       // where the thumb starts along the track
    float height;  // its length along the track
    bool is_hovered;
    // The track is its edge and beside it all track color and thumb color, the thumb in one piece, nothing outside.
    bool is_valid;
};

// The scrollbar tests run for both scrollbars: they are written for the vertical one, with a
// track at x 1000, and for the horizontal one every place is mirrored at the diagonal and moved
// up into the frame.
static bool is_scrollbar_horizontal;
constexpr float SCROLLBAR_CROSS_SHIFT = 400.0f;

static Rectangle scrollbar_track(Rectangle track) {
    if (!is_scrollbar_horizontal) return track;
    return {track.y, track.x - SCROLLBAR_CROSS_SHIFT, track.height, track.width};
}

static PlatformEvent scrollbar_press(float x, float y, PointerButton button, uint8_t press_count, uint8_t modifiers) {
    if (!is_scrollbar_horizontal) return event_press(x, y, button, press_count, modifiers);
    return event_press(y, x - SCROLLBAR_CROSS_SHIFT, button, press_count, modifiers);
}

static PlatformEvent scrollbar_release(float x, float y, PointerButton button) {
    return is_scrollbar_horizontal ? event_release(y, x - SCROLLBAR_CROSS_SHIFT, button) : event_release(x, y, button);
}

static PlatformEvent scrollbar_move(float x, float y) {
    return is_scrollbar_horizontal ? event_move(y, x - SCROLLBAR_CROSS_SHIFT) : event_move(x, y);
}

// The pixel `along` the track and `cross` pixels from the side with the edge.
static bool track_shows(const Frame *picture, Rectangle track, float cross, float along, Color color) {
    if (is_scrollbar_horizontal) return picture_shows(picture, track.x + along, track.y + cross, color);
    return picture_shows(picture, track.x + cross, track.y + along, color);
}

// The thumb as it shows in the draw list of the fixture: the pixels of the track, beside its edge,
// that have a thumb color.
static ThumbLook thumb_look(const Fixture *fixture, Arena *arena, Rectangle track) {
    uint64_t arena_mark = arena->used_size;
    Frame picture = picture_create(fixture, arena);
    Color track_color = theme_color(fixture, ThemeColor::ScrollbarTrack);
    Color thumb_color = theme_color(fixture, ThemeColor::ScrollbarThumb);
    Color hovered_color = theme_color(fixture, ThemeColor::ScrollbarThumbHovered);
    Color edge_color = theme_color(fixture, ThemeColor::Border);
    float edge = ui_metrics(&fixture->atlas).border;
    float length = is_scrollbar_horizontal ? track.width : track.height;
    float cross_size = is_scrollbar_horizontal ? track.height : track.width;
    float start = is_scrollbar_horizontal ? track.x : track.y;
    ThumbLook look = {};
    look.is_valid = true;
    float thumb_end = 0.0f;
    for (float along = 0.0f; along < length; along += 1.0f) {
        for (float cross = 0.0f; cross < edge; cross += 1.0f) {
            look.is_valid = look.is_valid && track_shows(&picture, track, cross, along, edge_color);
        }
        for (float cross = edge; cross < cross_size; cross += cross_size - 1.0f - edge) {
            bool is_hovered = track_shows(&picture, track, cross, along, hovered_color);
            bool is_thumb = is_hovered || track_shows(&picture, track, cross, along, thumb_color);
            look.is_valid = look.is_valid && (is_thumb || track_shows(&picture, track, cross, along, track_color));
            if (!is_thumb) continue;
            float place = start + along;
            if (look.height == 0.0f) {
                look.y = place;
                look.is_hovered = is_hovered;
            }
            look.is_valid = look.is_valid && (place == look.y || place == thumb_end || place == thumb_end - 1.0f) &&
                            look.is_hovered == is_hovered;
            thumb_end = place + 1.0f;
            look.height = thumb_end - look.y;
        }
    }
    look.is_valid = look.is_valid && track_shows(&picture, track, -1.0f, 1.0f, CANVAS_COLOR) &&
                    track_shows(&picture, track, cross_size, 1.0f, CANVAS_COLOR) &&
                    track_shows(&picture, track, 0.0f, -1.0f, CANVAS_COLOR) &&
                    track_shows(&picture, track, 0.0f, length, CANVAS_COLOR);
    arena_rewind(arena, arena_mark);
    return look;
}

static bool scrollbar_frame(Fixture *fixture, Rectangle track, double visible_fraction, double *scroll_fraction,
                            const PlatformEvent *events, uint32_t event_count) {
    frame_begin(fixture);
    for (uint32_t index = 0; index < event_count; index += 1) CHECK(ui_handle_event(&fixture->ui, &events[index]));
    uint64_t id = ui_id(string_literal("scrollbar"), 0);
    bool is_changed = is_scrollbar_horizontal
                          ? ui_scrollbar_horizontal(&fixture->ui, id, track, visible_fraction, scroll_fraction)
                          : ui_scrollbar(&fixture->ui, id, track, visible_fraction, scroll_fraction);
    ui_end_frame(&fixture->ui);
    return is_changed;
}

static void test_scrollbar_thumb(bool is_horizontal) {
    is_scrollbar_horizontal = is_horizontal;
    Fixture fixture = {};
    fixture_create(&fixture, 2.0f);
    Arena arena = arena_create(64 << 20);
    float row_height = ui_metrics(&fixture.atlas).row_height;
    Rectangle track = scrollbar_track({1000.0f, 100.0f, 30.0f, 600.0f});

    // The thumb is the visible part of the track, never smaller than a row, at the scrolled place.
    const double VISIBLE_FRACTIONS[] = {0.5, 0.25, 0.9, 0.999, 0.1, 0.01, 0.0, 1.0e-12, -3.0};
    const double SCROLL_FRACTIONS[] = {0.0, 0.25, 0.5, 1.0, 0.3333};
    for (uint32_t visible_index = 0; visible_index < 9; visible_index += 1) {
        for (uint32_t scroll_index = 0; scroll_index < 5; scroll_index += 1) {
            double scroll_fraction = SCROLL_FRACTIONS[scroll_index];
            CHECK(!scrollbar_frame(&fixture, track, VISIBLE_FRACTIONS[visible_index], &scroll_fraction, nullptr, 0));
            CHECK(scroll_fraction == SCROLL_FRACTIONS[scroll_index]);
            ThumbLook look = thumb_look(&fixture, &arena, track);
            float expected_height = maximum(floorf((float)(600.0 * VISIBLE_FRACTIONS[visible_index]) + 0.5f), row_height);
            float expected_y = 100.0f + floorf((600.0f - expected_height) * (float)SCROLL_FRACTIONS[scroll_index] + 0.5f);
            CHECK(look.is_valid && !look.is_hovered);
            CHECK(look.height == expected_height && look.y == expected_y);
            CHECK(look.y >= 100.0f && look.y + look.height <= 700.0f);
            CHECK(fixture.ui.items.count == 1);
        }
    }

    // Everything is visible: only the track, which still takes presses and changes nothing.
    const double FULL_FRACTIONS[] = {1.0, 1.5, 1.0e300, (double)INFINITY, (double)NAN};
    for (uint32_t index = 0; index < 5; index += 1) {
        double scroll_fraction = 0.25;
        PlatformEvent events[3] = {scrollbar_press(1010.0f, 500.0f, PointerButton::Left, 1, 0),
                                   scrollbar_move(1010.0f, 300.0f), scrollbar_release(1010.0f, 300.0f, PointerButton::Left)};
        CHECK(!scrollbar_frame(&fixture, track, FULL_FRACTIONS[index], &scroll_fraction, events, index == 0 ? 0 : 3));
        CHECK(scroll_fraction == 0.25);
        ThumbLook look = thumb_look(&fixture, &arena, track);
        CHECK(look.is_valid && look.height == 0.0f);
        // The track and its edge.
        CHECK(fixture.list.instances.count == 2 && fixture.ui.items.count == 1);
    }

    // A scroll fraction outside [0, 1] or not a number is shown at the nearest end and left alone.
    const double BAD_FRACTIONS[] = {-0.5, 1.5, (double)NAN, (double)INFINITY, (double)-INFINITY};
    const float EXPECTED_Y[] = {100.0f, 400.0f, 100.0f, 400.0f, 100.0f};
    for (uint32_t index = 0; index < 5; index += 1) {
        double scroll_fraction = BAD_FRACTIONS[index];
        PlatformEvent away = scrollbar_move(20.0f, 20.0f);
        CHECK(!scrollbar_frame(&fixture, track, 0.5, &scroll_fraction, &away, 1));
        CHECK(scroll_fraction == BAD_FRACTIONS[index] || (index == 2 && scroll_fraction != scroll_fraction));
        ThumbLook look = thumb_look(&fixture, &arena, track);
        CHECK(look.is_valid && look.height == 300.0f && look.y == EXPECTED_Y[index]);
    }

    // A track lower than a row is all thumb; one without pixels is nothing.
    float low_height = floorf(row_height / 2.0f);
    Rectangle low_track = scrollbar_track({1000.0f, 100.0f, 30.0f, low_height});
    double scroll_fraction = 0.5;
    CHECK(!scrollbar_frame(&fixture, low_track, 0.1, &scroll_fraction, nullptr, 0));
    ThumbLook low_look = thumb_look(&fixture, &arena, low_track);
    CHECK(low_look.is_valid && low_look.y == 100.0f && low_look.height == low_height);
    PlatformEvent low_events[2] = {scrollbar_press(1010.0f, 105.0f, PointerButton::Left, 1, 0),
                                   scrollbar_move(1010.0f, 110.0f)};
    CHECK(!scrollbar_frame(&fixture, low_track, 0.1, &scroll_fraction, low_events, 2));
    CHECK(scroll_fraction == 0.5);
    PlatformEvent low_release = scrollbar_release(1010.0f, 110.0f, PointerButton::Left);
    CHECK(!scrollbar_frame(&fixture, low_track, 0.1, &scroll_fraction, &low_release, 1));
    const Rectangle EMPTY_TRACKS[] = {{1000.0f, 100.0f, 30.0f, 0.0f},
                                      {1000.0f, 100.0f, 30.0f, -5.0f},
                                      {1000.0f, 100.0f, 0.0f, 600.0f},
                                      {1000.0f, NAN, 30.0f, 600.0f},
                                      {1000.0f, 100.0f, 30.0f, NAN}};
    for (uint32_t index = 0; index < 5; index += 1) {
        CHECK(!scrollbar_frame(&fixture, scrollbar_track(EMPTY_TRACKS[index]), 0.1, &scroll_fraction, nullptr, 0));
        CHECK(fixture.list.instances.count == 0 && scroll_fraction == 0.5);
    }
    arena_destroy(&arena);
    fixture_destroy(&fixture);
}

static void test_scrollbar_dragging(bool is_horizontal) {
    is_scrollbar_horizontal = is_horizontal;
    Fixture fixture = {};
    fixture_create(&fixture, 2.0f);
    Arena arena = arena_create(64 << 20);
    Rectangle track = scrollbar_track({1000.0f, 100.0f, 30.0f, 600.0f});
    double visible_fraction = 0.25; // a thumb of 150 pixels with 450 pixels to travel
    double scroll_fraction = 0.123456789;
    PlatformEvent events[8];

    CHECK(!scrollbar_frame(&fixture, track, visible_fraction, &scroll_fraction, nullptr, 0));
    ThumbLook look = thumb_look(&fixture, &arena, track);
    CHECK(look.is_valid && look.height == 150.0f && look.y == 100.0f + floorf(450.0f * 0.123456789f + 0.5f) &&
          !look.is_hovered);

    // The pointer over the track beside the thumb, then over the thumb.
    events[0] = scrollbar_move(1010.0f, 650.0f);
    CHECK(!scrollbar_frame(&fixture, track, visible_fraction, &scroll_fraction, events, 1));
    CHECK(!thumb_look(&fixture, &arena, track).is_hovered);
    events[0] = scrollbar_move(1010.0f, look.y + 40.0f);
    CHECK(!scrollbar_frame(&fixture, track, visible_fraction, &scroll_fraction, events, 1));
    CHECK(thumb_look(&fixture, &arena, track).is_hovered);

    // A press on the thumb changes nothing, to the last digit.
    events[0] = scrollbar_press(1010.0f, look.y + 40.0f, PointerButton::Left, 1, 0);
    CHECK(!scrollbar_frame(&fixture, track, visible_fraction, &scroll_fraction, events, 1));
    CHECK(scroll_fraction == 0.123456789);
    CHECK(thumb_look(&fixture, &arena, track).is_hovered);

    // Dragged: the thumb moves by what the pointer moved, also with the pointer beside the track.
    events[0] = scrollbar_move(500.0f, look.y + 40.0f + 90.0f);
    CHECK(scrollbar_frame(&fixture, track, visible_fraction, &scroll_fraction, events, 1));
    CHECK(fabs(scroll_fraction - (0.123456789 + 90.0 / 450.0)) < 1.0e-6);
    ThumbLook dragged = thumb_look(&fixture, &arena, track);
    CHECK(dragged.is_valid && dragged.y == look.y + 90.0f && dragged.height == 150.0f && dragged.is_hovered);
    // No event: no change.
    CHECK(!scrollbar_frame(&fixture, track, visible_fraction, &scroll_fraction, nullptr, 0));
    // Past the ends it stops at them.
    events[0] = scrollbar_move(500.0f, -5000.0f);
    CHECK(scrollbar_frame(&fixture, track, visible_fraction, &scroll_fraction, events, 1) && scroll_fraction == 0.0);
    events[0] = scrollbar_move(500.0f, 5000.0f);
    CHECK(scrollbar_frame(&fixture, track, visible_fraction, &scroll_fraction, events, 1) && scroll_fraction == 1.0);
    CHECK(!scrollbar_frame(&fixture, track, visible_fraction, &scroll_fraction, events, 1));
    events[0] = scrollbar_move(500.0f, INFINITY);
    CHECK(!scrollbar_frame(&fixture, track, visible_fraction, &scroll_fraction, events, 1) && scroll_fraction == 1.0);
    // Back to where it was grabbed: the grip is kept through all of it.
    events[0] = scrollbar_move(1010.0f, look.y + 40.0f);
    CHECK(scrollbar_frame(&fixture, track, visible_fraction, &scroll_fraction, events, 1));
    CHECK(fabs(scroll_fraction - 0.123456789) < 1.0e-6);
    // The release ends the drag; later moves change nothing.
    events[0] = scrollbar_release(1010.0f, look.y + 40.0f + 45.0f, PointerButton::Left);
    CHECK(scrollbar_frame(&fixture, track, visible_fraction, &scroll_fraction, events, 1));
    CHECK(fabs(scroll_fraction - (0.123456789 + 0.1)) < 1.0e-6);
    events[0] = scrollbar_move(1010.0f, 600.0f);
    CHECK(!scrollbar_frame(&fixture, track, visible_fraction, &scroll_fraction, events, 1));

    // A press on the track puts the middle of the thumb there, and the drag goes on from that.
    scroll_fraction = 0.0;
    events[0] = scrollbar_press(1010.0f, 475.0f, PointerButton::Left, 1, 0);
    CHECK(scrollbar_frame(&fixture, track, visible_fraction, &scroll_fraction, events, 1));
    CHECK(scroll_fraction == (475.0 - 75.0 - 100.0) / 450.0);
    ThumbLook jumped = thumb_look(&fixture, &arena, track);
    CHECK(jumped.is_valid && jumped.y == 400.0f && jumped.is_hovered);
    events[0] = scrollbar_move(1010.0f, 385.0f);
    CHECK(scrollbar_frame(&fixture, track, visible_fraction, &scroll_fraction, events, 1));
    CHECK(fabs(scroll_fraction - (385.0 - 75.0 - 100.0) / 450.0) < 1.0e-12);
    events[0] = scrollbar_release(1010.0f, 385.0f, PointerButton::Left);
    CHECK(!scrollbar_frame(&fixture, track, visible_fraction, &scroll_fraction, events, 1));
    // Near the end of the track the thumb stops at the end.
    events[0] = scrollbar_press(1010.0f, 690.0f, PointerButton::Left, 1, 0);
    events[1] = scrollbar_release(1010.0f, 690.0f, PointerButton::Left);
    CHECK(scrollbar_frame(&fixture, track, visible_fraction, &scroll_fraction, events, 2) && scroll_fraction == 1.0);

    // A whole drag within one frame, and the moves after its release do not count.
    scroll_fraction = 0.0;
    CHECK(!scrollbar_frame(&fixture, track, visible_fraction, &scroll_fraction, nullptr, 0));
    events[0] = scrollbar_press(1010.0f, 110.0f, PointerButton::Left, 1, 0);
    events[1] = scrollbar_move(1010.0f, 150.0f);
    events[2] = scrollbar_move(1010.0f, 200.0f);
    events[3] = scrollbar_release(1010.0f, 200.0f, PointerButton::Left);
    events[4] = scrollbar_move(1010.0f, 400.0f);
    CHECK(scrollbar_frame(&fixture, track, visible_fraction, &scroll_fraction, events, 5));
    CHECK(scroll_fraction == 90.0 / 450.0);
    // A drag that ends where it began reports no change.
    events[0] = scrollbar_press(1010.0f, 200.0f, PointerButton::Left, 1, 0);
    events[1] = scrollbar_move(1010.0f, 300.0f);
    events[2] = scrollbar_move(1010.0f, 200.0f);
    CHECK(!scrollbar_frame(&fixture, track, visible_fraction, &scroll_fraction, events, 3));
    events[0] = scrollbar_release(1010.0f, 200.0f, PointerButton::Left);
    CHECK(!scrollbar_frame(&fixture, track, visible_fraction, &scroll_fraction, events, 1));

    // The other buttons do nothing, and moves without a button neither.
    events[0] = scrollbar_press(1010.0f, 600.0f, PointerButton::Right, 1, 0);
    events[1] = scrollbar_move(1010.0f, 650.0f);
    events[2] = scrollbar_release(1010.0f, 650.0f, PointerButton::Right);
    CHECK(!scrollbar_frame(&fixture, track, visible_fraction, &scroll_fraction, events, 3));
    CHECK(scroll_fraction == 90.0 / 450.0);
    arena_destroy(&arena);
    fixture_destroy(&fixture);
}

// The model of a text field: a byte array, an anchor, a caret, and cluster boundaries found the
// naive way, by stepping through the whole text from its start whenever one is needed.
struct FieldModel {
    uint8_t bytes[UI_TEXT_FIELD_SIZE_LIMIT];
    uint32_t size;
    uint32_t anchor_offset;
    uint32_t caret_offset;
    uint8_t composition[UI_TEXT_FIELD_COMPOSITION_SIZE_LIMIT];
    uint32_t composition_size;
    uint32_t boundaries[UI_TEXT_FIELD_SIZE_LIMIT + 1]; // of `bytes`, refreshed by model_find_boundaries
    uint32_t boundary_count;
};

static void model_find_boundaries(FieldModel *model) {
    model->boundary_count = 0;
    uint32_t offset = 0;
    while (offset < model->size) {
        model->boundaries[model->boundary_count] = offset;
        model->boundary_count += 1;
        offset += cluster_next(model->bytes + offset, model->size - offset).size;
    }
    model->boundaries[model->boundary_count] = model->size;
    model->boundary_count += 1;
}

// The index of the last boundary at or before `offset`.
static uint32_t model_boundary_index(const FieldModel *model, uint32_t offset) {
    uint32_t index = 0;
    while (index + 1 < model->boundary_count && model->boundaries[index + 1] <= offset) index += 1;
    return index;
}

static Cluster model_cluster(const FieldModel *model, uint32_t boundary_index) {
    uint32_t offset = model->boundaries[boundary_index];
    return cluster_next(model->bytes + offset, model->size - offset);
}

// What ui.h says of inserted text, one code point at a time, without any limit on the result.
static uint64_t model_clean(String text, uint8_t *cleaned) {
    uint64_t size = 0;
    uint64_t offset = 0;
    while (offset < text.size && offset < UI_TEXT_FIELD_INSERT_SIZE_LIMIT) {
        DecodedCodePoint decoded = utf8_decode(text.data + offset, text.size - offset);
        uint32_t code_point = decoded.code_point;
        if (code_point == '\r' && offset + 1 < text.size && text.data[offset + 1] == '\n') {
            cleaned[size] = ' ';
            size += 1;
            offset += 2;
            continue;
        }
        if (code_point == '\r' || code_point == '\n' || code_point == '\t') {
            cleaned[size] = ' ';
            size += 1;
        } else if (code_point != INVALID_CODE_POINT && code_point >= 0x20 && !(code_point >= 0x7F && code_point <= 0x9F)) {
            memcpy(cleaned + size, text.data + offset, decoded.size);
            size += decoded.size;
        }
        offset += decoded.size;
    }
    return size;
}

// The last cluster boundary of `cleaned` within `size_limit`.
static uint32_t model_cut(const uint8_t *cleaned, uint64_t size, uint32_t size_limit) {
    uint64_t offset = 0;
    while (offset < size) {
        uint64_t cluster_size = cluster_next(cleaned + offset, size - offset).size;
        if (offset + cluster_size > size_limit) break;
        offset += cluster_size;
    }
    return (uint32_t)offset;
}

static void model_replace(FieldModel *model, uint32_t start_offset, uint32_t end_offset, const uint8_t *bytes,
                          uint32_t size) {
    uint8_t result[UI_TEXT_FIELD_SIZE_LIMIT];
    uint32_t result_size = 0;
    for (uint32_t index = 0; index < start_offset; index += 1) result[result_size++] = model->bytes[index];
    for (uint32_t index = 0; index < size; index += 1) result[result_size++] = bytes[index];
    for (uint32_t index = end_offset; index < model->size; index += 1) result[result_size++] = model->bytes[index];
    memcpy(model->bytes, result, result_size);
    model->size = result_size;
    model_find_boundaries(model);
    uint32_t caret_offset = model->boundaries[model_boundary_index(model, start_offset + size)];
    model->caret_offset = caret_offset;
    model->anchor_offset = caret_offset;
}

static void model_insert_text(FieldModel *model, String text, Arena *scratch) {
    uint64_t scratch_mark = scratch->used_size;
    uint8_t *cleaned = arena_allocate(scratch, text.size + 1, 1);
    uint64_t cleaned_size = model_clean(text, cleaned);
    uint32_t start_offset = minimum(model->anchor_offset, model->caret_offset);
    uint32_t end_offset = maximum(model->anchor_offset, model->caret_offset);
    uint32_t room = UI_TEXT_FIELD_SIZE_LIMIT - (model->size - (end_offset - start_offset));
    model->composition_size = 0;
    model_replace(model, start_offset, end_offset, cleaned, model_cut(cleaned, cleaned_size, room));
    arena_rewind(scratch, scratch_mark);
}

static void model_set_text(FieldModel *model, String text, Arena *scratch) {
    uint64_t scratch_mark = scratch->used_size;
    uint8_t *cleaned = arena_allocate(scratch, text.size + 1, 1);
    uint64_t cleaned_size = model_clean(text, cleaned);
    model->size = model_cut(cleaned, cleaned_size, UI_TEXT_FIELD_SIZE_LIMIT);
    memcpy(model->bytes, cleaned, model->size);
    model->anchor_offset = model->size;
    model->caret_offset = model->size;
    model_find_boundaries(model);
    arena_rewind(scratch, scratch_mark);
}

static void model_set_composition(FieldModel *model, String text, Arena *scratch) {
    uint64_t scratch_mark = scratch->used_size;
    uint8_t *cleaned = arena_allocate(scratch, text.size + 1, 1);
    uint64_t cleaned_size = model_clean(text, cleaned);
    model->composition_size = model_cut(cleaned, cleaned_size, UI_TEXT_FIELD_COMPOSITION_SIZE_LIMIT);
    memcpy(model->composition, cleaned, model->composition_size);
    if (model->composition_size > 0 && model->anchor_offset != model->caret_offset) {
        model_replace(model, minimum(model->anchor_offset, model->caret_offset),
                      maximum(model->anchor_offset, model->caret_offset), nullptr, 0);
    }
    arena_rewind(scratch, scratch_mark);
}

// The boundary index a word movement from `index` ends at: over whitespace, then over one class.
static uint32_t model_word_boundary(const FieldModel *model, uint32_t index, bool is_forward) {
    uint32_t last = model->boundary_count - 1;
    if (is_forward) {
        while (index < last && cluster_class(model_cluster(model, index)) == CodePointClass::Whitespace) index += 1;
        if (index == last) return index;
        CodePointClass word_class = cluster_class(model_cluster(model, index));
        while (index < last && cluster_class(model_cluster(model, index)) == word_class) index += 1;
        return index;
    }
    while (index > 0 && cluster_class(model_cluster(model, index - 1)) == CodePointClass::Whitespace) index -= 1;
    if (index == 0) return index;
    CodePointClass word_class = cluster_class(model_cluster(model, index - 1));
    while (index > 0 && cluster_class(model_cluster(model, index - 1)) == word_class) index -= 1;
    return index;
}

static bool model_handle_key(FieldModel *model, Key key, uint8_t modifiers) {
    if ((modifiers & MODIFIER_CONTROL) != 0) return false;
    bool is_shift = (modifiers & MODIFIER_SHIFT) != 0;
    bool is_option = (modifiers & MODIFIER_OPTION) != 0;
    bool is_command = (modifiers & MODIFIER_COMMAND) != 0;
    model_find_boundaries(model);
    uint32_t last = model->boundary_count - 1;
    uint32_t caret = model_boundary_index(model, model->caret_offset);
    uint32_t selection_start = minimum(model->anchor_offset, model->caret_offset);
    uint32_t selection_end = maximum(model->anchor_offset, model->caret_offset);
    bool has_selection = selection_start != selection_end;
    if (key == Key::A) {
        if (modifiers != MODIFIER_COMMAND) return false;
        model->anchor_offset = 0;
        model->caret_offset = model->size;
        return true;
    }
    if (key == Key::Left || key == Key::Right || key == Key::Home || key == Key::End) {
        bool is_forward = key == Key::Right || key == Key::End;
        uint32_t target = 0;
        if (key == Key::Home || key == Key::End || is_command) {
            target = is_forward ? model->size : 0;
        } else if (is_option) {
            target = model->boundaries[model_word_boundary(model, caret, is_forward)];
        } else if (has_selection && !is_shift) {
            target = is_forward ? selection_end : selection_start;
        } else if (is_forward) {
            target = model->boundaries[minimum(caret + 1, last)];
        } else {
            target = model->boundaries[caret > 0 ? caret - 1 : 0];
        }
        model->caret_offset = target;
        if (!is_shift) model->anchor_offset = target;
        return true;
    }
    if (key == Key::Backspace || key == Key::Delete) {
        if (!has_selection && key == Key::Backspace) {
            selection_start = is_command  ? 0
                              : is_option ? model->boundaries[model_word_boundary(model, caret, false)]
                                          : model->boundaries[caret > 0 ? caret - 1 : 0];
        } else if (!has_selection) {
            selection_end = is_command  ? model->size
                            : is_option ? model->boundaries[model_word_boundary(model, caret, true)]
                                        : model->boundaries[minimum(caret + 1, last)];
        }
        if (selection_start != selection_end) model_replace(model, selection_start, selection_end, nullptr, 0);
        return true;
    }
    return false;
}

static float model_cluster_cell_count(const FieldModel *model, uint32_t boundary_index) {
    Cluster cluster = model_cluster(model, boundary_index);
    return cluster.kind == ClusterKind::TabCharacter ? 1.0f : (float)cluster.cell_count;
}

struct ModelHit {
    uint32_t boundary_index; // of the start of the cluster at the position; the last boundary behind the text
    bool is_found;
    bool is_before_middle;
};

// `cell_position` counts the cells of the text as shown: the composition sits at the caret.
static ModelHit model_hit(const FieldModel *model, float cell_position) {
    float cell = 0.0f;
    for (uint32_t index = 0; index + 1 < model->boundary_count; index += 1) {
        if (model->boundaries[index] == model->caret_offset) {
            cell += (float)text_cell_count({model->composition, model->composition_size});
        }
        float cell_count = model_cluster_cell_count(model, index);
        if (cell_position < cell + cell_count) return {index, true, cell_position < cell + cell_count / 2.0f};
        cell += cell_count;
    }
    return {model->boundary_count - 1, false, true};
}

static uint32_t model_nearest_offset(const FieldModel *model, float cell_position) {
    ModelHit hit = model_hit(model, cell_position);
    return model->boundaries[hit.is_found && !hit.is_before_middle ? hit.boundary_index + 1 : hit.boundary_index];
}

static void model_pointer_press(FieldModel *model, float cell_position, uint8_t press_count, bool is_shift) {
    model_find_boundaries(model);
    if (press_count == 1) {
        model->caret_offset = model_nearest_offset(model, cell_position);
        if (!is_shift) model->anchor_offset = model->caret_offset;
    } else if (press_count == 2) {
        if (model->size == 0) return;
        ModelHit hit = model_hit(model, cell_position);
        uint32_t last = model->boundary_count - 1;
        uint32_t first = hit.is_found ? hit.boundary_index : last - 1;
        uint32_t end = first + 1;
        CodePointClass word_class = cluster_class(model_cluster(model, first));
        while (first > 0 && cluster_class(model_cluster(model, first - 1)) == word_class) first -= 1;
        while (end < last && cluster_class(model_cluster(model, end)) == word_class) end += 1;
        model->anchor_offset = model->boundaries[first];
        model->caret_offset = model->boundaries[end];
    } else {
        model->anchor_offset = 0;
        model->caret_offset = model->size;
    }
}

static bool offset_is_boundary(const FieldModel *model, uint32_t offset) {
    for (uint32_t index = 0; index < model->boundary_count; index += 1) {
        if (model->boundaries[index] == offset) return true;
    }
    return false;
}

// The field holds what the model holds, and what ui.h promises of any field.
static bool field_matches_model(const UiTextField *field, FieldModel *model) {
    model_find_boundaries(model);
    String text = ui_text_field_text(field);
    bool is_matching = field->size == model->size && memcmp(field->bytes, model->bytes, model->size) == 0 &&
                       field->anchor_offset == model->anchor_offset && field->caret_offset == model->caret_offset &&
                       field->composition_size == model->composition_size &&
                       memcmp(field->composition, model->composition, model->composition_size) == 0;
    bool is_sound = field->size <= UI_TEXT_FIELD_SIZE_LIMIT &&
                    field->composition_size <= UI_TEXT_FIELD_COMPOSITION_SIZE_LIMIT && utf8_is_valid(text) &&
                    utf8_is_valid({field->composition, field->composition_size}) &&
                    offset_is_boundary(model, field->anchor_offset) && offset_is_boundary(model, field->caret_offset);
    for (uint64_t offset = 0; offset < text.size && is_sound;) {
        DecodedCodePoint decoded = utf8_decode(text.data + offset, text.size - offset);
        is_sound = decoded.code_point >= 0x20 && !(decoded.code_point >= 0x7F && decoded.code_point <= 0x9F);
        offset += decoded.size;
    }
    String selected = ui_text_field_selected_text(field);
    uint32_t selection_start = minimum(model->anchor_offset, model->caret_offset);
    uint32_t selection_end = maximum(model->anchor_offset, model->caret_offset);
    is_matching = is_matching && selected.size == selection_end - selection_start &&
                  (selected.size == 0 || selected.data == field->bytes + selection_start);
    return is_matching && is_sound;
}

static const char *const FIELD_PIECES[] = {
    "a",
    "b",
    "Z",
    "0",
    "foo",
    "bar_baz",
    "hello world",
    " ",
    "  ",
    ".",
    ",;",
    "()",
    "-",
    "_",
    "x y",
    "\xC3\xA9",
    "e\xCC\x81",
    "\xCC\x81",
    "\xCC\xA3\xCC\x8A",
    "\xE2\x82\xAC",
    "\xE4\xB8\xAD\xE6\x96\x87",
    "\xED\x95\x9C",
    "\xE1\x84\x92",
    "\xE1\x85\xA1",
    "\xE3\x80\x80",
    "\xF0\x9F\x98\x80",
    "\xF0\x9F\x87\xA9\xF0\x9F\x87\xAA",
    "\xF0\x9F\x87\xA9",
    "\xF0\x9F\x87\xAA",
    "\xF0\x9F\x91\x8D\xF0\x9F\x8F\xBD",
    "\xF0\x9F\x8F\xBD",
    "\xE2\x9D\xA4\xEF\xB8\x8F",
    "\xEF\xB8\x8F",
    "\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x92\xBB",
    "\xE2\x80\x8D",
    "\xF0\x9F\x92\xBB",
    "\xF0\x9F\x91\xA9\xE2\x80\x8D",
    "\xE2\x80\x8B",
    "\xEF\xBB\xBF",
    "\xC2\xA0",
    "\xE2\x80\xA8",
    "\n",
    "\r\n",
    "\r",
    "\t",
    "\r\r\n\n",
    "a\tb\nc",
    "\x01",
    "\x1B[0m",
    "\x7F",
    "\xC2\x85",
    "\xC2\x9F",
    "\xFF",
    "\x80",
    "\xC3",
    "\xE4\xB8",
    "\xF0\x9F\x98",
    "\xED\xA0\x80",
    "\xC0\x80",
    "\xF4\x90\x80\x80",
};
constexpr uint32_t FIELD_PIECE_COUNT = sizeof(FIELD_PIECES) / sizeof(FIELD_PIECES[0]);

// Random text for a field: pieces of the list above, sometimes far more than a field holds, and
// sometimes bytes without any plan.
static String random_field_text(uint64_t *state, Arena *arena) {
    uint32_t kind = random_below(state, 20);
    uint32_t piece_count = kind == 0  ? 600 + random_below(state, 600)
                           : kind < 4 ? 20 + random_below(state, 60)
                                      : random_below(state, 5);
    uint64_t capacity = (uint64_t)piece_count * 16 + 4096;
    uint8_t *bytes = arena_allocate(arena, capacity, 1);
    uint64_t size = 0;
    if (kind == 1) {
        size = 1 + random_below(state, 3000);
        for (uint64_t index = 0; index < size; index += 1) bytes[index] = (uint8_t)random_next(state);
    }
    uint32_t repeated_piece = kind == 2 ? random_below(state, FIELD_PIECE_COUNT) : FIELD_PIECE_COUNT;
    for (uint32_t index = 0; kind != 1 && index < piece_count; index += 1) {
        uint32_t piece_index = repeated_piece < FIELD_PIECE_COUNT ? repeated_piece : random_below(state, FIELD_PIECE_COUNT);
        String piece = string_from_c_string(FIELD_PIECES[piece_index]);
        memcpy(bytes + size, piece.data, piece.size);
        size += piece.size;
    }
    // A block of exactly the size of the text: in the guarded run a read past its end faults.
    uint8_t *exact = arena_allocate(arena, maximum<uint64_t>(size, 1), 1);
    memcpy(exact, bytes, size);
    return {exact, size};
}

struct FieldHarness {
    Fixture *fixture;
    UiTextField field;
    FieldModel model;
    Rectangle rectangle;
    uint64_t id;
    uint32_t visible_cell_count;
    float text_x;
    bool is_focused;
};

static void harness_create(FieldHarness *harness, Fixture *fixture, uint32_t visible_cell_count) {
    *harness = {};
    UiMetrics metrics = ui_metrics(&fixture->atlas);
    harness->fixture = fixture;
    harness->id = ui_id(string_literal("field"), 0);
    harness->visible_cell_count = visible_cell_count;
    harness->rectangle = {200.0f, 300.0f,
                          2.0f * (metrics.border + metrics.padding_x) + (float)visible_cell_count * metrics.cell_width,
                          metrics.row_height};
    harness->text_x = harness->rectangle.x + metrics.border + metrics.padding_x;
    harness->is_focused = true;
    fixture->ui.is_caret_visible = true;
    model_find_boundaries(&harness->model);
}

// One frame with the field in it. Checks what must hold of every frame: nothing is drawn outside
// the field, the caret is inside the visible cells, and the text is not scrolled further than needed.
static bool harness_frame(FieldHarness *harness, const PlatformEvent *events, uint32_t event_count, bool *was_pressed) {
    Fixture *fixture = harness->fixture;
    frame_begin(fixture);
    for (uint32_t index = 0; index < event_count; index += 1) CHECK(ui_handle_event(&fixture->ui, &events[index]));
    bool is_pressed = ui_text_field(&fixture->ui, harness->id, harness->rectangle, &harness->field, harness->is_focused,
                                    string_literal("Placeholder"));
    ui_end_frame(&fixture->ui);
    if (was_pressed != nullptr) *was_pressed = is_pressed;

    const UiTextField *field = &harness->field;
    uint32_t composition_cell_count = text_cell_count({field->composition, field->composition_size});
    // The cells before the caret are those of the clusters of the whole text in front of it.
    uint32_t caret_cell = composition_cell_count;
    for (uint32_t offset = 0; offset < field->caret_offset;) {
        Cluster cluster = cluster_next(field->bytes + offset, field->size - offset);
        caret_cell += cluster.cell_count;
        offset += cluster.size;
    }
    uint32_t total_cell_count = text_cell_count(ui_text_field_text(field)) + composition_cell_count;
    uint32_t visible_cell_count = harness->visible_cell_count;
    bool is_sound =
        instances_are_inside(&fixture->list, 0, harness->rectangle) && field->first_cell <= caret_cell &&
        caret_cell - field->first_cell <= visible_cell_count &&
        field->first_cell <= (total_cell_count > visible_cell_count ? total_cell_count - visible_cell_count : 0) &&
        fixture->list.clip_depth == 0 && !fixture->list.is_truncated;
    uint32_t caret_count = rectangle_instance_count(&fixture->list, 0, theme_color(fixture, ThemeColor::Caret));
    return is_sound && caret_count == (harness->is_focused && fixture->ui.is_caret_visible ? 1u : 0u);
}

static float harness_cell_position(const FieldHarness *harness, float x) {
    return (float)harness->field.first_cell + (x - harness->text_x) / harness->fixture->atlas.cell_width;
}

constexpr Key FIELD_KEYS[] = {Key::Left,      Key::Right,  Key::Left, Key::Right,  Key::Home,   Key::End,
                              Key::Backspace, Key::Delete, Key::A,    Key::Return, Key::Escape, Key::Up,
                              Key::Down,      Key::Z,      Key::Tab,  Key::V};
constexpr uint32_t FIELD_KEY_COUNT = sizeof(FIELD_KEYS) / sizeof(FIELD_KEYS[0]);

// One random pointer gesture on the field: a press of any count inside it, drags to anywhere, the
// release; in one frame or in one frame per event. The model follows event by event.
static bool harness_pointer_gesture(FieldHarness *harness, uint64_t *state) {
    PlatformEvent events[6];
    uint32_t event_count = 0;
    Rectangle rectangle = harness->rectangle;
    float press_x = rectangle.x + (float)random_below(state, (uint32_t)rectangle.width * 4) / 4.0f;
    uint8_t press_count = (uint8_t)(1 + random_below(state, 3));
    bool is_shift = random_below(state, 4) == 0;
    events[event_count++] =
        event_press(press_x, rectangle.y + 5.0f, PointerButton::Left, press_count, is_shift ? MODIFIER_SHIFT : 0);
    uint32_t move_count = random_below(state, 4);
    for (uint32_t index = 0; index < move_count; index += 1) {
        float x = rectangle.x - 300.0f + (float)random_below(state, ((uint32_t)rectangle.width + 600) * 4) / 4.0f;
        events[event_count++] = event_move(x, (float)random_below(state, (uint32_t)FRAME_HEIGHT));
    }
    float release_x = random_below(state, 2) == 0
                          ? events[event_count - 1].x
                          : rectangle.x - 300.0f + (float)random_below(state, (uint32_t)rectangle.width + 600);
    events[event_count++] = event_release(release_x, rectangle.y + 5.0f, PointerButton::Left);

    bool is_split = random_below(state, 2) == 0;
    bool is_sound = true;
    for (uint32_t index = 0; index < event_count; index += 1) {
        // The model sees the cells as they were shown when the event was aimed.
        float cell_position = harness_cell_position(harness, events[index].x);
        if (index == 0) {
            model_pointer_press(&harness->model, cell_position, press_count, is_shift);
        } else if (press_count == 1) {
            model_find_boundaries(&harness->model);
            harness->model.caret_offset = model_nearest_offset(&harness->model, cell_position);
        }
        if (is_split) {
            bool was_pressed = false;
            is_sound = harness_frame(harness, &events[index], 1, &was_pressed) && is_sound && was_pressed == (index == 0);
        }
    }
    if (!is_split) {
        bool was_pressed = false;
        is_sound = harness_frame(harness, events, event_count, &was_pressed) && was_pressed;
    }
    return is_sound;
}

static void test_text_field_against_model() {
    Fixture fixture = {};
    fixture_create(&fixture, 2.0f);
    Arena arena = arena_create(16 << 20);
    uint32_t round_count = memory_is_guarded() ? 100 : 300;
    uint32_t operation_count = 400;
    const uint32_t VISIBLE_CELL_COUNTS[] = {20, 7, 60, 2, 1, 0, 33};
    static FieldHarness harness;
    bool is_matching = true;
    for (uint32_t round = 0; round < round_count && is_matching; round += 1) {
        uint64_t seed = 0xF1E1D + round;
        uint64_t state = seed;
        harness_create(&harness, &fixture, VISIBLE_CELL_COUNTS[round % 7]);
        is_matching = harness_frame(&harness, nullptr, 0, nullptr);
        for (uint32_t operation = 0; operation < operation_count && is_matching; operation += 1) {
            uint64_t arena_mark = arena.used_size;
            uint64_t generation = harness.field.text_generation;
            uint8_t bytes_before[UI_TEXT_FIELD_SIZE_LIMIT];
            uint32_t size_before = harness.field.size;
            memcpy(bytes_before, harness.field.bytes, size_before);
            bool is_bump_exact = true;
            uint32_t kind = random_below(&state, 100);
            if (kind < 30) {
                String text = random_field_text(&state, &arena);
                ui_text_field_insert_text(&harness.field, text);
                model_insert_text(&harness.model, text, &arena);
                is_bump_exact = false;
            } else if (kind < 62) {
                Key key = FIELD_KEYS[random_below(&state, FIELD_KEY_COUNT)];
                uint8_t modifiers = (uint8_t)random_below(&state, 16);
                if (random_below(&state, 4) != 0) modifiers &= (uint8_t)~MODIFIER_CONTROL;
                if (random_below(&state, 2) == 0) modifiers &= MODIFIER_SHIFT;
                if (key == Key::A && random_below(&state, 2) == 0) modifiers = MODIFIER_COMMAND;
                bool was_handled = ui_text_field_handle_key(&harness.field, key, modifiers);
                is_matching = was_handled == model_handle_key(&harness.model, key, modifiers);
            } else if (kind < 66) {
                String text = random_field_text(&state, &arena);
                ui_text_field_set_text(&harness.field, text);
                model_set_text(&harness.model, text, &arena);
            } else if (kind < 70) {
                ui_text_field_select_all(&harness.field);
                harness.model.anchor_offset = 0;
                harness.model.caret_offset = harness.model.size;
            } else if (kind < 80) {
                String text = random_below(&state, 4) == 0 ? String{} : random_field_text(&state, &arena);
                ui_text_field_set_composition(&harness.field, text);
                model_set_composition(&harness.model, text, &arena);
                is_bump_exact = false;
            } else if (kind < 97) {
                is_matching = harness_pointer_gesture(&harness, &state);
            } else {
                harness.is_focused = random_below(&state, 2) == 0;
                fixture.ui.is_caret_visible = random_below(&state, 2) == 0;
            }
            is_matching = is_matching && field_matches_model(&harness.field, &harness.model);
            bool is_changed =
                size_before != harness.field.size || memcmp(bytes_before, harness.field.bytes, size_before) != 0;
            bool is_bumped = harness.field.text_generation != generation;
            is_matching = is_matching && (!is_changed || is_bumped) && (!is_bump_exact || is_bumped == is_changed);
            is_matching = harness_frame(&harness, nullptr, 0, nullptr) && is_matching;
            is_matching = is_matching && field_matches_model(&harness.field, &harness.model);
            if (!is_matching) {
                printf("test_text_field_against_model: seed %llu round %u operation %u kind %u\n", (unsigned long long)seed,
                       round, operation, kind);
            }
            arena_rewind(&arena, arena_mark);
        }
    }
    CHECK(is_matching);
    arena_destroy(&arena);
    fixture_destroy(&fixture);
}

static bool field_is(const UiTextField *field, const char *text, uint32_t anchor_offset, uint32_t caret_offset) {
    return string_equals(ui_text_field_text(field), string_from_c_string(text)) && field->anchor_offset == anchor_offset &&
           field->caret_offset == caret_offset;
}

// Expectations written out by hand, independent of the model above.
static void test_text_field_editing() {
    static UiTextField field;
    field = {};
    CHECK(field_is(&field, "", 0, 0));
    CHECK(ui_text_field_selected_text(&field).size == 0);
    ui_text_field_insert_text(&field, string_literal("hello"));
    CHECK(field_is(&field, "hello", 5, 5) && field.text_generation == 1);
    ui_text_field_insert_text(&field, string_literal(" world"));
    CHECK(field_is(&field, "hello world", 11, 11) && field.text_generation == 2);
    ui_text_field_insert_text(&field, {});
    CHECK(field_is(&field, "hello world", 11, 11) && field.text_generation == 2);

    // Moving: by cluster, to the ends, with Shift.
    CHECK(ui_text_field_handle_key(&field, Key::Left, 0) && field_is(&field, "hello world", 10, 10));
    CHECK(ui_text_field_handle_key(&field, Key::Home, 0) && field_is(&field, "hello world", 0, 0));
    CHECK(ui_text_field_handle_key(&field, Key::Left, 0) && field_is(&field, "hello world", 0, 0));
    CHECK(ui_text_field_handle_key(&field, Key::Right, 0) && field_is(&field, "hello world", 1, 1));
    CHECK(ui_text_field_handle_key(&field, Key::Right, MODIFIER_SHIFT) && field_is(&field, "hello world", 1, 2));
    CHECK(ui_text_field_handle_key(&field, Key::Right, MODIFIER_SHIFT) && field_is(&field, "hello world", 1, 3));
    CHECK(string_equals(ui_text_field_selected_text(&field), string_literal("el")));
    // Without Shift the caret goes to that end of the selection.
    CHECK(ui_text_field_handle_key(&field, Key::Left, 0) && field_is(&field, "hello world", 1, 1));
    CHECK(ui_text_field_handle_key(&field, Key::Right, MODIFIER_SHIFT) &&
          ui_text_field_handle_key(&field, Key::Right, MODIFIER_SHIFT));
    CHECK(ui_text_field_handle_key(&field, Key::Right, 0) && field_is(&field, "hello world", 3, 3));
    CHECK(ui_text_field_handle_key(&field, Key::End, MODIFIER_SHIFT) && field_is(&field, "hello world", 3, 11));
    CHECK(ui_text_field_handle_key(&field, Key::Home, MODIFIER_SHIFT) && field_is(&field, "hello world", 3, 0));
    CHECK(string_equals(ui_text_field_selected_text(&field), string_literal("hel")));
    CHECK(ui_text_field_handle_key(&field, Key::Right, MODIFIER_COMMAND) && field_is(&field, "hello world", 11, 11));
    CHECK(ui_text_field_handle_key(&field, Key::Left, MODIFIER_COMMAND | MODIFIER_SHIFT) &&
          field_is(&field, "hello world", 11, 0));
    CHECK(ui_text_field_handle_key(&field, Key::A, MODIFIER_COMMAND) && field_is(&field, "hello world", 0, 11));
    CHECK(field.text_generation == 2);

    // Typing replaces the selection.
    ui_text_field_insert_text(&field, string_literal("x"));
    CHECK(field_is(&field, "x", 1, 1) && field.text_generation == 3);

    // By word: over whitespace, then over the clusters of one class.
    ui_text_field_set_text(&field, string_literal("foo_bar  baz.qux() "));
    CHECK(field_is(&field, "foo_bar  baz.qux() ", 19, 19));
    const uint32_t WORD_STARTS[] = {16, 13, 12, 9, 0, 0};
    for (uint32_t index = 0; index < 6; index += 1) {
        CHECK(ui_text_field_handle_key(&field, Key::Left, MODIFIER_OPTION));
        CHECK(field.caret_offset == WORD_STARTS[index] && field.anchor_offset == WORD_STARTS[index]);
    }
    const uint32_t WORD_ENDS[] = {7, 12, 13, 16, 18, 19, 19};
    for (uint32_t index = 0; index < 7; index += 1) {
        CHECK(ui_text_field_handle_key(&field, Key::Right, MODIFIER_OPTION | MODIFIER_SHIFT));
        CHECK(field.caret_offset == WORD_ENDS[index] && field.anchor_offset == 0);
    }

    // Deleting: a cluster, a word, to the ends, the selection.
    ui_text_field_set_text(&field, string_literal("one two three"));
    CHECK(ui_text_field_handle_key(&field, Key::Backspace, 0) && field_is(&field, "one two thre", 12, 12));
    CHECK(ui_text_field_handle_key(&field, Key::Backspace, MODIFIER_OPTION) && field_is(&field, "one two ", 8, 8));
    CHECK(ui_text_field_handle_key(&field, Key::Backspace, MODIFIER_OPTION) && field_is(&field, "one ", 4, 4));
    CHECK(ui_text_field_handle_key(&field, Key::Home, 0));
    CHECK(ui_text_field_handle_key(&field, Key::Delete, 0) && field_is(&field, "ne ", 0, 0));
    CHECK(ui_text_field_handle_key(&field, Key::Delete, MODIFIER_OPTION) && field_is(&field, " ", 0, 0));
    uint64_t generation = field.text_generation;
    CHECK(ui_text_field_handle_key(&field, Key::Backspace, 0) && field_is(&field, " ", 0, 0) &&
          field.text_generation == generation);
    CHECK(ui_text_field_handle_key(&field, Key::End, 0));
    CHECK(ui_text_field_handle_key(&field, Key::Delete, 0) && field_is(&field, " ", 1, 1) &&
          field.text_generation == generation);
    ui_text_field_set_text(&field, string_literal("left right"));
    for (uint32_t index = 0; index < 5; index += 1) CHECK(ui_text_field_handle_key(&field, Key::Left, 0));
    CHECK(ui_text_field_handle_key(&field, Key::Backspace, MODIFIER_COMMAND) && field_is(&field, "right", 0, 0));
    CHECK(ui_text_field_handle_key(&field, Key::Right, 0) && ui_text_field_handle_key(&field, Key::Right, 0));
    CHECK(ui_text_field_handle_key(&field, Key::Delete, MODIFIER_COMMAND) && field_is(&field, "ri", 2, 2));
    ui_text_field_set_text(&field, string_literal("abcdef"));
    CHECK(ui_text_field_handle_key(&field, Key::Left, MODIFIER_SHIFT) &&
          ui_text_field_handle_key(&field, Key::Left, MODIFIER_SHIFT));
    CHECK(ui_text_field_handle_key(&field, Key::Backspace, MODIFIER_OPTION) && field_is(&field, "abcd", 4, 4));
    CHECK(ui_text_field_handle_key(&field, Key::Left, MODIFIER_SHIFT));
    CHECK(ui_text_field_handle_key(&field, Key::Delete, MODIFIER_COMMAND) && field_is(&field, "abc", 3, 3));

    // Clusters are moved over and removed whole: a combining mark, a flag, a joined emoji.
    ui_text_field_set_text(
        &field, string_literal("e\xCC\x81\xF0\x9F\x87\xA9\xF0\x9F\x87\xAA\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x92\xBBz"));
    CHECK(field.size == 23 && field.caret_offset == 23);
    const uint32_t CLUSTER_STARTS[] = {22, 11, 3, 0};
    for (uint32_t index = 0; index < 4; index += 1) {
        CHECK(ui_text_field_handle_key(&field, Key::Left, 0) && field.caret_offset == CLUSTER_STARTS[index]);
    }
    CHECK(ui_text_field_handle_key(&field, Key::Delete, 0) && field.size == 20 && field.caret_offset == 0);
    CHECK(ui_text_field_handle_key(&field, Key::Right, 0) && field.caret_offset == 8);
    CHECK(ui_text_field_handle_key(&field, Key::Right, 0) && field.caret_offset == 19);
    CHECK(ui_text_field_handle_key(&field, Key::Backspace, 0) && field.size == 9 && field.caret_offset == 8);
    CHECK(field_is(&field, "\xF0\x9F\x87\xA9\xF0\x9F\x87\xAAz", 8, 8));

    // An edit that makes two clusters one leaves the caret at the start of the new cluster.
    ui_text_field_set_text(&field, string_literal("\xF0\x9F\x87\xA9x\xF0\x9F\x87\xAA"));
    CHECK(ui_text_field_handle_key(&field, Key::Left, 0) && field.caret_offset == 5);
    CHECK(ui_text_field_handle_key(&field, Key::Backspace, 0));
    CHECK(field_is(&field, "\xF0\x9F\x87\xA9\xF0\x9F\x87\xAA", 0, 0));
    CHECK(ui_text_field_handle_key(&field, Key::Right, 0) && field.caret_offset == 8);
    // A combining mark typed after a letter joins it.
    ui_text_field_set_text(&field, string_literal("e"));
    ui_text_field_insert_text(&field, string_literal("\xCC\x81"));
    CHECK(field_is(&field, "e\xCC\x81", 3, 3));
    CHECK(ui_text_field_handle_key(&field, Key::Left, 0) && field.caret_offset == 0);

    // Keys that are not the field's change nothing.
    ui_text_field_set_text(&field, string_literal("keep"));
    CHECK(ui_text_field_handle_key(&field, Key::Left, MODIFIER_SHIFT));
    generation = field.text_generation;
    const Key OTHER_KEYS[] = {Key::Return, Key::Escape, Key::Up,    Key::Down, Key::Tab,    Key::Space,
                              Key::C,      Key::V,      Key::X,     Key::Z,    Key::PageUp, Key::PageDown,
                              Key::F1,     Key::None,   Key::Count, (Key)250};
    for (uint32_t index = 0; index < 16; index += 1) {
        for (uint32_t modifiers = 0; modifiers < 16; modifiers += 1) {
            CHECK(!ui_text_field_handle_key(&field, OTHER_KEYS[index], (uint8_t)modifiers));
        }
    }
    const Key OWN_KEYS[] = {Key::Left, Key::Right, Key::Home, Key::End, Key::Backspace, Key::Delete, Key::A};
    for (uint32_t index = 0; index < 7; index += 1) {
        CHECK(!ui_text_field_handle_key(&field, OWN_KEYS[index], MODIFIER_CONTROL));
        CHECK(!ui_text_field_handle_key(&field, OWN_KEYS[index], MODIFIER_CONTROL | MODIFIER_SHIFT | MODIFIER_COMMAND));
    }
    CHECK(!ui_text_field_handle_key(&field, Key::A, 0) && !ui_text_field_handle_key(&field, Key::A, MODIFIER_SHIFT));
    CHECK(!ui_text_field_handle_key(&field, Key::A, MODIFIER_COMMAND | MODIFIER_SHIFT));
    CHECK(field_is(&field, "keep", 4, 3) && field.text_generation == generation);

    // Setting the text it already has is no change; select all selects it.
    ui_text_field_set_text(&field, string_literal("keep"));
    CHECK(field_is(&field, "keep", 4, 4) && field.text_generation == generation);
    ui_text_field_select_all(&field);
    CHECK(field_is(&field, "keep", 0, 4) && string_equals(ui_text_field_selected_text(&field), string_literal("keep")));
    ui_text_field_set_text(&field, {});
    CHECK(field_is(&field, "", 0, 0) && field.text_generation == generation + 1);
    ui_text_field_select_all(&field);
    CHECK(field_is(&field, "", 0, 0));
}

static void test_text_field_composition() {
    static UiTextField field;
    field = {};
    ui_text_field_set_text(&field, string_literal("abcd"));
    CHECK(ui_text_field_handle_key(&field, Key::Left, 0));
    uint64_t generation = field.text_generation;
    // The composition is beside the text, not in it.
    ui_text_field_set_composition(&field, string_literal("\xE3\x81\x8B"));
    CHECK(field_is(&field, "abcd", 3, 3) && field.composition_size == 3 && field.text_generation == generation);
    ui_text_field_set_composition(&field, string_literal("\xE3\x81\x8B\xE3\x82\x93"));
    CHECK(field.composition_size == 6 && memcmp(field.composition, "\xE3\x81\x8B\xE3\x82\x93", 6) == 0);
    // Committed text replaces it.
    ui_text_field_insert_text(&field, string_literal("\xE6\xBC\xA2"));
    CHECK(field_is(&field,
                   "abc\xE6\xBC\xA2"
                   "d",
                   6, 6) &&
          field.composition_size == 0 && field.text_generation == generation + 1);
    // Cancelled: nothing is left of it.
    ui_text_field_set_composition(&field, string_literal("x"));
    ui_text_field_set_composition(&field, {});
    CHECK(field_is(&field,
                   "abc\xE6\xBC\xA2"
                   "d",
                   6, 6) &&
          field.composition_size == 0 && field.text_generation == generation + 1);
    // A composition that begins removes the selected text; an empty one does not.
    ui_text_field_select_all(&field);
    ui_text_field_set_composition(&field, {});
    CHECK(field_is(&field,
                   "abc\xE6\xBC\xA2"
                   "d",
                   0, 7));
    ui_text_field_set_composition(&field, string_literal("n"));
    CHECK(field_is(&field, "", 0, 0) && field.composition_size == 1 && field.text_generation == generation + 2);
    // It is cleaned up and cut like any text.
    ui_text_field_set_composition(&field, string_literal("a\tb\xFF\x01\r\nc"));
    CHECK(field.composition_size == 5 && memcmp(field.composition, "a b c", 5) == 0);
    uint8_t wide[1000];
    for (uint32_t index = 0; index < 250; index += 1) memcpy(wide + index * 4, "\xF0\x9F\x98\x80", 4);
    ui_text_field_set_composition(&field, {wide, 1000});
    CHECK(field.composition_size == 256 && utf8_is_valid({field.composition, field.composition_size}));
    // The three bytes left of the first emoji are dropped and do not count.
    ui_text_field_set_composition(&field, {wide + 1, 999});
    CHECK(field.composition_size == 256 && memcmp(field.composition, wide, 256) == 0);
    ui_text_field_set_composition(&field, {wide + 1, 255});
    CHECK(field.composition_size == 252 && memcmp(field.composition, wide, 252) == 0);
    uint8_t marks[600];
    marks[0] = 'e';
    marks[1] = 'e';
    for (uint32_t index = 0; index < 299; index += 1) memcpy(marks + 2 + index * 2, "\xCC\x81", 2);
    ui_text_field_set_composition(&field, {marks, 600});
    CHECK(field.composition_size <= 256 && field.composition_size > 256 - CLUSTER_SIZE_LIMIT);
    CHECK(utf8_is_valid({field.composition, field.composition_size}));
    CHECK(field.size == 0);
}

// What is inserted is cleaned up, and the field never exceeds its limit whatever is inserted.
static void test_text_field_cleaning_and_limits() {
    static UiTextField field;
    field = {};
    Arena arena = arena_create(8 << 20);

    ui_text_field_insert_text(&field, string_literal("a\r\nb\nc\rd\te"));
    CHECK(field_is(&field, "a b c d e", 9, 9));
    ui_text_field_set_text(&field, string_literal("\x01one\x1B[0m\x7Ftwo\xC2\x85\xC2\x9Fthree\x00"
                                                  "four"));
    CHECK(field_is(&field, "one[0mtwothreefour", 18, 18));
    ui_text_field_set_text(&field,
                           string_literal("\xFFok\x80\xC3\xE4\xB8\xF0\x9F\x98\xED\xA0\x80\xC0\x80\xF4\x90\x80\x80!"));
    CHECK(field_is(&field, "ok!", 3, 3));
    // Invisible code points are text: they stay, and are drawn as escapes.
    ui_text_field_set_text(&field, string_literal("a\xE2\x80\x8B\xC2\xA0\xE2\x80\xA8"
                                                  "b"));
    CHECK(field.size == 10);
    ui_text_field_set_text(&field, string_literal("\r\r\n\n\t"));
    CHECK(field_is(&field, "    ", 4, 4));

    // More than fits: the start of it, to the byte.
    uint8_t *letters = arena_allocate(&arena, 5000, 1);
    memset(letters, 'x', 5000);
    ui_text_field_set_text(&field, {letters, 5000});
    CHECK(field.size == UI_TEXT_FIELD_SIZE_LIMIT && field.caret_offset == UI_TEXT_FIELD_SIZE_LIMIT);
    uint64_t generation = field.text_generation;
    // Full: nothing more goes in, and nothing changes.
    ui_text_field_insert_text(&field, string_literal("y"));
    ui_text_field_insert_text(&field, {letters, 5000});
    CHECK(field.size == UI_TEXT_FIELD_SIZE_LIMIT && field.text_generation == generation);
    CHECK(field.bytes[UI_TEXT_FIELD_SIZE_LIMIT - 1] == 'x' && field.caret_offset == UI_TEXT_FIELD_SIZE_LIMIT);
    // Room for one byte: one byte goes in, where the caret is.
    CHECK(ui_text_field_handle_key(&field, Key::Backspace, 0) && field.size == UI_TEXT_FIELD_SIZE_LIMIT - 1);
    CHECK(ui_text_field_handle_key(&field, Key::Home, 0));
    ui_text_field_insert_text(&field, string_literal("yz"));
    CHECK(field.size == UI_TEXT_FIELD_SIZE_LIMIT && field.bytes[0] == 'y' && field.bytes[1] == 'x' &&
          field.caret_offset == 1);
    // A selection makes room for as much as it held.
    CHECK(ui_text_field_handle_key(&field, Key::Right, MODIFIER_SHIFT) &&
          ui_text_field_handle_key(&field, Key::Right, MODIFIER_SHIFT));
    ui_text_field_insert_text(&field, string_literal("12345"));
    CHECK(field.size == UI_TEXT_FIELD_SIZE_LIMIT && field.bytes[0] == 'y' && field.bytes[1] == '1' &&
          field.bytes[2] == '2' && field.bytes[3] == 'x' && field.caret_offset == 3 && field.anchor_offset == 3);

    // A cluster goes in whole or not at all: with room for 3 bytes an emoji of 4 does not, and of a
    // letter with marks nothing is cut off.
    memset(letters, 'x', 5000);
    ui_text_field_set_text(&field, {letters, UI_TEXT_FIELD_SIZE_LIMIT - 3});
    ui_text_field_insert_text(&field, string_literal("\xF0\x9F\x98\x80"));
    CHECK(field.size == UI_TEXT_FIELD_SIZE_LIMIT - 3);
    ui_text_field_insert_text(&field, string_literal("e\xCC\x81\xCC\x81"));
    CHECK(field.size == UI_TEXT_FIELD_SIZE_LIMIT - 3);
    ui_text_field_insert_text(&field, string_literal("ab\xF0\x9F\x98\x80"));
    CHECK(field.size == UI_TEXT_FIELD_SIZE_LIMIT - 1 && field.bytes[field.size - 1] == 'b');
    ui_text_field_insert_text(&field, string_literal("\xC3\xA9"));
    CHECK(field.size == UI_TEXT_FIELD_SIZE_LIMIT - 1);
    ui_text_field_insert_text(&field, string_literal("\xFF\xFF\x01\nq"));
    CHECK(field.size == UI_TEXT_FIELD_SIZE_LIMIT && field.bytes[field.size - 1] == ' ');
    CHECK(utf8_is_valid(ui_text_field_text(&field)));

    // Emoji up to the limit, at every alignment of the limit with their four bytes.
    uint8_t *emoji = arena_allocate(&arena, 8000, 1);
    for (uint32_t index = 0; index < 2000; index += 1) memcpy(emoji + index * 4, "\xF0\x9F\x98\x80", 4);
    for (uint32_t prefix_size = 0; prefix_size < 8; prefix_size += 1) {
        ui_text_field_set_text(&field, {letters, prefix_size});
        ui_text_field_insert_text(&field, {emoji, 8000});
        uint32_t expected_size = prefix_size + (UI_TEXT_FIELD_SIZE_LIMIT - prefix_size) / 4 * 4;
        CHECK(field.size == expected_size && field.caret_offset == expected_size &&
              utf8_is_valid(ui_text_field_text(&field)));
    }

    // One letter under more combining marks than a field holds: clusters of CLUSTER_SIZE_LIMIT
    // bytes, of which only whole ones go in.
    uint8_t *marks = arena_allocate(&arena, 1 << 20, 1);
    marks[0] = 'e';
    for (uint32_t index = 0; index < (1 << 19) - 1; index += 1) memcpy(marks + 1 + index * 2, "\xCC\x81", 2);
    ui_text_field_set_text(&field, {marks, (1 << 20) - 1});
    CHECK(field.size <= UI_TEXT_FIELD_SIZE_LIMIT && field.size > UI_TEXT_FIELD_SIZE_LIMIT - CLUSTER_SIZE_LIMIT);
    CHECK(utf8_is_valid(ui_text_field_text(&field)) && field.caret_offset == field.size);
    CHECK(cluster_start_at_or_before(ui_text_field_text(&field), field.size) == field.size);
    uint32_t marks_size = field.size;
    for (uint32_t index = 0; index < 4; index += 1) CHECK(ui_text_field_handle_key(&field, Key::Left, 0));
    CHECK(field.caret_offset < marks_size && field.caret_offset >= marks_size - 4 * CLUSTER_SIZE_LIMIT);
    CHECK(ui_text_field_handle_key(&field, Key::Backspace, MODIFIER_OPTION) && field.caret_offset == 0);

    // A megabyte of bytes that are no text: nothing goes in, and only the start of it is looked at.
    uint8_t *garbage = arena_allocate(&arena, 1 << 20, 1);
    memset(garbage, 0xFF, 1 << 20);
    memcpy(garbage + (1 << 20) - 4, "late", 4);
    ui_text_field_set_text(&field, string_literal("seed"));
    uint64_t start = time_now_nanoseconds();
    ui_text_field_insert_text(&field, {garbage, 1 << 20});
    uint64_t garbage_nanoseconds = time_now_nanoseconds() - start;
    CHECK(field_is(&field, "seed", 4, 4));
    memcpy(garbage + UI_TEXT_FIELD_INSERT_SIZE_LIMIT - 2, "in", 2);
    memcpy(garbage + UI_TEXT_FIELD_INSERT_SIZE_LIMIT, "out", 3);
    ui_text_field_insert_text(&field, {garbage, 1 << 20});
    CHECK(field_is(&field, "seedin", 6, 6));
    printf("ui_text_field_insert_text: a megabyte of invalid bytes in %llu us\n",
           (unsigned long long)(garbage_nanoseconds / 1000));

    // Fields are public data: sizes and offsets beyond the buffers are brought back before use.
    memset(&field, 0xEE, sizeof(field));
    CHECK(ui_text_field_text(&field).size == UI_TEXT_FIELD_SIZE_LIMIT);
    CHECK(ui_text_field_selected_text(&field).size == 0);
    CHECK(!ui_text_field_handle_key(&field, Key::Return, 0));
    CHECK(field.size == UI_TEXT_FIELD_SIZE_LIMIT && field.caret_offset == field.size && field.anchor_offset == field.size);
    CHECK(field.composition_size == UI_TEXT_FIELD_COMPOSITION_SIZE_LIMIT);
    CHECK(ui_text_field_handle_key(&field, Key::Left, MODIFIER_OPTION | MODIFIER_SHIFT));
    CHECK(ui_text_field_handle_key(&field, Key::Backspace, 0) && field.size < UI_TEXT_FIELD_SIZE_LIMIT);
    memset(&field, 0xEE, sizeof(field));
    ui_text_field_insert_text(&field, string_literal("in"));
    CHECK(field.size == UI_TEXT_FIELD_SIZE_LIMIT && field.composition_size == 0);
    memset(&field, 0xEE, sizeof(field));
    ui_text_field_select_all(&field);
    CHECK(field.anchor_offset == 0 && field.caret_offset == UI_TEXT_FIELD_SIZE_LIMIT);
    memset(&field, 0xEE, sizeof(field));
    ui_text_field_set_composition(&field, string_literal("c"));
    CHECK(field.composition_size == 1 && field.size == UI_TEXT_FIELD_SIZE_LIMIT);
    memset(&field, 0xEE, sizeof(field));
    ui_text_field_set_text(&field, string_literal("fresh"));
    CHECK(field_is(&field, "fresh", 5, 5));
    arena_destroy(&arena);
}

// Finds the one rectangle instance of `color`; false when there is none or more than one.
static bool rectangle_instance_find(const DrawList *list, Color color, Rectangle *rectangle) {
    uint32_t count = 0;
    for (uint64_t index = 0; index < list->instances.count; index += 1) {
        const DrawInstance *instance = &list->instances.items[index];
        if (instance->kind != DrawKind::Rectangle || !colors_are_equal(instance->color, color)) continue;
        *rectangle = instance_visible_rectangle(list, index);
        count += 1;
    }
    return count == 1;
}

static void test_text_field_looks() {
    Fixture fixture = {};
    fixture_create(&fixture, 2.0f);
    Arena arena = arena_create(64 << 20);
    UiMetrics metrics = ui_metrics(&fixture.atlas);
    static FieldHarness harness;
    harness_create(&harness, &fixture, 10);
    Rectangle rectangle = harness.rectangle;
    float text_x = harness.text_x;
    float text_y = rectangle.y + metrics.padding_y;
    float cell_width = metrics.cell_width;
    Color text_color = theme_color(&fixture, ThemeColor::Text);
    Color caret_color = theme_color(&fixture, ThemeColor::Caret);
    Rectangle found = {};

    // Empty and unfocused: the box of an input, the placeholder in dim text cut to the cells, no caret.
    harness.is_focused = false;
    CHECK(harness_frame(&harness, nullptr, 0, nullptr));
    Frame picture = picture_create(&fixture, &arena);
    CHECK(picture_shows_box(&picture, rectangle, metrics.border, theme_color(&fixture, ThemeColor::InputBackground),
                            theme_color(&fixture, ThemeColor::ControlBorder)));
    CHECK(glyph_instance_count(&fixture.list, 0, theme_color(&fixture, ThemeColor::TextDim)) == 10);
    CHECK(glyph_instance_count(&fixture.list, 0, text_color) == 0);
    CHECK(fixture.ui.pointer_shape == PointerShape::Arrow);

    // Focused: the accent border and the caret, one stroke wide and one cell high, at the start.
    harness.is_focused = true;
    CHECK(harness_frame(&harness, nullptr, 0, nullptr));
    picture = picture_create(&fixture, &arena);
    CHECK(picture_shows_box(&picture, rectangle, metrics.border, theme_color(&fixture, ThemeColor::InputBackground),
                            theme_color(&fixture, ThemeColor::Accent)));
    CHECK(rectangle_instance_find(&fixture.list, caret_color, &found));
    CHECK(found.x == text_x && found.y == text_y && found.width == metrics.border && found.height == metrics.cell_height);
    // The caret blinks with the application's flag.
    fixture.ui.is_caret_visible = false;
    CHECK(harness_frame(&harness, nullptr, 0, nullptr));
    CHECK(rectangle_instance_count(&fixture.list, 0, caret_color) == 0);
    fixture.ui.is_caret_visible = true;

    // Text: its glyphs from the first text cell on, the caret behind them, no placeholder.
    ui_text_field_set_text(&harness.field, string_literal("hello"));
    CHECK(harness_frame(&harness, nullptr, 0, nullptr));
    CHECK(glyph_instance_count(&fixture.list, 0, text_color) == 5);
    CHECK(glyph_instance_count(&fixture.list, 0, theme_color(&fixture, ThemeColor::TextDim)) == 0);
    float origin_x = 0.0f;
    float origin_y = 0.0f;
    CHECK(text_origin_find(&fixture, 0, 'h', &origin_x, &origin_y) && origin_x == text_x && origin_y == text_y);
    CHECK(rectangle_instance_find(&fixture.list, caret_color, &found) && found.x == text_x + 5.0f * cell_width);

    // The selection: behind the selected cells, in the focused or the unfocused color.
    CHECK(ui_text_field_handle_key(&harness.field, Key::Left, 0));
    CHECK(ui_text_field_handle_key(&harness.field, Key::Left, MODIFIER_SHIFT) &&
          ui_text_field_handle_key(&harness.field, Key::Left, MODIFIER_SHIFT));
    CHECK(harness_frame(&harness, nullptr, 0, nullptr));
    CHECK(rectangle_instance_find(&fixture.list, theme_color(&fixture, ThemeColor::SelectionBackground), &found));
    CHECK(found.x == text_x + 2.0f * cell_width && found.width == 2.0f * cell_width && found.y == text_y &&
          found.height == metrics.cell_height);
    CHECK(rectangle_instance_find(&fixture.list, caret_color, &found) && found.x == text_x + 2.0f * cell_width);
    harness.is_focused = false;
    CHECK(harness_frame(&harness, nullptr, 0, nullptr));
    CHECK(rectangle_instance_find(&fixture.list, theme_color(&fixture, ThemeColor::SelectionBackgroundUnfocused), &found));
    CHECK(found.x == text_x + 2.0f * cell_width && found.width == 2.0f * cell_width);
    CHECK(rectangle_instance_count(&fixture.list, 0, theme_color(&fixture, ThemeColor::SelectionBackground)) == 0);
    harness.is_focused = true;

    // A composition: at the caret, underlined, the caret behind it and the rest of the text after it.
    ui_text_field_set_text(&harness.field, string_literal("ab"));
    CHECK(ui_text_field_handle_key(&harness.field, Key::Left, 0));
    ui_text_field_set_composition(&harness.field, string_literal("xy"));
    CHECK(harness_frame(&harness, nullptr, 0, nullptr));
    CHECK(glyph_instance_count(&fixture.list, 0, text_color) == 4);
    const char *shown = "axyb";
    uint32_t glyph_index = 0;
    for (uint64_t index = 0; index < fixture.list.instances.count; index += 1) {
        DrawInstance instance = fixture.list.instances.items[index];
        if (instance.kind != DrawKind::Glyph) continue;
        uint32_t cell = shown[glyph_index] == 'a' ? 0 : shown[glyph_index] == 'x' ? 1 : shown[glyph_index] == 'y' ? 2 : 3;
        AtlasGlyph glyph = glyph_of_color(&fixture, {(const uint8_t *)shown + glyph_index, 1}, text_color);
        CHECK(instance.atlas_x == (float)glyph.atlas_x && instance.atlas_y == (float)glyph.atlas_y);
        CHECK(instance.x == text_x + (float)cell * cell_width + (float)glyph.offset_x);
        glyph_index += 1;
    }
    CHECK(glyph_index == 4);
    CHECK(rectangle_instance_find(&fixture.list, text_color, &found));
    CHECK(found.x == text_x + cell_width && found.width == 2.0f * cell_width &&
          found.y == text_y + fixture.atlas.underline_offset && found.height == fixture.atlas.stroke_thickness);
    CHECK(rectangle_instance_find(&fixture.list, caret_color, &found) && found.x == text_x + 3.0f * cell_width);
    ui_text_field_set_composition(&harness.field, {});
    CHECK(harness_frame(&harness, nullptr, 0, nullptr));
    CHECK(rectangle_instance_count(&fixture.list, 0, text_color) == 0);

    // Longer than the field: scrolled so that the caret is at the right end, and back with Home.
    ui_text_field_set_text(&harness.field, string_literal("0123456789abcdefghij"));
    CHECK(harness_frame(&harness, nullptr, 0, nullptr));
    CHECK(harness.field.first_cell == 10 && glyph_instance_count(&fixture.list, 0, text_color) == 10);
    CHECK(text_origin_find(&fixture, 0, 'a', &origin_x, &origin_y) && origin_x == text_x);
    CHECK(rectangle_instance_find(&fixture.list, caret_color, &found) && found.x == text_x + 10.0f * cell_width);
    CHECK(found.x + found.width <= rectangle.x + rectangle.width - metrics.border);
    for (uint32_t index = 0; index < 3; index += 1) CHECK(ui_text_field_handle_key(&harness.field, Key::Left, 0));
    CHECK(harness_frame(&harness, nullptr, 0, nullptr) && harness.field.first_cell == 10);
    CHECK(rectangle_instance_find(&fixture.list, caret_color, &found) && found.x == text_x + 7.0f * cell_width);
    for (uint32_t index = 0; index < 8; index += 1) CHECK(ui_text_field_handle_key(&harness.field, Key::Left, 0));
    CHECK(harness_frame(&harness, nullptr, 0, nullptr) && harness.field.first_cell == 9);
    CHECK(text_origin_find(&fixture, 0, '9', &origin_x, &origin_y) && origin_x == text_x);
    CHECK(ui_text_field_handle_key(&harness.field, Key::Home, 0));
    CHECK(harness_frame(&harness, nullptr, 0, nullptr) && harness.field.first_cell == 0);
    CHECK(text_origin_find(&fixture, 0, '0', &origin_x, &origin_y) && origin_x == text_x);
    // The text gets shorter: no empty cells are left at the right.
    CHECK(ui_text_field_handle_key(&harness.field, Key::End, 0));
    CHECK(harness_frame(&harness, nullptr, 0, nullptr) && harness.field.first_cell == 10);
    for (uint32_t index = 0; index < 6; index += 1) CHECK(ui_text_field_handle_key(&harness.field, Key::Backspace, 0));
    CHECK(harness_frame(&harness, nullptr, 0, nullptr) && harness.field.first_cell == 4);

    // A wide cluster cut by the left edge is left out, and so is one that does not fit at the right.
    harness_create(&harness, &fixture, 4);
    ui_text_field_set_text(&harness.field,
                           string_literal("a\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD"));
    harness.field.caret_offset = 4;
    harness.field.anchor_offset = 4;
    harness.field.first_cell = 2;
    CHECK(harness_frame(&harness, nullptr, 0, nullptr) && harness.field.first_cell == 2);
    CHECK(glyph_instance_count(&fixture.list, 0, text_color) == 1);
    CHECK(rectangle_instance_find(&fixture.list, caret_color, &found) && found.x == harness.text_x + cell_width);

    // Escapes show in the escape color.
    ui_text_field_set_text(&harness.field, string_literal("\xE2\x80\x8B"));
    CHECK(harness_frame(&harness, nullptr, 0, nullptr));
    CHECK(glyph_instance_count(&fixture.list, 0, theme_color(&fixture, ThemeColor::EscapeText)) == 4);
    arena_destroy(&arena);
    fixture_destroy(&fixture);
}

// What a mutation check of the drawing found unchecked: a selection that begins left of the
// visible cells, a selection around a composition, the placeholder under a composition, and the
// border under text that is taller than the field.
static void test_text_field_selection_and_clip() {
    Fixture fixture = {};
    fixture_create(&fixture, 2.0f);
    UiMetrics metrics = ui_metrics(&fixture.atlas);
    static FieldHarness harness;
    harness_create(&harness, &fixture, 10);
    float text_x = harness.text_x;
    float cell_width = metrics.cell_width;
    Color selection_color = theme_color(&fixture, ThemeColor::SelectionBackground);
    Color text_color = theme_color(&fixture, ThemeColor::Text);
    Rectangle found = {};

    // All of a text twice as long as the field is selected: the visible cells show it, all of them.
    ui_text_field_set_text(&harness.field, string_literal("0123456789abcdefghij"));
    ui_text_field_select_all(&harness.field);
    CHECK(harness_frame(&harness, nullptr, 0, nullptr) && harness.field.first_cell == 10);
    CHECK(rectangle_instance_find(&fixture.list, selection_color, &found));
    CHECK(found.x == text_x && found.width == 10.0f * cell_width);
    // A selection that begins inside the visible cells and ends right of them.
    harness.field.anchor_offset = 20;
    harness.field.caret_offset = 5;
    harness.field.first_cell = 3;
    CHECK(harness_frame(&harness, nullptr, 0, nullptr) && harness.field.first_cell == 3);
    CHECK(rectangle_instance_find(&fixture.list, selection_color, &found));
    CHECK(found.x == text_x + 2.0f * cell_width && found.width == 8.0f * cell_width);
    // One that begins left of them and ends inside.
    harness.field.anchor_offset = 1;
    harness.field.caret_offset = 7;
    harness.field.first_cell = 4;
    CHECK(harness_frame(&harness, nullptr, 0, nullptr) && harness.field.first_cell == 4);
    CHECK(rectangle_instance_find(&fixture.list, selection_color, &found));
    CHECK(found.x == text_x && found.width == 3.0f * cell_width);

    // A selection made while a composition is shown has the composition inside it, at its caret end.
    ui_text_field_set_text(&harness.field, string_literal("abcdef"));
    harness.field.anchor_offset = 3;
    harness.field.caret_offset = 3;
    ui_text_field_set_composition(&harness.field, string_literal("XY"));
    CHECK(ui_text_field_handle_key(&harness.field, Key::Right, MODIFIER_SHIFT));
    CHECK(harness.field.anchor_offset == 3 && harness.field.caret_offset == 4 && harness.field.composition_size == 2);
    CHECK(harness_frame(&harness, nullptr, 0, nullptr));
    CHECK(rectangle_instance_find(&fixture.list, selection_color, &found));
    CHECK(found.x == text_x + 3.0f * cell_width && found.width == 3.0f * cell_width);
    CHECK(ui_text_field_handle_key(&harness.field, Key::Left, MODIFIER_SHIFT) &&
          ui_text_field_handle_key(&harness.field, Key::Left, MODIFIER_SHIFT));
    CHECK(harness.field.anchor_offset == 3 && harness.field.caret_offset == 2);
    CHECK(harness_frame(&harness, nullptr, 0, nullptr));
    CHECK(rectangle_instance_find(&fixture.list, selection_color, &found));
    CHECK(found.x == text_x + 2.0f * cell_width && found.width == 3.0f * cell_width);
    CHECK(rectangle_instance_find(&fixture.list, theme_color(&fixture, ThemeColor::Caret), &found) &&
          found.x == text_x + 4.0f * cell_width);

    // A composition in a field without text: it is not empty, so no placeholder shows through.
    ui_text_field_set_text(&harness.field, {});
    ui_text_field_set_composition(&harness.field, string_literal("ni"));
    CHECK(harness_frame(&harness, nullptr, 0, nullptr));
    CHECK(glyph_instance_count(&fixture.list, 0, theme_color(&fixture, ThemeColor::TextDim)) == 0);
    CHECK(glyph_instance_count(&fixture.list, 0, text_color) == 2);
    CHECK(rectangle_instance_find(&fixture.list, text_color, &found) && found.x == text_x &&
          found.width == 2.0f * cell_width);
    ui_text_field_set_composition(&harness.field, {});
    CHECK(harness_frame(&harness, nullptr, 0, nullptr));
    CHECK(glyph_instance_count(&fixture.list, 0, theme_color(&fixture, ThemeColor::TextDim)) == 10);

    // A field lower than its text: text, selection and caret stay off its border.
    ui_text_field_set_text(&harness.field, string_literal("gjpqy|[]"));
    ui_text_field_select_all(&harness.field);
    harness.rectangle.height = floorf(metrics.cell_height / 2.0f);
    frame_begin(&fixture);
    ui_box(&fixture.ui, harness.rectangle, ThemeColor::InputBackground, ThemeColor::Accent);
    uint64_t box_instance_count = fixture.list.instances.count;
    ui_end_frame(&fixture.ui);
    CHECK(harness_frame(&harness, nullptr, 0, nullptr));
    CHECK(fixture.list.instances.count >= box_instance_count + 10);
    Rectangle inside = {harness.rectangle.x + metrics.border, harness.rectangle.y + metrics.border,
                        harness.rectangle.width - 2.0f * metrics.border, harness.rectangle.height - 2.0f * metrics.border};
    CHECK(instances_are_inside(&fixture.list, box_instance_count, inside));
    uint32_t shown_count = 0;
    for (uint64_t index = box_instance_count; index < fixture.list.instances.count; index += 1) {
        if (instance_visible_rectangle(&fixture.list, index).height == inside.height) shown_count += 1;
    }
    CHECK(shown_count >= 2);
    fixture_destroy(&fixture);
}

// A run of joined emoji longer than a cluster may be is cut in front of a joiner, and that joiner,
// which joins nothing, is an escape of four cells between two clusters (text/unicode.h). At every
// cluster boundary of such a text the caret, a selection and a composition are where the cells of
// the text in front of the boundary end: that text alone has the clusters it has in the whole text.
static void test_text_field_cluster_cut_before_joiner() {
    Fixture fixture = {};
    fixture_create(&fixture, 2.0f);
    UiMetrics metrics = ui_metrics(&fixture.atlas);
    static FieldHarness harness;
    harness_create(&harness, &fixture, 30);
    float text_x = harness.text_x;
    float cell_width = metrics.cell_width;
    Color caret_color = theme_color(&fixture, ThemeColor::Caret);
    Color escape_color = theme_color(&fixture, ThemeColor::EscapeText);
    Rectangle found = {};

    // Eighteen times a woman and a joiner, a woman, an x: nine joined women, the joiner that has
    // no room for its woman, the same again, a woman, an x.
    uint8_t bytes[18 * 7 + 5];
    for (uint32_t index = 0; index < 18 * 7 + 4; index += 1)
        bytes[index] = (uint8_t)"\xF0\x9F\x91\xA9\xE2\x80\x8D"[index % 7];
    bytes[18 * 7 + 4] = 'x';
    String text = {bytes, sizeof(bytes)};
    constexpr uint32_t BOUNDARY_COUNT = 7;
    const uint32_t BOUNDARIES[BOUNDARY_COUNT] = {0, 60, 63, 123, 126, 130, 131};
    const uint32_t BOUNDARY_CELLS[BOUNDARY_COUNT] = {0, 2, 6, 8, 12, 14, 15};
    for (uint32_t index = 0; index + 1 < BOUNDARY_COUNT; index += 1) {
        Cluster cluster = cluster_next(text.data + BOUNDARIES[index], text.size - BOUNDARIES[index]);
        CHECK(cluster.size == BOUNDARIES[index + 1] - BOUNDARIES[index]);
        CHECK(cluster.cell_count == BOUNDARY_CELLS[index + 1] - BOUNDARY_CELLS[index]);
        CHECK((cluster.kind == ClusterKind::Invisible) == (index == 1 || index == 3));
    }
    ui_text_field_set_text(&harness.field, text);
    CHECK(harness.field.size == sizeof(bytes));
    CHECK(ui_text_field_handle_key(&harness.field, Key::Home, 0));
    CHECK(harness_frame(&harness, nullptr, 0, nullptr) && harness.field.first_cell == 0);
    uint64_t whole_instance_count = fixture.list.instances.count;
    AtlasGlyph letter = glyph_of_color(&fixture, string_literal("x"), theme_color(&fixture, ThemeColor::Text));

    for (uint32_t index = 0; index < BOUNDARY_COUNT; index += 1) {
        float boundary_x = text_x + (float)BOUNDARY_CELLS[index] * cell_width;
        CHECK(harness.field.caret_offset == BOUNDARIES[index] && harness.field.anchor_offset == BOUNDARIES[index]);
        CHECK(text_cell_count({text.data, BOUNDARIES[index]}) == BOUNDARY_CELLS[index]);

        // The caret, and the two joiners as their eight digits.
        CHECK(harness_frame(&harness, nullptr, 0, nullptr) && harness.field.first_cell == 0);
        CHECK(rectangle_instance_find(&fixture.list, caret_color, &found) && found.x == boundary_x);
        CHECK(glyph_instance_count(&fixture.list, 0, escape_color) == 8);
        CHECK(fixture.list.instances.count == whole_instance_count);

        // A composition there: what the text alone drew, its two letters and the underline. No
        // escape more or less, and the text behind it two cells further right.
        ui_text_field_set_composition(&harness.field, string_literal("ab"));
        CHECK(harness_frame(&harness, nullptr, 0, nullptr) && harness.field.first_cell == 0);
        CHECK(glyph_instance_count(&fixture.list, 0, escape_color) == 8);
        CHECK(fixture.list.instances.count == whole_instance_count + 3);
        CHECK(rectangle_instance_find(&fixture.list, theme_color(&fixture, ThemeColor::Text), &found));
        CHECK(found.x == boundary_x && found.width == 2.0f * cell_width);
        CHECK(rectangle_instance_find(&fixture.list, caret_color, &found) && found.x == boundary_x + 2.0f * cell_width);
        float letter_cell = BOUNDARIES[index] <= 130 ? 16.0f : 14.0f;
        bool is_letter_found = false;
        for (uint64_t instance_index = 0; instance_index < fixture.list.instances.count; instance_index += 1) {
            DrawInstance instance = fixture.list.instances.items[instance_index];
            if (instance.kind != DrawKind::Glyph || instance.atlas_x != (float)letter.atlas_x ||
                instance.atlas_y != (float)letter.atlas_y)
                continue;
            is_letter_found = instance.x == text_x + letter_cell * cell_width + (float)letter.offset_x;
        }
        CHECK(is_letter_found);
        ui_text_field_set_composition(&harness.field, {});
        CHECK(ui_text_field_handle_key(&harness.field, Key::Right, 0));
    }

    // The joiner between the clusters is selected alone, and covers its four cells.
    harness.field.anchor_offset = 60;
    harness.field.caret_offset = 60;
    CHECK(ui_text_field_handle_key(&harness.field, Key::Right, MODIFIER_SHIFT));
    CHECK(harness.field.caret_offset == 63 && harness.field.anchor_offset == 60);
    CHECK(harness_frame(&harness, nullptr, 0, nullptr));
    CHECK(rectangle_instance_find(&fixture.list, theme_color(&fixture, ThemeColor::SelectionBackground), &found));
    CHECK(found.x == text_x + 2.0f * cell_width && found.width == 4.0f * cell_width);
    CHECK(rectangle_instance_find(&fixture.list, caret_color, &found) && found.x == text_x + 6.0f * cell_width);
    CHECK(ui_text_field_handle_key(&harness.field, Key::Backspace, 0));
    CHECK(harness.field.size == sizeof(bytes) - 3 && harness.field.caret_offset == 60);
    fixture_destroy(&fixture);
}

static void test_text_field_pointer() {
    Fixture fixture = {};
    fixture_create(&fixture, 2.0f);
    UiMetrics metrics = ui_metrics(&fixture.atlas);
    static FieldHarness harness;
    harness_create(&harness, &fixture, 20);
    UiTextField *field = &harness.field;
    float text_x = harness.text_x;
    float y = harness.rectangle.y + 10.0f;
    float cell_width = metrics.cell_width;
    ui_text_field_set_text(field, string_literal("hello wide \xE4\xB8\xAD."));
    CHECK(harness_frame(&harness, nullptr, 0, nullptr));
    bool was_pressed = false;
    PlatformEvent events[8];

    // The pointer over the field asks for the text beam; beside it, for nothing.
    events[0] = event_move(text_x + 10.0f, y);
    CHECK(harness_frame(&harness, events, 1, &was_pressed) && !was_pressed);
    CHECK(fixture.ui.pointer_shape == PointerShape::TextBeam);
    events[0] = event_move(text_x + 10.0f, harness.rectangle.y - 5.0f);
    CHECK(harness_frame(&harness, events, 1, &was_pressed) && !was_pressed);
    CHECK(fixture.ui.pointer_shape == PointerShape::Arrow);

    // A press puts the caret at the nearer side of the cluster under it.
    const float PRESS_CELLS[] = {0.0f,   0.25f, 0.5f,  0.75f,  2.25f,  4.9f,  11.0f,
                                 11.75f, 12.0f, 12.5f, 13.25f, 13.75f, 17.0f, -0.5f};
    const uint32_t PRESS_OFFSETS[] = {0, 0, 1, 1, 2, 5, 11, 11, 14, 14, 14, 15, 15, 0};
    for (uint32_t index = 0; index < 14; index += 1) {
        events[0] = event_press(text_x + PRESS_CELLS[index] * cell_width, y, PointerButton::Left, 1, 0);
        events[1] = event_release(text_x + PRESS_CELLS[index] * cell_width, y, PointerButton::Left);
        CHECK(harness_frame(&harness, events, 2, &was_pressed) && was_pressed);
        CHECK(field->caret_offset == PRESS_OFFSETS[index] && field->anchor_offset == PRESS_OFFSETS[index]);
    }
    // With Shift the anchor stays.
    events[0] = event_press(text_x + 3.0f * cell_width, y, PointerButton::Left, 1, MODIFIER_SHIFT);
    events[1] = event_release(text_x + 3.0f * cell_width, y, PointerButton::Left);
    CHECK(harness_frame(&harness, events, 2, &was_pressed) && was_pressed);
    CHECK(field->anchor_offset == 0 && field->caret_offset == 3);

    // A double press selects the word, the whitespace or the punctuation under it; a triple press everything.
    const float WORD_CELLS[] = {2.0f, 5.5f, 8.0f, 11.5f, 13.5f, 18.0f};
    const uint32_t WORD_STARTS[] = {0, 5, 6, 11, 14, 14};
    const uint32_t WORD_ENDS[] = {5, 6, 10, 14, 15, 15};
    for (uint32_t index = 0; index < 6; index += 1) {
        events[0] = event_press(text_x + WORD_CELLS[index] * cell_width, y, PointerButton::Left, 2, 0);
        events[1] = event_release(text_x + WORD_CELLS[index] * cell_width, y, PointerButton::Left);
        CHECK(harness_frame(&harness, events, 2, &was_pressed) && was_pressed);
        CHECK(field->anchor_offset == WORD_STARTS[index] && field->caret_offset == WORD_ENDS[index]);
    }
    events[0] = event_press(text_x + 2.0f * cell_width, y, PointerButton::Left, 3, 0);
    CHECK(harness_frame(&harness, events, 1, &was_pressed) && was_pressed);
    CHECK(field->anchor_offset == 0 && field->caret_offset == 15);
    // A drag after it changes nothing.
    events[0] = event_move(text_x + 4.0f * cell_width, y);
    events[1] = event_release(text_x + 4.0f * cell_width, y, PointerButton::Left);
    CHECK(harness_frame(&harness, events, 2, &was_pressed) && !was_pressed);
    CHECK(field->anchor_offset == 0 && field->caret_offset == 15);

    // A drag after a single press extends the selection, over frames, also outside the field.
    events[0] = event_press(text_x + 8.0f * cell_width, y, PointerButton::Left, 1, 0);
    CHECK(harness_frame(&harness, events, 1, &was_pressed) && was_pressed);
    events[0] = event_move(text_x + 3.2f * cell_width, y + 400.0f);
    CHECK(harness_frame(&harness, events, 1, &was_pressed) && !was_pressed);
    CHECK(field->anchor_offset == 8 && field->caret_offset == 3);
    CHECK(string_equals(ui_text_field_selected_text(field), string_literal("lo wi")));
    events[0] = event_move(-5000.0f, y);
    CHECK(harness_frame(&harness, events, 1, &was_pressed) && field->anchor_offset == 8 && field->caret_offset == 0);
    events[0] = event_move(5000.0f, y);
    CHECK(harness_frame(&harness, events, 1, &was_pressed) && field->anchor_offset == 8 && field->caret_offset == 15);
    events[0] = event_release(text_x + 10.0f * cell_width, y, PointerButton::Left);
    CHECK(harness_frame(&harness, events, 1, &was_pressed) && field->anchor_offset == 8 && field->caret_offset == 10);
    // Released: moves no longer select.
    events[0] = event_move(text_x + 2.0f * cell_width, y);
    CHECK(harness_frame(&harness, events, 1, &was_pressed) && field->anchor_offset == 8 && field->caret_offset == 10);

    // Presses beside the field and of the other buttons are not the field's.
    events[0] = event_press(text_x + 2.0f * cell_width, harness.rectangle.y - 3.0f, PointerButton::Left, 1, 0);
    events[1] = event_move(text_x + 4.0f * cell_width, y);
    events[2] = event_release(text_x + 4.0f * cell_width, y, PointerButton::Left);
    CHECK(harness_frame(&harness, events, 3, &was_pressed) && !was_pressed);
    CHECK(field->anchor_offset == 8 && field->caret_offset == 10);
    events[0] = event_press(text_x + 2.0f * cell_width, y, PointerButton::Right, 1, 0);
    events[1] = event_release(text_x + 2.0f * cell_width, y, PointerButton::Right);
    CHECK(harness_frame(&harness, events, 2, &was_pressed) && !was_pressed);
    CHECK(field->anchor_offset == 8 && field->caret_offset == 10);

    // In a scrolled field the press counts from the first visible cell.
    harness_create(&harness, &fixture, 5);
    ui_text_field_set_text(field, string_literal("0123456789"));
    CHECK(harness_frame(&harness, nullptr, 0, nullptr) && field->first_cell == 5);
    events[0] = event_press(harness.text_x + 1.2f * cell_width, y, PointerButton::Left, 1, 0);
    events[1] = event_release(harness.text_x + 1.2f * cell_width, y, PointerButton::Left);
    CHECK(harness_frame(&harness, events, 2, &was_pressed) && was_pressed && field->caret_offset == 6);
    // An empty field takes every kind of press.
    ui_text_field_set_text(field, {});
    for (uint8_t press_count = 1; press_count <= 4; press_count += 1) {
        events[0] = event_press(harness.text_x + 1.2f * cell_width, y, PointerButton::Left, press_count, 0);
        CHECK(harness_frame(&harness, events, 2, &was_pressed) && was_pressed && field->caret_offset == 0 &&
              field->anchor_offset == 0);
    }
    fixture_destroy(&fixture);
}

struct PopupFrame {
    UiItemState below;
    UiItemState list;
    bool was_below_activated;
    bool was_pressed_outside;
    bool was_inner_activated;
    UiItemState inner_list;
    bool is_list_scrolled;
    bool is_inner_list_scrolled;
};

constexpr Rectangle POPUP_BELOW_BUTTON = {100.0f, 100.0f, 200.0f, 50.0f};
constexpr Rectangle POPUP_BELOW_LIST = {0.0f, 300.0f, 500.0f, 400.0f};
constexpr Rectangle POPUP_BOX = {300.0f, 200.0f, 400.0f, 300.0f};
constexpr Rectangle POPUP_INNER_BUTTON = {350.0f, 250.0f, 150.0f, 50.0f};
constexpr Rectangle POPUP_INNER_LIST = {350.0f, 350.0f, 600.0f, 300.0f}; // reaches beyond the box

// A button and a list, and over them, when `is_open`, a popup with a button and a list of its own.
static PopupFrame popup_frame(Fixture *fixture, bool is_open, const PlatformEvent *events, uint32_t event_count) {
    PopupFrame frame = {};
    float delta_x = 0.0f;
    float delta_y = 0.0f;
    frame_begin(fixture);
    for (uint32_t index = 0; index < event_count; index += 1) CHECK(ui_handle_event(&fixture->ui, &events[index]));
    uint64_t below_id = ui_id(string_literal("below"), 0);
    uint64_t list_id = ui_id(string_literal("list"), 0);
    frame.list = ui_item(&fixture->ui, list_id, POPUP_BELOW_LIST, true);
    frame.is_list_scrolled = ui_item_scroll(&fixture->ui, list_id, &delta_x, &delta_y);
    frame.was_below_activated = ui_button(&fixture->ui, below_id, POPUP_BELOW_BUTTON, string_literal("Below"), {});
    frame.below = ui_item(&fixture->ui, below_id, POPUP_BELOW_BUTTON, false);
    if (is_open) {
        uint64_t inner_list_id = ui_id(string_literal("inner list"), 0);
        frame.was_pressed_outside = ui_popup_begin(&fixture->ui, ui_id(string_literal("popup"), 0), POPUP_BOX);
        CHECK(fixture->list.clip_depth == 1);
        frame.was_inner_activated =
            ui_button(&fixture->ui, ui_id(string_literal("inner"), 0), POPUP_INNER_BUTTON, string_literal("Inner"), {});
        frame.inner_list = ui_list_row(&fixture->ui, inner_list_id, POPUP_INNER_LIST, true);
        ui_item(&fixture->ui, inner_list_id, POPUP_INNER_LIST, true);
        frame.is_inner_list_scrolled = ui_item_scroll(&fixture->ui, inner_list_id, &delta_x, &delta_y);
        ui_popup_end(&fixture->ui);
    }
    CHECK(fixture->list.clip_depth == 0);
    ui_end_frame(&fixture->ui);
    return frame;
}

static void test_popup() {
    Fixture fixture = {};
    fixture_create(&fixture, 2.0f);
    Arena arena = arena_create(64 << 20);
    UiMetrics metrics = ui_metrics(&fixture.atlas);
    PlatformEvent events[4];

    // Without the popup the button and the list react.
    popup_frame(&fixture, false, nullptr, 0);
    events[0] = event_move(150.0f, 120.0f);
    events[1] = event_scroll(100.0f, 400.0f, 0.0f, -10.0f, ScrollPhase::Single, false);
    PopupFrame frame = popup_frame(&fixture, false, events, 2);
    CHECK(frame.below.is_hovered && frame.is_list_scrolled);

    // The frame that first shows the popup: its events were aimed at what was there before.
    events[0] = event_press(150.0f, 120.0f, PointerButton::Left, 1, 0);
    events[1] = event_release(150.0f, 120.0f, PointerButton::Left);
    frame = popup_frame(&fixture, true, events, 2);
    CHECK(frame.was_below_activated && !frame.was_pressed_outside);

    // The box: panel background and an edge of two borders, one inside the rectangle and one
    // around it, and what is in it is clipped to its inside.
    Frame picture = picture_create(&fixture, &arena);
    Color edge = theme_color(&fixture, ThemeColor::PopupBorder);
    for (uint32_t side = 0; side < 2; side += 1) {
        float inside = side == 0 ? 0.0f : -metrics.border;
        CHECK(picture_shows(&picture, POPUP_BOX.x + inside, POPUP_BOX.y + inside, edge));
        CHECK(picture_shows(&picture, POPUP_BOX.x + POPUP_BOX.width - 1.0f - inside,
                            POPUP_BOX.y + POPUP_BOX.height - 1.0f - inside, edge));
        CHECK(picture_shows(&picture, POPUP_BOX.x + inside, 400.0f, edge));
        CHECK(picture_shows(&picture, 400.0f, POPUP_BOX.y + POPUP_BOX.height - 1.0f - inside, edge));
    }
    CHECK(picture_shows(&picture, POPUP_BOX.x + metrics.border, POPUP_BOX.y + metrics.border,
                        theme_color(&fixture, ThemeColor::PanelBackground)));
    CHECK(picture_shows(&picture, POPUP_BOX.x + POPUP_BOX.width - metrics.border - 1.0f, 400.0f,
                        theme_color(&fixture, ThemeColor::ListRowBackgroundSelected)));
    CHECK(picture_shows(&picture, POPUP_BOX.x + POPUP_BOX.width - 1.0f, 400.0f, edge));
    // Beside the box and its edge, what was drawn before the popup is dimmed: the veil of the
    // theme lies over it with the strength its alpha says.
    Color veil = theme_color(&fixture, ThemeColor::PopupVeil);
    CHECK(veil.alpha >= 48 && veil.alpha <= 160);
    Color dimmed = veil;
    dimmed.red = (uint8_t)((veil.red * veil.alpha + CANVAS_COLOR.red * (255 - veil.alpha)) / 255);
    dimmed.green = (uint8_t)((veil.green * veil.alpha + CANVAS_COLOR.green * (255 - veil.alpha)) / 255);
    dimmed.blue = (uint8_t)((veil.blue * veil.alpha + CANVAS_COLOR.blue * (255 - veil.alpha)) / 255);
    dimmed.alpha = 255;
    CHECK(picture_shows_nearly(&picture, POPUP_BOX.x + POPUP_BOX.width + metrics.border, 400.0f, dimmed));
    CHECK(picture_shows_nearly(&picture, 400.0f, POPUP_BOX.y + POPUP_BOX.height + metrics.border, dimmed));
    // The first item of the popup covers the whole frame; those inside are cut to the box.
    CHECK(fixture.ui.items.count == 7);
    if (fixture.ui.items.count == 7) {
        Rectangle cover = fixture.ui.items.items[3].rectangle;
        CHECK(cover.x == 0.0f && cover.y == 0.0f && cover.width == FRAME_WIDTH && cover.height == FRAME_HEIGHT);
        Rectangle inner_list = fixture.ui.items.items[5].rectangle;
        CHECK(inner_list.x == 350.0f && inner_list.x + inner_list.width == POPUP_BOX.x + POPUP_BOX.width - metrics.border);
        CHECK(inner_list.y + inner_list.height == POPUP_BOX.y + POPUP_BOX.height - metrics.border);
    }

    // Open: what it covers is neither hovered nor pressed nor scrolled, wherever the pointer is.
    events[0] = event_move(150.0f, 120.0f);
    events[1] = event_scroll(100.0f, 400.0f, 0.0f, -10.0f, ScrollPhase::Single, false);
    events[2] = event_scroll(320.0f, 320.0f, 0.0f, -10.0f, ScrollPhase::Single, false);
    frame = popup_frame(&fixture, true, events, 3);
    CHECK(!frame.below.is_hovered && !frame.list.is_hovered && !frame.is_list_scrolled && !frame.is_inner_list_scrolled);
    CHECK(!frame.was_pressed_outside);

    // A press outside the box reports true and reaches nothing underneath.
    events[0] = event_press(150.0f, 120.0f, PointerButton::Left, 1, 0);
    events[1] = event_release(150.0f, 120.0f, PointerButton::Left);
    frame = popup_frame(&fixture, true, events, 2);
    CHECK(frame.was_pressed_outside && !frame.was_below_activated && !frame.below.was_pressed && !frame.below.is_pressed);
    frame = popup_frame(&fixture, true, nullptr, 0);
    CHECK(!frame.was_pressed_outside);
    events[0] = event_press(1100.0f, 700.0f, PointerButton::Right, 1, 0);
    frame = popup_frame(&fixture, true, events, 1);
    CHECK(frame.was_pressed_outside);
    // Just outside and just inside the border.
    events[0] = event_press(POPUP_BOX.x - 1.0f, 300.0f, PointerButton::Left, 1, 0);
    events[1] = event_release(POPUP_BOX.x - 1.0f, 300.0f, PointerButton::Left);
    CHECK(popup_frame(&fixture, true, events, 2).was_pressed_outside);
    events[0] = event_press(POPUP_BOX.x, 300.0f, PointerButton::Left, 1, 0);
    events[1] = event_release(POPUP_BOX.x, 300.0f, PointerButton::Left);
    frame = popup_frame(&fixture, true, events, 2);
    CHECK(!frame.was_pressed_outside && !frame.list.was_pressed && !frame.was_inner_activated);

    // The controls of the popup react, and their presses are not presses outside.
    events[0] = event_press(400.0f, 270.0f, PointerButton::Left, 1, 0);
    events[1] = event_release(400.0f, 270.0f, PointerButton::Left);
    frame = popup_frame(&fixture, true, events, 2);
    CHECK(frame.was_inner_activated && !frame.was_pressed_outside);
    events[0] = event_move(400.0f, 400.0f);
    events[1] = event_scroll(400.0f, 400.0f, 0.0f, -10.0f, ScrollPhase::Single, false);
    frame = popup_frame(&fixture, true, events, 2);
    CHECK(frame.inner_list.is_hovered && frame.is_inner_list_scrolled && !frame.is_list_scrolled);
    // The part of an inner control that the box cuts off is not there: a press on it is a press outside.
    events[0] = event_press(800.0f, 400.0f, PointerButton::Left, 1, 0);
    events[1] = event_release(800.0f, 400.0f, PointerButton::Left);
    frame = popup_frame(&fixture, true, events, 2);
    CHECK(frame.was_pressed_outside && !frame.inner_list.was_pressed);

    // Closed: the frame after, everything underneath reacts again.
    frame = popup_frame(&fixture, false, nullptr, 0);
    events[0] = event_press(150.0f, 120.0f, PointerButton::Left, 1, 0);
    events[1] = event_release(150.0f, 120.0f, PointerButton::Left);
    events[2] = event_scroll(100.0f, 400.0f, 0.0f, -10.0f, ScrollPhase::Single, false);
    frame = popup_frame(&fixture, false, events, 3);
    CHECK(frame.was_below_activated && frame.is_list_scrolled);

    // Without an id it is a box that blocks nothing; ends without a begin do nothing.
    frame_begin(&fixture);
    CHECK(!ui_popup_begin(&fixture.ui, 0, POPUP_BOX));
    ui_popup_end(&fixture.ui);
    ui_popup_end(&fixture.ui);
    CHECK(fixture.ui.items.count == 0 && fixture.list.clip_depth == 0 && fixture.list.instances.count > 0);
    ui_end_frame(&fixture.ui);
    arena_destroy(&arena);
    fixture_destroy(&fixture);
}

// A picture of every control in every state. Only one item can be hovered or pressed at a time, so
// the picture is put together from tiles: each is drawn in frames of its own, with the pointer
// where its state needs it, and composited into the same pixels.
// Points: the picture and the lengths of its layout grow with the scale factor of the atlas.
constexpr float SHOWCASE_WIDTH = 820.0f;
constexpr float SHOWCASE_HEIGHT = 590.0f;
constexpr uint32_t SHOWCASE_TILE_COUNT = 22;

enum struct ShowcasePointer : uint8_t {
    Away,
    Over,
    Held,
};

struct ShowcaseTile {
    const char *caption;
    uint32_t column;
    uint32_t row;
    ShowcasePointer pointer;
    float pointer_x; // points from the top-left corner of the tile's control
    float pointer_y;
};

static float showcase_pixels(const Fixture *fixture, float points) {
    return floorf(points * fixture->atlas.scale_factor);
}

static const ShowcaseTile SHOWCASE_TILES[SHOWCASE_TILE_COUNT] = {
    {"button", 0, 0, ShowcasePointer::Away, 0.0f, 0.0f},
    {"hovered", 1, 0, ShowcasePointer::Over, 15.0f, 10.0f},
    {"pressed", 2, 0, ShowcasePointer::Held, 15.0f, 10.0f},
    {"active", 3, 0, ShowcasePointer::Away, 0.0f, 0.0f},
    {"active, hovered", 4, 0, ShowcasePointer::Over, 15.0f, 10.0f},
    {"disabled", 5, 0, ShowcasePointer::Over, 15.0f, 10.0f},
    {"cut label", 0, 1, ShowcasePointer::Away, 0.0f, 0.0f},
    {"small buttons", 1, 1, ShowcasePointer::Over, 35.0f, 10.0f},
    {"one of three", 2, 1, ShowcasePointer::Away, 0.0f, 0.0f},
    {"active, pressed", 4, 1, ShowcasePointer::Held, 15.0f, 10.0f},
    {"disabled, active", 5, 1, ShowcasePointer::Away, 0.0f, 0.0f},
    {"text field", 0, 2, ShowcasePointer::Away, 0.0f, 0.0f},
    {"focused", 1, 2, ShowcasePointer::Away, 0.0f, 0.0f},
    {"selection", 2, 2, ShowcasePointer::Away, 0.0f, 0.0f},
    {"unfocused", 3, 2, ShowcasePointer::Away, 0.0f, 0.0f},
    {"composition", 4, 2, ShowcasePointer::Away, 0.0f, 0.0f},
    {"scrolled, escapes", 5, 2, ShowcasePointer::Away, 0.0f, 0.0f},
    {"list, a row hovered", 0, 3, ShowcasePointer::Over, 50.0f, 35.0f},
    {"scrollbar thumb held", 2, 3, ShowcasePointer::Held, 0.0f, 0.0f},
    {"all visible: no thumb", 4, 3, ShowcasePointer::Away, 0.0f, 0.0f},
    {"popup over controls", 0, 6, ShowcasePointer::Over, 0.0f, 0.0f},
    {"popup, a row hovered", 3, 6, ShowcasePointer::Over, 0.0f, 0.0f},
};

static Rectangle showcase_tile_origin(const Fixture *fixture, uint32_t tile_index) {
    UiMetrics metrics = ui_metrics(&fixture->atlas);
    float row_pitch = metrics.cell_height + metrics.row_height + showcase_pixels(fixture, 18.0f);
    return {showcase_pixels(fixture, 20.0f + (float)SHOWCASE_TILES[tile_index].column * 132.0f),
            showcase_pixels(fixture, 15.0f) + (float)SHOWCASE_TILES[tile_index].row * row_pitch,
            showcase_pixels(fixture, 120.0f), metrics.row_height};
}

// The cells of text that fit into a row of `width` with the padding of the metrics on both sides.
static uint32_t cells_in_width(float width, UiMetrics metrics) {
    float cells = floorf((width - 2.0f * metrics.padding_x) / metrics.cell_width);
    return cells >= 1.0f ? (uint32_t)cells : 0;
}

static void showcase_field_draw(Fixture *fixture, uint32_t tile_index, Rectangle rectangle) {
    static UiTextField field;
    field = {};
    Ui *ui = &fixture->ui;
    uint64_t id = ui_id(string_literal("field"), tile_index);
    bool is_focused = true;
    String placeholder = string_literal("Find in file");
    if (tile_index == 11) {
        is_focused = false;
    } else if (tile_index == 12) {
        ui_text_field_set_text(&field, string_literal("draw_list"));
    } else if (tile_index == 13 || tile_index == 14) {
        ui_text_field_set_text(&field, string_literal("cell_count"));
        for (uint32_t index = 0; index < 5; index += 1) ui_text_field_handle_key(&field, Key::Left, MODIFIER_SHIFT);
        is_focused = tile_index == 13;
    } else if (tile_index == 15) {
        ui_text_field_set_text(&field, string_literal("\xE6\x97\xA5\xE6\x9C\xAC"));
        ui_text_field_set_composition(&field, string_literal("\xE3\x81\x94\xE3\x81\xAF\xE3\x82\x93"));
    } else {
        ui_text_field_set_text(&field, string_literal("a long pattern with a\xE2\x80\x8B"
                                                      "b in it"));
        for (uint32_t index = 0; index < 4; index += 1) ui_text_field_handle_key(&field, Key::Left, 0);
    }
    ui_text_field(ui, id, rectangle, &field, is_focused, placeholder);
}

static void showcase_list_draw(Fixture *fixture, uint32_t tile_index, Rectangle panel, uint64_t total_row_count,
                               double scroll_fraction) {
    static const char *const NAMES[] = {"base",      "text",   "file",  "syntax",         "diff",
                                        "git",       "render", "view",  "platform",       "app",
                                        "resources", "tests",  "tools", "CMakeLists.txt", "CLAUDE.md"};
    Ui *ui = &fixture->ui;
    UiMetrics metrics = ui->metrics;
    ui_box(ui, panel, ThemeColor::PanelBackground, ThemeColor::Border);
    Rectangle inside = {panel.x + metrics.border, panel.y + metrics.border, panel.width - 2.0f * metrics.border,
                        panel.height - 2.0f * metrics.border};
    Rectangle track = {inside.x + inside.width - metrics.cell_width, inside.y, metrics.cell_width, inside.height};
    Rectangle rows = {inside.x, inside.y, inside.width - track.width, inside.height};
    double content_height = (double)total_row_count * (double)metrics.row_height;
    double scroll_y = maximum(content_height - (double)rows.height, 0.0) * scroll_fraction;
    UiListLayout layout = ui_list_layout(ui, rows, total_row_count, &scroll_y);
    draw_list_push_clip(ui->draw_list, rows);
    for (uint32_t index = 0; index < layout.row_count; index += 1) {
        uint64_t row = layout.first_row + index;
        Rectangle row_rectangle = {rows.x, layout.first_row_y + (float)index * metrics.row_height, rows.width,
                                   metrics.row_height};
        ui_list_row(ui, ui_id(string_literal("row"), tile_index * 1000 + row), row_rectangle, row == 4);
        ui_text(ui, row_rectangle.x + metrics.padding_x, row_rectangle.y + metrics.padding_y,
                string_from_c_string(NAMES[row % 15]), row == 4 ? ThemeColor::Text : ThemeColor::TextDim, FontStyle::Regular,
                cells_in_width(rows.width, metrics));
    }
    draw_list_pop_clip(ui->draw_list);
    double visible_fraction = content_height > 0.0 ? (double)rows.height / content_height : 1.0;
    ui_scrollbar(ui, ui_id(string_literal("scrollbar"), tile_index), track, visible_fraction, &scroll_fraction);
}

static void showcase_popup_draw(Fixture *fixture, uint32_t tile_index, Rectangle origin) {
    static UiTextField field;
    Ui *ui = &fixture->ui;
    UiMetrics metrics = ui->metrics;
    // What the popup covers: controls that must not look hovered under it.
    for (uint32_t index = 0; index < 3; index += 1) {
        ui_button(ui, ui_id(string_literal("covered"), tile_index * 10 + index),
                  {origin.x + showcase_pixels(fixture, (float)index * 125.0f), origin.y + showcase_pixels(fixture, 15.0f),
                   showcase_pixels(fixture, 115.0f), metrics.row_height},
                  string_literal("Covered"), {});
    }
    Rectangle box = {origin.x + showcase_pixels(fixture, 30.0f), origin.y, showcase_pixels(fixture, 280.0f),
                     5.0f * metrics.row_height + 4.0f * metrics.padding_y + 2.0f * metrics.border};
    ui_popup_begin(ui, ui_id(string_literal("popup"), tile_index), box);
    float inner_x = box.x + metrics.border + metrics.padding_y;
    float inner_width = box.width - 2.0f * (metrics.border + metrics.padding_y);
    float y = box.y + metrics.border + metrics.padding_y;
    field = {};
    ui_text_field_set_text(&field, string_literal("ui_"));
    ui_text_field(ui, ui_id(string_literal("popup field"), tile_index), {inner_x, y, inner_width, metrics.row_height},
                  &field, true, {});
    y += metrics.row_height + metrics.padding_y;
    static const char *const MATCHES[] = {"src/app/ui.h", "src/app/ui.cpp", "tests/test_app_ui.cpp"};
    for (uint32_t index = 0; index < 3; index += 1) {
        Rectangle row = {inner_x, y, inner_width, metrics.row_height};
        ui_list_row(ui, ui_id(string_literal("match"), tile_index * 10 + index), row, index == 0);
        ui_text(ui, row.x + metrics.padding_x, row.y + metrics.padding_y, string_from_c_string(MATCHES[index]),
                ThemeColor::Text, FontStyle::Regular, cells_in_width(row.width, metrics));
        y += metrics.row_height;
    }
    y += metrics.padding_y;
    float open_width = ui_button_width(ui, string_literal("Open"));
    float cancel_width = ui_button_width(ui, string_literal("Cancel"));
    ui_button(ui, ui_id(string_literal("cancel"), tile_index),
              {inner_x + inner_width - open_width - cancel_width - metrics.padding_x, y, cancel_width, metrics.row_height},
              string_literal("Cancel"), {});
    ui_button(ui, ui_id(string_literal("open"), tile_index),
              {inner_x + inner_width - open_width, y, open_width, metrics.row_height}, string_literal("Open"), {});
    ui_popup_end(ui);
}

static Rectangle showcase_control_rectangle(const Fixture *fixture, uint32_t tile_index) {
    Rectangle origin = showcase_tile_origin(fixture, tile_index);
    origin.y += ui_metrics(&fixture->atlas).cell_height + showcase_pixels(fixture, 3.0f);
    return origin;
}

static void showcase_tile_draw(Fixture *fixture, uint32_t tile_index) {
    Ui *ui = &fixture->ui;
    UiMetrics metrics = ui->metrics;
    Rectangle origin = showcase_tile_origin(fixture, tile_index);
    Rectangle control = showcase_control_rectangle(fixture, tile_index);
    ui_text(ui, origin.x, origin.y, string_from_c_string(SHOWCASE_TILES[tile_index].caption), ThemeColor::TextDim,
            FontStyle::Regular, 60);
    uint64_t id = ui_id(string_literal("tile"), tile_index);
    UiButtonOptions active = {};
    active.is_active = true;
    UiButtonOptions disabled = {};
    disabled.is_disabled = true;
    Rectangle button = {control.x, control.y, ui_button_width(ui, string_literal("Save all")), metrics.row_height};
    switch (tile_index) {
    case 0:
    case 1:
    case 2: ui_button(ui, id, button, string_literal("Save all"), {}); break;
    case 3:
    case 4:
    case 9: ui_button(ui, id, button, string_literal("Save all"), active); break;
    case 5: ui_button(ui, id, button, string_literal("Save all"), disabled); break;
    case 6:
        ui_button(ui, id, {control.x, control.y, showcase_pixels(fixture, 75.0f), metrics.row_height},
                  string_literal("A label too long"), {});
        break;
    case 7:
        for (uint32_t index = 0; index < 3; index += 1) {
            static const char *const SIGNS[] = {"+", "-", "x"};
            ui_button(ui, ui_id(string_literal("small"), index),
                      {control.x + (float)index * (metrics.row_height + showcase_pixels(fixture, 4.0f)), control.y,
                       metrics.row_height, metrics.row_height},
                      string_from_c_string(SIGNS[index]), {});
        }
        break;
    case 8: {
        // Neighbours share one border line: each starts on the last pixels of the one before, and
        // the active one is drawn last so that its border is whole.
        static const char *const CHOICES[] = {"Files", "Changes", "Branches"};
        const uint32_t ORDER[] = {0, 2, 1};
        float choice_x[3];
        float x = control.x;
        for (uint32_t index = 0; index < 3; index += 1) {
            choice_x[index] = x;
            x += ui_button_width(ui, string_from_c_string(CHOICES[index])) - metrics.border;
        }
        for (uint32_t index = 0; index < 3; index += 1) {
            uint32_t choice = ORDER[index];
            String label = string_from_c_string(CHOICES[choice]);
            ui_button(ui, ui_id(string_literal("choice"), choice),
                      {choice_x[choice], control.y, ui_button_width(ui, label), metrics.row_height}, label,
                      choice == 1 ? active : UiButtonOptions{});
        }
        break;
    }
    case 10:
        disabled.is_active = true;
        ui_button(ui, id, button, string_literal("Save all"), disabled);
        break;
    case 11:
    case 12:
    case 13:
    case 14:
    case 15:
    case 16: showcase_field_draw(fixture, tile_index, control); break;
    case 17:
        showcase_list_draw(fixture, tile_index,
                           {control.x, control.y, showcase_pixels(fixture, 240.0f), 5.5f * metrics.row_height}, 40, 0.06);
        break;
    case 18:
        showcase_list_draw(fixture, tile_index,
                           {control.x, control.y, showcase_pixels(fixture, 240.0f), 5.5f * metrics.row_height}, 15, 1.0);
        break;
    case 19:
        showcase_list_draw(fixture, tile_index,
                           {control.x, control.y, showcase_pixels(fixture, 240.0f), 5.5f * metrics.row_height}, 4, 0.0);
        break;
    default: showcase_popup_draw(fixture, tile_index, control); break;
    }
}

// Where the pointer of a tile is, in the frame.
static void showcase_pointer_position(const Fixture *fixture, uint32_t tile_index, float *x, float *y) {
    UiMetrics metrics = ui_metrics(&fixture->atlas);
    Rectangle control = showcase_control_rectangle(fixture, tile_index);
    *x = control.x + showcase_pixels(fixture, SHOWCASE_TILES[tile_index].pointer_x);
    *y = control.y + showcase_pixels(fixture, SHOWCASE_TILES[tile_index].pointer_y);
    if (tile_index == 18) {
        *x = control.x + showcase_pixels(fixture, 240.0f) - metrics.border - metrics.cell_width / 2.0f;
        *y = control.y + 5.5f * metrics.row_height - metrics.border - showcase_pixels(fixture, 10.0f);
    } else if (tile_index == 20) {
        // Over a covered button, beside the popup's box.
        *x = control.x + showcase_pixels(fixture, 10.0f);
        *y = control.y + showcase_pixels(fixture, 25.0f);
    } else if (tile_index == 21) {
        *x = control.x + showcase_pixels(fixture, 100.0f);
        *y = control.y + metrics.border + 2.0f * metrics.padding_y + 2.5f * metrics.row_height;
    }
}

static void showcase_frame_begin(Fixture *fixture) {
    glyph_atlas_begin_frame(&fixture->atlas, UINT64_MAX);
    draw_list_begin(&fixture->list, showcase_pixels(fixture, SHOWCASE_WIDTH), showcase_pixels(fixture, SHOWCASE_HEIGHT));
    ui_begin_frame(&fixture->ui, &fixture->list, &fixture->atlas, &fixture->theme);
}

static void test_showcase_pictures() {
    Arena arena = arena_create(128 << 20);
    String directory = build_directory(&arena);
    for (uint32_t picture_index = 0; picture_index < THEME_BUILT_IN_COUNT * 2; picture_index += 1) {
        uint32_t theme_index = picture_index / 2;
        bool is_double = picture_index % 2 == 1;
        Fixture fixture = {};
        fixture_create(&fixture, is_double ? 2.0f : 1.0f);
        CHECK(theme_set_built_in(&fixture.theme, theme_built_in_name(theme_index)));
        fixture.ui.is_caret_visible = true;
        // On the panel background, where most controls live.
        Frame picture = frame_create(&arena, (uint32_t)showcase_pixels(&fixture, SHOWCASE_WIDTH),
                                     (uint32_t)showcase_pixels(&fixture, SHOWCASE_HEIGHT),
                                     theme_color(&fixture, ThemeColor::PanelBackground));
        uint64_t instance_count = 0;
        for (uint32_t tile_index = 0; tile_index < SHOWCASE_TILE_COUNT; tile_index += 1) {
            float pointer_x = 0.0f;
            float pointer_y = 0.0f;
            showcase_pointer_position(&fixture, tile_index, &pointer_x, &pointer_y);
            // First shown, so that there is something to aim at; then with the pointer on it.
            for (uint32_t pass = 0; pass < 2; pass += 1) {
                showcase_frame_begin(&fixture);
                if (pass == 1 && SHOWCASE_TILES[tile_index].pointer != ShowcasePointer::Away) {
                    move_pointer(&fixture, pointer_x, pointer_y);
                    if (SHOWCASE_TILES[tile_index].pointer == ShowcasePointer::Held)
                        press_left(&fixture, pointer_x, pointer_y);
                }
                showcase_tile_draw(&fixture, tile_index);
                ui_end_frame(&fixture.ui);
            }
            CHECK(!fixture.list.is_truncated && !fixture.atlas.is_full && fixture.list.clip_depth == 0);
            CHECK(!fixture.ui.needs_another_frame);
            frame_render(&picture, &fixture.list, &fixture.atlas);
            instance_count += fixture.list.instances.count;
            showcase_frame_begin(&fixture);
            release_left(&fixture, -10.0f, -10.0f);
            PlatformEvent leave = event_leave();
            CHECK(ui_handle_event(&fixture.ui, &leave));
            ui_end_frame(&fixture.ui);
        }
        StringBuilder name = string_builder_create(64, &arena);
        string_builder_append(&name, string_literal("ui_sample_"));
        string_builder_append(&name, theme_built_in_name(theme_index));
        string_builder_append(&name, is_double ? string_literal("_2x.png") : string_literal("_1x.png"));
        String path = path_join(directory, string_builder_string(&name), &arena);
        CHECK(frame_write_png(&picture, path));
        printf("sample of the controls: %.*s (%u x %u pixels, %llu instances)\n", (int)path.size, path.data, picture.width,
               picture.height, (unsigned long long)instance_count);
        fixture_destroy(&fixture);
    }
    arena_destroy(&arena);
}

// Builds the frame the brief asks to measure: 2000 items of which 200 are buttons with labels.
static uint32_t measured_frame_build(Fixture *fixture, const PlatformEvent *events, uint32_t event_count) {
    uint32_t activated_count = 0;
    glyph_atlas_begin_frame(&fixture->atlas, UINT64_MAX);
    draw_list_begin(&fixture->list, 4000.0f, 2400.0f);
    ui_begin_frame(&fixture->ui, &fixture->list, &fixture->atlas, &fixture->theme);
    for (uint32_t index = 0; index < event_count; index += 1) ui_handle_event(&fixture->ui, &events[index]);
    for (uint32_t index = 0; index < 1800; index += 1) {
        Rectangle rectangle = {(float)(index % 60) * 60.0f, 600.0f + (float)(index / 60) * 50.0f, 60.0f, 50.0f};
        UiItemState state = ui_item(&fixture->ui, ui_id(string_literal("item"), index), rectangle, index % 100 == 0);
        activated_count += state.was_activated ? 1 : 0;
    }
    for (uint32_t index = 0; index < 200; index += 1) {
        Rectangle rectangle = {(float)(index % 20) * 190.0f, (float)(index / 20) * 50.0f, 180.0f, 48.0f};
        UiButtonOptions options = {};
        options.is_active = index % 7 == 0;
        activated_count +=
            ui_button(&fixture->ui, ui_id(string_literal("button"), index), rectangle, string_literal("Button 12"), options)
                ? 1
                : 0;
    }
    ui_end_frame(&fixture->ui);
    return activated_count;
}

// An ordinary window of 1440 x 900 points at scale 2: strips of buttons, a side panel, two more
// lists and a popup with a list, rows of text in each and their scrollbars, a text field; about
// 300 controls.
static uint32_t ordinary_frame_build(Fixture *fixture, UiTextField *field, const PlatformEvent *events,
                                     uint32_t event_count) {
    Ui *ui = &fixture->ui;
    glyph_atlas_begin_frame(&fixture->atlas, UINT64_MAX);
    draw_list_begin(&fixture->list, 2880.0f, 1800.0f);
    ui_begin_frame(ui, &fixture->list, &fixture->atlas, &fixture->theme);
    for (uint32_t index = 0; index < event_count; index += 1) ui_handle_event(ui, &events[index]);
    float row_height = ui->metrics.row_height;
    uint32_t activated_count = 0;
    for (uint32_t index = 0; index < 80; index += 1) {
        Rectangle rectangle = {(float)(index % 40) * 72.0f, (float)(index / 40) * row_height, 70.0f, row_height};
        UiButtonOptions options = {};
        options.is_active = index == 3;
        activated_count +=
            ui_button(ui, ui_id(string_literal("button"), index), rectangle, string_literal("Tab"), options) ? 1 : 0;
    }
    for (uint32_t list_index = 0; list_index < 4; list_index += 1) {
        Rectangle rectangle = {(float)list_index * 700.0f, 100.0f, 680.0f, 1690.0f};
        if (list_index == 3) ui_popup_begin(ui, ui_id(string_literal("popup"), 0), rectangle);
        uint64_t list_id = ui_id(string_literal("list"), list_index);
        ui_item(ui, list_id, rectangle, true);
        double scroll_y = 12345.0;
        UiListLayout layout = ui_list_layout(ui, rectangle, 100000, &scroll_y);
        draw_list_push_clip(&fixture->list, rectangle);
        for (uint32_t row = 0; row < layout.row_count; row += 1) {
            Rectangle row_rectangle = {rectangle.x, layout.first_row_y + (float)row * row_height, rectangle.width - 12.0f,
                                       row_height};
            UiItemState state = ui_list_row(ui, ui_id(string_literal("row"), list_index * 1000000 + layout.first_row + row),
                                            row_rectangle, row == 5);
            activated_count += state.was_activated ? 1 : 0;
            ui_text(ui, row_rectangle.x + ui->metrics.padding_x, row_rectangle.y + ui->metrics.padding_y,
                    string_literal("src/app/application.cpp"), ThemeColor::Text, FontStyle::Regular, 40);
        }
        draw_list_pop_clip(&fixture->list);
        double scroll_fraction = 0.25;
        ui_scrollbar(ui, ui_id(string_literal("scrollbar"), list_index),
                     {rectangle.x + rectangle.width - 12.0f, rectangle.y, 12.0f, rectangle.height}, 0.01, &scroll_fraction);
        if (list_index == 3) ui_popup_end(ui);
    }
    ui_text_field(ui, ui_id(string_literal("field"), 0), {2100.0f, 2.0f * row_height, 700.0f, row_height}, field, true, {});
    ui_end_frame(ui);
    return activated_count;
}

// The frame at both limits: UI_POINTER_EVENT_LIMIT presses and releases over no item, each of which
// looks at every previous item, and UI_ITEM_LIMIT controls, each of which looks at every event.
static void limit_frame_build(Fixture *fixture, bool is_with_events, bool is_drawing_buttons) {
    Ui *ui = &fixture->ui;
    glyph_atlas_begin_frame(&fixture->atlas, UINT64_MAX);
    draw_list_begin(&fixture->list, 128.0f * 104.0f + 100.0f, 128.0f * 50.0f);
    ui_begin_frame(ui, &fixture->list, &fixture->atlas, &fixture->theme);
    for (uint32_t index = 0; is_with_events && index < UI_POINTER_EVENT_LIMIT; index += 1) {
        PlatformEvent event = index % 2 == 0 ? event_press(128.0f * 104.0f + 50.0f, 5.0f, PointerButton::Left, 1, 0)
                                             : event_release(128.0f * 104.0f + 50.0f, 5.0f, PointerButton::Left);
        ui_handle_event(ui, &event);
    }
    // As wide as their label asks for: a tighter button costs a clip, and so many clips do not fit
    // into a draw list.
    float button_width = ui_button_width(ui, string_literal("Save"));
    for (uint32_t index = 0; index < UI_ITEM_LIMIT; index += 1) {
        Rectangle rectangle = {(float)(index % 128) * 104.0f, (float)(index / 128) * 50.0f, button_width, 48.0f};
        if (is_drawing_buttons) {
            ui_button(ui, ui_id(string_literal("item"), index), rectangle, string_literal("Save"), {});
        } else {
            ui_item(ui, ui_id(string_literal("item"), index), rectangle, false);
        }
    }
    ui_end_frame(ui);
}

static void test_measurements() {
    Fixture fixture = {};
    fixture_create(&fixture, 2.0f);
    uint32_t repeat_count = memory_is_guarded() ? 3 : 100;

    // The ordinary frame: at rest, and with a move, a press, a release and a scroll.
    static UiTextField ordinary_field;
    ordinary_field = {};
    ui_text_field_set_text(&ordinary_field, string_literal("draw_list_add_text"));
    PlatformEvent ordinary_events[4] = {event_move(200.0f, 300.0f), event_press(200.0f, 300.0f, PointerButton::Left, 1, 0),
                                        event_release(200.0f, 300.0f, PointerButton::Left),
                                        event_scroll(200.0f, 300.0f, 0.0f, 3.0f, ScrollPhase::Single, false)};
    ordinary_frame_build(&fixture, &ordinary_field, nullptr, 0);
    uint64_t ordinary_quiet_nanoseconds = UINT64_MAX;
    uint64_t ordinary_busy_nanoseconds = UINT64_MAX;
    // Beside each time that a CHECK judges, the processor time of this thread: that is judged.
    uint64_t ordinary_busy_thread_nanoseconds = UINT64_MAX;
    for (uint32_t repeat = 0; repeat < repeat_count; repeat += 1) {
        uint64_t start = time_now_nanoseconds();
        ordinary_frame_build(&fixture, &ordinary_field, nullptr, 0);
        ordinary_quiet_nanoseconds = minimum(ordinary_quiet_nanoseconds, time_now_nanoseconds() - start);
        TestTimes start_times = test_times_now();
        ordinary_frame_build(&fixture, &ordinary_field, ordinary_events, 4);
        TestTimes times = test_times_since(start_times);
        ordinary_busy_nanoseconds = minimum(ordinary_busy_nanoseconds, times.clock_nanoseconds);
        ordinary_busy_thread_nanoseconds = minimum(ordinary_busy_thread_nanoseconds, times.thread_nanoseconds);
    }
    CHECK(fixture.ui.items.count > 200 && fixture.ui.items.count < 400 && !fixture.list.is_truncated);
    printf("ordinary frame of %llu items (%llu instances): %llu us at rest, %llu us with four events\n",
           (unsigned long long)fixture.ui.items.count, (unsigned long long)fixture.list.instances.count,
           (unsigned long long)(ordinary_quiet_nanoseconds / 1000), (unsigned long long)(ordinary_busy_nanoseconds / 1000));

    // The frame at both limits, as bare items and as buttons, and what the events add to it.
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        uint64_t limit_nanoseconds[2] = {UINT64_MAX, UINT64_MAX};
        uint64_t limit_thread_nanoseconds[2] = {UINT64_MAX, UINT64_MAX};
        limit_frame_build(&fixture, false, pass == 1);
        for (uint32_t repeat = 0; repeat < (memory_is_guarded() ? 1u : 5u); repeat += 1) {
            for (uint32_t is_with_events = 0; is_with_events < 2; is_with_events += 1) {
                TestTimes start_times = test_times_now();
                limit_frame_build(&fixture, is_with_events == 1, pass == 1);
                TestTimes times = test_times_since(start_times);
                limit_nanoseconds[is_with_events] = minimum(limit_nanoseconds[is_with_events], times.clock_nanoseconds);
                limit_thread_nanoseconds[is_with_events] =
                    minimum(limit_thread_nanoseconds[is_with_events], times.thread_nanoseconds);
                CHECK(fixture.ui.items.count == UI_ITEM_LIMIT && !fixture.list.is_truncated);
                CHECK(fixture.ui.pointer_event_count == (is_with_events == 1 ? UI_POINTER_EVENT_LIMIT : 0u));
            }
        }
        printf("frame of %u %s (%llu instances): %llu us without events, %llu us with %u presses and releases\n",
               UI_ITEM_LIMIT, pass == 0 ? "items" : "buttons", (unsigned long long)fixture.list.instances.count,
               (unsigned long long)(limit_nanoseconds[0] / 1000), (unsigned long long)(limit_nanoseconds[1] / 1000),
               UI_POINTER_EVENT_LIMIT);
        // A gross bound: an accidental product of items, events and items would take a minute.
        if (!memory_is_guarded()) CHECK(limit_thread_nanoseconds[1] < 2000ull * 1000 * 1000);
    }
    if (!memory_is_guarded()) CHECK(ordinary_busy_thread_nanoseconds < 20ull * 1000 * 1000);

    // A frame with 2000 items and 200 buttons: without events, and with a move, a press and a release.
    PlatformEvent events[3] = {event_move(1000.0f, 1000.0f), event_press(95.0f, 25.0f, PointerButton::Left, 1, 0),
                               event_release(95.0f, 25.0f, PointerButton::Left)};
    measured_frame_build(&fixture, nullptr, 0);
    uint64_t quiet_nanoseconds = UINT64_MAX;
    uint64_t busy_nanoseconds = UINT64_MAX;
    uint64_t quiet_thread_nanoseconds = UINT64_MAX;
    for (uint32_t repeat = 0; repeat < repeat_count; repeat += 1) {
        TestTimes start_times = test_times_now();
        uint32_t activated_count = measured_frame_build(&fixture, nullptr, 0);
        TestTimes times = test_times_since(start_times);
        quiet_nanoseconds = minimum(quiet_nanoseconds, times.clock_nanoseconds);
        quiet_thread_nanoseconds = minimum(quiet_thread_nanoseconds, times.thread_nanoseconds);
        CHECK(activated_count == 0);
        uint64_t start = time_now_nanoseconds();
        activated_count = measured_frame_build(&fixture, events, 3);
        busy_nanoseconds = minimum(busy_nanoseconds, time_now_nanoseconds() - start);
        CHECK(activated_count == 1);
    }
    CHECK(fixture.ui.items.count == 2000 && !fixture.list.is_truncated);
    printf("frame of 2000 items, 200 of them buttons (%llu instances): %llu us without events, %llu us with three\n",
           (unsigned long long)fixture.list.instances.count, (unsigned long long)(quiet_nanoseconds / 1000),
           (unsigned long long)(busy_nanoseconds / 1000));

    // ui_item alone, with no event and with a frame full of events: its cost per item.
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        uint64_t item_nanoseconds = UINT64_MAX;
        for (uint32_t repeat = 0; repeat < repeat_count / 3; repeat += 1) {
            frame_begin(&fixture);
            for (uint32_t index = 0; pass == 1 && index < UI_POINTER_EVENT_LIMIT; index += 1) {
                PlatformEvent event = index % 2 == 0 ? event_press(5.0f, 5.0f, PointerButton::Left, 1, 0)
                                                     : event_release(5.0f, 5.0f, PointerButton::Left);
                ui_handle_event(&fixture.ui, &event);
            }
            uint64_t start = time_now_nanoseconds();
            for (uint32_t index = 0; index < UI_ITEM_LIMIT; index += 1) {
                ui_item(&fixture.ui, ui_id(string_literal("item"), index),
                        {(float)(index % 128) * 8.0f, (float)(index / 128) * 6.0f, 8.0f, 6.0f}, false);
            }
            item_nanoseconds = minimum(item_nanoseconds, time_now_nanoseconds() - start);
            ui_end_frame(&fixture.ui);
        }
        printf("ui_item with %u pointer events in the frame: %.1f ns per item\n", pass == 0 ? 0u : UI_POINTER_EVENT_LIMIT,
               (double)item_nanoseconds / (double)UI_ITEM_LIMIT);
    }

    // ui_handle_event against 10 thousand previous items, the pointer over the first one registered
    // (the last one looked at) and over none.
    for (uint32_t frame = 0; frame < 2; frame += 1) {
        frame_begin(&fixture);
        for (uint32_t index = 0; index < 10000; index += 1) {
            ui_item(&fixture.ui, ui_id(string_literal("item"), index),
                    {(float)(index % 100) * 10.0f, (float)(index / 100) * 7.0f, 10.0f, 7.0f}, index % 2 == 0);
        }
        ui_end_frame(&fixture.ui);
    }
    uint32_t event_count = 200;
    uint64_t move_nanoseconds = UINT64_MAX;
    uint64_t scroll_nanoseconds = UINT64_MAX;
    uint64_t move_thread_nanoseconds = UINT64_MAX;
    for (uint32_t repeat = 0; repeat < repeat_count; repeat += 1) {
        frame_begin(&fixture);
        TestTimes start_times = test_times_now();
        for (uint32_t index = 0; index < event_count; index += 1) {
            PlatformEvent event = event_move(index % 2 == 0 ? 5.0f : 1100.0f, index % 2 == 0 ? 3.0f : 750.0f);
            ui_handle_event(&fixture.ui, &event);
        }
        TestTimes times = test_times_since(start_times);
        move_nanoseconds = minimum(move_nanoseconds, times.clock_nanoseconds);
        move_thread_nanoseconds = minimum(move_thread_nanoseconds, times.thread_nanoseconds);
        uint64_t start = time_now_nanoseconds();
        for (uint32_t index = 0; index < event_count; index += 1) {
            PlatformEvent event = event_scroll(index % 2 == 0 ? 5.0f : 1100.0f, index % 2 == 0 ? 3.0f : 750.0f, 0.0f, 1.0f,
                                               ScrollPhase::Single, false);
            ui_handle_event(&fixture.ui, &event);
        }
        scroll_nanoseconds = minimum(scroll_nanoseconds, time_now_nanoseconds() - start);
        for (uint32_t index = 0; index < 10000; index += 1) {
            ui_item(&fixture.ui, ui_id(string_literal("item"), index),
                    {(float)(index % 100) * 10.0f, (float)(index / 100) * 7.0f, 10.0f, 7.0f}, index % 2 == 0);
        }
        ui_end_frame(&fixture.ui);
    }
    CHECK(fixture.ui.previous_items.count == 10000);
    printf("ui_handle_event with 10000 previous items: %.2f us per pointer move, %.2f us per scroll\n",
           (double)move_nanoseconds / 1000.0 / (double)event_count,
           (double)scroll_nanoseconds / 1000.0 / (double)event_count);
    // Gross bounds only: fifty times what an M3 takes, to catch an accidental quadratic.
    if (!memory_is_guarded()) {
        CHECK(quiet_thread_nanoseconds < 50ull * 1000 * 1000);
        CHECK(move_thread_nanoseconds / event_count < 5ull * 1000 * 1000);
    }

    // ui_text_field_handle_key on a full field of ASCII and on one of emoji: moving by cluster, by
    // word, and deleting and typing at the start, which moves all the bytes.
    static UiTextField field;
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        field = {};
        uint8_t bytes[UI_TEXT_FIELD_SIZE_LIMIT];
        for (uint32_t index = 0; index < UI_TEXT_FIELD_SIZE_LIMIT; index += 1) {
            bytes[index] =
                pass == 0 ? (uint8_t)(index % 8 == 7 ? ' ' : 'a' + index % 7) : (uint8_t)"\xF0\x9F\x98\x80"[index % 4];
        }
        ui_text_field_set_text(&field, {bytes, UI_TEXT_FIELD_SIZE_LIMIT});
        CHECK(field.size == UI_TEXT_FIELD_SIZE_LIMIT);
        uint32_t key_count = 0;
        uint64_t start = time_now_nanoseconds();
        for (uint32_t repeat = 0; repeat < repeat_count / 3 + 1; repeat += 1) {
            ui_text_field_handle_key(&field, Key::End, 0);
            while (field.caret_offset > 0) {
                ui_text_field_handle_key(&field, Key::Left, 0);
                key_count += 1;
            }
            while (field.caret_offset < field.size) {
                ui_text_field_handle_key(&field, Key::Right, MODIFIER_SHIFT);
                key_count += 1;
            }
        }
        uint64_t cluster_nanoseconds = time_now_nanoseconds() - start;
        uint32_t word_key_count = 0;
        start = time_now_nanoseconds();
        for (uint32_t repeat = 0; repeat < repeat_count / 3 + 1; repeat += 1) {
            while (field.caret_offset > 0) {
                ui_text_field_handle_key(&field, Key::Left, MODIFIER_OPTION);
                word_key_count += 1;
            }
            while (field.caret_offset < field.size) {
                ui_text_field_handle_key(&field, Key::Right, MODIFIER_OPTION);
                word_key_count += 1;
            }
        }
        uint64_t word_nanoseconds = time_now_nanoseconds() - start;
        uint32_t edit_count = 0;
        ui_text_field_handle_key(&field, Key::Home, 0);
        start = time_now_nanoseconds();
        for (uint32_t repeat = 0; repeat < repeat_count * 10; repeat += 1) {
            ui_text_field_handle_key(&field, Key::Delete, 0);
            ui_text_field_insert_text(&field, pass == 0 ? string_literal("a") : string_literal("\xF0\x9F\x98\x80"));
            ui_text_field_handle_key(&field, Key::Left, 0);
            edit_count += 3;
        }
        uint64_t edit_nanoseconds = time_now_nanoseconds() - start;
        CHECK(field.size == UI_TEXT_FIELD_SIZE_LIMIT && field.caret_offset == 0);
        printf(
            "ui_text_field_handle_key on %u bytes of %s: %.0f ns per cluster move, %.0f ns per word move (%u bytes a word), "
            "%.0f ns per delete, insert or move at the start\n",
            UI_TEXT_FIELD_SIZE_LIMIT, pass == 0 ? "ASCII words" : "emoji", (double)cluster_nanoseconds / (double)key_count,
            (double)word_nanoseconds / (double)word_key_count, pass == 0 ? 7u : UI_TEXT_FIELD_SIZE_LIMIT,
            (double)edit_nanoseconds / (double)edit_count);
    }

    // The field itself, full of text with everything selected, and its worst frame: the limit of
    // pointer events, each a double press or its release, on a field full of regional indicators,
    // whose clusters are the costliest to step back over.
    static FieldHarness harness;
    harness_create(&harness, &fixture, 60);
    uint8_t letters[UI_TEXT_FIELD_SIZE_LIMIT];
    for (uint32_t index = 0; index < UI_TEXT_FIELD_SIZE_LIMIT; index += 1) {
        letters[index] = (uint8_t)"\xF0\x9F\x87\xA9"[index % 4];
    }
    ui_text_field_set_text(&harness.field, {letters, sizeof(letters)});
    CHECK(harness.field.size == UI_TEXT_FIELD_SIZE_LIMIT);
    uint64_t field_nanoseconds = UINT64_MAX;
    uint64_t pressed_field_nanoseconds = UINT64_MAX;
    uint64_t pressed_field_thread_nanoseconds = UINT64_MAX;
    uint64_t word_nanoseconds = UINT64_MAX;
    float press_x = harness.rectangle.x + harness.rectangle.width / 2.0f;
    float press_y = harness.rectangle.y + harness.rectangle.height / 2.0f;
    for (uint32_t repeat = 0; repeat < repeat_count; repeat += 1) {
        ui_text_field_select_all(&harness.field);
        frame_begin(&fixture);
        uint64_t start = time_now_nanoseconds();
        ui_text_field(&fixture.ui, harness.id, harness.rectangle, &harness.field, true, {});
        field_nanoseconds = minimum(field_nanoseconds, time_now_nanoseconds() - start);
        ui_end_frame(&fixture.ui);

        frame_begin(&fixture);
        for (uint32_t index = 0; index < UI_POINTER_EVENT_LIMIT; index += 1) {
            PlatformEvent event = index % 2 == 0 ? event_press(press_x, press_y, PointerButton::Left, 2, 0)
                                                 : event_release(press_x, press_y, PointerButton::Left);
            CHECK(ui_handle_event(&fixture.ui, &event));
        }
        TestTimes start_times = test_times_now();
        ui_text_field(&fixture.ui, harness.id, harness.rectangle, &harness.field, true, {});
        TestTimes times = test_times_since(start_times);
        pressed_field_nanoseconds = minimum(pressed_field_nanoseconds, times.clock_nanoseconds);
        pressed_field_thread_nanoseconds = minimum(pressed_field_thread_nanoseconds, times.thread_nanoseconds);
        ui_end_frame(&fixture.ui);
        CHECK(harness.field.anchor_offset == 0 && harness.field.caret_offset == harness.field.size);

        start = time_now_nanoseconds();
        ui_text_field_handle_key(&harness.field, Key::Left, MODIFIER_OPTION);
        ui_text_field_handle_key(&harness.field, Key::Right, MODIFIER_OPTION);
        ui_text_field_handle_key(&harness.field, Key::Backspace, 0);
        ui_text_field_insert_text(&harness.field, string_literal("\xF0\x9F\x87\xA9\xF0\x9F\x87\xA9"));
        word_nanoseconds = minimum(word_nanoseconds, time_now_nanoseconds() - start);
        CHECK(harness.field.size == UI_TEXT_FIELD_SIZE_LIMIT);
    }
    printf("ui_text_field with %u bytes of regional indicators, 60 cells visible: %.1f us, and %.1f us with %u double "
           "presses and releases\n",
           UI_TEXT_FIELD_SIZE_LIMIT, (double)field_nanoseconds / 1000.0, (double)pressed_field_nanoseconds / 1000.0,
           UI_POINTER_EVENT_LIMIT);
    printf("ui_text_field_handle_key on them: %.1f us for a word move back, one forward, a backspace and an insertion\n",
           (double)word_nanoseconds / 1000.0);
    if (!memory_is_guarded()) CHECK(pressed_field_thread_nanoseconds < 200ull * 1000 * 1000);
    fixture_destroy(&fixture);
}

int32_t main() {
    test_metrics();
    test_ids();
    test_zero_value();
    test_press_and_release();
    test_events_within_one_frame();
    test_hover();
    test_overlapping_items();
    test_clipped_items();
    test_needs_another_frame();
    test_pointer_event_limit();
    test_item_limit();
    test_scroll();
    test_scroll_gesture_axis(1.0f);
    test_scroll_gesture_axis(2.0f);
    test_scroll_target_limit();
    test_text_and_box();
    test_button();
    test_button_label_cut();
    test_list_row();
    test_list_layout_against_model();
    test_list_layout_of_huge_lists();
    test_scrollbar_thumb(false);
    test_scrollbar_thumb(true);
    test_scrollbar_dragging(false);
    test_scrollbar_dragging(true);
    test_text_field_against_model();
    test_text_field_editing();
    test_text_field_composition();
    test_text_field_cleaning_and_limits();
    test_text_field_looks();
    test_text_field_selection_and_clip();
    test_text_field_cluster_cut_before_joiner();
    test_text_field_pointer();
    test_popup();
    test_showcase_pictures();
    test_measurements();
    return test_finish("app_ui");
}
