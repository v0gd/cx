#include <cstdio>
#include <cstring>

#include "app/session.h"
#include "app/theme.h"
#include "test.h"
#include "view/view.h"

// A model of the session file, written from the description in app/session.h alone: its own
// writer and its own reader, with its own line splitting, escapes and check. The format functions
// must agree with it on every text: on what they write, and on what they read from texts that are
// cut off, changed byte by byte, or have lines and blocks repeated, exchanged, removed or filled
// with numbers that are huge, negative or no numbers at all.

static Arena arena;
static uint64_t random_state = 0x0DE1;

static uint64_t random_below(uint64_t limit) {
    return random_next(&random_state) % limit;
}

static uint64_t model_check_add(uint64_t check, const uint8_t *bytes, uint64_t size) {
    for (uint64_t index = 0; index < size; index += 1) {
        check ^= bytes[index];
        check *= 1099511628211ull;
    }
    return check;
}

constexpr uint64_t MODEL_CHECK_START = 14695981039346656037ull;

struct ModelText {
    uint8_t *bytes;
    uint64_t size;
    uint64_t capacity;
    uint64_t check;
};

static void model_append(ModelText *text, const uint8_t *bytes, uint64_t size) {
    CHECK(text->size + size <= text->capacity);
    if (text->size + size > text->capacity) return;
    memcpy(text->bytes + text->size, bytes, size);
    text->size += size;
}

// One line "key = value\n", which the check of the block takes as "key=value\n".
static void model_append_line(ModelText *text, const char *key, const uint8_t *value, uint64_t value_size) {
    model_append(text, (const uint8_t *)key, strlen(key));
    model_append(text, (const uint8_t *)" = ", 3);
    model_append(text, value, value_size);
    model_append(text, (const uint8_t *)"\n", 1);
    text->check = model_check_add(text->check, (const uint8_t *)key, strlen(key));
    text->check = model_check_add(text->check, (const uint8_t *)"=", 1);
    text->check = model_check_add(text->check, value, value_size);
    text->check = model_check_add(text->check, (const uint8_t *)"\n", 1);
}

static void model_append_text_line(ModelText *text, const char *key, const char *value) {
    model_append_line(text, key, (const uint8_t *)value, strlen(value));
}

static uint64_t model_append_check(ModelText *text) {
    char value[32];
    snprintf(value, sizeof(value), "%016llX", (unsigned long long)text->check);
    uint64_t check = text->check;
    model_append(text, (const uint8_t *)"check = ", 8);
    model_append(text, (const uint8_t *)value, 16);
    model_append(text, (const uint8_t *)"\n", 1);
    return check;
}

static void model_append_escaped_line(ModelText *text, const char *key, String value) {
    uint8_t *escaped = arena_allocate(&arena, value.size * 3 + 1, 1);
    CHECK(escaped != nullptr);
    uint64_t size = 0;
    for (uint64_t index = 0; index < value.size; index += 1) {
        uint8_t byte = value.data[index];
        bool is_end_space = byte == ' ' && (index == 0 || index + 1 == value.size);
        if (byte == '%' || byte < 0x20 || byte == 0x7F || is_end_space) {
            snprintf((char *)escaped + size, 4, "%%%02X", byte);
            size += 3;
        } else {
            escaped[size] = byte;
            size += 1;
        }
    }
    model_append_line(text, key, escaped, size);
}

static uint32_t model_float_bits(float value) {
    uint32_t bits = 0;
    memcpy(&bits, &value, 4);
    return bits;
}

static String model_format(const SessionContent *content) {
    ModelText text = {};
    text.capacity = 8ull << 20;
    text.bytes = arena_allocate(&arena, text.capacity, 1);
    CHECK(text.bytes != nullptr);
    char value[128];
    text.check = MODEL_CHECK_START;
    model_append_text_line(&text, "version", "1");
    if (content->chosen_font_size > 0.0f) {
        snprintf(value, sizeof(value), "%X", model_float_bits(content->chosen_font_size));
        model_append_text_line(&text, "font_size", value);
    }
    if (content->has_soft_wrap) model_append_text_line(&text, "soft_wrap", content->should_wrap_lines ? "true" : "false");
    if (content->has_side_panel) {
        model_append_text_line(&text, "side_panel_visible", content->is_side_panel_visible ? "true" : "false");
        snprintf(value, sizeof(value), "%u", content->side_panel_cell_count);
        model_append_text_line(&text, "side_panel_cells", value);
    }
    model_append_check(&text);
    for (uint32_t project_index = 0; project_index < content->project_count; project_index += 1) {
        const SessionProject *project = &content->projects[project_index];
        text.check = MODEL_CHECK_START;
        model_append_escaped_line(&text, "project", project->path);
        if (project->is_active) model_append_text_line(&text, "active", "true");
        if (project->project_git_text.size > 0) model_append_escaped_line(&text, "project_git", project->project_git_text);
        if (project->side_panel_text.size > 0) model_append_escaped_line(&text, "side_panel", project->side_panel_text);
        uint64_t project_check = model_append_check(&text);
        for (uint32_t index = 0; index < project->tab_count; index += 1) {
            const SessionTab *tab = &content->tabs[project->first_tab + index];
            const SessionPositions *positions = &tab->positions;
            text.check = project_check;
            model_append_escaped_line(&text, "tab", tab->path);
            if (tab->is_active) model_append_text_line(&text, "active", "true");
            if (tab->is_preview) model_append_text_line(&text, "preview", "true");
            if (tab->use_sequence > 0) {
                snprintf(value, sizeof(value), "%llu", (unsigned long long)tab->use_sequence);
                model_append_text_line(&text, "used", value);
            }
            if (positions->selection_count > 0) {
                snprintf(value, sizeof(value), "%llu %llu %X %X", (unsigned long long)positions->top_line,
                         (unsigned long long)positions->top_line_offset, model_float_bits(positions->top_row_fraction),
                         model_float_bits(positions->first_cell));
                model_append_text_line(&text, "scroll", value);
            }
            for (uint32_t selection_index = 0; selection_index < positions->selection_count; selection_index += 1) {
                const SessionSelection *selection = &positions->selections[selection_index];
                snprintf(value, sizeof(value), "%llu %llu %llu %llu", (unsigned long long)selection->anchor_line,
                         (unsigned long long)selection->anchor_line_offset, (unsigned long long)selection->caret_line,
                         (unsigned long long)selection->caret_line_offset);
                model_append_text_line(&text, "selection", value);
            }
            if (positions->selection_count > 0 && positions->main_selection_index > 0) {
                snprintf(value, sizeof(value), "%u", positions->main_selection_index);
                model_append_text_line(&text, "main_selection", value);
            }
            model_append_check(&text);
        }
    }
    text.check = MODEL_CHECK_START;
    snprintf(value, sizeof(value), "%u %u", content->project_count, content->tab_count);
    model_append_text_line(&text, "end", value);
    model_append_check(&text);
    return {text.bytes, text.size};
}

