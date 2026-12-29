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

uint64_t switchblade_mac_ai_cancel_selection(uint64_t, uint64_t);
uint64_t switchblade_mac_ai_selection_handoff(uint64_t, uint64_t);
uint64_t switchblade_mac_ai_replace_selection(uint64_t, uint64_t, const uint8_t *, uint64_t, const uint8_t *, uint64_t);
uint64_t switchblade_mac_ai_replace_status(uint64_t, uint64_t);

#define HOST 42u
#define SRC "Crème 🦊"
#define DST "Frisch 🌿"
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
    GTK_TEXT, GTK_MULTIPLE_ACTIONS, GTK_WRONG_ACTION, GTK_NO_LINE, GTK_AMBIGUOUS
};

typedef struct {
    atomic_int scenario, reads, writes, ranges, delayed, applied, post_reads, in_flight, anchored, last_text;
} Fixture;

static Fixture *fixture;
static char session[512], accessibility[512];
static const char *owner, *other_owner;
static pthread_mutex_t mut = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ready = PTHREAD_COND_INITIALIZER;
static unsigned wakes;
static unsigned seen;

bool gui2_linux_shell_is_headless(uint64_t h) { return h != HOST; }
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
    const char *app = s == SWITCH_OWNER ? other_owner : owner;
    const char *window = s == SWITCH_WINDOW ? WINDOW2 : WIN;
    if (!strcmp(method, "GetAddress")) return sd_bus_reply_method_return(m, "s", accessibility);
    if (!strcmp(method, "GetChildren")) {
        if (!strcmp(path, ROOT)) {
            const char *dest = sd_bus_message_get_destination(m);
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
        uint32_t state = 1u << 1;
        if (strcmp(path, window)) {
            state = (1u << 7) | (1u << 8) | (1u << 24) | (1u << 25) | (1u << 26) | (1u << 30);
            if (s != BLUR && !(s == LOST_FOCUS && applied) && !(s == LATE_BLUR && fixture->last_text)) state |= 1u << 12;
            if (s == MULTILINE) state |= 1u << 17;
            if (s == GTK_NO_LINE || s == GTK_AMBIGUOUS) state &= ~(1u << 26);
            if (s == GTK_AMBIGUOUS) state &= ~(1u << 8);
            if (s == BAD_STATE) return sd_bus_reply_method_return(m, "au", 1u, state);
        }
        return sd_bus_reply_method_return(m, "au", 2u, state, s == READ_ONLY ? 1u << 11 : 0u);
    }
    if (!strcmp(method, "GetRole")) {
        if (s == NO_REPLY) return 1;
        if (s == DELAY) { fixture->delayed = 1; usleep(65000); }
        if (s == LATE_PASSWORD && fixture->last_text) return sd_bus_reply_method_return(m, "u", 40u);
        if (s >= GTK_TEXT && s <= GTK_AMBIGUOUS) return sd_bus_reply_method_return(m, "u", 61u);
        return sd_bus_reply_method_return(m, "u", s == PASSWORD ? 40u : s == TERMINAL ? 60u : s == SWITCH_ROLE ? 61u : 79u);
    }
    if (!strcmp(method, "GetActions")) {
        assert(!fixture->anchored);
        if (s == GTK_MULTIPLE_ACTIONS)
            return sd_bus_reply_method_return(m, "a(sss)", 2u, "Activate", "", "", "selection.delete", "", "");
        return sd_bus_reply_method_return(m, "a(sss)", 1u, s == GTK_WRONG_ACTION ? "click" : "Activate", "", "");
    }
    if (!strcmp(method, "GetAttributes")) {
        assert(!fixture->anchored);
        if (s == SECRET) return sd_bus_reply_method_return(m, "a{ss}", 1u, "input-type", "password");
        return sd_bus_reply_method_return(m, "a{ss}", 0u);
    }
    if (!strcmp(method, "GetNSelections"))
        return sd_bus_reply_method_return(m, "i", s == MULTIPLE ? 2 : s == EMPTY || (applied && s != RESELECTED) ? 0 : 1);
    if (!strcmp(method, "GetSelection")) {
        int index;
        assert(sd_bus_message_read(m, "i", &index) > 0 && !index);
        int begin = s == PARTIAL || (s == CHANGED_RANGE && fixture->ranges > 0) ||
                    (s == LATE_MOVE && fixture->last_text) ? 2 : 0;
        fixture->ranges++;
        return sd_bus_reply_method_return(m, "ii", begin, begin + (s == LONG ? 17000 : s == LONG_BYTES ? 5000 : applied ? 8 : 7));
    }
    if (!strcmp(method, "Get")) {
        const char *iface, *property;
        assert(sd_bus_message_read(m, "ss", &iface, &property) > 0);
        if (!strcmp(property, "Name")) {
            assert(!strcmp(path, ROOT));
            return sd_bus_reply_method_return(m, "v", "s", s == MANAGER ? "KeePassXC" : "Test Editor");
        }
        if (!strcmp(property, "ToolkitName")) return sd_bus_reply_method_return(m, "v", "s", s == NON_GTK ? "custom" : "GTK");
        if (!strcmp(property, "CaretOffset"))
            return sd_bus_reply_method_return(m, "v", "i", s == WRONG_CARET ? 1 : s == GTK_TEXT ? 0 : 8);
        assert(!strcmp(property, "CharacterCount"));
        if (s == LATE_APPEND && fixture->last_text) return sd_bus_reply_method_return(m, "v", "i", 8);
        return sd_bus_reply_method_return(m, "v", "i", s == NOT_FULL ? 11 : applied && s != WRONG_LENGTH ? 8 : 7);
    }
    if (!strcmp(method, "GetInterfaces")) {
        if (s == RICH) return sd_bus_reply_method_return(m, "as", 2u, "org.a11y.atspi.EditableText", "org.a11y.atspi.Hypertext");
        return sd_bus_reply_method_return(m, "as", 1u, "org.a11y.atspi.EditableText");
    }
    if (!strcmp(method, "GetText")) {
        assert(!fixture->anchored);
        int a, b;
        assert(sd_bus_message_read(m, "ii", &a, &b) > 0 && a == (s == PARTIAL ? 2 : 0));
        assert(s != SECRET && s != PASSWORD && s != MULTIPLE && s != EMPTY && s != LONG && s != TERMINAL);
        if (applied) {
            assert(b == 8 && s != WRONG_CARET && s != WRONG_LENGTH && s != LOST_FOCUS);
            fixture->post_reads++;
            return sd_bus_reply_method_return(m, "s", s == WRONG_REPLY ? "87654321" : DST);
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
        if (fixture->ranges >= 4) fixture->last_text = 1;
        return sd_bus_reply_method_return(m, "s", s == CHANGED || (s == REVISED && fixture->ranges >= 4) ?
                                          "1234567" : s == BAD_COUNT ? "1" : SRC);
    }
    if (!strcmp(method, "SetTextContents")) {
        const char *text;
        assert(!strcmp(path, FIELD) && sd_bus_message_read(m, "s", &text) > 0 && !strcmp(text, DST));
        assert(s == OK || s == GTK_TEXT || s == UNCERTAIN || s == DENIED || s == WRONG_CARET ||
               s == WRONG_LENGTH || s == WRONG_REPLY || s == LOST_FOCUS || s == RESELECTED);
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
    assert(!switchblade_mac_ax_read_context(HOST + 1, buf, sizeof(buf)));
    assert(!switchblade_mac_ax_read_context(HOST, buf, 1));
    uint64_t len = switchblade_mac_ax_read_context(HOST, buf, sizeof(buf));
    assert(len > 0 && len == strlen((char *)buf));
    if (atoi((char *)buf) != status)
        fprintf(stderr, "Scenario %d, expected %d, got %s\n", scenario, status, buf);
    assert(atoi((char *)buf) == status);
    char suffix[128];
    snprintf(suffix, sizeof(suffix), "\t%zu\t%llu\n%s", status == 2 ? strlen(SRC) : 0,
             (unsigned long long)seq, status == 2 ? SRC : "");
    assert(strstr((char *)buf, suffix));
    assert(!switchblade_mac_ax_read_context(HOST, buf, sizeof(buf)));
}

static void prepare(int scenario) {
    fixture->ranges = 0;
    fixture->applied = 0;
    fixture->last_text = 0;
    fixture->in_flight = 0;
    fixture->scenario = scenario;
}

static uint64_t capture(int scenario, int status) {
    prepare(scenario);
    uint64_t seq = switchblade_mac_ai_capture_selection(HOST);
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
    assert(replace(seq, SRC, DST) == 1);
    assert(!replace(seq, SRC, DST));
    if (scenario == UNCERTAIN) {
        for (int i = 0; !fixture->in_flight && i < 300; i++) usleep(1000);
        assert(fixture->in_flight && switchblade_mac_ai_replace_status(HOST, seq) == 1);
        assert(!switchblade_mac_ai_cancel_selection(HOST, seq));
        assert(!switchblade_mac_ai_capture_selection(HOST));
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
    usleep(10000); // Let the mock's last reply reach the worker before the panel barrier.
    assert(switchblade_mac_ai_selection_handoff(HOST, UINT64_MAX) == token);
    uint8_t buf[20480];
    assert(!switchblade_mac_ax_read_context(HOST, buf, sizeof(buf)));
    assert(!replace(token, SRC, DST));
    assert(fixture->reads == before);
    pthread_mutex_lock(&mut);
    assert(wakes == seen);
    pthread_mutex_unlock(&mut);
    return token;
}

static void check_handoff(int initial, int focus, int status) {
    uint64_t token = anchor_ready(initial);
    assert(!switchblade_mac_ai_selection_handoff(HOST + 1, token));
    assert(!switchblade_mac_ai_selection_handoff(HOST, token + 1));
    int before = fixture->reads;
    uint64_t seq = switchblade_mac_ai_selection_handoff(HOST, token);
    assert(seq && seq != token);
    assert(!switchblade_mac_ai_selection_handoff(HOST, token));
    assert(!switchblade_mac_ai_cancel_selection(HOST, token));
    uint8_t buf[20480];
    assert(switchblade_mac_ax_read_context(HOST, buf, sizeof(buf)));
    char pending[80];
    snprintf(pending, sizeof(pending), "1\t0\t\t\t\t\t0\t%llu\n", (unsigned long long)seq);
    assert(!strcmp((char *)buf, pending));
    // Simulate a compositor returning focus to an unrelated app/editor. Even
    // identical text at the same offsets must not be requested in that object.
    fixture->scenario = focus;
    fixture->anchored = 0;
    check_context(seq, focus, status);
    assert(fixture->reads == before + (status == 2));
    if (initial == focus && (initial == OK || initial == GTK_TEXT)) {
        int writes = fixture->writes;
        assert(!replace(token, SRC, DST));
        assert(replace(seq, SRC, DST) == 1);
        await_wake();
        assert(switchblade_mac_ai_replace_status(HOST, seq) == 2 && fixture->writes == writes + 1);
    } else {
        assert(switchblade_mac_ai_cancel_selection(HOST, seq));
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
    prepare(OK);
    uint64_t unsealed = switchblade_mac_ai_selection_handoff(HOST, 0);
    assert(unsealed && !switchblade_mac_ai_selection_handoff(HOST, unsealed));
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
        seq = switchblade_mac_ai_capture_selection(HOST);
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
    assert(!switchblade_mac_ai_capture_selection(0));
    assert(!switchblade_mac_ai_capture_selection(HOST + 1));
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
    capture(LONG, 11);
    capture(BAD_STATE, 8);
    capture(GTK_AMBIGUOUS, 8);
    capture(NO_REPLY, 6);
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
    pid_t children[] = {provider, first, second};
    for (int i = 0; i < 3; i++) {
        assert(!kill(children[i], SIGTERM));
        assert(waitpid(children[i], NULL, 0) == children[i]);
    }
    assert(!munmap(fixture, sizeof(*fixture)));
    puts("PASS Linux AT-SPI selection and guarded full-entry replacement (private buses)");
}
