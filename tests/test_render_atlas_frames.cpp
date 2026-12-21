#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <CoreText/CoreText.h>
#include <cstdio>
#include <math.h>

#include "base/string.h"
#include "render/glyph_atlas.h"
#include "test.h"
#include "text/utf8.h"

constexpr uint32_t STYLE_COUNT = (uint32_t)FontStyle::Count;

// The atlas across frames, checked against what glyph_atlas.h says and nothing else: every glyph is
// compared texel by texel with the glyph that an atlas which was asked for nothing else returns.

struct AtlasSetup {
    float font_size;
    float scale_factor;
};

static GlyphAtlas setup_atlas_create(AtlasSetup setup) {
    GlyphAtlas atlas = {};
    glyph_atlas_create(&atlas, {}, setup.font_size, setup.scale_factor, 1.0f);
    return atlas;
}

static const uint8_t *glyph_row(const GlyphAtlas *atlas, AtlasGlyph glyph, uint32_t row) {
    const AtlasTexture *texture = glyph.is_color ? &atlas->color : &atlas->coverage;
    return texture->pixels + ((uint64_t)(glyph.atlas_y + row) * texture->width + glyph.atlas_x) * texture->texel_size;
}

// Whether two glyphs, each in its own atlas, show the same image at the same place of their cells.
static bool glyph_images_are_equal(const GlyphAtlas *atlas_a, AtlasGlyph a, const GlyphAtlas *atlas_b, AtlasGlyph b) {
    if (a.width != b.width || a.height != b.height || a.offset_x != b.offset_x || a.offset_y != b.offset_y ||
        a.is_color != b.is_color || a.is_left_out != b.is_left_out) {
        return false;
    }
    uint64_t row_size = (uint64_t)a.width * (a.is_color ? 4u : 1u);
    for (uint32_t row = 0; row < a.height; row += 1) {
        if (memcmp(glyph_row(atlas_a, a, row), glyph_row(atlas_b, b, row), row_size) != 0) return false;
    }
    return true;
}

// Whether `glyph` of `atlas` is the glyph that a new atlas makes of the cluster.
static bool glyph_is_right(const GlyphAtlas *atlas, AtlasGlyph glyph, AtlasSetup setup, String text,
                           uint32_t cell_count, FontStyle style) {
    GlyphAtlas fresh = setup_atlas_create(setup);
    AtlasGlyph expected = glyph_atlas_get(&fresh, text, cell_count, style);
    bool is_right = !expected.is_left_out && glyph_images_are_equal(atlas, glyph, &fresh, expected);
    glyph_atlas_destroy(&fresh);
    return is_right;
}

// Text number `index` of a family of 16-byte texts that hash_bytes gives one hash: the bytes it
// multiplies by are those that make the factor zero, so the other eight do not count. Such bytes
// are not UTF-8, which the atlas draws as U+FFFD, and the texts differ in the letters between them.
static String colliding_text(uint32_t index, uint8_t *bytes) {
    static const uint8_t ZERO_FACTOR_BYTES[8] = {0xD1, 0x7E, 0x03, 0xE7, 0xDB, 0x28, 0xB4, 0xA0};
    static const char *const LETTERS[] = {"AAAAAAAA", "WWWW....", "....WWWW", "||||____",
                                          "____||||", "#######.", "o.o.o.o."};
    memcpy(bytes, ZERO_FACTOR_BYTES, 4);
    memcpy(bytes + 4, LETTERS[index], 4);
    memcpy(bytes + 8, ZERO_FACTOR_BYTES + 4, 4);
    memcpy(bytes + 12, LETTERS[index] + 4, 4);
    return {bytes, 16};
}
constexpr uint32_t COLLIDING_TEXT_COUNT = 7;

static void test_clusters_with_one_key() {
    AtlasSetup setup = {40.0f, 2.0f};
    GlyphAtlas atlas = setup_atlas_create(setup);
    uint8_t bytes[COLLIDING_TEXT_COUNT][16];
    String texts[COLLIDING_TEXT_COUNT];
    for (uint32_t index = 0; index < COLLIDING_TEXT_COUNT; index += 1) {
        texts[index] = colliding_text(index, bytes[index]);
        // Should hash_bytes change, this test needs other texts.
        CHECK(hash_bytes(texts[index].data, 16) == hash_bytes(texts[0].data, 16));
        CHECK(index == 0 || !string_equals(texts[index], texts[0]));
    }

    // A cluster never gets the glyph of another one, whatever their keys.
    AtlasGlyph glyphs[COLLIDING_TEXT_COUNT];
    uint32_t held_count = 0;
    for (uint32_t index = 0; index < COLLIDING_TEXT_COUNT; index += 1) {
        glyphs[index] = glyph_atlas_get(&atlas, texts[index], 2, FontStyle::Regular);
        if (glyphs[index].is_left_out) {
            CHECK(glyphs[index].width == 0 && atlas.is_full);
            continue;
        }
        held_count += 1;
        CHECK(glyphs[index].width > 0 &&
              glyph_is_right(&atlas, glyphs[index], setup, texts[index], 2, FontStyle::Regular));
        for (uint32_t other = 0; other < index; other += 1) {
            CHECK(glyphs[other].is_left_out || !glyph_images_are_equal(&atlas, glyphs[index], &atlas, glyphs[other]));
        }
    }
    // The first ones are held, as many as may share a key; the others do not fit.
    CHECK(held_count == GLYPH_ATLAS_SAME_KEY_LIMIT && COLLIDING_TEXT_COUNT > GLYPH_ATLAS_SAME_KEY_LIMIT);
    for (uint32_t index = 0; index < COLLIDING_TEXT_COUNT; index += 1) {
        CHECK(glyphs[index].is_left_out == (index >= GLYPH_ATLAS_SAME_KEY_LIMIT));
    }
    CHECK(atlas.glyph_count == held_count && atlas.used_glyph_count == held_count &&
          atlas.made_glyph_count == held_count);

    // The same clusters again, in this frame and the next: the same glyphs, and nothing is made.
    for (uint32_t frame = 0; frame < 2; frame += 1) {
        if (frame == 1) glyph_atlas_begin_frame(&atlas, UINT64_MAX);
        for (uint32_t index = COLLIDING_TEXT_COUNT; index > 0; index -= 1) {
            AtlasGlyph glyph = glyph_atlas_get(&atlas, texts[index - 1], 2, FontStyle::Regular);
            CHECK(memcmp(&glyph, &glyphs[index - 1], sizeof(AtlasGlyph)) == 0);
        }
        CHECK(atlas.glyph_count == held_count && atlas.used_glyph_count == held_count);
        CHECK(atlas.made_glyph_count == (frame == 0 ? held_count : 0u));
        // Everything held is used, so a discard would not help and the frame is not repeated.
        CHECK(atlas.is_full == (held_count < COLLIDING_TEXT_COUNT) && !glyph_atlas_needs_another_frame(&atlas));
    }

    // The same bytes in another style or cell count are other clusters with other keys.
    AtlasGlyph bold = glyph_atlas_get(&atlas, texts[0], 2, FontStyle::Bold);
    AtlasGlyph narrow = glyph_atlas_get(&atlas, texts[0], 1, FontStyle::Regular);
    CHECK(glyph_is_right(&atlas, bold, setup, texts[0], 2, FontStyle::Bold));
    CHECK(glyph_is_right(&atlas, narrow, setup, texts[0], 1, FontStyle::Regular));
    CHECK(atlas.glyph_count == held_count + 2);

    // A frame that asks for a cluster that was left out and not for all the others is worth
    // repeating: after the discard the cluster is held.
    glyph_atlas_begin_frame(&atlas, UINT64_MAX);
    AtlasGlyph last = glyph_atlas_get(&atlas, texts[COLLIDING_TEXT_COUNT - 1], 2, FontStyle::Regular);
    CHECK(last.is_left_out && atlas.is_full && glyph_atlas_needs_another_frame(&atlas));
    glyph_atlas_begin_frame(&atlas, UINT64_MAX);
    CHECK(atlas.glyph_count == 0);
    last = glyph_atlas_get(&atlas, texts[COLLIDING_TEXT_COUNT - 1], 2, FontStyle::Regular);
    CHECK(glyph_is_right(&atlas, last, setup, texts[COLLIDING_TEXT_COUNT - 1], 2, FontStyle::Regular));
    CHECK(!atlas.is_full && !glyph_atlas_needs_another_frame(&atlas));
    glyph_atlas_destroy(&atlas);
}