// The reader of the model.

struct ModelLine {
    String key;     // empty for a line that is no entry
    String value;
};

static bool model_is_blank(uint8_t byte) {
    return byte == ' ' || byte == '\t' || byte == '\r' || byte == '\n';
}

static String model_trim(const uint8_t *bytes, uint64_t start, uint64_t end) {
    while (start < end && model_is_blank(bytes[start])) start += 1;
    while (end > start && model_is_blank(bytes[end - 1])) end -= 1;
    return {bytes + start, end - start};
}

// The lines of `text` that are neither empty nor comments.
static uint32_t model_split_lines(String text, ModelLine *lines, uint32_t line_capacity) {
    uint32_t line_count = 0;
    uint64_t offset = text.size >= 3 && memcmp(text.data, "\xEF\xBB\xBF", 3) == 0 ? 3 : 0;
    while (offset < text.size) {
        uint64_t end = offset;
        while (end < text.size && text.data[end] != '\n') end += 1;
        String line = model_trim(text.data, offset, end);
        offset = end + 1;
        if (line.size == 0 || line.data[0] == '#') continue;
        CHECK(line_count < line_capacity);
        ModelLine *entry = &lines[line_count];
        line_count += 1;
        *entry = {};
        uint64_t separator = 0;
        while (separator < line.size && line.data[separator] != '=') separator += 1;
        if (separator == line.size) continue;
        entry->key = model_trim(line.data, 0, separator);
        entry->value = model_trim(line.data, separator + 1, line.size);
    }
    return line_count;
}

static bool model_key_is(const ModelLine *line, const char *key) {
    return line->key.size == strlen(key) && memcmp(line->key.data, key, line->key.size) == 0;
}

static bool model_parse_decimal(String text, uint64_t *value) {
    *value = 0;
    if (text.size == 0) return false;
    uint64_t number = 0;
    for (uint64_t index = 0; index < text.size; index += 1) {
        if (text.data[index] < '0' || text.data[index] > '9') return false;
        uint64_t digit = text.data[index] - '0';
        if (number > (UINT64_MAX - digit) / 10) return false;
        number = number * 10 + digit;
    }
    *value = number;
    return true;
}

static bool model_parse_hexadecimal(String text, uint64_t digit_limit, uint64_t *value) {
    *value = 0;
    if (text.size == 0 || text.size > digit_limit) return false;
    for (uint64_t index = 0; index < text.size; index += 1) {
        uint8_t byte = text.data[index];
        uint64_t digit = 0;
        if (byte >= '0' && byte <= '9') {
            digit = byte - '0';
        } else if (byte >= 'A' && byte <= 'F') {
            digit = byte - 'A' + 10;
        } else if (byte >= 'a' && byte <= 'f') {
            digit = byte - 'a' + 10;
        } else {
            return false;
        }
        *value = *value * 16 + digit;
    }
    return true;
}

// The float of a bit pattern; what is no number from 0 to `maximum_value` reads as 0.
static bool model_parse_float(String text, float maximum_value, float *value) {
    uint64_t bits = 0;
    if (!model_parse_hexadecimal(text, 8, &bits)) return false;
    uint32_t narrow_bits = (uint32_t)bits;
    float number = 0.0f;
    memcpy(&number, &narrow_bits, 4);
    // An exponent of all ones is an infinity or no number.
    bool is_finite = (narrow_bits & 0x7F800000u) != 0x7F800000u;
    bool is_in_range = is_finite && number >= 0.0f && number <= maximum_value;
    *value = is_in_range ? number : 0.0f;
    return true;
}

static bool model_parse_bool(String text, bool *value) {
    bool is_true = text.size == 4 && memcmp(text.data, "true", 4) == 0;
    bool is_false = text.size == 5 && memcmp(text.data, "false", 5) == 0;
    *value = is_true;
    return is_true || is_false;
}

static bool model_unescape(String text, String *result) {
    uint8_t *bytes = arena_allocate(&arena, text.size + 1, 1);
    CHECK(bytes != nullptr);
    uint64_t size = 0;
    for (uint64_t index = 0; index < text.size; index += 1) {
        uint8_t byte = text.data[index];
        if (byte == '%') {
            uint64_t value = 0;
            if (text.size - index < 3 || !model_parse_hexadecimal({text.data + index + 1, 2}, 2, &value)) return false;
            byte = (uint8_t)value;
            index += 2;
        }
        bytes[size] = byte;
        size += 1;
    }
    *result = {bytes, size};
    return true;
}

