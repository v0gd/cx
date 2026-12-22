#include "base/string.h"
#include "git/git_file.h"
#include "git/git_list.h"
#include "git/git_object_reader.h"
#include "git/git_objects.h"

// The walk is the one git does (commit-reach.c, paint_down_to_common): commits are taken from a
// queue, latest committer time first, and hand the sides they are reachable from down to their
// parents. A commit reachable from both sides is a common ancestor, and everything below it is
// stale: it cannot be a best one. The walk ends when only stale commits are queued.

constexpr uint8_t GIT_MERGE_FLAG_FIRST = 1;    // reachable from the first commit
constexpr uint8_t GIT_MERGE_FLAG_SECOND = 2;   // reachable from one of the second commits
constexpr uint8_t GIT_MERGE_FLAG_STALE = 4;    // an ancestor of a common ancestor
constexpr uint8_t GIT_MERGE_FLAG_RESULT = 8;   // was found to be a common ancestor
constexpr uint64_t GIT_SHALLOW_FILE_SIZE_LIMIT = 64ull << 20;
constexpr uint64_t GIT_MERGE_SLOT_COUNT_MINIMUM = 1024;
// A paint takes a commit from the queue at most three times, once per flag it can gain, and a
// history with two best common ancestors is painted twice. Histories with more of them are rare.
constexpr uint64_t GIT_MERGE_BASE_STEP_FACTOR = 16;

struct GitMergeNode {
    GitObjectId id;
    int64_t committer_time_seconds;
    uint64_t first_parent_position;   // in GitMergeWalk.parent_node_indices
    uint32_t parent_count;
    uint32_t paint_number;            // `flags` belong to the paint with this number, and are none in a later one
    uint8_t flags;
    bool is_read;
    bool is_absent;                   // the repository does not hold the commit
    bool is_shallow;                  // named in the shallow file: its parents were cut off
    bool is_queued;
};

struct GitMergeWalk {
    GitObjectReader *reader;
    Arena *scratch;
    GitList<GitMergeNode> nodes;
    GitList<uint32_t> parent_node_indices;
    // Open addressing from object id to node index + 1. A commit names its parents freely, so ids
    // cost nothing to choose: every byte of an id is hashed, with a seed, to keep chosen ids from
    // turning every lookup into a long probe.
    uint32_t *slots;
    uint64_t slot_count;
    uint64_t slot_seed;
    GitList<uint32_t> queue;          // a binary heap of node indices: the latest committer time is on top
    uint64_t queued_fresh_count;      // queued commits that are not stale
    GitList<uint32_t> result_node_indices;
    uint32_t paint_number;
    uint64_t read_commit_count;
    uint64_t read_commit_limit;
    uint64_t step_count;
    uint64_t step_limit;
    bool has_met_boundary;
};

static uint64_t git_merge_walk_home_slot(const GitMergeWalk *walk, GitObjectId id) {
    uint64_t hash = walk->slot_seed;
    for (uint64_t offset = 0; offset < sizeof(id.bytes); offset += sizeof(uint64_t)) {
        uint64_t word;
        memcpy(&word, id.bytes + offset, sizeof(word));
        hash = hash_uint64(hash ^ word);
    }
    return hash & (walk->slot_count - 1);
}

static void git_merge_walk_insert_slot(GitMergeWalk *walk, uint32_t node_index) {
    uint64_t slot = git_merge_walk_home_slot(walk, walk->nodes.items[node_index].id);
    while (walk->slots[slot] != 0) slot = (slot + 1) & (walk->slot_count - 1);
    walk->slots[slot] = node_index + 1;
}

