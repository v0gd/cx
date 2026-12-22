#pragma once

#include <dirent.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "app_test_helpers.h"
#include "test_git_fixture.h"

// A random directory tree on disk and random changes to it. Every change notes the directories
// whose entries it created, removed, renamed or wrote to, relative to the root: what the platform
// reports as DirectoryChange events. A directory that moved is not noted itself, and neither is
// anything below it: only the directories it left and arrived in.

constexpr uint32_t FILE_TREE_CHANGE_LIMIT = 256;

struct FileTreeChanges {
    String directories[FILE_TREE_CHANGE_LIMIT];
    uint32_t count;
};

struct FileTreeListing {
    String *names;
    bool *is_directory;
    uint32_t count;
};

static const char *const FILE_TREE_NAMES[] = {
    "a",
    "A",
    "b.txt",
    "B.TXT",
    "Makefile",
    "makefile",
    " lead",
    "trail ",
    "sp ace",
    "tab\tname",
    "new\nline",
    "\xC3\xA9t\xC3\xA9",
    "e\xCC\x81te\xCC\x81",
    "\xF0\x9F\x98\x80",
    ".hidden",
    ".github",
    ".gitmodules",
    ".git-keep",
    "git",
    "-dash",
    "*",
    "?",
    "[x]",
    "!bang",
    "#hash",
    "x.o",
    "build",
    "out",
    "tmp",
    "node_modules",
    "log.txt",
    "debug.log",
    "Z",
    "z",
    "0",
    "00",
    "~",
    "back\\slash",
    "\xFF\xFE",
    "semi;colon",
    "\xE6\x97\xA5\xE6\x9C\xAC",
    "name.with.dots",
    "UPPER",
    "upper",
};
constexpr uint32_t FILE_TREE_NAME_COUNT = sizeof(FILE_TREE_NAMES) / sizeof(FILE_TREE_NAMES[0]);

static const char *const FILE_TREE_PATTERNS[] = {
    "*.o",         "build/",     "/out",     "tmp",
    "*.log",       "!debug.log", "a*",       "**/x.o",
    "sp ace",      "\\[x\\]",    "\\#hash",  "node_modules/",
    "/b.txt",      "!*.txt",     "Makefile", "z/",
    "!z/",         "out/**",     "*/tmp",    "0*",
    "\\!bang",     "trail\\ ",   ".hidden",  "!.hidden",
    "[A-Z]*",      "?",          "git",      "\xC3\xA9t\xC3\xA9",
    "# a comment", "",           "*",        "!*/",
    "name.*",      "upper",
};
constexpr uint32_t FILE_TREE_PATTERN_COUNT = sizeof(FILE_TREE_PATTERNS) / sizeof(FILE_TREE_PATTERNS[0]);

static inline String file_tree_path(String root, String relative_path, Arena *arena) {
    return relative_path.size > 0 ? path_join(root, relative_path, arena) : string_copy(root, arena);
}

static inline String file_tree_child(String directory, String name, Arena *arena) {
    return directory.size > 0 ? path_join(directory, name, arena) : string_copy(name, arena);
}

static inline void file_tree_note(FileTreeChanges *changes, String directory, Arena *arena) {
    for (uint32_t index = 0; index < changes->count; index += 1) {
        if (string_equals(changes->directories[index], directory)) return;
    }
    ASSERT(changes->count < FILE_TREE_CHANGE_LIMIT);
    changes->directories[changes->count] = string_copy(directory, arena);
    changes->count += 1;
}

// The entries of a directory except ".git".
static inline FileTreeListing file_tree_list(String path, Arena *arena) {
    FileTreeListing listing = {};
    DIR *directory = opendir(string_to_c_string(path, arena));
    if (directory == nullptr) return listing;
    uint32_t capacity = 0;
    for (const struct dirent *item = readdir(directory); item != nullptr; item = readdir(directory)) capacity += 1;
    rewinddir(directory);
    listing.names = arena_allocate_array<String>(arena, capacity + 1);
    listing.is_directory = arena_allocate_array<bool>(arena, capacity + 1);
    for (const struct dirent *item = readdir(directory); item != nullptr && listing.count < capacity;
         item = readdir(directory)) {
        String name = string_from_c_string(item->d_name);
        if (string_equals(name, string_literal(".")) || string_equals(name, string_literal("..")) ||
            string_equals(name, string_literal(".git"))) {
            continue;
        }
        listing.names[listing.count] = string_copy(name, arena);
        listing.is_directory[listing.count] = item->d_type == DT_DIR;
        listing.count += 1;
    }
    closedir(directory);
    return listing;
}

