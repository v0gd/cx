#include "test_app_editor_area_fixture.h"
#include "test_git_fixture.h"

// The picture at the end of a file for random pairs of texts, read row by row from the draw list
// and held against two things that know nothing of the editor's hunks: the two texts themselves
// (the rows must be a way to turn the base into the document, line by line as git counts lines),
// and what `git diff -U0` prints for the pair (how many lines it removes and adds, and behind
// which side it writes that a newline is missing). From the rows alone follow the hunks, and from
// them the markers in the gutter and on the scrollbar. With ghost rows shown and hidden, without
// soft wrap and with it in a viewport of twelve cells, where the long lines take several rows and
// the viewport cuts the words off.

constexpr uint32_t PAIR_COUNT = 160;
constexpr uint32_t LINE_CAPACITY = 12;
constexpr uint32_t NARROW_CELL_COUNT = 12;
// A row keeps the last cell of the viewport free for a caret behind its end.
constexpr uint32_t WRAP_CELL_COUNT = NARROW_CELL_COUNT - 1;
constexpr uint32_t WORDS_CELL_COUNT = 10;   // "no newline"

struct TextLine {
    String content;     // without its line terminator
    bool has_newline;
};

struct Text {
    String bytes;
    TextLine lines[LINE_CAPACITY];   // the lines git counts
    uint32_t line_count;
    bool has_empty_last_line;        // the row behind the final newline, and the one row of an empty text
};

// What the git program says about a pair.
struct GitAnswer {
    uint32_t removed_count;
    uint32_t added_count;
    uint32_t hunk_count;
    bool is_base_newline_missing;       // "\ No newline at end of file" behind a removed line
    bool is_document_newline_missing;   // and behind an added line
};

struct Pair {
    Text base;
    Text document;
    GitAnswer git;
};

static Arena arena;
static String directory;
static Pair pairs[PAIR_COUNT];

static Text text_create(uint64_t *seed, bool has_carriage_returns) {
    static const char *const contents[] = {"a",
                                           "b",
                                           "c",
                                           "a",
                                           "b",
                                           "dd",
                                           "",
                                           " ",
                                           "abcdefghijklmnopqrstuvwxyzabcd",
                                           "abcdefghijklmnopqrstuv",
                                           "aaa bbbbbbbbb ccc"};
    Text text = {};
    uint32_t line_count = (uint32_t)(random_next(seed) % 7);
    bool has_final_newline = random_next(seed) % 2 == 0;
    StringBuilder bytes = string_builder_create(LINE_CAPACITY * 40, &arena);
    for (uint32_t line = 0; line < line_count; line += 1) {
        // An empty line cannot be the last one without its newline: it would be no line.
        bool is_last = line + 1 == line_count;
        bool may_be_long = random_next(seed) % 8 == 0;
        uint64_t choice = random_next(seed) % (may_be_long ? 11 : 8);
        if (is_last && !has_final_newline && contents[choice][0] == 0) choice = 0;
        string_builder_append(&bytes, string_from_c_string(contents[choice]));
        if (!is_last || has_final_newline) {
            string_builder_append(&bytes, has_carriage_returns ? string_literal("\r\n") : string_literal("\n"));
        }
    }
    ASSERT(!bytes.is_truncated);
    text.bytes = string_builder_string(&bytes);
    for (uint64_t offset = 0; offset < text.bytes.size;) {
        uint64_t newline_offset = string_find_byte(text.bytes, '\n', offset);
        TextLine *line = &text.lines[text.line_count];
        text.line_count += 1;
        line->has_newline = newline_offset != INVALID_OFFSET;
        uint64_t end_offset = line->has_newline ? newline_offset : text.bytes.size;
        bool has_carriage_return = line->has_newline && end_offset > offset && text.bytes.data[end_offset - 1] == '\r';
        line->content = string_slice(text.bytes, offset, end_offset - (has_carriage_return ? 1 : 0));
        offset = line->has_newline ? newline_offset + 1 : text.bytes.size;
    }
    text.has_empty_last_line = text.bytes.size == 0 || text.bytes.data[text.bytes.size - 1] == '\n';
    return text;
}

static bool lines_are_equal(const TextLine *a, const TextLine *b) {
    return a->has_newline == b->has_newline && string_equals(a->content, b->content);
}

