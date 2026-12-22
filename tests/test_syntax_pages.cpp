#include "test_syntax_pages.h"
#include "test_syntax_support.h"

// A second, independent look at what test_syntax_lexers.cpp and test_syntax_states.cpp check.
// SyntaxStates is checked against nothing but the text itself: the
// invariant of the header, computed with the lexers, and a fresh pass over the whole document.
// The lexers get a page of each language as people write it, cut at every byte, and the longest
// line there is of every byte value and of every opening delimiter.

static TestLexer page_lexer;

// Lines that open, continue and close what spans lines in each language, with ordinary code between.
static const String POOL_CPP_LINES[] = {
    TEST_FRAGMENT("int value = 1; // note"),
    TEST_FRAGMENT("call(a, b);"),
    TEST_FRAGMENT(""),
    TEST_FRAGMENT("/* opens"),
    TEST_FRAGMENT("closes */ int after;"),
    TEST_FRAGMENT("x = 1; /* a */ y = 2; /* b"),
    TEST_FRAGMENT("*/ /* again"),
    TEST_FRAGMENT("// continued \\"),
    TEST_FRAGMENT("#define MACRO(x) \\"),
    TEST_FRAGMENT("    do_something(x); \\"),
    TEST_FRAGMENT("const char *s = \"text \\"),
    TEST_FRAGMENT("tail\";"),
    TEST_FRAGMENT("auto r = R\"sql("),
    TEST_FRAGMENT(")sql\";"),
    TEST_FRAGMENT("auto q = R\"(plain"),
    TEST_FRAGMENT(")\" + 1;"),
    TEST_FRAGMENT("char c = '\\"),
    TEST_FRAGMENT("#include <vector>"),
};
static const String POOL_PYTHON_LINES[] = {
    TEST_FRAGMENT("value = compute(1, 2)  # note"),
    TEST_FRAGMENT("    return value"),
    TEST_FRAGMENT(""),
    TEST_FRAGMENT("\"\"\"docstring opens"),
    TEST_FRAGMENT("closes\"\"\""),
    TEST_FRAGMENT("x = '''single"),
    TEST_FRAGMENT("''' + f'''{a}"),
    TEST_FRAGMENT("text = rb\"\"\"raw \\"),
    TEST_FRAGMENT("s = 'continued \\"),
    TEST_FRAGMENT("t = r\"raw continued \\"),
    TEST_FRAGMENT("end'"),
    TEST_FRAGMENT("end\""),
    TEST_FRAGMENT("@decorator"),
};
static const String POOL_BASH_LINES[] = {
    TEST_FRAGMENT("echo \"$value\" # note"),
    TEST_FRAGMENT("count=$((count + 1))"),
    TEST_FRAGMENT(""),
    TEST_FRAGMENT("cat <<EOF"),
    TEST_FRAGMENT("EOF"),
    TEST_FRAGMENT("cat <<-'END' <<OTHER"),
    TEST_FRAGMENT("\tEND"),
    TEST_FRAGMENT("OTHER"),
    TEST_FRAGMENT("x=\"opens $(inner"),
    TEST_FRAGMENT(") closes\""),
    TEST_FRAGMENT("y='single"),
    TEST_FRAGMENT("'"),
    TEST_FRAGMENT("z=${name:-"),
    TEST_FRAGMENT("}"),
    TEST_FRAGMENT("command --flag \\"),
    TEST_FRAGMENT("case $x in"),
    TEST_FRAGMENT("  a) echo $(case $y in b) ;; esac) ;;"),
    TEST_FRAGMENT("esac"),
    TEST_FRAGMENT("v=`date"),
    TEST_FRAGMENT("`"),
    TEST_FRAGMENT("(( total +="),
    TEST_FRAGMENT("))"),
    TEST_FRAGMENT("$x `y` \\$z"),
};
static const String POOL_GO_LINES[] = {
    TEST_FRAGMENT("value := compute(1, 2) // note"),
    TEST_FRAGMENT("return value"),
    TEST_FRAGMENT(""),
    TEST_FRAGMENT("/* opens"),
    TEST_FRAGMENT("closes */ x := 1"),
    TEST_FRAGMENT("s := `raw"),
    TEST_FRAGMENT("` + `again"),
    TEST_FRAGMENT("t := \"text\\"),
    TEST_FRAGMENT("a /* b */ c /* d"),
};
static const String POOL_JAVASCRIPT_LINES[] = {
    TEST_FRAGMENT("const value = compute(1, 2); // note"),
    TEST_FRAGMENT("return value"),
    TEST_FRAGMENT(""),
    TEST_FRAGMENT("foo()"),
    TEST_FRAGMENT("x = {"),
    TEST_FRAGMENT("}"),
    TEST_FRAGMENT("/re/.test(x)"),
    TEST_FRAGMENT("/ 2"),
    TEST_FRAGMENT("/* opens"),
    TEST_FRAGMENT("closes */ / 2 /"),
    TEST_FRAGMENT("const t = `template ${"),
    TEST_FRAGMENT("} more ${ `inner ${"),
    TEST_FRAGMENT("}` }`"),
    TEST_FRAGMENT("`"),
    TEST_FRAGMENT("s = 'continued \\"),
    TEST_FRAGMENT("d = \"continued \\"),
    TEST_FRAGMENT("{ a: { b: 1 } }"),
    TEST_FRAGMENT("{"),
    TEST_FRAGMENT("<Item key={id} />"),
    TEST_FRAGMENT("/>"),
};

