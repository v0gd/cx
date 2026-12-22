#include <cstdio>
#include <cstring>

#include "base/string.h"
#include "test.h"
#include "view/view.h"

// The two bracket rules of view.h, InsertLineTerminator between a pair of brackets and a closing
// bracket typed behind indentation, against a model written from the sentences of that contract:
// cases by hand and random texts, selections and options with fixed seeds. After every call the
// text and the carets are those of the model, one Undo gives back the text and the selections of
// before, and one Redo those of after.

constexpr uint64_t TEXT_CAPACITY = 1 << 16;
constexpr uint32_t SELECTION_CAPACITY = 16;

struct ModelSelection {
    uint64_t start_offset;
    uint64_t end_offset;
};

struct ModelText {
    uint8_t bytes[TEXT_CAPACITY];
    uint64_t size;
    ModelSelection selections[SELECTION_CAPACITY];
    uint32_t selection_count;
};

static bool model_is_indentation(uint8_t byte) {
    return byte == ' ' || byte == '\t';
}

static uint8_t model_closing_bracket(uint8_t opening) {
    if (opening == '{') return '}';
    if (opening == '(') return ')';
    return opening == '[' ? ']' : 0;
}

static uint8_t model_opening_bracket(uint8_t closing) {
    if (closing == '}') return '{';
    if (closing == ')') return '(';
    return closing == ']' ? '[' : 0;
}

static bool model_increases_indentation(const ViewOptions *options, uint8_t byte) {
    return byte != 0 && byte < 0x80 && string_find_byte(options->indent_increasing_characters, byte, 0) != INVALID_OFFSET;
}

static uint64_t model_line_start(const ModelText *text, uint64_t offset) {
    while (offset > 0 && text->bytes[offset - 1] != '\n') offset -= 1;
    return offset;
}

static void model_append(ModelText *text, const uint8_t *bytes, uint64_t size) {
    ASSERT(text->size + size <= TEXT_CAPACITY);
    memcpy(text->bytes + text->size, bytes, size);
    text->size += size;
}

// What one selection is replaced with, and how many bytes in front of it go as well.
struct ModelEdit {
    uint8_t inserted[2 * VIEW_INDENTATION_SIZE_LIMIT + VIEW_INDENT_WIDTH_LIMIT + 8];
    uint64_t inserted_size;
    uint64_t caret_size;            // the caret stands behind this many of the inserted bytes
    uint64_t removed_size_before;
};

static void model_edit_append(ModelEdit *edit, const uint8_t *bytes, uint64_t size) {
    ASSERT(edit->inserted_size + size <= sizeof(edit->inserted));
    memcpy(edit->inserted + edit->inserted_size, bytes, size);
    edit->inserted_size += size;
}

// How often the model applied each of the two rules.
static uint32_t model_between_count;
static uint32_t model_outdented_count;

static void model_insert_line_terminator(const ModelText *before, const ViewOptions *options, ModelSelection selection,
                                         ModelEdit *edit) {
    bool is_carriage_return = string_equals(options->line_terminator, string_literal("\r\n"));
    const uint8_t *terminator = (const uint8_t *)(is_carriage_return ? "\r\n" : "\n");
    uint64_t terminator_size = is_carriage_return ? 2 : 1;
    uint64_t line_start = model_line_start(before, selection.start_offset);
    uint64_t considered_size = minimum<uint64_t>(selection.start_offset - line_start, VIEW_INDENTATION_SIZE_LIMIT);
    uint64_t indentation_size = 0;
    while (indentation_size < considered_size && model_is_indentation(before->bytes[line_start + indentation_size])) {
        indentation_size += 1;
    }
    // The byte that decides about one level more: the last one in front of the caret that is no
    // indentation, among the bytes that are looked at.
    uint64_t deciding_offset = selection.start_offset;
    while (deciding_offset > selection.start_offset - considered_size &&
           model_is_indentation(before->bytes[deciding_offset - 1])) {
        deciding_offset -= 1;
    }
    bool is_deeper = deciding_offset > selection.start_offset - considered_size &&
                     model_increases_indentation(options, before->bytes[deciding_offset - 1]);
    uint8_t byte_in_front = selection.start_offset > line_start ? before->bytes[selection.start_offset - 1] : 0;
    uint8_t closing = model_increases_indentation(options, byte_in_front) ? model_closing_bracket(byte_in_front) : 0;
    bool is_between_brackets =
        closing != 0 && selection.end_offset < before->size && before->bytes[selection.end_offset] == closing;

    model_edit_append(edit, terminator, terminator_size);
    model_edit_append(edit, before->bytes + line_start, indentation_size);
    if (is_deeper) {
        uint8_t level[VIEW_INDENT_WIDTH_LIMIT];
        uint64_t level_size = 1;
        level[0] = '\t';
        if (options->should_indent_with_spaces) {
            level_size = clamp<uint32_t>(options->indent_width, 1, VIEW_INDENT_WIDTH_LIMIT);
            memset(level, ' ', level_size);
        }
        model_edit_append(edit, level, level_size);
    }
    edit->caret_size = edit->inserted_size;
    if (is_between_brackets) {
        model_between_count += 1;
        model_edit_append(edit, terminator, terminator_size);
        model_edit_append(edit, before->bytes + line_start, indentation_size);
    }
}

