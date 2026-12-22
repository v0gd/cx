#include "syntax/syntax.h"

#include "base/string.h"
#include "syntax/syntax_lexer.h"

uint32_t lexer_scan_number(const Lexer *lexer, uint32_t offset, uint8_t separator) {
    const uint8_t *data = lexer->data;
    uint32_t size = lexer->size;
    bool is_hexadecimal = size - offset >= 2 && data[offset] == '0' && (data[offset + 1] == 'x' || data[offset + 1] == 'X');
    bool has_point = false;
    uint8_t previous = 0;
    while (offset < size) {
        uint8_t byte = data[offset];
        bool is_word_byte = byte < 0x80 && character_has(byte, CHARACTER_IDENTIFIER);
        if (!is_word_byte) {
            bool previous_is_word_byte = previous < 0x80 && character_has(previous, CHARACTER_IDENTIFIER);
            if (byte == '.' && !has_point) {
                has_point = true;
            } else if (byte == '+' || byte == '-') {
                bool follows_exponent =
                    is_hexadecimal ? (previous == 'p' || previous == 'P') : (previous == 'e' || previous == 'E');
                if (!follows_exponent) break;
            } else if (separator != 0 && byte == separator && previous_is_word_byte) {
                uint8_t next = offset + 1 < size ? data[offset + 1] : (uint8_t)0;
                if (next >= 0x80 || !character_has(next, CHARACTER_IDENTIFIER)) break;
            } else {
                break;
            }
        }
        previous = byte;
        offset += 1;
    }
    return offset;
}

static uint32_t lexer_skip_digits(const Lexer *lexer, uint32_t offset, uint8_t flags, uint32_t digit_limit) {
    uint32_t limit_offset = lexer->size - offset > digit_limit ? offset + digit_limit : lexer->size;
    while (offset < limit_offset && character_has(lexer->data[offset], flags)) offset += 1;
    return offset;
}

uint32_t lexer_scan_escape(const Lexer *lexer, uint32_t offset) {
    uint32_t size = lexer->size;
    if (size - offset < 2) return size;
    uint8_t kind = lexer->data[offset + 1];
    uint32_t end_offset = offset + 2;
    if (kind == 'x') return lexer_skip_digits(lexer, end_offset, CHARACTER_HEXADECIMAL_DIGIT, 2);
    if (kind == 'U') return lexer_skip_digits(lexer, end_offset, CHARACTER_HEXADECIMAL_DIGIT, 8);
    if (kind == 'u') {
        if (end_offset < size && lexer->data[end_offset] == '{') {
            uint32_t digits_end_offset = lexer_skip_digits(lexer, end_offset + 1, CHARACTER_HEXADECIMAL_DIGIT, 8);
            if (digits_end_offset < size && lexer->data[digits_end_offset] == '}') return digits_end_offset + 1;
            return end_offset;
        }
        return lexer_skip_digits(lexer, end_offset, CHARACTER_HEXADECIMAL_DIGIT, 4);
    }
    if (kind >= '0' && kind <= '7') {
        uint32_t limit_offset = size - end_offset > 2 ? end_offset + 2 : size;
        while (end_offset < limit_offset && lexer->data[end_offset] >= '0' && lexer->data[end_offset] <= '7')
            end_offset += 1;
        return end_offset;
    }
    if (kind >= 0xC0) {
        // The escaped character is a whole code point, so that no token ends inside one.
        uint32_t limit_offset = size - end_offset > 3 ? end_offset + 3 : size;
        while (end_offset < limit_offset && (lexer->data[end_offset] & 0xC0) == 0x80) end_offset += 1;
    }
    return end_offset;
}

QuotedEnd lexer_lex_quoted(Lexer *lexer, uint32_t start_offset, uint8_t quote, bool has_escapes) {
    const uint8_t *data = lexer->data;
    uint32_t size = lexer->size;
    uint32_t piece_start_offset = start_offset;
    uint32_t offset = lexer->offset;
    QuotedEnd end = QuotedEnd::LineEnd;
    while (offset < size) {
        uint8_t byte = data[offset];
        if (byte == quote) {
            offset += 1;
            end = QuotedEnd::Closed;
            break;
        }
        if (byte != '\\') {
            offset += 1;
            continue;
        }
        if (offset + 1 == size) end = QuotedEnd::Continued;
        if (has_escapes) {
            uint32_t escape_end_offset = lexer_scan_escape(lexer, offset);
            lexer_add_token(lexer, piece_start_offset, offset, TokenKind::String);
            lexer_add_token(lexer, offset, escape_end_offset, TokenKind::StringEscape);
            piece_start_offset = escape_end_offset;
            offset = escape_end_offset;
        } else {
            offset = size - offset >= 2 ? offset + 2 : size;
        }
    }
    lexer_add_token(lexer, piece_start_offset, offset, TokenKind::String);
    lexer->offset = offset;
    return end;
}

