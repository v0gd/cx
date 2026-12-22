#include <cstdio>
#include <cstring>

#include "base/string.h"
#include "test.h"
#include "view/layout.h"

// Soft wrap at the narrowest widths, checked from the sentences of layout.h alone: at every wrap
// width from 1 to 20 cells and every tab width, the rows of random lines (clusters of two cells,
// tab characters, escapes of 2, 4 and 6 digits, words longer than a row) cover their line without
// a gap, none has more cells than the wrap width or than the six cells of the widest cluster, none
// ends earlier than it must, and a segment never has more than SEGMENT_STRIDE rows. The cost of
// laying out a segment is measured at the narrowest width against a width of 80 cells.

// The cells of an escape of 6 digits: rows are never narrower, and from here on they are as wide
// as the wrap width says.
constexpr uint32_t NARROWEST_CELL_COUNT = 6;

static uint32_t counted_wrap_cell_count(uint32_t wrap_cell_count) {
    return maximum(wrap_cell_count, NARROWEST_CELL_COUNT);
}

struct RowMeasure {
    uint32_t cell_count;
    uint32_t cluster_count;
    bool has_tab_character;
};

// The cells of `text` laid out from the start of a row, cluster by cluster.
static RowMeasure measure(const Layout *layout, String text) {
    RowMeasure result = {};
    for (uint64_t offset = 0; offset < text.size;) {
        Cluster cluster = cluster_next(text.data + offset, text.size - offset);
        result.cell_count += layout_cluster_cell_count(layout, cluster, result.cell_count);
        result.cluster_count += 1;
        result.has_tab_character |= cluster.kind == ClusterKind::TabCharacter;
        offset += cluster.size;
    }
    return result;
}

static uint8_t document_text[1 << 20];
static RowIterator iterator;

struct RowCounts {
    uint64_t row_count;
    uint64_t full_row_count;       // rows with exactly the wrap width
    uint32_t widest_cell_count;
    uint32_t largest_segment_row_count;
};

// Walks every row of the document and checks what holds for each. `text` is the document's bytes.
static RowCounts check_rows(const Layout *layout, String text) {
    RowCounts counts = {};
    uint32_t wrap_cell_count = counted_wrap_cell_count(layout->wrap_cell_count);
    row_iterator_set(&iterator, layout, {0, 0, 0, false});
    uint64_t expected_start_offset = 0;
    bool is_first_row = true;
    Row previous_row = {};
    Row row_before_previous = {};
    bool has_previous_row = false;
    bool is_expected = true;
    do {
        Row row = iterator.row;
        counts.row_count += 1;
        counts.largest_segment_row_count = maximum(counts.largest_segment_row_count, iterator.segment_row_count);
        // Rows follow each other without a gap; between two lines lies exactly the line terminator.
        if (row.is_line_start && !is_first_row) {
            bool has_carriage_return = expected_start_offset < text.size && text.data[expected_start_offset] == '\r' &&
                                       expected_start_offset + 1 < text.size && text.data[expected_start_offset + 1] == '\n';
            expected_start_offset += has_carriage_return ? 2 : 1;
            is_expected &= text.data[expected_start_offset - 1] == '\n';
        }
        is_expected &= row.start_offset == expected_start_offset && row.end_offset >= row.start_offset;
        is_expected &= row.end_offset <= text.size;
        if (!is_expected) break;
        String row_text = string_slice(text, row.start_offset, row.end_offset);
        is_expected &= string_find_byte(row_text, '\n', 0) == INVALID_OFFSET;
        RowMeasure cells = measure(layout, row_text);
        is_expected &= cells.cell_count <= wrap_cell_count;
        is_expected &= cells.cluster_count > 0 || (row.is_line_start && row.is_line_end);
        counts.widest_cell_count = maximum(counts.widest_cell_count, cells.cell_count);
        counts.full_row_count += cells.cell_count == wrap_cell_count ? 1 : 0;
        // A row ends because a cluster does not fit, and that cluster stands in the next row or
        // starts the one behind it (a row ends at the last place where it may, layout.h): so the
        // last two rows of a segment do not fit into one row together, and neither do three rows
        // that follow each other. A tab character is as wide as its place in the row makes it, so
        // rows with one are left out.
        bool is_same_segment = has_previous_row && previous_row.position.line == row.position.line &&
                               previous_row.position.segment == row.position.segment;
        if (is_same_segment && row.position.row + 1 == iterator.segment_row_count) {
            RowMeasure both = measure(layout, string_slice(text, previous_row.start_offset, row.end_offset));
            if (!both.has_tab_character) is_expected &= both.cell_count > wrap_cell_count;
        }
        if (is_same_segment && row.position.row >= 2) {
            RowMeasure three = measure(layout, string_slice(text, row_before_previous.start_offset, row.end_offset));
            if (!three.has_tab_character) is_expected &= three.cell_count > wrap_cell_count;
        }
        row_before_previous = previous_row;
        previous_row = row;
        has_previous_row = true;
        expected_start_offset = row.end_offset;
        is_first_row = false;
    } while (row_iterator_next(&iterator));
    is_expected &= expected_start_offset == text.size;
    is_expected &= counts.largest_segment_row_count <= SEGMENT_STRIDE;
    CHECK(is_expected);
    if (!is_expected) {
        printf("  wrap width %u, tab width %u: row %llu at offset %llu\n", layout->wrap_cell_count, layout->tab_width,
               (unsigned long long)counts.row_count, (unsigned long long)expected_start_offset);
    }
    return counts;
}

