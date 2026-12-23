#include <cstdio>
#include <cstdlib>

#include "app/app.h"
#include "test_app_project_git_fixture.h"
#include "text/unicode.h"

// The status line in windows of 320 to 2560 points, with every combination of a message of each
// kind, with and without a path, and a caret, a selection or several selections, in a repository
// with a long branch name and counted hunks: the items give way in the one order app/status_line.h
// states, and what stands behind the path of a message is drawn whole as long as a cell of the
// path is. The expected row comes from a model of the rule that is written here a second time.

static void draw() {
    app.is_draw_needed = true;
    app_run_until_idle(&app);
}

constexpr uint32_t MODEL_TEXT_CAPACITY = 16384;
constexpr uint32_t MODEL_CLUSTER_LIMIT = 2048;

struct ModelText {
    uint8_t bytes[MODEL_TEXT_CAPACITY];
    uint32_t size;
};

static void model_append(ModelText *text, String part) {
    ASSERT(text->size + part.size <= MODEL_TEXT_CAPACITY);
    memcpy(text->bytes + text->size, part.data, part.size);
    text->size += (uint32_t)part.size;
}

static String model_string(const ModelText *text) {
    return {text->bytes, text->size};
}

// A path as the clusters it was made of: the boundaries are known without asking the code under test.
struct ModelPath {
    ModelText text;
    uint32_t boundaries[MODEL_CLUSTER_LIMIT + 1];   // offsets; boundaries[cluster_count] is the size
    uint32_t cells[MODEL_CLUSTER_LIMIT];
    uint32_t cluster_count;
};

static void model_path_add(ModelPath *path, String cluster_text, uint32_t cell_count) {
    ASSERT(path->cluster_count < MODEL_CLUSTER_LIMIT);
    path->boundaries[path->cluster_count] = path->text.size;
    path->cells[path->cluster_count] = cell_count;
    model_append(&path->text, cluster_text);
    path->cluster_count += 1;
    path->boundaries[path->cluster_count] = path->text.size;
}

static uint32_t model_path_cells(const ModelPath *path, uint32_t first_cluster, uint32_t end_cluster) {
    uint32_t cells = 0;
    for (uint32_t index = first_cluster; index < end_cluster; index += 1) cells += path->cells[index];
    return cells;
}

// The message "<prefix><path><suffix>" as a row with room for `cell_limit` cells shows it, apart
// from the cut at its end: the rule of app/status_line.h.
static void model_fit(String prefix, const ModelPath *path, String suffix, uint32_t first_cluster, bool is_cut_at_start,
                      uint32_t cell_limit, ModelText *fitted) {
    fitted->size = 0;
    String ellipsis = string_literal("\xE2\x80\xA6");
    uint32_t path_cells = model_path_cells(path, first_cluster, path->cluster_count) + (is_cut_at_start ? 1 : 0);
    uint32_t rest_cells = text_cell_count(prefix) + text_cell_count(suffix);
    uint32_t room = cell_limit > rest_cells + 1 ? cell_limit - rest_cells : 1;
    model_append(fitted, prefix);
    if (rest_cells + path_cells <= cell_limit || room >= path_cells) {
        if (is_cut_at_start) model_append(fitted, ellipsis);
        model_append(fitted, string_slice(model_string(&path->text), path->boundaries[first_cluster], path->text.size));
        model_append(fitted, suffix);
        return;
    }
    uint32_t head_limit = is_cut_at_start ? 0 : (room - 1) / 3;
    uint32_t tail_limit = room - 1 - head_limit;
    uint32_t head_end = first_cluster;
    while (head_end < path->cluster_count && model_path_cells(path, first_cluster, head_end + 1) <= head_limit)
        head_end += 1;
    uint32_t tail_start = path->cluster_count;
    while (tail_start > head_end && model_path_cells(path, tail_start - 1, path->cluster_count) <= tail_limit)
        tail_start -= 1;
    model_append(fitted,
                 string_slice(model_string(&path->text), path->boundaries[first_cluster], path->boundaries[head_end]));
    model_append(fitted, ellipsis);
    model_append(fitted, string_slice(model_string(&path->text), path->boundaries[tail_start], path->text.size));
    model_append(fitted, suffix);
}

