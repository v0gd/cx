#include "test_app_find_strip_fixture.h"

// The find strip through the whole application: keys, text and the pointer arrive as events of a
// script; the oracle is a model in the test (the document as a flat byte array, matches found by
// the simplest loop) and the state of the App.

static const char *PICTURE_TEXT =
    "#include <cstdint>\n\n// Counts the bytes that are set.\nuint32_t count_set(const uint8_t *bytes, uint32_t count) {\n"
    "    uint32_t set_count = 0;\n    for (uint32_t index = 0; index < count; index += 1) {\n"
    "        if (bytes[index] != 0) set_count += 1;\n    }\n    return set_count;   // Count\n}\n";
static const char *SAMPLE_TEXT = "alpha beta gamma\nbeta Alpha alphabet\n\tgamma alpha\nomega\n";

static void test_open_and_close() {
    begin_with_file("open.txt", string_from_c_string(SAMPLE_TEXT), 900, 400, 1.0f);
    CHECK(!strip()->is_open && find_strip_height(&app) == 0.0f && app.focus == Focus::EditorArea);
    CHECK(selection_is(0, 0) && count_text_is(""));
    float editor_height = app.layout.editor_area.height;
    CHECK(run("key Command+F\nwait"));
    CHECK(strip()->is_open && !strip()->has_replacement_row && app.focus == Focus::FindStrip);
    CHECK(strip()->focused_field == FindStripField::Pattern && pattern_text().size == 0);
    float strip_height = app.layout.find_strip.height;
    CHECK(strip_height > 0.0f && strip_height == floorf(strip_height));
    CHECK(app.layout.editor_area.height == editor_height - strip_height);
    CHECK(app.layout.find_strip.y + strip_height == app.layout.status_line.y);

    // Text goes to the pattern field, not to the document; keys of the field edit it.
    CHECK(run("text alpha\nwait") && string_equals(pattern_text(), string_literal("alpha")));
    CHECK(document_is(string_from_c_string(SAMPLE_TEXT)));
    CHECK(run("key Backspace\nkey Left\ntext x\nwait") && string_equals(pattern_text(), string_literal("alpxh")));
    CHECK(run("key Command+A\ntext beta\nwait") && string_equals(pattern_text(), string_literal("beta")));

    // The second row; the Tab key moves between the two fields and back.
    CHECK(run("key Option+Command+F\nwait") && strip()->has_replacement_row && strip()->is_open);
    CHECK(app.layout.find_strip.height > strip_height && strip()->focused_field == FindStripField::Pattern);
    CHECK(run("key Tab\ntext new\nwait") && strip()->focused_field == FindStripField::Replacement);
    CHECK(string_equals(ui_text_field_text(&strip()->replacement_field), string_literal("new")));
    CHECK(string_equals(pattern_text(), string_literal("beta")));
    CHECK(run("key Shift+Tab\nwait") && strip()->focused_field == FindStripField::Pattern);
    CHECK(run("key Command+F\nwait") && !strip()->has_replacement_row && app.layout.find_strip.height == strip_height);
    CHECK(run("key Tab\nwait") && strip()->focused_field == FindStripField::Pattern);

    // Cut, copy and paste act on the field.
    CHECK(run("key Command+A\nkey Command+C\nkey Right\nkey Command+V\nwait"));
    CHECK(string_equals(pattern_text(), string_literal("betabeta")));
    CHECK(run("key Command+A\nkey Command+X\nwait") && pattern_text().size == 0);
    CHECK(run("key Command+V\nkey Command+V\nwait") && string_equals(pattern_text(), string_literal("betabetabetabeta")));

    // Escape closes and gives the focus back; the pattern stays.
    CHECK(run("key Escape\nwait") && !strip()->is_open && app.focus == Focus::EditorArea);
    CHECK(app.layout.find_strip.height == 0.0f && app.layout.editor_area.height == editor_height);
    CHECK(string_equals(pattern_text(), string_literal("betabetabetabeta")));
    CHECK(run("text !\nwait") && document_is(string_literal("alpha ! gamma\nbeta Alpha alphabet\n\tgamma alpha\nomega\n")));

    // The close button, and a press into a field.
    CHECK(run("key Option+Command+F\nwait") && strip()->is_open);
    press_item(ui_id(string_literal("find replacement"), 0), PointerButton::Left);
    CHECK(strip()->focused_field == FindStripField::Replacement && app.focus == Focus::FindStrip);
    press_item(ui_id(string_literal("find pattern"), 0), PointerButton::Left);
    CHECK(strip()->focused_field == FindStripField::Pattern);
    press_item(ui_id(string_literal("find match case"), 0), PointerButton::Left);
    CHECK(strip()->options.is_case_sensitive && !strip()->options.is_whole_word);
    press_item(ui_id(string_literal("find whole word"), 0), PointerButton::Left);
    CHECK(strip()->options.is_case_sensitive && strip()->options.is_whole_word);
    press_item(ui_id(string_literal("find match case"), 0), PointerButton::Left);
    CHECK(!strip()->options.is_case_sensitive && strip()->options.is_whole_word);
    // The two toggles have keys, and the keys leave the text of the field alone.
    String pattern_before = string_copy(pattern_text(), &files.arena);
    CHECK(run("key Option+Command+W\nwait") && !strip()->options.is_case_sensitive && !strip()->options.is_whole_word);
    CHECK(run("key Option+Command+C\nwait") && strip()->options.is_case_sensitive && !strip()->options.is_whole_word);
    CHECK(run("key Option+Command+C\nwait") && !strip()->options.is_case_sensitive);
    CHECK(string_equals(pattern_text(), pattern_before) && strip()->is_open && app.focus == Focus::FindStrip);
    press_item(ui_id(string_literal("find close"), 0), PointerButton::Left);
    CHECK(!strip()->is_open && app.focus == Focus::EditorArea);
    app_end();
}

