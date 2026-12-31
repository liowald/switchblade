// clang -fobjc-arc -Wall -Wextra -Werror -framework Cocoa -framework ApplicationServices \
//   tests/ax_edit_paste_mac.m -o .build/test-ax-paste && .build/test-ax-paste
// Uses a private, uniquely named pasteboard. Never posts an event or opens a window.
#import "../libs/switchblade_host/mac/ax_edit_paste.h"
#import "../libs/switchblade_host/mac/ax_replace.h"
#include <assert.h>

@implementation SBAXSelection
@end

// Fail a restore after the initial clearing of a real, private pasteboard.
@interface RejectOneRestore : NSObject
@property(nonatomic, strong) NSPasteboard *board;
@property(nonatomic) bool reject;
@end
@implementation RejectOneRestore
- (id)forwardingTargetForSelector:(SEL)sel { (void)sel; return self.board; }
- (BOOL)writeObjects:(NSArray *)objects {
    if (!self.reject) return [self.board writeObjects:objects];
    self.reject = false;
    return NO;
}
@end

static NSString *const original = @"teh 🦊\nnext line";
static NSString *const answer = @"the 🦊\nNext line.";

// AppKit can fail a subsequent types read even when the generation is unchanged.
@interface ReadOnceItem : NSObject
@property(nonatomic, copy) NSArray<NSPasteboardType> *firstTypes;
@property(nonatomic) unsigned typeReads, dataReads;
@end
@implementation ReadOnceItem
- (NSArray<NSPasteboardType> *)types {
    return ++_typeReads == 1 ? self.firstTypes : nil;
}
- (NSData *)dataForType:(NSPasteboardType)type {
    ++_dataReads;
    assert([type isEqual:NSPasteboardTypeString]);
    return [@"unrelated" dataUsingEncoding:NSUTF8StringEncoding];
}
@end

static void snapshot_read_errors(void) {
    ReadOnceItem *first = [ReadOnceItem new];
    first.firstTypes = @[NSPasteboardTypeString];
    NSArray *copy = ax_paste_copy(@[(NSPasteboardItem *)first], 32);
    assert(copy.count == 1 && [[copy[0] stringForType:NSPasteboardTypeString] isEqual:@"unrelated"]);
    assert(first.typeReads == 1 && first.dataReads == 1);
    // Preflight every item before requesting any data.
    for (NSArray *types in @[@[], @[@"org.nspasteboard.ConcealedType"], @[@"com.apple.pasteboard.promised-file-url"]]) {
        first.typeReads = first.dataReads = 0;
        ReadOnceItem *second = [ReadOnceItem new];
        second.firstTypes = types.count ? types : nil;
        NSArray *both = @[first, second];
        assert(!ax_paste_copy(both, 32));
        assert(first.dataReads == 0 && second.dataReads == 0);
    }
}

static void put(NSPasteboard *pb, NSString *text) {
    [pb clearContents];
    assert([pb setString:text forType:NSPasteboardTypeString]);
}

static void paste_case(NSPasteboard *pb, NSString *scenario) {
    put(pb, @"unrelated");
    __block NSInteger own = -1;
    __block int claims = 0, posts = 0;
    AxPasteCommit commit = ax_paste_prepare(pb, answer, ^(NSInteger cc) { own = cc; });
    assert(commit && own == -1);
    if ([scenario isEqual:@"before"]) put(pb, @"new");
    AxPasteRestore restore = commit(^bool{
        ++claims;
        if ([scenario isEqual:@"during"]) put(pb, @"new");
        return ![scenario isEqual:@"cancel"];
    }, ^bool{
        if ([scenario isEqual:@"dispatch"]) put(pb, @"new");
        return ![scenario isEqual:@"blur"];
    }, ^bool{
        ++posts;
        assert([[pb stringForType:NSPasteboardTypeString] isEqual:answer]);
        assert([pb.types containsObject:@"org.nspasteboard.ConcealedType"]);
        assert([pb.types containsObject:@"org.nspasteboard.TransientType"]);
        return ![scenario isEqual:@"failed"];
    });
    assert(claims == ![scenario isEqual:@"before"]);
    bool sent = [scenario isEqual:@"after"] || [scenario isEqual:@"success"];
    assert(!!restore == sent);
    assert(posts == (sent || [scenario isEqual:@"failed"]));
    if (sent) {
        assert(own == pb.changeCount);
        if ([scenario isEqual:@"after"]) {
            put(pb, @"new");
            NSInteger copied = pb.changeCount;
            assert(restore(AxPasteInspect) == AxPasteDone);
            assert(pb.changeCount == copied);
        }
        assert(restore(AxPasteVerified) == AxPasteDone);
        NSInteger end = pb.changeCount;
        assert(restore(AxPasteCheck) == AxPasteDone);
        assert(pb.changeCount == end);
        bool (^unexpected)(void) = ^bool{ assert(false); return true; };
        assert(!commit(unexpected, unexpected, unexpected));
    }
    bool copied = [@[@"before", @"during", @"dispatch", @"after"] containsObject:scenario];
    assert([[pb stringForType:NSPasteboardTypeString] isEqual:(copied ? @"new" : @"unrelated")]);
    if (copied) assert(own != pb.changeCount);
}

