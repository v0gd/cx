#include "syntax/syntax_lexer.h"

// SyntaxState.mode: one of the constructs below that is open at the end of the line, and whether
// the next line still belongs to a preprocessor directive.
constexpr uint8_t CPP_MODE_CODE = 0;
constexpr uint8_t CPP_MODE_BLOCK_COMMENT = 1;
constexpr uint8_t CPP_MODE_LINE_COMMENT = 2;   // a line comment whose line ended with a backslash
constexpr uint8_t CPP_MODE_STRING = 3;         // "..." whose line ended with a backslash
constexpr uint8_t CPP_MODE_CHARACTER = 4;      // '...' whose line ended with a backslash
constexpr uint8_t CPP_MODE_RAW_STRING = 5;     // delimiter_size and delimiter_hash say what ends it
constexpr uint8_t CPP_MODE_MASK = 7;
constexpr uint8_t CPP_MODE_DIRECTIVE = 8;

constexpr uint32_t CPP_RAW_DELIMITER_SIZE_LIMIT = 16;

static constexpr Keyword CPP_KEYWORDS[] = {
    {"alignas", TokenKind::Keyword},      {"alignof", TokenKind::Keyword},          {"and", TokenKind::Keyword},
    {"and_eq", TokenKind::Keyword},       {"asm", TokenKind::Keyword},              {"auto", TokenKind::Keyword},
    {"bitand", TokenKind::Keyword},       {"bitor", TokenKind::Keyword},            {"break", TokenKind::Keyword},
    {"case", TokenKind::Keyword},         {"catch", TokenKind::Keyword},            {"class", TokenKind::Keyword},
    {"compl", TokenKind::Keyword},        {"concept", TokenKind::Keyword},          {"const", TokenKind::Keyword},
    {"consteval", TokenKind::Keyword},    {"constexpr", TokenKind::Keyword},        {"constinit", TokenKind::Keyword},
    {"const_cast", TokenKind::Keyword},   {"continue", TokenKind::Keyword},         {"co_await", TokenKind::Keyword},
    {"co_return", TokenKind::Keyword},    {"co_yield", TokenKind::Keyword},         {"decltype", TokenKind::Keyword},
    {"default", TokenKind::Keyword},      {"delete", TokenKind::Keyword},           {"do", TokenKind::Keyword},
    {"dynamic_cast", TokenKind::Keyword}, {"else", TokenKind::Keyword},             {"enum", TokenKind::Keyword},
    {"explicit", TokenKind::Keyword},     {"export", TokenKind::Keyword},           {"extern", TokenKind::Keyword},
    {"final", TokenKind::Keyword},        {"for", TokenKind::Keyword},              {"friend", TokenKind::Keyword},
    {"goto", TokenKind::Keyword},         {"if", TokenKind::Keyword},               {"import", TokenKind::Keyword},
    {"inline", TokenKind::Keyword},       {"module", TokenKind::Keyword},           {"mutable", TokenKind::Keyword},
    {"namespace", TokenKind::Keyword},    {"new", TokenKind::Keyword},              {"noexcept", TokenKind::Keyword},
    {"not", TokenKind::Keyword},          {"not_eq", TokenKind::Keyword},           {"operator", TokenKind::Keyword},
    {"or", TokenKind::Keyword},           {"or_eq", TokenKind::Keyword},            {"override", TokenKind::Keyword},
    {"private", TokenKind::Keyword},      {"protected", TokenKind::Keyword},        {"public", TokenKind::Keyword},
    {"register", TokenKind::Keyword},     {"reinterpret_cast", TokenKind::Keyword}, {"requires", TokenKind::Keyword},
    {"restrict", TokenKind::Keyword},     {"return", TokenKind::Keyword},           {"sizeof", TokenKind::Keyword},
    {"static", TokenKind::Keyword},       {"static_assert", TokenKind::Keyword},    {"static_cast", TokenKind::Keyword},
    {"struct", TokenKind::Keyword},       {"switch", TokenKind::Keyword},           {"template", TokenKind::Keyword},
    {"this", TokenKind::Keyword},         {"thread_local", TokenKind::Keyword},     {"throw", TokenKind::Keyword},
    {"try", TokenKind::Keyword},          {"typedef", TokenKind::Keyword},          {"typeid", TokenKind::Keyword},
    {"typename", TokenKind::Keyword},     {"typeof", TokenKind::Keyword},           {"union", TokenKind::Keyword},
    {"using", TokenKind::Keyword},        {"virtual", TokenKind::Keyword},          {"volatile", TokenKind::Keyword},
    {"while", TokenKind::Keyword},        {"xor", TokenKind::Keyword},              {"xor_eq", TokenKind::Keyword},
    {"_Alignas", TokenKind::Keyword},     {"_Alignof", TokenKind::Keyword},         {"_Atomic", TokenKind::Keyword},
    {"_Generic", TokenKind::Keyword},     {"_Noreturn", TokenKind::Keyword},        {"_Static_assert", TokenKind::Keyword},
    {"_Thread_local", TokenKind::Keyword},
    {"bool", TokenKind::Type},            {"char", TokenKind::Type},                {"char8_t", TokenKind::Type},
    {"char16_t", TokenKind::Type},        {"char32_t", TokenKind::Type},            {"double", TokenKind::Type},
    {"float", TokenKind::Type},           {"int", TokenKind::Type},                 {"long", TokenKind::Type},
    {"short", TokenKind::Type},           {"signed", TokenKind::Type},              {"unsigned", TokenKind::Type},
    {"void", TokenKind::Type},            {"wchar_t", TokenKind::Type},             {"size_t", TokenKind::Type},
    {"ssize_t", TokenKind::Type},         {"ptrdiff_t", TokenKind::Type},           {"intptr_t", TokenKind::Type},
    {"uintptr_t", TokenKind::Type},       {"int8_t", TokenKind::Type},              {"int16_t", TokenKind::Type},
    {"int32_t", TokenKind::Type},         {"int64_t", TokenKind::Type},             {"uint8_t", TokenKind::Type},
    {"uint16_t", TokenKind::Type},        {"uint32_t", TokenKind::Type},            {"uint64_t", TokenKind::Type},
    {"_Bool", TokenKind::Type},           {"_Complex", TokenKind::Type},            {"_Imaginary", TokenKind::Type},
    {"true", TokenKind::Constant},        {"false", TokenKind::Constant},           {"nullptr", TokenKind::Constant},
    {"NULL", TokenKind::Constant},
};