// Offsets in SAMPLE_TEXT: "alpha" at 0, 22 ("Alpha"), 28 (in "alphabet") and 44.
// The instances of the frame drawn last that have the color of the current match.
static uint32_t current_match_instance_count() {
    Color color = app.theme.colors[(uint32_t)ThemeColor::SearchMatchCurrentBackground];
    uint32_t count = 0;
    for (uint64_t index = 0; index < app.draw_list.instances.count; index += 1) {
        const DrawInstance *instance = &app.draw_list.instances.items[index];
        bool has_color = instance->color.red == color.red && instance->color.green == color.green &&
                         instance->color.blue == color.blue && instance->color.alpha == color.alpha;
        count += instance->kind == DrawKind::Rectangle && has_color ? 1 : 0;
    }
    return count;
}

static void test_next_and_previous() {
    begin_with_file("next.txt", string_from_c_string(SAMPLE_TEXT), 900, 400, 1.0f);
    CHECK(run("key Command+G\nwait") && message_is("there is no pattern to search for: Command+F"));
    CHECK(current_match_instance_count() == 0);
    CHECK(run("key Command+F\ntext alpha\nwait") && selection_is(0, 5) && count_text_is("1 of 4") && message_is(""));
    CHECK(main_selection()->caret_offset == 5);
    // The match the strip stands at has its own color, and loses it when the caret moves on.
    CHECK(current_match_instance_count() == 1);
    CHECK(run("key Escape\nkey Right\nkey Command+F\nwait") && current_match_instance_count() == 0);
    CHECK(run("key Shift+Return\nwait") && selection_is(0, 5) && current_match_instance_count() == 1);
    CHECK(run("key Return\nwait") && selection_is(22, 27) && count_text_is("2 of 4"));
    CHECK(run("key Command+G\nwait") && selection_is(28, 33) && count_text_is("3 of 4"));
    CHECK(run("key Return\nwait") && selection_is(44, 49) && count_text_is("4 of 4") && message_is(""));
    CHECK(run("key Return\nwait") && selection_is(0, 5) && count_text_is("1 of 4"));
    CHECK(message_is("the search went on from the start of the document"));
    CHECK(run("key Shift+Return\nwait") && selection_is(44, 49) && count_text_is("4 of 4"));
    CHECK(message_is("the search went on from the end of the document"));
    CHECK(run("key Shift+Command+G\nwait") && selection_is(28, 33) && message_is(""));
    press_item(ui_id(string_literal("find previous"), 0), PointerButton::Left);
    CHECK(selection_is(22, 27) && count_text_is("2 of 4"));
    press_item(ui_id(string_literal("find next"), 0), PointerButton::Left);
    CHECK(selection_is(28, 33));

    // An option searches again from the start of the main selection.
    press_item(ui_id(string_literal("find match case"), 0), PointerButton::Left);
    CHECK(selection_is(28, 33) && count_text_is("2 of 3"));
    press_item(ui_id(string_literal("find whole word"), 0), PointerButton::Left);
    CHECK(selection_is(44, 49) && count_text_is("2 of 2"));
    press_item(ui_id(string_literal("find match case"), 0), PointerButton::Left);
    CHECK(selection_is(44, 49) && count_text_is("3 of 3"));
    press_item(ui_id(string_literal("find whole word"), 0), PointerButton::Left);
    CHECK(selection_is(44, 49) && count_text_is("4 of 4"));

    // Typing goes on from the start of the selected match; a pattern without a match leaves the selection.
    CHECK(run("key Command+A\ntext a\nwait") && selection_is(44, 45));
    CHECK(run("text l\nwait") && selection_is(44, 46) && count_text_is("4 of 4"));
    CHECK(run("text x\nwait") && selection_is(44, 46) && count_text_is("no matches") && message_is(""));
    CHECK(run("key Return\nwait") && selection_is(44, 46) && message_is("the document has no match"));
    CHECK(run("key Backspace\nwait") && selection_is(44, 46) && count_text_is("4 of 4") && message_is(""));
    CHECK(run("key Command+A\nkey Backspace\nwait") && selection_is(44, 46) && count_text_is(""));
    CHECK(run("key Return\nwait") && message_is("there is no pattern to search for: Command+F"));

    // With the strip closed the last pattern is searched; the selection made in the editor is where it starts.
    CHECK(run("text gamma\nwait") && selection_is(11, 16) && count_text_is("1 of 2"));
    CHECK(run("key Escape\nwait") && !strip()->is_open && selection_is(11, 16) && app.focus == Focus::EditorArea);
    CHECK(run("key Command+G\nwait") && selection_is(38, 43) && app.focus == Focus::EditorArea);
    CHECK(run("key Command+Up\nkey Command+G\nwait") && selection_is(11, 16) && message_is(""));
    CHECK(run("key Shift+Command+G\nwait") && selection_is(38, 43));
    CHECK(message_is("the search went on from the end of the document"));
    CHECK(run("key Left\nkey Shift+Command+G\nwait") && selection_is(11, 16) && message_is(""));

    // The strip takes the pattern from a selection within one line, and from no other.
    CHECK(run("key Command+Up\nkey Shift+Option+Right\nkey Command+F\nwait"));
    CHECK(string_equals(pattern_text(), string_literal("alpha")) && selection_is(0, 5) && count_text_is("1 of 4"));
    CHECK(run("key Escape\nkey Command+A\nkey Command+F\nwait") && string_equals(pattern_text(), string_literal("alpha")));
    CHECK(selection_is(0, 56) && count_text_is("4 matches"));
    CHECK(run("key Return\nwait") && selection_is(0, 5) && message_is("the search went on from the start of the document"));
    app_end();
}