static uint32_t random_below(uint64_t *state, uint32_t limit) {
    return (uint32_t)(random_next(state) % limit);
}

// A value that the glyphs of two atlases share exactly when glyph_images_are_equal.
static uint64_t glyph_image_value(const GlyphAtlas *atlas, AtlasGlyph glyph) {
    uint64_t value = hash_uint64((uint64_t)glyph.width << 48 | (uint64_t)glyph.height << 32 |
                                 (uint64_t)(uint16_t)glyph.offset_x << 16 | (uint16_t)glyph.offset_y);
    value = hash_uint64(value + (glyph.is_color ? 1u : 0u) + (glyph.is_left_out ? 2u : 0u));
    uint64_t row_size = (uint64_t)glyph.width * (glyph.is_color ? 4u : 1u);
    for (uint32_t row = 0; row < glyph.height; row += 1) {
        value = hash_uint64(value + hash_bytes(glyph_row(atlas, glyph, row), row_size));
    }
    return value;
}

// The texture a renderer keeps, updated exactly as the comment of AtlasTexture tells a renderer to.
struct RendererCopy {
    uint8_t *pixels;
    uint64_t reserved_size;
    uint32_t height;   // 0: no texture yet
};

static RendererCopy renderer_copy_create(const AtlasTexture *texture) {
    RendererCopy copy = {};
    copy.reserved_size = (uint64_t)texture->width * texture->height_limit * texture->texel_size;
    copy.pixels = memory_reserve(copy.reserved_size);
    return copy;
}

static void renderer_copy_destroy(RendererCopy *copy) {
    memory_release(copy->pixels, copy->reserved_size);
    *copy = {};
}

static void renderer_copy_update(RendererCopy *copy, AtlasTexture *texture) {
    uint64_t row_size = (uint64_t)texture->width * texture->texel_size;
    if (copy->height != texture->height) {
        // A new texture of the new height, filled with everything.
        memory_discard(copy->pixels, copy->reserved_size);
        memcpy(copy->pixels, texture->pixels, row_size * texture->height);
        copy->height = texture->height;
    } else {
        for (uint32_t row = texture->changed_start_y; row < texture->changed_end_y; row += 1) {
            uint64_t offset = row * row_size + (uint64_t)texture->changed_start_x * texture->texel_size;
            memcpy(copy->pixels + offset, texture->pixels + offset,
                   (uint64_t)(texture->changed_end_x - texture->changed_start_x) * texture->texel_size);
        }
    }
    texture->changed_start_x = 0;
    texture->changed_start_y = 0;
    texture->changed_end_x = 0;
    texture->changed_end_y = 0;
}

static bool renderer_copy_is_current(const RendererCopy *copy, const AtlasTexture *texture) {
    return copy->height == texture->height &&
           memcmp(copy->pixels, texture->pixels, (uint64_t)texture->width * texture->texel_size * texture->height) == 0;
}

// What the comment of AtlasTexture says of its members, whatever has happened to the texture.
static bool texture_is_consistent(const AtlasTexture *texture) {
    bool has_height = false;
    for (uint32_t height = GLYPH_ATLAS_HEIGHT_MINIMUM; height <= texture->height_limit; height *= 2) {
        has_height = has_height || texture->height == height;
    }
    return has_height && texture->shelf_x <= texture->width &&
           texture->shelf_y + texture->shelf_height <= texture->height &&
           texture->changed_start_x <= texture->changed_end_x && texture->changed_end_x <= texture->width &&
           texture->changed_start_y <= texture->changed_end_y && texture->changed_end_y <= texture->height &&
           (texture->changed_start_x == texture->changed_end_x) ==
               (texture->changed_start_y == texture->changed_end_y) &&
           (texture->discarded_height == 0 ||
            (texture->discarded_height > texture->height && texture->discarded_height <= texture->height_limit));
}

static uint64_t texture_count_ink_bytes(const AtlasTexture *texture, uint32_t start_x, uint32_t start_y, uint32_t end_x,
                                        uint32_t end_y) {
    uint64_t count = 0;
    for (uint32_t row = start_y; row < end_y; row += 1) {
        const uint8_t *bytes = texture->pixels + ((uint64_t)row * texture->width + start_x) * texture->texel_size;
        uint64_t size = (uint64_t)(end_x - start_x) * texture->texel_size;
        uint64_t offset = 0;
        while (offset < size) {
            // Most of a texture is empty: eight bytes at a time there.
            uint64_t eight_bytes = 0;
            if (offset + 8 <= size) memcpy(&eight_bytes, bytes + offset, 8);
            if (offset + 8 <= size && eight_bytes == 0) {
                offset += 8;
            } else {
                count += bytes[offset] != 0 ? 1u : 0u;
                offset += 1;
            }
        }
    }
    return count;
}

// The clusters of the randomized tests: printable ASCII and Latin-1 in four styles, in one cell and
// in two, and emoji.
constexpr uint32_t UNIVERSE_LETTER_COUNT = 94;
constexpr uint32_t UNIVERSE_TEXT_COUNT = 2 * UNIVERSE_LETTER_COUNT * STYLE_COUNT * 2;
constexpr uint32_t UNIVERSE_EMOJI_COUNT = 48;
constexpr uint32_t UNIVERSE_COUNT = UNIVERSE_TEXT_COUNT + UNIVERSE_EMOJI_COUNT;

struct UniverseCluster {
    uint8_t bytes[4];
    uint32_t size;
    uint32_t cell_count;
    FontStyle style;
};

static UniverseCluster universe_cluster(uint32_t index) {
    UniverseCluster cluster = {};
    if (index < UNIVERSE_TEXT_COUNT) {
        uint32_t letter = index % (2 * UNIVERSE_LETTER_COUNT);
        cluster.size = utf8_encode(letter < UNIVERSE_LETTER_COUNT ? '!' + letter : 0xA1 + letter - UNIVERSE_LETTER_COUNT,
                                   cluster.bytes, sizeof(cluster.bytes));
        cluster.style = (FontStyle)(index / (2 * UNIVERSE_LETTER_COUNT) % STYLE_COUNT);
        cluster.cell_count = 1 + index / (2 * UNIVERSE_LETTER_COUNT * STYLE_COUNT);
    } else {
        cluster.size = utf8_encode(0x1F600 + (index - UNIVERSE_TEXT_COUNT), cluster.bytes, sizeof(cluster.bytes));
        cluster.cell_count = 2;
    }
    return cluster;
}

