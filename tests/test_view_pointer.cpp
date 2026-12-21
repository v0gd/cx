#include <cmath>

#include "test_view_model.h"

// The oracle of pointer presses: the rows of the layout in one list, the cluster boundaries of the
// model, and the cell of each boundary as layout_cell_at_offset gives it.
struct PointerModel {
    Array<Row> rows;
    uint64_t anchor_start_offset;
    uint64_t anchor_end_offset;
    uint8_t press_count;
};

struct ModelPointerPlace {
    uint64_t caret_offset;
    bool is_at_row_end;
    uint64_t cluster_start_offset;
};

// The row of the document a press on row `row_index` acts on.
static const Row *pointer_model_document_row(const PointerModel *pointer, uint64_t row_index) {
    const Row *rows = pointer->rows.items;
    uint64_t index = row_index;
    while (index < pointer->rows.count && rows[index].position.is_ghost) index += 1;
    if (index == pointer->rows.count) {
        index = pointer->rows.count - 1;
        while (rows[index].position.is_ghost) index -= 1;
    }
    return &rows[index];
}

static ModelPointerPlace pointer_model_place(Fixture *fixture, const PointerModel *pointer, uint64_t row_index, float cell) {
    static uint8_t buffer[SEGMENT_SIZE_LIMIT];
    Model *model = &fixture->model;
    const Row *row = pointer_model_document_row(pointer, row_index);
    String text = layout_row_text(&fixture->layout, row, buffer);
    if (std::isnan(cell)) cell = 0.0f;
    ModelPointerPlace place = {row->start_offset, false, row->start_offset};
    uint64_t index = model_boundary_index(model, row->start_offset);
    const ModelBoundary *boundaries = model->boundaries.items;
    CHECK(boundaries[index].offset == row->start_offset);
    // Asking the layout for the cell of every boundary is quadratic, which a row of thousands of
    // clusters cannot afford; there the cells are added up cluster by cluster.
    bool is_short_row = text.size <= 512;
    double end_cell = 0.0;
    while (boundaries[index].offset < row->end_offset) {
        uint64_t start_offset = boundaries[index].offset;
        uint64_t end_offset = boundaries[index + 1].offset;
        double start_cell = end_cell;
        if (is_short_row) {
            start_cell = (double)layout_cell_at_offset(&fixture->layout, text, (uint32_t)(start_offset - row->start_offset));
            end_cell = (double)layout_cell_at_offset(&fixture->layout, text, (uint32_t)(end_offset - row->start_offset));
        } else {
            uint64_t offset_in_row = start_offset - row->start_offset;
            Cluster cluster = cluster_next(text.data + offset_in_row, text.size - offset_in_row);
            CHECK(cluster.size == end_offset - start_offset);
            end_cell += (double)layout_cluster_cell_count(&fixture->layout, cluster, (uint32_t)start_cell);
        }
        if ((double)cell >= start_cell) place.cluster_start_offset = start_offset;
        if ((double)cell >= (start_cell + end_cell) / 2.0) place.caret_offset = end_offset;
        index += 1;
    }
    CHECK(boundaries[index].offset == row->end_offset);
    place.is_at_row_end = place.caret_offset == row->end_offset && !row->is_line_end;
    return place;
}

static void pointer_model_range(Fixture *fixture, const ModelPointerPlace *place, uint8_t press_count,
                                uint64_t *start_offset, uint64_t *end_offset) {
    Model *model = &fixture->model;
    *start_offset = place->caret_offset;
    *end_offset = place->caret_offset;
    if (press_count == 2) model_word_range(model, place->cluster_start_offset, start_offset, end_offset);
    if (press_count == 3) {
        *start_offset = model_line_start_offset(model, place->caret_offset);
        *end_offset = model_line_end_offset(model, place->caret_offset);
    }
}

