#define _GNU_SOURCE
#include "watch_linux_internal.h"
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

// inotify watch table, name filters, .desktop ancestor landing, bounded home walk,
// and inotify event decoding/delta queuing for Linux live app + file watching.

// ============================================================================
// Name filters (mirrors idx_is_bundle + is_excluded_dir in src/index.blood)
// ============================================================================
static bool name_has_suffix_ci(const char *name, const char *suffix) {
    size_t nl = strlen(name), sl = strlen(suffix);
    if (nl < sl) return false;
    const char *p = name + nl - sl;
    for (size_t i = 0; i < sl; i++) {
        char a = (p[i] >= 'A' && p[i] <= 'Z') ? (char)(p[i] - 'A' + 'a') : p[i];
        char b = (suffix[i] >= 'A' && suffix[i] <= 'Z') ? (char)(suffix[i] - 'A' + 'a') : suffix[i];
        if (a != b) return false;
    }
    return true;
}

static bool is_bundle_name(const char *name) {
    return name_has_suffix_ci(name, ".app") || name_has_suffix_ci(name, ".xcodeproj") ||
           name_has_suffix_ci(name, ".xcworkspace") || name_has_suffix_ci(name, ".framework") ||
           name_has_suffix_ci(name, ".bundle") || name_has_suffix_ci(name, ".pkg") ||
           name_has_suffix_ci(name, ".photoslibrary");
}

static bool is_excluded_dir(const char *name) {
    size_t n = strlen(name);
    if (n == 0 || name[0] == '.') return true;
    if (n >= 8 && strcmp(name + n - 8, ".noindex") == 0) return true;
    switch (n) {
        case 4: return strcmp(name, "Pods") == 0 || strcmp(name, "dist") == 0 || strcmp(name, "objs") == 0 || strcmp(name, "venv") == 0;
        case 5: return strcmp(name, "build") == 0 || strcmp(name, "packs") == 0 || strcmp(name, "Music") == 0 || strcmp(name, "cache") == 0 || strcmp(name, "Cache") == 0;
        case 6: return strcmp(name, "target") == 0 || strcmp(name, "Caches") == 0 || strcmp(name, "vendor") == 0 || strcmp(name, "Movies") == 0;
        case 7: return strcmp(name, "Library") == 0 || strcmp(name, "derived") == 0;
        case 8: return strcmp(name, "Pictures") == 0 || strcmp(name, "GPUCache") == 0 || strcmp(name, "Carthage") == 0;
        case 9: return strcmp(name, "worktrees") == 0 || strcmp(name, "zig-cache") == 0 || strcmp(name, "elm-stuff") == 0 || strcmp(name, "artifacts") == 0;
        case 10: return strcmp(name, "Code Cache") == 0 || strcmp(name, "xcuserdata") == 0;
        case 11: return strcmp(name, "DerivedData") == 0 || strcmp(name, "__pycache__") == 0;
        case 12: return strcmp(name, "Applications") == 0 || strcmp(name, "node_modules") == 0;
        case 13: return strcmp(name, "site-packages") == 0 || strcmp(name, "oss-harnesses") == 0;
        case 14: return strcmp(name, "__pypackages__") == 0;
        case 16: return strcmp(name, "bower_components") == 0;
        case 17: return strcmp(name, "cmake-build-debug") == 0;
        case 19: return strcmp(name, "cmake-build-release") == 0;
        default: return false;
    }
}

// The delta wire format is line oriented: names carrying tabs/CR/LF are dropped at this boundary.
static bool name_is_plain(const char *name) {
    if (!name[0]) return false;
    return strpbrk(name, "\t\n\r") == NULL;
}

// Paths have no trailing slash except for the filesystem root.
static bool root_contains(const char *root, const char *path) {
    size_t n = strlen(root);
    return n > 0 && strncmp(root, path, n) == 0 && (path[n] == 0 || path[n] == '/' || root[n - 1] == '/');
}