static uint64_t append(uint64_t size, const char *bytes) {
    uint64_t added_size = strlen(bytes);
    ASSERT(size + added_size <= sizeof(document_text));
    memcpy(document_text + size, bytes, added_size);
    return size + added_size;
}

static void test_random_lines() {
    static const char *const atoms[] = {
        "a",
        "word",
        "a_word_longer_than_any_narrow_row",
        " ",
        "  ",
        "\t",
        "\t\t",
        "-",
        ".",
        "\xE6\x97\xA5",          // two cells
        "\xF0\x9F\x99\x82",      // two cells
        "e\xCC\x81",             // one cell, two code points
        "\x01",                  // an escape of 2 digits
        "\xFF",                  // an invalid byte: 2 digits
        "\xC2\x85",              // a C1 control: 4 digits
        "\xE2\x80\xAE",          // an invisible code point: 4 digits
        "\xF4\x8F\xBF\xBF",      // a noncharacter above U+FFFF: 6 digits
        "\xF3\xA0\x80\x81",      // 6 digits
        "\r",                    // content unless a newline follows
        "\n",
        "\n",
        "\r\n",
    };
    static const uint32_t tab_widths[] = {1, 2, 3, 4, 8, 16, 100};
    uint64_t seed = 0x6E6172726F77ull;
    uint32_t widest_cell_counts[21] = {};
    for (uint32_t round = 0; round < 60; round += 1) {
        uint64_t size = 0;
        uint32_t atom_count = 1 + (uint32_t)(random_next(&seed) % 400);
        for (uint32_t index = 0; index < atom_count; index += 1) {
            size = append(size, atoms[random_next(&seed) % (sizeof(atoms) / sizeof(atoms[0]))]);
        }
        // Now and then one line longer than a segment.
        if (round % 10 == 0) {
            const char *atom = atoms[random_next(&seed) % 19];
            for (uint32_t index = 0; index < 12000; index += 1) size = append(size, atom);
        }
        Document document = {};
        String text = {document_text, size};
        ASSERT(document_create(&document, text, 0, nullptr));
        for (uint32_t wrap_cell_count = 1; wrap_cell_count <= 20; wrap_cell_count += 1) {
            Layout layout = {};
            layout.document = &document;
            layout.wrap_cell_count = wrap_cell_count;
            layout.tab_width = tab_widths[random_next(&seed) % 7];
            RowCounts counts = check_rows(&layout, text);
            widest_cell_counts[wrap_cell_count] = maximum(widest_cell_counts[wrap_cell_count], counts.widest_cell_count);
        }
        document_destroy(&document);
    }
    // Rows reach the width that is asked for at every width from the minimum on, and the minimum below it.
    for (uint32_t wrap_cell_count = 1; wrap_cell_count <= 20; wrap_cell_count += 1) {
        CHECK(widest_cell_counts[wrap_cell_count] == counted_wrap_cell_count(wrap_cell_count));
    }
}