struct LinePool {
    Language language;
    const String *lines;
    uint32_t line_count;
};

#define POOL_LINE_COUNT(lines) (uint32_t)(sizeof(lines) / sizeof(lines[0]))
static const LinePool LINE_POOLS[] = {
    {Language::Cpp, POOL_CPP_LINES, POOL_LINE_COUNT(POOL_CPP_LINES)},
    {Language::Python, POOL_PYTHON_LINES, POOL_LINE_COUNT(POOL_PYTHON_LINES)},
    {Language::Bash, POOL_BASH_LINES, POOL_LINE_COUNT(POOL_BASH_LINES)},
    {Language::Go, POOL_GO_LINES, POOL_LINE_COUNT(POOL_GO_LINES)},
    {Language::JavaScript, POOL_JAVASCRIPT_LINES, POOL_LINE_COUNT(POOL_JAVASCRIPT_LINES)},
    {Language::TypeScript, POOL_JAVASCRIPT_LINES, POOL_LINE_COUNT(POOL_JAVASCRIPT_LINES)},
};

// A document as the text alone: one pool index per line. No copy of what SyntaxStates should hold.
struct PoolDocument {
    LinePool pool;
    uint16_t *lines;
    uint64_t line_count;
    uint64_t capacity;
    SyntaxState *fresh;   // scratch for the states of a fresh pass
};

static void pool_document_create(PoolDocument *document, LinePool pool, uint64_t capacity, Arena *arena) {
    *document = {};
    document->pool = pool;
    document->capacity = capacity;
    document->lines = arena_allocate_array<uint16_t>(arena, capacity);
    document->fresh = arena_allocate_array<SyntaxState>(arena, capacity);
    ASSERT(document->lines != nullptr && document->fresh != nullptr);
}

static uint16_t pool_document_pick_line(const PoolDocument *document, uint64_t *random_state) {
    // Half of the lines are plain code, so that constructs close and states converge.
    if (random_next(random_state) % 2 == 0) return (uint16_t)(random_next(random_state) % 3);
    return (uint16_t)(random_next(random_state) % document->pool.line_count);
}

static SyntaxState pool_document_lex(const PoolDocument *document, uint64_t line, SyntaxState state) {
    uint32_t token_count = 0;
    return syntax_lex_line(document->pool.language, state, document->pool.lines[document->lines[line]], nullptr, 0,
                           &token_count);
}

