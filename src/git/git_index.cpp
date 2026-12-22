#include "git/git_index.h"

#include <CommonCrypto/CommonDigest.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

#include "base/string.h"
#include "git/git_file.h"
#include "git/git_objects.h"

constexpr uint64_t INDEX_HEADER_SIZE = 12;
constexpr uint64_t INDEX_ENTRY_STATUS_SIZE = 40;
constexpr uint64_t INDEX_ENTRY_MODE_OFFSET = 24;
constexpr uint64_t INDEX_EXTENSION_HEADER_SIZE = 8;
constexpr uint32_t INDEX_FLAG_ASSUMED_UNCHANGED = 0x8000;
constexpr uint32_t INDEX_FLAG_EXTENDED = 0x4000;
constexpr uint32_t INDEX_FLAG_STAGE_SHIFT = 12;
constexpr uint32_t INDEX_FLAG_STAGE_MASK = 3;
// The stored size of a path; this value itself stands for every path that is at least as long.
constexpr uint32_t INDEX_FLAG_PATH_SIZE_MASK = 0x0fff;
constexpr uint32_t INDEX_EXTENDED_FLAG_SKIPPED_IN_WORK_TREE = 0x4000;
constexpr uint32_t INDEX_EXTENDED_FLAG_INTENT_TO_ADD = 0x2000;
// read() and the digest functions take sizes below 2^31 and 2^32.
constexpr uint64_t INDEX_CHUNK_SIZE = 1ull << 30;

static uint32_t index_read_uint16(const uint8_t *data) {
    return ((uint32_t)data[0] << 8) | (uint32_t)data[1];
}

static uint32_t index_read_uint32(const uint8_t *data) {
    return ((uint32_t)data[0] << 24) | ((uint32_t)data[1] << 16) | ((uint32_t)data[2] << 8) | (uint32_t)data[3];
}

static bool index_bytes_are_zero(const uint8_t *data, uint64_t size) {
    for (uint64_t offset = 0; offset < size; offset += 1) {
        if (data[offset] != 0) return false;
    }
    return true;
}

// Whether the last `object_id_size` bytes of `file` are the hash of the bytes before them.
static bool index_checksum_is_valid(String file, uint32_t object_id_size) {
    uint64_t content_size = file.size - object_id_size;
    uint8_t digest[GIT_SHA256_SIZE] = {};
    if (object_id_size == GIT_SHA1_SIZE) {
// SHA-1 is deprecated for security; here it is the checksum that git's file format prescribes.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        CC_SHA1_CTX context;
        CC_SHA1_Init(&context);
        for (uint64_t offset = 0; offset < content_size; offset += INDEX_CHUNK_SIZE) {
            CC_SHA1_Update(&context, file.data + offset, (CC_LONG)minimum(content_size - offset, INDEX_CHUNK_SIZE));
        }
        CC_SHA1_Final(digest, &context);
#pragma clang diagnostic pop
    } else {
        CC_SHA256_CTX context;
        CC_SHA256_Init(&context);
        for (uint64_t offset = 0; offset < content_size; offset += INDEX_CHUNK_SIZE) {
            CC_SHA256_Update(&context, file.data + offset, (CC_LONG)minimum(content_size - offset, INDEX_CHUNK_SIZE));
        }
        CC_SHA256_Final(digest, &context);
    }
    return memcmp(digest, file.data + content_size, object_id_size) == 0;
}

// Where the parts of one entry lie in the file.
struct GitIndexEntryLayout {
    uint32_t flags;
    uint32_t extended_flags;
    uint64_t kept_path_size;     // version 4: the bytes the path shares with the path of the entry before
    uint64_t stored_path_offset;
    uint64_t stored_path_size;   // the bytes of the path that the entry holds itself
    uint64_t end_offset;
};

// The number git writes in front of a compressed path: seven bits per byte, most significant
// first, where every byte but the last adds one. False when it leaves `data` or exceeds 2^57.
static bool index_read_variable_size(String data, uint64_t *offset, uint64_t *value) {
    uint64_t next_offset = *offset;
    if (next_offset >= data.size) return false;
    uint8_t byte = data.data[next_offset];
    next_offset += 1;
    uint64_t result = byte & 0x7f;
    while ((byte & 0x80) != 0) {
        result += 1;
        if (result >= (1ull << 57) || next_offset >= data.size) return false;
        byte = data.data[next_offset];
        next_offset += 1;
        result = (result << 7) + (byte & 0x7f);
    }
    *offset = next_offset;
    *value = result;
    return true;
}

