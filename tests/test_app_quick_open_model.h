#pragma once

#include <cstdio>

#include "app/quick_open.h"
#include "file_test_helpers.h"
#include "test.h"

// The model of quick open: the simplest matcher and scorer there is, over a plain list of paths,
// and a builder of indexes that need no directory on disk. The model tries every placement of the
// pattern and shares no code with what is tested; only the points of the score are the constants
// of the header, which are the contract.

constexpr int32_t MODEL_SCORE_NONE = -1;

struct ModelFile {
    String path;   // relative to the project directory
    bool is_ignored;
};

static inline uint8_t model_lower(uint8_t byte) {
    return byte >= 'A' && byte <= 'Z' ? (uint8_t)(byte + 32) : byte;
}

// Where the file name begins: behind the last "/".
static inline uint64_t model_name_offset(String text) {
    uint64_t name_offset = 0;
    for (uint64_t offset = 0; offset < text.size; offset += 1) {
        if (text.data[offset] == '/') name_offset = offset + 1;
    }
    return name_offset;
}

static inline int32_t model_points(String text, uint64_t name_offset, uint64_t offset) {
    bool is_in_name = offset >= name_offset;
    bool is_boundary = offset == 0;
    if (offset > 0) {
        uint8_t before = text.data[offset - 1];
        uint8_t byte = text.data[offset];
        bool is_separator = before == '/' || before == '_' || before == '-' || before == '.' || before == ' ';
        bool is_case_change = before >= 'a' && before <= 'z' && byte >= 'A' && byte <= 'Z';
        is_boundary = is_separator || is_case_change;
    }
    return (is_boundary ? QUICK_OPEN_SCORE_BOUNDARY : 0) + (is_in_name ? QUICK_OPEN_SCORE_FILE_NAME : 0);
}

static int32_t model_known_scores[QUICK_OPEN_PATTERN_SIZE_LIMIT + 1][QUICK_OPEN_SCORED_PATH_SIZE_LIMIT + 1];
static bool model_is_known[QUICK_OPEN_PATTERN_SIZE_LIMIT + 1][QUICK_OPEN_SCORED_PATH_SIZE_LIMIT + 1];
static int8_t model_text_points[QUICK_OPEN_SCORED_PATH_SIZE_LIMIT];

// The best score of the pattern from `pattern_index` on, placed behind the first `text_offset`
// bytes of the text, of which the last holds the byte placed before; MODEL_SCORE_NONE when it
// cannot be placed. Tries every place of the next byte.
static inline int32_t model_best_score(String pattern, String text, uint64_t pattern_index, uint64_t text_offset) {
    if (pattern_index == pattern.size) return 0;
    if (model_is_known[pattern_index][text_offset]) return model_known_scores[pattern_index][text_offset];
    int32_t best = MODEL_SCORE_NONE;
    for (uint64_t offset = text_offset; offset < text.size; offset += 1) {
        if (model_lower(pattern.data[pattern_index]) != model_lower(text.data[offset])) continue;
        int32_t rest = model_best_score(pattern, text, pattern_index + 1, offset + 1);
        if (rest == MODEL_SCORE_NONE) continue;
        int32_t score = rest + model_text_points[offset];
        if (pattern_index > 0 && offset == text_offset) score += QUICK_OPEN_SCORE_CONSECUTIVE;
        if (score > best) best = score;
    }
    model_is_known[pattern_index][text_offset] = true;
    model_known_scores[pattern_index][text_offset] = best;
    return best;
}

static inline String model_scored_text(String path) {
    if (path.size <= QUICK_OPEN_SCORED_PATH_SIZE_LIMIT) return path;
    return {path.data + path.size - QUICK_OPEN_SCORED_PATH_SIZE_LIMIT, QUICK_OPEN_SCORED_PATH_SIZE_LIMIT};
}

// Whether the pattern matches: its bytes in order, each at the first place it can have.
static inline bool model_is_match(String pattern, String path) {
    if (pattern.size > QUICK_OPEN_PATTERN_SIZE_LIMIT) return false;
    String text = model_scored_text(path);
    uint64_t placed_count = 0;
    for (uint64_t offset = 0; offset < text.size && placed_count < pattern.size; offset += 1) {
        if (model_lower(pattern.data[placed_count]) == model_lower(text.data[offset])) placed_count += 1;
    }
    return placed_count == pattern.size;
}

