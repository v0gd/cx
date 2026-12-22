#pragma once

#include <zlib.h>

#include "base/base.h"
#include "base/job_control.h"
#include "base/memory.h"
#include "git/git_objects.h"
#include "git/git_repository.h"

// Reads the objects of one repository for the duration of one call of a public function; private to
// src/git. It holds the zlib state, so that a call that reads thousands of objects sets it up once.
// zlib keeps that state (about 40 KB) in memory of its own.

constexpr uint64_t GIT_PACK_BLOCK_SIZE = 4096;

struct GitObjectReader {
    GitRepository *repository;
    JobControl *control;   // may be null
    z_stream stream;
    bool has_stream;
    // A pack this read relied on went away, or the packs were listed again while pack indices were
    // held: what was read so far cannot be trusted and the read starts over.
    bool is_disturbed;
    uint64_t scratch_peak_size;
    uint64_t content_end_mark;   // used_size of the target arena right after the content of the read was allocated
    // The start of the pack entry read last: its header and as much of its data as came with it.
    uint8_t block[GIT_PACK_BLOCK_SIZE];
};

void git_object_reader_create(GitObjectReader *reader, GitRepository *repository, JobControl *control);
// Also returns the physical memory of the repository's scratch when much of it was used while the
// reader lived. The reader sees what its own reads take; a caller that fills scratch itself tells it
// with git_object_reader_note_scratch_use before it rewinds.
void git_object_reader_destroy(GitObjectReader *reader);
void git_object_reader_note_scratch_use(GitObjectReader *reader);

// What git_object_read and git_object_read_header promise. Scratch memory is rewound to where it
// was before the call; when `arena` is the repository's scratch, the content is what is left on top.
GitResult git_object_reader_read(GitObjectReader *reader, GitObjectId id, uint64_t size_limit, Arena *arena,
                                 GitObjectKind *kind, String *content);
GitResult git_object_reader_read_header(GitObjectReader *reader, GitObjectId id, GitObjectKind *kind, uint64_t *size);
// Reads an object that must be of `kind` into `arena`: Corrupt when it is of another kind.
GitResult git_object_reader_read_kind(GitObjectReader *reader, GitObjectId id, GitObjectKind kind, uint64_t size_limit,
                                      Arena *arena, String *content);
// What git_object_peel_to_commit promises.
GitResult git_object_reader_peel_to_commit(GitObjectReader *reader, GitObjectId id, GitObjectId *commit_id);

// The parts of a commit object. `content` is not copied: `message` is a slice of it.
struct GitCommitText {
    GitObjectId tree_id;
    uint64_t first_parent_offset;   // parent lines have one size and follow each other
    uint32_t parent_count;
    int64_t committer_time_seconds;
    String message;
};

// False when `content` does not start with a tree line followed by well-formed parent lines.
bool git_commit_text_parse(String content, uint32_t object_id_size, GitCommitText *text);
GitObjectId git_commit_text_parent_id(String content, uint32_t object_id_size, const GitCommitText *text,
                                      uint32_t parent_index);
