#include "file_test_helpers.h"

#include <sys/acl.h>
#include <sys/attr.h>
#include <sys/time.h>
#include <sys/xattr.h>
#include <xattr_flags.h>

constexpr uint64_t TEST_ARENA_SIZE = 512ull << 20;
constexpr uint64_t NO_SIZE_LIMIT = UINT64_MAX;
static const char TEMPORARY_NAME_PREFIX[] = ".cx-save-";

static uint32_t temporary_file_count(TestFiles *files, String directory) {
    String name;
    return test_directory_find(files, directory, TEMPORARY_NAME_PREFIX, &name);
}

// The number of entries of a directory on a volume that may keep the extended attributes of a
// file in a second file "._<name>" beside it, as a volume without `has_metadata` does. Those
// files are not counted: the system makes, renames and removes them with the file they belong to.
static uint32_t volume_entry_count(String path, bool has_metadata) {
    if (has_metadata) return test_directory_entry_count(path);
    DIR *directory = opendir(test_c_string(path));
    if (directory == nullptr) return UINT32_MAX;
    uint32_t count = 0;
    for (struct dirent *entry = readdir(directory); entry != nullptr; entry = readdir(directory)) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        if (strncmp(entry->d_name, "._", 2) != 0) count += 1;
    }
    closedir(directory);
    return count;
}

// Saves `bytes` as UTF-8 the way an unedited document is saved.
static FileResult save_bytes(String path, String bytes, FileIdentity expected_identity, FileSaveOutcome *outcome) {
    Piece piece;
    DocumentSnapshot snapshot = test_snapshot_of_bytes(bytes, &piece);
    FileSaveRequest request = test_save_request(path, &snapshot, expected_identity);
    return file_save(&request, outcome, nullptr);
}

static uint32_t process_file_mode_mask() {
    mode_t mask = umask(0);
    umask(mask);
    return mask;
}

static bool outcome_is_empty(const FileSaveOutcome *outcome) {
    return !outcome->identity.is_present && outcome->identity.inode == 0 && outcome->identity.size == 0 &&
           !outcome->has_changed_owner && !outcome->has_unread_extended_attributes;
}

static void test_save_new_file() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    String path = test_path(&files, "new.txt");
    String text = string_literal("first line\nsecond line\n");
    FileSaveOutcome outcome = {};

    CHECK(save_bytes(path, text, {}, &outcome) == FileResult::Ok);
    CHECK(test_file_equals(path, text));
    FileIdentity identity = test_identity(path);
    CHECK(test_identity_is_exactly(&outcome.identity, &identity) && !outcome.has_changed_owner);
    CHECK((identity.mode & 07777) == (0666 & ~process_file_mode_mask()));
    CHECK(test_directory_entry_count(files.directory) == 1);

    // The identity that a save returns is the one the next save expects.
    String longer_text = string_literal("first line\nsecond line\nthird line\n");
    FileSaveOutcome second_outcome = {};
    CHECK(save_bytes(path, longer_text, outcome.identity, &second_outcome) == FileResult::Ok);
    CHECK(test_file_equals(path, longer_text));
    identity = test_identity(path);
    CHECK(test_identity_is_exactly(&second_outcome.identity, &identity));
    CHECK(second_outcome.identity.inode != outcome.identity.inode);

    // Nothing at all, with and without a byte order mark.
    String empty_path = test_path(&files, "empty.txt");
    CHECK(save_bytes(empty_path, {}, {}, &outcome) == FileResult::Ok);
    CHECK(test_file_equals(empty_path, {}) && outcome.identity.size == 0 && outcome.identity.is_present);
    DocumentSnapshot empty_snapshot = {};
    FileSaveRequest request = test_save_request(test_path(&files, "mark.txt"), &empty_snapshot, {});
    request.has_byte_order_mark = true;
    CHECK(file_save(&request, &outcome, nullptr) == FileResult::Ok);
    CHECK(test_file_equals(request.path, string_literal("\xEF\xBB\xBF")));
    request.path = test_path(&files, "mark16.txt");
    request.encoding = FileEncoding::Utf16BigEndian;
    CHECK(file_save(&request, &outcome, nullptr) == FileResult::Ok);
    CHECK(test_file_equals(request.path, string_literal("\xFE\xFF")));

    // A path relative to the working directory.
    char working_directory[PATH_MAX];
    CHECK(getcwd(working_directory, sizeof(working_directory)) != nullptr);
    CHECK(chdir(test_c_string(files.directory)) == 0);
    CHECK(save_bytes(string_literal("relative.txt"), text, {}, &outcome) == FileResult::Ok);
    CHECK(save_bytes(string_literal("./relative2.txt"), text, {}, &outcome) == FileResult::Ok);
    CHECK(chdir(working_directory) == 0);
    CHECK(test_file_equals(test_path(&files, "relative.txt"), text) &&
          test_file_equals(test_path(&files, "relative2.txt"), text));

    uint32_t entry_count = test_directory_entry_count(files.directory);
    outcome.has_changed_owner = true;
    CHECK(save_bytes(test_path(&files, "missing/new.txt"), text, {}, &outcome) == FileResult::NotFound);
    CHECK(outcome_is_empty(&outcome));
    CHECK(save_bytes(files.directory, text, {}, &outcome) == FileResult::IsDirectory);
    CHECK(save_bytes(path_join(files.directory, string_literal(""), &files.arena), text, {}, &outcome) ==
          FileResult::IsDirectory);
    CHECK(save_bytes(test_path(&files, "."), text, {}, &outcome) == FileResult::IsDirectory);
    CHECK(save_bytes(test_path(&files, ".."), text, {}, &outcome) == FileResult::IsDirectory);
    CHECK(save_bytes({}, text, {}, &outcome) != FileResult::Ok);
    CHECK(save_bytes(string_literal("a\0b"), text, {}, &outcome) != FileResult::Ok);
    char long_name[NAME_MAX + 2];
    memset(long_name, 'n', NAME_MAX + 1);
    long_name[NAME_MAX + 1] = 0;
    CHECK(save_bytes(test_path(&files, long_name), text, {}, &outcome) != FileResult::Ok);
    CHECK(test_directory_entry_count(files.directory) == entry_count);

    // A pipe, a device and a directory are not files to save to, and nobody waits for a reader.
    String pipe_path = test_path(&files, "pipe");
    CHECK(mkfifo(test_c_string(pipe_path), 0644) == 0);
    FileSaveRequest pipe_request = test_save_request(pipe_path, &empty_snapshot, {});
    pipe_request.should_overwrite_changed_file = true;
    pipe_request.should_rewrite_in_place = true;
    // No reader ever comes, so that the call returns at all is the evidence; the time only
    // catches a wait that gives up.
    uint64_t start = time_now_nanoseconds();
    CHECK(file_save(&pipe_request, &outcome, nullptr) == FileResult::NotRegularFile);
    CHECK(test_seconds_since(start) < TEST_PATIENCE_SECONDS);
    // The one path outside the directory of the test that a save is asked for. Without the rights
    // of root nothing can be created beside the device or put in its place, and bytes written
    // to it are gone, so a save that went wrong would change nothing; with them it is not tried.
    if (geteuid() != 0) {
        pipe_request.path = string_literal("/dev/null");
        CHECK(file_save(&pipe_request, &outcome, nullptr) == FileResult::NotRegularFile);
    }
    String sub_directory = test_path(&files, "sub");
    CHECK(mkdir(test_c_string(sub_directory), 0755) == 0);
    pipe_request.path = sub_directory;
    CHECK(file_save(&pipe_request, &outcome, nullptr) == FileResult::IsDirectory);
    CHECK(outcome_is_empty(&outcome));

    if (geteuid() != 0) {
        // Where no file may be created, there is nothing an in-place rewrite could rewrite.
        CHECK(chmod(test_c_string(sub_directory), 0555) == 0);
        FileSaveRequest denied_request =
            test_save_request(path_join(sub_directory, string_literal("new.txt"), &files.arena), &empty_snapshot, {});
        CHECK(file_save(&denied_request, &outcome, nullptr) == FileResult::AccessDenied);
        denied_request.should_rewrite_in_place = true;
        denied_request.should_replace_read_only_file = true;
        CHECK(file_save(&denied_request, &outcome, nullptr) == FileResult::AccessDenied);
        CHECK(test_directory_entry_count(sub_directory) == 0);
        CHECK(chmod(test_c_string(sub_directory), 0755) == 0);
    }

    // No save here needed the user directories.
    CHECK(test_directory_entry_count(files.user_directory) == 0);
    test_files_end(&files);
}

// The access control list of a file as text; empty when it has none.
static String access_control_list_text(TestFiles *files, String path) {
    acl_t list = acl_get_file(test_c_string(path), ACL_TYPE_EXTENDED);
    if (list == nullptr) return {};
    ssize_t text_size = 0;
    char *text = acl_to_text(list, &text_size);
    String copy = text == nullptr ? String{} : string_copy(string_from_c_string(text), &files->arena);
    if (text != nullptr) acl_free(text);
    acl_free(list);
    return copy;
}

// The value of an extended attribute; data is null when the file does not have it.
static String attribute_value(TestFiles *files, String path, const char *name) {
    ssize_t size = getxattr(test_c_string(path), name, nullptr, 0, 0, 0);
    if (size < 0) return {};
    uint8_t *value = arena_allocate(&files->arena, (uint64_t)size + 1, 1);
    ssize_t read_size = getxattr(test_c_string(path), name, value, (uint64_t)size, 0, 0);
    if (read_size != size) return {};
    return {value, (uint64_t)size};
}

static bool creation_time_set(String path, struct timespec creation_time) {
    struct attrlist attributes = {};
    attributes.bitmapcount = ATTR_BIT_MAP_COUNT;
    attributes.commonattr = ATTR_CMN_CRTIME;
    return setattrlist(test_c_string(path), &attributes, &creation_time, sizeof(creation_time), 0) == 0;
}

static void test_save_keeps_metadata() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    String path = test_path(&files, "script.sh");
    String old_text = string_literal("#!/bin/sh\necho old\n");
    String new_text = string_literal("#!/bin/sh\necho new and longer\n");
    CHECK(test_file_write(path, old_text));

    // Everything the old file has that the new one would not get by itself.
    CHECK(chmod(test_c_string(path), 04751) == 0);
    gid_t groups[NGROUPS_MAX];
    int32_t group_count = getgroups(NGROUPS_MAX, groups);
    struct stat old_status;
    CHECK(stat(test_c_string(path), &old_status) == 0);
    for (int32_t index = 0; index < group_count; index += 1) {
        if (groups[index] == old_status.st_gid) continue;
        if (chown(test_c_string(path), (uid_t)-1, groups[index]) == 0) break;
    }
    // Changing the group takes the bit that lends the identity of the owner away again.
    CHECK(chmod(test_c_string(path), 04751) == 0);
    CHECK(chflags(test_c_string(path), UF_HIDDEN | UF_NODUMP) == 0);
    test_command_run_with_path(&files, "/bin/chmod +a 'everyone allow read,execute'", path);
    test_command_run_with_path(&files, "/bin/chmod +a 'everyone deny writeextattr'", path);
    const char *attribute_names[] = {"user.comment",
                                     "com.apple.metadata:kMDItemWhereFroms",
                                     "com.apple.quarantine",
                                     "com.apple.FinderInfo",
                                     "com.apple.TextEncoding",
                                     "cx.never#N",
                                     "cx.content#C",
                                     "cx.large",
                                     "cx.empty",
                                     "cx.backup#B",
                                     "com.apple.ResourceFork"};
    constexpr uint32_t ATTRIBUTE_COUNT = sizeof(attribute_names) / sizeof(attribute_names[0]);
    uint64_t seed = 0xA77B;
    String attribute_values[ATTRIBUTE_COUNT];
    test_command_run_with_path(&files, "/bin/chmod -a 'everyone deny writeextattr'", path);
    for (uint32_t index = 0; index < ATTRIBUTE_COUNT; index += 1) {
        uint64_t size = 20 + index;
        if (strcmp(attribute_names[index], "com.apple.FinderInfo") == 0) size = 32;
        if (strcmp(attribute_names[index], "cx.large") == 0) size = 300000;
        if (strcmp(attribute_names[index], "cx.empty") == 0) size = 0;
        attribute_values[index] = test_random_bytes(&files.arena, size, &seed);
        if (strcmp(attribute_names[index], "com.apple.quarantine") == 0) {
            attribute_values[index] = string_literal("0081;5f000000;cx-test;");
        }
        CHECK(setxattr(test_c_string(path), attribute_names[index], attribute_values[index].data,
                       attribute_values[index].size, 0, 0) == 0);
    }
    // Writing the resource fork took the bit that lends the identity of the owner away once more.
    CHECK(chmod(test_c_string(path), 04751) == 0);
    struct timeval old_times[2] = {{1420070400, 0}, {1420070400, 250000}};
    CHECK(utimes(test_c_string(path), old_times) == 0);
    struct timespec creation_time = {1262304000, 123456000};
    CHECK(creation_time_set(path, creation_time));

    CHECK(stat(test_c_string(path), &old_status) == 0);
    CHECK((old_status.st_mode & 07777) == 04751 &&
          (old_status.st_flags & (UF_HIDDEN | UF_NODUMP)) == (UF_HIDDEN | UF_NODUMP));
    CHECK(old_status.st_birthtimespec.tv_sec == creation_time.tv_sec &&
          old_status.st_birthtimespec.tv_nsec == creation_time.tv_nsec);
    CHECK(old_status.st_mtimespec.tv_sec == 1420070400);
    String old_list = access_control_list_text(&files, path);
    CHECK(old_list.size > 0);

    struct timeval now;
    gettimeofday(&now, nullptr);
    FileSaveOutcome outcome = {};
    CHECK(save_bytes(path, new_text, test_identity(path), &outcome) == FileResult::Ok);
    CHECK(test_file_equals(path, new_text));
    CHECK(test_directory_entry_count(files.directory) == 1);

    struct stat new_status;
    CHECK(stat(test_c_string(path), &new_status) == 0);
    FileIdentity identity = test_identity(path);
    CHECK(test_identity_is_exactly(&outcome.identity, &identity) && !outcome.has_changed_owner);
    CHECK(new_status.st_ino != old_status.st_ino && new_status.st_nlink == 1);
    CHECK(new_status.st_uid == old_status.st_uid && new_status.st_gid == old_status.st_gid);
    CHECK((new_status.st_mode & 07777) == 04751);
    CHECK(new_status.st_flags == old_status.st_flags);
    CHECK(new_status.st_birthtimespec.tv_sec == creation_time.tv_sec &&
          new_status.st_birthtimespec.tv_nsec == creation_time.tv_nsec);
    // The modification time is that of the save and never the old one.
    CHECK(new_status.st_mtimespec.tv_sec >= now.tv_sec - 2 && new_status.st_mtimespec.tv_sec <= now.tv_sec + 60);
    CHECK(string_equals(access_control_list_text(&files, path), old_list));
    for (uint32_t index = 0; index < ATTRIBUTE_COUNT; index += 1) {
        // What the system hands on to a copy stays as well as what it hands on to a new version:
        // what it ties to the content (the resource fork, the Finder's information) is the user's.
        bool is_kept =
            strcmp(attribute_names[index], "cx.never#N") != 0 && strcmp(attribute_names[index], "cx.backup#B") != 0;
        String value = attribute_value(&files, path, attribute_names[index]);
        uint64_t failure_count_before = test_failure_count;
        CHECK((value.data != nullptr) == is_kept);
        if (is_kept) CHECK(string_equals(value, attribute_values[index]));
        if (test_failure_count != failure_count_before) fprintf(stderr, "  attribute %s\n", attribute_names[index]);
    }
    CHECK(attribute_value(&files, path, "user.comment").data != nullptr);
    CHECK(attribute_value(&files, path, "cx.large").size == 300000);
    CHECK(attribute_value(&files, path, "com.apple.FinderInfo").size == 32);
    CHECK(attribute_value(&files, path, "com.apple.ResourceFork").size == 30);
    CHECK(attribute_value(&files, path, "cx.never#N").data == nullptr);

    // An attribute at the limit is carried over, one byte more is not.
    String limit_path = test_path(&files, "limit.txt");
    CHECK(test_file_write(limit_path, old_text));
    uint8_t *large_value = memory_reserve(FILE_EXTENDED_ATTRIBUTE_SIZE_LIMIT + 1);
    memset(large_value, 'v', FILE_EXTENDED_ATTRIBUTE_SIZE_LIMIT + 1);
    bool has_limit_attributes =
        setxattr(test_c_string(limit_path), "cx.at-limit", large_value, FILE_EXTENDED_ATTRIBUTE_SIZE_LIMIT, 0, 0) == 0 &&
        setxattr(test_c_string(limit_path), "cx.over-limit", large_value, FILE_EXTENDED_ATTRIBUTE_SIZE_LIMIT + 1, 0, 0) == 0;
    if (has_limit_attributes) {
        CHECK(save_bytes(limit_path, new_text, test_identity(limit_path), &outcome) == FileResult::Ok);
        CHECK(test_file_equals(limit_path, new_text));
        CHECK(getxattr(test_c_string(limit_path), "cx.at-limit", nullptr, 0, 0, 0) ==
              (ssize_t)FILE_EXTENDED_ATTRIBUTE_SIZE_LIMIT);
        CHECK(getxattr(test_c_string(limit_path), "cx.over-limit", nullptr, 0, 0, 0) == -1);
    } else {
        printf("test_save_keeps_metadata: this volume takes no extended attribute of %llu bytes, the limit is not tested\n",
               (unsigned long long)FILE_EXTENDED_ATTRIBUTE_SIZE_LIMIT);
    }
    memory_release(large_value, FILE_EXTENDED_ATTRIBUTE_SIZE_LIMIT + 1);

    // A file without a list does not pick up what its directory hands down to new files.
    String plain_directory = test_path(&files, "inheriting");
    CHECK(mkdir(test_c_string(plain_directory), 0755) == 0);
    String plain_path = path_join(plain_directory, string_literal("plain.txt"), &files.arena);
    CHECK(test_file_write(plain_path, old_text));
    CHECK(chmod(test_c_string(plain_path), 0640) == 0);
    test_command_run_with_path(&files, "/bin/chmod +a 'everyone allow read,file_inherit'", plain_directory);
    CHECK(access_control_list_text(&files, plain_path).size == 0);
    String witness_path = path_join(plain_directory, string_literal("witness.txt"), &files.arena);
    CHECK(test_file_write(witness_path, old_text));
    CHECK(access_control_list_text(&files, witness_path).size > 0);
    CHECK(save_bytes(plain_path, new_text, test_identity(plain_path), &outcome) == FileResult::Ok);
    CHECK(test_file_equals(plain_path, new_text));
    CHECK(access_control_list_text(&files, plain_path).size == 0);
    CHECK(stat(test_c_string(plain_path), &new_status) == 0 && (new_status.st_mode & 07777) == 0640);
    CHECK(new_status.st_flags == 0);
    // A new file there is a new file like any other.
    String created_path = path_join(plain_directory, string_literal("created.txt"), &files.arena);
    CHECK(save_bytes(created_path, new_text, {}, &outcome) == FileResult::Ok);
    CHECK(access_control_list_text(&files, created_path).size > 0);

    CHECK(test_directory_entry_count(files.user_directory) == 0);
    test_files_end(&files);
}

