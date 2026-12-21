#include "text/utf8.h"

static bool is_continuation_byte(uint8_t byte) {
    return (byte & 0xC0) == 0x80;
}

DecodedCodePoint utf8_decode(const uint8_t *data, uint64_t available_size) {
    ASSERT(available_size >= 1);
    DecodedCodePoint invalid = {INVALID_CODE_POINT, 1};
    uint8_t first = data[0];
    if (first < 0x80) return {first, 1};
    if (first < 0xC2) return invalid;

    // The second byte has a narrower range after E0, ED, F0 and F4, which is what excludes
    // overlong forms, surrogates and values above U+10FFFF.
    if (first < 0xE0) {
        if (available_size < 2 || !is_continuation_byte(data[1])) return invalid;
        return {((uint32_t)(first & 0x1F) << 6) | (uint32_t)(data[1] & 0x3F), 2};
    }
    if (first < 0xF0) {
        if (available_size < 3) return invalid;
        uint8_t second_minimum = first == 0xE0 ? 0xA0 : 0x80;
        uint8_t second_maximum = first == 0xED ? 0x9F : 0xBF;
        if (data[1] < second_minimum || data[1] > second_maximum || !is_continuation_byte(data[2])) return invalid;
        return {((uint32_t)(first & 0x0F) << 12) | ((uint32_t)(data[1] & 0x3F) << 6) | (uint32_t)(data[2] & 0x3F), 3};
    }
    if (first < 0xF5) {
        if (available_size < 4) return invalid;
        uint8_t second_minimum = first == 0xF0 ? 0x90 : 0x80;
        uint8_t second_maximum = first == 0xF4 ? 0x8F : 0xBF;
        if (data[1] < second_minimum || data[1] > second_maximum || !is_continuation_byte(data[2]) ||
            !is_continuation_byte(data[3])) {
            return invalid;
        }
        return {((uint32_t)(first & 0x07) << 18) | ((uint32_t)(data[1] & 0x3F) << 12) |
                    ((uint32_t)(data[2] & 0x3F) << 6) | (uint32_t)(data[3] & 0x3F),
                4};
    }
    return invalid;
}

uint32_t utf8_encode(uint32_t code_point, uint8_t *bytes, uint64_t capacity) {
    ASSERT(code_point <= 0x10FFFF && (code_point < 0xD800 || code_point > 0xDFFF));
    uint32_t size = code_point < 0x80 ? 1 : (code_point < 0x800 ? 2 : (code_point < 0x10000 ? 3 : 4));
    if (size > capacity) return 0;
    if (code_point < 0x80) {
        bytes[0] = (uint8_t)code_point;
        return 1;
    }
    if (code_point < 0x800) {
        bytes[0] = (uint8_t)(0xC0 | (code_point >> 6));
        bytes[1] = (uint8_t)(0x80 | (code_point & 0x3F));
        return 2;
    }
    if (code_point < 0x10000) {
        bytes[0] = (uint8_t)(0xE0 | (code_point >> 12));
        bytes[1] = (uint8_t)(0x80 | ((code_point >> 6) & 0x3F));
        bytes[2] = (uint8_t)(0x80 | (code_point & 0x3F));
        return 3;
    }
    bytes[0] = (uint8_t)(0xF0 | (code_point >> 18));
    bytes[1] = (uint8_t)(0x80 | ((code_point >> 12) & 0x3F));
    bytes[2] = (uint8_t)(0x80 | ((code_point >> 6) & 0x3F));
    bytes[3] = (uint8_t)(0x80 | (code_point & 0x3F));
    return 4;
}

uint64_t utf8_ascii_prefix_size(String text) {
    constexpr uint64_t HIGH_BITS = 0x8080808080808080ull;
    uint64_t offset = 0;
    while (text.size - offset >= 32) {
        uint64_t words[4];
        memcpy(words, text.data + offset, 32);
        if (((words[0] | words[1] | words[2] | words[3]) & HIGH_BITS) != 0) break;
        offset += 32;
    }
    while (text.size - offset >= 8) {
        uint64_t word;
        memcpy(&word, text.data + offset, 8);
        if ((word & HIGH_BITS) != 0) {
            // Little-endian: the lowest set high bit belongs to the first non-ASCII byte.
            return offset + (uint64_t)__builtin_ctzll(word & HIGH_BITS) / 8;
        }
        offset += 8;
    }
    while (offset < text.size && text.data[offset] < 0x80) offset += 1;
    return offset;
}

bool utf8_is_valid(String text) {
    uint64_t offset = 0;
    while (offset < text.size) {
        offset += utf8_ascii_prefix_size({text.data + offset, text.size - offset});
        if (offset == text.size) break;
        DecodedCodePoint decoded = utf8_decode(text.data + offset, text.size - offset);
        if (decoded.code_point == INVALID_CODE_POINT) return false;
        offset += decoded.size;
    }
    return true;
}

uint64_t utf8_step_start(String text, uint64_t offset) {
    ASSERT(offset <= text.size);
    if (offset == text.size || !is_continuation_byte(text.data[offset])) return offset;
    // A byte that is not a continuation byte always begins a step, so the only way `offset` can be
    // inside a step is a valid sequence whose lead byte is among the three bytes before it.
    for (uint64_t distance = 1; distance <= 3 && distance <= offset; distance += 1) {
        uint64_t start = offset - distance;
        if (is_continuation_byte(text.data[start])) continue;
        DecodedCodePoint decoded = utf8_decode(text.data + start, text.size - start);
        return decoded.size > distance ? start : offset;
    }
    return offset;
}
