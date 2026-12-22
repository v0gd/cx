#include <cstdio>

#include "base/memory.h"
#include "base/string.h"
#include "diff/diff.h"
#include "test.h"

// The three steps of diff.h run one after the other over two versions of a source file, as the
// editor runs them: diff_lines over the hashes of all lines, diff_pair_lines over each hunk,
// diff_intraline over each pair. What comes out is checked against what each step promises and
// against the picture a person expects to see.

static const char *const BASE_TEXT[] = {
    "#include \"view/view.h\"",
    "",
    "#include \"text/document.h\"",
    "",
    "// Moves the caret of every selection one line up.",
    "static void view_move_carets_up(View *view, const Document *document) {",
    "    for (uint32_t index = 0; index < view->selection_count; index += 1) {",
    "        Selection *selection = &view->selections[index];",
    "        uint64_t line = document_line_of_offset(document, selection->caret_offset);",
    "        if (line == 0) continue;",
    "        selection->caret_offset = document_line_range(document, line - 1).start_offset;",
    "        selection->anchor_offset = selection->caret_offset;",
    "    }",
    "}",
    "",
    "static uint32_t view_row_count(const View *view) {",
    "    uint32_t count = 0;",
    "    for (uint32_t i = 0; i < view->segment_count; i++) {",
    "        count += view->segments[i].row_count;",
    "    }",
    "    return count;",
    "}",
    "",
    "bool view_scroll_to_caret(View *view) {",
    "    uint32_t row = view_caret_row(view);",
    "    if (row < view->first_row) {",
    "        view->first_row = row;",
    "        return true;",
    "    }",
    "",
    "    if (row >= view->first_row + view->visible_row_count) {",
    "        view->first_row = row - view->visible_row_count + 1;",
    "        return true;",
    "    }",
    "    return false;",
    "}",
    "",
    "static void view_report(const View *view) {",
    "    for (uint32_t index = 0; index < view->selection_count; index += 1) {",
    "        printf(\"%llu\\n\", view->selections[index].caret_offset);",
    "    }",
    "}",
    "",
    "void view_destroy(View *view) {",
    "    array_destroy(&view->selections);",
    "    array_destroy(&view->segments);",
    "    *view = {};",
    "}",
};

static const char *const DOCUMENT_TEXT[] = {
    "#include \"view/view.h\"",
    "",
    "#include \"base/memory.h\"",
    "#include \"text/document.h\"",
    "",
    "// Moves the caret of every selection `line_count` lines up.",
    "static void view_move_carets_up(View *view, const Document *document, uint64_t line_count) {",
    "    for (uint32_t index = 0; index < view->selection_count; index += 1) {",
    "        Selection *selection = &view->selections[index];",
    "        uint64_t line = document_line_of_offset(document, selection->caret_offset);",
    "        if (line < line_count) continue;",
    "        selection->caret_offset = document_line_range(document, line - line_count).start_offset;",
    "        if (!view->is_selecting) selection->anchor_offset = selection->caret_offset;",
    "    }",
    "}",
    "",
    "static uint64_t view_row_count(const View *view) {",
    "    uint64_t row_count = 0;",
    "    for (uint32_t index = 0; index < view->segment_count; index += 1) {",
    "        row_count += view->segments[index].row_count;",
    "    }",
    "    return row_count;",
    "}",
    "",
    "bool view_scroll_to_caret(View *view) {",
    "    uint64_t row = view_caret_row(view);",
    "    uint64_t margin = minimum<uint64_t>(view->scroll_margin, view->visible_row_count / 2);",
    "    if (row < view->first_row + margin) {",
    "        view->first_row = row > margin ? row - margin : 0;",
    "        return true;",
    "    }",
    "    ",
    "    if (row + margin >= view->first_row + view->visible_row_count) {",
    "        view->first_row = row + margin + 1 - view->visible_row_count;",
    "        return true;",
    "    }",
    "    return false;",
    "}",
    "",
    "void view_destroy(View *view) {",
    "    array_destroy(&view->segments);",
    "    array_destroy(&view->selections);",
    "    array_destroy(&view->rows);",
    "    *view = {};",
    "}",
};

