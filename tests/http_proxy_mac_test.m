// Session configuration and redirect decisions only. No network tasks are started.
// xcrun clang -fobjc-arc -O2 -Wall -Wextra -Werror -Ilibs/switchblade_host/mac -Ilibs/ui/mac \
//   -framework Cocoa -framework ImageIO -framework UniformTypeIdentifiers \
//   tests/http_proxy_mac_test.m -o .build/http_proxy_test && .build/http_proxy_test
#include <assert.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"
#include "http_mac.m"
#pragma clang diagnostic pop

uint64_t switchblade_desktop_live_host(uint64_t host) { (void)host; return 0; }
void switchblade_desktop_notify_host(uint64_t host, int32_t menu) {
    (void)host; (void)menu; abort();
}
uint64_t switchblade_mac_write_private_file(const uint8_t *path, uint64_t path_len,
                                             const uint8_t *data, uint64_t data_len) {
    (void)path; (void)path_len; (void)data; (void)data_len; abort();
}

@interface MockProxyTask : NSObject
@property(copy) NSString *taskDescription;
@property(copy) NSURLRequest *originalRequest;
@property(copy) NSURLRequest *currentRequest;
@end
@implementation MockProxyTask @end

static void check_redirect(NSURL *from, NSURL *to, uint64_t flags, bool follow) {
    MockProxyTask *mock = [MockProxyTask new];
    mock.taskDescription = @"1";
    mock.originalRequest = [NSURLRequest requestWithURL:from];
    mock.currentRequest = mock.originalRequest;
    SbHttpReq *r = [SbHttpReq new];
    r->reqId = 1;
    r->flags = flags;
    r->task = (NSURLSessionDataTask *)(id)mock;
    g_reqs[@1] = r;
    __block unsigned calls = 0;
    NSHTTPURLResponse *response = [[NSHTTPURLResponse alloc] initWithURL:from statusCode:307
                                                           HTTPVersion:@"HTTP/1.1" headerFields:nil];
    [g_delegate URLSession:sb_http_session_locked(r, from) task:r->task
        willPerformHTTPRedirection:response newRequest:[NSURLRequest requestWithURL:to]
        completionHandler:^(NSURLRequest *next) {
            calls++;
            assert(follow ? [next.URL isEqual:to] : next == nil);
        }];
    assert(calls == 1);
    [g_reqs removeObjectForKey:@1];
}

int main(void) {
    @autoreleasepool {
        sb_http_init_locked();
        NSURL *local = [NSURL URLWithString:@"http://127.0.0.1:1234/v1/chat/completions"];
        NSURL *outside = [NSURL URLWithString:@"https://outside.invalid/"];
        NSURL *other = [NSURL URLWithString:@"https://other.invalid/"];
        SbHttpReq *r = [SbHttpReq new];
        r->flags = SWITCHBLADE_HTTP_NO_REDIRECT;
        assert(sb_http_session_locked(r, local) == g_direct_session);
        assert([g_direct_session.configuration.connectionProxyDictionary isEqual:@{}]);
        assert(g_direct_session != g_buf_session);
        assert(sb_http_session_locked(r, outside) == g_buf_session);
        for (NSString *lookalike in @[@"http://127.0.0.1.outside.invalid/",
                                      @"http://127.0.0.1@outside.invalid/",
                                      @"https://outside.invalid/?host=127.0.0.1"]) {
            assert(sb_http_session_locked(r, [NSURL URLWithString:lookalike]) == g_buf_session);
        }
        r->flags |= SWITCHBLADE_HTTP_STREAM;
        r->isStream = YES;
        assert(sb_http_session_locked(r, local) == g_direct_stream_session);
        assert([g_direct_stream_session.configuration.connectionProxyDictionary isEqual:@{}]);
        assert(g_direct_stream_session != g_stream_session);
        assert(g_direct_stream_session.configuration.timeoutIntervalForRequest == SB_HTTP_STREAM_IDLE_SEC);
        assert(sb_http_session_locked(r, outside) == g_stream_session);
        r->flags = SWITCHBLADE_HTTP_PUBLIC_ONLY;
        r->isStream = NO;
        assert(sb_http_session_locked(r, outside) == g_direct_session);
        check_redirect(local, local, SWITCHBLADE_HTTP_NO_REDIRECT, false);
        check_redirect(local, outside, 0, false);
        check_redirect(outside, local, 0, false);
        check_redirect(outside, other, 0, true);
        puts("http_proxy_mac_test: PASS");
    }
    return 0;
}
