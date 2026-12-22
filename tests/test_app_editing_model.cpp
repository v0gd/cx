#include "test_app_editing_model.h"
#include "test_app_editing_texts.h"

#include <CoreFoundation/CoreFoundation.h>

#include "app/editor_area.h"
#include "text/utf8.h"

// Random keys, typed text, pointer selections and pastes go to the application as the events a
// window would deliver and to the model of test_app_editing_model.h; after every event the bytes
// of the document, the selections, the clipboard and what the status line says about the caret
// are the model's, undo and redo return to exactly the states the model kept, and no end of a
// selection lies inside a cluster.

static EditModel model;

struct Random {
    uint64_t state;
};

static uint64_t random_next(Random *random) {
    random->state ^= random->state << 13;
    random->state ^= random->state >> 7;
    random->state ^= random->state << 17;
    return random->state;
}

static uint32_t random_below(Random *random, uint32_t limit) {
    return (uint32_t)((random_next(random) >> 16) % limit);
}

struct RunOptions {
    const char *file_name;
    uint64_t seed;
    uint32_t step_count;
    uint32_t width;
    uint32_t height;
    float scale_factor;
    bool should_wrap_lines;
    bool should_indent_with_spaces;
    uint32_t indent_width;
    uint32_t tab_width;
    bool has_carriage_returns;
};

struct Run {
    RunOptions options;
    Random random;
    uint32_t step;
    char step_text[256];
    bool has_failed;
    uint64_t edit_count;
    uint64_t undo_count;
    uint64_t pointer_count;
    uint64_t paste_count;
    uint64_t selection_count_maximum;
    uint64_t text_size_sum;
    uint64_t check_count;
    EditSelection selections_before[16];
    uint32_t selection_count_before;
};

static Run current_run;

static View *active_view() {
    return &app.tabs[app_active_tab(&app)].view;
}

static Document *active_text() {
    return &app.documents[active_document()].document;
}

static EditorAreaGeometry area_geometry() {
    uint64_t line_count = 1;
    for (uint64_t offset = 0; offset < model.size; offset += 1) line_count += model.text[offset] == '\n';
    return editor_area_geometry(&app.ui.metrics, app.layout.editor_area, line_count, &app.settings);
}

// What the size of the window means to the model: the cells of a row and the rows of a page.
static void model_follow_window() {
    EditorAreaGeometry geometry = area_geometry();
    model.wrap_cell_count = 0;
    if (current_run.options.should_wrap_lines) {
        model.wrap_cell_count = maximum(maximum(geometry.viewport_cell_count, 2u) - 1, WRAP_CELL_COUNT_MINIMUM);
    }
    model.page_row_count = maximum(geometry.viewport_row_count, 1u);
}

static void print_bytes(const char *label, const uint8_t *bytes, uint64_t size, uint64_t around_offset) {
    uint64_t start = around_offset > 24 ? around_offset - 24 : 0;
    uint64_t end = minimum(size, around_offset + 24);
    printf("    %s [%llu, %llu) of %llu:", label, (unsigned long long)start, (unsigned long long)end,
           (unsigned long long)size);
    for (uint64_t offset = start; offset < end; offset += 1)
        printf(offset == around_offset ? " [%02X]" : " %02X", bytes[offset]);
    printf("\n");
}

// The rows of the line at `offset` as the model and as the layout of the application cut them.
static void print_rows_at(uint64_t offset) {
    model_follow_window();
    uint64_t line_start = edit_line_start(&model, offset);
    edit_lay_out_line(&model, line_start);
    printf("    line at %llu, %u cells a row, %u rows a page; rows of the model:", (unsigned long long)line_start,
           model.wrap_cell_count, model.page_row_count);
    for (uint32_t row = 0; row < model.row_count; row += 1) {
        printf(" %llu-%llu", (unsigned long long)model.rows[row].start_offset,
               (unsigned long long)model.rows[row].end_offset);
    }
    Layout layout = {};
    layout.document = active_text();
    layout.wrap_cell_count = model.wrap_cell_count;
    layout.tab_width = current_run.options.tab_width;
    static RowIterator iterator;
    row_iterator_set_at_offset(&iterator, &layout, line_start, false);
    printf("\n    rows of the layout:");
    uint64_t line = iterator.row.position.line;
    do {
        printf(" %llu-%llu", (unsigned long long)iterator.row.start_offset, (unsigned long long)iterator.row.end_offset);
    } while (row_iterator_next(&iterator) && iterator.row.position.line == line);
    printf("\n");
    print_bytes("line", model.text, model.size, line_start);
}

static void fail_step(const char *what) {
    CHECK(false);
    if (current_run.has_failed) return;
    current_run.has_failed = true;
    printf("  %s seed %llu step %u (%s): %s\n", current_run.options.file_name, (unsigned long long)current_run.options.seed,
           current_run.step, current_run.step_text, what);
}

