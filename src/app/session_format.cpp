#include <math.h>

#include "app/key_value.h"
#include "app/session.h"
#include "app/theme.h"
#include "view/view.h"

constexpr uint64_t CHECK_START = 0xCBF29CE484222325ull;
constexpr uint64_t CHECK_PRIME = 0x100000001B3ull;
constexpr uint32_t CHECK_DIGIT_COUNT = 16;
constexpr uint32_t FLOAT_DIGIT_COUNT = 8;
// A line without its value: the longest key, " = " and the newline.
constexpr uint64_t LINE_OVERHEAD_SIZE = 32;
// The numbers of one `selection` or `scroll` line: four of at most 20 digits and their spaces.
constexpr uint64_t NUMBERS_SIZE = 96;

static uint64_t check_add(uint64_t check, String bytes) {
    for (uint64_t index = 0; index < bytes.size; index += 1) check = (check ^ bytes.data[index]) * CHECK_PRIME;
    return check;
}

static uint64_t check_add_line(uint64_t check, String key, String value) {
    check = check_add(check, key);
    check = check_add(check, string_literal("="));
    check = check_add(check, value);
    return check_add(check, string_literal("\n"));
}

static bool byte_is_escaped(String text, uint64_t index) {
    uint8_t byte = text.data[index];
    if (byte == '%' || byte < 0x20 || byte == 0x7F) return true;
    return byte == ' ' && (index == 0 || index + 1 == text.size);
}

static uint64_t escaped_size(String text) {
    uint64_t size = text.size;
    for (uint64_t index = 0; index < text.size; index += 1) size += byte_is_escaped(text, index) ? 2 : 0;
    return size;
}

static void append_escaped(StringBuilder *builder, String text) {
    for (uint64_t index = 0; index < text.size; index += 1) {
        if (byte_is_escaped(text, index)) {
            string_builder_append_byte(builder, '%');
            string_builder_append_hexadecimal(builder, text.data[index], 2);
        } else {
            string_builder_append_byte(builder, text.data[index]);
        }
    }
}

static bool hexadecimal_digit_value(uint8_t byte, uint8_t *value) {
    if (byte >= '0' && byte <= '9') {
        *value = (uint8_t)(byte - '0');
    } else if (byte >= 'A' && byte <= 'F') {
        *value = (uint8_t)(byte - 'A' + 10);
    } else if (byte >= 'a' && byte <= 'f') {
        *value = (uint8_t)(byte - 'a' + 10);
    } else {
        return false;
    }
    return true;
}

// False when a '%' is not followed by two hexadecimal digits or the arena is full.
static bool unescape(String text, Arena *arena, String *result) {
    uint8_t *bytes = arena_allocate(arena, text.size + 1, 1);
    if (bytes == nullptr) return false;
    uint64_t size = 0;
    for (uint64_t index = 0; index < text.size; index += 1) {
        uint8_t byte = text.data[index];
        if (byte == '%') {
            uint8_t high = 0;
            uint8_t low = 0;
            if (index + 2 >= text.size) return false;
            if (!hexadecimal_digit_value(text.data[index + 1], &high)) return false;
            if (!hexadecimal_digit_value(text.data[index + 2], &low)) return false;
            byte = (uint8_t)(high << 4 | low);
            index += 2;
        }
        bytes[size] = byte;
        size += 1;
    }
    bytes[size] = 0;
    *result = {bytes, size};
    return true;
}

struct SessionWriter {
    StringBuilder text;
    uint64_t check;
};

static void writer_begin_line(SessionWriter *writer, String key, uint64_t *value_offset) {
    string_builder_append(&writer->text, key);
    string_builder_append(&writer->text, string_literal(" = "));
    *value_offset = writer->text.size;
    writer->check = check_add(check_add(writer->check, key), string_literal("="));
}

