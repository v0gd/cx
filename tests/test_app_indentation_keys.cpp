#include <sys/stat.h>

#include "app_test_helpers.h"

// Tab, Outdent, Return and the closing brackets through the application in documents of every
// indentation style: what the status line says the style is, and what the keys then write.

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
    // Return behind a bracket goes one level deeper, Return elsewhere keeps the level, and the
    // closing bracket takes its level back by itself.
    CHECK(run("key Command+Right\nkey Return\ntext if (a) {\nkey Return\ntext h();\nkey Return\ntext }\n"));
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

// `pattern` with every '>' as one level of indentation.
static const char *with_levels(const char *pattern, const char *level) {
    static char texts[4][1024];
    static uint32_t next_text = 0;
    char *text = texts[next_text % 4];
    next_text += 1;
    uint64_t size = 0;
    for (const char *at = pattern; *at != 0; at += 1) {
        const char *piece = *at == '>' ? level : at;
        uint64_t piece_size = *at == '>' ? strlen(level) : 1;
        ASSERT(size + piece_size < sizeof(texts[0]));
        memcpy(text + size, piece, piece_size);
        size += piece_size;
    }
    text[size] = 0;
    return text;
}

struct BracketStyle {
    const char *name;
    const char *item;
    const char *level;
};

// Return between two brackets and a closing bracket behind nothing but indentation, in every
// indentation style a document can have, each with undo and redo.
static void test_brackets() {
    BracketStyle styles[] = {
        {"brackets_tab.cpp", "tab characters", "\t"},
        {"brackets_2.cpp", "2 spaces", "  "},
        {"brackets_4.cpp", "4 spaces", "    "},
        {"brackets_8.cpp", "8 spaces", "        "},
    };
    for (const BracketStyle &style : styles) {
        const char *level = style.level;
        begin_with_file(style.name, with_levels("void f() {\n>g();\n}\n", level));
        CHECK(status_has_item(style.item));
        // The caret's line is one level deeper than the line of the opening bracket, and the
        // closing bracket is on a line of its own, as far in as that line.
        CHECK(run("key Down\nkey Command+Right\nkey Return\ntext if (a) {}\nkey Left\nkey Return\n"));
        CHECK(document_is(with_levels("void f() {\n>g();\n>if (a) {\n>>\n>}\n}\n", level)));
        CHECK(run("text a = [];\nkey Left\nkey Left\nkey Return\ntext 1\n"));
        CHECK(document_is(with_levels("void f() {\n>g();\n>if (a) {\n>>a = [\n>>>1\n>>];\n>}\n}\n", level)));
        // One undo takes the two line terminators and the indentation away together.
        CHECK(run("key Command+Z\nkey Command+Z\n"));
        CHECK(document_is(with_levels("void f() {\n>g();\n>if (a) {\n>>a = [];\n>}\n}\n", level)));
        CHECK(run("key Shift+Command+Z\ntext 2\n"));
        CHECK(document_is(with_levels("void f() {\n>g();\n>if (a) {\n>>a = [\n>>>2\n>>];\n>}\n}\n", level)));
        CHECK(run("key Right\nkey Left\ntext (\ntext )\nkey Left\nkey Return\n"));
        CHECK(document_is(with_levels("void f() {\n>g();\n>if (a) {\n>>a = [\n>>>2(\n>>>>\n>>>)\n>>];\n>}\n}\n", level)));
        CHECK(run("key Command+Z\nkey Command+Z\n"));
        CHECK(document_is(with_levels("void f() {\n>g();\n>if (a) {\n>>a = [\n>>>2\n>>];\n>}\n}\n", level)));

        // A closing bracket where the line holds only indentation in front of the caret: the line
        // loses one level first, whichever bracket it is and whatever stands behind the caret.
        CHECK(run("key Return\ntext )\n"));
        CHECK(document_is(with_levels("void f() {\n>g();\n>if (a) {\n>>a = [\n>>>2\n>>)\n>>];\n>}\n}\n", level)));
        // The level and the bracket are one undo group.
        CHECK(run("key Command+Z\n"));
        CHECK(document_is(with_levels("void f() {\n>g();\n>if (a) {\n>>a = [\n>>>2\n>>>\n>>];\n>}\n}\n", level)));
        CHECK(run("key Shift+Command+Z\n"));
        CHECK(document_is(with_levels("void f() {\n>g();\n>if (a) {\n>>a = [\n>>>2\n>>)\n>>];\n>}\n}\n", level)));
        CHECK(run("key Command+Z\ntext ]\ntext }\n"));
        // The second bracket has the first one in front of it: it is typed as it is.
        CHECK(document_is(with_levels("void f() {\n>g();\n>if (a) {\n>>a = [\n>>>2\n>>]}\n>>];\n>}\n}\n", level)));
        // In front of the text of a line, with the rest of the line behind the caret.
        CHECK(run("key Down\nkey Command+Left\n"));
        View *view = &app.tabs[app_active_tab(&app)].view;
        Document *document = &app.documents[active_document()].document;
        uint64_t line_start_offset = document_line_range(document, 6).start_offset;
        view_select_range(view, document, line_start_offset + 2 * strlen(level), line_start_offset + 2 * strlen(level));
        CHECK(run("text }\n"));
        CHECK(document_is(with_levels("void f() {\n>g();\n>if (a) {\n>>a = [\n>>>2\n>>]}\n>}];\n>}\n}\n", level)));
        // Behind text, a closing bracket is a character like any other.
        CHECK(run("key Command+Right\ntext }\nkey Up\nkey Up\nkey Command+Right\ntext )\n"));
        CHECK(document_is(with_levels("void f() {\n>g();\n>if (a) {\n>>a = [\n>>>2)\n>>]}\n>}];}\n>}\n}\n", level)));
        app_end();
    }
}

