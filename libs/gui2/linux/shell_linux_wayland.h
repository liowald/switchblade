// Wayland layer-shell overlay, transparent click-outside backdrop, and fractional-scale
// helpers included exclusively by shell_linux_display.c.
#pragma once

#include "shell_linux_internal.h"
#include "shell_linux_wayland_proto.h"
#define SB_SH_IME_WAYLAND_PROTO
#define SB_SH_IME_WAYLAND_SHELL
#include "shell_linux_ime.h"
#define SB_WL_CLIP_OFFER_SHELL
#include "wl_clip_offer.h"
#include <math.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static inline uint32_t sb_sh_wl_buffer_scale(const LinuxShell *s) {
    if (s->wl_viewport) return 1u;
    int sc_i = (int)roundf(s->base_scale > 0.0f ? s->base_scale : 1.0f);
    if (sc_i > 1 && s->wl_surf && wl_surface_get_version(s->wl_surf) >= 3u) return (uint32_t)sc_i;
    return 1u;
}

static inline bool sb_sh_wl_wants_layer_shell(const LinuxShell *s) {
    return sb_sh_wayland_use_layer_shell(
        s->wl_layer_shell != NULL, s->daemon_mode, getenv("SWITCHBLADE_WAYLAND_LAYER_SHELL"));
}

static inline void sb_sh_wl_bind_ext_global(
    LinuxShell *s, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t ver
) {
    if (strcmp(iface, wl_shm_interface.name) == 0 && !s->wl_shm) {
        s->wl_shm = wl_registry_bind(reg, name, &wl_shm_interface, 1u);
    } else if (strcmp(iface, sb_wp_viewporter_interface.name) == 0 && !s->wl_viewporter) {
        s->wl_viewporter = wl_registry_bind(reg, name, &sb_wp_viewporter_interface, 1u);
    } else if (strcmp(iface, sb_wp_fractional_scale_manager_v1_interface.name) == 0 && !s->wl_frac_mgr) {
        s->wl_frac_mgr = wl_registry_bind(reg, name, &sb_wp_fractional_scale_manager_v1_interface, 1u);
    } else if (strcmp(iface, sb_zwlr_layer_shell_v1_interface.name) == 0 && !s->wl_layer_shell) {
        uint32_t bind_ver = ver < 4u ? ver : 4u;
        s->wl_layer_shell = wl_registry_bind(reg, name, &sb_zwlr_layer_shell_v1_interface, bind_ver);
        s->wl_layer_shell_ver = bind_ver;
    } else if (strcmp(iface, sb_zwp_text_input_manager_v3_interface.name) == 0 && !s->wl_ti_mgr) {
        s->wl_ti_mgr = wl_registry_bind(reg, name, &sb_zwp_text_input_manager_v3_interface, 1u);
        sb_sh_wl_ime_maybe_create(s);
    } else if (strcmp(iface, "ext_data_control_manager_v1") == 0 ||
               strcmp(iface, "zwlr_data_control_manager_v1") == 0) {
        s->wl_has_data_control = true;
        // Registry globals can arrive in either order. Prefer the existing watcher.
        sb_sh_wl_clip_destroy(s);
    } else if (strcmp(iface, wl_data_device_manager_interface.name) == 0) {
        sb_sh_wl_clip_bind_mgr(s, reg, name, ver);
    }
}

static void sb_sh_wl_backdrop_destroy(LinuxShell *s) {
    if (s->wl_ptr_surf && s->wl_ptr_surf == s->wl_backdrop_surf) s->wl_ptr_surf = NULL;
    if (s->wl_backdrop_viewport) { sb_wp_viewport_destroy(s->wl_backdrop_viewport); s->wl_backdrop_viewport = NULL; }
    if (s->wl_backdrop_layer) { sb_zwlr_layer_surface_v1_destroy(s->wl_backdrop_layer); s->wl_backdrop_layer = NULL; }
    if (s->wl_backdrop_surf) { wl_surface_destroy(s->wl_backdrop_surf); s->wl_backdrop_surf = NULL; }
    if (s->wl_backdrop_buf) { wl_buffer_destroy(s->wl_backdrop_buf); s->wl_backdrop_buf = NULL; }
}

static struct wl_buffer *sb_sh_wl_make_transparent_1x1(struct wl_shm *shm) {
    if (!shm) return NULL;
    int fd = memfd_create("switchblade-backdrop", MFD_CLOEXEC);
    if (fd < 0) return NULL;
    // ftruncate zero-fills the 4-byte ARGB8888 pixel (fully transparent).
    if (ftruncate(fd, 4) != 0) { close(fd); return NULL; }
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, 4);
    close(fd);
    if (!pool) return NULL;
    struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, 1, 1, 4, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    return buf;
}

