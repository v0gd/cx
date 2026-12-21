#include "app/question.h"

#include <math.h>

#include "app/app.h"
#include "text/unicode.h"
#include "text/utf8.h"

constexpr uint32_t QUESTION_TEXT_CELL_MINIMUM = 16;

Rectangle app_popup_rectangle(const App *app, uint32_t cell_count, uint32_t row_count) {
    const UiMetrics *metrics = &app->ui.metrics;
    Rectangle window = app->layout.window;
    float width = (float)cell_count * metrics->cell_width + 2.0f * (metrics->border + metrics->padding_x);
    float height = (float)row_count * metrics->row_height + 2.0f * (metrics->border + floorf(metrics->row_height / 2.0f));
    width = minimum(width, window.width);
    height = minimum(height, window.height);
    float x = floorf(window.x + (window.width - width) / 2.0f);
    float y = floorf(window.y + maximum(window.height / 3.0f - height / 2.0f, app->layout.title_strip.height));
    y = minimum(y, window.y + window.height - height);
    return {x, y, width, height};
}

static uint32_t question_copy(uint8_t *bytes, uint32_t capacity, String text) {
    uint64_t size = minimum<uint64_t>(text.size, capacity);
    size = utf8_step_start(text, size);
    if (size > 0) memcpy(bytes, text.data, size);
    return (uint32_t)size;
}

bool question_open(App *app, const QuestionOptions *options) {
    Question *question = &app->question;
    if (question->is_open || question->has_answer) return false;
    ASSERT(options->button_count >= 1 && options->button_count <= QUESTION_BUTTON_LIMIT);
    ASSERT(options->default_button_index < options->button_count && options->owner != QuestionOwner::None);
    editing_end_composition(app);
    *question = {};
    question->is_open = true;
    question->owner = options->owner;
    question->topic = options->topic;
    question->text_size = question_copy(question->text, QUESTION_TEXT_SIZE_LIMIT, options->text);
    for (uint32_t index = 0; index < options->button_count; index += 1) {
        question->button_label_sizes[index] =
            question_copy(question->button_labels[index], QUESTION_LABEL_SIZE_LIMIT, options->button_labels[index]);
    }
    question->button_count = options->button_count;
    question->default_button_index = options->default_button_index;
    question->focus_before = app->focus;
    app->focus = Focus::Question;
    app->is_draw_needed = true;
    return true;
}

static void question_set_answer(App *app, uint32_t button_index) {
    Question *question = &app->question;
    question->is_open = false;
    question->has_answer = true;
    question->answer_button_index = button_index;
    if (app->focus == Focus::Question) app->focus = question->focus_before;
    app->is_draw_needed = true;
}

bool question_take_answer(App *app, QuestionOwner owner, uint32_t *topic, uint32_t *button_index) {
    Question *question = &app->question;
    if (!question->has_answer || question->owner != owner) return false;
    question->has_answer = false;
    *topic = question->topic;
    *button_index = question->answer_button_index;
    return true;
}

void question_close(App *app, QuestionOwner owner) {
    Question *question = &app->question;
    if (question->owner != owner || (!question->is_open && !question->has_answer)) return;
    if (question->is_open && app->focus == Focus::Question) app->focus = question->focus_before;
    question->is_open = false;
    question->has_answer = false;
    app->is_draw_needed = true;
}

uint32_t question_open_topic(const App *app, QuestionOwner owner) {
    const Question *question = &app->question;
    return question->is_open && question->owner == owner ? question->topic : INVALID_INDEX;
}

static String question_button_label(const Question *question, uint32_t button_index) {
    return {question->button_labels[button_index], question->button_label_sizes[button_index]};
}

static void question_answer_letter(App *app, uint8_t letter) {
    const Question *question = &app->question;
    for (uint32_t index = 0; index < question->button_count; index += 1) {
        String label = question_button_label(question, index);
        if (label.size == 0 || ascii_to_lower(label.data[0]) != ascii_to_lower(letter)) continue;
        question_set_answer(app, index);
        return;
    }
}

bool question_handle_key(App *app, const PlatformEvent *event) {
    const Question *question = &app->question;
    if (!question->is_open) return false;
    if (event->kind == PlatformEventKind::KeyPress) {
        bool is_plain = (event->modifiers & (MODIFIER_COMMAND | MODIFIER_CONTROL | MODIFIER_OPTION)) == 0;
        if (event->key == Key::Return && is_plain) {
            question_set_answer(app, question->default_button_index);
        } else if (event->key == Key::Escape && is_plain) {
            question_set_answer(app, question->button_count - 1);
        } else if (event->key >= Key::A && event->key <= Key::Z && is_plain) {
            question_answer_letter(app, (uint8_t)('a' + ((uint32_t)event->key - (uint32_t)Key::A)));
        }
    } else if (event->kind == PlatformEventKind::TextInput && event->text.size == 1) {
        question_answer_letter(app, event->text.data[0]);
    }
    return true;
}