static void model_insert_text(const ModelText *before, const ViewOptions *options, String typed, ModelSelection selection,
                              uint64_t previous_end_offset, ModelEdit *edit) {
    model_edit_append(edit, typed.data, typed.size);
    edit->caret_size = typed.size;
    uint8_t opening = typed.size == 1 ? model_opening_bracket(typed.data[0]) : 0;
    if (opening == 0 || !model_increases_indentation(options, opening)) return;
    uint64_t line_start = model_line_start(before, selection.start_offset);
    uint64_t size_before = selection.start_offset - line_start;
    if (size_before == 0 || size_before > VIEW_INDENTATION_SIZE_LIMIT) return;
    for (uint64_t offset = line_start; offset < selection.start_offset; offset += 1) {
        if (!model_is_indentation(before->bytes[offset])) return;
    }
    uint64_t level_size = 0;
    if (before->bytes[selection.start_offset - 1] == '\t') {
        level_size = 1;
    } else {
        uint64_t indent_width = clamp<uint32_t>(options->indent_width, 1, VIEW_INDENT_WIDTH_LIMIT);
        while (level_size < indent_width && level_size < size_before &&
               before->bytes[selection.start_offset - 1 - level_size] == ' ') {
            level_size += 1;
        }
    }
    // A caret in front in the same indentation has taken its level already.
    edit->removed_size_before = minimum(level_size, selection.start_offset - previous_end_offset);
    if (edit->removed_size_before > 0) model_outdented_count += 1;
}

// `typed.data` null: InsertLineTerminator.
static void model_apply(const ModelText *before, const ViewOptions *options, String typed, ModelText *after) {
    after->size = 0;
    after->selection_count = before->selection_count;
    uint64_t copied_offset = 0;
    uint64_t previous_end_offset = 0;
    for (uint32_t index = 0; index < before->selection_count; index += 1) {
        ModelSelection selection = before->selections[index];
        static ModelEdit edit;
        edit.inserted_size = 0;
        edit.caret_size = 0;
        edit.removed_size_before = 0;
        if (typed.data == nullptr) {
            model_insert_line_terminator(before, options, selection, &edit);
        } else {
            model_insert_text(before, options, typed, selection, previous_end_offset, &edit);
        }
        uint64_t removed_start_offset = selection.start_offset - edit.removed_size_before;
        model_append(after, before->bytes + copied_offset, removed_start_offset - copied_offset);
        uint64_t caret_offset = after->size + edit.caret_size;
        model_append(after, edit.inserted, edit.inserted_size);
        after->selections[index] = {caret_offset, caret_offset};
        copied_offset = selection.end_offset;
        previous_end_offset = selection.end_offset;
    }
    model_append(after, before->bytes + copied_offset, before->size - copied_offset);
}

struct Subject {
    Document document;
    View view;
    Layout layout;
};

// A text in which '^' is a caret and '<' and '>' are the ends of a selection.
static void model_parse(const char *marked_text, ModelText *text) {
    *text = {};
    uint64_t selection_start_offset = 0;
    for (const char *byte = marked_text; *byte != 0; byte += 1) {
        if (*byte == '^' || *byte == '>') {
            ASSERT(text->selection_count < SELECTION_CAPACITY);
            text->selections[text->selection_count] = {*byte == '^' ? text->size : selection_start_offset, text->size};
            text->selection_count += 1;
        } else if (*byte == '<') {
            selection_start_offset = text->size;
        } else {
            text->bytes[text->size] = (uint8_t)*byte;
            text->size += 1;
        }
    }
}

