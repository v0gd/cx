#include "git/git_object_reader.h"

#include <CommonCrypto/CommonDigest.h>

#include "base/string.h"
#include "git/git_file.h"
#include "git/git_list.h"
#include "git/git_pack.h"

constexpr uint32_t GIT_OBJECT_READ_ATTEMPT_LIMIT = 3;
constexpr uint64_t GIT_SCRATCH_RELEASE_SIZE = 16ull << 20;
constexpr uint64_t GIT_INFLATE_PIECE_SIZE_MINIMUM = 4096;
constexpr uint64_t GIT_INFLATE_PIECE_SIZE_LIMIT = 256 * 1024;
// One call of inflate() takes its sizes as 32-bit numbers.
constexpr uint64_t GIT_INFLATE_OUTPUT_STEP_SIZE = 1ull << 30;
// Deflate cannot produce more than 1032 bytes from one: a larger claim is not backed by the file.
constexpr uint64_t GIT_INFLATE_RATIO_LIMIT = 1032;
// No encoder needs more than a few bytes of stream per byte of content, not even one that ends a
// block after every byte. A stream that takes more holds blocks without content, which serve only
// to keep a reader busy.
constexpr uint64_t GIT_INFLATE_INPUT_FACTOR = 8;
constexpr uint64_t GIT_INFLATE_INPUT_SLACK_SIZE = 1024;
constexpr uint64_t GIT_LOOSE_HEADER_SIZE_LIMIT = 32;
constexpr uint64_t GIT_DELTA_HEADER_SIZE_LIMIT = 20;
// A delta this small is inflated when its entry is read, from the block that came with the header.
constexpr uint64_t GIT_DELTA_INLINE_SIZE_LIMIT = 16 * 1024;
constexpr uint8_t GIT_PACK_TYPE_OFFSET_DELTA = 6;
constexpr uint8_t GIT_PACK_TYPE_REFERENCE_DELTA = 7;

void git_object_reader_create(GitObjectReader *reader, GitRepository *repository, JobControl *control) {
    *reader = {};
    reader->repository = repository;
    reader->control = control;
    reader->has_stream = inflateInit(&reader->stream) == Z_OK;
    reader->scratch_peak_size = repository->scratch.used_size;
}

void git_object_reader_destroy(GitObjectReader *reader) {
    if (reader->has_stream) inflateEnd(&reader->stream);
    if (reader->repository != nullptr) {
        Arena *scratch = &reader->repository->scratch;
        if (reader->scratch_peak_size > scratch->used_size &&
            reader->scratch_peak_size - scratch->used_size >= GIT_SCRATCH_RELEASE_SIZE) {
            arena_release_unused(scratch);
        }
    }
    *reader = {};
}

void git_object_reader_note_scratch_use(GitObjectReader *reader) {
    reader->scratch_peak_size = maximum(reader->scratch_peak_size, reader->repository->scratch.used_size);
}

static uint8_t *git_object_reader_allocate_scratch(GitObjectReader *reader, uint64_t size) {
    uint8_t *memory = arena_allocate(&reader->repository->scratch, size, 1);
    git_object_reader_note_scratch_use(reader);
    return memory;
}

// Allocates what a read returns. With scratch as the target, everything a read allocates after
// this is working memory, which is why the content is allocated as early as its size is known.
static uint8_t *git_object_reader_allocate_content(GitObjectReader *reader, Arena *arena, uint64_t size) {
    uint8_t *memory = arena_allocate(arena, size, 1);
    reader->content_end_mark = arena->used_size;
    return memory;
}

// What a read answers when its target cannot hold the content.
static GitResult git_object_reader_full_result(const GitObjectReader *reader, const Arena *arena) {
    return arena == &reader->repository->scratch ? GitResult::TooLarge : GitResult::ArenaFull;
}

static bool git_object_reader_is_cancelled(const GitObjectReader *reader) {
    return job_control_is_cancel_requested(reader->control);
}

static String git_object_kind_name(GitObjectKind kind) {
    if (kind == GitObjectKind::Commit) return string_literal("commit");
    if (kind == GitObjectKind::Tree) return string_literal("tree");
    if (kind == GitObjectKind::Blob) return string_literal("blob");
    if (kind == GitObjectKind::Tag) return string_literal("tag");
    return String{};
}

// The id of an object is the hash of "<kind> <size>" and a zero byte followed by its content.
static bool git_object_content_has_id(const GitRepository *repository, GitObjectId id, GitObjectKind kind, String content) {
    uint8_t header_bytes[GIT_LOOSE_HEADER_SIZE_LIMIT];
    StringBuilder header = {header_bytes, 0, sizeof(header_bytes), false};
    string_builder_append(&header, git_object_kind_name(kind));
    string_builder_append_byte(&header, ' ');
    string_builder_append_uint64(&header, content.size);
    string_builder_append_byte(&header, 0);

    constexpr uint64_t STEP_SIZE = 1ull << 30;
    uint8_t digest[GIT_SHA256_SIZE] = {};
    if (repository->object_id_size == GIT_SHA1_SIZE) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        CC_SHA1_CTX context;
        CC_SHA1_Init(&context);
        CC_SHA1_Update(&context, header.data, (CC_LONG)header.size);
        for (uint64_t offset = 0; offset < content.size; offset += STEP_SIZE) {
            CC_SHA1_Update(&context, content.data + offset, (CC_LONG)minimum(STEP_SIZE, content.size - offset));
        }
        CC_SHA1_Final(digest, &context);
#pragma clang diagnostic pop
    } else {
        CC_SHA256_CTX context;
        CC_SHA256_Init(&context);
        CC_SHA256_Update(&context, header.data, (CC_LONG)header.size);
        for (uint64_t offset = 0; offset < content.size; offset += STEP_SIZE) {
            CC_SHA256_Update(&context, content.data + offset, (CC_LONG)minimum(STEP_SIZE, content.size - offset));
        }
        CC_SHA256_Final(digest, &context);
    }
    return memcmp(digest, id.bytes, repository->object_id_size) == 0;
}

