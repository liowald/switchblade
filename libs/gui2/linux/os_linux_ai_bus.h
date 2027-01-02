// Private, optional sd-bus transport for an explicit AT-SPI request. No polling,
// session-wide listeners, subprocess arguments, implicit bus or service activation.
#pragma once
#include <dlfcn.h>
#include <stdarg.h>

typedef struct sd_bus LinAxBus;
typedef struct sd_bus_message LinAxMsg;
typedef struct sd_bus_slot LinAxPending;
typedef int (*LinAxHandler)(LinAxMsg *, void *, void *);
static struct {
    int (*new_bus)(LinAxBus **);
    int (*address)(LinAxBus *, const char *);
    int (*client)(LinAxBus *, int);
    int (*start)(LinAxBus *);
    int (*timeout)(LinAxBus *, uint64_t);
    int (*invoke)(LinAxBus *, const char *, const char *, const char *, const char *,
                  void *, LinAxMsg **, const char *, va_list);
    int (*submit)(LinAxBus *, LinAxPending **, const char *, const char *, const char *, const char *,
                  LinAxHandler, void *, const char *, ...);
    int (*process)(LinAxBus *, LinAxMsg **);
    int (*wait)(LinAxBus *, uint64_t);
    LinAxPending *(*cancel)(LinAxPending *);
    int (*message_errno)(LinAxMsg *);
    int (*signature)(LinAxMsg *, const char *);
    int (*enter)(LinAxMsg *, char, const char *);
    int (*leave)(LinAxMsg *);
    int (*read)(LinAxMsg *, const char *, ...);
    LinAxMsg *(*release)(LinAxMsg *);
    LinAxBus *(*close)(LinAxBus *);
} lin_ax_api;

static bool lin_ax_load_bus(void) {
    // This is only called by the single worker, never on the render thread.
    static bool attempted, loaded;
    if (attempted) return loaded;
    attempted = true;
    void *dl = dlopen("libsystemd.so.0", RTLD_LOCAL | RTLD_NOW);
    if (!dl) return false;
#define AX_BIND(member, symbol) do { \
    void *addr = dlsym(dl, "sd_bus_" #symbol); \
    if (!addr) { dlclose(dl); return false; } \
    memcpy(&lin_ax_api.member, &addr, sizeof(addr)); \
} while (0)
    AX_BIND(new_bus, new);
    AX_BIND(address, set_address);
    AX_BIND(client, set_bus_client);
    AX_BIND(start, start);
    AX_BIND(timeout, set_method_call_timeout);
    AX_BIND(invoke, call_methodv);
    AX_BIND(submit, call_method_async);
    AX_BIND(process, process);
    AX_BIND(wait, wait);
    AX_BIND(cancel, slot_unref);
    AX_BIND(message_errno, message_get_errno);
    AX_BIND(signature, message_has_signature);
    AX_BIND(enter, message_enter_container);
    AX_BIND(leave, message_exit_container);
    AX_BIND(read, message_read);
    AX_BIND(release, message_unref);
    AX_BIND(close, close_unref);
#undef AX_BIND
    loaded = true;
    return true;
}

typedef struct {
    LinAxBus *bus;
    uint64_t seq, deadline;
    bool timed_out;
} LinAxRequest;

typedef struct { const char *name, *path; } LinAxObject;

static const LinAxObject lin_ax_daemon = {"org.freedesktop.DBus", "/org/freedesktop/DBus"};
static const char lin_ax_root[] = "/org/a11y/atspi/accessible/root";
#define LIN_AX_ACCESSIBLE "org.a11y.atspi.Accessible"
#define LIN_AX_TEXT "org.a11y.atspi.Text"
#define LIN_AX_PROPERTIES "org.freedesktop.DBus.Properties"

static uint64_t lin_ax_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000 + (uint64_t)t.tv_nsec / 1000;
}

static bool lin_ax_current(uint64_t seq);

