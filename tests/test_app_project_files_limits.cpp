#include <pthread.h>

#include "platform/platform_test.h"
#include "test_app_project_files_model.h"
#include "test_app_project_files_tree.h"

// Every limit of an index reached exactly and exceeded by one, and what a build leaves behind:
// no open file, whether it ran to its end or was cancelled.

static Arena model_arena;
static Arena scratch_arena;
static Arena tree_arena;

static ProjectFileBuildResult index_build(ProjectFileIndex *index, String root, const ProjectFileLimits *limits,
                                          JobControl *control) {
    static uint64_t generation = 0;
    generation += 1;
    ProjectFileIndexRequest request = {};
    request.project_path = root;
    request.limits = limits != nullptr ? *limits : project_file_limits_default();
    request.limits.build_nanoseconds_limit = UINT64_MAX;
    request.generation = generation;
    uint64_t used_size = scratch_arena.used_size;
    ProjectFileBuildResult result = project_file_index_create(index, &request, &scratch_arena, control);
    CHECK(scratch_arena.used_size == used_size);
    CHECK(result == ProjectFileBuildResult::Built || (index->entries == nullptr && index->arena.memory == nullptr));
    return result;
}

// What holds for every index, whatever was cut from it: the entries of a directory follow it in
// the stated order, and a limit that kept entries out is told on the index and on a directory.
static bool index_is_consistent(const ProjectFileIndex *index) {
    if (index->entry_count == 0) return false;
    const ProjectFileEntry *root = &index->entries[0];
    bool is_consistent = root->parent_index == INVALID_INDEX && root->depth == 0 && root->name_size == 0 &&
                         root->end_index == index->entry_count && root->kind == ProjectFileKind::Directory;
    uint32_t directory_count = 1;
    uint64_t names_size = 0;
    bool has_truncated_directory = root->is_truncated;
    for (uint32_t entry_index = 1; entry_index < index->entry_count && is_consistent; entry_index += 1) {
        const ProjectFileEntry *entry = &index->entries[entry_index];
        is_consistent = entry->parent_index < entry_index && entry->end_index > entry_index &&
                        entry->name_offset == names_size && entry->name_size > 0;
        if (!is_consistent) break;
        const ProjectFileEntry *parent = &index->entries[entry->parent_index];
        bool is_directory = entry->kind == ProjectFileKind::Directory;
        is_consistent = parent->kind == ProjectFileKind::Directory && parent->is_listed &&
                        entry->end_index <= parent->end_index && entry->depth == parent->depth + 1 &&
                        (is_directory || entry->end_index == entry_index + 1) &&
                        (is_directory || (!entry->is_listed && !entry->is_truncated && !entry->is_unreadable)) &&
                        (entry->is_listed || entry->end_index == entry_index + 1);
        // The entry before it in the same directory comes first in the order.
        uint32_t before = entry->parent_index + 1;
        while (before != entry_index && index->entries[before].end_index != entry_index)
            before = index->entries[before].end_index;
        if (before != entry_index && is_consistent) {
            FileModelEntry a = {};
            FileModelEntry b = {};
            a.name = project_file_index_name(index, before);
            a.kind = index->entries[before].kind;
            b.name = project_file_index_name(index, entry_index);
            b.kind = entry->kind;
            is_consistent = file_model_is_before(&a, &b);
        }
        names_size += entry->name_size;
        directory_count += is_directory ? 1 : 0;
        has_truncated_directory = has_truncated_directory || entry->is_truncated;
    }
    return is_consistent && names_size == index->names_size && directory_count == index->directory_count &&
           has_truncated_directory == index->is_truncated;
}

