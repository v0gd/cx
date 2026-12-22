#include <sys/acl.h>
#include <sys/xattr.h>

#include "app_test_helpers.h"

// The question a save asks about a file the process may not write to, for every combination of
// permission bits and for access control lists that give or take what the bits say, with and
// without an extended attribute. The oracle is the system: what the process may do is tried with
// open(), and what the file kept is read back from the file that the save left. The question
// must say that the file loses its extended attributes and its access control list exactly when
// it does.

static String tree;

enum struct ListKind : uint8_t {
    None,
    DenyExecute,     // changes nothing that a save needs
    DenyRead,
    DenyWrite,
    DenyReadWrite,
    AllowRead,
    AllowReadWrite,
    DenyReadAttributes,  // extended attributes only: the content may be read
    Count,
};

static const char *LIST_COMMANDS[(uint32_t)ListKind::Count] = {
    nullptr,
    "/bin/chmod +a 'everyone deny execute'",
    "/bin/chmod +a 'everyone deny read'",
    "/bin/chmod +a 'everyone deny write'",
    "/bin/chmod +a 'everyone deny read,write'",
    "/bin/chmod +a 'everyone allow read'",
    "/bin/chmod +a 'everyone allow read,write'",
    "/bin/chmod +a 'everyone deny readextattr'",
};

static const char *PLAIN_QUESTION = "kept.txt is a read-only file. Replace it with this document all the same?";
static const char *LOSS_QUESTION = "kept.txt is a read-only file that cannot be read either, so it would lose its extended "
                                   "attributes and its access control list. Replace it with this document all the same?";

static bool may_open(String path, int32_t flags) {
    int32_t descriptor = open(test_c_string(path), flags);
    if (descriptor >= 0) close(descriptor);
    return descriptor >= 0;
}

static bool has_attribute(String path) {
    uint8_t value[8];
    return getxattr(test_c_string(path), "cx.test", value, sizeof(value), 0, 0) == 3 && memcmp(value, "one", 3) == 0;
}

static uint32_t list_entry_count(String path) {
    acl_t list = acl_get_file(test_c_string(path), ACL_TYPE_EXTENDED);
    if (list == nullptr) return 0;
    uint32_t count = 0;
    acl_entry_t entry = nullptr;
    for (int32_t which = ACL_FIRST_ENTRY; acl_get_entry(list, which, &entry) == 0; which = ACL_NEXT_ENTRY) count += 1;
    acl_free(list);
    return count;
}

static bool question_is(const char *expected) {
    String text = {app.question.text, app.question.text_size};
    return app.question.is_open && string_equals(text, string_from_c_string(expected));
}

struct Counts {
    uint32_t not_asked;
    uint32_t asked_plain;
    uint32_t asked_with_loss;
};

