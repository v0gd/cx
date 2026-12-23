#import <Carbon/Carbon.h>
#import <Cocoa/Cocoa.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>

#include "base/string.h"
#include "platform/platform_internal.h"

// The window and its one view. Everything in this file belongs to the first thread (see
// platform.mm). The methods of PlatformView are the entry points AppKit demands; each one
// translates what it is told into PlatformEvent values and returns.

@interface PlatformView : NSView <NSTextInputClient, NSWindowDelegate, NSDraggingDestination>
@end

constexpr double WINDOW_WIDTH_INITIAL = 1200.0;
constexpr double WINDOW_HEIGHT_INITIAL = 800.0;
constexpr double WINDOW_WIDTH_MINIMUM = 320.0;
constexpr double WINDOW_HEIGHT_MINIMUM = 240.0;
// The system has no interface that tells the radius of a window's corners. It is 16 points since
// macOS 26, which reports itself as 16 to programs built with an older SDK, and 10 before.
constexpr double WINDOW_CORNER_RADIUS = 16.0;
constexpr double WINDOW_CORNER_RADIUS_BEFORE_26 = 10.0;
constexpr int64_t SYSTEM_VERSION_WITH_LARGE_CORNERS = 16;
constexpr uint64_t REFRESH_INTERVAL_DEFAULT_NANOSECONDS = 1000000000ull / 60;
constexpr uint8_t PRESS_COUNT_LIMIT = 3;
// Room for the UTF-16 and the UTF-8 form of the longest text an event can carry.
constexpr uint64_t TEXT_ARENA_SIZE = PLATFORM_EVENT_TEXT_SIZE_LIMIT * 6;
// Modifier key states of UCKeyTranslate: the Carbon modifier bits shifted down by 8.
constexpr uint32_t LAYOUT_STATE_COMMAND = cmdKey >> 8;
constexpr uint32_t LAYOUT_STATE_SHIFT = shiftKey >> 8;
// AppKit reports keys without a character as code points of this range.
constexpr uint32_t FUNCTION_KEY_CHARACTER_FIRST = 0xF700;
constexpr uint32_t FUNCTION_KEY_CHARACTER_LAST = 0xF8FF;

static NSWindow *window;
static PlatformView *view;
static Arena text_arena;
static bool is_window_focused;
static bool is_in_fullscreen_transition;
static PointerShape pointer_shape;
// A press in a drag rectangle belongs to the system, and so do the moves and the release after it.
static bool is_press_in_drag_rectangle;
static bool is_scroll_gesture_active;
// The uncommitted text of the input method and the part of it the input method works on.
static NSString *marked_text = @"";
static NSRange marked_selection;
static bool is_discarding_composition;
// The key press the input method and the key bindings are working on, and whether they answered
// with a command, which means that it did not become text.
static NSEvent *interpreted_key_event;
static bool is_interpreted_key_a_command;
// The key press -performKeyEquivalent: has offered to the input method, so that -keyDown: does not
// offer it again.
static NSTimeInterval offered_key_timestamp;
static uint16_t offered_key_code;
static bool has_offered_key;
// Set by the tests: the window counts as visible while it is on the screen, whatever covers it.
static bool is_visibility_assumed;

static uint8_t modifiers_from_flags(NSEventModifierFlags flags) {
    uint8_t modifiers = 0;
    if ((flags & NSEventModifierFlagShift) != 0) modifiers |= MODIFIER_SHIFT;
    if ((flags & NSEventModifierFlagControl) != 0) modifiers |= MODIFIER_CONTROL;
    if ((flags & NSEventModifierFlagOption) != 0) modifiers |= MODIFIER_OPTION;
    if ((flags & NSEventModifierFlagCommand) != 0) modifiers |= MODIFIER_COMMAND;
    return modifiers;
}

static uint32_t layout_character(const UCKeyboardLayout *layout, uint16_t key_code, uint32_t modifier_key_state) {
    if (layout == nullptr) return 0;
    UInt32 dead_key_state = 0;
    UniChar characters[4] = {};
    UniCharCount character_count = 0;
    OSStatus status = UCKeyTranslate(layout, key_code, kUCKeyActionDown, modifier_key_state, LMGetKbdType(),
                                     kUCKeyTranslateNoDeadKeysMask, &dead_key_state, 4, &character_count, characters);
    return status == noErr && character_count == 1 ? characters[0] : 0;
}

static Key key_name_with_layout(const UCKeyboardLayout *layout, uint16_t key_code, uint8_t *modifiers) {
    return platform_key_name(key_code, layout_character(layout, key_code, 0),
                             layout_character(layout, key_code, LAYOUT_STATE_SHIFT),
                             layout_character(layout, key_code, LAYOUT_STATE_COMMAND), modifiers);
}

bool platform_test_name_key(String layout_identifier, uint16_t key_code, uint8_t modifiers, Key *key,
                            uint8_t *named_modifiers) {
    bool is_named = false;
    @autoreleasepool {
        NSString *identifier = [[NSString alloc] initWithBytes:layout_identifier.data
                                                        length:layout_identifier.size
                                                      encoding:NSUTF8StringEncoding];
        if (identifier == nil) return false;
        NSDictionary *filter = @{(__bridge NSString *)kTISPropertyInputSourceID : identifier};
        CFArrayRef sources = TISCreateInputSourceList((__bridge CFDictionaryRef)filter, true);
        if (sources == nullptr) return false;
        if (CFArrayGetCount(sources) > 0) {
            TISInputSourceRef source = (TISInputSourceRef)CFArrayGetValueAtIndex(sources, 0);
            CFDataRef layout_data = (CFDataRef)TISGetInputSourceProperty(source, kTISPropertyUnicodeKeyLayoutData);
            if (layout_data != nullptr) {
                *named_modifiers = modifiers;
                *key =
                    key_name_with_layout((const UCKeyboardLayout *)CFDataGetBytePtr(layout_data), key_code, named_modifiers);
                is_named = true;
            }
        }
        CFRelease(sources);
    }
    return is_named;
}

static void key_press_push(NSEvent *event) {
    PlatformEvent platform_event = {};
    platform_event.kind = PlatformEventKind::KeyPress;
    platform_event.modifiers = modifiers_from_flags(event.modifierFlags);
    platform_event.is_repeat = event.isARepeat;
    TISInputSourceRef source = TISCopyCurrentKeyboardLayoutInputSource();
    CFDataRef layout_data =
        source != nullptr ? (CFDataRef)TISGetInputSourceProperty(source, kTISPropertyUnicodeKeyLayoutData) : nullptr;
    const UCKeyboardLayout *layout =
        layout_data != nullptr ? (const UCKeyboardLayout *)CFDataGetBytePtr(layout_data) : nullptr;
    platform_event.key = key_name_with_layout(layout, event.keyCode, &platform_event.modifiers);
    if (source != nullptr) CFRelease(source);
    if (platform_event.key != Key::None) platform_queue_push(&platform_event, {});
}

