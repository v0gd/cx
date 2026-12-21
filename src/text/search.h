#pragma once

#include "base/base.h"
#include "text/document.h"

// Literal search in a document. The caller chooses the range, which is how a search over a huge
// document is cut into steps. Each call costs O(range size + pattern size) for every input,
// including a pattern and a text that consist of one repeated byte, and uses no memory beyond a
// fixed amount of stack; the matcher is written for that bound (string_find does not meet it).

constexpr uint64_t SEARCH_PATTERN_SIZE_LIMIT = 64 * 1024;

struct SearchOptions {
    bool is_case_sensitive;   // when false, ASCII letters match either case; other bytes must be equal
    // If the first code point of the pattern is of class Word (text/unicode.h), the code point
    // before the match is not; if the last code point of the pattern is of class Word, the code
    // point after the match is not.
    bool is_whole_word;
};

// The first match that starts in [start_offset, end_offset), or INVALID_OFFSET. A match may extend
// past end_offset. `pattern` is not empty and at most SEARCH_PATTERN_SIZE_LIMIT bytes; it may hold
// any bytes.
//
// A match is reported only if its start and its end are offsets at which utf8_decode begins a step
// in the document, so a pattern that is not valid UTF-8 never matches inside a code point. A match
// may still start or end inside a cluster or between '\r' and '\n'; the caller decides what a
// selection or a replacement does with that.
uint64_t document_search_forward(const Document *document, String pattern, SearchOptions options, uint64_t start_offset,
                                 uint64_t end_offset);
// The last match that starts in [start_offset, end_offset), or INVALID_OFFSET.
uint64_t document_search_backward(const Document *document, String pattern, SearchOptions options, uint64_t start_offset,
                                  uint64_t end_offset);
