#include "app/quick_open.h"

constexpr int32_t SCORE_NONE = INT32_MIN / 2;
// The work between two looks at the job control, in bytes compared and sums of the score table.
constexpr uint64_t SEARCH_WORK_PER_LOOK = 1u << 18;
constexpr uint32_t SEARCH_DEPTH_COUNT = 256;

static_assert(QUICK_OPEN_MATCH_LIMIT <= UINT16_MAX && QUICK_OPEN_SCORED_PATH_SIZE_LIMIT <= UINT16_MAX);
static_assert((QUICK_OPEN_SCORE_CONSECUTIVE + QUICK_OPEN_SCORE_BOUNDARY + QUICK_OPEN_SCORE_FILE_NAME) *
                  (int32_t)QUICK_OPEN_PATTERN_SIZE_LIMIT <=
              INT16_MAX);

static bool byte_is_boundary(uint8_t before, uint8_t byte) {
    if (before == '/' || before == '_' || before == '-' || before == '.' || before == ' ') return true;
    return before >= 'a' && before <= 'z' && byte >= 'A' && byte <= 'Z';
}

// What the pattern is placed in: the scored bytes of a path, the pattern in lower case, and for
// each byte of the pattern the first and the last place it can have in a placement of the whole
// pattern. Every placement lies between the two.
struct Placement {
    String text;
    uint32_t pattern_size;
    uint32_t place_count;
    uint8_t pattern[QUICK_OPEN_PATTERN_SIZE_LIMIT];
    uint16_t first_offsets[QUICK_OPEN_PATTERN_SIZE_LIMIT];
    uint16_t last_offsets[QUICK_OPEN_PATTERN_SIZE_LIMIT];
    int8_t points[QUICK_OPEN_SCORED_PATH_SIZE_LIMIT];
};

// False when the pattern cannot be placed.
static bool placement_create(Placement *placement, String pattern, String text) {
    uint32_t pattern_size = (uint32_t)pattern.size;
    placement->text = text;
    placement->pattern_size = pattern_size;
    for (uint32_t index = 0; index < pattern_size; index += 1)
        placement->pattern[index] = ascii_to_lower(pattern.data[index]);
    uint32_t placed_count = 0;
    for (uint64_t offset = 0; offset < text.size && placed_count < pattern_size; offset += 1) {
        if (ascii_to_lower(text.data[offset]) != placement->pattern[placed_count]) continue;
        placement->first_offsets[placed_count] = (uint16_t)offset;
        placed_count += 1;
    }
    if (placed_count < pattern_size) return false;
    uint32_t unplaced_count = pattern_size;
    for (uint64_t offset = text.size; offset > 0 && unplaced_count > 0; offset -= 1) {
        if (ascii_to_lower(text.data[offset - 1]) != placement->pattern[unplaced_count - 1]) continue;
        placement->last_offsets[unplaced_count - 1] = (uint16_t)(offset - 1);
        unplaced_count -= 1;
    }
    placement->place_count = 0;
    for (uint32_t index = 0; index < pattern_size; index += 1) {
        placement->place_count += placement->last_offsets[index] - placement->first_offsets[index] + 1u;
    }
    uint64_t separator = string_find_last_byte(text, '/');
    uint64_t name_offset = separator == INVALID_OFFSET ? 0 : separator + 1;
    uint64_t end_offset = (uint64_t)placement->last_offsets[pattern_size - 1] + 1;
    for (uint64_t offset = placement->first_offsets[0]; offset < end_offset; offset += 1) {
        bool is_boundary = offset == 0 || byte_is_boundary(text.data[offset - 1], text.data[offset]);
        placement->points[offset] = (int8_t)((is_boundary ? QUICK_OPEN_SCORE_BOUNDARY : 0) +
                                             (offset >= name_offset ? QUICK_OPEN_SCORE_FILE_NAME : 0));
    }
    return true;
}

