#include "git/git_pack.h"

#include <CommonCrypto/CommonDigest.h>

#include "base/string.h"
#include "git/git_file.h"
#include "git/git_list.h"
#include "git/git_sort.h"

constexpr uint64_t GIT_INDEX_HEADER_SIZE = 8;
constexpr uint64_t GIT_INDEX_FAN_OUT_SIZE = 256 * 4;
constexpr uint64_t GIT_INDEX_BLOCK_SIZE = 4096;
constexpr uint32_t GIT_INDEX_INTERPOLATION_LIMIT = 3;
constexpr uint64_t GIT_PACK_ORDER_STACK_LIMIT = 32;
// Never equal to the modification time of a directory: the next object that is not found lists again.
constexpr int64_t GIT_PACK_DIRECTORY_NOT_LISTED = INT64_MIN;

static uint32_t git_big_endian_read_uint32(const uint8_t *bytes) {
    return ((uint32_t)bytes[0] << 24) | ((uint32_t)bytes[1] << 16) | ((uint32_t)bytes[2] << 8) | (uint32_t)bytes[3];
}

static uint64_t git_big_endian_read_uint64(const uint8_t *bytes) {
    return ((uint64_t)git_big_endian_read_uint32(bytes) << 32) | (uint64_t)git_big_endian_read_uint32(bytes + 4);
}

// Corrupt outranks the rest: it says most about why an object that should be there is not.
static void git_result_keep_worst(GitResult *kept, GitResult result) {
    if (result == GitResult::Corrupt || *kept == GitResult::Corrupt) {
        *kept = GitResult::Corrupt;
    } else if (result == GitResult::UnsupportedFormat || *kept == GitResult::UnsupportedFormat) {
        *kept = GitResult::UnsupportedFormat;
    } else if (result != GitResult::ObjectMissing) {
        *kept = result;
    }
}

static void git_pack_set_path(const GitRepository *repository, const GitPack *pack, String extension, GitPathBuffer *path) {
    git_path_buffer_set(path, repository->object_directory_paths[pack->object_directory_index]);
    git_path_buffer_append(path, string_literal("/pack/"));
    git_path_buffer_append(path, pack->name);
    git_path_buffer_append(path, extension);
}

static void git_pack_close(GitRepository *repository, GitPack *pack) {
    if (pack->index_descriptor < 0) return;
    git_file_close(pack->index_descriptor);
    git_file_close(pack->pack_descriptor);
    pack->index_descriptor = -1;
    pack->pack_descriptor = -1;
    repository->open_pack_count -= 1;
}

static void git_delta_cache_clear(GitRepository *repository) {
    arena_rewind(&repository->delta_cache_arena, 0);
    repository->delta_cache_entry_count = 0;
}

void git_packs_close(GitRepository *repository) {
    for (uint64_t pack_index = 0; pack_index < repository->packs.count; pack_index += 1) {
        GitPack *pack = &repository->packs.items[pack_index];
        if (!pack->is_in_use) continue;
        git_pack_close(repository, pack);
        pack->has_read_fan_out = false;
        pack->has_id_filter = false;
    }
    git_delta_cache_clear(repository);
}

uint64_t git_pack_data_end_offset(const GitRepository *repository, const GitPack *pack) {
    return pack->pack_size - repository->object_id_size;
}

const GitDeltaCacheEntry *git_delta_cache_find(const GitRepository *repository, uint32_t pack_index, uint64_t pack_offset) {
    for (uint32_t entry_index = 0; entry_index < repository->delta_cache_entry_count; entry_index += 1) {
        const GitDeltaCacheEntry *entry = &repository->delta_cache[entry_index];
        if (entry->pack_offset == pack_offset && entry->pack_index == pack_index) return entry;
    }
    return nullptr;
}

