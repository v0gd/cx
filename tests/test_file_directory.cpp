#include "file_test_helpers.h"

// Resolving paths, listing directories and finding the user directories: spellings, limits, full
// arenas, values of CX_USER_DIRECTORY and a directory that grows while it is listed.

constexpr uint64_t TEST_ARENA_SIZE = 64ull << 20;

static void test_path_resolve_spells_every_component() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    // "Ä" decomposed in a directory name and in a file name, asked for precomposed and in the other case.
    String directory = test_path(&files, "A\xCC\x88 Dir");
    CHECK(mkdir(test_c_string(directory), 0755) == 0);
    String path = path_join(directory, string_literal("File A\xCC\x88.TXT"), &files.arena);
    CHECK(test_file_write(path, string_literal("x")));
    String asked = test_path(&files, "\xC3\xA4 dir/../\xC3\xA4 DIR/./file \xC3\xA4.txt");
    String resolved = {};
    FileResult result = file_path_resolve(asked, &files.arena, &resolved);
    if (result == FileResult::Ok) {
        // What readdir() says the two are called is the spelling on disk.
        DirectoryEntry *entries = nullptr;
        uint32_t entry_count = 0;
        bool is_truncated = false;
        CHECK(directory_list(files.directory, 10, &files.arena, &entries, &entry_count, &is_truncated) == FileResult::Ok);
        CHECK(entry_count == 1 && !is_truncated);
        String stored_directory = path_join(files.directory, entries[0].name, &files.arena);
        CHECK(directory_list(stored_directory, 10, &files.arena, &entries, &entry_count, &is_truncated) == FileResult::Ok);
        CHECK(entry_count == 1 && entries[0].kind == DirectoryEntryKind::File && !entries[0].is_symbolic_link);
        CHECK(string_equals(resolved, path_join(stored_directory, entries[0].name, &files.arena)));
    } else {
        // A volume that tells the two spellings apart has no such file.
        CHECK(result == FileResult::NotFound);
    }
    // A path that does not fit, and an arena that is full.
    uint8_t long_path[PATH_MAX + 10];
    memset(long_path, 'a', sizeof(long_path));
    long_path[0] = '/';
    CHECK(file_path_resolve({long_path, PATH_MAX}, &files.arena, &resolved) == FileResult::NotFound);
    CHECK(file_path_resolve({long_path, PATH_MAX - 1}, &files.arena, &resolved) != FileResult::Ok);
    Arena full_arena = arena_create(1);
    CHECK(arena_allocate(&full_arena, full_arena.reserved_size - 4, 1) != nullptr);
    uint64_t used_size = full_arena.used_size;
    CHECK(file_path_resolve(path, &full_arena, &resolved) == FileResult::ArenaFull);
    CHECK(resolved.data == nullptr && full_arena.used_size == used_size);
    arena_destroy(&full_arena);
    test_files_end(&files);
}

