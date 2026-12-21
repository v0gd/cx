#include "app/indentation.h"

#include <cstring>

IndentationStyle indentation_detect(String sample) {
    uint64_t tab_line_count = 0;
    uint64_t space_line_count = 0;
    uint64_t difference_counts[INDENTATION_WIDTH_LIMIT + 1] = {};
    uint64_t smallest_space_count = UINT64_MAX;
    uint64_t previous_space_count = 0;
    uint64_t offset = 0;
    while (offset < sample.size) {
        const uint8_t *newline = (const uint8_t *)memchr(sample.data + offset, '\n', sample.size - offset);
        uint64_t line_end_offset = newline != nullptr ? (uint64_t)(newline - sample.data) : sample.size;
        uint64_t space_count = 0;
        while (offset + space_count < line_end_offset && sample.data[offset + space_count] == ' ') space_count += 1;
        uint64_t content_offset = offset + space_count;
        bool has_leading_tab = space_count == 0 && content_offset < line_end_offset && sample.data[content_offset] == '\t';
        while (content_offset < line_end_offset &&
               (sample.data[content_offset] == ' ' || sample.data[content_offset] == '\t')) {
            content_offset += 1;
        }
        bool is_blank = content_offset == line_end_offset || sample.data[content_offset] == '\r';
        if (!is_blank) {
            if (has_leading_tab) tab_line_count += 1;
            if (space_count > 0) space_line_count += 1;
            if (!has_leading_tab) {
                uint64_t difference = space_count > previous_space_count ? space_count - previous_space_count
                                                                         : previous_space_count - space_count;
                if (difference >= 2 && difference <= INDENTATION_WIDTH_LIMIT) difference_counts[difference] += 1;
                if (space_count >= 2) smallest_space_count = minimum(smallest_space_count, space_count);
                previous_space_count = space_count;
            }
        }
        offset = line_end_offset + 1;
    }
    IndentationStyle style = {};
    if (tab_line_count > space_line_count) {
        style.is_detected = true;
        return style;
    }
    uint32_t width = 0;
    for (uint32_t candidate = 2; candidate <= INDENTATION_WIDTH_LIMIT; candidate += 1) {
        if (difference_counts[candidate] > difference_counts[width]) width = candidate;
    }
    if (width == 0 && smallest_space_count <= INDENTATION_WIDTH_LIMIT) width = (uint32_t)smallest_space_count;
    if (width == 0) return style;
    style.is_detected = true;
    style.should_indent_with_spaces = true;
    style.indent_width = width;
    return style;
}
