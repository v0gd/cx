#include "text/search.h"

#include "text/document_pieces.h"
#include "text/unicode.h"
#include "text/utf8.h"

// The matcher is the two-way algorithm of Crochemore and Perrin: the pattern is cut at a critical
// offset, the part behind the cut is compared ascending and the part in front of it descending, and
// a mismatch shifts the pattern by an amount that never lets a text byte be compared more than a
// constant number of times.
//
// It always scans ascending. A backward search runs it over the scan text, which is the document
// with its bytes in reverse order, and reads the pattern in reverse order too; a forward search
// scans the document itself. A scan offset is an offset in the scan text, and a candidate offset
// is a scan offset at which the pattern is compared with the scan text.
//
// The matcher needs the bytes that the pattern is compared with at one candidate offset to be
// contiguous. A haystack is such a run of scan text: a piece that is read in place, or else a
// buffer on the stack that slides along the scan text.

// The bytes on either side of the start or the end of a match that decide the match conditions.
constexpr uint64_t CONTEXT_SIZE = 4;
constexpr uint64_t BUFFER_CAPACITY = 80 * 1024;
constexpr uint64_t BUFFER_FILL_SIZE_MINIMUM = 512;
static_assert(BUFFER_CAPACITY - SEARCH_PATTERN_SIZE_LIMIT - CONTEXT_SIZE >= BUFFER_CAPACITY / 8,
              "a full buffer must hold new candidate offsets in proportion to its size, or the copying is not linear");
// A piece is searched in place when that covers at least this many candidate offsets, which pays
// for finding the piece.
constexpr uint64_t PIECE_CANDIDATE_COUNT_MINIMUM = 4096;
constexpr uint8_t ASCII_CASE_BIT = 0x20;
// Looking for the rare byte with memchr pays when it passes more than a few bytes per call. After
// this many calls in a row that passed fewer, the matcher goes without it for a stretch.
constexpr uint64_t RARE_BYTE_SKIP_SIZE_MINIMUM = 8;
constexpr uint32_t RARE_BYTE_SHORT_SKIP_LIMIT = 4;
constexpr uint64_t RARE_BYTE_PAUSE_SIZE = 2048;

// The bytes of source code and prose from the most frequent to the least; a byte that is not
// listed is rarer than all of them. The order only decides how fast the ordinary search is.
constexpr uint8_t BYTES_BY_FREQUENCY[] = {
    ' ', 'e', 't', 'a', 'i', 'o', 'n',  'r', 's', 'l', 'c', 'd', 'u', '_', 'p', 'm', '\n', 'f', '(', ')', 'h',
    ',', ';', 'g', 'b', '.', '0', '=',  'x', 'y', 'v', '-', '>', '*', '1', 'w', 'k', '\t', '"', '/', ':', '2',
    '{', '}', '[', ']', '<', '&', '+',  'S', 'T', 'C', 'E', 'A', 'I', 'R', 'N', 'P', 'D',  'L', 'O', 'M', 'F',
    '3', '4', '8', '6', '5', '#', '\'', 'z', 'q', 'j', '!', 'U', 'B', '7', '9', '|', 'H',  'G', 'V', 'W', 'X'};

struct ByteFrequencyRanks {
    uint8_t ranks[256];   // larger for a more frequent byte, 0 for a byte that is not listed
};

static constexpr ByteFrequencyRanks byte_frequency_ranks() {
    ByteFrequencyRanks result = {};
    uint8_t listed_count = sizeof(BYTES_BY_FREQUENCY);
    for (uint8_t index = 0; index < listed_count; index += 1) {
        result.ranks[BYTES_BY_FREQUENCY[index]] = (uint8_t)(listed_count - index);
    }
    return result;
}

constexpr ByteFrequencyRanks BYTE_FREQUENCY_RANKS = byte_frequency_ranks();

struct SearchScan {
    // The text is read from the document, or from the snapshot when `document` is null.
    const Document *document;
    const DocumentSnapshot *snapshot;
    DocumentSnapshotSearchPosition *candidate_position;   // the caller's: follows candidate_offset
    DocumentSnapshotSearchPosition read_position;         // follows the bytes that are copied
    uint64_t document_size;
    bool is_backward;
    uint8_t case_bit;   // ASCII_CASE_BIT when ASCII case is ignored, otherwise 0

