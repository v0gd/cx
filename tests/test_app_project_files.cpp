#include <dirent.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

#include "app/project_files.h"
#include "app_test_helpers.h"
#include "platform/platform_test.h"
#include "test_git_fixture.h"

// The oracle is a model: the test lists the tree itself with opendir and lstat, asks the git
// program which paths are ignored, and compares entry by entry.

constexpr uint32_t MODEL_ENTRY_LIMIT = 1u << 16;

struct ModelEntry {
    String path;   // relative to the project directory
    String name;
    ProjectFileKind kind;
    uint32_t depth;
    uint32_t parent_index;
    uint32_t end_index;
    bool is_ignored;
    bool is_listed;
};

struct Model {
    ModelEntry *entries;
    uint32_t count;
};

static Arena model_arena;

static int32_t model_compare(const ModelEntry *a, const ModelEntry *b) {
    bool a_is_directory = a->kind == ProjectFileKind::Directory;
    bool b_is_directory = b->kind == ProjectFileKind::Directory;
    if (a_is_directory != b_is_directory) return a_is_directory ? -1 : 1;
    for (uint64_t offset = 0; offset < a->name.size && offset < b->name.size; offset += 1) {
        uint8_t a_byte = a->name.data[offset];
        uint8_t b_byte = b->name.data[offset];
        if (a_byte >= 'A' && a_byte <= 'Z') a_byte = (uint8_t)(a_byte + 32);
        if (b_byte >= 'A' && b_byte <= 'Z') b_byte = (uint8_t)(b_byte + 32);
        if (a_byte != b_byte) return a_byte < b_byte ? -1 : 1;
    }
    if (a->name.size != b->name.size) return a->name.size < b->name.size ? -1 : 1;
    return memcmp(a->name.data, b->name.data, a->name.size);
}

// Appends everything below the directory `entry_index`, whatever is ignored.
static void model_list(Model *model, String project_path, uint32_t entry_index) {
    Arena *arena = &model_arena;
    String directory_path = project_path;
    if (model->entries[entry_index].path.size > 0)
        directory_path = path_join(project_path, model->entries[entry_index].path, arena);
    DIR *directory = opendir(string_to_c_string(directory_path, arena));
    if (directory == nullptr) return;
    constexpr uint32_t CHILD_LIMIT = 1024;
    ModelEntry *children = arena_allocate_array<ModelEntry>(arena, CHILD_LIMIT);
    uint32_t child_count = 0;
    for (const struct dirent *entry = readdir(directory); entry != nullptr; entry = readdir(directory)) {
        String name = string_copy(string_from_c_string(entry->d_name), arena);
        if (string_equals(name, string_literal(".")) || string_equals(name, string_literal("..")) ||
            string_equals(name, string_literal(".git"))) {
            continue;
        }
        ASSERT(child_count < CHILD_LIMIT);
        ModelEntry *child = &children[child_count];
        struct stat status;
        if (lstat(string_to_c_string(path_join(directory_path, name, arena), arena), &status) != 0) continue;
        child->name = name;
        child->kind = S_ISDIR(status.st_mode)
                          ? ProjectFileKind::Directory
                          : (S_ISLNK(status.st_mode) ? ProjectFileKind::SymbolicLink : ProjectFileKind::File);
        uint32_t position = child_count;
        ModelEntry inserted = *child;
        while (position > 0 && model_compare(&inserted, &children[position - 1]) < 0) {
            children[position] = children[position - 1];
            position -= 1;
        }
        children[position] = inserted;
        child_count += 1;
    }
    closedir(directory);
    for (uint32_t index = 0; index < child_count; index += 1) {
        ASSERT(model->count < MODEL_ENTRY_LIMIT);
        uint32_t child_index = model->count;
        ModelEntry *child = &model->entries[child_index];
        model->count += 1;
        *child = children[index];
        const ModelEntry *parent = &model->entries[entry_index];
        child->path = parent->path.size > 0 ? path_join(parent->path, child->name, arena) : child->name;
        child->depth = parent->depth + 1;
        child->parent_index = entry_index;
        child->is_listed = child->kind == ProjectFileKind::Directory;
        if (child->kind == ProjectFileKind::Directory) model_list(model, project_path, child_index);
        model->entries[child_index].end_index = model->count;
    }
}

static bool model_is_requested(String path, const String *requested, uint32_t requested_count) {
    for (uint32_t index = 0; index < requested_count; index += 1) {
        if (string_equals(requested[index], path)) return true;
    }
    return false;
}

// Asks git which of the model's paths are ignored and takes out what lies below an ignored
// directory that is not requested. Without a work tree nothing is ignored.
static void model_apply_ignore(Model *model, String project_path, String work_tree_path, const String *requested,
                               uint32_t requested_count) {
    Arena *arena = &model_arena;
    if (work_tree_path.size > 0 && model->count > 1) {
        String prefix = path_relative_to(work_tree_path, project_path);
        StringBuilder paths = string_builder_create(8ull << 20, arena);
        for (uint32_t index = 1; index < model->count; index += 1) {
            if (prefix.size > 0) {
                string_builder_append(&paths, prefix);
                string_builder_append_byte(&paths, '/');
            }
            string_builder_append(&paths, model->entries[index].path);
            string_builder_append_byte(&paths, 0);
        }
        CHECK(!paths.is_truncated);
        String list_path = path_join(files.user_directory, string_literal("check-ignore-paths"), arena);
        CHECK(test_file_write(list_path, string_builder_string(&paths)));
        StringBuilder command = string_builder_create(4096, arena);
        string_builder_append(&command, string_literal("git check-ignore -z --stdin --no-index < '"));
        string_builder_append(&command, list_path);
        string_builder_append(&command, string_literal("'"));
        String output = {};
        int32_t status = test_git_command_run(arena, work_tree_path, string_builder_string(&command), 8ull << 20, &output);
        CHECK(status == 0 || status == 1);
        uint64_t offset = 0;
        uint32_t index = 1;
        while (offset < output.size) {
            uint64_t end_offset = string_find_byte(output, 0, offset);
            String ignored = string_slice(output, offset + (prefix.size > 0 ? prefix.size + 1 : 0), end_offset);
            // git answers in the order of the questions.
            while (index < model->count && !string_equals(model->entries[index].path, ignored)) index += 1;
            CHECK(index < model->count);
            if (index < model->count) model->entries[index].is_ignored = true;
            offset = end_offset + 1;
        }
    }
    uint32_t kept_count = 0;
    uint32_t *kept_indices = arena_allocate_array<uint32_t>(arena, model->count);
    for (uint32_t index = 0; index < model->count;) {
        ModelEntry *entry = &model->entries[index];
        uint32_t next_index = index + 1;
        if (entry->kind == ProjectFileKind::Directory && entry->is_ignored) {
            entry->is_listed = model_is_requested(entry->path, requested, requested_count);
            if (!entry->is_listed) next_index = entry->end_index;
        }
        kept_indices[index] = kept_count;
        ModelEntry kept = *entry;
        if (index > 0) kept.parent_index = kept_indices[entry->parent_index];
        model->entries[kept_count] = kept;
        kept_count += 1;
        index = next_index;
    }
    model->count = kept_count;
    for (uint32_t index = model->count; index > 0; index -= 1) {
        ModelEntry *entry = &model->entries[index - 1];
        entry->end_index = index;
        while (entry->end_index < model->count && model->entries[entry->end_index].depth > entry->depth) {
            entry->end_index = model->entries[entry->end_index].end_index;
        }
    }
}

static Model model_create(String project_path, String work_tree_path, const String *requested, uint32_t requested_count) {
    Model model = {};
    model.entries = arena_allocate_array<ModelEntry>(&model_arena, MODEL_ENTRY_LIMIT);
    model.count = 1;
    model.entries[0].kind = ProjectFileKind::Directory;
    model.entries[0].parent_index = INVALID_INDEX;
    model.entries[0].is_listed = true;
    model_list(&model, project_path, 0);
    model.entries[0].end_index = model.count;
    model_apply_ignore(&model, project_path, work_tree_path, requested, requested_count);
    return model;
}

static bool index_equals_model(const ProjectFileIndex *index, const Model *model) {
    if (index->entry_count != model->count) {
        fprintf(stderr, "the index has %u entries, the model %u\n", index->entry_count, model->count);
        return false;
    }
    uint32_t directory_count = 0;
    uint8_t path[PROJECT_FILE_PATH_SIZE_LIMIT];
    for (uint32_t entry_index = 0; entry_index < model->count; entry_index += 1) {
        const ModelEntry *expected = &model->entries[entry_index];
        const ProjectFileEntry *entry = &index->entries[entry_index];
        bool is_directory = expected->kind == ProjectFileKind::Directory;
        directory_count += is_directory ? 1 : 0;
        uint64_t path_size = 0;
        bool is_equal = project_file_index_path(index, entry_index, path, sizeof(path), &path_size) &&
                        string_equals({path, path_size}, expected->path) &&
                        string_equals(project_file_index_name(index, entry_index), expected->name) &&
                        entry->kind == expected->kind && entry->depth == expected->depth &&
                        entry->parent_index == expected->parent_index && entry->end_index == expected->end_index &&
                        entry->is_ignored == expected->is_ignored && entry->is_listed == expected->is_listed &&
                        !entry->is_truncated && !entry->is_unreadable;
        is_equal = is_equal && project_file_index_find(index, expected->path) == entry_index;
        uint32_t first_child = expected->end_index > entry_index + 1 ? entry_index + 1 : INVALID_INDEX;
        uint32_t next_sibling = INVALID_INDEX;
        if (entry_index > 0 && expected->end_index < model->entries[expected->parent_index].end_index) {
            next_sibling = expected->end_index;
        }
        is_equal = is_equal && project_file_index_first_child(index, entry_index) == first_child &&
                   project_file_index_next_sibling(index, entry_index) == next_sibling;
        if (!is_equal) {
            fprintf(stderr, "entry %u differs: the index has '%.*s', the model '%.*s'\n", entry_index, (int)path_size,
                    (const char *)path, (int)expected->path.size, (const char *)expected->path.data);
            return false;
        }
    }
    return index->directory_count == directory_count && index->is_complete && !index->is_truncated;
}

// Two builds of the same tree hold the same bytes.
static bool index_equals_index(const ProjectFileIndex *a, const ProjectFileIndex *b) {
    return a->entry_count == b->entry_count && a->names_size == b->names_size && a->directory_count == b->directory_count &&
           a->is_complete == b->is_complete && a->is_truncated == b->is_truncated &&
           a->has_ignore_rules == b->has_ignore_rules && a->ignore_fingerprint == b->ignore_fingerprint &&
           a->ignore_file_count == b->ignore_file_count &&
           memcmp((const void *)a->entries, (const void *)b->entries, a->entry_count * sizeof(ProjectFileEntry)) == 0 &&
           memcmp(a->names, b->names, a->names_size) == 0 &&
           memcmp((const void *)a->ignore_files, (const void *)b->ignore_files,
                  a->ignore_file_count * sizeof(ProjectFileIgnoreFile)) == 0;
}

