#include "platform/platform_internal.h"

static bool is_continuation_byte(uint8_t byte) {
    return (byte & 0xC0) == 0x80;
}

// The size of the valid UTF-8 sequence that starts at data[0], or 0 when there is none: overlong
// forms, surrogates, values above U+10FFFF and sequences cut off by `available_size` are invalid.
static uint64_t valid_sequence_size(const uint8_t *data, uint64_t available_size) {
    uint8_t first = data[0];
    if (first < 0x80) return 1;
    if (first < 0xC2) return 0;
    if (first < 0xE0) return available_size >= 2 && is_continuation_byte(data[1]) ? 2 : 0;
    if (first < 0xF0) {
        if (available_size < 3) return 0;
        uint8_t second_minimum = first == 0xE0 ? 0xA0 : 0x80;
        uint8_t second_maximum = first == 0xED ? 0x9F : 0xBF;
        return data[1] >= second_minimum && data[1] <= second_maximum && is_continuation_byte(data[2]) ? 3 : 0;
    }
    if (first < 0xF5) {
        if (available_size < 4) return 0;
        uint8_t second_minimum = first == 0xF0 ? 0x90 : 0x80;
        uint8_t second_maximum = first == 0xF4 ? 0x8F : 0xBF;
        bool is_valid = data[1] >= second_minimum && data[1] <= second_maximum && is_continuation_byte(data[2]) &&
                        is_continuation_byte(data[3]);
        return is_valid ? 4 : 0;
    }
    return 0;
}

static uint64_t ascii_prefix_size(const uint8_t *data, uint64_t size) {
    constexpr uint64_t HIGH_BITS = 0x8080808080808080ull;
    uint64_t offset = 0;
    while (size - offset >= 8) {
        uint64_t word;
        memcpy(&word, data + offset, 8);
        if ((word & HIGH_BITS) != 0) break;
        offset += 8;
    }
    while (offset < size && data[offset] < 0x80) offset += 1;
    return offset;
}

constexpr uint8_t REPLACEMENT_CHARACTER[3] = {0xEF, 0xBF, 0xBD};

uint64_t platform_text_sanitized_size(String text) {
    uint64_t sanitized_size = 0;
    uint64_t offset = 0;
    while (offset < text.size) {
        uint64_t ascii_size = ascii_prefix_size(text.data + offset, text.size - offset);
        offset += ascii_size;
        sanitized_size += ascii_size;
        if (offset == text.size) break;
        uint64_t sequence_size = valid_sequence_size(text.data + offset, text.size - offset);
        sanitized_size += sequence_size == 0 ? sizeof(REPLACEMENT_CHARACTER) : sequence_size;
        offset += sequence_size == 0 ? 1 : sequence_size;
    }
    return sanitized_size;
}

void platform_text_sanitize(String text, uint8_t *target) {
    uint64_t offset = 0;
    while (offset < text.size) {
        uint64_t ascii_size = ascii_prefix_size(text.data + offset, text.size - offset);
        memcpy(target, text.data + offset, ascii_size);
        offset += ascii_size;
        target += ascii_size;
        if (offset == text.size) break;
        uint64_t sequence_size = valid_sequence_size(text.data + offset, text.size - offset);
        if (sequence_size == 0) {
            memcpy(target, REPLACEMENT_CHARACTER, sizeof(REPLACEMENT_CHARACTER));
            target += sizeof(REPLACEMENT_CHARACTER);
            offset += 1;
        } else {
            memcpy(target, text.data + offset, sequence_size);
            target += sequence_size;
            offset += sequence_size;
        }
    }
}

static bool is_high_surrogate(uint16_t unit) {
    return unit >= 0xD800 && unit <= 0xDBFF;
}

static bool is_low_surrogate(uint16_t unit) {
    return unit >= 0xDC00 && unit <= 0xDFFF;
}

uint64_t platform_text_utf16_to_utf8_size(const uint16_t *units, uint64_t unit_count) {
    uint64_t size = 0;
    for (uint64_t index = 0; index < unit_count; index += 1) {
        uint16_t unit = units[index];
        if (unit < 0x80) {
            size += 1;
        } else if (unit < 0x800) {
            size += 2;
        } else if (is_high_surrogate(unit) && index + 1 < unit_count && is_low_surrogate(units[index + 1])) {
            size += 4;
            index += 1;
        } else {
            size += 3;
        }
    }
    return size;
}

void platform_text_utf16_to_utf8(const uint16_t *units, uint64_t unit_count, uint8_t *target) {
    for (uint64_t index = 0; index < unit_count; index += 1) {
        uint32_t code_point = units[index];
        if (is_high_surrogate(units[index]) && index + 1 < unit_count && is_low_surrogate(units[index + 1])) {
            code_point = 0x10000 + ((code_point - 0xD800) << 10) + ((uint32_t)units[index + 1] - 0xDC00);
            index += 1;
        } else if (code_point >= 0xD800 && code_point <= 0xDFFF) {
            code_point = 0xFFFD;
        }
        if (code_point < 0x80) {
            *target++ = (uint8_t)code_point;
        } else if (code_point < 0x800) {
            *target++ = (uint8_t)(0xC0 | (code_point >> 6));
            *target++ = (uint8_t)(0x80 | (code_point & 0x3F));
        } else if (code_point < 0x10000) {
            *target++ = (uint8_t)(0xE0 | (code_point >> 12));
            *target++ = (uint8_t)(0x80 | ((code_point >> 6) & 0x3F));
            *target++ = (uint8_t)(0x80 | (code_point & 0x3F));
        } else {
            *target++ = (uint8_t)(0xF0 | (code_point >> 18));
            *target++ = (uint8_t)(0x80 | ((code_point >> 12) & 0x3F));
            *target++ = (uint8_t)(0x80 | ((code_point >> 6) & 0x3F));
            *target++ = (uint8_t)(0x80 | (code_point & 0x3F));
        }
    }
}

uint64_t platform_text_cut_size(String text, uint64_t size) {
    if (size >= text.size) return text.size;
    // A code point has at most three continuation bytes, which bounds the way back.
    for (uint32_t step = 0; step < 3 && size > 0 && is_continuation_byte(text.data[size]); step += 1) size -= 1;
    return size;
}
