/* Linux-only AT-SPI integration test. Requires dbus-daemon and libsystemd-dev.
   clang -std=c11 -O2 -Wall -Wextra -Werror -Ilibs/gui2/linux -Ilibs/ui/mac \
     -Ilibs/switchblade_host/mac tests/ai_selection_linux_test.c libs/gui2/linux/os_linux.c \
     -lsystemd -ldl -pthread -o .build/ai_selection_linux_test
   env -i HOME="$(mktemp -d)" PATH=/usr/bin:/bin .build/ai_selection_linux_test
*/

// Creates two private Unix buses without service activation directories. The
// provider is a separate process so PID and same-user checks run unchanged.
#define _GNU_SOURCE
#include "os_linux_internal.h"
#include <assert.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <systemd/sd-bus.h>

uint64_t switchblade_mac_ai_edit_capture(uint64_t);
uint64_t switchblade_mac_ai_edit_context(uint64_t, uint8_t *, uint64_t);
uint64_t switchblade_mac_ai_cancel_selection(uint64_t, uint64_t);
uint64_t switchblade_mac_ai_selection_handoff(uint64_t, uint64_t);
uint64_t switchblade_mac_ai_replace_selection(uint64_t, uint64_t, const uint8_t *, uint64_t, const uint8_t *, uint64_t);
uint64_t switchblade_mac_ai_replace_status(uint64_t, uint64_t);

#define HOST 42u
#define SRC "Crème 🦊"
#define DST "Pêche🌿"
#define VIEW_SRC "Crème\n🦊"
#define VIEW_DST "Frisch\n🌿"
#define ROOT "/org/a11y/atspi/accessible/root"
#define WIN "/org/a11y/atspi/accessible/1"
#define FIELD "/org/a11y/atspi/accessible/2"
#define OTHER "/org/a11y/atspi/accessible/3"
#define WINDOW2 "/org/a11y/atspi/accessible/4"

enum Scenario {
    OK, PARTIAL, CHANGED, CHANGED_RANGE, CHANGED_FIELD, BLUR, AMBIGUOUS,
    EMPTY, MULTIPLE, PASSWORD, SECRET, LONG, BAD_COUNT, BAD_STATE,
    READ_ONLY, RICH, NON_GTK, NO_REPLY, DELAY, UNCERTAIN, DENIED,
    WRONG_CARET, WRONG_LENGTH, WRONG_REPLY, LOST_FOCUS, RESELECTED, REVISED,
    TERMINAL, MULTILINE, LONG_BYTES, AMBIGUOUS_WINDOW, LOOP, NOT_FULL, MANAGER,
    SWITCH_OWNER, SWITCH_WINDOW, SWITCH_ROLE, LATE_APPEND, LATE_MOVE, LATE_BLUR, LATE_PASSWORD,
    GTK_TEXT, GTK_MULTIPLE_ACTIONS, GTK_WRONG_ACTION, GTK_NO_LINE, GTK_AMBIGUOUS,
    NO_CHILD_REPLY, NO_STATE_REPLY,
    GTK_VIEW, VIEW_TAG, VIEW_SHORT, VIEW_SENTINEL, VIEW_HIDDEN, VIEW_LOCKED, VIEW_UNKNOWN, VIEW_REVISED,
    VIEW_NO_TEXT, VIEW_PARTIAL, VIEW_NO_ENABLED, VIEW_LATE_TAG, VIEW_BAD_CARET,
    GTK4_VIEW, GTK4_ENTRY_ACTION, GTK4_INNER_TAG, GTK4_LATE_TAG, GTK4_SHORT_RUN, GTK4_LAST_BLUR,
    GTK4_LAST_SWITCH, GTK4_LAST_SECRET, GTK4_INSENSITIVE, GTK4_UNDO, GTK4_REDO, GTK4_LATE_HISTORY,
    SLICE, SLICE_START, SLICE_END, SLICE_CARET_DENIED, SLICE_CARET_MOVED, SLICE_NEW_SELECTION,
    SLICE_HISTORY, SLICE_REDO, SLICE_LONG, SLICE_HIDDEN, SLICE_DISAGREE,
    SLICE_SHORT, SLICE_MOVE, SLICE_PREFIX, SLICE_SUFFIX, SLICE_LATE_UNDO, SLICE_LATE_TAG,
    SLICE_LATE_CHANGE, SLICE_WRONG_RECEIPT, SLICE_LOST_FOCUS, SLICE_TRUNCATED
};

static bool gtk4_view(int s) { return s >= GTK4_VIEW && s <= SLICE_TRUNCATED; }
static bool text_view(int s) { return (s >= GTK_VIEW && s <= VIEW_BAD_CARET) || gtk4_view(s); }

typedef struct {
    atomic_int scenario, reads, writes, ranges, delayed, applied, post_reads, in_flight, anchored, last_text;
    atomic_int source_reads, scans, whole_reads, caret_reads, caret_moves;
    atomic_bool hold_range, revised, focus_gap, hold_blur;
} Fixture;

static Fixture *fixture;
static char session[512], accessibility[512];
static const char *registry, *owner, *other_owner;
static pthread_mutex_t mut = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ready = PTHREAD_COND_INITIALIZER;
static unsigned wakes;
static unsigned seen;
static atomic_bool headless;

#include "ai_selection_linux_partial.h"

