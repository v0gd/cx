#include "app/ui.h"

#include <math.h>

#include "base/string.h"
#include "text/unicode.h"
#include "text/utf8.h"

// Pixels. Every scroll delta and every sum of them is held within it, so that neither an absurd
// event nor many of them make a sum that is not a number.
constexpr float UI_SCROLL_DELTA_LIMIT = 1.0e9f;

UiMetrics ui_metrics(const GlyphAtlas *atlas) {
    UiMetrics metrics = {};
    metrics.cell_width = atlas->cell_width;
    metrics.cell_height = atlas->cell_height;
    metrics.border = maximum(atlas->stroke_thickness, 1.0f);
    metrics.padding_x = atlas->cell_width;
    // A fifth of the cell, and always room for the border and one pixel of air.
    metrics.padding_y = maximum(floorf(atlas->cell_height * 0.2f + 0.5f), metrics.border + 1.0f);
    metrics.row_height = atlas->cell_height + 2.0f * metrics.padding_y;
    return metrics;
}

uint64_t ui_id(String name, uint64_t index) {
    uint64_t id = hash_uint64(hash_bytes(name.data, name.size) ^ hash_uint64(index + 0x9E3779B97F4A7C15ull));
    return id != 0 ? id : 1;
}

void ui_create(Ui *ui) {
    *ui = {};
    ui->items = array_create<UiItem>(UI_ITEM_LIMIT);
    ui->previous_items = array_create<UiItem>(UI_ITEM_LIMIT);
}

void ui_destroy(Ui *ui) {
    array_destroy(&ui->items);
    array_destroy(&ui->previous_items);
    *ui = {};
}

static Rectangle ui_clip(const Ui *ui) {
    const DrawList *list = ui->draw_list;
    if (list == nullptr) return {};
    if (list->clip_depth > 0) return list->clip_stack[list->clip_depth - 1];
    return {0.0f, 0.0f, list->width, list->height};
}

static Color ui_color(const Ui *ui, ThemeColor color) {
    return ui->theme->colors[(uint32_t)color < (uint32_t)ThemeColor::Count ? (uint32_t)color : 0];
}

static uint64_t ui_topmost_item_id(const Array<UiItem> *items, float x, float y, bool is_scrollable_only) {
    for (uint64_t index = items->count; index > 0; index -= 1) {
        const UiItem *item = &items->items[index - 1];
        if (is_scrollable_only && !item->is_scrollable) continue;
        if (rectangle_contains(item->rectangle, x, y)) return item->id;
    }
    return 0;
}

static uint64_t ui_hovered_item_id(const Ui *ui, const Array<UiItem> *items) {
    if (!ui->is_pointer_inside) return 0;
    uint64_t topmost_item_id = ui_topmost_item_id(items, ui->pointer_x, ui->pointer_y, false);
    if (ui->pressed_item_id != 0 && topmost_item_id != ui->pressed_item_id) return 0;
    return topmost_item_id;
}

void ui_begin_frame(Ui *ui, DrawList *draw_list, GlyphAtlas *atlas, const Theme *theme) {
    ui->draw_list = draw_list;
    ui->atlas = atlas;
    ui->theme = theme;
    ui->metrics = ui_metrics(atlas);
    Array<UiItem> items = ui->items;
    ui->items = ui->previous_items;
    ui->previous_items = items;
    array_clear(&ui->items);
    ui->pointer_event_count = 0;
    ui->scroll_target_count = 0;
    ui->pointer_shape = PointerShape::Arrow;
    ui->text_input_rectangle = {};
    ui->needs_another_frame = false;
}

void ui_end_frame(Ui *ui) {
    uint64_t hovered_item_id = ui_hovered_item_id(ui, &ui->items);
    ui->needs_another_frame = hovered_item_id != ui->hovered_item_id;
    ui->hovered_item_id = hovered_item_id;
    if (!ui->has_pressed_scroll_fraction) ui->pressed_scroll_fraction = (double)NAN;
}

// Room for one more event: at the limit the oldest Move gives way. False when there is none.
static bool ui_make_room_for_pointer_event(Ui *ui) {
    if (ui->pointer_event_count < UI_POINTER_EVENT_LIMIT) return true;
    for (uint32_t index = 0; index < ui->pointer_event_count; index += 1) {
        if (ui->pointer_events[index].kind != UiPointerEventKind::Move) continue;
        memmove(&ui->pointer_events[index], &ui->pointer_events[index + 1],
                (ui->pointer_event_count - index - 1) * sizeof(UiPointerEvent));
        ui->pointer_event_count -= 1;
        return true;
    }
    return false;
}

static bool ui_handle_pointer_event(Ui *ui, const PlatformEvent *event) {
    UiPointerEvent pointer_event = {};
    pointer_event.kind = event->kind == PlatformEventKind::PointerPress     ? UiPointerEventKind::Press
                         : event->kind == PlatformEventKind::PointerRelease ? UiPointerEventKind::Release
                                                                            : UiPointerEventKind::Move;
    bool is_move = pointer_event.kind == UiPointerEventKind::Move;
    bool is_replacing_last_move = false;
    bool is_recorded = true;
    if (is_move && ui->pointer_event_count == UI_POINTER_EVENT_LIMIT) {
        is_replacing_last_move = ui->pointer_events[ui->pointer_event_count - 1].kind == UiPointerEventKind::Move;
        if (!is_replacing_last_move) is_recorded = ui_make_room_for_pointer_event(ui);
    } else if (!ui_make_room_for_pointer_event(ui)) {
        return false;
    }

    // A position that is not a number says nothing: the pointer stays where it was.
    float x = event->x == event->x ? event->x : ui->pointer_x;
    float y = event->y == event->y ? event->y : ui->pointer_y;
    ui->pointer_x = x;
    ui->pointer_y = y;
    ui->is_pointer_inside = true;
    uint64_t topmost_item_id = ui_topmost_item_id(&ui->previous_items, x, y, false);
    bool is_left_button = !is_move && event->button == PointerButton::Left;

    pointer_event.button = is_move ? PointerButton::Left : event->button;
    pointer_event.modifiers = event->modifiers;
    pointer_event.x = x;
    pointer_event.y = y;
    pointer_event.item_id = ui->pressed_item_id != 0 ? ui->pressed_item_id : topmost_item_id;
    if (pointer_event.kind == UiPointerEventKind::Press) {
        pointer_event.press_count = maximum<uint8_t>(event->press_count, 1);
        if (is_left_button) {
            pointer_event.item_id = topmost_item_id;
            ui->pressed_item_id = topmost_item_id;
            ui->pressed_press_count = pointer_event.press_count;
            ui->has_pressed_scroll_fraction = false;
        }
    } else if (pointer_event.kind == UiPointerEventKind::Release && is_left_button) {
        pointer_event.item_id = ui->pressed_item_id;
        pointer_event.press_count = ui->pressed_press_count;
        ui->pressed_item_id = 0;
        ui->pressed_press_count = 0;
    }
    pointer_event.is_over_item = pointer_event.item_id != 0 && pointer_event.item_id == topmost_item_id;
    ui->hovered_item_id = ui->pressed_item_id != 0 && topmost_item_id != ui->pressed_item_id ? 0 : topmost_item_id;

    if (is_replacing_last_move) {
        ui->pointer_events[ui->pointer_event_count - 1] = pointer_event;
    } else if (is_recorded) {
        ui->pointer_events[ui->pointer_event_count] = pointer_event;
        ui->pointer_event_count += 1;
    }
    return true;
}