void git_delta_cache_insert(GitRepository *repository, uint32_t pack_index, uint64_t pack_offset, GitObjectKind kind,
                            String content) {
    if (content.size > GIT_DELTA_CACHE_CONTENT_SIZE_LIMIT) return;
    if (git_delta_cache_find(repository, pack_index, pack_offset) != nullptr) return;
    if (repository->delta_cache_entry_count == GIT_DELTA_CACHE_ENTRY_LIMIT) git_delta_cache_clear(repository);
    uint8_t *data = arena_allocate(&repository->delta_cache_arena, content.size, 1);
    if (data == nullptr) {
        git_delta_cache_clear(repository);
        data = arena_allocate(&repository->delta_cache_arena, content.size, 1);
        ASSERT(data != nullptr);
    }
    if (content.size > 0) memcpy(data, content.data, content.size);
    GitDeltaCacheEntry *entry = &repository->delta_cache[repository->delta_cache_entry_count];
    repository->delta_cache_entry_count += 1;
    entry->pack_index = pack_index;
    entry->pack_offset = pack_offset;
    entry->kind = kind;
    entry->content = String{data, content.size};
}

void git_delta_cache_drop_pack(GitRepository *repository, uint32_t pack_index) {
    uint32_t entry_index = 0;
    while (entry_index < repository->delta_cache_entry_count) {
        if (repository->delta_cache[entry_index].pack_index == pack_index) {
            repository->delta_cache_entry_count -= 1;
            repository->delta_cache[entry_index] = repository->delta_cache[repository->delta_cache_entry_count];
        } else {
            entry_index += 1;
        }
    }
}

static int64_t git_pack_directory_read_modified_nanoseconds(const GitRepository *repository, uint32_t directory_index) {
    GitPathBuffer path;
    git_path_buffer_set(&path, repository->object_directory_paths[directory_index]);
    git_path_buffer_append(&path, string_literal("/pack"));
    GitFileStatus status;
    GitResult result = git_file_read_status(&path, &status);
    if (result == GitResult::NotFound) return 0;
    if (result != GitResult::Ok) return GIT_PACK_DIRECTORY_NOT_LISTED;
    return status.modified_nanoseconds;
}

static bool git_pack_directories_have_changed(const GitRepository *repository) {
    for (uint32_t directory_index = 0; directory_index < repository->object_directory_count; directory_index += 1) {
        int64_t modified_nanoseconds = git_pack_directory_read_modified_nanoseconds(repository, directory_index);
        if (modified_nanoseconds == GIT_PACK_DIRECTORY_NOT_LISTED) return true;
        if (modified_nanoseconds != repository->pack_directory_modified_nanoseconds[directory_index]) return true;
    }
    return false;
}

static void git_pack_forget_files(GitRepository *repository, uint32_t pack_index) {
    GitPack *pack = &repository->packs.items[pack_index];
    git_pack_close(repository, pack);
    git_delta_cache_drop_pack(repository, pack_index);
    pack->has_read_fan_out = false;
    pack->has_id_filter = false;
}

static GitResult git_pack_add(GitRepository *repository, uint32_t directory_index, String name,
                              uint64_t *free_search_index) {
    GitPack *pack = nullptr;
    while (*free_search_index < repository->packs.count && pack == nullptr) {
        if (!repository->packs.items[*free_search_index].is_in_use) pack = &repository->packs.items[*free_search_index];
        *free_search_index += 1;
    }
    String stored_name = {};
    uint8_t *stored_id_filter = nullptr;
    if (pack != nullptr) {
        stored_name = pack->name;
        stored_id_filter = pack->id_filter;
    }
    if (pack == nullptr) pack = array_append(&repository->packs);
    if (pack == nullptr) return GitResult::LimitExceeded;
    if (stored_name.size == name.size && name.size > 0) {
        // Pack names of one repository have one size, so a slot that is used again keeps its storage
        // and the repository arena does not grow with every `git gc`.
        memcpy((void *)stored_name.data, name.data, name.size);
    } else {
        stored_name = string_copy(name, &repository->arena);
        if (stored_name.data == nullptr) {
            pack->is_in_use = false;
            pack->index_descriptor = -1;
            pack->pack_descriptor = -1;
            return GitResult::LimitExceeded;
        }
    }
    *pack = {};
    pack->name = stored_name;
    pack->id_filter = stored_id_filter;
    pack->object_directory_index = directory_index;
    pack->index_descriptor = -1;
    pack->pack_descriptor = -1;
    pack->is_in_use = true;
    return GitResult::Ok;
}