// A match that divides a cluster or a line terminator is shown as the whole clusters it touches
// and replaced byte for byte.
static void test_matches_inside_clusters() {
    begin_with_file("clusters.txt", string_literal("e\xCC\x81 e\r\nne\xCC\x81\r\n"), 900, 400, 1.0f);
    CHECK(run("key Option+Command+F\ntext e\nwait") && selection_is(0, 3) && count_text_is("1 of 3"));
    CHECK(strip()->selected_match_offset == 0);
    CHECK(run("key Return\nwait") && selection_is(4, 5) && count_text_is("2 of 3"));
    CHECK(run("key Return\nwait") && selection_is(8, 11) && count_text_is("3 of 3"));
    CHECK(run("key Tab\ntext o\nkey Command+Return\nwait"));
    CHECK(document_is(string_literal("e\xCC\x81 e\r\nno\xCC\x81\r\n")) && selection_is(0, 3));
    CHECK(run("key Shift+Tab\nwait"));
    set_field_text(string_literal("\xCC\x81"));
    wait_until_idle();
    CHECK(selection_is(0, 3) && count_text_is("1 of 2") && strip()->selected_match_offset == 1);
    CHECK(run("key Command+Return\nwait") && document_is(string_literal("eo e\r\nno\xCC\x81\r\n")));
    CHECK(selection_is(7, 10) && count_text_is("1 of 1") && strip()->selected_match_offset == 8);
    app_end();

    // A pattern that is a carriage return cannot be typed, but one taken from a selection can end in front of one.
    begin_with_file("terminators.txt", string_literal("a\r\nb\r\n"), 900, 400, 1.0f);
    CHECK(run("key Shift+Right\nkey Option+Command+F\nwait") && string_equals(pattern_text(), string_literal("a")));
    CHECK(selection_is(0, 1) && count_text_is("1 of 1"));
    CHECK(run("key Tab\ntext xy\nkey Command+Return\nwait") && document_is(string_literal("xy\r\nb\r\n")));
    CHECK(selection_is(2, 2) && count_text_is("no matches"));
    app_end();
}

