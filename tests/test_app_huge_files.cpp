#include "test_app_huge_files_measure.h"

// Opening, looking around and closing: one case per file.
static void run_open_case(const char *name, const char *file_name, HugeFileKind kind, uint64_t size, String pattern,
                          bool is_long_line) {
    file_label = name;
    String case_path = case_directory(name);
    String path = case_file(case_path, file_name, kind, size, pattern);
    struct stat status = {};
    CHECK(stat(test_c_string(path), &status) == 0);
    size = (uint64_t)status.st_size;
    begin_application(case_path);
    uint64_t empty_footprint = settled_footprint();

    cost_begin();
    OpenTimes times = open_file(path);
    cost_end();
    const AppDocument *entry = active_entry();
    CHECK(entry != nullptr && entry->is_loaded && entry->document.size == size);
    if (entry == nullptr || !entry->is_loaded) {
        row("open", "NOT LOADED: %.*s", (int)status_line_message(&app).size, (const char *)status_line_message(&app).data);
        end_application();
        return;
    }
    CHECK(main_selection().caret_offset == 0 && !app_document_is_unsaved(&app, active_document()));
    CHECK(syntax_is_complete() || status_line_message(&app).size > 0);
    uint64_t loaded_footprint = settled_footprint();
    String message = status_message_copy();
    row("open",
        "first frame with text after %.1f ms, nothing left to do after %.1f ms; while loading the status line shows "
        "\"%.*s\"; %llu lines; the colors are %s; the status line says \"%.*s\"; footprint %.0f MB above the empty "
        "window",
        milliseconds(times.first_text_nanoseconds), milliseconds(times.idle_nanoseconds),
        (int)times.items_while_loading.size, (const char *)times.items_while_loading.data,
        (unsigned long long)document_line_count(&entry->document), syntax_is_complete() ? "complete" : "NOT complete",
        (int)message.size, (const char *)message.data, megabytes(loaded_footprint) - megabytes(empty_footprint));

    measure_movement(false);
    if (is_long_line) measure_long_line("no wrap");
    press_key("Option+Command+Z");
    settle();
    CHECK(app.settings.should_wrap_lines);
    measure_movement(true);
    if (is_long_line) measure_long_line("soft wrap");
    press_key("Option+Command+Z");
    settle();

    cost_begin();
    press_key("Command+W");
    uint64_t close_frame_nanoseconds = cost.worst_nanoseconds;
    settle();
    cost_end();
    CHECK(used_document_count() == 0);
    uint64_t closed_footprint = settled_footprint();
    row("close the tab", "the frame of Command+W %.2f ms; footprint then %+.0f MB against the empty window",
        milliseconds(close_frame_nanoseconds), megabytes(closed_footprint) - megabytes(empty_footprint));
    end_application();
    remove_case(case_path);
}

// The text a paste puts in: 8 MB of lines of 80 bytes, with "\n" as the clipboard has it.
static String pasted_text(uint64_t size) {
    static uint8_t text[EDITING_CLIPBOARD_SIZE_LIMIT + 1];
    for (uint64_t offset = 0; offset < size; offset += 1) {
        text[offset] = offset % 80 == 79 ? (uint8_t)'\n' : (uint8_t)('a' + (offset / 80 + offset % 80) % 26);
    }
    return {text, size};
}

// `text` with every "\n" as `line_terminator`, which is what a paste makes of it.
static String with_line_terminator(String text, String line_terminator) {
    static uint8_t converted[2 * EDITING_CLIPBOARD_SIZE_LIMIT + 2];
    uint64_t size = 0;
    for (uint64_t offset = 0; offset < text.size; offset += 1) {
        if (text.data[offset] == '\n') {
            memcpy(converted + size, line_terminator.data, line_terminator.size);
            size += line_terminator.size;
        } else {
            converted[size] = text.data[offset];
            size += 1;
        }
    }
    return {converted, size};
}

static void go_to_random_place(uint64_t *random, bool is_long_line) {
    const Document *document = &active_entry()->document;
    char place[64];
    uint64_t line = huge_file_random(random) % document_line_count(document) + 1;
    uint64_t column = huge_file_random(random) % (is_long_line ? maximum<uint64_t>(document->size, 1) : 120) + 1;
    snprintf(place, sizeof(place), "%llu:%llu", (unsigned long long)line, (unsigned long long)column);
    press_key("Control+G");
    type_text(string_from_c_string(place));
    press_key("Return");
}

static void save_and_compare(String path, const char *what) {
    uint64_t free_size_before = volume_free_size();
    cost_begin();
    SaveTimes times = save_document();
    cost_end();
    String message = status_message_copy();
    CHECK(!app_document_is_unsaved(&app, active_document()));
    uint64_t first_difference = 0;
    bool is_equal = huge_model_equals_file(&model, test_c_string(path), &first_difference);
    CHECK(is_equal);
    row(what,
        "%s: the file %s the model%s (%llu bytes); the save took %.0f ms and %.0f MB of the volume at most; while it "
        "ran the status line showed \"%.*s\" and %u frames were run with keys; then \"%.*s\"",
        is_equal ? "ok" : "FAILED", is_equal ? "equals" : "DIFFERS from", is_equal ? "" : " (see the offset in the log)",
        (unsigned long long)model.size, milliseconds(times.save_nanoseconds),
        megabytes(free_size_before > times.least_free_size ? free_size_before - times.least_free_size : 0),
        (int)times.items_while_saving.size, (const char *)times.items_while_saving.data, times.frames_while_saving,
        (int)message.size, (const char *)message.data);
    if (!is_equal) printf("    first difference at byte %llu\n", (unsigned long long)first_difference);
}

