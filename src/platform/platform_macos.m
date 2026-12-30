#import <Cocoa/Cocoa.h>
#import <CoreServices/CoreServices.h>
#import <ImageIO/ImageIO.h>
#import <QuartzCore/QuartzCore.h>
#import <QuickLookUI/QuickLookUI.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <objc/runtime.h>
#include "app_config.h"
#include "fs_watch_filter.h"
#include "net_safety.h"
#include "platform.h"
#include <limits.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int app_system_dark(void) {
    if (@available(macOS 10.14, *)) {
        @autoreleasepool {
            NSAppearance *appearance = NSApp ? [NSApp effectiveAppearance] : nil;
            if (appearance) {
                NSAppearanceName match = [appearance bestMatchFromAppearancesWithNames:@[
                    NSAppearanceNameAqua, NSAppearanceNameDarkAqua
                ]];
                return [match isEqualToString:NSAppearanceNameDarkAqua] ? 1 : 0;
            }
            NSString *style = [[NSUserDefaults standardUserDefaults] stringForKey:@"AppleInterfaceStyle"];
            return [style isEqualToString:@"Dark"] ? 1 : 0;
        }
    }
    return -1;
}

static bool macos_rect_visible_on_any_screen(NSRect frame) {
    /* Ensure the top titlebar band is reachable on at least one active display. */
    CGFloat bar_h = frame.size.height < 32.0 ? frame.size.height : 32.0;
    NSRect titlebar = NSMakeRect(frame.origin.x, NSMaxY(frame) - bar_h, frame.size.width, bar_h);
    for (NSScreen *screen in [NSScreen screens]) {
        NSRect visible = screen.visibleFrame;
        NSRect overlap = NSIntersectionRect(titlebar, visible);
        if (overlap.size.width >= 64.0 && overlap.size.height >= 16.0) return true;
    }
    return false;
}

bool app_window_is_normal(void *native_window, const char *backend) {
    if (!native_window || !backend || strcmp(backend, "cocoa") != 0) return true;
    @autoreleasepool {
        NSWindow *win = (__bridge NSWindow *)native_window;
        return !win.isMiniaturized;
    }
}

bool app_window_get_pos(void *native_window, const char *backend, int *x, int *y) {
    if (!native_window || !backend || !x || !y || strcmp(backend, "cocoa") != 0) return false;
    @autoreleasepool {
        NSWindow *win = (__bridge NSWindow *)native_window;
        if (win.isMiniaturized) return false;
        NSRect frame = win.frame;
        *x = (int)llround(frame.origin.x);
        *y = (int)llround(frame.origin.y);
        return true;
    }
}

bool app_window_get_bounds(void *native_window, const char *backend,
                           bool *fullscreen, bool *normal,
                           int *width, int *height,
                           bool *has_pos, int *x, int *y) {
    if (!native_window || !backend || strcmp(backend, "cocoa") != 0) return false;
    @autoreleasepool {
        NSWindow *win = (__bridge NSWindow *)native_window;
        bool fs = (win.styleMask & NSWindowStyleMaskFullScreen) != 0;
        bool norm = !win.isMiniaturized;
        NSRect frame = win.frame;
        NSRect content = [win contentRectForFrameRect:frame];
        if (fullscreen) *fullscreen = fs;
        if (normal) *normal = norm;
        if (width) *width = (int)llround(content.size.width);
        if (height) *height = (int)llround(content.size.height);
        if (has_pos) *has_pos = norm;
        if (x) *x = norm ? (int)llround(frame.origin.x) : 0;
        if (y) *y = norm ? (int)llround(frame.origin.y) : 0;
        return true;
    }
}

bool app_window_set_pos(void *native_window, const char *backend, int x, int y) {
    if (!native_window || !backend || strcmp(backend, "cocoa") != 0) return false;
    if (x < APP_WINDOW_POS_MIN || x > APP_WINDOW_POS_MAX ||
        y < APP_WINDOW_POS_MIN || y > APP_WINDOW_POS_MAX)
        return false;
    @autoreleasepool {
        NSWindow *win = (__bridge NSWindow *)native_window;
        NSRect frame = win.frame;
        frame.origin = NSMakePoint((CGFloat)x, (CGFloat)y);
        if (!macos_rect_visible_on_any_screen(frame)) return false;
        [win setFrameOrigin:frame.origin];
        return true;
    }
}

void app_window_center(void *native_window, const char *backend, int width, int height) {
    (void)width;
    (void)height;
    if (!native_window || !backend || strcmp(backend, "cocoa") != 0) return;
    @autoreleasepool {
        NSWindow *win = (__bridge NSWindow *)native_window;
        [win center];
    }
}

void app_window_apply_metadata(void *native_window, const char *backend) {
    (void)native_window;
    (void)backend;
}

static char kMacOSAppearanceContext;
static CGFloat g_integrated_titlebar_height = 0.0;

static void macos_layout_traffic_lights(NSWindow *win, CGFloat titlebar_height) {
    if (!win || titlebar_height <= 0.0) return;
    if ((win.styleMask & NSWindowStyleMaskFullScreen) != 0) return;

    NSButton *closeBtn = [win standardWindowButton:NSWindowCloseButton];
    NSButton *minBtn = [win standardWindowButton:NSWindowMiniaturizeButton];
    NSButton *zoomBtn = [win standardWindowButton:NSWindowZoomButton];
    if (!closeBtn || !minBtn || !zoomBtn) return;
    NSView *titlebarView = closeBtn.superview;
    if (!titlebarView) return;

    bool moved = false;
    NSView *container = titlebarView.superview;
    if (container && container.superview) {
        NSRect tfBounds = container.superview.bounds;
        NSRect cf = container.frame;
        if (fabs(cf.size.height - titlebar_height) > 0.5 ||
            fabs(NSMaxY(cf) - NSMaxY(tfBounds)) > 0.5) {
            cf.origin.y = NSMaxY(tfBounds) - titlebar_height;
            cf.size.height = titlebar_height;
            container.frame = cf;
            moved = true;
        }
        NSRect tvf = titlebarView.frame;
        if (fabs(tvf.size.height - titlebar_height) > 0.5 || fabs(tvf.origin.y) > 0.5) {
            tvf.origin.y = 0.0;
            tvf.size.height = titlebar_height;
            titlebarView.frame = tvf;
            moved = true;
        }
    }

    CGFloat viewH = titlebarView.bounds.size.height;
    NSButton *btns[3] = { closeBtn, minBtn, zoomBtn };
    CGFloat leftX = 14.0;
    CGFloat spacing = 20.0;
    for (int i = 0; i < 3; ++i) {
        NSRect bf = btns[i].frame;
        CGFloat btnH = bf.size.height;
        CGFloat topOffset = floor((titlebar_height - btnH) * 0.5);
        CGFloat targetX = leftX + (CGFloat)i * spacing;
        CGFloat targetY = titlebarView.isFlipped ? topOffset : (viewH - topOffset - btnH);
        if (fabs(bf.origin.x - targetX) > 0.5 || fabs(bf.origin.y - targetY) > 0.5) {
            bf.origin.x = targetX;
            bf.origin.y = targetY;
            btns[i].frame = bf;
            moved = true;
        }
    }
    if (moved) {
        [titlebarView updateTrackingAreas];
    }
}

static BOOL macos_content_view_cannot_move_window(id self, SEL _cmd) {
    (void)self;
    (void)_cmd;
    return NO;
}

@interface AppQuickLookController : NSObject <QLPreviewPanelDataSource, QLPreviewPanelDelegate>
@property(nonatomic, copy) NSArray<NSURL *> *items;
@property(nonatomic, assign) NSInteger startIndex;
@property(nonatomic, weak) NSWindow *sourceWindow;
@property(nonatomic, assign) NSRect sourceLocalRect;
@property(nonatomic, assign) BOOL controlling;
+ (instancetype)shared;
- (void)beginControl:(QLPreviewPanel *)panel;
- (void)endControl:(QLPreviewPanel *)panel;
@end

@implementation AppQuickLookController
+ (instancetype)shared {
    static AppQuickLookController *s_ctrl = nil;
    if (!s_ctrl) s_ctrl = [[AppQuickLookController alloc] init];
    return s_ctrl;
}

- (void)beginControl:(QLPreviewPanel *)panel {
    self.controlling = YES;
    panel.dataSource = self;
    panel.delegate = self;
}

- (void)endControl:(QLPreviewPanel *)panel {
    self.controlling = NO;
    if (panel.dataSource == self) panel.dataSource = nil;
    if (panel.delegate == self) panel.delegate = nil;
    if (self.sourceWindow && (!NSApp.keyWindow || NSApp.keyWindow == panel) && [NSApp isActive]) {
        [self.sourceWindow makeKeyAndOrderFront:nil];
    }
}

- (void)forwardKeyEventToSource:(NSEvent *)event {
    NSView *view = self.sourceWindow ? self.sourceWindow.contentView : nil;
    if (!view) return;
    [view keyDown:event];
    [view keyUp:event];
}

- (NSInteger)numberOfPreviewItemsInPreviewPanel:(QLPreviewPanel *)panel {
    (void)panel;
    return (NSInteger)self.items.count;
}

- (id<QLPreviewItem>)previewPanel:(QLPreviewPanel *)panel previewItemAtIndex:(NSInteger)index {
    (void)panel;
    if (index < 0 || index >= (NSInteger)self.items.count) return nil;
    return self.items[(NSUInteger)index];
}

- (BOOL)previewPanel:(QLPreviewPanel *)panel handleEvent:(NSEvent *)event {
    if (event.type == NSEventTypeKeyDown) {
        /* Mask only user modifiers: macOS sets NumericPad|Function on arrow keys. */
        NSEventModifierFlags mods = event.modifierFlags &
            (NSEventModifierFlagShift | NSEventModifierFlagControl |
             NSEventModifierFlagOption | NSEventModifierFlagCommand);
        unsigned short code = event.keyCode;
        if (mods == 0 && (code == 0x31 || code == 0x35)) {
            [panel orderOut:nil];
            if (self.sourceWindow && [NSApp isActive]) {
                [self.sourceWindow makeKeyAndOrderFront:nil];
            }
            return YES;
        }
        if ((code == 0x7D || code == 0x7E) &&
            (mods == 0 || mods == NSEventModifierFlagShift)) {
            [self forwardKeyEventToSource:event];
            return YES;
        }
        if ((code == 0x7B || code == 0x7C) && mods == 0 && self.items.count <= 1) {
            [self forwardKeyEventToSource:event];
            return YES;
        }
    }
    return NO;
}

- (NSRect)previewPanel:(QLPreviewPanel *)panel sourceFrameOnScreenForPreviewItem:(id<QLPreviewItem>)item {
    (void)panel;
    (void)item;
    NSWindow *win = self.sourceWindow;
    if (!win || !win.contentView || self.sourceLocalRect.size.width <= 0.0 ||
        self.sourceLocalRect.size.height <= 0.0) {
        return NSZeroRect;
    }
    NSRect winRect = [win.contentView convertRect:self.sourceLocalRect toView:nil];
    return [win convertRectToScreen:winRect];
}
@end

static BOOL macos_ql_accepts_control(id self, SEL _cmd, QLPreviewPanel *panel) {
    (void)self; (void)_cmd; (void)panel;
    return [AppQuickLookController shared].items.count > 0;
}

