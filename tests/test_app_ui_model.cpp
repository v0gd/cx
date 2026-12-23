#include <cstdio>
#include <math.h>

#include "app/theme.h"
#include "app/ui.h"
#include "base/string.h"
#include "test.h"
#include "text/unicode.h"
#include "text/utf8.h"

// Models written from app/ui.h alone: the pointer and scroll state machine, the
// scrollbar and the text field, each driven with random input beside the real thing.

constexpr float FRAME_WIDTH = 400.0f;
constexpr float FRAME_HEIGHT = 300.0f;

struct Fixture {
    Ui ui;
    DrawList list;
    GlyphAtlas atlas;
    Theme theme;
};

static void fixture_create(Fixture *fixture, float scale_factor) {
    *fixture = {};
    glyph_atlas_create(&fixture->atlas, {}, 13.0f, scale_factor, 1.2f);
    draw_list_create(&fixture->list);
    CHECK(theme_set_built_in(&fixture->theme, string_literal("dark")));
    ui_create(&fixture->ui);
}

static void fixture_destroy(Fixture *fixture) {
    ui_destroy(&fixture->ui);
    draw_list_destroy(&fixture->list);
    glyph_atlas_destroy(&fixture->atlas);
}

static void fixture_begin_frame(Fixture *fixture) {
    glyph_atlas_begin_frame(&fixture->atlas, UINT64_MAX);
    draw_list_begin(&fixture->list, FRAME_WIDTH, FRAME_HEIGHT);
    ui_begin_frame(&fixture->ui, &fixture->list, &fixture->atlas, &fixture->theme);
}

static uint32_t random_below(uint64_t *state, uint32_t limit) {
    return (uint32_t)(random_next(state) % limit);
}

// The pointer and scroll state machine.

constexpr uint32_t MODEL_CONTROL_COUNT = 10;
constexpr uint32_t MODEL_EVENT_LIMIT = 12;

struct ModelItem {
    uint64_t id;
    float x0;
    float y0;
    float x1;
    float y1;
    bool is_scrollable;
};

struct ModelEvent {
    UiPointerEventKind kind;
    PointerButton button;
    uint64_t item_id;
    bool is_over_item;
    float x;
    float y;
};

struct PointerModel {
    ModelItem previous_items[MODEL_CONTROL_COUNT];
    uint32_t previous_item_count;
    ModelItem items[MODEL_CONTROL_COUNT];
    uint32_t item_count;
    float x;
    float y;
    bool is_inside;
    uint64_t hovered_id;
    uint64_t pressed_id;
    uint8_t pressed_press_count;
    uint64_t gesture_id;
    // Where the deltas of the gesture have taken it, while it keeps to no axis yet.
    bool is_gesture_horizontal;
    bool is_gesture_vertical;
    float gesture_x;
    float gesture_y;
    // Of the frame.
    ModelEvent events[MODEL_EVENT_LIMIT];
    uint32_t event_count;
    UiItemState states[MODEL_CONTROL_COUNT];
    float scroll_x[MODEL_CONTROL_COUNT];
    float scroll_y[MODEL_CONTROL_COUNT];
};

static uint64_t model_control_id(uint32_t control) {
    return ui_id(string_literal("control"), control);
}

static uint32_t model_control_of(uint64_t id) {
    for (uint32_t control = 0; control < MODEL_CONTROL_COUNT; control += 1) {
        if (model_control_id(control) == id) return control;
    }
    return INVALID_INDEX;
}

static uint64_t model_topmost(const ModelItem *items, uint32_t item_count, float x, float y, bool is_scrollable_only) {
    uint64_t id = 0;
    for (uint32_t index = 0; index < item_count; index += 1) {
        const ModelItem *item = &items[index];
        if (is_scrollable_only && !item->is_scrollable) continue;
        if (x >= item->x0 && x < item->x1 && y >= item->y0 && y < item->y1) id = item->id;
    }
    return id;
}

static void model_begin_frame(PointerModel *model) {
    memcpy(model->previous_items, model->items, sizeof(model->items));
    model->previous_item_count = model->item_count;
    model->item_count = 0;
    model->event_count = 0;
    memset(model->states, 0, sizeof(model->states));
    memset(model->scroll_x, 0, sizeof(model->scroll_x));
    memset(model->scroll_y, 0, sizeof(model->scroll_y));
}

static void model_handle_event(PointerModel *model, const PlatformEvent *event) {
    if (event->kind == PlatformEventKind::PointerLeave) {
        model->is_inside = false;
        model->hovered_id = 0;
        return;
    }
    if (event->kind == PlatformEventKind::WindowFocus) {
        if (event->is_focused || model->pressed_id == 0) return;
        ASSERT(model->event_count < MODEL_EVENT_LIMIT);
        model->events[model->event_count] = {
            UiPointerEventKind::Release, PointerButton::Left, model->pressed_id, false, model->x, model->y};
        model->event_count += 1;
        model->pressed_id = 0;
        model->hovered_id = model->is_inside
                                ? model_topmost(model->previous_items, model->previous_item_count, model->x, model->y, false)
                                : 0;
        return;
    }
    if (event->kind == PlatformEventKind::Scroll) {
        uint64_t id = 0;
        if (event->scroll_phase == ScrollPhase::Single || event->scroll_phase == ScrollPhase::Begin) {
            id = model_topmost(model->previous_items, model->previous_item_count, event->x, event->y, true);
            if (event->scroll_phase == ScrollPhase::Begin) {
                model->gesture_id = id;
                model->is_gesture_horizontal = false;
                model->is_gesture_vertical = false;
                model->gesture_x = 0.0f;
                model->gesture_y = 0.0f;
            }
        } else {
            id = model->gesture_id;
        }
        uint32_t control = model_control_of(id);
        if (control == INVALID_INDEX) return;
        if (event->scroll_phase == ScrollPhase::Single) {
            model->scroll_x[control] += event->delta_x;
            model->scroll_y[control] += event->delta_y;
            return;
        }
        // The fixtures of these tests have one pixel per point.
        if (model->is_gesture_horizontal) {
            model->scroll_x[control] += event->delta_x;
        } else if (model->is_gesture_vertical) {
            model->scroll_y[control] += event->delta_y;
        } else {
            model->gesture_x += event->delta_x;
            model->gesture_y += event->delta_y;
            bool is_far_enough =
                fabsf(model->gesture_x) >= UI_SCROLL_AXIS_DISTANCE || fabsf(model->gesture_y) >= UI_SCROLL_AXIS_DISTANCE;
            model->is_gesture_horizontal = is_far_enough && fabsf(model->gesture_x) > fabsf(model->gesture_y);
            model->is_gesture_vertical = is_far_enough && !model->is_gesture_horizontal;
            if (model->is_gesture_horizontal) {
                model->scroll_x[control] += model->gesture_x;
            } else {
                model->scroll_y[control] += event->delta_y;
            }
        }
        return;
    }
    model->x = event->x;
    model->y = event->y;
    model->is_inside = true;
    uint64_t topmost = model_topmost(model->previous_items, model->previous_item_count, event->x, event->y, false);
    ModelEvent record = {};
    record.x = event->x;
    record.y = event->y;
    record.button = event->button;
    bool is_left = event->button == PointerButton::Left;
    if (event->kind == PlatformEventKind::PointerPress) {
        record.kind = UiPointerEventKind::Press;
        record.item_id = is_left || model->pressed_id == 0 ? topmost : model->pressed_id;
        if (is_left) {
            model->pressed_id = topmost;
            model->pressed_press_count = event->press_count;
            uint32_t control = model_control_of(topmost);
            if (control != INVALID_INDEX) {
                model->states[control].was_pressed = true;
                model->states[control].press_count = event->press_count;
                model->states[control].modifiers = event->modifiers;
            }
        }
    } else if (event->kind == PlatformEventKind::PointerRelease) {
        record.kind = UiPointerEventKind::Release;
        record.item_id = is_left || model->pressed_id != 0 ? model->pressed_id : topmost;
        if (is_left) {
            uint32_t control = model_control_of(model->pressed_id);
            if (control != INVALID_INDEX && topmost == model->pressed_id) {
                model->states[control].was_activated = true;
                if (!model->states[control].was_pressed) {
                    model->states[control].press_count = model->pressed_press_count;
                    model->states[control].modifiers = event->modifiers;
                }
            }
            model->pressed_id = 0;
        }
    } else {
        record.kind = UiPointerEventKind::Move;
        record.button = PointerButton::Left;
        record.item_id = model->pressed_id != 0 ? model->pressed_id : topmost;
    }
    record.is_over_item = record.item_id != 0 && record.item_id == topmost;
    model->hovered_id = model->pressed_id != 0 && model->pressed_id != topmost ? 0 : topmost;
    ASSERT(model->event_count < MODEL_EVENT_LIMIT);
    model->events[model->event_count] = record;
    model->event_count += 1;
}

static void model_item(PointerModel *model, uint32_t control, Rectangle rectangle, Rectangle clip, bool is_scrollable) {
    ModelItem item = {};
    item.id = model_control_id(control);
    item.x0 = maximum(rectangle.x, clip.x);
    item.y0 = maximum(rectangle.y, clip.y);
    item.x1 = minimum(rectangle.x + rectangle.width, clip.x + clip.width);
    item.y1 = minimum(rectangle.y + rectangle.height, clip.y + clip.height);
    item.is_scrollable = is_scrollable;
    model->states[control].is_hovered = model->hovered_id == item.id;
    model->states[control].is_pressed = model->pressed_id == item.id;
    if (!(item.x0 < item.x1 && item.y0 < item.y1)) return;
    model->items[model->item_count] = item;
    model->item_count += 1;
}