// Brings the packs of one object directory in line with its pack directory.
static GitResult git_pack_directory_list(GitRepository *repository, uint32_t directory_index, bool *has_dropped_pack) {
    Arena *scratch = &repository->scratch;
    uint64_t scratch_mark = scratch->used_size;

    // The packs known for this directory, sorted by name, so that a listing costs
    // O((entries + packs) * log(packs)) and not their product.
    uint64_t pack_count = repository->packs.count;
    String *known_names = arena_allocate_array<String>(scratch, pack_count);
    uint32_t *known_pack_indices = arena_allocate_array<uint32_t>(scratch, pack_count);
    uint32_t *sorted_known_indices = arena_allocate_array<uint32_t>(scratch, pack_count);
    uint32_t *sort_temporary = arena_allocate_array<uint32_t>(scratch, pack_count);
    uint8_t *is_listed = arena_allocate(scratch, pack_count, 1);
    if (known_names == nullptr || known_pack_indices == nullptr || sorted_known_indices == nullptr ||
        sort_temporary == nullptr || is_listed == nullptr) {
        arena_rewind(scratch, scratch_mark);
        return GitResult::LimitExceeded;
    }
    uint64_t known_count = 0;
    for (uint64_t pack_index = 0; pack_index < pack_count; pack_index += 1) {
        const GitPack *pack = &repository->packs.items[pack_index];
        if (!pack->is_in_use || pack->object_directory_index != directory_index) continue;
        known_names[known_count] = pack->name;
        known_pack_indices[known_count] = (uint32_t)pack_index;
        sorted_known_indices[known_count] = (uint32_t)known_count;
        known_count += 1;
    }
    git_names_sort(known_names, sorted_known_indices, sort_temporary, known_count);

    int64_t modified_nanoseconds = git_pack_directory_read_modified_nanoseconds(repository, directory_index);
    // A pack that arrives in the same step of a coarse clock would leave this time as it is.
    if (git_file_time_is_racy(modified_nanoseconds)) modified_nanoseconds = GIT_PACK_DIRECTORY_NOT_LISTED;
    repository->pack_directory_modified_nanoseconds[directory_index] = modified_nanoseconds;
    GitPathBuffer path;
    git_path_buffer_set(&path, repository->object_directory_paths[directory_index]);
    git_path_buffer_append(&path, string_literal("/pack"));
    GitDirectory directory;
    GitResult result = git_directory_open(&directory, &path);
    if (result == GitResult::SystemError) {
        // The packs known so far stay: a directory that cannot be read now has not lost them.
        repository->pack_directory_modified_nanoseconds[directory_index] = GIT_PACK_DIRECTORY_NOT_LISTED;
        arena_rewind(scratch, scratch_mark);
        return result;
    }

    GitList<String> new_names = {};
    result = GitResult::Ok;
    GitDirectoryEntry entry;
    bool has_entry = directory.handle != nullptr;
    while (result == GitResult::Ok && has_entry) {
        // After a listing that broke off, the packs known so far stay as well.
        result = git_directory_read_next(&directory, &entry, &has_entry);
        if (result != GitResult::Ok || !has_entry) break;
        String extension = string_literal(".idx");
        if (!string_ends_with(entry.name, extension) || entry.name.size == extension.size) continue;
        String name = string_slice(entry.name, 0, entry.name.size - extension.size);
        uint64_t low = 0;
        uint64_t high = known_count;
        bool is_known = false;
        while (low < high && !is_known) {
            uint64_t middle = low + (high - low) / 2;
            uint32_t known_index = sorted_known_indices[middle];
            int32_t order = string_compare(name, known_names[known_index]);
            if (order == 0) {
                is_listed[known_pack_indices[known_index]] = 1;
                is_known = true;
            } else if (order < 0) {
                high = middle;
            } else {
                low = middle + 1;
            }
        }
        if (is_known) continue;
        String *new_name = new_names.count < GIT_PACK_LIMIT ? git_list_append(&new_names, scratch) : nullptr;
        if (new_name != nullptr) *new_name = string_copy(name, scratch);
        if (new_name == nullptr || new_name->data == nullptr) result = GitResult::LimitExceeded;
    }
    git_directory_close(&directory);

    if (result == GitResult::Ok) {
        for (uint64_t known_index = 0; known_index < known_count; known_index += 1) {
            uint32_t pack_index = known_pack_indices[known_index];
            GitPack *pack = &repository->packs.items[pack_index];
            if (!is_listed[pack_index] || pack->index_descriptor >= 0) *has_dropped_pack = true;
            git_pack_forget_files(repository, pack_index);
            if (!is_listed[pack_index]) pack->is_in_use = false;
        }
        uint64_t free_search_index = 0;
        for (uint64_t name_index = 0; name_index < new_names.count && result == GitResult::Ok; name_index += 1) {
            result = git_pack_add(repository, directory_index, new_names.items[name_index], &free_search_index);
        }
    }
    if (result != GitResult::Ok)
        repository->pack_directory_modified_nanoseconds[directory_index] = GIT_PACK_DIRECTORY_NOT_LISTED;
    arena_rewind(scratch, scratch_mark);
    return result;
}

