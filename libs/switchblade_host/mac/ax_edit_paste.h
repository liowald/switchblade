// Optional host-side plain-string paste for editors whose selected-text setter is a no-op.
// Prepare the clipboard snapshot BEFORE the final AX sample. No plugin ever sees it.
#pragma once
#include "switchblade_mac_util.h"

// A queued key is not a receipt. AppKit asks this provider for the text only
// when a consumer actually requests it. Reading the list of types doesn't count.
@interface SBEditPayload : NSObject <NSPasteboardItemDataProvider>
@property(nonatomic, copy) NSString *text;
@property(atomic) bool supplied;
@end
@implementation SBEditPayload
- (void)pasteboard:(NSPasteboard *)board item:(NSPasteboardItem *)item provideDataForType:(NSPasteboardType)type {
    (void)board;
    if ([type isEqual:NSPasteboardTypeString] && [item setString:self.text forType:type]) self.supplied = true;
}
@end

typedef NS_ENUM(uint8_t, AxPasteEnd) {
    AxPasteDone, AxPasteUnread, AxPasteUnconfirmed, AxPasteRestoreFailed,
};
typedef NS_ENUM(uint8_t, AxPasteProof) {
    AxPasteCheck, AxPasteVerified, AxPasteUserConfirmed, AxPasteInspect,
};
typedef AxPasteEnd (^AxPasteRestore)(AxPasteProof);
typedef AxPasteRestore (^AxPasteCommit)(bool (^claim)(void), bool (^current)(void), bool (^post)(void));

typedef NS_ENUM(uint8_t, AxEditMethod) {
    AxEditSelectedText, AxEditPaste, AxEditPasteAsText, AxEditInvalid,
};

// Permissions are per exact bundle and shortcut. Never try a second method.
static inline bool ax_paste_opted_in(id bundleIDs, NSString *bundle) {
    return bundle.length && [bundleIDs isKindOfClass:NSArray.class] && [bundleIDs containsObject:bundle];
}

static inline AxEditMethod ax_edit_method(NSDictionary *prefs, NSString *bundle) {
    if (!bundle.length || g2_is_password_manager_app_id(bundle)) return AxEditInvalid;
    bool paste = ax_paste_opted_in(prefs[@"SelectionEditPasteBundleIDs"], bundle);
    bool asText = ax_paste_opted_in(prefs[@"SelectionEditPasteAsTextBundleIDs"], bundle);
    if (paste && asText) return AxEditInvalid;
    return paste ? AxEditPaste : asText ? AxEditPasteAsText : AxEditSelectedText;
}

static inline CGEventFlags ax_edit_flags(AxEditMethod method) {
    if (method == AxEditPaste) return kCGEventFlagMaskCommand;
    if (method == AxEditPasteAsText) return kCGEventFlagMaskCommand | kCGEventFlagMaskShift;
    return 0;
}

// A best-effort copy is not good enough for unattended edits. Prebuild every
// item, including all its representations, or leave the pasteboard alone.
static inline NSArray<NSPasteboardItem *> *ax_paste_copy(NSArray<NSPasteboardItem *> *items, NSUInteger remaining) {
    if (!items) return nil;
    // A second types read can fail, yielding a partial copy. Use exactly the
    // lists we checked and validate every item before materializing any data.
    NSMutableArray<NSArray<NSPasteboardType> *> *typesByItem = [NSMutableArray arrayWithCapacity:items.count];
    for (NSPasteboardItem *item in items) {
        NSArray<NSPasteboardType> *types = [item.types copy];
        if (!types.count || g2_types_have_concealed_marker(types)) return nil;
        for (NSString *type in types)
            if (pasteboard_type_is_lazy_promise(type)) return nil;
        [typesByItem addObject:types];
    }
    NSMutableArray *snapshot = [NSMutableArray arrayWithCapacity:items.count];
    for (NSUInteger i = 0; i < items.count; ++i) {
        NSPasteboardItem *item = items[i];
        NSPasteboardItem *copy = [NSPasteboardItem new];
        for (NSString *type in typesByItem[i]) {
            NSData *data = [item dataForType:type];
            if (!data || data.length > remaining || ![copy setData:data forType:type]) return nil;
            remaining -= data.length;
        }
        [snapshot addObject:copy];
    }
    return snapshot;
}

static inline NSArray<NSPasteboardItem *> *ax_paste_snapshot(NSPasteboard *board, NSUInteger remaining) {
    NSArray<NSPasteboardType> *types = board.types;
    if (g2_types_have_concealed_marker(types)) return nil;
    NSArray<NSPasteboardItem *> *items = board.pasteboardItems;
    if ((items.count == 0) != (types.count == 0)) return nil;
    return ax_paste_copy(items, remaining);
}

// Main thread only. A second copy, even of identical text, invalidates the
// transaction. A successful post is never followed by a second attempt.
static inline AxPasteCommit ax_paste_prepare(NSPasteboard *board, NSString *answer, void (^own)(NSInteger)) {
    if (!answer.length || !board) return nil;
    NSInteger before = board.changeCount;
    NSArray *snapshot = ax_paste_snapshot(board, 32u * 1024u * 1024u);
    if (!snapshot || board.changeCount != before) return nil;
    SBEditPayload *payload = [SBEditPayload new];
    payload.text = answer;
    NSPasteboardItem *item = [NSPasteboardItem new];
    if (![item setDataProvider:payload forTypes:@[NSPasteboardTypeString]] ||
        ![item setString:@"" forType:@"org.nspasteboard.ConcealedType"] ||
        ![item setString:@"" forType:@"org.nspasteboard.TransientType"]) return nil;
    return ^AxPasteRestore(bool (^claim)(void), bool (^current)(void), bool (^post)(void)) {
        if (board.changeCount != before || !claim() || board.changeCount != before) return nil;
        __block NSInteger written = [board prepareForNewContentsWithOptions:NSPasteboardContentsCurrentHostOnly];
        __block bool posted = false, authorized = false, finished = false;
        AxPasteRestore restore = ^AxPasteEnd(AxPasteProof proof) {
            if (finished || board.changeCount != written) return AxPasteDone;
            if (proof == AxPasteInspect && authorized) return AxPasteRestoreFailed;
            // Other apps can also ask for pasteboard data. Require both delivery
            // and a verified editor result unless the owner resolves it manually.
            if (proof == AxPasteUserConfirmed || !posted || (proof == AxPasteVerified && payload.supplied))
                authorized = true;
            if (!authorized) return payload.supplied ? AxPasteUnconfirmed : AxPasteUnread;
            // Keep the snapshot detached so even a rejected write can be recovered.
            NSArray *items = ax_paste_copy(snapshot, NSUIntegerMax);
            if (!items) return AxPasteRestoreFailed;
            if (board.changeCount != written) return AxPasteDone;
            written = [board prepareForNewContentsWithOptions:NSPasteboardContentsCurrentHostOnly];
            if (board.changeCount != written) return AxPasteDone;
            if (items.count && ![board writeObjects:items]) return AxPasteRestoreFailed;
            own(written);
            finished = true;
            return AxPasteDone;
        };
        if (board.changeCount != written || ![board writeObjects:@[item]] ||
            !current() || payload.supplied || board.changeCount != written || !post()) {
            if (restore(AxPasteCheck) == AxPasteDone) return nil;
            return restore;
        }
        posted = true;
        own(written);
        return restore;
    };
}