// What holds for every index, whatever was cut from it.
static bool index_is_valid(const ProjectFileIndex *index) {
    if (index->entry_count == 0) return false;
    const ProjectFileEntry *root = &index->entries[0];
    bool is_valid = root->parent_index == INVALID_INDEX && root->depth == 0 && root->end_index == index->entry_count &&
                    root->name_size == 0 && root->kind == ProjectFileKind::Directory && !root->is_ignored;
    uint32_t last_child_at_depth[PROJECT_FILE_DEPTH_LIMIT + 2];
    uint32_t directory_count = 1;
    uint64_t names_end = 0;
    bool has_truncated_entry = root->is_truncated;
    for (uint32_t entry_index = 1; entry_index < index->entry_count && is_valid; entry_index += 1) {
        const ProjectFileEntry *entry = &index->entries[entry_index];
        is_valid = entry->parent_index < entry_index && entry->end_index > entry_index && entry->name_size > 0 &&
                   entry->name_offset == names_end;
        if (!is_valid) break;
        const ProjectFileEntry *parent = &index->entries[entry->parent_index];
        bool is_directory = entry->kind == ProjectFileKind::Directory;
        is_valid = entry->end_index <= parent->end_index && entry->depth == parent->depth + 1 &&
                   entry->depth <= PROJECT_FILE_DEPTH_LIMIT && parent->kind == ProjectFileKind::Directory &&
                   parent->is_listed && (!parent->is_ignored || entry->is_ignored);
        if (!is_directory) is_valid = is_valid && !entry->is_listed && !entry->is_truncated && !entry->is_unreadable;
        if (!entry->is_listed) is_valid = is_valid && entry->end_index == entry_index + 1;
        bool is_first_child = entry_index == entry->parent_index + 1;
        if (!is_first_child && is_valid) {
            ModelEntry before = {};
            ModelEntry here = {};
            uint32_t before_index = last_child_at_depth[entry->depth];
            before.name = project_file_index_name(index, before_index);
            before.kind = index->entries[before_index].kind;
            here.name = project_file_index_name(index, entry_index);
            here.kind = entry->kind;
            is_valid = index->entries[before_index].end_index == entry_index && model_compare(&before, &here) < 0;
        }
        last_child_at_depth[entry->depth] = entry_index;
        names_end += entry->name_size;
        directory_count += is_directory ? 1 : 0;
        has_truncated_entry = has_truncated_entry || entry->is_truncated;
    }
    return is_valid && names_end == index->names_size && directory_count == index->directory_count &&
           has_truncated_entry == index->is_truncated;
}

// Every directory of the index that claims to be whole has what the model has.
static bool index_is_part_of_model(const ProjectFileIndex *index, const Model *model) {
    uint8_t path[PROJECT_FILE_PATH_SIZE_LIMIT];
    for (uint32_t entry_index = 0; entry_index < index->entry_count; entry_index += 1) {
        const ProjectFileEntry *entry = &index->entries[entry_index];
        uint64_t path_size = 0;
        if (!project_file_index_path(index, entry_index, path, sizeof(path), &path_size)) return false;
        uint32_t model_index = 0;
        while (model_index < model->count && !string_equals(model->entries[model_index].path, {path, path_size}))
            model_index += 1;
        if (model_index == model->count || model->entries[model_index].kind != entry->kind) return false;
        if (!entry->is_listed || entry->is_truncated) continue;
        uint32_t child_count = 0;
        uint32_t model_child_count = 0;
        for (uint32_t child = project_file_index_first_child(index, entry_index); child != INVALID_INDEX;
             child = project_file_index_next_sibling(index, child)) {
            child_count += 1;
        }
        for (uint32_t child = model_index + 1; child < model->entries[model_index].end_index;
             child = model->entries[child].end_index) {
            model_child_count += 1;
        }
        if (child_count != model_child_count) return false;
    }
    return true;
}

static Arena scratch_arena;
static Arena tree_arena;

static ProjectFileBuildResult build(ProjectFileIndex *index, String project_path, const ProjectFileIndex *previous,
                                    const ProjectFileChange *changes, uint32_t change_count, const String *requested,
                                    uint32_t requested_count, const ProjectFileLimits *limits) {
    static uint64_t generation = 0;
    generation += 1;
    ProjectFileIndexRequest request = {};
    request.project_path = project_path;
    request.previous = previous;
    request.changes = changes;
    request.change_count = change_count;
    request.requested_directories = requested;
    request.requested_directory_count = requested_count;
    request.limits = limits != nullptr ? *limits : project_file_limits_default();
    // Only a test of the build time limit lets the clock end a build.
    if (limits == nullptr) request.limits.build_nanoseconds_limit = UINT64_MAX;
    request.generation = generation;
    uint64_t used_size = scratch_arena.used_size;
    ProjectFileBuildResult result = project_file_index_create(index, &request, &scratch_arena, nullptr);
    CHECK(scratch_arena.used_size == used_size);
    CHECK(result == ProjectFileBuildResult::Built || index->entries == nullptr);
    return result;
}

static const char *const TREE_NAMES[] = {
    "plain",
    "with space",
    "caf\xC3\xA9",
    "cafe\xCC\x81",
    "\xC3\xBC"
    "ber",
    "u\xCC\x88nter",
    "new\nline",
    "\xFF\xFE"
    "bad",
    "Case",
    "case",
    ".hidden",
    "UPPER",
    "lower",
    "a",
    "B",
    "-dash",
    "*star",
    "[bracket]",
    "~tilde",
    "#hash",
    ".gitkeep",
    "name.log",
    "build",
    "tmp",
    "x.o",
    "\xE6\x97\xA5\xE6\x9C\xAC",
    "it's",
    "semi;colon",
};
constexpr uint32_t TREE_NAME_COUNT = sizeof(TREE_NAMES) / sizeof(TREE_NAMES[0]);

// The directories of a random tree, as paths relative to its root, for picking a place at random.
struct Tree {
    String root;
    String directories[4096];
    uint32_t directory_count;
};

static String tree_random_name(uint64_t *seed, Arena *arena) {
    StringBuilder name = string_builder_create(64, arena);
    string_builder_append(&name, string_from_c_string(TREE_NAMES[random_next(seed) % TREE_NAME_COUNT]));
    if (random_next(seed) % 3 != 0) string_builder_append_uint64(&name, random_next(seed) % 20);
    return string_builder_string(&name);
}

static String tree_path(const Tree *tree, String relative_path, Arena *arena) {
    return relative_path.size > 0 ? path_join(tree->root, relative_path, arena) : tree->root;
}

static String tree_child_path(String directory, String name, Arena *arena) {
    return directory.size > 0 ? path_join(directory, name, arena) : string_copy(name, arena);
}

// A file beside the root of the tree, written when it is asked for: what a link out of the project
// leads to. It lies inside the directory of the test, so that nothing done through such a link leaves it.
static const char *tree_outside_file_path(const Tree *tree, Arena *arena) {
    StringBuilder path = string_builder_create(tree->root.size + 16, arena);
    string_builder_append(&path, tree->root);
    string_builder_append(&path, string_literal(".outside"));
    String outside_path = string_builder_string(&path);
    test_file_write(outside_path, string_literal("outside\n"));
    return string_to_c_string(outside_path, arena);
}

// Adds one entry at a random place: a directory, a file, or a symbolic link to a file, to a
// directory, to its own parent or to nothing. Returns the directory that changed.
static String tree_add_entry(Tree *tree, uint64_t *seed, Arena *arena) {
    String directory = tree->directories[random_next(seed) % tree->directory_count];
    String relative_path = tree_child_path(directory, tree_random_name(seed, arena), arena);
    const char *path = (const char *)tree_path(tree, relative_path, arena).data;
    uint64_t choice = random_next(seed) % 16;
    if (choice < 5) {
        if (mkdir(path, 0755) == 0 && tree->directory_count < 4096) {
            tree->directories[tree->directory_count] = relative_path;
            tree->directory_count += 1;
        }
    } else if (choice < 12) {
        test_file_write({(const uint8_t *)path, strlen(path)}, string_literal("content\n"));
    } else if (choice == 12) {
        symlink("..", path);
    } else if (choice == 13) {
        symlink("nothing-there", path);
    } else {
        const char *target =
            (const char *)tree_path(tree, tree->directories[random_next(seed) % tree->directory_count], arena).data;
        symlink(choice == 14 ? target : tree_outside_file_path(tree, arena), path);
    }
    return directory;
}

static void tree_create(Tree *tree, String root, uint64_t *seed, uint32_t entry_count, Arena *arena) {
    *tree = {};
    tree->root = root;
    // A link of the tree may lead to the directory above the root and to a file beside it: both
    // must lie in a directory of the test.
    bool is_root_below_test_directory = test_path_is_inside_test_directory(path_directory(root));
    CHECK(is_root_below_test_directory);
    if (!is_root_below_test_directory) return;
    mkdir((const char *)root.data, 0755);
    tree->directory_count = 1;
    for (uint32_t index = 0; index < entry_count; index += 1) tree_add_entry(tree, seed, arena);
}

static void test_names() {
    // What the volume takes of the hard names: the model and the index must agree on all of it.
    Tree *tree = arena_allocate_array<Tree>(&files.arena, 1);
    String root = test_path(&files, "names");
    mkdir((const char *)root.data, 0755);
    tree->root = root;
    for (uint32_t index = 0; index < TREE_NAME_COUNT; index += 1) {
        String name = string_from_c_string(TREE_NAMES[index]);
        const char *path = (const char *)tree_path(tree, name, &files.arena).data;
        if (index % 2 == 0) {
            mkdir(path, 0755);
        } else {
            test_file_write({(const uint8_t *)path, strlen(path)}, string_literal("x"));
        }
    }
    CHECK(mkdir((const char *)test_path(&files, "names/empty").data, 0755) == 0);
    CHECK(mkdir((const char *)test_path(&files, "names/.git").data, 0755) == 0);
    CHECK(test_file_write(test_path(&files, "names/.git/HEAD"), string_literal("not a repository\n")));
    CHECK(symlink("empty", (const char *)test_path(&files, "names/link to directory").data) == 0);
    CHECK(symlink("a", (const char *)test_path(&files, "names/link to file").data) == 0);
    CHECK(symlink("gone", (const char *)test_path(&files, "names/link to nothing").data) == 0);
    CHECK(symlink(".", (const char *)test_path(&files, "names/empty/link to parent").data) == 0);

    ProjectFileIndex index = {};
    CHECK(build(&index, root, nullptr, nullptr, 0, nullptr, 0, nullptr) == ProjectFileBuildResult::Built);
    Model model = model_create(root, {}, nullptr, 0);
    CHECK(model.count > 20);
    CHECK(index_equals_model(&index, &model));
    CHECK(!index.has_ignore_rules && index.generation != 0);
    CHECK(project_file_index_find(&index, string_literal(".git")) == INVALID_INDEX);
    CHECK(project_file_index_find(&index, string_literal("")) == PROJECT_FILE_ROOT_INDEX);
    CHECK(project_file_index_find(&index, string_literal("empty/")) == INVALID_INDEX);
    CHECK(project_file_index_find(&index, string_literal("/empty")) == INVALID_INDEX);
    CHECK(project_file_index_find(&index, string_literal("EMPTY")) == INVALID_INDEX);
    uint32_t link = project_file_index_find(&index, string_literal("empty/link to parent"));
    CHECK(link != INVALID_INDEX && index.entries[link].kind == ProjectFileKind::SymbolicLink &&
          index.entries[link].depth == 2);
    CHECK(project_file_index_find(&index, string_literal("empty/link to parent/empty")) == INVALID_INDEX);
    uint8_t small[4];
    uint64_t path_size = 0;
    CHECK(!project_file_index_path(&index, link, small, sizeof(small), &path_size));
    CHECK(project_file_index_path(&index, PROJECT_FILE_ROOT_INDEX, small, 0, &path_size) && path_size == 0);
    project_file_index_destroy(&index);
    project_file_index_destroy(&index);
    CHECK(index.entries == nullptr && index.arena.memory == nullptr);
}

