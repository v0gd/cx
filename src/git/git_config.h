#pragma once

#include "base/base.h"
#include "base/memory.h"

// A reader for the text of a git configuration file (git-config(1), "Syntax"); private to src/git.
// It pulls one variable at a time and follows nothing: include.path is a variable like any other,
// and the caller decides what to do with it.

struct GitConfigReader {
    String text;
    uint64_t offset;             // of the next byte to read
    uint64_t last_byte_offset;   // of the byte read last
    bool is_at_end;
    String section;              // of the header read last; a slice of `text`
    String subsection;           // in subsection_buffer
    uint8_t *subsection_buffer;
    uint8_t *value_buffer;
};

enum struct GitConfigLineKind : uint8_t {
    End,
    Entry,
    Invalid,   // the text does not follow the syntax here; git refuses the whole file, and so does the caller
};

struct GitConfigEntry {
    String section;      // compared ignoring ASCII case
    String subsection;   // without quotes and escapes; lowercase when it was written as "[section.subsection]"
    String key;          // compared ignoring ASCII case
    String value;        // without quotes, escapes and comments; valid until the next call
    bool has_value;      // false for a key without "=", which reads as true
};

// False when `arena` cannot hold the working buffers, twice the size of `text`.
bool git_config_reader_create(GitConfigReader *reader, String text, Arena *arena);
// O(size of the text read), without recursion.
GitConfigLineKind git_config_reader_next(GitConfigReader *reader, GitConfigEntry *entry);

bool git_config_entry_is(const GitConfigEntry *entry, String section, String key);
// An integer as git reads one: white space, which only a quoted value starts with, an optional
// sign, digits that are decimal, octal after "0" or hexadecimal after "0x", and an optional unit k,
// m or g, which multiplies by 1024, its square or its cube. False for anything else and for a
// number that an int32_t does not hold.
bool git_config_parse_integer(String text, int32_t *value);
// A key without a value, "true", "yes", "on" and every integer but zero are true; "false", "no",
// "off", zero and the empty value are false. False is returned for anything else.
bool git_config_parse_bool(const GitConfigEntry *entry, bool *value);
