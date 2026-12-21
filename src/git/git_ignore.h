#pragma once

#include "base/base.h"
#include "base/memory.h"

// Decides whether git ignores an untracked path, following gitignore(5): patterns from the user's
// global excludes file, from .git/info/exclude and from the .gitignore of every directory on the way
// down, where later and deeper patterns win, "!" re-includes, a trailing "/" restricts a pattern to
// directories, a "/" elsewhere anchors it to the directory of its file, and "**" spans directories.
// Nothing below an ignored directory can be re-included.
//
// Matching one name against one pattern is linear in their sizes for patterns without "**" and
// bounded by GIT_IGNORE_MATCH_WORK_LIMIT steps otherwise; a pattern that would need more does not match.

constexpr uint32_t GIT_IGNORE_DEPTH_LIMIT = 256;
constexpr uint32_t GIT_IGNORE_PATTERN_LIMIT = 1u << 20;
constexpr uint64_t GIT_IGNORE_FILE_SIZE_LIMIT = 4ull << 20;
constexpr uint32_t GIT_IGNORE_MATCH_WORK_LIMIT = 100000;

struct GitIgnorePattern {
    String text;                 // without the leading "!" and "/", and without the trailing "/"
    uint32_t base_path_size;     // size of the path, relative to the work tree, of the directory the pattern file is in
    bool is_negated;
    bool is_directory_only;
    bool is_anchored;            // contains a "/" other than a trailing one: matched against the path below its directory
    bool has_wildcard;
};

struct GitIgnore {
    Arena arena;
    String work_tree_path;
    Array<GitIgnorePattern> patterns;                        // in order of increasing precedence
    // patterns.count and arena.used_size when each directory was entered, so that leaving restores them.
    uint64_t pattern_count_at_depth[GIT_IGNORE_DEPTH_LIMIT];
    uint64_t arena_used_size_at_depth[GIT_IGNORE_DEPTH_LIMIT];
    uint32_t depth;
    uint8_t *directory_path;                                 // path of the directory entered last, relative to the work tree
    uint64_t directory_path_size;
};

// Loads the global excludes file and the repository's info/exclude; either path may be empty or
// name a file that does not exist.
void git_ignore_create(GitIgnore *ignore, String work_tree_path, String info_exclude_path, String global_excludes_path);
void git_ignore_destroy(GitIgnore *ignore);

// A walk over the work tree tells where it is. Entering a directory loads its .gitignore; leaving
// forgets it again. The work tree root is entered first with an empty name; after that each call
// enters the child `name` of the directory entered last.
// Beyond GIT_IGNORE_DEPTH_LIMIT nested directories, nothing more is loaded.
void git_ignore_enter_directory(GitIgnore *ignore, String name);
void git_ignore_leave_directory(GitIgnore *ignore);

// Whether the entry `name` of the directory entered last is ignored. The caller does not enter
// ignored directories, which is what makes everything below them ignored.
bool git_ignore_is_ignored(const GitIgnore *ignore, String name, bool is_directory);

// For a single question outside a walk: enters every parent directory of `path` (relative to the
// work tree) from the root, asks, and leaves them again. True as well when a parent is ignored.
bool git_ignore_is_path_ignored(GitIgnore *ignore, String path, bool is_directory);
