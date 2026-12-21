#include "syntax/syntax_lexer.h"

// SyntaxState.mode: the construct that is open at the end of the line.
constexpr uint8_t GO_MODE_CODE = 0;
constexpr uint8_t GO_MODE_BLOCK_COMMENT = 1;
constexpr uint8_t GO_MODE_RAW_STRING = 2;

static constexpr Keyword GO_KEYWORDS[] = {
    {"break", TokenKind::Keyword},    {"case", TokenKind::Keyword},        {"chan", TokenKind::Keyword},
    {"const", TokenKind::Keyword},    {"continue", TokenKind::Keyword},    {"default", TokenKind::Keyword},
    {"defer", TokenKind::Keyword},    {"else", TokenKind::Keyword},        {"fallthrough", TokenKind::Keyword},
    {"for", TokenKind::Keyword},      {"func", TokenKind::Keyword},        {"go", TokenKind::Keyword},
    {"goto", TokenKind::Keyword},     {"if", TokenKind::Keyword},          {"import", TokenKind::Keyword},
    {"interface", TokenKind::Keyword}, {"map", TokenKind::Keyword},        {"package", TokenKind::Keyword},
    {"range", TokenKind::Keyword},    {"return", TokenKind::Keyword},      {"select", TokenKind::Keyword},
    {"struct", TokenKind::Keyword},   {"switch", TokenKind::Keyword},      {"type", TokenKind::Keyword},
    {"var", TokenKind::Keyword},
    {"any", TokenKind::Type},         {"bool", TokenKind::Type},           {"byte", TokenKind::Type},
    {"comparable", TokenKind::Type},  {"complex64", TokenKind::Type},      {"complex128", TokenKind::Type},
    {"error", TokenKind::Type},       {"float32", TokenKind::Type},        {"float64", TokenKind::Type},
    {"int", TokenKind::Type},         {"int8", TokenKind::Type},           {"int16", TokenKind::Type},
    {"int32", TokenKind::Type},       {"int64", TokenKind::Type},          {"rune", TokenKind::Type},
    {"string", TokenKind::Type},      {"uint", TokenKind::Type},           {"uint8", TokenKind::Type},
    {"uint16", TokenKind::Type},      {"uint32", TokenKind::Type},         {"uint64", TokenKind::Type},
    {"uintptr", TokenKind::Type},
    {"true", TokenKind::Constant},    {"false", TokenKind::Constant},      {"nil", TokenKind::Constant},
    {"iota", TokenKind::Constant},
};

static constexpr auto GO_KEYWORD_TABLE = keyword_table_make(GO_KEYWORDS);
static_assert(keyword_table_is_complete(GO_KEYWORD_TABLE));

// Lexes up to and including `end_byte` followed by `second_end_byte` (0 when the end is one byte).
// Returns whether the end was found.
static bool go_lex_until(Lexer *lexer, uint32_t start_offset, uint8_t end_byte, uint8_t second_end_byte, TokenKind kind) {
    uint32_t offset = lexer->offset;
    bool is_closed = false;
    while (offset < lexer->size) {
        const void *match = memchr(lexer->data + offset, end_byte, lexer->size - offset);
        if (match == nullptr) {
            offset = lexer->size;
            break;
        }
        offset = (uint32_t)((const uint8_t *)match - lexer->data) + 1;
        if (second_end_byte == 0) {
            is_closed = true;
            break;
        }
        if (offset < lexer->size && lexer->data[offset] == second_end_byte) {
            offset += 1;
            is_closed = true;
            break;
        }
    }
    lexer_add_token(lexer, start_offset, offset, kind);
    lexer->offset = offset;
    return is_closed;
}

static uint8_t go_lex_code(Lexer *lexer) {
    const uint8_t *data = lexer->data;
    // Directly behind "func": an identifier here names the function, also in front of type parameters.
    bool expects_function_name = false;
    while (lexer->offset < lexer->size) {
        uint32_t offset = lexer->offset;
        uint8_t byte = data[offset];
        uint8_t next = lexer_byte_at(lexer, offset + 1);
        if (character_has(byte, CHARACTER_BLANK)) {
            lexer->offset = lexer_skip_characters(lexer, offset, CHARACTER_BLANK);
            continue;
        }
        bool is_function_name = expects_function_name;
        expects_function_name = false;
        if (character_has(byte, CHARACTER_IDENTIFIER_START)) {
            uint32_t end_offset = lexer_skip_characters(lexer, offset, CHARACTER_IDENTIFIER);
            lexer->offset = end_offset;
            if (!lexer_wants_tokens(lexer)) continue;
            TokenKind kind = keyword_table_find(&GO_KEYWORD_TABLE, data + offset, end_offset - offset);
            bool is_called = lexer_byte_at(lexer, end_offset) == '(';
            if (kind == TokenKind::Text && (is_called || is_function_name)) kind = TokenKind::Function;
            expects_function_name = kind == TokenKind::Keyword && lexer_text_equals(lexer, offset, end_offset, "func");
            lexer_add_token(lexer, offset, end_offset, kind);
        } else if (character_has(byte, CHARACTER_DIGIT) || (byte == '.' && character_has(next, CHARACTER_DIGIT))) {
            lexer->offset = lexer_scan_number(lexer, offset, 0);
            lexer_add_token(lexer, offset, lexer->offset, TokenKind::Number);
        } else if (byte == '"' || byte == '\'') {
            lexer->offset = offset + 1;
            lexer_lex_quoted(lexer, offset, byte, true);
        } else if (byte == '`') {
            lexer->offset = offset + 1;
            if (!go_lex_until(lexer, offset, '`', 0, TokenKind::String)) return GO_MODE_RAW_STRING;
        } else if (byte == '/' && next == '/') {
            lexer_add_token(lexer, offset, lexer->size, TokenKind::Comment);
            lexer->offset = lexer->size;
        } else if (byte == '/' && next == '*') {
            lexer->offset = offset + 2;
            if (!go_lex_until(lexer, offset, '*', '/', TokenKind::Comment)) return GO_MODE_BLOCK_COMMENT;
        } else if (character_has(byte, CHARACTER_OPERATOR)) {
            uint32_t end_offset = offset + 1;
            while (end_offset < lexer->size && character_has(data[end_offset], CHARACTER_OPERATOR)) {
                uint8_t following = lexer_byte_at(lexer, end_offset + 1);
                if (data[end_offset] == '/' && (following == '/' || following == '*')) break;
                end_offset += 1;
            }
            lexer_add_token(lexer, offset, end_offset, TokenKind::Operator);
            lexer->offset = end_offset;
        } else {
            lexer->offset = offset + 1;
        }
    }
    return GO_MODE_CODE;
}

void go_lex_line(Lexer *lexer) {
    uint8_t mode = lexer->state.mode;
    lexer->state = {};
    uint32_t start_offset = lexer->offset;
    if (mode == GO_MODE_BLOCK_COMMENT) {
        mode = go_lex_until(lexer, start_offset, '*', '/', TokenKind::Comment) ? GO_MODE_CODE : GO_MODE_BLOCK_COMMENT;
    } else if (mode == GO_MODE_RAW_STRING) {
        mode = go_lex_until(lexer, start_offset, '`', 0, TokenKind::String) ? GO_MODE_CODE : GO_MODE_RAW_STRING;
    } else {
        mode = GO_MODE_CODE;
    }
    if (mode == GO_MODE_CODE) mode = go_lex_code(lexer);
    lexer->state.mode = mode;
}