static AtlasGlyph universe_get(GlyphAtlas *atlas, uint32_t index) {
    UniverseCluster cluster = universe_cluster(index);
    return glyph_atlas_get(atlas, {cluster.bytes, cluster.size}, cluster.cell_count, cluster.style);
}

struct HeldGlyph {
    AtlasGlyph glyph;
    bool is_held;
};

// Frames of random content at the largest font, where a few emoji fill the color texture and a
// few hundred letters the coverage texture, so that both grow, fill up and are discarded again and
// again while a renderer copies them at moments of its own. Checked after every request:
// the glyph is the right one or is left out with is_full set; it overlaps no glyph held; a discard
// happens exactly when the header says. Checked after every copy: the renderer's texture is the
// atlas texture.
static void test_random_frames_with_renderer() {
    AtlasSetup setup = {FONT_SIZE_MAXIMUM, GLYPH_ATLAS_SCALE_FACTOR_MAXIMUM};
    uint32_t round_count = 30;
    static uint64_t right_values[UNIVERSE_COUNT];
    static bool has_right_value[UNIVERSE_COUNT];
    static HeldGlyph held[UNIVERSE_COUNT];
    uint32_t discard_count = 0;
    uint32_t left_out_count = 0;
    uint32_t coverage_growth_count = 0;
    uint32_t coverage_left_out_count = 0;
    for (uint64_t seed = 1; seed <= 3; seed += 1) {
        uint64_t state = seed * 7919;
        // A renderer that copies often, one that copies seldom, and one that hardly ever does.
        uint32_t copy_interval = seed == 1 ? 3 : (seed == 2 ? 25 : 150);
        GlyphAtlas atlas = setup_atlas_create(setup);
        RendererCopy coverage = renderer_copy_create(&atlas.coverage);
        RendererCopy color = renderer_copy_create(&atlas.color);
        memset(held, 0, sizeof(held));
        uint32_t held_count = 0;
        bool was_full = false;
        uint32_t previous_used_count = 0;
        uint32_t mismatch_count = 0;
        for (uint32_t round = 0; round < round_count; round += 1) {
            bool is_discard_expected = was_full && previous_used_count < held_count;
            uint32_t coverage_height = atlas.coverage.height;
            glyph_atlas_begin_frame(&atlas, UINT64_MAX);
            if (is_discard_expected) {
                memset(held, 0, sizeof(held));
                held_count = 0;
                discard_count += 1;
                if (atlas.coverage.height != GLYPH_ATLAS_HEIGHT_MINIMUM ||
                    atlas.color.height != GLYPH_ATLAS_HEIGHT_MINIMUM ||
                    texture_count_ink_bytes(&atlas.coverage, 0, 0, atlas.coverage.width, coverage_height) != 0) {
                    mismatch_count += 1;
                }
            }
            if (atlas.glyph_count != held_count || atlas.is_full || atlas.used_glyph_count != 0) mismatch_count += 1;
            if (!texture_is_consistent(&atlas.coverage) || !texture_is_consistent(&atlas.color)) mismatch_count += 1;

            // Mostly letters from a window that moves, so that content repeats and goes out of use.
            // The third seed asks for few emoji and many letters, so that the coverage texture fills up.
            bool is_filling_coverage = seed == 3;
            uint32_t request_count =
                1 + random_below(&state, is_filling_coverage || random_below(&state, 4) == 0 ? 400 : 60);
            uint32_t window_start = random_below(&state, UNIVERSE_TEXT_COUNT);
            uint32_t window_size = is_filling_coverage ? UNIVERSE_TEXT_COUNT : 300;
            uint32_t emoji_start = random_below(&state, UNIVERSE_EMOJI_COUNT);
            uint32_t emoji_share = is_filling_coverage ? 400 : (random_below(&state, 3) == 0 ? 3 : 30);
            bool is_full = false;
            uint32_t used_count = 0;
            static uint32_t last_used_rounds[UNIVERSE_COUNT];
            if (round == 0) memset(last_used_rounds, 0, sizeof(last_used_rounds));
            for (uint32_t request = 0; request < request_count; request += 1) {
                uint32_t index =
                    random_below(&state, emoji_share) == 0
                        ? UNIVERSE_TEXT_COUNT + (emoji_start + random_below(&state, 12)) % UNIVERSE_EMOJI_COUNT
                        : (window_start + random_below(&state, window_size)) % UNIVERSE_TEXT_COUNT;
                if (!has_right_value[index]) {
                    GlyphAtlas fresh = setup_atlas_create(setup);
                    AtlasGlyph right = universe_get(&fresh, index);
                    right_values[index] = glyph_image_value(&fresh, right);
                    has_right_value[index] = true;
                    if (right.is_left_out) mismatch_count += 1;
                    glyph_atlas_destroy(&fresh);
                }
                uint32_t texture_height_before = atlas.coverage.height;
                AtlasGlyph glyph = universe_get(&atlas, index);
                if (atlas.coverage.height > texture_height_before) coverage_growth_count += 1;
                if (!held[index].is_held) {
                    // New: it must not lie on any glyph the atlas holds.
                    for (uint32_t other = 0; other < UNIVERSE_COUNT && glyph.width > 0; other += 1) {
                        AtlasGlyph other_glyph = held[other].glyph;
                        if (!held[other].is_held || other_glyph.width == 0 || other_glyph.is_color != glyph.is_color)
                            continue;
                        bool is_apart = glyph.atlas_x >= other_glyph.atlas_x + other_glyph.width ||
                                        other_glyph.atlas_x >= glyph.atlas_x + glyph.width ||
                                        glyph.atlas_y >= other_glyph.atlas_y + other_glyph.height ||
                                        other_glyph.atlas_y >= glyph.atlas_y + glyph.height;
                        if (!is_apart) mismatch_count += 1;
                    }
                    held[index] = {glyph, true};
                    held_count += 1;
                    // The image of a new glyph is compared here, the images of all held glyphs every few rounds.
                    if (!glyph.is_left_out && glyph_image_value(&atlas, glyph) != right_values[index])
                        mismatch_count += 1;
                } else if (memcmp(&held[index].glyph, &glyph, sizeof(AtlasGlyph)) != 0) {
                    mismatch_count += 1;
                }
                if (glyph.is_left_out) {
                    is_full = true;
                    left_out_count += 1;
                    if (index < UNIVERSE_TEXT_COUNT) coverage_left_out_count += 1;
                    if (glyph.width != 0) mismatch_count += 1;
                }
                if (last_used_rounds[index] != round + 1) {
                    last_used_rounds[index] = round + 1;
                    used_count += 1;
                }
                if (atlas.is_full != is_full || atlas.glyph_count != held_count ||
                    atlas.used_glyph_count != used_count || atlas.is_frame_incomplete) {
                    mismatch_count += 1;
                }
                if (random_below(&state, copy_interval * 20) == 0) {
                    renderer_copy_update(&coverage, &atlas.coverage);
                    if (!renderer_copy_is_current(&coverage, &atlas.coverage)) mismatch_count += 1;
                }
                if (random_below(&state, copy_interval * 20) == 0) {
                    renderer_copy_update(&color, &atlas.color);
                    if (!renderer_copy_is_current(&color, &atlas.color)) mismatch_count += 1;
                }
            }
            if (glyph_atlas_needs_another_frame(&atlas) != (is_full && used_count < held_count)) mismatch_count += 1;
            if (!texture_is_consistent(&atlas.coverage) || !texture_is_consistent(&atlas.color)) mismatch_count += 1;
            was_full = is_full;
            previous_used_count = used_count;

            // Every glyph held still shows what it showed, and no texel outside the glyphs has ink.
            if (round % 8 == 7 || round + 1 == round_count) {
                uint64_t glyph_ink_bytes[2] = {};
                for (uint32_t index = 0; index < UNIVERSE_COUNT; index += 1) {
                    AtlasGlyph glyph = held[index].glyph;
                    if (!held[index].is_held || glyph.width == 0) continue;
                    if (glyph_image_value(&atlas, glyph) != right_values[index]) mismatch_count += 1;
                    glyph_ink_bytes[glyph.is_color ? 1 : 0] += texture_count_ink_bytes(
                        glyph.is_color ? &atlas.color : &atlas.coverage, glyph.atlas_x, glyph.atlas_y,
                        (uint32_t)glyph.atlas_x + glyph.width, (uint32_t)glyph.atlas_y + glyph.height);
                }
                if (texture_count_ink_bytes(&atlas.coverage, 0, 0, atlas.coverage.width, atlas.coverage.height) !=
                        glyph_ink_bytes[0] ||
                    texture_count_ink_bytes(&atlas.color, 0, 0, atlas.color.width, atlas.color.height) !=
                        glyph_ink_bytes[1]) {
                    mismatch_count += 1;
                }
            }
            if (random_below(&state, copy_interval) == 0) {
                renderer_copy_update(&coverage, &atlas.coverage);
                if (!renderer_copy_is_current(&coverage, &atlas.coverage)) mismatch_count += 1;
            }
            if (random_below(&state, copy_interval) == 0) {
                renderer_copy_update(&color, &atlas.color);
                if (!renderer_copy_is_current(&color, &atlas.color)) mismatch_count += 1;
            }
            if (mismatch_count != 0) {
                printf("test_random_frames_with_renderer: seed %llu round %u\n", (unsigned long long)seed, round);
                break;
            }
        }
        CHECK(mismatch_count == 0);
        renderer_copy_update(&coverage, &atlas.coverage);
        renderer_copy_update(&color, &atlas.color);
        CHECK(renderer_copy_is_current(&coverage, &atlas.coverage) && renderer_copy_is_current(&color, &atlas.color));
        renderer_copy_destroy(&coverage);
        renderer_copy_destroy(&color);
        glyph_atlas_destroy(&atlas);
    }
    printf(
        "test_random_frames_with_renderer: %u discards, %u glyphs left out, %u of them letters, the coverage texture "
        "grew %u times\n",
        discard_count, left_out_count, coverage_left_out_count, coverage_growth_count);
    CHECK(discard_count >= 5 && left_out_count >= 50 && coverage_left_out_count >= 20 && coverage_growth_count >= 20);
}

