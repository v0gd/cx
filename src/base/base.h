#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

constexpr uint32_t INVALID_INDEX = UINT32_MAX;
constexpr uint64_t INVALID_OFFSET = UINT64_MAX;
constexpr uint64_t INVALID_LINE = UINT64_MAX;

// Active in every build type: stopping is better than carrying a broken invariant into a save.
#define ASSERT(condition)                                                                                                   \
    do {                                                                                                                    \
        if (!(condition)) [[unlikely]]                                                                                      \
            assert_fail(#condition, __FILE__, __LINE__);                                                                    \
    } while (false)

[[noreturn]] void assert_fail(const char *condition, const char *file, int32_t line);

// A view of bytes owned elsewhere, not null-terminated. Text is UTF-8 unless a contract says otherwise.
struct String {
    const uint8_t *data;
    uint64_t size;
};

template <typename T> constexpr T minimum(T a, T b) {
    return a < b ? a : b;
}

template <typename T> constexpr T maximum(T a, T b) {
    return a > b ? a : b;
}

template <typename T> constexpr T clamp(T value, T low, T high) {
    return value < low ? low : (value > high ? high : value);
}

// Monotonic; unrelated to wall-clock time.
uint64_t time_now_nanoseconds();

// Not cryptographic and without a secret: equal bytes give equal hashes within one process and
// across runs, and different bytes with equal hashes can be constructed. Whoever hashes bytes that
// the user controls therefore compares the bytes too, or hashes with a secret (text/line_hash.h).
uint64_t hash_bytes(const uint8_t *data, uint64_t size);
uint64_t hash_uint64(uint64_t value);

// Deterministic pseudo-random sequence; `state` is the seed and is advanced.
uint64_t random_next(uint64_t *state);