// Editing and saving: typing at the ends and in the middle, a paste of the largest size, all
// selected and replaced, each undone and redone, a thousand edits at random places, the save, and
// the file against the model.
static void run_edit_case(const char *name, const char *file_name, HugeFileKind kind, uint64_t size, String pattern,
                          const char *line_terminator, bool is_long_line) {
    file_label = name;
    String case_path = case_directory(name);
    String path = case_file(case_path, file_name, kind, size, pattern);
    String original_directory = case_directory("originals");
    String original_path = path_join(original_directory, string_from_c_string(name), &files.arena);
    unlink(test_c_string(original_path));
    CHECK(clonefile(test_c_string(path), test_c_string(original_path), 0) == 0);
    CHECK(huge_model_open(&model, test_c_string(original_path)));
    begin_application(case_path);
    uint64_t empty_footprint = settled_footprint();
    open_file(path);
    const AppDocument *entry = active_entry();
    CHECK(entry != nullptr && entry->is_loaded && entry->document.size == size);
    if (entry == nullptr || !entry->is_loaded) {
        end_application();
        return;
    }

    cost_begin();
    row("open to edit", "%llu bytes, %s; footprint %.0f MB above the empty window", (unsigned long long)size,
        entry->content.is_mapped ? "mapped from a private copy" : "read into memory",
        megabytes(settled_footprint()) - megabytes(empty_footprint));

    static const char *const PLACE_KEYS[] = {"Command+Up", nullptr, "Command+Down"};
    static const char *const PLACE_NAMES[] = {"a character typed at the start", "a character typed in the middle",
                                              "a character typed at the end"};
    for (uint32_t place = 0; place < 3; place += 1) {
        if (PLACE_KEYS[place] != nullptr) {
            press_key(PLACE_KEYS[place]);
        } else if (is_long_line) {
            char column[64];
            snprintf(column, sizeof(column), "1:%llu", (unsigned long long)(entry->document.size / 2));
            press_key("Control+G");
            type_text(string_from_c_string(column));
            press_key("Return");
        } else {
            go_to_line(document_line_count(&entry->document) / 2 + 1);
        }
        settle();
        huge_model_keep(&model);
        cost_begin();
        type_into_both(string_literal("#"));
        settle();
        row(PLACE_NAMES[place], "at byte %llu; the document is %s", (unsigned long long)main_selection().caret_offset - 1,
            app_document_is_unsaved(&app, active_document()) ? "unsaved" : "NOT unsaved");
        undo_and_redo(PLACE_NAMES[place]);
    }

    // A paste of exactly the largest size, and one byte more, which is refused with a message.
    uint64_t random = 0x2545F4914F6CDD1Dull;
    go_to_random_place(&random, is_long_line);
    settle();
    String pasted = pasted_text(EDITING_CLIPBOARD_SIZE_LIMIT);
    CHECK(platform_write_clipboard_text(pasted) == ClipboardResult::Ok);
    huge_model_keep(&model);
    Selection selection = main_selection();
    cost_begin();
    press_key("Command+V");
    settle();
    CHECK(huge_model_replace(&model, selection.caret_offset, 0,
                             with_line_terminator(pasted, string_from_c_string(line_terminator))));
    CHECK(document_agrees_with_model());
    row("a paste of 8 MB", "at byte %llu; the document grew by %llu bytes", (unsigned long long)selection.caret_offset,
        (unsigned long long)(model.size - model.kept_size));
    undo_and_redo("the paste");
    CHECK(platform_write_clipboard_text(pasted_text(EDITING_CLIPBOARD_SIZE_LIMIT + 1)) == ClipboardResult::Ok);
    uint64_t state_id = entry->document.state_id;
    cost_begin();
    press_key("Command+V");
    settle();
    String refusal = status_message_copy();
    CHECK(entry->document.state_id == state_id && refusal.size > 0);
    row("a paste of 8 MB and one byte", "refused; the status line says \"%.*s\"", (int)refusal.size,
        (const char *)refusal.data);

    // Everything selected and replaced by one character, undone, redone and undone again.
    huge_model_keep(&model);
    cost_begin();
    press_key("Command+A");
    settle();
    row("select all", "%llu bytes", (unsigned long long)entry->document.size);
    if (entry->document.size > EDITING_CLIPBOARD_SIZE_LIMIT) {
        // More than the clipboard takes: a copy and a cut are refused with a message, whatever is selected.
        static const char *const KEYS[] = {"Command+C", "Command+X"};
        static const char *const NAMES[] = {"copy of everything", "cut of everything"};
        for (uint32_t index = 0; index < 2; index += 1) {
            state_id = entry->document.state_id;
            cost_begin();
            press_key(KEYS[index]);
            settle();
            refusal = status_message_copy();
            CHECK(entry->document.state_id == state_id && refusal.size > 0);
            row(NAMES[index], "refused; the status line says \"%.*s\"", (int)refusal.size, (const char *)refusal.data);
        }
    }
    cost_begin();
    type_into_both(string_literal("Z"));
    settle();
    CHECK(entry->document.size == 1);
    row("a character typed over everything", "the document has %llu byte", (unsigned long long)entry->document.size);
    undo_and_redo("the character typed over everything");
    cost_begin();
    press_key("Command+Z");
    settle();
    huge_model_restore(&model);
    CHECK(document_agrees_with_model());
    row("undo", "of the character typed over everything, again");

    // A thousand edits at random places.
    uint32_t edit_count = is_on_request ? 1000 : 200;
    static const char *const TYPED[] = {"x", "typed text", "\xC3\xA9\xE2\x82\xAC", "a\nb", "\t", " ", "(", "\"", "/*", "*/"};
    cost_begin();
    for (uint32_t edit = 0; edit < edit_count; edit += 1) {
        go_to_random_place(&random, is_long_line);
        for (uint64_t step = huge_file_random(&random) % 4; step > 0; step -= 1) press_key("Right");
        uint64_t choice = huge_file_random(&random) % 8;
        if (choice < 4) {
            type_into_both(string_from_c_string(TYPED[huge_file_random(&random) % 10]));
        } else if (choice == 4) {
            remove_in_both("Backspace");
        } else if (choice == 5) {
            remove_in_both("Delete");
        } else {
            press_key("Shift+Right");
            press_key("Shift+Right");
            press_key("Shift+Right");
            type_into_both(string_from_c_string(TYPED[huge_file_random(&random) % 10]));
        }
    }
    settle();
    row("a thousand edits at random places", "%u edits; the document has %llu pieces and %llu bytes", edit_count,
        (unsigned long long)entry->document.piece_count, (unsigned long long)entry->document.size);

    save_and_compare(path, "save");
    // A second save, of one more edit: the saved state is the state of the file that is there now.
    press_key("Command+Down");
    type_into_both(string_literal("the end"));
    settle();
    CHECK(app_document_is_unsaved(&app, active_document()));
    save_and_compare(path, "save again after one more edit");

    uint64_t edited_footprint = settled_footprint();
    cost_begin();
    press_key("Command+W");
    settle();
    cost_end();
    CHECK(used_document_count() == 0);
    uint64_t closed_footprint = settled_footprint();
    // What this test touched of its own buffers since the empty window was measured (pasted_text,
    // with_line_terminator, the model's typed bytes), and the text the headless pasteboard holds.
    uint64_t own_size = 2 * (EDITING_CLIPBOARD_SIZE_LIMIT + 1) + model.typed_size;
    uint64_t pasteboard_size = EDITING_CLIPBOARD_SIZE_LIMIT + 1;
    double kept_megabytes =
        megabytes(closed_footprint) - megabytes(empty_footprint) - megabytes(own_size) - megabytes(pasteboard_size);
    CHECK(!is_on_request || kept_megabytes < 16.0);
    row("close the tab",
        "footprint with the edited document %+.0f MB, after closing %+.0f MB against the empty window, of which %.0f MB "
        "are this test's own buffers and %.0f MB the headless pasteboard: the application keeps %+.0f MB",
        megabytes(edited_footprint) - megabytes(empty_footprint), megabytes(closed_footprint) - megabytes(empty_footprint),
        megabytes(own_size), megabytes(pasteboard_size), kept_megabytes);
    end_application();
    huge_model_close(&model);
    remove_case(case_path);
    unlink(test_c_string(original_path));
}

struct HighlightCase {
    const char *name;
    const char *file_name;
    const char *first_line;    // opens what the rest of the file then lies inside
    const char *closer;        // typed at the end of the first line, closes it
    uint32_t closer_key_count; // Backspace presses that remove the closer again
};

static const HighlightCase HIGHLIGHT_CASES[] = {
    {"highlight-cpp-comment", "opened.cpp", "/* a block comment that is not closed", " */", 3},
    {"highlight-cpp-raw-string", "opened.cpp", "const char *text = R\"x(a raw string that is not closed", ")x\";", 4},
    {"highlight-python-string", "opened.py", "text = \"\"\"a string of three quotes that is not closed", "\"\"\"", 3},
    {"highlight-bash-here-document", "opened.sh", "cat <<EOF", "\nEOF", 4},
    {"highlight-go-raw-string", "opened.go", "var text = `a raw string that is not closed", "`", 1},
    {"highlight-javascript-template", "opened.js", "const text = `a template literal that is not closed", "`", 1},
    {"highlight-typescript-comment", "opened.ts", "/* a block comment that is not closed", " */", 3},
};

// Copies bytes [start_offset, end_offset) of the file `source_path` to the end of `path`.
static void append_file_range(String path, String source_path, uint64_t start_offset, uint64_t end_offset) {
    static uint8_t bytes[1 << 20];
    CHECK(end_offset - start_offset <= sizeof(bytes));
    int32_t source = open(test_c_string(source_path), O_RDONLY);
    int32_t target = open(test_c_string(path), O_WRONLY | O_CREAT | O_APPEND, 0644);
    CHECK(source >= 0 && target >= 0);
    ssize_t read_size = pread(source, bytes, end_offset - start_offset, (off_t)start_offset);
    CHECK(read_size == (ssize_t)(end_offset - start_offset) && write(target, bytes, (uint64_t)read_size) == read_size);
    close(source);
    close(target);
}

// The offset in `path` behind its `line_count`-th line terminator, counted from the start, or in
// front of the last `line_count` lines when `is_from_end`. Looks at 512 KB.
static uint64_t file_line_offset(String path, uint64_t line_count, bool is_from_end) {
    static uint8_t bytes[1 << 19];
    int32_t descriptor = open(test_c_string(path), O_RDONLY);
    struct stat status;
    CHECK(descriptor >= 0 && fstat(descriptor, &status) == 0);
    uint64_t file_size = (uint64_t)status.st_size;
    uint64_t size = minimum<uint64_t>(sizeof(bytes), file_size);
    uint64_t start_offset = is_from_end ? file_size - size : 0;
    CHECK(pread(descriptor, bytes, size, (off_t)start_offset) == (ssize_t)size);
    close(descriptor);
    uint64_t offset = is_from_end ? size : 0;
    // A file that ends with a line terminator has an empty last line behind it.
    for (uint64_t seen = 0; seen < line_count + (is_from_end ? 1 : 0); seen += 1) {
        if (is_from_end) {
            if (offset == 0) break;
            offset -= 1;
            while (offset > 0 && bytes[offset - 1] != '\n') offset -= 1;
        } else {
            while (offset < size && bytes[offset] != '\n') offset += 1;
            offset = minimum(offset + 1, size);
        }
    }
    return start_offset + offset;
}

struct HighlightTimes {
    uint64_t visible_nanoseconds;    // until the viewport showed `expected_signature`
    uint64_t complete_nanoseconds;   // until no line was stale
    uint64_t visible_frame_count;
};

// Runs the main loop until the syntax states are complete and tells when the viewport first
// showed `expected_signature` (0: whatever it shows when the states are complete).
static HighlightTimes follow_highlight(uint64_t start, uint64_t expected_signature) {
    HighlightTimes times = {};
    uint64_t frame_count = 0;
    for (;;) {
        bool is_visible_right = expected_signature != 0 && viewport_signature() == expected_signature;
        if (times.visible_nanoseconds == 0 && is_visible_right) {
            times.visible_nanoseconds = wall_time() - start;
            times.visible_frame_count = frame_count;
        }
        if (times.complete_nanoseconds == 0 && syntax_is_complete()) times.complete_nanoseconds = wall_time() - start;
        if (!frame_of_main_loop(0.3)) break;
        frame_count += 1;
    }
    return times;
}