// Replaces lines [first_line, first_line + removed_count] by inserted_count + 1 lines.
static void pool_document_change(PoolDocument *document, uint64_t first_line, uint64_t removed_count,
                                 uint64_t inserted_count, uint64_t *random_state) {
    ASSERT(first_line + removed_count < document->line_count);
    uint64_t new_line_count = document->line_count - removed_count + inserted_count;
    ASSERT(new_line_count <= document->capacity);
    uint64_t old_tail_line = first_line + removed_count + 1;
    uint64_t new_tail_line = first_line + inserted_count + 1;
    memmove(document->lines + new_tail_line, document->lines + old_tail_line,
            (document->line_count - old_tail_line) * sizeof(uint16_t));
    for (uint64_t line = first_line; line < new_tail_line; line += 1) {
        document->lines[line] = pool_document_pick_line(document, random_state);
    }
    document->line_count = new_line_count;
}

static bool line_is_stale(const SyntaxStates *states, uint64_t line) {
    for (uint32_t index = 0; index < states->stale_range_count; index += 1) {
        if (line >= states->stale_ranges[index].first_line && line < states->stale_ranges[index].end_line) return true;
    }
    return false;
}

// The invariant of the header, checked against the text: stale ranges ascend without touching and
// lie inside the document; the start state of line 0 is all-zero; every line outside the stale
// ranges is linked; the recorded states equal a fresh pass up to and including the first stale
// line, and all of them when nothing is stale; next_line is the first stale line.
static bool states_hold(const PoolDocument *document, const SyntaxStates *states) {
    if (states->line_count != document->line_count) return false;
    if (states->stale_range_count > SYNTAX_STALE_RANGE_LIMIT) return false;
    for (uint32_t index = 0; index < states->stale_range_count; index += 1) {
        SyntaxStaleRange range = states->stale_ranges[index];
        if (range.first_line >= range.end_line || range.end_line > states->line_count) return false;
        if (index > 0 && states->stale_ranges[index - 1].end_line >= range.first_line) return false;
    }
    uint64_t first_stale_line = states->stale_range_count > 0 ? states->stale_ranges[0].first_line : INVALID_LINE;
    uint64_t expected_next_line = states->is_truncated ? INVALID_LINE : first_stale_line;
    if (syntax_states_next_line(states) != expected_next_line) return false;

    SyntaxState fresh = {};
    for (uint64_t line = 0; line < document->line_count; line += 1) {
        SyntaxState recorded = syntax_states_at_line(states, line);
        if (line <= first_stale_line && !test_states_equal(recorded, fresh)) return false;
        fresh = pool_document_lex(document, line, fresh);
        if (line + 1 < document->line_count && !line_is_stale(states, line)) {
            SyntaxState linked = pool_document_lex(document, line, recorded);
            if (!test_states_equal(linked, syntax_states_at_line(states, line + 1))) return false;
        }
    }
    return true;
}

struct StatesDriver {
    PoolDocument document;
    SyntaxStates states;
    uint64_t random_state;
    uint64_t lexed_count;
    bool has_failed;
};

static void states_driver_check(StatesDriver *driver, const char *what, uint64_t seed, uint64_t round) {
    test_check_count += 1;
    if (driver->has_failed || states_hold(&driver->document, &driver->states)) return;
    driver->has_failed = true;
    test_report_failure(what, __FILE__, __LINE__);
    fprintf(stderr, "  language %.*s, seed %llu, round %llu, %llu lines\n",
            (int)language_name(driver->document.pool.language).size,
            (const char *)language_name(driver->document.pool.language).data, (unsigned long long)seed,
            (unsigned long long)round, (unsigned long long)driver->document.line_count);
}

// One step of the loop of the header; false when nothing is left to lex.
static bool states_driver_step(StatesDriver *driver) {
    uint64_t line = syntax_states_next_line(&driver->states);
    if (line == INVALID_LINE) return false;
    ASSERT(line < driver->document.line_count);
    SyntaxState state = pool_document_lex(&driver->document, line, syntax_states_at_line(&driver->states, line));
    syntax_states_set_line_end_state(&driver->states, state);
    driver->lexed_count += 1;
    return true;
}

