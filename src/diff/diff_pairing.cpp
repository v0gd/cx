#include "diff/diff.h"

// A line is summarized as the set of its trigrams, kept as a signature of 1024 bits in which every
// trigram sets one bit. The number of trigrams in a set, or in the union of two sets, is estimated
// from the number of bits set, which makes the score of a pair a matter of sixteen words.
constexpr uint32_t DIFF_PAIRING_SIGNATURE_BIT_COUNT = 1024;
constexpr uint32_t DIFF_PAIRING_SIGNATURE_WORD_COUNT = DIFF_PAIRING_SIGNATURE_BIT_COUNT / 64;
// Trigram counts are fixed-point numbers with this many fractional bits.
constexpr uint32_t DIFF_PAIRING_COUNT_SHIFT = 4;

struct DiffPairingEstimates {
    uint32_t trigram_counts[DIFF_PAIRING_SIGNATURE_BIT_COUNT + 1];
};

// The expected number of different trigrams it takes to set `bit_count` bits: the next trigram
// sets a new bit with the probability that it hits one of the bits still clear.
static constexpr DiffPairingEstimates diff_pairing_estimates_make() {
    DiffPairingEstimates estimates = {};
    uint64_t trigram_count = 0;
    for (uint32_t bit_count = 1; bit_count <= DIFF_PAIRING_SIGNATURE_BIT_COUNT; bit_count += 1) {
        trigram_count += ((uint64_t)DIFF_PAIRING_SIGNATURE_BIT_COUNT << 32) / (DIFF_PAIRING_SIGNATURE_BIT_COUNT - bit_count + 1);
        estimates.trigram_counts[bit_count] = (uint32_t)(trigram_count >> (32 - DIFF_PAIRING_COUNT_SHIFT));
    }
    return estimates;
}

static constexpr DiffPairingEstimates DIFF_PAIRING_ESTIMATES = diff_pairing_estimates_make();

struct DiffPairingSummary {
    uint64_t signature[DIFF_PAIRING_SIGNATURE_WORD_COUNT];
    uint32_t trigram_count;   // estimated; 0 for a line without visible bytes
};

constexpr uint32_t DIFF_PAIRING_LINE_START = 256;
constexpr uint32_t DIFF_PAIRING_LINE_END = 257;
constexpr uint32_t DIFF_PAIRING_TRIGRAM_MASK = (1u << 27) - 1;

static uint32_t diff_pairing_trigram_shift(uint32_t trigram, uint32_t symbol) {
    return ((trigram << 9) | symbol) & DIFF_PAIRING_TRIGRAM_MASK;
}

static uint64_t diff_pairing_trigram_bit(uint32_t trigram) {
    return (trigram * 0x9E3779B97F4A7C15ull) >> 54;
}

static void diff_pairing_summary_create(DiffPairingSummary *summary, String line) {
    *summary = {};
    uint64_t size = minimum<uint64_t>(line.size, DIFF_PAIRING_LINE_SIZE_LIMIT);
    uint32_t trigram = (DIFF_PAIRING_LINE_START << 9) | DIFF_PAIRING_LINE_START;
    uint64_t visible_size = 0;
    for (uint64_t offset = 0; offset < size; offset += 1) {
        uint8_t byte = line.data[offset];
        // Without a branch: where spaces fall in a line cannot be predicted.
        uint64_t is_visible = byte != ' ' && byte != '\t' ? 1 : 0;
        uint32_t shifted_trigram = diff_pairing_trigram_shift(trigram, byte);
        uint64_t bit = diff_pairing_trigram_bit(shifted_trigram);
        summary->signature[bit / 64] |= is_visible << (bit % 64);
        trigram = is_visible != 0 ? shifted_trigram : trigram;
        visible_size += is_visible;
    }
    if (visible_size == 0) return;
    for (uint32_t mark = 0; mark < 2; mark += 1) {
        trigram = diff_pairing_trigram_shift(trigram, DIFF_PAIRING_LINE_END);
        uint64_t bit = diff_pairing_trigram_bit(trigram);
        summary->signature[bit / 64] |= 1ull << (bit % 64);
    }
    uint32_t bit_count = 0;
    for (uint32_t index = 0; index < DIFF_PAIRING_SIGNATURE_WORD_COUNT; index += 1) {
        bit_count += (uint32_t)__builtin_popcountll(summary->signature[index]);
    }
    summary->trigram_count = DIFF_PAIRING_ESTIMATES.trigram_counts[bit_count];
}