static void macos_ql_begin_control(id self, SEL _cmd, QLPreviewPanel *panel) {
    (void)self; (void)_cmd;
    [[AppQuickLookController shared] beginControl:panel];
}

static void macos_ql_end_control(id self, SEL _cmd, QLPreviewPanel *panel) {
    (void)self; (void)_cmd;
    [[AppQuickLookController shared] endControl:panel];
}

static void macos_ensure_ql_responder(NSWindow *win) {
    if (!win || !win.contentView) return;
    Class viewClass = [win.contentView class];
    if (!viewClass || viewClass == [NSView class]) return;
    class_addMethod(viewClass, @selector(acceptsPreviewPanelControl:),
                    (IMP)macos_ql_accepts_control, "c@:@");
    class_addMethod(viewClass, @selector(beginPreviewPanelControl:),
                    (IMP)macos_ql_begin_control, "v@:@");
    class_addMethod(viewClass, @selector(endPreviewPanelControl:),
                    (IMP)macos_ql_end_control, "v@:@");
}

static NSArray<NSURL *> *macos_ql_urls_from_paths(const char *const *paths, int count,
                                                  int start_index, NSInteger *out_start) {
    if (out_start) *out_start = 0;
    if (!paths || count <= 0) return @[];
    NSMutableArray<NSURL *> *urls = [NSMutableArray arrayWithCapacity:(NSUInteger)count];
    NSFileManager *fm = [NSFileManager defaultManager];
    NSInteger mapped_start = 0;
    for (int i = 0; i < count; ++i) {
        if (!paths[i] || !paths[i][0]) continue;
        NSString *nsPath = [NSString stringWithUTF8String:paths[i]];
        if (!nsPath.length) continue;
        if (![fm fileExistsAtPath:nsPath] && ![fm attributesOfItemAtPath:nsPath error:nil]) {
            continue;
        }
        NSURL *url = [NSURL fileURLWithPath:nsPath];
        if (!url) continue;
        if (i == start_index) mapped_start = (NSInteger)urls.count;
        [urls addObject:url];
    }
    if (out_start) *out_start = mapped_start;
    return urls;
}

static NSRect macos_ql_local_rect(NSWindow *win, float src_x, float src_y, float src_w, float src_h) {
    if (!win || src_w <= 0.0f || src_h <= 0.0f) return NSZeroRect;
    float backing = (float)win.backingScaleFactor;
    if (backing <= 0.0f) backing = 1.0f;
    float scale = backing;
    const char *env = getenv("CUI_SCALE");
    if (env) {
        float e = (float)atof(env);
        if (e > 0.25f && e < 8.0f) scale = e;
    }
    float k = scale / backing;
    return NSMakeRect((CGFloat)(src_x * k), (CGFloat)(src_y * k),
                      (CGFloat)(src_w * k), (CGFloat)(src_h * k));
}

@interface AppCloseDelegateProxy : NSObject <NSWindowDelegate, NSApplicationDelegate>
@property(nonatomic, weak) id target;
@property(nonatomic, assign) bool (*onCloseRequest)(void *user);
@property(nonatomic, assign) void *user;
@end

@implementation AppCloseDelegateProxy
- (BOOL)windowShouldClose:(NSWindow *)sender {
    if (self.onCloseRequest && !self.onCloseRequest(self.user)) {
        return NO;
    }
    if ([self.target respondsToSelector:@selector(windowShouldClose:)]) {
        return [(id<NSWindowDelegate>)self.target windowShouldClose:sender];
    }
    return YES;
}

- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)sender {
    if (self.onCloseRequest && !self.onCloseRequest(self.user)) {
        return NSTerminateCancel;
    }
    if ([self.target respondsToSelector:@selector(applicationShouldTerminate:)]) {
        return [(id<NSApplicationDelegate>)self.target applicationShouldTerminate:sender];
    }
    return NSTerminateNow;
}

- (BOOL)acceptsPreviewPanelControl:(QLPreviewPanel *)panel {
    (void)panel;
    return [AppQuickLookController shared].items.count > 0;
}

- (void)beginPreviewPanelControl:(QLPreviewPanel *)panel {
    [[AppQuickLookController shared] beginControl:panel];
}

- (void)endPreviewPanelControl:(QLPreviewPanel *)panel {
    [[AppQuickLookController shared] endControl:panel];
}

- (BOOL)respondsToSelector:(SEL)aSelector {
    if (aSelector == @selector(windowShouldClose:) ||
        aSelector == @selector(applicationShouldTerminate:) ||
        aSelector == @selector(acceptsPreviewPanelControl:) ||
        aSelector == @selector(beginPreviewPanelControl:) ||
        aSelector == @selector(endPreviewPanelControl:)) {
        return YES;
    }
    return [super respondsToSelector:aSelector] || [self.target respondsToSelector:aSelector];
}

- (id)forwardingTargetForSelector:(SEL)aSelector {
    if ([self.target respondsToSelector:aSelector]) {
        return self.target;
    }
    return [super forwardingTargetForSelector:aSelector];
}
@end

@interface AppWindowObserver : NSObject
@property(nonatomic, assign) app_window_hooks hooks;
@property(nonatomic, assign) bool observingAppearance;
@property(nonatomic, weak) NSWindow *observedWindow;
@property(nonatomic, weak) id origWinDelegate;
@property(nonatomic, weak) id origAppDelegate;
@property(nonatomic, strong) AppCloseDelegateProxy *winProxy;
@property(nonatomic, strong) AppCloseDelegateProxy *appProxy;
@property(nonatomic, assign) bool installedAppProxy;
- (void)detach;
- (void)windowDidMove:(NSNotification *)note;
- (void)windowDidResize:(NSNotification *)note;
- (void)windowDidExitFullScreen:(NSNotification *)note;
- (void)windowDidUpdate:(NSNotification *)note;
- (void)windowDidBecomeKey:(NSNotification *)note;
- (void)windowWillClose:(NSNotification *)note;
@end

@implementation AppWindowObserver
- (void)detach {
    NSWindow *win = self.observedWindow;
    if (win && self.winProxy && win.delegate == (id)self.winProxy) {
        win.delegate = self.origWinDelegate;
    }
    if (self.installedAppProxy && NSApp && self.appProxy && NSApp.delegate == (id)self.appProxy) {
        NSApp.delegate = self.origAppDelegate;
    }
    self.winProxy.onCloseRequest = NULL;
    self.winProxy.user = NULL;
    self.winProxy.target = nil;
    self.winProxy = nil;
    self.appProxy.onCloseRequest = NULL;
    self.appProxy.user = NULL;
    self.appProxy.target = nil;
    self.appProxy = nil;
    self.observedWindow = nil;
    self.origWinDelegate = nil;
    self.origAppDelegate = nil;
    self.installedAppProxy = false;

    [[NSNotificationCenter defaultCenter] removeObserver:self];
    if (self.observingAppearance && NSApp) {
        [NSApp removeObserver:self
                   forKeyPath:@"effectiveAppearance"
                      context:&kMacOSAppearanceContext];
        self.observingAppearance = false;
    }
    memset(&_hooks, 0, sizeof _hooks);
}

- (void)windowDidMove:(NSNotification *)note {
    (void)note;
    if (_hooks.on_moved) {
        _hooks.on_moved(_hooks.user);
    }
}

- (void)windowDidResize:(NSNotification *)note {
    if (g_integrated_titlebar_height > 0.0 && [note.object isKindOfClass:[NSWindow class]]) {
        macos_layout_traffic_lights((NSWindow *)note.object, g_integrated_titlebar_height);
    }
}

- (void)windowDidExitFullScreen:(NSNotification *)note {
    if (g_integrated_titlebar_height > 0.0 && [note.object isKindOfClass:[NSWindow class]]) {
        NSWindow *win = (NSWindow *)note.object;
        macos_layout_traffic_lights(win, g_integrated_titlebar_height);
        dispatch_async(dispatch_get_main_queue(), ^{
            macos_layout_traffic_lights(win, g_integrated_titlebar_height);
        });
    }
}

- (void)windowDidUpdate:(NSNotification *)note {
    if (g_integrated_titlebar_height > 0.0 && [note.object isKindOfClass:[NSWindow class]]) {
        macos_layout_traffic_lights((NSWindow *)note.object, g_integrated_titlebar_height);
    }
}

- (void)windowDidBecomeKey:(NSNotification *)note {
    (void)note;
    if (_hooks.on_focused) {
        _hooks.on_focused(_hooks.user);
    }
}

- (void)windowWillClose:(NSNotification *)note {
    NSWindow *win = [note.object isKindOfClass:[NSWindow class]] ? (NSWindow *)note.object : nil;
    void (*on_closing)(void *) = _hooks.on_closing;
    void *user = _hooks.user;
    _hooks.on_closing = NULL;
    if (on_closing) {
        on_closing(user);
    }
    if (win) {
        [win orderOut:nil];
    }
}

- (void)observeValueForKeyPath:(NSString *)keyPath
                      ofObject:(id)object
                        change:(NSDictionary<NSKeyValueChangeKey, id> *)change
                       context:(void *)context {
    if (context != &kMacOSAppearanceContext) {
        [super observeValueForKeyPath:keyPath ofObject:object change:change context:context];
        return;
    }
    void (^notify)(void) = ^{
        if (self->_hooks.on_theme_changed) {
            self->_hooks.on_theme_changed(self->_hooks.user);
        }
        if (NSApp) {
            NSEvent *ev = [NSEvent otherEventWithType:NSEventTypeApplicationDefined
                                             location:NSZeroPoint
                                        modifierFlags:0
                                            timestamp:0
                                         windowNumber:0
                                              context:nil
                                              subtype:0
                                                data1:0
                                                data2:0];
            if (ev) [NSApp postEvent:ev atStart:NO];
        }
    };
    if ([NSThread isMainThread]) notify();
    else dispatch_async(dispatch_get_main_queue(), notify);
}

- (void)dealloc {
    [self detach];
}
@end

static AppWindowObserver *g_window_observer;

void app_window_set_hooks(void *native_window, const char *backend, const app_window_hooks *hooks) {
    @autoreleasepool {
        if (g_window_observer) {
            [g_window_observer detach];
            g_window_observer = nil;
        }
        if (!native_window || !backend || !hooks || strcmp(backend, "cocoa") != 0) return;

        NSWindow *win = (__bridge NSWindow *)native_window;
        AppWindowObserver *obs = [[AppWindowObserver alloc] init];
        obs.hooks = *hooks;
        obs.observedWindow = win;

        if (hooks->on_close_request) {
            AppCloseDelegateProxy *wp = [[AppCloseDelegateProxy alloc] init];
            wp.target = win.delegate;
            wp.onCloseRequest = hooks->on_close_request;
            wp.user = hooks->user;
            obs.origWinDelegate = win.delegate;
            obs.winProxy = wp;
            win.delegate = wp;

            if (NSApp) {
                AppCloseDelegateProxy *ap = [[AppCloseDelegateProxy alloc] init];
                ap.target = NSApp.delegate;
                ap.onCloseRequest = hooks->on_close_request;
                ap.user = hooks->user;
                obs.origAppDelegate = NSApp.delegate;
                obs.appProxy = ap;
                obs.installedAppProxy = true;
                NSApp.delegate = ap;
            }
        }

        NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
        [nc addObserver:obs selector:@selector(windowDidMove:)
                   name:NSWindowDidMoveNotification object:win];
        [nc addObserver:obs selector:@selector(windowDidResize:)
                   name:NSWindowDidResizeNotification object:win];
        [nc addObserver:obs selector:@selector(windowDidExitFullScreen:)
                   name:NSWindowDidExitFullScreenNotification object:win];
        [nc addObserver:obs selector:@selector(windowDidUpdate:)
                   name:NSWindowDidUpdateNotification object:win];
        [nc addObserver:obs selector:@selector(windowDidBecomeKey:)
                   name:NSWindowDidBecomeKeyNotification object:win];
        [nc addObserver:obs selector:@selector(windowWillClose:)
                   name:NSWindowWillCloseNotification object:win];
        if (@available(macOS 10.14, *)) {
            if (NSApp && hooks->on_theme_changed) {
                [NSApp addObserver:obs
                        forKeyPath:@"effectiveAppearance"
                           options:0
                           context:&kMacOSAppearanceContext];
                obs.observingAppearance = true;
            }
        }
        g_window_observer = obs;
    }
}