// A file whose first line opens what all its other lines lie inside: closing it and opening it
// again changes the start state of every line. The colors of the viewport are compared with
// small documents that hold the same rows, which are lexed at once.
static void run_highlight_case(const HighlightCase *highlight, uint64_t size) {
    file_label = highlight->name;
    String case_path = case_directory(highlight->name);
    String path = case_file(case_path, highlight->file_name, HugeFileKind::OpenedConstruct, size,
                            string_from_c_string(highlight->first_line));
    char name[64];
    snprintf(name, sizeof(name), "head-%s", highlight->file_name);
    String head_path = path_join(case_path, string_from_c_string(name), &files.arena);
    snprintf(name, sizeof(name), "tail-%s", highlight->file_name);
    String tail_path = path_join(case_path, string_from_c_string(name), &files.arena);
    unlink(test_c_string(head_path));
    unlink(test_c_string(tail_path));
    uint64_t first_line_end = file_line_offset(path, 1, false);
    append_file_range(head_path, path, 0, file_line_offset(path, 200, false));
    append_file_range(tail_path, path, 0, first_line_end);
    append_file_range(tail_path, path, file_line_offset(path, 200, true), size);

    begin_application(case_path);
    // What the viewport must show: the rows at the top with the construct open and closed, and
    // the rows at the end with it open.
    open_file(head_path);
    uint64_t top_open_signature = drawn_viewport_signature();
    press_key("Control+E");
    type_text(string_from_c_string(highlight->closer));
    settle();
    press_key("Command+Up");
    uint64_t top_closed_signature = drawn_viewport_signature();
    open_file(tail_path);
    press_key("Command+Down");
    settle();
    uint64_t end_open_signature = drawn_viewport_signature();
    CHECK(top_open_signature != top_closed_signature);

    cost_begin();
    OpenTimes open_times = open_file(path);
    cost_end();
    const AppDocument *entry = active_entry();
    CHECK(entry != nullptr && entry->is_loaded && syntax_is_complete());
    row("open", "first frame with text after %.1f ms, every line has its start state after %.1f ms; %llu runs of states%s",
        milliseconds(open_times.first_text_nanoseconds), milliseconds(open_times.idle_nanoseconds),
        (unsigned long long)(entry->syntax_states.runs.count -
                             (entry->syntax_states.gap_end - entry->syntax_states.gap_start)),
        entry->syntax_states.is_truncated ? ", TRUNCATED" : "");
    CHECK(drawn_viewport_signature() == top_open_signature);
    press_key("Command+Down");
    settle();
    CHECK(drawn_viewport_signature() == end_open_signature);

    // The construct is closed while the top is in view.
    press_key("Command+Up");
    press_key("Control+E");
    settle();
    cost_begin();
    uint64_t start = wall_time();
    type_text(string_from_c_string(highlight->closer));
    press_key("Command+Up");
    HighlightTimes times = follow_highlight(start, top_closed_signature);
    CHECK(times.visible_nanoseconds > 0 && syntax_is_complete());
    row("the construct closed, top in view",
        "the rows in view had their colors after %llu frames (%.1f ms), the last line "
        "its start state after %.0f ms",
        (unsigned long long)times.visible_frame_count, milliseconds(times.visible_nanoseconds),
        milliseconds(times.complete_nanoseconds));
    press_key("Command+Down");
    settle();
    uint64_t end_closed_signature = drawn_viewport_signature();
    CHECK(end_closed_signature != end_open_signature);

    // Opened again, and the end looked at before the states have got there.
    press_key("Command+Up");
    press_key("Control+E");
    if (highlight->closer[0] == '\n') press_key("Down");
    settle();
    cost_begin();
    start = wall_time();
    for (uint32_t index = 0; index < highlight->closer_key_count; index += 1) press_key("Backspace");
    press_key("Command+Down");
    times = follow_highlight(start, end_open_signature);
    CHECK(times.visible_nanoseconds > 0 && syntax_is_complete());
    row("the construct opened again, end in view",
        "the rows in view showed the colors of the closed construct for %.0f ms "
        "(%llu frames); the last line had its start state after %.0f ms",
        milliseconds(times.visible_nanoseconds), (unsigned long long)times.visible_frame_count,
        milliseconds(times.complete_nanoseconds));

    // Closed again, the end in view.
    press_key("Command+Up");
    press_key("Control+E");
    settle();
    cost_begin();
    start = wall_time();
    type_text(string_from_c_string(highlight->closer));
    press_key("Command+Down");
    times = follow_highlight(start, end_closed_signature);
    CHECK(times.visible_nanoseconds > 0 && syntax_is_complete());
    row("the construct closed again, end in view",
        "the rows in view showed the colors of the open construct for %.0f ms "
        "(%llu frames)",
        milliseconds(times.visible_nanoseconds), (unsigned long long)times.visible_frame_count);
    end_application();
    remove_case(case_path);
}

// Find in a document: a pattern that occurs once at the very end, one that occurs everywhere, one
// that is nowhere, a search that is cancelled, and a replace all that is cancelled.
static void run_find_case(const char *name, const char *file_name, HugeFileKind kind, uint64_t size, String pattern,
                          const char *frequent_pattern) {
    file_label = name;
    String case_path = case_directory(name);
    String path = case_file(case_path, file_name, kind, size, pattern);
    String needle = string_literal("needle_at_the_very_end");
    int32_t descriptor = open(test_c_string(path), O_WRONLY | O_APPEND);
    CHECK(descriptor >= 0 && write(descriptor, needle.data, needle.size) == (ssize_t)needle.size && close(descriptor) == 0);
    begin_application(case_path);
    open_file(path);
    const AppDocument *entry = active_entry();
    CHECK(entry != nullptr && entry->is_loaded && entry->document.size == size + needle.size);

    cost_begin();
    FindTimes times = find_pattern(needle);
    cost_end();
    CHECK(selection_start(main_selection()) == size && selection_end(main_selection()) == size + needle.size);
    row("find a pattern that occurs once, at the end", "the match was selected after %.0f ms; the strip says \"%.*s\"",
        milliseconds(times.shown_nanoseconds), (int)times.count_text.size, (const char *)times.count_text.data);

    cost_begin();
    times = find_pattern(string_from_c_string(frequent_pattern));
    cost_end();
    row("find a pattern that occurs everywhere",
        "\"%s\": the first match was selected after %.1f ms, the count ended "
        "after %.0f ms; the strip says \"%.*s\"",
        frequent_pattern, milliseconds(times.shown_nanoseconds), milliseconds(times.count_nanoseconds),
        (int)times.count_text.size, (const char *)times.count_text.data);
    cost_begin();
    uint64_t offset_before = selection_start(main_selection());
    for (uint32_t index = 0; index < 100; index += 1) press_key("Return");
    settle();
    row("a hundred times to the next match", "from byte %llu to byte %llu", (unsigned long long)offset_before,
        (unsigned long long)selection_start(main_selection()));
    cost_begin();
    press_key("Shift+Return");
    press_key("Command+Up");
    settle();

    cost_begin();
    times = find_pattern(string_literal("this text is nowhere in the file"));
    cost_end();
    String message = status_message_copy();
    row("find a pattern that occurs nowhere",
        "the search ended after %.0f ms; the strip says \"%.*s\", the status line "
        "\"%.*s\"",
        milliseconds(times.shown_nanoseconds), (int)times.count_text.size, (const char *)times.count_text.data,
        (int)message.size, (const char *)message.data);

    // Escape while a search runs, and text typed behind it: the search must not come back and
    // select its match under the user's hands.
    press_key("Escape");
    press_key("Command+Up");
    settle();
    press_key("Command+F");
    press_key("Command+A");
    cost_begin();
    type_text(string_literal("needle_at_the_very_en"));
    frame_of_main_loop(0.3);
    bool was_searching = app.find_strip.search_kind != FindStripSearchKind::None;
    uint64_t searched_offset = app.find_strip.search_offset;
    press_key("Escape");
    type_text(string_literal("typed after Escape"));
    uint64_t frames_before = cost.frame_count;
    settle();
    uint8_t first_bytes[18] = {};
    document_read(&entry->document, 0, first_bytes, sizeof(first_bytes));
    bool is_text_at_caret = memcmp(first_bytes, "typed after Escape", sizeof(first_bytes)) == 0;
    bool is_caret_kept = main_selection().caret_offset == 18 && main_selection().anchor_offset == 18;
    // A small file is searched before the key arrives: its match is selected and typed over.
    CHECK(was_searching || size < (64ull << 20));
    CHECK(!was_searching || (is_text_at_caret && is_caret_kept));
    CHECK(!app.find_strip.is_open);
    row("Escape while a search runs, then text typed",
        "the search was %s at byte %llu; %llu more frames ran; the typed text "
        "%s, the selection is %llu to %llu",
        was_searching ? "running" : "over already", (unsigned long long)searched_offset,
        (unsigned long long)(cost.frame_count - frames_before),
        is_text_at_caret ? "is where the caret was" : "IS NOT where the caret was",
        (unsigned long long)main_selection().anchor_offset, (unsigned long long)main_selection().caret_offset);
    press_key("Command+Z");
    settle();
    CHECK(entry->document.size == size + needle.size);

    // Replace all of the frequent pattern, cancelled by Escape while the job searches.
    press_key("Option+Command+F");
    press_key("Command+A");
    type_text(string_from_c_string(frequent_pattern));
    press_key("Tab");
    press_key("Command+A");
    type_text(string_literal("replacement"));
    settle();
    uint64_t state_id = entry->document.state_id;
    cost_begin();
    press_key("Option+Command+Return");
    bool was_replacing = app.find_strip.replace_state == FindStripReplaceState::Searching;
    press_key("Escape");
    settle();
    cost_end();
    message = status_message_copy();
    // A small file is searched before the key arrives: its matches are replaced, and Escape closes the strip.
    CHECK(was_replacing || size < (64ull << 20));
    CHECK(app.find_strip.replace_state == FindStripReplaceState::Idle);
    CHECK(!was_replacing || entry->document.state_id == state_id);
    row("replace all, Escape while its job searches", "the job was %s; the document is %s; the status line says \"%.*s\"",
        was_replacing ? "running" : "over already", entry->document.state_id == state_id ? "unchanged" : "CHANGED",
        (int)message.size, (const char *)message.data);
    if (entry->document.state_id != state_id) {
        press_key("Command+Z");
        settle();
        CHECK(entry->document.size == size + needle.size);
        state_id = entry->document.state_id;
    }

    // Replace all, left to finish.
    press_key("Option+Command+F");
    cost_begin();
    press_key("Option+Command+Return");
    settle();
    cost_end();
    message = status_message_copy();
    CHECK(app.find_strip.replace_state == FindStripReplaceState::Idle);
    row("replace all of the pattern that occurs everywhere",
        "the document has %llu bytes and %llu pieces; the status line "
        "says \"%.*s\"",
        (unsigned long long)entry->document.size, (unsigned long long)entry->document.piece_count, (int)message.size,
        (const char *)message.data);
    if (entry->document.state_id != state_id) {
        cost_begin();
        press_key("Escape");
        press_key("Command+Z");
        settle();
        cost_end();
        CHECK(entry->document.size == size + needle.size);
        row("undo of the replace all", "the document has %llu bytes again", (unsigned long long)entry->document.size);
    }
    end_application();
    remove_case(case_path);
}

