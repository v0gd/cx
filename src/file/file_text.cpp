#include "file/file_internal.h"

#include "base/string.h"
#include "text/utf8.h"

static const uint8_t UTF8_BYTE_ORDER_MARK[3] = {0xEF, 0xBB, 0xBF};
constexpr uint32_t BYTE_ORDER_MARK_CODE_POINT = 0xFEFF;
// A piece of at least this size is handed out as it lies in its store; smaller ones are gathered
// in the buffer, so that many small pieces do not become as many write calls.
constexpr uint64_t DIRECT_PIECE_SIZE_MINIMUM = 64ull << 10;
// The bytes worked through between two looks at the cancel request: about a millisecond.
constexpr uint64_t CANCEL_CHECK_SIZE = 4ull << 20;

// The bytes from the cursor to the end of its piece; empty only at the end of the snapshot.
static String encoded_text_cursor_piece_rest(const DocumentSnapshot *snapshot, EncodedTextCursor *cursor) {
    while (cursor->piece_index < snapshot->piece_count) {
        String piece = document_snapshot_piece_bytes(snapshot, cursor->piece_index);
        if (cursor->piece_offset < piece.size) return {piece.data + cursor->piece_offset, piece.size - cursor->piece_offset};
        cursor->piece_index += 1;
        cursor->piece_offset = 0;
    }
    return {};
}

// Decodes the code point at the cursor, also when its bytes lie in several pieces, and moves the
// cursor behind it. The size is 0 at the end of the snapshot.
static DecodedCodePoint encoded_text_cursor_decode(const DocumentSnapshot *snapshot, EncodedTextCursor *cursor) {
    String rest = encoded_text_cursor_piece_rest(snapshot, cursor);
    if (rest.size == 0) return {0, 0};
    DecodedCodePoint decoded = utf8_decode(rest.data, rest.size);
    if (decoded.code_point != INVALID_CODE_POINT || rest.size >= 4) {
        cursor->piece_offset += decoded.size;
        return decoded;
    }

    uint8_t window[4];
    uint64_t window_size = 0;
    EncodedTextCursor look_ahead = *cursor;
    while (window_size < sizeof(window)) {
        String look_ahead_rest = encoded_text_cursor_piece_rest(snapshot, &look_ahead);
        if (look_ahead_rest.size == 0) break;
        window[window_size] = look_ahead_rest.data[0];
        window_size += 1;
        look_ahead.piece_offset += 1;
    }
    decoded = utf8_decode(window, window_size);
    for (uint32_t consumed_size = 0; consumed_size < decoded.size; consumed_size += 1) {
        encoded_text_cursor_piece_rest(snapshot, cursor);
        cursor->piece_offset += 1;
    }
    return decoded;
}

static void utf16_write_unit(uint8_t *bytes, uint32_t unit, bool is_big_endian) {
    bytes[is_big_endian ? 0 : 1] = (uint8_t)(unit >> 8);
    bytes[is_big_endian ? 1 : 0] = (uint8_t)(unit & 0xFF);
}

static uint32_t utf16_read_unit(const uint8_t *bytes, bool is_big_endian) {
    return is_big_endian ? ((uint32_t)bytes[0] << 8) | bytes[1] : ((uint32_t)bytes[1] << 8) | bytes[0];
}

// Writes the UTF-16 form of a Unicode scalar value to `bytes` (room for 4) and returns its size.
static uint64_t utf16_encode(uint32_t code_point, bool is_big_endian, uint8_t *bytes) {
    if (code_point < 0x10000) {
        utf16_write_unit(bytes, code_point, is_big_endian);
        return 2;
    }
    uint32_t offset = code_point - 0x10000;
    utf16_write_unit(bytes, 0xD800 + (offset >> 10), is_big_endian);
    utf16_write_unit(bytes + 2, 0xDC00 + (offset & 0x3FF), is_big_endian);
    return 4;
}

