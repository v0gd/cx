#include <unistd.h>

#include "test_app_find_strip_fixture.h"

// The find strip at its limits: documents of a gigabyte, matches at every offset, ten million
// matches replaced at once, documents without room, searches that are interrupted. Each test
// prints what it measured. The sizes are the full ones in the optimized build; the unoptimized
// build and the guarded runs use smaller documents, which go through the same code.

#ifdef NDEBUG
constexpr bool IS_OPTIMIZED_BUILD = true;
#else
constexpr bool IS_OPTIMIZED_BUILD = false;
#endif

static Array<uint8_t> big_text;
static Array<uint8_t> chunk;
static char big_text_path[2048];
constexpr uint64_t CHUNK_SIZE = 1ull << 20;

// The size a test uses: `full_size` in the optimized build, less elsewhere.
static uint64_t scaled_size(uint64_t full_size, uint64_t unoptimized_size, uint64_t guarded_size) {
    if (memory_is_guarded()) return guarded_size;
    return IS_OPTIMIZED_BUILD ? full_size : unoptimized_size;
}

static double milliseconds_since(uint64_t start_nanoseconds) {
    return (double)(time_now_nanoseconds() - start_nanoseconds) / 1.0e6;
}

static String big_text_string() {
    return {big_text.items, big_text.count};
}

// Lines of `line_size` bytes: a number, the word "ab", and letters that are not in it.
static void fill_lines(uint64_t size, uint64_t line_size) {
    array_clear(&big_text);
    uint8_t *bytes = array_append(&big_text, size);
    CHECK(bytes != nullptr);
    memset(bytes, 'x', size);
    for (uint64_t offset = 0, line = 0; offset + line_size <= size; offset += line_size, line += 1) {
        uint64_t digits = line;
        for (uint32_t index = 0; index < 9; index += 1) {
            bytes[offset + 8 - index] = (uint8_t)('0' + digits % 10);
            digits /= 10;
        }
        memcpy(bytes + offset + 9, " ab ", 4);
        bytes[offset + line_size - 1] = '\n';
    }
}

static void begin_with_big_text(const char *name) {
    String path = test_path(&files, name);
    CHECK(test_file_write(path, big_text_string()));
    CHECK(path.size < sizeof(big_text_path));
    memcpy(big_text_path, path.data, path.size);
    big_text_path[path.size] = 0;
    app_begin(1200, 600, 1.0f, &path, 1);
    CHECK(active_document() != INVALID_INDEX && active_entry()->is_loaded);
    CHECK(active_entry()->document.size == big_text.count);
}

// Ends the application and removes the file, so that the files of this test never add up to
// more than the largest of them.
static void end_with_big_text() {
    app_end();
    CHECK(unlink(big_text_path) == 0);
}

static bool document_equals(String expected) {
    const Document *document = &active_entry()->document;
    if (document->size != expected.size) return false;
    for (uint64_t offset = 0; offset < expected.size; offset += CHUNK_SIZE) {
        uint64_t size = minimum(CHUNK_SIZE, expected.size - offset);
        document_read(document, offset, chunk.items, size);
        if (memcmp(chunk.items, expected.data + offset, size) != 0) return false;
    }
    return true;
}

// The document holds `original` with every "ab" replaced by `replacement`, found by the simplest loop.
static bool document_equals_replaced(String original, String replacement) {
    const Document *document = &active_entry()->document;
    uint64_t document_offset = 0;
    uint64_t chunk_size = 0;
    uint64_t chunk_offset = 0;
    uint64_t offset = 0;
    while (offset < original.size) {
        bool is_match = original.data[offset] == 'a' && offset + 1 < original.size && original.data[offset + 1] == 'b';
        String expected = is_match ? replacement : String{original.data + offset, 1};
        offset += is_match ? 2 : 1;
        for (uint64_t index = 0; index < expected.size; index += 1) {
            if (chunk_offset == chunk_size) {
                document_offset += chunk_size;
                chunk_size = minimum(CHUNK_SIZE, document->size - minimum(document->size, document_offset));
                if (chunk_size == 0) return false;
                document_read(document, document_offset, chunk.items, chunk_size);
                chunk_offset = 0;
            }
            if (chunk.items[chunk_offset] != expected.data[index]) return false;
            chunk_offset += 1;
        }
    }
    return document_offset + chunk_offset == document->size;
}

struct ReplaceTimes {
    double job_milliseconds;      // from the start to the frame that takes the job
    double total_milliseconds;    // to the last frame
    uint32_t applying_frame_count;
    uint64_t longest_update_nanoseconds;   // CPU time of the update of a frame that puts edits in
    uint64_t update_nanoseconds;           // of all those frames together
    uint32_t slow_frame_count;             // those whose update took more than 2 ms
    uint32_t edit_count;
};