static void menu_key_press_push(Key key, uint8_t modifiers) {
    NSEvent *current_event = NSApp.currentEvent;
    PlatformEvent platform_event = {};
    platform_event.kind = PlatformEventKind::KeyPress;
    platform_event.key = key;
    platform_event.modifiers = modifiers;
    platform_event.is_repeat = current_event != nil && current_event.type == NSEventTypeKeyDown && current_event.isARepeat;
    platform_queue_push(&platform_event, {});
}

// Hands a key press to the input method and, when that does not use it, to the system's key
// bindings, which answer through the NSTextInputClient methods. False when the key neither became
// text nor was used by the input method: it is a KeyPress.
static bool key_event_interpret(NSEvent *event) {
    interpreted_key_event = event;
    is_interpreted_key_a_command = false;
    bool is_handled = [view.inputContext handleEvent:event];
    interpreted_key_event = nil;
    return is_handled && !is_interpreted_key_a_command;
}

// Whether AppKit handed over a key instead of text: a function key or a control character.
static bool text_is_key(NSString *text) {
    if (text.length != 1) return false;
    uint32_t character = [text characterAtIndex:0];
    return character < 0x20 || character == 0x7F ||
           (character >= FUNCTION_KEY_CHARACTER_FIRST && character <= FUNCTION_KEY_CHARACTER_LAST);
}

// The number of UTF-8 bytes of the first `unit_count` UTF-16 code units of `units`, never counting
// half of a surrogate pair.
static uint32_t text_prefix_size(const unichar *units, uint64_t total_unit_count, uint64_t unit_count) {
    unit_count = minimum(unit_count, total_unit_count);
    bool is_inside_pair = unit_count > 0 && unit_count < total_unit_count && units[unit_count - 1] >= 0xD800 &&
                          units[unit_count - 1] <= 0xDBFF && units[unit_count] >= 0xDC00 && units[unit_count] <= 0xDFFF;
    if (is_inside_pair) unit_count -= 1;
    return (uint32_t)platform_text_utf16_to_utf8_size(units, unit_count);
}

static void text_event_push(PlatformEventKind kind, NSString *text, NSRange selection) {
    uint64_t unit_count = text.length;
    // Every UTF-16 code unit becomes at least one byte: text this long cannot enter the queue.
    if (unit_count > PLATFORM_EVENT_TEXT_SIZE_LIMIT) return;
    uint64_t arena_mark = text_arena.used_size;
    unichar *units = arena_allocate_array<unichar>(&text_arena, unit_count);
    if (units != nullptr) {
        [text getCharacters:units range:NSMakeRange(0, unit_count)];
        uint64_t size = platform_text_utf16_to_utf8_size(units, unit_count);
        uint8_t *bytes = arena_allocate(&text_arena, size, 1);
        if (bytes != nullptr) {
            platform_text_utf16_to_utf8(units, unit_count, bytes);
            PlatformEvent platform_event = {};
            platform_event.kind = kind;
            if (kind == PlatformEventKind::TextComposition) {
                uint32_t selection_start = text_prefix_size(units, unit_count, selection.location);
                uint32_t selection_end = text_prefix_size(units, unit_count, selection.location + selection.length);
                platform_event.composition_selection_offset = selection_start;
                platform_event.composition_selection_size = selection_end - selection_start;
            }
            platform_queue_push(&platform_event, {bytes, size});
        }
    }
    arena_rewind(&text_arena, arena_mark);
}

static void event_position(NSEvent *event, float *x, float *y) {
    // An event without a window carries a position on the screen.
    NSPoint window_point =
        event.window == nil ? [window convertPointFromScreen:event.locationInWindow] : event.locationInWindow;
    NSPoint point = [view convertPoint:window_point fromView:nil];
    double scale_factor = window.backingScaleFactor;
    *x = (float)(point.x * scale_factor);
    *y = (float)(point.y * scale_factor);
}

static void pointer_event_push(PlatformEventKind kind, NSEvent *event, PointerButton button) {
    PlatformEvent platform_event = {};
    platform_event.kind = kind;
    platform_event.button = button;
    platform_event.modifiers = modifiers_from_flags(event.modifierFlags);
    if (kind == PlatformEventKind::PointerPress)
        platform_event.press_count = (uint8_t)clamp<int64_t>(event.clickCount, 1, PRESS_COUNT_LIMIT);
    event_position(event, &platform_event.x, &platform_event.y);
    platform_queue_push(&platform_event, {});
}

static bool drag_rectangles_contain(NSEvent *event) {
    PlatformShared *shared = &platform_shared;
    float x = 0;
    float y = 0;
    event_position(event, &x, &y);
    bool is_inside = false;
    pthread_mutex_lock(&shared->mutex);
    for (uint32_t index = 0; index < shared->drag_rectangle_count && !is_inside; index += 1) {
        Rectangle rectangle = shared->drag_rectangles[index];
        is_inside =
            x >= rectangle.x && y >= rectangle.y && x < rectangle.x + rectangle.width && y < rectangle.y + rectangle.height;
    }
    pthread_mutex_unlock(&shared->mutex);
    return is_inside;
}

// What the user chose in System Settings for a double press on a title bar.
static void title_strip_double_press() {
    NSUserDefaults *defaults = [NSUserDefaults standardUserDefaults];
    NSString *action = [defaults stringForKey:@"AppleActionOnDoubleClick"];
    if (action == nil) action = [defaults boolForKey:@"AppleMiniaturizeOnDoubleClick"] ? @"Minimize" : @"Maximize";
    if ([action isEqualToString:@"None"]) return;
    if ([action isEqualToString:@"Minimize"]) {
        [window performMiniaturize:nil];
    } else {
        [window performZoom:nil];
    }
}

static void refresh_interval_update() {
    int64_t frames_per_second = window.screen != nil ? window.screen.maximumFramesPerSecond : 0;
    uint64_t interval =
        frames_per_second > 0 ? 1000000000ull / (uint64_t)frames_per_second : REFRESH_INTERVAL_DEFAULT_NANOSECONDS;
    platform_shared.refresh_interval_nanoseconds.store(interval);
}

