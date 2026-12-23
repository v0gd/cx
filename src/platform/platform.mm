#import <Cocoa/Cocoa.h>
#include <sys/resource.h>
#include <sys/sysctl.h>

#include "base/string.h"
#include "platform/platform_internal.h"

// The threads of the platform layer and what each owns.
//
// First thread (the one the process started on): AppKit. The application object, its delegate, the
// menu, the window, the view and what they hold (marked text, quit requests in progress, the
// pasteboard) are touched by this thread only. It is entered through AppKit's delegate and
// responder methods, which translate into PlatformEvent values, and through one run loop source,
// which pulls the requests of the main loop thread from PlatformShared.requests. It never waits for
// another thread: it takes the mutex for a few assignments at a time.
//
// Main loop thread (started by the application): calls every public function except
// platform_create, platform_run_system_loop and platform_destroy. It owns the renderer (device,
// pipeline, textures, instance buffers, the last frame). What it wants
// from AppKit it writes into PlatformShared and hands over as a request; it waits for the requests
// that return something (clipboard, panels) or must be finished (ending a composition).
//
// Drawable thread: calls -[CAMetalLayer nextDrawable] and nothing else (platform_render.mm).
//
// Start queue and watch queue: two serial dispatch queues that own the FSEvents streams. The first
// asks the system to start them; on the second they deliver, which only adds changed directories
// to PlatformShared.watches, and end (platform_watch.mm).
//
// PlatformShared (platform_internal.h) holds everything two threads touch, guarded by its one
// mutex; its two atomics are the exceptions. platform_wake may be called from any thread.
//
// Headless mode has no first thread and no drawable thread: every function runs on its caller's.

constexpr uint32_t QUIT_EVENT_LIMIT = 8;
static NSString *const CLIPBOARD_BYTES_TYPE = @"dev.cx-editor.cx.clipboard-bytes";

@interface PlatformApplicationDelegate : NSObject <NSApplicationDelegate>
@end

static PlatformApplicationDelegate *application_delegate;
// AppKit finishes launching once in a process, however often a platform is created in it.
static bool has_application_launched;
static CFRunLoopSourceRef request_source;
static NSPasteboard *clipboard_pasteboard;
// The change count of the pasteboard after cx wrote to it last; -1 when it never did.
static NSInteger clipboard_change_count;
static bool is_clipboard_private;
static uint8_t *headless_clipboard;
static uint64_t headless_clipboard_size;
static bool has_headless_clipboard;
// A quit request stays pending from its QuitRequest event to its answer. The quit Apple events
// that arrived meanwhile (Dock, logout, restart, shutdown) are suspended, so that their senders
// wait for the answer too.
static bool is_quit_request_pending;
static NSAppleEventDescriptor *quit_replies[QUIT_EVENT_LIMIT];
static NSAppleEventManagerSuspensionID quit_suspensions[QUIT_EVENT_LIMIT];
static uint32_t quit_event_count;

// The signals that end a process unless it says otherwise: with a window they ask to quit as the
// menu does. One that the process was started with ignored (nohup) stays ignored.
constexpr uint32_t QUIT_SIGNAL_COUNT = 3;
static const int32_t QUIT_SIGNALS[QUIT_SIGNAL_COUNT] = {SIGTERM, SIGHUP, SIGINT};
static dispatch_source_t quit_signal_sources[QUIT_SIGNAL_COUNT];

void platform_quit_request_begin() {
    if (is_quit_request_pending) return;
    is_quit_request_pending = true;
    PlatformEvent event = {};
    event.kind = PlatformEventKind::QuitRequest;
    platform_queue_push(&event, {});
}

static void quit_request_answer(bool should_quit) {
    NSAppleEventManager *manager = [NSAppleEventManager sharedAppleEventManager];
    for (uint32_t index = 0; index < quit_event_count; index += 1) {
        if (!should_quit) {
            [quit_replies[index] setParamDescriptor:[NSAppleEventDescriptor descriptorWithInt32:userCanceledErr]
                                         forKeyword:keyErrorNumber];
        }
        [manager resumeWithSuspensionID:quit_suspensions[index]];
        quit_replies[index] = nil;
    }
    quit_event_count = 0;
    is_quit_request_pending = false;
}

static void quit_signals_create() {
    for (uint32_t index = 0; index < QUIT_SIGNAL_COUNT; index += 1) {
        if (signal(QUIT_SIGNALS[index], SIG_IGN) == SIG_IGN) continue;
        dispatch_source_t source = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, (uintptr_t)QUIT_SIGNALS[index], 0,
                                                          dispatch_get_main_queue());
        if (source == nil) {
            signal(QUIT_SIGNALS[index], SIG_DFL);
            continue;
        }
        dispatch_source_set_event_handler(source, ^{ platform_quit_request_begin(); });
        dispatch_resume(source);
        quit_signal_sources[index] = source;
    }
}