static void check_case(uint32_t mode, ListKind list_kind, bool with_attribute, Counts *counts) {
    uint64_t used_size = files.arena.used_size;
    uint64_t failure_count = test_failure_count;
    String path = join(tree, "kept.txt");
    CHECK(test_file_write(path, string_literal("kept\n")));
    app_begin(1000, 400, 1.0f, &path, 1);
    CHECK(run("text a\nwait"));
    // What another program does to the file while its document is open.
    if (with_attribute) CHECK(setxattr(test_c_string(path), "cx.test", "one", 3, 0, 0) == 0);
    if (list_kind != ListKind::None) test_command_run_with_path(&files, LIST_COMMANDS[(uint32_t)list_kind], path);
    CHECK(chmod(test_c_string(path), (mode_t)mode) == 0);
    uint32_t entry_count = list_entry_count(path);
    CHECK(entry_count == (list_kind != ListKind::None ? 1u : 0u));
    bool may_read = may_open(path, O_RDONLY);
    bool may_write = may_open(path, O_WRONLY);

    CHECK(run("key Command+S\nwait"));
    bool says_loss = false;
    if (may_write) {
        CHECK(!app.question.is_open);
        counts->not_asked += 1;
    } else {
        says_loss = question_is(LOSS_QUESTION);
        CHECK(says_loss || question_is(PLAIN_QUESTION));
        CHECK(says_loss == !may_read);
        counts->asked_plain += says_loss ? 0 : 1;
        counts->asked_with_loss += says_loss ? 1 : 0;
        if (app.question.is_open) CHECK(run("answer Replace\nwait"));
    }
    // Extended attributes that the list keeps from being read are the one loss no question tells
    // of: the message of the save does, whether or not the file had any.
    bool is_warned = list_kind == ListKind::DenyReadAttributes && !says_loss;
    CHECK(message_is(is_warned ? "saved kept.txt; its extended attributes cannot be read and were not kept"
                               : "saved kept.txt"));
    CHECK(app.status_line.message_kind == (is_warned ? MessageKind::Warning : MessageKind::Information));
    CHECK(!app.question.is_open && !app_document_is_unsaved(&app, active_document()));
    app_end();

    // What the file kept. The list is read before the bits are changed, and it may be what keeps
    // the test from reading the file.
    struct stat status;
    CHECK(stat(test_c_string(path), &status) == 0 && (status.st_mode & 07777) == mode);
    uint32_t kept_entry_count = list_entry_count(path);
    test_command_run_with_path(&files, "/bin/chmod -N", path);
    CHECK(chmod(test_c_string(path), 0644) == 0);
    bool kept_attribute = has_attribute(path);
    CHECK(test_file_equals(path, string_literal("akept\n")));
    // The question said that the file loses both, or it said nothing of the kind: it is true
    // either way, for what the file had. The stated exception (DocumentQuestion::ReadOnlyFile):
    // extended attributes that the list keeps from being read are lost, and the message said so.
    CHECK(kept_entry_count == (says_loss ? 0 : entry_count));
    if (with_attribute) CHECK(kept_attribute == (!says_loss && !is_warned));
    if (test_failure_count != failure_count) {
        fprintf(stderr,
                "mode %04o, list %u, attribute %d: the process may %sread and may %swrite; the question %s; the file kept "
                "%u of %u list entries and %s attribute\n",
                mode, (uint32_t)list_kind, with_attribute, may_read ? "" : "not ", may_write ? "" : "not ",
                says_loss ? "says that the file loses both" : (may_write ? "was not asked" : "says nothing of a loss"),
                kept_entry_count, entry_count, kept_attribute ? "its" : "no");
    }
    CHECK(unlink(test_c_string(path)) == 0);
    arena_rewind(&files.arena, used_size);
}

// Every combination of the bits that let the owner, the group and the others read and write: for
// the process, which owns the file, only the owner's count.
static void test_permission_bits() {
    Counts counts = {};
    uint32_t case_index = 0;
    for (uint32_t owner = 0; owner < 4; owner += 1) {
        for (uint32_t group = 0; group < 4; group += 1) {
            for (uint32_t others = 0; others < 4; others += 1) {
                case_index += 1;
                if (memory_is_guarded() && case_index % 4 != 0 && group + others != 0) continue;
                uint32_t mode = (owner << 7) | (group << 4) | (others << 1);
                check_case(mode, ListKind::DenyExecute, true, &counts);
            }
        }
    }
    CHECK(counts.not_asked > 0 && counts.asked_plain > 0 && counts.asked_with_loss > 0);
}

// An access control list gives and takes what the bits say, and the question goes by what the
// process may do, not by the bits.
static void test_access_control_lists() {
    const uint32_t modes[6] = {0000, 0200, 0400, 0600, 0444, 0644};
    Counts counts = {};
    for (uint32_t kind = 0; kind < (uint32_t)ListKind::Count; kind += 1) {
        for (uint32_t index = 0; index < 6; index += 1) {
            for (uint32_t with_attribute = 0; with_attribute < 2; with_attribute += 1) {
                if (memory_is_guarded() && with_attribute == 0) continue;
                check_case(modes[index], (ListKind)kind, with_attribute == 1, &counts);
            }
        }
    }
    CHECK(counts.not_asked > 0 && counts.asked_plain > 0 && counts.asked_with_loss > 0);
}

int main() {
    app_tests_begin();
    tree = test_path(&files, "tree");
    CHECK(mkdir(test_c_string(tree), 0755) == 0);
    test_permission_bits();
    test_access_control_lists();
    test_files_end(&files);
    return test_finish("app_question_read_only");
}