static bool model_end_frame(PointerModel *model) {
    uint64_t topmost = model->is_inside ? model_topmost(model->items, model->item_count, model->x, model->y, false) : 0;
    uint64_t hovered_id = model->pressed_id != 0 && model->pressed_id != topmost ? 0 : topmost;
    bool is_changed = hovered_id != model->hovered_id;
    model->hovered_id = hovered_id;
    return is_changed;
}

static bool states_are_equal(UiItemState a, UiItemState b) {
    if (a.is_hovered != b.is_hovered || a.is_pressed != b.is_pressed || a.was_pressed != b.was_pressed ||
        a.was_activated != b.was_activated) {
        return false;
    }
    if (!a.was_pressed && !a.was_activated) return true;
    return a.press_count == b.press_count && a.modifiers == b.modifiers;
}

static float random_coordinate(uint64_t *state, float size) {
    return (float)random_below(state, (uint32_t)size / 10 + 4) * 10.0f - 20.0f;
}

static bool pointer_round(Fixture *fixture, uint64_t seed) {
    uint64_t state = seed;
    PointerModel model_storage = {};
    PointerModel *model = &model_storage;
    Rectangle rectangles[MODEL_CONTROL_COUNT];
    bool is_scrollable[MODEL_CONTROL_COUNT];
    bool is_shown[MODEL_CONTROL_COUNT];
    for (uint32_t control = 0; control < MODEL_CONTROL_COUNT; control += 1) {
        rectangles[control] = {random_coordinate(&state, FRAME_WIDTH), random_coordinate(&state, FRAME_HEIGHT),
                               (float)(random_below(&state, 20) + 1) * 10.0f, (float)(random_below(&state, 15) + 1) * 10.0f};
        is_scrollable[control] = random_below(&state, 3) == 0;
        is_shown[control] = random_below(&state, 4) != 0;
    }
    bool is_matching = true;
    uint32_t frame_count = 30 + random_below(&state, 40);
    for (uint32_t frame = 0; frame < frame_count && is_matching; frame += 1) {
        fixture_begin_frame(fixture);
        model_begin_frame(model);
        uint32_t event_count = random_below(&state, 3) == 0 ? 0 : random_below(&state, MODEL_EVENT_LIMIT + 1);
        for (uint32_t index = 0; index < event_count; index += 1) {
            PlatformEvent event = {};
            uint32_t choice = random_below(&state, 20);
            event.x = random_coordinate(&state, FRAME_WIDTH) + 5.0f;
            event.y = random_coordinate(&state, FRAME_HEIGHT) + 5.0f;
            // Most events stay near the last one, as a real pointer does.
            if (random_below(&state, 3) != 0) {
                event.x = model->x + (float)random_below(&state, 3) * 10.0f - 10.0f;
                event.y = model->y;
            }
            event.modifiers = (uint8_t)random_below(&state, 16);
            event.button = (PointerButton)(random_below(&state, 4) == 0 ? 1 + random_below(&state, 2) : 0);
            if (choice < 6) {
                event.kind = PlatformEventKind::PointerPress;
                event.press_count = (uint8_t)(1 + random_below(&state, 3));
            } else if (choice < 12) {
                event.kind = PlatformEventKind::PointerRelease;
            } else if (choice < 16) {
                event.kind = PlatformEventKind::PointerMove;
            } else if (choice < 17) {
                event.kind = PlatformEventKind::PointerLeave;
            } else if (choice < 18) {
                event.kind = PlatformEventKind::WindowFocus;
                event.is_focused = random_below(&state, 2) == 0;
            } else {
                event.kind = PlatformEventKind::Scroll;
                event.scroll_phase = (ScrollPhase)random_below(&state, 5);
                event.delta_y = (float)random_below(&state, 9) - 4.0f;
                // Sideways as fingers go: mostly a little, sometimes as far as down or further.
                uint32_t sideways = random_below(&state, 4);
                if (sideways == 1) event.delta_x = (float)random_below(&state, 3) - 1.0f;
                if (sideways >= 2) event.delta_x = ((float)random_below(&state, 13) - 6.0f) / (sideways == 2 ? 2.0f : 1.0f);
            }
            is_matching = is_matching && ui_handle_event(&fixture->ui, &event);
            model_handle_event(model, &event);
        }

        // Controls come and go, move, and change their order.
        for (uint32_t control = 0; control < MODEL_CONTROL_COUNT; control += 1) {
            if (random_below(&state, 12) == 0) is_shown[control] = !is_shown[control];
            if (random_below(&state, 16) == 0) rectangles[control].x += 10.0f;
        }
        bool is_reversed = random_below(&state, 8) == 0;
        bool is_clipped = random_below(&state, 4) == 0;
        Rectangle clip = {0.0f, 0.0f, FRAME_WIDTH, FRAME_HEIGHT};
        if (is_clipped) {
            clip = {(float)random_below(&state, 20) * 10.0f, (float)random_below(&state, 15) * 10.0f,
                    (float)random_below(&state, 30) * 10.0f, (float)random_below(&state, 20) * 10.0f};
            draw_list_push_clip(&fixture->list, clip);
            clip.width = minimum(clip.width, FRAME_WIDTH - clip.x);
            clip.height = minimum(clip.height, FRAME_HEIGHT - clip.y);
        }
        for (uint32_t index = 0; index < MODEL_CONTROL_COUNT && is_matching; index += 1) {
            uint32_t control = is_reversed ? MODEL_CONTROL_COUNT - 1 - index : index;
            if (!is_shown[control]) continue;
            uint64_t id = model_control_id(control);
            UiItemState actual = ui_item(&fixture->ui, id, rectangles[control], is_scrollable[control]);
            model_item(model, control, rectangles[control], clip, is_scrollable[control]);
            is_matching = states_are_equal(actual, model->states[control]);

            UiPointerEvent events[MODEL_EVENT_LIMIT];
            uint32_t actual_count = ui_item_pointer_events(&fixture->ui, id, events, MODEL_EVENT_LIMIT);
            uint32_t expected_count = 0;
            for (uint32_t event_index = 0; event_index < model->event_count && is_matching; event_index += 1) {
                const ModelEvent *expected = &model->events[event_index];
                if (expected->item_id != id) continue;
                is_matching = expected_count < actual_count && events[expected_count].kind == expected->kind &&
                              events[expected_count].button == expected->button &&
                              events[expected_count].is_over_item == expected->is_over_item &&
                              events[expected_count].x == expected->x && events[expected_count].y == expected->y;
                expected_count += 1;
            }
            is_matching = is_matching && expected_count == actual_count;

            float delta_x = 0.0f;
            float delta_y = 0.0f;
            bool is_scrolled = ui_item_scroll(&fixture->ui, id, &delta_x, &delta_y);
            is_matching = is_matching &&
                          is_scrolled == (model->scroll_x[control] != 0.0f || model->scroll_y[control] != 0.0f) &&
                          delta_x == model->scroll_x[control] && delta_y == model->scroll_y[control];
        }
        if (is_clipped) draw_list_pop_clip(&fixture->list);
        ui_end_frame(&fixture->ui);
        bool needs_another_frame = model_end_frame(model);
        is_matching = is_matching && fixture->ui.needs_another_frame == needs_another_frame &&
                      fixture->ui.hovered_item_id == model->hovered_id && fixture->ui.pressed_item_id == model->pressed_id &&
                      fixture->ui.items.count == model->item_count;
        if (!is_matching) printf("pointer_round: seed %llu frame %u\n", (unsigned long long)seed, frame);
    }
    return is_matching;
}

static void test_pointer_against_model() {
    Fixture fixture = {};
    fixture_create(&fixture, 1.0f);
    uint32_t round_count = memory_is_guarded() ? 300 : 3000;
    for (uint32_t round = 0; round < round_count; round += 1) {
        bool is_matching = pointer_round(&fixture, 0x9E1 + round);
        CHECK(is_matching);
        if (!is_matching) break;
        // The next round starts with nothing held and nothing shown.
        PlatformEvent focus = {};
        focus.kind = PlatformEventKind::WindowFocus;
        fixture_begin_frame(&fixture);
        ui_handle_event(&fixture.ui, &focus);
        PlatformEvent leave = {};
        leave.kind = PlatformEventKind::PointerLeave;
        ui_handle_event(&fixture.ui, &leave);
        ui_end_frame(&fixture.ui);
        fixture.ui.scroll_gesture_item_id = 0;
        fixture.ui.pointer_x = 0.0f;
        fixture.ui.pointer_y = 0.0f;
    }
    fixture_destroy(&fixture);
}

static PlatformEvent pointer_event(PlatformEventKind kind, float x, float y) {
    PlatformEvent event = {};
    event.kind = kind;
    event.x = x;
    event.y = y;
    event.press_count = 1;
    return event;
}

