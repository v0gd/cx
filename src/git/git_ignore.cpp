#include "git/git_ignore.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

#include "base/string.h"

constexpr uint64_t DIRECTORY_PATH_NOT_HELD = INVALID_OFFSET;

static bool is_ascii_lower(uint8_t byte) {
    return byte >= 'a' && byte <= 'z';
}

static bool is_ascii_upper(uint8_t byte) {
    return byte >= 'A' && byte <= 'Z';
}

static bool is_ascii_digit(uint8_t byte) {
    return byte >= '0' && byte <= '9';
}

static bool is_wildcard_byte(uint8_t byte) {
    return byte == '*' || byte == '?' || byte == '[' || byte == '\\';
}

static bool bytes_equal(String a, String b, bool is_case_insensitive) {
    return is_case_insensitive ? string_equals_ignoring_ascii_case(a, b) : string_equals(a, b);
}

// The classes are git's own, which know ASCII only and count neither vertical tab nor form feed as space.
static bool character_class_contains(String class_name, uint8_t byte, bool is_case_insensitive, bool *is_known) {
    *is_known = true;
    bool is_letter = is_ascii_lower(byte) || is_ascii_upper(byte);
    bool is_graphic = byte > 0x20 && byte < 0x7f;
    if (string_equals(class_name, string_literal("alnum"))) return is_letter || is_ascii_digit(byte);
    if (string_equals(class_name, string_literal("alpha"))) return is_letter;
    if (string_equals(class_name, string_literal("blank"))) return byte == ' ' || byte == '\t';
    if (string_equals(class_name, string_literal("cntrl"))) return byte < 0x20 || byte == 0x7f;
    if (string_equals(class_name, string_literal("digit"))) return is_ascii_digit(byte);
    if (string_equals(class_name, string_literal("graph"))) return is_graphic;
    if (string_equals(class_name, string_literal("lower"))) return is_ascii_lower(byte);
    if (string_equals(class_name, string_literal("print"))) return is_graphic || byte == ' ';
    if (string_equals(class_name, string_literal("punct"))) return is_graphic && !is_letter && !is_ascii_digit(byte);
    if (string_equals(class_name, string_literal("space")))
        return byte == ' ' || byte == '\t' || byte == '\n' || byte == '\r';
    // The byte was folded to lowercase before it got here.
    if (string_equals(class_name, string_literal("upper"))) {
        return is_ascii_upper(byte) || (is_case_insensitive && is_ascii_lower(byte));
    }
    if (string_equals(class_name, string_literal("xdigit"))) {
        return is_ascii_digit(byte) || (byte >= 'a' && byte <= 'f') || (byte >= 'A' && byte <= 'F');
    }
    *is_known = false;
    return false;
}

enum struct GitIgnoreBracketResult : uint8_t {
    Matched,
    NotMatched,
    Malformed,
};

// Evaluates the bracket expression that starts with the '[' at `offset` for `byte`, which the caller
// has folded to lowercase when matching ignores case. `end_offset` is the offset behind the closing
// ']'. Whether the expression is Malformed does not depend on `byte`.
static GitIgnoreBracketResult bracket_expression_match(String pattern, uint64_t offset, uint8_t byte,
                                                       bool is_case_insensitive, uint64_t *end_offset) {
    uint64_t member_offset = offset + 1;
    bool is_negated = false;
    if (member_offset < pattern.size && (pattern.data[member_offset] == '!' || pattern.data[member_offset] == '^')) {
        is_negated = true;
        member_offset += 1;
    }
    bool is_matched = false;
    uint8_t previous_member = 0;
    // Of the first ']' behind the "[:" met last. It is kept, so that any number of "[:" without a
    // class behind them costs one pass over the expression and not one pass each.
    uint64_t close_offset = 0;
    // The first member is taken as it is, so that "[]]" holds a ']'.
    for (;;) {
        if (member_offset >= pattern.size) return GitIgnoreBracketResult::Malformed;
        uint8_t member = pattern.data[member_offset];
        if (member == '\\') {
            member_offset += 1;
            if (member_offset >= pattern.size) return GitIgnoreBracketResult::Malformed;
            member = pattern.data[member_offset];
            if (byte == member) is_matched = true;
        } else if (member == '-' && previous_member != 0 && member_offset + 1 < pattern.size &&
                   pattern.data[member_offset + 1] != ']') {
            member_offset += 1;
            uint8_t range_end = pattern.data[member_offset];
            if (range_end == '\\') {
                member_offset += 1;
                if (member_offset >= pattern.size) return GitIgnoreBracketResult::Malformed;
                range_end = pattern.data[member_offset];
            }
            if (byte >= previous_member && byte <= range_end) is_matched = true;
            if (is_case_insensitive && is_ascii_lower(byte)) {
                uint8_t upper_byte = (uint8_t)(byte - ('a' - 'A'));
                if (upper_byte >= previous_member && upper_byte <= range_end) is_matched = true;
            }
            member = 0;
        } else if (member == '[' && member_offset + 1 < pattern.size && pattern.data[member_offset + 1] == ':') {
            uint64_t class_name_offset = member_offset + 2;
            if (close_offset < class_name_offset) {
                close_offset = class_name_offset;
                while (close_offset < pattern.size && pattern.data[close_offset] != ']') close_offset += 1;
            }
            if (close_offset >= pattern.size) return GitIgnoreBracketResult::Malformed;
            if (close_offset == class_name_offset || pattern.data[close_offset - 1] != ':') {
                // No ":]" follows: the '[' is an ordinary member and the ':' behind it the next one.
                if (byte == '[') is_matched = true;
            } else {
                String class_name = {pattern.data + class_name_offset, close_offset - 1 - class_name_offset};
                bool is_known = false;
                if (character_class_contains(class_name, byte, is_case_insensitive, &is_known)) is_matched = true;
                if (!is_known) return GitIgnoreBracketResult::Malformed;
                member_offset = close_offset;
                member = 0;
            }
        } else if (byte == member) {
            is_matched = true;
        }
        previous_member = member;
        member_offset += 1;
        if (member_offset < pattern.size && pattern.data[member_offset] == ']') break;
    }
    *end_offset = member_offset + 1;
    return is_matched != is_negated ? GitIgnoreBracketResult::Matched : GitIgnoreBracketResult::NotMatched;
}