static bool language_ends_line_at_carriage_return(Language language) {
    return language == Language::Cpp || language == Language::Python || language == Language::JavaScript ||
           language == Language::TypeScript;
}

static bool language_ends_line_at_separator(Language language) {
    return language == Language::JavaScript || language == Language::TypeScript;
}

static uint32_t line_find_carriage_return(const uint8_t *data, uint32_t start_offset, uint32_t size) {
    if (start_offset >= size) return size;
    const void *match = memchr(data + start_offset, '\r', size - start_offset);
    return match == nullptr ? size : (uint32_t)((const uint8_t *)match - data);
}

// U+2028 and U+2029 are E2 80 A8 and E2 80 A9.
static uint32_t line_find_separator(const uint8_t *data, uint32_t start_offset, uint32_t size) {
    uint32_t offset = start_offset;
    while (offset < size) {
        const void *match = memchr(data + offset, 0xE2, size - offset);
        if (match == nullptr) return size;
        offset = (uint32_t)((const uint8_t *)match - data);
        if (size - offset >= 3 && data[offset + 1] == 0x80 && (data[offset + 2] == 0xA8 || data[offset + 2] == 0xA9))
            return offset;
        offset += 1;
    }
    return size;
}

static void language_lex_line(Language language, Lexer *lexer) {
    switch (language) {
    case Language::Cpp: cpp_lex_line(lexer); break;
    case Language::Python: python_lex_line(lexer); break;
    case Language::Bash: bash_lex_line(lexer); break;
    case Language::Go: go_lex_line(lexer); break;
    case Language::JavaScript: javascript_lex_line(lexer, false); break;
    case Language::TypeScript: javascript_lex_line(lexer, true); break;
    case Language::PlainText:
    case Language::Count: break;
    }
}

SyntaxState syntax_lex_line(Language language, SyntaxState state, String line, Token *tokens, uint32_t token_capacity,
                            uint32_t *token_count) {
    if (token_count != nullptr) *token_count = 0;
    if (language == Language::PlainText || (uint8_t)language >= (uint8_t)Language::Count) return SyntaxState{};

    uint32_t line_size = (uint32_t)minimum<uint64_t>(line.size, SYNTAX_LINE_SIZE_LIMIT);
    Lexer lexer = {};
    lexer.data = line.data;
    lexer.tokens = tokens;
    lexer.token_capacity = tokens == nullptr ? 0 : token_capacity;
    lexer.state = state;

    // Each of the two searches runs once over the line in total: a found line end is kept until
    // lexing has passed it.
    bool ends_at_carriage_return = language_ends_line_at_carriage_return(language);
    bool ends_at_separator = language_ends_line_at_separator(language);
    uint32_t carriage_return_offset =
        ends_at_carriage_return ? line_find_carriage_return(line.data, 0, line_size) : line_size;
    uint32_t separator_offset = ends_at_separator ? line_find_separator(line.data, 0, line_size) : line_size;
    uint32_t start_offset = 0;
    for (;;) {
        uint32_t end_offset = minimum(carriage_return_offset, separator_offset);
        lexer.offset = start_offset;
        lexer.size = end_offset;
        language_lex_line(language, &lexer);
        if (end_offset == line_size) break;
        if (end_offset == carriage_return_offset) {
            start_offset = end_offset + 1;
            carriage_return_offset = line_find_carriage_return(line.data, start_offset, line_size);
        } else {
            start_offset = end_offset + 3;
            separator_offset = line_find_separator(line.data, start_offset, line_size);
        }
    }
    if (token_count != nullptr) *token_count = lexer.token_count;
    return lexer.state;
}

struct LanguageName {
    const char *name;
    Language language;
};

static const LanguageName LANGUAGE_EXTENSIONS[] = {
    {"c", Language::Cpp},          {"h", Language::Cpp},          {"cc", Language::Cpp},
    {"cpp", Language::Cpp},        {"cxx", Language::Cpp},        {"c++", Language::Cpp},
    {"hh", Language::Cpp},         {"hpp", Language::Cpp},        {"hxx", Language::Cpp},
    {"h++", Language::Cpp},        {"inl", Language::Cpp},        {"ipp", Language::Cpp},
    {"tpp", Language::Cpp},        {"ixx", Language::Cpp},        {"cppm", Language::Cpp},
    {"m", Language::Cpp},          {"mm", Language::Cpp},         {"metal", Language::Cpp},
    {"py", Language::Python},      {"pyi", Language::Python},     {"pyw", Language::Python},
    {"sh", Language::Bash},        {"bash", Language::Bash},      {"zsh", Language::Bash},
    {"ksh", Language::Bash},       {"command", Language::Bash},   {"go", Language::Go},
    {"js", Language::JavaScript},  {"jsx", Language::JavaScript}, {"mjs", Language::JavaScript},
    {"cjs", Language::JavaScript}, {"ts", Language::TypeScript},  {"tsx", Language::TypeScript},
    {"mts", Language::TypeScript}, {"cts", Language::TypeScript},
};

