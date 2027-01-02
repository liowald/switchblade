// Included by ax_selection_mac.m. The AX provider may publish the inserted
// span only as selected text, or omit AXFocused on individual fields.
static void ax_receipt_case(NSString *scenario, AxReplaceResult expected, unsigned selectedReads) {
    NSString *answer = @"the 🦊";
    id before = range_at(4, 3), inserted = range_at(4, answer.length);
    id caret = range_at(4 + answer.length, 0);
    NSMutableDictionary *app = [@{@"AXFocusedWindow": @"window", @"AXFocusedUIElement": @"field"} mutableCopy];
    NSMutableDictionary *editor = [@{@"AXRole": @"AXTextArea", @"AXWindow": @"window",
                                      @"AXSelectedTextRange": before, @"AXSelectedText": @"teh"} mutableCopy];
    NSMutableDictionary *tree = [@{@"app": app, @"window": @{}, @"field": editor} mutableCopy];
    SBAXSelection *pin = capture(tree, nil, AxReady, false, nil);
    // An explicit false, timeout, or partial proof must never fall through to a write.
    if ([scenario isEqual:@"blur"]) editor[@"AXFocused"] = @NO;
    if ([scenario isEqual:@"other-window"]) app[@"AXFocusedWindow"] = @"other";
    if ([scenario isEqual:@"other-field"]) app[@"AXFocusedUIElement"] = @"other";
    if ([scenario isEqual:@"no-app-focus"]) [app removeObjectForKey:@"AXFocusedUIElement"];
    if ([scenario isEqual:@"no-window"]) [app removeObjectForKey:@"AXFocusedWindow"];
    if ([scenario isEqual:@"secure"]) editor[@"AXSubrole"] = @"AXSecureTextField";
    __block unsigned writes = 0, selected = 0, claims = 0, pauses = 0, positions = 0;
    __block bool valid = true;
    AxRead read = ^AXError(id node, CFStringRef attr, id param, id *out) {
        *out = nil;
        NSString *key = (__bridge NSString *)attr;
        assert(![key isEqual:@"AXValue"] && ![key isEqual:@"AXChildren"]);
        if ([node isEqual:@"app"]) {
            assert([key isEqual:@"AXFocusedWindow"] || [key isEqual:@"AXFocusedUIElement"]);
            if ([scenario isEqual:@"app-timeout"]) return kAXErrorCannotComplete;
            *out = app[key];
            return *out ? kAXErrorSuccess : kAXErrorAttributeUnsupported;
        }
        assert([node isEqual:@"field"]);
        if ([key isEqual:@"AXFocused"] && [scenario isEqual:@"focus-timeout"]) return kAXErrorCannotComplete;
        if ([key isEqual:@"AXFocused"] && [scenario isEqual:@"focus-empty"]) return kAXErrorNoValue;
        if ([key isEqual:@"AXSelectedTextRange"] && writes && ++positions == 2 && [scenario isEqual:@"invalid-during"])
            valid = false;
        if (param) {
            assert(writes == 1 && ax_equal(param, inserted));
            if ([scenario isEqual:@"nil-delayed"]) {
                if (pauses) *out = answer;
                return kAXErrorSuccess;
            }
            if ([key isEqual:@"AXStringForRange"]) {
                if ([scenario isEqual:@"nil-plain"]) return kAXErrorSuccess;
                if ([scenario isEqual:@"read-timeout"]) return kAXErrorCannotComplete;
                if ([scenario isEqual:@"conflict-then-missing"] && !pauses) { *out = @"wrong"; return kAXErrorSuccess; }
                if ([scenario isEqual:@"disagree"]) { *out = @"wrong"; return kAXErrorSuccess; }
                if ([scenario isEqual:@"range-drift"]) {
                    *out = answer;
                    editor[@"AXSelectedTextRange"] = caret;
                    return kAXErrorSuccess;
                }
            } else {
                assert([key isEqual:@"AXAttributedStringForRange"]);
                if ([scenario isEqual:@"nil-plain"]) {
                    *out = [[NSAttributedString alloc] initWithString:answer];
                    return kAXErrorSuccess;
                }
                if ([scenario isEqual:@"attr-disagree"]) { *out = @"wrong"; return kAXErrorSuccess; }
                if ([scenario isEqual:@"attr-timeout"]) return kAXErrorCannotComplete;
                if ([scenario isEqual:@"moved-before"]) editor[@"AXSelectedTextRange"] = caret;
                if ([scenario isEqual:@"blur-before"]) app[@"AXFocusedUIElement"] = @"other";
                if ([scenario isEqual:@"invalid-before"]) valid = false;
            }
            return kAXErrorParameterizedAttributeUnsupported;
        }
        *out = editor[key];
        if ([key isEqual:@"AXSelectedText"] && !writes && [scenario isEqual:@"drift-before-write"])
            app[@"AXFocusedUIElement"] = @"other";
        if ([key isEqual:@"AXSelectedText"] && writes) {
            ++selected;
            assert(ax_equal(editor[@"AXSelectedTextRange"], inserted));
            if ([scenario isEqual:@"selected-rich"]) *out = [[NSAttributedString alloc] initWithString:answer];
            if ([scenario isEqual:@"wrong-answer"]) *out = @"wrong";
            if ([scenario isEqual:@"window-drift"]) app[@"AXFocusedWindow"] = @"other";
            if ([scenario isEqual:@"focus-drift"]) app[@"AXFocusedUIElement"] = @"other";
            if ([scenario isEqual:@"selection-drift"]) editor[@"AXSelectedTextRange"] = caret;
            if ([scenario isEqual:@"role-drift"]) editor[@"AXRole"] = @"AXTextField";
            if ([scenario isEqual:@"became-secure"]) editor[@"AXSubrole"] = @"AXSecureTextField";
            if ([scenario isEqual:@"invalid-after"]) valid = false;
        }
        return *out ? kAXErrorSuccess : kAXErrorAttributeUnsupported;
    };
    AxReplaceResult outcome = ax_replace_once(pin, answer, read, ^bool{ return valid; }, ^bool(id node) {
        return [node isEqual:@"field"];
    }, ^SBAXSelection *{
        return capture(tree, pin, AxReady, false, nil);
    }, ^bool{ return ++claims == 1; }, ^AXError(id node, CFStringRef attr, NSString *text) {
        assert([node isEqual:@"field"] && CFEqual(attr, kAXSelectedTextAttribute));
        assert([text isEqual:answer] && ++writes == 1);
        editor[@"AXSelectedTextRange"] = [scenario isEqual:@"collapsed"] || [scenario isEqual:@"nil-delayed"] ? caret : inserted;
        editor[@"AXSelectedText"] = text;
        return kAXErrorSuccess;
    }, ^bool(unsigned ms) {
        return ([scenario isEqual:@"nil-delayed"] || [scenario isEqual:@"conflict-then-missing"]) &&
               ms > 0 && ++pauses == 1;
    });
    if (outcome != expected) fprintf(stderr, "%s expected %u, got %u\n", scenario.UTF8String, expected, outcome);
    assert(outcome == expected && writes == (expected != AxReplaceRefused) && claims == writes && selected == selectedReads);
}