// Reads the layout of the entry at `offset` of `content`, the file without its trailing checksum.
// False when the entry does not follow the format. Looks at the path bytes only to find their end.
static bool index_entry_layout_read(String content, uint64_t offset, uint32_t version, uint32_t object_id_size,
                                    uint64_t previous_path_size, GitIndexEntryLayout *layout) {
    uint64_t fixed_size = INDEX_ENTRY_STATUS_SIZE + object_id_size + 2;
    if (offset > content.size || content.size - offset < fixed_size + 2) return false;
    layout->flags = index_read_uint16(content.data + offset + fixed_size - 2);
    layout->extended_flags = 0;
    if ((layout->flags & INDEX_FLAG_EXTENDED) != 0) {
        layout->extended_flags = index_read_uint16(content.data + offset + fixed_size);
        if ((layout->extended_flags & ~(INDEX_EXTENDED_FLAG_SKIPPED_IN_WORK_TREE | INDEX_EXTENDED_FLAG_INTENT_TO_ADD)) !=
            0) {
            return false;
        }
        fixed_size += 2;
    }
    uint64_t path_offset = offset + fixed_size;
    uint64_t flag_path_size = layout->flags & INDEX_FLAG_PATH_SIZE_MASK;

    layout->kept_path_size = 0;
    if (version == 4) {
        uint64_t removed_size = 0;
        if (!index_read_variable_size(content, &path_offset, &removed_size)) return false;
        if (removed_size > previous_path_size) return false;
        layout->kept_path_size = previous_path_size - removed_size;
    }
    if (path_offset >= content.size) return false;
    const uint8_t *terminator = (const uint8_t *)memchr(content.data + path_offset, 0, content.size - path_offset);
    if (terminator == nullptr) return false;
    layout->stored_path_offset = path_offset;
    layout->stored_path_size = (uint64_t)(terminator - (content.data + path_offset));

    uint64_t path_size = layout->kept_path_size + layout->stored_path_size;
    if (flag_path_size < INDEX_FLAG_PATH_SIZE_MASK ? path_size != flag_path_size : path_size < INDEX_FLAG_PATH_SIZE_MASK) {
        return false;
    }
    if (version == 4) {
        layout->end_offset = path_offset + layout->stored_path_size + 1;
    } else {
        // Zero bytes, at least one, fill the entry up to a multiple of eight bytes.
        uint64_t entry_size = (fixed_size + path_size + 8) & ~7ull;
        if (entry_size > content.size - offset) return false;
        layout->end_offset = offset + entry_size;
    }
    return true;
}

// Whether `path` can name an entry below the work tree: no component is empty, "." or "..", except
// that the path of a sparse directory entry ends in '/'. The first `kept_size` bytes are taken from
// a path that passed this check; of them only the last three are looked at.
static bool index_path_is_valid(String path, uint64_t kept_size, bool is_directory) {
    if (path.size == 0) return false;
    bool has_trailing_separator = path.data[path.size - 1] == '/';
    if (has_trailing_separator != is_directory) return false;
    uint64_t end_offset = has_trailing_separator ? path.size - 1 : path.size;
    // The component that the first new byte continues is valid already when three of its bytes
    // are kept; otherwise it is checked from its start.
    uint64_t component_offset = kept_size;
    for (uint32_t step = 0; step < 3 && component_offset > 0 && path.data[component_offset - 1] != '/'; step += 1) {
        component_offset -= 1;
    }
    // Nothing is new but the '/' at the end, which the path before had as well.
    if (component_offset > end_offset) return true;
    for (;;) {
        const uint8_t *separator = (const uint8_t *)memchr(path.data + component_offset, '/', end_offset - component_offset);
        uint64_t component_end_offset = separator == nullptr ? end_offset : (uint64_t)(separator - path.data);
        uint64_t component_size = component_end_offset - component_offset;
        const uint8_t *component = path.data + component_offset;
        if (component_size == 0) return false;
        if (component[0] == '.' && (component_size == 1 || (component_size == 2 && component[1] == '.'))) return false;
        if (separator == nullptr) return true;
        component_offset = component_end_offset + 1;
    }
}

// What index_entries_check finds out about the entries of a file.
struct GitIndexEntriesSummary {
    uint64_t path_bytes_size;    // the bytes that the paths need, each with the zero byte behind it
    uint64_t end_offset;         // behind the last entry
    bool has_directory_entry;    // a sparse directory entry is among them
    // A path is not valid or an entry is out of order. The extensions are looked at before this is
    // answered with Corrupt: a split index breaks these rules and is UnsupportedFormat.
    bool has_invalid_entry;
};