// Removes `relative_path` with everything below it and notes every directory that lost entries.
static inline void file_tree_remove(String root, String relative_path, FileTreeChanges *changes, Arena *arena) {
    const char *path = string_to_c_string(file_tree_path(root, relative_path, arena), arena);
    struct stat status;
    if (lstat(path, &status) != 0) return;
    if (!S_ISDIR(status.st_mode)) {
        unlink(path);
        return;
    }
    DIR *directory = opendir(path);
    if (directory != nullptr) {
        uint32_t capacity = 0;
        for (const struct dirent *item = readdir(directory); item != nullptr; item = readdir(directory)) capacity += 1;
        rewinddir(directory);
        String *names = arena_allocate_array<String>(arena, capacity + 1);
        uint32_t count = 0;
        for (const struct dirent *item = readdir(directory); item != nullptr && count < capacity;
             item = readdir(directory)) {
            String name = string_from_c_string(item->d_name);
            if (string_equals(name, string_literal(".")) || string_equals(name, string_literal(".."))) continue;
            names[count] = string_copy(name, arena);
            count += 1;
        }
        closedir(directory);
        for (uint32_t index = 0; index < count; index += 1)
            file_tree_remove(root, file_tree_child(relative_path, names[index], arena), changes, arena);
        if (count > 0 && changes != nullptr) file_tree_note(changes, relative_path, arena);
    }
    rmdir(path);
}

static inline String file_tree_random_name(uint64_t *seed, Arena *arena) {
    StringBuilder name = string_builder_create(300, arena);
    if (random_next(seed) % 64 == 0) {
        for (uint32_t index = 0; index < 255; index += 1) string_builder_append_byte(&name, (uint8_t)('a' + index % 26));
        return string_builder_string(&name);
    }
    string_builder_append(&name, string_from_c_string(FILE_TREE_NAMES[random_next(seed) % FILE_TREE_NAME_COUNT]));
    if (random_next(seed) % 3 == 0) string_builder_append_uint64(&name, random_next(seed) % 10);
    return string_builder_string(&name);
}

// A directory of the tree, by a random way down from the root; ".git" is never entered.
static inline String file_tree_pick_directory(String root, uint64_t *seed, Arena *arena) {
    String relative_path = {};
    for (uint32_t depth = 0; depth < 6; depth += 1) {
        FileTreeListing listing = file_tree_list(file_tree_path(root, relative_path, arena), arena);
        uint32_t directory_count = 0;
        for (uint32_t index = 0; index < listing.count; index += 1) directory_count += listing.is_directory[index] ? 1 : 0;
        if (directory_count == 0 || random_next(seed) % 3 == 0) break;
        uint64_t chosen = random_next(seed) % directory_count;
        for (uint32_t index = 0; index < listing.count; index += 1) {
            if (!listing.is_directory[index]) continue;
            if (chosen == 0) {
                relative_path = file_tree_child(relative_path, listing.names[index], arena);
                break;
            }
            chosen -= 1;
        }
    }
    return relative_path;
}

static inline void file_tree_write_patterns(String path, uint64_t *seed, Arena *arena) {
    StringBuilder text = string_builder_create(1024, arena);
    uint64_t pattern_count = 1 + random_next(seed) % 4;
    for (uint64_t index = 0; index < pattern_count; index += 1) {
        string_builder_append(&text, string_from_c_string(FILE_TREE_PATTERNS[random_next(seed) % FILE_TREE_PATTERN_COUNT]));
        string_builder_append_byte(&text, '\n');
    }
    // Fails where the path is longer than the system takes.
    test_file_write(path, string_builder_string(&text));
}

// A socket cannot be bound at a long path, so it is bound at a short one and moved.
static inline void file_tree_create_socket(const char *path) {
    struct sockaddr_un address = {};
    address.sun_family = AF_UNIX;
    String short_path = path_join(files.directory, string_literal("s"), &files.arena);
    if (short_path.size >= sizeof(address.sun_path)) return;
    memcpy(address.sun_path, short_path.data, short_path.size);
    int descriptor = socket(AF_UNIX, SOCK_STREAM, 0);
    if (descriptor < 0) return;
    if (bind(descriptor, (const struct sockaddr *)&address, sizeof(address)) == 0) rename(address.sun_path, path);
    close(descriptor);
}