static void snapshot_cases(NSPasteboard *pb) {
    [pb clearContents];
    assert(ax_paste_snapshot(pb, 0));
    assert(!ax_paste_prepare(pb, @"", ^(NSInteger cc) { (void)cc; assert(false); }));
    NSPasteboardItem *first = [NSPasteboardItem new], *second = [NSPasteboardItem new];
    NSData *bytes = [NSData dataWithBytes:"\0x\xff" length:3];
    assert([first setString:@"one" forType:NSPasteboardTypeString]);
    assert([first setData:bytes forType:@"org.example.test"]);
    assert([second setString:@"two" forType:NSPasteboardTypeString]);
    assert(([pb writeObjects:@[first, second]]));
    assert(!ax_paste_snapshot(pb, 8));
    assert(ax_paste_snapshot(pb, 9).count == 2);
    AxPasteCommit commit = ax_paste_prepare(pb, answer, ^(NSInteger cc) { assert(cc == pb.changeCount); });
    assert(commit);
    AxPasteRestore restore = commit(^bool{ return true; }, ^bool{ return true; }, ^bool{ return true; });
    assert(restore);
    // Staging and inspecting types are not a receipt. Nor is a bystander
    // reading the text without the expected edit in the target application.
    assert(pb.types.count && restore(AxPasteVerified) == AxPasteUnread);
    assert([[pb stringForType:NSPasteboardTypeString] isEqual:answer]);
    assert(restore(AxPasteCheck) == AxPasteUnconfirmed);
    assert(restore(AxPasteVerified) == AxPasteDone);
    NSArray<NSPasteboardItem *> *items = pb.pasteboardItems;
    assert(items.count == 2 && [[items[0] dataForType:@"org.example.test"] isEqual:bytes]);
    assert([[items[0] stringForType:NSPasteboardTypeString] isEqual:@"one"]);
    assert([[items[1] stringForType:NSPasteboardTypeString] isEqual:@"two"]);
    for (NSString *marker in @[@"org.nspasteboard.ConcealedType", @"org.nspasteboard.TransientType",
                               @"com.agilebits.onepassword.secret", @"com.apple.pasteboard.promised-file-url"]) {
        put(pb, @"protected");
        assert([pb setString:@"" forType:marker]);
        NSInteger before = pb.changeCount;
        assert(!ax_paste_prepare(pb, answer, ^(NSInteger cc) { (void)cc; assert(false); }));
        assert(pb.changeCount == before);
    }
}

static id position(CFIndex start, CFIndex length) {
    CFRange r = CFRangeMake(start, length);
    return CFBridgingRelease(AXValueCreate(kAXValueCFRangeType, &r));
}

