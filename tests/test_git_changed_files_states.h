#pragma once

#include <CommonCrypto/CommonDigest.h>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include "base/string.h"
#include "git/git_changed_files.h"
#include "git/git_index.h"
#include "test.h"
#include "test_git_fixture.h"

// Random work tree states for a second test of git_changed_files_list, written from the header
// alone: a script of random operations on a fixture repository, and after each step the list the
// header promises, put together from what the git program says about the base, the index, the
// untracked and the ignored paths, and from lstat() and the bytes on disk.

constexpr uint32_t STATES_COMMIT_LIMIT = 8;
constexpr uint32_t STATES_ITEM_LIMIT = 4096;
constexpr uint64_t STATES_LOG_CAPACITY = 4 << 20;

struct StatesFixture {
    Arena arena;        // lives as long as the fixture
    Arena step_arena;   // rewound before every step
    String root_path;
    String work_tree_path;
    uint64_t random_state;
    char commit_ids[STATES_COMMIT_LIMIT][41];
    uint32_t commit_count;
    StringBuilder log;
    uint64_t log_step_offset;
    bool is_log_printed;
    bool is_kept;   // its directory stays when the fixture is destroyed
};

static const char *const STATES_DIRECTORY_NAMES[] = {
    "", "", "", "d", "d", "D", "d/s", "d/S", "ig", "\xc3\xa9", "e\xcc\x81", "sp ace", "Up", "up/Lo",
};
static const char *const STATES_FILE_NAMES[] = {
    "a",   "a",      "b.txt", "c.o",  "K", "k", "\xc3\xa9.txt", "e\xcc\x81.txt",
    "x y", "keep.o", "t.tmp", "deep", "d", "s", "ig",           "Up",
};
static const char *const STATES_CONTENTS[] = {
    "one\n", "one\r\n", "two\nlines\n", "two\r\nlines\r\n", "two\r\nlines\n", "",
    "aaa\n", "bbb\n",   "\r\n",         "a\rb\n",           "no newline",
};
static const char *const STATES_IGNORE_LINES[] = {
    "*.o",      "!keep.o", "ig/",  "/a",        "a",        "**/deep", "d/**", "s/*.txt", "x y",
    "*.tmp",    "!*/",     "K",    "/d/s/",     "*",        "!*.txt",  "ig",   "/up/",    "Up/Lo",
    "\xc3\xa9", "big*/",   "nest", "# comment", "d/s/**/k", "[a-c]*",  "!d",
};
static const char *const STATES_IGNORE_FILES[] = {".gitignore", ".gitignore", "d/.gitignore", "d/s/.gitignore",
                                                  ".git/info/exclude"};
// The targets of symbolic links. No operation may reach anything outside the root of the fixture through
// them, so no target leads further than one directory above the link, and states_apply_operation makes
// every link in a directory that is no link itself: then every link lies in the work tree, whatever it
// names lies in the root, and no second link is found there to lead further out. The two absolute targets
// are made from the root (states_link_target).
static const char *const STATES_LINK_TARGETS[] = {"a",       "b.txt",          ".",      "..",         "d",      "s",
                                                  "nowhere", "<root>/outside", "<root>", "../outside", "one\r\n"};

template <uint64_t N> static const char *states_pick(StatesFixture *fixture, const char *const (&names)[N]) {
    return names[random_next(&fixture->random_state) % N];
}

static uint64_t states_random(StatesFixture *fixture, uint64_t limit) {
    return random_next(&fixture->random_state) % limit;
}

__attribute__((format(printf, 2, 3))) static void states_log(StatesFixture *fixture, const char *format, ...) {
    char line[2048];
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(line, sizeof(line), format, arguments);
    va_end(arguments);
    string_builder_append(&fixture->log, string_from_c_string(line));
    string_builder_append_byte(&fixture->log, '\n');
}

// Runs a shell command in the work tree and logs it; the command may fail.
__attribute__((format(printf, 2, 3))) static int32_t states_shell(StatesFixture *fixture, const char *format, ...) {
    char command[4096];
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(command, sizeof(command), format, arguments);
    va_end(arguments);
    int32_t status =
        test_git_command_run(&fixture->step_arena, fixture->work_tree_path, string_from_c_string(command), 0, nullptr);
    states_log(fixture, "  $ %s   [%d]", command, status);
    return status;
}

static const char *states_absolute_path(StatesFixture *fixture, const char *path) {
    String joined = path[0] == 0 ? fixture->work_tree_path
                                 : path_join(fixture->work_tree_path, string_from_c_string(path), &fixture->step_arena);
    return string_to_c_string(joined, &fixture->step_arena);
}

static const char *states_random_path(StatesFixture *fixture) {
    const char *directory = states_pick(fixture, STATES_DIRECTORY_NAMES);
    const char *name = states_pick(fixture, STATES_FILE_NAMES);
    if (directory[0] == 0) return name;
    return string_to_c_string(path_join(string_from_c_string(directory), string_from_c_string(name), &fixture->step_arena),
                              &fixture->step_arena);
}

// A path of the index, or a random path when the index is empty.
static const char *states_index_path(StatesFixture *fixture) {
    String output = {};
    test_git_command_run(&fixture->step_arena, fixture->work_tree_path, string_literal("git ls-files -z"), 1 << 16, &output);
    uint32_t count = 0;
    for (uint64_t offset = 0; offset < output.size; offset += 1) count += output.data[offset] == 0;
    if (count == 0) return states_random_path(fixture);
    uint64_t chosen = states_random(fixture, count);
    uint64_t start_offset = 0;
    for (uint64_t offset = 0; offset < output.size; offset += 1) {
        if (output.data[offset] != 0) continue;
        if (chosen == 0) return (const char *)output.data + start_offset;
        chosen -= 1;
        start_offset = offset + 1;
    }
    return states_random_path(fixture);
}

// Makes the directories above `path`, removing what is in their way.
static void states_make_parents(StatesFixture *fixture, const char *path) {
    String text = string_from_c_string(path);
    for (uint64_t offset = string_find_byte(text, '/', 0); offset != INVALID_OFFSET;
         offset = string_find_byte(text, '/', offset + 1)) {
        const char *parent = string_to_c_string(
            path_join(fixture->work_tree_path, string_slice(text, 0, offset), &fixture->step_arena), &fixture->step_arena);
        struct stat status;
        if (lstat(parent, &status) == 0 && !S_ISDIR(status.st_mode)) unlink(parent);
        mkdir(parent, 0755);
    }
}

static const char *states_link_target(StatesFixture *fixture) {
    const char *target = states_pick(fixture, STATES_LINK_TARGETS);
    if (strcmp(target, "<root>") == 0) return string_to_c_string(fixture->root_path, &fixture->step_arena);
    if (strcmp(target, "<root>/outside") == 0) {
        return string_to_c_string(path_join(fixture->root_path, string_literal("outside"), &fixture->step_arena),
                                  &fixture->step_arena);
    }
    return target;
}

static void states_write_file(StatesFixture *fixture, const char *path, String content) {
    const char *absolute_path = states_absolute_path(fixture, path);
    struct stat status;
    if (lstat(absolute_path, &status) == 0 && S_ISDIR(status.st_mode)) {
        if (states_random(fixture, 3) != 0) return;
        states_shell(fixture, "rm -rf -- '%s'", path);
    } else if (lstat(absolute_path, &status) == 0 && !S_ISREG(status.st_mode)) {
        unlink(absolute_path);
    }
    states_make_parents(fixture, path);
    bool is_written = test_file_write(string_from_c_string(absolute_path), content);
    states_log(fixture, "  write %s (%llu bytes) [%d]", path, (unsigned long long)content.size, (int32_t)is_written);
}

static String states_random_content(StatesFixture *fixture) {
    uint64_t choice = states_random(fixture, 16);
    if (choice == 0 || choice == 1) {
        // Larger than one read of 256 KB, with and without "\r\n".
        uint64_t line_count = 30000 + states_random(fixture, 3);
        StringBuilder builder = string_builder_create(line_count * 12, &fixture->step_arena);
        for (uint64_t line = 0; line < line_count; line += 1) {
            string_builder_append_uint64(&builder, 100000000 + line);
            string_builder_append(&builder, choice == 0 ? string_literal("\n") : string_literal("\r\n"));
        }
        return string_builder_string(&builder);
    }
    if (choice == 2) {
        StringBuilder builder = string_builder_create(32, &fixture->step_arena);
        string_builder_append_hexadecimal(&builder, random_next(&fixture->random_state), 16);
        string_builder_append_byte(&builder, '\n');
        return string_builder_string(&builder);
    }
    return string_from_c_string(states_pick(fixture, STATES_CONTENTS));
}

static void states_make_socket(StatesFixture *fixture, const char *path) {
    // The address of a socket holds 104 bytes at most: bind below the directory of the path.
    states_make_parents(fixture, path);
    String text = string_from_c_string(path);
    String directory = path_directory(text);
    const char *directory_path = directory.size == 0
                                     ? states_absolute_path(fixture, "")
                                     : states_absolute_path(fixture, string_to_c_string(directory, &fixture->step_arena));
    int32_t current_directory = open(".", O_RDONLY | O_CLOEXEC);
    if (current_directory < 0) return;
    if (chdir(directory_path) == 0) {
        struct sockaddr_un address = {};
        address.sun_family = AF_UNIX;
        snprintf(address.sun_path, sizeof(address.sun_path), "%s", (const char *)path_file_name(text).data);
        int32_t descriptor = socket(AF_UNIX, SOCK_STREAM, 0);
        if (descriptor >= 0) {
            int32_t result = bind(descriptor, (const struct sockaddr *)&address, sizeof(address));
            states_log(fixture, "  socket %s [%d]", path, result);
            close(descriptor);
        }
        ASSERT(fchdir(current_directory) == 0);
    }
    close(current_directory);
}