GitResult git_packs_list(GitRepository *repository, bool *has_dropped_pack) {
    GitResult result = GitResult::Ok;
    for (uint32_t directory_index = 0; directory_index < repository->object_directory_count; directory_index += 1) {
        GitResult directory_result = git_pack_directory_list(repository, directory_index, has_dropped_pack);
        if (result == GitResult::Ok) result = directory_result;
    }
    return result;
}

static void git_pack_close_least_recently_used(GitRepository *repository) {
    GitPack *least_recently_used = nullptr;
    for (uint64_t pack_index = 0; pack_index < repository->packs.count; pack_index += 1) {
        GitPack *pack = &repository->packs.items[pack_index];
        if (!pack->is_in_use || pack->index_descriptor < 0) continue;
        if (least_recently_used == nullptr || pack->last_used < least_recently_used->last_used) least_recently_used = pack;
    }
    ASSERT(least_recently_used != nullptr);
    git_pack_close(repository, least_recently_used);
}

// Sets the id filter of a pack whose fan_out, object_count and index_size were just read. A filter
// that leaves out an object of the pack hides it for as long as the pack is listed, so one is taken
// only from an index file whose checksum holds: a damaged file gives none, and mending it in place
// brings every object back.
static void git_pack_read_id_filter(GitRepository *repository, GitPack *pack, int32_t index_descriptor) {
    pack->has_id_filter = false;
    uint64_t id_size = repository->object_id_size;
    uint64_t ids_offset = GIT_INDEX_HEADER_SIZE + GIT_INDEX_FAN_OUT_SIZE;
    // Each object has its id, a checksum and an offset, and may have an offset of 64 bits besides.
    uint64_t index_size_limit = ids_offset + (uint64_t)pack->object_count * (id_size + 16) + 2 * id_size;
    if (pack->object_count > GIT_PACK_ID_FILTER_OBJECT_LIMIT || pack->index_size > index_size_limit) return;
    if (pack->id_filter == nullptr) pack->id_filter = arena_allocate(&repository->arena, GIT_PACK_ID_FILTER_SIZE, 1);
    if (pack->id_filter == nullptr) return;

    Arena *scratch = &repository->scratch;
    uint64_t scratch_mark = scratch->used_size;
    uint8_t *bytes = arena_allocate(scratch, pack->index_size, 1);
    uint64_t read_size = 0;
    uint8_t digest[GIT_SHA256_SIZE] = {};
    if (bytes != nullptr && git_file_read_at(index_descriptor, 0, bytes, pack->index_size, &read_size) == GitResult::Ok &&
        read_size == pack->index_size) {
        if (id_size == GIT_SHA1_SIZE) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            CC_SHA1(bytes, (CC_LONG)(pack->index_size - id_size), digest);
#pragma clang diagnostic pop
        } else {
            CC_SHA256(bytes, (CC_LONG)(pack->index_size - id_size), digest);
        }
        if (memcmp(digest, bytes + pack->index_size - id_size, id_size) == 0) {
            memset(pack->id_filter, 0, GIT_PACK_ID_FILTER_SIZE);
            for (uint64_t object_index = 0; object_index < pack->object_count; object_index += 1) {
                const uint8_t *id_bytes = bytes + ids_offset + object_index * id_size;
                uint32_t prefix = ((uint32_t)id_bytes[0] << 8) | id_bytes[1];
                pack->id_filter[prefix >> 3] |= (uint8_t)(1u << (prefix & 7));
            }
            pack->has_id_filter = true;
        }
    }
    arena_rewind(scratch, scratch_mark);
}

