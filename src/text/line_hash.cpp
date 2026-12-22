#include "text/line_hash.h"

#include "text/document_pieces.h"

constexpr uint64_t LINE_HASH_BLOCK_SIZE = 16;
constexpr uint32_t LINE_HASH_ROTATION = 29;
// Bytes between two looks at the cancel request, a fraction of a millisecond of work.
constexpr uint64_t LINE_HASH_STEP_SIZE = 1ull << 20;

struct LineHashKeys {
    uint64_t block_0;
    uint64_t block_1;
    uint64_t chain;   // odd
    uint64_t state;
    uint64_t end_0;
    uint64_t end_1;   // odd
    uint64_t end_2;
    uint64_t end_3;   // odd
};

static constexpr uint64_t secret_derive_key(uint64_t secret, uint64_t key_index) {
    uint64_t value = secret + (key_index + 1) * 0x9e3779b97f4a7c15ull;
    value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ull;
    value = (value ^ (value >> 27)) * 0x94d049bb133111ebull;
    return value ^ (value >> 31);
}

static constexpr LineHashKeys secret_derive_keys(uint64_t secret) {
    return {secret_derive_key(secret, 0), secret_derive_key(secret, 1),    secret_derive_key(secret, 2) | 1,
            secret_derive_key(secret, 3), secret_derive_key(secret, 4),    secret_derive_key(secret, 5) | 1,
            secret_derive_key(secret, 6), secret_derive_key(secret, 7) | 1};
}

static constinit LineHashKeys line_hash_keys = secret_derive_keys(0);

void line_hash_set_secret(uint64_t secret) {
    line_hash_keys = secret_derive_keys(secret);
}

static uint64_t read_word(const uint8_t *data) {
    uint64_t word;
    memcpy(&word, data, sizeof(word));
    return word;
}

static uint64_t multiply_fold(uint64_t first_factor, uint64_t second_factor) {
    __uint128_t product = (__uint128_t)first_factor * second_factor;
    return (uint64_t)product ^ (uint64_t)(product >> 64);
}

// For a fixed value this is a permutation of the state, and for a fixed state one of the value: two
// lines that differ in one block differ in the state from there on unless two block hashes collide.
static uint64_t chain_add(uint64_t state, uint64_t value) {
    return (((state << LINE_HASH_ROTATION) | (state >> (64 - LINE_HASH_ROTATION))) ^ value) * line_hash_keys.chain;
}

// The state is not a factor of the product, so no block can turn what was hashed before it into
// zero. The chain of one multiplication per 16 bytes is all that one block waits for the one before.
static uint64_t chain_add_block(uint64_t state, const uint8_t *block) {
    return chain_add(
        state, multiply_fold(read_word(block) + line_hash_keys.block_0, read_word(block + 8) + line_hash_keys.block_1));
}

// A line whose content arrives in runs of bytes.
struct LineHasher {
    uint64_t state;
    uint64_t size;
    uint8_t block[LINE_HASH_BLOCK_SIZE];   // the bytes behind the last whole block
    uint64_t block_size;
};

static void line_hasher_start(LineHasher *hasher) {
    hasher->state = line_hash_keys.state;
    hasher->size = 0;
    hasher->block_size = 0;
}

static void line_hasher_add(LineHasher *hasher, const uint8_t *data, uint64_t size) {
    if (size == 0) return;
    hasher->size += size;
    if (hasher->block_size > 0) {
        uint64_t filled_size = minimum(LINE_HASH_BLOCK_SIZE - hasher->block_size, size);
        memcpy(hasher->block + hasher->block_size, data, filled_size);
        hasher->block_size += filled_size;
        data += filled_size;
        size -= filled_size;
        if (hasher->block_size < LINE_HASH_BLOCK_SIZE) return;
        hasher->state = chain_add_block(hasher->state, hasher->block);
        hasher->block_size = 0;
    }
    uint64_t state = hasher->state;
    for (; size >= LINE_HASH_BLOCK_SIZE; size -= LINE_HASH_BLOCK_SIZE) {
        state = chain_add_block(state, data);
        data += LINE_HASH_BLOCK_SIZE;
    }
    hasher->state = state;
    if (size > 0) {
        memcpy(hasher->block, data, size);
        hasher->block_size = size;
    }
}

static uint64_t line_hasher_finish(const LineHasher *hasher) {
    uint64_t state = hasher->state;
    if (hasher->block_size > 0) {
        uint8_t padded_block[LINE_HASH_BLOCK_SIZE] = {};
        memcpy(padded_block, hasher->block, hasher->block_size);
        state = chain_add_block(state, padded_block);
    }
    state = chain_add(state, hasher->size);
    state = multiply_fold(state ^ line_hash_keys.end_0, line_hash_keys.end_1);
    return multiply_fold(state ^ line_hash_keys.end_2, line_hash_keys.end_3);
}

