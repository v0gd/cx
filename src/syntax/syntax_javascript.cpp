#include "syntax/syntax_lexer.h"

// SyntaxState.mode: the construct that is open at the end of the line.
constexpr uint8_t JAVASCRIPT_MODE_CODE = 0;
constexpr uint8_t JAVASCRIPT_MODE_BLOCK_COMMENT = 1;
constexpr uint8_t JAVASCRIPT_MODE_TEMPLATE = 2;   // in the text of a template literal
constexpr uint8_t JAVASCRIPT_MODE_SINGLE = 3;     // '...' whose line ended with a backslash
constexpr uint8_t JAVASCRIPT_MODE_DOUBLE = 4;     // "..." whose line ended with a backslash
constexpr uint8_t JAVASCRIPT_MODE_MASK = 7;
// Only with JAVASCRIPT_MODE_BLOCK_COMMENT: the comment stands behind a value, so a '/' behind its
// end divides. Code lines do not carry this: the state of a line would then depend on its last
// token, and a document written without semicolons would need a run for about every second line.
constexpr uint8_t JAVASCRIPT_MODE_AFTER_VALUE = 8;

// SyntaxState.contexts: what a '}' closes. Levels above SYNTAX_CONTEXT_DEPTH_LIMIT are braces.
constexpr uint8_t JAVASCRIPT_CONTEXT_TEMPLATE_EXPRESSION = 1;   // "${" in a template literal
constexpr uint8_t JAVASCRIPT_CONTEXT_BRACE = 2;                 // "{" inside a template expression

static constexpr Keyword JAVASCRIPT_KEYWORDS[] = {
    {"as", TokenKind::Keyword},        {"async", TokenKind::Keyword},      {"await", TokenKind::Keyword},
    {"break", TokenKind::Keyword},     {"case", TokenKind::Keyword},       {"catch", TokenKind::Keyword},
    {"class", TokenKind::Keyword},     {"const", TokenKind::Keyword},      {"constructor", TokenKind::Keyword},
    {"continue", TokenKind::Keyword},  {"debugger", TokenKind::Keyword},   {"default", TokenKind::Keyword},
    {"delete", TokenKind::Keyword},    {"do", TokenKind::Keyword},         {"else", TokenKind::Keyword},
    {"export", TokenKind::Keyword},    {"extends", TokenKind::Keyword},    {"finally", TokenKind::Keyword},
    {"for", TokenKind::Keyword},       {"from", TokenKind::Keyword},       {"function", TokenKind::Keyword},
    {"get", TokenKind::Keyword},       {"if", TokenKind::Keyword},         {"import", TokenKind::Keyword},
    {"in", TokenKind::Keyword},        {"instanceof", TokenKind::Keyword}, {"let", TokenKind::Keyword},
    {"new", TokenKind::Keyword},       {"of", TokenKind::Keyword},         {"return", TokenKind::Keyword},
    {"set", TokenKind::Keyword},       {"static", TokenKind::Keyword},     {"super", TokenKind::Keyword},
    {"switch", TokenKind::Keyword},    {"this", TokenKind::Keyword},       {"throw", TokenKind::Keyword},
    {"try", TokenKind::Keyword},       {"typeof", TokenKind::Keyword},     {"var", TokenKind::Keyword},
    {"void", TokenKind::Keyword},      {"while", TokenKind::Keyword},      {"with", TokenKind::Keyword},
    {"yield", TokenKind::Keyword},     {"true", TokenKind::Constant},      {"false", TokenKind::Constant},
    {"null", TokenKind::Constant},     {"undefined", TokenKind::Constant}, {"NaN", TokenKind::Constant},
    {"Infinity", TokenKind::Constant},
};

// Words that TypeScript adds. Its keywords are all contextual: they are keywords only in front of
// the name or type they apply to.
static constexpr Keyword TYPESCRIPT_KEYWORDS[] = {
    {"abstract", TokenKind::Keyword},  {"asserts", TokenKind::Keyword},    {"declare", TokenKind::Keyword},
    {"enum", TokenKind::Keyword},      {"implements", TokenKind::Keyword}, {"infer", TokenKind::Keyword},
    {"interface", TokenKind::Keyword}, {"is", TokenKind::Keyword},         {"keyof", TokenKind::Keyword},
    {"module", TokenKind::Keyword},    {"namespace", TokenKind::Keyword},  {"override", TokenKind::Keyword},
    {"private", TokenKind::Keyword},   {"protected", TokenKind::Keyword},  {"public", TokenKind::Keyword},
    {"readonly", TokenKind::Keyword},  {"satisfies", TokenKind::Keyword},  {"type", TokenKind::Keyword},
    {"unique", TokenKind::Keyword},    {"any", TokenKind::Type},           {"bigint", TokenKind::Type},
    {"boolean", TokenKind::Type},      {"never", TokenKind::Type},         {"number", TokenKind::Type},
    {"object", TokenKind::Type},       {"string", TokenKind::Type},        {"symbol", TokenKind::Type},
    {"unknown", TokenKind::Type},
};

