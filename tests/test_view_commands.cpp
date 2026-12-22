#include "test_view_model.h"

static void test_random_movement(Fixture *fixture) {
    uint64_t seed_count = scaled_count(2000);
    for (uint64_t seed = 1; seed <= seed_count; seed += 1) {
        uint64_t random_state = seed * 7919;
        fixture->seed = seed;
        if (!test_seed_is_selected(seed)) continue;
        fixture_open_random(fixture, &random_state);
        for (uint64_t round = 0; round < 150; round += 1) {
            fixture->round = round;
            uint64_t choice = random_below(&random_state, 100);
            if (choice < 12) {
                fixture_add_random_selection(fixture, &random_state);
            } else {
                ViewCommand command = (ViewCommand)random_below(&random_state, (uint64_t)ViewCommand::MoveDocumentEnd + 1);
                // The far jumps would undo what the other commands built up, so they are rarer.
                if ((command == ViewCommand::MoveDocumentStart || command == ViewCommand::MoveDocumentEnd) &&
                    random_below(&random_state, 4) != 0) {
                    command = ViewCommand::MoveDown;
                }
                bool should_extend_selection = random_below(&random_state, 3) == 0;
                uint32_t page_row_count = (uint32_t)random_below(&random_state, 6);
                fixture_execute(fixture, command, should_extend_selection, page_row_count);
            }
            if (!fixture_check(fixture)) return;
        }
    }
}

static void test_random_edits(Fixture *fixture) {
    uint64_t seed_count = scaled_count(2000);
    for (uint64_t seed = 1; seed <= seed_count; seed += 1) {
        uint64_t random_state = seed * 104729;
        fixture->seed = seed;
        if (!test_seed_is_selected(seed)) continue;
        fixture_open_random(fixture, &random_state);
        for (uint64_t round = 0; round < 150; round += 1) {
            fixture->round = round;
            uint64_t choice = random_below(&random_state, 100);
            if (choice < 10) {
                fixture_add_random_selection(fixture, &random_state);
            } else if (choice < 33) {
                fixture_insert_random_text(fixture, &random_state);
            } else if (choice < 38) {
                fixture_paste_random_text(fixture, &random_state);
            } else if (choice < 40) {
                fixture_check_copy(fixture);
            } else if (choice < 55) {
                ViewCommand command = (ViewCommand)random_below(&random_state, (uint64_t)ViewCommand::MoveDocumentEnd + 1);
                if (command >= ViewCommand::MoveDocumentStart && random_below(&random_state, 4) != 0) {
                    command = ViewCommand::MoveLeft;
                }
                fixture_execute(fixture, command, random_below(&random_state, 3) == 0,
                                (uint32_t)random_below(&random_state, 6));
            } else if (choice < 63) {
                ViewCommand command = (ViewCommand)((uint64_t)ViewCommand::SelectAll + random_below(&random_state, 6));
                if (command == ViewCommand::SelectAll && random_below(&random_state, 3) != 0)
                    command = ViewCommand::AddCaretBelow;
                if (command == ViewCommand::KeepMainSelection && random_below(&random_state, 2) != 0)
                    command = ViewCommand::AddCaretAbove;
                fixture_execute(fixture, command, false, 0);
            } else if (choice < 72) {
                uint64_t repeat_count = 1 + random_below(&random_state, 4);
                ViewCommand command = random_below(&random_state, 3) == 0 ? ViewCommand::Redo : ViewCommand::Undo;
                for (uint64_t repeat = 0; repeat < repeat_count && fixture_check(fixture); repeat += 1) {
                    fixture_execute(fixture, command, false, 0);
                }
            } else {
                ViewCommand command = (ViewCommand)((uint64_t)ViewCommand::DeleteLeft + random_below(&random_state, 13));
                fixture_execute(fixture, command, false, 0);
            }
            if (!fixture_check(fixture)) return;
        }
    }
}

// Words, punctuation and whitespace in runs that are longer than a segment, so that the limit of one
// segment before and one behind decides where a word starts and ends.
static void test_words_across_segments(Fixture *fixture) {
    static const char *const run_atoms[] = {"a", "\xC3\xA9", "\xE6\xBC\xA2", ".", " ", "\t", "\xCC\x81"};
    uint64_t seed_count = scaled_count(300);
    for (uint64_t seed = 1; seed <= seed_count; seed += 1) {
        uint64_t random_state = seed * 15485863;
        fixture->seed = seed;
        if (!test_seed_is_selected(seed)) continue;
        array_clear(&fixture->text);
        uint64_t line_count = 1 + random_below(&random_state, 3);
        for (uint64_t line = 0; line < line_count; line += 1) {
            if (line > 0) text_append(&fixture->text, "\n");
            uint64_t line_size = random_below(&random_state, 4 * SEGMENT_STRIDE);
            uint64_t line_start = fixture->text.count;
            while (fixture->text.count - line_start < line_size) {
                const char *atom = run_atoms[random_below(&random_state, 7)];
                uint64_t run_size = random_below(&random_state, 4) == 0 ? random_below(&random_state, 3 * SEGMENT_STRIDE)
                                                                        : random_below(&random_state, 40);
                for (uint64_t size = 0; size < run_size; size += strlen(atom)) text_append(&fixture->text, atom);
            }
        }
        fixture_open(fixture, {fixture->text.items, fixture->text.count});
        for (uint64_t round = 0; round < 60; round += 1) {
            fixture->round = round;
            uint64_t choice = random_below(&random_state, 10);
            if (choice < 3) {
                // Near a segment boundary of some line more often than anywhere.
                uint64_t offset = random_below(&random_state, fixture->document.size + 1);
                if (random_below(&random_state, 2) == 0) {
                    offset = (1 + random_below(&random_state, 4)) * SEGMENT_STRIDE + random_below(&random_state, 9) - 4;
                }
                fixture->action = "selection";
                ViewResult expected = model_add_selection(&fixture->model, offset, offset);
                CHECK(view_add_selection(&fixture->view, &fixture->document, offset, offset) == expected);
            } else {
                static const ViewCommand commands[] = {ViewCommand::MoveWordLeft,    ViewCommand::MoveWordRight,
                                                       ViewCommand::SelectWord,      ViewCommand::DeleteWordLeft,
                                                       ViewCommand::DeleteWordRight, ViewCommand::KeepMainSelection,
                                                       ViewCommand::MoveLeft};
                fixture_execute(fixture, commands[random_below(&random_state, 7)], random_below(&random_state, 4) == 0, 0);
            }
            if (!fixture_check(fixture)) return;
        }
    }
}

static void fixture_open_second_view(Fixture *fixture) {
    view_create(&fixture->second_view);
    array_clear(&fixture->second_selections);
    array_append(&fixture->second_selections);
    fixture->second_main_selection_index = 0;
}

static void fixture_copy_second_selections(Fixture *fixture) {
    const View *second_view = &fixture->second_view;
    array_clear(&fixture->second_selections);
    memcpy(array_append(&fixture->second_selections, second_view->selections.count), second_view->selections.items,
           second_view->selections.count * sizeof(Selection));
    fixture->second_main_selection_index = second_view->main_selection_index;
}

// Lets the second view follow the document and compares it with selections that were taken through
// the same changes one by one. Returns false when anything differed.
static bool fixture_follow_with_second_view(Fixture *fixture) {
    uint64_t failure_count_before = test_failure_count;
    View *second_view = &fixture->second_view;
    const DocumentChange *changes = nullptr;
    uint64_t change_count = 0;
    ASSERT(document_changes_since(&fixture->document, second_view->followed_change_sequence, &changes, &change_count));
    model_build_boundaries(&fixture->model);
    model_follow_changes(&fixture->model, changes, change_count, &fixture->second_selections,
                         &fixture->second_main_selection_index);
    uint64_t top_offset = second_view->scroll.top_offset;
    for (uint64_t index = 0; index < change_count; index += 1)
        top_offset = model_offset_after_change(&changes[index], top_offset);
    view_follow_document(second_view, &fixture->document);
    CHECK(second_view->followed_change_sequence == fixture->document.change_sequence);
    CHECK(second_view->scratch.used_size == 0);
    CHECK(second_view->scroll.top_offset == top_offset);
    CHECK(second_view->selections.count == fixture->second_selections.count);
    CHECK(second_view->main_selection_index == fixture->second_main_selection_index);
    for (uint64_t index = 0; index < second_view->selections.count && test_failure_count == failure_count_before;
         index += 1) {
        CHECK(model_selections_equal(&second_view->selections.items[index], &fixture->second_selections.items[index]));
        CHECK(model_is_boundary(&fixture->model, second_view->selections.items[index].anchor_offset));
        CHECK(model_is_boundary(&fixture->model, second_view->selections.items[index].caret_offset));
    }
    if (test_failure_count == failure_count_before) return true;
    printf("  seed %llu round %llu: second view after %llu changes\n", (unsigned long long)fixture->seed,
           (unsigned long long)fixture->round, (unsigned long long)change_count);
    fixture_print_selections("view ", second_view->selections.items, second_view->selections.count,
                             second_view->main_selection_index);
    fixture_print_selections("model", fixture->second_selections.items, fixture->second_selections.count,
                             fixture->second_main_selection_index);
    return false;
}

