#include "test_syntax_support.h"

static TestLexer test_lexer;

constexpr uint64_t RENDER_CAPACITY = 1 << 20;

// Lexes the lines of `source` (separated by '\n') one after the other, starting in `state`, and
// renders the tokens of each line as "k[text] s[text]", lines separated by '\n'.
static SyntaxState lex_source(Language language, SyntaxState state, String source, StringBuilder *rendered) {
    uint64_t line_start_offset = 0;
    for (;;) {
        uint64_t line_end_offset = string_find_byte(source, '\n', line_start_offset);
        if (line_end_offset == INVALID_OFFSET) line_end_offset = source.size;
        String line = string_slice(source, line_start_offset, line_end_offset);
        state = test_lex(&test_lexer, language, state, line);
        for (uint32_t index = 0; index < test_lexer.token_count && rendered != nullptr; index += 1) {
            const Token *token = &test_lexer.tokens[index];
            if (index > 0) string_builder_append_byte(rendered, ' ');
            string_builder_append_byte(rendered, test_token_kind_letter(token->kind));
            string_builder_append_byte(rendered, '[');
            string_builder_append(rendered, string_slice(line, token->start_offset, token->end_offset));
            string_builder_append_byte(rendered, ']');
        }
        if (line_end_offset == source.size) break;
        if (rendered != nullptr) string_builder_append_byte(rendered, '\n');
        line_start_offset = line_end_offset + 1;
    }
    return state;
}

enum struct EndState : uint8_t {
    Any,
    Zero,      // nothing is open behind the last line
    NotZero,
};

static void expect_tokens_from(Language language, SyntaxState start_state, String source, String expected,
                               EndState end_state, const char *file, int32_t line_number) {
    Arena arena = arena_create(RENDER_CAPACITY + 4096);
    StringBuilder rendered = string_builder_create(RENDER_CAPACITY, &arena);
    uint64_t violation_count_before = test_lexer.violation_count;
    SyntaxState state = lex_source(language, start_state, source, &rendered);
    bool has_expected_state = end_state == EndState::Any || test_state_is_zero(state) == (end_state == EndState::Zero);
    bool is_as_expected = string_equals(string_builder_string(&rendered), expected) && has_expected_state &&
                          test_lexer.violation_count == violation_count_before;
    test_check_count += 1;
    if (!is_as_expected) {
        test_report_failure("tokens and end state as expected", file, line_number);
        fprintf(
            stderr,
            "  language: %.*s\n  source:\n%.*s\n  expected:\n%.*s\n  actual:\n%.*s\n  end state is zero: %d, violations: %llu\n",
            (int)language_name(language).size, (const char *)language_name(language).data, (int)source.size,
            (const char *)source.data, (int)expected.size, (const char *)expected.data, (int)rendered.size,
            (const char *)rendered.data, test_state_is_zero(state) ? 1 : 0,
            (unsigned long long)(test_lexer.violation_count - violation_count_before));
    }
    arena_destroy(&arena);
}

#define EXPECT_TOKENS(language, source, expected)                                                                           \
    expect_tokens_from(language, SyntaxState{}, string_literal(source), string_literal(expected), EndState::Zero, __FILE__, \
                       __LINE__)
#define EXPECT_TOKENS_OPEN(language, source, expected)                                                                      \
    expect_tokens_from(language, SyntaxState{}, string_literal(source), string_literal(expected), EndState::NotZero,        \
                       __FILE__, __LINE__)
#define EXPECT_TOKENS_ANY(language, source, expected)                                                                       \
    expect_tokens_from(language, SyntaxState{}, string_literal(source), string_literal(expected), EndState::Any, __FILE__,  \
                       __LINE__)

static SyntaxState lex_text(Language language, SyntaxState state, String source) {
    return lex_source(language, state, source, nullptr);
}

// `construct` is something that may span lines, and `suffix` is code whose tokens are `expected_suffix`.
// Breaks the construct into two lines at every offset in [first_cut_offset, last_cut_offset] and
// expects each time that the construct ends where it ends on one line: the suffix has its tokens
// and nothing is open behind it.
static void expect_construct_cut_anywhere(Language language, String construct, uint32_t first_cut_offset,
                                          uint32_t last_cut_offset, String suffix, String expected_suffix, const char *file,
                                          int32_t line_number) {
    Arena arena = arena_create(RENDER_CAPACITY + 4096);
    uint32_t failure_count = 0;
    for (uint32_t cut_offset = first_cut_offset; cut_offset <= last_cut_offset; cut_offset += 1) {
        uint64_t used_size_before = arena.used_size;
        SyntaxState state = lex_text(language, SyntaxState{}, string_slice(construct, 0, cut_offset));
        if (test_state_is_zero(state)) failure_count += 1;
        StringBuilder second_line = string_builder_create(construct.size + suffix.size, &arena);
        string_builder_append(&second_line, string_slice(construct, cut_offset, construct.size));
        uint64_t suffix_offset = second_line.size;
        string_builder_append(&second_line, suffix);
        state = test_lex(&test_lexer, language, state, string_builder_string(&second_line));
        StringBuilder rendered = string_builder_create(4096, &arena);
        for (uint32_t index = 0; index < test_lexer.token_count; index += 1) {
            const Token *token = &test_lexer.tokens[index];
            if (token->end_offset <= suffix_offset) continue;
            if (token->start_offset < suffix_offset) failure_count += 1;
            if (rendered.size > 0) string_builder_append_byte(&rendered, ' ');
            string_builder_append_byte(&rendered, test_token_kind_letter(token->kind));
            string_builder_append_byte(&rendered, '[');
            string_builder_append(&rendered,
                                  string_slice(string_builder_string(&second_line), token->start_offset, token->end_offset));
            string_builder_append_byte(&rendered, ']');
        }
        if (!string_equals(string_builder_string(&rendered), expected_suffix) || !test_state_is_zero(state)) {
            failure_count += 1;
            fprintf(stderr, "  %.*s: cut at %u of %.*s: suffix lexed as %.*s\n", (int)language_name(language).size,
                    (const char *)language_name(language).data, cut_offset, (int)construct.size,
                    (const char *)construct.data, (int)rendered.size, (const char *)rendered.data);
        }
        arena_rewind(&arena, used_size_before);
    }
    test_check_count += 1;
    if (failure_count != 0)
        test_report_failure("the construct ends in the same place wherever it is cut", file, line_number);
    arena_destroy(&arena);
}

#define EXPECT_CUT_ANYWHERE(language, construct, first_cut_offset, last_cut_offset, suffix, expected_suffix)                \
    expect_construct_cut_anywhere(language, string_literal(construct), first_cut_offset, last_cut_offset,                   \
                                  string_literal(suffix), string_literal(expected_suffix), __FILE__, __LINE__)

static void test_cpp_tokens() {
    EXPECT_TOKENS(Language::Cpp, "int main() { return 0; }", "t[int] f[main] k[return] n[0]");
    EXPECT_TOKENS(Language::Cpp, "// comment", "c[// comment]");
    EXPECT_TOKENS(Language::Cpp, "x = y /* c */ + 1;", "o[=] c[/* c */] o[+] n[1]");
    EXPECT_TOKENS(Language::Cpp, "\"a\\n\\\"b\" 'c' '\\''", "s[\"a] e[\\n] e[\\\"] s[b\"] s['c'] s['] e[\\'] s[']");
    EXPECT_TOKENS(Language::Cpp, "0x1F 1.5e-3f 1'000'000 .5 0b101u 1e+5 0x1p-3",
                  "n[0x1F] n[1.5e-3f] n[1'000'000] n[.5] n[0b101u] n[1e+5] n[0x1p-3]");
    EXPECT_TOKENS(Language::Cpp, "a = 0x1e+2; b = 1.f; c = x1.y;", "o[=] n[0x1e] o[+] n[2] o[=] n[1.f] o[=]");
    EXPECT_TOKENS(Language::Cpp, "const char *p = nullptr; if (true) sizeof(x);",
                  "k[const] t[char] o[*] o[=] C[nullptr] k[if] C[true] k[sizeof]");
    EXPECT_TOKENS(Language::Cpp, "foo(bar(1), baz); uint32_t(x); NULL", "f[foo] f[bar] n[1] t[uint32_t] C[NULL]");
    EXPECT_TOKENS(Language::Cpp, "L\"x\" u'y' U\"z\" u8\"w\" Lx\"q\"", "s[L\"x\"] s[u'y'] s[U\"z\"] s[u8\"w\"] s[\"q\"]");
    EXPECT_TOKENS(Language::Cpp, "x = a / b; y = a /= 2; z = a//c", "o[=] o[/] o[=] o[/=] n[2] o[=] c[//c]");
    EXPECT_TOKENS(Language::Cpp, "a=/*c*/b; c = *p/ *q; d<<=1", "o[=] c[/*c*/] o[=] o[*] o[/] o[*] o[<<=] n[1]");
    EXPECT_TOKENS(Language::Cpp, "reinterpret_cast<T>(x) static_assert(y) _Static_assert thread_local",
                  "k[reinterpret_cast] o[<] o[>] k[static_assert] k[_Static_assert] k[thread_local]");
    EXPECT_TOKENS(Language::Cpp, "reinterpret_castx returnx xreturn in\xC3\xA9t(", "f[in\xC3\xA9t]");
    EXPECT_TOKENS(Language::Cpp, "'a", "s['a]");
    EXPECT_TOKENS(Language::Cpp, "\"unterminated", "s[\"unterminated]");
    EXPECT_TOKENS(Language::Cpp, "\"unterminated\nint x;", "s[\"unterminated]\nt[int]");
    EXPECT_TOKENS(Language::Cpp, "'\"' \"'\" '\\\\' \"\\\\\" 1",
                  "s['\"'] s[\"'\"] s['] e[\\\\] s['] s[\"] e[\\\\] s[\"] n[1]");
    EXPECT_TOKENS(Language::Cpp, "fooR\"(x)\" xR\"(y)\" 1", "s[\"(x)\"] s[\"(y)\"] n[1]");
    EXPECT_TOKENS(Language::Cpp, "", "");
}

static void test_cpp_preprocessor() {
    EXPECT_TOKENS(Language::Cpp, "#include <stdio.h>", "p[#include] s[<stdio.h>]");
    EXPECT_TOKENS(Language::Cpp, "#include \"a.h\" // why", "p[#include] s[\"a.h\"] c[// why]");
    EXPECT_TOKENS(Language::Cpp, "  #  define FOO(x) ((x) + 1)", "p[#  define] f[FOO] o[+] n[1]");
    EXPECT_TOKENS(Language::Cpp, "#import <Cocoa/Cocoa.h>\n#include_next <a>\n#embed <b>\n#if x < y > z",
                  "p[#import] s[<Cocoa/Cocoa.h>]\np[#include_next] s[<a>]\np[#embed] s[<b>]\np[#if] o[<] o[>]");
    EXPECT_TOKENS(Language::Cpp, "#include <unterminated", "p[#include] s[<unterminated]");
    EXPECT_TOKENS(Language::Cpp, "#", "p[#]");
    EXPECT_TOKENS(Language::Cpp, "# 12 \"file.c\"", "p[#] n[12] s[\"file.c\"]");
    EXPECT_TOKENS(Language::Cpp, "x = 1; #define NOT_FIRST", "o[=] n[1]");
    EXPECT_TOKENS(Language::Cpp, "/* a */ #define X", "c[/* a */] p[#define]");
    // A directive goes on behind a backslash, where '#' is the stringify operator and not a directive.
    EXPECT_TOKENS(Language::Cpp, "#define A(x) \\\n  #x + x##1 \\\n  + 2\n#define B",
                  "p[#define] f[A]\no[#] o[+] o[##] n[1]\no[+] n[2]\np[#define]");
    EXPECT_TOKENS_OPEN(Language::Cpp, "#define A \\", "p[#define]");
    EXPECT_TOKENS(Language::Cpp, "#define A \\ \n#x", "p[#define]\np[#x]");
    EXPECT_TOKENS(Language::Cpp, "int a; \\\n#define B", "t[int]\np[#define]");
    // A block comment keeps the directive it stands in open; a line comment ends it.
    EXPECT_TOKENS(Language::Cpp, "#define X /* a\nb */ #y\n#z", "p[#define] c[/* a]\nc[b */] o[#]\np[#z]");
    EXPECT_TOKENS(Language::Cpp, "#define X // a \\\nb #c\n#d", "p[#define] c[// a \\]\nc[b #c]\np[#d]");
    EXPECT_TOKENS(Language::Cpp, "#define S \"a\\\nb\" #c\n#d", "p[#define] s[\"a] e[\\]\ns[b\"] o[#]\np[#d]");
    EXPECT_TOKENS(Language::Cpp, "/* a\n*/ #define NOT_A_DIRECTIVE", "c[/* a]\nc[*/]");
}

