#include "app_test_helpers.h"

// Where the caret is said to be. The status line says it ("line 12, column 5", "line 1, byte
// 9001"), go to line takes it ("12:5") and quick open takes it (":12:5"): the three mean one
// place. The test walks the caret over every cluster of a file with wide clusters, tab
// characters, a line that starts with a combining mark, joined pictographs, bytes that are no
// text, a carriage return in front of a newline and a line longer than a segment, counts the
// clusters on its own, and types what the status line says into both fields.

static const View *shown_view() {
    return &app.tabs[app_active_tab(&app)].view;
}

static bool caret_is_at(uint64_t offset) {
    const View *view = shown_view();
    return view->selections.count == 1 && view->selections.items[0].caret_offset == offset &&
           view->selections.items[0].anchor_offset == offset;
}

static void send_key(Key key, uint8_t modifiers) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::KeyPress;
    event.key = key;
    event.modifiers = modifiers;
    CHECK(app_event_capacity(&app) > 0);
    app_run_frame(&app, &event, 1);
}

static void send_text(String text) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::TextInput;
    event.text = text;
    CHECK(app_event_capacity(&app) > 0);
    app_run_frame(&app, &event, 1);
}

struct Place {
    uint64_t line;
    uint64_t number;    // the column, or the byte when is_byte
    bool is_byte;
};

// What the status line says about the main caret.
static bool status_place(Place *place) {
    for (uint32_t index = 0; index < app.status_line.item_count; index += 1) {
        const StatusItem *item = &app.status_line.items[index];
        char text[STATUS_ITEM_SIZE_LIMIT + 1] = {};
        memcpy(text, item->text, item->text_size);
        unsigned long long line = 0;
        unsigned long long number = 0;
        if (sscanf(text, "line %llu, column %llu", &line, &number) == 2) {
            *place = {line, number, false};
            return true;
        }
        if (sscanf(text, "line %llu, byte %llu", &line, &number) == 2) {
            *place = {line, number, true};
            return true;
        }
    }
    return false;
}

static String place_text(const char *prefix, uint64_t line, uint64_t number, char *buffer, uint32_t buffer_capacity) {
    snprintf(buffer, buffer_capacity, "%s%llu:%llu", prefix, (unsigned long long)line, (unsigned long long)number);
    return string_from_c_string(buffer);
}

static void go_to_line(uint64_t line, uint64_t number) {
    char text[64];
    send_key(Key::G, MODIFIER_CONTROL);
    CHECK(app.find_strip.is_line_popup_open && app.focus == Focus::FindStrip);
    send_text(place_text("", line, number, text, sizeof(text)));
    send_key(Key::Return, 0);
    app_run_until_idle(&app);
    CHECK(!app.find_strip.is_line_popup_open && app.focus == Focus::EditorArea);
}

static void quick_open_at(uint64_t line, uint64_t number) {
    char text[64];
    send_key(Key::P, MODIFIER_COMMAND);
    app_run_until_idle(&app);
    CHECK(app.quick_open.is_open && app.focus == Focus::QuickOpen);
    send_text(place_text(":", line, number, text, sizeof(text)));
    app_run_until_idle(&app);
    send_key(Key::Return, 0);
    app_run_until_idle(&app);
    CHECK(!app.quick_open.is_open && app.focus == Focus::EditorArea);
}

static void put_caret(uint64_t offset) {
    uint32_t tab_index = app_active_tab(&app);
    view_select_range(&app.tabs[tab_index].view, &app.documents[app.tabs[tab_index].document_index].document, offset,
                      offset);
    app.is_draw_needed = true;
    app_run_frame(&app, nullptr, 0);
}

constexpr uint64_t LONG_CLUSTER_COUNT = 4000;