static String pair_path(uint32_t index, const char *side) {
    char name[64];
    snprintf(name, sizeof(name), "%u.%s", index, side);
    return path_join(directory, string_from_c_string(name), &arena);
}

// One run of the git program for every pair; its output is cut at the lines this test prints between them.
static void pairs_ask_git() {
    for (uint32_t index = 0; index < PAIR_COUNT; index += 1) {
        CHECK(test_file_write(pair_path(index, "base"), pairs[index].base.bytes));
        CHECK(test_file_write(pair_path(index, "document"), pairs[index].document.bytes));
    }
    char command[512];
    snprintf(command, sizeof(command),
             "index=0; while [ $index -lt %u ]; do echo \"=pair $index\"; "
             "git diff --no-index --no-color --no-renames --text -U0 $index.base $index.document; "
             "index=$((index + 1)); done; true",
             PAIR_COUNT);
    String output = {};
    CHECK(test_git_command_run(&arena, directory, string_from_c_string(command), 4 << 20, &output) == 0);
    uint32_t pair_count = 0;
    GitAnswer *answer = nullptr;
    uint8_t previous_sign = 0;
    for (uint64_t offset = 0; offset < output.size;) {
        uint64_t newline_offset = string_find_byte(output, '\n', offset);
        uint64_t end_offset = newline_offset == INVALID_OFFSET ? output.size : newline_offset;
        String line = string_slice(output, offset, end_offset);
        offset = end_offset + 1;
        if (string_starts_with(line, string_literal("=pair "))) {
            answer = pair_count < PAIR_COUNT ? &pairs[pair_count].git : nullptr;
            pair_count += 1;
            previous_sign = 0;
            continue;
        }
        if (answer == nullptr || line.size == 0) continue;
        // No line of these texts starts with "-- " or "++ ", so these are the two lines that name the files.
        if (string_starts_with(line, string_literal("--- ")) || string_starts_with(line, string_literal("+++ "))) continue;
        if (string_starts_with(line, string_literal("@@ "))) answer->hunk_count += 1;
        if (line.data[0] == '-') answer->removed_count += 1;
        if (line.data[0] == '+') answer->added_count += 1;
        if (line.data[0] == '\\') {
            CHECK(previous_sign == '-' || previous_sign == '+');
            if (previous_sign == '-') answer->is_base_newline_missing = true;
            if (previous_sign == '+') answer->is_document_newline_missing = true;
        }
        previous_sign = line.data[0];
    }
    CHECK(pair_count == PAIR_COUNT);
}

static Rectangle row_rectangle(const Fixture *fixture, uint32_t row) {
    return {fixture->geometry.viewport.x, fixture_row_y(fixture, row), fixture->geometry.viewport.width,
            fixture->ui.metrics.cell_height};
}

static Rectangle marker_rectangle(const Fixture *fixture, uint32_t row) {
    return {fixture->geometry.gutter.x, fixture_row_y(fixture, row), floorf(fixture->ui.metrics.cell_width / 2.0f),
            fixture->ui.metrics.cell_height};
}

static uint32_t count_rectangles_at_x(const Fixture *fixture, float x, Color color) {
    uint32_t count = 0;
    for (uint64_t index = 0; index < fixture->list.instances.count; index += 1) {
        const DrawInstance *instance = &fixture->list.instances.items[index];
        if (instance->kind == DrawKind::Rectangle && instance->x == x && color_equals(instance->color, color)) count += 1;
    }
    return count;
}

static uint32_t count_glyphs_of_color(const Fixture *fixture, Color color) {
    uint32_t count = 0;
    for (uint64_t index = 0; index < fixture->list.instances.count; index += 1) {
        const DrawInstance *instance = &fixture->list.instances.items[index];
        if (instance->kind != DrawKind::Rectangle && color_equals(instance->color, color)) count += 1;
    }
    return count;
}

enum struct RowKind : uint8_t { Plain, Ghost, Added };

struct Picture {
    Fixture *fixture;
    uint32_t wrap_cell_count;       // UINT32_MAX without soft wrap
    uint32_t viewport_cell_count;   // where the viewport cuts the words off; UINT32_MAX when it is wide enough
    uint32_t row;               // the next row to read
    uint32_t kind_row_counts[3];
    uint32_t words_row_count;
    uint32_t words_glyph_count;   // of the letters that stand in whole inside the viewport
    uint32_t marker_counts[3];    // added, modified, removed
    uint32_t glyph_count;
    bool is_expected;
};