// The text a pattern is matched against, in two parts so that no call has to join them: the
// directories between the pattern's own directory and the entry, and the name of the entry.
struct GitIgnoreMatchText {
    String directory;       // without a trailing '/'; empty when the entry lies in the pattern's own directory
    String name;
    uint64_t name_offset;   // directory.size + 1 for the '/' between the two; 0 when the directory is empty
    uint64_t size;
};

static uint8_t match_text_byte(const GitIgnoreMatchText *text, uint64_t offset, bool is_case_insensitive) {
    uint8_t byte = '/';
    if (offset >= text->name_offset) {
        byte = text->name.data[offset - text->name_offset];
    } else if (offset < text->directory.size) {
        byte = text->directory.data[offset];
    }
    return is_case_insensitive ? ascii_to_lower(byte) : byte;
}

// The offset of the first '/' at or after `offset`, or INVALID_OFFSET.
static uint64_t match_text_find_separator(const GitIgnoreMatchText *text, uint64_t offset) {
    if (offset < text->directory.size) {
        uint64_t separator_offset = string_find_byte(text->directory, '/', offset);
        return separator_offset == INVALID_OFFSET ? text->directory.size : separator_offset;
    }
    if (offset < text->name_offset) return offset;
    uint64_t separator_offset = string_find_byte(text->name, '/', offset - text->name_offset);
    return separator_offset == INVALID_OFFSET ? INVALID_OFFSET : separator_offset + text->name_offset;
}

// Whether `literal`, which has the size of the text, equals it.
static bool match_text_equals(const GitIgnoreMatchText *text, String literal, bool is_case_insensitive) {
    String name_part = {literal.data + text->name_offset, text->name.size};
    if (!bytes_equal(name_part, text->name, is_case_insensitive)) return false;
    if (text->name_offset == 0) return true;
    if (literal.data[text->directory.size] != '/') return false;
    return bytes_equal(String{literal.data, text->directory.size}, text->directory, is_case_insensitive);
}

// Whether the pattern element at `offset`, which is not a '*', matches `byte` (folded by the caller
// when matching ignores case). `end_offset` is the offset behind the element.
static bool pattern_element_matches(String pattern, uint64_t offset, uint8_t byte, bool is_case_insensitive,
                                    uint64_t *end_offset) {
    uint8_t first = pattern.data[offset];
    *end_offset = offset + 1;
    if (first == '?') return byte != '/';
    if (first == '[') {
        GitIgnoreBracketResult result = bracket_expression_match(pattern, offset, byte, is_case_insensitive, end_offset);
        if (result == GitIgnoreBracketResult::Malformed) *end_offset = pattern.size;
        return result == GitIgnoreBracketResult::Matched && byte != '/';
    }
    if (first == '\\') {
        if (offset + 1 >= pattern.size) return false;
        *end_offset = offset + 2;
        // git compares an escaped byte as it is written, also when it has folded the text to lowercase.
        return pattern.data[offset + 1] == byte;
    }
    return (is_case_insensitive ? ascii_to_lower(first) : first) == byte;
}