static bool model_parse_path(String text, String *path) {
    if (!model_unescape(text, path) || path->size == 0 || path->size > SESSION_PATH_SIZE_LIMIT) return false;
    if (path->data[0] != '/') return false;
    return memchr(path->data, 0, path->size) == nullptr;
}

// Exactly `count` numbers with one space between them.
static bool model_split_numbers(String text, String *parts, uint32_t count) {
    uint64_t offset = 0;
    for (uint32_t index = 0; index < count; index += 1) {
        uint64_t end = offset;
        while (end < text.size && text.data[end] != ' ') end += 1;
        if ((end == text.size) != (index + 1 == count)) return false;
        parts[index] = {text.data + offset, end - offset};
        offset = end + 1;
    }
    return true;
}

struct ModelContent {
    bool is_damaged;
    bool is_other_version;
    SessionContent content;
    uint32_t left_out_block_count;
};

static bool model_read_header(const ModelLine *lines, uint32_t line_count, SessionContent *content) {
    SessionContent header = {};
    for (uint32_t index = 1; index < line_count; index += 1) {
        const ModelLine *line = &lines[index];
        uint64_t number = 0;
        if (model_key_is(line, "font_size")) {
            if (!model_parse_float(line->value, FONT_SIZE_MAXIMUM, &header.chosen_font_size)) return false;
        } else if (model_key_is(line, "soft_wrap")) {
            if (!model_parse_bool(line->value, &header.should_wrap_lines)) return false;
            header.has_soft_wrap = true;
        } else if (model_key_is(line, "side_panel_visible")) {
            if (!model_parse_bool(line->value, &header.is_side_panel_visible)) return false;
            header.has_side_panel = true;
        } else if (model_key_is(line, "side_panel_cells")) {
            if (!model_parse_decimal(line->value, &number)) return false;
            header.side_panel_cell_count = (uint32_t)minimum<uint64_t>(number, SESSION_SIDE_PANEL_CELL_LIMIT);
        } else {
            return false;
        }
    }
    content->chosen_font_size = header.chosen_font_size;
    content->has_soft_wrap = header.has_soft_wrap;
    content->should_wrap_lines = header.should_wrap_lines;
    content->has_side_panel = header.has_side_panel;
    content->is_side_panel_visible = header.is_side_panel_visible;
    content->side_panel_cell_count = header.side_panel_cell_count;
    return true;
}

static bool model_read_project(const ModelLine *lines, uint32_t line_count, SessionProject *project) {
    *project = {};
    if (!model_parse_path(lines[0].value, &project->path)) return false;
    for (uint32_t index = 1; index < line_count; index += 1) {
        const ModelLine *line = &lines[index];
        if (model_key_is(line, "active")) {
            if (!model_parse_bool(line->value, &project->is_active)) return false;
        } else if (model_key_is(line, "project_git")) {
            if (!model_unescape(line->value, &project->project_git_text)) return false;
            if (project->project_git_text.size > SESSION_PART_TEXT_SIZE_LIMIT) return false;
        } else if (model_key_is(line, "side_panel")) {
            if (!model_unescape(line->value, &project->side_panel_text)) return false;
            if (project->side_panel_text.size > SESSION_PART_TEXT_SIZE_LIMIT) return false;
        } else {
            return false;
        }
    }
    return true;
}

static bool model_read_tab(const ModelLine *lines, uint32_t line_count, SessionTab *tab) {
    *tab = {};
    SessionPositions *positions = &tab->positions;
    if (!model_parse_path(lines[0].value, &tab->path)) return false;
    for (uint32_t index = 1; index < line_count; index += 1) {
        const ModelLine *line = &lines[index];
        String parts[4];
        uint64_t number = 0;
        if (model_key_is(line, "active")) {
            if (!model_parse_bool(line->value, &tab->is_active)) return false;
        } else if (model_key_is(line, "preview")) {
            if (!model_parse_bool(line->value, &tab->is_preview)) return false;
        } else if (model_key_is(line, "used")) {
            if (!model_parse_decimal(line->value, &tab->use_sequence)) return false;
        } else if (model_key_is(line, "scroll")) {
            if (!model_split_numbers(line->value, parts, 4)) return false;
            if (!model_parse_decimal(parts[0], &positions->top_line)) return false;
            if (!model_parse_decimal(parts[1], &positions->top_line_offset)) return false;
            if (!model_parse_float(parts[2], 1.0f, &positions->top_row_fraction)) return false;
            if (!model_parse_float(parts[3], (float)VIEW_FIRST_CELL_LIMIT, &positions->first_cell)) return false;
        } else if (model_key_is(line, "selection")) {
            if (positions->selection_count == SESSION_SELECTION_LIMIT) return false;
            SessionSelection *selection = &positions->selections[positions->selection_count];
            if (!model_split_numbers(line->value, parts, 4)) return false;
            if (!model_parse_decimal(parts[0], &selection->anchor_line)) return false;
            if (!model_parse_decimal(parts[1], &selection->anchor_line_offset)) return false;
            if (!model_parse_decimal(parts[2], &selection->caret_line)) return false;
            if (!model_parse_decimal(parts[3], &selection->caret_line_offset)) return false;
            positions->selection_count += 1;
        } else if (model_key_is(line, "main_selection")) {
            if (!model_parse_decimal(line->value, &number) || number >= SESSION_SELECTION_LIMIT) return false;
            positions->main_selection_index = (uint32_t)number;
        } else {
            return false;
        }
    }
    if (positions->selection_count == 0) *positions = {};
    if (positions->main_selection_index >= positions->selection_count) positions->main_selection_index = 0;
    return true;
}

