#include "test_app_find_strip_fixture.h"

// The find strip against a model, through random steps: the model holds the document as a flat
// byte array, finds matches with the simplest loop and says after every step what the text, the
// main selection and the count must be. Where the caret goes after an edit of the view, an undo
// or a redo is the view's business: there the model takes the selection from the view.

constexpr uint64_t MODEL_TEXT_CAPACITY = 1ull << 20;
constexpr uint32_t MODEL_FIELD_CAPACITY = 64;
constexpr uint32_t MODEL_STATE_CAPACITY = 4096;

struct Model {
    uint8_t *text;
    uint64_t size;
    uint8_t pattern[MODEL_FIELD_CAPACITY];
    uint64_t pattern_size;
    uint8_t replacement[MODEL_FIELD_CAPACITY];
    uint64_t replacement_size;
    SearchOptions options;
    bool is_open;
    // The match the strip selected, while the selection of the view is still the one it made.
    bool has_match;
    uint64_t match_offset;
    uint64_t match_anchor_offset;
    uint64_t match_caret_offset;
    // Every text the document had: an undo or a redo must bring back one of them.
    uint64_t state_hashes[MODEL_STATE_CAPACITY];
    uint32_t state_count;
};

static Model model;
static uint64_t random_state;

static uint64_t random_next() {
    random_state ^= random_state << 13;
    random_state ^= random_state >> 7;
    random_state ^= random_state << 17;
    return random_state;
}

static uint64_t random_below(uint64_t limit) {
    return random_next() % limit;
}

static uint64_t text_hash(String text) {
    uint64_t hash = 0xCBF29CE484222325ull;
    for (uint64_t index = 0; index < text.size; index += 1) hash = (hash ^ text.data[index]) * 0x100000001B3ull;
    return hash;
}

static void model_remember_state() {
    if (model.state_count < MODEL_STATE_CAPACITY) {
        model.state_hashes[model.state_count] = text_hash({model.text, model.size});
        model.state_count += 1;
    }
}

static uint8_t fold(uint8_t byte) {
    return !model.options.is_case_sensitive && byte >= 'A' && byte <= 'Z' ? (uint8_t)(byte + 32) : byte;
}

// The texts hold ASCII and the letter U+00E9, whose two bytes are both above 0x7F.
static bool is_word_byte(uint8_t byte) {
    return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || (byte >= '0' && byte <= '9') || byte == '_' ||
           byte >= 0x80;
}

static bool model_matches_at(uint64_t offset) {
    if (model.pattern_size == 0 || offset > model.size || model.pattern_size > model.size - offset) return false;
    for (uint64_t index = 0; index < model.pattern_size; index += 1) {
        if (fold(model.text[offset + index]) != fold(model.pattern[index])) return false;
    }
    if (!model.options.is_whole_word) return true;
    uint64_t end_offset = offset + model.pattern_size;
    if (is_word_byte(model.pattern[0]) && offset > 0 && is_word_byte(model.text[offset - 1])) return false;
    return !(is_word_byte(model.pattern[model.pattern_size - 1]) && end_offset < model.size &&
             is_word_byte(model.text[end_offset]));
}

static void model_replace_bytes(uint64_t offset, uint64_t removed_size, String inserted) {
    CHECK(model.size - removed_size + inserted.size <= MODEL_TEXT_CAPACITY);
    memmove(model.text + offset + inserted.size, model.text + offset + removed_size, model.size - offset - removed_size);
    if (inserted.size > 0) memcpy(model.text + offset, inserted.data, inserted.size);
    model.size = model.size - removed_size + inserted.size;
    model.has_match = false;
    model_remember_state();
}

static uint64_t selection_start() {
    return minimum(main_selection()->anchor_offset, main_selection()->caret_offset);
}

static uint64_t selection_end() {
    return maximum(main_selection()->anchor_offset, main_selection()->caret_offset);
}

static bool model_has_selected_match() {
    return model.has_match && main_selection()->anchor_offset == model.match_anchor_offset &&
           main_selection()->caret_offset == model.match_caret_offset;
}

enum struct SearchKind : uint8_t {
    First,
    Next,
    Previous,
};

