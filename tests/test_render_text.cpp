#include <cstdio>

#include "base/string.h"
#include "render/draw.h"
#include "render/glyph_atlas.h"
#include "test.h"
#include "text/unicode.h"

// The oracle: a text is put together from pieces, each one cluster whose cells and looks are
// written down here by hand from text/unicode.h, and the expected instances are added one cluster
// at a time with draw_list_add_cluster. No piece begins with a code point that would join the
// piece before it, so the pieces of a text are its clusters whatever their order.
struct Piece {
    const char *text;
    uint32_t cell_count;
    const char *escape_digits; // null: a Text cluster, or a tab character when `is_tab_character`
    bool is_tab_character;
};

static const Piece PIECES[] = {
    {"a", 1, nullptr, false},
    {"M", 1, nullptr, false},
    {" ", 1, nullptr, false},
    {"_", 1, nullptr, false},
    {"\xC3\xA9", 1, nullptr, false},                                     // e with acute
    {"e\xCC\x81", 1, nullptr, false},                                    // e, combining acute
    {"a\xCC\xA3\xCC\x8A", 1, nullptr, false},                            // a, dot below, ring above
    {"\xE2\x82\xAC", 1, nullptr, false},                                 // euro sign
    {"\xE4\xB8\xAD", 2, nullptr, false},                                 // CJK ideograph
    {"\xED\x95\x9C", 2, nullptr, false},                                 // Hangul syllable
    {"\xEF\xBC\xA1", 2, nullptr, false},                                 // fullwidth A
    {"\xE3\x80\x80", 2, nullptr, false},                                 // ideographic space
    {"\xF0\x9F\x98\x80", 2, nullptr, false},                             // grinning face
    {"\xF0\x9F\x87\xA9\xF0\x9F\x87\xAA", 2, nullptr, false},             // flag
    {"\xF0\x9F\x91\x8D\xF0\x9F\x8F\xBD", 2, nullptr, false},             // thumbs up with a skin tone
    {"\xE2\x9D\xA4\xEF\xB8\x8F", 2, nullptr, false},                     // heart with emoji presentation
    {"\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x92\xBB", 2, nullptr, false}, // woman, joiner, laptop
    {"\t", 1, nullptr, true},
    {"\x01", 2, "01", false},
    {"\x1B", 2, "1B", false},
    {"\n", 2, "0A", false},
    {"\r", 2, "0D", false},
    {"\x7F", 2, "7F", false},
    {"\xFF", 2, "FF", false},                 // not UTF-8
    {"\x80", 2, "80", false},                 // a continuation byte alone
    {"\xC0", 2, "C0", false},                 // a lead byte that no sequence starts with
    {"\xC2\x85", 4, "0085", false},           // C1 control: next line
    {"\xC2\xA0", 4, "00A0", false},           // no-break space
    {"\xE2\x80\x8B", 4, "200B", false},       // zero width space
    {"\xE2\x80\xA8", 4, "2028", false},       // line separator
    {"\xEF\xBB\xBF", 4, "FEFF", false},       // byte order mark
    {"\xF3\xA0\x80\x81", 6, "0E0001", false}, // language tag
};
constexpr uint32_t PIECE_COUNT = sizeof(PIECES) / sizeof(PIECES[0]);
constexpr uint32_t TEXT_PIECE_LIMIT = 64;
constexpr uint32_t TEXT_SIZE_LIMIT = TEXT_PIECE_LIMIT * 16;

constexpr Color TEXT_COLOR = {200, 210, 220, 255};
constexpr Color ESCAPE_COLOR = {250, 120, 40, 200};

struct PieceText {
    uint8_t bytes[TEXT_SIZE_LIMIT];
    uint64_t size;
    uint32_t pieces[TEXT_PIECE_LIMIT];
    uint32_t piece_count;
    uint32_t cell_count;
};

static void piece_text_append(PieceText *text, uint32_t piece_index) {
    ASSERT(piece_index < PIECE_COUNT && text->piece_count < TEXT_PIECE_LIMIT);
    String piece = string_from_c_string(PIECES[piece_index].text);
    ASSERT(piece.size <= TEXT_SIZE_LIMIT - text->size);
    memcpy(text->bytes + text->size, piece.data, piece.size);
    text->size += piece.size;
    text->pieces[text->piece_count] = piece_index;
    text->piece_count += 1;
    text->cell_count += PIECES[piece_index].cell_count;
}