// Walks the `entry_count` entries from INDEX_HEADER_SIZE on and checks the path of each and its
// place in the order of GitIndex.entries. False when an entry leaves `content`. Every byte of
// `content` is looked at a bounded number of times, however long the paths of version 4 become.
static bool index_entries_check(String content, uint32_t version, uint32_t object_id_size, uint32_t entry_count,
                                GitIndexEntriesSummary *summary) {
    *summary = {};
    // Version 4: the path of the entry before, of which the next one keeps the beginning. A path
    // holds no more bytes than the entries up to its own store, so none is longer than the file.
    Array<uint8_t> expanded_path = {};
    if (version == 4) expanded_path = array_create<uint8_t>(content.size);
    bool is_inside_content = true;
    uint64_t offset = INDEX_HEADER_SIZE;
    String previous_path = {};
    uint64_t previous_path_size = 0;
    uint8_t previous_stage = 0;
    for (uint32_t entry_index = 0; entry_index < entry_count; entry_index += 1) {
        GitIndexEntryLayout layout;
        if (!index_entry_layout_read(content, offset, version, object_id_size, previous_path_size, &layout)) {
            is_inside_content = false;
            break;
        }
        String stored_path = {content.data + layout.stored_path_offset, layout.stored_path_size};
        bool is_directory = index_read_uint32(content.data + offset + INDEX_ENTRY_MODE_OFFSET) == GIT_MODE_DIRECTORY;
        if (is_directory) summary->has_directory_entry = true;
        if (!summary->has_invalid_entry) {
            uint8_t stage = (uint8_t)((layout.flags >> INDEX_FLAG_STAGE_SHIFT) & INDEX_FLAG_STAGE_MASK);
            // Both paths begin with the kept bytes, so the bytes behind those decide the order.
            int32_t order =
                string_compare(string_slice(previous_path, layout.kept_path_size, previous_path.size), stored_path);
            bool is_in_order =
                entry_index == 0 || order < 0 || (order == 0 && previous_stage != 0 && previous_stage < stage);
            String path = stored_path;
            if (version == 4) {
                expanded_path.count = layout.kept_path_size;
                uint8_t *stored = array_append(&expanded_path, stored_path.size);
                ASSERT(stored != nullptr);
                memcpy(stored, stored_path.data, stored_path.size);
                path = {expanded_path.items, expanded_path.count};
            }
            summary->has_invalid_entry = !is_in_order || !index_path_is_valid(path, layout.kept_path_size, is_directory);
            previous_path = path;
            previous_stage = stage;
        }
        previous_path_size = layout.kept_path_size + layout.stored_path_size;
        // A path is shorter than the file and there are at most 2^32 entries: no overflow.
        summary->path_bytes_size += previous_path_size + 1;
        offset = layout.end_offset;
    }
    array_destroy(&expanded_path);
    summary->end_offset = offset;
    return is_inside_content;
}

// Fills `entries` and `path_bytes`, which have the sizes index_entries_check found, from entries
// that passed it.
static void index_entries_fill(String content, uint32_t version, uint32_t object_id_size, uint32_t entry_count,
                               GitIndexEntry *entries, uint8_t *path_bytes) {
    uint64_t offset = INDEX_HEADER_SIZE;
    uint64_t path_bytes_offset = 0;
    String previous_path = {};
    for (uint32_t entry_index = 0; entry_index < entry_count; entry_index += 1) {
        GitIndexEntryLayout layout;
        bool is_read = index_entry_layout_read(content, offset, version, object_id_size, previous_path.size, &layout);
        ASSERT(is_read);
        const uint8_t *status = content.data + offset;
        GitIndexEntry *entry = &entries[entry_index];
        entry->changed_seconds = index_read_uint32(status);
        entry->changed_nanoseconds = index_read_uint32(status + 4);
        entry->modified_seconds = index_read_uint32(status + 8);
        entry->modified_nanoseconds = index_read_uint32(status + 12);
        entry->device = index_read_uint32(status + 16);
        entry->inode = index_read_uint32(status + 20);
        entry->mode = index_read_uint32(status + INDEX_ENTRY_MODE_OFFSET);
        entry->user_id = index_read_uint32(status + 28);
        entry->group_id = index_read_uint32(status + 32);
        entry->size = index_read_uint32(status + 36);
        memcpy(entry->id.bytes, status + INDEX_ENTRY_STATUS_SIZE, object_id_size);
        bool is_directory = entry->mode == GIT_MODE_DIRECTORY;
        entry->stage = (uint8_t)((layout.flags >> INDEX_FLAG_STAGE_SHIFT) & INDEX_FLAG_STAGE_MASK);
        entry->is_assumed_unchanged = (layout.flags & INDEX_FLAG_ASSUMED_UNCHANGED) != 0;
        entry->is_skipped_in_work_tree =
            is_directory || (layout.extended_flags & INDEX_EXTENDED_FLAG_SKIPPED_IN_WORK_TREE) != 0;
        entry->is_intent_to_add = (layout.extended_flags & INDEX_EXTENDED_FLAG_INTENT_TO_ADD) != 0;

        uint8_t *path = path_bytes + path_bytes_offset;
        if (layout.kept_path_size > 0) memcpy(path, previous_path.data, layout.kept_path_size);
        memcpy(path + layout.kept_path_size, content.data + layout.stored_path_offset, layout.stored_path_size);
        entry->path = {path, layout.kept_path_size + layout.stored_path_size};
        path_bytes_offset += entry->path.size + 1;
        previous_path = entry->path;
        offset = layout.end_offset;
    }
}