static String place_file_bytes(Arena *arena) {
    StringBuilder text = string_builder_create(1 << 16, arena);
    string_builder_append(&text, string_literal("plain line\n"));
    string_builder_append(&text, string_literal("\xE4\xB8\xAD\xE6\x96\x87 wide \xEF\xBC\xA1\xEF\xBC\xA2 end\n"));
    string_builder_append(&text, string_literal("\ta\t\tb\tend\n"));
    string_builder_append(&text, string_literal("\xCC\x81starts with a mark, e\xCC\x81\xCC\x88 too\n"));
    string_builder_append(&text,
                          string_literal("\xF0\x9F\x87\xA9\xF0\x9F\x87\xAA \xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x92\xBB "
                                         "1\xEF\xB8\x8F\xE2\x83\xA3 \xF0\x9F\x91\x8D\xF0\x9F\x8F\xBD\n"));
    string_builder_append(&text, String{(const uint8_t *)"a\xFF\x01\x00"
                                                         "b\xC0\x80 \xED\xA0\x80\n",
                                        12});
    string_builder_append(&text, string_literal("a carriage return in front of the newline\r\n"));
    string_builder_append(&text, string_literal("\n"));
    for (uint64_t index = 0; index < LONG_CLUSTER_COUNT; index += 1) {
        string_builder_append(&text, string_literal("\xE4\xB8\xAD"));
    }
    string_builder_append(&text, string_literal("tail\n"));
    string_builder_append(&text, string_literal("last"));
    return string_builder_string(&text);
}

static String root;
static String bytes;

static void begin() {
    root = join(files.directory, "place");
    mkdir(test_c_string(root), 0755);
    bytes = place_file_bytes(&files.arena);
    CHECK(test_file_write(join(root, "place.txt"), bytes));
    String path = join(root, "place.txt");
    String paths[2] = {root, path};
    app_begin(1200, 800, 1.0f, paths, 2);
    CHECK(active_file_is("place.txt") && app.focus == Focus::EditorArea);
}

// Every place the caret can stand at: the status line names it as this test counts it, and both
// fields lead back to it.
static void test_every_place() {
    begin();
    uint64_t line = 1;
    uint64_t line_start = 0;
    uint64_t cluster_count = 0;
    uint64_t offset = 0;
    uint64_t place_count = 0;
    uint64_t byte_place_count = 0;
    put_caret(0);
    while (true) {
        CHECK(caret_is_at(offset));
        Place place = {};
        CHECK(status_place(&place));
        uint64_t size_in_line = offset - line_start;
        bool is_byte = size_in_line > SEGMENT_SIZE_LIMIT;
        CHECK(place.line == line && place.is_byte == is_byte);
        CHECK(place.number == (is_byte ? size_in_line + 1 : cluster_count + 1));
        // All places of the short lines; of the long line every 97th and the ones around the end
        // of its first segment.
        bool is_near_segment_end = size_in_line + 16 > SEGMENT_SIZE_LIMIT && size_in_line < SEGMENT_SIZE_LIMIT + 16;
        if (size_in_line < 100 || cluster_count % 97 == 0 || is_near_segment_end) {
            put_caret(bytes.size);
            go_to_line(place.line, place.number);
            bool is_there = caret_is_at(offset);
            put_caret(bytes.size);
            quick_open_at(place.line, place.number);
            bool is_there_too = caret_is_at(offset);
            CHECK(is_there && is_there_too);
            if (!is_there || !is_there_too) {
                printf("  line %llu, %s %llu is not the place %llu for %s\n", (unsigned long long)place.line,
                       place.is_byte ? "byte" : "column", (unsigned long long)place.number, (unsigned long long)offset,
                       is_there ? "quick open" : (is_there_too ? "go to line" : "go to line and quick open"));
            }
            put_caret(offset);
            place_count += 1;
            byte_place_count += is_byte;
        }
        if (offset == bytes.size) break;
        // The next place, as this test finds it: behind the cluster, or behind the line terminator.
        uint64_t content_end = offset;
        while (content_end < bytes.size && bytes.data[content_end] != '\n') content_end += 1;
        if (content_end > offset && bytes.data[content_end - 1] == '\r' && content_end < bytes.size) content_end -= 1;
        if (offset < content_end) {
            offset += cluster_next(bytes.data + offset, content_end - offset).size;
            cluster_count += 1;
        } else {
            offset = content_end + (bytes.data[content_end] == '\r' ? 2 : 1);
            line += 1;
            line_start = offset;
            cluster_count = 0;
        }
        send_key(Key::Right, 0);
    }
    CHECK(line == 10 && place_count > 150 && byte_place_count > 10);
    printf("  %llu places tried through go to line and quick open, %llu of them named by a byte\n",
           (unsigned long long)place_count, (unsigned long long)byte_place_count);
    app_end();
}