// Every entry of the index is in the model, and a directory that says it is listed whole has
// all the entries the model has for it.
static bool index_is_part_of_tree(const ProjectFileIndex *index, String root) {
    uint64_t used_size = model_arena.used_size;
    String list_path = path_join(files.user_directory, string_literal("asked-paths"), &model_arena);
    FileModel model = file_model_create(root, nullptr, 0, list_path, &model_arena);
    uint8_t path[PROJECT_FILE_PATH_SIZE_LIMIT];
    bool is_part = true;
    for (uint32_t entry_index = 0; entry_index < index->entry_count && is_part; entry_index += 1) {
        const ProjectFileEntry *entry = &index->entries[entry_index];
        uint64_t path_size = 0;
        is_part = project_file_index_path(index, entry_index, path, sizeof(path), &path_size);
        uint32_t model_index = 0;
        while (model_index < model.entry_count && !string_equals(model.entries[model_index].path, {path, path_size}))
            model_index += 1;
        is_part = is_part && model_index < model.entry_count && model.entries[model_index].kind == entry->kind;
        if (!is_part || !entry->is_listed || entry->is_truncated) continue;
        uint32_t child_count = 0;
        uint32_t model_child_count = 0;
        for (uint32_t child = project_file_index_first_child(index, entry_index); child != INVALID_INDEX;
             child = project_file_index_next_sibling(index, child)) {
            child_count += 1;
        }
        for (uint32_t child = model_index + 1; child < model.entries[model_index].end_index;
             child = model.entries[child].end_index) {
            model_child_count += 1;
        }
        is_part = child_count == model_child_count;
    }
    arena_rewind(&model_arena, used_size);
    return is_part;
}

static bool index_equals_tree(const ProjectFileIndex *index, String root) {
    uint64_t used_size = model_arena.used_size;
    String list_path = path_join(files.user_directory, string_literal("asked-paths"), &model_arena);
    FileModel model = file_model_create(root, nullptr, 0, list_path, &model_arena);
    bool is_equal = file_model_equals_index(&model, index);
    arena_rewind(&model_arena, used_size);
    return is_equal;
}

static uint32_t truncated_directory_count(const ProjectFileIndex *index) {
    uint32_t count = 0;
    for (uint32_t entry_index = 0; entry_index < index->entry_count; entry_index += 1)
        count += index->entries[entry_index].is_truncated ? 1 : 0;
    return count;
}

// 21 entries with the project directory, 44 bytes of names, 10 entries in the directory "wide".
static void test_limits_reached_exactly() {
    Arena *arena = &tree_arena;
    String root = path_join(files.directory, string_literal("exact"), arena);
    test_git_run(arena, files.directory,
                 "mkdir -p exact/one exact/two exact/wide && cd exact && touch f1 f2 one/a1 one/a2 "
                 "two/b1 two/b2 two/b3 wide/w0 wide/w1 wide/w2 wide/w3 wide/w4 wide/w5 wide/w6 "
                 "wide/w7 wide/w8 && mkdir wide/w9");
    ProjectFileIndex whole = {};
    CHECK(index_build(&whole, root, nullptr, nullptr) == ProjectFileBuildResult::Built);
    CHECK(index_equals_tree(&whole, root) && index_is_consistent(&whole));
    CHECK(whole.entry_count == 21 && whole.names_size == 44);
    uint32_t wide = project_file_index_find(&whole, string_literal("wide"));
    CHECK(wide != INVALID_INDEX && whole.entries[wide].end_index - wide - 1 == 10);

    for (uint32_t which = 0; which < 3; which += 1) {
        for (uint32_t below = 0; below < 2; below += 1) {
            ProjectFileLimits limits = project_file_limits_default();
            if (which == 0) limits.entry_limit = 21 - below;
            if (which == 1) limits.names_size_limit = 44 - below;
            if (which == 2) limits.directory_entry_limit = 10 - below;
            ProjectFileIndex index = {};
            CHECK(index_build(&index, root, &limits, nullptr) == ProjectFileBuildResult::Built);
            CHECK(index_is_consistent(&index) && index.is_complete && index_is_part_of_tree(&index, root));
            if (below == 0) {
                CHECK(!index.is_truncated && index.entry_count == 21 && index_equals_tree(&index, root));
            } else {
                // One entry does not fit: the index says so, and exactly one directory lacks entries.
                CHECK(index.is_truncated && index.entry_count == 20 && truncated_directory_count(&index) == 1);
                CHECK(which != 2 || index.entries[project_file_index_find(&index, string_literal("wide"))].is_truncated);
            }
            project_file_index_destroy(&index);
        }
    }
    project_file_index_destroy(&whole);
    arena_rewind(arena, 0);
}

