#pragma once

#include <cstdio>

#include "base/memory.h"
#include "base/string.h"
#include "syntax/syntax.h"
#include "test.h"

// Shared by the tests of src/syntax: lexing with the properties every call must have, and a
// generator of plausible source text.

constexpr uint32_t TEST_TOKEN_CAPACITY = SYNTAX_LINE_SIZE_LIMIT + 16;

inline bool test_states_equal(SyntaxState a, SyntaxState b) {
    return memcmp(&a, &b, sizeof(SyntaxState)) == 0;
}

inline bool test_state_is_zero(SyntaxState state) {
    return test_states_equal(state, SyntaxState{});
}

// A copy of `text` in an allocation of exactly its size, so that under Guard Malloc a lexer that
// reads one byte past the line faults.
inline String test_exact_copy(String text, Arena *arena) {
    uint8_t *bytes = arena_allocate(arena, maximum<uint64_t>(text.size, 1), 1);
    ASSERT(bytes != nullptr);
    if (text.size > 0) memcpy(bytes, text.data, text.size);
    // An empty line still gets a pointer the lexer must not read through.
    return String{text.size > 0 ? bytes : bytes + 1, text.size};
}

// Tokens ascend, do not overlap, are not empty, lie inside the lexed part of the line and are
// never TokenKind::Text or out of range.
inline bool test_tokens_are_valid(const Token *tokens, uint32_t token_count, uint64_t line_size) {
    uint64_t lexed_size = minimum<uint64_t>(line_size, SYNTAX_LINE_SIZE_LIMIT);
    uint32_t previous_end_offset = 0;
    for (uint32_t index = 0; index < token_count; index += 1) {
        const Token *token = &tokens[index];
        if (token->start_offset < previous_end_offset) return false;
        if (token->end_offset <= token->start_offset) return false;
        if (token->end_offset > lexed_size) return false;
        if (token->kind == TokenKind::Text || (uint8_t)token->kind >= (uint8_t)TokenKind::Count) return false;
        previous_end_offset = token->end_offset;
    }
    return true;
}

struct TestLexer {
    Arena arena;
    Token *tokens;            // of the last test_lex call
    uint32_t token_count;
    Token *other_tokens;
    uint64_t violation_count; // calls whose result broke a property
    uint64_t random_state;
};

inline void test_lexer_create(TestLexer *lexer, uint64_t seed) {
    *lexer = {};
    lexer->arena = arena_create(64ull << 20);
    lexer->tokens = arena_allocate_array<Token>(&lexer->arena, TEST_TOKEN_CAPACITY);
    lexer->other_tokens = arena_allocate_array<Token>(&lexer->arena, TEST_TOKEN_CAPACITY);
    ASSERT(lexer->tokens != nullptr && lexer->other_tokens != nullptr);
    lexer->random_state = seed;
}

inline void test_lexer_destroy(TestLexer *lexer) {
    arena_destroy(&lexer->arena);
    *lexer = {};
}

// Lexes `line` from an exact copy and checks what must hold for every call: valid tokens; the same
// state with token_capacity 0; and with a smaller capacity the same state and the first tokens.
// Counts a violation when one of them does not hold.
inline SyntaxState test_lex(TestLexer *lexer, Language language, SyntaxState state, String line) {
    uint64_t used_size_before = lexer->arena.used_size;
    String copy = test_exact_copy(line, &lexer->arena);
    uint32_t token_count = UINT32_MAX;
    SyntaxState end_state = syntax_lex_line(language, state, copy, lexer->tokens, TEST_TOKEN_CAPACITY, &token_count);
    bool is_valid = token_count <= TEST_TOKEN_CAPACITY && test_tokens_are_valid(lexer->tokens, token_count, line.size);

    uint32_t no_token_count = UINT32_MAX;
    SyntaxState state_only = syntax_lex_line(language, state, copy, nullptr, 0, &no_token_count);
    if (no_token_count != 0 || !test_states_equal(state_only, end_state)) is_valid = false;

    uint32_t small_capacity = is_valid && token_count > 0 ? (uint32_t)(random_next(&lexer->random_state) % token_count) : 0;
    uint32_t small_count = UINT32_MAX;
    SyntaxState small_state = syntax_lex_line(language, state, copy, lexer->other_tokens, small_capacity, &small_count);
    if (small_count != minimum(small_capacity, token_count) || !test_states_equal(small_state, end_state)) is_valid = false;
    for (uint32_t index = 0; is_valid && index < small_count; index += 1) {
        const Token *expected = &lexer->tokens[index];
        const Token *actual = &lexer->other_tokens[index];
        if (expected->start_offset != actual->start_offset || expected->end_offset != actual->end_offset || expected->kind != actual->kind) {
            is_valid = false;
        }
    }
    if (!is_valid) lexer->violation_count += 1;
    lexer->token_count = is_valid ? token_count : 0;
    arena_rewind(&lexer->arena, used_size_before);
    return end_state;
}

