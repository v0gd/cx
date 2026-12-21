#pragma once

#include "base/base.h"
#include "base/memory.h"

// Decides whether git ignores an untracked path, following gitignore(5): patterns from the user's
// global excludes file, from info/exclude and from the .gitignore of every directory on the way
// down, where later and deeper patterns win, "!" re-includes, a trailing "/" restricts a pattern to
// directories, a "/" elsewhere anchors it to the directory of its file, and "**" spans directories.
// Nothing below an ignored directory can be re-included.
//
// Cost: matching one name against one pattern takes at most GIT_IGNORE_MATCH_WORK_LIMIT steps, with
// or without "**"; a match that would need more counts as no match. git_ignore_is_ignored tries
// every pattern in scope, last to first: O(patterns.count) matches per call.
// git_ignore_is_path_ignored also reads the .gitignore of every parent directory. Both are for
// jobs, not for the main loop thread.

constexpr uint32_t GIT_IGNORE_DEPTH_LIMIT = 256;
constexpr uint32_t GIT_IGNORE_PATTERN_LIMIT = 1u << 20;
constexpr uint64_t GIT_IGNORE_FILE_SIZE_LIMIT = 4ull << 20;
constexpr uint32_t GIT_IGNORE_PATTERN_SIZE_LIMIT = 4096;
constexpr uint32_t GIT_IGNORE_MATCH_WORK_LIMIT = 100000;
constexpr uint64_t GIT_IGNORE_ARENA_SIZE = 256ull << 20;

struct GitIgnorePattern {
    String text;                    // without the leading "!" and "/", and without the trailing "/"
    uint32_t directory_path_size;   // size of the path, relative to the work tree, of the directory the pattern file is in
    bool is_negated;
    bool is_directory_only;
    bool is_anchored;               // contains a "/" other than a trailing one: matched against the path below its directory
    bool has_wildcard;
};

struct GitIgnore {
    Arena arena;
    String work_tree_path;
    bool is_case_insensitive;
    // A pattern file was larger than GIT_IGNORE_FILE_SIZE_LIMIT, a pattern line longer than
    // GIT_IGNORE_PATTERN_SIZE_LIMIT, or a limit below was reached: some patterns are not applied.
    bool is_truncated;
    Array<GitIgnorePattern> patterns;                        // in order of increasing precedence
    // patterns.count and arena.used_size when each directory was entered, so that leaving restores them.
    uint64_t pattern_count_at_depth[GIT_IGNORE_DEPTH_LIMIT];
    uint64_t arena_used_size_at_depth[GIT_IGNORE_DEPTH_LIMIT];
    uint32_t depth;
    uint8_t *directory_path;                                 // path of the directory entered last, relative to the work tree
    uint64_t directory_path_size;
};

// Loads the global excludes file and the repository's info/exclude; either path may be empty or
// name a file that does not exist. With `is_case_insensitive` (GitRepository.is_case_insensitive)
// patterns and names are compared ignoring ASCII case.
void git_ignore_create(GitIgnore *ignore, String work_tree_path, String info_exclude_path, String global_excludes_path,
                       bool is_case_insensitive);
void git_ignore_destroy(GitIgnore *ignore);

// A walk over the work tree tells where it is. Entering a directory loads its .gitignore; leaving
// forgets it again. The work tree is entered first with an empty name; after that each call enters
// the child `name` of the directory entered last. Beyond GIT_IGNORE_DEPTH_LIMIT nested directories
// nothing more is loaded.
void git_ignore_enter_directory(GitIgnore *ignore, String name);
void git_ignore_leave_directory(GitIgnore *ignore);

// Whether the entry `name` of the directory entered last is ignored. `is_directory` is false for a
// symbolic link, whatever it points to. The caller does not enter ignored directories, which is
// what makes everything below them ignored.
bool git_ignore_is_ignored(const GitIgnore *ignore, String name, bool is_directory);

// For a single question outside a walk: enters every parent directory of `path` from the work tree
// down, asks, and leaves them again. True as well when a parent is ignored.
bool git_ignore_is_path_ignored(GitIgnore *ignore, String path, bool is_directory);