// A file beside the root, written when it is asked for: what a link out of the tree leads to. Like
// the directory above the root it lies inside the directory of the test, so that nothing done
// through a link leaves it.
static inline const char *file_tree_outside_file_path(String root, Arena *arena) {
    StringBuilder path = string_builder_create(root.size + 16, arena);
    string_builder_append(&path, root);
    string_builder_append(&path, string_literal(".outside"));
    String outside_path = string_builder_string(&path);
    test_file_write(outside_path, string_literal("outside\n"));
    return string_to_c_string(outside_path, arena);
}

// One new entry at a random place: a file, a directory, a symbolic link to a file, to a
// directory, to its parent, to itself, to the directory above the root, to a file beside the
// root or to nothing, a fifo or a socket. A name the directory has already, also in another case where the volume ignores case,
// changes nothing or replaces the content of a file.
static inline void file_tree_add(String root, uint64_t *seed, FileTreeChanges *changes, Arena *arena) {
    String directory = file_tree_pick_directory(root, seed, arena);
    String name = file_tree_random_name(seed, arena);
    String absolute_path = file_tree_path(root, file_tree_child(directory, name, arena), arena);
    const char *path = string_to_c_string(absolute_path, arena);
    uint64_t choice = random_next(seed) % 32;
    struct stat status;
    bool is_taken = lstat(path, &status) == 0;
    if (choice < 14) {
        // Writing to a fifo would wait for its reader.
        if (!is_taken || S_ISREG(status.st_mode)) test_file_write(absolute_path, string_literal("content\n"));
    } else if (choice < 23) {
        mkdir(path, 0755);
    } else if (choice == 23) {
        symlink("..", path);
    } else if (choice == 24) {
        symlink(string_to_c_string(name, arena), path);
    } else if (choice == 25) {
        symlink(string_to_c_string(path_directory(root), arena), path);
    } else if (choice == 26) {
        symlink("nothing there", path);
    } else if (choice == 27) {
        symlink(string_to_c_string(root, arena), path);
    } else if (choice == 28) {
        symlink(file_tree_outside_file_path(root, arena), path);
    } else if (choice == 29) {
        symlink(string_to_c_string(file_tree_path(root, file_tree_pick_directory(root, seed, arena), arena), arena), path);
    } else if (choice == 30) {
        mkfifo(path, 0644);
    } else {
        file_tree_create_socket(path);
    }
    if (changes != nullptr) file_tree_note(changes, directory, arena);
}

static inline bool file_tree_pick_entry(String root, String directory, uint64_t *seed, Arena *arena, String *name,
                                        bool *is_directory) {
    FileTreeListing listing = file_tree_list(file_tree_path(root, directory, arena), arena);
    if (listing.count == 0) return false;
    uint64_t chosen = random_next(seed) % listing.count;
    *name = listing.names[chosen];
    *is_directory = listing.is_directory[chosen];
    return true;
}