static void test_random_trees() {
    for (uint64_t round = 0; round < 6; round += 1) {
        uint64_t seed = 0xF11E5 + round;
        uint64_t used_size = model_arena.used_size;
        Tree *tree = arena_allocate_array<Tree>(&model_arena, 1);
        StringBuilder name = string_builder_create(32, &model_arena);
        string_builder_append(&name, string_literal("random"));
        string_builder_append_uint64(&name, round);
        String root = path_join(files.directory, string_builder_string(&name), &model_arena);
        tree_create(tree, root, &seed, 40 + (uint32_t)round * 120, &model_arena);
        ProjectFileIndex index = {};
        CHECK(build(&index, root, nullptr, nullptr, 0, nullptr, 0, nullptr) == ProjectFileBuildResult::Built);
        Model model = model_create(root, {}, nullptr, 0);
        CHECK(index_equals_model(&index, &model));
        ProjectFileIndex second = {};
        CHECK(build(&second, root, nullptr, nullptr, 0, nullptr, 0, nullptr) == ProjectFileBuildResult::Built);
        CHECK(index_equals_index(&index, &second) && second.generation > index.generation);
        project_file_index_destroy(&second);
        project_file_index_destroy(&index);
        arena_rewind(&model_arena, used_size);
    }
}

static const char *const IGNORE_PATTERNS[] = {
    "*.log",    "build*/", "!build3/",   "/tmp*", "x.o*",        "!x.o5",  "plain1/",  "case*",    "**/lower*",
    "a",        "!a",      "name.log1?", "[Bb]*", "with space*", "#hash*", "\\#hash*", "*star*",   "UPPER*/",
    ".hidden*", "tmp*/**", "~tilde*",    "/B*",   "it's*",       "!*.log", "plain*/",  "!plain2/", "*1",
};
constexpr uint32_t IGNORE_PATTERN_COUNT = sizeof(IGNORE_PATTERNS) / sizeof(IGNORE_PATTERNS[0]);

static void tree_write_ignore_file(const Tree *tree, String relative_path, uint64_t *seed, Arena *arena) {
    StringBuilder content = string_builder_create(1024, arena);
    uint64_t pattern_count = 1 + random_next(seed) % 5;
    for (uint64_t index = 0; index < pattern_count; index += 1) {
        string_builder_append(&content, string_from_c_string(IGNORE_PATTERNS[random_next(seed) % IGNORE_PATTERN_COUNT]));
        string_builder_append_byte(&content, '\n');
    }
    CHECK(test_file_write(tree_path(tree, relative_path, arena), string_builder_string(&content)));
}

// A tree in a fixture repository with .gitignore files at several levels and info/exclude.
static void tree_create_repository(Tree *tree, String root, uint64_t *seed, uint32_t entry_count, Arena *arena) {
    tree_create(tree, root, seed, entry_count, arena);
    test_git_run(arena, root, "git init -q .");
    tree_write_ignore_file(tree, string_literal(".gitignore"), seed, arena);
    tree_write_ignore_file(tree, string_literal(".git/info/exclude"), seed, arena);
    for (uint32_t index = 0; index < tree->directory_count / 6; index += 1) {
        String directory = tree->directories[random_next(seed) % tree->directory_count];
        tree_write_ignore_file(tree, tree_child_path(directory, string_literal(".gitignore"), arena), seed, arena);
    }
}

static String numbered_path(const char *name, uint64_t number, Arena *arena) {
    StringBuilder path = string_builder_create(files.directory.size + 64, arena);
    string_builder_append(&path, files.directory);
    string_builder_append_byte(&path, '/');
    string_builder_append(&path, string_from_c_string(name));
    string_builder_append_uint64(&path, number);
    string_builder_append_byte(&path, 0);
    return {path.data, path.size - 1};
}

static void test_ignore_rules() {
    uint32_t ignored_count = 0;
    uint32_t requested_listed_count = 0;
    for (uint64_t round = 0; round < 6; round += 1) {
        uint64_t seed = 0x16A0E + round;
        uint64_t used_size = model_arena.used_size;
        Arena *arena = &model_arena;
        Tree *tree = arena_allocate_array<Tree>(arena, 1);
        String root = numbered_path("repository", round, arena);
        tree_create_repository(tree, root, &seed, 150 + (uint32_t)round * 80, arena);

        ProjectFileIndex index = {};
        CHECK(build(&index, root, nullptr, nullptr, 0, nullptr, 0, nullptr) == ProjectFileBuildResult::Built);
        Model model = model_create(root, root, nullptr, 0);
        CHECK(index_equals_model(&index, &model));
        CHECK(index.has_ignore_rules && !index.is_ignore_truncated && index.ignore_file_count > 0);

        // Ignored directories are listed on request, each on its own.
        String requested[4];
        uint32_t requested_count = 0;
        for (uint32_t entry_index = 0; entry_index < model.count; entry_index += 1) {
            const ModelEntry *entry = &model.entries[entry_index];
            ignored_count += entry->is_ignored ? 1 : 0;
            if (entry->kind == ProjectFileKind::Directory && entry->is_ignored && requested_count < 3) {
                requested[requested_count] = entry->path;
                requested_count += 1;
            }
        }
        requested[requested_count] = string_literal("no/such directory");
        requested_count += 1;
        ProjectFileIndex with_requested = {};
        CHECK(build(&with_requested, root, nullptr, nullptr, 0, requested, requested_count, nullptr) ==
              ProjectFileBuildResult::Built);
        Model requested_model = model_create(root, root, requested, requested_count);
        CHECK(index_equals_model(&with_requested, &requested_model));
        requested_listed_count += with_requested.entry_count - index.entry_count;
        // The same from the index without them, and back.
        ProjectFileIndex reused = {};
        CHECK(build(&reused, root, &index, nullptr, 0, requested, requested_count, nullptr) ==
              ProjectFileBuildResult::Built);
        CHECK(index_equals_index(&reused, &with_requested));
        project_file_index_destroy(&reused);
        CHECK(build(&reused, root, &with_requested, nullptr, 0, nullptr, 0, nullptr) == ProjectFileBuildResult::Built);
        CHECK(index_equals_index(&reused, &index));
        project_file_index_destroy(&reused);
        CHECK(build(&reused, root, &with_requested, nullptr, 0, requested, requested_count, nullptr) ==
              ProjectFileBuildResult::Unchanged);
        project_file_index_destroy(&with_requested);

        // A project directory below the work tree: the rules above it apply.
        for (uint32_t pick = 0; pick < 3; pick += 1) {
            uint32_t entry_index = 1 + (uint32_t)(random_next(&seed) % (model.count - 1));
            const ModelEntry *entry = &model.entries[entry_index];
            if (entry->kind != ProjectFileKind::Directory || entry->is_ignored) continue;
            String project = path_join(root, entry->path, arena);
            ProjectFileIndex below = {};
            CHECK(build(&below, project, nullptr, nullptr, 0, nullptr, 0, nullptr) == ProjectFileBuildResult::Built);
            Model below_model = model_create(project, root, nullptr, 0);
            CHECK(index_equals_model(&below, &below_model));
            CHECK(below.has_ignore_rules);
            project_file_index_destroy(&below);
        }
        project_file_index_destroy(&index);
        arena_rewind(arena, used_size);
    }
    CHECK(ignored_count > 100 && requested_listed_count > 10);
}

static void test_ignored_project_directory() {
    Arena *arena = &files.arena;
    String root = test_path(&files, "ignored-project");
    CHECK(mkdir((const char *)root.data, 0755) == 0);
    test_git_run(arena, root, "git init -q . && mkdir -p out/deep kept && touch out/a.log out/deep/b kept/c.log");
    CHECK(test_file_write(path_join(root, string_literal(".gitignore"), arena), string_literal("out/\n*.log\n")));
    // Opened as a project, an ignored directory shows its files like a directory outside a repository.
    String project = path_join(root, string_literal("out"), arena);
    ProjectFileIndex index = {};
    CHECK(build(&index, project, nullptr, nullptr, 0, nullptr, 0, nullptr) == ProjectFileBuildResult::Built);
    Model model = model_create(project, {}, nullptr, 0);
    CHECK(index_equals_model(&index, &model) && index.entry_count == 4 && !index.has_ignore_rules);
    project_file_index_destroy(&index);
    project = path_join(root, string_literal("kept"), arena);
    CHECK(build(&index, project, nullptr, nullptr, 0, nullptr, 0, nullptr) == ProjectFileBuildResult::Built);
    CHECK(index.entry_count == 2 && index.has_ignore_rules && index.entries[1].is_ignored);
    project_file_index_destroy(&index);

    // A name that git compares in its precomposed form.
    CHECK(test_file_write(path_join(root, string_literal(".gitignore"), arena), string_literal("caf\xC3\xA9*\n")));
    CHECK(test_file_write(path_join(root, string_literal("cafe\xCC\x81-decomposed"), arena), string_literal("x")));
    CHECK(build(&index, root, nullptr, nullptr, 0, nullptr, 0, nullptr) == ProjectFileBuildResult::Built);
    String status = test_git_run(arena, root, "git status --porcelain --ignored -z");
    bool is_ignored_by_git = string_find(status, string_literal("!! \"caf"), 0) != INVALID_OFFSET ||
                             string_find(status, string_literal("!! caf"), 0) != INVALID_OFFSET;
    bool is_found = false;
    for (uint32_t entry_index = 1; entry_index < index.entry_count; entry_index += 1) {
        if (!string_ends_with(project_file_index_name(&index, entry_index), string_literal("-decomposed"))) continue;
        is_found = true;
        CHECK(index.entries[entry_index].is_ignored == is_ignored_by_git);
    }
    CHECK(is_found && is_ignored_by_git);
    project_file_index_destroy(&index);
}

