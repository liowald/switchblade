// Unit tests for Linux system/display helpers (no display required):
//   clang -std=c11 -O2 -Wall -Wextra -Werror \
//     -Ilibs/gui2/linux -Ilibs/ui/mac -Ilibs/switchblade_host/mac \
//     tests/sys_linux_test.c \
//     libs/gui2/linux/os_linux_apps.c libs/gui2/linux/os_linux_procs.c \
//     libs/gui2/linux/os_linux_sysmon.c libs/gui2/linux/os_linux_wm.c \
//     libs/gui2/linux/watch_linux_scan.c \
//     $(pkg-config --cflags --libs xcb) -lpthread \
//     -o .build/sys_linux_test && .build/sys_linux_test
#define _GNU_SOURCE
#include "os_linux_internal.h"
#include "watch_linux_internal.h"
#include "shaders_wgsl.h"
#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <sys/socket.h>

// Minimal link stubs for unrelated host modules.
bool     gui2_linux_shell_is_headless(uint64_t host) { (void)host; return true; }
bool     gui2_linux_has_cmd(const char *cmd) { (void)cmd; return false; }
bool     gui2_linux_spawn_detached(char *const argv[]) { (void)argv; return false; }
bool     gui2_linux_find_desktop_icon(const char *p, char *o, uint64_t sz) { (void)p; (void)o; (void)sz; return false; }
void     os_lin_detach_stdio(void) {}
void     os_lin_write_all_fd(int fd, const void *buf, size_t len) { (void)fd; (void)buf; (void)len; }
int      os_lin_move_fd_above_stdio_cloexec(int fd) { return fd; }
bool     os_lin_has_terminal(void) { return false; }
bool     os_lin_spawn_detached_exec(const char *p, char *const argv[], const char *wd, bool term, size_t argc) {
    (void)p; (void)argv; (void)wd; (void)term; (void)argc; return false;
}
size_t   gui2_linux_run_child(char *const argv[], const Gui2LinuxChildOpts *opts,
                              char *out, size_t cap, int *out_exit_code) {
    (void)argv; (void)opts; (void)out; (void)cap;
    if (out_exit_code) *out_exit_code = -1;
    return 0u;
}

static void write_file(const char *path, const char *content) {
    FILE *f = fopen(path, "w");
    assert(f != NULL);
    size_t n = strlen(content);
    assert(fwrite(content, 1, n, f) == n);
    assert(fclose(f) == 0);
}

static void rm_rf(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (!S_ISDIR(st.st_mode)) { unlink(path); return; }
    DIR *d = opendir(path);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        char child[1024];
        snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
        rm_rf(child);
    }
    closedir(d);
    rmdir(path);
}

static void test_shader_bevel_present(void) {
    assert(gui2_shaders_wgsl[sizeof(gui2_shaders_wgsl) - 1u] == '\0');
    assert(strstr(gui2_shaders_wgsl, "fn sdf_continuous(") != NULL);
    assert(strstr(gui2_shaders_wgsl, "if (q.kind == 6u)") != NULL);
}

