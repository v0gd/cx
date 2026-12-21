#pragma once

#include "base/base.h"
#include "base/string.h"

// The indentation style that the text of a document already uses, so that the editor goes on in it
// (Settings.should_detect_indentation).

struct IndentationStyle {
    bool is_detected;                 // false when no line of the sample is indented
    bool should_indent_with_spaces;
    uint32_t indent_width; // cells per level when spaces are used, 1 to INDENTATION_WIDTH_LIMIT; 0 for tab characters
};

constexpr uint32_t INDENTATION_WIDTH_LIMIT = 8;

// Looks at the lines of `sample`, the first bytes of a document. A line counts when its first byte
// that is neither a space nor a tab character is not a line terminator. Tab characters win when
// more lines start with one than with a space. Otherwise the width is the most frequent difference
// between the leading spaces of a line and of the line counted before it, among the differences
// from 2 to INDENTATION_WIDTH_LIMIT (the smaller on a tie); when there is no such difference, the
// smallest number of leading spaces of 2 or more, at most INDENTATION_WIDTH_LIMIT. One space alone
// is taken for alignment (the continuation lines of a comment), not for indentation.
// O(sample.size); a line of any length costs its leading spaces and one search for its newline.
IndentationStyle indentation_detect(String sample);