// A control that did not fit into the items covers another one: a press on it must not go through
// to the covered control, which the user did not press.
static void test_item_limit_covers() {
    Fixture fixture = {};
    fixture_create(&fixture, 1.0f);
    uint64_t covered_id = ui_id(string_literal("covered"), 0);
    uint64_t top_id = ui_id(string_literal("top"), 0);
    for (uint32_t frame = 0; frame < 4; frame += 1) {
        fixture_begin_frame(&fixture);
        if (frame == 1 || frame == 2) {
            float position = frame == 1 ? 100.0f : 10.0f;
            PlatformEvent press = pointer_event(PlatformEventKind::PointerPress, position, position);
            PlatformEvent release = pointer_event(PlatformEventKind::PointerRelease, position, position);
            PlatformEvent wheel = pointer_event(PlatformEventKind::Scroll, position, position);
            wheel.delta_y = 3.0f;
            CHECK(ui_handle_event(&fixture.ui, &press) && ui_handle_event(&fixture.ui, &release));
            CHECK(ui_handle_event(&fixture.ui, &wheel));
        }
        UiItemState covered = ui_item(&fixture.ui, covered_id, {0.0f, 0.0f, 200.0f, 200.0f}, true);
        for (uint32_t index = 0; index < UI_ITEM_LIMIT - 1; index += 1) {
            ui_item(&fixture.ui, ui_id(string_literal("filler"), index), {300.0f, 0.0f, 1.0f, 1.0f}, false);
        }
        UiItemState top = ui_item(&fixture.ui, top_id, {50.0f, 50.0f, 100.0f, 100.0f}, false);
        float delta_x = 0.0f;
        float delta_y = 0.0f;
        bool is_scrolled = ui_item_scroll(&fixture.ui, covered_id, &delta_x, &delta_y);
        ui_end_frame(&fixture.ui);
        CHECK(fixture.ui.items.count == UI_ITEM_LIMIT);
        CHECK(!top.was_pressed && !top.was_activated && !top.is_hovered);
        // Under the control without an item nothing reacts; beside it everything does.
        CHECK(covered.was_pressed == (frame == 2) && covered.was_activated == (frame == 2));
        CHECK(covered.is_hovered == (frame == 2 || frame == 3));
        CHECK(is_scrolled == (frame == 2));
        CHECK(!fixture.ui.needs_another_frame);
    }
    fixture_destroy(&fixture);

    // Without ui_create there are no items at all, and nothing is written.
    Ui ui = {};
    DrawList list = {};
    draw_list_create(&list);
    draw_list_begin(&list, FRAME_WIDTH, FRAME_HEIGHT);
    ui.draw_list = &list;
    UiItemState state = ui_item(&ui, top_id, {50.0f, 50.0f, 100.0f, 100.0f}, false);
    CHECK(!state.is_hovered && ui.items.count == 0);
    draw_list_destroy(&list);
}

// What the mutation check found untested: which Move gives way at the limit, a press count of 0,
// and the bound of a sum of scroll deltas.
static void test_event_edges() {
    Fixture fixture = {};
    fixture_create(&fixture, 1.0f);
    uint64_t id = ui_id(string_literal("item"), 0);
    Rectangle rectangle = {0.0f, 0.0f, 100.0f, 100.0f};
    fixture_begin_frame(&fixture);
    ui_item(&fixture.ui, id, rectangle, true);
    ui_end_frame(&fixture.ui);

    // A full frame whose last event is not a Move: a further Move takes the place of the oldest one.
    fixture_begin_frame(&fixture);
    PlatformEvent first_move = pointer_event(PlatformEventKind::PointerMove, 1.0f, 1.0f);
    PlatformEvent second_move = pointer_event(PlatformEventKind::PointerMove, 2.0f, 2.0f);
    PlatformEvent press = pointer_event(PlatformEventKind::PointerPress, 50.0f, 50.0f);
    PlatformEvent release = pointer_event(PlatformEventKind::PointerRelease, 50.0f, 50.0f);
    CHECK(ui_handle_event(&fixture.ui, &first_move) && ui_handle_event(&fixture.ui, &second_move));
    for (uint32_t index = 0; index < (UI_POINTER_EVENT_LIMIT - 2) / 2; index += 1) {
        CHECK(ui_handle_event(&fixture.ui, &press) && ui_handle_event(&fixture.ui, &release));
    }
    PlatformEvent last_move = pointer_event(PlatformEventKind::PointerMove, 7.0f, 8.0f);
    CHECK(ui_handle_event(&fixture.ui, &last_move));
    CHECK(fixture.ui.pointer_event_count == UI_POINTER_EVENT_LIMIT);
    CHECK(fixture.ui.pointer_events[0].kind == UiPointerEventKind::Move && fixture.ui.pointer_events[0].x == 2.0f);
    CHECK(fixture.ui.pointer_events[1].kind == UiPointerEventKind::Press);
    UiPointerEvent last = fixture.ui.pointer_events[UI_POINTER_EVENT_LIMIT - 1];
    CHECK(last.kind == UiPointerEventKind::Move && last.x == 7.0f && last.y == 8.0f && last.item_id == id);
    ui_item(&fixture.ui, id, rectangle, true);
    ui_end_frame(&fixture.ui);

    // A press that says it is the 0th counts as a single press.
    fixture_begin_frame(&fixture);
    press.press_count = 0;
    CHECK(ui_handle_event(&fixture.ui, &press) && ui_handle_event(&fixture.ui, &release));
    UiItemState state = ui_item(&fixture.ui, id, rectangle, true);
    CHECK(state.was_pressed && state.was_activated && state.press_count == 1);
    CHECK(fixture.ui.pointer_events[0].press_count == 1 && fixture.ui.pointer_events[1].press_count == 1);
    ui_end_frame(&fixture.ui);

    // A second press without a release in between begins anew where it lands; what was held gets
    // no Release.
    uint64_t other_id = ui_id(string_literal("other"), 0);
    Rectangle other_rectangle = {200.0f, 0.0f, 100.0f, 100.0f};
    PlatformEvent other_press = pointer_event(PlatformEventKind::PointerPress, 250.0f, 50.0f);
    PlatformEvent other_release = pointer_event(PlatformEventKind::PointerRelease, 250.0f, 50.0f);
    press.press_count = 1;
    for (uint32_t frame = 0; frame < 3; frame += 1) {
        fixture_begin_frame(&fixture);
        if (frame == 1) CHECK(ui_handle_event(&fixture.ui, &press) && ui_handle_event(&fixture.ui, &other_press));
        if (frame == 2) CHECK(ui_handle_event(&fixture.ui, &other_release));
        state = ui_item(&fixture.ui, id, rectangle, true);
        UiItemState other_state = ui_item(&fixture.ui, other_id, other_rectangle, false);
        UiPointerEvent events[4];
        uint32_t event_count = ui_item_pointer_events(&fixture.ui, id, events, 4);
        ui_end_frame(&fixture.ui);
        CHECK(state.was_pressed == (frame == 1) && !state.is_pressed && !state.was_activated);
        CHECK(event_count == (frame == 1 ? 1u : 0u) && (event_count == 0 || events[0].kind == UiPointerEventKind::Press));
        CHECK(other_state.was_pressed == (frame == 1) && other_state.is_pressed == (frame == 1));
        CHECK(other_state.was_activated == (frame == 2));
    }

    // However many absurd deltas arrive, their sum stays what one of them may be.
    fixture_begin_frame(&fixture);
    PlatformEvent wheel = pointer_event(PlatformEventKind::Scroll, 50.0f, 50.0f);
    wheel.delta_x = 3.0e38f;
    wheel.delta_y = -INFINITY;
    for (uint32_t index = 0; index < 1000; index += 1) CHECK(ui_handle_event(&fixture.ui, &wheel));
    float delta_x = 0.0f;
    float delta_y = 0.0f;
    CHECK(ui_item_scroll(&fixture.ui, id, &delta_x, &delta_y));
    CHECK(delta_x == 1.0e9f && delta_y == -1.0e9f);
    wheel.delta_x = -5.0e6f;
    wheel.delta_y = 7.0e6f;
    CHECK(ui_handle_event(&fixture.ui, &wheel));
    CHECK(ui_item_scroll(&fixture.ui, id, &delta_x, &delta_y));
    CHECK(delta_x < 1.0e9f && delta_y > -1.0e9f);
    ui_end_frame(&fixture.ui);
    fixture_destroy(&fixture);
}

// A popup that appears over an item that is held, and over a list in the middle of a scroll
// gesture: both keep what they have until the release and the end of the gesture, the held item is
// not activated by a release it cannot be seen under, and nothing new begins underneath.
static void test_popup_over_held_and_scrolled() {
    Fixture fixture = {};
    fixture_create(&fixture, 1.0f);
    uint64_t button_id = ui_id(string_literal("button"), 0);
    uint64_t list_id = ui_id(string_literal("list"), 0);
    uint64_t popup_id = ui_id(string_literal("popup"), 0);
    Rectangle button_rectangle = {10.0f, 10.0f, 80.0f, 30.0f};
    Rectangle list_rectangle = {10.0f, 100.0f, 200.0f, 150.0f};
    Rectangle popup_rectangle = {5.0f, 5.0f, 300.0f, 280.0f};
    PlatformEvent press = pointer_event(PlatformEventKind::PointerPress, 50.0f, 25.0f);
    PlatformEvent move = pointer_event(PlatformEventKind::PointerMove, 55.0f, 25.0f);
    PlatformEvent release = pointer_event(PlatformEventKind::PointerRelease, 55.0f, 25.0f);
    PlatformEvent scroll = pointer_event(PlatformEventKind::Scroll, 100.0f, 150.0f);
    scroll.delta_y = 4.0f;
    for (uint32_t frame = 0; frame < 7; frame += 1) {
        fixture_begin_frame(&fixture);
        scroll.scroll_phase = frame == 1 ? ScrollPhase::Begin : frame == 4 ? ScrollPhase::End : ScrollPhase::Continue;
        if (frame >= 5) scroll.scroll_phase = frame == 5 ? ScrollPhase::Begin : ScrollPhase::Single;
        if (frame == 1) CHECK(ui_handle_event(&fixture.ui, &press));
        if (frame == 3) CHECK(ui_handle_event(&fixture.ui, &move));
        if (frame == 4) CHECK(ui_handle_event(&fixture.ui, &release));
        if (frame == 5) CHECK(ui_handle_event(&fixture.ui, &press) && ui_handle_event(&fixture.ui, &release));
        if (frame >= 1) CHECK(ui_handle_event(&fixture.ui, &scroll));
        UiItemState button = ui_item(&fixture.ui, button_id, button_rectangle, false);
        ui_item(&fixture.ui, list_id, list_rectangle, true);
        float delta_x = 0.0f;
        float delta_y = 0.0f;
        bool is_list_scrolled = ui_item_scroll(&fixture.ui, list_id, &delta_x, &delta_y);
        bool was_pressed_outside = false;
        bool is_popup_scrolled = false;
        float popup_delta_y = 0.0f;
        if (frame >= 2) {
            was_pressed_outside = ui_popup_begin(&fixture.ui, popup_id, popup_rectangle);
            is_popup_scrolled = ui_item_scroll(&fixture.ui, popup_id, &delta_x, &popup_delta_y);
            ui_popup_end(&fixture.ui);
        }
        ui_end_frame(&fixture.ui);
        CHECK(!was_pressed_outside && !button.was_activated);
        // Held from its press to its release, popup or not; hovered only while it can be seen.
        CHECK(button.is_pressed == (frame >= 1 && frame <= 3) && button.was_pressed == (frame == 1));
        CHECK(button.is_hovered == (frame == 1 || frame == 2));
        // The gesture that began on the list stays with it to its end; the next one is the popup's.
        CHECK(is_list_scrolled == (frame >= 1 && frame <= 4) && (!is_list_scrolled || delta_y == 4.0f));
        CHECK(is_popup_scrolled == (frame >= 5) && (!is_popup_scrolled || popup_delta_y == 4.0f));
    }
    fixture_destroy(&fixture);
}

