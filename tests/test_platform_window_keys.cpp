#include <Carbon/Carbon.h>
#include <cstdio>
#include <cstdlib>
#include <pthread.h>

#include "app/command.h"
#include "base/string.h"
#include "platform/platform.h"
#include "platform/platform_test.h"
#include "platform_test_helpers.h"
#include "test.h"

// The keys of the application as a keyboard delivers them: every binding of the key table and the
// keys the parts take themselves.
//
// Without a window: no key equivalent of the application's menu takes one of them from the window,
// and the current keyboard layout has a key for each.
//
// In a real window, with CX_TEST_WINDOW set: each is pressed as its key of the current keyboard
// layout, with the event a keyboard gives AppKit, and arrives as exactly its KeyPress; Option with
// a letter arrives as text. The events are made in this process and handed to the window: the
// keys the system keeps for itself before any application sees them are not found this way.

constexpr uint32_t EVENT_CAPACITY = 2 * PLATFORM_EVENT_LIMIT;
constexpr uint32_t KEY_CASE_LIMIT = 256;
constexpr uint32_t MENU_KEY_LIMIT = 64;
// The virtual key codes below this one are the keys of the main block that type characters, with
// Return, Tab and Space among them.
constexpr uint16_t MAIN_BLOCK_KEY_CODE_END = 0x33;
// How long the system may take to give the window the focus.
constexpr double FOCUS_SECONDS_LIMIT = 2.0;
// The whole test with a window, with the time the system takes to make and to close it.
constexpr double TEST_SECONDS_LIMIT = 12.0;

// A key the application takes, and the key press that is one on the current keyboard layout.
struct KeyCase {
    Key key;
    uint8_t modifiers;
    String what;
    bool has_key_code;
    uint16_t key_code;
    uint8_t pressed_modifiers;   // with Shift where the layout needs it for the character of the key
    bool has_menu_key;
    PlatformTestMenuEffect menu_effect;
};

static Arena arena;
static PlatformEvent *events;
static KeyCase key_cases[KEY_CASE_LIMIT];
static uint32_t key_case_count;
static PlatformTestMenuKey menu_keys[MENU_KEY_LIMIT];
static uint32_t menu_key_count;
static char layout_identifier[256];
static bool is_input_method_active;
// The letter key that types a character with Option on the current layout, and that character.
static bool has_option_letter;
static uint16_t option_letter_key_code;
static uint8_t option_letter_text[4];
static uint32_t option_letter_text_size;

// clang-format off
static const char *const KEY_NAMES[] = {
    "None",
    "A", "B", "C", "D", "E", "F", "G", "H", "I", "J", "K", "L", "M", "N", "O", "P", "Q", "R", "S", "T", "U", "V", "W", "X", "Y", "Z",
    "0", "1", "2", "3", "4", "5", "6", "7", "8", "9",
    "F1", "F2", "F3", "F4", "F5", "F6", "F7", "F8", "F9", "F10", "F11", "F12",
    "Escape", "Return", "Tab", "Space", "Backspace", "Delete",
    "Left", "Right", "Up", "Down", "Home", "End", "PageUp", "PageDown",
    "-", "=", "Plus", "[", "]", "\\", ";", "'", ",", ".", "/", "`",
};
// clang-format on
static_assert(sizeof(KEY_NAMES) / sizeof(KEY_NAMES[0]) == (uint32_t)Key::Count);

struct KeyText {
    char text[64];
};

// "Shift+Command+S"; for Key::None the modifiers alone, "Shift+Command+".
static KeyText key_text(Key key, uint8_t modifiers) {
    KeyText result = {};
    const char *name = key == Key::None ? "" : ((uint32_t)key < (uint32_t)Key::Count ? KEY_NAMES[(uint32_t)key] : "?");
    snprintf(result.text, sizeof(result.text), "%s%s%s%s%s", (modifiers & MODIFIER_CONTROL) != 0 ? "Control+" : "",
             (modifiers & MODIFIER_OPTION) != 0 ? "Option+" : "", (modifiers & MODIFIER_SHIFT) != 0 ? "Shift+" : "",
             (modifiers & MODIFIER_COMMAND) != 0 ? "Command+" : "", name);
    return result;
}