// A replace all from the press to its last frame, frame by frame as the main loop runs them.
static ReplaceTimes run_replace_all() {
    ReplaceTimes times = {};
    PlatformEvent events[16];
    uint64_t record_count = active_entry()->document.applied_undo_record_count;
    uint64_t start = time_now_nanoseconds();
    find_strip_replace_all(&app);
    while (strip()->replace_state != FindStripReplaceState::Idle) {
        bool was_searching = strip()->replace_state == FindStripReplaceState::Searching;
        uint32_t event_count = platform_wait_events(events, 16, was_searching ? -1.0 : 0.0);
        app_run_frame(&app, events, event_count);
        if (was_searching && strip()->replace_state != FindStripReplaceState::Searching) {
            times.job_milliseconds = milliseconds_since(start);
        }
        if (!was_searching || strip()->replace_state == FindStripReplaceState::Applying) {
            times.applying_frame_count += 1;
            times.longest_update_nanoseconds = maximum(times.longest_update_nanoseconds, app.frame_times.update_nanoseconds);
            times.update_nanoseconds += app.frame_times.update_nanoseconds;
            times.slow_frame_count += app.frame_times.update_nanoseconds > 2000000 ? 1 : 0;
        }
    }
    times.total_milliseconds = milliseconds_since(start);
    uint64_t record_count_after = active_entry()->document.applied_undo_record_count;
    times.edit_count = (uint32_t)(record_count_after - minimum(record_count, record_count_after));
    wait_until_idle();
    return times;
}

static void print_replace_times(const char *what, const ReplaceTimes *times) {
    printf("  %s: job %.0f ms, to the last frame %.0f ms; %u edits in %u frames, update %.2f ms on average, %.2f ms the "
           "longest, %u above 2 ms; %llu pieces\n",
           what, times->job_milliseconds, times->total_milliseconds, times->edit_count, times->applying_frame_count,
           (double)times->update_nanoseconds / 1.0e6 / (double)maximum(times->applying_frame_count, 1u),
           (double)times->longest_update_nanoseconds / 1.0e6, times->slow_frame_count,
           (unsigned long long)active_entry()->document.piece_count);
}

static void open_strip(const char *pattern, const char *replacement) {
    press_key(Key::F, MODIFIER_OPTION | MODIFIER_COMMAND);
    set_field_text(string_from_c_string(pattern));
    press_key(Key::Tab, 0);
    set_field_text(string_from_c_string(replacement));
    press_key(Key::Tab, 0);
    CHECK(strip()->is_open && strip()->focused_field == FindStripField::Pattern);
}

static void undo_in_editor() {
    Focus focus = app.focus;
    app.focus = Focus::EditorArea;
    press_key(Key::Z, MODIFIER_COMMAND);
    wait_until_idle();
    app.focus = focus;
}

// One repeated byte and a pattern of that byte: a match at every offset.
static void test_repeated_byte() {
    uint64_t size = scaled_size(1ull << 30, 32ull << 20, 2ull << 20);
    array_clear(&big_text);
    memset(array_append(&big_text, size), 'a', size);
    begin_with_big_text("repeated.txt");
    uint64_t start = time_now_nanoseconds();
    CHECK(run("key Option+Command+F\ntext a\nwait") && selection_is(0, 1) && count_text_is("more than 9999"));
    printf("  %llu MB of one byte: first match and count %.1f ms", (unsigned long long)(size >> 20),
           milliseconds_since(start));
    start = time_now_nanoseconds();
    CHECK(run("key Shift+Return\nwait") && selection_is(size - 1, size));
    CHECK(message_is("the search went on from the end of the document"));
    CHECK(run("key Return\nwait") && selection_is(0, 1) && run("key Return\nkey Return\nwait") && selection_is(2, 3));
    printf(", previous and three times next %.1f ms", milliseconds_since(start));
    // As a whole word the byte matches nowhere, and every offset is a candidate.
    start = time_now_nanoseconds();
    press_item(ui_id(string_literal("find whole word"), 0), PointerButton::Left);
    CHECK(count_text_is("no matches") && selection_is(2, 3));
    printf(", no whole word in %.0f ms\n", milliseconds_since(start));
    press_item(ui_id(string_literal("find whole word"), 0), PointerButton::Left);
    CHECK(selection_is(2, 3) && count_text_is("more than 9999"));

    uint64_t state_id = active_entry()->document.state_id;
    ReplaceTimes times = run_replace_all();
    print_replace_times("every byte replaced by nothing", &times);
    CHECK(active_entry()->document.size == 0 && times.edit_count == 1 && count_text_is("no matches"));
    undo_in_editor();
    CHECK(active_entry()->document.state_id == state_id && document_equals(big_text_string()));

    CHECK(run("key Tab\ntext b\nkey Tab\nwait"));
    times = run_replace_all();
    print_replace_times("every byte replaced by another", &times);
    CHECK(times.edit_count == size / FIND_REPLACE_EDIT_TEXT_SIZE);
    memset(big_text.items, 'b', size);
    CHECK(document_equals(big_text_string()) && count_text_is("no matches"));
    undo_in_editor();
    memset(big_text.items, 'a', size);
    CHECK(active_entry()->document.state_id == state_id && document_equals(big_text_string()));

    if (size == FIND_REPLACE_TEXT_SIZE_LIMIT) {
        CHECK(run("key Tab\nkey Right\ntext b\nkey Tab\nwait"));
        times = run_replace_all();
        CHECK(message_is("replace all of 1073741824 matches needs 2.0 GB of new text, and the limit is 1.0 GB: nothing was "
                         "replaced"));
        CHECK(app.status_line.message_kind == MessageKind::Warning && active_entry()->document.state_id == state_id);
        printf("  two bytes for every byte: refused after %.0f ms\n", times.total_milliseconds);
    }
    end_with_big_text();
}