static void writer_end_line(SessionWriter *writer, uint64_t value_offset) {
    String value = {writer->text.data + value_offset, writer->text.size - value_offset};
    writer->check = check_add(check_add(writer->check, value), string_literal("\n"));
    string_builder_append_byte(&writer->text, '\n');
}

static void writer_add_text(SessionWriter *writer, String key, String value) {
    uint64_t value_offset = 0;
    writer_begin_line(writer, key, &value_offset);
    append_escaped(&writer->text, value);
    writer_end_line(writer, value_offset);
}

static void writer_add_uint64(SessionWriter *writer, String key, uint64_t value) {
    uint64_t value_offset = 0;
    writer_begin_line(writer, key, &value_offset);
    string_builder_append_uint64(&writer->text, value);
    writer_end_line(writer, value_offset);
}

static void writer_add_bool(SessionWriter *writer, String key, bool value) {
    writer_add_text(writer, key, value ? string_literal("true") : string_literal("false"));
}

static uint32_t float_bits(float value) {
    uint32_t bits = 0;
    memcpy(&bits, &value, sizeof(bits));
    return bits;
}

// Ends the block and returns its check.
static uint64_t writer_end_block(SessionWriter *writer) {
    uint64_t check = writer->check;
    string_builder_append(&writer->text, string_literal("check = "));
    string_builder_append_hexadecimal(&writer->text, check, CHECK_DIGIT_COUNT);
    string_builder_append_byte(&writer->text, '\n');
    return check;
}

static void writer_add_tab(SessionWriter *writer, const SessionTab *tab, uint64_t project_check) {
    writer->check = project_check;
    writer_add_text(writer, string_literal("tab"), tab->path);
    if (tab->is_active) writer_add_bool(writer, string_literal("active"), true);
    if (tab->is_preview) writer_add_bool(writer, string_literal("preview"), true);
    if (tab->use_sequence > 0) writer_add_uint64(writer, string_literal("used"), tab->use_sequence);
    const SessionPositions *positions = &tab->positions;
    uint32_t selection_count = minimum(positions->selection_count, SESSION_SELECTION_LIMIT);
    if (selection_count > 0) {
        uint64_t value_offset = 0;
        writer_begin_line(writer, string_literal("scroll"), &value_offset);
        string_builder_append_uint64(&writer->text, positions->top_line);
        string_builder_append_byte(&writer->text, ' ');
        string_builder_append_uint64(&writer->text, positions->top_line_offset);
        string_builder_append_byte(&writer->text, ' ');
        string_builder_append_hexadecimal(&writer->text, float_bits(positions->top_row_fraction), 1);
        string_builder_append_byte(&writer->text, ' ');
        string_builder_append_hexadecimal(&writer->text, float_bits(positions->first_cell), 1);
        writer_end_line(writer, value_offset);
    }
    for (uint32_t index = 0; index < selection_count; index += 1) {
        const SessionSelection *selection = &positions->selections[index];
        const uint64_t numbers[4] = {selection->anchor_line, selection->anchor_line_offset, selection->caret_line,
                                     selection->caret_line_offset};
        uint64_t value_offset = 0;
        writer_begin_line(writer, string_literal("selection"), &value_offset);
        for (uint32_t number = 0; number < 4; number += 1) {
            if (number > 0) string_builder_append_byte(&writer->text, ' ');
            string_builder_append_uint64(&writer->text, numbers[number]);
        }
        writer_end_line(writer, value_offset);
    }
    if (selection_count > 0 && positions->main_selection_index > 0) {
        writer_add_uint64(writer, string_literal("main_selection"), positions->main_selection_index);
    }
    writer_end_block(writer);
}

static void writer_add_end_block(SessionWriter *writer, uint32_t project_count, uint32_t tab_count) {
    uint64_t value_offset = 0;
    writer->check = CHECK_START;
    writer_begin_line(writer, string_literal("end"), &value_offset);
    string_builder_append_uint64(&writer->text, project_count);
    string_builder_append_byte(&writer->text, ' ');
    string_builder_append_uint64(&writer->text, tab_count);
    writer_end_line(writer, value_offset);
    writer_end_block(writer);
}