struct ContentCluster {
    uint8_t bytes[8];
    uint32_t size;
    uint32_t cell_count;
    FontStyle style;
};

static ContentCluster content_cluster(uint32_t code_point, uint32_t cell_count, FontStyle style) {
    ContentCluster cluster = {};
    cluster.size = utf8_encode(code_point, cluster.bytes, sizeof(cluster.bytes));
    cluster.cell_count = cell_count;
    cluster.style = style;
    return cluster;
}

static AtlasGlyph content_get(GlyphAtlas *atlas, const ContentCluster *cluster) {
    return glyph_atlas_get(atlas, {cluster->bytes, cluster->size}, cluster->cell_count, cluster->style);
}

// Makes the next glyph_atlas_begin_frame discard, the way the header says it comes about: a frame
// that is full and does not ask for everything the atlas holds. One cluster more than may share a
// key fills an atlas of any size.
static void atlas_provoke_discard(GlyphAtlas *atlas) {
    uint8_t bytes[16];
    for (uint32_t index = 0; index < GLYPH_ATLAS_SAME_KEY_LIMIT; index += 1) {
        glyph_atlas_get(atlas, colliding_text(index, bytes), 1, FontStyle::Regular);
    }
    glyph_atlas_begin_frame(atlas, UINT64_MAX);
    AtlasGlyph glyph = glyph_atlas_get(atlas, colliding_text(GLYPH_ATLAS_SAME_KEY_LIMIT, bytes), 1, FontStyle::Regular);
    CHECK(glyph.is_left_out && atlas->is_full && glyph_atlas_needs_another_frame(atlas));
}

// Discards of textures that have not grown, seen by a renderer that copied before, between and after.
static void test_discard_of_small_textures() {
    for (uint32_t copy_moments = 0; copy_moments < 8; copy_moments += 1) {
        GlyphAtlas atlas = setup_atlas_create({13.0f, 2.0f});
        RendererCopy coverage = renderer_copy_create(&atlas.coverage);
        RendererCopy color = renderer_copy_create(&atlas.color);
        for (uint32_t round = 0; round < 3; round += 1) {
            for (uint32_t index = 0; index < 40 + round * 30; index += 1) {
                ContentCluster letter = content_cluster(0x100 + round * 100 + index, 1, FontStyle::Regular);
                ContentCluster emoji = content_cluster(0x1F600 + round * 40 + index, 2, FontStyle::Regular);
                content_get(&atlas, &letter);
                if (index % 3 == 0) content_get(&atlas, &emoji);
            }
            if ((copy_moments >> round & 1) != 0) {
                renderer_copy_update(&coverage, &atlas.coverage);
                renderer_copy_update(&color, &atlas.color);
                CHECK(renderer_copy_is_current(&coverage, &atlas.coverage) &&
                      renderer_copy_is_current(&color, &atlas.color));
            }
            uint32_t used_height = atlas.coverage.shelf_y + atlas.coverage.shelf_height;
            uint32_t used_width = atlas.coverage.shelf_x;
            CHECK(used_height > 0 && used_height < GLYPH_ATLAS_HEIGHT_MINIMUM && atlas.coverage.shelf_y == 0);
            atlas_provoke_discard(&atlas);
            used_width = maximum(used_width, atlas.coverage.shelf_x);
            bool was_changed = atlas.coverage.changed_start_x != atlas.coverage.changed_end_x;
            uint32_t changed_end_x = atlas.coverage.changed_end_x;
            glyph_atlas_begin_frame(&atlas, UINT64_MAX);
            CHECK(atlas.glyph_count == 0 && atlas.coverage.height == GLYPH_ATLAS_HEIGHT_MINIMUM);
            CHECK(texture_is_consistent(&atlas.coverage) && texture_is_consistent(&atlas.color));
            // No rows but those the texture keeps held glyphs.
            CHECK(atlas.coverage.discarded_height == 0 && atlas.color.discarded_height == 0);
            // The texels that held glyphs have changed; no more than those and what had changed before.
            CHECK(atlas.coverage.changed_start_x == 0 && atlas.coverage.changed_start_y == 0);
            CHECK(atlas.coverage.changed_end_x >= used_width &&
                  atlas.coverage.changed_end_x <= maximum(used_width, was_changed ? changed_end_x : 0u));
            CHECK(atlas.coverage.changed_end_y >= used_height &&
                  atlas.coverage.changed_end_y <= GLYPH_ATLAS_HEIGHT_MINIMUM);
        }
        ContentCluster letter = content_cluster('A', 1, FontStyle::Regular);
        CHECK(content_get(&atlas, &letter).width > 0);
        renderer_copy_update(&coverage, &atlas.coverage);
        renderer_copy_update(&color, &atlas.color);
        CHECK(renderer_copy_is_current(&coverage, &atlas.coverage) && renderer_copy_is_current(&color, &atlas.color));
        renderer_copy_destroy(&coverage);
        renderer_copy_destroy(&color);
        glyph_atlas_destroy(&atlas);
    }
}