enum struct GitIgnoreMatchResult : uint8_t {
    NotMatched,
    Matched,
    GivenUp,
};

struct GitIgnoreMatch {
    GitIgnoreMatchResult result;
    uint64_t work;   // the steps of the call so far, those of this match among them
};

// Whether the pattern from `pattern_start_offset` on matches the text from `text_start_offset` on,
// by the rules of git's wildmatch for path names: "?", a bracket expression and a run of stars match
// no '/'; a run of two or more stars that stands between separators, or between a separator and the
// end, spans directories, and "**/" also matches nothing at all. A run at `pattern_start_offset`
// counts as standing behind a separator, which is how git treats the first wildcard of a pattern.
//
// Only two places are ever returned to: the last run of stars in the current path component, and
// the last run that spans directories. A component of the text matches a component of the pattern
// or it does not, whatever the components before it did, and a later start for a spanning run can
// reach nothing that an earlier one could not, so no other choice needs to be revisited.
// `match_work` steps are already spent on this match and `work` on the call before it. GivenUp when
// the match passes GIT_IGNORE_MATCH_WORK_LIMIT or the call GIT_IGNORE_CALL_WORK_LIMIT.
static GitIgnoreMatch wildcard_pattern_matches(String pattern, uint64_t pattern_start_offset, const GitIgnoreMatchText *text,
                                               uint64_t text_start_offset, bool is_case_insensitive, uint64_t match_work,
                                               uint64_t work) {
    GitIgnoreMatchResult result = GitIgnoreMatchResult::GivenUp;
    uint64_t work_limit = minimum<uint64_t>(work + GIT_IGNORE_MATCH_WORK_LIMIT, GIT_IGNORE_CALL_WORK_LIMIT);
    uint64_t spent = work + match_work;
    uint64_t pattern_offset = pattern_start_offset;
    uint64_t text_offset = text_start_offset;
    uint64_t star_pattern_offset = INVALID_OFFSET;
    uint64_t star_text_offset = 0;
    uint64_t spanning_pattern_offset = INVALID_OFFSET;
    uint64_t spanning_text_offset = 0;
    while (spent <= work_limit) {
        bool is_mismatch = false;
        if (pattern_offset == pattern.size) {
            if (text_offset == text->size) {
                result = GitIgnoreMatchResult::Matched;
                break;
            }
            is_mismatch = true;
        } else if (pattern.data[pattern_offset] == '*') {
            uint64_t run_end_offset = pattern_offset + 1;
            while (run_end_offset < pattern.size && pattern.data[run_end_offset] == '*') run_end_offset += 1;
            spent += run_end_offset - pattern_offset;
            bool is_behind_separator = pattern_offset == pattern_start_offset || pattern.data[pattern_offset - 1] == '/';
            bool is_at_end = run_end_offset == pattern.size;
            bool is_before_separator = !is_at_end && pattern.data[run_end_offset] == '/';
            bool is_before_escaped_separator = run_end_offset + 1 < pattern.size && pattern.data[run_end_offset] == '\\' &&
                                               pattern.data[run_end_offset + 1] == '/';
            bool is_spanning = run_end_offset - pattern_offset >= 2 && is_behind_separator &&
                               (is_at_end || is_before_separator || is_before_escaped_separator);
            if (!is_spanning) {
                star_pattern_offset = run_end_offset;
                star_text_offset = text_offset;
                pattern_offset = run_end_offset;
            } else if (is_at_end) {
                result = GitIgnoreMatchResult::Matched;
                break;
            } else {
                star_pattern_offset = INVALID_OFFSET;
                spanning_text_offset = text_offset;
                if (is_before_separator) {
                    // "**/" may stand for no directory at all: first try what follows it right here.
                    spanning_pattern_offset = run_end_offset + 1;
                    pattern_offset = spanning_pattern_offset;
                } else {
                    spanning_pattern_offset = run_end_offset + 2;
                    is_mismatch = true;
                }
            }
        } else if (text_offset < text->size) {
            uint8_t byte = match_text_byte(text, text_offset, is_case_insensitive);
            uint64_t element_end_offset = 0;
            bool is_matched =
                pattern_element_matches(pattern, pattern_offset, byte, is_case_insensitive, &element_end_offset);
            spent += element_end_offset - pattern_offset;
            if (is_matched) {
                pattern_offset = element_end_offset;
                text_offset += 1;
                if (byte == '/') star_pattern_offset = INVALID_OFFSET;
            } else {
                is_mismatch = true;
            }
        } else {
            is_mismatch = true;
        }

        if (is_mismatch) {
            spent += 1;
            if (star_pattern_offset != INVALID_OFFSET && star_text_offset < text->size &&
                match_text_byte(text, star_text_offset, false) != '/') {
                star_text_offset += 1;
                pattern_offset = star_pattern_offset;
                text_offset = star_text_offset;
            } else if (spanning_pattern_offset != INVALID_OFFSET) {
                uint64_t separator_offset = match_text_find_separator(text, spanning_text_offset);
                if (separator_offset == INVALID_OFFSET) {
                    spent += text->size - spanning_text_offset;
                    result = GitIgnoreMatchResult::NotMatched;
                    break;
                }
                spent += separator_offset - spanning_text_offset;
                spanning_text_offset = separator_offset + 1;
                star_pattern_offset = INVALID_OFFSET;
                pattern_offset = spanning_pattern_offset;
                text_offset = spanning_text_offset;
            } else {
                result = GitIgnoreMatchResult::NotMatched;
                break;
            }
        }
    }
    return GitIgnoreMatch{result, spent};
}