void app_platform_flush_window_close(void) {
    @autoreleasepool {
        [CATransaction flush];
        if (NSApp) {
            for (NSWindow *win in NSApp.windows) {
                [win orderOut:nil];
            }
            NSEvent *ev;
            int limit = 16;
            while (limit-- > 0 &&
                   (ev = [NSApp nextEventMatchingMask:NSEventMaskAny
                                            untilDate:[NSDate distantPast]
                                               inMode:NSDefaultRunLoopMode
                                              dequeue:YES]) != nil) {
                [NSApp sendEvent:ev];
            }
            [NSApp updateWindows];
            [CATransaction flush];
        }
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.0, false);
    }
}

static id<NSObject> g_keep_awake_activity = nil;

void app_platform_set_keep_awake(bool active, const char *reason) {
    @autoreleasepool {
        if (active) {
            if (g_keep_awake_activity) return;
            NSString *nsReason = (reason && reason[0])
                ? [NSString stringWithUTF8String:reason]
                : nil;
            if (!nsReason.length) nsReason = @"Agent running in " @APP_NAME;
            NSActivityOptions opts =
                NSActivityUserInitiated &
                ~(NSActivitySuddenTerminationDisabled |
                  NSActivityAutomaticTerminationDisabled);
            g_keep_awake_activity = [[NSProcessInfo processInfo]
                beginActivityWithOptions:opts
                                  reason:nsReason];
        } else {
            if (!g_keep_awake_activity) return;
            [[NSProcessInfo processInfo] endActivity:g_keep_awake_activity];
            g_keep_awake_activity = nil;
        }
    }
}

bool app_platform_is_keep_awake_active(void) {
    return g_keep_awake_activity != nil;
}

void app_platform_shutdown(void) {
    app_platform_set_keep_awake(false, NULL);
    @autoreleasepool {
        if ([QLPreviewPanel sharedPreviewPanelExists]) {
            QLPreviewPanel *panel = [QLPreviewPanel sharedPreviewPanel];
            AppQuickLookController *ctrl = [AppQuickLookController shared];
            if (ctrl.controlling) {
                [panel orderOut:nil];
                [ctrl endControl:panel];
            }
            ctrl.items = @[];
            ctrl.sourceWindow = nil;
        }
        if (g_window_observer) {
            [g_window_observer detach];
            g_window_observer = nil;
        }
    }
}

void app_window_set_dark(void *native_window, const char *backend, bool dark) {
    if (!native_window || !backend || strcmp(backend, "cocoa") != 0) return;
    if (@available(macOS 10.14, *)) {
        @autoreleasepool {
            NSWindow *win = (__bridge NSWindow *)native_window;
            NSAppearanceName desired = dark ? NSAppearanceNameDarkAqua : NSAppearanceNameAqua;
            if (![win.appearance.name isEqualToString:desired]) {
                win.appearance = [NSAppearance appearanceNamed:desired];
            }
            win.backgroundColor = dark ? [NSColor blackColor] : [NSColor whiteColor];
        }
    }
}

bool app_window_enable_integrated_titlebar(void *native_window, const char *backend, float height) {
    if (!native_window || !backend || strcmp(backend, "cocoa") != 0) return false;
    @autoreleasepool {
        NSWindow *win = (__bridge NSWindow *)native_window;
        if ((win.styleMask & NSWindowStyleMaskFullSizeContentView) == 0) {
            NSSize prevContentSize = win.contentView ? win.contentView.frame.size
                                                     : [win contentRectForFrameRect:win.frame].size;
            NSRect prevFrame = win.frame;
            win.styleMask |= NSWindowStyleMaskFullSizeContentView;
            NSRect nextFrame = [win frameRectForContentRect:NSMakeRect(0, 0,
                                                                       prevContentSize.width,
                                                                       prevContentSize.height)];
            nextFrame.origin.x = prevFrame.origin.x;
            nextFrame.origin.y = NSMaxY(prevFrame) - nextFrame.size.height;
            [win setFrame:nextFrame display:NO];
        }
        win.titlebarAppearsTransparent = YES;
        win.titleVisibility = NSWindowTitleHidden;
        win.movableByWindowBackground = NO;

        /* Ensure CUIView receives clicks inside the transparent titlebar band
         * instead of AppKit swallowing mouseDown to drag the window. */
        if (win.contentView) {
            Class viewClass = [win.contentView class];
            if (viewClass && viewClass != [NSView class]) {
                class_replaceMethod(viewClass,
                                    @selector(mouseDownCanMoveWindow),
                                    (IMP)macos_content_view_cannot_move_window,
                                    "c@:");
            }
        }

        g_integrated_titlebar_height = height > 28.0f ? (CGFloat)height : 40.0;
        macos_layout_traffic_lights(win, g_integrated_titlebar_height);
        dispatch_async(dispatch_get_main_queue(), ^{
            macos_layout_traffic_lights(win, g_integrated_titlebar_height);
        });
        return true;
    }
}

float app_window_titlebar_left_inset(void *native_window, const char *backend) {
    if (!native_window || !backend || strcmp(backend, "cocoa") != 0) return 0.0f;
    @autoreleasepool {
        NSWindow *win = (__bridge NSWindow *)native_window;
        if ((win.styleMask & NSWindowStyleMaskFullScreen) != 0) return 0.0f;
        NSButton *zoomBtn = [win standardWindowButton:NSWindowZoomButton];
        if (zoomBtn && zoomBtn.superview && win.contentView) {
            NSRect r = [zoomBtn convertRect:zoomBtn.bounds toView:win.contentView];
            CGFloat rightEdge = NSMaxX(r);
            if (rightEdge > 40.0 && rightEdge < 120.0) {
                return (float)(rightEdge + 12.0);
            }
        }
        return 78.0f;
    }
}

void app_window_start_drag(void *native_window, const char *backend) {
    if (!native_window || !backend || strcmp(backend, "cocoa") != 0) return;
    @autoreleasepool {
        NSWindow *win = (__bridge NSWindow *)native_window;
        NSEvent *ev = NSApp.currentEvent;
        if (!ev) return;
        if (ev.type == NSEventTypeLeftMouseDown || ev.type == NSEventTypeLeftMouseDragged) {
            [win performWindowDragWithEvent:ev];
        }
    }
}

void app_window_titlebar_double_click(void *native_window, const char *backend) {
    if (!native_window || !backend || strcmp(backend, "cocoa") != 0) return;
    @autoreleasepool {
        NSWindow *win = (__bridge NSWindow *)native_window;
        NSString *action = [[NSUserDefaults standardUserDefaults] stringForKey:@"AppleActionOnDoubleClick"];
        if ([action isEqualToString:@"None"]) return;
        if ([action isEqualToString:@"Minimize"]) {
            [win performMiniaturize:nil];
        } else {
            [win performZoom:nil];
        }
    }
}

static void macos_set_err(char *err, size_t err_cap, const char *msg) {
    if (!err || err_cap == 0) return;
    snprintf(err, err_cap, "%s", msg ? msg : "Unknown error.");
}

static const char *macos_release_arch(void) {
#if defined(__aarch64__) || defined(__arm64__)
    return "arm64";
#elif defined(__x86_64__)
    return "x64";
#else
    return NULL;
#endif
}

bool app_os_info(char *out, size_t capacity) {
    if (!out || capacity == 0) return false;
    @autoreleasepool {
        NSOperatingSystemVersion v = NSProcessInfo.processInfo.operatingSystemVersion;
        const char *arch = macos_release_arch();
        int n = snprintf(out, capacity, "macOS %ld.%ld.%ld (%s)",
                         (long)v.majorVersion, (long)v.minorVersion, (long)v.patchVersion,
                         arch ? arch : "unknown");
        return n > 0 && (size_t)n < capacity;
    }
}

const char *app_reveal_in_file_manager_label(void) {
    return "Show in Finder";
}

const char *app_open_folder_label(void) {
    return "Open Folder in Finder";
}

bool app_window_is_focused(void *native_window, const char *backend) {
    if (!native_window || !backend || strcmp(backend, "cocoa") != 0) return true;
    @autoreleasepool {
        NSWindow *win = (__bridge NSWindow *)native_window;
        return NSApp && NSApp.isActive && win.isKeyWindow;
    }
}

void app_window_poll_hooks(void *native_window, const char *backend) {
    (void)native_window;
    (void)backend;
}

static int macos_read_pasteboard_file_paths(NSPasteboard *pb,
                                            char (*out_paths)[4096], int max_paths) {
    if (!pb || !out_paths || max_paths <= 0) return 0;
    int count = 0;
    NSDictionary *opts = @{ NSPasteboardURLReadingFileURLsOnlyKey: @YES };
    NSArray<NSURL *> *urls = [pb readObjectsForClasses:@[ [NSURL class] ] options:opts];
    for (NSURL *url in urls) {
        if (count >= max_paths) break;
        if (!url.isFileURL) continue;
        NSURL *resolved = url.filePathURL ?: url;
        const char *fs = resolved.fileSystemRepresentation;
        if (!fs || !fs[0] || access(fs, R_OK) != 0) continue;
        size_t len = strlen(fs);
        if (len >= 4096) continue;
        memcpy(out_paths[count], fs, len + 1);
        count++;
    }
    if (count == 0) {
        for (NSPasteboardItem *item in pb.pasteboardItems) {
            if (count >= max_paths) break;
            NSString *urlStr = [item stringForType:NSPasteboardTypeFileURL];
            if (!urlStr.length) continue;
            NSURL *url = [NSURL URLWithString:urlStr];
            if (!url || !url.isFileURL) continue;
            NSURL *resolved = url.filePathURL ?: url;
            const char *fs = resolved.fileSystemRepresentation;
            if (!fs || !fs[0] || access(fs, R_OK) != 0) continue;
            size_t len = strlen(fs);
            if (len >= 4096) continue;
            memcpy(out_paths[count], fs, len + 1);
            count++;
        }
    }
    return count;
}

int app_clipboard_get_file_paths(char (*out_paths)[4096], int max_paths) {
    if (!out_paths || max_paths <= 0) return 0;
    @autoreleasepool {
        return macos_read_pasteboard_file_paths([NSPasteboard generalPasteboard],
                                                out_paths, max_paths);
    }
}