static constexpr auto JAVASCRIPT_KEYWORD_TABLE = keyword_table_make(JAVASCRIPT_KEYWORDS);
static constexpr auto TYPESCRIPT_KEYWORD_TABLE = keyword_table_make(TYPESCRIPT_KEYWORDS);
static_assert(keyword_table_is_complete(JAVASCRIPT_KEYWORD_TABLE));
static_assert(keyword_table_is_complete(TYPESCRIPT_KEYWORD_TABLE));

struct JavascriptLine {
    uint8_t mode;
    // The last token closes an expression, so a '/' divides.
    bool is_after_value;
    // The line held only blanks and comments so far, and no value is known to stand in front of
    // them on the lines above.
    bool is_before_first_token;
    // Only "function" and a '*' stand in front: an identifier here is the name of the function,
    // also when type parameters and not '(' follow it.
    bool expects_function_name;
    bool is_typescript;
    uint32_t start_offset;
};

static bool javascript_is_identifier_byte(uint8_t byte) {
    return character_has(byte, CHARACTER_IDENTIFIER) || byte == '$';
}

static void javascript_lex_block_comment(Lexer *lexer, JavascriptLine *line, uint32_t start_offset) {
    uint32_t offset = lexer->offset;
    line->mode = JAVASCRIPT_MODE_BLOCK_COMMENT;
    while (offset < lexer->size) {
        const void *match = memchr(lexer->data + offset, '*', lexer->size - offset);
        if (match == nullptr) {
            offset = lexer->size;
            break;
        }
        offset = (uint32_t)((const uint8_t *)match - lexer->data) + 1;
        if (offset < lexer->size && lexer->data[offset] == '/') {
            offset += 1;
            line->mode = JAVASCRIPT_MODE_CODE;
            break;
        }
    }
    lexer_add_token(lexer, start_offset, offset, TokenKind::Comment);
    lexer->offset = offset;
}

// Lexes template text whose opening is [start_offset, lexer->offset) up to the closing backtick or
// the next "${".
static void javascript_lex_template(Lexer *lexer, JavascriptLine *line, uint32_t start_offset) {
    const uint8_t *data = lexer->data;
    uint32_t size = lexer->size;
    uint32_t piece_start_offset = start_offset;
    uint32_t offset = lexer->offset;
    line->mode = JAVASCRIPT_MODE_TEMPLATE;
    while (offset < size) {
        uint8_t byte = data[offset];
        if (byte == '`') {
            offset += 1;
            line->mode = JAVASCRIPT_MODE_CODE;
            line->is_after_value = true;
            break;
        }
        if (byte == '\\') {
            uint32_t escape_end_offset = lexer_scan_escape(lexer, offset);
            lexer_add_token(lexer, piece_start_offset, offset, TokenKind::String);
            lexer_add_token(lexer, offset, escape_end_offset, TokenKind::StringEscape);
            piece_start_offset = escape_end_offset;
            offset = escape_end_offset;
            continue;
        }
        // With every tracked level in use the expression could not be told from a brace when it
        // closes, so the template is lexed without it.
        if (byte == '$' && size - offset >= 2 && data[offset + 1] == '{' &&
            lexer->state.context_depth < SYNTAX_CONTEXT_DEPTH_LIMIT) {
            lexer_add_token(lexer, piece_start_offset, offset, TokenKind::String);
            lexer_add_token(lexer, offset, offset + 2, TokenKind::StringEscape);
            state_push_context(&lexer->state, JAVASCRIPT_CONTEXT_TEMPLATE_EXPRESSION);
            lexer->offset = offset + 2;
            line->mode = JAVASCRIPT_MODE_CODE;
            line->is_after_value = false;
            return;
        }
        offset += 1;
    }
    lexer_add_token(lexer, piece_start_offset, offset, TokenKind::String);
    lexer->offset = offset;
}

