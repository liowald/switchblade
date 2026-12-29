// Exercise the real trust handoff and tap run loop using an inert Mach port.
// Never ask TCC, install a system tap or post a key.
#include "desktop_internal.h"
#include <assert.h>

static _Atomic bool granted;
static unsigned wakes;
static unsigned installs;
static _Atomic unsigned passive_installs;
static unsigned preflights, requests;

// Never register a real global monitor during the hidden-panel test.
@interface NSEvent (TestClickMonitor)
+ (id)testClicks:(NSEventMask)mask handler:(void (^)(NSEvent *))handler;
@end
@implementation NSEvent (TestClickMonitor)
+ (id)testClicks:(NSEventMask)mask handler:(void (^)(NSEvent *))handler {
    (void)mask; (void)handler;
    return nil;
}
@end
static CGEventType disable_reason;
static CGEventMask mask_seen;

static bool probe(void) {
    assert(!pthread_main_np());
    return atomic_load(&granted);
}

static void no_messages(CFMachPortRef port, void *msg, CFIndex size, void *info) {
    (void)port; (void)msg; (void)size; (void)info;
    abort();
}

static CFMachPortRef fake_tap(CGEventTapOptions options, CGEventMask mask, CGEventTapCallBack callback) {
    assert(atomic_load(&granted));
    if (options == kCGEventTapOptionListenOnly) {
        assert(!pthread_main_np());
        atomic_fetch_add(&passive_installs, 1);
        return CFMachPortCreate(NULL, no_messages, NULL, NULL);
    }
    assert(!pthread_main_np());
    assert(CFRunLoopGetCurrent() != CFRunLoopGetMain());
    mask_seen = mask;
    installs++;
    if (disable_reason) CFRunLoopPerformBlock(CFRunLoopGetCurrent(), kCFRunLoopDefaultMode, ^{
        // Disabled notifications ignore both opaque arguments.
        callback((CGEventTapProxy)&installs, disable_reason, (CGEventRef)&mask_seen, NULL);
    });
    return CFMachPortCreate(NULL, no_messages, NULL, NULL);
}

#define AXIsProcessTrusted() probe()
#define AXIsProcessTrustedWithOptions(opts) ((void)(opts), probe())
#define CGRequestPostEventAccess() (++requests, true)
#define CGPreflightPostEventAccess() (++preflights, true)
#define addGlobalMonitorForEventsMatchingMask testClicks
#define CGEventTapCreate(loc, pos, opt, mask, cb, ctx) fake_tap(opt, mask, cb)
#define CGEventTapEnable(port, enabled) assert(!(enabled))
#define CGEventPost(loc, event) abort()
#define IsSecureEventInputEnabled() false
#define CGEventSourceKeyState(src, key) false
#include "ax_access_mac.m"
#include "summon_keys_mac.m"
#include "snippets_mac.m"

bool ax_is_password_manager_bundle(NSString *bid) { (void)bid; abort(); }
void switchblade_desktop_expand_snippet_for_pid(pid_t pid, NSUInteger count, NSString *text, uint64_t back) {
    (void)pid; (void)count; (void)text; (void)back;
    abort();
}

_Atomic(SwitchbladeDesktop *) g_desktop;
_Atomic uint64_t g_active_host = 1;

bool switchblade_desktop_is_headless(void) { return false; }
uint64_t switchblade_desktop_live_host(uint64_t host) { return host; }
void switchblade_desktop_notify_host(uint64_t host, int32_t menu) { (void)host; (void)menu; abort(); }
void *blood_mac_nswindow(uint64_t host) { (void)host; return NULL; }
uint64_t blood_mac_set_shortcut_capture(uint64_t host, uint64_t enabled) { (void)host; return enabled; }
uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b) {
    (void)mods; (void)b;
    assert(a == SWITCHBLADE_TICK_AX_CHANGED);
    assert(pthread_main_np() && host == 1 && kind == SWITCHBLADE_EV_TICK);
    wakes++;
    return 1;
}
void switchblade_hyperkey_on_tap(bool live) { (void)live; }
bool switchblade_hyperkey_consuming(void) { return false; }
void switchblade_hyperkey_toggle_caps_lock(void) { abort(); }
void switchblade_hyperkey_shutdown(void) {}