static void test_cpp_multi_line() {
    EXPECT_TOKENS(Language::Cpp, "a /* b\nc\n d */ e(1)", "c[/* b]\nc[c]\nc[ d */] f[e] n[1]");
    EXPECT_TOKENS_OPEN(Language::Cpp, "/* never closed\n\"x\" // y", "c[/* never closed]\nc[\"x\" // y]");
    EXPECT_TOKENS(Language::Cpp, "/*/ still open\n*/ 1 /**/ 2 /***/ 3",
                  "c[/*/ still open]\nc[*/] n[1] c[/**/] n[2] c[/***/] n[3]");
    EXPECT_TOKENS(Language::Cpp, "// a \\\nb c\nint x;", "c[// a \\]\nc[b c]\nt[int]");
    EXPECT_TOKENS(Language::Cpp, "// a \\\n\\\nstill\nint x;", "c[// a \\]\nc[\\]\nc[still]\nt[int]");
    EXPECT_TOKENS(Language::Cpp, "// a \\\n\nint x;", "c[// a \\]\n\nt[int]");
    EXPECT_TOKENS(Language::Cpp, "// a \\ \nint x;", "c[// a \\ ]\nt[int]");
    EXPECT_TOKENS(Language::Cpp, "\"abc\\\ndef\" x(", "s[\"abc] e[\\]\ns[def\"] f[x]");
    EXPECT_TOKENS(Language::Cpp, "'a\\\n\\\nb' 1", "s['a] e[\\]\ne[\\]\ns[b'] n[1]");
    EXPECT_TOKENS(Language::Cpp, "auto s = R\"x(a)\" )x\";", "k[auto] o[=] s[R\"x(a)\" )x\"]");
    EXPECT_TOKENS(Language::Cpp, "R\"(a\nb)\" 1", "s[R\"(a]\ns[b)\"] n[1]");
    EXPECT_TOKENS(Language::Cpp, "u8R\"ab(x\n)a\" )ab \"\n)ab\" 2", "s[u8R\"ab(x]\ns[)a\" )ab \"]\ns[)ab\"] n[2]");
    EXPECT_TOKENS(Language::Cpp, "LR\"0123456789abcdef(x\n\\)0123456789abcdef\" 3",
                  "s[LR\"0123456789abcdef(x]\ns[\\)0123456789abcdef\"] n[3]");
    // Seventeen delimiter characters, or one that a delimiter cannot have, make an ordinary string.
    EXPECT_TOKENS(Language::Cpp, "R\"0123456789abcdefg(x\n4", "s[R\"0123456789abcdefg(x]\nn[4]");
    EXPECT_TOKENS(Language::Cpp, "R\"a b(x)a b\" 5", "s[R\"a b(x)a b\"] n[5]");
    EXPECT_TOKENS(Language::Cpp, "R\"a\\(x\"; 6", "s[R\"a] e[\\(] s[x\"] n[6]");
    EXPECT_TOKENS(Language::Cpp, "R'x' RR\"(a)\"", "s['x'] s[\"(a)\"]");
    // The delimiter must follow the ')' directly and in full.
    EXPECT_TOKENS_OPEN(Language::Cpp, "R\"xy(a)x\" )y\" )xy", "s[R\"xy(a)x\" )y\" )xy]");
    EXPECT_TOKENS_OPEN(Language::Cpp, "R\"xy(a)xy", "s[R\"xy(a)xy]");
    EXPECT_TOKENS(Language::Cpp, "R\"xy(a)xy\nb)xy\"c", "s[R\"xy(a)xy]\ns[b)xy\"]");
    // A delimiter of the same size is not the delimiter.
    EXPECT_TOKENS(Language::Cpp, "R\"ab(x)ba\" )aa\" )ab\" 6", "s[R\"ab(x)ba\" )aa\" )ab\"] n[6]");
    EXPECT_TOKENS(Language::Cpp, "R\"ab(x\n)ba\"\n)ab\" 6", "s[R\"ab(x]\ns[)ba\"]\ns[)ab\"] n[6]");
    // An escaped quote in front of the line end does not continue the string.
    EXPECT_TOKENS(Language::Cpp, "\"abc\\\"\nint x;", "s[\"abc] e[\\\"]\nt[int]");
    // A continued line comment leaves the same state inside a directive as outside.
    CHECK(test_states_equal(lex_text(Language::Cpp, SyntaxState{}, string_literal("#define X // a \\")),
                            lex_text(Language::Cpp, SyntaxState{}, string_literal("// a \\"))));

    EXPECT_CUT_ANYWHERE(Language::Cpp, "/* a * / b */", 2, 11, " x = 7;", "o[=] n[7]");
    EXPECT_CUT_ANYWHERE(Language::Cpp, "R\"ab(x)a\" )b\" y)ab\"", 5, 15, " x = 7;", "o[=] n[7]");
    EXPECT_CUT_ANYWHERE(Language::Cpp, "#define A /* x */ y", 12, 15, "\nint", "t[int]");
}

static void test_go_tokens() {
    EXPECT_TOKENS(Language::Go, "func main() { return nil }", "k[func] f[main] k[return] C[nil]");
    // The name behind "func" is a Function in front of type parameters too.
    EXPECT_TOKENS(Language::Go, "func Map[T any](xs []T, f func(T) T) []T {", "k[func] f[Map] t[any] k[func]");
    EXPECT_TOKENS(Language::Go, "func (s *Stack[T]) Push(v T) { x := func() {}; y := Map[int](xs) }",
                  "k[func] o[*] f[Push] o[:=] k[func] o[:=] t[int]");
    EXPECT_TOKENS(Language::Go, "var x int32 = 0x1F + 1_000 + 1e-3 + 0o17 + 3i",
                  "k[var] t[int32] o[=] n[0x1F] o[+] n[1_000] o[+] n[1e-3] o[+] n[0o17] o[+] n[3i]");
    EXPECT_TOKENS(Language::Go, "s := \"a\\tb\" + 'c' + '\\''",
                  "o[:=] s[\"a] e[\\t] s[b\"] o[+] s['c'] o[+] s['] e[\\'] s[']");
    EXPECT_TOKENS(Language::Go, "x := y // comment", "o[:=] c[// comment]");
    EXPECT_TOKENS(Language::Go, "a /* b */ c <- d", "c[/* b */] o[<-]");
    EXPECT_TOKENS(Language::Go, "for i := range items { fmt.Println(i, true, iota) }",
                  "k[for] o[:=] k[range] f[Println] C[true] C[iota]");
    EXPECT_TOKENS(Language::Go, "type T struct { m map[string]error; c chan any }",
                  "k[type] k[struct] k[map] t[string] t[error] k[chan] t[any]");
    // An interpreted string does not go on behind a backslash, and a line comment does not either.
    EXPECT_TOKENS(Language::Go, "\"abc\\\nx := 1", "s[\"abc] e[\\]\no[:=] n[1]");
    EXPECT_TOKENS(Language::Go, "// a \\\nx := 1", "c[// a \\]\no[:=] n[1]");
    EXPECT_TOKENS(Language::Go, "`raw \\n \"q\"` + 1", "s[`raw \\n \"q\"`] o[+] n[1]");
    EXPECT_TOKENS(Language::Go, "x := `a\nb \\\n` + `c` // d", "o[:=] s[`a]\ns[b \\]\ns[`] o[+] s[`c`] c[// d]");
    EXPECT_TOKENS_OPEN(Language::Go, "`never closed\nfunc", "s[`never closed]\ns[func]");
    EXPECT_TOKENS(Language::Go, "/* a\n`b\n*/ `c` /**/", "c[/* a]\nc[`b]\nc[*/] s[`c`] c[/**/]");
    EXPECT_TOKENS(Language::Go, "/*/ still open\n*/ 1 /***/ 2", "c[/*/ still open]\nc[*/] n[1] c[/***/] n[2]");
    EXPECT_CUT_ANYWHERE(Language::Go, "`a \" ' /* b`", 1, 11, " + 7", "o[+] n[7]");
    EXPECT_CUT_ANYWHERE(Language::Go, "/* a ` \" * / b */", 2, 15, " + 7", "o[+] n[7]");
}

static void test_python_tokens() {
    EXPECT_TOKENS(Language::Python, "def f(x): return None", "k[def] f[f] o[:] k[return] C[None]");
    EXPECT_TOKENS(Language::Python, "def first[T](xs: list[T]) -> T: return xs[0]",
                  "k[def] f[first] o[:] t[list] o[->] o[:] k[return] n[0]");
    EXPECT_TOKENS(Language::Python, "# comment", "c[# comment]");
    EXPECT_TOKENS(Language::Python, "x = 'a\\n' + \"b\" + r'c\\n' + b\"d\" # e",
                  "o[=] s['a] e[\\n] s['] o[+] s[\"b\"] o[+] s[r'c\\n'] o[+] s[b\"d\"] c[# e]");
    EXPECT_TOKENS(Language::Python, "1_000 0xFF 1e-5 3.14j .5 0b1 0o7 1.",
                  "n[1_000] n[0xFF] n[1e-5] n[3.14j] n[.5] n[0b1] n[0o7] n[1.]");
    EXPECT_TOKENS(Language::Python, "for i in range(10): print(str(i), True, x.y)",
                  "k[for] k[in] f[range] n[10] o[:] f[print] t[str] C[True]");
    EXPECT_TOKENS(Language::Python, "@app.route(\"/x\")\n  @staticmethod\nx = a @ b\n@\nm @= n@o",
                  "p[@app.route] s[\"/x\"]\np[@staticmethod]\no[=] o[@]\no[@]\no[@=] o[@]");
    // "match", "case" and "type" are keywords only as the first word of a line, in front of a
    // subject, a pattern or a name.
    EXPECT_TOKENS(Language::Python, "match command:\n    case [\"go\", direction]:\n    case -1 | 2:",
                  "k[match] o[:]\nk[case] s[\"go\"] o[:]\nk[case] o[-] n[1] o[|] n[2] o[:]");
    EXPECT_TOKENS(Language::Python, "    case _:\n    case Point(x=0):", "k[case] o[:]\nk[case] f[Point] o[=] n[0] o[:]");
    EXPECT_TOKENS(Language::Python, "match = re.match(p, s)\nmatch.group(1)\nmatch(x)\nmatch, case = 1, 2",
                  "o[=] f[match]\nf[group] n[1]\nf[match]\no[=] n[1] n[2]");
    EXPECT_TOKENS(Language::Python, "case - 1\nx = match if match else case\nmatch", "o[-] n[1]\no[=] k[if] k[else]\n");
    EXPECT_TOKENS(Language::Python, "type Pair = tuple[int, int]\ntype = 1\ntype(x)\nx = type y",
                  "k[type] o[=] t[tuple] t[int] t[int]\no[=] n[1]\nf[type]\no[=]");
    // Not in front of a word that goes on with an expression.
    EXPECT_TOKENS(
        Language::Python,
        "x = (a and\n     match is not None and\n     case in cases or\n     type if y else z)\ncase None:\ncase 1:",
        "o[=] k[and]\nk[is] k[not] C[None] k[and]\nk[in] k[or]\nk[if] k[else]\nk[case] C[None] o[:]\nk[case] n[1] o[:]");
    EXPECT_TOKENS(Language::Python, "lambda: not a if b else c is None or NotImplemented",
                  "k[lambda] o[:] k[not] k[if] k[else] k[is] C[None] k[or] C[NotImplemented]");
    EXPECT_TOKENS(Language::Python, "rb'x' Rb\"x\" bR'x' f\"x\" F'x' fr\"x\" rf'x' u'x' br'x' t'x' tR'x'",
                  "s[rb'x'] s[Rb\"x\"] s[bR'x'] s[f\"x\"] s[F'x'] s[fr\"x\"] s[rf'x'] s[u'x'] s[br'x'] s[t'x'] s[tR'x']");
    EXPECT_TOKENS(Language::Python, "ub'x' bb'x' abc'x' ur'x' rr'x' ff'x' x.r'y'",
                  "s['x'] s['x'] s['x'] s['x'] s['x'] s['x'] s[r'y']");
    EXPECT_TOKENS(Language::Python, "'a\\'b' \"c\\x41\\u00e9\\U0001F600\\101\"",
                  "s['a] e[\\'] s[b'] s[\"c] e[\\x41] e[\\u00e9] e[\\U0001F600] e[\\101] s[\"]");
    EXPECT_TOKENS(Language::Python, "r'a\\'b' r\"\\\\\" 1", "s[r'a\\'b'] s[r\"\\\\\"] n[1]");
    EXPECT_TOKENS(Language::Python, "'unterminated\nx = 1", "s['unterminated]\no[=] n[1]");
    EXPECT_TOKENS(Language::Python, "'' \"\" 1", "s[''] s[\"\"] n[1]");
    EXPECT_TOKENS(Language::Python, "\"\"\"\"\"\" 1 '''''' 2", "s[\"\"\"\"\"\"] n[1] s[''''''] n[2]");
    EXPECT_TOKENS(Language::Python, "print(f\"{'a' if x else 'b'}\") # c",
                  "f[print] s[f\"] e[{] s['a'] k[if] k[else] s['b'] e[}] s[\"] c[# c]");
    EXPECT_TOKENS(Language::Python, "r\"\\\" 1\nx = 2", "s[r\"\\\" 1]\no[=] n[2]");
}

