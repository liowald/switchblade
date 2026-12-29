// Accessibility status is shared by onboarding, Settings and the input hooks.
// Only explicit paste/expansion operations also require Quartz posting access.
#include "desktop_internal.h"

static _Atomic bool ax_trusted;
static _Atomic bool ax_on_console;
static _Atomic uint64_t ax_next_probe;
static _Atomic uint64_t ax_generation;
static _Atomic bool ax_queued;

static bool ax_query_on_console(void) {
    CFDictionaryRef dict = CGSessionCopyCurrentDictionary();
    if (!dict) return false;
    CFTypeRef val = CFDictionaryGetValue(dict, kCGSessionOnConsoleKey);
    bool on = val && CFGetTypeID(val) == CFBooleanGetTypeID() && CFBooleanGetValue((CFBooleanRef)val);
    CFRelease(dict);
    return on;
}

static void ax_set_on_console(bool on_console) {
    if (atomic_exchange_explicit(&ax_on_console, on_console, memory_order_acq_rel) == on_console) return;
    switchblade_summon_keys_on_console(on_console);
    switchblade_snippets_on_console(on_console);
    switchblade_hyperkey_on_console(on_console);
    switchblade_clip_on_console(on_console);
}

bool switchblade_session_on_console(void) {
    return atomic_load_explicit(&ax_on_console, memory_order_acquire);
}

static dispatch_queue_t ax_access_queue(void) {
    static dispatch_queue_t queue;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        queue = g2_serial_queue("com.anomaly.switchblade.ax-access", QOS_CLASS_USER_INITIATED);
    });
    return queue;
}

// Main-thread-only activity keeping App Nap from stalling the 500 ms fallback poll
// while the deactivated, occluded panel waits for the user in System Settings.
static id<NSObject> ax_wait_activity;
static uint64_t ax_wait_activity_gen;

static void ax_end_wait_activity(void) {
    if (!ax_wait_activity) return;
    [NSProcessInfo.processInfo endActivity:ax_wait_activity];
    ax_wait_activity = nil;
}

static void ax_begin_wait_activity(void) {
    uint64_t gen = ++ax_wait_activity_gen;
    if (!ax_wait_activity) {
        ax_wait_activity = [NSProcessInfo.processInfo
            beginActivityWithOptions:NSActivityUserInitiatedAllowingIdleSystemSleep
                              reason:@"Waiting for Accessibility permission"];
    }
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(60 * NSEC_PER_SEC)),
                   dispatch_get_main_queue(), ^{
        if (ax_wait_activity_gen == gen) ax_end_wait_activity();
    });
}

// Resolve the desktop only on main. A late TCC reply must not wake a replaced panel.
static void ax_probe_access(bool force) {
    uint64_t host = atomic_load(&g_active_host);
    if (!host) return;
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (force) {
        atomic_store(&ax_next_probe, now + 500 * NSEC_PER_MSEC);
    } else {
        uint64_t next = atomic_load(&ax_next_probe);
        if (now < next) return;
        if (!atomic_compare_exchange_strong(&ax_next_probe, &next, now + 500 * NSEC_PER_MSEC)) return;
    }
    // A stuck TCC call can have at most one follow-up queued behind it.
    if (atomic_exchange(&ax_queued, true)) return;
    uint64_t generation = atomic_load(&ax_generation);
    dispatch_async(ax_access_queue(), ^{
        atomic_store(&ax_queued, false);
        if (generation != atomic_load(&ax_generation)) return;
        bool trusted = AXIsProcessTrusted();
        dispatch_async(dispatch_get_main_queue(), ^{
            if (generation != atomic_load(&ax_generation) || !switchblade_desktop_live_host(host)) return;
            if (atomic_exchange(&ax_trusted, trusted) == trusted) return;
            if (trusted) {
                atomic_store(&g_ax_perm_prompt_active, false);
                ax_end_wait_activity();
            }
            switchblade_summon_keys_on_trust(trusted);
            (void)blood_ui_post_event(host, SWITCHBLADE_EV_TICK, 0, SWITCHBLADE_TICK_AX_CHANGED, 0);
        });
    });
}

@interface SwitchbladeAxObserver : NSObject
- (void)onAccessibilityChanged:(NSNotification *)note;
@end

@implementation SwitchbladeAxObserver
- (void)onAccessibilityChanged:(NSNotification *)note {
    (void)note;
    void (^schedule)(void) = ^{
        // The notification can precede the new trust value.
        uint64_t generation = atomic_load(&ax_generation);
        ax_probe_access(true);
        static const int64_t delays_ms[] = { 150, 500, 1500 };
        for (size_t i = 0; i < sizeof(delays_ms) / sizeof(delays_ms[0]); i++) {
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delays_ms[i] * NSEC_PER_MSEC),
                           dispatch_get_main_queue(), ^{
                if (generation == atomic_load(&ax_generation)) ax_probe_access(true);
            });
        }
    };
    if ([NSThread isMainThread]) schedule();
    else dispatch_async(dispatch_get_main_queue(), schedule);
}
@end