// A press whose release another window or a system panel takes must not hold its item for ever.
static void test_focus_loss() {
    Fixture fixture = {};
    fixture_create(&fixture, 1.0f);
    uint64_t first_id = ui_id(string_literal("first"), 0);
    uint64_t second_id = ui_id(string_literal("second"), 0);
    Rectangle first_rectangle = {0.0f, 0.0f, 100.0f, 100.0f};
    Rectangle second_rectangle = {200.0f, 0.0f, 100.0f, 100.0f};
    PlatformEvent press = pointer_event(PlatformEventKind::PointerPress, 50.0f, 50.0f);
    PlatformEvent release = pointer_event(PlatformEventKind::PointerRelease, 50.0f, 50.0f);
    PlatformEvent move = pointer_event(PlatformEventKind::PointerMove, 250.0f, 50.0f);
    PlatformEvent focus_loss = {};
    focus_loss.kind = PlatformEventKind::WindowFocus;
    PlatformEvent focus_gain = focus_loss;
    focus_gain.is_focused = true;
    for (uint32_t frame = 0; frame < 5; frame += 1) {
        fixture_begin_frame(&fixture);
        if (frame == 1) CHECK(ui_handle_event(&fixture.ui, &press));
        if (frame == 2) CHECK(ui_handle_event(&fixture.ui, &focus_gain) && ui_handle_event(&fixture.ui, &focus_loss));
        if (frame == 3) CHECK(ui_handle_event(&fixture.ui, &release) && ui_handle_event(&fixture.ui, &move));
        if (frame == 4) CHECK(ui_handle_event(&fixture.ui, &focus_loss));
        UiItemState first = ui_item(&fixture.ui, first_id, first_rectangle, false);
        UiItemState second = ui_item(&fixture.ui, second_id, second_rectangle, false);
        UiPointerEvent events[4];
        uint32_t event_count = ui_item_pointer_events(&fixture.ui, first_id, events, 4);
        ui_end_frame(&fixture.ui);
        CHECK(first.is_pressed == (frame == 1) && !first.was_activated && !second.was_activated);
        CHECK(first.is_hovered == (frame == 1 || frame == 2));
        CHECK(second.is_hovered == (frame >= 3));
        CHECK(event_count == (frame == 1 || frame == 2 ? 1u : 0u));
        if (frame == 2 && event_count == 1) {
            CHECK(events[0].kind == UiPointerEventKind::Release && events[0].button == PointerButton::Left);
            CHECK(!events[0].is_over_item && events[0].x == 50.0f && events[0].y == 50.0f && events[0].press_count == 1);
        }
        CHECK(fixture.ui.pointer_event_count == (frame == 0 || frame == 4 ? 0u : frame == 3 ? 2u : 1u));
    }

    // With no room for the release the loss of the focus is refused like a press, and changes nothing.
    fixture_begin_frame(&fixture);
    for (uint32_t index = 0; index < UI_POINTER_EVENT_LIMIT / 2; index += 1) {
        CHECK(ui_handle_event(&fixture.ui, &release) && ui_handle_event(&fixture.ui, &press));
    }
    CHECK(!ui_handle_event(&fixture.ui, &focus_loss));
    CHECK(fixture.ui.pressed_item_id == first_id && fixture.ui.pointer_event_count == UI_POINTER_EVENT_LIMIT);
    CHECK(ui_handle_event(&fixture.ui, &focus_gain));
    CHECK(ui_item(&fixture.ui, first_id, first_rectangle, false).is_pressed);
    ui_end_frame(&fixture.ui);
    fixture_begin_frame(&fixture);
    CHECK(ui_handle_event(&fixture.ui, &focus_loss));
    CHECK(!ui_item(&fixture.ui, first_id, first_rectangle, false).is_pressed);
    ui_end_frame(&fixture.ui);
    fixture_destroy(&fixture);
}

// The scrollbar: a thumb of whole pixels, and a drag that keeps the grip.

struct ScrollbarModel {
    Rectangle track;
    double thumb_height;
    double travel;
    double fraction;
    bool is_held;
    double grip;   // from the top of the thumb down to the pointer
    // A press met the thumb so close to half a pixel that the last bit of the fraction decides
    // where it is drawn: the model cannot tell whether the press was on it.
    bool is_undecided;
};

static double model_thumb_top(const ScrollbarModel *model) {
    return floor(model->travel * model->fraction + 0.5);
}

static void model_scrollbar_event(ScrollbarModel *model, const PlatformEvent *event) {
    bool is_left = event->button == PointerButton::Left;
    double y = (double)event->y - (double)model->track.y;
    if (event->kind == PlatformEventKind::PointerPress && is_left) {
        model->is_held = true;
        double thumb_top = model_thumb_top(model);
        double exact_top = model->travel * model->fraction + 0.5;
        if (fabs(exact_top - floor(exact_top + 0.5)) < 1.0e-9) model->is_undecided = true;
        if (y >= thumb_top && y < thumb_top + model->thumb_height) {
            model->grip = y - model->travel * model->fraction;
            return;
        }
        model->grip = model->thumb_height / 2.0;
    }
    if (model->is_held && model->travel > 0.0) model->fraction = clamp((y - model->grip) / model->travel, 0.0, 1.0);
    if (event->kind == PlatformEventKind::PointerRelease && is_left) model->is_held = false;
}

static bool scrollbar_shows(const Fixture *fixture, const ScrollbarModel *model, bool has_thumb) {
    const DrawList *list = &fixture->list;
    // The track, its edge along the left side, and the thumb beside the edge.
    if (list->instances.count != (has_thumb ? 3u : 2u)) return false;
    DrawInstance track = list->instances.items[0];
    if (track.x != model->track.x || track.y != model->track.y || track.width != model->track.width ||
        track.height != model->track.height) {
        return false;
    }
    float edge_width = fixture->ui.metrics.border;
    DrawInstance edge = list->instances.items[1];
    Color edge_color = fixture->theme.colors[(uint32_t)ThemeColor::Border];
    if (edge.x != model->track.x || edge.y != model->track.y || edge.width != edge_width ||
        edge.height != model->track.height || edge.color.red != edge_color.red || edge.color.green != edge_color.green ||
        edge.color.blue != edge_color.blue) {
        return false;
    }
    if (!has_thumb) return true;
    DrawInstance thumb = list->instances.items[2];
    return thumb.x == model->track.x + edge_width && thumb.width == model->track.width - edge_width &&
           (double)thumb.y == (double)model->track.y + model_thumb_top(model) && (double)thumb.height == model->thumb_height;
}

static void test_scrollbar_against_model() {
    Fixture fixture = {};
    fixture_create(&fixture, 2.0f);
    double row_height = ui_metrics(&fixture.atlas).row_height;
    uint64_t id = ui_id(string_literal("scrollbar"), 0);
    uint32_t round_count = memory_is_guarded() ? 300 : 3000;
    for (uint32_t round = 0; round < round_count; round += 1) {
        uint64_t seed = 0x5C2011 + round;
        uint64_t state = seed;
        ScrollbarModel model = {};
        model.track = {(float)random_below(&state, 300), (float)random_below(&state, 100), 16.0f,
                       (float)(1 + random_below(&state, 190))};
        // From a list of a billion rows to one that is all visible.
        double visible_fraction = random_below(&state, 8) == 0 ? 1.0e-9 : (double)random_below(&state, 1100) / 1000.0;
        model.thumb_height = minimum(maximum(floor((double)model.track.height * visible_fraction + 0.5), row_height),
                                     (double)model.track.height);
        model.travel = (double)model.track.height - model.thumb_height;
        model.fraction = (double)(random_next(&state) >> 11) / 9007199254740992.0;
        bool has_thumb = visible_fraction < 1.0;
        double fraction = model.fraction;
        bool is_matching = true;
        // The first frame shows the scrollbar; the later ones bring events aimed at it.
        for (uint32_t frame = 0; frame < 12 && is_matching; frame += 1) {
            fixture_begin_frame(&fixture);
            double start_fraction = model.fraction;
            uint32_t event_count = frame == 0 ? 0 : random_below(&state, 5);
            for (uint32_t index = 0; index < event_count; index += 1) {
                PlatformEvent event = {};
                uint32_t choice = random_below(&state, 8);
                event.kind = choice < 2   ? PlatformEventKind::PointerPress
                             : choice < 4 ? PlatformEventKind::PointerRelease
                                          : PlatformEventKind::PointerMove;
                event.button = random_below(&state, 6) == 0 ? PointerButton::Right : PointerButton::Left;
                event.press_count = 1;
                event.x = model.track.x + 5.0f;
                // Presses land on the track; whatever is held, the pointer goes anywhere.
                bool is_on_track = event.kind == PlatformEventKind::PointerPress || random_below(&state, 2) == 0;
                event.y = is_on_track ? model.track.y + (float)random_below(&state, (uint32_t)model.track.height * 4) / 4.0f
                                      : (float)random_below(&state, 400) - 50.0f;
                if (random_below(&state, 3) == 0) event.y = fixture.ui.pointer_y;
                bool is_left = event.button == PointerButton::Left;
                bool is_held = fixture.ui.pressed_item_id == id;
                // The left button is pressed only while it is not held.
                if (event.kind == PlatformEventKind::PointerPress && is_left && is_held) {
                    event.kind = PlatformEventKind::PointerMove;
                }
                bool is_addressed = is_held || rectangle_contains(model.track, event.x, event.y);
                // A release of the left button without a press goes nowhere.
                if (event.kind == PlatformEventKind::PointerRelease && is_left && !is_held) is_addressed = false;
                CHECK(ui_handle_event(&fixture.ui, &event));
                if (is_addressed && has_thumb) model_scrollbar_event(&model, &event);
            }
            bool is_changed = ui_scrollbar(&fixture.ui, id, model.track, visible_fraction, &fraction);
            ui_end_frame(&fixture.ui);
            if (model.is_undecided) break;
            is_matching = fabs(fraction - model.fraction) <= 1.0e-12 && is_changed == (fraction != start_fraction) &&
                          fraction >= 0.0 && fraction <= 1.0;
            // What the caller keeps is what the scrollbar gave it, and that is what the thumb shows.
            model.fraction = fraction;
            is_matching = is_matching && scrollbar_shows(&fixture, &model, has_thumb);
        }
        CHECK(is_matching);
        if (!is_matching) {
            printf("test_scrollbar_against_model: seed %llu\n", (unsigned long long)seed);
            break;
        }
        PlatformEvent focus_loss = {};
        focus_loss.kind = PlatformEventKind::WindowFocus;
        ui_handle_event(&fixture.ui, &focus_loss);
    }
    fixture_destroy(&fixture);
}