bool macos_test_pasteboard_file_url_roundtrip(const char *file_path, char *out_path, size_t out_cap) {
    if (!file_path || !file_path[0] || !out_path || out_cap == 0) return false;
    out_path[0] = '\0';
    @autoreleasepool {
        NSPasteboard *pb = [NSPasteboard pasteboardWithUniqueName];
        if (!pb) return false;
        NSString *nsPath = [NSString stringWithUTF8String:file_path];
        NSURL *fileUrl = nsPath.length ? [NSURL fileURLWithPath:nsPath] : nil;
        NSURL *refUrl = fileUrl.fileReferenceURL ?: fileUrl;
        if (!refUrl) {
            [pb releaseGlobally];
            return false;
        }
        /* Emulate macOS Finder Cmd+C: file-reference URL + bare filename string. */
        NSPasteboardItem *item = [[NSPasteboardItem alloc] init];
        [item setString:refUrl.absoluteString forType:NSPasteboardTypeFileURL];
        [item setString:nsPath.lastPathComponent forType:NSPasteboardTypeString];
        [pb writeObjects:@[ item ]];

        char got[4][4096];
        int n = macos_read_pasteboard_file_paths(pb, got, 4);
        [pb releaseGlobally];
        if (n != 1) return false;
        snprintf(out_path, out_cap, "%s", got[0]);
        return true;
    }
}

bool app_clipboard_save_image(const char *dest_png_path) {
    if (!dest_png_path || !dest_png_path[0]) return false;
    @autoreleasepool {
        NSPasteboard *pb = [NSPasteboard generalPasteboard];
        if (!pb) return false;

        NSData *pngData = [pb dataForType:NSPasteboardTypePNG];
        if (!pngData) {
            /* Avoid grabbing Finder file icons when the user copied a non-image file URL. */
            NSData *fileUrlData = [pb dataForType:NSPasteboardTypeFileURL];
            if (!fileUrlData) {
                NSData *tiffData = [pb dataForType:NSPasteboardTypeTIFF];
                if (tiffData) {
                    NSBitmapImageRep *rep = [NSBitmapImageRep imageRepWithData:tiffData];
                    if (rep) {
                        pngData = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
                    }
                }
                if (!pngData) {
                    /* Handle JPEG, WebP, HEIC, or PDF image representations copied from browsers/apps. */
                    NSImage *img = [[NSImage alloc] initWithPasteboard:pb];
                    if (img) {
                        NSData *convertedTiff = [img TIFFRepresentation];
                        if (convertedTiff) {
                            NSBitmapImageRep *rep = [NSBitmapImageRep imageRepWithData:convertedTiff];
                            if (rep) {
                                pngData = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
                            }
                        }
                    }
                }
            }
        }
        if (!pngData || pngData.length < 16) return false;
        NSString *dst = [NSString stringWithUTF8String:dest_png_path];
        if (!dst.length) return false;
        return [pngData writeToFile:dst atomically:YES] == YES;
    }
}

void app_notify_os(const char *title, const char *body, bool play_sound) {
    @autoreleasepool {
        if (play_sound) {
            dispatch_async(dispatch_get_main_queue(), ^{
                NSSound *snd = [NSSound soundNamed:@"Glass"];
                if (snd) [snd play];
                else NSBeep();
            });
        }
        if ((!title || !title[0]) && (!body || !body[0])) return;
        NSString *nsTitle = (title && title[0]) ? [NSString stringWithUTF8String:title] : @APP_NAME;
        NSString *nsBody = (body && body[0]) ? [NSString stringWithUTF8String:body] : @"";
        if (!nsTitle) nsTitle = @APP_NAME;
        if (!nsBody) nsBody = @"";
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            @autoreleasepool {
                NSTask *task = [[NSTask alloc] init];
                task.executableURL = [NSURL fileURLWithPath:@"/usr/bin/osascript"];
                task.arguments = @[
                    @"-e", @"on run argv",
                    @"-e", @"display notification (item 2 of argv) with title (item 1 of argv)",
                    @"-e", @"end run",
                    @"--", nsTitle, nsBody,
                ];
                NSFileHandle *devnull = [NSFileHandle fileHandleWithNullDevice];
                task.standardOutput = devnull;
                task.standardError = devnull;
                (void)[task launchAndReturnError:nil];
            }
        });
    }
}

bool app_reveal_in_file_manager(const char *path) {
    if (!path || !path[0]) return false;
    @autoreleasepool {
        NSString *nsPath = [NSString stringWithUTF8String:path];
        if (!nsPath.length) return false;
        NSFileManager *fm = [NSFileManager defaultManager];
        if (![fm fileExistsAtPath:nsPath] && ![fm attributesOfItemAtPath:nsPath error:nil]) {
            return false;
        }
        NSURL *url = [NSURL fileURLWithPath:nsPath];
        if (!url) return false;
        [[NSWorkspace sharedWorkspace] activateFileViewerSelectingURLs:@[ url ]];
        return true;
    }
}

bool app_quick_preview_supported(void) {
    return true;
}

bool app_quick_preview_is_visible(void) {
    @autoreleasepool {
        return [QLPreviewPanel sharedPreviewPanelExists] &&
               [[QLPreviewPanel sharedPreviewPanel] isVisible];
    }
}

bool app_quick_preview_toggle(void *native_window, const char *backend,
                              const char *const *paths, int count, int start_index,
                              float src_x, float src_y, float src_w, float src_h) {
    if (!paths || count <= 0) return false;
    @autoreleasepool {
        NSInteger mapped_start = 0;
        NSArray<NSURL *> *urls = macos_ql_urls_from_paths(paths, count, start_index, &mapped_start);
        if (urls.count == 0) return false;

        NSWindow *win = (native_window && backend && strcmp(backend, "cocoa") == 0)
            ? (__bridge NSWindow *)native_window
            : (NSApp ? (NSApp.mainWindow ? NSApp.mainWindow : NSApp.keyWindow) : nil);
        macos_ensure_ql_responder(win);

        AppQuickLookController *ctrl = [AppQuickLookController shared];
        if ([QLPreviewPanel sharedPreviewPanelExists]) {
            QLPreviewPanel *existing = [QLPreviewPanel sharedPreviewPanel];
            if ([existing isVisible] && [ctrl.items isEqualToArray:urls]) {
                [existing orderOut:nil];
                if (win && !win.isKeyWindow && [NSApp isActive]) {
                    [win makeKeyAndOrderFront:nil];
                }
                return true;
            }
        }

        ctrl.items = urls;
        ctrl.startIndex = mapped_start;
        ctrl.sourceWindow = win;
        ctrl.sourceLocalRect = macos_ql_local_rect(win, src_x, src_y, src_w, src_h);

        /* Order front without stealing key focus so File Explorer arrows keep working. */
        QLPreviewPanel *panel = [QLPreviewPanel sharedPreviewPanel];
        if ([panel isVisible]) {
            if (!ctrl.controlling) [panel updateController];
            [panel reloadData];
            panel.currentPreviewItemIndex = mapped_start;
            [panel orderFront:nil];
        } else {
            [panel orderFront:nil];
            if (!ctrl.controlling) [panel updateController];
            if (ctrl.controlling) {
                [panel reloadData];
                panel.currentPreviewItemIndex = mapped_start;
            }
        }
        return true;
    }
}

void app_quick_preview_close(void *native_window, const char *backend) {
    @autoreleasepool {
        if (![QLPreviewPanel sharedPreviewPanelExists]) return;
        QLPreviewPanel *panel = [QLPreviewPanel sharedPreviewPanel];
        if ([panel isVisible]) {
            [panel orderOut:nil];
        }
        NSWindow *win = (native_window && backend && strcmp(backend, "cocoa") == 0)
            ? (__bridge NSWindow *)native_window
            : [AppQuickLookController shared].sourceWindow;
        if (win && !win.isKeyWindow && [NSApp isActive]) {
            [win makeKeyAndOrderFront:nil];
        }
    }
}

bool app_quick_preview_step(int delta) {
    @autoreleasepool {
        if (![QLPreviewPanel sharedPreviewPanelExists]) return false;
        QLPreviewPanel *panel = [QLPreviewPanel sharedPreviewPanel];
        AppQuickLookController *ctrl = [AppQuickLookController shared];
        if (![panel isVisible] || !ctrl.controlling || ctrl.items.count <= 1) return false;
        NSInteger count = (NSInteger)ctrl.items.count;
        NSInteger cur = panel.currentPreviewItemIndex;
        if (cur < 0 || cur >= count) cur = 0;
        NSInteger next = cur + delta;
        if (next < 0) next = 0;
        if (next >= count) next = count - 1;
        panel.currentPreviewItemIndex = next;
        return true;
    }
}

void app_quick_preview_update(void *native_window, const char *backend,
                              const char *const *paths, int count, int start_index,
                              float src_x, float src_y, float src_w, float src_h) {
    if (!paths || count <= 0) return;
    @autoreleasepool {
        if (![QLPreviewPanel sharedPreviewPanelExists]) return;
        QLPreviewPanel *panel = [QLPreviewPanel sharedPreviewPanel];
        if (![panel isVisible]) return;

        NSInteger mapped_start = 0;
        NSArray<NSURL *> *urls = macos_ql_urls_from_paths(paths, count, start_index, &mapped_start);
        if (urls.count == 0) return;

        NSWindow *win = (native_window && backend && strcmp(backend, "cocoa") == 0)
            ? (__bridge NSWindow *)native_window
            : (NSApp ? (NSApp.mainWindow ? NSApp.mainWindow : NSApp.keyWindow) : nil);
        macos_ensure_ql_responder(win);

        AppQuickLookController *ctrl = [AppQuickLookController shared];
        ctrl.items = urls;
        ctrl.startIndex = mapped_start;
        ctrl.sourceWindow = win;
        ctrl.sourceLocalRect = macos_ql_local_rect(win, src_x, src_y, src_w, src_h);

        if (!ctrl.controlling) [panel updateController];
        if (ctrl.controlling) {
            [panel reloadData];
            panel.currentPreviewItemIndex = mapped_start;
        }
    }
}

bool app_file_dialog(bool save, const char *title, const char *default_dir,
                     const char *default_name, const char *filter_name,
                     const char *filter, char *out, size_t cap) {
    (void)filter_name;
    if (!out || cap == 0) return false;
    out[0] = '\0';
    @autoreleasepool {
        NSSavePanel *panel = save ? [NSSavePanel savePanel] : [NSOpenPanel openPanel];
        if (!panel) return false;
        if (!save) {
            NSOpenPanel *openPanel = (NSOpenPanel *)panel;
            openPanel.canChooseFiles = YES;
            openPanel.canChooseDirectories = NO;
            openPanel.allowsMultipleSelection = NO;
        } else {
            panel.canCreateDirectories = YES;
        }
        if (title && title[0]) {
            NSString *t = [NSString stringWithUTF8String:title];
            if (t.length) {
                panel.title = t;
                panel.message = t;
            }
        }
        if (default_dir && default_dir[0]) {
            NSString *dir = [NSString stringWithUTF8String:default_dir];
            BOOL isDir = NO;
            if (dir.length &&
                [[NSFileManager defaultManager] fileExistsAtPath:dir isDirectory:&isDir] &&
                isDir) {
                panel.directoryURL = [NSURL fileURLWithPath:dir isDirectory:YES];
            }
        }
        if (save && default_name && default_name[0]) {
            NSString *name = [NSString stringWithUTF8String:default_name];
            if (name.length) panel.nameFieldStringValue = name;
        }
        if (filter && filter[0]) {
            NSMutableArray<UTType *> *types = [NSMutableArray array];
            const char *p = filter;
            while (*p) {
                const char *e = strchr(p, ';');
                size_t l = e ? (size_t)(e - p) : strlen(p);
                if (l > 0) {
                    NSString *ext = [[NSString alloc] initWithBytes:p length:l encoding:NSUTF8StringEncoding];
                    if (ext.length) {
                        UTType *ut = [UTType typeWithFilenameExtension:ext];
                        if (ut) [types addObject:ut];
                    }
                }
                p = e ? e + 1 : p + l;
            }
            if (types.count > 0) {
                panel.allowedContentTypes = types;
                panel.allowsOtherFileTypes = YES;
            }
        }
        if ([panel runModal] != NSModalResponseOK) return false;
        NSURL *url = save ? panel.URL : ((NSOpenPanel *)panel).URLs.firstObject;
        const char *fs = url ? url.path.UTF8String : NULL;
        if (!fs || !fs[0]) return false;
        size_t len = strlen(fs);
        if (len + 1 > cap) return false;
        memcpy(out, fs, len + 1);
        return true;
    }
}