static void javascript_lex_quoted(Lexer *lexer, JavascriptLine *line, uint32_t start_offset, uint8_t quote) {
    QuotedEnd end = lexer_lex_quoted(lexer, start_offset, quote, true);
    if (end == QuotedEnd::Continued) {
        line->mode = quote == '"' ? JAVASCRIPT_MODE_DOUBLE : JAVASCRIPT_MODE_SINGLE;
    } else {
        line->mode = JAVASCRIPT_MODE_CODE;
        line->is_after_value = true;
    }
}

// lexer->offset is at the '/' that opens a regular expression literal.
static void javascript_lex_regular_expression(Lexer *lexer) {
    const uint8_t *data = lexer->data;
    uint32_t size = lexer->size;
    uint32_t start_offset = lexer->offset;
    uint32_t offset = start_offset + 1;
    bool is_in_class = false;
    while (offset < size) {
        uint8_t byte = data[offset];
        if (byte == '\\') {
            offset = size - offset >= 2 ? offset + 2 : size;
            continue;
        }
        offset += 1;
        if (byte == '[') {
            is_in_class = true;
        } else if (byte == ']') {
            is_in_class = false;
        } else if (byte == '/' && !is_in_class) {
            while (offset < size && javascript_is_identifier_byte(data[offset])) offset += 1;
            break;
        }
    }
    lexer_add_token(lexer, start_offset, offset, TokenKind::String);
    lexer->offset = offset;
}

// Whether the word that ends at `end_offset` is followed by a blank and then by what a contextual
// keyword applies to: a name, a literal or an opening bracket.
static bool javascript_is_applied(const Lexer *lexer, uint32_t end_offset) {
    if (end_offset + 1 >= lexer->size || !character_has(lexer->data[end_offset], CHARACTER_BLANK)) return false;
    uint8_t following = lexer->data[end_offset + 1];
    return javascript_is_identifier_byte(following) || following == '{' || following == '[' || following == '(' ||
           following == '"' || following == '\'' || following == '`';
}

// Whether the word that ends at `end_offset` is followed by a blank and then by the name of a
// property, as the "get" and "set" of an accessor are: a name, which may be private, a computed
// name or a string.
static bool javascript_is_accessor(const Lexer *lexer, uint32_t end_offset) {
    if (end_offset + 1 >= lexer->size || !character_has(lexer->data[end_offset], CHARACTER_BLANK)) return false;
    uint8_t following = lexer->data[end_offset + 1];
    return javascript_is_identifier_byte(following) || following == '#' || following == '[' || following == '"' ||
           following == '\'';
}

static void javascript_lex_identifier(Lexer *lexer, JavascriptLine *line, bool is_function_name) {
    const uint8_t *data = lexer->data;
    uint32_t start_offset = lexer->offset;
    uint32_t end_offset = start_offset + 1;
    while (end_offset < lexer->size && javascript_is_identifier_byte(data[end_offset])) end_offset += 1;
    lexer->offset = end_offset;
    line->is_after_value = true;

    // Behind "..." stands a value, not the name of a property.
    bool follows_point = start_offset > line->start_offset && data[start_offset - 1] == '.';
    bool follows_spread = follows_point && start_offset - line->start_offset >= 2 && data[start_offset - 2] == '.';
    bool is_property = follows_point && !follows_spread;
    uint8_t next = lexer_byte_at(lexer, end_offset);
    TokenKind kind = TokenKind::Text;
    if (!is_property) {
        uint32_t size = end_offset - start_offset;
        kind = keyword_table_find(&JAVASCRIPT_KEYWORD_TABLE, data + start_offset, size);
        if (kind == TokenKind::Keyword) {
            bool is_contextual = lexer_text_equals(lexer, start_offset, end_offset, "as") ||
                                 lexer_text_equals(lexer, start_offset, end_offset, "of") ||
                                 lexer_text_equals(lexer, start_offset, end_offset, "from");
            // "{ if: 1, from: 2 }": a word directly in front of ':' names a property. Not "default:"
            // of a switch and not the "this: Type" parameter of TypeScript.
            bool is_key = next == ':' && !lexer_text_equals(lexer, start_offset, end_offset, "default") &&
                          !lexer_text_equals(lexer, start_offset, end_offset, "this");
            bool is_accessor_word = lexer_text_equals(lexer, start_offset, end_offset, "get") ||
                                    lexer_text_equals(lexer, start_offset, end_offset, "set");
            if (is_key || (is_contextual && !javascript_is_applied(lexer, end_offset)) ||
                (is_accessor_word && !javascript_is_accessor(lexer, end_offset))) {
                kind = TokenKind::Text;
            } else {
                line->is_after_value = lexer_text_equals(lexer, start_offset, end_offset, "this") ||
                                       lexer_text_equals(lexer, start_offset, end_offset, "super");
                line->expects_function_name = lexer_text_equals(lexer, start_offset, end_offset, "function");
            }
        } else if (kind == TokenKind::Text && line->is_typescript) {
            kind = keyword_table_find(&TYPESCRIPT_KEYWORD_TABLE, data + start_offset, size);
            if (kind == TokenKind::Keyword) {
                if (javascript_is_applied(lexer, end_offset)) {
                    line->is_after_value = false;
                } else {
                    kind = TokenKind::Text;
                }
            }
        }
    }
    if (kind == TokenKind::Text && (next == '(' || is_function_name)) kind = TokenKind::Function;
    lexer_add_token(lexer, start_offset, end_offset, kind);
}