// A press on the thumb, and a release or a move that brings the pointer back to where it was pressed,
// leave the scroll fraction as it was to the last bit: in a list of a billion rows the smallest
// change of the fraction is many rows.
static void test_scrollbar_keeps_fraction() {
    Fixture fixture = {};
    fixture_create(&fixture, 2.0f);
    uint64_t id = ui_id(string_literal("scrollbar"), 0);
    Rectangle track = {300.0f, 20.0f, 16.0f, 250.0f};
    uint64_t state = 77;
    for (uint32_t round = 0; round < 2000; round += 1) {
        double start_fraction = (double)(random_next(&state) >> 11) / 9007199254740992.0;
        double fraction = start_fraction;
        fixture_begin_frame(&fixture);
        ui_scrollbar(&fixture.ui, id, track, 1.0e-9, &fraction);
        ui_end_frame(&fixture.ui);
        DrawInstance thumb = fixture.list.instances.items[2];
        // Every row of the thumb, the first and the last one too.
        float press_y = thumb.y + (float)random_below(&state, (uint32_t)thumb.height * 4) / 4.0f;
        if (round % 3 == 0) press_y = thumb.y;
        if (round % 3 == 1) press_y = thumb.y + thumb.height - 0.25f;
        PlatformEvent events[4] = {pointer_event(PlatformEventKind::PointerPress, 305.0f, press_y),
                                   pointer_event(PlatformEventKind::PointerMove, 305.0f, press_y + 37.0f),
                                   pointer_event(PlatformEventKind::PointerMove, 305.0f, press_y),
                                   pointer_event(PlatformEventKind::PointerRelease, 305.0f, press_y)};
        bool is_kept = true;
        for (uint32_t frame = 0; frame < 4; frame += 1) {
            fixture_begin_frame(&fixture);
            CHECK(ui_handle_event(&fixture.ui, &events[frame]));
            bool is_changed = ui_scrollbar(&fixture.ui, id, track, 1.0e-9, &fraction);
            ui_end_frame(&fixture.ui);
            if (frame == 1) {
                is_kept = is_kept && is_changed;
            } else if (frame == 2) {
                is_kept = is_kept && fraction == start_fraction;
            } else {
                is_kept = is_kept && !is_changed && fraction == start_fraction;
            }
        }
        CHECK(is_kept);
        if (!is_kept) {
            printf("test_scrollbar_keeps_fraction: round %u\n", round);
            break;
        }
    }
    fixture_destroy(&fixture);
}

// One frame presses two scrollbars, with a release between the presses or without one: the one
// pressed last is held and keeps its own grip, whichever is drawn first.
static void test_two_scrollbars_in_one_frame() {
    Fixture fixture = {};
    fixture_create(&fixture, 2.0f);
    uint64_t first_id = ui_id(string_literal("scrollbar"), 0);
    uint64_t second_id = ui_id(string_literal("scrollbar"), 1);
    Rectangle first_track = {100.0f, 0.0f, 16.0f, 280.0f};
    Rectangle second_track = {200.0f, 0.0f, 16.0f, 280.0f};
    for (uint32_t round = 0; round < 4; round += 1) {
        uint32_t order = round % 2;
        bool has_release = round < 2;
        double first_fraction = 0.0;
        double second_fraction = 0.5;
        for (uint32_t frame = 0; frame < 3; frame += 1) {
            fixture_begin_frame(&fixture);
            if (frame == 1) {
                // The second one is grabbed 10 pixels below the top of its thumb and stays held; the
                // first one is grabbed at another place of its thumb and let go.
                PlatformEvent events[3] = {pointer_event(PlatformEventKind::PointerPress, 205.0f, 80.0f),
                                           pointer_event(PlatformEventKind::PointerRelease, 205.0f, 80.0f),
                                           pointer_event(PlatformEventKind::PointerPress, 105.0f, 60.0f)};
                if (order == 0) {
                    events[0].x = 105.0f;
                    events[0].y = 60.0f;
                    events[1].x = 105.0f;
                    events[1].y = 60.0f;
                    events[2].x = 205.0f;
                    events[2].y = 80.0f;
                }
                for (uint32_t index = 0; index < 3; index += 1) {
                    if (index != 1 || has_release) CHECK(ui_handle_event(&fixture.ui, &events[index]));
                }
            }
            if (frame == 2) {
                PlatformEvent move = pointer_event(PlatformEventKind::PointerMove, 150.0f, order == 0 ? 90.0f : 70.0f);
                CHECK(ui_handle_event(&fixture.ui, &move));
            }
            // Thumbs of 140 pixels with 140 to travel: the first at 0, the second at 70.
            bool is_first_changed = ui_scrollbar(&fixture.ui, first_id, first_track, 0.5, &first_fraction);
            bool is_second_changed = ui_scrollbar(&fixture.ui, second_id, second_track, 0.5, &second_fraction);
            ui_end_frame(&fixture.ui);
            CHECK(is_first_changed == (frame == 2 && order == 1));
            CHECK(is_second_changed == (frame == 2 && order == 0));
        }
        // Moved by 10 pixels of 140.
        CHECK(fabs(first_fraction - (order == 1 ? 10.0 / 140.0 : 0.0)) < 1.0e-12);
        CHECK(fabs(second_fraction - (order == 0 ? 0.5 + 10.0 / 140.0 : 0.5)) < 1.0e-12);
        PlatformEvent release = pointer_event(PlatformEventKind::PointerRelease, 0.0f, 0.0f);
        fixture_begin_frame(&fixture);
        CHECK(ui_handle_event(&fixture.ui, &release));
        ui_end_frame(&fixture.ui);
    }
    fixture_destroy(&fixture);
}

// A track that is not a number or without end in the frame of a press, as a layout gone wrong for
// one frame gives it, and a pointer that is nowhere: what the scrollbar writes stays within [0, 1],
// in that frame and in the rest of the drag.
static void test_scrollbar_fraction_stays_a_number() {
    Fixture fixture = {};
    fixture_create(&fixture, 2.0f);
    uint64_t id = ui_id(string_literal("scrollbar"), 0);
    Rectangle track = {300.0f, 20.0f, 16.0f, 250.0f};
    const Rectangle BROKEN_TRACKS[] = {{300.0f, NAN, 16.0f, 250.0f},
                                       {300.0f, INFINITY, 16.0f, 250.0f},
                                       {300.0f, -INFINITY, 16.0f, 250.0f},
                                       {300.0f, 20.0f, 16.0f, INFINITY},
                                       {300.0f, 20.0f, 16.0f, NAN}};
    const double VISIBLE_FRACTIONS[] = {0.5, 0.0};
    const float POINTER_Y[] = {150.0f, INFINITY, -INFINITY, 150.0f};
    for (uint32_t track_index = 0; track_index < 5; track_index += 1) {
        for (uint32_t visible_index = 0; visible_index < 2; visible_index += 1) {
            double visible_fraction = VISIBLE_FRACTIONS[visible_index];
            double fraction = 0.25;
            bool is_sound = true;
            // Shown, pressed on the track below the thumb while the track is broken, dragged with
            // a whole track again, released.
            for (uint32_t frame = 0; frame < 7 && is_sound; frame += 1) {
                fixture_begin_frame(&fixture);
                PlatformEvent event = pointer_event(PlatformEventKind::PointerMove, 305.0f, 260.0f);
                if (frame == 1) event.kind = PlatformEventKind::PointerPress;
                if (frame >= 2 && frame <= 5) event.y = POINTER_Y[frame - 2];
                if (frame == 6) event.kind = PlatformEventKind::PointerRelease;
                if (frame >= 1) CHECK(ui_handle_event(&fixture.ui, &event));
                ui_scrollbar(&fixture.ui, id, frame == 1 ? BROKEN_TRACKS[track_index] : track, visible_fraction, &fraction);
                ui_end_frame(&fixture.ui);
                is_sound = fraction >= 0.0 && fraction <= 1.0;
            }
            CHECK(is_sound);
            if (!is_sound) printf("test_scrollbar_fraction_stays_a_number: track %u\n", track_index);

            // The next drag is a drag like any other: grabbed on the thumb and moved by 10 pixels.
            fixture_begin_frame(&fixture);
            ui_scrollbar(&fixture.ui, id, track, 0.5, &fraction);
            ui_end_frame(&fixture.ui);
            float thumb_y = fixture.list.instances.items[2].y;
            double start_fraction = fraction;
            double direction = start_fraction < 0.5 ? 1.0 : -1.0;
            PlatformEvent events[3] = {
                pointer_event(PlatformEventKind::PointerPress, 305.0f, thumb_y + 50.0f),
                pointer_event(PlatformEventKind::PointerMove, 305.0f, thumb_y + 50.0f + 10.0f * (float)direction),
                pointer_event(PlatformEventKind::PointerRelease, 305.0f, thumb_y + 50.0f + 10.0f * (float)direction)};
            fixture_begin_frame(&fixture);
            for (uint32_t index = 0; index < 3; index += 1) CHECK(ui_handle_event(&fixture.ui, &events[index]));
            CHECK(ui_scrollbar(&fixture.ui, id, track, 0.5, &fraction));
            ui_end_frame(&fixture.ui);
            CHECK(fabs(fraction - (start_fraction + direction * 10.0 / 125.0)) < 1.0e-12);
        }
    }
    fixture_destroy(&fixture);
}