static void test_python_format_strings() {
    EXPECT_TOKENS(Language::Python, "f\"a{x}b{{c}}{y!r:>{w}}\"",
                  "s[f\"a] e[{] e[}] s[b] e[{{] s[c] e[}}] e[{] s[!r:>{w}] e[}] s[\"]");
    EXPECT_TOKENS(Language::Python, "f\"{d['a']}\" 1", "s[f\"] e[{] s['a'] e[}] s[\"] n[1]");
    EXPECT_TOKENS(Language::Python, "f'{x' 1", "s[f'] e[{] s['] n[1]");
    EXPECT_TOKENS(Language::Python, "f'a}b' rf'{x}\\n' 1", "s[f'a] e[}] s[b'] s[rf'] e[{] e[}] s[\\n'] n[1]");
    EXPECT_TOKENS(Language::Python, "'{x}' b'{x}'", "s['{x}'] s[b'{x}']");
    EXPECT_TOKENS(Language::Python, "f\"\"\"a{x\ny}b\"\"\" 1", "s[f\"\"\"a] e[{]\ns[y] e[}] s[b\"\"\"] n[1]");
    EXPECT_TOKENS(Language::Python, "f\"\"\"{x \"\"\" 1", "s[f\"\"\"] e[{] s[\"\"\"] n[1]");
    EXPECT_TOKENS(
        Language::Python, "f\"{len(a) + 1:>{w}} {y != z} {n:,} {v!r}\" 1",
        "s[f\"] e[{] f[len] o[+] n[1] s[:>{w}] e[}] s[ ] e[{] o[!=] e[}] s[ ] e[{] s[:,] e[}] s[ ] e[{] s[!r] e[}] "
        "s[\"] n[1]");
    EXPECT_TOKENS(Language::Python, "f'{a[\"k:v\"]} {b[1:2]} {(lambda v: v)(3)} {x = }' 1",
                  "s[f'] e[{] s[\"k:v\"] e[}] s[ ] e[{] n[1] o[:] n[2] e[}] s[ ] e[{] k[lambda] o[:] n[3] e[}] s[ ] e[{] "
                  "o[=] e[}] s['] n[1]");
    EXPECT_TOKENS(Language::Python, "f\"{f'{x:>3}' if x is not None else 0.5}\" 1",
                  "s[f\"] e[{] s[f'] e[{] s[:>3] e[}] s['] k[if] k[is] k[not] C[None] k[else] n[0.5] e[}] s[\"] n[1]");
    EXPECT_TOKENS(
        Language::Python, "f\"\"\"{f'''{f\"{f'{x}'}\"}'''}\"\"\" 1",
        "s[f\"\"\"] e[{] s[f'''] e[{] s[f\"] e[{] s[f'] e[{] e[}] s['] e[}] s[\"] e[}] s['''] e[}] s[\"\"\"] n[1]");
    EXPECT_TOKENS(Language::Python, "f\"{'}'}\" 1", "s[f\"] e[{] s['] e[}] s['] e[}] s[\"] n[1]");
    EXPECT_TOKENS(Language::Python, "f\"\"\"{a +\nb:>3}\"\"\" 1", "s[f\"\"\"] e[{] o[+]\ns[b:>3] e[}] s[\"\"\"] n[1]");
    EXPECT_TOKENS(Language::Python, "f\"\\N{GREEK SMALL LETTER MU}{x}\" '\\N{EM DASH}' 1",
                  "s[f\"] e[\\N{GREEK SMALL LETTER MU}] e[{] e[}] s[\"] s['] e[\\N{EM DASH}] s['] n[1]");
    EXPECT_TOKENS(Language::Python, "f'\\N{no end' rf'\\N{x}' 1", "s[f'] e[\\N] e[{] s['] s[rf'\\N] e[{] e[}] s['] n[1]");
}

static void test_python_multi_line() {
    EXPECT_TOKENS(Language::Python, "\"\"\"doc\"\"\"", "s[\"\"\"doc\"\"\"]");
    EXPECT_TOKENS(Language::Python, "x = \"\"\"a\nb # not a comment\n\"\"\" + 1",
                  "o[=] s[\"\"\"a]\ns[b # not a comment]\ns[\"\"\"] o[+] n[1]");
    EXPECT_TOKENS(Language::Python, "'''a \"\" ' '' b''' 1", "s['''a \"\" ' '' b'''] n[1]");
    EXPECT_TOKENS(Language::Python, "\"\"\"\"a\"\"\" 1", "s[\"\"\"\"a\"\"\"] n[1]");
    EXPECT_TOKENS(Language::Python, "\"\"\"a\\\"\"\" b\"\"\" 1", "s[\"\"\"a] e[\\\"] s[\"\" b\"\"\"] n[1]");
    EXPECT_TOKENS(Language::Python, "r\"\"\"a\\\"\"\" b\"\"\" 1", "s[r\"\"\"a\\\"\"\" b\"\"\"] n[1]");
    EXPECT_TOKENS_OPEN(Language::Python, "'''never closed\n\"\"\" x '' y", "s['''never closed]\ns[\"\"\" x '' y]");
    EXPECT_TOKENS(Language::Python, "'''a\n\\''' still\n''' 1", "s['''a]\ne[\\'] s['' still]\ns['''] n[1]");
    EXPECT_TOKENS(Language::Python, "r'''a\n\\''' still\n''' 1", "s[r'''a]\ns[\\''' still]\ns['''] n[1]");
    EXPECT_TOKENS(Language::Python, "Rb\"\"\"a\n{x} \\n\"\"\" 1", "s[Rb\"\"\"a]\ns[{x} \\n\"\"\"] n[1]");
    EXPECT_TOKENS(Language::Python, "'''a\\\nb''' 1", "s['''a] e[\\]\ns[b'''] n[1]");
    // An ordinary string goes on behind a backslash, raw or not, and ends at a line end otherwise.
    EXPECT_TOKENS(Language::Python, "'abc\\\ndef' 1", "s['abc] e[\\]\ns[def'] n[1]");
    EXPECT_TOKENS(Language::Python, "r\"abc\\\n\\\ndef\" 1", "s[r\"abc\\]\ns[\\]\ns[def\"] n[1]");
    EXPECT_TOKENS(Language::Python, "f'abc\\\n{x}' 1", "s[f'abc] e[\\]\ne[{] e[}] s['] n[1]");
    EXPECT_TOKENS(Language::Python, "'abc\\\\\nx = 1", "s['abc] e[\\\\]\no[=] n[1]");
    EXPECT_TOKENS(Language::Python, "r'abc\\\\\nx = 1", "s[r'abc\\\\]\no[=] n[1]");

    EXPECT_CUT_ANYWHERE(Language::Python, "\"\"\"a \" \"\" b\"\"\"", 3, 11, " + 7", "o[+] n[7]");
    // Not between the backslash and the quote: a line end there is what the backslash escapes.
    EXPECT_CUT_ANYWHERE(Language::Python, "rb'''a ' '' \\''' b'''", 5, 12, " + 7", "o[+] n[7]");
    EXPECT_CUT_ANYWHERE(Language::Python, "rb'''a ' '' \\''' b'''", 14, 18, " + 7", "o[+] n[7]");
    EXPECT_CUT_ANYWHERE(Language::Python, "f'''{a} b'''", 4, 9, " + 7", "o[+] n[7]");
}

// A triple-quoted string with every prefix and both quotes, cut at every place behind its opening.
static void test_python_prefixes() {
    static const char *const PREFIXES[] = {"",   "r",  "R",  "u",  "U",  "b",  "B",  "f",  "F",  "t",  "T",
                                           "rb", "rB", "Rb", "RB", "br", "bR", "Br", "BR", "rf", "rF", "Rf",
                                           "RF", "fr", "fR", "Fr", "FR", "rt", "Rt", "tr", "TR"};
    Arena arena = arena_create(1 << 16);
    for (const char *prefix : PREFIXES) {
        for (uint32_t quote_index = 0; quote_index < 2; quote_index += 1) {
            String quotes = quote_index == 0 ? string_literal("'''") : string_literal("\"\"\"");
            StringBuilder construct = string_builder_create(256, &arena);
            string_builder_append(&construct, string_from_c_string(prefix));
            string_builder_append(&construct, quotes);
            uint32_t first_cut_offset = (uint32_t)construct.size;
            string_builder_append(&construct, string_literal("a ' \" # b "));
            string_builder_append(&construct, string_slice(quotes, 0, 2));
            string_builder_append(&construct, string_literal(" c"));
            string_builder_append(&construct, quotes);
            String text = string_builder_string(&construct);
            // Not inside the closing quotes: two of them and a line end close nothing.
            expect_construct_cut_anywhere(Language::Python, text, first_cut_offset, (uint32_t)text.size - 3,
                                          string_literal(" + 7 # d"), string_literal("o[+] n[7] c[# d]"), __FILE__,
                                          __LINE__);
            arena_rewind(&arena, 0);
        }
    }
    arena_destroy(&arena);
}

static void test_javascript_tokens() {
    EXPECT_TOKENS(Language::JavaScript, "const x = 1;", "k[const] o[=] n[1]");
    EXPECT_TOKENS(Language::JavaScript, "function foo(a, b) { return a / b; }", "k[function] f[foo] k[return] o[/]");
    EXPECT_TOKENS(Language::JavaScript, "// comment", "c[// comment]");
    EXPECT_TOKENS(Language::JavaScript, "x /* c */ + 1 /**/", "c[/* c */] o[+] n[1] c[/**/]");
    EXPECT_TOKENS(Language::JavaScript, "/*/ still open\n*/ 1 /***/ 2", "c[/*/ still open]\nc[*/] n[1] c[/***/] n[2]");
    EXPECT_TOKENS(Language::JavaScript, "'abc\\'\nlet x", "s['abc] e[\\']\nk[let]");
    EXPECT_TOKENS(Language::JavaScript, "0xFF 1e3 1_000n .5 0b11 0o7 1.5e-3",
                  "n[0xFF] n[1e3] n[1_000n] n[.5] n[0b11] n[0o7] n[1.5e-3]");
    EXPECT_TOKENS(Language::JavaScript, "'a\\n' \"b\\u{1F600}\\x41\\u00e9\"",
                  "s['a] e[\\n] s['] s[\"b] e[\\u{1F600}] e[\\x41] e[\\u00e9] s[\"]");
    EXPECT_TOKENS(Language::JavaScript, "'unterminated\nlet x", "s['unterminated]\nk[let]");
    EXPECT_TOKENS(Language::JavaScript, "if (a === null || b !== undefined) throw new Error(NaN)",
                  "k[if] o[===] C[null] o[||] o[!==] C[undefined] k[throw] k[new] f[Error] C[NaN]");
    EXPECT_TOKENS(Language::JavaScript, "class A extends B { static #x = 1; }", "k[class] k[extends] k[static] o[=] n[1]");
    EXPECT_TOKENS(Language::JavaScript, "x => x * 2; a?.b ?? c; $el.on(_x$)", "o[=>] o[*] n[2] o[?] o[??] f[on]");
    EXPECT_TOKENS(Language::JavaScript, "a.return; a.class.new(); [...this.items]; f(...super.x)",
                  "f[new] k[this] f[f] k[super]");
    EXPECT_TOKENS(Language::JavaScript, "@Component({}) class X {}\n@a.b.c", "p[@Component] k[class]\np[@a.b.c]");
    EXPECT_TOKENS(Language::JavaScript, "#!/usr/bin/env node\nlet x\n#!x", "c[#!/usr/bin/env node]\nk[let]\nc[#!x]");
    EXPECT_TOKENS(Language::JavaScript, "interface Foo { x: number }", "o[:]");
    // A word directly in front of ':' names a property, except "default"; "as", "of" and "from"
    // are keywords only in front of what they apply to.
    EXPECT_TOKENS(Language::JavaScript, "o = { if: 1, class: 2, from: 3, new: 4, default: 5 }; switch (x) { default: }",
                  "o[=] o[:] n[1] o[:] n[2] o[:] n[3] o[:] n[4] k[default] o[:] n[5] k[switch] k[default] o[:]");
    EXPECT_TOKENS(Language::JavaScript, "import * as a from 'b'; for (const x of y) from(of, as); let from = of + as",
                  "k[import] o[*] k[as] k[from] s['b'] k[for] k[const] k[of] f[from] k[let] o[=] o[+]");
    EXPECT_TOKENS(Language::JavaScript, "x ? this : null; export { a as default }",
                  "o[?] k[this] o[:] C[null] k[export] k[as] k[default]");
    EXPECT_TOKENS(Language::TypeScript, "function f(this: Window, type: string, of?: number) {}",
                  "k[function] f[f] k[this] o[:] o[:] t[string] o[?:] t[number]");
    // The name behind "function" is a Function, also when no '(' follows it directly.
    EXPECT_TOKENS(Language::JavaScript, "function a() {} function* b() {} function *c () {} x = function (y) {}",
                  "k[function] f[a] k[function] o[*] f[b] k[function] o[*] f[c] o[=] k[function]");
    EXPECT_TOKENS(Language::JavaScript,
                  "class A { constructor (x) {} get size() {} set #size(v) {} static get [k]() {} get 'a'() {} }",
                  "k[class] k[constructor] k[get] f[size] k[set] f[size] k[static] k[get] k[get] s['a']");
    EXPECT_TOKENS(Language::JavaScript,
                  "get (key) {} set(v) {} x = { get: 1, set }; map.get(k); let get = set; a.constructor",
                  "f[set] o[=] o[:] n[1] f[get] k[let] o[=]");
    EXPECT_TOKENS(Language::JavaScript, "", "");
}