    // The pattern in scan order: the byte at `offset` is pattern_first[offset * pattern_step], folded.
    const uint8_t *pattern_first;
    int64_t pattern_step;
    uint64_t pattern_size;
    uint64_t critical_offset;
    // Where the pattern has its rarest byte. The scan text has that byte there at every match,
    // which lets memchr pass over most of an ordinary text.
    uint64_t rare_byte_offset;
    uint32_t rare_byte_short_skip_count;
    uint64_t rare_byte_resume_offset;   // scan offset below which memchr is not used
    // The period of the pattern when is_periodic; otherwise a lower bound of it that is larger
    // than both parts of the pattern.
    uint64_t period;
    bool is_periodic;
    bool has_continuation_start;   // the pattern starts with a continuation byte: a match may start inside a code point
    bool is_word_at_start;         // the whole-word rule applies in front of a match
    bool is_word_at_end;           // the whole-word rule applies behind a match

    uint64_t candidate_offset;   // where the pattern is compared next
    // The scan text at candidate_offset is known to equal this many leading bytes of the pattern.
    uint64_t matched_prefix_size;

    // BUFFER_CAPACITY bytes on the stack of search_scan_find_matches, which hold scan text
    // [buffer_start_offset, buffer_start_offset + buffer_size), folded.
    uint8_t *buffer;
    uint64_t buffer_start_offset;
    uint64_t buffer_size;
    uint64_t buffer_fill_size;
};

// Folded when ASCII case is ignored.
struct Haystack {
    const uint8_t *data;
    uint64_t start_offset;   // scan offset of data[0]
    uint64_t size;
};

static inline bool is_continuation_byte(uint8_t byte) {
    return (byte & 0xC0) == 0x80;
}

static inline uint8_t byte_fold(uint8_t byte, uint8_t case_bit) {
    return (uint8_t)(byte - 'A') < 26 ? (uint8_t)(byte | case_bit) : byte;
}

static inline uint8_t search_scan_pattern_byte(const SearchScan *scan, uint64_t offset) {
    return byte_fold(scan->pattern_first[(int64_t)offset * scan->pattern_step], scan->case_bit);
}

// The start of the suffix of the pattern that is largest in byte order, or in the reversed byte
// order, and the period of that suffix. Each other suffix is compared with the largest one so far.
// O(pattern size).
static uint64_t search_scan_find_maximal_suffix(const SearchScan *scan, bool is_order_reversed, uint64_t *period) {
    uint64_t suffix_start = 0;
    uint64_t other_start = 1;
    uint64_t matched_size = 0;
    uint64_t suffix_period = 1;
    while (other_start + matched_size < scan->pattern_size) {
        uint8_t other_byte = search_scan_pattern_byte(scan, other_start + matched_size);
        uint8_t suffix_byte = search_scan_pattern_byte(scan, suffix_start + matched_size);
        bool is_other_smaller = is_order_reversed ? other_byte > suffix_byte : other_byte < suffix_byte;
        if (other_byte == suffix_byte) {
            if (matched_size + 1 == suffix_period) {
                other_start += suffix_period;
                matched_size = 0;
            } else {
                matched_size += 1;
            }
        } else if (is_other_smaller) {
            other_start += matched_size + 1;
            matched_size = 0;
            suffix_period = other_start - suffix_start;
        } else {
            suffix_start = other_start;
            other_start = suffix_start + 1;
            matched_size = 0;
            suffix_period = 1;
        }
    }
    *period = suffix_period;
    return suffix_start;
}