static void test_replace() {
    begin_with_file("replace.txt", string_from_c_string(SAMPLE_TEXT), 900, 400, 1.0f);
    CHECK(run("key Option+Command+F\ntext alpha\nkey Tab\ntext alphaalpha\nwait") && selection_is(0, 5));
    // The replacement holds the pattern: the search goes on behind it.
    CHECK(run("key Command+Return\nwait"));
    CHECK(document_is(string_literal("alphaalpha beta gamma\nbeta Alpha alphabet\n\tgamma alpha\nomega\n")));
    CHECK(selection_is(27, 32) && count_text_is("3 of 5") && message_is(""));
    press_item(ui_id(string_literal("find replace"), 0), PointerButton::Left);
    CHECK(document_is(string_literal("alphaalpha beta gamma\nbeta alphaalpha alphabet\n\tgamma alpha\nomega\n")));
    CHECK(selection_is(38, 43) && count_text_is("5 of 6"));
    // Without a selected match Replace only goes to the next one.
    CHECK(run("key Shift+Tab\nwait"));
    app.focus = Focus::EditorArea;
    CHECK(run("key Command+Up\nwait"));
    press_item(ui_id(string_literal("find replace"), 0), PointerButton::Left);
    CHECK(document_is(string_literal("alphaalpha beta gamma\nbeta alphaalpha alphabet\n\tgamma alpha\nomega\n")));
    CHECK(selection_is(0, 5) && count_text_is("1 of 6"));
    // One undo per replacement.
    CHECK(run("key Command+Z\nwait"));
    CHECK(document_is(string_literal("alphaalpha beta gamma\nbeta Alpha alphabet\n\tgamma alpha\nomega\n")));
    CHECK(count_text_is("5 matches"));
    CHECK(run("key Command+Z\nwait") && document_is(string_from_c_string(SAMPLE_TEXT)) && count_text_is("4 matches"));
    CHECK(run("key Shift+Command+Z\nkey Shift+Command+Z\nwait") && count_text_is("6 matches"));

    // Replacing by nothing, the last match, and the wrap behind it.
    press_item(ui_id(string_literal("find replacement"), 0), PointerButton::Left);
    set_field_text({});
    CHECK(run("key Command+Down\nwait") && app.focus == Focus::FindStrip);
    app.focus = Focus::EditorArea;
    CHECK(run("key Command+Down\nkey Shift+Command+G\nwait") && selection_is(54, 59));
    CHECK(run("key Command+F\nkey Option+Command+F\nkey Command+Return\nwait"));
    CHECK(document_is(string_literal("alphaalpha beta gamma\nbeta alphaalpha alphabet\n\tgamma \nomega\n")));
    CHECK(selection_is(0, 5) && message_is("the search went on from the start of the document"));
    app_end();
}

static void test_replace_refused() {
    // UTF-16 with half a code unit at its end is kept byte for byte.
    begin_with_file("readonly.txt",
                    string_literal("\xFF\xFE"
                                   "a\0b\0a\0c"),
                    900, 400, 1.0f);
    CHECK(active_entry()->is_read_only);
    CHECK(run("key Option+Command+F\ntext a\nwait") && selection_is(2, 3) && count_text_is("1 of 2"));
    CHECK(run("key Command+Return\nwait") && message_is("readonly.txt is read-only: nothing is replaced in it"));
    CHECK(run("key Option+Command+Return\nwait") && message_is("readonly.txt is read-only: nothing is replaced in it"));
    CHECK(document_is(string_literal("\xFF\xFE"
                                     "a\0b\0a\0c")) &&
          strip()->replace_state == FindStripReplaceState::Idle);
    app_end();

    String no_paths[1] = {};
    app_begin(900, 400, 1.0f, no_paths, 0);
    CHECK(run("key Command+F\nwait") && !strip()->is_open && message_is("there is no document to search"));
    CHECK(run("key Command+G\nwait") && message_is("there is no document to search"));
    CHECK(run("key Control+G\nwait") && !strip()->is_line_popup_open);
    find_strip_replace(&app);
    CHECK(message_is("there is no document to replace in"));
    find_strip_replace_all(&app);
    CHECK(message_is("there is no document to replace in"));
    app_end();
}

