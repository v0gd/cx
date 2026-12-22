#include <cstdio>
#include <cstring>

#include "app/indentation.h"
#include "test.h"

// indentation_detect against texts whose style is known, and against input that is no text at all.

static IndentationStyle detect(const char *text) {
    return indentation_detect(string_from_c_string(text));
}

static bool is_spaces(IndentationStyle style, uint32_t width) {
    return style.is_detected && style.should_indent_with_spaces && style.indent_width == width;
}

static bool is_tab_characters(IndentationStyle style) {
    return style.is_detected && !style.should_indent_with_spaces && style.indent_width == 0;
}

static void test_styles() {
    CHECK(!detect("").is_detected && !detect("\n\n\n").is_detected && !detect("no indentation\nat all\n").is_detected);
    CHECK(is_spaces(detect("if (a) {\n    b();\n    if (c) {\n        d();\n    }\n}\n"), 4));
    CHECK(is_spaces(detect("a:\n  b:\n    c: 1\n    d: 2\n  e:\n    f: 3\n"), 2));
    CHECK(is_spaces(detect("a\n   b\n      c\n   d\n"), 3));
    CHECK(is_spaces(detect("def f():\n        return 1\n"), 8));
    CHECK(is_tab_characters(detect("a {\n\tb\n\t\tc\n}\n")));
    // CRLF, and a last line without a line terminator.
    CHECK(is_spaces(detect("a {\r\n  b\r\n    c\r\n}"), 2) && is_tab_characters(detect("a\r\n\tb")));
    // Lines of spaces or tab characters only say nothing.
    CHECK(!detect("a\n    \n\t\t\n        \r\nb\n").is_detected);
    // One leading space is alignment: the comment decides nothing, the code below it does.
    CHECK(is_spaces(detect("/*\n * a comment\n * of three lines\n */\nint f() {\n    return 1;\n}\n"), 4));
    CHECK(!detect("/*\n * only a comment\n */\n").is_detected);
    // The majority wins between the two characters; a tie goes to spaces.
    CHECK(is_tab_characters(detect("a\n\tb\n\tc\n  d\n")) && is_spaces(detect("a\n\tb\n  c\n  d\n"), 2));
    CHECK(is_spaces(detect("a\n\tb\n  c\n"), 2));
    // Spaces behind a leading tab character belong to the tab line.
    CHECK(is_tab_characters(detect("a\n\t  b\n\t  c\n")));
    // Mixed widths: the most frequent step, the smaller on a tie.
    CHECK(is_spaces(detect("a\n  b\n    c\n        d\n"), 2));
    CHECK(is_spaces(detect("a\n    b\n  c\n"), 2) && is_spaces(detect("a\n    b\na\n  c\n"), 4));
    // Deeper than the widest step that counts: the smallest indentation decides, when it is small enough.
    CHECK(!detect("a\n            b\n").is_detected);
    CHECK(is_spaces(detect("a\n      b\n                  c\n"), 6));
}

static void test_pathological() {
    constexpr uint64_t SIZE = 64 * 1024;
    static uint8_t bytes[SIZE];
    // One line of spaces, one line of text, nothing but newlines, every byte value, zero bytes.
    memset(bytes, ' ', SIZE);
    CHECK(!indentation_detect({bytes, SIZE}).is_detected);
    memset(bytes, 'x', SIZE);
    CHECK(!indentation_detect({bytes, SIZE}).is_detected);
    memset(bytes, '\n', SIZE);
    CHECK(!indentation_detect({bytes, SIZE}).is_detected);
    memset(bytes, 0, SIZE);
    CHECK(!indentation_detect({bytes, SIZE}).is_detected);
    for (uint64_t index = 0; index < SIZE; index += 1) bytes[index] = (uint8_t)(index * 7 + index / 251);
    indentation_detect({bytes, SIZE});
    // The worst case for the work per byte: every line is " x".
    for (uint64_t index = 0; index < SIZE; index += 1) bytes[index] = (uint8_t)(" x\n"[index % 3]);
    TestTimes start = test_times_now();
    IndentationStyle style = {};
    for (uint32_t round = 0; round < 100; round += 1) style = indentation_detect({bytes, SIZE});
    TestTimes times = test_times_since(start);
    double milliseconds = (double)times.clock_nanoseconds / 1e6 / 100.0;
    printf("  indentation_detect of 64 KB of two-byte lines: %.3f ms\n", milliseconds);
    CHECK(!style.is_detected && (double)times.thread_nanoseconds / 1e6 / 100.0 < 50.0);
    // Every prefix of a text is a valid sample.
    const char *text = "a {\n  b {\n    c\n  }\n\td\n}\r\n";
    for (uint64_t size = 0; size <= strlen(text); size += 1) indentation_detect({(const uint8_t *)text, size});
}

int main() {
    test_styles();
    test_pathological();
    return test_finish("app_indentation");
}