// The best score of a placement, by rows: row i holds, for each offset of the text, the best
// score of the first i + 1 bytes of the pattern with the last of them placed there (`placed`), and
// the best such score up to that offset (`best`). With `table`, every `placed` row is kept in it,
// pattern_size rows of text.size scores, of which only the offsets between the first and the last
// place of the row's byte are written.
static int32_t placement_score(const Placement *placement, int16_t *table) {
    int32_t placed_rows[2][QUICK_OPEN_SCORED_PATH_SIZE_LIMIT];
    int32_t best_rows[2][QUICK_OPEN_SCORED_PATH_SIZE_LIMIT];
    String text = placement->text;
    for (uint32_t index = 0; index < placement->pattern_size; index += 1) {
        int32_t *placed = placed_rows[index % 2];
        int32_t *best = best_rows[index % 2];
        const int32_t *placed_before = placed_rows[(index + 1) % 2];
        const int32_t *best_before = best_rows[(index + 1) % 2];
        uint32_t first_offset = placement->first_offsets[index];
        uint32_t last_offset = placement->last_offsets[index];
        // No byte of the row before is placed behind its last place, and the scores the rows
        // hold there are those of an older row.
        uint32_t last_offset_before = index > 0 ? placement->last_offsets[index - 1] : 0;
        uint8_t pattern_byte = placement->pattern[index];
        int32_t best_score = SCORE_NONE;
        for (uint32_t offset = first_offset; offset <= last_offset; offset += 1) {
            int32_t score = SCORE_NONE;
            if (ascii_to_lower(text.data[offset]) == pattern_byte) {
                score = placement->points[offset];
                if (index > 0) {
                    uint32_t offset_before = offset - 1;
                    int32_t score_before = best_before[minimum(offset_before, last_offset_before)];
                    if (offset_before <= last_offset_before) {
                        score_before = maximum(score_before, placed_before[offset_before] + QUICK_OPEN_SCORE_CONSECUTIVE);
                    }
                    score += score_before;
                }
            }
            placed[offset] = score;
            best_score = maximum(best_score, score);
            best[offset] = best_score;
            if (table != nullptr) table[(uint64_t)index * text.size + offset] = (int16_t)maximum(score, (int32_t)INT16_MIN);
        }
    }
    uint32_t last_index = placement->pattern_size - 1;
    return best_rows[last_index % 2][placement->last_offsets[last_index]];
}

// Reads one placement that has the best score out of the table, from the last byte of the pattern
// to the first: a byte that owes its score to the byte directly in front of it fixes the place of
// that byte; otherwise the byte in front takes the first of its best places.
static void placement_read_offsets(const Placement *placement, const int16_t *table, uint64_t offset_base,
                                   uint32_t *offsets) {
    uint64_t row_size = placement->text.size;
    uint32_t offset_limit = placement->last_offsets[placement->pattern_size - 1];
    bool is_fixed = false;
    for (uint32_t index = placement->pattern_size; index > 0; index -= 1) {
        const int16_t *row = table + (uint64_t)(index - 1) * row_size;
        uint32_t chosen_offset = offset_limit;
        if (!is_fixed) {
            chosen_offset = placement->first_offsets[index - 1];
            uint32_t end_offset = minimum(offset_limit, (uint32_t)placement->last_offsets[index - 1]);
            for (uint32_t offset = chosen_offset + 1; offset <= end_offset; offset += 1) {
                if (row[offset] > row[chosen_offset]) chosen_offset = offset;
            }
        }
        offsets[index - 1] = (uint32_t)(offset_base + chosen_offset);
        if (index == 1) break;
        const int16_t *row_before = table + (uint64_t)(index - 2) * row_size;
        uint32_t offset_before = chosen_offset - 1;
        is_fixed = offset_before >= placement->first_offsets[index - 2] &&
                   offset_before <= placement->last_offsets[index - 2] && row_before[offset_before] > INT16_MIN &&
                   row_before[offset_before] + QUICK_OPEN_SCORE_CONSECUTIVE + placement->points[chosen_offset] ==
                       row[chosen_offset];
        offset_limit = offset_before;
    }
}