static String piece_text_string(const PieceText *text) {
    return {text->bytes, text->size};
}

static uint32_t model_add_text(DrawList *list, GlyphAtlas *atlas, float x, float y, const PieceText *text, FontStyle style,
                               uint32_t cell_limit) {
    uint32_t cell = 0;
    for (uint32_t index = 0; index < text->piece_count; index += 1) {
        const Piece *piece = &PIECES[text->pieces[index]];
        if (piece->cell_count > cell_limit - cell) break;
        float piece_x = x + (float)cell * atlas->cell_width;
        if (piece->escape_digits != nullptr) {
            for (uint32_t digit = 0; digit < piece->cell_count; digit += 1) {
                draw_list_add_cluster(list, atlas, piece_x + (float)digit * atlas->cell_width, y,
                                      {(const uint8_t *)piece->escape_digits + digit, 1}, 1, style, ESCAPE_COLOR);
            }
        } else if (!piece->is_tab_character) {
            draw_list_add_cluster(list, atlas, piece_x, y, string_from_c_string(piece->text), piece->cell_count, style,
                                  TEXT_COLOR);
        }
        cell += piece->cell_count;
    }
    return cell;
}

static bool lists_are_equal(const DrawList *a, const DrawList *b) {
    if (a->instances.count != b->instances.count || a->batches.count != b->batches.count) return false;
    if (a->is_truncated != b->is_truncated) return false;
    for (uint64_t index = 0; index < a->instances.count; index += 1) {
        const DrawInstance *first = &a->instances.items[index];
        const DrawInstance *second = &b->instances.items[index];
        bool is_equal = first->x == second->x && first->y == second->y && first->width == second->width &&
                        first->height == second->height && first->atlas_x == second->atlas_x &&
                        first->atlas_y == second->atlas_y && first->kind == second->kind &&
                        memcmp(&first->color, &second->color, sizeof(Color)) == 0;
        if (!is_equal) return false;
    }
    for (uint64_t index = 0; index < a->batches.count; index += 1) {
        const DrawBatch *first = &a->batches.items[index];
        const DrawBatch *second = &b->batches.items[index];
        bool is_equal = first->clip.x == second->clip.x && first->clip.y == second->clip.y &&
                        first->clip.width == second->clip.width && first->clip.height == second->clip.height &&
                        first->first_instance == second->first_instance && first->instance_count == second->instance_count;
        if (!is_equal) return false;
    }
    return true;
}

static uint32_t random_below(uint64_t *state, uint32_t limit) {
    return (uint32_t)(random_next(state) % limit);
}

struct Fixture {
    GlyphAtlas atlas;
    DrawList list;
    DrawList expected;
};

static void fixture_create(Fixture *fixture) {
    *fixture = {};
    glyph_atlas_create(&fixture->atlas, {}, 13.0f, 2.0f, 1.0f);
    glyph_atlas_begin_frame(&fixture->atlas, UINT64_MAX);
    draw_list_create(&fixture->list);
    draw_list_create(&fixture->expected);
}

static void fixture_destroy(Fixture *fixture) {
    draw_list_destroy(&fixture->expected);
    draw_list_destroy(&fixture->list);
    glyph_atlas_destroy(&fixture->atlas);
}

// The glyph draw_list_add_cluster draws for a one-cell cluster in `color`.
static AtlasGlyph glyph_of_color(GlyphAtlas *atlas, String cluster_text, FontStyle style, Color color) {
    return glyph_atlas_get_at_level(atlas, cluster_text, 1, style,
                                    text_color_smoothing_level(color.red, color.green, color.blue));
}

static void fixture_begin(Fixture *fixture, float width, float height) {
    draw_list_begin(&fixture->list, width, height);
    draw_list_begin(&fixture->expected, width, height);
}