// The host supplies a byte slice, without a terminator. Linux joins multiple
// roots with NUL. Only an absent list selects home, never a malformed list.
bool sb_watch_file_roots_init(LinuxWatch *w, const uint8_t *roots, size_t len) {
    if (len == 0) {
        roots = (const uint8_t *)w->home;
        len = strlen(w->home);
        if (len == 0) return true;
    }
    if (!roots || len >= sizeof(w->roots) || roots[len - 1] == 0) return false;
    while (len) {
        const uint8_t *sep = memchr(roots, 0, len);
        size_t n = sep ? (size_t)(sep - roots) : len;
        if (n == 0 || n >= WL_PATH_CAP || w->root_count == WL_MAX_FILE_ROOTS) return false;
        char *path = w->roots[w->root_count];
        size_t used = n;
        while (used > 1 && roots[used - 1] == '/') used--;
        memcpy(path, roots, used);
        path[used] = 0;
        if (!name_is_plain(path)) return false;
        for (int i = 0; i < w->root_count; i++) {
            if (root_contains(path, w->roots[i]) || root_contains(w->roots[i], path)) return false;
        }
        w->root_count++;
        if (!sep) break;
        roots = sep + 1;
        len -= n + 1;
    }
    return true;
}

// ============================================================================
// Watch table
// ============================================================================
static uint32_t app_dir_mask(void) {
    return IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | IN_CLOSE_WRITE |
           IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF | IN_ONLYDIR | IN_DONT_FOLLOW;
}

static uint32_t app_ancestor_mask(void) {
    return IN_CREATE | IN_MOVED_TO | IN_DELETE_SELF | IN_MOVE_SELF | IN_ONLYDIR | IN_DONT_FOLLOW;
}

static uint32_t file_dir_mask(void) {
    return IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | IN_ATTRIB |
           IN_DELETE_SELF | IN_MOVE_SELF | IN_EXCL_UNLINK | IN_ONLYDIR | IN_DONT_FOLLOW;
}

static int watch_slot(LinuxWatch *w) {
    for (int i = 0; i < w->ent_cap; i++) {
        if (w->ents[i].wd < 0) return i;
    }
    return -1;
}

static void watch_drop_index(LinuxWatch *w, int ix) {
    if (ix < 0 || ix >= w->ent_cap) return;
    WatchEnt *e = &w->ents[ix];
    int wd = e->wd;
    if (wd >= 0 && wd < WL_WD_MAP_CAP) w->wd_map[wd] = -1;
    if (e->kind == WATCH_FILE_DIR && w->live_file_watches > 0) w->live_file_watches--;
    e->wd = -1;
    e->kind = WATCH_FILE_DIR;
    e->app_index = -1;
    e->app_anc_for = 0;
    e->mask = 0;
    e->depth = 0;
    e->path[0] = 0;
}

// inotify follows inodes across renames. Descendants don't get IN_MOVE_SELF
// when their root moves, so leaving their watches would report out-of-scope
// changes under the old paths and permanently consume the shared budget.
static uint32_t drop_file_root(LinuxWatch *w, const char *root) {
    uint32_t anchors = 0;
    for (int i = 0; i < w->ent_cap; i++) {
        WatchEnt *e = &w->ents[i];
        if (e->wd < 0 || e->kind != WATCH_FILE_DIR) continue;
        if (!root_contains(root, e->path)) continue;
        anchors |= e->app_anc_for;
        (void)inotify_rm_watch(w->ino_fd, e->wd);
        watch_drop_index(w, i);
    }
    return anchors;
}