// The main selection becomes the one that reaches from the anchor of the press to the range the
// pointer selects; selections it overlaps or touches go away.
static bool pointer_model_select(Fixture *fixture, const PointerModel *pointer, const ModelPointerPlace *place,
                                 uint64_t start_offset, uint64_t end_offset, bool should_add) {
    Model *model = &fixture->model;
    Selection selection = {};
    if (start_offset < pointer->anchor_start_offset) {
        selection.anchor_offset = pointer->anchor_end_offset > end_offset ? pointer->anchor_end_offset : end_offset;
        selection.caret_offset = start_offset;
    } else {
        selection.anchor_offset = pointer->anchor_start_offset;
        selection.caret_offset = pointer->anchor_end_offset > end_offset ? pointer->anchor_end_offset : end_offset;
    }
    selection.is_caret_at_row_end = place->is_at_row_end && selection.caret_offset == place->caret_offset;
    uint64_t selection_start = model_selection_start(&selection);
    uint64_t selection_end = model_selection_end(&selection);

    array_clear(&fixture->saved_selections);
    uint64_t insert_index = 0;
    for (uint64_t index = 0; index < model->selections.count; index += 1) {
        const Selection *other = &model->selections.items[index];
        if (!should_add && index == model->main_selection_index) continue;
        if (model_selection_start(other) <= selection_end && model_selection_end(other) >= selection_start) continue;
        *array_append(&fixture->saved_selections) = *other;
        if (model_selection_start(other) < selection_start) insert_index = fixture->saved_selections.count;
    }
    if (fixture->saved_selections.count == VIEW_SELECTION_LIMIT) return false;
    array_clear(&model->selections);
    for (uint64_t index = 0; index <= fixture->saved_selections.count; index += 1) {
        if (index == insert_index) *array_append(&model->selections) = selection;
        if (index < fixture->saved_selections.count)
            *array_append(&model->selections) = fixture->saved_selections.items[index];
    }
    model->main_selection_index = (uint32_t)insert_index;
    return true;
}

static void pointer_model_press(Fixture *fixture, PointerModel *pointer, uint64_t row_index, float cell, uint8_t press_count,
                                bool should_extend_selection, bool should_add_selection) {
    Model *model = &fixture->model;
    model_build_boundaries(model);
    if (press_count < 1) press_count = 1;
    if (press_count > 3) press_count = 3;
    ModelPointerPlace place = pointer_model_place(fixture, pointer, row_index, cell);
    uint64_t start_offset = 0;
    uint64_t end_offset = 0;
    pointer_model_range(fixture, &place, press_count, &start_offset, &end_offset);
    PointerModel pressed = *pointer;
    pressed.anchor_start_offset = start_offset;
    pressed.anchor_end_offset = end_offset;
    if (should_extend_selection) {
        pressed.anchor_start_offset = model->selections.items[model->main_selection_index].anchor_offset;
        pressed.anchor_end_offset = pressed.anchor_start_offset;
    }
    pressed.press_count = press_count;
    if (!should_extend_selection && !should_add_selection) {
        array_clear(&model->selections);
        model->main_selection_index = 0;
    }
    if (pointer_model_select(fixture, &pressed, &place, start_offset, end_offset, !should_extend_selection)) {
        *pointer = pressed;
        model->last_edit_kind = ViewEditKind::None;
        model_drop_preferred_cells(model);
    } else {
        pointer->press_count = 0;
    }
}

static void pointer_model_move(Fixture *fixture, PointerModel *pointer, uint64_t row_index, float cell) {
    Model *model = &fixture->model;
    if (pointer->press_count == 0) return;
    model_build_boundaries(model);
    model->last_edit_kind = ViewEditKind::None;
    model_drop_preferred_cells(model);
    ModelPointerPlace place = pointer_model_place(fixture, pointer, row_index, cell);
    uint64_t start_offset = 0;
    uint64_t end_offset = 0;
    pointer_model_range(fixture, &place, pointer->press_count, &start_offset, &end_offset);
    pointer_model_select(fixture, pointer, &place, start_offset, end_offset, false);
}