static void states_driver_change(StatesDriver *driver, uint64_t size_limit) {
    PoolDocument *document = &driver->document;
    uint64_t first_line = random_next(&driver->random_state) % document->line_count;
    // One change in four is at the first or the last line, where the edges of the structure are.
    uint64_t place = random_next(&driver->random_state) % 8;
    if (place == 0) first_line = 0;
    if (place == 1) first_line = document->line_count - 1;
    uint64_t removed_limit = minimum(size_limit, document->line_count - 1 - first_line);
    uint64_t removed_count = random_next(&driver->random_state) % (removed_limit + 1);
    if (random_next(&driver->random_state) % 16 == 0) removed_count = document->line_count - 1 - first_line;
    uint64_t inserted_limit = minimum(size_limit, document->capacity - (document->line_count - removed_count));
    uint64_t inserted_count = random_next(&driver->random_state) % (inserted_limit + 1);
    pool_document_change(document, first_line, removed_count, inserted_count, &driver->random_state);
    syntax_states_apply_change(&driver->states, first_line, removed_count, inserted_count);
}

static void test_states_against_text() {
    uint64_t seed_count = memory_is_guarded() ? 3 : 12;
    uint64_t round_count = memory_is_guarded() ? 300 : 1200;
    constexpr uint64_t CAPACITY = 120;
    Arena arena = arena_create(1 << 20);
    for (const LinePool &pool : LINE_POOLS) {
        for (uint64_t seed = 1; seed <= seed_count; seed += 1) {
            StatesDriver driver = {};
            driver.random_state = seed * 7919 + (uint64_t)pool.language * 104729;
            pool_document_create(&driver.document, pool, CAPACITY, &arena);
            driver.document.line_count = 1 + (seed * 53) % 90;
            for (uint64_t line = 0; line < driver.document.line_count; line += 1) {
                driver.document.lines[line] = pool_document_pick_line(&driver.document, &driver.random_state);
            }
            syntax_states_create(&driver.states, driver.document.line_count);
            states_driver_check(&driver, "the invariant holds after create", seed, 0);
            for (uint64_t round = 0; round < round_count && !driver.has_failed; round += 1) {
                uint64_t choice = random_next(&driver.random_state) % 100;
                if (choice < 30) {
                    states_driver_change(&driver, random_next(&driver.random_state) % 6 == 0 ? 30 : 2);
                    states_driver_check(&driver, "the invariant holds after apply_change", seed, round);
                } else if (choice < 40) {
                    // Many small changes far apart before any lexing: more stale ranges than fit.
                    uint64_t change_count = 2 + random_next(&driver.random_state) % 30;
                    for (uint64_t index = 0; index < change_count; index += 1) {
                        states_driver_change(&driver, 1);
                        states_driver_check(&driver, "the invariant holds after each change of a batch", seed, round);
                    }
                } else if (choice < 92) {
                    uint64_t step_count = 1 + random_next(&driver.random_state) % (choice < 60 ? 3 : 40);
                    for (uint64_t index = 0; index < step_count && states_driver_step(&driver); index += 1) {
                        states_driver_check(&driver, "the invariant holds after set_line_end_state", seed, round);
                    }
                } else if (choice < 96) {
                    while (states_driver_step(&driver)) {}
                    states_driver_check(&driver, "the invariant holds after a whole pass", seed, round);
                    test_check_count += 1;
                    if (driver.states.stale_range_count != 0) {
                        test_report_failure("a whole pass leaves nothing stale", __FILE__, __LINE__);
                    }
                } else {
                    syntax_states_reset(&driver.states, driver.document.line_count);
                    states_driver_check(&driver, "the invariant holds after reset", seed, round);
                }
            }
            while (states_driver_step(&driver)) {}
            states_driver_check(&driver, "the invariant holds at the end", seed, round_count);
            CHECK(driver.states.stale_range_count == 0 && !driver.states.is_truncated);
            syntax_states_destroy(&driver.states);
            arena_rewind(&arena, 0);
        }
    }
    arena_destroy(&arena);
}

struct LanguagePage {
    Language language;
    String text;
    uint64_t run_count;   // places where the start state of a line differs from that of the line above
};