// What a caller does with a screen that does not change: it draws `content` frame after frame while
// the atlas says that another frame would show more. Returns the frames drawn, `frame_limit` + 1
// when that was not enough; `glyphs` receives the glyphs of the last frame.
static uint32_t content_draw_until_done(GlyphAtlas *atlas, const ContentCluster *content, uint32_t count,
                                        uint64_t budget, uint32_t frame_limit, AtlasGlyph *glyphs) {
    for (uint32_t frame = 1; frame <= frame_limit; frame += 1) {
        glyph_atlas_begin_frame(atlas, budget);
        uint32_t glyph_count = atlas->glyph_count;
        for (uint32_t index = 0; index < count; index += 1) glyphs[index] = content_get(atlas, &content[index]);
        // A frame that is worth repeating got further than the one before, or follows a discard.
        if (!glyph_atlas_needs_another_frame(atlas)) return frame;
        CHECK(atlas->glyph_count > glyph_count || (atlas->is_full && atlas->used_glyph_count < atlas->glyph_count));
    }
    return frame_limit + 1;
}

static void test_repeated_frames_converge() {
    // Without time every frame makes one glyph: as many frames as the content has new clusters.
    {
        constexpr uint32_t COUNT = 240;
        AtlasSetup setup = {13.0f, 2.0f};
        GlyphAtlas atlas = setup_atlas_create(setup);
        GlyphAtlas reference = setup_atlas_create(setup);
        static ContentCluster content[COUNT];
        static AtlasGlyph glyphs[COUNT];
        for (uint32_t index = 0; index < COUNT; index += 1) {
            uint32_t kind = index % 6;
            content[index] =
                kind == 0   ? content_cluster('!' + index / 6, 1, FontStyle::Bold)
                : kind == 1 ? content_cluster(0x391 + index / 6, 1, FontStyle::Italic)
                : kind == 2 ? content_cluster(0x4E00 + index, 2, FontStyle::Regular)
                : kind == 3 ? content_cluster(0x1F600 + index / 6, 2, FontStyle::Regular)
                : kind == 4 ? content_cluster(0x2000 + index / 6 % 11, 1 + index / 66 % 2, (FontStyle)(index / 132))
                            : content_cluster('!' + index / 6, 2, FontStyle::BoldItalic);
        }
        // Glyphs of other content, which the frames below do not ask for.
        for (uint32_t index = 0; index < 50; index += 1) {
            ContentCluster stale = content_cluster(0x5E00 + index, 2, FontStyle::Bold);
            content_get(&atlas, &stale);
        }
        uint32_t distinct_count = 0;
        for (uint32_t index = 0; index < COUNT; index += 1) {
            uint32_t glyph_count = reference.glyph_count;
            content_get(&reference, &content[index]);
            distinct_count += reference.glyph_count - glyph_count;
        }
        CHECK(distinct_count > 200);
        uint32_t frame_count = content_draw_until_done(&atlas, content, COUNT, 0, COUNT, glyphs);
        CHECK(frame_count == distinct_count);
        CHECK(atlas.made_glyph_count == 1 && atlas.glyph_count == distinct_count + 50 && !atlas.is_full &&
              !atlas.is_frame_incomplete);
        uint32_t wrong_count = 0;
        for (uint32_t index = 0; index < COUNT; index += 1) {
            if (!glyph_images_are_equal(&atlas, glyphs[index], &reference, content_get(&reference, &content[index]))) {
                wrong_count += 1;
            }
        }
        CHECK(wrong_count == 0);
        // Once more: one frame, nothing made.
        CHECK(content_draw_until_done(&atlas, content, COUNT, 0, COUNT, glyphs) == 1 && atlas.made_glyph_count == 0);
        glyph_atlas_destroy(&atlas);
        glyph_atlas_destroy(&reference);
    }

    // More emoji than the color texture holds, with and without time, in an atlas that holds other
    // glyphs: what fits is drawn, the rest is left out, and the repeating ends.
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        constexpr uint32_t COUNT = 30;
        uint64_t budget = pass == 0 ? 0 : UINT64_MAX;
        AtlasSetup setup = {FONT_SIZE_MAXIMUM, GLYPH_ATLAS_SCALE_FACTOR_MAXIMUM};
        GlyphAtlas atlas = setup_atlas_create(setup);
        ContentCluster content[COUNT];
        AtlasGlyph glyphs[COUNT];
        for (uint32_t index = 0; index < COUNT; index += 1) content[index] = content_cluster(0x1F600 + index, 2, {});
        for (uint32_t index = 0; index < 5; index += 1) {
            ContentCluster stale = content_cluster(index < 3 ? 0x1F680 + index : 'a' + index, 2, FontStyle::Regular);
            CHECK(content_get(&atlas, &stale).width > 0);
        }
        uint32_t frame_count = content_draw_until_done(&atlas, content, COUNT, budget, 3 * COUNT, glyphs);
        CHECK(frame_count <= (pass == 0 ? 2 * COUNT + 1 : 3u));
        CHECK(atlas.is_full && !atlas.is_frame_incomplete && atlas.glyph_count == COUNT &&
              atlas.used_glyph_count == COUNT);
        uint32_t ink_count = 0;
        for (uint32_t index = 0; index < COUNT; index += 1) {
            if (glyphs[index].is_left_out) {
                CHECK(glyphs[index].width == 0);
                continue;
            }
            // What fits is the first of the content, not what happened to be made first.
            CHECK(ink_count == index);
            ink_count += 1;
            CHECK(glyph_is_right(&atlas, glyphs[index], setup, {content[index].bytes, content[index].size}, 2, {}));
        }
        uint32_t fitting_count = (GLYPH_ATLAS_COLOR_WIDTH / (2 * (uint32_t)atlas.cell_width + 2)) *
                                 (GLYPH_ATLAS_COLOR_HEIGHT_LIMIT / (uint32_t)atlas.cell_height);
        CHECK(ink_count >= fitting_count && ink_count < COUNT);
        // The same frames again change nothing and rasterize nothing.
        CHECK(content_draw_until_done(&atlas, content, COUNT, budget, 3 * COUNT, glyphs) == 1 &&
              atlas.made_glyph_count == 0);

        // The end of the content alone fits, so its frames end with everything drawn.
        uint32_t tail_count = minimum(fitting_count, COUNT - ink_count + 2);
        const ContentCluster *tail = content + COUNT - tail_count;
        frame_count = content_draw_until_done(&atlas, tail, tail_count, budget, 3 * COUNT, glyphs);
        CHECK(frame_count <= (pass == 0 ? tail_count + 1 : 2u) && frame_count >= 2);
        CHECK(!atlas.is_full && atlas.glyph_count == tail_count);
        for (uint32_t index = 0; index < tail_count; index += 1) {
            CHECK(glyph_is_right(&atlas, glyphs[index], setup, {tail[index].bytes, tail[index].size}, 2, {}));
        }
        glyph_atlas_destroy(&atlas);
    }
}