// The held item gets the release it may never see otherwise, as one that is not over it.
static bool ui_release_pressed_item(Ui *ui) {
    if (!ui_make_room_for_pointer_event(ui)) return false;
    UiPointerEvent *pointer_event = &ui->pointer_events[ui->pointer_event_count];
    ui->pointer_event_count += 1;
    *pointer_event = {};
    pointer_event->kind = UiPointerEventKind::Release;
    pointer_event->button = PointerButton::Left;
    pointer_event->press_count = ui->pressed_press_count;
    pointer_event->item_id = ui->pressed_item_id;
    pointer_event->x = ui->pointer_x;
    pointer_event->y = ui->pointer_y;
    ui->pressed_item_id = 0;
    ui->pressed_press_count = 0;
    ui->hovered_item_id = ui_hovered_item_id(ui, &ui->previous_items);
    return true;
}

static float scroll_delta_sanitize(float delta, float scale) {
    float scaled = delta * scale;
    if (!(scaled == scaled)) return 0.0f;
    return clamp(scaled, -UI_SCROLL_DELTA_LIMIT, UI_SCROLL_DELTA_LIMIT);
}

// Turns the deltas of an event of the scroll gesture into what the event scrolls by (ui_handle_event).
static void ui_keep_scroll_gesture_to_axis(Ui *ui, float *delta_x, float *delta_y) {
    if (ui->scroll_gesture_axis == UiScrollAxis::Undecided) {
        ui->scroll_gesture_delta_x =
            clamp(ui->scroll_gesture_delta_x + *delta_x, -UI_SCROLL_DELTA_LIMIT, UI_SCROLL_DELTA_LIMIT);
        ui->scroll_gesture_delta_y =
            clamp(ui->scroll_gesture_delta_y + *delta_y, -UI_SCROLL_DELTA_LIMIT, UI_SCROLL_DELTA_LIMIT);
        float distance_x = fabsf(ui->scroll_gesture_delta_x);
        float distance_y = fabsf(ui->scroll_gesture_delta_y);
        float scale_factor = ui->atlas != nullptr && ui->atlas->scale_factor > 0.0f ? ui->atlas->scale_factor : 1.0f;
        if (maximum(distance_x, distance_y) >= UI_SCROLL_AXIS_DISTANCE * scale_factor) {
            ui->scroll_gesture_axis = distance_x > distance_y ? UiScrollAxis::Horizontal : UiScrollAxis::Vertical;
            *delta_x = ui->scroll_gesture_delta_x;
        }
    }
    if (ui->scroll_gesture_axis == UiScrollAxis::Horizontal) {
        *delta_y = 0.0f;
    } else {
        *delta_x = 0.0f;
    }
}

static void ui_handle_scroll(Ui *ui, const PlatformEvent *event) {
    uint64_t item_id = 0;
    bool is_continuing_gesture = event->scroll_phase == ScrollPhase::Continue || event->scroll_phase == ScrollPhase::End ||
                                 event->scroll_phase == ScrollPhase::Momentum;
    if (is_continuing_gesture) {
        item_id = ui->scroll_gesture_item_id;
    } else {
        item_id = ui_topmost_item_id(&ui->previous_items, event->x, event->y, true);
        if (event->scroll_phase == ScrollPhase::Begin) {
            ui->scroll_gesture_item_id = item_id;
            ui->scroll_gesture_axis = UiScrollAxis::Undecided;
            ui->scroll_gesture_delta_x = 0.0f;
            ui->scroll_gesture_delta_y = 0.0f;
        }
    }
    if (item_id == 0) return;

    float delta_x = scroll_delta_sanitize(event->delta_x, event->is_delta_in_rows ? ui->metrics.cell_width : 1.0f);
    float delta_y = scroll_delta_sanitize(event->delta_y, event->is_delta_in_rows ? ui->metrics.cell_height : 1.0f);
    if (event->scroll_phase != ScrollPhase::Single) ui_keep_scroll_gesture_to_axis(ui, &delta_x, &delta_y);
    UiScrollTarget *target = nullptr;
    for (uint32_t index = 0; index < ui->scroll_target_count && target == nullptr; index += 1) {
        if (ui->scroll_targets[index].item_id == item_id) target = &ui->scroll_targets[index];
    }
    if (target == nullptr) {
        if (ui->scroll_target_count == UI_SCROLL_TARGET_LIMIT) return;
        target = &ui->scroll_targets[ui->scroll_target_count];
        ui->scroll_target_count += 1;
        *target = {};
        target->item_id = item_id;
    }
    target->delta_x = clamp(target->delta_x + delta_x, -UI_SCROLL_DELTA_LIMIT, UI_SCROLL_DELTA_LIMIT);
    target->delta_y = clamp(target->delta_y + delta_y, -UI_SCROLL_DELTA_LIMIT, UI_SCROLL_DELTA_LIMIT);
}

bool ui_handle_event(Ui *ui, const PlatformEvent *event) {
    switch (event->kind) {
    case PlatformEventKind::PointerPress:
    case PlatformEventKind::PointerRelease:
    case PlatformEventKind::PointerMove: return ui_handle_pointer_event(ui, event);
    case PlatformEventKind::PointerLeave:
        ui->is_pointer_inside = false;
        ui->hovered_item_id = 0;
        return true;
    case PlatformEventKind::Scroll: ui_handle_scroll(ui, event); return true;
    case PlatformEventKind::WindowFocus: return event->is_focused || ui->pressed_item_id == 0 || ui_release_pressed_item(ui);
    default: return true;
    }
}