// One zlib stream that is read from a file through the reader's zlib state. Only one is in use at a time.
struct GitInflater {
    GitObjectReader *reader;
    int32_t descriptor;
    uint64_t offset;             // of the next byte of the file to hand to zlib
    uint64_t end_offset;         // the stream cannot reach this offset
    uint64_t fed_size;           // bytes handed to zlib so far
    uint64_t fed_size_limit;
    uint8_t *piece;              // in scratch, allocated when the first piece is read
    uint64_t piece_capacity;
    // zlib has taken everything it was given and can do nothing more without further bytes. While
    // this is false it may still hold content it could not deliver because the target was full.
    bool needs_input;
    bool is_finished;
};

// `buffered` are the bytes of the file directly before `offset`, read already. Further bytes are
// read in pieces of about `piece_size_hint`, which is the size the stream is expected to have.
static void git_inflater_start(GitInflater *inflater, GitObjectReader *reader, int32_t descriptor, uint64_t offset,
                               uint64_t end_offset, String buffered, uint64_t piece_size_hint) {
    *inflater = {};
    inflater->reader = reader;
    inflater->descriptor = descriptor;
    inflater->offset = offset;
    inflater->end_offset = end_offset;
    inflater->piece_capacity = clamp(piece_size_hint, GIT_INFLATE_PIECE_SIZE_MINIMUM, GIT_INFLATE_PIECE_SIZE_LIMIT);
    inflater->fed_size = buffered.size;
    inflater->fed_size_limit = UINT64_MAX;
    inflater->needs_input = buffered.size == 0;
    inflateReset(&reader->stream);
    reader->stream.next_in = (Bytef *)buffered.data;
    reader->stream.avail_in = (uInt)buffered.size;
}

// Tells the inflater how much content the stream is said to hold, which bounds what it reads.
static void git_inflater_expect_size(GitInflater *inflater, uint64_t content_size) {
    uint64_t limit;
    if (__builtin_mul_overflow(content_size, GIT_INFLATE_INPUT_FACTOR, &limit) ||
        __builtin_add_overflow(limit, GIT_INFLATE_INPUT_SLACK_SIZE, &limit)) {
        limit = UINT64_MAX;
    }
    inflater->fed_size_limit = limit;
}

// Fills `target` with the next `capacity` bytes of content. `*size` is smaller when the stream
// ended (is_finished) or the file has no more bytes for it. Cancellation is checked once per piece.
static GitResult git_inflater_read(GitInflater *inflater, uint8_t *target, uint64_t capacity, uint64_t *size) {
    GitObjectReader *reader = inflater->reader;
    z_stream *stream = &reader->stream;
    *size = 0;
    while (*size < capacity && !inflater->is_finished) {
        if (stream->avail_in == 0 && inflater->needs_input) {
            if (inflater->offset >= inflater->end_offset) break;
            if (inflater->fed_size > inflater->fed_size_limit) return GitResult::Corrupt;
            if (git_object_reader_is_cancelled(reader)) return GitResult::Cancelled;
            if (inflater->piece == nullptr) {
                inflater->piece = git_object_reader_allocate_scratch(reader, inflater->piece_capacity);
                if (inflater->piece == nullptr) return GitResult::TooLarge;
            }
            uint64_t piece_size = 0;
            GitResult result =
                git_file_read_at(inflater->descriptor, inflater->offset, inflater->piece,
                                 minimum(inflater->piece_capacity, inflater->end_offset - inflater->offset), &piece_size);
            if (result != GitResult::Ok) return result;
            if (piece_size == 0) break;
            inflater->offset += piece_size;
            inflater->fed_size += piece_size;
            stream->next_in = inflater->piece;
            stream->avail_in = (uInt)piece_size;
            inflater->needs_input = false;
        }
        uint64_t step_size = minimum(capacity - *size, GIT_INFLATE_OUTPUT_STEP_SIZE);
        stream->next_out = target + *size;
        stream->avail_out = (uInt)step_size;
        int32_t status = inflate(stream, Z_NO_FLUSH);
        *size += step_size - stream->avail_out;
        if (status == Z_STREAM_END) {
            inflater->is_finished = true;
        } else if (status == Z_MEM_ERROR) {
            return GitResult::SystemError;
        } else if (status != Z_OK && status != Z_BUF_ERROR) {
            return GitResult::Corrupt;
        } else if (stream->avail_in == 0 && stream->avail_out != 0) {
            inflater->needs_input = true;
        } else if (status == Z_BUF_ERROR) {
            // No progress although there are bytes to take and room to fill: not a state zlib documents.
            return GitResult::Corrupt;
        }
    }
    return GitResult::Ok;
}

// After the content was read: Corrupt unless the stream ends here.
static GitResult git_inflater_finish(GitInflater *inflater) {
    while (!inflater->is_finished) {
        uint8_t excess_byte;
        uint64_t excess_size = 0;
        GitResult result = git_inflater_read(inflater, &excess_byte, 1, &excess_size);
        if (result != GitResult::Ok) return result;
        if (excess_size > 0 || !inflater->is_finished) return GitResult::Corrupt;
    }
    return GitResult::Ok;
}

// Whether `available_size` bytes of a file can hold a stream with `content_size` bytes of content.
static bool git_inflate_size_is_plausible(uint64_t content_size, uint64_t available_size) {
    return content_size / GIT_INFLATE_RATIO_LIMIT <= available_size;
}

// Inflates a whole stream of exactly `size` bytes into `target`. The piece buffer it may take from
// scratch is given back.
static GitResult git_object_reader_inflate(GitObjectReader *reader, int32_t descriptor, uint64_t offset, uint64_t end_offset,
                                           String buffered, uint8_t *target, uint64_t size) {
    Arena *scratch = &reader->repository->scratch;
    uint64_t scratch_mark = scratch->used_size;
    GitInflater inflater;
    git_inflater_start(&inflater, reader, descriptor, offset, end_offset, buffered, size);
    git_inflater_expect_size(&inflater, size);
    uint64_t read_size = 0;
    GitResult result = git_inflater_read(&inflater, target, size, &read_size);
    if (result == GitResult::Ok && read_size != size) result = GitResult::Corrupt;
    if (result == GitResult::Ok) result = git_inflater_finish(&inflater);
    arena_rewind(scratch, scratch_mark);
    return result;
}