// Undo or redo through the second view, which made none of the groups: it gets one caret at the end
// of the text the last step restored, and the first view follows.
static void fixture_undo_with_second_view(Fixture *fixture, bool is_redo) {
    Model *model = &fixture->model;
    fixture->action = is_redo ? "redo in second view" : "undo in second view";
    array_clear(&fixture->saved_selections);
    memcpy(array_append(&fixture->saved_selections, model->selections.count), model->selections.items,
           model->selections.count * sizeof(Selection));
    uint32_t saved_main_selection_index = model->main_selection_index;
    uint64_t change_sequence = fixture->document.change_sequence;
    ViewEditKind saved_edit_kind = model->last_edit_kind;
    ViewResult expected = model_undo(model, is_redo, false);
    ViewResult result = view_execute_command(&fixture->second_view, &fixture->document, &fixture->layout, &fixture->options,
                                             is_redo ? ViewCommand::Redo : ViewCommand::Undo, false, 0);
    CHECK(result == expected);
    if (result != ViewResult::Ok) {
        model->selections.count = fixture->saved_selections.count;
        memcpy(model->selections.items, fixture->saved_selections.items, model->selections.count * sizeof(Selection));
        model->main_selection_index = saved_main_selection_index;
        // Nothing happened to the document, so the first view goes on with its run of typing.
        model->last_edit_kind = saved_edit_kind;
        return;
    }
    const DocumentChange *changes = nullptr;
    uint64_t change_count = 0;
    ASSERT(document_changes_since(&fixture->document, change_sequence, &changes, &change_count));
    // The end of the last text that came back: the highest end of a change, where it is afterwards.
    uint64_t restored_end_offset = 0;
    for (uint64_t index = 0; index < change_count; index += 1) {
        uint64_t end_offset = changes[index].offset + changes[index].inserted_size;
        for (uint64_t later = index + 1; later < change_count; later += 1) {
            end_offset = model_offset_after_change(&changes[later], end_offset);
        }
        if (end_offset > restored_end_offset) restored_end_offset = end_offset;
    }
    model_build_boundaries(model);
    array_clear(&fixture->second_selections);
    Selection *second_selection = array_append(&fixture->second_selections);
    second_selection->caret_offset = model_boundary_at_or_behind(model, restored_end_offset);
    second_selection->anchor_offset = second_selection->caret_offset;
    fixture->second_main_selection_index = 0;
    CHECK(fixture->second_view.selections.count == 1);
    CHECK(model_selections_equal(&fixture->second_view.selections.items[0], second_selection));
    model->selections.count = fixture->saved_selections.count;
    memcpy(model->selections.items, fixture->saved_selections.items, model->selections.count * sizeof(Selection));
    model->main_selection_index = saved_main_selection_index;
    model_build_boundaries(model);
    model_follow_changes(model, changes, change_count, &model->selections, &model->main_selection_index);
    view_follow_document(&fixture->view, &fixture->document);
    fixture_follow_hunks(fixture);
}

static void test_follow_document(Fixture *fixture) {
    uint64_t seed_count = scaled_count(2000);
    for (uint64_t seed = 1; seed <= seed_count; seed += 1) {
        uint64_t random_state = seed * 32452843;
        fixture->seed = seed;
        if (!test_seed_is_selected(seed)) continue;
        fixture_open_random(fixture, &random_state);
        fixture_open_second_view(fixture);
        for (uint64_t round = 0; round < 120; round += 1) {
            fixture->round = round;
            uint64_t choice = random_below(&random_state, 100);
            if (choice < 15) {
                // The second view has followed everything when its own selections are changed.
                if (!fixture_follow_with_second_view(fixture)) return;
                uint64_t start_offset = random_below(&random_state, fixture->document.size + 1);
                uint64_t end_offset =
                    random_below(&random_state, 3) == 0 ? start_offset + random_below(&random_state, 30) : start_offset;
                if (random_below(&random_state, 8) == 0) {
                    view_select_range(&fixture->second_view, &fixture->document, start_offset, end_offset);
                } else {
                    view_add_selection(&fixture->second_view, &fixture->document, start_offset, end_offset);
                }
                fixture->second_view.scroll.top_offset = random_below(&random_state, fixture->document.size + 1);
                fixture_copy_second_selections(fixture);
            } else if (choice < 25) {
                fixture_add_random_selection(fixture, &random_state);
            } else if (choice < 45) {
                fixture_insert_random_text(fixture, &random_state);
            } else if (choice < 50) {
                fixture_paste_random_text(fixture, &random_state);
            } else if (choice < 60) {
                fixture_execute(fixture, random_below(&random_state, 3) == 0 ? ViewCommand::Redo : ViewCommand::Undo, false,
                                0);
            } else if (choice < 68) {
                if (!fixture_follow_with_second_view(fixture)) return;
                fixture_undo_with_second_view(fixture, random_below(&random_state, 3) == 0);
            } else {
                ViewCommand command = (ViewCommand)((uint64_t)ViewCommand::DeleteLeft + random_below(&random_state, 13));
                fixture_execute(fixture, command, false, 0);
            }
            if (!fixture_check(fixture)) return;
            // Usually after every command, sometimes after several, so that many changes are followed at once.
            if (random_below(&random_state, 4) != 0 && !fixture_follow_with_second_view(fixture)) return;
        }
    }
}

// Typing at many selections gives the text that typing at each of them alone gives, last one first.
static void test_typing_at_carets_alone(Fixture *fixture) {
    static Document single_document;
    static View single_view;
    constexpr uint64_t TEXT_COUNT = sizeof(TYPED_TEXTS) / sizeof(TYPED_TEXTS[0]);
    uint64_t seed_count = scaled_count(2000);
    for (uint64_t seed = 1; seed <= seed_count; seed += 1) {
        uint64_t random_state = seed * 15485863;
        fixture->seed = seed;
        if (!test_seed_is_selected(seed)) continue;
        fixture_open_random(fixture, &random_state);
        ASSERT(document_create(&single_document, fixture_copy_text(fixture, {fixture->text.items, fixture->text.count}), 0,
                               nullptr));
        view_create(&single_view);
        uint64_t selection_count = 1 + random_below(&random_state, 12);
        for (uint64_t index = 0; index < selection_count; index += 1) fixture_add_random_selection(fixture, &random_state);
        array_clear(&fixture->saved_selections);
        for (uint64_t index = 0; index < fixture->view.selections.count; index += 1) {
            *array_append(&fixture->saved_selections) = fixture->view.selections.items[index];
        }
        String text = string_from_c_string(TYPED_TEXTS[random_below(&random_state, TEXT_COUNT)]);
        ViewResult result = fixture_insert_text(fixture, text);
        if (!fixture_check(fixture)) return;

        bool has_changed = false;
        for (uint64_t index = fixture->saved_selections.count; index > 0; index -= 1) {
            const Selection *selection = &fixture->saved_selections.items[index - 1];
            view_select_range(&single_view, &single_document, selection->anchor_offset, selection->caret_offset);
            CHECK(single_view.selections.items[0].anchor_offset == model_selection_start(selection));
            CHECK(single_view.selections.items[0].caret_offset == model_selection_end(selection));
            has_changed |= view_insert_text(&single_view, &single_document, &fixture->options, text) == ViewResult::Ok;
        }
        CHECK(has_changed == (result == ViewResult::Ok));
        CHECK(single_document.size == fixture->document.size);
        if (single_document.size == fixture->document.size) {
            array_clear(&fixture->read_text);
            uint8_t *bytes = array_append(&fixture->read_text, single_document.size);
            ASSERT(bytes != nullptr || single_document.size == 0);
            document_read(&single_document, 0, bytes, single_document.size);
            CHECK(single_document.size == 0 || memcmp(bytes, fixture->model.text.items, single_document.size) == 0);
        }
        view_destroy(&single_view);
        document_destroy(&single_document);
        if (test_failure_count != 0) {
            printf("  seed %llu: typing at each selection alone differs\n", (unsigned long long)seed);
            return;
        }
    }
}

