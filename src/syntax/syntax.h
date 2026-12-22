#pragma once

#include "base/base.h"
#include "base/memory.h"

// Syntax highlighting by lexing alone: one hand-written lexer per language that classifies
// keywords, literals, comments and the like. There is no parser and nothing runs on another thread.
// Every lexer goes through a line forward and looks at a byte a bounded number of times, so cost
// is linear in the bytes lexed for any input, and the only state carried between lines is one
// SyntaxState.
//
// The constant of that cost: a byte is looked at most often where a word is compared with the
// keywords of its size, where a ')' in a C++ raw string may be its end, which hashes the up to 16
// bytes behind it, and in a replacement field of a Python format string, whose end is searched
// before its expression is lexed, in at most four strings inside each other. Measured with the
// optimized build on an Apple M3 Max, ordinary code takes 2 to 3 ns per byte and the slowest line
// found, one of '\r' bytes only, 8 ns per byte: 0.5 ms for a line of SYNTAX_LINE_SIZE_LIMIT bytes.
//
// A lexer decides by the bytes around a token and knows no grammar. Where that shows:
// - Cpp: a directive is one whose '#' is the first token of its line, comments aside; behind the
//   end of a comment that began on a line above it is not.
// - Python: "match", "case" and "type" are keywords as the first word of a line, in front of a
//   blank and then the beginning of an operand that is not itself a keyword. The expression in a
//   replacement field of a format string is lexed as code; the field's conversion and format
//   specification are string, with the fields inside the specification. A field ends at the
//   first '}' that closes its braces, also when that one stands in a string of the expression; a
//   quote of the string's own kind ends the string there; and behind the end of a line the field
//   goes on as string. A decorator is one whose '@' is the first token of its line.
// - Bash: an expansion inside a here-document body ends with its line.
// - JavaScript, TypeScript: a '/' divides when the token in front of it ends a value (a name, a
//   number, a string, ')', ']' or '}') and starts a regular expression otherwise; block comments
//   in between are skipped. So the regular expressions in "if (a) /b/.test(c)" and directly
//   behind the '}' of a block are taken for divisions. Of the lines above only a value in front
//   of a block comment that reaches into this line is known: a '/' with no token of its own line
//   and no such value in front divides when a blank follows it, is the "/>" of JSX, and starts
//   a regular expression otherwise.
// - JavaScript, TypeScript: the text between JSX tags is lexed as code, so an apostrophe in it
//   starts a string that ends with the line. A keyword directly in front of ':' is the name of a
//   property, except "default" and "this". "as", "from", "of" and the keywords that only
//   TypeScript has are keywords in front of a blank and then a name, a quote or an opening
//   bracket; "get" and "set" in front of a blank and then the name of a property, so the "get"
//   of "export { get as default }" is taken for one.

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
    Function,       // an identifier directly followed by '(', or the name a function is defined with
    Preprocessor,   // C preprocessor directives; decorators and annotations elsewhere
    Variable,       // shell variables and parameter expansions
    Operator,
    Count,
};

struct Token {
    uint32_t start_offset;   // within the lexed line
    uint32_t end_offset;
    TokenKind kind;
};

// What a lexer remembers from one line to the next: that it is inside a block comment or a
// multi-line string, which delimiter ends a raw string or here-document, and the nesting of
// interpolations such as `${ }` in template literals. Plain data: two states are the same exactly
// when their bytes are equal, and the all-zero state is "nothing open". The members are named for
// their main use; what a lexer keeps in them is its own affair, and only that lexer reads it.
//
// A delimiter is remembered as its size and a 32-bit hash of its bytes, not as text. Other text of
// the same size and hash, standing where the delimiter may stand, therefore ends the raw string or
// here-document early and miscolors the lines up to its real end: about one candidate in four
// billion does. Here-document delimiters of 255 bytes and more all count as 255 bytes long.
constexpr uint32_t SYNTAX_CONTEXT_DEPTH_LIMIT = 8;
// context_depth counts every open level up to this many; the levels above SYNTAX_CONTEXT_DEPTH_LIMIT
// have no entry in contexts. A level that closes while more are counted than tracked is therefore
// known to be an untracked one, and the tracked levels are still exact when nesting returns to
// them. At this count the counting saturates: of more levels than that, the ends of the deepest
// are taken for the ends of the levels below them.
//
// What an untracked level is cannot be remembered, so among them the lexers take the common case:
// a JavaScript or TypeScript template literal that opens with every tracked level in use is one
// string without `${ }` expressions, and in Bash an untracked level is a command substitution:
// the ')' behind a case pattern ends it, and "<<" opens a here-document in arithmetic too.
constexpr uint32_t SYNTAX_CONTEXT_COUNT_LIMIT = 255;

struct SyntaxState {
    uint8_t mode;
    uint8_t context_depth;
    uint8_t contexts[SYNTAX_CONTEXT_DEPTH_LIMIT];   // enclosing constructs, outermost first; deeper nesting is not tracked
    uint8_t delimiter_size;
    uint8_t padding;
    uint32_t delimiter_hash;
};

// A line is lexed as if it ended after this many bytes: the rest of a longer line is
// TokenKind::Text and does not change the state. The caller passes at most this many bytes.
constexpr uint32_t SYNTAX_LINE_SIZE_LIMIT = 64 * 1024;