// The node of a commit, made when there is none yet. INVALID_INDEX when scratch is full.
static uint32_t git_merge_walk_find_node(GitMergeWalk *walk, GitObjectId id) {
    if (walk->slot_count > 0) {
        uint64_t slot = git_merge_walk_home_slot(walk, id);
        while (walk->slots[slot] != 0) {
            uint32_t node_index = walk->slots[slot] - 1;
            if (git_object_id_equals(walk->nodes.items[node_index].id, id)) return node_index;
            slot = (slot + 1) & (walk->slot_count - 1);
        }
    }
    if (walk->nodes.count >= INVALID_INDEX - 1) return INVALID_INDEX;
    if ((walk->nodes.count + 1) * 2 > walk->slot_count) {
        uint64_t slot_count = maximum(walk->slot_count * 2, GIT_MERGE_SLOT_COUNT_MINIMUM);
        uint32_t *slots = arena_allocate_array<uint32_t>(walk->scratch, slot_count);
        if (slots == nullptr) return INVALID_INDEX;
        walk->slots = slots;
        walk->slot_count = slot_count;
        for (uint64_t node_index = 0; node_index < walk->nodes.count; node_index += 1) {
            git_merge_walk_insert_slot(walk, (uint32_t)node_index);
        }
    }
    GitMergeNode *node = git_list_append(&walk->nodes, walk->scratch);
    if (node == nullptr) return INVALID_INDEX;
    node->id = id;
    uint32_t node_index = (uint32_t)(walk->nodes.count - 1);
    git_merge_walk_insert_slot(walk, node_index);
    return node_index;
}

// Reads the commit of a node: its committer time and its parents, for which nodes are made.
// ObjectMissing marks the node absent. LimitExceeded when this would be one commit too many.
static GitResult git_merge_walk_read_node(GitMergeWalk *walk, uint32_t node_index) {
    Arena *scratch = walk->scratch;
    GitRepository *repository = walk->reader->repository;
    if (walk->nodes.items[node_index].is_read) return GitResult::Ok;
    if (walk->nodes.items[node_index].is_absent) return GitResult::ObjectMissing;
    if (walk->read_commit_count >= walk->read_commit_limit) return GitResult::LimitExceeded;
    walk->read_commit_count += 1;

    uint64_t scratch_mark = scratch->used_size;
    String content;
    GitResult result = git_object_reader_read_kind(walk->reader, walk->nodes.items[node_index].id, GitObjectKind::Commit,
                                                   GIT_COMMIT_SIZE_LIMIT, scratch, &content);
    if (result == GitResult::ObjectMissing) walk->nodes.items[node_index].is_absent = true;
    if (result != GitResult::Ok) return result;
    uint64_t content_end_mark = scratch->used_size;
    GitCommitText text;
    if (!git_commit_text_parse(content, repository->object_id_size, &text)) {
        arena_rewind(scratch, scratch_mark);
        return GitResult::Corrupt;
    }
    uint64_t first_parent_position = walk->parent_node_indices.count;
    uint32_t parent_count = walk->nodes.items[node_index].is_shallow ? 0 : text.parent_count;
    result = GitResult::Ok;
    for (uint32_t parent_index = 0; parent_index < parent_count && result == GitResult::Ok; parent_index += 1) {
        GitObjectId parent_id = git_commit_text_parent_id(content, repository->object_id_size, &text, parent_index);
        uint32_t parent_node_index = git_merge_walk_find_node(walk, parent_id);
        uint32_t *position =
            parent_node_index == INVALID_INDEX ? nullptr : git_list_append(&walk->parent_node_indices, scratch);
        if (position == nullptr) {
            result = GitResult::LimitExceeded;
        } else {
            *position = parent_node_index;
        }
    }
    // The commit's text lies on top of scratch and goes, unless a table grew while it was read and
    // now lies above it: then the text stays behind, which happens once per doubling of a table.
    if (scratch->used_size == content_end_mark) arena_rewind(scratch, scratch_mark);
    if (result != GitResult::Ok) return result;
    GitMergeNode *node = &walk->nodes.items[node_index];
    node->committer_time_seconds = text.committer_time_seconds;
    node->first_parent_position = first_parent_position;
    node->parent_count = parent_count;
    node->is_read = true;
    return GitResult::Ok;
}

static bool git_merge_walk_is_before(const GitMergeWalk *walk, uint32_t a_node_index, uint32_t b_node_index) {
    int64_t a_time = walk->nodes.items[a_node_index].committer_time_seconds;
    int64_t b_time = walk->nodes.items[b_node_index].committer_time_seconds;
    if (a_time != b_time) return a_time > b_time;
    return a_node_index < b_node_index;
}

static bool git_merge_walk_push(GitMergeWalk *walk, uint32_t node_index) {
    uint32_t *item = git_list_append(&walk->queue, walk->scratch);
    if (item == nullptr) return false;
    uint32_t *heap = walk->queue.items;
    uint64_t position = walk->queue.count - 1;
    while (position > 0) {
        uint64_t parent_position = (position - 1) / 2;
        if (!git_merge_walk_is_before(walk, node_index, heap[parent_position])) break;
        heap[position] = heap[parent_position];
        position = parent_position;
    }
    heap[position] = node_index;
    return true;
}