// Compares the application with the model.
static void check_step() {
    if (current_run.has_failed) return;
    const View *view = active_view();
    const Document *document = active_text();
    uint64_t used_size = files.arena.used_size;
    String bytes = document_bytes(document, &files.arena);
    bool is_text_equal = bytes.size == model.size && memcmp(bytes.data, model.text, model.size) == 0;
    if (!is_text_equal) {
        fail_step("the document differs from the model");
        uint64_t offset = 0;
        while (offset < bytes.size && offset < model.size && bytes.data[offset] == model.text[offset]) offset += 1;
        print_bytes("document", bytes.data, bytes.size, offset);
        print_bytes("model   ", model.text, model.size, offset);
    }
    arena_rewind(&files.arena, used_size);
    bool are_selections_equal =
        view->selections.count == model.selection_count && view->main_selection_index == model.main_selection_index;
    for (uint32_t index = 0; index < model.selection_count && are_selections_equal; index += 1) {
        const Selection *selection = &view->selections.items[index];
        are_selections_equal = selection->anchor_offset == model.selections[index].anchor_offset &&
                               selection->caret_offset == model.selections[index].caret_offset;
    }
    if (!are_selections_equal && is_text_equal) {
        fail_step("the selections differ from the model");
        printf("    view (main %u):", view->main_selection_index);
        for (uint64_t index = 0; index < view->selections.count && index < 12; index += 1) {
            printf(" %llu-%llu", (unsigned long long)view->selections.items[index].anchor_offset,
                   (unsigned long long)view->selections.items[index].caret_offset);
        }
        printf("\n    model (main %u):", model.main_selection_index);
        for (uint32_t index = 0; index < model.selection_count && index < 12; index += 1) {
            printf(" %llu-%llu", (unsigned long long)model.selections[index].anchor_offset,
                   (unsigned long long)model.selections[index].caret_offset);
        }
        printf("\n");
        print_bytes("text", model.text, model.size, model.selections[model.main_selection_index].caret_offset);
        for (uint32_t index = 0; index < model.selection_count && index < view->selections.count; index += 1) {
            if (model.selections[index].caret_offset == view->selections.items[index].caret_offset) continue;
            print_rows_at(model.selections[index].caret_offset);
            print_rows_at(view->selections.items[index].caret_offset);
            if (index < current_run.selection_count_before) print_rows_at(current_run.selections_before[index].caret_offset);
            break;
        }
        printf("    before the step:");
        for (uint32_t index = 0; index < current_run.selection_count_before; index += 1) {
            const EditSelection *selection = &current_run.selections_before[index];
            printf(" %llu-%llu", (unsigned long long)selection->anchor_offset, (unsigned long long)selection->caret_offset);
            if (selection->has_preferred_cell) printf(" (cell %u)", selection->preferred_cell);
            if (selection->is_caret_at_row_end) printf(" (row end)");
        }
        printf("\n");
    }
    if (current_run.has_failed) return;
    uint64_t selected_size = 0;
    for (uint32_t index = 0; index < model.selection_count; index += 1) {
        const EditSelection *selection = &model.selections[index];
        bool is_on_boundary = edit_boundary_at_or_before(&model, selection->anchor_offset) == selection->anchor_offset &&
                              edit_boundary_at_or_before(&model, selection->caret_offset) == selection->caret_offset;
        if (!is_on_boundary) fail_step("an end of a selection lies inside a cluster or a line terminator");
        selected_size += edit_selection_end(selection) - edit_selection_start(selection);
    }
    current_run.selection_count_maximum = maximum<uint64_t>(current_run.selection_count_maximum, model.selection_count);
    current_run.text_size_sum += model.size;
    current_run.check_count += 1;

    // The status line: line and column of the main caret, where the column counts clusters.
    uint64_t caret_offset = model.selections[model.main_selection_index].caret_offset;
    uint64_t line_start = edit_line_start(&model, caret_offset);
    uint64_t line = 1;
    for (uint64_t offset = 0; offset < line_start; offset += 1) line += model.text[offset] == '\n';
    uint64_t column = 1;
    for (uint64_t offset = line_start; offset < caret_offset; column += 1) {
        offset += cluster_next(model.text + offset, caret_offset - offset).size;
    }
    char item[STATUS_ITEM_SIZE_LIMIT];
    snprintf(item, sizeof(item), "line %llu, column %llu", (unsigned long long)line, (unsigned long long)column);
    if (!status_has_item(item)) fail_step("the status line does not show the line and column of the model");
    snprintf(item, sizeof(item), "%u selections", model.selection_count);
    if (status_has_item(item) != (model.selection_count > 1)) fail_step("the status line counts other selections");
    snprintf(item, sizeof(item), selected_size == 1 ? "%llu byte selected" : "%llu bytes selected",
             (unsigned long long)selected_size);
    if (status_has_item(item) != (selected_size > 0)) fail_step("the status line counts other selected bytes");
}