// In a document that holds both, a level is what stands in front of the caret: a tab character,
// or else spaces of the document's width. Return copies the indentation of the line as it is.
static void test_brackets_in_a_mixture() {
    begin_with_file("mixture_brackets.js", "function f() {\n\tif (x) {\n\t    return 1;\n    }\n  return 2;\n}\n");
    CHECK(status_has_item("2 spaces"));
    CHECK(run("key Down\nkey Command+Right\nkey Return\n"));
    CHECK(document_is("function f() {\n\tif (x) {\n\t  \n\t    return 1;\n    }\n  return 2;\n}\n"));
    CHECK(run("text }\n"));
    CHECK(document_is("function f() {\n\tif (x) {\n\t}\n\t    return 1;\n    }\n  return 2;\n}\n"));
    CHECK(run("key Return\ntext ]\n"));
    CHECK(document_is("function f() {\n\tif (x) {\n\t}\n]\n\t    return 1;\n    }\n  return 2;\n}\n"));
    // Five spaces lose two, a tab character behind spaces goes alone.
    CHECK(run("key Return\ntext      \ntext )\nkey Return\n"));
    editing_insert_text(&app, string_literal("\t"));
    CHECK(run("text }\n"));
    CHECK(document_is("function f() {\n\tif (x) {\n\t}\n]\n   )\n   }\n\t    return 1;\n    }\n  return 2;\n}\n"));
    // Between brackets on a line that begins with a tab character and spaces.
    CHECK(run("key Down\nkey Command+Right\ntext  g()\nkey Left\nkey Return\ntext y\n"));
    CHECK(document_is("function f() {\n\tif (x) {\n\t}\n]\n   )\n   }\n\t    return 1; g(\n\t      y\n\t    )\n    }\n  "
                      "return 2;\n}\n"));
    app_end();
}

static void test_brackets_at_many_carets() {
    begin_with_file("bracket_carets.cpp", "{\n    a\n    b\n    c\n}\n");
    CHECK(status_has_item("4 spaces"));
    CHECK(run("key Down\nkey Command+Right\nkey Option+Command+Down\nkey Option+Command+Down\n"));
    View *view = &app.tabs[app_active_tab(&app)].view;
    Document *document = &app.documents[active_document()].document;
    CHECK(view->selections.count == 3);
    CHECK(run("key Return\ntext }\n") && document_is("{\n    a\n}\n    b\n}\n    c\n}\n}\n"));
    CHECK(run("text {}\nkey Left\nkey Return\ntext x\n"));
    CHECK(document_is("{\n    a\n}{\n    x\n}\n    b\n}{\n    x\n}\n    c\n}{\n    x\n}\n}\n"));
    CHECK(view->selections.count == 3);
    // Back to the brackets side by side with the carets between them, and forward again.
    CHECK(run("key Command+Z\nkey Command+Z\n") && document_is("{\n    a\n}{}\n    b\n}{}\n    c\n}{}\n}\n"));
    CHECK(view->selections.count == 3 && view->selections.items[0].caret_offset == 10);
    CHECK(run("key Shift+Command+Z\n") && document_is("{\n    a\n}{\n    \n}\n    b\n}{\n    \n}\n    c\n}{\n    \n}\n}\n"));
    CHECK(view->selections.count == 3 && view->selections.items[0].caret_offset == 15);
    app_end();

    // Two carets in the indentation of one line: each takes the level in front of it, in the
    // second line the second one only the two spaces that the first one left.
    begin_with_file("one_line.cpp", "{\n            a\n      b\n}\n");
    view = &app.tabs[app_active_tab(&app)].view;
    document = &app.documents[active_document()].document;
    view_select_range(view, document, 6, 6);
    CHECK(view_add_selection(view, document, 10, 10) == ViewResult::Ok);
    CHECK(view_add_selection(view, document, 18, 18) == ViewResult::Ok);
    CHECK(view_add_selection(view, document, 20, 20) == ViewResult::Ok);
    CHECK(run("text )\n") && document_is("{\n))    a\n))  b\n}\n"));
    CHECK(run("key Command+Z\n") && document_is("{\n            a\n      b\n}\n"));
    CHECK(view->selections.count == 4 && view->selections.items[3].caret_offset == 20);
    app_end();
}