static void subject_open(Subject *subject, const ModelText *text) {
    *subject = {};
    ASSERT(document_create(&subject->document, {text->bytes, text->size}, 0, nullptr));
    view_create(&subject->view);
    subject->layout.document = &subject->document;
    subject->layout.tab_width = 4;
    for (uint32_t index = 0; index < text->selection_count; index += 1) {
        ModelSelection selection = text->selections[index];
        if (index == 0) {
            view_select_range(&subject->view, &subject->document, selection.start_offset, selection.end_offset);
        } else {
            CHECK(view_add_selection(&subject->view, &subject->document, selection.start_offset, selection.end_offset) ==
                  ViewResult::Ok);
        }
    }
}

static void subject_close(Subject *subject) {
    view_destroy(&subject->view);
    document_destroy(&subject->document);
}

static void print_marked(const char *label, const uint8_t *bytes, uint64_t size, const ModelSelection *selections,
                         uint64_t selection_count) {
    fprintf(stderr, "  %s \"", label);
    for (uint64_t offset = 0; offset <= size; offset += 1) {
        for (uint64_t index = 0; index < selection_count; index += 1) {
            bool is_empty = selections[index].start_offset == selections[index].end_offset;
            if (selections[index].start_offset == offset) fprintf(stderr, is_empty ? "^" : "<");
            if (selections[index].end_offset == offset && !is_empty) fprintf(stderr, ">");
        }
        if (offset == size) break;
        uint8_t byte = bytes[offset];
        if (byte == '\n') {
            fprintf(stderr, "\\n");
        } else if (byte == '\r') {
            fprintf(stderr, "\\r");
        } else if (byte == '\t') {
            fprintf(stderr, "\\t");
        } else if (byte == 0) {
            fprintf(stderr, "\\0");
        } else {
            fprintf(stderr, "%c", byte);
        }
    }
    fprintf(stderr, "\"\n");
}

static uint8_t subject_bytes[TEXT_CAPACITY];

// Whether the document and the selections of the view are those of `text`; `label` says what is printed.
static bool subject_is(const Subject *subject, const ModelText *text, const char *label) {
    uint64_t size = subject->document.size;
    ASSERT(size <= TEXT_CAPACITY);
    document_read(&subject->document, 0, subject_bytes, size);
    bool is_equal = size == text->size && memcmp(subject_bytes, text->bytes, size) == 0 &&
                    subject->view.selections.count == text->selection_count;
    static ModelSelection selections[SELECTION_CAPACITY];
    uint64_t selection_count = minimum<uint64_t>(subject->view.selections.count, SELECTION_CAPACITY);
    for (uint64_t index = 0; index < selection_count; index += 1) {
        const Selection *selection = &subject->view.selections.items[index];
        selections[index] = {minimum(selection->anchor_offset, selection->caret_offset),
                             maximum(selection->anchor_offset, selection->caret_offset)};
        is_equal = is_equal && index < text->selection_count &&
                   selections[index].start_offset == text->selections[index].start_offset &&
                   selections[index].end_offset == text->selections[index].end_offset;
    }
    if (!is_equal) {
        print_marked(label, subject_bytes, size, selections, selection_count);
        print_marked("the model:", text->bytes, text->size, text->selections, text->selection_count);
    }
    return is_equal;
}

// The selections of the view as the model's: the view may have moved an offset to a cluster boundary.
static void model_take_selections(const Subject *subject, ModelText *text) {
    ASSERT(subject->view.selections.count <= SELECTION_CAPACITY);
    text->selection_count = (uint32_t)subject->view.selections.count;
    for (uint32_t index = 0; index < text->selection_count; index += 1) {
        const Selection *selection = &subject->view.selections.items[index];
        text->selections[index] = {minimum(selection->anchor_offset, selection->caret_offset),
                                   maximum(selection->anchor_offset, selection->caret_offset)};
    }
}

static ModelText before;
static ModelText after;