// Makes new drawables as large as the view, and tells the application when the WindowState changed.
static void window_state_update() {
    PlatformShared *shared = &platform_shared;
    if (window == nil || view == nil) return;
    NSSize pixel_size = [view convertRectToBacking:view.bounds].size;
    double scale_factor = window.backingScaleFactor;
    uint32_t width = (uint32_t)clamp(pixel_size.width + 0.5, 0.0, (double)PLATFORM_TEXTURE_SIZE_LIMIT);
    uint32_t height = (uint32_t)clamp(pixel_size.height + 0.5, 0.0, (double)PLATFORM_TEXTURE_SIZE_LIMIT);
    CAMetalLayer *metal_layer = (CAMetalLayer *)view.layer;
    metal_layer.contentsScale = scale_factor;
    if (width > 0 && height > 0) metal_layer.drawableSize = CGSizeMake(width, height);

    WindowState state = {};
    state.width = width;
    state.height = height;
    state.scale_factor = (float)scale_factor;
    state.is_focused = is_window_focused;
    state.is_fullscreen = (window.styleMask & NSWindowStyleMaskFullScreen) != 0;
    NSRect titled_frame = [NSWindow frameRectForContentRect:NSMakeRect(0, 0, 100, 100) styleMask:NSWindowStyleMaskTitled];
    state.title_strip_height = (float)((titled_frame.size.height - 100.0) * scale_factor);
    if (!state.is_fullscreen) {
        double buttons_end = 0;
        NSWindowButton buttons[] = {NSWindowCloseButton, NSWindowMiniaturizeButton, NSWindowZoomButton};
        for (NSWindowButton button_kind : buttons) {
            NSButton *button = [window standardWindowButton:button_kind];
            if (button != nil) buttons_end = maximum(buttons_end, NSMaxX([button convertRect:button.bounds toView:nil]));
        }
        bool has_large_corners =
            NSProcessInfo.processInfo.operatingSystemVersion.majorVersion >= SYSTEM_VERSION_WITH_LARGE_CORNERS;
        state.window_buttons_width = (float)(buttons_end * scale_factor);
        state.corner_radius =
            (float)((has_large_corners ? WINDOW_CORNER_RADIUS : WINDOW_CORNER_RADIUS_BEFORE_26) * scale_factor);
    }

    pthread_mutex_lock(&shared->mutex);
    shared->drawable_width = width;
    shared->drawable_height = height;
    const WindowState *known = &shared->window_state;
    bool is_changed = known->width != state.width || known->height != state.height ||
                      known->scale_factor != state.scale_factor || known->is_fullscreen != state.is_fullscreen ||
                      known->window_buttons_width != state.window_buttons_width ||
                      known->title_strip_height != state.title_strip_height || known->corner_radius != state.corner_radius;
    // While the system animates into or out of full screen, the application keeps the state it has.
    is_changed = is_changed && !is_in_fullscreen_transition;
    if (is_changed) shared->window_state = state;
    pthread_mutex_unlock(&shared->mutex);
    if (!is_changed) return;
    PlatformEvent platform_event = {};
    platform_event.kind = PlatformEventKind::WindowResize;
    platform_event.width = width;
    platform_event.height = height;
    platform_event.scale_factor = state.scale_factor;
    platform_queue_push(&platform_event, {});
}

static void window_focus_update(bool is_focused) {
    PlatformShared *shared = &platform_shared;
    is_window_focused = is_focused;
    pthread_mutex_lock(&shared->mutex);
    shared->window_state.is_focused = is_focused;
    pthread_mutex_unlock(&shared->mutex);
    PlatformEvent platform_event = {};
    platform_event.kind = PlatformEventKind::WindowFocus;
    platform_event.is_focused = is_focused;
    platform_queue_push(&platform_event, {});
}

// Tells the renderer whether the system shows any part of the window.
static void window_visibility_update() {
    PlatformShared *shared = &platform_shared;
    bool is_uncovered = is_visibility_assumed || (window.occlusionState & NSWindowOcclusionStateVisible) != 0;
    bool is_visible = window.isVisible && is_uncovered;
    pthread_mutex_lock(&shared->mutex);
    bool has_become_visible = is_visible && !shared->is_window_visible;
    shared->is_window_visible = is_visible;
    if (has_become_visible) {
        shared->is_present_requested = true;
        pthread_cond_broadcast(&shared->condition);
    }
    pthread_mutex_unlock(&shared->mutex);
}

static void fullscreen_transition_end() {
    is_in_fullscreen_transition = false;
    window_state_update();
}

static NSCursor *system_pointer_from_shape(PointerShape shape) {
    switch (shape) {
    case PointerShape::Arrow: return [NSCursor arrowCursor];
    case PointerShape::TextBeam: return [NSCursor IBeamCursor];
    case PointerShape::Hand: return [NSCursor pointingHandCursor];
    case PointerShape::ResizeHorizontal: return [NSCursor resizeLeftRightCursor];
    }
    return [NSCursor arrowCursor];
}

static NSString *string_from_text(String text) {
    NSString *string = [[NSString alloc] initWithBytes:text.data length:text.size encoding:NSUTF8StringEncoding];
    if (string != nil) return string;
    uint64_t arena_mark = text_arena.used_size;
    uint64_t sanitized_size = platform_text_sanitized_size(text);
    uint8_t *sanitized = arena_allocate(&text_arena, sanitized_size, 1);
    if (sanitized != nullptr) {
        platform_text_sanitize(text, sanitized);
        string = [[NSString alloc] initWithBytes:sanitized length:sanitized_size encoding:NSUTF8StringEncoding];
    }
    arena_rewind(&text_arena, arena_mark);
    return string != nil ? string : @"";
}

static void path_open_push(NSURL *url) {
    const char *path = url.isFileURL ? url.path.UTF8String : nullptr;
    if (path == nullptr || path[0] != '/') return;
    PlatformEvent platform_event = {};
    platform_event.kind = PlatformEventKind::PathOpen;
    platform_queue_push(&platform_event, string_from_c_string(path));
}

@implementation PlatformView

- (CALayer *)makeBackingLayer {
    CAMetalLayer *metal_layer = [CAMetalLayer layer];
    CGColorSpaceRef color_space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    metal_layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    metal_layer.colorspace = color_space;
    metal_layer.opaque = YES;
    metal_layer.framebufferOnly = YES;
    // One drawable on the screen and one to draw into: a frame is shown at the refresh after the
    // one it was drawn in. A third would queue a frame behind it and add a refresh of latency.
    metal_layer.maximumDrawableCount = 2;
    CGColorSpaceRelease(color_space);
    return metal_layer;
}