static inline void file_tree_change(String root, uint64_t *seed, bool has_repository, FileTreeChanges *changes,
                                    Arena *arena) {
    uint64_t choice = random_next(seed) % 35;
    String directory = file_tree_pick_directory(root, seed, arena);
    String directory_path = file_tree_path(root, directory, arena);
    String name = {};
    bool is_directory = false;
    if (choice < 10) {
        file_tree_add(root, seed, changes, arena);
    } else if (choice < 14) {
        if (!file_tree_pick_entry(root, directory, seed, arena, &name, &is_directory)) return;
        file_tree_remove(root, file_tree_child(directory, name, arena), changes, arena);
        file_tree_note(changes, directory, arena);
    } else if (choice < 19) {
        // Moved to another directory, or renamed in its own, with everything below it.
        if (!file_tree_pick_entry(root, directory, seed, arena, &name, &is_directory)) return;
        String source = file_tree_child(directory, name, arena);
        String target_directory = random_next(seed) % 2 == 0 ? directory : file_tree_pick_directory(root, seed, arena);
        if (string_equals(target_directory, source) || path_is_inside(source, target_directory)) return;
        String target = file_tree_child(target_directory, file_tree_random_name(seed, arena), arena);
        rename(string_to_c_string(file_tree_path(root, source, arena), arena),
               string_to_c_string(file_tree_path(root, target, arena), arena));
        file_tree_note(changes, directory, arena);
        file_tree_note(changes, target_directory, arena);
    } else if (choice < 22) {
        // A file becomes a directory, a directory a file.
        if (!file_tree_pick_entry(root, directory, seed, arena, &name, &is_directory)) return;
        String relative_path = file_tree_child(directory, name, arena);
        file_tree_remove(root, relative_path, changes, arena);
        if (is_directory) {
            test_file_write(file_tree_path(root, relative_path, arena), string_literal("was a directory\n"));
        } else {
            mkdir(string_to_c_string(file_tree_path(root, relative_path, arena), arena), 0755);
            if (random_next(seed) % 2 == 0) {
                test_file_write(file_tree_path(root, file_tree_child(relative_path, string_literal("inside"), arena), arena),
                                {});
                file_tree_note(changes, relative_path, arena);
            }
        }
        file_tree_note(changes, directory, arena);
    } else if (choice < 26) {
        String ignore_path = path_join(directory_path, string_literal(".gitignore"), arena);
        if (random_next(seed) % 4 == 0) {
            unlink(string_to_c_string(ignore_path, arena));
        } else {
            file_tree_write_patterns(ignore_path, seed, arena);
        }
        file_tree_note(changes, directory, arena);
    } else if (choice < 28) {
        if (!has_repository) return;
        file_tree_write_patterns(path_join(root, string_literal(".git/info/exclude"), arena), seed, arena);
        file_tree_note(changes, string_literal(".git/info"), arena);
    } else if (choice < 31) {
        // Two directories of one directory change places.
        FileTreeListing listing = file_tree_list(directory_path, arena);
        uint32_t first = INVALID_INDEX;
        uint32_t second = INVALID_INDEX;
        for (uint32_t index = 0; index < listing.count; index += 1) {
            if (!listing.is_directory[index]) continue;
            if (first == INVALID_INDEX) {
                first = index;
            } else if (second == INVALID_INDEX || random_next(seed) % 2 == 0) {
                second = index;
            }
        }
        if (second == INVALID_INDEX) return;
        const char *first_path = string_to_c_string(path_join(directory_path, listing.names[first], arena), arena);
        const char *second_path = string_to_c_string(path_join(directory_path, listing.names[second], arena), arena);
        const char *spare_path =
            string_to_c_string(path_join(directory_path, string_literal("changing places"), arena), arena);
        if (rename(first_path, spare_path) != 0) return;
        rename(second_path, first_path);
        rename(spare_path, second_path);
        file_tree_note(changes, directory, arena);
    } else if (choice < 32) {
        if (!file_tree_pick_entry(root, directory, seed, arena, &name, &is_directory) || is_directory) return;
        const char *path = string_to_c_string(path_join(directory_path, name, arena), arena);
        struct stat status;
        if (lstat(path, &status) != 0 || !S_ISREG(status.st_mode)) return;
        test_file_write(string_from_c_string(path), string_literal("other content\n"));
        file_tree_note(changes, directory, arena);
    } else {
        // A directory below the root becomes a work tree of its own with rules of its own, or
        // stops being one.
        if (directory.size == 0) return;
        String git_path = file_tree_child(directory, string_literal(".git"), arena);
        struct stat status;
        if (lstat(string_to_c_string(file_tree_path(root, git_path, arena), arena), &status) == 0) {
            file_tree_remove(root, git_path, changes, arena);
        } else {
            test_git_run(arena, directory_path, "git init -q .");
            file_tree_write_patterns(path_join(directory_path, string_literal(".git/info/exclude"), arena), seed, arena);
            file_tree_note(changes, git_path, arena);
            file_tree_note(changes, file_tree_child(git_path, string_literal("info"), arena), arena);
        }
        file_tree_note(changes, directory, arena);
    }
}

static inline void file_tree_create(String root, uint64_t *seed, uint32_t entry_count, bool has_repository, Arena *arena) {
    // Links of the tree lead to the directory above the root and to a file beside it: both must lie
    // in a directory of the test.
    bool is_root_below_test_directory = test_path_is_inside_test_directory(path_directory(root));
    CHECK(is_root_below_test_directory);
    if (!is_root_below_test_directory) return;
    CHECK(mkdir(string_to_c_string(root, arena), 0755) == 0);
    if (has_repository) {
        test_git_run(arena, root, "git init -q .");
        file_tree_write_patterns(path_join(root, string_literal(".gitignore"), arena), seed, arena);
    }
    for (uint32_t index = 0; index < entry_count; index += 1) {
        file_tree_add(root, seed, nullptr, arena);
        if (has_repository && index % 16 == 15) {
            String directory = file_tree_pick_directory(root, seed, arena);
            file_tree_write_patterns(path_join(file_tree_path(root, directory, arena), string_literal(".gitignore"), arena),
                                     seed, arena);
        }
    }
}