// One cluster of a kind a file name can hold, with the cells it takes.
static void model_path_add_random_cluster(ModelPath *path, uint64_t *seed) {
    static const char *const clusters[] = {
        "a",
        "Z",
        "_",
        ".",
        "/",
        "-",
        "7",
        "\xE5\xAE\xBD",                                       // a wide ideograph
        "\xE6\x96\x87",
        "e\xCC\x81",                                         // a letter with one combining mark
        "o\xCC\x88\xCC\x84\xCC\xA3",                         // and with three
        "\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA7",   // a family joined by ZWJ
        "\xF0\x9F\x87\xA8\xF0\x9F\x87\xAD",                 // a flag of two regional indicators
        "\xE0\xB8\x81\xE0\xB8\xB4\xE0\xB9\x88",             // Thai with two marks
        "\xFF",                                              // a byte that is not UTF-8: an escape
        "\xC3",                                              // a lead byte without its continuation
        "\x01",                                              // a control code: an escape
    };
    uint32_t count = sizeof(clusters) / sizeof(clusters[0]);
    String text = string_from_c_string(clusters[random_next(seed) % count]);
    Cluster cluster = cluster_next(text.data, text.size);
    // The table above is what this test believes to be single clusters.
    CHECK(cluster.size == text.size);
    model_path_add(path, text, text_cell_count(text));
}

static void set_message(MessageKind kind, String prefix, String path, String suffix) {
    status_line_set_message(&app, MessageKind::Information, {});
    StringBuilder message = status_line_begin_message(&app, kind);
    string_builder_append(&message, prefix);
    if (path.size > 0) status_line_append_path(&message, path);
    string_builder_append(&message, suffix);
    status_line_end_message(&app, &message);
}