// The anchor of the press moves with the text like every other offset of the view.
static void pointer_model_follow(Fixture *fixture, PointerModel *pointer, uint64_t change_sequence) {
    Model *model = &fixture->model;
    const DocumentChange *changes = nullptr;
    uint64_t change_count = 0;
    ASSERT(document_changes_since(&fixture->document, change_sequence, &changes, &change_count));
    for (uint64_t index = 0; index < change_count; index += 1) {
        pointer->anchor_start_offset = model_offset_after_change(&changes[index], pointer->anchor_start_offset);
        pointer->anchor_end_offset = model_offset_after_change(&changes[index], pointer->anchor_end_offset);
    }
    model_build_boundaries(model);
    pointer->anchor_start_offset = model_boundary_at_or_before(model, pointer->anchor_start_offset);
    pointer->anchor_end_offset = model_boundary_at_or_before(model, pointer->anchor_end_offset);
    if (pointer->anchor_end_offset < pointer->anchor_start_offset) pointer->anchor_end_offset = pointer->anchor_start_offset;
    model_list_rows(&pointer->rows, &fixture->layout);
}

static bool pointer_check(Fixture *fixture, const PointerModel *pointer) {
    uint64_t failure_count_before = test_failure_count;
    const View *view = &fixture->view;
    CHECK(view->pointer_press_count == pointer->press_count);
    if (pointer->press_count != 0) {
        CHECK(view->pointer_anchor_start_offset == pointer->anchor_start_offset);
        CHECK(view->pointer_anchor_end_offset == pointer->anchor_end_offset);
    }
    if (test_failure_count != failure_count_before) {
        printf("  seed %llu round %llu: %s %u (%llu)\n", (unsigned long long)fixture->seed,
               (unsigned long long)fixture->round, fixture->action != nullptr ? fixture->action : "",
               fixture->action_command, (unsigned long long)fixture->action_argument);
        printf("  pointer anchor: view [%llu,%llu] count %u, model [%llu,%llu] count %u\n",
               (unsigned long long)view->pointer_anchor_start_offset, (unsigned long long)view->pointer_anchor_end_offset,
               (uint32_t)view->pointer_press_count, (unsigned long long)pointer->anchor_start_offset,
               (unsigned long long)pointer->anchor_end_offset, (uint32_t)pointer->press_count);
    }
    return fixture_check(fixture) && test_failure_count == failure_count_before;
}

static float random_cell(uint64_t *random_state) {
    uint64_t choice = random_below(random_state, 40);
    if (choice == 0) return NAN;
    if (choice == 1) return -INFINITY;
    if (choice == 2) return INFINITY;
    if (choice == 3) return -2.5f;
    if (choice == 4) return 1e9f;
    if (choice == 5) return (float)random_below(random_state, 4 * 9000) / 4.0f;
    if (choice < 10) return 0.0f;
    return (float)random_below(random_state, 4 * 50) / 4.0f;
}

// A row to press on: mostly one that exists, sometimes a position that the layout has to clamp.
static uint64_t random_row(Fixture *fixture, const PointerModel *pointer, uint64_t *random_state, RowPosition *position) {
    static RowIterator iterator;
    uint64_t row_index = random_below(random_state, pointer->rows.count);
    *position = pointer->rows.items[row_index].position;
    if (random_below(random_state, 10) != 0) return row_index;
    position->line = random_below(random_state, document_line_count(&fixture->document) + 3);
    position->segment = (uint32_t)random_below(random_state, 4);
    position->row = (uint32_t)random_below(random_state, 30);
    position->is_ghost = random_below(random_state, 2) == 0;
    row_iterator_set(&iterator, &fixture->layout, *position);
    return model_row_index(&pointer->rows, iterator.row.position);
}

