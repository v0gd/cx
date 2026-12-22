#include "file_test_helpers.h"

#include <mach/mach.h>

// Loading when something is in the way: protected files, loads that fail or are cancelled and must
// leak nothing, private copies that a dead load left behind, and descriptors that must wait.

constexpr uint64_t TEST_ARENA_SIZE = 64ull << 20;

static bool sparse_file_create_with_start(String path, uint64_t size, String start) {
    int32_t descriptor = open(test_c_string(path), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (descriptor < 0) return false;
    bool is_made =
        ftruncate(descriptor, (off_t)size) == 0 && pwrite(descriptor, start.data, start.size, 0) == (ssize_t)start.size;
    close(descriptor);
    return is_made;
}

// Whatever the large file carries that a clone inherits (an access control list that forbids
// removing it, flags, permission bits), nothing stays in the cache directory.
static void test_load_private_copy_of_protected_files() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    String cache_directory = test_user_path(&files, "cache");
    String start = string_literal("the start of a large file\n");
    uint64_t size = FILE_MEMORY_LOAD_SIZE_LIMIT + 4097;
    const char *protections[] = {"/bin/chmod +a 'everyone deny delete'",
                                 "/bin/chmod +a 'everyone deny delete,writeattr,writesecurity'", "/usr/bin/chflags uchg",
                                 "/bin/chmod 0400"};
    for (uint32_t index = 0; index < sizeof(protections) / sizeof(protections[0]); index += 1) {
        String path = test_path(&files, "large.bin");
        CHECK(sparse_file_create_with_start(path, size, start));
        test_command_run_with_path(&files, protections[index], path);
        uint32_t descriptor_count = test_open_descriptor_count();
        FileContent content = {};
        CHECK(file_load(path, UINT64_MAX, &content, nullptr) == FileResult::Ok);
        CHECK(content.is_mapped && content.text.bytes.size == size);
        CHECK(content.text.bytes.size >= start.size && memcmp(content.text.bytes.data, start.data, start.size) == 0);
        CHECK(test_directory_entry_count(cache_directory) == 0);
        file_content_destroy(&content);
        CHECK(test_open_descriptor_count() == descriptor_count);
        test_command_run_with_path(&files, "/usr/bin/chflags nouchg", path);
        test_command_run_with_path(&files, "/bin/chmod -N", path);
        CHECK(unlink(test_c_string(path)) == 0);
    }
    test_files_end(&files);
}

static uint64_t process_virtual_size() {
    mach_task_basic_info_data_t info = {};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&info, &count) != KERN_SUCCESS) return 0;
    return info.virtual_size;
}