// Adds or renews a watch; *added is true only when a new table slot was consumed.
static int watch_add(
    LinuxWatch *w, const char *path, int kind, int app_index, int depth,
    uint32_t mask, int *err_out, bool *added
) {
    if (added) *added = false;
    int wd = inotify_add_watch(w->ino_fd, path, mask);
    if (wd < 0) {
        if (err_out) *err_out = errno;
        return -1;
    }
    if (err_out) *err_out = 0;
    if (wd < WL_WD_MAP_CAP && w->wd_map[wd] >= 0) {
        // Same inode (and therefore the same wd) can be wanted by several roles: an app ancestor
        // watch vs. the $HOME file walk, or an app dir that also sits inside the walk root. Merge
        // the masks instead of letting the later role silently replace the earlier one.
        WatchEnt *e = &w->ents[w->wd_map[wd]];
        // Moving a root into another watched tree delivers IN_MOVED_TO first.
        // Keep the old path and depth until IN_MOVE_SELF retires that subtree.
        if (kind == WATCH_FILE_DIR && depth > 0 && e->kind == WATCH_FILE_DIR && e->depth == 0) {
            if (err_out) *err_out = EEXIST;
            return -1;
        }
        uint32_t merged = e->mask | mask;
        if (merged != e->mask) {
            (void)inotify_add_watch(w->ino_fd, path, merged);
            e->mask = merged;
        }
        int old_kind = e->kind;
        if (kind == WATCH_APP_ANCESTOR) {
            e->app_anc_for |= (uint32_t)1u << (uint32_t)app_index;
            if (e->kind != WATCH_FILE_DIR && e->kind != WATCH_APP_DIR) {
                e->kind = WATCH_APP_ANCESTOR;
                e->app_index = app_index;
            }
        } else if (kind == WATCH_APP_DIR) {
            e->kind = WATCH_APP_DIR;
            e->app_index = app_index;
        } else if (e->kind == WATCH_APP_ANCESTOR) {
            e->kind = WATCH_FILE_DIR;
            e->app_index = -1;
        }
        if (old_kind != WATCH_FILE_DIR && e->kind == WATCH_FILE_DIR) {
            w->live_file_watches++;
        } else if (old_kind == WATCH_FILE_DIR && e->kind != WATCH_FILE_DIR && w->live_file_watches > 0) {
            w->live_file_watches--;
        }
        if (kind == WATCH_FILE_DIR || old_kind != WATCH_FILE_DIR) {
            e->depth = depth;
        }
        snprintf(e->path, sizeof(e->path), "%s", path);
        return wd;
    }
    int ix = watch_slot(w);
    if (ix < 0) {
        (void)inotify_rm_watch(w->ino_fd, wd);
        if (err_out) *err_out = ENOSPC;
        return -1;
    }
    WatchEnt *e = &w->ents[ix];
    e->wd = wd;
    e->kind = kind;
    e->app_index = app_index;
    e->app_anc_for = (kind == WATCH_APP_ANCESTOR) ? ((uint32_t)1u << (uint32_t)app_index) : 0u;
    e->mask = mask;
    e->depth = depth;
    snprintf(e->path, sizeof(e->path), "%s", path);
    if (wd < WL_WD_MAP_CAP) w->wd_map[wd] = ix;
    if (kind == WATCH_FILE_DIR) w->live_file_watches++;
    if (added) *added = true;
    return wd;
}

// ============================================================================
// .desktop watches (with ancestor landing so a not-yet-created dir attaches itself)
// ============================================================================
// Drops an app dir's ancestor landing without disturbing a file watch that shares its wd.
static void app_anchor_release(LinuxWatch *w, int i) {
    int wd = w->app_anchor_wd[i];
    w->app_anchor_wd[i] = -1;
    if (wd < 0 || wd >= WL_WD_MAP_CAP) return;
    int ix = w->wd_map[wd];
    if (ix < 0) return;
    WatchEnt *e = &w->ents[ix];
    e->app_anc_for &= ~((uint32_t)1u << (uint32_t)i);
    if (e->kind == WATCH_APP_ANCESTOR && e->app_anc_for == 0) {
        (void)inotify_rm_watch(w->ino_fd, wd);
        watch_drop_index(w, ix);
    }
}