static void test_replace_all() {
    begin_with_file("all.txt", string_from_c_string(SAMPLE_TEXT), 900, 400, 1.0f);
    CHECK(run("key Option+Command+F\ntext alpha\nkey Tab\ntext <alpha>\nwait") && selection_is(0, 5));
    uint64_t state_id = active_entry()->document.state_id;
    CHECK(run("key Option+Command+Return\nwait") && message_is("replaced 4 matches"));
    String replaced = string_literal("<alpha> beta gamma\nbeta <alpha> <alpha>bet\n\tgamma <alpha>\nomega\n");
    CHECK(document_is(replaced) && count_text_is("4 matches") && strip()->replace_state == FindStripReplaceState::Idle);
    CHECK(strip()->replace_arena.memory == nullptr && app.jobs.started_count == 0 && active_entry()->job_count == 0);
    // One undo brings every byte back, one redo replaces all again.
    app.focus = Focus::EditorArea;
    CHECK(run("key Command+Z\nwait") && document_is(string_from_c_string(SAMPLE_TEXT)));
    CHECK(active_entry()->document.state_id == state_id && count_text_is("4 matches"));
    CHECK(run("key Command+Z\nwait") && document_is(string_from_c_string(SAMPLE_TEXT)));
    CHECK(run("key Shift+Command+Z\nwait") && document_is(replaced));
    CHECK(run("key Command+Z\nwait") && document_is(string_from_c_string(SAMPLE_TEXT)));

    // Options count, the button works, and a pattern without a match changes nothing.
    press_item(ui_id(string_literal("find whole word"), 0), PointerButton::Left);
    press_item(ui_id(string_literal("find match case"), 0), PointerButton::Left);
    press_item(ui_id(string_literal("find replace all"), 0), PointerButton::Left);
    CHECK(message_is("replaced 2 matches"));
    CHECK(document_is(string_literal("<alpha> beta gamma\nbeta Alpha alphabet\n\tgamma <alpha>\nomega\n")));
    press_item(ui_id(string_literal("find pattern"), 0), PointerButton::Left);
    set_field_text(string_literal("delta"));
    state_id = active_entry()->document.state_id;
    CHECK(run("key Option+Command+Return\nwait") && message_is("the document has no match: nothing was replaced"));
    CHECK(app.status_line.message_kind == MessageKind::Warning && active_entry()->document.state_id == state_id);
    set_field_text({});
    CHECK(run("key Option+Command+Return\nwait") && message_is("all.txt: there is no pattern to replace"));

    // Replaced by nothing.
    press_item(ui_id(string_literal("find whole word"), 0), PointerButton::Left);
    press_item(ui_id(string_literal("find match case"), 0), PointerButton::Left);
    press_item(ui_id(string_literal("find pattern"), 0), PointerButton::Left);
    set_field_text(string_literal("a"));
    CHECK(run("key Tab\nwait"));
    set_field_text({});
    CHECK(run("key Option+Command+Return\nwait") && message_is("replaced 15 matches"));
    CHECK(document_is(string_literal("<lph> bet gmm\nbet lph lphbet\n\tgmm <lph>\nomeg\n")) && count_text_is("no matches"));
    app_end();
}

// A text of `match_count` lines "<index> ab": more matches of "ab" than a replace all has edits.
static String numbered_lines(uint32_t match_count, const char *word) {
    StringBuilder text = string_builder_create((uint64_t)match_count * 24, &files.arena);
    for (uint32_t index = 0; index < match_count; index += 1) {
        string_builder_append_uint64(&text, index);
        string_builder_append_byte(&text, ' ');
        string_builder_append(&text, string_from_c_string(word));
        string_builder_append_byte(&text, '\n');
    }
    return string_builder_string(&text);
}

static void test_replace_all_joined() {
    constexpr uint32_t MATCH_COUNT = 50000;
    uint64_t used_size = files.arena.used_size;
    String original = numbered_lines(MATCH_COUNT, "ab");
    begin_with_file("joined.txt", original, 900, 400, 1.0f);
    CHECK(run("key Option+Command+F\ntext AB\nkey Tab\ntext abab\nwait") && count_text_is("more than 9999"));
    CHECK(run("key Option+Command+Return\nwait") && message_is("replaced 50000 matches"));
    CHECK(document_is(numbered_lines(MATCH_COUNT, "abab")));
    const Document *document = &active_entry()->document;
    printf("  %u matches: %llu pieces, %llu undo records\n", MATCH_COUNT, (unsigned long long)document->piece_count,
           (unsigned long long)document->applied_undo_record_count);
    CHECK(document->piece_count <= 2 * FIND_REPLACE_EDIT_LIMIT + 1 &&
          document->applied_undo_record_count <= FIND_REPLACE_EDIT_LIMIT);
    CHECK(app_document_is_unsaved(&app, active_document()) && !app.is_input_held && app.waiting_events.count == 0);
    // The undo of the editor takes the whole group back, in steps.
    app.focus = Focus::EditorArea;
    CHECK(run("key Command+Z\nwait") && document_is(original) && !app_document_is_unsaved(&app, active_document()));
    CHECK(run("key Shift+Command+Z\nwait") && document_is(numbered_lines(MATCH_COUNT, "abab")));
    // Once more on top of it: the pieces of the first one are replaced, not added to.
    press_item(ui_id(string_literal("find replace all"), 0), PointerButton::Left);
    CHECK(message_is("replaced 100000 matches") && document_is(numbered_lines(MATCH_COUNT, "abababab")));
    CHECK(document->piece_count <= 2 * FIND_REPLACE_EDIT_LIMIT + 1);
    app_end();
    arena_rewind(&files.arena, used_size);
}