static void test_random_pointer(Fixture *fixture, PointerModel *pointer) {
    static const ViewCommand commands[] = {
        ViewCommand::DeleteLeft,     ViewCommand::DeleteRight,
        ViewCommand::DeleteWordLeft, ViewCommand::InsertLineTerminator,
        ViewCommand::Indent,         ViewCommand::ToggleLineComment,
        ViewCommand::MoveLinesDown,  ViewCommand::DuplicateLines,
        ViewCommand::MoveLeft,       ViewCommand::MoveDown,
        ViewCommand::SelectWord,     ViewCommand::MoveRowEnd,
    };
    uint64_t seed_count = scaled_count(2000);
    for (uint64_t seed = 1; seed <= seed_count; seed += 1) {
        uint64_t random_state = seed * 86028121;
        fixture->seed = seed;
        if (!test_seed_is_selected(seed)) continue;
        fixture_open_random(fixture, &random_state);
        *pointer = {pointer->rows, 0, 0, 0};
        model_list_rows(&pointer->rows, &fixture->layout);
        for (uint64_t round = 0; round < 150; round += 1) {
            fixture->round = round;
            uint64_t change_sequence = fixture->document.change_sequence;
            uint64_t choice = random_below(&random_state, 100);
            RowPosition position = {};
            if (choice < 35) {
                uint64_t row_index = random_row(fixture, pointer, &random_state, &position);
                float cell = random_cell(&random_state);
                uint8_t press_count = (uint8_t)random_below(&random_state, 5);
                if (random_below(&random_state, 30) == 0) press_count = 255;
                bool should_extend_selection = random_below(&random_state, 4) == 0;
                bool should_add_selection = random_below(&random_state, 3) == 0;
                fixture->action = "press";
                fixture->action_command = press_count;
                fixture->action_argument = row_index;
                pointer_model_press(fixture, pointer, row_index, cell, press_count, should_extend_selection,
                                    should_add_selection);
                view_press_pointer(&fixture->view, &fixture->document, &fixture->layout, position, cell, press_count,
                                   should_extend_selection, should_add_selection);
            } else if (choice < 75) {
                uint64_t row_index = random_row(fixture, pointer, &random_state, &position);
                float cell = random_cell(&random_state);
                fixture->action = "pointer move";
                fixture->action_command = pointer->press_count;
                fixture->action_argument = row_index;
                pointer_model_move(fixture, pointer, row_index, cell);
                view_move_pointer(&fixture->view, &fixture->document, &fixture->layout, position, cell);
            } else if (choice < 85) {
                fixture_insert_random_text(fixture, &random_state);
            } else if (choice < 93) {
                fixture_execute(fixture, commands[random_below(&random_state, 12)], random_below(&random_state, 3) == 0, 5);
            } else {
                fixture_execute(fixture, random_below(&random_state, 3) == 0 ? ViewCommand::Redo : ViewCommand::Undo, false,
                                0);
            }
            pointer_model_follow(fixture, pointer, change_sequence);
            if (!pointer_check(fixture, pointer)) return;
        }
    }
}

static bool pointer_press(Fixture *fixture, PointerModel *pointer, uint64_t row_index, float cell, uint8_t press_count,
                          bool should_extend_selection, bool should_add_selection) {
    fixture->action = should_extend_selection ? "extending press" : (should_add_selection ? "adding press" : "press");
    fixture->action_command = press_count;
    fixture->action_argument = row_index;
    pointer_model_press(fixture, pointer, row_index, cell, press_count, should_extend_selection, should_add_selection);
    view_press_pointer(&fixture->view, &fixture->document, &fixture->layout, pointer->rows.items[row_index].position, cell,
                       press_count, should_extend_selection, should_add_selection);
    return pointer_check(fixture, pointer);
}

static bool pointer_move(Fixture *fixture, PointerModel *pointer, uint64_t row_index, float cell) {
    fixture->action = "pointer move";
    fixture->action_command = pointer->press_count;
    fixture->action_argument = row_index;
    pointer_model_move(fixture, pointer, row_index, cell);
    view_move_pointer(&fixture->view, &fixture->document, &fixture->layout, pointer->rows.items[row_index].position, cell);
    return pointer_check(fixture, pointer);
}