// What a search that starts at `origin_offset` selects; INVALID_OFFSET when the text has no match.
static uint64_t model_search(SearchKind kind, uint64_t origin_offset) {
    uint64_t found_offset = INVALID_OFFSET;
    if (kind == SearchKind::Previous) {
        uint64_t last_offset = INVALID_OFFSET;
        for (uint64_t offset = 0; offset <= model.size; offset += 1) {
            if (!model_matches_at(offset)) continue;
            last_offset = offset;
            if (offset + model.pattern_size <= origin_offset) found_offset = offset;
        }
        if (found_offset == INVALID_OFFSET) found_offset = last_offset;
    } else {
        uint64_t first_offset = INVALID_OFFSET;
        for (uint64_t offset = model.size + 1; offset > 0; offset -= 1) {
            if (!model_matches_at(offset - 1)) continue;
            first_offset = offset - 1;
            if (offset - 1 >= origin_offset) found_offset = offset - 1;
        }
        if (found_offset == INVALID_OFFSET) found_offset = first_offset;
    }
    return found_offset;
}

// The strip has searched: the view must show what the model found, and the model takes the
// selected match from it.
static void check_search(SearchKind kind, uint64_t origin_offset, uint64_t start_before, uint64_t end_before) {
    uint64_t found_offset = model_search(kind, origin_offset);
    model.has_match = found_offset != INVALID_OFFSET;
    if (model.has_match) {
        CHECK(selection_is(found_offset, found_offset + model.pattern_size));
        CHECK(main_selection()->caret_offset == found_offset + model.pattern_size);
        model.match_offset = found_offset;
        model.match_anchor_offset = main_selection()->anchor_offset;
        model.match_caret_offset = main_selection()->caret_offset;
    } else {
        CHECK(selection_is(start_before, end_before));
    }
}

static void check_state() {
    CHECK(document_is({model.text, model.size}));
    CHECK(strip()->is_open == model.is_open && strip()->replace_state == FindStripReplaceState::Idle);
    CHECK(string_equals(pattern_text(), {model.pattern, model.pattern_size}));
    CHECK(strip()->options.is_case_sensitive == model.options.is_case_sensitive);
    CHECK(strip()->options.is_whole_word == model.options.is_whole_word);
    CHECK(strip()->search_kind == FindStripSearchKind::None);
    if (!model.is_open) return;
    // The count: the matches from the start of the text, none overlapping the one before it.
    uint64_t match_count = 0;
    uint64_t selected_position = INVALID_OFFSET;
    bool has_match = model_has_selected_match();
    for (uint64_t offset = 0; offset <= model.size;) {
        if (!model_matches_at(offset)) {
            offset += 1;
            continue;
        }
        if (has_match && offset == model.match_offset) selected_position = match_count;
        match_count += 1;
        offset += model.pattern_size;
    }
    uint8_t bytes[64];
    StringBuilder expected = {bytes, 0, sizeof(bytes), false};
    if (model.pattern_size == 0) {
    } else if (match_count == 0) {
        string_builder_append(&expected, string_literal("no matches"));
    } else if (selected_position != INVALID_OFFSET) {
        string_builder_append_uint64(&expected, selected_position + 1);
        string_builder_append(&expected, string_literal(" of "));
        string_builder_append_uint64(&expected, match_count);
    } else {
        string_builder_append_uint64(&expected, match_count);
        string_builder_append(&expected, match_count == 1 ? string_literal(" match") : string_literal(" matches"));
    }
    string_builder_append_byte(&expected, 0);
    CHECK(count_text_is((const char *)bytes));
}

static const char *const SYMBOLS[] = {"a", "b", "A", "B", " ", ".", "_", "\xC3\xA9", "ab", "a", "b", " "};

static String random_symbols(uint8_t *bytes, uint32_t symbol_limit, bool may_hold_newline) {
    uint64_t size = 0;
    uint64_t symbol_count = random_below(symbol_limit + 1);
    for (uint64_t index = 0; index < symbol_count; index += 1) {
        String symbol = string_from_c_string(SYMBOLS[random_below(12)]);
        if (may_hold_newline && random_below(8) == 0) symbol = string_literal("\n");
        memcpy(bytes + size, symbol.data, symbol.size);
        size += symbol.size;
    }
    return {bytes, size};
}

// Option+Command+F: the strip opens with both rows and takes the pattern from a selection that
// lies within one line.
static void step_open() {
    uint64_t start_offset = selection_start();
    uint64_t end_offset = selection_end();
    bool is_taken = end_offset > start_offset && end_offset - start_offset <= MODEL_FIELD_CAPACITY;
    for (uint64_t offset = start_offset; offset < end_offset && is_taken; offset += 1) is_taken = model.text[offset] != '\n';
    press_key(Key::F, MODIFIER_OPTION | MODIFIER_COMMAND);
    wait_until_idle();
    model.is_open = true;
    CHECK(app.focus == Focus::FindStrip && strip()->focused_field == FindStripField::Pattern);
    if (!is_taken) return;
    memcpy(model.pattern, model.text + start_offset, end_offset - start_offset);
    model.pattern_size = end_offset - start_offset;
    check_search(SearchKind::First, start_offset, start_offset, end_offset);
}