static void states_write_index_info(StatesFixture *fixture, const char *path) {
    // Stages 1 to 3 in a random combination that is not empty, as an unresolved merge leaves them.
    uint64_t stages = 1 + states_random(fixture, 7);
    StringBuilder builder = string_builder_create(1024, &fixture->step_arena);
    string_builder_append(&builder, string_literal("0 0000000000000000000000000000000000000000\t"));
    string_builder_append(&builder, string_from_c_string(path));
    string_builder_append_byte(&builder, 0);
    for (uint32_t stage = 1; stage <= 3; stage += 1) {
        if ((stages & (1u << (stage - 1))) == 0) continue;
        String content = string_from_c_string(STATES_CONTENTS[(stage + states_random(fixture, 2)) % 5]);
        String info_path = path_join(fixture->root_path, string_literal("blob"), &fixture->step_arena);
        test_file_write(info_path, content);
        String id = test_git_run(&fixture->step_arena, fixture->work_tree_path, "git hash-object -w ../blob");
        string_builder_append(&builder, string_literal("100644 "));
        string_builder_append(&builder, id);
        string_builder_append_byte(&builder, ' ');
        string_builder_append_uint64(&builder, stage);
        string_builder_append_byte(&builder, '\t');
        string_builder_append(&builder, string_from_c_string(path));
        string_builder_append_byte(&builder, 0);
    }
    test_file_write(path_join(fixture->root_path, string_literal("index-info"), &fixture->step_arena),
                    string_builder_string(&builder));
    states_log(fixture, "  unmerged %s, stages %llu", path, (unsigned long long)stages);
    states_shell(fixture, "git update-index -z --index-info < ../index-info");
}

static void states_commit(StatesFixture *fixture) {
    if (states_shell(fixture, "git commit -q --allow-empty -m step") != 0) return;
    String id = test_git_run(&fixture->step_arena, fixture->work_tree_path, "git rev-parse HEAD");
    if (id.size != 40) return;
    uint32_t slot = fixture->commit_count < STATES_COMMIT_LIMIT ? fixture->commit_count
                                                                : (uint32_t)states_random(fixture, STATES_COMMIT_LIMIT);
    memcpy(fixture->commit_ids[slot], id.data, 40);
    fixture->commit_ids[slot][40] = 0;
    if (fixture->commit_count < STATES_COMMIT_LIMIT) fixture->commit_count += 1;
}

// A repository inside the work tree: with or without a commit, or only something named ".git".
static void states_make_nested(StatesFixture *fixture, const char *directory, bool should_commit) {
    states_make_parents(
        fixture, string_to_c_string(path_join(string_from_c_string(directory), string_literal("x"), &fixture->step_arena),
                                    &fixture->step_arena));
    uint64_t choice = should_commit ? 0 : states_random(fixture, 4);
    if (choice == 2) {
        states_shell(fixture, "mkdir -p -- '%s/.git' && rm -rf -- '%s/inner' && echo inner > '%s/inner'", directory,
                     directory, directory);
    } else if (choice == 3) {
        states_shell(fixture, "mkdir -p -- '%s' && echo garbage > '%s/.git'", directory, directory);
    } else {
        states_shell(fixture, "git init -q -- '%s' && rm -rf -- '%s/inner' && echo inner > '%s/inner'", directory, directory,
                     directory);
        if (choice == 0) {
            states_shell(fixture, "cd '%s' && git add inner && git commit -q --allow-empty -m inner", directory);
        }
    }
}

static void states_apply_operation(StatesFixture *fixture) {
    uint64_t choice = states_random(fixture, 100);
    const char *path = states_random_path(fixture);
    const char *index_path = states_index_path(fixture);
    const char *either_path = states_random(fixture, 2) == 0 ? path : index_path;
    if (choice < 26) {
        states_write_file(fixture, either_path, states_random_content(fixture));
    } else if (choice < 30) {
        const char *times[] = {"", "-t 200101010000", "-t 203001010000"};
        states_shell(fixture, "touch -h %s -- '%s'", times[states_random(fixture, 3)], index_path);
    } else if (choice < 33) {
        // Of files only: a directory that cannot be searched has a test of its own.
        states_shell(fixture, "test -f '%s' && chmod %s -- '%s'", index_path, states_random(fixture, 2) == 0 ? "+x" : "-x",
                     index_path);
    } else if (choice < 39) {
        states_shell(fixture, "rm -rf -- '%s'", either_path);
    } else if (choice < 44) {
        states_make_parents(fixture, path);
        states_make_parents(fixture, either_path);
        states_shell(fixture, "rm -rf -- '%s'; ln -s '%s' '%s'", either_path, states_link_target(fixture), either_path);
    } else if (choice < 46) {
        // Never in the place of a .gitignore: git opens that without O_NONBLOCK and waits for a writer.
        const char *pipe_path =
            string_ends_with(string_from_c_string(either_path), string_literal(".gitignore")) ? path : either_path;
        states_make_parents(fixture, path);
        states_shell(fixture, "rm -rf -- '%s'; mkfifo '%s'", pipe_path, pipe_path);
    } else if (choice < 47) {
        states_shell(fixture, "rm -rf -- '%s'", either_path);
        states_make_socket(fixture, either_path);
    } else if (choice < 50) {
        states_make_parents(fixture, path);
        // -P: a hard link to a symbolic link is one to the link itself, not to what it names, which a later
        // write to the new name would change.
        states_shell(fixture, "ln -P -- '%s' '%s'", index_path, path);
    } else if (choice < 60) {
        states_shell(fixture, "git add %s -- '%s'", states_random(fixture, 5) == 0 ? "-f" : "",
                     states_random(fixture, 4) == 0 ? index_path : path);
    } else if (choice < 63) {
        states_shell(fixture, "git add -A");
    } else if (choice < 66) {
        states_shell(fixture, "git add -N -- '%s'", path);
    } else if (choice < 69) {
        states_shell(fixture, "git rm -r -q --cached -- '%s'", index_path);
    } else if (choice < 71) {
        // The moved file may be a symbolic link: it arrives in a directory that is no link itself.
        states_make_parents(fixture, path);
        states_shell(fixture, "git mv -k -- '%s' '%s'", index_path, path);
    } else if (choice < 74) {
        // On disk only; with names that differ in case or in composition alone this renames in place.
        states_make_parents(fixture, path);
        int32_t result = rename(states_absolute_path(fixture, index_path), states_absolute_path(fixture, path));
        states_log(fixture, "  rename %s -> %s [%d]", index_path, path, result);
    } else if (choice < 79) {
        const char *flags[] = {"--assume-unchanged", "--no-assume-unchanged",
                               "--skip-worktree",    "--no-skip-worktree",
                               "--chmod=+x",         "--chmod=-x"};
        states_shell(fixture, "git update-index %s -- '%s'", flags[states_random(fixture, 6)], index_path);
    } else if (choice < 82) {
        const char *modes[] = {"100644", "100755", "120000"};
        test_file_write(path_join(fixture->root_path, string_literal("blob"), &fixture->step_arena),
                        states_random_content(fixture));
        states_shell(fixture, "git update-index --add --cacheinfo %s,$(git hash-object -w ../blob),'%s'",
                     modes[states_random(fixture, 3)], path);
    } else if (choice < 84) {
        states_write_index_info(fixture, either_path);
    } else if (choice < 88) {
        states_commit(fixture);
    } else if (choice < 94) {
        const char *ignore_path = states_pick(fixture, STATES_IGNORE_FILES);
        StringBuilder builder = string_builder_create(1024, &fixture->step_arena);
        uint64_t line_count = states_random(fixture, 4);
        for (uint64_t line = 0; line < line_count; line += 1) {
            string_builder_append(&builder, string_from_c_string(states_pick(fixture, STATES_IGNORE_LINES)));
            string_builder_append(&builder, states_random(fixture, 8) == 0 ? string_literal("\r\n") : string_literal("\n"));
        }
        states_make_parents(fixture, ignore_path);
        // A symbolic link in its place may lead to a pipe, which a write would wait on.
        struct stat status;
        if (lstat(states_absolute_path(fixture, ignore_path), &status) == 0 && !S_ISREG(status.st_mode)) {
            states_shell(fixture, "rm -rf -- '%s'", ignore_path);
        }
        bool is_written = test_file_write(string_from_c_string(states_absolute_path(fixture, ignore_path)),
                                          string_builder_string(&builder));
        states_log(fixture, "  ignore file %s [%d]:\n%.*s", ignore_path, (int32_t)is_written, (int32_t)builder.size,
                   (const char *)builder.data);
        if (states_random(fixture, 3) == 0) states_shell(fixture, "git add -f -- '%s'", ignore_path);
    } else if (choice < 96) {
        const char *directories[] = {"nest", "d", "d/s", "ig", "Up"};
        states_make_nested(fixture, directories[states_random(fixture, 5)], false);
    } else if (choice < 98) {
        const char *directories[] = {"sub", "d/sub", "ig"};
        const char *directory = directories[states_random(fixture, 3)];
        uint64_t action = states_random(fixture, 5);
        if (action <= 1) {
            states_make_nested(fixture, directory, true);
            states_shell(fixture, "git add -f -- '%s'", directory);
        } else if (action == 2) {
            states_shell(fixture,
                         "cd '%s' && test -e .git && test -f inner && echo more >> inner && git commit -q -a -m more",
                         directory);
        } else if (action == 3) {
            states_shell(fixture,
                         "cd '%s' && test -e .git && test -f inner && echo unsaved >> inner && rm -rf untracked && echo new "
                         "> untracked",
                         directory);
        } else {
            states_shell(fixture, "rm -rf -- '%s' && mkdir -p '%s'", directory, directory);
        }
    } else {
        // An untracked directory at, just below and just above the limit of rule 8, part of it ignored.
        const char *directories[] = {"big", "d/big", "big/in", "d/s"};
        const char *directory = directories[states_random(fixture, 4)];
        uint64_t count = GIT_UNTRACKED_DIRECTORY_FILE_LIMIT - 1 + states_random(fixture, 3);
        states_shell(fixture,
                     "rm -rf -- '%s'; mkdir -p -- '%s/more' && cd '%s' && for i in $(seq 1 %llu); do : > f$i; done; : > "
                     "more/x.o; : > y.o",
                     directory, directory, directory, (unsigned long long)count);
    }
}