struct GitPackEntry {
    uint8_t type;            // 1 to 4: GitObjectKind; 6 and 7: a delta
    uint64_t size;           // of the content, or of the delta
    uint64_t data_offset;    // pack offset of the zlib stream
    uint64_t base_offset;    // for GIT_PACK_TYPE_OFFSET_DELTA
    GitObjectId base_id;     // for GIT_PACK_TYPE_REFERENCE_DELTA
    String buffered;         // the start of the stream, in the reader's block
    int32_t descriptor;      // of the pack, open
    uint64_t data_end_offset;
};

// Reads the header of the entry at `pack_offset`. The pack is opened when it is not; when its files
// are gone the reader is disturbed.
static GitResult git_object_reader_read_entry(GitObjectReader *reader, uint32_t pack_index, uint64_t pack_offset,
                                              GitPackEntry *entry) {
    GitRepository *repository = reader->repository;
    *entry = {};
    GitResult result = git_pack_open(repository, pack_index);
    if (result == GitResult::NotFound) {
        reader->is_disturbed = true;
        return GitResult::SystemError;
    }
    if (result != GitResult::Ok) return result;
    GitPack *pack = &repository->packs.items[pack_index];
    repository->pack_use_clock += 1;
    pack->last_used = repository->pack_use_clock;
    uint64_t data_end_offset = git_pack_data_end_offset(repository, pack);
    if (pack_offset < GIT_PACK_HEADER_SIZE || pack_offset >= data_end_offset) return GitResult::Corrupt;

    uint64_t block_size = 0;
    result = git_file_read_at(pack->pack_descriptor, pack_offset, reader->block,
                              minimum(GIT_PACK_BLOCK_SIZE, data_end_offset - pack_offset), &block_size);
    if (result != GitResult::Ok) return result;
    if (block_size == 0) return GitResult::Corrupt;

    uint64_t position = 0;
    uint8_t byte = reader->block[position];
    position += 1;
    entry->type = (byte >> 4) & 7;
    uint64_t size = byte & 15;
    uint32_t shift = 4;
    while ((byte & 0x80) != 0) {
        if (position == block_size || shift >= 64) return GitResult::Corrupt;
        byte = reader->block[position];
        position += 1;
        uint64_t bits = byte & 0x7f;
        if (shift > 57 && (bits >> (64 - shift)) != 0) return GitResult::Corrupt;
        size |= bits << shift;
        shift += 7;
    }
    entry->size = size;

    if (entry->type == GIT_PACK_TYPE_OFFSET_DELTA) {
        if (position == block_size) return GitResult::Corrupt;
        byte = reader->block[position];
        position += 1;
        uint64_t distance = byte & 0x7f;
        while ((byte & 0x80) != 0) {
            if (position == block_size) return GitResult::Corrupt;
            byte = reader->block[position];
            position += 1;
            distance += 1;
            if (distance > (UINT64_MAX >> 7)) return GitResult::Corrupt;
            distance = (distance << 7) | (byte & 0x7f);
        }
        if (distance == 0 || distance > pack_offset - GIT_PACK_HEADER_SIZE) return GitResult::Corrupt;
        entry->base_offset = pack_offset - distance;
    } else if (entry->type == GIT_PACK_TYPE_REFERENCE_DELTA) {
        if (block_size - position < repository->object_id_size) return GitResult::Corrupt;
        memcpy(entry->base_id.bytes, reader->block + position, repository->object_id_size);
        position += repository->object_id_size;
    } else if (entry->type < 1 || entry->type > 4) {
        return GitResult::Corrupt;
    }
    entry->data_offset = pack_offset + position;
    entry->buffered = String{reader->block + position, block_size - position};
    entry->descriptor = pack->pack_descriptor;
    entry->data_end_offset = data_end_offset;
    if (!git_inflate_size_is_plausible(entry->size, data_end_offset - entry->data_offset)) return GitResult::Corrupt;
    return GitResult::Ok;
}

static GitResult git_object_reader_inflate_entry(GitObjectReader *reader, const GitPackEntry *entry, uint8_t *target) {
    return git_object_reader_inflate(reader, entry->descriptor, entry->data_offset + entry->buffered.size,
                                     entry->data_end_offset, entry->buffered, target, entry->size);
}

// Reads one number of a delta header: seven bits per byte, the low ones first.
static bool git_delta_read_size(String delta, uint64_t *offset, uint64_t *size) {
    uint64_t value = 0;
    uint32_t shift = 0;
    for (;;) {
        if (*offset >= delta.size || shift >= 64) return false;
        uint8_t byte = delta.data[*offset];
        *offset += 1;
        uint64_t bits = byte & 0x7f;
        if (shift > 57 && (bits >> (64 - shift)) != 0) return false;
        value |= bits << shift;
        shift += 7;
        if ((byte & 0x80) == 0) break;
    }
    *size = value;
    return true;
}

struct GitDeltaHeader {
    uint64_t base_size;
    uint64_t result_size;
    uint64_t header_size;
};

// `delta` may be only the start of a delta.
static bool git_delta_read_header(String delta, GitDeltaHeader *header) {
    uint64_t offset = 0;
    if (!git_delta_read_size(delta, &offset, &header->base_size)) return false;
    if (!git_delta_read_size(delta, &offset, &header->result_size)) return false;
    header->header_size = offset;
    return true;
}

