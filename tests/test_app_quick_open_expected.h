#pragma once

#include <cstdio>

#include "app/quick_open.h"
#include "file_test_helpers.h"
#include "test.h"

// The matching, the score and the order of the rows as the sentences of app/quick_open.h state
// them, computed in the plainest way there is: a table of sums over every pair of places, the files
// put in order by comparing each with each. It shares nothing with test_app_quick_open_model.h, and
// its indexes are made from lists of paths with the entries of a directory in any order, which a
// search must not depend on.

constexpr int32_t SUM_NONE = INT32_MIN;
constexpr uint32_t EXPECTED_FILE_LIMIT = 1u << 16;

struct ExpectedFile {
    String path;   // relative to the project directory; a directory without entries ends in "/"
    bool is_ignored;
    bool is_symbolic_link;
};

static inline uint8_t byte_fold(uint8_t byte) {
    return byte >= 'A' && byte <= 'Z' ? (uint8_t)(byte + ('a' - 'A')) : byte;
}

static inline bool file_is_directory(const ExpectedFile *file) {
    return file->path.size > 0 && file->path.data[file->path.size - 1] == '/';
}

// What is matched and scored of a path: all of it, or its last bytes.
static inline String path_scored_bytes(String path) {
    if (path.size <= QUICK_OPEN_SCORED_PATH_SIZE_LIMIT) return path;
    return {path.data + (path.size - QUICK_OPEN_SCORED_PATH_SIZE_LIMIT), QUICK_OPEN_SCORED_PATH_SIZE_LIMIT};
}

// The points of a byte placed at `offset` of `text`, without those for the byte placed before it.
static inline int32_t expected_place_points(String text, uint64_t offset) {
    bool is_boundary = offset == 0;
    if (offset > 0) {
        uint8_t before = text.data[offset - 1];
        uint8_t byte = text.data[offset];
        if (before == '/' || before == '_' || before == '-' || before == '.' || before == ' ') is_boundary = true;
        if (before >= 'a' && before <= 'z' && byte >= 'A' && byte <= 'Z') is_boundary = true;
    }
    bool is_in_file_name = true;
    for (uint64_t later = offset; later < text.size; later += 1) {
        if (text.data[later] == '/') is_in_file_name = false;
    }
    return (is_boundary ? QUICK_OPEN_SCORE_BOUNDARY : 0) + (is_in_file_name ? QUICK_OPEN_SCORE_FILE_NAME : 0);
}

static int32_t expected_sums[QUICK_OPEN_PATTERN_SIZE_LIMIT][QUICK_OPEN_SCORED_PATH_SIZE_LIMIT];
static int32_t expected_points[QUICK_OPEN_SCORED_PATH_SIZE_LIMIT];

// expected_sums[i][j] is the largest sum of the first i + 1 bytes of the pattern with the last of
// them on byte j of the text, found by trying every place of the byte before.
static inline bool expected_match(String pattern, String path, int32_t *score) {
    *score = 0;
    if (pattern.size > QUICK_OPEN_PATTERN_SIZE_LIMIT) return false;
    if (pattern.size == 0) return true;
    String text = path_scored_bytes(path);
    for (uint64_t place = 0; place < text.size; place += 1) expected_points[place] = expected_place_points(text, place);
    for (uint64_t index = 0; index < pattern.size; index += 1) {
        for (uint64_t place = 0; place < text.size; place += 1) {
            int32_t sum = SUM_NONE;
            if (byte_fold(text.data[place]) == byte_fold(pattern.data[index])) {
                if (index == 0) sum = expected_points[place];
                for (uint64_t before = 0; index > 0 && before < place; before += 1) {
                    if (expected_sums[index - 1][before] == SUM_NONE) continue;
                    int32_t candidate = expected_sums[index - 1][before] + expected_points[place] +
                                        (before + 1 == place ? QUICK_OPEN_SCORE_CONSECUTIVE : 0);
                    if (candidate > sum) sum = candidate;
                }
            }
            expected_sums[index][place] = sum;
        }
    }
    int32_t best = SUM_NONE;
    for (uint64_t place = 0; place < text.size; place += 1) {
        if (expected_sums[pattern.size - 1][place] > best) best = expected_sums[pattern.size - 1][place];
    }
    if (best == SUM_NONE) return false;
    *score = best;
    // The first and the last place of each byte, and with too many places between them the sum of
    // the last places alone.
    uint64_t first_places[QUICK_OPEN_PATTERN_SIZE_LIMIT];
    uint64_t last_places[QUICK_OPEN_PATTERN_SIZE_LIMIT];
    uint64_t place = 0;
    for (uint64_t index = 0; index < pattern.size; index += 1) {
        while (byte_fold(text.data[place]) != byte_fold(pattern.data[index])) place += 1;
        first_places[index] = place;
        place += 1;
    }
    place = text.size;
    for (uint64_t index = pattern.size; index > 0; index -= 1) {
        place -= 1;
        while (byte_fold(text.data[place]) != byte_fold(pattern.data[index - 1])) place -= 1;
        last_places[index - 1] = place;
    }
    uint64_t place_count = 0;
    for (uint64_t index = 0; index < pattern.size; index += 1) place_count += last_places[index] - first_places[index] + 1;
    if (place_count <= QUICK_OPEN_PLACE_LIMIT) return true;
    *score = 0;
    for (uint64_t index = 0; index < pattern.size; index += 1) {
        *score += expected_points[last_places[index]];
        if (index > 0 && last_places[index - 1] + 1 == last_places[index]) *score += QUICK_OPEN_SCORE_CONSECUTIVE;
    }
    return true;
}