// Checks the two files of a pack against each other and against the format, and takes fan_out,
// object_count, the sizes and the id filter from them.
static GitResult git_pack_read_headers(GitRepository *repository, uint32_t pack_index, int32_t index_descriptor,
                                       int32_t pack_descriptor) {
    GitPack *pack = &repository->packs.items[pack_index];
    uint64_t id_size = repository->object_id_size;
    GitFileStatus index_status;
    GitFileStatus pack_status;
    GitResult result = git_file_read_descriptor_status(index_descriptor, &index_status);
    if (result == GitResult::Ok) result = git_file_read_descriptor_status(pack_descriptor, &pack_status);
    if (result != GitResult::Ok) return result;
    if (!index_status.is_regular_file || !pack_status.is_regular_file) return GitResult::Corrupt;

    uint8_t header[GIT_INDEX_HEADER_SIZE + GIT_INDEX_FAN_OUT_SIZE];
    uint64_t read_size = 0;
    result = git_file_read_at(index_descriptor, 0, header, sizeof(header), &read_size);
    if (result != GitResult::Ok) return result;
    if (read_size != sizeof(header)) return GitResult::Corrupt;
    if (memcmp(header, "\377tOc", 4) != 0) {
        // A version 1 index starts with its fan-out table, whose first count cannot have this value.
        repository->unsupported_reason = string_literal("pack index version 1");
        return GitResult::UnsupportedFormat;
    }
    if (git_big_endian_read_uint32(header + 4) != 2) {
        repository->unsupported_reason = string_literal("pack index of an unknown version");
        return GitResult::UnsupportedFormat;
    }
    uint32_t fan_out[256];
    uint32_t previous_count = 0;
    for (uint32_t first_byte = 0; first_byte < 256; first_byte += 1) {
        fan_out[first_byte] = git_big_endian_read_uint32(header + GIT_INDEX_HEADER_SIZE + first_byte * 4);
        if (fan_out[first_byte] < previous_count) return GitResult::Corrupt;
        previous_count = fan_out[first_byte];
    }
    uint64_t object_count = fan_out[255];
    uint64_t index_size_minimum = sizeof(header) + object_count * (id_size + 8) + 2 * id_size;
    if (index_status.size < index_size_minimum) return GitResult::Corrupt;
    if (pack_status.size < GIT_PACK_HEADER_SIZE + id_size) return GitResult::Corrupt;

    uint8_t pack_header[GIT_PACK_HEADER_SIZE];
    result = git_file_read_at(pack_descriptor, 0, pack_header, sizeof(pack_header), &read_size);
    if (result != GitResult::Ok) return result;
    if (read_size != sizeof(pack_header) || memcmp(pack_header, "PACK", 4) != 0) return GitResult::Corrupt;
    uint32_t pack_version = git_big_endian_read_uint32(pack_header + 4);
    if (pack_version != 2 && pack_version != 3) {
        repository->unsupported_reason = string_literal("pack of an unknown version");
        return GitResult::UnsupportedFormat;
    }
    if (git_big_endian_read_uint32(pack_header + 8) != object_count) return GitResult::Corrupt;

    // The index file ends with the checksum of its pack and its own; the pack ends with its checksum.
    uint8_t index_checksum[GIT_SHA256_SIZE];
    uint8_t pack_checksum[GIT_SHA256_SIZE];
    result = git_file_read_at(index_descriptor, index_status.size - 2 * id_size, index_checksum, id_size, &read_size);
    if (result != GitResult::Ok) return result;
    if (read_size != id_size) return GitResult::Corrupt;
    result = git_file_read_at(pack_descriptor, pack_status.size - id_size, pack_checksum, id_size, &read_size);
    if (result != GitResult::Ok) return result;
    if (read_size != id_size || memcmp(index_checksum, pack_checksum, id_size) != 0) return GitResult::Corrupt;

    bool is_changed =
        pack->has_read_fan_out && (pack->index_size != index_status.size || pack->pack_size != pack_status.size ||
                                   memcmp(pack->fan_out, fan_out, sizeof(fan_out)) != 0);
    // Offsets of the files that were open before say nothing about these.
    if (is_changed) git_delta_cache_drop_pack(repository, pack_index);
    // A pack that is closed for another and opened again finds its index file as it left it.
    bool has_filter_of_file =
        pack->has_id_filter && !is_changed && pack->index_modified_nanoseconds == index_status.modified_nanoseconds;
    memcpy(pack->fan_out, fan_out, sizeof(fan_out));
    pack->object_count = (uint32_t)object_count;
    pack->index_size = index_status.size;
    pack->index_modified_nanoseconds = index_status.modified_nanoseconds;
    pack->pack_size = pack_status.size;
    pack->has_read_fan_out = true;
    if (!has_filter_of_file) git_pack_read_id_filter(repository, pack, index_descriptor);
    return GitResult::Ok;
}

