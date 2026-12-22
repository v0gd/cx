#include "file_test_helpers.h"

constexpr uint64_t TEST_ARENA_SIZE = 256ull << 20;
// What every caller without a limit of its own passes.
constexpr uint64_t NO_SIZE_LIMIT = UINT64_MAX;

static bool text_is_plain(const FileText *text) {
    return text->encoding == FileEncoding::Utf8 && !text->has_byte_order_mark && !text->is_unconverted;
}

static void test_decode_keeps_bytes() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    Arena decode_arena = arena_create(1 << 20);

    uint8_t every_byte[256];
    for (uint32_t value = 0; value < 256; value += 1) every_byte[value] = (uint8_t)value;
    FileText text = {};
    CHECK(file_text_decode({every_byte, sizeof(every_byte)}, &decode_arena, &text, nullptr) == FileResult::Ok);
    CHECK(text.bytes.data == every_byte && text.bytes.size == sizeof(every_byte));
    CHECK(text_is_plain(&text) && !text.is_valid_utf8);
    CHECK(decode_arena.used_size == 0);

    CHECK(file_text_decode({}, &decode_arena, &text, nullptr) == FileResult::Ok);
    CHECK(text.bytes.size == 0 && text_is_plain(&text) && text.is_valid_utf8);
    CHECK(text.line_terminator == LineTerminator::LineFeed && !text.has_mixed_line_terminators);

    const uint64_t first_seed = 0x10AD0001;
    uint64_t seed = first_seed;
    uint64_t arena_used_size = files.arena.used_size;
    uint64_t valid_count = 0;
    for (uint64_t round = 0; round < 600; round += 1) {
        uint64_t failure_count_before = test_failure_count;
        arena_rewind(&files.arena, arena_used_size);
        uint64_t kind = round % 4;
        String bytes = {};
        if (kind == 0) {
            bytes = test_random_bytes(&files.arena, random_next(&seed) % 5000, &seed);
        } else {
            // Valid text, as it is, with one byte changed, or cut off at any byte.
            bytes = test_random_text(&files.arena, random_next(&seed) % 2000, false, &seed).utf8;
            uint8_t *changed = (uint8_t *)(uintptr_t)bytes.data;
            if (kind == 2 && bytes.size > 0) changed[random_next(&seed) % bytes.size] = (uint8_t)random_next(&seed);
            if (kind == 3) bytes.size = random_next(&seed) % (bytes.size + 1);
        }
        // Marks at the start are the subject of other tests.
        if (bytes.size > 0 && (bytes.data[0] == 0xEF || bytes.data[0] >= 0xFE || bytes.data[0] == 0)) {
            ((uint8_t *)(uintptr_t)bytes.data)[0] = 'x';
        }
        CHECK(file_text_decode(bytes, &decode_arena, &text, nullptr) == FileResult::Ok);
        CHECK(text.bytes.data == bytes.data && text.bytes.size == bytes.size);
        CHECK(text_is_plain(&text));
        CHECK(text.is_valid_utf8 == test_utf8_is_valid(bytes));
        CHECK(decode_arena.used_size == 0);
        valid_count += text.is_valid_utf8 ? 1 : 0;
        test_report_round("test_decode_keeps_bytes", first_seed, round, failure_count_before);
    }
    // The rounds must have met both answers for the comparison with the oracle to mean anything.
    CHECK(valid_count > 100 && valid_count < 500);

    arena_destroy(&decode_arena);
    test_files_end(&files);
}

static void test_decode_utf8_byte_order_mark() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    Arena arena = arena_create(1 << 20);
    FileText text = {};

    String marked = string_literal("\xEF\xBB\xBFhello\n");
    CHECK(file_text_decode(marked, &arena, &text, nullptr) == FileResult::Ok);
    CHECK(text.bytes.data == marked.data + 3 && text.bytes.size == marked.size - 3);
    CHECK(text.encoding == FileEncoding::Utf8 && text.has_byte_order_mark && !text.is_unconverted && text.is_valid_utf8);

    String only_mark = string_literal("\xEF\xBB\xBF");
    CHECK(file_text_decode(only_mark, &arena, &text, nullptr) == FileResult::Ok);
    CHECK(text.bytes.size == 0 && text.has_byte_order_mark && text.is_valid_utf8);

    String cut_mark = string_literal("\xEF\xBB");
    CHECK(file_text_decode(cut_mark, &arena, &text, nullptr) == FileResult::Ok);
    CHECK(text.bytes.data == cut_mark.data && text.bytes.size == 2 && text_is_plain(&text) && !text.is_valid_utf8);

    // Only the first mark is one; a second is a character of the text.
    String two_marks = string_literal("\xEF\xBB\xBF\xEF\xBB\xBFx");
    CHECK(file_text_decode(two_marks, &arena, &text, nullptr) == FileResult::Ok);
    CHECK(text.bytes.data == two_marks.data + 3 && text.bytes.size == 4 && text.has_byte_order_mark && text.is_valid_utf8);

    String marked_invalid = string_literal("\xEF\xBB\xBF\xFF\xFE"
                                           "a");
    CHECK(file_text_decode(marked_invalid, &arena, &text, nullptr) == FileResult::Ok);
    CHECK(text.bytes.data == marked_invalid.data + 3 && text.bytes.size == 3);
    CHECK(text.encoding == FileEncoding::Utf8 && text.has_byte_order_mark && !text.is_unconverted && !text.is_valid_utf8);
    CHECK(arena.used_size == 0);

    arena_destroy(&arena);
    test_files_end(&files);
}

static void test_decode_utf16_converts() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    Arena decode_arena = arena_create(16 << 20);
    uint64_t arena_used_size = files.arena.used_size;

    for (uint32_t endian_index = 0; endian_index < 2; endian_index += 1) {
        bool is_big_endian = endian_index == 1;
        FileEncoding encoding = is_big_endian ? FileEncoding::Utf16BigEndian : FileEncoding::Utf16LittleEndian;
        const uint64_t first_seed = 0x16000000 + endian_index;
        uint64_t seed = first_seed;
        for (uint64_t round = 0; round < 150; round += 1) {
            uint64_t failure_count_before = test_failure_count;
            arena_rewind(&files.arena, arena_used_size);
            arena_rewind(&decode_arena, 0);
            uint64_t code_point_count = round < 4 ? round : random_next(&seed) % 3000;
            TestText sample = test_random_text(&files.arena, code_point_count, is_big_endian, &seed);
            FileText text = {};
            CHECK(file_text_decode(sample.utf16, &decode_arena, &text, nullptr) == FileResult::Ok);
            CHECK(text.encoding == encoding && text.has_byte_order_mark && !text.is_unconverted && text.is_valid_utf8);
            CHECK(string_equals(text.bytes, sample.utf8));
            CHECK(text.bytes.size == 0 || text.bytes.data < sample.utf16.data ||
                  text.bytes.data >= sample.utf16.data + sample.utf16.size);
            CHECK(decode_arena.used_size >= sample.utf8.size);
            test_report_round("test_decode_utf16_converts", first_seed, round, failure_count_before);
        }

        // The line terminator is that of the text, not of its UTF-16 bytes.
        uint8_t lines[64];
        uint64_t lines_size = test_utf16_append(lines, 0xFEFF, is_big_endian);
        const char *line_text = "a\r\nb\r\nc\n";
        for (uint64_t index = 0; line_text[index] != 0; index += 1) {
            lines_size += test_utf16_append(lines + lines_size, (uint8_t)line_text[index], is_big_endian);
        }
        FileText text = {};
        CHECK(file_text_decode({lines, lines_size}, &decode_arena, &text, nullptr) == FileResult::Ok);
        CHECK(string_equals(text.bytes, string_from_c_string(line_text)));
        CHECK(text.line_terminator == LineTerminator::CarriageReturnLineFeed && text.has_mixed_line_terminators);

        // A second oracle that shares nothing with this repository: the iconv program.
        arena_rewind(&files.arena, arena_used_size);
        uint64_t seed_for_program = 0x1C0A0000 + endian_index;
        uint8_t *utf16 = arena_allocate(&files.arena, 4000 * 4 + 2, 1);
        uint64_t utf16_size = test_utf16_append(utf16, 0xFEFF, is_big_endian);
        for (uint32_t index = 0; index < 4000; index += 1) {
            uint32_t code_point = test_random_code_point(&seed_for_program);
            // Programs disagree about a zero and about a mark inside the text; this one need not be asked.
            if (code_point == 0 || code_point == 0xFEFF) code_point = '?';
            utf16_size += test_utf16_append(utf16 + utf16_size, code_point, is_big_endian);
        }
        String path = test_path(&files, "utf16.txt");
        CHECK(test_file_write(path, {utf16, utf16_size}));
        StringBuilder command = string_builder_create(PATH_MAX + 64, &files.arena);
        string_builder_append(&command, string_literal("/usr/bin/iconv -f UTF-16 -t UTF-8 '"));
        string_builder_append(&command, path);
        string_builder_append(&command, string_literal("'"));
        String converted_by_program = {};
        int32_t status =
            test_command_run(string_builder_string(&command), &files.arena, 4000 * 4 + 16, &converted_by_program);
        CHECK(status == 0);
        arena_rewind(&decode_arena, 0);
        CHECK(file_text_decode({utf16, utf16_size}, &decode_arena, &text, nullptr) == FileResult::Ok);
        CHECK(text.encoding == encoding && string_equals(text.bytes, converted_by_program));
        CHECK(converted_by_program.size > 4000);
    }

    arena_destroy(&decode_arena);
    test_files_end(&files);
}

struct UnconvertedCase {
    const char *name;
    uint8_t bytes[12];
    uint64_t size;
};

