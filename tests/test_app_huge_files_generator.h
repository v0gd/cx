#pragma once

#include <fcntl.h>
#include <unistd.h>

#include "base/base.h"
#include "base/memory.h"
#include "base/string.h"

// Files that are built to break an editor, written straight to disk in blocks so that a file of
// many gigabytes costs the generator a few megabytes. Every file is a function of its kind and its
// size alone.

enum struct HugeFileKind : uint8_t {
    Source,                  // lines of mixed length, some of them with Unicode, "\n"
    SourceCarriageReturns,   // the same lines with "\r\n" and without a line terminator at the end
    RepeatedBytes,           // one line: `pattern` again and again
    CombiningMarks,          // one line: a letter and ten million combining marks, again and again
    JoinedPictographs,       // one line: pictographs, each joined to the next by U+200D
    SegmentEdges,            // one line in which every 8192nd byte starts a character of 2 to 4 bytes
    SegmentEdgeTerminators,  // lines of 8191 bytes and "\r\n", so that "\n" is every 8192nd byte
    EmptyLines,
    IdenticalLines,          // "the same line of text, again and again\n"
    LastByteLines,           // lines that differ only in the byte in front of "\n"
    OpenedConstruct,         // source lines behind a first line `pattern` that opens what they then lie inside
    NestedBrackets,          // 100,000 levels of each of ( [ { on one line each, lines of them, then all closed
    ShortConstructs,         // every line opens and closes a string, a comment and a template expression: `pattern`
    ManyConstructs,          // `pattern` again and again: lines that open and close a construct that spans lines
};

struct HugeFileWriter {
    int32_t descriptor;
    uint8_t *block;
    uint64_t block_size;
    uint64_t written_size;
    uint64_t size;   // nothing is written beyond it
    bool has_failed;
};

constexpr uint64_t HUGE_FILE_BLOCK_CAPACITY = 4ull << 20;

static inline void huge_file_flush(HugeFileWriter *writer) {
    uint64_t offset = 0;
    while (offset < writer->block_size && !writer->has_failed) {
        ssize_t written = write(writer->descriptor, writer->block + offset, writer->block_size - offset);
        if (written <= 0) writer->has_failed = true;
        offset += written > 0 ? (uint64_t)written : 0;
    }
    writer->block_size = 0;
}

static inline bool huge_file_is_full(const HugeFileWriter *writer) {
    return writer->written_size >= writer->size || writer->has_failed;
}

static inline void huge_file_append(HugeFileWriter *writer, const void *bytes, uint64_t size) {
    const uint8_t *source = (const uint8_t *)bytes;
    size = minimum(size, writer->size - writer->written_size);
    writer->written_size += size;
    while (size > 0) {
        uint64_t part = minimum(size, HUGE_FILE_BLOCK_CAPACITY - writer->block_size);
        memcpy(writer->block + writer->block_size, source, part);
        writer->block_size += part;
        source += part;
        size -= part;
        if (writer->block_size == HUGE_FILE_BLOCK_CAPACITY) huge_file_flush(writer);
    }
}

static inline void huge_file_append_text(HugeFileWriter *writer, const char *text) {
    huge_file_append(writer, text, strlen(text));
}

static inline void huge_file_append_repeated(HugeFileWriter *writer, String pattern, uint64_t size) {
    static uint8_t repeated[1 << 16];
    uint64_t repeated_size = sizeof(repeated) - sizeof(repeated) % pattern.size;
    for (uint64_t offset = 0; offset < repeated_size; offset += pattern.size)
        memcpy(repeated + offset, pattern.data, pattern.size);
    size = minimum(size, writer->size - writer->written_size);
    while (size > 0) {
        uint64_t part = minimum(size, repeated_size);
        huge_file_append(writer, repeated, part);
        size -= part;
    }
}

static inline uint64_t huge_file_random(uint64_t *state) {
    *state ^= *state << 13;
    *state ^= *state >> 7;
    *state ^= *state << 17;
    return *state;
}