// Every piece is one cluster of the stated cells: the table above agrees with text/unicode.h.
static void test_pieces_are_clusters() {
    for (uint32_t index = 0; index < PIECE_COUNT; index += 1) {
        String text = string_from_c_string(PIECES[index].text);
        Cluster cluster = cluster_next(text.data, text.size);
        CHECK(cluster.size == text.size);
        CHECK((cluster.kind == ClusterKind::Text) ==
              (PIECES[index].escape_digits == nullptr && !PIECES[index].is_tab_character));
        CHECK((cluster.kind == ClusterKind::TabCharacter) == PIECES[index].is_tab_character);
        if (cluster.kind != ClusterKind::TabCharacter) CHECK(cluster.cell_count == PIECES[index].cell_count);
        CHECK(text_cell_count(text) == PIECES[index].cell_count);
    }
}

static void test_cell_count() {
    CHECK(text_cell_count({}) == 0);
    CHECK(text_cell_count({nullptr, 0}) == 0);
    CHECK(text_cell_count(string_literal("Save")) == 4);
    CHECK(text_cell_count(string_literal("a\tb")) == 3);
    CHECK(text_cell_count(string_literal("\t\t\t")) == 3);
    CHECK(text_cell_count(string_literal("\xE4\xB8\xAD\xE6\x96\x87")) == 4);
    CHECK(text_cell_count(string_literal("e\xCC\x81"
                                         "e\xCC\x81")) == 2);
    CHECK(text_cell_count(string_literal("a\r\nb")) == 6);
    CHECK(text_cell_count(string_literal("\xFF\xFE")) == 4);
    CHECK(text_cell_count(string_literal("x\xE2\x80\x8By")) == 6);
    CHECK(text_cell_count(string_literal("\xF3\xA0\x80\x81")) == 6);
    // A sequence cut off at the end of the text is invalid bytes, each its own escape.
    CHECK(text_cell_count(string_literal("a\xE4\xB8")) == 5);
    // A lead byte and its continuation are one code point, not two invalid bytes.
    CHECK(text_cell_count(string_literal("\xC3\x80")) == 1);
}