// Loads a file and saves what was loaded to another path, as the application does.
static FileResult load_and_save(TestFiles *files, String path, String saved_path, bool is_in_pieces, uint64_t *seed,
                                FileContent *content) {
    FileResult result = file_load(path, NO_SIZE_LIMIT, content, nullptr);
    if (result != FileResult::Ok) return result;
    Piece piece;
    DocumentSnapshot snapshot = test_snapshot_of_bytes(content->text.bytes, &piece);
    if (is_in_pieces)
        snapshot = test_snapshot_in_pieces(content->text.bytes, 1 + random_next(seed) % 40, 0, seed, &files->arena);
    FileSaveRequest request = test_save_request(saved_path, &snapshot, {});
    request.encoding = content->text.encoding;
    request.has_byte_order_mark = content->text.has_byte_order_mark;
    request.should_overwrite_changed_file = true;
    FileSaveOutcome outcome;
    return file_save(&request, &outcome, nullptr);
}

static void test_save_round_trips() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    String path = test_path(&files, "loaded.bin");
    String saved_path = test_path(&files, "saved.bin");
    FileContent content = {};
    uint64_t seed = 0x2047D;

    uint8_t every_byte[768];
    for (uint32_t index = 0; index < 768; index += 1)
        every_byte[index] = (uint8_t)(index < 256 ? index : (index * 7) & 0xFF);
    CHECK(test_file_write(path, {every_byte, sizeof(every_byte)}));
    CHECK(load_and_save(&files, path, saved_path, false, &seed, &content) == FileResult::Ok);
    CHECK(!content.text.is_valid_utf8 && content.text.bytes.size == sizeof(every_byte));
    CHECK(test_file_equals(saved_path, {every_byte, sizeof(every_byte)}));
    file_content_destroy(&content);

    CHECK(test_file_write(path, {}));
    CHECK(load_and_save(&files, path, saved_path, false, &seed, &content) == FileResult::Ok);
    CHECK(test_file_equals(saved_path, {}));
    file_content_destroy(&content);

    // Whatever a file starts with and whatever follows: what is saved is what was loaded.
    static const uint8_t STARTS[][4] = {{0, 0, 0, 0},       {0xEF, 0xBB, 0xBF, 0},    {0xFF, 0xFE, 0, 0},
                                        {0xFE, 0xFF, 0, 0}, {0xFF, 0xFE, 0x00, 0x00}, {0x00, 0x00, 0xFE, 0xFF},
                                        {0xEF, 0xBB, 0, 0}};
    static const uint64_t START_SIZES[] = {0, 3, 2, 2, 4, 4, 2};
    constexpr uint64_t START_COUNT = sizeof(START_SIZES) / sizeof(START_SIZES[0]);
    const uint64_t first_seed = 0x2047E;
    seed = first_seed;
    uint64_t arena_used_size = files.arena.used_size;
    uint64_t converted_count = 0;
    uint64_t unconverted_count = 0;
    for (uint64_t round = 0; round < 420; round += 1) {
        uint64_t failure_count_before = test_failure_count;
        arena_rewind(&files.arena, arena_used_size);
        uint64_t start_index = round % START_COUNT;
        uint64_t body_kind = random_next(&seed) % 4;
        bool is_big_endian = start_index == 3;
        String body = {};
        if (body_kind == 0) {
            body = test_random_bytes(&files.arena, random_next(&seed) % 3000, &seed);
        } else {
            TestText sample = test_random_text(&files.arena, random_next(&seed) % 1500, is_big_endian, &seed);
            body = body_kind == 1 ? sample.utf8 : string_slice(sample.utf16, 2, sample.utf16.size);
            if (body_kind == 3) body.size -= minimum<uint64_t>(body.size, random_next(&seed) % 3);
        }
        uint8_t *bytes = arena_allocate(&files.arena, START_SIZES[start_index] + body.size, 1);
        memcpy(bytes, STARTS[start_index], START_SIZES[start_index]);
        if (body.size > 0) memcpy(bytes + START_SIZES[start_index], body.data, body.size);
        String file_bytes = {bytes, START_SIZES[start_index] + body.size};

        CHECK(test_file_write(path, file_bytes));
        CHECK(load_and_save(&files, path, saved_path, round % 2 == 1, &seed, &content) == FileResult::Ok);
        CHECK(test_file_equals(saved_path, file_bytes));
        converted_count += content.text.encoding != FileEncoding::Utf8 ? 1 : 0;
        unconverted_count += content.text.is_unconverted ? 1 : 0;
        file_content_destroy(&content);
        test_report_round("test_save_round_trips", first_seed, round, failure_count_before);
    }
    // Both ways of treating UTF-16 must have been met.
    CHECK(converted_count > 20 && unconverted_count > 20);

    CHECK(test_directory_entry_count(files.directory) == 2);
    test_files_end(&files);
}

static void test_save_encodings_and_pieces() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    String path = test_path(&files, "pieces.txt");
    const uint64_t first_seed = 0x91ECE5;
    uint64_t seed = first_seed;
    uint64_t arena_used_size = files.arena.used_size;
    uint64_t round_count = memory_is_guarded() ? 12 : 24;
    FileIdentity identity = {};

    for (uint64_t round = 0; round < round_count; round += 1) {
        uint64_t failure_count_before = test_failure_count;
        arena_rewind(&files.arena, arena_used_size);
        // Of four rounds, two are UTF-8, one is UTF-16 little endian and one big endian.
        bool is_utf16 = round % 4 == 1 || round % 4 == 2;
        bool is_big_endian = round % 4 == 2;
        bool has_byte_order_mark = (round / 4) % 2 == 0;
        // Small rounds with pieces of a few bytes, and rounds with more text than one write takes
        // and with pieces that are written without being copied first.
        bool is_large = round % 3 == 0;
        uint64_t code_point_count = is_large ? 1500000 + random_next(&seed) % 500000 : random_next(&seed) % 60000;
        uint64_t piece_size_limit = is_large ? 1 + random_next(&seed) % 3000 : 1 + random_next(&seed) % 6;
        uint64_t large_piece_size = is_large ? (round % 2 == 0 ? 200000 : 2500000) : 0;
        TestText sample = test_random_text(&files.arena, code_point_count, is_big_endian, &seed);
        DocumentSnapshot snapshot =
            test_snapshot_in_pieces(sample.utf8, piece_size_limit, large_piece_size, &seed, &files.arena);

        FileSaveRequest request = test_save_request(path, &snapshot, identity);
        request.encoding = !is_utf16 ? FileEncoding::Utf8
                                     : (is_big_endian ? FileEncoding::Utf16BigEndian : FileEncoding::Utf16LittleEndian);
        request.has_byte_order_mark = has_byte_order_mark;
        String expected = is_utf16 ? sample.utf16 : sample.utf8;
        if (is_utf16 && !has_byte_order_mark) expected = string_slice(expected, 2, expected.size);
        if (!is_utf16 && has_byte_order_mark) {
            uint8_t *marked = arena_allocate(&files.arena, sample.utf8.size + 3, 1);
            memcpy(marked, "\xEF\xBB\xBF", 3);
            memcpy(marked + 3, sample.utf8.data, sample.utf8.size);
            expected = {marked, sample.utf8.size + 3};
        }

        JobControl control = {};
        FileSaveOutcome outcome = {};
        CHECK(file_save(&request, &outcome, &control) == FileResult::Ok);
        CHECK(test_file_equals(path, expected));
        CHECK(outcome.identity.size == expected.size);
        // Written once and read back once.
        CHECK(control.total_size.load() == 2 * expected.size && control.done_size.load() == 2 * expected.size);
        identity = outcome.identity;
        if (test_failure_count != failure_count_before) {
            fprintf(stderr, "  %llu pieces, %llu bytes, encoding %u\n", (unsigned long long)snapshot.piece_count,
                    (unsigned long long)snapshot.size, (uint32_t)request.encoding);
        }
        test_report_round("test_save_encodings_and_pieces", first_seed, round, failure_count_before);
    }

    CHECK(test_directory_entry_count(files.directory) == 1);
    test_files_end(&files);
}

static void test_save_not_encodable() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    String path = test_path(&files, "utf16.txt");
    String old_text = string_literal("the old text\n");
    CHECK(test_file_write(path, old_text));
    FileIdentity identity = test_identity(path);

    static const char *const INVALID_TEXTS[] = {
        "text \xFF text",          // a byte that never occurs
        "text \xC3",               // a sequence that the end cuts off
        "\x80 text",               // a continuation byte alone
        "text \xC0\xAF text",      // an overlong form
        "text \xED\xA0\x80 text",  // a surrogate
        "text \xF4\x90\x80\x80",   // above U+10FFFF
        "text \xE6\x97 text",      // a sequence that a letter cuts off
    };
    for (uint32_t text_index = 0; text_index < sizeof(INVALID_TEXTS) / sizeof(INVALID_TEXTS[0]); text_index += 1) {
        String text = string_from_c_string(INVALID_TEXTS[text_index]);
        CHECK(!test_utf8_is_valid(text));
        for (uint32_t variant = 0; variant < 4; variant += 1) {
            uint64_t seed = 0xBAD00 + variant;
            Piece piece;
            DocumentSnapshot snapshot = test_snapshot_of_bytes(text, &piece);
            // In pieces of one or two bytes the invalid bytes lie in pieces of their own.
            if (variant >= 2) snapshot = test_snapshot_in_pieces(text, 2, 0, &seed, &files.arena);
            FileSaveRequest request = test_save_request(path, &snapshot, identity);
            request.encoding = variant % 2 == 0 ? FileEncoding::Utf16LittleEndian : FileEncoding::Utf16BigEndian;
            request.has_byte_order_mark = true;
            FileSaveOutcome outcome = {};
            outcome.has_changed_owner = true;
            CHECK(file_save(&request, &outcome, nullptr) == FileResult::NotEncodable);
            CHECK(outcome_is_empty(&outcome));
            CHECK(test_file_equals(path, old_text));
            FileIdentity identity_now = test_identity(path);
            CHECK(test_identity_is_exactly(&identity, &identity_now));
            // Nothing is substituted: a file that does not exist yet is not made either.
            request.path = test_path(&files, "never.txt");
            request.expected_identity = {};
            CHECK(file_save(&request, &outcome, nullptr) == FileResult::NotEncodable);
            CHECK(!test_path_exists(request.path));
            // The same text is saved as it is when UTF-8 is asked for.
            request.encoding = FileEncoding::Utf8;
            request.has_byte_order_mark = false;
            CHECK(file_save(&request, &outcome, nullptr) == FileResult::Ok);
            CHECK(test_file_equals(request.path, text));
            CHECK(unlink(test_c_string(request.path)) == 0);
        }
    }
    CHECK(test_directory_entry_count(files.directory) == 1);

    // Valid sequences that lie in several pieces are one code point each.
    String valid_text = string_literal("a\xC3\xA4\xE6\x97\xA5\xF0\x9F\x98\x80z");
    static const uint8_t VALID_UTF16[] = {0xFF, 0xFE, 'a', 0, 0xE4, 0, 0xE5, 0x65, 0x3D, 0xD8, 0x00, 0xDE, 'z', 0};
    Piece pieces[11];
    for (uint32_t index = 0; index < 11; index += 1) {
        pieces[index] = {};
        pieces[index].store_offset = index;
        pieces[index].size = 1;
    }
    DocumentSnapshot snapshot = {};
    snapshot.pieces = pieces;
    snapshot.piece_count = 11;
    snapshot.original_data = valid_text.data;
    snapshot.size = valid_text.size;
    CHECK(valid_text.size == 11);
    FileSaveRequest request = test_save_request(path, &snapshot, identity);
    request.encoding = FileEncoding::Utf16LittleEndian;
    request.has_byte_order_mark = true;
    FileSaveOutcome outcome = {};
    CHECK(file_save(&request, &outcome, nullptr) == FileResult::Ok);
    CHECK(test_file_equals(path, {VALID_UTF16, sizeof(VALID_UTF16)}));

    // A snapshot whose pieces do not add up to its size is not written at all.
    snapshot.size = valid_text.size + 1;
    request.expected_identity = outcome.identity;
    request.encoding = FileEncoding::Utf8;
    CHECK(file_save(&request, &outcome, nullptr) == FileResult::VerifyFailed);
    CHECK(test_file_equals(path, {VALID_UTF16, sizeof(VALID_UTF16)}));
    CHECK(test_directory_entry_count(files.directory) == 1);

    test_files_end(&files);
}

// Makes `path` another file with the same size and the same modification time: only the inode tells.
static void file_replace_keeping_times(TestFiles *files, String path, String content) {
    struct stat status;
    CHECK(stat(test_c_string(path), &status) == 0);
    String other_path = test_path(files, "replacement.tmp");
    CHECK(test_file_write(other_path, content));
    struct timespec times[2] = {status.st_atimespec, status.st_mtimespec};
    CHECK(utimensat(AT_FDCWD, test_c_string(other_path), times, 0) == 0);
    CHECK(rename(test_c_string(other_path), test_c_string(path)) == 0);
}

static void test_save_changed_on_disk() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    String path = test_path(&files, "document.txt");
    String loaded_text = string_literal("as it was loaded\n");
    String new_text = string_literal("what the user wants to save\n");
    FileSaveOutcome outcome = {};

    for (uint32_t form = 0; form < 5; form += 1) {
        uint64_t failure_count_before = test_failure_count;
        unlink(test_c_string(path));
        FileIdentity loaded_identity = {};
        String disk_text = {};
        bool is_present = true;
        if (form < 4) {
            CHECK(test_file_write(path, loaded_text));
            loaded_identity = test_identity(path);
        }
        if (form == 0) {
            // Another size.
            disk_text = string_literal("as it was loaded\nand somebody appended\n");
            CHECK(test_file_write(path, disk_text));
        } else if (form == 1) {
            // The same size at another time.
            disk_text = string_literal("AS IT WAS LOADED\n");
            CHECK(test_file_write(path, disk_text));
            struct timespec times[2] = {{0, UTIME_OMIT}, {loaded_identity.modified_nanoseconds / 1000000000 + 5, 0}};
            CHECK(utimensat(AT_FDCWD, test_c_string(path), times, 0) == 0);
        } else if (form == 2) {
            // Another file with the same size and time.
            disk_text = string_literal("AS IT WAS LOADED\n");
            file_replace_keeping_times(&files, path, disk_text);
        } else if (form == 3) {
            CHECK(unlink(test_c_string(path)) == 0);
            is_present = false;
        } else {
            // A file where none was expected.
            disk_text = string_literal("created by somebody else\n");
            CHECK(test_file_write(path, disk_text));
        }
        FileIdentity disk_identity = test_identity(path);
        CHECK(disk_identity.is_present == is_present);
        if (form == 1 || form == 2) CHECK(disk_identity.size == loaded_identity.size);
        if (form == 2) {
            CHECK(disk_identity.modified_nanoseconds == loaded_identity.modified_nanoseconds);
            CHECK(disk_identity.inode != loaded_identity.inode);
        }
        if (form == 0 || form == 1) CHECK(disk_identity.inode == loaded_identity.inode);

        outcome.has_changed_owner = true;
        CHECK(save_bytes(path, new_text, loaded_identity, &outcome) == FileResult::ChangedOnDisk);
        CHECK(outcome_is_empty(&outcome));
        FileIdentity identity_after = test_identity(path);
        CHECK(test_identity_is_exactly(&identity_after, &disk_identity));
        if (is_present) CHECK(test_file_equals(path, disk_text));
        CHECK(test_directory_entry_count(files.directory) == (is_present ? 1u : 0u));

        // What the user answers when asked: save it all the same.
        Piece piece;
        DocumentSnapshot snapshot = test_snapshot_of_bytes(new_text, &piece);
        FileSaveRequest request = test_save_request(path, &snapshot, loaded_identity);
        request.should_overwrite_changed_file = true;
        CHECK(file_save(&request, &outcome, nullptr) == FileResult::Ok);
        CHECK(test_file_equals(path, new_text));
        identity_after = test_identity(path);
        CHECK(test_identity_is_exactly(&outcome.identity, &identity_after));
        CHECK(test_directory_entry_count(files.directory) == 1);
        if (test_failure_count != failure_count_before) fprintf(stderr, "  form %u of a changed file\n", form);
    }

    // Other permission bits are not other content.
    CHECK(test_file_write(path, loaded_text));
    FileIdentity loaded_identity = test_identity(path);
    CHECK(chmod(test_c_string(path), 0600) == 0);
    CHECK(save_bytes(path, new_text, loaded_identity, &outcome) == FileResult::Ok);
    CHECK(test_file_equals(path, new_text) && (outcome.identity.mode & 07777) == 0600);

    CHECK(test_directory_entry_count(files.user_directory) == 0);
    test_files_end(&files);
}

enum struct DisturbanceKind : uint8_t {
    Append,              // the file grows
    Replace,             // another file takes the name
    Remove,
    Create,
    Cancel,
    CancelOnceReplaced,  // asks for cancellation as soon as the path leads to another file
    Damage,              // writes one byte into a file that the save is writing
};

// Another thread that acts once while a save is under way: as soon as the save has moved more than
// `trigger_done_size` bytes, or for CancelOnceReplaced as soon as the path leads to another inode.
struct SaveDisturber {
    JobControl *control;
    String path;
    String other_path;
    DisturbanceKind kind;
    uint64_t trigger_done_size;
    uint64_t old_inode;
    // Damage: the entry of this directory whose name starts and ends like this, and where the byte goes.
    String damaged_directory;
    const char *damaged_name_prefix;
    const char *damaged_name_suffix;
    uint64_t damaged_offset;
    std::atomic<bool> is_running;
    std::atomic<bool> should_stop;
    std::atomic<bool> has_acted;
    std::atomic<bool> has_failed;   // the disturbance itself could not be carried out
    std::atomic<uint64_t> done_size_after_action;
    std::atomic<uint64_t> action_nanoseconds;
};