// What the git program says about the state, each list as its own -z output.
struct StatesOracle {
    String base_files;       // git ls-tree -r -z <base>
    String index_entries;    // git ls-files -s -v -z
    String intent_to_add;    // git diff-files --name-only -z --diff-filter=A
    String diff;             // git diff --name-status --no-renames -z <base>
    String status;           // git status --porcelain=v2 -z --untracked-files=all --ignored=no
    String ignored_status;   // the same with --ignored=matching
};

constexpr const char *STATES_EMPTY_TREE = "4b825dc642cb6eb9a060e54bf8d69288fbee4904";

// The oracle works on a copy of the index, so that the refresh `git status` and `git diff` write
// does not reach the index the list is made from: an index whose stat() values are stale is what
// the editor meets.
// False when git refuses the state, which it does for a submodule entry with a symbolic link in its place.
static bool states_oracle_read(StatesFixture *fixture, const char *base, StatesOracle *oracle) {
    const char *tree = base == nullptr ? STATES_EMPTY_TREE : base;
    char command[2048];
    snprintf(command, sizeof(command),
             "rm -f ../oracle-index; cp -p .git/index ../oracle-index; export GIT_INDEX_FILE=\"$PWD/../oracle-index\"; "
             "git ls-tree -r -z --full-tree %s && printf '\\001\\001\\001' && git ls-files -s -v -z && printf "
             "'\\001\\001\\001' && "
             "git diff-files --name-only -z --diff-filter=A && printf '\\001\\001\\001' && "
             "git diff --name-status --no-renames -z %s && printf '\\001\\001\\001' && "
             "git status --porcelain=v2 -z --untracked-files=all --ignored=no && printf '\\001\\001\\001' && "
             "git status --porcelain=v2 -z --untracked-files=all --ignored=matching && printf '\\001\\001\\001'",
             tree, tree);
    String output = {};
    int32_t status = test_git_command_run(&fixture->step_arena, fixture->work_tree_path, string_from_c_string(command),
                                          TEST_GIT_OUTPUT_CAPACITY, &output);
    if (status != 0) return false;
    String *parts[] = {&oracle->base_files, &oracle->index_entries, &oracle->intent_to_add,
                       &oracle->diff,       &oracle->status,        &oracle->ignored_status};
    uint64_t offset = 0;
    for (String *part : parts) {
        uint64_t end_offset = string_find(output, string_literal("\001\001\001"), offset);
        CHECK(end_offset != INVALID_OFFSET);
        if (end_offset == INVALID_OFFSET) return false;
        *part = string_slice(output, offset, end_offset);
        offset = minimum(output.size, end_offset + 3);
    }
    return true;
}

// The next zero-terminated field of a -z output; false at its end.
static bool states_next_field(String text, uint64_t *offset, String *field) {
    if (*offset >= text.size) return false;
    uint64_t end_offset = string_find_byte(text, 0, *offset);
    if (end_offset == INVALID_OFFSET) end_offset = text.size;
    *field = string_slice(text, *offset, end_offset);
    *offset = end_offset + 1;
    return true;
}

enum struct StatesDiskKind : uint8_t { None, File, SymbolicLink, Directory, Other };

// lstat() of a path of the work tree, where a path that leads through anything but directories
// (a symbolic link among them) names nothing.
static StatesDiskKind states_disk_kind(StatesFixture *fixture, String path, struct stat *status) {
    for (uint64_t offset = string_find_byte(path, '/', 0); offset != INVALID_OFFSET;
         offset = string_find_byte(path, '/', offset + 1)) {
        struct stat parent_status;
        const char *parent = string_to_c_string(
            path_join(fixture->work_tree_path, string_slice(path, 0, offset), &fixture->step_arena), &fixture->step_arena);
        if (lstat(parent, &parent_status) != 0 || !S_ISDIR(parent_status.st_mode)) return StatesDiskKind::None;
    }
    const char *absolute_path =
        string_to_c_string(path_join(fixture->work_tree_path, path, &fixture->step_arena), &fixture->step_arena);
    if (lstat(absolute_path, status) != 0) return StatesDiskKind::None;
    if (S_ISREG(status->st_mode)) return StatesDiskKind::File;
    if (S_ISLNK(status->st_mode)) return StatesDiskKind::SymbolicLink;
    if (S_ISDIR(status->st_mode)) return StatesDiskKind::Directory;
    return StatesDiskKind::Other;
}

// The object id git gives these bytes as a blob, in hexadecimal digits.
static String states_blob_id(StatesFixture *fixture, String content) {
    char header[32];
    int32_t header_size = snprintf(header, sizeof(header), "blob %llu", (unsigned long long)content.size) + 1;
    CC_SHA1_CTX context;
    CC_SHA1_Init(&context);
    CC_SHA1_Update(&context, header, (CC_LONG)header_size);
    for (uint64_t offset = 0; offset < content.size; offset += 1 << 20) {
        CC_SHA1_Update(&context, content.data + offset, (CC_LONG)minimum<uint64_t>(1 << 20, content.size - offset));
    }
    uint8_t digest[CC_SHA1_DIGEST_LENGTH];
    CC_SHA1_Final(digest, &context);
    GitObjectId id = {};
    memcpy(id.bytes, digest, sizeof(digest));
    uint8_t *digits = arena_allocate(&fixture->step_arena, 41, 1);
    ASSERT(digits != nullptr);
    git_object_id_format(id, GIT_SHA1_SIZE, digits);
    return String{digits, 40};
}

// The bytes git would store for what is at `path`: the content of a file, the target of a symbolic link.
static String states_disk_content(StatesFixture *fixture, String path, StatesDiskKind kind) {
    String absolute_path = path_join(fixture->work_tree_path, path, &fixture->step_arena);
    String content = {};
    if (kind == StatesDiskKind::File) {
        test_file_read(absolute_path, &fixture->step_arena, &content);
        CHECK(content.data != nullptr);
    } else {
        uint8_t *target = arena_allocate(&fixture->step_arena, 4096, 1);
        ssize_t size = readlink((const char *)absolute_path.data, (char *)target, 4096);
        CHECK(size >= 0);
        content = String{target, size < 0 ? 0 : (uint64_t)size};
    }
    return content;
}

static String states_convert_line_terminators(StatesFixture *fixture, String content, bool *has_converted) {
    uint8_t *bytes = arena_allocate(&fixture->step_arena, content.size + 1, 1);
    ASSERT(bytes != nullptr);
    uint64_t size = 0;
    *has_converted = false;
    for (uint64_t offset = 0; offset < content.size; offset += 1) {
        if (content.data[offset] == '\r' && offset + 1 < content.size && content.data[offset + 1] == '\n') {
            *has_converted = true;
            continue;
        }
        bytes[size] = content.data[offset];
        size += 1;
    }
    return String{bytes, size};
}

// Why an item of the expected list is not what the git program says about its path.
enum struct StatesReason : uint8_t {
    AsGit,
    Content,             // rule 4 and rule 2: git also lists a file whose mode or line terminators alone differ
    SkippedInWorkTree,   // rule 5: git compares the index entry with the base
    NotInIndex,          // rule 6: git says removed and untracked
    Submodule,           // rule 7: git compares the commit checked out in the submodule and looks into it
    GitDirectory,        // rule 7: git walks a directory whose ".git" is not a repository, and tracked paths below any
    WholeDirectory,      // rule 8: git lists every file
    DiskKind,            // rule 10 and "Added and Removed describe the disk"
    Spelling,            // rule 9: git takes a file for untracked whose name the index spells decomposed
    Count,
};

static const char *const STATES_REASON_NAMES[] = {
    "as git",
    "content alone decides (rules 2, 4)",
    "skipped in the work tree (rule 5)",
    "not in the index (rule 6)",
    "submodule entry (rule 7)",
    "directory with .git (rule 7)",
    "untracked directory as one item (rule 8)",
    "kind of entry on disk (rule 10)",
    "tracked under another spelling (rule 9)",
};

struct StatesItem {
    String path;
    String disk_path;      // Untracked: the path as the disk spells it
    GitChangeKind kind;
    bool is_directory;
    bool is_listed;        // false: the header lists nothing for the path
    StatesReason reason;   // the rule that lets this item differ from what git says
};

struct StatesBaseFile {
    String path;
    String id;
    uint32_t kind;   // mode & GIT_MODE_KIND_MASK
};

struct StatesIndexEntry {
    String path;
    String id;
    uint32_t kind;
    uint8_t stage;
    uint8_t tag;   // of git ls-files -v: lowercase when assumed unchanged, 'S' or 's' when skipped in the work tree
    bool is_intent_to_add;
};

struct StatesModel {
    StatesBaseFile *base_files;
    uint32_t base_file_count;
    StatesIndexEntry *index_entries;
    uint32_t index_entry_count;
    StatesItem *items;
    uint32_t item_count;
    StatesItem *git_items;   // what git lists: the diff against the base and the untracked paths of the status
    uint32_t git_item_count;
    String *ignored_paths;   // the "!" entries of the status
    uint32_t ignored_path_count;
    const GitRepository *repository;
    Arena *arena;
};

