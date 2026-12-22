#include "git/git_changed_files.h"

#include <CommonCrypto/CommonDigest.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "base/string.h"
#include "git/git_file.h"
#include "git/git_ignore.h"
#include "git/git_index.h"
#include "git/git_list.h"
#include "git/git_sort.h"

constexpr uint64_t HASH_BUFFER_SIZE = 1 << 18;
constexpr uint32_t CANCEL_CHECK_INTERVAL = 256;
// A walk that took more scratch than this gives the physical memory back when it ends.
constexpr uint64_t SCRATCH_RELEASE_SIZE = 64ull << 20;
constexpr int32_t FILE_OPEN_FLAGS = O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW;
// For a path of several components below the work tree: no component may be a symbolic link, also
// not one that took the place of a directory after the walk saw it.
constexpr int32_t DIRECTORY_OPEN_FLAGS = O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW_ANY | O_DIRECTORY;

enum struct DiskKind : uint8_t {
    None,   // nothing is at the path
    File,
    SymbolicLink,
    Directory,
    Other,   // socket, pipe, device
};

// What lstat() says about one path.
struct DiskStatus {
    DiskKind kind;
    uint64_t size;
    uint64_t inode;
    int64_t modified_seconds;
    int64_t changed_seconds;
    uint32_t modified_nanosecond_part;
    uint32_t changed_nanosecond_part;
    int64_t modified_nanoseconds;
    int64_t changed_nanoseconds;
};

static void system_call_count_add() {
    git_system_call_count.fetch_add(1, std::memory_order_relaxed);
}

// Errors that say that no file can be at a path; EILSEQ is the answer to a name the file system cannot hold.
static bool error_is_missing_path(int32_t error) {
    return error == ENOENT || error == ENOTDIR || error == ENAMETOOLONG || error == ELOOP || error == EILSEQ;
}

// A time outside the 292 years around 1970 that fit becomes the nearest time that fits.
static int64_t time_to_nanoseconds(struct timespec time) {
    int64_t nanoseconds = 0;
    if (__builtin_mul_overflow((int64_t)time.tv_sec, (int64_t)1000000000, &nanoseconds) ||
        __builtin_add_overflow(nanoseconds, (int64_t)time.tv_nsec, &nanoseconds)) {
        return time.tv_sec < 0 ? INT64_MIN : INT64_MAX;
    }
    return nanoseconds;
}

static DiskKind disk_kind_from_mode(mode_t mode) {
    if (S_ISREG(mode)) return DiskKind::File;
    if (S_ISLNK(mode)) return DiskKind::SymbolicLink;
    if (S_ISDIR(mode)) return DiskKind::Directory;
    return DiskKind::Other;
}

static void disk_status_set(DiskStatus *status, const struct stat *system_status) {
    status->kind = disk_kind_from_mode(system_status->st_mode);
    status->size = system_status->st_size < 0 ? 0 : (uint64_t)system_status->st_size;
    status->inode = (uint64_t)system_status->st_ino;
    status->modified_seconds = (int64_t)system_status->st_mtimespec.tv_sec;
    status->changed_seconds = (int64_t)system_status->st_ctimespec.tv_sec;
    status->modified_nanosecond_part = (uint32_t)system_status->st_mtimespec.tv_nsec;
    status->changed_nanosecond_part = (uint32_t)system_status->st_ctimespec.tv_nsec;
    status->modified_nanoseconds = time_to_nanoseconds(system_status->st_mtimespec);
    status->changed_nanoseconds = time_to_nanoseconds(system_status->st_ctimespec);
}

// lstat() of `name` in the directory `directory_descriptor`. False with kind None when nothing is
// there; false with kind Other when the answer could not be had.
static bool disk_status_read(int32_t directory_descriptor, const char *name, DiskStatus *status) {
    *status = {};
    struct stat system_status;
    system_call_count_add();
    if (fstatat(directory_descriptor, name, &system_status, AT_SYMLINK_NOFOLLOW) != 0) {
        status->kind = error_is_missing_path(errno) ? DiskKind::None : DiskKind::Other;
        return false;
    }
    disk_status_set(status, &system_status);
    return true;
}

static int64_t wall_clock_nanoseconds() {
    struct timespec now = {};
    clock_gettime(CLOCK_REALTIME, &now);
    return time_to_nanoseconds(now);
}

// Hashes the content of one blob piece by piece.
struct BlobHash {
    uint32_t object_id_size;
    CC_SHA1_CTX sha1;
    CC_SHA256_CTX sha256;
};

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

static void blob_hash_update(BlobHash *hash, const uint8_t *data, uint64_t size) {
    ASSERT(size <= UINT32_MAX);
    if (hash->object_id_size == GIT_SHA1_SIZE) {
        CC_SHA1_Update(&hash->sha1, data, (CC_LONG)size);
    } else {
        CC_SHA256_Update(&hash->sha256, data, (CC_LONG)size);
    }
}

static void blob_hash_start(BlobHash *hash, uint32_t object_id_size, uint64_t content_size) {
    hash->object_id_size = object_id_size;
    if (object_id_size == GIT_SHA1_SIZE) {
        CC_SHA1_Init(&hash->sha1);
    } else {
        CC_SHA256_Init(&hash->sha256);
    }
    uint8_t header_bytes[32];
    StringBuilder header = {header_bytes, 0, sizeof(header_bytes), false};
    string_builder_append(&header, string_literal("blob "));
    string_builder_append_uint64(&header, content_size);
    string_builder_append_byte(&header, 0);
    blob_hash_update(hash, header.data, header.size);
}

static GitObjectId blob_hash_finish(BlobHash *hash) {
    GitObjectId id = {};
    if (hash->object_id_size == GIT_SHA1_SIZE) {
        CC_SHA1_Final(id.bytes, &hash->sha1);
    } else {
        CC_SHA256_Final(id.bytes, &hash->sha256);
    }
    return id;
}

#pragma clang diagnostic pop

// One name in a directory that the index or the base holds: a file, or a directory with files below.
struct TrackedChild {
    String name;                   // in the spelling of the index, or of the base when the index does not hold it
    uint32_t first_index_entry;
    uint32_t index_entry_count;
    uint32_t first_base_file;
    uint32_t base_file_count;
    const char *disk_name;         // the name system calls reach it by
    uint32_t disk_child_index;     // the directory entry that is this child; INVALID_INDEX when none is
    DiskKind disk_kind;            // what the directory holds under the name
    bool is_directory;
    bool is_listed;
    bool is_unverified;
    GitChangeKind change_kind;
};

// One entry of a directory on disk.
struct DiskChild {
    String name;                   // in git's spelling
    const char *disk_name;         // as the directory lists it
    uint64_t inode;
    uint32_t first_alias_source;   // of a directory, in its frame's child_alias_sources; INVALID_INDEX when none
    DiskKind kind;
    bool is_claimed;               // it is a tracked child, or a submodule: not untracked
};

// The paths that the index and the base hold below a directory under another spelling of its name
// than the one the walk lists it under (rule 9). They are examined where the walk meets that
// spelling; where the directory is listed they only keep their files from being taken for untracked.
struct AliasSource {
    uint32_t first_index_entry;
    uint32_t index_entry_count;
    uint32_t first_base_file;
    uint32_t base_file_count;
    uint64_t prefix_size;          // of the directory's path in that spelling, with its '/'
    uint32_t next_alias_source;    // of the same directory entry; INVALID_INDEX at the end
};

// A directory the walk is in.
struct WalkFrame {
    WalkFrame *parent;
    uint64_t scratch_mark;
    String prefix;             // the path of the directory with a '/' behind it; empty for the work tree
    const char *disk_path;     // below the work tree, as the disk spells it; empty for the work tree; null when is_absent
    String filter_path;        // not empty: only the child this path leads through is looked at
    uint32_t first_index_entry;
    uint32_t index_entry_count;
    uint32_t first_base_file;
    uint32_t base_file_count;
    TrackedChild *tracked_children;
    DiskChild *disk_children;
    GitList<AliasSource> child_alias_sources;   // of its disk children, chained from first_alias_source
    AliasSource *alias_sources;                 // its own
    TrackedChild *other_spellings;              // directories that a filter_path left out and that may be its child
    uint32_t alias_source_count;
    uint32_t other_spelling_count;
    uint32_t tracked_child_count;
    uint32_t disk_child_count;
    uint32_t next_tracked_child;
    uint32_t next_disk_child;
    bool is_prepared;          // its children are known and its files are examined
    bool is_untracked;         // neither the index nor the base holds a path below it
    bool is_absent;            // the disk holds no such directory
    bool is_tracked_only;      // what is untracked below it is not listed
    bool has_entered_ignore;
};

struct Walk {
    GitRepository *repository;
    const GitChangedFilesRequest *request;
    GitChangedFiles *changed_files;
    JobControl *control;
    GitIndex index;
    GitIgnore ignore;
    Array<GitChangedFile> items;
    // Every directory is opened below this descriptor, so that a work tree that is moved during the
    // walk stays the directory the walk is in.
    int32_t work_tree_descriptor;
    WalkFrame *frame;
    // The untracked directory that is being listed file by file until it holds too many files.
    WalkFrame *untracked_root;
    uint64_t untracked_item_mark;
    uint64_t untracked_arena_mark;
    uint8_t *hash_buffer;        // HASH_BUFFER_SIZE bytes
    uint8_t *converted_buffer;   // HASH_BUFFER_SIZE + 1 bytes
    GitObjectId empty_blob_id;
    uint64_t scratch_peak_size;
    uint64_t progress_count;     // what the job control was told is done
    uint32_t work_since_cancel_check;
    GitResult result;
    bool is_finished;            // nothing more is listed: the list is full
};

