// Scope an explicit text request to one focused field in one active window.
// AT-SPI offsets are Unicode characters, the launcher ABI carries UTF-8 bytes.
#pragma once
#include "os_linux_ai_bus.h"

enum {
    LIN_AX_PENDING = 1, LIN_AX_READY = 2, LIN_AX_EMPTY = 3, LIN_AX_SECURE = 4,
    LIN_AX_TIMEOUT = 6, LIN_AX_NO_FOCUS = 7, LIN_AX_UNSUPPORTED = 8,
    LIN_AX_CHANGED = 9, LIN_AX_INCOMPLETE = 10, LIN_AX_TOO_LARGE = 11,
    LIN_AX_MAX_TEXT = 16384, LIN_AX_GTK4_MAX_CHARS = 256
};

typedef struct {
    char bus_id[48], owner[64], window[384], field[384], exe[128];
    uint32_t pid, role;
    int32_t start, end, total;
    bool writable, multiline, gtk4_view;
    // Only text goes over the host ABI. For a partial GTK 4 edit keep the
    // bounded, validated original in this expiring native pin, never in a
    // plugin, log, notification or clipboard.
    char text[LIN_AX_MAX_TEXT + 1];
    char original[4 * LIN_AX_GTK4_MAX_CHARS + 1];
    size_t prefix_bytes;
} LinAxSelection;

// org.a11y.atspi.StateType bit positions and Role values.
enum {
    LIN_AX_ACTIVE = 1, LIN_AX_DEFUNCT = 6, LIN_AX_EDITABLE = 7, LIN_AX_ENABLED = 8,
    LIN_AX_FOCUSABLE = 11, LIN_AX_FOCUSED = 12, LIN_AX_MULTI_LINE = 17, LIN_AX_SENSITIVE = 24,
    LIN_AX_SHOWING = 25, LIN_AX_SINGLE_LINE = 26, LIN_AX_VISIBLE = 30, LIN_AX_READ_ONLY = 43,
    LIN_AX_PASSWORD = 40, LIN_AX_TEXT_ROLE = 61, LIN_AX_ENTRY = 79
};
#define LIN_AX_HAS(state, bit) (((state) & (UINT64_C(1) << (bit))) != 0)

static bool lin_ax_unpack_state(LinAxMsg *m, uint64_t *out) {
    uint32_t lo, hi, extra;
    if (!m || lin_ax_api.enter(m, 'a', "u") <= 0 || lin_ax_api.read(m, "uu", &lo, &hi) <= 0 ||
        lin_ax_api.read(m, "u", &extra) != 0) return false;
    *out = lo | ((uint64_t)hi << 32);
    return true;
}

static bool lin_ax_state(LinAxRequest *r, LinAxObject obj, uint64_t *out) {
    LIN_AX_REPLY(m) = lin_ax_call(r, obj, LIN_AX_ACCESSIBLE, "GetState", "au", "");
    return lin_ax_unpack_state(m, out);
}

static bool lin_ax_role(LinAxRequest *r, LinAxObject obj, uint32_t *role) {
    LIN_AX_REPLY(m) = lin_ax_call(r, obj, LIN_AX_ACCESSIBLE, "GetRole", "u", "");
    return m && lin_ax_api.read(m, "u", role) > 0;
}

static bool lin_ax_window_active(uint64_t state) {
    return LIN_AX_HAS(state, LIN_AX_ACTIVE) && !LIN_AX_HAS(state, LIN_AX_DEFUNCT);
}

// Keep independent siblings in flight together. The entire walk still runs
// on one worker, over one private connection. Do not ask for the global cache
// (it contains unrelated labels), subscribe to events or read any field text.
enum { LIN_AX_MAX_NODES = 512, LIN_AX_MAX_PENDING = 16 };
typedef struct LinAxScan LinAxScan;
typedef struct {
    LinAxScan *scan;
    LinAxPending *slot;
    unsigned depth;
    char name[64], path[384];
} LinAxNode;

struct LinAxScan {
    LinAxRequest *r;
    LinAxSelection *out;
    unsigned count, next, active;
    int status;
    LinAxNode nodes[LIN_AX_MAX_NODES + 1];
};

static bool lin_ax_submit(LinAxNode *n, const char *method, LinAxHandler fn) {
    LinAxRequest *r = n->scan->r;
    uint64_t us = lin_ax_budget(r);
    if (!us || lin_ax_api.timeout(r->bus, us) < 0 ||
        lin_ax_api.submit(r->bus, &n->slot, n->name, n->path, LIN_AX_ACCESSIBLE, method, fn, n, "") < 0)
        return false;
    n->scan->active++;
    return true;
}

static LinAxNode *lin_ax_received(void *ctx, LinAxMsg *m) {
    LinAxNode *n = ctx;
    if (lin_ax_api.message_errno(m) == ETIMEDOUT) n->scan->r->timed_out = true;
    n->slot = lin_ax_api.cancel(n->slot);
    n->scan->active--;
    return n;
}

