// Scope an explicit text request to one focused field in one active window.
// AT-SPI offsets are Unicode characters, the launcher ABI carries UTF-8 bytes.
#pragma once
#include "os_linux_ai_bus.h"

enum {
    LIN_AX_PENDING = 1, LIN_AX_READY = 2, LIN_AX_EMPTY = 3, LIN_AX_SECURE = 4,
    LIN_AX_TIMEOUT = 6, LIN_AX_NO_FOCUS = 7, LIN_AX_UNSUPPORTED = 8,
    LIN_AX_CHANGED = 9, LIN_AX_INCOMPLETE = 10, LIN_AX_TOO_LARGE = 11,
    LIN_AX_MAX_TEXT = 16384
};

typedef struct {
    char bus_id[48], owner[64], window[384], field[384], exe[128];
    uint32_t pid, role;
    int32_t start, end;
    bool writable;
    char text[LIN_AX_MAX_TEXT + 1];
} LinAxSelection;

// org.a11y.atspi.StateType bit positions and Role values.
enum {
    LIN_AX_ACTIVE = 1, LIN_AX_DEFUNCT = 6, LIN_AX_EDITABLE = 7, LIN_AX_ENABLED = 8,
    LIN_AX_FOCUSED = 12, LIN_AX_MULTI_LINE = 17, LIN_AX_SENSITIVE = 24,
    LIN_AX_SHOWING = 25, LIN_AX_SINGLE_LINE = 26, LIN_AX_VISIBLE = 30, LIN_AX_READ_ONLY = 43,
    LIN_AX_PASSWORD = 40, LIN_AX_TEXT_ROLE = 61, LIN_AX_ENTRY = 79
};
#define LIN_AX_HAS(state, bit) (((state) & (UINT64_C(1) << (bit))) != 0)

static bool lin_ax_state(LinAxRequest *r, LinAxObject obj, uint64_t *out) {
    LIN_AX_REPLY(m) = lin_ax_call(r, obj, LIN_AX_ACCESSIBLE, "GetState", "au", "");
    uint32_t lo, hi, extra;
    if (!m || lin_ax_api.enter(m, 'a', "u") <= 0 || lin_ax_api.read(m, "uu", &lo, &hi) <= 0 ||
        lin_ax_api.read(m, "u", &extra) != 0) return false;
    *out = lo | ((uint64_t)hi << 32);
    return true;
}

static bool lin_ax_role(LinAxRequest *r, LinAxObject obj, uint32_t *role) {
    LIN_AX_REPLY(m) = lin_ax_call(r, obj, LIN_AX_ACCESSIBLE, "GetRole", "u", "");
    return m && lin_ax_api.read(m, "u", role) > 0;
}

static bool lin_ax_window_active(uint64_t state) {
    return LIN_AX_HAS(state, LIN_AX_ACTIVE) && !LIN_AX_HAS(state, LIN_AX_DEFUNCT);
}