static uint32_t states_parse_mode_kind(String digits) {
    uint32_t mode = 0;
    for (uint64_t offset = 0; offset < digits.size; offset += 1) mode = mode * 8 + (uint32_t)(digits.data[offset] - '0');
    return mode & GIT_MODE_KIND_MASK;
}

static void states_model_parse(StatesFixture *fixture, const StatesOracle *oracle, StatesModel *model) {
    Arena *arena = &fixture->step_arena;
    model->base_files = arena_allocate_array<StatesBaseFile>(arena, STATES_ITEM_LIMIT);
    model->index_entries = arena_allocate_array<StatesIndexEntry>(arena, STATES_ITEM_LIMIT);
    model->items = arena_allocate_array<StatesItem>(arena, 4 * STATES_ITEM_LIMIT);
    model->git_items = arena_allocate_array<StatesItem>(arena, STATES_ITEM_LIMIT);
    model->ignored_paths = arena_allocate_array<String>(arena, STATES_ITEM_LIMIT);
    ASSERT(model->ignored_paths != nullptr);
    String field = {};
    uint64_t offset = 0;
    while (states_next_field(oracle->base_files, &offset, &field)) {
        // <mode> SP <type> SP <id> TAB <path>
        uint64_t tab_offset = string_find_byte(field, '\t', 0);
        ASSERT(tab_offset != INVALID_OFFSET && tab_offset > 41 && model->base_file_count < STATES_ITEM_LIMIT);
        StatesBaseFile *file = &model->base_files[model->base_file_count];
        file->path = string_slice(field, tab_offset + 1, field.size);
        file->id = string_slice(field, tab_offset - 40, tab_offset);
        file->kind = states_parse_mode_kind(string_slice(field, 0, string_find_byte(field, ' ', 0)));
        model->base_file_count += 1;
    }
    offset = 0;
    while (states_next_field(oracle->index_entries, &offset, &field)) {
        // <tag> SP <mode> SP <id> SP <stage> TAB <path>
        uint64_t tab_offset = string_find_byte(field, '\t', 0);
        ASSERT(tab_offset != INVALID_OFFSET && tab_offset > 44 && model->index_entry_count < STATES_ITEM_LIMIT);
        StatesIndexEntry *entry = &model->index_entries[model->index_entry_count];
        entry->path = string_slice(field, tab_offset + 1, field.size);
        entry->tag = field.data[0];
        entry->stage = (uint8_t)(field.data[tab_offset - 1] - '0');
        entry->id = string_slice(field, tab_offset - 42, tab_offset - 2);
        entry->kind = states_parse_mode_kind(string_slice(field, 2, string_find_byte(field, ' ', 2)));
        model->index_entry_count += 1;
    }
    offset = 0;
    while (states_next_field(oracle->intent_to_add, &offset, &field)) {
        for (uint32_t index = 0; index < model->index_entry_count; index += 1) {
            if (string_equals(model->index_entries[index].path, field)) model->index_entries[index].is_intent_to_add = true;
        }
    }
    offset = 0;
    while (states_next_field(oracle->diff, &offset, &field)) {
        String path = {};
        if (!states_next_field(oracle->diff, &offset, &path)) break;
        ASSERT(field.size == 1 && model->git_item_count < STATES_ITEM_LIMIT);
        StatesItem *item = &model->git_items[model->git_item_count];
        item->path = path;
        uint8_t letter = field.data[0];
        item->kind = letter == 'A'   ? GitChangeKind::Added
                     : letter == 'D' ? GitChangeKind::Removed
                     : letter == 'U' ? GitChangeKind::Conflicted
                                     : GitChangeKind::Modified;
        CHECK(letter == 'A' || letter == 'D' || letter == 'U' || letter == 'M' || letter == 'T');
        model->git_item_count += 1;
    }
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        String status = pass == 0 ? oracle->status : oracle->ignored_status;
        offset = 0;
        while (states_next_field(status, &offset, &field)) {
            if (field.size < 3) continue;
            if (field.data[0] == '2') {
                String original_path = {};
                states_next_field(status, &offset, &original_path);
            }
            String path = string_slice(field, 2, field.size);
            if (field.data[0] == '?' && pass == 0) {
                ASSERT(model->git_item_count < STATES_ITEM_LIMIT);
                StatesItem *item = &model->git_items[model->git_item_count];
                item->is_directory = path.data[path.size - 1] == '/';
                item->path = path;
                item->kind = GitChangeKind::Untracked;
                model->git_item_count += 1;
            }
            if (field.data[0] == 'u' && pass == 0) {
                // u <XY> <sub> <m1> <m2> <m3> <mW> <h1> <h2> <h3> <path>
                uint64_t path_offset = 0;
                for (uint32_t space = 0; space < 10; space += 1) path_offset = string_find_byte(field, ' ', path_offset) + 1;
                path = string_slice(field, path_offset, field.size);
                // The diff has its own line for an unmerged path, with a letter that depends on the stages.
                for (uint32_t index = 0; index < model->git_item_count; index += 1) {
                    if (!string_equals(model->git_items[index].path, path)) continue;
                    model->git_items[index] = model->git_items[model->git_item_count - 1];
                    model->git_item_count -= 1;
                    index -= 1;
                }
                ASSERT(model->git_item_count < STATES_ITEM_LIMIT);
                StatesItem *item = &model->git_items[model->git_item_count];
                *item = {};
                item->path = path;
                item->kind = GitChangeKind::Conflicted;
                model->git_item_count += 1;
            }
            if (field.data[0] == '!' && pass == 1) {
                ASSERT(model->ignored_path_count < STATES_ITEM_LIMIT);
                model->ignored_paths[model->ignored_path_count] = path;
                model->ignored_path_count += 1;
            }
        }
    }
}

static const StatesBaseFile *states_model_find_base_file(const StatesModel *model, String path) {
    for (uint32_t index = 0; index < model->base_file_count; index += 1) {
        if (string_equals(model->base_files[index].path, path)) return &model->base_files[index];
    }
    return nullptr;
}

// Whether a file system that ignores case and composition, as the repository says its own does,
// takes the two names for one.
static bool states_names_equal(const StatesModel *model, String a, String b) {
    if (string_equals(a, b)) return true;
    if (!model->repository->is_case_insensitive) return false;
    String composed_a = {};
    String composed_b = {};
    ASSERT(git_path_precompose(model->repository, a, model->arena, &composed_a));
    ASSERT(git_path_precompose(model->repository, b, model->arena, &composed_b));
    return string_equals_ignoring_ascii_case(composed_a, composed_b);
}

// The size of the start of `path` that names `directory` as states_names_equal compares its
// components, or INVALID_OFFSET when `path` is not `directory` and does not lie below it.
static uint64_t states_path_directory_size(const StatesModel *model, String path, String directory) {
    uint64_t path_offset = 0;
    for (uint64_t offset = 0; offset < directory.size;) {
        uint64_t end_offset = minimum(string_find_byte(directory, '/', offset), directory.size);
        if (path_offset >= path.size) return INVALID_OFFSET;
        uint64_t path_end_offset = minimum(string_find_byte(path, '/', path_offset), path.size);
        if (!states_names_equal(model, string_slice(path, path_offset, path_end_offset),
                                string_slice(directory, offset, end_offset))) {
            return INVALID_OFFSET;
        }
        offset = end_offset + 1;
        path_offset = path_end_offset + 1;
    }
    return minimum(path_offset - 1, path.size);
}

static bool states_path_is_at_or_below(const StatesModel *model, String path, String directory) {
    return states_path_directory_size(model, path, directory) != INVALID_OFFSET;
}

// True when a path of the index or the base lies below `directory`, or the index holds a submodule
// entry at it. A submodule entry that the base alone holds leaves the directory untracked, to git as well.
static bool states_model_has_tracked_path_at_or_below(const StatesModel *model, String directory) {
    for (uint32_t index = 0; index < model->index_entry_count; index += 1) {
        String path = model->index_entries[index].path;
        uint64_t directory_size = states_path_directory_size(model, path, directory);
        if (directory_size == INVALID_OFFSET) continue;
        if (path.size > directory_size || model->index_entries[index].kind == GIT_MODE_SUBMODULE) return true;
    }
    for (uint32_t index = 0; index < model->base_file_count; index += 1) {
        String path = model->base_files[index].path;
        uint64_t directory_size = states_path_directory_size(model, path, directory);
        if (directory_size == INVALID_OFFSET) continue;
        if (path.size > directory_size) return true;
    }
    return false;
}

static void states_model_expect(StatesModel *model, String path, GitChangeKind kind, bool is_listed, StatesReason reason) {
    ASSERT(model->item_count < 4 * STATES_ITEM_LIMIT);
    StatesItem *item = &model->items[model->item_count];
    *item = {};
    item->path = path;
    item->kind = kind;
    item->is_listed = is_listed;
    item->reason = reason;
    model->item_count += 1;
}

// The size of the shortest directory strictly above `path` that holds a ".git" entry on disk, or 0.
static uint64_t states_git_directory_above(StatesFixture *fixture, String path) {
    for (uint64_t offset = string_find_byte(path, '/', 0); offset != INVALID_OFFSET;
         offset = string_find_byte(path, '/', offset + 1)) {
        struct stat status;
        String directory = string_slice(path, 0, offset);
        if (states_disk_kind(fixture, directory, &status) != StatesDiskKind::Directory) return 0;
        if (states_disk_kind(fixture, path_join(directory, string_literal(".git"), &fixture->step_arena), &status) !=
            StatesDiskKind::None) {
            return offset;
        }
    }
    return 0;
}