// Ten million matches in a gigabyte, one per line of 100 bytes.
static void test_ten_million_matches() {
    uint64_t size = scaled_size(1000000000, 40000000, 4000000);
    uint64_t match_count = size / 100;
    fill_lines(size, 100);
    begin_with_big_text("million.txt");
    const char *replacements[] = {"", "ABCDE", "xabx"};
    const char *names[] = {"replaced by nothing", "replaced by something longer",
                           "replaced by something that holds the pattern"};
    uint64_t state_id = active_entry()->document.state_id;
    for (uint32_t index = 0; index < 3; index += 1) {
        open_strip("ab", replacements[index]);
        wait_until_idle();
        ReplaceTimes times = run_replace_all();
        printf("  %llu matches in %llu MB %s\n", (unsigned long long)match_count, (unsigned long long)(size / 1000000),
               names[index]);
        print_replace_times("  ", &times);
        uint8_t message_bytes[64];
        StringBuilder message = {message_bytes, 0, sizeof(message_bytes), false};
        string_builder_append(&message, string_literal("replaced "));
        string_builder_append_uint64(&message, match_count);
        string_builder_append(&message, string_literal(" matches"));
        CHECK(string_equals(status_line_message(&app), string_builder_string(&message)));
        CHECK(times.edit_count <= FIND_REPLACE_EDIT_CAPACITY &&
              active_entry()->document.piece_count <= 2ull * times.edit_count + 1);
        CHECK(document_equals_replaced(big_text_string(), string_from_c_string(replacements[index])));
        // Two milliseconds are the aim; a machine that is busy with other work gets more room.
        if (IS_OPTIMIZED_BUILD && !memory_is_guarded()) CHECK(times.longest_update_nanoseconds < 50000000);
        uint64_t start = time_now_nanoseconds();
        undo_in_editor();
        printf("    one undo %.0f ms\n", milliseconds_since(start));
        CHECK(active_entry()->document.state_id == state_id && document_equals(big_text_string()));
    }

    // A replacement so long that the joined edits pass the limit of their text: refused as a whole.
    if (size == 1000000000) {
        open_strip("ab", "0123456789abcdef");
        ReplaceTimes times = run_replace_all();
        CHECK(message_is("replace all of 10000000 matches needs 1.1 GB of new text, and the limit is 1.0 GB: nothing was "
                         "replaced"));
        CHECK(active_entry()->document.state_id == state_id && active_entry()->document.piece_count == 1);
        printf("  a replacement of 16 bytes: refused after %.0f ms\n", times.total_milliseconds);
    }
    end_with_big_text();
}

// Sixty thousand matches are joined into fewer edits; sixteen thousand are one edit each, the
// most a frame can have to put in.
static void test_sixty_thousand_matches() {
    const uint64_t match_counts[] = {60000, 16000};
    for (uint32_t index = 0; index < 2; index += 1) {
        uint64_t match_count = match_counts[index];
        fill_lines(match_count * 100, 100);
        // Gaps of many sizes, so that the gap size the job picks joins some matches and not others.
        uint64_t random_state = 0x9E3779B97F4A7C15ull;
        for (uint64_t line = 0; line < match_count; line += 1) {
            random_state ^= random_state << 13;
            random_state ^= random_state >> 7;
            random_state ^= random_state << 17;
            uint64_t shift = random_state % 80;
            memcpy(big_text.items + line * 100 + 9, "    ", 4);
            memcpy(big_text.items + line * 100 + 9 + shift, " ab ", 4);
        }
        begin_with_big_text("thousands.txt");
        open_strip("ab", "replaced");
        wait_until_idle();
        ReplaceTimes times = run_replace_all();
        printf("  %llu matches in %llu MB\n", (unsigned long long)match_count,
               (unsigned long long)(match_count * 100 / 1000000));
        print_replace_times("  ", &times);
        CHECK(times.edit_count <= FIND_REPLACE_EDIT_LIMIT && times.edit_count > FIND_REPLACE_EDIT_LIMIT / 4);
        CHECK(index == 0 || times.edit_count == match_count);
        CHECK(document_equals_replaced(big_text_string(), string_literal("replaced")));
        uint64_t start = time_now_nanoseconds();
        undo_in_editor();
        printf("    one undo %.1f ms\n", milliseconds_since(start));
        CHECK(document_equals(big_text_string()) && !app_document_is_unsaved(&app, active_document()));
        end_with_big_text();
    }
}

// Twenty replace alls one after another: each replaces what the one before it put in.
static void test_twenty_in_a_row() {
    uint64_t match_count = scaled_size(200000, 50000, 20000);
    fill_lines(match_count * 100, 100);
    begin_with_big_text("twenty.txt");
    uint64_t start = time_now_nanoseconds();
    uint64_t piece_count_maximum = 0;
    for (uint32_t round = 0; round < 20; round += 1) {
        open_strip(round % 2 == 0 ? "ab" : "cd,", round % 2 == 0 ? "cd," : "ab");
        ReplaceTimes times = run_replace_all();
        CHECK(times.edit_count >= 1 && strip()->replace_arena.memory == nullptr);
        piece_count_maximum = maximum(piece_count_maximum, active_entry()->document.piece_count);
        if (round == 0) CHECK(document_equals_replaced(big_text_string(), string_literal("cd,")));
    }
    wait_until_idle();
    CHECK(document_equals(big_text_string()) && app.jobs.started_count == 0 && active_entry()->job_count == 0);
    printf("  twenty replace alls of %llu matches: %.0f ms, at most %llu pieces, %llu MB in the added store\n",
           (unsigned long long)match_count, milliseconds_since(start), (unsigned long long)piece_count_maximum,
           (unsigned long long)(active_entry()->document.added.size >> 20));
    CHECK(piece_count_maximum <= 2ull * FIND_REPLACE_EDIT_CAPACITY + 1);
    // Twenty undos lead back to the document as it was loaded.
    for (uint32_t round = 0; round < 20; round += 1) undo_in_editor();
    CHECK(document_equals(big_text_string()) && !app_document_is_unsaved(&app, active_document()));
    end_with_big_text();
}