// Prepares the scan of a pattern that is not empty: O(pattern size). The caller sets where the text
// is read and the first candidate offset.
static void search_scan_create(SearchScan *scan, String pattern, SearchOptions options, bool is_backward) {
    *scan = {};
    scan->is_backward = is_backward;
    scan->case_bit = options.is_case_sensitive ? 0 : ASCII_CASE_BIT;
    scan->pattern_first = is_backward ? pattern.data + pattern.size - 1 : pattern.data;
    scan->pattern_step = is_backward ? -1 : 1;
    scan->pattern_size = pattern.size;

    uint64_t period;
    uint64_t reversed_order_period;
    uint64_t suffix_start = search_scan_find_maximal_suffix(scan, false, &period);
    uint64_t reversed_order_suffix_start = search_scan_find_maximal_suffix(scan, true, &reversed_order_period);
    if (reversed_order_suffix_start > suffix_start) {
        suffix_start = reversed_order_suffix_start;
        period = reversed_order_period;
    }
    scan->critical_offset = suffix_start;
    // The pattern has the period of its second part exactly when its first part ends the same way
    // as that period does; the period of the second part is never longer than the part.
    uint64_t equal_size = 0;
    while (equal_size < suffix_start &&
           search_scan_pattern_byte(scan, equal_size) == search_scan_pattern_byte(scan, period + equal_size)) {
        equal_size += 1;
    }
    scan->is_periodic = equal_size == suffix_start;
    scan->period = scan->is_periodic ? period : maximum(suffix_start, pattern.size - suffix_start) + 1;

    uint8_t lowest_rank = UINT8_MAX;
    for (uint64_t offset = 0; offset < pattern.size && lowest_rank > 0; offset += 1) {
        uint8_t rank = BYTE_FREQUENCY_RANKS.ranks[search_scan_pattern_byte(scan, offset)];
        if (rank < lowest_rank) {
            lowest_rank = rank;
            scan->rare_byte_offset = offset;
        }
    }

    scan->has_continuation_start = is_continuation_byte(pattern.data[0]);
    if (options.is_whole_word) {
        DecodedCodePoint first = utf8_decode(pattern.data, pattern.size);
        uint64_t last_start = utf8_step_start(pattern, pattern.size - 1);
        DecodedCodePoint last = utf8_decode(pattern.data + last_start, pattern.size - last_start);
        scan->is_word_at_start = code_point_class(first.code_point) == CodePointClass::Word;
        scan->is_word_at_end = code_point_class(last.code_point) == CodePointClass::Word;
    }
    scan->buffer_fill_size = minimum(BUFFER_CAPACITY, 2 * (pattern.size + CONTEXT_SIZE) + BUFFER_FILL_SIZE_MINIMUM);
}

// Compares the pattern at candidate_offset and at ascending candidate offsets from there, all of
// them below `candidate_end_offset`; the haystack holds the scan text that the pattern covers at
// each of them. Returns true with candidate_offset where the pattern equals the scan text, or
// false with candidate_offset at or above `candidate_end_offset`.
static bool search_scan_run(SearchScan *scan, Haystack haystack, uint64_t candidate_end_offset) {
    uint64_t pattern_size = scan->pattern_size;
    uint64_t critical_offset = scan->critical_offset;
    uint64_t rare_byte_offset = scan->rare_byte_offset;
    uint8_t rare_byte = search_scan_pattern_byte(scan, rare_byte_offset);
    // The haystack is indexed from its start, so the offsets of this loop are relative to it.
    uint64_t candidate_offset = scan->candidate_offset - haystack.start_offset;
    candidate_end_offset -= haystack.start_offset;
    uint64_t matched_prefix_size = scan->matched_prefix_size;
    uint32_t short_skip_count = scan->rare_byte_short_skip_count;
    uint64_t resume_offset = scan->rare_byte_resume_offset - minimum(scan->rare_byte_resume_offset, haystack.start_offset);
    bool is_found = false;
    while (candidate_offset < candidate_end_offset) {
        // Skipping to the next candidate offset that has the rare byte never passes a byte twice,
        // so it keeps the bound, and it leaves out no match.
        if (matched_prefix_size == 0 && haystack.data[candidate_offset + rare_byte_offset] != rare_byte) {
            if (candidate_offset < resume_offset) {
                candidate_offset += 1;
                continue;
            }
            const uint8_t *rare_bytes = haystack.data + candidate_offset + rare_byte_offset;
            const uint8_t *found =
                (const uint8_t *)memchr(rare_bytes + 1, rare_byte, candidate_end_offset - candidate_offset - 1);
            if (found == nullptr) {
                candidate_offset = candidate_end_offset;
                break;
            }
            uint64_t skipped_size = (uint64_t)(found - rare_bytes);
            candidate_offset += skipped_size;
            if (skipped_size >= RARE_BYTE_SKIP_SIZE_MINIMUM) {
                short_skip_count = 0;
            } else {
                short_skip_count += 1;
                if (short_skip_count == RARE_BYTE_SHORT_SKIP_LIMIT) {
                    short_skip_count = 0;
                    resume_offset = candidate_offset + RARE_BYTE_PAUSE_SIZE;
                }
            }
        }
        const uint8_t *candidate = haystack.data + candidate_offset;
        uint64_t pattern_offset = maximum(critical_offset, matched_prefix_size);
        while (pattern_offset < pattern_size &&
               search_scan_pattern_byte(scan, pattern_offset) == candidate[pattern_offset]) {
            pattern_offset += 1;
        }
        if (pattern_offset < pattern_size) {
            candidate_offset += pattern_offset - critical_offset + 1;
            matched_prefix_size = 0;
            continue;
        }
        uint64_t unmatched_end_offset = critical_offset;
        while (unmatched_end_offset > matched_prefix_size &&
               search_scan_pattern_byte(scan, unmatched_end_offset - 1) == candidate[unmatched_end_offset - 1]) {
            unmatched_end_offset -= 1;
        }
        if (unmatched_end_offset <= matched_prefix_size) {
            is_found = true;
            break;
        }
        candidate_offset += scan->period;
        matched_prefix_size = scan->is_periodic ? pattern_size - scan->period : 0;
    }
    scan->candidate_offset = haystack.start_offset + candidate_offset;
    scan->rare_byte_short_skip_count = short_skip_count;
    scan->rare_byte_resume_offset = haystack.start_offset + resume_offset;
    scan->matched_prefix_size = is_found ? 0 : matched_prefix_size;
    return is_found;
}