- (BOOL)wantsUpdateLayer {
    return YES;
}

- (void)updateLayer {
}

- (BOOL)isFlipped {
    return YES;
}

- (BOOL)isOpaque {
    return YES;
}

- (BOOL)acceptsFirstResponder {
    return YES;
}

- (BOOL)mouseDownCanMoveWindow {
    return NO;
}

// A press on the window while another one has the focus only brings it forward, except where the
// window behaves like a title bar.
- (BOOL)acceptsFirstMouse:(NSEvent *)event {
    return event != nil && drag_rectangles_contain(event);
}

- (void)setFrameSize:(NSSize)size {
    [super setFrameSize:size];
    window_state_update();
}

- (void)viewDidChangeBackingProperties {
    [super viewDidChangeBackingProperties];
    window_state_update();
}

- (void)resetCursorRects {
    [self addCursorRect:self.bounds cursor:system_pointer_from_shape(pointer_shape)];
}

- (void)keyDown:(NSEvent *)event {
    bool was_offered = has_offered_key && offered_key_timestamp == event.timestamp && offered_key_code == event.keyCode;
    has_offered_key = false;
    bool is_composing = marked_text.length > 0;
    bool has_command_or_control = (event.modifierFlags & (NSEventModifierFlagCommand | NSEventModifierFlagControl)) != 0;
    if (was_offered || (!is_composing && has_command_or_control) || !key_event_interpret(event)) key_press_push(event);
}

// AppKit asks here before it looks for a menu item with the key equivalent. While an input method
// composes, the key is its to take.
- (BOOL)performKeyEquivalent:(NSEvent *)event {
    if (event.type != NSEventTypeKeyDown || marked_text.length == 0 || window.firstResponder != self) return NO;
    if (key_event_interpret(event)) return YES;
    has_offered_key = true;
    offered_key_timestamp = event.timestamp;
    offered_key_code = event.keyCode;
    return NO;
}

- (void)undo:(id)sender {
    menu_key_press_push(Key::Z, MODIFIER_COMMAND);
}

- (void)redo:(id)sender {
    menu_key_press_push(Key::Z, MODIFIER_SHIFT | MODIFIER_COMMAND);
}

- (void)cut:(id)sender {
    menu_key_press_push(Key::X, MODIFIER_COMMAND);
}

- (void)copy:(id)sender {
    menu_key_press_push(Key::C, MODIFIER_COMMAND);
}

- (void)paste:(id)sender {
    menu_key_press_push(Key::V, MODIFIER_COMMAND);
}

- (void)selectAll:(id)sender {
    menu_key_press_push(Key::A, MODIFIER_COMMAND);
}

- (void)showKeyList:(id)sender {
    menu_key_press_push(Key::F1, 0);
}

- (void)insertText:(id)string replacementRange:(NSRange)replacementRange {
    NSString *text = [string isKindOfClass:[NSAttributedString class]] ? [string string] : string;
    bool was_composing = marked_text.length > 0;
    // The input method knows no text but its own composition, so a range it names lies in there.
    bool replaces_other_text = !was_composing && replacementRange.location != NSNotFound && replacementRange.length > 0;
    if (is_discarding_composition || replaces_other_text) return;
    if (interpreted_key_event != nil && text_is_key(text)) {
        is_interpreted_key_a_command = true;
        return;
    }
    marked_text = @"";
    marked_selection = NSMakeRange(0, 0);
    if (text.length > 0) {
        text_event_push(PlatformEventKind::TextInput, text, marked_selection);
    } else if (was_composing) {
        text_event_push(PlatformEventKind::TextComposition, text, marked_selection);
    }
}

- (void)setMarkedText:(id)string selectedRange:(NSRange)selectedRange replacementRange:(NSRange)replacementRange {
    NSString *text = [string isKindOfClass:[NSAttributedString class]] ? [string string] : string;
    bool was_composing = marked_text.length > 0;
    if (is_discarding_composition || (text.length == 0 && !was_composing)) return;
    marked_text = [text copy];
    uint64_t selection_start = minimum<uint64_t>(selectedRange.location, text.length);
    uint64_t selection_end =
        minimum<uint64_t>(selection_start + minimum<uint64_t>(selectedRange.length, text.length), text.length);
    marked_selection = NSMakeRange(selection_start, selection_end - selection_start);
    text_event_push(PlatformEventKind::TextComposition, marked_text, marked_selection);
}

- (void)unmarkText {
    NSString *text = marked_text;
    marked_text = @"";
    marked_selection = NSMakeRange(0, 0);
    if (text.length > 0 && !is_discarding_composition) text_event_push(PlatformEventKind::TextInput, text, marked_selection);
}

- (void)doCommandBySelector:(SEL)selector {
    is_interpreted_key_a_command = true;
}

- (BOOL)hasMarkedText {
    return marked_text.length > 0;
}

- (NSRange)markedRange {
    return marked_text.length > 0 ? NSMakeRange(0, marked_text.length) : NSMakeRange(NSNotFound, 0);
}

- (NSRange)selectedRange {
    return marked_selection;
}

- (NSAttributedString *)attributedSubstringForProposedRange:(NSRange)range actualRange:(NSRangePointer)actualRange {
    if (range.location >= marked_text.length) return nil;
    NSRange available_range =
        NSMakeRange(range.location, minimum<uint64_t>(range.length, marked_text.length - range.location));
    if (actualRange != nullptr) *actualRange = available_range;
    return [[NSAttributedString alloc] initWithString:[marked_text substringWithRange:available_range]];
}

- (NSArray<NSAttributedStringKey> *)validAttributesForMarkedText {
    return @[];
}

- (NSRect)firstRectForCharacterRange:(NSRange)range actualRange:(NSRangePointer)actualRange {
    PlatformShared *shared = &platform_shared;
    pthread_mutex_lock(&shared->mutex);
    Rectangle rectangle = shared->text_input_rectangle;
    pthread_mutex_unlock(&shared->mutex);
    double scale_factor = window.backingScaleFactor;
    NSRect view_rectangle = NSMakeRect(rectangle.x / scale_factor, rectangle.y / scale_factor,
                                       rectangle.width / scale_factor, rectangle.height / scale_factor);
    return [window convertRectToScreen:[self convertRect:view_rectangle toView:nil]];
}

- (NSUInteger)characterIndexForPoint:(NSPoint)point {
    return NSNotFound;
}

- (void)mouseDown:(NSEvent *)event {
    is_press_in_drag_rectangle = drag_rectangles_contain(event);
    if (!is_press_in_drag_rectangle) {
        pointer_event_push(PlatformEventKind::PointerPress, event, PointerButton::Left);
    } else if (event.clickCount == 2) {
        title_strip_double_press();
    } else {
        [window performWindowDragWithEvent:event];
    }
}