#define PAGE_TEXT(text) String{(const uint8_t *)text, sizeof(text) - 1}
static const LanguagePage LANGUAGE_PAGES[] = {
    // Comment, continued directive, raw string, continued line comment: in and out of each.
    {Language::Cpp, PAGE_TEXT(TEST_PAGE_CPP), 8},
    // Module docstring, triple-quoted f-string, continued string, raw triple-quoted string.
    {Language::Python, PAGE_TEXT(TEST_PAGE_PYTHON), 8},
    // Four here-documents and the two lines of a command continued over three.
    {Language::Bash, PAGE_TEXT(TEST_PAGE_BASH), 10},
    // Block comment, raw string.
    {Language::Go, PAGE_TEXT(TEST_PAGE_GO), 4},
    // Block comment, template literal. Written without semicolons: line ends make no runs.
    {Language::JavaScript, PAGE_TEXT(TEST_PAGE_JAVASCRIPT), 4},
    {Language::TypeScript, PAGE_TEXT(TEST_PAGE_TYPESCRIPT), 0},
};

// The line of `text` that starts at *offset; advances *offset behind its newline. False at the end.
static bool text_next_line(String text, uint64_t *offset, String *line) {
    if (*offset > text.size) return false;
    uint64_t end_offset = string_find_byte(text, '\n', *offset);
    if (end_offset == INVALID_OFFSET) end_offset = text.size;
    *line = string_slice(text, *offset, end_offset);
    *offset = end_offset + 1;
    return true;
}

// The lookahead of the header: a token that ends this far in front of a cut is the same token in
// the whole line.
constexpr uint32_t TOKEN_LOOKAHEAD_LIMIT = 16;

// Every prefix of every line of real code, each in an allocation of exactly its size: valid
// tokens, nothing read behind the prefix, and the tokens that are settled are those of the line.
static void test_prefixes_of_pages() {
    Arena arena = arena_create(1 << 20);
    Token *line_tokens = arena_allocate_array<Token>(&arena, 4096);
    ASSERT(line_tokens != nullptr);
    for (const LanguagePage &page : LANGUAGE_PAGES) {
        SyntaxState state = {};
        uint64_t offset = 0;
        uint64_t run_count = 0;
        uint64_t line_number = 0;
        uint64_t failure_count = 0;
        String line = {};
        while (text_next_line(page.text, &offset, &line)) {
            line_number += 1;
            SyntaxState end_state = test_lex(&page_lexer, page.language, state, line);
            uint32_t line_token_count = page_lexer.token_count;
            ASSERT(line_token_count <= 4096);
            memcpy(line_tokens, page_lexer.tokens, line_token_count * sizeof(Token));
            for (uint32_t prefix_size = 0; prefix_size < line.size; prefix_size += 1) {
                test_lex(&page_lexer, page.language, state, string_slice(line, 0, prefix_size));
                uint32_t index = 0;
                bool is_compatible = true;
                while (index < page_lexer.token_count &&
                       page_lexer.tokens[index].end_offset + TOKEN_LOOKAHEAD_LIMIT <= prefix_size) {
                    const Token *prefix_token = &page_lexer.tokens[index];
                    const Token *line_token = &line_tokens[index];
                    if (index >= line_token_count || prefix_token->start_offset != line_token->start_offset ||
                        prefix_token->end_offset != line_token->end_offset || prefix_token->kind != line_token->kind) {
                        is_compatible = false;
                    }
                    index += 1;
                }
                if (index < line_token_count && index == page_lexer.token_count &&
                    line_tokens[index].end_offset + TOKEN_LOOKAHEAD_LIMIT <= prefix_size) {
                    is_compatible = false;
                }
                if (!is_compatible) {
                    failure_count += 1;
                    if (failure_count <= 3) {
                        fprintf(stderr, "  %.*s line %llu: the tokens of its first %u bytes are not those of the line\n",
                                (int)language_name(page.language).size, (const char *)language_name(page.language).data,
                                (unsigned long long)line_number, prefix_size);
                    }
                }
            }
            if (!test_states_equal(end_state, state)) run_count += 1;
            state = end_state;
        }
        CHECK(failure_count == 0);
        CHECK(test_state_is_zero(state));
        CHECK(run_count == page.run_count);
        if (run_count != page.run_count) {
            fprintf(stderr, "  %.*s: %llu runs\n", (int)language_name(page.language).size,
                    (const char *)language_name(page.language).data, (unsigned long long)run_count);
        }
    }
    arena_destroy(&arena);
}