// A scrollbar that is not drawn in the frame of its press and is drawn again while the button is
// held: it knows no place to drag from, so it stays where it is until the release, wherever an
// earlier drag began, and also when that drag ended in the very frame of the press. The press
// after that drags as ever.
static void test_scrollbar_press_in_frame_without_it() {
    Fixture fixture = {};
    fixture_create(&fixture, 2.0f);
    uint64_t id = ui_id(string_literal("scrollbar"), 0);
    Rectangle track = {300.0f, 20.0f, 16.0f, 250.0f};
    for (uint32_t variant = 0; variant < 2; variant += 1) {
        double fraction = 0.25;
        fixture_begin_frame(&fixture);
        ui_scrollbar(&fixture.ui, id, track, 0.5, &fraction);
        ui_end_frame(&fixture.ui);
        float thumb_y = fixture.list.instances.items[2].y;

        // A drag that is seen: grabbed on the thumb and moved by 10 pixels. In variant 0 it is
        // released in a frame of its own, in variant 1 in the frame of the next press.
        PlatformEvent release = pointer_event(PlatformEventKind::PointerRelease, 305.0f, thumb_y + 60.0f);
        for (uint32_t frame = 0; frame < 3 - variant; frame += 1) {
            PlatformEvent event = pointer_event(PlatformEventKind::PointerPress, 305.0f, thumb_y + 50.0f);
            if (frame == 1) event = pointer_event(PlatformEventKind::PointerMove, 305.0f, thumb_y + 60.0f);
            if (frame == 2) event = release;
            fixture_begin_frame(&fixture);
            CHECK(ui_handle_event(&fixture.ui, &event));
            CHECK(ui_scrollbar(&fixture.ui, id, track, 0.5, &fraction) == (frame == 1));
            ui_end_frame(&fixture.ui);
        }
        CHECK(fabs(fraction - (0.25 + 10.0 / 125.0)) < 1.0e-12);

        // The content is elsewhere by now, and the press comes in a frame without the scrollbar.
        PlatformEvent press = pointer_event(PlatformEventKind::PointerPress, 305.0f, 200.0f);
        fixture_begin_frame(&fixture);
        if (variant == 1) CHECK(ui_handle_event(&fixture.ui, &release));
        CHECK(ui_handle_event(&fixture.ui, &press));
        ui_end_frame(&fixture.ui);
        CHECK(fixture.ui.pressed_item_id == id);
        fraction = 0.9;
        const float POINTER_Y[] = {201.0f, 160.0f, 500.0f, 200.0f};
        for (uint32_t frame = 0; frame < 4; frame += 1) {
            PlatformEvent event = pointer_event(PlatformEventKind::PointerMove, 305.0f, POINTER_Y[frame]);
            if (frame == 3) event.kind = PlatformEventKind::PointerRelease;
            fixture_begin_frame(&fixture);
            CHECK(ui_handle_event(&fixture.ui, &event));
            CHECK(!ui_scrollbar(&fixture.ui, id, track, 0.5, &fraction));
            ui_end_frame(&fixture.ui);
            CHECK(fraction == 0.9);
        }

        thumb_y = fixture.list.instances.items[2].y;
        PlatformEvent events[3] = {pointer_event(PlatformEventKind::PointerPress, 305.0f, thumb_y + 50.0f),
                                   pointer_event(PlatformEventKind::PointerMove, 305.0f, thumb_y + 40.0f),
                                   pointer_event(PlatformEventKind::PointerRelease, 305.0f, thumb_y + 40.0f)};
        fixture_begin_frame(&fixture);
        for (uint32_t index = 0; index < 3; index += 1) CHECK(ui_handle_event(&fixture.ui, &events[index]));
        CHECK(ui_scrollbar(&fixture.ui, id, track, 0.5, &fraction));
        ui_end_frame(&fixture.ui);
        CHECK(fabs(fraction - (0.9 - 10.0 / 125.0)) < 1.0e-12);
    }
    fixture_destroy(&fixture);
}

// The text field: the text as a list of clusters, found from its start whenever they are needed.

constexpr uint32_t TEXT_MODEL_CLUSTER_LIMIT = UI_TEXT_FIELD_SIZE_LIMIT + 1;

struct TextModel {
    uint8_t bytes[UI_TEXT_FIELD_SIZE_LIMIT];
    uint32_t size;
    uint32_t anchor;
    uint32_t caret;
    uint8_t composition[UI_TEXT_FIELD_COMPOSITION_SIZE_LIMIT];
    uint32_t composition_size;
    // Derived by text_model_find_clusters: cluster `index` is the bytes [starts[index], starts[index + 1]).
    uint32_t starts[TEXT_MODEL_CLUSTER_LIMIT + 1];
    CodePointClass classes[TEXT_MODEL_CLUSTER_LIMIT];
    uint32_t cells[TEXT_MODEL_CLUSTER_LIMIT];
    uint32_t cluster_count;
};

static void text_model_find_clusters(TextModel *model) {
    model->cluster_count = 0;
    uint32_t offset = 0;
    while (offset < model->size) {
        Cluster cluster = cluster_next(model->bytes + offset, model->size - offset);
        model->starts[model->cluster_count] = offset;
        model->classes[model->cluster_count] = cluster_class(cluster);
        model->cells[model->cluster_count] = cluster.cell_count;
        model->cluster_count += 1;
        offset += cluster.size;
    }
    model->starts[model->cluster_count] = model->size;
}

// The index of the cluster that `offset` starts or lies in; cluster_count for the end of the text.
static uint32_t text_model_cluster_at(const TextModel *model, uint32_t offset) {
    uint32_t index = 0;
    while (index < model->cluster_count && model->starts[index + 1] <= offset) index += 1;
    return index;
}

static bool text_model_is_boundary(const TextModel *model, uint32_t offset) {
    return model->starts[text_model_cluster_at(model, offset)] == offset;
}

// Cleans as app/ui.h says and returns the size of the longest prefix of the cleaned text that ends
// at one of its cluster boundaries and has at most `room` bytes. `cleaned` has room for 3 bytes per
// byte looked at.
static uint32_t text_model_clean(String text, uint32_t room, uint8_t *cleaned) {
    uint64_t cleaned_size = 0;
    uint64_t offset = 0;
    while (offset < text.size && offset < UI_TEXT_FIELD_INSERT_SIZE_LIMIT) {
        DecodedCodePoint decoded = utf8_decode(text.data + offset, text.size - offset);
        uint32_t code_point = decoded.code_point;
        if (code_point == '\r' && offset + 1 < text.size && text.data[offset + 1] == '\n') {
            offset += 1;
            code_point = '\n';
        }
        if (code_point == '\r' || code_point == '\n' || code_point == '\t') {
            cleaned[cleaned_size] = ' ';
            cleaned_size += 1;
        } else if (code_point != INVALID_CODE_POINT && code_point >= 0x20 && !(code_point >= 0x7F && code_point <= 0x9F)) {
            memcpy(cleaned + cleaned_size, text.data + offset, decoded.size);
            cleaned_size += decoded.size;
        }
        offset += decoded.size;
    }
    uint64_t kept_size = 0;
    while (kept_size < cleaned_size) {
        Cluster cluster = cluster_next(cleaned + kept_size, cleaned_size - kept_size);
        if (kept_size + cluster.size > room) break;
        kept_size += cluster.size;
    }
    return (uint32_t)kept_size;
}

static void text_model_replace(TextModel *model, uint32_t start, uint32_t end, const uint8_t *bytes, uint32_t size) {
    uint8_t joined[UI_TEXT_FIELD_SIZE_LIMIT];
    ASSERT(model->size - (end - start) + size <= UI_TEXT_FIELD_SIZE_LIMIT);
    memcpy(joined, model->bytes, start);
    if (size > 0) memcpy(joined + start, bytes, size);
    memcpy(joined + start + size, model->bytes + end, model->size - end);
    model->size = model->size - (end - start) + size;
    memcpy(model->bytes, joined, model->size);
    text_model_find_clusters(model);
    model->caret = model->starts[text_model_cluster_at(model, start + size)];
    model->anchor = model->caret;
}

static void text_model_insert(TextModel *model, String text, uint8_t *cleaned) {
    uint32_t start = minimum(model->anchor, model->caret);
    uint32_t end = maximum(model->anchor, model->caret);
    uint32_t size = text_model_clean(text, UI_TEXT_FIELD_SIZE_LIMIT - (model->size - (end - start)), cleaned);
    model->composition_size = 0;
    text_model_replace(model, start, end, cleaned, size);
}