static void refresh(bool value) {
    atomic_store(&granted, value);
    ax_access_on_key();
    // The serial queue posts its result to main before this fence.
    dispatch_sync(ax_access_queue(), ^{});
    __block bool done = false;
    dispatch_async(dispatch_get_main_queue(), ^{ done = true; });
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.1, false);
    assert(done && switchblade_mac_ax_is_trusted() == value);
}

static void run_tap(CGEventType reason) {
    disable_reason = reason;
    atomic_store(&g_sk_running, true);
    pthread_t thread;
    assert(pthread_create(&thread, NULL, sk_thread_main, NULL) == 0);
    assert(pthread_join(thread, NULL) == 0);
    assert(!atomic_load(&g_sk_running) && !atomic_load(&g_sk_live));
    assert(!sk_needed());
}

static void check_posting(bool expected, unsigned count) {
    dispatch_group_t done = dispatch_group_create();
    dispatch_group_async(done, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        ax_prompt();
        assert(ax_can_post_events() == expected);
    });
    assert(!dispatch_group_wait(done, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
    assert(requests == count && preflights == count);
}

// Drive the same sync calls Blood sends on each edge. The ports and the global
// click monitor are fakes; the actual tap threads and handoff run here.
static void check_listeners(SwitchbladeDesktop *desktop) {
    const uint8_t rules[] = ";hi\thello\n";
    assert(!switchblade_mac_snippets_sync(1, rules, sizeof(rules) - 1));
    assert(!g_snip_tap && !atomic_load(&g_sk_running));
    atomic_store(&desktop->visible, false);
    for (unsigned round = 1; round <= 2; round++) {
        refresh(true);
        assert(switchblade_mac_snippets_sync(1, rules, sizeof(rules) - 1) == 1);
        for (int i = 0; i < 100 && (!g_snip_tap || !atomic_load(&g_sk_live)); i++)
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
        assert(g_snip_tap && CFMachPortIsValid(g_snip_tap));
        assert(atomic_load(&g_sk_live) && installs == round && atomic_load(&passive_installs) == round);
        check_posting(true, round);

        // A live revocation must win even before the cache learns of it.
        atomic_store(&granted, false);
        check_posting(false, round);
        refresh(false);
        switchblade_mac_snippets_sync(1, NULL, 0);
        for (int i = 0; i < 100 && atomic_load(&g_sk_running); i++)
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
        assert(!g_snip_tap && !g_snip_installing && !atomic_load(&g_sk_running));
    }
    atomic_store(&desktop->visible, true);
    installs = 0;
    wakes = 0;
}

int main(void) {
    @autoreleasepool {
        SwitchbladeDesktop desktop = { .host = 1 };
        atomic_store(&desktop.visible, true);
        atomic_store(&g_desktop, &desktop);
        atomic_store(&g_sk_hot_key, 49);
        refresh(false);
        check_posting(false, 0);
        check_listeners(&desktop);
        refresh(true);
        refresh(true);
        assert(wakes == 1 && !atomic_load(&g_sk_running));
        refresh(false);
        assert(wakes == 2 && !sk_needed());
        refresh(true);
        assert(wakes == 3 && sk_needed());
        run_tap(kCGEventTapDisabledByTimeout);
        assert(installs == 1 && atomic_load(&g_sk_retry) != UINT64_MAX);
        assert(mask_seen == (CGEventMaskBit(kCGEventKeyDown) | CGEventMaskBit(kCGEventKeyUp)));
        atomic_store(&g_sk_cmd_tab_on, true);
        assert(sk_event_mask(false) == (mask_seen | CGEventMaskBit(kCGEventFlagsChanged)));
        atomic_store(&g_sk_cmd_tab_on, false);
        atomic_store(&g_sk_retry, 0);
        atomic_store(&g_sk_hyper_requested, true);
        run_tap(kCGEventTapDisabledByUserInput);
        assert(installs == 2 && atomic_load(&g_sk_retry) == UINT64_MAX);
        assert(mask_seen & CGEventMaskBit(kCGEventFlagsChanged));
        assert(mask_seen & CGEventMaskBit(kCGEventLeftMouseDown));
        assert(!(mask_seen & CGEventMaskBit(kCGEventMouseMoved)));
        puts("Accessibility: posting guard, grant, revoke, listener reinstall and tap teardown passed");
    }
}