// Every entry is ignored exactly when git says so in the innermost of `work_trees` (relative to
// the project directory, outermost first; an empty one is the project directory) that it lies below.
static bool index_follows_work_trees(const ProjectFileIndex *index, String root, const String *work_trees,
                                     uint32_t work_tree_count) {
    Arena *arena = &model_arena;
    uint64_t used_size = arena->used_size;
    uint8_t path_bytes[PROJECT_FILE_PATH_SIZE_LIMIT];
    bool is_following = true;
    for (uint32_t entry_index = 1; entry_index < index->entry_count; entry_index += 1) {
        uint64_t path_size = 0;
        project_file_index_path(index, entry_index, path_bytes, sizeof(path_bytes), &path_size);
        String path = {path_bytes, path_size};
        bool has_work_tree = false;
        String work_tree = {};
        for (uint32_t which = 0; which < work_tree_count; which += 1) {
            bool is_below = work_trees[which].size == 0 ||
                            (path_is_inside(work_trees[which], path) && path.size > work_trees[which].size);
            if (!is_below) continue;
            has_work_tree = true;
            work_tree = work_trees[which];
        }
        bool is_ignored = false;
        if (has_work_tree) {
            String directory = work_tree.size > 0 ? path_join(root, work_tree, arena) : root;
            String below = work_tree.size > 0 ? path_relative_to(work_tree, path) : path;
            int32_t status = test_git_status(arena, directory, "git check-ignore -q --no-index '%.*s'", (int)below.size,
                                             (const char *)below.data);
            CHECK(status == 0 || status == 1);
            is_ignored = status == 0;
        }
        if (index->entries[entry_index].is_ignored != is_ignored) {
            fprintf(stderr, "'%.*s' is %signored in the index\n", (int)path.size, (const char *)path.data,
                    is_ignored ? "not " : "");
            is_following = false;
        }
        arena_rewind(arena, used_size);
    }
    return is_following;
}

static void test_nested_work_trees() {
    Arena *arena = &tree_arena;
    String root = numbered_path("nested", 0, arena);
    test_git_run(arena, files.directory,
                 "mkdir -p nested0/vendor/lib/sub nested0/vendor/lib/deeper nested0/vendor/ignored-clone nested0/odd/.git "
                 "&& cd nested0 && git init -q . && git init -q vendor/lib && git init -q vendor/lib/deeper "
                 "&& git init -q vendor/ignored-clone "
                 "&& printf '*.log\\nvendor/ignored-clone/\\n' > .gitignore && printf '*.tmp\\n' > vendor/lib/.gitignore "
                 "&& printf 'secret*\\n' > vendor/lib/.git/info/exclude && printf '*.txt\\n' > vendor/lib/deeper/.gitignore "
                 "&& touch a.log odd/x.log vendor/lib/a.log vendor/lib/b.tmp vendor/lib/secret.txt vendor/lib/sub/c.tmp "
                 "vendor/lib/sub/d.txt vendor/lib/deeper/e.txt vendor/lib/deeper/f.tmp vendor/ignored-clone/g");
    String work_trees[3] = {{}, string_literal("vendor/lib"), string_literal("vendor/lib/deeper")};
    ProjectFileIndex index = {};
    CHECK(build(&index, root, nullptr, nullptr, 0, nullptr, 0, nullptr) == ProjectFileBuildResult::Built);
    CHECK(index_is_valid(&index) && index.has_ignore_rules && index_follows_work_trees(&index, root, work_trees, 3));
    uint32_t outer_log = project_file_index_find(&index, string_literal("a.log"));
    uint32_t inner_log = project_file_index_find(&index, string_literal("vendor/lib/a.log"));
    uint32_t odd_log = project_file_index_find(&index, string_literal("odd/x.log"));
    uint32_t deeper_tmp = project_file_index_find(&index, string_literal("vendor/lib/deeper/f.tmp"));
    uint32_t ignored_clone = project_file_index_find(&index, string_literal("vendor/ignored-clone"));
    CHECK(outer_log != INVALID_INDEX && inner_log != INVALID_INDEX && odd_log != INVALID_INDEX &&
          deeper_tmp != INVALID_INDEX);
    CHECK(index.entries[outer_log].is_ignored && !index.entries[inner_log].is_ignored && index.entries[odd_log].is_ignored);
    CHECK(!index.entries[deeper_tmp].is_ignored);
    CHECK(ignored_clone != INVALID_INDEX && index.entries[ignored_clone].is_ignored &&
          !index.entries[ignored_clone].is_listed);
    CHECK(project_file_index_find(&index, string_literal("vendor/lib/.git")) == INVALID_INDEX);

    // What changes the rules of a nested work tree, and what makes or unmakes one, reaches the next build.
    const char *const steps[] = {
        "touch vendor/lib/sub/new.tmp vendor/lib/sub/new.log",
        "printf 'd*\\n' > vendor/lib/.git/info/exclude",
        "printf '!b.tmp\\n' >> vendor/lib/.gitignore",
        "rm -rf vendor/lib/.git",
        "git init -q vendor/lib && printf 'sub/\\n' > vendor/lib/.git/info/exclude",
        "rm -rf vendor/lib/deeper/.git && touch vendor/lib/deeper/h.tmp",
        "rm -rf .git",
        "git init -q . && touch b.log",
    };
    const char *const changed[] = {"vendor/lib/sub",  "vendor/lib/.git/info", "vendor/lib", "vendor/lib",
                                   "vendor/lib/.git", "vendor/lib/deeper",    "",           ".git"};
    const uint32_t work_tree_counts[] = {3, 3, 3, 3, 3, 2, 1, 2};
    for (uint32_t step = 0; step < 8; step += 1) {
        test_git_run(arena, root, "%s", steps[step]);
        if (step == 3) work_trees[1] = string_literal("no such work tree");
        if (step == 4) work_trees[1] = string_literal("vendor/lib");
        if (step == 6) work_trees[0] = string_literal("vendor/lib");
        if (step == 7) work_trees[0] = {};
        if (step == 7) work_trees[1] = string_literal("vendor/lib");
        ProjectFileChange changes[2] = {{string_from_c_string(changed[step]), false}, {string_literal("vendor/lib"), false}};
        ProjectFileIndex next = {};
        ProjectFileIndex fresh = {};
        CHECK(build(&next, root, &index, changes, step == 4 ? 2 : 1, nullptr, 0, nullptr) == ProjectFileBuildResult::Built);
        CHECK(build(&fresh, root, nullptr, nullptr, 0, nullptr, 0, nullptr) == ProjectFileBuildResult::Built);
        CHECK(index_is_valid(&fresh) && index_follows_work_trees(&fresh, root, work_trees, work_tree_counts[step]));
        CHECK(index_equals_index(&next, &fresh));
        CHECK(fresh.has_ignore_rules == (step != 6));
        project_file_index_destroy(&fresh);
        project_file_index_destroy(&index);
        index = next;
    }
    // Git at work in its own directory changes nothing that is shown.
    ProjectFileChange git_changes[2] = {{string_literal(".git/objects/ab"), false},
                                        {string_literal("vendor/lib/.git"), true}};
    ProjectFileIndex none = {};
    CHECK(build(&none, root, &index, git_changes, 2, nullptr, 0, nullptr) == ProjectFileBuildResult::Unchanged);
    project_file_index_destroy(&index);

    // Work trees nested six deep, each with its own rules, in a project directory that lies in none.
    String chain = numbered_path("chain", 0, arena);
    test_git_run(arena, files.directory,
                 "mkdir -p chain0/n1/n2/n3/n4/n5/n6 && cd chain0 && touch x.o && for d in n1 n1/n2 n1/n2/n3 n1/n2/n3/n4 "
                 "n1/n2/n3/n4/n5 n1/n2/n3/n4/n5/n6; do git init -q $d && touch $d/x.o $d/x.c; done "
                 "&& printf '*.o\\n' > n1/.gitignore && printf '*.c\\n' > n1/n2/n3/n4/n5/.gitignore");
    CHECK(build(&index, chain, nullptr, nullptr, 0, nullptr, 0, nullptr) == ProjectFileBuildResult::Built);
    CHECK(index_is_valid(&index) && !index.has_ignore_rules && index.entry_count == 22);
    String chain_trees[6] = {
        string_literal("n1"),          string_literal("n1/n2"),          string_literal("n1/n2/n3"),
        string_literal("n1/n2/n3/n4"), string_literal("n1/n2/n3/n4/n5"), string_literal("n1/n2/n3/n4/n5/n6")};
    CHECK(index_follows_work_trees(&index, chain, chain_trees, 6));
    CHECK(index.entries[project_file_index_find(&index, string_literal("n1/n2/n3/n4/n5/x.c"))].is_ignored);
    CHECK(!index.entries[project_file_index_find(&index, string_literal("n1/n2/n3/n4/n5/n6/x.c"))].is_ignored);
    CHECK(!index.entries[project_file_index_find(&index, string_literal("x.o"))].is_ignored);
    CHECK(index.entries[project_file_index_find(&index, string_literal("n1/x.o"))].is_ignored);
    ProjectFileChange everything = {string_literal("n1"), true};
    CHECK(build(&none, chain, &index, &everything, 1, nullptr, 0, nullptr) == ProjectFileBuildResult::Unchanged);
    ProjectFileChange deep = {string_literal("n1/n2/n3/n4/n5/n6"), false};
    test_git_run(arena, chain, "touch n1/n2/n3/n4/n5/n6/y.c");
    ProjectFileIndex next = {};
    ProjectFileIndex fresh = {};
    CHECK(build(&next, chain, &index, &deep, 1, nullptr, 0, nullptr) == ProjectFileBuildResult::Built);
    CHECK(build(&fresh, chain, nullptr, nullptr, 0, nullptr, 0, nullptr) == ProjectFileBuildResult::Built);
    CHECK(index_equals_index(&next, &fresh) && next.read_directory_count == 1 && next.entry_count == 23);
    project_file_index_destroy(&fresh);
    project_file_index_destroy(&next);
    project_file_index_destroy(&index);
    arena_rewind(arena, 0);
}

// The directories that a round of changes touched, each once, as a watch reports them.
struct ChangeList {
    ProjectFileChange items[512];
    uint32_t count;
};

static void change_list_add(ChangeList *list, String directory) {
    for (uint32_t index = 0; index < list->count; index += 1) {
        if (string_equals(list->items[index].directory, directory)) return;
    }
    ASSERT(list->count < 512);
    list->items[list->count].directory = directory;
    list->items[list->count].is_subtree_changed = false;
    list->count += 1;
}

// An entry of `directory` picked at random; false when it is empty.
static bool tree_pick_entry(const Tree *tree, String directory, uint64_t *seed, Arena *arena, String *name,
                            bool *is_directory) {
    DIR *stream = opendir((const char *)tree_path(tree, directory, arena).data);
    if (stream == nullptr) return false;
    uint64_t wanted = random_next(seed) % 12;
    bool is_found = false;
    for (const struct dirent *entry = readdir(stream); entry != nullptr; entry = readdir(stream)) {
        if (entry->d_name[0] == '.' && (entry->d_namlen == 1 || entry->d_name[1] == '.' || entry->d_name[1] == 'g'))
            continue;
        *name = string_copy(string_from_c_string(entry->d_name), arena);
        *is_directory = entry->d_type == DT_DIR;
        is_found = true;
        if (wanted == 0) break;
        wanted -= 1;
    }
    closedir(stream);
    return is_found;
}

