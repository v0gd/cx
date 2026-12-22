#pragma once

#include "base/base.h"
#include "base/memory.h"

// The text format shared by the settings file, theme files and the session file: one
// `key = value` per line.
//   - Lines end with "\n" or "\r\n". A byte order mark at the start of the text is skipped.
//   - Spaces and tab characters around the key and around the value are ignored.
//   - Empty lines and lines whose first character after spaces and tab characters is '#' are skipped.
//   - The value runs to the end of the line and may itself contain '=' and '#'; it may be empty.
//   - The same key may appear on several lines; what that means is up to the file.

struct KeyValueReader {
    String text;
    uint64_t offset;        // where the next line to read starts
    uint32_t line_number;   // 1-based number of the line read last; 0 before the first read
};

enum struct KeyValueLineKind : uint8_t {
    End,       // no line is left
    Entry,
    Invalid,   // a line without '=' or with an empty key
};

struct KeyValueEntry {
    String key;             // slices of the reader's text; for Invalid, `key` is the whole trimmed line
    String value;
    uint32_t line_number;
};

// Reads on until a line holds an entry or cannot be understood.
KeyValueLineKind key_value_reader_next(KeyValueReader *reader, KeyValueEntry *entry);

// What is wrong with one line of a file, in words fit for the status line: "unknown key 'fnot_size'".
struct KeyValueProblem {
    uint32_t line_number;
    String text;
};

constexpr uint32_t KEY_VALUE_PROBLEM_LIMIT = 16;

// The first problems found while a file was applied; further ones are only counted.
struct KeyValueProblems {
    KeyValueProblem items[KEY_VALUE_PROBLEM_LIMIT];
    uint32_t count;           // of `items`
    uint32_t dropped_count;
};

// Records a problem whose text is `message`, followed by `detail` in single quotes (cut after
// KEY_VALUE_PROBLEM_DETAIL_SIZE_LIMIT bytes): an empty detail, the value of "key =", reads ''.
// The text is built in `arena`.
// `problems` may be null: nothing is recorded then.
constexpr uint64_t KEY_VALUE_PROBLEM_DETAIL_SIZE_LIMIT = 64;
void key_value_problems_add(KeyValueProblems *problems, uint32_t line_number, String message, String detail, Arena *arena);

// "true" or "false".
bool key_value_parse_bool(String text, bool *value);