static bool walk_is_cancelled(Walk *walk) {
    if (!job_control_is_cancel_requested(walk->control)) return false;
    walk->result = GitResult::Cancelled;
    return true;
}

// Called once per unit of work that makes no system call; looks at the job control now and then.
static bool walk_is_cancelled_after_work(Walk *walk) {
    walk->work_since_cancel_check += 1;
    if (walk->work_since_cancel_check < CANCEL_CHECK_INTERVAL) return false;
    walk->work_since_cancel_check = 0;
    return walk_is_cancelled(walk);
}

static void walk_add_progress(Walk *walk, uint64_t tracked_path_count) {
    walk->progress_count += tracked_path_count;
    job_control_add_done_size(walk->control, tracked_path_count);
}

static bool hashed_file_has_status(const GitHashedFile *hashed, const DiskStatus *status) {
    return hashed->size == status->size && hashed->inode == status->inode &&
           hashed->modified_nanoseconds == status->modified_nanoseconds &&
           hashed->changed_nanoseconds == status->changed_nanoseconds;
}

static uint32_t hashed_files_find(const GitChangedFiles *changed_files, uint64_t path_hash) {
    HashProbe probe;
    return hash_index_first(&changed_files->hashed_file_index, path_hash, &probe);
}

// One entry per path hash: a file that is hashed again takes the place of its earlier entry.
static void hashed_files_keep(GitChangedFiles *changed_files, const GitHashedFile *hashed) {
    uint32_t hashed_file_index = hashed_files_find(changed_files, hashed->path_hash);
    if (hashed_file_index != INVALID_INDEX) {
        changed_files->hashed_files.items[hashed_file_index] = *hashed;
        return;
    }
    GitHashedFile *kept = array_append(&changed_files->hashed_files);
    if (kept == nullptr) return;
    *kept = *hashed;
    bool is_inserted = hash_index_insert(&changed_files->hashed_file_index, hashed->path_hash,
                                         (uint32_t)(changed_files->hashed_files.count - 1));
    ASSERT(is_inserted);
}

static bool walk_can_read(const Walk *walk, uint64_t size) {
    uint64_t limit = walk->request->hashed_size_limit;
    uint64_t hashed_size = walk->changed_files->hashed_size;
    return size <= walk->request->hashed_file_size_limit && hashed_size <= limit && size <= limit - hashed_size;
}

static bool modification_is_before_margin(int64_t modified_nanoseconds, int64_t read_nanoseconds) {
    int64_t latest_nanoseconds = 0;
    if (__builtin_sub_overflow(read_nanoseconds, (int64_t)GIT_HASH_RACY_MARGIN_NANOSECONDS, &latest_nanoseconds))
        return false;
    return modified_nanoseconds <= latest_nanoseconds;
}

static uint64_t line_terminator_pairs_count(const uint8_t *data, uint64_t size, bool *ends_in_carriage_return) {
    uint64_t pair_count = *ends_in_carriage_return && data[0] == '\n' ? 1 : 0;
    String text = {data, size};
    for (uint64_t offset = string_find_byte(text, '\r', 0); offset != INVALID_OFFSET;
         offset = string_find_byte(text, '\r', offset + 1)) {
        if (offset + 1 < size && data[offset + 1] == '\n') pair_count += 1;
    }
    *ends_in_carriage_return = data[size - 1] == '\r';
    return pair_count;
}

enum struct HashOutcome : uint8_t {
    Hashed,
    Missing,      // nothing is at the path any more
    Unverified,   // a limit forbids reading it, or it could not be read, or it changed while it was read
    Cancelled,
};

// Fills `hashed` (all but path_hash) from the regular file `name` of a directory.
// `*is_stable` says whether the result may be kept for later runs.
static HashOutcome walk_hash_file(Walk *walk, int32_t directory_descriptor, const char *name, GitHashedFile *hashed,
                                  bool *is_stable) {
    *is_stable = false;
    if (walk_is_cancelled(walk)) return HashOutcome::Cancelled;
    int32_t descriptor = -1;
    do {
        system_call_count_add();
        descriptor = openat(directory_descriptor, name, FILE_OPEN_FLAGS);
    } while (descriptor < 0 && errno == EINTR);
    if (descriptor < 0) return errno == ENOENT || errno == ENOTDIR ? HashOutcome::Missing : HashOutcome::Unverified;

    HashOutcome outcome = HashOutcome::Unverified;
    struct stat system_status;
    DiskStatus status = {};
    system_call_count_add();
    bool is_readable = fstat(descriptor, &system_status) == 0 && S_ISREG(system_status.st_mode);
    if (is_readable) {
        disk_status_set(&status, &system_status);
        is_readable = walk_can_read(walk, status.size);
    }
    int64_t read_nanoseconds = wall_clock_nanoseconds();
    uint32_t object_id_size = walk->repository->object_id_size;
    uint64_t *hashed_size = &walk->changed_files->hashed_size;
    uint64_t pair_count = 0;
    BlobHash hash;
    if (is_readable) {
        blob_hash_start(&hash, object_id_size, status.size);
        bool ends_in_carriage_return = false;
        for (uint64_t offset = 0; offset < status.size && is_readable;) {
            uint64_t piece_size = 0;
            if (walk_is_cancelled(walk)) outcome = HashOutcome::Cancelled;
            is_readable = outcome != HashOutcome::Cancelled &&
                          git_file_read_at(descriptor, offset, walk->hash_buffer,
                                           minimum(HASH_BUFFER_SIZE, status.size - offset), &piece_size) == GitResult::Ok &&
                          piece_size > 0;
            if (!is_readable) break;
            *hashed_size += piece_size;
            offset += piece_size;
            blob_hash_update(&hash, walk->hash_buffer, piece_size);
            pair_count += line_terminator_pairs_count(walk->hash_buffer, piece_size, &ends_in_carriage_return);
        }
    }
    GitObjectId id = {};
    GitObjectId converted_id = {};
    if (is_readable) id = blob_hash_finish(&hash);
    if (is_readable && pair_count > 0) {
        is_readable = walk_can_read(walk, status.size);
        if (is_readable) blob_hash_start(&hash, object_id_size, status.size - pair_count);
        bool has_pending_carriage_return = false;
        uint64_t converted_size = 0;
        for (uint64_t offset = 0; offset < status.size && is_readable;) {
            uint64_t piece_size = 0;
            if (walk_is_cancelled(walk)) outcome = HashOutcome::Cancelled;
            is_readable = outcome != HashOutcome::Cancelled &&
                          git_file_read_at(descriptor, offset, walk->hash_buffer,
                                           minimum(HASH_BUFFER_SIZE, status.size - offset), &piece_size) == GitResult::Ok &&
                          piece_size > 0;
            if (!is_readable) break;
            *hashed_size += piece_size;
            offset += piece_size;
            uint64_t piece_converted_size = 0;
            for (uint64_t piece_offset = 0; piece_offset < piece_size; piece_offset += 1) {
                uint8_t byte = walk->hash_buffer[piece_offset];
                if (has_pending_carriage_return && byte != '\n') walk->converted_buffer[piece_converted_size++] = '\r';
                has_pending_carriage_return = byte == '\r';
                if (!has_pending_carriage_return) walk->converted_buffer[piece_converted_size++] = byte;
            }
            blob_hash_update(&hash, walk->converted_buffer, piece_converted_size);
            converted_size += piece_converted_size;
        }
        if (is_readable && has_pending_carriage_return) {
            uint8_t carriage_return = '\r';
            blob_hash_update(&hash, &carriage_return, 1);
            converted_size += 1;
        }
        // Another size means that the file changed between the two passes.
        is_readable = is_readable && converted_size == status.size - pair_count;
        if (is_readable) converted_id = blob_hash_finish(&hash);
    }
    if (is_readable) {
        // A writer that was at work while the file was read has moved one of these.
        DiskStatus status_after = {};
        system_call_count_add();
        is_readable = fstat(descriptor, &system_status) == 0;
        if (is_readable) disk_status_set(&status_after, &system_status);
        is_readable = is_readable && status_after.size == status.size &&
                      status_after.modified_nanoseconds == status.modified_nanoseconds &&
                      status_after.changed_nanoseconds == status.changed_nanoseconds;
    }
    git_file_close(descriptor);
    if (!is_readable) return outcome;

    hashed->size = status.size;
    hashed->inode = status.inode;
    hashed->modified_nanoseconds = status.modified_nanoseconds;
    hashed->changed_nanoseconds = status.changed_nanoseconds;
    hashed->id = id;
    hashed->converted_id = converted_id;
    *is_stable = modification_is_before_margin(status.modified_nanoseconds, read_nanoseconds);
    return HashOutcome::Hashed;
}

// The same for a symbolic link, whose content is the path it holds.
static HashOutcome walk_hash_symbolic_link(Walk *walk, int32_t directory_descriptor, const char *name,
                                           const DiskStatus *status, GitHashedFile *hashed, bool *is_stable) {
    *is_stable = false;
    if (walk_is_cancelled(walk)) return HashOutcome::Cancelled;
    if (!walk_can_read(walk, status->size)) return HashOutcome::Unverified;
    uint8_t target[GIT_PATH_SIZE_LIMIT];
    int64_t read_nanoseconds = wall_clock_nanoseconds();
    system_call_count_add();
    ssize_t target_size = readlinkat(directory_descriptor, name, (char *)target, sizeof(target));
    if (target_size < 0) return errno == ENOENT || errno == ENOTDIR ? HashOutcome::Missing : HashOutcome::Unverified;
    // Another size than lstat() gave means that the link was replaced in between.
    if ((uint64_t)target_size != status->size) return HashOutcome::Unverified;
    walk->changed_files->hashed_size += (uint64_t)target_size;
    BlobHash hash;
    blob_hash_start(&hash, walk->repository->object_id_size, (uint64_t)target_size);
    blob_hash_update(&hash, target, (uint64_t)target_size);
    hashed->size = status->size;
    hashed->inode = status->inode;
    hashed->modified_nanoseconds = status->modified_nanoseconds;
    hashed->changed_nanoseconds = status->changed_nanoseconds;
    hashed->id = blob_hash_finish(&hash);
    hashed->converted_id = {};
    *is_stable = modification_is_before_margin(status->modified_nanoseconds, read_nanoseconds);
    return HashOutcome::Hashed;
}

