#include "syntax/syntax_lexer.h"

// SyntaxState.mode: the string that is open at the end of the line, and how its text is colored.
constexpr uint8_t PYTHON_MODE_CODE = 0;
constexpr uint8_t PYTHON_MODE_SINGLE = 1;          // '...' whose line ended with a backslash
constexpr uint8_t PYTHON_MODE_DOUBLE = 2;          // "..." whose line ended with a backslash
constexpr uint8_t PYTHON_MODE_TRIPLE_SINGLE = 3;   // '''...'''
constexpr uint8_t PYTHON_MODE_TRIPLE_DOUBLE = 4;   // """..."""
constexpr uint8_t PYTHON_MODE_MASK = 7;
constexpr uint8_t PYTHON_MODE_RAW = 8;             // backslashes are not escapes
constexpr uint8_t PYTHON_MODE_FORMAT = 16;         // braces are replacement fields

static constexpr Keyword PYTHON_KEYWORDS[] = {
    {"and", TokenKind::Keyword},
    {"as", TokenKind::Keyword},
    {"assert", TokenKind::Keyword},
    {"async", TokenKind::Keyword},
    {"await", TokenKind::Keyword},
    {"break", TokenKind::Keyword},
    {"class", TokenKind::Keyword},
    {"continue", TokenKind::Keyword},
    {"def", TokenKind::Keyword},
    {"del", TokenKind::Keyword},
    {"elif", TokenKind::Keyword},
    {"else", TokenKind::Keyword},
    {"except", TokenKind::Keyword},
    {"finally", TokenKind::Keyword},
    {"for", TokenKind::Keyword},
    {"from", TokenKind::Keyword},
    {"global", TokenKind::Keyword},
    {"if", TokenKind::Keyword},
    {"import", TokenKind::Keyword},
    {"in", TokenKind::Keyword},
    {"is", TokenKind::Keyword},
    {"lambda", TokenKind::Keyword},
    {"nonlocal", TokenKind::Keyword},
    {"not", TokenKind::Keyword},
    {"or", TokenKind::Keyword},
    {"pass", TokenKind::Keyword},
    {"raise", TokenKind::Keyword},
    {"return", TokenKind::Keyword},
    {"try", TokenKind::Keyword},
    {"while", TokenKind::Keyword},
    {"with", TokenKind::Keyword},
    {"yield", TokenKind::Keyword},
    {"bool", TokenKind::Type},
    {"bytearray", TokenKind::Type},
    {"bytes", TokenKind::Type},
    {"complex", TokenKind::Type},
    {"dict", TokenKind::Type},
    {"float", TokenKind::Type},
    {"frozenset", TokenKind::Type},
    {"int", TokenKind::Type},
    {"list", TokenKind::Type},
    {"object", TokenKind::Type},
    {"set", TokenKind::Type},
    {"str", TokenKind::Type},
    {"tuple", TokenKind::Type},
    {"True", TokenKind::Constant},
    {"False", TokenKind::Constant},
    {"None", TokenKind::Constant},
    {"NotImplemented", TokenKind::Constant},
    {"Ellipsis", TokenKind::Constant},
};

static constexpr auto PYTHON_KEYWORD_TABLE = keyword_table_make(PYTHON_KEYWORDS);
static_assert(keyword_table_is_complete(PYTHON_KEYWORD_TABLE));

struct PythonString {
    uint8_t quote;
    bool is_triple;
    bool is_raw;
    bool is_format;
};

static bool python_is_string_end(const Lexer *lexer, uint32_t offset, PythonString string) {
    if (lexer->data[offset] != string.quote) return false;
    if (!string.is_triple) return true;
    return lexer->size - offset >= 3 && lexer->data[offset + 1] == string.quote && lexer->data[offset + 2] == string.quote;
}

// lexer->offset is behind the '{' of a replacement field. Returns the offset of its '}', or of
// whatever ends the field first: the end of the string or of the line.
static uint32_t python_skip_replacement_field(const Lexer *lexer, PythonString string) {
    uint32_t offset = lexer->offset;
    uint32_t depth = 1;
    while (offset < lexer->size) {
        uint8_t byte = lexer->data[offset];
        if (byte == '{') {
            depth += 1;
        } else if (byte == '}') {
            depth -= 1;
            if (depth == 0) break;
        } else if (python_is_string_end(lexer, offset, string)) {
            break;
        }
        offset += 1;
    }
    return offset;
}

static uint8_t python_lex_code(Lexer *lexer, bool is_before_first_token);