// A document without room: at its piece limit, and with an added store that is nearly full.
static void test_documents_without_room() {
    constexpr uint32_t LINE_COUNT = VIEW_SELECTION_LIMIT;
    fill_lines((uint64_t)LINE_COUNT * 120, 120);
    begin_with_big_text("room.txt");
    AppDocument *entry = active_entry();
    Tab *tab = &app.tabs[app_active_tab(&app)];
    // The added store first: its size is staged, as the tests of the document do it, and nothing
    // reads the gap.
    Document *document = &entry->document;
    uint64_t room_size = 50000;
    uint64_t staged_size = DOCUMENT_ADDED_SIZE_LIMIT - room_size;
    uint64_t staged_block_count = staged_size / NEWLINE_BLOCK_SIZE + 1;
    CHECK(document->added.size == 0);
    CHECK(array_append(&document->added.newlines_before_block,
                       staged_block_count - document->added.newlines_before_block.count) != nullptr);
    document->added.size = staged_size;
    uint64_t state_id = document->state_id;
    open_strip("ab", "abcdefgh");
    ReplaceTimes times = run_replace_all();
    CHECK(message_is("replace all of 10000 matches needs 80000 bytes of new text, and the document has room for 50000 "
                     "bytes: nothing was replaced; save it to go on (it is reloaded then, and its undo history ends)"));
    CHECK(entry->should_reload_after_save);
    entry->should_reload_after_save = false;
    CHECK(document->state_id == state_id && document->added.size == staged_size && times.edit_count == 0);
    open_strip("ab", "abcde");
    times = run_replace_all();
    CHECK(message_is("replaced 10000 matches") && document->added.size == staged_size + 50000);
    CHECK(document_equals_replaced(big_text_string(), string_literal("abcde")));
    open_strip("b", "ab");
    times = run_replace_all();
    CHECK(message_is("replace all of 10000 matches needs 20000 bytes of new text, and the document has room for 0 "
                     "bytes: nothing was replaced; save it to go on (it is reloaded then, and its undo history ends)"));
    CHECK(entry->should_reload_after_save);
    entry->should_reload_after_save = false;
    undo_in_editor();
    CHECK(document->state_id == state_id && document_equals(big_text_string()));

    // Then the pieces: a caret in every line, and each typed byte behind a step to the right cuts
    // the line's piece once more.
    app.focus = Focus::EditorArea;
    array_clear(&tab->view.selections);
    Selection *selections = array_append(&tab->view.selections, LINE_COUNT);
    CHECK(selections != nullptr);
    for (uint32_t line = 0; line < LINE_COUNT && selections != nullptr; line += 1) {
        selections[line] = {};
        selections[line].anchor_offset = (uint64_t)line * 120 + 20;
        selections[line].caret_offset = (uint64_t)line * 120 + 20;
    }
    tab->view.main_selection_index = 0;
    // The typed bytes are removed again, which needs no room in the added store.
    document->added.size = 0;
    uint32_t round_count = 0;
    uint64_t start = time_now_nanoseconds();
    while (document->piece_count + 2ull * LINE_COUNT <= DOCUMENT_PIECE_LIMIT && round_count < 200) {
        CHECK(run("key Right\ntext y"));
        round_count += 1;
    }
    wait_until_idle();
    printf("  %u rounds of %u edits in %.0f ms: %llu pieces\n", round_count, LINE_COUNT, milliseconds_since(start),
           (unsigned long long)document->piece_count);
    CHECK(document->piece_count + 2ull * LINE_COUNT > DOCUMENT_PIECE_LIMIT && message_is(""));
    state_id = document->state_id;
    uint64_t size = document->size;
    open_strip("ab", "c");
    times = run_replace_all();
    CHECK(message_is("room.txt has no room for the edits that replace 10000 matches (10000 bytes of new text): nothing was "
                     "replaced; save it to go on (it is reloaded then, and its undo history ends)"));
    CHECK(app.status_line.message_kind == MessageKind::Warning && document->state_id == state_id && document->size == size);
    CHECK(times.edit_count == 0 && strip()->replace_arena.memory == nullptr && entry->should_reload_after_save);
    entry->should_reload_after_save = false;
    // A single replacement is refused as well, with the selection staying on its match.
    for (uint64_t offset = 70; document->piece_count + 2 <= DOCUMENT_PIECE_LIMIT && offset < document->size; offset += 130) {
        DocumentEdit edit = {offset, 0, string_literal("z")};
        CHECK(document_apply_edits(document, &edit, 1, 5));
    }
    CHECK(document->piece_count + 2 > DOCUMENT_PIECE_LIMIT);
    CHECK(run("key Return\nwait") && strip()->has_selected_match);
    uint64_t match_offset = strip()->selected_match_offset;
    state_id = document->state_id;
    CHECK(run("key Command+Return\nwait") && document->state_id == state_id);
    CHECK(message_is("room.txt has no room for more edits: nothing was replaced; save it to go on (it is reloaded then, "
                     "and its undo history ends)"));
    CHECK(selection_is(match_offset, match_offset + 2) && count_text_is("more than 9999"));
    CHECK(entry->should_reload_after_save);

    // The save the message asks for: the document comes back in one piece, and all is replaced.
    uint32_t generation = entry->generation;
    size = document->size;
    CHECK(run("key Command+S\nwait") && entry->generation == generation + 1 && !entry->should_reload_after_save);
    CHECK(document->piece_count == 1 && document->size == size && document->added.size == 0);
    times = run_replace_all();
    CHECK(message_is("replaced 10000 matches") && document->size == size - 10000 && times.edit_count == 10000);
    CHECK(count_text_is("no matches"));
    end_with_big_text();
}