static const Language PAGE_LANGUAGES[] = {Language::Cpp, Language::Python,     Language::Bash,
                                          Language::Go,  Language::JavaScript, Language::TypeScript};

// A line that every lexer must get through in a few milliseconds even in a build with sanitizers
// on a busy machine; a quadratic one needs seconds for it.
constexpr uint64_t LONG_LINE_TIME_LIMIT_NANOSECONDS = 400ull * 1000 * 1000;

// Lexes `line` from `state` with tokens and without, checks the tokens, that both give the same
// state and the time, and returns the state behind the line. `pattern` names the line in a report.
static SyntaxState lex_long_line(Language language, SyntaxState state, String line, uint32_t pattern) {
    uint32_t token_count = 0;
    // The times are processor time of this thread: a call that waited for a processor is not a slow call.
    uint64_t start_time = test_thread_time_nanoseconds();
    SyntaxState end_state = syntax_lex_line(language, state, line, page_lexer.tokens, TEST_TOKEN_CAPACITY, &token_count);
    uint64_t tokens_time = test_thread_time_nanoseconds() - start_time;
    uint32_t no_token_count = 1;
    start_time = test_thread_time_nanoseconds();
    SyntaxState state_only = syntax_lex_line(language, state, line, nullptr, 0, &no_token_count);
    uint64_t state_time = test_thread_time_nanoseconds() - start_time;
    uint64_t time = maximum(tokens_time, state_time);
    bool is_right = token_count <= TEST_TOKEN_CAPACITY && test_tokens_are_valid(page_lexer.tokens, token_count, line.size) &&
                    no_token_count == 0 && test_states_equal(end_state, state_only) &&
                    time < LONG_LINE_TIME_LIMIT_NANOSECONDS;
    test_check_count += 1;
    if (!is_right) {
        test_report_failure("a long line keeps every property and its time", __FILE__, __LINE__);
        fprintf(stderr, "  language %.*s, pattern %u, start mode %u depth %u, %llu ns\n", (int)language_name(language).size,
                (const char *)language_name(language).data, pattern, state.mode, state.context_depth,
                (unsigned long long)time);
    }
    return end_state;
}

// A line of SYNTAX_LINE_SIZE_LIMIT bytes of each of the 256 byte values, in an allocation of exactly
// that size, in every language: from the all-zero state, from the state the line itself leaves,
// and from inside every construct that a line of the pool leaves open.
static void test_lines_of_every_byte_value() {
    Arena arena = arena_create(1 << 20);
    uint8_t *bytes = arena_allocate(&arena, SYNTAX_LINE_SIZE_LIMIT, 1);
    ASSERT(bytes != nullptr);
    String line = {bytes, SYNTAX_LINE_SIZE_LIMIT};
    // From the open states only the bytes that can end or escape something, and every fourth other.
    static const char ENDING_BYTES[] = "\\\"'`)}*/$\r\tE";
    uint32_t other_byte_step = memory_is_guarded() ? 32 : 4;
    for (uint32_t byte = 0; byte < 256; byte += 1) {
        memset(bytes, (int32_t)byte, SYNTAX_LINE_SIZE_LIMIT);
        bool is_ending_byte = byte != 0 && memchr(ENDING_BYTES, (int32_t)byte, sizeof(ENDING_BYTES) - 1) != nullptr;
        for (const LinePool &pool : LINE_POOLS) {
            SyntaxState left = lex_long_line(pool.language, SyntaxState{}, line, byte);
            lex_long_line(pool.language, left, line, byte);
            if (!is_ending_byte && byte % other_byte_step != 0) continue;
            for (uint32_t index = 0; index < pool.line_count; index += 1) {
                uint32_t token_count = 0;
                SyntaxState open_state =
                    syntax_lex_line(pool.language, SyntaxState{}, pool.lines[index], nullptr, 0, &token_count);
                if (test_state_is_zero(open_state)) continue;
                lex_long_line(pool.language, open_state, line, byte);
            }
        }
    }
    arena_destroy(&arena);
}