static void quit_signals_destroy() {
    for (uint32_t index = 0; index < QUIT_SIGNAL_COUNT; index += 1) {
        if (quit_signal_sources[index] == nil) continue;
        dispatch_source_cancel(quit_signal_sources[index]);
        quit_signal_sources[index] = nil;
        signal(QUIT_SIGNALS[index], SIG_DFL);
    }
}

static ClipboardResult clipboard_write_system(String text) {
    NSData *bytes = [NSData dataWithBytes:text.data length:text.size];
    NSString *string = [[NSString alloc] initWithBytes:text.data length:text.size encoding:NSUTF8StringEncoding];
    if (string == nil) {
        uint64_t sanitized_size = platform_text_sanitized_size(text);
        Arena arena = arena_create(sanitized_size);
        uint8_t *sanitized = arena_allocate(&arena, sanitized_size, 1);
        if (sanitized != nullptr) {
            platform_text_sanitize(text, sanitized);
            string = [[NSString alloc] initWithBytes:sanitized length:sanitized_size encoding:NSUTF8StringEncoding];
        }
        arena_destroy(&arena);
    }
    if (bytes == nil || string == nil) return ClipboardResult::Failed;
    NSPasteboardItem *item = [NSPasteboardItem new];
    if (![item setData:bytes forType:CLIPBOARD_BYTES_TYPE] || ![item setString:string forType:NSPasteboardTypeString]) {
        return ClipboardResult::Failed;
    }
    [clipboard_pasteboard clearContents];
    if (![clipboard_pasteboard writeObjects:@[ item ]]) return ClipboardResult::Failed;
    clipboard_change_count = clipboard_pasteboard.changeCount;
    return ClipboardResult::Ok;
}

static ClipboardResult clipboard_read_system(Arena *arena, String *text) {
    if (clipboard_pasteboard.changeCount == clipboard_change_count) {
        NSData *bytes = [clipboard_pasteboard dataForType:CLIPBOARD_BYTES_TYPE];
        if (bytes != nil) {
            if (bytes.length > PLATFORM_CLIPBOARD_SIZE_LIMIT) return ClipboardResult::TooLarge;
            uint8_t *copy = arena_allocate(arena, bytes.length, 1);
            if (copy == nullptr) return ClipboardResult::TooLarge;
            [bytes getBytes:copy length:bytes.length];
            *text = {copy, bytes.length};
            return ClipboardResult::Ok;
        }
    }
    NSString *string = [clipboard_pasteboard stringForType:NSPasteboardTypeString];
    if (string == nil) return ClipboardResult::Empty;
    // Every UTF-16 code unit becomes at least one byte, which bounds the work below.
    uint64_t unit_count = string.length;
    if (unit_count > PLATFORM_CLIPBOARD_SIZE_LIMIT) return ClipboardResult::TooLarge;
    constexpr uint64_t CHUNK_UNIT_COUNT = 4096;
    unichar units[CHUNK_UNIT_COUNT];
    uint8_t *copy = nullptr;
    uint64_t size = 0;
    // The first pass measures, the second converts. A chunk never ends between the two halves of
    // a surrogate pair.
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        uint64_t written_size = 0;
        for (uint64_t unit_offset = 0; unit_offset < unit_count;) {
            uint64_t chunk_unit_count = minimum(unit_count - unit_offset, CHUNK_UNIT_COUNT);
            [string getCharacters:units range:NSMakeRange(unit_offset, chunk_unit_count)];
            bool ends_inside_pair = unit_offset + chunk_unit_count < unit_count && units[chunk_unit_count - 1] >= 0xD800 &&
                                    units[chunk_unit_count - 1] <= 0xDBFF;
            if (ends_inside_pair && chunk_unit_count > 1) chunk_unit_count -= 1;
            if (pass == 1) platform_text_utf16_to_utf8(units, chunk_unit_count, copy + written_size);
            written_size += platform_text_utf16_to_utf8_size(units, chunk_unit_count);
            unit_offset += chunk_unit_count;
        }
        if (pass == 0) {
            size = written_size;
            if (size > PLATFORM_CLIPBOARD_SIZE_LIMIT) return ClipboardResult::TooLarge;
            copy = arena_allocate(arena, size, 1);
            if (copy == nullptr) return ClipboardResult::TooLarge;
        }
    }
    *text = {copy, size};
    return ClipboardResult::Ok;
}

static bool path_copy_from_url(NSURL *url, Arena *arena, String *path) {
    const char *url_path = url.path.UTF8String;
    if (url_path == nullptr || url_path[0] != '/') return false;
    String copy = string_copy(string_from_c_string(url_path), arena);
    if (copy.data == nullptr) return false;
    *path = copy;
    return true;
}