static ModelContent model_parse(String text) {
    ModelContent model = {};
    SessionContent *content = &model.content;
    uint32_t line_capacity = (uint32_t)text.size / 2 + 2;
    ModelLine *lines = arena_allocate_array<ModelLine>(&arena, line_capacity);
    content->projects = arena_allocate_array<SessionProject>(&arena, SESSION_PROJECT_LIMIT);
    content->tabs = arena_allocate_array<SessionTab>(&arena, SESSION_TAB_LIMIT);
    CHECK(lines != nullptr && content->tabs != nullptr);
    uint32_t line_count = model_split_lines(text, lines, line_capacity);
    uint64_t version = 0;
    if (line_count == 0 || !model_key_is(&lines[0], "version") || !model_parse_decimal(lines[0].value, &version)) {
        model.is_damaged = true;
        return model;
    }
    if (version != 1) {
        model.is_other_version = true;
        return model;
    }
    bool has_project = false;
    uint64_t project_check = 0;
    bool has_end_block = false;
    bool has_end = false;
    uint64_t end_counts[2] = {};
    uint32_t block_start = 0;
    while (block_start < line_count) {
        uint32_t block_end = block_start;
        while (block_end < line_count && !model_key_is(&lines[block_end], "check")) block_end += 1;
        const ModelLine *block = &lines[block_start];
        uint32_t block_line_count = block_end - block_start;
        bool is_header = block_start == 0;
        bool is_end = !is_header && block_line_count > 0 && model_key_is(block, "end");
        has_end_block = has_end_block || is_end;
        if (block_end == line_count) {
            model.left_out_block_count += 1;
            if (is_end) has_end = false;
            break;
        }
        bool is_project = !is_header && block_line_count > 0 && model_key_is(block, "project");
        bool is_tab = !is_header && block_line_count > 0 && model_key_is(block, "tab");
        bool has_entries_only = true;
        uint64_t check = is_tab && has_project ? project_check : MODEL_CHECK_START;
        for (uint32_t index = 0; index < block_line_count; index += 1) {
            has_entries_only = has_entries_only && block[index].key.size > 0;
            check = model_check_add(check, block[index].key.data, block[index].key.size);
            check = model_check_add(check, (const uint8_t *)"=", 1);
            check = model_check_add(check, block[index].value.data, block[index].value.size);
            check = model_check_add(check, (const uint8_t *)"\n", 1);
        }
        uint64_t written_check = 0;
        bool is_whole = has_entries_only && lines[block_end].value.size == 16 &&
                        model_parse_hexadecimal(lines[block_end].value, 16, &written_check) && written_check == check;
        bool is_used = false;
        if (is_project) has_project = false;
        if (is_header) {
            is_used = is_whole && model_read_header(block, block_line_count, content);
        } else if (is_project) {
            SessionProject project = {};
            is_used = is_whole && content->project_count < SESSION_PROJECT_LIMIT &&
                      model_read_project(block, block_line_count, &project);
            if (is_used) {
                project.first_tab = content->tab_count;
                content->projects[content->project_count] = project;
                content->project_count += 1;
                has_project = true;
                project_check = check;
            }
        } else if (is_end) {
            String parts[2];
            is_used = is_whole && block_line_count == 1 && model_split_numbers(block->value, parts, 2) &&
                      model_parse_decimal(parts[0], &end_counts[0]) && model_parse_decimal(parts[1], &end_counts[1]);
            has_end = is_used;
        } else if (is_tab) {
            SessionTab tab = {};
            is_used = is_whole && has_project && content->tab_count < SESSION_TAB_LIMIT &&
                      model_read_tab(block, block_line_count, &tab);
            if (is_used) {
                content->tabs[content->tab_count] = tab;
                content->tab_count += 1;
                content->projects[content->project_count - 1].tab_count += 1;
            }
        }
        if (!is_used) model.left_out_block_count += 1;
        block_start = block_end + 1;
    }
    // A file that is cut off lacks its last block; one that lost blocks elsewhere has fewer than
    // its last block says.
    if (!has_end_block) model.left_out_block_count += 1;
    if (has_end) {
        uint64_t missing_project_count = end_counts[0] > content->project_count ? end_counts[0] - content->project_count : 0;
        uint64_t missing_tab_count = end_counts[1] > content->tab_count ? end_counts[1] - content->tab_count : 0;
        uint64_t missing_count =
            minimum<uint64_t>(missing_project_count, UINT32_MAX) + minimum<uint64_t>(missing_tab_count, UINT32_MAX);
        missing_count = minimum<uint64_t>(missing_count, UINT32_MAX);
        if (missing_count > model.left_out_block_count) model.left_out_block_count = (uint32_t)missing_count;
    }
    return model;
}

static bool positions_equal(const SessionPositions *a, const SessionPositions *b) {
    if (a->selection_count != b->selection_count || a->main_selection_index != b->main_selection_index) return false;
    if (a->top_line != b->top_line || a->top_line_offset != b->top_line_offset) return false;
    if (model_float_bits(a->top_row_fraction) != model_float_bits(b->top_row_fraction)) return false;
    if (model_float_bits(a->first_cell) != model_float_bits(b->first_cell)) return false;
    return memcmp(a->selections, b->selections, sizeof(SessionSelection) * a->selection_count) == 0;
}

