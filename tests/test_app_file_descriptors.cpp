#include <sys/resource.h>

#include "app/app.h"
#include "app_test_helpers.h"

// The process can open no more files, as when the watches of many projects hold every file
// descriptor it is allowed. A save and a load say so in words the user can act on, the file and
// the document stay what they are, and with descriptors again the same save works.
static void test_save_without_file_descriptors() {
    String tree = test_path(&files, "tree");
    CHECK(mkdir(test_c_string(tree), 0755) == 0);
    String path = join(tree, "file.txt");
    String other_path = join(tree, "other.txt");
    CHECK(test_file_write(path, string_literal("old\n")) && test_file_write(other_path, string_literal("other\n")));
    app_begin(1000, 500, 1.0f, &path, 1);
    uint32_t document_index = active_document();
    CHECK(run("text new \nwait") && app_document_is_unsaved(&app, document_index));

    struct rlimit old_limit;
    CHECK(getrlimit(RLIMIT_NOFILE, &old_limit) == 0);
    struct rlimit no_limit = old_limit;
    no_limit.rlim_cur = 0;
    CHECK(setrlimit(RLIMIT_NOFILE, &no_limit) == 0);
    bool is_run = run("key Command+S\nwait");
    bool is_said = message_is("file.txt was not saved: too many files are open; close a project first");
    bool is_error = app.status_line.message_kind == MessageKind::Error;
    bool is_refused = !app_open_path(&app, other_path) || run("wait");
    bool is_load_said = message_starts_with("cannot load ") &&
                        string_ends_with(status_line_message(&app),
                                         string_literal("other.txt: too many files are open; close a project first"));
    CHECK(setrlimit(RLIMIT_NOFILE, &old_limit) == 0);
    CHECK(is_run && is_said && is_error && is_refused && is_load_said);
    CHECK(test_file_equals(path, string_literal("old\n")) && test_directory_entry_count(tree) == 2);
    CHECK(app_document_is_unsaved(&app, document_index) && active_document() == document_index);

    CHECK(run("key Command+S\nwait") && message_is("saved file.txt"));
    CHECK(test_file_equals(path, string_literal("new old\n")) && !app_document_is_unsaved(&app, document_index));
    app_end();
}

int main() {
    app_tests_begin();
    platform_test_silence_watches(true);
    test_save_without_file_descriptors();
    test_files_end(&files);
    return test_finish("app_file_descriptors");
}