// The sum of the placement `offsets`, which are offsets of the whole path; SUM_NONE when they are
// no placement of the pattern in the scored bytes.
static inline int32_t placement_sum(String pattern, String path, const uint32_t *offsets) {
    String text = path_scored_bytes(path);
    uint64_t text_start = path.size - text.size;
    int32_t sum = 0;
    for (uint64_t index = 0; index < pattern.size; index += 1) {
        uint64_t offset = offsets[index];
        if (offset < text_start || offset >= path.size) return SUM_NONE;
        if (index > 0 && offset <= offsets[index - 1]) return SUM_NONE;
        if (byte_fold(path.data[offset]) != byte_fold(pattern.data[index])) return SUM_NONE;
        sum += expected_place_points(text, offset - text_start);
        if (index > 0 && offset == (uint64_t)offsets[index - 1] + 1) sum += QUICK_OPEN_SCORE_CONSECUTIVE;
    }
    return sum;
}

struct ExpectedRow {
    uint32_t file_index;
    int32_t score;
};

struct ExpectedSearch {
    ExpectedRow rows[QUICK_OPEN_MATCH_LIMIT];
    uint32_t row_count;
    uint64_t file_count;
    uint64_t matching_file_count;
    bool is_ignored;
};

// The higher score, then the shorter path, then the path whose first differing byte is smaller.
static inline bool row_comes_first(const ExpectedFile *expected_files, ExpectedRow a, ExpectedRow b) {
    String a_path = expected_files[a.file_index].path;
    String b_path = expected_files[b.file_index].path;
    if (a.score != b.score) return a.score > b.score;
    if (a_path.size != b_path.size) return a_path.size < b_path.size;
    for (uint64_t offset = 0; offset < a_path.size; offset += 1) {
        if (a_path.data[offset] != b_path.data[offset]) return a_path.data[offset] < b_path.data[offset];
    }
    return false;
}

static ExpectedRow matching_rows[EXPECTED_FILE_LIMIT];

static inline void expected_search_files(const ExpectedFile *expected_files, uint32_t file_count, String pattern,
                                         bool is_ignored, ExpectedSearch *search) {
    *search = {};
    search->is_ignored = is_ignored;
    uint32_t matching_count = 0;
    for (uint32_t file_index = 0; file_index < file_count; file_index += 1) {
        const ExpectedFile *file = &expected_files[file_index];
        if (file_is_directory(file) || file->is_ignored != is_ignored) continue;
        search->file_count += 1;
        int32_t score = 0;
        if (!expected_match(pattern, file->path, &score)) continue;
        matching_rows[matching_count] = {file_index, score};
        matching_count += 1;
    }
    search->matching_file_count = matching_count;
    // The best of what is left, again and again.
    for (uint32_t row = 0; row < matching_count && row < QUICK_OPEN_MATCH_LIMIT; row += 1) {
        uint32_t best = row;
        for (uint32_t other = row + 1; other < matching_count; other += 1) {
            if (row_comes_first(expected_files, matching_rows[other], matching_rows[best])) best = other;
        }
        ExpectedRow swapped = matching_rows[row];
        matching_rows[row] = matching_rows[best];
        matching_rows[best] = swapped;
        search->rows[row] = matching_rows[row];
        search->row_count = row + 1;
    }
}