// The score of the placement `offsets` of `pattern` in `path`, or MODEL_SCORE_NONE when it is not
// a placement in the scored bytes of the path.
static inline int32_t model_placement_score(String pattern, String path, const uint32_t *offsets) {
    String text = model_scored_text(path);
    uint64_t text_start = path.size - text.size;
    uint64_t name_offset = model_name_offset(text);
    int32_t score = 0;
    for (uint64_t index = 0; index < pattern.size; index += 1) {
        uint64_t offset = offsets[index];
        if (offset < text_start || offset >= path.size) return MODEL_SCORE_NONE;
        if (index > 0 && offset <= offsets[index - 1]) return MODEL_SCORE_NONE;
        if (model_lower(pattern.data[index]) != model_lower(path.data[offset])) return MODEL_SCORE_NONE;
        score += model_points(text, name_offset, offset - text_start);
        if (index > 0 && offset == (uint64_t)offsets[index - 1] + 1) score += QUICK_OPEN_SCORE_CONSECUTIVE;
    }
    return score;
}

static inline bool model_match(String pattern, String path, int32_t *score) {
    *score = 0;
    if (!model_is_match(pattern, path)) return false;
    String text = model_scored_text(path);
    for (uint64_t index = 0; index <= pattern.size; index += 1) memset(model_is_known[index], 0, text.size + 1);
    uint64_t name_offset = model_name_offset(text);
    for (uint64_t offset = 0; offset < text.size; offset += 1) {
        model_text_points[offset] = (int8_t)model_points(text, name_offset, offset);
    }
    *score = model_best_score(pattern, text, 0, 0);
    // With more places than QUICK_OPEN_PLACE_LIMIT the score is that of the last place of each byte.
    uint32_t last_offsets[QUICK_OPEN_PATTERN_SIZE_LIMIT];
    uint64_t place_count = 0;
    uint64_t first_offset = 0;
    uint64_t last_offset = text.size;
    for (uint64_t index = pattern.size; index > 0; index -= 1) {
        last_offset -= 1;
        while (model_lower(pattern.data[index - 1]) != model_lower(text.data[last_offset])) last_offset -= 1;
        last_offsets[index - 1] = (uint32_t)(path.size - text.size + last_offset);
    }
    for (uint64_t index = 0; index < pattern.size; index += 1) {
        while (model_lower(pattern.data[index]) != model_lower(text.data[first_offset])) first_offset += 1;
        place_count += last_offsets[index] - (path.size - text.size) - first_offset + 1;
        first_offset += 1;
    }
    if (place_count > QUICK_OPEN_PLACE_LIMIT) *score = model_placement_score(pattern, path, last_offsets);
    return true;
}

struct ModelMatch {
    uint32_t file_index;
    int32_t score;
};

// What a search shows: the best matches in order, and the counts.
struct ModelSearch {
    ModelMatch matches[QUICK_OPEN_MATCH_LIMIT];
    uint32_t match_count;
    uint64_t file_count;
    uint64_t matching_file_count;
    bool is_ignored;
};

static inline bool model_comes_first(const ModelFile *model_files, ModelMatch a, ModelMatch b) {
    String a_path = model_files[a.file_index].path;
    String b_path = model_files[b.file_index].path;
    if (a.score != b.score) return a.score > b.score;
    if (a_path.size != b_path.size) return a_path.size < b_path.size;
    return string_compare(a_path, b_path) < 0;
}

static inline void model_search_files(const ModelFile *model_files, uint32_t file_count, String pattern, bool is_ignored,
                                      ModelSearch *search) {
    *search = {};
    search->is_ignored = is_ignored;
    for (uint32_t file_index = 0; file_index < file_count; file_index += 1) {
        if (model_files[file_index].is_ignored != is_ignored) continue;
        search->file_count += 1;
        ModelMatch match = {file_index, 0};
        if (!model_match(pattern, model_files[file_index].path, &match.score)) continue;
        search->matching_file_count += 1;
        // A list kept in order: the match goes in front of the first one it comes before.
        uint32_t place = search->match_count;
        while (place > 0 && model_comes_first(model_files, match, search->matches[place - 1])) place -= 1;
        if (place == QUICK_OPEN_MATCH_LIMIT) continue;
        uint32_t last = minimum(search->match_count, QUICK_OPEN_MATCH_LIMIT - 1);
        for (uint32_t index = last; index > place; index -= 1) search->matches[index] = search->matches[index - 1];
        search->matches[place] = match;
        search->match_count = last + 1;
    }
}