// Lexes one line (without its line terminator) that starts in `state` and returns the state for
// the start of the next line. `line` may also be the beginning of a line when only the tokens of
// that part are wanted: those that end 16 bytes or more in front of its end are the tokens of the
// whole line. Any bytes are accepted as `state`; bytes that the lexer of `language` did not
// return are read as some state of it.
//
// Writes at most `token_capacity` tokens to `tokens`, ascending and not overlapping; bytes not
// covered by a token are TokenKind::Text. Tokens that do not fit are dropped, the returned state is
// still exact. With token_capacity 0 only the state is computed, which is the fast path for lines
// that are not on screen.
//
// A construct that cannot continue past the end of a line in the language (an ordinary string, a
// line comment) ends there even when it is not closed, so a typo colors one line at most. For Cpp,
// Python, JavaScript and TypeScript a '\r' inside the line ends such a construct too, and for
// JavaScript and TypeScript so do U+2028 and U+2029, because that is where the language itself ends
// the line.
SyntaxState syntax_lex_line(Language language, SyntaxState state, String line, Token *tokens, uint32_t token_capacity,
                            uint32_t *token_count);

// Chooses by file name and extension, then by a "#!" first line; PlainText when nothing matches.
// O(path.size); of first_line at most the first LANGUAGE_FIRST_LINE_SIZE_LIMIT bytes are looked at.
constexpr uint64_t LANGUAGE_FIRST_LINE_SIZE_LIMIT = 256;
Language language_detect(String path, String first_line);
String language_name(Language language);
// The marker that starts a line comment ("//", "#"), for the comment toggle; empty for PlainText.
String language_line_comment_prefix(Language language);

// The state at the start of every line of a document, stored as runs of lines that share a state.
// Memory is proportional to the number of multi-line constructs, not to the number of lines: in
// every language the state behind a line that leaves nothing open is all-zero, whatever the line
// ends with, so a run begins only where a construct that spans lines opens, changes or closes.
// A run is 24 bytes, and address space is reserved for SYNTAX_RUN_LIMIT of them (6.3 MB), of
// which the pages that hold runs are memory.
//
// The owner drives it from its loop, in steps it can stop at any time:
//
//     while (time is left) {
//         uint64_t line = syntax_states_next_line(&states);
//         if (line == INVALID_LINE) break;
//         SyntaxState state = syntax_lex_line(language, syntax_states_at_line(&states, line), <bytes of line>, nullptr, 0, &count);
//         syntax_states_set_line_end_state(&states, state);
//     }
//
// Line L is linked when the recorded start state of line L + 1 is what lexing the current text of
// line L from its recorded start state gives. The start state of line 0 is all-zero. Every line
// outside the stale ranges is linked, so the recorded start states are exact up to and including
// the first line of the first stale range, and all of them are exact once no range is left.
//
// This is what makes a change cheap wherever it happens and whenever a pass was interrupted: only
// the changed lines become stale, and lexing leaves a stale range as soon as the state it computes
// for the line behind the range equals the recorded one.
constexpr uint64_t SYNTAX_RUN_LIMIT = 1ull << 18;
constexpr uint32_t SYNTAX_STALE_RANGE_LIMIT = 16;

struct SyntaxRun {
    // Runs before the gap hold their first line; runs behind it hold the distance of their first
    // line from the end (line_count - first line), which a change in front of them leaves valid.
    uint64_t line;
    SyntaxState state;
};

struct SyntaxStaleRange {
    uint64_t first_line;
    uint64_t end_line;
};

struct SyntaxStates {
    // A gap buffer of runs, ascending by first line; a run lasts until the next one begins. Slots
    // [gap_start, gap_end) are unused. Changes and recorded states are applied at the gap, which
    // costs the runs between this place and the previous one, so that a pass over the lines and a
    // batch of changes in line order each cost O(runs + steps) in total.
    Array<SyntaxRun> runs;
    uint64_t gap_start;
    uint64_t gap_end;
    uint64_t line_count;
    // Ascending, not touching. When a range would be the 17th, the two nearest are joined.
    SyntaxStaleRange stale_ranges[SYNTAX_STALE_RANGE_LIMIT];
    uint32_t stale_range_count;
    // Set when a state could not be recorded because there are SYNTAX_RUN_LIMIT runs. Lexing ends
    // there, at the first line of the first stale range: the lines behind keep what is recorded
    // for them. syntax_states_apply_change clears it, so that lexing tries again after every
    // change: the lines the change made stale are lexed, and the line that found no room once more.
    bool is_truncated;
};

// Every line has the all-zero state and lines [0, line_count - 1) are stale.
void syntax_states_create(SyntaxStates *states, uint64_t line_count);
void syntax_states_destroy(SyntaxStates *states);
// Back to the state after create, for a document whose changes could not be followed one by one or
// whose language changed.
void syntax_states_reset(SyntaxStates *states, uint64_t line_count);
// Follows one document change (the three line values of a DocumentChange). Call once per change, in
// order. Lines behind the change move with it, the lines it inserted take the start state recorded
// for `first_line` as a guess, and lines [first_line, first_line + inserted_newline_count] become
// stale. Clears is_truncated. O(log runs) plus the runs between this change and the previous place
// of work.
void syntax_states_apply_change(SyntaxStates *states, uint64_t first_line, uint64_t removed_newline_count,
                                uint64_t inserted_newline_count);
// The line to lex next, which is the first line of the first stale range, or INVALID_LINE when
// nothing is stale or is_truncated.
uint64_t syntax_states_next_line(const SyntaxStates *states);
// Takes the state at the end of the line that syntax_states_next_line returned. That line is no
// longer stale. When the next line lies outside the stale range and the state differs from the one
// recorded for it, the state is recorded and the next line becomes stale.
void syntax_states_set_line_end_state(SyntaxStates *states, SyntaxState line_end_state);
// The recorded start state of `line`: exact in front of the first stale range, otherwise the best
// guess there is. O(log runs).
SyntaxState syntax_states_at_line(const SyntaxStates *states, uint64_t line);