// A chain of directories as deep as the depth limit allows, and one deeper.
static void test_depth_limit_reached_exactly() {
    Arena *arena = &tree_arena;
    for (uint32_t beyond = 0; beyond < 2; beyond += 1) {
        String root = path_join(files.directory, beyond == 0 ? string_literal("depth0") : string_literal("depth1"), arena);
        CHECK(mkdir(string_to_c_string(root, arena), 0755) == 0);
        CHECK(chdir(string_to_c_string(root, arena)) == 0);
        // Directories at depth 1 to 127, each with a file beside the next directory; the file of
        // the last one lies at depth 128. One deeper: a directory at depth 128 with a file in it.
        for (uint32_t depth = 1; depth < PROJECT_FILE_DEPTH_LIMIT + beyond; depth += 1) {
            CHECK(mkdir("d", 0755) == 0 && chdir("d") == 0);
            CHECK(test_file_write(string_literal("f"), {}));
        }
        CHECK(chdir(test_c_string(files.directory)) == 0);
        ProjectFileIndex index = {};
        CHECK(index_build(&index, root, nullptr, nullptr) == ProjectFileBuildResult::Built);
        CHECK(index_is_consistent(&index) && index.is_complete);
        // The directories stand first, one below the other; the file at depth 128 follows the last one.
        const ProjectFileEntry *deepest_file = &index.entries[PROJECT_FILE_DEPTH_LIMIT + beyond];
        CHECK(deepest_file->depth == PROJECT_FILE_DEPTH_LIMIT && deepest_file->kind == ProjectFileKind::File);
        if (beyond == 0) {
            CHECK(!index.is_truncated && index.entry_count == 1 + 2 * (PROJECT_FILE_DEPTH_LIMIT - 1));
        } else {
            CHECK(index.is_truncated && index.entry_count == 2 + 2 * (PROJECT_FILE_DEPTH_LIMIT - 1));
            CHECK(truncated_directory_count(&index) == 1);
            const ProjectFileEntry *deepest = &index.entries[PROJECT_FILE_DEPTH_LIMIT];
            CHECK(deepest->kind == ProjectFileKind::Directory && deepest->is_truncated && !deepest->is_listed &&
                  deepest->depth == PROJECT_FILE_DEPTH_LIMIT);
        }
        project_file_index_destroy(&index);
    }
    arena_rewind(arena, 0);
}