// One call on `before` with its selections; true when the view did what the model does, and undo
// and redo are exact and one group each.
static bool call_matches_model(const ViewOptions *options, String typed) {
    Subject subject;
    subject_open(&subject, &before);
    model_take_selections(&subject, &before);
    model_apply(&before, options, typed, &after);
    view_begin_undo_group(&subject.view, &subject.document);
    ViewResult result = typed.data == nullptr ? view_execute_command(&subject.view, &subject.document, &subject.layout,
                                                                     options, ViewCommand::InsertLineTerminator, false, 10)
                                              : view_insert_text(&subject.view, &subject.document, options, typed);
    bool is_expected = result == ViewResult::Ok && subject_is(&subject, &after, "the view:");
    result = view_execute_command(&subject.view, &subject.document, &subject.layout, options, ViewCommand::Undo, false, 10);
    is_expected = is_expected && result == ViewResult::Ok && subject_is(&subject, &before, "after undo:");
    // One group: nothing is left to undo.
    result = view_execute_command(&subject.view, &subject.document, &subject.layout, options, ViewCommand::Undo, false, 10);
    is_expected = is_expected && result == ViewResult::NothingToDo;
    result = view_execute_command(&subject.view, &subject.document, &subject.layout, options, ViewCommand::Redo, false, 10);
    is_expected = is_expected && result == ViewResult::Ok && subject_is(&subject, &after, "after redo:");
    if (!is_expected) {
        print_marked("before:", before.bytes, before.size, before.selections, before.selection_count);
        fprintf(stderr, "  %s, indent width %u, %s, increasing \"%.*s\"\n",
                typed.data == nullptr ? "InsertLineTerminator" : "typed text", options->indent_width,
                options->should_indent_with_spaces ? "spaces" : "tab characters",
                (int)options->indent_increasing_characters.size, (const char *)options->indent_increasing_characters.data);
    }
    subject_close(&subject);
    return is_expected;
}

static ViewOptions options_of(uint32_t indent_width, bool should_indent_with_spaces, const char *increasing) {
    ViewOptions options = {};
    options.indent_width = indent_width;
    options.should_indent_with_spaces = should_indent_with_spaces;
    options.line_terminator = string_literal("\n");
    options.indent_increasing_characters = string_from_c_string(increasing);
    return options;
}

// What the contract says, case by case, with the result written out: the model is held to it too.
struct HandCase {
    const char *before;
    const char *typed;   // null: InsertLineTerminator
    uint32_t indent_width;
    bool should_indent_with_spaces;
    const char *increasing;
    const char *after;
};

static const HandCase HAND_CASES[] = {
    // Return between a pair: the caret one level deeper, the closing bracket on a line of its own.
    {"f() {^}", nullptr, 4, true, "{[(", "f() {\n    ^\n}"},
    {"    f() {^}", nullptr, 4, true, "{[(", "    f() {\n        ^\n    }"},
    {"\tf(^)", nullptr, 4, false, "{[(", "\tf(\n\t\t^\n\t)"},
    {"  x = [^]", nullptr, 2, true, "{[(", "  x = [\n    ^\n  ]"},
    {"x = [^]", nullptr, 8, true, "{[(", "x = [\n        ^\n]"},
    // With text behind the closing bracket, and with a selection between the brackets.
    {"f({^}) + 1", nullptr, 4, true, "{[(", "f({\n    ^\n}) + 1"},
    {"  {<abc>}", nullptr, 4, true, "{[(", "  {\n      ^\n  }"},
    // Not a pair: other kinds, a space between, nothing behind, plain text.
    {"(^]", nullptr, 4, true, "{[(", "(\n    ^]"},
    {"{ ^}", nullptr, 4, true, "{[(", "{ \n    ^}"},
    {"{^ }", nullptr, 4, true, "{[(", "{\n    ^ }"},
    {"{^", nullptr, 4, true, "{[(", "{\n    ^"},
    {"^}", nullptr, 4, true, "{[(", "\n^}"},
    {"  {^}", nullptr, 4, true, "", "  {\n  ^}"},
    {"  (^)", nullptr, 4, true, "{", "  (\n  ^)"},
    // Many carets, each pair of its own.
    {"{^}\n  [^]", nullptr, 2, true, "{[(", "{\n  ^\n}\n  [\n    ^\n  ]"},
    {"{^}{^}", nullptr, 4, true, "{[(", "{\n    ^\n}{\n    ^\n}"},
    // A closing bracket behind indentation takes one level away.
    {"    ^", "}", 4, true, "{[(", "}^"},
    {"        ^", "}", 4, true, "{[(", "    }^"},
    {"\t\t^", ")", 4, false, "{[(", "\t)^"},
    {"  ^", "]", 2, true, "{[(", "]^"},
    {"                ^", "}", 8, true, "{[(", "        }^"},
    // Shorter than one level, a mixture, text behind the caret, a selection.
    {"  ^", "}", 4, true, "{[(", "}^"},
    {"\t  ^", "}", 4, true, "{[(", "\t}^"},
    {"  \t^", "}", 4, true, "{[(", "  }^"},
    {"    ^ + 1", "}", 4, true, "{[(", "}^ + 1"},
    {"    <abc>", "}", 4, true, "{[(", "}^"},
    // Tab characters are the document's indentation, the line has spaces: the spaces go.
    {"      ^", "}", 4, false, "{[(", "  }^"},
    // Nothing special: text in front, no indentation, another character, plain text, a bracket
    // that does not indent in this document, more than one byte.
    {"    x^", "}", 4, true, "{[(", "    x}^"},
    {"^", "}", 4, true, "{[(", "}^"},
    {"    ^", "x", 4, true, "{[(", "    x^"},
    {"    ^", "{", 4, true, "{[(", "    {^"},
    {"    ^", "}", 4, true, "", "    }^"},
    {"    ^", ")", 4, true, "{", "    )^"},
    {"    ^", "})", 4, true, "{[(", "    })^"},
    // Two carets in one indentation: the second takes what the first left.
    {"    ^    ^", "}", 4, true, "{[(", "}^}^"},
    {"  ^      ^", "}", 4, true, "{[(", "}^  }^"},
    {"    ^\n    ^\nx^", "}", 4, true, "{[(", "}^\n}^\nx}^"},
};