// status_line_fit_message against the model, for paths of every kind of cluster and every room.
static void test_path_gives_way_before_the_reason() {
    String directory = test_path(&files, "fit");
    CHECK(mkdir(test_c_string(directory), 0755) == 0);
    app_begin(640, 200, 1.0f, &directory, 1);
    static ModelPath path;
    static ModelText expected;
    uint64_t seed = 20261222;
    uint64_t shortened_count = 0;
    uint64_t ellipsis_only_count = 0;
    String ellipsis = string_literal("\xE2\x80\xA6");
    for (uint32_t round = 0; round < 400; round += 1) {
        path = {};
        // A path of one cluster, of a few, of many, and one longer than STATUS_MESSAGE_PATH_SIZE_LIMIT.
        uint32_t wanted = round % 4 == 0 ? 1 + (uint32_t)(random_next(&seed) % 3) : 1 + (uint32_t)(random_next(&seed) % 60);
        if (round % 9 == 8) wanted = 150 + (uint32_t)(random_next(&seed) % 200);
        bool is_one_kind = round % 5 == 4;
        uint64_t kind_seed = random_next(&seed);
        for (uint32_t index = 0; index < wanted; index += 1) {
            uint64_t cluster_seed = kind_seed;
            model_path_add_random_cluster(&path, is_one_kind ? &cluster_seed : &seed);
        }
        // The clusters this test put together are the clusters of the path.
        uint32_t cluster_index = 0;
        for (uint64_t offset = 0; offset < path.text.size; cluster_index += 1) {
            CHECK(cluster_index < path.cluster_count && path.boundaries[cluster_index] == offset);
            offset += cluster_next(path.text.bytes + offset, path.text.size - offset).size;
        }
        CHECK(cluster_index == path.cluster_count);
        String prefix = round % 3 == 0 ? string_literal("cannot open ") : string_literal("");
        String suffix = round % 7 == 6 ? string_literal("") : string_literal(": permission denied");
        MessageKind kind = round % 2 == 0 ? MessageKind::Error : MessageKind::Information;
        set_message(kind, prefix, model_string(&path.text), suffix);

        // What status_line_append_path keeps of a path that is too long: its end, from a cluster boundary on.
        uint32_t first_cluster = 0;
        bool is_cut_at_start = path.text.size > STATUS_MESSAGE_PATH_SIZE_LIMIT;
        while (is_cut_at_start && path.text.size - path.boundaries[first_cluster] > STATUS_MESSAGE_PATH_SIZE_LIMIT) {
            first_cluster += 1;
        }
        model_fit(prefix, &path, suffix, first_cluster, is_cut_at_start, UINT32_MAX, &expected);
        CHECK(string_equals(status_line_message(&app), model_string(&expected)));
        if (!string_equals(status_line_message(&app), model_string(&expected))) {
            printf("round %u: the message is not what was appended\n", round);
            continue;
        }
        uint32_t whole_cells = text_cell_count(model_string(&expected));
        uint32_t rest_cells = text_cell_count(prefix) + text_cell_count(suffix);
        for (uint32_t cell_limit = 0; cell_limit <= whole_cells + 2; cell_limit += 1) {
            uint8_t bytes[STATUS_MESSAGE_FITTED_SIZE_LIMIT];
            String fitted = status_line_fit_message(&app.status_line, cell_limit, bytes, sizeof(bytes));
            model_fit(prefix, &path, suffix, first_cluster, is_cut_at_start, cell_limit, &expected);
            bool is_expected = string_equals(fitted, model_string(&expected));
            CHECK(is_expected);
            if (!is_expected) {
                printf("round %u, %u cells: fitted \"%.*s\", expected \"%.*s\"\n", round, cell_limit, (int)fitted.size,
                       (const char *)fitted.data, (int)expected.size, (const char *)expected.bytes);
                break;
            }
            // Whatever the model says: the reason is whole, and it is inside the room whenever the
            // room holds it with one cell for the path.
            CHECK(string_starts_with(fitted, prefix));
            CHECK(fitted.size >= suffix.size &&
                  string_equals(string_slice(fitted, fitted.size - suffix.size, fitted.size), suffix));
            if (cell_limit > rest_cells) CHECK(text_cell_count(fitted) <= cell_limit);
            if (fitted.size != app.status_line.message_size) shortened_count += 1;
            String middle = string_slice(fitted, prefix.size, fitted.size - suffix.size);
            if (string_equals(middle, ellipsis)) ellipsis_only_count += 1;
        }
    }
    printf("fitted %llu times with a shortened path, %llu of them down to the ellipsis\n",
           (unsigned long long)shortened_count, (unsigned long long)ellipsis_only_count);
    CHECK(shortened_count > 10000);
    CHECK(ellipsis_only_count > 1000);

    // A path that begins with a combining mark, which the space in front of it takes: the parts
    // are counted apart, so the fitted message is never wider than its room.
    for (uint32_t cell_limit = 20; cell_limit < 60; cell_limit += 1) {
        set_message(MessageKind::Error, string_literal("cannot open "),
                    string_literal("\xCC\x81"
                                   "a_directory/with_a_name/that_is_long/and_a_file.txt"),
                    string_literal(": permission denied"));
        uint8_t bytes[STATUS_MESSAGE_FITTED_SIZE_LIMIT];
        String fitted = status_line_fit_message(&app.status_line, cell_limit, bytes, sizeof(bytes));
        CHECK(text_cell_count(fitted) <= maximum<uint32_t>(cell_limit, 32));
        CHECK(string_equals(string_slice(fitted, fitted.size - 19, fitted.size), string_literal(": permission denied")));
    }
    status_line_set_message(&app, MessageKind::Information, {});
    app_end();
}

// The units of the row in the order in which they give way; a unit is an item with its continuations.
struct RowUnits {
    uint32_t first_items[STATUS_ITEM_LIMIT];
    float widths[STATUS_ITEM_LIMIT];
    bool is_left_out[STATUS_ITEM_LIMIT];
    uint32_t count;
    uint32_t caret_place_unit;   // INVALID_INDEX without one
};

static bool item_starts_with(uint32_t index, const char *text) {
    const StatusItem *item = &app.status_line.items[index];
    return string_starts_with({item->text, item->text_size}, string_from_c_string(text));
}

static float unit_width(uint32_t first_item) {
    const UiMetrics *metrics = &app.ui.metrics;
    uint32_t cells = 0;
    for (uint32_t index = first_item; index < app.status_line.item_count; index += 1) {
        if (index > first_item && !app.status_line.items[index].is_continuation) break;
        cells += text_cell_count({app.status_line.items[index].text, app.status_line.items[index].text_size});
    }
    return 2.0f * metrics->padding_x + metrics->border + (float)cells * metrics->cell_width;
}