static void sb_sh_wl_backdrop_cfg(
    void *d, struct sb_zwlr_layer_surface_v1 *ls, uint32_t serial, uint32_t w, uint32_t h
) {
    LinuxShell *s = (LinuxShell *)d;
    sb_zwlr_layer_surface_v1_ack_configure(ls, serial);
    if (w == 0u || h == 0u || !s->wl_backdrop_surf || !s->wl_backdrop_buf || !s->wl_backdrop_viewport) return;
    sb_wp_viewport_set_destination(s->wl_backdrop_viewport, (int32_t)w, (int32_t)h);
    wl_surface_attach(s->wl_backdrop_surf, s->wl_backdrop_buf, 0, 0);
    if (wl_surface_get_version(s->wl_backdrop_surf) >= 4u) {
        wl_surface_damage_buffer(s->wl_backdrop_surf, 0, 0, 1, 1);
    } else {
        wl_surface_damage(s->wl_backdrop_surf, 0, 0, (int32_t)w, (int32_t)h);
    }
    wl_surface_commit(s->wl_backdrop_surf);
}

static void sb_sh_wl_backdrop_closed(void *d, struct sb_zwlr_layer_surface_v1 *ls) {
    (void)ls;
    sb_sh_wl_backdrop_destroy((LinuxShell *)d);
}

static const struct sb_zwlr_layer_surface_v1_listener sb_sh_wl_backdrop_l = {
    .configure = sb_sh_wl_backdrop_cfg,
    .closed    = sb_sh_wl_backdrop_closed,
};

// Creates a transparent fullscreen click-catcher on LAYER_TOP (strictly beneath the panel on
// LAYER_OVERLAY so ordering is guaranteed by the protocol) using a 1x1 wl_shm buffer stretched
// with wp_viewport. Returns true when active.
static bool sb_sh_wl_backdrop_create(LinuxShell *s) {
    if (!s->wl_comp || !s->wl_layer_shell || !s->wl_shm || !s->wl_viewporter) return false;
    s->wl_backdrop_buf = sb_sh_wl_make_transparent_1x1(s->wl_shm);
    if (!s->wl_backdrop_buf) return false;
    s->wl_backdrop_surf = wl_compositor_create_surface(s->wl_comp);
    if (!s->wl_backdrop_surf) { sb_sh_wl_backdrop_destroy(s); return false; }
    s->wl_backdrop_viewport = sb_wp_viewporter_get_viewport(s->wl_viewporter, s->wl_backdrop_surf);
    if (!s->wl_backdrop_viewport) { sb_sh_wl_backdrop_destroy(s); return false; }
    s->wl_backdrop_layer = sb_zwlr_layer_shell_v1_get_layer_surface(
        s->wl_layer_shell, s->wl_backdrop_surf, NULL, SB_WLR_LAYER_TOP, "switchblade-backdrop");
    if (!s->wl_backdrop_layer) { sb_sh_wl_backdrop_destroy(s); return false; }
    sb_zwlr_layer_surface_v1_add_listener(s->wl_backdrop_layer, &sb_sh_wl_backdrop_l, s);
    sb_zwlr_layer_surface_v1_set_anchor(
        s->wl_backdrop_layer,
        SB_WLR_ANCHOR_TOP | SB_WLR_ANCHOR_BOTTOM | SB_WLR_ANCHOR_LEFT | SB_WLR_ANCHOR_RIGHT);
    sb_zwlr_layer_surface_v1_set_size(s->wl_backdrop_layer, 0u, 0u);
    sb_zwlr_layer_surface_v1_set_exclusive_zone(s->wl_backdrop_layer, -1);
    sb_zwlr_layer_surface_v1_set_keyboard_interactivity(s->wl_backdrop_layer, SB_WLR_KBD_NONE);
    wl_surface_commit(s->wl_backdrop_surf);
    return true;
}

static void sb_sh_wl_layer_cfg(
    void *d, struct sb_zwlr_layer_surface_v1 *ls, uint32_t serial, uint32_t w, uint32_t h
) {
    // The launcher is unanchored (centered) and owns its logical size (including compact-panel
    // height transitions), so ack the configure without letting stale echoes clobber w_pt/h_pt.
    (void)w; (void)h;
    LinuxShell *s = (LinuxShell *)d;
    sb_zwlr_layer_surface_v1_ack_configure(ls, serial);
    s->configured = true;
}