static bool contents_equal(const SessionContent *a, const SessionContent *b) {
    if (model_float_bits(a->chosen_font_size) != model_float_bits(b->chosen_font_size)) return false;
    if (a->has_soft_wrap != b->has_soft_wrap || a->should_wrap_lines != b->should_wrap_lines) return false;
    if (a->has_side_panel != b->has_side_panel || a->is_side_panel_visible != b->is_side_panel_visible) return false;
    if (a->side_panel_cell_count != b->side_panel_cell_count) return false;
    if (a->project_count != b->project_count || a->tab_count != b->tab_count) return false;
    for (uint32_t index = 0; index < a->project_count; index += 1) {
        const SessionProject *first = &a->projects[index];
        const SessionProject *second = &b->projects[index];
        if (!string_equals(first->path, second->path) || first->is_active != second->is_active) return false;
        if (!string_equals(first->project_git_text, second->project_git_text)) return false;
        if (!string_equals(first->side_panel_text, second->side_panel_text)) return false;
        if (first->first_tab != second->first_tab || first->tab_count != second->tab_count) return false;
    }
    for (uint32_t index = 0; index < a->tab_count; index += 1) {
        const SessionTab *first = &a->tabs[index];
        const SessionTab *second = &b->tabs[index];
        if (!string_equals(first->path, second->path) || first->is_active != second->is_active) return false;
        if (first->is_preview != second->is_preview || first->use_sequence != second->use_sequence) return false;
        if (!positions_equal(&first->positions, &second->positions)) return false;
    }
    return true;
}

static uint64_t disagreement_count = 0;

// The reader under test and the reader of the model give the same for `text`.
static void check_text(String text, const char *what) {
    uint64_t used_size = arena.used_size;
    ModelContent model = model_parse(text);
    SessionContent parsed = {};
    uint32_t left_out_block_count = 0;
    SessionParseResult result = session_content_parse(text, &arena, &parsed, &left_out_block_count);
    bool is_same = (result == SessionParseResult::Damaged) == model.is_damaged &&
                   (result == SessionParseResult::OtherVersion) == model.is_other_version &&
                   result != SessionParseResult::ArenaFull;
    if (is_same && result == SessionParseResult::Ok) {
        is_same = contents_equal(&parsed, &model.content) && left_out_block_count == model.left_out_block_count;
    }
    if (is_same && result != SessionParseResult::Ok) {
        is_same = parsed.project_count == 0 && parsed.tab_count == 0 && parsed.chosen_font_size == 0.0f &&
                  !parsed.has_soft_wrap && !parsed.has_side_panel;
    }
    CHECK(is_same);
    if (!is_same) {
        disagreement_count += 1;
        if (disagreement_count <= 3) {
            fprintf(stderr,
                    "%s: result %u, model damaged %d other version %d; %u and %u projects, %u and %u tabs, %u and %u "
                    "blocks left out; the text is:\n%.*s\n",
                    what, (uint32_t)result, model.is_damaged, model.is_other_version, parsed.project_count,
                    model.content.project_count, parsed.tab_count, model.content.tab_count, left_out_block_count,
                    model.left_out_block_count, (int)text.size, (const char *)text.data);
        }
    }
    arena_rewind(&arena, used_size);
}

static String random_bytes(uint64_t size, bool is_path) {
    uint8_t *bytes = arena_allocate(&arena, size + 1, 1);
    CHECK(bytes != nullptr);
    for (uint64_t index = 0; index < size; index += 1) {
        uint64_t choice = random_below(6);
        uint8_t byte = (uint8_t)('a' + random_below(26));
        if (choice == 0) byte = (uint8_t)random_below(256);
        if (choice == 1) byte = (uint8_t)" %=#\n\r\t/\x7F\xEF"[random_below(10)];
        if (byte == 0 && is_path) byte = '%';
        bytes[index] = byte;
    }
    if (is_path && size > 0) bytes[0] = '/';
    return {bytes, size};
}

static float random_fraction() {
    return (float)random_below(1u << 20) / (float)(1u << 20);
}

static uint64_t random_number() {
    const uint64_t edges[] = {0, 1, UINT32_MAX, (uint64_t)UINT32_MAX + 1, UINT64_MAX - 1, UINT64_MAX};
    return random_below(3) == 0 ? edges[random_below(6)] : random_below(100000);
}