// Presses with every press count on every row, at every half cell from in front of the row to
// behind its end: ghost rows, rows that end in a wide cluster, empty rows, an empty document.
static void test_pointer_press_counts(Fixture *fixture, PointerModel *pointer) {
    static const char *const texts[] = {
        "",
        "\n",
        ("ab\tcd  \xE6\xBC\xA2\xE5\xAD\x97\xE6\xBC\xA2 \xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA9 e\xCC\x81x\r\n\n"
         "(word) x.y  \n\xFF\xFE end\n\t\tindented words here and \xE6\xBC\xA2\xE5\xAD\x97\xE6\xBC\xA2\xE5\xAD\x97 to "
         "wrap\nlast"),
    };
    static const uint8_t press_counts[] = {0, 1, 2, 3, 4, 255};
    static uint8_t buffer[SEGMENT_SIZE_LIMIT];
    bool has_ghost_rows_first = false;
    bool has_ghost_rows_last = false;
    bool has_ghost_rows_between = false;
    for (uint64_t configuration = 0; configuration < 3 * 2 * 5; configuration += 1) {
        // Seeds whose hunks put ghost rows above the first line, between lines and behind the last one.
        static const uint64_t base_seeds[5] = {0, 2, 13, 25, 29};
        uint64_t base_seed = base_seeds[configuration % 5];
        uint64_t random_state = base_seed * 7919;
        fixture->seed = configuration;
        fixture_open(fixture, string_from_c_string(texts[configuration / 10]));
        fixture->layout.wrap_cell_count = configuration / 5 % 2 == 0 ? 0 : 16;
        if (base_seed != 0) {
            fixture_create_random_base(fixture, &random_state);
            fixture->layout.should_show_ghost_rows = true;
        }
        *pointer = {pointer->rows, 0, 0, 0};
        model_list_rows(&pointer->rows, &fixture->layout);
        uint64_t row_count = pointer->rows.count;
        const Row *rows = pointer->rows.items;
        has_ghost_rows_first |= rows[0].position.is_ghost;
        has_ghost_rows_last |= rows[row_count - 1].position.is_ghost;
        for (uint64_t row_index = 1; row_index + 1 < row_count; row_index += 1) {
            has_ghost_rows_between |= rows[row_index].position.is_ghost && !rows[row_index - 1].position.is_ghost;
        }
        for (uint64_t row_index = 0; row_index < row_count; row_index += 1) {
            fixture->round = row_index;
            const Row *row = pointer_model_document_row(pointer, row_index);
            String text = layout_row_text(&fixture->layout, row, buffer);
            uint32_t cell_count = layout_cell_at_offset(&fixture->layout, text, (uint32_t)text.size);
            uint64_t other_row_index = (row_index * 7 + 3) % row_count;
            for (float cell = -1.0f; cell <= (float)cell_count + 2.5f; cell += 0.5f) {
                for (uint8_t press_count : press_counts) {
                    if (!pointer_press(fixture, pointer, row_index, cell, press_count, false, false)) return;
                    // The other counts are one of these three, which the press has shown.
                    if (press_count < 1 || press_count > 3) continue;
                    if (!pointer_move(fixture, pointer, other_row_index, 3.5f)) return;
                    if (!pointer_move(fixture, pointer, row_index, cell)) return;
                }
            }
            // Selections are added and extended on top of what the last plain press left.
            for (uint8_t press_count = 1; press_count <= 3; press_count += 1) {
                if (!pointer_press(fixture, pointer, other_row_index, 2.5f, press_count, false, true)) return;
                if (!pointer_move(fixture, pointer, (other_row_index + 1) % row_count, 1000.0f)) return;
                if (!pointer_press(fixture, pointer, row_index, 0.0f, press_count, true, false)) return;
                if (!pointer_move(fixture, pointer, (row_index + 2) % row_count, 6.0f)) return;
                if (!pointer_press(fixture, pointer, row_index, 1000.0f, press_count, true, true)) return;
            }
        }
    }
    CHECK(has_ghost_rows_first);
    CHECK(has_ghost_rows_last);
    CHECK(has_ghost_rows_between);
}

