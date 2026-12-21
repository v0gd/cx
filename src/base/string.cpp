#include "base/string.h"

String string_from_c_string(const char *c_string) {
    return String{(const uint8_t *)c_string, strlen(c_string)};
}

bool string_equals(String a, String b) {
    return a.size == b.size && (a.size == 0 || memcmp(a.data, b.data, a.size) == 0);
}

int32_t string_compare(String a, String b) {
    uint64_t common_size = minimum(a.size, b.size);
    int32_t order = common_size == 0 ? 0 : memcmp(a.data, b.data, common_size);
    if (order != 0) return order;
    if (a.size == b.size) return 0;
    return a.size < b.size ? -1 : 1;
}

bool string_starts_with(String text, String prefix) {
    return text.size >= prefix.size && string_equals(String{text.data, prefix.size}, prefix);
}

bool string_ends_with(String text, String suffix) {
    return text.size >= suffix.size && string_equals(String{text.data + text.size - suffix.size, suffix.size}, suffix);
}

uint64_t string_find(String text, String pattern, uint64_t start_offset) {
    if (start_offset > text.size || pattern.size > text.size - start_offset) return INVALID_OFFSET;
    if (pattern.size == 0) return start_offset;
    const void *match = memmem(text.data + start_offset, text.size - start_offset, pattern.data, pattern.size);
    return match == nullptr ? INVALID_OFFSET : (uint64_t)((const uint8_t *)match - text.data);
}

uint64_t string_find_byte(String text, uint8_t byte, uint64_t start_offset) {
    if (start_offset >= text.size) return INVALID_OFFSET;
    const void *match = memchr(text.data + start_offset, byte, text.size - start_offset);
    return match == nullptr ? INVALID_OFFSET : (uint64_t)((const uint8_t *)match - text.data);
}

uint64_t string_find_last_byte(String text, uint8_t byte) {
    for (uint64_t offset = text.size; offset > 0; offset--) {
        if (text.data[offset - 1] == byte) return offset - 1;
    }
    return INVALID_OFFSET;
}

String string_slice(String text, uint64_t start_offset, uint64_t end_offset) {
    uint64_t end = minimum(end_offset, text.size);
    uint64_t start = minimum(start_offset, end);
    return String{text.data + start, end - start};
}

static bool is_trimmed_byte(uint8_t byte) {
    return byte == ' ' || byte == '\t' || byte == '\r' || byte == '\n';
}

String string_trim(String text) {
    uint64_t start = 0;
    uint64_t end = text.size;
    while (start < end && is_trimmed_byte(text.data[start])) start += 1;
    while (end > start && is_trimmed_byte(text.data[end - 1])) end -= 1;
    return String{text.data + start, end - start};
}

uint8_t ascii_to_lower(uint8_t byte) {
    return (byte >= 'A' && byte <= 'Z') ? (uint8_t)(byte + ('a' - 'A')) : byte;
}

bool string_equals_ignoring_ascii_case(String a, String b) {
    if (a.size != b.size) return false;
    for (uint64_t offset = 0; offset < a.size; offset++) {
        if (ascii_to_lower(a.data[offset]) != ascii_to_lower(b.data[offset])) return false;
    }
    return true;
}

bool string_parse_uint64(String text, uint64_t *value) {
    if (text.size == 0) return false;
    uint64_t result = 0;
    for (uint64_t offset = 0; offset < text.size; offset++) {
        uint8_t byte = text.data[offset];
        if (byte < '0' || byte > '9') return false;
        if (__builtin_mul_overflow(result, (uint64_t)10, &result)) return false;
        if (__builtin_add_overflow(result, (uint64_t)(byte - '0'), &result)) return false;
    }
    *value = result;
    return true;
}

bool string_parse_hexadecimal_uint64(String text, uint64_t *value) {
    if (text.size == 0 || text.size > 16) return false;
    uint64_t result = 0;
    for (uint64_t offset = 0; offset < text.size; offset++) {
        uint8_t byte = ascii_to_lower(text.data[offset]);
        uint64_t digit;
        if (byte >= '0' && byte <= '9') {
            digit = (uint64_t)(byte - '0');
        } else if (byte >= 'a' && byte <= 'f') {
            digit = (uint64_t)(byte - 'a') + 10;
        } else {
            return false;
        }
        result = (result << 4) | digit;
    }
    *value = result;
    return true;
}

