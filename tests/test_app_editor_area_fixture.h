#pragma once

#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#include <cstdio>
#include <cstdlib>
#include <mach-o/dyld.h>
#include <math.h>

#include "app/editor_area.h"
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

static inline Frame frame_create(Arena *arena, uint32_t width, uint32_t height, Color background) {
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

static inline uint8_t *frame_pixel(const Frame *frame, uint32_t x, uint32_t y) {
    ASSERT(x < frame->width && y < frame->height);
    return frame->pixels + ((uint64_t)y * frame->width + x) * 4;
}

static inline uint8_t channel_from_float(float value) {
    return (uint8_t)(clamp(value, 0.0f, 1.0f) * 255.0f + 0.5f);
}

// result = source + destination * (1 - source.alpha) on the four channels of an 8-bit BGRA pixel.
static inline void pixel_blend(uint8_t *pixel, float source_blue, float source_green, float source_red, float source_alpha) {
    float kept = 1.0f - source_alpha;
    pixel[0] = channel_from_float(source_blue + (float)pixel[0] / 255.0f * kept);
    pixel[1] = channel_from_float(source_green + (float)pixel[1] / 255.0f * kept);
    pixel[2] = channel_from_float(source_red + (float)pixel[2] / 255.0f * kept);
    pixel[3] = channel_from_float(source_alpha + (float)pixel[3] / 255.0f * kept);
}

// Rectangle: source = (color.rgb, 1) * color.alpha
static inline void pixel_blend_rectangle(uint8_t *pixel, Color color) {
    float alpha = (float)color.alpha / 255.0f;
    pixel_blend(pixel, (float)color.blue / 255.0f * alpha, (float)color.green / 255.0f * alpha,
                (float)color.red / 255.0f * alpha, alpha);
}

// Glyph: source = (color.rgb, 1) * color.alpha * coverage
static inline void pixel_blend_glyph(uint8_t *pixel, Color color, uint8_t coverage) {
    float strength = (float)color.alpha / 255.0f * ((float)coverage / 255.0f);
    pixel_blend(pixel, (float)color.blue / 255.0f * strength, (float)color.green / 255.0f * strength,
                (float)color.red / 255.0f * strength, strength);
}

// ColorGlyph: source = texel * color.alpha, the texel being BGRA premultiplied by its alpha.
static inline void pixel_blend_color_glyph(uint8_t *pixel, Color color, const uint8_t *texel) {
    float alpha = (float)color.alpha / 255.0f;
    pixel_blend(pixel, (float)texel[0] / 255.0f * alpha, (float)texel[1] / 255.0f * alpha, (float)texel[2] / 255.0f * alpha,
                (float)texel[3] / 255.0f * alpha);
}

static inline uint32_t pixel_bound(float value, uint32_t limit) {
    if (!(value > 0.0f)) return 0;
    if (value >= (float)limit) return limit;
    return (uint32_t)value;
}

// Composites a draw list the way draw.h tells the renderer to: batches and instances in order, a
// pixel drawn when its center lies inside the instance and inside the clip of its batch, a glyph
// texel read without filtering, one texel per pixel.
static inline void frame_render(Frame *frame, const DrawList *list, const GlyphAtlas *atlas) {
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

static inline bool frame_write_png(const Frame *frame, String path) {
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
static inline String build_directory(Arena *arena) {
    char path[4096];
    uint32_t path_capacity = sizeof(path);
    if (_NSGetExecutablePath(path, &path_capacity) != 0) return string_literal(".");
    return string_copy(path_directory(string_from_c_string(path)), arena);
}

constexpr float FRAME_WIDTH = 1200.0f;
constexpr float FRAME_HEIGHT = 800.0f;

// One editor area with everything it shows. The tests fill the members they need and call
// fixture_frame for every frame. The texts given to fixture_create and fixture_set_base are not
// copied: they stay valid until fixture_destroy.
struct Fixture {
    Ui ui;
    DrawList list;
    GlyphAtlas atlas;
    Theme theme;
    Settings settings;
    Arena scratch;
    Document document;
    View view;
    SyntaxStates syntax_states;
    DiffBase diff_base;
    DocumentDiff diff;
    HunkDetails hunk_details;
    bool has_diff;
    EditorArea area;
    Rectangle rectangle;
    EditorAreaGeometry geometry;
    uint64_t id;
    float frame_width;
    float frame_height;
    uint64_t update_nanoseconds;   // what the last editor_area_update took
};

static inline void fixture_lex_all(Fixture *fixture) {
    Arena arena = arena_create(SYNTAX_LINE_SIZE_LIMIT);
    uint8_t *bytes = arena_allocate(&arena, SYNTAX_LINE_SIZE_LIMIT, 1);
    while (true) {
        uint64_t line = syntax_states_next_line(&fixture->syntax_states);
        if (line == INVALID_LINE) break;
        LineRange range = document_line_range(&fixture->document, line);
        uint64_t size = minimum<uint64_t>(range.content_end_offset - range.start_offset, SYNTAX_LINE_SIZE_LIMIT);
        document_read(&fixture->document, range.start_offset, bytes, size);
        uint32_t token_count = 0;
        SyntaxState state = syntax_lex_line(fixture->area.language, syntax_states_at_line(&fixture->syntax_states, line),
                                            {bytes, size}, nullptr, 0, &token_count);
        syntax_states_set_line_end_state(&fixture->syntax_states, state);
    }
    arena_destroy(&arena);
}

// Without start states: for documents whose lines would take long to lex in a test.
static inline void fixture_create_unlexed(Fixture *fixture, float scale_factor, String text, Language language) {
    *fixture = {};
    glyph_atlas_create(&fixture->atlas, {}, 13.0f, scale_factor, 1.2f);
    draw_list_create(&fixture->list);
    CHECK(theme_set_built_in(&fixture->theme, string_literal("dark")));
    ui_create(&fixture->ui);
    settings_set_defaults(&fixture->settings);
    fixture->scratch = arena_create(EDITOR_AREA_SCRATCH_SIZE);
    CHECK(document_create(&fixture->document, text, 0, nullptr));
    view_create(&fixture->view);
    view_follow_document(&fixture->view, &fixture->document);
    syntax_states_create(&fixture->syntax_states, document_line_count(&fixture->document));
    fixture->id = ui_id(string_literal("editor area"), 0);
    fixture->frame_width = FRAME_WIDTH * scale_factor;
    fixture->frame_height = FRAME_HEIGHT * scale_factor;
    fixture->rectangle = {0.0f, 0.0f, fixture->frame_width, fixture->frame_height};

    fixture->area.view = &fixture->view;
    fixture->area.document = &fixture->document;
    fixture->area.syntax_states = &fixture->syntax_states;
    fixture->area.language = language;
    fixture->area.settings = &fixture->settings;
    fixture->area.is_focused = true;
    fixture->area.is_caret_visible = true;
    fixture->area.scratch = &fixture->scratch;
    fixture->area.detail_budget_nanoseconds = UINT64_MAX;
}

static inline void fixture_create(Fixture *fixture, float scale_factor, String text, Language language) {
    fixture_create_unlexed(fixture, scale_factor, text, language);
    fixture_lex_all(fixture);
}

// Compares the document with `base_text` as a compute job would and installs the hunks.
static inline void fixture_set_base(Fixture *fixture, String base_text) {
    CHECK(!fixture->has_diff);
    CHECK(diff_base_create(&fixture->diff_base, base_text, nullptr) == DiffBaseResult::Ok);
    document_diff_create(&fixture->diff);
    hunk_details_create(&fixture->hunk_details);
    document_diff_set_base(&fixture->diff, &fixture->document, DiffBaseKind::Present);
    Arena arena = arena_create(64 << 20);
    DocumentSnapshot snapshot = {};
    CHECK(document_snapshot_create(&snapshot, &fixture->document, &arena));
    Array<DiffHunk> hunks = array_create<DiffHunk>(DOCUMENT_DIFF_HUNK_LIMIT);
    DocumentDiffResult result = document_diff_compute(&snapshot, &fixture->diff_base, UINT64_MAX, &hunks, nullptr);
    CHECK(result == DocumentDiffResult::Ok);
    CHECK(document_diff_set_hunks(&fixture->diff, &fixture->document, hunks.items, hunks.count, snapshot.change_sequence));
    array_destroy(&hunks);
    arena_destroy(&arena);
    fixture->has_diff = true;
    fixture->area.diff_base = &fixture->diff_base;
    fixture->area.diff = &fixture->diff;
    fixture->area.hunk_details = &fixture->hunk_details;
}

static inline void fixture_destroy(Fixture *fixture) {
    if (fixture->has_diff) {
        hunk_details_destroy(&fixture->hunk_details);
        document_diff_destroy(&fixture->diff);
        diff_base_destroy(&fixture->diff_base);
    }
    syntax_states_destroy(&fixture->syntax_states);
    view_destroy(&fixture->view);
    document_destroy(&fixture->document);
    arena_destroy(&fixture->scratch);
    ui_destroy(&fixture->ui);
    draw_list_destroy(&fixture->list);
    glyph_atlas_destroy(&fixture->atlas);
    *fixture = {};
}

static inline bool rectangle_is_inside(Rectangle inner, Rectangle outer) {
    return inner.x >= outer.x && inner.y >= outer.y && inner.x + inner.width <= outer.x + outer.width &&
           inner.y + inner.height <= outer.y + outer.height;
}

// One frame of the area with the given events. Checks what holds for every frame: the scratch arena
// is left as it was, the list is whole, and no pixel is drawn outside the area's rectangle.
static inline EditorAreaResult fixture_frame_with_events(Fixture *fixture, const PlatformEvent *events,
                                                         uint32_t event_count) {
    glyph_atlas_begin_frame(&fixture->atlas, UINT64_MAX);
    draw_list_begin(&fixture->list, fixture->frame_width, fixture->frame_height);
    ui_begin_frame(&fixture->ui, &fixture->list, &fixture->atlas, &fixture->theme);
    fixture->ui.is_caret_visible = true;
    for (uint32_t index = 0; index < event_count; index += 1) CHECK(ui_handle_event(&fixture->ui, &events[index]));
    fixture->geometry = editor_area_geometry(&fixture->ui.metrics, fixture->rectangle,
                                             document_line_count(&fixture->document), &fixture->settings);
    uint64_t scratch_used_size = fixture->scratch.used_size;
    uint64_t start_nanoseconds = time_now_nanoseconds();
    EditorAreaResult result = editor_area_update(&fixture->ui, fixture->id, &fixture->area, &fixture->geometry);
    fixture->update_nanoseconds = time_now_nanoseconds() - start_nanoseconds;
    ui_end_frame(&fixture->ui);
    CHECK(fixture->scratch.used_size == scratch_used_size);
    CHECK(!fixture->list.is_truncated && fixture->list.clip_depth == 0);
    for (uint64_t batch_index = 0; batch_index < fixture->list.batches.count; batch_index += 1) {
        CHECK(rectangle_is_inside(fixture->list.batches.items[batch_index].clip, fixture->rectangle));
    }
    return result;
}

static inline EditorAreaResult fixture_frame(Fixture *fixture) {
    return fixture_frame_with_events(fixture, nullptr, 0);
}

static inline Color fixture_color(const Fixture *fixture, ThemeColor color) {
    return fixture->theme.colors[(uint32_t)color];
}

// Composites the frame drawn last over the panel background and writes it to the build directory.
static inline void fixture_write_picture(Fixture *fixture, const char *name) {
    Arena arena = arena_create(256 << 20);
    Frame picture = frame_create(&arena, (uint32_t)fixture->frame_width, (uint32_t)fixture->frame_height,
                                 fixture_color(fixture, ThemeColor::PanelBackground));
    frame_render(&picture, &fixture->list, &fixture->atlas);
    StringBuilder file_name = string_builder_create(256, &arena);
    string_builder_append(&file_name, string_literal("editor_area_"));
    string_builder_append(&file_name, string_from_c_string(name));
    string_builder_append_byte(&file_name, '_');
    string_builder_append(&file_name, fixture->theme.name);
    string_builder_append(&file_name,
                          fixture->atlas.scale_factor >= 2.0f ? string_literal("_2x.png") : string_literal("_1x.png"));
    String path = path_join(build_directory(&arena), string_builder_string(&file_name), &arena);
    CHECK(frame_write_png(&picture, path));
    printf("picture: %.*s (%u x %u pixels, %llu instances)\n", (int)path.size, path.data, picture.width, picture.height,
           (unsigned long long)fixture->list.instances.count);
    arena_destroy(&arena);
}

static inline bool color_equals(Color a, Color b) {
    return a.red == b.red && a.green == b.green && a.blue == b.blue && a.alpha == b.alpha;
}

// Where row `row` and cell `cell` of the viewport start while nothing is scrolled out in part.
static inline float fixture_row_y(const Fixture *fixture, uint32_t row) {
    return fixture->geometry.viewport.y + (float)row * fixture->ui.metrics.cell_height;
}

static inline float fixture_cell_x(const Fixture *fixture, uint32_t cell) {
    return fixture->geometry.viewport.x + (float)cell * fixture->ui.metrics.cell_width;
}

static inline uint32_t fixture_count_rectangles(const Fixture *fixture, Rectangle rectangle, Color color) {
    uint32_t count = 0;
    for (uint64_t index = 0; index < fixture->list.instances.count; index += 1) {
        const DrawInstance *instance = &fixture->list.instances.items[index];
        if (instance->kind != DrawKind::Rectangle || !color_equals(instance->color, color)) continue;
        if (instance->x == rectangle.x && instance->y == rectangle.y && instance->width == rectangle.width &&
            instance->height == rectangle.height) {
            count += 1;
        }
    }
    return count;
}

static inline uint32_t fixture_count_color(const Fixture *fixture, Color color) {
    uint32_t count = 0;
    for (uint64_t index = 0; index < fixture->list.instances.count; index += 1) {
        const DrawInstance *instance = &fixture->list.instances.items[index];
        if (instance->kind == DrawKind::Rectangle && color_equals(instance->color, color)) count += 1;
    }
    return count;
}

constexpr uint32_t MASK_CELL_COUNT = 64;

// The cells of viewport row `row` that rectangles of `color` cover over the whole height of the
// row, as a text of MASK_CELL_COUNT characters: '#' for a covered cell, '.' for another.
static inline String fixture_row_mask(const Fixture *fixture, uint32_t row, Color color, Arena *arena) {
    uint8_t *mask = arena_allocate(arena, MASK_CELL_COUNT, 1);
    memset(mask, '.', MASK_CELL_COUNT);
    float y = fixture_row_y(fixture, row);
    float cell_width = fixture->ui.metrics.cell_width;
    for (uint64_t index = 0; index < fixture->list.instances.count; index += 1) {
        const DrawInstance *instance = &fixture->list.instances.items[index];
        if (instance->kind != DrawKind::Rectangle || !color_equals(instance->color, color)) continue;
        if (instance->y != y || instance->height != fixture->ui.metrics.cell_height) continue;
        if (instance->x < fixture->geometry.viewport.x) continue;
        float start = (instance->x - fixture->geometry.viewport.x) / cell_width;
        float end = start + instance->width / cell_width;
        // A rectangle that is not on the cell grid shows as a mask no expectation has.
        if (start != floorf(start) || end != floorf(end)) return string_literal("off the grid");
        for (float cell = start; cell < end && cell < (float)MASK_CELL_COUNT; cell += 1.0f) mask[(uint32_t)cell] = '#';
    }
    return {mask, MASK_CELL_COUNT};
}

// `cells` followed by '.' up to MASK_CELL_COUNT.
static inline String mask_expect(const char *cells, Arena *arena) {
    uint8_t *mask = arena_allocate(arena, MASK_CELL_COUNT, 1);
    memset(mask, '.', MASK_CELL_COUNT);
    String text = string_from_c_string(cells);
    ASSERT(text.size <= MASK_CELL_COUNT);
    memcpy(mask, text.data, text.size);
    return {mask, MASK_CELL_COUNT};
}

// Whether the glyph of `cluster` in `style` is drawn in `color` at the cell (x, y).
static inline bool fixture_has_glyph(Fixture *fixture, float x, float y, String cluster, uint32_t cell_count,
                                     FontStyle style, Color color) {
    uint32_t smoothing_level = text_color_smoothing_level(color.red, color.green, color.blue);
    AtlasGlyph glyph = glyph_atlas_get_at_level(&fixture->atlas, cluster, cell_count, style, smoothing_level);
    ASSERT(glyph.width > 0);
    for (uint64_t index = 0; index < fixture->list.instances.count; index += 1) {
        const DrawInstance *instance = &fixture->list.instances.items[index];
        if (instance->kind == DrawKind::Rectangle || !color_equals(instance->color, color)) continue;
        if (instance->x == x + (float)glyph.offset_x && instance->y == y + (float)glyph.offset_y &&
            instance->atlas_x == (float)glyph.atlas_x && instance->atlas_y == (float)glyph.atlas_y) {
            return true;
        }
    }
    return false;
}

static inline uint32_t fixture_count_glyphs(const Fixture *fixture) {
    uint32_t count = 0;
    for (uint64_t index = 0; index < fixture->list.instances.count; index += 1) {
        if (fixture->list.instances.items[index].kind != DrawKind::Rectangle) count += 1;
    }
    return count;
}

static inline Layout fixture_layout(Fixture *fixture) {
    UiMetrics metrics = ui_metrics(&fixture->atlas);
    fixture->geometry =
        editor_area_geometry(&metrics, fixture->rectangle, document_line_count(&fixture->document), &fixture->settings);
    return editor_area_layout(&fixture->area, &fixture->geometry);
}

// Whether the text `text` is drawn from cell `cell` of viewport row `row` on, each of its clusters as
// a glyph in `style` and `color`; spaces have no glyph. ASCII only.
static inline bool fixture_has_text(Fixture *fixture, uint32_t row, uint32_t cell, const char *text, FontStyle style,
                                    Color color) {
    String string = string_from_c_string(text);
    for (uint64_t index = 0; index < string.size; index += 1) {
        if (string.data[index] == ' ') continue;
        if (!fixture_has_glyph(fixture, fixture_cell_x(fixture, cell + (uint32_t)index), fixture_row_y(fixture, row),
                               {string.data + index, 1}, 1, style, color)) {
            return false;
        }
    }
    return true;
}

static const char CPP_SAMPLE[] = "#include <cstdint>\n"
                                 "\n"
                                 "// Counts the lines of a buffer.\n"
                                 "struct LineCounter {\n"
                                 "    uint64_t line_count;\n"
                                 "    bool is_inside_line;\n"
                                 "};\n"
                                 "\n"
                                 "/* A block comment\n"
                                 "   over two lines. */\n"
                                 "static uint64_t count_lines(const char *text, uint64_t size) {\n"
                                 "    uint64_t count = 0;\n"
                                 "    for (uint64_t index = 0; index < size; index += 1) {\n"
                                 "        if (text[index] == '\\n') count += 1;\n"
                                 "    }\n"
                                 "    const char *message = \"lines:\\t%llu\\n\";\n"
                                 "    printf(message, count);\n"
                                 "    return size > 0 ? count + 1 : 0x10;\n"
                                 "}\n";

// The area inside a frame with a margin, so that anything drawn outside its rectangle would show.
static inline void fixture_set_picture_size(Fixture *fixture, float width, float height) {
    float scale = fixture->atlas.scale_factor;
    fixture->frame_width = width * scale;
    fixture->frame_height = height * scale;
    fixture->rectangle = {16.0f * scale, 12.0f * scale, (width - 32.0f) * scale, (height - 24.0f) * scale};
}

// Redirects the user directories of the process to a new empty directory, before anything else runs.
static inline String test_user_directory_create(Arena *arena) {
    String user_directory = test_directory_create(arena);
    setenv("CX_USER_DIRECTORY", string_to_c_string(user_directory, arena), 1);
    return user_directory;
}