// An upper bound of the text of `content` with every tab: the lines of the first and of the last
// block, then the projects, then the tabs.
static uint64_t session_content_text_size_bound(const SessionContent *content) {
    uint64_t size = 8 * LINE_OVERHEAD_SIZE;
    for (uint32_t index = 0; index < content->project_count; index += 1) {
        const SessionProject *project = &content->projects[index];
        size += 5 * LINE_OVERHEAD_SIZE + escaped_size(project->path) + escaped_size(project->project_git_text) +
                escaped_size(project->side_panel_text);
    }
    for (uint32_t index = 0; index < content->tab_count; index += 1) {
        const SessionTab *tab = &content->tabs[index];
        uint64_t line_count = 6 + minimum(tab->positions.selection_count, SESSION_SELECTION_LIMIT);
        size += line_count * (LINE_OVERHEAD_SIZE + NUMBERS_SIZE) + escaped_size(tab->path);
    }
    return size;
}

bool session_content_format(const SessionContent *content, uint64_t size_limit, Arena *arena, String *text,
                            uint32_t *left_out_tab_count) {
    *text = {};
    *left_out_tab_count = 0;
    uint64_t used_size = arena->used_size;
    uint32_t tab_count = content->tab_count;
    uint32_t covered_tab_count = 0;
    for (uint32_t index = 0; index < content->project_count; index += 1) {
        ASSERT(content->projects[index].first_tab == covered_tab_count);
        covered_tab_count += content->projects[index].tab_count;
    }
    ASSERT(covered_tab_count == tab_count);
    uint64_t *tab_offsets = arena_allocate_array<uint64_t>(arena, (uint64_t)tab_count + 1);
    uint64_t *tab_sizes = arena_allocate_array<uint64_t>(arena, (uint64_t)tab_count + 1);
    uint64_t *use_sequences = arena_allocate_array<uint64_t>(arena, (uint64_t)tab_count + 1);
    uint32_t *sorted_tabs = arena_allocate_array<uint32_t>(arena, (uint64_t)tab_count + 1);
    bool *is_left_out = arena_allocate_array<bool>(arena, (uint64_t)tab_count + 1);
    uint64_t text_used_size = arena->used_size;
    SessionWriter writer = {};
    writer.text = string_builder_create(session_content_text_size_bound(content), arena);
    bool has_room = tab_offsets != nullptr && tab_sizes != nullptr && use_sequences != nullptr && sorted_tabs != nullptr &&
                    is_left_out != nullptr && writer.text.capacity > 0;
    if (!has_room) {
        arena_rewind(arena, used_size);
        return false;
    }

    writer.check = CHECK_START;
    writer_add_uint64(&writer, string_literal("version"), SESSION_VERSION);
    if (content->chosen_font_size > 0.0f) {
        uint64_t value_offset = 0;
        writer_begin_line(&writer, string_literal("font_size"), &value_offset);
        string_builder_append_hexadecimal(&writer.text, float_bits(content->chosen_font_size), 1);
        writer_end_line(&writer, value_offset);
    }
    if (content->has_soft_wrap) writer_add_bool(&writer, string_literal("soft_wrap"), content->should_wrap_lines);
    if (content->has_side_panel) {
        writer_add_bool(&writer, string_literal("side_panel_visible"), content->is_side_panel_visible);
        writer_add_uint64(&writer, string_literal("side_panel_cells"), content->side_panel_cell_count);
    }
    writer_end_block(&writer);
    for (uint32_t project_index = 0; project_index < content->project_count; project_index += 1) {
        const SessionProject *project = &content->projects[project_index];
        writer.check = CHECK_START;
        writer_add_text(&writer, string_literal("project"), project->path);
        if (project->is_active) writer_add_bool(&writer, string_literal("active"), true);
        if (project->project_git_text.size > 0) {
            writer_add_text(&writer, string_literal("project_git"), project->project_git_text);
        }
        if (project->side_panel_text.size > 0) {
            writer_add_text(&writer, string_literal("side_panel"), project->side_panel_text);
        }
        uint64_t project_check = writer_end_block(&writer);
        for (uint32_t index = 0; index < project->tab_count; index += 1) {
            uint32_t tab_index = project->first_tab + index;
            tab_offsets[tab_index] = writer.text.size;
            writer_add_tab(&writer, &content->tabs[tab_index], project_check);
            tab_sizes[tab_index] = writer.text.size - tab_offsets[tab_index];
        }
    }
    // Written again below when tabs are left out: the count only gets smaller, and so does the text.
    uint64_t end_block_offset = writer.text.size;
    writer_add_end_block(&writer, content->project_count, tab_count);
    ASSERT(!writer.text.is_truncated);

    uint64_t size = writer.text.size;
    if (size > size_limit) {
        for (uint32_t index = 0; index < tab_count; index += 1) {
            use_sequences[index] = content->tabs[index].use_sequence;
            sorted_tabs[index] = index;
        }
        sort_pairs_by_key(use_sequences, sorted_tabs, tab_count, arena);
        uint32_t left_out_count = 0;
        while (size > size_limit && left_out_count < tab_count) {
            uint32_t tab_index = sorted_tabs[left_out_count];
            size -= tab_sizes[tab_index];
            is_left_out[tab_index] = true;
            left_out_count += 1;
        }
        if (size > size_limit) {
            arena_rewind(arena, used_size);
            return false;
        }
        // The blocks of the tabs ascend in the text: what is kept moves down over what is left out.
        writer.text.size = end_block_offset;
        uint64_t read_offset = 0;
        uint64_t write_offset = 0;
        for (uint32_t index = 0; index < tab_count; index += 1) {
            uint64_t kept_end_offset = tab_offsets[index] + (is_left_out[index] ? 0 : tab_sizes[index]);
            memmove(writer.text.data + write_offset, writer.text.data + read_offset, kept_end_offset - read_offset);
            write_offset += kept_end_offset - read_offset;
            read_offset = tab_offsets[index] + tab_sizes[index];
        }
        memmove(writer.text.data + write_offset, writer.text.data + read_offset, writer.text.size - read_offset);
        write_offset += writer.text.size - read_offset;
        *left_out_tab_count = left_out_count;
        writer.text.size = write_offset;
        writer_add_end_block(&writer, content->project_count, tab_count - left_out_count);
    }
    arena_rewind(arena, text_used_size + writer.text.size);
    *text = string_builder_string(&writer.text);
    return true;
}