static int lin_ax_children(LinAxMsg *m, void *ctx, void *error) {
    (void)error;
    LinAxNode *n = lin_ax_received(ctx, m);
    LinAxScan *scan = n->scan;
    if (lin_ax_api.signature(m, "a(so)") <= 0 || lin_ax_api.enter(m, 'a', "(so)") <= 0) goto fail;
    for (;;) {
        const char *name, *path;
        int rc = lin_ax_api.read(m, "(so)", &name, &path);
        if (rc == 0) return 1;
        if (rc < 0 || scan->count >= LIN_AX_MAX_NODES + 1) goto fail;
        if (!*name && n->depth) name = n->name;
        if (*name != ':' || (n->depth && strcmp(name, n->name))) goto fail;
        LinAxNode *child = &scan->nodes[scan->count++];
        child->scan = scan;
        child->depth = n->depth + 1;
        if (!lin_ax_copy(child->name, sizeof(child->name), name) ||
            !lin_ax_copy(child->path, sizeof(child->path), path)) goto fail;
    }
fail:
    scan->status = LIN_AX_UNSUPPORTED;
    return 1;
}

static int lin_ax_child_state(LinAxMsg *m, void *ctx, void *error) {
    (void)error;
    LinAxNode *n = lin_ax_received(ctx, m);
    LinAxSelection *out = n->scan->out;
    uint64_t state;
    if (lin_ax_api.signature(m, "au") <= 0 || !lin_ax_unpack_state(m, &state)) goto fail;
    if (n->depth == 2) {
        if (!lin_ax_window_active(state)) return 1;
        if (*out->window) goto ambiguous;
        if (!lin_ax_copy(out->window, sizeof(out->window), n->path) ||
            !lin_ax_copy(out->owner, sizeof(out->owner), n->name)) goto fail;
    } else {
        if (LIN_AX_HAS(state, LIN_AX_DEFUNCT)) return 1;
        if (LIN_AX_HAS(state, LIN_AX_FOCUSED)) {
            if (*out->field) goto ambiguous;
            if (!lin_ax_copy(out->field, sizeof(out->field), n->path)) goto fail;
            return 1;
        }
    }
    if (n->depth > 32 || !lin_ax_submit(n, "GetChildren", lin_ax_children)) goto fail;
    return 1;
ambiguous:
    n->scan->status = LIN_AX_NO_FOCUS;
    return 1;
fail:
    n->scan->status = LIN_AX_UNSUPPORTED;
    return 1;
}

static int lin_ax_locate(LinAxRequest *r, const char *registry, LinAxSelection *out) {
    LinAxScan *scan = calloc(1, sizeof(*scan));
    if (!scan) return LIN_AX_UNSUPPORTED;
    int result = LIN_AX_UNSUPPORTED;
    scan->r = r;
    scan->out = out;
    scan->count = 1;
    LinAxNode *root = &scan->nodes[0];
    root->scan = scan;
    if (!lin_ax_copy(root->name, sizeof(root->name), registry) ||
        !lin_ax_copy(root->path, sizeof(root->path), lin_ax_root)) goto done;
    while (!scan->status && (scan->active || scan->next < scan->count)) {
        while (scan->active < LIN_AX_MAX_PENDING && scan->next < scan->count) {
            LinAxNode *n = &scan->nodes[scan->next++];
            bool queued = n->depth < 2 ? lin_ax_submit(n, "GetChildren", lin_ax_children) :
                                         lin_ax_submit(n, "GetState", lin_ax_child_state);
            if (!queued) goto done;
        }
        uint64_t us = lin_ax_budget(r);
        if (!us) goto done;
        int rc = lin_ax_api.process(r->bus, NULL);
        if (rc < 0 || (!rc && lin_ax_api.wait(r->bus, us) < 0)) goto done;
    }
    result = scan->status;
done:
    // All callbacks point into this scan. Cancel on every exit, including
    // a newer summon, a malformed reply, a second focus or a timeout.
    for (unsigned i = 0; i < scan->count; ++i)
        if (scan->nodes[i].slot) lin_ax_api.cancel(scan->nodes[i].slot);
    free(scan);
    return result;
}

static bool lin_ax_sensitive_app(const char *path) {
    static const char *const denied[] = {
        "1password", "onepassword", "keepass", "bitwarden", "lastpass", "dashlane",
        "enpass", "keeper", "roboform", "stickypassword", "passwords", "deadbolt",
        "protonpass", "nordpass", "buttercup", "seahorse", "keyring", "kdewallet",
        "kwallet", "pinentry", "polkit", "askpass", "gcrprompter", "xdgdbusproxy",
        "authenticator", "keychain", "gnometerminal", "alacritty", "ghostty", "wezterm"
    };
    char key[PATH_MAX];
    size_t n = 0;
    for (size_t i = 0; path[i] && n + 1 < sizeof(key); i++) {
        unsigned char c = (unsigned char)path[i];
        if (isalnum(c)) key[n++] = (char)tolower(c);
    }
    key[n] = 0;
    for (size_t i = 0; i < sizeof(denied) / sizeof(denied[0]); i++) {
        if (strstr(key, denied[i])) return true;
    }
    return false;
}