static void test_decode_utf16_unconverted() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    Arena arena = arena_create(1 << 20);

    static const UnconvertedCase CASES[] = {
        {"little endian, high surrogate at the end", {0xFF, 0xFE, 0x41, 0x00, 0x00, 0xD8}, 6},
        {"little endian, low surrogate alone", {0xFF, 0xFE, 0x00, 0xDC, 0x41, 0x00}, 6},
        {"little endian, high surrogate before a letter", {0xFF, 0xFE, 0x00, 0xD8, 0x41, 0x00}, 6},
        {"little endian, two high surrogates", {0xFF, 0xFE, 0x00, 0xD8, 0x00, 0xD8, 0x00, 0xDC}, 8},
        {"little endian, odd size", {0xFF, 0xFE, 0x41, 0x00, 0x42}, 5},
        {"little endian, mark and one byte", {0xFF, 0xFE, 0x41}, 3},
        {"big endian, high surrogate at the end", {0xFE, 0xFF, 0x00, 0x41, 0xD8, 0x00}, 6},
        {"big endian, low surrogate alone", {0xFE, 0xFF, 0xDC, 0x00, 0x00, 0x41}, 6},
        {"big endian, high surrogate before a letter", {0xFE, 0xFF, 0xD8, 0x00, 0x00, 0x41}, 6},
        {"big endian, odd size", {0xFE, 0xFF, 0x00, 0x41, 0x00}, 5},
        {"UTF-32 little endian mark", {0xFF, 0xFE, 0x00, 0x00, 0x41, 0x00, 0x00, 0x00}, 8},
        {"UTF-32 little endian mark alone", {0xFF, 0xFE, 0x00, 0x00}, 4},
        {"UTF-32 big endian mark", {0x00, 0x00, 0xFE, 0xFF, 0x00, 0x00, 0x00, 0x41}, 8},
    };
    for (uint32_t case_index = 0; case_index < sizeof(CASES) / sizeof(CASES[0]); case_index += 1) {
        uint64_t failure_count_before = test_failure_count;
        const UnconvertedCase *unconverted = &CASES[case_index];
        FileText text = {};
        CHECK(file_text_decode({unconverted->bytes, unconverted->size}, &arena, &text, nullptr) == FileResult::Ok);
        CHECK(text.bytes.data == unconverted->bytes && text.bytes.size == unconverted->size);
        CHECK(text.encoding == FileEncoding::Utf8 && !text.has_byte_order_mark && text.is_unconverted);
        CHECK(text.is_valid_utf8 == test_utf8_is_valid({unconverted->bytes, unconverted->size}));
        CHECK(arena.used_size == 0);
        if (test_failure_count != failure_count_before) fprintf(stderr, "  case: %s\n", unconverted->name);
    }

    // Bytes that only look like the start of a mark are plain bytes.
    static const uint8_t NO_MARKS[][4] = {{0xFE, 0xFE, 0x41, 0x00}, {0xFF, 0xFF, 0x41, 0x00}, {0x00, 0x00, 0xFF, 0xFE}};
    for (uint32_t case_index = 0; case_index < 3; case_index += 1) {
        FileText text = {};
        CHECK(file_text_decode({NO_MARKS[case_index], 4}, &arena, &text, nullptr) == FileResult::Ok);
        CHECK(text.bytes.data == NO_MARKS[case_index] && text.bytes.size == 4 && text_is_plain(&text));
    }

    // UTF-16 that converts, but is one code unit longer than what is converted.
    uint64_t large_size = FILE_MEMORY_LOAD_SIZE_LIMIT + 2;
    uint8_t *large = memory_reserve(large_size);
    large[0] = 0xFF;
    large[1] = 0xFE;
    large[2] = 'a';
    FileText text = {};
    CHECK(file_text_decode({large, large_size}, &arena, &text, nullptr) == FileResult::Ok);
    CHECK(text.bytes.data == large && text.bytes.size == large_size);
    CHECK(text.encoding == FileEncoding::Utf8 && !text.has_byte_order_mark && text.is_unconverted && !text.is_valid_utf8);
    CHECK(arena.used_size == 0);

    // The same bytes without that code unit are exactly at the limit and convert.
    Arena large_arena = arena_create(FILE_MEMORY_LOAD_SIZE_LIMIT);
    CHECK(file_text_decode({large, FILE_MEMORY_LOAD_SIZE_LIMIT}, &large_arena, &text, nullptr) == FileResult::Ok);
    CHECK(text.encoding == FileEncoding::Utf16LittleEndian && text.has_byte_order_mark && !text.is_unconverted);
    CHECK(text.bytes.size == FILE_MEMORY_LOAD_SIZE_LIMIT / 2 - 1 && text.bytes.data[0] == 'a' && text.is_valid_utf8);
    CHECK(text.bytes.size > 0 && text.bytes.data[text.bytes.size - 1] == 0);
    arena_destroy(&large_arena);
    memory_release(large, large_size);

    arena_destroy(&arena);
    test_files_end(&files);
}

static void check_line_terminators(String bytes, LineTerminator line_terminator, bool has_mixed_line_terminators,
                                   int32_t line) {
    Arena arena = arena_create(1 << 16);
    FileText text = {};
    uint64_t failure_count_before = test_failure_count;
    CHECK(file_text_decode(bytes, &arena, &text, nullptr) == FileResult::Ok);
    CHECK(text.line_terminator == line_terminator);
    CHECK(text.has_mixed_line_terminators == has_mixed_line_terminators);
    if (test_failure_count != failure_count_before) fprintf(stderr, "  expectation stated at line %d\n", line);
    arena_destroy(&arena);
}

static void test_decode_line_terminators() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    LineTerminator line_feed = LineTerminator::LineFeed;
    LineTerminator carriage_return_line_feed = LineTerminator::CarriageReturnLineFeed;

    check_line_terminators(string_literal("a\nb\nc\n"), line_feed, false, __LINE__);
    check_line_terminators(string_literal("\n"), line_feed, false, __LINE__);
    check_line_terminators(string_literal("a\r\nb\r\n"), carriage_return_line_feed, false, __LINE__);
    check_line_terminators(string_literal("\r\n"), carriage_return_line_feed, false, __LINE__);
    check_line_terminators(string_literal("a\r\nb\nc\n"), line_feed, true, __LINE__);
    check_line_terminators(string_literal("a\r\nb\r\nc\n"), carriage_return_line_feed, true, __LINE__);
    check_line_terminators(string_literal("a\r\nb\n"), line_feed, true, __LINE__);
    check_line_terminators(string_literal("abc"), line_feed, false, __LINE__);
    check_line_terminators(string_literal(""), line_feed, false, __LINE__);
    // A carriage return ends a line only together with the line feed behind it.
    check_line_terminators(string_literal("a\rb\rc"), line_feed, false, __LINE__);
    check_line_terminators(string_literal("a\r\rb\n"), line_feed, false, __LINE__);
    check_line_terminators(string_literal("a\r\r\nb"), carriage_return_line_feed, false, __LINE__);
    check_line_terminators(string_literal("\xEF\xBB\xBF"
                                          "a\r\nb"),
                           carriage_return_line_feed, false, __LINE__);

    // Only the sample decides: what follows it is not looked at.
    uint64_t size = FILE_LINE_TERMINATOR_SAMPLE_SIZE + 4096;
    uint8_t *bytes = arena_allocate(&files.arena, size + 3, 1);
    memset(bytes, 'a', size + 3);
    for (uint64_t offset = 99; offset < FILE_LINE_TERMINATOR_SAMPLE_SIZE; offset += 100) bytes[offset] = '\n';
    for (uint64_t offset = FILE_LINE_TERMINATOR_SAMPLE_SIZE; offset + 1 < size; offset += 2) {
        bytes[offset] = '\r';
        bytes[offset + 1] = '\n';
    }
    check_line_terminators({bytes, size}, line_feed, false, __LINE__);

    memset(bytes, 'a', size);
    for (uint64_t offset = 98; offset + 1 < FILE_LINE_TERMINATOR_SAMPLE_SIZE; offset += 100) {
        bytes[offset] = '\r';
        bytes[offset + 1] = '\n';
    }
    for (uint64_t offset = FILE_LINE_TERMINATOR_SAMPLE_SIZE; offset < size; offset += 1) bytes[offset] = '\n';
    check_line_terminators({bytes, size}, carriage_return_line_feed, false, __LINE__);

    // The last byte of the sample and the first byte behind it.
    memset(bytes, 'a', size);
    bytes[FILE_LINE_TERMINATOR_SAMPLE_SIZE - 1] = '\n';
    check_line_terminators({bytes, size}, line_feed, false, __LINE__);
    bytes[FILE_LINE_TERMINATOR_SAMPLE_SIZE - 2] = '\r';
    check_line_terminators({bytes, size}, carriage_return_line_feed, false, __LINE__);
    memset(bytes, 'a', size);
    bytes[FILE_LINE_TERMINATOR_SAMPLE_SIZE - 1] = '\r';
    bytes[FILE_LINE_TERMINATOR_SAMPLE_SIZE] = '\n';
    check_line_terminators({bytes, size}, line_feed, false, __LINE__);
    bytes[10] = '\n';
    check_line_terminators({bytes, size}, line_feed, false, __LINE__);

    // The sample is counted in the text, behind the byte order mark.
    memset(bytes, 'a', size + 3);
    memcpy(bytes, "\xEF\xBB\xBF", 3);
    bytes[3 + FILE_LINE_TERMINATOR_SAMPLE_SIZE - 2] = '\r';
    bytes[3 + FILE_LINE_TERMINATOR_SAMPLE_SIZE - 1] = '\n';
    check_line_terminators({bytes, size + 3}, carriage_return_line_feed, false, __LINE__);
    bytes[3 + FILE_LINE_TERMINATOR_SAMPLE_SIZE] = '\n';
    check_line_terminators({bytes, size + 3}, carriage_return_line_feed, false, __LINE__);

    test_files_end(&files);
}