// A directory at the depth limit that holds nothing, or nothing but a ".git", is listed whole:
// nothing of it is cut. And every directory on the way down to it is a work tree of its own, as
// many as PROJECT_FILE_WORK_TREE_DEPTH_LIMIT allows: the rules of the last one are applied.
static void test_work_tree_at_every_depth() {
    Arena *arena = &tree_arena;
    String root = path_join(files.directory, string_literal("nested"), arena);
    test_git_run(arena, files.directory, "mkdir nested && git init -q nested && git init -q template");
    String template_path = path_join(files.directory, string_literal("template/.git"), arena);
    CHECK(chdir(string_to_c_string(root, arena)) == 0);
    for (uint32_t depth = 1; depth <= PROJECT_FILE_DEPTH_LIMIT; depth += 1) {
        CHECK(mkdir("d", 0755) == 0 && chdir("d") == 0);
        test_git_run(arena, string_literal("."), "cp -R '%s' .git", string_to_c_string(template_path, arena));
        if (depth < PROJECT_FILE_DEPTH_LIMIT) CHECK(test_file_write(string_literal("f"), {}));
        if (depth == PROJECT_FILE_DEPTH_LIMIT - 1)
            CHECK(test_file_write(string_literal(".gitignore"), string_literal("f\n")));
    }
    CHECK(chdir(test_c_string(files.directory)) == 0);
    ProjectFileIndex index = {};
    CHECK(index_build(&index, root, nullptr, nullptr) == ProjectFileBuildResult::Built);
    CHECK(index_is_consistent(&index) && index.is_complete && !index.is_truncated && index.has_ignore_rules);
    // 128 directories below the project directory, a file in all but the last, one .gitignore.
    CHECK(index.entry_count == 1 + PROJECT_FILE_DEPTH_LIMIT + (PROJECT_FILE_DEPTH_LIMIT - 1) + 1);
    CHECK(index.ignore_file_count == PROJECT_FILE_DEPTH_LIMIT - 1);
    const ProjectFileEntry *deepest = &index.entries[PROJECT_FILE_DEPTH_LIMIT];
    CHECK(deepest->kind == ProjectFileKind::Directory && deepest->depth == PROJECT_FILE_DEPTH_LIMIT && deepest->is_listed &&
          !deepest->is_truncated && deepest->end_index == PROJECT_FILE_DEPTH_LIMIT + 1);
    uint32_t ignored_count = 0;
    for (uint32_t entry_index = 0; entry_index < index.entry_count; entry_index += 1) {
        const ProjectFileEntry *entry = &index.entries[entry_index];
        ignored_count += entry->is_ignored ? 1 : 0;
        if (entry->is_ignored) CHECK(entry->kind == ProjectFileKind::File && entry->depth == PROJECT_FILE_DEPTH_LIMIT);
    }
    CHECK(ignored_count == 1);
    project_file_index_destroy(&index);
    arena_rewind(arena, 0);
}

// Names of 255 bytes at every level: the last directory whose path fits into PATH_MAX is
// listed, with names in it that no path of PATH_MAX bytes reaches; a directory one byte past is
// an entry that says it cannot be read.
static void test_path_limit_reached_exactly() {
    Arena *arena = &tree_arena;
    String root = path_join(files.directory, string_literal("paths"), arena);
    CHECK(mkdir(string_to_c_string(root, arena), 0755) == 0);
    CHECK(chdir(string_to_c_string(root, arena)) == 0);
    char name[256];
    uint64_t path_size = root.size;
    uint32_t level_count = 0;
    // The path of the last directory has PATH_MAX - 1 bytes, the most open() takes.
    while (path_size < PATH_MAX - 1) {
        uint64_t name_size = minimum<uint64_t>(255, PATH_MAX - 1 - path_size - 1);
        if (PATH_MAX - 1 - path_size - 1 - name_size == 1) name_size -= 1;
        memset(name, 'a' + (int)(level_count % 26), name_size);
        name[name_size] = 0;
        CHECK(mkdir(name, 0755) == 0 && chdir(name) == 0);
        path_size += 1 + name_size;
        level_count += 1;
    }
    CHECK(path_size == PATH_MAX - 1 && level_count >= 4);
    memset(name, 'z', 255);
    name[255] = 0;
    // No path from the root reaches these two, so test_file_write cannot tell where they lie. The
    // directories on the way were made above, one by one, in the directory of this test.
    int32_t descriptor = open(name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644);
    CHECK(descriptor >= 0 && close(descriptor) == 0);
    CHECK(mkdir("d", 0755) == 0);
    descriptor = open("d/unreachable", O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644);
    CHECK(descriptor >= 0 && close(descriptor) == 0);
    CHECK(chdir(test_c_string(files.directory)) == 0);

    ProjectFileIndex index = {};
    CHECK(index_build(&index, root, nullptr, nullptr) == ProjectFileBuildResult::Built);
    CHECK(index_is_consistent(&index) && index.is_complete && !index.is_truncated);
    CHECK(index.entry_count == 1 + level_count + 2);
    const ProjectFileEntry *deepest_listed = &index.entries[level_count];
    const ProjectFileEntry *beyond = &index.entries[level_count + 1];
    const ProjectFileEntry *long_file = &index.entries[level_count + 2];
    CHECK(deepest_listed->is_listed && !deepest_listed->is_unreadable && deepest_listed->end_index == index.entry_count);
    CHECK(beyond->kind == ProjectFileKind::Directory && beyond->is_unreadable && !beyond->is_listed &&
          !beyond->is_truncated);
    CHECK(long_file->kind == ProjectFileKind::File && long_file->name_size == 255);
    uint8_t path[PROJECT_FILE_PATH_SIZE_LIMIT];
    uint64_t relative_size = 0;
    CHECK(project_file_index_path(&index, level_count + 2, path, sizeof(path), &relative_size));
    CHECK(relative_size == PATH_MAX - 1 - root.size - 1 + 1 + 255);
    CHECK(project_file_index_find(&index, {path, relative_size}) == level_count + 2);
    // A buffer one byte too small is refused and not written past.
    uint8_t small[PROJECT_FILE_PATH_SIZE_LIMIT];
    memset(small, 0x5A, sizeof(small));
    uint64_t small_size = 77;
    CHECK(!project_file_index_path(&index, level_count + 2, small, relative_size - 1, &small_size) && small_size == 0);
    CHECK(small[0] == 0x5A && small[relative_size - 1] == 0x5A);
    CHECK(project_file_index_path(&index, level_count + 2, small, relative_size, &small_size) &&
          small_size == relative_size);
    CHECK(small[relative_size] == 0x5A);
    project_file_index_destroy(&index);
    arena_rewind(arena, 0);
}