FileResult encoded_text_measure(EncodedText *text, const DocumentSnapshot *snapshot, FileEncoding encoding,
                                bool has_byte_order_mark, JobControl *control) {
    *text = {};
    text->snapshot = snapshot;
    text->encoding = encoding;
    text->has_byte_order_mark = has_byte_order_mark;

    uint64_t piece_size_sum = 0;
    for (uint64_t piece_index = 0; piece_index < snapshot->piece_count; piece_index += 1) {
        if (__builtin_add_overflow(piece_size_sum, snapshot->pieces[piece_index].size, &piece_size_sum)) {
            return FileResult::VerifyFailed;
        }
    }
    if (piece_size_sum != snapshot->size) return FileResult::VerifyFailed;

    if (encoding == FileEncoding::Utf8) {
        uint64_t mark_size = has_byte_order_mark ? sizeof(UTF8_BYTE_ORDER_MARK) : 0;
        if (__builtin_add_overflow(piece_size_sum, mark_size, &text->size)) return FileResult::VerifyFailed;
        return FileResult::Ok;
    }

    // Every code point takes at least one byte that is in memory, so the count cannot overflow.
    uint64_t unit_count = has_byte_order_mark ? 1 : 0;
    uint64_t unchecked_size = 0;
    EncodedTextCursor cursor = {};
    for (;;) {
        String rest = encoded_text_cursor_piece_rest(snapshot, &cursor);
        if (rest.size == 0) break;
        uint64_t ascii_size = utf8_ascii_prefix_size({rest.data, minimum(rest.size, CANCEL_CHECK_SIZE)});
        if (ascii_size > 0) {
            unit_count += ascii_size;
            cursor.piece_offset += ascii_size;
            unchecked_size += ascii_size;
        } else {
            DecodedCodePoint decoded = encoded_text_cursor_decode(snapshot, &cursor);
            if (decoded.code_point == INVALID_CODE_POINT) return FileResult::NotEncodable;
            unit_count += decoded.code_point < 0x10000 ? 1 : 2;
            unchecked_size += decoded.size;
        }
        if (unchecked_size >= CANCEL_CHECK_SIZE) {
            unchecked_size = 0;
            if (job_control_is_cancel_requested(control)) return FileResult::Cancelled;
        }
    }
    text->size = unit_count * 2;
    return FileResult::Ok;
}

static String encoded_text_next_utf8(const EncodedText *text, EncodedTextCursor *cursor, uint8_t *buffer) {
    uint64_t buffered_size = 0;
    if (!cursor->has_passed_byte_order_mark) {
        cursor->has_passed_byte_order_mark = true;
        if (text->has_byte_order_mark) {
            memcpy(buffer, UTF8_BYTE_ORDER_MARK, sizeof(UTF8_BYTE_ORDER_MARK));
            buffered_size = sizeof(UTF8_BYTE_ORDER_MARK);
        }
    }
    while (buffered_size < FILE_TRANSFER_SIZE) {
        String rest = encoded_text_cursor_piece_rest(text->snapshot, cursor);
        if (rest.size == 0) break;
        if (rest.size >= DIRECT_PIECE_SIZE_MINIMUM) {
            if (buffered_size > 0) break;
            uint64_t direct_size = minimum(rest.size, FILE_TRANSFER_SIZE);
            cursor->piece_offset += direct_size;
            return {rest.data, direct_size};
        }
        uint64_t copied_size = minimum(rest.size, FILE_TRANSFER_SIZE - buffered_size);
        memcpy(buffer + buffered_size, rest.data, copied_size);
        buffered_size += copied_size;
        cursor->piece_offset += copied_size;
    }
    return {buffer, buffered_size};
}