static void send_event(const PlatformEvent *event) {
    while (app_event_capacity(&app) == 0 || app.waiting_events.count > 0) app_run_frame(&app, nullptr, 0);
    app_run_frame(&app, event, 1);
    // An event that had to wait is handled by the frames that follow.
    for (uint32_t frame = 0; frame < 8 && (app.waiting_events.count > 0 || app.is_input_held); frame += 1) {
        app_run_frame(&app, nullptr, 0);
    }
    CHECK(app.waiting_events.count == 0 && app.focus == Focus::EditorArea);
}

static void send_key(Command command, bool should_extend_selection) {
    uint32_t binding_count = 0;
    const KeyBinding *bindings = command_key_bindings(&binding_count);
    for (uint32_t index = 0; index < binding_count; index += 1) {
        if (bindings[index].command != command || bindings[index].should_extend_selection != should_extend_selection)
            continue;
        PlatformEvent event = {};
        event.kind = PlatformEventKind::KeyPress;
        event.key = bindings[index].key;
        event.modifiers = bindings[index].modifiers;
        send_event(&event);
        return;
    }
    CHECK(false);
}

static void execute(ViewCommand command, bool should_extend_selection) {
    model_follow_window();
    edit_model_execute(&model, command, should_extend_selection);
    send_key((Command)((uint32_t)command + 1), should_extend_selection);
}

static void type_text(String text) {
    model_follow_window();
    PlatformEvent event = {};
    event.kind = PlatformEventKind::TextInput;
    event.text = text;
    // The frame that takes the event is one frame later than now.
    edit_model_insert_text(&model, text, app_time_nanoseconds(&app) + APP_HEADLESS_FRAME_NANOSECONDS);
    send_event(&event);
}

static bool clipboard_is_model() {
    uint64_t used_size = files.arena.used_size;
    String text = {};
    ClipboardResult result = platform_read_clipboard_text(&files.arena, &text);
    bool is_equal = result == ClipboardResult::Ok && text.size == model.clipboard_size &&
                    memcmp(text.data, model.clipboard, text.size) == 0;
    arena_rewind(&files.arena, used_size);
    return is_equal;
}

static void paste_text(String text) {
    CHECK(platform_write_clipboard_text(text) == ClipboardResult::Ok);
    memcpy(model.clipboard, text.data, text.size);
    model.clipboard_size = text.size;
    edit_model_paste(&model, text);
    send_key(Command::Paste, false);
    current_run.paste_count += 1;
}

// A place in the viewport: the pixel, and the row of the model and the cell the pixel points at.
struct PointerTarget {
    float x;
    float y;
    EditRow row;
    double cell;
};

// The pixel of visible row `row_index` at `cell`. False when it lies outside the viewport.
static bool pointer_target(uint32_t row_index, double cell, PointerTarget *target) {
    model_follow_window();
    const View *view = active_view();
    EditorAreaGeometry geometry = area_geometry();
    Layout layout = {};
    layout.document = active_text();
    layout.wrap_cell_count = model.wrap_cell_count;
    layout.tab_width = current_run.options.tab_width;
    RowPosition top = view_top_row(view, &layout);
    uint64_t line_start = 0;
    for (uint64_t line = 0; line < top.line; line += 1) line_start = edit_line_end(&model, line_start);
    edit_lay_out_line(&model, line_start);
    uint32_t model_row = minimum(top.row, model.row_count - 1);
    for (uint32_t step = 0; step < row_index; step += 1) {
        if (!edit_step_row(&model, true, &model_row)) break;
    }
    float cell_width = app.ui.metrics.cell_width;
    float cell_height = app.ui.metrics.cell_height;
    double scroll_x = model.wrap_cell_count == 0 ? floor((double)view->scroll.first_cell * (double)cell_width + 0.5) : 0.0;
    float top_y = geometry.viewport.y - floorf(view->scroll.top_row_fraction * cell_height + 0.5f);
    float x = (float)((double)geometry.viewport.x + cell * (double)cell_width - scroll_x);
    float y = top_y + ((float)row_index + 0.5f) * cell_height;
    bool is_inside = x >= geometry.viewport.x && x < geometry.viewport.x + geometry.viewport.width - 1.0f &&
                     y >= geometry.viewport.y && y < geometry.viewport.y + geometry.viewport.height - 1.0f;
    if (!is_inside) return false;
    target->x = x;
    target->y = y;
    target->row = model.rows[model_row];
    target->cell = ((double)x - (double)geometry.viewport.x + scroll_x) / (double)cell_width;
    return true;
}

static void send_pointer(PlatformEventKind kind, const PointerTarget *target, uint8_t press_count, uint8_t modifiers) {
    PlatformEvent event = {};
    event.kind = kind;
    event.x = target->x;
    event.y = target->y;
    event.button = PointerButton::Left;
    event.press_count = press_count;
    event.modifiers = modifiers;
    send_event(&event);
}