// Whether the last bytes alone show that a pattern with wildcards cannot match a name, which settles
// most pairs without the matcher: a pattern that ends with an ordinary byte, escaped or not, matches
// only what ends with that byte. A byte that may be a wildcard or close a bracket expression says
// nothing, and neither does '/', because a "**/" at the end may match nothing ("ab**//" matches "ab").
static bool last_bytes_exclude_match(String pattern_text, String name, bool is_case_insensitive) {
    uint8_t pattern_last = pattern_text.data[pattern_text.size - 1];
    uint8_t name_last = name.data[name.size - 1];
    if (is_wildcard_byte(pattern_last) || pattern_last == ']' || pattern_last == '/') return false;
    return is_case_insensitive ? ascii_to_lower(pattern_last) != ascii_to_lower(name_last) : pattern_last != name_last;
}

// Both functions below take the steps of the call so far in `work`. They are GivenUp when
// wildcard_pattern_matches is or when the call has passed GIT_IGNORE_CALL_WORK_LIMIT. A pattern
// without wildcards that is as long as the text it is compared with takes its size in steps; one
// that is ruled out by its size, or by its first or last byte, takes none.
static GitIgnoreMatch pattern_matches_name(const GitIgnorePattern *pattern, String name, bool is_case_insensitive,
                                           uint64_t work) {
    String text = pattern->text;
    if (!pattern->has_wildcard) {
        if (text.size != name.size) return GitIgnoreMatch{GitIgnoreMatchResult::NotMatched, work};
        work += text.size;
        if (work > GIT_IGNORE_CALL_WORK_LIMIT) return GitIgnoreMatch{GitIgnoreMatchResult::GivenUp, work};
        bool is_equal = bytes_equal(text, name, is_case_insensitive);
        return GitIgnoreMatch{is_equal ? GitIgnoreMatchResult::Matched : GitIgnoreMatchResult::NotMatched, work};
    }

    uint8_t first = text.data[0];
    uint8_t name_first = name.data[0];
    if (is_case_insensitive) {
        first = ascii_to_lower(first);
        name_first = ascii_to_lower(name_first);
    }
    if (!is_wildcard_byte(first) && first != name_first) return GitIgnoreMatch{GitIgnoreMatchResult::NotMatched, work};
    if (last_bytes_exclude_match(text, name, is_case_insensitive))
        return GitIgnoreMatch{GitIgnoreMatchResult::NotMatched, work};

    GitIgnoreMatchText match_text = {};
    match_text.name = name;
    match_text.size = name.size;
    return wildcard_pattern_matches(text, 0, &match_text, 0, is_case_insensitive, 0, work);
}