static uint32_t git_merge_walk_pop(GitMergeWalk *walk) {
    uint32_t *heap = walk->queue.items;
    uint32_t top_node_index = heap[0];
    walk->queue.count -= 1;
    uint64_t count = walk->queue.count;
    if (count == 0) return top_node_index;
    uint32_t moved_node_index = heap[count];
    uint64_t position = 0;
    for (;;) {
        uint64_t child_position = position * 2 + 1;
        if (child_position >= count) break;
        if (child_position + 1 < count && git_merge_walk_is_before(walk, heap[child_position + 1], heap[child_position])) {
            child_position += 1;
        }
        if (!git_merge_walk_is_before(walk, heap[child_position], moved_node_index)) break;
        heap[position] = heap[child_position];
        position = child_position;
    }
    heap[position] = moved_node_index;
    return top_node_index;
}

static uint8_t git_merge_walk_flags(const GitMergeWalk *walk, uint32_t node_index) {
    const GitMergeNode *node = &walk->nodes.items[node_index];
    return node->paint_number == walk->paint_number ? node->flags : 0;
}

// Adds `flags` to a commit that was read and queues it, unless it is queued already.
static bool git_merge_walk_paint_node(GitMergeWalk *walk, uint32_t node_index, uint8_t flags) {
    uint8_t flags_before = git_merge_walk_flags(walk, node_index);
    GitMergeNode *node = &walk->nodes.items[node_index];
    if (node->paint_number != walk->paint_number) node->is_queued = false;
    node->paint_number = walk->paint_number;
    node->flags = flags_before | flags;
    bool was_stale = (flags_before & GIT_MERGE_FLAG_STALE) != 0;
    bool is_stale = (node->flags & GIT_MERGE_FLAG_STALE) != 0;
    if (node->is_queued) {
        if (!was_stale && is_stale) walk->queued_fresh_count -= 1;
        return true;
    }
    if (!git_merge_walk_push(walk, node_index)) return false;
    walk->nodes.items[node_index].is_queued = true;
    if (!is_stale) walk->queued_fresh_count += 1;
    return true;
}

// One paint: from `first_node_index` on one side and `second_node_indices` on the other, all read.
// Afterwards result_node_indices holds the common ancestors that were found; those among them that
// are not stale include every best common ancestor.
static GitResult git_merge_walk_paint(GitMergeWalk *walk, uint32_t first_node_index, const uint32_t *second_node_indices,
                                      uint64_t second_count) {
    walk->paint_number += 1;
    walk->queue.count = 0;
    walk->queued_fresh_count = 0;
    walk->result_node_indices.count = 0;
    if (!git_merge_walk_paint_node(walk, first_node_index, GIT_MERGE_FLAG_FIRST)) return GitResult::LimitExceeded;
    for (uint64_t second_index = 0; second_index < second_count; second_index += 1) {
        if (!git_merge_walk_paint_node(walk, second_node_indices[second_index], GIT_MERGE_FLAG_SECOND))
            return GitResult::LimitExceeded;
    }

    while (walk->queued_fresh_count > 0) {
        if (job_control_is_cancel_requested(walk->reader->control)) return GitResult::Cancelled;
        if (walk->step_count >= walk->step_limit) return GitResult::LimitExceeded;
        walk->step_count += 1;
        uint32_t node_index = git_merge_walk_pop(walk);
        walk->nodes.items[node_index].is_queued = false;
        uint8_t flags =
            git_merge_walk_flags(walk, node_index) & (GIT_MERGE_FLAG_FIRST | GIT_MERGE_FLAG_SECOND | GIT_MERGE_FLAG_STALE);
        if ((flags & GIT_MERGE_FLAG_STALE) == 0) walk->queued_fresh_count -= 1;
        if (flags == (GIT_MERGE_FLAG_FIRST | GIT_MERGE_FLAG_SECOND)) {
            if ((walk->nodes.items[node_index].flags & GIT_MERGE_FLAG_RESULT) == 0) {
                walk->nodes.items[node_index].flags |= GIT_MERGE_FLAG_RESULT;
                uint32_t *result_node_index = git_list_append(&walk->result_node_indices, walk->scratch);
                if (result_node_index == nullptr) return GitResult::LimitExceeded;
                *result_node_index = node_index;
            }
            flags |= GIT_MERGE_FLAG_STALE;
        }
        if (walk->nodes.items[node_index].is_shallow) walk->has_met_boundary = true;
        uint64_t first_parent_position = walk->nodes.items[node_index].first_parent_position;
        uint32_t parent_count = walk->nodes.items[node_index].parent_count;
        for (uint32_t parent_index = 0; parent_index < parent_count; parent_index += 1) {
            uint32_t parent_node_index = walk->parent_node_indices.items[first_parent_position + parent_index];
            if ((git_merge_walk_flags(walk, parent_node_index) & flags) == flags) continue;
            // Looking for a parent the repository does not hold reads no object, so no read checks.
            if (job_control_is_cancel_requested(walk->reader->control)) return GitResult::Cancelled;
            GitResult result = git_merge_walk_read_node(walk, parent_node_index);
            if (result == GitResult::ObjectMissing) {
                walk->has_met_boundary = true;
                continue;
            }
            if (result != GitResult::Ok) return result;
            if (!git_merge_walk_paint_node(walk, parent_node_index, flags)) return GitResult::LimitExceeded;
        }
    }
    return GitResult::Ok;
}

