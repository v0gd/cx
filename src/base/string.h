#pragma once

#include "base/base.h"
#include "base/memory.h"

String string_from_c_string(const char *c_string);

template <uint64_t N> String string_literal(const char (&literal)[N]) {
    return String{(const uint8_t *)literal, N - 1};
}

bool string_equals(String a, String b);
// Negative, zero or positive as `a` sorts before, equal to or after `b` by unsigned byte value.
// A string sorts before every longer string it is a prefix of.
int32_t string_compare(String a, String b);
bool string_starts_with(String text, String prefix);
bool string_ends_with(String text, String suffix);
// Offset of the first occurrence at or after `start_offset`, or INVALID_OFFSET.
// For short fixed patterns only: the worst case is O(text.size * pattern.size).
uint64_t string_find(String text, String pattern, uint64_t start_offset);
uint64_t string_find_byte(String text, uint8_t byte, uint64_t start_offset);
uint64_t string_find_last_byte(String text, uint8_t byte);
// Bytes [start_offset, end_offset) of `text`, with both offsets clamped to the text.
String string_slice(String text, uint64_t start_offset, uint64_t end_offset);
// Without leading and trailing ASCII space, tab, carriage return and newline.
String string_trim(String text);

uint8_t ascii_to_lower(uint8_t byte);
// Compares bytes after ascii_to_lower; non-ASCII bytes must match exactly.
bool string_equals_ignoring_ascii_case(String a, String b);

// Decimal digits only. False on empty input, any other byte, or overflow.
bool string_parse_uint64(String text, uint64_t *value);
// Hexadecimal digits of either case, no prefix. False on empty input, any other byte, or overflow.
bool string_parse_hexadecimal_uint64(String text, uint64_t *value);
// [-]digits[.digits]. False on anything else.
bool string_parse_double(String text, double *value);

// The copy is followed by a zero byte (not counted in size), so `data` also works as a C string.
// Returns an empty string with null data when the arena is full.
String string_copy(String text, Arena *arena);
// Null when the arena is full.
const char *string_to_c_string(String text, Arena *arena);

// Collects text in a fixed buffer. Content that does not fit is dropped and is_truncated is set.
struct StringBuilder {
    uint8_t *data;
    uint64_t size;
    uint64_t capacity;
    bool is_truncated;
};

// Capacity 0, so that everything is dropped, when the arena is full.
StringBuilder string_builder_create(uint64_t capacity, Arena *arena);
void string_builder_append(StringBuilder *builder, String text);
void string_builder_append_byte(StringBuilder *builder, uint8_t byte);
void string_builder_append_uint64(StringBuilder *builder, uint64_t value);
void string_builder_append_int64(StringBuilder *builder, int64_t value);
// Uppercase hexadecimal, left-padded with zeros to at least `minimum_digit_count` digits.
void string_builder_append_hexadecimal(StringBuilder *builder, uint64_t value, uint32_t minimum_digit_count);
// Fixed notation with exactly `decimal_count` digits after the point (none and no point when 0).
void string_builder_append_double(StringBuilder *builder, double value, uint32_t decimal_count);
String string_builder_string(const StringBuilder *builder);

// Paths are UTF-8 with '/' separators. These functions are purely textual: they do not touch the file
// system and expect paths without "." and ".." components or doubled separators.
String path_file_name(String path);
// Everything before the last '/'; "/" for an entry of the root; empty when there is no '/'.
String path_directory(String path);
// The file name after its last '.', without the dot. Empty when there is none or the name starts with its only dot.
String path_extension(String path);
// Empty with null data when the arena is full.
String path_join(String directory, String name, Arena *arena);
// True when `path` is `directory` itself or lies below it.
bool path_is_inside(String directory, String path);
// The part of `path` below `directory` (empty when they are equal). Requires path_is_inside.
String path_relative_to(String directory, String path);

// Reorders `indices` so that strings[indices[i]] ascends by string_compare. Not stable.
void sort_strings(const String *strings, uint32_t *indices, uint64_t count);