static inline void model_search(const ModelFile *model_files, uint32_t file_count, String pattern, ModelSearch *search) {
    model_search_files(model_files, file_count, pattern, false, search);
    if (search->matching_file_count > 0) return;
    static ModelSearch ignored;
    model_search_files(model_files, file_count, pattern, true, &ignored);
    if (ignored.matching_file_count > 0) *search = ignored;
}

// An index made in memory, entry by entry in the order of an index, and the list of its files for
// the model. The entries of a directory stand in the order they are added.
struct ModelTree {
    Arena *arena;
    ProjectFileEntry *entries;
    uint32_t entry_count;
    uint32_t entry_capacity;
    uint8_t *names;
    uint64_t names_size;
    uint64_t names_capacity;
    ModelFile *files;
    uint32_t file_count;
    uint8_t *path_text;            // the paths of `files`, one behind the other
    uint64_t path_text_size;
    uint64_t path_text_capacity;
    // The directories that are open: their entries and the sizes of their paths with the "/".
    uint32_t open_entries[PROJECT_FILE_DEPTH_LIMIT + 1];
    uint32_t open_path_sizes[PROJECT_FILE_DEPTH_LIMIT + 1];
    uint32_t depth;
    uint8_t path[PROJECT_FILE_PATH_SIZE_LIMIT + 1];
};

// Room for `entry_capacity` entries with `names_capacity` bytes of names and `path_text_capacity`
// bytes of the paths of the files.
static inline void model_tree_create(ModelTree *tree, Arena *arena, uint32_t entry_capacity, uint64_t names_capacity,
                                     uint64_t path_text_capacity) {
    *tree = {};
    tree->arena = arena;
    tree->entries = arena_allocate_array<ProjectFileEntry>(arena, entry_capacity);
    tree->names = arena_allocate(arena, names_capacity, 1);
    tree->files = arena_allocate_array<ModelFile>(arena, entry_capacity);
    tree->path_text = arena_allocate(arena, path_text_capacity, 1);
    ASSERT(tree->entries != nullptr && tree->names != nullptr && tree->files != nullptr && tree->path_text != nullptr);
    ASSERT(entry_capacity > 0);
    tree->entry_capacity = entry_capacity;
    tree->names_capacity = names_capacity;
    tree->path_text_capacity = path_text_capacity;
    tree->entries[0].parent_index = INVALID_INDEX;
    tree->entries[0].end_index = 1;
    tree->entries[0].kind = ProjectFileKind::Directory;
    tree->entries[0].is_listed = true;
    tree->entry_count = 1;
}

// False when the entry has no room: in the tables, in a path, or below PROJECT_FILE_DEPTH_LIMIT.
static inline bool model_tree_add(ModelTree *tree, String name, ProjectFileKind kind, bool is_ignored) {
    uint32_t directory_size = tree->open_path_sizes[tree->depth];
    bool is_directory = kind == ProjectFileKind::Directory;
    if (tree->entry_count == tree->entry_capacity || name.size > tree->names_capacity - tree->names_size) return false;
    if (name.size > UINT16_MAX || directory_size + name.size + 1 > PROJECT_FILE_PATH_SIZE_LIMIT) return false;
    if (is_directory && tree->depth == PROJECT_FILE_DEPTH_LIMIT) return false;
    if (!is_directory && directory_size + name.size > tree->path_text_capacity - tree->path_text_size) return false;
    uint32_t entry_index = tree->entry_count;
    ProjectFileEntry *entry = &tree->entries[entry_index];
    entry->name_offset = (uint32_t)tree->names_size;
    entry->name_size = (uint16_t)name.size;
    entry->parent_index = tree->open_entries[tree->depth];
    entry->end_index = entry_index + 1;
    entry->depth = (uint8_t)(tree->depth + 1);
    entry->kind = kind;
    entry->is_ignored = is_ignored;
    entry->is_listed = is_directory;
    memcpy(tree->names + tree->names_size, name.data, name.size);
    tree->names_size += name.size;
    tree->entry_count += 1;
    memcpy(tree->path + directory_size, name.data, name.size);
    if (is_directory) {
        tree->path[directory_size + name.size] = '/';
        tree->depth += 1;
        tree->open_entries[tree->depth] = entry_index;
        tree->open_path_sizes[tree->depth] = directory_size + (uint32_t)name.size + 1;
        return true;
    }
    ModelFile *file = &tree->files[tree->file_count];
    file->path = {tree->path_text + tree->path_text_size, directory_size + name.size};
    file->is_ignored = is_ignored;
    memcpy(tree->path_text + tree->path_text_size, tree->path, file->path.size);
    tree->path_text_size += file->path.size;
    tree->file_count += 1;
    return true;
}