// Forgets `directory` and everything below it, or moves it to `new_path` (not empty), and notes
// each as changed when it was removed.
static void tree_move_directories(Tree *tree, String directory, String new_path, ChangeList *changes, Arena *arena) {
    uint32_t kept_count = 0;
    for (uint32_t index = 0; index < tree->directory_count; index += 1) {
        String path = tree->directories[index];
        if (path.size > 0 && path_is_inside(directory, path)) {
            if (new_path.size == 0) {
                change_list_add(changes, path);
                continue;
            }
            String below = path_relative_to(directory, path);
            path = below.size > 0 ? path_join(new_path, below, arena) : new_path;
        }
        tree->directories[kept_count] = path;
        kept_count += 1;
    }
    tree->directory_count = kept_count;
}

static void tree_change(Tree *tree, uint64_t *seed, bool has_repository, ChangeList *changes, Arena *arena) {
    String directory = tree->directories[random_next(seed) % tree->directory_count];
    String name = {};
    bool is_directory = false;
    uint64_t choice = random_next(seed) % 20;
    if (choice < 7) {
        change_list_add(changes, tree_add_entry(tree, seed, arena));
        return;
    }
    if (choice < 10 && has_repository) {
        bool is_exclude = choice == 7 && random_next(seed) % 4 == 0;
        String path = is_exclude ? string_literal(".git/info/exclude")
                                 : tree_child_path(directory, string_literal(".gitignore"), arena);
        if (random_next(seed) % 5 == 0) {
            unlink((const char *)tree_path(tree, path, arena).data);
        } else {
            tree_write_ignore_file(tree, path, seed, arena);
        }
        change_list_add(changes, is_exclude ? string_literal(".git/info") : directory);
        return;
    }
    if (!tree_pick_entry(tree, directory, seed, arena, &name, &is_directory)) return;
    String relative_path = tree_child_path(directory, name, arena);
    String path = tree_path(tree, relative_path, arena);
    change_list_add(changes, directory);
    if (choice < 14) {
        // Remove; half of the time something of the other kind takes the name.
        bool should_replace = random_next(seed) % 2 == 0;
        if (is_directory) {
            test_directory_remove(path);
            tree_move_directories(tree, relative_path, {}, changes, arena);
            if (should_replace) CHECK(test_file_write(path, string_literal("was a directory\n")));
        } else {
            CHECK(unlink((const char *)path.data) == 0);
            if (should_replace && mkdir((const char *)path.data, 0755) == 0 && tree->directory_count < 4096) {
                tree->directories[tree->directory_count] = relative_path;
                tree->directory_count += 1;
                CHECK(test_file_write(path_join(path, string_literal("inside"), arena), string_literal("x")));
                change_list_add(changes, relative_path);
            }
        }
        return;
    }
    // Rename, into another directory when one is picked that is not inside what moves.
    String target_directory = tree->directories[random_next(seed) % tree->directory_count];
    if (is_directory && path_is_inside(relative_path, target_directory)) target_directory = directory;
    String new_relative_path = tree_child_path(target_directory, tree_random_name(seed, arena), arena);
    if (rename((const char *)path.data, (const char *)tree_path(tree, new_relative_path, arena).data) != 0) return;
    change_list_add(changes, target_directory);
    if (is_directory) {
        // What was at the new name is gone, and the directory with its content is there instead.
        ChangeList unused = {};
        tree_move_directories(tree, new_relative_path, {}, &unused, arena);
        tree_move_directories(tree, relative_path, new_relative_path, changes, arena);
    }
}

static void test_random_changes() {
    uint64_t reused_build_count = 0;
    uint64_t unchanged_build_count = 0;
    for (uint64_t round = 0; round < 8; round += 1) {
        uint64_t seed = 0xC4A26E + round;
        // The tree keeps its paths for the round; the model of each step is forgotten after it.
        uint64_t used_size = tree_arena.used_size;
        Arena *arena = &tree_arena;
        Tree *tree = arena_allocate_array<Tree>(arena, 1);
        ChangeList *changes = arena_allocate_array<ChangeList>(arena, 1);
        bool has_repository = round % 4 != 3;
        String root = numbered_path("changes", round, arena);
        if (has_repository) {
            tree_create_repository(tree, root, &seed, 200, arena);
        } else {
            tree_create(tree, root, &seed, 200, arena);
        }
        String work_tree = has_repository ? root : String{};
        ProjectFileIndex index = {};
        CHECK(build(&index, root, nullptr, nullptr, 0, nullptr, 0, nullptr) == ProjectFileBuildResult::Built);
        for (uint32_t step = 0; step < 40; step += 1) {
            uint64_t step_used_size = model_arena.used_size;
            changes->count = 0;
            uint64_t change_count = step % 8 == 7 ? 0 : 1 + random_next(&seed) % 6;
            for (uint64_t change = 0; change < change_count; change += 1)
                tree_change(tree, &seed, has_repository, changes, arena);
            ProjectFileIndex next = {};
            ProjectFileBuildResult result = build(&next, root, &index, changes->items, changes->count, nullptr, 0, nullptr);
            ProjectFileIndex fresh = {};
            CHECK(build(&fresh, root, nullptr, nullptr, 0, nullptr, 0, nullptr) == ProjectFileBuildResult::Built);
            Model model = model_create(root, work_tree, nullptr, 0);
            CHECK(index_equals_model(&fresh, &model));
            if (result == ProjectFileBuildResult::Unchanged) {
                unchanged_build_count += 1;
                CHECK(index_equals_index(&fresh, &index));
            } else {
                reused_build_count += 1;
                CHECK(result == ProjectFileBuildResult::Built && index_equals_index(&fresh, &next));
                if (!index_equals_index(&fresh, &next)) index_equals_model(&next, &model);
                project_file_index_destroy(&index);
                index = next;
            }
            project_file_index_destroy(&fresh);
            arena_rewind(&model_arena, step_used_size);
        }
        project_file_index_destroy(&index);
        arena_rewind(arena, used_size);
    }
    CHECK(reused_build_count > 200 && unchanged_build_count > 20);
}

static void test_limits() {
    Arena *arena = &tree_arena;
    uint64_t seed = 0x11317;
    Tree *tree = arena_allocate_array<Tree>(arena, 1);
    String root = numbered_path("limits", 0, arena);
    tree_create(tree, root, &seed, 1500, arena);
    Model model = model_create(root, {}, nullptr, 0);
    CHECK(model.count > 1000);
    ProjectFileIndex whole = {};
    CHECK(build(&whole, root, nullptr, nullptr, 0, nullptr, 0, nullptr) == ProjectFileBuildResult::Built);
    CHECK(index_equals_model(&whole, &model) && index_is_valid(&whole));

    for (uint32_t which = 0; which < 5; which += 1) {
        ProjectFileLimits limits = project_file_limits_default();
        if (which == 0) limits.entry_limit = 300;
        if (which == 1) limits.names_size_limit = 2000;
        if (which == 2) limits.directory_entry_limit = 4;
        if (which == 3) limits.depth_limit = 2;
        if (which == 4) limits.entry_limit = 1;
        ProjectFileIndex cut = {};
        CHECK(build(&cut, root, nullptr, nullptr, 0, nullptr, 0, &limits) == ProjectFileBuildResult::Built);
        CHECK(index_is_valid(&cut) && cut.is_truncated && cut.is_complete && cut.entry_count < whole.entry_count);
        CHECK(index_is_part_of_model(&cut, &model));
        CHECK(cut.entry_count <= limits.entry_limit && cut.names_size <= limits.names_size_limit);
        if (which == 0) CHECK(cut.entry_count == 300);
        if (which == 4) CHECK(cut.entry_count == 1 && cut.entries[0].is_truncated && !cut.entries[0].is_listed);
        for (uint32_t entry_index = 0; entry_index < cut.entry_count; entry_index += 1) {
            const ProjectFileEntry *entry = &cut.entries[entry_index];
            if (which == 2) CHECK(entry->end_index - entry_index - 1 <= 4 || entry->depth < 127);
            if (which == 3) CHECK(entry->depth <= 2);
            // A directory at the depth limit is listed when it is empty and says that it is cut otherwise.
            if (which == 3 && entry->depth == 2 && entry->kind == ProjectFileKind::Directory) {
                CHECK(entry->is_truncated != entry->is_listed && entry->end_index == entry_index + 1);
            }
        }
        // A build that takes it over under the same limits finds the same, and under the usual ones everything.
        ProjectFileIndex again = {};
        CHECK(build(&again, root, &cut, nullptr, 0, nullptr, 0, &limits) == ProjectFileBuildResult::Unchanged);
        CHECK(build(&again, root, &cut, nullptr, 0, nullptr, 0, nullptr) == ProjectFileBuildResult::Built);
        CHECK(index_equals_index(&again, &whole));
        project_file_index_destroy(&again);
        project_file_index_destroy(&cut);
    }

    // Out of time after every directory: each build adds one, and the last one has them all.
    ProjectFileLimits limits = project_file_limits_default();
    limits.build_nanoseconds_limit = 0;
    ProjectFileIndex index = {};
    CHECK(build(&index, root, nullptr, nullptr, 0, nullptr, 0, &limits) == ProjectFileBuildResult::Built);
    CHECK(!index.is_complete && index.read_directory_count == 1 && index_is_valid(&index));
    uint32_t build_count = 1;
    while (!index.is_complete && build_count < 2 * whole.directory_count) {
        ProjectFileIndex next = {};
        CHECK(build(&next, root, &index, nullptr, 0, nullptr, 0, &limits) == ProjectFileBuildResult::Built);
        CHECK(index_is_valid(&next) && next.read_directory_count == 1 && next.entry_count >= index.entry_count);
        CHECK(index_is_part_of_model(&next, &model) || build_count % 16 != 0);
        project_file_index_destroy(&index);
        index = next;
        build_count += 1;
    }
    CHECK(build_count == whole.directory_count && index_equals_index(&index, &whole));
    project_file_index_destroy(&index);
    project_file_index_destroy(&whole);

    // A request the builder cannot work on is refused, never half done.
    Arena tiny = arena_create(1);
    ProjectFileIndexRequest request = {};
    request.project_path = root;
    request.limits = project_file_limits_default();
    arena_allocate(&tiny, tiny.reserved_size - 64, 1);
    uint64_t tiny_used_size = tiny.used_size;
    CHECK(project_file_index_create(&index, &request, &tiny, nullptr) == ProjectFileBuildResult::ScratchFull);
    CHECK(index.entries == nullptr && tiny.used_size == tiny_used_size);
    arena_destroy(&tiny);
    JobControl control = {};
    control.is_cancel_requested.store(true);
    CHECK(project_file_index_create(&index, &request, &scratch_arena, &control) == ProjectFileBuildResult::Cancelled);
    CHECK(index.entries == nullptr && index.arena.memory == nullptr);
    arena_rewind(arena, 0);
}