// Ask the bus for credentials, not the accessible object for its own identity.
// Also use the application name as a deny-only signal for interpreted apps.
static bool lin_ax_identity(LinAxRequest *r, LinAxSelection *s) {
    LIN_AX_REPLY(id) = lin_ax_call(r, lin_ax_daemon, lin_ax_daemon.name, "GetId", "s", "");
    const char *value;
    if (!id || lin_ax_api.read(id, "s", &value) <= 0 || !lin_ax_copy(s->bus_id, sizeof(s->bus_id), value)) return false;
    LIN_AX_REPLY(uid) = lin_ax_call(r, lin_ax_daemon, lin_ax_daemon.name, "GetConnectionUnixUser", "u", "s", s->owner);
    uint32_t user;
    if (!uid || lin_ax_api.read(uid, "u", &user) <= 0 || user != geteuid()) return false;
    LIN_AX_REPLY(pid) = lin_ax_call(r, lin_ax_daemon, lin_ax_daemon.name, "GetConnectionUnixProcessID", "u", "s", s->owner);
    if (!pid || lin_ax_api.read(pid, "u", &s->pid) <= 0 || s->pid < 2 || s->pid == (uint32_t)getpid()) return false;
    char link[64], path[PATH_MAX];
    snprintf(link, sizeof(link), "/proc/%u/exe", s->pid);
    ssize_t len = readlink(link, path, sizeof(path));
    if (len <= 0 || (size_t)len >= sizeof(path)) return false;
    path[len] = 0;
    const char *base = strrchr(path, '/');
    if (!base || lin_ax_sensitive_app(path) || !strcasecmp(base + 1, "pass") ||
        !strcasecmp(base + 1, "electron") || !strcasecmp(base + 1, "kitty") ||
        !strcasecmp(base + 1, "xterm") || !strcasecmp(base + 1, "konsole") || !strcasecmp(base + 1, "kgx")) return false;
    for (const unsigned char *p = (const unsigned char *)base; *p; p++)
        if (*p < ' ' || *p >= 0x7f) return false;
    LinAxObject app = {s->owner, lin_ax_root};
    LIN_AX_REPLY(name) = lin_ax_call(r, app, LIN_AX_PROPERTIES, "Get", "v", "ss", LIN_AX_ACCESSIBLE, "Name");
    if (!name || lin_ax_api.read(name, "v", "s", &value) <= 0 || !*value || strlen(value) > 256 ||
        lin_ax_sensitive_app(value) || !strcasecmp(value, "Secrets") || !strcasecmp(value, "Pass")) return false;
    return lin_ax_copy(s->exe, sizeof(s->exe), base + 1);
}

static bool lin_ax_attributes_safe(LinAxRequest *r, LinAxObject field, bool *plain) {
    LIN_AX_REPLY(m) = lin_ax_call(r, field, LIN_AX_ACCESSIBLE, "GetAttributes", "a{ss}", "");
    if (!m || lin_ax_api.enter(m, 'a', "{ss}") <= 0) return false;
    for (int i = 0; i < 128; i++) {
        const char *key, *value;
        int rc = lin_ax_api.read(m, "{ss}", &key, &value);
        if (rc == 0) return true;
        if (rc < 0 || strlen(key) > 128 || strlen(value) > 1024) return false;
        if (strcasestr(key, "password") || strcasestr(value, "password") ||
            strcasestr(key, "protected") || strcasestr(key, "secret") ||
            strcasestr(key, "hidden-text") || strcasestr(value, "one-time-code") ||
            !strcasecmp(value, "pin") || !strcasecmp(value, "otp") || !strcasecmp(value, "secret")) return false;
        if (strcasestr(key, "html") || strcasestr(key, "rich") || strcasestr(key, "markup") ||
            strcasestr(key, "tag") || strcasestr(key, "xml") || strcasestr(key, "contenteditable")) *plain = false;
    }
    return false;
}

// GTK 3 advertises GtkEntry as TEXT, not ENTRY. Accept that role only with
// explicit single-line and editable states and the entry's sole Activate action.
// Some GTK 4 password fields and ordinary entries look identical on the bus
// and omit ENABLED/SINGLE_LINE. Never infer those states from a role name.
static bool lin_ax_entry_action(LinAxRequest *r, LinAxObject field) {
    LIN_AX_REPLY(actions) = lin_ax_call(r, field, "org.a11y.atspi.Action", "GetActions", "a(sss)", "");
    const char *name, *description, *keys;
    return actions && lin_ax_api.enter(actions, 'a', "(sss)") > 0 &&
           lin_ax_api.read(actions, "(sss)", &name, &description, &keys) > 0 &&
           !strcasecmp(name, "Activate") && lin_ax_api.read(actions, "(sss)", &name, &description, &keys) == 0;
}