static void test_decode_arena_full_and_cancelled() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    uint64_t seed = 0xA7E4A;
    TestText sample = test_random_text(&files.arena, 40000, false, &seed);
    FileText text = {};

    Arena small_arena = arena_create(1);
    CHECK(small_arena.reserved_size < sample.utf8.size);
    uint8_t *occupied = arena_allocate(&small_arena, 100, 1);
    CHECK(occupied != nullptr);
    text.bytes = sample.utf8;
    CHECK(file_text_decode(sample.utf16, &small_arena, &text, nullptr) == FileResult::ArenaFull);
    CHECK(text.bytes.data == nullptr && text.bytes.size == 0);
    CHECK(small_arena.used_size == 100);
    // What needs no conversion needs no arena.
    CHECK(file_text_decode(sample.utf8, &small_arena, &text, nullptr) == FileResult::Ok);
    CHECK(text.bytes.data == sample.utf8.data && small_arena.used_size == 100);
    arena_destroy(&small_arena);

    Arena arena = arena_create(4 << 20);
    JobControl control = {};
    control.is_cancel_requested.store(true);
    CHECK(file_text_decode(sample.utf8, &arena, &text, &control) == FileResult::Cancelled);
    CHECK(text.bytes.data == nullptr && arena.used_size == 0);
    CHECK(file_text_decode(sample.utf16, &arena, &text, &control) == FileResult::Cancelled);
    CHECK(text.bytes.data == nullptr && arena.used_size == 0);
    control.is_cancel_requested.store(false);
    CHECK(file_text_decode(sample.utf16, &arena, &text, &control) == FileResult::Ok);
    CHECK(string_equals(text.bytes, sample.utf8));
    arena_destroy(&arena);

    test_files_end(&files);
}

// Loads `path` and compares everything with what the test knows about the file.
static void check_load(String path, String expected_text, FileEncoding encoding, bool has_byte_order_mark,
                       bool is_unconverted, int32_t line) {
    uint64_t failure_count_before = test_failure_count;
    FileIdentity identity_before = test_identity(path);
    JobControl control = {};
    FileContent content = {};
    CHECK(file_load(path, NO_SIZE_LIMIT, &content, &control) == FileResult::Ok);
    CHECK(string_equals(content.text.bytes, expected_text));
    CHECK(content.text.encoding == encoding);
    CHECK(content.text.has_byte_order_mark == has_byte_order_mark);
    CHECK(content.text.is_unconverted == is_unconverted);
    CHECK(content.text.is_valid_utf8 == test_utf8_is_valid(expected_text));
    CHECK(!content.is_mapped && content.memory != nullptr);
    CHECK(test_identity_is_exactly(&content.identity, &identity_before));
    CHECK(!content.is_read_only);
    CHECK(control.total_size.load() == identity_before.size && control.done_size.load() == identity_before.size);
    if (content.text.bytes.size > 0) CHECK(test_memory_is_write_protected(content.text.bytes.data));

    // The file can change in any way; what was loaded stays.
    uint8_t *copy = memory_reserve(expected_text.size);
    if (content.text.bytes.size == expected_text.size) memcpy(copy, content.text.bytes.data, expected_text.size);
    CHECK(test_file_write(path, string_literal("something else entirely")));
    CHECK(unlink(test_c_string(path)) == 0);
    CHECK(content.text.bytes.size == expected_text.size && memcmp(content.text.bytes.data, copy, expected_text.size) == 0);
    memory_release(copy, expected_text.size);

    file_content_destroy(&content);
    CHECK(content.memory == nullptr && content.text.bytes.data == nullptr && content.memory_size == 0);
    if (test_failure_count != failure_count_before) fprintf(stderr, "  expectation stated at line %d\n", line);
}

static void test_load_files_in_memory() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    String path = test_path(&files, "file.txt");
    FileEncoding utf8 = FileEncoding::Utf8;

    CHECK(test_file_write(path, {}));
    check_load(path, {}, utf8, false, false, __LINE__);

    uint8_t every_byte[512];
    for (uint32_t index = 0; index < 512; index += 1) every_byte[index] = (uint8_t)(index < 256 ? index : 511 - index);
    CHECK(test_file_write(path, {every_byte, sizeof(every_byte)}));
    check_load(path, {every_byte, sizeof(every_byte)}, utf8, false, false, __LINE__);

    String marked = string_literal("\xEF\xBB\xBFtext with a mark\r\n");
    CHECK(test_file_write(path, marked));
    check_load(path, string_slice(marked, 3, marked.size), utf8, true, false, __LINE__);

    uint64_t seed = 0x10AD0002;
    for (uint32_t endian_index = 0; endian_index < 2; endian_index += 1) {
        TestText sample = test_random_text(&files.arena, 50000, endian_index == 1, &seed);
        CHECK(test_file_write(path, sample.utf16));
        check_load(path, sample.utf8, endian_index == 1 ? FileEncoding::Utf16BigEndian : FileEncoding::Utf16LittleEndian,
                   true, false, __LINE__);
        // One byte more and the same file is no UTF-16 any more: it is kept as it is.
        uint8_t *odd = arena_allocate(&files.arena, sample.utf16.size + 1, 1);
        memcpy(odd, sample.utf16.data, sample.utf16.size);
        CHECK(test_file_write(path, {odd, sample.utf16.size + 1}));
        check_load(path, {odd, sample.utf16.size + 1}, utf8, false, true, __LINE__);
    }

    // More than one read call, and a size that is no multiple of anything.
    String long_text = test_random_text(&files.arena, 2200000, false, &seed).utf8;
    CHECK(long_text.size > (3 << 20));
    CHECK(test_file_write(path, long_text));
    check_load(path, long_text, utf8, false, false, __LINE__);
    String long_bytes = test_random_bytes(&files.arena, (2 << 20) + 12345, &seed);
    ((uint8_t *)(uintptr_t)long_bytes.data)[0] = 'x';
    CHECK(test_file_write(path, long_bytes));
    check_load(path, long_bytes, utf8, false, false, __LINE__);

    // A symbolic link is followed: the identity is that of the file it leads to.
    String link_path = test_path(&files, "link");
    CHECK(test_file_write(path, string_literal("through a link\n")));
    CHECK(symlink("file.txt", test_c_string(link_path)) == 0);
    FileContent content = {};
    CHECK(file_load(link_path, NO_SIZE_LIMIT, &content, nullptr) == FileResult::Ok);
    FileIdentity identity = test_identity(path);
    CHECK(string_equals(content.text.bytes, string_literal("through a link\n")));
    CHECK(test_identity_is_exactly(&content.identity, &identity) && S_ISREG(content.identity.mode));
    file_content_destroy(&content);

    if (geteuid() != 0) {
        CHECK(chmod(test_c_string(path), 0444) == 0);
        CHECK(file_load(path, NO_SIZE_LIMIT, &content, nullptr) == FileResult::Ok);
        CHECK(content.is_read_only && string_equals(content.text.bytes, string_literal("through a link\n")));
        file_content_destroy(&content);
    }

    // No private copy was needed for any of these.
    CHECK(test_directory_entry_count(files.user_directory) == 0);
    test_files_end(&files);
}

// A file of `size` bytes that takes almost no room: zeros with a few words in them.
static void sparse_file_create(String path, uint64_t size, uint8_t *expected) {
    int32_t descriptor = open(test_c_string(path), O_RDWR | O_CREAT | O_TRUNC, 0644);
    CHECK(descriptor >= 0);
    CHECK(ftruncate(descriptor, (off_t)size) == 0);
    const char *words[3] = {"the start\n", "the middle\r\n", "the end"};
    uint64_t offsets[3] = {0, size / 2 + 77, size - strlen(words[2])};
    for (uint32_t index = 0; index < 3; index += 1) {
        uint64_t word_size = strlen(words[index]);
        CHECK(pwrite(descriptor, words[index], word_size, (off_t)offsets[index]) == (ssize_t)word_size);
        if (expected != nullptr) memcpy(expected + offsets[index], words[index], word_size);
    }
    close(descriptor);
}

static void check_load_private_copy(TestFiles *files, bool is_clone_refused, bool is_protected) {
    uint64_t size = FILE_MEMORY_LOAD_SIZE_LIMIT + (3 << 20) + 123;
    String path = test_path(files, "large.txt");
    String cache_path = test_user_path(files, "cache");
    uint8_t *expected = memory_reserve(size);
    sparse_file_create(path, size, expected);
    if (is_protected) {
        // Flags and permission bits that a clone inherits and that stand in the way of opening and unlinking it.
        CHECK(chmod(test_c_string(path), 0400) == 0);
        CHECK(chflags(test_c_string(path), UF_IMMUTABLE) == 0);
    }
    FileIdentity identity_before = test_identity(path);

    file_fault_is_clone_refused = is_clone_refused;
    JobControl control = {};
    FileContent content = {};
    CHECK(file_load(path, NO_SIZE_LIMIT, &content, &control) == FileResult::Ok);
    file_fault_is_clone_refused = false;
    CHECK(content.is_mapped && content.memory != nullptr && content.memory_size == size);
    CHECK(content.text.bytes.size == size && memcmp(content.text.bytes.data, expected, size) == 0);
    CHECK(content.text.encoding == FileEncoding::Utf8 && !content.text.has_byte_order_mark && content.text.is_valid_utf8);
    CHECK(content.text.line_terminator == LineTerminator::LineFeed && !content.text.has_mixed_line_terminators);
    CHECK(test_identity_is_exactly(&content.identity, &identity_before));
    CHECK(content.is_read_only == (is_protected && geteuid() != 0));
    CHECK(control.total_size.load() == size && control.done_size.load() == size);
    CHECK(test_memory_is_write_protected(content.text.bytes.data));
    CHECK(test_memory_is_write_protected(content.text.bytes.data + size - 1));
    // The private copy has no name any more.
    CHECK(test_directory_entry_count(cache_path) == 0);

    if (is_protected) {
        CHECK(chflags(test_c_string(path), 0) == 0);
        CHECK(chmod(test_c_string(path), 0644) == 0);
    }
    int32_t descriptor = open(test_c_string(path), O_WRONLY);
    CHECK(descriptor >= 0);
    CHECK(pwrite(descriptor, "CHANGED", 7, 0) == 7);
    CHECK(pwrite(descriptor, "CHANGED", 7, (off_t)(size - 7)) == 7);
    CHECK(pwrite(descriptor, "LONGER", 6, (off_t)size) == 6);
    CHECK(fcntl(descriptor, F_FULLFSYNC) == 0);
    CHECK(memcmp(content.text.bytes.data, expected, size) == 0);
    CHECK(ftruncate(descriptor, 0) == 0);
    CHECK(fcntl(descriptor, F_FULLFSYNC) == 0);
    CHECK(memcmp(content.text.bytes.data, expected, size) == 0);
    close(descriptor);
    CHECK(unlink(test_c_string(path)) == 0);
    CHECK(memcmp(content.text.bytes.data, expected, size) == 0);

    file_content_destroy(&content);
    CHECK(content.memory == nullptr && !content.is_mapped && content.text.bytes.data == nullptr);
    CHECK(test_directory_entry_count(cache_path) == 0);
    memory_release(expected, size);
}