static inline void expected_search(const ExpectedFile *expected_files, uint32_t file_count, String pattern,
                                   ExpectedSearch *search) {
    ASSERT(file_count <= EXPECTED_FILE_LIMIT);
    expected_search_files(expected_files, file_count, pattern, false, search);
    if (search->matching_file_count > 0) return;
    static ExpectedSearch ignored;
    expected_search_files(expected_files, file_count, pattern, true, &ignored);
    if (ignored.matching_file_count > 0) *search = ignored;
}

// An index made from a list of paths. The entries of a directory stand in an order drawn from
// `seed`, directories among files.
struct IndexBuilder {
    const ExpectedFile *expected_files;
    ProjectFileEntry *entries;
    uint32_t entry_count;
    uint32_t entry_capacity;
    uint8_t *names;
    uint64_t names_size;
    uint64_t names_capacity;
    uint64_t seed;
    Arena *arena;
};

static inline uint32_t index_builder_add_entry(IndexBuilder *builder, String name, ProjectFileKind kind,
                                               uint32_t parent_index, uint32_t depth, bool is_ignored) {
    ASSERT(builder->entry_count < builder->entry_capacity && name.size <= builder->names_capacity - builder->names_size);
    ASSERT(name.size <= UINT16_MAX && depth <= UINT8_MAX);
    uint32_t entry_index = builder->entry_count;
    ProjectFileEntry *entry = &builder->entries[entry_index];
    *entry = {};
    entry->name_offset = (uint32_t)builder->names_size;
    entry->name_size = (uint16_t)name.size;
    entry->parent_index = parent_index;
    entry->end_index = entry_index + 1;
    entry->depth = (uint8_t)depth;
    entry->kind = kind;
    entry->is_ignored = is_ignored;
    entry->is_listed = kind == ProjectFileKind::Directory;
    if (name.size > 0) memcpy(builder->names + builder->names_size, name.data, name.size);
    builder->names_size += name.size;
    builder->entry_count += 1;
    return entry_index;
}

// Adds the entries of the directory whose path, with its "/", is the first `directory_size` bytes
// of the paths of `file_indices`.
static inline void index_builder_add_directory(IndexBuilder *builder, uint32_t *file_indices, uint32_t file_count,
                                               uint64_t directory_size, uint32_t parent_index, uint32_t depth) {
    for (uint32_t index = file_count; index > 1; index -= 1) {
        uint32_t other = (uint32_t)(random_next(&builder->seed) % index);
        uint32_t swapped = file_indices[index - 1];
        file_indices[index - 1] = file_indices[other];
        file_indices[other] = swapped;
    }
    bool *is_added = arena_allocate_array<bool>(builder->arena, file_count);
    uint32_t *group = arena_allocate_array<uint32_t>(builder->arena, file_count);
    ASSERT(is_added != nullptr && group != nullptr);
    for (uint32_t index = 0; index < file_count; index += 1) {
        if (is_added[index]) continue;
        const ExpectedFile *file = &builder->expected_files[file_indices[index]];
        String rest = string_slice(file->path, directory_size, file->path.size);
        if (rest.size == 0) continue;
        uint64_t separator = string_find_byte(rest, '/', 0);
        if (separator == INVALID_OFFSET) {
            ProjectFileKind kind = file->is_symbolic_link ? ProjectFileKind::SymbolicLink : ProjectFileKind::File;
            index_builder_add_entry(builder, rest, kind, parent_index, depth, file->is_ignored);
            continue;
        }
        String name_with_separator = string_slice(rest, 0, separator + 1);
        uint32_t group_count = 0;
        for (uint32_t other = index; other < file_count; other += 1) {
            String other_path = builder->expected_files[file_indices[other]].path;
            String other_rest = string_slice(other_path, directory_size, other_path.size);
            if (is_added[other] || !string_starts_with(other_rest, name_with_separator)) continue;
            is_added[other] = true;
            group[group_count] = file_indices[other];
            group_count += 1;
        }
        uint32_t entry_index = index_builder_add_entry(builder, string_slice(rest, 0, separator), ProjectFileKind::Directory,
                                                       parent_index, depth, false);
        uint32_t *group_copy = arena_allocate_array<uint32_t>(builder->arena, group_count);
        ASSERT(group_copy != nullptr);
        memcpy(group_copy, group, group_count * sizeof(uint32_t));
        index_builder_add_directory(builder, group_copy, group_count, directory_size + separator + 1, entry_index,
                                    depth + 1);
        builder->entries[entry_index].end_index = builder->entry_count;
    }
}