static void ui_register_item(Ui *ui, uint64_t id, Rectangle visible, bool is_scrollable) {
    if (!(visible.width > 0.0f && visible.height > 0.0f)) return;
    UiItem *item = array_append(&ui->items);
    if (item == nullptr) {
        if (ui->items.count == 0) return;
        // A press on a control that has no item must not reach the control it covers: the last
        // item becomes nobody's and grows over everything that did not fit.
        item = &ui->items.items[ui->items.count - 1];
        float right = maximum(item->rectangle.x + item->rectangle.width, visible.x + visible.width);
        float bottom = maximum(item->rectangle.y + item->rectangle.height, visible.y + visible.height);
        item->rectangle.x = minimum(item->rectangle.x, visible.x);
        item->rectangle.y = minimum(item->rectangle.y, visible.y);
        item->rectangle.width = right - item->rectangle.x;
        item->rectangle.height = bottom - item->rectangle.y;
        item->id = 0;
        item->is_scrollable = true;
        return;
    }
    item->id = id;
    item->rectangle = visible;
    item->is_scrollable = is_scrollable;
}

UiItemState ui_item(Ui *ui, uint64_t id, Rectangle rectangle, bool is_scrollable) {
    UiItemState state = {};
    if (id == 0) return state;
    ui_register_item(ui, id, rectangle_intersect(rectangle, ui_clip(ui)), is_scrollable);
    state.is_hovered = ui->hovered_item_id == id;
    state.is_pressed = ui->pressed_item_id == id;
    for (uint32_t index = 0; index < ui->pointer_event_count; index += 1) {
        const UiPointerEvent *event = &ui->pointer_events[index];
        if (event->item_id != id || event->button != PointerButton::Left) continue;
        if (event->kind == UiPointerEventKind::Press) {
            state.was_pressed = true;
            state.press_count = event->press_count;
            state.modifiers = event->modifiers;
        } else if (event->kind == UiPointerEventKind::Release && event->is_over_item) {
            state.was_activated = true;
            if (!state.was_pressed) {
                state.press_count = event->press_count;
                state.modifiers = event->modifiers;
            }
        }
    }
    return state;
}

uint32_t ui_item_pointer_events(const Ui *ui, uint64_t id, UiPointerEvent *events, uint32_t event_capacity) {
    uint32_t event_count = 0;
    if (id == 0) return 0;
    for (uint32_t index = 0; index < ui->pointer_event_count && event_count < event_capacity; index += 1) {
        if (ui->pointer_events[index].item_id != id) continue;
        events[event_count] = ui->pointer_events[index];
        event_count += 1;
    }
    return event_count;
}

bool ui_item_scroll(const Ui *ui, uint64_t id, float *delta_x, float *delta_y) {
    *delta_x = 0.0f;
    *delta_y = 0.0f;
    if (id == 0) return false;
    for (uint32_t index = 0; index < ui->scroll_target_count; index += 1) {
        if (ui->scroll_targets[index].item_id != id) continue;
        *delta_x = ui->scroll_targets[index].delta_x;
        *delta_y = ui->scroll_targets[index].delta_y;
        return *delta_x != 0.0f || *delta_y != 0.0f;
    }
    return false;
}

uint32_t ui_text(Ui *ui, float x, float y, String text, ThemeColor color, FontStyle style, uint32_t cell_limit) {
    if (ui->draw_list == nullptr) return 0;
    return draw_list_add_text(ui->draw_list, ui->atlas, x, y, text, style, ui_color(ui, color),
                              ui_color(ui, ThemeColor::EscapeText), cell_limit);
}

void ui_box(Ui *ui, Rectangle rectangle, ThemeColor background, ThemeColor border) {
    if (ui->draw_list == nullptr) return;
    draw_list_add_rectangle(ui->draw_list, rectangle, ui_color(ui, background));
    draw_list_add_border(ui->draw_list, rectangle, ui->metrics.border, ui_color(ui, border));
}

static uint32_t cluster_drawn_cell_count(Cluster cluster) {
    return cluster.kind == ClusterKind::TabCharacter ? 1 : cluster.cell_count;
}

// The cells ui_text uses for `text` under `cell_limit`, without looking at more of the text.
// `*is_cut` tells whether that leaves some of the text out.
static uint32_t text_cell_count_within(String text, uint32_t cell_limit, bool *is_cut) {
    uint32_t cell = 0;
    uint64_t offset = 0;
    while (offset < text.size) {
        Cluster cluster = cluster_next(text.data + offset, text.size - offset);
        uint32_t cell_count = cluster_drawn_cell_count(cluster);
        if (cell_count > cell_limit - cell) break;
        cell += cell_count;
        offset += cluster.size;
    }
    *is_cut = offset < text.size;
    return cell;
}

static Rectangle rectangle_inset(Rectangle rectangle, float inset_x, float inset_y) {
    return {rectangle.x + inset_x, rectangle.y + inset_y, rectangle.width - 2.0f * inset_x,
            rectangle.height - 2.0f * inset_y};
}

// The cells that fit into `width`; 0 for a width that is negative or not a number.
static uint32_t ui_cells_in_width(const Ui *ui, float width) {
    float cells = floorf(width / ui->metrics.cell_width);
    if (!(cells >= 1.0f)) return 0;
    return cells < 1.0e9f ? (uint32_t)cells : 1000000000u;
}

// Draws `cell_count` cells of text at (x, y) without a pixel outside `bounds`. A glyph may reach
// one cell beyond its cells; the clip, which costs a batch, is pushed only when that could show.
static void ui_text_inside(Ui *ui, Rectangle bounds, float x, float y, String text, ThemeColor color, FontStyle style,
                           uint32_t cell_count) {
    float cell_width = ui->metrics.cell_width;
    bool is_inside = x - cell_width >= bounds.x && x + (float)(cell_count + 1) * cell_width <= bounds.x + bounds.width &&
                     y >= bounds.y && y + ui->metrics.cell_height <= bounds.y + bounds.height;
    if (!is_inside) draw_list_push_clip(ui->draw_list, bounds);
    ui_text(ui, x, y, text, color, style, cell_count);
    if (!is_inside) draw_list_pop_clip(ui->draw_list);
}

ThemeColor ui_control_background(bool is_active, bool is_hovered, bool is_pressed) {
    if (is_active) {
        return is_pressed   ? ThemeColor::ControlBackgroundActivePressed
               : is_hovered ? ThemeColor::ControlBackgroundActiveHovered
                            : ThemeColor::ControlBackgroundActive;
    }
    return is_pressed   ? ThemeColor::ControlBackgroundPressed
           : is_hovered ? ThemeColor::ControlBackgroundHovered
                        : ThemeColor::ControlBackground;
}

ThemeColor ui_control_text_color(ThemeColor color_at_rest, bool is_active, bool is_hovered, bool is_pressed) {
    return is_active || is_hovered || is_pressed ? ThemeColor::ControlText : color_at_rest;
}