static void rejected_restore(NSPasteboard *pb, bool userCopied) {
    RejectOneRestore *proxy = [RejectOneRestore new];
    proxy.board = pb;
    put(pb, @"precious");
    AxPasteCommit commit = ax_paste_prepare((NSPasteboard *)proxy, answer, ^(NSInteger cc) { assert(cc == pb.changeCount); });
    assert(commit);
    bool (^yes)(void) = ^bool{ return true; };
    AxPasteRestore restore = commit(yes, yes, yes);
    assert(restore && [[pb stringForType:NSPasteboardTypeString] isEqual:answer]);
    proxy.reject = true;
    assert(restore(AxPasteVerified) == AxPasteRestoreFailed);
    assert(restore(AxPasteInspect) == AxPasteRestoreFailed);
    if (userCopied) put(pb, @"new");
    assert(restore(AxPasteUserConfirmed) == AxPasteDone);
    assert([[pb stringForType:NSPasteboardTypeString] isEqual:(userCopied ? @"new" : @"precious")]);
}

static void final_selection_checks(void) {
    SBAXSelection *pin = [SBAXSelection new];
    pin.field = true;
    pin.editor = @"field";
    pin.window = @"window";
    pin.bytes = [@"hello hello" dataUsingEncoding:NSUTF8StringEncoding];
    pin.range = CFRangeMake(0, 11);
    NSMutableDictionary *attrs = [@{@"AXWindow":pin.window, @"AXRole":@"AXTextArea", @"AXFocused":@YES,
                                   @"AXSelectedTextRange":position(0,11), @"AXSelectedText":@"hello hello",
                                   @"AXNumberOfCharacters":@11} mutableCopy];
    AxRead read = ^AXError(id node, CFStringRef attr, id param, id *value) {
        assert([node isEqual:pin.editor]);
        if (param) {
            assert(CFEqual(attr, kAXStringForRangeParameterizedAttribute) && ax_equal(param, position(0, 5)));
            *value = @"hello";
        } else *value = attrs[(__bridge NSString *)attr];
        return *value ? kAXErrorSuccess : kAXErrorAttributeUnsupported;
    };
    assert(ax_replace_still_selected(read, pin));
    NSDictionary *drift = @{@"AXWindow":@"other", @"AXFocused":@NO, @"AXSubrole":@"AXSecureTextField",
                            @"AXSelectedTextRange":position(1,11), @"AXSelectedText":@"other words"};
    for (NSString *key in drift) {
        id prior = attrs[key];
        attrs[key] = drift[key];
        assert(!ax_replace_still_selected(read, pin));
        attrs[key] = prior;
    }
    CFIndex expected = ax_replace_expected_length(read, pin, @"hello");
    assert(expected == 5);
    attrs[@"AXSelectedTextRange"] = position(5,0);
    bool (^valid)(void) = ^bool{ return true; };
    assert(ax_replace_confirm(pin, @"hello", expected, read, valid, nil) == AxReplaceUncertain);
    attrs[@"AXNumberOfCharacters"] = @5;
    assert(ax_replace_confirm(pin, @"hello", expected, read, valid, nil) == AxReplaceVerified);
    [attrs removeObjectForKey:@"AXNumberOfCharacters"];
    assert(ax_replace_expected_length(read, pin, @"hello") < 0);
}

