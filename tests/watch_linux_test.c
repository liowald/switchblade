// cc -std=c17 -pthread tests/watch_linux_test.c libs/gui2/linux/watch_linux*.c -o .build/watch_linux_test
// Run .build/watch_linux_test on Linux. Real inotify, private temp files, no launcher or desktop needed.
#include "../libs/gui2/linux/watch_linux_internal.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); abort(); } } while (0)

bool gui2_linux_shell_is_headless(uint64_t host) { (void)host; return false; }
void gui2_linux_shell_post_menu(uint64_t host, int32_t a, int32_t b) {
    (void)host; (void)a; (void)b;
}
void gui2_linux_shell_evict_icons(uint64_t host, const uint8_t *path, uint32_t len, bool all) {
    (void)host; (void)path; (void)len; (void)all;
}
// Keep app events inside this fixture. sys_linux_test covers the real XDG directory resolver.
int gui2_linux_collect_app_dirs(const char *home, bool existing_only, Gui2LinuxAppDir *dirs, int max_dirs) {
    CHECK(home && strcmp(home, ".") == 0 && !existing_only && max_dirs >= 1);
    dirs[0] = (Gui2LinuxAppDir){.dir = "./.local/share/applications", .prio = 3};
    return 1;
}
uint64_t gui2_linux_scan_apps_buf(uint8_t *buf, uint64_t cap) {
    CHECK(cap >= 2);
    memcpy(buf, "A\n", 2);
    return 2;
}

static bool start(const char *roots, size_t len) {
    return switchblade_mac_watch_start(1, (const uint8_t *)".", 1, (const uint8_t *)roots, len, NULL, 0);
}

static void await_apps(void) {
    uint8_t buf[16];
    for (int i = 0; i < 500; i++) {
        if (switchblade_mac_watch_drain_apps(1, buf, sizeof(buf)) == 2) return;
        usleep(10000);
    }
    CHECK(!"expected app rescan");
}

static void start_ready(const char *roots, size_t len) {
    CHECK(start(roots, len));
    // The thread handles rescan requests only after its initial walk is done.
    CHECK(switchblade_mac_apps_request_rescan(1, 0));
    await_apps();
}

static void await_files(const char *first, const char *second) {
    char buf[4096] = {0};
    size_t n = 0;
    for (int i = 0; i < 500; i++) {
        n += switchblade_mac_watch_drain_files(1, (uint8_t *)buf + n, sizeof(buf) - n - 1);
        CHECK(!strstr(buf, "Docs-old/") && !strstr(buf, ".hidden/") && !strstr(buf, "nested/out"));
        if (strstr(buf, first) && (!second || strstr(buf, second))) return;
        usleep(10000);
    }
    fprintf(stderr, "expected %s%sreceived %s\n", first, second ? second : "", buf);
    abort();
}

static void create(const char *path) {
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    CHECK(fd >= 0 && close(fd) == 0);
}

int main(void) {
    char tmp[] = "/tmp/sb-watch-XXXXXX";
    CHECK(mkdtemp(tmp) && chdir(tmp) == 0);
    const char *dirs[] = {"Docs", "Docs/sub", "Docs/.hidden", "Pictures", "Pictures/nested", "Docs-old",
                          ".local", ".local/share", ".local/share/applications"};
    size_t count = sizeof(dirs) / sizeof(dirs[0]);
    for (size_t i = 0; i < count; i++) CHECK(mkdir(dirs[i], 0700) == 0);

    char long_root[WL_PATH_CAP];
    memset(long_root, 'a', sizeof(long_root));
    CHECK(!start(long_root, sizeof(long_root)));
    CHECK(!start(NULL, 5));
    CHECK(!start("\0Docs", 5));
    CHECK(!start("Docs\0", 5));
    CHECK(!start("Docs\0\0Pics", 10));
    CHECK(!start("Docs\tSub", 8));
    CHECK(!start("Docs\0Docs/", 10));
    CHECK(!start("Docs\0Docs/sub", 13));
    CHECK(!start("Docs/sub\0Docs", 13));
    const char too_many[] = "a\0b\0c\0d\0e\0f\0g\0h\0i\0j\0k\0l\0m\0n\0o\0p\0q";
    CHECK(!start(too_many, sizeof(too_many) - 1));

    const char roots[] = "Docs/\0Pictures";
    start_ready(roots, sizeof(roots) - 1);
    create("Docs-old/out");
    create("Docs/.hidden/out");
    create("Docs/sub/a");
    create("Pictures/b");
    create(".local/share/applications/test.desktop");
    await_files("U\tDocs/sub/a\n", "U\tPictures/b\n");
    await_apps();
    CHECK(rename("Docs/sub/a", "Pictures/a") == 0);
    await_files("D\tDocs/sub/a\n", "U\tPictures/a\n");
    CHECK(unlink("Pictures/a") == 0);
    await_files("D\tPictures/a\n", NULL);
    CHECK(rename("Pictures", "Moved") == 0);
    await_files("F\t\n", NULL);
    create("Moved/nested/out");
    create("Docs/c");
    await_files("U\tDocs/c\n", NULL);
    CHECK(switchblade_mac_watch_stop(1));

    CHECK(rename("Moved", "Pictures") == 0);
    start_ready(roots, sizeof(roots) - 1);
    CHECK(rename("Pictures", "Docs/Here") == 0);
    await_files("F\t\n", NULL);
    create("Docs/Here/nested/inside");
    await_files("U\tDocs/Here/nested/inside\n", NULL);
    CHECK(switchblade_mac_watch_stop(1));

    CHECK(rename("Docs/Here", "Pictures") == 0);
    CHECK(unlink("Pictures/nested/inside") == 0);
    start_ready("Pictures", 8);
    CHECK(unlink("Pictures/b") == 0);
    await_files("D\tPictures/b\n", NULL);
    CHECK(switchblade_mac_watch_stop(1));
    start_ready(NULL, 0);
    CHECK(unlink("Docs/c") == 0);
    await_files("D\t./Docs/c\n", NULL);
    CHECK(switchblade_mac_watch_stop(1));

    CHECK(unlink("Docs-old/out") == 0);
    CHECK(unlink("Pictures/nested/out") == 0);
    CHECK(unlink("Docs/.hidden/out") == 0);
    CHECK(unlink(".local/share/applications/test.desktop") == 0);
    while (count) CHECK(rmdir(dirs[--count]) == 0);
    CHECK(chdir("/") == 0 && rmdir(tmp) == 0);
    puts("Linux watch tests passed.");
    return 0;
}