static void test_javascript_regular_expressions() {
    EXPECT_TOKENS(Language::JavaScript, "x = /ab+c/gi.test(s)", "o[=] s[/ab+c/gi] f[test]");
    EXPECT_TOKENS(Language::JavaScript, "a = b / c / d", "o[=] o[/] o[/]");
    EXPECT_TOKENS(Language::JavaScript, "x = a /= 2", "o[=] o[/=] n[2]");
    EXPECT_TOKENS(Language::JavaScript, "return /[/]\\//u", "k[return] s[/[/]\\//u]");
    EXPECT_TOKENS(Language::JavaScript, "x = y++ / 2; z = --y / 2", "o[=] o[++] o[/] n[2] o[=] o[--] o[/] n[2]");
    EXPECT_TOKENS(Language::JavaScript, "f(/a/, /b/); [/c/]; x = !/d/; y = a ? /e/ : /f/",
                  "f[f] s[/a/] s[/b/] s[/c/] o[=] o[!] s[/d/] o[=] o[?] s[/e/] o[:] s[/f/]");
    EXPECT_TOKENS(
        Language::JavaScript, "this / 2; true / 2; x[0] / 2; f() / 2; 1 / 2; 'a' / 2; `a` / 2",
        "k[this] o[/] n[2] C[true] o[/] n[2] n[0] o[/] n[2] f[f] o[/] n[2] n[1] o[/] n[2] s['a'] o[/] n[2] s[`a`] o[/] n[2]");
    EXPECT_TOKENS(Language::JavaScript, "typeof /a/; case /b/: void /c/; a in /d/",
                  "k[typeof] s[/a/] k[case] s[/b/] o[:] k[void] s[/c/] k[in] s[/d/]");
    EXPECT_TOKENS(Language::JavaScript, "x = /unterminated\ny = 1", "o[=] s[/unterminated]\no[=] n[1]");
    EXPECT_TOKENS(Language::JavaScript, "x = /a\\/b[\\]/]c/ + 1", "o[=] s[/a\\/b[\\]/]c/] o[+] n[1]");
    // The lines in front do not say what a '/' at the start of a line means: with a blank behind
    // it, it divides; "/>" closes a JSX element; anything else is a regular expression.
    EXPECT_TOKENS(Language::JavaScript, "x =\n/re/.test(y)", "o[=]\ns[/re/] f[test]");
    EXPECT_TOKENS(Language::JavaScript, "x = a\n/ 2 / 3", "o[=]\no[/] n[2] o[/] n[3]");
    EXPECT_TOKENS(Language::JavaScript, "foo()\n/re/.test(y)\n  /re/g\n\t/ 2\n/",
                  "f[foo]\ns[/re/] f[test]\ns[/re/g]\no[/] n[2]\ns[/]");
    EXPECT_TOKENS(Language::JavaScript, "<Foo\n  bar={x}\n/>\n  /> / 2", "o[<]\no[=]\no[/] o[>]\no[/] o[>] s[/ 2]");
    EXPECT_TOKENS(Language::JavaScript, "x = [\n  /a/,\n  /b/\n].length\n/ 2", "o[=]\ns[/a/]\ns[/b/]\n\no[/] n[2]");
    EXPECT_TOKENS(Language::JavaScript, "/* a\n*/ / 2\n/* b\n*/ /re/.test(x)\nx = /* c\n*/ /re/",
                  "c[/* a]\nc[*/] o[/] n[2]\nc[/* b]\nc[*/] s[/re/] f[test]\no[=] c[/* c]\nc[*/] s[/re/]");
    // Whatever a line ends with, the next one starts in the same state: no run per line.
    CHECK(test_state_is_zero(lex_text(Language::JavaScript, SyntaxState{}, string_literal("x = a"))));
    CHECK(test_state_is_zero(lex_text(Language::JavaScript, SyntaxState{}, string_literal("x = a +"))));
    CHECK(test_state_is_zero(lex_text(Language::TypeScript, SyntaxState{}, string_literal("f(x)"))));
    CHECK(test_state_is_zero(lex_text(Language::TypeScript, SyntaxState{}, string_literal("`a${b}`"))));
    EXPECT_TOKENS(Language::JavaScript, "x = a // why\n\n  /* c */\n/ 2 / 3",
                  "o[=] c[// why]\n\nc[/* c */]\no[/] n[2] o[/] n[3]");
    EXPECT_TOKENS(Language::JavaScript, "x = a /* c\n d */ / 2 / 3", "o[=] c[/* c]\nc[ d */] o[/] n[2] o[/] n[3]");
    EXPECT_TOKENS(Language::JavaScript, "x = ( /* c\n d */ /re/ )", "o[=] c[/* c]\nc[ d */] s[/re/]");
    EXPECT_TOKENS(Language::JavaScript, "/re/", "s[/re/]");
    EXPECT_TOKENS(Language::JavaScript, "x = y / z // comment /", "o[=] o[/] c[// comment /]");
    EXPECT_TOKENS(Language::JavaScript, "x = { return: /a/, b: c / d }", "o[=] o[:] s[/a/] o[:] o[/]");
    // JSX closes an element with "</", which is never the start of a regular expression, and
    // neither is a '/' behind '}'.
    EXPECT_TOKENS(Language::JavaScript, "<div>{x}</div>", "o[<] o[>] o[<] o[/] o[>]");
    EXPECT_TOKENS(Language::JavaScript, "<Item key={id} {...props} /> <br/> <a b=\"c\" />",
                  "o[<] o[=] o[/] o[>] o[<] o[/] o[>] o[<] o[=] s[\"c\"] o[/] o[>]");
    EXPECT_TOKENS(Language::JavaScript, "<p>{used} / {total}</p>; x = {a: 1}.a / 2",
                  "o[<] o[>] o[/] o[<] o[/] o[>] o[=] o[:] n[1] o[/] n[2]");
}

static void test_javascript_templates() {
    EXPECT_TOKENS(Language::JavaScript, "`a${b}c`", "s[`a] e[${] e[}] s[c`]");
    EXPECT_TOKENS(Language::JavaScript, "`a\\`b\\${c}$d{e}` + 1", "s[`a] e[\\`] s[b] e[\\$] s[{c}$d{e}`] o[+] n[1]");
    EXPECT_TOKENS(Language::JavaScript, "`a${`b${c}d`}e`", "s[`a] e[${] s[`b] e[${] e[}] s[d`] e[}] s[e`]");
    EXPECT_TOKENS(Language::JavaScript, "`${ {a: {b: 1}}.a.b }` + 1", "s[`] e[${] o[:] o[:] n[1] e[}] s[`] o[+] n[1]");
    EXPECT_TOKENS(Language::JavaScript, "`${ f(function () { return `x${1}`; }) }`",
                  "s[`] e[${] f[f] k[function] k[return] s[`x] e[${] n[1] e[}] s[`] e[}] s[`]");
    EXPECT_TOKENS(Language::JavaScript, "`a\nb ${x\n+ 1} c\n` + 2",
                  "s[`a]\ns[b ] e[${]\no[+] n[1] e[}] s[ c]\ns[`] o[+] n[2]");
    EXPECT_TOKENS(Language::JavaScript, "`${ '}' + \"}\" + /}/ } // not a comment\n` // a comment",
                  "s[`] e[${] s['}'] o[+] s[\"}\"] o[+] s[/}/] e[}] s[ // not a comment]\ns[`] c[// a comment]");
    EXPECT_TOKENS(Language::JavaScript, "`${ /* }\n} */ 1 }` + 1", "s[`] e[${] c[/* }]\nc[} */] n[1] e[}] s[`] o[+] n[1]");
    EXPECT_TOKENS(Language::JavaScript, "`${ 'a\\\nb}' }` + 1", "s[`] e[${] s['a] e[\\]\ns[b}'] e[}] s[`] o[+] n[1]");
    EXPECT_TOKENS(Language::JavaScript, "tag`a` / 2; `${a}` / 2; `${ b / 2 }`",
                  "s[`a`] o[/] n[2] s[`] e[${] e[}] s[`] o[/] n[2] s[`] e[${] o[/] n[2] e[}] s[`]");
    EXPECT_TOKENS(Language::JavaScript, "`${ /re/ }` + `${\n/re/ }`",
                  "s[`] e[${] s[/re/] e[}] s[`] o[+] s[`] e[${]\ns[/re/] e[}] s[`]");
    EXPECT_TOKENS(Language::JavaScript, "`${ a // }\n} b` + `${ {a: 1}.a / 2 }` / 3",
                  "s[`] e[${] c[// }]\ne[}] s[ b`] o[+] s[`] e[${] o[:] n[1] o[/] n[2] e[}] s[`] o[/] n[3]");
    EXPECT_TOKENS(Language::JavaScript, "`${ xs.map(x => { return `<${x}>` }) }` + '${y}'",
                  "s[`] e[${] f[map] o[=>] k[return] s[`<] e[${] e[}] s[>`] e[}] s[`] o[+] s['${y}']");
    EXPECT_TOKENS_OPEN(Language::JavaScript, "`never closed\nlet x = '", "s[`never closed]\ns[let x = ']");
    EXPECT_TOKENS_OPEN(Language::JavaScript, "`${ never closed\nlet x", "s[`] e[${]\nk[let]");
    EXPECT_TOKENS(Language::JavaScript, "} } x = `a${1}` }", "o[=] s[`a] e[${] n[1] e[}] s[`]");

    EXPECT_CUT_ANYWHERE(Language::JavaScript, "/* a * / b */", 2, 11, " + 7", "o[+] n[7]");
    EXPECT_CUT_ANYWHERE(Language::JavaScript, "x /* a */", 4, 7, " / 7 / 2", "o[/] n[7] o[/] n[2]");
    EXPECT_CUT_ANYWHERE(Language::JavaScript, "x = /* a */", 6, 9, " /7/ ", "s[/7/]");
    // Not between '$' and '{': "${" must stand on one line to open an expression.
    EXPECT_CUT_ANYWHERE(Language::JavaScript, "`a ${ `b ${ c } d` } e`", 1, 3, " / 7 / 2", "o[/] n[7] o[/] n[2]");
    EXPECT_CUT_ANYWHERE(Language::JavaScript, "`a ${ `b ${ c } d` } e`", 5, 9, " / 7 / 2", "o[/] n[7] o[/] n[2]");
    EXPECT_CUT_ANYWHERE(Language::JavaScript, "`a ${ `b ${ c } d` } e`", 11, 22, " / 7 / 2", "o[/] n[7] o[/] n[2]");
    EXPECT_CUT_ANYWHERE(Language::JavaScript, "`${ {a: `${ {b: 1} }`} }`", 3, 9, " + 7", "o[+] n[7]");
    EXPECT_CUT_ANYWHERE(Language::JavaScript, "`${ {a: `${ {b: 1} }`} }`", 11, 24, " + 7", "o[+] n[7]");
}

static void test_typescript_tokens() {
    EXPECT_TOKENS(Language::TypeScript, "interface Foo { x: number; readonly y: string }",
                  "k[interface] o[:] t[number] k[readonly] o[:] t[string]");
    EXPECT_TOKENS(Language::TypeScript, "type A = keyof B; let type = 1; type.x; f(type)",
                  "k[type] o[=] k[keyof] k[let] o[=] n[1] f[f]");
    EXPECT_TOKENS(Language::TypeScript, "abstract class A implements B { private x: any; public constructor() {} }",
                  "k[abstract] k[class] k[implements] k[private] o[:] t[any] k[public] k[constructor]");
    EXPECT_TOKENS(Language::TypeScript, "declare module \"m\" { enum E { A } }\nnamespace N {}",
                  "k[declare] k[module] s[\"m\"] k[enum]\nk[namespace]");
    EXPECT_TOKENS(Language::TypeScript, "function f<T>(x: T): x is string { return x as unknown satisfies never }",
                  "k[function] f[f] o[<] o[>] o[:] o[:] k[is] t[string] k[return] k[as] t[unknown] k[satisfies] t[never]");
    EXPECT_TOKENS(Language::TypeScript, "const x = <T,>(y: T) => `a${y as string}` / 2",
                  "k[const] o[=] o[<] o[>] o[:] o[=>] s[`a] e[${] k[as] t[string] e[}] s[`] o[/] n[2]");
    EXPECT_TOKENS(Language::TypeScript, "x = y as any\n/ 2", "o[=] k[as] t[any]\no[/] n[2]");
    EXPECT_TOKENS(Language::TypeScript, "@Injectable() export class S {}", "p[@Injectable] k[export] k[class]");
}

static void test_line_ends_inside_lines() {
    EXPECT_TOKENS(Language::JavaScript, "'abc\rx = 1", "s['abc] o[=] n[1]");
    EXPECT_TOKENS(Language::JavaScript, "// c\rx = 1 // d\r\ny", "c[// c] o[=] n[1] c[// d]\n");
    EXPECT_TOKENS(Language::JavaScript, "// c\xE2\x80\xA8x = 1 // d\xE2\x80\xA9y = 'z\xE2\x80\xA8'",
                  "c[// c] o[=] n[1] c[// d] o[=] s['z] s[']");
    EXPECT_TOKENS(Language::JavaScript, "x = /re\xE2\x80\xA8/ 2", "o[=] s[/re] o[/] n[2]");
    EXPECT_TOKENS(Language::JavaScript, "'a\\\rb' + 1", "s['a] e[\\] s[b'] o[+] n[1]");
    // A template and a block comment go on, and U+2027 and U+202A are not line ends.
    EXPECT_TOKENS(Language::JavaScript,
                  "`a\rb\xE2\x80\xA8"
                  "c` /* d\re\xE2\x80\xA9"
                  "f */ 1",
                  "s[`a] s[b] s[c`] c[/* d] c[e] c[f */] n[1]");
    EXPECT_TOKENS(Language::JavaScript, "// c\xE2\x80\xA7x \xE2\x80\xAAy \xE2\x80 z \xE2",
                  "c[// c\xE2\x80\xA7x \xE2\x80\xAAy \xE2\x80 z \xE2]");
    EXPECT_TOKENS(Language::TypeScript, "// c\xE2\x80\xA8let x\r// d\rlet y", "c[// c] k[let] c[// d] k[let]");
    EXPECT_TOKENS(Language::Cpp, "// c\rint x; // d \\\rstill\r#define A \"b\rint y;",
                  "c[// c] t[int] c[// d \\] c[still] p[#define] s[\"b] t[int]");
    EXPECT_TOKENS(Language::Cpp, "// c\xE2\x80\xA8int x;", "c[// c\xE2\x80\xA8int x;]");
    EXPECT_TOKENS(Language::Python, "# c\rx = 'a\rz' # d", "c[# c] o[=] s['a] s[' # d]");
    EXPECT_TOKENS(Language::Python, "'''a\rb''' + 1 # c\xE2\x80\xA8x", "s['''a] s[b'''] o[+] n[1] c[# c\xE2\x80\xA8x]");
    // Go and Bash have no line end but the newline.
    EXPECT_TOKENS(Language::Go, "// c\rx := 1\xE2\x80\xA8", "c[// c\rx := 1\xE2\x80\xA8]");
    EXPECT_TOKENS(Language::Bash, "# c\rx=1\xE2\x80\xA8", "c[# c\rx=1\xE2\x80\xA8]");
}