// A selection is replaced like a caret that stands where it starts: the brackets are the bytes
// around it, and the indentation is the one in front of it.
static void test_brackets_around_a_selection() {
    begin_with_file("bracket_selection.cpp", "{\n    f(old, older);\n        gone();\n}\n");
    CHECK(status_has_item("4 spaces"));
    View *view = &app.tabs[app_active_tab(&app)].view;
    Document *document = &app.documents[active_document()].document;
    view_select_range(view, document, 8, 18);
    CHECK(run("key Return\ntext new\n") && document_is("{\n    f(\n        new\n    );\n        gone();\n}\n"));
    CHECK(run("key Command+Z\nkey Command+Z\n") && document_is("{\n    f(old, older);\n        gone();\n}\n"));
    CHECK(view->selections.count == 1 && view->selections.items[0].anchor_offset == 8 &&
          view->selections.items[0].caret_offset == 18);
    // Behind the opening bracket alone, Return is the one of before.
    view_select_range(view, document, 8, 13);
    CHECK(run("key Return\n") && document_is("{\n    f(\n        older);\n        gone();\n}\n"));
    CHECK(run("key Command+Z\n"));
    // The text of the second line replaced by a closing bracket.
    view_select_range(view, document, 29, 36);
    CHECK(run("text }\n") && document_is("{\n    f(old, older);\n    }\n}\n"));
    CHECK(run("key Command+Z\n") && document_is("{\n    f(old, older);\n        gone();\n}\n"));
    CHECK(run("key Shift+Command+Z\n") && document_is("{\n    f(old, older);\n    }\n}\n"));
    app_end();
}

// Plain text has no brackets that indent: Return copies the indentation and nothing else happens.
static void test_brackets_in_plain_text() {
    begin_with_file("notes.txt", "list {}\n    item\n");
    CHECK(run("key Command+Right\nkey Left\nkey Return\n") && document_is("list {\n}\n    item\n"));
    CHECK(run("key Command+Down\nkey Up\nkey Command+Right\nkey Return\ntext }\ntext )\ntext ]\n"));
    CHECK(document_is("list {\n}\n    item\n    })]\n"));
    app_end();
}

// Both bracket rules in a document of every language, by the name of its file.
static void test_brackets_in_every_language() {
    const char *names[] = {"a.cpp", "a.c", "a.h", "a.hpp", "a.py", "a.sh", "a.go", "a.js", "a.ts", "a.tsx"};
    for (uint32_t index = 0; index < sizeof(names) / sizeof(names[0]); index += 1) {
        begin_with_file(names[index], "f {}\n    y\n");
        CHECK(status_has_item("4 spaces"));
        CHECK(run("key Command+Right\nkey Left\nkey Return\ntext x\n") && document_is("f {\n    x\n}\n    y\n"));
        CHECK(run("key Command+Down\nkey Up\nkey Command+Right\nkey Return\ntext }\n"));
        bool is_expected = document_is("f {\n    x\n}\n    y\n}\n");
        CHECK(is_expected);
        if (!is_expected) printf("  in %s\n", names[index]);
        // Each of the two is one undo group.
        CHECK(run("key Command+Z\n") && document_is("f {\n    x\n}\n    y\n    \n"));
        CHECK(run("key Command+Z\nkey Command+Z\nkey Command+Z\n") && document_is("f {}\n    y\n"));
        app_end();
    }
}

static void send_text_event(PlatformEventKind kind, const char *text) {
    PlatformEvent event = {};
    event.kind = kind;
    event.text = string_from_c_string(text);
    event.composition_selection_offset = (uint32_t)event.text.size;
    app_run_frame(&app, &event, 1);
}

// A closing bracket that an input method commits is typed text: it takes its level. While it is
// only composed, the document keeps its indentation.
static void test_closing_bracket_of_an_input_method() {
    begin_with_file("composed.cpp", "f {\n    \n");
    CHECK(run("key Down\nkey Command+Right\n"));
    send_text_event(PlatformEventKind::TextComposition, "}");
    CHECK(document_is("f {\n    \n"));
    send_text_event(PlatformEventKind::TextInput, "}");
    CHECK(document_is("f {\n}\n"));
    CHECK(run("key Command+Z\n") && document_is("f {\n    \n"));
    // Return between a pair ends a composition that stands there and then opens the pair.
    CHECK(run("key Command+Up\nkey Command+Right\ntext }\nkey Left\n") && document_is("f {}\n    \n"));
    send_text_event(PlatformEventKind::TextComposition, "k");
    CHECK(run("key Return\n"));
    CHECK(document_is("f {\n    \n}\n    \n") && app.editing.composition_size == 0);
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
    test_brackets();
    test_brackets_in_a_mixture();
    test_brackets_at_many_carets();
    test_brackets_around_a_selection();
    test_brackets_in_plain_text();
    test_brackets_in_every_language();
    test_closing_bracket_of_an_input_method();
    test_go();

    test_files_end(&files);
    return test_finish("app_indentation_keys");
}