static constexpr auto CPP_KEYWORD_TABLE = keyword_table_make(CPP_KEYWORDS);
static_assert(keyword_table_is_complete(CPP_KEYWORD_TABLE));

struct CppLine {
    uint8_t mode;
    bool is_in_directive;
    // The line so far holds only blanks and comments, so a '#' would start a directive.
    bool is_before_first_token;
    // The last byte of the line is a backslash outside every comment and literal.
    bool has_continuation;
};

static void cpp_lex_block_comment(Lexer *lexer, CppLine *line, uint32_t start_offset) {
    uint32_t offset = lexer->offset;
    line->mode = CPP_MODE_BLOCK_COMMENT;
    while (offset < lexer->size) {
        const void *match = memchr(lexer->data + offset, '*', lexer->size - offset);
        if (match == nullptr) {
            offset = lexer->size;
            break;
        }
        offset = (uint32_t)((const uint8_t *)match - lexer->data) + 1;
        if (offset < lexer->size && lexer->data[offset] == '/') {
            offset += 1;
            line->mode = CPP_MODE_CODE;
            break;
        }
    }
    lexer_add_token(lexer, start_offset, offset, TokenKind::Comment);
    lexer->offset = offset;
}

static void cpp_lex_line_comment(Lexer *lexer, CppLine *line, uint32_t start_offset) {
    lexer_add_token(lexer, start_offset, lexer->size, TokenKind::Comment);
    bool is_continued = lexer->size > start_offset && lexer->data[lexer->size - 1] == '\\';
    line->mode = is_continued ? CPP_MODE_LINE_COMMENT : CPP_MODE_CODE;
    // The spliced line ends with the comment, and with it the directive the comment stands in.
    line->is_in_directive = false;
    lexer->offset = lexer->size;
}

static void cpp_lex_quoted(Lexer *lexer, CppLine *line, uint32_t start_offset, uint8_t quote) {
    QuotedEnd end = lexer_lex_quoted(lexer, start_offset, quote, true);
    if (end == QuotedEnd::Continued) {
        line->mode = quote == '"' ? CPP_MODE_STRING : CPP_MODE_CHARACTER;
    } else {
        line->mode = CPP_MODE_CODE;
    }
}

// Lexes the body of a raw string up to and including `)delimiter"`.
static void cpp_lex_raw_string_body(Lexer *lexer, CppLine *line, uint32_t start_offset) {
    const uint8_t *data = lexer->data;
    uint32_t size = lexer->size;
    uint32_t delimiter_size = lexer->state.delimiter_size;
    uint32_t offset = lexer->offset;
    line->mode = CPP_MODE_RAW_STRING;
    while (offset < size) {
        const void *match = memchr(data + offset, ')', size - offset);
        if (match == nullptr) {
            offset = size;
            break;
        }
        offset = (uint32_t)((const uint8_t *)match - data) + 1;
        if (size - offset > delimiter_size && data[offset + delimiter_size] == '"' &&
            delimiter_hash_bytes(data + offset, delimiter_size) == lexer->state.delimiter_hash) {
            offset += delimiter_size + 1;
            line->mode = CPP_MODE_CODE;
            lexer->state.delimiter_size = 0;
            lexer->state.delimiter_hash = 0;
            break;
        }
    }
    lexer_add_token(lexer, start_offset, offset, TokenKind::String);
    lexer->offset = offset;
}