// Attaches the .desktop dir watch, or lands a watch on its nearest existing ancestor. After the
// ancestor watch is in place the target is re-checked: a dir created inside the add-to-create
// window would otherwise never produce an event we could hear.
void sb_watch_app_attach(LinuxWatch *w, int i) {
    if (i < 0 || i >= w->app_dir_count || !w->app_dir[i][0]) return;
    for (int attempt = 0; attempt < 4; attempt++) {
        int err = 0;
        bool added = false;
        int wd = watch_add(w, w->app_dir[i], WATCH_APP_DIR, i, 0, app_dir_mask(), &err, &added);
        (void)added;
        if (wd >= 0) {
            w->app_wd[i] = wd;
            if (w->app_anchor_wd[i] >= 0) app_anchor_release(w, i);
            return;
        }
        if (err != ENOENT && err != ENOTDIR) return;

        char anc[WL_PATH_CAP];
        snprintf(anc, sizeof(anc), "%s", w->app_dir[i]);
        for (;;) {
            char *sl = strrchr(anc, '/');
            if (!sl) return;
            if (sl == anc) anc[1] = 0;
            else *sl = 0;
            if (!anc[0]) return;
            struct stat st;
            if (stat(anc, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
            int aerr = 0;
            bool aadded = false;
            int awd = watch_add(w, anc, WATCH_APP_ANCESTOR, i, 0, app_ancestor_mask(), &aerr, &aadded);
            (void)aerr;
            (void)aadded;
            if (awd >= 0) w->app_anchor_wd[i] = awd;
            break;
        }
        struct stat dst;
        if (stat(w->app_dir[i], &dst) != 0) return; // still missing: the ancestor watch reports it
    }
}

void sb_watch_app_dirs_init(LinuxWatch *w) {
    const char *home = w->home[0] ? w->home : getenv("HOME");
    int i = 0;
    if (home && home[0]) {
        int n = snprintf(w->app_dir[i], WL_PATH_CAP, "%s/.local/share/applications", home);
        if (n > 0 && n < WL_PATH_CAP) i++;
        n = snprintf(w->app_dir[i], WL_PATH_CAP, "%s/.local/share/flatpak/exports/share/applications", home);
        if (n > 0 && n < WL_PATH_CAP) i++;
    }
    snprintf(w->app_dir[i], WL_PATH_CAP, "%s", "/var/lib/flatpak/exports/share/applications");
    i++;
    snprintf(w->app_dir[i], WL_PATH_CAP, "%s", "/usr/local/share/applications");
    i++;
    snprintf(w->app_dir[i], WL_PATH_CAP, "%s", "/usr/share/applications");
    i++;
    w->app_dir_count = i;
    for (int k = 0; k < WL_APP_DIRS; k++) {
        w->app_wd[k] = -1;
        w->app_anchor_wd[k] = -1;
    }
}

// ============================================================================
// Bounded file walk: non-hidden, non-symlink, non-bundle, non-excluded dirs only
// ============================================================================
static bool watch_file_dir(LinuxWatch *w, const char *path, int depth) {
    return w->live_file_watches < WL_MAX_FILE_WATCHES &&
           watch_add(w, path, WATCH_FILE_DIR, -1, depth, file_dir_mask(), NULL, NULL) >= 0;
}

static void walk_children(LinuxWatch *w, const char *path, int depth) {
    if (depth >= WL_WATCH_DEPTH || w->live_file_watches >= WL_MAX_FILE_WATCHES) return;

    DIR *d = opendir(path);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && w->live_file_watches < WL_MAX_FILE_WATCHES) {
        const char *nm = de->d_name;
        if (nm[0] == '.') continue;
        if (!name_is_plain(nm)) continue;
        if (is_excluded_dir(nm)) continue;
        if (is_bundle_name(nm)) continue;
        char child[WL_PATH_CAP];
        int cl = snprintf(child, sizeof(child), "%s/%s", path, nm);
        if (cl <= 0 || (size_t)cl >= sizeof(child)) continue;
        struct stat st;
        if (lstat(child, &st) != 0 || !S_ISDIR(st.st_mode)) continue; /* lstat skips symlinks */
        if (watch_file_dir(w, child, depth + 1)) walk_children(w, child, depth + 1);
    }
    closedir(d);
}

void sb_watch_walk_roots(LinuxWatch *w) {
    // Give each top-level folder a watch before any one tree consumes the shared budget.
    bool attached[WL_MAX_FILE_ROOTS];
    for (int i = 0; i < w->root_count; i++) attached[i] = watch_file_dir(w, w->roots[i], 0);
    for (int i = 0; i < w->root_count; i++) {
        if (attached[i]) walk_children(w, w->roots[i], 0);
    }
}

// ============================================================================
// Delta accumulation
// ============================================================================
static void latch_files_full(LinuxWatch *w) {
    w->files_full = true;
    w->files_dirty = true;
}

static void queue_path(LinuxWatch *w, const char *path) {
    size_t l = strlen(path);
    if (l == 0 || l >= WL_PATH_CAP) return;
    if (!name_is_plain(path)) return;
    if (w->pending_len + l + 1u > WL_PENDING_CAP) {
        latch_files_full(w);
        return;
    }
    memcpy(w->pending + w->pending_len, path, l);
    w->pending[w->pending_len + l] = '\n';
    w->pending_len += l + 1u;
    w->files_dirty = true;
}

static void queue_dir_children(LinuxWatch *w, const char *path) {
    DIR *d = opendir(path);
    if (!d) return;
    int seen = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && seen < WL_NEW_DIR_CHILDREN) {
        const char *nm = de->d_name;
        if (nm[0] == '.') continue;
        if (!name_is_plain(nm)) continue;
        if (is_bundle_name(nm)) continue;
        char child[WL_PATH_CAP];
        int cl = snprintf(child, sizeof(child), "%s/%s", path, nm);
        if (cl <= 0 || (size_t)cl >= sizeof(child)) continue;
        queue_path(w, child);
        seen++;
    }
    closedir(d);
}