static RowKind picture_row_kind(Picture *picture, uint32_t row) {
    const Fixture *fixture = picture->fixture;
    uint32_t added_count = fixture_count_rectangles(fixture, row_rectangle(fixture, row),
                                                    fixture_color(fixture, ThemeColor::DiffAddedBackground));
    uint32_t removed_count = fixture_count_rectangles(fixture, row_rectangle(fixture, row),
                                                      fixture_color(fixture, ThemeColor::DiffRemovedBackground));
    picture->is_expected &= added_count + removed_count <= 1;
    return removed_count > 0 ? RowKind::Ghost : added_count > 0 ? RowKind::Added : RowKind::Plain;
}

// The bytes of the row of a wrapped line that starts at `offset`: as many as fit, and when the next
// one does not fit, up to the last space among them (view/layout.h). One byte is one cell here.
static uint64_t wrapped_row_size(String content, uint64_t offset, uint32_t wrap_cell_count) {
    if (content.size - offset <= wrap_cell_count) return content.size - offset;
    for (uint64_t size = wrap_cell_count; size > 0; size -= 1) {
        if (content.data[offset + size - 1] == ' ') return size;
    }
    return wrap_cell_count;
}

// Reads the rows of one line: its text cut into rows, the same background on each, the marker
// `marker` (3 for none) on each, and the words behind the last row exactly when `has_words`, as
// far as the viewport has cells for them.
static void picture_read_line(Picture *picture, String content, RowKind kind, uint32_t marker, bool has_words) {
    Fixture *fixture = picture->fixture;
    Color text_color = fixture_color(fixture, ThemeColor::Text);
    Color escape_color = fixture_color(fixture, ThemeColor::EscapeText);
    Color escape_background = fixture_color(fixture, ThemeColor::EscapeBackground);
    Color marker_colors[3] = {fixture_color(fixture, ThemeColor::DiffAddedMarker),
                              fixture_color(fixture, ThemeColor::DiffModifiedMarker),
                              fixture_color(fixture, ThemeColor::DiffRemovedMarker)};
    uint64_t arena_used_size = arena.used_size;
    uint64_t offset = 0;
    do {
        uint64_t row_size = wrapped_row_size(content, offset, picture->wrap_cell_count);
        bool is_last_row = offset + row_size == content.size;
        uint32_t row = picture->row;
        char row_text[64] = {};
        memcpy(row_text, content.data + offset, row_size);
        picture->is_expected &= picture_row_kind(picture, row) == kind;
        picture->is_expected &= fixture_has_text(fixture, row, 0, row_text, FontStyle::Regular, text_color);
        for (uint64_t index = 0; index < row_size; index += 1) picture->glyph_count += row_text[index] != ' ' ? 1 : 0;
        for (uint32_t color = 0; color < 3; color += 1) {
            picture->is_expected &= fixture_count_rectangles(fixture, marker_rectangle(fixture, row),
                                                             marker_colors[color]) == (color == marker ? 1u : 0u);
        }
        // The words stand one cell behind the text.
        char mask[MASK_CELL_COUNT + 1] = {};
        uint32_t words_cell = (uint32_t)row_size + 1;
        uint32_t words_end_cell = minimum(words_cell + WORDS_CELL_COUNT, picture->viewport_cell_count);
        bool has_row_words = has_words && is_last_row && words_cell < words_end_cell;
        for (uint32_t cell = 0; cell < words_cell + WORDS_CELL_COUNT; cell += 1) {
            mask[cell] = has_row_words && cell >= words_cell && cell < words_end_cell ? '#' : '.';
        }
        picture->is_expected &=
            string_equals(fixture_row_mask(fixture, row, escape_background, &arena), mask_expect(mask, &arena));
        if (has_row_words) {
            char words[WORDS_CELL_COUNT + 1] = "no newline";
            words[words_end_cell - words_cell] = 0;
            picture->is_expected &= fixture_has_text(fixture, row, words_cell, words, FontStyle::Regular, escape_color);
            picture->words_row_count += 1;
            for (uint32_t index = 0; words[index] != 0; index += 1)
                picture->words_glyph_count += words[index] != ' ' ? 1 : 0;
        }
        if (marker < 3) picture->marker_counts[marker] += 1;
        picture->kind_row_counts[(uint32_t)kind] += 1;
        picture->row += 1;
        offset += row_size;
    } while (offset < content.size);
    arena_rewind(&arena, arena_used_size);
}