static Arena *walk_scratch(Walk *walk) {
    return &walk->repository->scratch;
}

// What children are ordered by: the name, with a '/' behind the name of a directory. This is the
// order of the paths below them.
static int32_t child_key_compare(String a, bool a_is_directory, String b, bool b_is_directory) {
    uint64_t common_size = minimum(a.size, b.size);
    int32_t order = common_size == 0 ? 0 : memcmp(a.data, b.data, common_size);
    if (order != 0) return order;
    uint64_t a_size = a.size + (a_is_directory ? 1 : 0);
    uint64_t b_size = b.size + (b_is_directory ? 1 : 0);
    if (common_size == a_size || common_size == b_size) return a_size == b_size ? 0 : (a_size < b_size ? -1 : 1);
    uint8_t a_byte = common_size < a.size ? a.data[common_size] : '/';
    uint8_t b_byte = common_size < b.size ? b.data[common_size] : '/';
    return a_byte == b_byte ? 0 : (a_byte < b_byte ? -1 : 1);
}

// The name of the child of a directory that `path` is or lies below; the directory's prefix has
// `prefix_size` bytes.
static String path_child_name(String path, uint64_t prefix_size, bool *is_directory) {
    uint64_t end_offset = string_find_byte(path, '/', prefix_size);
    *is_directory = end_offset != INVALID_OFFSET;
    return string_slice(path, prefix_size, end_offset);
}

static bool path_is_below_child(String path, uint64_t prefix_size, String name) {
    return path.size > prefix_size && path.size - prefix_size > name.size && path.data[prefix_size + name.size] == '/' &&
           memcmp(path.data + prefix_size, name.data, name.size) == 0;
}

// The end of the run of paths that start at `first_item` and lie below the child `name`, found
// with a number of comparisons logarithmic in its length.
template <typename T> static uint32_t paths_find_child_end(const T *items, uint32_t first_item, uint32_t end_item,
                                                           uint64_t prefix_size, String name) {
    uint32_t inside_item = first_item;
    uint32_t step = 1;
    while (end_item - inside_item > step && path_is_below_child(items[inside_item + step].path, prefix_size, name)) {
        inside_item += step;
        if (step < (1u << 30)) step *= 2;
    }
    uint32_t outside_item = end_item - inside_item > step ? inside_item + step : end_item;
    while (outside_item - inside_item > 1) {
        uint32_t middle_item = inside_item + (outside_item - inside_item) / 2;
        if (path_is_below_child(items[middle_item].path, prefix_size, name)) {
            inside_item = middle_item;
        } else {
            outside_item = middle_item;
        }
    }
    return outside_item;
}

template <typename T> static uint32_t paths_find_group_end(const T *items, uint32_t first_item, uint32_t end_item,
                                                           uint64_t prefix_size, String name, bool is_directory) {
    if (is_directory) return paths_find_child_end(items, first_item, end_item, prefix_size, name);
    uint32_t next_item = first_item + 1;
    while (next_item < end_item && string_equals(items[next_item].path, items[first_item].path)) next_item += 1;
    return next_item;
}

// A name that can stand in a directory and that the walk may follow. A repository can be made to
// hold any name; "..", or ".git" on a file system that ignores case, would lead out of the work tree.
static bool tracked_name_is_valid(String name) {
    if (name.size == 0 || string_find_byte(name, 0, 0) != INVALID_OFFSET) return false;
    if (string_equals(name, string_literal(".")) || string_equals(name, string_literal(".."))) return false;
    return !string_equals_ignoring_ascii_case(name, string_literal(".git"));
}

// Splits the first component off a path of directory names.
static String filter_path_split(String filter_path, String *rest) {
    uint64_t end_offset = string_find_byte(filter_path, '/', 0);
    *rest = end_offset == INVALID_OFFSET ? String{} : string_slice(filter_path, end_offset + 1, filter_path.size);
    return string_slice(filter_path, 0, end_offset);
}

static bool name_is_ascii(String name) {
    for (uint64_t offset = 0; offset < name.size; offset += 1) {
        if (name.data[offset] >= 0x80) return false;
    }
    return true;
}

// Whether a file system that ignores case and composition may take the two names for one: lstat()
// has the last word. How it folds letters beyond ASCII is not known here.
static bool names_can_be_one(String a, String b) {
    if (!name_is_ascii(a) && !name_is_ascii(b)) return true;
    return string_equals_ignoring_ascii_case(a, b);
}

// Appends the children of a directory whose path has `prefix_size` bytes with its '/': the names
// that `source`, the index entries and base files below it, continue with. With a `filter_name`,
// only the child of that name; the directories that may be that child in another spelling go to
// `other_spellings`.
static bool walk_build_children(Walk *walk, const AliasSource *source, String filter_name, GitList<TrackedChild> *children,
                                GitList<TrackedChild> *other_spellings) {
    const GitIndexEntry *entries = walk->index.entries;
    const GitTreeFile *base_files = walk->request->base_files;
    uint32_t index_entry = source->first_index_entry;
    uint32_t index_end = index_entry + source->index_entry_count;
    uint32_t base_file = source->first_base_file;
    uint32_t base_end = base_file + source->base_file_count;
    uint64_t prefix_size = source->prefix_size;
    while (index_entry < index_end || base_file < base_end) {
        if (walk_is_cancelled_after_work(walk)) return false;
        String index_name = {};
        String base_name = {};
        bool index_is_directory = false;
        bool base_is_directory = false;
        if (index_entry < index_end)
            index_name = path_child_name(entries[index_entry].path, prefix_size, &index_is_directory);
        if (base_file < base_end) base_name = path_child_name(base_files[base_file].path, prefix_size, &base_is_directory);
        int32_t order = 0;
        if (base_file == base_end) {
            order = -1;
        } else if (index_entry == index_end) {
            order = 1;
        } else {
            order = child_key_compare(index_name, index_is_directory, base_name, base_is_directory);
        }
        TrackedChild child = {};
        child.name = order <= 0 ? index_name : base_name;
        child.is_directory = order <= 0 ? index_is_directory : base_is_directory;
        child.first_index_entry = index_entry;
        child.first_base_file = base_file;
        if (order <= 0) {
            index_entry = paths_find_group_end(entries, index_entry, index_end, prefix_size, child.name, child.is_directory);
            child.index_entry_count = index_entry - child.first_index_entry;
        }
        if (order >= 0) {
            base_file = paths_find_group_end(base_files, base_file, base_end, prefix_size, child.name, child.is_directory);
            child.base_file_count = base_file - child.first_base_file;
        }
        if (!tracked_name_is_valid(child.name)) continue;
        bool is_filtered_out = filter_name.size > 0 && !string_equals(child.name, filter_name);
        if (is_filtered_out &&
            !(child.is_directory && walk->repository->is_case_insensitive && names_can_be_one(child.name, filter_name))) {
            continue;
        }
        TrackedChild *kept = git_list_append(is_filtered_out ? other_spellings : children, walk_scratch(walk));
        if (kept == nullptr) {
            walk->result = GitResult::TooLarge;
            return false;
        }
        *kept = child;
    }
    ASSERT(children->count <= UINT32_MAX);
    return true;
}

static bool walk_build_tracked_children(Walk *walk, WalkFrame *frame) {
    AliasSource source = {};
    source.first_index_entry = frame->first_index_entry;
    source.index_entry_count = frame->index_entry_count;
    source.first_base_file = frame->first_base_file;
    source.base_file_count = frame->base_file_count;
    source.prefix_size = frame->prefix.size;
    String filter_rest = {};
    String filter_name = filter_path_split(frame->filter_path, &filter_rest);
    GitList<TrackedChild> children = {};
    GitList<TrackedChild> other_spellings = {};
    if (!walk_build_children(walk, &source, filter_name, &children, &other_spellings)) return false;
    frame->tracked_children = children.items;
    frame->tracked_child_count = (uint32_t)children.count;
    frame->other_spellings = other_spellings.items;
    frame->other_spelling_count = (uint32_t)other_spellings.count;
    return true;
}

static bool disk_name_is_git_directory(const Walk *walk, String name) {
    String git_name = string_literal(".git");
    return walk->repository->is_case_insensitive ? string_equals_ignoring_ascii_case(name, git_name)
                                                 : string_equals(name, git_name);
}

enum struct DirectoryReadResult : uint8_t {
    Read,
    Absent,       // no directory is at the path
    HoldsGit,     // it holds a ".git" entry and is not the work tree: it is not looked into
    Unreadable,   // it could not be opened
    Failed,       // walk->result says why, or the listing broke off with an error
};

