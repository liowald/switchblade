// Exercise the macOS clipboard changeCount watcher in desktop_clip_mac.m against a fake
// in-memory pasteboard. Never reads or writes the real system NSPasteboard.
#include "desktop_internal.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static NSInteger g_fake_cc = 10;
static NSString *g_fake_text = @"initial";
static bool g_fake_concealed = false;
static bool g_forbid_content_reads = false;
static unsigned g_cc_reads = 0;
static unsigned g_content_reads = 0;
static bool g_on_console = true;
static bool g_post_succeeds = true;
static unsigned g_wakes = 0;
static unsigned g_edit_checks = 0;

@interface FakePasteboard : NSObject
@end

@implementation FakePasteboard
- (NSInteger)changeCount {
    g_cc_reads++;
    return g_fake_cc;
}
- (NSArray<NSPasteboardItem *> *)pasteboardItems {
    assert(!g_forbid_content_reads);
    g_content_reads++;
    return @[];
}
- (NSArray<NSPasteboardType> *)types {
    assert(!g_forbid_content_reads);
    g_content_reads++;
    if (g_fake_concealed) return @[NSPasteboardTypeString, @"org.nspasteboard.ConcealedType"];
    return g_fake_text ? @[NSPasteboardTypeString] : @[];
}
- (NSPasteboardType)availableTypeFromArray:(NSArray<NSPasteboardType> *)types {
    assert(!g_forbid_content_reads);
    g_content_reads++;
    for (NSPasteboardType t in types) {
        if (g_fake_concealed && [t isEqualToString:@"org.nspasteboard.ConcealedType"]) return t;
        if (g_fake_text && [t isEqualToString:NSPasteboardTypeString]) return t;
    }
    return nil;
}
- (NSString *)stringForType:(NSPasteboardType)type {
    assert(!g_forbid_content_reads);
    g_content_reads++;
    if ([type isEqualToString:NSPasteboardTypeString]) return g_fake_text;
    return nil;
}
- (NSInteger)clearContents {
    g_fake_text = nil;
    g_fake_concealed = false;
    return ++g_fake_cc;
}
- (BOOL)setString:(NSString *)str forType:(NSPasteboardType)type {
    if ([type isEqualToString:NSPasteboardTypeString]) g_fake_text = [str copy];
    if ([type isEqualToString:@"org.nspasteboard.ConcealedType"]) g_fake_concealed = true;
    return YES;
}
- (BOOL)writeObjects:(NSArray *)objects {
    (void)objects;
    return NO;
}
@end

static FakePasteboard *g_fake_pb = nil;

@interface NSPasteboard (ClipWatchTest)
+ (NSPasteboard *)testGeneralPasteboard;
@end
@implementation NSPasteboard (ClipWatchTest)
+ (NSPasteboard *)testGeneralPasteboard {
    return (NSPasteboard *)g_fake_pb;
}
@end

@interface NSWorkspace (ClipWatchTest)
- (NSRunningApplication *)testFrontmostApplication;
@end
@implementation NSWorkspace (ClipWatchTest)
- (NSRunningApplication *)testFrontmostApplication {
    return nil;
}
@end

#define generalPasteboard testGeneralPasteboard
#define frontmostApplication testFrontmostApplication
#include "desktop_clip_mac.m"

_Atomic(SwitchbladeDesktop *) g_desktop;