static void sb_sh_wl_layer_closed(void *d, struct sb_zwlr_layer_surface_v1 *ls) {
    (void)ls;
    LinuxShell *s = (LinuxShell *)d;
    if (s->daemon_mode) {
        sb_sh_push_ev(s, (HostEvent){ .kind = GUI2_EV_BLUR, .t_ns = sb_sh_mono_ns() });
    } else {
        s->closed = true;
        sb_sh_push_ev(s, (HostEvent){ .kind = GUI2_EV_QUIT, .t_ns = sb_sh_mono_ns() });
    }
}

static const struct sb_zwlr_layer_surface_v1_listener sb_sh_wl_layer_l = {
    .configure = sb_sh_wl_layer_cfg,
    .closed    = sb_sh_wl_layer_closed,
};

static bool sb_sh_wl_attach_layer_role(LinuxShell *s, int32_t lw, int32_t lh, bool want_backdrop) {
    bool has_backdrop = (want_backdrop && s->daemon_mode) ? sb_sh_wl_backdrop_create(s) : false;
    s->wl_layer_surf = sb_zwlr_layer_shell_v1_get_layer_surface(
        s->wl_layer_shell, s->wl_surf, NULL, SB_WLR_LAYER_OVERLAY, "switchblade");
    if (!s->wl_layer_surf) {
        sb_sh_wl_backdrop_destroy(s);
        return false;
    }
    sb_zwlr_layer_surface_v1_add_listener(s->wl_layer_surf, &sb_sh_wl_layer_l, s);
    sb_zwlr_layer_surface_v1_set_anchor(s->wl_layer_surf, 0u);
    sb_zwlr_layer_surface_v1_set_exclusive_zone(s->wl_layer_surf, 0);
    sb_zwlr_layer_surface_v1_set_margin(s->wl_layer_surf, 0, 0, 0, 0);
    sb_zwlr_layer_surface_v1_set_size(s->wl_layer_surf, (uint32_t)lw, (uint32_t)lh);
    // With a click-catcher backdrop, EXCLUSIVE guarantees immediate keyboard focus on summon
    // across wlroots/Sway/Hyprland/Niri/KWin while clicks outside still dismiss. Without a
    // backdrop, prefer ON_DEMAND (v4+) so clicking another window triggers wl_keyboard.leave.
    uint32_t kbd = (has_backdrop || s->wl_layer_shell_ver < 4u)
                   ? SB_WLR_KBD_EXCLUSIVE : SB_WLR_KBD_ON_DEMAND;
    sb_zwlr_layer_surface_v1_set_keyboard_interactivity(s->wl_layer_surf, kbd);
    return true;
}

static void sb_sh_wl_frac_preferred_scale(
    void *d, struct sb_wp_fractional_scale_v1 *fs, uint32_t scale_120
) {
    (void)fs;
    LinuxShell *s = (LinuxShell *)d;
    s->wl_frac_scale_120 = scale_120;
    uint32_t surf_ver = s->wl_surf ? wl_surface_get_version(s->wl_surf) : 1u;
    float next_base = sb_sh_wayland_pick_scale(
        getenv("SWITCHBLADE_SCALE"), s->wl_viewport != NULL,
        s->wl_frac_scale_120, s->wl_out_scale, surf_ver, NULL);
    if (fabsf(next_base - s->base_scale) < 0.001f) return;
    s->base_scale = next_base;
    s->scale = s->base_scale * (s->ui_scale > 0.0f ? s->ui_scale : 1.0f);
    if (s->gpu && s->visible) {
        sb_sh_display_apply_size(s, false, true);
        gui2_linux_gpu_resize(s->gpu, s->w_pt, s->h_pt, s->scale);
        uint64_t now = sb_sh_mono_ns();
        sb_sh_push_ev(s, (HostEvent){ .kind = GUI2_EV_RESIZE, .a = (int32_t)(s->w_pt * 16u), .b = (int32_t)(s->h_pt * 16u), .t_ns = now });
        sb_sh_push_ev(s, (HostEvent){ .kind = GUI2_EV_TICK, .a = GUI2_TICK_ANIMATION, .t_ns = now });
    }
}

static const struct sb_wp_fractional_scale_v1_listener sb_sh_wl_frac_l = {
    .preferred_scale = sb_sh_wl_frac_preferred_scale,
};

