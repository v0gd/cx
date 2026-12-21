#include "git/git_config.h"

#include "base/string.h"

static bool git_config_is_space(uint8_t byte) {
    return byte == ' ' || (byte >= '\t' && byte <= '\r');
}

static bool git_config_is_alpha(uint8_t byte) {
    uint8_t lower = ascii_to_lower(byte);
    return lower >= 'a' && lower <= 'z';
}

static bool git_config_is_key_byte(uint8_t byte) {
    return git_config_is_alpha(byte) || (byte >= '0' && byte <= '9') || byte == '-';
}

// "\r\n" reads as "\n", and the end of the text as one more "\n" with is_at_end set: every loop
// below ends at a "\n", so none of them needs a second test for the end.
static uint8_t git_config_reader_read_byte(GitConfigReader *reader) {
    if (reader->offset >= reader->text.size) {
        reader->last_byte_offset = reader->text.size;
        reader->is_at_end = true;
        return '\n';
    }
    reader->last_byte_offset = reader->offset;
    uint8_t byte = reader->text.data[reader->offset];
    reader->offset += 1;
    if (byte == '\r' && reader->offset < reader->text.size && reader->text.data[reader->offset] == '\n') {
        reader->offset += 1;
        byte = '\n';
    }
    return byte;
}

bool git_config_reader_create(GitConfigReader *reader, String text, Arena *arena) {
    *reader = {};
    reader->text = text;
    // Every byte written to a buffer stands for at least one byte read from the text.
    reader->subsection_buffer = arena_allocate(arena, text.size + 1, 1);
    reader->value_buffer = arena_allocate(arena, text.size + 1, 1);
    return reader->subsection_buffer != nullptr && reader->value_buffer != nullptr;
}

static bool git_config_reader_read_quoted_subsection(GitConfigReader *reader, uint8_t byte) {
    do {
        if (byte == '\n') return false;
        byte = git_config_reader_read_byte(reader);
    } while (git_config_is_space(byte));
    if (byte != '"') return false;

    uint64_t size = 0;
    for (;;) {
        byte = git_config_reader_read_byte(reader);
        if (byte == '\n') return false;
        if (byte == '"') break;
        if (byte == '\\') {
            byte = git_config_reader_read_byte(reader);
            if (byte == '\n') return false;
        }
        reader->subsection_buffer[size] = byte;
        size += 1;
    }
    if (git_config_reader_read_byte(reader) != ']') return false;
    reader->subsection = String{reader->subsection_buffer, size};
    return true;
}

static bool git_config_reader_read_section(GitConfigReader *reader) {
    uint64_t section_offset = reader->offset;
    reader->section = {};
    reader->subsection = {};
    for (;;) {
        uint8_t byte = git_config_reader_read_byte(reader);
        if (reader->is_at_end) return false;
        if (byte == ']') {
            String name = string_slice(reader->text, section_offset, reader->last_byte_offset);
            uint64_t dot_offset = string_find_byte(name, '.', 0);
            if (dot_offset == INVALID_OFFSET) {
                reader->section = name;
            } else {
                reader->section = string_slice(name, 0, dot_offset);
                String subsection = string_slice(name, dot_offset + 1, name.size);
                for (uint64_t offset = 0; offset < subsection.size; offset += 1) {
                    reader->subsection_buffer[offset] = ascii_to_lower(subsection.data[offset]);
                }
                reader->subsection = String{reader->subsection_buffer, subsection.size};
            }
            return name.size > 0;
        }
        if (git_config_is_space(byte)) {
            reader->section = string_slice(reader->text, section_offset, reader->last_byte_offset);
            return git_config_reader_read_quoted_subsection(reader, byte);
        }
        if (!git_config_is_key_byte(byte) && byte != '.') return false;
    }
}