static void test_x11_panel_placement(void) {
    // Two 1920x1080 monitors side by side; right monitor is vertically offset by +200 and primary.
    OsLinMonitor mons[2] = {
        { .x = 0,    .y = 0,   .w = 1920, .h = 1080, .primary = false },
        { .x = 1920, .y = 200, .w = 1920, .h = 1080, .primary = true  },
    };
    int16_t x = 0, y = 0;

    // Pointer on left monitor -> centered on left, never straddling x=1920.
    os_lin_x11_pick_panel_pos(mons, 2, 3840, 1280, true, 100, 100, true, 2500, 500, 750, 460, &x, &y);
    assert(x == (1920 - 750) / 2);
    assert(y == (1080 - 460) / 3);

    // Pointer on right monitor -> centered on right with +200 vertical offset.
    os_lin_x11_pick_panel_pos(mons, 2, 3840, 1280, true, 2200, 400, false, 0, 0, 750, 460, &x, &y);
    assert(x == 1920 + (1920 - 750) / 2);
    assert(y == 200 + (1080 - 460) / 3);

    // Pointer in dead corner outside both monitors -> falls back to active window's monitor.
    os_lin_x11_pick_panel_pos(mons, 2, 3840, 1280, true, 2200, 50, true, 400, 400, 750, 460, &x, &y);
    assert(x == (1920 - 750) / 2);
    assert(y == (1080 - 460) / 3);

    // Neither pointer nor active window -> falls back to primary (index 1).
    os_lin_x11_pick_panel_pos(mons, 2, 3840, 1280, false, 0, 0, false, 0, 0, 750, 460, &x, &y);
    assert(x == 1920 + (1920 - 750) / 2);
    assert(y == 200 + (1080 - 460) / 3);

    // No primary -> falls back to mons[0].
    mons[1].primary = false;
    os_lin_x11_pick_panel_pos(mons, 2, 3840, 1280, false, 0, 0, false, 0, 0, 750, 460, &x, &y);
    assert(x == (1920 - 750) / 2);
    assert(y == (1080 - 460) / 3);

    // No RandR monitors -> falls back to root dimensions.
    os_lin_x11_pick_panel_pos(NULL, 0, 1920, 1080, false, 0, 0, false, 0, 0, 750, 460, &x, &y);
    assert(x == (1920 - 750) / 2);
    assert(y == (1080 - 460) / 3);

    // Panel larger than monitor -> anchored at monitor origin.
    OsLinMonitor small = { .x = 300, .y = 100, .w = 640, .h = 400, .primary = true };
    os_lin_x11_pick_panel_pos(&small, 1, 940, 500, false, 0, 0, false, 0, 0, 750, 460, &x, &y);
    assert(x == 300 && y == 100);
}