- (void)mouseDragged:(NSEvent *)event {
    if (!is_press_in_drag_rectangle) pointer_event_push(PlatformEventKind::PointerMove, event, PointerButton::Left);
}

- (void)mouseUp:(NSEvent *)event {
    if (!is_press_in_drag_rectangle) pointer_event_push(PlatformEventKind::PointerRelease, event, PointerButton::Left);
    is_press_in_drag_rectangle = false;
}

- (void)rightMouseDown:(NSEvent *)event {
    pointer_event_push(PlatformEventKind::PointerPress, event, PointerButton::Right);
}

- (void)rightMouseDragged:(NSEvent *)event {
    pointer_event_push(PlatformEventKind::PointerMove, event, PointerButton::Right);
}

- (void)rightMouseUp:(NSEvent *)event {
    pointer_event_push(PlatformEventKind::PointerRelease, event, PointerButton::Right);
}

- (void)otherMouseDown:(NSEvent *)event {
    if (event.buttonNumber == 2) pointer_event_push(PlatformEventKind::PointerPress, event, PointerButton::Middle);
}

- (void)otherMouseDragged:(NSEvent *)event {
    pointer_event_push(PlatformEventKind::PointerMove, event, PointerButton::Middle);
}

- (void)otherMouseUp:(NSEvent *)event {
    if (event.buttonNumber == 2) pointer_event_push(PlatformEventKind::PointerRelease, event, PointerButton::Middle);
}

- (void)mouseMoved:(NSEvent *)event {
    pointer_event_push(PlatformEventKind::PointerMove, event, PointerButton::Left);
}

- (void)mouseExited:(NSEvent *)event {
    PlatformEvent platform_event = {};
    platform_event.kind = PlatformEventKind::PointerLeave;
    platform_queue_push(&platform_event, {});
}

- (void)scrollWheel:(NSEvent *)event {
    PlatformEvent platform_event = {};
    platform_event.kind = PlatformEventKind::Scroll;
    platform_event.modifiers = modifiers_from_flags(event.modifierFlags);
    event_position(event, &platform_event.x, &platform_event.y);
    NSEventPhase phase = event.phase;
    if (event.momentumPhase != NSEventPhaseNone) {
        platform_event.scroll_phase = ScrollPhase::Momentum;
    } else if (phase == NSEventPhaseNone) {
        platform_event.scroll_phase = ScrollPhase::Single;
    } else if ((phase & NSEventPhaseBegan) != 0) {
        platform_event.scroll_phase = ScrollPhase::Begin;
        is_scroll_gesture_active = true;
    } else if ((phase & NSEventPhaseChanged) != 0 && is_scroll_gesture_active) {
        platform_event.scroll_phase = ScrollPhase::Continue;
    } else if ((phase & (NSEventPhaseEnded | NSEventPhaseCancelled)) != 0 && is_scroll_gesture_active) {
        platform_event.scroll_phase = ScrollPhase::End;
        is_scroll_gesture_active = false;
    } else {
        // Fingers that rest on the trackpad without moving are no gesture yet.
        return;
    }
    if (event.hasPreciseScrollingDeltas) {
        double scale_factor = window.backingScaleFactor;
        platform_event.delta_x = (float)(event.scrollingDeltaX * scale_factor);
        platform_event.delta_y = (float)(event.scrollingDeltaY * scale_factor);
    } else {
        platform_event.is_delta_in_rows = true;
        platform_event.delta_x = (float)event.scrollingDeltaX;
        platform_event.delta_y = (float)event.scrollingDeltaY;
    }
    platform_queue_push(&platform_event, {});
}

- (NSDragOperation)draggingEntered:(id<NSDraggingInfo>)sender {
    bool has_files = [[sender draggingPasteboard] canReadObjectForClasses:@[ [NSURL class] ]
                                                                  options:@{NSPasteboardURLReadingFileURLsOnlyKey : @YES}];
    return has_files ? NSDragOperationCopy : NSDragOperationNone;
}

- (BOOL)performDragOperation:(id<NSDraggingInfo>)sender {
    NSArray<NSURL *> *urls =
        [[sender draggingPasteboard] readObjectsForClasses:@[ [NSURL class] ]
                                                   options:@{NSPasteboardURLReadingFileURLsOnlyKey : @YES}];
    for (NSURL *url in urls) path_open_push(url);
    return urls.count > 0;
}

- (BOOL)windowShouldClose:(NSWindow *)sender {
    platform_quit_request_begin();
    return NO;
}

- (void)windowDidBecomeKey:(NSNotification *)notification {
    window_focus_update(true);
}

- (void)windowDidResignKey:(NSNotification *)notification {
    window_focus_update(false);
}

- (void)windowDidChangeScreen:(NSNotification *)notification {
    refresh_interval_update();
    window_state_update();
}

- (void)windowDidChangeOcclusionState:(NSNotification *)notification {
    window_visibility_update();
}

- (void)windowWillEnterFullScreen:(NSNotification *)notification {
    is_in_fullscreen_transition = true;
}

- (void)windowDidEnterFullScreen:(NSNotification *)notification {
    fullscreen_transition_end();
}

- (void)windowDidFailToEnterFullScreen:(NSWindow *)sender {
    fullscreen_transition_end();
}

- (void)windowWillExitFullScreen:(NSNotification *)notification {
    is_in_fullscreen_transition = true;
}

- (void)windowDidExitFullScreen:(NSNotification *)notification {
    fullscreen_transition_end();
}

- (void)windowDidFailToExitFullScreen:(NSWindow *)sender {
    fullscreen_transition_end();
}

@end