bool question_answer(App *app, String label) {
    const Question *question = &app->question;
    if (!question->is_open) return false;
    for (uint32_t index = 0; index < question->button_count; index += 1) {
        if (!string_equals(question_button_label(question, index), label)) continue;
        question_set_answer(app, index);
        return true;
    }
    return false;
}

// Cuts `text` into rows of at most `cell_limit` cells: at the last space that fits, or inside a
// word that is longer than a row. Returns the number of rows written, at most `row_capacity`;
// what does not fit into them is left out.
static uint32_t question_wrap_text(String text, uint32_t cell_limit, String *rows, uint32_t row_capacity) {
    uint32_t row_count = 0;
    uint64_t offset = 0;
    while (offset < text.size && row_count < row_capacity) {
        uint64_t row_start = offset;
        uint64_t last_space = INVALID_OFFSET;
        uint32_t cell = 0;
        while (offset < text.size) {
            Cluster cluster = cluster_next(text.data + offset, text.size - offset);
            uint32_t cell_count = maximum<uint32_t>(cluster.cell_count, 1);
            if (cell + cell_count > cell_limit) break;
            if (text.data[offset] == ' ') last_space = offset;
            cell += cell_count;
            offset += cluster.size;
        }
        uint64_t row_end = offset;
        if (offset < text.size && text.data[offset] == ' ') {
            offset += 1;
        } else if (offset < text.size && last_space != INVALID_OFFSET && last_space > row_start) {
            row_end = last_space;
            offset = last_space + 1;
        } else if (offset == row_start) {
            // A cluster wider than the row: it gets a row of its own and is clipped.
            offset += cluster_next(text.data + offset, text.size - offset).size;
            row_end = offset;
        }
        rows[row_count] = string_slice(text, row_start, row_end);
        row_count += 1;
    }
    return row_count;
}

void question_draw(App *app, Rectangle window) {
    Question *question = &app->question;
    if (!question->is_open) return;
    Ui *ui = &app->ui;
    const UiMetrics *metrics = &ui->metrics;

    float buttons_width = 0.0f;
    for (uint32_t index = 0; index < question->button_count; index += 1) {
        buttons_width += ui_button_width(ui, question_button_label(question, index));
        if (index > 0) buttons_width += metrics->cell_width;
    }
    float frame_width = 2.0f * (metrics->border + metrics->padding_x);
    float room_cell_count = floorf((window.width - frame_width) / metrics->cell_width) - 4.0f;
    uint32_t cell_limit =
        (uint32_t)clamp(room_cell_count, (float)QUESTION_TEXT_CELL_MINIMUM, (float)QUESTION_TEXT_CELL_LIMIT);
    String rows[QUESTION_TEXT_ROW_LIMIT];
    uint32_t row_count =
        question_wrap_text({question->text, question->text_size}, cell_limit, rows, QUESTION_TEXT_ROW_LIMIT);
    uint32_t widest_cell_count = 0;
    for (uint32_t index = 0; index < row_count; index += 1) {
        widest_cell_count = maximum(widest_cell_count, text_cell_count(rows[index]));
    }
    uint32_t cell_count = maximum(widest_cell_count, (uint32_t)ceilf(buttons_width / metrics->cell_width));
    Rectangle popup = app_popup_rectangle(app, cell_count, row_count + 2);

    // What the question covers steps back, so that the popup is what is looked at.
    Color veil = app->theme.colors[(uint32_t)ThemeColor::EditorBackground];
    veil.alpha = 128;
    draw_list_add_rectangle(ui->draw_list, window, veil);
    ui_popup_begin(ui, ui_id(string_literal("question"), 0), popup);
    float x = popup.x + metrics->border + metrics->padding_x;
    float y = popup.y + metrics->border + floorf(metrics->row_height / 2.0f);
    for (uint32_t index = 0; index < row_count; index += 1) {
        ui_text(ui, x, y + metrics->padding_y, rows[index], ThemeColor::Text, FontStyle::Regular, cell_limit);
        y += metrics->row_height;
    }
    y += metrics->row_height;
    float button_x = popup.x + popup.width - metrics->border - metrics->padding_x - buttons_width;
    uint32_t pressed_button_index = INVALID_INDEX;
    for (uint32_t index = 0; index < question->button_count; index += 1) {
        String label = question_button_label(question, index);
        float width = ui_button_width(ui, label);
        UiButtonOptions options = {};
        options.is_active = index == question->default_button_index;
        if (ui_button(ui, ui_id(string_literal("question button"), index), {button_x, y, width, metrics->row_height}, label,
                      options)) {
            pressed_button_index = index;
        }
        button_x += width + metrics->cell_width;
    }
    ui_popup_end(ui);
    if (pressed_button_index != INVALID_INDEX) question_set_answer(app, pressed_button_index);
}