// Ends the directory that was added last and is still open.
static inline void model_tree_end_directory(ModelTree *tree) {
    ASSERT(tree->depth > 0);
    tree->entries[tree->open_entries[tree->depth]].end_index = tree->entry_count;
    tree->depth -= 1;
}

static inline ProjectFileIndex model_tree_index(ModelTree *tree, uint64_t generation) {
    while (tree->depth > 0) model_tree_end_directory(tree);
    tree->entries[0].end_index = tree->entry_count;
    ProjectFileIndex index = {};
    index.generation = generation;
    index.entries = tree->entries;
    index.entry_count = tree->entry_count;
    index.names = tree->names;
    index.names_size = tree->names_size;
    index.is_complete = true;
    return index;
}

// True when `search` is what the model finds: the same counts and paths in the same order with
// the same scores, and for each match a placement that has its score.
static inline bool model_search_equals(const ModelFile *model_files, uint32_t file_count, String pattern,
                                       const QuickOpenSearch *search) {
    static ModelSearch model;
    model_search(model_files, file_count, pattern, &model);
    if (search->match_count != model.match_count || search->file_count != model.file_count ||
        search->matching_file_count != model.matching_file_count || search->is_ignored != model.is_ignored) {
        fprintf(stderr, "pattern %.*s: %u of %llu matches, the model has %u of %llu\n", (int)pattern.size,
                (const char *)pattern.data, search->match_count, (unsigned long long)search->matching_file_count,
                model.match_count, (unsigned long long)model.matching_file_count);
        return false;
    }
    for (uint32_t index = 0; index < model.match_count; index += 1) {
        const QuickOpenMatch *match = &search->matches[index];
        String path = {search->text + match->path_offset, match->path_size};
        String model_path = model_files[model.matches[index].file_index].path;
        const uint32_t *offsets = search->offsets + match->offsets_index;
        uint64_t separator = string_find_last_byte(path, '/');
        bool is_equal = string_equals(path, model_path) && match->score == model.matches[index].score &&
                        match->name_offset == (separator == INVALID_OFFSET ? 0 : separator + 1) &&
                        model_placement_score(pattern, path, offsets) == match->score;
        if (is_equal) continue;
        fprintf(stderr, "pattern %.*s, match %u: %.*s with %d, the model has %.*s with %d\n", (int)pattern.size,
                (const char *)pattern.data, index, (int)path.size, (const char *)path.data, match->score,
                (int)model_path.size, (const char *)model_path.data, model.matches[index].score);
        return false;
    }
    return true;
}

static const char *const MODEL_MODULES[] = {"app",      "base",   "diff",   "file", "git",
                                            "platform", "render", "syntax", "text", "view"};
static const char *const MODEL_PARTS[] = {
    "document",    "memory",     "string",        "layout",      "view",          "glyph_atlas", "index",     "job_queue",
    "status_line", "quick_open", "project_files", "editor_area", "settings",      "theme",       "command",   "search",
    "unicode",     "utf8",       "pack",          "ignore",      "objects",       "window",      "clipboard", "GlyphAtlas",
    "LineHash",    "main",       "draw",          "intraline",   "changed_files", "repository",  "line_hash", "lexer",
};
static const char *const MODEL_EXTENSIONS[] = {".cpp", ".h", ".cpp", ".h", ".mm", ".md", ".inc", ".txt"};

