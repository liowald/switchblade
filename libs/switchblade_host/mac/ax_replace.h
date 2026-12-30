// Replace only a pinned selection. The host calls this once after the model has
// finished. AX has no compare-and-swap, so keep the last check and the one write
// together. Choose a single transport before committing. Never retry a write.
#pragma once
#include "ax_selection.h"
#include <string.h>

typedef NS_ENUM(uint8_t, AxReplaceResult) {
    AxReplaceRefused = 0, AxReplacePending = 1, AxReplaceVerified = 2, AxReplaceUncertain = 3,
    AxReplaceCommitting = 4, // private: cancellation can no longer promise no write
    AxReplaceClipboardPending = 5,
};

// Only identifiers and the outcome survive the worker. All transitions under ax_mu.
typedef struct {
    uint64_t host, seq;
    AxReplaceResult result;
} AxReplaceTicket;

static inline bool ax_replace_matches(AxReplaceTicket ticket, uint64_t host, uint64_t seq) {
    return host && seq && ticket.host == host && ticket.seq == seq;
}

static inline bool ax_replace_reserve(AxReplaceTicket *ticket, uint64_t host, uint64_t seq) {
    if (!host || !seq || ax_replace_matches(*ticket, host, seq) ||
        ticket->result == AxReplacePending || ticket->result == AxReplaceCommitting) return false;
    *ticket = (AxReplaceTicket){host, seq, AxReplacePending};
    return true;
}

static inline bool ax_replace_claim(AxReplaceTicket *ticket, uint64_t host, uint64_t seq) {
    if (!ax_replace_matches(*ticket, host, seq) || ticket->result != AxReplacePending) return false;
    ticket->result = AxReplaceCommitting;
    return true;
}

static inline bool ax_replace_cancel(AxReplaceTicket *ticket, uint64_t host, uint64_t seq) {
    if (!ax_replace_matches(*ticket, host, seq) || ticket->result != AxReplacePending) return false;
    ticket->result = AxReplaceRefused;
    return true;
}

static inline bool ax_replace_finish(AxReplaceTicket *ticket, uint64_t host, uint64_t seq, AxReplaceResult result) {
    if (!ax_replace_matches(*ticket, host, seq)) return false;
    if (ticket->result == AxReplacePending && result != AxReplaceRefused) return false;
    if (ticket->result != AxReplacePending && ticket->result != AxReplaceCommitting) return false;
    ticket->result = result;
    return true;
}

static inline AxReplaceResult ax_replace_poll(AxReplaceTicket ticket, uint64_t host, uint64_t seq) {
    if (!ax_replace_matches(ticket, host, seq)) return AxReplaceRefused;
    return ticket.result == AxReplaceCommitting ? AxReplacePending : ticket.result;
}

static inline bool ax_replace_terminal(NSString *bundle, NSString *name) {
    if (!bundle.length) return true;
    NSString *lower = bundle.lowercaseString;
    if ([lower hasPrefix:@"dev.warp.warp"] || [lower hasPrefix:@"com.googlecode.iterm2"] ||
        [lower hasPrefix:@"com.mitchellh.ghostty"]) return true;
    NSString *leaf = [lower componentsSeparatedByString:@"."].lastObject, *display = name.lowercaseString;
    for (NSString *terminal in @[@"terminal", @"iterm", @"iterm2", @"ghostty", @"kitty", @"alacritty",
                                  @"wezterm", @"warp", @"hyper", @"tabby", @"rex", @"cmux", @"rio"]) {
        if ([leaf isEqual:terminal] || [display isEqual:terminal]) return true;
    }
    return false;
}

// A readable web document, marker-only selection, or cursor with a stale
// AXSelectedText value is not sufficient evidence of a writable exact range.
static inline bool ax_replace_source(SBAXSelection *pin, const uint8_t *src, uint64_t len) {
    return ax_can_replace_selection(pin) && pin.window && pin.editor && pin.field && !pin.documentFocus &&
           pin.range.location >= 0 && pin.range.length > 0 && src && len &&
           pin.bytes.length == len && !memcmp(pin.bytes.bytes, src, len);
}

// A paste-only field can expose a writable AXValue without implementing
// AXSelectedText writes. Check the capability, never read or set the whole value.
static inline bool ax_replace_writable(AxIsSettable query, id editor, bool allowValue) {
    bool writable = false;
    AXError err = query(editor, kAXSelectedTextAttribute, &writable);
    if (!err && writable) return true;
    if (!allowValue || (err && !ax_missing(err))) return false;
    return !query(editor, kAXValueAttribute, &writable) && writable;
}

static inline bool ax_replace_editor(AxRead read, SBAXSelection *pin) {
    NSString *role = nil;
    id focused = nil, window = nil, enabled = nil;
    if (ax_role(read, pin.editor, &role) != AxReady || !ax_field(role)) return false;
    AXError err = read(pin.editor, kAXEnabledAttribute, nil, &enabled);
    if (!ax_missing(err) && (err || ![enabled isEqual:@YES])) return false;
    return !read(pin.editor, kAXWindowAttribute, nil, &window) && ax_equal(window, pin.window) &&
           !read(pin.editor, kAXFocusedAttribute, nil, &focused) && [focused isEqual:@YES];
}