// Lexes the inside [start_offset, end_offset) of a replacement field: its expression as code, and
// as string what follows the expression, which is the conversion and the format specification.
// They begin at the first ':' or '!' outside brackets and strings that is not the '!' of "!=".
// A string in the expression cannot hold the quote that ends a string around it, so strings are
// at most four inside each other, one of each kind of quote, and that bounds how often a byte
// is looked at.
static void python_lex_replacement_field(Lexer *lexer, uint32_t start_offset, uint32_t end_offset) {
    if (!lexer_wants_tokens(lexer)) return;
    uint32_t expression_end_offset = start_offset;
    uint32_t depth = 0;
    uint8_t quote = 0;
    while (expression_end_offset < end_offset) {
        uint8_t byte = lexer->data[expression_end_offset];
        if (quote != 0) {
            if (byte == quote) quote = 0;
        } else if (byte == '"' || byte == '\'') {
            quote = byte;
        } else if (byte == '(' || byte == '[' || byte == '{') {
            depth += 1;
        } else if (byte == ')' || byte == ']' || byte == '}') {
            depth -= depth > 0 ? 1 : 0;
        } else if (depth == 0 && (byte == ':' || (byte == '!' && lexer_byte_at(lexer, expression_end_offset + 1) != '='))) {
            break;
        }
        expression_end_offset += 1;
    }
    uint32_t size = lexer->size;
    lexer->size = expression_end_offset;
    lexer->offset = start_offset;
    python_lex_code(lexer, false);
    lexer->size = size;
    lexer_add_token(lexer, expression_end_offset, end_offset, TokenKind::String);
}

// `offset` is behind the "\N" of an escape. Returns the offset behind the "{name}" that belongs
// to it, or `offset` when none follows; without it the brace would open a replacement field.
static uint32_t python_skip_character_name(const Lexer *lexer, uint32_t offset) {
    if (lexer_byte_at(lexer, offset) != '{') return offset;
    uint32_t end_offset = offset + 1;
    while (end_offset < lexer->size) {
        uint8_t byte = lexer->data[end_offset];
        if (!character_has(byte, CHARACTER_IDENTIFIER) && byte != ' ' && byte != '-') break;
        end_offset += 1;
    }
    return lexer_byte_at(lexer, end_offset) == '}' ? end_offset + 1 : offset;
}

// Lexes the rest of a string whose opening is [start_offset, lexer->offset) and returns the mode
// for the next line: PYTHON_MODE_CODE when the string ended in this one.
static uint8_t python_lex_string(Lexer *lexer, uint32_t start_offset, PythonString string) {
    const uint8_t *data = lexer->data;
    uint32_t size = lexer->size;
    uint32_t piece_start_offset = start_offset;
    uint32_t offset = lexer->offset;
    bool is_closed = false;
    bool is_continued = false;
    while (offset < size) {
        uint8_t byte = data[offset];
        if (byte == string.quote) {
            if (python_is_string_end(lexer, offset, string)) {
                offset += string.is_triple ? 3 : 1;
                is_closed = true;
                break;
            }
            offset += 1;
        } else if (byte == '\\') {
            if (offset + 1 == size) is_continued = true;
            if (string.is_raw) {
                offset = size - offset >= 2 ? offset + 2 : size;
            } else {
                uint32_t escape_end_offset = lexer_scan_escape(lexer, offset);
                if (lexer_byte_at(lexer, offset + 1) == 'N') {
                    escape_end_offset = python_skip_character_name(lexer, escape_end_offset);
                }
                lexer_add_token(lexer, piece_start_offset, offset, TokenKind::String);
                lexer_add_token(lexer, offset, escape_end_offset, TokenKind::StringEscape);
                piece_start_offset = escape_end_offset;
                offset = escape_end_offset;
            }
        } else if (string.is_format && (byte == '{' || byte == '}')) {
            lexer_add_token(lexer, piece_start_offset, offset, TokenKind::String);
            bool is_doubled = offset + 1 < size && data[offset + 1] == byte;
            uint32_t marker_end_offset = is_doubled ? offset + 2 : offset + 1;
            lexer_add_token(lexer, offset, marker_end_offset, TokenKind::StringEscape);
            offset = marker_end_offset;
            if (byte == '{' && !is_doubled) {
                lexer->offset = offset;
                offset = python_skip_replacement_field(lexer, string);
                python_lex_replacement_field(lexer, marker_end_offset, offset);
                if (offset < size && data[offset] == '}') {
                    lexer_add_token(lexer, offset, offset + 1, TokenKind::StringEscape);
                    offset += 1;
                }
            }
            piece_start_offset = offset;
        } else {
            offset += 1;
        }
    }
    lexer_add_token(lexer, piece_start_offset, offset, TokenKind::String);
    lexer->offset = offset;
    if (is_closed) return PYTHON_MODE_CODE;

    uint8_t mode = PYTHON_MODE_CODE;
    if (string.is_triple) {
        mode = string.quote == '\'' ? PYTHON_MODE_TRIPLE_SINGLE : PYTHON_MODE_TRIPLE_DOUBLE;
    } else if (is_continued) {
        mode = string.quote == '\'' ? PYTHON_MODE_SINGLE : PYTHON_MODE_DOUBLE;
    } else {
        return PYTHON_MODE_CODE;
    }
    return (uint8_t)(mode | (string.is_raw ? PYTHON_MODE_RAW : 0) | (string.is_format ? PYTHON_MODE_FORMAT : 0));
}