bool gui2_linux_shell_is_headless(uint64_t h) { return h != HOST || headless; }
uint64_t gui2_linux_shell_set_panel_height(uint64_t h, uint64_t p, bool sync) {
    (void)h; (void)p; (void)sync; abort();
}
uint64_t switchblade_mac_ax_paste_back(uint64_t h, const uint8_t *b, uint64_t n, uint64_t back) {
    (void)h; (void)b; (void)n; (void)back; abort();
}
void gui2_linux_shell_post_menu(uint64_t h, int32_t type, int32_t data) {
    assert(h == HOST && type == GUI2_MENU_CONTEXT_READY && data == 0);
    pthread_mutex_lock(&mut);
    wakes++;
    pthread_cond_signal(&ready);
    pthread_mutex_unlock(&mut);
}

static void await_wake(void) {
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += 3;
    pthread_mutex_lock(&mut);
    while (wakes <= seen) assert(!pthread_cond_timedwait(&ready, &mut, &until));
    assert(wakes == ++seen);
    pthread_mutex_unlock(&mut);
}

static pid_t private_bus(char *address, const char *name) {
    int config = memfd_create("test-bus", 0), pipefd[2];
    assert(config >= 0 && pipe(pipefd) == 0);
    assert(dprintf(config, "<busconfig><type>session</type><listen>unix:path=%s/%s</listen>"
                   "<auth>EXTERNAL</auth><policy context=\"default\"><allow user=\"*\"/>"
                   "<allow own=\"*\"/><allow send_destination=\"*\"/>"
                   "<allow receive_sender=\"*\"/></policy></busconfig>", getenv("HOME"), name) > 0);
    assert(lseek(config, 0, SEEK_SET) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        assert(prctl(PR_SET_PDEATHSIG, SIGTERM) == 0);
        char option[64];
        snprintf(option, sizeof(option), "--config-file=/proc/self/fd/%d", config);
        assert(dup2(pipefd[1], 1) == 1);
        close(pipefd[0]);
        close(pipefd[1]);
        execl("/usr/bin/dbus-daemon", "dbus-daemon", option,
              "--nofork", "--print-address=1", (char *)NULL);
        _exit(127);
    }
    close(config);
    close(pipefd[1]);
    FILE *f = fdopen(pipefd[0], "r");
    assert(f && fgets(address, 512, f));
    fclose(f);
    address[strcspn(address, "\n")] = 0;
    assert(!strncmp(address, "unix:path=", 10));
    return child;
}

