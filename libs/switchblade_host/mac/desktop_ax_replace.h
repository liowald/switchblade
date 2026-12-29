#pragma once
#include "ax_replace.h"

// Included once by desktop_ax_mac.m beside the existing serial AX capture.
static AxReplaceTicket g_ax_replace;
static void ax_replace_reset(void) { g_ax_replace = (AxReplaceTicket){0}; }

// macOS already snapshots the frontmost app as the nonactivating panel opens.
uint64_t switchblade_mac_ai_selection_handoff(uint64_t host, uint64_t anchor) {
    (void)host; (void)anchor;
    return 0;
}

// A late ContextReady wake must not expose bytes from an already consumed
// command. An unrelated newer summon owns its own snapshot.
static void ax_replace_release_locked(SwitchbladeDesktop *d, uint64_t seq) {
    if (d->ax.seq != seq || !d->ax.command) return;
    d->ax.parent_seq = 0;
    d->ax.command = false;
    d->ax.status = AxChanged;
    if (d->ax.selection) CFRelease(d->ax.selection);
    d->ax.selection = NULL;
}

static bool ax_replace_current_locked(SwitchbladeDesktop *d, uint64_t seq) {
    return seq && d->ax.seq == seq && d->ax.command && !d->ax.displaced &&
           d->ax.pid > 0 && d->ax.pid != getpid() && !atomic_load(&d->visible) &&
           atomic_load(&g_active_host) == d->host && switchblade_session_on_console();
}

static AxReplaceResult ax_replace_live(SwitchbladeDesktop *d, uint64_t seq, pid_t pid,
                                        SBAXSelection *pin, NSString *answer) {
    bool (^valid)(void) = ^bool{
        return desktop_current() == d && atomic_load(&g_active_host) == d->host &&
               switchblade_session_on_console() && !atomic_load(&d->visible) &&
               ax_validate_target(d, pid, seq) == AxReady;
    };
    if (!valid()) return AxReplaceRefused;
    NSRunningApplication *app = [NSRunningApplication runningApplicationWithProcessIdentifier:pid];
    if (!app || app.terminated || ax_replace_terminal(app.bundleIdentifier, app.localizedName) ||
        ax_is_password_manager_bundle(app.bundleIdentifier)) return AxReplaceRefused;
    double deadline = NSProcessInfo.processInfo.systemUptime + 1.0;
    AxRead read = ^AXError(id node, CFStringRef attr, id param, id *value) {
        *value = nil;
        AXUIElementRef el = od_live_el(node, pid, deadline, 0.08f);
        if (!el) return kAXErrorInvalidUIElement;
        CFTypeRef ref = NULL;
        AXError error = param ?
            AXUIElementCopyParameterizedAttributeValue(el, attr, (__bridge CFTypeRef)param, &ref) :
            AXUIElementCopyAttributeValue(el, attr, &ref);
        *value = CFBridgingRelease(ref);
        return error;
    };
    return ax_replace_once(pin, answer, read, valid, ^bool(id editor) {
        return od_live_settable(pid, deadline, 0.08f)(editor, kAXSelectedTextAttribute);
    }, ^SBAXSelection *(void) {
        SBAXSelection *sample = nil;
        AxProbe probe = {0};
        return ax_sample(d, pid, seq, pin, &probe, &sample) == AxReady ? sample : nil;
    }, ^bool{
        pthread_mutex_lock(&d->ax_mu);
        bool current = ax_replace_current_locked(d, seq) && d->ax.status == AxReady &&
                       d->ax.pid == pid && d->ax.selection == (__bridge CFTypeRef)pin &&
                       ax_replace_claim(&g_ax_replace, d->host, seq);
        pthread_mutex_unlock(&d->ax_mu);
        return current;
    }, ^AXError(id editor, CFStringRef attr, NSString *text) {
        AXUIElementRef el = od_live_el(editor, pid, deadline, 0.08f);
        if (!el || !valid()) return kAXErrorInvalidUIElement;
        return AXUIElementSetAttributeValue(el, attr, (__bridge CFTypeRef)text);
    });
}

uint64_t switchblade_mac_ai_replace_selection(uint64_t host, uint64_t seq, const uint8_t *src,
                                              uint64_t src_len, const uint8_t *dst, uint64_t dst_len) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!host || !d || d->headless || !src || !dst || !src_len || !dst_len ||
        src_len > SWITCHBLADE_AX_SEL_CAP || dst_len > SWITCHBLADE_AX_SEL_CAP ||
        memchr(src, 0, src_len) || memchr(dst, 0, dst_len) ||
        (src_len == dst_len && !memcmp(src, dst, src_len))) return AxReplaceRefused;
    NSString *answer = g2_ns_from_utf8(dst, dst_len);
    if (!answer.length) return AxReplaceRefused;
    pthread_mutex_lock(&d->ax_mu);
    SBAXSelection *pin = (__bridge SBAXSelection *)d->ax.selection;
    pid_t pid = d->ax.pid;
    bool queued = ax_replace_current_locked(d, seq) && d->ax.status == AxReady &&
                  ax_replace_source(pin, src, src_len) && ax_replace_reserve(&g_ax_replace, host, seq);
    pthread_mutex_unlock(&d->ax_mu);
    if (!queued) return AxReplaceRefused;
    dispatch_async(ax_serial_queue(), ^{
        @autoreleasepool {
            if (desktop_current() != d) return;
            AxReplaceResult result = ax_replace_live(d, seq, pid, pin, answer);
            pthread_mutex_lock(&d->ax_mu);
            bool wake = ax_replace_finish(&g_ax_replace, host, seq, result);
            if (wake) ax_replace_release_locked(d, seq);
            pthread_mutex_unlock(&d->ax_mu);
            if (wake) on_async_data_ready(d, SWITCHBLADE_MENU_CONTEXT_READY);
        }
    });
    return AxReplacePending;
}

uint64_t switchblade_mac_ai_replace_status(uint64_t host, uint64_t seq) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!host || !d || d->headless) return AxReplaceRefused;
    pthread_mutex_lock(&d->ax_mu);
    AxReplaceResult result = ax_replace_poll(g_ax_replace, host, seq);
    pthread_mutex_unlock(&d->ax_mu);
    return result;
}

uint64_t switchblade_mac_ai_cancel_selection(uint64_t host, uint64_t seq) {
    SwitchbladeDesktop *d = desktop_for(host);
    if (!host || !seq || !d || d->headless) return 0;
    pthread_mutex_lock(&d->ax_mu);
    bool current = d->ax.seq == seq && d->ax.command;
    bool wake = current && ax_replace_cancel(&g_ax_replace, host, seq);
    bool cancel = current && (wake || !ax_replace_matches(g_ax_replace, host, seq));
    if (cancel) {
        ax_replace_release_locked(d, seq);
        d->ax.seq++; // Also invalidate any unfinished ax_capture_phase1 worker.
    }
    pthread_mutex_unlock(&d->ax_mu);
    if (wake) on_async_data_ready(d, SWITCHBLADE_MENU_CONTEXT_READY);
    return cancel;
}