// Moves on from a candidate offset where the pattern equals the scan text.
static void search_scan_skip_match(SearchScan *scan) {
    scan->candidate_offset += scan->period;
    scan->matched_prefix_size = scan->is_periodic ? scan->pattern_size - scan->period : 0;
}

// Moves `position` to the piece that holds the byte at `offset`, which is at most the size of the
// snapshot; at that size the position is behind the last piece. O(pieces passed).
static void document_snapshot_search_position_seek(const DocumentSnapshot *snapshot, uint64_t offset,
                                                   DocumentSnapshotSearchPosition *position) {
    while (offset < position->piece_offset) {
        position->piece_index -= 1;
        position->piece_offset -= snapshot->pieces[position->piece_index].size;
    }
    while (position->piece_index < snapshot->piece_count &&
           offset - position->piece_offset >= snapshot->pieces[position->piece_index].size) {
        position->piece_offset += snapshot->pieces[position->piece_index].size;
        position->piece_index += 1;
    }
}

// Fills `bytes` with document bytes [offset, offset + size).
static void search_scan_read_document(SearchScan *scan, uint64_t offset, uint8_t *bytes, uint64_t size) {
    if (scan->document != nullptr) {
        document_read(scan->document, offset, bytes, size);
        return;
    }
    DocumentSnapshotSearchPosition *position = &scan->read_position;
    document_snapshot_search_position_seek(scan->snapshot, offset, position);
    uint64_t copied_size = 0;
    while (copied_size < size) {
        String piece = document_snapshot_piece_bytes(scan->snapshot, position->piece_index);
        uint64_t offset_in_piece = offset + copied_size - position->piece_offset;
        uint64_t part_size = minimum(size - copied_size, piece.size - offset_in_piece);
        memcpy(bytes + copied_size, piece.data + offset_in_piece, part_size);
        copied_size += part_size;
        if (copied_size < size) {
            position->piece_offset += piece.size;
            position->piece_index += 1;
        }
    }
}

// Copies scan text [start_offset, end_offset), folded.
static void search_scan_read(SearchScan *scan, uint64_t start_offset, uint64_t end_offset, uint8_t *bytes,
                             uint64_t capacity) {
    uint64_t size = end_offset - start_offset;
    ASSERT(size <= capacity);
    if (scan->is_backward) {
        search_scan_read_document(scan, scan->document_size - end_offset, bytes, size);
        uint64_t low = 0;
        uint64_t high = size;
        while (high - low >= 16) {
            uint64_t low_word;
            uint64_t high_word;
            memcpy(&low_word, bytes + low, 8);
            memcpy(&high_word, bytes + high - 8, 8);
            low_word = __builtin_bswap64(low_word);
            high_word = __builtin_bswap64(high_word);
            memcpy(bytes + low, &high_word, 8);
            memcpy(bytes + high - 8, &low_word, 8);
            low += 8;
            high -= 8;
        }
        while (high - low >= 2) {
            uint8_t low_byte = bytes[low];
            bytes[low] = bytes[high - 1];
            bytes[high - 1] = low_byte;
            low += 1;
            high -= 1;
        }
    } else {
        search_scan_read_document(scan, start_offset, bytes, size);
    }
    if (scan->case_bit != 0) {
        for (uint64_t offset = 0; offset < size; offset += 1) bytes[offset] = byte_fold(bytes[offset], scan->case_bit);
    }
}