static void test_load_private_copy() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    check_load_private_copy(&files, false, false);
    check_load_private_copy(&files, true, false);
    if (geteuid() != 0) {
        check_load_private_copy(&files, false, true);
        check_load_private_copy(&files, true, true);
    }

    // One byte decides which way a file is loaded.
    String path = test_path(&files, "limit.txt");
    sparse_file_create(path, FILE_MEMORY_LOAD_SIZE_LIMIT, nullptr);
    FileContent content = {};
    CHECK(file_load(path, NO_SIZE_LIMIT, &content, nullptr) == FileResult::Ok);
    CHECK(!content.is_mapped && content.text.bytes.size == FILE_MEMORY_LOAD_SIZE_LIMIT);
    file_content_destroy(&content);
    sparse_file_create(path, FILE_MEMORY_LOAD_SIZE_LIMIT + 1, nullptr);
    CHECK(file_load(path, NO_SIZE_LIMIT, &content, nullptr) == FileResult::Ok);
    CHECK(content.is_mapped && content.text.bytes.size == FILE_MEMORY_LOAD_SIZE_LIMIT + 1);
    file_content_destroy(&content);

    // UTF-16 of that size is not converted, whether it could be or not.
    int32_t descriptor = open(test_c_string(path), O_WRONLY);
    CHECK(pwrite(descriptor,
                 "\xFF\xFE"
                 "a",
                 3, 0) == 3);
    CHECK(ftruncate(descriptor, (off_t)FILE_MEMORY_LOAD_SIZE_LIMIT + 2) == 0);
    close(descriptor);
    CHECK(file_load(path, NO_SIZE_LIMIT, &content, nullptr) == FileResult::Ok);
    CHECK(content.is_mapped && content.text.bytes.size == FILE_MEMORY_LOAD_SIZE_LIMIT + 2);
    CHECK(content.text.encoding == FileEncoding::Utf8 && !content.text.has_byte_order_mark && content.text.is_unconverted);
    CHECK(content.text.bytes.data[0] == 0xFF && !content.text.is_valid_utf8);
    file_content_destroy(&content);

    CHECK(test_directory_entry_count(test_user_path(&files, "cache")) == 0);
    test_files_end(&files);
}

// Another thread that reacts to the progress of a load: it changes the file once in every attempt,
// or asks for the load to be cancelled.
struct LoadDisturber {
    JobControl *control;
    String path;
    bool should_cancel;
    std::atomic<bool> is_running;
    std::atomic<bool> should_stop;
    uint32_t change_count;
    FileIdentity identities_before_change[FILE_LOAD_ATTEMPT_LIMIT + 1];
};

static void *load_disturber_run(void *argument) {
    LoadDisturber *disturber = (LoadDisturber *)argument;
    uint64_t last_total_size = 0;
    disturber->is_running.store(true);
    while (!disturber->should_stop.load()) {
        if (disturber->should_cancel) {
            if (disturber->control->done_size.load() > 0) disturber->control->is_cancel_requested.store(true);
            continue;
        }
        // Every attempt announces the size it found, and every change here makes the next one find another.
        uint64_t total_size = disturber->control->total_size.load();
        if (total_size == last_total_size) continue;
        last_total_size = total_size;
        if (disturber->change_count <= FILE_LOAD_ATTEMPT_LIMIT) {
            disturber->identities_before_change[disturber->change_count] = test_identity(disturber->path);
        }
        int32_t descriptor = open(test_c_string(disturber->path), O_WRONLY | O_APPEND);
        if (descriptor >= 0) {
            ssize_t written_size = write(descriptor, "x", 1);
            if (written_size == 1) disturber->change_count += 1;
            close(descriptor);
        }
    }
    return nullptr;
}

// `disturber` is zero-filled.
static void load_disturber_start(LoadDisturber *disturber, pthread_t *thread, JobControl *control, String path,
                                 bool should_cancel) {
    disturber->control = control;
    disturber->path = path;
    disturber->should_cancel = should_cancel;
    int32_t result = pthread_create(thread, nullptr, load_disturber_run, disturber);
    ASSERT(result == 0);
    while (!disturber->is_running.load()) {}
}

static void load_disturber_stop(LoadDisturber *disturber, pthread_t thread) {
    disturber->should_stop.store(true);
    pthread_join(thread, nullptr);
}

constexpr uint32_t DISTURBED_RUN_LIMIT = 20;

static void check_load_of_changing_file(TestFiles *files, uint64_t size, bool is_clone_refused) {
    String path = test_path(files, "changing.txt");
    bool has_met_attempt_limit = false;
    for (uint32_t run_index = 0; run_index < DISTURBED_RUN_LIMIT && !has_met_attempt_limit; run_index += 1) {
        sparse_file_create(path, size, nullptr);
        JobControl control = {};
        LoadDisturber disturber = {};
        pthread_t thread;
        load_disturber_start(&disturber, &thread, &control, path, false);
        file_fault_is_clone_refused = is_clone_refused;
        FileContent content = {};
        FileResult result = file_load(path, NO_SIZE_LIMIT, &content, &control);
        file_fault_is_clone_refused = false;
        load_disturber_stop(&disturber, thread);

        CHECK(result == FileResult::Ok);
        CHECK(disturber.change_count <= FILE_LOAD_ATTEMPT_LIMIT);
        CHECK(content.identity.is_present && content.identity.size == content.text.bytes.size);
        CHECK(content.text.bytes.size >= size && content.text.bytes.size < size + FILE_LOAD_ATTEMPT_LIMIT);
        CHECK(content.is_mapped == (size > FILE_MEMORY_LOAD_SIZE_LIMIT));
        if (disturber.change_count == FILE_LOAD_ATTEMPT_LIMIT) {
            // Every attempt was disturbed. What comes back is the last one, with the identity that
            // the file had before that attempt read it, which is no longer the identity of the file.
            has_met_attempt_limit = true;
            const FileIdentity *identity_of_last_attempt = &disturber.identities_before_change[FILE_LOAD_ATTEMPT_LIMIT - 1];
            CHECK(test_identity_is_exactly(&content.identity, identity_of_last_attempt));
            CHECK(content.identity.size == size + FILE_LOAD_ATTEMPT_LIMIT - 1);
            FileIdentity identity_now = {};
            CHECK(file_identity_read(path, &identity_now) == FileResult::Ok);
            CHECK(!file_identity_equals(&content.identity, &identity_now));
            CHECK(identity_now.size == size + FILE_LOAD_ATTEMPT_LIMIT);
        }
        file_content_destroy(&content);
    }
    CHECK(has_met_attempt_limit);
    CHECK(unlink(test_c_string(path)) == 0);
}

static void test_load_changing_file() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    check_load_of_changing_file(&files, 48 << 20, false);
    check_load_of_changing_file(&files, FILE_MEMORY_LOAD_SIZE_LIMIT + (1 << 20), true);
    CHECK(test_directory_entry_count(test_user_path(&files, "cache")) == 0);
    test_files_end(&files);
}

static void check_load_cancelled_in_the_middle(TestFiles *files, uint64_t size, bool is_clone_refused) {
    String path = test_path(files, "cancelled.txt");
    sparse_file_create(path, size, nullptr);
    bool has_been_cancelled = false;
    for (uint32_t run_index = 0; run_index < DISTURBED_RUN_LIMIT && !has_been_cancelled; run_index += 1) {
        JobControl control = {};
        LoadDisturber disturber = {};
        pthread_t thread;
        load_disturber_start(&disturber, &thread, &control, path, true);
        file_fault_is_clone_refused = is_clone_refused;
        FileContent content = {};
        content.memory_size = 1;
        FileResult result = file_load(path, NO_SIZE_LIMIT, &content, &control);
        file_fault_is_clone_refused = false;
        load_disturber_stop(&disturber, thread);

        CHECK(result == FileResult::Cancelled || result == FileResult::Ok);
        if (result == FileResult::Cancelled) {
            has_been_cancelled = true;
            CHECK(control.done_size.load() > 0);
            CHECK(content.memory == nullptr && content.memory_size == 0 && content.text.bytes.data == nullptr);
            CHECK(!content.identity.is_present);
        }
        file_content_destroy(&content);
    }
    CHECK(has_been_cancelled);
    CHECK(test_directory_entry_count(test_user_path(files, "cache")) == 0 ||
          test_directory_entry_count(test_user_path(files, "cache")) == UINT32_MAX);
    CHECK(unlink(test_c_string(path)) == 0);
}