// Runs frames until the job of a replace all was taken and the first of its edits are in.
static void run_frames_until_applying() {
    uint32_t frame_count = 0;
    while ((strip()->replace_state == FindStripReplaceState::Searching ||
            (strip()->replace_state == FindStripReplaceState::Applying && strip()->replace_applied_edit_count == 0)) &&
           frame_count < 100000) {
        CHECK(platform_wait_events(nullptr, 0, 0.001) == 0);
        app_run_frame(&app, nullptr, 0);
        frame_count += 1;
    }
}

// What happens to the document between the start of the job and its end.
static void test_replace_all_interrupted() {
    constexpr uint32_t MATCH_COUNT = 6000;
    uint64_t used_size = files.arena.used_size;
    String original = numbered_lines(MATCH_COUNT, "ab");
    begin_with_file("interrupted.txt", original, 900, 400, 1.0f);
    AppDocument *entry = active_entry();
    CHECK(run("key Option+Command+F\ntext ab\nkey Tab\ntext xyz\nwait"));

    // An edit while the job searches: nothing is replaced, and the edit stays.
    find_strip_replace_all(&app);
    CHECK(strip()->replace_state == FindStripReplaceState::Searching && entry->job_count == 1);
    find_strip_replace_all(&app);
    CHECK(message_is("interrupted.txt: a replace all is still at work"));
    DocumentEdit edit = {0, 1, string_literal("9")};
    CHECK(document_apply_edits(&entry->document, &edit, 1, 77));
    CHECK(run("wait") && message_is("the document changed while replace all searched: nothing was replaced"));
    CHECK(strip()->replace_state == FindStripReplaceState::Idle && entry->job_count == 0 &&
          entry->document.size == original.size);
    uint64_t undo_group = 0;
    CHECK(document_undo(&entry->document, 10, &undo_group) == DocumentUndoResult::Finished && undo_group == 77);
    CHECK(document_is(original));

    // The document refuses the first edits: nothing has changed.
    find_strip_replace_all(&app);
    entry->document.is_redo_unfinished = true;
    CHECK(run("wait") && message_is("interrupted.txt refused the edits: nothing was replaced"));
    entry->document.is_redo_unfinished = false;
    CHECK(document_is(original) && strip()->replace_state == FindStripReplaceState::Idle && !app.is_input_held);

    // It refuses later ones: the edits that are in are taken back, and no redo brings them again.
    uint64_t state_id = entry->document.state_id;
    status_line_set_message(&app, MessageKind::Information, {});
    find_strip_replace_all(&app);
    run_frames_until_applying();
    CHECK(strip()->replace_state == FindStripReplaceState::Applying && app.is_input_held);
    CHECK(strip()->replace_applied_edit_count == FIND_STRIP_APPLIED_EDIT_LIMIT &&
          strip()->replace_edit_count == MATCH_COUNT);
    CHECK(entry->document.state_id != state_id && count_text_is("replacing 34%"));
    // The status line says so too, from the frame on in which the search has ended.
    CHECK(message_starts_with("replacing ") && app.status_line.message_kind == MessageKind::Information);
    strip()->replace_edits[0].offset = UINT64_MAX;
    wait_until_idle();
    CHECK(message_is("interrupted.txt refused a part of the edits: they were taken back, nothing is replaced"));
    CHECK(app.status_line.message_kind == MessageKind::Error && strip()->replace_state == FindStripReplaceState::Idle);
    CHECK(document_is(original) && entry->document.state_id == state_id);
    CHECK(entry->document.undo_records.count == entry->document.applied_undo_record_count);
    CHECK(run("key Shift+Command+Z\nwait") && document_is(original));

    // Keys wait while the edits go in.
    find_strip_replace_all(&app);
    run_frames_until_applying();
    CHECK(run("text Q") && app.waiting_events.count == 1 && app.is_input_held);
    CHECK(string_equals(ui_text_field_text(&strip()->replacement_field), string_literal("xyz")));
    CHECK(run("wait") && message_is("replaced 6000 matches") && document_is(numbered_lines(MATCH_COUNT, "xyz")));
    CHECK(string_equals(ui_text_field_text(&strip()->replacement_field), string_literal("xyzQ")) &&
          app.waiting_events.count == 0);
    CHECK(!app.is_input_held && count_text_is("no matches"));
    app.focus = Focus::EditorArea;
    CHECK(run("key Command+Z\nwait") && document_is(original));

    // The tab closes while the job searches.
    find_strip_replace_all(&app);
    uint32_t document_index = active_document();
    tab_destroy(&app, app_active_tab(&app));
    CHECK(entry->is_closing && entry->job_count == 1);
    CHECK(run("wait") && !app.documents[document_index].is_used && strip()->replace_state == FindStripReplaceState::Idle);
    CHECK(app.jobs.started_count == 0 && count_text_is(""));
    app_end();
    arena_rewind(&files.arena, used_size);
}