// GtkTextView can contain styled, hidden or locked spans. Require one run
// covering exactly the entire buffer, empty without defaults and explicitly
// visible and editable with defaults. Never treat a sentinel range as proof.
static bool lin_ax_view_run(LinAxRequest *r, LinAxObject field, int32_t len, bool defaults) {
    LIN_AX_REPLY(m) = lin_ax_call(r, field, LIN_AX_TEXT, "GetAttributeRun", "a{ss}ii", "ib", 0, defaults);
    if (!m || lin_ax_api.enter(m, 'a', "{ss}") <= 0) return false;
    bool visible = false, editable = false;
    for (int i = 0; i < 128; i++) {
        const char *key, *value;
        int rc = lin_ax_api.read(m, "{ss}", &key, &value);
        if (rc == 0) {
            int32_t start, end;
            return (!defaults || (visible && editable)) && lin_ax_api.leave(m) > 0 &&
                   lin_ax_api.read(m, "ii", &start, &end) > 0 && start == 0 && end == len;
        }
        if (rc < 0 || !defaults || strlen(key) > 128 || strlen(value) > 1024) return false;
        if (!strcmp(key, "invisible")) {
            if (visible || strcmp(value, "false")) return false;
            visible = true;
        }
        if (!strcmp(key, "editable")) {
            if (editable || strcmp(value, "true")) return false;
            editable = true;
        }
    }
    return false;
}

// GTK 4.22 omits ENABLED even on an active GtkTextView. Its single-line
// entries can be masked and indistinguishable, so those stay unsupported.
// Require the version and the editing actions of the multiline control.
typedef struct {
    bool spelling, history;
} LinAxActions;

static bool lin_ax_gtk4_actions(LinAxRequest *r, LinAxObject field, LinAxActions *out) {
    LinAxObject app = {field.name, lin_ax_root};
    LIN_AX_REPLY(version) = lin_ax_call(r, app, LIN_AX_PROPERTIES, "Get", "v", "ss",
                                        "org.a11y.atspi.Application", "Version");
    const char *name, *description, *keys;
    if (!version || lin_ax_api.read(version, "v", "s", &name) <= 0 || strncmp(name, "4.", 2)) return false;
    LIN_AX_REPLY(actions) = lin_ax_call(r, field, "org.a11y.atspi.Action", "GetActions", "a(sss)", "");
    if (!actions || lin_ax_api.enter(actions, 'a', "(sss)") <= 0) return false;
    bool clear = false, selection = false;
    for (int i = 0; i < 64; i++) {
        int rc = lin_ax_api.read(actions, "(sss)", &name, &description, &keys);
        if (rc == 0) return clear && selection;
        if (rc < 0 || !strcasecmp(name, "Activate")) return false;
        if (!strcmp(name, "text.clear")) clear = true;
        if (!strcmp(name, "selection.delete")) selection = true;
        if (!strcmp(name, "spelling.enabled")) out->spelling = true;
        // GTK exposes enabled, parameterless widget actions. SetTextContents
        // clears the text buffer's undo stack. Never splice across history.
        if (strcasestr(name, "undo") || strcasestr(name, "redo")) out->history = true;
    }
    return false;
}

// With no tags at offset i GTK 4 returns an empty map and (0,0), even
// if i+1 has a tag. Never infer an unstyled buffer from just offset 0.
// Bound the scan to the range about to be read. For a write that means
// every character, including both sides of a partial selection.
static bool lin_ax_gtk4_plain(LinAxRequest *r, LinAxObject field, const LinAxSelection *s,
                              int32_t first, int32_t last, int32_t len, LinAxActions actions) {
    if (first < 0 || last <= first || last > len || last - first > LIN_AX_GTK4_MAX_CHARS) return false;
    // GNOME Text Editor annotates spelling errors even in plain .txt files.
    // Permit only its transient diagnostic, never a document formatting tag.
    bool spelling = actions.spelling && !strcmp(s->exe, "gnome-text-editor");
    for (int32_t i = first; i < last; ++i) {
        LIN_AX_REPLY(m) = lin_ax_call(r, field, LIN_AX_TEXT, "GetAttributeRun", "a{ss}ii", "ib", i, 0);
        const char *key, *value;
        int32_t start, end;
        if (!m || lin_ax_api.enter(m, 'a', "{ss}") <= 0) return false;
        int rc = lin_ax_api.read(m, "{ss}", &key, &value);
        if (rc < 0 || (rc && (!spelling || strcmp(key, "underline") || strcmp(value, "error") ||
                              lin_ax_api.read(m, "{ss}", &key, &value) != 0))) return false;
        if (lin_ax_api.leave(m) <= 0 || lin_ax_api.read(m, "ii", &start, &end) <= 0) return false;
        if (rc ? (start < 0 || start > i || end <= i || end > len) : (start || end)) return false;
    }
    return true;
}