// Builds `result_size` bytes at `target` from `base` and the instructions of `delta`. False when an
// instruction reaches outside the base, the delta or the target, or the target is not filled exactly.
static bool git_delta_apply(String delta, uint64_t header_size, String base, uint8_t *target, uint64_t result_size) {
    const uint8_t *position = delta.data + header_size;
    const uint8_t *end = delta.data + delta.size;
    uint64_t written_size = 0;
    while (position < end) {
        uint8_t instruction = *position;
        position += 1;
        if ((instruction & 0x80) != 0) {
            uint64_t copy_offset = 0;
            uint64_t copy_size = 0;
            for (uint32_t bit = 0; bit < 4; bit += 1) {
                if ((instruction & (1u << bit)) == 0) continue;
                if (position == end) return false;
                copy_offset |= (uint64_t)*position << (8 * bit);
                position += 1;
            }
            for (uint32_t bit = 0; bit < 3; bit += 1) {
                if ((instruction & (0x10u << bit)) == 0) continue;
                if (position == end) return false;
                copy_size |= (uint64_t)*position << (8 * bit);
                position += 1;
            }
            if (copy_size == 0) copy_size = 0x10000;
            if (copy_offset > base.size || copy_size > base.size - copy_offset) return false;
            if (copy_size > result_size - written_size) return false;
            memcpy(target + written_size, base.data + copy_offset, copy_size);
            written_size += copy_size;
        } else {
            uint64_t insert_size = instruction;
            if (insert_size == 0 || insert_size > (uint64_t)(end - position)) return false;
            if (insert_size > result_size - written_size) return false;
            memcpy(target + written_size, position, insert_size);
            position += insert_size;
            written_size += insert_size;
        }
    }
    return written_size == result_size;
}

// Whether a delta of `delta_size` bytes can have a result of `result_size` bytes: an instruction
// takes at most 8 bytes and yields at least one, and takes at least one and yields less than 16 MB.
static bool git_delta_sizes_are_plausible(uint64_t delta_size, uint64_t result_size) {
    if ((delta_size - minimum(delta_size, GIT_DELTA_HEADER_SIZE_LIMIT)) / 8 > result_size) return false;
    return result_size >> 24 <= delta_size;
}

// The first bytes of an entry's content, inflated from the block that came with its header: nothing
// more is read from the file. `*size` is smaller than asked for when the block does not yield them.
static GitResult git_object_reader_inflate_entry_prefix(GitObjectReader *reader, const GitPackEntry *entry, uint8_t *target,
                                                        uint64_t capacity, uint64_t *size) {
    GitInflater inflater;
    git_inflater_start(&inflater, reader, entry->descriptor, 0, 0, entry->buffered, 0);
    return git_inflater_read(&inflater, target, minimum(capacity, entry->size), size);
}

// A loose object whose header was read and whose content is still to be inflated.
struct GitLooseObject {
    GitInflater inflater;
    GitObjectKind kind;
    uint64_t size;
    uint8_t prefix[GIT_LOOSE_HEADER_SIZE_LIMIT];   // "<kind> <size>", a zero byte, and the first bytes of the content
    uint64_t prefix_size;
    uint64_t header_size;
};

static GitResult git_object_reader_start_loose(GitObjectReader *reader, int32_t descriptor, uint64_t file_size,
                                               GitLooseObject *object) {
    object->kind = GitObjectKind::None;
    object->size = 0;
    // The header is inflated from the reader's block, so that scratch is untouched until the size is known.
    uint64_t block_size = 0;
    GitResult result = git_file_read_at(descriptor, 0, reader->block, minimum(GIT_PACK_BLOCK_SIZE, file_size), &block_size);
    if (result != GitResult::Ok) return result;
    git_inflater_start(&object->inflater, reader, descriptor, block_size, file_size, String{reader->block, block_size},
                       file_size);
    git_inflater_expect_size(&object->inflater, sizeof(object->prefix));
    result = git_inflater_read(&object->inflater, object->prefix, sizeof(object->prefix), &object->prefix_size);
    if (result != GitResult::Ok) return result;

    String prefix = {object->prefix, object->prefix_size};
    uint64_t zero_offset = string_find_byte(prefix, 0, 0);
    if (zero_offset == INVALID_OFFSET) return GitResult::Corrupt;
    String header = string_slice(prefix, 0, zero_offset);
    uint64_t space_offset = string_find_byte(header, ' ', 0);
    if (space_offset == INVALID_OFFSET) return GitResult::Corrupt;
    String kind_name = string_slice(header, 0, space_offset);
    String digits = string_slice(header, space_offset + 1, header.size);
    for (uint8_t kind = (uint8_t)GitObjectKind::Commit; kind <= (uint8_t)GitObjectKind::Tag; kind += 1) {
        if (string_equals(kind_name, git_object_kind_name((GitObjectKind)kind))) object->kind = (GitObjectKind)kind;
    }
    if (object->kind == GitObjectKind::None) return GitResult::Corrupt;
    // git writes the size without leading zeros and accepts no other form.
    if (digits.size > 1 && digits.data[0] == '0') return GitResult::Corrupt;
    if (!string_parse_uint64(digits, &object->size)) return GitResult::Corrupt;
    object->header_size = zero_offset + 1;
    if (!git_inflate_size_is_plausible(object->size, file_size)) return GitResult::Corrupt;
    if (object->prefix_size - object->header_size > object->size) return GitResult::Corrupt;
    uint64_t stream_content_size;
    if (__builtin_add_overflow(object->size, object->header_size, &stream_content_size)) return GitResult::Corrupt;
    git_inflater_expect_size(&object->inflater, stream_content_size);
    return GitResult::Ok;
}

// Inflates the content, `object->size` bytes, into `target`.
static GitResult git_object_reader_finish_loose(GitLooseObject *object, uint8_t *target) {
    uint64_t carried_size = object->prefix_size - object->header_size;
    if (carried_size > 0) memcpy(target, object->prefix + object->header_size, carried_size);
    uint64_t read_size = 0;
    GitResult result = git_inflater_read(&object->inflater, target + carried_size, object->size - carried_size, &read_size);
    if (result == GitResult::Ok && read_size != object->size - carried_size) result = GitResult::Corrupt;
    if (result == GitResult::Ok) result = git_inflater_finish(&object->inflater);
    return result;
}