// The main queue can run after a different field in the same process took focus.
// Revalidate the pinned element and bytes again immediately before posting.
static inline bool ax_replace_still_selected(AxRead read, SBAXSelection *pin) {
    if (!ax_replace_editor(read, pin) || !pin.field || pin.documentFocus || pin.selectionOwner) return false;
    SBAXSelection *sample = [SBAXSelection new];
    sample.field = true;
    sample.window = pin.window;
    sample.editor = pin.editor;
    if (ax_read_node_selection(read, nil, sample, pin.bytes.length) != AxReady || !ax_same_selection(pin, sample))
        return false;
    // AXStringForRange reads the old span even if the user has selected
    // something else. Confirm the live focus and range after the byte read.
    CFRange current;
    return ax_replace_editor(read, pin) && ax_selection_position(read, pin.editor, &current, NULL) == AxReady &&
           current.location == pin.range.location && current.length == pin.range.length;
}

// If one string is a prefix of the other, just moving the caret can make an
// unchanged field look correct. Check the length delta without reading AXValue.
static inline CFIndex ax_replace_field_length(AxRead read, SBAXSelection *pin) {
    id count = nil;
    if (read(pin.editor, kAXNumberOfCharactersAttribute, nil, &count) ||
        ![count isKindOfClass:NSNumber.class]) return -1;
    return [count integerValue];
}

static inline CFIndex ax_replace_expected_length(AxRead read, SBAXSelection *pin, NSString *answer) {
    if (pin.range.length == (CFIndex)answer.length) return 0;
    NSData *dest = [answer dataUsingEncoding:NSUTF8StringEncoding];
    if (memcmp(pin.bytes.bytes, dest.bytes, MIN(pin.bytes.length, dest.length))) return 0;
    CFIndex before = ax_replace_field_length(read, pin);
    if (before < pin.range.length || before - pin.range.length < pin.range.location ||
        before - pin.range.length > LONG_MAX - (CFIndex)answer.length) return -1;
    return before - pin.range.length + (CFIndex)answer.length;
}

// A successful setter alone is insufficient: some editors silently ignore it.
// Only inspect the inserted span and only if its caret/selection agrees.
static inline bool ax_replace_readback(AxRead read, SBAXSelection *pin, NSString *answer) {
    id actual = nil;
    CFRange caret, inserted = CFRangeMake(pin.range.location, (CFIndex)answer.length);
    if (ax_selection_position(read, pin.editor, &caret, NULL) != AxReady) return false;
    if (!(caret.location == inserted.location + inserted.length && !caret.length) &&
        !(caret.location == inserted.location && caret.length == inserted.length)) return false;
    id range = CFBridgingRelease(AXValueCreate(kAXValueCFRangeType, &inserted));
    if (!range) return false;
    AXError result = read(pin.editor, kAXStringForRangeParameterizedAttribute, range, &actual);
    if (ax_missing(result)) {
        result = read(pin.editor, kAXAttributedStringForRangeParameterizedAttribute, range, &actual);
        if ([actual isKindOfClass:NSAttributedString.class]) actual = [actual string];
    }
    if (result) return false;
    return [actual isKindOfClass:NSString.class] && [actual isEqualToString:answer];
}

// The injected boundary lets the fixtures move focus or revoke the grant
// between any two operations without touching another process.
static inline bool ax_replace_ready(
    SBAXSelection *pin, NSString *answer, AxRead read, bool (^valid)(void),
    bool (^settable)(id), SBAXSelection *(^sample)(void)) {
    if (!ax_can_replace_selection(pin) || !answer.length || pin.range.location < 0 || pin.range.location > LONG_MAX - (CFIndex)answer.length ||
        !valid() || !ax_replace_editor(read, pin) || !settable(pin.editor)) return false;
    SBAXSelection *current = sample();
    return ax_can_replace_selection(current) && current.field && ax_same_selection(pin, current) && valid();
}

// Renderer-backed editors may expose the previous selection for several frames.
// Only reads may repeat. Stop as soon as the original target is no longer valid.
static inline AxReplaceResult ax_replace_confirm(
    SBAXSelection *pin, NSString *answer, CFIndex expectedLength, AxRead read,
    bool (^valid)(void), bool (^pause)(unsigned)) {
    const unsigned delays[] = {12, 24, 48, 80, 120, 160};
    for (unsigned i = 0; valid() && ax_replace_editor(read, pin); ++i) {
        if (ax_replace_readback(read, pin, answer) &&
            (!expectedLength || ax_replace_field_length(read, pin) == expectedLength) && valid()) return AxReplaceVerified;
        if (!pause || i == sizeof(delays) / sizeof(*delays) || !valid() || !pause(delays[i])) break;
    }
    return AxReplaceUncertain;
}

static inline AxReplaceResult ax_replace_once(
    SBAXSelection *pin, NSString *answer, AxRead read, bool (^valid)(void),
    bool (^settable)(id), SBAXSelection *(^sample)(void), bool (^claim)(void),
    AXError (^write)(id, CFStringRef, NSString *), bool (^pause)(unsigned)) {
    if (!ax_replace_ready(pin, answer, read, valid, settable, sample)) return AxReplaceRefused;
    CFIndex expectedLength = ax_replace_expected_length(read, pin, answer);
    if (expectedLength < 0 || !valid() || !ax_replace_still_selected(read, pin) || !valid() || !claim())
        return AxReplaceRefused;
    AXError error = write(pin.editor, kAXSelectedTextAttribute, answer);
    if (error == kAXErrorAttributeUnsupported || error == kAXErrorAPIDisabled ||
        error == kAXErrorInvalidUIElement) return AxReplaceRefused;
    if (error != kAXErrorSuccess) return AxReplaceUncertain;
    return ax_replace_confirm(pin, answer, expectedLength, read, valid, pause);
}