GitResult git_pack_open(GitRepository *repository, uint32_t pack_index) {
    GitPack *pack = &repository->packs.items[pack_index];
    ASSERT(pack_index < repository->packs.count && pack->is_in_use);
    if (pack->index_descriptor >= 0) return GitResult::Ok;
    if (repository->open_pack_count >= GIT_OPEN_PACK_LIMIT) git_pack_close_least_recently_used(repository);

    GitPathBuffer path;
    int32_t index_descriptor;
    int32_t pack_descriptor;
    git_pack_set_path(repository, pack, string_literal(".idx"), &path);
    GitResult result = git_file_open(&path, &index_descriptor);
    if (result != GitResult::Ok) return result;
    git_pack_set_path(repository, pack, string_literal(".pack"), &path);
    result = git_file_open(&path, &pack_descriptor);
    if (result == GitResult::Ok) {
        result = git_pack_read_headers(repository, pack_index, index_descriptor, pack_descriptor);
        if (result != GitResult::Ok) git_file_close(pack_descriptor);
    }
    if (result != GitResult::Ok) {
        git_file_close(index_descriptor);
        return result;
    }
    pack->index_descriptor = index_descriptor;
    pack->pack_descriptor = pack_descriptor;
    repository->open_pack_count += 1;
    return GitResult::Ok;
}

static uint64_t git_index_id_read_key(const uint8_t *id_bytes) {
    return git_big_endian_read_uint64(id_bytes + 1);
}