// Presses up to three times at one place, drags, and releases. A release is a move to its place.
static void use_pointer(Random *random) {
    uint32_t row_count = maximum(model.page_row_count, 2u) - 1;
    uint32_t cell_limit = area_geometry().viewport_cell_count + 4;
    uint32_t row_index = random_below(random, row_count);
    double cell = (double)random_below(random, cell_limit) + (random_below(random, 2) == 0 ? 0.3 : 0.7);
    uint8_t press_count = (uint8_t)(1 + (random_below(random, 3) == 0 ? random_below(random, 3) : 0));
    uint32_t modifier_choice = random_below(random, 6);
    uint8_t modifiers = modifier_choice == 0 ? MODIFIER_SHIFT : (modifier_choice == 1 ? MODIFIER_OPTION : 0);
    PointerTarget target = {};
    if (!pointer_target(row_index, cell, &target)) return;
    send_pointer(PlatformEventKind::PointerMove, &target, 0, 0);
    for (uint8_t count = 1; count <= press_count && !current_run.has_failed; count += 1) {
        if (!pointer_target(row_index, cell, &target)) break;
        if (count > 1) {
            edit_model_move_pointer(&model, &target.row, target.cell);
            send_pointer(PlatformEventKind::PointerRelease, &target, 0, modifiers);
            check_step();
        }
        edit_model_press_pointer(&model, &target.row, target.cell, count, (modifiers & MODIFIER_SHIFT) != 0,
                                 (modifiers & MODIFIER_OPTION) != 0);
        send_pointer(PlatformEventKind::PointerPress, &target, count, modifiers);
        check_step();
    }
    uint32_t move_count = random_below(random, 3);
    for (uint32_t move = 0; move < move_count && !current_run.has_failed; move += 1) {
        row_index = random_below(random, row_count);
        cell = (double)random_below(random, cell_limit) + (random_below(random, 2) == 0 ? 0.3 : 0.7);
        if (!pointer_target(row_index, cell, &target)) continue;
        edit_model_move_pointer(&model, &target.row, target.cell);
        send_pointer(PlatformEventKind::PointerMove, &target, 0, modifiers);
        check_step();
    }
    if (pointer_target(row_index, cell, &target)) edit_model_move_pointer(&model, &target.row, target.cell);
    send_pointer(PlatformEventKind::PointerRelease, &target, 0, modifiers);
    current_run.pointer_count += 1;
}

constexpr uint32_t TEXT_LINE_COUNT = sizeof(TEXT_LINES) / sizeof(TEXT_LINES[0]);
constexpr uint32_t TYPED_TEXT_COUNT = sizeof(TYPED_TEXTS) / sizeof(TYPED_TEXTS[0]);
constexpr uint32_t PASTED_TEXT_COUNT = sizeof(PASTED_TEXTS) / sizeof(PASTED_TEXTS[0]);
constexpr uint64_t RUN_TEXT_SIZE_LIMIT = 5000;
constexpr uint64_t RUN_TEXT_SIZE_MINIMUM = 1500;

static const ViewCommand MOVEMENTS[] = {
    ViewCommand::MoveLeft,     ViewCommand::MoveRight,         ViewCommand::MoveLeft,
    ViewCommand::MoveRight,    ViewCommand::MoveWordLeft,      ViewCommand::MoveWordRight,
    ViewCommand::MoveUp,       ViewCommand::MoveDown,          ViewCommand::MoveUp,
    ViewCommand::MoveDown,     ViewCommand::MovePageUp,        ViewCommand::MovePageDown,
    ViewCommand::MoveRowStart, ViewCommand::MoveRowEnd,        ViewCommand::MoveLineStart,
    ViewCommand::MoveLineEnd,  ViewCommand::MoveDocumentStart, ViewCommand::MoveDocumentEnd,
};
static const ViewCommand SELECTION_COMMANDS[] = {
    ViewCommand::SelectAll,     ViewCommand::SelectLines,   ViewCommand::SelectWord,    ViewCommand::SelectWord,
    ViewCommand::AddCaretAbove, ViewCommand::AddCaretBelow, ViewCommand::AddCaretBelow, ViewCommand::KeepMainSelection,
};
static const ViewCommand DELETE_COMMANDS[] = {
    ViewCommand::DeleteLeft,      ViewCommand::DeleteLeft,       ViewCommand::DeleteLeft,
    ViewCommand::DeleteRight,     ViewCommand::DeleteRight,      ViewCommand::DeleteWordLeft,
    ViewCommand::DeleteWordRight, ViewCommand::DeleteToRowStart, ViewCommand::DeleteToLineEnd,
};
static const ViewCommand LINE_COMMANDS[] = {
    ViewCommand::InsertLineTerminator,
    ViewCommand::InsertLineTerminator,
    ViewCommand::Indent,
    ViewCommand::Indent,
    ViewCommand::Outdent,
    ViewCommand::ToggleLineComment,
    ViewCommand::MoveLinesUp,
    ViewCommand::MoveLinesDown,
    ViewCommand::DuplicateLines,
};