// More distinct clusters than `clusters` holds, in frames with a budget of time.
static void test_cluster_limit_with_budget() {
    constexpr uint32_t COUNT = GLYPH_ATLAS_CLUSTER_LIMIT + 300;
    GlyphAtlas atlas = setup_atlas_create({FONT_SIZE_MINIMUM, 1.0f});
    for (uint32_t index = 0; index < 20; index += 1) {
        ContentCluster stale = content_cluster(0x4E00 + index, 2, FontStyle::Regular);
        content_get(&atlas, &stale);
    }
    // Private use characters in two cells and in the four styles: no font has them, so each is
    // the picture of a missing glyph or nothing, and cheap either way.
    uint32_t frame_count = 0;
    uint32_t left_out_count = 0;
    uint32_t discard_count = 0;
    bool is_done = false;
    uint64_t start = time_now_nanoseconds();
    // A frame whose budget is used up before it reaches its first new cluster makes that one glyph
    // and no other, which is right and would take 65536 frames here. So the budget is some
    // milliseconds more than a slow build needs to ask for everything, measured by a first frame
    // without any budget.
    uint64_t budget = 0;
    while (!is_done && frame_count < 4000) {
        uint32_t glyph_count = atlas.glyph_count;
        uint64_t frame_start = time_now_nanoseconds();
        glyph_atlas_begin_frame(&atlas, budget);
        if (atlas.glyph_count < glyph_count) discard_count += 1;
        glyph_count = atlas.glyph_count;
        frame_count += 1;
        left_out_count = 0;
        for (uint32_t index = 0; index < COUNT; index += 1) {
            ContentCluster cluster =
                content_cluster(0xF0000 + index / STYLE_COUNT, 2, (FontStyle)(index % STYLE_COUNT));
            if (content_get(&atlas, &cluster).is_left_out) left_out_count += 1;
        }
        is_done = !glyph_atlas_needs_another_frame(&atlas);
        CHECK(is_done || atlas.glyph_count > glyph_count || atlas.used_glyph_count < atlas.glyph_count);
        if (budget == 0) {
            CHECK(atlas.made_glyph_count == 1 && atlas.is_frame_incomplete);
            budget = 4 * (time_now_nanoseconds() - frame_start) + 20000000;
        }
    }
    printf(
        "measure: %u distinct clusters asked for with a budget of %.0f ms were complete after %u frames and %.2f s\n",
        COUNT, (double)budget / 1.0e6, frame_count, (double)(time_now_nanoseconds() - start) / 1.0e9);
    // The glyphs of the other content were discarded once, to make room; then everything the
    // atlas holds is in use, the rest can never fit, and the frames end.
    CHECK(is_done && discard_count == 1 && left_out_count == COUNT - GLYPH_ATLAS_CLUSTER_LIMIT);
    CHECK(atlas.is_full && !atlas.is_frame_incomplete && atlas.clusters.count == GLYPH_ATLAS_CLUSTER_LIMIT &&
          atlas.used_glyph_count == atlas.glyph_count);
    glyph_atlas_destroy(&atlas);
}

// A frame stops making glyphs when it is older than its budget, and not before.
static void test_budget_is_kept() {
    constexpr uint64_t BUDGET = 3000000;
    constexpr uint32_t COUNT = 1500;
    GlyphAtlas atlas = setup_atlas_create({13.0f, 2.0f});
    uint32_t frame_count = 0;
    uint32_t early_stop_count = 0;
    uint32_t late_glyph_count = 0;
    bool is_done = false;
    while (!is_done && frame_count < COUNT) {
        glyph_atlas_begin_frame(&atlas, BUDGET);
        frame_count += 1;
        for (uint32_t index = 0; index < COUNT; index += 1) {
            ContentCluster cluster = content_cluster(0x6000 + index, 2, FontStyle::Regular);
            uint32_t made_glyph_count = atlas.made_glyph_count;
            bool was_incomplete = atlas.is_frame_incomplete;
            uint64_t age_before = time_now_nanoseconds() - atlas.frame_start_nanoseconds;
            AtlasGlyph glyph = content_get(&atlas, &cluster);
            uint64_t age_after = time_now_nanoseconds() - atlas.frame_start_nanoseconds;
            if (age_before >= BUDGET && made_glyph_count > 0 && atlas.made_glyph_count > made_glyph_count)
                late_glyph_count += 1;
            if (age_after < BUDGET && !was_incomplete && glyph.is_left_out) early_stop_count += 1;
        }
        is_done = !glyph_atlas_needs_another_frame(&atlas);
    }
    CHECK(is_done && atlas.glyph_count == COUNT && late_glyph_count == 0 && early_stop_count == 0);
    printf("measure: %u new CJK glyphs with a budget of 3 ms per frame were complete after %u frames\n", COUNT,
           frame_count);
    glyph_atlas_destroy(&atlas);
}

// A picture is neither bold nor italic: an emoji looks the same in every style, also in a family
// whose italic the atlas makes by slanting.
static void test_color_glyphs_have_one_style() {
    static const char *const FAMILIES[] = {"", "Menlo", "Monaco", "PT Mono", "Courier"};
    static const char *const EMOJI[] = {"\xF0\x9F\x98\x80", "\xF0\x9F\x87\xA9\xF0\x9F\x87\xAA",
                                        "1\xEF\xB8\x8F\xE2\x83\xA3", "\xE2\x9D\xA4\xEF\xB8\x8F"};
    for (uint32_t family_index = 0; family_index < sizeof(FAMILIES) / sizeof(FAMILIES[0]); family_index += 1) {
        GlyphAtlas atlas = {};
        glyph_atlas_create(&atlas, string_from_c_string(FAMILIES[family_index]), 14.0f, 2.0f, 1.0f);
        if (atlas.is_fallback_font) {
            printf("test_color_glyphs_have_one_style: the family %s is not installed and was not tested\n",
                   FAMILIES[family_index]);
            glyph_atlas_destroy(&atlas);
            continue;
        }
        for (uint32_t emoji_index = 0; emoji_index < sizeof(EMOJI) / sizeof(EMOJI[0]); emoji_index += 1) {
            String text = string_from_c_string(EMOJI[emoji_index]);
            AtlasGlyph regular = glyph_atlas_get(&atlas, text, 2, FontStyle::Regular);
            CHECK(regular.is_color && regular.width > 0);
            for (uint32_t style_index = 1; style_index < STYLE_COUNT; style_index += 1) {
                AtlasGlyph styled = glyph_atlas_get(&atlas, text, 2, (FontStyle)style_index);
                bool is_same = glyph_images_are_equal(&atlas, styled, &atlas, regular);
                CHECK(is_same);
                if (!is_same) {
                    printf("test_color_glyphs_have_one_style: family '%s', emoji %u, style %u\n",
                           FAMILIES[family_index], emoji_index, style_index);
                }
            }
        }
        // Letters do differ.
        AtlasGlyph letter = glyph_atlas_get(&atlas, string_literal("a"), 1, FontStyle::Regular);
        AtlasGlyph italic_letter = glyph_atlas_get(&atlas, string_literal("a"), 1, FontStyle::Italic);
        CHECK(!glyph_images_are_equal(&atlas, letter, &atlas, italic_letter));
        glyph_atlas_destroy(&atlas);
    }
}

// The longest run of slots in use, which is what a lookup that ends in the run may have to pass.
static uint64_t hash_index_longest_run(const HashIndex *index) {
    uint64_t longest_run = 0;
    uint64_t run = 0;
    // Twice around, for a run that passes the end of the table.
    for (uint64_t step = 0; step < index->slot_count * 2 && run < index->slot_count; step += 1) {
        run = index->stored_values[step & (index->slot_count - 1)] != 0 ? run + 1 : 0;
        longest_run = maximum(longest_run, run);
    }
    return longest_run;
}