// A line of SYNTAX_LINE_SIZE_LIMIT bytes of each opening delimiter, repeated, with the last
// repetition cut wherever the line ends.
static void test_lines_of_opening_delimiters() {
    static const String OPENERS[] = {
        TEST_FRAGMENT("//"),
        TEST_FRAGMENT("/*"),
        TEST_FRAGMENT("/**/"),
        TEST_FRAGMENT("R\"("),
        TEST_FRAGMENT("R\"ab("),
        TEST_FRAGMENT("u8R\"0123456789abcdef("),
        TEST_FRAGMENT(")0123456789abcdef"),
        TEST_FRAGMENT("LR\""),
        TEST_FRAGMENT("#define \\"),
        TEST_FRAGMENT("#include <"),
        TEST_FRAGMENT("'\\"),
        TEST_FRAGMENT("\"\"\""),
        TEST_FRAGMENT("'''"),
        TEST_FRAGMENT("f'''{"),
        TEST_FRAGMENT("rb\"\"\""),
        TEST_FRAGMENT("f\"{{"),
        TEST_FRAGMENT("<<-"),
        TEST_FRAGMENT("<<'E' "),
        TEST_FRAGMENT("<<\\"),
        TEST_FRAGMENT("<<\""),
        TEST_FRAGMENT("$'"),
        TEST_FRAGMENT("\"${"),
        TEST_FRAGMENT("\"`"),
        TEST_FRAGMENT("$(("),
        TEST_FRAGMENT("(( "),
        TEST_FRAGMENT("case x in "),
        TEST_FRAGMENT("${x:-\""),
        TEST_FRAGMENT("`#"),
        TEST_FRAGMENT("`${`"),
        TEST_FRAGMENT("${{"),
        TEST_FRAGMENT("/[/"),
        TEST_FRAGMENT("function "),
        TEST_FRAGMENT("</"),
        TEST_FRAGMENT("} /"),
        TEST_FRAGMENT("match "),
        TEST_FRAGMENT("a ("),
        TEST_FRAGMENT("\xE2\x80\xA8/"),
        TEST_FRAGMENT("\r#"),
        TEST_FRAGMENT("\\\r"),
        TEST_FRAGMENT("0x"),
        TEST_FRAGMENT("1e+"),
        TEST_FRAGMENT("1'"),
        TEST_FRAGMENT("\\u{"),
        TEST_FRAGMENT("@a."),
    };
    Arena arena = arena_create(1 << 20);
    uint8_t *bytes = arena_allocate(&arena, SYNTAX_LINE_SIZE_LIMIT, 1);
    ASSERT(bytes != nullptr);
    String line = {bytes, SYNTAX_LINE_SIZE_LIMIT};
    uint32_t opener_index = 0;
    for (String opener : OPENERS) {
        for (uint32_t index = 0; index < SYNTAX_LINE_SIZE_LIMIT; index += 1) bytes[index] = opener.data[index % opener.size];
        for (Language language : PAGE_LANGUAGES) {
            SyntaxState left = lex_long_line(language, SyntaxState{}, line, opener_index);
            SyntaxState again = lex_long_line(language, left, line, opener_index);
            lex_long_line(language, again, line, opener_index);
        }
        opener_index += 1;
    }
    arena_destroy(&arena);
}

int32_t main() {
    test_lexer_create(&page_lexer, 3);
    test_states_against_text();
    test_prefixes_of_pages();
    test_lines_of_every_byte_value();
    test_lines_of_opening_delimiters();
    CHECK(page_lexer.violation_count == 0);
    test_lexer_destroy(&page_lexer);
    return test_finish("syntax_pages");
}