static void set_step_text(const char *what, uint32_t detail) {
    snprintf(current_run.step_text, sizeof(current_run.step_text), "%s %u", what, detail);
}

static void run_step(Random *random) {
    uint32_t choice = random_below(random, 100);
    current_run.selection_count_before = minimum(model.selection_count, 16u);
    memcpy(current_run.selections_before, model.selections, current_run.selection_count_before * sizeof(EditSelection));
    if (model.size > RUN_TEXT_SIZE_LIMIT) {
        // Removes everything behind the main caret, so that the text stays small.
        set_step_text("shorten", 0);
        execute(ViewCommand::KeepMainSelection, false);
        execute(ViewCommand::MoveDocumentEnd, true);
        execute(ViewCommand::DeleteRight, false);
        if (model.size > RUN_TEXT_SIZE_LIMIT) {
            execute(ViewCommand::SelectAll, false);
            execute(ViewCommand::DeleteLeft, false);
        }
    } else if (model.selection_count > 12) {
        set_step_text("keep the main selection", 0);
        execute(ViewCommand::KeepMainSelection, false);
    } else if (model.size < RUN_TEXT_SIZE_MINIMUM) {
        // Brings text back when the commands have removed most of it.
        set_step_text("paste lines", 0);
        uint8_t bytes[4096];
        StringBuilder lines = {bytes, 0, sizeof(bytes), false};
        for (uint32_t line = 0; line < 6; line += 1) {
            string_builder_append(&lines, TEXT_LINES[random_below(random, TEXT_LINE_COUNT)]);
            string_builder_append(&lines, string_literal("\n"));
        }
        model_follow_window();
        execute(ViewCommand::KeepMainSelection, false);
        paste_text(string_builder_string(&lines));
    } else if (choice < 3) {
        // A column of carets.
        uint32_t caret_count = 1 + random_below(random, 5);
        ViewCommand command = random_below(random, 3) == 0 ? ViewCommand::AddCaretAbove : ViewCommand::AddCaretBelow;
        set_step_text("carets", caret_count);
        for (uint32_t count = 0; count < caret_count && !current_run.has_failed; count += 1) {
            execute(command, false);
            check_step();
        }
    } else if (choice < 22 && random_below(random, 4) == 0) {
        // What a programmer types around brackets: a pair and Return between the two, or a closing
        // bracket at the start of a fresh line or behind the indentation of any line.
        static const char *const PAIRS[] = {"{}", "()", "[]"};
        const char *pair = PAIRS[random_below(random, 3)];
        uint32_t kind = random_below(random, 4);
        set_step_text("brackets", kind);
        if (kind == 0) {
            type_text({(const uint8_t *)pair, 1});
            check_step();
            type_text({(const uint8_t *)pair + 1, 1});
            check_step();
            execute(ViewCommand::MoveLeft, false);
            check_step();
            execute(ViewCommand::InsertLineTerminator, false);
        } else {
            if (kind == 1) execute(ViewCommand::InsertLineTerminator, false);
            if (kind == 2) execute(ViewCommand::MoveLineStart, false);
            check_step();
            uint32_t level_count = random_below(random, 3);
            for (uint32_t level = 0; level < level_count && !current_run.has_failed; level += 1) {
                type_text(random_below(random, 3) == 0 ? string_literal("  ") : string_literal("\t"));
                check_step();
            }
            type_text({(const uint8_t *)pair + 1, 1});
        }
        current_run.edit_count += 1;
    } else if (choice < 22) {
        uint32_t index = random_below(random, TYPED_TEXT_COUNT);
        set_step_text("type text", index);
        type_text(TYPED_TEXTS[index]);
        current_run.edit_count += 1;
    } else if (choice < 47) {
        ViewCommand command = MOVEMENTS[random_below(random, sizeof(MOVEMENTS) / sizeof(MOVEMENTS[0]))];
        bool should_extend_selection = random_below(random, 5) < 2;
        set_step_text(should_extend_selection ? "extend, command" : "command", (uint32_t)command);
        execute(command, should_extend_selection);
    } else if (choice < 54) {
        ViewCommand command =
            SELECTION_COMMANDS[random_below(random, sizeof(SELECTION_COMMANDS) / sizeof(SELECTION_COMMANDS[0]))];
        set_step_text("command", (uint32_t)command);
        execute(command, false);
    } else if (choice < 66) {
        ViewCommand command = DELETE_COMMANDS[random_below(random, sizeof(DELETE_COMMANDS) / sizeof(DELETE_COMMANDS[0]))];
        set_step_text("command", (uint32_t)command);
        execute(command, false);
        current_run.edit_count += 1;
    } else if (choice < 76) {
        ViewCommand command = LINE_COMMANDS[random_below(random, sizeof(LINE_COMMANDS) / sizeof(LINE_COMMANDS[0]))];
        set_step_text("command", (uint32_t)command);
        execute(command, false);
        current_run.edit_count += 1;
    } else if (choice < 82) {
        // A few steps back and some of them forward again.
        uint32_t undo_count = 1 + random_below(random, 4);
        uint32_t redo_count = random_below(random, undo_count + 1);
        set_step_text("undo and redo", undo_count * 10 + redo_count);
        for (uint32_t count = 0; count < undo_count && !current_run.has_failed; count += 1) {
            execute(ViewCommand::Undo, false);
            check_step();
        }
        for (uint32_t count = 0; count < redo_count && !current_run.has_failed; count += 1) {
            execute(ViewCommand::Redo, false);
            check_step();
        }
        current_run.undo_count += undo_count + redo_count;
    } else if (choice < 85) {
        set_step_text("copy", 0);
        model_follow_window();
        edit_model_copy(&model);
        send_key(Command::Copy, false);
        if (!clipboard_is_model()) fail_step("the clipboard differs from the model after a copy");
    } else if (choice < 87) {
        set_step_text("cut", 0);
        model_follow_window();
        edit_model_cut(&model);
        send_key(Command::Cut, false);
        if (!clipboard_is_model()) fail_step("the clipboard differs from the model after a cut");
    } else if (choice < 91) {
        uint32_t kind = random_below(random, 5);
        model_follow_window();
        if (kind == 0 && model.clipboard_size > 0 && model.clipboard_size < 400) {
            set_step_text("paste what was copied", 0);
            uint64_t used_size = files.arena.used_size;
            uint8_t *bytes = arena_allocate(&files.arena, model.clipboard_size, 1);
            memcpy(bytes, model.clipboard, model.clipboard_size);
            paste_text({bytes, model.clipboard_size});
            arena_rewind(&files.arena, used_size);
        } else if (kind == 1) {
            uint32_t index = random_below(random, TEXT_LINE_COUNT);
            set_step_text("paste line", index);
            paste_text(TEXT_LINES[index]);
        } else if (kind == 2 && model.selection_count > 1) {
            // As many lines as there are selections: each selection gets one.
            set_step_text("paste a line per selection", model.selection_count);
            uint8_t bytes[EDIT_MODEL_SELECTION_CAPACITY * 4];
            uint64_t size = 0;
            for (uint32_t index = 0; index < model.selection_count; index += 1) {
                bytes[size] = (uint8_t)('a' + index % 26);
                bytes[size + 1] = index % 3 == 0 ? '\r' : '\n';
                size += 2;
            }
            paste_text({bytes, random_below(random, 2) == 0 ? size : size - 1});
        } else {
            uint32_t index = random_below(random, PASTED_TEXT_COUNT + TYPED_TEXT_COUNT);
            set_step_text("paste text", index);
            paste_text(index < PASTED_TEXT_COUNT ? PASTED_TEXTS[index] : TYPED_TEXTS[index - PASTED_TEXT_COUNT]);
        }
        current_run.edit_count += 1;
    } else if (choice < 98) {
        set_step_text("pointer", 0);
        use_pointer(random);
    } else {
        set_step_text("wait", 0);
        app_run_until_idle(&app);
    }
    check_step();
}