// Opens a document of `line_count` copies of `line`.
static void fixture_open_lines(Fixture *fixture, const char *line, uint64_t line_count) {
    array_clear(&fixture->text);
    for (uint64_t index = 0; index < line_count; index += 1) text_append(&fixture->text, line);
    fixture_open(fixture, {fixture->text.items, fixture->text.count});
}

// A view that is left behind by more changes than the change log keeps cannot move its offsets
// with the text: they are clamped into the document and put on cluster boundaries.
static void test_follow_without_change_log(Fixture *fixture) {
    constexpr uint64_t LINE_COUNT = DOCUMENT_EDITS_PER_CALL_LIMIT;
    fixture_open_lines(fixture, "ab\xCC\x81\n", LINE_COUNT + 100);
    View *view = &fixture->view;
    Document *document = &fixture->document;
    uint64_t size_before = document->size;
    for (uint64_t index = 0; index < 500; index += 1) {
        uint64_t offset = size_before - 1 - index * 601;
        view_add_selection(view, document, offset, offset + index % 7);
    }
    uint64_t selection_count = view->selections.count;
    CHECK(selection_count > 400);
    view->scroll.top_offset = size_before - 3;
    view_press_pointer(view, document, &fixture->layout, {LINE_COUNT + 50, 0, 0, false}, 1.0f, 2, false, true);
    CHECK(view->pointer_anchor_end_offset > LINE_COUNT * 5);

    DocumentEdit *edits = arena_allocate_array<DocumentEdit>(&fixture->arena, LINE_COUNT);
    ASSERT(edits != nullptr);
    uint64_t change_sequence = document->change_sequence;
    for (uint64_t round = 0; round < 5; round += 1) {
        // The letters go one by one, the lines get one back and lose it again, and at last the
        // combining mark loses its first byte.
        uint64_t line_size = round == 0 ? 5 : (round == 1 || round == 3 ? 4 : 3);
        for (uint64_t line = 0; line < LINE_COUNT; line += 1) {
            edits[line] = {line * line_size, round == 2 ? 0u : 1u, round == 2 ? string_literal("x") : String{}};
        }
        ASSERT(document_apply_edits(document, edits, LINE_COUNT, view_begin_undo_group(view, document)));
    }
    const DocumentChange *changes = nullptr;
    uint64_t change_count = 0;
    CHECK(!document_changes_since(document, change_sequence, &changes, &change_count));
    CHECK(document->size == size_before - 3 * LINE_COUNT);

    view_follow_document(view, document);
    CHECK(view->followed_change_sequence == document->change_sequence);
    CHECK(view->selections.count >= 1 && view->selections.count <= selection_count);
    CHECK(view->main_selection_index < view->selections.count);
    CHECK(view->scroll.top_offset <= document->size);
    CHECK(view->pointer_anchor_start_offset <= view->pointer_anchor_end_offset &&
          view->pointer_anchor_end_offset <= document->size);
    array_clear(&fixture->read_text);
    uint8_t *bytes = array_append(&fixture->read_text, document->size);
    ASSERT(bytes != nullptr);
    document_read(document, 0, bytes, document->size);
    model_set_text(&fixture->model, {bytes, document->size});
    model_build_boundaries(&fixture->model);
    uint64_t moved_count = 0;
    for (uint64_t index = 0; index < view->selections.count; index += 1) {
        const Selection *selection = &view->selections.items[index];
        CHECK(model_selection_end(selection) <= document->size);
        CHECK(model_is_boundary(&fixture->model, selection->anchor_offset));
        CHECK(model_is_boundary(&fixture->model, selection->caret_offset));
        CHECK(index == 0 || model_selection_start(selection) > model_selection_end(&selection[-1]));
        CHECK(!selection->has_preferred_cell && !selection->is_caret_at_row_end);
        // Offsets that the document still has are where they were, but for the boundary.
        if (model_selection_end(selection) < document->size) moved_count += 1;
    }
    CHECK(moved_count > 100);
    CHECK(model_is_boundary(&fixture->model, view->pointer_anchor_start_offset));
    CHECK(model_is_boundary(&fixture->model, view->pointer_anchor_end_offset));
    // The view goes on as usual.
    CHECK(view_insert_text(view, document, &fixture->options, string_literal("z")) == ViewResult::Ok);
    CHECK(view_execute_command(view, document, &fixture->layout, &fixture->options, ViewCommand::Undo, false, 0) ==
          ViewResult::Ok);
    CHECK(view->scratch.used_size == 0);
}

// The processor time of one call in microseconds: the fastest of the calls made, each started by the caller.
struct Measurement {
    uint64_t start_nanoseconds;
    uint64_t best_nanoseconds;
    uint64_t call_count;
};

static void measurement_start(Measurement *measurement) {
    measurement->start_nanoseconds = test_thread_time_nanoseconds();
}

static void measurement_stop(Measurement *measurement) {
    uint64_t nanoseconds = test_thread_time_nanoseconds() - measurement->start_nanoseconds;
    if (measurement->call_count == 0 || nanoseconds < measurement->best_nanoseconds)
        measurement->best_nanoseconds = nanoseconds;
    measurement->call_count += 1;
}

static double measurement_microseconds(const Measurement *measurement) {
    return (double)measurement->best_nanoseconds / 1000.0;
}

// A caret at byte `column` of each of the first `caret_count` lines, which are `line_size` bytes each.
static void fixture_set_caret_per_line(Fixture *fixture, uint64_t caret_count, uint64_t line_size, uint64_t column) {
    model_build_boundaries(&fixture->model);
    model_select_range(&fixture->model, column, column);
    view_select_range(&fixture->view, &fixture->document, column, column);
    for (uint64_t line = 1; line < caret_count; line += 1) {
        uint64_t offset = line * line_size + column;
        CHECK(model_add_selection(&fixture->model, offset, offset) == ViewResult::Ok);
        CHECK(view_add_selection(&fixture->view, &fixture->document, offset, offset) == ViewResult::Ok);
    }
    CHECK(fixture->view.selections.count == caret_count);
}

static void test_selection_limit(Fixture *fixture) {
    static const ViewCommand commands[] = {
        ViewCommand::MoveRight,
        ViewCommand::MoveWordRight,
        ViewCommand::MoveDown,
        ViewCommand::MoveUp,
        ViewCommand::MoveRowEnd,
        ViewCommand::MoveRowStart,
        ViewCommand::MoveWordLeft,
        ViewCommand::MoveLeft,
        ViewCommand::MovePageDown,
        ViewCommand::DeleteLeft,
        ViewCommand::DeleteRight,
        ViewCommand::DeleteWordLeft,
        ViewCommand::DeleteWordRight,
        ViewCommand::InsertLineTerminator,
        ViewCommand::Indent,
        ViewCommand::ToggleLineComment,
        ViewCommand::Outdent,
        ViewCommand::MoveLinesDown,
        ViewCommand::MoveLinesUp,
        ViewCommand::DuplicateLines,
        ViewCommand::SelectWord,
        ViewCommand::SelectLines,
        ViewCommand::DeleteToLineEnd,
        ViewCommand::DeleteToRowStart,
        ViewCommand::Undo,
        ViewCommand::Undo,
        ViewCommand::Redo,
        ViewCommand::MoveDocumentEnd,
    };
    fixture_open_lines(fixture, "ab (cd) ef\n", VIEW_SELECTION_LIMIT + 2);
    fixture->seed = 0;
    fixture_set_caret_per_line(fixture, VIEW_SELECTION_LIMIT, 11, 2);
    if (!fixture_check(fixture)) return;

    // One more is refused, however it is asked for.
    model_build_boundaries(&fixture->model);
    uint64_t last_line_offset = (uint64_t)VIEW_SELECTION_LIMIT * 11 + 3;
    view_snapshot_take(&fixture->snapshot, &fixture->view, &fixture->document);
    CHECK(view_add_selection(&fixture->view, &fixture->document, last_line_offset, last_line_offset) == ViewResult::Refused);
    view_snapshot_check(&fixture->snapshot, &fixture->view, &fixture->document);
    CHECK(fixture_execute(fixture, ViewCommand::AddCaretBelow, false, 0) == ViewResult::Refused);
    CHECK(fixture_execute(fixture, ViewCommand::AddCaretAbove, false, 0) == ViewResult::Refused);
    if (!fixture_check(fixture)) return;

    fixture_insert_text(fixture, string_literal("x"));
    fixture_insert_text(fixture, string_literal("\xE6\xBC\xA2"));
    if (!fixture_check(fixture)) return;
    fixture_check_copy(fixture);
    for (uint64_t index = 0; index < sizeof(commands) / sizeof(commands[0]); index += 1) {
        fixture->round = index;
        // Every second movement extends, so that edits meet selections as well as carets.
        fixture_execute(fixture, commands[index], index % 2 == 1 && commands[index] <= ViewCommand::MoveDocumentEnd, 3);
        if (!fixture_check(fixture)) return;
    }
    CHECK(fixture->view.selections.count == 1);
}