// The index of `expected_files` in `arena`; another `seed` gives the entries of every directory
// another order.
static inline ProjectFileIndex index_of_files(const ExpectedFile *expected_files, uint32_t file_count, uint64_t seed,
                                              Arena *arena) {
    IndexBuilder builder = {};
    builder.expected_files = expected_files;
    builder.seed = seed;
    builder.arena = arena;
    uint64_t names_capacity = 0;
    for (uint32_t index = 0; index < file_count; index += 1) names_capacity += expected_files[index].path.size;
    // Every byte of a path is at most once the name of an entry or a part of it.
    builder.entry_capacity = (uint32_t)names_capacity + 1;
    builder.names_capacity = names_capacity;
    builder.entries = arena_allocate_array<ProjectFileEntry>(arena, builder.entry_capacity);
    builder.names = arena_allocate(arena, maximum<uint64_t>(names_capacity, 1), 1);
    uint32_t *file_indices = arena_allocate_array<uint32_t>(arena, file_count);
    ASSERT(builder.entries != nullptr && builder.names != nullptr && file_indices != nullptr);
    for (uint32_t index = 0; index < file_count; index += 1) file_indices[index] = index;
    index_builder_add_entry(&builder, {}, ProjectFileKind::Directory, INVALID_INDEX, 0, false);
    index_builder_add_directory(&builder, file_indices, file_count, 0, PROJECT_FILE_ROOT_INDEX, 1);
    builder.entries[0].end_index = builder.entry_count;
    ProjectFileIndex index = {};
    index.generation = 1;
    index.entries = builder.entries;
    index.entry_count = builder.entry_count;
    index.names = builder.names;
    index.names_size = builder.names_size;
    index.is_complete = true;
    return index;
}

static inline String match_path(const QuickOpenSearch *search, uint32_t match_index) {
    const QuickOpenMatch *match = &search->matches[match_index];
    return {search->text + match->path_offset, match->path_size};
}

static inline void print_text(const char *label, String text) {
    fprintf(stderr, "%s \"", label);
    for (uint64_t offset = 0; offset < text.size; offset += 1) {
        uint8_t byte = text.data[offset];
        if (byte >= 0x20 && byte < 0x7F) {
            fputc(byte, stderr);
        } else {
            fprintf(stderr, "\\x%02X", byte);
        }
    }
    fprintf(stderr, "\"");
}

// True when `search` holds what the sentences of the header give for `pattern`: the counts, the
// paths in their order with their scores, where each file name begins, and for each match a
// placement that has the score.
static inline bool search_is_expected(const ExpectedFile *expected_files, uint32_t file_count, String pattern,
                                      const QuickOpenSearch *search) {
    static ExpectedSearch expected;
    expected_search(expected_files, file_count, pattern, &expected);
    bool is_expected = search->match_count == expected.row_count && search->file_count == expected.file_count &&
                       search->matching_file_count == expected.matching_file_count &&
                       search->is_ignored == expected.is_ignored;
    if (!is_expected) {
        print_text("pattern", pattern);
        fprintf(stderr, ": %u rows, %llu of %llu files%s; expected %u rows, %llu of %llu files%s\n", search->match_count,
                (unsigned long long)search->matching_file_count, (unsigned long long)search->file_count,
                search->is_ignored ? " (ignored)" : "", expected.row_count, (unsigned long long)expected.matching_file_count,
                (unsigned long long)expected.file_count, expected.is_ignored ? " (ignored)" : "");
        return false;
    }
    for (uint32_t row = 0; row < expected.row_count; row += 1) {
        const QuickOpenMatch *match = &search->matches[row];
        String path = match_path(search, row);
        String expected_path = expected_files[expected.rows[row].file_index].path;
        uint64_t name_offset = 0;
        for (uint64_t offset = 0; offset < path.size; offset += 1) {
            if (path.data[offset] == '/') name_offset = offset + 1;
        }
        bool is_row_expected = string_equals(path, expected_path) && match->score == expected.rows[row].score &&
                               match->name_offset == name_offset &&
                               placement_sum(pattern, path, search->offsets + match->offsets_index) == match->score;
        if (is_row_expected) continue;
        print_text("pattern", pattern);
        fprintf(stderr, ", row %u: score %d,", row, match->score);
        print_text(" path", path);
        fprintf(stderr, "; expected score %d,", expected.rows[row].score);
        print_text(" path", expected_path);
        fprintf(stderr, "\n");
        return false;
    }
    return true;
}
