// xcrun clang -std=c23 -fobjc-arc -O2 -Wall -Wextra -Werror -Ilibs/switchblade_host/mac -Ilibs/ui/mac \
//   -framework Cocoa -framework Carbon -framework ApplicationServices -framework QuartzCore -Wl,-dead_strip \
//   tests/ax_edit_clipboard_mac.m -o .build/test-edit-clipboard && .build/test-edit-clipboard
// Intercept the pasteboard and recovery dialog. No live editor, event, camera or system clipboard.
#import "desktop_internal.h"
#include <assert.h>

static NSPasteboard *board;
static SwitchbladeDesktop desk;
static unsigned waits, images, snaps;
static bool restore;

@interface NSPasteboard (PendingEditTest)
+ (NSPasteboard *)isolatedBoard;
@end
@implementation NSPasteboard (PendingEditTest)
+ (NSPasteboard *)isolatedBoard { return board; }
@end

@interface RecoveryChoice : NSObject
@property(nonatomic, copy) NSString *messageText, *informativeText;
@end
@implementation RecoveryChoice
- (void)addButtonWithTitle:(NSString *)title { assert(title.length); }
- (NSModalResponse)runModal {
    if (restore) return NSAlertSecondButtonReturn;
    ++waits;
    return NSAlertFirstButtonReturn;
}
@end

#define generalPasteboard isolatedBoard
#define NSAlert RecoveryChoice
#include "desktop_ax_mac.m"
#undef NSAlert
#include "desktop_clip_mac.m"
#include "clip_rich_mac.m"
#include "desktop_slots_mac.m"
#include "desktop_mac.m"

uint64_t gui2_sys_write_pasteboard_image(const uint8_t *path, uint64_t len) {
    assert(path && len);
    ++images;
    return 1;
}

uint64_t gui2_camera_snap(void *ctrl, const uint8_t *dir, uint64_t len, bool headless, uint8_t *out, uint64_t cap) {
    assert(ctrl == &desk && !dir && !len && headless == desk.headless && out && cap);
    if (!headless) ++snaps;
    return 1;
}

static const uint8_t text[] = "synthetic", path[] = "/dev/null";
static void refuse_fallbacks(void) {
    NSInteger cc = board.changeCount;
    // A subsequent failed paste would normally copy the secret or clip instead.
    assert(!desktop_paste_tx_write(&desk, true, NULL, ^bool(NSPasteboard *pb) { (void)pb; abort(); }));
    assert(!switchblade_mac_clipboard_set_secret(text, sizeof(text) - 1));
    assert(!switchblade_mac_write_clipboard(7, text, sizeof(text) - 1));
    assert(!switchblade_mac_write_clipboard_rich(7, text, sizeof(text) - 1, NULL, 0, text, sizeof(text) - 1));
    assert(!switchblade_mac_write_clipboard_file(7, path, sizeof(path) - 1));
    assert(!switchblade_mac_write_clipboard_image(7, path, sizeof(path) - 1));
    uint8_t out[8];
    assert(!switchblade_mac_camera_snap(7, NULL, 0, out, sizeof(out)));
    desk.headless = true; // Detached snapshots never write the clipboard.
    assert(switchblade_mac_camera_snap(7, NULL, 0, out, sizeof(out)));
    desk.headless = false;
    assert(images == 0 && snaps == 0 && board.changeCount == cc && desk.pb_last_change_count == cc);
}

static void pending(bool newerCopy) {
    [board clearContents];
    assert([board setString:@"original" forType:NSPasteboardTypeString]);
    AxPasteCommit commit = ax_paste_prepare(board, @"answer", ^(NSInteger cc) { desk.pb_last_change_count = cc; });
    assert(commit);
    bool (^yes)(void) = ^bool{ return true; };
    g_edit_restore = commit(yes, yes, yes);
    assert(g_edit_restore && ax_edit_release(AxPasteCheck) == AxPasteUnread);
    g_edit_recovery = true;
    restore = false;
    ax_edit_paste_recover(false); // Wait
    refuse_fallbacks();
    assert(ax_edit_release(AxPasteInspect) == AxPasteUnread);
    // A delayed consumer receives just the original edit. Reading is not proof of success.
    assert([[board stringForType:NSPasteboardTypeString] isEqual:@"answer"]);
    assert(ax_edit_release(AxPasteInspect) == AxPasteUnconfirmed);
    refuse_fallbacks();
    if (newerCopy) {
        [board clearContents];
        assert([board setString:@"new copy" forType:NSPasteboardTypeString]);
        assert(!ax_edit_paste_busy());
    }
    restore = true;
    ax_edit_paste_recover(false);
    assert(!ax_edit_paste_busy() && !g_edit_recovery);
    assert([[board stringForType:NSPasteboardTypeString] isEqual:newerCopy ? @"new copy" : @"original"]);
}

int main(void) {
    @autoreleasepool {
        board = [NSPasteboard pasteboardWithUniqueName];
        desk.host = 7;
        desk.camera_ctrl = &desk;
        g_desktop = &desk;
        pending(false);
        pending(true);
        assert(waits == 2);
        // A worker must never inspect AppKit ownership or start a write.
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
            assert(!NSThread.isMainThread && ax_edit_paste_busy());
            dispatch_semaphore_signal(done);
        });
        assert(!dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
        // A resolved or superseded paste releases every writer.
        assert(switchblade_mac_clipboard_set_secret(text, sizeof(text) - 1));
        assert([board.types containsObject:@"org.nspasteboard.ConcealedType"]);
        assert(switchblade_mac_write_clipboard(7, text, sizeof(text) - 1));
        assert(switchblade_mac_write_clipboard_rich(7, text, sizeof(text) - 1, NULL, 0, text, sizeof(text) - 1));
        assert(switchblade_mac_write_clipboard_file(7, path, sizeof(path) - 1));
        assert(switchblade_mac_write_clipboard_image(7, path, sizeof(path) - 1));
        uint8_t out[8];
        assert(switchblade_mac_camera_snap(7, NULL, 0, out, sizeof(out)));
        assert(images == 1 && snaps == 1);
        [board releaseGlobally];
        puts("AX pending paste: Wait, blocked fallbacks, delayed read, recovery and newer copy PASS");
    }
}