static void test_exec_basename_and_guards(void) {
    char out[128];
    os_lin_exec_line_basename("/usr/bin/kitty %u", out, sizeof(out));
    assert(strcmp(out, "kitty") == 0);

    os_lin_exec_line_basename("env -i -u FOO MOZ_ENABLE_WAYLAND=1 /usr/lib/firefox/firefox %u", out, sizeof(out));
    assert(strcmp(out, "firefox") == 0);

    os_lin_exec_line_basename("/usr/bin/env --unset=BAR -- /opt/app/my-app", out, sizeof(out));
    assert(strcmp(out, "my-app") == 0);

    os_lin_exec_line_basename("env -S 'FOO=1 bar'", out, sizeof(out));
    assert(out[0] == '\0');

    assert(os_lin_is_generic_bin(""));
    assert(os_lin_is_generic_bin("bash"));
    assert(os_lin_is_generic_bin("sh"));
    assert(os_lin_is_generic_bin("python3"));
    assert(os_lin_is_generic_bin("python3.12"));
    assert(os_lin_is_generic_bin("flatpak"));
    assert(os_lin_is_generic_bin("snap"));
    assert(os_lin_is_generic_bin("switchblade"));
    assert(os_lin_is_generic_bin("switchblade-dev"));
    assert(!os_lin_is_generic_bin("kitty"));
    assert(!os_lin_is_generic_bin("firefox"));

    // Lifecycle & kill guards never touch PID 0, PID 1, self, or generic shells/interpreters.
    assert(switchblade_mac_kill_process(0, 0, 0) == 0u);
    assert(switchblade_mac_kill_process(0, 1, 1) == 0u);
    assert(switchblade_mac_kill_process(0, (uint64_t)getpid(), 1) == 0u);
    assert(switchblade_mac_app_lifecycle((const uint8_t *)"switchblade", 11, SWITCHBLADE_APP_OP_QUIT) == 0);
    assert(switchblade_mac_app_lifecycle((const uint8_t *)"bash", 4, SWITCHBLADE_APP_OP_FORCE_QUIT) == 0);
    assert(switchblade_mac_app_lifecycle((const uint8_t *)"python3", 7, SWITCHBLADE_APP_OP_QUIT) == 0);

    // #116: Transparent wrapper unwrapping, Flatpak/Snap target extraction, and fail-closed wrappers.
    OsLinAppTarget t;
    os_lin_parse_exec_target("env BAMF_DESKTOP_FILE_HINT=/a.desktop /usr/bin/foo %U", NULL, &t);
    assert(t.kind == OS_LIN_TARGET_BIN && strcmp(t.value, "foo") == 0);

    os_lin_parse_exec_target("nohup nice -n 5 setsid -f /usr/bin/bar", NULL, &t);
    assert(t.kind == OS_LIN_TARGET_BIN && strcmp(t.value, "bar") == 0);

    os_lin_parse_exec_target("systemd-run --user --scope --unit=app-x -- /usr/bin/baz", NULL, &t);
    assert(t.kind == OS_LIN_TARGET_BIN && strcmp(t.value, "baz") == 0);

    os_lin_parse_exec_target("dbus-launch --exit-with-session /usr/bin/qux", NULL, &t);
    assert(t.kind == OS_LIN_TARGET_BIN && strcmp(t.value, "qux") == 0);

    os_lin_parse_exec_target(
        "/usr/bin/flatpak run --branch=stable --arch=x86_64 --command=firefox --file-forwarding org.mozilla.firefox @@u %u @@",
        "firefox", &t);
    assert(t.kind == OS_LIN_TARGET_FLATPAK && strcmp(t.value, "org.mozilla.firefox") == 0);
    assert(t.is_sandbox_wrapper && t.wm_class[0] == '\0');

    os_lin_parse_exec_target("flatpak run --unknown-flag org.mozilla.firefox", "firefox", &t);
    assert(t.kind == OS_LIN_TARGET_NONE && t.is_sandbox_wrapper && t.wm_class[0] == '\0');

    os_lin_parse_exec_target("flatpak list", NULL, &t);
    assert(t.kind == OS_LIN_TARGET_NONE && t.is_sandbox_wrapper);

    os_lin_parse_exec_target("snap run --debug-log code.url-handler %U", "Code", &t);
    assert(t.kind == OS_LIN_TARGET_SNAP && strcmp(t.value, "code") == 0 && t.wm_class[0] == '\0');

    os_lin_parse_exec_target("env BAMF_DESKTOP_FILE_HINT=/x.desktop /snap/bin/firefox %u", NULL, &t);
    assert(t.kind == OS_LIN_TARGET_SNAP && strcmp(t.value, "firefox") == 0);

    os_lin_parse_exec_target("snap run --shell firefox", NULL, &t);
    assert(t.kind == OS_LIN_TARGET_NONE && t.is_sandbox_wrapper);

    const char *const bad_execs[] = {
        "sh -c \"echo hi\"", "bash /opt/x.sh", "zsh -c true", "dash /opt/x",
        "python3 /opt/x.py", "node app.js", "electron /opt/app", "electron32 /opt/app",
        "bwrap --ro-bind / / /bin/true", "gtk-launch foo", "flatpak", "snap",
        "nohup", "nice", "setsid", "systemd-run", "dbus-launch",
        "flatpak run --unknown org.mozilla.firefox", "snap run --shell firefox",
    };
    for (size_t i = 0; i < sizeof(bad_execs) / sizeof(bad_execs[0]); i++) {
        os_lin_parse_exec_target(bad_execs[i], NULL, &t);
        assert(t.kind == OS_LIN_TARGET_NONE);
        assert(switchblade_mac_app_lifecycle((const uint8_t *)bad_execs[i], strlen(bad_execs[i]),
                                             SWITCHBLADE_APP_OP_QUIT) == 0);
    }
}

static void write_bytes(const char *path, const void *data, size_t len) {
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    assert(fwrite(data, 1, len, f) == len);
    assert(fclose(f) == 0);
}