void *platform_window_create(String title) {
    text_arena = arena_create(TEXT_ARENA_SIZE);
    NSRect content_rectangle = NSMakeRect(0, 0, WINDOW_WIDTH_INITIAL, WINDOW_HEIGHT_INITIAL);
    NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable |
                              NSWindowStyleMaskResizable | NSWindowStyleMaskFullSizeContentView;
    window = [[NSWindow alloc] initWithContentRect:content_rectangle
                                         styleMask:style
                                           backing:NSBackingStoreBuffered
                                             defer:NO];
    window.releasedWhenClosed = NO;
    window.titlebarAppearsTransparent = YES;
    window.titleVisibility = NSWindowTitleHidden;
    window.title = string_from_text(title);
    window.tabbingMode = NSWindowTabbingModeDisallowed;
    window.collectionBehavior = NSWindowCollectionBehaviorFullScreenPrimary;
    window.contentMinSize = NSMakeSize(WINDOW_WIDTH_MINIMUM, WINDOW_HEIGHT_MINIMUM);
    window.restorable = NO;
    [window center];
    // Only the bundled application remembers its frame: a bare executable, such as a test, leaves
    // nothing in the user's preferences.
    if (NSBundle.mainBundle.bundleIdentifier != nil) [window setFrameAutosaveName:@"cx"];

    view = [[PlatformView alloc] initWithFrame:content_rectangle];
    view.wantsLayer = YES;
    view.layerContentsRedrawPolicy = NSViewLayerContentsRedrawNever;
    // A frame of another size than the view stays at the top-left corner, unscaled.
    view.layerContentsPlacement = NSViewLayerContentsPlacementTopLeft;
    NSTrackingAreaOptions tracking_options =
        NSTrackingMouseEnteredAndExited | NSTrackingMouseMoved | NSTrackingActiveAlways | NSTrackingInVisibleRect;
    [view addTrackingArea:[[NSTrackingArea alloc] initWithRect:NSZeroRect options:tracking_options owner:view userInfo:nil]];
    [view registerForDraggedTypes:@[ NSPasteboardTypeFileURL ]];
    window.contentView = view;
    window.delegate = view;
    [window makeFirstResponder:view];
    if (![view.layer isKindOfClass:[CAMetalLayer class]]) return nullptr;
    refresh_interval_update();
    window_state_update();
    return (__bridge void *)view.layer;
}

void platform_window_destroy() {
    window.delegate = nil;
    [window close];
    window = nil;
    view = nil;
    marked_text = @"";
    marked_selection = NSMakeRange(0, 0);
    interpreted_key_event = nil;
    is_window_focused = false;
    is_in_fullscreen_transition = false;
    is_press_in_drag_rectangle = false;
    is_scroll_gesture_active = false;
    has_offered_key = false;
    is_visibility_assumed = false;
    pointer_shape = PointerShape::Arrow;
    arena_destroy(&text_arena);
}

void platform_window_apply_changes() {
    PlatformShared *shared = &platform_shared;
    uint8_t title[PLATFORM_TITLE_SIZE_LIMIT];
    pthread_mutex_lock(&shared->mutex);
    shared->is_apply_requested = false;
    bool is_title_changed = shared->is_title_changed;
    bool is_pointer_shape_changed = shared->is_pointer_shape_changed;
    bool is_dark_changed = shared->is_dark_changed;
    bool is_text_input_rectangle_changed = shared->is_text_input_rectangle_changed;
    bool is_background_changed = shared->is_background_changed;
    bool should_show_window = shared->should_show_window;
    shared->is_title_changed = false;
    shared->is_pointer_shape_changed = false;
    shared->is_dark_changed = false;
    shared->is_text_input_rectangle_changed = false;
    shared->is_background_changed = false;
    shared->should_show_window = false;
    uint64_t title_size = shared->title_size;
    memcpy(title, shared->title, title_size);
    PointerShape wanted_pointer_shape = shared->pointer_shape;
    bool is_dark = shared->is_dark;
    Color background = shared->background;
    pthread_mutex_unlock(&shared->mutex);
    if (window == nil) return;

    if (is_title_changed) window.title = string_from_text({title, title_size});
    if (is_pointer_shape_changed) {
        pointer_shape = wanted_pointer_shape;
        [window invalidateCursorRectsForView:view];
    }
    if (is_dark_changed)
        window.appearance = [NSAppearance appearanceNamed:is_dark ? NSAppearanceNameDarkAqua : NSAppearanceNameAqua];
    if (is_text_input_rectangle_changed) [view.inputContext invalidateCharacterCoordinates];
    if (is_background_changed) {
        NSColor *color = [NSColor colorWithSRGBRed:background.red / 255.0
                                             green:background.green / 255.0
                                              blue:background.blue / 255.0
                                             alpha:1.0];
        window.backgroundColor = color;
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        view.layer.backgroundColor = color.CGColor;
        [CATransaction commit];
    }
    if (should_show_window) {
        [window makeKeyAndOrderFront:nil];
        [NSApp activate];
        window_visibility_update();
        // What was presented while the window was hidden may never have reached the screen.
        pthread_mutex_lock(&shared->mutex);
        shared->is_present_requested = true;
        pthread_cond_broadcast(&shared->condition);
        pthread_mutex_unlock(&shared->mutex);
    }
}

void platform_window_end_text_composition() {
    PlatformShared *shared = &platform_shared;
    is_discarding_composition = true;
    [view.inputContext discardMarkedText];
    is_discarding_composition = false;
    marked_text = @"";
    marked_selection = NSMakeRange(0, 0);
    pthread_mutex_lock(&shared->mutex);
    platform_queue_remove_kind(PlatformEventKind::TextComposition);
    pthread_mutex_unlock(&shared->mutex);
}

static NSEventModifierFlags flags_from_modifiers(uint8_t modifiers) {
    NSEventModifierFlags flags = 0;
    if ((modifiers & MODIFIER_SHIFT) != 0) flags |= NSEventModifierFlagShift;
    if ((modifiers & MODIFIER_CONTROL) != 0) flags |= NSEventModifierFlagControl;
    if ((modifiers & MODIFIER_OPTION) != 0) flags |= NSEventModifierFlagOption;
    if ((modifiers & MODIFIER_COMMAND) != 0) flags |= NSEventModifierFlagCommand;
    return flags;
}

// The position of a pixel of the view in the coordinates of Quartz events: points from the top-left
// corner of the first screen.
static CGPoint test_input_position(const PlatformTestInput *input) {
    double scale_factor = window.backingScaleFactor;
    NSPoint window_point = [view convertPoint:NSMakePoint(input->x / scale_factor, input->y / scale_factor) toView:nil];
    NSPoint screen_point = [window convertPointToScreen:window_point];
    return CGPointMake(screen_point.x, NSMaxY(NSScreen.screens.firstObject.frame) - screen_point.y);
}

static NSEvent *test_pointer_event(const PlatformTestInput *input, CGEventType left_type, CGEventType right_type,
                                   CGEventType other_type) {
    CGEventType type =
        input->button == PointerButton::Left ? left_type : (input->button == PointerButton::Right ? right_type : other_type);
    CGMouseButton button = input->button == PointerButton::Left
                               ? kCGMouseButtonLeft
                               : (input->button == PointerButton::Right ? kCGMouseButtonRight : kCGMouseButtonCenter);
    CGEventRef quartz_event = CGEventCreateMouseEvent(nullptr, type, test_input_position(input), button);
    CGEventSetFlags(quartz_event, (CGEventFlags)flags_from_modifiers(input->modifiers));
    CGEventSetIntegerValueField(quartz_event, kCGMouseEventClickState, input->press_count);
    NSEvent *event = [NSEvent eventWithCGEvent:quartz_event];
    CFRelease(quartz_event);
    return event;
}