// A search that takes several frames while the document is edited, reloaded and closed.
static void test_search_interrupted() {
    uint64_t size = scaled_size(256ull << 20, 4 * FIND_STRIP_HEADLESS_STEP_SIZE, 4 * FIND_STRIP_HEADLESS_STEP_SIZE);
    array_clear(&big_text);
    memset(array_append(&big_text, size), '.', size);
    memcpy(big_text.items + size - 100, "needle", 6);
    memcpy(big_text.items + size / 2, "\nneedl\n", 7);
    begin_with_big_text("interrupted.txt");
    AppDocument *entry = active_entry();
    press_key(Key::F, MODIFIER_COMMAND);
    type_text(string_literal("needle"));
    // Frames follow as the main loop runs them; each searches a part.
    app_run_frame(&app, nullptr, 0);
    CHECK(strip()->search_kind == FindStripSearchKind::First && strip()->search_offset > 0 && strip()->search_offset < size);
    CHECK(count_text_is("searching") && app_wait_timeout_seconds(&app) == 0.0);

    // An edit in front of the place the search has reached: it starts over and finds the match where it is now.
    DocumentEdit edit = {0, 0, string_literal("needle?")};
    CHECK(document_apply_edits(&entry->document, &edit, 1, 9));
    wait_until_idle();
    // The caret was at the start, in front of the inserted text, which holds the pattern.
    CHECK(selection_is(0, 6) && count_text_is("1 of 2") && !strip()->has_no_match);
    CHECK(run("key Return\nwait") && selection_is(size - 100 + 7, size - 94 + 7) && count_text_is("2 of 2"));

    // The count is running when the pattern changes, and the new search when an option changes.
    press_key(Key::Backspace, 0);
    app_run_frame(&app, nullptr, 0);
    CHECK(strip()->search_kind == FindStripSearchKind::None && !strip()->is_count_finished && count_text_is("searching"));
    press_item(ui_id(string_literal("find match case"), 0), PointerButton::Left);
    CHECK(selection_is(size - 100 + 7, size - 95 + 7) && count_text_is("3 of 3"));
    CHECK(run("key Return\nwait") && selection_is(0, 5) && count_text_is("1 of 3"));

    // A reload while a search runs: the new document is searched from the main selection. The
    // reload has read the file and waits for a job that reads the old document, which this test plays.
    type_text(string_literal("e"));
    wait_until_idle();
    CHECK(selection_is(0, 6) && count_text_is("1 of 2"));
    uint32_t generation = entry->generation;
    CHECK(app_document_begin_job(&app, active_document()) && app_document_reload(&app, active_document()));
    wait_until_idle();
    CHECK(entry->has_reloaded_document && entry->generation == generation);
    press_key(Key::Return, 0);
    CHECK(strip()->search_kind == FindStripSearchKind::Next && strip()->search_offset > 6);
    app_document_end_job(&app, active_document());
    app_run_frame(&app, nullptr, 0);
    CHECK(entry->generation == generation + 1 && entry->document.size == size);
    CHECK(strip()->search_kind == FindStripSearchKind::Next && strip()->search_offset <= 6 + FIND_STRIP_HEADLESS_STEP_SIZE);
    wait_until_idle();
    CHECK(strip()->search_kind == FindStripSearchKind::None && selection_is(size - 100, size - 94) &&
          count_text_is("1 of 1"));

    // The tab closes while a search runs.
    CHECK(run("key Command+Up\nwait"));
    press_key(Key::G, MODIFIER_COMMAND);
    app_run_frame(&app, nullptr, 0);
    CHECK(strip()->search_kind == FindStripSearchKind::Next);
    tab_destroy(&app, app_active_tab(&app));
    wait_until_idle();
    CHECK(app_active_tab(&app) == INVALID_INDEX && strip()->search_kind == FindStripSearchKind::None && count_text_is(""));
    CHECK(run("key Return\nkey Command+Return\nkey Option+Command+Return\nkey Control+G\nwait"));
    CHECK(message_is("there is no document to go to a line of") && !strip()->is_line_popup_open);
    end_with_big_text();
}