// Lists the directory of `frame` into disk_children, ascending by child_key_compare. On Read
// `*directory` is open, for lstat() of its entries, and the caller closes it.
static DirectoryReadResult walk_read_disk_children(Walk *walk, WalkFrame *frame, DIR **directory) {
    *directory = nullptr;
    int32_t descriptor = -1;
    do {
        system_call_count_add();
        descriptor =
            openat(walk->work_tree_descriptor, frame->disk_path[0] == 0 ? "." : frame->disk_path, DIRECTORY_OPEN_FLAGS);
    } while (descriptor < 0 && errno == EINTR);
    if (descriptor < 0) return error_is_missing_path(errno) ? DirectoryReadResult::Absent : DirectoryReadResult::Unreadable;
    DIR *opened = fdopendir(descriptor);
    if (opened == nullptr) {
        git_file_close(descriptor);
        return DirectoryReadResult::Failed;
    }

    Arena *scratch = walk_scratch(walk);
    GitList<DiskChild> children = {};
    DirectoryReadResult result = DirectoryReadResult::Read;
    while (result == DirectoryReadResult::Read) {
        if (walk_is_cancelled_after_work(walk)) result = DirectoryReadResult::Failed;
        errno = 0;
        struct dirent *entry = result == DirectoryReadResult::Read ? readdir(opened) : nullptr;
        if (entry == nullptr) {
            if (errno != 0) result = DirectoryReadResult::Failed;
            break;
        }
        String listed_name = {(const uint8_t *)entry->d_name, entry->d_namlen};
        if (string_equals(listed_name, string_literal(".")) || string_equals(listed_name, string_literal(".."))) continue;
        if (disk_name_is_git_directory(walk, listed_name)) {
            if (frame->prefix.size > 0) result = DirectoryReadResult::HoldsGit;
            continue;
        }
        DiskChild child = {};
        child.inode = (uint64_t)entry->d_ino;
        child.first_alias_source = INVALID_INDEX;
        child.kind = DiskKind::Other;
        if (entry->d_type == DT_REG) child.kind = DiskKind::File;
        if (entry->d_type == DT_LNK) child.kind = DiskKind::SymbolicLink;
        if (entry->d_type == DT_DIR) child.kind = DiskKind::Directory;
        if (entry->d_type == DT_UNKNOWN) {
            DiskStatus status;
            disk_status_read(dirfd(opened), entry->d_name, &status);
            if (status.kind == DiskKind::None) continue;
            child.kind = status.kind;
        }
        String disk_name = string_copy(listed_name, scratch);
        String name = {};
        bool is_held = disk_name.data != nullptr && git_path_precompose(walk->repository, disk_name, scratch, &name);
        if (is_held && child.kind == DiskKind::Directory) {
            // The '/' behind the name makes the name the key it is sorted by.
            uint8_t *key = arena_allocate(scratch, name.size + 1, 1);
            is_held = key != nullptr;
            if (is_held) {
                memcpy(key, name.data, name.size);
                key[name.size] = '/';
                name.data = key;
            }
        }
        DiskChild *kept = is_held ? git_list_append(&children, scratch) : nullptr;
        if (kept == nullptr || children.count == UINT32_MAX) {
            walk->result = GitResult::TooLarge;
            result = DirectoryReadResult::Failed;
            break;
        }
        child.name = name;
        child.disk_name = (const char *)disk_name.data;
        *kept = child;
    }

    uint64_t count = children.count;
    if (result == DirectoryReadResult::Read && count > 0) {
        String *keys = arena_allocate_array<String>(scratch, count);
        uint32_t *indices = arena_allocate_array<uint32_t>(scratch, count);
        uint32_t *temporary = arena_allocate_array<uint32_t>(scratch, count);
        DiskChild *sorted_children = arena_allocate_array<DiskChild>(scratch, count);
        if (keys == nullptr || indices == nullptr || temporary == nullptr || sorted_children == nullptr) {
            walk->result = GitResult::TooLarge;
            result = DirectoryReadResult::Failed;
        } else {
            for (uint32_t child_index = 0; child_index < count; child_index += 1) {
                const DiskChild *child = &children.items[child_index];
                keys[child_index] = {child->name.data, child->name.size + (child->kind == DiskKind::Directory ? 1 : 0)};
                indices[child_index] = child_index;
            }
            git_names_sort(keys, indices, temporary, count);
            for (uint32_t child_index = 0; child_index < count; child_index += 1) {
                sorted_children[child_index] = children.items[indices[child_index]];
            }
            frame->disk_children = sorted_children;
            frame->disk_child_count = (uint32_t)count;
        }
    }
    if (result != DirectoryReadResult::Read) {
        system_call_count_add();
        closedir(opened);
        return result;
    }
    *directory = opened;
    return result;
}

static uint32_t disk_children_find(const WalkFrame *frame, String name, bool is_directory) {
    uint32_t first_child = 0;
    uint32_t end_child = frame->disk_child_count;
    while (first_child < end_child) {
        uint32_t middle_child = first_child + (end_child - first_child) / 2;
        const DiskChild *child = &frame->disk_children[middle_child];
        int32_t order = child_key_compare(child->name, child->kind == DiskKind::Directory, name, is_directory);
        if (order == 0) return middle_child;
        if (order < 0) {
            first_child = middle_child + 1;
        } else {
            end_child = middle_child;
        }
    }
    return INVALID_INDEX;
}

static uint32_t git_mode_kind(uint32_t mode) {
    return mode & GIT_MODE_KIND_MASK;
}

// How the index wants a file-like child to be treated (rule 5).
enum struct TrackedState : uint8_t {
    Examined,
    Conflicted,
    Skipped,
    AssumedUnchanged,
};

static TrackedState walk_tracked_state(const Walk *walk, const WalkFrame *frame, const TrackedChild *child) {
    if (child->index_entry_count == 0) return TrackedState::Examined;
    const GitIndexEntry *entry = &walk->index.entries[child->first_index_entry];
    if (child->is_directory) {
        // A path that ends behind the name's '/' is a sparse directory entry, which stands for all below it.
        return entry->path.size == frame->prefix.size + child->name.size + 1 ? TrackedState::Skipped
                                                                             : TrackedState::Examined;
    }
    if (entry->stage != 0) return TrackedState::Conflicted;
    if (entry->is_skipped_in_work_tree) return TrackedState::Skipped;
    if (entry->is_assumed_unchanged) return TrackedState::AssumedUnchanged;
    return TrackedState::Examined;
}

static bool tracked_child_is_submodule(const Walk *walk, const TrackedChild *child) {
    for (uint32_t entry_offset = 0; entry_offset < child->index_entry_count; entry_offset += 1) {
        if (git_mode_kind(walk->index.entries[child->first_index_entry + entry_offset].mode) == GIT_MODE_SUBMODULE)
            return true;
    }
    return false;
}

// The directory entries ascending by inode: for finding the entry that lstat() of a tracked name
// reached under another spelling (rule 9).
struct InodeTable {
    uint64_t *inodes;
    uint32_t *disk_child_indices;
    uint32_t count;
    bool is_built;
};

static bool walk_build_inode_table(Walk *walk, const WalkFrame *frame, InodeTable *table) {
    Arena *scratch = walk_scratch(walk);
    uint64_t count = frame->disk_child_count;
    table->inodes = arena_allocate_array<uint64_t>(scratch, count);
    table->disk_child_indices = arena_allocate_array<uint32_t>(scratch, count);
    // sort_pairs_by_key takes 12 bytes of scratch per pair and does not cope with a full arena.
    bool has_room = table->inodes != nullptr && table->disk_child_indices != nullptr &&
                    (scratch->reserved_size - scratch->used_size) / 16 > count;
    if (!has_room) {
        walk->result = GitResult::TooLarge;
        return false;
    }
    for (uint32_t child_index = 0; child_index < count; child_index += 1) {
        table->inodes[child_index] = frame->disk_children[child_index].inode;
        table->disk_child_indices[child_index] = child_index;
    }
    table->count = (uint32_t)count;
    sort_pairs_by_key(table->inodes, table->disk_child_indices, table->count, scratch);
    table->is_built = true;
    return true;
}

static uint32_t inode_table_find_first(const InodeTable *table, uint64_t inode) {
    uint32_t first_pair = 0;
    uint32_t end_pair = table->count;
    while (first_pair < end_pair) {
        uint32_t middle_pair = first_pair + (end_pair - first_pair) / 2;
        if (table->inodes[middle_pair] < inode) {
            first_pair = middle_pair + 1;
        } else {
            end_pair = middle_pair;
        }
    }
    return first_pair;
}

// The unclaimed directory entry with this inode that can be the child `name`, or INVALID_INDEX: one
// whose name differs from `name` only in the case of ASCII letters, else the first that names_can_be_one allows.
static uint32_t inode_table_find(const InodeTable *table, const WalkFrame *frame, uint64_t inode, String name,
                                 bool is_directory) {
    uint32_t found_child_index = INVALID_INDEX;
    for (uint32_t pair = inode_table_find_first(table, inode); pair < table->count && table->inodes[pair] == inode;
         pair += 1) {
        const DiskChild *child = &frame->disk_children[table->disk_child_indices[pair]];
        if (child->is_claimed || (child->kind == DiskKind::Directory) != is_directory) continue;
        if (string_equals_ignoring_ascii_case(child->name, name)) return table->disk_child_indices[pair];
        if (found_child_index == INVALID_INDEX && names_can_be_one(child->name, name))
            found_child_index = table->disk_child_indices[pair];
    }
    return found_child_index;
}

// The directory with this inode, claimed or not, or INVALID_INDEX. A directory has one name.
static uint32_t inode_table_find_directory(const InodeTable *table, const WalkFrame *frame, uint64_t inode) {
    for (uint32_t pair = inode_table_find_first(table, inode); pair < table->count && table->inodes[pair] == inode;
         pair += 1) {
        if (frame->disk_children[table->disk_child_indices[pair]].kind == DiskKind::Directory)
            return table->disk_child_indices[pair];
    }
    return INVALID_INDEX;
}

