#pragma once
#include "ax_replace.h"
#include "ax_edit_paste.h"

// Included once by desktop_ax_mac.m beside the existing serial AX capture.
static AxReplaceTicket g_ax_replace;
static void ax_replace_reset(void) { g_ax_replace = (AxReplaceTicket){0}; }

// macOS already snapshots the frontmost app as the nonactivating panel opens.
uint64_t switchblade_mac_ai_selection_handoff(uint64_t host, uint64_t anchor) {
    (void)host; (void)anchor;
    return 0;
}

// Native AX captures already pin the editor, window and selected range.
uint64_t switchblade_mac_ai_edit_capture(uint64_t host) {
    return switchblade_mac_ai_capture_selection(host);
}

uint64_t switchblade_mac_ai_edit_context(uint64_t host, uint8_t *buf, uint64_t cap) {
    return switchblade_mac_ax_read_context(host, buf, cap);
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

static void ax_replace_complete(SwitchbladeDesktop *d, uint64_t host, uint64_t seq, AxReplaceResult result) {
    if (desktop_for(host) != d) return;
    pthread_mutex_lock(&d->ax_mu);
    bool wake = ax_replace_finish(&g_ax_replace, host, seq, result);
    if (wake) ax_replace_release_locked(d, seq);
    pthread_mutex_unlock(&d->ax_mu);
    if (wake) on_async_data_ready(d, SWITCHBLADE_MENU_CONTEXT_READY);
}

// Pasteboard ownership stays on main. Teardown drains the AX queue, so never
// wait synchronously for AppKit there. A new user copy always wins.
static AxPasteRestore g_edit_restore;
static bool g_edit_recovery;
static AxPasteEnd ax_edit_release(AxPasteProof proof) {
    AxPasteEnd state = g_edit_restore ? g_edit_restore(proof) : AxPasteDone;
    if (state == AxPasteDone) {
        g_edit_restore = nil;
        g_edit_recovery = false;
    }
    return state;
}

bool ax_edit_paste_busy(void) {
    // All Switchblade writers, including failed-paste copy fallbacks, must
    // respect Wait. Only the main thread can check or release the reservation.
    if (!NSThread.isMainThread) return true;
    return g_edit_restore && ax_edit_release(AxPasteInspect) != AxPasteDone;
}

// A stalled app may still have a paste in its event queue. Never restore the
// old clipboard on a timer or at shutdown without a receipt. Ask only on a
// subsequent summon or quit. No clipboard data is included in this prompt.
void ax_edit_paste_recover(bool quitting) {
    if (!quitting && !g_edit_recovery) return;
    AxPasteEnd state = ax_edit_release(AxPasteInspect);
    while (state != AxPasteDone) {
        NSAlert *alert = [NSAlert new];
        bool failed = state == AxPasteRestoreFailed;
        alert.messageText = failed ? @"Couldn’t restore your clipboard" : @"Check the editor before restoring your clipboard";
        alert.informativeText = failed ?
            @"Switchblade still has the previous clipboard in memory. Retry to restore it." :
            @"The editor hasn’t confirmed the paste. If it’s still busy, it could paste your previous clipboard when it responds.";
        [alert addButtonWithTitle:quitting ? @"Quit Without Restoring" : @"Wait"];
        [alert addButtonWithTitle:failed ? @"Retry Restore" : @"Restore Previous Clipboard"];
        if ([alert runModal] != NSAlertSecondButtonReturn) {
            if (quitting) { g_edit_restore = nil; g_edit_recovery = false; }
            return;
        }
        state = ax_edit_release(AxPasteUserConfirmed);
    }
}

static AxEditMethod ax_edit_preference(NSString *bundle) {
    NSString *domain = NSBundle.mainBundle.bundleIdentifier;
    NSDictionary *prefs = domain.length ? [NSUserDefaults.standardUserDefaults persistentDomainForName:domain] : nil;
    return ax_edit_method(prefs, bundle);
}

// Some fields expose the selected string only through AXStringForRange.
static AxRead ax_edit_reader(pid_t pid, double deadline, float timeout) {
    return ^AXError(id node, CFStringRef attr, id param, id *value) {
        *value = nil;
        AXUIElementRef el = od_live_el(node, pid, deadline, timeout);
        if (!el) return kAXErrorInvalidUIElement;
        CFTypeRef ref = NULL;
        AXError error = param ?
            AXUIElementCopyParameterizedAttributeValue(el, attr, (__bridge CFTypeRef)param, &ref) :
            AXUIElementCopyAttributeValue(el, attr, &ref);
        *value = CFBridgingRelease(ref);
        return error;
    };
}

static void ax_post_edit(SwitchbladeDesktop *d, uint64_t seq, NSRunningApplication *app, SBAXSelection *pin,
                         AxEditMethod method, AxPasteCommit paste, bool (^valid)(void), bool (^claim)(void),
                         double deadline, dispatch_block_t refresh, AxReplaceResult (^confirm)(void)) {
    uint64_t host = d->host;
    double freshUntil = fmin(deadline, NSProcessInfo.processInfo.systemUptime + 0.05);
    dispatch_async(dispatch_get_main_queue(), ^{
        if (desktop_for(host) != d) return;
        pid_t pid = app.processIdentifier;
        bool (^focused)(void) = ^bool{
            return !app.terminated && valid() && desktop_target_still_focused(pid);
        };
        bool (^current)(void) = ^bool{
            return focused() && NSProcessInfo.processInfo.systemUptime < freshUntil;
        };
        CGEventFlags flags = ax_edit_flags(method);
        if (flags && !ax_edit_paste_busy() && focused() && ax_can_post_events() &&
            ax_edit_preference(app.bundleIdentifier) == method) {
            CGKeyCode key = layout_cmd_keycode_for_char('v', kVK_ANSI_V);
            CGEventSourceRef src = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
            if (src) {
                // AppKit may have been busy since the worker sampled the field.
                // Before claiming the ticket or changing the board, allow one
                // fresh AX check against the original pin and clipboard generation.
                if (refresh && NSProcessInfo.processInfo.systemUptime >= freshUntil) {
                    CFRelease(src);
                    dispatch_async(ax_serial_queue(), refresh);
                    return;
                }
                __block bool posted = false;
                g_edit_restore = paste(^bool{ return current() && claim(); }, ^bool{
                    AxRead last = ax_edit_reader(pid, freshUntil, 0.01f);
                    AxIsSettable writable = ax_live_settable(pid, freshUntil, 0.01f);
                    return current() && ax_replace_writable(writable, pin.editor, method == AxEditPaste) &&
                           ax_replace_still_selected(last, pin) && current();
                }, ^bool{
                    posted = desktop_post_synth_key_to(pid, src, key, flags, NULL, 0);
                    return posted;
                });
                CFRelease(src);
                if (g_edit_restore && !posted) {
                    g_edit_recovery = true;
                    ax_replace_complete(d, host, seq, AxReplaceClipboardPending);
                    return;
                }
                if (g_edit_restore) {
                    AxPasteRestore owner = g_edit_restore;
                    dispatch_async(ax_serial_queue(), ^{
                        AxReplaceResult result = confirm();
                        dispatch_async(dispatch_get_main_queue(), ^{
                            AxPasteProof proof = result == AxReplaceVerified ? AxPasteVerified : AxPasteCheck;
                            bool pending = g_edit_restore == owner && ax_edit_release(proof) != AxPasteDone;
                            if (pending) g_edit_recovery = true;
                            ax_replace_complete(d, host, seq, pending ? AxReplaceClipboardPending : result);
                        });
                    });
                    return;
                }
            }
        }
        ax_replace_complete(d, host, seq, AxReplaceRefused);
    });
}

static AxReplaceResult ax_replace_live(SwitchbladeDesktop *d, uint64_t seq, pid_t pid,
                                        SBAXSelection *pin, NSString *answer, AxEditMethod method, AxPasteCommit paste,
                                        double deadline, dispatch_block_t refresh) {
    bool (^valid)(void) = ^bool{
        return desktop_current() == d && atomic_load(&g_active_host) == d->host &&
               switchblade_session_on_console() && !atomic_load(&d->visible) &&
               ax_validate_target(d, pid, seq) == AxReady;
    };
    if (!valid()) return AxReplaceRefused;
    NSRunningApplication *app = [NSRunningApplication runningApplicationWithProcessIdentifier:pid];
    if (!app || app.terminated || ax_replace_terminal(app.bundleIdentifier, app.localizedName) ||
        ax_is_password_manager_bundle(app.bundleIdentifier)) return AxReplaceRefused;
    if (NSProcessInfo.processInfo.systemUptime >= deadline) return AxReplaceRefused;
    AxRead read = ax_edit_reader(pid, deadline, 0.08f);
    AxIsSettable writable = ax_live_settable(pid, deadline, 0.08f);
    bool (^settable)(id) = ^bool(id editor) {
        return ax_replace_writable(writable, editor, method == AxEditPaste);
    };
    bool (^pause)(unsigned) = ^bool(unsigned ms) {
        if (NSProcessInfo.processInfo.systemUptime + ms / 1000.0 > deadline) return false;
        usleep(ms * 1000);
        return true;
    };
    SBAXSelection *(^sample)(void) = ^SBAXSelection *(void) {
        SBAXSelection *sample = nil;
        AxProbe probe = {0};
        return ax_sample(d, pid, seq, pin, &probe, &sample) == AxReady ? sample : nil;
    };
    bool (^claim)(void) = ^bool{
        pthread_mutex_lock(&d->ax_mu);
        bool current = ax_replace_current_locked(d, seq) && d->ax.status == AxReady &&
                       d->ax.pid == pid && d->ax.selection == (__bridge CFTypeRef)pin &&
                       ax_replace_claim(&g_ax_replace, d->host, seq);
        pthread_mutex_unlock(&d->ax_mu);
        return current;
    };
    if (paste) {
        if (!ax_replace_ready(pin, answer, read, valid, settable, sample)) return AxReplaceRefused;
        CFIndex expectedLength = ax_replace_expected_length(read, pin, answer);
        if (expectedLength < 0) return AxReplaceRefused;
        ax_post_edit(d, seq, app, pin, method, paste, valid, claim, deadline, refresh, ^AxReplaceResult{
            return ax_replace_confirm(pin, answer, expectedLength, read, valid, pause);
        });
        return AxReplacePending;
    }
    return ax_replace_once(pin, answer, read, valid, settable, sample, claim, ^AXError(id editor, CFStringRef attr, NSString *text) {
        AXUIElementRef el = od_live_el(editor, pid, deadline, 0.08f);
        if (!el || !valid()) return kAXErrorInvalidUIElement;
        return AXUIElementSetAttributeValue(el, attr, (__bridge CFTypeRef)text);
    }, pause);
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
    NSString *bundle = [NSString stringWithUTF8String:d->ax.bundle];
    bool queued = ax_replace_current_locked(d, seq) && d->ax.status == AxReady &&
                  ax_replace_source(pin, src, src_len) && ax_replace_reserve(&g_ax_replace, host, seq);
    pthread_mutex_unlock(&d->ax_mu);
    if (!queued) return AxReplaceRefused;
    AxPasteCommit paste = nil;
    AxEditMethod method = ax_edit_preference(bundle);
    if (method != AxEditSelectedText) {
        NSRunningApplication *app = [NSRunningApplication runningApplicationWithProcessIdentifier:pid];
        if (ax_edit_flags(method) && NSThread.isMainThread && !ax_edit_paste_busy() &&
            [app.bundleIdentifier isEqual:bundle] && !ax_replace_terminal(bundle, app.localizedName) &&
            (method != AxEditPasteAsText || ax_is_electron_app_url(app.bundleURL)) &&
            desktop_target_still_focused(pid) && ax_can_post_events()) {
            paste = ax_paste_prepare(NSPasteboard.generalPasteboard, answer, ^(NSInteger generation) {
                d->pb_last_change_count = generation;
            });
        }
        if (!paste) {
            ax_replace_complete(d, host, seq, AxReplaceRefused);
            return AxReplaceRefused;
        }
    }
    dispatch_async(ax_serial_queue(), ^{
        double deadline = NSProcessInfo.processInfo.systemUptime + (paste ? 1.5 : 1.0);
        void (^check)(dispatch_block_t) = ^(dispatch_block_t refresh) {
            @autoreleasepool {
                if (desktop_for(host) != d) return;
                AxReplaceResult result = ax_replace_live(d, seq, pid, pin, answer, method, paste, deadline, refresh);
                if (result != AxReplacePending) ax_replace_complete(d, host, seq, result);
            }
        };
        check(^{ check(nil); });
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