// One line of 256 MB.
static void test_single_line() {
    uint64_t size = scaled_size(256ull << 20, 32ull << 20, 2ull << 20);
    array_clear(&big_text);
    uint8_t *bytes = array_append(&big_text, size);
    for (uint64_t offset = 0; offset < size; offset += 1) bytes[offset] = (uint8_t)"ab "[offset % 3];
    begin_with_big_text("line.txt");
    CHECK(document_line_count(&active_entry()->document) == 1);
    uint64_t start = time_now_nanoseconds();
    CHECK(run("key Command+F\ntext ab\nwait") && selection_is(0, 2) && count_text_is("more than 9999"));
    CHECK(run("key Shift+Return\nwait") && selection_is((size - 2) / 3 * 3, (size - 2) / 3 * 3 + 2));
    CHECK(run("key Return\nkey Return\nwait") && selection_is(3, 5));
    printf("  one line of %llu MB: four searches %.1f ms", (unsigned long long)(size >> 20), milliseconds_since(start));
    start = time_now_nanoseconds();
    CHECK(run("key Control+G\ntext 1:100000001\nkey Return\nwait"));
    uint64_t column_offset = minimum<uint64_t>(100000000, size);
    CHECK(selection_is(column_offset, column_offset) && !strip()->is_line_popup_open);
    CHECK(run("key Control+G\ntext 7:3\nkey Return\nwait") && selection_is(2, 2));
    printf(", two times go to line %.1f ms\n", milliseconds_since(start));
    open_strip("ab", "abc");
    uint64_t state_id = active_entry()->document.state_id;
    ReplaceTimes times = run_replace_all();
    print_replace_times("every \"ab\" of the line replaced", &times);
    CHECK(document_equals_replaced(big_text_string(), string_literal("abc")));
    start = time_now_nanoseconds();
    undo_in_editor();
    printf("    one undo %.1f ms\n", milliseconds_since(start));
    CHECK(active_entry()->document.state_id == state_id && document_equals(big_text_string()));
    end_with_big_text();
}

// The longest pattern a field holds, pasted; more than that is cut by the field.
static void test_long_pattern() {
    array_clear(&big_text);
    uint64_t size = 3 * UI_TEXT_FIELD_SIZE_LIMIT + 300;
    uint8_t *bytes = array_append(&big_text, size);
    for (uint64_t offset = 0; offset < size; offset += 1)
        bytes[offset] = (uint8_t)('a' + offset % (UI_TEXT_FIELD_SIZE_LIMIT + 100) % 23);
    begin_with_big_text("pattern.txt");
    CHECK(platform_write_clipboard_text({bytes, UI_TEXT_FIELD_SIZE_LIMIT}) == ClipboardResult::Ok);
    CHECK(run("key Command+F\nkey Command+V\nwait") && pattern_text().size == UI_TEXT_FIELD_SIZE_LIMIT);
    CHECK(selection_is(0, UI_TEXT_FIELD_SIZE_LIMIT) && count_text_is("1 of 3"));
    CHECK(run("key Return\nwait") && selection_is(UI_TEXT_FIELD_SIZE_LIMIT + 100, 2 * UI_TEXT_FIELD_SIZE_LIMIT + 100));
    CHECK(platform_write_clipboard_text({bytes, UI_TEXT_FIELD_SIZE_LIMIT + 50}) == ClipboardResult::Ok);
    CHECK(run("key Command+A\nkey Command+V\nwait") && pattern_text().size == UI_TEXT_FIELD_SIZE_LIMIT);
    CHECK(count_text_is("2 of 3"));
    // A selection longer than a field holds does not become the pattern.
    CHECK(run("key Escape\nkey Command+Up\nkey Shift+Command+Down\nkey Command+F\nwait"));
    CHECK(pattern_text().size == UI_TEXT_FIELD_SIZE_LIMIT && selection_is(0, size) && count_text_is("3 matches"));
    open_strip("abcdefgh", "");
    ReplaceTimes times = run_replace_all();
    CHECK(times.edit_count > 100 && message_starts_with("replaced "));
    end_with_big_text();
}