static uint64_t lin_ax_budget(LinAxRequest *r) {
    uint64_t now = lin_ax_now();
    if (now >= r->deadline) r->timed_out = true;
    if (r->timed_out || !lin_ax_current(r->seq)) return 0;
    uint64_t left = r->deadline - now;
    return left > 160000 ? 160000 : left;
}

static void lin_ax_release(LinAxMsg **m) {
    if (*m) lin_ax_api.release(*m);
}

#define LIN_AX_REPLY(name) LinAxMsg *name __attribute__((cleanup(lin_ax_release)))

static LinAxMsg *lin_ax_call(LinAxRequest *r, LinAxObject obj, const char *iface,
                             const char *method, const char *reply, const char *args, ...) {
    uint64_t us = lin_ax_budget(r);
    if (!us || lin_ax_api.timeout(r->bus, us) < 0) return NULL;
    LinAxMsg *m = NULL;
    va_list ap;
    va_start(ap, args);
    int rc = lin_ax_api.invoke(r->bus, obj.name, obj.path, iface, method, NULL, &m, args, ap);
    va_end(ap);
    if (rc == -ETIMEDOUT) r->timed_out = true;
    if (rc < 0 || !m || lin_ax_api.signature(m, reply) <= 0) {
        lin_ax_release(&m);
        return NULL;
    }
    return m;
}

static bool lin_ax_local_address(const char *address) {
    // Never allow a list, remote transport or a unixexec fallback. Accept the normal
    // filesystem and abstract socket forms, optionally followed by a D-Bus GUID.
    if (!address || strlen(address) > 512 || strchr(address, ';')) return false;
    if (strncmp(address, "unix:path=/", 11) && strncmp(address, "unix:abstract=", 14)) return false;
    const char *comma = strchr(address, ',');
    return !comma || (!strncmp(comma, ",guid=", 6) && strlen(comma + 6) == 32 &&
                      strspn(comma + 6, "0123456789abcdefABCDEF") == 32);
}

static bool lin_ax_connect(LinAxRequest *r, const char *address) {
    uint64_t us = lin_ax_budget(r);
    return us && lin_ax_local_address(address) && lin_ax_api.new_bus(&r->bus) >= 0 &&
           lin_ax_api.address(r->bus, address) >= 0 && lin_ax_api.client(r->bus, 1) >= 0 &&
           lin_ax_api.timeout(r->bus, us) >= 0 && lin_ax_api.start(r->bus) >= 0;
}

static bool lin_ax_copy(char *dst, size_t cap, const char *value) {
    size_t len = strnlen(value, cap);
    if (!len || len == cap) return false;
    memcpy(dst, value, len + 1);
    return true;
}

static bool lin_ax_owner(LinAxRequest *r, const char *name, char *dst, size_t cap) {
    LIN_AX_REPLY(reply) = lin_ax_call(r, lin_ax_daemon, lin_ax_daemon.name, "GetNameOwner", "s", "s", name);
    const char *owner = NULL;
    return reply && lin_ax_api.read(reply, "s", &owner) > 0 && owner[0] == ':' && lin_ax_copy(dst, cap, owner);
}

static bool lin_ax_connect_accessibility(LinAxRequest *r) {
    if (!lin_ax_load_bus() || !lin_ax_connect(r, getenv("DBUS_SESSION_BUS_ADDRESS"))) return false;
    char owner[64];
    if (!lin_ax_owner(r, "org.a11y.Bus", owner, sizeof(owner))) return false;
    LinAxObject service = {owner, "/org/a11y/bus"};
    LIN_AX_REPLY(reply) = lin_ax_call(r, service, "org.a11y.Bus", "GetAddress", "s", "");
    const char *address = NULL;
    if (!reply || lin_ax_api.read(reply, "s", &address) <= 0) return false;
    r->bus = lin_ax_api.close(r->bus);
    return lin_ax_connect(r, address);
}
