#pragma once

#include "base/base.h"
#include "text/document.h"

// Literal search in a document. The caller chooses the range, which is how a search over a huge
// document is cut into steps: each call costs O(range size + pattern size) and no extra memory.

constexpr uint64_t SEARCH_PATTERN_SIZE_LIMIT = 64 * 1024;

struct SearchOptions {
    bool is_case_sensitive;   // when false, ASCII letters match either case; other bytes must be equal
    bool is_whole_word;       // the match must not touch a Word character (unicode.h) on either side
};

// The first match that starts in [start_offset, end_offset), or INVALID_OFFSET. A match may extend
// past end_offset. `pattern` is not empty and at most SEARCH_PATTERN_SIZE_LIMIT bytes.
uint64_t document_search_forward(const Document *document, String pattern, SearchOptions options, uint64_t start_offset,
                                 uint64_t end_offset);
// The last match that starts in [start_offset, end_offset), or INVALID_OFFSET.
uint64_t document_search_backward(const Document *document, String pattern, SearchOptions options, uint64_t start_offset,
                                  uint64_t end_offset);