static uint32_t open_descriptor_count() {
    uint32_t count = 0;
    int32_t limit = getdtablesize();
    for (int32_t descriptor = 0; descriptor < limit && descriptor < 4096; descriptor += 1)
        count += fcntl(descriptor, F_GETFD) != -1 ? 1 : 0;
    return count;
}

static JobControl cancel_control;
static std::atomic<uint64_t> cancel_delay_nanoseconds;

static void *cancel_thread_entry(void *) {
    uint64_t start = time_now_nanoseconds();
    while (time_now_nanoseconds() - start < cancel_delay_nanoseconds.load()) {}
    cancel_control.is_cancel_requested.store(true);
    return nullptr;
}

// A thousand builds, a part of them cancelled at a random moment: no descriptor stays open.
static void test_no_descriptor_stays_open() {
    Arena *arena = &tree_arena;
    uint64_t seed = 0xF11E5;
    String root = path_join(files.directory, string_literal("descriptors"), arena);
    file_tree_create(root, &seed, 400, true, arena);
    test_git_run(arena, root, "mkdir -p inner/deep && git init -q inner && git init -q inner/deep && touch inner/deep/x");
    ProjectFileIndex index = {};
    uint64_t start = time_now_nanoseconds();
    CHECK(index_build(&index, root, nullptr, nullptr) == ProjectFileBuildResult::Built);
    uint64_t build_nanoseconds = time_now_nanoseconds() - start;
    project_file_index_destroy(&index);
    uint32_t descriptor_count = open_descriptor_count();
    uint32_t cancelled_count = 0;
    for (uint32_t round = 0; round < 1000; round += 1) {
        cancel_control.is_cancel_requested.store(false);
        bool is_cancelled_late = round % 4 == 1;
        pthread_t thread = {};
        if (round % 4 == 0) cancel_control.is_cancel_requested.store(true);
        if (is_cancelled_late) {
            cancel_delay_nanoseconds.store(random_next(&seed) % (build_nanoseconds + 1));
            CHECK(pthread_create(&thread, nullptr, cancel_thread_entry, nullptr) == 0);
        }
        ProjectFileBuildResult result = index_build(&index, root, nullptr, &cancel_control);
        if (is_cancelled_late) pthread_join(thread, nullptr);
        CHECK(result == ProjectFileBuildResult::Built || result == ProjectFileBuildResult::Cancelled);
        CHECK(round % 4 != 0 || result == ProjectFileBuildResult::Cancelled);
        cancelled_count += result == ProjectFileBuildResult::Cancelled ? 1 : 0;
        project_file_index_destroy(&index);
    }
    // On a busy machine every request of the 250 rounds above can come after its build ended.
    // Then more builds are run until one request comes in time.
    start = time_now_nanoseconds();
    while (cancelled_count == 250 && test_seconds_since(start) < TEST_PATIENCE_SECONDS) {
        cancel_control.is_cancel_requested.store(false);
        cancel_delay_nanoseconds.store(random_next(&seed) % (build_nanoseconds / 4 + 1));
        pthread_t thread = {};
        CHECK(pthread_create(&thread, nullptr, cancel_thread_entry, nullptr) == 0);
        ProjectFileBuildResult result = index_build(&index, root, nullptr, &cancel_control);
        pthread_join(thread, nullptr);
        CHECK(result == ProjectFileBuildResult::Built || result == ProjectFileBuildResult::Cancelled);
        cancelled_count += result == ProjectFileBuildResult::Cancelled ? 1 : 0;
        project_file_index_destroy(&index);
    }
    CHECK(cancelled_count > 250 && cancelled_count < 750);
    CHECK(open_descriptor_count() == descriptor_count);
    arena_rewind(arena, 0);
}

