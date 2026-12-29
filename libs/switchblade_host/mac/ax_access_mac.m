// Accessibility status is shared by onboarding, Settings and the input hooks.
// Only explicit paste/expansion operations also require Quartz posting access.
#include "desktop_internal.h"

static _Atomic bool ax_trusted;
static _Atomic uint64_t ax_next_probe;
static _Atomic uint64_t ax_generation;
static _Atomic bool ax_queued;

static dispatch_queue_t ax_access_queue(void) {
    static dispatch_queue_t queue;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        queue = g2_serial_queue("com.anomaly.switchblade.ax-access", QOS_CLASS_USER_INITIATED);
    });
    return queue;
}

// Resolve the desktop only on main. A late TCC reply must not wake a replaced panel.
static void ax_probe_access(bool force) {
    uint64_t host = atomic_load(&g_active_host);
    if (!host) return;
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    uint64_t next = atomic_load(&ax_next_probe);
    if (!force && now < next) return;
    if (!atomic_compare_exchange_strong(&ax_next_probe, &next, now + 500 * NSEC_PER_MSEC)) return;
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
            switchblade_summon_keys_on_trust(trusted);
            (void)blood_ui_post_event(host, SWITCHBLADE_EV_TICK, 0, SWITCHBLADE_TICK_AX_CHANGED, 0);
        });
    });
}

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
    d->ax_change_obs = [NSDistributedNotificationCenter.defaultCenter
        addObserverForName:@"com.apple.accessibility.api" object:nil queue:NSOperationQueue.mainQueue
        usingBlock:^(NSNotification *note) {
            (void)note;
            // The notification can precede the new trust value.
            uint64_t generation = atomic_load(&ax_generation);
            ax_probe_access(true);
            for (int i = 0; i < 2; i++) {
                int64_t delay = (i ? 500 : 150) * NSEC_PER_MSEC;
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delay), dispatch_get_main_queue(), ^{
                    if (generation == atomic_load(&ax_generation)) ax_probe_access(true);
                });
            }
        }];
    ax_probe_access(true);
}

void ax_access_unwatch(SwitchbladeDesktop *d) {
    atomic_fetch_add(&ax_generation, 1);
    [NSNotificationCenter.defaultCenter removeObserver:d->ax_active_obs];
    [NSDistributedNotificationCenter.defaultCenter removeObserver:d->ax_change_obs];
    d->ax_active_obs = d->ax_change_obs = nil;
    atomic_store(&ax_queued, false);
    atomic_store(&ax_trusted, false);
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
    // A prompt can wait for the user. Keep the status queue free to observe
    // the grant even if the posting request is still pending.
    uint64_t generation = atomic_load(&ax_generation);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        if (generation != atomic_load(&ax_generation)) return;
        @autoreleasepool { ax_prompt(); }
        if (generation == atomic_load(&ax_generation)) ax_probe_access(true);
    });
}