static NSString *string_from_text(String text) {
    return [[NSString alloc] initWithBytes:text.data length:text.size encoding:NSUTF8StringEncoding];
}

static bool panel_choose_open_path(Arena *arena, String *path) {
    NSOpenPanel *panel = [NSOpenPanel openPanel];
    panel.canChooseFiles = YES;
    panel.canChooseDirectories = YES;
    panel.allowsMultipleSelection = NO;
    if ([panel runModal] != NSModalResponseOK) return false;
    return path_copy_from_url(panel.URL, arena, path);
}

static bool panel_choose_save_path(String suggested_directory, String suggested_name, Arena *arena, String *path) {
    NSSavePanel *panel = [NSSavePanel savePanel];
    NSString *directory = string_from_text(suggested_directory);
    NSString *name = string_from_text(suggested_name);
    if (directory.length > 0) panel.directoryURL = [NSURL fileURLWithPath:directory isDirectory:YES];
    if (name.length > 0) panel.nameFieldStringValue = name;
    if ([panel runModal] != NSModalResponseOK) return false;
    return path_copy_from_url(panel.URL, arena, path);
}

static void first_thread_request_execute(const FirstThreadRequest *request) {
    switch (request->kind) {
    case FirstThreadRequestKind::None: break;
    case FirstThreadRequestKind::ApplyWindowChanges: platform_window_apply_changes(); break;
    case FirstThreadRequestKind::StopSystemLoop: {
        [NSApp stop:nil];
        // The loop looks at the stop flag only after it handled an event.
        NSEvent *event = [NSEvent otherEventWithType:NSEventTypeApplicationDefined
                                            location:NSZeroPoint
                                       modifierFlags:0
                                           timestamp:0
                                        windowNumber:0
                                             context:nil
                                             subtype:0
                                               data1:0
                                               data2:0];
        [NSApp postEvent:event atStart:YES];
        break;
    }
    case FirstThreadRequestKind::AnswerQuitRequest: quit_request_answer(request->flag); break;
    case FirstThreadRequestKind::WriteClipboard: *request->clipboard_result = clipboard_write_system(request->text); break;
    case FirstThreadRequestKind::ReadClipboard:
        *request->clipboard_result = clipboard_read_system(request->arena, request->result_text);
        break;
    case FirstThreadRequestKind::ChooseOpenPath:
        *request->result_flag = panel_choose_open_path(request->arena, request->result_text);
        break;
    case FirstThreadRequestKind::ChooseSavePath:
        *request->result_flag =
            panel_choose_save_path(request->text, request->second_text, request->arena, request->result_text);
        break;
    case FirstThreadRequestKind::EndTextComposition: platform_window_end_text_composition(); break;
    case FirstThreadRequestKind::SendTestInput: platform_window_send_test_input(request->test_input); break;
    case FirstThreadRequestKind::ReadTestWindow: platform_window_read_test_window(request->test_window); break;
    case FirstThreadRequestKind::UsePrivateClipboard:
        if (is_clipboard_private) [clipboard_pasteboard releaseGlobally];
        clipboard_pasteboard = [NSPasteboard pasteboardWithUniqueName];
        clipboard_change_count = -1;
        is_clipboard_private = true;
        [clipboard_pasteboard clearContents];
        if (request->text.size > 0)
            [clipboard_pasteboard setString:string_from_text(request->text) forType:NSPasteboardTypeString];
        break;
    }
}

// The perform function of the run loop source: executes the requests queued by the main loop thread.
static void first_thread_requests_run(void *) {
    PlatformShared *shared = &platform_shared;
    for (;;) {
        pthread_mutex_lock(&shared->mutex);
        if (shared->request_count == 0) {
            pthread_mutex_unlock(&shared->mutex);
            return;
        }
        FirstThreadRequest request = shared->requests[0];
        shared->request_count -= 1;
        memmove(shared->requests, shared->requests + 1, shared->request_count * sizeof(FirstThreadRequest));
        pthread_cond_broadcast(&shared->condition);
        pthread_mutex_unlock(&shared->mutex);
        @autoreleasepool {
            first_thread_request_execute(&request);
        }
        if (request.is_finished == nullptr) continue;
        pthread_mutex_lock(&shared->mutex);
        *request.is_finished = true;
        pthread_cond_broadcast(&shared->condition);
        pthread_mutex_unlock(&shared->mutex);
    }
}