bool string_parse_double(String text, double *value) {
    uint64_t offset = 0;
    bool is_negative = text.size > 0 && text.data[0] == '-';
    if (is_negative) offset = 1;

    uint64_t digit_count = 0;
    double result = 0.0;
    while (offset < text.size && text.data[offset] >= '0' && text.data[offset] <= '9') {
        result = result * 10.0 + (double)(text.data[offset] - '0');
        offset += 1;
        digit_count += 1;
    }
    if (offset < text.size && text.data[offset] == '.') {
        offset += 1;
        double scale = 0.1;
        while (offset < text.size && text.data[offset] >= '0' && text.data[offset] <= '9') {
            result += (double)(text.data[offset] - '0') * scale;
            scale *= 0.1;
            offset += 1;
            digit_count += 1;
        }
    }
    if (digit_count == 0 || offset != text.size) return false;
    *value = is_negative ? -result : result;
    return true;
}

String string_copy(String text, Arena *arena) {
    uint8_t *copy = arena_allocate(arena, text.size + 1, 1);
    if (copy == nullptr) return String{};
    if (text.size > 0) memcpy(copy, text.data, text.size);
    return String{copy, text.size};
}

const char *string_to_c_string(String text, Arena *arena) {
    return (const char *)string_copy(text, arena).data;
}

StringBuilder string_builder_create(uint64_t capacity, Arena *arena) {
    StringBuilder builder = {};
    builder.data = arena_allocate(arena, capacity, 1);
    builder.capacity = builder.data == nullptr ? 0 : capacity;
    return builder;
}

void string_builder_append(StringBuilder *builder, String text) {
    uint64_t room = builder->capacity - builder->size;
    uint64_t copied_size = minimum(text.size, room);
    if (copied_size > 0) memcpy(builder->data + builder->size, text.data, copied_size);
    builder->size += copied_size;
    if (copied_size < text.size) builder->is_truncated = true;
}

void string_builder_append_byte(StringBuilder *builder, uint8_t byte) {
    string_builder_append(builder, String{&byte, 1});
}

void string_builder_append_uint64(StringBuilder *builder, uint64_t value) {
    uint8_t digits[20];
    uint64_t digit_count = 0;
    do {
        digits[sizeof(digits) - 1 - digit_count] = (uint8_t)('0' + value % 10);
        value /= 10;
        digit_count += 1;
    } while (value != 0);
    string_builder_append(builder, String{digits + sizeof(digits) - digit_count, digit_count});
}

void string_builder_append_int64(StringBuilder *builder, int64_t value) {
    if (value < 0) {
        string_builder_append_byte(builder, '-');
        string_builder_append_uint64(builder, (uint64_t)0 - (uint64_t)value);
    } else {
        string_builder_append_uint64(builder, (uint64_t)value);
    }
}

void string_builder_append_hexadecimal(StringBuilder *builder, uint64_t value, uint32_t minimum_digit_count) {
    uint8_t digits[16];
    uint64_t digit_count = 0;
    do {
        digits[sizeof(digits) - 1 - digit_count] = (uint8_t)"0123456789ABCDEF"[value & 0xf];
        value >>= 4;
        digit_count += 1;
    } while (value != 0);
    for (uint64_t padding = digit_count; padding < minimum_digit_count; padding++) string_builder_append_byte(builder, '0');
    string_builder_append(builder, String{digits + sizeof(digits) - digit_count, digit_count});
}

void string_builder_append_double(StringBuilder *builder, double value, uint32_t decimal_count) {
    if (value != value) {
        string_builder_append(builder, string_literal("nan"));
        return;
    }
    if (value < 0.0) {
        string_builder_append_byte(builder, '-');
        value = -value;
    }
    double scale = 1.0;
    for (uint32_t i = 0; i < decimal_count; i++) scale *= 10.0;
    double scaled = value * scale + 0.5;
    if (scaled >= 18446744073709551615.0) {
        string_builder_append(builder, string_literal("inf"));
        return;
    }
    uint64_t rounded = (uint64_t)scaled;
    uint64_t divisor = (uint64_t)scale;
    string_builder_append_uint64(builder, rounded / divisor);
    if (decimal_count == 0) return;
    string_builder_append_byte(builder, '.');
    uint64_t fraction = rounded % divisor;
    for (uint64_t digit_divisor = divisor / 10; digit_divisor > 0; digit_divisor /= 10) {
        string_builder_append_byte(builder, (uint8_t)('0' + fraction / digit_divisor % 10));
    }
}

