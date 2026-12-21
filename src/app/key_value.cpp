#include "app/key_value.h"

#include "base/string.h"
#include "text/utf8.h"

KeyValueLineKind key_value_reader_next(KeyValueReader *reader, KeyValueEntry *entry) {
    if (reader->offset == 0 && string_starts_with(reader->text, string_literal("\xEF\xBB\xBF"))) reader->offset = 3;
    while (reader->offset < reader->text.size) {
        uint64_t line_end_offset = string_find_byte(reader->text, '\n', reader->offset);
        uint64_t next_line_offset = line_end_offset + 1;
        if (line_end_offset == INVALID_OFFSET) {
            line_end_offset = reader->text.size;
            next_line_offset = reader->text.size;
        }
        String line = string_trim(string_slice(reader->text, reader->offset, line_end_offset));
        reader->offset = next_line_offset;
        reader->line_number += 1;
        if (line.size == 0 || line.data[0] == '#') continue;

        *entry = {};
        entry->line_number = reader->line_number;
        uint64_t separator_offset = string_find_byte(line, '=', 0);
        String key = {};
        if (separator_offset != INVALID_OFFSET) key = string_trim(string_slice(line, 0, separator_offset));
        if (key.size == 0) {
            entry->key = line;
            return KeyValueLineKind::Invalid;
        }
        entry->key = key;
        entry->value = string_trim(string_slice(line, separator_offset + 1, line.size));
        return KeyValueLineKind::Entry;
    }
    return KeyValueLineKind::End;
}

void key_value_problems_add(KeyValueProblems *problems, uint32_t line_number, String message, String detail, Arena *arena) {
    if (problems == nullptr) return;
    if (problems->count == KEY_VALUE_PROBLEM_LIMIT) {
        problems->dropped_count += 1;
        return;
    }
    if (detail.size > KEY_VALUE_PROBLEM_DETAIL_SIZE_LIMIT) {
        detail.size = utf8_step_start(detail, KEY_VALUE_PROBLEM_DETAIL_SIZE_LIMIT);
    }
    StringBuilder builder = string_builder_create(message.size + detail.size + 3, arena);
    string_builder_append(&builder, message);
    if (detail.size > 0) {
        string_builder_append(&builder, string_literal(" '"));
        string_builder_append(&builder, detail);
        string_builder_append_byte(&builder, '\'');
    }
    KeyValueProblem *problem = &problems->items[problems->count];
    problems->count += 1;
    problem->line_number = line_number;
    problem->text = string_builder_string(&builder);
}

bool key_value_parse_bool(String text, bool *value) {
    if (string_equals(text, string_literal("true"))) {
        *value = true;
        return true;
    }
    if (string_equals(text, string_literal("false"))) {
        *value = false;
        return true;
    }
    return false;
}