// The estimated number of trigrams two lines share, or 0 when that is less than half the trigrams
// of the line that has fewer. Without a branch: for unrelated lines the estimate is noise around 0.
static uint32_t diff_pairing_shared_count(const DiffPairingSummary *base, const DiffPairingSummary *document) {
    uint32_t union_bit_count = 0;
    for (uint32_t index = 0; index < DIFF_PAIRING_SIGNATURE_WORD_COUNT; index += 1) {
        union_bit_count += (uint32_t)__builtin_popcountll(base->signature[index] | document->signature[index]);
    }
    uint32_t union_count = DIFF_PAIRING_ESTIMATES.trigram_counts[union_bit_count];
    uint32_t total_count = base->trigram_count + document->trigram_count;
    uint32_t shared_count = total_count > union_count ? total_count - union_count : 0;
    return 2 * shared_count >= minimum(base->trigram_count, document->trigram_count) ? shared_count : 0;
}

uint32_t diff_pair_lines(const String *base_lines, uint32_t base_line_count, const String *document_lines,
                         uint32_t document_line_count, Arena *scratch, DiffLinePair *pairs, uint32_t pair_capacity) {
    if (base_line_count == 0 || document_line_count == 0 || pair_capacity == 0) return 0;
    if (base_line_count > DIFF_PAIRING_LINE_LIMIT || document_line_count > DIFF_PAIRING_LINE_LIMIT) return 0;

    uint64_t scratch_mark = scratch->used_size;
    uint32_t column_count = document_line_count + 1;
    DiffPairingSummary *base_summaries = arena_allocate_array<DiffPairingSummary>(scratch, base_line_count);
    DiffPairingSummary *document_summaries = arena_allocate_array<DiffPairingSummary>(scratch, document_line_count);
    // best_counts[base_index * column_count + document_index]: the most trigrams that pairs among
    // the first base_index base lines and the first document_index document lines can share.
    uint32_t *best_counts = arena_allocate_array<uint32_t>(scratch, (uint64_t)(base_line_count + 1) * column_count);
    DiffLinePair *found_pairs = arena_allocate_array<DiffLinePair>(scratch, minimum(base_line_count, document_line_count));
    if (base_summaries == nullptr || document_summaries == nullptr || best_counts == nullptr || found_pairs == nullptr) {
        arena_rewind(scratch, scratch_mark);
        return 0;
    }
    for (uint32_t index = 0; index < base_line_count; index += 1) {
        diff_pairing_summary_create(&base_summaries[index], base_lines[index]);
    }
    for (uint32_t index = 0; index < document_line_count; index += 1) {
        diff_pairing_summary_create(&document_summaries[index], document_lines[index]);
    }

    for (uint32_t base_index = 1; base_index <= base_line_count; base_index += 1) {
        const DiffPairingSummary *base_summary = &base_summaries[base_index - 1];
        const uint32_t *previous_row = best_counts + (uint64_t)(base_index - 1) * column_count;
        uint32_t *row = best_counts + (uint64_t)base_index * column_count;
        for (uint32_t document_index = 1; document_index <= document_line_count; document_index += 1) {
            // A pair that shares nothing adds nothing, so it is never preferred to leaving a line unpaired.
            uint32_t shared_count = diff_pairing_shared_count(base_summary, &document_summaries[document_index - 1]);
            row[document_index] = maximum(maximum(previous_row[document_index], row[document_index - 1]),
                                          previous_row[document_index - 1] + shared_count);
        }
    }

    // Walking back from the end finds the pairs last to first.
    uint32_t found_pair_count = 0;
    uint32_t base_index = base_line_count;
    uint32_t document_index = document_line_count;
    while (base_index > 0 && document_index > 0) {
        uint32_t best_count = best_counts[(uint64_t)base_index * column_count + document_index];
        if (best_count == best_counts[(uint64_t)(base_index - 1) * column_count + document_index]) {
            base_index -= 1;
        } else if (best_count == best_counts[(uint64_t)base_index * column_count + document_index - 1]) {
            document_index -= 1;
        } else {
            base_index -= 1;
            document_index -= 1;
            found_pairs[found_pair_count] = {base_index, document_index};
            found_pair_count += 1;
        }
    }
    uint32_t pair_count = minimum(found_pair_count, pair_capacity);
    for (uint32_t index = 0; index < pair_count; index += 1) pairs[index] = found_pairs[found_pair_count - 1 - index];
    arena_rewind(scratch, scratch_mark);
    return pair_count;
}