static void test_load_results() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    FileContent content = {};
    String path = test_path(&files, "file.txt");
    CHECK(test_file_write(path, string_literal("0123456789")));

    content.memory_size = 1;
    CHECK(file_load(test_path(&files, "missing.txt"), NO_SIZE_LIMIT, &content, nullptr) == FileResult::NotFound);
    CHECK(content.memory == nullptr && content.memory_size == 0);
    CHECK(file_load(test_path(&files, "missing/file.txt"), NO_SIZE_LIMIT, &content, nullptr) == FileResult::NotFound);
    CHECK(file_load(test_path(&files, "file.txt/below"), NO_SIZE_LIMIT, &content, nullptr) == FileResult::NotFound);
    CHECK(file_load({}, NO_SIZE_LIMIT, &content, nullptr) == FileResult::NotFound);
    CHECK(file_load(string_literal("a\0b"), NO_SIZE_LIMIT, &content, nullptr) == FileResult::NotFound);

    CHECK(file_load(files.directory, NO_SIZE_LIMIT, &content, nullptr) == FileResult::IsDirectory);
    CHECK(content.memory == nullptr);

    // A pipe that nobody writes to must not make the load wait for a writer. No writer ever comes,
    // so that the call returns at all is the evidence; the time only catches a wait that gives up.
    String pipe_path = test_path(&files, "pipe");
    CHECK(mkfifo(test_c_string(pipe_path), 0644) == 0);
    uint64_t start = time_now_nanoseconds();
    CHECK(file_load(pipe_path, NO_SIZE_LIMIT, &content, nullptr) == FileResult::NotRegularFile);
    CHECK(test_seconds_since(start) < TEST_PATIENCE_SECONDS);
    CHECK(file_load(string_literal("/dev/null"), NO_SIZE_LIMIT, &content, nullptr) == FileResult::NotRegularFile);
    CHECK(content.memory == nullptr);

    CHECK(file_load(path, 9, &content, nullptr) == FileResult::TooLarge);
    CHECK(content.memory == nullptr);
    CHECK(file_load(path, 0, &content, nullptr) == FileResult::TooLarge);
    CHECK(file_load(path, 10, &content, nullptr) == FileResult::Ok);
    CHECK(string_equals(content.text.bytes, string_literal("0123456789")));
    file_content_destroy(&content);

    if (geteuid() != 0) {
        CHECK(chmod(test_c_string(path), 0) == 0);
        CHECK(file_load(path, NO_SIZE_LIMIT, &content, nullptr) == FileResult::AccessDenied);
        CHECK(content.memory == nullptr);
        CHECK(chmod(test_c_string(path), 0644) == 0);
        String closed_directory = test_path(&files, "closed");
        CHECK(mkdir(test_c_string(closed_directory), 0700) == 0);
        String closed_path = path_join(closed_directory, string_literal("file.txt"), &files.arena);
        CHECK(test_file_write(closed_path, string_literal("x")));
        CHECK(chmod(test_c_string(closed_directory), 0) == 0);
        CHECK(file_load(closed_path, NO_SIZE_LIMIT, &content, nullptr) == FileResult::AccessDenied);
        CHECK(chmod(test_c_string(closed_directory), 0700) == 0);
    }

    JobControl control = {};
    control.is_cancel_requested.store(true);
    CHECK(file_load(path, NO_SIZE_LIMIT, &content, &control) == FileResult::Cancelled);
    CHECK(content.memory == nullptr && control.done_size.load() == 0);

    check_load_cancelled_in_the_middle(&files, 48 << 20, false);
    check_load_cancelled_in_the_middle(&files, FILE_MEMORY_LOAD_SIZE_LIMIT + (1 << 20), true);

    // A file that is larger than the volume has room: its full copy is refused before a byte is copied.
    String giant_path = test_path(&files, "giant.txt");
    uint64_t giant_size = test_volume_free_size(files.directory) + (64ull << 30);
    int32_t descriptor = open(test_c_string(giant_path), O_WRONLY | O_CREAT, 0644);
    CHECK(descriptor >= 0);
    // Asked here first whether the volume refuses to reserve that much: where it does not, the load
    // would copy until the volume is full.
    String probe_path = test_path(&files, "probe");
    int32_t probe_descriptor = open(test_c_string(probe_path), O_WRONLY | O_CREAT, 0644);
    fstore_t reservation = {};
    reservation.fst_flags = F_ALLOCATEALL;
    reservation.fst_posmode = F_PEOFPOSMODE;
    reservation.fst_length = (off_t)giant_size;
    bool is_refusing =
        probe_descriptor >= 0 && fcntl(probe_descriptor, F_PREALLOCATE, &reservation) == -1 && errno == ENOSPC;
    close(probe_descriptor);
    unlink(test_c_string(probe_path));
    if (is_refusing && ftruncate(descriptor, (off_t)giant_size) == 0) {
        file_fault_is_clone_refused = true;
        // A copy that was begun would cost this thread processor time, however busy the machine is.
        uint64_t thread_start = test_thread_time_nanoseconds();
        CHECK(file_load(giant_path, NO_SIZE_LIMIT, &content, nullptr) == FileResult::NoSpace);
        file_fault_is_clone_refused = false;
        CHECK(test_thread_time_nanoseconds() - thread_start < 10ull * 1000000000);
        CHECK(content.memory == nullptr);
        CHECK(file_load(giant_path, giant_size - 1, &content, nullptr) == FileResult::TooLarge);
    } else {
        printf("test_load_results: no file of %llu bytes can be made here, NoSpace is not provoked\n",
               (unsigned long long)giant_size);
    }
    close(descriptor);
    CHECK(unlink(test_c_string(giant_path)) == 0);

    CHECK(test_directory_entry_count(test_user_path(&files, "cache")) == 0);
    test_files_end(&files);
}

static void test_identity_read() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    String path = test_path(&files, "file.txt");
    FileIdentity identity = {};
    identity.is_present = true;
    CHECK(file_identity_read(path, &identity) == FileResult::Ok);
    CHECK(!identity.is_present && identity.size == 0 && identity.inode == 0);
    CHECK(file_identity_read(test_path(&files, "missing/file.txt"), &identity) == FileResult::Ok && !identity.is_present);
    FileIdentity absent = {};
    CHECK(file_identity_equals(&identity, &absent));

    CHECK(test_file_write(path, string_literal("12345")));
    FileIdentity expected = test_identity(path);
    CHECK(file_identity_read(path, &identity) == FileResult::Ok);
    CHECK(test_identity_is_exactly(&identity, &expected) && identity.size == 5 && S_ISREG(identity.mode));
    CHECK(file_identity_equals(&identity, &expected) && !file_identity_equals(&identity, &absent));

    // A symbolic link is followed, as loading and saving follow it.
    String link_path = test_path(&files, "link");
    CHECK(symlink("file.txt", test_c_string(link_path)) == 0);
    FileIdentity through_link = {};
    CHECK(file_identity_read(link_path, &through_link) == FileResult::Ok);
    CHECK(test_identity_is_exactly(&through_link, &expected));

    // Every field but the mode counts.
    CHECK(chmod(test_c_string(path), 0600) == 0);
    FileIdentity other_mode = {};
    CHECK(file_identity_read(path, &other_mode) == FileResult::Ok);
    CHECK(other_mode.mode != identity.mode && file_identity_equals(&identity, &other_mode));
    FileIdentity changed = identity;
    changed.size += 1;
    CHECK(!file_identity_equals(&identity, &changed));
    changed = identity;
    changed.inode += 1;
    CHECK(!file_identity_equals(&identity, &changed));
    changed = identity;
    changed.device += 1;
    CHECK(!file_identity_equals(&identity, &changed));
    changed = identity;
    changed.modified_nanoseconds += 1;
    CHECK(!file_identity_equals(&identity, &changed));
    // Of two files that do not exist nothing else is compared.
    changed = absent;
    changed.size = 77;
    CHECK(file_identity_equals(&absent, &changed));

    test_files_end(&files);
}

static void test_read_all() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    Arena arena = arena_create(1 << 20);
    String content = {};
    String path = test_path(&files, "settings.txt");

    uint64_t seed = 0x4EADA11;
    String bytes = test_random_bytes(&files.arena, 70000, &seed);
    CHECK(test_file_write(path, bytes));
    CHECK(file_read_all(path, 70000, &arena, &content) == FileResult::Ok);
    CHECK(string_equals(content, bytes));
    uint64_t arena_used_size = arena.used_size;
    CHECK(file_read_all(path, 69999, &arena, &content) == FileResult::TooLarge);
    CHECK(content.data == nullptr && content.size == 0 && arena.used_size == arena_used_size);
    CHECK(file_read_all(path, 0, &arena, &content) == FileResult::TooLarge);

    CHECK(test_file_write(path, {}));
    CHECK(file_read_all(path, 0, &arena, &content) == FileResult::Ok);
    CHECK(content.size == 0);

    arena_used_size = arena.used_size;
    CHECK(file_read_all(test_path(&files, "missing.txt"), 100, &arena, &content) == FileResult::NotFound);
    CHECK(file_read_all(test_path(&files, "missing/settings.txt"), 100, &arena, &content) == FileResult::NotFound);
    CHECK(file_read_all({}, 100, &arena, &content) == FileResult::NotFound);
    CHECK(file_read_all(files.directory, 1 << 20, &arena, &content) == FileResult::IsDirectory);
    String pipe_path = test_path(&files, "pipe");
    CHECK(mkfifo(test_c_string(pipe_path), 0644) == 0);
    // As in test_load_errors: that the call returns is the evidence that it waits for no writer.
    uint64_t start = time_now_nanoseconds();
    CHECK(file_read_all(pipe_path, 100, &arena, &content) == FileResult::NotRegularFile);
    CHECK(test_seconds_since(start) < TEST_PATIENCE_SECONDS);
    if (geteuid() != 0) {
        CHECK(chmod(test_c_string(path), 0) == 0);
        CHECK(file_read_all(path, 100, &arena, &content) == FileResult::AccessDenied);
        CHECK(chmod(test_c_string(path), 0644) == 0);
    }
    CHECK(content.data == nullptr && arena.used_size == arena_used_size);

    CHECK(test_file_write(path, bytes));
    Arena small_arena = arena_create(1);
    CHECK(small_arena.reserved_size < bytes.size);
    CHECK(file_read_all(path, 1 << 20, &small_arena, &content) == FileResult::ArenaFull);
    CHECK(content.data == nullptr && small_arena.used_size == 0);
    arena_destroy(&small_arena);

    // Through a symbolic link.
    String link_path = test_path(&files, "link");
    CHECK(symlink("settings.txt", test_c_string(link_path)) == 0);
    CHECK(file_read_all(link_path, 1 << 20, &arena, &content) == FileResult::Ok);
    CHECK(string_equals(content, bytes));

    arena_destroy(&arena);
    test_files_end(&files);
}