// Splits `text` at single spaces into exactly `count` parts.
static bool split_numbers(String text, String *parts, uint32_t count) {
    uint64_t offset = 0;
    for (uint32_t index = 0; index < count; index += 1) {
        uint64_t end_offset = string_find_byte(text, ' ', offset);
        if ((end_offset == INVALID_OFFSET) != (index + 1 == count)) return false;
        if (end_offset == INVALID_OFFSET) end_offset = text.size;
        parts[index] = string_slice(text, offset, end_offset);
        offset = end_offset + 1;
    }
    return true;
}

// A float written as its bit pattern; what is not a number in [0, maximum] is 0.
static bool parse_float_bits(String text, float maximum_value, float *value) {
    uint64_t bits = 0;
    if (text.size > FLOAT_DIGIT_COUNT || !string_parse_hexadecimal_uint64(text, &bits)) return false;
    uint32_t narrow_bits = (uint32_t)bits;
    float parsed = 0.0f;
    memcpy(&parsed, &narrow_bits, sizeof(parsed));
    *value = isfinite(parsed) && parsed >= 0.0f && parsed <= maximum_value ? parsed : 0.0f;
    return true;
}

static bool parse_selection(String text, SessionSelection *selection) {
    String parts[4];
    if (!split_numbers(text, parts, 4)) return false;
    return string_parse_uint64(parts[0], &selection->anchor_line) &&
           string_parse_uint64(parts[1], &selection->anchor_line_offset) &&
           string_parse_uint64(parts[2], &selection->caret_line) &&
           string_parse_uint64(parts[3], &selection->caret_line_offset);
}