// One step of a delta chain: the object at pack_offset is the result of applying this delta to its base.
struct GitDeltaLink {
    uint32_t pack_index;
    uint64_t pack_offset;
    uint64_t data_offset;
    uint64_t delta_size;
    uint64_t base_size;
    uint64_t result_size;
    const uint8_t *delta;   // in scratch; nullptr for a large delta, which is inflated when it is applied
};

// Reads the object at `pack_offset`. A delta chain is first followed down to an object that is
// stored whole or held in the delta cache, collecting the links, and then applied from there up.
// `*loose_descriptor` receives the descriptor of a loose base, which the caller closes.
static GitResult git_object_reader_read_packed(GitObjectReader *reader, uint32_t pack_index, uint64_t pack_offset,
                                               uint64_t size_limit, Arena *arena, GitObjectKind *kind, String *content,
                                               int32_t *loose_descriptor) {
    GitRepository *repository = reader->repository;
    Arena *scratch = &repository->scratch;
    uint64_t intermediate_size_limit = maximum(size_limit, GIT_DELTA_BASE_SIZE_LIMIT);

    GitList<GitDeltaLink> links = {};
    bool has_cached_root = false;
    bool has_loose_root = false;
    String cached_content = {};
    GitObjectKind chain_kind = GitObjectKind::None;
    GitPackEntry root_entry = {};
    GitLooseObject loose_root;
    uint8_t *chain_content = nullptr;
    uint64_t chain_content_size = 0;
    uint32_t root_pack_index = pack_index;
    uint64_t root_pack_offset = pack_offset;
    for (;;) {
        if (git_object_reader_is_cancelled(reader)) return GitResult::Cancelled;
        const GitDeltaCacheEntry *cached = git_delta_cache_find(repository, root_pack_index, root_pack_offset);
        if (cached != nullptr) {
            // Copied out of the entry: entries move when a pack is dropped, their content does not.
            has_cached_root = true;
            cached_content = cached->content;
            chain_kind = cached->kind;
            break;
        }
        GitResult result = git_object_reader_read_entry(reader, root_pack_index, root_pack_offset, &root_entry);
        if (result != GitResult::Ok) return result;
        if (root_entry.type != GIT_PACK_TYPE_OFFSET_DELTA && root_entry.type != GIT_PACK_TYPE_REFERENCE_DELTA) {
            chain_kind = (GitObjectKind)root_entry.type;
            break;
        }

        if (links.count == GIT_DELTA_CHAIN_LIMIT) return GitResult::Corrupt;
        if (links.count == 0) {
            uint8_t prefix[GIT_DELTA_HEADER_SIZE_LIMIT];
            uint64_t prefix_size = 0;
            GitDeltaHeader header;
            result = git_object_reader_inflate_entry_prefix(reader, &root_entry, prefix, sizeof(prefix), &prefix_size);
            if (result != GitResult::Ok) return result;
            if (!git_delta_read_header(String{prefix, prefix_size}, &header)) return GitResult::Corrupt;
            if (!git_delta_sizes_are_plausible(root_entry.size, header.result_size)) return GitResult::Corrupt;
            if (header.result_size > size_limit) return GitResult::TooLarge;
            chain_content = git_object_reader_allocate_content(reader, arena, header.result_size);
            if (chain_content == nullptr) return git_object_reader_full_result(reader, arena);
            chain_content_size = header.result_size;
        }
        GitDeltaLink *link = git_list_append(&links, scratch);
        if (link == nullptr) return GitResult::TooLarge;
        link->pack_index = root_pack_index;
        link->pack_offset = root_pack_offset;
        link->data_offset = root_entry.data_offset;
        link->delta_size = root_entry.size;
        GitDeltaHeader header;
        if (root_entry.size <= GIT_DELTA_INLINE_SIZE_LIMIT) {
            uint8_t *delta = git_object_reader_allocate_scratch(reader, root_entry.size);
            if (delta == nullptr) return GitResult::TooLarge;
            result = git_object_reader_inflate_entry(reader, &root_entry, delta);
            if (result != GitResult::Ok) return result;
            link->delta = delta;
            if (!git_delta_read_header(String{delta, root_entry.size}, &header)) return GitResult::Corrupt;
        } else {
            uint8_t prefix[GIT_DELTA_HEADER_SIZE_LIMIT];
            uint64_t prefix_size = 0;
            result = git_object_reader_inflate_entry_prefix(reader, &root_entry, prefix, sizeof(prefix), &prefix_size);
            if (result != GitResult::Ok) return result;
            if (!git_delta_read_header(String{prefix, prefix_size}, &header)) return GitResult::Corrupt;
        }
        link->base_size = header.base_size;
        link->result_size = header.result_size;
        bool is_requested_object = links.count == 1;
        if (header.result_size > (is_requested_object ? size_limit : intermediate_size_limit)) return GitResult::TooLarge;
        if (header.base_size > intermediate_size_limit) return GitResult::TooLarge;
        if (!is_requested_object && links.items[links.count - 2].base_size != header.result_size) return GitResult::Corrupt;
        if (!git_delta_sizes_are_plausible(link->delta_size, header.result_size)) return GitResult::Corrupt;

        if (root_entry.type == GIT_PACK_TYPE_OFFSET_DELTA) {
            root_pack_offset = root_entry.base_offset;
            continue;
        }
        GitObjectLocation location;
        result = git_object_locate(repository, root_entry.base_id, &location, &reader->is_disturbed);
        if (result == GitResult::Ok && location.is_loose) *loose_descriptor = location.loose_descriptor;
        if (reader->is_disturbed) return GitResult::SystemError;
        if (result != GitResult::Ok) return result;
        if (location.is_loose) {
            result = git_object_reader_start_loose(reader, location.loose_descriptor, location.loose_file_size, &loose_root);
            if (result != GitResult::Ok) return result;
            has_loose_root = true;
            chain_kind = loose_root.kind;
            break;
        }
        root_pack_index = location.pack_index;
        root_pack_offset = location.pack_offset;
    }

    if (links.count == 0) {
        uint64_t size = has_cached_root ? cached_content.size : root_entry.size;
        if (size > size_limit) return GitResult::TooLarge;
        uint8_t *data = git_object_reader_allocate_content(reader, arena, size);
        if (data == nullptr) return git_object_reader_full_result(reader, arena);
        if (has_cached_root) {
            if (size > 0) memcpy(data, cached_content.data, size);
        } else {
            GitResult result = git_object_reader_inflate_entry(reader, &root_entry, data);
            if (result != GitResult::Ok) return result;
        }
        *kind = chain_kind;
        *content = String{data, size};
        return GitResult::Ok;
    }

    uint64_t root_size = has_cached_root ? cached_content.size : (has_loose_root ? loose_root.size : root_entry.size);
    if (links.items[links.count - 1].base_size != root_size) return GitResult::Corrupt;

    // The root, unless it is in the cache, and the result of every link but the last one applied are
    // held in scratch, in turns in two buffers: each is the base of the next and can go after that.
    uint64_t buffer_sizes[2] = {0, 0};
    bool is_buffer_needed[2] = {false, false};
    uint32_t buffer_index = 0;
    if (!has_cached_root) {
        buffer_sizes[0] = root_size;
        is_buffer_needed[0] = true;
        buffer_index = 1;
    }
    uint64_t delta_buffer_size = 0;
    bool is_delta_buffer_needed = false;
    for (uint64_t link_index = links.count; link_index-- > 0;) {
        const GitDeltaLink *link = &links.items[link_index];
        if (link->delta == nullptr) {
            delta_buffer_size = maximum(delta_buffer_size, link->delta_size);
            is_delta_buffer_needed = true;
        }
        if (link_index == 0) continue;
        buffer_sizes[buffer_index] = maximum(buffer_sizes[buffer_index], link->result_size);
        is_buffer_needed[buffer_index] = true;
        buffer_index ^= 1;
    }
    uint8_t *buffers[2] = {nullptr, nullptr};
    for (buffer_index = 0; buffer_index < 2; buffer_index += 1) {
        if (!is_buffer_needed[buffer_index]) continue;
        buffers[buffer_index] = git_object_reader_allocate_scratch(reader, buffer_sizes[buffer_index]);
        if (buffers[buffer_index] == nullptr) return GitResult::TooLarge;
    }
    uint8_t *delta_buffer = nullptr;
    if (is_delta_buffer_needed) {
        delta_buffer = git_object_reader_allocate_scratch(reader, delta_buffer_size);
        if (delta_buffer == nullptr) return GitResult::TooLarge;
    }

    String source = cached_content;
    buffer_index = 0;
    if (!has_cached_root) {
        GitResult result = has_loose_root ? git_object_reader_finish_loose(&loose_root, buffers[0])
                                          : git_object_reader_inflate_entry(reader, &root_entry, buffers[0]);
        if (result != GitResult::Ok) return result;
        source = String{buffers[0], root_size};
        buffer_index = 1;
    }
    bool is_source_cacheable = !has_cached_root && !has_loose_root;
    uint32_t source_pack_index = root_pack_index;
    uint64_t source_pack_offset = root_pack_offset;
    for (uint64_t link_index = links.count; link_index-- > 0;) {
        const GitDeltaLink *link = &links.items[link_index];
        if (git_object_reader_is_cancelled(reader)) return GitResult::Cancelled;
        String delta = {link->delta, link->delta_size};
        if (link->delta == nullptr) {
            GitResult result = git_pack_open(repository, link->pack_index);
            if (result == GitResult::NotFound) {
                reader->is_disturbed = true;
                return GitResult::SystemError;
            }
            if (result != GitResult::Ok) return result;
            const GitPack *pack = &repository->packs.items[link->pack_index];
            uint64_t data_end_offset = git_pack_data_end_offset(repository, pack);
            if (link->data_offset > data_end_offset) return GitResult::Corrupt;
            result = git_object_reader_inflate(reader, pack->pack_descriptor, link->data_offset, data_end_offset, String{},
                                               delta_buffer, link->delta_size);
            if (result != GitResult::Ok) return result;
            delta.data = delta_buffer;
        }
        GitDeltaHeader header;
        if (!git_delta_read_header(delta, &header)) return GitResult::Corrupt;
        if (header.base_size != source.size || header.result_size != link->result_size) return GitResult::Corrupt;
        uint8_t *target = nullptr;
        if (link_index == 0) {
            if (header.result_size != chain_content_size) return GitResult::Corrupt;
            target = chain_content;
        } else {
            ASSERT(header.result_size <= buffer_sizes[buffer_index]);
            target = buffers[buffer_index];
            buffer_index ^= 1;
        }
        if (!git_delta_apply(delta, header.header_size, source, target, header.result_size)) return GitResult::Corrupt;
        // Only now: an insert may empty the cache, and the content of a cached root lives there.
        if (is_source_cacheable)
            git_delta_cache_insert(repository, source_pack_index, source_pack_offset, chain_kind, source);
        source = String{target, header.result_size};
        is_source_cacheable = true;
        source_pack_index = link->pack_index;
        source_pack_offset = link->pack_offset;
    }
    *kind = chain_kind;
    *content = source;
    return GitResult::Ok;
}