@interface McodeUrlFetchDelegate : NSObject <NSURLSessionDownloadDelegate, NSURLSessionTaskDelegate>
@property (nonatomic, copy) NSString *destPath;
@property (nonatomic, assign) BOOL origHttps;
@property (nonatomic, assign) BOOL requirePublic;
@property (nonatomic, assign) uint64_t maxBytes;
@property (nonatomic, strong) dispatch_semaphore_t sem;
@property (nonatomic, copy) NSString *resolved;
@property (nonatomic, copy) NSString *errMsg;
@property (nonatomic, assign) BOOL movedFile;
@end

@implementation McodeUrlFetchDelegate

- (void)URLSession:(NSURLSession *)session
              task:(NSURLSessionTask *)task
willPerformHTTPRedirection:(NSHTTPURLResponse *)response
        newRequest:(NSURLRequest *)request
 completionHandler:(void (^)(NSURLRequest * _Nullable))completionHandler {
    (void)session;
    (void)response;
    NSURL *nextUrl = request.URL;
    NSString *nextScheme = nextUrl.scheme.lowercaseString;
    if (self.origHttps && ![nextScheme isEqualToString:@"https"]) {
        self.errMsg = @"Refused insecure redirect from HTTPS to HTTP.";
        completionHandler(nil);
        [task cancel];
        return;
    }
    if (![nextScheme isEqualToString:@"http"] && ![nextScheme isEqualToString:@"https"]) {
        self.errMsg = @"Refused redirect to unsupported URL scheme.";
        completionHandler(nil);
        [task cancel];
        return;
    }
    if (self.requirePublic) {
        const char *u8 = nextUrl.absoluteString.UTF8String;
        if (!u8 || !app_url_is_public_http(u8)) {
            self.errMsg = @"Refused redirect to a private or local network address.";
            completionHandler(nil);
            [task cancel];
            return;
        }
    }
    completionHandler(request);
}

- (void)URLSession:(NSURLSession *)session
      downloadTask:(NSURLSessionDownloadTask *)downloadTask
      didWriteData:(int64_t)bytesWritten
 totalBytesWritten:(int64_t)totalBytesWritten
totalBytesExpectedToWrite:(int64_t)totalBytesExpectedToWrite {
    (void)session;
    (void)bytesWritten;
    if (self.maxBytes > 0 &&
        ((totalBytesWritten > 0 && (uint64_t)totalBytesWritten > self.maxBytes) ||
         (totalBytesExpectedToWrite > 0 && (uint64_t)totalBytesExpectedToWrite > self.maxBytes))) {
        self.errMsg = @"Downloaded file exceeded maximum allowed size.";
        [downloadTask cancel];
    }
}

- (void)URLSession:(NSURLSession *)session
      downloadTask:(NSURLSessionDownloadTask *)downloadTask
didFinishDownloadingToURL:(NSURL *)location {
    (void)session;
    if (self.errMsg || !self.destPath) return;
    NSURLResponse *response = downloadTask.response;
    if (![response isKindOfClass:[NSHTTPURLResponse class]]) {
        self.errMsg = @"Unexpected download response.";
        return;
    }
    NSHTTPURLResponse *http = (NSHTTPURLResponse *)response;
    NSInteger code = http.statusCode;
    BOOL finalHttps = [http.URL.scheme.lowercaseString isEqualToString:@"https"];
    if (self.origHttps && !finalHttps) {
        self.errMsg = @"Refused insecure redirect from HTTPS to HTTP.";
        return;
    }
    if (code == 200 && location) {
        NSDictionary *attrs = [[NSFileManager defaultManager] attributesOfItemAtPath:location.path error:nil];
        unsigned long long sz = [attrs fileSize];
        if (self.maxBytes > 0 && sz > self.maxBytes) {
            self.errMsg = @"Downloaded file exceeded maximum allowed size.";
            return;
        }
        NSError *moveErr = nil;
        [[NSFileManager defaultManager] removeItemAtPath:self.destPath error:nil];
        if (![[NSFileManager defaultManager] moveItemAtURL:location
                                                     toURL:[NSURL fileURLWithPath:self.destPath]
                                                     error:&moveErr]) {
            self.errMsg = moveErr.localizedDescription ?: @"Could not save downloaded file.";
        } else {
            self.movedFile = YES;
        }
    } else if (code == 404) {
        self.errMsg = @"No macOS update archive was found for this release.";
    } else {
        self.errMsg = [NSString stringWithFormat:@"Download failed (HTTP %ld).", (long)code];
    }
}

- (void)URLSession:(NSURLSession *)session
              task:(NSURLSessionTask *)task
didCompleteWithError:(NSError *)error {
    (void)session;
    if (!self.errMsg) {
        if (error) {
            self.errMsg = error.localizedDescription ?: (self.destPath ? @"Download failed." : @"Network error.");
        } else if (!self.destPath) {
            NSURLResponse *response = task.response;
            if (![response isKindOfClass:[NSHTTPURLResponse class]]) {
                self.errMsg = @"Unexpected server response.";
            } else {
                NSHTTPURLResponse *http = (NSHTTPURLResponse *)response;
                NSInteger code = http.statusCode;
                BOOL finalHttps = [http.URL.scheme.lowercaseString isEqualToString:@"https"];
                if (self.origHttps && !finalHttps) {
                    self.errMsg = @"Refused insecure redirect from HTTPS to HTTP.";
                } else if (code < 200 || code >= 400) {
                    self.errMsg = [NSString stringWithFormat:@"Server returned HTTP %ld.", (long)code];
                } else {
                    self.resolved = http.URL.absoluteString;
                    if (!self.resolved.length) self.errMsg = @"Empty redirect response.";
                }
            }
        } else if (!self.movedFile) {
            self.errMsg = @"Download did not produce a file.";
        }
    }
    dispatch_semaphore_signal(self.sem);
}

@end

static bool macos_url_fetch(NSURL *url, NSString *destPath,
                            size_t maxBytes, bool requirePublic,
                            NSTimeInterval reqTimeout, NSTimeInterval resTimeout,
                            app_updater_abort_fn should_abort, void *abort_user,
                            NSString **outFinalUrl, char *err, size_t err_cap) {
    if (should_abort && should_abort(abort_user)) {
        macos_set_err(err, err_cap, destPath ? "Update cancelled." : "Update check cancelled.");
        return false;
    }
    if (requirePublic) {
        const char *u8 = url.absoluteString.UTF8String;
        if (!u8 || !app_url_is_public_http(u8)) {
            macos_set_err(err, err_cap, "Refused request to a private or local network address.");
            return false;
        }
    }
    NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    cfg.timeoutIntervalForRequest = reqTimeout;
    cfg.timeoutIntervalForResource = resTimeout;

    McodeUrlFetchDelegate *del = [[McodeUrlFetchDelegate alloc] init];
    del.destPath = destPath;
    del.origHttps = [url.scheme.lowercaseString isEqualToString:@"https"];
    del.requirePublic = requirePublic ? YES : NO;
    del.maxBytes = (uint64_t)maxBytes;
    del.sem = dispatch_semaphore_create(0);

    NSURLSession *session = [NSURLSession sessionWithConfiguration:cfg
                                                          delegate:del
                                                     delegateQueue:nil];

    NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url];
    if (!destPath) req.HTTPMethod = @"HEAD";
    req.cachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
    [req setValue:[NSString stringWithFormat:@"%s/%s", APP_NAME, APP_VERSION]
forHTTPHeaderField:@"User-Agent"];

    NSURLSessionTask *task = destPath
        ? (NSURLSessionTask *)[session downloadTaskWithRequest:req]
        : (NSURLSessionTask *)[session dataTaskWithRequest:req];
    [task resume];

    bool aborted = false;
    for (;;) {
        if (dispatch_semaphore_wait(del.sem, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_MSEC)) == 0) break;
        if (!aborted && should_abort && should_abort(abort_user)) {
            aborted = true;
            [task cancel];
            [session invalidateAndCancel];
        }
    }
    if (!aborted) [session finishTasksAndInvalidate];

    if (aborted || (should_abort && should_abort(abort_user))) {
        if (destPath) [[NSFileManager defaultManager] removeItemAtPath:destPath error:nil];
        macos_set_err(err, err_cap, destPath ? "Update cancelled." : "Update check cancelled.");
        return false;
    }
    if (del.errMsg) {
        if (destPath) [[NSFileManager defaultManager] removeItemAtPath:destPath error:nil];
        macos_set_err(err, err_cap, del.errMsg.UTF8String);
        return false;
    }
    if (outFinalUrl) *outFinalUrl = del.resolved;
    return true;
}

bool app_http_resolve_redirect(const char *url, char *final_url, size_t capacity,
                               app_updater_abort_fn should_abort, void *abort_user,
                               char *err, size_t err_cap) {
    if (!url || !final_url || capacity == 0) {
        macos_set_err(err, err_cap, "Invalid update check request.");
        return false;
    }
    final_url[0] = '\0';
    @autoreleasepool {
        NSString *urlStr = [NSString stringWithUTF8String:url];
        NSURL *nsUrl = urlStr ? [NSURL URLWithString:urlStr] : nil;
        if (!nsUrl) {
            macos_set_err(err, err_cap, "Invalid update URL.");
            return false;
        }
        NSString *resolved = nil;
        if (!macos_url_fetch(nsUrl, nil, 0, false, 15.0, 20.0, should_abort, abort_user, &resolved, err, err_cap)) {
            return false;
        }
        const char *utf8 = resolved.UTF8String;
        if (!utf8 || strlen(utf8) >= capacity) {
            macos_set_err(err, err_cap, "Resolved URL is too long.");
            return false;
        }
        snprintf(final_url, capacity, "%s", utf8);
        return true;
    }
}