// A synthetic asynchronous composer exposes its stale selection twice. The
// answer contains a newline and a surrogate pair. Check UTF-16 offsets and
// prove the surrounding text survives a single targeted write.
static void editor_case(NSPasteboard *pb, NSString *scenario, AxReplaceResult expected) {
    SBAXSelection *pin = [SBAXSelection new];
    pin.field = true;
    pin.editor = @"editor";
    pin.window = @"window";
    pin.bytes = [original dataUsingEncoding:NSUTF8StringEncoding];
    pin.range = CFRangeMake(4, original.length);
    NSMutableString *doc = [NSMutableString stringWithFormat:@"pre %@ post", original];
    __block bool focused = true;
    __block int posts = 0, waits = 0;
    AxRead read = ^AXError(id node, CFStringRef attr, id param, id *value) {
        assert([node isEqual:pin.editor]);
        NSString *name = (__bridge NSString *)attr;
        if ([name isEqual:@"AXRole"]) *value = @"AXTextArea";
        else if ([name isEqual:@"AXSubrole"] || [name isEqual:@"AXSelectedTextRanges"]) return kAXErrorAttributeUnsupported;
        else if ([name isEqual:@"AXEnabled"]) *value = @YES;
        else if ([name isEqual:@"AXWindow"]) *value = pin.window;
        else if ([name isEqual:@"AXFocused"]) *value = @(focused);
        else if ([name isEqual:@"AXSelectedTextRange"]) {
            *value = waits < 2 ? position(4, original.length) : position(4 + answer.length, 0);
        } else {
            assert(ax_equal(param, position(4, answer.length)));
            *value = [doc substringWithRange:NSMakeRange(4, answer.length)];
            if ([scenario isEqual:@"rich"]) {
                if ([name isEqual:@"AXStringForRange"]) return kAXErrorParameterizedAttributeUnsupported;
                assert([name isEqual:@"AXAttributedStringForRange"]);
                *value = [[NSAttributedString alloc] initWithString:*value];
            } else assert([name isEqual:@"AXStringForRange"]);
        }
        return kAXErrorSuccess;
    };
    put(pb, @"unrelated");
    AxPasteCommit commit = ax_paste_prepare(pb, answer, ^(NSInteger cc) { assert(cc == pb.changeCount); });
    assert(commit);
    bool (^valid)(void) = ^bool{ return focused; };
    __block AxReplaceTicket ticket = {0};
    assert(ax_replace_reserve(&ticket, 5, 8));
    assert(ax_replace_ready(pin, answer, read, valid, ^bool(id node){ return [node isEqual:pin.editor]; },
                            ^SBAXSelection *{ return pin; }));
    AxPasteRestore restore = commit(^bool{ return ax_replace_claim(&ticket, 5, 8); }, valid, ^bool{
        assert(++posts == 1);
        return true;
    });
    assert(restore && !ax_replace_claim(&ticket, 5, 8));
    AxReplaceResult result = ax_replace_confirm(pin, answer, 0, read, valid, ^bool(unsigned ms) {
        assert(ms > 0);
        if (++waits == 2 && expected == AxReplaceVerified)
            [doc replaceCharactersInRange:NSMakeRange(4, original.length) withString:[pb stringForType:NSPasteboardTypeString]];
        if ([scenario isEqual:@"moved"]) focused = false;
        return true;
    });
    if (result == AxReplaceVerified) {
        assert(restore(AxPasteVerified) == AxPasteDone);
    } else {
        // No timer or tear-down can put the old clipboard under a queued key.
        assert(restore(AxPasteCheck) == AxPasteUnread);
        assert(restore(AxPasteInspect) == AxPasteUnread);
        assert([[pb stringForType:NSPasteboardTypeString] isEqual:answer]);
        assert(restore(AxPasteCheck) == AxPasteUnconfirmed);
        assert(restore(AxPasteUserConfirmed) == AxPasteDone);
    }
    assert([[pb stringForType:NSPasteboardTypeString] isEqual:@"unrelated"]);
    assert(posts == 1 && waits <= 6 && result == expected);
    assert(ax_replace_finish(&ticket, 5, 8, result));
    assert(([doc isEqual:[NSString stringWithFormat:@"pre %@ post", expected == AxReplaceVerified ? answer : original]]));
}