static uint64_t line_start_offset(uint64_t line) {
    uint64_t offset = 0;
    for (uint64_t index = 1; index < line && offset < bytes.size; index += 1) {
        while (offset < bytes.size && bytes.data[offset] != '\n') offset += 1;
        offset += offset < bytes.size ? 1 : 0;
    }
    return offset;
}

// Columns counted by hand, and numbers that name no place: both fields take them alike.
static void test_named_places() {
    begin();
    struct Expected {
        uint64_t line;
        uint64_t number;
        uint64_t expected_line;
        uint64_t offset_in_line;
        const char *item;
    };
    uint64_t long_size = LONG_CLUSTER_COUNT * 3 + 4;
    const Expected places[] = {
        // Two wide clusters and a space are three columns, not five cells.
        {2, 4, 2, 7, "line 2, column 4"},
        // A tab character is one column.
        {3, 3, 3, 2, "line 3, column 3"},
        {3, 5, 3, 4, "line 3, column 5"},
        // A combining mark at the start of a line is a cluster of its own.
        {4, 2, 4, 2, "line 4, column 2"},
        {4, 24, 4, 28, "line 4, column 24"},
        // A flag, a joined pictograph, a keycap and a pictograph with a modifier are one column each.
        {5, 2, 5, 8, "line 5, column 2"},
        {5, 4, 5, 20, "line 5, column 4"},
        {5, 6, 5, 28, "line 5, column 6"},
        {5, 8, 5, 37, "line 5, column 8"},
        // A byte that is no text is one column.
        {6, 5, 6, 4, "line 6, column 5"},
        // Behind the end of a line is the end of the line, in front of its line terminator.
        {1, 99, 1, 10, "line 1, column 11"},
        {7, 99, 7, 41, "line 7, column 42"},
        {8, 5, 8, 0, "line 8, column 1"},
        // Behind the last line is the last line.
        {99, 1, 10, 0, "line 10, column 1"},
        {99, 99, 10, 4, "line 10, column 5"},
        {18446744073709551615ull, 18446744073709551615ull, 10, 4, "line 10, column 5"},
        // In a line longer than a segment: a column within the first segment, the last column the
        // status line shows, and bytes behind it, of which one inside a cluster is the start of
        // that cluster.
        {9, 1000, 9, 2997, "line 9, column 1000"},
        {9, 2731, 9, 8190, "line 9, column 2731"},
        {9, 8194, 9, 8193, "line 9, byte 8194"},
        {9, 9001, 9, 9000, "line 9, byte 9001"},
        {9, 9002, 9, 9000, "line 9, byte 9001"},
        {9, 9003, 9, 9000, "line 9, byte 9001"},
        {9, 9004, 9, 9003, "line 9, byte 9004"},
        {9, 12001, 9, 12000, "line 9, byte 12001"},
        {9, 12005, 9, 12004, "line 9, byte 12005"},
        {9, 99999, 9, long_size, "line 9, byte 12005"},
        {9, 18446744073709551615ull, 9, long_size, "line 9, byte 12005"},
    };
    for (uint32_t index = 0; index < sizeof(places) / sizeof(places[0]); index += 1) {
        const Expected *place = &places[index];
        uint64_t offset = line_start_offset(place->expected_line) + place->offset_in_line;
        put_caret(0);
        go_to_line(place->line, place->number);
        bool is_there = caret_is_at(offset) && status_has_item(place->item);
        CHECK(is_there);
        put_caret(0);
        quick_open_at(place->line, place->number);
        bool is_there_too = caret_is_at(offset) && status_has_item(place->item);
        CHECK(is_there_too);
        if (!is_there || !is_there_too) {
            printf("  %llu:%llu is not \"%s\" for %s\n", (unsigned long long)place->line, (unsigned long long)place->number,
                   place->item, is_there ? "quick open" : (is_there_too ? "go to line" : "go to line and quick open"));
        }
    }
    app_end();
}

int32_t main() {
    app_tests_begin();
    test_every_place();
    test_named_places();
    test_files_end(&files);
    return test_finish("app caret place");
}