void platform_first_thread_request(const FirstThreadRequest *request, bool should_wait) {
    PlatformShared *shared = &platform_shared;
    bool is_finished = false;
    pthread_mutex_lock(&shared->mutex);
    while (shared->is_first_thread_available && shared->request_count == PLATFORM_FIRST_THREAD_REQUEST_LIMIT) {
        platform_condition_wait(UINT64_MAX);
    }
    if (!shared->is_first_thread_available) {
        pthread_mutex_unlock(&shared->mutex);
        return;
    }
    FirstThreadRequest *queued = &shared->requests[shared->request_count];
    *queued = *request;
    queued->is_finished = should_wait ? &is_finished : nullptr;
    shared->request_count += 1;
    pthread_mutex_unlock(&shared->mutex);
    CFRunLoopSourceSignal(request_source);
    CFRunLoopWakeUp(CFRunLoopGetMain());
    if (!should_wait) return;
    pthread_mutex_lock(&shared->mutex);
    while (!is_finished) platform_condition_wait(UINT64_MAX);
    pthread_mutex_unlock(&shared->mutex);
}

void platform_window_request_changes() {
    PlatformShared *shared = &platform_shared;
    pthread_mutex_lock(&shared->mutex);
    bool is_needed = shared->is_created && !shared->is_headless && !shared->is_apply_requested;
    if (is_needed) shared->is_apply_requested = true;
    pthread_mutex_unlock(&shared->mutex);
    if (!is_needed) return;
    FirstThreadRequest request = {};
    request.kind = FirstThreadRequestKind::ApplyWindowChanges;
    platform_first_thread_request(&request, false);
}

@implementation PlatformApplicationDelegate

- (void)installQuitEventHandler {
    [[NSAppleEventManager sharedAppleEventManager] setEventHandler:self
                                                       andSelector:@selector(handleQuitEvent:withReplyEvent:)
                                                     forEventClass:kCoreEventClass
                                                        andEventID:kAEQuitApplication];
}

- (void)applicationWillFinishLaunching:(NSNotification *)notification {
    [self installQuitEventHandler];
}

- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    PlatformShared *shared = &platform_shared;
    // Once more, in case AppKit installed its own handler while it finished launching.
    [self installQuitEventHandler];
    has_application_launched = true;
    pthread_mutex_lock(&shared->mutex);
    shared->is_launched = true;
    pthread_cond_broadcast(&shared->condition);
    pthread_mutex_unlock(&shared->mutex);
}

- (void)application:(NSApplication *)application openURLs:(NSArray<NSURL *> *)urls {
    for (NSURL *url in urls) {
        const char *path = url.isFileURL ? url.path.UTF8String : nullptr;
        if (path == nullptr || path[0] != '/') continue;
        PlatformEvent event = {};
        event.kind = PlatformEventKind::PathOpen;
        platform_queue_push(&event, string_from_c_string(path));
    }
}

// The answer travels in the reply to the Apple event, not through -terminate:, which would end the
// process from inside AppKit while the main loop thread is still leaving its loop.
- (void)handleQuitEvent:(NSAppleEventDescriptor *)event withReplyEvent:(NSAppleEventDescriptor *)reply {
    if (quit_event_count == QUIT_EVENT_LIMIT) {
        [reply setParamDescriptor:[NSAppleEventDescriptor descriptorWithInt32:userCanceledErr] forKeyword:keyErrorNumber];
        return;
    }
    quit_replies[quit_event_count] = reply;
    quit_suspensions[quit_event_count] = [[NSAppleEventManager sharedAppleEventManager] suspendCurrentAppleEvent];
    quit_event_count += 1;
    platform_quit_request_begin();
}

- (void)requestQuit:(id)sender {
    platform_quit_request_begin();
}

- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)sender {
    platform_quit_request_begin();
    return NSTerminateCancel;
}

- (BOOL)applicationSupportsSecureRestorableState:(NSApplication *)application {
    return YES;
}

@end

static NSMenu *menu_add_submenu(NSMenu *menu_bar, NSString *title) {
    NSMenuItem *item = [menu_bar addItemWithTitle:title action:nil keyEquivalent:@""];
    NSMenu *menu = [[NSMenu alloc] initWithTitle:title];
    item.submenu = menu;
    return menu;
}

static NSMenuItem *menu_add_item(NSMenu *menu, NSString *title, SEL action, NSString *key_equivalent,
                                 NSEventModifierFlags modifiers) {
    NSMenuItem *item = [menu addItemWithTitle:title action:action keyEquivalent:key_equivalent];
    item.keyEquivalentModifierMask = modifiers;
    return item;
}