// Whether an anchored pattern matches the entry `name` of the directory entered last.
static GitIgnoreMatch pattern_matches_path(const GitIgnore *ignore, const GitIgnorePattern *pattern, String name,
                                           uint64_t work) {
    bool is_case_insensitive = ignore->is_case_insensitive;
    GitIgnoreMatchText match_text = {};
    uint64_t pattern_directory_size = pattern->directory_path_size == 0 ? 0 : (uint64_t)pattern->directory_path_size + 1;
    if (pattern_directory_size < ignore->directory_path_size) {
        match_text.directory = {ignore->directory_path + pattern_directory_size,
                                ignore->directory_path_size - pattern_directory_size};
        match_text.name_offset = match_text.directory.size + 1;
    }
    match_text.name = name;
    match_text.size = match_text.name_offset + name.size;

    String text = pattern->text;
    if (!pattern->has_wildcard) {
        if (text.size != match_text.size) return GitIgnoreMatch{GitIgnoreMatchResult::NotMatched, work};
        work += text.size;
        if (work > GIT_IGNORE_CALL_WORK_LIMIT) return GitIgnoreMatch{GitIgnoreMatchResult::GivenUp, work};
        bool is_equal = match_text_equals(&match_text, text, is_case_insensitive);
        return GitIgnoreMatch{is_equal ? GitIgnoreMatchResult::Matched : GitIgnoreMatchResult::NotMatched, work};
    }

    if (last_bytes_exclude_match(text, name, is_case_insensitive))
        return GitIgnoreMatch{GitIgnoreMatchResult::NotMatched, work};

    uint64_t literal_size = 0;
    bool is_literal_part_equal = true;
    while (is_literal_part_equal && literal_size < text.size && !is_wildcard_byte(text.data[literal_size])) {
        uint8_t byte = text.data[literal_size];
        if (is_case_insensitive) byte = ascii_to_lower(byte);
        is_literal_part_equal =
            literal_size < match_text.size && byte == match_text_byte(&match_text, literal_size, is_case_insensitive);
        literal_size += 1;
    }
    if (!is_literal_part_equal) {
        work += literal_size;
        bool is_given_up = work > GIT_IGNORE_CALL_WORK_LIMIT;
        return GitIgnoreMatch{is_given_up ? GitIgnoreMatchResult::GivenUp : GitIgnoreMatchResult::NotMatched, work};
    }
    return wildcard_pattern_matches(text, literal_size, &match_text, literal_size, is_case_insensitive, literal_size, work);
}

enum struct GitIgnorePatternKind : uint8_t {
    Unmatchable,
    Literal,
    Wildcard,
};

// Classifies a pattern text and, when it is Literal, removes its escapes in place.
static GitIgnorePatternKind pattern_text_classify(uint8_t *data, uint64_t *size, bool is_case_insensitive) {
    String text = {data, *size};
    if (text.size == 0) return GitIgnorePatternKind::Unmatchable;
    bool has_wildcard = false;
    bool has_escape = false;
    uint64_t offset = 0;
    while (offset < text.size) {
        uint8_t byte = data[offset];
        if (byte == '\\') {
            if (offset + 1 >= text.size) return GitIgnorePatternKind::Unmatchable;
            // git folds the text to lowercase but compares an escaped byte as it is written.
            if (is_case_insensitive && is_ascii_upper(data[offset + 1])) return GitIgnorePatternKind::Unmatchable;
            has_escape = true;
            offset += 2;
        } else if (byte == '[') {
            uint64_t end_offset = 0;
            if (bracket_expression_match(text, offset, 0, is_case_insensitive, &end_offset) ==
                GitIgnoreBracketResult::Malformed) {
                return GitIgnorePatternKind::Unmatchable;
            }
            has_wildcard = true;
            offset = end_offset;
        } else {
            if (byte == '*' || byte == '?') has_wildcard = true;
            offset += 1;
        }
    }
    if (has_wildcard) return GitIgnorePatternKind::Wildcard;
    if (has_escape) {
        uint64_t unescaped_size = 0;
        for (uint64_t escaped_offset = 0; escaped_offset < text.size; escaped_offset += 1) {
            if (data[escaped_offset] == '\\') escaped_offset += 1;
            data[unescaped_size] = data[escaped_offset];
            unescaped_size += 1;
        }
        *size = unescaped_size;
    }
    return GitIgnorePatternKind::Literal;
}

// The size of a pattern line without its trailing spaces, as git trims them: a space behind a
// backslash stays, and a line that ends in a lone backslash is not trimmed at all.
static uint64_t pattern_line_trim(const uint8_t *line, uint64_t size) {
    uint64_t trailing_spaces_offset = INVALID_OFFSET;
    for (uint64_t offset = 0; offset < size; offset += 1) {
        if (line[offset] == ' ') {
            if (trailing_spaces_offset == INVALID_OFFSET) trailing_spaces_offset = offset;
            continue;
        }
        if (line[offset] == '\\') {
            offset += 1;
            if (offset >= size) return size;
        }
        trailing_spaces_offset = INVALID_OFFSET;
    }
    return trailing_spaces_offset == INVALID_OFFSET ? size : trailing_spaces_offset;
}