static bool save_disturber_damage(const SaveDisturber *disturber) {
    char damaged_path[PATH_MAX] = {};
    DIR *directory = opendir(test_c_string(disturber->damaged_directory));
    if (directory == nullptr) return false;
    uint64_t prefix_size = strlen(disturber->damaged_name_prefix);
    uint64_t suffix_size = strlen(disturber->damaged_name_suffix);
    for (struct dirent *entry = readdir(directory); entry != nullptr; entry = readdir(directory)) {
        uint64_t name_size = entry->d_namlen;
        if (name_size < prefix_size + suffix_size || entry->d_name[0] == 0) continue;
        if (strncmp(entry->d_name, disturber->damaged_name_prefix, prefix_size) != 0) continue;
        if (strcmp(entry->d_name + name_size - suffix_size, disturber->damaged_name_suffix) != 0) continue;
        snprintf(damaged_path, sizeof(damaged_path), "%s/%s", test_c_string(disturber->damaged_directory), entry->d_name);
    }
    closedir(directory);
    int32_t descriptor = open(damaged_path, O_WRONLY);
    if (descriptor < 0) return false;
    bool is_done = pwrite(descriptor, "X", 1, (off_t)disturber->damaged_offset) == 1;
    close(descriptor);
    return is_done;
}

static void *save_disturber_run(void *argument) {
    SaveDisturber *disturber = (SaveDisturber *)argument;
    disturber->is_running.store(true);
    while (!disturber->should_stop.load()) {
        if (disturber->has_acted.load()) continue;
        if (disturber->kind == DisturbanceKind::CancelOnceReplaced) {
            struct stat status;
            if (stat(test_c_string(disturber->path), &status) != 0 || status.st_ino == disturber->old_inode) continue;
        } else if (disturber->control->done_size.load() <= disturber->trigger_done_size) {
            continue;
        }
        int32_t descriptor = -1;
        bool is_done = true;
        switch (disturber->kind) {
        case DisturbanceKind::Append:
            descriptor = open(test_c_string(disturber->path), O_WRONLY | O_APPEND);
            is_done = descriptor >= 0 && write(descriptor, "+", 1) == 1;
            break;
        case DisturbanceKind::Replace:
            is_done = test_file_write(disturber->other_path, string_literal("REPLACED")) &&
                      rename(test_c_string(disturber->other_path), test_c_string(disturber->path)) == 0;
            break;
        case DisturbanceKind::Remove: is_done = unlink(test_c_string(disturber->path)) == 0; break;
        case DisturbanceKind::Create:
            descriptor = open(test_c_string(disturber->path), O_WRONLY | O_CREAT | O_EXCL, 0644);
            is_done = descriptor >= 0 && write(descriptor, "CREATED", 7) == 7;
            break;
        case DisturbanceKind::Cancel:
        case DisturbanceKind::CancelOnceReplaced: disturber->control->is_cancel_requested.store(true); break;
        case DisturbanceKind::Damage: is_done = save_disturber_damage(disturber); break;
        }
        if (descriptor >= 0) close(descriptor);
        if (!is_done) disturber->has_failed.store(true);
        disturber->done_size_after_action.store(disturber->control->done_size.load());
        disturber->action_nanoseconds.store(time_now_nanoseconds());
        disturber->has_acted.store(true);
    }
    return nullptr;
}

// `disturber` is zero-filled but for what the caller has set.
static void save_disturber_start(SaveDisturber *disturber, pthread_t *thread) {
    int32_t result = pthread_create(thread, nullptr, save_disturber_run, disturber);
    ASSERT(result == 0);
    while (!disturber->is_running.load()) {}
}

static void save_disturber_stop(SaveDisturber *disturber, pthread_t thread) {
    disturber->should_stop.store(true);
    pthread_join(thread, nullptr);
}

// A document of `size` bytes of text in one piece, large enough for a save to take a while.
static DocumentSnapshot large_snapshot_create(uint64_t size, uint8_t fill, Piece *piece, uint8_t **memory) {
    *memory = memory_reserve(size);
    memset(*memory, fill, size);
    for (uint64_t offset = 79; offset < size; offset += 80) (*memory)[offset] = '\n';
    return test_snapshot_of_bytes({*memory, size}, piece);
}

constexpr uint32_t DISTURBED_RUN_LIMIT = 20;

// The file changes after file_save has compared it with the expected identity and before the new
// file takes its place. `directory` is empty and is left empty.
static void check_changed_during_save(TestFiles *files, String directory, bool has_metadata) {
    String path = path_join(directory, string_literal("document.txt"), &files->arena);
    String other_path = path_join(directory, string_literal("other.tmp"), &files->arena);
    String old_text = string_literal("the old text\n");
    uint64_t size = (memory_is_guarded() ? 12ull : 24ull) << 20;
    Piece piece;
    uint8_t *memory = nullptr;
    DocumentSnapshot snapshot = large_snapshot_create(size, 'n', &piece, &memory);

    static const DisturbanceKind KINDS[] = {DisturbanceKind::Append, DisturbanceKind::Replace, DisturbanceKind::Remove,
                                            DisturbanceKind::Create};
    for (uint32_t kind_index = 0; kind_index < 4; kind_index += 1) {
        for (uint32_t overwrite_index = 0; overwrite_index < 2; overwrite_index += 1) {
            uint64_t failure_count_before = test_failure_count;
            DisturbanceKind kind = KINDS[kind_index];
            bool should_overwrite = overwrite_index == 1;
            bool has_met_the_window = false;
            for (uint32_t run_index = 0; run_index < DISTURBED_RUN_LIMIT && !has_met_the_window; run_index += 1) {
                unlink(test_c_string(path));
                FileIdentity old_identity = {};
                if (kind != DisturbanceKind::Create) {
                    CHECK(test_file_write(path, old_text));
                    old_identity = test_identity(path);
                }
                JobControl control = {};
                SaveDisturber disturber = {};
                disturber.control = &control;
                disturber.path = path;
                disturber.other_path = other_path;
                disturber.kind = kind;
                pthread_t thread;
                save_disturber_start(&disturber, &thread);
                FileSaveRequest request = test_save_request(path, &snapshot, old_identity);
                request.should_overwrite_changed_file = should_overwrite;
                FileSaveOutcome outcome = {};
                FileResult result = file_save(&request, &outcome, &control);
                save_disturber_stop(&disturber, thread);

                // Only a change that was complete while the save was still writing is known to
                // have come before the new file was put in place.
                if (!disturber.has_acted.load() || disturber.done_size_after_action.load() >= size) continue;
                has_met_the_window = true;
                CHECK(!disturber.has_failed.load());
                CHECK(temporary_file_count(files, directory) == 0);
                FileIdentity identity_now = test_identity(path);
                bool is_overwritten = should_overwrite && kind != DisturbanceKind::Create;
                if (is_overwritten) {
                    CHECK(result == FileResult::Ok);
                    CHECK(test_file_equals(path, {memory, size}));
                    CHECK(test_identity_is_exactly(&outcome.identity, &identity_now));
                    CHECK(volume_entry_count(directory, has_metadata) == 1);
                    continue;
                }
                // A file that appears where none was is never overwritten, whatever was asked.
                CHECK(result == FileResult::ChangedOnDisk);
                CHECK(outcome_is_empty(&outcome));
                if (kind == DisturbanceKind::Append) {
                    CHECK(test_file_equals(path, string_literal("the old text\n+")));
                    CHECK(identity_now.inode == old_identity.inode);
                } else if (kind == DisturbanceKind::Replace) {
                    CHECK(test_file_equals(path, string_literal("REPLACED")));
                    CHECK(identity_now.inode != old_identity.inode);
                } else if (kind == DisturbanceKind::Remove) {
                    CHECK(!identity_now.is_present);
                } else {
                    CHECK(test_file_equals(path, string_literal("CREATED")));
                }
                CHECK(volume_entry_count(directory, has_metadata) == (kind == DisturbanceKind::Remove ? 0u : 1u));
            }
            CHECK(has_met_the_window);
            if (test_failure_count != failure_count_before) {
                fprintf(stderr, "  disturbance %u, overwrite %u\n", (uint32_t)KINDS[kind_index], overwrite_index);
            }
        }
    }

    memory_release(memory, size);
    unlink(test_c_string(path));
    CHECK(volume_entry_count(directory, has_metadata) == 0);
}

static void test_save_changed_during_save() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    check_changed_during_save(&files, files.directory, true);
    CHECK(test_directory_entry_count(files.user_directory) == 0);
    test_files_end(&files);
}

static void test_save_cancelled() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    String path = test_path(&files, "document.txt");
    String link_path = test_path(&files, "second-name.txt");
    String old_text = string_literal("the old text\n");
    uint64_t size = (memory_is_guarded() ? 12ull : 24ull) << 20;
    Piece piece;
    uint8_t *memory = nullptr;
    DocumentSnapshot snapshot = large_snapshot_create(size, 'n', &piece, &memory);
    FileSaveOutcome outcome = {};

    // Before anything is done, for a file that exists and for one that does not.
    CHECK(test_file_write(path, old_text));
    FileIdentity old_identity = test_identity(path);
    JobControl cancelled_control = {};
    cancelled_control.is_cancel_requested.store(true);
    FileSaveRequest request = test_save_request(path, &snapshot, old_identity);
    outcome.has_changed_owner = true;
    CHECK(file_save(&request, &outcome, &cancelled_control) == FileResult::Cancelled);
    CHECK(outcome_is_empty(&outcome) && cancelled_control.done_size.load() == 0);
    FileIdentity identity_now = test_identity(path);
    CHECK(test_identity_is_exactly(&identity_now, &old_identity) && test_file_equals(path, old_text));
    request.path = test_path(&files, "never.txt");
    request.expected_identity = {};
    CHECK(file_save(&request, &outcome, &cancelled_control) == FileResult::Cancelled);
    CHECK(test_directory_entry_count(files.directory) == 1);

    // Phases of a save, by the bytes it has moved: a replacement writes and reads back, an in-place
    // rewrite does both for the recovery file first and then for the file itself.
    struct CancelCase {
        const char *name;
        bool is_in_place;
        DisturbanceKind kind;
        uint64_t trigger_done_size;
        bool is_too_late;
    };
    const CancelCase cases[] = {
        {"replacement, while writing", false, DisturbanceKind::Cancel, 0, false},
        {"replacement, while reading back", false, DisturbanceKind::Cancel, size, false},
        {"replacement, once the file is replaced", false, DisturbanceKind::CancelOnceReplaced, 0, true},
        {"in place, while writing the recovery file", true, DisturbanceKind::Cancel, 0, false},
        {"in place, while reading the recovery file back", true, DisturbanceKind::Cancel, size, false},
        {"in place, while overwriting", true, DisturbanceKind::Cancel, 2 * size, true},
        {"in place, while reading the file back", true, DisturbanceKind::Cancel, 3 * size, true},
    };
    for (uint32_t case_index = 0; case_index < sizeof(cases) / sizeof(cases[0]); case_index += 1) {
        uint64_t failure_count_before = test_failure_count;
        const CancelCase *cancel_case = &cases[case_index];
        bool has_met_the_window = false;
        for (uint32_t run_index = 0; run_index < DISTURBED_RUN_LIMIT && !has_met_the_window; run_index += 1) {
            unlink(test_c_string(path));
            unlink(test_c_string(link_path));
            CHECK(test_file_write(path, old_text));
            if (cancel_case->is_in_place) CHECK(link(test_c_string(path), test_c_string(link_path)) == 0);
            old_identity = test_identity(path);

            JobControl control = {};
            SaveDisturber disturber = {};
            disturber.control = &control;
            disturber.path = path;
            disturber.kind = cancel_case->kind;
            disturber.trigger_done_size = cancel_case->trigger_done_size;
            disturber.old_inode = old_identity.inode;
            pthread_t thread;
            save_disturber_start(&disturber, &thread);
            request = test_save_request(path, &snapshot, old_identity);
            request.should_rewrite_in_place = cancel_case->is_in_place;
            FileResult result = file_save(&request, &outcome, &control);
            uint64_t return_nanoseconds = time_now_nanoseconds();
            save_disturber_stop(&disturber, thread);

            identity_now = test_identity(path);
            if (cancel_case->is_too_late) {
                // Whenever the request came, it came after the point of no return.
                CHECK(result == FileResult::Ok);
                CHECK(test_file_equals(path, {memory, size}));
                CHECK(test_identity_is_exactly(&outcome.identity, &identity_now));
                has_met_the_window = disturber.has_acted.load() && disturber.action_nanoseconds.load() < return_nanoseconds;
            } else {
                CHECK(result == FileResult::Cancelled || result == FileResult::Ok);
                if (result != FileResult::Cancelled) continue;
                has_met_the_window = true;
                CHECK(outcome_is_empty(&outcome));
                // The save stops in the phase in which the request finds it, unless that is at its very end.
                uint64_t requested_done_size = disturber.done_size_after_action.load();
                uint64_t phase_end_done_size = (requested_done_size / size + 1) * size;
                if (requested_done_size + (4 << 20) < phase_end_done_size)
                    CHECK(control.done_size.load() < phase_end_done_size);
                CHECK(test_identity_is_exactly(&identity_now, &old_identity) && test_file_equals(path, old_text));
            }
            CHECK(temporary_file_count(&files, files.directory) == 0);
            CHECK(test_directory_entry_count(files.directory) == (cancel_case->is_in_place ? 2u : 1u));
            if (cancel_case->is_in_place) {
                // The recovery file of a rewrite that never began, or that finished, is gone.
                CHECK(test_directory_entry_count(test_user_path(&files, "state/recovery")) == 0);
            }
        }
        CHECK(has_met_the_window);
        if (test_failure_count != failure_count_before) fprintf(stderr, "  cancelled: %s\n", cancel_case->name);
    }

    memory_release(memory, size);
    test_files_end(&files);
}

// A snapshot that is larger than the volume has room for, without the memory to back it: every
// piece is the same untouched 64 MB.
static DocumentSnapshot giant_snapshot_create(uint64_t size, Arena *arena, uint8_t **store) {
    constexpr uint64_t STORE_SIZE = 64ull << 20;
    *store = memory_reserve(STORE_SIZE);
    uint64_t piece_count = (size + STORE_SIZE - 1) / STORE_SIZE;
    Piece *pieces = arena_allocate_array<Piece>(arena, piece_count);
    ASSERT(pieces != nullptr);
    uint64_t rest_size = size;
    for (uint64_t index = 0; index < piece_count; index += 1) {
        pieces[index].size = minimum(rest_size, STORE_SIZE);
        rest_size -= pieces[index].size;
    }
    DocumentSnapshot snapshot = {};
    snapshot.pieces = pieces;
    snapshot.piece_count = piece_count;
    snapshot.original_data = *store;
    snapshot.size = size;
    return snapshot;
}

static void test_save_no_space() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    String path = test_path(&files, "document.txt");
    String link_path = test_path(&files, "second-name.txt");
    String old_text = string_literal("the old text\n");
    uint64_t giant_size = test_volume_free_size(files.directory) + (64ull << 30);
    uint8_t *store = nullptr;
    DocumentSnapshot snapshot = giant_snapshot_create(giant_size, &files.arena, &store);
    FileSaveOutcome outcome = {};

    // Asked here first whether the volume refuses to reserve that much: where it does not, the
    // save would write until the volume is full.
    String probe_path = test_path(&files, "probe");
    int32_t probe_descriptor = open(test_c_string(probe_path), O_WRONLY | O_CREAT, 0644);
    fstore_t reservation = {};
    reservation.fst_flags = F_ALLOCATEALL;
    reservation.fst_posmode = F_PEOFPOSMODE;
    reservation.fst_length = (off_t)giant_size;
    bool is_refusing =
        probe_descriptor >= 0 && fcntl(probe_descriptor, F_PREALLOCATE, &reservation) == -1 && errno == ENOSPC;
    close(probe_descriptor);
    unlink(test_c_string(probe_path));

    if (is_refusing) {
        // Writing that was begun would cost this thread processor time, however busy the machine is.
        uint64_t thread_start = test_thread_time_nanoseconds();
        FileSaveRequest request = test_save_request(path, &snapshot, {});
        outcome.has_changed_owner = true;
        CHECK(file_save(&request, &outcome, nullptr) == FileResult::NoSpace);
        CHECK(outcome_is_empty(&outcome));
        CHECK(test_directory_entry_count(files.directory) == 0);

        CHECK(test_file_write(path, old_text));
        FileIdentity old_identity = test_identity(path);
        request.expected_identity = old_identity;
        CHECK(file_save(&request, &outcome, nullptr) == FileResult::NoSpace);
        FileIdentity identity_now = test_identity(path);
        CHECK(test_identity_is_exactly(&identity_now, &old_identity) && test_file_equals(path, old_text));
        CHECK(test_directory_entry_count(files.directory) == 1);
        CHECK(test_thread_time_nanoseconds() - thread_start < 20ull * 1000000000);
    } else {
        printf("test_save_no_space: this volume does not refuse a reservation of %llu bytes, a replacement is not tried\n",
               (unsigned long long)giant_size);
    }

    // An in-place rewrite asks the volume before it writes anything anywhere.
    CHECK(test_file_write(path, old_text));
    CHECK(link(test_c_string(path), test_c_string(link_path)) == 0);
    FileIdentity old_identity = test_identity(path);
    FileSaveRequest request = test_save_request(path, &snapshot, old_identity);
    request.should_rewrite_in_place = true;
    CHECK(file_save(&request, &outcome, nullptr) == FileResult::NoSpace);
    CHECK(outcome_is_empty(&outcome));
    FileIdentity identity_now = test_identity(path);
    CHECK(test_identity_is_exactly(&identity_now, &old_identity) && test_file_equals(path, old_text));
    CHECK(test_directory_entry_count(files.directory) == 2);
    CHECK(!test_path_exists(test_user_path(&files, "state")));

    memory_release(store, 64ull << 20);
    test_files_end(&files);
}

static bool file_has_inode_and_mode(String path, uint64_t inode, uint32_t mode, uint32_t link_count) {
    struct stat status;
    return lstat(test_c_string(path), &status) == 0 && status.st_ino == inode && (status.st_mode & 07777) == mode &&
           status.st_nlink == link_count;
}

