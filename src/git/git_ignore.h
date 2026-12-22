#pragma once

#include "base/base.h"
#include "base/memory.h"

// Decides whether git ignores an untracked path, following gitignore(5): patterns from the user's
// global excludes file, from info/exclude and from the .gitignore of every directory on the way
// down, where later and deeper patterns win, "!" re-includes, a trailing "/" restricts a pattern to
// directories, a "/" elsewhere anchors it to the directory of its file, and "**" spans directories.
// Nothing below an ignored directory can be re-included.
//
// Cost: a step looks at one byte of a pattern or of the path. Matching one name against one pattern
// takes at most GIT_IGNORE_MATCH_WORK_LIMIT steps, with or without "**"; a match that would need
// more counts as no match. A match goes back only to the last "*" of a path component and to the
// last "**": "a*a*a*b" against a run of "a" and "**/a/**/a/**/b" against a deep path cost one pass.
// git_ignore_is_ignored looks at every pattern in scope, last to first, and rules most of them out
// by their size or by their first or last byte, in constant time each. On the others one call spends
// at most GIT_IGNORE_CALL_WORK_LIMIT steps, whatever the pattern files hold: the steps of each match,
// and the size of each pattern without wildcards that is as long as the text it is compared with. A
// name that is not decided by then counts as not ignored. Either limit sets is_truncated. Measured
// on an M3 Max: 180 to 5700 ns for a name against 200 patterns; for hostile pattern files 4 to 14 ms
// until a call has spent its steps, and 1 to 6 ms to look at a million patterns that take one step
// or none. git_ignore_is_path_ignored asks once per component of the path and reads the .gitignore
// of every parent directory. Both are for jobs, not for the main loop thread.
//
// Where git itself departs from gitignore(5), git is followed, because the list of untracked files
// must be the one `git status` shows: with `is_case_insensitive` an uppercase letter that is escaped
// with "\" or stands alone in a bracket expression matches nothing. The git that is followed is
// 2.54: "**" that does not stand alone between separators is a "*" ("ab**/c" matches "abx/c" and
// neither "abc" nor "abx/y/c"), which older versions read otherwise behind the literal start of a
// pattern.

constexpr uint32_t GIT_IGNORE_DEPTH_LIMIT = 256;
constexpr uint32_t GIT_IGNORE_PATH_SIZE_LIMIT = 1u << 16;
constexpr uint32_t GIT_IGNORE_PATTERN_LIMIT = 1u << 20;
constexpr uint64_t GIT_IGNORE_FILE_SIZE_LIMIT = 4ull << 20;
constexpr uint32_t GIT_IGNORE_PATTERN_SIZE_LIMIT = 4096;
constexpr uint32_t GIT_IGNORE_MATCH_WORK_LIMIT = 100000;
constexpr uint32_t GIT_IGNORE_CALL_WORK_LIMIT = 4u << 20;
constexpr uint64_t GIT_IGNORE_ARENA_SIZE = 256ull << 20;

struct GitIgnorePattern {
    // Without the leading "!" and "/", and without the trailing "/". With has_wildcard as it was
    // written; otherwise with every "\x" replaced by "x", so that it is compared byte for byte.
    String text;
    uint32_t directory_path_size;   // size of the path, relative to the work tree, of the directory the pattern file is in
    bool is_negated;
    bool is_directory_only;
    bool is_anchored; // contains a "/" other than a trailing one: matched against the path below its directory
    bool has_wildcard;
};