// A directory of many names under many rules that each take a pass over a name: judging them
// takes long, and a build that is cancelled meanwhile ends soon, not when the directory is done.
static void test_cancellation_while_rules_are_applied() {
    Arena *arena = &tree_arena;
    String root = path_join(files.directory, string_literal("slow"), arena);
    test_git_run(arena, files.directory,
                 "mkdir slow && cd slow && git init -q . && "
                 "for i in $(seq 1 1500); do echo > name-of-a-file-$i; done");
    StringBuilder rules = string_builder_create(1 << 20, arena);
    for (uint32_t index = 0; index < 1000; index += 1) {
        string_builder_append(&rules, string_literal("*q"));
        string_builder_append_uint64(&rules, index);
        string_builder_append(&rules, string_literal("*z*\n"));
    }
    CHECK(test_file_write(path_join(root, string_literal(".gitignore"), arena), string_builder_string(&rules)));
    ProjectFileIndex index = {};
    cancel_control.is_cancel_requested.store(false);
    uint64_t start = time_now_nanoseconds();
    CHECK(index_build(&index, root, nullptr, &cancel_control) == ProjectFileBuildResult::Built);
    uint64_t whole_nanoseconds = time_now_nanoseconds() - start;
    CHECK(index.entry_count == 1502 && !index.is_ignore_truncated);
    project_file_index_destroy(&index);

    // Without a look inside the directory the build would end as Built: it has one directory.
    // The thread that cancels can be late on a busy machine, so it is tried until it is in time.
    bool is_cancelled = false;
    uint64_t cancelled_nanoseconds = 0;
    uint64_t attempts_start = time_now_nanoseconds();
    while (!is_cancelled && test_seconds_since(attempts_start) < TEST_PATIENCE_SECONDS) {
        pthread_t thread = {};
        cancel_control.is_cancel_requested.store(false);
        cancel_delay_nanoseconds.store(whole_nanoseconds / 8);
        CHECK(pthread_create(&thread, nullptr, cancel_thread_entry, nullptr) == 0);
        start = time_now_nanoseconds();
        ProjectFileBuildResult result = index_build(&index, root, nullptr, &cancel_control);
        cancelled_nanoseconds = time_now_nanoseconds() - start;
        pthread_join(thread, nullptr);
        is_cancelled = result == ProjectFileBuildResult::Cancelled;
        project_file_index_destroy(&index);
    }
    CHECK(is_cancelled);
    printf("1500 names under 1000 rules: %.1f ms, cancelled after %.1f ms: ended after %.1f ms\n",
           (double)whole_nanoseconds / 1e6, (double)whole_nanoseconds / 8e6, (double)cancelled_nanoseconds / 1e6);
    arena_rewind(arena, 0);
}

