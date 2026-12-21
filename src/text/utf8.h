#pragma once

#include "base/base.h"

constexpr uint32_t INVALID_CODE_POINT = UINT32_MAX;

struct DecodedCodePoint {
    uint32_t code_point;   // INVALID_CODE_POINT when the bytes at this offset are not valid UTF-8
    uint32_t size;         // bytes consumed: 1 to 4 for a valid code point, exactly 1 otherwise
};

// Decodes the code point that starts at data[0]; `available_size` is at least 1.
// Overlong forms, surrogates, values above U+10FFFF and sequences cut off by `available_size` are
// invalid. An invalid byte is consumed alone, so every byte of arbitrary input belongs to exactly
// one decoding step and decoding always makes progress.
DecodedCodePoint utf8_decode(const uint8_t *data, uint64_t available_size);

// Writes the UTF-8 form of a Unicode scalar value to `bytes` and returns its size, 1 to 4. Returns 0
// and writes nothing when `capacity` is smaller than that size; a capacity of 4 holds every form.
uint32_t utf8_encode(uint32_t code_point, uint8_t *bytes, uint64_t capacity);

// The number of leading bytes of `text` that are below 0x80. Runs at memory speed.
uint64_t utf8_ascii_prefix_size(String text);

bool utf8_is_valid(String text);

// The largest offset <= `offset` at which utf8_decode, applied repeatedly from the start of `text`,
// would begin a step. Looks back at most 3 bytes.
uint64_t utf8_step_start(String text, uint64_t offset);