bool ui_button(Ui *ui, uint64_t id, Rectangle rectangle, String label, UiButtonOptions options) {
    UiItemState state = ui_item(ui, id, rectangle, false);
    if (options.is_disabled) state = {};
    if (ui->draw_list == nullptr) return false;

    ThemeColor background = ui_control_background(options.is_active, state.is_hovered, state.is_hovered && state.is_pressed);
    ThemeColor border = options.is_active ? ThemeColor::Accent : ThemeColor::ControlBorder;
    ThemeColor text_color = ThemeColor::ControlText;
    if (options.is_disabled) {
        border = ThemeColor::Border;
        text_color = ThemeColor::TextDisabled;
    }
    ui_box(ui, rectangle, background, border);

    // A label gives up its padding before it gives up a character; one that is cut keeps the padding.
    Rectangle inside = rectangle_inset(rectangle, ui->metrics.border, ui->metrics.border);
    uint32_t inside_cell_count = ui_cells_in_width(ui, inside.width);
    bool is_cut = false;
    uint32_t cell_count = text_cell_count_within(label, inside_cell_count, &is_cut);
    uint32_t ellipsis_cell_count = is_cut && inside_cell_count > 0 ? 1 : 0;
    if (is_cut) {
        uint32_t padded_cell_count = ui_cells_in_width(ui, inside.width - 2.0f * ui->metrics.padding_x);
        cell_count = padded_cell_count > 1 ? text_cell_count_within(label, padded_cell_count - 1, &is_cut) : 0;
    }
    if (cell_count + ellipsis_cell_count > 0) {
        float text_width = (float)(cell_count + ellipsis_cell_count) * ui->metrics.cell_width;
        float text_x = floorf(inside.x + (inside.width - text_width) / 2.0f);
        float text_y = floorf(rectangle.y + (rectangle.height - ui->metrics.cell_height) / 2.0f);
        ui_text_inside(ui, inside, text_x, text_y, label, text_color, FontStyle::Regular, cell_count);
        if (ellipsis_cell_count > 0) {
            ui_text_inside(ui, inside, text_x + (float)cell_count * ui->metrics.cell_width, text_y,
                           string_literal("\xE2\x80\xA6"), text_color, FontStyle::Regular, 1);
        }
    }
    return state.was_activated;
}

float ui_button_width(const Ui *ui, String label) {
    return (float)text_cell_count(label) * ui->metrics.cell_width + 2.0f * (ui->metrics.padding_x + ui->metrics.border);
}

UiItemState ui_list_row(Ui *ui, uint64_t id, Rectangle rectangle, bool is_selected) {
    UiItemState state = ui_item(ui, id, rectangle, false);
    if (ui->draw_list == nullptr) return state;
    if (is_selected) {
        draw_list_add_rectangle(ui->draw_list, rectangle, ui_color(ui, ThemeColor::ListRowBackgroundSelected));
    } else if (state.is_hovered) {
        draw_list_add_rectangle(ui->draw_list, rectangle, ui_color(ui, ThemeColor::ListRowBackgroundHovered));
    }
    return state;
}

UiListLayout ui_list_layout(const Ui *ui, Rectangle rectangle, uint64_t total_row_count, double *scroll_y) {
    UiListLayout layout = {};
    layout.first_row_y = rectangle.y;
    double row_height = ui->metrics.row_height;
    double height = rectangle.height > 0.0f ? (double)rectangle.height : 0.0;
    double scroll_limit = maximum((double)total_row_count * row_height - height, 0.0);
    double scroll = *scroll_y == *scroll_y ? clamp(*scroll_y, 0.0, scroll_limit) : 0.0;
    *scroll_y = scroll;
    if (total_row_count == 0 || !(row_height > 0.0)) return layout;

    double whole_scroll = floor(scroll);
    double first_row = floor(whole_scroll / row_height);
    layout.first_row = first_row < (double)total_row_count ? (uint64_t)first_row : total_row_count - 1;
    // Within a row by construction; the clamp holds it there for lists too high for a double to
    // address every pixel of.
    double offset_in_row = clamp(whole_scroll - (double)layout.first_row * row_height, 0.0, row_height);
    layout.first_row_y = rectangle.y - (float)offset_in_row;
    if (!(height > 0.0)) return layout;
    double row_count = minimum(ceil((height + offset_in_row) / row_height), (double)(total_row_count - layout.first_row));
    layout.row_count = row_count < (double)UINT32_MAX ? (uint32_t)row_count : UINT32_MAX;
    return layout;
}

// The press count of the press that held the left button on `id` when the frame began, 0 when it
// was not held. The events of the frame tell: the first of the presses and releases of the left
// button is a release exactly when the button was held.
static uint8_t ui_item_held_press_count_at_frame_start(const Ui *ui, uint64_t id) {
    for (uint32_t index = 0; index < ui->pointer_event_count; index += 1) {
        const UiPointerEvent *event = &ui->pointer_events[index];
        if (event->kind == UiPointerEventKind::Move || event->button != PointerButton::Left) continue;
        if (event->kind == UiPointerEventKind::Release && event->item_id == id) return event->press_count;
        return 0;
    }
    return ui->pressed_item_id == id ? ui->pressed_press_count : 0;
}