static void test_directory_list_limits() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    const char *names[] = {"plain", "with space", "new\nline", "\xFF\xFEinvalid", "-rf", "*", ".hidden", "\xE6\x97\xA5"};
    constexpr uint32_t NAME_COUNT = sizeof(names) / sizeof(names[0]);
    uint32_t made_count = 0;
    bool is_made[NAME_COUNT];
    for (uint32_t index = 0; index < NAME_COUNT; index += 1) {
        // Not every volume takes every name.
        is_made[index] = test_file_write(test_path(&files, names[index]), string_literal("x"));
        made_count += is_made[index] ? 1 : 0;
    }
    CHECK(made_count >= 6);
    DirectoryEntry *entries = nullptr;
    uint32_t entry_count = 7;
    bool is_truncated = true;
    uint32_t descriptor_count = test_open_descriptor_count();
    for (uint32_t entry_limit = 0; entry_limit <= made_count + 1; entry_limit += 1) {
        uint64_t used_size = files.arena.used_size;
        CHECK(directory_list(files.directory, entry_limit, &files.arena, &entries, &entry_count, &is_truncated) ==
              FileResult::Ok);
        CHECK(entry_count == minimum(entry_limit, made_count) && is_truncated == (entry_limit < made_count));
        for (uint32_t index = 0; index < entry_count; index += 1) {
            bool is_known = false;
            for (uint32_t name_index = 0; name_index < NAME_COUNT; name_index += 1) {
                is_known = is_known || (is_made[name_index] &&
                                        string_equals(entries[index].name, string_from_c_string(names[name_index])));
            }
            CHECK(is_known && entries[index].kind == DirectoryEntryKind::File &&
                  entries[index].name.data[entries[index].name.size] == 0);
            for (uint32_t other_index = 0; other_index < index; other_index += 1) {
                CHECK(!string_equals(entries[index].name, entries[other_index].name));
            }
        }
        arena_rewind(&files.arena, used_size);
    }
    // Every arena that is too small for the complete list is left as it was.
    for (uint64_t room_size = 0; room_size < made_count * sizeof(DirectoryEntry) + 64; room_size += 8) {
        Arena small_arena = arena_create(1);
        CHECK(arena_allocate(&small_arena, small_arena.reserved_size - room_size, 1) != nullptr);
        uint64_t used_size = small_arena.used_size;
        FileResult result = directory_list(files.directory, 100, &small_arena, &entries, &entry_count, &is_truncated);
        CHECK(result == FileResult::ArenaFull || (result == FileResult::Ok && entry_count == made_count));
        if (result == FileResult::ArenaFull)
            CHECK(small_arena.used_size == used_size && entries == nullptr && entry_count == 0 && !is_truncated);
        arena_destroy(&small_arena);
    }
    CHECK(directory_list(test_path(&files, "plain"), 10, &files.arena, &entries, &entry_count, &is_truncated) ==
          FileResult::NotFound);
    CHECK(directory_list(test_path(&files, "missing"), 10, &files.arena, &entries, &entry_count, &is_truncated) ==
          FileResult::NotFound);
    CHECK(directory_list({}, 10, &files.arena, &entries, &entry_count, &is_truncated) == FileResult::NotFound);
    CHECK(test_open_descriptor_count() == descriptor_count);
    test_files_end(&files);
}

static void test_user_directory_overrides() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    String path = {};
    uint32_t descriptor_count = test_open_descriptor_count();

    // An override that does not fit, with and without the name of the directory behind it.
    char long_override[PATH_MAX + 1];
    for (uint64_t size = PATH_MAX - 12; size <= PATH_MAX; size += 1) {
        memset(long_override, 'a', size);
        long_override[0] = '/';
        long_override[size] = 0;
        setenv("CX_USER_DIRECTORY", long_override, 1);
        CHECK(user_directory_path(UserDirectory::Settings, &files.arena, &path) != FileResult::Ok && path.data == nullptr);
        FileRecovery *recoveries = nullptr;
        uint32_t recovery_count = 0;
        file_recovery_list(10, &files.arena, &recoveries, &recovery_count);
        CHECK(recovery_count == 0);
    }
    // A file on the way, and a link that leads nowhere.
    CHECK(test_file_write(test_path(&files, "file"), string_literal("x")));
    setenv("CX_USER_DIRECTORY", test_c_string(test_path(&files, "file/below")), 1);
    CHECK(user_directory_path(UserDirectory::State, &files.arena, &path) == FileResult::NotFound);
    CHECK(symlink("nowhere", test_c_string(test_path(&files, "dangling"))) == 0);
    setenv("CX_USER_DIRECTORY", test_c_string(test_path(&files, "dangling")), 1);
    CHECK(user_directory_path(UserDirectory::Cache, &files.arena, &path) != FileResult::Ok);
    CHECK(test_directory_entry_count(files.directory) == 2);
    // A link to a directory is followed, and separators at the end do not count.
    CHECK(mkdir(test_c_string(test_path(&files, "real")), 0700) == 0);
    CHECK(symlink("real", test_c_string(test_path(&files, "link"))) == 0);
    setenv("CX_USER_DIRECTORY", test_c_string(test_path(&files, "link///")), 1);
    CHECK(user_directory_path(UserDirectory::Cache, &files.arena, &path) == FileResult::Ok);
    CHECK(string_equals(path, test_path(&files, "link/cache")));
    CHECK(test_path_exists(test_path(&files, "real/cache")));
    // An arena that is full: the directory may be made, the arena is as it was.
    Arena full_arena = arena_create(1);
    CHECK(arena_allocate(&full_arena, full_arena.reserved_size - 4, 1) != nullptr);
    uint64_t used_size = full_arena.used_size;
    CHECK(user_directory_path(UserDirectory::Settings, &full_arena, &path) == FileResult::ArenaFull);
    CHECK(path.data == nullptr && full_arena.used_size == used_size);
    arena_destroy(&full_arena);
    CHECK(test_open_descriptor_count() == descriptor_count);

    setenv("CX_USER_DIRECTORY", test_c_string(files.user_directory), 1);
    test_files_end(&files);
}