static double seconds_since(uint64_t start_nanoseconds) {
    return (double)(time_now_nanoseconds() - start_nanoseconds) / 1.0e9;
}

static void key_case_add(Key key, uint8_t modifiers, String what) {
    CHECK(key_case_count < KEY_CASE_LIMIT);
    if (key_case_count == KEY_CASE_LIMIT) return;
    key_cases[key_case_count] = {};
    key_cases[key_case_count].key = key;
    key_cases[key_case_count].modifiers = modifiers;
    key_cases[key_case_count].what = what;
    key_case_count += 1;
}

static void key_cases_make() {
    uint32_t binding_count = 0;
    const KeyBinding *bindings = command_key_bindings(&binding_count);
    for (uint32_t index = 0; index < binding_count; index += 1) {
        key_case_add(bindings[index].key, bindings[index].modifiers, command_name(bindings[index].command));
    }
    // What the find strip takes itself (app/find_strip.h).
    key_case_add(Key::C, MODIFIER_OPTION | MODIFIER_COMMAND, string_literal("find strip: match case"));
    key_case_add(Key::W, MODIFIER_OPTION | MODIFIER_COMMAND, string_literal("find strip: whole words"));
    key_case_add(Key::Return, MODIFIER_COMMAND, string_literal("find strip: replace"));
    key_case_add(Key::Return, MODIFIER_OPTION | MODIFIER_COMMAND, string_literal("find strip: replace all"));
}

// AppKit offers a key press to the menu before the window gets it. A key of the application that
// is a key equivalent of the menu arrives only where the menu hands it on as its KeyPress.
static void test_menu_keys() {
    menu_key_count = platform_test_menu_keys(menu_keys, MENU_KEY_LIMIT);
    CHECK(menu_key_count > 0 && menu_key_count <= MENU_KEY_LIMIT);
    menu_key_count = minimum(menu_key_count, MENU_KEY_LIMIT);
    static const char *const EFFECT_NAMES[] = {"arrives as its KeyPress", "arrives as QuitRequest", "is kept by the system"};
    for (uint32_t menu_index = 0; menu_index < menu_key_count; menu_index += 1) {
        const PlatformTestMenuKey *menu_key = &menu_keys[menu_index];
        printf("key equivalent of the menu: %-18s %-18.*s %s\n", key_text(menu_key->key, menu_key->modifiers).text,
               (int32_t)menu_key->title_size, (const char *)menu_key->title, EFFECT_NAMES[(uint32_t)menu_key->effect]);
        // A key equivalent the platform cannot name could take a key this test does not see.
        CHECK(menu_key->key != Key::None);
        for (uint32_t case_index = 0; case_index < key_case_count; case_index += 1) {
            KeyCase *key_case = &key_cases[case_index];
            if (key_case->key != menu_key->key || key_case->modifiers != menu_key->modifiers) continue;
            key_case->has_menu_key = true;
            key_case->menu_effect = menu_key->effect;
            bool is_handed_on = menu_key->effect == PlatformTestMenuEffect::KeyPress;
            CHECK(is_handed_on);
            if (is_handed_on) continue;
            printf("  the menu item \"%.*s\" takes %s (%.*s) from the window\n", (int32_t)menu_key->title_size,
                   (const char *)menu_key->title, key_text(key_case->key, key_case->modifiers).text,
                   (int32_t)key_case->what.size, (const char *)key_case->what.data);
        }
    }
    // The menu item of the key list hands on a key of the command that shows it.
    uint32_t key_list_item_count = 0;
    for (uint32_t menu_index = 0; menu_index < menu_key_count; menu_index += 1) {
        const PlatformTestMenuKey *menu_key = &menu_keys[menu_index];
        if (!string_equals({menu_key->title, menu_key->title_size}, string_literal("Key List"))) continue;
        const KeyBinding *binding = command_find_key_binding(menu_key->key, menu_key->modifiers);
        CHECK(binding != nullptr && binding->command == Command::ShowKeyList);
        CHECK(menu_key->effect == PlatformTestMenuEffect::KeyPress);
        key_list_item_count += 1;
    }
    CHECK(key_list_item_count == 1);
}