// The menu bar with its menus in the order application, Edit, Window, Help.
static NSMenu *menu_bar_make() {
    NSMenu *menu_bar = [[NSMenu alloc] initWithTitle:@""];
    NSMenu *application_menu = menu_add_submenu(menu_bar, @"cx");
    menu_add_item(application_menu, @"About cx", @selector(orderFrontStandardAboutPanel:), @"", 0);
    [application_menu addItem:[NSMenuItem separatorItem]];
    menu_add_item(application_menu, @"Hide cx", @selector(hide:), @"h", NSEventModifierFlagCommand);
    menu_add_item(application_menu, @"Hide Others", @selector(hideOtherApplications:), @"h",
                  NSEventModifierFlagOption | NSEventModifierFlagCommand);
    menu_add_item(application_menu, @"Show All", @selector(unhideAllApplications:), @"", 0);
    [application_menu addItem:[NSMenuItem separatorItem]];
    menu_add_item(application_menu, @"Quit cx", @selector(requestQuit:), @"q", NSEventModifierFlagCommand).target =
        application_delegate;

    NSMenu *edit_menu = menu_add_submenu(menu_bar, @"Edit");
    menu_add_item(edit_menu, @"Undo", @selector(undo:), @"z", NSEventModifierFlagCommand);
    menu_add_item(edit_menu, @"Redo", @selector(redo:), @"z", NSEventModifierFlagShift | NSEventModifierFlagCommand);
    [edit_menu addItem:[NSMenuItem separatorItem]];
    menu_add_item(edit_menu, @"Cut", @selector(cut:), @"x", NSEventModifierFlagCommand);
    menu_add_item(edit_menu, @"Copy", @selector(copy:), @"c", NSEventModifierFlagCommand);
    menu_add_item(edit_menu, @"Paste", @selector(paste:), @"v", NSEventModifierFlagCommand);
    menu_add_item(edit_menu, @"Select All", @selector(selectAll:), @"a", NSEventModifierFlagCommand);

    NSMenu *window_menu = menu_add_submenu(menu_bar, @"Window");
    menu_add_item(window_menu, @"Minimize", @selector(performMiniaturize:), @"m", NSEventModifierFlagCommand);
    menu_add_item(window_menu, @"Zoom", @selector(performZoom:), @"", 0);
    menu_add_item(window_menu, @"Enter Full Screen", @selector(toggleFullScreen:), @"f",
                  NSEventModifierFlagControl | NSEventModifierFlagCommand);

    NSMenu *help_menu = menu_add_submenu(menu_bar, @"Help");
    unichar key_list_character = NSF1FunctionKey;
    menu_add_item(help_menu, @"Key List", @selector(showKeyList:),
                  [NSString stringWithCharacters:&key_list_character length:1], 0);
    return menu_bar;
}

static void menu_bar_create() {
    NSMenu *menu_bar = menu_bar_make();
    NSArray<NSMenuItem *> *menus = menu_bar.itemArray;
    NSApp.mainMenu = menu_bar;
    NSApp.windowsMenu = menus[menus.count - 2].submenu;
    NSApp.helpMenu = menus.lastObject.submenu;
}

uint32_t platform_test_menu_keys(PlatformTestMenuKey *menu_keys, uint32_t capacity) {
    uint32_t count = 0;
    @autoreleasepool {
        for (NSMenuItem *menu in menu_bar_make().itemArray) {
            for (NSMenuItem *item in menu.submenu.itemArray) {
                NSString *key_equivalent = item.keyEquivalent;
                if (key_equivalent.length == 0) continue;
                if (count < capacity) {
                    PlatformTestMenuKey *menu_key = &menu_keys[count];
                    *menu_key = {};
                    uint32_t character = [key_equivalent characterAtIndex:0];
                    NSEventModifierFlags flags = item.keyEquivalentModifierMask;
                    menu_key->key = key_equivalent.length == 1 ? platform_key_from_character(character) : Key::None;
                    if (key_equivalent.length == 1 && character >= NSF1FunctionKey && character <= NSF12FunctionKey)
                        menu_key->key = (Key)((uint32_t)Key::F1 + (character - NSF1FunctionKey));
                    // An uppercase letter as key equivalent asks for Shift.
                    if ((flags & NSEventModifierFlagShift) != 0 || (character >= 'A' && character <= 'Z'))
                        menu_key->modifiers |= MODIFIER_SHIFT;
                    if ((flags & NSEventModifierFlagControl) != 0) menu_key->modifiers |= MODIFIER_CONTROL;
                    if ((flags & NSEventModifierFlagOption) != 0) menu_key->modifiers |= MODIFIER_OPTION;
                    if ((flags & NSEventModifierFlagCommand) != 0) menu_key->modifiers |= MODIFIER_COMMAND;
                    SEL action = item.action;
                    bool is_key_press_action = action == @selector(undo:) || action == @selector(redo:) ||
                                               action == @selector(cut:) || action == @selector(copy:) ||
                                               action == @selector(paste:) || action == @selector(selectAll:) ||
                                               action == @selector(showKeyList:);
                    menu_key->effect = is_key_press_action
                                           ? PlatformTestMenuEffect::KeyPress
                                           : (action == @selector(requestQuit:) ? PlatformTestMenuEffect::QuitRequest
                                                                                : PlatformTestMenuEffect::System);
                    String title = string_from_c_string(item.title.UTF8String);
                    menu_key->title_size = (uint8_t)platform_text_cut_size(title, sizeof(menu_key->title));
                    memcpy(menu_key->title, title.data, menu_key->title_size);
                }
                count += 1;
            }
        }
    }
    return count;
}

