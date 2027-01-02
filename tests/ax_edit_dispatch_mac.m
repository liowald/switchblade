// Exercise the worker -> main -> worker handoff with a deterministic clock.
// The only board is private. No application lookup, AX write or event post.
#import "desktop_internal.h"
#import "ax_edit_paste.h"
#import "ax_replace.h"
#include <assert.h>

@implementation SBAXSelection
@end

static SwitchbladeDesktop desk;
_Atomic(SwitchbladeDesktop *) g_desktop;
_Atomic uint64_t g_active_host;
static const pid_t pid = 2147483000;
static NSString *const bundle = @"org.example.Editor";
static SBAXSelection *pin;
static NSPasteboard *board;
static _Atomic int samples, posts;
static _Atomic bool done;
static int delayCount;
static bool moveRange, copyAgain;

// Each slow handoff advances the main clock by 100 ms. The next sample
// sees that time too. A second delay must end the operation.
@interface Fixture : NSObject
@property(nonatomic, readonly) double systemUptime;
@property(nonatomic, readonly) NSString *bundleIdentifier, *localizedName;
@property(nonatomic, readonly) NSURL *bundleURL;
@property(nonatomic, readonly) pid_t processIdentifier;
@property(nonatomic, readonly) BOOL terminated;
@end
@implementation Fixture
+ (instancetype)processInfo { return [Fixture new]; }
- (double)systemUptime {
    int checks = samples - (NSThread.isMainThread ? 0 : 1);
    return 10.0 + 0.1 * MIN(delayCount, MAX(0, checks));
}
+ (instancetype)runningApplicationWithProcessIdentifier:(pid_t)value { assert(value == pid); return [Fixture new]; }
- (pid_t)processIdentifier { return pid; }
- (BOOL)terminated { return NO; }
- (NSString *)bundleIdentifier { return bundle; }
- (NSString *)localizedName { return @"Editor"; }
- (NSURL *)bundleURL { return nil; }
+ (instancetype)standardUserDefaults { return [Fixture new]; }
+ (instancetype)mainBundle { return [Fixture new]; }
- (NSDictionary *)persistentDomainForName:(NSString *)domain {
    assert([domain isEqual:bundle]);
    return @{@"SelectionEditPasteBundleIDs": @[bundle]};
}
+ (NSPasteboard *)generalPasteboard { return board; }
@end

dispatch_queue_t ax_serial_queue(void) {
    static dispatch_queue_t queue;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ queue = dispatch_queue_create("test.ax", DISPATCH_QUEUE_SERIAL); });
    return queue;
}
bool switchblade_session_on_console(void) { return true; }
bool ax_can_post_events(void) { return true; }
bool ax_is_password_manager_bundle(NSString *value) { assert([value isEqual:bundle]); return false; }
CGKeyCode layout_cmd_keycode_for_char(unichar key, CGKeyCode fallback) { assert(key == 'v'); return fallback; }
bool desktop_target_still_focused(pid_t value) { return value == pid; }
void on_async_data_ready(void *ctx, int32_t code) {
    assert(ctx == &desk && code == SWITCHBLADE_MENU_CONTEXT_READY);
    assert(!atomic_exchange(&done, true));
}
static AxResult ax_validate_target(SwitchbladeDesktop *d, pid_t value, uint64_t seq) {
    assert(d == &desk && value == pid && seq == 13);
    return AxReady;
}
static AxResult ax_sample(SwitchbladeDesktop *d, pid_t value, uint64_t seq, SBAXSelection *prior,
                          AxProbe *probe, SBAXSelection **out) {
    (void)probe;
    assert(!NSThread.isMainThread && ax_validate_target(d, value, seq) == AxReady && prior == pin);
    assert(++samples <= 2);
    if (samples == 2 && moveRange) return AxChanged;
    if (samples == 1 && copyAgain) dispatch_async(dispatch_get_main_queue(), ^{
        [board clearContents];
        assert([board setString:@"new copy" forType:NSPasteboardTypeString]);
    });
    *out = pin;
    return AxReady;
}
static AxIsSettable fixture_writable(pid_t value, double deadline, float timeout) {
    assert(value == pid && deadline > 0 && timeout > 0);
    return ^AXError(id node, CFStringRef attr, bool *out) {
        assert(node == pin.editor);
        *out = CFEqual(attr, kAXValueAttribute);
        return kAXErrorSuccess;
    };
}
static AXError read_attr(AXUIElementRef el, CFStringRef attr, CFTypeRef param, CFTypeRef *out) {
    assert((__bridge id)el == pin.editor);
    NSString *key = (__bridge NSString *)attr;
    id value = nil;
    if ([key isEqual:@"AXWindow"]) value = pin.window;
    else if ([key isEqual:@"AXRole"]) value = @"AXTextArea";
    else if ([key isEqual:@"AXFocused"]) value = @YES;
    else if ([key isEqual:@"AXSelectedTextRange"]) {
        CFRange range = posts ? CFRangeMake(5, 0) : pin.range;
        value = CFBridgingRelease(AXValueCreate(kAXValueCFRangeType, &range));
    } else if ([key isEqual:@"AXSelectedText"]) value = @"teh";
    else if ([key isEqual:@"AXStringForRange"]) {
        assert(posts && param);
        value = @"the";
    } else assert(![key isEqual:@"AXValue"]);
    *out = value ? CFBridgingRetain(value) : NULL;
    return value ? kAXErrorSuccess : kAXErrorAttributeUnsupported;
}
static bool intercept(pid_t value, CGEventSourceRef src, CGKeyCode key, CGEventFlags flags) {
    assert(NSThread.isMainThread && value == pid && src && key == kVK_ANSI_V && flags == kCGEventFlagMaskCommand);
    assert(++posts == 1 && [[board stringForType:NSPasteboardTypeString] isEqual:@"the"]);
    return true;
}