static int respond(sd_bus_message *m, void *data, sd_bus_error *error) {
    (void)data; (void)error;
    const char *method = sd_bus_message_get_member(m), *path = sd_bus_message_get_path(m);
    int s = fixture->scenario, applied = fixture->applied;
    // Single-line edits shrink from seven to six characters. Text views grow to eight.
    int written_chars = text_view(s) ? 8 : 6;
    if (s >= SLICE) {
        int rc = slice_reply(m, method, s, applied);
        if (rc) return rc;
    }
    const char *app = s == SWITCH_OWNER ? other_owner : owner;
    const char *window = s == SWITCH_WINDOW ? WINDOW2 : WIN;
    if (!strcmp(method, "GetAddress")) return sd_bus_reply_method_return(m, "s", accessibility);
    if (!strcmp(method, "GetChildren")) {
        if (s == NO_CHILD_REPLY) return 1;
        if (!strcmp(path, ROOT)) {
            const char *dest = sd_bus_message_get_destination(m);
            if (!strcmp(dest, registry)) fixture->scans++;
            if (s == AMBIGUOUS_WINDOW && !strcmp(dest, owner))
                return sd_bus_reply_method_return(m, "a(so)", 2u, owner, WIN, owner, WIN);
            if (!strcmp(dest, app) && !strcmp(sd_bus_message_get_interface(m), "org.a11y.atspi.Accessible"))
                return sd_bus_reply_method_return(m, "a(so)", 1u, app, window);
            return sd_bus_reply_method_return(m, "a(so)", 1u, app, ROOT);
        }
        if (s == LOOP) return sd_bus_reply_method_return(m, "a(so)", 1u, owner, WIN);
        if (!strcmp(path, window)) {
            if (s == AMBIGUOUS) return sd_bus_reply_method_return(m, "a(so)", 2u, owner, FIELD, owner, OTHER);
            return sd_bus_reply_method_return(m, "a(so)", 1u, app, s == CHANGED_FIELD ? OTHER : FIELD);
        }
        return sd_bus_reply_method_return(m, "a(so)", 0u);
    }
    if (!strcmp(method, "GetState")) {
        if (s == NO_STATE_REPLY) return 1;
        uint32_t state = s == GTK4_LAST_SWITCH && fixture->source_reads == 4 ? 0 : 1u << 1;
        // On successive registry walks, return no active window, then an
        // active window without focus, then the scenario's actual focus.
        if (fixture->focus_gap && fixture->scans == 1) state = 0;
        if (strcmp(path, window)) {
            state = (1u << 7) | (1u << 8) | (1u << 24) | (1u << 25) | (1u << 26) | (1u << 30);
            if (s != BLUR && !(s == LOST_FOCUS && applied) && !(s == LATE_BLUR && fixture->last_text)) state |= 1u << 12;
            if (fixture->focus_gap && fixture->scans == 2) state &= ~(1u << 12);
            if (fixture->hold_blur && fixture->scans == 2) {
                fixture->delayed = 1;
                while (fixture->hold_blur) usleep(50);
            }
            if (s == MULTILINE) state |= 1u << 17;
            if (s == GTK_NO_LINE || s == GTK_AMBIGUOUS) state &= ~(1u << 26);
            if (s == GTK_AMBIGUOUS) state &= ~(1u << 8);
            if (text_view(s)) state = (state & ~(1u << 26)) | (1u << 17) | (1u << 11);
            if (s == VIEW_NO_ENABLED || gtk4_view(s)) state &= ~(1u << 8);
            if (s == GTK4_INSENSITIVE) state &= ~(1u << 24);
            if ((s == GTK4_LAST_BLUR && fixture->source_reads == 4) || (s == SLICE_LOST_FOCUS && applied))
                state &= ~(1u << 12);
            if (s == BAD_STATE) return sd_bus_reply_method_return(m, "au", 1u, state);
        }
        return sd_bus_reply_method_return(m, "au", 2u, state, s == READ_ONLY ? 1u << 11 : 0u);
    }
    if (!strcmp(method, "GetRole")) {
        if (s == NO_REPLY) return 1;
        if (s == DELAY) { fixture->delayed = 1; usleep(65000); }
        if (s == LATE_PASSWORD && fixture->last_text) return sd_bus_reply_method_return(m, "u", 40u);
        if ((s >= GTK_TEXT && s <= GTK_AMBIGUOUS) || text_view(s)) return sd_bus_reply_method_return(m, "u", 61u);
        return sd_bus_reply_method_return(m, "u", s == PASSWORD ? 40u : s == TERMINAL ? 60u : s == SWITCH_ROLE ? 61u : 79u);
    }
    if (!strcmp(method, "GetActions")) {
        if (s == GTK4_UNDO || s == GTK4_REDO || (s == GTK4_LATE_HISTORY && fixture->source_reads == 4))
            return sd_bus_reply_method_return(m, "a(sss)", 3u, "text.clear", "", "", "selection.delete", "", "",
                                              s == GTK4_REDO ? "text.redo" : "text.undo", "", "");
        assert(!fixture->anchored && (!text_view(s) || gtk4_view(s)));
        if (gtk4_view(s) && s != GTK4_ENTRY_ACTION)
            return sd_bus_reply_method_return(m, "a(sss)", 2u, "text.clear", "", "", "selection.delete", "", "");
        if (s == GTK_MULTIPLE_ACTIONS)
            return sd_bus_reply_method_return(m, "a(sss)", 2u, "Activate", "", "", "selection.delete", "", "");
        return sd_bus_reply_method_return(m, "a(sss)", 1u, s == GTK_WRONG_ACTION ? "click" : "Activate", "", "");
    }
    if (!strcmp(method, "GetAttributes")) {
        assert(!fixture->anchored);
        if (s == SECRET || (s == GTK4_LAST_SECRET && fixture->source_reads == 4))
            return sd_bus_reply_method_return(m, "a{ss}", 1u, "input-type", "password");
        return sd_bus_reply_method_return(m, "a{ss}", 0u);
    }
    if (!strcmp(method, "GetAttributeRun")) {
        assert(text_view(s) && !fixture->anchored && !strcmp(sd_bus_message_get_interface(m), "org.a11y.atspi.Text"));
        int offset, defaults;
        assert(sd_bus_message_read(m, "ib", &offset, &defaults) > 0);
        int len = s == VIEW_SHORT || s == GTK4_SHORT_RUN ? 3 : applied ? written_chars : 7;
        if (gtk4_view(s) && !defaults) {
            assert(offset >= 0 && offset < len);
            if (offset == 4 && (s == GTK4_INNER_TAG || (s == GTK4_LATE_TAG && fixture->last_text)))
                return sd_bus_reply_method_return(m, "a{ss}ii", 1u, "invisible", "true", 4, 5);
            return sd_bus_reply_method_return(m, "a{ss}ii", 0u, 0, 0);
        }
        assert(offset == 0);
        if (defaults) {
            if (s == VIEW_UNKNOWN) return sd_bus_reply_method_return(m, "a{ss}ii", 0u, 0, len);
            return sd_bus_reply_method_return(m, "a{ss}ii", 2u, "editable", s == VIEW_LOCKED ? "false" : "true",
                                              "invisible", s == VIEW_HIDDEN ? "true" : "false", 0, len);
        }
        if (s == VIEW_REVISED && fixture->source_reads == 3) fixture->revised = true;
        if (s == VIEW_TAG || (s == VIEW_LATE_TAG && fixture->last_text))
            return sd_bus_reply_method_return(m, "a{ss}ii", 1u, "weight", "700", 0, len);
        return sd_bus_reply_method_return(m, "a{ss}ii", 0u, 0, s == VIEW_SENTINEL ? 0 : len);
    }
    if (!strcmp(method, "GetNSelections"))
        return sd_bus_reply_method_return(m, "i", s == MULTIPLE ? 2 : s == EMPTY || (applied && s != RESELECTED) ? 0 : 1);
    if (!strcmp(method, "GetSelection")) {
        int index;
        assert(sd_bus_message_read(m, "i", &index) > 0 && !index);
        int begin = s == PARTIAL || s == VIEW_PARTIAL || (s == CHANGED_RANGE && fixture->ranges > 0) ||
                    (s == LATE_MOVE && fixture->last_text) ? 2 : 0;
        fixture->ranges++;
        while (fixture->hold_range) usleep(50);
        return sd_bus_reply_method_return(m, "ii", begin, begin + (s == LONG ? 17000 : s == LONG_BYTES ? 5000 : applied ? written_chars : 7));
    }
    if (!strcmp(method, "Get")) {
        const char *iface, *property;
        assert(sd_bus_message_read(m, "ss", &iface, &property) > 0);
        if (!strcmp(property, "Name")) {
            assert(!strcmp(path, ROOT));
            return sd_bus_reply_method_return(m, "v", "s", s == MANAGER ? "KeePassXC" : "Test Editor");
        }
        if (!strcmp(property, "ToolkitName")) return sd_bus_reply_method_return(m, "v", "s", s == NON_GTK ? "custom" : "GTK");
        if (!strcmp(property, "Version")) return sd_bus_reply_method_return(m, "v", "s", gtk4_view(s) ? "4.22.4" : "3.24.52");
        if (!strcmp(property, "CaretOffset")) {
            int caret = s == GTK_TEXT || s == VIEW_BAD_CARET ? 0 : written_chars;
            return sd_bus_reply_method_return(m, "v", "i", s == WRONG_CARET ? 1 : caret);
        }
        assert(!strcmp(property, "CharacterCount"));
        if (s == LATE_APPEND && fixture->last_text) return sd_bus_reply_method_return(m, "v", "i", 8);
        return sd_bus_reply_method_return(m, "v", "i", s == NOT_FULL ? 11 : applied && s != WRONG_LENGTH ? written_chars : 7);
    }
    if (!strcmp(method, "GetInterfaces")) {
        if (s == RICH) return sd_bus_reply_method_return(m, "as", 2u, "org.a11y.atspi.EditableText", "org.a11y.atspi.Hypertext");
        if (text_view(s) && s != VIEW_NO_TEXT)
            return sd_bus_reply_method_return(m, "as", 2u, "org.a11y.atspi.EditableText", "org.a11y.atspi.Text");
        return sd_bus_reply_method_return(m, "as", 1u, "org.a11y.atspi.EditableText");
    }
    if (!strcmp(method, "GetText")) {
        assert(!fixture->anchored);
        int a, b;
        assert(sd_bus_message_read(m, "ii", &a, &b) > 0 && a == (s == PARTIAL || s == VIEW_PARTIAL ? 2 : 0));
        assert(s != SECRET && s != PASSWORD && s != MULTIPLE && s != EMPTY && s != LONG && s != TERMINAL);
        if (applied) {
            assert(b == written_chars && s != WRONG_CARET && s != WRONG_LENGTH && s != LOST_FOCUS && s != VIEW_BAD_CARET);
            fixture->post_reads++;
            return sd_bus_reply_method_return(m, "s", s == WRONG_REPLY ? "654321" : text_view(s) ? VIEW_DST : DST);
        }
        if (s == LONG_BYTES) {
            assert(b == 5000);
            char value[20001];
            for (int i = 0; i < 5000; i++) memcpy(value + i * 4, "🦊", 4);
            value[20000] = 0;
            fixture->reads++;
            return sd_bus_reply_method_return(m, "s", value);
        }
        assert(b == a + 7);
        fixture->reads++;
        fixture->source_reads++;
        if (fixture->revised) return sd_bus_reply_method_return(m, "s", "Brème\n🦊");
        if (fixture->ranges >= 4) fixture->last_text = 1;
        return sd_bus_reply_method_return(m, "s", s == CHANGED || (s == REVISED && fixture->ranges >= 4) ?
                                          "1234567" : s == BAD_COUNT ? "1" : text_view(s) ? VIEW_SRC : SRC);
    }
    if (!strcmp(method, "SetTextContents")) {
        const char *text;
        assert(!strcmp(path, FIELD) && sd_bus_message_read(m, "s", &text) > 0 && !strcmp(text, text_view(s) ? VIEW_DST : DST));
        assert(s == OK || s == GTK_TEXT || s == GTK_VIEW || s == GTK4_VIEW || s == VIEW_BAD_CARET || s == UNCERTAIN || s == DENIED ||
               s == WRONG_CARET || s == WRONG_LENGTH || s == WRONG_REPLY || s == LOST_FOCUS || s == RESELECTED);
        fixture->writes++;
        if (s == UNCERTAIN) { fixture->in_flight = 1; return 1; }
        fixture->applied = s != DENIED;
        return sd_bus_reply_method_return(m, "b", s != DENIED);
    }
    fprintf(stderr, "Unexpected method %s\n", method);
    abort();
}