// Attaches wp_viewport (and wp_fractional_scale_v1 when both globals exist), updates
// base_scale/scale and wl_surface buffer_scale, and returns the clamped logical size.
static inline void sb_sh_wl_setup_surface_scale(LinuxShell *s, int32_t *out_lw, int32_t *out_lh) {
    if (s->wl_viewporter) {
        s->wl_viewport = sb_wp_viewporter_get_viewport(s->wl_viewporter, s->wl_surf);
    }
    if (s->wl_frac_mgr && s->wl_viewport) {
        s->wl_frac_scale = sb_wp_fractional_scale_manager_v1_get_fractional_scale(s->wl_frac_mgr, s->wl_surf);
        if (s->wl_frac_scale) sb_wp_fractional_scale_v1_add_listener(s->wl_frac_scale, &sb_sh_wl_frac_l, s);
    }
    uint32_t surf_ver = wl_surface_get_version(s->wl_surf);
    uint32_t bs = 1u;
    s->base_scale = sb_sh_wayland_pick_scale(
        getenv("SWITCHBLADE_SCALE"), s->wl_viewport != NULL,
        s->wl_frac_scale_120, s->wl_out_scale, surf_ver, &bs);
    s->scale = s->base_scale * (s->ui_scale > 0.0f ? s->ui_scale : 1.0f);
    if (surf_ver >= 3u) wl_surface_set_buffer_scale(s->wl_surf, (int32_t)bs);
    int32_t lw = 0, lh = 0;
    sb_sh_wayland_surface_dims_ex(
        s->w_pt, s->h_pt, s->ui_scale, s->scale, bs, s->wl_viewport != NULL,
        &lw, &lh, NULL, NULL);
    if (lw < 16) lw = 16;
    if (lh < 16) lh = 16;
    if (s->wl_viewport) sb_wp_viewport_set_destination(s->wl_viewport, lw, lh);
    if (out_lw) *out_lw = lw;
    if (out_lh) *out_lh = lh;
}

static inline void sb_sh_wl_destroy_surface_exts(LinuxShell *s) {
    sb_sh_wl_ime_on_hide(s);
    if (s->wl_ptr_surf && s->wl_ptr_surf == s->wl_surf) s->wl_ptr_surf = NULL;
    if (s->wl_layer_surf) { sb_zwlr_layer_surface_v1_destroy(s->wl_layer_surf); s->wl_layer_surf = NULL; }
    if (s->wl_frac_scale) { sb_wp_fractional_scale_v1_destroy(s->wl_frac_scale); s->wl_frac_scale = NULL; }
    if (s->wl_viewport) { sb_wp_viewport_destroy(s->wl_viewport); s->wl_viewport = NULL; }
    sb_sh_wl_backdrop_destroy(s);
}

static inline void sb_sh_wl_destroy_ext_globals(LinuxShell *s) {
    if (s->wl_frac_mgr) { sb_wp_fractional_scale_manager_v1_destroy(s->wl_frac_mgr); s->wl_frac_mgr = NULL; }
    if (s->wl_viewporter) { sb_wp_viewporter_destroy(s->wl_viewporter); s->wl_viewporter = NULL; }
    if (s->wl_layer_shell) { sb_zwlr_layer_shell_v1_destroy(s->wl_layer_shell); s->wl_layer_shell = NULL; }
    if (s->wl_shm) { wl_shm_destroy(s->wl_shm); s->wl_shm = NULL; }
    s->wl_layer_shell_ver = 0u;
}

// Non-blocking drain of already-readable Wayland events so a queued wl_keyboard.enter
// cancels a due pending blur even if the main thread stalled past SB_BLUR_DEBOUNCE_NS.
static inline void sb_sh_wl_drain_nonblock(LinuxShell *s) {
    if (!s->wl_dpy) return;
    int spins = 0;
    while (wl_display_prepare_read(s->wl_dpy) != 0) {
        if (wl_display_dispatch_pending(s->wl_dpy) < 0 || ++spins >= 32) return;
    }
    struct pollfd pfd = { .fd = wl_display_get_fd(s->wl_dpy), .events = POLLIN };
    int pr = poll(&pfd, 1, 0);
    if (pr > 0 && (pfd.revents & POLLIN)) {
        if (wl_display_read_events(s->wl_dpy) >= 0) {
            (void)wl_display_dispatch_pending(s->wl_dpy);
        }
    } else {
        wl_display_cancel_read(s->wl_dpy);
    }
}

static inline void sb_sh_flush_pending_blur(LinuxShell *s, bool drain_wl) {
    if (!s->focus.blur_pending) return;
    uint64_t now = sb_sh_mono_ns();
    if (now < s->focus.blur_due_ns) return;
    if (drain_wl && s->kind == GUI2_LINUX_SURFACE_WAYLAND) sb_sh_wl_drain_nonblock(s);
    if (sb_sh_focus_take_blur(&s->focus, now, s->daemon_mode, s->visible)) {
        sb_sh_push_ev(s, (HostEvent){ .kind = GUI2_EV_BLUR, .t_ns = now });
    }
}
