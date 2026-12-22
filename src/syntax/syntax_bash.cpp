#include "syntax/syntax_lexer.h"

// SyntaxState.mode. A quote that holds nothing else is a mode; the constructs that can hold others
// are levels in SyntaxState.contexts.
constexpr uint8_t BASH_QUOTE_NONE = 0;
constexpr uint8_t BASH_QUOTE_SINGLE = 1;        // '...'
constexpr uint8_t BASH_QUOTE_ANSI = 2;          // $'...'
constexpr uint8_t BASH_QUOTE_FLAT_DOUBLE = 3;   // "..." opened with every tracked level in use
constexpr uint8_t BASH_QUOTE_MASK = 3;
// The line ended with a backslash behind the first word of a command, so the next line does not
// start in command position.
constexpr uint8_t BASH_MODE_IS_ARGUMENT = 1 << 2;
constexpr uint8_t BASH_HEREDOC_NONE = 0;
constexpr uint8_t BASH_HEREDOC_PENDING = 1;     // the delimiter was read, the body starts at a later line
constexpr uint8_t BASH_HEREDOC_BODY = 2;        // the next line is body or delimiter
constexpr uint8_t BASH_HEREDOC_SHIFT = 3;
constexpr uint8_t BASH_HEREDOC_MASK = 3;
constexpr uint8_t BASH_MODE_STRIPS_TABS = 1 << 5;   // "<<-"
constexpr uint8_t BASH_MODE_IS_RAW = 1 << 6;        // the delimiter was quoted: the body has no expansions
// A second here-document of the same line waits in contexts[2, 8): flags, size, hash.
constexpr uint8_t BASH_MODE_HAS_SECOND = 1 << 7;

constexpr uint32_t BASH_SECOND_HEREDOC_INDEX = 2;
constexpr uint8_t BASH_SECOND_STRIPS_TABS = 1;
constexpr uint8_t BASH_SECOND_IS_RAW = 2;
constexpr uint32_t BASH_DELIMITER_SIZE_LIMIT = 255;

// SyntaxState.contexts. Levels above SYNTAX_CONTEXT_DEPTH_LIMIT are code closed by ')'.
constexpr uint8_t BASH_CONTEXT_DOUBLE_QUOTE = 1;
constexpr uint8_t BASH_CONTEXT_PARAMETER = 2;                // "${" where single quotes quote
constexpr uint8_t BASH_CONTEXT_QUOTED_PARAMETER = 3;         // "${" in double quotes or a here-document
constexpr uint8_t BASH_CONTEXT_COMMAND_SUBSTITUTION = 4;     // "$("
constexpr uint8_t BASH_CONTEXT_BACKTICK = 5;
constexpr uint8_t BASH_CONTEXT_ARITHMETIC_EXPANSION = 6;     // "$(("
constexpr uint8_t BASH_CONTEXT_ARITHMETIC_COMMAND = 7;       // "(("
constexpr uint8_t BASH_CONTEXT_ARITHMETIC_PARENTHESIS = 8;   // "(" inside arithmetic
constexpr uint8_t BASH_CONTEXT_PARENTHESIS = 9;              // "(" inside code that is itself a level
constexpr uint8_t BASH_CONTEXT_CASE = 10;                    // "case" to "esac", where ')' ends a pattern
constexpr uint8_t BASH_CONTEXT_LAST = BASH_CONTEXT_CASE;

static constexpr Keyword BASH_KEYWORDS[] = {
    {"if", TokenKind::Keyword},      {"then", TokenKind::Keyword},     {"else", TokenKind::Keyword},
    {"elif", TokenKind::Keyword},    {"fi", TokenKind::Keyword},       {"for", TokenKind::Keyword},
    {"while", TokenKind::Keyword},   {"until", TokenKind::Keyword},    {"do", TokenKind::Keyword},
    {"done", TokenKind::Keyword},    {"case", TokenKind::Keyword},     {"esac", TokenKind::Keyword},
    {"select", TokenKind::Keyword},  {"function", TokenKind::Keyword}, {"time", TokenKind::Keyword},
    {"coproc", TokenKind::Keyword},  {"local", TokenKind::Keyword},    {"export", TokenKind::Keyword},
    {"declare", TokenKind::Keyword}, {"readonly", TokenKind::Keyword}, {"typeset", TokenKind::Keyword},
    {"unset", TokenKind::Keyword},   {"return", TokenKind::Keyword},   {"exit", TokenKind::Keyword},
    {"break", TokenKind::Keyword},   {"continue", TokenKind::Keyword}, {"source", TokenKind::Keyword},
    {"eval", TokenKind::Keyword},    {"exec", TokenKind::Keyword},     {"shift", TokenKind::Keyword},
    {"trap", TokenKind::Keyword},    {"set", TokenKind::Keyword},      {"alias", TokenKind::Keyword},
};

static constexpr auto BASH_KEYWORD_TABLE = keyword_table_make(BASH_KEYWORDS);
static_assert(keyword_table_is_complete(BASH_KEYWORD_TABLE));

constexpr uint8_t BASH_BYTE_WORD_END = 1 << 0;       // blanks and the operator characters ; & | < > ( )
constexpr uint8_t BASH_BYTE_WORD_SPECIAL = 1 << 1;   // quotes, '$', '`' and '\\': they continue a word
constexpr uint8_t BASH_BYTE_NAME = 1 << 2;           // ASCII letters, digits and '_'
constexpr uint8_t BASH_BYTE_FUNCTION_NAME = 1 << 3;  // name bytes and - . :