// Whatever CX_USER_DIRECTORY looks like, the paths of the user directories are absolute and have
// single separators.
static void test_user_directory_paths_are_absolute() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    int32_t start_directory = open(".", O_RDONLY | O_DIRECTORY);
    CHECK(start_directory >= 0 && chdir(test_c_string(files.directory)) == 0);
    char working_directory[PATH_MAX];
    CHECK(getcwd(working_directory, sizeof(working_directory)) != nullptr);
    String expected =
        path_join(string_from_c_string(working_directory), string_literal("relative/user/settings"), &files.arena);
    String path = {};

    const char *relative_values[] = {"relative/user", "relative//user///", "./relative/./user/.", "relative/user/"};
    for (uint32_t index = 0; index < sizeof(relative_values) / sizeof(relative_values[0]); index += 1) {
        setenv("CX_USER_DIRECTORY", relative_values[index], 1);
        CHECK(user_directory_path(UserDirectory::Settings, &files.arena, &path) == FileResult::Ok);
        CHECK(string_equals(path, expected));
    }
    CHECK(test_path_exists(expected) && test_directory_entry_count(files.directory) == 1);
    setenv("CX_USER_DIRECTORY", ".", 1);
    CHECK(user_directory_path(UserDirectory::Cache, &files.arena, &path) == FileResult::Ok);
    CHECK(string_equals(path, path_join(string_from_c_string(working_directory), string_literal("cache"), &files.arena)));

    // A recovery is offered under an absolute path as well.
    setenv("CX_USER_DIRECTORY", "relative/user", 1);
    String recovery_directory =
        path_join(string_from_c_string(working_directory), string_literal("relative/user/state/recovery"), &files.arena);
    CHECK(mkdir("relative/user/state", 0700) == 0 && mkdir("relative/user/state/recovery", 0700) == 0);
    CHECK(test_file_write(path_join(recovery_directory, string_literal("0123456789ABCDEF.content"), &files.arena),
                          string_literal("text")));
    CHECK(test_file_write(path_join(recovery_directory, string_literal("0123456789ABCDEF.path"), &files.arena),
                          string_literal("/a/file.txt")));
    FileRecovery *recoveries = nullptr;
    uint32_t recovery_count = 0;
    CHECK(file_recovery_list(10, &files.arena, &recoveries, &recovery_count) == FileResult::Ok && recovery_count == 1);
    if (recovery_count == 1) {
        CHECK(string_equals(recoveries[0].recovery_path,
                            path_join(recovery_directory, string_literal("0123456789ABCDEF.content"), &files.arena)));
    }

    // An absolute value with separators wherever one can stand.
    StringBuilder doubled = string_builder_create(2 * PATH_MAX, &files.arena);
    for (uint64_t offset = 0; offset < files.directory.size; offset += 1) {
        string_builder_append_byte(&doubled, files.directory.data[offset]);
        if (files.directory.data[offset] == '/') string_builder_append_byte(&doubled, '/');
    }
    string_builder_append(&doubled, string_literal("//deep///"));
    string_builder_append_byte(&doubled, 0);
    setenv("CX_USER_DIRECTORY", (const char *)doubled.data, 1);
    CHECK(user_directory_path(UserDirectory::State, &files.arena, &path) == FileResult::Ok);
    CHECK(string_equals(path, test_path(&files, "deep/state")));

    CHECK(fchdir(start_directory) == 0);
    close(start_directory);
    setenv("CX_USER_DIRECTORY", test_c_string(files.user_directory), 1);
    test_files_end(&files);
}

// Adds files to a directory while the main thread lists it.
struct DirectoryFiller {
    String directory;       // immutable while the thread runs
    uint32_t file_count;    // how many files to make
    pthread_t thread;
    std::atomic<uint32_t> made_count;
    std::atomic<bool> is_done;
};