static const LanguageName LANGUAGE_FILE_NAMES[] = {
    {".bashrc", Language::Bash},      {".bash_profile", Language::Bash}, {".bash_login", Language::Bash},
    {".bash_logout", Language::Bash}, {".bash_aliases", Language::Bash}, {".profile", Language::Bash},
    {".zshrc", Language::Bash},       {".zshenv", Language::Bash},       {".zprofile", Language::Bash},
    {".zlogin", Language::Bash},      {".zlogout", Language::Bash},      {"SConstruct", Language::Python},
    {"SConscript", Language::Python},
};

static const LanguageName LANGUAGE_INTERPRETERS[] = {
    {"sh", Language::Bash},
    {"bash", Language::Bash},
    {"zsh", Language::Bash},
    {"ksh", Language::Bash},
    {"dash", Language::Bash},
    {"ash", Language::Bash},
    {"python", Language::Python},
    {"pypy", Language::Python},
    {"node", Language::JavaScript},
    {"nodejs", Language::JavaScript},
    {"deno", Language::JavaScript},
    {"bun", Language::JavaScript},
    {"ts-node", Language::TypeScript},
    {"tsx", Language::TypeScript},
};

static bool shebang_is_blank(uint8_t byte) {
    return byte == ' ' || byte == '\t';
}

// The next run of bytes that are not spaces or tab characters, starting the search at *offset.
static String shebang_next_word(String line, uint64_t *offset) {
    while (*offset < line.size && shebang_is_blank(line.data[*offset])) *offset += 1;
    uint64_t start_offset = *offset;
    while (*offset < line.size && !shebang_is_blank(line.data[*offset])) *offset += 1;
    return string_slice(line, start_offset, *offset);
}

static Language language_detect_by_shebang(String first_line) {
    String line = string_trim(string_slice(first_line, 0, LANGUAGE_FIRST_LINE_SIZE_LIMIT));
    if (!string_starts_with(line, string_literal("#!"))) return Language::PlainText;
    uint64_t offset = 2;
    String interpreter = path_file_name(shebang_next_word(line, &offset));
    if (string_equals(interpreter, string_literal("env"))) {
        // "env -S node --flag" and "env VAR=value python": the interpreter is the first word that
        // is neither an option nor an assignment.
        for (;;) {
            interpreter = shebang_next_word(line, &offset);
            if (interpreter.size == 0) return Language::PlainText;
            if (interpreter.data[0] != '-' && string_find_byte(interpreter, '=', 0) == INVALID_OFFSET) break;
        }
        interpreter = path_file_name(interpreter);
    }
    // "python3.12" is "python".
    while (interpreter.size > 0) {
        uint8_t last = interpreter.data[interpreter.size - 1];
        if (!(last >= '0' && last <= '9') && last != '.') break;
        interpreter.size -= 1;
    }
    for (const LanguageName &entry : LANGUAGE_INTERPRETERS) {
        if (string_equals(interpreter, string_from_c_string(entry.name))) return entry.language;
    }
    return Language::PlainText;
}

Language language_detect(String path, String first_line) {
    String file_name = path_file_name(path);
    for (const LanguageName &entry : LANGUAGE_FILE_NAMES) {
        if (string_equals(file_name, string_from_c_string(entry.name))) return entry.language;
    }
    String extension = path_extension(file_name);
    if (extension.size > 0) {
        for (const LanguageName &entry : LANGUAGE_EXTENSIONS) {
            if (string_equals_ignoring_ascii_case(extension, string_from_c_string(entry.name))) return entry.language;
        }
    }
    return language_detect_by_shebang(first_line);
}

String language_name(Language language) {
    switch (language) {
    case Language::PlainText: return string_literal("Plain Text");
    case Language::Cpp: return string_literal("C++");
    case Language::Python: return string_literal("Python");
    case Language::Bash: return string_literal("Bash");
    case Language::Go: return string_literal("Go");
    case Language::JavaScript: return string_literal("JavaScript");
    case Language::TypeScript: return string_literal("TypeScript");
    case Language::Count: break;
    }
    return string_literal("Plain Text");
}

String language_line_comment_prefix(Language language) {
    switch (language) {
    case Language::Cpp:
    case Language::Go:
    case Language::JavaScript:
    case Language::TypeScript: return string_literal("//");
    case Language::Python:
    case Language::Bash: return string_literal("#");
    case Language::PlainText:
    case Language::Count: break;
    }
    return String{};
}