// One line of source text without its line terminator: code of a C-like language, with every
// 16th line a comment that carries Unicode (two, three and four bytes, a combining mark, a wide
// cluster) and every 4096th line 20 KB long.
static inline uint64_t huge_file_source_line(uint64_t line, uint64_t *random, uint8_t *bytes, uint64_t capacity) {
    static const char *const STATEMENTS[] = {
        "    value += table->entries[index].count * 3 + \"text\"[0];",
        "    if (value > limit) { return value - limit; }",
        "    for (uint32_t index = 0; index < count; index += 1) total += items[index];",
        "static uint64_t table_value(const Table *table, uint32_t index) {",
        "}",
        "",
        "\tswitch (kind) { case 'a': break; default: return 0x1F; }",
        "    const char *name = \"a string with \\\"quotes\\\" and a // that is no comment\";",
    };
    uint64_t value = huge_file_random(random);
    int32_t size = 0;
    if (line % 4096 == 4095) {
        size = snprintf((char *)bytes, capacity, "    static const char *long_line_%llu = \"", (unsigned long long)line);
        while ((uint64_t)size + 64 < 20000 && (uint64_t)size + 64 < capacity) {
            size +=
                snprintf((char *)bytes + size, capacity - (uint64_t)size, "word%llu ", (unsigned long long)(value % 977));
            value = huge_file_random(random);
        }
        size += snprintf((char *)bytes + size, capacity - (uint64_t)size, "\";");
    } else if (line % 16 == 7) {
        size = snprintf((char *)bytes, capacity,
                        "    // line %llu: na\xC3\xAFve caf\x65\xCC\x81, \xE2\x82\xAC 12, \xE6\xBC\xA2\xE5\xAD\x97, "
                        "\xF0\x9F\x98\x80 and \xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x92\xBB",
                        (unsigned long long)line);
    } else {
        size = snprintf((char *)bytes, capacity, "%s", STATEMENTS[value % 8]);
        if (value % 5 == 0)
            size += snprintf((char *)bytes + size, capacity - (uint64_t)size, "   // %llu", (unsigned long long)line);
    }
    return (uint64_t)size;
}

static inline void huge_file_append_source(HugeFileWriter *writer, const char *line_terminator, bool has_last_terminator) {
    static uint8_t line_bytes[32768];
    uint64_t random = 0x9E3779B97F4A7C15ull;
    uint64_t terminator_size = strlen(line_terminator);
    for (uint64_t line = 0; !huge_file_is_full(writer); line += 1) {
        uint64_t line_size = huge_file_source_line(line, &random, line_bytes, sizeof(line_bytes));
        uint64_t remaining_size = writer->size - writer->written_size;
        // The file ends in a whole line: what is left of its size is filled with a comment.
        if (line_size + terminator_size + 4 + terminator_size > remaining_size) {
            uint64_t last_terminator_size = has_last_terminator ? terminator_size : 0;
            line_size = remaining_size - last_terminator_size;
            memset(line_bytes, '/', minimum<uint64_t>(line_size, sizeof(line_bytes)));
            huge_file_append(writer, line_bytes, line_size);
            if (has_last_terminator) huge_file_append(writer, line_terminator, terminator_size);
            break;
        }
        huge_file_append(writer, line_bytes, line_size);
        huge_file_append(writer, line_terminator, terminator_size);
    }
}