static void test_text_instances() {
    Fixture fixture = {};
    fixture_create(&fixture);
    float cell_width = fixture.atlas.cell_width;

    // Plain text: one glyph per letter, a cell apart, in the text color.
    fixture_begin(&fixture, 800.0f, 200.0f);
    uint32_t cell_count = draw_list_add_text(&fixture.list, &fixture.atlas, 40.0f, 60.0f, string_literal("Save"),
                                             FontStyle::Regular, TEXT_COLOR, ESCAPE_COLOR, 100);
    CHECK(cell_count == 4);
    CHECK(fixture.list.instances.count == 4);
    if (fixture.list.instances.count == 4) {
        const char *letters = "Save";
        for (uint32_t index = 0; index < 4; index += 1) {
            AtlasGlyph glyph =
                glyph_of_color(&fixture.atlas, {(const uint8_t *)letters + index, 1}, FontStyle::Regular, TEXT_COLOR);
            DrawInstance instance = fixture.list.instances.items[index];
            CHECK(instance.kind == DrawKind::Glyph);
            CHECK(instance.x == 40.0f + (float)index * cell_width + (float)glyph.offset_x);
            CHECK(instance.y == 60.0f + (float)glyph.offset_y);
            CHECK(instance.atlas_x == (float)glyph.atlas_x && instance.atlas_y == (float)glyph.atlas_y);
            CHECK(memcmp(&instance.color, &TEXT_COLOR, sizeof(Color)) == 0);
        }
    }

    // An escape: its digits in the escape color; the text behind it continues after its cells.
    fixture_begin(&fixture, 800.0f, 200.0f);
    cell_count = draw_list_add_text(&fixture.list, &fixture.atlas, 40.0f, 60.0f,
                                    string_literal("a\x1B"
                                                   "b"),
                                    FontStyle::Bold, TEXT_COLOR, ESCAPE_COLOR, 100);
    CHECK(cell_count == 4);
    CHECK(fixture.list.instances.count == 4);
    if (fixture.list.instances.count == 4) {
        const char *shown = "a1Bb";
        for (uint32_t index = 0; index < 4; index += 1) {
            Color expected_color = index == 1 || index == 2 ? ESCAPE_COLOR : TEXT_COLOR;
            AtlasGlyph glyph =
                glyph_of_color(&fixture.atlas, {(const uint8_t *)shown + index, 1}, FontStyle::Bold, expected_color);
            DrawInstance instance = fixture.list.instances.items[index];
            CHECK(instance.x == 40.0f + (float)index * cell_width + (float)glyph.offset_x);
            CHECK(instance.atlas_x == (float)glyph.atlas_x && instance.atlas_y == (float)glyph.atlas_y);
            CHECK(memcmp(&instance.color, &expected_color, sizeof(Color)) == 0);
        }
    }

    // A tab character: one cell without an instance.
    fixture_begin(&fixture, 800.0f, 200.0f);
    cell_count = draw_list_add_text(&fixture.list, &fixture.atlas, 40.0f, 60.0f, string_literal("a\tb"), FontStyle::Regular,
                                    TEXT_COLOR, ESCAPE_COLOR, 100);
    CHECK(cell_count == 3);
    CHECK(fixture.list.instances.count == 2);
    if (fixture.list.instances.count == 2) {
        AtlasGlyph glyph = glyph_of_color(&fixture.atlas, string_literal("b"), FontStyle::Regular, TEXT_COLOR);
        CHECK(fixture.list.instances.items[1].x == 40.0f + 2.0f * cell_width + (float)glyph.offset_x);
    }

    // A wide cluster takes two cells and is one instance; an emoji is a color glyph.
    fixture_begin(&fixture, 800.0f, 200.0f);
    cell_count =
        draw_list_add_text(&fixture.list, &fixture.atlas, 40.0f, 60.0f, string_literal("\xE4\xB8\xAD\xF0\x9F\x98\x80x"),
                           FontStyle::Regular, TEXT_COLOR, ESCAPE_COLOR, 100);
    CHECK(cell_count == 5);
    CHECK(fixture.list.instances.count == 3);
    if (fixture.list.instances.count == 3) {
        CHECK(fixture.list.instances.items[0].kind == DrawKind::Glyph);
        CHECK(fixture.list.instances.items[1].kind == DrawKind::ColorGlyph);
        AtlasGlyph glyph = glyph_of_color(&fixture.atlas, string_literal("x"), FontStyle::Regular, TEXT_COLOR);
        CHECK(fixture.list.instances.items[2].x == 40.0f + 4.0f * cell_width + (float)glyph.offset_x);
    }

    // Empty text.
    fixture_begin(&fixture, 800.0f, 200.0f);
    CHECK(draw_list_add_text(&fixture.list, &fixture.atlas, 40.0f, 60.0f, {}, FontStyle::Regular, TEXT_COLOR, ESCAPE_COLOR,
                             100) == 0);
    CHECK(draw_list_add_text(&fixture.list, &fixture.atlas, 40.0f, 60.0f, {nullptr, 0}, FontStyle::Regular, TEXT_COLOR,
                             ESCAPE_COLOR, 0) == 0);
    CHECK(fixture.list.instances.count == 0 && fixture.list.batches.count == 0);
    fixture_destroy(&fixture);
}

static void test_every_piece_against_model() {
    Fixture fixture = {};
    fixture_create(&fixture);
    for (uint32_t index = 0; index < PIECE_COUNT; index += 1) {
        PieceText text = {};
        piece_text_append(&text, 0);
        piece_text_append(&text, index);
        piece_text_append(&text, 1);
        fixture_begin(&fixture, 800.0f, 200.0f);
        uint32_t cell_count = draw_list_add_text(&fixture.list, &fixture.atlas, 20.0f, 30.0f, piece_text_string(&text),
                                                 FontStyle::Italic, TEXT_COLOR, ESCAPE_COLOR, UINT32_MAX);
        uint32_t expected =
            model_add_text(&fixture.expected, &fixture.atlas, 20.0f, 30.0f, &text, FontStyle::Italic, UINT32_MAX);
        CHECK(cell_count == expected);
        CHECK(cell_count == 2 + PIECES[index].cell_count);
        CHECK(cell_count == text_cell_count(piece_text_string(&text)));
        CHECK(lists_are_equal(&fixture.list, &fixture.expected));
    }
    fixture_destroy(&fixture);
}