static SessionContent random_content(uint32_t project_limit, uint32_t tab_limit, uint64_t path_size_limit) {
    SessionContent content = {};
    content.chosen_font_size = random_below(2) == 0 ? 0.0f : FONT_SIZE_MINIMUM + random_fraction() * 20.0f;
    content.has_soft_wrap = random_below(2) == 0;
    content.should_wrap_lines = content.has_soft_wrap && random_below(2) == 0;
    content.has_side_panel = random_below(4) != 0;
    content.is_side_panel_visible = content.has_side_panel && random_below(2) == 0;
    content.side_panel_cell_count = content.has_side_panel ? (uint32_t)random_below(SESSION_SIDE_PANEL_CELL_LIMIT + 1) : 0;
    content.projects = arena_allocate_array<SessionProject>(&arena, SESSION_PROJECT_LIMIT);
    content.tabs = arena_allocate_array<SessionTab>(&arena, SESSION_TAB_LIMIT);
    CHECK(content.tabs != nullptr);
    content.project_count = (uint32_t)random_below(project_limit + 1);
    for (uint32_t project_index = 0; project_index < content.project_count; project_index += 1) {
        SessionProject *project = &content.projects[project_index];
        project->path = random_bytes(1 + random_below(path_size_limit), true);
        project->is_active = random_below(3) == 0;
        if (random_below(2) == 0) project->project_git_text = random_bytes(random_below(40), false);
        if (random_below(2) == 0) project->side_panel_text = random_bytes(random_below(300), false);
        project->first_tab = content.tab_count;
        project->tab_count = (uint32_t)random_below(minimum(tab_limit, SESSION_TAB_LIMIT - content.tab_count) + 1);
        for (uint32_t index = 0; index < project->tab_count; index += 1) {
            SessionTab *tab = &content.tabs[content.tab_count];
            content.tab_count += 1;
            tab->path = random_bytes(1 + random_below(path_size_limit), true);
            tab->is_active = random_below(3) == 0;
            tab->is_preview = random_below(5) == 0;
            tab->use_sequence = random_below(4) == 0 ? 0 : random_number();
            if (random_below(4) == 0) continue;
            SessionPositions *positions = &tab->positions;
            positions->top_line = random_number();
            positions->top_line_offset = random_number();
            positions->top_row_fraction = random_below(3) == 0 ? 0.0f : random_fraction();
            positions->first_cell = random_below(2) == 0 ? 0.0f : random_fraction() * 3000.0f;
            positions->selection_count = 1 + (uint32_t)random_below(SESSION_SELECTION_LIMIT);
            positions->main_selection_index = (uint32_t)random_below(positions->selection_count);
            for (uint32_t selection_index = 0; selection_index < positions->selection_count; selection_index += 1) {
                positions->selections[selection_index] = {random_number(), random_number(), random_number(),
                                                          random_number()};
            }
        }
    }
    return content;
}

// What is written is what the model writes, byte for byte, and both readers read it back whole.
static void test_written_texts() {
    for (uint32_t round = 0; round < 400; round += 1) {
        arena_rewind(&arena, 0);
        SessionContent content = random_content(round % 5 == 0 ? SESSION_PROJECT_LIMIT : 3, round % 11 == 0 ? 120 : 5,
                                                round % 13 == 0 ? 4096 : 60);
        String model_text = model_format(&content);
        String text = {};
        uint32_t left_out_tab_count = 0;
        CHECK(session_content_format(&content, UINT64_MAX, &arena, &text, &left_out_tab_count));
        CHECK(left_out_tab_count == 0 && string_equals(text, model_text));
        ModelContent model = model_parse(text);
        CHECK(!model.is_damaged && !model.is_other_version && model.left_out_block_count == 0);
        CHECK(contents_equal(&model.content, &content));
        check_text(text, "a written text");
    }
}

// The offsets at which the lines of `text` start, and the size of the text behind the last one.
static uint32_t line_offsets(String text, uint64_t *offsets, uint32_t capacity) {
    uint32_t count = 0;
    uint64_t offset = 0;
    while (offset < text.size && count + 1 < capacity) {
        offsets[count] = offset;
        count += 1;
        while (offset < text.size && text.data[offset] != '\n') offset += 1;
        offset += offset < text.size ? 1 : 0;
    }
    offsets[count] = text.size;
    return count;
}

// `text` with the bytes [start_offset, end_offset) replaced by `replacement`.
static String replaced(String text, uint64_t start_offset, uint64_t end_offset, String replacement) {
    uint8_t *bytes = arena_allocate(&arena, text.size + replacement.size + 1, 1);
    CHECK(bytes != nullptr);
    memcpy(bytes, text.data, start_offset);
    memcpy(bytes + start_offset, replacement.data, replacement.size);
    memcpy(bytes + start_offset + replacement.size, text.data + end_offset, text.size - end_offset);
    return {bytes, text.size - (end_offset - start_offset) + replacement.size};
}

// Every `check` line of `text` gets the check its block has now, so that a changed line is read
// as far as its own meaning goes.
static String with_new_checks(String text) {
    uint8_t *bytes = arena_allocate(&arena, text.size + 1, 1);
    ModelLine *lines = arena_allocate_array<ModelLine>(&arena, text.size / 2 + 2);
    CHECK(bytes != nullptr && lines != nullptr);
    memcpy(bytes, text.data, text.size);
    String copy = {bytes, text.size};
    uint32_t line_count = model_split_lines(copy, lines, (uint32_t)text.size / 2 + 2);
    uint64_t check = MODEL_CHECK_START;
    uint64_t project_check = MODEL_CHECK_START;
    bool is_block_start = true;
    bool is_project = false;
    for (uint32_t index = 0; index < line_count; index += 1) {
        const ModelLine *line = &lines[index];
        if (model_key_is(line, "check")) {
            if (line->value.size == 16) {
                char digits[32];
                snprintf(digits, sizeof(digits), "%016llX", (unsigned long long)check);
                memcpy(bytes + (line->value.data - bytes), digits, 16);
            }
            if (is_project) project_check = check;
            is_block_start = true;
            check = MODEL_CHECK_START;
            continue;
        }
        if (is_block_start) {
            is_project = model_key_is(line, "project");
            if (model_key_is(line, "tab")) check = project_check;
            is_block_start = false;
        }
        check = model_check_add(check, line->key.data, line->key.size);
        check = model_check_add(check, (const uint8_t *)"=", 1);
        check = model_check_add(check, line->value.data, line->value.size);
        check = model_check_add(check, (const uint8_t *)"\n", 1);
    }
    return copy;
}

