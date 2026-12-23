#include "app/script.h"

#include "app/app.h"
#include "file/file.h"

constexpr uint32_t SCRIPT_FRAME_ATTEMPT_LIMIT = 64;

// clang-format off
static const char *const KEY_NAMES[(uint32_t)Key::Count] = {
    "None",
    "A", "B", "C", "D", "E", "F", "G", "H", "I", "J", "K", "L", "M", "N", "O", "P", "Q", "R", "S", "T", "U", "V", "W", "X", "Y", "Z",
    "Digit0", "Digit1", "Digit2", "Digit3", "Digit4", "Digit5", "Digit6", "Digit7", "Digit8", "Digit9",
    "F1", "F2", "F3", "F4", "F5", "F6", "F7", "F8", "F9", "F10", "F11", "F12",
    "Escape", "Return", "Tab", "Space", "Backspace", "Delete",
    "Left", "Right", "Up", "Down", "Home", "End", "PageUp", "PageDown",
    "Minus", "Equal", "Plus", "LeftBracket", "RightBracket", "Backslash", "Semicolon", "Quote", "Comma", "Period", "Slash", "Grave",
};

struct KeyCharacter {
    uint8_t character;
    Key key;
};

static const KeyCharacter KEY_CHARACTERS[] = {
    {'-', Key::Minus}, {'=', Key::Equal}, {'[', Key::LeftBracket}, {']', Key::RightBracket}, {'\\', Key::Backslash},
    {';', Key::Semicolon}, {'\'', Key::Quote}, {',', Key::Comma}, {'.', Key::Period}, {'/', Key::Slash}, {'`', Key::Grave},
};
// clang-format on

static bool script_parse_modifier(String name, uint8_t *modifier) {
    if (string_equals(name, string_literal("Shift")))
        *modifier = MODIFIER_SHIFT;
    else if (string_equals(name, string_literal("Control")))
        *modifier = MODIFIER_CONTROL;
    else if (string_equals(name, string_literal("Option")))
        *modifier = MODIFIER_OPTION;
    else if (string_equals(name, string_literal("Command")))
        *modifier = MODIFIER_COMMAND;
    else
        return false;
    return true;
}

static bool script_parse_key_name(String name, Key *key) {
    if (name.size == 1) {
        uint8_t character = name.data[0];
        if (character >= '0' && character <= '9') {
            *key = (Key)((uint32_t)Key::Digit0 + (character - '0'));
            return true;
        }
        for (const KeyCharacter &key_character : KEY_CHARACTERS) {
            if (key_character.character != character) continue;
            *key = key_character.key;
            return true;
        }
    }
    for (uint32_t index = 1; index < (uint32_t)Key::Count; index += 1) {
        if (!string_equals(name, string_from_c_string(KEY_NAMES[index]))) continue;
        *key = (Key)index;
        return true;
    }
    return false;
}

bool script_parse_key(String text, Key *key, uint8_t *modifiers) {
    *key = Key::None;
    *modifiers = 0;
    uint64_t offset = 0;
    for (;;) {
        uint64_t separator = string_find_byte(text, '+', offset);
        if (separator == INVALID_OFFSET || separator + 1 >= text.size) break;
        uint8_t modifier = 0;
        if (!script_parse_modifier(string_slice(text, offset, separator), &modifier)) return false;
        *modifiers |= modifier;
        offset = separator + 1;
    }
    return script_parse_key_name(string_slice(text, offset, text.size), key);
}

void script_append_key(StringBuilder *text, Key key, uint8_t modifiers) {
    if ((modifiers & MODIFIER_CONTROL) != 0) string_builder_append(text, string_literal("Control+"));
    if ((modifiers & MODIFIER_OPTION) != 0) string_builder_append(text, string_literal("Option+"));
    if ((modifiers & MODIFIER_SHIFT) != 0) string_builder_append(text, string_literal("Shift+"));
    if ((modifiers & MODIFIER_COMMAND) != 0) string_builder_append(text, string_literal("Command+"));
    if (key >= Key::Digit0 && key <= Key::Digit9) {
        string_builder_append_byte(text, (uint8_t)('0' + ((uint32_t)key - (uint32_t)Key::Digit0)));
        return;
    }
    for (const KeyCharacter &key_character : KEY_CHARACTERS) {
        if (key_character.key != key) continue;
        string_builder_append_byte(text, key_character.character);
        return;
    }
    uint32_t index = (uint32_t)key < (uint32_t)Key::Count ? (uint32_t)key : 0;
    string_builder_append(text, string_from_c_string(KEY_NAMES[index]));
}