// Adds the pattern of one line, given without its line terminator. False when `patterns` is full.
static bool ignore_add_pattern(GitIgnore *ignore, uint8_t *line, uint64_t size, uint32_t directory_path_size) {
    if (size == 0 || line[0] == '#') return true;
    if (line[size - 1] == '\r') size -= 1;
    // git holds a pattern as a zero-terminated string, so a zero byte ends it.
    const uint8_t *zero_byte = (const uint8_t *)memchr(line, 0, size);
    if (zero_byte != nullptr) size = (uint64_t)(zero_byte - line);
    if (size > GIT_IGNORE_PATTERN_SIZE_LIMIT) {
        ignore->is_truncated = true;
        return true;
    }
    size = pattern_line_trim(line, size);

    GitIgnorePattern pattern = {};
    pattern.directory_path_size = directory_path_size;
    if (size > 0 && line[0] == '!') {
        pattern.is_negated = true;
        line += 1;
        size -= 1;
    }
    if (size > 0 && line[size - 1] == '/') {
        pattern.is_directory_only = true;
        size -= 1;
    }
    pattern.is_anchored = size > 0 && memchr(line, '/', size) != nullptr;
    if (size > 0 && line[0] == '/') {
        line += 1;
        size -= 1;
    }
    GitIgnorePatternKind kind = pattern_text_classify(line, &size, ignore->is_case_insensitive);
    if (kind == GitIgnorePatternKind::Unmatchable) return true;
    pattern.has_wildcard = kind == GitIgnorePatternKind::Wildcard;
    pattern.text = {line, size};

    GitIgnorePattern *added = array_append(&ignore->patterns);
    if (added == nullptr) {
        ignore->is_truncated = true;
        return false;
    }
    *added = pattern;
    return true;
}

// Adds the patterns of a pattern file whose content is `data`, which the patterns keep pointing
// into. With `is_cut` the content is only the beginning of the file, and what follows its last line
// terminator is the beginning of a line.
static void ignore_add_patterns(GitIgnore *ignore, uint8_t *data, uint64_t size, bool is_cut, uint32_t directory_path_size) {
    uint64_t line_offset = string_starts_with(String{data, size}, string_literal("\xEF\xBB\xBF")) ? 3 : 0;
    while (line_offset < size) {
        uint64_t line_end_offset = string_find_byte(String{data, size}, '\n', line_offset);
        if (line_end_offset == INVALID_OFFSET) {
            if (is_cut) break;
            line_end_offset = size;
        }
        if (!ignore_add_pattern(ignore, data + line_offset, line_end_offset - line_offset, directory_path_size)) break;
        line_offset = line_end_offset + 1;
    }
}

// Without O_NONBLOCK, opening a pipe that somebody put in the place of a pattern file would wait for a writer.
constexpr int32_t PATTERN_FILE_OPEN_FLAGS = O_RDONLY | O_CLOEXEC | O_NONBLOCK;

// open() of `path`, below the directory open as `directory_descriptor` unless that is AT_FDCWD or
// `path` is absolute, again while a signal interrupts it.
static int32_t pattern_file_open(int32_t directory_descriptor, const char *path, int32_t flags) {
    int32_t descriptor = -1;
    do {
        descriptor = directory_descriptor == AT_FDCWD ? open(path, flags) : openat(directory_descriptor, path, flags);
    } while (descriptor < 0 && errno == EINTR);
    return descriptor;
}

// Adds the patterns of the pattern file open as `descriptor`, which is closed, as those of the
// directory whose path has `directory_path_size` bytes. Does nothing for a descriptor below zero.
static void ignore_load_descriptor(GitIgnore *ignore, int32_t descriptor, uint32_t directory_path_size) {
    if (descriptor < 0) return;
    struct stat status;
    if (fstat(descriptor, &status) != 0 || !S_ISREG(status.st_mode) || status.st_size <= 0) {
        close(descriptor);
        return;
    }
    bool is_cut = (uint64_t)status.st_size > GIT_IGNORE_FILE_SIZE_LIMIT;
    uint64_t size = is_cut ? GIT_IGNORE_FILE_SIZE_LIMIT : (uint64_t)status.st_size;
    uint64_t used_size_before = ignore->arena.used_size;
    uint64_t pattern_count_before = ignore->patterns.count;
    uint8_t *data = arena_allocate(&ignore->arena, size, 1);
    if (data == nullptr) {
        ignore->is_truncated = true;
        close(descriptor);
        return;
    }
    uint64_t read_size = 0;
    while (read_size < size) {
        ssize_t result = read(descriptor, data + read_size, size - read_size);
        if (result < 0 && errno == EINTR) continue;
        if (result <= 0) break;
        read_size += (uint64_t)result;
    }
    close(descriptor);
    if (is_cut) ignore->is_truncated = true;
    // As in git, a file that cannot be read to its end holds no patterns: its last line may be cut.
    if (read_size == size) ignore_add_patterns(ignore, data, size, is_cut, directory_path_size);
    if (ignore->patterns.count == pattern_count_before) arena_rewind(&ignore->arena, used_size_before);
}

