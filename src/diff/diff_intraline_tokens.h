#pragma once

#include "base/base.h"

// The tokens diff_intraline compares, as diff/diff.h defines them. Private to src/diff and its tests.

enum struct DiffIntralineTokenKind : uint8_t {
    Word,
    Number,
    Whitespace,
    LongSequence,   // starts with a byte of 0xE0 and above
    Other,
};

// The end offset and the kind of the token that starts at `start_offset`, which is below line.size
// and is 0 or the end of another token. O(size of the token).
uint32_t diff_intraline_token_end(String line, uint32_t start_offset, DiffIntralineTokenKind *kind);
