#pragma once

#include "base/base.h"
#include "base/memory.h"

// Syntax highlighting by lexing alone: one hand-written scanner per language that classifies
// keywords, literals, comments and the like. There is no parser and nothing runs on another thread.
// Every scanner makes a single forward pass without backtracking, so cost is linear in the bytes
// lexed for any input, and the only state carried between lines is one LexerState.

enum struct Language : uint8_t {
    PlainText,
    Cpp,          // C and C++ (and Objective-C sources, as far as their C part goes)
    Python,
    Bash,         // sh, bash, zsh
    Go,
    JavaScript,   // including JSX
    TypeScript,   // including TSX
    Count,
};

enum struct TokenKind : uint8_t {
    Text,           // identifiers, whitespace and everything not classified
    Comment,
    String,
    StringEscape,   // an escape sequence or interpolation marker inside a string
    Number,
    Keyword,
    Type,           // built-in type names
    Constant,       // built-in constants such as true, nullptr, None, nil
    Function,       // an identifier directly followed by '('
    Preprocessor,   // C preprocessor directives; decorators and annotations elsewhere
    Variable,       // shell variables and parameter expansions
    Operator,
    Count,
};

struct Token {
    uint32_t start_offset;   // within the lexed line
    uint32_t size;
    TokenKind kind;
};

// What a scanner remembers from one line to the next: that it is inside a block comment or a
// multi-line string, which delimiter ends a raw string or here-document, and the nesting of
// interpolations such as `${ }` in template literals. Plain data: two states are the same exactly
// when their bytes are equal, and the all-zero state is "nothing open".
constexpr uint32_t LEXER_CONTEXT_DEPTH_LIMIT = 8;

struct LexerState {
    uint8_t mode;
    uint8_t context_depth;
    uint8_t contexts[LEXER_CONTEXT_DEPTH_LIMIT];   // enclosing constructs, outermost first; deeper nesting is not tracked
    uint8_t delimiter_size;
    uint8_t padding;
    uint32_t delimiter_hash;
};

// A line is lexed up to this size; the rest of a longer line is TokenKind::Text and leaves the
// state as it was at the limit.
constexpr uint32_t SYNTAX_LINE_SIZE_LIMIT = 64 * 1024;

// Lexes one line (without its terminator) that starts in `state` and returns the state for the
// start of the next line.
//
// Writes at most `token_capacity` tokens to `tokens`, ascending and non-overlapping; bytes not
// covered by a token are TokenKind::Text. Tokens that do not fit are dropped, the returned state is
// still exact. With token_capacity 0 only the state is computed, which is the fast path for lines
// that are not on screen.
//
// A construct that cannot continue past the end of a line in the language (an ordinary string, a
// line comment) ends there even when it is not closed, so a typo colors one line at most.
LexerState syntax_lex_line(Language language, LexerState state, String line, Token *tokens, uint32_t token_capacity,
                           uint32_t *token_count);

// Chooses by file name and extension, then by a "#!" first line; PlainText when nothing matches.
Language syntax_language_of_file(String path, String first_line);
String syntax_language_name(Language language);
// The marker that starts a line comment ("//", "#"), for the comment toggle; empty for PlainText.
String syntax_line_comment_prefix(Language language);

// The lexer state at the start of every line of a document, stored as runs of lines that share a
// state. Memory is proportional to the number of multi-line constructs, not to the number of lines.
//
// The owner drives it from its loop, in steps it can stop at any time:
//
//     while (time is left) {
//         uint64_t line = syntax_states_next_line(&states);
//         if (line == INVALID_OFFSET) break;
//         LexerState state = syntax_lex_line(language, syntax_states_at_line(&states, line), <bytes of line>, nullptr, 0, &count);
//         syntax_states_set_line_end(&states, state);
//     }
//
// After an edit, lexing resumes at the first changed line and stops as soon as the state at the
// start of a later, untouched line equals what was recorded for it before: the rest is unchanged.
constexpr uint64_t SYNTAX_RUN_LIMIT = 1ull << 20;

struct SyntaxRun {
    uint64_t first_line;
    LexerState state;
};

struct SyntaxStates {
    Array<SyntaxRun> runs;       // ascending by first_line; a run lasts until the next one begins
    uint64_t line_count;
    // Start states of lines [0, confirmed_line_count) are exact. Beyond it they are what was
    // recorded before the latest edits, shifted to the new line numbers: the best available guess.
    uint64_t confirmed_line_count;
    // Lines [first_stale_line, stale_line_end) changed since their end state was computed. A match
    // with a recorded state only proves the rest unchanged at or after stale_line_end.
    uint64_t first_stale_line;
    uint64_t stale_line_end;
    // Start states of lines [0, recorded_line_count) have been recorded at some point.
    uint64_t recorded_line_count;
};

void syntax_states_create(SyntaxStates *states, uint64_t line_count);
void syntax_states_destroy(SyntaxStates *states);
// Forgets everything, for a document whose changes could not be followed one by one or whose language changed.
void syntax_states_reset(SyntaxStates *states, uint64_t line_count);
// Follows one document change (the three values of a DocumentChange). Call once per change, in order.
void syntax_states_apply_change(SyntaxStates *states, uint64_t first_line, uint64_t removed_newline_count,
                                uint64_t inserted_newline_count);
// The line to lex next, or INVALID_OFFSET when every start state is confirmed.
uint64_t syntax_states_next_line(const SyntaxStates *states);
// Records the state at the end of the line that syntax_states_next_line returned.
// When there are more than SYNTAX_RUN_LIMIT runs, later lines are recorded as the all-zero state.
void syntax_states_set_line_end(SyntaxStates *states, LexerState line_end_state);
// The state at the start of `line`: exact below confirmed_line_count, otherwise the best guess.
LexerState syntax_states_at_line(const SyntaxStates *states, uint64_t line);