static void test_damaged_texts() {
    const uint8_t replacements[] = {'\n', '\r', ' ', '\t', '=', '%', '#', '0', '9', 'f', 'G', '/', 0, 0x7F, 0x80, 0xFF};
    for (uint32_t round = 0; round < 5; round += 1) {
        arena_rewind(&arena, 0);
        SessionContent content = random_content(round < 2 ? 1 : 3, 3, 20);
        String text = model_format(&content);
        uint8_t *damaged = arena_allocate(&arena, text.size + 2, 1);
        CHECK(damaged != nullptr);
        for (uint64_t size = 0; size <= text.size; size += 1) check_text({text.data, size}, "a text cut off");
        for (uint64_t offset = 0; offset < text.size; offset += 1) {
            memcpy(damaged, text.data, text.size);
            for (uint32_t index = 0; index < sizeof(replacements); index += 1) {
                damaged[offset] = replacements[index];
                check_text({damaged, text.size}, "a text with a byte replaced");
            }
            for (uint32_t bit = 0; bit < 8; bit += 1) {
                damaged[offset] = (uint8_t)(text.data[offset] ^ (1u << bit));
                check_text({damaged, text.size}, "a text with a bit changed");
            }
            memcpy(damaged + offset, text.data + offset + 1, text.size - offset - 1);
            check_text({damaged, text.size - 1}, "a text with a byte removed");
            memcpy(damaged + offset + 1, text.data + offset, text.size - offset);
            check_text({damaged, text.size + 1}, "a text with a byte doubled");
            damaged[offset] = '\n';
            check_text({damaged, text.size + 1}, "a text with a newline inserted");
        }
    }
}

// Lines and blocks that are valid, in places they were not written: removed, doubled, exchanged.
static void test_moved_lines() {
    for (uint32_t round = 0; round < 40; round += 1) {
        arena_rewind(&arena, 0);
        SessionContent content = random_content(4, 4, 16);
        String text = model_format(&content);
        uint64_t *offsets = arena_allocate_array<uint64_t>(&arena, text.size + 2);
        CHECK(offsets != nullptr);
        uint32_t line_count = line_offsets(text, offsets, (uint32_t)text.size + 2);
        for (uint32_t first = 0; first < line_count; first += 1) {
            uint64_t used_size = arena.used_size;
            String line = {text.data + offsets[first], offsets[first + 1] - offsets[first]};
            check_text(replaced(text, offsets[first], offsets[first + 1], {}), "a text with a line removed");
            check_text(replaced(text, offsets[first], offsets[first], line), "a text with a line doubled");
            uint32_t second = (uint32_t)random_below(line_count);
            String other = {text.data + offsets[second], offsets[second + 1] - offsets[second]};
            check_text(replaced(text, offsets[first], offsets[first + 1], other), "a text with a line replaced by another");
            check_text(replaced(text, offsets[first], offsets[first], other), "a text with a line of another place");
            // A run of lines moved to another place: whole blocks among them.
            uint32_t run_end = minimum(first + 1 + (uint32_t)random_below(12), line_count);
            String run = {text.data + offsets[first], offsets[run_end] - offsets[first]};
            check_text(replaced(text, offsets[second], offsets[second], run), "a text with lines doubled elsewhere");
            String without_run = replaced(text, offsets[first], offsets[run_end], {});
            uint64_t target = minimum(offsets[second], without_run.size);
            while (target > 0 && without_run.data[target - 1] != '\n') target -= 1;
            check_text(replaced(without_run, target, target, run), "a text with lines moved");
            arena_rewind(&arena, used_size);
        }
    }
}

// Every value in turn becomes something else, with the checks made to hold again.
static void test_changed_values() {
    const char *values[] = {"",
                            "0",
                            "1",
                            "-1",
                            "+1",
                            "01",
                            "4294967295",
                            "4294967296",
                            "18446744073709551615",
                            "18446744073709551616",
                            "99999999999999999999999999999999",
                            "1e5",
                            "1.5",
                            "0x10",
                            "abc",
                            "true",
                            "false",
                            "TRUE",
                            "7FC00000",
                            "FF800000",
                            "7F800000",
                            "80000000",
                            "3F800000",
                            "3F800001",
                            "100000000",
                            "1 2 3 4",
                            "1 2 3",
                            "1 2 3 4 5",
                            "1  2 3 4",
                            "18446744073709551615 18446744073709551615 18446744073709551615 18446744073709551615",
                            "18446744073709551615 18446744073709551615 3F7FFFFF 4E6E6B28",
                            "0 0 7FC00000 FFFFFFFF",
                            "-1 0 0 0",
                            "/",
                            "relative/path",
                            "./relative",
                            "%",
                            "%2",
                            "%2G",
                            "%00",
                            "/a%00b",
                            "/%2f%2F",
                            "%20",
                            "/ends in a percent %",
                            "0000000000000000",
                            "=",
                            "# no comment"};
    for (uint32_t round = 0; round < 8; round += 1) {
        arena_rewind(&arena, 0);
        SessionContent content = random_content(3, 3, 16);
        String text = model_format(&content);
        uint64_t *offsets = arena_allocate_array<uint64_t>(&arena, text.size + 2);
        CHECK(offsets != nullptr);
        uint32_t line_count = line_offsets(text, offsets, (uint32_t)text.size + 2);
        for (uint32_t line = 0; line < line_count; line += 1) {
            uint64_t value_offset = offsets[line];
            while (value_offset < offsets[line + 1] && text.data[value_offset] != '=') value_offset += 1;
            value_offset = minimum(value_offset + 2, offsets[line + 1] - 1);
            for (uint32_t index = 0; index < sizeof(values) / sizeof(values[0]); index += 1) {
                uint64_t used_size = arena.used_size;
                String changed = replaced(text, value_offset, offsets[line + 1] - 1, string_from_c_string(values[index]));
                check_text(changed, "a text with a value changed");
                check_text(with_new_checks(changed), "a text with a value changed and its check made to hold");
                arena_rewind(&arena, used_size);
            }
        }
    }
}