static const DirectoryEntry *directory_entry_find(const DirectoryEntry *entries, uint32_t entry_count, String name) {
    const DirectoryEntry *found = nullptr;
    for (uint32_t index = 0; index < entry_count; index += 1) {
        if (!string_equals(entries[index].name, name)) continue;
        // A name that is listed twice is found as if it were not listed.
        if (found != nullptr) return nullptr;
        found = &entries[index];
    }
    return found;
}

static bool directory_entry_is(const DirectoryEntry *entry, DirectoryEntryKind kind, bool is_symbolic_link) {
    return entry != nullptr && entry->kind == kind && entry->is_symbolic_link == is_symbolic_link;
}

static void test_directory_list() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    Arena arena = arena_create(4 << 20);
    DirectoryEntry *entries = nullptr;
    uint32_t entry_count = 99;
    bool is_truncated = true;

    String directory = test_path(&files, "listed");
    CHECK(mkdir(test_c_string(directory), 0755) == 0);
    CHECK(directory_list(directory, 10, &arena, &entries, &entry_count, &is_truncated) == FileResult::Ok);
    CHECK(entry_count == 0 && !is_truncated);
    CHECK(directory_list(directory, 0, &arena, &entries, &entry_count, &is_truncated) == FileResult::Ok);
    CHECK(entry_count == 0 && !is_truncated);

    const char *multi_byte_name = "gr\xC3\xBC\xC3\x9F"
                                  "e \xE6\x97\xA5\xE6\x9C\xAC.txt";
    CHECK(test_file_write(path_join(directory, string_literal("file.txt"), &files.arena), string_literal("x")));
    CHECK(test_file_write(path_join(directory, string_from_c_string(multi_byte_name), &files.arena), {}));
    CHECK(test_file_write(path_join(directory, string_literal(".hidden"), &files.arena), {}));
    CHECK(mkdir(test_c_string(path_join(directory, string_literal("sub"), &files.arena)), 0755) == 0);
    CHECK(symlink("file.txt", test_c_string(path_join(directory, string_literal("link-to-file"), &files.arena))) == 0);
    CHECK(symlink("sub", test_c_string(path_join(directory, string_literal("link-to-directory"), &files.arena))) == 0);
    CHECK(symlink("nowhere", test_c_string(path_join(directory, string_literal("link-to-nothing"), &files.arena))) == 0);
    CHECK(symlink("link-to-file", test_c_string(path_join(directory, string_literal("link-to-link"), &files.arena))) == 0);
    // A link to what is neither a file nor a directory: the pipe below, so that no link leaves the directory of the test.
    CHECK(symlink("pipe", test_c_string(path_join(directory, string_literal("link-to-pipe"), &files.arena))) == 0);
    CHECK(mkfifo(test_c_string(path_join(directory, string_literal("pipe"), &files.arena)), 0644) == 0);
    constexpr uint32_t ENTRY_COUNT = 10;

    CHECK(directory_list(directory, 100, &arena, &entries, &entry_count, &is_truncated) == FileResult::Ok);
    CHECK(entry_count == ENTRY_COUNT && !is_truncated);
    CHECK(directory_entry_is(directory_entry_find(entries, entry_count, string_from_c_string("file.txt")),
                             DirectoryEntryKind::File, false));
    CHECK(directory_entry_is(directory_entry_find(entries, entry_count, string_from_c_string(multi_byte_name)),
                             DirectoryEntryKind::File, false));
    CHECK(directory_entry_is(directory_entry_find(entries, entry_count, string_from_c_string(".hidden")),
                             DirectoryEntryKind::File, false));
    CHECK(directory_entry_is(directory_entry_find(entries, entry_count, string_from_c_string("sub")),
                             DirectoryEntryKind::Directory, false));
    CHECK(directory_entry_is(directory_entry_find(entries, entry_count, string_from_c_string("link-to-file")),
                             DirectoryEntryKind::File, true));
    CHECK(directory_entry_is(directory_entry_find(entries, entry_count, string_from_c_string("link-to-directory")),
                             DirectoryEntryKind::Directory, true));
    CHECK(directory_entry_is(directory_entry_find(entries, entry_count, string_from_c_string("link-to-nothing")),
                             DirectoryEntryKind::Other, true));
    CHECK(directory_entry_is(directory_entry_find(entries, entry_count, string_from_c_string("link-to-link")),
                             DirectoryEntryKind::File, true));
    CHECK(directory_entry_is(directory_entry_find(entries, entry_count, string_from_c_string("link-to-pipe")),
                             DirectoryEntryKind::Other, true));
    CHECK(directory_entry_is(directory_entry_find(entries, entry_count, string_from_c_string("pipe")),
                             DirectoryEntryKind::Other, false));
    CHECK(directory_entry_find(entries, entry_count, string_literal(".")) == nullptr);
    CHECK(directory_entry_find(entries, entry_count, string_literal("..")) == nullptr);
    const DirectoryEntry *all_entries = entries;

    CHECK(directory_list(directory, ENTRY_COUNT, &arena, &entries, &entry_count, &is_truncated) == FileResult::Ok);
    CHECK(entry_count == ENTRY_COUNT && !is_truncated);
    for (uint32_t entry_limit = 0; entry_limit < ENTRY_COUNT; entry_limit += 1) {
        CHECK(directory_list(directory, entry_limit, &arena, &entries, &entry_count, &is_truncated) == FileResult::Ok);
        CHECK(entry_count == entry_limit && is_truncated);
        for (uint32_t index = 0; index < entry_count; index += 1) {
            // Each is one of the entries, and none is there twice.
            const DirectoryEntry *same = directory_entry_find(all_entries, ENTRY_COUNT, entries[index].name);
            CHECK(same != nullptr && same->kind == entries[index].kind &&
                  same->is_symbolic_link == entries[index].is_symbolic_link);
            CHECK(directory_entry_find(entries, entry_count, entries[index].name) == &entries[index]);
        }
    }

    // The path itself may be a symbolic link.
    CHECK(directory_list(path_join(directory, string_literal("link-to-directory"), &files.arena), 100, &arena, &entries,
                         &entry_count, &is_truncated) == FileResult::Ok);
    CHECK(entry_count == 0 && !is_truncated);

    uint64_t arena_used_size = arena.used_size;
    entry_count = 99;
    is_truncated = true;
    CHECK(directory_list(test_path(&files, "missing"), 100, &arena, &entries, &entry_count, &is_truncated) ==
          FileResult::NotFound);
    CHECK(entries == nullptr && entry_count == 0 && !is_truncated);
    CHECK(directory_list(path_join(directory, string_literal("file.txt"), &files.arena), 100, &arena, &entries, &entry_count,
                         &is_truncated) != FileResult::Ok);
    CHECK(directory_list({}, 100, &arena, &entries, &entry_count, &is_truncated) == FileResult::NotFound);
    if (geteuid() != 0) {
        CHECK(chmod(test_c_string(directory), 0) == 0);
        CHECK(directory_list(directory, 100, &arena, &entries, &entry_count, &is_truncated) == FileResult::AccessDenied);
        CHECK(chmod(test_c_string(directory), 0755) == 0);
    }
    CHECK(arena.used_size == arena_used_size);

    // More names than the arena holds.
    String crowded = test_path(&files, "crowded");
    CHECK(mkdir(test_c_string(crowded), 0755) == 0);
    for (uint32_t index = 0; index < 400; index += 1) {
        StringBuilder name = string_builder_create(80, &files.arena);
        string_builder_append(&name, string_literal("a-file-with-a-name-of-some-length-to-fill-the-arena-"));
        string_builder_append_uint64(&name, index);
        CHECK(test_file_write(path_join(crowded, string_builder_string(&name), &files.arena), {}));
    }
    Arena small_arena = arena_create(1);
    CHECK(small_arena.reserved_size < 400 * 60);
    entries = (DirectoryEntry *)&small_arena;
    CHECK(directory_list(crowded, 1000, &small_arena, &entries, &entry_count, &is_truncated) == FileResult::ArenaFull);
    CHECK(entries == nullptr && entry_count == 0 && !is_truncated && small_arena.used_size == 0);
    CHECK(directory_list(crowded, 50, &small_arena, &entries, &entry_count, &is_truncated) == FileResult::Ok);
    CHECK(entry_count == 50 && is_truncated);
    arena_destroy(&small_arena);
    CHECK(directory_list(crowded, 1000, &arena, &entries, &entry_count, &is_truncated) == FileResult::Ok);
    CHECK(entry_count == 400 && !is_truncated);
    bool has_every_name = true;
    for (uint32_t index = 0; index < 400; index += 1) {
        StringBuilder name = string_builder_create(80, &files.arena);
        string_builder_append(&name, string_literal("a-file-with-a-name-of-some-length-to-fill-the-arena-"));
        string_builder_append_uint64(&name, index);
        has_every_name =
            has_every_name && directory_entry_find(entries, entry_count, string_builder_string(&name)) != nullptr;
    }
    CHECK(has_every_name);

    arena_destroy(&arena);
    test_files_end(&files);
}