static uint64_t caret_line() {
    return document_line_at_offset(&active_entry()->document, main_selection()->caret_offset);
}

static bool caret_is(uint64_t line, uint64_t offset_in_line) {
    const Selection *selection = main_selection();
    const Document *document = &active_entry()->document;
    uint64_t found_line = document_line_at_offset(document, selection->caret_offset);
    uint64_t found_offset = selection->caret_offset - document_line_range(document, found_line).start_offset;
    bool is_expected =
        selection->anchor_offset == selection->caret_offset && found_line == line && found_offset == offset_in_line;
    if (!is_expected)
        fprintf(stderr, "the caret is in line %llu at byte %llu\n", (unsigned long long)found_line,
                (unsigned long long)found_offset);
    return is_expected;
}

static bool line_note_is(bool is_refused) {
    return strip()->is_line_popup_open && strip()->is_line_refused == is_refused;
}

static void test_go_to_line() {
    constexpr uint32_t LINE_COUNT = 1000;
    uint64_t used_size = files.arena.used_size;
    StringBuilder text = string_builder_create((uint64_t)LINE_COUNT * 24 + SEGMENT_SIZE_LIMIT * 8, &files.arena);
    for (uint32_t line = 0; line + 2 < LINE_COUNT; line += 1) {
        string_builder_append(&text, string_literal("e\xCC\x81 line "));
        string_builder_append_uint64(&text, line + 1);
        string_builder_append(&text, string_literal("\r\n"));
    }
    // The last line but one is longer than two segments, in letters of two bytes; the last line is empty.
    for (uint32_t index = 0; index < SEGMENT_SIZE_LIMIT + 100; index += 1)
        string_builder_append(&text, string_literal("\xC3\xA4"));
    string_builder_append(&text, string_literal("\n"));
    begin_with_file("lines.txt", string_builder_string(&text), 900, 400, 1.0f);
    CHECK(document_line_count(&active_entry()->document) == LINE_COUNT);

    CHECK(run("key Control+G\nwait") && strip()->is_line_popup_open && app.focus == Focus::FindStrip && line_note_is(false));
    CHECK(run("text 500\nwait") && caret_is(0, 0) &&
          string_equals(ui_text_field_text(&strip()->line_field), string_literal("500")));
    CHECK(run("key Return\nwait") && !strip()->is_line_popup_open && app.focus == Focus::EditorArea && caret_is(499, 0));
    // The caret's row is in the middle of the viewport.
    EditorAreaGeometry geometry = editor_area_geometry(&app.ui.metrics, app.layout.editor_area, LINE_COUNT, &app.settings);
    uint64_t top_line = document_line_at_offset(&active_entry()->document, active_view()->scroll.top_offset);
    CHECK(geometry.viewport_row_count >= 8 && caret_line() - top_line == geometry.viewport_row_count / 2);

    // The column counts clusters; behind the end of the line it is the end of the line.
    CHECK(run("key Control+G\ntext 12:3\nkey Return\nwait") && caret_is(11, 4));
    CHECK(run("key Control+G\ntext  7 : 1 \nkey Return\nwait") && caret_is(6, 0));
    CHECK(run("key Control+G\ntext 7:900\nkey Return\nwait") && caret_is(6, 10));
    CHECK(run("key Control+G\ntext 1\nkey Return\nwait") && caret_is(0, 0) && active_view()->scroll.top_offset == 0);
    CHECK(run("key Control+G\ntext 123456789012\nkey Return\nwait") && caret_is(LINE_COUNT - 1, 0));
    CHECK(run("key Control+G\ntext 1\nkey Return\nwait") && caret_is(0, 0));
    CHECK(run("key Control+G\ntext 99999999999999999999999\nkey Return\nwait") && caret_is(LINE_COUNT - 1, 0));
    // In the long line: clusters as far as the status line counts them, bytes behind that.
    CHECK(run("key Control+G\ntext 999:4001\nkey Return\nwait") && caret_is(LINE_COUNT - 2, 8000) &&
          status_has_item("line 999, column 4001"));
    CHECK(run("key Control+G\ntext 999:5000\nkey Return\nwait") && caret_is(LINE_COUNT - 2, 8192));
    CHECK(status_has_item("line 999, column 4097"));
    CHECK(run("key Control+G\ntext 999:9001\nkey Return\nwait") && caret_is(LINE_COUNT - 2, 9000) &&
          status_has_item("line 999, byte 9001"));
    CHECK(run("key Control+G\ntext 999:9002\nkey Return\nwait") && caret_is(LINE_COUNT - 2, 9000));
    CHECK(run("key Control+G\ntext 999:99999\nkey Return\nwait") &&
          caret_is(LINE_COUNT - 2, 2 * (SEGMENT_SIZE_LIMIT + 100)));

    // What is not a line is refused in the popup, which stays open until Escape.
    const char *refused[] = {"0", "x", "12:", ":3", "1:0", "1:2:3", "-4", "1.5"};
    CHECK(run("key Control+G\nkey Return\nwait") && line_note_is(true));
    for (const char *line : refused) {
        set_field_text(string_from_c_string(line));
        CHECK(line_note_is(false));
        CHECK(run("key Return\nwait") && line_note_is(true) && caret_is(LINE_COUNT - 2, 2 * (SEGMENT_SIZE_LIMIT + 100)));
    }
    // Other keys stay in the popup; text is the field's.
    CHECK(run("key Command+F\nkey Tab\ntext 77\nwait") && strip()->is_line_popup_open && !strip()->is_open);
    CHECK(run("key Escape\nwait") && !strip()->is_line_popup_open && app.focus == Focus::EditorArea);
    CHECK(caret_is(LINE_COUNT - 2, 2 * (SEGMENT_SIZE_LIMIT + 100)));

    // From the find strip, the popup gives the focus back to the strip when it is cancelled, and a
    // press outside cancels it.
    CHECK(run("key Command+F\ntext line 4\nwait") && strip()->is_open && app.focus == Focus::FindStrip);
    CHECK(run("key Control+G\ntext 9\nwait") && strip()->is_line_popup_open);
    CHECK(string_equals(pattern_text(), string_literal("line 4")));
    CHECK(run("press 5 5\nrelease 5 5\nwait") && !strip()->is_line_popup_open && app.focus == Focus::FindStrip);
    CHECK(run("text 5\nwait") && string_equals(pattern_text(), string_literal("line 45")));
    CHECK(run("key Control+G\ntext 9\nkey Return\nwait") && caret_is(8, 0) && app.focus == Focus::EditorArea &&
          strip()->is_open);
    app_end();
    arena_rewind(&files.arena, used_size);
}