// What must hold for the whole frame once every row was read: nothing of a diff on any other row.
static void picture_end(Picture *picture, const DiffHunk *hunks, uint32_t hunk_count, uint32_t bar_count) {
    Fixture *fixture = picture->fixture;
    Color marker_colors[3] = {fixture_color(fixture, ThemeColor::DiffAddedMarker),
                              fixture_color(fixture, ThemeColor::DiffModifiedMarker),
                              fixture_color(fixture, ThemeColor::DiffRemovedMarker)};
    picture->is_expected &= fixture_count_color(fixture, fixture_color(fixture, ThemeColor::DiffAddedBackground)) ==
                            picture->kind_row_counts[(uint32_t)RowKind::Added];
    picture->is_expected &= fixture_count_color(fixture, fixture_color(fixture, ThemeColor::DiffRemovedBackground)) ==
                            picture->kind_row_counts[(uint32_t)RowKind::Ghost];
    picture->is_expected &=
        fixture_count_color(fixture, fixture_color(fixture, ThemeColor::EscapeBackground)) == picture->words_row_count;
    // A letter the viewport cuts off may be drawn or left out.
    uint32_t words_glyph_count = count_glyphs_of_color(fixture, fixture_color(fixture, ThemeColor::EscapeText));
    picture->is_expected &=
        words_glyph_count >= picture->words_glyph_count && words_glyph_count <= picture->words_row_count * 9;
    if (picture->viewport_cell_count == UINT32_MAX)
        picture->is_expected &= words_glyph_count == picture->words_row_count * 9;
    picture->is_expected &= count_glyphs_of_color(fixture, fixture_color(fixture, ThemeColor::Text)) == picture->glyph_count;
    // One mark per hunk on the right half of the scrollbar track.
    uint32_t mark_counts[3] = {};
    for (uint32_t index = 0; index < hunk_count; index += 1) {
        mark_counts[hunks[index].base_line_count == 0 ? 0 : hunks[index].document_line_count == 0 ? 2 : 1] += 1;
    }
    Rectangle track = fixture->geometry.scrollbar;
    float mark_x = track.x + floorf(track.width / 2.0f);
    float gutter_x = fixture->geometry.gutter.x;
    picture->marker_counts[2] += bar_count;
    for (uint32_t color = 0; color < 3; color += 1) {
        picture->is_expected &=
            count_rectangles_at_x(fixture, gutter_x, marker_colors[color]) == picture->marker_counts[color];
        picture->is_expected &= count_rectangles_at_x(fixture, mark_x, marker_colors[color]) == mark_counts[color];
        picture->is_expected &=
            fixture_count_color(fixture, marker_colors[color]) == picture->marker_counts[color] + mark_counts[color];
    }
}

static void fixture_show_from_the_top(Fixture *fixture) {
    // Ghost rows of a hunk at the first line stand above the row a view starts at.
    Layout layout = fixture_layout(fixture);
    view_scroll_by(&fixture->view, &layout, -1000.0f, 0.0f, fixture->geometry.viewport_row_count,
                   fixture->geometry.viewport_cell_count);
    fixture_frame(fixture);
}