static void test_bash_tokens() {
    EXPECT_TOKENS(Language::Bash, "echo \"hello $name\" 'single $x' $'ansi\\n\\x41'",
                  "s[\"hello ] v[$name] s[\"] s['single $x'] s[$'ansi] e[\\n] e[\\x41] s[']");
    EXPECT_TOKENS(Language::Bash, "if [ -f \"$x\" ]; then echo ok; fi", "k[if] s[\"] v[$x] s[\"] o[;] k[then] o[;] k[fi]");
    EXPECT_TOKENS(Language::Bash, "x=1; y+=2; export PATH=$PATH:/bin",
                  "v[x] o[=] o[;] v[y] o[+=] o[;] k[export] v[PATH] o[=] v[$PATH]");
    EXPECT_TOKENS(Language::Bash, "# comment\necho a # b\necho a#b $# ${#x}", "c[# comment]\nc[# b]\nv[$#] v[${#x}]");
    EXPECT_TOKENS(Language::Bash, "${x:-default} ${arr[@]} $1 $? $$ $@ $_x $ $%",
                  "v[${x:-default}] v[${arr[@]}] v[$1] v[$?] v[$$] v[$@] v[$_x]");
    EXPECT_TOKENS(Language::Bash, "echo $(ls -l) `date` $((1 + 2))", "e[$(] e[)] e[`] e[`] e[$((] n[1] o[+] n[2] e[))]");
    EXPECT_TOKENS(Language::Bash, "for i in 1 2 3; do echo $i; done",
                  "k[for] k[in] n[1] n[2] n[3] o[;] k[do] v[$i] o[;] k[done]");
    EXPECT_TOKENS(Language::Bash, "function foo { echo; }\nfoo() { :; }\nmy-func.x() { :; }",
                  "k[function] f[foo] o[;]\nf[foo] o[;]\nf[my-func.x] o[;]");
    EXPECT_TOKENS(Language::Bash, "case $x in a) echo;; *) ;; esac", "k[case] v[$x] k[in] o[;;] o[;;] k[esac]");
    EXPECT_TOKENS(Language::Bash, "while read -r line; do :; done < \"$file\" 2>&1 >> log",
                  "k[while] o[;] k[do] o[;] k[done] o[<] s[\"] v[$file] s[\"] n[2] o[>&] n[1] o[>>]");
    EXPECT_TOKENS(Language::Bash, "for ((i = 0; i < 10; i++)); do :; done",
                  "k[for] o[((] o[=] n[0] o[<] n[10] o[++] o[))] o[;] k[do] o[;] k[done]");
    EXPECT_TOKENS(Language::Bash, "(( x = 16#FF + 2 )) && echo", "o[((] o[=] n[16#FF] o[+] n[2] o[))] o[&&]");
    EXPECT_TOKENS(Language::Bash, "a=$((1<<2)); cat <<< \"here $x\"",
                  "v[a] o[=] e[$((] n[1] o[<<] n[2] e[))] o[;] o[<<<] s[\"here ] v[$x] s[\"]");
    EXPECT_TOKENS(Language::Bash, "echo \\$x \\\" \\\\ 'a'\\''b' \\# c",
                  "e[\\$] e[\\\"] e[\\\\] s['a'] e[\\'] s['b'] e[\\#]");
    // Words are keywords only where a command starts.
    EXPECT_TOKENS(Language::Bash, "echo if then done; ifx; x.if; ! if a; then b; fi",
                  "o[;] o[;] o[;] k[if] o[;] k[then] o[;] k[fi]");
    EXPECT_TOKENS(Language::Bash, "x=( a b ); arr=($(ls)); f() ( exit ); if",
                  "v[x] o[=] o[;] v[arr] o[=] e[$(] e[)] o[;] f[f] k[exit] o[;] k[if]");
    EXPECT_TOKENS(Language::Bash, "[[ $x =~ ^(a|b)$ ]] && y=$([[ $x =~ ^(a|b)$ ]]); if",
                  "v[$x] o[|] o[&&] v[y] o[=] e[$(] v[$x] o[|] e[)] o[;] k[if]");
    EXPECT_TOKENS(Language::Bash, "function f() { :; }; if", "k[function] f[f] o[;] o[;] k[if]");
    EXPECT_TOKENS(Language::Bash, "main () {\n  echo main ()\n}\ng  () { :; }", "f[main]\n\n\no[;]");
    EXPECT_TOKENS(Language::Bash, "a=$(echo ')' \\) \")\"); if", "v[a] o[=] e[$(] s[')'] e[\\)] s[\")\"] e[)] o[;] k[if]");
    EXPECT_TOKENS(Language::Bash, "echo ${x:-\"}\"} \"$((1+2)) ${y:-$'z'}\"; if",
                  "v[${x:-] s[\"}\"] v[}] s[\"] e[$((] n[1] o[+] n[2] e[))] s[ ] v[${y:-] v[$] v['z'}] s[\"] o[;] k[if]");
    // A comment in a backtick substitution ends with the substitution; in "$(" it has the line.
    EXPECT_TOKENS(Language::Bash, "x=`echo a # b` ; if\ny=\"`# c`\" ; if",
                  "v[x] o[=] e[`] c[# b] e[`] o[;] k[if]\nv[y] o[=] s[\"] e[`] c[# c] e[`] s[\"] o[;] k[if]");
    EXPECT_TOKENS(Language::Bash, "x=`echo a # b\n` ; if", "v[x] o[=] e[`] c[# b]\ne[`] o[;] k[if]");
    EXPECT_TOKENS(Language::Bash, "x=$(echo a # b) ; if\n) ; if", "v[x] o[=] e[$(] c[# b) ; if]\ne[)] o[;] k[if]");
    EXPECT_TOKENS(Language::Bash, "", "");
}

static void test_bash_nesting() {
    EXPECT_TOKENS(Language::Bash, "echo \"a \\$x \\\" \\\\ \\n $(echo \"b $(c \"d\")\") e\"",
                  "s[\"a ] e[\\$] s[x ] e[\\\"] s[ ] e[\\\\] s[ \\n ] e[$(] s[\"b ] e[$(] s[\"d\"] e[)] s[\"] e[)] s[ e\"]");
    EXPECT_TOKENS(Language::Bash, "\"${x:-\"y $z\"}\" '${x}'", "s[\"] v[${x:-] s[\"y ] v[$z] s[\"] v[}] s[\"] s['${x}']");
    // Inside double quotes a single quote is text, also in a parameter expansion.
    EXPECT_TOKENS(Language::Bash, "echo \"it's ${x:-'q'}\" ${y:-'q}'} z",
                  "s[\"it's ] v[${x:-'q'}] s[\"] v[${y:-] s['q}'] v[}]");
    EXPECT_TOKENS(Language::Bash, "echo \"`echo \"a\"` b\" `echo \\`c\\``",
                  "s[\"] e[`] s[\"a\"] e[`] s[ b\"] e[`] e[\\`] e[\\`] e[`]");
    EXPECT_TOKENS(Language::Bash, "echo \"a\nb $x\n\" c", "s[\"a]\ns[b ] v[$x]\ns[\"]");
    EXPECT_TOKENS(Language::Bash, "echo 'a\n# b $x \\\n' c", "s['a]\ns[# b $x \\]\ns[']");
    EXPECT_TOKENS(Language::Bash, "echo $'a\n\\'b\\n\n' c", "s[$'a]\ne[\\'] s[b] e[\\n]\ns[']");
    EXPECT_TOKENS(Language::Bash, "x=`echo a\nb` c", "v[x] o[=] e[`]\ne[`]");
    EXPECT_TOKENS(Language::Bash, "echo $(\n# comment )\nls) x\nif", "e[$(]\nc[# comment )]\ne[)]\nk[if]");
    EXPECT_TOKENS(Language::Bash, "echo ${x:-\nabc} y\nif", "v[${x:-]\nv[abc}]\nk[if]");
    EXPECT_TOKENS(Language::Bash, "echo $((1 +\n(2 * 3) )) x", "e[$((] n[1] o[+]\nn[2] o[*] n[3] e[))]");
    // "$((" that turns out to be a substitution around a subshell.
    EXPECT_TOKENS(Language::Bash, "x=$( (a; b) | c ); if", "v[x] o[=] e[$(] o[;] o[|] e[)] o[;] k[if]");
    EXPECT_TOKENS(Language::Bash, "x=$((a; b) | c); if", "v[x] o[=] e[$((] o[|] e[)] o[;] k[if]");
    EXPECT_TOKENS(Language::Bash, "((a; b) | c); if", "o[((] o[|] o[;] k[if]");
    // The ')' of a case pattern does not close the substitution the case stands in.
    EXPECT_TOKENS(Language::Bash, "x=$(case $y in a) echo 1;; (b) echo 2;; esac)\nif",
                  "v[x] o[=] e[$(] k[case] v[$y] k[in] n[1] o[;;] n[2] o[;;] k[esac] e[)]\nk[if]");
    EXPECT_TOKENS(Language::Bash, "x=$(\ncase $y in\na) echo 1;;\nesac\n)\nif",
                  "v[x] o[=] e[$(]\nk[case] v[$y] k[in]\nn[1] o[;;]\nk[esac]\ne[)]\nk[if]");
    // A '$' that starts nothing is a piece of the text around it, and "$'" is no string in quotes.
    EXPECT_TOKENS(Language::Bash, "echo \"a $ b $'c' ${d:-$}\" $ ; if",
                  "s[\"a ] s[$] s[ b ] s[$] s['c' ] v[${d:-] v[$] v[}] s[\"] o[;] k[if]");
    EXPECT_TOKENS_OPEN(Language::Bash, "echo \"never closed\nif '", "s[\"never closed]\ns[if ']");
    EXPECT_TOKENS_OPEN(Language::Bash, "echo $(never closed\nif", "e[$(]\nk[if]");
    EXPECT_TOKENS(Language::Bash, ") } ; if", "o[;] k[if]");
    // A line that continues a command does not start with a command, unless the command was complete.
    EXPECT_TOKENS(Language::Bash, "echo a \\\n  if done \\\n  case\nif", "e[\\]\ne[\\]\n\nk[if]");
    EXPECT_TOKENS(Language::Bash, "a && \\\n  if b; then \\\n  exit; fi",
                  "o[&&] e[\\]\nk[if] o[;] k[then] e[\\]\nk[exit] o[;] k[fi]");
    EXPECT_TOKENS(Language::Bash, "x=$(echo \\\n  case)\nif", "v[x] o[=] e[$(] e[\\]\ne[)]\nk[if]");
    EXPECT_TOKENS(Language::Bash, "echo a # b \\\nif", "c[# b \\]\nk[if]");

    EXPECT_CUT_ANYWHERE(Language::Bash, "'a \" $x \\ b'", 1, 11, " ; if", "o[;] k[if]");
    // Not between '$' and what follows it: the two open a construct only on one line.
    EXPECT_CUT_ANYWHERE(Language::Bash, "\"a $(echo \"b ${c:-d} e\") f\"", 1, 3, " ; if", "o[;] k[if]");
    EXPECT_CUT_ANYWHERE(Language::Bash, "\"a $(echo \"b ${c:-d} e\") f\"", 5, 13, " ; if", "o[;] k[if]");
    EXPECT_CUT_ANYWHERE(Language::Bash, "\"a $(echo \"b ${c:-d} e\") f\"", 15, 26, " ; if", "o[;] k[if]");
    EXPECT_CUT_ANYWHERE(Language::Bash, "x=$(( (1 + 2) * 3 ))", 5, 18, " ; if", "o[;] k[if]");
    EXPECT_CUT_ANYWHERE(Language::Bash, "x=`a \"b\" 'c'`", 3, 12, " ; if", "o[;] k[if]");
}