static void row_units_add(RowUnits *units, uint32_t first_item) {
    units->first_items[units->count] = first_item;
    units->widths[units->count] = unit_width(first_item);
    units->is_left_out[units->count] = app.status_line.items[first_item].is_left_out;
    units->count += 1;
}

// Reads the items of the last frame: what project_git added stands in front of "line …", the
// selections and the selected bytes behind it, and the four properties of the document last.
static RowUnits row_units() {
    RowUnits units = {};
    units.caret_place_unit = INVALID_INDEX;
    const StatusLine *line = &app.status_line;
    uint32_t caret_place_item = INVALID_INDEX;
    for (uint32_t index = 0; index < line->item_count; index += 1) {
        if (item_starts_with(index, "line ")) caret_place_item = index;
        // Every part of a unit is left out with it.
        if (line->items[index].is_continuation) CHECK(line->items[index].is_left_out == line->items[index - 1].is_left_out);
    }
    CHECK(caret_place_item != INVALID_INDEX && line->item_count >= caret_place_item + 5);
    if (caret_place_item == INVALID_INDEX || line->item_count < caret_place_item + 5) return units;
    uint32_t property_first_item = line->item_count - 4;
    CHECK(item_starts_with(property_first_item, "UTF-8") && item_starts_with(property_first_item + 1, "LF"));
    for (uint32_t index = property_first_item; index < line->item_count; index += 1) row_units_add(&units, index);
    for (uint32_t index = caret_place_item; index > 0; index -= 1) {
        if (!line->items[index - 1].is_continuation) row_units_add(&units, index - 1);
    }
    for (uint32_t index = property_first_item; index > caret_place_item + 1; index -= 1) row_units_add(&units, index - 1);
    units.caret_place_unit = units.count;
    row_units_add(&units, caret_place_item);
    return units;
}

constexpr uint32_t ROW_CELL_LIMIT = 512;

// Which cells of the status line hold a glyph in front of `end_x`, from the cell of the message's
// first cluster on.
static void drawn_cells(float end_x, bool *cells, uint32_t *last_cell_end) {
    const UiMetrics *metrics = &app.ui.metrics;
    Rectangle row = app.layout.status_line;
    float message_x = row.x + metrics->padding_x;
    *last_cell_end = 0;
    for (uint32_t index = 0; index < ROW_CELL_LIMIT; index += 1) cells[index] = false;
    for (uint64_t index = 0; index < app.draw_list.instances.count; index += 1) {
        const DrawInstance *instance = &app.draw_list.instances.items[index];
        if (instance->kind == DrawKind::Rectangle || instance->y < row.y) continue;
        float center_x = instance->x + instance->width / 2.0f;
        if (center_x >= end_x || center_x < message_x) continue;
        uint32_t cell = (uint32_t)((center_x - message_x) / metrics->cell_width);
        if (cell >= ROW_CELL_LIMIT) continue;
        cells[cell] = true;
        *last_cell_end = maximum(*last_cell_end, cell + 1);
    }
}

struct RowCase {
    MessageKind kind;
    const char *prefix;
    const char *path;
    const char *suffix;
};

static const char LONG_PATH[] =
    "/Users/someone/projects/a_project_with_a_long_name/sources/of/a/part/with/many/directories/and_a_file_name.cpp";