static int32_t placement_last_score(const Placement *placement) {
    int32_t score = 0;
    for (uint32_t index = 0; index < placement->pattern_size; index += 1) {
        uint32_t offset = placement->last_offsets[index];
        score += placement->points[offset];
        if (index > 0 && placement->last_offsets[index - 1] + 1u == offset) score += QUICK_OPEN_SCORE_CONSECUTIVE;
    }
    return score;
}

bool quick_open_path_match(String pattern, String path, Arena *scratch, int32_t *score, uint32_t *offsets,
                           uint32_t offset_capacity) {
    *score = 0;
    if (pattern.size > QUICK_OPEN_PATTERN_SIZE_LIMIT) return false;
    if (pattern.size == 0) return true;
    uint64_t scored_size = minimum<uint64_t>(path.size, QUICK_OPEN_SCORED_PATH_SIZE_LIMIT);
    String text = {path.data + (path.size - scored_size), scored_size};
    Placement placement;
    if (!placement_create(&placement, pattern, text)) return false;
    bool is_limited = placement.place_count > QUICK_OPEN_PLACE_LIMIT;
    if (offsets == nullptr) {
        *score = is_limited ? placement_last_score(&placement) : placement_score(&placement, nullptr);
        return true;
    }
    if (scratch == nullptr || offset_capacity < pattern.size) return false;
    if (is_limited) {
        *score = placement_last_score(&placement);
        for (uint32_t index = 0; index < placement.pattern_size; index += 1) {
            offsets[index] = (uint32_t)(path.size - scored_size + placement.last_offsets[index]);
        }
        return true;
    }
    uint64_t used_size = scratch->used_size;
    int16_t *table = arena_allocate_array<int16_t>(scratch, pattern.size * text.size);
    if (table == nullptr) return false;
    *score = placement_score(&placement, table);
    placement_read_offsets(&placement, table, path.size - scored_size, offsets);
    arena_rewind(scratch, used_size);
    return true;
}

struct KeptMatch {
    int32_t score;
    uint16_t path_size;
    uint16_t slot;   // its path is the slot's PROJECT_FILE_PATH_SIZE_LIMIT bytes of MatchTable.text
};

// The best matches so far as a binary heap with the worst of them on top.
struct MatchTable {
    KeptMatch *items;
    uint32_t count;
    uint8_t *text;
    uint64_t file_count;
    uint64_t matching_file_count;
};

static bool match_table_create(MatchTable *table, Arena *arena) {
    *table = {};
    table->items = arena_allocate_array<KeptMatch>(arena, QUICK_OPEN_MATCH_LIMIT);
    table->text = arena_allocate(arena, (uint64_t)QUICK_OPEN_MATCH_LIMIT * PROJECT_FILE_PATH_SIZE_LIMIT, 1);
    return table->items != nullptr && table->text != nullptr;
}

static const uint8_t *match_table_path(const MatchTable *table, const KeptMatch *match) {
    return table->text + (uint64_t)match->slot * PROJECT_FILE_PATH_SIZE_LIMIT;
}

// Whether the match (score, path) comes behind `other` in the order of the rows.
static bool match_is_worse(int32_t score, String path, const MatchTable *table, const KeptMatch *other) {
    if (score != other->score) return score < other->score;
    if (path.size != other->path_size) return path.size > other->path_size;
    return memcmp(path.data, match_table_path(table, other), path.size) > 0;
}

static bool match_table_is_worse(const MatchTable *table, uint32_t index, uint32_t other_index) {
    const KeptMatch *match = &table->items[index];
    return match_is_worse(match->score, {match_table_path(table, match), match->path_size}, table,
                          &table->items[other_index]);
}

static void match_table_swap(MatchTable *table, uint32_t index, uint32_t other_index) {
    KeptMatch swapped = table->items[index];
    table->items[index] = table->items[other_index];
    table->items[other_index] = swapped;
}