static void test_deep_chain() {
    Arena *arena = &tree_arena;
    String root = numbered_path("deep", 0, arena);
    CHECK(mkdir((const char *)root.data, 0755) == 0);
    StringBuilder path = string_builder_create(root.size + 400, arena);
    string_builder_append(&path, root);
    for (uint32_t depth = 0; depth < PROJECT_FILE_DEPTH_LIMIT + 12; depth += 1) {
        string_builder_append(&path, string_literal("/d"));
        path.data[path.size] = 0;
        CHECK(mkdir((const char *)path.data, 0755) == 0);
    }
    ProjectFileIndex index = {};
    CHECK(build(&index, root, nullptr, nullptr, 0, nullptr, 0, nullptr) == ProjectFileBuildResult::Built);
    CHECK(index_is_valid(&index) && index.is_truncated && index.is_complete);
    CHECK(index.entry_count == PROJECT_FILE_DEPTH_LIMIT + 1);
    const ProjectFileEntry *deepest = &index.entries[index.entry_count - 1];
    CHECK(deepest->depth == PROJECT_FILE_DEPTH_LIMIT && deepest->is_truncated && !deepest->is_listed);
    uint8_t deepest_path[PROJECT_FILE_PATH_SIZE_LIMIT];
    uint64_t deepest_path_size = 0;
    CHECK(project_file_index_path(&index, index.entry_count - 1, deepest_path, sizeof(deepest_path), &deepest_path_size));
    CHECK(deepest_path_size == 2 * PROJECT_FILE_DEPTH_LIMIT - 1);
    CHECK(project_file_index_find(&index, {deepest_path, deepest_path_size}) == index.entry_count - 1);
    ProjectFileIndex again = {};
    ProjectFileChange change = {{deepest_path, deepest_path_size}, true};
    CHECK(build(&again, root, &index, &change, 1, nullptr, 0, nullptr) == ProjectFileBuildResult::Unchanged);
    project_file_index_destroy(&index);

    // Names so long that the path of a directory does not fit into PATH_MAX: it is an entry that is not read.
    root = numbered_path("long", 0, arena);
    CHECK(mkdir((const char *)root.data, 0755) == 0);
    CHECK(chdir((const char *)root.data) == 0);
    char long_name[201];
    memset(long_name, 'n', 200);
    long_name[200] = 0;
    uint32_t made_count = 0;
    for (; made_count < 8; made_count += 1) {
        if (mkdir(long_name, 0755) != 0 || chdir(long_name) != 0) break;
    }
    CHECK(chdir(test_c_string(files.directory)) == 0);
    CHECK(made_count == 8);
    CHECK(build(&index, root, nullptr, nullptr, 0, nullptr, 0, nullptr) == ProjectFileBuildResult::Built);
    CHECK(index_is_valid(&index) && index.entry_count >= 5 && index.entry_count < 9);
    deepest = &index.entries[index.entry_count - 1];
    CHECK(deepest->is_unreadable && !deepest->is_listed && !index.is_truncated);
    CHECK(project_file_index_path(&index, index.entry_count - 1, deepest_path, sizeof(deepest_path), &deepest_path_size));
    project_file_index_destroy(&index);
    arena_rewind(arena, 0);
}

static void test_unreadable_directory() {
    Arena *arena = &tree_arena;
    String root = numbered_path("unreadable", 0, arena);
    test_git_run(
        arena, root.size > 0 ? files.directory : root,
        "mkdir -p unreadable0/locked/inner unreadable0/open && touch unreadable0/locked/file unreadable0/open/file");
    const char *locked = (const char *)path_join(root, string_literal("locked"), arena).data;
    CHECK(chmod(locked, 0) == 0);
    ProjectFileIndex index = {};
    CHECK(build(&index, root, nullptr, nullptr, 0, nullptr, 0, nullptr) == ProjectFileBuildResult::Built);
    CHECK(index_is_valid(&index) && index.entry_count == 4 && index.is_complete && !index.is_truncated);
    uint32_t locked_index = project_file_index_find(&index, string_literal("locked"));
    CHECK(locked_index != INVALID_INDEX && index.entries[locked_index].is_unreadable &&
          !index.entries[locked_index].is_listed);
    // Every build tries again, whether a change was reported or not.
    ProjectFileIndex again = {};
    CHECK(build(&again, root, &index, nullptr, 0, nullptr, 0, nullptr) == ProjectFileBuildResult::Unchanged);
    CHECK(chmod(locked, 0755) == 0);
    CHECK(build(&again, root, &index, nullptr, 0, nullptr, 0, nullptr) == ProjectFileBuildResult::Built);
    Model model = model_create(root, {}, nullptr, 0);
    CHECK(index_equals_model(&again, &model) && again.entry_count == 6 && again.read_directory_count == 2);
    project_file_index_destroy(&again);
    project_file_index_destroy(&index);

    // The project directory itself: gone, a file, a symbolic link.
    String gone = numbered_path("no such project", 0, arena);
    CHECK(build(&index, gone, nullptr, nullptr, 0, nullptr, 0, nullptr) == ProjectFileBuildResult::Built);
    CHECK(index_is_valid(&index) && index.entry_count == 1 && index.entries[0].is_unreadable && !index.entries[0].is_listed);
    project_file_index_destroy(&index);
    CHECK(build(&index, path_join(root, string_literal("open/file"), arena), nullptr, nullptr, 0, nullptr, 0, nullptr) ==
          ProjectFileBuildResult::Built);
    CHECK(index.entry_count == 1 && index.entries[0].is_unreadable);
    project_file_index_destroy(&index);
    arena_rewind(arena, 0);
}

static std::atomic<bool> churn_should_stop;
static String churn_root;

// Makes and removes directories with files for as long as the test builds indexes of their parent.
static void *churn_thread_entry(void *) {
    Arena arena = arena_create(1 << 20);
    uint64_t seed = 0xC4026;
    while (!churn_should_stop.load()) {
        arena_rewind(&arena, 0);
        StringBuilder name = string_builder_create(64, &arena);
        string_builder_append(&name, string_literal("churn"));
        string_builder_append_uint64(&name, random_next(&seed) % 8);
        String directory = path_join(churn_root, string_builder_string(&name), &arena);
        if (mkdir((const char *)directory.data, 0755) == 0) {
            for (uint32_t index = 0; index < 40; index += 1) {
                StringBuilder file = string_builder_create(64, &arena);
                string_builder_append(&file, string_literal("f"));
                string_builder_append_uint64(&file, index);
                test_file_write(path_join(directory, string_builder_string(&file), &arena), {});
            }
        } else {
            test_directory_remove(directory);
        }
    }
    arena_destroy(&arena);
    return nullptr;
}

static void test_directories_removed_while_listed() {
    Arena *arena = &tree_arena;
    churn_root = numbered_path("churn", 0, arena);
    CHECK(mkdir((const char *)churn_root.data, 0755) == 0);
    CHECK(test_file_write(path_join(churn_root, string_literal("steady"), arena), {}));
    churn_should_stop.store(false);
    pthread_t thread;
    CHECK(pthread_create(&thread, nullptr, churn_thread_entry, nullptr) == 0);
    ProjectFileIndex index = {};
    CHECK(build(&index, churn_root, nullptr, nullptr, 0, nullptr, 0, nullptr) == ProjectFileBuildResult::Built);
    uint32_t valid_count = 0;
    for (uint32_t round = 0; round < 300; round += 1) {
        ProjectFileChange change = {{}, round % 3 == 0};
        ProjectFileIndex next = {};
        ProjectFileBuildResult result =
            build(&next, churn_root, round % 5 == 0 ? nullptr : &index, &change, 1, nullptr, 0, nullptr);
        CHECK(result == ProjectFileBuildResult::Built || (result == ProjectFileBuildResult::Unchanged && round % 5 != 0));
        if (result == ProjectFileBuildResult::Built) {
            project_file_index_destroy(&index);
            index = next;
        }
        valid_count +=
            index_is_valid(&index) && project_file_index_find(&index, string_literal("steady")) != INVALID_INDEX ? 1 : 0;
    }
    CHECK(valid_count == 300);
    churn_should_stop.store(true);
    pthread_join(thread, nullptr);
    // What the last build missed, the next one finds when it is told that everything changed.
    ProjectFileChange change = {{}, true};
    ProjectFileIndex last = {};
    if (build(&last, churn_root, &index, &change, 1, nullptr, 0, nullptr) == ProjectFileBuildResult::Built) {
        project_file_index_destroy(&index);
        index = last;
    }
    Model model = model_create(churn_root, {}, nullptr, 0);
    CHECK(index_equals_model(&index, &model));
    project_file_index_destroy(&index);
    arena_rewind(arena, 0);
}

static void test_huge_directory() {
    Arena *arena = &tree_arena;
    constexpr uint32_t FILE_COUNT = 200000;
    String root = numbered_path("huge", 0, arena);
    CHECK(mkdir((const char *)root.data, 0755) == 0);
    CHECK(mkdir((const char *)path_join(root, string_literal("sub"), arena).data, 0755) == 0);
    CHECK(chdir((const char *)root.data) == 0);
    uint32_t made_count = 0;
    for (uint32_t index = 0; index < FILE_COUNT; index += 1) {
        char name[32];
        // Scattered names, so that the directory is not read in the order of the index.
        snprintf(name, sizeof(name), "%08x-file", (unsigned)hash_uint64(index));
        int32_t descriptor = open(name, O_WRONLY | O_CREAT | O_EXCL, 0644);
        if (descriptor >= 0) {
            close(descriptor);
            made_count += 1;
        }
    }
    CHECK(chdir(test_c_string(files.directory)) == 0);
    CHECK(made_count > FILE_COUNT - 100);
    uint64_t start = time_now_nanoseconds();
    ProjectFileIndex index = {};
    CHECK(build(&index, root, nullptr, nullptr, 0, nullptr, 0, nullptr) == ProjectFileBuildResult::Built);
    uint64_t elapsed = time_now_nanoseconds() - start;
    printf("a directory of %u files: built in %.1f ms\n", made_count, (double)elapsed / 1e6);
    // A directory is read whole or not at all; when that took longer than a build may, the
    // directory inside it waits for the next build.
    CHECK(index_is_valid(&index) && index.entry_count == made_count + 2 && !index.is_truncated);
    if (!index.is_complete) {
        ProjectFileIndex rest = {};
        CHECK(!index.entries[1].is_listed);
        CHECK(build(&rest, root, &index, nullptr, 0, nullptr, 0, nullptr) == ProjectFileBuildResult::Built);
        CHECK(rest.read_directory_count == 1 && rest.entry_count == index.entry_count);
        project_file_index_destroy(&index);
        index = rest;
    }
    CHECK(index.is_complete && index.entries[1].is_listed);
    CHECK(project_file_index_find(&index, string_literal("sub")) == 1);
    uint8_t path[PROJECT_FILE_PATH_SIZE_LIMIT];
    uint64_t path_size = 0;
    for (uint32_t entry_index = 2; entry_index < index.entry_count; entry_index += 997) {
        CHECK(project_file_index_path(&index, entry_index, path, sizeof(path), &path_size));
        CHECK(project_file_index_find(&index, {path, path_size}) == entry_index);
    }
    // A change in the small directory beside it costs no second reading of the huge one.
    CHECK(test_file_write(path_join(root, string_literal("sub/new"), arena), {}));
    ProjectFileChange change = {string_literal("sub"), false};
    ProjectFileIndex next = {};
    start = time_now_nanoseconds();
    CHECK(build(&next, root, &index, &change, 1, nullptr, 0, nullptr) == ProjectFileBuildResult::Built);
    elapsed = time_now_nanoseconds() - start;
    printf("a directory of %u files: one changed directory beside it in %.1f ms\n", made_count, (double)elapsed / 1e6);
    CHECK(index_is_valid(&next) && next.entry_count == made_count + 3 && next.read_directory_count == 1);
    project_file_index_destroy(&next);
    // With a smaller limit for one directory it is cut, and says so.
    ProjectFileLimits limits = project_file_limits_default();
    limits.directory_entry_limit = 1000;
    CHECK(build(&next, root, nullptr, nullptr, 0, nullptr, 0, &limits) == ProjectFileBuildResult::Built);
    CHECK(index_is_valid(&next) && next.entry_count == 1001 && next.entries[0].is_truncated && next.is_truncated);
    project_file_index_destroy(&next);
    project_file_index_destroy(&index);
    test_directory_remove(root);
    arena_rewind(arena, 0);
}