// With VIEW_SELECTION_LIMIT selections a press that would add one is ignored, and the pointer
// moves that follow it are too.
static void test_pointer_at_selection_limit(Fixture *fixture, PointerModel *pointer) {
    array_clear(&fixture->text);
    for (uint64_t line = 0; line < VIEW_SELECTION_LIMIT + 2; line += 1) text_append(&fixture->text, "ab cd\n");
    fixture_open(fixture, {fixture->text.items, fixture->text.count});
    *pointer = {pointer->rows, 0, 0, 0};
    model_list_rows(&pointer->rows, &fixture->layout);
    model_build_boundaries(&fixture->model);
    for (uint64_t line = 0; line < VIEW_SELECTION_LIMIT; line += 1) {
        if (line == 0) {
            model_select_range(&fixture->model, 1, 1);
            view_select_range(&fixture->view, &fixture->document, 1, 1);
        } else {
            CHECK(model_add_selection(&fixture->model, line * 6 + 1, line * 6 + 1) == ViewResult::Ok);
            CHECK(view_add_selection(&fixture->view, &fixture->document, line * 6 + 1, line * 6 + 1) == ViewResult::Ok);
        }
    }
    CHECK(fixture->view.selections.count == VIEW_SELECTION_LIMIT);
    // A press where a caret stands replaces that caret.
    if (!pointer_press(fixture, pointer, 5, 1.0f, 1, false, true)) return;
    CHECK(fixture->view.selections.count == VIEW_SELECTION_LIMIT && fixture->view.pointer_press_count == 1);

    // The line behind the last caret has none: nothing gives way to a selection there.
    view_snapshot_take(&fixture->snapshot, &fixture->view, &fixture->document);
    if (!pointer_press(fixture, pointer, VIEW_SELECTION_LIMIT, 4.0f, 2, false, true)) return;
    CHECK(fixture->view.pointer_press_count == 0);
    fixture->snapshot.view.pointer_press_count = 0;
    view_snapshot_check(&fixture->snapshot, &fixture->view, &fixture->document);
    if (!pointer_move(fixture, pointer, 3, 1.0f)) return;
    view_snapshot_check(&fixture->snapshot, &fixture->view, &fixture->document);

    // A word that is pressed takes the place of the caret in it, and an extending press adds nothing.
    if (!pointer_press(fixture, pointer, 7, 1.0f, 2, false, true)) return;
    CHECK(fixture->view.selections.count == VIEW_SELECTION_LIMIT && fixture->view.pointer_press_count == 2);
    if (!pointer_move(fixture, pointer, 9, 2.0f)) return;
    CHECK(fixture->view.selections.count == VIEW_SELECTION_LIMIT - 2);
    if (!pointer_press(fixture, pointer, VIEW_SELECTION_LIMIT + 1, 2.0f, 1, true, false)) return;
    CHECK(fixture->view.selections.count == 8);
    if (!pointer_press(fixture, pointer, 2, 2.0f, 3, false, false)) return;
    CHECK(fixture->view.selections.count == 1);
}

int main() {
    static Fixture fixture;
    static PointerModel pointer;
    fixture_create(&fixture);
    pointer.rows = array_create<Row>(1ull << 20);
    test_random_pointer(&fixture, &pointer);
    test_pointer_press_counts(&fixture, &pointer);
    test_pointer_at_selection_limit(&fixture, &pointer);
    array_destroy(&pointer.rows);
    fixture_destroy(&fixture);
    return test_finish("view_pointer");
}