// Runs Undo or Redo step by step. While it is unfinished the view holds valid selections and
// refuses everything else, changing nothing. Returns the number of steps.
static uint64_t fixture_undo_in_steps(Fixture *fixture, bool is_redo) {
    View *view = &fixture->view;
    Document *document = &fixture->document;
    ViewCommand command = is_redo ? ViewCommand::Redo : ViewCommand::Undo;
    ViewResult expected = model_execute_command(fixture, command, false, 0);
    uint64_t step_count = 0;
    ViewResult result = ViewResult::Unfinished;
    while (result == ViewResult::Unfinished) {
        result = view_execute_command(view, document, &fixture->layout, &fixture->options, command, false, 0);
        step_count += 1;
        if (result != ViewResult::Unfinished) break;
        CHECK(is_redo ? document->is_redo_unfinished : document->is_undo_unfinished);
        CHECK(view->followed_change_sequence == document->change_sequence);
        CHECK(view->selections.count >= 1 && view->main_selection_index < view->selections.count);
        for (uint64_t index = 0; index < view->selections.count; index += 1) {
            const Selection *selection = &view->selections.items[index];
            CHECK(selection->anchor_offset <= document->size && selection->caret_offset <= document->size);
            CHECK(index == 0 || model_selection_start(selection) > model_selection_end(&selection[-1]));
        }
        view_snapshot_take(&fixture->snapshot, view, document);
        CHECK(view_insert_text(view, document, &fixture->options, string_literal("x")) == ViewResult::Refused);
        CHECK(view_paste_text(view, document, &fixture->options, string_literal("x\ny"), &fixture->arena) ==
              ViewResult::Refused);
        for (uint32_t other = 0; other < (uint32_t)ViewCommand::Count; other += 1) {
            if ((ViewCommand)other == command) continue;
            CHECK(view_execute_command(view, document, &fixture->layout, &fixture->options, (ViewCommand)other, false, 4) ==
                  ViewResult::Refused);
        }
        view_snapshot_check(&fixture->snapshot, view, document);
        if (test_failure_count != 0) return step_count;
    }
    CHECK(result == expected);
    fixture_follow_hunks(fixture);
    return step_count;
}

static void test_undo_group_at_edit_limit(Fixture *fixture) {
    constexpr uint64_t CARET_COUNT = 4096;
    constexpr uint64_t TYPED_COUNT = DOCUMENT_EDITS_PER_CALL_LIMIT / CARET_COUNT;
    fixture_open_lines(fixture, "ab\n", CARET_COUNT + 1);
    fixture_set_caret_per_line(fixture, CARET_COUNT, 3, 1);
    const Document *document = &fixture->document;
    for (uint64_t index = 0; index < TYPED_COUNT; index += 1) fixture_insert_text(fixture, string_literal("x"));
    CHECK(document->undo_records.count == DOCUMENT_EDITS_PER_CALL_LIMIT);
    CHECK(document->undo_records.items[0].undo_group ==
          document->undo_records.items[document->undo_records.count - 1].undo_group);
    CHECK(fixture->view.undo_group_edit_count == DOCUMENT_EDITS_PER_CALL_LIMIT);
    CHECK(fixture->view.undo_records.count == 1);
    // The group is full: the next character begins another one.
    fixture_insert_text(fixture, string_literal("y"));
    CHECK(document->undo_records.items[document->undo_records.count - 1].undo_group !=
          document->undo_records.items[0].undo_group);
    CHECK(fixture->view.undo_records.count == 2);
    if (!fixture_check(fixture)) return;

    CHECK(fixture_undo_in_steps(fixture, false) == 1);
    if (!fixture_check(fixture)) return;
    CHECK(fixture_undo_in_steps(fixture, false) == DOCUMENT_EDITS_PER_CALL_LIMIT / VIEW_UNDO_STEP_EDIT_LIMIT);
    if (!fixture_check(fixture)) return;
    CHECK(document->size == (CARET_COUNT + 1) * 3);
    CHECK(fixture_execute(fixture, ViewCommand::Undo, false, 0) == ViewResult::NothingToDo);
    CHECK(fixture_undo_in_steps(fixture, true) == DOCUMENT_EDITS_PER_CALL_LIMIT / VIEW_UNDO_STEP_EDIT_LIMIT);
    if (!fixture_check(fixture)) return;
    CHECK(fixture_undo_in_steps(fixture, true) == 1);
    if (!fixture_check(fixture)) return;
    CHECK(fixture_execute(fixture, ViewCommand::Redo, false, 0) == ViewResult::NothingToDo);
    fixture_check(fixture);
}