static NSEvent *test_scroll_event(const PlatformTestInput *input) {
    CGScrollEventUnit unit = input->is_delta_in_rows ? kCGScrollEventUnitLine : kCGScrollEventUnitPixel;
    CGEventRef quartz_event =
        CGEventCreateScrollWheelEvent2(nullptr, unit, 2, (int32_t)input->delta_y, (int32_t)input->delta_x, 0);
    int64_t phase = 0;
    int64_t momentum_phase = 0;
    switch (input->scroll_phase) {
    case ScrollPhase::Single: break;
    case ScrollPhase::Begin: phase = kCGScrollPhaseBegan; break;
    case ScrollPhase::Continue: phase = kCGScrollPhaseChanged; break;
    case ScrollPhase::End: phase = kCGScrollPhaseEnded; break;
    case ScrollPhase::Momentum: momentum_phase = kCGMomentumScrollPhaseContinue; break;
    }
    CGEventSetIntegerValueField(quartz_event, kCGScrollWheelEventScrollPhase, phase);
    CGEventSetIntegerValueField(quartz_event, kCGScrollWheelEventMomentumPhase, momentum_phase);
    CGEventSetLocation(quartz_event, test_input_position(input));
    CGEventSetFlags(quartz_event, (CGEventFlags)flags_from_modifiers(input->modifiers));
    NSEvent *event = [NSEvent eventWithCGEvent:quartz_event];
    CFRelease(quartz_event);
    return event;
}

// The character AppKit gives the event of a key that types nothing, and the flags it adds; 0 for
// any other key.
static uint32_t function_key_character(uint16_t key_code, NSEventModifierFlags *flags) {
    static const uint16_t FUNCTION_KEY_CODES[12] = {kVK_F1, kVK_F2, kVK_F3, kVK_F4,  kVK_F5,  kVK_F6,
                                                    kVK_F7, kVK_F8, kVK_F9, kVK_F10, kVK_F11, kVK_F12};
    for (uint32_t index = 0; index < 12; index += 1) {
        if (key_code != FUNCTION_KEY_CODES[index]) continue;
        *flags |= NSEventModifierFlagFunction;
        return NSF1FunctionKey + index;
    }
    uint32_t character = 0;
    switch (key_code) {
    case kVK_LeftArrow: character = NSLeftArrowFunctionKey; break;
    case kVK_RightArrow: character = NSRightArrowFunctionKey; break;
    case kVK_UpArrow: character = NSUpArrowFunctionKey; break;
    case kVK_DownArrow: character = NSDownArrowFunctionKey; break;
    case kVK_Home: character = NSHomeFunctionKey; break;
    case kVK_End: character = NSEndFunctionKey; break;
    case kVK_PageUp: character = NSPageUpFunctionKey; break;
    case kVK_PageDown: character = NSPageDownFunctionKey; break;
    case kVK_ForwardDelete: character = NSDeleteFunctionKey; break;
    case kVK_Delete: return NSDeleteCharacter;
    case kVK_Return: return NSCarriageReturnCharacter;
    case kVK_ANSI_KeypadEnter: return NSEnterCharacter;
    case kVK_Tab: return (*flags & NSEventModifierFlagShift) != 0 ? NSBackTabCharacter : NSTabCharacter;
    case kVK_Escape: return 0x1B;
    default: return 0;
    }
    *flags |= NSEventModifierFlagFunction;
    bool is_arrow =
        key_code == kVK_LeftArrow || key_code == kVK_RightArrow || key_code == kVK_UpArrow || key_code == kVK_DownArrow;
    if (is_arrow) *flags |= NSEventModifierFlagNumericPad;
    return character;
}

// What the layout types for a key with the modifiers of `modifier_key_state`: nothing for a dead key.
static NSString *layout_text(const UCKeyboardLayout *layout, uint16_t key_code, uint32_t modifier_key_state) {
    if (layout == nullptr) return @"";
    UInt32 dead_key_state = 0;
    UniChar characters[8] = {};
    UniCharCount character_count = 0;
    OSStatus status = UCKeyTranslate(layout, key_code, kUCKeyActionDown, modifier_key_state, LMGetKbdType(), 0,
                                     &dead_key_state, 8, &character_count, characters);
    return status == noErr ? [NSString stringWithCharacters:characters length:character_count] : @"";
}

static NSEvent *test_keyboard_event(const PlatformTestInput *input) {
    NSEventModifierFlags flags = flags_from_modifiers(input->modifiers);
    NSString *characters = @"";
    NSString *unmodified_characters = @"";
    unichar function_character = (unichar)function_key_character(input->key_code, &flags);
    if (function_character != 0) {
        characters = [NSString stringWithCharacters:&function_character length:1];
        unmodified_characters = characters;
    } else {
        TISInputSourceRef source = TISCopyCurrentKeyboardLayoutInputSource();
        CFDataRef layout_data =
            source != nullptr ? (CFDataRef)TISGetInputSourceProperty(source, kTISPropertyUnicodeKeyLayoutData) : nullptr;
        const UCKeyboardLayout *layout =
            layout_data != nullptr ? (const UCKeyboardLayout *)CFDataGetBytePtr(layout_data) : nullptr;
        uint32_t modifier_key_state = 0;
        if ((input->modifiers & MODIFIER_SHIFT) != 0) modifier_key_state |= shiftKey >> 8;
        if ((input->modifiers & MODIFIER_CONTROL) != 0) modifier_key_state |= controlKey >> 8;
        if ((input->modifiers & MODIFIER_OPTION) != 0) modifier_key_state |= optionKey >> 8;
        if ((input->modifiers & MODIFIER_COMMAND) != 0) modifier_key_state |= cmdKey >> 8;
        characters = layout_text(layout, input->key_code, modifier_key_state);
        unmodified_characters = layout_text(layout, input->key_code, modifier_key_state & LAYOUT_STATE_SHIFT);
        if (source != nullptr) CFRelease(source);
    }
    return [NSEvent keyEventWithType:NSEventTypeKeyDown
                            location:NSZeroPoint
                       modifierFlags:flags
                           timestamp:NSProcessInfo.processInfo.systemUptime
                        windowNumber:window.windowNumber
                             context:nil
                          characters:characters
         charactersIgnoringModifiers:unmodified_characters
                           isARepeat:input->is_repeat
                             keyCode:input->key_code];
}

