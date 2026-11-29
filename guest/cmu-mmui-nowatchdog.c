/*
 * cmu-mmui-nowatchdog: tiny LD_PRELOAD shim for jciMMUI under QEMU TCG emulation.
 *
 * Under ARM TCG software emulation, Mesa Softpipe CSS transitions can briefly
 * exceed jciMMUI's hardcoded 30-second UIA_SYSTEM_healthCheckTimer_cb timeout,
 * which calls exit(1) to trigger a CMU reboot. When loaded into svcjcimmui,
 * this shim suppresses exit(1) and returns cleanly to the caller epilogue.
 * All other processes pass exit() straight through to glibc.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

static int is_mmui_process(void) {
    static int cached = -1;
    if (cached != -1) {
        return cached;
    }
    cached = 0;
    int fd = open("/proc/self/cmdline", O_RDONLY);
    if (fd < 0) {
        return 0;
    }
    char buf[512];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) {
        return 0;
    }
    for (ssize_t i = 0; i < n; i++) {
        if (buf[i] == '\0') buf[i] = ' ';
    }
    buf[n] = '\0';
    if (strstr(buf, "svcjcimmui") != NULL || strstr(buf, "/mmui.so") != NULL) {
        cached = 1;
    }
    return cached;
}

/* Intentionally NOT marked noreturn so returning to UIA_SYSTEM_healthCheckTimer_cb
 * cleanly executes its epilogue (add sp, sp, #16; pop {r4, lr}; bx lr). */
void exit(int status) {
    if (status == 1 && is_mmui_process()) {
        const char msg[] = "CMU_SIM_MMUI suppressed healthCheck exit(1) under TCG\n";
        ssize_t ignored = write(2, msg, sizeof(msg) - 1);
        (void)ignored;
        return;
    }
    void (*real_exit)(int) = (void (*)(int))dlsym(RTLD_NEXT, "exit");
    if (real_exit) {
        real_exit(status);
    }
    _exit(status);
}