// One line of the picture per line of a hunk: "-" a base line without a pair, "+" a document line
// without one, "~" and ">" the base line and the document line of a pair with their ranges in
// brackets.
static const char *const EXPECTED_PICTURE =
    "@@ 2,0 2,1\n"
    "+ #include \"base/memory.h\"\n"
    "@@ 4,2 5,2\n"
    "~ // Moves the caret of every selection [one ]line up.\n"
    "> // Moves the caret of every selection [`]line[_count` lines] up.\n"
    "~ static void view_move_carets_up(View *view, const Document *document) {\n"
    "> static void view_move_carets_up(View *view, const Document *document[, uint64_t line_count]) {\n"
    "@@ 9,3 10,3\n"
    "~         if (line [==] [0]) continue;\n"
    ">         if (line [<] [line_count]) continue;\n"
    "~         selection->caret_offset = document_line_range(document, line - [1]).start_offset;\n"
    ">         selection->caret_offset = document_line_range(document, line - [line_count]).start_offset;\n"
    "~         selection->anchor_offset = selection->caret_offset;\n"
    ">         [if (!view->is_selecting) ]selection->anchor_offset = selection->caret_offset;\n"
    "@@ 15,4 16,4\n"
    "~ static uint[32]_t view_row_count(const View *view) {\n"
    "> static uint[64]_t view_row_count(const View *view) {\n"
    "~     uint[32]_t count = 0;\n"
    ">     uint[64]_t [row_]count = 0;\n"
    "~     for (uint32_t [i] = 0; [i] < view->segment_count; [i]+[+]) {\n"
    ">     for (uint32_t [index] = 0; [index] < view->segment_count; [index ]+[= 1]) {\n"
    "~         count += view->segments[[i]].row_count;\n"
    ">         [row_]count += view->segments[[index]].row_count;\n"
    "@@ 20,1 21,1\n"
    "~     return count;\n"
    ">     return [row_]count;\n"
    "@@ 24,3 25,4\n"
    "~     uint[32]_t row = view_caret_row(view);\n"
    ">     uint[64]_t row = view_caret_row(view);\n"
    "+     uint64_t margin = minimum<uint64_t>(view->scroll_margin, view->visible_row_count / 2);\n"
    "~     if (row < view->first_row) {\n"
    ">     if (row < view->first_row[ + margin]) {\n"
    "~         view->first_row = row;\n"
    ">         view->first_row = row[ > margin ? row - margin : 0];\n"
    "@@ 29,3 31,3\n"
    "~ \n"
    "> [    ]\n"
    "~     if (row >= view->first_row + view->visible_row_count) {\n"
    ">     if (row [+ margin ]>= view->first_row + view->visible_row_count) {\n"
    "~         view->first_row = row - view->visible_row_count[ + 1];\n"
    ">         view->first_row = row [+ margin + 1 ]- view->visible_row_count;\n"
    "@@ 37,6 39,0\n"
    "- static void view_report(const View *view) {\n"
    "-     for (uint32_t index = 0; index < view->selection_count; index += 1) {\n"
    "-         printf(\"%llu\\n\", view->selections[index].caret_offset);\n"
    "-     }\n"
    "- }\n"
    "- \n"
    "@@ 44,0 40,1\n"
    "+     array_destroy(&view->segments);\n"
    "@@ 45,1 42,1\n"
    "~     array_destroy(&view->[segments]);\n"
    ">     array_destroy(&view->[rows]);\n";

constexpr uint32_t BASE_LINE_COUNT = sizeof(BASE_TEXT) / sizeof(BASE_TEXT[0]);
constexpr uint32_t DOCUMENT_LINE_COUNT = sizeof(DOCUMENT_TEXT) / sizeof(DOCUMENT_TEXT[0]);

static void picture_append_line(StringBuilder *picture, uint8_t sign, String line, const ByteRange *ranges,
                                uint32_t range_count) {
    string_builder_append_byte(picture, sign);
    string_builder_append_byte(picture, ' ');
    uint32_t offset = 0;
    for (uint32_t index = 0; index < range_count; index += 1) {
        ByteRange range = ranges[index];
        string_builder_append(picture, {line.data + offset, range.start_offset - offset});
        string_builder_append_byte(picture, '[');
        string_builder_append(picture, {line.data + range.start_offset, range.end_offset - range.start_offset});
        string_builder_append_byte(picture, ']');
        offset = range.end_offset;
    }
    string_builder_append(picture, {line.data + offset, line.size - offset});
    string_builder_append_byte(picture, '\n');
}