#define NSUserDefaults Fixture
#define NSProcessInfo Fixture
#define NSRunningApplication Fixture
#define NSBundle Fixture
#define NSPasteboard Fixture
#define ax_live_settable fixture_writable
#define od_live_el(node, p, d, t) ((void)(p), (void)(d), (void)(t), (__bridge AXUIElementRef)(node))
#define AXUIElementCopyAttributeValue(el, attr, out) read_attr(el, attr, NULL, out)
#define AXUIElementCopyParameterizedAttributeValue(el, attr, param, out) read_attr(el, attr, param, out)
#define AXUIElementSetAttributeValue(el, attr, v) ((void)(attr), (void)(v), abort(), kAXErrorFailure)
#define desktop_post_synth_key_to(p, src, key, flags, text, len) intercept(p, src, key, flags)
uint64_t switchblade_mac_ai_capture_selection(uint64_t h) { (void)h; abort(); }
uint64_t switchblade_mac_ax_read_context(uint64_t h, uint8_t *b, uint64_t l) { (void)h; (void)b; (void)l; abort(); }
#import "desktop_ax_replace.h"
#undef NSPasteboard

static void run(int delays, bool moved, bool copied) {
    delayCount = delays;
    moveRange = moved;
    copyAgain = copied;
    samples = posts = 0;
    done = false;
    [board clearContents];
    assert([board setString:@"original" forType:NSPasteboardTypeString]);
    NSInteger before = board.changeCount;
    desk.ax = (SwitchbladeAxSnapshot){.seq = 13, .command = true, .pid = pid, .status = AxReady,
                                      .selection = CFBridgingRetain(pin)};
    strlcpy(desk.ax.bundle, bundle.UTF8String, sizeof(desk.ax.bundle));
    ax_replace_reset();
    uint64_t start = switchblade_mac_ai_replace_selection(7, 13, pin.bytes.bytes, 3, (const uint8_t *)"the", 3);
    assert(start == AxReplacePending);
    NSDate *end = [NSDate dateWithTimeIntervalSinceNow:3];
    while (!done && end.timeIntervalSinceNow > 0)
        [NSRunLoop.mainRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.005]];
    bool success = delays < 2 && !moved && !copied;
    assert(done && samples == (delays ? 2 : 1) && posts == (int)success);
    assert(switchblade_mac_ai_replace_status(7, 13) == (success ? AxReplaceVerified : AxReplaceRefused));
    assert(!ax_edit_paste_busy() && !desk.ax.selection);
    if (!success && !copied) assert(board.changeCount == before);
    assert([[board stringForType:NSPasteboardTypeString] isEqual:copied ? @"new copy" : @"original"]);
}

int main(void) {
    @autoreleasepool {
        board = [NSPasteboard pasteboardWithUniqueName];
        pin = [SBAXSelection new];
        pin.window = @"window";
        pin.editor = @"editor";
        pin.field = YES;
        pin.bytes = [@"teh" dataUsingEncoding:NSUTF8StringEncoding];
        pin.range = CFRangeMake(2, 3);
        desk.host = g_active_host = 7;
        g_desktop = &desk;
        pthread_mutex_init(&desk.ax_mu, NULL);
        run(0, false, false);
        run(1, false, false);
        run(2, false, false);
        run(1, true, false);
        run(1, false, true);
        pthread_mutex_destroy(&desk.ax_mu);
        [board releaseGlobally];
        puts("AX paste dispatch: fresh sample, delayed handoffs, drift and new copy PASS");
    }
}