// lexer->offset is at the '"' behind a prefix that ends in 'R'. Returns false, having done
// nothing, when what follows is not the opening of a raw string.
static bool cpp_lex_raw_string(Lexer *lexer, CppLine *line, uint32_t start_offset) {
    const uint8_t *data = lexer->data;
    uint32_t delimiter_start_offset = lexer->offset + 1;
    uint32_t offset = delimiter_start_offset;
    while (offset < lexer->size && offset - delimiter_start_offset <= CPP_RAW_DELIMITER_SIZE_LIMIT) {
        uint8_t byte = data[offset];
        if (byte == '(') {
            uint32_t delimiter_size = offset - delimiter_start_offset;
            lexer->state.delimiter_size = (uint8_t)delimiter_size;
            lexer->state.delimiter_hash = delimiter_hash_bytes(data + delimiter_start_offset, delimiter_size);
            lexer->offset = offset + 1;
            cpp_lex_raw_string_body(lexer, line, start_offset);
            return true;
        }
        if (byte == ')' || byte == '\\' || byte == '"' || character_has(byte, CHARACTER_BLANK)) return false;
        offset += 1;
    }
    return false;
}

// Whether the identifier [start_offset, end_offset) is an encoding prefix: L, u, U, u8, each
// optionally followed by R, or R alone. `is_raw` tells which.
static bool cpp_is_literal_prefix(const Lexer *lexer, uint32_t start_offset, uint32_t end_offset, bool *is_raw) {
    uint32_t size = end_offset - start_offset;
    const uint8_t *text = lexer->data + start_offset;
    *is_raw = text[size - 1] == 'R';
    if (*is_raw) size -= 1;
    if (size == 0) return *is_raw;
    if (size == 1) return text[0] == 'L' || text[0] == 'u' || text[0] == 'U';
    return size == 2 && text[0] == 'u' && text[1] == '8';
}

static void cpp_lex_identifier(Lexer *lexer, CppLine *line) {
    uint32_t start_offset = lexer->offset;
    uint32_t end_offset = lexer_skip_characters(lexer, start_offset, CHARACTER_IDENTIFIER);
    uint8_t next = lexer_byte_at(lexer, end_offset);
    lexer->offset = end_offset;
    if ((next == '"' || next == '\'') && end_offset - start_offset <= 3) {
        bool is_raw = false;
        if (cpp_is_literal_prefix(lexer, start_offset, end_offset, &is_raw) && (next == '"' || !is_raw)) {
            if (is_raw && cpp_lex_raw_string(lexer, line, start_offset)) return;
            lexer->offset = end_offset + 1;
            cpp_lex_quoted(lexer, line, start_offset, next);
            return;
        }
    }
    if (!lexer_wants_tokens(lexer)) return;
    TokenKind kind = keyword_table_find(&CPP_KEYWORD_TABLE, lexer->data + start_offset, end_offset - start_offset);
    if (kind == TokenKind::Text && next == '(') kind = TokenKind::Function;
    lexer_add_token(lexer, start_offset, end_offset, kind);
}

// lexer->offset is at a '#' that starts a directive.
static void cpp_lex_directive(Lexer *lexer, CppLine *line) {
    uint32_t start_offset = lexer->offset;
    uint32_t name_start_offset = lexer_skip_characters(lexer, start_offset + 1, CHARACTER_BLANK);
    uint32_t name_end_offset = name_start_offset;
    if (character_has(lexer_byte_at(lexer, name_start_offset), CHARACTER_IDENTIFIER_START)) {
        name_end_offset = lexer_skip_characters(lexer, name_start_offset, CHARACTER_IDENTIFIER);
    }
    uint32_t end_offset = name_end_offset > name_start_offset ? name_end_offset : start_offset + 1;
    lexer_add_token(lexer, start_offset, end_offset, TokenKind::Preprocessor);
    lexer->offset = end_offset;
    line->is_in_directive = true;

    bool takes_path = lexer_text_equals(lexer, name_start_offset, name_end_offset, "include") ||
                      lexer_text_equals(lexer, name_start_offset, name_end_offset, "import") ||
                      lexer_text_equals(lexer, name_start_offset, name_end_offset, "include_next") ||
                      lexer_text_equals(lexer, name_start_offset, name_end_offset, "embed");
    if (!takes_path) return;
    uint32_t path_start_offset = lexer_skip_characters(lexer, end_offset, CHARACTER_BLANK);
    if (lexer_byte_at(lexer, path_start_offset) != '<') return;
    uint32_t path_end_offset = path_start_offset + 1;
    while (path_end_offset < lexer->size && lexer->data[path_end_offset] != '>') path_end_offset += 1;
    if (path_end_offset < lexer->size) path_end_offset += 1;
    lexer_add_token(lexer, path_start_offset, path_end_offset, TokenKind::String);
    lexer->offset = path_end_offset;
}