static bool ui_scrollbar_along(Ui *ui, uint64_t id, Rectangle track, bool is_horizontal, double visible_fraction,
                               double *scroll_fraction) {
    UiItemState state = ui_item(ui, id, track, false);
    if (ui->draw_list == nullptr) return false;
    draw_list_add_rectangle(ui->draw_list, track, ui_color(ui, ThemeColor::ScrollbarTrack));
    float track_start = is_horizontal ? track.x : track.y;
    float track_size = is_horizontal ? track.width : track.height;
    float edge = minimum(ui->metrics.border, is_horizontal ? track.height : track.width);
    Rectangle edge_rectangle =
        is_horizontal ? Rectangle{track.x, track.y, track.width, edge} : Rectangle{track.x, track.y, edge, track.height};
    draw_list_add_rectangle(ui->draw_list, edge_rectangle, ui_color(ui, ThemeColor::Border));

    // Without a thumb the whole track stands in for it: there is nowhere to travel, and a press is
    // still remembered in case the content grows while it is held.
    double track_length = track_size > 0.0f ? (double)track_size : 0.0;
    bool has_thumb = visible_fraction < 1.0 && track_length > 0.0;
    double thumb_length = track_length;
    if (has_thumb) {
        thumb_length =
            minimum(floor(maximum(track_length * maximum(visible_fraction, 0.0), (double)ui->metrics.row_height) + 0.5),
                    track_length);
    }
    double travel = track_length - thumb_length;
    double start_fraction = *scroll_fraction == *scroll_fraction ? clamp(*scroll_fraction, 0.0, 1.0) : 0.0;
    double fraction = start_fraction;

    // A drag is relative to its press, so that the pointer back at that place gives the same
    // fraction to the last bit: a list of a billion rows shows any difference.
    bool is_held = ui_item_held_press_count_at_frame_start(ui, id) != 0;
    float pressed_pointer_position = ui->pressed_pointer_position;
    double pressed_scroll_fraction = ui->pressed_scroll_fraction;
    for (uint32_t index = 0; index < ui->pointer_event_count; index += 1) {
        const UiPointerEvent *event = &ui->pointer_events[index];
        if (event->item_id != id) continue;
        double position = is_horizontal ? (double)event->x : (double)event->y;
        bool is_left_button = event->kind != UiPointerEventKind::Move && event->button == PointerButton::Left;
        if (event->kind == UiPointerEventKind::Press && is_left_button) {
            is_held = true;
            double thumb_start = (double)track_start + floor(travel * fraction + 0.5);
            bool is_on_thumb = position >= thumb_start && position < thumb_start + thumb_length;
            pressed_pointer_position = (float)position;
            pressed_scroll_fraction = fraction;
            if (!is_on_thumb && travel > 0.0) {
                pressed_scroll_fraction = (position - thumb_length / 2.0 - (double)track_start) / travel;
            }
        }
        if (is_held && travel > 0.0) {
            // Not a number after a press that this scrollbar did not see or that met a track
            // without a place, and for a pointer without one.
            double dragged_fraction = pressed_scroll_fraction + (position - (double)pressed_pointer_position) / travel;
            if (dragged_fraction == dragged_fraction) fraction = clamp(dragged_fraction, 0.0, 1.0);
        }
        if (event->kind == UiPointerEventKind::Release && is_left_button) is_held = false;
    }
    if (ui->pressed_item_id == id) {
        ui->pressed_pointer_position = pressed_pointer_position;
        ui->pressed_scroll_fraction = pressed_scroll_fraction;
        ui->has_pressed_scroll_fraction = true;
    }
    if (!has_thumb) return false;

    float thumb_start = track_start + (float)floor(travel * fraction + 0.5);
    Rectangle thumb = is_horizontal ? Rectangle{thumb_start, track.y + edge, (float)thumb_length, track.height - edge}
                                    : Rectangle{track.x + edge, thumb_start, track.width - edge, (float)thumb_length};
    // The pointer on the edge beside the thumb is on the thumb: a press there drags it.
    Rectangle thumb_item = is_horizontal ? Rectangle{thumb_start, track.y, (float)thumb_length, track.height}
                                         : Rectangle{track.x, thumb_start, track.width, (float)thumb_length};
    bool is_thumb_hovered =
        state.is_pressed || (state.is_hovered && rectangle_contains(thumb_item, ui->pointer_x, ui->pointer_y));
    draw_list_add_rectangle(ui->draw_list, thumb,
                            ui_color(ui, is_thumb_hovered ? ThemeColor::ScrollbarThumbHovered : ThemeColor::ScrollbarThumb));
    if (fraction == start_fraction) return false;
    *scroll_fraction = fraction;
    return true;
}

bool ui_scrollbar_is_dragged(const Ui *ui, uint64_t id) {
    return ui->has_pressed_scroll_fraction && ui_item_held_press_count_at_frame_start(ui, id) != 0;
}

bool ui_scrollbar(Ui *ui, uint64_t id, Rectangle track, double visible_fraction, double *scroll_fraction) {
    return ui_scrollbar_along(ui, id, track, false, visible_fraction, scroll_fraction);
}

bool ui_scrollbar_horizontal(Ui *ui, uint64_t id, Rectangle track, double visible_fraction, double *scroll_fraction) {
    return ui_scrollbar_along(ui, id, track, true, visible_fraction, scroll_fraction);
}

// Room for the cleaned text that may be kept, one more cluster and the code point behind it, so
// that the cluster boundaries within the room are those of the whole cleaned text.
constexpr uint32_t TEXT_CLEAN_CAPACITY = UI_TEXT_FIELD_SIZE_LIMIT + CLUSTER_SIZE_LIMIT + 4;

static uint32_t text_clean(String text, uint8_t *bytes, uint32_t capacity) {
    uint64_t scan_end = minimum(text.size, UI_TEXT_FIELD_INSERT_SIZE_LIMIT);
    uint32_t size = 0;
    uint64_t offset = 0;
    while (offset < scan_end) {
        DecodedCodePoint decoded = utf8_decode(text.data + offset, text.size - offset);
        uint32_t code_point = decoded.code_point;
        uint64_t next_offset = offset + decoded.size;
        bool is_space = false;
        if (code_point == '\r') {
            if (next_offset < text.size && text.data[next_offset] == '\n') next_offset += 1;
            is_space = true;
        } else if (code_point == '\n' || code_point == '\t') {
            is_space = true;
        }
        bool is_dropped = code_point == INVALID_CODE_POINT ||
                          (!is_space && (code_point < 0x20 || (code_point >= 0x7F && code_point <= 0x9F)));
        if (!is_dropped) {
            uint32_t kept_size = is_space ? 1 : decoded.size;
            if (kept_size > capacity - size) break;
            if (is_space) {
                bytes[size] = ' ';
            } else {
                memcpy(bytes + size, text.data + offset, kept_size);
            }
            size += kept_size;
        }
        offset = next_offset;
    }
    return size;
}

// The cleaned `text`, cut at the last of its cluster boundaries within `size_limit`. `bytes` has
// room for TEXT_CLEAN_CAPACITY.
static uint32_t text_clean_and_cut(String text, uint32_t size_limit, uint8_t *bytes) {
    uint32_t clean_size = text_clean(text, bytes, minimum(size_limit + CLUSTER_SIZE_LIMIT + 4, TEXT_CLEAN_CAPACITY));
    uint32_t size = 0;
    while (size < clean_size) {
        Cluster cluster = cluster_next(bytes + size, clean_size - size);
        if (cluster.size > size_limit - size) break;
        size += cluster.size;
    }
    return size;
}

// The fields are public data: whatever was written into them, nothing reads past the buffers.
static void text_field_bound(UiTextField *field) {
    field->size = minimum(field->size, UI_TEXT_FIELD_SIZE_LIMIT);
    field->composition_size = minimum(field->composition_size, UI_TEXT_FIELD_COMPOSITION_SIZE_LIMIT);
    field->anchor_offset = minimum(field->anchor_offset, field->size);
    field->caret_offset = minimum(field->caret_offset, field->size);
}

String ui_text_field_text(const UiTextField *field) {
    return {field->bytes, minimum(field->size, UI_TEXT_FIELD_SIZE_LIMIT)};
}