// The next word of `line` at or behind `*offset`; empty at the end of the line.
static String script_next_word(String line, uint64_t *offset) {
    while (*offset < line.size && line.data[*offset] == ' ') *offset += 1;
    uint64_t start_offset = *offset;
    while (*offset < line.size && line.data[*offset] != ' ') *offset += 1;
    return string_slice(line, start_offset, *offset);
}

static bool script_parse_float(String word, float *value) {
    double parsed = 0.0;
    if (!string_parse_double(word, &parsed) || !(parsed > -1.0e7 && parsed < 1.0e7)) return false;
    *value = (float)parsed;
    return true;
}

static bool script_next_position(String line, uint64_t *offset, float *x, float *y) {
    return script_parse_float(script_next_word(line, offset), x) && script_parse_float(script_next_word(line, offset), y);
}

static bool script_fail(StringBuilder *message, String problem, String detail) {
    string_builder_append(message, problem);
    string_builder_append(message, detail);
    return false;
}

static bool script_send_event(App *app, const PlatformEvent *event, StringBuilder *message) {
    if (app_event_capacity(app) == 0) app_run_frame(app, nullptr, 0);
    if (app_event_capacity(app) == 0) return script_fail(message, string_literal("the application takes no events"), {});
    app_run_frame(app, event, 1);
    return true;
}

static bool script_parse_button(String word, PointerButton *button) {
    if (string_equals(word, string_literal("left")))
        *button = PointerButton::Left;
    else if (string_equals(word, string_literal("right")))
        *button = PointerButton::Right;
    else if (string_equals(word, string_literal("middle")))
        *button = PointerButton::Middle;
    else
        return false;
    return true;
}

static bool script_parse_scroll_phase(String word, ScrollPhase *phase) {
    if (word.size == 0)
        *phase = ScrollPhase::Single;
    else if (string_equals(word, string_literal("begin")))
        *phase = ScrollPhase::Begin;
    else if (string_equals(word, string_literal("continue")))
        *phase = ScrollPhase::Continue;
    else if (string_equals(word, string_literal("end")))
        *phase = ScrollPhase::End;
    else if (string_equals(word, string_literal("momentum")))
        *phase = ScrollPhase::Momentum;
    else
        return false;
    return true;
}

// The words behind the position of a press or release: a count, a button, modifiers, in any order.
static bool script_parse_pointer_words(String line, uint64_t *offset, PlatformEvent *event) {
    for (;;) {
        String word = script_next_word(line, offset);
        if (word.size == 0) return true;
        uint64_t count = 0;
        uint8_t modifier = 0;
        if (string_parse_uint64(word, &count)) {
            if (count < 1 || count > 3) return false;
            event->press_count = (uint8_t)count;
        } else if (script_parse_button(word, &event->button)) {
        } else {
            uint64_t word_offset = 0;
            while (word_offset < word.size) {
                uint64_t separator = string_find_byte(word, '+', word_offset);
                if (separator == INVALID_OFFSET) separator = word.size;
                if (!script_parse_modifier(string_slice(word, word_offset, separator), &modifier)) return false;
                event->modifiers |= modifier;
                word_offset = separator + 1;
            }
        }
    }
}

static bool script_save_frame(App *app, String path, StringBuilder *message) {
    if (path.size == 0) return script_fail(message, string_literal("frame needs the path of a PNG file"), {});
    app->is_draw_needed = true;
    uint32_t attempt_count = 0;
    while ((app->is_draw_needed || app->needs_another_frame) && attempt_count < SCRIPT_FRAME_ATTEMPT_LIMIT) {
        app_run_frame(app, nullptr, 0);
        attempt_count += 1;
    }
    if (!platform_save_frame(path)) return script_fail(message, string_literal("the frame could not be saved to "), path);
    return true;
}