static bool git_config_reader_read_value(GitConfigReader *reader, String *value) {
    bool is_quoted = false;
    bool is_in_comment = false;
    uint64_t pending_space_count = 0;
    uint64_t size = 0;
    uint8_t *buffer = reader->value_buffer;
    for (;;) {
        uint8_t byte = git_config_reader_read_byte(reader);
        if (byte == '\n') {
            if (is_quoted) return false;
            *value = String{buffer, size};
            return true;
        }
        if (is_in_comment) continue;
        if (git_config_is_space(byte) && !is_quoted) {
            if (size > 0) pending_space_count += 1;
            continue;
        }
        if (!is_quoted && (byte == ';' || byte == '#')) {
            is_in_comment = true;
            continue;
        }
        for (; pending_space_count > 0; pending_space_count -= 1) {
            buffer[size] = ' ';
            size += 1;
        }
        if (byte == '\\') {
            byte = git_config_reader_read_byte(reader);
            if (byte == '\n') continue;
            if (byte == 't') {
                byte = '\t';
            } else if (byte == 'b') {
                byte = '\b';
            } else if (byte == 'n') {
                byte = '\n';
            } else if (byte != '\\' && byte != '"') {
                return false;
            }
            buffer[size] = byte;
            size += 1;
            continue;
        }
        if (byte == '"') {
            is_quoted = !is_quoted;
            continue;
        }
        buffer[size] = byte;
        size += 1;
    }
}

GitConfigLineKind git_config_reader_next(GitConfigReader *reader, GitConfigEntry *entry) {
    *entry = {};
    if (reader->offset == 0 && string_starts_with(reader->text, string_literal("\xEF\xBB\xBF"))) reader->offset = 3;
    bool is_in_comment = false;
    for (;;) {
        uint8_t byte = git_config_reader_read_byte(reader);
        if (byte == '\n') {
            if (reader->is_at_end) return GitConfigLineKind::End;
            is_in_comment = false;
            continue;
        }
        if (is_in_comment || git_config_is_space(byte)) continue;
        if (byte == '#' || byte == ';') {
            is_in_comment = true;
            continue;
        }
        if (byte == '[') {
            if (!git_config_reader_read_section(reader)) return GitConfigLineKind::Invalid;
            continue;
        }
        if (!git_config_is_alpha(byte)) return GitConfigLineKind::Invalid;

        uint64_t key_offset = reader->last_byte_offset;
        do {
            byte = git_config_reader_read_byte(reader);
        } while (!reader->is_at_end && git_config_is_key_byte(byte));
        uint64_t key_end_offset = reader->last_byte_offset;
        while (byte == ' ' || byte == '\t') byte = git_config_reader_read_byte(reader);
        if (byte != '\n') {
            if (byte != '=') return GitConfigLineKind::Invalid;
            if (!git_config_reader_read_value(reader, &entry->value)) return GitConfigLineKind::Invalid;
            entry->has_value = true;
        }
        entry->section = reader->section;
        entry->subsection = reader->subsection;
        entry->key = string_slice(reader->text, key_offset, key_end_offset);
        return GitConfigLineKind::Entry;
    }
}

bool git_config_entry_is(const GitConfigEntry *entry, String section, String key) {
    return string_equals_ignoring_ascii_case(entry->section, section) && string_equals_ignoring_ascii_case(entry->key, key);
}

bool git_config_parse_bool(const GitConfigEntry *entry, bool *value) {
    if (!entry->has_value) {
        *value = true;
        return true;
    }
    String text = entry->value;
    if (string_equals_ignoring_ascii_case(text, string_literal("true")) ||
        string_equals_ignoring_ascii_case(text, string_literal("yes")) ||
        string_equals_ignoring_ascii_case(text, string_literal("on"))) {
        *value = true;
        return true;
    }
    if (text.size == 0 || string_equals_ignoring_ascii_case(text, string_literal("false")) ||
        string_equals_ignoring_ascii_case(text, string_literal("no")) ||
        string_equals_ignoring_ascii_case(text, string_literal("off"))) {
        *value = false;
        return true;
    }
    if (text.data[0] == '-' || text.data[0] == '+') text = string_slice(text, 1, text.size);
    bool is_zero = true;
    for (uint64_t offset = 0; offset < text.size; offset += 1) {
        if (text.data[offset] < '0' || text.data[offset] > '9') return false;
        if (text.data[offset] != '0') is_zero = false;
    }
    if (text.size == 0) return false;
    *value = !is_zero;
    return true;
}