static sd_bus *service(const char *address, const char *name) {
    sd_bus *bus;
    assert(sd_bus_new(&bus) >= 0 && sd_bus_set_address(bus, address) >= 0 &&
           sd_bus_set_bus_client(bus, 1) >= 0 && sd_bus_start(bus) >= 0);
    if (name) assert(sd_bus_request_name(bus, name, 0) >= 0);
    assert(sd_bus_add_fallback(bus, NULL, "/org/a11y", respond, NULL) >= 0);
    return bus;
}

static pid_t start_provider(void) {
    int pipefd[2];
    assert(pipe(pipefd) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        assert(prctl(PR_SET_PDEATHSIG, SIGTERM) == 0);
        close(pipefd[0]);
        sd_bus *buses[] = {
            service(session, "org.a11y.Bus"), service(accessibility, "org.a11y.atspi.Registry"),
            service(accessibility, "org.example.Editor"), service(accessibility, "org.example.Other")
        };
        assert(sd_bus_get_unique_name(buses[1], &registry) >= 0);
        assert(sd_bus_get_unique_name(buses[2], &owner) >= 0);
        assert(sd_bus_get_unique_name(buses[3], &other_owner) >= 0);
        assert(write(pipefd[1], "x", 1) == 1);
        close(pipefd[1]);
        for (;;) {
            struct pollfd p[4];
            for (int i = 0; i < 4; i++) {
                int rc;
                do { rc = sd_bus_process(buses[i], NULL); } while (rc > 0);
                assert(rc >= 0);
                p[i] = (struct pollfd){.fd = sd_bus_get_fd(buses[i]), .events = (short)sd_bus_get_events(buses[i])};
            }
            assert(poll(p, 4, -1) > 0);
        }
    }
    close(pipefd[1]);
    char byte;
    assert(read(pipefd[0], &byte, 1) == 1);
    close(pipefd[0]);
    return child;
}