// Rules 2 to 6 and 10 for one path of the base or the index.
static void states_model_expect_tracked_path(StatesFixture *fixture, StatesModel *model, String path) {
    const StatesBaseFile *base_file = states_model_find_base_file(model, path);
    const StatesIndexEntry *entry = nullptr;
    bool is_conflicted = false;
    for (uint32_t index = 0; index < model->index_entry_count; index += 1) {
        if (!string_equals(model->index_entries[index].path, path)) continue;
        if (model->index_entries[index].stage == 0) entry = &model->index_entries[index];
        if (model->index_entries[index].stage != 0) is_conflicted = true;
    }
    GitChangeKind none = GitChangeKind::Removed;
    // Rule 7: a submodule entry is never entered, so nothing is on disk for the paths below it.
    bool is_below_submodule = false;
    for (uint32_t index = 0; index < model->index_entry_count; index += 1) {
        const StatesIndexEntry *other = &model->index_entries[index];
        is_below_submodule |= other->kind == GIT_MODE_SUBMODULE && path.size > other->path.size &&
                              string_starts_with(path, other->path) && path.data[other->path.size] == '/';
    }
    if (!is_below_submodule && states_git_directory_above(fixture, path) != 0) {
        return states_model_expect(model, path, none, false, StatesReason::GitDirectory);
    }
    if (is_conflicted) return states_model_expect(model, path, GitChangeKind::Conflicted, true, StatesReason::AsGit);
    if (entry != nullptr && (entry->tag == 'S' || entry->tag == 's')) {
        return states_model_expect(model, path, none, false, StatesReason::SkippedInWorkTree);
    }
    bool is_assumed_unchanged = entry != nullptr && entry->tag >= 'a' && entry->tag <= 'z';
    if (is_assumed_unchanged) {
        if (base_file == nullptr) return states_model_expect(model, path, GitChangeKind::Added, true, StatesReason::Content);
        bool is_modified = base_file->kind != entry->kind || !string_equals(base_file->id, entry->id);
        return states_model_expect(model, path, GitChangeKind::Modified, is_modified, StatesReason::Content);
    }
    struct stat status;
    StatesDiskKind disk_kind = is_below_submodule ? StatesDiskKind::None : states_disk_kind(fixture, path, &status);
    if (disk_kind == StatesDiskKind::None)
        return states_model_expect(model, path, GitChangeKind::Removed, base_file != nullptr, StatesReason::AsGit);
    if (entry != nullptr && entry->kind == GIT_MODE_SUBMODULE) {
        if (base_file == nullptr)
            return states_model_expect(model, path, GitChangeKind::Added, true, StatesReason::Submodule);
        bool is_modified = disk_kind != StatesDiskKind::Directory || base_file->kind != entry->kind ||
                           !string_equals(base_file->id, entry->id);
        return states_model_expect(model, path, GitChangeKind::Modified, is_modified, StatesReason::Submodule);
    }
    if (disk_kind == StatesDiskKind::Directory || disk_kind == StatesDiskKind::Other) {
        return states_model_expect(model, path, GitChangeKind::Modified, base_file != nullptr, StatesReason::DiskKind);
    }
    if (base_file == nullptr)
        return states_model_expect(model, path, GitChangeKind::Added, entry != nullptr, StatesReason::AsGit);
    StatesReason reason = entry != nullptr ? StatesReason::Content : StatesReason::NotInIndex;
    uint32_t disk_mode_kind =
        disk_kind == StatesDiskKind::SymbolicLink ? GIT_MODE_SYMBOLIC_LINK : (GIT_MODE_FILE & GIT_MODE_KIND_MASK);
    if (base_file->kind != disk_mode_kind) {
        return states_model_expect(model, path, GitChangeKind::Modified, true,
                                   entry != nullptr ? StatesReason::AsGit : reason);
    }
    String content = states_disk_content(fixture, path, disk_kind);
    String id = states_blob_id(fixture, content);
    if (entry != nullptr && entry->kind == disk_mode_kind && string_equals(entry->id, id)) {
        return states_model_expect(model, path, GitChangeKind::Modified, !string_equals(entry->id, base_file->id), reason);
    }
    bool is_modified = !string_equals(id, base_file->id);
    if (is_modified && disk_kind == StatesDiskKind::File) {
        bool has_converted = false;
        String converted = states_convert_line_terminators(fixture, content, &has_converted);
        if (has_converted && string_equals(states_blob_id(fixture, converted), base_file->id)) is_modified = false;
    }
    states_model_expect(model, path, GitChangeKind::Modified, is_modified, reason);
}

static bool states_model_is_ignored_directory(const StatesModel *model, String directory) {
    for (uint32_t index = 0; index < model->ignored_path_count; index += 1) {
        String ignored_path = model->ignored_paths[index];
        if (ignored_path.size == 0 || ignored_path.data[ignored_path.size - 1] != '/') continue;
        if (states_path_is_at_or_below(model, directory, string_slice(ignored_path, 0, ignored_path.size - 1))) return true;
    }
    return false;
}

// Rule 7 for the directories below `directory` that hold a ".git" entry.
static void states_model_expect_git_directories(StatesFixture *fixture, const GitRepository *repository, StatesModel *model,
                                                String directory, uint32_t depth) {
    Arena *arena = &fixture->step_arena;
    String absolute_path =
        directory.size == 0 ? fixture->work_tree_path : path_join(fixture->work_tree_path, directory, arena);
    DIR *handle = opendir(string_to_c_string(absolute_path, arena));
    if (handle == nullptr || depth > 16) {
        if (handle != nullptr) closedir(handle);
        return;
    }
    for (struct dirent *entry = readdir(handle); entry != nullptr; entry = readdir(handle)) {
        String disk_name = string_from_c_string(entry->d_name);
        if (string_equals(disk_name, string_literal(".")) || string_equals(disk_name, string_literal("..")) ||
            string_equals_ignoring_ascii_case(disk_name, string_literal(".git"))) {
            continue;
        }
        struct stat status;
        if (lstat(string_to_c_string(path_join(absolute_path, disk_name, arena), arena), &status) != 0 ||
            !S_ISDIR(status.st_mode))
            continue;
        String name = {};
        ASSERT(git_path_precompose(repository, disk_name, arena, &name));
        String path = directory.size == 0 ? string_copy(name, arena) : path_join(directory, name, arena);
        if (lstat(string_to_c_string(path_join(path_join(absolute_path, disk_name, arena), string_literal(".git"), arena),
                                     arena),
                  &status) != 0) {
            states_model_expect_git_directories(fixture, repository, model, path, depth + 1);
            continue;
        }
        bool is_listed =
            !states_model_has_tracked_path_at_or_below(model, path) && !states_model_is_ignored_directory(model, path);
        if (is_listed) {
            // `git status` does not say whether a directory is ignored when the index holds a file of its name.
            char command[1024];
            snprintf(command, sizeof(command), "git check-ignore --no-index -q -- '%.*s/'", (int32_t)path.size,
                     (const char *)path.data);
            is_listed = test_git_command_run(arena, fixture->work_tree_path, string_from_c_string(command), 0, nullptr) != 0;
        }
        StringBuilder builder = string_builder_create(path.size + 2, arena);
        string_builder_append(&builder, path);
        string_builder_append_byte(&builder, '/');
        states_model_expect(model, string_builder_string(&builder), GitChangeKind::Untracked, is_listed,
                            StatesReason::GitDirectory);
        model->items[model->item_count - 1].is_directory = true;
    }
    closedir(handle);
}

// The topmost directory above `path`, at or below `directory_path`, that leads to no tracked path.
static String states_model_untracked_directory_above(const StatesModel *model, const StatesItem *item,
                                                     String directory_path) {
    String path = item->is_directory ? string_slice(item->path, 0, item->path.size - 1) : item->path;
    for (uint64_t offset = string_find_byte(path, '/', 0); offset != INVALID_OFFSET;
         offset = string_find_byte(path, '/', offset + 1)) {
        String directory = string_slice(path, 0, offset);
        if (directory.size < directory_path.size) continue;
        if (!states_model_has_tracked_path_at_or_below(model, directory)) return directory;
    }
    return String{};
}

// Rule 9: below a tracked directory an untracked path carries the name the walk entered the
// directory under: the disk's when the index or the base spells it so, else the first of their
// spellings. A run for `directory_path`, which is the first `directory_size` bytes of `disk_path`,
// enters that directory as it was asked to.
static String states_model_spell_untracked_path(const StatesModel *model, String disk_path, String directory_path,
                                                uint64_t directory_size, Arena *arena) {
    StringBuilder spelled = string_builder_create((disk_path.size + directory_path.size) * 2 + 16, arena);
    uint64_t offset = 0;
    if (directory_path.size > 0 && directory_size < disk_path.size) {
        string_builder_append(&spelled, directory_path);
        string_builder_append_byte(&spelled, '/');
        offset = directory_size + 1;
    }
    for (uint64_t end_offset = string_find_byte(disk_path, '/', offset);
         end_offset != INVALID_OFFSET && end_offset + 1 < disk_path.size;
         end_offset = string_find_byte(disk_path, '/', offset)) {
        String name = string_slice(disk_path, offset, end_offset);
        String chosen_name = {};
        bool is_exact = false;
        for (uint32_t path_index = 0; path_index < model->index_entry_count + model->base_file_count && !is_exact;
             path_index += 1) {
            String path = path_index < model->index_entry_count
                              ? model->index_entries[path_index].path
                              : model->base_files[path_index - model->index_entry_count].path;
            if (path.size <= spelled.size || !string_starts_with(path, string_builder_string(&spelled))) continue;
            uint64_t name_end_offset = string_find_byte(path, '/', spelled.size);
            if (name_end_offset == INVALID_OFFSET) continue;
            String tracked_name = string_slice(path, spelled.size, name_end_offset);
            if (!states_names_equal(model, tracked_name, name)) continue;
            is_exact = string_equals(tracked_name, name);
            if (is_exact || chosen_name.data == nullptr || string_compare(tracked_name, chosen_name) < 0)
                chosen_name = tracked_name;
        }
        if (chosen_name.data == nullptr) break;
        string_builder_append(&spelled, chosen_name);
        string_builder_append_byte(&spelled, '/');
        offset = end_offset + 1;
    }
    string_builder_append(&spelled, string_slice(disk_path, offset, disk_path.size));
    return string_builder_string(&spelled);
}

