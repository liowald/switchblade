// Linux clipboard polling, write (text/PNG/file URI), paste-back, and password-manager guards.
#define _GNU_SOURCE
#include "os_linux_internal.h"
#include "os_linux_clip_secret.h"
#include "os_linux_clip_watch.h"
#include "wl_clip_offer.h"

// ============================================================================
// Clipboard (wl-clipboard -> xclip -> xsel) + PNG image clipboard + auto paste-back
// Bounded direct fork+execvp (zero popen / zero /bin/sh, single --list-types pass per poll tick)
// ============================================================================
typedef enum {
    CLIP_BACKEND_NONE  = 0,
    CLIP_BACKEND_WL    = 1,
    CLIP_BACKEND_XCLIP = 2,
    CLIP_BACKEND_XSEL  = 3,
} ClipBackend;

static ClipBackend pick_clip_read_backend(void) {
    const char *wl = getenv("WAYLAND_DISPLAY");
    const char *x11 = getenv("DISPLAY");
    if (wl && wl[0] && os_lin_has_cmd("wl-paste")) return CLIP_BACKEND_WL;
    if (x11 && x11[0] && os_lin_has_cmd("xclip")) return CLIP_BACKEND_XCLIP;
    // xsel cannot query X11 TARGETS (-t is a timeout in ms), so it cannot check password-manager
    // concealed markers; keep xsel for writes only and fail closed for reads/polling.
    return CLIP_BACKEND_NONE;
}

static ClipBackend pick_clip_write_backend(void) {
    const char *wl = getenv("WAYLAND_DISPLAY");
    const char *x11 = getenv("DISPLAY");
    if (wl && wl[0] && os_lin_has_cmd("wl-copy")) return CLIP_BACKEND_WL;
    if (x11 && x11[0] && os_lin_has_cmd("xclip")) return CLIP_BACKEND_XCLIP;
    if (x11 && x11[0] && os_lin_has_cmd("xsel")) return CLIP_BACKEND_XSEL;
    return CLIP_BACKEND_NONE;
}

static ClipTypesSnap g_clip_snap = { 0 };

static ClipTypesSnap linux_clipboard_inspect(ClipBackend be) {
    uint64_t now = os_lin_mono_ns();
    if (g_clip_snap.until_ns > now) return g_clip_snap;

    ClipTypesSnap snap = { 0 };
    char *argv_wl[] = { (char *)"wl-paste", (char *)"--list-types", NULL };
    char *argv_xc[] = { (char *)"xclip", (char *)"-o", (char *)"-selection", (char *)"clipboard", (char *)"-t", (char *)"TARGETS", NULL };
    char *const *argv = (be == CLIP_BACKEND_WL) ? argv_wl : (be == CLIP_BACKEND_XCLIP ? argv_xc : NULL);
    if (!argv) return snap;

    char lbuf[4096];
    Gui2LinuxChildOpts opts = { .timeout_ms = 150, .merge_stderr = false, .drain_to_eof = false };
    int code = 127;
    size_t ln = gui2_linux_run_child((char *const *)argv, &opts, lbuf, sizeof(lbuf), &code);
    if (code == 124) {
        // Back off for 1s after a hung clipboard owner so poll_clipboard + poll_image never double-stall.
        snap.until_ns = now + 1000000000uLL;
        g_clip_snap = snap;
        return snap;
    }
    // Fail closed when TARGETS fills lbuf so a trailing concealment marker is never missed.
    if (ln == 0 || code != 0 || ln + 1u >= sizeof(lbuf)) {
        // wl-paste and xclip exit 0/1 with empty stdout when nothing is copied.
        if (ln == 0 && (code == 0 || code == 1)) snap.empty = true;
        snap.until_ns = now + 120000000uLL;
        g_clip_snap = snap;
        return snap;
    }

    clip_parse_types(lbuf, &snap);
    snap.until_ns = now + 120000000uLL;
    g_clip_snap = snap;
    return snap;
}