static bool parse_scroll(String text, SessionPositions *positions) {
    String parts[4];
    if (!split_numbers(text, parts, 4)) return false;
    return string_parse_uint64(parts[0], &positions->top_line) &&
           string_parse_uint64(parts[1], &positions->top_line_offset) &&
           parse_float_bits(parts[2], 1.0f, &positions->top_row_fraction) &&
           parse_float_bits(parts[3], (float)VIEW_FIRST_CELL_LIMIT, &positions->first_cell);
}

static bool parse_path(String text, Arena *arena, String *path) {
    if (!unescape(text, arena, path)) return false;
    if (path->size == 0 || path->size > SESSION_PATH_SIZE_LIMIT || path->data[0] != '/') return false;
    return string_find_byte(*path, 0, 0) == INVALID_OFFSET;
}

enum struct SessionBlockKind : uint8_t {
    None,      // between two blocks
    Unknown,   // began with a line that begins no block
    Header,
    Project,
    Tab,
    End,
};

struct SessionParser {
    SessionBlockKind kind;
    bool is_block_usable;
    uint64_t check;
    // The project the tab blocks belong to; has_project is false when its block was left out.
    bool has_project;
    uint64_t project_check;
    SessionContent header;
    SessionProject project;
    SessionTab tab;
    // What the `end` block that was read last says; has_end is false when it could not be used.
    bool has_end_block;
    bool has_end;
    uint64_t end_project_count;
    uint64_t end_tab_count;
};

static void parser_add_header_line(SessionParser *parser, String key, String value) {
    SessionContent *header = &parser->header;
    uint64_t number = 0;
    bool is_used = false;
    if (string_equals(key, string_literal("font_size"))) {
        is_used = parse_float_bits(value, FONT_SIZE_MAXIMUM, &header->chosen_font_size);
    } else if (string_equals(key, string_literal("soft_wrap"))) {
        is_used = key_value_parse_bool(value, &header->should_wrap_lines);
        header->has_soft_wrap = is_used;
    } else if (string_equals(key, string_literal("side_panel_visible"))) {
        is_used = key_value_parse_bool(value, &header->is_side_panel_visible);
        header->has_side_panel = is_used;
    } else if (string_equals(key, string_literal("side_panel_cells"))) {
        is_used = string_parse_uint64(value, &number);
        header->side_panel_cell_count = (uint32_t)minimum<uint64_t>(number, SESSION_SIDE_PANEL_CELL_LIMIT);
    }
    parser->is_block_usable = parser->is_block_usable && is_used;
}

static void parser_add_project_line(SessionParser *parser, String key, String value, Arena *arena) {
    SessionProject *project = &parser->project;
    bool is_used = false;
    if (string_equals(key, string_literal("active"))) {
        is_used = key_value_parse_bool(value, &project->is_active);
    } else if (string_equals(key, string_literal("project_git"))) {
        is_used = unescape(value, arena, &project->project_git_text) &&
                  project->project_git_text.size <= SESSION_PART_TEXT_SIZE_LIMIT;
    } else if (string_equals(key, string_literal("side_panel"))) {
        is_used = unescape(value, arena, &project->side_panel_text) &&
                  project->side_panel_text.size <= SESSION_PART_TEXT_SIZE_LIMIT;
    }
    parser->is_block_usable = parser->is_block_usable && is_used;
}

