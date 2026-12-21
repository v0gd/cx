#include "base/memory.h"
#include "test.h"
#include "text/utf8.h"

// The oracle reads the code point from the bit pattern and then judges the value, where utf8_decode
// judges the bytes by range.
static DecodedCodePoint reference_decode(const uint8_t *data, uint64_t available_size) {
    DecodedCodePoint invalid = {INVALID_CODE_POINT, 1};
    uint8_t first = data[0];
    uint32_t size = 0;
    uint32_t code_point = 0;
    uint32_t smallest_for_size = 0;
    if ((first & 0x80) == 0x00) {
        return {first, 1};
    } else if ((first & 0xE0) == 0xC0) {
        size = 2;
        code_point = first & 0x1F;
        smallest_for_size = 0x80;
    } else if ((first & 0xF0) == 0xE0) {
        size = 3;
        code_point = first & 0x0F;
        smallest_for_size = 0x800;
    } else if ((first & 0xF8) == 0xF0) {
        size = 4;
        code_point = first & 0x07;
        smallest_for_size = 0x10000;
    } else {
        return invalid;
    }
    if (available_size < size) return invalid;
    for (uint32_t index = 1; index < size; index += 1) {
        if ((data[index] & 0xC0) != 0x80) return invalid;
        code_point = (code_point << 6) | (data[index] & 0x3F);
    }
    if (code_point < smallest_for_size) return invalid;
    if (code_point >= 0xD800 && code_point <= 0xDFFF) return invalid;
    if (code_point > 0x10FFFF) return invalid;
    return {code_point, size};
}

static bool decodes_equal(DecodedCodePoint a, DecodedCodePoint b) {
    return a.code_point == b.code_point && a.size == b.size;
}

static void test_decode_every_scalar_value() {
    uint64_t mismatch_count = 0;
    for (uint32_t code_point = 0; code_point <= 0x10FFFF; code_point += 1) {
        if (code_point >= 0xD800 && code_point <= 0xDFFF) continue;
        uint8_t bytes[4] = {};
        uint32_t size = utf8_encode(code_point, bytes, sizeof(bytes));
        DecodedCodePoint decoded = utf8_decode(bytes, size);
        if (decoded.code_point != code_point || decoded.size != size) mismatch_count += 1;
        // Cut off before its last byte, a sequence is invalid and consumes one byte.
        if (size > 1) {
            DecodedCodePoint cut = utf8_decode(bytes, size - 1);
            if (cut.code_point != INVALID_CODE_POINT || cut.size != 1) mismatch_count += 1;
        }
    }
    CHECK(mismatch_count == 0);
}

// The form of every scalar value fits a buffer of exactly its size; a smaller buffer is refused and
// stays as it was, and no call writes behind the capacity it was given.
static void test_encode_capacity() {
    constexpr uint8_t UNWRITTEN = 0xAA;
    uint64_t mismatch_count = 0;
    uint64_t size_counts[5] = {};
    for (uint32_t code_point = 0; code_point <= 0x10FFFF; code_point += 1) {
        if (code_point >= 0xD800 && code_point <= 0xDFFF) continue;
        uint8_t expected[4];
        uint32_t size = utf8_encode(code_point, expected, sizeof(expected));
        if (size < 1 || size > 4) {
            mismatch_count += 1;
            continue;
        }
        size_counts[size] += 1;
        for (uint32_t capacity = 0; capacity <= 5; capacity += 1) {
            uint8_t bytes[8];
            memset(bytes, UNWRITTEN, sizeof(bytes));
            uint32_t written_size = utf8_encode(code_point, bytes, capacity);
            uint32_t expected_size = capacity < size ? 0 : size;
            if (written_size != expected_size || memcmp(bytes, expected, expected_size) != 0) mismatch_count += 1;
            for (uint32_t index = expected_size; index < sizeof(bytes); index += 1) {
                if (bytes[index] != UNWRITTEN) mismatch_count += 1;
            }
        }
    }
    CHECK(mismatch_count == 0);
    CHECK(size_counts[1] == 0x80 && size_counts[2] == 0x780 && size_counts[3] == 0xF000 && size_counts[4] == 0x100000);
}

static void test_decode_against_reference() {
    uint64_t mismatch_count = 0;
    uint8_t bytes[4] = {};
    // Every lead byte with every pair of following bytes, as 3 and as 2 available bytes.
    for (uint32_t first = 0; first < 256; first += 1) {
        for (uint32_t second = 0; second < 256; second += 1) {
            for (uint32_t third = 0; third < 256; third += 1) {
                bytes[0] = (uint8_t)first;
                bytes[1] = (uint8_t)second;
                bytes[2] = (uint8_t)third;
                bytes[3] = 0x80;
                for (uint64_t available_size = 1; available_size <= 4; available_size += 1) {
                    if (!decodes_equal(utf8_decode(bytes, available_size), reference_decode(bytes, available_size))) {
                        mismatch_count += 1;
                    }
                }
            }
        }
    }
    // Four-byte forms: every lead byte from F0 with every second byte, and all kinds of third and fourth.
    const uint8_t tails[] = {0x00, 0x7F, 0x80, 0x8F, 0x90, 0xA0, 0xBF, 0xC0, 0xFF};
    for (uint32_t first = 0xF0; first < 256; first += 1) {
        for (uint32_t second = 0; second < 256; second += 1) {
            for (uint8_t third : tails) {
                for (uint8_t fourth : tails) {
                    bytes[0] = (uint8_t)first;
                    bytes[1] = (uint8_t)second;
                    bytes[2] = third;
                    bytes[3] = fourth;
                    if (!decodes_equal(utf8_decode(bytes, 4), reference_decode(bytes, 4))) mismatch_count += 1;
                }
            }
        }
    }
    uint64_t random_state = 7;
    for (uint32_t round = 0; round < 4000000; round += 1) {
        uint64_t random = random_next(&random_state);
        memcpy(bytes, &random, 4);
        if (!decodes_equal(utf8_decode(bytes, 4), reference_decode(bytes, 4))) mismatch_count += 1;
    }
    CHECK(mismatch_count == 0);
}