static GitResult git_object_reader_read_loose(GitObjectReader *reader, int32_t descriptor, uint64_t file_size,
                                              uint64_t size_limit, Arena *arena, GitObjectKind *kind, String *content) {
    GitLooseObject object;
    GitResult result = git_object_reader_start_loose(reader, descriptor, file_size, &object);
    if (result != GitResult::Ok) return result;
    if (object.size > size_limit) return GitResult::TooLarge;
    uint8_t *data = git_object_reader_allocate_content(reader, arena, object.size);
    if (data == nullptr) return git_object_reader_full_result(reader, arena);
    result = git_object_reader_finish_loose(&object, data);
    if (result != GitResult::Ok) return result;
    *kind = object.kind;
    *content = String{data, object.size};
    return GitResult::Ok;
}

static GitResult git_object_reader_read_once(GitObjectReader *reader, GitObjectId id, uint64_t size_limit, Arena *arena,
                                             GitObjectKind *kind, String *content) {
    GitObjectLocation location;
    // Nothing is held yet that a new listing of the packs could make stale.
    bool has_dropped_pack = false;
    GitResult result = git_object_locate(reader->repository, id, &location, &has_dropped_pack);
    if (result != GitResult::Ok) return result;
    int32_t loose_descriptor = location.is_loose ? location.loose_descriptor : -1;
    if (location.is_loose) {
        result = git_object_reader_read_loose(reader, loose_descriptor, location.loose_file_size, size_limit, arena, kind,
                                              content);
    } else {
        result = git_object_reader_read_packed(reader, location.pack_index, location.pack_offset, size_limit, arena, kind,
                                               content, &loose_descriptor);
    }
    git_file_close(loose_descriptor);
    return result;
}