static void test_cases_by_hand() {
    for (uint32_t index = 0; index < sizeof(HAND_CASES) / sizeof(HAND_CASES[0]); index += 1) {
        const HandCase *hand_case = &HAND_CASES[index];
        ViewOptions options =
            options_of(hand_case->indent_width, hand_case->should_indent_with_spaces, hand_case->increasing);
        model_parse(hand_case->before, &before);
        static ModelText expected;
        model_parse(hand_case->after, &expected);
        String typed = hand_case->typed == nullptr ? String{} : string_from_c_string(hand_case->typed);
        bool is_expected = call_matches_model(&options, typed);
        // `after` is what the model made: the same as what the contract says.
        is_expected = is_expected && after.size == expected.size && memcmp(after.bytes, expected.bytes, after.size) == 0 &&
                      after.selection_count == expected.selection_count &&
                      memcmp(after.selections, expected.selections, after.selection_count * sizeof(ModelSelection)) == 0;
        CHECK(is_expected);
        if (!is_expected) {
            fprintf(stderr, "  case %u by hand\n", index);
            print_marked("the model:", after.bytes, after.size, after.selections, after.selection_count);
            print_marked("the contract:", expected.bytes, expected.size, expected.selections, expected.selection_count);
        }
    }
}

// A byte that is no text: nothing in a document makes it a closing bracket.
static void test_zero_byte_is_no_bracket() {
    const char *increasing[] = {"", "{", "{[(", "{[(:"};
    for (uint32_t index = 0; index < 4; index += 1) {
        ViewOptions options = options_of(4, true, increasing[index]);
        model_parse("    ^\n\t^", &before);
        uint8_t zero_byte = 0;
        CHECK(call_matches_model(&options, {&zero_byte, 1}));
        CHECK(after.size == before.size + 2);
    }
}

// More in front of the caret than the bytes that are looked at: the indentation is that of the
// start of the line, the bracket in front of the caret still opens the pair.
static void test_long_line() {
    ViewOptions options = options_of(4, true, "{[(");
    before = {};
    memset(before.bytes, ' ', 8);
    memset(before.bytes + 8, 'x', 2 * VIEW_INDENTATION_SIZE_LIMIT);
    before.size = 8 + 2 * VIEW_INDENTATION_SIZE_LIMIT;
    before.bytes[before.size] = '{';
    before.bytes[before.size + 1] = '}';
    before.size += 2;
    before.selections[0] = {before.size - 1, before.size - 1};
    before.selection_count = 1;
    CHECK(call_matches_model(&options, {}));
    // One level deeper than eight spaces, and the closing bracket behind eight spaces.
    CHECK(after.size == before.size + 1 + 12 + 1 + 8 && after.bytes[after.size - 1] == '}' &&
          after.bytes[after.size - 2] == ' ' && after.bytes[after.size - 10] == '\n');
    // Indentation longer than what is looked at: a closing bracket takes nothing.
    memset(before.bytes, '\t', VIEW_INDENTATION_SIZE_LIMIT + 1);
    before.size = VIEW_INDENTATION_SIZE_LIMIT + 1;
    before.selections[0] = {before.size, before.size};
    CHECK(call_matches_model(&options, string_literal("}")));
    CHECK(after.size == before.size + 1);
    before.size -= 1;
    before.selections[0] = {before.size, before.size};
    CHECK(call_matches_model(&options, string_literal("}")));
    CHECK(after.size == before.size);
}