// lexer->offset is at the quote that opens a string; the string's prefix starts at start_offset.
static uint8_t python_lex_string_start(Lexer *lexer, uint32_t start_offset, bool is_raw, bool is_format) {
    uint32_t offset = lexer->offset;
    PythonString string = {};
    string.quote = lexer->data[offset];
    string.is_raw = is_raw;
    string.is_format = is_format;
    string.is_triple =
        lexer->size - offset >= 3 && lexer->data[offset + 1] == string.quote && lexer->data[offset + 2] == string.quote;
    lexer->offset = offset + (string.is_triple ? 3 : 1);
    return python_lex_string(lexer, start_offset, string);
}

// Whether the identifier [start_offset, end_offset) is a string prefix: any of r, u, b, f, t alone,
// or r together with one of b, f, t, in either order and case.
static bool python_is_string_prefix(const Lexer *lexer, uint32_t start_offset, uint32_t end_offset, bool *is_raw,
                                    bool *is_format) {
    uint32_t size = end_offset - start_offset;
    if (size > 2) return false;
    uint32_t raw_count = 0;
    uint32_t format_count = 0;
    uint32_t other_count = 0;
    for (uint32_t offset = start_offset; offset < end_offset; offset += 1) {
        uint8_t letter = (uint8_t)(lexer->data[offset] | 0x20);
        if (letter == 'r') {
            raw_count += 1;
        } else if (letter == 'f' || letter == 't') {
            format_count += 1;
        } else if (letter == 'b' || letter == 'u') {
            other_count += 1;
        } else {
            return false;
        }
    }
    if (size == 2 && (raw_count != 1 || lexer->data[start_offset] == 'u' || lexer->data[start_offset] == 'U' ||
                      lexer->data[start_offset + 1] == 'u' || lexer->data[start_offset + 1] == 'U')) {
        return false;
    }
    *is_raw = raw_count == 1;
    *is_format = format_count == 1;
    return raw_count + format_count + other_count == size;
}

// Whether the first word of a line, [start_offset, end_offset), is "match", "case" or "type" used as
// a keyword: a blank follows and then what begins a subject, a pattern or a name, not what goes
// on with an expression as in "match = 1" and "match is None".
static bool python_is_soft_keyword(const Lexer *lexer, uint32_t start_offset, uint32_t end_offset) {
    bool is_type = lexer_text_equals(lexer, start_offset, end_offset, "type");
    if (!is_type && !lexer_text_equals(lexer, start_offset, end_offset, "match") &&
        !lexer_text_equals(lexer, start_offset, end_offset, "case")) {
        return false;
    }
    if (!character_has(lexer_byte_at(lexer, end_offset), CHARACTER_BLANK)) return false;
    uint32_t following_offset = end_offset + 1;
    uint8_t following = lexer_byte_at(lexer, following_offset);
    if (character_has(following, CHARACTER_IDENTIFIER_START)) {
        uint32_t following_end_offset = lexer_skip_characters(lexer, following_offset, CHARACTER_IDENTIFIER);
        return keyword_table_find(&PYTHON_KEYWORD_TABLE, lexer->data + following_offset,
                                  following_end_offset - following_offset) != TokenKind::Keyword;
    }
    if (is_type) return false;
    bool is_negative_number = following == '-' && character_has(lexer_byte_at(lexer, following_offset + 1), CHARACTER_DIGIT);
    return character_has(following, CHARACTER_DIGIT) || following == '"' || following == '\'' || following == '(' ||
           following == '[' || following == '{' || is_negative_number;
}