static void check_context(uint64_t seq, int scenario, int status) {
    assert(seq != 0);
    await_wake();
    uint8_t buf[20480];
    assert(!switchblade_mac_ai_edit_context(HOST + 1, buf, sizeof(buf)));
    assert(!switchblade_mac_ai_edit_context(HOST, buf, 1));
    uint64_t len = switchblade_mac_ai_edit_context(HOST, buf, sizeof(buf));
    assert(len > 0 && len == strlen((char *)buf));
    if (atoi((char *)buf) != status)
        fprintf(stderr, "Scenario %d, expected %d, got %s\n", scenario, status, buf);
    assert(atoi((char *)buf) == status);
    char suffix[128];
    const char *expected = status != 2 ? "" : text_view(scenario) ? VIEW_SRC : SRC;
    snprintf(suffix, sizeof(suffix), "\t%zu\t%llu\n%s", strlen(expected), (unsigned long long)seq, expected);
    assert(strstr((char *)buf, suffix));
    if (scenario >= SLICE) {
        assert(!strstr((char *)buf, "🪄") && !strstr((char *)buf, "🌱"));
        assert(!strcmp(strchr((char *)buf, '\n') + 1, expected));
    }
    assert(!switchblade_mac_ai_edit_context(HOST, buf, sizeof(buf)));
}

static void prepare(int scenario) {
    fixture->scans = 0;
    fixture->focus_gap = false;
    fixture->ranges = 0;
    fixture->source_reads = 0;
    fixture->whole_reads = 0;
    fixture->caret_reads = fixture->caret_moves = 0;
    fixture->revised = false;
    fixture->applied = 0;
    fixture->last_text = 0;
    fixture->in_flight = 0;
    fixture->scenario = scenario;
}

static uint64_t capture(int scenario, int status) {
    prepare(scenario);
    uint64_t seq = switchblade_mac_ai_edit_capture(HOST);
    check_context(seq, scenario, status);
    return seq;
}

static uint64_t replace(uint64_t seq, const char *src, const char *dst) {
    return switchblade_mac_ai_replace_selection(HOST, seq, (const uint8_t *)src, strlen(src),
                                                (const uint8_t *)dst, strlen(dst));
}

static void check_replace(int scenario, int status, int writes) {
    uint64_t seq = capture(OK, 2);
    fixture->scenario = scenario;
    int before = fixture->writes;
    assert(!replace(seq - 1, SRC, DST));
    assert(!replace(seq, "Not it", DST));
    assert(!replace(seq, SRC, SRC));
    assert(!replace(seq, SRC, "\xff"));
    assert(!replace(seq, SRC, "\xc0\x80"));
    assert(!replace(seq, SRC, "\xf0\x90"));
    assert(!replace(seq, SRC, "\xed\xa0\x80"));
    assert(!replace(seq, SRC, "two\nlines"));
    assert(!replace(seq, SRC, "a\nb"));
    // GTK doesn't expose the configured limit. Even a shorter byte string
    // can exceed the number of characters the entry is known to accept.
    assert(!replace(seq, SRC, "12345678"));
    assert(!replace(seq, SRC, "Frisch 🌿"));
    assert(replace(seq, SRC, DST) == 1);
    assert(!replace(seq, SRC, DST));
    if (scenario == UNCERTAIN) {
        for (int i = 0; !fixture->in_flight && i < 300; i++) usleep(1000);
        assert(fixture->in_flight && switchblade_mac_ai_replace_status(HOST, seq) == 1);
        assert(!switchblade_mac_ai_cancel_selection(HOST, seq));
        assert(!switchblade_mac_ai_edit_capture(HOST));
    }
    await_wake();
    assert(switchblade_mac_ai_replace_status(HOST, seq) == (uint64_t)status);
    assert(!switchblade_mac_ai_cancel_selection(HOST, seq));
    assert(fixture->writes == before + writes);
    if (scenario >= LATE_APPEND && scenario <= LATE_PASSWORD) assert(fixture->last_text);
    assert(!replace(seq, SRC, DST));
}

static uint64_t anchor_ready(int scenario) {
    prepare(scenario);
    fixture->anchored = 1;
    int before = fixture->reads;
    uint64_t token = switchblade_mac_ai_selection_handoff(HOST, 0);
    assert(token && token != UINT64_MAX);
    for (int i = 0; i < 500 && !fixture->ranges; i++) usleep(1000);
    assert(fixture->ranges);
    if (fixture->hold_range) fixture->hold_range = false; // Final reply still in flight when the panel seals.
    else usleep(10000); // Exercise an already completed probe too.
    assert(switchblade_mac_ai_selection_handoff(HOST, UINT64_MAX) == token);
    uint8_t buf[20480];
    assert(!switchblade_mac_ai_edit_context(HOST, buf, sizeof(buf)));
    assert(!replace(token, SRC, DST));
    assert(fixture->reads == before);
    pthread_mutex_lock(&mut);
    assert(wakes == seen);
    pthread_mutex_unlock(&mut);
    return token;
}