// Walks the extensions between `offset` and the end of `content`. Corrupt when one leaves
// `content`, UnsupportedFormat for one that changes what the entries mean and is not known.
// `is_sparse` tells whether the extension is there that marks a sparse index.
static GitResult index_extensions_check(String content, uint64_t offset, uint32_t object_id_size, bool *is_sparse) {
    *is_sparse = false;
    while (offset < content.size) {
        if (content.size - offset < INDEX_EXTENSION_HEADER_SIZE) return GitResult::Corrupt;
        String name = {content.data + offset, 4};
        uint64_t size = index_read_uint32(content.data + offset + 4);
        offset += INDEX_EXTENSION_HEADER_SIZE;
        if (size > content.size - offset) return GitResult::Corrupt;
        if (string_equals(name, string_literal("link"))) {
            if (size < object_id_size) return GitResult::Corrupt;
            // git writes a zero id for an index that was split once and is whole again.
            if (!index_bytes_are_zero(content.data + offset, object_id_size)) return GitResult::UnsupportedFormat;
        } else if (string_equals(name, string_literal("sdir"))) {
            *is_sparse = true;
        } else if (name.data[0] < 'A' || name.data[0] > 'Z') {
            return GitResult::UnsupportedFormat;
        }
        offset += size;
    }
    return GitResult::Ok;
}

// Parses `file`, a whole index file, into `index`, which is zero-filled and stays so unless the result is Ok.
static GitResult index_parse(GitIndex *index, String file, uint32_t object_id_size) {
    if (file.size < INDEX_HEADER_SIZE + object_id_size) return GitResult::Corrupt;
    if (memcmp(file.data, "DIRC", 4) != 0) return GitResult::Corrupt;
    uint32_t version = index_read_uint32(file.data + 4);
    if (version < 2 || version > 4) return GitResult::UnsupportedFormat;
    String content = {file.data, file.size - object_id_size};
    if (!index_bytes_are_zero(file.data + content.size, object_id_size) && !index_checksum_is_valid(file, object_id_size)) {
        return GitResult::Corrupt;
    }

    uint32_t entry_count = index_read_uint32(file.data + 8);
    uint64_t entry_size_minimum = INDEX_ENTRY_STATUS_SIZE + object_id_size + 4;
    if (entry_count > (content.size - INDEX_HEADER_SIZE) / entry_size_minimum) return GitResult::Corrupt;
    if (entry_count > GIT_INDEX_ENTRY_LIMIT) return GitResult::LimitExceeded;

    GitIndexEntriesSummary summary;
    if (!index_entries_check(content, version, object_id_size, entry_count, &summary)) return GitResult::Corrupt;
    bool is_sparse = false;
    GitResult result = index_extensions_check(content, summary.end_offset, object_id_size, &is_sparse);
    if (result != GitResult::Ok) return result;
    if (summary.has_invalid_entry || (summary.has_directory_entry && !is_sparse)) return GitResult::Corrupt;

    uint64_t entries_size = (uint64_t)entry_count * sizeof(GitIndexEntry);
    uint64_t path_bytes_size = summary.path_bytes_size;
    if (path_bytes_size > GIT_INDEX_ARENA_SIZE - entries_size) return GitResult::TooLarge;
    index->arena = arena_create(entries_size + path_bytes_size);
    index->entries = arena_allocate_array<GitIndexEntry>(&index->arena, entry_count);
    uint8_t *path_bytes = arena_allocate(&index->arena, path_bytes_size, 1);
    ASSERT(index->entries != nullptr && path_bytes != nullptr);
    index->entry_count = entry_count;
    index->version = version;
    index_entries_fill(content, version, object_id_size, entry_count, index->entries, path_bytes);
    return GitResult::Ok;
}