// Marks the commits named in the shallow file, one object id per line.
static GitResult git_merge_walk_read_shallow_file(GitMergeWalk *walk) {
    GitRepository *repository = walk->reader->repository;
    GitPathBuffer path;
    git_path_buffer_set(&path, repository->common_directory_path);
    git_path_buffer_append(&path, string_literal("/shallow"));
    uint64_t scratch_mark = walk->scratch->used_size;
    String content;
    GitResult result = git_file_read_all(&path, GIT_SHALLOW_FILE_SIZE_LIMIT, walk->scratch, &content, nullptr);
    if (result == GitResult::NotFound) return GitResult::Ok;
    if (result == GitResult::ArenaFull) return GitResult::LimitExceeded;
    if (result != GitResult::Ok) return result;
    uint64_t content_end_mark = walk->scratch->used_size;
    uint64_t digit_count = 2 * (uint64_t)repository->object_id_size;
    uint64_t offset = 0;
    while (offset < content.size && result == GitResult::Ok) {
        uint64_t line_end_offset = string_find_byte(content, '\n', offset);
        if (line_end_offset == INVALID_OFFSET) line_end_offset = content.size;
        String line = string_trim(string_slice(content, offset, line_end_offset));
        offset = line_end_offset + 1;
        if (line.size == 0) continue;
        GitObjectId id;
        if (line.size != digit_count || !git_object_id_parse(line, repository->object_id_size, &id)) {
            result = GitResult::Corrupt;
            break;
        }
        uint32_t node_index = git_merge_walk_find_node(walk, id);
        if (node_index == INVALID_INDEX) {
            result = GitResult::LimitExceeded;
        } else {
            walk->nodes.items[node_index].is_shallow = true;
        }
    }
    if (walk->scratch->used_size == content_end_mark) arena_rewind(walk->scratch, scratch_mark);
    return result;
}