// The pack offset of an object by a search in the sorted ids of an open pack's index file. Ids are
// hashes and spread evenly, so the place of an id among those that share its first byte is known
// to within a block almost always; when it is not, the search goes on by halves.
static GitResult git_pack_find_object(GitRepository *repository, const GitPack *pack, GitObjectId id,
                                      uint64_t *pack_offset) {
    uint64_t id_size = repository->object_id_size;
    uint64_t low = id.bytes[0] == 0 ? 0 : pack->fan_out[id.bytes[0] - 1];
    uint64_t high = pack->fan_out[id.bytes[0]];
    uint64_t ids_offset = GIT_INDEX_HEADER_SIZE + GIT_INDEX_FAN_OUT_SIZE;
    uint64_t block_entry_count = GIT_INDEX_BLOCK_SIZE / id_size;
    uint64_t key = git_index_id_read_key(id.bytes);
    uint64_t low_key = 0;
    uint64_t high_key = UINT64_MAX;
    uint32_t probe_count = 0;
    uint64_t found_index = INVALID_OFFSET;
    uint8_t block[GIT_INDEX_BLOCK_SIZE];
    while (low < high && found_index == INVALID_OFFSET) {
        uint64_t count = high - low;
        uint64_t read_count = minimum(count, block_entry_count);
        uint64_t start = low;
        if (count > block_entry_count) {
            uint64_t center = low + count / 2;
            if (probe_count < GIT_INDEX_INTERPOLATION_LIMIT && key >= low_key && key <= high_key && high_key > low_key) {
                center = low + (uint64_t)(((__uint128_t)(key - low_key) * (count - 1)) / (high_key - low_key));
            }
            start = center - minimum(center - low, block_entry_count / 2);
            if (start > high - read_count) start = high - read_count;
        }
        probe_count += 1;
        uint64_t read_size = 0;
        GitResult result =
            git_file_read_at(pack->index_descriptor, ids_offset + start * id_size, block, read_count * id_size, &read_size);
        if (result != GitResult::Ok) return result;
        if (read_size != read_count * id_size) return GitResult::Corrupt;

        const uint8_t *first_id = block;
        const uint8_t *last_id = block + (read_count - 1) * id_size;
        if (memcmp(id.bytes, first_id, id_size) < 0) {
            high = start;
            high_key = git_index_id_read_key(first_id);
            continue;
        }
        if (memcmp(id.bytes, last_id, id_size) > 0) {
            low = start + read_count;
            low_key = git_index_id_read_key(last_id);
            continue;
        }
        uint64_t block_low = 0;
        uint64_t block_high = read_count;
        while (block_low < block_high) {
            uint64_t middle = block_low + (block_high - block_low) / 2;
            int32_t order = memcmp(id.bytes, block + middle * id_size, id_size);
            if (order == 0) {
                found_index = start + middle;
                break;
            }
            if (order < 0) {
                block_high = middle;
            } else {
                block_low = middle + 1;
            }
        }
        if (found_index == INVALID_OFFSET) return GitResult::NotFound;
    }
    if (found_index == INVALID_OFFSET) return GitResult::NotFound;

    uint64_t object_count = pack->object_count;
    uint64_t offsets_offset = ids_offset + object_count * (id_size + 4);
    uint64_t large_offsets_offset = offsets_offset + object_count * 4;
    uint64_t large_offset_count = (pack->index_size - large_offsets_offset - 2 * id_size) / 8;
    uint8_t bytes[8];
    uint64_t read_size = 0;
    GitResult result = git_file_read_at(pack->index_descriptor, offsets_offset + found_index * 4, bytes, 4, &read_size);
    if (result != GitResult::Ok) return result;
    if (read_size != 4) return GitResult::Corrupt;
    uint64_t offset = git_big_endian_read_uint32(bytes);
    if ((offset & 0x80000000u) != 0) {
        uint64_t large_offset_index = offset & 0x7fffffffu;
        if (large_offset_index >= large_offset_count) return GitResult::Corrupt;
        result =
            git_file_read_at(pack->index_descriptor, large_offsets_offset + large_offset_index * 8, bytes, 8, &read_size);
        if (result != GitResult::Ok) return result;
        if (read_size != 8) return GitResult::Corrupt;
        offset = git_big_endian_read_uint64(bytes);
    }
    if (offset < GIT_PACK_HEADER_SIZE || offset >= git_pack_data_end_offset(repository, pack)) return GitResult::Corrupt;
    *pack_offset = offset;
    return GitResult::Ok;
}

static bool git_pack_may_hold_object(const GitPack *pack, GitObjectId id) {
    if (!pack->has_read_fan_out) return true;
    uint32_t low = id.bytes[0] == 0 ? 0 : pack->fan_out[id.bytes[0] - 1];
    if (pack->fan_out[id.bytes[0]] <= low) return false;
    if (!pack->has_id_filter) return true;
    uint32_t prefix = ((uint32_t)id.bytes[0] << 8) | id.bytes[1];
    return ((pack->id_filter[prefix >> 3] >> (prefix & 7)) & 1) != 0;
}

static GitResult git_object_open_loose(GitRepository *repository, GitObjectId id, GitObjectLocation *location) {
    uint8_t digits[2 * GIT_SHA256_SIZE];
    uint64_t digit_count = 2 * (uint64_t)repository->object_id_size;
    git_object_id_format(id, repository->object_id_size, digits);
    GitResult trouble = GitResult::ObjectMissing;
    for (uint32_t directory_index = 0; directory_index < repository->object_directory_count; directory_index += 1) {
        GitPathBuffer path;
        git_path_buffer_set(&path, repository->object_directory_paths[directory_index]);
        git_path_buffer_append_component(&path, String{digits, 2});
        git_path_buffer_append_component(&path, String{digits + 2, digit_count - 2});
        int32_t descriptor;
        GitResult result = git_file_open(&path, &descriptor);
        if (result == GitResult::NotFound) continue;
        GitFileStatus status = {};
        if (result == GitResult::Ok) {
            result = git_file_read_descriptor_status(descriptor, &status);
            if (result == GitResult::Ok && !status.is_regular_file) result = GitResult::Corrupt;
            if (result != GitResult::Ok) git_file_close(descriptor);
        }
        if (result != GitResult::Ok) {
            git_result_keep_worst(&trouble, result);
            continue;
        }
        location->is_loose = true;
        location->loose_descriptor = descriptor;
        location->loose_file_size = status.size;
        return GitResult::Ok;
    }
    return trouble;
}