// Copies `path` into `buffer` as a zero-terminated string. False when it does not fit or holds a
// zero byte, in which case no file can have this path.
static bool path_copy_to_buffer(String path, char *buffer, uint64_t buffer_size) {
    if (path.size == 0 || path.size >= buffer_size || memchr(path.data, 0, path.size) != nullptr) return false;
    memcpy(buffer, path.data, path.size);
    buffer[path.size] = 0;
    return true;
}

void git_ignore_create(GitIgnore *ignore, String work_tree_path, String info_exclude_path, String global_excludes_path,
                       bool is_case_insensitive) {
    *ignore = {};
    ignore->arena = arena_create(GIT_IGNORE_ARENA_SIZE);
    ignore->patterns = array_create<GitIgnorePattern>(GIT_IGNORE_PATTERN_LIMIT);
    ignore->is_case_insensitive = is_case_insensitive;
    char path[PATH_MAX];
    // A work tree whose path open() cannot take has no .gitignore that could be read.
    if (path_copy_to_buffer(work_tree_path, path, sizeof(path))) {
        ignore->work_tree_path = string_copy(work_tree_path, &ignore->arena);
    } else {
        ignore->is_truncated = work_tree_path.size != 0;
    }
    ignore->directory_path = arena_allocate(&ignore->arena, GIT_IGNORE_PATH_SIZE_LIMIT, 1);
    ASSERT(ignore->directory_path != nullptr &&
           (ignore->work_tree_path.data != nullptr || ignore->work_tree_path.size == 0));

    if (path_copy_to_buffer(global_excludes_path, path, sizeof(path))) {
        ignore_load_descriptor(ignore, pattern_file_open(AT_FDCWD, path, PATTERN_FILE_OPEN_FLAGS), 0);
    }
    if (path_copy_to_buffer(info_exclude_path, path, sizeof(path))) {
        ignore_load_descriptor(ignore, pattern_file_open(AT_FDCWD, path, PATTERN_FILE_OPEN_FLAGS), 0);
    }
}

void git_ignore_destroy(GitIgnore *ignore) {
    array_destroy(&ignore->patterns);
    arena_destroy(&ignore->arena);
    *ignore = {};
}

static bool directory_name_is_valid(String name) {
    if (name.size == 0 || name.size > GIT_IGNORE_PATH_SIZE_LIMIT) return false;
    if (name.data[0] == '.' && (name.size == 1 || (name.size == 2 && name.data[1] == '.'))) return false;
    return memchr(name.data, '/', name.size) == nullptr && memchr(name.data, 0, name.size) == nullptr;
}

// Loads the .gitignore of the directory entered last, whose path is held.
static void ignore_load_directory_file(GitIgnore *ignore) {
    String work_tree_path = ignore->work_tree_path;
    if (work_tree_path.size == 0) return;
    String directory_path = {ignore->directory_path, ignore->directory_path_size};
    // git does not read a .gitignore that is a symbolic link.
    int32_t flags = PATTERN_FILE_OPEN_FLAGS | O_NOFOLLOW;
    char path[PATH_MAX];
    StringBuilder builder = {(uint8_t *)path, 0, sizeof(path) - 1, false};
    string_builder_append(&builder, work_tree_path);
    if (work_tree_path.data[work_tree_path.size - 1] != '/') string_builder_append_byte(&builder, '/');
    if (directory_path.size > 0) {
        string_builder_append(&builder, directory_path);
        string_builder_append_byte(&builder, '/');
    }
    string_builder_append(&builder, string_literal(".gitignore"));
    int32_t descriptor = -1;
    if (!builder.is_truncated) {
        path[builder.size] = 0;
        descriptor = pattern_file_open(AT_FDCWD, path, flags);
    } else {
        // git opens the file by its path below the work tree, and reads it when that path fits
        // into PATH_MAX although the whole path does not.
        builder.size = 0;
        builder.is_truncated = false;
        if (directory_path.size > 0) {
            string_builder_append(&builder, directory_path);
            string_builder_append_byte(&builder, '/');
        }
        string_builder_append(&builder, string_literal(".gitignore"));
        if (builder.is_truncated) return;
        path[builder.size] = 0;
        int32_t work_tree_descriptor =
            pattern_file_open(AT_FDCWD, (const char *)work_tree_path.data, O_RDONLY | O_CLOEXEC | O_DIRECTORY);
        if (work_tree_descriptor < 0) return;
        descriptor = pattern_file_open(work_tree_descriptor, path, flags);
        close(work_tree_descriptor);
    }
    ignore_load_descriptor(ignore, descriptor, (uint32_t)directory_path.size);
}