static void check_handoff_scans(int initial, int focus, int status, bool gap, int scans) {
    uint64_t token = anchor_ready(initial);
    assert(!switchblade_mac_ai_selection_handoff(HOST + 1, token));
    assert(!switchblade_mac_ai_selection_handoff(HOST, token + 1));
    int before = fixture->reads;
    fixture->scans = 0;
    fixture->focus_gap = gap;
    uint64_t seq = switchblade_mac_ai_selection_handoff(HOST, token);
    assert(seq && seq != token);
    assert(!switchblade_mac_ai_selection_handoff(HOST, token));
    assert(!switchblade_mac_ai_cancel_selection(HOST, token));
    uint8_t buf[20480];
    assert(switchblade_mac_ai_edit_context(HOST, buf, sizeof(buf)));
    char pending[80];
    snprintf(pending, sizeof(pending), "1\t0\t\t\t\t\t0\t%llu\n", (unsigned long long)seq);
    assert(!strcmp((char *)buf, pending));
    // Simulate a compositor returning focus to an unrelated app/editor. Even
    // identical text at the same offsets must not be requested in that object.
    fixture->scenario = focus;
    fixture->anchored = 0;
    check_context(seq, focus, status);
    assert(fixture->scans == scans);
    fixture->focus_gap = false;
    assert(fixture->reads == before + (status == 2 || focus == BAD_COUNT));
    if (initial == focus && (initial == OK || initial == GTK_TEXT || initial == GTK_VIEW || initial == GTK4_VIEW)) {
        int writes = fixture->writes;
        const char *src = text_view(initial) ? VIEW_SRC : SRC, *dst = text_view(initial) ? VIEW_DST : DST;
        assert(!replace(token, src, dst));
        if (!text_view(initial)) assert(!replace(seq, src, "12345678"));
        assert(replace(seq, src, dst) == 1);
        await_wake();
        assert(switchblade_mac_ai_replace_status(HOST, seq) == (initial == GTK4_VIEW ? 6u : 2u));
        assert(fixture->writes == writes + 1);
    } else {
        assert(switchblade_mac_ai_cancel_selection(HOST, seq));
    }
}

static void check_handoff(int initial, int focus, int status) {
    check_handoff_scans(initial, focus, status, false, focus == BLUR ? 4 : 1);
}

static void interrupt_focus_gap(bool cancel) {
    uint64_t token = anchor_ready(OK);
    int reads = fixture->reads, writes = fixture->writes;
    fixture->anchored = fixture->delayed = fixture->scans = 0;
    fixture->focus_gap = fixture->hold_blur = true;
    uint64_t seq = switchblade_mac_ai_selection_handoff(HOST, token);
    for (int i = 0; !fixture->delayed && i < 500; i++) usleep(1000);
    assert(seq && fixture->delayed);
    if (cancel) {
        // The next capture drains the worker. There must be no stale context.
        assert(switchblade_mac_ai_cancel_selection(HOST, seq));
        fixture->hold_blur = false;
        fixture->scenario = PASSWORD;
        check_context(switchblade_mac_ai_edit_capture(HOST), PASSWORD, 4);
        assert(fixture->scans == 3);
    } else {
        headless = true;
        fixture->hold_blur = false;
        check_context(seq, OK, 7);
        headless = false;
        assert(fixture->scans == 2);
    }
    assert(fixture->reads == reads && fixture->writes == writes);
}

static void check_focus_gaps(void) {
    check_handoff_scans(OK, OK, 2, true, 3);
    check_handoff_scans(OK, SWITCH_OWNER, 9, true, 2);
    check_handoff_scans(OK, SWITCH_WINDOW, 9, true, 2);
    check_handoff_scans(OK, CHANGED_FIELD, 9, true, 3);
    check_handoff_scans(OK, PARTIAL, 9, true, 3);
    check_handoff_scans(OK, AMBIGUOUS, 7, true, 3);
    check_handoff_scans(OK, AMBIGUOUS_WINDOW, 7, true, 2);
    check_handoff_scans(OK, BAD_COUNT, 10, true, 3);
    check_handoff(OK, BAD_STATE, 8);
    check_handoff(OK, NO_STATE_REPLY, 6);
    interrupt_focus_gap(true);
    interrupt_focus_gap(false);
}

static void check_text_view(void) {
    int reads = fixture->reads, writes = fixture->writes;
    int unreadable[] = {VIEW_NO_ENABLED, VIEW_SHORT, VIEW_HIDDEN, VIEW_LOCKED, VIEW_UNKNOWN,
                        GTK4_ENTRY_ACTION, GTK4_INNER_TAG, GTK4_SHORT_RUN, GTK4_INSENSITIVE};
    for (size_t i = 0; i < sizeof(unreadable) / sizeof(unreadable[0]); i++) capture(unreadable[i], 8);
    assert(fixture->reads == reads);
    int blocked[] = {VIEW_TAG, VIEW_SENTINEL, VIEW_NO_TEXT, VIEW_PARTIAL, GTK4_UNDO, GTK4_REDO};
    for (size_t i = 0; i < sizeof(blocked) / sizeof(blocked[0]); i++)
        assert(!replace(capture(blocked[i], 2), VIEW_SRC, VIEW_DST));
    check_handoff(GTK_TEXT, GTK_VIEW, 9);
    check_handoff(GTK_VIEW, GTK_TEXT, 9);
    uint64_t seq = capture(VIEW_LATE_TAG, 2);
    assert(!replace(seq, VIEW_SRC, "line\r\nbreak"));
    assert(!replace(seq, VIEW_SRC, "object\xef\xbf\xbc"));
    assert(replace(seq, VIEW_SRC, VIEW_DST) == 1);
    await_wake();
    assert(fixture->last_text && !switchblade_mac_ai_replace_status(HOST, seq) && fixture->writes == writes);
    seq = capture(VIEW_BAD_CARET, 2);
    assert(replace(seq, VIEW_SRC, VIEW_DST) == 1);
    await_wake();
    assert(switchblade_mac_ai_replace_status(HOST, seq) == 3 && fixture->writes == writes + 1);
    assert(!replace(seq, VIEW_SRC, VIEW_DST));
    check_handoff(GTK_VIEW, GTK_VIEW, 2);
    assert(fixture->writes == writes + 2);
    seq = capture(GTK4_LATE_TAG, 2);
    char oversized[258];
    memset(oversized, 'a', sizeof(oversized) - 1);
    oversized[sizeof(oversized) - 1] = 0;
    assert(!replace(seq, VIEW_SRC, oversized));
    assert(replace(seq, VIEW_SRC, VIEW_DST) == 1);
    await_wake();
    assert(fixture->last_text && !switchblade_mac_ai_replace_status(HOST, seq) && fixture->writes == writes + 2);
    int drift[] = {VIEW_REVISED, GTK4_LAST_BLUR, GTK4_LAST_SWITCH, GTK4_LAST_SECRET, GTK4_LATE_HISTORY};
    for (size_t i = 0; i < sizeof(drift) / sizeof(drift[0]); i++) {
        seq = capture(drift[i], 2);
        assert(replace(seq, VIEW_SRC, VIEW_DST) == 1);
        await_wake();
        assert(fixture->source_reads == 4 && !switchblade_mac_ai_replace_status(HOST, seq));
        assert(fixture->writes == writes + 2 && !replace(seq, VIEW_SRC, VIEW_DST));
    }
    check_handoff(GTK4_VIEW, GTK4_VIEW, 2);
    assert(fixture->writes == writes + 3);
}