static void text_model_set_composition(TextModel *model, String text, uint8_t *cleaned) {
    model->composition_size = text_model_clean(text, UI_TEXT_FIELD_COMPOSITION_SIZE_LIMIT, cleaned);
    memcpy(model->composition, cleaned, model->composition_size);
    if (model->composition_size > 0 && model->anchor != model->caret) {
        text_model_replace(model, minimum(model->anchor, model->caret), maximum(model->anchor, model->caret), nullptr, 0);
    }
}

static uint32_t text_model_word_start(const TextModel *model, uint32_t index) {
    while (index > 0 && model->classes[index - 1] == CodePointClass::Whitespace) index -= 1;
    if (index == 0) return 0;
    CodePointClass word_class = model->classes[index - 1];
    while (index > 0 && model->classes[index - 1] == word_class) index -= 1;
    return index;
}

static uint32_t text_model_word_end(const TextModel *model, uint32_t index) {
    while (index < model->cluster_count && model->classes[index] == CodePointClass::Whitespace) index += 1;
    if (index == model->cluster_count) return index;
    CodePointClass word_class = model->classes[index];
    while (index < model->cluster_count && model->classes[index] == word_class) index += 1;
    return index;
}

static bool text_model_key(TextModel *model, Key key, uint8_t modifiers) {
    if ((modifiers & MODIFIER_CONTROL) != 0) return false;
    bool is_shift = (modifiers & MODIFIER_SHIFT) != 0;
    bool is_option = (modifiers & MODIFIER_OPTION) != 0;
    bool is_command = (modifiers & MODIFIER_COMMAND) != 0;
    uint32_t start = minimum(model->anchor, model->caret);
    uint32_t end = maximum(model->anchor, model->caret);
    uint32_t index = text_model_cluster_at(model, model->caret);
    uint32_t target = index;
    if (key == Key::A) {
        if (modifiers != MODIFIER_COMMAND) return false;
        model->anchor = 0;
        model->caret = model->size;
        return true;
    }
    if (key == Key::Backspace || key == Key::Delete) {
        if (start == end && key == Key::Backspace) {
            start = is_command ? 0 : model->starts[is_option ? text_model_word_start(model, index) : index - (index > 0)];
        } else if (start == end) {
            end = is_command ? model->size
                             : model->starts[is_option ? text_model_word_end(model, index)
                                                       : minimum(index + 1, model->cluster_count)];
        }
        text_model_replace(model, start, end, nullptr, 0);
        return true;
    }
    if (key == Key::Home || (key == Key::Left && is_command)) {
        target = 0;
    } else if (key == Key::End || (key == Key::Right && is_command)) {
        target = model->cluster_count;
    } else if (key == Key::Left) {
        target = is_option                   ? text_model_word_start(model, index)
                 : start != end && !is_shift ? text_model_cluster_at(model, start)
                                             : index - (index > 0);
    } else if (key == Key::Right) {
        target = is_option                   ? text_model_word_end(model, index)
                 : start != end && !is_shift ? text_model_cluster_at(model, end)
                                             : minimum(index + 1, model->cluster_count);
    } else {
        return false;
    }
    model->caret = model->starts[target];
    if (!is_shift) model->anchor = model->caret;
    return true;
}

// The offset the pointer chooses at `cell_position`, cells from the start of the text as shown;
// `hit_index` gets the cluster there.
static uint32_t text_model_hit(const TextModel *model, double cell_position, uint32_t composition_cell_count,
                               uint32_t *hit_index) {
    double cell = 0.0;
    for (uint32_t index = 0; index < model->cluster_count; index += 1) {
        if (model->starts[index] == model->caret) cell += composition_cell_count;
        double cell_end = cell + model->cells[index];
        if (cell_position < cell_end) {
            *hit_index = index;
            return cell_position < (cell + cell_end) / 2.0 ? model->starts[index] : model->starts[index + 1];
        }
        cell = cell_end;
    }
    *hit_index = model->cluster_count;
    return model->size;
}

static void text_model_press(TextModel *model, uint32_t offset, uint32_t hit_index, uint8_t press_count, bool is_shift) {
    if (press_count == 1) {
        model->caret = offset;
        if (!is_shift) model->anchor = offset;
    } else if (press_count == 2) {
        uint32_t first = minimum(hit_index, model->cluster_count - (model->cluster_count > 0));
        uint32_t last = first;
        while (first > 0 && model->classes[first - 1] == model->classes[first]) first -= 1;
        while (last < model->cluster_count && model->classes[last] == model->classes[minimum(hit_index, last)]) last += 1;
        model->anchor = model->starts[first];
        model->caret = model->starts[last];
    } else {
        model->anchor = 0;
        model->caret = model->size;
    }
}

static const String TEXT_PIECES[] = {
    string_literal("a"),
    string_literal("q"),
    string_literal("X"),
    string_literal("7"),
    string_literal("id"),
    string_literal("snake_case"),
    string_literal("two words"),
    string_literal(" "),
    string_literal("   "),
    string_literal("."),
    string_literal("->"),
    string_literal("()"),
    string_literal("_"),
    string_literal("\xC3\xBC"),
    string_literal("u\xCC\x88"),
    string_literal("\xCC\x88"),
    string_literal("\xCC\x88\xCC\x81\xCC\xA3"),
    string_literal("\xE6\x97\xA5\xE6\x9C\xAC"),
    string_literal("\xEA\xB0\x80"),
    string_literal("\xE3\x80\x80"),
    string_literal("\xF0\x9F\x99\x82"),
    string_literal("\xF0\x9F\x87\xAF\xF0\x9F\x87\xB5"),
    string_literal("\xF0\x9F\x87\xAF"),
    string_literal("\xF0\x9F\x87\xB5\xF0\x9F\x87\xAF\xF0\x9F\x87\xB5"),
    string_literal("\xF0\x9F\x91\x8B\xF0\x9F\x8F\xBB"),
    string_literal("\xF0\x9F\x8F\xBB"),
    string_literal("\xE2\x98\x80\xEF\xB8\x8F"),
    string_literal("\xEF\xB8\x8F"),
    string_literal("\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA7"),
    string_literal("\xE2\x80\x8D"),
    string_literal("\xF0\x9F\x91\xA7"),
    string_literal("\xF0\x9F\x91\xA8\xE2\x80\x8D"),
    string_literal("\xE2\x80\x8B"),
    string_literal("\xEF\xBB\xBF"),
    string_literal("\xC2\xA0"),
    string_literal("\xE2\x80\xA9"),
    string_literal("\xE0\xA4\x95\xE0\xA5\x8D\xE0\xA4\xB7"),
    string_literal("\xE0\xA5\x8D"),
    string_literal("\n"),
    string_literal("\r\n"),
    string_literal("\r"),
    string_literal("\t"),
    string_literal("\n\r"),
    string_literal("x\ty\r\nz"),
    string_literal("\x00"),
    string_literal("\x07"),
    string_literal("\x1B[1m"),
    string_literal("\x7F"),
    string_literal("\xC2\x80"),
    string_literal("\xC2\x9F"),
    string_literal("\xFE"),
    string_literal("\xBF"),
    string_literal("\xC2"),
    string_literal("\xE6\x97"),
    string_literal("\xF0\x9F\x99"),
    string_literal("\xED\xB0\x80"),
    string_literal("\xE0\x80\x80"),
    string_literal("\xF5\x80\x80\x80"),
};
constexpr uint32_t TEXT_PIECE_COUNT = sizeof(TEXT_PIECES) / sizeof(TEXT_PIECES[0]);

// Random text in a block of exactly its size, so that the guarded run faults on a read past it.
static String random_text(uint64_t *state, Arena *arena) {
    uint32_t kind = random_below(state, 24);
    uint32_t piece_count = kind == 0  ? 400 + random_below(state, 800)
                           : kind < 4 ? 10 + random_below(state, 80)
                                      : random_below(state, 4);
    uint64_t size = 0;
    uint8_t *bytes = arena_allocate(arena, (uint64_t)piece_count * 18 + UI_TEXT_FIELD_INSERT_SIZE_LIMIT + 4096, 1);
    if (kind == 1) {
        size = 1 + random_below(state, 2500);
        for (uint64_t index = 0; index < size; index += 1) bytes[index] = (uint8_t)random_next(state);
    } else if (kind == 2 && random_below(state, 4) == 0) {
        // More than is looked at: nothing but bytes that are dropped, then text.
        size = UI_TEXT_FIELD_INSERT_SIZE_LIMIT - 3 + random_below(state, 6);
        memset(bytes, random_below(state, 2) == 0 ? 0xFF : '\r', size);
        memcpy(bytes + size, "\nend", 4);
        size += 4;
    } else {
        uint32_t repeated_piece = kind == 3 ? random_below(state, TEXT_PIECE_COUNT) : TEXT_PIECE_COUNT;
        for (uint32_t index = 0; index < piece_count; index += 1) {
            uint32_t piece = repeated_piece < TEXT_PIECE_COUNT ? repeated_piece : random_below(state, TEXT_PIECE_COUNT);
            memcpy(bytes + size, TEXT_PIECES[piece].data, TEXT_PIECES[piece].size);
            size += TEXT_PIECES[piece].size;
        }
    }
    uint8_t *exact = arena_allocate(arena, maximum<uint64_t>(size, 1), 1);
    memcpy(exact, bytes, size);
    return {exact, size};
}

static bool text_field_is_sound(const UiTextField *field, TextModel *model) {
    text_model_find_clusters(model);
    if (field->size != model->size || memcmp(field->bytes, model->bytes, model->size) != 0) return false;
    if (field->anchor_offset != model->anchor || field->caret_offset != model->caret) return false;
    if (field->composition_size != model->composition_size ||
        memcmp(field->composition, model->composition, model->composition_size) != 0) {
        return false;
    }
    if (!utf8_is_valid({field->bytes, field->size}) || !utf8_is_valid({field->composition, field->composition_size})) {
        return false;
    }
    for (uint32_t offset = 0; offset < field->size; offset += 1) {
        if (field->bytes[offset] < 0x20 || field->bytes[offset] == 0x7F) return false;
        if (field->bytes[offset] == 0xC2 && field->bytes[offset + 1] < 0xA0) return false;
    }
    return text_model_is_boundary(model, field->anchor_offset) && text_model_is_boundary(model, field->caret_offset);
}