// Every limit from none to more than enough, for a text that holds every piece: a cluster is drawn
// whole or not at all, and nothing behind the first one that does not fit.
static void test_cell_limit() {
    Fixture fixture = {};
    fixture_create(&fixture);
    PieceText text = {};
    for (uint32_t index = 0; index < PIECE_COUNT; index += 1) piece_text_append(&text, index);
    CHECK(text_cell_count(piece_text_string(&text)) == text.cell_count);
    for (uint32_t cell_limit = 0; cell_limit <= text.cell_count + 2; cell_limit += 1) {
        fixture_begin(&fixture, 4000.0f, 200.0f);
        uint32_t cell_count = draw_list_add_text(&fixture.list, &fixture.atlas, 20.0f, 30.0f, piece_text_string(&text),
                                                 FontStyle::Regular, TEXT_COLOR, ESCAPE_COLOR, cell_limit);
        uint32_t expected =
            model_add_text(&fixture.expected, &fixture.atlas, 20.0f, 30.0f, &text, FontStyle::Regular, cell_limit);
        CHECK(cell_count == expected);
        CHECK(cell_count <= cell_limit);
        CHECK(cell_limit < text.cell_count || cell_count == text.cell_count);
        CHECK(lists_are_equal(&fixture.list, &fixture.expected));
    }

    // A wide cluster does not fit into the last cell; the narrow one behind it is not drawn either.
    fixture_begin(&fixture, 800.0f, 200.0f);
    CHECK(draw_list_add_text(&fixture.list, &fixture.atlas, 20.0f, 30.0f,
                             string_literal("ab\xE4\xB8\xAD"
                                            "c"),
                             FontStyle::Regular, TEXT_COLOR, ESCAPE_COLOR, 3) == 2);
    CHECK(fixture.list.instances.count == 2);
    // Nor do the digits of an escape fit in part.
    fixture_begin(&fixture, 800.0f, 200.0f);
    CHECK(draw_list_add_text(&fixture.list, &fixture.atlas, 20.0f, 30.0f,
                             string_literal("ab\xE2\x80\x8B"
                                            "c"),
                             FontStyle::Regular, TEXT_COLOR, ESCAPE_COLOR, 5) == 2);
    CHECK(fixture.list.instances.count == 2);
    fixture_destroy(&fixture);
}

// A clip at every cell of a text that holds every piece, a quarter of a cell at a time and from a
// quarter of a cell to three cells wide: what is drawn is what the text draws without a clip, less
// the instances that have no pixel inside the clip. Narrower than a wide cluster, the clip still
// shows its part of it.
static void test_clip_at_every_cell() {
    Fixture fixture = {};
    fixture_create(&fixture);
    PieceText text = {};
    for (uint32_t index = 0; index < PIECE_COUNT; index += 1) piece_text_append(&text, index);
    float cell_width = fixture.atlas.cell_width;
    float cell_height = fixture.atlas.cell_height;
    float x = 3.0f * cell_width;
    float y = 20.0f;
    const float CLIP_WIDTHS[] = {0.25f, 1.0f, 3.0f};
    uint64_t shown_instance_count = 0;
    for (uint32_t width_index = 0; width_index < 3; width_index += 1) {
        for (uint32_t step = 0; step < (text.cell_count + 6) * 4; step += 1) {
            Rectangle clip = {(float)step * cell_width / 4.0f, y, CLIP_WIDTHS[width_index] * cell_width, cell_height};
            fixture_begin(&fixture, (float)(text.cell_count + 8) * cell_width, 100.0f);
            uint32_t whole_cell_count = draw_list_add_text(&fixture.expected, &fixture.atlas, x, y, piece_text_string(&text),
                                                           FontStyle::Regular, TEXT_COLOR, ESCAPE_COLOR, UINT32_MAX);
            draw_list_push_clip(&fixture.list, clip);
            uint32_t cell_count = draw_list_add_text(&fixture.list, &fixture.atlas, x, y, piece_text_string(&text),
                                                     FontStyle::Regular, TEXT_COLOR, ESCAPE_COLOR, UINT32_MAX);
            draw_list_pop_clip(&fixture.list);
            CHECK(cell_count == text.cell_count && whole_cell_count == text.cell_count);
            // The clip as the list holds it: on whole pixels.
            Rectangle held_clip = fixture.list.batches.count > 0 ? fixture.list.batches.items[0].clip : Rectangle{};
            CHECK(fixture.list.batches.count <= 1);
            uint64_t shown_index = 0;
            bool is_matching = true;
            for (uint64_t index = 0; index < fixture.expected.instances.count; index += 1) {
                DrawInstance whole = fixture.expected.instances.items[index];
                bool is_shown = fixture.list.batches.count > 0 && whole.x < held_clip.x + held_clip.width &&
                                whole.x + whole.width > held_clip.x && whole.y < held_clip.y + held_clip.height &&
                                whole.y + whole.height > held_clip.y;
                if (!is_shown) continue;
                is_matching = is_matching && shown_index < fixture.list.instances.count &&
                              memcmp(&fixture.list.instances.items[shown_index], &whole, sizeof(DrawInstance)) == 0;
                shown_index += 1;
            }
            is_matching = is_matching && shown_index == fixture.list.instances.count;
            CHECK(is_matching);
            shown_instance_count += shown_index;
            if (!is_matching) {
                printf("test_clip_at_every_cell: width %u step %u\n", width_index, step);
                break;
            }
        }
    }
    CHECK(shown_instance_count > 1000);
    fixture_destroy(&fixture);
}

