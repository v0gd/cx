#include "platform/platform_test.h"
#include "test_app_project_files_model.h"
#include "test_app_project_files_tree.h"

// Random trees and random changes, compared with the model after every step: a build from nothing
// and a build that takes over the previous index must both equal it.

static Arena model_arena;
static Arena scratch_arena;
static Arena tree_arena;

static ProjectFileBuildResult index_build(ProjectFileIndex *index, String root, const ProjectFileIndex *previous,
                                          const FileTreeChanges *changes, const String *requested,
                                          uint32_t requested_count) {
    static uint64_t generation = 0;
    generation += 1;
    ProjectFileChange change_items[FILE_TREE_CHANGE_LIMIT];
    ProjectFileIndexRequest request = {};
    request.project_path = root;
    request.previous = previous;
    if (changes != nullptr) {
        for (uint32_t index_in_list = 0; index_in_list < changes->count; index_in_list += 1) {
            change_items[index_in_list].directory = changes->directories[index_in_list];
            change_items[index_in_list].is_subtree_changed = false;
        }
        request.changes = change_items;
        request.change_count = changes->count;
    }
    request.requested_directories = requested;
    request.requested_directory_count = requested_count;
    request.limits = project_file_limits_default();
    request.limits.build_nanoseconds_limit = UINT64_MAX;
    request.generation = generation;
    uint64_t used_size = scratch_arena.used_size;
    ProjectFileBuildResult result = project_file_index_create(index, &request, &scratch_arena, nullptr);
    CHECK(scratch_arena.used_size == used_size);
    return result;
}

static bool index_equals_tree(const ProjectFileIndex *index, String root, const String *requested,
                              uint32_t requested_count) {
    uint64_t used_size = model_arena.used_size;
    String list_path = path_join(files.user_directory, string_literal("asked-paths"), &model_arena);
    FileModel model = file_model_create(root, requested, requested_count, list_path, &model_arena);
    bool is_equal = file_model_equals_index(&model, index);
    arena_rewind(&model_arena, used_size);
    return is_equal;
}

constexpr uint32_t REQUESTED_LIMIT = 8;

// Directories that are listed although they are ignored, as the side panel asks for them.
struct RequestedSet {
    uint8_t text[REQUESTED_LIMIT][PROJECT_FILE_PATH_SIZE_LIMIT];
    String items[REQUESTED_LIMIT];
    uint32_t count;
};

static void requested_toggle(RequestedSet *requested, String directory) {
    for (uint32_t index = 0; index < requested->count; index += 1) {
        if (!string_equals(requested->items[index], directory)) continue;
        for (uint32_t other = index + 1; other < requested->count; other += 1) {
            memcpy(requested->text[other - 1], requested->text[other], requested->items[other].size);
            requested->items[other - 1] = {requested->text[other - 1], requested->items[other].size};
        }
        requested->count -= 1;
        return;
    }
    if (requested->count == REQUESTED_LIMIT || directory.size == 0) return;
    memcpy(requested->text[requested->count], directory.data, directory.size);
    requested->items[requested->count] = {requested->text[requested->count], directory.size};
    requested->count += 1;
}