static void check_partial_edits(void) {
    int writes = fixture->writes, reads = fixture->reads;
    capture(SLICE_HIDDEN, 8);
    assert(fixture->reads == reads);
    capture(SLICE_DISAGREE, 9);
    capture(SLICE_SHORT, 9);
    int review[] = {SLICE_HISTORY, SLICE_REDO, SLICE_LONG};
    for (size_t i = 0; i < sizeof(review) / sizeof(review[0]); i++) {
        uint64_t seq = capture(review[i], 2);
        assert(fixture->source_reads == 1 && !fixture->whole_reads && !replace(seq, VIEW_SRC, VIEW_DST));
    }
    int changed[] = {SLICE_MOVE, SLICE_PREFIX, SLICE_SUFFIX, SLICE_LATE_UNDO, SLICE_LATE_TAG,
                     SLICE_LATE_CHANGE, SLICE_HISTORY, SLICE_REDO};
    for (size_t i = 0; i < sizeof(changed) / sizeof(changed[0]); i++) {
        uint64_t seq = capture(SLICE, 2);
        fixture->scenario = changed[i];
        assert(replace(seq, VIEW_SRC, VIEW_DST) == 1);
        await_wake();
        assert(!switchblade_mac_ai_replace_status(HOST, seq) && !replace(seq, VIEW_SRC, VIEW_DST));
        assert(fixture->writes == writes);
    }
    int edits[] = {SLICE, SLICE_START, SLICE_END, SLICE_CARET_DENIED, SLICE_CARET_MOVED, SLICE_NEW_SELECTION,
                   SLICE_WRONG_RECEIPT, SLICE_LOST_FOCUS, SLICE_TRUNCATED};
    for (size_t i = 0; i < sizeof(edits) / sizeof(edits[0]); i++) {
        int s = edits[i];
        uint64_t token = anchor_ready(s);
        assert(!fixture->whole_reads && !fixture->source_reads);
        fixture->anchored = 0;
        uint64_t seq = switchblade_mac_ai_selection_handoff(HOST, token);
        check_context(seq, s, 2);
        assert(fixture->whole_reads == 1 && fixture->source_reads == 1);
        char too_large[255];
        memset(too_large, 'a', sizeof(too_large) - 1);
        too_large[sizeof(too_large) - 1] = 0;
        assert(!replace(seq, VIEW_SRC, too_large));
        assert(!replace(seq, SLICE_LEFT VIEW_SRC SLICE_RIGHT, VIEW_DST));
        assert(replace(seq, VIEW_SRC, VIEW_DST) == 1 && !replace(seq, VIEW_SRC, VIEW_DST));
        await_wake();
        writes++;
        assert(switchblade_mac_ai_replace_status(HOST, seq) == (s <= SLICE_NEW_SELECTION ? 6u : 3u));
        assert(fixture->caret_moves == (s == SLICE || s == SLICE_START || s == SLICE_CARET_DENIED));
        assert(!replace(seq, VIEW_SRC, VIEW_DST) && fixture->writes == writes);
    }
}

static void check_handoff_races(void) {
    assert(!switchblade_mac_ai_selection_handoff(HOST + 1, 0));
    assert(!switchblade_mac_ai_selection_handoff(HOST, UINT64_MAX));
    fixture->anchored = 1;
    fixture->delayed = 0;
    prepare(DELAY);
    uint64_t late = switchblade_mac_ai_selection_handoff(HOST, 0);
    for (int i = 0; !fixture->delayed && i < 300; i++) usleep(1000);
    assert(late && fixture->delayed);
    assert(!switchblade_mac_ai_selection_handoff(HOST, UINT64_MAX));
    assert(!switchblade_mac_ai_selection_handoff(HOST, late));
    assert(!fixture->ranges);
    prepare(OK);
    uint64_t unsealed = switchblade_mac_ai_selection_handoff(HOST, 0);
    assert(unsealed && !switchblade_mac_ai_selection_handoff(HOST, unsealed));
    fixture->hold_range = true;
    uint64_t old = anchor_ready(OK);
    uint64_t current = anchor_ready(OK);
    assert(old != current && !switchblade_mac_ai_selection_handoff(HOST, old));
    assert(!switchblade_mac_ai_selection_handoff(HOST, late));
    uint64_t seq = switchblade_mac_ai_selection_handoff(HOST, current);
    assert(seq && switchblade_mac_ai_cancel_selection(HOST, seq));
    assert(!switchblade_mac_ai_selection_handoff(HOST, current));
    fixture->anchored = 0;
    capture(EMPTY, 3);
}