static GitResult git_object_find(GitRepository *repository, GitObjectId id, GitObjectLocation *location) {
    *location = {};
    location->loose_descriptor = -1;
    Arena *scratch = &repository->scratch;
    uint64_t scratch_mark = scratch->used_size;

    uint64_t candidate_count = 0;
    for (uint64_t pack_index = 0; pack_index < repository->packs.count; pack_index += 1) {
        const GitPack *pack = &repository->packs.items[pack_index];
        if (pack->is_in_use && git_pack_may_hold_object(pack, id)) candidate_count += 1;
    }
    uint64_t stack_keys[GIT_PACK_ORDER_STACK_LIMIT];
    uint32_t stack_pack_indices[GIT_PACK_ORDER_STACK_LIMIT];
    uint64_t *keys = stack_keys;
    uint32_t *pack_indices = stack_pack_indices;
    if (candidate_count > GIT_PACK_ORDER_STACK_LIMIT) {
        keys = arena_allocate_array<uint64_t>(scratch, candidate_count);
        pack_indices = arena_allocate_array<uint32_t>(scratch, candidate_count);
        // sort_pairs_by_key takes 12 bytes per pair more and stops the process when it cannot have them.
        if (keys == nullptr || pack_indices == nullptr ||
            scratch->reserved_size - scratch->used_size < candidate_count * 12 + 64) {
            arena_rewind(scratch, scratch_mark);
            return GitResult::LimitExceeded;
        }
    }
    // Ascending by the complement of last_used: the pack hit last comes first.
    uint64_t filled_count = 0;
    for (uint64_t pack_index = 0; pack_index < repository->packs.count; pack_index += 1) {
        const GitPack *pack = &repository->packs.items[pack_index];
        if (!pack->is_in_use || !git_pack_may_hold_object(pack, id)) continue;
        uint64_t key = ~pack->last_used;
        uint64_t position = filled_count;
        if (candidate_count <= GIT_PACK_ORDER_STACK_LIMIT) {
            while (position > 0 && keys[position - 1] > key) {
                keys[position] = keys[position - 1];
                pack_indices[position] = pack_indices[position - 1];
                position -= 1;
            }
        }
        keys[position] = key;
        pack_indices[position] = (uint32_t)pack_index;
        filled_count += 1;
    }
    if (candidate_count > GIT_PACK_ORDER_STACK_LIMIT) sort_pairs_by_key(keys, pack_indices, candidate_count, scratch);

    GitResult trouble = GitResult::ObjectMissing;
    for (uint64_t candidate_index = 0; candidate_index < candidate_count; candidate_index += 1) {
        uint32_t pack_index = pack_indices[candidate_index];
        GitResult result = git_pack_open(repository, pack_index);
        // NotFound: the pack was deleted after it was listed, so the object is looked for elsewhere.
        if (result == GitResult::Ok) {
            GitPack *pack = &repository->packs.items[pack_index];
            uint64_t pack_offset = 0;
            result = git_pack_find_object(repository, pack, id, &pack_offset);
            if (result == GitResult::Ok) {
                repository->pack_use_clock += 1;
                pack->last_used = repository->pack_use_clock;
                location->pack_index = pack_index;
                location->pack_offset = pack_offset;
                arena_rewind(scratch, scratch_mark);
                return GitResult::Ok;
            }
        }
        if (result != GitResult::NotFound) git_result_keep_worst(&trouble, result);
    }
    arena_rewind(scratch, scratch_mark);

    GitResult loose_result = git_object_open_loose(repository, id, location);
    if (loose_result == GitResult::Ok) return GitResult::Ok;
    git_result_keep_worst(&trouble, loose_result);
    return trouble;
}

GitResult git_object_locate(GitRepository *repository, GitObjectId id, GitObjectLocation *location, bool *has_dropped_pack) {
    GitResult result = git_object_find(repository, id, location);
    if (result == GitResult::Ok || result == GitResult::LimitExceeded) return result;
    if (!git_pack_directories_have_changed(repository)) return result;
    GitResult list_result = git_packs_list(repository, has_dropped_pack);
    if (list_result != GitResult::Ok) return list_result;
    return git_object_find(repository, id, location);
}