// One tree per seed: built, compared, then changed step by step. The index of each step is the
// previous index of the next. Of four trees two are work trees, one lies two directories deep in
// a work tree whose rules change without any change being reported, and one lies in none.
static void test_random_changes(uint64_t first_seed, uint32_t seed_count, uint32_t step_count) {
    Arena *arena = &tree_arena;
    RequestedSet *requested = arena_allocate_array<RequestedSet>(&files.arena, 1);
    for (uint64_t seed_index = 0; seed_index < seed_count; seed_index += 1) {
        uint64_t seed = first_seed + seed_index * 7919;
        requested->count = 0;
        StringBuilder name = string_builder_create(64, arena);
        string_builder_append(&name, string_literal("changes"));
        string_builder_append_uint64(&name, first_seed);
        string_builder_append_byte(&name, '-');
        string_builder_append_uint64(&name, seed_index);
        String outer = path_join(files.directory, string_builder_string(&name), arena);
        String root = outer;
        bool has_repository = seed_index % 4 < 2;
        bool has_outer_repository = seed_index % 4 == 2;
        if (has_outer_repository) {
            root = path_join(outer, string_literal("in/side"), arena);
            CHECK(mkdir(string_to_c_string(outer, arena), 0755) == 0);
            CHECK(mkdir(string_to_c_string(path_join(outer, string_literal("in"), arena), arena), 0755) == 0);
            test_git_run(arena, outer, "git init -q .");
        }
        file_tree_create(root, &seed, 60 + (uint32_t)(random_next(&seed) % 120), has_repository, arena);

        ProjectFileIndex previous = {};
        CHECK(index_build(&previous, root, nullptr, nullptr, nullptr, 0) == ProjectFileBuildResult::Built);
        bool is_equal = index_equals_tree(&previous, root, nullptr, 0);
        CHECK(is_equal);
        if (!is_equal) fprintf(stderr, "seed index %llu, first build\n", (unsigned long long)seed_index);
        CHECK(previous.has_ignore_rules == has_repository || has_outer_repository);

        for (uint32_t step = 0; step < step_count && is_equal; step += 1) {
            uint64_t tree_used_size = arena->used_size;
            FileTreeChanges changes = {};
            uint64_t operation_count = random_next(&seed) % 5;
            for (uint64_t operation = 0; operation < operation_count; operation += 1)
                file_tree_change(root, &seed, has_repository, &changes, arena);
            if (random_next(&seed) % 3 == 0) requested_toggle(requested, file_tree_pick_directory(root, &seed, arena));
            if (has_outer_repository && random_next(&seed) % 3 == 0) {
                const char *const rule_files[] = {".gitignore", "in/.gitignore", ".git/info/exclude"};
                file_tree_write_patterns(path_join(outer, string_from_c_string(rule_files[random_next(&seed) % 3]), arena),
                                         &seed, arena);
            }

            ProjectFileIndex fresh = {};
            ProjectFileIndex reused = {};
            CHECK(index_build(&fresh, root, nullptr, nullptr, requested->items, requested->count) ==
                  ProjectFileBuildResult::Built);
            ProjectFileBuildResult result =
                index_build(&reused, root, &previous, &changes, requested->items, requested->count);
            CHECK(result == ProjectFileBuildResult::Built || result == ProjectFileBuildResult::Unchanged);
            const ProjectFileIndex *current = result == ProjectFileBuildResult::Built ? &reused : &previous;
            bool is_reuse_equal = file_index_equals_index(current, &fresh);
            bool is_fresh_equal = index_equals_tree(&fresh, root, requested->items, requested->count);
            CHECK(is_reuse_equal);
            CHECK(is_fresh_equal);
            is_equal = is_reuse_equal && is_fresh_equal;
            if (!is_equal) {
                fprintf(stderr, "seed %llu, seed index %llu, step %u, %s; the changed directories:\n",
                        (unsigned long long)first_seed, (unsigned long long)seed_index, step,
                        is_fresh_equal ? "the build that reuses differs" : "the build from nothing differs");
                for (uint32_t index = 0; index < changes.count; index += 1) {
                    fprintf(stderr, "  '%.*s'\n", (int)changes.directories[index].size,
                            (const char *)changes.directories[index].data);
                }
                if (!is_reuse_equal) index_equals_tree(current, root, requested->items, requested->count);
            }
            if (result == ProjectFileBuildResult::Built) {
                project_file_index_destroy(&previous);
                previous = reused;
            }
            project_file_index_destroy(&fresh);
            arena_rewind(arena, tree_used_size);
        }
        project_file_index_destroy(&previous);
        arena_rewind(arena, 0);
    }
}

int main() {
    app_tests_begin();
    test_git_environment_set(files.user_directory);
    model_arena = arena_create(512ull << 20);
    scratch_arena = arena_create(16ull << 20);
    tree_arena = arena_create(64ull << 20);
    test_random_changes(0x51DE, 12, 24);
    arena_destroy(&tree_arena);
    arena_destroy(&scratch_arena);
    arena_destroy(&model_arena);
    test_files_end(&files);
    return test_finish("app_project_files_model");
}