static void test_flatpak_and_snap_isolation(void) {
    char base[] = "/tmp/sb-sys-sbx-XXXXXX";
    assert(mkdtemp(base) != NULL);
    char proc_root[512], apps[512], p[1024];
    snprintf(proc_root, sizeof(proc_root), "%s/proc", base);
    snprintf(apps, sizeof(apps), "%s/apps", base);
    assert(mkdir(proc_root, 0700) == 0);
    assert(mkdir(apps, 0700) == 0);

    // 201: Flatpak via systemd cgroup.
    snprintf(p, sizeof(p), "%s/201", proc_root); assert(mkdir(p, 0700) == 0);
    snprintf(p, sizeof(p), "%s/201/exe", proc_root); assert(symlink("/usr/bin/bwrap", p) == 0);
    snprintf(p, sizeof(p), "%s/201/comm", proc_root); write_file(p, "bwrap\n");
    snprintf(p, sizeof(p), "%s/201/cgroup", proc_root);
    write_file(p, "0::/user.slice/user-1000.slice/user@1000.service/app.slice/app-flatpak-org.mozilla.firefox-12345.scope\n");

    // 202: Flatpak via root/.flatpak-info.
    snprintf(p, sizeof(p), "%s/202", proc_root); assert(mkdir(p, 0700) == 0);
    snprintf(p, sizeof(p), "%s/202/exe", proc_root); assert(symlink("/app/bin/gnome-text-editor", p) == 0);
    snprintf(p, sizeof(p), "%s/202/root", proc_root); assert(mkdir(p, 0700) == 0);
    snprintf(p, sizeof(p), "%s/202/root/.flatpak-info", proc_root);
    write_file(p, "[Application]\nname=org.gnome.TextEditor\nruntime=org.gnome.Platform\n");

    // 203: Flatpak via /proc/<pid>/cmdline.
    snprintf(p, sizeof(p), "%s/203", proc_root); assert(mkdir(p, 0700) == 0);
    snprintf(p, sizeof(p), "%s/203/exe", proc_root); assert(symlink("/usr/bin/flatpak", p) == 0);
    snprintf(p, sizeof(p), "%s/203/comm", proc_root); write_file(p, "flatpak\n");
    static const char fp_cmd[] = "/usr/bin/flatpak\0run\0--branch=stable\0io.github.FooApp\0";
    snprintf(p, sizeof(p), "%s/203/cmdline", proc_root); write_bytes(p, fp_cmd, sizeof(fp_cmd) - 1u);

    // 204: Snap via /snap/<pkg>/... exe path.
    snprintf(p, sizeof(p), "%s/204", proc_root); assert(mkdir(p, 0700) == 0);
    snprintf(p, sizeof(p), "%s/204/exe", proc_root); assert(symlink("/snap/firefox/4321/usr/lib/firefox/firefox", p) == 0);

    // 205: Snap via systemd cgroup.
    snprintf(p, sizeof(p), "%s/205", proc_root); assert(mkdir(p, 0700) == 0);
    snprintf(p, sizeof(p), "%s/205/comm", proc_root); write_file(p, "slack\n");
    snprintf(p, sizeof(p), "%s/205/cgroup", proc_root);
    write_file(p, "0::/user.slice/user-1000.slice/user@1000.service/app.slice/snap.slack.slack-uuid.scope\n");

    // 206: Snap via /proc/<pid>/cmdline.
    snprintf(p, sizeof(p), "%s/206", proc_root); assert(mkdir(p, 0700) == 0);
    snprintf(p, sizeof(p), "%s/206/exe", proc_root); assert(symlink("/usr/bin/snap", p) == 0);
    static const char sn_cmd[] = "/usr/bin/snap\0run\0vlc\0";
    snprintf(p, sizeof(p), "%s/206/cmdline", proc_root); write_bytes(p, sn_cmd, sizeof(sn_cmd) - 1u);

    // Verify exact per-app isolation: each target matches only its own process.
    OsLinProcName procs[16];
    size_t np = os_lin_collect_running_procs(proc_root, geteuid(), 9999, procs, 16);
    assert(np == 6u);

    OsLinAppTarget t_ff, t_kate, t_snap_ff, t_snap_gimp;
    os_lin_parse_exec_target("flatpak run org.mozilla.firefox", "firefox", &t_ff);
    os_lin_parse_exec_target("flatpak run org.kde.kate", "kate", &t_kate);
    os_lin_parse_exec_target("/snap/bin/firefox", "firefox", &t_snap_ff);
    os_lin_parse_exec_target("snap run gimp", "gimp", &t_snap_gimp);

    int ff_hits = 0, kate_hits = 0, sff_hits = 0, gimp_hits = 0;
    for (size_t i = 0; i < np; i++) {
        if (os_lin_proc_matches_app(&procs[i], &t_ff)) ff_hits++;
        if (os_lin_proc_matches_app(&procs[i], &t_kate)) kate_hits++;
        if (os_lin_proc_matches_app(&procs[i], &t_snap_ff)) sff_hits++;
        if (os_lin_proc_matches_app(&procs[i], &t_snap_gimp)) gimp_hits++;
    }
    assert(ff_hits == 1 && kate_hits == 0 && sff_hits == 1 && gimp_hits == 0);

    // Also verify os_lin_running_apps_from reports the 6 running sandboxed apps and not kate/gimp.
    snprintf(p, sizeof(p), "%s/org.mozilla.firefox.desktop", apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=FF\nExec=flatpak run org.mozilla.firefox %U\n");
    snprintf(p, sizeof(p), "%s/org.gnome.TextEditor.desktop", apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=TE\nExec=flatpak run org.gnome.TextEditor\n");
    snprintf(p, sizeof(p), "%s/io.github.FooApp.desktop", apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Foo\nExec=flatpak run io.github.FooApp\n");
    snprintf(p, sizeof(p), "%s/org.kde.kate.desktop", apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Kate\nExec=flatpak run org.kde.kate\n");
    snprintf(p, sizeof(p), "%s/firefox_firefox.desktop", apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=SnapFF\nExec=/snap/bin/firefox %u\n");
    snprintf(p, sizeof(p), "%s/slack_slack.desktop", apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Slack\nExec=snap run slack\n");
    snprintf(p, sizeof(p), "%s/vlc_vlc.desktop", apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=VLC\nExec=snap run vlc\n");
    snprintf(p, sizeof(p), "%s/gimp_gimp.desktop", apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=GIMP\nExec=snap run gimp\n");

    Gui2LinuxAppDir dir;
    snprintf(dir.dir, sizeof(dir.dir), "%s", apps); dir.prio = 1;
    uint8_t buf[8192] = { 0 };
    uint64_t n = os_lin_running_apps_from(proc_root, &dir, 1, geteuid(), 9999, buf, sizeof(buf));
    buf[n] = 0;
    const char *s = (const char *)buf;
    assert(strstr(s, "\torg.mozilla.firefox\n") != NULL);
    assert(strstr(s, "\torg.gnome.TextEditor\n") != NULL);
    assert(strstr(s, "\tio.github.FooApp\n") != NULL);
    assert(strstr(s, "\torg.kde.kate\n") == NULL);
    assert(strstr(s, "\tfirefox_firefox\n") != NULL);
    assert(strstr(s, "\tslack_slack\n") != NULL);
    assert(strstr(s, "\tvlc_vlc\n") != NULL);
    assert(strstr(s, "\tgimp_gimp\n") == NULL);

    rm_rf(base);
}

static void make_fake_proc(const char *proc_root, const char *pid, const char *exe_target, const char *comm) {
    char p[1024];
    snprintf(p, sizeof(p), "%s/%s", proc_root, pid);
    assert(mkdir(p, 0700) == 0);
    if (exe_target) {
        char ep[1024];
        snprintf(ep, sizeof(ep), "%s/exe", p);
        assert(symlink(exe_target, ep) == 0);
    }
    if (comm) {
        char cp[1024];
        snprintf(cp, sizeof(cp), "%s/comm", p);
        write_file(cp, comm);
    }
}

static void test_running_apps_detection(void) {
    char base[] = "/tmp/sb-sys-run-XXXXXX";
    assert(mkdtemp(base) != NULL);

    char proc_root[512], user_apps[512], sys_apps[512], p[1024];
    snprintf(proc_root, sizeof(proc_root), "%s/proc", base);
    snprintf(user_apps, sizeof(user_apps), "%s/user", base);
    snprintf(sys_apps, sizeof(sys_apps), "%s/sys", base);
    assert(mkdir(proc_root, 0700) == 0);
    assert(mkdir(user_apps, 0700) == 0);
    assert(mkdir(sys_apps, 0700) == 0);

    // PID 1 and self_pid (999) must be ignored.
    make_fake_proc(proc_root, "1", "/usr/bin/initapp", "initapp\n");
    make_fake_proc(proc_root, "999", "/usr/bin/selfapp", "selfapp\n");
    // Updated-while-running binary with " (deleted)" suffix.
    make_fake_proc(proc_root, "101", "/usr/bin/kitty (deleted)", "kitty\n");
    // Long binary matched via 15-byte truncated comm.
    make_fake_proc(proc_root, "102", NULL, "very-long-app-n\n");
    // Wrapper-launched app matched via StartupWMClass (case-insensitive).
    make_fake_proc(proc_root, "103", "/opt/foo/myeditor", "myeditor\n");
    // Generic shell running; must not match a bash-only .desktop entry.
    make_fake_proc(proc_root, "104", "/usr/bin/bash", "bash\n");
    // Switchblade itself must never be reported.
    make_fake_proc(proc_root, "105", "/usr/bin/switchblade", "switchblade\n");
    // Masked app in sys_apps overridden by Hidden=true in user_apps.
    make_fake_proc(proc_root, "106", "/usr/bin/maskedapp", "maskedapp\n");

    snprintf(p, sizeof(p), "%s/kitty.desktop", sys_apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Kitty\nExec=env FOO=1 /usr/bin/kitty\n");
    snprintf(p, sizeof(p), "%s/long.desktop", sys_apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Long\nExec=/usr/bin/very-long-app-name\n");
    snprintf(p, sizeof(p), "%s/editor.desktop", sys_apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Editor\nExec=/bin/sh -c run\nStartupWMClass=MyEditor\n");
    snprintf(p, sizeof(p), "%s/shelltool.desktop", sys_apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=ShellTool\nExec=/usr/bin/bash -c true\n");
    snprintf(p, sizeof(p), "%s/initapp.desktop", sys_apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Init\nExec=/usr/bin/initapp\n");
    snprintf(p, sizeof(p), "%s/selfapp.desktop", sys_apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Self\nExec=/usr/bin/selfapp\n");
    snprintf(p, sizeof(p), "%s/switchblade.desktop", sys_apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Switchblade\nExec=/usr/bin/switchblade\n");
    snprintf(p, sizeof(p), "%s/masked.desktop", sys_apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Masked\nExec=/usr/bin/maskedapp\n");
    snprintf(p, sizeof(p), "%s/masked.desktop", user_apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Masked\nExec=/usr/bin/maskedapp\nHidden=true\n");
    snprintf(p, sizeof(p), "%s/stopped.desktop", sys_apps);
    write_file(p, "[Desktop Entry]\nType=Application\nName=Stopped\nExec=/usr/bin/notrunning\n");

    Gui2LinuxAppDir dirs[2];
    snprintf(dirs[0].dir, sizeof(dirs[0].dir), "%s", user_apps); dirs[0].prio = 3;
    snprintf(dirs[1].dir, sizeof(dirs[1].dir), "%s", sys_apps);  dirs[1].prio = 1;

    uint8_t buf[8192] = { 0 };
    uint64_t n = os_lin_running_apps_from(proc_root, dirs, 2, geteuid(), 999, buf, sizeof(buf));
    assert(n > 0 && n < sizeof(buf));
    buf[n] = 0;
    const char *s = (const char *)buf;

    assert(strstr(s, "\tkitty\n") != NULL);
    assert(strstr(s, "\tlong\n") != NULL);
    assert(strstr(s, "\teditor\n") != NULL);
    assert(strstr(s, "\tshelltool\n") == NULL);
    assert(strstr(s, "\tinitapp\n") == NULL);
    assert(strstr(s, "\tselfapp\n") == NULL);
    assert(strstr(s, "\tswitchblade\n") == NULL);
    assert(strstr(s, "\tmasked\n") == NULL);
    assert(strstr(s, "\tstopped\n") == NULL);

    // Non-matching UID yields no running apps.
    assert(os_lin_running_apps_from(proc_root, dirs, 2, geteuid() + 1u, 999, buf, sizeof(buf)) == 0);

    rm_rf(base);
}

static void test_proc_net_tcp_and_live_port(void) {
    char base[] = "/tmp/sb-sys-tcp-XXXXXX";
    assert(mkdtemp(base) != NULL);

    char tcp4[512], tcp6[512], fd_dir[512], p[1024];
    snprintf(tcp4, sizeof(tcp4), "%s/tcp", base);
    snprintf(tcp6, sizeof(tcp6), "%s/tcp6", base);
    write_file(tcp4,
        "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n"
        "   0: 0100007F:1F90 00000000:0000 0A 00000000:00000000 00:00000000 00000000  1000        0 5001 1 0\n"
        "   1: 0100007F:0BB8 0100007F:9999 01 00000000:00000000 00:00000000 00000000  1000        0 5002 1 0\n"
        "   2: 00000000:0050 00000000:0000 0A 00000000:00000000 00:00000000 00000000     0        0 0 1 0\n"
        "   3: 0100007F:1000 00000000:0000 0a 00000000:00000000 00:00000000 00000000  1000        0 5003 1 0\n"
        "   4: 0100007F:0050 00000000:0000 0A 00000000:00000000 00:00000000 00000000  1000        0 5004 1 0\n");
    write_file(tcp6,
        "  sl  local_address                         remote_address                        st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n"
        "   0: 00000000000000000000000001000000:C0DE 00000000000000000000000000000000:0000 0A 00000000:00000000 00:00000000 00000000  1000        0 6001 1 0\n"
        "   1: 00000000000000000000000001000000:01BB 00000000000000000000000000000000:0000 06 00000000:00000000 00:00000000 00000000  1000        0 6002 1 0\n");

    OsLinListenSock socks[16];
    size_t n = os_lin_parse_proc_net_tcp(tcp4, socks, 0, 16);
    n = os_lin_parse_proc_net_tcp(tcp6, socks, n, 16);
    assert(n == 4u);
    os_lin_sort_listen_socks(socks, n);

    snprintf(p, sizeof(p), "%s/42", base);
    assert(mkdir(p, 0700) == 0);
    snprintf(fd_dir, sizeof(fd_dir), "%s/42/fd", base);
    assert(mkdir(fd_dir, 0700) == 0);
    snprintf(p, sizeof(p), "%s/3", fd_dir); assert(symlink("socket:[5001]", p) == 0); // 8080
    snprintf(p, sizeof(p), "%s/4", fd_dir); assert(symlink("socket:[5002]", p) == 0); // ESTABLISHED (ignored)
    snprintf(p, sizeof(p), "%s/5", fd_dir); assert(symlink("socket:[6001]", p) == 0); // 49374
    snprintf(p, sizeof(p), "%s/6", fd_dir); assert(symlink("pipe:[9999]", p) == 0);

    // Normal process picks lowest listening port (8080); opencode* prefers 49374.
    assert(os_lin_find_pid_listen_port(base, 42, "node", socks, n) == 8080u);
    assert(os_lin_find_pid_listen_port(base, 42, "opencode-cli", socks, n) == 49374u);

    // Adding port 80 and 4096: node picks 80, opencode picks 4096.
    snprintf(p, sizeof(p), "%s/7", fd_dir); assert(symlink("socket:[5004]", p) == 0); // 80
    snprintf(p, sizeof(p), "%s/8", fd_dir); assert(symlink("socket:[5003]", p) == 0); // 4096
    assert(os_lin_find_pid_listen_port(base, 42, "node", socks, n) == 80u);
    assert(os_lin_find_pid_listen_port(base, 42, "opencode", socks, n) == 4096u);

    // Live end-to-end check against /proc/net/tcp with an ephemeral loopback listener.
    int sfd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(sfd >= 0);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    assert(bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(listen(sfd, 1) == 0);
    socklen_t alen = sizeof(addr);
    assert(getsockname(sfd, (struct sockaddr *)&addr, &alen) == 0);
    uint16_t live_port = ntohs(addr.sin_port);
    assert(live_port > 0);

    size_t cap = 512u * 1024u;
    uint8_t *buf = (uint8_t *)malloc(cap);
    assert(buf != NULL);
    uint64_t wn = switchblade_mac_list_processes(0, buf, cap);
    assert(wn > 0 && wn < cap);
    buf[wn] = 0;

    char prefix[64];
    int plen = snprintf(prefix, sizeof(prefix), "%llu\t", (unsigned long long)getpid());
    bool found_self = false;
    for (char *line = (char *)buf; *line; ) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = 0;
        if (strncmp(line, prefix, (size_t)plen) == 0) {
            // pid \t cpu \t mem \t port \t comm \t exe
            char *t1 = strchr(line, '\t');
            char *t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
            char *t3 = t2 ? strchr(t2 + 1, '\t') : NULL;
            assert(t3 != NULL);
            uint64_t reported = gui2_parse_u64(t3 + 1, NULL);
            assert(reported == (uint64_t)live_port);
            found_self = true;
            break;
        }
        if (!nl) break;
        line = nl + 1;
    }
    assert(found_self);
    free(buf);
    close(sfd);
    rm_rf(base);
}

static bool watch_has_dir(const LinuxWatch *w, const char *dir) {
    for (int i = 0; i < w->app_dir_count; i++) {
        if (strcmp(w->app_dir[i], dir) == 0) return true;
    }
    return false;
}

static void test_app_dirs_and_watcher_parity(void) {
    const char *old_xh = getenv("XDG_DATA_HOME");
    const char *old_xd = getenv("XDG_DATA_DIRS");
    char *save_xh = old_xh ? strdup(old_xh) : NULL;
    char *save_xd = old_xd ? strdup(old_xd) : NULL;

    setenv("XDG_DATA_HOME", "/tmp/sb-xdg-home/", 1);
    setenv("XDG_DATA_DIRS", "/opt/custom/share/:relative/ignored:/usr/share:/opt/custom/share", 1);

    LinuxWatch *w = (LinuxWatch *)calloc(1, sizeof(LinuxWatch));
    assert(w != NULL);
    snprintf(w->home, sizeof(w->home), "%s", "/tmp/sb-fake-home");
    sb_watch_app_dirs_init(w);

    assert(watch_has_dir(w, "/tmp/sb-xdg-home/applications"));
    assert(watch_has_dir(w, "/tmp/sb-xdg-home/flatpak/exports/share/applications"));
    assert(!watch_has_dir(w, "/tmp/sb-fake-home/.local/share/applications"));
    assert(watch_has_dir(w, "/opt/custom/share/applications"));
    assert(!watch_has_dir(w, "relative/ignored/applications"));
    assert(watch_has_dir(w, "/var/lib/flatpak/exports/share/applications"));
    assert(watch_has_dir(w, "/usr/local/share/applications"));
    assert(watch_has_dir(w, "/usr/share/applications"));
    assert(watch_has_dir(w, "/var/lib/snapd/desktop/applications"));

    // No duplicates, and all watch descriptors initialized to -1.
    for (int i = 0; i < w->app_dir_count; i++) {
        for (int j = i + 1; j < w->app_dir_count; j++) {
            assert(strcmp(w->app_dir[i], w->app_dir[j]) != 0);
        }
    }
    for (int k = 0; k < WL_APP_DIRS; k++) {
        assert(w->app_wd[k] == -1 && w->app_anchor_wd[k] == -1);
    }

    // Relative XDG_DATA_HOME is ignored per XDG Base Directory spec.
    setenv("XDG_DATA_HOME", "relative/xdg", 1);
    unsetenv("XDG_DATA_DIRS");
    sb_watch_app_dirs_init(w);
    assert(watch_has_dir(w, "/tmp/sb-fake-home/.local/share/applications"));
    assert(watch_has_dir(w, "/tmp/sb-fake-home/.local/share/flatpak/exports/share/applications"));
    assert(watch_has_dir(w, "/var/lib/snapd/desktop/applications"));

    free(w);
    if (save_xh) { setenv("XDG_DATA_HOME", save_xh, 1); free(save_xh); } else unsetenv("XDG_DATA_HOME");
    if (save_xd) { setenv("XDG_DATA_DIRS", save_xd, 1); free(save_xd); } else unsetenv("XDG_DATA_DIRS");
}

int main(void) {
    test_shader_bevel_present();
    test_x11_panel_placement();
    test_exec_basename_and_guards();
    test_flatpak_and_snap_isolation();
    test_running_apps_detection();
    test_proc_net_tcp_and_live_port();
    test_app_dirs_and_watcher_parity();
    printf("sys_linux_test: ok\n");
    return 0;
}