void platform_window_read_test_window(PlatformTestWindow *test_window) {
    if (window == nil) return;
    test_window->is_shown = window.isVisible && (window.occlusionState & NSWindowOcclusionStateVisible) != 0;
    String title = string_from_c_string(window.title.UTF8String);
    test_window->title_size = (uint32_t)minimum<uint64_t>(title.size, sizeof(test_window->title));
    memcpy(test_window->title, title.data, test_window->title_size);
    test_window->is_low_power_mode = NSProcessInfo.processInfo.isLowPowerModeEnabled;
    NSScreen *screen = window.screen;
    if (screen == nil) return;
    test_window->has_display = true;
    test_window->display_id = [screen.deviceDescription[@"NSScreenNumber"] unsignedIntValue];
    test_window->is_display_asleep = CGDisplayIsAsleep(test_window->display_id);
    test_window->frames_per_second = (uint32_t)maximum<int64_t>(screen.maximumFramesPerSecond, 0);
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(test_window->display_id);
    if (mode != nullptr) {
        test_window->mode_frames_per_second = CGDisplayModeGetRefreshRate(mode);
        CGDisplayModeRelease(mode);
    }
    String display_name = string_from_c_string(screen.localizedName.UTF8String);
    test_window->display_name_size = (uint8_t)platform_text_cut_size(display_name, sizeof(test_window->display_name));
    memcpy(test_window->display_name, display_name.data, test_window->display_name_size);
}

void platform_window_send_test_input(const PlatformTestInput *input) {
    if (window == nil) return;
    NSString *text = string_from_text(input->text);
    switch (input->kind) {
    case PlatformTestInputKind::KeyPress:
    case PlatformTestInputKind::KeyboardPress: {
        NSEvent *event = input->kind == PlatformTestInputKind::KeyboardPress
                             ? test_keyboard_event(input)
                             : [NSEvent keyEventWithType:NSEventTypeKeyDown
                                                      location:NSZeroPoint
                                                 modifierFlags:flags_from_modifiers(input->modifiers)
                                                     timestamp:NSProcessInfo.processInfo.systemUptime
                                                  windowNumber:window.windowNumber
                                                       context:nil
                                                    characters:text
                                   charactersIgnoringModifiers:text
                                                     isARepeat:input->is_repeat
                                                       keyCode:input->key_code];
        // The order in which the application object offers a key press.
        if (![view performKeyEquivalent:event] && ![NSApp.mainMenu performKeyEquivalent:event]) [view keyDown:event];
        break;
    }
    case PlatformTestInputKind::PointerPress: {
        NSEvent *event = test_pointer_event(input, kCGEventLeftMouseDown, kCGEventRightMouseDown, kCGEventOtherMouseDown);
        if (input->button == PointerButton::Left) [view mouseDown:event];
        if (input->button == PointerButton::Right) [view rightMouseDown:event];
        if (input->button == PointerButton::Middle) [view otherMouseDown:event];
        break;
    }
    case PlatformTestInputKind::PointerRelease: {
        NSEvent *event = test_pointer_event(input, kCGEventLeftMouseUp, kCGEventRightMouseUp, kCGEventOtherMouseUp);
        if (input->button == PointerButton::Left) [view mouseUp:event];
        if (input->button == PointerButton::Right) [view rightMouseUp:event];
        if (input->button == PointerButton::Middle) [view otherMouseUp:event];
        break;
    }
    case PlatformTestInputKind::PointerMove:
        [view mouseMoved:test_pointer_event(input, kCGEventMouseMoved, kCGEventMouseMoved, kCGEventMouseMoved)];
        break;
    case PlatformTestInputKind::Scroll: [view scrollWheel:test_scroll_event(input)]; break;
    case PlatformTestInputKind::TextInput: [view insertText:text replacementRange:NSMakeRange(NSNotFound, 0)]; break;
    case PlatformTestInputKind::TextComposition:
        [view setMarkedText:text
               selectedRange:NSMakeRange(input->selection_offset, input->selection_size)
            replacementRange:NSMakeRange(NSNotFound, 0)];
        break;
    case PlatformTestInputKind::MenuItem: {
        SEL action = @selector(selectAll:);
        if (input->key == Key::Z) action = (input->modifiers & MODIFIER_SHIFT) != 0 ? @selector(redo:) : @selector(undo:);
        if (input->key == Key::X) action = @selector(cut:);
        if (input->key == Key::C) action = @selector(copy:);
        if (input->key == Key::V) action = @selector(paste:);
        if (input->key == Key::F1) action = @selector(showKeyList:);
        [NSApp sendAction:action to:view from:nil];
        break;
    }
    case PlatformTestInputKind::PointerLeave:
        [view mouseExited:[NSEvent enterExitEventWithType:NSEventTypeMouseExited
                                                 location:NSZeroPoint
                                            modifierFlags:0
                                                timestamp:NSProcessInfo.processInfo.systemUptime
                                             windowNumber:window.windowNumber
                                                  context:nil
                                              eventNumber:0
                                           trackingNumber:0
                                                 userData:nullptr]];
        break;
    case PlatformTestInputKind::WindowSize: [window setContentSize:NSMakeSize(input->x, input->y)]; break;
    case PlatformTestInputKind::WindowHide:
        [window orderOut:nil];
        window_visibility_update();
        break;
    case PlatformTestInputKind::WindowShow:
        [window orderFront:nil];
        window_visibility_update();
        break;
    case PlatformTestInputKind::QuitEvent: {
        NSAppleEventDescriptor *target =
            [NSAppleEventDescriptor descriptorWithProcessIdentifier:NSProcessInfo.processInfo.processIdentifier];
        NSAppleEventDescriptor *event = [NSAppleEventDescriptor appleEventWithEventClass:kCoreEventClass
                                                                                 eventID:kAEQuitApplication
                                                                        targetDescriptor:target
                                                                                returnID:kAutoGenerateReturnID
                                                                           transactionID:kAnyTransactionID];
        [event sendEventWithOptions:NSAppleEventSendNoReply timeout:kAEDefaultTimeout error:nil];
        break;
    }
    case PlatformTestInputKind::VisibilityAssume:
    case PlatformTestInputKind::VisibilityObserve:
        is_visibility_assumed = input->kind == PlatformTestInputKind::VisibilityAssume;
        window_visibility_update();
        break;
    case PlatformTestInputKind::Nothing: break;
    }
}