// Whether the view still holds the selections of the group that Undo or Redo would handle next.
static bool fixture_has_undo_record(const Fixture *fixture, bool is_redo) {
    const Document *document = &fixture->document;
    uint64_t record_index = is_redo ? document->applied_undo_record_count : document->applied_undo_record_count - 1;
    uint64_t undo_group = document->undo_records.items[record_index].undo_group;
    // The records ascend by group.
    const ViewUndoRecord *records = fixture->view.undo_records.items;
    uint64_t low = 0;
    uint64_t high = fixture->view.undo_records.count;
    while (low < high) {
        uint64_t middle = low + (high - low) / 2;
        if (records[middle].undo_group < undo_group) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return low < fixture->view.undo_records.count && records[low].undo_group == undo_group;
}

// One whole Undo or Redo of a group whose record the view may have forgotten: then it leaves one
// caret at the end of the text that came back, as the change log tells.
static bool fixture_undo_with_or_without_record(Fixture *fixture, bool is_redo, bool *has_record) {
    Model *model = &fixture->model;
    *has_record = fixture_has_undo_record(fixture, is_redo);
    uint64_t change_sequence = fixture->document.change_sequence;
    ViewResult expected = model_undo(model, is_redo, *has_record);
    ViewResult result = ViewResult::Unfinished;
    while (result == ViewResult::Unfinished) {
        result = view_execute_command(&fixture->view, &fixture->document, &fixture->layout, &fixture->options,
                                      is_redo ? ViewCommand::Redo : ViewCommand::Undo, false, 0);
    }
    CHECK(result == expected);
    if (!*has_record) {
        const DocumentChange *changes = nullptr;
        uint64_t change_count = 0;
        ASSERT(document_changes_since(&fixture->document, change_sequence, &changes, &change_count));
        uint64_t restored_end_offset = 0;
        for (uint64_t index = 0; index < change_count; index += 1) {
            uint64_t end_offset = changes[index].offset + changes[index].inserted_size;
            if (restored_end_offset > changes[index].offset) {
                restored_end_offset = model_offset_after_change(&changes[index], restored_end_offset);
            }
            if (end_offset > restored_end_offset) restored_end_offset = end_offset;
        }
        model_build_boundaries(model);
        model->selections.items[0].caret_offset = model_boundary_at_or_behind(model, restored_end_offset);
        model->selections.items[0].anchor_offset = model->selections.items[0].caret_offset;
    }
    return fixture_check(fixture);
}

// More undo groups than the view keeps records of. `caret_count` carets make each group
// 2 * caret_count selections large, so that with many carets the selections run out first.
static void test_undo_records_forgotten(Fixture *fixture, uint64_t caret_count, uint64_t group_count) {
    fixture_open_lines(fixture, "ab\n", caret_count + 1);
    fixture_set_caret_per_line(fixture, caret_count, 3, 1);
    fixture->is_snapshot_off = true;
    const View *view = &fixture->view;
    for (uint64_t index = 0; index < group_count; index += 1) {
        fixture->round = index;
        // Typing and deleting take turns, so that every command is a group and the text stays small.
        if (index % 2 == 0) {
            fixture_insert_text(fixture, string_literal("x"));
        } else {
            fixture_execute(fixture, ViewCommand::DeleteLeft, false, 0);
        }
        CHECK(view->undo_records.count <= VIEW_UNDO_RECORD_LIMIT && view->undo_records.count >= 1);
        CHECK(view->undo_records.items[view->undo_records.count - 1].undo_group == view->undo_group);
        if (test_failure_count != 0) return;
    }
    if (!fixture_check(fixture)) return;
    uint64_t kept_record_count = view->undo_records.count;
    CHECK(kept_record_count < group_count);
    // Half of what fits is the least that is kept.
    CHECK(kept_record_count >=
          minimum<uint64_t>(VIEW_UNDO_RECORD_LIMIT, VIEW_UNDO_SELECTION_LIMIT / (2 * caret_count)) / 2 - 1);
    uint64_t record_count = 0;
    for (uint64_t index = 0; index < group_count; index += 1) {
        fixture->round = index;
        bool has_record = false;
        if (!fixture_undo_with_or_without_record(fixture, false, &has_record)) return;
        CHECK(has_record == (index < kept_record_count));
        if (has_record) record_count += 1;
    }
    CHECK(record_count == kept_record_count);
    CHECK(fixture_execute(fixture, ViewCommand::Undo, false, 0) == ViewResult::NothingToDo);
    // All the way back again only where there is time for it; the first groups, which have no
    // record, and the last ones, which have one, are redone everywhere.
    uint64_t redone_count = IS_OPTIMIZED_BUILD || caret_count == 1 ? group_count : 3;
    for (uint64_t index = 0; index < redone_count; index += 1) {
        fixture->round = index;
        bool has_record = false;
        if (!fixture_undo_with_or_without_record(fixture, true, &has_record)) return;
        CHECK(has_record == (index >= group_count - kept_record_count));
    }
    if (redone_count == group_count) CHECK(fixture_execute(fixture, ViewCommand::Redo, false, 0) == ViewResult::NothingToDo);
    fixture_check(fixture);
}

static void test_many_undo_groups(Fixture *fixture) {
    test_undo_records_forgotten(fixture, 1, VIEW_UNDO_RECORD_LIMIT + VIEW_UNDO_RECORD_LIMIT / 4);
}

static void test_many_undo_groups_of_many_carets(Fixture *fixture) {
    test_undo_records_forgotten(fixture, VIEW_SELECTION_LIMIT,
                                VIEW_UNDO_SELECTION_LIMIT / (2 * VIEW_SELECTION_LIMIT) + (IS_OPTIMIZED_BUILD ? 20 : 4));
}

// Line commands on more lines than one document_apply_edits call takes edits are Refused and
// change nothing; one line fewer is done.
static void test_line_commands_over_edit_limit(Fixture *fixture) {
    static const ViewCommand commands[] = {ViewCommand::Indent, ViewCommand::ToggleLineComment, ViewCommand::Outdent};
    for (uint64_t extra_line_count = 0; extra_line_count < 2; extra_line_count += 1) {
        fixture_open_lines(fixture, "    a\n", DOCUMENT_EDITS_PER_CALL_LIMIT + extra_line_count);
        fixture->options.should_indent_with_spaces = extra_line_count == 0;
        // The selection ends in the last line with content, so that the empty line behind it is not touched.
        uint64_t end_offset = fixture->document.size - 1;
        model_build_boundaries(&fixture->model);
        model_select_range(&fixture->model, 2, end_offset);
        view_select_range(&fixture->view, &fixture->document, 2, end_offset);
        for (ViewCommand command : commands) {
            ViewResult result = fixture_execute(fixture, command, false, 0);
            CHECK(result == (extra_line_count == 0 ? ViewResult::Ok : ViewResult::Refused));
            if (!fixture_check(fixture)) return;
        }
        CHECK(extra_line_count == 0 || fixture->document.size == (DOCUMENT_EDITS_PER_CALL_LIMIT + 1) * 6);
        CHECK(fixture->view.undo_records.count == (extra_line_count == 0 ? 3u : 0u));
    }
}

// DuplicateLines, MoveLinesUp and MoveLinesDown with the most selections there can be, each
// reaching over three lines, with one line between the blocks or two. The model looks at every
// selection for every line, which only the optimized build can afford at the full count.
static void test_line_moves_of_many_selections(Fixture *fixture) {
    static const ViewCommand commands[] = {
        ViewCommand::MoveLinesDown, ViewCommand::MoveLinesUp, ViewCommand::DuplicateLines,
        ViewCommand::MoveLinesUp,   ViewCommand::Undo,        ViewCommand::Redo,
    };
    uint64_t selection_count = scaled_count(VIEW_SELECTION_LIMIT);
    for (uint64_t gap_line_count = 1; gap_line_count <= 2; gap_line_count += 1) {
        uint64_t block_line_count = 3 + gap_line_count;
        array_clear(&fixture->text);
        for (uint64_t line = 0; line < selection_count * block_line_count + 3; line += 1) {
            uint8_t text[8] = {'l',
                               (uint8_t)('0' + line / 1000 % 10),
                               (uint8_t)('0' + line / 100 % 10),
                               (uint8_t)('0' + line / 10 % 10),
                               (uint8_t)('0' + line % 10),
                               ' ',
                               'x',
                               '\n'};
            text_append_string(&fixture->text, {text, sizeof(text)});
        }
        fixture_open(fixture, {fixture->text.items, fixture->text.count});
        model_build_boundaries(&fixture->model);
        for (uint64_t index = 0; index < selection_count; index += 1) {
            uint64_t start_offset = (2 + index * block_line_count) * 8 + 3;
            // Every second selection ends at the start of a line, which that line does not make touched.
            uint64_t end_offset = start_offset + (index % 2 == 0 ? 2 * 8 + 2 : 3 * 8 - 3);
            if (index == 0) {
                model_select_range(&fixture->model, start_offset, end_offset);
                view_select_range(&fixture->view, &fixture->document, start_offset, end_offset);
            } else {
                CHECK(model_add_selection(&fixture->model, start_offset, end_offset) == ViewResult::Ok);
                CHECK(view_add_selection(&fixture->view, &fixture->document, start_offset, end_offset) == ViewResult::Ok);
            }
        }
        CHECK(fixture->view.selections.count == selection_count);
        for (uint64_t index = 0; index < sizeof(commands) / sizeof(commands[0]); index += 1) {
            fixture->round = index;
            if (commands[index] == ViewCommand::Undo || commands[index] == ViewCommand::Redo) {
                // Two edits for each block: at the full count more than one step reverts.
                uint64_t step_count = fixture_undo_in_steps(fixture, commands[index] == ViewCommand::Redo);
                CHECK(step_count == (2 * selection_count + VIEW_UNDO_STEP_EDIT_LIMIT - 1) / VIEW_UNDO_STEP_EDIT_LIMIT);
            } else {
                CHECK(fixture_execute(fixture, commands[index], false, 0) == ViewResult::Ok);
            }
            if (!fixture_check(fixture)) return;
        }
        CHECK(fixture->view.selections.count == selection_count);
    }
}

// A paste that the scratch arena cannot hold after its line terminators are converted is Refused;
// with room it goes in, however large.
static void test_paste_larger_than_scratch(Fixture *fixture) {
    uint64_t line_count = memory_is_guarded() ? 1ull << 16 : 1ull << 19;
    Arena text_arena = arena_create(64ull << 20);
    uint8_t *bytes = arena_allocate(&text_arena, line_count * 8, 1);
    ASSERT(bytes != nullptr);
    for (uint64_t line = 0; line < line_count; line += 1) memcpy(bytes + line * 8, "pasted \n", 8);
    String text = {bytes, line_count * 8};
    fixture_open_lines(fixture, "ab\n", 3);
    fixture->options.line_terminator = string_literal("\r\n");
    model_select_range(&fixture->model, 1, 4);
    view_select_range(&fixture->view, &fixture->document, 1, 4);

    // Converted, the text is one byte per line larger than it is.
    Arena small_scratch = arena_create(text.size + line_count - 4096);
    ASSERT(arena_allocate(&small_scratch, small_scratch.reserved_size - (text.size + line_count) + 1, 1) != nullptr);
    uint64_t used_size = small_scratch.used_size;
    view_snapshot_take(&fixture->snapshot, &fixture->view, &fixture->document);
    CHECK(view_paste_text(&fixture->view, &fixture->document, &fixture->options, text, &small_scratch) ==
          ViewResult::Refused);
    view_snapshot_check(&fixture->snapshot, &fixture->view, &fixture->document);
    CHECK(small_scratch.used_size == used_size);
    if (!fixture_check(fixture)) return;
    arena_rewind(&small_scratch, used_size - 1);
    ASSERT(arena_allocate(&small_scratch, 1, 1) != nullptr);
    arena_rewind(&small_scratch, used_size - 1);
    CHECK(model_paste(fixture, text) == ViewResult::Ok);
    CHECK(view_paste_text(&fixture->view, &fixture->document, &fixture->options, text, &small_scratch) == ViewResult::Ok);
    CHECK(small_scratch.used_size == used_size - 1);
    CHECK(fixture->document.size == 9 - 3 + text.size + line_count);
    if (!fixture_check(fixture)) return;
    CHECK(fixture_execute(fixture, ViewCommand::Undo, false, 0) == ViewResult::Ok);
    fixture_check(fixture);
    arena_destroy(&small_scratch);
    arena_destroy(&text_arena);
}

// One line of `size` bytes without a line terminator: words of four and three letters.
static String huge_line_create(Arena *arena, uint64_t size) {
    static const char PATTERN[] = "abcd efg ";
    uint8_t *bytes = arena_allocate(arena, size, 1);
    ASSERT(bytes != nullptr);
    uint64_t filled_size = minimum<uint64_t>(size, 9);
    memcpy(bytes, PATTERN, filled_size);
    while (filled_size < size) {
        // Whole patterns are copied, so the pattern goes on without a seam.
        uint64_t copied_size = minimum(filled_size, size - filled_size);
        memcpy(bytes + filled_size, bytes, copied_size);
        filled_size += copied_size;
    }
    return {bytes, size};
}

static ViewResult view_undo_whole_group(View *view, Document *document, const Layout *layout, const ViewOptions *options,
                                        ViewCommand command) {
    ViewResult result = ViewResult::Unfinished;
    while (result == ViewResult::Unfinished)
        result = view_execute_command(view, document, layout, options, command, false, 0);
    return result;
}

// SelectAll and typing in a document that is one line of 256 MB: nothing is proportional to it.
static void test_select_all_in_huge_line(Fixture *fixture) {
    uint64_t line_size = memory_is_guarded() ? 4ull << 20 : (IS_OPTIMIZED_BUILD ? 256ull << 20 : 64ull << 20);
    fixture_close(fixture);
    Arena arena = arena_create(line_size + 4096);
    Document *document = &fixture->document;
    View *view = &fixture->view;
    String line = huge_line_create(&arena, line_size);
    ASSERT(document_create(document, line, 0, nullptr));
    view_create(view);
    Layout layout = {};
    layout.document = document;
    layout.tab_width = 4;
    const ViewOptions *options = &fixture->options;

    Measurement selecting = {};
    Measurement typing = {};
    Measurement undoing = {};
    for (uint64_t round = 0; round < 3; round += 1) {
        view_select_range(view, document, line_size / 2, line_size / 2);
        measurement_start(&selecting);
        CHECK(view_execute_command(view, document, &layout, options, ViewCommand::SelectAll, false, 0) == ViewResult::Ok);
        measurement_stop(&selecting);
        CHECK(view->selections.count == 1);
        CHECK(view->selections.items[0].anchor_offset == 0 && view->selections.items[0].caret_offset == line_size);
        CHECK(view_execute_command(view, document, &layout, options, ViewCommand::SelectAll, false, 0) ==
              ViewResult::NothingToDo);

        // More than the scratch arena or VIEW_COPIED_SIZE_LIMIT holds is refused, not attempted.
        if (line_size > VIEW_COPIED_SIZE_LIMIT) {
            view_snapshot_take(&fixture->snapshot, view, document);
            CHECK(view_execute_command(view, document, &layout, options, ViewCommand::DuplicateLines, false, 0) ==
                  ViewResult::Refused);
            view_snapshot_check(&fixture->snapshot, view, document);
        }
        Arena small_arena = arena_create(1 << 20);
        String copied_text = {};
        CHECK(!view_copy_text(view, document, options, &small_arena, &copied_text));
        CHECK(small_arena.used_size == 0 && copied_text.size == 0);
        arena_destroy(&small_arena);
        CHECK(view_execute_command(view, document, &layout, options, ViewCommand::MoveLinesDown, false, 0) ==
              ViewResult::NothingToDo);

        measurement_start(&typing);
        CHECK(view_insert_text(view, document, options, string_literal("x")) == ViewResult::Ok);
        measurement_stop(&typing);
        CHECK(document->size == 1 && view->selections.count == 1);
        CHECK(view->selections.items[0].anchor_offset == 1 && view->selections.items[0].caret_offset == 1);
        CHECK(view_insert_text(view, document, options, string_literal("yz")) == ViewResult::Ok);
        CHECK(document->size == 3);

        measurement_start(&undoing);
        CHECK(view_undo_whole_group(view, document, &layout, options, ViewCommand::Undo) == ViewResult::Ok);
        measurement_stop(&undoing);
        CHECK(document->size == line_size && view->selections.count == 1);
        CHECK(view->selections.items[0].anchor_offset == 0 && view->selections.items[0].caret_offset == line_size);
        uint8_t bytes[18];
        document_read(document, line_size - 18, bytes, 18);
        CHECK(memcmp(bytes, line.data + line_size - 18, 18) == 0);
        CHECK(view_undo_whole_group(view, document, &layout, options, ViewCommand::Redo) == ViewResult::Ok);
        CHECK(document->size == 3 && view->selections.items[0].caret_offset == 3);
        CHECK(view_undo_whole_group(view, document, &layout, options, ViewCommand::Undo) == ViewResult::Ok);
        CHECK(document->size == line_size);
    }
    printf("  measured: in one line of %llu MB: SelectAll %.2f us, typing over it %.2f us, undo of that %.2f us\n",
           (unsigned long long)(line_size >> 20), measurement_microseconds(&selecting), measurement_microseconds(&typing),
           measurement_microseconds(&undoing));
    if (IS_OPTIMIZED_BUILD && !memory_is_guarded()) {
        CHECK(selecting.best_nanoseconds < 1000000 && typing.best_nanoseconds < 5000000 &&
              undoing.best_nanoseconds < 5000000);
    }
    fixture_close(fixture);
    arena_destroy(&arena);
}

// A caret in the middle of a line of 1 GB, moved by every movement command. The oracle is a line of
// 1.1 MB with the same text that the model can hold: where a caret stands at the same place of the
// nine-byte pattern and of its segment, every command must move it by the same number of bytes,
// or to the same end of the document. No command may take longer in the long line.
static void test_movement_in_huge_line(Fixture *fixture) {
    constexpr uint64_t PERIOD = 9 * SEGMENT_STRIDE;
    static const uint64_t caret_offsets[] = {0, 1, 4, 5, 8, SEGMENT_STRIDE - 1, SEGMENT_STRIDE, SEGMENT_STRIDE + 1, 40000};
    static const uint32_t wrap_cell_counts[] = {0, 80};
    static Document huge_document;
    static View huge_view;
    bool is_full_size = IS_OPTIMIZED_BUILD && !memory_is_guarded();
    uint64_t period_count = (is_full_size ? 1ull << 30 : (memory_is_guarded() ? 4ull << 20 : 64ull << 20)) / PERIOD;
    uint64_t huge_size = period_count * PERIOD + 4321;
    uint64_t shift = (period_count / 2 - 8) * PERIOD;
    uint64_t small_size = 16 * PERIOD;
    Arena arena = arena_create(huge_size + small_size + 8192);
    String small_line = huge_line_create(&arena, small_size);
    ASSERT(document_create(&huge_document, huge_line_create(&arena, huge_size), 0, nullptr));
    view_create(&huge_view);
    fixture_open(fixture, small_line);
    Layout huge_layout = fixture->layout;
    huge_layout.document = &huge_document;
    View *view = &fixture->view;
    Document *document = &fixture->document;
    uint64_t slowest_nanoseconds = 0;
    uint64_t slowest_small_nanoseconds = 0;

    for (uint32_t wrap_cell_count : wrap_cell_counts) {
        fixture->layout.wrap_cell_count = wrap_cell_count;
        huge_layout.wrap_cell_count = wrap_cell_count;
        for (uint32_t command_index = 0; command_index <= (uint32_t)ViewCommand::MoveDocumentEnd; command_index += 1) {
            ViewCommand command = (ViewCommand)command_index;
            Measurement small_time = {};
            Measurement huge_time = {};
            for (uint64_t caret_index = 0; caret_index < sizeof(caret_offsets) / sizeof(caret_offsets[0]);
                 caret_index += 1) {
                for (uint32_t variant = 0; variant < 4; variant += 1) {
                    bool should_extend_selection = variant % 2 == 1;
                    // Two commands in a row, so that the second one meets a preferred cell or a selection.
                    uint32_t command_count = variant < 2 ? 1 : 2;
                    // Far enough from both ends for two pages of thirty rows, which without soft wrap are segments.
                    uint64_t caret_offset = 8 * PERIOD + caret_offsets[caret_index];
                    model_select_range(&fixture->model, caret_offset, caret_offset);
                    view_select_range(view, document, caret_offset, caret_offset);
                    view_select_range(&huge_view, &huge_document, caret_offset + shift, caret_offset + shift);
                    for (uint32_t count = 0; count < command_count; count += 1) {
                        ViewResult expected = model_execute_command(fixture, command, should_extend_selection, 30);
                        measurement_start(&small_time);
                        ViewResult result = view_execute_command(view, document, &fixture->layout, &fixture->options,
                                                                 command, should_extend_selection, 30);
                        measurement_stop(&small_time);
                        measurement_start(&huge_time);
                        ViewResult huge_result =
                            view_execute_command(&huge_view, &huge_document, &huge_layout, &fixture->options, command,
                                                 should_extend_selection, 30);
                        measurement_stop(&huge_time);
                        CHECK(result == expected && huge_result == expected);
                    }
                    fixture->action = "movement in a huge line";
                    fixture->action_command = command_index;
                    fixture->action_argument = caret_offsets[caret_index];
                    if (!fixture_check(fixture)) return;
                    Selection expected = view->selections.items[0];
                    uint64_t *offsets[2] = {&expected.anchor_offset, &expected.caret_offset};
                    for (uint64_t *offset : offsets) {
                        CHECK(*offset == 0 || *offset == small_size ||
                              (*offset > PERIOD / 2 && *offset < small_size - PERIOD / 2));
                        if (*offset == small_size) *offset = huge_size;
                        if (*offset > 0 && *offset < small_size) *offset += shift;
                    }
                    CHECK(huge_view.selections.count == 1);
                    bool is_equal = model_selections_equal(&huge_view.selections.items[0], &expected);
                    CHECK(is_equal);
                    if (!is_equal) {
                        printf("  wrap %u command %u variant %u caret %llu: huge line [%llu,%llu], expected [%llu,%llu]\n",
                               wrap_cell_count, command_index, variant, (unsigned long long)caret_offsets[caret_index],
                               (unsigned long long)huge_view.selections.items[0].anchor_offset,
                               (unsigned long long)huge_view.selections.items[0].caret_offset,
                               (unsigned long long)expected.anchor_offset, (unsigned long long)expected.caret_offset);
                        return;
                    }
                }
            }
            slowest_nanoseconds = maximum(slowest_nanoseconds, huge_time.best_nanoseconds);
            slowest_small_nanoseconds = maximum(slowest_small_nanoseconds, small_time.best_nanoseconds);
            // The fastest call of each command, so that a pause of the machine does not count.
            if (is_full_size) CHECK(huge_time.best_nanoseconds < 50 * maximum<uint64_t>(small_time.best_nanoseconds, 2000));
        }
    }
    printf("  measured: slowest movement command at a caret in a line of %llu MB %.2f us, in a line of 1.1 MB %.2f us\n",
           (unsigned long long)(huge_size >> 20), (double)slowest_nanoseconds / 1000.0,
           (double)slowest_small_nanoseconds / 1000.0);
    view_destroy(&huge_view);
    document_destroy(&huge_document);
    fixture_close(fixture);
    arena_destroy(&arena);
}

// Segments that are one run of combining marks or joiners, so that a segment is a single cluster:
// the worst case of looking for the cluster or the word in front of a caret. Every command that
// does so is run from every place a caret can stand, and none may be slower than fifty times what
// it takes in a line of letters of the same size.
static void test_segments_of_combining_marks(Fixture *fixture) {
    static const char *const units[] = {"\xCC\x81", "\xE2\x80\x8D", "\xF0\x9F\x8F\xBD", "x"};
    static const ViewCommand commands[] = {
        ViewCommand::MoveWordLeft,   ViewCommand::MoveWordRight,   ViewCommand::MoveLeft,   ViewCommand::MoveRight,
        ViewCommand::DeleteWordLeft, ViewCommand::DeleteWordRight, ViewCommand::DeleteLeft, ViewCommand::DeleteRight,
        ViewCommand::SelectWord,     ViewCommand::MoveUp,          ViewCommand::MoveRowEnd,
    };
    uint64_t slowest_nanoseconds[4] = {};
    for (uint64_t unit_index = 0; unit_index < 4; unit_index += 1) {
        array_clear(&fixture->text);
        text_append(&fixture->text, "first line\nab ");
        uint64_t run_start_offset = fixture->text.count;
        while (fixture->text.count < run_start_offset + 3 * SEGMENT_STRIDE + 100)
            text_append(&fixture->text, units[unit_index]);
        text_append(&fixture->text, " cd\n");
        uint64_t second_run_start_offset = fixture->text.count;
        while (fixture->text.count < second_run_start_offset + SEGMENT_STRIDE - 3)
            text_append(&fixture->text, units[unit_index]);
        text_append(&fixture->text, "\nlast");
        fixture_open(fixture, {fixture->text.items, fixture->text.count});
        fixture->layout.wrap_cell_count = unit_index % 2 == 0 ? 0 : 40;
        model_build_boundaries(&fixture->model);
        // Of a run of letters only the places near its ends and near the segments are tried.
        uint64_t boundary_count = fixture->model.boundaries.count;
        for (uint64_t boundary = 0; boundary < boundary_count; boundary += 1) {
            uint64_t offset = fixture->model.boundaries.items[boundary].offset;
            uint64_t offset_in_run = (offset - minimum(offset, run_start_offset)) % SEGMENT_STRIDE;
            if (unit_index == 3 && offset_in_run > 6 && offset_in_run < SEGMENT_STRIDE - 6 && offset > run_start_offset &&
                offset + 6 < second_run_start_offset) {
                continue;
            }
            for (uint64_t command_index = 0; command_index < sizeof(commands) / sizeof(commands[0]); command_index += 1) {
                fixture->round = boundary;
                model_build_boundaries(&fixture->model);
                model_select_range(&fixture->model, offset, offset);
                view_select_range(&fixture->view, &fixture->document, offset, offset);
                uint64_t undo_record_count = fixture->document.undo_records.count;
                fixture_execute(fixture, commands[command_index], command_index % 2 == 1, 0);
                slowest_nanoseconds[unit_index] = maximum(slowest_nanoseconds[unit_index], fixture->view_nanoseconds);
                if (!fixture_check(fixture)) return;
                if (fixture->document.undo_records.count != undo_record_count) {
                    CHECK(fixture_execute(fixture, ViewCommand::Undo, false, 0) == ViewResult::Ok);
                    if (!fixture_check(fixture)) return;
                }
            }
        }
    }
    printf("  measured: slowest command at a caret beside a segment that is one cluster %.2f us, beside letters %.2f us\n",
           (double)maximum(maximum(slowest_nanoseconds[0], slowest_nanoseconds[1]), slowest_nanoseconds[2]) / 1000.0,
           (double)slowest_nanoseconds[3] / 1000.0);
    if (IS_OPTIMIZED_BUILD && !memory_is_guarded()) {
        for (uint64_t unit_index = 0; unit_index < 3; unit_index += 1) {
            CHECK(slowest_nanoseconds[unit_index] < 50 * maximum<uint64_t>(slowest_nanoseconds[3], 20000));
        }
    }
}

// Timings of the optimized build; printed, and checked only against bounds that are fifty times
// what was measured when this was written.
static void test_measurements(Fixture *fixture) {
    if (!IS_OPTIMIZED_BUILD || memory_is_guarded()) return;
    constexpr uint64_t CARET_COUNT = 10000;
    constexpr uint64_t LINE_SIZE = 40;
    View *view = &fixture->view;
    Document *document = &fixture->document;
    const Layout *layout = &fixture->layout;
    array_clear(&fixture->text);
    for (uint64_t line = 0; line < 100000; line += 1)
        text_append(&fixture->text, "    result = compute(index, offset);   \n");
    Measurement typing_one = {};
    Measurement typing_many = {};
    Measurement moving_down = {};
    Measurement moving_word_right = {};
    Measurement moving_page_down = {};
    Measurement following = {};
    for (uint64_t round = 0; round < 5; round += 1) {
        fixture_close(fixture);
        ASSERT(
            document_create(document, fixture_copy_text(fixture, {fixture->text.items, fixture->text.count}), 0, nullptr));
        view_create(view);
        view_create(&fixture->second_view);
        fixture->layout = {};
        fixture->layout.document = document;
        fixture->layout.tab_width = 4;

        view_select_range(view, document, 50000 * LINE_SIZE + 10, 50000 * LINE_SIZE + 10);
        for (uint64_t index = 0; index < 20; index += 1) {
            measurement_start(&typing_one);
            ViewResult result = view_insert_text(view, document, &fixture->options, string_literal("x"));
            measurement_stop(&typing_one);
            CHECK(result == ViewResult::Ok);
        }

        // The second view holds as many selections and follows what the first one does.
        for (uint64_t line = 0; line < CARET_COUNT; line += 1) {
            uint64_t offset = (line * 7 + 1) * LINE_SIZE + 14;
            if (line * 7 + 1 > 50000) offset += 20;
            view_add_selection(&fixture->second_view, document, offset, offset + 3);
            if (line == 0) view_select_range(view, document, offset, offset);
            if (line != 0) view_add_selection(view, document, offset, offset);
        }
        CHECK(view->selections.count == CARET_COUNT && fixture->second_view.selections.count == CARET_COUNT);
        for (uint64_t index = 0; index < 6; index += 1) {
            measurement_start(&typing_many);
            ViewResult result = view_insert_text(view, document, &fixture->options, string_literal("x"));
            measurement_stop(&typing_many);
            CHECK(result == ViewResult::Ok);
        }

        // As many changes as one document_apply_edits call can make, spread over the selections.
        view_follow_document(&fixture->second_view, document);
        DocumentEdit *edits = arena_allocate_array<DocumentEdit>(&fixture->arena, DOCUMENT_EDITS_PER_CALL_LIMIT);
        ASSERT(edits != nullptr);
        for (uint64_t index = 0; index < DOCUMENT_EDITS_PER_CALL_LIMIT; index += 1) {
            edits[index] = {index * 43 + 7, index % 3 == 0 ? 2u : 0u, string_literal("+")};
        }
        uint64_t change_sequence = document->change_sequence;
        CHECK(document_apply_edits(document, edits, DOCUMENT_EDITS_PER_CALL_LIMIT, view_begin_undo_group(view, document)));
        CHECK(document->change_sequence - change_sequence == DOCUMENT_EDITS_PER_CALL_LIMIT);
        measurement_start(&following);
        view_follow_document(&fixture->second_view, document);
        measurement_stop(&following);
        CHECK(fixture->second_view.selections.count > CARET_COUNT / 2);
        view_follow_document(view, document);
        CHECK(view->selections.count == CARET_COUNT);

        for (uint64_t index = 0; index < 6; index += 1) {
            measurement_start(&moving_down);
            ViewResult result =
                view_execute_command(view, document, layout, &fixture->options, ViewCommand::MoveDown, false, 0);
            measurement_stop(&moving_down);
            CHECK(result == ViewResult::Ok);
        }
        measurement_start(&moving_page_down);
        CHECK(view_execute_command(view, document, layout, &fixture->options, ViewCommand::MovePageDown, false, 50) ==
              ViewResult::Ok);
        measurement_stop(&moving_page_down);
        view_execute_command(view, document, layout, &fixture->options, ViewCommand::MoveLineStart, false, 0);
        for (uint64_t index = 0; index < 6; index += 1) {
            measurement_start(&moving_word_right);
            ViewResult result =
                view_execute_command(view, document, layout, &fixture->options, ViewCommand::MoveWordRight, false, 0);
            measurement_stop(&moving_word_right);
            CHECK(result == ViewResult::Ok);
        }
    }
    printf("  measured: one typed character at 1 caret                     %9.2f us\n",
           measurement_microseconds(&typing_one));
    printf("  measured: one typed character at 10000 carets                %9.2f us\n",
           measurement_microseconds(&typing_many));
    printf("  measured: MoveDown at 10000 carets                           %9.2f us\n",
           measurement_microseconds(&moving_down));
    printf("  measured: MovePageDown by 50 rows at 10000 carets              %9.2f us\n",
           measurement_microseconds(&moving_page_down));
    printf("  measured: MoveWordRight at 10000 carets                      %9.2f us\n",
           measurement_microseconds(&moving_word_right));
    printf("  measured: view_follow_document, 65536 changes, 10000 selections %6.2f us\n",
           measurement_microseconds(&following));
}

int main() {
    static Fixture fixture;
    fixture_create(&fixture);
    uint64_t start_nanoseconds = time_now_nanoseconds();
    test_random_movement(&fixture);
    test_print_time("test_random_movement", &start_nanoseconds);
    test_random_edits(&fixture);
    test_print_time("test_random_edits", &start_nanoseconds);
    test_words_across_segments(&fixture);
    test_print_time("test_words_across_segments", &start_nanoseconds);
    test_follow_document(&fixture);
    test_print_time("test_follow_document", &start_nanoseconds);
    test_follow_without_change_log(&fixture);
    test_print_time("test_follow_without_change_log", &start_nanoseconds);
    test_typing_at_carets_alone(&fixture);
    test_print_time("test_typing_at_carets_alone", &start_nanoseconds);
    test_selection_limit(&fixture);
    test_print_time("test_selection_limit", &start_nanoseconds);
    test_undo_group_at_edit_limit(&fixture);
    test_print_time("test_undo_group_at_edit_limit", &start_nanoseconds);
    test_many_undo_groups(&fixture);
    test_print_time("test_many_undo_groups", &start_nanoseconds);
    test_many_undo_groups_of_many_carets(&fixture);
    test_print_time("test_many_undo_groups_of_many_carets", &start_nanoseconds);
    test_line_commands_over_edit_limit(&fixture);
    test_print_time("test_line_commands_over_edit_limit", &start_nanoseconds);
    test_line_moves_of_many_selections(&fixture);
    test_print_time("test_line_moves_of_many_selections", &start_nanoseconds);
    test_paste_larger_than_scratch(&fixture);
    test_print_time("test_paste_larger_than_scratch", &start_nanoseconds);
    test_select_all_in_huge_line(&fixture);
    test_print_time("test_select_all_in_huge_line", &start_nanoseconds);
    test_movement_in_huge_line(&fixture);
    test_print_time("test_movement_in_huge_line", &start_nanoseconds);
    test_segments_of_combining_marks(&fixture);
    test_print_time("test_segments_of_combining_marks", &start_nanoseconds);
    test_measurements(&fixture);
    test_print_time("test_measurements", &start_nanoseconds);
    fixture_destroy(&fixture);
    return test_finish("view_commands");
}