// One frame of one case: the order of the items and the cells of the message.
static void check_row(const RowCase *row_case, uint32_t width, const char *state_name) {
    const UiMetrics *metrics = &app.ui.metrics;
    String prefix = string_from_c_string(row_case->prefix);
    String path_text = string_from_c_string(row_case->path);
    String suffix = string_from_c_string(row_case->suffix);
    bool has_message = prefix.size + path_text.size + suffix.size > 0;
    if (has_message) {
        set_message(row_case->kind, prefix, path_text, suffix);
    } else {
        status_line_set_message(&app, MessageKind::Information, {});
    }
    draw();
    uint64_t failure_count = test_failure_count;

    RowUnits units = row_units();
    if (units.caret_place_unit == INVALID_INDEX) return;
    // One order: once a unit is shown, every unit that gives way later is shown too.
    bool is_any_shown = false;
    float shown_width = 0.0f;
    uint32_t last_left_out = INVALID_INDEX;
    for (uint32_t index = 0; index < units.count; index += 1) {
        if (is_any_shown) CHECK(!units.is_left_out[index]);
        if (!units.is_left_out[index]) {
            is_any_shown = true;
            shown_width += units.widths[index];
        } else {
            last_left_out = index;
        }
    }
    Rectangle row = app.layout.status_line;
    // The button of the key list stands at the right end with every width, and what the row has
    // for the message and the items ends in front of it.
    float button_width = 2.0f * metrics->padding_x + metrics->border + metrics->cell_width;
    float items_end_x = row.x + row.width - button_width;
    float button_x = 0.0f;
    float button_y = 0.0f;
    CHECK(item_center(ui_id(string_literal("status key list"), 0), &button_x, &button_y));
    CHECK(button_x > items_end_x && button_x < row.x + row.width && button_y > row.y && button_y < row.y + row.height);
    float message_x = row.x + metrics->padding_x;
    float row_width = items_end_x - message_x;
    // The line and column give way to a warning or an error only, or where the row cannot hold them.
    bool is_problem = has_message && row_case->kind != MessageKind::Information;
    if (units.is_left_out[units.caret_place_unit]) CHECK(is_problem || units.widths[units.caret_place_unit] > row_width);
    CHECK(shown_width <= row_width);
    // Nothing gives way without need: beside no message, the unit that gave way last would not fit.
    if (!has_message && last_left_out != INVALID_INDEX) CHECK(shown_width + units.widths[last_left_out] > row_width);
    if (!has_message && last_left_out == INVALID_INDEX) CHECK(units.count >= 8);

    // The message: the model in the room in front of the items that are shown.
    float items_x = items_end_x - shown_width;
    float message_width = items_x - metrics->padding_x - message_x;
    uint32_t cell_limit = message_width >= metrics->cell_width ? (uint32_t)(message_width / metrics->cell_width) : 0;
    static ModelPath path;
    static ModelText fitted;
    path = {};
    for (uint64_t offset = 0; offset < path_text.size; offset += 1)
        model_path_add(&path, string_slice(path_text, offset, offset + 1), 1);
    model_fit(prefix, &path, suffix, 0, false, cell_limit, &fitted);
    static bool expected_cells[ROW_CELL_LIMIT];
    static bool cells[ROW_CELL_LIMIT];
    for (uint32_t index = 0; index < ROW_CELL_LIMIT; index += 1) expected_cells[index] = false;
    uint32_t expected_cell_end = 0;
    // The model's text is ASCII and "…", one cell each; what does not fit is cut and ends in "…".
    uint32_t fitted_cells = text_cell_count(model_string(&fitted));
    bool is_end_cut = fitted_cells > cell_limit;
    uint32_t cell = 0;
    for (uint64_t offset = 0; offset < fitted.size && has_message && cell_limit > 0;) {
        Cluster cluster = cluster_next(fitted.bytes + offset, fitted.size - offset);
        bool is_last_cell = is_end_cut && cell + 1 == cell_limit;
        if (cell >= cell_limit) break;
        if (fitted.bytes[offset] != ' ' || is_last_cell) {
            expected_cells[cell] = true;
            expected_cell_end = cell + 1;
        }
        cell += 1;
        offset += cluster.size;
    }
    uint32_t cell_end = 0;
    drawn_cells(items_x, cells, &cell_end);
    CHECK(cell_end == expected_cell_end);
    bool is_as_expected = true;
    for (uint32_t index = 0; index < ROW_CELL_LIMIT; index += 1)
        is_as_expected = is_as_expected && cells[index] == expected_cells[index];
    CHECK(is_as_expected);
    // The reason is whole while a cell of the path is shown: said without the model, from the text
    // that was fitted to the cells that are there.
    if (has_message && path_text.size > 0 && cell_limit > 0) {
        uint8_t bytes[STATUS_MESSAGE_FITTED_SIZE_LIMIT];
        String shown = status_line_fit_message(&app.status_line, cell_limit, bytes, sizeof(bytes));
        String middle = string_slice(shown, prefix.size, shown.size - suffix.size);
        bool is_path_shown = !string_equals(middle, string_literal("\xE2\x80\xA6"));
        if (is_path_shown) CHECK(text_cell_count(shown) <= cell_limit);
        // An error with its path and reason takes the whole row before it loses a cell of the reason.
        uint32_t row_cells = (uint32_t)((row_width - metrics->padding_x) / metrics->cell_width);
        if (is_problem && prefix.size + suffix.size + 1 <= row_cells) CHECK(!is_end_cut);
    }
    if (test_failure_count != failure_count) {
        printf("failed: width %u, %s, kind %u, message \"%s<%s>%s\", %u cells for it, drawn to cell %u, expected %u\n",
               width, state_name, (uint32_t)row_case->kind, row_case->prefix, row_case->path, row_case->suffix, cell_limit,
               cell_end, expected_cell_end);
    }
}