static void test_bash_here_documents() {
    EXPECT_TOKENS(Language::Bash, "cat <<EOF\nhello $x ${y} $(z) \\$q `w`\nEOF\nif",
                  "o[<<] s[EOF]\ns[hello ] v[$x] s[ ] v[${y}] s[ ] e[$(] e[)] s[ ] e[\\$] s[q ] e[`] e[`]\ns[EOF]\nk[if]");
    EXPECT_TOKENS(Language::Bash, "cat << EOF\n'a' \"b\" # c\nEOF\nif", "o[<<] s[EOF]\ns['a' \"b\" # c]\ns[EOF]\nk[if]");
    // A delimiter with any quoting in it makes the body plain text.
    EXPECT_TOKENS(Language::Bash, "cat <<'EOF'\n$x `y`\nEOF\nif", "o[<<] s['EOF']\ns[$x `y`]\ns[EOF]\nk[if]");
    EXPECT_TOKENS(Language::Bash, "cat <<\"E F\"\n$x\nE F\nif", "o[<<] s[\"E F\"]\ns[$x]\ns[E F]\nk[if]");
    EXPECT_TOKENS(Language::Bash, "cat <<\\EOF\n$x\nEOF\nif", "o[<<] s[\\EOF]\ns[$x]\ns[EOF]\nk[if]");
    EXPECT_TOKENS(Language::Bash, "cat <<E\"O\"F\n$x\nEOF\nif", "o[<<] s[E\"O\"F]\ns[$x]\ns[EOF]\nk[if]");
    EXPECT_TOKENS(Language::Bash, "cat <<''\n$x\n\nif", "o[<<] s['']\ns[$x]\n\nk[if]");
    // "<<-" lets tab characters stand in front of the delimiter; "<<" does not.
    EXPECT_TOKENS(Language::Bash, "cat <<-EOF\n\tbody\n \tEOF\n\t\tEOF\nif",
                  "o[<<-] s[EOF]\ns[\tbody]\ns[ \tEOF]\ns[\t\tEOF]\nk[if]");
    EXPECT_TOKENS(Language::Bash, "cat <<EOF\n\tEOF\nEOF\nif", "o[<<] s[EOF]\ns[\tEOF]\ns[EOF]\nk[if]");
    // The delimiter ends the body only when it is alone on its line.
    EXPECT_TOKENS(Language::Bash, "cat <<EOF\n EOF\nEOF \nEOFX\nXEOF\nEO\nEOF\nif",
                  "o[<<] s[EOF]\ns[ EOF]\ns[EOF ]\ns[EOFX]\ns[XEOF]\ns[EO]\ns[EOF]\nk[if]");
    // Several on one line follow each other; of more than two the first and the last are told apart.
    EXPECT_TOKENS(Language::Bash, "cat <<A <<-'B' ; echo\na $x\nA\n\tb $x\n\tB\nif",
                  "o[<<] s[A] o[<<-] s['B'] o[;]\ns[a ] v[$x]\ns[A]\ns[\tb $x]\ns[\tB]\nk[if]");
    EXPECT_TOKENS(Language::Bash, "cat <<A <<B <<C\na\nA\nb\nB\nc\nC\nif",
                  "o[<<] s[A] o[<<] s[B] o[<<] s[C]\ns[a]\ns[A]\ns[b]\ns[B]\ns[c]\ns[C]\nk[if]");
    // Inside more than two levels there is room for one delimiter only: the last.
    EXPECT_TOKENS(
        Language::Bash, "x=\"$(echo \"$(cat <<A <<B\na\nA\nb\nB\n)\")\" ; if",
        "v[x] o[=] s[\"] e[$(] s[\"] e[$(] o[<<] s[A] o[<<] s[B]\ns[a]\ns[A]\ns[b]\ns[B]\ne[)] s[\"] e[)] s[\"] o[;] k[if]");
    EXPECT_TOKENS(Language::Bash, "x=$(echo \"$(cat <<A <<B\na\nA\nb\nB\n)\") ; if",
                  "v[x] o[=] e[$(] s[\"] e[$(] o[<<] s[A] o[<<] s[B]\ns[a]\ns[A]\ns[b]\ns[B]\ne[)] s[\"] e[)] o[;] k[if]");
    EXPECT_TOKENS(Language::Bash, "x=$(cat <<A <<B\na $y\nA\nb\nB\n) ; if",
                  "v[x] o[=] e[$(] o[<<] s[A] o[<<] s[B]\ns[a ] v[$y]\ns[A]\ns[b]\ns[B]\ne[)] o[;] k[if]");
    EXPECT_TOKENS_OPEN(Language::Bash, "cat <<A <<B\na\nB\nA\nif", "o[<<] s[A] o[<<] s[B]\ns[a]\ns[B]\ns[A]\ns[if]");
    // The body starts behind the line end that ends the command, not behind one inside a quote or
    // behind a backslash.
    EXPECT_TOKENS(Language::Bash, "cat <<EOF | grep x; echo \"a\nb\" c\nbody\nEOF\nif",
                  "o[<<] s[EOF] o[|] o[;] s[\"a]\ns[b\"]\ns[body]\ns[EOF]\nk[if]");
    EXPECT_TOKENS(Language::Bash, "cat <<EOF \\\n  if\nbody\nEOF\nif", "o[<<] s[EOF] e[\\]\n\ns[body]\ns[EOF]\nk[if]");
    EXPECT_TOKENS(Language::Bash, "x=$(cat <<EOF\nbody )\nEOF\n) ; if",
                  "v[x] o[=] e[$(] o[<<] s[EOF]\ns[body )]\ns[EOF]\ne[)] o[;] k[if]");
    EXPECT_TOKENS(Language::Bash, "echo \"$(cat <<EOF\nbody \"\nEOF\n)\" ; if",
                  "s[\"] e[$(] o[<<] s[EOF]\ns[body \"]\ns[EOF]\ne[)] s[\"] o[;] k[if]");
    // What opens in a body line ends with the line.
    EXPECT_TOKENS(Language::Bash, "cat <<EOF\n$(unclosed \"x\n${y\n`z\nEOF\nif",
                  "o[<<] s[EOF]\ne[$(] s[\"x]\nv[${y]\ne[`]\ns[EOF]\nk[if]");
    EXPECT_TOKENS(Language::Bash, "cat <<EOF\n$(cat <<X)\nX\nEOF\nif",
                  "o[<<] s[EOF]\ne[$(] o[<<] s[X] e[)]\ns[X]\ns[EOF]\nk[if]");
    EXPECT_TOKENS_OPEN(Language::Bash, "cat <<EOF\nbody\nEOF2", "o[<<] s[EOF]\ns[body]\ns[EOF2]");
    EXPECT_TOKENS(Language::Bash, "cat <<\nif", "o[<<]\nk[if]");
    EXPECT_TOKENS(Language::Bash, "cat <<EOF # c\n# not a comment\nEOF\n# c",
                  "o[<<] s[EOF] c[# c]\ns[# not a comment]\ns[EOF]\nc[# c]");
    // "UQMKCA" and "umbaaaa" have the same delimiter hash: a line of another size is not the end.
    EXPECT_TOKENS(Language::Bash, "cat <<UQMKCA\numbaaaa\nUQMKCA\nif", "o[<<] s[UQMKCA]\ns[umbaaaa]\ns[UQMKCA]\nk[if]");
    EXPECT_TOKENS(Language::Bash, "cat <<umbaaaa\nUQMKCA\numbaaaa\nif", "o[<<] s[umbaaaa]\ns[UQMKCA]\ns[umbaaaa]\nk[if]");

    // A state that no line leaves: two here-documents and more levels than leave room for the
    // second. Its bytes are then levels and nothing else, and the first here-document still ends
    // at its own delimiter.
    SyntaxState crowded = lex_text(Language::Bash, SyntaxState{}, string_literal("cat <<AB <<CD"));
    crowded.context_depth = 3;
    crowded.contexts[0] = crowded.contexts[1] = 4;
    expect_tokens_from(Language::Bash, crowded, string_literal("x\nAB\nif"), string_literal("s[x]\ns[AB]\nk[if]"),
                       EndState::NotZero, __FILE__, __LINE__);
}

// The lookahead no lexer exceeds: a token that ends this far in front of the end of a part of a
// line is the same token when the whole line is lexed.
constexpr uint32_t PREFIX_LOOKAHEAD_LIMIT = 16;

static bool tokens_equal(const Token *a, const Token *b) {
    return a->start_offset == b->start_offset && a->end_offset == b->end_offset && a->kind == b->kind;
}

// Lexes the first `prefix_size` bytes of `line` and compares with test_lexer.tokens, which hold
// the tokens of the whole line lexed from the same state.
static bool prefix_is_compatible(Language language, SyntaxState state, String line, uint32_t prefix_size) {
    uint32_t full_count = test_lexer.token_count;
    uint64_t used_size_before = test_lexer.arena.used_size;
    String prefix = test_exact_copy(string_slice(line, 0, prefix_size), &test_lexer.arena);
    uint32_t prefix_count = 0;
    syntax_lex_line(language, state, prefix, test_lexer.other_tokens, TEST_TOKEN_CAPACITY, &prefix_count);
    bool is_compatible = test_tokens_are_valid(test_lexer.other_tokens, prefix_count, prefix_size);
    uint32_t settled_count = 0;
    while (settled_count < prefix_count &&
           test_lexer.other_tokens[settled_count].end_offset + PREFIX_LOOKAHEAD_LIMIT <= prefix_size) {
        if (settled_count >= full_count ||
            !tokens_equal(&test_lexer.other_tokens[settled_count], &test_lexer.tokens[settled_count])) {
            is_compatible = false;
        }
        settled_count += 1;
    }
    // And the whole line has no settled token there that the prefix lacks.
    if (settled_count < full_count && settled_count == prefix_count &&
        test_lexer.tokens[settled_count].end_offset + PREFIX_LOOKAHEAD_LIMIT <= prefix_size) {
        is_compatible = false;
    }
    arena_rewind(&test_lexer.arena, used_size_before);
    return is_compatible;
}

static const Language ALL_LANGUAGES[] = {Language::PlainText, Language::Cpp,        Language::Python,    Language::Bash,
                                         Language::Go,        Language::JavaScript, Language::TypeScript};

static void print_string_escaped(String text) {
    for (uint64_t index = 0; index < text.size; index += 1) {
        uint8_t byte = text.data[index];
        if (byte >= 0x20 && byte < 0x7F && byte != '\\') {
            fputc(byte, stderr);
        } else {
            fprintf(stderr, "\\x%02X", byte);
        }
    }
    fputc('\n', stderr);
}

// Lexes `line` with every property checked, including prefixes of `prefix_count` random sizes.
// Reports the line when a property does not hold. Returns the state behind the line.
static SyntaxState lex_checked(Language language, SyntaxState state, String line, uint32_t prefix_count,
                               uint64_t *random_state, uint64_t seed, uint64_t round) {
    uint64_t violation_count_before = test_lexer.violation_count;
    SyntaxState end_state = test_lex(&test_lexer, language, state, line);
    bool is_right = test_lexer.violation_count == violation_count_before;
    if (language == Language::PlainText && (test_lexer.token_count != 0 || !test_state_is_zero(end_state))) is_right = false;
    uint32_t lexed_size = (uint32_t)minimum<uint64_t>(line.size, SYNTAX_LINE_SIZE_LIMIT);
    for (uint32_t index = 0; index < prefix_count && is_right && lexed_size > 0; index += 1) {
        uint32_t prefix_size = (uint32_t)(random_next(random_state) % lexed_size);
        if (!prefix_is_compatible(language, state, line, prefix_size)) {
            is_right = false;
            fprintf(stderr, "  prefix of %u bytes is not compatible\n", prefix_size);
        }
    }
    test_check_count += 1;
    if (!is_right) {
        test_report_failure("every property of syntax_lex_line holds", __FILE__, __LINE__);
        fprintf(stderr, "  language %.*s, seed %llu, round %llu, start state mode %u depth %u, line: ",
                (int)language_name(language).size, (const char *)language_name(language).data, (unsigned long long)seed,
                (unsigned long long)round, state.mode, state.context_depth);
        print_string_escaped(string_slice(line, 0, 400));
    }
    return end_state;
}

static void test_adversarial_documents() {
    uint64_t seed_count = memory_is_guarded() ? 8 : 40;
    uint64_t line_count = memory_is_guarded() ? 500 : 2000;
    Arena arena = arena_create(1 << 20);
    for (Language language : ALL_LANGUAGES) {
        for (uint64_t seed = 1; seed <= seed_count; seed += 1) {
            uint64_t random_state = seed * 7919 + (uint64_t)language;
            SyntaxState state = {};
            uint32_t fragment_limit = seed % 4 == 0 ? 60 : 12;
            for (uint64_t round = 0; round < line_count; round += 1) {
                StringBuilder line = string_builder_create(4096, &arena);
                test_append_adversarial_line(&random_state, fragment_limit, &line);
                state = lex_checked(language, state, string_builder_string(&line), 2, &random_state, seed, round);
                arena_rewind(&arena, 0);
            }
        }
    }
    arena_destroy(&arena);
}

// Random bytes, NUL and invalid UTF-8 among them, from random states: whatever a SyntaxState holds,
// a lexer reads only the line and writes only the tokens.
static void test_random_bytes_and_states() {
    uint64_t round_count = memory_is_guarded() ? 3000 : 20000;
    Arena arena = arena_create(1 << 20);
    for (Language language : ALL_LANGUAGES) {
        uint64_t seed = 1000 + (uint64_t)language;
        uint64_t random_state = seed;
        SyntaxState state = {};
        for (uint64_t round = 0; round < round_count; round += 1) {
            uint64_t size = random_next(&random_state) % 200;
            uint8_t *bytes = arena_allocate(&arena, size + 1, 1);
            // Half of the rounds draw from few byte values, so that delimiters meet.
            bool is_dense = random_next(&random_state) % 2 == 0;
            for (uint64_t index = 0; index < size; index += 1) {
                uint64_t value = random_next(&random_state);
                bytes[index] = is_dense ? (uint8_t)"\"'`/*\\${}()#<\n \0\xE2\x80\xA8\r-EOF"[value % 24] : (uint8_t)value;
                if (bytes[index] == '\n') bytes[index] = ' ';
            }
            if (round % 3 == 0) {
                uint64_t words[2] = {random_next(&random_state), random_next(&random_state)};
                memcpy(&state, words, sizeof(state));
            }
            state = lex_checked(language, state, String{bytes, size}, 2, &random_state, seed, round);
            arena_rewind(&arena, 0);
        }
    }
    arena_destroy(&arena);
}

// `pattern` repeated until the text has exactly `size` bytes; the last repetition may be cut.
static String repeat_pattern(String pattern, uint64_t size, Arena *arena) {
    uint8_t *bytes = arena_allocate(arena, maximum<uint64_t>(size, 1), 1);
    ASSERT(bytes != nullptr);
    for (uint64_t index = 0; index < size; index += 1) bytes[index] = pattern.data[index % pattern.size];
    return String{bytes, size};
}

