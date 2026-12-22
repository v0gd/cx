#pragma once

#include <cstdio>
#include <cstring>

#include "base/base.h"

// Every pair of a base text and a document text that end differently, for the tests of the diff at
// the end of a file: the last line unchanged, modified, added and removed, each with and without
// the final newline on either side and with both line terminators; an empty file on either side;
// newlines only.

constexpr uint32_t FILE_END_TEXT_CAPACITY = 64;
constexpr uint32_t FILE_END_CAPACITY = 128;

struct FileEnd {
    char base_text[FILE_END_TEXT_CAPACITY];
    char document_text[FILE_END_TEXT_CAPACITY];
};

static FileEnd file_ends[FILE_END_CAPACITY];
static uint32_t file_end_count;

static inline void file_ends_add(const char *base_text, const char *document_text) {
    ASSERT(file_end_count < FILE_END_CAPACITY);
    FileEnd *file_end = &file_ends[file_end_count];
    file_end_count += 1;
    snprintf(file_end->base_text, sizeof(file_end->base_text), "%s", base_text);
    snprintf(file_end->document_text, sizeof(file_end->document_text), "%s", document_text);
}

static inline void file_end_join(char *text, const char *const *lines, uint32_t line_count, const char *line_terminator,
                                 bool has_final_newline) {
    text[0] = 0;
    for (uint32_t line = 0; line < line_count; line += 1) {
        strlcat(text, lines[line], FILE_END_TEXT_CAPACITY);
        if (line + 1 < line_count || has_final_newline) strlcat(text, line_terminator, FILE_END_TEXT_CAPACITY);
    }
}

// Fills `file_ends`; a second call adds nothing.
static inline void file_ends_fill() {
    if (file_end_count > 0) return;
    const char *base_lines[] = {"one", "two", "three"};
    const char *modified_lines[] = {"one", "two", "THREE"};
    const char *added_lines[] = {"one", "two", "three", "four"};
    const char *const *document_lines[] = {base_lines, modified_lines, added_lines, base_lines};
    uint32_t document_line_counts[] = {3, 3, 4, 2};
    const char *line_terminators[] = {"\n", "\r\n"};
    for (uint32_t terminator = 0; terminator < 2; terminator += 1) {
        for (uint32_t change = 0; change < 4; change += 1) {
            for (uint32_t ends = 0; ends < 4; ends += 1) {
                char base_text[FILE_END_TEXT_CAPACITY];
                char document_text[FILE_END_TEXT_CAPACITY];
                file_end_join(base_text, base_lines, 3, line_terminators[terminator], (ends & 1) != 0);
                file_end_join(document_text, document_lines[change], document_line_counts[change],
                              line_terminators[terminator], (ends & 2) != 0);
                file_ends_add(base_text, document_text);
            }
        }
    }
    const char *other_sides[] = {"", "a", "a\n", "a\r\n", "\n", "\n\n", "\r\n", "a\nb", "a\nb\n", "a\n\n"};
    for (uint32_t index = 0; index < sizeof(other_sides) / sizeof(other_sides[0]); index += 1) {
        file_ends_add("", other_sides[index]);
        if (index > 0) file_ends_add(other_sides[index], "");
    }
    const char *newlines[] = {"\n", "\n\n", "\n\n\n"};
    const char *carriage_return_newlines[] = {"\r\n", "\r\n\r\n", "\r\n\r\n\r\n"};
    for (uint32_t base = 0; base < 3; base += 1) {
        for (uint32_t document = 0; document < 3; document += 1) {
            file_ends_add(newlines[base], newlines[document]);
            file_ends_add(carriage_return_newlines[base], carriage_return_newlines[document]);
        }
        file_ends_add(newlines[base], "a");
        file_ends_add("a", newlines[base]);
        file_ends_add(newlines[base], "\n\na");
        file_ends_add("a\n\n", newlines[base]);
    }
}
