#pragma once

#include "syntax/syntax.h"

// Private to src/syntax: what the lexers share. The contract of the module is syntax.h.

// One line (or the part of it between two line ends the language sees inside it) being lexed.
// `data` is the whole line the caller passed, so token offsets need no translation; the lexer reads
// bytes [offset, size) only.
struct Lexer {
    const uint8_t *data;
    uint32_t size;
    uint32_t offset;
    Token *tokens;
    uint32_t token_capacity;
    uint32_t token_count;
    SyntaxState state;
};

// The lexers below take the lexer positioned at the start of a line and leave lexer->state as the
// state for the start of the next line. Whether tokens are stored never decides anything but the
// tokens themselves, which is what keeps the state independent of the token output.
void cpp_lex_line(Lexer *lexer);
void python_lex_line(Lexer *lexer);
void bash_lex_line(Lexer *lexer);
void go_lex_line(Lexer *lexer);
void javascript_lex_line(Lexer *lexer, bool is_typescript);

inline void lexer_add_token(Lexer *lexer, uint32_t start_offset, uint32_t end_offset, TokenKind kind) {
    if (kind == TokenKind::Text || start_offset >= end_offset || lexer->token_count >= lexer->token_capacity) return;
    Token *token = &lexer->tokens[lexer->token_count];
    token->start_offset = start_offset;
    token->end_offset = end_offset;
    token->kind = kind;
    lexer->token_count += 1;
}

// The byte at `offset`, or 0 behind the end of the line. A caller that must tell a NUL byte from
// the end compares the offset with lexer->size itself.
inline uint8_t lexer_byte_at(const Lexer *lexer, uint32_t offset) {
    return offset < lexer->size ? lexer->data[offset] : (uint8_t)0;
}

constexpr uint8_t CHARACTER_IDENTIFIER_START = 1 << 0;   // ASCII letters, '_' and every byte from 0x80
constexpr uint8_t CHARACTER_DIGIT = 1 << 1;
constexpr uint8_t CHARACTER_HEXADECIMAL_DIGIT = 1 << 2;
constexpr uint8_t CHARACTER_BLANK = 1 << 3;              // space, tab, vertical tab, form feed
constexpr uint8_t CHARACTER_OPERATOR = 1 << 4;           // + - * / % = & | ^ ! < > ~ ? :
constexpr uint8_t CHARACTER_IDENTIFIER = CHARACTER_IDENTIFIER_START | CHARACTER_DIGIT;

struct CharacterTable {
    uint8_t flags[256];
};

constexpr CharacterTable character_table_make() {
    CharacterTable table = {};
    for (uint32_t byte = 0; byte < 256; byte += 1) {
        uint8_t flags = 0;
        bool is_lower = byte >= 'a' && byte <= 'z';
        bool is_upper = byte >= 'A' && byte <= 'Z';
        bool is_digit = byte >= '0' && byte <= '9';
        if (is_lower || is_upper || byte == '_' || byte >= 0x80) flags |= CHARACTER_IDENTIFIER_START;
        if (is_digit) flags |= CHARACTER_DIGIT | CHARACTER_HEXADECIMAL_DIGIT;
        if ((byte >= 'a' && byte <= 'f') || (byte >= 'A' && byte <= 'F')) flags |= CHARACTER_HEXADECIMAL_DIGIT;
        if (byte == ' ' || byte == '\t' || byte == '\v' || byte == '\f') flags |= CHARACTER_BLANK;
        const char operators[] = "+-*/%=&|^!<>~?:";
        for (uint32_t index = 0; operators[index] != 0; index += 1) {
            if (byte == (uint8_t)operators[index]) flags |= CHARACTER_OPERATOR;
        }
        table.flags[byte] = flags;
    }
    return table;
}

inline constexpr CharacterTable CHARACTER_TABLE = character_table_make();

inline bool character_has(uint8_t byte, uint8_t flags) {
    return (CHARACTER_TABLE.flags[byte] & flags) != 0;
}

// Advances over the bytes that have one of `flags` and returns the offset behind them.
inline uint32_t lexer_skip_characters(const Lexer *lexer, uint32_t offset, uint8_t flags) {
    while (offset < lexer->size && character_has(lexer->data[offset], flags)) offset += 1;
    return offset;
}

// The end of the number that starts at `offset` with a digit, or with '.' and a digit: digits,
// letters and '_' with at most one '.', a sign directly after the exponent letter ('e' in a decimal
// number, 'p' in a hexadecimal one), and `separator` (0 for none) between two such characters.
// Deliberately wider than any one language: a malformed number is still one token.
uint32_t lexer_scan_number(const Lexer *lexer, uint32_t offset, uint8_t separator);

// The start of a backslash escape is at `offset`; returns the offset behind it. Knows the escapes
// with a fixed shape (\x41, \u00e9, \u{1F600}, \U0001F600, \101) and takes one character otherwise.
// A backslash that is the last byte of the line is an escape of one byte.
uint32_t lexer_scan_escape(const Lexer *lexer, uint32_t offset);

enum struct QuotedEnd : uint8_t {
    Closed,      // the closing quote was found
    LineEnd,     // the line ended first
    Continued,   // the line ended first and its last byte is a backslash that escapes the line end
};

// Lexes the rest of a quoted string whose opening is [start_offset, lexer->offset): String tokens,
// and with `has_escapes` a StringEscape token for every backslash escape. Without `has_escapes` a
// backslash still keeps the character behind it from closing the string. Leaves lexer->offset
// behind the closing quote or at the end of the line.
QuotedEnd lexer_lex_quoted(Lexer *lexer, uint32_t start_offset, uint8_t quote, bool has_escapes);