bool switchblade_session_on_console(void) { return g_on_console; }
bool ax_is_password_manager_bundle(NSString *bid) { (void)bid; return false; }
bool ax_edit_paste_busy(void) {
    assert(!g_forbid_content_reads);
    g_edit_checks++;
    return false;
}
void *blood_mac_nswindow(uint64_t host) { (void)host; return NULL; }
uint64_t gui2_sys_write_pasteboard_image(const uint8_t *path, uint64_t path_len) {
    (void)path; (void)path_len;
    return 0;
}
uint64_t gui2_sys_save_pasteboard_image(NSPasteboard *pb, const uint8_t *dir, uint64_t dir_len, uint8_t *out_buf, uint64_t out_cap) {
    (void)pb; (void)dir; (void)dir_len; (void)out_buf; (void)out_cap;
    return 0;
}
uint64_t desktop_run_paste_back_tx(uint64_t host, SwitchbladeDesktop *d, bool restore_on_fail, uint64_t cursor_back, bool (^write_pb)(NSPasteboard *pb)) {
    (void)host; (void)d; (void)restore_on_fail; (void)cursor_back; (void)write_pb;
    return 0;
}
uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b) {
    assert(pthread_main_np());
    assert(host == 7u);
    assert(kind == SWITCHBLADE_EV_TICK && mods == 0u && a == SWITCHBLADE_TICK_CLIPBOARD && b == 0);
    if (!g_post_succeeds) return 0u;
    g_wakes++;
    return 1u;
}

static void reset_counters(void) {
    g_cc_reads = 0;
    g_content_reads = 0;
    g_wakes = 0;
}