// Use real AppKit text and setters. Supply the window and focus links that a
// detached view lacks, and exercise both plain and attributed range readers.
static void native_editor(bool rich, bool appFocus) {
    NSTextView *view = [[NSTextView alloc] initWithFrame:NSMakeRect(0, 0, 480, 180)];
    view.richText = rich;
    NSString *prefix = @"Keep 🥝. ", *suffix = @" End.";
    view.string = [NSString stringWithFormat:@"%@%@%@", prefix, original, suffix];
    view.selectedRange = NSMakeRange(prefix.length, original.length);
    id<NSAccessibility> ax = (id<NSAccessibility>)view;
    __block int richReads = 0;
    AxRead read = ^AXError(id node, CFStringRef attr, id param, id *out) {
        *out = nil;
        if ([node isEqual:@"app"]) {
            if (CFEqual(attr, kAXFocusedWindowAttribute)) *out = @"fixture";
            else if (CFEqual(attr, kAXFocusedUIElementAttribute)) *out = view;
            else return kAXErrorAttributeUnsupported;
            return kAXErrorSuccess;
        }
        assert(node == view && !CFEqual(attr, kAXValueAttribute));
        if (CFEqual(attr, kAXRoleAttribute)) *out = ax.accessibilityRole;
        else if (CFEqual(attr, kAXWindowAttribute)) *out = @"fixture";
        else if (appFocus && CFEqual(attr, kAXFocusedAttribute)) return kAXErrorAttributeUnsupported;
        else if (CFEqual(attr, kAXFocusedAttribute)) *out = @YES;
        // NSTextView does not publish AXEnabled. Its accessibilityEnabled
        // scalar defaults to false even for a writable view.
        else if (CFEqual(attr, kAXEnabledAttribute)) return kAXErrorAttributeUnsupported;
        else if (CFEqual(attr, kAXSelectedTextAttribute)) *out = ax.accessibilitySelectedText;
        else if (CFEqual(attr, kAXSelectedTextRangeAttribute)) {
            NSRange r = ax.accessibilitySelectedTextRange;
            *out = position(r.location, r.length);
        } else if (CFEqual(attr, kAXStringForRangeParameterizedAttribute)) {
            assert(ax_equal(param, position(prefix.length, answer.length)));
            if (!appFocus) *out = [ax accessibilityStringForRange:NSMakeRange(prefix.length, answer.length)];
        } else if (CFEqual(attr, kAXAttributedStringForRangeParameterizedAttribute)) {
            assert(appFocus && ax_equal(param, position(prefix.length, answer.length)));
            *out = [ax accessibilityAttributedStringForRange:NSMakeRange(prefix.length, answer.length)];
            ++richReads;
        } else return kAXErrorAttributeUnsupported;
        return kAXErrorSuccess;
    };
    SBAXSelection *(^capture)(void) = ^SBAXSelection *{
        SBAXSelection *s = nil;
        AxProbe probe = {0};
        assert(ax_capture_selection(read, nil, @"app", nil, 1024, nil, ^bool(unsigned ms) {
            return ms == 12;
        }, &probe, &s) == AxReady);
        return s;
    };
    SBAXSelection *pin = capture();
    assert([pin.bytes isEqual:[original dataUsingEncoding:NSUTF8StringEncoding]]);
    __block int writes = 0;
    AxReplaceResult result = ax_replace_once(pin, answer, read, ^bool{ return !view.window; }, ^bool(id editor) {
        return [editor isAccessibilitySelectorAllowed:@selector(setAccessibilitySelectedText:)];
    }, capture, ^bool{ return true; }, ^AXError(id node, CFStringRef attr, NSString *value) {
        assert(node == view && CFEqual(attr, kAXSelectedTextAttribute) && ++writes == 1);
        [ax setAccessibilitySelectedText:value];
        return kAXErrorSuccess;
    }, nil);
    assert(result == AxReplaceVerified && writes == 1 && !view.window && richReads == appFocus);
    assert(([view.string isEqual:[NSString stringWithFormat:@"%@%@%@", prefix, answer, suffix]]));
}

static void range_read_drift(void) {
    SBAXSelection *pin = [SBAXSelection new];
    pin.field = true;
    pin.window = @"window";
    pin.editor = @"control";
    pin.range = CFRangeMake(2, 3);
    pin.bytes = [@"teh" dataUsingEncoding:NSUTF8StringEncoding];
    for (NSString *move in @[@"none", @"range", @"focus", @"secure"]) {
        NSMutableDictionary *attrs = [@{@"AXRole":@"AXTextArea", @"AXFocused":@YES,
                                       @"AXWindow":pin.window, @"AXSelectedTextRange":position(2, 3)} mutableCopy];
        __block int reads = 0;
        AxRead read = ^AXError(id node, CFStringRef attr, id param, id *out) {
            assert(node == pin.editor && !CFEqual(attr, kAXValueAttribute));
            if (param) {
                assert(CFEqual(attr, kAXStringForRangeParameterizedAttribute) && ax_equal(param, position(2, 3)));
                if ([move isEqual:@"range"]) attrs[@"AXSelectedTextRange"] = position(7, 3);
                if ([move isEqual:@"focus"]) attrs[@"AXFocused"] = @NO;
                if ([move isEqual:@"secure"]) attrs[@"AXSubrole"] = @"AXSecureTextField";
                ++reads;
                *out = @"teh";
            } else *out = attrs[(__bridge NSString *)attr];
            return *out ? kAXErrorSuccess : kAXErrorAttributeUnsupported;
        };
        assert(ax_replace_still_selected(read, pin) == [move isEqual:@"none"]);
        assert(reads == 1);
    }
}

