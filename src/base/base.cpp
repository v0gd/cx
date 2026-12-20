#include "base/base.h"

#include <cstdio>
#include <cstdlib>
#include <time.h>

void assert_fail(const char *condition, const char *file, int32_t line) {
    fprintf(stderr, "ASSERT failed: %s (%s:%d)\n", condition, file, line);
    abort();
}

uint64_t time_now_nanoseconds() {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static uint64_t read_uint64(const uint8_t *data) {
    uint64_t value;
    memcpy(&value, data, sizeof(value));
    return value;
}

static uint64_t read_uint32(const uint8_t *data) {
    uint32_t value;
    memcpy(&value, data, sizeof(value));
    return value;
}

static uint64_t multiply_mix(uint64_t a, uint64_t b) {
    __uint128_t product = (__uint128_t)a * b;
    return (uint64_t)product ^ (uint64_t)(product >> 64);
}

constexpr uint64_t HASH_SECRET_0 = 0xa0761d6478bd642full;
constexpr uint64_t HASH_SECRET_1 = 0xe7037ed1a0b428dbull;
constexpr uint64_t HASH_SECRET_2 = 0x8ebc6af09c88c6e3ull;
constexpr uint64_t HASH_SECRET_3 = 0x589965cc75374cc3ull;

// The wyhash construction: three independent 16-byte lanes for long input, one 128-bit multiply to finish.
uint64_t hash_bytes(const uint8_t *data, uint64_t size) {
    uint64_t seed = HASH_SECRET_0;
    uint64_t a = 0;
    uint64_t b = 0;
    if (size <= 16) {
        if (size >= 4) {
            uint64_t middle = (size >> 3) << 2;
            a = (read_uint32(data) << 32) | read_uint32(data + middle);
            b = (read_uint32(data + size - 4) << 32) | read_uint32(data + size - 4 - middle);
        } else if (size > 0) {
            a = ((uint64_t)data[0] << 16) | ((uint64_t)data[size >> 1] << 8) | data[size - 1];
        }
    } else {
        const uint8_t *position = data;
        uint64_t remaining = size;
        if (remaining > 48) {
            uint64_t seed_1 = seed;
            uint64_t seed_2 = seed;
            do {
                seed = multiply_mix(read_uint64(position) ^ HASH_SECRET_1, read_uint64(position + 8) ^ seed);
                seed_1 = multiply_mix(read_uint64(position + 16) ^ HASH_SECRET_2, read_uint64(position + 24) ^ seed_1);
                seed_2 = multiply_mix(read_uint64(position + 32) ^ HASH_SECRET_3, read_uint64(position + 40) ^ seed_2);
                position += 48;
                remaining -= 48;
            } while (remaining > 48);
            seed ^= seed_1 ^ seed_2;
        }
        while (remaining > 16) {
            seed = multiply_mix(read_uint64(position) ^ HASH_SECRET_1, read_uint64(position + 8) ^ seed);
            position += 16;
            remaining -= 16;
        }
        // The last 16 bytes of the input, which may overlap bytes already mixed.
        a = read_uint64(position + remaining - 16);
        b = read_uint64(position + remaining - 8);
    }
    return multiply_mix(HASH_SECRET_1 ^ size, multiply_mix(a ^ HASH_SECRET_1, b ^ seed));
}

uint64_t hash_uint64(uint64_t value) {
    return multiply_mix(value ^ HASH_SECRET_0, HASH_SECRET_1);
}

uint64_t random_next(uint64_t *state) {
    *state += 0x9e3779b97f4a7c15ull;
    uint64_t value = *state;
    value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ull;
    value = (value ^ (value >> 27)) * 0x94d049bb133111ebull;
    return value ^ (value >> 31);
}