static void step_set_pattern() {
    if (!model.is_open) step_open();
    uint8_t bytes[MODEL_FIELD_CAPACITY];
    String pattern = random_symbols(bytes, 3, false);
    if (pattern.size == 0 && model.pattern_size == 0) return;
    uint64_t start_offset = selection_start();
    uint64_t end_offset = selection_end();
    press_item(ui_id(string_literal("find pattern"), 0), PointerButton::Left);
    set_field_text(pattern);
    wait_until_idle();
    memcpy(model.pattern, pattern.data, pattern.size);
    model.pattern_size = pattern.size;
    model.has_match = false;
    if (pattern.size > 0) check_search(SearchKind::First, start_offset, start_offset, end_offset);
}

static void step_set_replacement() {
    if (!model.is_open) step_open();
    uint8_t bytes[MODEL_FIELD_CAPACITY];
    String replacement = random_symbols(bytes, 3, false);
    press_item(ui_id(string_literal("find replacement"), 0), PointerButton::Left);
    set_field_text(replacement);
    wait_until_idle();
    memcpy(model.replacement, replacement.data, replacement.size);
    model.replacement_size = replacement.size;
    CHECK(string_equals(ui_text_field_text(&strip()->replacement_field), replacement));
}

static void step_toggle_option() {
    if (!model.is_open) step_open();
    uint64_t start_offset = selection_start();
    uint64_t end_offset = selection_end();
    bool is_case = random_below(2) == 0;
    press_item(ui_id(is_case ? string_literal("find match case") : string_literal("find whole word"), 0),
               PointerButton::Left);
    if (is_case) model.options.is_case_sensitive = !model.options.is_case_sensitive;
    if (!is_case) model.options.is_whole_word = !model.options.is_whole_word;
    model.has_match = false;
    if (model.pattern_size > 0) check_search(SearchKind::First, start_offset, start_offset, end_offset);
}

static void step_find(bool is_backward) {
    uint64_t start_offset = selection_start();
    uint64_t end_offset = selection_end();
    bool has_match = model_has_selected_match();
    if (model.is_open && random_below(2) == 0) {
        press_item(ui_id(is_backward ? string_literal("find previous") : string_literal("find next"), 0),
                   PointerButton::Left);
    } else {
        press_key(Key::G, is_backward ? (MODIFIER_SHIFT | MODIFIER_COMMAND) : MODIFIER_COMMAND);
        wait_until_idle();
    }
    if (model.pattern_size == 0) {
        CHECK(message_is("there is no pattern to search for: Command+F") && selection_is(start_offset, end_offset));
        return;
    }
    if (is_backward) {
        check_search(SearchKind::Previous, has_match ? model.match_offset : start_offset, start_offset, end_offset);
    } else {
        check_search(SearchKind::Next, has_match ? model.match_offset + model.pattern_size : end_offset, start_offset,
                     end_offset);
    }
}

static void step_replace() {
    if (!model.is_open) step_open();
    uint64_t start_offset = selection_start();
    uint64_t end_offset = selection_end();
    bool has_match = model_has_selected_match();
    press_item(ui_id(string_literal("find replace"), 0), PointerButton::Left);
    if (model.pattern_size == 0) {
        CHECK(selection_is(start_offset, end_offset));
        return;
    }
    if (!has_match) {
        check_search(SearchKind::Next, end_offset, start_offset, end_offset);
        return;
    }
    model_replace_bytes(model.match_offset, model.pattern_size, {model.replacement, model.replacement_size});
    uint64_t origin_offset = model.match_offset + model.replacement_size;
    check_search(SearchKind::Next, origin_offset, origin_offset, origin_offset);
}

static void step_replace_all() {
    if (!model.is_open) step_open();
    press_item(ui_id(string_literal("find replace all"), 0), PointerButton::Left);
    if (model.pattern_size == 0) return;
    uint64_t match_count = 0;
    for (uint64_t offset = 0; offset <= model.size;) {
        if (!model_matches_at(offset)) {
            offset += 1;
            continue;
        }
        model_replace_bytes(offset, model.pattern_size, {model.replacement, model.replacement_size});
        offset += model.replacement_size;
        match_count += 1;
    }
    uint8_t bytes[64];
    StringBuilder expected = {bytes, 0, sizeof(bytes), false};
    if (match_count == 0) {
        string_builder_append(&expected, string_literal("the document has no match: nothing was replaced"));
    } else {
        string_builder_append(&expected, string_literal("replaced "));
        string_builder_append_uint64(&expected, match_count);
        string_builder_append(&expected, match_count == 1 ? string_literal(" match") : string_literal(" matches"));
    }
    string_builder_append_byte(&expected, 0);
    CHECK(message_is((const char *)bytes));
}