static void save_named_frame(const char *name, const char *theme_name, float scale_factor) {
    uint8_t bytes[128];
    StringBuilder full_name = {bytes, 0, sizeof(bytes), false};
    string_builder_append(&full_name, string_from_c_string(name));
    string_builder_append_byte(&full_name, '_');
    string_builder_append(&full_name, string_from_c_string(theme_name));
    string_builder_append(&full_name, scale_factor == 1.0f ? string_literal("_1x") : string_literal("_2x"));
    string_builder_append_byte(&full_name, 0);
    save_frame((const char *)bytes);
}

static void test_pictures() {
    const char *themes[] = {"theme = dark\n", "theme = light\n"};
    const char *theme_names[] = {"dark", "light"};
    const float scale_factors[] = {2.0f, 1.0f};
    for (uint32_t index = 0; index < 4; index += 1) {
        const char *theme_name = theme_names[index % 2];
        float scale_factor = scale_factors[index / 2];
        uint32_t width = scale_factor == 1.0f ? 900 : 1800;
        uint32_t height = scale_factor == 1.0f ? 360 : 720;
        write_settings(themes[index % 2]);
        begin_with_file("picture.cpp", string_from_c_string(PICTURE_TEXT), width, height, scale_factor);
        CHECK(run("key Command+F\ntext count\nkey Return\nwait") && count_text_is("2 of 8"));
        save_named_frame("find_strip_match", theme_name, scale_factor);
        press_item(ui_id(string_literal("find match case"), 0), PointerButton::Left);
        press_item(ui_id(string_literal("find whole word"), 0), PointerButton::Left);
        CHECK(run("text er\nwait") && count_text_is("no matches"));
        save_named_frame("find_strip_no_matches", theme_name, scale_factor);
        CHECK(run("key Backspace\nkey Backspace\nkey Option+Command+F\nkey Tab\ntext total\nwait") &&
              count_text_is("1 of 2"));
        save_named_frame("find_strip_replace", theme_name, scale_factor);
        CHECK(run("key Control+G\ntext 7:5\nwait") && strip()->is_line_popup_open);
        save_named_frame("find_strip_go_to_line", theme_name, scale_factor);
        CHECK(run("key Command+A\ntext seven\nkey Return\nwait") && strip()->is_line_refused);
        save_named_frame("find_strip_go_to_line_refused", theme_name, scale_factor);
        app_end();
    }
    write_settings("");
}

int main() {
    app_tests_begin();
    if (!find_tests_begin()) return 1;

    test_open_and_close();
    test_next_and_previous();
    test_matches_inside_clusters();
    test_replace();
    test_replace_refused();
    test_replace_all();
    test_replace_all_joined();
    test_replace_all_interrupted();
    test_go_to_line();
    test_pictures();

    test_files_end(&files);
    return test_finish("app_find_strip");
}