// Whether a run for `directory_path`, a spelling of the untracked file `disk_path`, reaches the
// file: a directory on the way is entered under the disk's name or under one that a tracked path
// below the directories asked for so far gives it, and the file is found under the disk's name alone.
static bool states_model_reaches_untracked_file(const StatesModel *model, String disk_path, String directory_path) {
    uint64_t disk_offset = 0;
    uint64_t asked_offset = 0;
    for (;;) {
        uint64_t disk_end_offset = string_find_byte(disk_path, '/', disk_offset);
        uint64_t asked_end_offset = string_find_byte(directory_path, '/', asked_offset);
        if ((disk_end_offset == INVALID_OFFSET) != (asked_end_offset == INVALID_OFFSET)) return false;
        if (disk_end_offset == INVALID_OFFSET) {
            return string_equals(string_slice(disk_path, disk_offset, disk_path.size),
                                 string_slice(directory_path, asked_offset, directory_path.size));
        }
        bool is_entered = string_equals(string_slice(disk_path, disk_offset, disk_end_offset),
                                        string_slice(directory_path, asked_offset, asked_end_offset));
        String asked_prefix = string_slice(directory_path, 0, asked_end_offset + 1);
        for (uint32_t index = 0; index < model->index_entry_count && !is_entered; index += 1) {
            is_entered = string_starts_with(model->index_entries[index].path, asked_prefix);
        }
        for (uint32_t index = 0; index < model->base_file_count && !is_entered; index += 1) {
            is_entered = string_starts_with(model->base_files[index].path, asked_prefix);
        }
        if (!is_entered) return false;
        disk_offset = disk_end_offset + 1;
        asked_offset = asked_end_offset + 1;
    }
}

// Rules 7 to 9 for the paths that are neither in the base nor in the index.
static void states_model_expect_untracked_paths(StatesFixture *fixture, const GitRepository *repository, StatesModel *model,
                                                String directory_path) {
    Arena *arena = &fixture->step_arena;
    for (uint32_t index = 0; index < model->git_item_count; index += 1) {
        const StatesItem *git_item = &model->git_items[index];
        if (git_item->kind != GitChangeKind::Untracked) continue;
        if (git_item->is_directory) {
            // A repository inside a directory with ".git" that git enters for its tracked paths: rule 7
            // does not enter the outer one.
            String directory = string_slice(git_item->path, 0, git_item->path.size - 1);
            if (states_git_directory_above(fixture, directory) == 0) continue;
            states_model_expect(model, git_item->path, GitChangeKind::Untracked, false, StatesReason::GitDirectory);
            model->items[model->item_count - 1].is_directory = true;
            continue;
        }
        if (states_model_find_base_file(model, git_item->path) != nullptr) continue;
        // Rule 9: the file is the tracked path that the index or the base spells otherwise.
        bool is_tracked = false;
        for (uint32_t entry_index = 0; entry_index < model->index_entry_count && !is_tracked; entry_index += 1) {
            String path = model->index_entries[entry_index].path;
            is_tracked = states_path_directory_size(model, path, git_item->path) == path.size;
        }
        for (uint32_t file_index = 0; file_index < model->base_file_count && !is_tracked; file_index += 1) {
            String path = model->base_files[file_index].path;
            is_tracked = states_path_directory_size(model, path, git_item->path) == path.size;
        }
        if (is_tracked) {
            states_model_expect(model, git_item->path, GitChangeKind::Untracked, false, StatesReason::Spelling);
            continue;
        }
        bool is_listed = states_git_directory_above(fixture, git_item->path) == 0;
        states_model_expect(model, git_item->path, GitChangeKind::Untracked, is_listed,
                            is_listed ? StatesReason::AsGit : StatesReason::GitDirectory);
    }
    states_model_expect_git_directories(fixture, repository, model, String{}, 0);

    uint32_t item_count = model->item_count;
    for (uint32_t index = 0; index < item_count; index += 1) {
        StatesItem *item = &model->items[index];
        if (item->kind != GitChangeKind::Untracked || !item->is_listed) continue;
        String directory = states_model_untracked_directory_above(model, item, directory_path);
        if (directory.size == 0) continue;
        uint32_t count = 0;
        for (uint32_t other_index = 0; other_index < item_count; other_index += 1) {
            const StatesItem *other = &model->items[other_index];
            count += other->kind == GitChangeKind::Untracked && other->is_listed &&
                     states_path_is_at_or_below(model, other->path, directory);
        }
        if (count <= GIT_UNTRACKED_DIRECTORY_FILE_LIMIT) continue;
        for (uint32_t other_index = 0; other_index < item_count; other_index += 1) {
            StatesItem *other = &model->items[other_index];
            if (other->kind != GitChangeKind::Untracked || !other->is_listed ||
                !states_path_is_at_or_below(model, other->path, directory))
                continue;
            other->is_listed = false;
            other->reason = StatesReason::WholeDirectory;
        }
        StringBuilder builder = string_builder_create(directory.size + 2, arena);
        string_builder_append(&builder, directory);
        string_builder_append_byte(&builder, '/');
        states_model_expect(model, string_builder_string(&builder), GitChangeKind::Untracked, true,
                            StatesReason::WholeDirectory);
        model->items[model->item_count - 1].is_directory = true;
    }

    for (uint32_t index = 0; index < model->item_count; index += 1) {
        StatesItem *item = &model->items[index];
        if (item->kind != GitChangeKind::Untracked || !item->is_listed) continue;
        item->disk_path = item->path;
        item->path = states_model_spell_untracked_path(model, item->disk_path, String{}, 0, arena);
    }
}

// The whole expected list, ascending by path; `*expected` holds indices into model->items.
static void states_model_build(StatesFixture *fixture, const GitRepository *repository, const StatesOracle *oracle,
                               String directory_path, StatesModel *model, uint32_t **expected, uint32_t *expected_count) {
    Arena *arena = &fixture->step_arena;
    *model = {};
    model->repository = repository;
    model->arena = arena;
    states_model_parse(fixture, oracle, model);
    for (uint32_t index = 0; index < model->base_file_count; index += 1) {
        states_model_expect_tracked_path(fixture, model, model->base_files[index].path);
    }
    for (uint32_t index = 0; index < model->index_entry_count; index += 1) {
        String path = model->index_entries[index].path;
        bool is_repeated = index > 0 && string_equals(model->index_entries[index - 1].path, path);
        if (!is_repeated && states_model_find_base_file(model, path) == nullptr)
            states_model_expect_tracked_path(fixture, model, path);
    }
    states_model_expect_untracked_paths(fixture, repository, model, directory_path);

    String *paths = arena_allocate_array<String>(arena, model->item_count + 1);
    uint32_t *indices = arena_allocate_array<uint32_t>(arena, model->item_count + 1);
    ASSERT(paths != nullptr && indices != nullptr);
    uint32_t count = 0;
    for (uint32_t index = 0; index < model->item_count; index += 1) {
        const StatesItem *item = &model->items[index];
        if (!item->is_listed) continue;
        bool is_below = string_starts_with(item->path, directory_path) &&
                        (item->path.size == directory_path.size || item->path.data[directory_path.size] == '/');
        if (directory_path.size > 0 && item->kind == GitChangeKind::Untracked) {
            // What lies in the directory is listed under the spelling the run was asked for.
            uint64_t directory_size = states_path_directory_size(model, item->disk_path, directory_path);
            bool is_file_itself = directory_size == item->disk_path.size;
            is_below = directory_size != INVALID_OFFSET &&
                       (!is_file_itself || states_model_reaches_untracked_file(model, item->disk_path, directory_path));
            if (is_below) {
                model->items[index].path =
                    is_file_itself
                        ? directory_path
                        : states_model_spell_untracked_path(model, item->disk_path, directory_path, directory_size, arena);
            }
        }
        if (directory_path.size > 0 && !is_below) continue;
        paths[index] = item->path;
        indices[count] = index;
        count += 1;
    }
    sort_strings(paths, indices, count);
    *expected = indices;
    *expected_count = count;
}

// Every departure of the expected list from what git lists must be one that a rule of the header
// states; `departure_counts` counts them by rule.
static void states_model_check_against_git(const StatesModel *model, uint64_t *departure_counts) {
    for (uint32_t index = 0; index < model->git_item_count; index += 1) {
        const StatesItem *git_item = &model->git_items[index];
        const StatesItem *item = nullptr;
        for (uint32_t pass = 0; pass < 2 && item == nullptr; pass += 1) {
            for (uint32_t item_index = 0; item_index < model->item_count && item == nullptr; item_index += 1) {
                String path = model->items[item_index].path;
                bool is_equal =
                    pass == 0 ? string_equals(path, git_item->path) : states_names_equal(model, path, git_item->path);
                if (is_equal) item = &model->items[item_index];
            }
        }
        bool is_as_git = item != nullptr && item->is_listed && item->kind == git_item->kind;
        bool is_stated = item != nullptr && item->reason != StatesReason::AsGit;
        CHECK(is_as_git || is_stated);
        if (!is_as_git && !is_stated) {
            printf("  git lists %d %.*s, the model %s without a rule\n", (int32_t)git_item->kind,
                   (int32_t)git_item->path.size, (const char *)git_item->path.data,
                   item == nullptr ? "nothing" : "something else");
        }
        if (!is_as_git && is_stated) departure_counts[(uint32_t)item->reason] += 1;
    }
    for (uint32_t index = 0; index < model->item_count; index += 1) {
        const StatesItem *item = &model->items[index];
        if (!item->is_listed) continue;
        bool is_listed_by_git = false;
        for (uint32_t git_index = 0; git_index < model->git_item_count; git_index += 1) {
            const StatesItem *git_item = &model->git_items[git_index];
            is_listed_by_git |= git_item->kind == item->kind && states_names_equal(model, git_item->path, item->path);
        }
        CHECK(is_listed_by_git || item->reason != StatesReason::AsGit);
        if (!is_listed_by_git && item->reason == StatesReason::AsGit) {
            printf("  the model lists %d %.*s, git does not, without a rule\n", (int32_t)item->kind,
                   (int32_t)item->path.size, (const char *)item->path.data);
        }
        if (!is_listed_by_git && item->reason != StatesReason::AsGit) departure_counts[(uint32_t)item->reason] += 1;
    }
}