static void match_table_sift_down(MatchTable *table, uint32_t index, uint32_t count) {
    for (;;) {
        uint32_t worst_index = index;
        uint32_t child_index = 2 * index + 1;
        if (child_index < count && match_table_is_worse(table, child_index, worst_index)) worst_index = child_index;
        if (child_index + 1 < count && match_table_is_worse(table, child_index + 1, worst_index))
            worst_index = child_index + 1;
        if (worst_index == index) return;
        match_table_swap(table, index, worst_index);
        index = worst_index;
    }
}

static void match_table_add(MatchTable *table, int32_t score, String path) {
    table->matching_file_count += 1;
    if (table->count == QUICK_OPEN_MATCH_LIMIT) {
        KeptMatch *worst = &table->items[0];
        if (match_is_worse(score, path, table, worst)) return;
        worst->score = score;
        worst->path_size = (uint16_t)path.size;
        memcpy(table->text + (uint64_t)worst->slot * PROJECT_FILE_PATH_SIZE_LIMIT, path.data, path.size);
        match_table_sift_down(table, 0, table->count);
        return;
    }
    uint32_t index = table->count;
    table->count += 1;
    table->items[index] = {score, (uint16_t)path.size, (uint16_t)index};
    memcpy(table->text + (uint64_t)index * PROJECT_FILE_PATH_SIZE_LIMIT, path.data, path.size);
    while (index > 0 && match_table_is_worse(table, index, (index - 1) / 2)) {
        match_table_swap(table, index, (index - 1) / 2);
        index = (index - 1) / 2;
    }
}

// Heap sort: the worst goes to the end again and again, which leaves the best first.
static void match_table_sort(MatchTable *table) {
    for (uint32_t count = table->count; count > 1; count -= 1) {
        match_table_swap(table, 0, count - 1);
        match_table_sift_down(table, 0, count - 1);
    }
}

// How many bytes of the pattern are placed when `text` follows a text that placed `placed_count`,
// each byte at the first place it can have.
static uint32_t pattern_place_first(const uint8_t *pattern, uint32_t pattern_size, uint32_t placed_count,
                                    const uint8_t *text, uint64_t text_size) {
    for (uint64_t offset = 0; offset < text_size && placed_count < pattern_size; offset += 1) {
        if (ascii_to_lower(text[offset]) == pattern[placed_count]) placed_count += 1;
    }
    return placed_count;
}