// Notes that the paths of `child`, a directory in a spelling the walk does not list it under, lie
// below the directory entry `disk_child_index` of `frame`. False with the result set when the scratch is full.
static bool walk_add_alias_source(Walk *walk, WalkFrame *frame, uint32_t disk_child_index, const TrackedChild *child,
                                  uint64_t prefix_size) {
    AliasSource *source = git_list_append(&frame->child_alias_sources, walk_scratch(walk));
    if (source == nullptr || frame->child_alias_sources.count >= INVALID_INDEX) {
        walk->result = GitResult::TooLarge;
        return false;
    }
    DiskChild *disk_child = &frame->disk_children[disk_child_index];
    source->first_index_entry = child->first_index_entry;
    source->index_entry_count = child->index_entry_count;
    source->first_base_file = child->first_base_file;
    source->base_file_count = child->base_file_count;
    source->prefix_size = prefix_size + child->name.size + 1;
    source->next_alias_source = disk_child->first_alias_source;
    disk_child->first_alias_source = (uint32_t)(frame->child_alias_sources.count - 1);
    return true;
}

static bool index_entry_has_base_content(const GitIndexEntry *entry, const GitTreeFile *base_file) {
    return git_mode_kind(entry->mode) == git_mode_kind(base_file->mode) && git_object_id_equals(entry->id, base_file->id);
}

// Rule 11: what the file or symbolic link on disk is to git.
static DiskKind walk_tracked_disk_kind(const Walk *walk, const GitIndexEntry *entry, DiskKind disk_kind) {
    bool is_link_as_file = walk->repository->has_links_as_files && disk_kind == DiskKind::File && entry != nullptr &&
                           git_mode_kind(entry->mode) == GIT_MODE_SYMBOLIC_LINK;
    return is_link_as_file ? DiskKind::SymbolicLink : disk_kind;
}

// Rule 2.
static bool walk_index_entry_holds_file(const Walk *walk, const GitIndexEntry *entry, const DiskStatus *status) {
    uint32_t entry_kind = git_mode_kind(entry->mode);
    DiskKind disk_kind = walk_tracked_disk_kind(walk, entry, status->kind);
    bool is_same_kind = (disk_kind == DiskKind::File && entry_kind == git_mode_kind(GIT_MODE_FILE)) ||
                        (disk_kind == DiskKind::SymbolicLink && entry_kind == GIT_MODE_SYMBOLIC_LINK);
    if (!is_same_kind || entry->is_intent_to_add) return false;
    if ((uint32_t)status->size != entry->size) return false;
    // git marks an entry whose file changed within the time stamp of the index by storing size 0.
    if (entry->size == 0 && !git_object_id_equals(entry->id, walk->empty_blob_id)) return false;
    if ((uint32_t)status->modified_seconds != entry->modified_seconds) return false;
    if ((uint32_t)status->changed_seconds != entry->changed_seconds) return false;
    if (entry->modified_nanoseconds != 0 && status->modified_nanosecond_part != 0 &&
        entry->modified_nanoseconds != status->modified_nanosecond_part) {
        return false;
    }
    if (entry->changed_nanoseconds != 0 && status->changed_nanosecond_part != 0 &&
        entry->changed_nanoseconds != status->changed_nanosecond_part) {
        return false;
    }
    int64_t index_nanoseconds = walk->index.file_modified_nanoseconds;
    if (entry->modified_nanoseconds == 0 || status->modified_nanosecond_part == 0) {
        // Whole seconds were compared: git may have looked at the file earlier in the second of its
        // modification time, so only a file modified in a second before the index was written is
        // known not to have changed since.
        int64_t index_seconds = index_nanoseconds / 1000000000 - (index_nanoseconds % 1000000000 < 0 ? 1 : 0);
        return status->modified_seconds < index_seconds;
    }
    return status->modified_nanoseconds < index_nanoseconds;
}

static void tracked_child_list(TrackedChild *child, GitChangeKind change_kind) {
    child->is_listed = true;
    child->change_kind = change_kind;
}

// Decides whether and how a child that is not a directory is listed. `status` is what lstat() gave
// when `has_status`.
static void walk_examine_file(Walk *walk, const WalkFrame *frame, TrackedChild *child, int32_t directory_descriptor,
                              DiskStatus *status, bool has_status) {
    const GitIndexEntry *entry = child->index_entry_count > 0 ? &walk->index.entries[child->first_index_entry] : nullptr;
    const GitTreeFile *base_file = child->base_file_count > 0 ? &walk->request->base_files[child->first_base_file] : nullptr;
    TrackedState state = walk_tracked_state(walk, frame, child);
    if (state == TrackedState::Conflicted) return tracked_child_list(child, GitChangeKind::Conflicted);
    bool is_on_disk = child->disk_kind == DiskKind::File || child->disk_kind == DiskKind::SymbolicLink;
    if (state == TrackedState::Skipped && walk->repository->is_sparse_checkout && is_on_disk) state = TrackedState::Examined;
    if (state == TrackedState::Skipped || state == TrackedState::AssumedUnchanged) {
        if (base_file == nullptr) return tracked_child_list(child, GitChangeKind::Added);
        if (!index_entry_has_base_content(entry, base_file)) tracked_child_list(child, GitChangeKind::Modified);
        return;
    }

    if (child->disk_kind == DiskKind::None) {
        if (base_file != nullptr) tracked_child_list(child, GitChangeKind::Removed);
        return;
    }
    if (entry != nullptr && git_mode_kind(entry->mode) == GIT_MODE_SUBMODULE) {
        if (base_file == nullptr) return tracked_child_list(child, GitChangeKind::Added);
        if (child->disk_kind != DiskKind::Directory || !index_entry_has_base_content(entry, base_file)) {
            tracked_child_list(child, GitChangeKind::Modified);
        }
        return;
    }
    if (base_file == nullptr) {
        // A directory or a socket in the place of a file that the base does not hold is no file to add.
        if (child->disk_kind == DiskKind::File || child->disk_kind == DiskKind::SymbolicLink) {
            tracked_child_list(child, GitChangeKind::Added);
        }
        return;
    }
    if (child->disk_kind != DiskKind::File && child->disk_kind != DiskKind::SymbolicLink) {
        tracked_child_list(child, GitChangeKind::Modified);
        // lstat() that failed for another reason than a missing path says nothing about the path.
        child->is_unverified = !has_status && status->kind == DiskKind::Other;
        return;
    }

    if (!has_status && !disk_status_read(directory_descriptor, child->disk_name, status)) {
        tracked_child_list(child, status->kind == DiskKind::None ? GitChangeKind::Removed : GitChangeKind::Modified);
        child->is_unverified = status->kind != DiskKind::None;
        return;
    }
    uint32_t base_kind = git_mode_kind(base_file->mode);
    DiskKind disk_kind = walk_tracked_disk_kind(walk, entry, status->kind);
    bool is_same_kind = (disk_kind == DiskKind::File && base_kind == git_mode_kind(GIT_MODE_FILE)) ||
                        (disk_kind == DiskKind::SymbolicLink && base_kind == GIT_MODE_SYMBOLIC_LINK);
    if (!is_same_kind) return tracked_child_list(child, GitChangeKind::Modified);
    if (entry != nullptr && walk_index_entry_holds_file(walk, entry, status)) {
        if (!git_object_id_equals(entry->id, base_file->id)) tracked_child_list(child, GitChangeKind::Modified);
        return;
    }

    GitChangedFiles *changed_files = walk->changed_files;
    String path = entry != nullptr ? entry->path : base_file->path;
    GitHashedFile hashed = {};
    hashed.path_hash = hash_bytes(path.data, path.size);
    uint32_t hashed_file_index = hashed_files_find(changed_files, hashed.path_hash);
    if (hashed_file_index != INVALID_INDEX &&
        hashed_file_has_status(&changed_files->hashed_files.items[hashed_file_index], status)) {
        hashed = changed_files->hashed_files.items[hashed_file_index];
    } else {
        bool is_stable = false;
        HashOutcome outcome =
            status->kind == DiskKind::File
                ? walk_hash_file(walk, directory_descriptor, child->disk_name, &hashed, &is_stable)
                : walk_hash_symbolic_link(walk, directory_descriptor, child->disk_name, status, &hashed, &is_stable);
        if (outcome == HashOutcome::Cancelled) return;
        if (outcome == HashOutcome::Missing) return tracked_child_list(child, GitChangeKind::Removed);
        if (outcome == HashOutcome::Unverified) {
            child->is_unverified = true;
            return tracked_child_list(child, GitChangeKind::Modified);
        }
        if (is_stable) hashed_files_keep(changed_files, &hashed);
    }
    bool has_base_content = git_object_id_equals(hashed.id, base_file->id);
    if (!has_base_content && !git_object_id_is_zero(hashed.converted_id) &&
        git_object_id_equals(hashed.converted_id, base_file->id)) {
        // Content that is the index entry's is compared as the entry is when the file is not read,
        // so that the answer does not depend on who touched the file last.
        has_base_content = entry == nullptr || entry->is_intent_to_add || !git_object_id_equals(hashed.id, entry->id);
    }
    if (!has_base_content) tracked_child_list(child, GitChangeKind::Modified);
}