// Reads the frame with ghost rows as a way from the base to the document and returns the hunks
// that follow from its rows.
static uint32_t check_picture_with_ghost_rows(Fixture *fixture, const Pair *pair, uint32_t wrap_cell_count,
                                              uint32_t viewport_cell_count, DiffHunk *hunks, bool *is_expected) {
    Picture picture = {};
    picture.fixture = fixture;
    picture.wrap_cell_count = wrap_cell_count;
    picture.viewport_cell_count = viewport_cell_count;
    picture.is_expected = true;
    const Text *base = &pair->base;
    const Text *document = &pair->document;
    uint32_t base_line = 0;
    uint32_t document_line = 0;
    uint32_t hunk_count = 0;
    bool is_inside_hunk = false;
    bool has_base_words = false;
    bool has_document_words = false;
    while (picture.is_expected && (base_line < base->line_count || document_line < document->line_count)) {
        RowKind kind = picture_row_kind(&picture, picture.row);
        if (kind == RowKind::Plain) {
            // A line of both texts.
            picture.is_expected &= base_line < base->line_count && document_line < document->line_count &&
                                   lines_are_equal(&base->lines[base_line], &document->lines[document_line]);
            if (!picture.is_expected) break;
            picture_read_line(&picture, document->lines[document_line].content, kind, 3, false);
            base_line += 1;
            document_line += 1;
            is_inside_hunk = false;
            continue;
        }
        // A hunk: its base lines as ghost rows, then its document lines.
        if (!is_inside_hunk) {
            hunks[hunk_count] = {base_line, 0, document_line, 0};
            hunk_count += 1;
            is_inside_hunk = true;
        }
        DiffHunk *hunk = &hunks[hunk_count - 1];
        if (kind == RowKind::Ghost) {
            picture.is_expected &= base_line < base->line_count && hunk->document_line_count == 0;
            if (!picture.is_expected) break;
            const TextLine *line = &base->lines[base_line];
            has_base_words |= !line->has_newline;
            picture_read_line(&picture, line->content, kind, 2, !line->has_newline);
            base_line += 1;
            hunk->base_line_count += 1;
        } else {
            picture.is_expected &= document_line < document->line_count;
            if (!picture.is_expected) break;
            const TextLine *line = &document->lines[document_line];
            has_document_words |= !line->has_newline;
            // Whether lines of the base come with them is known when the hunk starts: its ghost rows stand above.
            picture_read_line(&picture, line->content, kind, hunk->base_line_count > 0 ? 1 : 0, !line->has_newline);
            document_line += 1;
            hunk->document_line_count += 1;
        }
    }
    // The empty last line of the document is in no hunk.
    if (picture.is_expected && document->has_empty_last_line) picture_read_line(&picture, {}, RowKind::Plain, 3, false);
    picture_end(&picture, hunks, hunk_count, 0);
    // The hunks of the picture are the hunks the diff holds.
    picture.is_expected &= fixture->diff.has_hunks && fixture->diff.hunks.count == hunk_count &&
                           memcmp(fixture->diff.hunks.items, hunks, hunk_count * sizeof(DiffHunk)) == 0;
    // What git prints: as many removed and added lines, and the missing newline behind the same sides.
    uint32_t removed_count = 0;
    uint32_t added_count = 0;
    for (uint32_t index = 0; index < hunk_count; index += 1) {
        removed_count += (uint32_t)hunks[index].base_line_count;
        added_count += (uint32_t)hunks[index].document_line_count;
    }
    picture.is_expected &= removed_count == pair->git.removed_count && added_count == pair->git.added_count;
    picture.is_expected &= has_base_words == pair->git.is_base_newline_missing;
    picture.is_expected &= has_document_words == pair->git.is_document_newline_missing;
    *is_expected = picture.is_expected;
    return hunk_count;
}