// What the layout types for a key with the modifiers of `modifier_key_state`, when that is one
// UTF-16 code unit and no dead key; 0 otherwise.
static uint32_t layout_character(const UCKeyboardLayout *layout, uint16_t key_code, uint32_t modifier_key_state) {
    UInt32 dead_key_state = 0;
    UniChar characters[4] = {};
    UniCharCount character_count = 0;
    OSStatus status = UCKeyTranslate(layout, key_code, kUCKeyActionDown, modifier_key_state, LMGetKbdType(), 0,
                                     &dead_key_state, 4, &character_count, characters);
    return status == noErr && character_count == 1 && dead_key_state == 0 ? characters[0] : 0;
}

// Finds, for every key of the application, the key press that is one on the current keyboard
// layout. Called from the thread the process started on.
static void test_layout_keys() {
    TISInputSourceRef layout_source = TISCopyCurrentKeyboardLayoutInputSource();
    TISInputSourceRef selected_source = TISCopyCurrentKeyboardInputSource();
    CFStringRef layout_name = layout_source != nullptr
                                  ? (CFStringRef)TISGetInputSourceProperty(layout_source, kTISPropertyInputSourceID)
                                  : nullptr;
    CFStringRef selected_name = selected_source != nullptr
                                    ? (CFStringRef)TISGetInputSourceProperty(selected_source, kTISPropertyInputSourceID)
                                    : nullptr;
    bool has_layout = layout_name != nullptr &&
                      CFStringGetCString(layout_name, layout_identifier, sizeof(layout_identifier), kCFStringEncodingUTF8);
    CHECK(has_layout);
    is_input_method_active = selected_name != nullptr && layout_name != nullptr && !CFEqual(selected_name, layout_name);
    printf("keyboard layout: %s%s\n", has_layout ? layout_identifier : "none",
           is_input_method_active ? ", used by an input method" : "");

    CFDataRef layout_data = layout_source != nullptr
                                ? (CFDataRef)TISGetInputSourceProperty(layout_source, kTISPropertyUnicodeKeyLayoutData)
                                : nullptr;
    const UCKeyboardLayout *layout =
        layout_data != nullptr ? (const UCKeyboardLayout *)CFDataGetBytePtr(layout_data) : nullptr;
    for (uint16_t key_code = 0; key_code < MAIN_BLOCK_KEY_CODE_END && layout != nullptr && !has_option_letter;
         key_code += 1) {
        uint32_t plain_character = layout_character(layout, key_code, 0);
        uint32_t option_character = layout_character(layout, key_code, optionKey >> 8);
        // A character of two or three bytes that is not half of a surrogate pair.
        bool is_text = option_character >= 0x80 && (option_character < 0xD800 || option_character > 0xDFFF);
        if (plain_character < 'a' || plain_character > 'z' || !is_text) continue;
        has_option_letter = true;
        option_letter_key_code = key_code;
        if (option_character < 0x800) {
            option_letter_text[0] = (uint8_t)(0xC0 | (option_character >> 6));
            option_letter_text[1] = (uint8_t)(0x80 | (option_character & 0x3F));
            option_letter_text_size = 2;
        } else {
            option_letter_text[0] = (uint8_t)(0xE0 | (option_character >> 12));
            option_letter_text[1] = (uint8_t)(0x80 | ((option_character >> 6) & 0x3F));
            option_letter_text[2] = (uint8_t)(0x80 | (option_character & 0x3F));
            option_letter_text_size = 3;
        }
    }
    if (layout_source != nullptr) CFRelease(layout_source);
    if (selected_source != nullptr) CFRelease(selected_source);
    if (!has_layout) return;

    uint32_t found_count = 0;
    for (uint32_t case_index = 0; case_index < key_case_count; case_index += 1) {
        KeyCase *key_case = &key_cases[case_index];
        // First the keys of the main block, then the others, such as those of a numeric keypad.
        // Each first alone and then with Shift, which a layout can need for the character of the
        // key and which the KeyPress then does not report.
        for (uint32_t pass = 0; pass < 4 && !key_case->has_key_code; pass += 1) {
            bool is_shift_added = pass % 2 == 1;
            if (is_shift_added && (key_case->modifiers & MODIFIER_SHIFT) != 0) continue;
            uint8_t pressed_modifiers = (uint8_t)(key_case->modifiers | (is_shift_added ? MODIFIER_SHIFT : 0));
            uint16_t first_key_code = pass < 2 ? 0 : MAIN_BLOCK_KEY_CODE_END;
            uint16_t end_key_code = pass < 2 ? MAIN_BLOCK_KEY_CODE_END : 0x80;
            for (uint16_t key_code = first_key_code; key_code < end_key_code && !key_case->has_key_code; key_code += 1) {
                Key key = Key::None;
                uint8_t modifiers = 0;
                if (!platform_test_name_key(string_from_c_string(layout_identifier), key_code, pressed_modifiers, &key,
                                            &modifiers))
                    continue;
                if (key != key_case->key || modifiers != key_case->modifiers) continue;
                key_case->has_key_code = true;
                key_case->key_code = key_code;
                key_case->pressed_modifiers = pressed_modifiers;
            }
        }
        found_count += key_case->has_key_code ? 1 : 0;
        // A key without a character is named by its place on every layout.
        bool has_character = key_case->key < Key::F1 || key_case->key >= Key::Minus;
        CHECK(key_case->has_key_code || has_character);
        if (!key_case->has_key_code) {
            printf("  NOT JUDGED: the keyboard layout has no key for %s (%.*s)\n",
                   key_text(key_case->key, key_case->modifiers).text, (int32_t)key_case->what.size,
                   (const char *)key_case->what.data);
        }
    }
    printf("keyboard layout: %u of the %u keys of the application have a key on it\n", found_count, key_case_count);
}