// Finds for every tracked child what the directory holds under its name and examines the files.
static void walk_examine_tracked_children(Walk *walk, WalkFrame *frame, int32_t directory_descriptor,
                                          InodeTable *inode_table) {
    uint32_t next_disk_child = 0;
    for (uint32_t child_index = 0; child_index < frame->tracked_child_count; child_index += 1) {
        TrackedChild *child = &frame->tracked_children[child_index];
        child->disk_child_index = INVALID_INDEX;
        int32_t order = -1;
        while (next_disk_child < frame->disk_child_count) {
            const DiskChild *disk_child = &frame->disk_children[next_disk_child];
            order = child_key_compare(disk_child->name, disk_child->kind == DiskKind::Directory, child->name,
                                      child->is_directory);
            if (order >= 0) break;
            next_disk_child += 1;
        }
        if (next_disk_child == frame->disk_child_count || order != 0) continue;
        DiskChild *disk_child = &frame->disk_children[next_disk_child];
        disk_child->is_claimed = true;
        child->disk_child_index = next_disk_child;
        child->disk_kind = disk_child->kind;
        child->disk_name = disk_child->disk_name;
    }

    // A path that rule 5 keeps from being examined is still looked for where the directory holds
    // entries that could be it under another spelling, so that its file is not taken for untracked.
    bool has_unclaimed_disk_child = false;
    for (uint32_t disk_child_index = 0; disk_child_index < frame->disk_child_count && !has_unclaimed_disk_child;
         disk_child_index += 1) {
        has_unclaimed_disk_child = !frame->disk_children[disk_child_index].is_claimed;
    }
    bool looks_for_every_child = has_unclaimed_disk_child && walk->repository->is_case_insensitive;

    String filter_rest = {};
    filter_path_split(frame->filter_path, &filter_rest);
    for (uint32_t child_index = 0; child_index < frame->tracked_child_count && walk->result == GitResult::Ok;
         child_index += 1) {
        if (walk_is_cancelled_after_work(walk)) return;
        TrackedChild *child = &frame->tracked_children[child_index];
        DiskStatus status = {};
        bool has_status = false;
        if (child->disk_child_index == INVALID_INDEX && directory_descriptor >= 0) {
            uint32_t other_child_index = disk_children_find(frame, child->name, !child->is_directory);
            if (other_child_index != INVALID_INDEX) {
                DiskChild *other_child = &frame->disk_children[other_child_index];
                child->disk_kind = other_child->kind;
                if (!child->is_directory && tracked_child_is_submodule(walk, child)) {
                    other_child->is_claimed = true;
                }
            } else if (looks_for_every_child || walk_tracked_state(walk, frame, child) == TrackedState::Examined) {
                child->disk_name = string_to_c_string(child->name, walk_scratch(walk));
                if (child->disk_name == nullptr) {
                    walk->result = GitResult::TooLarge;
                    return;
                }
                has_status = disk_status_read(directory_descriptor, child->disk_name, &status);
                child->disk_kind = status.kind;
                bool is_directory = status.kind == DiskKind::Directory;
                bool can_be_child = has_status && (is_directory == child->is_directory ||
                                                   (!child->is_directory && tracked_child_is_submodule(walk, child)));
                if (can_be_child && walk->repository->is_case_insensitive) {
                    if (!inode_table->is_built && !walk_build_inode_table(walk, frame, inode_table)) return;
                    uint32_t found_child_index =
                        inode_table_find(inode_table, frame, status.inode, child->name, is_directory);
                    if (found_child_index != INVALID_INDEX) {
                        DiskChild *found_child = &frame->disk_children[found_child_index];
                        found_child->is_claimed = true;
                        child->disk_child_index = found_child_index;
                        child->disk_name = found_child->disk_name;
                    } else if (child->is_directory) {
                        // Another spelling of the name has the directory entry already.
                        uint32_t owner_child_index = inode_table_find_directory(inode_table, frame, status.inode);
                        if (owner_child_index != INVALID_INDEX &&
                            !walk_add_alias_source(walk, frame, owner_child_index, child, frame->prefix.size)) {
                            return;
                        }
                    }
                }
            }
        }
        // A file that the path of the request leads through is not at or below its directory.
        if (!child->is_directory && filter_rest.size == 0) {
            walk_examine_file(walk, frame, child, directory_descriptor, &status, has_status);
        }
        if (!child->is_directory) walk_add_progress(walk, (uint64_t)child->index_entry_count + child->base_file_count);
    }
}

// Finds the directory entries that the alias sources of `frame` track: their files are claimed,
// and their directories take the paths below them as alias sources of their own.
static void walk_claim_alias_children(Walk *walk, WalkFrame *frame, int32_t directory_descriptor, InodeTable *inode_table) {
    for (uint32_t child_index = 0; child_index < frame->other_spelling_count; child_index += 1) {
        if (walk_is_cancelled_after_work(walk)) return;
        const TrackedChild *child = &frame->other_spellings[child_index];
        const char *name = string_to_c_string(child->name, walk_scratch(walk));
        if (name == nullptr || (!inode_table->is_built && !walk_build_inode_table(walk, frame, inode_table))) {
            walk->result = GitResult::TooLarge;
            return;
        }
        DiskStatus status = {};
        if (!disk_status_read(directory_descriptor, name, &status) || status.kind != DiskKind::Directory) continue;
        uint32_t disk_child_index = inode_table_find_directory(inode_table, frame, status.inode);
        if (disk_child_index != INVALID_INDEX &&
            !walk_add_alias_source(walk, frame, disk_child_index, child, frame->prefix.size)) {
            return;
        }
    }
    for (uint32_t source_index = 0; source_index < frame->alias_source_count; source_index += 1) {
        const AliasSource *source = &frame->alias_sources[source_index];
        GitList<TrackedChild> children = {};
        if (!walk_build_children(walk, source, String{}, &children, nullptr)) return;
        for (uint64_t child_index = 0; child_index < children.count; child_index += 1) {
            if (walk_is_cancelled_after_work(walk)) return;
            const TrackedChild *child = &children.items[child_index];
            bool is_submodule = !child->is_directory && tracked_child_is_submodule(walk, child);
            uint32_t disk_child_index = disk_children_find(frame, child->name, child->is_directory);
            if (disk_child_index == INVALID_INDEX && is_submodule)
                disk_child_index = disk_children_find(frame, child->name, true);
            if (disk_child_index == INVALID_INDEX) {
                const char *name = string_to_c_string(child->name, walk_scratch(walk));
                if (name == nullptr || (!inode_table->is_built && !walk_build_inode_table(walk, frame, inode_table))) {
                    walk->result = GitResult::TooLarge;
                    return;
                }
                DiskStatus status = {};
                if (!disk_status_read(directory_descriptor, name, &status)) continue;
                bool is_directory = status.kind == DiskKind::Directory;
                if (is_directory != child->is_directory && !is_submodule) continue;
                disk_child_index = child->is_directory
                                       ? inode_table_find_directory(inode_table, frame, status.inode)
                                       : inode_table_find(inode_table, frame, status.inode, child->name, is_directory);
                if (disk_child_index == INVALID_INDEX) continue;
            }
            if (!child->is_directory) {
                frame->disk_children[disk_child_index].is_claimed = true;
            } else if (!walk_add_alias_source(walk, frame, disk_child_index, child, source->prefix_size)) {
                return;
            }
        }
    }
}

// Gives the frame that was just pushed for the directory entry `disk_child` of `parent` the alias
// sources of that entry. False with the result set when the scratch is full.
static bool walk_take_alias_sources(Walk *walk, WalkFrame *frame, const WalkFrame *parent, const DiskChild *disk_child) {
    uint32_t count = 0;
    for (uint32_t source_index = disk_child->first_alias_source; source_index != INVALID_INDEX;
         source_index = parent->child_alias_sources.items[source_index].next_alias_source) {
        count += 1;
    }
    if (count == 0) return true;
    frame->alias_sources = arena_allocate_array<AliasSource>(walk_scratch(walk), count);
    if (frame->alias_sources == nullptr) {
        walk->result = GitResult::TooLarge;
        return false;
    }
    for (uint32_t source_index = disk_child->first_alias_source; source_index != INVALID_INDEX;
         source_index = parent->child_alias_sources.items[source_index].next_alias_source) {
        frame->alias_sources[frame->alias_source_count] = parent->child_alias_sources.items[source_index];
        frame->alias_source_count += 1;
    }
    return true;
}

static void walk_pop_frame(Walk *walk) {
    WalkFrame *frame = walk->frame;
    if (frame->has_entered_ignore) git_ignore_leave_directory(&walk->ignore);
    if (frame == walk->untracked_root) walk->untracked_root = nullptr;
    walk->frame = frame->parent;
    Arena *scratch = walk_scratch(walk);
    walk->scratch_peak_size = maximum(walk->scratch_peak_size, scratch->used_size);
    arena_rewind(scratch, frame->scratch_mark);
}

static void walk_collapse_untracked_directory(Walk *walk);

// Appends the item with the path `prefix` + `name`. A full list ends the walk. An untracked
// directory that holds too many files by now is put in the place of its files; frames below it
// are gone afterwards.
static void walk_append_item(Walk *walk, String prefix, String name, GitChangeKind kind, bool is_directory,
                             bool is_unverified, uint32_t base_file_index) {
    GitChangedFiles *changed_files = walk->changed_files;
    Arena *arena = &changed_files->arena;
    uint64_t path_size = prefix.size + name.size;
    // The items are copied behind the paths when the walk ends: their room is kept free.
    uint64_t needed_size = path_size + 1 + (walk->items.count + 2) * sizeof(GitChangedFile);
    uint8_t *path = nullptr;
    if (walk->items.count < GIT_CHANGED_FILE_LIMIT && needed_size <= arena->reserved_size - arena->used_size) {
        path = arena_allocate(arena, path_size + 1, 1);
    }
    if (path == nullptr) {
        changed_files->is_truncated = true;
        walk->is_finished = true;
        return;
    }
    if (prefix.size > 0) memcpy(path, prefix.data, prefix.size);
    if (name.size > 0) memcpy(path + prefix.size, name.data, name.size);
    GitChangedFile *item = array_append(&walk->items);
    ASSERT(item != nullptr);
    item->path = {path, path_size};
    item->kind = kind;
    item->is_directory = is_directory;
    item->is_unverified = is_unverified;
    item->base_file_index = base_file_index;
    if (walk->untracked_root != nullptr &&
        walk->items.count - walk->untracked_item_mark > GIT_UNTRACKED_DIRECTORY_FILE_LIMIT) {
        walk_collapse_untracked_directory(walk);
    }
}