static void test_rows_of_every_width() {
    String repository = repository_create("row", "");
    static char line_text[2100000];
    memset(line_text, 'x', sizeof(line_text) - 1);
    line_text[sizeof(line_text) - 2] = '\n';
    write_file(repository, "notes.txt", "one\ntwo\nthree\nfour\nfive\nsix\n");
    write_file(repository, "one_line.txt", line_text);
    commit_all(repository, "base");
    git(repository, "git checkout -q -b feature/a-branch-with-a-name-that-is-longer-than-a-narrow-row-is-wide");
    write_file(repository, "notes.txt", "one\n2\nthree\nfour\nmore\nfive\n");
    String paths[3] = {repository, path_in(repository, "notes.txt"), path_in(repository, "one_line.txt")};

    static const RowCase cases[] = {
        {MessageKind::Information, "", "", ""},
        {MessageKind::Information, "saved", "", ""},
        {MessageKind::Information, "", "sources/part/file.cpp", ": modified"},
        {MessageKind::Information, "", LONG_PATH, ": modified, unverified: it was touched but not read"},
        {MessageKind::Warning, "no match", "", ""},
        {MessageKind::Warning, "the ignore rules of ", "project", " are not applied: its git repository cannot be read"},
        {MessageKind::Warning, "", LONG_PATH, " changed on disk and has unsaved changes here"},
        {MessageKind::Error, "cannot open ", "a", ": permission denied"},
        {MessageKind::Error, "cannot open ", "ab", ": permission denied"},
        {MessageKind::Error, "cannot open ", "sources/file.cpp", ": permission denied"},
        {MessageKind::Error, "cannot open ", LONG_PATH, ": permission denied"},
        {MessageKind::Error, "cannot save ", LONG_PATH, ": the file is larger than the largest file that can be saved here"},
        {MessageKind::Error, "", LONG_PATH, ""},
    };
    const uint32_t widths[4] = {320, 640, 1280, 2560};
    uint64_t left_out_line_count = 0;
    uint64_t kept_line_count = 0;
    for (uint32_t width_index = 0; width_index < 4; width_index += 1) {
        uint32_t width = widths[width_index];
        app_begin(width, 240, 1.0f, paths, 3);
        // The tab of the file with one long line is the active one; the other tab comes first.
        const char *states[4] = {
            "key Control+Shift+Tab\nkey Command+Up\nwait\n",
            "key Command+Up\nkey Shift+Right\nkey Shift+Right\nkey Shift+Right\nwait\n",
            "key Command+Up\nkey Shift+Right\nkey Shift+Right\nkey Option+Command+Down\nkey Option+Command+Down\nwait\n",
            "key Control+Tab\nkey Command+Down\nkey Left\nwait\n",
        };
        const char *state_names[4] = {"a caret", "a selection", "three selections", "a caret far in a long line"};
        for (uint32_t state = 0; state < 4; state += 1) {
            CHECK(run(states[state]));
            draw();
            if (state == 0) CHECK(status_has_item("line 1, column 1"));
            if (state == 1) CHECK(status_has_item("3 bytes selected"));
            if (state == 2) CHECK(status_has_item("3 selections"));
            if (state == 3) CHECK(status_has_item("line 1, byte 2099999"));
            for (uint32_t index = 0; index < sizeof(cases) / sizeof(cases[0]); index += 1) {
                check_row(&cases[index], width, state_names[state]);
                RowUnits units = row_units();
                if (units.caret_place_unit == INVALID_INDEX) continue;
                if (units.is_left_out[units.caret_place_unit]) left_out_line_count += 1;
                if (!units.is_left_out[units.caret_place_unit]) kept_line_count += 1;
            }
            status_line_set_message(&app, MessageKind::Information, {});
        }
        if (width == 320) {
            RowCase shown = {MessageKind::Error, "cannot open ", LONG_PATH, ": permission denied"};
            check_row(&shown, width, state_names[3]);
            save_frame("status_line_widths_320_error");
        }
        status_line_set_message(&app, MessageKind::Information, {});
        app_end();
    }
    // Both happened: the line and column gave way to a problem, and stayed otherwise.
    CHECK(left_out_line_count > 0 && kept_line_count > 0);
    end_test("rows of every width");
}