static bool lin_ax_plain_editor(LinAxRequest *r, LinAxObject field, uint64_t state, uint32_t role) {
    bool view = LIN_AX_HAS(state, LIN_AX_MULTI_LINE);
    if (view == LIN_AX_HAS(state, LIN_AX_SINGLE_LINE) ||
        !LIN_AX_HAS(state, LIN_AX_EDITABLE) || LIN_AX_HAS(state, LIN_AX_READ_ONLY) ||
        !LIN_AX_HAS(state, LIN_AX_VISIBLE) || !LIN_AX_HAS(state, LIN_AX_SHOWING)) return false;
    LinAxObject app = {field.name, lin_ax_root};
    LIN_AX_REPLY(toolkit) = lin_ax_call(r, app, LIN_AX_PROPERTIES, "Get", "v", "ss",
                                        "org.a11y.atspi.Application", "ToolkitName");
    const char *name;
    if (!toolkit || lin_ax_api.read(toolkit, "v", "s", &name) <= 0 ||
        (strcasecmp(name, "gtk") && strcasecmp(name, "gtk4") && strcasecmp(name, "gtk+"))) return false;
    if (view) {
        if (role != LIN_AX_TEXT_ROLE || !LIN_AX_HAS(state, LIN_AX_FOCUSABLE)) return false;
    } else if (role != LIN_AX_ENTRY && (role != LIN_AX_TEXT_ROLE || !lin_ax_entry_action(r, field))) return false;
    LIN_AX_REPLY(m) = lin_ax_call(r, field, LIN_AX_ACCESSIBLE, "GetInterfaces", "as", "");
    if (!m || lin_ax_api.enter(m, 'a', "s") <= 0) return false;
    bool editable = false, text = false;
    for (int i = 0; i < 64; i++) {
        int rc = lin_ax_api.read(m, "s", &name);
        if (rc == 0) return editable && (!view || text);
        if (rc < 0 || strstr(name, "Hypertext") || strstr(name, "Hyperlink") || strstr(name, "Document")) return false;
        if (!strcmp(name, "org.a11y.atspi.EditableText")) editable = true;
        if (!strcmp(name, LIN_AX_TEXT)) text = true;
    }
    return false;
}

static int lin_ax_range(LinAxRequest *r, LinAxObject field, int32_t *begin, int32_t *end) {
    LIN_AX_REPLY(n) = lin_ax_call(r, field, LIN_AX_TEXT, "GetNSelections", "i", "");
    int32_t count;
    if (!n || lin_ax_api.read(n, "i", &count) <= 0) return LIN_AX_UNSUPPORTED;
    if (!count) return LIN_AX_EMPTY;
    if (count != 1) return LIN_AX_INCOMPLETE;
    LIN_AX_REPLY(m) = lin_ax_call(r, field, LIN_AX_TEXT, "GetSelection", "ii", "i", 0);
    if (!m || lin_ax_api.read(m, "ii", begin, end) <= 0 || *begin < 0 || *end <= *begin) return LIN_AX_INCOMPLETE;
    if (*end - *begin > LIN_AX_MAX_TEXT) return LIN_AX_TOO_LARGE;
    return LIN_AX_READY;
}

static bool lin_ax_property(LinAxRequest *r, LinAxObject field, const char *prop, int32_t *value) {
    LIN_AX_REPLY(m) = lin_ax_call(r, field, LIN_AX_PROPERTIES, "Get", "v", "ss", LIN_AX_TEXT, prop);
    return m && lin_ax_api.read(m, "v", "i", value) > 0;
}

static bool lin_ax_property_is(LinAxRequest *r, LinAxObject field, const char *prop, int32_t value) {
    int32_t count;
    return lin_ax_property(r, field, prop, &count) && count == value;
}

// The FFI takes bytes. Check the outgoing replacement before it crosses D-Bus.
static int32_t lin_ax_text_chars(const char *text, bool multiline) {
    const unsigned char *p = (const unsigned char *)text;
    int32_t count = 0;
    while (*p) {
        unsigned char ch = *p++;
        if ((ch < 0x20 && !(multiline && ch == '\n')) || ch == 0x7f ||
            (ch >= 0x80 && ch < 0xc2) || ch > 0xf4) return -1;
        unsigned n = ch < 0x80 ? 0 : ch < 0xe0 ? 1 : ch < 0xf0 ? 2 : 3;
        if ((ch == 0xe0 && *p < 0xa0) || (ch == 0xed && *p >= 0xa0) ||
            (ch == 0xf0 && *p < 0x90) || (ch == 0xf4 && *p >= 0x90)) return -1;
        for (unsigned i = 0; i < n; i++) if ((*p++ & 0xc0) != 0x80) return -1;
        count++;
    }
    if (strstr(text, "\xc2\x85") || strstr(text, "\xe2\x80\xa8") ||
        strstr(text, "\xe2\x80\xa9") || strstr(text, "\xef\xbf\xbc")) return -1;
    return count;
}

static bool lin_ax_same_target(const LinAxSelection *a, const LinAxSelection *b) {
    return a->pid == b->pid && a->role == b->role && a->multiline == b->multiline && a->gtk4_view == b->gtk4_view &&
           a->start == b->start && a->end == b->end &&
           !strcmp(a->bus_id, b->bus_id) && !strcmp(a->owner, b->owner) && !strcmp(a->exe, b->exe) &&
           !strcmp(a->window, b->window) && !strcmp(a->field, b->field);
}

