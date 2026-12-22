#include "git/git_objects.h"

#include "base/string.h"
#include "git/git_object_reader.h"

GitResult git_object_read_header(GitRepository *repository, GitObjectId id, GitObjectKind *kind, uint64_t *size) {
    GitObjectReader reader;
    git_object_reader_create(&reader, repository, nullptr);
    GitResult result = git_object_reader_read_header(&reader, id, kind, size);
    git_object_reader_destroy(&reader);
    return result;
}

GitResult git_object_read(GitRepository *repository, GitObjectId id, uint64_t size_limit, Arena *arena, GitObjectKind *kind,
                          String *content, JobControl *control) {
    ASSERT(arena != &repository->scratch);
    GitObjectReader reader;
    git_object_reader_create(&reader, repository, control);
    GitResult result = git_object_reader_read(&reader, id, size_limit, arena, kind, content);
    git_object_reader_destroy(&reader);
    return result;
}

GitResult git_object_reader_peel_to_commit(GitObjectReader *reader, GitObjectId id, GitObjectId *commit_id) {
    GitRepository *repository = reader->repository;
    Arena *scratch = &repository->scratch;
    *commit_id = {};
    GitObjectId current_id = id;
    for (uint32_t tag_count = 0;; tag_count += 1) {
        // The object is read whole, although only a tag is looked into: a header alone is not checked
        // against the object id, and a damaged one could pass a tag or a blob off as a commit.
        uint64_t scratch_mark = scratch->used_size;
        GitObjectKind kind;
        String content;
        GitResult result = git_object_reader_read(reader, current_id, GIT_COMMIT_SIZE_LIMIT, scratch, &kind, &content);
        if (result == GitResult::TooLarge) {
            uint64_t size;
            GitResult header_result = git_object_reader_read_header(reader, current_id, &kind, &size);
            if (header_result != GitResult::Ok) result = header_result;
            if (header_result == GitResult::Ok && (kind == GitObjectKind::Tree || kind == GitObjectKind::Blob))
                result = GitResult::NotFound;
        }
        if (result == GitResult::Ok && kind == GitObjectKind::Commit) {
            arena_rewind(scratch, scratch_mark);
            *commit_id = current_id;
            return GitResult::Ok;
        }
        if (result == GitResult::Ok && kind != GitObjectKind::Tag) result = GitResult::NotFound;
        if (result == GitResult::Ok && tag_count == GIT_TAG_CHAIN_LIMIT) result = GitResult::LimitExceeded;
        if (result == GitResult::Ok) {
            String keyword = string_literal("object ");
            uint64_t digit_count = 2 * (uint64_t)repository->object_id_size;
            String digits = string_slice(content, keyword.size, keyword.size + digit_count);
            bool is_well_formed = string_starts_with(content, keyword) && content.size > keyword.size + digit_count &&
                                  content.data[keyword.size + digit_count] == '\n' &&
                                  git_object_id_parse(digits, repository->object_id_size, &current_id);
            if (!is_well_formed) result = GitResult::Corrupt;
        }
        arena_rewind(scratch, scratch_mark);
        if (result != GitResult::Ok) return result;
    }
}

GitResult git_object_peel_to_commit(GitRepository *repository, GitObjectId id, GitObjectId *commit_id) {
    GitObjectReader reader;
    git_object_reader_create(&reader, repository, nullptr);
    GitResult result = git_object_reader_peel_to_commit(&reader, id, commit_id);
    git_object_reader_destroy(&reader);
    return result;
}

static String git_commit_message_summary(String message) {
    uint64_t offset = 0;
    while (offset < message.size) {
        uint64_t line_end_offset = string_find_byte(message, '\n', offset);
        if (line_end_offset == INVALID_OFFSET) line_end_offset = message.size;
        String line = string_trim(string_slice(message, offset, line_end_offset));
        if (line.size > 0) return line;
        offset = line_end_offset + 1;
    }
    return String{};
}

GitResult git_commit_read(GitRepository *repository, GitObjectId commit_id, Arena *arena, GitCommit *commit) {
    Arena *scratch = &repository->scratch;
    ASSERT(arena != scratch);
    *commit = {};
    uint64_t scratch_mark = scratch->used_size;
    GitObjectReader reader;
    git_object_reader_create(&reader, repository, nullptr);
    String content;
    GitResult result =
        git_object_reader_read_kind(&reader, commit_id, GitObjectKind::Commit, GIT_COMMIT_SIZE_LIMIT, scratch, &content);
    GitCommitText text = {};
    if (result == GitResult::Ok && !git_commit_text_parse(content, repository->object_id_size, &text)) {
        result = GitResult::Corrupt;
    }
    if (result == GitResult::Ok) {
        uint64_t arena_mark = arena->used_size;
        GitObjectId *parent_ids = arena_allocate_array<GitObjectId>(arena, text.parent_count);
        String summary = string_copy(git_commit_message_summary(text.message), arena);
        if (parent_ids == nullptr || summary.data == nullptr) {
            arena_rewind(arena, arena_mark);
            result = GitResult::ArenaFull;
        } else {
            for (uint32_t parent_index = 0; parent_index < text.parent_count; parent_index += 1) {
                parent_ids[parent_index] =
                    git_commit_text_parent_id(content, repository->object_id_size, &text, parent_index);
            }
            commit->tree_id = text.tree_id;
            commit->parent_ids = parent_ids;
            commit->parent_count = text.parent_count;
            commit->committer_time_seconds = text.committer_time_seconds;
            commit->summary = summary;
        }
    }
    arena_rewind(scratch, scratch_mark);
    git_object_reader_destroy(&reader);
    return result;
}

bool git_blob_is_lfs_pointer(String content) {
    return content.size <= 1024 &&
           string_starts_with(content, string_literal("version https://git-lfs.github.com/spec/v1\n"));
}