static void route_checks(void) {
    NSString *browser = @"org.example.Browser", *editor = @"org.example.Editor";
    NSDictionary *prefs = @{@"SelectionEditPasteBundleIDs": @[browser],
                            @"SelectionEditPasteAsTextBundleIDs": @[editor]};
    assert(ax_edit_method(nil, browser) == AxEditSelectedText);
    assert(ax_edit_method(prefs, @"org.example.Browser.other") == AxEditSelectedText);
    assert(ax_edit_method(prefs, browser) == AxEditPaste);
    assert(ax_edit_method(prefs, editor) == AxEditPasteAsText);
    assert(ax_edit_flags(AxEditPaste) == kCGEventFlagMaskCommand);
    assert(ax_edit_flags(AxEditPasteAsText) == (kCGEventFlagMaskCommand | kCGEventFlagMaskShift));
    assert(!ax_edit_flags(AxEditSelectedText) && !ax_edit_flags(AxEditInvalid));
    NSMutableDictionary *conflict = prefs.mutableCopy;
    conflict[@"SelectionEditPasteBundleIDs"] = @[editor, @"com.apple.passwords"];
    assert(ax_edit_method(conflict, editor) == AxEditInvalid);
    assert(ax_edit_method(conflict, @"com.apple.passwords") == AxEditInvalid);
    assert(ax_edit_method(conflict, nil) == AxEditInvalid);
    __block AXError status = kAXErrorAttributeUnsupported;
    __block bool writable = true;
    AxIsSettable caps = ^AXError(id node, CFStringRef attr, bool *yes) {
        assert([node isEqual:browser]);
        if (CFEqual(attr, kAXSelectedTextAttribute)) { *yes = false; return status; }
        assert(CFEqual(attr, kAXValueAttribute));
        *yes = writable;
        return kAXErrorSuccess;
    };
    assert(!ax_replace_writable(caps, browser, false));
    assert(ax_replace_writable(caps, browser, true));
    status = kAXErrorCannotComplete;
    assert(!ax_replace_writable(caps, browser, true));
    status = kAXErrorSuccess;
    writable = false;
    assert(!ax_replace_writable(caps, browser, true));
}

int main(void) {
    @autoreleasepool {
        [NSApplication.sharedApplication setActivationPolicy:NSApplicationActivationPolicyProhibited];
        native_editor(false, false);
        native_editor(true, false);
        native_editor(false, true);
        native_editor(true, true);
        NSPasteboard *pb = [NSPasteboard pasteboardWithUniqueName];
        NSString *bundle = @"org.example.Editor";
        assert(ax_paste_opted_in(@[bundle], bundle));
        assert(!ax_paste_opted_in(nil, bundle) && !ax_paste_opted_in(bundle, bundle));
        assert(!ax_paste_opted_in(@[bundle], @"org.example.Editor.other"));
        assert(!ax_paste_opted_in(@[@"*"], bundle));
        range_read_drift();
        route_checks();
        snapshot_read_errors();
        snapshot_cases(pb);
        rejected_restore(pb, false);
        rejected_restore(pb, true);
        final_selection_checks();
        for (NSString *s in @[@"before", @"during", @"dispatch", @"cancel", @"blur", @"failed", @"after", @"success"])
            paste_case(pb, s);
        editor_case(pb, @"delayed", AxReplaceVerified);
        editor_case(pb, @"rich", AxReplaceVerified);
        editor_case(pb, @"ignored", AxReplaceUncertain);
        editor_case(pb, @"moved", AxReplaceUncertain);
        [pb releaseGlobally];
        puts("AX edit paste: isolated clipboard, single write, delayed renderer and changed focus PASS");
    }
}