// An attribute scan or a text read can outlive a focus change. Recheck
// the window, field and protections even if the object path still exists.
static bool lin_ax_state_matches(LinAxRequest *r, const LinAxSelection *s, uint64_t expected) {
    LinAxObject field = {s->owner, s->field};
    uint64_t state;
    uint32_t role;
    bool plain = true;
    return lin_ax_state(r, (LinAxObject){s->owner, s->window}, &state) && lin_ax_window_active(state) &&
           lin_ax_state(r, field, &state) && state == expected &&
           lin_ax_role(r, field, &role) && role == s->role &&
           lin_ax_attributes_safe(r, field, &plain) && plain;
}

static bool lin_ax_range_matches(LinAxRequest *r, LinAxObject field, const LinAxSelection *s) {
    int32_t start, end;
    return lin_ax_range(r, field, &start, &end) == LIN_AX_READY &&
           start == s->start && end == s->end && lin_ax_property_is(r, field, "CharacterCount", s->total);
}

static bool lin_ax_partial(const LinAxSelection *s) {
    return s->start != 0 || s->end != s->total;
}

// GTK's GetText offsets count Unicode scalars, not bytes. Don't locate the
// selection by searching for its contents: another occurrence can be equal.
static bool lin_ax_original(LinAxRequest *r, LinAxObject field, LinAxSelection *s,
                            const char *selected, size_t bytes) {
    if (!s->gtk4_view || !s->writable || s->total > LIN_AX_GTK4_MAX_CHARS) return false;
    LIN_AX_REPLY(m) = lin_ax_call(r, field, LIN_AX_TEXT, "GetText", "s", "ii", 0, s->total);
    const char *text;
    if (!m || lin_ax_api.read(m, "s", &text) <= 0 ||
        !lin_ax_copy(s->original, sizeof(s->original), text) || lin_ax_text_chars(text, true) != s->total)
        return false;
    const char *p = text;
    for (int32_t i = 0; i < s->start; ++i) {
        ++p;
        while (((unsigned char)*p & 0xc0) == 0x80) ++p;
    }
    s->prefix_bytes = (size_t)(p - text);
    return bytes <= strlen(p) && !memcmp(p, selected, bytes);
}

enum { LIN_AX_CAPTURE = 1, LIN_AX_REPLACE, LIN_AX_ANCHOR, LIN_AX_HANDOFF };

static bool lin_ax_wait_for_focus(LinAxRequest *r, uint64_t delay);