static void send_directory_change(uint32_t project_index, String directory, bool is_subtree_changed) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::DirectoryChange;
    event.watch_id = app.projects[project_index].watch_id;
    event.text = directory;
    event.is_subtree_changed = is_subtree_changed;
    app_run_frame(&app, &event, 1);
}

// From here on only the test reports changes of the project, so that it knows what each build was told.
static void stop_watch(uint32_t project_index) {
    platform_unwatch_directory(app.projects[project_index].watch_id);
    PlatformEvent events[64];
    uint32_t event_count = platform_wait_events(events, 64, 0.0);
    app_run_frame(&app, events, event_count);
    app_run_until_idle(&app);
}

// The holders other than the side panel, which holds the index of the rows it shows.
static uint32_t pool_holder_count() {
    const ProjectFileIndexPool *pool = &app.project_file_indexes;
    uint32_t count = 0;
    for (uint32_t index = 0; index < PROJECT_FILE_INDEX_LIMIT; index += 1)
        count += pool->holder_counts[index] - side_panel_index_hold_count(&app, &pool->items[index]);
    return count;
}

static bool app_index_equals_model(uint32_t project_index, String root, const String *requested, uint32_t requested_count) {
    uint64_t used_size = model_arena.used_size;
    struct stat status;
    bool has_repository = stat((const char *)path_join(root, string_literal(".git"), &model_arena).data, &status) == 0;
    Model model = model_create(root, has_repository ? root : String{}, requested, requested_count);
    bool is_equal = index_equals_model(project_files_index(&app, project_index), &model);
    arena_rewind(&model_arena, used_size);
    return is_equal;
}

static void test_app_follows_changes() {
    Arena *arena = &tree_arena;
    uint64_t seed = 0xA99;
    Tree *tree = arena_allocate_array<Tree>(arena, 1);
    ChangeList *changes = arena_allocate_array<ChangeList>(arena, 1);
    String root = numbered_path("followed", 0, arena);
    tree_create_repository(tree, root, &seed, 250, arena);
    app_begin(800, 480, 2.0f, &root, 1);
    uint32_t project_index = app.active_project_index;
    CHECK(project_index != INVALID_INDEX);
    const ProjectFiles *project_files = &app.projects[project_index].files;
    CHECK(app.projects[project_index].watch_id != INVALID_INDEX && project_files->build_count >= 1);
    CHECK(!project_files_is_building(&app, project_index));
    CHECK(app_index_equals_model(project_index, root, nullptr, 0));
    CHECK(project_files_index(&app, project_index)->read_directory_count > 10 && pool_holder_count() == 1);

    for (uint32_t step = 0; step < 25; step += 1) {
        changes->count = 0;
        uint64_t change_count = 1 + random_next(&seed) % 5;
        for (uint64_t change = 0; change < change_count; change += 1) tree_change(tree, &seed, true, changes, arena);
        uint64_t build_count = project_files->build_count;
        for (uint32_t index = 0; index < changes->count; index += 1) {
            send_directory_change(project_index, changes->items[index].directory, false);
        }
        // Nothing is listed until the changes have paused.
        CHECK(changes->count == 0 ||
              (project_files_is_building(&app, project_index) && project_files->build_count == build_count));
        app_run_until_idle(&app);
        CHECK(!project_files_is_building(&app, project_index));
        CHECK(app_index_equals_model(project_index, root, nullptr, 0));
        CHECK(pool_holder_count() == 1);
    }

    // Through the platform, as the watch reports.
    CHECK(test_file_write(tree_path(tree, string_literal("reported by the watch"), arena), {}));
    platform_test_add_watch_change(app.projects[project_index].watch_id, {}, false);
    PlatformEvent events[64];
    uint32_t event_count = platform_wait_events(events, 64, 0.0);
    CHECK(event_count >= 1);
    app_run_frame(&app, events, event_count);
    app_run_until_idle(&app);
    CHECK(project_file_index_find(project_files_index(&app, project_index), string_literal("reported by the watch")) !=
          INVALID_INDEX);
    CHECK(app_index_equals_model(project_index, root, nullptr, 0));

    stop_watch(project_index);

    // One directory changed: one directory is read, and the generation tells that the index is another.
    uint64_t generation = project_files_index(&app, project_index)->generation;
    String changed_directory = tree->directories[tree->directory_count - 1];
    CHECK(
        test_file_write(tree_path(tree, tree_child_path(changed_directory, string_literal("one more"), arena), arena), {}));
    send_directory_change(project_index, changed_directory, false);
    app_run_until_idle(&app);
    const ProjectFileIndex *index = project_files_index(&app, project_index);
    CHECK(index->generation > generation && index->read_directory_count == 1);
    CHECK(app_index_equals_model(project_index, root, nullptr, 0));

    // What git does inside its directory, and what happens inside an ignored directory, shows nowhere:
    // the index stays.
    generation = index->generation;
    uint64_t build_count = project_files->build_count;
    send_directory_change(project_index, string_literal(".git/objects/ab"), false);
    send_directory_change(project_index, string_literal(".git"), true);
    app_run_until_idle(&app);
    CHECK(project_files_index(&app, project_index)->generation == generation &&
          project_files->build_count == build_count + 1);

    // An index that a job of another part reads outlives its replacement and its project.
    const ProjectFileIndex *lent = project_files_lend_index(&app, project_index);
    CHECK(lent == project_files_index(&app, project_index) && pool_holder_count() == 2);
    uint64_t lent_generation = lent->generation;
    uint32_t lent_entry_count = lent->entry_count;
    CHECK(test_file_write(tree_path(tree, string_literal("after the loan"), arena), {}));
    send_directory_change(project_index, {}, false);
    app_run_until_idle(&app);
    CHECK(project_files_index(&app, project_index) != lent && pool_holder_count() == 2);
    CHECK(lent->generation == lent_generation && lent->entry_count == lent_entry_count);
    CHECK(project_file_index_find(lent, string_literal("after the loan")) == INVALID_INDEX);
    const ProjectFileIndex *second = project_files_lend_index(&app, project_index);
    CHECK(project_close(&app, project_index) && pool_holder_count() == 2);
    CHECK(project_file_index_find(second, string_literal("after the loan")) != INVALID_INDEX);
    project_files_return_index(&app, lent);
    project_files_return_index(&app, second);
    CHECK(pool_holder_count() == 0);
    app_end();
    arena_rewind(arena, 0);
}

static void test_app_requested_directories() {
    Arena *arena = &tree_arena;
    String root = numbered_path("requested", 0, arena);
    CHECK(mkdir((const char *)root.data, 0755) == 0);
    test_git_run(arena, root,
                 "git init -q . && mkdir -p out/deep src && touch out/a out/deep/b src/c "
                 "&& for i in $(seq 100 170); do mkdir out/d$i; done");
    CHECK(test_file_write(path_join(root, string_literal(".gitignore"), arena), string_literal("out/\n")));
    app_begin(800, 480, 2.0f, &root, 1);
    uint32_t project_index = app.active_project_index;
    stop_watch(project_index);
    CHECK(app_index_equals_model(project_index, root, nullptr, 0));
    CHECK(project_files_index(&app, project_index)->entry_count == 5);

    String requested[PROJECT_FILE_REQUESTED_DIRECTORY_LIMIT + 2];
    requested[0] = string_literal("out");
    requested[1] = string_literal("out/deep");
    CHECK(project_files_add_requested_directory(&app, project_index, requested[0]));
    CHECK(project_files_is_building(&app, project_index) &&
          project_files_is_directory_requested(&app, project_index, requested[0]));
    app_run_until_idle(&app);
    CHECK(app_index_equals_model(project_index, root, requested, 1));
    CHECK(project_files_add_requested_directory(&app, project_index, requested[1]));
    CHECK(project_files_add_requested_directory(&app, project_index, requested[1]));
    app_run_until_idle(&app);
    CHECK(app_index_equals_model(project_index, root, requested, 2));
    CHECK(app.projects[project_index].files.requested_count == 2);
    // A change inside a requested directory is followed like any other.
    CHECK(test_file_write(path_join(root, string_literal("out/deep/new"), arena), {}));
    send_directory_change(project_index, requested[1], false);
    app_run_until_idle(&app);
    CHECK(app_index_equals_model(project_index, root, requested, 2));
    CHECK(project_file_index_find(project_files_index(&app, project_index), string_literal("out/deep/new")) !=
          INVALID_INDEX);

    // The set is bounded: requests for directories that are gone make room, the others do not.
    uint32_t requested_count = 2;
    for (uint32_t number = 100; requested_count < PROJECT_FILE_REQUESTED_DIRECTORY_LIMIT - 1; number += 1) {
        StringBuilder path = string_builder_create(32, arena);
        string_builder_append(&path, string_literal("out/d"));
        string_builder_append_uint64(&path, number);
        requested[requested_count] = string_builder_string(&path);
        CHECK(project_files_add_requested_directory(&app, project_index, requested[requested_count]));
        requested_count += 1;
    }
    CHECK(project_files_add_requested_directory(&app, project_index, string_literal("gone/long ago")));
    app_run_until_idle(&app);
    CHECK(app.projects[project_index].files.requested_count == PROJECT_FILE_REQUESTED_DIRECTORY_LIMIT);
    requested[requested_count] = string_literal("out/d168");
    CHECK(project_files_add_requested_directory(&app, project_index, requested[requested_count]));
    requested_count += 1;
    CHECK(!project_files_is_directory_requested(&app, project_index, string_literal("gone/long ago")));
    CHECK(!project_files_add_requested_directory(&app, project_index, string_literal("out/d169")));
    CHECK(message_is("cannot list out/d169: too many ignored directories are listed; collapse one first"));
    app_run_until_idle(&app);
    CHECK(app_index_equals_model(project_index, root, requested, requested_count));

    project_files_remove_requested_directory(&app, project_index, requested[1]);
    project_files_remove_requested_directory(&app, project_index, string_literal("never requested"));
    CHECK(project_files_add_requested_directory(&app, project_index, string_literal("out/d169")));
    requested[1] = string_literal("out/d169");
    app_run_until_idle(&app);
    CHECK(app_index_equals_model(project_index, root, requested, requested_count));
    // Collapsing the outer directory hides the inner ones, which stay requested.
    project_files_remove_requested_directory(&app, project_index, requested[0]);
    app_run_until_idle(&app);
    CHECK(app_index_equals_model(project_index, root, nullptr, 0));
    CHECK(project_files_index(&app, project_index)->entry_count == 5);
    project_files_rebuild(&app, project_index);
    CHECK(project_files_is_building(&app, project_index));
    app_run_until_idle(&app);
    CHECK(app_index_equals_model(project_index, root, nullptr, 0) && pool_holder_count() == 1);
    app_end();
    arena_rewind(arena, 0);
}