static void check_cancel(bool replacement, bool supersede) {
    fixture->delayed = 0;
    int reads = fixture->reads, writes = fixture->writes;
    uint64_t seq;
    if (replacement) {
        seq = capture(OK, 2);
        reads++;
        fixture->scenario = DELAY;
        assert(replace(seq, SRC, DST) == 1);
    } else {
        fixture->scenario = DELAY;
        seq = switchblade_mac_ai_edit_capture(HOST);
    }
    for (int i = 0; !fixture->delayed && i < 300; i++) usleep(1000);
    assert(fixture->delayed);
    assert(!switchblade_mac_ai_cancel_selection(HOST + 1, seq));
    if (!supersede) assert(switchblade_mac_ai_cancel_selection(HOST, seq));
    capture(PASSWORD, 4);
    assert(!switchblade_mac_ai_cancel_selection(HOST, seq));
    assert(fixture->reads == reads && fixture->writes == writes);
}

int main(void) {
    struct stat home;
    assert(getenv("HOME") && !stat(getenv("HOME"), &home) && S_ISDIR(home.st_mode) && !(home.st_mode & 077));
    assert(!getenv("DISPLAY") && !getenv("WAYLAND_DISPLAY") && !getenv("DBUS_SESSION_BUS_ADDRESS"));
    fixture = mmap(NULL, sizeof(*fixture), PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_SHARED, -1, 0);
    assert(fixture != MAP_FAILED);
    pid_t first = private_bus(session, "session"), second = private_bus(accessibility, "atspi");
    pid_t provider = start_provider();
    assert(setenv("DBUS_SESSION_BUS_ADDRESS", session, 1) == 0);
    assert(!switchblade_mac_ai_edit_capture(0));
    assert(!switchblade_mac_ai_edit_capture(HOST + 1));
    capture(PASSWORD, 4);
    capture(SECRET, 4);
    capture(MANAGER, 4);
    capture(EMPTY, 3);
    capture(MULTIPLE, 10);
    capture(AMBIGUOUS, 7);
    capture(AMBIGUOUS_WINDOW, 7);
    capture(TERMINAL, 8);
    capture(LOOP, 8);
    capture(BLUR, 7);
    assert(fixture->scans == 1);
    capture(LONG, 11);
    capture(BAD_STATE, 8);
    capture(GTK_AMBIGUOUS, 8);
    capture(NO_REPLY, 6);
    capture(NO_CHILD_REPLY, 6);
    capture(NO_STATE_REPLY, 6);
    assert(!fixture->reads);
    capture(LONG_BYTES, 11);
    capture(BAD_COUNT, 10);
    capture(CHANGED_RANGE, 9);
    int read_only[] = {PARTIAL, READ_ONLY, RICH, NON_GTK, MULTILINE, NOT_FULL,
                       GTK_MULTIPLE_ACTIONS, GTK_WRONG_ACTION, GTK_NO_LINE};
    for (size_t i = 0; i < sizeof(read_only) / sizeof(read_only[0]); i++)
        assert(!replace(capture(read_only[i], 2), SRC, DST));
    check_cancel(false, false);
    check_cancel(true, false);
    check_cancel(false, true);
    check_cancel(true, true);
    check_handoff_races();
    check_handoff(OK, SWITCH_OWNER, 9);
    check_handoff(OK, SWITCH_WINDOW, 9);
    check_handoff(OK, CHANGED_FIELD, 9);
    check_handoff(OK, SWITCH_ROLE, 9);
    check_handoff(OK, PARTIAL, 9);
    check_handoff(OK, BLUR, 7);
    check_handoff(OK, SECRET, 4);
    check_handoff(PARTIAL, PARTIAL, 2);
    check_replace(CHANGED, 0, 0);
    check_replace(REVISED, 0, 0);
    check_replace(LATE_APPEND, 0, 0);
    check_replace(LATE_MOVE, 0, 0);
    check_replace(LATE_BLUR, 0, 0);
    check_replace(LATE_PASSWORD, 0, 0);
    check_replace(CHANGED_FIELD, 0, 0);
    check_replace(BLUR, 0, 0);
    assert(fixture->scans == 2);
    check_replace(PASSWORD, 0, 0);
    check_replace(MANAGER, 0, 0);
    check_replace(PARTIAL, 0, 0);
    check_replace(RICH, 0, 0);
    check_replace(READ_ONLY, 0, 0);
    check_replace(DENIED, 0, 1);
    check_replace(UNCERTAIN, 3, 1);
    check_replace(WRONG_CARET, 3, 1);
    check_replace(WRONG_LENGTH, 3, 1);
    check_replace(LOST_FOCUS, 3, 1);
    assert(!fixture->post_reads);
    check_replace(WRONG_REPLY, 3, 1);
    check_replace(RESELECTED, 2, 1);
    check_replace(OK, 2, 1);
    assert(fixture->writes == 8 && fixture->post_reads == 3);
    check_handoff(OK, OK, 2);
    check_handoff(GTK_TEXT, GTK_TEXT, 2);
    check_handoff(GTK_TEXT, OK, 9);
    assert(fixture->writes == 10 && fixture->post_reads == 5);
    check_text_view();
    assert(fixture->writes == 13 && fixture->post_reads == 7);
    check_focus_gaps();
    assert(fixture->writes == 14 && fixture->post_reads == 8);
    check_partial_edits();
    pid_t children[] = {provider, first, second};
    for (int i = 0; i < 3; i++) {
        assert(!kill(children[i], SIGTERM));
        assert(waitpid(children[i], NULL, 0) == children[i]);
    }
    assert(!munmap(fixture, sizeof(*fixture)));
    puts("PASS Linux AT-SPI selection and guarded full and partial replacement (private buses)");
}