static int lin_ax_snapshot(LinAxRequest *r, LinAxSelection *s, int task, const LinAxSelection *before) {
    if ((task == LIN_AX_HANDOFF || task == LIN_AX_REPLACE) && !before) return LIN_AX_CHANGED;
    char registry[64];
    if (!lin_ax_owner(r, "org.a11y.atspi.Registry", registry, sizeof(registry))) return LIN_AX_UNSUPPORTED;
    // Closing the panel can briefly leave no active window, then an active
    // editor with no focused field. Only repeat a complete, unambiguous walk
    // in that gap. Never retry a failed scan, a different target or GetText.
    static const unsigned delays[] = {16000, 32000, 48000};
    int status;
    for (unsigned i = 0;; i++) {
        s->owner[0] = s->window[0] = s->field[0] = 0;
        status = lin_ax_locate(r, registry, s);
        if (status) return status;
        if (*s->field) break;
        if (task != LIN_AX_HANDOFF) return LIN_AX_NO_FOCUS;
        if (*s->window && (strcmp(before->owner, s->owner) || strcmp(before->window, s->window)))
            return LIN_AX_CHANGED;
        if (i == sizeof(delays) / sizeof(delays[0]) || !lin_ax_wait_for_focus(r, delays[i]))
            return LIN_AX_NO_FOCUS;
    }
    if (before && (strcmp(before->owner, s->owner) || strcmp(before->window, s->window) ||
                   strcmp(before->field, s->field))) return LIN_AX_CHANGED;
    if (!lin_ax_identity(r, s)) return LIN_AX_SECURE;
    LinAxObject window = {s->owner, s->window}, field = {s->owner, s->field};
    uint64_t win_state, state;
    if (!lin_ax_state(r, window, &win_state) || !lin_ax_window_active(win_state) ||
        !lin_ax_state(r, field, &state) || !LIN_AX_HAS(state, LIN_AX_FOCUSED)) return LIN_AX_NO_FOCUS;
    // AT-SPI SENSITIVE means the widget can receive user input.
    if (!LIN_AX_HAS(state, LIN_AX_SENSITIVE) || LIN_AX_HAS(state, LIN_AX_DEFUNCT) ||
        !lin_ax_role(r, field, &s->role)) return LIN_AX_UNSUPPORTED;
    if (s->role == LIN_AX_PASSWORD) return LIN_AX_SECURE;
    if (s->role != LIN_AX_TEXT_ROLE && s->role != LIN_AX_ENTRY) return LIN_AX_UNSUPPORTED;
    s->multiline = LIN_AX_HAS(state, LIN_AX_MULTI_LINE);
    s->gtk4_view = !LIN_AX_HAS(state, LIN_AX_ENABLED);
    if (s->gtk4_view && (!s->multiline || s->role != LIN_AX_TEXT_ROLE ||
        !LIN_AX_HAS(state, LIN_AX_EDITABLE) || !LIN_AX_HAS(state, LIN_AX_FOCUSABLE))) return LIN_AX_UNSUPPORTED;
    // A pre-summon probe may only retain identifiers and offsets. Never ask
    // for field attributes or text before the explicit command.
    if (task == LIN_AX_ANCHOR) return lin_ax_range(r, field, &s->start, &s->end);
    bool plain = true;
    if (!lin_ax_attributes_safe(r, field, &plain)) return LIN_AX_SECURE;
    status = lin_ax_range(r, field, &s->start, &s->end);
    if (status != LIN_AX_READY) return status;
    if (before && !lin_ax_same_target(before, s)) return LIN_AX_CHANGED;
    s->writable = plain && lin_ax_plain_editor(r, field, state, s->role) &&
                  lin_ax_property(r, field, "CharacterCount", &s->total) && s->total >= s->end;
    if (task == LIN_AX_REPLACE && s->total != before->total) return LIN_AX_CHANGED;
    if (s->gtk4_view) {
        LinAxActions actions = {0};
        if (!s->writable || !lin_ax_view_run(r, field, s->total, true) ||
            !lin_ax_gtk4_actions(r, field, &actions)) return LIN_AX_UNSUPPORTED;
        // Even when a safe write isn't possible the selected span can be
        // reviewed. No text outside that span is requested on this path.
        if (lin_ax_partial(s) && (actions.history || s->total > LIN_AX_GTK4_MAX_CHARS)) s->writable = false;
        if (task == LIN_AX_REPLACE && !s->writable) return LIN_AX_CHANGED;
        if (!lin_ax_gtk4_plain(r, field, s, s->writable ? 0 : s->start,
                                s->writable ? s->total : s->end, s->total, actions)) return LIN_AX_UNSUPPORTED;
        // A slow provider could have reported a new selection during the scan.
        if (!lin_ax_state_matches(r, s, state) || !lin_ax_range_matches(r, field, s)) return LIN_AX_CHANGED;
    } else if (s->writable) {
        // GtkEntry can silently truncate a suffix to its configured max length.
        // GTK 3 views provide no reliable history signal for partial writes.
        if (s->multiline && !lin_ax_view_run(r, field, s->total, true)) return LIN_AX_UNSUPPORTED;
        s->writable = !lin_ax_partial(s) && (!s->multiline || lin_ax_view_run(r, field, s->total, false));
    }
    if (task == LIN_AX_REPLACE && !s->writable) return LIN_AX_CHANGED;

    LIN_AX_REPLY(m) = lin_ax_call(r, field, LIN_AX_TEXT, "GetText", "s", "ii", s->start, s->end);
    const char *text;
    if (!m || lin_ax_api.read(m, "s", &text) <= 0) return LIN_AX_INCOMPLETE;
    size_t len = strnlen(text, sizeof(s->text));
    if (len > LIN_AX_MAX_TEXT) return LIN_AX_TOO_LARGE;
    // sd-bus validates UTF-8 for 's'. Reject a short/truncated/surrogate-counted result.
    int32_t chars = 0;
    for (size_t i = 0; i < len; i++) if (((unsigned char)text[i] & 0xc0) != 0x80) chars++;
    if (chars != s->end - s->start) return LIN_AX_INCOMPLETE;
    if (task == LIN_AX_REPLACE && strcmp(before->text, text)) return LIN_AX_CHANGED;
    if (s->writable && lin_ax_partial(s)) {
        if (!lin_ax_state_matches(r, s, state) || !lin_ax_range_matches(r, field, s) ||
            !lin_ax_original(r, field, s, text, len) ||
            (task == LIN_AX_REPLACE && strcmp(before->original, s->original))) return LIN_AX_CHANGED;
    }
    int32_t a, b;
    uint32_t role;
    uint64_t after;
    if (!lin_ax_state(r, window, &win_state) || !lin_ax_window_active(win_state) ||
        !lin_ax_state(r, field, &after) || after != state || !lin_ax_role(r, field, &role) || role != s->role ||
        !lin_ax_attributes_safe(r, field, &plain) ||
        lin_ax_range(r, field, &a, &b) != LIN_AX_READY || a != s->start || b != s->end) return LIN_AX_CHANGED;
    s->writable = s->writable && plain && lin_ax_text_chars(text, s->multiline) == s->end - s->start &&
                  lin_ax_property_is(r, field, "CharacterCount", s->total);
    memcpy(s->text, text, len + 1);
    return LIN_AX_READY;
}

static bool lin_ax_text_matches(LinAxRequest *r, LinAxObject field, int32_t end, const char *expected) {
    LIN_AX_REPLY(m) = lin_ax_call(r, field, LIN_AX_TEXT, "GetText", "s", "ii", 0, end);
    const char *actual;
    return m && lin_ax_api.read(m, "s", &actual) > 0 && !strcmp(actual, expected);
}