// Whether a symbolic link lies below `path`.
static bool states_directory_has_link(Arena *arena, String path, uint32_t depth) {
    DIR *handle = opendir(string_to_c_string(path, arena));
    if (handle == nullptr) return false;
    bool has_link = false;
    for (struct dirent *entry = readdir(handle); entry != nullptr && !has_link; entry = readdir(handle)) {
        String name = string_from_c_string(entry->d_name);
        if (string_equals(name, string_literal(".")) || string_equals(name, string_literal(".."))) continue;
        String entry_path = path_join(path, name, arena);
        struct stat status;
        if (lstat((const char *)entry_path.data, &status) != 0) continue;
        has_link = S_ISLNK(status.st_mode) ||
                   (S_ISDIR(status.st_mode) && depth < 24 && states_directory_has_link(arena, entry_path, depth + 1));
    }
    closedir(handle);
    return has_link;
}

// Whether a symbolic link lies in the root of the fixture outside the work tree, where STATES_LINK_TARGETS
// says there is never one.
static bool states_root_has_link_outside_work_tree(StatesFixture *fixture) {
    DIR *handle = opendir(string_to_c_string(fixture->root_path, &fixture->step_arena));
    if (handle == nullptr) return false;
    bool has_link = false;
    for (struct dirent *entry = readdir(handle); entry != nullptr && !has_link; entry = readdir(handle)) {
        String name = string_from_c_string(entry->d_name);
        if (string_equals(name, string_literal(".")) || string_equals(name, string_literal("..")) ||
            string_equals(name, string_literal("w")))
            continue;
        String entry_path = path_join(fixture->root_path, name, &fixture->step_arena);
        struct stat status;
        if (lstat((const char *)entry_path.data, &status) != 0) continue;
        has_link = S_ISLNK(status.st_mode) ||
                   (S_ISDIR(status.st_mode) && states_directory_has_link(&fixture->step_arena, entry_path, 1));
    }
    closedir(handle);
    return has_link;
}

constexpr uint64_t STATES_LISTING_CAPACITY = 4 << 20;

// A hash over the name, kind, size, inode, link count, modification time and status change time of
// everything below `path`: whatever a run that only reads leaves as it was. Access times are left out.
// `listing` gets the same values as a line of text per entry, for the message when two hashes differ.
static uint64_t states_tree_fingerprint(Arena *arena, String path, uint32_t depth, StringBuilder *listing) {
    uint64_t fingerprint = 0;
    DIR *handle = opendir(string_to_c_string(path, arena));
    if (handle == nullptr) return 1;
    for (struct dirent *entry = readdir(handle); entry != nullptr; entry = readdir(handle)) {
        String name = string_from_c_string(entry->d_name);
        if (string_equals(name, string_literal(".")) || string_equals(name, string_literal(".."))) continue;
        String entry_path = path_join(path, name, arena);
        struct stat status;
        if (lstat((const char *)entry_path.data, &status) != 0) continue;
        uint64_t values[] = {
            hash_bytes(name.data, name.size),
            (uint64_t)status.st_mode,
            (uint64_t)status.st_size,
            (uint64_t)status.st_ino,
            (uint64_t)status.st_nlink,
            (uint64_t)status.st_mtimespec.tv_sec,
            (uint64_t)status.st_mtimespec.tv_nsec,
            (uint64_t)status.st_ctimespec.tv_sec,
            (uint64_t)status.st_ctimespec.tv_nsec,
        };
        uint64_t entry_fingerprint = hash_bytes((const uint8_t *)values, sizeof(values));
        char line[256];
        snprintf(line, sizeof(line), " mode %o size %lld inode %llu links %u modified %lld.%09ld changed %lld.%09ld\n",
                 (uint32_t)status.st_mode, (long long)status.st_size, (unsigned long long)status.st_ino,
                 (uint32_t)status.st_nlink, (long long)status.st_mtimespec.tv_sec, (long)status.st_mtimespec.tv_nsec,
                 (long long)status.st_ctimespec.tv_sec, (long)status.st_ctimespec.tv_nsec);
        string_builder_append(listing, entry_path);
        string_builder_append(listing, string_from_c_string(line));
        if (S_ISDIR(status.st_mode) && depth < 24)
            entry_fingerprint ^= hash_uint64(states_tree_fingerprint(arena, entry_path, depth + 1, listing));
        fingerprint += hash_uint64(entry_fingerprint);
    }
    closedir(handle);
    return fingerprint;
}

// The lines of `listing` that `other` does not have, at most 20 of them.
static void states_print_listing_difference(const char *label, String listing, String other) {
    uint32_t printed_count = 0;
    uint64_t line_start = 0;
    for (uint64_t offset = 0; offset < listing.size && printed_count < 20; offset += 1) {
        if (listing.data[offset] != '\n') continue;
        String line = string_slice(listing, line_start, offset + 1);
        line_start = offset + 1;
        bool is_found = false;
        for (uint64_t other_offset = 0; other_offset + line.size <= other.size && !is_found; other_offset += 1) {
            bool is_line_start = other_offset == 0 || other.data[other_offset - 1] == '\n';
            is_found = is_line_start && memcmp(other.data + other_offset, line.data, line.size) == 0;
        }
        if (is_found) continue;
        printf("  %s: %.*s", label, (int32_t)line.size, (const char *)line.data);
        printed_count += 1;
    }
}

// Whether everything below the root of the fixture is as `fingerprint_before` and `listing_before` (of
// states_tree_fingerprint) found it; when not, says what differs.
static bool states_tree_is_unchanged(StatesFixture *fixture, uint64_t fingerprint_before, StringBuilder *listing_before) {
    StringBuilder listing_after = string_builder_create(STATES_LISTING_CAPACITY, &fixture->step_arena);
    uint64_t fingerprint_after = states_tree_fingerprint(&fixture->step_arena, fixture->root_path, 0, &listing_after);
    if (fingerprint_before == fingerprint_after) return true;
    printf("below the root of the fixture something changed while the lists were made:\n");
    states_print_listing_difference("before", string_builder_string(listing_before), string_builder_string(&listing_after));
    states_print_listing_difference("after ", string_builder_string(&listing_after), string_builder_string(listing_before));
    return false;
}

static void states_print_log(StatesFixture *fixture) {
    if (fixture->is_log_printed) return;
    fixture->is_log_printed = true;
    String log = string_builder_string(&fixture->log);
    uint64_t start_offset =
        log.size > 6000 ? maximum<uint64_t>(log.size - 6000, minimum(fixture->log_step_offset, log.size - 1500)) : 0;
    if (getenv("CX_STATES_SEED") != nullptr) start_offset = 0;
    printf("the operations before this state:\n%.*s\n", (int32_t)(log.size - start_offset),
           (const char *)log.data + start_offset);
}

// The path with every byte that is not printable ASCII as \xNN, for messages.
static const char *states_escape(StatesFixture *fixture, String path) {
    StringBuilder builder = string_builder_create(path.size * 4 + 1, &fixture->step_arena);
    for (uint64_t offset = 0; offset < path.size; offset += 1) {
        uint8_t byte = path.data[offset];
        if (byte >= 0x20 && byte < 0x7f) {
            string_builder_append_byte(&builder, byte);
        } else {
            string_builder_append(&builder, string_literal("\\x"));
            string_builder_append_hexadecimal(&builder, byte, 2);
        }
    }
    string_builder_append_byte(&builder, 0);
    return (const char *)builder.data;
}

static const char *const STATES_KIND_NAMES[] = {"Added", "Untracked", "Modified", "Removed", "Conflicted"};

static GitResult states_list(StatesFixture *fixture, GitRepository *repository, const char *base, String directory_path,
                             GitChangedFiles *changed_files, GitTreeFile **base_files, uint32_t *base_file_count) {
    *base_files = nullptr;
    *base_file_count = 0;
    if (base != nullptr) {
        GitObjectId commit_id = test_git_id(string_from_c_string(base), repository->object_id_size);
        GitCommit commit = {};
        CHECK(git_commit_read(repository, commit_id, &fixture->step_arena, &commit) == GitResult::Ok);
        CHECK(git_tree_list_files(repository, commit.tree_id, &fixture->step_arena, base_files, base_file_count, nullptr) ==
              GitResult::Ok);
    }
    GitChangedFilesRequest request = {};
    request.base_files = *base_files;
    request.base_file_count = *base_file_count;
    request.directory_path = directory_path;
    request.hashed_file_size_limit = UINT64_MAX;
    request.hashed_size_limit = UINT64_MAX;
    return git_changed_files_list(repository, &request, changed_files, nullptr);
}