static void test_save_in_place() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    String path = test_path(&files, "document.txt");
    String link_path = test_path(&files, "second-name.txt");
    String recovery_directory = test_user_path(&files, "state/recovery");
    uint64_t seed = 0x1217ACE;
    String old_text = test_random_text(&files.arena, 3000, false, &seed).utf8;
    String shorter_text = test_random_text(&files.arena, 700, false, &seed).utf8;
    TestText longer_text = test_random_text(&files.arena, 900000, true, &seed);
    CHECK(shorter_text.size < old_text.size && longer_text.utf8.size > (1 << 20));
    FileSaveOutcome outcome = {};

    // A file with two names: replacing it would leave the other name with the old content.
    CHECK(test_file_write(path, old_text));
    CHECK(chmod(test_c_string(path), 0640) == 0);
    CHECK(link(test_c_string(path), test_c_string(link_path)) == 0);
    FileIdentity old_identity = test_identity(path);
    outcome.has_changed_owner = true;
    CHECK(save_bytes(path, shorter_text, old_identity, &outcome) == FileResult::NeedsInPlaceRewrite);
    CHECK(outcome_is_empty(&outcome));
    FileIdentity identity_now = test_identity(path);
    CHECK(test_identity_is_exactly(&identity_now, &old_identity) && test_file_equals(path, old_text));
    CHECK(test_directory_entry_count(files.directory) == 2 && test_directory_entry_count(files.user_directory) == 0);

    Piece piece;
    DocumentSnapshot snapshot = test_snapshot_of_bytes(shorter_text, &piece);
    FileSaveRequest request = test_save_request(path, &snapshot, old_identity);
    request.should_rewrite_in_place = true;
    JobControl control = {};
    CHECK(file_save(&request, &outcome, &control) == FileResult::Ok);
    CHECK(test_file_equals(path, shorter_text) && test_file_equals(link_path, shorter_text));
    CHECK(file_has_inode_and_mode(path, old_identity.inode, 0640, 2) &&
          file_has_inode_and_mode(link_path, old_identity.inode, 0640, 2));
    identity_now = test_identity(path);
    CHECK(test_identity_is_exactly(&outcome.identity, &identity_now) && !outcome.has_changed_owner);
    CHECK(!file_identity_equals(&outcome.identity, &old_identity));
    // Written and read back twice: the recovery file and the file itself.
    CHECK(control.total_size.load() == 4 * shorter_text.size && control.done_size.load() == 4 * shorter_text.size);
    CHECK(test_directory_entry_count(files.directory) == 2 && test_directory_entry_count(recovery_directory) == 0);

    // Longer than before, in pieces, as UTF-16.
    snapshot = test_snapshot_in_pieces(longer_text.utf8, 5000, 300000, &seed, &files.arena);
    request = test_save_request(path, &snapshot, outcome.identity);
    request.should_rewrite_in_place = true;
    request.encoding = FileEncoding::Utf16BigEndian;
    request.has_byte_order_mark = true;
    CHECK(file_save(&request, &outcome, nullptr) == FileResult::Ok);
    CHECK(test_file_equals(path, longer_text.utf16) && test_file_equals(link_path, longer_text.utf16));
    CHECK(file_has_inode_and_mode(path, old_identity.inode, 0640, 2));
    CHECK(test_directory_entry_count(recovery_directory) == 0);

    // The old identity is not the file's any more, in place or not.
    request.expected_identity = old_identity;
    CHECK(file_save(&request, &outcome, nullptr) == FileResult::ChangedOnDisk);
    CHECK(test_file_equals(path, longer_text.utf16) && test_directory_entry_count(recovery_directory) == 0);

    if (geteuid() != 0) {
        // A file that may not be written to, with two names. Each permission is asked for by itself.
        identity_now = test_identity(path);
        CHECK(chmod(test_c_string(path), 0444) == 0);
        snapshot = test_snapshot_of_bytes(shorter_text, &piece);
        request = test_save_request(path, &snapshot, identity_now);
        CHECK(file_save(&request, &outcome, nullptr) == FileResult::AccessDenied);
        request.should_rewrite_in_place = true;
        CHECK(file_save(&request, &outcome, nullptr) == FileResult::AccessDenied);
        request.should_rewrite_in_place = false;
        request.should_replace_read_only_file = true;
        CHECK(file_save(&request, &outcome, nullptr) == FileResult::NeedsInPlaceRewrite);
        CHECK(test_file_equals(path, longer_text.utf16) && file_has_inode_and_mode(path, old_identity.inode, 0444, 2));
        request.should_rewrite_in_place = true;
        CHECK(file_save(&request, &outcome, nullptr) == FileResult::Ok);
        CHECK(test_file_equals(path, shorter_text) && test_file_equals(link_path, shorter_text));
        CHECK(file_has_inode_and_mode(path, old_identity.inode, 0444, 2));
        identity_now = test_identity(path);
        CHECK(test_identity_is_exactly(&outcome.identity, &identity_now));
        CHECK(test_directory_entry_count(recovery_directory) == 0);

        // A directory that lets nobody create a file in it.
        String closed_directory = test_path(&files, "closed");
        CHECK(mkdir(test_c_string(closed_directory), 0755) == 0);
        String closed_path = path_join(closed_directory, string_literal("document.txt"), &files.arena);
        CHECK(test_file_write(closed_path, old_text));
        CHECK(chmod(test_c_string(closed_directory), 0555) == 0);
        FileIdentity closed_identity = test_identity(closed_path);
        CHECK(save_bytes(closed_path, shorter_text, closed_identity, &outcome) == FileResult::NeedsInPlaceRewrite);
        CHECK(test_file_equals(closed_path, old_text));
        request = test_save_request(closed_path, &snapshot, closed_identity);
        request.should_rewrite_in_place = true;
        CHECK(file_save(&request, &outcome, nullptr) == FileResult::Ok);
        CHECK(test_file_equals(closed_path, shorter_text));
        CHECK(file_has_inode_and_mode(closed_path, closed_identity.inode, 0644, 1));
        CHECK(test_directory_entry_count(closed_directory) == 1);
        // The same file when it is read-only as well.
        CHECK(chmod(test_c_string(closed_path), 0400) == 0);
        snapshot = test_snapshot_of_bytes(old_text, &piece);
        request = test_save_request(closed_path, &snapshot, outcome.identity);
        request.should_rewrite_in_place = true;
        CHECK(file_save(&request, &outcome, nullptr) == FileResult::AccessDenied);
        request.should_replace_read_only_file = true;
        CHECK(file_save(&request, &outcome, nullptr) == FileResult::Ok);
        CHECK(test_file_equals(closed_path, old_text) &&
              file_has_inode_and_mode(closed_path, closed_identity.inode, 0400, 1));
        CHECK(chmod(test_c_string(closed_directory), 0755) == 0);

        // A file that may be written to but not removed, which is what replacing it comes to.
        String kept_path = test_path(&files, "not-to-be-removed.txt");
        CHECK(test_file_write(kept_path, old_text));
        test_command_run_with_path(&files, "/bin/chmod +a 'everyone deny delete'", kept_path);
        FileIdentity kept_identity = test_identity(kept_path);
        CHECK(save_bytes(kept_path, shorter_text, kept_identity, &outcome) == FileResult::NeedsInPlaceRewrite);
        CHECK(test_file_equals(kept_path, old_text) && temporary_file_count(&files, files.directory) == 0);
        snapshot = test_snapshot_of_bytes(shorter_text, &piece);
        request = test_save_request(kept_path, &snapshot, kept_identity);
        request.should_rewrite_in_place = true;
        control.done_size.store(0);
        CHECK(file_save(&request, &outcome, &control) == FileResult::Ok);
        CHECK(test_file_equals(kept_path, shorter_text) && file_has_inode_and_mode(kept_path, kept_identity.inode, 0644, 1));
        CHECK(access_control_list_text(&files, kept_path).size > 0);
        CHECK(control.done_size.load() == 4 * shorter_text.size);
        CHECK(temporary_file_count(&files, files.directory) == 0 && test_directory_entry_count(recovery_directory) == 0);
        test_command_run_with_path(&files, "/bin/chmod -N", kept_path);
    }

    test_files_end(&files);
}

static void test_save_read_only_file() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    if (geteuid() == 0) {
        printf("test_save_read_only_file: nothing is read-only for the superuser, not tested\n");
        test_files_end(&files);
        return;
    }
    String path = test_path(&files, "read-only.txt");
    String old_text = string_literal("the old text\n");
    String new_text = string_literal("the new text, which is longer\n");
    FileSaveOutcome outcome = {};
    Piece piece;
    DocumentSnapshot snapshot = test_snapshot_of_bytes(new_text, &piece);

    CHECK(test_file_write(path, old_text));
    CHECK(chmod(test_c_string(path), 0444) == 0);
    FileIdentity old_identity = test_identity(path);
    FileSaveRequest request = test_save_request(path, &snapshot, old_identity);
    outcome.has_changed_owner = true;
    CHECK(file_save(&request, &outcome, nullptr) == FileResult::AccessDenied);
    CHECK(outcome_is_empty(&outcome));
    // Neither of the other permissions is this one.
    request.should_overwrite_changed_file = true;
    request.should_rewrite_in_place = true;
    CHECK(file_save(&request, &outcome, nullptr) == FileResult::AccessDenied);
    FileIdentity identity_now = test_identity(path);
    CHECK(test_identity_is_exactly(&identity_now, &old_identity) && test_file_equals(path, old_text));
    CHECK(test_directory_entry_count(files.directory) == 1);

    request = test_save_request(path, &snapshot, old_identity);
    request.should_replace_read_only_file = true;
    CHECK(file_save(&request, &outcome, nullptr) == FileResult::Ok);
    CHECK(test_file_equals(path, new_text));
    identity_now = test_identity(path);
    CHECK(test_identity_is_exactly(&outcome.identity, &identity_now));
    // It is another file now, and as read-only as the one it replaced.
    CHECK(identity_now.inode != old_identity.inode && (identity_now.mode & 07777) == 0444);
    CHECK(test_directory_entry_count(files.directory) == 1);

    // A file that may be written to but not read is replaced like any other.
    String unreadable_path = test_path(&files, "write-only.txt");
    CHECK(test_file_write(unreadable_path, old_text));
    CHECK(chmod(test_c_string(unreadable_path), 0200) == 0);
    snapshot = test_snapshot_of_bytes(new_text, &piece);
    request = test_save_request(unreadable_path, &snapshot, test_identity(unreadable_path));
    CHECK(file_save(&request, &outcome, nullptr) == FileResult::Ok);
    identity_now = test_identity(unreadable_path);
    CHECK(test_identity_is_exactly(&outcome.identity, &identity_now) && (identity_now.mode & 07777) == 0200);
    CHECK(chmod(test_c_string(unreadable_path), 0600) == 0);
    CHECK(test_file_equals(unreadable_path, new_text));
    CHECK(unlink(test_c_string(unreadable_path)) == 0);

    // A flag that forbids every change forbids replacing the file too, whatever is asked for.
    CHECK(chflags(test_c_string(path), UF_IMMUTABLE) == 0);
    old_identity = test_identity(path);
    snapshot = test_snapshot_of_bytes(old_text, &piece);
    for (uint32_t variant = 0; variant < 3; variant += 1) {
        request = test_save_request(path, &snapshot, old_identity);
        request.should_replace_read_only_file = variant >= 1;
        request.should_rewrite_in_place = variant >= 2;
        request.should_overwrite_changed_file = variant >= 2;
        CHECK(file_save(&request, &outcome, nullptr) == FileResult::AccessDenied);
        identity_now = test_identity(path);
        CHECK(test_identity_is_exactly(&identity_now, &old_identity) && test_file_equals(path, new_text));
        CHECK(test_directory_entry_count(files.directory) == 1);
    }
    CHECK(chflags(test_c_string(path), 0) == 0);

    CHECK(test_directory_entry_count(files.user_directory) == 0);
    test_files_end(&files);
}

static bool link_leads_to(String link_path, const char *target) {
    char buffer[PATH_MAX];
    struct stat status;
    if (lstat(test_c_string(link_path), &status) != 0 || !S_ISLNK(status.st_mode)) return false;
    ssize_t size = readlink(test_c_string(link_path), buffer, sizeof(buffer) - 1);
    if (size < 0) return false;
    buffer[size] = 0;
    return strcmp(buffer, target) == 0;
}

static void test_save_symbolic_link() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    String links = test_path(&files, "links");
    String targets = test_path(&files, "targets");
    CHECK(mkdir(test_c_string(links), 0755) == 0 && mkdir(test_c_string(targets), 0755) == 0);
    String target_path = path_join(targets, string_literal("real.txt"), &files.arena);
    String old_text = string_literal("the old text\n");
    CHECK(test_file_write(target_path, old_text));
    CHECK(chmod(test_c_string(target_path), 0604) == 0);

    // A relative link, a link to that link, an absolute link, and a link to the directory on the way.
    const char *link_names[4] = {"relative.txt", "chain.txt", "absolute.txt", "directory/real.txt"};
    const char *link_targets[4] = {"../targets/real.txt", "relative.txt", test_c_string(target_path), "../targets"};
    for (uint32_t index = 0; index < 4; index += 1) {
        const char *made_name = index == 3 ? "directory" : link_names[index];
        CHECK(symlink(link_targets[index], test_c_string(path_join(links, string_from_c_string(made_name), &files.arena))) ==
              0);
    }
    uint64_t seed = 0x51A1C;
    for (uint32_t index = 0; index < 4; index += 1) {
        uint64_t failure_count_before = test_failure_count;
        String link_path = path_join(links, string_from_c_string(link_names[index]), &files.arena);
        String text = test_random_text(&files.arena, 200 + index, false, &seed).utf8;
        FileIdentity target_identity = test_identity(target_path);
        FileIdentity expected_identity = {};
        CHECK(file_identity_read(link_path, &expected_identity) == FileResult::Ok);
        CHECK(test_identity_is_exactly(&expected_identity, &target_identity));
        FileSaveOutcome outcome = {};
        CHECK(save_bytes(link_path, text, expected_identity, &outcome) == FileResult::Ok);

        // The links are what they were, and the file they lead to is the new one.
        CHECK(link_leads_to(path_join(links, string_literal("relative.txt"), &files.arena), link_targets[0]));
        CHECK(link_leads_to(path_join(links, string_literal("chain.txt"), &files.arena), link_targets[1]));
        CHECK(link_leads_to(path_join(links, string_literal("absolute.txt"), &files.arena), link_targets[2]));
        CHECK(link_leads_to(path_join(links, string_literal("directory"), &files.arena), link_targets[3]));
        CHECK(test_file_equals(target_path, text) && test_file_equals(link_path, text));
        FileIdentity identity_now = test_identity(target_path);
        CHECK(test_identity_is_exactly(&outcome.identity, &identity_now));
        CHECK(identity_now.inode != target_identity.inode && (identity_now.mode & 07777) == 0604);
        CHECK(test_directory_entry_count(links) == 4 && test_directory_entry_count(targets) == 1);
        if (test_failure_count != failure_count_before) fprintf(stderr, "  link %s\n", link_names[index]);
    }

    // A link that leads nowhere yet: the file is made where it points.
    String dangling_path = path_join(links, string_literal("dangling.txt"), &files.arena);
    CHECK(symlink("../targets/made.txt", test_c_string(dangling_path)) == 0);
    FileSaveOutcome outcome = {};
    FileIdentity absent = {};
    CHECK(file_identity_read(dangling_path, &absent) == FileResult::Ok && !absent.is_present);
    CHECK(save_bytes(dangling_path, old_text, absent, &outcome) == FileResult::Ok);
    CHECK(link_leads_to(dangling_path, "../targets/made.txt"));
    CHECK(test_file_equals(path_join(targets, string_literal("made.txt"), &files.arena), old_text));
    CHECK(test_directory_entry_count(links) == 5 && test_directory_entry_count(targets) == 2);

    // Links that lead to nothing a file can be saved as.
    CHECK(symlink("loop-b", test_c_string(path_join(links, string_literal("loop-a"), &files.arena))) == 0);
    CHECK(symlink("loop-a", test_c_string(path_join(links, string_literal("loop-b"), &files.arena))) == 0);
    CHECK(symlink("../targets/", test_c_string(path_join(links, string_literal("to-directory"), &files.arena))) == 0);
    CHECK(symlink("../missing/file.txt", test_c_string(path_join(links, string_literal("to-missing"), &files.arena))) == 0);
    CHECK(symlink("", test_c_string(path_join(links, string_literal("to-nothing"), &files.arena))) != 0 || true);
    outcome.has_changed_owner = true;
    CHECK(save_bytes(path_join(links, string_literal("loop-a"), &files.arena), old_text, {}, &outcome) ==
          FileResult::SystemError);
    CHECK(outcome_is_empty(&outcome));
    CHECK(save_bytes(path_join(links, string_literal("to-directory"), &files.arena), old_text, {}, &outcome) ==
          FileResult::IsDirectory);
    CHECK(save_bytes(path_join(links, string_literal("directory"), &files.arena), old_text, {}, &outcome) ==
          FileResult::IsDirectory);
    CHECK(save_bytes(path_join(links, string_literal("to-missing"), &files.arena), old_text, {}, &outcome) ==
          FileResult::NotFound);
    CHECK(test_directory_entry_count(targets) == 2 && temporary_file_count(&files, links) == 0);

    CHECK(test_directory_entry_count(files.user_directory) == 0);
    test_files_end(&files);
}

struct NameCase {
    const char *unit;
    uint32_t unit_count;
    const char *suffix;
};

// What a file name of any length is cut to in the name of the temporary file, worked out without
// the function that file_save uses: a byte that continues a code point is never the first to go.
static String temporary_name_rest_expected(String name) {
    if (name.size <= 200) return name;
    uint64_t size = 200;
    while (size > 0 && (name.data[size] & 0xC0) == 0x80) size -= 1;
    while (size > 0 && (name.data[size - 1] == '.' || name.data[size - 1] == ' ')) size -= 1;
    return {name.data, size};
}