static void test_path_resolve() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    Arena arena = arena_create(1 << 20);
    String resolved = {};

    // "Ä" as a letter and a combining mark, which is how this name goes to disk.
    const char *stored_directory_name = "A\xCC\x88-Dir";
    const char *stored_file_name = "File.TXT";
    String directory = test_path(&files, stored_directory_name);
    CHECK(mkdir(test_c_string(directory), 0755) == 0);
    String file_path = path_join(directory, string_from_c_string(stored_file_name), &files.arena);
    CHECK(test_file_write(file_path, string_literal("x")));
    CHECK(symlink(stored_directory_name, test_c_string(test_path(&files, "link"))) == 0);
    CHECK(symlink(test_c_string(file_path), test_c_string(test_path(&files, "absolute-link"))) == 0);
    CHECK(symlink("loop-b", test_c_string(test_path(&files, "loop-a"))) == 0);
    CHECK(symlink("loop-a", test_c_string(test_path(&files, "loop-b"))) == 0);

    // What the directory itself says its entries are called is the spelling on disk.
    String listed_name = {};
    CHECK(test_directory_find(&files, files.directory, "A", &listed_name) == 1);
    String expected = path_join(path_join(files.directory, listed_name, &files.arena),
                                string_from_c_string(stored_file_name), &files.arena);

    CHECK(file_path_resolve(file_path, &arena, &resolved) == FileResult::Ok);
    CHECK(string_equals(resolved, expected));
    CHECK(resolved.data != file_path.data);

    StringBuilder indirect = string_builder_create(PATH_MAX, &files.arena);
    string_builder_append(&indirect, files.directory);
    string_builder_append(&indirect, string_literal("/link/../link/./"));
    string_builder_append(&indirect, string_from_c_string(stored_file_name));
    CHECK(file_path_resolve(string_builder_string(&indirect), &arena, &resolved) == FileResult::Ok);
    CHECK(string_equals(resolved, expected));
    CHECK(file_path_resolve(test_path(&files, "absolute-link"), &arena, &resolved) == FileResult::Ok);
    CHECK(string_equals(resolved, expected));
    indirect.size = 0;
    string_builder_append(&indirect, files.directory);
    string_builder_append(&indirect, string_literal("//link//"));
    CHECK(file_path_resolve(string_builder_string(&indirect), &arena, &resolved) == FileResult::Ok);
    CHECK(string_equals(resolved, path_join(files.directory, listed_name, &files.arena)));

    // The same name with "ä" as one code point, and in the other case.
    bool is_case_sensitive = pathconf(test_c_string(files.directory), _PC_CASE_SENSITIVE) == 1;
    String composed = path_join(test_path(&files, "\xC3\x84-Dir"), string_from_c_string(stored_file_name), &files.arena);
    CHECK(file_path_resolve(composed, &arena, &resolved) == FileResult::Ok);
    CHECK(string_equals(resolved, expected));
    String other_case = path_join(test_path(&files, "\xC3\xA4-dIR"), string_literal("fILE.txt"), &files.arena);
    if (is_case_sensitive) {
        CHECK(file_path_resolve(other_case, &arena, &resolved) == FileResult::NotFound);
    } else {
        CHECK(file_path_resolve(other_case, &arena, &resolved) == FileResult::Ok);
        CHECK(string_equals(resolved, expected));
    }
    printf("test_path_resolve: the volume of the test directory is case-%s\n",
           is_case_sensitive ? "sensitive" : "insensitive");

    // A relative path starts at the working directory.
    char working_directory[PATH_MAX];
    CHECK(getcwd(working_directory, sizeof(working_directory)) != nullptr);
    CHECK(file_path_resolve(string_literal("."), &arena, &resolved) == FileResult::Ok);
    CHECK(string_equals(resolved, string_from_c_string(working_directory)));
    CHECK(file_path_resolve(string_literal("/"), &arena, &resolved) == FileResult::Ok);
    CHECK(string_equals(resolved, string_literal("/")));

    uint64_t arena_used_size = arena.used_size;
    resolved = expected;
    CHECK(file_path_resolve(test_path(&files, "missing"), &arena, &resolved) == FileResult::NotFound);
    CHECK(resolved.data == nullptr && resolved.size == 0);
    CHECK(file_path_resolve(path_join(file_path, string_literal("below"), &files.arena), &arena, &resolved) ==
          FileResult::NotFound);
    CHECK(file_path_resolve({}, &arena, &resolved) == FileResult::NotFound);
    CHECK(file_path_resolve(test_path(&files, "loop-a"), &arena, &resolved) != FileResult::Ok);
    CHECK(resolved.data == nullptr && arena.used_size == arena_used_size);

    Arena full_arena = arena_create(1);
    CHECK(arena_allocate(&full_arena, full_arena.reserved_size, 1) != nullptr);
    CHECK(file_path_resolve(file_path, &full_arena, &resolved) == FileResult::ArenaFull);
    CHECK(resolved.data == nullptr);
    arena_destroy(&full_arena);

    arena_destroy(&arena);
    test_files_end(&files);
}

static bool directory_has_mode(String path, uint32_t mode) {
    struct stat status;
    return lstat(test_c_string(path), &status) == 0 && S_ISDIR(status.st_mode) && (status.st_mode & 07777) == mode;
}

static void test_user_directory_path() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    Arena arena = arena_create(1 << 20);
    String path = {};

    // Nothing is made before it is asked for.
    CHECK(test_directory_entry_count(files.user_directory) == 0);
    const char *names[3] = {"settings", "state", "cache"};
    UserDirectory directories[3] = {UserDirectory::Settings, UserDirectory::State, UserDirectory::Cache};
    for (uint32_t index = 0; index < 3; index += 1) {
        String expected = test_user_path(&files, names[index]);
        CHECK(!test_path_exists(expected));
        CHECK(user_directory_path(directories[index], &arena, &path) == FileResult::Ok);
        CHECK(string_equals(path, expected));
        CHECK(directory_has_mode(expected, 0700));
        CHECK(test_directory_entry_count(files.user_directory) == index + 1);
        // It is there now, and stays as it is.
        CHECK(chmod(test_c_string(expected), 0750) == 0);
        CHECK(user_directory_path(directories[index], &arena, &path) == FileResult::Ok);
        CHECK(string_equals(path, expected) && directory_has_mode(expected, 0750));
    }

    // A directory that does not exist yet, named with a trailing separator.
    String nested = test_user_path(&files, "not/yet/there");
    String nested_with_separator = path_join(nested, string_literal(""), &files.arena);
    CHECK(nested_with_separator.size == nested.size + 1);
    setenv("CX_USER_DIRECTORY", test_c_string(nested_with_separator), 1);
    CHECK(user_directory_path(UserDirectory::State, &arena, &path) == FileResult::Ok);
    CHECK(string_equals(path, path_join(nested, string_literal("state"), &files.arena)));
    CHECK(directory_has_mode(path, 0700) && directory_has_mode(nested, 0700));

    Arena full_arena = arena_create(1);
    CHECK(arena_allocate(&full_arena, full_arena.reserved_size, 1) != nullptr);
    path = nested;
    CHECK(user_directory_path(UserDirectory::Cache, &full_arena, &path) == FileResult::ArenaFull);
    CHECK(path.data == nullptr && path.size == 0);
    arena_destroy(&full_arena);

    // A file where the directory belongs.
    String blocked = test_user_path(&files, "blocked");
    CHECK(mkdir(test_c_string(blocked), 0700) == 0);
    CHECK(test_file_write(path_join(blocked, string_literal("settings"), &files.arena), string_literal("x")));
    setenv("CX_USER_DIRECTORY", test_c_string(blocked), 1);
    CHECK(user_directory_path(UserDirectory::Settings, &arena, &path) != FileResult::Ok);
    CHECK(path.data == nullptr);

    setenv("CX_USER_DIRECTORY", test_c_string(files.user_directory), 1);
    arena_destroy(&arena);
    test_files_end(&files);
}