// No cache dump (includes unrelated labels), active-descendant assumption, or
// permanent event subscription. Cap the work and reject ambiguity/truncation.
static int lin_ax_locate(LinAxRequest *r, LinAxObject parent, unsigned depth,
                         unsigned *remaining, LinAxSelection *out) {
    if (depth > 32) return LIN_AX_UNSUPPORTED;
    LIN_AX_REPLY(m) = lin_ax_call(r, parent, LIN_AX_ACCESSIBLE, "GetChildren", "a(so)", "");
    if (!m || lin_ax_api.enter(m, 'a', "(so)") <= 0) return LIN_AX_UNSUPPORTED;
    for (;;) {
        const char *name, *path;
        int rc = lin_ax_api.read(m, "(so)", &name, &path);
        if (rc == 0) return 0;
        if (rc < 0 || !*remaining || strlen(path) >= sizeof(out->field)) return LIN_AX_UNSUPPORTED;
        --*remaining;
        if (!*name && depth) name = parent.name;
        if (*name != ':' || (depth && strcmp(name, parent.name))) return LIN_AX_UNSUPPORTED;
        LinAxObject child = {name, path};
        if (depth != 0) {
            uint64_t state;
            if (!lin_ax_state(r, child, &state)) return LIN_AX_UNSUPPORTED;
            if (depth == 1) {
                if (!lin_ax_window_active(state)) continue;
                if (*out->window) return LIN_AX_NO_FOCUS;
                if (!lin_ax_copy(out->window, sizeof(out->window), path) ||
                    !lin_ax_copy(out->owner, sizeof(out->owner), name)) return LIN_AX_UNSUPPORTED;
            } else {
                if (LIN_AX_HAS(state, LIN_AX_DEFUNCT)) continue;
                if (LIN_AX_HAS(state, LIN_AX_FOCUSED)) {
                    if (*out->field) return LIN_AX_NO_FOCUS;
                    if (!lin_ax_copy(out->field, sizeof(out->field), path)) return LIN_AX_UNSUPPORTED;
                    continue;
                }
            }
        }
        int status = lin_ax_locate(r, child, depth + 1, remaining, out);
        if (status) return status;
    }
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

static bool lin_ax_plain_entry(LinAxRequest *r, LinAxObject field, uint64_t state, uint32_t role) {
    if (!LIN_AX_HAS(state, LIN_AX_EDITABLE) || !LIN_AX_HAS(state, LIN_AX_SINGLE_LINE) ||
        LIN_AX_HAS(state, LIN_AX_MULTI_LINE) || LIN_AX_HAS(state, LIN_AX_READ_ONLY) ||
        !LIN_AX_HAS(state, LIN_AX_VISIBLE) || !LIN_AX_HAS(state, LIN_AX_SHOWING)) return false;
    LinAxObject app = {field.name, lin_ax_root};
    LIN_AX_REPLY(toolkit) = lin_ax_call(r, app, LIN_AX_PROPERTIES, "Get", "v", "ss",
                                        "org.a11y.atspi.Application", "ToolkitName");
    const char *name;
    if (!toolkit || lin_ax_api.read(toolkit, "v", "s", &name) <= 0 ||
        (strcasecmp(name, "gtk") && strcasecmp(name, "gtk4") && strcasecmp(name, "gtk+"))) return false;
    if (role != LIN_AX_ENTRY && (role != LIN_AX_TEXT_ROLE || !lin_ax_entry_action(r, field))) return false;
    LIN_AX_REPLY(m) = lin_ax_call(r, field, LIN_AX_ACCESSIBLE, "GetInterfaces", "as", "");
    if (!m || lin_ax_api.enter(m, 'a', "s") <= 0) return false;
    bool editable = false;
    for (int i = 0; i < 64; i++) {
        int rc = lin_ax_api.read(m, "s", &name);
        if (rc == 0) return editable;
        if (rc < 0 || strstr(name, "Hypertext") || strstr(name, "Hyperlink") || strstr(name, "Document")) return false;
        if (!strcmp(name, "org.a11y.atspi.EditableText")) editable = true;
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

static bool lin_ax_property_is(LinAxRequest *r, LinAxObject field, const char *prop, int32_t value) {
    LIN_AX_REPLY(m) = lin_ax_call(r, field, LIN_AX_PROPERTIES, "Get", "v", "ss", LIN_AX_TEXT, prop);
    int32_t count;
    return m && lin_ax_api.read(m, "v", "i", &count) > 0 && count == value;
}

// The FFI takes bytes. Check the outgoing replacement before it crosses D-Bus.
static int32_t lin_ax_entry_chars(const char *text) {
    const unsigned char *p = (const unsigned char *)text;
    int32_t count = 0;
    while (*p) {
        unsigned char ch = *p++;
        if (ch < 0x20 || ch == 0x7f || (ch >= 0x80 && ch < 0xc2) || ch > 0xf4) return -1;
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
    return a->pid == b->pid && a->role == b->role && a->start == b->start && a->end == b->end &&
           !strcmp(a->bus_id, b->bus_id) && !strcmp(a->owner, b->owner) && !strcmp(a->exe, b->exe) &&
           !strcmp(a->window, b->window) && !strcmp(a->field, b->field);
}

enum { LIN_AX_CAPTURE = 1, LIN_AX_REPLACE, LIN_AX_ANCHOR, LIN_AX_HANDOFF };

static int lin_ax_snapshot(LinAxRequest *r, LinAxSelection *s, int task, const LinAxSelection *before) {
    if ((task == LIN_AX_HANDOFF || task == LIN_AX_REPLACE) && !before) return LIN_AX_CHANGED;
    char registry[64];
    if (!lin_ax_owner(r, "org.a11y.atspi.Registry", registry, sizeof(registry))) return LIN_AX_UNSUPPORTED;
    unsigned remaining = 512;
    int status = lin_ax_locate(r, (LinAxObject){registry, lin_ax_root}, 0, &remaining, s);
    if (status) return status;
    if (!*s->field) return LIN_AX_NO_FOCUS;
    if (before && (strcmp(before->owner, s->owner) || strcmp(before->window, s->window) ||
                   strcmp(before->field, s->field))) return LIN_AX_CHANGED;
    if (!lin_ax_identity(r, s)) return LIN_AX_SECURE;
    LinAxObject window = {s->owner, s->window}, field = {s->owner, s->field};
    uint64_t win_state, state;
    if (!lin_ax_state(r, window, &win_state) || !lin_ax_window_active(win_state) ||
        !lin_ax_state(r, field, &state) || !LIN_AX_HAS(state, LIN_AX_FOCUSED)) return LIN_AX_NO_FOCUS;
    // AT-SPI SENSITIVE means the widget can receive user input.
    if (!LIN_AX_HAS(state, LIN_AX_ENABLED) || !LIN_AX_HAS(state, LIN_AX_SENSITIVE) ||
        LIN_AX_HAS(state, LIN_AX_DEFUNCT) || !lin_ax_role(r, field, &s->role)) return LIN_AX_UNSUPPORTED;
    if (s->role == LIN_AX_PASSWORD) return LIN_AX_SECURE;
    if (s->role != LIN_AX_TEXT_ROLE && s->role != LIN_AX_ENTRY) return LIN_AX_UNSUPPORTED;
    // A pre-summon probe may only retain identifiers and offsets. Never ask
    // for field attributes or text before the explicit command.
    if (task == LIN_AX_ANCHOR) return lin_ax_range(r, field, &s->start, &s->end);
    bool plain = true;
    if (!lin_ax_attributes_safe(r, field, &plain)) return LIN_AX_SECURE;
    status = lin_ax_range(r, field, &s->start, &s->end);
    if (status != LIN_AX_READY) return status;
    if (before && !lin_ax_same_target(before, s)) return LIN_AX_CHANGED;
    s->writable = plain && s->start == 0 && lin_ax_plain_entry(r, field, state, s->role) &&
                  lin_ax_property_is(r, field, "CharacterCount", s->end);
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
    int32_t a, b;
    uint32_t role;
    uint64_t after;
    if (!lin_ax_state(r, window, &win_state) || !lin_ax_window_active(win_state) ||
        !lin_ax_state(r, field, &after) || after != state || !lin_ax_role(r, field, &role) || role != s->role ||
        !lin_ax_attributes_safe(r, field, &plain) ||
        lin_ax_range(r, field, &a, &b) != LIN_AX_READY || a != s->start || b != s->end) return LIN_AX_CHANGED;
    s->writable = s->writable && plain && lin_ax_entry_chars(text) == s->end &&
                  lin_ax_property_is(r, field, "CharacterCount", s->end);
    memcpy(s->text, text, len + 1);
    return LIN_AX_READY;
}

static bool lin_ax_text_matches(LinAxRequest *r, LinAxObject field, int32_t end, const char *expected) {
    LIN_AX_REPLY(m) = lin_ax_call(r, field, LIN_AX_TEXT, "GetText", "s", "ii", 0, end);
    const char *actual;
    return m && lin_ax_api.read(m, "s", &actual) > 0 && !strcmp(actual, expected);
}

// Calls on this bus still address the same unique owner and both object paths.
static bool lin_ax_entry_focused(LinAxRequest *r, const LinAxSelection *s) {
    LinAxObject window = {s->owner, s->window}, field = {s->owner, s->field};
    uint64_t state;
    uint32_t role;
    bool plain = true;
    return lin_ax_state(r, window, &state) && lin_ax_window_active(state) &&
           lin_ax_state(r, field, &state) && LIN_AX_HAS(state, LIN_AX_FOCUSED) &&
           !LIN_AX_HAS(state, LIN_AX_DEFUNCT) && LIN_AX_HAS(state, LIN_AX_ENABLED) &&
           LIN_AX_HAS(state, LIN_AX_SENSITIVE) && lin_ax_role(r, field, &role) && role == s->role &&
           lin_ax_attributes_safe(r, field, &plain) && plain && lin_ax_plain_entry(r, field, state, role);
}

// GetText(0, oldEnd) alone will also match a prefix after an append. Recheck
// the pinned field, exact selection and full length after the final byte read.
// SetTextContents has no compare-and-swap, so keep the write adjacent.
static bool lin_ax_still_whole(LinAxRequest *r, const LinAxSelection *s) {
    LinAxObject field = {s->owner, s->field};
    int32_t start, end;
    return s->writable && !s->start && lin_ax_text_matches(r, field, s->end, s->text) &&
           lin_ax_entry_focused(r, s) && lin_ax_range(r, field, &start, &end) == LIN_AX_READY &&
           !start && end == s->end && lin_ax_property_is(r, field, "CharacterCount", end);
}

// A successful SetTextContents can still truncate or ignore the value. Only
// inspect the exact inserted span when the same entry, new length and caret
// (or new whole-field selection) agree. Any ambiguity is terminal.
static bool lin_ax_readback(LinAxRequest *r, const LinAxSelection *s, const char *dst) {
    LinAxObject field = {s->owner, s->field};
    int32_t len = lin_ax_entry_chars(dst);
    if (len <= 0 || !lin_ax_entry_focused(r, s) || !lin_ax_property_is(r, field, "CharacterCount", len)) return false;
    int32_t start, end;
    int status = lin_ax_range(r, field, &start, &end);
    if (status == LIN_AX_EMPTY) {
        // GtkEntry exposed as TEXT resets the insertion point to zero on
        // SetTextContents. ENTRY providers report the end of the inserted text.
        int32_t caret = s->role == LIN_AX_TEXT_ROLE ? 0 : len;
        if (!lin_ax_property_is(r, field, "CaretOffset", caret)) return false;
    } else if (status != LIN_AX_READY || start || end != len) return false;
    return lin_ax_text_matches(r, field, len, dst) &&
           lin_ax_property_is(r, field, "CharacterCount", len);
}