constexpr uint32_t MODEL_MODULE_COUNT = sizeof(MODEL_MODULES) / sizeof(MODEL_MODULES[0]);
constexpr uint32_t MODEL_PART_COUNT = sizeof(MODEL_PARTS) / sizeof(MODEL_PARTS[0]);
constexpr uint32_t MODEL_EXTENSION_COUNT = sizeof(MODEL_EXTENSIONS) / sizeof(MODEL_EXTENSIONS[0]);

static inline void model_tree_add_named(ModelTree *tree, const char *name, ProjectFileKind kind, bool is_ignored) {
    bool is_added = model_tree_add(tree, string_from_c_string(name), kind, is_ignored);
    ASSERT(is_added);
}

// One package laid out like this repository: src/<module>/<part>.<extension>, tests/test_<module>_<part>.cpp,
// a few files beside them and an ignored log.
static inline void model_tree_add_package(ModelTree *tree, uint64_t *seed, uint32_t file_count) {
    uint32_t source_file_count = file_count * 3 / 4;
    uint32_t file_number = 0;
    char name[128];
    model_tree_add_named(tree, "src", ProjectFileKind::Directory, false);
    for (uint32_t module = 0; module < MODEL_MODULE_COUNT; module += 1) {
        model_tree_add_named(tree, MODEL_MODULES[module], ProjectFileKind::Directory, false);
        uint32_t module_file_count =
            source_file_count / MODEL_MODULE_COUNT + (module < source_file_count % MODEL_MODULE_COUNT);
        for (uint32_t index = 0; index < module_file_count; index += 1) {
            const char *part = MODEL_PARTS[random_next(seed) % MODEL_PART_COUNT];
            const char *extension = MODEL_EXTENSIONS[random_next(seed) % MODEL_EXTENSION_COUNT];
            // The number keeps the names of a directory apart.
            if (index < MODEL_PART_COUNT / 2) {
                snprintf(name, sizeof(name), "%s%s", MODEL_PARTS[(module * 7 + index * 3) % MODEL_PART_COUNT], extension);
            } else {
                snprintf(name, sizeof(name), "%s_%s_%u%s", MODEL_MODULES[module], part, file_number, extension);
            }
            model_tree_add_named(tree, name, ProjectFileKind::File, false);
            file_number += 1;
        }
        model_tree_end_directory(tree);
    }
    model_tree_end_directory(tree);
    model_tree_add_named(tree, "tests", ProjectFileKind::Directory, false);
    for (uint32_t index = 0; file_number + 4 < file_count; index += 1) {
        const char *module = MODEL_MODULES[random_next(seed) % MODEL_MODULE_COUNT];
        const char *part = MODEL_PARTS[random_next(seed) % MODEL_PART_COUNT];
        snprintf(name, sizeof(name), "test_%s_%s_%u.cpp", module, part, index);
        model_tree_add_named(tree, name, ProjectFileKind::File, false);
        file_number += 1;
    }
    model_tree_end_directory(tree);
    model_tree_add_named(tree, "CLAUDE.md", ProjectFileKind::File, false);
    model_tree_add_named(tree, "CMakeLists.txt", ProjectFileKind::File, false);
    model_tree_add_named(tree, "build.log", ProjectFileKind::File, true);
    model_tree_add_named(tree, "compile_commands.json", ProjectFileKind::SymbolicLink, false);
}

// A source project of about `file_count` files: one package, or with more than 2000 files a
// directory "packages" of packages of 1000 files each.
static inline void model_tree_add_source_project(ModelTree *tree, uint64_t *seed, uint32_t file_count) {
    if (file_count <= 2000) {
        model_tree_add_package(tree, seed, file_count);
        return;
    }
    char name[64];
    model_tree_add_named(tree, "packages", ProjectFileKind::Directory, false);
    for (uint32_t package = 0; package < file_count / 1000; package += 1) {
        snprintf(name, sizeof(name), "%s_%s_%u", MODEL_MODULES[package % MODEL_MODULE_COUNT],
                 MODEL_PARTS[(package / MODEL_MODULE_COUNT) % MODEL_PART_COUNT], package);
        model_tree_add_named(tree, name, ProjectFileKind::Directory, false);
        model_tree_add_package(tree, seed, 1000);
        model_tree_end_directory(tree);
    }
    model_tree_end_directory(tree);
    model_tree_add_named(tree, "README.md", ProjectFileKind::File, false);
}