// With ghost rows hidden the rows are the document's: the lines of the hunks keep their background
// and marker, and a hunk that only removes lines is a bar above the line it stands at.
static bool check_picture_without_ghost_rows(Fixture *fixture, const Pair *pair, const DiffHunk *hunks,
                                             uint32_t hunk_count) {
    Picture picture = {};
    picture.fixture = fixture;
    picture.wrap_cell_count = UINT32_MAX;
    picture.viewport_cell_count = UINT32_MAX;
    picture.is_expected = true;
    const Text *document = &pair->document;
    UiMetrics metrics = fixture->ui.metrics;
    uint32_t hunk_index = 0;
    uint32_t bar_count = 0;
    for (uint32_t line = 0; line < document->line_count + (document->has_empty_last_line ? 1u : 0u); line += 1) {
        while (hunk_index < hunk_count &&
               hunks[hunk_index].document_first_line + hunks[hunk_index].document_line_count <= line) {
            if (hunks[hunk_index].document_line_count == 0 && hunks[hunk_index].document_first_line == line) {
                // Above the first row the gutter cuts the upper half of the bar off.
                Rectangle bar = {fixture->geometry.gutter.x,
                                 fixture_row_y(fixture, line) - (line == 0 ? 0.0f : metrics.border), metrics.cell_width,
                                 (line == 0 ? 1.0f : 2.0f) * metrics.border};
                picture.is_expected &=
                    fixture_count_rectangles(fixture, bar, fixture_color(fixture, ThemeColor::DiffRemovedMarker)) == 1;
                bar_count += 1;
            }
            hunk_index += 1;
        }
        bool is_in_hunk = hunk_index < hunk_count && hunks[hunk_index].document_first_line <= line &&
                          hunks[hunk_index].document_line_count > 0;
        if (line == document->line_count) {
            picture.is_expected &= !is_in_hunk;
            picture_read_line(&picture, {}, RowKind::Plain, 3, false);
            continue;
        }
        const TextLine *text_line = &document->lines[line];
        picture_read_line(&picture, text_line->content, is_in_hunk ? RowKind::Added : RowKind::Plain,
                          !is_in_hunk                             ? 3
                          : hunks[hunk_index].base_line_count > 0 ? 1
                                                                  : 0,
                          is_in_hunk && !text_line->has_newline);
    }
    // Every hunk that only removes lines got its bar.
    uint32_t removing_count = 0;
    for (uint32_t index = 0; index < hunk_count; index += 1) removing_count += hunks[index].document_line_count == 0 ? 1 : 0;
    picture.is_expected &= bar_count == removing_count;
    picture_end(&picture, hunks, hunk_count, bar_count);
    return picture.is_expected;
}

static void print_text(const char *name, String text) {
    printf("    %s \"", name);
    for (uint64_t offset = 0; offset < text.size; offset += 1) {
        uint8_t byte = text.data[offset];
        if (byte == '\n') {
            printf("\\n");
        } else if (byte == '\r') {
            printf("\\r");
        } else {
            printf("%c", byte);
        }
    }
    printf("\"\n");
}