// The entry point the OS demands for a thread.
static void *directory_filler_run(void *argument) {
    DirectoryFiller *filler = (DirectoryFiller *)argument;
    int32_t directory_descriptor = open(test_c_string(filler->directory), O_RDONLY | O_DIRECTORY);
    for (uint32_t index = 0; index < filler->file_count && directory_descriptor >= 0; index += 1) {
        char name[32];
        snprintf(name, sizeof(name), "added-%u", index);
        int32_t descriptor = openat(directory_descriptor, name, O_WRONLY | O_CREAT, 0644);
        if (descriptor >= 0) close(descriptor);
        filler->made_count.store(index + 1);
    }
    if (directory_descriptor >= 0) close(directory_descriptor);
    filler->is_done.store(true);
    return nullptr;
}

// is_truncated says that entry_limit was reached. A directory that grows while it is listed is
// listed as it was at some moment of the call, and is not truncated.
static void test_directory_list_of_growing_directory() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    constexpr uint32_t OLD_COUNT = 300;
    constexpr uint32_t ADDED_COUNT = 6000;
    String directory = test_path(&files, "growing");
    CHECK(mkdir(test_c_string(directory), 0700) == 0);
    for (uint32_t index = 0; index < OLD_COUNT; index += 1) {
        StringBuilder name = string_builder_create(32, &files.arena);
        string_builder_append(&name, string_literal("old-"));
        string_builder_append_uint64(&name, index);
        CHECK(test_file_write(path_join(directory, string_builder_string(&name), &files.arena), {}));
    }

    DirectoryFiller filler = {};
    filler.directory = directory;
    filler.file_count = ADDED_COUNT;
    CHECK(pthread_create(&filler.thread, nullptr, directory_filler_run, &filler) == 0);
    uint32_t list_count = 0;
    uint32_t truncated_count = 0;
    uint32_t grown_count = 0;
    bool is_last = false;
    while (!is_last) {
        // One more listing when the directory has stopped growing.
        is_last = filler.is_done.load();
        uint64_t used_size = files.arena.used_size;
        uint32_t made_count_before = filler.made_count.load();
        DirectoryEntry *entries = nullptr;
        uint32_t entry_count = 0;
        bool is_truncated = true;
        CHECK(directory_list(directory, OLD_COUNT + ADDED_COUNT, &files.arena, &entries, &entry_count, &is_truncated) ==
              FileResult::Ok);
        uint32_t made_count_after = filler.made_count.load();
        list_count += 1;
        truncated_count += is_truncated ? 1 : 0;
        grown_count += made_count_after > made_count_before ? 1 : 0;
        // The file that is being made while made_count is read may be listed too.
        CHECK(entry_count >= OLD_COUNT + made_count_before && entry_count <= OLD_COUNT + made_count_after + 1);
        bool has_expected_entries = true;
        for (uint32_t index = 0; index < entry_count; index += 1) {
            bool is_expected = string_starts_with(entries[index].name, string_literal("old-")) ||
                               string_starts_with(entries[index].name, string_literal("added-"));
            has_expected_entries = has_expected_entries && is_expected && entries[index].kind == DirectoryEntryKind::File;
        }
        CHECK(has_expected_entries);
        if (is_last) CHECK(entry_count == OLD_COUNT + ADDED_COUNT);
        arena_rewind(&files.arena, used_size);
    }
    CHECK(pthread_join(filler.thread, nullptr) == 0);
    CHECK(truncated_count == 0);
    // The test is worth something only when the directory grew under some of the listings.
    CHECK(grown_count > 0 && list_count > 1);

    // The limit still cuts, at the limit and nowhere else.
    DirectoryEntry *entries = nullptr;
    uint32_t entry_count = 0;
    bool is_truncated = false;
    uint32_t total_count = OLD_COUNT + ADDED_COUNT;
    CHECK(directory_list(directory, total_count - 1, &files.arena, &entries, &entry_count, &is_truncated) == FileResult::Ok);
    CHECK(entry_count == total_count - 1 && is_truncated);
    CHECK(directory_list(directory, total_count, &files.arena, &entries, &entry_count, &is_truncated) == FileResult::Ok);
    CHECK(entry_count == total_count && !is_truncated);
    CHECK(directory_list(directory, UINT32_MAX, &files.arena, &entries, &entry_count, &is_truncated) == FileResult::Ok);
    CHECK(entry_count == total_count && !is_truncated);
    test_files_end(&files);
}

int main() {
    test_path_resolve_spells_every_component();
    test_directory_list_limits();
    test_user_directory_overrides();
    test_user_directory_paths_are_absolute();
    test_directory_list_of_growing_directory();
    return test_finish("file_directory");
}