// Slides the buffer so that it starts CONTEXT_SIZE bytes in front of candidate_offset and holds
// buffer_fill_size bytes, or fewer when the scan needs fewer. A fill copies at most
// buffer_fill_size bytes, kept ones and new ones, and all but pattern size + CONTEXT_SIZE of them
// are new candidate offsets: at least half of them while the fill size grows, and a fifth at
// BUFFER_CAPACITY with a pattern at the size limit. That keeps the copying linear.
static void search_scan_fill_buffer(SearchScan *scan, uint64_t candidate_end_offset) {
    uint64_t start_offset = scan->candidate_offset - minimum(scan->candidate_offset, CONTEXT_SIZE);
    uint64_t needed_end_offset = minimum(scan->document_size, candidate_end_offset - 1 + scan->pattern_size + CONTEXT_SIZE);
    uint64_t end_offset = minimum(needed_end_offset, start_offset + scan->buffer_fill_size);
    uint64_t buffer_end_offset = scan->buffer_start_offset + scan->buffer_size;
    uint64_t kept_size = 0;
    if (start_offset >= scan->buffer_start_offset && start_offset < buffer_end_offset) {
        // Every fill of a scan has the same needed end, and neither the candidate offset nor the
        // fill size ever decreases, so no fill ends in front of the one before it.
        ASSERT(buffer_end_offset <= end_offset);
        kept_size = buffer_end_offset - start_offset;
        memmove(scan->buffer, scan->buffer + (start_offset - scan->buffer_start_offset), kept_size);
    }
    search_scan_read(scan, start_offset + kept_size, end_offset, scan->buffer + kept_size, BUFFER_CAPACITY - kept_size);
    scan->buffer_start_offset = start_offset;
    scan->buffer_size = end_offset - start_offset;
    scan->buffer_fill_size = minimum(BUFFER_CAPACITY, scan->buffer_fill_size * 2);
}

// The piece under candidate_offset as a haystack, if the scan can read the text in place and the
// piece is worth it. In a snapshot this is also what moves the caller's position along.
static bool search_scan_find_piece(SearchScan *scan, uint64_t candidate_end_offset, Haystack *haystack) {
    String piece;
    uint64_t piece_offset;
    if (scan->document == nullptr) {
        DocumentSnapshotSearchPosition *position = scan->candidate_position;
        document_snapshot_search_position_seek(scan->snapshot, scan->candidate_offset, position);
        if (scan->is_backward || scan->case_bit != 0) return false;
        piece = document_snapshot_piece_bytes(scan->snapshot, position->piece_index);
        piece_offset = position->piece_offset;
    } else {
        if (scan->is_backward || scan->case_bit != 0) return false;
        PiecePosition position;
        piece_position_seek(scan->document, scan->candidate_offset, &position);
        const Piece *document_piece = piece_position_piece(scan->document, &position);
        ASSERT(document_piece != nullptr);
        piece = piece_bytes(scan->document, document_piece);
        piece_offset = position.piece_offset;
    }
    uint64_t needed_end_offset = minimum(candidate_end_offset, scan->candidate_offset + PIECE_CANDIDATE_COUNT_MINIMUM);
    if (piece_offset + piece.size < needed_end_offset - 1 + scan->pattern_size) return false;
    *haystack = {piece.data, piece_offset, piece.size};
    return true;
}

// Copies document bytes [start_offset, end_offset), folded or not, from the haystack if it holds them.
static void search_scan_read_context(SearchScan *scan, Haystack haystack, uint64_t start_offset, uint64_t end_offset,
                                     uint8_t *bytes, uint64_t capacity) {
    uint64_t size = end_offset - start_offset;
    ASSERT(size <= capacity);
    uint64_t haystack_end_offset = haystack.start_offset + haystack.size;
    if (scan->is_backward) {
        uint64_t scan_start_offset = scan->document_size - end_offset;
        if (scan_start_offset >= haystack.start_offset && scan_start_offset + size <= haystack_end_offset) {
            const uint8_t *last = haystack.data + (scan_start_offset - haystack.start_offset) + size - 1;
            for (uint64_t offset = 0; offset < size; offset += 1) bytes[offset] = *(last - offset);
            return;
        }
    } else if (start_offset >= haystack.start_offset && end_offset <= haystack_end_offset) {
        memcpy(bytes, haystack.data + (start_offset - haystack.start_offset), size);
        return;
    }
    search_scan_read_document(scan, start_offset, bytes, size);
}

