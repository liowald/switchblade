// Exercise the real single-hop transport with an in-process fake curl. No sockets.
// clang -std=c11 -O2 -Wall -Wextra -Werror -Ilibs/gui2/linux -Ilibs/ui/mac \
//   -Ilibs/switchblade_host/mac tests/http_proxy_linux_test.c \
//   libs/gui2/linux/os_linux_http_curl.c libs/gui2/linux/os_linux_http_parse.c \
//   -pthread -Wl,--wrap=execvp -o .build/http_proxy_test && .build/http_proxy_test
#define _GNU_SOURCE
#include "os_linux_http.h"
#include <assert.h>

pthread_mutex_t g_http_mu = PTHREAD_MUTEX_INITIALIZER;
SbHttpSlot g_http_slots[SB_HTTP_MAX_INFLIGHT];
static bool direct, pinned;
static uint8_t last_kind;
static const char pin[] = "outside.invalid:443:93.184.216.34";

bool sb_http_push_frame(const SbHttpJob *j, uint8_t kind, uint8_t flags, uint16_t status,
                        const uint8_t *meta, size_t ml, const uint8_t *body, size_t bl) {
    (void)j; (void)flags; (void)meta; (void)ml; (void)body; (void)bl;
    assert(status == 307);
    last_kind = kind;
    return true;
}

void sb_http_push_err(const SbHttpJob *j, const char *code) {
    fprintf(stderr, "unexpected transport error for %s: %s\n", j->url, code);
    exit(1);
}

static const char *option(char *const args[], const char *name) {
    for (size_t i = 1; args[i]; i++) {
        if (!strcmp(args[i], name)) return args[i + 1];
    }
    return NULL;
}

// Runs in the forked child at the exec boundary. Consume the config and body
// pipes before responding so the production writer cannot race a closed pipe.
int __wrap_execvp(const char *name, char *const args[]) {
    char buf[512];
    assert(read(3, buf, sizeof(buf)) > 0);
    assert(read(STDIN_FILENO, buf, sizeof(buf)) == 7 && !memcmp(buf, "fixture", 7));
    assert(!strcmp(name, "curl") && !strcmp(args[1], "-q"));
    assert(!strcmp(option(args, "--max-redirs"), "0"));
    assert(!strcmp(option(args, "--data-binary"), "@-"));
    const char *proxy = option(args, "--noproxy");
    const char *resolve = option(args, "--resolve");
    assert(direct ? proxy && !strcmp(proxy, "*") : !proxy);
    assert(pinned ? resolve && !strcmp(resolve, pin) : !resolve);
    assert(!strcmp(option(args, "--proto"), pinned ? "=https" : "=http,https"));
    const char response[] = "HTTP/1.1 307 Temporary Redirect\r\n"
                            "Location: https://redirect.invalid/\r\nContent-Length: 0\r\n\r\n";
    assert(write(STDOUT_FILENO, response, sizeof(response) - 1) == sizeof(response) - 1);
    _exit(0);
}

static void check_hop(const char *url, uint64_t flags, bool bypass_proxy) {
    SbHttpJob j = {0};
    char spec[512];
    int n = snprintf(spec, sizeof(spec), "POST\t%s\t%llu\t2000\t0\n", url,
                     (unsigned long long)(flags | SWITCHBLADE_HTTP_NO_REDIRECT));
    assert(n > 0 && (size_t)n < sizeof(spec));
    assert(sb_http_parse_spec((const uint8_t *)spec, (size_t)n, &j));
    j.body = (uint8_t *)"fixture";
    j.body_len = 7;
    pinned = (flags & SWITCHBLADE_HTTP_PUBLIC_ONLY) != 0;
    direct = bypass_proxy;
    last_kind = 0;
    uint16_t status = 0;
    assert(sb_http_run_hop(&j, pinned ? pin : NULL, os_lin_mono_ns() + 2000000000uLL, &status)
           == SB_HOP_DONE);
    assert(last_kind == ((flags & SWITCHBLADE_HTTP_STREAM) ? 'D' : 'R'));
}

int main(void) {
    // Even if the linker wrapper was accidentally omitted, never run real curl.
    assert(setenv("PATH", "/nonexistent", 1) == 0);
    assert(setenv("http_proxy", "http://proxy.invalid:8080", 1) == 0);
    assert(setenv("ALL_PROXY", "http://proxy.invalid:8080", 1) == 0);
    assert(setenv("NO_PROXY", "", 1) == 0 && setenv("no_proxy", "", 1) == 0);
    check_hop("http://127.0.0.1:1234/v1/chat/completions", 0, true);
    check_hop("http://127.0.0.1:49374/event", SWITCHBLADE_HTTP_STREAM, true);
    check_hop("https://127.0.0.1/path", 0, true);
    check_hop("http://127.0.0.1.outside.invalid/", 0, false);
    check_hop("http://127.0.0.1@outside.invalid/", 0, false);
    check_hop("https://outside.invalid/?host=127.0.0.1", SWITCHBLADE_HTTP_STREAM, false);
    check_hop("https://outside.invalid/", SWITCHBLADE_HTTP_PUBLIC_ONLY, true);
    puts("http_proxy_linux_test: PASS");
    return 0;
}