static void test_save_temporary_names() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    static const NameCase CASES[] = {
        {"n", 255, ""}, // as long as a name can be
        {"\xE6\x97\xA5", 85, ""}, // 255 bytes of three-byte code points: the 200th byte is inside one
        {"\xF0\x9F\x98\x80", 63, "abc"}, // four-byte code points, one of which ends at byte 200
        {"\xC3\xA4", 127, "x"}, // two-byte code points
        {"a\xCC\x88", 85, ""}, // a letter and a combining mark, cut between the two
        {"short", 1, ".txt"},
        {"a", 200, ""}, // exactly the limit is not cut
        {"a", 199, "."}, // and keeps the dot it ends with
        {"a", 199, ".b"}, // cut behind a dot, which goes too
        {"a", 197, " . b"},
    };
    String old_text = string_literal("old\n");
    String new_text = string_literal("new text\n");
    uint64_t arena_used_size = files.arena.used_size;
    uint32_t private_mode_count = 0;

    for (uint32_t case_index = 0; case_index < sizeof(CASES) / sizeof(CASES[0]); case_index += 1) {
        uint64_t failure_count_before = test_failure_count;
        arena_rewind(&files.arena, arena_used_size);
        const NameCase *name_case = &CASES[case_index];
        StringBuilder name_builder = string_builder_create(NAME_MAX + 1, &files.arena);
        for (uint32_t index = 0; index < name_case->unit_count; index += 1) {
            string_builder_append(&name_builder, string_from_c_string(name_case->unit));
        }
        string_builder_append(&name_builder, string_from_c_string(name_case->suffix));
        name_builder.data[name_builder.size] = 0;
        String name = string_builder_string(&name_builder);
        CHECK(!name_builder.is_truncated && name.size <= NAME_MAX && test_utf8_is_valid(name));
        String path = path_join(files.directory, name, &files.arena);
        String expected_rest = temporary_name_rest_expected(name);
        CHECK(test_utf8_is_valid(expected_rest) && expected_rest.size <= 200);

        // Every other case replaces a file, which makes the temporary file private until it takes over.
        bool is_replacing = case_index % 2 == 0;
        Piece piece;
        DocumentSnapshot snapshot = test_snapshot_of_bytes(new_text, &piece);
        FileIdentity old_identity = {};
        if (is_replacing) {
            CHECK(test_file_write(path, old_text));
            CHECK(chmod(test_c_string(path), 0664) == 0);
            old_identity = test_identity(path);
        }
        FileSaveRequest request = test_save_request(path, &snapshot, old_identity);
        FileSaveOutcome outcome = {};
        CHECK(file_save(&request, &outcome, nullptr) == FileResult::Ok);
        CHECK(test_file_equals(path, new_text) && test_directory_entry_count(files.directory) == 1);
        uint64_t operation_count = file_fault_operation_count.load();
        CHECK(operation_count > 5 && operation_count < 100);

        // A save that dies leaves its temporary file where it is, which is the way to see its name.
        uint32_t seen_count = 0;
        for (uint64_t operation_index = 0; operation_index < operation_count; operation_index += 1) {
            test_directory_empty(files.directory);
            old_identity = {};
            if (is_replacing) {
                CHECK(test_file_write(path, old_text));
                CHECK(chmod(test_c_string(path), 0664) == 0);
                old_identity = test_identity(path);
            }
            request.expected_identity = old_identity;
            TestChildOutcome child = test_save_in_child(&request, operation_index);
            CHECK(child.is_killed);
            String temporary_name;
            uint32_t temporary_count = test_directory_find(&files, files.directory, TEMPORARY_NAME_PREFIX, &temporary_name);
            CHECK(temporary_count <= 1);
            if (temporary_count != 1) continue;
            seen_count += 1;
            uint64_t prefix_size = sizeof(TEMPORARY_NAME_PREFIX) - 1;
            CHECK(temporary_name.size == prefix_size + 9 + expected_rest.size && temporary_name.size <= NAME_MAX);
            bool has_digits = temporary_name.size >= prefix_size + 9 && temporary_name.data[prefix_size + 8] == '-';
            for (uint64_t offset = prefix_size; has_digits && offset < prefix_size + 8; offset += 1) {
                uint8_t digit = temporary_name.data[offset];
                has_digits = (digit >= '0' && digit <= '9') || (digit >= 'A' && digit <= 'F');
            }
            CHECK(has_digits);
            CHECK(string_equals(string_slice(temporary_name, prefix_size + 9, temporary_name.size), expected_rest));
            struct stat status;
            String temporary_path = path_join(files.directory, temporary_name, &files.arena);
            CHECK(lstat(test_c_string(temporary_path), &status) == 0 && S_ISREG(status.st_mode));
            uint32_t mode = status.st_mode & 07777;
            if (is_replacing) {
                // Private, or already what the old file was; and the old file itself once the two are swapped.
                CHECK(mode == 0600 || mode == 0664);
                private_mode_count += mode == 0600 ? 1 : 0;
            } else {
                CHECK(mode == (0666 & ~process_file_mode_mask()));
            }
        }
        CHECK(seen_count > 3);
        test_directory_empty(files.directory);
        if (test_failure_count != failure_count_before) {
            fprintf(stderr, "  name of %u times '%s' and '%s'\n", name_case->unit_count, name_case->unit, name_case->suffix);
        }
    }
    CHECK(private_mode_count > 5);

    test_files_end(&files);
}

static uint32_t directory_entry_count_with_suffix(String path, const char *suffix) {
    DIR *directory = opendir(test_c_string(path));
    if (directory == nullptr) return 0;
    uint64_t suffix_size = strlen(suffix);
    uint32_t count = 0;
    for (struct dirent *entry = readdir(directory); entry != nullptr; entry = readdir(directory)) {
        uint64_t name_size = entry->d_namlen;
        if (name_size >= suffix_size && strcmp(entry->d_name + name_size - suffix_size, suffix) == 0) count += 1;
    }
    closedir(directory);
    return count;
}

// What file_recovery_list reports, in the arena of the test. A few empty recoveries follow the
// listed ones, so that a test that expects more than there are reports that and does not crash.
static uint32_t recovery_list(TestFiles *files, FileRecovery **recoveries) {
    uint32_t count = 0;
    FileRecovery *listed = nullptr;
    CHECK(file_recovery_list(UINT32_MAX, &files->arena, &listed, &count) == FileResult::Ok);
    FileRecovery *padded = arena_allocate_array<FileRecovery>(&files->arena, (uint64_t)count + 4);
    ASSERT(padded != nullptr);
    if (count > 0) memcpy(padded, listed, count * sizeof(FileRecovery));
    *recoveries = padded;
    return count;
}

static void recovery_discard_all(TestFiles *files) {
    FileRecovery *recoveries = nullptr;
    uint32_t count = recovery_list(files, &recoveries);
    for (uint32_t index = 0; index < count; index += 1) file_recovery_discard(recoveries[index].recovery_path);
}

enum struct DamagedFile : uint8_t {
    Temporary,
    RecoveryContent,
    Document,
};

// What is read back is not what was written. No test can make a disk lie, so another thread writes
// into the file between the writing and the reading.
static void test_save_verify_failed() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    String path = test_path(&files, "document.txt");
    String link_path = test_path(&files, "second-name.txt");
    String recovery_directory = test_user_path(&files, "state/recovery");
    String old_text = string_literal("the old text\n");
    uint64_t size = (memory_is_guarded() ? 12ull : 24ull) << 20;
    Piece piece;
    uint8_t *memory = nullptr;
    DocumentSnapshot snapshot = large_snapshot_create(size, 'n', &piece, &memory);
    String new_text = {memory, size};

    // The byte is damaged once the save has written it, which is when it has moved more than
    // trigger_done_size bytes, and in time when it has moved less than window_end_done_size after.
    struct VerifyCase {
        const char *name;
        bool has_old_file;
        bool is_in_place;
        DamagedFile damaged_file;
        uint64_t damaged_offset;
        uint64_t trigger_done_size;
        uint64_t window_end_done_size;
        FileResult expected_result;
    };
    const VerifyCase cases[] = {
        {"replacement, first byte", true, false, DamagedFile::Temporary, 0, 0, size, FileResult::VerifyFailed},
        {"replacement, a byte in the middle", true, false, DamagedFile::Temporary, size / 2 + 7, size / 2 + 7, size,
         FileResult::VerifyFailed},
        {"replacement, a byte behind the end", true, false, DamagedFile::Temporary, size, 0, size, FileResult::VerifyFailed},
        {"new file, first byte", false, false, DamagedFile::Temporary, 0, 0, size, FileResult::VerifyFailed},
        {"in place, first byte of the recovery file", true, true, DamagedFile::RecoveryContent, 0, 0, size,
         FileResult::VerifyFailed},
        {"in place, a byte behind the end of the recovery file", true, true, DamagedFile::RecoveryContent, size, 0, size,
         FileResult::VerifyFailed},
        {"in place, first byte of the file", true, true, DamagedFile::Document, 0, 2 * size, 3 * size,
         FileResult::InPlaceRewriteIncomplete},
        {"in place, a byte in the middle of the file", true, true, DamagedFile::Document, size / 2 + 7,
         2 * size + size / 2 + 7, 3 * size, FileResult::InPlaceRewriteIncomplete},
    };
    for (uint32_t case_index = 0; case_index < sizeof(cases) / sizeof(cases[0]); case_index += 1) {
        uint64_t failure_count_before = test_failure_count;
        const VerifyCase *verify_case = &cases[case_index];
        bool has_met_the_window = false;
        for (uint32_t run_index = 0; run_index < DISTURBED_RUN_LIMIT && !has_met_the_window; run_index += 1) {
            recovery_discard_all(&files);
            test_directory_empty(files.directory);
            FileIdentity old_identity = {};
            if (verify_case->has_old_file) {
                CHECK(test_file_write(path, old_text));
                if (verify_case->is_in_place) CHECK(link(test_c_string(path), test_c_string(link_path)) == 0);
                old_identity = test_identity(path);
            }

            JobControl control = {};
            SaveDisturber disturber = {};
            disturber.control = &control;
            disturber.kind = DisturbanceKind::Damage;
            disturber.trigger_done_size = verify_case->trigger_done_size;
            disturber.damaged_offset = verify_case->damaged_offset;
            disturber.damaged_directory =
                verify_case->damaged_file == DamagedFile::RecoveryContent ? recovery_directory : files.directory;
            disturber.damaged_name_prefix = "";
            disturber.damaged_name_suffix = "";
            if (verify_case->damaged_file == DamagedFile::Temporary) disturber.damaged_name_prefix = TEMPORARY_NAME_PREFIX;
            if (verify_case->damaged_file == DamagedFile::RecoveryContent) disturber.damaged_name_suffix = ".content";
            if (verify_case->damaged_file == DamagedFile::Document) disturber.damaged_name_prefix = "document.txt";
            pthread_t thread;
            save_disturber_start(&disturber, &thread);
            FileSaveRequest request = test_save_request(path, &snapshot, old_identity);
            request.should_rewrite_in_place = verify_case->is_in_place;
            FileSaveOutcome outcome = {};
            outcome.has_changed_owner = true;
            FileResult result = file_save(&request, &outcome, &control);
            save_disturber_stop(&disturber, thread);
            if (!disturber.has_acted.load() || disturber.has_failed.load() ||
                disturber.done_size_after_action.load() >= verify_case->window_end_done_size) {
                continue;
            }
            has_met_the_window = true;

            CHECK(result == verify_case->expected_result);
            CHECK(temporary_file_count(&files, files.directory) == 0);
            FileIdentity identity_now = test_identity(path);
            uint32_t expected_entry_count = (verify_case->has_old_file ? 1u : 0u) + (verify_case->is_in_place ? 1u : 0u);
            CHECK(test_directory_entry_count(files.directory) == expected_entry_count);
            FileRecovery *recoveries = nullptr;
            if (result == FileResult::VerifyFailed) {
                // The file that failed the comparison never came near the path.
                CHECK(outcome_is_empty(&outcome));
                CHECK(test_identity_is_exactly(&identity_now, &old_identity));
                if (verify_case->has_old_file) CHECK(test_file_equals(path, old_text));
                if (verify_case->is_in_place) {
                    CHECK(test_directory_entry_count(recovery_directory) == 0);
                    CHECK(recovery_list(&files, &recoveries) == 0);
                } else {
                    CHECK(test_directory_entry_count(files.user_directory) == 0);
                }
            } else if (result == FileResult::InPlaceRewriteIncomplete) {
                // The file is the damaged one, and what was meant is in the recovery file.
                CHECK(test_identity_is_exactly(&outcome.identity, &identity_now));
                CHECK(identity_now.size == size && identity_now.inode == old_identity.inode);
                CHECK(!test_file_equals(path, new_text) && !test_file_equals(path, old_text));
                CHECK(recovery_list(&files, &recoveries) == 1);
                CHECK(string_equals(recoveries[0].path, path));
                CHECK(test_file_equals(recoveries[0].recovery_path, new_text));

                // What the application does with it: save once more, then let go of the recovery.
                request.expected_identity = outcome.identity;
                CHECK(file_save(&request, &outcome, nullptr) == FileResult::Ok);
                CHECK(test_file_equals(path, new_text) && test_file_equals(link_path, new_text));
                CHECK(recovery_list(&files, &recoveries) == 1);
                file_recovery_discard(recoveries[0].recovery_path);
                CHECK(recovery_list(&files, &recoveries) == 0);
                CHECK(test_directory_entry_count(recovery_directory) == 0);
            }
        }
        CHECK(has_met_the_window);
        if (test_failure_count != failure_count_before) fprintf(stderr, "  damaged: %s\n", verify_case->name);
    }

    memory_release(memory, size);
    test_files_end(&files);
}

// A file with two names, which only an in-place rewrite can save.
struct LinkedFile {
    String path;
    String link_path;
    String old_text;
    FileIdentity old_identity;
};

static void linked_file_reset(LinkedFile *file) {
    unlink(test_c_string(file->path));
    unlink(test_c_string(file->link_path));
    CHECK(test_file_write(file->path, file->old_text));
    CHECK(link(test_c_string(file->path), test_c_string(file->link_path)) == 0);
    file->old_identity = test_identity(file->path);
}

// A name in the recovery directory as file_save makes it: 16 hexadecimal digits and a suffix.
static String recovery_entry_path(TestFiles *files, const char *name) {
    return path_join(test_user_path(files, "state/recovery"), string_from_c_string(name), &files->arena);
}

// The record of the path that belongs to the recovery file "<id>.content".
static String recovery_record_path(TestFiles *files, String recovery_path) {
    StringBuilder builder = string_builder_create(recovery_path.size, &files->arena);
    string_builder_append(&builder, string_slice(recovery_path, 0, recovery_path.size - string_literal(".content").size));
    string_builder_append(&builder, string_literal(".path"));
    return string_copy(string_builder_string(&builder), &files->arena);
}