static void parser_add_tab_line(SessionParser *parser, String key, String value) {
    SessionTab *tab = &parser->tab;
    SessionPositions *positions = &tab->positions;
    uint64_t number = 0;
    bool is_used = false;
    if (string_equals(key, string_literal("active"))) {
        is_used = key_value_parse_bool(value, &tab->is_active);
    } else if (string_equals(key, string_literal("preview"))) {
        is_used = key_value_parse_bool(value, &tab->is_preview);
    } else if (string_equals(key, string_literal("used"))) {
        is_used = string_parse_uint64(value, &tab->use_sequence);
    } else if (string_equals(key, string_literal("scroll"))) {
        is_used = parse_scroll(value, positions);
    } else if (string_equals(key, string_literal("selection"))) {
        is_used = positions->selection_count < SESSION_SELECTION_LIMIT &&
                  parse_selection(value, &positions->selections[positions->selection_count]);
        if (is_used) positions->selection_count += 1;
    } else if (string_equals(key, string_literal("main_selection"))) {
        is_used = string_parse_uint64(value, &number) && number < SESSION_SELECTION_LIMIT;
        positions->main_selection_index = (uint32_t)number;
    }
    parser->is_block_usable = parser->is_block_usable && is_used;
}

static void parser_begin_block(SessionParser *parser, String key, String value, Arena *arena,
                               const SessionContent *content) {
    parser->is_block_usable = false;
    parser->check = CHECK_START;
    if (string_equals(key, string_literal("project"))) {
        parser->kind = SessionBlockKind::Project;
        parser->project = {};
        parser->has_project = false;
        parser->is_block_usable =
            parse_path(value, arena, &parser->project.path) && content->project_count < SESSION_PROJECT_LIMIT;
    } else if (string_equals(key, string_literal("tab"))) {
        parser->kind = SessionBlockKind::Tab;
        parser->tab = {};
        if (parser->has_project) parser->check = parser->project_check;
        parser->is_block_usable =
            parser->has_project && parse_path(value, arena, &parser->tab.path) && content->tab_count < SESSION_TAB_LIMIT;
    } else if (string_equals(key, string_literal("end"))) {
        String parts[2];
        parser->kind = SessionBlockKind::End;
        parser->has_end_block = true;
        parser->has_end = false;
        parser->is_block_usable = split_numbers(value, parts, 2) &&
                                  string_parse_uint64(parts[0], &parser->end_project_count) &&
                                  string_parse_uint64(parts[1], &parser->end_tab_count);
    } else {
        parser->kind = SessionBlockKind::Unknown;
    }
}

static void parser_end_block(SessionParser *parser, SessionContent *content) {
    if (parser->kind == SessionBlockKind::Header) {
        content->chosen_font_size = parser->header.chosen_font_size;
        content->has_soft_wrap = parser->header.has_soft_wrap;
        content->should_wrap_lines = parser->header.should_wrap_lines;
        content->has_side_panel = parser->header.has_side_panel;
        content->is_side_panel_visible = parser->header.is_side_panel_visible;
        content->side_panel_cell_count = parser->header.side_panel_cell_count;
    } else if (parser->kind == SessionBlockKind::Project) {
        parser->project.first_tab = content->tab_count;
        content->projects[content->project_count] = parser->project;
        content->project_count += 1;
        parser->has_project = true;
        parser->project_check = parser->check;
    } else if (parser->kind == SessionBlockKind::Tab) {
        SessionPositions *positions = &parser->tab.positions;
        if (positions->selection_count == 0) *positions = {};
        if (positions->main_selection_index >= positions->selection_count) positions->main_selection_index = 0;
        content->tabs[content->tab_count] = parser->tab;
        content->tab_count += 1;
        content->projects[content->project_count - 1].tab_count += 1;
    } else if (parser->kind == SessionBlockKind::End) {
        parser->has_end = true;
    }
}