static void cpp_lex_code(Lexer *lexer, CppLine *line) {
    const uint8_t *data = lexer->data;
    while (lexer->offset < lexer->size && line->mode == CPP_MODE_CODE) {
        uint32_t offset = lexer->offset;
        uint8_t byte = data[offset];
        uint8_t next = lexer_byte_at(lexer, offset + 1);
        if (character_has(byte, CHARACTER_BLANK)) {
            lexer->offset = lexer_skip_characters(lexer, offset, CHARACTER_BLANK);
            continue;
        }
        if (byte == '/' && next == '*') {
            lexer->offset = offset + 2;
            cpp_lex_block_comment(lexer, line, offset);
            continue;
        }
        if (byte == '/' && next == '/') {
            cpp_lex_line_comment(lexer, line, offset);
            return;
        }
        bool starts_directive = byte == '#' && line->is_before_first_token && !line->is_in_directive;
        line->is_before_first_token = false;
        if (starts_directive) {
            cpp_lex_directive(lexer, line);
        } else if (character_has(byte, CHARACTER_IDENTIFIER_START)) {
            cpp_lex_identifier(lexer, line);
        } else if (character_has(byte, CHARACTER_DIGIT) || (byte == '.' && character_has(next, CHARACTER_DIGIT))) {
            lexer->offset = lexer_scan_number(lexer, offset, '\'');
            lexer_add_token(lexer, offset, lexer->offset, TokenKind::Number);
        } else if (byte == '"' || byte == '\'') {
            lexer->offset = offset + 1;
            cpp_lex_quoted(lexer, line, offset, byte);
        } else if (byte == '#' && line->is_in_directive) {
            lexer->offset = next == '#' ? offset + 2 : offset + 1;
            lexer_add_token(lexer, offset, lexer->offset, TokenKind::Operator);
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
            if (byte == '\\' && offset + 1 == lexer->size) line->has_continuation = true;
            lexer->offset = offset + 1;
        }
    }
}

void cpp_lex_line(Lexer *lexer) {
    SyntaxState *state = &lexer->state;
    CppLine line = {};
    line.mode = state->mode & CPP_MODE_MASK;
    if (line.mode > CPP_MODE_RAW_STRING) line.mode = CPP_MODE_CODE;
    line.is_in_directive = (state->mode & CPP_MODE_DIRECTIVE) != 0;
    line.is_before_first_token = line.mode == CPP_MODE_CODE && !line.is_in_directive;
    uint8_t delimiter_size = line.mode == CPP_MODE_RAW_STRING ? state->delimiter_size : (uint8_t)0;
    uint32_t delimiter_hash = line.mode == CPP_MODE_RAW_STRING ? state->delimiter_hash : 0;
    *state = {};
    state->delimiter_size = minimum<uint8_t>(delimiter_size, CPP_RAW_DELIMITER_SIZE_LIMIT);
    state->delimiter_hash = delimiter_hash;

    uint32_t start_offset = lexer->offset;
    switch (line.mode) {
    case CPP_MODE_BLOCK_COMMENT: cpp_lex_block_comment(lexer, &line, start_offset); break;
    case CPP_MODE_LINE_COMMENT: cpp_lex_line_comment(lexer, &line, start_offset); break;
    case CPP_MODE_STRING: cpp_lex_quoted(lexer, &line, start_offset, '"'); break;
    case CPP_MODE_CHARACTER: cpp_lex_quoted(lexer, &line, start_offset, '\''); break;
    case CPP_MODE_RAW_STRING: cpp_lex_raw_string_body(lexer, &line, start_offset); break;
    default: break;
    }
    if (line.mode == CPP_MODE_CODE) cpp_lex_code(lexer, &line);

    bool continues_directive = line.is_in_directive && (line.mode != CPP_MODE_CODE || line.has_continuation);
    state->mode = (uint8_t)(line.mode | (continues_directive ? CPP_MODE_DIRECTIVE : 0));
}