inline uint8_t test_token_kind_letter(TokenKind kind) {
    switch (kind) {
    case TokenKind::Comment: return 'c';
    case TokenKind::String: return 's';
    case TokenKind::StringEscape: return 'e';
    case TokenKind::Number: return 'n';
    case TokenKind::Keyword: return 'k';
    case TokenKind::Type: return 't';
    case TokenKind::Constant: return 'C';
    case TokenKind::Function: return 'f';
    case TokenKind::Preprocessor: return 'p';
    case TokenKind::Variable: return 'v';
    case TokenKind::Operator: return 'o';
    case TokenKind::Text:
    case TokenKind::Count: break;
    }
    return '?';
}

// A source of plausible code in each language, for throughput measurements and for documents that
// are long. Lines are written without their terminator.
struct TestSource {
    Language language;
    uint64_t random_state;
    uint64_t line_index;
    uint32_t indentation;
};

inline uint64_t test_source_pick(TestSource *source, uint64_t count) {
    return random_next(&source->random_state) % count;
}

inline void test_source_append_name(TestSource *source, StringBuilder *builder) {
    static const char *const NAMES[] = {"index", "count", "buffer", "result", "value", "offset", "size", "state", "item",
                                        "line", "total", "name", "path", "entry", "caret", "width", "node", "request"};
    string_builder_append(builder, string_from_c_string(NAMES[test_source_pick(source, sizeof(NAMES) / sizeof(NAMES[0]))]));
    if (test_source_pick(source, 4) == 0) {
        string_builder_append_byte(builder, '_');
        string_builder_append_uint64(builder, test_source_pick(source, 100));
    }
}

inline void test_source_append_expression(TestSource *source, StringBuilder *builder) {
    static const char *const OPERATORS[] = {" + ", " - ", " * ", " / ", " == ", " < ", " && ", " | "};
    uint64_t term_count = 1 + test_source_pick(source, 3);
    for (uint64_t term = 0; term < term_count; term += 1) {
        if (term > 0) string_builder_append(builder, string_from_c_string(OPERATORS[test_source_pick(source, 8)]));
        uint64_t kind = test_source_pick(source, 6);
        if (kind == 0) {
            string_builder_append_uint64(builder, test_source_pick(source, 100000));
        } else if (kind == 1) {
            string_builder_append(builder, string_literal("\"some text \\n\""));
        } else if (kind == 2) {
            test_source_append_name(source, builder);
            string_builder_append_byte(builder, '(');
            test_source_append_name(source, builder);
            string_builder_append(builder, string_literal(", 0x1F)"));
        } else {
            test_source_append_name(source, builder);
        }
    }
}