String ui_text_field_selected_text(const UiTextField *field) {
    String text = ui_text_field_text(field);
    return string_slice(text, minimum(field->anchor_offset, field->caret_offset),
                        maximum(field->anchor_offset, field->caret_offset));
}

// Replaces bytes [start_offset, end_offset) with `size` cleaned bytes that fit, and puts the caret
// behind them.
static void text_field_replace(UiTextField *field, uint32_t start_offset, uint32_t end_offset, const uint8_t *bytes,
                               uint32_t size) {
    ASSERT(start_offset <= end_offset && end_offset <= field->size);
    ASSERT(size <= UI_TEXT_FIELD_SIZE_LIMIT - (field->size - (end_offset - start_offset)));
    if (start_offset == end_offset && size == 0) return;
    memmove(field->bytes + start_offset + size, field->bytes + end_offset, field->size - end_offset);
    if (size > 0) memcpy(field->bytes + start_offset, bytes, size);
    field->size = field->size - (end_offset - start_offset) + size;
    field->text_generation += 1;
    uint32_t caret_offset = (uint32_t)cluster_start_at_or_before(ui_text_field_text(field), start_offset + size);
    field->caret_offset = caret_offset;
    field->anchor_offset = caret_offset;
}

void ui_text_field_set_text(UiTextField *field, String text) {
    text_field_bound(field);
    uint8_t bytes[TEXT_CLEAN_CAPACITY];
    uint32_t size = text_clean_and_cut(text, UI_TEXT_FIELD_SIZE_LIMIT, bytes);
    if (size != field->size || memcmp(bytes, field->bytes, size) != 0) {
        memcpy(field->bytes, bytes, size);
        field->size = size;
        field->text_generation += 1;
    }
    field->anchor_offset = size;
    field->caret_offset = size;
}

void ui_text_field_select_all(UiTextField *field) {
    text_field_bound(field);
    field->anchor_offset = 0;
    field->caret_offset = field->size;
}

void ui_text_field_insert_text(UiTextField *field, String text) {
    text_field_bound(field);
    field->composition_size = 0;
    uint32_t start_offset = minimum(field->anchor_offset, field->caret_offset);
    uint32_t end_offset = maximum(field->anchor_offset, field->caret_offset);
    uint8_t bytes[TEXT_CLEAN_CAPACITY];
    uint32_t size = text_clean_and_cut(text, UI_TEXT_FIELD_SIZE_LIMIT - (field->size - (end_offset - start_offset)), bytes);
    text_field_replace(field, start_offset, end_offset, bytes, size);
}

void ui_text_field_set_composition(UiTextField *field, String text) {
    text_field_bound(field);
    uint8_t bytes[TEXT_CLEAN_CAPACITY];
    uint32_t size = text_clean_and_cut(text, UI_TEXT_FIELD_COMPOSITION_SIZE_LIMIT, bytes);
    memcpy(field->composition, bytes, size);
    field->composition_size = size;
    field->composition_selection_offset = size;
    field->composition_selection_size = 0;
    if (size > 0 && field->anchor_offset != field->caret_offset) {
        text_field_replace(field, minimum(field->anchor_offset, field->caret_offset),
                           maximum(field->anchor_offset, field->caret_offset), nullptr, 0);
    }
}

void ui_text_field_set_composition_of_event(UiTextField *field, const PlatformEvent *event) {
    ui_text_field_set_composition(field, event->text);
    uint32_t size = field->composition_size;
    if (size != event->text.size || memcmp(field->composition, event->text.data, size) != 0) return;
    field->composition_selection_offset = minimum(event->composition_selection_offset, size);
    field->composition_selection_size =
        minimum(event->composition_selection_size, size - field->composition_selection_offset);
}

static uint32_t text_field_cluster_end(const UiTextField *field, uint32_t offset) {
    if (offset >= field->size) return field->size;
    return offset + cluster_next(field->bytes + offset, field->size - offset).size;
}

static uint32_t text_field_cluster_start(const UiTextField *field, uint32_t offset) {
    if (offset == 0) return 0;
    return (uint32_t)cluster_start_before(ui_text_field_text(field), offset);
}

static CodePointClass text_field_class_at(const UiTextField *field, uint32_t offset) {
    return cluster_class(cluster_next(field->bytes + offset, field->size - offset));
}

// The end of the word at or after `offset`: over whitespace, then over the clusters of one class.
static uint32_t text_field_word_end(const UiTextField *field, uint32_t offset) {
    while (offset < field->size && text_field_class_at(field, offset) == CodePointClass::Whitespace) {
        offset = text_field_cluster_end(field, offset);
    }
    if (offset == field->size) return offset;
    CodePointClass word_class = text_field_class_at(field, offset);
    while (offset < field->size && text_field_class_at(field, offset) == word_class)
        offset = text_field_cluster_end(field, offset);
    return offset;
}

// The start of the word at or before `offset`, the mirror image of text_field_word_end. Found in
// one pass from the start of the text, because a step backwards over a cluster can cost as much.
static uint32_t text_field_word_start(const UiTextField *field, uint32_t offset) {
    uint32_t word_start = 0;
    CodePointClass previous_class = CodePointClass::Whitespace;
    uint32_t cluster_offset = 0;
    while (cluster_offset < offset) {
        Cluster cluster = cluster_next(field->bytes + cluster_offset, field->size - cluster_offset);
        CodePointClass current_class = cluster_class(cluster);
        if (current_class != CodePointClass::Whitespace && current_class != previous_class) {
            word_start = cluster_offset;
        }
        previous_class = current_class;
        cluster_offset += cluster.size;
    }
    return word_start;
}