QuickOpenSearchResult quick_open_search_index(const ProjectFileIndex *index, String pattern, Arena *arena,
                                              QuickOpenSearch *search, JobControl *control) {
    *search = {};
    uint64_t used_size = arena->used_size;
    bool is_pattern_too_long = pattern.size > QUICK_OPEN_PATTERN_SIZE_LIMIT;
    uint32_t pattern_size = is_pattern_too_long ? 0 : (uint32_t)pattern.size;
    // tables[1] holds the ignored files.
    MatchTable tables[2];
    QuickOpenMatch *matches = arena_allocate_array<QuickOpenMatch>(arena, QUICK_OPEN_MATCH_LIMIT);
    uint32_t *offsets = arena_allocate_array<uint32_t>(arena, (uint64_t)QUICK_OPEN_MATCH_LIMIT * pattern_size);
    bool has_room = match_table_create(&tables[0], arena) && match_table_create(&tables[1], arena);
    if (matches == nullptr || offsets == nullptr || !has_room) {
        arena_rewind(arena, used_size);
        return QuickOpenSearchResult::ArenaFull;
    }

    uint8_t lowered_pattern[QUICK_OPEN_PATTERN_SIZE_LIMIT];
    for (uint32_t offset = 0; offset < pattern_size; offset += 1)
        lowered_pattern[offset] = ascii_to_lower(pattern.data[offset]);
    // The path of the directory at each depth ends at path_sizes[depth], behind its "/", and
    // places placed_counts[depth] bytes of the pattern.
    uint8_t path[PROJECT_FILE_PATH_SIZE_LIMIT];
    uint32_t path_sizes[SEARCH_DEPTH_COUNT] = {};
    uint32_t placed_counts[SEARCH_DEPTH_COUNT] = {};
    uint64_t work = SEARCH_WORK_PER_LOOK;
    uint32_t entry_index = 1;
    while (entry_index < index->entry_count) {
        if (work >= SEARCH_WORK_PER_LOOK) {
            if (job_control_is_cancel_requested(control)) {
                arena_rewind(arena, used_size);
                return QuickOpenSearchResult::Cancelled;
            }
            work = 0;
        }
        const ProjectFileEntry *entry = &index->entries[entry_index];
        uint32_t depth = entry->depth;
        uint32_t directory_size = depth > 0 ? path_sizes[depth - 1] : 0;
        uint32_t name_size = entry->name_size;
        work += name_size + 16;
        // Neither occurs in an index: an entry beside the project directory, a path beyond the limit.
        if (depth == 0 || name_size + 1 > sizeof(path) - directory_size || entry->name_offset > index->names_size ||
            name_size > index->names_size - entry->name_offset) {
            entry_index = maximum(entry->end_index, entry_index + 1);
            continue;
        }
        entry_index += 1;
        uint8_t *name = path + directory_size;
        memcpy(name, index->names + entry->name_offset, name_size);
        if (entry->kind == ProjectFileKind::Directory) {
            name[name_size] = '/';
            path_sizes[depth] = directory_size + name_size + 1;
            placed_counts[depth] =
                pattern_place_first(lowered_pattern, pattern_size, placed_counts[depth - 1], name, name_size + 1);
            continue;
        }
        MatchTable *table = &tables[entry->is_ignored ? 1 : 0];
        table->file_count += 1;
        String file_path = {path, directory_size + name_size};
        if (is_pattern_too_long) continue;
        // A pattern that the whole path does not hold is not held by the bytes that are scored either.
        if (pattern_place_first(lowered_pattern, pattern_size, placed_counts[depth - 1], name, name_size) < pattern_size) {
            continue;
        }
        work += minimum((uint64_t)pattern_size * minimum<uint64_t>(file_path.size, QUICK_OPEN_SCORED_PATH_SIZE_LIMIT),
                        (uint64_t)QUICK_OPEN_PLACE_LIMIT);
        int32_t score = 0;
        if (quick_open_path_match(pattern, file_path, nullptr, &score, nullptr, 0)) match_table_add(table, score, file_path);
    }

    MatchTable *table = &tables[tables[0].matching_file_count == 0 && tables[1].matching_file_count > 0 ? 1 : 0];
    match_table_sort(table);
    for (uint32_t match_index = 0; match_index < table->count; match_index += 1) {
        const KeptMatch *kept = &table->items[match_index];
        QuickOpenMatch *match = &matches[match_index];
        String kept_path = {match_table_path(table, kept), kept->path_size};
        uint64_t separator = string_find_last_byte(kept_path, '/');
        match->path_offset = (uint32_t)kept->slot * (uint32_t)PROJECT_FILE_PATH_SIZE_LIMIT;
        match->path_size = kept->path_size;
        match->name_offset = separator == INVALID_OFFSET ? 0 : (uint16_t)(separator + 1);
        match->score = kept->score;
        match->offsets_index = match_index * pattern_size;
        int32_t score = 0;
        if (!quick_open_path_match(pattern, kept_path, arena, &score, offsets + match->offsets_index, pattern_size)) {
            arena_rewind(arena, used_size);
            return QuickOpenSearchResult::ArenaFull;
        }
        if (job_control_is_cancel_requested(control)) {
            arena_rewind(arena, used_size);
            return QuickOpenSearchResult::Cancelled;
        }
    }
    search->matches = matches;
    search->match_count = table->count;
    search->text = table->text;
    search->offsets = offsets;
    search->file_count = table->file_count;
    search->matching_file_count = table->matching_file_count;
    search->is_ignored = table == &tables[1];
    return QuickOpenSearchResult::Done;
}