static GitResult git_merge_walk_find_base(GitMergeWalk *walk, GitObjectId first_commit_id, GitObjectId second_commit_id,
                                          GitObjectId *merge_base_id) {
    Arena *scratch = walk->scratch;
    GitResult result = git_merge_walk_read_shallow_file(walk);
    if (result != GitResult::Ok) return result;
    uint32_t first_node_index = git_merge_walk_find_node(walk, first_commit_id);
    uint32_t second_node_index = git_merge_walk_find_node(walk, second_commit_id);
    if (first_node_index == INVALID_INDEX || second_node_index == INVALID_INDEX) return GitResult::LimitExceeded;
    result = git_merge_walk_read_node(walk, first_node_index);
    if (result == GitResult::Ok) result = git_merge_walk_read_node(walk, second_node_index);
    if (result != GitResult::Ok) return result;
    if (first_node_index == second_node_index) {
        *merge_base_id = first_commit_id;
        return GitResult::Ok;
    }

    result = git_merge_walk_paint(walk, first_node_index, &second_node_index, 1);
    if (result != GitResult::Ok) return result;
    uint64_t candidate_count = 0;
    for (uint64_t result_index = 0; result_index < walk->result_node_indices.count; result_index += 1) {
        if ((git_merge_walk_flags(walk, walk->result_node_indices.items[result_index]) & GIT_MERGE_FLAG_STALE) == 0) {
            candidate_count += 1;
        }
    }
    if (candidate_count == 0) return walk->has_met_boundary ? GitResult::ObjectMissing : GitResult::NotFound;

    // Committer times need not follow the order of history, so a candidate may still be an ancestor
    // of another one. Each is painted against those after it: a commit that the other side reaches
    // is not a best common ancestor. This is what git does (remove_redundant_no_gen).
    uint32_t *candidates = arena_allocate_array<uint32_t>(scratch, candidate_count);
    uint32_t *others = arena_allocate_array<uint32_t>(scratch, candidate_count);
    uint8_t *is_redundant = arena_allocate(scratch, candidate_count, 1);
    if (candidates == nullptr || others == nullptr || is_redundant == nullptr) return GitResult::LimitExceeded;
    candidate_count = 0;
    for (uint64_t result_index = 0; result_index < walk->result_node_indices.count; result_index += 1) {
        uint32_t node_index = walk->result_node_indices.items[result_index];
        if ((git_merge_walk_flags(walk, node_index) & GIT_MERGE_FLAG_STALE) != 0) continue;
        candidates[candidate_count] = node_index;
        candidate_count += 1;
    }
    for (uint64_t candidate_index = 0; candidate_index + 1 < candidate_count; candidate_index += 1) {
        if (is_redundant[candidate_index]) continue;
        uint64_t other_count = 0;
        for (uint64_t other_index = candidate_index + 1; other_index < candidate_count; other_index += 1) {
            if (is_redundant[other_index]) continue;
            others[other_count] = candidates[other_index];
            other_count += 1;
        }
        if (other_count == 0) break;
        result = git_merge_walk_paint(walk, candidates[candidate_index], others, other_count);
        if (result != GitResult::Ok) return result;
        if ((git_merge_walk_flags(walk, candidates[candidate_index]) & GIT_MERGE_FLAG_SECOND) != 0)
            is_redundant[candidate_index] = 1;
        for (uint64_t other_index = candidate_index + 1; other_index < candidate_count; other_index += 1) {
            if ((git_merge_walk_flags(walk, candidates[other_index]) & GIT_MERGE_FLAG_FIRST) != 0)
                is_redundant[other_index] = 1;
        }
    }

    uint32_t best_node_index = INVALID_INDEX;
    for (uint64_t candidate_index = 0; candidate_index < candidate_count; candidate_index += 1) {
        if (is_redundant[candidate_index]) continue;
        const GitMergeNode *candidate = &walk->nodes.items[candidates[candidate_index]];
        const GitMergeNode *best = best_node_index == INVALID_INDEX ? nullptr : &walk->nodes.items[best_node_index];
        bool is_better = best == nullptr || candidate->committer_time_seconds > best->committer_time_seconds ||
                         (candidate->committer_time_seconds == best->committer_time_seconds &&
                          memcmp(candidate->id.bytes, best->id.bytes, sizeof(candidate->id.bytes)) < 0);
        if (is_better) best_node_index = candidates[candidate_index];
    }
    ASSERT(best_node_index != INVALID_INDEX);
    *merge_base_id = walk->nodes.items[best_node_index].id;
    return GitResult::Ok;
}

GitResult git_merge_base(GitRepository *repository, GitObjectId first_commit_id, GitObjectId second_commit_id,
                         uint32_t commit_limit, GitObjectId *merge_base_id, JobControl *control) {
    Arena *scratch = &repository->scratch;
    *merge_base_id = {};
    uint64_t scratch_mark = scratch->used_size;
    GitObjectReader reader;
    git_object_reader_create(&reader, repository, control);
    GitMergeWalk walk = {};
    walk.reader = &reader;
    walk.scratch = scratch;
    walk.slot_seed = hash_uint64(time_now_nanoseconds());
    walk.read_commit_limit = commit_limit;
    walk.step_limit = GIT_MERGE_BASE_STEP_FACTOR * ((uint64_t)commit_limit + 1);
    GitResult result = git_merge_walk_find_base(&walk, first_commit_id, second_commit_id, merge_base_id);
    git_object_reader_note_scratch_use(&reader);
    arena_rewind(scratch, scratch_mark);
    git_object_reader_destroy(&reader);
    return result;
}