bool ui_text_field_handle_key(UiTextField *field, Key key, uint8_t modifiers) {
    text_field_bound(field);
    if ((modifiers & MODIFIER_CONTROL) != 0) return false;
    bool is_extending = (modifiers & MODIFIER_SHIFT) != 0;
    bool is_by_word = (modifiers & MODIFIER_OPTION) != 0;
    bool is_to_end = (modifiers & MODIFIER_COMMAND) != 0;
    uint32_t selection_start = minimum(field->anchor_offset, field->caret_offset);
    uint32_t selection_end = maximum(field->anchor_offset, field->caret_offset);
    bool has_selection = selection_start != selection_end;
    uint32_t caret_offset = field->caret_offset;

    switch (key) {
    case Key::A:
        if (modifiers != MODIFIER_COMMAND) return false;
        ui_text_field_select_all(field);
        return true;
    case Key::Left:
        if (is_to_end) {
            caret_offset = 0;
        } else if (is_by_word) {
            caret_offset = text_field_word_start(field, caret_offset);
        } else if (has_selection && !is_extending) {
            caret_offset = selection_start;
        } else {
            caret_offset = text_field_cluster_start(field, caret_offset);
        }
        break;
    case Key::Right:
        if (is_to_end) {
            caret_offset = field->size;
        } else if (is_by_word) {
            caret_offset = text_field_word_end(field, caret_offset);
        } else if (has_selection && !is_extending) {
            caret_offset = selection_end;
        } else {
            caret_offset = text_field_cluster_end(field, caret_offset);
        }
        break;
    case Key::Home: caret_offset = 0; break;
    case Key::End: caret_offset = field->size; break;
    case Key::Backspace:
    case Key::Delete: {
        if (!has_selection && key == Key::Backspace) {
            selection_start = is_to_end    ? 0
                              : is_by_word ? text_field_word_start(field, caret_offset)
                                           : text_field_cluster_start(field, caret_offset);
        } else if (!has_selection) {
            selection_end = is_to_end    ? field->size
                            : is_by_word ? text_field_word_end(field, caret_offset)
                                         : text_field_cluster_end(field, caret_offset);
        }
        text_field_replace(field, selection_start, selection_end, nullptr, 0);
        return true;
    }
    default: return false;
    }
    field->caret_offset = caret_offset;
    if (!is_extending) field->anchor_offset = caret_offset;
    return true;
}

struct TextFieldHit {
    uint32_t start_offset; // the cluster at the position; both are the size of the text behind its end
    uint32_t end_offset;
    bool is_before_middle;
};

// `cell_position` counts cells from the start of the text as it is shown, composition included.
static TextFieldHit text_field_hit(const UiTextField *field, float cell_position) {
    float cell = 0.0f;
    uint32_t offset = 0;
    while (offset < field->size) {
        if (offset == field->caret_offset) cell += (float)text_cell_count({field->composition, field->composition_size});
        Cluster cluster = cluster_next(field->bytes + offset, field->size - offset);
        float cell_count = (float)cluster_drawn_cell_count(cluster);
        if (cell_position < cell + cell_count) {
            return {offset, offset + cluster.size, cell_position < cell + cell_count / 2.0f};
        }
        cell += cell_count;
        offset += cluster.size;
    }
    return {field->size, field->size, true};
}

// Selects the run of clusters of one class around the cluster at `hit_offset`, the last run when
// that is the end of the text. One pass from the start of the text, as in text_field_word_start.
static void text_field_select_word(UiTextField *field, uint32_t hit_offset) {
    uint32_t run_start = 0;
    CodePointClass run_class = CodePointClass::Whitespace;
    uint32_t offset = 0;
    while (offset < field->size) {
        Cluster cluster = cluster_next(field->bytes + offset, field->size - offset);
        CodePointClass current_class = cluster_class(cluster);
        if (offset == 0 || current_class != run_class) {
            if (offset > hit_offset) break;
            run_start = offset;
            run_class = current_class;
        }
        offset += cluster.size;
    }
    field->anchor_offset = run_start;
    field->caret_offset = offset;
}

// The cells of the clusters of the text that start before `offset`: the clusters as they are
// drawn, whether or not the text cut off at `offset` would form the same ones.
static uint32_t text_field_cells_before(const UiTextField *field, uint32_t offset) {
    uint32_t cell = 0;
    uint32_t cluster_offset = 0;
    while (cluster_offset < offset) {
        Cluster cluster = cluster_next(field->bytes + cluster_offset, field->size - cluster_offset);
        cell += cluster_drawn_cell_count(cluster);
        cluster_offset += cluster.size;
    }
    return cell;
}

// The part of `text` within the visible cells; its first cell is cell `start_cell` of the field.
static void text_field_draw_run(Ui *ui, String text, uint32_t start_cell, uint32_t first_cell, uint32_t visible_cell_count,
                                float text_x, float text_y, ThemeColor color) {
    uint32_t cell = start_cell;
    uint64_t offset = 0;
    while (offset < text.size && cell < first_cell) {
        Cluster cluster = cluster_next(text.data + offset, text.size - offset);
        cell += cluster_drawn_cell_count(cluster);
        offset += cluster.size;
    }
    if (cell < first_cell || cell - first_cell >= visible_cell_count) return;
    ui_text(ui, text_x + (float)(cell - first_cell) * ui->metrics.cell_width, text_y,
            {text.data + offset, text.size - offset}, color, FontStyle::Regular, visible_cell_count - (cell - first_cell));
}

// The cells [start_cell, end_cell) of the field that are visible, as a strip of pixels.
static void text_field_draw_cells(Ui *ui, uint32_t start_cell, uint32_t end_cell, uint32_t first_cell,
                                  uint32_t visible_cell_count, float text_x, float y, float height, ThemeColor color) {
    uint32_t visible_start = maximum(start_cell, first_cell);
    uint32_t visible_end = minimum(end_cell, first_cell + visible_cell_count);
    if (visible_start >= visible_end) return;
    draw_list_add_rectangle(ui->draw_list,
                            {text_x + (float)(visible_start - first_cell) * ui->metrics.cell_width, y,
                             (float)(visible_end - visible_start) * ui->metrics.cell_width, height},
                            ui_color(ui, color));
}