uint64_t line_hash(String line_content) {
    LineHasher hasher;
    line_hasher_start(&hasher);
    line_hasher_add(&hasher, line_content.data, line_content.size);
    return line_hasher_finish(&hasher);
}

// Cuts a text that arrives in runs of bytes into lines and hashes them.
struct LineSplitter {
    LineHasher hasher;
    // The last byte so far is a '\r' that is not hashed yet: it is content unless a '\n' follows.
    bool has_pending_carriage_return;
};

static void line_splitter_start(LineSplitter *splitter) {
    line_hasher_start(&splitter->hasher);
    splitter->has_pending_carriage_return = false;
}

// Returns false when `hashes` is full.
static bool line_splitter_add(LineSplitter *splitter, String bytes, Array<uint64_t> *hashes) {
    const uint8_t carriage_return = '\r';
    uint64_t offset = 0;
    while (offset < bytes.size) {
        const uint8_t *newline = (const uint8_t *)memchr(bytes.data + offset, '\n', bytes.size - offset);
        uint64_t end_offset = newline == nullptr ? bytes.size : (uint64_t)(newline - bytes.data);
        if (splitter->has_pending_carriage_return) {
            if (end_offset > offset) line_hasher_add(&splitter->hasher, &carriage_return, 1);
            splitter->has_pending_carriage_return = false;
        }
        uint64_t content_end_offset = end_offset;
        if (content_end_offset > offset && bytes.data[content_end_offset - 1] == '\r') {
            content_end_offset -= 1;
            splitter->has_pending_carriage_return = newline == nullptr;
        }
        line_hasher_add(&splitter->hasher, bytes.data + offset, content_end_offset - offset);
        if (newline == nullptr) break;
        uint64_t *hash = array_append(hashes);
        if (hash == nullptr) return false;
        *hash = line_hasher_finish(&splitter->hasher);
        line_hasher_start(&splitter->hasher);
        offset = end_offset + 1;
    }
    return true;
}

// The last line, which no '\n' ends. Returns false when `hashes` is full.
static bool line_splitter_finish(LineSplitter *splitter, Array<uint64_t> *hashes) {
    const uint8_t carriage_return = '\r';
    if (splitter->has_pending_carriage_return) line_hasher_add(&splitter->hasher, &carriage_return, 1);
    uint64_t *hash = array_append(hashes);
    if (hash == nullptr) return false;
    *hash = line_hasher_finish(&splitter->hasher);
    return true;
}

// Returns false when `hashes` is full or the job was cancelled.
static bool line_splitter_add_in_steps(LineSplitter *splitter, String bytes, Array<uint64_t> *hashes, JobControl *control) {
    for (uint64_t offset = 0; offset < bytes.size; offset += LINE_HASH_STEP_SIZE) {
        if (job_control_is_cancel_requested(control)) return false;
        uint64_t step_size = minimum(LINE_HASH_STEP_SIZE, bytes.size - offset);
        if (!line_splitter_add(splitter, {bytes.data + offset, step_size}, hashes)) return false;
        job_control_add_done_size(control, step_size);
    }
    return true;
}

bool text_hash_lines(String text, Array<uint64_t> *hashes, JobControl *control) {
    LineSplitter splitter;
    line_splitter_start(&splitter);
    if (!line_splitter_add_in_steps(&splitter, text, hashes, control)) return false;
    return line_splitter_finish(&splitter, hashes);
}

bool document_snapshot_hash_lines(const DocumentSnapshot *snapshot, Array<uint64_t> *hashes, JobControl *control) {
    LineSplitter splitter;
    line_splitter_start(&splitter);
    for (uint64_t piece_index = 0; piece_index < snapshot->piece_count; piece_index += 1) {
        String bytes = document_snapshot_piece_bytes(snapshot, piece_index);
        if (!line_splitter_add_in_steps(&splitter, bytes, hashes, control)) return false;
    }
    return line_splitter_finish(&splitter, hashes);
}

uint64_t document_hash_line(const Document *document, uint64_t line) {
    LineRange range = document_line_range(document, line);
    LineHasher hasher;
    line_hasher_start(&hasher);
    PiecePosition position;
    piece_position_seek(document, range.start_offset, &position);
    uint64_t offset = range.start_offset;
    while (offset < range.content_end_offset) {
        String bytes = piece_bytes(document, piece_position_piece(document, &position));
        uint64_t offset_in_piece = offset - position.piece_offset;
        uint64_t run_size = minimum(bytes.size - offset_in_piece, range.content_end_offset - offset);
        line_hasher_add(&hasher, bytes.data + offset_in_piece, run_size);
        offset += run_size;
        piece_position_next(document, &position);
    }
    return line_hasher_finish(&hasher);
}