// One byte of the document, folded or not, from the haystack if it holds it.
static uint8_t search_scan_read_byte(SearchScan *scan, Haystack haystack, uint64_t offset) {
    uint64_t scan_offset = scan->is_backward ? scan->document_size - 1 - offset : offset;
    if (scan_offset >= haystack.start_offset && scan_offset - haystack.start_offset < haystack.size) {
        return haystack.data[scan_offset - haystack.start_offset];
    }
    uint8_t byte;
    search_scan_read_document(scan, offset, &byte, 1);
    return byte;
}

// Whether `offset` satisfies the match conditions as the start or as the end of a match.
static bool search_scan_accepts_boundary(SearchScan *scan, Haystack haystack, uint64_t offset, bool is_start) {
    uint8_t bytes[2 * CONTEXT_SIZE];
    uint64_t size_before = minimum(offset, CONTEXT_SIZE);
    uint64_t size_after = minimum(scan->document_size - offset, CONTEXT_SIZE);
    search_scan_read_context(scan, haystack, offset - size_before, offset + size_after, bytes, sizeof(bytes));
    // Folding leaves step boundaries and code point classes as they are.
    if (utf8_step_start({bytes, size_before + size_after}, size_before) != size_before) return false;
    if (is_start && scan->is_word_at_start) {
        // A lead byte always begins a step, so the code point in front is the one sequence that
        // is valid and ends here.
        for (uint64_t size = 1; size <= size_before; size += 1) {
            DecodedCodePoint decoded = utf8_decode(bytes + size_before - size, size);
            if (decoded.code_point == INVALID_CODE_POINT || decoded.size != size) continue;
            if (code_point_class(decoded.code_point) == CodePointClass::Word) return false;
        }
    }
    if (!is_start && scan->is_word_at_end) {
        // A match that ends the document is accepted without a look at what follows it.
        ASSERT(size_after > 0);
        DecodedCodePoint decoded = utf8_decode(bytes + size_before, size_after);
        if (code_point_class(decoded.code_point) == CodePointClass::Word) return false;
    }
    return true;
}

// Whether the match conditions hold for the pattern at `match_offset`. The byte in front of a match
// and the byte behind it decide them alone unless they are part of a longer code point.
static bool search_scan_accepts_match(SearchScan *scan, Haystack haystack, uint64_t match_offset) {
    if (scan->has_continuation_start) {
        if (!search_scan_accepts_boundary(scan, haystack, match_offset, true)) return false;
    } else if (scan->is_word_at_start && match_offset > 0) {
        uint8_t byte_before = search_scan_read_byte(scan, haystack, match_offset - 1);
        if (byte_before >= 0x80) {
            if (!search_scan_accepts_boundary(scan, haystack, match_offset, true)) return false;
        } else if (code_point_class(byte_before) == CodePointClass::Word) {
            return false;
        }
    }
    uint64_t match_end_offset = match_offset + scan->pattern_size;
    if (match_end_offset == scan->document_size) return true;
    uint8_t byte_after = search_scan_read_byte(scan, haystack, match_end_offset);
    if (is_continuation_byte(byte_after) || (scan->is_word_at_end && byte_after >= 0x80)) {
        return search_scan_accepts_boundary(scan, haystack, match_end_offset, false);
    }
    return !scan->is_word_at_end || code_point_class(byte_after) != CodePointClass::Word;
}

