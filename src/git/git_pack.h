#pragma once

#include "base/base.h"
#include "base/memory.h"
#include "git/git_repository.h"

// Where the objects of a repository are: the packs of its object directories, their index files and
// the loose object files; private to src/git. What the objects hold is read by git/git_objects.cpp.

constexpr uint32_t GIT_PACK_HEADER_SIZE = 12;

// Lists the pack directory of every object directory again and brings `packs` in line with what is
// there: new packs get a slot, and packs whose index file is gone lose theirs. A pack that stays is
// closed and loses its delta cache entries, because another file may have its name by now.
// `*has_dropped_pack` is set (never cleared) when a slot was freed or an open pack was closed: what
// the caller holds of a pack is stale then. LimitExceeded beyond GIT_PACK_LIMIT packs or when the
// repository arena cannot hold a name. O((directory entries + packs) * log(packs)), one directory
// open at a time.
GitResult git_packs_list(GitRepository *repository, bool *has_dropped_pack);
// Closes every pack, forgets what was read of its index file and empties the delta cache: what is
// read next comes from the files that are there then. Pointers into the delta cache are stale afterwards.
void git_packs_close(GitRepository *repository);

// Makes sure that both descriptors of a pack are open, closing the pack used longest ago when
// GIT_OPEN_PACK_LIMIT are open already, and that fan_out, object_count and the sizes are those of
// the files now open. NotFound when a file of the pack is gone; Corrupt, UnsupportedFormat (with
// unsupported_reason) or SystemError when the files cannot be used. A constant number of system calls.
GitResult git_pack_open(GitRepository *repository, uint32_t pack_index);
// The pack offset one past the last byte of object data: where the trailing checksum starts.
uint64_t git_pack_data_end_offset(const GitRepository *repository, const GitPack *pack);

struct GitObjectLocation {
    bool is_loose;
    int32_t loose_descriptor;   // open; the caller closes it
    uint64_t loose_file_size;
    uint32_t pack_index;
    uint64_t pack_offset;       // of the entry; at least GIT_PACK_HEADER_SIZE and before the trailing checksum
};

// Finds an object: in the packs in the order of their last hit, then loose in every object
// directory. When it is nowhere and a pack directory changed since it was listed, the directories
// are listed again (see git_packs_list for `has_dropped_pack`) and the search is repeated once.
// ObjectMissing when the object is nowhere; Corrupt, UnsupportedFormat or SystemError instead when
// a pack or file that might hold it could not be used. At most one block read per pack whose index
// holds ids with the same first byte, plus a few more for the pack that has it; in the worst case,
// which takes an index whose ids are not spread evenly, 3 + log2(objects of the pack) reads per pack.
GitResult git_object_locate(GitRepository *repository, GitObjectId id, GitObjectLocation *location, bool *has_dropped_pack);

// An object is kept only when it is at most this large: one huge base must not empty the cache.
constexpr uint64_t GIT_DELTA_CACHE_CONTENT_SIZE_LIMIT = GIT_DELTA_CACHE_SIZE / 16;

// The entry for the object at `pack_offset` of a pack, or nullptr. O(entries).
const GitDeltaCacheEntry *git_delta_cache_find(const GitRepository *repository, uint32_t pack_index, uint64_t pack_offset);
// Copies `content` into the cache, emptying the cache first when it is full. Pointers into the cache
// obtained earlier are stale afterwards.
void git_delta_cache_insert(GitRepository *repository, uint32_t pack_index, uint64_t pack_offset, GitObjectKind kind,
                            String content);
void git_delta_cache_drop_pack(GitRepository *repository, uint32_t pack_index);