// Quartz can remember a pre-grant denial until relaunch. Check live AX trust
// first, even when the UI cache still says granted during revocation.
bool ax_can_post_events(void) {
    return AXIsProcessTrusted() && CGPreflightPostEventAccess();
}

uint64_t switchblade_mac_ax_is_trusted(void) {
    if (switchblade_desktop_is_headless()) return 0;
    ax_probe_access(false);
    return atomic_load(&ax_trusted);
}

void ax_access_watch(SwitchbladeDesktop *d) {
    NSNotificationCenter *nc = NSNotificationCenter.defaultCenter;
    d->ax_active_obs = [nc addObserverForName:NSApplicationDidBecomeActiveNotification
                                      object:NSApp queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *note) {
        (void)note;
        ax_probe_access(true);
    }];
    // Deliver immediately even while deactivated: the launcher yields behind System Settings
    // and stays inactive, where the default coalescing behavior suspends delivery.
    SwitchbladeAxObserver *ax_obs = [[SwitchbladeAxObserver alloc] init];
    [NSDistributedNotificationCenter.defaultCenter
        addObserver:ax_obs
           selector:@selector(onAccessibilityChanged:)
               name:@"com.apple.accessibility.api"
             object:nil
        suspensionBehavior:NSNotificationSuspensionBehaviorDeliverImmediately];
    d->ax_change_obs = ax_obs;
    // Observe fast user switching before sampling the initial state so a transition
    // during startup cannot slip between the query and observer registration.
    uint64_t watch_gen = atomic_load(&ax_generation);
    NSNotificationCenter *wsnc = NSWorkspace.sharedWorkspace.notificationCenter;
    d->ws_session_resign_obs = [wsnc addObserverForName:NSWorkspaceSessionDidResignActiveNotification
                                                 object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *note) {
        (void)note;
        if (watch_gen == atomic_load(&ax_generation)) ax_set_on_console(false);
    }];
    d->ws_session_active_obs = [wsnc addObserverForName:NSWorkspaceSessionDidBecomeActiveNotification
                                                 object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *note) {
        (void)note;
        if (watch_gen == atomic_load(&ax_generation)) ax_set_on_console(true);
    }];
    ax_set_on_console(ax_query_on_console());
    ax_probe_access(true);
}

void ax_access_unwatch(SwitchbladeDesktop *d) {
    atomic_fetch_add(&ax_generation, 1);
    ax_wait_activity_gen++;
    ax_end_wait_activity();
    if (d->ax_active_obs) [NSNotificationCenter.defaultCenter removeObserver:d->ax_active_obs];
    if (d->ax_change_obs) [NSDistributedNotificationCenter.defaultCenter removeObserver:d->ax_change_obs];
    NSNotificationCenter *wsnc = NSWorkspace.sharedWorkspace.notificationCenter;
    if (d->ws_session_resign_obs) [wsnc removeObserver:d->ws_session_resign_obs];
    if (d->ws_session_active_obs) [wsnc removeObserver:d->ws_session_active_obs];
    d->ax_active_obs = d->ax_change_obs = nil;
    d->ws_session_resign_obs = d->ws_session_active_obs = nil;
    atomic_store(&ax_queued, false);
    atomic_store(&ax_trusted, false);
    atomic_store(&ax_on_console, false);
    atomic_store(&ax_next_probe, 0);
}

void ax_access_on_key(void) {
    ax_probe_access(true);
}

static void ax_prompt(void) {
    NSDictionary *opts = @{ (__bridge id)kAXTrustedCheckOptionPrompt: @YES };
    if (AXIsProcessTrustedWithOptions((__bridge CFDictionaryRef)opts)) {
        (void)CGRequestPostEventAccess();
    }
}

void ax_request_access(void) {
    if ([NSThread isMainThread]) ax_begin_wait_activity();
    else dispatch_async(dispatch_get_main_queue(), ^{ ax_begin_wait_activity(); });
    // A prompt can wait for the user. Keep the status queue free to observe
    // the grant even if the posting request is still pending.
    uint64_t generation = atomic_load(&ax_generation);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        if (generation != atomic_load(&ax_generation)) return;
        @autoreleasepool { ax_prompt(); }
        if (generation == atomic_load(&ax_generation)) ax_probe_access(true);
    });
}