// What arrived for one key press.
struct Arrival {
    uint32_t key_press_count;
    uint32_t text_count;          // TextInput and TextComposition
    uint32_t quit_request_count;
    Key key;                      // of the last KeyPress
    uint8_t modifiers;
    uint8_t text[16];             // of the last TextInput, cut
    uint64_t text_size;
};

// Presses a key as the keyboard does and takes what arrives. The view has handled the key press
// when the call that sends it returns, so everything it led to is queued by then. Events of the
// pointer and of the window, which the user and the system add, are not counted.
static Arrival key_press_send(uint16_t key_code, uint8_t modifiers) {
    PlatformTestInput input = {};
    input.kind = PlatformTestInputKind::KeyboardPress;
    input.key_code = key_code;
    input.modifiers = modifiers;
    platform_test_send_input(&input);
    Arrival arrival = {};
    uint32_t event_count = platform_wait_events(events, EVENT_CAPACITY, 0.0);
    for (uint32_t index = 0; index < event_count; index += 1) {
        const PlatformEvent *event = &events[index];
        if (event->kind == PlatformEventKind::KeyPress) {
            arrival.key_press_count += 1;
            arrival.key = event->key;
            arrival.modifiers = event->modifiers;
        } else if (event->kind == PlatformEventKind::TextInput || event->kind == PlatformEventKind::TextComposition) {
            arrival.text_count += 1;
            arrival.text_size = minimum<uint64_t>(event->text.size, sizeof(arrival.text));
            memcpy(arrival.text, event->text.data, arrival.text_size);
        } else if (event->kind == PlatformEventKind::QuitRequest) {
            arrival.quit_request_count += 1;
        }
    }
    if (arrival.quit_request_count > 0) {
        // Nothing here asks to quit: the request is refused, and the first thread has done so
        // before the next key is pressed.
        platform_answer_quit_request(false);
        PlatformTestInput nothing = {};
        nothing.kind = PlatformTestInputKind::Nothing;
        platform_test_send_input(&nothing);
    }
    return arrival;
}