String string_builder_string(const StringBuilder *builder) {
    return String{builder->data, builder->size};
}

String path_file_name(String path) {
    uint64_t slash_offset = string_find_last_byte(path, '/');
    return slash_offset == INVALID_OFFSET ? path : string_slice(path, slash_offset + 1, path.size);
}

String path_directory(String path) {
    uint64_t slash_offset = string_find_last_byte(path, '/');
    if (slash_offset == INVALID_OFFSET) return String{};
    return string_slice(path, 0, slash_offset == 0 ? 1 : slash_offset);
}

String path_extension(String path) {
    String name = path_file_name(path);
    uint64_t dot_offset = string_find_last_byte(name, '.');
    if (dot_offset == INVALID_OFFSET || dot_offset == 0) return String{};
    return string_slice(name, dot_offset + 1, name.size);
}

String path_join(String directory, String name, Arena *arena) {
    bool needs_separator = directory.size > 0 && directory.data[directory.size - 1] != '/';
    StringBuilder builder = string_builder_create(directory.size + name.size + 2, arena);
    string_builder_append(&builder, directory);
    if (needs_separator) string_builder_append_byte(&builder, '/');
    string_builder_append(&builder, name);
    if (builder.data == nullptr) return String{};
    builder.data[builder.size] = 0;
    return string_builder_string(&builder);
}

bool path_is_inside(String directory, String path) {
    if (!string_starts_with(path, directory)) return false;
    if (path.size == directory.size) return true;
    if (directory.size > 0 && directory.data[directory.size - 1] == '/') return true;
    return path.data[directory.size] == '/';
}

String path_relative_to(String directory, String path) {
    ASSERT(path_is_inside(directory, path));
    uint64_t start = directory.size;
    if (start < path.size && path.data[start] == '/') start += 1;
    return string_slice(path, start, path.size);
}

constexpr uint64_t SORT_INSERTION_THRESHOLD = 12;

static void sort_strings_insertion(const String *strings, uint32_t *indices, uint64_t count) {
    for (uint64_t i = 1; i < count; i++) {
        uint32_t moving = indices[i];
        uint64_t position = i;
        while (position > 0 && string_compare(strings[moving], strings[indices[position - 1]]) < 0) {
            indices[position] = indices[position - 1];
            position -= 1;
        }
        indices[position] = moving;
    }
}

void sort_strings(const String *strings, uint32_t *indices, uint64_t count) {
    // Quicksort that loops on the larger part and recurses into the smaller one, which bounds the
    // recursion depth at log2(count).
    while (count > SORT_INSERTION_THRESHOLD) {
        uint32_t first = indices[0];
        uint32_t middle = indices[count / 2];
        uint32_t last = indices[count - 1];
        uint32_t pivot;
        if (string_compare(strings[first], strings[middle]) < 0) {
            if (string_compare(strings[middle], strings[last]) < 0) {
                pivot = middle;
            } else {
                pivot = string_compare(strings[first], strings[last]) < 0 ? last : first;
            }
        } else {
            if (string_compare(strings[first], strings[last]) < 0) {
                pivot = first;
            } else {
                pivot = string_compare(strings[middle], strings[last]) < 0 ? last : middle;
            }
        }
        String pivot_string = strings[pivot];

        // Three-way partition: [0, lower) < pivot, [lower, upper) == pivot, [upper, count) > pivot.
        uint64_t lower = 0;
        uint64_t scan = 0;
        uint64_t upper = count;
        while (scan < upper) {
            int32_t order = string_compare(strings[indices[scan]], pivot_string);
            if (order < 0) {
                uint32_t swapped = indices[lower];
                indices[lower] = indices[scan];
                indices[scan] = swapped;
                lower += 1;
                scan += 1;
            } else if (order > 0) {
                upper -= 1;
                uint32_t swapped = indices[upper];
                indices[upper] = indices[scan];
                indices[scan] = swapped;
            } else {
                scan += 1;
            }
        }

        uint64_t upper_count = count - upper;
        if (lower < upper_count) {
            sort_strings(strings, indices, lower);
            indices += upper;
            count = upper_count;
        } else {
            sort_strings(strings, indices + upper, upper_count);
            count = lower;
        }
    }
    sort_strings_insertion(strings, indices, count);
}