bool app_http_download_file(const char *url, const char *dest_path, size_t max_bytes,
                            app_updater_abort_fn should_abort, void *abort_user) {
    if (!url || !url[0] || !dest_path || !dest_path[0]) return false;
    @autoreleasepool {
        NSString *urlStr = [NSString stringWithUTF8String:url];
        NSURL *nsUrl = urlStr ? [NSURL URLWithString:urlStr] : nil;
        NSString *scheme = nsUrl.scheme.lowercaseString;
        if (!nsUrl || (![scheme isEqualToString:@"http"] && ![scheme isEqualToString:@"https"])) {
            return false;
        }
        NSString *dst = [NSString stringWithUTF8String:dest_path];
        if (!dst.length) return false;
        [[NSFileManager defaultManager] removeItemAtPath:dst error:nil];
        if (!macos_url_fetch(nsUrl, dst, max_bytes, true, 12.0, 25.0, should_abort, abort_user, NULL, NULL, 0)) {
            [[NSFileManager defaultManager] removeItemAtPath:dst error:nil];
            return false;
        }
        NSDictionary *attrs = [[NSFileManager defaultManager] attributesOfItemAtPath:dst error:nil];
        unsigned long long sz = [attrs fileSize];
        if (sz == 0 || (max_bytes > 0 && sz > (unsigned long long)max_bytes)) {
            [[NSFileManager defaultManager] removeItemAtPath:dst error:nil];
            return false;
        }
        return true;
    }
}

@interface McodeApiFetchDelegate : NSObject <NSURLSessionDataDelegate, NSURLSessionTaskDelegate>
@property (nonatomic, copy) NSString *origHost;
@property (nonatomic, assign) uint64_t maxBytes;
@property (nonatomic, strong) NSMutableData *buf;
@property (nonatomic, assign) NSInteger statusCode;
@property (nonatomic, copy) NSString *errMsg;
@property (nonatomic, strong) dispatch_semaphore_t sem;
@end

@implementation McodeApiFetchDelegate

- (void)URLSession:(NSURLSession *)session
              task:(NSURLSessionTask *)task
willPerformHTTPRedirection:(NSHTTPURLResponse *)response
        newRequest:(NSURLRequest *)request
 completionHandler:(void (^)(NSURLRequest * _Nullable))completionHandler {
    (void)session;
    (void)response;
    NSURL *nextUrl = request.URL;
    NSString *nextScheme = nextUrl.scheme.lowercaseString;
    if (![nextScheme isEqualToString:@"https"]) {
        self.errMsg = @"Refused insecure redirect from HTTPS.";
        completionHandler(nil);
        [task cancel];
        return;
    }
    const char *u8 = nextUrl.absoluteString.UTF8String;
    if (!u8 || !app_url_is_public_http(u8)) {
        self.errMsg = @"Refused redirect to a private or local network address.";
        completionHandler(nil);
        [task cancel];
        return;
    }
    NSString *nextHost = nextUrl.host.lowercaseString;
    if (self.origHost && (!nextHost || ![nextHost isEqualToString:self.origHost])) {
        NSMutableURLRequest *mut = [request mutableCopy];
        [mut setValue:nil forHTTPHeaderField:@"Authorization"];
        completionHandler(mut);
        return;
    }
    completionHandler(request);
}

- (void)URLSession:(NSURLSession *)session
          dataTask:(NSURLSessionDataTask *)dataTask
didReceiveResponse:(NSURLResponse *)response
 completionHandler:(void (^)(NSURLSessionResponseDisposition))completionHandler {
    (void)session;
    if (![response isKindOfClass:[NSHTTPURLResponse class]]) {
        self.errMsg = @"Unexpected server response.";
        completionHandler(NSURLSessionResponseCancel);
        return;
    }
    NSHTTPURLResponse *http = (NSHTTPURLResponse *)response;
    if (![http.URL.scheme.lowercaseString isEqualToString:@"https"]) {
        self.errMsg = @"Refused insecure response.";
        completionHandler(NSURLSessionResponseCancel);
        return;
    }
    self.statusCode = http.statusCode;
    if (self.maxBytes > 0 && http.expectedContentLength > 0 &&
        (uint64_t)http.expectedContentLength > self.maxBytes) {
        self.errMsg = @"Response exceeded maximum allowed size.";
        completionHandler(NSURLSessionResponseCancel);
        return;
    }
    (void)dataTask;
    completionHandler(NSURLSessionResponseAllow);
}

- (void)URLSession:(NSURLSession *)session
          dataTask:(NSURLSessionDataTask *)dataTask
    didReceiveData:(NSData *)data {
    (void)session;
    if (self.errMsg || !data.length) return;
    if (self.maxBytes > 0 &&
        ((uint64_t)self.buf.length + (uint64_t)data.length) > self.maxBytes) {
        self.errMsg = @"Response exceeded maximum allowed size.";
        [dataTask cancel];
        return;
    }
    [self.buf appendData:data];
}

- (void)URLSession:(NSURLSession *)session
              task:(NSURLSessionTask *)task
didCompleteWithError:(NSError *)error {
    (void)session;
    (void)task;
    if (!self.errMsg && error) {
        self.errMsg = error.localizedDescription ?: @"Network error.";
    }
    dispatch_semaphore_signal(self.sem);
}

@end

bool app_http_https_request(const char *method,
                            const char *url,
                            const char *bearer_token,
                            const char *accept_header,
                            const char *content_type,
                            const char *req_body,
                            size_t req_body_len,
                            size_t max_response_bytes,
                            app_updater_abort_fn should_abort,
                            void *abort_user,
                            app_http_response *out) {
    if (!out) return false;
    memset(out, 0, sizeof *out);
    if (!method || (strcmp(method, "GET") != 0 && strcmp(method, "POST") != 0) ||
        !url || strncasecmp(url, "https://", 8) != 0) {
        macos_set_err(out->error, sizeof out->error, "Invalid HTTPS request.");
        return false;
    }
    if (!app_url_is_public_http(url)) {
        macos_set_err(out->error, sizeof out->error, "Refused request to a private or local network address.");
        return false;
    }
    if ((bearer_token && bearer_token[0] && !app_http_token_safe(bearer_token)) ||
        !app_http_header_value_safe(accept_header) ||
        !app_http_header_value_safe(content_type)) {
        macos_set_err(out->error, sizeof out->error, "Invalid HTTP header value.");
        return false;
    }
    if (should_abort && should_abort(abort_user)) {
        macos_set_err(out->error, sizeof out->error, "Request cancelled.");
        return false;
    }
    if (max_response_bytes == 0) max_response_bytes = 4 * 1024 * 1024;

    @autoreleasepool {
        NSString *urlStr = [NSString stringWithUTF8String:url];
        NSURL *nsUrl = urlStr ? [NSURL URLWithString:urlStr] : nil;
        if (!nsUrl || ![nsUrl.scheme.lowercaseString isEqualToString:@"https"]) {
            macos_set_err(out->error, sizeof out->error, "Invalid HTTPS URL.");
            return false;
        }

        NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        cfg.timeoutIntervalForRequest = 15.0;
        cfg.timeoutIntervalForResource = 30.0;

        McodeApiFetchDelegate *del = [[McodeApiFetchDelegate alloc] init];
        del.origHost = nsUrl.host.lowercaseString;
        del.maxBytes = (uint64_t)max_response_bytes;
        del.buf = [NSMutableData data];
        del.sem = dispatch_semaphore_create(0);

        NSURLSession *session = [NSURLSession sessionWithConfiguration:cfg
                                                              delegate:del
                                                         delegateQueue:nil];
        NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:nsUrl];
        req.HTTPMethod = [NSString stringWithUTF8String:method];
        req.cachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
        [req setValue:[NSString stringWithFormat:@"%s/%s", APP_NAME, APP_VERSION]
   forHTTPHeaderField:@"User-Agent"];
        if (accept_header && accept_header[0]) {
            [req setValue:[NSString stringWithUTF8String:accept_header]
       forHTTPHeaderField:@"Accept"];
        }
        if (content_type && content_type[0]) {
            [req setValue:[NSString stringWithUTF8String:content_type]
       forHTTPHeaderField:@"Content-Type"];
        }
        if (bearer_token && bearer_token[0]) {
            [req setValue:[NSString stringWithFormat:@"Bearer %s", bearer_token]
       forHTTPHeaderField:@"Authorization"];
        }
        if ([del.origHost isEqualToString:@"api.github.com"]) {
            [req setValue:@"2022-11-28" forHTTPHeaderField:@"X-GitHub-Api-Version"];
        }
        if (req_body && req_body_len > 0) {
            req.HTTPBody = [NSData dataWithBytes:req_body length:req_body_len];
        }

        NSURLSessionDataTask *task = [session dataTaskWithRequest:req];
        [task resume];

        bool aborted = false;
        for (;;) {
            if (dispatch_semaphore_wait(del.sem, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_MSEC)) == 0) break;
            if (!aborted && should_abort && should_abort(abort_user)) {
                aborted = true;
                [task cancel];
                [session invalidateAndCancel];
            }
        }
        if (!aborted) [session finishTasksAndInvalidate];

        if (aborted || (should_abort && should_abort(abort_user))) {
            macos_set_err(out->error, sizeof out->error, "Request cancelled.");
            return false;
        }
        if (del.errMsg) {
            macos_set_err(out->error, sizeof out->error, del.errMsg.UTF8String);
            return false;
        }
        if (del.statusCode <= 0) {
            macos_set_err(out->error, sizeof out->error, "No HTTP response received.");
            return false;
        }

        size_t len = (size_t)del.buf.length;
        char *body = (char *)malloc(len + 1);
        if (!body) {
            macos_set_err(out->error, sizeof out->error, "Out of memory.");
            return false;
        }
        if (len > 0) memcpy(body, del.buf.bytes, len);
        body[len] = '\0';
        out->status_code = (int)del.statusCode;
        out->body = body;
        out->body_len = len;
        return true;
    }
}