// Text typed into the editor area replaces the main selection.
static void step_type() {
    uint8_t bytes[MODEL_FIELD_CAPACITY];
    String text = random_symbols(bytes, 3, true);
    if (text.size == 0) return;
    uint64_t start_offset = selection_start();
    uint64_t end_offset = selection_end();
    app.focus = Focus::EditorArea;
    type_text(text);
    wait_until_idle();
    model_replace_bytes(start_offset, end_offset - start_offset, text);
    CHECK(selection_is(start_offset + text.size, start_offset + text.size));
}

static void step_move() {
    const Key keys[] = {Key::Left, Key::Right, Key::Up, Key::Down, Key::Right, Key::Left, Key::Up, Key::Down};
    const uint8_t modifiers[] = {
        0, 0, 0, 0, MODIFIER_SHIFT, MODIFIER_SHIFT | MODIFIER_OPTION, MODIFIER_COMMAND, MODIFIER_COMMAND};
    uint64_t choice = random_below(8);
    app.focus = Focus::EditorArea;
    press_key(keys[choice], modifiers[choice]);
    wait_until_idle();
}

static void step_undo_or_redo() {
    uint64_t change_sequence = active_entry()->document.change_sequence;
    app.focus = Focus::EditorArea;
    press_key(Key::Z, random_below(3) == 0 ? (MODIFIER_SHIFT | MODIFIER_COMMAND) : MODIFIER_COMMAND);
    wait_until_idle();
    const Document *document = &active_entry()->document;
    if (document->change_sequence == change_sequence) return;
    CHECK(document->size <= MODEL_TEXT_CAPACITY);
    document_read(document, 0, model.text, document->size);
    model.size = document->size;
    model.has_match = false;
    uint64_t hash = text_hash({model.text, model.size});
    bool is_known = false;
    for (uint32_t index = 0; index < model.state_count && !is_known; index += 1)
        is_known = model.state_hashes[index] == hash;
    CHECK(is_known);
}

static void step_close() {
    if (!model.is_open) return;
    press_item(ui_id(string_literal("find pattern"), 0), PointerButton::Left);
    press_key(Key::Escape, 0);
    wait_until_idle();
    model.is_open = false;
    CHECK(app.focus == Focus::EditorArea);
}

static void run_random_steps(uint64_t seed, uint32_t step_count) {
    random_state = 0x9E3779B97F4A7C15ull * (seed + 1);
    model = {};
    uint64_t used_size = files.arena.used_size;
    model.text = arena_allocate(&files.arena, MODEL_TEXT_CAPACITY, 1);
    uint8_t *bytes = arena_allocate(&files.arena, 4096, 1);
    CHECK(model.text != nullptr && bytes != nullptr);
    String text = random_symbols(bytes, (uint32_t)random_below(400), true);
    memcpy(model.text, text.data, text.size);
    model.size = text.size;
    model_remember_state();
    begin_with_file("model.txt", text, 900, 400, 1.0f);
    check_state();
    for (uint32_t step = 0; step < step_count; step += 1) {
        uint64_t choice = random_below(100);
        uint64_t failure_count = test_failure_count;
        if (choice < 12) {
            step_set_pattern();
        } else if (choice < 18) {
            step_set_replacement();
        } else if (choice < 24) {
            step_toggle_option();
        } else if (choice < 42) {
            step_find(false);
        } else if (choice < 54) {
            step_find(true);
        } else if (choice < 66) {
            step_replace();
        } else if (choice < 71) {
            step_replace_all();
        } else if (choice < 79) {
            step_type();
        } else if (choice < 89) {
            step_move();
        } else if (choice < 95) {
            step_undo_or_redo();
        } else if (choice < 97) {
            step_close();
        } else {
            step_open();
        }
        check_state();
        if (test_failure_count != failure_count) {
            fprintf(stderr, "seed %llu, step %u, choice %llu\n", (unsigned long long)seed, step, (unsigned long long)choice);
            break;
        }
    }
    app_end();
    arena_rewind(&files.arena, used_size);
}

int main() {
    app_tests_begin();
    if (!find_tests_begin()) return 1;
    uint64_t seed_count = memory_is_guarded() ? 6 : 40;
    for (uint64_t seed = 0; seed < seed_count; seed += 1) run_random_steps(seed, 150);
    test_files_end(&files);
    return test_finish("app_find_strip_model");
}