static void test_random_texts() {
    static const char *const atoms[] = {"{",    "}",  "(",  ")",   "[",      "]",        " ",    "  ",
                                        "    ", "\t", "x",  "ab",  ":",      "\xC3\xA9", "\n",   "\n",
                                        "{}",   "()", "[]", "{\n", "\n    ", "\n\t",     "\n  ", "\n        "};
    static const char *const typed_texts[] = {"}", ")", "]", "x", "{", "})", " "};
    static const char *const increasing[] = {"{[(", "{[(:", "", "{", "(["};
    static const uint32_t indent_widths[] = {1, 2, 4, 8, 0, 100};
    uint64_t seed = 0x627261636B657473ull;
    model_between_count = 0;
    model_outdented_count = 0;
    for (uint32_t round = 0; round < 6000; round += 1) {
        bool has_carriage_returns = random_next(&seed) % 4 == 0;
        before = {};
        static uint64_t boundaries[1024];
        uint32_t boundary_count = 1;
        boundaries[0] = 0;
        uint32_t atom_count = 1 + (uint32_t)(random_next(&seed) % 24);
        for (uint32_t index = 0; index < atom_count; index += 1) {
            const char *atom = atoms[random_next(&seed) % (sizeof(atoms) / sizeof(atoms[0]))];
            for (const char *byte = atom; *byte != 0; byte += 1) {
                if (*byte == '\n' && has_carriage_returns) {
                    before.bytes[before.size] = '\r';
                    before.size += 1;
                }
                before.bytes[before.size] = (uint8_t)*byte;
                before.size += 1;
                // A caret stands neither inside a code point nor inside a line terminator.
                bool is_boundary = ((uint8_t)byte[1] & 0xC0) != 0x80;
                if (is_boundary) {
                    boundaries[boundary_count] = before.size;
                    boundary_count += 1;
                }
            }
        }
        // Selections in ascending order with at least one cluster between two of them.
        uint32_t wanted_count = 1 + (uint32_t)(random_next(&seed) % 5);
        uint32_t boundary = (uint32_t)(random_next(&seed) % boundary_count);
        while (before.selection_count < wanted_count && boundary < boundary_count) {
            uint32_t end_boundary = boundary;
            if (random_next(&seed) % 4 == 0)
                end_boundary = minimum(boundary + 1 + (uint32_t)(random_next(&seed) % 3), boundary_count - 1);
            before.selections[before.selection_count] = {boundaries[boundary], boundaries[end_boundary]};
            before.selection_count += 1;
            boundary = end_boundary + 1 + (uint32_t)(random_next(&seed) % 4);
        }
        ViewOptions options = options_of(indent_widths[random_next(&seed) % 6], random_next(&seed) % 2 == 0,
                                         increasing[random_next(&seed) % 5]);
        if (has_carriage_returns) options.line_terminator = string_literal("\r\n");
        String typed = {};
        if (random_next(&seed) % 2 == 0) typed = string_from_c_string(typed_texts[random_next(&seed) % 7]);
        bool is_expected = call_matches_model(&options, typed);
        CHECK(is_expected);
        if (!is_expected) fprintf(stderr, "  round %u\n", round);
    }
    // The random texts reach both rules often enough to mean something.
    printf("random texts: a closing bracket took indentation away %u times, a caret stood between a pair %u times\n",
           model_outdented_count, model_between_count);
    CHECK(model_outdented_count > 300 && model_between_count > 100);
}

int32_t main() {
    test_cases_by_hand();
    test_zero_byte_is_no_bracket();
    test_long_line();
    test_random_texts();
    return test_finish("view_brackets");
}