static void test_app_many_events() {
    Arena *arena = &tree_arena;
    String root = numbered_path("events", 0, arena);
    test_git_run(arena, files.directory, "mkdir -p events0/a/b events0/c && touch events0/a/b/file events0/c/file");
    app_begin(800, 480, 2.0f, &root, 1);
    uint32_t project_index = app.active_project_index;
    const ProjectFiles *project_files = &app.projects[project_index].files;
    stop_watch(project_index);
    CHECK(app_index_equals_model(project_index, root, nullptr, 0));

    // Ten thousand events before one update: the same few directories, then ten thousand different ones.
    PlatformEvent event = {};
    event.kind = PlatformEventKind::DirectoryChange;
    event.watch_id = app.projects[project_index].watch_id;
    const char *const few[] = {"a", "a/b", "c", ""};
    uint64_t start = time_now_nanoseconds();
    for (uint32_t index = 0; index < 10000; index += 1) {
        event.text = string_from_c_string(few[index % 4]);
        project_files_handle_directory_change(&app, &event);
    }
    uint64_t few_nanoseconds = time_now_nanoseconds() - start;
    CHECK(project_files->changed_count == 4 && !project_files->is_everything_changed);
    start = time_now_nanoseconds();
    for (uint32_t index = 0; index < 10000; index += 1) {
        uint8_t text[64];
        StringBuilder path = {text, 0, sizeof(text), false};
        string_builder_append(&path, string_literal("many/"));
        string_builder_append_uint64(&path, index);
        event.text = string_builder_string(&path);
        project_files_handle_directory_change(&app, &event);
    }
    uint64_t many_nanoseconds = time_now_nanoseconds() - start;
    printf("10000 change events: %.2f ms for 4 directories, %.2f ms for 10000 directories\n", (double)few_nanoseconds / 1e6,
           (double)many_nanoseconds / 1e6);
    CHECK(project_files->is_everything_changed && project_files->changed_count == PROJECT_FILE_CHANGED_DIRECTORY_LIMIT);
    CHECK(test_file_write(path_join(root, string_literal("c/new"), arena), {}));
    // The frame starts a build and does not do it: judged by the processor time of this thread.
    uint64_t thread_start = test_thread_time_nanoseconds();
    app_run_frame(&app, nullptr, 0);
    CHECK(test_thread_time_nanoseconds() - thread_start < 50000000);
    app_run_until_idle(&app);
    CHECK(app_index_equals_model(project_index, root, nullptr, 0));
    CHECK(project_files_index(&app, project_index)->read_directory_count == 4 && project_files->changed_count == 0);

    // Paths that fill the text of the changed directories before their count is reached.
    uint8_t long_text[PLATFORM_WATCH_PATH_SIZE_LIMIT];
    memset(long_text, 'p', sizeof(long_text));
    for (uint32_t index = 0; index < 40; index += 1) {
        long_text[0] = (uint8_t)('A' + index);
        event.text = {long_text, sizeof(long_text)};
        project_files_handle_directory_change(&app, &event);
    }
    CHECK(project_files->is_everything_changed && project_files->changed_count < 40);
    app_run_frame(&app, nullptr, 0);
    app_run_until_idle(&app);
    CHECK(!project_files_is_building(&app, project_index) && project_files->changed_count == 0);
    CHECK(app_index_equals_model(project_index, root, nullptr, 0));
    // An event of a watch that belongs to nobody.
    event.watch_id = app.projects[project_index].watch_id + 7;
    event.text = string_literal("a");
    project_files_handle_directory_change(&app, &event);
    CHECK(!project_files_is_building(&app, project_index));
    app_end();
    arena_rewind(arena, 0);
}

static void test_app_project_directory_removed() {
    Arena *arena = &tree_arena;
    String root = numbered_path("vanishing", 0, arena);
    String away = numbered_path("vanished", 0, arena);
    test_git_run(arena, files.directory, "mkdir -p vanishing0/a && touch vanishing0/a/file vanishing0/file");
    app_begin(800, 480, 2.0f, &root, 1);
    uint32_t project_index = app.active_project_index;
    stop_watch(project_index);
    CHECK(app_index_equals_model(project_index, root, nullptr, 0));
    CHECK(rename((const char *)root.data, (const char *)away.data) == 0);
    send_directory_change(project_index, {}, true);
    app_run_until_idle(&app);
    const ProjectFileIndex *index = project_files_index(&app, project_index);
    CHECK(index->entry_count == 1 && index->entries[0].is_unreadable && !index->entries[0].is_listed);
    CHECK(message_starts_with("cannot list the files of "));
    CHECK(app.status_line.message_kind == MessageKind::Error);
    // Said once, not with every build that finds the same.
    status_line_dismiss_problem(&app);
    status_line_set_message(&app, MessageKind::Information, string_literal("something else"));
    send_directory_change(project_index, {}, true);
    app_run_until_idle(&app);
    CHECK(message_is("something else"));
    CHECK(rename((const char *)away.data, (const char *)root.data) == 0);
    send_directory_change(project_index, {}, true);
    app_run_until_idle(&app);
    CHECK(app_index_equals_model(project_index, root, nullptr, 0));
    CHECK(project_files_index(&app, project_index)->entry_count == 4 && pool_holder_count() == 1);
    app_end();
    arena_rewind(arena, 0);
}

static void test_app_project_closed_while_building() {
    Arena *arena = &tree_arena;
    uint64_t seed = 0xC105ED;
    Tree *tree = arena_allocate_array<Tree>(arena, 1);
    String root = numbered_path("closing", 0, arena);
    tree_create_repository(tree, root, &seed, 2000, arena);
    app_begin(800, 480, 2.0f, &root, 1);
    uint32_t started_count = 0;
    for (uint32_t round = 0; round < 12; round += 1) {
        uint32_t project_index = app.active_project_index;
        CHECK(project_index != INVALID_INDEX);
        project_files_rebuild(&app, project_index);
        app_run_frame(&app, nullptr, 0);
        started_count += app.projects[project_index].files.build_job_index != INVALID_INDEX ? 1 : 0;
        uint32_t generation = app.projects[project_index].generation;
        // Closed while its build runs, and on odd rounds another project takes its place at once.
        CHECK(project_close(&app, project_index));
        CHECK(!app.projects[project_index].files.is_created);
        if (round % 2 == 1) {
            CHECK(app_open_path(&app, root) && app.active_project_index == project_index);
            CHECK(app.projects[project_index].generation != generation);
        }
        app_run_until_idle(&app);
        if (round % 2 == 1) {
            CHECK(app_index_equals_model(project_index, root, nullptr, 0) && pool_holder_count() == 1);
            CHECK(app.projects[project_index].files.build_count >= 1);
        } else {
            CHECK(pool_holder_count() == 0);
            CHECK(app_open_path(&app, root));
            app_run_until_idle(&app);
        }
    }
    CHECK(started_count == 12);
    // The application ends while a build runs.
    project_files_rebuild(&app, app.active_project_index);
    app_run_frame(&app, nullptr, 0);
    CHECK(app.projects[app.active_project_index].files.build_job_index != INVALID_INDEX);
    app_end();
    arena_rewind(arena, 0);
}

// More projects than indexes can be built at once never happen (two per project fit), but indexes
// that jobs of other parts hold on to can use them up: the build waits and nothing is lost.
static void test_app_index_pool_full() {
    Arena *arena = &tree_arena;
    String root = numbered_path("pool", 0, arena);
    test_git_run(arena, files.directory, "mkdir -p pool0/a && touch pool0/a/file");
    app_begin(800, 480, 2.0f, &root, 1);
    uint32_t project_index = app.active_project_index;
    stop_watch(project_index);
    const ProjectFileIndex *lent[PROJECT_FILE_INDEX_LIMIT];
    uint32_t lent_count = 0;
    while (lent_count < PROJECT_FILE_INDEX_LIMIT - 1) {
        lent[lent_count] = project_files_lend_index(&app, project_index);
        CHECK(lent[lent_count] != nullptr);
        lent_count += 1;
        // A build that finds what the index in use holds leaves it in use: every build finds another file.
        CHECK(test_file_write(numbered_path("pool0/file", lent_count, arena), {}));
        project_files_rebuild(&app, project_index);
        app_run_until_idle(&app);
    }
    CHECK(pool_holder_count() == PROJECT_FILE_INDEX_LIMIT);
    CHECK(test_file_write(path_join(root, string_literal("late"), arena), {}));
    project_files_rebuild(&app, project_index);
    for (uint32_t frame = 0; frame < 20; frame += 1) app_run_frame(&app, nullptr, 0);
    CHECK(project_files_is_building(&app, project_index) &&
          app.projects[project_index].files.build_job_index == INVALID_INDEX);
    // Nothing is due because of it (app/job.h, job_allocate): the frame in which a job that was lent
    // an index is taken gives the index back and starts the build.
    CHECK(app_wait_timeout_seconds(&app) < 0.0);
    for (uint32_t index = 0; index < lent_count; index += 1) project_files_return_index(&app, lent[index]);
    app_run_frame(&app, nullptr, 0);
    app_run_until_idle(&app);
    CHECK(app_index_equals_model(project_index, root, nullptr, 0) && pool_holder_count() == 1);
    app_end();
    CHECK(pool_holder_count() == 0);
    arena_rewind(arena, 0);
}

int main() {
    app_tests_begin();
    test_git_environment_set(files.user_directory);
    model_arena = arena_create(256ull << 20);
    scratch_arena = arena_create(16ull << 20);
    tree_arena = arena_create(64ull << 20);
    test_names();
    test_random_trees();
    test_ignore_rules();
    test_ignored_project_directory();
    test_nested_work_trees();
    test_random_changes();
    test_limits();
    test_deep_chain();
    test_unreadable_directory();
    test_directories_removed_while_listed();
    test_huge_directory();
    test_app_follows_changes();
    test_app_requested_directories();
    test_app_many_events();
    test_app_project_directory_removed();
    test_app_project_closed_while_building();
    test_app_index_pool_full();
    arena_destroy(&tree_arena);
    arena_destroy(&scratch_arena);
    arena_destroy(&model_arena);
    test_files_end(&files);
    return test_finish("app_project_files");
}