static String encoded_text_next_utf16(const EncodedText *text, EncodedTextCursor *cursor, uint8_t *buffer) {
    bool is_big_endian = text->encoding == FileEncoding::Utf16BigEndian;
    uint64_t buffered_size = 0;
    if (!cursor->has_passed_byte_order_mark) {
        cursor->has_passed_byte_order_mark = true;
        if (text->has_byte_order_mark) buffered_size = utf16_encode(BYTE_ORDER_MARK_CODE_POINT, is_big_endian, buffer);
    }
    while (FILE_TRANSFER_SIZE - buffered_size >= 4) {
        String rest = encoded_text_cursor_piece_rest(text->snapshot, cursor);
        if (rest.size == 0) break;
        uint64_t ascii_size_limit = minimum(rest.size, (FILE_TRANSFER_SIZE - buffered_size) / 2);
        uint64_t ascii_size = utf8_ascii_prefix_size({rest.data, ascii_size_limit});
        if (ascii_size > 0) {
            for (uint64_t offset = 0; offset < ascii_size; offset += 1) {
                utf16_write_unit(buffer + buffered_size, rest.data[offset], is_big_endian);
                buffered_size += 2;
            }
            cursor->piece_offset += ascii_size;
            continue;
        }
        DecodedCodePoint decoded = encoded_text_cursor_decode(text->snapshot, cursor);
        ASSERT(decoded.size > 0 && decoded.code_point != INVALID_CODE_POINT);
        buffered_size += utf16_encode(decoded.code_point, is_big_endian, buffer + buffered_size);
    }
    return {buffer, buffered_size};
}

String encoded_text_next(const EncodedText *text, EncodedTextCursor *cursor, uint8_t *buffer) {
    if (text->encoding == FileEncoding::Utf8) return encoded_text_next_utf8(text, cursor, buffer);
    return encoded_text_next_utf16(text, cursor, buffer);
}

DocumentSnapshot document_snapshot_from_bytes(String bytes, Piece *piece) {
    *piece = {};
    piece->size = bytes.size;
    DocumentSnapshot snapshot = {};
    snapshot.pieces = piece;
    snapshot.piece_count = 1;
    snapshot.original_data = bytes.data;
    snapshot.size = bytes.size;
    return snapshot;
}

static bool bytes_start_with(String bytes, const uint8_t *prefix, uint64_t prefix_size) {
    return bytes.size >= prefix_size && memcmp(bytes.data, prefix, prefix_size) == 0;
}

FileResult file_text_detect(String file_bytes, FileTextFormat *format, JobControl *control) {
    static const uint8_t UTF16_LITTLE_ENDIAN_MARK[2] = {0xFF, 0xFE};
    static const uint8_t UTF16_BIG_ENDIAN_MARK[2] = {0xFE, 0xFF};
    static const uint8_t UTF32_LITTLE_ENDIAN_MARK[4] = {0xFF, 0xFE, 0x00, 0x00};
    static const uint8_t UTF32_BIG_ENDIAN_MARK[4] = {0x00, 0x00, 0xFE, 0xFF};

    *format = {};
    if (bytes_start_with(file_bytes, UTF8_BYTE_ORDER_MARK, sizeof(UTF8_BYTE_ORDER_MARK))) {
        format->has_byte_order_mark = true;
        return FileResult::Ok;
    }
    bool is_utf32 = bytes_start_with(file_bytes, UTF32_LITTLE_ENDIAN_MARK, sizeof(UTF32_LITTLE_ENDIAN_MARK)) ||
                    bytes_start_with(file_bytes, UTF32_BIG_ENDIAN_MARK, sizeof(UTF32_BIG_ENDIAN_MARK));
    bool is_big_endian = bytes_start_with(file_bytes, UTF16_BIG_ENDIAN_MARK, sizeof(UTF16_BIG_ENDIAN_MARK));
    bool is_utf16 = is_big_endian || bytes_start_with(file_bytes, UTF16_LITTLE_ENDIAN_MARK, sizeof(UTF16_LITTLE_ENDIAN_MARK));
    if (!is_utf32 && !is_utf16) return FileResult::Ok;

    format->is_unconverted = true;
    if (is_utf32 || file_bytes.size > FILE_MEMORY_LOAD_SIZE_LIMIT || file_bytes.size % 2 != 0) return FileResult::Ok;

    uint64_t converted_size = 0;
    uint64_t offset = 2;
    while (offset < file_bytes.size) {
        if (job_control_is_cancel_requested(control)) return FileResult::Cancelled;
        uint64_t check_offset = minimum(file_bytes.size, offset + CANCEL_CHECK_SIZE);
        while (offset < check_offset) {
            uint32_t unit = utf16_read_unit(file_bytes.data + offset, is_big_endian);
            offset += 2;
            if (unit < 0x80) {
                converted_size += 1;
            } else if (unit < 0x800) {
                converted_size += 2;
            } else if (unit < 0xD800 || unit > 0xDFFF) {
                converted_size += 3;
            } else {
                if (unit > 0xDBFF || offset == file_bytes.size) return FileResult::Ok;
                uint32_t low_unit = utf16_read_unit(file_bytes.data + offset, is_big_endian);
                if (low_unit < 0xDC00 || low_unit > 0xDFFF) return FileResult::Ok;
                offset += 2;
                converted_size += 4;
            }
        }
    }
    format->is_unconverted = false;
    format->has_byte_order_mark = true;
    format->encoding = is_big_endian ? FileEncoding::Utf16BigEndian : FileEncoding::Utf16LittleEndian;
    format->converted_size = converted_size;
    return FileResult::Ok;
}