bool ui_text_field(Ui *ui, uint64_t id, Rectangle rectangle, UiTextField *field, bool is_focused, String placeholder) {
    text_field_bound(field);
    UiItemState state = ui_item(ui, id, rectangle, false);
    if (ui->draw_list == nullptr) return state.was_pressed;
    if (state.is_hovered || state.is_pressed) ui->pointer_shape = PointerShape::TextBeam;
    UiMetrics metrics = ui->metrics;
    float text_x = floorf(rectangle.x + metrics.border + metrics.padding_x);
    float text_y = floorf(rectangle.y + (rectangle.height - metrics.cell_height) / 2.0f);
    uint32_t visible_cell_count = ui_cells_in_width(ui, rectangle.width - 2.0f * (metrics.border + metrics.padding_x));

    // The events were aimed at the previous frame, so they are read before the text scrolls.
    uint8_t held_press_count = ui_item_held_press_count_at_frame_start(ui, id);
    for (uint32_t index = 0; index < ui->pointer_event_count; index += 1) {
        const UiPointerEvent *event = &ui->pointer_events[index];
        if (event->item_id != id) continue;
        bool is_left_button = event->kind != UiPointerEventKind::Move && event->button == PointerButton::Left;
        if (event->kind != UiPointerEventKind::Move && !is_left_button) continue;
        TextFieldHit hit = text_field_hit(field, (float)field->first_cell + (event->x - text_x) / metrics.cell_width);
        uint32_t nearest_offset = hit.is_before_middle ? hit.start_offset : hit.end_offset;
        if (event->kind == UiPointerEventKind::Press) {
            held_press_count = event->press_count;
            if (event->press_count == 1) {
                field->caret_offset = nearest_offset;
                if ((event->modifiers & MODIFIER_SHIFT) == 0) field->anchor_offset = nearest_offset;
            } else if (event->press_count == 2) {
                text_field_select_word(field, hit.start_offset);
            } else {
                ui_text_field_select_all(field);
            }
            continue;
        }
        if (held_press_count == 1) field->caret_offset = nearest_offset;
        if (event->kind == UiPointerEventKind::Release) held_press_count = 0;
    }

    String text = ui_text_field_text(field);
    String composition = {field->composition, field->composition_size};
    uint32_t composition_cell_count = text_cell_count(composition);
    uint32_t caret_text_cell = text_field_cells_before(field, field->caret_offset);
    uint32_t composition_end_cell = caret_text_cell + composition_cell_count;
    // The part of a composition that the input method works on, and the caret behind it.
    uint32_t worked_start_offset = minimum(field->composition_selection_offset, field->composition_size);
    uint32_t worked_end_offset = minimum(worked_start_offset + field->composition_selection_size, field->composition_size);
    uint32_t worked_start_cell = caret_text_cell + text_cell_count(string_slice(composition, 0, worked_start_offset));
    uint32_t worked_end_cell = caret_text_cell + text_cell_count(string_slice(composition, 0, worked_end_offset));
    uint32_t caret_cell = composition.size > 0 ? minimum(worked_end_cell, composition_end_cell) : caret_text_cell;
    uint32_t total_cell_count = text_cell_count(text) + composition_cell_count;
    uint32_t first_cell =
        minimum(field->first_cell, total_cell_count > visible_cell_count ? total_cell_count - visible_cell_count : 0);
    if (caret_cell < first_cell) first_cell = caret_cell;
    if (caret_cell - first_cell > visible_cell_count) first_cell = caret_cell - visible_cell_count;
    field->first_cell = first_cell;

    ui_box(ui, rectangle, ThemeColor::InputBackground, is_focused ? ThemeColor::Accent : ThemeColor::ControlBorder);
    draw_list_push_clip(ui->draw_list, rectangle_inset(rectangle, metrics.border, metrics.border));
    if (field->anchor_offset != field->caret_offset) {
        uint32_t anchor_cell = text_field_cells_before(field, field->anchor_offset) +
                               (field->anchor_offset > field->caret_offset ? composition_cell_count : 0);
        uint32_t selected_caret_cell = field->anchor_offset > field->caret_offset ? caret_text_cell : composition_end_cell;
        text_field_draw_cells(ui, minimum(anchor_cell, selected_caret_cell), maximum(anchor_cell, selected_caret_cell),
                              first_cell, visible_cell_count, text_x, text_y, metrics.cell_height,
                              is_focused ? ThemeColor::SelectionBackground : ThemeColor::SelectionBackgroundUnfocused);
    }
    if (text.size == 0 && composition.size == 0) {
        ui_text(ui, text_x, text_y, placeholder, ThemeColor::TextDim, FontStyle::Regular, visible_cell_count);
    } else if (composition.size == 0) {
        text_field_draw_run(ui, text, 0, first_cell, visible_cell_count, text_x, text_y, ThemeColor::Text);
    } else {
        // The text before the caret is cut by cells, so that its clusters are those of the whole text.
        if (caret_text_cell > first_cell) {
            text_field_draw_run(ui, text, 0, first_cell, minimum(visible_cell_count, caret_text_cell - first_cell), text_x,
                                text_y, ThemeColor::Text);
        }
        text_field_draw_run(ui, composition, caret_text_cell, first_cell, visible_cell_count, text_x, text_y,
                            ThemeColor::Text);
        text_field_draw_run(ui, {field->bytes + field->caret_offset, field->size - field->caret_offset},
                            composition_end_cell, first_cell, visible_cell_count, text_x, text_y, ThemeColor::Text);
        float thickness = maximum(ui->atlas->stroke_thickness, 1.0f);
        text_field_draw_cells(ui, caret_text_cell, composition_end_cell, first_cell, visible_cell_count, text_x,
                              text_y + ui->atlas->underline_offset, thickness, ThemeColor::Text);
        text_field_draw_cells(ui, worked_start_cell, worked_end_cell, first_cell, visible_cell_count, text_x,
                              text_y + ui->atlas->underline_offset, 2.0f * thickness, ThemeColor::Text);
    }
    if (is_focused) {
        uint32_t input_cell = minimum(caret_text_cell - minimum(caret_text_cell, first_cell), visible_cell_count);
        ui->text_input_rectangle = {text_x + (float)input_cell * metrics.cell_width, text_y, metrics.cell_width,
                                    metrics.cell_height};
    }
    if (is_focused && ui->is_caret_visible) {
        draw_list_add_rectangle(
            ui->draw_list,
            {text_x + (float)(caret_cell - first_cell) * metrics.cell_width, text_y, metrics.border, metrics.cell_height},
            ui_color(ui, ThemeColor::Caret));
    }
    draw_list_pop_clip(ui->draw_list);
    return state.was_pressed;
}

bool ui_popup_begin(Ui *ui, uint64_t id, Rectangle rectangle) {
    if (ui->draw_list == nullptr) return false;
    // Scrollable, so that a list underneath does not scroll either.
    if (id != 0) ui_register_item(ui, id, {0.0f, 0.0f, ui->draw_list->width, ui->draw_list->height}, true);
    bool was_pressed_outside = false;
    for (uint32_t index = 0; index < ui->pointer_event_count && id != 0; index += 1) {
        const UiPointerEvent *event = &ui->pointer_events[index];
        if (event->item_id != id || event->kind != UiPointerEventKind::Press) continue;
        if (!rectangle_contains(rectangle, event->x, event->y)) was_pressed_outside = true;
    }
    draw_list_add_rectangle(ui->draw_list, {0.0f, 0.0f, ui->draw_list->width, ui->draw_list->height},
                            ui_color(ui, ThemeColor::PopupVeil));
    float border = ui->metrics.border;
    draw_list_add_rectangle(ui->draw_list, rectangle, ui_color(ui, ThemeColor::PanelBackground));
    draw_list_add_border(ui->draw_list, rectangle_inset(rectangle, -border, -border), 2.0f * border,
                         ui_color(ui, ThemeColor::PopupBorder));
    draw_list_push_clip(ui->draw_list, rectangle_inset(rectangle, border, border));
    return was_pressed_outside;
}

void ui_popup_end(Ui *ui) {
    if (ui->draw_list == nullptr) return;
    draw_list_pop_clip(ui->draw_list);
}