struct GitIgnore {
    Arena arena;
    String work_tree_path;
    bool is_case_insensitive;
    // A pattern file was larger than GIT_IGNORE_FILE_SIZE_LIMIT, a pattern line longer than
    // GIT_IGNORE_PATTERN_SIZE_LIMIT, or another limit of this header was reached: some patterns were
    // not applied, to every name or to the one that was asked about. Once set it stays set.
    bool is_truncated;
    // In order of increasing precedence. A pattern that can match nothing (empty, ending in a lone
    // "\", with a bracket expression that has no end or names an unknown class) is not kept.
    Array<GitIgnorePattern> patterns;
    // patterns.count and arena.used_size when each directory was entered, so that leaving restores
    // them. arena_used_size_at_depth is INVALID_OFFSET for a directory whose path is not held.
    uint64_t pattern_count_at_depth[GIT_IGNORE_DEPTH_LIMIT];
    uint64_t arena_used_size_at_depth[GIT_IGNORE_DEPTH_LIMIT];
    uint32_t depth; // directories entered and not left; not bounded by the limit
    // Path, relative to the work tree, of the deepest directory entered whose path is held;
    // GIT_IGNORE_PATH_SIZE_LIMIT bytes in `arena`.
    uint8_t *directory_path;
    uint64_t directory_path_size;
};

// Loads the global excludes file and the repository's info/exclude; either path may be empty or
// name a file that does not exist. With `is_case_insensitive` (GitRepository.is_case_insensitive)
// patterns and names are compared ignoring ASCII case. A pattern file that cannot be opened, cannot
// be read to the end it had when it was opened, or is not a regular file holds no patterns. No
// .gitignore is read when `work_tree_path` is empty, nor when open() cannot take it (PATH_MAX bytes
// or more, or a zero byte), which sets is_truncated.
void git_ignore_create(GitIgnore *ignore, String work_tree_path, String info_exclude_path, String global_excludes_path,
                       bool is_case_insensitive);
void git_ignore_destroy(GitIgnore *ignore);

// A walk over the work tree tells where it is. Entering a directory loads its .gitignore; leaving
// forgets it again. The work tree is entered first with an empty name; after that each call enters
// the child `name` of the directory entered last. Beyond GIT_IGNORE_DEPTH_LIMIT nested directories
// nothing more is loaded.
//
// Entering costs one open() (two when the path of the .gitignore has PATH_MAX bytes or more) and,
// when there is a .gitignore, one pass over its bytes. As in git, a .gitignore that is a symbolic
// link is not read, and neither is one whose path below the work tree has PATH_MAX bytes or more.
// Unlike git, which reads a .gitignore that is absent from the work tree from its index when the
// entry is skipped there (a sparse checkout), only the work tree is read: what the rules of such a
// file ignore is not ignored.
// Leaving restores `patterns` and `arena` to what they were before the matching enter, in constant
// time plus the size of the name.
//
// The path of a directory is not held when the directory lies beyond GIT_IGNORE_DEPTH_LIMIT nested
// directories, when its path is longer than GIT_IGNORE_PATH_SIZE_LIMIT, when `name` cannot be a
// directory entry (empty, ".", "..", or with a '/' or a zero byte in it), or when the path of its
// parent is not held. Nothing is loaded for such a directory, patterns with is_anchored are not
// applied to its entries, and is_truncated is set. It is left like any other. Leaving without a
// matching enter does nothing.
void git_ignore_enter_directory(GitIgnore *ignore, String name);
void git_ignore_leave_directory(GitIgnore *ignore);

// Whether the entry `name` of the directory entered last is ignored. `is_directory` is false for a
// symbolic link, whatever it points to. The caller does not enter ignored directories, which is
// what makes everything below them ignored. Before the work tree is entered, `name` is taken as an
// entry of the work tree and only the patterns git_ignore_create loaded apply. False for an empty name.
bool git_ignore_is_ignored(GitIgnore *ignore, String name, bool is_directory);

// For a single question outside a walk (depth 0): enters every parent directory of `path` from the
// work tree down, asks, and leaves them again. True as well when a parent is ignored; the
// directories below an ignored parent are not entered. Empty components of `path` are skipped, and
// a path without any component is not ignored.
bool git_ignore_is_path_ignored(GitIgnore *ignore, String path, bool is_directory);