// Writes the file anew with another first byte in every second line.
static bool file_change_every_second_line(String case_path, String path) {
    String new_path = path_join(case_path, string_literal("changed"), &files.arena);
    int32_t source = open(test_c_string(path), O_RDONLY);
    int32_t target = open(test_c_string(new_path), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (source < 0 || target < 0) return false;
    constexpr uint64_t BLOCK_SIZE = 4ull << 20;
    uint8_t *block = memory_reserve(BLOCK_SIZE);
    bool is_line_start = true;
    bool is_changed_line = false;
    bool is_written = true;
    for (;;) {
        ssize_t read_size = read(source, block, BLOCK_SIZE);
        if (read_size <= 0) break;
        for (ssize_t index = 0; index < read_size; index += 1) {
            if (is_line_start && is_changed_line && block[index] != '\n' && block[index] != '\r') {
                block[index] = block[index] == '#' ? '!' : '#';
            }
            is_line_start = block[index] == '\n';
            if (is_line_start) is_changed_line = !is_changed_line;
        }
        is_written = is_written && write(target, block, (size_t)read_size) == read_size;
    }
    memory_release(block, BLOCK_SIZE);
    return close(source) == 0 && close(target) == 0 && is_written &&
           rename(test_c_string(new_path), test_c_string(path)) == 0;
}

static void diff_row(const char *operation, const char *what) {
    const DocumentDiff *diff = active_diff();
    const Tab *tab = &app.tabs[app_active_tab(&app)];
    cost_end();
    String items = status_items_copy();
    String message = status_message_copy();
    const char *base = diff->base_kind == DiffBaseKind::Present  ? "present"
                       : diff->base_kind == DiffBaseKind::Absent ? "absent"
                                                                 : "none";
    uint64_t hunk_count = diff->has_hunks ? diff->hunks.count : 0;
    DiffHunk first = hunk_count > 0 ? diff->hunks.items[0] : DiffHunk{};
    DiffHunk last = hunk_count > 0 ? diff->hunks.items[hunk_count - 1] : DiffHunk{};
    row(operation,
        "%s: base %s, %llu hunks%s (first: base line %llu, %llu lines, document line %llu, %llu lines; last: base line "
        "%llu, %llu lines, document line %llu, %llu lines); the status line shows \"%.*s\" and says \"%.*s\"",
        what, base, (unsigned long long)hunk_count, tab->git.has_refusal ? " (the compare was refused)" : "",
        (unsigned long long)first.base_first_line, (unsigned long long)first.base_line_count,
        (unsigned long long)first.document_first_line, (unsigned long long)first.document_line_count,
        (unsigned long long)last.base_first_line, (unsigned long long)last.base_line_count,
        (unsigned long long)last.document_first_line, (unsigned long long)last.document_line_count, (int)items.size,
        (const char *)items.data, (int)message.size, (const char *)message.data);
}

// A file in a repository, compared with its committed version while it changes: the first line,
// the last line, every second line, everything.
static void run_diff_case(const char *name, const char *file_name, HugeFileKind kind, uint64_t size, String pattern,
                          bool is_long_line) {
    file_label = name;
    String case_path = case_directory(name);
    String path = case_file(case_path, file_name, kind, size, pattern);
    uint64_t git_start = wall_time();
    commit_case(case_path);
    uint64_t git_nanoseconds = wall_time() - git_start;
    begin_application(case_path);
    cost_begin();
    open_file(path);
    settle_diff();
    const AppDocument *entry = active_entry();
    CHECK(entry != nullptr && entry->is_loaded && entry->document.size == size);
    uint64_t line_count = document_line_count(&entry->document);
    char text[160];
    snprintf(text, sizeof(text), "opened unchanged, %llu lines (the git program took %.1f s to commit it)",
             (unsigned long long)line_count, (double)git_nanoseconds / 1.0e9);
    diff_row("open a committed file", text);
    const DocumentDiff *diff = active_diff();
    bool is_compared = diff->base_kind == DiffBaseKind::Present && diff->has_hunks;
    CHECK(!is_compared || diff->hunks.count == 0);

    cost_begin();
    press_key("Command+Up");
    type_text(string_literal("x"));
    uint64_t typed_frame_count = cost.frame_count;
    is_compared = is_compared && active_diff()->has_hunks && active_diff()->hunks.count == 1;
    settle_diff();
    snprintf(text, sizeof(text), "a character typed into the first line; the hunk was there %s",
             is_compared ? "in the frame of the key" : "later or never");
    (void)typed_frame_count;
    diff_row("change the first line", text);
    CHECK(!diff->has_hunks || (diff->hunks.count == 1 && diff->hunks.items[0].document_first_line == 0 &&
                               diff->hunks.items[0].document_line_count == 1 && diff->hunks.items[0].base_line_count == 1));

    cost_begin();
    press_key("Command+Down");
    type_text(string_literal("x"));
    settle_diff();
    diff_row("change the last line", "a character typed at the end");
    CHECK(!diff->has_hunks || diff->hunks.count == (line_count > 1 ? 2u : 1u));

    if (is_long_line) {
        // The middle of the one line: the hunk has one line of `size` bytes on each side.
        char place[48];
        snprintf(place, sizeof(place), "1:%llu", (unsigned long long)(size / 2));
        cost_begin();
        press_key("Control+G");
        type_text(string_from_c_string(place));
        press_key("Return");
        type_text(string_literal("y"));
        settle_diff();
        diff_row("change the middle of the line", "a character typed there");
        cost_begin();
        for (uint32_t index = 0; index < 200; index += 1) press_key(index % 2 == 0 ? "PageUp" : "PageDown");
        settle();
        diff_row("two hundred pages up and down at the hunk", "the rows of the hunk and its ghost rows are drawn");
        cost_begin();
        press_key("Command+Up");
        press_key("F7");
        settle();
        diff_row("to the next hunk (F7)", "from the start");
    }

    cost_begin();
    press_key("Command+S");
    settle_diff();
    diff_row("save", "the document with its two or three changed lines");
    CHECK(!app_document_is_unsaved(&app, active_document()));

    cost_begin();
    CHECK(file_change_every_second_line(case_path, path));
    uint64_t written_nanoseconds = wall_time() - cost.start_nanoseconds;
    cost_begin();
    focus_window();
    settle_diff();
    entry = active_entry();
    snprintf(text, sizeof(text), "every second line changed on disk (written in %.1f s), noticed and loaded again",
             (double)written_nanoseconds / 1.0e9);
    diff_row("change every second line", text);
    diff = active_diff();
    CHECK(entry->document.size == size + (is_long_line ? 3 : 2));
    // Lines that occur more than once let a compare pair them in more than one way: fewer hunks than
    // changed lines. Beyond DOCUMENT_DIFF_HUNK_LIMIT the last hunk takes every line below the others.
    if (diff->has_hunks && !is_long_line) {
        CHECK(diff->hunks.count > minimum(line_count / 4, DOCUMENT_DIFF_HUNK_LIMIT - 1) &&
              diff->hunks.count <= minimum((line_count + 1) / 2, DOCUMENT_DIFF_HUNK_LIMIT));
        const DiffHunk *last_hunk = &diff->hunks.items[diff->hunks.count - 1];
        if (line_count / 4 >= DOCUMENT_DIFF_HUNK_LIMIT) {
            CHECK(last_hunk->document_first_line + last_hunk->document_line_count == document_line_count(&entry->document));
            CHECK(last_hunk->document_line_count > DOCUMENT_DIFF_HUNK_LIMIT / 8);
            // The status line says that these hunks are not all there are.
            app.is_draw_needed = true;
            settle();
            CHECK(app.tabs[app_active_tab(&app)].git.is_hunk_limit_reached);
            CHECK(status_has_item("coarse diff: too many hunks"));
        } else {
            CHECK(!app.tabs[app_active_tab(&app)].git.is_hunk_limit_reached);
        }
    }

    if (diff->has_hunks && diff->hunks.count > 2) {
        cost_begin();
        press_key("Command+Up");
        for (uint32_t index = 0; index < 200; index += 1) press_key("PageDown");
        settle();
        diff_row("two hundred pages down through the hunks", "every second row of the view is a ghost row");
        cost_begin();
        for (uint32_t index = 0; index < 200; index += 1) press_key("F7");
        settle();
        diff_row("two hundred times to the next hunk (F7)", "");
        cost_begin();
        go_to_line(line_count / 2);
        type_text(string_literal("z"));
        settle_diff();
        diff_row("a character typed in the middle of the hunks", "");
        press_key("Command+Z");
        settle_diff();
    }

    cost_begin();
    CHECK(huge_file_write(path, kind == HugeFileKind::LastByteLines ? HugeFileKind::Source : HugeFileKind::LastByteLines,
                          size, {}));
    written_nanoseconds = wall_time() - cost.start_nanoseconds;
    cost_begin();
    focus_window();
    settle_diff();
    snprintf(text, sizeof(text), "the file written anew with other lines (in %.1f s), noticed and loaded again",
             (double)written_nanoseconds / 1.0e9);
    diff_row("replace everything", text);
    cost_begin();
    press_key("Command+Down");
    for (uint32_t index = 0; index < 100; index += 1) press_key("PageUp");
    settle();
    diff_row("a hundred pages up from the end", "");

    cost_begin();
    press_key("Command+W");
    settle();
    row("close the tab", "");
    end_application();
    remove_case(case_path);
}

// A million identical lines, of which the first, the middle and the last are removed.
static void run_diff_identical_case(const char *name, uint64_t size) {
    file_label = name;
    String case_path = case_directory(name);
    String path = case_file(case_path, "identical.txt", HugeFileKind::IdenticalLines, size, {});
    commit_case(case_path);
    begin_application(case_path);
    cost_begin();
    open_file(path);
    settle_diff();
    const AppDocument *entry = active_entry();
    CHECK(entry != nullptr && entry->is_loaded && entry->document.size == size);
    uint64_t line_count = document_line_count(&entry->document);
    char text[240];
    snprintf(text, sizeof(text), "%llu identical lines", (unsigned long long)line_count - 1);
    diff_row("open a committed file", text);

    const char *places[3] = {"the first line", "the middle line", "the last line"};
    for (uint32_t index = 0; index < 3; index += 1) {
        cost_begin();
        if (index == 0) press_key("Command+Up");
        if (index == 1) go_to_line(line_count / 2);
        if (index == 2) go_to_line(document_line_count(&entry->document) - 1);
        press_key("Command+L");
        press_key("Backspace");
        const DocumentDiff *diff = active_diff();
        uint64_t hunk_count = diff->has_hunks ? diff->hunks.count : 0;
        uint64_t caret_line = document_line_at_offset(&entry->document, main_selection().caret_offset);
        bool is_at_caret = false;
        for (uint64_t hunk_index = 0; hunk_index < hunk_count; hunk_index += 1) {
            // Of two identical lines the second counts as the removed one.
            uint64_t hunk_line = diff->hunks.items[hunk_index].document_first_line;
            is_at_caret = is_at_caret || hunk_line == caret_line || hunk_line == caret_line + 1;
        }
        CHECK(is_at_caret);
        snprintf(text, sizeof(text), "%s removed; in the frame of the key there were %llu hunks, %s; then, compared again",
                 places[index], (unsigned long long)hunk_count,
                 is_at_caret ? "one of them at the caret" : "NONE AT THE CARET");
        settle_diff();
        diff_row("remove one line", text);
        uint64_t removed_count = 0;
        for (uint64_t hunk_index = 0; diff->has_hunks && hunk_index < diff->hunks.count; hunk_index += 1) {
            removed_count += diff->hunks.items[hunk_index].base_line_count;
            CHECK(diff->hunks.items[hunk_index].document_line_count == 0);
        }
        CHECK(removed_count == index + 1);
    }
    CHECK(document_line_count(&entry->document) == line_count - 3);
    end_application();
    remove_case(case_path);
}

struct KeyCost {
    const char *key;   // null: a typed character
    const char *what;
};

// One key at every caret count in `counts`: carets are added below the first line until there
// are that many, then each key gets a frame of its own.
static void run_carets_case(const char *name, const char *file_name, HugeFileKind kind, uint64_t size, String pattern,
                            bool is_wrapped, const uint32_t *counts, uint32_t count_count) {
    file_label = name;
    String case_path = case_directory(name);
    String path = case_file(case_path, file_name, kind, size, pattern);
    begin_application(case_path);
    open_file(path);
    const AppDocument *entry = active_entry();
    CHECK(entry != nullptr && entry->is_loaded);
    if (is_wrapped != app.settings.should_wrap_lines) press_key("Option+Command+Z");
    settle();
    press_key("Command+Up");
    const KeyCost keys[] = {
        {nullptr, "a character typed"},      {"Backspace", "Backspace"},
        {"Right", "a cluster right"},        {"Option+Right", "a word right"},
        {"Command+Right", "to the row end"}, {"Control+E", "to the line end"},
        {"Control+A", "to the line start"},  {"Down", "a row down"},
        {"PageDown", "a page down"},         {"Tab", "indent"},
        {"Return", "a line terminator"},     {"Command+Z", "undo"},
        {"Shift+Command+Z", "redo"},         {"Command+Z", "undo again"},
    };
    for (uint32_t count_index = 0; count_index < count_count; count_index += 1) {
        uint32_t wanted_count = counts[count_index];
        cost_begin();
        uint32_t refused_count = 0;
        while (active_view()->selections.count < wanted_count && refused_count < 3) {
            uint32_t count_before = (uint32_t)active_view()->selections.count;
            press_key("Option+Command+Down");
            if (active_view()->selections.count == count_before) refused_count += 1;
        }
        settle();
        cost_end();
        String message = status_message_copy();
        uint32_t caret_count = (uint32_t)active_view()->selections.count;
        row("add carets below", "%u carets wanted, %u carets are there; the status line says \"%.*s\"", wanted_count,
            caret_count, (int)message.size, (const char *)message.data);
        for (const KeyCost &key : keys) {
            uint64_t size_before = entry->document.size;
            cost_begin();
            if (key.key == nullptr) {
                type_text(string_literal("x"));
            } else {
                press_key(key.key);
            }
            uint64_t key_nanoseconds = cost.worst_nanoseconds;
            settle();
            cost_end();
            message = status_message_copy();
            char operation[96];
            snprintf(operation, sizeof(operation), "%s at %u carets", key.what, caret_count);
            row(operation,
                "the frame of the key %.2f ms; the document changed by %lld bytes; %u carets then; the status line "
                "says \"%.*s\"",
                milliseconds(key_nanoseconds), (long long)(entry->document.size - size_before),
                (uint32_t)active_view()->selections.count, (int)message.size, (const char *)message.data);
        }
        // Back to the carets as they were before the keys: at the starts of their rows.
        press_key("Control+A");
        settle();
    }
    // One more than a view takes.
    cost_begin();
    uint32_t count_before = (uint32_t)active_view()->selections.count;
    press_key("Option+Command+Down");
    settle();
    cost_end();
    String message = status_message_copy();
    row("one more caret below", "%u carets before, %u after; the status line says \"%.*s\"", count_before,
        (uint32_t)active_view()->selections.count, (int)message.size, (const char *)message.data);
    cost_begin();
    press_key("Escape");
    settle();
    row("back to one caret (Escape)", "%u carets", (uint32_t)active_view()->selections.count);
    end_application();
    remove_case(case_path);
}

// The count of earlier values below each index, for the oracle of the piece case.
struct CountTree {
    uint32_t *counts;
    uint32_t capacity;
};

static void count_tree_add(CountTree *tree, uint32_t index) {
    for (uint32_t node = index + 1; node <= tree->capacity; node += node & (0u - node)) tree->counts[node] += 1;
}

static uint32_t count_tree_count_below(const CountTree *tree, uint32_t index) {
    uint32_t count = 0;
    for (uint32_t node = index; node > 0; node -= node & (0u - node)) count += tree->counts[node];
    return count;
}

struct PieceEdit {
    uint64_t original_offset;   // the character goes in front of this byte of the file
    uint32_t order;             // when it is typed
    uint8_t character;
};

static void sort_piece_edits(PieceEdit *edits, PieceEdit *scratch, uint32_t count, bool is_by_order) {
    if (count < 2) return;
    uint32_t half = count / 2;
    sort_piece_edits(edits, scratch, half, is_by_order);
    sort_piece_edits(edits + half, scratch, count - half, is_by_order);
    uint32_t left = 0;
    uint32_t right = half;
    for (uint32_t index = 0; index < count; index += 1) {
        bool takes_left =
            right == count || (left < half && (is_by_order ? edits[left].order <= edits[right].order
                                                           : edits[left].original_offset <= edits[right].original_offset));
        scratch[index] = takes_left ? edits[left++] : edits[right++];
    }
    memcpy(edits, scratch, count * sizeof(PieceEdit));
}

// Single characters typed at random places until the document has no room for pieces: what the
// user is told, what a save does about it, and whether the file is then what was typed. The
// oracle is the file with the characters put in by their places in the file as it was.
static void run_pieces_case(const char *name, uint64_t size, uint32_t edit_limit) {
    file_label = name;
    String case_path = case_directory(name);
    String path = case_file(case_path, "lines.txt", HugeFileKind::LastByteLines, size, {});
    String original_path = path_join(case_path, string_literal("original"), &files.arena);
    CHECK(clonefile(test_c_string(path), test_c_string(original_path), 0) == 0);
    begin_application(case_path);
    open_file(path);
    const AppDocument *entry = active_entry();
    CHECK(entry != nullptr && entry->is_loaded && entry->document.size == size);

    // Distinct places in the file, in the order of typing.
    uint64_t edits_size = (uint64_t)edit_limit * sizeof(PieceEdit);
    PieceEdit *edits = (PieceEdit *)memory_reserve(edits_size);
    PieceEdit *scratch = (PieceEdit *)memory_reserve(edits_size);
    uint64_t random = 0x9E3779B97F4A7C15ull;
    uint64_t spacing = size / edit_limit;
    CHECK(spacing >= 2);
    for (uint32_t index = 0; index < edit_limit; index += 1) {
        edits[index].original_offset = (uint64_t)index * spacing + huge_file_random(&random) % spacing;
        edits[index].character = (uint8_t)('A' + huge_file_random(&random) % 26);
    }
    for (uint32_t index = edit_limit - 1; index > 0; index -= 1) {
        uint32_t other = (uint32_t)(huge_file_random(&random) % (index + 1));
        PieceEdit swapped = edits[index];
        edits[index] = edits[other];
        edits[other] = swapped;
    }
    for (uint32_t index = 0; index < edit_limit; index += 1) edits[index].order = index;
    // The rank of each place among all places: the tree counts the earlier edits in front of it.
    sort_piece_edits(edits, scratch, edit_limit, false);
    uint32_t *ranks = (uint32_t *)memory_reserve((uint64_t)edit_limit * 4);
    for (uint32_t rank = 0; rank < edit_limit; rank += 1) ranks[edits[rank].order] = rank;
    sort_piece_edits(edits, scratch, edit_limit, true);
    CountTree tree = {};
    tree.capacity = edit_limit;
    tree.counts = (uint32_t *)memory_reserve((uint64_t)(edit_limit + 1) * 4);
    memset(tree.counts, 0, (uint64_t)(edit_limit + 1) * 4);

    cost_begin();
    uint32_t typed_count = 0;
    uint64_t worst_late_nanoseconds = 0;
    String refusal = {};
    for (; typed_count < edit_limit; typed_count += 1) {
        const PieceEdit *edit = &edits[typed_count];
        uint64_t offset = edit->original_offset + count_tree_count_below(&tree, ranks[typed_count]);
        view_select_range(active_view(), &entry->document, offset, offset);
        uint64_t size_before = entry->document.size;
        uint64_t worst_before = cost.worst_nanoseconds;
        cost.worst_nanoseconds = 0;
        type_text({&edit->character, 1});
        if (entry->document.piece_count > DOCUMENT_PIECE_LIMIT - 4096) {
            worst_late_nanoseconds = maximum(worst_late_nanoseconds, cost.worst_nanoseconds);
        }
        cost.worst_nanoseconds = maximum(cost.worst_nanoseconds, worst_before);
        if (entry->document.size == size_before) {
            refusal = status_message_copy();
            break;
        }
        count_tree_add(&tree, ranks[typed_count]);
    }
    settle();
    cost_end();
    bool is_at_limit = typed_count < edit_limit;
    CHECK(entry->document.size == size + typed_count);
    CHECK(!is_at_limit || (refusal.size > 0 && entry->should_reload_after_save));
    row("single characters typed at random places",
        "%u typed, %s; the document has %llu pieces; the status line says "
        "\"%.*s\"; the frames of the last 2000 took %.2f ms at most",
        typed_count, is_at_limit ? "then one was refused" : "none was refused",
        (unsigned long long)entry->document.piece_count, (int)refusal.size, (const char *)refusal.data,
        milliseconds(worst_late_nanoseconds));

    cost_begin();
    press_key("Command+Up");
    for (uint32_t index = 0; index < 200; index += 1) press_key("PageDown");
    press_key("Command+Down");
    settle();
    row("two hundred pages down, then to the end", "with %llu pieces", (unsigned long long)entry->document.piece_count);
    cost_begin();
    FindTimes times = find_pattern(string_literal("this text is nowhere in the file"));
    cost_end();
    press_key("Escape");
    row("find a pattern that occurs nowhere", "the search ended after %.0f ms; the strip says \"%.*s\"",
        milliseconds(times.shown_nanoseconds), (int)times.count_text.size, (const char *)times.count_text.data);
    cost_begin();
    for (uint32_t index = 0; index < 100; index += 1) press_key("Command+Z");
    settle();
    cost_end();
    uint64_t undone_size = entry->document.size;
    for (uint32_t index = 0; index < 100; index += 1) press_key("Shift+Command+Z");
    settle();
    CHECK(entry->document.size == size + typed_count);
    row("a hundred times undo", "the document lost %llu bytes, and has them again after a hundred times redo",
        (unsigned long long)(size + typed_count - undone_size));

    // The oracle: the file as it was with the typed characters in front of their places.
    sort_piece_edits(edits, scratch, typed_count, false);
    String expected_path = path_join(case_path, string_literal("expected"), &files.arena);
    HugeFileWriter writer = {};
    writer.descriptor = open(test_c_string(expected_path), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    writer.block = memory_reserve(HUGE_FILE_BLOCK_CAPACITY);
    writer.size = size + typed_count;
    CHECK(writer.descriptor >= 0);
    int32_t original = open(test_c_string(original_path), O_RDONLY);
    constexpr uint64_t BLOCK_SIZE = 1ull << 20;
    uint8_t *block = memory_reserve(BLOCK_SIZE);
    uint64_t original_offset = 0;
    for (uint32_t index = 0; index <= typed_count; index += 1) {
        uint64_t end_offset = index < typed_count ? edits[index].original_offset : size;
        while (original_offset < end_offset) {
            uint64_t part_size = minimum(BLOCK_SIZE, end_offset - original_offset);
            CHECK(pread(original, block, part_size, (off_t)original_offset) == (ssize_t)part_size);
            huge_file_append(&writer, block, part_size);
            original_offset += part_size;
        }
        if (index < typed_count) huge_file_append(&writer, &edits[index].character, 1);
    }
    huge_file_flush(&writer);
    CHECK(close(original) == 0 && close(writer.descriptor) == 0 && !writer.has_failed);
    memory_release(writer.block, HUGE_FILE_BLOCK_CAPACITY);
    memory_release(block, BLOCK_SIZE);

    cost_begin();
    SaveTimes save = save_document();
    settle();
    cost_end();
    HugeModel expected = {};
    CHECK(huge_model_open(&expected, test_c_string(expected_path)));
    uint64_t first_difference = 0;
    bool is_equal = huge_model_equals_file(&expected, test_c_string(path), &first_difference);
    huge_model_close(&expected);
    CHECK(is_equal);
    String message = status_message_copy();
    row("save", "%s; the save took %.0f ms; then the document has %llu pieces and the status line says \"%.*s\"",
        is_equal ? "ok: the file equals the oracle" : "THE FILE DIFFERS FROM THE ORACLE",
        milliseconds(save.save_nanoseconds), (unsigned long long)entry->document.piece_count, (int)message.size,
        (const char *)message.data);
    CHECK(!is_at_limit || entry->document.piece_count < 16);

    cost_begin();
    press_key("Command+Down");
    type_text(string_literal("!"));
    settle();
    CHECK(entry->document.size == size + typed_count + 1);
    cost_end();
    row("a character typed after the save", "the document has %llu bytes; undo then: see the next row",
        (unsigned long long)entry->document.size);
    cost_begin();
    press_key("Command+Z");
    press_key("Command+Z");
    settle();
    message = status_message_copy();
    row("undo twice after the save", "the document has %llu bytes; the status line says \"%.*s\"",
        (unsigned long long)entry->document.size, (int)message.size, (const char *)message.data);
    memory_release((uint8_t *)edits, edits_size);
    memory_release((uint8_t *)scratch, edits_size);
    memory_release((uint8_t *)ranks, (uint64_t)edit_limit * 4);
    memory_release((uint8_t *)tree.counts, (uint64_t)(edit_limit + 1) * 4);
    end_application();
    remove_case(case_path);
}

static bool case_is_wanted(const char *cases, const char *name) {
    if (strcmp(cases, "list") == 0) {
        printf("%s\n", name);
        return false;
    }
    uint64_t name_size = strlen(name);
    for (const char *at = strstr(cases, name); at != nullptr; at = strstr(at + 1, name)) {
        bool starts = at == cases || at[-1] == ',';
        bool ends = at[name_size] == 0 || at[name_size] == ',';
        if (starts && ends) return true;
    }
    return strcmp(cases, "cheap") == 0;
}

struct OpenCase {
    const char *name;
    const char *file_name;
    HugeFileKind kind;
    const char *pattern;
    uint32_t pattern_size;
    bool is_long_line;
};

// The files of one line are 1 GB on request.
static const OpenCase LINE_CASES[] = {
    {"line-a", "line.txt", HugeFileKind::RepeatedBytes, "a", 1, true},
    {"line-three-bytes", "line.txt", HugeFileKind::RepeatedBytes, "\xE2\x82\xAC", 3, true},
    {"line-ff", "line.txt", HugeFileKind::RepeatedBytes, "\xFF", 1, true},
    {"line-zero", "line.txt", HugeFileKind::RepeatedBytes, "\0", 1, true},
    {"line-tabs", "line.txt", HugeFileKind::RepeatedBytes, "\t", 1, true},
    {"line-spaces", "line.txt", HugeFileKind::RepeatedBytes, " ", 1, true},
    {"line-quotes", "line.cpp", HugeFileKind::RepeatedBytes, "\"", 1, true},
    {"line-comment-starts", "line.cpp", HugeFileKind::RepeatedBytes, "/*", 2, true},
    {"line-parentheses", "line.cpp", HugeFileKind::RepeatedBytes, "(", 1, true},
    {"line-words", "line.txt", HugeFileKind::RepeatedBytes, "word ", 5, true},
    {"line-combining", "line.txt", HugeFileKind::CombiningMarks, "", 0, true},
    {"line-joined", "line.txt", HugeFileKind::JoinedPictographs, "", 0, true},
    {"line-edges", "line.txt", HugeFileKind::SegmentEdges, "", 0, true},
    {"lines-edge-terminators", "lines.txt", HugeFileKind::SegmentEdgeTerminators, "", 0, false},
};

// Files of many lines that are all alike, and source files that are all structure.
static const OpenCase STRUCTURE_CASES[] = {
    {"lines-empty", "lines.txt", HugeFileKind::EmptyLines, "", 0, false},
    {"lines-identical", "lines.txt", HugeFileKind::IdenticalLines, "", 0, false},
    {"lines-last-byte", "lines.txt", HugeFileKind::LastByteLines, "", 0, false},
    {"nested-cpp", "nested.cpp", HugeFileKind::NestedBrackets, "", 0, false},
    {"nested-python", "nested.py", HugeFileKind::NestedBrackets, "", 0, false},
    {"nested-bash", "nested.sh", HugeFileKind::NestedBrackets, "", 0, false},
    {"nested-go", "nested.go", HugeFileKind::NestedBrackets, "", 0, false},
    {"nested-javascript", "nested.js", HugeFileKind::NestedBrackets, "", 0, false},
    {"nested-typescript", "nested.ts", HugeFileKind::NestedBrackets, "", 0, false},
    {"constructs-cpp", "constructs.cpp", HugeFileKind::ShortConstructs, "x = \"s\" /* c */ + R\"(r)\";", 0, false},
    {"constructs-python", "constructs.py", HugeFileKind::ShortConstructs, "x = \"s\" + f\"{y}\" + '''t'''  # c", 0, false},
    {"constructs-bash", "constructs.sh", HugeFileKind::ShortConstructs, "x=\"s $(echo \"${y}\")\" # c", 0, false},
    {"constructs-go", "constructs.go", HugeFileKind::ShortConstructs, "x := \"s\" + `r` /* c */", 0, false},
    {"constructs-javascript", "constructs.js", HugeFileKind::ShortConstructs, "x = \"s\" + `t ${y} t` /* c */;", 0, false},
    {"constructs-typescript", "constructs.ts", HugeFileKind::ShortConstructs, "x = \"s\" + `t ${y} t` /* c */;", 0, false},
};

// The line counts of the structure cases on request: fifty million empty lines, ten million of the
// others that are alike, a million lines of constructs.
static uint64_t structure_case_size(const OpenCase *open_case, bool is_cheap) {
    switch (open_case->kind) {
    case HugeFileKind::EmptyLines: return is_cheap ? 200000 : 50000000;
    case HugeFileKind::IdenticalLines: return 39 * (is_cheap ? 20000ull : 10000000ull);
    case HugeFileKind::LastByteLines: return 61 * (is_cheap ? 20000ull : 10000000ull);
    case HugeFileKind::ShortConstructs: return (strlen(open_case->pattern) + 1) * (is_cheap ? 20000ull : 1000000ull);
    // The nested brackets have a size of their own, below this.
    default: return 16ull << 20;
    }
}

// The file sizes around the limits the headers state: FILE_MEMORY_LOAD_SIZE_LIMIT, above which a
// document maps a private copy, and 4 GB, where an offset no longer fits 32 bits.
struct LimitCase {
    const char *name;
    uint64_t size;
};

static const LimitCase LIMIT_CASES[] = {
    {"limit-memory-load-below", FILE_MEMORY_LOAD_SIZE_LIMIT - 1},
    {"limit-memory-load", FILE_MEMORY_LOAD_SIZE_LIMIT},
    {"limit-memory-load-above", FILE_MEMORY_LOAD_SIZE_LIMIT + 1},
    {"limit-4gb-below", (4ull << 30) - 1},
    {"limit-4gb", 4ull << 30},
    {"limit-4gb-above", (4ull << 30) + 1},
};

// A file of `size` zero bytes that takes no room on the volume, opened and closed again.
static void run_largest_case(const char *name, uint64_t size) {
    file_label = name;
    String case_path = case_directory(name);
    String path = path_join(case_path, string_literal("zeros.txt"), &files.arena);
    int32_t descriptor = open(test_c_string(path), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    CHECK(descriptor >= 0 && ftruncate(descriptor, (off_t)size) == 0 && close(descriptor) == 0);
    begin_application(case_path);
    uint64_t empty_footprint = settled_footprint();
    cost_begin();
    OpenTimes times = open_file(path);
    cost_end();
    const AppDocument *entry = active_entry();
    String message = status_message_copy();
    bool is_loaded = entry != nullptr && entry->is_loaded;
    CHECK(is_loaded ? entry->document.size == size : message.size > 0);
    row("open",
        "%llu zero bytes: %s after %.1f ms; while loading the status line shows \"%.*s\"; then it says \"%.*s\"; footprint "
        "%.0f MB above the empty window",
        (unsigned long long)size, is_loaded ? "loaded" : "not loaded", milliseconds(times.idle_nanoseconds),
        (int)times.items_while_loading.size, (const char *)times.items_while_loading.data, (int)message.size,
        (const char *)message.data, megabytes(settled_footprint()) - megabytes(empty_footprint));
    if (is_loaded) {
        measure_movement(false);
        measure_long_line("no wrap");
        // Once more to where the caret was before: what the first time cost beyond this is the
        // price of pages of the mapped file that were no longer in memory.
        press_key("Command+Up");
        settle();
        char column[64];
        snprintf(column, sizeof(column), "1:%llu", (unsigned long long)(size / 2));
        cost_begin();
        press_key("Control+G");
        type_text(string_from_c_string(column));
        press_key("Return");
        settle();
        row("go to the middle of the line again", "the caret is at byte %llu",
            (unsigned long long)main_selection().caret_offset);
        cost_begin();
        press_key("Command+W");
        settle();
        cost_end();
        row("close the tab", "footprint then %+.0f MB against the empty window",
            megabytes(settled_footprint()) - megabytes(empty_footprint));
    }
    end_application();
    remove_case(case_path);
}

// The frame whose syntax pass ends the work leaves the drawing to the next frame when the pass
// has filled it up (app.h): no frame both spends what a frame that does not draw may spend and draws.
static void run_syntax_end_case(const char *name, uint64_t size) {
    file_label = name;
    String case_path = case_directory(name);
    String path = case_file(case_path, "source.cpp", HugeFileKind::Source, size, {});
    begin_application(case_path);
    open_file(path);
    CHECK(syntax_is_complete());
    const uint32_t ROUND_COUNT = 16;
    const uint64_t FULL_UPDATE_NANOSECONDS = 1000000;
    uint64_t full_frame_count = 0;
    uint64_t end_frame_count = 0;
    uint64_t worst_drawn_update_nanoseconds = 0;
    cost_begin();
    for (uint32_t round = 0; round < ROUND_COUNT; round += 1) {
        // A comment opened in front of everything, then taken back: every line gets another start state.
        press_key("Command+Up");
        if (round % 2 == 0) {
            type_text(string_literal("/*"));
        } else {
            press_key("Command+Z");
        }
        uint64_t frame_count = 0;
        while ((app.is_syntax_unfinished || !syntax_is_complete()) && frame_count < 1000000) {
            frame(nullptr, 0);
            frame_count += 1;
            bool is_drawn = app.frame_times.draw_nanoseconds > 0;
            uint64_t update_nanoseconds = app.frame_times.update_nanoseconds;
            if (is_drawn) worst_drawn_update_nanoseconds = maximum(worst_drawn_update_nanoseconds, update_nanoseconds);
            if (!is_drawn && update_nanoseconds > FULL_UPDATE_NANOSECONDS) full_frame_count += 1;
            if (!is_drawn && syntax_is_complete() && app.is_syntax_unfinished) end_frame_count += 1;
        }
        CHECK(syntax_is_complete() && !app.is_syntax_unfinished && app.frame_times.draw_nanoseconds > 0);
    }
    settle();
    // The passes did fill frames, and ended in frames that were full.
    CHECK(full_frame_count >= ROUND_COUNT / 2 && end_frame_count > 0);
    CHECK(worst_drawn_update_nanoseconds < FULL_UPDATE_NANOSECONDS);
    row("a comment opened in front of everything and taken back, 16 times",
        "%llu frames used more than 1 ms for the start states and drew nothing; %llu passes ended in a frame that left "
        "the drawing to the next; a frame that drew used %.2f ms for its update at most",
        (unsigned long long)full_frame_count, (unsigned long long)end_frame_count,
        milliseconds(worst_drawn_update_nanoseconds));
    end_application();
    remove_case(case_path);
}

// A tab closed while its file still loads, and the application ended with a document open: how
// long the load goes on behind the closed tab, and how long the end takes.
static void run_close_case(const char *name, uint64_t size) {
    file_label = name;
    String case_path = case_directory(name);
    String path = case_file(case_path, "source.cpp", HugeFileKind::Source, size, {});
    begin_application(case_path);
    uint64_t empty_footprint = settled_footprint();

    cost_begin();
    CHECK(app_open_path(&app, path));
    uint32_t document_index = active_document();
    CHECK(document_index != INVALID_INDEX);
    for (uint32_t frame_count = 0; frame_count < 3 && !app.documents[document_index].is_loaded; frame_count += 1) {
        frame_of_main_loop(0.3);
    }
    bool was_loading = !app.documents[document_index].is_loaded;
    uint64_t close_start = wall_time();
    uint64_t close_thread_start = thread_time();
    press_key("Command+W");
    uint64_t close_frame_nanoseconds = thread_time() - close_thread_start;
    CHECK(app_active_tab(&app) == INVALID_INDEX);
    settle();
    cost_end();
    CHECK(used_document_count() == 0 && app.jobs.started_count == 0);
    row("close the tab while the file loads",
        "the tab was closed %s; the frame of Command+W took %.2f ms and the load ended %.1f ms after it; footprint then "
        "%+.0f MB against the empty window",
        was_loading ? "while the file was loading" : "when the file was loaded already",
        milliseconds(close_frame_nanoseconds), milliseconds(wall_time() - close_start),
        megabytes(settled_footprint()) - megabytes(empty_footprint));

    open_file(path);
    CHECK(active_entry() != nullptr && active_entry()->is_loaded);
    press_key("Command+Down");
    type_text(string_literal("x"));
    press_key("Command+Z");
    settle();
    CHECK(!app_document_is_unsaved(&app, active_document()));
    cost_begin();
    // Command+Q is a menu item: the platform sends its request, not the key.
    PlatformEvent quit = {};
    quit.kind = PlatformEventKind::QuitRequest;
    send_event(&quit);
    while (!app.should_quit && frame_of_main_loop(0.3)) {}
    cost_end();
    CHECK(app.should_quit);
    uint64_t end_start = wall_time();
    end_application();
    row("quit with the document open", "the request to quit ended the main loop; freeing everything then took %.1f ms",
        milliseconds(wall_time() - end_start));
    remove_case(case_path);
}

static void run_cases(const char *cases) {
    bool is_cheap = strcmp(cases, "cheap") == 0;
    uint64_t megabyte = 1ull << 20;
    uint64_t size = megabytes_argument > 0 ? megabytes_argument * megabyte : (is_cheap ? 2 * megabyte : 100 * megabyte);
    if (case_is_wanted(cases, "source")) run_open_case("source", "source.cpp", HugeFileKind::Source, size, {}, false);
    if (case_is_wanted(cases, "source-crlf")) {
        run_open_case("source-crlf", "source.cpp", HugeFileKind::SourceCarriageReturns, size, {}, false);
    }
    if (case_is_wanted(cases, "close-source")) run_close_case("close-source", size);
    if (case_is_wanted(cases, "syntax-end")) {
        run_syntax_end_case("syntax-end", megabytes_argument > 0 ? size : 4 * megabyte);
    }
    if (case_is_wanted(cases, "edit-source")) {
        run_edit_case("edit-source", "source.cpp", HugeFileKind::Source, size, {}, "\n", false);
    }
    if (case_is_wanted(cases, "edit-source-crlf")) {
        run_edit_case("edit-source-crlf", "source.cpp", HugeFileKind::SourceCarriageReturns, size, {}, "\r\n", false);
    }
    if (case_is_wanted(cases, "find-source"))
        run_find_case("find-source", "source.cpp", HugeFileKind::Source, size, {}, "e");
    if (case_is_wanted(cases, "find-line-a")) {
        run_find_case("find-line-a", "line.txt", HugeFileKind::RepeatedBytes,
                      megabytes_argument > 0 ? size : (is_cheap ? megabyte : 1024 * megabyte), string_literal("a"),
                      "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
    }
    if (case_is_wanted(cases, "diff-source"))
        run_diff_case("diff-source", "source.cpp", HugeFileKind::Source, size, {}, false);
    if (case_is_wanted(cases, "diff-line")) {
        run_diff_case("diff-line", "line.txt", HugeFileKind::RepeatedBytes, size, string_literal("a"), true);
    }
    if (case_is_wanted(cases, "diff-identical-lines")) {
        run_diff_identical_case("diff-identical-lines", 39 * (is_cheap ? 20000ull : 1000000ull));
    }
    if (case_is_wanted(cases, "carets-lines")) {
        // Lines of 8000 bytes, one caret in each.
        static uint8_t line[8000];
        for (uint32_t index = 0; index < sizeof(line); index += 1)
            line[index] = index % 9 == 8 ? ' ' : (uint8_t)('a' + index % 26);
        line[sizeof(line) - 1] = '\n';
        const uint32_t counts[] = {10, 100, 1000, VIEW_SELECTION_LIMIT};
        const uint32_t cheap_counts[] = {10, 200};
        run_carets_case("carets-lines", "lines.txt", HugeFileKind::RepeatedBytes,
                        sizeof(line) * (is_cheap ? 300ull : 12000ull), {line, sizeof(line)}, false,
                        is_cheap ? cheap_counts : counts, is_cheap ? 2 : 4);
    }
    if (case_is_wanted(cases, "carets-line")) {
        const uint32_t counts[] = {10, 100, 1000, VIEW_SELECTION_LIMIT};
        const uint32_t cheap_counts[] = {10, 200};
        run_carets_case("carets-line", "line.txt", HugeFileKind::RepeatedBytes,
                        megabytes_argument > 0 ? size : (is_cheap ? megabyte : 1024 * megabyte), string_literal("a"), true,
                        is_cheap ? cheap_counts : counts, is_cheap ? 2 : 4);
    }
    if (case_is_wanted(cases, "pieces")) {
        run_pieces_case("pieces", megabytes_argument > 0 ? size : (is_cheap ? megabyte : 100 * megabyte),
                        is_cheap ? 3000 : 1000000);
    }
    uint64_t highlight_size =
        megabytes_argument > 0 ? megabytes_argument * megabyte : (is_cheap ? megabyte : 500 * megabyte);
    for (const HighlightCase &highlight : HIGHLIGHT_CASES) {
        if (case_is_wanted(cases, highlight.name)) run_highlight_case(&highlight, highlight_size);
    }
    uint64_t line_size = megabytes_argument > 0 ? megabytes_argument * megabyte : (is_cheap ? megabyte : 1024 * megabyte);
    for (const OpenCase &open_case : LINE_CASES) {
        if (!case_is_wanted(cases, open_case.name)) continue;
        run_open_case(open_case.name, open_case.file_name, open_case.kind, line_size,
                      {(const uint8_t *)open_case.pattern, open_case.pattern_size}, open_case.is_long_line);
    }
    for (const OpenCase &open_case : STRUCTURE_CASES) {
        // The cheap run opens one file of each kind.
        bool is_cheap_case = strstr(open_case.name, "lines-") != nullptr || strstr(open_case.name, "-cpp") != nullptr ||
                             strstr(open_case.name, "-bash") != nullptr;
        if (!case_is_wanted(cases, open_case.name) || (is_cheap && !is_cheap_case)) continue;
        run_open_case(open_case.name, open_case.file_name, open_case.kind, structure_case_size(&open_case, is_cheap),
                      string_from_c_string(open_case.pattern), false);
    }
    for (const LimitCase &limit : LIMIT_CASES) {
        if (is_cheap || !case_is_wanted(cases, limit.name)) continue;
        run_edit_case(limit.name, "source.cpp", HugeFileKind::Source, limit.size, {}, "\n", false);
    }
    if (!is_cheap && case_is_wanted(cases, "limit-largest-above")) {
        run_largest_case("limit-largest-above", DOCUMENT_FILE_SIZE_LIMIT + 1);
    }
    if (!is_cheap && case_is_wanted(cases, "limit-largest")) run_largest_case("limit-largest", DOCUMENT_FILE_SIZE_LIMIT);
    for (const OpenCase &open_case : LINE_CASES) {
        char name[64];
        snprintf(name, sizeof(name), "edit-%s", open_case.name);
        // The cheap run edits the lines that are hardest on clusters and segments.
        bool is_cheap_case = open_case.kind != HugeFileKind::RepeatedBytes || open_case.pattern_size == 3;
        if (is_cheap ? !is_cheap_case : !case_is_wanted(cases, name)) continue;
        if (strcmp(cases, "list") == 0) continue;
        run_edit_case(strdup(name), open_case.file_name, open_case.kind, line_size,
                      {(const uint8_t *)open_case.pattern, open_case.pattern_size},
                      open_case.kind == HugeFileKind::SegmentEdgeTerminators ? "\r\n" : "\n", open_case.is_long_line);
    }
}

int main(int argument_count, char **arguments) {
    // On request the test directory is made in the directory that was named: the helpers that
    // make the repository of a case and remove its files work inside a test directory only.
    if (argument_count > 2) setenv("TMPDIR", arguments[1], 1);
    app_tests_begin();
    directory = files.directory;
    String home = test_path(&files, "home");
    CHECK(mkdir(test_c_string(home), 0755) == 0);
    test_git_environment_set(home);
    if (argument_count > 2) {
        is_on_request = true;
        should_print_slow_frames = getenv("CX_HUGE_FILES_SLOW_FRAMES") != nullptr;
        if (argument_count > 3) megabytes_argument = strtoull(arguments[3], nullptr, 10);
        printf(
            "| file | operation | time | frames | above 2 ms | worst frame (events update draw render) | footprint | what "
            "happened |\n|---|---|---|---|---|---|---|---|\n");
    }
    run_cases(argument_count > 2 ? arguments[2] : "cheap");
    if (getenv("CX_HUGE_FILES_KEEP") != nullptr) {
        printf("the files are kept in %s\n", test_c_string(files.directory));
        return test_finish("app_huge_files");
    }
    test_files_end(&files);
    return test_finish("app_huge_files");
}