// A replace all that does not come to its end: cancelled with Escape, by a reload, by the tab
// closing while the edits go in.
static void test_replace_all_stopped() {
    uint64_t size = scaled_size(256ull << 20, 64ull << 20, 8ull << 20);
    array_clear(&big_text);
    memset(array_append(&big_text, size), 'a', size);
    begin_with_big_text("stopped.txt");
    AppDocument *entry = active_entry();
    uint64_t state_id = entry->document.state_id;
    open_strip("a", "bb");

    uint64_t start = time_now_nanoseconds();
    find_strip_replace_all(&app);
    CHECK(strip()->replace_state == FindStripReplaceState::Searching && entry->job_count == 1);
    CHECK(message_is("replace all is searching; Escape in the find strip cancels it"));
    press_key(Key::Escape, 0);
    CHECK(strip()->is_open && strip()->replace_state == FindStripReplaceState::Searching);
    wait_until_idle();
    printf("  %llu MB of matches, Escape: the job ends after %.1f ms\n", (unsigned long long)(size >> 20),
           milliseconds_since(start));
    CHECK(message_is("replace all was cancelled: nothing was replaced") &&
          strip()->replace_state == FindStripReplaceState::Idle);
    CHECK(entry->job_count == 0 && app.jobs.started_count == 0 && entry->document.state_id == state_id);
    // The next Escape closes the strip.
    press_key(Key::Escape, 0);
    CHECK(!strip()->is_open && app.focus == Focus::EditorArea);

    // A reload does not wait for the search: it cancels it.
    open_strip("a", "bb");
    uint32_t generation = entry->generation;
    start = time_now_nanoseconds();
    find_strip_replace_all(&app);
    CHECK(app_document_reload(&app, active_document()));
    wait_until_idle();
    printf("  a reload: the job ends and the file is loaded after %.1f ms\n", milliseconds_since(start));
    CHECK(entry->generation == generation + 1 && strip()->replace_state == FindStripReplaceState::Idle);
    CHECK(message_is("reloaded stopped.txt") && document_equals(big_text_string()));
    CHECK(entry->job_count == 0 && app.jobs.started_count == 0 && !app_document_is_unsaved(&app, active_document()));
    // The reload has read the file and waits for a job of another part, which this test plays:
    // nothing is replaced in the document that is about to go.
    CHECK(app_document_begin_job(&app, active_document()) && app_document_reload(&app, active_document()));
    wait_until_idle();
    CHECK(entry->has_reloaded_document && entry->generation == generation + 1);
    find_strip_replace_all(&app);
    CHECK(message_is("the document is being reloaded: nothing was replaced"));
    CHECK(strip()->replace_state == FindStripReplaceState::Idle && entry->job_count == 1);
    app_document_end_job(&app, active_document());
    wait_until_idle();
    CHECK(entry->generation == generation + 2 && document_equals(big_text_string()));

    // An undo that is not finished: nothing is replaced on top of it.
    entry->document.is_undo_unfinished = true;
    find_strip_replace_all(&app);
    CHECK(message_is("stopped.txt: an undo is still at work") && strip()->replace_state == FindStripReplaceState::Idle);
    find_strip_replace(&app);
    CHECK(message_is("stopped.txt: an undo is still at work"));
    entry->document.is_undo_unfinished = false;

    // The tab closes while the edits go in, which no key can do then: what is left is dropped.
    open_strip("a", "b");
    find_strip_replace_all(&app);
    PlatformEvent events[16];
    while (strip()->replace_state == FindStripReplaceState::Searching) {
        uint32_t event_count = platform_wait_events(events, 16, -1.0);
        app_run_frame(&app, events, event_count);
    }
    CHECK(strip()->replace_state == FindStripReplaceState::Applying && app.is_input_held);
    CHECK(strip()->replace_applied_edit_count > 0 && strip()->replace_applied_edit_count < strip()->replace_edit_count);
    uint32_t document_index = active_document();
    tab_destroy(&app, app_active_tab(&app));
    wait_until_idle();
    CHECK(!app.documents[document_index].is_used && strip()->replace_state == FindStripReplaceState::Idle &&
          !app.is_input_held);
    CHECK(message_is("the document was closed or reloaded while its matches were replaced"));
    CHECK(strip()->replace_arena.memory == nullptr && app.jobs.started_count == 0);
    end_with_big_text();
}

// Bytes that are not UTF-8 around and inside the matches: the search and the replacements work
// on bytes, and a field holds only valid text, so the pattern itself is always valid.
static void test_invalid_bytes() {
    array_clear(&big_text);
    const uint8_t unit[] = {0xFF, 'a', 'b', 0xC3, 'a', 'b', 0xA9, 0xE2, 0x82, 'a', 'b', 0x80, '\n', 0xC3, 0xA9, 0xF0, 0x9F};
    uint64_t unit_count = scaled_size(40000, 40000, 2000);
    for (uint64_t index = 0; index < unit_count; index += 1)
        memcpy(array_append(&big_text, sizeof(unit)), unit, sizeof(unit));
    begin_with_big_text("invalid.txt");
    CHECK(!active_entry()->is_read_only);
    CHECK(run("key Option+Command+F\ntext ab\nwait") && strip()->has_selected_match && strip()->selected_match_offset == 1);
    // The selection is of whole clusters, which here are escapes of single bytes and the two letters.
    CHECK(selection_is(1, 3));
    CHECK(run("key Return\nwait") && strip()->selected_match_offset == 4 && selection_is(4, 6));
    CHECK(run("key Return\nwait") && strip()->selected_match_offset == 9 && selection_is(9, 11));
    CHECK(run("key Shift+Return\nkey Shift+Return\nkey Shift+Return\nwait"));
    CHECK(strip()->selected_match_offset == (unit_count - 1) * sizeof(unit) + 9);
    // A pattern of one character of two bytes: it is found where its bytes stand, also behind a
    // byte that begins a longer sequence.
    set_field_text(string_literal("\xC3\xA9"));
    wait_until_idle();
    CHECK(strip()->has_selected_match && strip()->selected_match_offset == (unit_count - 1) * sizeof(unit) + 13);
    CHECK(run("key Return\nwait") && strip()->selected_match_offset == 13 && selection_is(13, 15));
    CHECK(message_is("the search went on from the start of the document"));

    set_field_text(string_literal("ab"));
    press_key(Key::Tab, 0);
    set_field_text(string_literal("\xC3\xA9"));
    press_key(Key::Tab, 0);
    wait_until_idle();
    uint64_t state_id = active_entry()->document.state_id;
    ReplaceTimes times = run_replace_all();
    CHECK(times.edit_count >= 1 && document_equals_replaced(big_text_string(), string_literal("\xC3\xA9")));
    undo_in_editor();
    CHECK(active_entry()->document.state_id == state_id && document_equals(big_text_string()));
    // A single replacement between two bytes that are no text.
    CHECK(run("key Command+Up\nkey Return\nkey Return\nkey Command+Return\nwait"));
    uint8_t bytes[8];
    document_read(&active_entry()->document, 3, bytes, 5);
    CHECK(memcmp(bytes, "\xC3\xC3\xA9\xA9\xE2", 5) == 0 && strip()->has_selected_match &&
          strip()->selected_match_offset == 9);
    end_with_big_text();
}