static GitResult git_object_reader_read_header_once(GitObjectReader *reader, GitObjectId id, GitObjectKind *kind,
                                                    uint64_t *size) {
    GitRepository *repository = reader->repository;
    GitObjectLocation location;
    bool has_dropped_pack = false;
    GitResult result = git_object_locate(repository, id, &location, &has_dropped_pack);
    if (result != GitResult::Ok) return result;
    bool has_size = false;
    for (uint32_t link_count = 0;; link_count += 1) {
        if (location.is_loose) {
            GitLooseObject object;
            result = git_object_reader_start_loose(reader, location.loose_descriptor, location.loose_file_size, &object);
            git_file_close(location.loose_descriptor);
            if (result != GitResult::Ok) return result;
            *kind = object.kind;
            if (!has_size) *size = object.size;
            return GitResult::Ok;
        }
        const GitDeltaCacheEntry *cached = git_delta_cache_find(repository, location.pack_index, location.pack_offset);
        if (cached != nullptr) {
            *kind = cached->kind;
            if (!has_size) *size = cached->content.size;
            return GitResult::Ok;
        }
        GitPackEntry entry;
        result = git_object_reader_read_entry(reader, location.pack_index, location.pack_offset, &entry);
        if (result != GitResult::Ok) return result;
        if (entry.type != GIT_PACK_TYPE_OFFSET_DELTA && entry.type != GIT_PACK_TYPE_REFERENCE_DELTA) {
            *kind = (GitObjectKind)entry.type;
            if (!has_size) *size = entry.size;
            return GitResult::Ok;
        }
        if (link_count == GIT_DELTA_CHAIN_LIMIT) return GitResult::Corrupt;
        if (!has_size) {
            uint8_t prefix[GIT_DELTA_HEADER_SIZE_LIMIT];
            uint64_t prefix_size = 0;
            GitDeltaHeader header;
            result = git_object_reader_inflate_entry_prefix(reader, &entry, prefix, sizeof(prefix), &prefix_size);
            if (result != GitResult::Ok) return result;
            if (!git_delta_read_header(String{prefix, prefix_size}, &header)) return GitResult::Corrupt;
            *size = header.result_size;
            has_size = true;
        }
        if (entry.type == GIT_PACK_TYPE_OFFSET_DELTA) {
            location.pack_offset = entry.base_offset;
            continue;
        }
        result = git_object_locate(repository, entry.base_id, &location, &reader->is_disturbed);
        if (reader->is_disturbed) {
            if (result == GitResult::Ok && location.is_loose) git_file_close(location.loose_descriptor);
            return GitResult::SystemError;
        }
        if (result != GitResult::Ok) return result;
    }
}

// Lists the packs again after a read was disturbed, so that the next attempt starts from what is there now.
static void git_object_reader_recover(GitObjectReader *reader) {
    bool has_dropped_pack = false;
    git_packs_list(reader->repository, &has_dropped_pack);
    reader->is_disturbed = false;
}

// Files that are open may be damaged where the files that now have their names are not: a pack that
// was put back, a file system that failed for a while. So a read that found damage ends by closing
// the packs, and what is read next comes from the files that are there then. True when it did.
static bool git_object_reader_give_up_files(GitObjectReader *reader, GitResult result) {
    if (result != GitResult::Corrupt && result != GitResult::UnsupportedFormat) return false;
    git_packs_close(reader->repository);
    return true;
}

// True when a read can meet what the repository took from files before the read began.
static bool git_object_reader_has_kept_files(const GitObjectReader *reader) {
    return reader->repository->open_pack_count > 0 || reader->repository->delta_cache_entry_count > 0;
}

static GitResult git_object_reader_read_attempts(GitObjectReader *reader, GitObjectId id, uint64_t size_limit, Arena *arena,
                                                 GitObjectKind *kind, String *content) {
    GitRepository *repository = reader->repository;
    Arena *scratch = &repository->scratch;
    *kind = GitObjectKind::None;
    *content = {};
    if (!reader->has_stream) return GitResult::SystemError;
    uint64_t scratch_mark = scratch->used_size;
    uint64_t arena_mark = arena->used_size;
    GitResult result = GitResult::SystemError;
    for (uint32_t attempt = 0; attempt < GIT_OBJECT_READ_ATTEMPT_LIMIT; attempt += 1) {
        reader->is_disturbed = false;
        result = git_object_reader_read_once(reader, id, size_limit, arena, kind, content);
        git_object_reader_note_scratch_use(reader);
        // With scratch as the target, the content stays and the working memory above it goes.
        bool is_content_in_scratch = arena == scratch && result == GitResult::Ok;
        arena_rewind(scratch, is_content_in_scratch ? reader->content_end_mark : scratch_mark);
        if (!reader->is_disturbed) break;
        arena_rewind(arena, arena_mark);
        result = GitResult::SystemError;
        git_object_reader_recover(reader);
    }
    if (result == GitResult::Ok && !git_object_content_has_id(repository, id, *kind, *content)) result = GitResult::Corrupt;
    if (result != GitResult::Ok) {
        arena_rewind(arena, arena_mark);
        *kind = GitObjectKind::None;
        *content = {};
    }
    return result;
}

