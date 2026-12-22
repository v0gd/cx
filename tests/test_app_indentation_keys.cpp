#include <sys/stat.h>

#include "app_test_helpers.h"

// Tab, Outdent and Return through the application in documents of every indentation style: what
// the status line says the style is, and what the keys then write.

static String tree;
static String settings_path;

static void write_settings(const char *text) {
    CHECK(file_write_all(settings_path, string_from_c_string(text)) == FileResult::Ok);
}

static void begin_with_file(const char *name, const char *content) {
    StringBuilder path = string_builder_create(2048, &files.arena);
    string_builder_append(&path, tree);
    string_builder_append(&path, string_literal("/"));
    string_builder_append(&path, string_from_c_string(name));
    String file_path = string_builder_string(&path);
    CHECK(test_file_write(file_path, string_from_c_string(content)));
    app_begin(1000, 600, 1.0f, &file_path, 1);
    CHECK(active_file_is(name) && app.focus == Focus::EditorArea);
}

static bool document_is(const char *expected) {
    uint64_t used_size = files.arena.used_size;
    String bytes = document_bytes(&app.documents[active_document()].document, &files.arena);
    bool is_equal = string_equals(bytes, string_from_c_string(expected));
    if (!is_equal) {
        printf("  the document is:\n%.*s\n  expected:\n%s\n", (int)bytes.size, (const char *)bytes.data, expected);
    }
    arena_rewind(&files.arena, used_size);
    return is_equal;
}

static void test_tab_characters() {
    begin_with_file("tab_characters.cpp", "void f() {\n\tg();\n}\n");
    CHECK(status_has_item("tab characters"));
    // Return behind a bracket goes one level deeper, Return elsewhere keeps the level.
    CHECK(run("key Command+Right\nkey Return\ntext if (a) {\nkey Return\ntext h();\nkey Return\ntext }\nkey Shift+Tab\n"));
    CHECK(document_is("void f() {\n\tif (a) {\n\t\th();\n\t}\n\tg();\n}\n"));
    // Tab at a caret is one tab character wherever the caret stands.
    CHECK(run("text x\nkey Tab\ntext y\n"));
    CHECK(document_is("void f() {\n\tif (a) {\n\t\th();\n\t}x\ty\n\tg();\n}\n"));
    app_end();
}

struct SpacesCase {
    const char *name;
    const char *content;
    const char *item;
    const char *after_return;
    const char *after_tab;
    const char *after_outdent;
};

static void test_spaces() {
    SpacesCase cases[] = {
        {"two.py", "def f(x):\n  if x:\n    return 1\n", "2 spaces", "def f(x):\n  \n  if x:\n    return 1\n",
         "def f(x):\n  a \n  if x:\n    return 1\n", "def f(x):\na \n  if x:\n    return 1\n"},
        {"four.py", "def f(x):\n    if x:\n        return 1\n", "4 spaces", "def f(x):\n    \n    if x:\n        return 1\n",
         "def f(x):\n    a   \n    if x:\n        return 1\n", "def f(x):\na   \n    if x:\n        return 1\n"},
        {"eight.py", "def f(x):\n        if x:\n                return 1\n", "8 spaces",
         "def f(x):\n        \n        if x:\n                return 1\n",
         "def f(x):\n        a       \n        if x:\n                return 1\n",
         "def f(x):\na       \n        if x:\n                return 1\n"},
    };
    for (const SpacesCase &spaces_case : cases) {
        begin_with_file(spaces_case.name, spaces_case.content);
        CHECK(status_has_item(spaces_case.item));
        // Behind the colon of Python the new line is one level deeper.
        CHECK(run("key Command+Right\nkey Return\n") && document_is(spaces_case.after_return));
        // Tab fills up to the next level, counted in cells.
        CHECK(run("text a\nkey Tab\n") && document_is(spaces_case.after_tab));
        CHECK(run("key Shift+Tab\n") && document_is(spaces_case.after_outdent));
        app_end();
    }
}