bool app_image_decode_file_rgba(const char *path, int max_dim,
                                unsigned char **out_rgba, int *out_w, int *out_h) {
    if (out_rgba) *out_rgba = NULL;
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (!path || !path[0] || !out_rgba || !out_w || !out_h) return false;
    @autoreleasepool {
        NSURL *url = [NSURL fileURLWithFileSystemRepresentation:path
                                                    isDirectory:NO
                                                  relativeToURL:nil];
        CGImageSourceRef src = url ? CGImageSourceCreateWithURL((__bridge CFURLRef)url, NULL) : NULL;
        if (!src || CGImageSourceGetCount(src) == 0) {
            if (src) CFRelease(src);
            return false;
        }
        int limit = max_dim > 0 ? max_dim : 4096;
        int ow = 0, oh = 0;
        CFDictionaryRef props = CGImageSourceCopyPropertiesAtIndex(src, 0, NULL);
        if (props) {
            CFNumberRef wn = CFDictionaryGetValue(props, kCGImagePropertyPixelWidth);
            CFNumberRef hn = CFDictionaryGetValue(props, kCGImagePropertyPixelHeight);
            if (wn) CFNumberGetValue(wn, kCFNumberIntType, &ow);
            if (hn) CFNumberGetValue(hn, kCFNumberIntType, &oh);
            CFRelease(props);
        }
        int tmax = (ow > oh ? ow : oh);
        if (tmax <= 0 || tmax > limit) tmax = limit;
        NSDictionary *opts = @{
            (id)kCGImageSourceCreateThumbnailFromImageAlways: @YES,
            (id)kCGImageSourceCreateThumbnailWithTransform: @YES,
            (id)kCGImageSourceShouldCacheImmediately: @YES,
            (id)kCGImageSourceThumbnailMaxPixelSize: @(tmax),
        };
        CGImageRef img = CGImageSourceCreateThumbnailAtIndex(src, 0, (__bridge CFDictionaryRef)opts);
        if (!img) img = CGImageSourceCreateImageAtIndex(src, 0, NULL);
        CFRelease(src);
        if (!img) return false;

        size_t w = CGImageGetWidth(img), h = CGImageGetHeight(img);
        if (w == 0 || h == 0 || w > 8192 || h > 8192 || w * h > 33554432u) {
            CGImageRelease(img);
            return false;
        }
        unsigned char *rgba = calloc(w * h, 4);
        CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        if (!cs) cs = CGColorSpaceCreateDeviceRGB();
        CGContextRef ctx = rgba ? CGBitmapContextCreate(
            rgba, w, h, 8, w * 4, cs,
            (CGBitmapInfo)(kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big)) : NULL;
        if (cs) CGColorSpaceRelease(cs);
        if (!ctx) {
            free(rgba);
            CGImageRelease(img);
            return false;
        }
        CGContextDrawImage(ctx, CGRectMake(0, 0, (CGFloat)w, (CGFloat)h), img);
        CGContextRelease(ctx);
        CGImageRelease(img);

        for (size_t i = 0; i < w * h; ++i) {
            unsigned char *p = rgba + i * 4;
            unsigned int a = p[3];
            if (a > 0 && a < 255) {
                for (int c = 0; c < 3; ++c) {
                    unsigned int v = ((unsigned int)p[c] * 255u + (a >> 1)) / a;
                    p[c] = (unsigned char)(v > 255u ? 255u : v);
                }
            }
        }
        *out_rgba = rgba;
        *out_w = (int)w;
        *out_h = (int)h;
        return true;
    }
}

bool app_updater_can_self_update(void) {
    if (!macos_release_arch()) return false;
    @autoreleasepool {
        NSString *bundlePath = NSBundle.mainBundle.bundlePath;
        if (!bundlePath.length || ![bundlePath hasSuffix:@".app"]) return false;
        if ([bundlePath rangeOfString:@"/AppTranslocation/"].location != NSNotFound) return false;
        NSString *parentDir = [bundlePath stringByDeletingLastPathComponent];
        if (!parentDir.length) return false;
        return access(parentDir.fileSystemRepresentation, W_OK) == 0 &&
               access(bundlePath.fileSystemRepresentation, W_OK) == 0;
    }
}

static bool macos_run_tool(NSString *launchPath, NSArray<NSString *> *args,
                           app_updater_abort_fn should_abort, void *abort_user,
                           const char *fail_msg, char *err, size_t err_cap) {
    NSTask *task = [[NSTask alloc] init];
    task.executableURL = [NSURL fileURLWithPath:launchPath];
    task.arguments = args;
    NSFileHandle *nullHandle = [NSFileHandle fileHandleWithNullDevice];
    task.standardOutput = nullHandle;
    task.standardError = nullHandle;
    bool ok = [task launchAndReturnError:nil];
    bool aborted = false;
    if (ok) {
        while ([task isRunning]) {
            if (!aborted && should_abort && should_abort(abort_user)) {
                aborted = true;
                [task terminate];
                break;
            }
            usleep(25000);
        }
        [task waitUntilExit];
        ok = !aborted && task.terminationReason == NSTaskTerminationReasonExit && task.terminationStatus == 0;
    }
    if (!ok && fail_msg) {
        macos_set_err(err, err_cap,
                      (aborted || (should_abort && should_abort(abort_user)))
                          ? "Update cancelled." : fail_msg);
    }
    return ok;
}