static void run_model(RunOptions options) {
    current_run = {};
    current_run.options = options;
    current_run.random = {options.seed * 0x9E3779B97F4A7C15ull + 1};
    Random *random = &current_run.random;
    uint64_t used_size = files.arena.used_size;

    StringBuilder settings = string_builder_create(1024, &files.arena);
    string_builder_append(&settings, string_literal("detect_indentation = false\nrestore_session = false\nwrap_lines = "));
    string_builder_append(&settings, options.should_wrap_lines ? string_literal("true") : string_literal("false"));
    string_builder_append(&settings, string_literal("\nindent_with_spaces = "));
    string_builder_append(&settings, options.should_indent_with_spaces ? string_literal("true") : string_literal("false"));
    string_builder_append(&settings, string_literal("\nindent_width = "));
    string_builder_append_uint64(&settings, options.indent_width);
    string_builder_append(&settings, string_literal("\ntab_width = "));
    string_builder_append_uint64(&settings, options.tab_width);
    string_builder_append(&settings, string_literal("\n"));
    String settings_directory = {};
    CHECK(user_directory_path(UserDirectory::Settings, &files.arena, &settings_directory) == FileResult::Ok);
    CHECK(string_starts_with(settings_directory, files.user_directory));
    CHECK(file_write_all(join(settings_directory, "settings"), string_builder_string(&settings)) == FileResult::Ok);

    String terminator = options.has_carriage_returns ? string_literal("\r\n") : string_literal("\n");
    StringBuilder text = string_builder_create(1 << 16, &files.arena);
    uint32_t line_count = 12 + random_below(random, 30);
    for (uint32_t line = 0; line < line_count; line += 1) {
        string_builder_append(&text, TEXT_LINES[random_below(random, TEXT_LINE_COUNT)]);
        if (line + 1 < line_count || random_below(random, 2) == 0) string_builder_append(&text, terminator);
    }
    String path = test_path(&files, options.file_name);
    CHECK(test_file_write(path, string_builder_string(&text)));

    edit_model_create(&model, string_builder_string(&text));
    model.line_terminator = terminator;
    model.indent_width = options.indent_width;
    model.should_indent_with_spaces = options.should_indent_with_spaces;
    model.tab_width = options.tab_width;
    String name = string_from_c_string(options.file_name);
    if (string_ends_with(name, string_literal(".cpp"))) {
        model.line_comment_prefix = string_literal("//");
        model.indent_increasing_characters = string_literal("{[(");
    } else if (string_ends_with(name, string_literal(".py"))) {
        model.line_comment_prefix = string_literal("#");
        model.indent_increasing_characters = string_literal("{[(:");
    }

    app_begin(options.width, options.height, options.scale_factor, &path, 1);
    CHECK(active_document() != INVALID_INDEX && app.documents[active_document()].is_loaded);
    CHECK(app.focus == Focus::EditorArea && app.settings.should_wrap_lines == options.should_wrap_lines);
    CHECK(status_has_item(options.has_carriage_returns ? "CRLF" : "LF"));
    model_follow_window();
    check_step();
    for (current_run.step = 0; current_run.step < options.step_count && !current_run.has_failed; current_run.step += 1) {
        run_step(random);
    }
    // Everything back, then everything again: the first and the last state of the run.
    if (!current_run.has_failed) {
        set_step_text("undo everything", model.applied_group_count);
        while (model.applied_group_count > 0 && !current_run.has_failed) {
            execute(ViewCommand::Undo, false);
            check_step();
        }
        CHECK(model.size == text.size && memcmp(model.text, text.data, text.size) == 0);
        set_step_text("redo everything", model.group_count);
        while (model.applied_group_count < model.group_count && !current_run.has_failed) {
            execute(ViewCommand::Redo, false);
            check_step();
        }
    }
    // The brackets do something in source code and nothing in plain text.
    bool is_plain_text = model.indent_increasing_characters.size == 0;
    if (!current_run.has_failed) {
        CHECK(is_plain_text ? model.outdenting_bracket_count == 0 : model.outdenting_bracket_count >= 10);
        CHECK(is_plain_text ? model.opened_bracket_pair_count == 0 : model.opened_bracket_pair_count >= 10);
    }
    printf("  %s seed %llu%s%s: %u steps, %llu edits, %llu undo steps, %llu pointer selections, %llu pastes, "
           "%llu closing brackets that took a level along, %llu pairs of brackets opened by a line terminator, "
           "at most %llu selections, %u undo groups, %llu bytes on average\n",
           options.file_name, (unsigned long long)options.seed, options.should_wrap_lines ? ", soft wrap" : "",
           options.has_carriage_returns ? ", CRLF" : "", current_run.step, (unsigned long long)current_run.edit_count,
           (unsigned long long)current_run.undo_count, (unsigned long long)current_run.pointer_count,
           (unsigned long long)current_run.paste_count, (unsigned long long)model.outdenting_bracket_count,
           (unsigned long long)model.opened_bracket_pair_count, (unsigned long long)current_run.selection_count_maximum,
           model.group_count,
           (unsigned long long)(current_run.text_size_sum / maximum<uint64_t>(current_run.check_count, 1)));
    app_end();
    edit_model_destroy(&model);
    arena_rewind(&files.arena, used_size);
}