static void javascript_lex_code(Lexer *lexer, JavascriptLine *line) {
    const uint8_t *data = lexer->data;
    SyntaxState *state = &lexer->state;
    while (lexer->offset < lexer->size && line->mode == JAVASCRIPT_MODE_CODE) {
        uint32_t offset = lexer->offset;
        uint8_t byte = data[offset];
        uint8_t next = lexer_byte_at(lexer, offset + 1);
        if (character_has(byte, CHARACTER_BLANK)) {
            lexer->offset = lexer_skip_characters(lexer, offset, CHARACTER_BLANK);
            continue;
        }
        if (byte == '/' && next == '/') {
            lexer_add_token(lexer, offset, lexer->size, TokenKind::Comment);
            lexer->offset = lexer->size;
            continue;
        }
        if (byte == '/' && next == '*') {
            lexer->offset = offset + 2;
            javascript_lex_block_comment(lexer, line, offset);
            continue;
        }
        bool is_first_token = line->is_before_first_token;
        line->is_before_first_token = false;
        bool is_function_name = line->expects_function_name;
        line->expects_function_name = is_function_name && byte == '*';
        if (character_has(byte, CHARACTER_IDENTIFIER_START) || byte == '$') {
            javascript_lex_identifier(lexer, line, is_function_name);
        } else if (character_has(byte, CHARACTER_DIGIT) || (byte == '.' && character_has(next, CHARACTER_DIGIT))) {
            lexer->offset = lexer_scan_number(lexer, offset, 0);
            lexer_add_token(lexer, offset, lexer->offset, TokenKind::Number);
            line->is_after_value = true;
        } else if (byte == '"' || byte == '\'') {
            lexer->offset = offset + 1;
            javascript_lex_quoted(lexer, line, offset, byte);
        } else if (byte == '`') {
            lexer->offset = offset + 1;
            javascript_lex_template(lexer, line, offset);
        } else if (byte == '/') {
            // "</" closes a JSX element; no expression puts a regular expression there.
            bool divides = line->is_after_value || (offset > line->start_offset && data[offset - 1] == '<');
            // What the lines above ended with is not in the state, so what follows decides: "/>"
            // closes a JSX element, and "/ " goes on with an expression that leads with its operator.
            if (is_first_token) divides = next == '>' || character_has(next, CHARACTER_BLANK);
            if (divides) {
                lexer->offset = next == '=' ? offset + 2 : offset + 1;
                lexer_add_token(lexer, offset, lexer->offset, TokenKind::Operator);
                line->is_after_value = false;
            } else {
                javascript_lex_regular_expression(lexer);
                line->is_after_value = true;
            }
        } else if (byte == '{') {
            if (state->context_depth > 0) state_push_context(state, JAVASCRIPT_CONTEXT_BRACE);
            line->is_after_value = false;
            lexer->offset = offset + 1;
        } else if (byte == '}') {
            lexer->offset = offset + 1;
            // Behind a block a regular expression is rare; behind an object literal, and behind the
            // "{value}" of JSX in "{used} / {total}" and "<Item key={id} />", a '/' is none.
            line->is_after_value = true;
            uint8_t context = state_top_context(state);
            state_pop_context(state);
            if (context == JAVASCRIPT_CONTEXT_TEMPLATE_EXPRESSION) {
                lexer_add_token(lexer, offset, offset + 1, TokenKind::StringEscape);
                javascript_lex_template(lexer, line, lexer->offset);
            }
        } else if ((byte == '+' || byte == '-') && next == byte) {
            // "++" and "--" stand on either side of a value, so what a '/' means stays as it was.
            lexer_add_token(lexer, offset, offset + 2, TokenKind::Operator);
            lexer->offset = offset + 2;
        } else if (character_has(byte, CHARACTER_OPERATOR)) {
            uint32_t end_offset = offset + 1;
            while (end_offset < lexer->size && character_has(data[end_offset], CHARACTER_OPERATOR) &&
                   data[end_offset] != '/') {
                end_offset += 1;
            }
            lexer_add_token(lexer, offset, end_offset, TokenKind::Operator);
            lexer->offset = end_offset;
            line->is_after_value = false;
        } else if (byte == '@' && (character_has(next, CHARACTER_IDENTIFIER_START) || next == '$')) {
            uint32_t end_offset = offset + 1;
            while (end_offset < lexer->size &&
                   (javascript_is_identifier_byte(data[end_offset]) || data[end_offset] == '.')) {
                end_offset += 1;
            }
            lexer_add_token(lexer, offset, end_offset, TokenKind::Preprocessor);
            lexer->offset = end_offset;
            line->is_after_value = false;
        } else {
            if (byte == ')' || byte == ']') {
                line->is_after_value = true;
            } else if (byte == '(' || byte == '[' || byte == ',' || byte == ';' || byte == '.') {
                line->is_after_value = false;
            }
            lexer->offset = offset + 1;
        }
    }
}