static void shared_reset(bool is_headless) {
    PlatformShared *shared = &platform_shared;
    pthread_mutex_lock(&shared->mutex);
    shared->is_created = true;
    shared->is_headless = is_headless;
    shared->is_launched = is_headless || has_application_launched;
    shared->is_first_thread_available = !is_headless;
    shared->window_state = {};
    shared->drawable_width = 0;
    shared->drawable_height = 0;
    shared->is_window_visible = false;
    shared->request_count = 0;
    shared->title_size = 0;
    shared->is_title_changed = false;
    shared->pointer_shape = PointerShape::Arrow;
    shared->is_pointer_shape_changed = false;
    shared->is_dark = false;
    shared->has_appearance = false;
    shared->is_dark_changed = false;
    shared->is_text_input_rectangle_changed = false;
    shared->background = {};
    shared->is_background_changed = false;
    shared->should_show_window = false;
    shared->is_apply_requested = false;
    shared->text_input_rectangle = {};
    shared->drag_rectangle_count = 0;
    pthread_mutex_unlock(&shared->mutex);
}

// Raises the limit of open files of the process as platform_watch_directory describes.
static void file_descriptor_limit_raise() {
    struct rlimit limit;
    if (getrlimit(RLIMIT_NOFILE, &limit) != 0) return;
    rlim_t fallback_limit = minimum<rlim_t>(limit.rlim_max, OPEN_MAX);
    rlim_t raised_limit = fallback_limit;
    int process_limit = 0;
    size_t process_limit_size = sizeof(process_limit);
    if (sysctlbyname("kern.maxfilesperproc", &process_limit, &process_limit_size, nullptr, 0) == 0 && process_limit > 0) {
        raised_limit = minimum<rlim_t>(limit.rlim_max, (rlim_t)process_limit);
    }
    rlim_t current_limit = limit.rlim_cur;
    if (raised_limit > current_limit) {
        limit.rlim_cur = raised_limit;
        if (setrlimit(RLIMIT_NOFILE, &limit) == 0) return;
    }
    if (fallback_limit > current_limit) {
        limit.rlim_cur = fallback_limit;
        setrlimit(RLIMIT_NOFILE, &limit);
    }
}

bool platform_create(const PlatformOptions *options) {
    PlatformShared *shared = &platform_shared;
    if (shared->is_created) return false;
    file_descriptor_limit_raise();
    if (options->is_headless) {
        bool is_size_valid = options->headless_width >= 1 && options->headless_width <= PLATFORM_TEXTURE_SIZE_LIMIT &&
                             options->headless_height >= 1 && options->headless_height <= PLATFORM_TEXTURE_SIZE_LIMIT;
        bool is_scale_valid = options->headless_scale_factor > 0.0f && options->headless_scale_factor <= 16.0f;
        if (!is_size_valid || !is_scale_valid) return false;
        platform_queue_create();
        shared_reset(true);
        headless_clipboard = memory_reserve(PLATFORM_CLIPBOARD_SIZE_LIMIT);
        if (!platform_renderer_create(options, nullptr)) {
            platform_destroy();
            return false;
        }
        pthread_mutex_lock(&shared->mutex);
        shared->window_state.width = options->headless_width;
        shared->window_state.height = options->headless_height;
        shared->window_state.scale_factor = options->headless_scale_factor;
        shared->window_state.is_focused = true;
        pthread_mutex_unlock(&shared->mutex);
        PlatformEvent event = {};
        event.kind = PlatformEventKind::WindowResize;
        event.width = options->headless_width;
        event.height = options->headless_height;
        event.scale_factor = options->headless_scale_factor;
        platform_queue_push(&event, {});
        return true;
    }
    @autoreleasepool {
        [[NSUserDefaults standardUserDefaults] registerDefaults:@{
            @"NSTreatUnknownArgumentsAsOpen" : @"NO",
            @"ApplePressAndHoldEnabled" : @NO
        }];
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        application_delegate = [PlatformApplicationDelegate new];
        NSApp.delegate = application_delegate;
        if (has_application_launched) [application_delegate installQuitEventHandler];
        quit_signals_create();
        menu_bar_create();
        CFRunLoopSourceContext context = {};
        context.perform = first_thread_requests_run;
        request_source = CFRunLoopSourceCreate(nullptr, 0, &context);
        CFRunLoopAddSource(CFRunLoopGetMain(), request_source, kCFRunLoopCommonModes);
        clipboard_pasteboard = [NSPasteboard generalPasteboard];
        clipboard_change_count = -1;
        platform_queue_create();
        shared_reset(false);
        String title = options->window_title;
        title.size = platform_text_cut_size(title, PLATFORM_TITLE_SIZE_LIMIT);
        pthread_mutex_lock(&shared->mutex);
        if (title.size > 0) memcpy(shared->title, title.data, title.size);
        shared->title_size = title.size;
        pthread_mutex_unlock(&shared->mutex);
        void *metal_layer = platform_window_create(title);
        if (metal_layer == nullptr || !platform_renderer_create(options, metal_layer)) {
            platform_destroy();
            return false;
        }
    }
    return true;
}