// The system as a second judge of where a caret may stand: the composed character sequences of
// CoreFoundation against the clusters of the editor, over the lines of the tests and over typed
// pieces put together at random. The two differ only where the editor means to:
//   - it ends a cluster in front of and behind a code point it shows as an escape (a joiner that
//     joins no pictographs, a variation selector behind a character that is no emoji, a control
//     code, a noncharacter), and behind a tab character, where the system attaches what follows;
//   - it ends a cluster at CLUSTER_SIZE_LIMIT bytes;
//   - it ends a cluster behind a joiner that is followed by no pictograph and behind a virama that
//     is followed by no consonant of its script (UAX #29, rules GB11 and GB9c), where the system
//     attaches whatever follows;
//   - it keeps U+0E33 and U+0EB3 with the consonant in front of them, as UAX #29 does for a
//     spacing mark, where the system begins a sequence;
//   - it pairs regional indicators from the start of their run, where the system pairs one with
//     the one in front of it wherever it is asked.
static void check_cluster_edges_against_system(String text) {
    constexpr uint64_t TEXT_CAPACITY = 4096;
    static CFIndex unit_at[TEXT_CAPACITY + 1];
    static bool is_editor_edge[TEXT_CAPACITY + 1];
    static bool is_system_edge[TEXT_CAPACITY + 1];
    CFStringRef string = CFStringCreateWithBytes(nullptr, text.data, (CFIndex)text.size, kCFStringEncodingUTF8, false);
    CHECK(string != nullptr && text.size <= TEXT_CAPACITY);
    if (string == nullptr || text.size > TEXT_CAPACITY) return;
    CFIndex unit_count = 0;
    for (uint64_t offset = 0; offset < text.size;) {
        DecodedCodePoint decoded = utf8_decode(text.data + offset, text.size - offset);
        unit_at[offset] = unit_count;
        unit_count += decoded.code_point >= 0x10000 ? 2 : 1;
        offset += decoded.size;
    }
    CHECK(unit_count == CFStringGetLength(string));
    memset(is_editor_edge, 0, sizeof(is_editor_edge));
    memset(is_system_edge, 0, sizeof(is_system_edge));
    for (CFIndex unit = 0; unit < unit_count; unit += 1) {
        is_system_edge[unit] = CFStringGetRangeOfComposedCharactersAtIndex(string, unit).location == unit;
    }
    Cluster previous = {};
    for (uint64_t offset = 0; offset < text.size;) {
        Cluster cluster = cluster_next(text.data + offset, text.size - offset);
        is_editor_edge[unit_at[offset]] = true;
        if (offset > 0 && !is_system_edge[unit_at[offset]]) {
            uint32_t joiner = offset >= 3 ? utf8_decode(text.data + offset - 3, 3).code_point : 0;
            bool is_meant = cluster.kind != ClusterKind::Text || previous.kind != ClusterKind::Text || joiner == 0x200D ||
                            joiner == 0x094D ||
                            previous.size + utf8_decode(text.data + offset, text.size - offset).size > CLUSTER_SIZE_LIMIT;
            CHECK(is_meant);
            if (!is_meant) {
                printf("  a cluster of U+%04X ends inside a composed character sequence, in front of U+%04X\n",
                       previous.code_point, utf8_decode(text.data + offset, text.size - offset).code_point);
            }
        }
        previous = cluster;
        offset += cluster.size;
    }
    for (uint64_t offset = 0; offset < text.size;) {
        DecodedCodePoint decoded = utf8_decode(text.data + offset, text.size - offset);
        if (is_system_edge[unit_at[offset]] && !is_editor_edge[unit_at[offset]]) {
            uint64_t back = offset - 1;
            while (back > 0 && (text.data[back] & 0xC0) == 0x80) back -= 1;
            uint32_t code_point_before = utf8_decode(text.data + back, text.size - back).code_point;
            bool are_regional_indicators = decoded.code_point >= 0x1F1E6 && decoded.code_point <= 0x1F1FF &&
                                           code_point_before >= 0x1F1E6 && code_point_before <= 0x1F1FF;
            bool is_meant = decoded.code_point == 0x0E33 || decoded.code_point == 0x0EB3 || are_regional_indicators;
            CHECK(is_meant);
            if (!is_meant) {
                printf("  a composed character sequence starts inside a cluster, at U+%04X behind U+%04X\n",
                       decoded.code_point, code_point_before);
            }
        }
        offset += decoded.size;
    }
    CFRelease(string);
}