// The same row at twice the pixels per point is the same row.
static void test_row_at_scale_two() {
    String repository = repository_create("scaled", "");
    write_file(repository, "notes.txt", "one\ntwo\n");
    commit_all(repository, "base");
    String paths[2] = {repository, path_in(repository, "notes.txt")};
    bool is_left_out[2][STATUS_ITEM_LIMIT] = {};
    uint32_t item_counts[2] = {};
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        app_begin(pass == 0 ? 400 : 800, 200, pass == 0 ? 1.0f : 2.0f, paths, 2);
        RowCase row_case = {MessageKind::Error, "cannot open ", LONG_PATH, ": permission denied"};
        check_row(&row_case, 400, pass == 0 ? "scale 1" : "scale 2");
        item_counts[pass] = app.status_line.item_count;
        for (uint32_t index = 0; index < app.status_line.item_count; index += 1) {
            is_left_out[pass][index] = app.status_line.items[index].is_left_out;
        }
        status_line_set_message(&app, MessageKind::Information, {});
        app_end();
    }
    CHECK(item_counts[0] == item_counts[1] && item_counts[0] > 0);
    for (uint32_t index = 0; index < item_counts[0]; index += 1) CHECK(is_left_out[0][index] == is_left_out[1][index]);
    end_test("row at scale two");
}

// The path that the status line shows for the row under the pointer is a path to the status
// line: where the row is narrow it gives way in its middle and keeps the name of the file, and a
// directory keeps its "/".
static void test_path_of_the_row_under_the_pointer() {
    static const char DIRECTORY[] = "a_directory_with_a_long_name/another_directory_with_a_long_name";
    static const char FILE_NAME[] = "a_file_with_a_long_name.txt";
    String repository = repository_create("hover", "");
    char file_path[256];
    snprintf(file_path, sizeof(file_path), "%s/%s", DIRECTORY, FILE_NAME);
    CHECK(mkdir(test_c_string(path_in(repository, "a_directory_with_a_long_name")), 0755) == 0);
    CHECK(mkdir(test_c_string(path_in(repository, DIRECTORY)), 0755) == 0);
    write_file(repository, file_path, "text\n");
    commit_all(repository, "base");
    String paths[2] = {repository, path_in(repository, file_path)};
    app_begin(700, 300, 1.0f, paths, 2);
    // The two directories are opened with the keys; then the pointer goes down the rows.
    CHECK(run("key Shift+Command+E\nkey Command+Up\nkey Right\nkey Down\nkey Right\nwait\n"));
    draw();
    Rectangle panel = app.layout.side_panel;
    bool has_file = false;
    bool has_directory = false;
    for (float y = panel.y + 1.5f * app.ui.metrics.row_height; y < panel.y + panel.height; y += app.ui.metrics.row_height) {
        send(PlatformEventKind::PointerMove, panel.x + panel.width / 2.0f, y, PointerButton::Left);
        draw();
        String message = status_line_message(&app);
        if (message.size == 0) continue;
        const StatusLine *line = &app.status_line;
        bool is_directory = message.data[message.size - 1] == '/';
        CHECK(line->message_path_offset == 0 && line->message_path_size == message.size - (is_directory ? 1 : 0));
        uint8_t bytes[STATUS_MESSAGE_FITTED_SIZE_LIMIT];
        String fitted = status_line_fit_message(line, 40, bytes, sizeof(bytes));
        if (string_equals(message, string_from_c_string(file_path))) {
            has_file = true;
            CHECK(text_cell_count(fitted) == 40);
            CHECK(string_starts_with(fitted, string_literal("a_directory_w")));
            CHECK(string_equals(string_slice(fitted, fitted.size - 16, fitted.size), string_literal("a_long_name.txt")) ||
                  string_equals(string_slice(fitted, fitted.size - 15, fitted.size), string_literal("a_long_name.txt")));
        } else if (is_directory && message.size == sizeof(DIRECTORY)) {
            has_directory = true;
            CHECK(string_equals(string_slice(message, 0, message.size - 1), string_literal(DIRECTORY)));
            CHECK(text_cell_count(fitted) == 40 && fitted.data[fitted.size - 1] == '/');
            CHECK(string_starts_with(fitted, string_literal("a_directory_")));
        }
    }
    CHECK(has_file && has_directory);
    app_end();
    end_test("path of the row under the pointer");
}