// Lines of one kind of cluster, longer than a segment: how many rows a segment has at each width,
// counted by hand from the cells of the cluster.
static void test_rows_of_a_segment() {
    struct Kind {
        const char *name;
        const char *cluster;
        uint32_t cell_count;   // 0: a tab character
    };
    static const Kind kinds[] = {
        {"letters", "a", 1},
        {"clusters of two cells", "\xE6\x97\xA5", 2},
        {"escapes of 2 digits", "\x01", 2},
        {"escapes of 4 digits", "\xC2\x85", 4},
        {"escapes of 6 digits", "\xF4\x8F\xBF\xBF", 6},
        {"tab characters", "\t", 0},
    };
    for (const Kind &kind : kinds) {
        uint64_t size = 0;
        uint32_t cluster_size = (uint32_t)strlen(kind.cluster);
        for (uint32_t index = 0; index < 3 * SEGMENT_SIZE_LIMIT / cluster_size; index += 1)
            size = append(size, kind.cluster);
        Document document = {};
        String text = {document_text, size};
        ASSERT(document_create(&document, text, 0, nullptr));
        for (uint32_t wrap_cell_count = 1; wrap_cell_count <= 20; wrap_cell_count += 1) {
            Layout layout = {};
            layout.document = &document;
            layout.wrap_cell_count = wrap_cell_count;
            layout.tab_width = 8;
            uint32_t width = counted_wrap_cell_count(wrap_cell_count);
            RowCounts counts = check_rows(&layout, text);
            row_iterator_set(&iterator, &layout, {0, 0, 0, false});
            uint32_t segment_size = (uint32_t)(iterator.segment_row_offsets[iterator.segment_row_count]);
            uint32_t cluster_count = segment_size / cluster_size;
            uint32_t clusters_per_row = kind.cell_count == 0 ? (width + 7) / 8 : width / kind.cell_count;
            // A tab character behind the last tab stop of a row takes the cells that are left.
            if (kind.cell_count == 0 && width % 8 != 0 && width > 8) clusters_per_row = width / 8 + 1;
            if (kind.cell_count == 0 && width < 8) clusters_per_row = 1;
            uint32_t expected_row_count = (cluster_count + clusters_per_row - 1) / clusters_per_row;
            bool is_expected = iterator.segment_row_count == expected_row_count && expected_row_count <= SEGMENT_STRIDE;
            CHECK(is_expected);
            if (!is_expected) {
                printf("  %s at wrap width %u: %u rows in a segment of %u clusters, expected %u\n", kind.name,
                       wrap_cell_count, iterator.segment_row_count, cluster_count, expected_row_count);
            }
            CHECK(counts.largest_segment_row_count <= SEGMENT_STRIDE);
        }
        document_destroy(&document);
    }
    // The stated worst case: one row for each byte of a segment of tab characters, at every width
    // up to the tab width.
    uint64_t size = 0;
    for (uint32_t index = 0; index < 2 * SEGMENT_SIZE_LIMIT; index += 1) size = append(size, "\t");
    Document document = {};
    ASSERT(document_create(&document, {document_text, size}, 0, nullptr));
    for (uint32_t wrap_cell_count = 1; wrap_cell_count <= 20; wrap_cell_count += 1) {
        Layout layout = {};
        layout.document = &document;
        layout.wrap_cell_count = wrap_cell_count;
        layout.tab_width = 100;
        row_iterator_set(&iterator, &layout, {0, 0, 0, false});
        CHECK(iterator.segment_row_count == SEGMENT_STRIDE);
    }
    document_destroy(&document);
}

// Laying out one segment costs the same at the narrowest width as at 80 cells: the processor time
// of the cheapest of 30 calls, for the kinds of text that give the most rows.
static void test_cost_of_a_segment() {
    static const char *const names[] = {"letters", "words", "tab characters", "escapes of 6 digits", "two cells"};
    static const char *const atoms[] = {"a", "word and ", "\t", "\xF4\x8F\xBF\xBF", "\xE6\x97\xA5"};
    for (uint32_t kind = 0; kind < 5; kind += 1) {
        uint64_t size = 0;
        while (size < 2 * SEGMENT_SIZE_LIMIT) size = append(size, atoms[kind]);
        Document document = {};
        ASSERT(document_create(&document, {document_text, size}, 0, nullptr));
        uint64_t nanoseconds[3] = {UINT64_MAX, UINT64_MAX, UINT64_MAX};
        uint32_t row_counts[3] = {};
        static const uint32_t wrap_cell_counts[3] = {1, 16, 80};
        for (uint32_t width = 0; width < 3; width += 1) {
            Layout layout = {};
            layout.document = &document;
            layout.wrap_cell_count = wrap_cell_counts[width];
            layout.tab_width = 100;
            for (uint32_t repetition = 0; repetition < 30; repetition += 1) {
                uint64_t start_nanoseconds = test_thread_time_nanoseconds();
                // Another segment each time, so that nothing is remembered.
                row_iterator_set(&iterator, &layout, {0, repetition % 2, 0, false});
                nanoseconds[width] = minimum(nanoseconds[width], test_thread_time_nanoseconds() - start_nanoseconds);
            }
            row_counts[width] = iterator.segment_row_count;
        }
        printf("%-20s one segment: %5u rows in %6.1f us at the narrowest width, %5u rows in %6.1f us at 16 cells, "
               "%5u rows in %6.1f us at 80 cells\n",
               names[kind], row_counts[0], (double)nanoseconds[0] / 1e3, row_counts[1], (double)nanoseconds[1] / 1e3,
               row_counts[2], (double)nanoseconds[2] / 1e3);
        // The same order of work at every width: never more than three times the wider ones.
        CHECK(nanoseconds[0] <= 3 * maximum(nanoseconds[1], nanoseconds[2]) + 20000);
        document_destroy(&document);
    }
}

int32_t main() {
    test_random_lines();
    test_rows_of_a_segment();
    test_cost_of_a_segment();
    return test_finish("view_narrow_wrap");
}