int main(void) {
    @autoreleasepool {
        g_fake_pb = [[FakePasteboard alloc] init];
        assert(CLIP_WATCH_INTERVAL_NS == 500uLL * NSEC_PER_MSEC);
        assert(CLIP_WATCH_LEEWAY_NS == 100uLL * NSEC_PER_MSEC);

        SwitchbladeDesktop *d = (SwitchbladeDesktop *)calloc(1, sizeof(SwitchbladeDesktop));
        assert(d != NULL);
        d->host = 7u;
        atomic_store(&g_desktop, d);

        // 1. Headless mode never starts the watcher or reads changeCount.
        d->headless = true;
        reset_counters();
        assert(switchblade_mac_clipboard_watch(7u, 1u) == 0u);
        assert(!d->pb_watch_enabled && !d->pb_watch_timer && !d->pb_watch_activity);
        clip_watch_tick(7u);
        assert(g_cc_reads == 0 && g_content_reads == 0 && g_wakes == 0);
        d->headless = false;

        // 2. Sync seeds pb_last_change_count without starting the watcher (recording off stays idle).
        g_forbid_content_reads = true;
        assert(switchblade_mac_clipboard_sync(7u) == 1u);
        assert(d->pb_last_change_count == 10);
        assert(!d->pb_watch_enabled && !d->pb_watch_timer && !d->pb_watch_activity);
        reset_counters();
        g_fake_cc = 11;
        clip_watch_tick(7u);
        assert(g_cc_reads == 0 && g_content_reads == 0 && g_wakes == 0);

        // 3. Enabling while off-console stays paused until the session returns to the console.
        g_on_console = false;
        assert(switchblade_mac_clipboard_sync(7u) == 1u);
        assert(switchblade_mac_clipboard_watch(7u, 1u) == 1u);
        assert(d->pb_watch_enabled && !d->pb_watch_timer && !d->pb_watch_activity);
        reset_counters();
        g_fake_cc = 12;
        clip_watch_tick(7u);
        assert(g_cc_reads == 0 && g_content_reads == 0 && g_wakes == 0);

        // Returning to the console arms the timer and App Nap activity without re-calling watch.
        g_on_console = true;
        switchblade_clip_on_console(true);
        assert(d->pb_watch_enabled && d->pb_watch_timer != nil && d->pb_watch_activity != nil);

        // 4. Unchanged changeCount reads only the integer and posts no wake.
        assert(switchblade_mac_clipboard_sync(7u) == 1u);
        reset_counters();
        clip_watch_tick(7u);
        assert(g_cc_reads == 1 && g_content_reads == 0 && g_wakes == 0);

        // 5. Six consecutive copies each wake once, deduplicate repeated ticks before poll,
        //    and never read pasteboard contents/types inside the watcher tick.
        uint8_t buf[64];
        for (int i = 1; i <= 6; i++) {
            g_fake_text = [NSString stringWithFormat:@"item-%d", i];
            g_fake_cc++;
            g_forbid_content_reads = true;
            unsigned before = g_wakes;
            unsigned checks = g_edit_checks;
            clip_watch_tick(7u);
            assert(g_wakes == before + 1);
            // Duplicate tick at the same changeCount before Blood polls must not re-post.
            clip_watch_tick(7u);
            assert(g_wakes == before + 1);

            g_forbid_content_reads = false;
            uint64_t n = switchblade_mac_clipboard_poll(7u, buf, sizeof(buf));
            char want[16];
            int wn = snprintf(want, sizeof(want), "item-%d", i);
            assert(n == (uint64_t)wn && memcmp(buf, want, (size_t)wn) == 0);
            assert(d->pb_last_change_count == g_fake_cc);
            // Only a new copy needs to release a superseded edit snapshot.
            assert(g_edit_checks == checks + 1);
            assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
            assert(g_edit_checks == checks + 1);
        }

        // 6. Concealed copy still gets skipped by clipboard_poll after the watcher wakes.
        g_fake_text = @"secret-value";
        g_fake_concealed = true;
        g_fake_cc++;
        g_forbid_content_reads = true;
        reset_counters();
        clip_watch_tick(7u);
        assert(g_wakes == 1 && g_content_reads == 0);
        g_forbid_content_reads = false;
        assert(switchblade_mac_clipboard_poll(7u, buf, sizeof(buf)) == 0u);
        assert(d->pb_last_change_count == g_fake_cc);
        g_fake_concealed = false;

        // 7. Full inbox (post returns 0) leaves changeCount unnotified so the next tick retries.
        g_forbid_content_reads = true;
        g_fake_cc++;
        reset_counters();
        g_post_succeeds = false;
        clip_watch_tick(7u);
        assert(g_wakes == 0 && !d->pb_watch_notified_valid);
        g_post_succeeds = true;
        clip_watch_tick(7u);
        assert(g_wakes == 1 && d->pb_watch_notified_valid);
        assert(switchblade_mac_clipboard_sync(7u) == 1u);

        // 8. Self-write advances pb_last_change_count and does not trigger a wake.
        const uint8_t self_txt[] = "self";
        assert(switchblade_mac_write_clipboard(7u, self_txt, sizeof(self_txt) - 1) == 1u);
        reset_counters();
        clip_watch_tick(7u);
        assert(g_cc_reads == 1 && g_content_reads == 0 && g_wakes == 0);

        // 9. Fast user switch to background cancels timer and releases activity; return resumes.
        g_on_console = false;
        switchblade_clip_on_console(false);
        assert(d->pb_watch_enabled && !d->pb_watch_timer && !d->pb_watch_activity);
        g_on_console = true;
        switchblade_clip_on_console(true);
        assert(d->pb_watch_enabled && d->pb_watch_timer != nil && d->pb_watch_activity != nil);

        // 10. Real main-queue dispatch_source_t timer fires and wakes on changeCount bump.
        reset_counters();
        g_fake_cc++;
        for (int i = 0; i < 40 && g_wakes == 0; i++) {
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, false);
        }
        assert(g_wakes == 1 && g_content_reads == 0);

        // 11. Disabling cancels timer, releases activity, and stops future wakes.
        assert(switchblade_mac_clipboard_watch(7u, 0u) == 1u);
        assert(!d->pb_watch_enabled && !d->pb_watch_timer && !d->pb_watch_activity);
        reset_counters();
        g_fake_cc++;
        clip_watch_tick(7u);
        assert(g_cc_reads == 0 && g_wakes == 0);

        // 12. Shutdown cleans up an active watcher and is idempotent / NULL-safe.
        assert(switchblade_mac_clipboard_watch(7u, 1u) == 1u);
        assert(d->pb_watch_timer != nil && d->pb_watch_activity != nil);
        switchblade_clip_watch_shutdown(d);
        assert(!d->pb_watch_enabled && !d->pb_watch_timer && !d->pb_watch_activity);
        switchblade_clip_watch_shutdown(d);
        switchblade_clip_watch_shutdown(NULL);

        atomic_store(&g_desktop, NULL);
        free(d);
        printf("clip_watch_mac_test: ok\n");
    }
    return 0;
}