static void test_decode_known_cases() {
    const uint8_t overlong_slash[] = {0xC0, 0xAF};
    const uint8_t overlong_nul[] = {0xE0, 0x80, 0x80};
    const uint8_t surrogate[] = {0xED, 0xA0, 0x80};
    const uint8_t above_maximum[] = {0xF4, 0x90, 0x80, 0x80};
    const uint8_t maximum_scalar[] = {0xF4, 0x8F, 0xBF, 0xBF};
    const uint8_t euro[] = {0xE2, 0x82, 0xAC};
    CHECK(utf8_decode(overlong_slash, 2).code_point == INVALID_CODE_POINT);
    CHECK(utf8_decode(overlong_nul, 3).code_point == INVALID_CODE_POINT);
    CHECK(utf8_decode(surrogate, 3).code_point == INVALID_CODE_POINT);
    CHECK(utf8_decode(above_maximum, 4).code_point == INVALID_CODE_POINT);
    CHECK(utf8_decode(above_maximum, 4).size == 1);
    CHECK(utf8_decode(maximum_scalar, 4).code_point == 0x10FFFF);
    CHECK(utf8_decode(euro, 3).code_point == 0x20AC);
    CHECK(utf8_decode(euro, 3).size == 3);
    CHECK(utf8_decode(euro, 2).code_point == INVALID_CODE_POINT);
}

static void test_ascii_prefix_size() {
    Arena arena = arena_create(1 << 20);
    uint8_t *bytes = arena_allocate(&arena, 300, 1);
    for (uint64_t size = 0; size <= 200; size += 1) {
        for (uint64_t index = 0; index < size; index += 1) bytes[index] = (uint8_t)('a' + index % 26);
        CHECK(utf8_ascii_prefix_size({bytes, size}) == size);
        for (uint64_t position = 0; position < size; position += 1) {
            bytes[position] = 0x80;
            if (utf8_ascii_prefix_size({bytes, size}) != position) CHECK(false);
            // A second non-ASCII byte further on must not matter.
            uint8_t saved_last = bytes[size - 1];
            bytes[size - 1] = 0xFF;
            if (utf8_ascii_prefix_size({bytes, size}) != position) CHECK(false);
            bytes[size - 1] = saved_last;
            bytes[position] = (uint8_t)('a' + position % 26);
        }
    }
    arena_destroy(&arena);
}

static uint64_t reference_step_start(String text, uint64_t offset) {
    uint64_t step = 0;
    while (step < text.size) {
        uint64_t next = step + reference_decode(text.data + step, text.size - step).size;
        if (next > offset) return step;
        step = next;
    }
    return text.size;
}

static void test_step_start_and_validity() {
    Arena arena = arena_create(1 << 20);
    // Bytes drawn from a small alphabet rich in lead and continuation bytes, so that valid
    // sequences, cut-off sequences and stray continuation bytes all occur often.
    const uint8_t alphabet[] = {'a', 0x80, 0x9F, 0xA0, 0xBF, 0xC2, 0xDF, 0xE0, 0xE1, 0xED, 0xF0, 0xF1, 0xF4, 0xF5, 0xFF};
    uint64_t random_state = 11;
    uint64_t mismatch_count = 0;
    for (uint32_t round = 0; round < 20000; round += 1) {
        uint64_t size = random_next(&random_state) % 24;
        uint64_t used_size_before = arena.used_size;
        uint8_t *bytes = arena_allocate(&arena, maximum<uint64_t>(size, 1), 1);
        for (uint64_t index = 0; index < size; index += 1) {
            bytes[index] = alphabet[random_next(&random_state) % sizeof(alphabet)];
        }
        String text = {bytes, size};
        bool is_valid = true;
        for (uint64_t step = 0; step < size;) {
            DecodedCodePoint decoded = reference_decode(bytes + step, size - step);
            if (decoded.code_point == INVALID_CODE_POINT) is_valid = false;
            step += decoded.size;
        }
        if (utf8_is_valid(text) != is_valid) mismatch_count += 1;
        for (uint64_t offset = 0; offset <= size; offset += 1) {
            if (utf8_step_start(text, offset) != reference_step_start(text, offset)) mismatch_count += 1;
        }
        arena_rewind(&arena, used_size_before);
    }
    CHECK(mismatch_count == 0);

    const uint8_t valid_text[] = "plain \xC3\xA9 \xE2\x82\xAC \xF0\x9F\x98\x80 end";
    CHECK(utf8_is_valid({valid_text, sizeof(valid_text) - 1}));
    CHECK(utf8_is_valid({nullptr, 0}));
    // Long ASCII runs around one invalid byte exercise the word-at-a-time path.
    uint8_t *long_text = arena_allocate(&arena, 4096, 1);
    memset(long_text, 'x', 4096);
    CHECK(utf8_is_valid({long_text, 4096}));
    long_text[4000] = 0xC2;
    CHECK(!utf8_is_valid({long_text, 4096}));
    long_text[4001] = 0xA9;
    CHECK(utf8_is_valid({long_text, 4096}));
    arena_destroy(&arena);
}

int main() {
    test_decode_every_scalar_value();
    test_encode_capacity();
    test_decode_against_reference();
    test_decode_known_cases();
    test_ascii_prefix_size();
    test_step_start_and_validity();
    return test_finish("text_utf8");
}