static void test_line_size_limit() {
    Arena arena = arena_create(8 << 20);
    Token *limit_tokens = arena_allocate_array<Token>(&arena, TEST_TOKEN_CAPACITY);
    ASSERT(limit_tokens != nullptr);
    uint64_t round_count = memory_is_guarded() ? 2 : 12;
    for (Language language : ALL_LANGUAGES) {
        uint64_t seed = 2000 + (uint64_t)language;
        uint64_t random_state = seed;
        SyntaxState state = {};
        for (uint64_t round = 0; round < round_count; round += 1) {
            uint64_t used_size_before = arena.used_size;
            StringBuilder line = string_builder_create(SYNTAX_LINE_SIZE_LIMIT + 5000, &arena);
            while (line.size < SYNTAX_LINE_SIZE_LIMIT + 4000) test_append_adversarial_line(&random_state, 12, &line);
            String text = string_builder_string(&line);
            SyntaxState end_state = lex_checked(language, state, text, 1, &random_state, seed, round);
            // The same as the first SYNTAX_LINE_SIZE_LIMIT bytes alone.
            uint32_t limit_count = 0;
            SyntaxState limit_state = syntax_lex_line(language, state, string_slice(text, 0, SYNTAX_LINE_SIZE_LIMIT),
                                                      limit_tokens, TEST_TOKEN_CAPACITY, &limit_count);
            bool is_same = test_states_equal(limit_state, end_state) && limit_count == test_lexer.token_count;
            for (uint32_t index = 0; is_same && index < limit_count; index += 1) {
                is_same = tokens_equal(&limit_tokens[index], &test_lexer.tokens[index]);
            }
            CHECK(is_same);
            if (!is_same)
                fprintf(stderr, "  language %u, seed %llu, round %llu\n", (uint32_t)language, (unsigned long long)seed,
                        (unsigned long long)round);
            state = end_state;
            arena_rewind(&arena, used_size_before);
        }
    }
    // A construct that would open across the limit does not open.
    String straddling = repeat_pattern(string_literal(" "), SYNTAX_LINE_SIZE_LIMIT + 2, &arena);
    uint8_t *bytes = (uint8_t *)straddling.data;
    bytes[SYNTAX_LINE_SIZE_LIMIT - 1] = '/';
    bytes[SYNTAX_LINE_SIZE_LIMIT] = '*';
    CHECK(test_state_is_zero(test_lex(&test_lexer, Language::Cpp, SyntaxState{}, straddling)));
    bytes[SYNTAX_LINE_SIZE_LIMIT - 2] = '/';
    bytes[SYNTAX_LINE_SIZE_LIMIT - 1] = '*';
    CHECK(!test_state_is_zero(test_lex(&test_lexer, Language::Cpp, SyntaxState{}, straddling)));
    CHECK(test_lexer.token_count == 1 && test_lexer.tokens[0].start_offset == SYNTAX_LINE_SIZE_LIMIT - 2 &&
          test_lexer.tokens[0].end_offset == SYNTAX_LINE_SIZE_LIMIT);
    bytes[SYNTAX_LINE_SIZE_LIMIT - 2] = ' ';
    bytes[SYNTAX_LINE_SIZE_LIMIT - 1] = '`';
    CHECK(!test_state_is_zero(test_lex(&test_lexer, Language::Go, SyntaxState{}, straddling)));
    bytes[SYNTAX_LINE_SIZE_LIMIT - 1] = ' ';
    bytes[SYNTAX_LINE_SIZE_LIMIT] = '`';
    CHECK(test_state_is_zero(test_lex(&test_lexer, Language::Go, SyntaxState{}, straddling)));
    CHECK(test_lexer.token_count == 0);
    arena_destroy(&arena);
}

// A quadratic lexer needs seconds for a line of SYNTAX_LINE_SIZE_LIMIT bytes; a linear one, even
// in a build with sanitizers on a busy machine, a few milliseconds.
constexpr uint64_t LINE_TIME_LIMIT_NANOSECONDS = 400ull * 1000 * 1000;

struct WorstSpeed {
    double megabytes_per_second;
    String pattern;
    bool is_from_open_state;
};

static WorstSpeed worst_speeds[(uint32_t)Language::Count];

static double megabytes_per_second(uint64_t size, uint64_t nanoseconds) {
    return (double)size * 1000.0 / (double)maximum<uint64_t>(nanoseconds, 1);
}

// Lexes a line of SYNTAX_LINE_SIZE_LIMIT bytes of `pattern` in every language, from the all-zero
// state and from the state the line itself leaves behind, checks every property and the time.
static void lex_pathological_line(String pattern, Arena *arena) {
    uint64_t used_size_before = arena->used_size;
    String line = repeat_pattern(pattern, SYNTAX_LINE_SIZE_LIMIT, arena);
    for (Language language : ALL_LANGUAGES) {
        uint64_t random_state = pattern.size * 131 + pattern.data[0];
        SyntaxState state = {};
        for (uint32_t pass = 0; pass < 2; pass += 1) {
            SyntaxState end_state = lex_checked(language, state, line, 1, &random_state, pattern.data[0], pass);
            uint32_t token_count = 0;
            TestTimes start = test_times_now();
            syntax_lex_line(language, state, line, test_lexer.tokens, TEST_TOKEN_CAPACITY, &token_count);
            TestTimes tokens_times = test_times_since(start);
            start = test_times_now();
            syntax_lex_line(language, state, line, nullptr, 0, &token_count);
            TestTimes state_times = test_times_since(start);
            uint64_t tokens_time = tokens_times.clock_nanoseconds;
            uint64_t state_time = state_times.clock_nanoseconds;
            CHECK(tokens_times.thread_nanoseconds < LINE_TIME_LIMIT_NANOSECONDS &&
                  state_times.thread_nanoseconds < LINE_TIME_LIMIT_NANOSECONDS);
            double speed = megabytes_per_second(line.size, maximum(tokens_time, state_time));
            WorstSpeed *worst = &worst_speeds[(uint32_t)language];
            if (language != Language::PlainText && (worst->pattern.size == 0 || speed < worst->megabytes_per_second)) {
                *worst = WorstSpeed{speed, pattern, pass == 1};
            }
            state = end_state;
        }
    }
    arena_rewind(arena, used_size_before);
}

static void test_repeated_character_lines() {
    Arena arena = arena_create(1 << 20);
    static const String CHARACTERS[] = {
        TEST_FRAGMENT("\""), TEST_FRAGMENT("'"),    TEST_FRAGMENT("`"), TEST_FRAGMENT("/"),  TEST_FRAGMENT("*"),
        TEST_FRAGMENT("\\"), TEST_FRAGMENT("$"),    TEST_FRAGMENT("{"), TEST_FRAGMENT("("),  TEST_FRAGMENT("#"),
        TEST_FRAGMENT("<"),  TEST_FRAGMENT("}"),    TEST_FRAGMENT(")"), TEST_FRAGMENT("a"),  TEST_FRAGMENT("1"),
        TEST_FRAGMENT(" "),  TEST_FRAGMENT("."),    TEST_FRAGMENT("="), TEST_FRAGMENT("\0"), TEST_FRAGMENT("\xE2"),
        TEST_FRAGMENT("\r"), TEST_FRAGMENT("\x80"), TEST_FRAGMENT("["), TEST_FRAGMENT("@")};
    for (String character : CHARACTERS) lex_pathological_line(character, &arena);
    arena_destroy(&arena);
}

static void test_repeated_sequence_lines() {
    Arena arena = arena_create(1 << 20);
    static const String SEQUENCES[] = {
        TEST_FRAGMENT("/*"),
        TEST_FRAGMENT("*/"),
        TEST_FRAGMENT("\"\\"),
        TEST_FRAGMENT("${"),
        TEST_FRAGMENT("<<"),
        TEST_FRAGMENT("$("),
        TEST_FRAGMENT("`$"),
        TEST_FRAGMENT("\\\""),
        TEST_FRAGMENT("))"),
        TEST_FRAGMENT("'\""),
        TEST_FRAGMENT("{}"),
        TEST_FRAGMENT("}{"),
        TEST_FRAGMENT("R\""),
        TEST_FRAGMENT(")\""),
        TEST_FRAGMENT("`${"),
        TEST_FRAGMENT("$(("),
        TEST_FRAGMENT("\"\"\"'"),
        TEST_FRAGMENT("<<E "),
        TEST_FRAGMENT("\\u{"),
        TEST_FRAGMENT("<< "),
        TEST_FRAGMENT("/ "),
        TEST_FRAGMENT("a("),
        TEST_FRAGMENT("f\"{"),
        TEST_FRAGMENT("R\"x(y"),
        TEST_FRAGMENT(")x"),
        TEST_FRAGMENT("\"$("),
        TEST_FRAGMENT("\r\\"),
        TEST_FRAGMENT("\xE2\x80\xA8'"),
        TEST_FRAGMENT("1."),
        TEST_FRAGMENT("\xE2\x80"),
        TEST_FRAGMENT("case "),
        TEST_FRAGMENT("# "),
        TEST_FRAGMENT("/["),
        TEST_FRAGMENT("x=1 "),
        TEST_FRAGMENT("\t\t\tE"),
        TEST_FRAGMENT("f'{f\"{"),
        TEST_FRAGMENT("{f'{"),
        TEST_FRAGMENT("{'"),
        TEST_FRAGMENT("f'{x:}'"),
        TEST_FRAGMENT("{x:"),
        TEST_FRAGMENT("f\"\"\"{f'''{f\"{f'{"),
        TEST_FRAGMENT("{\"\"\""),
        TEST_FRAGMENT("f'{a}"),
        TEST_FRAGMENT("{f\"{f'"),
        TEST_FRAGMENT("\\N{a"),
    };
    for (String sequence : SEQUENCES) lex_pathological_line(sequence, &arena);
    arena_destroy(&arena);
}

// `opener` `count` times, then `closer` `count` times, each on its own line when `is_one_per_line`.
static SyntaxState lex_levels(Language language, String opener, String closer, uint32_t count, bool is_one_per_line,
                              Arena *arena) {
    uint64_t used_size_before = arena->used_size;
    uint64_t random_state = count;
    SyntaxState state = {};
    if (is_one_per_line) {
        for (uint32_t index = 0; index < count; index += 1)
            state = lex_checked(language, state, opener, 1, &random_state, count, index);
        for (uint32_t index = 0; index < count; index += 1)
            state = lex_checked(language, state, closer, 1, &random_state, count, index);
    } else {
        state = lex_checked(language, state, repeat_pattern(opener, opener.size * count, arena), 1, &random_state, count, 0);
        state = lex_checked(language, state, repeat_pattern(closer, closer.size * count, arena), 1, &random_state, count, 1);
    }
    arena_rewind(arena, used_size_before);
    return state;
}