// Spawn detached clipboard selection owner (wl-copy / xclip -i / xsel -ib) with stdout/stderr -> /dev/null
// (eliminating the classic xclip stdout-open deadlock) and non-blocking 250ms stdin feed.
static bool linux_write_clipboard_argv(char *const argv[], const uint8_t *data, size_t len, int timeout_ms) {
    g_clip_snap.until_ns = 0;
    if (!argv || !argv[0]) return false;
    int in_pfd[2], pid_pfd[2];
    if (pipe(in_pfd) != 0) return false;
    if (pipe(pid_pfd) != 0) { close(in_pfd[0]); close(in_pfd[1]); return false; }
    (void)fcntl(in_pfd[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(in_pfd[1], F_SETFD, FD_CLOEXEC);
    (void)fcntl(pid_pfd[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(pid_pfd[1], F_SETFD, FD_CLOEXEC);

    pid_t mid = fork();
    if (mid < 0) {
        close(in_pfd[0]); close(in_pfd[1]);
        close(pid_pfd[0]); close(pid_pfd[1]);
        return false;
    }
    if (mid == 0) {
        close(in_pfd[1]);
        close(pid_pfd[0]);
        pid_t grand = fork();
        if (grand == 0) {
            close(pid_pfd[1]);
            signal(SIGCHLD, SIG_DFL);
            signal(SIGPIPE, SIG_DFL);
            setsid();
            if (dup2(in_pfd[0], STDIN_FILENO) < 0) _exit(127);
            close(in_pfd[0]);
            int dn = open("/dev/null", O_WRONLY);
            if (dn >= 0) {
                (void)dup2(dn, STDOUT_FILENO);
                (void)dup2(dn, STDERR_FILENO);
                if (dn > STDERR_FILENO) close(dn);
            }
            unsetenv("ARGV0");
            execvp(argv[0], argv);
            _exit(127);
        }
        close(in_pfd[0]);
        if (grand > 0) {
            ssize_t ig = write(pid_pfd[1], &grand, sizeof(grand));
            (void)ig;
        }
        close(pid_pfd[1]);
        _exit(grand > 0 ? 0 : 1);
    }

    close(in_pfd[0]);
    close(pid_pfd[1]);
    pid_t grand_pid = -1;
    ssize_t pr = read(pid_pfd[0], &grand_pid, sizeof(grand_pid));
    (void)pr;
    close(pid_pfd[0]);
    int st = -1;
    pid_t wr = os_lin_waitpid_nointr(mid, &st, 0);
    if (wr != mid || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        close(in_pfd[1]);
        return false;
    }

    (void)fcntl(in_pfd[1], F_SETFL, O_NONBLOCK);
    uint64_t deadline_ns = os_lin_mono_ns() + (uint64_t)timeout_ms * 1000000uLL;
    size_t off = 0;
    bool ok = true;
    while (data && off < len) {
        size_t step = (len - off > 16384u) ? 16384u : (len - off);
        ssize_t w = write(in_pfd[1], data + off, step);
        if (w > 0) {
            off += (size_t)w;
            continue;
        }
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            uint64_t now = os_lin_mono_ns();
            if (now >= deadline_ns) { ok = false; break; }
            int rem_ms = (int)((deadline_ns - now + 999999uLL) / 1000000uLL);
            struct pollfd pfd = { .fd = in_pfd[1], .events = POLLOUT };
            int r = poll(&pfd, 1, rem_ms);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) { ok = false; break; }
            continue;
        }
        ok = false;
        break;
    }
    close(in_pfd[1]);
    if (!ok && grand_pid > 1) (void)kill(grand_pid, SIGKILL);
    return ok;
}

// Convert ISO-8859-1 (ICCCM X11 STRING) bytes to UTF-8 into dst[0..max_out], never splitting a
// 2-byte sequence. Sets *out_truncated when any input byte does not fit in max_out.
static size_t clip_latin1_to_utf8(const uint8_t *src, size_t src_len,
                                  uint8_t *dst, size_t max_out, bool *out_truncated) {
    size_t o = 0;
    bool trunc = false;
    for (size_t i = 0; i < src_len; i++) {
        uint8_t b = src[i];
        if (b < 0x80u) {
            if (o >= max_out) { trunc = true; break; }
            dst[o++] = b;
        } else {
            if (max_out - o < 2u) { trunc = true; break; }
            dst[o++] = (uint8_t)(0xC0u | (b >> 6));
            dst[o++] = (uint8_t)(0x80u | (b & 0x3Fu));
        }
    }
    if (out_truncated) *out_truncated = trunc;
    return o;
}

static uint64_t linux_read_clipboard_text(uint8_t *buf, uint64_t cap, bool *out_empty_ok) {
    if (out_empty_ok) *out_empty_ok = false;
    if (!buf || cap < 2u) return 0;
    ClipBackend be = pick_clip_read_backend();
    if (be == CLIP_BACKEND_NONE) return 0;
    ClipTypesSnap snap = linux_clipboard_inspect(be);
    if (!snap.valid || snap.concealed || !snap.has_text || !snap.text_type[0]) return 0;

    char *argv_wl[] = { (char *)"wl-paste", (char *)"--no-newline", (char *)"--type", snap.text_type, NULL };
    char *argv_xc[] = { (char *)"xclip", (char *)"-o", (char *)"-selection", (char *)"clipboard", (char *)"-t", snap.text_type, NULL };
    char *const *argv = (be == CLIP_BACKEND_WL) ? argv_wl : argv_xc;

    Gui2LinuxChildOpts opts = { .timeout_ms = 150, .merge_stderr = false, .drain_to_eof = false };
    int code = 127;
    size_t got = gui2_linux_run_child((char *const *)argv, &opts, (char *)buf, (size_t)cap, &code);
    if (code == 124 || (code != 0 && got + 1u < (size_t)cap)) return 0;
    // TOCTOU guard: a password manager may have republished a concealed clip inside the 120 ms
    // inspect window. Re-read TARGETS now and discard the bytes rather than record a secret.
    g_clip_snap.until_ns = 0;
    ClipTypesSnap after = linux_clipboard_inspect(be);
    if (!after.valid || after.concealed) return 0;
    uint64_t n = (uint64_t)gui2_linux_utf8_floor(buf, got, (size_t)cap);
    if (n == 0 && code == 0 && out_empty_ok) *out_empty_ok = true;
    return n;
}

uint64_t switchblade_mac_read_clipboard(uint64_t host, uint8_t *buf, uint64_t cap) {
    if (gui2_linux_shell_is_headless(host)) return 0;
    return linux_read_clipboard_text(buf, cap, NULL);
}

// Matches macOS CLIP_IMG_MAX_COMPRESSED_BYTES and the write-side PNG limit.
#define OS_LIN_CLIP_IMG_MAX_BYTES   (16u * 1024u * 1024u)
#define OS_LIN_CLIP_IMG_TIMEOUT_MS  1500
#define OS_LIN_CLIP_IMG_BACKOFF_NS  2000000000uLL
#define OS_LIN_CLIP_SELF_ECHO_NS    2000000000uLL

static uint64_t g_last_clip_hash         = 0;
static bool     g_last_clip_oversize     = false;
static uint64_t g_last_img_hash          = 0;
static OsLinClipGenGate g_clip_gate      = { 0 };
static uint64_t g_self_text_hash         = 0;
static uint64_t g_self_img_hash          = 0;
static uint64_t g_self_write_until_ns    = 0;
static uint64_t g_img_backoff_until_ns   = 0;
static bool     g_img_oversize_logged    = false;

static bool linux_clip_begin_poll(ClipBackend be, bool is_img, uint64_t *out_gen) {
    bool changed = false;
    bool skip = os_lin_clip_gate_begin(&g_clip_gate, be == CLIP_BACKEND_WL, be == CLIP_BACKEND_XCLIP,
                                       is_img, &changed, out_gen);
    if (changed) {
        g_clip_snap.until_ns = 0;
        g_last_clip_hash = g_last_img_hash = g_img_backoff_until_ns = 0;
        g_img_oversize_logged = false;
    }
    return skip;
}
static char     g_clip_src_id[128]       = { 0 };
static char     g_clip_src_name[128]     = { 0 };

static void linux_capture_clip_source(uint64_t host) {
    g_clip_src_id[0] = '\0';
    g_clip_src_name[0] = '\0';
    if (gui2_linux_shell_is_headless(host)) return;
    (void)os_lin_active_app(g_clip_src_id, sizeof(g_clip_src_id),
                            g_clip_src_name, sizeof(g_clip_src_name));
}

// Allocate max + 2 bytes (one sentinel byte past max plus NUL) so an exact 16 MiB PNG hits EOF
// cleanly while anything larger unambiguously triggers `n > OS_LIN_CLIP_IMG_MAX_BYTES`.
static uint8_t *linux_read_clipboard_png(ClipBackend be, size_t *out_len, bool *out_oversize, bool *out_timeout) {
    if (out_len) *out_len = 0;
    if (out_oversize) *out_oversize = false;
    if (out_timeout) *out_timeout = false;
    char *argv_wl[] = { (char *)"wl-paste", (char *)"--type", (char *)"image/png", NULL };
    char *argv_xc[] = { (char *)"xclip", (char *)"-o", (char *)"-selection", (char *)"clipboard", (char *)"-t", (char *)"image/png", NULL };
    char *const *argv = (be == CLIP_BACKEND_WL) ? argv_wl : argv_xc;
    const size_t cap = OS_LIN_CLIP_IMG_MAX_BYTES + 2u;
    uint8_t *img = (uint8_t *)malloc(cap);
    if (!img) return NULL;
    Gui2LinuxChildOpts opts = { .timeout_ms = OS_LIN_CLIP_IMG_TIMEOUT_MS, .merge_stderr = false, .drain_to_eof = false };
    int code = 127;
    size_t n = gui2_linux_run_child(argv, &opts, (char *)img, cap, &code);
    if (n > OS_LIN_CLIP_IMG_MAX_BYTES) {
        if (out_oversize) *out_oversize = true;
        free(img);
        return NULL;
    }
    if (code == 124) {
        if (out_timeout) *out_timeout = true;
        free(img);
        return NULL;
    }
    if (code != 0 || n < 24u || img[0] != 0x89u || img[1] != 'P' || img[2] != 'N' || img[3] != 'G') {
        free(img);
        return NULL;
    }
    if (out_len) *out_len = n;
    return img;
}

uint64_t switchblade_mac_write_clipboard(uint64_t host, const uint8_t *text, uint64_t text_len) {
    if (gui2_linux_shell_is_headless(host)) return 0;
    ClipBackend be = pick_clip_write_backend();
    if (be == CLIP_BACKEND_NONE) return 0;
    char *argv_wl[] = { (char *)"wl-copy", NULL };
    char *argv_xc[] = { (char *)"xclip", (char *)"-i", (char *)"-selection", (char *)"clipboard", NULL };
    char *argv_xs[] = { (char *)"xsel", (char *)"-ib", NULL };
    char *const *argv = (be == CLIP_BACKEND_WL) ? argv_wl : (be == CLIP_BACKEND_XCLIP ? argv_xc : argv_xs);
    bool ok = linux_write_clipboard_argv((char *const *)argv, text, (size_t)text_len, 250);
    if (ok) {
        g_img_backoff_until_ns = 0;
        g_img_oversize_logged = false;
        g_last_img_hash = 0;
        g_self_img_hash = 0;
        g_last_clip_hash = (text && text_len > 0) ? os_lin_fnv1a_bytes(text, (size_t)text_len) : 0;
        g_self_text_hash = g_last_clip_hash;
        g_self_write_until_ns = g_last_clip_hash ? (os_lin_mono_ns() + OS_LIN_CLIP_SELF_ECHO_NS) : 0;
    }
    return ok ? 1u : 0u;
}

static uint64_t linux_finish_polled_png(uint64_t host, uint8_t *img, size_t n,
                                        const uint8_t *d, uint64_t dl, uint8_t *o, uint64_t oc) {
    uint64_t h = os_lin_fnv1a_bytes(img, n);
    if (h == g_last_img_hash) { free(img); return 0; }
    if (g_self_img_hash != 0 && h == g_self_img_hash && os_lin_mono_ns() <= g_self_write_until_ns) {
        g_self_img_hash = 0;
        g_last_img_hash = h;
        free(img);
        return 0;
    }
    g_last_img_hash = h;

    char dir[512]; os_lin_cstr_from_slice(dir, sizeof(dir), d, dl);
    char out_path[768];
    snprintf(out_path, sizeof(out_path), "%s/clip-%016llx.png", dir, (unsigned long long)h);
    if (!gui2_linux_write_private_bytes(out_path, img, n)) {
        free(img);
        return 0;
    }
    uint32_t pw = ((uint32_t)img[16] << 24) | ((uint32_t)img[17] << 16) | ((uint32_t)img[18] << 8) | img[19];
    uint32_t ph = ((uint32_t)img[20] << 24) | ((uint32_t)img[21] << 16) | ((uint32_t)img[22] << 8) | img[23];
    free(img);
    linux_capture_clip_source(host);
    int w = snprintf((char *)o, (size_t)oc, "%s\t%u\t%u\t%zu", out_path, pw, ph, n);
    return (w > 0 && (uint64_t)w < oc) ? (uint64_t)w : 0;
}

#define SB_WL_CLIP_OFFER_POLL
#include "wl_clip_offer.h"

uint64_t switchblade_mac_clipboard_sync(uint64_t host) {
    if (gui2_linux_shell_is_headless(host)) return 0;
    g_last_clip_hash = 0;
    g_last_clip_oversize = false;
    g_last_img_hash = 0;
    g_self_text_hash = 0;
    g_self_img_hash = 0;
    g_self_write_until_ns = 0;
    g_wl_offer_gate = (OsLinClipGenGate){ 0 };
    g_wl_offer_backoff_until_ns = 0;
    // No keyboard focus at startup means there is no offer to seed. Never map a
    // wl-paste helper window just to establish the initial generation.
    if (linux_clip_offer_active()) {
        (void)linux_clip_sync_from_offer();
        return 1;
    }
    ClipBackend be = pick_clip_read_backend();
    bool exact = false;
    uint64_t gen = os_lin_clip_selection_gen(be == CLIP_BACKEND_WL, be == CLIP_BACKEND_XCLIP, &exact);
    g_clip_gate = (OsLinClipGenGate){ .last_gen = gen };
    // Match the 64 KiB poll buffer so existing >4 KiB clips are skipped on startup.
    const size_t sync_cap = 65536u;
    uint8_t *tmp = (uint8_t *)malloc(sync_cap);
    if (tmp) {
        uint64_t n = switchblade_mac_read_clipboard(host, tmp, sync_cap);
        if (n > 0) g_last_clip_hash = os_lin_fnv1a_bytes(tmp, (size_t)n);
        free(tmp);
    }
    // Also seed g_last_img_hash so an existing PNG on the clipboard is skipped on startup.
    if (be == CLIP_BACKEND_WL || be == CLIP_BACKEND_XCLIP) {
        ClipTypesSnap snap = linux_clipboard_inspect(be);
        if (snap.valid && !snap.concealed && snap.has_png) {
            size_t n = 0;
            uint8_t *img = linux_read_clipboard_png(be, &n, NULL, NULL);
            if (img) { g_last_img_hash = os_lin_fnv1a_bytes(img, n); free(img); }
        }
    }
    if (exact && gen != 0) os_lin_clip_gate_done(&g_clip_gate, gen, true, true);
    return 1;
}

uint64_t switchblade_mac_clipboard_poll(uint64_t host, uint8_t *buf, uint64_t cap) {
    if (!buf || cap == 0 || gui2_linux_shell_is_headless(host)) return 0;
    if (linux_clip_offer_active()) return linux_clip_poll_offer_text(host, buf, cap);
    ClipBackend be = pick_clip_read_backend();
    uint64_t gen = 0;
    if (be == CLIP_BACKEND_NONE) return 0;
    if (linux_clip_begin_poll(be, false, &gen)) return 0;
    ClipTypesSnap snap = linux_clipboard_inspect(be);
    if (snap.empty || (snap.valid && snap.concealed)) {
        g_last_clip_hash = g_last_img_hash = 0;
        os_lin_clip_gate_done(&g_clip_gate, gen, true, true);
        return 0;
    }
    if (!snap.valid) return 0;
    if (!snap.has_text) {
        g_last_clip_hash = 0;
        os_lin_clip_gate_done(&g_clip_gate, gen, true, !snap.has_png);
        return 0;
    }
    if (!snap.has_png) { g_last_img_hash = 0; os_lin_clip_gate_done(&g_clip_gate, gen, false, true); }
    bool empty_ok = false;
    uint64_t n = linux_read_clipboard_text(buf, cap, &empty_ok);
    if (n == 0) {
        if (empty_ok) { g_last_clip_hash = 0; os_lin_clip_gate_done(&g_clip_gate, gen, true, false); }
        return 0;
    }
    os_lin_clip_gate_done(&g_clip_gate, gen, true, false);
    uint64_t h = os_lin_fnv1a_bytes(buf, (size_t)n);
    if (h == g_last_clip_hash) return 0;
    if (g_self_text_hash != 0 && h == g_self_text_hash && os_lin_mono_ns() <= g_self_write_until_ns) {
        g_self_text_hash = 0; g_last_clip_hash = h; return 0;
    }
    g_last_clip_hash = h;
    linux_capture_clip_source(host);
    return n;
}

uint64_t switchblade_mac_clipboard_poll_image(uint64_t host, const uint8_t *d, uint64_t dl, uint8_t *o, uint64_t oc) {
    if (!d || dl == 0 || !o || oc == 0 || gui2_linux_shell_is_headless(host)) return 0;
    if (linux_clip_offer_active()) return linux_clip_poll_offer_image(host, d, dl, o, oc);
    ClipBackend be = pick_clip_read_backend();
    uint64_t gen = 0;
    if (be != CLIP_BACKEND_WL && be != CLIP_BACKEND_XCLIP) return 0;
    if (linux_clip_begin_poll(be, true, &gen)) return 0;
    ClipTypesSnap snap = linux_clipboard_inspect(be);
    if (snap.empty || (snap.valid && snap.concealed)) {
        g_last_clip_hash = g_last_img_hash = 0;
        os_lin_clip_gate_done(&g_clip_gate, gen, true, true);
        return 0;
    }
    if (!snap.valid || !snap.has_png) {
        if (snap.valid) {
            g_last_img_hash = g_img_backoff_until_ns = 0; g_img_oversize_logged = false;
            os_lin_clip_gate_done(&g_clip_gate, gen, !snap.has_text, true);
        }
        return 0;
    }
    if (!snap.has_text) g_last_clip_hash = 0;
    else if (g_last_clip_hash != 0) { os_lin_clip_gate_done(&g_clip_gate, gen, false, true); return 0; }
    if (g_img_backoff_until_ns > os_lin_mono_ns()) return 0;

    size_t n = 0;
    bool oversize = false, timed_out = false;
    uint8_t *img = linux_read_clipboard_png(be, &n, &oversize, &timed_out);
    if (oversize) {
        g_img_backoff_until_ns = os_lin_mono_ns() + OS_LIN_CLIP_IMG_BACKOFF_NS;
        os_lin_clip_gate_done(&g_clip_gate, gen, false, true);
        if (!g_img_oversize_logged || os_lin_debug_on()) {
            g_img_oversize_logged = true;
            fprintf(stderr, "switchblade: skipping clipboard image larger than %u MiB\n",
                    (unsigned)(OS_LIN_CLIP_IMG_MAX_BYTES / (1024u * 1024u)));
        }
        return 0;
    }
    if (timed_out) { g_clip_snap = (ClipTypesSnap){ .until_ns = os_lin_mono_ns() + 1000000000uLL }; return 0; }
    if (!img) return 0;
    g_img_oversize_logged = false;

    g_clip_snap.until_ns = 0;
    ClipTypesSnap after = linux_clipboard_inspect(be);
    if (!after.valid || after.concealed) {
        if (after.valid) os_lin_clip_gate_done(&g_clip_gate, gen, true, true);
        free(img); return 0;
    }
    os_lin_clip_gate_done(&g_clip_gate, gen, false, true);
    return linux_finish_polled_png(host, img, n, d, dl, o, oc);
}

uint64_t switchblade_mac_clipboard_source(uint64_t host, uint8_t *o, uint64_t oc) {
    if (!o || oc == 0 || gui2_linux_shell_is_headless(host)) return 0;
    if (g_clip_src_id[0] == '\0' && g_clip_src_name[0] == '\0') return 0;
    int w = snprintf((char *)o, (size_t)oc, "%s\t%s", g_clip_src_id, g_clip_src_name);
    if (w <= 0) return 0;
    size_t n = (uint64_t)w < oc ? (size_t)w : (size_t)(oc - 1u);
    return (uint64_t)gui2_linux_utf8_floor(o, n, (size_t)oc);
}

uint64_t switchblade_mac_write_clipboard_image(uint64_t host, const uint8_t *p, uint64_t pl) {
    if (gui2_linux_shell_is_headless(host)) return 0;
    ClipBackend be = pick_clip_write_backend();
    if (be != CLIP_BACKEND_WL && be != CLIP_BACKEND_XCLIP) return 0;
    char path[1024]; os_lin_cstr_from_slice(path, sizeof(path), p, pl);
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return 0;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        (uint64_t)st.st_size > OS_LIN_CLIP_IMG_MAX_BYTES) {
        close(fd);
        return 0;
    }
    size_t want = (size_t)st.st_size;
    uint8_t *buf = (uint8_t *)malloc(want);
    if (!buf) { close(fd); return 0; }
    size_t got = 0;
    while (got < want) {
        ssize_t r = read(fd, buf + got, want - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (r == 0) break;
        got += (size_t)r;
    }
    close(fd);
    if (got != want) { free(buf); return 0; }
    char *argv_wl[] = { (char *)"wl-copy", (char *)"--type", (char *)"image/png", NULL };
    char *argv_xc[] = { (char *)"xclip", (char *)"-i", (char *)"-selection", (char *)"clipboard", (char *)"-t", (char *)"image/png", NULL };
    char *const *argv = (be == CLIP_BACKEND_WL) ? argv_wl : argv_xc;
    bool ok = linux_write_clipboard_argv((char *const *)argv, buf, got, 1000);
    if (ok) {
        g_img_backoff_until_ns = 0;
        g_img_oversize_logged = false;
        g_last_clip_hash = 0;
        g_self_text_hash = 0;
        g_last_img_hash = os_lin_fnv1a_bytes(buf, got);
        g_self_img_hash = g_last_img_hash;
        g_self_write_until_ns = os_lin_mono_ns() + OS_LIN_CLIP_SELF_ECHO_NS;
    }
    free(buf);
    return ok ? 1u : 0u;
}

uint64_t switchblade_mac_write_clipboard_file(uint64_t host, const uint8_t *p, uint64_t pl) {
    if (!p || pl == 0 || pl >= 2048u || gui2_linux_shell_is_headless(host)) return 0;
    ClipBackend be = pick_clip_write_backend();
    if (be != CLIP_BACKEND_WL && be != CLIP_BACKEND_XCLIP) return 0;
    char raw_path[2048];
    os_lin_cstr_from_slice(raw_path, sizeof(raw_path), p, pl);
    if (raw_path[0] == '\0') return 0;
    struct stat st;
    if (stat(raw_path, &st) != 0) return 0;
    char abs_buf[PATH_MAX];
    const char *src_path = raw_path;
    if (raw_path[0] != '/') {
        if (!realpath(raw_path, abs_buf)) return 0;
        src_path = abs_buf;
    }

    static const char kHex[] = "0123456789ABCDEF";
    char uri[6400];
    memcpy(uri, "file://", 7u);
    size_t ulen = 7u;
    for (size_t i = 0; src_path[i] != '\0'; i++) {
        uint8_t c = (uint8_t)src_path[i];
        bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                          (c >= '0' && c <= '9') || c == '-' || c == '.' ||
                          c == '_' || c == '~' || c == '/';
        if (unreserved) {
            if (ulen + 4u >= sizeof(uri)) return 0;
            uri[ulen++] = (char)c;
        } else {
            if (ulen + 6u >= sizeof(uri)) return 0;
            uri[ulen++] = '%';
            uri[ulen++] = kHex[(c >> 4) & 0xFu];
            uri[ulen++] = kHex[c & 0xFu];
        }
    }
    uri[ulen++] = '\r';
    uri[ulen++] = '\n';
    uri[ulen] = '\0';

    char *argv_wl[] = { (char *)"wl-copy", (char *)"--type", (char *)"text/uri-list", NULL };
    char *argv_xc[] = { (char *)"xclip", (char *)"-selection", (char *)"clipboard", (char *)"-t", (char *)"text/uri-list", (char *)"-i", NULL };
    char *const *argv = (be == CLIP_BACKEND_WL) ? argv_wl : argv_xc;
    bool ok = linux_write_clipboard_argv((char *const *)argv, (const uint8_t *)uri, ulen, 250);
    if (ok) { g_last_clip_hash = 0; g_last_img_hash = 0; }
    return ok ? 1u : 0u;
}

#define OS_LIN_LEFT_KEYS_MAX     1024uLL
#define OS_LIN_LEFT_KEY_CHUNK    64u
#define OS_LIN_PASTE_DELAY_NS    90000000L
#define OS_LIN_ARROW_DELAY_NS    50000000L
// Finish the helper before the queue's three-second lost-event timeout.
#define OS_LIN_PASTE_TIMEOUT_MS  2000
#ifndef SWITCHBLADE_MENU_PASTE_DISPATCHED
#define SWITCHBLADE_MENU_PASTE_DISPATCHED 412
#endif

typedef enum {
    PASTE_TOOL_NONE    = 0,
    PASTE_TOOL_WTYPE   = 1,
    PASTE_TOOL_YDOTOOL = 2,
    PASTE_TOOL_XDOTOOL = 3,
} PasteTool;

typedef struct {
    uint64_t  host;
    uint64_t  cursor_back;
    int32_t   ticket;
    PasteTool tool;
} LinuxPasteJob;

static _Atomic uint32_t g_paste_ticket = 2u;

static int32_t os_lin_next_paste_ticket(void) {
    uint32_t cur = atomic_load_explicit(&g_paste_ticket, memory_order_relaxed);
    for (;;) {
        uint32_t next = (cur >= (uint32_t)INT32_MAX) ? 2u : (cur + 1u);
        if (atomic_compare_exchange_weak_explicit(
                &g_paste_ticket, &cur, next, memory_order_relaxed, memory_order_relaxed)) {
            return (int32_t)cur;
        }
    }
}

static void os_lin_sleep_ns(long ns) {
    struct timespec req = { .tv_sec = 0, .tv_nsec = ns };
    struct timespec rem = { 0, 0 };
    while (nanosleep(&req, &rem) < 0 && errno == EINTR) {
        req = rem;
    }
}

static bool os_lin_run_paste_cmd(char *const argv[]) {
    Gui2LinuxChildOpts opts = {
        .timeout_ms = OS_LIN_PASTE_TIMEOUT_MS,
        .merge_stderr = false,
        .drain_to_eof = true,
    };
    char sink[64];
    int code = 127;
    (void)gui2_linux_run_child(argv, &opts, sink, sizeof(sink), &code);
    return code == 0;
}

// Returns PASTE_TOOL_NONE when no paste can be synthesized: under Wayland only wtype or ydotool
// can inject into a native client, so a missing pair means the paste-back must fail immediately.
static PasteTool pick_paste_tool(void) {
    const char *wl = getenv("WAYLAND_DISPLAY");
    bool is_wl = wl != NULL && wl[0] != '\0';
    if (is_wl && os_lin_has_cmd("wtype")) return PASTE_TOOL_WTYPE;
    if (is_wl && os_lin_has_cmd("ydotool")) return PASTE_TOOL_YDOTOOL;
    // xdotool only reaches X11 clients; under Wayland it cannot deliver the paste.
    if (!is_wl && os_lin_has_cmd("xdotool")) return PASTE_TOOL_XDOTOOL;
    return PASTE_TOOL_NONE;
}

// Inject `n` Left presses in chunks of OS_LIN_LEFT_KEY_CHUNK through the already-selected injector.
// Bounded direct fork + execvp via gui2_linux_run_child: no /bin/sh, and one argv array stays on the stack.
static void os_lin_inject_left_keys(uint64_t host, PasteTool tool, uint64_t n) {
    while (n > 0uLL) {
        if (gui2_linux_shell_is_headless(host)) return;
        uint64_t chunk = n > OS_LIN_LEFT_KEY_CHUNK ? OS_LIN_LEFT_KEY_CHUNK : n;
        char *argv[136];
        size_t k = 0;
        if (tool == PASTE_TOOL_WTYPE) {
            argv[k++] = (char *)"wtype";
            for (uint64_t i = 0; i < chunk; i++) {
                argv[k++] = (char *)"-k";
                argv[k++] = (char *)"Left";
            }
        } else if (tool == PASTE_TOOL_YDOTOOL) {
            argv[k++] = (char *)"ydotool";
            argv[k++] = (char *)"key";
            for (uint64_t i = 0; i < chunk; i++) {
                argv[k++] = (char *)"105:1";
                argv[k++] = (char *)"105:0";
            }
        } else if (tool == PASTE_TOOL_XDOTOOL) {
            argv[k++] = (char *)"xdotool";
            argv[k++] = (char *)"key";
            argv[k++] = (char *)"--clearmodifiers";
            for (uint64_t i = 0; i < chunk; i++) argv[k++] = (char *)"Left";
        } else {
            return;
        }
        argv[k] = NULL;
        if (!os_lin_run_paste_cmd(argv)) return;
        n -= chunk;
    }
}

// Wait 90ms so Switchblade hides and focus returns to the previous window, dispatch Ctrl+V via
// gui2_linux_run_child in this worker thread (never posting events from a forked child), step the
// caret back for {cursor} when requested, and post one signed PasteDispatched event if the host lives.
static void *paste_dispatch_thread(void *arg) {
    LinuxPasteJob job = *(LinuxPasteJob *)arg;
    free(arg);
    os_lin_sleep_ns(OS_LIN_PASTE_DELAY_NS);
    if (gui2_linux_shell_is_headless(job.host)) return NULL;

    char *argv_wl[] = { (char *)"wtype", (char *)"-M", (char *)"ctrl", (char *)"-k", (char *)"v", (char *)"-m", (char *)"ctrl", NULL };
    char *argv_yd[] = { (char *)"ydotool", (char *)"key", (char *)"29:1", (char *)"47:1", (char *)"47:0", (char *)"29:0", NULL };
    char *argv_xd[] = { (char *)"xdotool", (char *)"key", (char *)"--clearmodifiers", (char *)"ctrl+v", NULL };
    char *const *argv = NULL;
    if (job.tool == PASTE_TOOL_WTYPE) argv = argv_wl;
    else if (job.tool == PASTE_TOOL_YDOTOOL) argv = argv_yd;
    else if (job.tool == PASTE_TOOL_XDOTOOL) argv = argv_xd;

    bool ok = argv != NULL && os_lin_run_paste_cmd(argv);
    if (ok && job.cursor_back > 0uLL && job.cursor_back <= OS_LIN_LEFT_KEYS_MAX) {
        os_lin_sleep_ns(OS_LIN_ARROW_DELAY_NS);
        os_lin_inject_left_keys(job.host, job.tool, job.cursor_back);
    }
    if (job.host != 0uLL && !gui2_linux_shell_is_headless(job.host)) {
        gui2_linux_shell_post_menu(job.host, SWITCHBLADE_MENU_PASTE_DISPATCHED,
                                   ok ? job.ticket : -job.ticket);
    }
    return NULL;
}

// Spawn a detached worker and return its unique ticket in 2..INT32_MAX, or 0 on immediate rejection.
// With `cursor_back` in 1..1024 the worker Ctrl+Vs, waits for the paste to land, then steps
// the caret back with that many Left presses (a {cursor} snippet marker).
static uint64_t spawn_delayed_ctrl_v(uint64_t host, PasteTool tool, uint64_t cursor_back) {
    if (host == 0uLL || tool == PASTE_TOOL_NONE) return 0uLL;
    LinuxPasteJob *job = (LinuxPasteJob *)malloc(sizeof(*job));
    if (!job) return 0uLL;
    int32_t ticket = os_lin_next_paste_ticket();
    job->host = host;
    job->cursor_back = cursor_back;
    job->ticket = ticket;
    job->tool = tool;
    pthread_t th;
    if (pthread_create(&th, NULL, paste_dispatch_thread, job) != 0) {
        free(job);
        return 0uLL;
    }
    pthread_detach(th);
    return (uint64_t)ticket;
}

uint64_t switchblade_mac_ax_paste_back(uint64_t h, const uint8_t *b, uint64_t l, uint64_t cursor_back) {
    if (h == 0uLL || gui2_linux_shell_is_headless(h)) return 0;
    PasteTool tool = pick_paste_tool();
    if (tool == PASTE_TOOL_NONE) return 0;
    if (!switchblade_mac_write_clipboard(h, b, l)) return 0;
    return spawn_delayed_ctrl_v(h, tool, cursor_back);
}

uint64_t switchblade_mac_clipboard_set_secret(const uint8_t *text, uint64_t text_len) {
    if (!text || text_len == 0) return 0u;
    const char *wl = getenv("WAYLAND_DISPLAY");
    const char *x11 = getenv("DISPLAY");
    bool ok = false;
    if (wl && wl[0]) {
        if (!os_lin_has_cmd("wl-copy") || !os_lin_wl_copy_supports_sensitive()) {
            fprintf(stderr, "switchblade: refusing to copy secret without concealment (requires wl-clipboard 2.3+ with wl-copy --sensitive)\n");
            return 0u;
        }
        char *argv[] = { (char *)"wl-copy", (char *)"--sensitive", NULL };
        ok = linux_write_clipboard_argv(argv, text, (size_t)text_len, 250);
    } else if (x11 && x11[0]) {
        // xclip/xsel only advertise a single target; serve CLIPBOARD via libxcb with concealment hints.
        ok = os_lin_x11_set_secret(text, (size_t)text_len);
    }
    if (ok) {
        g_clip_snap.until_ns = 0;
        g_last_clip_hash = os_lin_fnv1a_bytes(text, (size_t)text_len);
    }
    return ok ? 1u : 0u;
}

uint64_t switchblade_mac_ax_paste_back_image(uint64_t h, const uint8_t *p, uint64_t pl) {
    if (h == 0uLL || gui2_linux_shell_is_headless(h)) return 0;
    PasteTool tool = pick_paste_tool();
    if (tool == PASTE_TOOL_NONE) return 0;
    if (!switchblade_mac_write_clipboard_image(h, p, pl)) return 0;
    return spawn_delayed_ctrl_v(h, tool, 0uLL);
}

// Rich flavors (#182): Linux keeps plain text only, so nothing is read and writes and pastes carry the text alone.
uint64_t switchblade_mac_clipboard_read_rich(uint64_t h, uint64_t fmt, uint8_t *out, uint64_t cap) {
    (void)h; (void)fmt; (void)out; (void)cap;
    return 0;
}

uint64_t switchblade_mac_write_clipboard_rich(uint64_t h, const uint8_t *t, uint64_t tl, const uint8_t *r, uint64_t rl, const uint8_t *m, uint64_t ml) {
    (void)r; (void)rl; (void)m; (void)ml;
    return switchblade_mac_write_clipboard(h, t, tl);
}

uint64_t switchblade_mac_ax_paste_back_rich(uint64_t h, const uint8_t *t, uint64_t tl, const uint8_t *r, uint64_t rl, const uint8_t *m, uint64_t ml) {
    (void)r; (void)rl; (void)m; (void)ml;
    return switchblade_mac_ax_paste_back(h, t, tl, 0uLL);
}

uint64_t switchblade_mac_ax_paste_back_secret(uint64_t h, const uint8_t *b, uint64_t l) {
    if (h == 0uLL || gui2_linux_shell_is_headless(h)) return 0;
    PasteTool tool = pick_paste_tool();
    if (tool == PASTE_TOOL_NONE || !switchblade_mac_clipboard_set_secret(b, l)) return 0;
    return spawn_delayed_ctrl_v(h, tool, 0uLL);
}