static void ax_receipt_fixtures(void) {
    for (NSString *s in @[@"blur", @"other-window", @"other-field", @"no-app-focus", @"no-window",
                          @"secure", @"focus-timeout", @"focus-empty", @"app-timeout", @"drift-before-write"])
        ax_receipt_case(s, AxReplaceRefused, 0);
    for (NSString *s in @[@"collapsed", @"disagree", @"attr-disagree", @"read-timeout", @"attr-timeout",
                          @"moved-before", @"blur-before", @"invalid-before", @"invalid-during", @"range-drift",
                          @"conflict-then-missing"])
        ax_receipt_case(s, AxReplaceUncertain, 0);
    for (NSString *s in @[@"wrong-answer", @"focus-drift", @"window-drift", @"selection-drift", @"role-drift",
                          @"became-secure", @"invalid-after"])
        ax_receipt_case(s, AxReplaceUncertain, 1);
    ax_receipt_case(@"selected", AxReplaceVerified, 1);
    ax_receipt_case(@"selected-rich", AxReplaceVerified, 1);
    ax_receipt_case(@"nil-plain", AxReplaceVerified, 0);
    ax_receipt_case(@"nil-delayed", AxReplaceVerified, 0);
    puts("AX application focus and exact replacement receipts: PASS");
}