static NSString *macos_codesign_designated_req(NSString *bundlePath) {
    NSTask *task = [[NSTask alloc] init];
    task.executableURL = [NSURL fileURLWithPath:@"/usr/bin/codesign"];
    task.arguments = @[ @"-d", @"-r", @"-", bundlePath ];
    NSPipe *outPipe = [NSPipe pipe];
    task.standardOutput = outPipe;
    task.standardError = [NSFileHandle fileHandleWithNullDevice];
    if (![task launchAndReturnError:nil]) return nil;
    NSData *data = [[outPipe fileHandleForReading] readDataToEndOfFile];
    [task waitUntilExit];
    if (task.terminationStatus != 0 || !data.length) return nil;
    NSString *text = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
    for (NSString *line in [text componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]]) {
        NSString *trimmed = [line stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
        if (![trimmed hasPrefix:@"designated => "]) continue;
        NSString *req = [[trimmed substringFromIndex:14]
            stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
        return req.length ? req : nil;
    }
    return nil;
}

bool macos_updater_verify_bundle_signature(const char *installed_bundle,
                                           const char *staged_bundle,
                                           bool *out_has_cert_identity,
                                           app_updater_abort_fn should_abort,
                                           void *abort_user,
                                           char *err, size_t err_cap) {
    if (out_has_cert_identity) *out_has_cert_identity = false;
    if (!installed_bundle || !installed_bundle[0] || !staged_bundle || !staged_bundle[0]) {
        macos_set_err(err, err_cap, "Downloaded app bundle failed code signature verification.");
        return false;
    }
    @autoreleasepool {
        NSFileManager *fm = [NSFileManager defaultManager];
        NSString *bundlePath = [fm stringWithFileSystemRepresentation:installed_bundle
                                                               length:strlen(installed_bundle)];
        NSString *stagedPath = [fm stringWithFileSystemRepresentation:staged_bundle
                                                               length:strlen(staged_bundle)];
        if (!bundlePath.length || !stagedPath.length) {
            macos_set_err(err, err_cap, "Downloaded app bundle failed code signature verification.");
            return false;
        }
        bool curSigned = macos_run_tool(@"/usr/bin/codesign",
                                        @[ @"--verify", @"--deep", @"--strict", bundlePath ],
                                        should_abort, abort_user, NULL, NULL, 0);
        if (should_abort && should_abort(abort_user)) {
            macos_set_err(err, err_cap, "Update cancelled.");
            return false;
        }
        if (!curSigned) return true;

        NSString *desigReq = macos_codesign_designated_req(bundlePath);
        BOOL hasCertIdentity = desigReq != nil &&
            ([desigReq rangeOfString:@"certificate"].location != NSNotFound ||
             [desigReq rangeOfString:@"anchor"].location != NSNotFound);
        if (out_has_cert_identity) *out_has_cert_identity = (bool)hasCertIdentity;
        /* codesign -R treats a bare argument as a file path; '=' marks an inline requirement. */
        NSArray<NSString *> *verifyArgs = hasCertIdentity
            ? @[ @"--verify", @"--deep", @"--strict", @"-R",
                 [@"=" stringByAppendingString:desigReq], stagedPath ]
            : @[ @"--verify", @"--deep", @"--strict", stagedPath ];
        return macos_run_tool(@"/usr/bin/codesign", verifyArgs, should_abort, abort_user,
                              "Downloaded app bundle failed code signature verification.",
                              err, err_cap);
    }
}

static bool macos_verify_sha256_sums(NSString *sumsPath, NSString *assetName, NSString *filePath,
                                     app_updater_abort_fn should_abort, void *abort_user) {
    NSString *contents = [NSString stringWithContentsOfFile:sumsPath
                                                   encoding:NSUTF8StringEncoding error:nil];
    if (!contents.length) return false;
    NSString *expected = nil;
    for (NSString *line in [contents componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]]) {
        NSArray<NSString *> *parts = [line componentsSeparatedByCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
        NSMutableArray<NSString *> *tokens = [NSMutableArray array];
        for (NSString *tok in parts) {
            if (tok.length > 0) [tokens addObject:tok];
        }
        if (tokens.count >= 2) {
            NSString *fname = tokens[1];
            if ([fname hasPrefix:@"*"]) fname = [fname substringFromIndex:1];
            if ([fname isEqualToString:assetName] && tokens[0].length == 64) {
                expected = tokens[0].lowercaseString;
                break;
            }
        }
    }
    if (!expected.length) return false;

    NSTask *task = [[NSTask alloc] init];
    task.executableURL = [NSURL fileURLWithPath:@"/usr/bin/shasum"];
    task.arguments = @[ @"-a", @"256", filePath ];
    NSPipe *outPipe = [NSPipe pipe];
    task.standardOutput = outPipe;
    task.standardError = [NSFileHandle fileHandleWithNullDevice];
    if (![task launchAndReturnError:nil]) return false;
    while (task.isRunning) {
        if (should_abort && should_abort(abort_user)) {
            [task terminate];
            return false;
        }
        usleep(10000);
    }
    [task waitUntilExit];
    if (task.terminationStatus != 0) return false;
    NSData *data = [outPipe.fileHandleForReading readDataToEndOfFile];
    NSString *outStr = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
    NSString *actual = [[outStr componentsSeparatedByCharactersInSet:[NSCharacterSet whitespaceCharacterSet]].firstObject lowercaseString];
    return actual.length == 64 && [actual isEqualToString:expected];
}

bool app_updater_install_release(const char *repo, const char *tag,
                                 char *relaunch_path, size_t relaunch_cap,
                                 app_updater_abort_fn should_abort, void *abort_user,
                                 char *err, size_t err_cap) {
    if (!repo || !tag || !app_updater_can_self_update()) {
        macos_set_err(err, err_cap, "In-place update is unavailable for this installation.");
        return false;
    }
    const char *slash = strchr(repo, '/');
    const char *arch = macos_release_arch();
    if (!slash || !slash[1] || !arch) {
        macos_set_err(err, err_cap, "Invalid repository or architecture.");
        return false;
    }

    @autoreleasepool {
        NSFileManager *fm = [NSFileManager defaultManager];
        NSString *bundlePath = NSBundle.mainBundle.bundlePath;
        NSString *parentDir = [bundlePath stringByDeletingLastPathComponent];
        NSString *bundleName = [bundlePath lastPathComponent];

        NSString *assetName = [NSString stringWithFormat:@"%s-%s-macos-%s.zip", slash + 1, tag, arch];
        NSString *urlStr = [NSString stringWithFormat:
            @"https://github.com/%s/releases/download/%s/%@", repo, tag, assetName];
        NSURL *url = [NSURL URLWithString:urlStr];
        NSURL *sumsUrl = [NSURL URLWithString:[NSString stringWithFormat:
            @"https://github.com/%s/releases/download/%s/SHA256SUMS.txt", repo, tag]];
        if (!url) {
            macos_set_err(err, err_cap, "Invalid release download URL.");
            return false;
        }

        NSString *tmpBase = NSTemporaryDirectory();
        if (!tmpBase.length) tmpBase = @"/tmp";
        char tmpTemplate[4096];
        int n = snprintf(tmpTemplate, sizeof tmpTemplate, "%s/app-update.XXXXXX", tmpBase.fileSystemRepresentation);
        if (n < 0 || (size_t)n >= sizeof tmpTemplate || !mkdtemp(tmpTemplate)) {
            macos_set_err(err, err_cap, "Could not create a temporary directory.");
            return false;
        }
        NSString *tmpDir = [fm stringWithFileSystemRepresentation:tmpTemplate length:strlen(tmpTemplate)];
        NSString *archivePath = [tmpDir stringByAppendingPathComponent:@"update.zip"];
        NSString *sumsPath = [tmpDir stringByAppendingPathComponent:@"SHA256SUMS.txt"];
        NSString *extractDir = [tmpDir stringByAppendingPathComponent:@"extract"];
        NSString *stagedPath = nil;
        bool ok = false;

        do {
            if (!macos_url_fetch(url, archivePath, 256u * 1024u * 1024u, true,
                                 30.0, 180.0, should_abort, abort_user, NULL, err, err_cap)) {
                break;
            }
            if (!sumsUrl ||
                !macos_url_fetch(sumsUrl, sumsPath, 256u * 1024u, true,
                                 10.0, 20.0, should_abort, abort_user, NULL, err, err_cap)) {
                if (err && err_cap && !err[0]) {
                    macos_set_err(err, err_cap, "Could not download release SHA256SUMS.txt for verification.");
                }
                break;
            }
            if (!macos_verify_sha256_sums(sumsPath, assetName, archivePath, should_abort, abort_user)) {
                macos_set_err(err, err_cap, "Downloaded update failed SHA-256 checksum verification.");
                break;
            }
            if (![fm createDirectoryAtPath:extractDir withIntermediateDirectories:YES attributes:nil error:nil]) {
                macos_set_err(err, err_cap, "Could not prepare extraction directory.");
                break;
            }
            if (!macos_run_tool(@"/usr/bin/ditto", @[ @"-x", @"-k", archivePath, extractDir ],
                                should_abort, abort_user, "Could not extract update archive.", err, err_cap)) {
                break;
            }

            NSString *srcApp = nil;
            for (NSString *entry in [fm contentsOfDirectoryAtPath:extractDir error:nil]) {
                if (![entry hasSuffix:@".app"]) continue;
                NSString *candidate = [extractDir stringByAppendingPathComponent:entry];
                if ([fm fileExistsAtPath:[candidate stringByAppendingPathComponent:@"Contents/Info.plist"]]) {
                    srcApp = candidate;
                    break;
                }
            }
            if (!srcApp) {
                macos_set_err(err, err_cap, "Downloaded archive does not contain an app bundle.");
                break;
            }

            pid_t pid = getpid();
            stagedPath = [parentDir stringByAppendingPathComponent:
                [NSString stringWithFormat:@".%@.updating.%ld", bundleName, (long)pid]];
            NSString *backupPath = [parentDir stringByAppendingPathComponent:
                [NSString stringWithFormat:@".%@.backup.%ld", bundleName, (long)pid]];
            [fm removeItemAtPath:stagedPath error:nil];
            [fm removeItemAtPath:backupPath error:nil];

            if (!macos_run_tool(@"/usr/bin/ditto", @[ srcApp, stagedPath ],
                                should_abort, abort_user, "Could not stage updated app bundle.", err, err_cap)) {
                break;
            }
            /* Verify staged bundle matches the installed bundle's signing identity before stripping quarantine. */
            bool hasCertIdentity = false;
            if (!macos_updater_verify_bundle_signature(bundlePath.fileSystemRepresentation,
                                                       stagedPath.fileSystemRepresentation,
                                                       &hasCertIdentity,
                                                       should_abort, abort_user, err, err_cap)) {
                break;
            }
            if (hasCertIdentity) {
                (void)macos_run_tool(@"/usr/bin/xattr", @[ @"-dr", @"com.apple.quarantine", stagedPath ],
                                     should_abort, abort_user, NULL, NULL, 0);
            }

            if (should_abort && should_abort(abort_user)) {
                macos_set_err(err, err_cap, "Update cancelled.");
                break;
            }

            const char *curFs = bundlePath.fileSystemRepresentation;
            const char *stagedFs = stagedPath.fileSystemRepresentation;
            const char *backupFs = backupPath.fileSystemRepresentation;
            if (rename(curFs, backupFs) != 0) {
                macos_set_err(err, err_cap, "Could not replace the installed app bundle.");
                break;
            }
            if (rename(stagedFs, curFs) != 0) {
                (void)rename(backupFs, curFs);
                macos_set_err(err, err_cap, "Could not move the updated app bundle into place.");
                break;
            }
            stagedPath = nil;
            [fm removeItemAtPath:backupPath error:nil];

            if (relaunch_path && relaunch_cap > 0) {
                if (![bundlePath getFileSystemRepresentation:relaunch_path maxLength:relaunch_cap]) {
                    relaunch_path[0] = '\0';
                }
            }
            ok = true;
        } while (0);

        if (stagedPath) [fm removeItemAtPath:stagedPath error:nil];
        [fm removeItemAtPath:tmpDir error:nil];
        return ok;
    }
}

bool app_updater_resolve_relaunch_exe(const char *relaunch_path, char *exe_path, size_t cap) {
    if (!relaunch_path || !relaunch_path[0] || !exe_path || cap == 0) return false;
    exe_path[0] = '\0';
    @autoreleasepool {
        NSFileManager *fm = [NSFileManager defaultManager];
        NSString *path = [fm stringWithFileSystemRepresentation:relaunch_path
                                                         length:strlen(relaunch_path)];
        if (!path.length) return false;
        while (path.length > 1 && [path hasSuffix:@"/"]) {
            path = [path substringToIndex:path.length - 1];
        }
        NSString *binPath = path;
        if ([path hasSuffix:@".app"]) {
            /* Read Info.plist directly so a freshly swapped bundle is never served from NSBundle's cache. */
            NSString *plistPath = [path stringByAppendingPathComponent:@"Contents/Info.plist"];
            NSDictionary *plist = [NSDictionary dictionaryWithContentsOfFile:plistPath];
            id rawExec = plist[@"CFBundleExecutable"];
            if (![rawExec isKindOfClass:[NSString class]]) return false;
            NSString *execName = (NSString *)rawExec;
            if (!execName.length || [execName containsString:@"/"] ||
                [execName isEqualToString:@"."] || [execName isEqualToString:@".."]) {
                return false;
            }
            binPath = [[path stringByAppendingPathComponent:@"Contents/MacOS"]
                stringByAppendingPathComponent:execName];
        }
        if (![binPath getFileSystemRepresentation:exe_path maxLength:cap]) {
            exe_path[0] = '\0';
            return false;
        }
        struct stat st;
        if (stat(exe_path, &st) != 0 || !S_ISREG(st.st_mode) || access(exe_path, X_OK) != 0) {
            exe_path[0] = '\0';
            return false;
        }
        return true;
    }
}

struct app_fs_watch {
    FSEventStreamRef stream;
    void *queue_ref;
    app_fs_watch_cb on_change;
    void *user;
    char root[PATH_MAX];
    size_t root_len;
    atomic_bool stopped;
};

static void macos_fsevents_cb(ConstFSEventStreamRef stream_ref,
                              void *client_info,
                              size_t num_events,
                              void *event_paths,
                              const FSEventStreamEventFlags event_flags[],
                              const FSEventStreamEventId event_ids[]) {
    (void)stream_ref;
    (void)event_ids;
    app_fs_watch *w = (app_fs_watch *)client_info;
    if (!w || atomic_load(&w->stopped) || !w->on_change) return;

    char **paths = (char **)event_paths;
    bool relevant = false;
    for (size_t i = 0; i < num_events; ++i) {
        FSEventStreamEventFlags fl = event_flags[i];
        if (fl & (kFSEventStreamEventFlagMustScanSubDirs | kFSEventStreamEventFlagRootChanged)) {
            relevant = true;
            break;
        }
        const char *p = (paths && paths[i]) ? paths[i] : "";
        const char *rel = p;
        if (w->root_len > 0 && strncmp(p, w->root, w->root_len) == 0 &&
            (p[w->root_len] == '/' || p[w->root_len] == '\0')) {
            rel = p + w->root_len;
            if (*rel == '/') ++rel;
        }
        if (app_fs_watch_path_is_relevant(rel)) {
            relevant = true;
            break;
        }
    }
    if (relevant && !atomic_load(&w->stopped)) {
        w->on_change(w->user);
    }
}

app_fs_watch *app_fs_watch_start(const char *root_path, app_fs_watch_cb on_change, void *user) {
    if (!root_path || !root_path[0] || !on_change) return NULL;
    struct stat st;
    if (stat(root_path, &st) != 0 || !S_ISDIR(st.st_mode)) return NULL;

    app_fs_watch *w = calloc(1, sizeof *w);
    if (!w) return NULL;
    if (!realpath(root_path, w->root)) {
        snprintf(w->root, sizeof w->root, "%s", root_path);
    }
    w->root_len = strlen(w->root);
    while (w->root_len > 1 && w->root[w->root_len - 1] == '/') {
        w->root[--w->root_len] = '\0';
    }
    w->on_change = on_change;
    w->user = user;
    atomic_init(&w->stopped, false);

    CFStringRef cf_path = CFStringCreateWithCString(kCFAllocatorDefault, w->root, kCFStringEncodingUTF8);
    if (!cf_path) {
        free(w);
        return NULL;
    }
    CFArrayRef paths_arr = CFArrayCreate(kCFAllocatorDefault, (const void **)&cf_path, 1,
                                         &kCFTypeArrayCallBacks);
    CFRelease(cf_path);
    if (!paths_arr) {
        free(w);
        return NULL;
    }

    FSEventStreamContext ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.info = w;
    FSEventStreamRef stream = FSEventStreamCreate(
        kCFAllocatorDefault, macos_fsevents_cb, &ctx, paths_arr,
        kFSEventStreamEventIdSinceNow, 0.12,
        kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagNoDefer);
    CFRelease(paths_arr);
    if (!stream) {
        free(w);
        return NULL;
    }

    dispatch_queue_t q = dispatch_queue_create("com.mcode.fswatch", DISPATCH_QUEUE_SERIAL);
    if (!q) {
        FSEventStreamRelease(stream);
        free(w);
        return NULL;
    }
    w->stream = stream;
    w->queue_ref = (__bridge_retained void *)q;
    FSEventStreamSetDispatchQueue(stream, q);
    if (!FSEventStreamStart(stream)) {
        FSEventStreamInvalidate(stream);
        FSEventStreamRelease(stream);
        dispatch_queue_t dq = (__bridge_transfer dispatch_queue_t)w->queue_ref;
        (void)dq;
        free(w);
        return NULL;
    }
    return w;
}

void app_fs_watch_stop(app_fs_watch *watch) {
    if (!watch) return;
    atomic_store(&watch->stopped, true);
    if (watch->stream) {
        FSEventStreamStop(watch->stream);
        FSEventStreamInvalidate(watch->stream);
        FSEventStreamRelease(watch->stream);
        watch->stream = NULL;
    }
    if (watch->queue_ref) {
        dispatch_queue_t q = (__bridge_transfer dispatch_queue_t)watch->queue_ref;
        watch->queue_ref = NULL;
        dispatch_sync(q, ^{});
    }
    free(watch);
}

bool app_window_wake_event_loop(void *native_window, const char *backend) {
    (void)native_window;
    if (!backend || strcmp(backend, "cocoa") != 0 || !NSApp) return false;
    @autoreleasepool {
        NSEvent *ev = [NSEvent otherEventWithType:NSEventTypeApplicationDefined
                                         location:NSZeroPoint
                                    modifierFlags:0
                                        timestamp:0
                                     windowNumber:0
                                          context:nil
                                          subtype:0
                                            data1:0
                                            data2:0];
        if (ev) [NSApp postEvent:ev atStart:NO];
    }
    return true;
}