static void test_cluster_edges_against_system() {
    for (uint32_t line = 0; line < TEXT_LINE_COUNT; line += 1) {
        if (utf8_is_valid(TEXT_LINES[line])) check_cluster_edges_against_system(TEXT_LINES[line]);
    }
    Random random = {0x5EED};
    for (uint32_t round = 0; round < 20000; round += 1) {
        uint8_t bytes[256];
        StringBuilder text = {bytes, 0, sizeof(bytes), false};
        for (uint32_t piece = 0; piece < 6; piece += 1) {
            String typed = TYPED_TEXTS[random_below(&random, TYPED_TEXT_COUNT)];
            if (!string_equals(typed, string_literal("\n"))) string_builder_append(&text, typed);
        }
        check_cluster_edges_against_system(string_builder_string(&text));
    }
}

int32_t main() {
    app_tests_begin();
    test_cluster_edges_against_system();
    bool is_soak = getenv("CX_SOAK") != nullptr;
    uint32_t step_count = is_soak ? 20000 : 1200;
    uint32_t round_count = is_soak ? 8 : 1;
    for (uint32_t round = 0; round < round_count; round += 1) {
        uint64_t seed = (uint64_t)round * 100;
        run_model({"plain.txt", seed + 1, step_count, 1300, 700, 1.0f, false, true, 4, 4, false});
        run_model({"wrapped.txt", seed + 2, step_count, 700, 500, 1.0f, true, true, 4, 4, false});
        run_model({"source.cpp", seed + 3, step_count, 1000, 600, 2.0f, false, false, 4, 8, false});
        run_model({"script.py", seed + 4, step_count, 900, 620, 2.0f, true, true, 2, 3, true});
        run_model({"narrow.cpp", seed + 5, step_count, 560, 400, 1.0f, true, false, 8, 2, true});
        run_model({"wide.txt", seed + 6, step_count, 1600, 300, 1.0f, false, true, 8, 16, true});
    }
    test_files_end(&files);
    return test_finish("app editing model");
}