// Ranges ascend, lie inside the line and do not touch; copies the bytes outside of them to `rest`.
static bool ranges_take_rest(String line, const ByteRange *ranges, uint32_t range_count, StringBuilder *rest) {
    uint32_t offset = 0;
    for (uint32_t index = 0; index < range_count; index += 1) {
        if (ranges[index].start_offset >= ranges[index].end_offset || ranges[index].end_offset > line.size) return false;
        if (index > 0 && ranges[index].start_offset <= offset) return false;
        string_builder_append(rest, {line.data + offset, ranges[index].start_offset - offset});
        offset = ranges[index].end_offset;
    }
    string_builder_append(rest, {line.data + offset, line.size - offset});
    return true;
}

static void test_two_versions_of_a_file() {
    Arena arena = arena_create(1ull << 20);
    Arena lines_scratch = arena_create((BASE_LINE_COUNT + DOCUMENT_LINE_COUNT) * DIFF_SCRATCH_SIZE_PER_LINE);
    Arena pairing_scratch = arena_create(DIFF_PAIRING_SCRATCH_SIZE);
    Arena intraline_arena = arena_create(DIFF_INTRALINE_ARENA_SIZE);
    Array<DiffHunk> hunks = array_create<DiffHunk>(BASE_LINE_COUNT + DOCUMENT_LINE_COUNT);

    String base_lines[BASE_LINE_COUNT];
    String document_lines[DOCUMENT_LINE_COUNT];
    uint64_t base_hashes[BASE_LINE_COUNT];
    uint64_t document_hashes[DOCUMENT_LINE_COUNT];
    for (uint32_t index = 0; index < BASE_LINE_COUNT; index += 1) {
        base_lines[index] = string_from_c_string(BASE_TEXT[index]);
        base_hashes[index] = hash_bytes(base_lines[index].data, base_lines[index].size);
    }
    for (uint32_t index = 0; index < DOCUMENT_LINE_COUNT; index += 1) {
        document_lines[index] = string_from_c_string(DOCUMENT_TEXT[index]);
        document_hashes[index] = hash_bytes(document_lines[index].data, document_lines[index].size);
    }

    CHECK(diff_lines(base_hashes, BASE_LINE_COUNT, document_hashes, DOCUMENT_LINE_COUNT, UINT64_MAX, &lines_scratch, &hunks,
                     nullptr));
    CHECK(lines_scratch.used_size == 0);

    StringBuilder picture = string_builder_create(64 * 1024, &arena);
    uint64_t base_line = 0;
    uint64_t document_line = 0;
    for (uint64_t hunk_index = 0; hunk_index < hunks.count; hunk_index += 1) {
        DiffHunk hunk = hunks.items[hunk_index];
        // Between the hunks the two versions hold the same lines.
        bool is_in_order = hunk.base_first_line >= base_line && hunk.document_first_line >= document_line &&
                           hunk.base_first_line - base_line == hunk.document_first_line - document_line &&
                           hunk.base_first_line + hunk.base_line_count <= BASE_LINE_COUNT &&
                           hunk.document_first_line + hunk.document_line_count <= DOCUMENT_LINE_COUNT;
        CHECK(is_in_order);
        if (!is_in_order) break;
        for (; base_line < hunk.base_first_line; base_line += 1, document_line += 1) {
            CHECK(string_equals(base_lines[base_line], document_lines[document_line]));
        }
        base_line += hunk.base_line_count;
        document_line += hunk.document_line_count;

        string_builder_append(&picture, string_literal("@@ "));
        string_builder_append_uint64(&picture, hunk.base_first_line);
        string_builder_append_byte(&picture, ',');
        string_builder_append_uint64(&picture, hunk.base_line_count);
        string_builder_append_byte(&picture, ' ');
        string_builder_append_uint64(&picture, hunk.document_first_line);
        string_builder_append_byte(&picture, ',');
        string_builder_append_uint64(&picture, hunk.document_line_count);
        string_builder_append_byte(&picture, '\n');

        const String *hunk_base_lines = base_lines + hunk.base_first_line;
        const String *hunk_document_lines = document_lines + hunk.document_first_line;
        uint32_t hunk_base_line_count = (uint32_t)hunk.base_line_count;
        uint32_t hunk_document_line_count = (uint32_t)hunk.document_line_count;
        DiffLinePair pairs[BASE_LINE_COUNT];
        uint32_t pair_count = diff_pair_lines(hunk_base_lines, hunk_base_line_count, hunk_document_lines,
                                              hunk_document_line_count, &pairing_scratch, pairs, BASE_LINE_COUNT);
        CHECK(pairing_scratch.used_size == 0);
        CHECK(pair_count <= hunk_base_line_count && pair_count <= hunk_document_line_count);

        uint32_t hunk_base_line = 0;
        uint32_t hunk_document_line = 0;
        for (uint32_t pair_index = 0; pair_index <= pair_count; pair_index += 1) {
            uint32_t pair_base_line = pair_index < pair_count ? pairs[pair_index].base_line : hunk_base_line_count;
            uint32_t pair_document_line =
                pair_index < pair_count ? pairs[pair_index].document_line : hunk_document_line_count;
            bool is_ascending = pair_base_line >= hunk_base_line && pair_base_line <= hunk_base_line_count &&
                                pair_document_line >= hunk_document_line && pair_document_line <= hunk_document_line_count;
            CHECK(is_ascending);
            if (!is_ascending) break;
            for (; hunk_base_line < pair_base_line; hunk_base_line += 1) {
                picture_append_line(&picture, '-', hunk_base_lines[hunk_base_line], nullptr, 0);
            }
            for (; hunk_document_line < pair_document_line; hunk_document_line += 1) {
                picture_append_line(&picture, '+', hunk_document_lines[hunk_document_line], nullptr, 0);
            }
            if (pair_index == pair_count) break;

            String pair_base = hunk_base_lines[pair_base_line];
            String pair_document = hunk_document_lines[pair_document_line];
            IntralineDiff diff = {};
            CHECK(diff_intraline(pair_base, pair_document, &intraline_arena, &diff));
            CHECK(intraline_arena.used_size == (diff.base_range_count + diff.document_range_count) * sizeof(ByteRange));
            // What the ranges leave of the base line is what they leave of the document line.
            uint64_t arena_mark = arena.used_size;
            StringBuilder base_rest = string_builder_create(pair_base.size + 1, &arena);
            StringBuilder document_rest = string_builder_create(pair_document.size + 1, &arena);
            CHECK(ranges_take_rest(pair_base, diff.base_ranges, diff.base_range_count, &base_rest));
            CHECK(ranges_take_rest(pair_document, diff.document_ranges, diff.document_range_count, &document_rest));
            CHECK(string_equals(string_builder_string(&base_rest), string_builder_string(&document_rest)));
            arena_rewind(&arena, arena_mark);
            picture_append_line(&picture, '~', pair_base, diff.base_ranges, diff.base_range_count);
            picture_append_line(&picture, '>', pair_document, diff.document_ranges, diff.document_range_count);
            arena_rewind(&intraline_arena, 0);
            hunk_base_line = pair_base_line + 1;
            hunk_document_line = pair_document_line + 1;
        }
    }
    CHECK(BASE_LINE_COUNT - base_line == DOCUMENT_LINE_COUNT - document_line);
    for (; base_line < BASE_LINE_COUNT && document_line < DOCUMENT_LINE_COUNT; base_line += 1, document_line += 1) {
        CHECK(string_equals(base_lines[base_line], document_lines[document_line]));
    }

    bool is_expected_picture = string_equals(string_builder_string(&picture), string_from_c_string(EXPECTED_PICTURE));
    CHECK(is_expected_picture);
    if (!is_expected_picture) {
        String text = string_builder_string(&picture);
        fprintf(stderr, "the picture is:\n%.*s", (int32_t)text.size, (const char *)text.data);
    }

    array_destroy(&hunks);
    arena_destroy(&intraline_arena);
    arena_destroy(&pairing_scratch);
    arena_destroy(&lines_scratch);
    arena_destroy(&arena);
}

int32_t main() {
    test_two_versions_of_a_file();
    return test_finish("diff_steps");
}