// Appends the next line of the source to `builder`.
inline void test_source_append_line(TestSource *source, StringBuilder *builder) {
    Language language = source->language;
    bool has_braces = language == Language::Cpp || language == Language::Go || language == Language::JavaScript ||
                      language == Language::TypeScript;
    const char *comment = (language == Language::Python || language == Language::Bash) ? "# " : "// ";
    uint64_t roll = test_source_pick(source, 100);
    source->line_index += 1;
    if (roll < 6) return;
    if (source->indentation > 0 && roll < 16) {
        source->indentation -= 1;
        for (uint32_t level = 0; level < source->indentation; level += 1) string_builder_append(builder, string_literal("    "));
        if (has_braces) string_builder_append_byte(builder, '}');
        if (language == Language::Bash) string_builder_append(builder, string_literal("fi"));
        if (language == Language::Python) string_builder_append(builder, string_literal("pass"));
        return;
    }
    for (uint32_t level = 0; level < source->indentation; level += 1) string_builder_append(builder, string_literal("    "));
    if (roll < 28) {
        string_builder_append(builder, string_from_c_string(comment));
        string_builder_append(builder, string_literal("Recomputes the totals when the entry behind the caret changed."));
        return;
    }
    if (roll < 38 && source->indentation < 6) {
        source->indentation += 1;
        if (language == Language::Python) {
            string_builder_append(builder, string_literal("if "));
            test_source_append_expression(source, builder);
            string_builder_append_byte(builder, ':');
        } else if (language == Language::Bash) {
            string_builder_append(builder, string_literal("if [ \"$"));
            test_source_append_name(source, builder);
            string_builder_append(builder, string_literal("\" -gt 3 ]; then"));
        } else if (language == Language::Go) {
            string_builder_append(builder, string_literal("if "));
            test_source_append_expression(source, builder);
            string_builder_append(builder, string_literal(" {"));
        } else {
            string_builder_append(builder, string_literal("if ("));
            test_source_append_expression(source, builder);
            string_builder_append(builder, string_literal(") {"));
        }
        return;
    }
    if (language == Language::Bash) {
        if (roll < 60) {
            test_source_append_name(source, builder);
            string_builder_append(builder, string_literal("=\"${"));
            test_source_append_name(source, builder);
            string_builder_append(builder, string_literal(":-default} and $(basename \"$1\")\""));
        } else {
            string_builder_append(builder, string_literal("echo \"value: $"));
            test_source_append_name(source, builder);
            string_builder_append(builder, string_literal("\" | grep -v '^#' >> \"$log_file\" 2>&1"));
        }
        return;
    }
    if (roll < 55) {
        const char *declaration = "";
        if (language == Language::Cpp) declaration = "uint64_t ";
        if (language == Language::JavaScript || language == Language::TypeScript) declaration = "const ";
        string_builder_append(builder, string_from_c_string(declaration));
        test_source_append_name(source, builder);
        if (language == Language::TypeScript) string_builder_append(builder, string_literal(": number"));
        string_builder_append(builder, string_from_c_string(language == Language::Go ? " := " : " = "));
        test_source_append_expression(source, builder);
    } else if (roll < 80) {
        test_source_append_name(source, builder);
        string_builder_append_byte(builder, '(');
        test_source_append_expression(source, builder);
        string_builder_append(builder, string_literal(", "));
        test_source_append_expression(source, builder);
        string_builder_append_byte(builder, ')');
    } else {
        string_builder_append(builder, string_literal("return "));
        test_source_append_expression(source, builder);
    }
    if (language == Language::Cpp || language == Language::JavaScript || language == Language::TypeScript) {
        string_builder_append_byte(builder, ';');
    }
}