FileResult file_text_convert(String file_bytes, const FileTextFormat *format, uint8_t *converted, JobControl *control,
                             bool *is_identical) {
    *is_identical = false;
    bool is_big_endian = format->encoding == FileEncoding::Utf16BigEndian;
    uint64_t converted_offset = 0;
    uint64_t offset = 2;
    while (offset < file_bytes.size) {
        if (job_control_is_cancel_requested(control)) return FileResult::Cancelled;
        uint64_t check_offset = minimum(file_bytes.size, offset + CANCEL_CHECK_SIZE);
        while (offset < check_offset) {
            uint32_t code_point = utf16_read_unit(file_bytes.data + offset, is_big_endian);
            offset += 2;
            if (code_point >= 0xD800 && code_point <= 0xDFFF) {
                uint32_t low_unit = utf16_read_unit(file_bytes.data + offset, is_big_endian);
                offset += 2;
                code_point = 0x10000 + ((code_point - 0xD800) << 10) + (low_unit - 0xDC00);
            }
            uint8_t encoded[4];
            uint32_t encoded_size = utf8_encode(code_point, encoded);
            ASSERT(encoded_size <= format->converted_size - converted_offset);
            memcpy(converted + converted_offset, encoded, encoded_size);
            converted_offset += encoded_size;
        }
    }
    ASSERT(converted_offset == format->converted_size);

    // The contract converts only what converts back to the identical bytes, and saving goes
    // through the same encoder, so the check is made with it and not by reasoning.
    Piece piece;
    DocumentSnapshot snapshot = document_snapshot_from_bytes({converted, format->converted_size}, &piece);
    EncodedText encoded_text;
    FileResult result = encoded_text_measure(&encoded_text, &snapshot, format->encoding, true, control);
    if (result == FileResult::Cancelled) return result;
    if (result != FileResult::Ok || encoded_text.size != file_bytes.size) return FileResult::Ok;

    uint8_t *buffer = memory_reserve(FILE_TRANSFER_SIZE);
    EncodedTextCursor cursor = {};
    uint64_t compared_size = 0;
    bool is_equal = true;
    result = FileResult::Ok;
    for (;;) {
        if (job_control_is_cancel_requested(control)) {
            result = FileResult::Cancelled;
            break;
        }
        String encoded = encoded_text_next(&encoded_text, &cursor, buffer);
        if (encoded.size == 0) break;
        if (encoded.size > file_bytes.size - compared_size ||
            memcmp(encoded.data, file_bytes.data + compared_size, encoded.size) != 0) {
            is_equal = false;
            break;
        }
        compared_size += encoded.size;
    }
    memory_release(buffer, FILE_TRANSFER_SIZE);
    if (result != FileResult::Ok) return result;
    *is_identical = is_equal && compared_size == file_bytes.size;
    return FileResult::Ok;
}