// The messages that name a document say its name as a path (status_line_append_path): in a narrow
// row a long name gives way, and what the message says about the document stays whole.
static void test_names_give_way() {
    char name[256];
    memset(name, 'n', 200);
    snprintf(name + 200, sizeof(name) - 200, ".txt");
    String name_text = string_from_c_string(name);
    String directory = test_path(&files, "names");
    CHECK(mkdir(test_c_string(directory), 0755) == 0);
    String path = path_in(directory, name);
    CHECK(test_file_write(path, string_literal("some text\n")));
    app_begin(640, 300, 1.0f, &path, 1);
    struct Step {
        const char *script;   // null: the file is written by another program
        const char *start;
        const char *end;
    };
    static const Step steps[] = {
        {"key Option+Command+F\nkey Option+Command+Return\nwait", "", ": there is no pattern to replace"},
        {"key Escape\nkey F7\nwait", "", " is not compared with a base: no hunks"},
        {"key Option+Command+G\nwait", "", ": removed lines are only marked in the gutter"},
        {"text x\nkey Command+S\nwait", "saved ", ""},
        {nullptr, "reloaded ", ": it changed on disk"},
    };
    for (uint32_t index = 0; index < sizeof(steps) / sizeof(steps[0]); index += 1) {
        const Step *step = &steps[index];
        if (step->script != nullptr) {
            CHECK(run(step->script));
        } else {
            CHECK(test_file_write(path, string_literal("text of another program\n")));
            app_report_change(path);
            app_run_platform_frame(0.0);
            app_run_until_idle(&app);
        }
        const StatusLine *line = &app.status_line;
        String message = status_line_message(&app);
        String start = string_from_c_string(step->start);
        String end = string_from_c_string(step->end);
        bool is_named = line->message_path_offset == start.size && line->message_path_size == name_text.size &&
                        message.size == start.size + name_text.size + end.size && string_starts_with(message, start) &&
                        string_equals(string_slice(message, start.size, start.size + name_text.size), name_text) &&
                        string_ends_with(message, end);
        CHECK(is_named);
        uint8_t bytes[STATUS_MESSAGE_FITTED_SIZE_LIMIT];
        String fitted = status_line_fit_message(line, 64, bytes, sizeof(bytes));
        CHECK(text_cell_count(fitted) == 64 && string_starts_with(fitted, start) && string_ends_with(fitted, end));
        if (!is_named) printf("step %u: the status line says: %.*s\n", index, (int)message.size, (const char *)message.data);
    }
    app_end();
    end_test("names give way");
}

int main() {
    project_git_tests_begin();
    test_names_give_way();
    test_path_of_the_row_under_the_pointer();
    test_path_gives_way_before_the_reason();
    test_rows_of_every_width();
    test_row_at_scale_two();
    project_git_tests_end();
    return test_finish("app_status_line_widths");
}