void platform_destroy() {
    PlatformShared *shared = &platform_shared;
    if (!shared->is_created) return;
    platform_watches_destroy();
    platform_renderer_destroy();
    if (!shared->is_headless) {
        @autoreleasepool {
            quit_signals_destroy();
            quit_request_answer(true);
            platform_window_destroy();
            CFRunLoopRemoveSource(CFRunLoopGetMain(), request_source, kCFRunLoopCommonModes);
            CFRelease(request_source);
            request_source = nullptr;
            if (is_clipboard_private) [clipboard_pasteboard releaseGlobally];
            is_clipboard_private = false;
            clipboard_pasteboard = nil;
            // The handler is the delegate, which is let go here.
            [[NSAppleEventManager sharedAppleEventManager] removeEventHandlerForEventClass:kCoreEventClass
                                                                                andEventID:kAEQuitApplication];
            NSApp.delegate = nil;
            application_delegate = nil;
        }
    }
    memory_release(headless_clipboard, PLATFORM_CLIPBOARD_SIZE_LIMIT);
    headless_clipboard = nullptr;
    headless_clipboard_size = 0;
    has_headless_clipboard = false;
    pthread_mutex_lock(&shared->mutex);
    shared->is_created = false;
    shared->is_first_thread_available = false;
    pthread_mutex_unlock(&shared->mutex);
    platform_queue_destroy();
}

void platform_run_system_loop() {
    PlatformShared *shared = &platform_shared;
    if (!shared->is_created || shared->is_headless) return;
    @autoreleasepool {
        [NSApp run];
    }
    // Nothing executes requests any more: whoever waits for one is released.
    pthread_mutex_lock(&shared->mutex);
    shared->is_first_thread_available = false;
    for (uint32_t index = 0; index < shared->request_count; index += 1) {
        if (shared->requests[index].is_finished != nullptr) *shared->requests[index].is_finished = true;
    }
    shared->request_count = 0;
    pthread_cond_broadcast(&shared->condition);
    pthread_mutex_unlock(&shared->mutex);
}

void platform_stop_system_loop() {
    FirstThreadRequest request = {};
    request.kind = FirstThreadRequestKind::StopSystemLoop;
    platform_first_thread_request(&request, false);
}

WindowState platform_window_state() {
    PlatformShared *shared = &platform_shared;
    pthread_mutex_lock(&shared->mutex);
    WindowState state = shared->window_state;
    pthread_mutex_unlock(&shared->mutex);
    return state;
}

void platform_answer_quit_request(bool should_quit) {
    FirstThreadRequest request = {};
    request.kind = FirstThreadRequestKind::AnswerQuitRequest;
    request.flag = should_quit;
    platform_first_thread_request(&request, false);
}

ClipboardResult platform_write_clipboard_text(String text) {
    PlatformShared *shared = &platform_shared;
    if (!shared->is_created) return ClipboardResult::Failed;
    if (text.size > PLATFORM_CLIPBOARD_SIZE_LIMIT) return ClipboardResult::TooLarge;
    if (shared->is_headless) {
        if (text.size > 0) memcpy(headless_clipboard, text.data, text.size);
        headless_clipboard_size = text.size;
        has_headless_clipboard = true;
        return ClipboardResult::Ok;
    }
    ClipboardResult result = ClipboardResult::Failed;
    FirstThreadRequest request = {};
    request.kind = FirstThreadRequestKind::WriteClipboard;
    request.text = text;
    request.clipboard_result = &result;
    platform_first_thread_request(&request, true);
    return result;
}

ClipboardResult platform_read_clipboard_text(Arena *arena, String *text) {
    PlatformShared *shared = &platform_shared;
    *text = {};
    if (!shared->is_created) return ClipboardResult::Failed;
    if (shared->is_headless) {
        if (!has_headless_clipboard) return ClipboardResult::Empty;
        uint8_t *copy = arena_allocate(arena, headless_clipboard_size, 1);
        if (copy == nullptr) return ClipboardResult::TooLarge;
        if (headless_clipboard_size > 0) memcpy(copy, headless_clipboard, headless_clipboard_size);
        *text = {copy, headless_clipboard_size};
        return ClipboardResult::Ok;
    }
    ClipboardResult result = ClipboardResult::Failed;
    FirstThreadRequest request = {};
    request.kind = FirstThreadRequestKind::ReadClipboard;
    request.arena = arena;
    request.result_text = text;
    request.clipboard_result = &result;
    platform_first_thread_request(&request, true);
    return result;
}