void git_ignore_enter_directory(GitIgnore *ignore, String name) {
    if (ignore->depth == UINT32_MAX) return;
    uint32_t level = ignore->depth;
    ignore->depth += 1;
    if (level >= GIT_IGNORE_DEPTH_LIMIT) {
        ignore->is_truncated = true;
        return;
    }
    ignore->pattern_count_at_depth[level] = ignore->patterns.count;
    ignore->arena_used_size_at_depth[level] = ignore->arena.used_size;
    if (level > 0) {
        uint64_t separator_size = ignore->directory_path_size > 0 ? 1 : 0;
        uint64_t room = GIT_IGNORE_PATH_SIZE_LIMIT - ignore->directory_path_size;
        bool is_held = ignore->arena_used_size_at_depth[level - 1] != DIRECTORY_PATH_NOT_HELD &&
                       directory_name_is_valid(name) && separator_size <= room && name.size <= room - separator_size;
        if (!is_held) {
            ignore->arena_used_size_at_depth[level] = DIRECTORY_PATH_NOT_HELD;
            ignore->is_truncated = true;
            return;
        }
        if (separator_size > 0) ignore->directory_path[ignore->directory_path_size] = '/';
        memcpy(ignore->directory_path + ignore->directory_path_size + separator_size, name.data, name.size);
        ignore->directory_path_size += separator_size + name.size;
    }
    ignore_load_directory_file(ignore);
}

void git_ignore_leave_directory(GitIgnore *ignore) {
    if (ignore->depth == 0) return;
    ignore->depth -= 1;
    uint32_t level = ignore->depth;
    if (level >= GIT_IGNORE_DEPTH_LIMIT || ignore->arena_used_size_at_depth[level] == DIRECTORY_PATH_NOT_HELD) return;
    ASSERT(ignore->pattern_count_at_depth[level] <= ignore->patterns.count);
    ignore->patterns.count = ignore->pattern_count_at_depth[level];
    arena_rewind(&ignore->arena, ignore->arena_used_size_at_depth[level]);
    if (level > 0) {
        // The name that the matching enter appended holds no '/', so the last one stands before it.
        uint64_t separator_offset = string_find_last_byte(String{ignore->directory_path, ignore->directory_path_size}, '/');
        ignore->directory_path_size = separator_offset == INVALID_OFFSET ? 0 : separator_offset;
    }
}

bool git_ignore_is_ignored(GitIgnore *ignore, String name, bool is_directory) {
    if (name.size == 0) return false;
    bool is_directory_path_held =
        ignore->depth == 0 || (ignore->depth <= GIT_IGNORE_DEPTH_LIMIT &&
                               ignore->arena_used_size_at_depth[ignore->depth - 1] != DIRECTORY_PATH_NOT_HELD);
    uint64_t work = 0;
    for (uint64_t pattern_index = ignore->patterns.count; pattern_index > 0; pattern_index -= 1) {
        const GitIgnorePattern *pattern = &ignore->patterns.items[pattern_index - 1];
        if (pattern->is_directory_only && !is_directory) continue;
        if (pattern->is_anchored && !is_directory_path_held) continue;
        GitIgnoreMatch match = pattern->is_anchored ? pattern_matches_path(ignore, pattern, name, work)
                                                    : pattern_matches_name(pattern, name, ignore->is_case_insensitive, work);
        work = match.work;
        if (match.result == GitIgnoreMatchResult::NotMatched) continue;
        if (match.result == GitIgnoreMatchResult::Matched) return !pattern->is_negated;
        ignore->is_truncated = true;
        if (work > GIT_IGNORE_CALL_WORK_LIMIT) return false;
    }
    return false;
}

bool git_ignore_is_path_ignored(GitIgnore *ignore, String path, bool is_directory) {
    ASSERT(ignore->depth == 0);
    git_ignore_enter_directory(ignore, String{});
    bool is_ignored = false;
    uint64_t offset = 0;
    while (offset < path.size && path.data[offset] == '/') offset += 1;
    while (offset < path.size) {
        uint64_t name_end_offset = string_find_byte(path, '/', offset);
        if (name_end_offset == INVALID_OFFSET) name_end_offset = path.size;
        String name = string_slice(path, offset, name_end_offset);
        offset = name_end_offset;
        while (offset < path.size && path.data[offset] == '/') offset += 1;
        bool is_last_name = offset == path.size;
        is_ignored = git_ignore_is_ignored(ignore, name, is_last_name ? is_directory : true);
        if (is_ignored || is_last_name) break;
        git_ignore_enter_directory(ignore, name);
    }
    while (ignore->depth > 0) git_ignore_leave_directory(ignore);
    return is_ignored;
}