// Lines that begin with tab characters and lines that begin with spaces in one document: the
// majority decides what is typed, and Outdent takes whichever of the two a line begins with.
static void test_mixture() {
    begin_with_file("mixture.js", "function f() {\n\tif (x) {\n\t    return 1;\n    }\n  return 2;\n}\n");
    CHECK(status_has_item("2 spaces"));
    CHECK(run("key Command+A\nkey Tab\n"));
    CHECK(document_is("  function f() {\n  \tif (x) {\n  \t    return 1;\n      }\n    return 2;\n  }\n"));
    CHECK(run("key Shift+Tab\nkey Shift+Tab\n"));
    CHECK(document_is("function f() {\nif (x) {\n    return 1;\n  }\nreturn 2;\n}\n"));
    app_end();
}

static void test_many_carets() {
    begin_with_file("carets.cpp", "a\n    b\nc\n");
    CHECK(status_has_item("4 spaces"));
    CHECK(run("key Command+Right\nkey Option+Command+Down\nkey Option+Command+Down\n"));
    CHECK(app.tabs[app_active_tab(&app)].view.selections.count == 3);
    // The carets stand in cell 1 of their rows, in the second line inside its indentation: every
    // caret fills up to the next level, and Return copies the indentation in front of the caret.
    CHECK(run("key Tab\ntext |\n") && document_is("a   |\n    |   b\nc   |\n"));
    CHECK(run("key Return\n") && document_is("a   |\n\n    |\n       b\nc   |\n\n"));
    app_end();
}

// A selection that ends at a line start does not touch that line.
static void test_selection_to_line_start() {
    begin_with_file("selection.cpp", "a\n    b\nc\nd\n");
    CHECK(run("key Shift+Down\nkey Shift+Down\nkey Tab\n") && document_is("    a\n        b\nc\nd\n"));
    CHECK(run("key Shift+Tab\n") && document_is("a\n    b\nc\nd\n"));
    // A selection inside one line indents the line, it is not replaced.
    CHECK(run("key Escape\nkey Command+Down\nkey Up\nkey Shift+Right\nkey Tab\n") && document_is("a\n    b\nc\n    d\n"));
    app_end();
}

// gofmt writes tab characters: a Go document that has no indented line yet starts that way, one
// that has indented lines keeps what it has, and without detection the settings count.
static void test_go() {
    begin_with_file("unindented.go", "package main\n\nfunc main() {\n}\n");
    CHECK(status_has_item("tab characters"));
    CHECK(run("key Down\nkey Down\nkey Command+Right\nkey Return\ntext x := 1\n"));
    CHECK(document_is("package main\n\nfunc main() {\n\tx := 1\n}\n"));
    app_end();

    begin_with_file("spaces.go", "package main\n\nfunc main() {\n  x := 1\n}\n");
    CHECK(status_has_item("2 spaces"));
    app_end();

    begin_with_file("unindented.py", "import os\n");
    CHECK(status_has_item("4 spaces"));
    app_end();

    write_settings("detect_indentation = false\nindent_width = 3\n");
    begin_with_file("settings.go", "package main\n\nfunc main() {\n}\n");
    CHECK(status_has_item("3 spaces"));
    app_end();
    write_settings("");
}

int main() {
    app_tests_begin();
    platform_test_silence_watches(true);
    tree = test_path(&files, "tree");
    CHECK(mkdir(test_c_string(tree), 0755) == 0);
    String settings_directory = {};
    CHECK(user_directory_path(UserDirectory::Settings, &files.arena, &settings_directory) == FileResult::Ok);
    if (!string_starts_with(settings_directory, files.user_directory)) {
        fprintf(stderr, "the settings directory is not inside the test directory\n");
        return 1;
    }
    StringBuilder path = string_builder_create(2048, &files.arena);
    string_builder_append(&path, settings_directory);
    string_builder_append(&path, string_literal("/settings"));
    settings_path = string_builder_string(&path);

    test_tab_characters();
    test_spaces();
    test_mixture();
    test_many_carets();
    test_selection_to_line_start();
    test_go();

    test_files_end(&files);
    return test_finish("app_indentation_keys");
}