static void test_recovery_list_and_discard() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    String recovery_directory = test_user_path(&files, "state/recovery");
    uint64_t seed = 0x5EC0FE12;
    LinkedFile file = {};
    file.path = test_path(&files, "document.txt");
    file.link_path = test_path(&files, "second-name.txt");
    // More than one write each, so that a rewrite can die between two of them.
    file.old_text = test_random_text(&files.arena, 1000000, false, &seed).utf8;
    String new_text = test_random_text(&files.arena, 800000, false, &seed).utf8;
    constexpr uint64_t FIRST_WRITE_SIZE = 1ull << 20;
    CHECK(new_text.size > FIRST_WRITE_SIZE && new_text.size < file.old_text.size);
    Piece piece;
    DocumentSnapshot snapshot = test_snapshot_of_bytes(new_text, &piece);
    FileRecovery *recoveries = nullptr;
    uint32_t recovery_count = 7;

    // Nothing to list, and listing makes nothing.
    CHECK(file_recovery_list(10, &files.arena, &recoveries, &recovery_count) == FileResult::Ok);
    CHECK(recovery_count == 0 && test_directory_entry_count(files.user_directory) == 0);

    // The first operation whose failure leaves a rewrite unfinished is the first write to the file.
    uint64_t first_write_index = UINT64_MAX;
    for (uint64_t operation_index = 0; operation_index < 200 && first_write_index == UINT64_MAX; operation_index += 1) {
        linked_file_reset(&file);
        FileSaveRequest request = test_save_request(file.path, &snapshot, file.old_identity);
        request.should_rewrite_in_place = true;
        FileSaveOutcome outcome = {};
        file_fault = {FileFaultKind::Fail, operation_index};
        FileResult result = file_save(&request, &outcome, nullptr);
        file_fault = {};
        if (result != FileResult::InPlaceRewriteIncomplete) {
            CHECK(recovery_list(&files, &recoveries) == 0);
            continue;
        }
        first_write_index = operation_index;
        // That write was not made: the file is the old one, and still the recovery is offered.
        CHECK(test_file_equals(file.path, file.old_text));
        FileIdentity identity_now = test_identity(file.path);
        CHECK(test_identity_is_exactly(&outcome.identity, &identity_now));
        CHECK(recovery_list(&files, &recoveries) == 1);
        if (recovery_list(&files, &recoveries) == 1) {
            CHECK(string_equals(recoveries[0].path, file.path) && test_file_equals(recoveries[0].recovery_path, new_text));
            file_recovery_discard(recoveries[0].recovery_path);
        }
        CHECK(test_directory_entry_count(recovery_directory) == 0);
    }
    CHECK(first_write_index != UINT64_MAX);

    // A rewrite that dies after its first write leaves a file that begins as the new one and ends
    // as the old one.
    linked_file_reset(&file);
    FileSaveRequest request = test_save_request(file.path, &snapshot, file.old_identity);
    request.should_rewrite_in_place = true;
    TestChildOutcome child = test_save_in_child(&request, first_write_index + 1);
    CHECK(child.is_killed);
    uint8_t *mixture = arena_allocate(&files.arena, file.old_text.size, 1);
    memcpy(mixture, file.old_text.data, file.old_text.size);
    memcpy(mixture, new_text.data, FIRST_WRITE_SIZE);
    CHECK(test_file_equals(file.path, {mixture, file.old_text.size}));
    CHECK(test_file_equals(file.link_path, {mixture, file.old_text.size}));
    CHECK(test_identity(file.path).inode == file.old_identity.inode);

    CHECK(recovery_list(&files, &recoveries) == 1);
    CHECK(string_equals(recoveries[0].path, file.path));
    CHECK(test_file_equals(recoveries[0].recovery_path, new_text));
    String first_recovery_path = recoveries[0].recovery_path;
    // The recovery file is "<16 hexadecimal digits>.content" in the recovery directory of the user's state.
    CHECK(path_is_inside(recovery_directory, first_recovery_path));
    CHECK(first_recovery_path.size == recovery_directory.size + 1 + 16 + 8 &&
          string_ends_with(first_recovery_path, string_literal(".content")));
    String record_path = recovery_record_path(&files, first_recovery_path);
    CHECK(test_file_equals(record_path, file.path));
    struct stat status;
    CHECK(stat(test_c_string(first_recovery_path), &status) == 0 && (status.st_mode & 07777) == 0600);
    CHECK(stat(test_c_string(recovery_directory), &status) == 0 &&
          (status.st_mode & 07777) == (0700 & ~process_file_mode_mask()));
    CHECK(test_directory_entry_count(recovery_directory) == 2);
    // Listing takes nothing away.
    CHECK(recovery_list(&files, &recoveries) == 1 && test_directory_entry_count(recovery_directory) == 2);

    // A second one, of a file that was named relative to the working directory, which died before
    // it wrote to the file at all.
    LinkedFile other_file = {};
    other_file.path = test_path(&files, "other.txt");
    other_file.link_path = test_path(&files, "other-name.txt");
    other_file.old_text = string_literal("the old text of the other file\n");
    linked_file_reset(&other_file);
    char working_directory[PATH_MAX];
    CHECK(getcwd(working_directory, sizeof(working_directory)) != nullptr);
    CHECK(chdir(test_c_string(files.directory)) == 0);
    request = test_save_request(string_literal("other.txt"), &snapshot, other_file.old_identity);
    request.should_rewrite_in_place = true;
    child = test_save_in_child(&request, first_write_index);
    CHECK(chdir(working_directory) == 0);
    CHECK(child.is_killed && test_file_equals(other_file.path, other_file.old_text));
    CHECK(recovery_list(&files, &recoveries) == 2);
    uint32_t other_index = string_equals(recoveries[0].path, file.path) ? 1 : 0;
    CHECK(string_equals(recoveries[1 - other_index].path, file.path));
    CHECK(string_equals(recoveries[other_index].path, other_file.path));
    CHECK(test_file_equals(recoveries[other_index].recovery_path, new_text));
    CHECK(!string_equals(recoveries[0].recovery_path, recoveries[1].recovery_path));
    String other_recovery_path = recoveries[other_index].recovery_path;

    // The limit of the caller, and an arena that is too small for the list or for the paths.
    CHECK(file_recovery_list(1, &files.arena, &recoveries, &recovery_count) == FileResult::Ok && recovery_count == 1);
    CHECK(file_recovery_list(0, &files.arena, &recoveries, &recovery_count) == FileResult::Ok && recovery_count == 0);
    for (uint64_t room_size = 0; room_size <= 2 * sizeof(FileRecovery) + 16; room_size += sizeof(FileRecovery) + 8) {
        Arena small_arena = arena_create(1);
        CHECK(arena_allocate(&small_arena, small_arena.reserved_size - room_size, 1) != nullptr);
        uint64_t used_size = small_arena.used_size;
        recovery_count = 7;
        CHECK(file_recovery_list(10, &small_arena, &recoveries, &recovery_count) == FileResult::ArenaFull);
        CHECK(recovery_count == 0 && recoveries == nullptr && small_arena.used_size == used_size);
        arena_destroy(&small_arena);
    }
    CHECK(recovery_list(&files, &recoveries) == 2 && test_directory_entry_count(recovery_directory) == 4);

    // What is not a recovery file is not discarded, wherever it is and whatever it is called.
    String notes_path = recovery_entry_path(&files, "notes.txt");
    String lower_case_path = recovery_entry_path(&files, "0123456789abcdef.content");
    CHECK(test_file_write(notes_path, string_literal("notes\n")) &&
          test_file_write(lower_case_path, string_literal("content\n")));
    file_recovery_discard(file.path);
    file_recovery_discard(notes_path);
    file_recovery_discard(lower_case_path);
    file_recovery_discard(recovery_directory);
    file_recovery_discard({});
    file_recovery_discard(string_literal("a\0b"));
    String outside_path = path_join(recovery_directory, string_literal("../../0123456789ABCDEF.content"), &files.arena);
    CHECK(test_file_write(test_user_path(&files, "0123456789ABCDEF.content"), string_literal("outside\n")));
    file_recovery_discard(outside_path);
    CHECK(test_path_exists(file.path) && test_path_exists(notes_path) && test_path_exists(lower_case_path));
    CHECK(test_path_exists(test_user_path(&files, "0123456789ABCDEF.content")));
    CHECK(recovery_list(&files, &recoveries) == 2 && test_directory_entry_count(recovery_directory) == 6);
    CHECK(unlink(test_c_string(test_user_path(&files, "0123456789ABCDEF.content"))) == 0);

    // What the application does with a recovery: read it, save it, discard it.
    String recovered = {};
    CHECK(file_read_all(first_recovery_path, NO_SIZE_LIMIT, &files.arena, &recovered) == FileResult::Ok);
    CHECK(string_equals(recovered, new_text));
    Piece recovered_piece;
    DocumentSnapshot recovered_snapshot = test_snapshot_of_bytes(recovered, &recovered_piece);
    request = test_save_request(file.path, &recovered_snapshot, {});
    request.should_rewrite_in_place = true;
    request.should_overwrite_changed_file = true;
    FileSaveOutcome outcome = {};
    CHECK(file_save(&request, &outcome, nullptr) == FileResult::Ok);
    CHECK(test_file_equals(file.path, new_text) && test_file_equals(file.link_path, new_text));
    CHECK(recovery_list(&files, &recoveries) == 2);
    file_recovery_discard(first_recovery_path);
    CHECK(!test_path_exists(first_recovery_path) && !test_path_exists(record_path));
    CHECK(recovery_list(&files, &recoveries) == 1 && string_equals(recoveries[0].recovery_path, other_recovery_path));
    // Discarding twice is discarding once.
    file_recovery_discard(first_recovery_path);
    file_recovery_discard(other_recovery_path);
    CHECK(recovery_list(&files, &recoveries) == 0 && test_directory_entry_count(recovery_directory) == 2);
    CHECK(test_file_equals(other_file.path, other_file.old_text) && test_file_equals(file.path, new_text));

    // What a rewrite leaves when it dies while it makes or removes its recovery files is removed
    // by listing, apart from content: a content file without a record of its path holds text of
    // the user, and stays until the listing of a start sets it aside (file_document_recovery_list,
    // test_file_document_recovery). What might still be somebody's content stays as well.
    String record = file.path;
    CHECK(test_file_write(recovery_entry_path(&files, "00000000000000A1.content"), new_text));
    CHECK(test_file_write(recovery_entry_path(&files, "00000000000000A2.path"), record));
    CHECK(test_file_write(recovery_entry_path(&files, "00000000000000A3.path.partial"), string_literal("/half a pa")));
    CHECK(test_file_write(recovery_entry_path(&files, "00000000000000A4.content"), new_text));
    CHECK(test_file_write(recovery_entry_path(&files, "00000000000000A4.path.partial"), record));
    // A record that names no file: nothing to offer, and nothing that is known to be useless.
    CHECK(test_file_write(recovery_entry_path(&files, "00000000000000A5.content"), new_text));
    CHECK(test_file_write(recovery_entry_path(&files, "00000000000000A5.path"), {}));
    CHECK(test_file_write(recovery_entry_path(&files, "00000000000000A6.content"), new_text));
    CHECK(test_file_write(recovery_entry_path(&files, "00000000000000A6.path"), string_literal("/a\0b")));
    // Names that only resemble those of recovery files.
    CHECK(test_file_write(recovery_entry_path(&files, "00000000000000A7.content.bak"), new_text));
    CHECK(test_file_write(recovery_entry_path(&files, "A8.content"), new_text));
    CHECK(test_file_write(recovery_entry_path(&files, "00000000000000A9.pathology"), record));
    // A link and a directory where a content file would be.
    CHECK(symlink(test_c_string(other_file.path), test_c_string(recovery_entry_path(&files, "00000000000000AA.content"))) ==
          0);
    CHECK(test_file_write(recovery_entry_path(&files, "00000000000000AA.path"), record));
    CHECK(mkdir(test_c_string(recovery_entry_path(&files, "00000000000000AB.content")), 0700) == 0);
    CHECK(test_file_write(recovery_entry_path(&files, "00000000000000AB.path"), record));
    // A complete recovery whose content file is locked, as a rewrite that is still running holds it.
    String locked_path = recovery_entry_path(&files, "00000000000000AC.content");
    CHECK(test_file_write(locked_path, new_text));
    CHECK(test_file_write(recovery_entry_path(&files, "00000000000000AC.path"), record));
    int32_t locked_descriptor = open(test_c_string(locked_path), O_RDWR | O_EXLOCK | O_NONBLOCK);
    CHECK(locked_descriptor >= 0);
    // And one that is locked before its record exists, as a rewrite in step b holds it.
    String early_path = recovery_entry_path(&files, "00000000000000AD.content");
    CHECK(test_file_write(early_path, new_text));
    int32_t early_descriptor = open(test_c_string(early_path), O_RDWR | O_EXLOCK | O_NONBLOCK);
    CHECK(early_descriptor >= 0);

    CHECK(recovery_list(&files, &recoveries) == 0);
    const char *removed_names[] = {"00000000000000A2.path", "00000000000000A3.path.partial"};
    const char *kept_names[] = {"00000000000000A1.content",
                                "00000000000000A4.content",
                                "00000000000000A4.path.partial",
                                "notes.txt",
                                "0123456789abcdef.content",
                                "00000000000000A5.content",
                                "00000000000000A5.path",
                                "00000000000000A6.content",
                                "00000000000000A6.path",
                                "00000000000000A7.content.bak",
                                "A8.content",
                                "00000000000000A9.pathology",
                                "00000000000000AA.content",
                                "00000000000000AA.path",
                                "00000000000000AB.content",
                                "00000000000000AB.path",
                                "00000000000000AC.content",
                                "00000000000000AC.path",
                                "00000000000000AD.content"};
    for (uint32_t index = 0; index < sizeof(removed_names) / sizeof(removed_names[0]); index += 1) {
        uint64_t failure_count_before = test_failure_count;
        CHECK(!test_path_exists(recovery_entry_path(&files, removed_names[index])));
        if (test_failure_count != failure_count_before) fprintf(stderr, "  not removed: %s\n", removed_names[index]);
    }
    for (uint32_t index = 0; index < sizeof(kept_names) / sizeof(kept_names[0]); index += 1) {
        uint64_t failure_count_before = test_failure_count;
        CHECK(test_path_exists(recovery_entry_path(&files, kept_names[index])));
        if (test_failure_count != failure_count_before) fprintf(stderr, "  not kept: %s\n", kept_names[index]);
    }
    CHECK(test_directory_entry_count(recovery_directory) == sizeof(kept_names) / sizeof(kept_names[0]));
    CHECK(test_file_equals(other_file.path, other_file.old_text));

    // A locked recovery is not discarded either. Once the lock is gone it is a recovery like any other.
    file_recovery_discard(locked_path);
    file_recovery_discard(early_path);
    CHECK(test_path_exists(locked_path) && test_path_exists(early_path));
    close(locked_descriptor);
    close(early_descriptor);
    CHECK(recovery_list(&files, &recoveries) == 1);
    CHECK(string_equals(recoveries[0].recovery_path, locked_path) && string_equals(recoveries[0].path, file.path));
    CHECK(test_path_exists(early_path));
    file_recovery_discard(locked_path);
    CHECK(!test_path_exists(locked_path) && !test_path_exists(recovery_entry_path(&files, "00000000000000AC.path")));
    CHECK(recovery_list(&files, &recoveries) == 0);

    if (geteuid() != 0) {
        // A recovery directory that cannot be read is an error, not an empty list.
        CHECK(chmod(test_c_string(recovery_directory), 0) == 0);
        recovery_count = 7;
        CHECK(file_recovery_list(10, &files.arena, &recoveries, &recovery_count) == FileResult::AccessDenied);
        CHECK(recovery_count == 0);
        CHECK(chmod(test_c_string(recovery_directory), 0700) == 0);
    }

    test_files_end(&files);
}

struct SaveThread {
    const FileSaveRequest *request;
    JobControl *control;
    FileSaveOutcome outcome;
    FileResult result;
    std::atomic<bool> is_finished;
};

static void *save_thread_run(void *argument) {
    SaveThread *save_thread = (SaveThread *)argument;
    save_thread->result = file_save(save_thread->request, &save_thread->outcome, save_thread->control);
    save_thread->is_finished.store(true);
    return nullptr;
}

// The recovery files of a rewrite that is under way are neither offered nor swept.
static void test_recovery_of_running_rewrite() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    String recovery_directory = test_user_path(&files, "state/recovery");
    LinkedFile file = {};
    file.path = test_path(&files, "document.txt");
    file.link_path = test_path(&files, "second-name.txt");
    file.old_text = string_literal("the old text\n");
    uint64_t size = (memory_is_guarded() ? 12ull : 24ull) << 20;
    Piece piece;
    uint8_t *memory = nullptr;
    DocumentSnapshot snapshot = large_snapshot_create(size, 'n', &piece, &memory);

    // While the recovery file is written, and while the file itself is.
    const uint64_t trigger_done_sizes[2] = {0, 2 * size};
    for (uint32_t phase_index = 0; phase_index < 2; phase_index += 1) {
        bool has_met_the_window = false;
        for (uint32_t run_index = 0; run_index < DISTURBED_RUN_LIMIT && !has_met_the_window; run_index += 1) {
            linked_file_reset(&file);
            JobControl control = {};
            FileSaveRequest request = test_save_request(file.path, &snapshot, file.old_identity);
            request.should_rewrite_in_place = true;
            SaveThread save_thread = {};
            save_thread.request = &request;
            save_thread.control = &control;
            pthread_t thread;
            int32_t thread_result = pthread_create(&thread, nullptr, save_thread_run, &save_thread);
            ASSERT(thread_result == 0);
            while (!save_thread.is_finished.load() && control.done_size.load() <= trigger_done_sizes[phase_index]) {}
            FileRecovery *recoveries = nullptr;
            uint32_t recovery_count = recovery_list(&files, &recoveries);
            uint32_t content_count = directory_entry_count_with_suffix(recovery_directory, ".content");
            // Only when the rewrite was still at work after both is it known to have been at work during both.
            bool was_running = !save_thread.is_finished.load() && control.done_size.load() < 4 * size;
            pthread_join(thread, nullptr);
            CHECK(save_thread.result == FileResult::Ok);
            CHECK(test_file_equals(file.path, {memory, size}) && test_file_equals(file.link_path, {memory, size}));
            if (was_running) {
                has_met_the_window = true;
                CHECK(recovery_count == 0 && content_count == 1);
            }
            CHECK(recovery_list(&files, &recoveries) == 0 && test_directory_entry_count(recovery_directory) == 0);
        }
        CHECK(has_met_the_window);
    }

    memory_release(memory, size);
    test_files_end(&files);
}

static void test_write_all() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    uint64_t seed = 0x3217EA11;
    String small_content = string_literal("{\"theme\": \"dark\"}\n");
    String large_content = test_random_bytes(&files.arena, (3ull << 20) + 12345, &seed);
    String read_content = {};

    // A new file in a directory that exists.
    String path = test_path(&files, "settings.json");
    CHECK(file_write_all(path, small_content) == FileResult::Ok);
    CHECK(test_file_equals(path, small_content));
    CHECK((test_identity(path).mode & 07777) == (0666 & ~process_file_mode_mask()));
    CHECK(test_directory_entry_count(files.directory) == 1);
    CHECK(file_fault_operation_count.load() > 5 && file_fault_operation_count.load() < 40);

    // Replacing it keeps its permission bits and nothing else.
    CHECK(chmod(test_c_string(path), 04750) == 0);
    CHECK(setxattr(test_c_string(path), "user.comment", "old", 3, 0, 0) == 0);
    FileIdentity old_identity = test_identity(path);
    CHECK(file_write_all(path, large_content) == FileResult::Ok);
    CHECK(test_file_equals(path, large_content));
    FileIdentity identity_now = test_identity(path);
    CHECK(identity_now.inode != old_identity.inode && (identity_now.mode & 07777) == 0750);
    CHECK(getxattr(test_c_string(path), "user.comment", nullptr, 0, 0, 0) == -1);
    CHECK(file_read_all(path, NO_SIZE_LIMIT, &files.arena, &read_content) == FileResult::Ok &&
          string_equals(read_content, large_content));
    CHECK(file_write_all(path, {}) == FileResult::Ok);
    CHECK(test_file_equals(path, {}) && (test_identity(path).mode & 07777) == 0750);
    CHECK(test_directory_entry_count(files.directory) == 1);

    // Directories on the way that are missing are made.
    String deep_path = test_path(&files, "made/on/the/way/state.json");
    CHECK(file_write_all(deep_path, small_content) == FileResult::Ok);
    CHECK(test_file_equals(deep_path, small_content));
    struct stat status;
    CHECK(stat(test_c_string(test_path(&files, "made/on")), &status) == 0 && S_ISDIR(status.st_mode));
    CHECK((status.st_mode & 07777) == (0777 & ~process_file_mode_mask()));
    CHECK(test_directory_entry_count(test_path(&files, "made/on/the/way")) == 1);
    // One more level, and nothing new where all of them exist.
    CHECK(file_write_all(test_path(&files, "made/on/the/way/and/further.json"), small_content) == FileResult::Ok);
    CHECK(file_write_all(deep_path, large_content) == FileResult::Ok && test_file_equals(deep_path, large_content));
    CHECK(test_directory_entry_count(test_path(&files, "made/on/the/way")) == 2);

    // A path relative to the working directory.
    char working_directory[PATH_MAX];
    CHECK(getcwd(working_directory, sizeof(working_directory)) != nullptr);
    CHECK(chdir(test_c_string(files.directory)) == 0);
    CHECK(file_write_all(string_literal("relative.json"), small_content) == FileResult::Ok);
    CHECK(file_write_all(string_literal("relative/directory/file.json"), small_content) == FileResult::Ok);
    CHECK(chdir(working_directory) == 0);
    CHECK(test_file_equals(test_path(&files, "relative.json"), small_content));
    CHECK(test_file_equals(test_path(&files, "relative/directory/file.json"), small_content));

    // A symbolic link stays, and what it leads to is replaced.
    String link_path = test_path(&files, "link.json");
    CHECK(symlink("made/on/the/way/state.json", test_c_string(link_path)) == 0);
    CHECK(file_write_all(link_path, small_content) == FileResult::Ok);
    CHECK(link_leads_to(link_path, "made/on/the/way/state.json") && test_file_equals(deep_path, small_content));
    String dangling_path = test_path(&files, "dangling.json");
    CHECK(symlink("made/later.json", test_c_string(dangling_path)) == 0);
    CHECK(file_write_all(dangling_path, small_content) == FileResult::Ok);
    CHECK(link_leads_to(dangling_path, "made/later.json") &&
          test_file_equals(test_path(&files, "made/later.json"), small_content));

    // What cannot be written, and what is there afterwards.
    uint32_t entry_count = test_directory_entry_count(files.directory);
    CHECK(file_write_all(files.directory, small_content) == FileResult::IsDirectory);
    CHECK(file_write_all(test_path(&files, "made/on"), small_content) == FileResult::IsDirectory);
    CHECK(file_write_all({}, small_content) != FileResult::Ok);
    CHECK(file_write_all(test_path(&files, "settings.json/below.json"), small_content) != FileResult::Ok);
    CHECK(test_file_equals(path, {}));
    String pipe_path = test_path(&files, "pipe");
    CHECK(mkfifo(test_c_string(pipe_path), 0644) == 0);
    uint64_t start = time_now_nanoseconds();
    CHECK(file_write_all(pipe_path, small_content) == FileResult::NotRegularFile);
    CHECK(test_seconds_since(start) < TEST_PATIENCE_SECONDS);
    CHECK(test_directory_entry_count(files.directory) == entry_count + 1);
    if (geteuid() != 0) {
        String closed_directory = test_path(&files, "closed");
        CHECK(mkdir(test_c_string(closed_directory), 0755) == 0);
        String closed_path = path_join(closed_directory, string_literal("file.json"), &files.arena);
        CHECK(test_file_write(closed_path, small_content));
        CHECK(chmod(test_c_string(closed_directory), 0555) == 0);
        old_identity = test_identity(closed_path);
        CHECK(file_write_all(closed_path, large_content) == FileResult::AccessDenied);
        CHECK(file_write_all(path_join(closed_directory, string_literal("new.json"), &files.arena), large_content) ==
              FileResult::AccessDenied);
        CHECK(file_write_all(path_join(closed_directory, string_literal("new/new.json"), &files.arena), large_content) ==
              FileResult::AccessDenied);
        identity_now = test_identity(closed_path);
        CHECK(test_identity_is_exactly(&identity_now, &old_identity) && test_file_equals(closed_path, small_content));
        CHECK(test_directory_entry_count(closed_directory) == 1);
        CHECK(chmod(test_c_string(closed_directory), 0755) == 0);
    }

    CHECK(test_directory_entry_count(files.user_directory) == 0);
    test_files_end(&files);
}