void file_text_keep(FileText *text, String file_bytes, const FileTextFormat *format) {
    uint64_t mark_size = format->has_byte_order_mark ? sizeof(UTF8_BYTE_ORDER_MARK) : 0;
    text->bytes = {file_bytes.data + mark_size, file_bytes.size - mark_size};
    text->encoding = FileEncoding::Utf8;
    text->has_byte_order_mark = format->has_byte_order_mark;
    text->is_unconverted = format->is_unconverted;
}

FileResult file_text_scan(FileText *text, JobControl *control, bool should_report_progress) {
    String sample = string_slice(text->bytes, 0, FILE_LINE_TERMINATOR_SAMPLE_SIZE);
    uint64_t line_feed_count = 0;
    uint64_t carriage_return_line_feed_count = 0;
    for (uint64_t offset = string_find_byte(sample, '\n', 0); offset != INVALID_OFFSET;
         offset = string_find_byte(sample, '\n', offset + 1)) {
        if (offset > 0 && sample.data[offset - 1] == '\r') {
            carriage_return_line_feed_count += 1;
        } else {
            line_feed_count += 1;
        }
    }
    text->line_terminator = carriage_return_line_feed_count > line_feed_count ? LineTerminator::CarriageReturnLineFeed
                                                                               : LineTerminator::LineFeed;
    text->has_mixed_line_terminators = carriage_return_line_feed_count > 0 && line_feed_count > 0;

    text->is_valid_utf8 = true;
    uint64_t offset = 0;
    while (offset < text->bytes.size) {
        if (job_control_is_cancel_requested(control)) return FileResult::Cancelled;
        // A window ends where a decoding step of the whole text starts, so that no sequence is
        // judged in two halves.
        uint64_t window_end_offset = text->bytes.size;
        if (text->bytes.size - offset > CANCEL_CHECK_SIZE) {
            window_end_offset = utf8_step_start(text->bytes, offset + CANCEL_CHECK_SIZE);
        }
        if (!utf8_is_valid({text->bytes.data + offset, window_end_offset - offset})) {
            text->is_valid_utf8 = false;
            if (should_report_progress) job_control_add_done_size(control, text->bytes.size - offset);
            break;
        }
        if (should_report_progress) job_control_add_done_size(control, window_end_offset - offset);
        offset = window_end_offset;
    }
    return FileResult::Ok;
}

FileResult file_text_decode(String file_bytes, Arena *arena, FileText *text, JobControl *control) {
    *text = {};
    FileTextFormat format;
    FileResult result = file_text_detect(file_bytes, &format, control);
    if (result != FileResult::Ok) return result;

    uint64_t arena_used_size = arena->used_size;
    if (format.encoding != FileEncoding::Utf8) {
        uint8_t *converted = arena_allocate(arena, format.converted_size, 1);
        if (converted == nullptr) return FileResult::ArenaFull;
        bool is_identical = false;
        result = file_text_convert(file_bytes, &format, converted, control, &is_identical);
        if (result != FileResult::Ok) {
            arena_rewind(arena, arena_used_size);
            return result;
        }
        if (is_identical) {
            text->bytes = {converted, format.converted_size};
            text->encoding = format.encoding;
            text->has_byte_order_mark = true;
        } else {
            arena_rewind(arena, arena_used_size);
            format = {};
            format.is_unconverted = true;
        }
    }
    if (format.encoding == FileEncoding::Utf8) file_text_keep(text, file_bytes, &format);

    result = file_text_scan(text, control, false);
    if (result != FileResult::Ok) {
        arena_rewind(arena, arena_used_size);
        *text = {};
    }
    return result;
}