// Every way a load, a read or a listing ends gives back its descriptors, and a destroyed content
// its memory.
static void test_load_leaks_nothing() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    constexpr uint64_t NO_LIMIT = UINT64_MAX;
    String small_path = test_path(&files, "small.txt");
    String memory_path = test_path(&files, "memory.txt");
    String mapped_path = test_path(&files, "mapped.txt");
    String converted_path = test_path(&files, "converted.txt");
    String pipe_path = test_path(&files, "pipe");
    String closed_path = test_path(&files, "closed.txt");
    String link_path = test_path(&files, "loop");
    CHECK(test_file_write(small_path, string_literal("0123456789")));
    CHECK(test_file_write(closed_path, string_literal("closed")) && chmod(test_c_string(closed_path), 0) == 0);
    CHECK(sparse_file_create_with_start(memory_path, 48ull << 20, string_literal("memory")));
    CHECK(sparse_file_create_with_start(converted_path, 1ull << 20,
                                        string_literal("\xFF\xFE"
                                                       "a\0")));
    CHECK(sparse_file_create_with_start(mapped_path, FILE_MEMORY_LOAD_SIZE_LIMIT + 4097, string_literal("mapped")));
    CHECK(mkfifo(test_c_string(pipe_path), 0644) == 0);
    CHECK(symlink("loop", test_c_string(link_path)) == 0);
    uint32_t descriptor_count = test_open_descriptor_count();

    FileContent content = {};
    JobControl cancelled_control = {};
    cancelled_control.is_cancel_requested.store(true);
    CHECK(file_load(test_path(&files, "missing.txt"), NO_LIMIT, &content, nullptr) == FileResult::NotFound);
    CHECK(file_load(files.directory, NO_LIMIT, &content, nullptr) == FileResult::IsDirectory);
    CHECK(file_load(pipe_path, NO_LIMIT, &content, nullptr) == FileResult::NotRegularFile);
    CHECK(file_load(string_literal("/dev/null"), NO_LIMIT, &content, nullptr) == FileResult::NotRegularFile);
    CHECK(file_load(link_path, NO_LIMIT, &content, nullptr) != FileResult::Ok);
    CHECK(file_load(small_path, 9, &content, nullptr) == FileResult::TooLarge);
    CHECK(file_load(mapped_path, FILE_MEMORY_LOAD_SIZE_LIMIT + 4096, &content, nullptr) == FileResult::TooLarge);
    CHECK(file_load(small_path, NO_LIMIT, &content, &cancelled_control) == FileResult::Cancelled);
    CHECK(file_load(mapped_path, NO_LIMIT, &content, &cancelled_control) == FileResult::Cancelled);
    if (geteuid() != 0) CHECK(file_load(closed_path, NO_LIMIT, &content, nullptr) == FileResult::AccessDenied);
    CHECK(content.memory == nullptr && content.memory_size == 0 && content.text.bytes.data == nullptr);
    CHECK(test_open_descriptor_count() == descriptor_count);

    // A private copy that has nowhere to go: the user directory lies below a file.
    String blocked_user_directory = path_join(small_path, string_literal("user"), &files.arena);
    setenv("CX_USER_DIRECTORY", test_c_string(blocked_user_directory), 1);
    for (uint32_t refusal_index = 0; refusal_index < 2; refusal_index += 1) {
        file_fault_is_clone_refused = refusal_index == 1;
        FileResult result = file_load(mapped_path, NO_LIMIT, &content, nullptr);
        file_fault_is_clone_refused = false;
        CHECK(result != FileResult::Ok && content.memory == nullptr && content.text.bytes.data == nullptr);
    }
    CHECK(file_load(memory_path, NO_LIMIT, &content, nullptr) == FileResult::Ok);
    file_content_destroy(&content);
    setenv("CX_USER_DIRECTORY", test_c_string(files.user_directory), 1);
    CHECK(test_open_descriptor_count() == descriptor_count);

    // Loads that succeed, each way a file is held.
    uint64_t virtual_size = process_virtual_size();
    for (uint32_t round_index = 0; round_index < 8; round_index += 1) {
        file_fault_is_clone_refused = round_index % 2 == 1;
        CHECK(file_load(mapped_path, NO_LIMIT, &content, nullptr) == FileResult::Ok);
        CHECK(content.is_mapped && content.text.bytes.size == FILE_MEMORY_LOAD_SIZE_LIMIT + 4097);
        file_content_destroy(&content);
        file_fault_is_clone_refused = false;
        CHECK(content.memory == nullptr && content.memory_size == 0 && !content.is_mapped && !content.identity.is_present);
        CHECK(file_load(memory_path, NO_LIMIT, &content, nullptr) == FileResult::Ok);
        CHECK(!content.is_mapped && content.text.bytes.size == 48ull << 20);
        file_content_destroy(&content);
        CHECK(file_load(converted_path, NO_LIMIT, &content, nullptr) == FileResult::Ok);
        CHECK(!content.is_mapped && content.text.encoding == FileEncoding::Utf16LittleEndian);
        file_content_destroy(&content);
        file_content_destroy(&content);
    }
    CHECK(test_open_descriptor_count() == descriptor_count);
    // Eight rounds that kept either of the large files would hold 384 MB or more.
    uint64_t virtual_size_now = process_virtual_size();
    CHECK(virtual_size != 0 && virtual_size_now < virtual_size + (256ull << 20));

    // The small-file helpers and the listings, with arenas that are too small.
    Arena small_arena = arena_create(4096);
    uint64_t small_arena_used_size = small_arena.reserved_size - 6;
    CHECK(arena_allocate(&small_arena, small_arena_used_size, 1) != nullptr);
    String read_content = string_literal("untouched");
    CHECK(file_read_all(small_path, 9, &files.arena, &read_content) == FileResult::TooLarge);
    CHECK(file_read_all(small_path, 100, &small_arena, &read_content) == FileResult::ArenaFull);
    CHECK(file_read_all(files.directory, 100, &files.arena, &read_content) == FileResult::IsDirectory);
    CHECK(file_read_all(pipe_path, 100, &files.arena, &read_content) == FileResult::NotRegularFile);
    CHECK(file_read_all(test_path(&files, "missing.txt"), 100, &files.arena, &read_content) == FileResult::NotFound);
    CHECK(small_arena.used_size == small_arena_used_size);
    CHECK(file_read_all(small_path, 10, &files.arena, &read_content) == FileResult::Ok);
    CHECK(string_equals(read_content, string_literal("0123456789")));
    FileIdentity identity = {};
    CHECK(file_identity_read(link_path, &identity) != FileResult::Ok || !identity.is_present);
    CHECK(file_identity_read(small_path, &identity) == FileResult::Ok && identity.is_present && identity.size == 10);
    CHECK(test_open_descriptor_count() == descriptor_count);
    arena_destroy(&small_arena);

    CHECK(chmod(test_c_string(closed_path), 0644) == 0);
    CHECK(test_directory_entry_count(test_user_path(&files, "cache")) == 0);
    test_files_end(&files);
}