bool script_run_step(App *app, String line, StringBuilder *message) {
    uint64_t offset = 0;
    String kind = script_next_word(line, &offset);
    if (kind.size == 0 || kind.data[0] == '#') return true;
    // One space separates a step from its argument; the rest belongs to the argument as it is.
    String rest = string_slice(line, offset + 1, line.size);
    ScriptState *state = &app->script;
    PlatformEvent event = {};

    if (string_equals(kind, string_literal("key"))) {
        event.kind = PlatformEventKind::KeyPress;
        String name = script_next_word(line, &offset);
        if (!script_parse_key(name, &event.key, &event.modifiers))
            return script_fail(message, string_literal("unknown key: "), name);
        return script_send_event(app, &event, message);
    }
    if (string_equals(kind, string_literal("text"))) {
        event.kind = PlatformEventKind::TextInput;
        event.text = rest;
        return script_send_event(app, &event, message);
    }
    bool is_press = string_equals(kind, string_literal("press"));
    bool is_release = string_equals(kind, string_literal("release"));
    bool is_move = string_equals(kind, string_literal("move"));
    if (is_press || is_release || is_move) {
        event.kind = is_press ? PlatformEventKind::PointerPress
                              : (is_release ? PlatformEventKind::PointerRelease : PlatformEventKind::PointerMove);
        event.press_count = 1;
        if (!script_next_position(line, &offset, &event.x, &event.y)) {
            return script_fail(message, string_literal("a pointer step needs <x> <y>: "), line);
        }
        if (!is_move && !script_parse_pointer_words(line, &offset, &event)) {
            return script_fail(message, string_literal("unknown count, button or modifier: "), line);
        }
        state->pointer_x = event.x;
        state->pointer_y = event.y;
        return script_send_event(app, &event, message);
    }
    if (string_equals(kind, string_literal("scroll"))) {
        event.kind = PlatformEventKind::Scroll;
        event.x = state->pointer_x;
        event.y = state->pointer_y;
        if (!script_next_position(line, &offset, &event.delta_x, &event.delta_y)) {
            return script_fail(message, string_literal("scroll needs <delta_x> <delta_y>: "), line);
        }
        if (!script_parse_scroll_phase(script_next_word(line, &offset), &event.scroll_phase)) {
            return script_fail(message, string_literal("unknown scroll phase: "), line);
        }
        return script_send_event(app, &event, message);
    }
    if (string_equals(kind, string_literal("resize"))) {
        event.kind = PlatformEventKind::WindowResize;
        event.scale_factor = app->window.scale_factor;
        uint64_t width = 0;
        uint64_t height = 0;
        if (!string_parse_uint64(script_next_word(line, &offset), &width) ||
            !string_parse_uint64(script_next_word(line, &offset), &height) || width < 1 || width > 16384 || height < 1 ||
            height > 16384) {
            return script_fail(message, string_literal("resize needs <width> <height> of 1 to 16384 pixels: "), line);
        }
        event.width = (uint32_t)width;
        event.height = (uint32_t)height;
        return script_send_event(app, &event, message);
    }
    if (string_equals(kind, string_literal("wait"))) {
        app_run_until_idle(app);
        return true;
    }
    if (string_equals(kind, string_literal("frame"))) return script_save_frame(app, rest, message);
    if (string_equals(kind, string_literal("answer"))) {
        if (!question_answer(app, rest))
            return script_fail(message, string_literal("no open question has the button: "), rest);
        app_run_frame(app, nullptr, 0);
        return true;
    }
    if (string_equals(kind, string_literal("choose"))) {
        if (rest.size == 0 || rest.size > SCRIPT_CHOSEN_PATH_SIZE_LIMIT) {
            return script_fail(message, string_literal("choose needs a path of at most 4096 bytes"), {});
        }
        memcpy(state->chosen_path, rest.data, rest.size);
        state->chosen_path_size = (uint32_t)rest.size;
        state->has_chosen_path = true;
        return true;
    }
    return script_fail(message, string_literal("unknown step: "), kind);
}

bool script_run(App *app, String text, StringBuilder *message) {
    uint64_t offset = 0;
    uint64_t line_number = 0;
    while (offset < text.size && !app->should_quit) {
        uint64_t line_end = string_find_byte(text, '\n', offset);
        if (line_end == INVALID_OFFSET) line_end = text.size;
        String line = string_slice(text, offset, line_end);
        if (line.size > 0 && line.data[line.size - 1] == '\r') line.size -= 1;
        line_number += 1;
        uint64_t message_size = message->size;
        string_builder_append(message, string_literal("line "));
        string_builder_append_uint64(message, line_number);
        string_builder_append(message, string_literal(": "));
        if (!script_run_step(app, line, message)) return false;
        message->size = message_size;
        offset = line_end + 1;
    }
    return true;
}

bool script_run_file(App *app, String path, StringBuilder *message) {
    Arena arena = arena_create(SCRIPT_SIZE_LIMIT + 4096);
    String text = {};
    FileResult result = file_read_all(path, SCRIPT_SIZE_LIMIT, &arena, &text);
    bool is_run = result == FileResult::Ok;
    if (is_run) {
        is_run = script_run(app, text, message);
    } else {
        string_builder_append(message, string_literal("the script cannot be read: "));
        string_builder_append(message, path);
    }
    arena_destroy(&arena);
    return is_run;
}