struct SearchTimes {
    double milliseconds;   // from the press to the end of the frame that shows the match
    uint32_t frame_count;
    uint64_t longest_update_nanoseconds;
    uint64_t searched_size;
};

// One key press in the pattern field, then frames as the main loop runs them, with the budget of
// a run that is not headless, until the first match is selected and drawn.
static SearchTimes run_search(Key key, String text) {
    SearchTimes times = {};
    PlatformEvent events[16];
    app.is_headless = false;
    uint64_t start = time_now_nanoseconds();
    if (text.size > 0) {
        type_text(text);
    } else {
        press_key(key, 0);
    }
    while (true) {
        times.frame_count += 1;
        times.longest_update_nanoseconds = maximum(times.longest_update_nanoseconds, app.frame_times.update_nanoseconds);
        if (strip()->search_kind == FindStripSearchKind::None) break;
        uint64_t offset = strip()->search_offset;
        uint32_t event_count = platform_wait_events(events, 16, app_wait_timeout_seconds(&app));
        app_run_frame(&app, events, event_count);
        uint64_t offset_after = strip()->search_kind == FindStripSearchKind::None ? offset : strip()->search_offset;
        times.searched_size += maximum(offset, offset_after) - minimum(offset, offset_after);
    }
    times.milliseconds = milliseconds_since(start);
    app.is_headless = true;
    wait_until_idle();
    return times;
}

static void print_search_times(const char *what, const SearchTimes *times) {
    double megabytes = (double)times->searched_size / 1048576.0;
    printf("  %s: %.0f ms in %u frames, %.2f MB a frame, %.0f MB a second, longest update %.2f ms\n", what,
           times->milliseconds, times->frame_count, megabytes / (double)maximum(times->frame_count, 1u),
           megabytes / (times->milliseconds / 1000.0), (double)times->longest_update_nanoseconds / 1.0e6);
}

// What a search costs with the budget of a frame.
static void test_search_numbers() {
    uint64_t size = scaled_size(1000000000, 40000000, 4000000);
    fill_lines(size, 100);
    memcpy(big_text.items + size - 50, "needle", 6);
    begin_with_big_text("numbers.txt");
    press_key(Key::F, MODIFIER_COMMAND);
    type_text(string_literal("needl"));
    wait_until_idle();
    CHECK(strip()->has_selected_match && selection_is(size - 50, size - 45));
    CHECK(run("key Escape\nkey Command+Up\nkey Command+F\nkey Right\nwait") && selection_is(0, 0));
    printf("  a key press in the pattern field of a document of %llu MB whose only match is at its end\n",
           (unsigned long long)(size / 1000000));
    SearchTimes times = run_search(Key::None, string_literal("e"));
    CHECK(strip()->has_selected_match && selection_is(size - 50, size - 44));
    CHECK(times.longest_update_nanoseconds < 50000000);
    print_search_times("  lines of 100 bytes", &times);
    times = run_search(Key::Return, {});
    CHECK(selection_is(size - 50, size - 44) && message_is("the search went on from the start of the document"));
    print_search_times("  next, once around", &times);
    times = run_search(Key::Backspace, {});
    CHECK(selection_is(size - 50, size - 45));
    print_search_times("  one byte less", &times);
    end_with_big_text();

    // A match at every offset that the whole word condition refuses: the slowest a document in few
    // pieces is searched.
    size = scaled_size(256ull << 20, 16ull << 20, 2ull << 20);
    array_clear(&big_text);
    memset(array_append(&big_text, size), 'a', size);
    big_text.items[size - 2] = ' ';
    begin_with_big_text("slow.txt");
    press_key(Key::F, MODIFIER_COMMAND);
    press_item(ui_id(string_literal("find whole word"), 0), PointerButton::Left);
    CHECK(strip()->options.is_whole_word && !strip()->options.is_case_sensitive);
    times = run_search(Key::None, string_literal("A"));
    CHECK(selection_is(size - 1, size) && count_text_is("1 of 1"));
    print_search_times("  a whole word in a document of one repeated letter", &times);
    CHECK(times.longest_update_nanoseconds < 50000000);
    end_with_big_text();
}

int main() {
    app_tests_begin();
    if (!find_tests_begin()) return 1;
    big_text = array_create<uint8_t>(1100000000);
    chunk = array_create<uint8_t>(CHUNK_SIZE);
    array_append(&chunk, CHUNK_SIZE);

    test_repeated_byte();
    test_ten_million_matches();
    test_sixty_thousand_matches();
    test_twenty_in_a_row();
    test_documents_without_room();
    test_search_interrupted();
    test_single_line();
    test_long_pattern();
    test_replace_all_stopped();
    test_invalid_bytes();
    test_search_numbers();

    array_destroy(&chunk);
    array_destroy(&big_text);
    test_files_end(&files);
    return test_finish("app_find_strip_limits");
}