// Writes the document offsets of the matches at the candidate offsets from candidate_offset to
// below `candidate_end_offset`, in scan order, each one behind the whole match before it, and at
// most `match_capacity` of them. Returns how many it wrote.
static uint32_t search_scan_find_matches(SearchScan *scan, uint64_t candidate_end_offset, uint64_t *match_offsets,
                                         uint32_t match_capacity) {
    uint8_t buffer[BUFFER_CAPACITY];
    scan->buffer = buffer;
    uint64_t last_match_offset = scan->document_size - scan->pattern_size;
    uint32_t match_count = 0;
    while (scan->candidate_offset < candidate_end_offset && match_count < match_capacity) {
        Haystack haystack;
        if (!search_scan_find_piece(scan, candidate_end_offset, &haystack)) {
            search_scan_fill_buffer(scan, candidate_end_offset);
            haystack = {buffer, scan->buffer_start_offset, scan->buffer_size};
        }
        uint64_t haystack_candidate_end_offset =
            minimum(candidate_end_offset, haystack.start_offset + haystack.size - scan->pattern_size + 1);
        while (match_count < match_capacity && search_scan_run(scan, haystack, haystack_candidate_end_offset)) {
            uint64_t match_offset = scan->is_backward ? last_match_offset - scan->candidate_offset : scan->candidate_offset;
            if (search_scan_accepts_match(scan, haystack, match_offset)) {
                match_offsets[match_count] = match_offset;
                match_count += 1;
                scan->candidate_offset += scan->pattern_size;
            } else {
                search_scan_skip_match(scan);
            }
        }
    }
    scan->buffer = nullptr;
    return match_count;
}

static uint64_t document_search(const Document *document, String pattern, SearchOptions options, uint64_t start_offset,
                                uint64_t end_offset, bool is_backward) {
    if (pattern.size == 0 || pattern.size > SEARCH_PATTERN_SIZE_LIMIT || pattern.size > document->size) {
        return INVALID_OFFSET;
    }
    uint64_t last_match_offset = document->size - pattern.size;
    uint64_t range_end_offset = minimum(end_offset, last_match_offset + 1);
    if (start_offset >= range_end_offset) return INVALID_OFFSET;

    SearchScan scan;
    search_scan_create(&scan, pattern, options, is_backward);
    scan.document = document;
    scan.document_size = document->size;
    scan.candidate_offset = is_backward ? last_match_offset - (range_end_offset - 1) : start_offset;
    uint64_t candidate_end_offset = is_backward ? last_match_offset - start_offset + 1 : range_end_offset;
    uint64_t match_offset;
    return search_scan_find_matches(&scan, candidate_end_offset, &match_offset, 1) == 1 ? match_offset : INVALID_OFFSET;
}

uint64_t document_search_forward(const Document *document, String pattern, SearchOptions options, uint64_t start_offset,
                                 uint64_t end_offset) {
    return document_search(document, pattern, options, start_offset, end_offset, false);
}

uint64_t document_search_backward(const Document *document, String pattern, SearchOptions options, uint64_t start_offset,
                                  uint64_t end_offset) {
    return document_search(document, pattern, options, start_offset, end_offset, true);
}

uint32_t document_snapshot_search_matches(const DocumentSnapshot *snapshot, String pattern, SearchOptions options,
                                          uint64_t start_offset, uint64_t end_offset,
                                          DocumentSnapshotSearchPosition *position, uint64_t *match_offsets,
                                          uint32_t match_capacity, uint64_t *next_offset) {
    *next_offset = match_capacity == 0 ? start_offset : maximum(start_offset, end_offset);
    if (pattern.size == 0 || pattern.size > SEARCH_PATTERN_SIZE_LIMIT || pattern.size > snapshot->size) return 0;
    uint64_t range_end_offset = minimum(end_offset, snapshot->size - pattern.size + 1);
    if (start_offset >= range_end_offset || match_capacity == 0) return 0;

    bool is_position_at_start = position->piece_index == 0 && position->piece_offset == 0;
    ASSERT(is_position_at_start || (position->snapshot_added_data == snapshot->added_data &&
                                    position->snapshot_change_sequence == snapshot->change_sequence));
    ASSERT(position->piece_index <= snapshot->piece_count && position->piece_offset <= snapshot->size);
    ASSERT(position->piece_index > 0 || position->piece_offset == 0);
    ASSERT(position->piece_index < snapshot->piece_count || position->piece_offset == snapshot->size);
    position->snapshot_added_data = snapshot->added_data;
    position->snapshot_change_sequence = snapshot->change_sequence;
    SearchScan scan;
    search_scan_create(&scan, pattern, options, false);
    scan.snapshot = snapshot;
    scan.candidate_position = position;
    scan.read_position = *position;
    scan.document_size = snapshot->size;
    scan.candidate_offset = start_offset;
    uint32_t match_count = search_scan_find_matches(&scan, range_end_offset, match_offsets, match_capacity);
    if (match_count > 0) {
        uint64_t last_match_end_offset = match_offsets[match_count - 1] + pattern.size;
        if (match_count == match_capacity || last_match_end_offset > end_offset) *next_offset = last_match_end_offset;
    }
    return match_count;
}