static void walk_collapse_untracked_directory(Walk *walk) {
    WalkFrame *root = walk->untracked_root;
    WalkFrame *parent = root->parent;
    walk->items.count = walk->untracked_item_mark;
    arena_rewind(&walk->changed_files->arena, walk->untracked_arena_mark);
    walk->untracked_root = nullptr;
    walk_append_item(walk, root->prefix, String{}, GitChangeKind::Untracked, true, false, INVALID_INDEX);
    while (walk->frame != parent) walk_pop_frame(walk);
}

// A zero-filled frame on top of the stack, or nullptr with the result set.
static WalkFrame *walk_push_frame(Walk *walk, uint64_t scratch_mark) {
    WalkFrame *frame = arena_allocate_array<WalkFrame>(walk_scratch(walk), 1);
    if (frame == nullptr) {
        walk->result = GitResult::TooLarge;
        return nullptr;
    }
    frame->parent = walk->frame;
    frame->scratch_mark = scratch_mark;
    walk->frame = frame;
    return frame;
}

static const char *walk_join_disk_path(Walk *walk, const char *directory_path, const char *name) {
    String directory = string_from_c_string(directory_path);
    String joined = path_join(directory, string_from_c_string(name), walk_scratch(walk));
    if (joined.data == nullptr) walk->result = GitResult::TooLarge;
    return (const char *)joined.data;
}

static uint32_t tracked_children_find(const WalkFrame *frame, String name, bool is_directory) {
    uint32_t first_child = 0;
    uint32_t end_child = frame->tracked_child_count;
    while (first_child < end_child) {
        uint32_t middle_child = first_child + (end_child - first_child) / 2;
        const TrackedChild *child = &frame->tracked_children[middle_child];
        int32_t order = child_key_compare(child->name, child->is_directory, name, is_directory);
        if (order == 0) return middle_child;
        if (order < 0) {
            first_child = middle_child + 1;
        } else {
            end_child = middle_child;
        }
    }
    return INVALID_INDEX;
}

static void walk_enter_tracked_directory(Walk *walk, WalkFrame *parent, const TrackedChild *child, String filter_rest) {
    if (walk_tracked_state(walk, parent, child) == TrackedState::Skipped) return;
    uint32_t file_child_index = tracked_children_find(parent, child->name, false);
    bool is_submodule =
        file_child_index != INVALID_INDEX && tracked_child_is_submodule(walk, &parent->tracked_children[file_child_index]);
    String first_path = child->index_entry_count > 0 ? walk->index.entries[child->first_index_entry].path
                                                     : walk->request->base_files[child->first_base_file].path;
    WalkFrame *frame = walk_push_frame(walk, walk_scratch(walk)->used_size);
    if (frame == nullptr) return;
    frame->prefix = string_slice(first_path, 0, parent->prefix.size + child->name.size + 1);
    frame->filter_path = filter_rest;
    frame->first_index_entry = child->first_index_entry;
    frame->index_entry_count = child->index_entry_count;
    frame->first_base_file = child->first_base_file;
    frame->base_file_count = child->base_file_count;
    frame->is_absent = parent->is_absent || child->disk_kind != DiskKind::Directory || is_submodule;
    if (frame->is_absent) return;
    frame->disk_path = walk_join_disk_path(walk, parent->disk_path, child->disk_name);
    // A directory that lstat() reached under a name its parent does not list is listed, with all
    // that is untracked in it, under the name it has there.
    frame->is_tracked_only = parent->is_tracked_only || child->disk_child_index == INVALID_INDEX;
    if (frame->is_tracked_only) return;
    // git matches the ignore rules against the name it reads from the directory, which the index
    // may spell otherwise (decomposed, or in another case).
    String ignore_name = parent->disk_children[child->disk_child_index].name;
    frame->is_tracked_only = git_ignore_is_ignored(&walk->ignore, ignore_name, true);
    if (frame->is_tracked_only) return;
    git_ignore_enter_directory(&walk->ignore, ignore_name);
    frame->has_entered_ignore = true;
    walk_take_alias_sources(walk, frame, parent, &parent->disk_children[child->disk_child_index]);
}

static void walk_enter_untracked_directory(Walk *walk, WalkFrame *parent, const DiskChild *child, String filter_rest) {
    Arena *scratch = walk_scratch(walk);
    WalkFrame *frame = walk_push_frame(walk, scratch->used_size);
    if (frame == nullptr) return;
    uint8_t *prefix = arena_allocate(scratch, parent->prefix.size + child->name.size + 1, 1);
    frame->disk_path = walk_join_disk_path(walk, parent->disk_path, child->disk_name);
    if (prefix == nullptr || frame->disk_path == nullptr) {
        walk->result = GitResult::TooLarge;
        return;
    }
    if (parent->prefix.size > 0) memcpy(prefix, parent->prefix.data, parent->prefix.size);
    memcpy(prefix + parent->prefix.size, child->name.data, child->name.size);
    prefix[parent->prefix.size + child->name.size] = '/';
    frame->prefix = {prefix, parent->prefix.size + child->name.size + 1};
    frame->filter_path = filter_rest;
    git_ignore_enter_directory(&walk->ignore, child->name);
    frame->has_entered_ignore = true;
    if (!walk_take_alias_sources(walk, frame, parent, child)) return;
    // A directory that only another spelling of its name leads to is still a tracked one.
    frame->is_untracked = frame->alias_source_count == 0;
    if (frame->is_untracked && walk->untracked_root == nullptr && filter_rest.size == 0) {
        walk->untracked_root = frame;
        walk->untracked_item_mark = walk->items.count;
        walk->untracked_arena_mark = walk->changed_files->arena.used_size;
    }
}

static void walk_prepare_frame(Walk *walk, WalkFrame *frame) {
    frame->is_prepared = true;
    if (walk_is_cancelled(walk)) return;
    if (frame->index_entry_count + (uint64_t)frame->base_file_count > 0 && !walk_build_tracked_children(walk, frame)) return;
    DIR *directory = nullptr;
    if (!frame->is_absent) {
        DirectoryReadResult read_result = walk_read_disk_children(walk, frame, &directory);
        if (read_result == DirectoryReadResult::Failed || read_result == DirectoryReadResult::Unreadable) {
            // An untracked directory that cannot be opened holds nothing that could be listed. A
            // listing that broke off is no listing: what it lacks would be taken for removed.
            bool is_left_out = read_result == DirectoryReadResult::Unreadable && frame->is_untracked;
            if (walk->result == GitResult::Ok && !is_left_out) walk->result = GitResult::SystemError;
            frame->tracked_child_count = 0;
            return;
        }
        if (read_result == DirectoryReadResult::Absent) {
            if (frame->parent == nullptr) walk->result = GitResult::SystemError;
            frame->is_absent = true;
        }
        if (read_result == DirectoryReadResult::HoldsGit) {
            frame->tracked_child_count = 0;
            if (frame->is_untracked && frame->filter_path.size == 0) {
                walk_append_item(walk, frame->prefix, String{}, GitChangeKind::Untracked, true, false, INVALID_INDEX);
            }
            return;
        }
    }
    InodeTable inode_table = {};
    walk_examine_tracked_children(walk, frame, directory != nullptr ? dirfd(directory) : -1, &inode_table);
    if (directory != nullptr && walk->result == GitResult::Ok) {
        walk_claim_alias_children(walk, frame, dirfd(directory), &inode_table);
    }
    if (directory != nullptr) {
        system_call_count_add();
        closedir(directory);
    }
}