// The VOL_CAP_INT_ bits that the volume of `path` says it has, asked here and not through file_save.
static uint32_t volume_interfaces(String path) {
    struct VolumeCapabilities {
        uint32_t size;
        vol_capabilities_attr_t capabilities;
    } __attribute__((aligned(4), packed));
    struct attrlist attributes = {};
    attributes.bitmapcount = ATTR_BIT_MAP_COUNT;
    attributes.volattr = ATTR_VOL_INFO | ATTR_VOL_CAPABILITIES;
    VolumeCapabilities volume = {};
    if (getattrlist(test_c_string(path), &attributes, &volume, sizeof(volume), 0) != 0) return 0;
    return volume.capabilities.capabilities[VOL_CAPABILITIES_INTERFACES] &
           volume.capabilities.valid[VOL_CAPABILITIES_INTERFACES];
}

enum struct SaveKind : uint8_t {
    NewFile,
    Replacement,
    InPlaceRewrite,
    WriteAll,
    WriteAllNewDirectories,
};

struct ConsistencyCase {
    const char *name;
    SaveKind kind;
    uint64_t old_code_point_count;
    uint64_t new_code_point_count;
    FileEncoding encoding;
    bool is_in_pieces;
    bool should_overwrite_changed_file;
};

enum struct DocumentState : uint8_t {
    Absent,
    Old,
    New,
    Mixture,
};

static const char SENTINEL_TEXT[] = "a file that no save has any business with\n";

// The files of one consistency case. They are made afresh before every save, so that every save
// meets the same files and makes the same operations.
struct ConsistencyScene {
    TestFiles *files;
    const ConsistencyCase *consistency_case;
    String directory; // holds the sentinel
    String document_directory; // holds the document and, while a save runs, its temporary file
    String made_directory; // WriteAllNewDirectories: the first of the directories the save has to make
    String path;
    String link_path;
    String sentinel_path;
    String state_directory;
    String recovery_directory;
    bool has_old_file;
    bool has_metadata; // the volume keeps permission bits and extended attributes
    String old_bytes;
    String new_bytes; // what the file holds after the save
    DocumentSnapshot snapshot;
    Piece piece;
    FileIdentity old_identity;
    FileIdentity sentinel_identity;
};

static bool save_kind_is_write_all(SaveKind kind) {
    return kind == SaveKind::WriteAll || kind == SaveKind::WriteAllNewDirectories;
}

static void consistency_scene_create(ConsistencyScene *scene, TestFiles *files, const ConsistencyCase *consistency_case,
                                     String directory, bool has_metadata, uint64_t *seed) {
    *scene = {};
    scene->files = files;
    scene->consistency_case = consistency_case;
    scene->directory = directory;
    scene->document_directory = directory;
    if (consistency_case->kind == SaveKind::WriteAllNewDirectories) {
        scene->made_directory = path_join(directory, string_literal("made"), &files->arena);
        scene->document_directory = path_join(directory, string_literal("made/on/the/way"), &files->arena);
    }
    scene->path = path_join(scene->document_directory, string_literal("document.txt"), &files->arena);
    scene->link_path = path_join(directory, string_literal("second-name.txt"), &files->arena);
    scene->sentinel_path = path_join(directory, string_literal("sentinel.txt"), &files->arena);
    scene->state_directory = test_user_path(files, "state");
    scene->recovery_directory = test_user_path(files, "state/recovery");
    scene->has_old_file = consistency_case->old_code_point_count > 0;
    scene->has_metadata = has_metadata;
    scene->old_bytes = test_random_text(&files->arena, consistency_case->old_code_point_count, false, seed).utf8;

    bool is_big_endian = consistency_case->encoding == FileEncoding::Utf16BigEndian;
    TestText new_text = test_random_text(&files->arena, consistency_case->new_code_point_count, is_big_endian, seed);
    scene->new_bytes = consistency_case->encoding == FileEncoding::Utf8 ? new_text.utf8 : new_text.utf16;
    scene->snapshot = test_snapshot_of_bytes(new_text.utf8, &scene->piece);
    if (consistency_case->is_in_pieces)
        scene->snapshot = test_snapshot_in_pieces(new_text.utf8, 3000, 0, seed, &files->arena);
}

static void consistency_scene_reset(ConsistencyScene *scene) {
    if (scene->made_directory.size > 0) test_directory_remove(scene->made_directory);
    test_directory_remove(scene->state_directory);
    test_directory_empty(scene->directory);
    CHECK(test_file_write(scene->sentinel_path, string_literal(SENTINEL_TEXT)));
    scene->sentinel_identity = test_identity(scene->sentinel_path);
    scene->old_identity = {};
    if (!scene->has_old_file) return;
    CHECK(test_file_write(scene->path, scene->old_bytes));
    if (scene->has_metadata) {
        CHECK(chmod(test_c_string(scene->path), 0640) == 0);
        CHECK(setxattr(test_c_string(scene->path), "user.comment", "kept", 4, 0, 0) == 0);
    }
    if (scene->consistency_case->kind == SaveKind::InPlaceRewrite) {
        CHECK(link(test_c_string(scene->path), test_c_string(scene->link_path)) == 0);
    }
    scene->old_identity = test_identity(scene->path);
}

static FileSaveRequest consistency_scene_request(const ConsistencyScene *scene) {
    const ConsistencyCase *consistency_case = scene->consistency_case;
    FileSaveRequest request = test_save_request(scene->path, &scene->snapshot, scene->old_identity);
    request.encoding = consistency_case->encoding;
    request.has_byte_order_mark = consistency_case->encoding != FileEncoding::Utf8;
    request.should_rewrite_in_place = consistency_case->kind == SaveKind::InPlaceRewrite;
    if (consistency_case->should_overwrite_changed_file) {
        // An identity that is not the file's, which the save is told not to mind.
        request.expected_identity = {};
        request.should_overwrite_changed_file = true;
    }
    return request;
}

static FileResult consistency_scene_save(const ConsistencyScene *scene, FileSaveOutcome *outcome) {
    *outcome = {};
    if (save_kind_is_write_all(scene->consistency_case->kind)) return file_write_all(scene->path, scene->new_bytes);
    FileSaveRequest request = consistency_scene_request(scene);
    return file_save(&request, outcome, nullptr);
}

static TestChildOutcome consistency_scene_save_in_child(const ConsistencyScene *scene, uint64_t operation_index) {
    if (save_kind_is_write_all(scene->consistency_case->kind)) {
        return test_write_all_in_child(scene->path, scene->new_bytes, operation_index);
    }
    FileSaveRequest request = consistency_scene_request(scene);
    return test_save_in_child(&request, operation_index);
}

struct SceneFindings {
    DocumentState state;
    uint32_t temporary_count;
    String temporary_path;
};

// Looks at what a save left and checks what holds after every save, however it ended: no file
// but the document is touched, and no directory holds anything that does not belong there.
static SceneFindings consistency_scene_look(const ConsistencyScene *scene) {
    TestFiles *files = scene->files;
    SaveKind kind = scene->consistency_case->kind;
    SceneFindings findings = {};
    findings.state = DocumentState::Mixture;
    if (!test_path_exists(scene->path)) {
        findings.state = DocumentState::Absent;
    } else if (test_file_equals(scene->path, scene->new_bytes)) {
        findings.state = DocumentState::New;
    } else if (scene->has_old_file && test_file_equals(scene->path, scene->old_bytes)) {
        findings.state = DocumentState::Old;
    }
    String temporary_name;
    findings.temporary_count = test_directory_find(files, scene->document_directory, TEMPORARY_NAME_PREFIX, &temporary_name);
    if (findings.temporary_count > 0)
        findings.temporary_path = path_join(scene->document_directory, temporary_name, &files->arena);

    FileIdentity sentinel_identity = test_identity(scene->sentinel_path);
    CHECK(test_identity_is_exactly(&sentinel_identity, &scene->sentinel_identity));
    CHECK(test_file_equals(scene->sentinel_path, string_literal(SENTINEL_TEXT)));
    uint32_t document_count = findings.state == DocumentState::Absent ? 0 : 1;
    if (scene->made_directory.size == 0) {
        uint32_t link_count = kind == SaveKind::InPlaceRewrite ? 1 : 0;
        uint32_t entry_count = volume_entry_count(scene->directory, scene->has_metadata);
        CHECK(entry_count == 1 + document_count + link_count + findings.temporary_count);
    } else {
        uint32_t made_count = test_path_exists(scene->made_directory) ? 1 : 0;
        CHECK(volume_entry_count(scene->directory, scene->has_metadata) == 1 + made_count);
        uint32_t entry_count = volume_entry_count(scene->document_directory, scene->has_metadata);
        if (entry_count == UINT32_MAX) entry_count = 0;
        CHECK(entry_count == document_count + findings.temporary_count);
    }
    if (kind == SaveKind::InPlaceRewrite) {
        // Both names are one file, and it is the file that was there before.
        struct stat status;
        struct stat link_status;
        CHECK(stat(test_c_string(scene->path), &status) == 0 && stat(test_c_string(scene->link_path), &link_status) == 0);
        CHECK(status.st_ino == link_status.st_ino && status.st_ino == scene->old_identity.inode && status.st_nlink == 2);
        CHECK(findings.temporary_count == 0);
    }

    // Of the user directories only the one for recovery files is ever made, and only for an
    // in-place rewrite.
    uint32_t user_entry_count = test_directory_entry_count(files->user_directory);
    if (kind != SaveKind::InPlaceRewrite) {
        CHECK(user_entry_count == 0);
    } else {
        uint32_t state_entry_count = test_directory_entry_count(scene->state_directory);
        CHECK(user_entry_count == (state_entry_count == UINT32_MAX ? 0u : 1u));
        CHECK(state_entry_count == UINT32_MAX ||
              state_entry_count == (test_path_exists(scene->recovery_directory) ? 1u : 0u));
    }
    return findings;
}

// Lists the recoveries as a start does: each one holds exactly the new content for the document
// of the scene, and once they are listed the recovery directory holds them and nothing else but
// the directory of what was set aside: the content of a rewrite that died before the record of
// its path was complete, which is never removed.
static uint32_t consistency_scene_check_recoveries(const ConsistencyScene *scene) {
    FileRecovery *recoveries = nullptr;
    uint32_t recovery_count = recovery_list(scene->files, &recoveries);
    CHECK(recovery_count <= 1);
    for (uint32_t index = 0; index < recovery_count; index += 1) {
        CHECK(string_equals(recoveries[index].path, scene->path));
        CHECK(test_file_equals(recoveries[index].recovery_path, scene->new_bytes));
    }
    FileRecoveryOwner lister = {};
    FileDocumentRecoveryList list = {};
    CHECK(file_document_recovery_list(&lister, 16, &scene->files->arena, &list, nullptr) == FileResult::Ok);
    CHECK(list.recovery_count == 0 && list.set_aside_count <= 1 && list.set_aside_failure_count == 0);
    file_recovery_owner_close(&lister);
    String unused_directory = path_join(scene->recovery_directory, string_literal("unused"), &scene->files->arena);
    uint32_t unused_count = test_path_exists(unused_directory) ? 1 : 0;
    if (list.set_aside_count > 0) CHECK(unused_count == 1 && recovery_count == 0);
    uint32_t entry_count = test_directory_entry_count(scene->recovery_directory);
    CHECK(entry_count == 2 * recovery_count + unused_count || (recovery_count == 0 && entry_count == UINT32_MAX));
    return recovery_count;
}

static bool file_has_kept_attribute(String path) {
    uint8_t value[8];
    return getxattr(test_c_string(path), "user.comment", value, sizeof(value), 0, 0) == 4 && memcmp(value, "kept", 4) == 0;
}

// The heart of this test. A save without a fault says how many operations it makes. Then every
// one of them in turn fails as a disk error would, and in a child process is the one before which
// the process dies. After each of these the path holds exactly the old or exactly the new bytes;
// only an in-place rewrite may leave anything else, and then a recovery file holds the new bytes.
static void check_consistency(TestFiles *files, const ConsistencyCase *consistency_case, String directory,
                              bool has_metadata) {
    uint64_t failure_count_at_start = test_failure_count;
    uint64_t seed = 0xC0151573;
    SaveKind kind = consistency_case->kind;
    ConsistencyScene scene;
    consistency_scene_create(&scene, files, consistency_case, directory, has_metadata, &seed);
    bool has_rename_swap = (volume_interfaces(directory) & VOL_CAP_INT_RENAME_SWAP) != 0;
    uint32_t new_file_mode = 0666 & ~process_file_mode_mask();

    consistency_scene_reset(&scene);
    FileSaveOutcome outcome;
    CHECK(consistency_scene_save(&scene, &outcome) == FileResult::Ok);
    uint64_t operation_count = file_fault_operation_count.load();
    SceneFindings findings = consistency_scene_look(&scene);
    CHECK(findings.state == DocumentState::New && findings.temporary_count == 0);
    CHECK(operation_count > 5 && operation_count < 200);

    uint64_t failed_count = 0;
    uint64_t incomplete_count = 0;
    uint64_t absent_identity_count = 0;
    uint64_t mixture_count = 0;
    uint64_t swapped_out_count = 0;
    bool has_seen_complete_content = false;
    uint64_t arena_used_size = files->arena.used_size;
    // One index more than there are operations: a fault that is never met changes nothing.
    for (uint64_t operation_index = 0; operation_index <= operation_count && operation_count < 200; operation_index += 1) {
        uint64_t failure_count_before = test_failure_count;
        arena_rewind(&files->arena, arena_used_size);

        consistency_scene_reset(&scene);
        file_fault = {FileFaultKind::Fail, operation_index};
        FileResult fail_result = consistency_scene_save(&scene, &outcome);
        file_fault = {};
        findings = consistency_scene_look(&scene);
        CHECK(findings.temporary_count == 0);
        FileIdentity identity_now = test_identity(scene.path);
        if (fail_result == FileResult::Ok) {
            CHECK(findings.state == DocumentState::New);
            if (!save_kind_is_write_all(kind)) CHECK(test_identity_is_exactly(&outcome.identity, &identity_now));
            if (kind == SaveKind::InPlaceRewrite) CHECK(consistency_scene_check_recoveries(&scene) == 0);
        } else if (fail_result == FileResult::InPlaceRewriteIncomplete) {
            incomplete_count += 1;
            CHECK(kind == SaveKind::InPlaceRewrite);
            CHECK(consistency_scene_check_recoveries(&scene) == 1);
            // The identity is the file's as it is now, unless asking for it was what failed.
            if (outcome.identity.is_present) {
                CHECK(test_identity_is_exactly(&outcome.identity, &identity_now));
            } else {
                absent_identity_count += 1;
            }
        } else {
            failed_count += 1;
            CHECK(outcome_is_empty(&outcome));
            CHECK(findings.state == (scene.has_old_file ? DocumentState::Old : DocumentState::Absent));
            CHECK(test_identity_is_exactly(&identity_now, &scene.old_identity));
            if (scene.has_old_file && has_metadata) CHECK(file_has_kept_attribute(scene.path));
            if (kind == SaveKind::InPlaceRewrite) {
                uint32_t entry_count = test_directory_entry_count(scene.recovery_directory);
                CHECK(entry_count == 0 || entry_count == UINT32_MAX);
            }
        }
        if (operation_index == operation_count) {
            CHECK(fail_result == FileResult::Ok && file_fault_operation_count.load() == operation_count);
            break;
        }

        consistency_scene_reset(&scene);
        TestChildOutcome child = consistency_scene_save_in_child(&scene, operation_index);
        CHECK(child.is_killed);
        findings = consistency_scene_look(&scene);
        CHECK(findings.temporary_count <= 1);
        identity_now = test_identity(scene.path);
        // The complete new content is written, and the operation that did not happen is the one
        // that follows the last write.
        bool is_content_complete = false;
        if (kind == SaveKind::InPlaceRewrite) {
            uint32_t recovery_count = consistency_scene_check_recoveries(&scene);
            if (findings.state == DocumentState::Mixture) {
                mixture_count += 1;
                CHECK(recovery_count == 1);
            }
            if (findings.state == DocumentState::Old) CHECK(test_identity_is_exactly(&identity_now, &scene.old_identity));
            CHECK(findings.state != DocumentState::Absent);
            is_content_complete = findings.state == DocumentState::New;
        } else {
            DocumentState state_before = scene.has_old_file ? DocumentState::Old : DocumentState::Absent;
            CHECK(findings.state == state_before || findings.state == DocumentState::New);
            if (findings.state == state_before) CHECK(test_identity_is_exactly(&identity_now, &scene.old_identity));
            if (findings.state == DocumentState::Old && has_metadata) CHECK(file_has_kept_attribute(scene.path));
            if (findings.state == DocumentState::New && has_metadata) {
                // Whatever the new file inherits, it had before it took the place of the old one.
                CHECK(identity_now.inode != scene.old_identity.inode);
                CHECK((identity_now.mode & 07777) == (scene.has_old_file ? 0640u : new_file_mode));
                if (kind == SaveKind::Replacement) CHECK(file_has_kept_attribute(scene.path));
            }
            if (findings.temporary_count == 1 && findings.state == DocumentState::New) {
                // The two were swapped and the old file is still there, whole, under the other name.
                swapped_out_count += 1;
                CHECK(kind == SaveKind::Replacement && has_rename_swap);
                CHECK(test_file_equals(findings.temporary_path, scene.old_bytes));
                CHECK(test_identity(findings.temporary_path).inode == scene.old_identity.inode);
            } else if (findings.temporary_count == 1) {
                String temporary_bytes = test_file_bytes(files, findings.temporary_path);
                CHECK(temporary_bytes.data != nullptr && temporary_bytes.size <= scene.new_bytes.size);
                if (temporary_bytes.data != nullptr && temporary_bytes.size <= scene.new_bytes.size) {
                    CHECK(memcmp(temporary_bytes.data, scene.new_bytes.data, temporary_bytes.size) == 0);
                    is_content_complete = temporary_bytes.size == scene.new_bytes.size;
                }
            }
        }
        if (is_content_complete && !has_seen_complete_content) {
            has_seen_complete_content = true;
            // That operation forces the content to stable storage. A save that cannot do that has not saved.
            CHECK(fail_result != FileResult::Ok);
        }
        if (test_failure_count != failure_count_before) {
            fprintf(stderr, "  %s: operation %llu of %llu, result of the failing save %u, child exit code %d, signal %d\n",
                    consistency_case->name, (unsigned long long)operation_index, (unsigned long long)operation_count,
                    (uint32_t)fail_result, child.exit_code, child.signal_number);
        }
    }

    CHECK(has_seen_complete_content && failed_count > 0);
    if (kind == SaveKind::InPlaceRewrite) {
        CHECK(incomplete_count > 0 && mixture_count > 0 && absent_identity_count <= 1);
    } else {
        CHECK(incomplete_count == 0 && mixture_count == 0);
    }
    if (kind == SaveKind::Replacement) CHECK((swapped_out_count > 0) == has_rename_swap);
    if (kind != SaveKind::Replacement) CHECK(swapped_out_count == 0);
    printf("consistency: %s: %llu operations; as failures %llu fail the save and %llu leave a rewrite unfinished; "
           "as crashes %llu leave a mixture and %llu the old file under the temporary name; %s\n",
           consistency_case->name, (unsigned long long)operation_count, (unsigned long long)failed_count,
           (unsigned long long)incomplete_count, (unsigned long long)mixture_count, (unsigned long long)swapped_out_count,
           test_failure_count == failure_count_at_start ? "consistent" : "NOT CONSISTENT");

    consistency_scene_reset(&scene);
    test_directory_empty(scene.directory);
    arena_rewind(&files->arena, arena_used_size);
}