// The scratch arena with every amount of room from none to plenty: a build is refused, or it
// delivers what a build with room to spare delivers, and never anything else.
static void test_scratch_of_every_size() {
    Arena *arena = &tree_arena;
    String root = path_join(files.directory, string_literal("scratch"), arena);
    test_git_run(
        arena, files.directory,
        "mkdir -p 'scratch/e\xcc\x81te\xcc\x81/sub' scratch/inner/deep scratch/plain && cd scratch && git init -q . && "
        "git init -q inner && git init -q inner/deep && printf '\xc3\xa9t\xc3\xa9/*.o\n*.log\n' > .gitignore && "
        "printf '*.tmp\n' > inner/.git/info/exclude && printf 'x*\n' > inner/deep/.gitignore && "
        "touch 'e\xcc\x81te\xcc\x81/a.o' 'e\xcc\x81te\xcc\x81/sub/b.o' 'e\xcc\x81te\xcc\x81/c.c' plain/d.log "
        "inner/e.tmp inner/f.log inner/deep/x1 inner/deep/y1");
    ProjectFileIndex reference = {};
    CHECK(index_build(&reference, root, nullptr, nullptr) == ProjectFileBuildResult::Built);
    CHECK(index_equals_tree(&reference, root) && reference.has_ignore_rules);

    Arena small = arena_create(1 << 20);
    ProjectFileIndexRequest request = {};
    request.project_path = root;
    request.limits = project_file_limits_default();
    request.limits.build_nanoseconds_limit = UINT64_MAX;
    request.generation = 1;
    uint32_t refused_count = 0;
    uint32_t built_count = 0;
    uint32_t wrong_count = 0;
    for (uint64_t free_size = 0; free_size <= 128 * 1024; free_size += 384) {
        arena_rewind(&small, 0);
        CHECK(arena_allocate(&small, small.reserved_size - free_size, 1) != nullptr);
        uint64_t used_size = small.used_size;
        ProjectFileIndex index = {};
        ProjectFileBuildResult result = project_file_index_create(&index, &request, &small, nullptr);
        CHECK(small.used_size == used_size);
        if (result == ProjectFileBuildResult::ScratchFull) {
            refused_count += 1;
            CHECK(index.entries == nullptr && index.arena.memory == nullptr);
        } else {
            built_count += 1;
            bool is_same = result == ProjectFileBuildResult::Built && file_index_equals_index(&index, &reference) &&
                           index.ignore_fingerprint == reference.ignore_fingerprint;
            wrong_count += is_same ? 0 : 1;
            if (!is_same && wrong_count == 1) fprintf(stderr, "with %llu bytes of scratch\n", (unsigned long long)free_size);
        }
        project_file_index_destroy(&index);
    }
    CHECK(wrong_count == 0);
    CHECK(refused_count > 50 && built_count > 50);
    arena_destroy(&small);
    project_file_index_destroy(&reference);
    arena_rewind(arena, 0);
}

int main() {
    app_tests_begin();
    test_git_environment_set(files.user_directory);
    model_arena = arena_create(256ull << 20);
    scratch_arena = arena_create(16ull << 20);
    tree_arena = arena_create(64ull << 20);
    test_limits_reached_exactly();
    test_depth_limit_reached_exactly();
    test_work_tree_at_every_depth();
    test_path_limit_reached_exactly();
    test_no_descriptor_stays_open();
    test_cancellation_while_rules_are_applied();
    test_scratch_of_every_size();
    arena_destroy(&tree_arena);
    arena_destroy(&scratch_arena);
    arena_destroy(&model_arena);
    test_files_end(&files);
    return test_finish("app_project_files_limits");
}