// Files on a volume that goes away while they are loaded: the reason why nothing is ever mapped
// from where the user keeps it. Runs only when CX_TEST_DISK_IMAGES is set, because it attaches a
// disk image.
static void test_load_from_volume_that_goes_away() {
    if (!test_disk_images_are_requested()) return;
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    TestVolume volume;
    bool is_attached = test_volume_attach(&files, "ExFAT", 300, &volume);
    CHECK(is_attached);
    if (is_attached) {
        uint64_t size = FILE_MEMORY_LOAD_SIZE_LIMIT + (3 << 20) + 123;
        String large_path = path_join(volume.path, string_literal("large.txt"), &files.arena);
        String small_path = path_join(volume.path, string_literal("small.txt"), &files.arena);
        String small_text = string_literal("a few bytes\non a volume\n");
        uint8_t *expected = memory_reserve(size);
        sparse_file_create(large_path, size, expected);
        CHECK(test_file_write(small_path, small_text));
        FileIdentity large_identity = test_identity(large_path);
        FileIdentity small_identity = test_identity(small_path);

        JobControl control = {};
        FileContent large_content = {};
        FileContent small_content = {};
        uint64_t start = time_now_nanoseconds();
        CHECK(file_load(large_path, NO_SIZE_LIMIT, &large_content, &control) == FileResult::Ok);
        double load_seconds = test_seconds_since(start);
        CHECK(file_load(small_path, NO_SIZE_LIMIT, &small_content, nullptr) == FileResult::Ok);
        // No clone reaches across volumes: this private copy was written byte for byte.
        CHECK(large_content.is_mapped && large_content.text.bytes.size == size);
        CHECK(memcmp(large_content.text.bytes.data, expected, size) == 0);
        CHECK(test_identity_is_exactly(&large_content.identity, &large_identity));
        CHECK(control.total_size.load() == size && control.done_size.load() == size);
        CHECK(!small_content.is_mapped && string_equals(small_content.text.bytes, small_text));
        CHECK(test_identity_is_exactly(&small_content.identity, &small_identity));
        CHECK(test_directory_entry_count(test_user_path(&files, "cache")) == 0);

        // Nothing of this process holds on to the volume, so it goes without force.
        CHECK(test_volume_detach(&files, &volume));
        CHECK(!test_path_exists(large_path) && !test_path_exists(small_path));
        CHECK(memcmp(large_content.text.bytes.data, expected, size) == 0);
        CHECK(string_equals(small_content.text.bytes, small_text));
        CHECK(test_memory_is_write_protected(large_content.text.bytes.data));
        printf("disk image: loaded %.0f MB from an ExFAT volume through a full private copy in %.3f s (%.0f MB/s); "
               "the content outlived the volume\n",
               test_megabytes(size), load_seconds, test_megabytes(size) / load_seconds);

        file_content_destroy(&large_content);
        file_content_destroy(&small_content);
        memory_release(expected, size);
    }
    test_files_end(&files);
}

// A file of `size` bytes of text with lines, written for real so that reading it reads storage.
static void text_file_create(String path, uint64_t size) {
    constexpr uint64_t BLOCK_SIZE = 1ull << 20;
    uint8_t *block = memory_reserve(BLOCK_SIZE);
    uint64_t seed = 0x7E87;
    for (uint64_t offset = 0; offset < BLOCK_SIZE; offset += 1) {
        block[offset] = offset % 61 == 60 ? '\n' : (uint8_t)('a' + random_next(&seed) % 26);
    }
    int32_t descriptor = open(test_c_string(path), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    CHECK(descriptor >= 0);
    uint64_t written_size = 0;
    while (written_size < size) {
        ssize_t result = write(descriptor, block, minimum(BLOCK_SIZE, size - written_size));
        if (result <= 0) break;
        written_size += (uint64_t)result;
    }
    CHECK(written_size == size);
    CHECK(fcntl(descriptor, F_FULLFSYNC) == 0);
    close(descriptor);
    memory_release(block, BLOCK_SIZE);
}

static void measure_load() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    bool is_measuring = test_is_measuring();
    String path = test_path(&files, "measured.txt");
    FileContent content = {};

    uint64_t large_size = is_measuring ? 1ull << 30 : FILE_MEMORY_LOAD_SIZE_LIMIT + (4 << 20);
    text_file_create(path, large_size);
    uint64_t start = time_now_nanoseconds();
    CHECK(file_load(path, NO_SIZE_LIMIT, &content, nullptr) == FileResult::Ok);
    double clone_seconds = test_seconds_since(start);
    CHECK(content.is_mapped && content.text.bytes.size == large_size && content.text.is_valid_utf8);
    file_content_destroy(&content);

    file_fault_is_clone_refused = true;
    start = time_now_nanoseconds();
    CHECK(file_load(path, NO_SIZE_LIMIT, &content, nullptr) == FileResult::Ok);
    double copy_seconds = test_seconds_since(start);
    file_fault_is_clone_refused = false;
    CHECK(content.is_mapped && content.text.bytes.size == large_size && content.text.is_valid_utf8);
    file_content_destroy(&content);
    printf("measure: file_load of %.0f MB through a private copy: clone %.3f s (%.0f MB/s), full copy %.3f s (%.0f MB/s)\n",
           test_megabytes(large_size), clone_seconds, test_megabytes(large_size) / clone_seconds, copy_seconds,
           test_megabytes(large_size) / copy_seconds);

    uint64_t memory_size = is_measuring ? 60ull << 20 : 6ull << 20;
    text_file_create(path, memory_size);
    start = time_now_nanoseconds();
    CHECK(file_load(path, NO_SIZE_LIMIT, &content, nullptr) == FileResult::Ok);
    double memory_seconds = test_seconds_since(start);
    CHECK(!content.is_mapped && content.text.bytes.size == memory_size && content.text.is_valid_utf8);
    file_content_destroy(&content);
    printf("measure: file_load of %.0f MB into memory: %.3f s (%.0f MB/s)\n", test_megabytes(memory_size), memory_seconds,
           test_megabytes(memory_size) / memory_seconds);
    if (is_measuring) {
        // Fifty times what these took when they were written, and no less than a second: a bound
        // for a mistake in the algorithm, not for a slow day.
        CHECK(clone_seconds < 12 && copy_seconds < 12 && memory_seconds < 1);
    }

    CHECK(test_directory_entry_count(test_user_path(&files, "cache")) == 0);
    test_files_end(&files);
}

static void measure_decode() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    bool is_measuring = test_is_measuring();
    uint64_t code_point_count = is_measuring ? 24ull << 20 : 1ull << 20;
    Arena text_arena = arena_create(code_point_count * 8 + (1 << 20));
    Arena decode_arena = arena_create(code_point_count * 4 + (1 << 20));
    uint64_t seed = 0xDEC0DE;
    TestText sample = test_random_text(&text_arena, code_point_count, false, &seed);
    FileText text = {};

    uint64_t start = time_now_nanoseconds();
    CHECK(file_text_decode(sample.utf8, &decode_arena, &text, nullptr) == FileResult::Ok);
    double utf8_seconds = test_seconds_since(start);
    CHECK(text.is_valid_utf8 && text.bytes.size == sample.utf8.size);
    start = time_now_nanoseconds();
    CHECK(file_text_decode(sample.utf16, &decode_arena, &text, nullptr) == FileResult::Ok);
    double utf16_seconds = test_seconds_since(start);
    CHECK(text.encoding == FileEncoding::Utf16LittleEndian && text.bytes.size == sample.utf8.size);
    CHECK(memcmp(text.bytes.data, sample.utf8.data, sample.utf8.size) == 0);
    printf("measure: file_text_decode of mixed text (three in ten code points are not ASCII): UTF-8 %.0f MB in %.3f s "
           "(%.0f MB/s), UTF-16 %.0f MB in %.3f s (%.0f MB/s)\n",
           test_megabytes(sample.utf8.size), utf8_seconds, test_megabytes(sample.utf8.size) / utf8_seconds,
           test_megabytes(sample.utf16.size), utf16_seconds, test_megabytes(sample.utf16.size) / utf16_seconds);

    // Plain ASCII, the common case, in both encodings.
    uint64_t ascii_size = is_measuring ? 30ull << 20 : 2ull << 20;
    uint8_t *ascii = memory_reserve(ascii_size);
    uint8_t *ascii_utf16 = memory_reserve(ascii_size * 2 + 2);
    ascii_utf16[0] = 0xFF;
    ascii_utf16[1] = 0xFE;
    for (uint64_t offset = 0; offset < ascii_size; offset += 1) {
        ascii[offset] = offset % 61 == 60 ? '\n' : (uint8_t)('a' + random_next(&seed) % 26);
        ascii_utf16[2 + offset * 2] = ascii[offset];
    }
    arena_rewind(&decode_arena, 0);
    start = time_now_nanoseconds();
    CHECK(file_text_decode({ascii, ascii_size}, &decode_arena, &text, nullptr) == FileResult::Ok);
    double ascii_seconds = test_seconds_since(start);
    CHECK(text.is_valid_utf8 && text.bytes.data == ascii);
    Arena ascii_arena = arena_create(ascii_size + (1 << 20));
    start = time_now_nanoseconds();
    CHECK(file_text_decode({ascii_utf16, ascii_size * 2 + 2}, &ascii_arena, &text, nullptr) == FileResult::Ok);
    double ascii_utf16_seconds = test_seconds_since(start);
    CHECK(text.encoding == FileEncoding::Utf16LittleEndian && text.bytes.size == ascii_size);
    CHECK(memcmp(text.bytes.data, ascii, ascii_size) == 0);
    printf(
        "measure: file_text_decode of ASCII text: UTF-8 %.0f MB in %.3f s (%.0f MB/s), UTF-16 %.0f MB in %.3f s (%.0f MB/s)\n",
        test_megabytes(ascii_size), ascii_seconds, test_megabytes(ascii_size) / ascii_seconds,
        test_megabytes(ascii_size * 2 + 2), ascii_utf16_seconds, test_megabytes(ascii_size * 2 + 2) / ascii_utf16_seconds);
    if (is_measuring) CHECK(utf8_seconds < 4 && utf16_seconds < 27 && ascii_seconds < 1 && ascii_utf16_seconds < 5);

    arena_destroy(&ascii_arena);
    memory_release(ascii, ascii_size);
    memory_release(ascii_utf16, ascii_size * 2 + 2);
    arena_destroy(&text_arena);
    arena_destroy(&decode_arena);
    test_files_end(&files);
}

int32_t main() {
    test_decode_keeps_bytes();
    test_decode_utf8_byte_order_mark();
    test_decode_utf16_converts();
    test_decode_utf16_unconverted();
    test_decode_line_terminators();
    test_decode_arena_full_and_cancelled();
    test_load_files_in_memory();
    test_load_private_copy();
    test_load_changing_file();
    test_load_results();
    test_identity_read();
    test_read_all();
    test_directory_list();
    test_path_resolve();
    test_user_directory_path();
    test_load_from_volume_that_goes_away();
    measure_load();
    measure_decode();
    return test_finish("file_load");
}