// The cost of a cluster does not depend on the clip: text far outside it is passed over at least
// as fast as text inside it is drawn.
static void test_measure_clipped_text() {
    Fixture fixture = {};
    fixture_create(&fixture);
    Arena arena = arena_create(4 << 20);
    uint64_t size = 200000;
    uint8_t *bytes = arena_allocate(&arena, size, 1);
    for (uint64_t index = 0; index < size; index += 1) bytes[index] = (uint8_t)('a' + index % 26);
    String text = {bytes, size};
    uint64_t best[3] = {UINT64_MAX, UINT64_MAX, UINT64_MAX};
    uint32_t repeat_count = memory_is_guarded() ? 1 : 20;
    for (uint32_t repeat = 0; repeat < repeat_count; repeat += 1) {
        for (uint32_t variant = 0; variant < 3; variant += 1) {
            // Inside the frame from its first cell on; under a clip of one cell; without a frame.
            fixture_begin(&fixture, variant == 2 ? 0.0f : 16000000.0f, 100.0f);
            if (variant == 1) draw_list_push_clip(&fixture.list, {500.0f, 0.0f, fixture.atlas.cell_width, 100.0f});
            uint64_t start = time_now_nanoseconds();
            CHECK(draw_list_add_text(&fixture.list, &fixture.atlas, 0.0f, 0.0f, text, FontStyle::Regular, TEXT_COLOR,
                                     ESCAPE_COLOR, UINT32_MAX) == size);
            best[variant] = minimum(best[variant], time_now_nanoseconds() - start);
            // A glyph may reach into the cell beside its own, so the clip shows up to three of them.
            uint64_t instance_count = fixture.list.instances.count;
            if (variant == 0) CHECK(instance_count == size);
            if (variant == 1) CHECK(instance_count >= 1 && instance_count <= 3);
            if (variant == 2) CHECK(instance_count == 0);
        }
    }
    printf("draw_list_add_text per cluster: %.1f ns drawn, %.1f ns outside a clip of one cell, %.1f ns without a frame\n",
           (double)best[0] / (double)size, (double)best[1] / (double)size, (double)best[2] / (double)size);
    if (!memory_is_guarded()) CHECK(best[1] <= best[0] * 2 && best[2] <= best[0] * 2);
    arena_destroy(&arena);
    fixture_destroy(&fixture);
}