// Clusters whose keys a hash index without a secret would all send to the same 256 of the 131072
// slots of cluster_index, where they would form one run that every lookup has to walk: found by
// trying texts, as anybody can who wants a file that is slow to show. The placement secret of the
// index (base/memory.h) spreads them. A letter with three combining marks is one Text cluster of
// one cell.
static void test_keys_cannot_be_crowded() {
    constexpr uint32_t CROWD_COUNT = 3000;
    constexpr uint32_t CROWD_TEXT_SIZE = 7;
    constexpr uint64_t CROWD_SLOT_COUNT = 256;
    Arena arena = arena_create(1 << 20);
    uint8_t *texts = arena_allocate_array<uint8_t>(&arena, CROWD_COUNT * CROWD_TEXT_SIZE);
    uint32_t count = 0;
    for (uint32_t candidate = 0; candidate < 26 * 112 * 112 * 112 && count < CROWD_COUNT; candidate += 1) {
        uint8_t *text = texts + count * CROWD_TEXT_SIZE;
        uint32_t rest = candidate;
        text[0] = (uint8_t)('a' + rest % 26);
        rest /= 26;
        for (uint32_t mark = 0; mark < 3; mark += 1) {
            utf8_encode(0x300 + rest % 112, text + 1 + mark * 2, 2);
            rest /= 112;
        }
        uint64_t text_key = hash_bytes(text, CROWD_TEXT_SIZE) ^ ((uint64_t)1 << 8 | (uint64_t)FontStyle::Regular);
        if ((hash_uint64(text_key) & (GLYPH_ATLAS_CLUSTER_LIMIT * 2 - 1)) < CROWD_SLOT_COUNT) count += 1;
    }
    CHECK(count == CROWD_COUNT);

    GlyphAtlas atlas = setup_atlas_create({6.0f, 1.0f});
    CHECK(atlas.cluster_index.slot_count == GLYPH_ATLAS_CLUSTER_LIMIT * 2);
    for (uint32_t index = 0; index < count; index += 1) {
        glyph_atlas_get(&atlas, {texts + index * CROWD_TEXT_SIZE, CROWD_TEXT_SIZE}, 1, FontStyle::Regular);
    }
    CHECK(atlas.glyph_count == count && !atlas.is_full);
    // 3000 keys spread over 131072 slots form no run of 64 but once in more than 10^80 atlases.
    uint64_t longest_run = hash_index_longest_run(&atlas.cluster_index);
    CHECK(longest_run < 64);

    uint64_t best_nanoseconds = UINT64_MAX;
    for (uint32_t frame = 0; frame < 5; frame += 1) {
        glyph_atlas_begin_frame(&atlas, UINT64_MAX);
        uint64_t start_nanoseconds = time_now_nanoseconds();
        for (uint32_t index = 0; index < count; index += 1) {
            glyph_atlas_get(&atlas, {texts + index * CROWD_TEXT_SIZE, CROWD_TEXT_SIZE}, 1, FontStyle::Regular);
        }
        best_nanoseconds = minimum(best_nanoseconds, time_now_nanoseconds() - start_nanoseconds);
        CHECK(atlas.used_glyph_count == count && atlas.made_glyph_count == 0);
    }
    printf("measure: %u held glyphs of clusters made to crowd one place of the hash index: longest run %llu slots, "
           "%.1f ns "
           "per lookup\n",
           count, (unsigned long long)longest_run, (double)best_nanoseconds / count);

    // Two atlases do not place their keys alike.
    GlyphAtlas other = setup_atlas_create({6.0f, 1.0f});
    CHECK(other.cluster_index.placement_secret != atlas.cluster_index.placement_secret);
    glyph_atlas_destroy(&other);
    glyph_atlas_destroy(&atlas);
    arena_destroy(&arena);
}

// What Core Graphics itself draws for a text: `width` by `height` texels of blue, green, red and
// alpha, the origin of the text `origin_x` pixels from the left on the baseline of the atlas, in
// black on white or white on black with the font smoothing the system is set to, or (for a color
// glyph) on nothing. Written from glyph_atlas.h and the documentation of Core Text; shares no code
// with the atlas.
enum struct OracleGround : uint8_t {
    White,
    Black,
    Nothing,
};