// True while a token would still be stored, so that work which only decides the kind of a token
// can be left out.
inline bool lexer_wants_tokens(const Lexer *lexer) {
    return lexer->token_count < lexer->token_capacity;
}

// How raw string and here-document delimiters are remembered: FNV-1a over their bytes.
constexpr uint32_t DELIMITER_HASH_SEED = 2166136261u;

inline uint32_t delimiter_hash_add(uint32_t hash, uint8_t byte) {
    return (hash ^ byte) * 16777619u;
}

inline uint32_t delimiter_hash_bytes(const uint8_t *data, uint32_t size) {
    uint32_t hash = DELIMITER_HASH_SEED;
    for (uint32_t index = 0; index < size; index += 1) hash = delimiter_hash_add(hash, data[index]);
    return hash;
}

// The stack of enclosing constructs in a SyntaxState. context_depth counts every open level up to
// SYNTAX_CONTEXT_COUNT_LIMIT; only the outermost SYNTAX_CONTEXT_DEPTH_LIMIT have an entry.
constexpr uint8_t CONTEXT_NONE = 0;        // no level is open
constexpr uint8_t CONTEXT_UNTRACKED = 255; // the innermost level is counted but has no entry

inline uint8_t state_top_context(const SyntaxState *state) {
    if (state->context_depth == 0) return CONTEXT_NONE;
    if (state->context_depth > SYNTAX_CONTEXT_DEPTH_LIMIT) return CONTEXT_UNTRACKED;
    return state->contexts[state->context_depth - 1];
}

inline void state_push_context(SyntaxState *state, uint8_t context) {
    if (state->context_depth < SYNTAX_CONTEXT_DEPTH_LIMIT) state->contexts[state->context_depth] = context;
    if (state->context_depth < SYNTAX_CONTEXT_COUNT_LIMIT) state->context_depth += 1;
}

inline void state_pop_context(SyntaxState *state) {
    if (state->context_depth == 0) return;
    state->context_depth -= 1;
    if (state->context_depth < SYNTAX_CONTEXT_DEPTH_LIMIT) state->contexts[state->context_depth] = 0;
}

inline void state_set_top_context(SyntaxState *state, uint8_t context) {
    if (state->context_depth >= 1 && state->context_depth <= SYNTAX_CONTEXT_DEPTH_LIMIT) {
        state->contexts[state->context_depth - 1] = context;
    }
}

constexpr uint32_t KEYWORD_SIZE_LIMIT = 16;

struct Keyword {
    const char *text;
    TokenKind kind;
};

// The words of a language grouped by size, each zero-padded to KEYWORD_SIZE_LIMIT bytes, built at
// compile time. A lookup compares the identifier with the few words of its own size.
template <uint32_t COUNT> struct KeywordTable {
    uint8_t words[COUNT][KEYWORD_SIZE_LIMIT];
    TokenKind kinds[COUNT];
    uint16_t size_starts[KEYWORD_SIZE_LIMIT + 2];   // words of size s are [size_starts[s], size_starts[s + 1])
};

template <uint32_t COUNT> constexpr KeywordTable<COUNT> keyword_table_make(const Keyword (&keywords)[COUNT]) {
    KeywordTable<COUNT> table = {};
    uint32_t next_index = 0;
    for (uint32_t size = 0; size <= KEYWORD_SIZE_LIMIT; size += 1) {
        table.size_starts[size] = (uint16_t)next_index;
        for (uint32_t index = 0; index < COUNT; index += 1) {
            uint32_t text_size = 0;
            while (keywords[index].text[text_size] != 0) text_size += 1;
            if (text_size != size) continue;
            for (uint32_t byte_index = 0; byte_index < size; byte_index += 1) {
                table.words[next_index][byte_index] = (uint8_t)keywords[index].text[byte_index];
            }
            table.kinds[next_index] = keywords[index].kind;
            next_index += 1;
        }
    }
    table.size_starts[KEYWORD_SIZE_LIMIT + 1] = (uint16_t)next_index;
    return table;
}

// True when every word found its place: none is empty or longer than KEYWORD_SIZE_LIMIT.
template <uint32_t COUNT> constexpr bool keyword_table_is_complete(const KeywordTable<COUNT> &table) {
    return table.size_starts[0] == 0 && table.size_starts[1] == 0 && table.size_starts[KEYWORD_SIZE_LIMIT + 1] == COUNT;
}

// The kind of the word `text`, or TokenKind::Text when it is not in the table.
template <uint32_t COUNT>
inline TokenKind keyword_table_find(const KeywordTable<COUNT> *table, const uint8_t *text, uint32_t size) {
    if (size == 0 || size > KEYWORD_SIZE_LIMIT) return TokenKind::Text;
    uint8_t padded[KEYWORD_SIZE_LIMIT] = {};
    memcpy(padded, text, size);
    uint32_t end_index = table->size_starts[size + 1];
    for (uint32_t index = table->size_starts[size]; index < end_index; index += 1) {
        if (memcmp(table->words[index], padded, KEYWORD_SIZE_LIMIT) == 0) return table->kinds[index];
    }
    return TokenKind::Text;
}

// True when bytes [offset, offset + N - 1) of the line are `literal`.
template <uint32_t N> inline bool lexer_matches(const Lexer *lexer, uint32_t offset, const char (&literal)[N]) {
    uint32_t literal_size = N - 1;
    return offset <= lexer->size && lexer->size - offset >= literal_size &&
           memcmp(lexer->data + offset, literal, literal_size) == 0;
}

// True when bytes [start_offset, end_offset) of the line are `literal`.
template <uint32_t N>
inline bool lexer_text_equals(const Lexer *lexer, uint32_t start_offset, uint32_t end_offset, const char (&literal)[N]) {
    return end_offset - start_offset == N - 1 && memcmp(lexer->data + start_offset, literal, N - 1) == 0;
}