// Pieces that open, close and confuse the constructs of every language, for adversarial lines.
#define TEST_FRAGMENT(text) String{(const uint8_t *)text, sizeof(text) - 1}
inline const String TEST_FRAGMENTS[] = {
    TEST_FRAGMENT("\""),       TEST_FRAGMENT("'"),        TEST_FRAGMENT("`"),        TEST_FRAGMENT("/*"),
    TEST_FRAGMENT("*/"),       TEST_FRAGMENT("//"),       TEST_FRAGMENT("\\"),       TEST_FRAGMENT("$"),
    TEST_FRAGMENT("{"),        TEST_FRAGMENT("}"),        TEST_FRAGMENT("("),        TEST_FRAGMENT(")"),
    TEST_FRAGMENT("#"),        TEST_FRAGMENT("<<"),       TEST_FRAGMENT("<<-"),      TEST_FRAGMENT("<<<"),
    TEST_FRAGMENT("EOF"),      TEST_FRAGMENT("'EOF'"),    TEST_FRAGMENT("\"EOF\""),  TEST_FRAGMENT(" "),
    TEST_FRAGMENT(" "),        TEST_FRAGMENT(" "),        TEST_FRAGMENT("\t"),       TEST_FRAGMENT("\r"),
    TEST_FRAGMENT("\xE2\x80\xA8"), TEST_FRAGMENT("\xE2\x80\xA9"), TEST_FRAGMENT("\xE2\x80"), TEST_FRAGMENT("\xC3\xA9"),
    TEST_FRAGMENT("\xFF"),     TEST_FRAGMENT("\0"),       TEST_FRAGMENT("R\"x("),    TEST_FRAGMENT(")x\""),
    TEST_FRAGMENT("R\"("),     TEST_FRAGMENT(")\""),      TEST_FRAGMENT("u8R\"abc("), TEST_FRAGMENT(")abc\""),
    TEST_FRAGMENT("\"\"\""),   TEST_FRAGMENT("'''"),      TEST_FRAGMENT("f\""),      TEST_FRAGMENT("rb'"),
    TEST_FRAGMENT("${"),       TEST_FRAGMENT("$("),       TEST_FRAGMENT("$(("),      TEST_FRAGMENT("))"),
    TEST_FRAGMENT("(("),       TEST_FRAGMENT("case"),     TEST_FRAGMENT("esac"),     TEST_FRAGMENT("in"),
    TEST_FRAGMENT(";;"),       TEST_FRAGMENT(";"),        TEST_FRAGMENT("/"),        TEST_FRAGMENT("="),
    TEST_FRAGMENT("=="),       TEST_FRAGMENT("+"),        TEST_FRAGMENT("++"),       TEST_FRAGMENT("-"),
    TEST_FRAGMENT("<"),        TEST_FRAGMENT(">"),        TEST_FRAGMENT("|"),        TEST_FRAGMENT("&&"),
    TEST_FRAGMENT("if"),       TEST_FRAGMENT("then"),     TEST_FRAGMENT("fi"),       TEST_FRAGMENT("for"),
    TEST_FRAGMENT("do"),       TEST_FRAGMENT("done"),     TEST_FRAGMENT("function"), TEST_FRAGMENT("return"),
    TEST_FRAGMENT("int"),      TEST_FRAGMENT("true"),     TEST_FRAGMENT("None"),     TEST_FRAGMENT("nil"),
    TEST_FRAGMENT("def"),      TEST_FRAGMENT("class"),    TEST_FRAGMENT("const"),    TEST_FRAGMENT("type"),
    TEST_FRAGMENT("interface"), TEST_FRAGMENT("x"),       TEST_FRAGMENT("foo"),      TEST_FRAGMENT("foo("),
    TEST_FRAGMENT("_a1"),      TEST_FRAGMENT("0"),        TEST_FRAGMENT("42"),       TEST_FRAGMENT("0x1F"),
    TEST_FRAGMENT("1.5e-3"),   TEST_FRAGMENT("1e+"),      TEST_FRAGMENT(".5"),       TEST_FRAGMENT("\\n"),
    TEST_FRAGMENT("\\u{1F600}"), TEST_FRAGMENT("\\x4"),   TEST_FRAGMENT("\\\""),     TEST_FRAGMENT("\\'"),
    TEST_FRAGMENT("\\`"),      TEST_FRAGMENT("\\$"),      TEST_FRAGMENT("@"),        TEST_FRAGMENT("@dec"),
    TEST_FRAGMENT("#include"), TEST_FRAGMENT("#define"),  TEST_FRAGMENT("<a.h>"),    TEST_FRAGMENT("["),
    TEST_FRAGMENT("]"),        TEST_FRAGMENT(","),        TEST_FRAGMENT("."),        TEST_FRAGMENT("..."),
    TEST_FRAGMENT(":"),        TEST_FRAGMENT("?"),        TEST_FRAGMENT("!"),        TEST_FRAGMENT("%"),
    TEST_FRAGMENT("*"),        TEST_FRAGMENT("~"),        TEST_FRAGMENT("=>"),       TEST_FRAGMENT("x="),
    TEST_FRAGMENT("x+="),      TEST_FRAGMENT("$x"),       TEST_FRAGMENT("$1"),       TEST_FRAGMENT("$'"),
    TEST_FRAGMENT("#!"),       TEST_FRAGMENT("/re/g"),    TEST_FRAGMENT("[/]"),      TEST_FRAGMENT("</"),
    TEST_FRAGMENT("match"),    TEST_FRAGMENT("func"),     TEST_FRAGMENT("as"),       TEST_FRAGMENT("of"),
    TEST_FRAGMENT("this"),     TEST_FRAGMENT("from"),     TEST_FRAGMENT("/>"),       TEST_FRAGMENT("()"),
};
constexpr uint64_t TEST_FRAGMENT_COUNT = sizeof(TEST_FRAGMENTS) / sizeof(TEST_FRAGMENTS[0]);

// Appends a line of up to `fragment_limit` random fragments. One line in eight is a lone word that
// ends a here-document or raw string of earlier lines, so that documents do not stay inside one.
inline void test_append_adversarial_line(uint64_t *random_state, uint32_t fragment_limit, StringBuilder *builder) {
    static const String ENDS[] = {TEST_FRAGMENT("EOF"), TEST_FRAGMENT("\tEOF"), TEST_FRAGMENT("x"), TEST_FRAGMENT(")x\""),
                                  TEST_FRAGMENT("*/"),  TEST_FRAGMENT("`"),     TEST_FRAGMENT(""),  TEST_FRAGMENT("\"\"\"")};
    if (random_next(random_state) % 8 == 0) {
        string_builder_append(builder, ENDS[random_next(random_state) % 8]);
        return;
    }
    uint64_t fragment_count = random_next(random_state) % (fragment_limit + 1);
    for (uint64_t index = 0; index < fragment_count; index += 1) {
        string_builder_append(builder, TEST_FRAGMENTS[random_next(random_state) % TEST_FRAGMENT_COUNT]);
    }
}