static void evict_record(LinuxWatch *w, const char *path) {
    pthread_mutex_lock(&w->mu);
    if (w->evict_count < WL_EVICT_PATHS) {
        snprintf(w->evict[w->evict_count], WL_PATH_CAP, "%s", path);
        w->evict_count++;
    } else {
        w->purge_all = true;
    }
    pthread_mutex_unlock(&w->mu);
}

// ============================================================================
// inotify event handling
// ============================================================================
static bool child_ignored(const char *name, bool is_dir) {
    if (name[0] == '.') return true;
    if (!name_is_plain(name)) return true;
    if (is_bundle_name(name)) return true;
    if (is_dir && is_excluded_dir(name)) return true;
    return false;
}

static void handle_event(LinuxWatch *w, const struct inotify_event *ev) {
    if (ev->mask & IN_Q_OVERFLOW) {
        latch_files_full(w);
        w->apps_dirty = true;
        return;
    }
    if (ev->wd < 0 || ev->wd >= WL_WD_MAP_CAP) return;
    int ix = w->wd_map[ev->wd];
    if (ix < 0) return;
    WatchEnt *e = &w->ents[ix];

    if (ev->mask & IN_IGNORED) {
        watch_drop_index(w, ix);
        return;
    }
    if (ev->mask & (IN_DELETE_SELF | IN_MOVE_SELF | IN_UNMOUNT)) {
        int kind = e->kind;
        bool file_root = kind == WATCH_FILE_DIR && e->depth == 0;
        int app_index = e->app_index;
        uint32_t anc = e->app_anc_for;
        char gone[WL_PATH_CAP];
        snprintf(gone, sizeof(gone), "%s", e->path);
        if (file_root) anc = drop_file_root(w, gone);
        else watch_drop_index(w, ix);
        for (int i = 0; i < w->app_dir_count; i++) {
            if (anc & ((uint32_t)1u << (uint32_t)i)) {
                w->app_anchor_wd[i] = -1;
                if (file_root) sb_watch_app_attach(w, i);
            }
        }
        if (kind == WATCH_APP_DIR) {
            w->app_wd[app_index] = -1;
            w->apps_dirty = true;
            sb_watch_app_attach(w, app_index);
        } else if (file_root) {
            // Explicit roots aren't index entries. A D for the root would leave its children.
            if (ev->mask & IN_MOVE_SELF) sb_watch_walk_roots(w);
            latch_files_full(w);
        } else if (kind != WATCH_APP_ANCESTOR) {
            queue_path(w, gone);
        }
        return;
    }
    if (e->app_anc_for != 0u && ev->len > 0 && ev->name[0] != 0 &&
        (ev->mask & (IN_CREATE | IN_MOVED_TO))) {
        uint32_t anc = e->app_anc_for;
        for (int i = 0; i < w->app_dir_count; i++) {
            if (anc & ((uint32_t)1u << (uint32_t)i)) sb_watch_app_attach(w, i);
        }
        w->apps_dirty = true;
        // The retry may have released this ancestor watch; re-resolve before touching the entry.
        ix = w->wd_map[ev->wd];
        if (ix < 0) return;
        e = &w->ents[ix];
    }
    if (e->kind == WATCH_APP_ANCESTOR) return;
    if (ev->len == 0 || ev->name[0] == 0) return;

    char path[WL_PATH_CAP];
    int pl = snprintf(path, sizeof(path), "%s/%s", e->path, ev->name);
    if (pl <= 0 || (size_t)pl >= sizeof(path)) return;

    if (e->kind == WATCH_APP_DIR) {
        w->apps_dirty = true;
        if (name_has_suffix_ci(ev->name, ".desktop")) evict_record(w, path);
        return;
    }

    bool is_dir_event = (ev->mask & IN_ISDIR) != 0;
    if (child_ignored(ev->name, is_dir_event)) return;

    if (is_dir_event) {
        if ((ev->mask & (IN_CREATE | IN_MOVED_TO)) && e->depth < WL_WATCH_DEPTH) {
            if (w->live_file_watches < WL_MAX_FILE_WATCHES) {
                int err = 0;
                bool added = false;
                struct stat st;
                if (lstat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
                    if (watch_add(w, path, WATCH_FILE_DIR, -1, e->depth + 1, file_dir_mask(), &err, &added) >= 0) {
                        (void)added;
                        queue_dir_children(w, path);
                    } else if (err == ENOSPC || err == EMFILE) {
                        latch_files_full(w);
                    }
                }
            } else {
                latch_files_full(w);
            }
        }
        queue_path(w, path);
        return;
    }

    if (ev->mask & (IN_CREATE | IN_MOVED_TO | IN_ATTRIB | IN_CLOSE_WRITE)) queue_path(w, path);
    else if (ev->mask & (IN_DELETE | IN_MOVED_FROM)) queue_path(w, path);
}

void sb_watch_read_events(LinuxWatch *w) {
    union {
        struct inotify_event ev;
        char raw[65536];
    } buf;
    for (;;) {
        ssize_t n = read(w->ino_fd, buf.raw, sizeof(buf.raw));
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            break;
        }
        ssize_t off = 0;
        while (off + (ssize_t)sizeof(struct inotify_event) <= n) {
            const struct inotify_event *ev = (const struct inotify_event *)(buf.raw + off);
            size_t step = sizeof(struct inotify_event) + ev->len;
            off += (ssize_t)step;
            handle_event(w, ev);
        }
    }
}