// What a load that died between making a private copy and unlinking it left in the cache
// directory goes once it is older than a minute, and nothing else does.
static void test_private_copy_leftovers_are_removed() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    uint32_t descriptor_count = test_open_descriptor_count();
    String cache_directory = test_user_path(&files, "cache");

    CHECK(file_private_copy_remove_leftovers(nullptr) == FileResult::Ok);
    CHECK(!test_path_exists(cache_directory));

    CHECK(mkdir(test_c_string(cache_directory), 0700) == 0);
    const char *leftover_names[] = {"load-0123456789ABCDEF", "load-FFFFFFFFFFFFFFFF", "load-0000000000000000"};
    const char *other_names[] = {"load-0123456789abcdee",
                                 "load-0123456789ABCDE",
                                 "load-0123456789ABCDEF0",
                                 "load-0123456789ABCDEG",
                                 "load-",
                                 "xload-0123456789ABCDEF",
                                 "LOAD-1123456789ABCDEF",
                                 "other.bin"};
    constexpr uint32_t LEFTOVER_COUNT = sizeof(leftover_names) / sizeof(leftover_names[0]);
    constexpr uint32_t OTHER_COUNT = sizeof(other_names) / sizeof(other_names[0]);
    for (uint32_t index = 0; index < LEFTOVER_COUNT; index += 1) {
        CHECK(test_file_write(path_join(cache_directory, string_from_c_string(leftover_names[index]), &files.arena),
                              string_literal("x")));
    }
    for (uint32_t index = 0; index < OTHER_COUNT; index += 1) {
        CHECK(test_file_write(path_join(cache_directory, string_from_c_string(other_names[index]), &files.arena),
                              string_literal("x")));
    }
    // A directory and a symbolic link with the name of a private copy are none.
    String directory_path = path_join(cache_directory, string_literal("load-00000000000000AA"), &files.arena);
    String link_path = path_join(cache_directory, string_literal("load-00000000000000BB"), &files.arena);
    CHECK(mkdir(test_c_string(directory_path), 0700) == 0);
    CHECK(symlink("other.bin", test_c_string(link_path)) == 0);
    // A flag that a clone has from the file it was made from does not keep it.
    CHECK(chflags(test_c_string(path_join(cache_directory, string_from_c_string(leftover_names[0]), &files.arena)),
                  UF_IMMUTABLE) == 0);
    uint32_t entry_count = LEFTOVER_COUNT + OTHER_COUNT + 2;

    // Another editor may be between making and unlinking its private copy right now.
    CHECK(file_private_copy_remove_leftovers(nullptr) == FileResult::Ok);
    CHECK(test_directory_entry_count(cache_directory) == entry_count);
    file_fault_time_advance_seconds = FILE_PRIVATE_COPY_LEFTOVER_AGE_SECONDS - 5;
    CHECK(file_private_copy_remove_leftovers(nullptr) == FileResult::Ok);
    CHECK(test_directory_entry_count(cache_directory) == entry_count);

    file_fault_time_advance_seconds = FILE_PRIVATE_COPY_LEFTOVER_AGE_SECONDS + 5;
    JobControl control = {};
    control.is_cancel_requested.store(true);
    CHECK(file_private_copy_remove_leftovers(&control) == FileResult::Cancelled);
    CHECK(test_directory_entry_count(cache_directory) == entry_count);
    control.is_cancel_requested.store(false);
    CHECK(file_private_copy_remove_leftovers(&control) == FileResult::Ok);
    CHECK(test_directory_entry_count(cache_directory) == OTHER_COUNT + 2);
    for (uint32_t index = 0; index < OTHER_COUNT; index += 1) {
        CHECK(test_path_exists(path_join(cache_directory, string_from_c_string(other_names[index]), &files.arena)));
    }
    CHECK(test_path_exists(directory_path) && test_path_exists(link_path));

    // More leftovers than one pass over the directory takes.
    constexpr uint32_t MANY_COUNT = 1500;
    for (uint32_t index = 0; index < MANY_COUNT; index += 1) {
        StringBuilder name = string_builder_create(64, &files.arena);
        string_builder_append(&name, string_literal("load-"));
        string_builder_append_hexadecimal(&name, 0xABCDEF0000000000ull + index * 0x10001ull, 16);
        CHECK(test_file_write(path_join(cache_directory, string_builder_string(&name), &files.arena), {}));
    }
    CHECK(test_directory_entry_count(cache_directory) == OTHER_COUNT + 2 + MANY_COUNT);
    CHECK(file_private_copy_remove_leftovers(nullptr) == FileResult::Ok);
    CHECK(test_directory_entry_count(cache_directory) == OTHER_COUNT + 2);

    file_fault_time_advance_seconds = 0;
    CHECK(test_open_descriptor_count() == descriptor_count);
    test_files_end(&files);
}