static void test_random_texts_against_model() {
    Fixture fixture = {};
    fixture_create(&fixture);
    uint32_t round_count = memory_is_guarded() ? 1000 : 4000;
    Arena arena = arena_create(1 << 20);
    for (uint32_t round = 0; round < round_count; round += 1) {
        uint64_t seed = 0x7E87 + round;
        uint64_t state = seed;
        PieceText text = {};
        uint32_t piece_count = random_below(&state, TEXT_PIECE_LIMIT + 1);
        for (uint32_t index = 0; index < piece_count; index += 1)
            piece_text_append(&text, random_below(&state, PIECE_COUNT));
        uint32_t cell_limit = random_below(&state, 4) == 0 ? UINT32_MAX : random_below(&state, text.cell_count + 4);
        float x = (float)random_below(&state, 1200) - 400.0f + (float)random_below(&state, 4) / 4.0f;
        float y = (float)random_below(&state, 300) - 50.0f + (float)random_below(&state, 4) / 4.0f;
        FontStyle style = (FontStyle)random_below(&state, (uint32_t)FontStyle::Count);
        fixture_begin(&fixture, 640.0f, 200.0f);
        bool has_clip = random_below(&state, 2) == 0;
        Rectangle clip = {(float)random_below(&state, 600), (float)random_below(&state, 200),
                          (float)random_below(&state, 400), (float)random_below(&state, 100)};
        if (has_clip) {
            draw_list_push_clip(&fixture.list, clip);
            draw_list_push_clip(&fixture.expected, clip);
        }
        // A block of exactly the size of the text: in the guarded run a read past its end faults.
        uint8_t *exact = arena_allocate(&arena, maximum<uint64_t>(text.size, 1), 1);
        memcpy(exact, text.bytes, text.size);
        String exact_text = {exact, text.size};
        uint32_t cell_count =
            draw_list_add_text(&fixture.list, &fixture.atlas, x, y, exact_text, style, TEXT_COLOR, ESCAPE_COLOR, cell_limit);
        uint32_t expected = model_add_text(&fixture.expected, &fixture.atlas, x, y, &text, style, cell_limit);
        bool is_matching = cell_count == expected && lists_are_equal(&fixture.list, &fixture.expected) &&
                           text_cell_count(exact_text) == text.cell_count &&
                           (cell_limit < text.cell_count || cell_count == text.cell_count);
        CHECK(is_matching);
        if (!is_matching) {
            printf("test_random_texts_against_model: seed %llu round %u\n", (unsigned long long)seed, round);
            break;
        }
        arena_rewind(&arena, 0);
    }
    arena_destroy(&arena);
    CHECK(!fixture.atlas.is_full);
    fixture_destroy(&fixture);
}

// One letter under a megabyte of combining marks: clusters of at most CLUSTER_SIZE_LIMIT bytes, one
// cell each, and the limit stops the work long before the end of the text.
static void test_combining_marks_without_end() {
    Fixture fixture = {};
    fixture_create(&fixture);
    Arena arena = arena_create(4 << 20);
    uint64_t mark_count = memory_is_guarded() ? 100000 : 500000;
    uint64_t size = 1 + mark_count * 2;
    uint8_t *bytes = arena_allocate(&arena, size, 1);
    bytes[0] = 'a';
    for (uint64_t index = 0; index < mark_count; index += 1) {
        bytes[1 + index * 2] = 0xCC;
        bytes[2 + index * 2] = 0x81;
    }
    String text = {bytes, size};
    uint32_t total = text_cell_count(text);
    CHECK(total >= size / CLUSTER_SIZE_LIMIT && total <= size);

    fixture_begin(&fixture, 800.0f, 200.0f);
    CHECK(draw_list_add_text(&fixture.list, &fixture.atlas, 10.0f, 10.0f, text, FontStyle::Regular, TEXT_COLOR, ESCAPE_COLOR,
                             UINT32_MAX) == total);
    CHECK(fixture.list.instances.count <= total);
    fixture_begin(&fixture, 800.0f, 200.0f);
    uint64_t start = time_now_nanoseconds();
    CHECK(draw_list_add_text(&fixture.list, &fixture.atlas, 10.0f, 10.0f, text, FontStyle::Regular, TEXT_COLOR, ESCAPE_COLOR,
                             40) == 40);
    uint64_t limited_nanoseconds = time_now_nanoseconds() - start;
    CHECK(fixture.list.instances.count <= 40);
    printf("combining marks: %llu bytes are %u cells; 40 cells of them drawn in %llu ns\n", (unsigned long long)size, total,
           (unsigned long long)limited_nanoseconds);
    arena_destroy(&arena);
    fixture_destroy(&fixture);
}