constexpr Key TEXT_KEYS[] = {Key::Left,      Key::Right,  Key::Left, Key::Right, Key::Home,   Key::End,
                             Key::Backspace, Key::Delete, Key::A,    Key::Up,    Key::Return, Key::V};

static void test_text_field_against_own_model() {
    Fixture fixture = {};
    fixture_create(&fixture, 1.0f);
    Arena arena = arena_create(8 << 20);
    UiMetrics metrics = ui_metrics(&fixture.atlas);
    uint8_t *cleaned = arena_allocate(&arena, 3 * (UI_TEXT_FIELD_INSERT_SIZE_LIMIT + 16), 1);
    uint64_t arena_mark = arena.used_size;
    uint64_t id = ui_id(string_literal("field"), 0);
    uint32_t round_count = memory_is_guarded() ? 40 : 400;
    for (uint32_t round = 0; round < round_count; round += 1) {
        uint64_t seed = 0xF1E1D + round;
        uint64_t state = seed;
        UiTextField field = {};
        TextModel model = {};
        uint32_t visible_cell_count = random_below(&state, 30);
        Rectangle rectangle = {40.0f, 30.0f,
                               2.0f * (metrics.border + metrics.padding_x) + (float)visible_cell_count * metrics.cell_width +
                                   (float)random_below(&state, (uint32_t)metrics.cell_width),
                               metrics.row_height};
        float text_x = floorf(rectangle.x + metrics.border + metrics.padding_x);
        bool is_matching = true;
        uint32_t step = 0;
        for (; step < 300 && is_matching; step += 1) {
            arena_rewind(&arena, arena_mark);
            uint64_t generation = field.text_generation;
            uint8_t bytes_before[UI_TEXT_FIELD_SIZE_LIMIT];
            uint32_t size_before = field.size;
            memcpy(bytes_before, field.bytes, field.size);
            uint32_t choice = random_below(&state, 16);
            if (choice < 4) {
                String text = random_text(&state, &arena);
                ui_text_field_insert_text(&field, text);
                text_model_insert(&model, text, cleaned);
            } else if (choice < 5) {
                String text = random_text(&state, &arena);
                ui_text_field_set_text(&field, text);
                model.size = text_model_clean(text, UI_TEXT_FIELD_SIZE_LIMIT, cleaned);
                memcpy(model.bytes, cleaned, model.size);
                model.anchor = model.size;
                model.caret = model.size;
            } else if (choice < 6) {
                String text = random_below(&state, 3) == 0 ? String{} : random_text(&state, &arena);
                ui_text_field_set_composition(&field, text);
                text_model_set_composition(&model, text, cleaned);
            } else if (choice < 12) {
                Key key = TEXT_KEYS[random_below(&state, sizeof(TEXT_KEYS) / sizeof(TEXT_KEYS[0]))];
                uint8_t modifiers = random_below(&state, 3) == 0 ? (uint8_t)random_below(&state, 16)
                                                                 : (uint8_t)(random_below(&state, 2) * MODIFIER_SHIFT);
                if (key == Key::A && random_below(&state, 2) == 0) modifiers = MODIFIER_COMMAND;
                is_matching = ui_text_field_handle_key(&field, key, modifiers) == text_model_key(&model, key, modifiers);
            } else if (choice < 13) {
                ui_text_field_select_all(&field);
                model.anchor = 0;
                model.caret = model.size;
            } else {
                // The pointer: one frame shows the field, the next one brings a press, moves and
                // perhaps the release, aimed at what the first one showed.
                bool is_focused = random_below(&state, 2) == 0;
                fixture.ui.is_caret_visible = true;
                fixture_begin_frame(&fixture);
                ui_text_field(&fixture.ui, id, rectangle, &field, is_focused, string_literal("placeholder"));
                ui_end_frame(&fixture.ui);
                text_model_find_clusters(&model);
                uint32_t composition_cell_count = text_cell_count({model.composition, model.composition_size});
                uint32_t caret_cell = composition_cell_count;
                uint32_t total_cell_count = composition_cell_count;
                for (uint32_t index = 0; index < model.cluster_count; index += 1) {
                    if (model.starts[index] < model.caret) caret_cell += model.cells[index];
                    total_cell_count += model.cells[index];
                }
                // The caret is among the visible cells, no cell is left empty at the right while
                // text is scrolled out at the left, and the caret is drawn (last) where it is.
                is_matching =
                    field.first_cell <= caret_cell && caret_cell - field.first_cell <= visible_cell_count &&
                    field.first_cell <= (total_cell_count > visible_cell_count ? total_cell_count - visible_cell_count : 0);
                if (is_focused) {
                    DrawInstance caret = fixture.list.instances.items[fixture.list.instances.count - 1];
                    is_matching = is_matching && caret.kind == DrawKind::Rectangle && caret.width == metrics.border &&
                                  caret.x == text_x + (float)(caret_cell - field.first_cell) * metrics.cell_width;
                }
                fixture_begin_frame(&fixture);
                uint32_t event_count = 1 + random_below(&state, 4);
                bool is_held = false;
                uint8_t held_press_count = 0;
                for (uint32_t index = 0; index < event_count; index += 1) {
                    PlatformEvent event = {};
                    event.kind = index == 0                                ? PlatformEventKind::PointerPress
                                 : is_held && random_below(&state, 3) == 0 ? PlatformEventKind::PointerRelease
                                                                           : PlatformEventKind::PointerMove;
                    event.press_count = (uint8_t)(1 + random_below(&state, 4) % 3);
                    event.modifiers = random_below(&state, 4) == 0 ? MODIFIER_SHIFT : 0;
                    // The press lands on the field; a drag goes anywhere.
                    event.x = rectangle.x + (float)random_below(&state, (uint32_t)rectangle.width * 2) / 2.0f;
                    event.y = rectangle.y + 3.0f;
                    if (index > 0 && random_below(&state, 3) == 0) event.x = (float)random_below(&state, 800) - 200.0f;
                    if (!is_held && index > 0) event.x = minimum(event.x, rectangle.x + rectangle.width - 1.0f);
                    if (!is_held && index > 0) event.x = maximum(event.x, rectangle.x);
                    CHECK(ui_handle_event(&fixture.ui, &event));
                    double cell_position = (double)field.first_cell + (double)((event.x - text_x) / metrics.cell_width);
                    uint32_t hit_index = 0;
                    uint32_t offset = text_model_hit(&model, cell_position, composition_cell_count, &hit_index);
                    if (event.kind == PlatformEventKind::PointerPress) {
                        text_model_press(&model, offset, hit_index, event.press_count, event.modifiers != 0);
                        is_held = true;
                        held_press_count = event.press_count;
                    } else if (is_held) {
                        if (held_press_count == 1) model.caret = offset;
                        if (event.kind == PlatformEventKind::PointerRelease) is_held = false;
                    }
                }
                uint64_t first_instance = fixture.list.instances.count;
                bool was_pressed = ui_text_field(&fixture.ui, id, rectangle, &field, is_focused, {});
                ui_end_frame(&fixture.ui);
                is_matching = is_matching && was_pressed;
                // Nothing is drawn outside the field.
                for (uint64_t batch = 0; batch < fixture.list.batches.count; batch += 1) {
                    DrawBatch drawn = fixture.list.batches.items[batch];
                    if (drawn.first_instance < first_instance || drawn.first_instance == first_instance) continue;
                    is_matching = is_matching && drawn.clip.x >= rectangle.x && drawn.clip.y >= rectangle.y &&
                                  drawn.clip.x + drawn.clip.width <= rectangle.x + rectangle.width &&
                                  drawn.clip.y + drawn.clip.height <= rectangle.y + rectangle.height;
                }
                if (is_held) {
                    PlatformEvent release = pointer_event(PlatformEventKind::PointerRelease, fixture.ui.pointer_x, 33.0f);
                    fixture_begin_frame(&fixture);
                    CHECK(ui_handle_event(&fixture.ui, &release));
                    uint32_t first_cell = field.first_cell;
                    ui_text_field(&fixture.ui, id, rectangle, &field, is_focused, {});
                    ui_end_frame(&fixture.ui);
                    uint32_t hit_index = 0;
                    double cell_position = (double)first_cell + (double)((release.x - text_x) / metrics.cell_width);
                    uint32_t offset = text_model_hit(&model, cell_position, composition_cell_count, &hit_index);
                    if (held_press_count == 1) model.caret = offset;
                }
            }
            is_matching = is_matching && text_field_is_sound(&field, &model);
            bool is_changed = field.size != size_before || memcmp(bytes_before, field.bytes, field.size) != 0;
            is_matching = is_matching && (!is_changed || field.text_generation > generation);
        }
        CHECK(is_matching);
        if (!is_matching) {
            printf("test_text_field_against_own_model: seed %llu step %u\n", (unsigned long long)seed, step);
            break;
        }
    }
    arena_destroy(&arena);
    fixture_destroy(&fixture);
}

int32_t main() {
    test_pointer_against_model();
    test_text_field_against_own_model();
    test_scrollbar_against_model();
    test_scrollbar_keeps_fraction();
    test_two_scrollbars_in_one_frame();
    test_scrollbar_fraction_stays_a_number();
    test_scrollbar_press_in_frame_without_it();
    test_focus_loss();
    test_popup_over_held_and_scrolled();
    test_event_edges();
    test_item_limit_covers();
    return test_finish("app_ui_model");
}