static void test_random_pairs() {
    uint64_t seed = 0x66696C6520656E64ull;
    for (uint32_t index = 0; index < PAIR_COUNT; index += 1) {
        // Both texts of a pair have the same line terminator: lines are compared without it
        // (text/line_hash.h), which is not what git does for texts that differ in it.
        bool has_carriage_returns = index % 5 == 4;
        pairs[index].base = text_create(&seed, has_carriage_returns);
        pairs[index].document = text_create(&seed, has_carriage_returns);
        // Now and then the same text with another end, or the same text.
        if (index % 4 == 1) {
            pairs[index].document = pairs[index].base;
            if (index % 8 == 1 && pairs[index].base.line_count > 0) {
                Text *document = &pairs[index].document;
                TextLine *last_line = &document->lines[document->line_count - 1];
                uint64_t terminator_size = has_carriage_returns ? 2 : 1;
                if (last_line->has_newline && last_line->content.size > 0) {
                    document->bytes.size -= terminator_size;
                    last_line->has_newline = false;
                    document->has_empty_last_line = false;
                } else if (!last_line->has_newline) {
                    StringBuilder bytes = string_builder_create(document->bytes.size + 2, &arena);
                    string_builder_append(&bytes, document->bytes);
                    string_builder_append(&bytes, has_carriage_returns ? string_literal("\r\n") : string_literal("\n"));
                    uint64_t content_offset = (uint64_t)(last_line->content.data - document->bytes.data);
                    document->bytes = string_builder_string(&bytes);
                    last_line->content =
                        string_slice(document->bytes, content_offset, content_offset + last_line->content.size);
                    last_line->has_newline = true;
                    document->has_empty_last_line = true;
                }
            }
        }
    }
    pairs_ask_git();

    uint32_t differing_count = 0;
    uint32_t words_count = 0;
    uint32_t same_hunk_count = 0;
    for (uint32_t index = 0; index < PAIR_COUNT; index += 1) {
        const Pair *pair = &pairs[index];
        Fixture fixture = {};
        fixture_create(&fixture, index % 3 == 2 ? 2.0f : 1.0f, pair->document.bytes, Language::PlainText);
        fixture_set_base(&fixture, pair->base.bytes);
        fixture_show_from_the_top(&fixture);

        DiffHunk hunks[2 * LINE_CAPACITY];
        bool is_expected = false;
        uint32_t hunk_count = check_picture_with_ghost_rows(&fixture, pair, UINT32_MAX, UINT32_MAX, hunks, &is_expected);
        CHECK(is_expected);
        bool are_all_expected = is_expected;
        differing_count += hunk_count > 0 ? 1 : 0;
        words_count += pair->git.is_base_newline_missing || pair->git.is_document_newline_missing ? 1 : 0;
        same_hunk_count += hunk_count == pair->git.hunk_count ? 1 : 0;

        fixture.settings.should_show_ghost_rows = false;
        fixture_show_from_the_top(&fixture);
        is_expected = check_picture_without_ghost_rows(&fixture, pair, hunks, hunk_count);
        CHECK(is_expected);
        are_all_expected &= is_expected;

        // Soft wrap in a viewport of twelve cells: the long lines take three and two rows, and the
        // second of these two is full, so that its words stand outside the viewport. The line of
        // three words has two rows that end early, where words would show if they were drawn there.
        fixture.settings.should_show_ghost_rows = true;
        fixture.settings.should_wrap_lines = true;
        fixture.rectangle.width = fixture.geometry.viewport.x + (float)NARROW_CELL_COUNT * fixture.ui.metrics.cell_width +
                                  (fixture.rectangle.width - fixture.geometry.viewport.x - fixture.geometry.viewport.width);
        fixture_show_from_the_top(&fixture);
        CHECK(fixture.geometry.viewport_cell_count == NARROW_CELL_COUNT);
        DiffHunk wrapped_hunks[2 * LINE_CAPACITY];
        uint32_t wrapped_hunk_count =
            check_picture_with_ghost_rows(&fixture, pair, WRAP_CELL_COUNT, NARROW_CELL_COUNT, wrapped_hunks, &is_expected);
        CHECK(is_expected && wrapped_hunk_count == hunk_count);
        are_all_expected &= is_expected;
        if (!are_all_expected) {
            printf("  pair %u: git removes %u and adds %u lines in %u hunks, newline missing: base %d, document %d\n", index,
                   pair->git.removed_count, pair->git.added_count, pair->git.hunk_count, pair->git.is_base_newline_missing,
                   pair->git.is_document_newline_missing);
            print_text("base    ", pair->base.bytes);
            print_text("document", pair->document.bytes);
        }
        fixture_destroy(&fixture);
    }
    printf("%u pairs: %u differ, %u with a missing newline in a hunk, %u with as many hunks as git\n", PAIR_COUNT,
           differing_count, words_count, same_hunk_count);
    CHECK(differing_count > PAIR_COUNT / 2 && words_count > PAIR_COUNT / 4);
}

// Between an edit and the frame in which the diff has followed it, a hunk can lie over the empty
// last line of the document: that is no line without a newline, and no words stand behind it.
static void test_frame_before_follow() {
    Fixture fixture = {};
    fixture_create(&fixture, 1.0f, string_literal("one\ntwo"), Language::PlainText);
    fixture_set_base(&fixture, string_literal("one\n"));
    Color escape_background = fixture_color(&fixture, ThemeColor::EscapeBackground);
    fixture_frame(&fixture);
    CHECK(fixture.diff.hunks.count == 1 && fixture_count_color(&fixture, escape_background) == 1);

    DocumentEdit edit = {4, 3, {}};
    CHECK(document_apply_edits(&fixture.document, &edit, 1, 1));
    view_follow_document(&fixture.view, &fixture.document);
    fixture_frame(&fixture);
    CHECK(fixture_count_color(&fixture, escape_background) == 0);
    CHECK(count_glyphs_of_color(&fixture, fixture_color(&fixture, ThemeColor::EscapeText)) == 0);

    document_diff_follow(&fixture.diff, &fixture.document);
    fixture_frame(&fixture);
    CHECK(fixture.diff.hunks.count == 0 && fixture_count_color(&fixture, escape_background) == 0);
    fixture_destroy(&fixture);
}

int32_t main() {
    arena = arena_create(64 << 20);
    String user_directory = test_user_directory_create(&arena);
    directory = test_directory_create(&arena);
    test_git_environment_set(user_directory);
    test_random_pairs();
    test_frame_before_follow();
    test_directory_remove(directory);
    test_directory_remove(user_directory);
    arena_destroy(&arena);
    return test_finish("app_editor_area_file_ends");
}