static uint8_t python_lex_code(Lexer *lexer, bool is_before_first_token) {
    const uint8_t *data = lexer->data;
    // Directly behind "def": an identifier here names the function, also in front of type parameters.
    bool expects_function_name = false;
    while (lexer->offset < lexer->size) {
        uint32_t offset = lexer->offset;
        uint8_t byte = data[offset];
        uint8_t next = lexer_byte_at(lexer, offset + 1);
        if (character_has(byte, CHARACTER_BLANK)) {
            lexer->offset = lexer_skip_characters(lexer, offset, CHARACTER_BLANK);
            continue;
        }
        bool is_first_token = is_before_first_token;
        is_before_first_token = false;
        bool is_function_name = expects_function_name;
        expects_function_name = false;
        if (character_has(byte, CHARACTER_IDENTIFIER_START)) {
            uint32_t end_offset = lexer_skip_characters(lexer, offset, CHARACTER_IDENTIFIER);
            uint8_t following = lexer_byte_at(lexer, end_offset);
            lexer->offset = end_offset;
            bool is_raw = false;
            bool is_format = false;
            if ((following == '"' || following == '\'') &&
                python_is_string_prefix(lexer, offset, end_offset, &is_raw, &is_format)) {
                uint8_t mode = python_lex_string_start(lexer, offset, is_raw, is_format);
                if (mode != PYTHON_MODE_CODE) return mode;
                continue;
            }
            if (!lexer_wants_tokens(lexer)) continue;
            TokenKind kind = keyword_table_find(&PYTHON_KEYWORD_TABLE, data + offset, end_offset - offset);
            bool is_soft_keyword =
                kind == TokenKind::Text && is_first_token && python_is_soft_keyword(lexer, offset, end_offset);
            if (is_soft_keyword) kind = TokenKind::Keyword;
            if (kind == TokenKind::Text && (following == '(' || is_function_name)) kind = TokenKind::Function;
            expects_function_name = kind == TokenKind::Keyword && lexer_text_equals(lexer, offset, end_offset, "def");
            lexer_add_token(lexer, offset, end_offset, kind);
        } else if (character_has(byte, CHARACTER_DIGIT) || (byte == '.' && character_has(next, CHARACTER_DIGIT))) {
            lexer->offset = lexer_scan_number(lexer, offset, 0);
            lexer_add_token(lexer, offset, lexer->offset, TokenKind::Number);
        } else if (byte == '"' || byte == '\'') {
            uint8_t mode = python_lex_string_start(lexer, offset, false, false);
            if (mode != PYTHON_MODE_CODE) return mode;
        } else if (byte == '#') {
            lexer_add_token(lexer, offset, lexer->size, TokenKind::Comment);
            lexer->offset = lexer->size;
        } else if (byte == '@' && is_first_token && character_has(next, CHARACTER_IDENTIFIER_START)) {
            uint32_t end_offset = offset + 1;
            while (end_offset < lexer->size &&
                   (character_has(data[end_offset], CHARACTER_IDENTIFIER) || data[end_offset] == '.')) {
                end_offset += 1;
            }
            lexer_add_token(lexer, offset, end_offset, TokenKind::Preprocessor);
            lexer->offset = end_offset;
        } else if (character_has(byte, CHARACTER_OPERATOR) || byte == '@') {
            uint32_t end_offset = lexer_skip_characters(lexer, offset + 1, CHARACTER_OPERATOR);
            lexer_add_token(lexer, offset, end_offset, TokenKind::Operator);
            lexer->offset = end_offset;
        } else {
            lexer->offset = offset + 1;
        }
    }
    return PYTHON_MODE_CODE;
}

void python_lex_line(Lexer *lexer) {
    uint8_t mode = lexer->state.mode;
    lexer->state = {};
    uint8_t kind = mode & PYTHON_MODE_MASK;
    bool starts_in_code = kind == PYTHON_MODE_CODE || kind > PYTHON_MODE_TRIPLE_DOUBLE;
    if (starts_in_code) {
        mode = PYTHON_MODE_CODE;
    } else {
        PythonString string = {};
        string.quote = (kind == PYTHON_MODE_SINGLE || kind == PYTHON_MODE_TRIPLE_SINGLE) ? '\'' : '"';
        string.is_triple = kind == PYTHON_MODE_TRIPLE_SINGLE || kind == PYTHON_MODE_TRIPLE_DOUBLE;
        string.is_raw = (mode & PYTHON_MODE_RAW) != 0;
        string.is_format = (mode & PYTHON_MODE_FORMAT) != 0;
        mode = python_lex_string(lexer, lexer->offset, string);
    }
    if (mode == PYTHON_MODE_CODE) mode = python_lex_code(lexer, starts_in_code);
    lexer->state.mode = mode;
}