uint64_t git_index_file_fingerprint(uint64_t device, uint64_t inode, uint64_t size, int64_t modified_nanoseconds) {
    GitFileStatus status = {};
    status.device = device;
    status.inode = inode;
    status.size = size;
    status.modified_nanoseconds = modified_nanoseconds;
    return git_file_status_fingerprint(&status);
}

GitResult git_index_read(GitIndex *index, String index_path, uint32_t object_id_size) {
    ASSERT(object_id_size == GIT_SHA1_SIZE || object_id_size == GIT_SHA256_SIZE);
    *index = {};
    char path[PATH_MAX];
    if (index_path.size == 0 || index_path.size >= sizeof(path) || memchr(index_path.data, 0, index_path.size) != nullptr) {
        return GitResult::NotFound;
    }
    memcpy(path, index_path.data, index_path.size);
    path[index_path.size] = 0;
    // Without O_NONBLOCK, opening a pipe that somebody put in the place of the index would wait for a writer.
    int32_t descriptor = -1;
    do {
        descriptor = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    } while (descriptor < 0 && errno == EINTR);
    if (descriptor < 0) {
        return errno == ENOENT || errno == ENOTDIR || errno == ENAMETOOLONG ? GitResult::NotFound : GitResult::SystemError;
    }

    struct stat status;
    if (fstat(descriptor, &status) != 0 || !S_ISREG(status.st_mode) || status.st_size < 0) {
        close(descriptor);
        return GitResult::SystemError;
    }
    uint64_t file_size = (uint64_t)status.st_size;
    if (file_size > GIT_INDEX_FILE_SIZE_LIMIT) {
        close(descriptor);
        return GitResult::TooLarge;
    }
    // The array is not appended to, which would write every byte once more than read() does: its
    // storage ends where the reservation ends, so reading past the last byte faults in every build.
    Array<uint8_t> file = array_create<uint8_t>(file_size);
    bool has_failed = false;
    while (file.count < file_size) {
        ssize_t size = read(descriptor, file.items + file.count, minimum(file_size - file.count, INDEX_CHUNK_SIZE));
        if (size < 0 && errno == EINTR) continue;
        if (size < 0) has_failed = true;
        if (size <= 0) break;
        file.count += (uint64_t)size;
    }
    close(descriptor);

    GitResult result = GitResult::SystemError;
    // A file that ends before the size fstat() gave was cut while it was read.
    if (!has_failed) {
        result =
            file.count == file_size ? index_parse(index, String{file.items, file_size}, object_id_size) : GitResult::Corrupt;
    }
    array_destroy(&file);
    if (result != GitResult::Ok) return result;
    // A time outside the 292 years around 1970 that fit becomes the nearest time that fits.
    int64_t modified_nanoseconds = 0;
    if (__builtin_mul_overflow((int64_t)status.st_mtimespec.tv_sec, (int64_t)1000000000, &modified_nanoseconds) ||
        __builtin_add_overflow(modified_nanoseconds, (int64_t)status.st_mtimespec.tv_nsec, &modified_nanoseconds)) {
        modified_nanoseconds = status.st_mtimespec.tv_sec < 0 ? INT64_MIN : INT64_MAX;
    }
    index->file_modified_nanoseconds = modified_nanoseconds;
    index->file_fingerprint =
        git_index_file_fingerprint((uint64_t)status.st_dev, (uint64_t)status.st_ino, file_size, modified_nanoseconds);
    return GitResult::Ok;
}

void git_index_destroy(GitIndex *index) {
    arena_destroy(&index->arena);
    *index = {};
}

uint32_t git_index_find(const GitIndex *index, String path, uint8_t stage) {
    uint32_t first_index = 0;
    uint32_t end_index = index->entry_count;
    while (first_index < end_index) {
        uint32_t middle_index = first_index + (end_index - first_index) / 2;
        const GitIndexEntry *entry = &index->entries[middle_index];
        int32_t order = string_compare(entry->path, path);
        if (order == 0) order = (int32_t)entry->stage - (int32_t)stage;
        if (order == 0) return middle_index;
        if (order < 0) {
            first_index = middle_index + 1;
        } else {
            end_index = middle_index;
        }
    }
    return INVALID_INDEX;
}