GitResult git_object_reader_read(GitObjectReader *reader, GitObjectId id, uint64_t size_limit, Arena *arena,
                                 GitObjectKind *kind, String *content) {
    bool has_kept_files = git_object_reader_has_kept_files(reader);
    GitResult result = git_object_reader_read_attempts(reader, id, size_limit, arena, kind, content);
    if (git_object_reader_give_up_files(reader, result) && has_kept_files) {
        result = git_object_reader_read_attempts(reader, id, size_limit, arena, kind, content);
        git_object_reader_give_up_files(reader, result);
    }
    return result;
}

static GitResult git_object_reader_read_header_attempts(GitObjectReader *reader, GitObjectId id, GitObjectKind *kind,
                                                        uint64_t *size) {
    Arena *scratch = &reader->repository->scratch;
    *kind = GitObjectKind::None;
    *size = 0;
    if (!reader->has_stream) return GitResult::SystemError;
    uint64_t scratch_mark = scratch->used_size;
    GitResult result = GitResult::SystemError;
    for (uint32_t attempt = 0; attempt < GIT_OBJECT_READ_ATTEMPT_LIMIT; attempt += 1) {
        reader->is_disturbed = false;
        result = git_object_reader_read_header_once(reader, id, kind, size);
        git_object_reader_note_scratch_use(reader);
        arena_rewind(scratch, scratch_mark);
        if (!reader->is_disturbed) break;
        result = GitResult::SystemError;
        git_object_reader_recover(reader);
    }
    if (result != GitResult::Ok) {
        *kind = GitObjectKind::None;
        *size = 0;
    }
    return result;
}

GitResult git_object_reader_read_header(GitObjectReader *reader, GitObjectId id, GitObjectKind *kind, uint64_t *size) {
    bool has_kept_files = git_object_reader_has_kept_files(reader);
    GitResult result = git_object_reader_read_header_attempts(reader, id, kind, size);
    if (git_object_reader_give_up_files(reader, result) && has_kept_files) {
        result = git_object_reader_read_header_attempts(reader, id, kind, size);
        git_object_reader_give_up_files(reader, result);
    }
    return result;
}

GitResult git_object_reader_read_kind(GitObjectReader *reader, GitObjectId id, GitObjectKind kind, uint64_t size_limit,
                                      Arena *arena, String *content) {
    uint64_t arena_mark = arena->used_size;
    GitObjectKind read_kind;
    GitResult result = git_object_reader_read(reader, id, size_limit, arena, &read_kind, content);
    if (result == GitResult::Ok && read_kind != kind) {
        arena_rewind(arena, arena_mark);
        *content = {};
        result = GitResult::Corrupt;
    }
    return result;
}

static int64_t git_commit_line_parse_time(String line) {
    uint64_t offset = string_find_last_byte(line, '>');
    if (offset == INVALID_OFFSET) return 0;
    offset += 1;
    while (offset < line.size && line.data[offset] == ' ') offset += 1;
    bool is_negative = offset < line.size && line.data[offset] == '-';
    if (is_negative) offset += 1;
    int64_t magnitude = 0;
    while (offset < line.size && line.data[offset] >= '0' && line.data[offset] <= '9') {
        int64_t digit = line.data[offset] - '0';
        // A time no clock can show keeps the largest value instead of wrapping around.
        magnitude = magnitude > (INT64_MAX - digit) / 10 ? INT64_MAX : magnitude * 10 + digit;
        offset += 1;
    }
    return is_negative ? -magnitude : magnitude;
}

bool git_commit_text_parse(String content, uint32_t object_id_size, GitCommitText *text) {
    *text = {};
    uint64_t digit_count = 2 * (uint64_t)object_id_size;
    String tree_keyword = string_literal("tree ");
    String parent_keyword = string_literal("parent ");
    if (!string_starts_with(content, tree_keyword) || content.size < tree_keyword.size + digit_count + 1) return false;
    uint64_t offset = tree_keyword.size;
    if (!git_object_id_parse(string_slice(content, offset, offset + digit_count), object_id_size, &text->tree_id))
        return false;
    offset += digit_count;
    if (content.data[offset] != '\n') return false;
    offset += 1;

    text->first_parent_offset = offset;
    uint64_t parent_line_size = parent_keyword.size + digit_count + 1;
    while (string_starts_with(string_slice(content, offset, content.size), parent_keyword)) {
        if (content.size - offset < parent_line_size || text->parent_count == UINT32_MAX) return false;
        GitObjectId parent_id;
        String digits = string_slice(content, offset + parent_keyword.size, offset + parent_keyword.size + digit_count);
        if (!git_object_id_parse(digits, object_id_size, &parent_id)) return false;
        if (content.data[offset + parent_line_size - 1] != '\n') return false;
        text->parent_count += 1;
        offset += parent_line_size;
    }

    bool has_committer = false;
    while (offset < content.size) {
        uint64_t line_end_offset = string_find_byte(content, '\n', offset);
        if (line_end_offset == INVALID_OFFSET) line_end_offset = content.size;
        String line = string_slice(content, offset, line_end_offset);
        offset = minimum(line_end_offset + 1, content.size);
        if (line.size == 0) {
            text->message = string_slice(content, offset, content.size);
            break;
        }
        if (!has_committer && string_starts_with(line, string_literal("committer "))) {
            text->committer_time_seconds = git_commit_line_parse_time(line);
            has_committer = true;
        }
    }
    return true;
}

GitObjectId git_commit_text_parent_id(String content, uint32_t object_id_size, const GitCommitText *text,
                                      uint32_t parent_index) {
    ASSERT(parent_index < text->parent_count);
    uint64_t digit_count = 2 * (uint64_t)object_id_size;
    uint64_t parent_line_size = 7 + digit_count + 1;
    uint64_t digits_offset = text->first_parent_offset + parent_index * parent_line_size + 7;
    GitObjectId parent_id = {};
    bool is_parsed =
        git_object_id_parse(string_slice(content, digits_offset, digits_offset + digit_count), object_id_size, &parent_id);
    ASSERT(is_parsed);
    return parent_id;
}