// Watches the descriptors of this process for those of one file. The module shows no descriptor to
// its caller, so their flags are only seen from the side, by a thread that looks while a call runs.
struct DescriptorSampler {
    uint64_t device;
    uint64_t inode;
    pthread_t thread;
    std::atomic<bool> should_stop;
    std::atomic<bool> is_running;
    // Read when the thread has ended.
    uint64_t sample_count;              // the passes that found the file open
    uint32_t last_non_blocking_count;   // its descriptors with O_NONBLOCK in the last of them
    uint32_t unseen_count;              // the calls in a row during which the thread found nothing
};

// How often a call is repeated because the sampling thread, on a busy machine, got no turn while it ran.
constexpr uint32_t SAMPLER_UNSEEN_LIMIT = 200;

// The entry point the OS demands for a thread.
static void *descriptor_sampler_run(void *argument) {
    DescriptorSampler *sampler = (DescriptorSampler *)argument;
    while (!sampler->should_stop.load()) {
        sampler->is_running.store(true);
        uint32_t descriptor_count = 0;
        uint32_t non_blocking_count = 0;
        for (int32_t descriptor = 3; descriptor < 64; descriptor += 1) {
            struct stat status;
            if (fstat(descriptor, &status) != 0) continue;
            if ((uint64_t)(uint32_t)status.st_dev != sampler->device || status.st_ino != sampler->inode) continue;
            int32_t flags = fcntl(descriptor, F_GETFL);
            if (flags == -1) continue;
            descriptor_count += 1;
            non_blocking_count += (flags & O_NONBLOCK) != 0 ? 1 : 0;
        }
        if (descriptor_count > 0) {
            sampler->sample_count += 1;
            sampler->last_non_blocking_count = non_blocking_count;
        }
    }
    return nullptr;
}

static void descriptor_sampler_start(DescriptorSampler *sampler, String path) {
    FileIdentity identity = test_identity(path);
    sampler->device = identity.device;
    sampler->inode = identity.inode;
    sampler->should_stop.store(false);
    sampler->is_running.store(false);
    sampler->sample_count = 0;
    sampler->last_non_blocking_count = 0;
    bool is_started = pthread_create(&sampler->thread, nullptr, descriptor_sampler_run, sampler) == 0;
    CHECK(is_started);
    // The call that is watched begins when the thread looks, not when it was asked for.
    while (is_started && !sampler->is_running.load()) sched_yield();
}

// True when the file was seen open and, the last time it was, no descriptor of it had O_NONBLOCK.
static bool descriptor_sampler_stop(DescriptorSampler *sampler) {
    sampler->should_stop.store(true);
    CHECK(pthread_join(sampler->thread, nullptr) == 0);
    return sampler->sample_count > 0 && sampler->last_non_blocking_count == 0;
}

// descriptor_sampler_stop for a call that can be made again: true when the thread got no turn
// while the file was open, which on a busy machine happens, and the call is to be repeated. After
// SAMPLER_UNSEEN_LIMIT such calls in a row it is false, and descriptor_sampler_was_blocking fails.
static bool descriptor_sampler_should_repeat(DescriptorSampler *sampler) {
    descriptor_sampler_stop(sampler);
    sampler->unseen_count = sampler->sample_count == 0 ? sampler->unseen_count + 1 : 0;
    return sampler->sample_count == 0 && sampler->unseen_count < SAMPLER_UNSEEN_LIMIT;
}