static void oracle_draw(const GlyphAtlas *atlas, CTFontRef font, const char *text, double origin_x, double fit_x,
                        double fit_y, OracleGround ground, uint32_t width, uint32_t height, uint8_t *texels) {
    memset(texels, 0, (uint64_t)width * height * 4);
    CGColorSpaceRef color_space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef context =
        CGBitmapContextCreate(texels, width, height, 8, (uint64_t)width * 4, color_space,
                              (uint32_t)kCGImageAlphaPremultipliedFirst | (uint32_t)kCGBitmapByteOrder32Little);
    CGColorSpaceRelease(color_space);
    CGContextSetShouldAntialias(context, true);
    CGContextSetAllowsFontSmoothing(context, true);
    CGContextSetShouldSmoothFonts(context, true);
    CGContextSetAllowsFontSubpixelPositioning(context, false);
    CGContextSetShouldSubpixelPositionFonts(context, false);
    CGContextSetAllowsFontSubpixelQuantization(context, false);
    CGContextSetShouldSubpixelQuantizeFonts(context, false);
    double text_gray = ground == OracleGround::Black ? 1.0 : 0.0;
    if (ground != OracleGround::Nothing) {
        CGContextSetRGBFillColor(context, 1.0 - text_gray, 1.0 - text_gray, 1.0 - text_gray, 1.0);
        CGContextFillRect(context, CGRectMake(0.0, 0.0, width, height));
    }
    CGContextSetRGBFillColor(context, text_gray, text_gray, text_gray, 1.0);
    CFStringRef string = CFStringCreateWithCString(kCFAllocatorDefault, text, kCFStringEncodingUTF8);
    const void *keys[] = {kCTFontAttributeName, kCTForegroundColorFromContextAttributeName};
    const void *values[] = {font, kCFBooleanTrue};
    CFDictionaryRef attributes = CFDictionaryCreate(kCFAllocatorDefault, keys, values, 2,
                                                    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFAttributedStringRef attributed_string = CFAttributedStringCreate(kCFAllocatorDefault, string, attributes);
    CTLineRef line = CTLineCreateWithAttributedString(attributed_string);
    CGContextTranslateCTM(context, origin_x, (double)height - atlas->baseline);
    CGContextScaleCTM(context, atlas->scale_factor * fit_x, atlas->scale_factor * fit_y);
    CGContextSetTextMatrix(context, CGAffineTransformIdentity);
    CGContextSetTextPosition(context, 0.0, 0.0);
    CTLineDraw(line, context);
    CFRelease(line);
    CFRelease(attributed_string);
    CFRelease(attributes);
    CFRelease(string);
    CGContextRelease(context);
}

static double oracle_advance(const GlyphAtlas *atlas, CTFontRef font, const char *text) {
    CFStringRef string = CFStringCreateWithCString(kCFAllocatorDefault, text, kCFStringEncodingUTF8);
    const void *keys[] = {kCTFontAttributeName};
    const void *values[] = {font};
    CFDictionaryRef attributes = CFDictionaryCreate(kCFAllocatorDefault, keys, values, 1,
                                                    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFAttributedStringRef attributed_string = CFAttributedStringCreate(kCFAllocatorDefault, string, attributes);
    CTLineRef line = CTLineCreateWithAttributedString(attributed_string);
    double advance = CTLineGetTypographicBounds(line, nullptr, nullptr, nullptr) * atlas->scale_factor;
    CFRelease(line);
    CFRelease(attributed_string);
    CFRelease(attributes);
    CFRelease(string);
    return advance;
}

// The texel of a glyph at a pixel of the area around its cells, which starts one cell to the left
// of them; nothing where the glyph is not.
static const uint8_t *glyph_texel(const GlyphAtlas *atlas, AtlasGlyph glyph, uint32_t x, uint32_t y) {
    static const uint8_t NOTHING[4] = {};
    int64_t column = (int64_t)x - (int64_t)atlas->cell_width - glyph.offset_x;
    int64_t row = (int64_t)y - glyph.offset_y;
    if (column < 0 || column >= glyph.width || row < 0 || row >= glyph.height) return NOTHING;
    return glyph_row(atlas, glyph, (uint32_t)row) + (uint64_t)column * (glyph.is_color ? 4 : 1);
}

// The fitting rules and the weight of glyph_atlas.h, texel by texel against Core Graphics: a
// cluster as wide as its cells stands at their left edge, a narrower one in their middle, a wider
// one is scaled to them (a color glyph uniformly), and the coverage is what Core Graphics gives
// black text on white and, at the last smoothing level, white text on black.
static void test_glyphs_against_core_graphics() {
    struct Case {
        const char *text;
        uint32_t cell_count;
        bool is_color;
    };
    static const Case CASES[] = {
        {"H", 1, false},
        {"g", 1, false},
        {"M", 1, false},
        {"@", 1, false},
        {"j", 1, false},
        {"_", 1, false},
        {"|", 1, false},
        {"a", 2, false},
        {"W", 2, false},
        {"\xC3\x84", 1, false},
        {"\xE4\xB8\xAD", 2, false},
        {"\xE4\xB8\xAD", 1, false},
        {"\xE9\xBE\x98", 2, false},
        {"\xED\x95\x9C", 2, false},
        {"\xEF\xB7\xBD", 1, false},
        {"\xEF\xB7\xBD", 2, false},
        {"\xF0\x9F\x98\x80", 2, true},
        {"\xF0\x9F\x98\x80", 1, true},
        {"\xE2\x9D\xA4\xEF\xB8\x8F", 2, true},
    };
    static const AtlasSetup SETUPS[] = {{13.0f, 2.0f}, {13.0f, 1.0f}, {11.0f, 1.5f}, {24.0f, 3.0f}};
    uint64_t atlas_weight = 0;
    uint64_t dark_weight = 0;
    uint64_t scaled_count = 0;
    uint64_t centered_count = 0;
    for (uint32_t setup_index = 0; setup_index < sizeof(SETUPS) / sizeof(SETUPS[0]); setup_index += 1) {
        GlyphAtlas atlas = setup_atlas_create(SETUPS[setup_index]);
        uint32_t cell_width = (uint32_t)atlas.cell_width;
        uint32_t height = (uint32_t)atlas.cell_height;
        uint32_t width_limit = (GLYPH_ATLAS_CELL_COUNT_LIMIT + 2) * cell_width;
        uint8_t *texels = memory_reserve((uint64_t)width_limit * height * 4);
        for (uint32_t style_index = 0; style_index < STYLE_COUNT; style_index += 1) {
            CTFontRef font = atlas.fonts[style_index];
            for (uint32_t case_index = 0; case_index < sizeof(CASES) / sizeof(CASES[0]); case_index += 1) {
                Case test_case = CASES[case_index];
                // The styles of a color glyph are its regular one, which the first pass has compared.
                if (test_case.is_color && style_index > 0) continue;
                uint32_t width = (test_case.cell_count + 2) * cell_width;
                double cells_width = test_case.cell_count * (double)cell_width;
                double advance = oracle_advance(&atlas, font, test_case.text);
                double fit = 1.0;
                double origin_x = cell_width;
                if (advance > cells_width + test_case.cell_count * 0.5) {
                    fit = cells_width / advance;
                    scaled_count += 1;
                } else {
                    origin_x += floor((cells_width - advance) / 2.0 + 0.5);
                    centered_count += origin_x > cell_width ? 1 : 0;
                }
                AtlasGlyph glyph = glyph_atlas_get(&atlas, string_from_c_string(test_case.text), test_case.cell_count,
                                                   (FontStyle)style_index);
                CHECK(glyph.width > 0 && glyph.is_color == test_case.is_color);
                oracle_draw(&atlas, font, test_case.text, origin_x, fit, test_case.is_color ? fit : 1.0,
                            test_case.is_color ? OracleGround::Nothing : OracleGround::White, width, height, texels);
                uint64_t differing_count = 0;
                uint64_t ink_count = 0;
                for (uint32_t y = 0; y < height; y += 1) {
                    for (uint32_t x = 0; x < width; x += 1) {
                        const uint8_t *oracle = texels + ((uint64_t)y * width + x) * 4;
                        const uint8_t *texel = glyph_texel(&atlas, glyph, x, y);
                        if (test_case.is_color) {
                            differing_count += memcmp(oracle, texel, 4) != 0 ? 1 : 0;
                            ink_count += oracle[3] != 0 ? 1 : 0;
                        } else {
                            differing_count += texel[0] != 255 - oracle[1] ? 1 : 0;
                            ink_count += oracle[1] != 255 ? 1 : 0;
                            atlas_weight += texel[0];
                        }
                    }
                }
                CHECK(ink_count > 0 && differing_count == 0);
                if (differing_count != 0) {
                    printf("test_glyphs_against_core_graphics: setup %u, style %u, case %u: %llu of %llu texels with "
                           "ink differ\n",
                           setup_index, style_index, case_index, (unsigned long long)differing_count,
                           (unsigned long long)ink_count);
                }
                if (!test_case.is_color) {
                    AtlasGlyph light =
                        glyph_atlas_get_at_level(&atlas, string_from_c_string(test_case.text), test_case.cell_count,
                                                 (FontStyle)style_index, GLYPH_ATLAS_SMOOTHING_LEVEL_COUNT - 1);
                    oracle_draw(&atlas, font, test_case.text, origin_x, fit, 1.0, OracleGround::Black, width, height,
                                texels);
                    uint64_t light_differing_count = 0;
                    for (uint32_t y = 0; y < height; y += 1) {
                        for (uint32_t x = 0; x < width; x += 1) {
                            uint8_t oracle = texels[((uint64_t)y * width + x) * 4 + 1];
                            light_differing_count += glyph_texel(&atlas, light, x, y)[0] != oracle ? 1 : 0;
                            dark_weight += oracle;
                        }
                    }
                    CHECK(light.width > 0 && light_differing_count == 0);
                }
            }
        }
        memory_release(texels, (uint64_t)width_limit * height * 4);
        glyph_atlas_destroy(&atlas);
    }
    CHECK(scaled_count >= 16 && centered_count >= 16);
    // Core Graphics thickens light text more than dark text, never less.
    CHECK(atlas_weight <= dark_weight && atlas_weight * 4 > dark_weight * 3);
    printf("measure: the coverage of black text is %.1f%% of what Core Graphics gives white text on black\n",
           100.0 * (double)atlas_weight / (double)dark_weight);
}

int32_t main() {
    test_clusters_with_one_key();
    test_glyphs_against_core_graphics();
    test_keys_cannot_be_crowded();
    test_color_glyphs_have_one_style();
    test_random_frames_with_renderer();
    test_discard_of_small_textures();
    test_repeated_frames_converge();
    if (!memory_is_guarded()) test_cluster_limit_with_budget();
    test_budget_is_kept();
    return test_finish("render_atlas_frames");
}