// A pattern of at most `size_limit` bytes that `path` matches: bytes of its scored part in order,
// letters in either case.
static inline String model_pattern_of_path(uint64_t *seed, String path, uint64_t size_limit, Arena *arena) {
    uint8_t *bytes = arena_allocate(arena, size_limit, 1);
    ASSERT(bytes != nullptr);
    uint64_t size = 0;
    uint64_t start = path.size > QUICK_OPEN_SCORED_PATH_SIZE_LIMIT ? path.size - QUICK_OPEN_SCORED_PATH_SIZE_LIMIT : 0;
    uint64_t wanted_size = 1 + random_next(seed) % size_limit;
    for (uint64_t offset = start; offset < path.size && size < wanted_size; offset += 1) {
        uint64_t rest_size = path.size - offset;
        if (random_next(seed) % rest_size >= wanted_size - size + 1 && rest_size > wanted_size - size) continue;
        uint8_t byte = path.data[offset];
        if (random_next(seed) % 4 == 0 && byte >= 'a' && byte <= 'z') byte = (uint8_t)(byte - 32);
        if (random_next(seed) % 4 == 0 && byte >= 'A' && byte <= 'Z') byte = (uint8_t)(byte + 32);
        bytes[size] = byte;
        size += 1;
    }
    return {bytes, size};
}

// For searches too large for the model: true when `search` has the counts of the model, as many
// matches as the limit allows, in the order of the rows, each with a placement that has its score,
// and the first `model_match_count` of them with the score of the model.
static inline bool model_search_is_plausible(const ModelFile *model_files, uint32_t file_count, String pattern,
                                             uint32_t model_match_count, const QuickOpenSearch *search) {
    uint64_t counts[2] = {};
    uint64_t matching_counts[2] = {};
    for (uint32_t index = 0; index < file_count; index += 1) {
        counts[model_files[index].is_ignored ? 1 : 0] += 1;
        matching_counts[model_files[index].is_ignored ? 1 : 0] += model_is_match(pattern, model_files[index].path) ? 1 : 0;
    }
    uint32_t table = matching_counts[0] == 0 && matching_counts[1] > 0 ? 1 : 0;
    if (search->file_count != counts[table] || search->matching_file_count != matching_counts[table] ||
        search->is_ignored != (table == 1) ||
        search->match_count != minimum<uint64_t>(matching_counts[table], QUICK_OPEN_MATCH_LIMIT)) {
        fprintf(stderr, "pattern %.*s: %u matches of %llu in %llu model_files, the model has %llu in %llu\n",
                (int)pattern.size, (const char *)pattern.data, search->match_count,
                (unsigned long long)search->matching_file_count, (unsigned long long)search->file_count,
                (unsigned long long)matching_counts[table], (unsigned long long)counts[table]);
        return false;
    }
    for (uint32_t index = 0; index < search->match_count; index += 1) {
        const QuickOpenMatch *match = &search->matches[index];
        String path = {search->text + match->path_offset, match->path_size};
        int32_t model_score = match->score;
        bool is_right = model_placement_score(pattern, path, search->offsets + match->offsets_index) == match->score;
        if (index < model_match_count)
            is_right = is_right && model_match(pattern, path, &model_score) && model_score == match->score;
        if (index > 0) {
            const QuickOpenMatch *before = &search->matches[index - 1];
            String path_before = {search->text + before->path_offset, before->path_size};
            bool is_in_order =
                before->score > match->score ||
                (before->score == match->score &&
                 (path_before.size < path.size || (path_before.size == path.size && string_compare(path_before, path) < 0)));
            is_right = is_right && is_in_order;
        }
        if (is_right) continue;
        fprintf(stderr, "pattern %.*s, match %u: %.*s with %d is not right\n", (int)pattern.size, (const char *)pattern.data,
                index, (int)path.size, (const char *)path.data, match->score);
        return false;
    }
    return true;
}