constexpr CharacterTable bash_byte_table_make() {
    CharacterTable table = {};
    for (uint32_t byte = 0; byte < 256; byte += 1) {
        uint8_t flags = 0;
        bool is_name =
            (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || (byte >= '0' && byte <= '9') || byte == '_';
        if (byte == ' ' || byte == '\t' || byte == '\v' || byte == '\f' || byte == ';' || byte == '&' || byte == '|' ||
            byte == '<' || byte == '>' || byte == '(' || byte == ')') {
            flags |= BASH_BYTE_WORD_END;
        }
        if (byte == '\'' || byte == '"' || byte == '$' || byte == '`' || byte == '\\') flags |= BASH_BYTE_WORD_SPECIAL;
        if (is_name) flags |= BASH_BYTE_NAME | BASH_BYTE_FUNCTION_NAME;
        if (byte == '-' || byte == '.' || byte == ':') flags |= BASH_BYTE_FUNCTION_NAME;
        table.flags[byte] = flags;
    }
    return table;
}

static constexpr CharacterTable BASH_BYTE_TABLE = bash_byte_table_make();

static bool bash_byte_has(uint8_t byte, uint8_t flags) {
    return (BASH_BYTE_TABLE.flags[byte] & flags) != 0;
}

struct BashHeredoc {
    uint32_t hash;
    uint8_t size;   // of the delimiter, at most BASH_DELIMITER_SIZE_LIMIT, which stands for all longer ones
    bool strips_tabs;
    bool is_raw;
};

struct BashLine {
    uint32_t start_offset;
    uint8_t quote;
    uint8_t heredoc_phase;
    BashHeredoc heredocs[2];
    uint32_t heredoc_count;
    // In a body line: the levels that enclose the here-document. Its text is lexed at this depth
    // and whatever opens inside the line is closed at the line end.
    bool is_body_line;
    uint8_t floor_depth;
    bool is_word_start;       // the next byte begins a word, so a '#' begins a comment
    bool is_command_start;    // the next word is in command position
    bool expects_in;          // behind "for", "select" or "case": the word "in" is a keyword
    bool expects_function_name;
    bool allows_arithmetic_command;   // behind "for": "((" opens arithmetic
    bool has_continuation;    // the line ends with a backslash that joins it to the next
    bool starts_as_argument;
};

enum struct BashText : uint8_t {
    Code,
    DoubleQuote,
    Parameter,
    Arithmetic,
    HeredocBody,
};

static BashText bash_text_kind(const Lexer *lexer, const BashLine *line) {
    if (line->is_body_line && lexer->state.context_depth == line->floor_depth) return BashText::HeredocBody;
    switch (state_top_context(&lexer->state)) {
    case BASH_CONTEXT_DOUBLE_QUOTE: return BashText::DoubleQuote;
    case BASH_CONTEXT_PARAMETER:
    case BASH_CONTEXT_QUOTED_PARAMETER: return BashText::Parameter;
    case BASH_CONTEXT_ARITHMETIC_EXPANSION:
    case BASH_CONTEXT_ARITHMETIC_COMMAND:
    case BASH_CONTEXT_ARITHMETIC_PARENTHESIS: return BashText::Arithmetic;
    default: return BashText::Code;
    }
}

static bool bash_has_free_level(const Lexer *lexer) {
    return lexer->state.context_depth < SYNTAX_CONTEXT_DEPTH_LIMIT;
}

static bool bash_is_inside_backtick(const Lexer *lexer) {
    uint32_t tracked_depth = minimum<uint32_t>(lexer->state.context_depth, SYNTAX_CONTEXT_DEPTH_LIMIT);
    for (uint32_t index = 0; index < tracked_depth; index += 1) {
        if (lexer->state.contexts[index] == BASH_CONTEXT_BACKTICK) return true;
    }
    return false;
}

// The offset behind the character that the backslash at `offset` escapes.
static uint32_t bash_escape_end(const Lexer *lexer, uint32_t offset) {
    uint32_t end_offset = lexer->size - offset >= 2 ? offset + 2 : lexer->size;
    if (end_offset == offset + 2 && lexer->data[offset + 1] >= 0xC0) {
        uint32_t limit_offset = lexer->size - end_offset > 3 ? end_offset + 3 : lexer->size;
        while (end_offset < limit_offset && (lexer->data[end_offset] & 0xC0) == 0x80) end_offset += 1;
    }
    return end_offset;
}

// Lexes the rest of the quote in line->quote, whose opening is [start_offset, lexer->offset).
static void bash_lex_quote(Lexer *lexer, BashLine *line, uint32_t start_offset) {
    const uint8_t *data = lexer->data;
    uint32_t size = lexer->size;
    uint32_t piece_start_offset = start_offset;
    uint32_t offset = lexer->offset;
    uint8_t end_byte = line->quote == BASH_QUOTE_FLAT_DOUBLE ? '"' : '\'';
    while (offset < size) {
        uint8_t byte = data[offset];
        if (byte == end_byte) {
            offset += 1;
            line->quote = BASH_QUOTE_NONE;
            break;
        }
        if (byte != '\\' || line->quote == BASH_QUOTE_SINGLE) {
            offset += 1;
        } else if (line->quote == BASH_QUOTE_ANSI) {
            uint32_t escape_end_offset = lexer_scan_escape(lexer, offset);
            lexer_add_token(lexer, piece_start_offset, offset, TokenKind::String);
            lexer_add_token(lexer, offset, escape_end_offset, TokenKind::StringEscape);
            piece_start_offset = escape_end_offset;
            offset = escape_end_offset;
        } else {
            offset = bash_escape_end(lexer, offset);
        }
    }
    lexer_add_token(lexer, piece_start_offset, offset, TokenKind::String);
    lexer->offset = offset;
}

static void bash_lex_double_quote(Lexer *lexer, BashLine *line, uint32_t start_offset);
static void bash_lex_parameter(Lexer *lexer, BashLine *line, uint32_t start_offset);

// lexer->offset is at a '"' outside double quotes.
static void bash_open_double_quote(Lexer *lexer, BashLine *line) {
    uint32_t start_offset = lexer->offset;
    lexer->offset = start_offset + 1;
    if (bash_has_free_level(lexer)) {
        state_push_context(&lexer->state, BASH_CONTEXT_DOUBLE_QUOTE);
        bash_lex_double_quote(lexer, line, start_offset);
    } else {
        line->quote = BASH_QUOTE_FLAT_DOUBLE;
        bash_lex_quote(lexer, line, start_offset);
    }
}

// lexer->offset is at a '`'. `may_close` says whether it can be the end of a substitution.
static void bash_lex_backtick(Lexer *lexer, BashLine *line, bool may_close) {
    uint32_t offset = lexer->offset;
    lexer->offset = offset + 1;
    if (may_close && state_top_context(&lexer->state) == BASH_CONTEXT_BACKTICK) {
        state_pop_context(&lexer->state);
        lexer_add_token(lexer, offset, offset + 1, TokenKind::StringEscape);
        line->is_word_start = false;
        return;
    }
    if (bash_has_free_level(lexer)) {
        state_push_context(&lexer->state, BASH_CONTEXT_BACKTICK);
        lexer_add_token(lexer, offset, offset + 1, TokenKind::StringEscape);
        line->is_word_start = true;
        line->is_command_start = true;
        return;
    }
    // Not tracked: the substitution is skipped up to its end on this line.
    uint32_t end_offset = offset + 1;
    while (end_offset < lexer->size && lexer->data[end_offset] != '`') {
        end_offset = lexer->data[end_offset] == '\\' ? bash_escape_end(lexer, end_offset) : end_offset + 1;
    }
    lexer->offset = end_offset < lexer->size ? end_offset + 1 : end_offset;
}

// lexer->offset is at a '$'. `is_quoted`: inside double quotes or a here-document, where a quote
// character behind the '$' does not open a string. `plain_kind` is what a '$' that starts nothing
// is: a piece of the text around it.
static void bash_lex_dollar(Lexer *lexer, BashLine *line, bool is_quoted, TokenKind plain_kind) {
    const uint8_t *data = lexer->data;
    uint32_t offset = lexer->offset;
    uint8_t next = lexer_byte_at(lexer, offset + 1);
    line->is_word_start = false;
    if (next == '(' && lexer_byte_at(lexer, offset + 2) == '(') {
        lexer_add_token(lexer, offset, offset + 3, TokenKind::StringEscape);
        lexer->offset = offset + 3;
        if (bash_has_free_level(lexer)) {
            state_push_context(&lexer->state, BASH_CONTEXT_ARITHMETIC_EXPANSION);
        } else {
            state_push_context(&lexer->state, BASH_CONTEXT_COMMAND_SUBSTITUTION);
            state_push_context(&lexer->state, BASH_CONTEXT_PARENTHESIS);
        }
    } else if (next == '(') {
        lexer_add_token(lexer, offset, offset + 2, TokenKind::StringEscape);
        lexer->offset = offset + 2;
        state_push_context(&lexer->state, BASH_CONTEXT_COMMAND_SUBSTITUTION);
        line->is_word_start = true;
        line->is_command_start = true;
    } else if (next == '{') {
        lexer->offset = offset + 2;
        if (bash_has_free_level(lexer)) {
            state_push_context(&lexer->state, is_quoted ? BASH_CONTEXT_QUOTED_PARAMETER : BASH_CONTEXT_PARAMETER);
            bash_lex_parameter(lexer, line, offset);
        } else {
            uint32_t end_offset = offset + 2;
            while (end_offset < lexer->size && data[end_offset] != '}') end_offset += 1;
            if (end_offset < lexer->size) end_offset += 1;
            lexer_add_token(lexer, offset, end_offset, TokenKind::Variable);
            lexer->offset = end_offset;
        }
    } else if (next == '\'' && !is_quoted) {
        line->quote = BASH_QUOTE_ANSI;
        lexer->offset = offset + 2;
        bash_lex_quote(lexer, line, offset);
    } else if (bash_byte_has(next, BASH_BYTE_NAME) && !(next >= '0' && next <= '9')) {
        uint32_t end_offset = offset + 2;
        while (end_offset < lexer->size && bash_byte_has(data[end_offset], BASH_BYTE_NAME)) end_offset += 1;
        lexer_add_token(lexer, offset, end_offset, TokenKind::Variable);
        lexer->offset = end_offset;
    } else if ((next >= '0' && next <= '9') || next == '@' || next == '*' || next == '#' || next == '?' || next == '-' ||
               next == '$' || next == '!') {
        lexer_add_token(lexer, offset, offset + 2, TokenKind::Variable);
        lexer->offset = offset + 2;
    } else {
        lexer_add_token(lexer, offset, offset + 1, plain_kind);
        lexer->offset = offset + 1;
    }
}

// Lexes the text of a double-quoted string whose opening is [start_offset, lexer->offset), until
// it closes or something opens inside it.
static void bash_lex_double_quote(Lexer *lexer, BashLine *line, uint32_t start_offset) {
    const uint8_t *data = lexer->data;
    uint32_t size = lexer->size;
    uint32_t piece_start_offset = start_offset;
    uint32_t offset = lexer->offset;
    while (offset < size) {
        uint8_t byte = data[offset];
        if (byte == '"') {
            offset += 1;
            state_pop_context(&lexer->state);
            line->is_word_start = false;
            break;
        }
        if (byte == '$' || byte == '`') {
            lexer_add_token(lexer, piece_start_offset, offset, TokenKind::String);
            lexer->offset = offset;
            if (byte == '$') {
                bash_lex_dollar(lexer, line, true, TokenKind::String);
            } else {
                bash_lex_backtick(lexer, line, false);
            }
            return;
        }
        if (byte == '\\') {
            uint8_t next = lexer_byte_at(lexer, offset + 1);
            if (offset + 1 == size || next == '$' || next == '`' || next == '"' || next == '\\') {
                uint32_t escape_end_offset = offset + 1 == size ? size : offset + 2;
                lexer_add_token(lexer, piece_start_offset, offset, TokenKind::String);
                lexer_add_token(lexer, offset, escape_end_offset, TokenKind::StringEscape);
                piece_start_offset = escape_end_offset;
                offset = escape_end_offset;
                continue;
            }
        }
        offset += 1;
    }
    lexer_add_token(lexer, piece_start_offset, offset, TokenKind::String);
    lexer->offset = offset;
}

// Lexes the text of a parameter expansion whose opening is [start_offset, lexer->offset), until it
// closes or something opens inside it.
static void bash_lex_parameter(Lexer *lexer, BashLine *line, uint32_t start_offset) {
    const uint8_t *data = lexer->data;
    uint32_t size = lexer->size;
    uint32_t offset = lexer->offset;
    bool is_quoted = state_top_context(&lexer->state) == BASH_CONTEXT_QUOTED_PARAMETER;
    while (offset < size) {
        uint8_t byte = data[offset];
        if (byte == '}') {
            offset += 1;
            state_pop_context(&lexer->state);
            line->is_word_start = false;
            break;
        }
        if (byte == '$' || byte == '`' || byte == '"' || (byte == '\'' && !is_quoted)) {
            lexer_add_token(lexer, start_offset, offset, TokenKind::Variable);
            lexer->offset = offset;
            if (byte == '$') {
                bash_lex_dollar(lexer, line, is_quoted, TokenKind::Variable);
            } else if (byte == '`') {
                bash_lex_backtick(lexer, line, false);
            } else if (byte == '"') {
                bash_open_double_quote(lexer, line);
            } else {
                line->quote = BASH_QUOTE_SINGLE;
                lexer->offset = offset + 1;
                bash_lex_quote(lexer, line, offset);
            }
            return;
        }
        offset = byte == '\\' ? bash_escape_end(lexer, offset) : offset + 1;
    }
    lexer_add_token(lexer, start_offset, offset, TokenKind::Variable);
    lexer->offset = offset;
}

// Lexes the text of a here-document body line until something opens inside it.
static void bash_lex_heredoc_body(Lexer *lexer, BashLine *line) {
    const uint8_t *data = lexer->data;
    uint32_t size = lexer->size;
    uint32_t piece_start_offset = lexer->offset;
    uint32_t offset = lexer->offset;
    if (line->heredocs[0].is_raw) offset = size;
    while (offset < size) {
        uint8_t byte = data[offset];
        if (byte == '$' || byte == '`') {
            lexer_add_token(lexer, piece_start_offset, offset, TokenKind::String);
            lexer->offset = offset;
            if (byte == '$') {
                bash_lex_dollar(lexer, line, true, TokenKind::String);
            } else {
                bash_lex_backtick(lexer, line, false);
            }
            return;
        }
        if (byte == '\\') {
            uint8_t next = lexer_byte_at(lexer, offset + 1);
            if (offset + 1 == size || next == '$' || next == '`' || next == '\\') {
                uint32_t escape_end_offset = offset + 1 == size ? size : offset + 2;
                lexer_add_token(lexer, piece_start_offset, offset, TokenKind::String);
                lexer_add_token(lexer, offset, escape_end_offset, TokenKind::StringEscape);
                piece_start_offset = escape_end_offset;
                offset = escape_end_offset;
                continue;
            }
        }
        offset += 1;
    }
    lexer_add_token(lexer, piece_start_offset, offset, TokenKind::String);
    lexer->offset = offset;
}

// lexer->offset is at "<<" that is not "<<<". Reads the delimiter word with its quoting removed,
// which is how the body's last line spells it.
static void bash_lex_heredoc_start(Lexer *lexer, BashLine *line) {
    const uint8_t *data = lexer->data;
    uint32_t size = lexer->size;
    uint32_t operator_end_offset = lexer->offset + 2;
    bool strips_tabs = lexer_byte_at(lexer, operator_end_offset) == '-';
    if (strips_tabs) operator_end_offset += 1;
    lexer_add_token(lexer, lexer->offset, operator_end_offset, TokenKind::Operator);
    lexer->offset = operator_end_offset;

    uint32_t word_start_offset = lexer_skip_characters(lexer, operator_end_offset, CHARACTER_BLANK);
    uint32_t offset = word_start_offset;
    uint32_t hash = DELIMITER_HASH_SEED;
    uint32_t delimiter_size = 0;
    bool is_raw = false;
    uint8_t quote = 0;
    while (offset < size) {
        uint8_t byte = data[offset];
        if (quote == 0) {
            if (bash_byte_has(byte, BASH_BYTE_WORD_END)) break;
            if (byte == '\'' || byte == '"') {
                quote = byte;
                is_raw = true;
                offset += 1;
                continue;
            }
            if (byte == '\\') {
                is_raw = true;
                offset += 1;
                if (offset == size) break;
                byte = data[offset];
            }
        } else if (byte == quote) {
            quote = 0;
            offset += 1;
            continue;
        } else if (quote == '"' && byte == '\\' && offset + 1 < size) {
            uint8_t next = data[offset + 1];
            if (next == '$' || next == '`' || next == '"' || next == '\\') {
                offset += 1;
                byte = next;
            }
        }
        hash = delimiter_hash_add(hash, byte);
        delimiter_size += 1;
        offset += 1;
    }
    if (offset == word_start_offset) return;
    lexer_add_token(lexer, word_start_offset, offset, TokenKind::String);
    lexer->offset = offset;
    // A here-document inside the body of another one has no lines of its own to follow.
    if (line->is_body_line) return;

    BashHeredoc heredoc = {};
    heredoc.hash = hash;
    heredoc.size = (uint8_t)minimum(delimiter_size, BASH_DELIMITER_SIZE_LIMIT);
    heredoc.strips_tabs = strips_tabs;
    heredoc.is_raw = is_raw;
    // A third one on the line takes the place of the second: only two delimiters are remembered.
    uint32_t index = minimum<uint32_t>(line->heredoc_count, 1);
    line->heredocs[index] = heredoc;
    line->heredoc_count = index + 1;
    line->heredoc_phase = BASH_HEREDOC_PENDING;
}

static bool bash_is_heredoc_end(const Lexer *lexer, const BashLine *line) {
    uint32_t offset = lexer->offset;
    if (line->heredocs[0].strips_tabs) {
        while (offset < lexer->size && lexer->data[offset] == '\t') offset += 1;
    }
    uint32_t content_size = lexer->size - offset;
    if (minimum(content_size, BASH_DELIMITER_SIZE_LIMIT) != line->heredocs[0].size) return false;
    return delimiter_hash_bytes(lexer->data + offset, content_size) == line->heredocs[0].hash;
}

// The keyword [start_offset, end_offset) stands in command position.
static void bash_apply_keyword(Lexer *lexer, BashLine *line, uint32_t start_offset, uint32_t end_offset) {
    SyntaxState *state = &lexer->state;
    if (lexer_text_equals(lexer, start_offset, end_offset, "case")) {
        line->expects_in = true;
        // Only where a ')' could close a level does it matter that the ')' of a pattern does not.
        if (state->context_depth > 0 && bash_has_free_level(lexer)) state_push_context(state, BASH_CONTEXT_CASE);
    } else if (lexer_text_equals(lexer, start_offset, end_offset, "esac")) {
        if (state_top_context(state) == BASH_CONTEXT_CASE) state_pop_context(state);
    } else if (lexer_text_equals(lexer, start_offset, end_offset, "for")) {
        line->expects_in = true;
        line->allows_arithmetic_command = true;
    } else if (lexer_text_equals(lexer, start_offset, end_offset, "select")) {
        line->expects_in = true;
    } else if (lexer_text_equals(lexer, start_offset, end_offset, "function")) {
        line->expects_function_name = true;
    } else if (lexer_text_equals(lexer, start_offset, end_offset, "if") ||
               lexer_text_equals(lexer, start_offset, end_offset, "then") ||
               lexer_text_equals(lexer, start_offset, end_offset, "else") ||
               lexer_text_equals(lexer, start_offset, end_offset, "elif") ||
               lexer_text_equals(lexer, start_offset, end_offset, "do") ||
               lexer_text_equals(lexer, start_offset, end_offset, "while") ||
               lexer_text_equals(lexer, start_offset, end_offset, "until") ||
               lexer_text_equals(lexer, start_offset, end_offset, "time")) {
        line->is_command_start = true;
    }
}

// lexer->offset is at a byte of a word that is neither special nor ends the word.
static void bash_lex_word(Lexer *lexer, BashLine *line, bool is_word_start, bool is_command_start) {
    const uint8_t *data = lexer->data;
    uint32_t size = lexer->size;
    uint32_t start_offset = lexer->offset;
    uint32_t end_offset = start_offset + 1;
    while (end_offset < size && !bash_byte_has(data[end_offset], BASH_BYTE_WORD_END | BASH_BYTE_WORD_SPECIAL))
        end_offset += 1;
    lexer->offset = end_offset;
    line->is_command_start = false;
    line->allows_arithmetic_command = false;
    if (!is_word_start) return;

    uint32_t name_end_offset = start_offset;
    while (name_end_offset < end_offset && bash_byte_has(data[name_end_offset], BASH_BYTE_NAME)) name_end_offset += 1;
    bool starts_with_digit = data[start_offset] >= '0' && data[start_offset] <= '9';
    if (name_end_offset > start_offset && name_end_offset < end_offset && !starts_with_digit) {
        uint32_t operator_end_offset = data[name_end_offset] == '+' ? name_end_offset + 1 : name_end_offset;
        if (operator_end_offset < end_offset && data[operator_end_offset] == '=') {
            lexer_add_token(lexer, start_offset, name_end_offset, TokenKind::Variable);
            lexer_add_token(lexer, name_end_offset, operator_end_offset + 1, TokenKind::Operator);
            // Assignments stand in front of the command they apply to.
            line->is_command_start = is_command_start;
            return;
        }
    }

    bool is_whole_word = end_offset == size || bash_byte_has(data[end_offset], BASH_BYTE_WORD_END);
    if (!is_whole_word) return;
    if (line->expects_function_name) {
        line->expects_function_name = false;
        lexer_add_token(lexer, start_offset, end_offset, TokenKind::Function);
        return;
    }
    if (line->expects_in && lexer_text_equals(lexer, start_offset, end_offset, "in")) {
        line->expects_in = false;
        lexer_add_token(lexer, start_offset, end_offset, TokenKind::Keyword);
        return;
    }
    if (is_command_start) {
        if (keyword_table_find(&BASH_KEYWORD_TABLE, data + start_offset, end_offset - start_offset) == TokenKind::Keyword) {
            lexer_add_token(lexer, start_offset, end_offset, TokenKind::Keyword);
            bash_apply_keyword(lexer, line, start_offset, end_offset);
            return;
        }
        if (lexer_text_equals(lexer, start_offset, end_offset, "!")) {
            line->is_command_start = true;
            return;
        }
        bool is_function_name = name_end_offset > start_offset || bash_byte_has(data[start_offset], BASH_BYTE_FUNCTION_NAME);
        for (uint32_t offset = name_end_offset; offset < end_offset && is_function_name; offset += 1) {
            is_function_name = bash_byte_has(data[offset], BASH_BYTE_FUNCTION_NAME);
        }
        // "name()" and "name ()".
        uint32_t parenthesis_offset = lexer_byte_at(lexer, end_offset) == ' ' ? end_offset + 1 : end_offset;
        if (is_function_name && lexer_byte_at(lexer, parenthesis_offset) == '(' &&
            lexer_byte_at(lexer, parenthesis_offset + 1) == ')') {
            lexer_add_token(lexer, start_offset, end_offset, TokenKind::Function);
            return;
        }
    }
    if (name_end_offset == end_offset && lexer_wants_tokens(lexer)) {
        bool is_number = true;
        for (uint32_t offset = start_offset; offset < end_offset && is_number; offset += 1) {
            is_number = data[offset] >= '0' && data[offset] <= '9';
        }
        if (is_number) lexer_add_token(lexer, start_offset, end_offset, TokenKind::Number);
    }
}

// Lexes one token of code. lexer->offset is inside the line.
static void bash_lex_code(Lexer *lexer, BashLine *line) {
    const uint8_t *data = lexer->data;
    SyntaxState *state = &lexer->state;
    uint32_t size = lexer->size;
    uint32_t offset = lexer->offset;
    uint8_t byte = data[offset];
    uint8_t next = lexer_byte_at(lexer, offset + 1);
    if (character_has(byte, CHARACTER_BLANK)) {
        lexer->offset = lexer_skip_characters(lexer, offset, CHARACTER_BLANK);
        line->is_word_start = true;
        return;
    }
    bool is_word_start = line->is_word_start;
    bool is_command_start = line->is_command_start;
    if (byte == '#' && is_word_start) {
        uint32_t end_offset = size;
        // The shell cuts a backtick substitution out of the line before it looks for comments.
        if (bash_is_inside_backtick(lexer)) {
            const void *match = memchr(data + offset, '`', size - offset);
            if (match != nullptr) end_offset = (uint32_t)((const uint8_t *)match - data);
        }
        lexer_add_token(lexer, offset, end_offset, TokenKind::Comment);
        lexer->offset = end_offset;
        return;
    }
    line->is_word_start = false;
    switch (byte) {
    case '\\': {
        uint32_t end_offset = bash_escape_end(lexer, offset);
        lexer_add_token(lexer, offset, end_offset, TokenKind::StringEscape);
        lexer->offset = end_offset;
        if (offset + 1 == size) {
            // The backslash and the line end vanish: the next line goes on where this one stands.
            line->has_continuation = true;
            line->is_word_start = is_word_start;
        } else {
            line->is_command_start = false;
        }
        break;
    }
    case '\'':
        line->quote = BASH_QUOTE_SINGLE;
        line->is_command_start = false;
        lexer->offset = offset + 1;
        bash_lex_quote(lexer, line, offset);
        break;
    case '"':
        line->is_command_start = false;
        bash_open_double_quote(lexer, line);
        break;
    case '$':
        line->is_command_start = false;
        bash_lex_dollar(lexer, line, false, TokenKind::Text);
        break;
    case '`':
        line->is_command_start = false;
        bash_lex_backtick(lexer, line, true);
        break;
    case '(':
        if (next == '(' && (is_command_start || line->allows_arithmetic_command) && bash_has_free_level(lexer)) {
            state_push_context(state, BASH_CONTEXT_ARITHMETIC_COMMAND);
            lexer_add_token(lexer, offset, offset + 2, TokenKind::Operator);
            lexer->offset = offset + 2;
        } else {
            if (state->context_depth > 0) state_push_context(state, BASH_CONTEXT_PARENTHESIS);
            lexer->offset = offset + 1;
            line->is_word_start = true;
            line->is_command_start = true;
        }
        line->allows_arithmetic_command = false;
        break;
    case ')': {
        uint8_t context = state_top_context(state);
        bool closes_substitution = context == BASH_CONTEXT_COMMAND_SUBSTITUTION;
        if (closes_substitution) lexer_add_token(lexer, offset, offset + 1, TokenKind::StringEscape);
        if (closes_substitution || context == BASH_CONTEXT_PARENTHESIS || context == CONTEXT_UNTRACKED)
            state_pop_context(state);
        lexer->offset = offset + 1;
        line->is_word_start = !closes_substitution;
        line->is_command_start = !closes_substitution;
        break;
    }
    case ';':
    case '&':
    case '|': {
        uint32_t end_offset = offset + 1;
        while (end_offset < size && (data[end_offset] == ';' || data[end_offset] == '&' || data[end_offset] == '|'))
            end_offset += 1;
        lexer_add_token(lexer, offset, end_offset, TokenKind::Operator);
        lexer->offset = end_offset;
        line->is_word_start = true;
        line->is_command_start = true;
        line->expects_in = false;
        line->expects_function_name = false;
        line->allows_arithmetic_command = false;
        break;
    }
    case '<':
        if (next == '<' && lexer_byte_at(lexer, offset + 2) == '<') {
            lexer_add_token(lexer, offset, offset + 3, TokenKind::Operator);
            lexer->offset = offset + 3;
        } else if (next == '<') {
            bash_lex_heredoc_start(lexer, line);
        } else {
            uint32_t end_offset = offset + 1;
            while (end_offset < size && (data[end_offset] == '<' || data[end_offset] == '>' || data[end_offset] == '&'))
                end_offset += 1;
            lexer_add_token(lexer, offset, end_offset, TokenKind::Operator);
            lexer->offset = end_offset;
        }
        line->is_word_start = true;
        break;
    case '>': {
        uint32_t end_offset = offset + 1;
        while (end_offset < size && (data[end_offset] == '>' || data[end_offset] == '&' || data[end_offset] == '|'))
            end_offset += 1;
        lexer_add_token(lexer, offset, end_offset, TokenKind::Operator);
        lexer->offset = end_offset;
        line->is_word_start = true;
        line->is_command_start = false;
        break;
    }
    default:
        if (byte == '{' && is_command_start && (offset + 1 == size || character_has(next, CHARACTER_BLANK))) {
            lexer->offset = offset + 1;
            line->is_word_start = true;
        } else {
            bash_lex_word(lexer, line, is_word_start, is_command_start);
        }
        break;
    }
}

// Lexes one token inside "$((" or "((". lexer->offset is inside the line.
static void bash_lex_arithmetic(Lexer *lexer, BashLine *line) {
    const uint8_t *data = lexer->data;
    SyntaxState *state = &lexer->state;
    uint32_t offset = lexer->offset;
    uint8_t byte = data[offset];
    if (character_has(byte, CHARACTER_BLANK)) {
        lexer->offset = lexer_skip_characters(lexer, offset, CHARACTER_BLANK);
    } else if (byte == '$') {
        bash_lex_dollar(lexer, line, false, TokenKind::Text);
    } else if (byte == '`') {
        bash_lex_backtick(lexer, line, false);
    } else if (byte == '"') {
        bash_open_double_quote(lexer, line);
    } else if (byte == '\'') {
        line->quote = BASH_QUOTE_SINGLE;
        lexer->offset = offset + 1;
        bash_lex_quote(lexer, line, offset);
    } else if (byte == '\\') {
        lexer->offset = bash_escape_end(lexer, offset);
    } else if (byte == '(') {
        state_push_context(state, BASH_CONTEXT_ARITHMETIC_PARENTHESIS);
        lexer->offset = offset + 1;
    } else if (byte == ')') {
        uint8_t context = state_top_context(state);
        bool is_expansion = context == BASH_CONTEXT_ARITHMETIC_EXPANSION;
        if (context == BASH_CONTEXT_ARITHMETIC_PARENTHESIS) {
            state_pop_context(state);
            lexer->offset = offset + 1;
        } else if (lexer_byte_at(lexer, offset + 1) == ')') {
            state_pop_context(state);
            lexer_add_token(lexer, offset, offset + 2, is_expansion ? TokenKind::StringEscape : TokenKind::Operator);
            lexer->offset = offset + 2;
            line->is_word_start = false;
            line->is_command_start = false;
        } else {
            // One ')' alone: the two that opened were a substitution or subshell around a subshell.
            state_set_top_context(state, is_expansion ? BASH_CONTEXT_COMMAND_SUBSTITUTION : BASH_CONTEXT_PARENTHESIS);
            lexer->offset = offset + 1;
            line->is_word_start = true;
            line->is_command_start = true;
        }
    } else if (character_has(byte, CHARACTER_DIGIT)) {
        lexer->offset = lexer_scan_number(lexer, offset, '#');
        lexer_add_token(lexer, offset, lexer->offset, TokenKind::Number);
    } else if (character_has(byte, CHARACTER_IDENTIFIER_START)) {
        lexer->offset = lexer_skip_characters(lexer, offset, CHARACTER_IDENTIFIER);
    } else if (character_has(byte, CHARACTER_OPERATOR) || byte == ',') {
        uint32_t end_offset = offset + 1;
        while (end_offset < lexer->size && (character_has(data[end_offset], CHARACTER_OPERATOR) || data[end_offset] == ','))
            end_offset += 1;
        lexer_add_token(lexer, offset, end_offset, TokenKind::Operator);
        lexer->offset = end_offset;
    } else {
        lexer->offset = offset + 1;
    }
}

static void bash_load_line(Lexer *lexer, BashLine *line) {
    SyntaxState *state = &lexer->state;
    uint8_t mode = state->mode;
    line->start_offset = lexer->offset;
    line->quote = mode & BASH_QUOTE_MASK;
    line->starts_as_argument = (mode & BASH_MODE_IS_ARGUMENT) != 0;
    line->heredoc_phase = (mode >> BASH_HEREDOC_SHIFT) & BASH_HEREDOC_MASK;
    if (line->heredoc_phase > BASH_HEREDOC_BODY) line->heredoc_phase = BASH_HEREDOC_NONE;
    if (line->heredoc_phase != BASH_HEREDOC_NONE) {
        line->heredocs[0].hash = state->delimiter_hash;
        line->heredocs[0].size = state->delimiter_size;
        line->heredocs[0].strips_tabs = (mode & BASH_MODE_STRIPS_TABS) != 0;
        line->heredocs[0].is_raw = (mode & BASH_MODE_IS_RAW) != 0;
        line->heredoc_count = 1;
        if ((mode & BASH_MODE_HAS_SECOND) != 0 && state->context_depth <= BASH_SECOND_HEREDOC_INDEX) {
            const uint8_t *second = state->contexts + BASH_SECOND_HEREDOC_INDEX;
            memcpy(&line->heredocs[1].hash, second + 2, sizeof(uint32_t));
            line->heredocs[1].size = second[1];
            line->heredocs[1].strips_tabs = (second[0] & BASH_SECOND_STRIPS_TABS) != 0;
            line->heredocs[1].is_raw = (second[0] & BASH_SECOND_IS_RAW) != 0;
            line->heredoc_count = 2;
        }
    }
    for (uint32_t index = 0; index < SYNTAX_CONTEXT_DEPTH_LIMIT; index += 1) {
        if (index >= state->context_depth) {
            state->contexts[index] = 0;
        } else if (state->contexts[index] == 0 || state->contexts[index] > BASH_CONTEXT_LAST) {
            state->contexts[index] = BASH_CONTEXT_PARENTHESIS;
        }
    }
    state->mode = 0;
    state->delimiter_size = 0;
    state->padding = 0;
    state->delimiter_hash = 0;
}

static void bash_store_line(Lexer *lexer, BashLine *line) {
    SyntaxState *state = &lexer->state;
    if (line->heredoc_phase == BASH_HEREDOC_NONE) line->heredoc_count = 0;
    // No room behind the levels: the first body is then lexed as part of the second.
    if (line->heredoc_count == 2 && state->context_depth > BASH_SECOND_HEREDOC_INDEX) {
        line->heredocs[0] = line->heredocs[1];
        line->heredoc_count = 1;
    }
    uint8_t mode = (uint8_t)(line->quote | (line->heredoc_phase << BASH_HEREDOC_SHIFT));
    if (line->has_continuation && !line->is_command_start && !line->is_body_line) mode |= BASH_MODE_IS_ARGUMENT;
    if (line->heredoc_count >= 1) {
        state->delimiter_size = line->heredocs[0].size;
        state->delimiter_hash = line->heredocs[0].hash;
        if (line->heredocs[0].strips_tabs) mode |= BASH_MODE_STRIPS_TABS;
        if (line->heredocs[0].is_raw) mode |= BASH_MODE_IS_RAW;
    }
    if (line->heredoc_count == 2) {
        uint8_t *second = state->contexts + BASH_SECOND_HEREDOC_INDEX;
        second[0] = (uint8_t)((line->heredocs[1].strips_tabs ? BASH_SECOND_STRIPS_TABS : 0) |
                              (line->heredocs[1].is_raw ? BASH_SECOND_IS_RAW : 0));
        second[1] = line->heredocs[1].size;
        memcpy(second + 2, &line->heredocs[1].hash, sizeof(uint32_t));
        mode |= BASH_MODE_HAS_SECOND;
    }
    state->mode = mode;
}

void bash_lex_line(Lexer *lexer) {
    SyntaxState *state = &lexer->state;
    BashLine line = {};
    bash_load_line(lexer, &line);

    if (line.heredoc_phase == BASH_HEREDOC_BODY) {
        line.quote = BASH_QUOTE_NONE;
        if (bash_is_heredoc_end(lexer, &line)) {
            lexer_add_token(lexer, lexer->offset, lexer->size, TokenKind::String);
            lexer->offset = lexer->size;
            line.heredocs[0] = line.heredocs[1];
            line.heredoc_count -= 1;
            if (line.heredoc_count == 0) line.heredoc_phase = BASH_HEREDOC_NONE;
            bash_store_line(lexer, &line);
            return;
        }
        line.is_body_line = true;
        line.floor_depth = state->context_depth;
    }

    line.is_word_start = true;
    line.is_command_start =
        line.quote == BASH_QUOTE_NONE && bash_text_kind(lexer, &line) == BashText::Code && !line.starts_as_argument;
    if (line.quote != BASH_QUOTE_NONE) bash_lex_quote(lexer, &line, lexer->offset);
    while (lexer->offset < lexer->size) {
        switch (bash_text_kind(lexer, &line)) {
        case BashText::Code: bash_lex_code(lexer, &line); break;
        case BashText::DoubleQuote: bash_lex_double_quote(lexer, &line, lexer->offset); break;
        case BashText::Parameter: bash_lex_parameter(lexer, &line, lexer->offset); break;
        case BashText::Arithmetic: bash_lex_arithmetic(lexer, &line); break;
        case BashText::HeredocBody: bash_lex_heredoc_body(lexer, &line); break;
        }
    }

    if (line.is_body_line) {
        while (state->context_depth > line.floor_depth) state_pop_context(state);
        line.quote = BASH_QUOTE_NONE;
    } else if (line.heredoc_phase == BASH_HEREDOC_PENDING && line.quote == BASH_QUOTE_NONE && !line.has_continuation &&
               bash_text_kind(lexer, &line) == BashText::Code) {
        // The line end is one the shell sees as such, so the body starts behind it.
        line.heredoc_phase = BASH_HEREDOC_BODY;
    }
    bash_store_line(lexer, &line);
}