static bool lin_ax_gtk4_stable(LinAxRequest *r, LinAxObject field, const LinAxSelection *s, int32_t len) {
    LinAxActions actions = {0};
    return lin_ax_gtk4_actions(r, field, &actions) && (!lin_ax_partial(s) || !actions.history) &&
           lin_ax_gtk4_plain(r, field, s, 0, len, len, actions);
}

// Calls on this bus still address the same unique owner and both object paths.
static bool lin_ax_editor_focused(LinAxRequest *r, const LinAxSelection *s, int32_t len, uint64_t *expected) {
    LinAxObject window = {s->owner, s->window}, field = {s->owner, s->field};
    uint64_t state;
    uint32_t role;
    bool plain = true;
    if (!lin_ax_state(r, window, &state) || !lin_ax_window_active(state) ||
        !lin_ax_state(r, field, &state)) return false;
    *expected = state;
    return LIN_AX_HAS(state, LIN_AX_FOCUSED) &&
           !LIN_AX_HAS(state, LIN_AX_DEFUNCT) && LIN_AX_HAS(state, LIN_AX_ENABLED) != s->gtk4_view &&
           LIN_AX_HAS(state, LIN_AX_SENSITIVE) && lin_ax_role(r, field, &role) && role == s->role &&
           LIN_AX_HAS(state, LIN_AX_MULTI_LINE) == s->multiline &&
           lin_ax_attributes_safe(r, field, &plain) && plain && lin_ax_plain_editor(r, field, state, role) &&
           (!s->multiline || (lin_ax_view_run(r, field, len, true) &&
             (s->gtk4_view ? (lin_ax_gtk4_stable(r, field, s, len) && lin_ax_state_matches(r, s, state)) :
                             lin_ax_view_run(r, field, len, false))));
}

// GetText(0, oldEnd) alone will also match a prefix after an append. Recheck
// the pinned field, exact selection and full length after the final byte read.
// SetTextContents has no compare-and-swap, so keep the write adjacent.
static bool lin_ax_still_selected(LinAxRequest *r, const LinAxSelection *s) {
    LinAxObject field = {s->owner, s->field};
    const char *expected = lin_ax_partial(s) ? s->original : s->text;
    LinAxActions actions = {0};
    uint64_t state;
    return s->writable && *expected && lin_ax_text_matches(r, field, s->total, expected) &&
           lin_ax_editor_focused(r, s, s->total, &state) &&
           lin_ax_text_matches(r, field, s->total, expected) &&
           (!lin_ax_partial(s) || (lin_ax_gtk4_actions(r, field, &actions) && !actions.history)) &&
           lin_ax_range_matches(r, field, s) &&
           lin_ax_state_matches(r, s, state);
}

// A successful SetTextContents can still truncate or ignore the value. Only
// inspect the written buffer when the same editor, new length and caret (or
// new whole-field selection) agree. Verify both adjacent spans too.
static bool lin_ax_readback(LinAxRequest *r, const LinAxSelection *s, const char *dst, uint64_t host) {
    LinAxObject field = {s->owner, s->field};
    int32_t len = lin_ax_text_chars(dst, s->multiline);
    uint64_t state;
    if (len <= 0 || !lin_ax_editor_focused(r, s, len, &state) ||
        !lin_ax_property_is(r, field, "CharacterCount", len)) return false;
    int32_t start, end;
    int status = lin_ax_range(r, field, &start, &end);
    if (status == LIN_AX_EMPTY) {
        // GtkEntry exposed as TEXT resets the insertion point to zero on
        // SetTextContents. GtkTextView and ENTRY report the end instead.
        int32_t caret = s->role == LIN_AX_TEXT_ROLE && !s->multiline ? 0 : len;
        if (!lin_ax_property_is(r, field, "CaretOffset", caret)) return false;
    } else if (status != LIN_AX_READY || start || end != len) return false;
    if (!lin_ax_text_matches(r, field, len, dst) ||
        !lin_ax_property_is(r, field, "CharacterCount", len) || !lin_ax_state_matches(r, s, state)) return false;

    // GTK puts the caret at the end of the document. After verifying the sole
    // text write, place it just after the replacement if the user hasn't moved
    // it. An unavailable caret operation never retries or invalidates the edit.
    int32_t suffix = s->total - s->end;
    if (s->gtk4_view && suffix > 0 && suffix < len && status == LIN_AX_EMPTY &&
        lin_ax_range(r, field, &start, &end) == LIN_AX_EMPTY &&
        lin_ax_state_matches(r, s, state) && lin_ax_property_is(r, field, "CaretOffset", len) &&
        !gui2_linux_shell_is_headless(host)) {
        LIN_AX_REPLY(caret) = lin_ax_call(r, field, LIN_AX_TEXT, "SetCaretOffset", "b", "i", len - suffix);
        (void)caret;
    }
    return true;
}