static void arrival_print(const Arrival *arrival) {
    printf("    arrived: %u KeyPress", arrival->key_press_count);
    if (arrival->key_press_count > 0) printf(" (the last one %s)", key_text(arrival->key, arrival->modifiers).text);
    printf(", %u text events", arrival->text_count);
    if (arrival->text_count > 0)
        printf(" (the last one \"%.*s\")", (int32_t)arrival->text_size, (const char *)arrival->text);
    printf(", %u QuitRequest\n", arrival->quit_request_count);
}

static void window_keys_check() {
    // The window comes to the screen with its first frame and asks for the focus, which the system
    // gives it unless the user works in another application.
    test_window_stage.store("the window was to come to the screen and get the focus");
    platform_render(nullptr, nullptr, {30, 30, 40, 255});
    uint64_t start = time_now_nanoseconds();
    while (!platform_window_state().is_focused && seconds_since(start) < FOCUS_SECONDS_LIMIT) {
        platform_wait_events(events, EVENT_CAPACITY, 0.05);
    }
    platform_wait_events(events, EVENT_CAPACITY, 0.0);
    printf("window keys: the window %s the focus\n", platform_window_state().is_focused ? "has" : "did not get");

    test_window_stage.store("the keys of the application were pressed");
    uint32_t arrived_count = 0;
    uint32_t unjudged_count = 0;
    for (uint32_t case_index = 0; case_index < key_case_count; case_index += 1) {
        const KeyCase *key_case = &key_cases[case_index];
        KeyText text = key_text(key_case->key, key_case->modifiers);
        // The layout has no key for it, which test_layout_keys has said; or the menu keeps it,
        // which test_menu_keys has failed for, and pressing it would hide or close the window.
        if (!key_case->has_key_code ||
            (key_case->has_menu_key && key_case->menu_effect != PlatformTestMenuEffect::KeyPress)) {
            unjudged_count += 1;
            continue;
        }
        // The user can take the focus away at any time.
        bool is_focused = platform_window_state().is_focused;
        Arrival arrival = key_press_send(key_case->key_code, key_case->pressed_modifiers);
        is_focused = is_focused && platform_window_state().is_focused;
        bool is_nothing = arrival.key_press_count == 0 && arrival.text_count == 0 && arrival.quit_request_count == 0;
        // The menu sends its action to the window that has the focus, and a key without Command
        // and Control is offered to the input context, which is that window's alone.
        bool is_offered_to_input_context = (key_case->pressed_modifiers & (MODIFIER_COMMAND | MODIFIER_CONTROL)) == 0;
        if (is_nothing && !is_focused && (key_case->has_menu_key || is_offered_to_input_context)) {
            printf("  NOT JUDGED: %s (%.*s) %s, and the window does not have the focus\n", text.text,
                   (int32_t)key_case->what.size, (const char *)key_case->what.data,
                   key_case->has_menu_key ? "is a key equivalent of the menu" : "is offered to the input context");
            unjudged_count += 1;
            continue;
        }
        bool is_expected = arrival.key_press_count == 1 && arrival.key == key_case->key &&
                           arrival.modifiers == key_case->modifiers && arrival.text_count == 0 &&
                           arrival.quit_request_count == 0;
        CHECK(is_expected);
        arrived_count += is_expected ? 1 : 0;
        if (is_expected) continue;
        printf("  FAILED: %s (%.*s), pressed as %s<key code 0x%02X>, did not arrive as exactly that KeyPress\n", text.text,
               (int32_t)key_case->what.size, (const char *)key_case->what.data,
               key_text(Key::None, key_case->pressed_modifiers).text, key_case->key_code);
        arrival_print(&arrival);
    }
    printf("window keys: %u of the %u keys of the application arrived as exactly their KeyPress; %u were not judged\n",
           arrived_count, key_case_count, unjudged_count);

    // Option with a letter types a character of the layout: text, and no key of the application.
    test_window_stage.store("Option with a letter was pressed");
    if (!has_option_letter) {
        printf("window keys: NOT JUDGED: the keyboard layout has no letter that types a character with Option\n");
    } else if (is_input_method_active) {
        printf("window keys: NOT JUDGED: Option with a letter, because an input method decides what it becomes\n");
    } else {
        bool is_focused = platform_window_state().is_focused;
        Arrival arrival = key_press_send(option_letter_key_code, MODIFIER_OPTION);
        is_focused = is_focused && platform_window_state().is_focused;
        bool is_text = arrival.text_count == 1 && arrival.key_press_count == 0 &&
                       arrival.text_size == option_letter_text_size &&
                       memcmp(arrival.text, option_letter_text, option_letter_text_size) == 0;
        if (!is_text && !is_focused) {
            printf("window keys: NOT JUDGED: Option with a letter, because the input context of a window without the focus "
                   "takes no key\n");
        } else {
            CHECK(is_text);
            printf("window keys: Option with the letter of key code 0x%02X %s as the text \"%.*s\"\n",
                   option_letter_key_code, is_text ? "arrived" : "did NOT arrive", (int32_t)option_letter_text_size,
                   (const char *)option_letter_text);
        }
        if (!is_text) arrival_print(&arrival);
    }
}