// More than the limits hold: projects and tabs beyond them are left out and counted, a tab of a
// project that was left out with them; a path and a text of a part at their limits and one byte over.
static void test_limits() {
    arena_rewind(&arena, 0);
    SessionContent content = random_content(0, 0, 8);
    SessionProject *projects = arena_allocate_array<SessionProject>(&arena, SESSION_PROJECT_LIMIT + 3);
    SessionTab *tabs = arena_allocate_array<SessionTab>(&arena, SESSION_TAB_LIMIT + 64);
    CHECK(projects != nullptr && tabs != nullptr);
    content.projects = projects;
    content.tabs = tabs;
    content.project_count = SESSION_PROJECT_LIMIT + 3;
    for (uint32_t index = 0; index < content.project_count; index += 1) {
        projects[index].path = random_bytes(12, true);
        projects[index].first_tab = content.tab_count;
        projects[index].tab_count = index == 2 ? SESSION_TAB_LIMIT + 5 : 2;
        for (uint32_t tab = 0; tab < projects[index].tab_count; tab += 1) {
            tabs[content.tab_count].path = random_bytes(12, true);
            content.tab_count += 1;
        }
    }
    String text = model_format(&content);
    ModelContent model = model_parse(text);
    CHECK(model.content.project_count == SESSION_PROJECT_LIMIT && model.content.tab_count == SESSION_TAB_LIMIT);
    CHECK(model.left_out_block_count == 3 + content.tab_count - SESSION_TAB_LIMIT);
    // The same text without its last block or without one block in its middle: one more is missing.
    uint64_t end_offset = text.size;
    for (uint32_t line = 0; line < 2; line += 1) {
        end_offset -= 1;
        while (end_offset > 0 && text.data[end_offset - 1] != '\n') end_offset -= 1;
    }
    CHECK(model_parse({text.data, end_offset}).left_out_block_count == model.left_out_block_count + 1);
    check_text({text.data, end_offset}, "a text without its last block");
    check_text(text, "a text with more projects and tabs than the limits");

    for (uint32_t round = 0; round < 4; round += 1) {
        arena_rewind(&arena, 0);
        SessionProject project = {};
        SessionTab tab = {};
        SessionContent one = {};
        one.projects = &project;
        one.project_count = 1;
        one.tabs = &tab;
        one.tab_count = 1;
        project.tab_count = 1;
        project.path = random_bytes(SESSION_PATH_SIZE_LIMIT + (round == 1 ? 1 : 0), true);
        tab.path = random_bytes(SESSION_PATH_SIZE_LIMIT + (round == 2 ? 1 : 0), true);
        project.side_panel_text = random_bytes(SESSION_PART_TEXT_SIZE_LIMIT + (round == 3 ? 1 : 0), false);
        project.project_git_text = random_bytes(SESSION_PART_TEXT_SIZE_LIMIT, false);
        ModelContent read = model_parse(model_format(&one));
        CHECK(read.content.project_count == (round == 0 || round == 2 ? 1u : 0u));
        CHECK(read.content.tab_count == (round == 0 ? 1u : 0u));
        check_text(model_format(&one), "a text with a path or a text of a part at its limit");
    }
}

// Texts that are no session at all.
static void test_other_texts() {
    const char *texts[] = {"",
                           "\n",
                           "version",
                           "version = ",
                           "version = 1",
                           "version = 01\ncheck = 0000000000000000\n",
                           "version = 0\n",
                           "version = 2\n",
                           "version = 18446744073709551616\n",
                           " \t version\t=\t1 \r\n",
                           "\xEF\xBB\xBFversion = 1\r\ncheck = 0\r\n",
                           "# a comment\n\nversion = 1\n",
                           "= 1\nversion = 1\n",
                           "project = /a\nversion = 1\n",
                           "version = 1\ncheck\ncheck = \ncheck = 0\ncheck = 00000000000000000\n",
                           "version = 1\nversion = 1\ncheck = 0\n",
                           "version = 1\n\0\0\0\n"};
    for (uint32_t index = 0; index < sizeof(texts) / sizeof(texts[0]); index += 1) {
        check_text(string_from_c_string(texts[index]), "a text that is no session");
    }
    for (uint32_t round = 0; round < 3000; round += 1) {
        arena_rewind(&arena, 0);
        uint64_t size = random_below(400);
        uint8_t *bytes = arena_allocate(&arena, size + 16, 1);
        CHECK(bytes != nullptr);
        const char *words[] = {"version", "project", "tab", "check", "selection", "scroll", "active",
                               "preview", "used",    " = ", "=",     "1",         "\n",     "%",
                               "true",    "/a",      " ",   "\r\n",  "#"};
        uint64_t offset = 0;
        while (offset < size) {
            const char *word = words[random_below(sizeof(words) / sizeof(words[0]))];
            uint64_t word_size = round % 3 == 0 ? 1 : strlen(word);
            if (round % 3 == 0) bytes[offset] = (uint8_t)random_below(256);
            if (round % 3 != 0) memcpy(bytes + offset, word, word_size);
            offset += word_size;
        }
        if (round % 2 == 1) memcpy(bytes, "version = 1\n", 12);
        check_text({bytes, maximum<uint64_t>(offset, 12)}, "a random text");
    }
}

int main() {
    arena = arena_create(512ull << 20);
    test_written_texts();
    test_damaged_texts();
    test_moved_lines();
    test_changed_values();
    test_limits();
    test_other_texts();
    arena_destroy(&arena);
    return test_finish("app_session_model");
}