static const ConsistencyCase CONSISTENCY_CASES[] = {
    {"new file", SaveKind::NewFile, 0, 800000, FileEncoding::Utf8, false, false},
    {"replacement", SaveKind::Replacement, 1000000, 800000, FileEncoding::Utf8, false, false},
    {"replacement of a changed file, UTF-16 from pieces", SaveKind::Replacement, 700000, 700000,
     FileEncoding::Utf16LittleEndian, true, true},
    {"in-place rewrite to a shorter file", SaveKind::InPlaceRewrite, 1000000, 800000, FileEncoding::Utf8, false, false},
    {"in-place rewrite to a longer file, from pieces", SaveKind::InPlaceRewrite, 700000, 900000, FileEncoding::Utf8, true,
     false},
    {"file_write_all over a file", SaveKind::WriteAll, 1000000, 800000, FileEncoding::Utf8, false, false},
    {"file_write_all with new directories", SaveKind::WriteAllNewDirectories, 0, 800000, FileEncoding::Utf8, false, false},
};

static void test_consistency() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    for (uint32_t case_index = 0; case_index < sizeof(CONSISTENCY_CASES) / sizeof(CONSISTENCY_CASES[0]); case_index += 1) {
        check_consistency(&files, &CONSISTENCY_CASES[case_index], files.directory, true);
    }
    test_files_end(&files);
}

struct VolumeCase {
    const char *file_system; // as "hdiutil create -fs" names it
    bool has_metadata; // permission bits and extended attributes are kept with the file itself
    bool has_hard_links;
};

// What every volume has to do, whatever it lacks: save, save again, notice a change, and never
// leave anything but the old or the new file.
static void check_save_on_volume(const VolumeCase *volume_case) {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    TestVolume volume;
    bool is_attached = test_volume_attach(&files, volume_case->file_system, 300, &volume);
    CHECK(is_attached);
    if (!is_attached) {
        test_files_end(&files);
        return;
    }
    uint32_t interfaces = volume_interfaces(volume.path);
    bool has_rename_swap = (interfaces & VOL_CAP_INT_RENAME_SWAP) != 0;
    bool has_rename_excl = (interfaces & VOL_CAP_INT_RENAME_EXCL) != 0;
    uint64_t start = time_now_nanoseconds();
    String directory = path_join(volume.path, string_literal("work"), &files.arena);
    CHECK(mkdir(test_c_string(directory), 0755) == 0);
    String path = path_join(directory, string_literal("note.txt"), &files.arena);
    String link_path = path_join(directory, string_literal("second-name.txt"), &files.arena);
    uint64_t seed = 0xD15C;
    String first_text = string_literal("the first text\n");
    String second_text = string_literal("the second text, which is longer\n");
    TestText large_text = test_random_text(&files.arena, 2000000, true, &seed);
    FileSaveOutcome first_outcome = {};
    FileSaveOutcome outcome = {};

    // A new file, and what the save says about it is what the volume says about it afterwards.
    CHECK(save_bytes(path, first_text, {}, &first_outcome) == FileResult::Ok);
    FileIdentity identity_now = test_identity(path);
    CHECK(test_file_equals(path, first_text) && test_identity_is_exactly(&first_outcome.identity, &identity_now));
    // So the next save finds the file it expects, and a save with a stale identity does not.
    CHECK(save_bytes(path, second_text, first_outcome.identity, &outcome) == FileResult::Ok);
    identity_now = test_identity(path);
    CHECK(test_file_equals(path, second_text) && test_identity_is_exactly(&outcome.identity, &identity_now));
    CHECK(save_bytes(path, first_text, first_outcome.identity, &outcome) == FileResult::ChangedOnDisk);
    CHECK(save_bytes(path, first_text, {}, &outcome) == FileResult::ChangedOnDisk);
    CHECK(test_file_equals(path, second_text) && volume_entry_count(directory, volume_case->has_metadata) == 1);

    // Much text in many pieces, as UTF-16, over the file that is there.
    DocumentSnapshot snapshot = test_snapshot_in_pieces(large_text.utf8, 700, 300000, &seed, &files.arena);
    FileSaveRequest request = test_save_request(path, &snapshot, identity_now);
    request.encoding = FileEncoding::Utf16BigEndian;
    request.has_byte_order_mark = true;
    CHECK(file_save(&request, &outcome, nullptr) == FileResult::Ok);
    identity_now = test_identity(path);
    CHECK(test_file_equals(path, large_text.utf16) && test_identity_is_exactly(&outcome.identity, &identity_now));
    CHECK(volume_entry_count(directory, volume_case->has_metadata) == 1);

    if (volume_case->has_hard_links) {
        CHECK(link(test_c_string(path), test_c_string(link_path)) == 0);
        identity_now = test_identity(path);
        CHECK(save_bytes(path, second_text, identity_now, &outcome) == FileResult::NeedsInPlaceRewrite);
        Piece piece;
        snapshot = test_snapshot_of_bytes(second_text, &piece);
        request = test_save_request(path, &snapshot, identity_now);
        request.should_rewrite_in_place = true;
        CHECK(file_save(&request, &outcome, nullptr) == FileResult::Ok);
        CHECK(test_file_equals(path, second_text) && test_file_equals(link_path, second_text));
        CHECK(test_identity(path).inode == identity_now.inode);
        CHECK(test_directory_entry_count(test_user_path(&files, "state/recovery")) == 0);
        CHECK(unlink(test_c_string(link_path)) == 0);
    } else {
        // No second name can be made here, so nothing on this volume ever needs an in-place rewrite for one.
        CHECK(link(test_c_string(path), test_c_string(link_path)) != 0);
    }

    if (!volume_case->has_metadata) {
        // Extended attributes live in a file of their own beside the file here. They follow the
        // new file, and the temporary file leaves none of its own behind.
        String tagged_path = path_join(directory, string_literal("tagged.txt"), &files.arena);
        CHECK(test_file_write(tagged_path, first_text));
        CHECK(setxattr(test_c_string(tagged_path), "user.comment", "kept", 4, 0, 0) == 0);
        uint32_t entry_count = test_directory_entry_count(directory);
        CHECK(save_bytes(tagged_path, second_text, test_identity(tagged_path), &outcome) == FileResult::Ok);
        CHECK(test_file_equals(tagged_path, second_text) && file_has_kept_attribute(tagged_path));
        CHECK(test_directory_entry_count(directory) == entry_count);
        CHECK(removexattr(test_c_string(tagged_path), "user.comment", 0) == 0);
        CHECK(unlink(test_c_string(tagged_path)) == 0);
    }
    CHECK(unlink(test_c_string(path)) == 0);
    CHECK(test_directory_entry_count(directory) == 0);

    check_changed_during_save(&files, directory, volume_case->has_metadata);
    for (uint32_t case_index = 0; case_index < sizeof(CONSISTENCY_CASES) / sizeof(CONSISTENCY_CASES[0]); case_index += 1) {
        const ConsistencyCase *consistency_case = &CONSISTENCY_CASES[case_index];
        if (consistency_case->kind == SaveKind::InPlaceRewrite && !volume_case->has_hard_links) continue;
        check_consistency(&files, consistency_case, directory, volume_case->has_metadata);
    }

    double seconds = test_seconds_since(start);
    bool is_detached = test_volume_detach(&files, &volume);
    CHECK(is_detached);
    printf(
        "disk image: saved on a %s volume (RENAME_SWAP %s, RENAME_EXCL %s, hard links %s) for %.1f s, then detached it%s\n",
        volume_case->file_system, has_rename_swap ? "yes" : "no", has_rename_excl ? "yes" : "no",
        volume_case->has_hard_links ? "yes" : "no", seconds, is_detached ? "" : " by force");
    test_files_end(&files);
}

// Volumes that cannot swap two files in one step, which the volume of $TMPDIR can. Runs only when
// CX_TEST_DISK_IMAGES is set, because it attaches disk images.
static void test_save_on_other_volumes() {
    if (!test_disk_images_are_requested()) return;
    static const VolumeCase CASES[] = {
        {"ExFAT", false, false},
        {"HFS+", true, true},
    };
    for (uint32_t case_index = 0; case_index < sizeof(CASES) / sizeof(CASES[0]); case_index += 1) {
        check_save_on_volume(&CASES[case_index]);
    }
}

// Notes when a save passes from one phase to the next, told by the bytes it has moved: written
// once, then read back once.
struct SaveSampler {
    JobControl *control;
    uint64_t text_size;
    std::atomic<bool> is_running;
    std::atomic<bool> should_stop;
    uint64_t written_nanoseconds;
    uint64_t read_back_start_nanoseconds;
    uint64_t read_back_end_nanoseconds;
};

static void *save_sampler_run(void *argument) {
    SaveSampler *sampler = (SaveSampler *)argument;
    sampler->is_running.store(true);
    while (!sampler->should_stop.load()) {
        uint64_t done_size = sampler->control->done_size.load();
        uint64_t now = time_now_nanoseconds();
        if (sampler->written_nanoseconds == 0 && done_size >= sampler->text_size) sampler->written_nanoseconds = now;
        if (sampler->read_back_start_nanoseconds == 0 && done_size > sampler->text_size)
            sampler->read_back_start_nanoseconds = now;
        if (sampler->read_back_end_nanoseconds == 0 && done_size >= 2 * sampler->text_size)
            sampler->read_back_end_nanoseconds = now;
    }
    return nullptr;
}

static void measure_save() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    bool is_measuring = test_is_measuring();
    String path = test_path(&files, "measured.txt");
    FileSaveOutcome outcome = {};

    // A large document: the text as it was loaded, in pieces of 64 MB.
    uint64_t large_size = is_measuring ? 1ull << 30 : (memory_is_guarded() ? 4ull << 20 : 16ull << 20);
    constexpr uint64_t PIECE_SIZE = 64ull << 20;
    uint8_t *memory = memory_reserve(large_size);
    uint64_t seed = 0x5A7E;
    constexpr uint64_t BLOCK_SIZE = 1ull << 20;
    for (uint64_t offset = 0; offset < BLOCK_SIZE; offset += 1) {
        memory[offset] = offset % 61 == 60 ? '\n' : (uint8_t)('a' + random_next(&seed) % 26);
    }
    for (uint64_t offset = BLOCK_SIZE; offset < large_size; offset += BLOCK_SIZE) {
        memcpy(memory + offset, memory, minimum(BLOCK_SIZE, large_size - offset));
    }
    uint64_t piece_count = (large_size + PIECE_SIZE - 1) / PIECE_SIZE;
    Piece *pieces = arena_allocate_array<Piece>(&files.arena, piece_count);
    for (uint64_t index = 0; index < piece_count; index += 1) {
        pieces[index].store_offset = (index * PIECE_SIZE) & (UINT64_MAX >> 1);
        pieces[index].size = minimum(PIECE_SIZE, large_size - index * PIECE_SIZE);
    }
    DocumentSnapshot snapshot = {};
    snapshot.pieces = pieces;
    snapshot.piece_count = piece_count;
    snapshot.original_data = memory;
    snapshot.size = large_size;

    if (test_volume_free_size(files.directory) > 4 * large_size) {
        FileSaveRequest request = test_save_request(path, &snapshot, {});
        uint64_t start = time_now_nanoseconds();
        TestTimes new_file_start = test_times_now();
        CHECK(file_save(&request, &outcome, nullptr) == FileResult::Ok);
        double new_file_seconds = test_seconds_since(start);
        double new_file_thread_seconds = (double)test_times_since(new_file_start).thread_nanoseconds / 1e9;

        // The same document over the file that is there now, with the phases told apart.
        JobControl control = {};
        SaveSampler sampler = {};
        sampler.control = &control;
        sampler.text_size = large_size;
        pthread_t thread;
        int32_t thread_result = pthread_create(&thread, nullptr, save_sampler_run, &sampler);
        ASSERT(thread_result == 0);
        while (!sampler.is_running.load()) {}
        memory[0] = 'A';
        request.expected_identity = outcome.identity;
        start = time_now_nanoseconds();
        TestTimes replace_start = test_times_now();
        CHECK(file_save(&request, &outcome, &control) == FileResult::Ok);
        double thread_seconds = (double)test_times_since(replace_start).thread_nanoseconds / 1e9;
        uint64_t end = time_now_nanoseconds();
        uint64_t done_size = control.done_size.load();
        sampler.should_stop.store(true);
        pthread_join(thread, nullptr);
        CHECK(outcome.identity.size == large_size);
        // Every byte was written once and read back once when the save returned. The sampling
        // thread only tells the phases apart for the line below: on a busy machine it can look
        // late, or not before the save has returned, and what it did not see in time counts as
        // seen at the end.
        CHECK(done_size >= 2 * large_size);
        if (sampler.read_back_end_nanoseconds == 0 || sampler.read_back_end_nanoseconds > end)
            sampler.read_back_end_nanoseconds = end;
        if (sampler.read_back_start_nanoseconds == 0 || sampler.read_back_start_nanoseconds > end) {
            sampler.read_back_start_nanoseconds = sampler.read_back_end_nanoseconds;
        }
        if (sampler.written_nanoseconds == 0 || sampler.written_nanoseconds > end) {
            sampler.written_nanoseconds = sampler.read_back_start_nanoseconds;
        }
        CHECK(sampler.written_nanoseconds >= start && sampler.read_back_start_nanoseconds >= sampler.written_nanoseconds);
        CHECK(sampler.read_back_end_nanoseconds >= sampler.read_back_start_nanoseconds &&
              end >= sampler.read_back_end_nanoseconds);
        double seconds = (double)(end - start) / 1e9;
        double write_seconds = (double)(sampler.written_nanoseconds - start) / 1e9;
        double sync_seconds = (double)(sampler.read_back_start_nanoseconds - sampler.written_nanoseconds) / 1e9;
        double verify_seconds = (double)(sampler.read_back_end_nanoseconds - sampler.read_back_start_nanoseconds) / 1e9;
        double rest_seconds = (double)(end - sampler.read_back_end_nanoseconds) / 1e9;
        printf(
            "measure: file_save of %.0f MB: as a new file %.3f s (%.0f MB/s); over the old file %.3f s (%.0f MB/s), of which "
            "writing %.3f s (%.0f%%), F_FULLFSYNC %.3f s (%.0f%%), verification %.3f s (%.0f%%), "
            "metadata, swap and directory %.3f s (%.0f%%)\n",
            test_megabytes(large_size), new_file_seconds, test_megabytes(large_size) / new_file_seconds, seconds,
            test_megabytes(large_size) / seconds, write_seconds, 100 * write_seconds / seconds, sync_seconds,
            100 * sync_seconds / seconds, verify_seconds, 100 * verify_seconds / seconds, rest_seconds,
            100 * rest_seconds / seconds);
        printf("measure: of these the calling thread ran %.3f s and %.3f s\n", new_file_thread_seconds, thread_seconds);
        // Fifty times what these took when they were written (0.2 s of the calling thread): a
        // bound for a mistake in the algorithm, not for a slow day, so it is the time the thread
        // ran that is held to it and not the time it waited for a busy disk.
        if (is_measuring) CHECK(new_file_thread_seconds < 10 && thread_seconds < 10);
        CHECK(unlink(test_c_string(path)) == 0);
    } else {
        printf("measure: file_save of %.0f MB is not measured, the volume of $TMPDIR has too little room\n",
               test_megabytes(large_size));
    }
    memory_release(memory, large_size);

    // A small document, many times: what a save costs when the text costs nothing.
    constexpr uint64_t SMALL_SIZE = 4096;
    constexpr uint32_t SMALL_SAVE_COUNT = 20;
    String small_text = test_random_bytes(&files.arena, SMALL_SIZE, &seed);
    Piece small_piece;
    DocumentSnapshot small_snapshot = test_snapshot_of_bytes(small_text, &small_piece);
    FileSaveRequest request = test_save_request(path, &small_snapshot, {});
    uint64_t start = time_now_nanoseconds();
    TestTimes small_start = test_times_now();
    CHECK(file_save(&request, &outcome, nullptr) == FileResult::Ok);
    double new_file_seconds = test_seconds_since(start);
    double new_file_thread_seconds = (double)test_times_since(small_start).thread_nanoseconds / 1e9;
    double replace_seconds = 0;
    double fastest_seconds = 1e9;
    small_start = test_times_now();
    for (uint32_t save_index = 0; save_index < SMALL_SAVE_COUNT; save_index += 1) {
        request.expected_identity = outcome.identity;
        start = time_now_nanoseconds();
        CHECK(file_save(&request, &outcome, nullptr) == FileResult::Ok);
        double seconds = test_seconds_since(start);
        replace_seconds += seconds;
        fastest_seconds = minimum(fastest_seconds, seconds);
    }
    double replace_thread_seconds = (double)test_times_since(small_start).thread_nanoseconds / 1e9;
    CHECK(test_file_equals(path, small_text));
    printf(
        "measure: file_save of %llu bytes: as a new file %.2f ms; over the old file %.2f ms on average and %.2f ms at best "
        "(%u saves)\n",
        (unsigned long long)SMALL_SIZE, new_file_seconds * 1e3, replace_seconds / SMALL_SAVE_COUNT * 1e3,
        fastest_seconds * 1e3, SMALL_SAVE_COUNT);
    printf("measure: of these the calling thread ran %.2f ms and %.2f ms on average\n", new_file_thread_seconds * 1e3,
           replace_thread_seconds / SMALL_SAVE_COUNT * 1e3);
    if (is_measuring) CHECK(new_file_thread_seconds < 0.05 && replace_thread_seconds / SMALL_SAVE_COUNT < 0.05);

    test_files_end(&files);
}

int32_t main() {
    test_save_new_file();
    test_save_keeps_metadata();
    test_save_round_trips();
    test_save_encodings_and_pieces();
    test_save_not_encodable();
    test_save_changed_on_disk();
    test_save_changed_during_save();
    test_save_cancelled();
    test_save_no_space();
    test_save_in_place();
    test_save_read_only_file();
    test_save_symbolic_link();
    test_save_temporary_names();
    test_save_verify_failed();
    test_recovery_list_and_discard();
    test_recovery_of_running_rewrite();
    test_write_all();
    test_consistency();
    test_save_on_other_volumes();
    measure_save();
    return test_finish("file_save");
}