// False when the file could not be written whole. `pattern` is what the kinds that name it take.
static inline bool huge_file_write(String path, HugeFileKind kind, uint64_t size, String pattern) {
    static uint8_t block[HUGE_FILE_BLOCK_CAPACITY];
    HugeFileWriter writer = {};
    writer.descriptor = open((const char *)path.data, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (writer.descriptor < 0) return false;
    writer.block = block;
    writer.size = size;
    switch (kind) {
    case HugeFileKind::Source: huge_file_append_source(&writer, "\n", true); break;
    case HugeFileKind::SourceCarriageReturns: huge_file_append_source(&writer, "\r\n", false); break;
    case HugeFileKind::RepeatedBytes: huge_file_append_repeated(&writer, pattern, size); break;
    case HugeFileKind::CombiningMarks:
        while (!huge_file_is_full(&writer)) {
            huge_file_append_text(&writer, "e");
            huge_file_append_repeated(&writer, string_literal("\xCC\x81"), 20000000);
        }
        break;
    case HugeFileKind::JoinedPictographs:
        huge_file_append_repeated(&writer, string_literal("\xF0\x9F\x91\xA9\xE2\x80\x8D"), size);
        break;
    case HugeFileKind::SegmentEdges: {
        // Bytes 8191, 8192 * 2 - 1, … start characters of 2, 3 and 4 bytes in turn, which so lie
        // across every multiple of 8192; the bytes between are letters and spaces.
        static const char *const CHARACTERS[] = {"\xC3\xA9", "\xE2\x82\xAC", "\xF0\x9F\x98\x80"};
        static uint8_t filler[8192];
        for (uint32_t index = 0; index < sizeof(filler); index += 1)
            filler[index] = index % 9 == 8 ? ' ' : (uint8_t)('a' + index % 26);
        uint64_t next_character = 8191;
        for (uint64_t round = 0; !huge_file_is_full(&writer); round += 1) {
            huge_file_append(&writer, filler, next_character - writer.written_size);
            huge_file_append_text(&writer, CHARACTERS[round % 3]);
            next_character += 8192;
        }
        break;
    }
    case HugeFileKind::SegmentEdgeTerminators: {
        static uint8_t line[8193];
        memset(line, 'x', 8190);
        memcpy(line + 8190, "\r\n", 2);
        // A first line of one byte more moves every "\r\n" across a multiple of 8192.
        huge_file_append_text(&writer, "y");
        while (!huge_file_is_full(&writer)) huge_file_append(&writer, line, 8192);
        break;
    }
    case HugeFileKind::EmptyLines: huge_file_append_repeated(&writer, string_literal("\n"), size); break;
    case HugeFileKind::IdenticalLines:
        huge_file_append_repeated(&writer, string_literal("the same line of text, again and again\n"), size);
        break;
    case HugeFileKind::LastByteLines:
        for (uint64_t line = 0; !huge_file_is_full(&writer); line += 1) {
            uint8_t text[] = "a line that differs from the others in its last byte only: ?\n";
            text[sizeof(text) - 3] = (uint8_t)('!' + line % 90);
            huge_file_append(&writer, text, sizeof(text) - 1);
        }
        break;
    case HugeFileKind::OpenedConstruct:
        huge_file_append(&writer, pattern.data, pattern.size);
        huge_file_append_text(&writer, "\n");
        huge_file_append_source(&writer, "\n", true);
        break;
    case HugeFileKind::NestedBrackets: {
        constexpr uint64_t LEVEL_COUNT = 100000;
        static const char *const BRACKETS[] = {"(", "[", "{", ")", "]", "}"};
        for (uint32_t bracket = 0; bracket < 3; bracket += 1) {
            huge_file_append_repeated(&writer, string_from_c_string(BRACKETS[bracket]), LEVEL_COUNT);
            huge_file_append_text(&writer, "\n");
        }
        for (uint32_t bracket = 0; bracket < 3; bracket += 1) {
            for (uint64_t level = 0; level < LEVEL_COUNT; level += 1) {
                huge_file_append_text(&writer, BRACKETS[bracket]);
                huge_file_append_text(&writer, " value\n");
            }
        }
        for (uint32_t bracket = 6; bracket > 3; bracket -= 1) {
            for (uint64_t level = 0; level < LEVEL_COUNT; level += 1) {
                huge_file_append_text(&writer, BRACKETS[bracket - 1]);
                huge_file_append_text(&writer, "\n");
            }
        }
        for (uint32_t bracket = 6; bracket > 3; bracket -= 1) {
            huge_file_append_repeated(&writer, string_from_c_string(BRACKETS[bracket - 1]), LEVEL_COUNT);
            huge_file_append_text(&writer, "\n");
        }
        break;
    }
    case HugeFileKind::ManyConstructs: huge_file_append_repeated(&writer, pattern, size); break;
    case HugeFileKind::ShortConstructs:
        while (!huge_file_is_full(&writer)) {
            huge_file_append(&writer, pattern.data, pattern.size);
            huge_file_append_text(&writer, "\n");
        }
        break;
    }
    huge_file_flush(&writer);
    bool is_written = !writer.has_failed && (writer.written_size == size || kind == HugeFileKind::NestedBrackets);
    return close(writer.descriptor) == 0 && is_written;
}