// What descriptor_sampler_stop returns, for the last call that descriptor_sampler_should_repeat ended.
static bool descriptor_sampler_was_blocking(DescriptorSampler *sampler) {
    sampler->unseen_count = 0;
    return sampler->sample_count > 0 && sampler->last_non_blocking_count == 0;
}

// O_NONBLOCK is for the open alone: a regular file is read and written with a descriptor that waits.
static void test_regular_files_are_read_blocking() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    DescriptorSampler sampler = {};
    String start = string_literal("the start of a large file\n");
    constexpr uint64_t TEXT_SIZE = 24ull << 20;
    uint8_t *text_bytes = arena_allocate(&files.arena, TEXT_SIZE, 1);
    CHECK(text_bytes != nullptr);
    memset(text_bytes, 'a', TEXT_SIZE);
    String text = {text_bytes, TEXT_SIZE};

    String path = test_path(&files, "read-into-memory.bin");
    CHECK(sparse_file_create_with_start(path, FILE_MEMORY_LOAD_SIZE_LIMIT, start));
    FileContent content = {};
    do {
        file_content_destroy(&content);
        descriptor_sampler_start(&sampler, path);
        CHECK(file_load(path, UINT64_MAX, &content, nullptr) == FileResult::Ok);
    } while (descriptor_sampler_should_repeat(&sampler));
    CHECK(descriptor_sampler_was_blocking(&sampler));
    CHECK(!content.is_mapped && content.text.bytes.size == FILE_MEMORY_LOAD_SIZE_LIMIT);
    file_content_destroy(&content);

    path = test_path(&files, "copied.bin");
    CHECK(sparse_file_create_with_start(path, FILE_MEMORY_LOAD_SIZE_LIMIT + 4097, start));
    file_fault_is_clone_refused = true;
    do {
        file_content_destroy(&content);
        descriptor_sampler_start(&sampler, path);
        CHECK(file_load(path, UINT64_MAX, &content, nullptr) == FileResult::Ok);
    } while (descriptor_sampler_should_repeat(&sampler));
    CHECK(descriptor_sampler_was_blocking(&sampler));
    file_fault_is_clone_refused = false;
    CHECK(content.is_mapped && content.text.bytes.size == FILE_MEMORY_LOAD_SIZE_LIMIT + 4097);
    file_content_destroy(&content);

    path = test_path(&files, "read-all.bin");
    CHECK(sparse_file_create_with_start(path, TEXT_SIZE, start));
    String read_content = {};
    uint64_t used_size = files.arena.used_size;
    do {
        arena_rewind(&files.arena, used_size);
        descriptor_sampler_start(&sampler, path);
        CHECK(file_read_all(path, UINT64_MAX, &files.arena, &read_content) == FileResult::Ok);
    } while (descriptor_sampler_should_repeat(&sampler));
    CHECK(descriptor_sampler_was_blocking(&sampler));
    CHECK(read_content.size == TEXT_SIZE);
    arena_rewind(&files.arena, used_size);

    // The old file stays open while its replacement is written.
    FileSaveOutcome outcome = {};
    path = test_path(&files, "replaced.txt");
    CHECK(test_file_write(path, start));
    do {
        descriptor_sampler_start(&sampler, path);
        CHECK(test_save_text(path, text, test_identity(path), false, &outcome) == FileResult::Ok);
    } while (descriptor_sampler_should_repeat(&sampler));
    CHECK(descriptor_sampler_was_blocking(&sampler));
    CHECK(test_file_equals(path, text));

    path = test_path(&files, "rewritten.txt");
    CHECK(test_file_write(path, start));
    CHECK(link(test_c_string(path), test_c_string(test_path(&files, "rewritten-link.txt"))) == 0);
    Piece piece;
    DocumentSnapshot snapshot = test_snapshot_of_bytes(text, &piece);
    do {
        FileSaveRequest request = test_save_request(path, &snapshot, test_identity(path));
        request.should_rewrite_in_place = true;
        descriptor_sampler_start(&sampler, path);
        CHECK(file_save(&request, &outcome, nullptr) == FileResult::Ok);
    } while (descriptor_sampler_should_repeat(&sampler));
    CHECK(descriptor_sampler_was_blocking(&sampler));
    CHECK(test_file_equals(path, text));
    test_files_end(&files);
}

int main() {
    test_load_leaks_nothing();
    test_load_private_copy_of_protected_files();
    test_private_copy_leftovers_are_removed();
    test_regular_files_are_read_blocking();
    return test_finish("file_load_faults");
}