static void test_invalid_bytes_without_end() {
    Fixture fixture = {};
    fixture_create(&fixture);
    Arena arena = arena_create(4 << 20);
    uint64_t size = memory_is_guarded() ? 200000 : 1000000;
    uint8_t *bytes = arena_allocate(&arena, size, 1);
    uint64_t state = 99;
    // Continuation bytes and the bytes above 0xF7 start no sequence, whatever follows them.
    for (uint64_t index = 0; index < size; index += 1) {
        uint32_t value = random_below(&state, 0x48);
        bytes[index] = (uint8_t)(value < 0x40 ? 0x80 + value : 0xF8 + (value - 0x40));
    }
    String text = {bytes, size};
    uint32_t total = text_cell_count(text);
    CHECK(total == size * 2);
    fixture_begin(&fixture, 800.0f, 200.0f);
    uint32_t drawn = draw_list_add_text(&fixture.list, &fixture.atlas, 10.0f, 10.0f, text, FontStyle::Regular, TEXT_COLOR,
                                        ESCAPE_COLOR, UINT32_MAX);
    CHECK(drawn == total);
    // Only what reaches the frame became instances, all of them digits in the escape color.
    CHECK(fixture.list.instances.count > 0 && fixture.list.instances.count < 200);
    for (uint64_t index = 0; index < fixture.list.instances.count; index += 1) {
        CHECK(memcmp(&fixture.list.instances.items[index].color, &ESCAPE_COLOR, sizeof(Color)) == 0);
    }
    CHECK(!fixture.list.is_truncated);
    arena_destroy(&arena);
    fixture_destroy(&fixture);
}

// A draw list without room keeps counting cells and reports the truncation.
static void test_full_draw_list() {
    Fixture fixture = {};
    fixture_create(&fixture);
    fixture_begin(&fixture, 800.0f, 200.0f);
    fixture.list.instances.count = fixture.list.instances.capacity;
    CHECK(draw_list_add_text(&fixture.list, &fixture.atlas, 10.0f, 10.0f, string_literal("abc\x01"), FontStyle::Regular,
                             TEXT_COLOR, ESCAPE_COLOR, 100) == 5);
    CHECK(fixture.list.is_truncated);
    CHECK(fixture.list.instances.count == fixture.list.instances.capacity);
    fixture.list.instances.count = 0;

    // Without a frame nothing is drawn and the cells are still counted.
    fixture_begin(&fixture, 0.0f, 0.0f);
    CHECK(draw_list_add_text(&fixture.list, &fixture.atlas, 10.0f, 10.0f, string_literal("abc\x01"), FontStyle::Regular,
                             TEXT_COLOR, ESCAPE_COLOR, 100) == 5);
    CHECK(fixture.list.instances.count == 0 && !fixture.list.is_truncated);
    fixture_destroy(&fixture);
}

static void test_measure_text() {
    Fixture fixture = {};
    fixture_create(&fixture);
    uint8_t label[24];
    memcpy(label, "A label of a control 123", sizeof(label));
    uint32_t text_count = 2000;
    uint32_t repeat_count = memory_is_guarded() ? 2 : 200;
    uint64_t best = UINT64_MAX;
    for (uint32_t repeat = 0; repeat < repeat_count; repeat += 1) {
        fixture_begin(&fixture, 4000.0f, 2400.0f);
        uint64_t start = time_now_nanoseconds();
        for (uint32_t index = 0; index < text_count; index += 1) {
            draw_list_add_text(&fixture.list, &fixture.atlas, (float)(index % 20) * 190.0f, (float)(index / 20) * 24.0f,
                               {label, sizeof(label)}, FontStyle::Regular, TEXT_COLOR, ESCAPE_COLOR, 24);
        }
        best = minimum(best, time_now_nanoseconds() - start);
    }
    CHECK(fixture.list.instances.count == (uint64_t)text_count * 19);
    printf("draw_list_add_text: %u labels of 24 cells in %llu us, %.1f ns per cluster\n", text_count,
           (unsigned long long)(best / 1000), (double)best / (double)(text_count * 24));
    uint64_t start = time_now_nanoseconds();
    uint64_t cell_sum = 0;
    for (uint32_t index = 0; index < text_count; index += 1) cell_sum += text_cell_count({label, sizeof(label)});
    uint64_t count_nanoseconds = time_now_nanoseconds() - start;
    CHECK(cell_sum == (uint64_t)text_count * 24);
    printf("text_cell_count: %.1f ns per cluster\n", (double)count_nanoseconds / (double)(text_count * 24));
    fixture_destroy(&fixture);
}

int32_t main() {
    test_pieces_are_clusters();
    test_cell_count();
    test_text_instances();
    test_every_piece_against_model();
    test_cell_limit();
    test_clip_at_every_cell();
    test_random_texts_against_model();
    test_combining_marks_without_end();
    test_invalid_bytes_without_end();
    test_full_draw_list();
    test_measure_text();
    test_measure_clipped_text();
    return test_finish("render_text");
}