// Compares one list with the expected one and checks what the header says of every list.
static bool states_compare(StatesFixture *fixture, const GitRepository *repository, const StatesModel *model,
                           const uint32_t *expected, uint32_t expected_count, GitResult result,
                           const GitChangedFiles *changed_files, const GitTreeFile *base_files, uint32_t base_file_count,
                           const char *label) {
    uint64_t failure_count = test_failure_count;
    CHECK(result == GitResult::Ok);
    CHECK(!changed_files->is_truncated);
    CHECK(!changed_files->has_seen_index_lock);
    CHECK(changed_files->index_fingerprint == git_index_fingerprint(repository));
    uint32_t expected_index = 0;
    uint32_t index = 0;
    while (expected_index < expected_count || index < changed_files->count) {
        const StatesItem *expected_item =
            expected_index < expected_count ? &model->items[expected[expected_index]] : nullptr;
        const GitChangedFile *item = index < changed_files->count ? &changed_files->items[index] : nullptr;
        int32_t order = expected_item == nullptr ? 1
                        : item == nullptr        ? -1
                                                 : string_compare(expected_item->path, item->path);
        if (order == 0 && expected_item->kind == item->kind && expected_item->is_directory == item->is_directory) {
            expected_index += 1;
            index += 1;
            continue;
        }
        test_check_count += 1;
        test_report_failure("the list is the expected one", __FILE__, __LINE__);
        bool is_printed = test_failure_count - failure_count <= 12;
        if (order <= 0) {
            if (is_printed)
                printf("  %s: expected %s %s (%s)\n", label, STATES_KIND_NAMES[(uint32_t)expected_item->kind],
                       states_escape(fixture, expected_item->path), STATES_REASON_NAMES[(uint32_t)expected_item->reason]);
            expected_index += 1;
        }
        if (order >= 0) {
            if (is_printed)
                printf("  %s: listed   %s %s%s\n", label, STATES_KIND_NAMES[(uint32_t)item->kind],
                       states_escape(fixture, item->path), item->is_unverified ? " (unverified)" : "");
            index += 1;
        }
    }
    for (index = 0; index < changed_files->count; index += 1) {
        const GitChangedFile *item = &changed_files->items[index];
        CHECK(index == 0 || string_compare(changed_files->items[index - 1].path, item->path) < 0);
        CHECK(item->path.data[item->path.size] == 0);
        CHECK(!item->is_unverified);
        CHECK(!item->is_directory ||
              (item->kind == GitChangeKind::Untracked && item->path.data[item->path.size - 1] == '/'));
        uint32_t base_file_index = git_tree_files_find(base_files, base_file_count, item->path);
        CHECK(item->base_file_index == base_file_index);
        CHECK((base_file_index != INVALID_INDEX) ==
                  (item->kind == GitChangeKind::Modified || item->kind == GitChangeKind::Removed) ||
              item->kind == GitChangeKind::Conflicted);
    }
    if (test_failure_count != failure_count) states_print_log(fixture);
    return test_failure_count == failure_count;
}

static void states_fixture_create(StatesFixture *fixture, uint64_t seed) {
    *fixture = {};
    fixture->arena = arena_create(STATES_LOG_CAPACITY + (1 << 20));
    fixture->step_arena = arena_create(256 << 20);
    fixture->random_state = seed;
    fixture->root_path = test_directory_create(&fixture->arena);
    fixture->work_tree_path = path_join(fixture->root_path, string_literal("w"), &fixture->arena);
    fixture->log = string_builder_create(STATES_LOG_CAPACITY, &fixture->arena);
    test_git_run(&fixture->arena, fixture->root_path, "git init -q w");
    CHECK(test_file_write(path_join(fixture->root_path, string_literal("outside"), &fixture->arena),
                          string_literal("outside the work tree\n")));
    states_write_file(fixture, "a", string_literal("one\n"));
    states_write_file(fixture, "d/b.txt", string_literal("two\nlines\n"));
    states_write_file(fixture, "d/s/K", string_literal("aaa\n"));
    states_shell(fixture, "git add -A");
    states_commit(fixture);
}

static void states_fixture_destroy(StatesFixture *fixture) {
    if (!fixture->is_kept) test_directory_remove(fixture->root_path);
    arena_destroy(&fixture->step_arena);
    arena_destroy(&fixture->arena);
    *fixture = {};
}

// One step: a few operations, then the lists of a run that knows nothing, of one that keeps
// `warm` from the steps before, and of one restricted to a directory, against the expected lists.
static bool states_step(StatesFixture *fixture, GitChangedFiles *warm, uint64_t *departure_counts) {
    arena_rewind(&fixture->step_arena, 0);
    fixture->log_step_offset = fixture->log.size;
    uint64_t operation_count = 1 + states_random(fixture, 4);
    for (uint64_t operation = 0; operation < operation_count; operation += 1) {
        states_apply_operation(fixture);
        bool has_link_outside = states_root_has_link_outside_work_tree(fixture);
        CHECK(!has_link_outside);
        if (has_link_outside) {
            states_print_log(fixture);
            return false;
        }
    }
    uint64_t base_choice = states_random(fixture, 10);
    const char *base = base_choice == 0 || fixture->commit_count == 0 ? nullptr
                       : base_choice < 6                              ? fixture->commit_ids[fixture->commit_count - 1]
                                         : fixture->commit_ids[states_random(fixture, fixture->commit_count)];
    states_log(fixture, "  base %s", base == nullptr ? "none" : base);

    StatesOracle oracle = {};
    bool has_oracle = states_oracle_read(fixture, base, &oracle);
    GitRepository *repository = arena_allocate_array<GitRepository>(&fixture->step_arena, 1);
    ASSERT(repository != nullptr);
    GitResult open_result = git_repository_open(repository, fixture->work_tree_path);
    CHECK(open_result == GitResult::Ok);
    if (open_result != GitResult::Ok) {
        git_repository_close(repository);
        return false;
    }
    StatesModel model = {};
    uint32_t *expected = nullptr;
    uint32_t expected_count = 0;
    if (has_oracle) states_model_build(fixture, repository, &oracle, String{}, &model, &expected, &expected_count);
    // git reads a .gitignore that is skipped in the work tree and not on disk from the index, which
    // git_ignore does not: what such a file ignores is listed. Such states are not compared.
    for (uint32_t index = 0; index < model.index_entry_count && has_oracle; index += 1) {
        const StatesIndexEntry *entry = &model.index_entries[index];
        struct stat status;
        has_oracle =
            !((entry->tag == 'S' || entry->tag == 's') && string_ends_with(entry->path, string_literal(".gitignore")) &&
              states_disk_kind(fixture, entry->path, &status) == StatesDiskKind::None);
    }
    if (!has_oracle) {
        // Without an expected list the run must still end well and change nothing.
        StringBuilder listing = string_builder_create(STATES_LISTING_CAPACITY, &fixture->step_arena);
        uint64_t fingerprint = states_tree_fingerprint(&fixture->step_arena, fixture->root_path, 0, &listing);
        GitTreeFile *files = nullptr;
        uint32_t file_count = 0;
        CHECK(states_list(fixture, repository, base, String{}, warm, &files, &file_count) == GitResult::Ok);
        bool is_unchanged = states_tree_is_unchanged(fixture, fingerprint, &listing);
        CHECK(is_unchanged);
        if (!is_unchanged) states_print_log(fixture);
        git_repository_close(repository);
        departure_counts[(uint32_t)StatesReason::AsGit] += 1;
        return true;
    }
    states_model_check_against_git(&model, departure_counts);

    StringBuilder listing_before = string_builder_create(STATES_LISTING_CAPACITY, &fixture->step_arena);
    uint64_t fingerprint_before = states_tree_fingerprint(&fixture->step_arena, fixture->root_path, 0, &listing_before);
    GitTreeFile *base_files = nullptr;
    uint32_t base_file_count = 0;
    GitChangedFiles cold = {};
    GitResult cold_result = states_list(fixture, repository, base, String{}, &cold, &base_files, &base_file_count);
    GitResult warm_result = states_list(fixture, repository, base, String{}, warm, &base_files, &base_file_count);
    bool is_as_expected = states_compare(fixture, repository, &model, expected, expected_count, cold_result, &cold,
                                         base_files, base_file_count, "cold");
    is_as_expected &= states_compare(fixture, repository, &model, expected, expected_count, warm_result, warm, base_files,
                                     base_file_count, "warm");

    if (expected_count > 0 && is_as_expected) {
        // Restricted to a directory above a listed path, or to the path itself.
        String path = model.items[expected[states_random(fixture, expected_count)]].path;
        uint64_t slash_count = 0;
        for (uint64_t offset = 0; offset < path.size; offset += 1) slash_count += path.data[offset] == '/';
        uint64_t chosen = states_random(fixture, slash_count + 1);
        String directory_path = path.data[path.size - 1] == '/' ? string_slice(path, 0, path.size - 1) : path;
        for (uint64_t offset = 0; offset < path.size && chosen < slash_count; offset += 1) {
            if (path.data[offset] != '/') continue;
            if (chosen == 0) {
                directory_path = string_slice(path, 0, offset);
                break;
            }
            chosen -= 1;
        }
        StatesModel restricted_model = {};
        states_model_build(fixture, repository, &oracle, directory_path, &restricted_model, &expected, &expected_count);
        GitResult restricted_result =
            states_list(fixture, repository, base, directory_path, &cold, &base_files, &base_file_count);
        char label[1024];
        snprintf(label, sizeof(label), "restricted to '%.*s'", (int32_t)directory_path.size,
                 (const char *)directory_path.data);
        is_as_expected &= states_compare(fixture, repository, &restricted_model, expected, expected_count, restricted_result,
                                         &cold, base_files, base_file_count, label);
    }
    bool is_unchanged = states_tree_is_unchanged(fixture, fingerprint_before, &listing_before);
    CHECK(is_unchanged);
    if (!is_unchanged) states_print_log(fixture);
    git_changed_files_destroy(&cold);
    git_repository_close(repository);
    return is_as_expected;
}