static void test_unclosed_levels() {
    Arena arena = arena_create(1 << 20);
    struct Levels {
        String opener;
        String closer;
    };
    static const Levels LEVELS[] = {
        {TEST_FRAGMENT("`${"), TEST_FRAGMENT("}`")},   {TEST_FRAGMENT("$("), TEST_FRAGMENT(")")},
        {TEST_FRAGMENT("${"), TEST_FRAGMENT("}")},     {TEST_FRAGMENT("\"$("), TEST_FRAGMENT(")\"")},
        {TEST_FRAGMENT("$(("), TEST_FRAGMENT("))")},   {TEST_FRAGMENT("(("), TEST_FRAGMENT("))")},
        {TEST_FRAGMENT("{"), TEST_FRAGMENT("}")},      {TEST_FRAGMENT("("), TEST_FRAGMENT(")")},
        {TEST_FRAGMENT("`"), TEST_FRAGMENT("`")},      {TEST_FRAGMENT("\"${"), TEST_FRAGMENT("}\"")},
        {TEST_FRAGMENT("`${{"), TEST_FRAGMENT("}}`")}, {TEST_FRAGMENT("case x in $("), TEST_FRAGMENT(") esac")},
        {TEST_FRAGMENT("f\"{"), TEST_FRAGMENT("}\"")}, {TEST_FRAGMENT("/*"), TEST_FRAGMENT("*/")},
    };
    // Ten thousand levels that never close, and ten thousand ends for them: nothing to expect but
    // that every call keeps its properties.
    uint32_t level_count = memory_is_guarded() ? 1000 : 10000;
    for (Language language : ALL_LANGUAGES) {
        for (const Levels &levels : LEVELS) {
            lex_levels(language, levels.opener, levels.closer, level_count, false, &arena);
            lex_levels(language, levels.opener, levels.closer, level_count, true, &arena);
            // The ends alone, and the levels still open at the end of a document.
            lex_levels(language, levels.closer, levels.opener, level_count, false, &arena);
        }
    }

    // Levels that are tracked close exactly.
    for (uint32_t count = 1; count <= SYNTAX_CONTEXT_DEPTH_LIMIT; count += 1) {
        for (uint32_t layout_index = 0; layout_index < 2; layout_index += 1) {
            bool is_one_per_line = layout_index != 0;
            CHECK(test_state_is_zero(lex_levels(Language::JavaScript, string_literal("`${"), string_literal("}`"), count,
                                                is_one_per_line, &arena)));
            CHECK(test_state_is_zero(lex_levels(Language::TypeScript, string_literal("`a${{"), string_literal("}}b`"),
                                                count / 2, is_one_per_line, &arena)));
            CHECK(test_state_is_zero(lex_levels(Language::Bash, string_literal("\"$("), string_literal(")\""), count / 2,
                                                is_one_per_line, &arena)));
            CHECK(test_state_is_zero(
                lex_levels(Language::Bash, string_literal("${x:-"), string_literal("}"), count, is_one_per_line, &arena)));
            CHECK(test_state_is_zero(lex_levels(Language::Bash, string_literal("$(( ("), string_literal(") ))"), count / 2,
                                                is_one_per_line, &arena)));
            CHECK(test_state_is_zero(lex_levels(Language::Bash, string_literal("\"`"), string_literal("`\""), count / 2,
                                                is_one_per_line, &arena)));
        }
    }
    // Levels that are only counted close exactly as well, as far as the count goes.
    static const uint32_t COUNTED[] = {9, 10, 17, 100, 254, 255};
    for (uint32_t count : COUNTED) {
        CHECK(
            test_state_is_zero(lex_levels(Language::Bash, string_literal("$("), string_literal(")"), count, false, &arena)));
        CHECK(
            test_state_is_zero(lex_levels(Language::Bash, string_literal("$("), string_literal(")"), count, true, &arena)));
        CHECK(test_state_is_zero(
            lex_levels(Language::Bash, string_literal("$( ("), string_literal(") )"), count / 2, true, &arena)));
    }
    // Beyond SYNTAX_CONTEXT_COUNT_LIMIT the count stays where it is, so that many ends close everything.
    String many_openers = repeat_pattern(string_literal("$("), 2 * 300, &arena);
    SyntaxState saturated = lex_text(Language::Bash, SyntaxState{}, many_openers);
    CHECK(saturated.context_depth == SYNTAX_CONTEXT_COUNT_LIMIT);
    CHECK(!test_state_is_zero(
        lex_text(Language::Bash, saturated, repeat_pattern(string_literal(")"), SYNTAX_CONTEXT_COUNT_LIMIT - 1, &arena))));
    CHECK(test_state_is_zero(
        lex_text(Language::Bash, saturated, repeat_pattern(string_literal(")"), SYNTAX_CONTEXT_COUNT_LIMIT, &arena))));
    saturated = lex_text(Language::JavaScript, SyntaxState{}, string_literal("`${`${`${`${`${`${`${`${"));
    CHECK(saturated.context_depth == SYNTAX_CONTEXT_DEPTH_LIMIT);
    saturated = lex_text(Language::JavaScript, saturated, repeat_pattern(string_literal("{"), 300, &arena));
    CHECK(saturated.context_depth == SYNTAX_CONTEXT_COUNT_LIMIT);
    saturated =
        lex_text(Language::JavaScript, saturated,
                 repeat_pattern(string_literal("}"), SYNTAX_CONTEXT_COUNT_LIMIT - SYNTAX_CONTEXT_DEPTH_LIMIT, &arena));
    CHECK(saturated.context_depth == SYNTAX_CONTEXT_DEPTH_LIMIT);
    CHECK(test_state_is_zero(lex_text(Language::JavaScript, saturated, string_literal("}`}`}`}`}`}`}`}`"))));

    // Untracked levels inside tracked ones leave the tracked ones as they were: everything behind
    // them is lexed as if they had not been there.
    EXPECT_TOKENS(Language::JavaScript,
                  "`${`${`${`${`${`${`${`${ {{{{{{{{{{{{{{{{{{{{ 1 }}}}}}}}}}}}}}}}}}}} + 2\n}`}`}`}`}`}`}`}` / 3 / 4",
                  "s[`] e[${] s[`] e[${] s[`] e[${] s[`] e[${] s[`] e[${] s[`] e[${] s[`] e[${] s[`] e[${] n[1] o[+] n[2]\n"
                  "e[}] s[`] e[}] s[`] e[}] s[`] e[}] s[`] e[}] s[`] e[}] s[`] e[}] s[`] e[}] s[`] o[/] n[3] o[/] n[4]");
    // A template opened with every tracked level in use is lexed without its expressions.
    EXPECT_TOKENS(
        Language::JavaScript, "`${`${`${`${`${`${`${`${ `a ${ b } c` + 2\n}`}`}`}`}`}`}`}` / 3",
        "s[`] e[${] s[`] e[${] s[`] e[${] s[`] e[${] s[`] e[${] s[`] e[${] s[`] e[${] s[`] e[${] s[`a ${ b } c`] o[+] n[2]\n"
        "e[}] s[`] e[}] s[`] e[}] s[`] e[}] s[`] e[}] s[`] e[}] s[`] e[}] s[`] e[}] s[`] o[/] n[3]");
    EXPECT_TOKENS(
        Language::Bash,
        "\"$(\"$(\"$(\"$( $($($($($($( if \"a ${b} $c\" ${d:-e} `f` $((1 + 2)) ((g))\n))))))\n)\")\")\")\" ; if",
        "s[\"] e[$(] s[\"] e[$(] s[\"] e[$(] s[\"] e[$(] e[$(] e[$(] e[$(] e[$(] e[$(] e[$(] k[if] s[\"a ${b} $c\"] v[${d:-e}] e[$((] n[2]\n"
        "\n"
        "e[)] s[\"] e[)] s[\"] e[)] s[\"] e[)] s[\"] o[;] k[if]");
    arena_destroy(&arena);
}

static void print_pattern(String pattern) {
    for (uint64_t index = 0; index < pattern.size; index += 1) {
        uint8_t byte = pattern.data[index];
        if (byte > 0x20 && byte < 0x7F) {
            printf("%c", byte);
        } else {
            printf("\\x%02X", byte);
        }
    }
}

// Megabytes per second on plausible source text, which is what a pass over a document costs.
static void test_realistic_source_speed() {
    uint64_t text_size = memory_is_guarded() ? (64 << 10) : (8 << 20);
    Arena arena = arena_create(text_size + (1 << 20));
    for (Language language : ALL_LANGUAGES) {
        if (language == Language::PlainText) continue;
        TestSource source = {};
        source.language = language;
        source.random_state = 42;
        // Lines are separated by a newline, which is not passed to the lexer.
        StringBuilder text = string_builder_create(text_size, &arena);
        while (text.size + 1024 < text.capacity) {
            test_source_append_line(&source, &text);
            string_builder_append_byte(&text, '\n');
        }
        CHECK(!text.is_truncated);
        String all = string_builder_string(&text);
        uint64_t times[2] = {};
        uint64_t token_totals[2] = {};
        SyntaxState end_states[2] = {};
        for (uint32_t mode = 0; mode < 2; mode += 1) {
            uint64_t best_time = UINT64_MAX;
            for (uint32_t repeat = 0; repeat < 3; repeat += 1) {
                SyntaxState state = {};
                uint64_t line_start_offset = 0;
                uint64_t token_total = 0;
                uint64_t start_time = time_now_nanoseconds();
                while (line_start_offset < all.size) {
                    uint64_t line_end_offset = string_find_byte(all, '\n', line_start_offset);
                    String line = String{all.data + line_start_offset, line_end_offset - line_start_offset};
                    uint32_t token_count = 0;
                    state = syntax_lex_line(language, state, line, mode == 0 ? test_lexer.tokens : nullptr,
                                            mode == 0 ? TEST_TOKEN_CAPACITY : 0, &token_count);
                    token_total += token_count;
                    line_start_offset = line_end_offset + 1;
                }
                best_time = minimum(best_time, time_now_nanoseconds() - start_time);
                end_states[mode] = state;
                token_totals[mode] = token_total;
            }
            times[mode] = best_time;
        }
        CHECK(test_states_equal(end_states[0], end_states[1]));
        CHECK(token_totals[0] > source.line_index && token_totals[1] == 0);
        CHECK(test_state_is_zero(end_states[1]));
        printf("%-10.*s realistic source, %llu lines: %7.1f MB/s with tokens, %7.1f MB/s state only\n",
               (int)language_name(language).size, (const char *)language_name(language).data,
               (unsigned long long)source.line_index, megabytes_per_second(all.size, times[0]),
               megabytes_per_second(all.size, times[1]));
        arena_rewind(&arena, 0);
    }
    // A here-document among untracked levels: its body is text there too.
    EXPECT_TOKENS(
        Language::Bash, "$($($($($($($($($($( cat <<EOF\n) ) $x ) \"\nEOF\n)))))) ))))  ; if",
        "e[$(] e[$(] e[$(] e[$(] e[$(] e[$(] e[$(] e[$(] e[$(] e[$(] o[<<] s[EOF]\ns[) ) ] v[$x] s[ ) \"]\ns[EOF]\n"
        "e[)] e[)] e[)] e[)] e[)] e[)] e[)] e[)] o[;] k[if]");
    arena_destroy(&arena);
}

static void test_language_detect() {
    struct Case {
        const char *path;
        const char *first_line;
        Language language;
    };
    static const Case CASES[] = {
        {"/a/b/main.cpp", "", Language::Cpp},
        {"x.h", "", Language::Cpp},
        {"x.C", "", Language::Cpp},
        {"View.mm", "", Language::Cpp},
        {"tool.py", "#!/bin/sh", Language::Python},
        {"build.sh", "", Language::Bash},
        {"/home/u/.zshrc", "", Language::Bash},
        {"main.go", "", Language::Go},
        {"app.jsx", "", Language::JavaScript},
        {"app.mjs", "", Language::JavaScript},
        {"app.tsx", "", Language::TypeScript},
        {"notes.txt", "#!/bin/sh", Language::Bash},
        {"run", "#!/bin/bash -e", Language::Bash},
        {"run", "#! /usr/bin/env python3", Language::Python},
        {"run", "#!/usr/bin/env -S node --harmony", Language::JavaScript},
        {"run", "#!/usr/bin/env FOO=1 python3.12", Language::Python},
        {"run", "#!/usr/local/bin/ts-node", Language::TypeScript},
        {"run", "#!/usr/bin/env", Language::PlainText},
        {"run", "#!/usr/bin/perl", Language::PlainText},
        {"run", "# not a shebang", Language::PlainText},
        {"run", "", Language::PlainText},
        {"", "", Language::PlainText},
        {"Makefile", "", Language::PlainText},
        {".py", "", Language::PlainText},
        {"dir.py/readme", "", Language::PlainText},
    };
    for (const Case &entry : CASES) {
        Language language = language_detect(string_from_c_string(entry.path), string_from_c_string(entry.first_line));
        CHECK(language == entry.language);
        if (language != entry.language) fprintf(stderr, "  path %s, first line %s\n", entry.path, entry.first_line);
    }
    // The interpreter is looked for at the start of a long first line only.
    Arena arena = arena_create(1 << 20);
    StringBuilder long_line = string_builder_create(1 << 19, &arena);
    string_builder_append(&long_line, string_literal("#!"));
    while (long_line.size < LANGUAGE_FIRST_LINE_SIZE_LIMIT + 100) string_builder_append_byte(&long_line, ' ');
    string_builder_append(&long_line, string_literal("/bin/sh"));
    CHECK(language_detect(string_literal("run"), string_builder_string(&long_line)) == Language::PlainText);
    arena_destroy(&arena);

    for (Language language : ALL_LANGUAGES) {
        CHECK(language_name(language).size > 0);
        CHECK((language_line_comment_prefix(language).size == 0) == (language == Language::PlainText));
    }
    CHECK(string_equals(language_name(Language::Cpp), string_literal("C++")));
    CHECK(string_equals(language_line_comment_prefix(Language::Go), string_literal("//")));
    CHECK(string_equals(language_line_comment_prefix(Language::Bash), string_literal("#")));
    CHECK(language_name(Language::Count).size > 0 && language_line_comment_prefix(Language::Count).size == 0);
}

// An empty line may come without any bytes to point at, in every state a lexer can be in.
static void test_empty_line_without_data() {
    uint64_t random_state = 77;
    Arena arena = arena_create(1 << 20);
    for (Language language : ALL_LANGUAGES) {
        SyntaxState state = {};
        for (uint64_t round = 0; round < 2000; round += 1) {
            uint32_t token_count = 7;
            SyntaxState end_state =
                syntax_lex_line(language, state, String{nullptr, 0}, test_lexer.tokens, TEST_TOKEN_CAPACITY, &token_count);
            CHECK(token_count == 0);
            // A null token_count and a null token buffer with a capacity are allowed as well.
            SyntaxState same_state = syntax_lex_line(language, state, String{nullptr, 0}, nullptr, 16, nullptr);
            CHECK(test_states_equal(end_state, same_state));
            StringBuilder line = string_builder_create(4096, &arena);
            test_append_adversarial_line(&random_state, 6, &line);
            state = test_lex(&test_lexer, language, round % 2 == 0 ? end_state : state, string_builder_string(&line));
            arena_rewind(&arena, 0);
        }
        uint32_t token_count = 7;
        CHECK(test_state_is_zero(
            syntax_lex_line(Language::Count, state, string_literal("int x;"), test_lexer.tokens, 8, &token_count)));
        CHECK(token_count == 0);
    }
    arena_destroy(&arena);
}

int32_t main() {
    test_lexer_create(&test_lexer, 1);
    test_cpp_tokens();
    test_cpp_preprocessor();
    test_cpp_multi_line();
    test_go_tokens();
    test_python_tokens();
    test_python_format_strings();
    test_python_multi_line();
    test_python_prefixes();
    test_javascript_tokens();
    test_javascript_regular_expressions();
    test_javascript_templates();
    test_typescript_tokens();
    test_line_ends_inside_lines();
    test_bash_tokens();
    test_bash_nesting();
    test_bash_here_documents();
    test_adversarial_documents();
    test_random_bytes_and_states();
    test_line_size_limit();
    test_repeated_character_lines();
    test_repeated_sequence_lines();
    test_unclosed_levels();
    test_language_detect();
    test_empty_line_without_data();
    test_realistic_source_speed();
    for (Language language : ALL_LANGUAGES) {
        if (language == Language::PlainText) continue;
        const WorstSpeed *worst = &worst_speeds[(uint32_t)language];
        printf("%-10.*s slowest pathological line: %8.1f MB/s (", (int)language_name(language).size,
               (const char *)language_name(language).data, worst->megabytes_per_second);
        print_pattern(worst->pattern);
        printf(" repeated%s)\n", worst->is_from_open_state ? ", from the state it leaves" : "");
    }
    CHECK(test_lexer.violation_count == 0);
    test_lexer_destroy(&test_lexer);
    return test_finish("syntax_lexers");
}