static void *window_keys_loop_run(void *) {
    pthread_setname_np("cx main loop");
    test_window_stage.store("the window was to deliver its first events");
    uint32_t event_count = platform_wait_events(events, EVENT_CAPACITY, TEST_WINDOW_PATIENCE_SECONDS);
    bool has_window = event_count >= 1 && events[0].kind == PlatformEventKind::WindowResize;
    CHECK(has_window);
    if (has_window) {
        window_keys_check();
    } else {
        printf("window keys: NOT reached: the first events of the window within %.0f s\n", TEST_WINDOW_PATIENCE_SECONDS);
    }
    test_window_stage.store("the system loop was to stop");
    platform_stop_system_loop();
    return nullptr;
}

static void test_window_keys() {
    uint64_t start = time_now_nanoseconds();
    test_window_stage.store("the window was made");
    test_window_watchdog_begin(TEST_SECONDS_LIMIT);
    PlatformOptions options = {};
    options.window_title = string_literal("cx key test");
    bool is_created = platform_create(&options);
    CHECK(is_created);
    if (is_created) {
        pthread_t thread;
        bool is_started = pthread_create(&thread, nullptr, window_keys_loop_run, nullptr) == 0;
        CHECK(is_started);
        if (is_started) {
            platform_run_system_loop();
            pthread_join(thread, nullptr);
        }
        test_window_stage.store("the window was closed");
        test_platform_destroy();
    }
    test_window_watchdog_end();
    printf("window keys: the test had its window for %.2f s\n", seconds_since(start));
}

int main() {
    arena = arena_create(1ull << 24);
    String user_directory = test_user_directory_create(&arena);
    events = arena_allocate_array<PlatformEvent>(&arena, EVENT_CAPACITY);

    key_cases_make();
    test_menu_keys();
    test_layout_keys();
    if (test_window_is_wanted("platform_window_keys")) test_window_keys();

    test_directory_remove(user_directory);
    arena_destroy(&arena);
    return test_finish("platform_window_keys");
}
