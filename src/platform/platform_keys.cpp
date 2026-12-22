#include "platform/platform_internal.h"

// Virtual key codes of the system (kVK_... in HIToolbox/Events.h), which name a place on the
// keyboard, not a character.
constexpr uint16_t KEY_CODE_RETURN = 0x24;
constexpr uint16_t KEY_CODE_TAB = 0x30;
constexpr uint16_t KEY_CODE_SPACE = 0x31;
constexpr uint16_t KEY_CODE_BACKSPACE = 0x33;
constexpr uint16_t KEY_CODE_ESCAPE = 0x35;
constexpr uint16_t KEY_CODE_KEYPAD_ENTER = 0x4C;
constexpr uint16_t KEY_CODE_F5 = 0x60;
constexpr uint16_t KEY_CODE_F6 = 0x61;
constexpr uint16_t KEY_CODE_F7 = 0x62;
constexpr uint16_t KEY_CODE_F3 = 0x63;
constexpr uint16_t KEY_CODE_F8 = 0x64;
constexpr uint16_t KEY_CODE_F9 = 0x65;
constexpr uint16_t KEY_CODE_F11 = 0x67;
constexpr uint16_t KEY_CODE_F10 = 0x6D;
constexpr uint16_t KEY_CODE_F12 = 0x6F;
constexpr uint16_t KEY_CODE_HOME = 0x73;
constexpr uint16_t KEY_CODE_PAGE_UP = 0x74;
constexpr uint16_t KEY_CODE_DELETE = 0x75;
constexpr uint16_t KEY_CODE_F4 = 0x76;
constexpr uint16_t KEY_CODE_END = 0x77;
constexpr uint16_t KEY_CODE_F2 = 0x78;
constexpr uint16_t KEY_CODE_PAGE_DOWN = 0x79;
constexpr uint16_t KEY_CODE_F1 = 0x7A;
constexpr uint16_t KEY_CODE_LEFT = 0x7B;
constexpr uint16_t KEY_CODE_RIGHT = 0x7C;
constexpr uint16_t KEY_CODE_DOWN = 0x7D;
constexpr uint16_t KEY_CODE_UP = 0x7E;

// The key at each place of the ANSI US layout, indexed by virtual key code.
static const Key ANSI_KEYS[] = {
    Key::A,          Key::S,         Key::D,            Key::F,           Key::H,     Key::G,      Key::Z,      Key::X,
    Key::C,          Key::V,         Key::None,         Key::B,           Key::Q,     Key::W,      Key::E,      Key::R,
    Key::Y,          Key::T,         Key::Digit1,       Key::Digit2,      Key::Digit3, Key::Digit4, Key::Digit6, Key::Digit5,
    Key::Equal,      Key::Digit9,    Key::Digit7,       Key::Minus,       Key::Digit8, Key::Digit0, Key::RightBracket, Key::O,
    Key::U,          Key::LeftBracket, Key::I,          Key::P,           Key::None,  Key::L,      Key::J,      Key::Quote,
    Key::K,          Key::Semicolon, Key::Backslash,    Key::Comma,       Key::Slash, Key::N,      Key::M,      Key::Period,
    Key::None,       Key::None,      Key::Grave,
};

static Key key_from_code(uint16_t key_code) {
    switch (key_code) {
    case KEY_CODE_RETURN:
    case KEY_CODE_KEYPAD_ENTER: return Key::Return;
    case KEY_CODE_TAB: return Key::Tab;
    case KEY_CODE_SPACE: return Key::Space;
    case KEY_CODE_BACKSPACE: return Key::Backspace;
    case KEY_CODE_ESCAPE: return Key::Escape;
    case KEY_CODE_DELETE: return Key::Delete;
    case KEY_CODE_HOME: return Key::Home;
    case KEY_CODE_END: return Key::End;
    case KEY_CODE_PAGE_UP: return Key::PageUp;
    case KEY_CODE_PAGE_DOWN: return Key::PageDown;
    case KEY_CODE_LEFT: return Key::Left;
    case KEY_CODE_RIGHT: return Key::Right;
    case KEY_CODE_UP: return Key::Up;
    case KEY_CODE_DOWN: return Key::Down;
    case KEY_CODE_F1: return Key::F1;
    case KEY_CODE_F2: return Key::F2;
    case KEY_CODE_F3: return Key::F3;
    case KEY_CODE_F4: return Key::F4;
    case KEY_CODE_F5: return Key::F5;
    case KEY_CODE_F6: return Key::F6;
    case KEY_CODE_F7: return Key::F7;
    case KEY_CODE_F8: return Key::F8;
    case KEY_CODE_F9: return Key::F9;
    case KEY_CODE_F10: return Key::F10;
    case KEY_CODE_F11: return Key::F11;
    case KEY_CODE_F12: return Key::F12;
    default: return Key::None;
    }
}

Key platform_key_from_character(uint32_t character) {
    if (character >= 'a' && character <= 'z') return (Key)((uint32_t)Key::A + (character - 'a'));
    if (character >= 'A' && character <= 'Z') return (Key)((uint32_t)Key::A + (character - 'A'));
    if (character >= '0' && character <= '9') return (Key)((uint32_t)Key::Digit0 + (character - '0'));
    switch (character) {
    case '-': return Key::Minus;
    case '=': return Key::Equal;
    case '+': return Key::Plus;
    case '[': return Key::LeftBracket;
    case ']': return Key::RightBracket;
    case '\\': return Key::Backslash;
    case ';': return Key::Semicolon;
    case '\'': return Key::Quote;
    case ',': return Key::Comma;
    case '.': return Key::Period;
    case '/': return Key::Slash;
    case '`': return Key::Grave;
    default: return Key::None;
    }
}

static bool key_is_letter(Key key) {
    return key >= Key::A && key <= Key::Z;
}

Key platform_key_name(uint16_t key_code, uint32_t plain_character, uint32_t shift_character, uint32_t command_character,
                      uint8_t *modifiers) {
    Key key = key_from_code(key_code);
    if (key != Key::None) return key;
    if ((*modifiers & MODIFIER_SHIFT) != 0 && shift_character != plain_character) {
        key = platform_key_from_character(shift_character);
        if (key != Key::None && !key_is_letter(key)) {
            *modifiers = (uint8_t)(*modifiers & ~MODIFIER_SHIFT);
            return key;
        }
    }
    key = platform_key_from_character(command_character);
    if (key != Key::None) return key;
    return key_code < sizeof(ANSI_KEYS) / sizeof(ANSI_KEYS[0]) ? ANSI_KEYS[key_code] : Key::None;
}