void javascript_lex_line(Lexer *lexer, bool is_typescript) {
    SyntaxState *state = &lexer->state;
    JavascriptLine line = {};
    line.mode = state->mode & JAVASCRIPT_MODE_MASK;
    if (line.mode > JAVASCRIPT_MODE_DOUBLE) line.mode = JAVASCRIPT_MODE_CODE;
    line.is_after_value = line.mode == JAVASCRIPT_MODE_BLOCK_COMMENT && (state->mode & JAVASCRIPT_MODE_AFTER_VALUE) != 0;
    line.is_before_first_token =
        line.mode == JAVASCRIPT_MODE_CODE || (line.mode == JAVASCRIPT_MODE_BLOCK_COMMENT && !line.is_after_value);
    line.is_typescript = is_typescript;
    line.start_offset = lexer->offset;
    state->mode = 0;
    state->delimiter_size = 0;
    state->padding = 0;
    state->delimiter_hash = 0;
    for (uint32_t index = 0; index < SYNTAX_CONTEXT_DEPTH_LIMIT; index += 1) {
        if (index >= state->context_depth) {
            state->contexts[index] = 0;
        } else if (state->contexts[index] != JAVASCRIPT_CONTEXT_TEMPLATE_EXPRESSION) {
            state->contexts[index] = JAVASCRIPT_CONTEXT_BRACE;
        }
    }

    uint32_t start_offset = lexer->offset;
    bool is_hashbang =
        start_offset == 0 && line.mode == JAVASCRIPT_MODE_CODE && state->context_depth == 0 && lexer_matches(lexer, 0, "#!");
    if (is_hashbang) {
        lexer_add_token(lexer, 0, lexer->size, TokenKind::Comment);
        lexer->offset = lexer->size;
    }
    switch (line.mode) {
    case JAVASCRIPT_MODE_BLOCK_COMMENT: javascript_lex_block_comment(lexer, &line, start_offset); break;
    case JAVASCRIPT_MODE_TEMPLATE: javascript_lex_template(lexer, &line, start_offset); break;
    case JAVASCRIPT_MODE_SINGLE: javascript_lex_quoted(lexer, &line, start_offset, '\''); break;
    case JAVASCRIPT_MODE_DOUBLE: javascript_lex_quoted(lexer, &line, start_offset, '"'); break;
    default: break;
    }
    if (line.mode == JAVASCRIPT_MODE_CODE) javascript_lex_code(lexer, &line);

    bool is_comment_after_value = line.mode == JAVASCRIPT_MODE_BLOCK_COMMENT && line.is_after_value;
    state->mode = (uint8_t)(line.mode | (is_comment_after_value ? JAVASCRIPT_MODE_AFTER_VALUE : 0));
}