SessionParseResult session_content_parse(String text, Arena *arena, SessionContent *content,
                                         uint32_t *left_out_block_count) {
    *content = {};
    *left_out_block_count = 0;
    KeyValueReader reader = {text, 0, 0};
    KeyValueEntry entry = {};
    uint64_t version = 0;
    bool has_version = key_value_reader_next(&reader, &entry) == KeyValueLineKind::Entry &&
                       string_equals(entry.key, string_literal("version")) && string_parse_uint64(entry.value, &version);
    if (!has_version) return SessionParseResult::Damaged;
    if (version != SESSION_VERSION) return SessionParseResult::OtherVersion;

    // Every value is turned back into at most its own size and a zero byte.
    uint64_t needed_size =
        sizeof(SessionProject) * SESSION_PROJECT_LIMIT + sizeof(SessionTab) * SESSION_TAB_LIMIT + 2 * text.size + 64;
    if (arena->reserved_size - arena->used_size < needed_size) return SessionParseResult::ArenaFull;
    uint64_t used_size = arena->used_size;
    content->projects = arena_allocate_array<SessionProject>(arena, SESSION_PROJECT_LIMIT);
    content->tabs = arena_allocate_array<SessionTab>(arena, SESSION_TAB_LIMIT);
    if (content->projects == nullptr || content->tabs == nullptr) {
        arena_rewind(arena, used_size);
        *content = {};
        return SessionParseResult::ArenaFull;
    }

    SessionParser parser = {};
    parser.kind = SessionBlockKind::Header;
    parser.is_block_usable = true;
    parser.check = check_add_line(CHECK_START, entry.key, entry.value);
    for (;;) {
        KeyValueLineKind line_kind = key_value_reader_next(&reader, &entry);
        if (line_kind == KeyValueLineKind::End) break;
        bool is_check = line_kind == KeyValueLineKind::Entry && string_equals(entry.key, string_literal("check"));
        if (is_check) {
            uint64_t check = 0;
            bool is_usable = parser.kind != SessionBlockKind::None && parser.is_block_usable &&
                             entry.value.size == CHECK_DIGIT_COUNT && string_parse_hexadecimal_uint64(entry.value, &check) &&
                             check == parser.check;
            if (is_usable) {
                parser_end_block(&parser, content);
            } else {
                *left_out_block_count += 1;
            }
            parser.kind = SessionBlockKind::None;
            continue;
        }
        if (line_kind == KeyValueLineKind::Invalid) {
            if (parser.kind == SessionBlockKind::None) parser.kind = SessionBlockKind::Unknown;
            parser.is_block_usable = false;
            continue;
        }
        if (parser.kind == SessionBlockKind::None) {
            parser_begin_block(&parser, entry.key, entry.value, arena, content);
        } else if (parser.kind == SessionBlockKind::Header) {
            parser_add_header_line(&parser, entry.key, entry.value);
        } else if (parser.kind == SessionBlockKind::Project) {
            parser_add_project_line(&parser, entry.key, entry.value, arena);
        } else if (parser.kind == SessionBlockKind::Tab) {
            parser_add_tab_line(&parser, entry.key, entry.value);
        } else if (parser.kind == SessionBlockKind::End) {
            parser.is_block_usable = false;
        }
        parser.check = check_add_line(parser.check, entry.key, entry.value);
    }
    if (parser.kind != SessionBlockKind::None) *left_out_block_count += 1;
    if (!parser.has_end_block) *left_out_block_count += 1;
    if (parser.has_end) {
        uint64_t missing_project_count =
            parser.end_project_count - minimum<uint64_t>(parser.end_project_count, content->project_count);
        uint64_t missing_tab_count = parser.end_tab_count - minimum<uint64_t>(parser.end_tab_count, content->tab_count);
        uint64_t missing_count =
            minimum<uint64_t>(missing_project_count, UINT32_MAX) + minimum<uint64_t>(missing_tab_count, UINT32_MAX);
        *left_out_block_count = (uint32_t)clamp<uint64_t>(missing_count, *left_out_block_count, UINT32_MAX);
    }
    return SessionParseResult::Ok;
}