// Handles the next child of a prepared frame, in the order of child_key_compare, or leaves the frame.
static void walk_step_frame(Walk *walk, WalkFrame *frame) {
    while (frame->next_disk_child < frame->disk_child_count && frame->disk_children[frame->next_disk_child].is_claimed) {
        frame->next_disk_child += 1;
    }
    bool has_tracked_child = frame->next_tracked_child < frame->tracked_child_count;
    bool has_disk_child = frame->next_disk_child < frame->disk_child_count;
    if (!has_tracked_child && !has_disk_child) return walk_pop_frame(walk);
    if (walk_is_cancelled_after_work(walk)) return;
    String filter_rest = {};
    String filter_name = filter_path_split(frame->filter_path, &filter_rest);
    const TrackedChild *tracked_child = has_tracked_child ? &frame->tracked_children[frame->next_tracked_child] : nullptr;
    const DiskChild *disk_child = has_disk_child ? &frame->disk_children[frame->next_disk_child] : nullptr;
    bool takes_tracked_child = has_tracked_child;
    if (has_tracked_child && has_disk_child) {
        takes_tracked_child = child_key_compare(tracked_child->name, tracked_child->is_directory, disk_child->name,
                                                disk_child->kind == DiskKind::Directory) <= 0;
    }
    if (takes_tracked_child) {
        frame->next_tracked_child += 1;
        if (tracked_child->is_directory) return walk_enter_tracked_directory(walk, frame, tracked_child, filter_rest);
        if (!tracked_child->is_listed) return;
        bool has_index_entry = tracked_child->index_entry_count > 0;
        bool has_base_file = tracked_child->base_file_count > 0;
        String path = has_index_entry ? walk->index.entries[tracked_child->first_index_entry].path
                                      : walk->request->base_files[tracked_child->first_base_file].path;
        return walk_append_item(walk, path, String{}, tracked_child->change_kind, false, tracked_child->is_unverified,
                                has_base_file ? tracked_child->first_base_file : INVALID_INDEX);
    }
    frame->next_disk_child += 1;
    if (!frame->has_entered_ignore) {
        frame->next_disk_child = frame->disk_child_count;
        return;
    }
    bool is_directory = disk_child->kind == DiskKind::Directory;
    if (frame->filter_path.size > 0 && !string_equals(disk_child->name, filter_name)) return;
    if (disk_child->kind == DiskKind::Other || (!is_directory && filter_rest.size > 0)) return;
    // Two entries whose names git spells alike are one path, and it is listed once.
    const DiskChild *previous_child = frame->next_disk_child > 1 ? disk_child - 1 : nullptr;
    if (previous_child != nullptr && child_key_compare(previous_child->name, previous_child->kind == DiskKind::Directory,
                                                       disk_child->name, is_directory) == 0) {
        return;
    }
    if (git_ignore_is_ignored(&walk->ignore, disk_child->name, is_directory)) return;
    if (is_directory) return walk_enter_untracked_directory(walk, frame, disk_child, filter_rest);
    walk_append_item(walk, frame->prefix, disk_child->name, GitChangeKind::Untracked, false, false, INVALID_INDEX);
}

static bool directory_path_is_valid(String path) {
    for (uint64_t offset = 0; offset < path.size;) {
        uint64_t end_offset = string_find_byte(path, '/', offset);
        if (end_offset == INVALID_OFFSET) end_offset = path.size;
        String name = string_slice(path, offset, end_offset);
        if (name.size == 0 || string_find_byte(name, 0, 0) != INVALID_OFFSET) return false;
        if (string_equals(name, string_literal(".")) || string_equals(name, string_literal(".."))) return false;
        if (end_offset + 1 == path.size) return false;
        offset = end_offset + 1;
    }
    return true;
}

static bool repository_has_index_lock(const GitRepository *repository) {
    GitPathBuffer path;
    git_path_buffer_set(&path, repository->git_directory_path);
    git_path_buffer_append(&path, string_literal("/index.lock"));
    if (path.is_invalid) return false;
    struct stat system_status;
    system_call_count_add();
    return lstat((const char *)path.bytes, &system_status) == 0;
}

// Device and inode of the directory at `path`; false when there is none.
static bool directory_identity_read(const char *path, uint64_t *device, uint64_t *inode) {
    struct stat system_status;
    system_call_count_add();
    if (lstat(path, &system_status) != 0 || !S_ISDIR(system_status.st_mode)) return false;
    *device = (uint64_t)system_status.st_dev;
    *inode = (uint64_t)system_status.st_ino;
    return true;
}

static void walk_run(Walk *walk) {
    GitRepository *repository = walk->repository;
    walk->work_tree_descriptor = -1;
    Arena *scratch = walk_scratch(walk);
    walk->hash_buffer = arena_allocate(scratch, HASH_BUFFER_SIZE, 1);
    walk->converted_buffer = arena_allocate(scratch, HASH_BUFFER_SIZE + 1, 1);
    const char *work_tree_path = string_to_c_string(repository->work_tree_path, scratch);
    if (walk->hash_buffer == nullptr || walk->converted_buffer == nullptr || work_tree_path == nullptr) {
        walk->result = GitResult::TooLarge;
        return;
    }
    do {
        system_call_count_add();
        walk->work_tree_descriptor = open(work_tree_path, FILE_OPEN_FLAGS | O_DIRECTORY);
    } while (walk->work_tree_descriptor < 0 && errno == EINTR);
    struct stat system_status;
    if (walk->work_tree_descriptor >= 0) system_call_count_add();
    if (walk->work_tree_descriptor < 0 || fstat(walk->work_tree_descriptor, &system_status) != 0) {
        walk->result = GitResult::SystemError;
        return;
    }
    uint64_t device = (uint64_t)system_status.st_dev;
    uint64_t inode = (uint64_t)system_status.st_ino;

    uint64_t total_count = (uint64_t)walk->index.entry_count + walk->request->base_file_count;
    job_control_set_total_size(walk->control, total_count);
    WalkFrame *root = walk_push_frame(walk, scratch->used_size);
    if (root == nullptr) return;
    root->disk_path = "";
    root->filter_path = walk->request->directory_path;
    root->index_entry_count = walk->index.entry_count;
    root->base_file_count = walk->request->base_file_count;
    git_ignore_enter_directory(&walk->ignore, String{});
    root->has_entered_ignore = true;
    while (walk->frame != nullptr && walk->result == GitResult::Ok && !walk->is_finished) {
        if (walk->frame->is_prepared) {
            walk_step_frame(walk, walk->frame);
        } else {
            walk_prepare_frame(walk, walk->frame);
        }
    }
    while (walk->frame != nullptr) walk_pop_frame(walk);
    // Paths below directories that were not entered are done with them.
    if (walk->result == GitResult::Ok) walk_add_progress(walk, total_count - walk->progress_count);

    // The walk stayed in the directory it began in; when that is no longer the one at the path of
    // the work tree, the index and the ignore rules that were read belong to another.
    uint64_t device_after = 0;
    uint64_t inode_after = 0;
    if (walk->result == GitResult::Ok && (!directory_identity_read(work_tree_path, &device_after, &inode_after) ||
                                          device_after != device || inode_after != inode)) {
        walk->result = GitResult::SystemError;
    }
}

GitResult git_changed_files_list(GitRepository *repository, const GitChangedFilesRequest *request,
                                 GitChangedFiles *changed_files, JobControl *control) {
    if (changed_files->arena.memory == nullptr) {
        changed_files->arena = arena_create(GIT_CHANGED_FILES_ARENA_SIZE);
        changed_files->hashed_files = array_create<GitHashedFile>(GIT_HASHED_FILE_LIMIT);
        changed_files->hashed_file_index = hash_index_create(GIT_HASHED_FILE_LIMIT);
    }
    arena_rewind(&changed_files->arena, 0);
    changed_files->items = nullptr;
    changed_files->count = 0;
    changed_files->is_truncated = false;
    changed_files->has_seen_index_lock = false;
    changed_files->index_fingerprint = 0;
    changed_files->hashed_size = 0;
    if (changed_files->hashed_files.count == changed_files->hashed_files.capacity) {
        array_clear(&changed_files->hashed_files);
        hash_index_clear(&changed_files->hashed_file_index);
    }
    if (!directory_path_is_valid(request->directory_path)) return GitResult::NotFound;
    if (job_control_is_cancel_requested(control)) return GitResult::Cancelled;

    Walk walk = {};
    walk.repository = repository;
    walk.request = request;
    walk.changed_files = changed_files;
    walk.control = control;
    bool has_index_lock = repository_has_index_lock(repository);
    GitPathBuffer index_path;
    git_path_buffer_set(&index_path, repository->git_directory_path);
    git_path_buffer_append(&index_path, string_literal("/index"));
    GitResult index_result =
        index_path.is_invalid ? GitResult::NotFound
                              : git_index_read(&walk.index, git_path_buffer_string(&index_path), repository->object_id_size);
    // A repository without an index tracks nothing yet.
    if (index_result != GitResult::Ok && index_result != GitResult::NotFound) return index_result;

    BlobHash empty_blob_hash;
    blob_hash_start(&empty_blob_hash, repository->object_id_size, 0);
    walk.empty_blob_id = blob_hash_finish(&empty_blob_hash);
    git_ignore_create(&walk.ignore, repository->work_tree_path, repository->info_exclude_path,
                      repository->global_excludes_path, repository->is_case_insensitive);
    walk.items = array_create<GitChangedFile>(GIT_CHANGED_FILE_LIMIT);
    Arena *scratch = &repository->scratch;
    uint64_t scratch_mark = scratch->used_size;
    walk_run(&walk);
    git_file_close(walk.work_tree_descriptor);
    walk.scratch_peak_size = maximum(walk.scratch_peak_size, scratch->used_size);
    arena_rewind(scratch, scratch_mark);
    if (walk.scratch_peak_size > SCRATCH_RELEASE_SIZE) arena_release_unused(scratch);

    if (walk.result == GitResult::Ok) {
        GitChangedFile *items = arena_allocate_array<GitChangedFile>(&changed_files->arena, walk.items.count);
        ASSERT(items != nullptr);
        if (walk.items.count > 0)
            memcpy((void *)items, (const void *)walk.items.items, walk.items.count * sizeof(GitChangedFile));
        changed_files->items = items;
        changed_files->count = (uint32_t)walk.items.count;
        changed_files->index_fingerprint = walk.index.file_fingerprint;
        changed_files->has_seen_index_lock = has_index_lock || repository_has_index_lock(repository);
    } else {
        arena_rewind(&changed_files->arena, 0);
        changed_files->is_truncated = false;
    }
    array_destroy(&walk.items);
    git_ignore_destroy(&walk.ignore);
    git_index_destroy(&walk.index);
    return walk.result;
}

void git_changed_files_destroy(GitChangedFiles *changed_files) {
    if (changed_files->arena.memory != nullptr) {
        arena_destroy(&changed_files->arena);
        array_destroy(&changed_files->hashed_files);
        hash_index_destroy(&changed_files->hashed_file_index);
    }
    *changed_files = {};
}