void platform_test_use_private_clipboard(String other_text) {
    FirstThreadRequest request = {};
    request.kind = FirstThreadRequestKind::UsePrivateClipboard;
    request.text = other_text;
    platform_first_thread_request(&request, true);
}

bool platform_choose_open_path(Arena *arena, String *path) {
    bool is_chosen = false;
    FirstThreadRequest request = {};
    request.kind = FirstThreadRequestKind::ChooseOpenPath;
    request.arena = arena;
    request.result_text = path;
    request.result_flag = &is_chosen;
    platform_first_thread_request(&request, true);
    return is_chosen;
}

bool platform_choose_save_path(String suggested_directory, String suggested_name, Arena *arena, String *path) {
    bool is_chosen = false;
    FirstThreadRequest request = {};
    request.kind = FirstThreadRequestKind::ChooseSavePath;
    request.text = suggested_directory;
    request.second_text = suggested_name;
    request.arena = arena;
    request.result_text = path;
    request.result_flag = &is_chosen;
    platform_first_thread_request(&request, true);
    return is_chosen;
}

void platform_end_text_composition() {
    PlatformShared *shared = &platform_shared;
    if (shared->is_created && shared->is_headless) {
        pthread_mutex_lock(&shared->mutex);
        platform_queue_remove_kind(PlatformEventKind::TextComposition);
        pthread_mutex_unlock(&shared->mutex);
        return;
    }
    FirstThreadRequest request = {};
    request.kind = FirstThreadRequestKind::EndTextComposition;
    platform_first_thread_request(&request, true);
}

void platform_test_send_input(const PlatformTestInput *input) {
    FirstThreadRequest request = {};
    request.kind = FirstThreadRequestKind::SendTestInput;
    request.test_input = input;
    platform_first_thread_request(&request, true);
}

void platform_test_read_window(PlatformTestWindow *test_window) {
    *test_window = {};
    FirstThreadRequest request = {};
    request.kind = FirstThreadRequestKind::ReadTestWindow;
    request.test_window = test_window;
    platform_first_thread_request(&request, true);
}

void platform_set_pointer_shape(PointerShape shape) {
    PlatformShared *shared = &platform_shared;
    pthread_mutex_lock(&shared->mutex);
    bool is_changed = shared->pointer_shape != shape;
    shared->pointer_shape = shape;
    shared->is_pointer_shape_changed = shared->is_pointer_shape_changed || is_changed;
    pthread_mutex_unlock(&shared->mutex);
    if (is_changed) platform_window_request_changes();
}

void platform_set_text_input_rectangle(Rectangle rectangle) {
    PlatformShared *shared = &platform_shared;
    pthread_mutex_lock(&shared->mutex);
    bool is_changed = memcmp(&shared->text_input_rectangle, &rectangle, sizeof(Rectangle)) != 0;
    shared->text_input_rectangle = rectangle;
    shared->is_text_input_rectangle_changed = shared->is_text_input_rectangle_changed || is_changed;
    pthread_mutex_unlock(&shared->mutex);
    if (is_changed) platform_window_request_changes();
}

void platform_set_window_title(String title) {
    PlatformShared *shared = &platform_shared;
    title.size = platform_text_cut_size(title, PLATFORM_TITLE_SIZE_LIMIT);
    pthread_mutex_lock(&shared->mutex);
    bool is_changed = !string_equals(title, {shared->title, shared->title_size});
    if (is_changed) {
        if (title.size > 0) memcpy(shared->title, title.data, title.size);
        shared->title_size = title.size;
        shared->is_title_changed = true;
    }
    pthread_mutex_unlock(&shared->mutex);
    if (is_changed) platform_window_request_changes();
}

void platform_set_window_is_dark(bool is_dark) {
    PlatformShared *shared = &platform_shared;
    pthread_mutex_lock(&shared->mutex);
    bool is_changed = !shared->has_appearance || shared->is_dark != is_dark;
    shared->is_dark = is_dark;
    shared->has_appearance = true;
    shared->is_dark_changed = shared->is_dark_changed || is_changed;
    pthread_mutex_unlock(&shared->mutex);
    if (is_changed) platform_window_request_changes();
}

void platform_set_window_drag_rectangles(const Rectangle *rectangles, uint32_t rectangle_count) {
    PlatformShared *shared = &platform_shared;
    uint32_t used_count = minimum(rectangle_count, PLATFORM_DRAG_RECTANGLE_LIMIT);
    pthread_mutex_lock(&shared->mutex);
    if (used_count > 0) memcpy(shared->drag_rectangles, rectangles, used_count * sizeof(Rectangle));
    shared->drag_rectangle_count = used_count;
    pthread_mutex_unlock(&shared->mutex);
}
