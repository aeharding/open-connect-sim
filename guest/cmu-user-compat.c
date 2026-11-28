/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * cmu-user-compat: lightweight LD_PRELOAD compatibility shim for running
 * unmodified Mazda Connect ARMv7 userspace (winston/wayland-viv-compositor,
 * dbus-daemon, sm, jciMMUI, Opera) directly on a host Linux kernel via
 * unprivileged bwrap + qemu-arm user-mode — with zero kernel emulation,
 * zero /dev/fb0, zero /dev/galcore, and zero /dev/uinput.
 *
 * Strictly targets ARMv7 EABI / glibc 2.11+ ABI.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <linux/rtc.h>
#ifndef ABS_MT_SLOT
#define ABS_MT_SLOT 0x2f
#endif
#ifndef ABS_MT_POSITION_X
#define ABS_MT_POSITION_X 0x35
#endif
#ifndef ABS_MT_POSITION_Y
#define ABS_MT_POSITION_Y 0x36
#endif
#ifndef ABS_MT_TRACKING_ID
#define ABS_MT_TRACKING_ID 0x39
#endif
#include <poll.h>
#include <semaphore.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define CMU_FB_W 800u
#define CMU_FB_H 480u
#define CMU_FB_BPP 32u
#define CMU_FB_STRIDE (CMU_FB_W * 4u)
#define CMU_FB_BYTES (CMU_FB_STRIDE * CMU_FB_H)

static int (*real_open)(const char *, int, ...) = NULL;
static int (*real_open64)(const char *, int, ...) = NULL;
static int (*real_ioctl)(int, unsigned long, ...) = NULL;
static int (*real_close)(int) = NULL;
static ssize_t (*real_read)(int, void *, size_t) = NULL;
static ssize_t (*real_write)(int, const void *, size_t) = NULL;
static int (*real_poll)(struct pollfd *, nfds_t, int) = NULL;
static int (*real_sem_timedwait)(sem_t *, const struct timespec *) = NULL;
static int g_uinput_seq = 0;
static int (*real_setuid)(uid_t) = NULL;
static int (*real_setgid)(gid_t) = NULL;
static int (*real_seteuid)(uid_t) = NULL;
static int (*real_setegid)(gid_t) = NULL;
static int (*real_setresuid)(uid_t, uid_t, uid_t) = NULL;
static int (*real_setresgid)(gid_t, gid_t, gid_t) = NULL;
static int (*real_setgroups)(size_t, const gid_t *) = NULL;
static int (*real_initgroups)(const char *, gid_t) = NULL;

enum { FD_NONE = 0, FD_FB0 = 1, FD_TOUCH = 2, FD_KBD = 3, FD_UINPUT = 4, FD_GPIO_VAL = 5, FD_RTC = 6 };
#define MAX_TRACKED_FD 1024
static unsigned char g_fd_kind[MAX_TRACKED_FD];
static unsigned char g_gpio_unread[MAX_TRACKED_FD];
static int g_no_setuid = 0;

__attribute__((constructor))
static void compat_init(void)
{
    real_open = dlsym(RTLD_NEXT, "open");
    real_open64 = dlsym(RTLD_NEXT, "open64");
    real_ioctl = dlsym(RTLD_NEXT, "ioctl");
    real_close = dlsym(RTLD_NEXT, "close");
    real_read = dlsym(RTLD_NEXT, "read");
    real_write = dlsym(RTLD_NEXT, "write");
    real_poll = dlsym(RTLD_NEXT, "poll");
    real_sem_timedwait = dlsym(RTLD_NEXT, "sem_timedwait");
    real_setuid = dlsym(RTLD_NEXT, "setuid");
    real_setgid = dlsym(RTLD_NEXT, "setgid");
    real_seteuid = dlsym(RTLD_NEXT, "seteuid");
    real_setegid = dlsym(RTLD_NEXT, "setegid");
    real_setresuid = dlsym(RTLD_NEXT, "setresuid");
    real_setresgid = dlsym(RTLD_NEXT, "setresgid");
    real_setgroups = dlsym(RTLD_NEXT, "setgroups");
    real_initgroups = dlsym(RTLD_NEXT, "initgroups");
    g_no_setuid = (getenv("CMU_USER_NO_SETUID") != NULL);
}

static void track_fd(int fd, unsigned char kind)
{
    if (fd >= 0 && fd < MAX_TRACKED_FD) {
        g_fd_kind[fd] = kind;
    }
}

static int open_fake_fb0(void)
{
    const char *path = "/tmp/cmu-fb0.raw";
    int fd = real_open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0666);
    if (fd >= 0) {
        if (ftruncate(fd, (off_t)CMU_FB_BYTES) != 0) {
            /* ignore */
        }
        track_fd(fd, FD_FB0);
    }
    return fd;
}

static int connect_input_sock(const char *sock_path, unsigned char kind, int flags)
{
    int fd = socket(AF_UNIX, SOCK_STREAM | ((flags & O_NONBLOCK) ? SOCK_NONBLOCK : 0) | O_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    strncpy(sa.sun_path, sock_path, sizeof(sa.sun_path) - 1);
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0 && errno != EINPROGRESS) {
        real_close(fd);
        errno = ENOENT;
        return -1;
    }
    track_fd(fd, kind);
    return fd;
}

static int maybe_open_virtual(const char *pathname, int flags)
{
    if (!pathname) return -2;
    if (strcmp(pathname, "/dev/fb0") == 0) {
        return open_fake_fb0();
    }
    if (strcmp(pathname, "/dev/input/sim-touch0") == 0) {
        return connect_input_sock("/tmp/cmu-in-touch.sock", FD_TOUCH, flags);
    }
    if (strcmp(pathname, "/dev/input/sim-kbd0") == 0) {
        return connect_input_sock("/tmp/cmu-in-kbd.sock", FD_KBD, flags);
    }
    if (strcmp(pathname, "/dev/uinput") == 0) {
        int fd = real_open("/dev/null", O_RDWR | O_CLOEXEC);
        if (fd >= 0) track_fd(fd, FD_UINPUT);
        return fd;
    }
    if (strcmp(pathname, "/dev/lvds_cdrv") == 0) {
        int sv[2];
        if (socketpair(AF_UNIX, SOCK_STREAM | ((flags & O_NONBLOCK) ? SOCK_NONBLOCK : 0) | O_CLOEXEC, 0, sv) == 0) {
            track_fd(sv[0], FD_UINPUT); /* monitor thread blocks cleanly instead of EOF spin */
            return sv[0];
        }
    }
    if (strncmp(pathname, "/dev/ttymxc", 11) == 0 || strcmp(pathname, "/dev/cmu_io") == 0 ||
        strncmp(pathname, "/dev/spidev", 11) == 0) {
        int fd = real_open("/dev/null", O_RDWR | O_CLOEXEC);
        if (fd >= 0) track_fd(fd, FD_UINPUT);
        return fd;
    }
    if (strcmp(pathname, "/dev/com.jci.cpp.common.Log") == 0) {
        return real_open("/dev/null", O_RDWR);
    }
    if (strcmp(pathname, "/dev/rtc0") == 0 || strcmp(pathname, "/dev/rtc") == 0) {
        int fd = real_open("/dev/null", O_RDWR | O_CLOEXEC);
        if (fd >= 0) track_fd(fd, FD_RTC);
        return fd;
    }
    if (strcmp(pathname, "/dev/mem") == 0 && getenv("CMU_USER_FAKE_MEM") != NULL) {
        return open_fake_fb0();
    }
    if (strncmp(pathname, "/sys/class/gpio/", 16) == 0) {
        size_t len = strlen(pathname);
        if (len > 6 && strcmp(pathname + len - 6, "/value") == 0 && (flags & O_ACCMODE) == O_RDONLY) {
            int fd = real_open(pathname, flags, 0);
            if (fd >= 0 && fd < MAX_TRACKED_FD) {
                g_fd_kind[fd] = FD_GPIO_VAL;
                g_gpio_unread[fd] = 1;
            }
            return fd;
        }
    }
    return -2;
}

int open(const char *pathname, int flags, ...)
{
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, unsigned int);
        va_end(ap);
    }
    if (!real_open) compat_init();
    int vfd = maybe_open_virtual(pathname, flags);
    if (vfd != -2) return vfd;
    return real_open(pathname, flags, mode);
}

int open64(const char *pathname, int flags, ...)
{
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, unsigned int);
        va_end(ap);
    }
    if (!real_open64) compat_init();
    int vfd = maybe_open_virtual(pathname, flags);
    if (vfd != -2) return vfd;
    return real_open64(pathname, flags, mode);
}

int close(int fd)
{
    if (!real_close) compat_init();
    if (fd >= 0 && fd < MAX_TRACKED_FD) {
        g_fd_kind[fd] = FD_NONE;
        g_gpio_unread[fd] = 0;
    }
    return real_close(fd);
}

ssize_t read(int fd, void *buf, size_t count)
{
    if (!real_read) compat_init();
    if (fd >= 0 && fd < MAX_TRACKED_FD && g_fd_kind[fd] == FD_GPIO_VAL) {
        g_gpio_unread[fd] = 0;
    }
    return real_read(fd, buf, count);
}

int poll(struct pollfd *fds, nfds_t nfds, int timeout)
{
    if (!real_poll) compat_init();
    if (fds && nfds > 0) {
        int has_gpio = 0;
        int ready = 0;
        for (nfds_t i = 0; i < nfds; i++) {
            int fd = fds[i].fd;
            if (fd >= 0 && fd < MAX_TRACKED_FD && g_fd_kind[fd] == FD_GPIO_VAL) {
                has_gpio = 1;
                fds[i].revents = 0;
                if (g_gpio_unread[fd]) {
                    g_gpio_unread[fd] = 0;
                    fds[i].revents = (short)((fds[i].events & (POLLPRI | POLLERR | POLLIN)) ? (fds[i].events & (POLLPRI | POLLERR)) | POLLPRI : POLLPRI);
                    ready++;
                }
            }
        }
        if (ready > 0) {
            return ready;
        }
        if (has_gpio && nfds == 1) {
            /* Emulate idle sysfs GPIO edge wait without returning immediately on tmpfs regular file. */
            if (timeout == 0) return 0;
            if (timeout > 0) {
                usleep((useconds_t)timeout * 1000u);
                return 0;
            }
            for (;;) {
                pause();
                if (errno == EINTR) return -1;
            }
        }
    }
    return real_poll(fds, nfds, timeout);
}

int sem_timedwait(sem_t *sem, const struct timespec *abs_timeout)
{
    if (!real_sem_timedwait) compat_init();
    if (!real_sem_timedwait) {
        errno = ENOSYS;
        return -1;
    }
    /*
     * Some OEM services (e.g. jciBLMTIME) build abs_timeout from CLOCK_MONOTONIC
     * (which matches epoch-0 CLOCK_REALTIME on an embedded cold boot) and pass it
     * to sem_timedwait() (which glibc evaluates against CLOCK_REALTIME). On a host
     * Linux kernel with real wall-clock time, translate monotonic deadlines into
     * CLOCK_REALTIME so they don't immediately return ETIMEDOUT.
     */
    if (abs_timeout->tv_sec < 1000000000L) {
        struct timespec mono, rt, adj;
        if (clock_gettime(CLOCK_MONOTONIC, &mono) == 0 &&
            clock_gettime(CLOCK_REALTIME, &rt) == 0) {
            long long dsec = (long long)abs_timeout->tv_sec - (long long)mono.tv_sec;
            long long dnsec = (long long)abs_timeout->tv_nsec - (long long)mono.tv_nsec;
            if (dnsec < 0) { dsec -= 1; dnsec += 1000000000LL; }
            if (dsec < 0) { dsec = 0; dnsec = 0; }
            adj.tv_sec = rt.tv_sec + (time_t)dsec;
            adj.tv_nsec = rt.tv_nsec + (long)dnsec;
            if (adj.tv_nsec >= 1000000000L) {
                adj.tv_sec += 1;
                adj.tv_nsec -= 1000000000L;
            }
            return real_sem_timedwait(sem, &adj);
        }
    }
    return real_sem_timedwait(sem, abs_timeout);
}

ssize_t write(int fd, const void *buf, size_t count)
{
    if (!real_write) compat_init();
    if (fd >= 0 && fd < MAX_TRACKED_FD && g_fd_kind[fd] == FD_UINPUT && count >= 80 && buf) {
        /* struct uinput_user_dev starts with char name[80]; publish sysfs node so devices service finds it */
        char nm[81];
        memcpy(nm, buf, 80);
        nm[80] = '\0';
        if (nm[0] >= 32 && nm[0] < 127) {
            int idx = __sync_fetch_and_add(&g_uinput_seq, 1);
            char dir[128], evdir[160], npath[160];
            snprintf(dir, sizeof(dir), "/sys/devices/virtual/input/input%d", idx);
            snprintf(evdir, sizeof(evdir), "%s/event%d", dir, idx);
            snprintf(npath, sizeof(npath), "%s/name", dir);
            mkdir("/sys/devices/virtual/input", 0755);
            mkdir(dir, 0755);
            mkdir(evdir, 0755);
            int nfd = real_open(npath, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
            if (nfd >= 0) {
                char line[96];
                int n = snprintf(line, sizeof(line), "%s\n", nm);
                if (n > 0) (void)real_write(nfd, line, (size_t)n);
                real_close(nfd);
            }
        }
        return (ssize_t)count;
    }
    return real_write(fd, buf, count);
}

static void set_bit(uint8_t *bits, size_t len, unsigned bit)
{
    if ((bit / 8u) < len) {
        bits[bit / 8u] |= (uint8_t)(1u << (bit & 7u));
    }
}

int ioctl(int fd, unsigned long req, ...)
{
    va_list ap;
    va_start(ap, req);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    if (!real_ioctl) compat_init();

    unsigned char kind = (fd >= 0 && fd < MAX_TRACKED_FD) ? g_fd_kind[fd] : FD_NONE;
    if (kind == FD_UINPUT) {
        return 0;
    }
    if (kind == FD_RTC) {
        if (req == RTC_RD_TIME && arg) {
            struct rtc_time *rt = (struct rtc_time *)arg;
            time_t now = time(NULL);
            struct tm g;
            gmtime_r(&now, &g);
            memset(rt, 0, sizeof(*rt));
            rt->tm_sec = g.tm_sec;
            rt->tm_min = g.tm_min;
            rt->tm_hour = g.tm_hour;
            rt->tm_mday = g.tm_mday;
            rt->tm_mon = g.tm_mon;
            rt->tm_year = g.tm_year;
            rt->tm_wday = g.tm_wday;
            rt->tm_yday = g.tm_yday;
            return 0;
        }
        return 0;
    }
    if (kind == FD_FB0) {
        if (req == FBIOGET_VSCREENINFO && arg) {
            struct fb_var_screeninfo *v = (struct fb_var_screeninfo *)arg;
            memset(v, 0, sizeof(*v));
            v->xres = v->xres_virtual = CMU_FB_W;
            v->yres = CMU_FB_H;
            v->yres_virtual = CMU_FB_H;
            v->bits_per_pixel = CMU_FB_BPP;
            v->red.offset = 16; v->red.length = 8;
            v->green.offset = 8; v->green.length = 8;
            v->blue.offset = 0; v->blue.length = 8;
            v->transp.offset = 24; v->transp.length = 8;
            return 0;
        }
        if (req == FBIOGET_FSCREENINFO && arg) {
            struct fb_fix_screeninfo *f = (struct fb_fix_screeninfo *)arg;
            memset(f, 0, sizeof(*f));
            strcpy(f->id, "cmu-user-fb");
            f->smem_len = CMU_FB_BYTES;
            f->type = FB_TYPE_PACKED_PIXELS;
            f->visual = FB_VISUAL_TRUECOLOR;
            f->line_length = CMU_FB_STRIDE;
            return 0;
        }
        return 0;
    }
    if (kind == FD_TOUCH || kind == FD_KBD) {
        unsigned dir_type = _IOC_TYPE(req);
        unsigned nr = _IOC_NR(req);
        unsigned sz = _IOC_SIZE(req);
        if (dir_type == 'E') {
            if (req == EVIOCGVERSION && arg) {
                *(int *)arg = EV_VERSION;
                return 0;
            }
            if (req == EVIOCGID && arg) {
                struct input_id *id = (struct input_id *)arg;
                memset(id, 0, sizeof(*id));
                id->bustype = BUS_VIRTUAL;
                id->vendor = 0x1234;
                id->product = (kind == FD_TOUCH) ? 0x0001 : 0x0002;
                id->version = 1;
                return 0;
            }
            if (nr == 0x06 && arg && sz > 0) { /* EVIOCGNAME */
                const char *nm = (kind == FD_TOUCH) ? "cmu-sim-touch" : "cmu-sim-kbd";
                strncpy((char *)arg, nm, sz - 1);
                ((char *)arg)[sz - 1] = '\0';
                return (int)strlen((char *)arg) + 1;
            }
            if (nr >= 0x20 && nr < 0x40 && arg && sz > 0) { /* EVIOCGBIT(ev, len) */
                unsigned ev = nr - 0x20u;
                memset(arg, 0, sz);
                uint8_t *b = (uint8_t *)arg;
                if (ev == 0) {
                    set_bit(b, sz, EV_SYN);
                    set_bit(b, sz, EV_KEY);
                    if (kind == FD_TOUCH) set_bit(b, sz, EV_ABS);
                } else if (ev == EV_KEY) {
                    if (kind == FD_TOUCH) {
                        set_bit(b, sz, BTN_TOUCH);
                    } else {
                        for (unsigned k = 1; k < 248; k++) set_bit(b, sz, k);
                    }
                } else if (ev == EV_ABS && kind == FD_TOUCH) {
                    set_bit(b, sz, ABS_X);
                    set_bit(b, sz, ABS_Y);
                    set_bit(b, sz, ABS_MT_SLOT);
                    set_bit(b, sz, ABS_MT_POSITION_X);
                    set_bit(b, sz, ABS_MT_POSITION_Y);
                    set_bit(b, sz, ABS_MT_TRACKING_ID);
                }
                return (int)sz;
            }
            if (nr >= 0x40 && nr < 0x80 && arg) { /* EVIOCGABS(abs) */
                unsigned abs_code = nr - 0x40u;
                struct input_absinfo *ai = (struct input_absinfo *)arg;
                memset(ai, 0, sizeof(*ai));
                if (abs_code == ABS_X || abs_code == ABS_MT_POSITION_X) {
                    ai->maximum = (int32_t)(CMU_FB_W - 1u);
                } else if (abs_code == ABS_Y || abs_code == ABS_MT_POSITION_Y) {
                    ai->maximum = (int32_t)(CMU_FB_H - 1u);
                } else if (abs_code == ABS_MT_TRACKING_ID) {
                    ai->maximum = 65535;
                } else if (abs_code == ABS_MT_SLOT) {
                    ai->maximum = 4;
                }
                return 0;
            }
            return 0;
        }
    }
    return real_ioctl(fd, req, arg);
}

/* Single-UID userns privilege no-ops (enabled only when CMU_USER_NO_SETUID=1) */
int setuid(uid_t u) { return g_no_setuid ? 0 : real_setuid(u); }
int setgid(gid_t g) { return g_no_setuid ? 0 : real_setgid(g); }
int seteuid(uid_t u) { return g_no_setuid ? 0 : real_seteuid(u); }
int setegid(gid_t g) { return g_no_setuid ? 0 : real_setegid(g); }
int setresuid(uid_t r, uid_t e, uid_t s) { return g_no_setuid ? 0 : real_setresuid(r, e, s); }
int setresgid(gid_t r, gid_t e, gid_t s) { return g_no_setuid ? 0 : real_setresgid(r, e, s); }
int setgroups(size_t n, const gid_t *l) { return g_no_setuid ? 0 : real_setgroups(n, l); }
int initgroups(const char *u, gid_t g) { return g_no_setuid ? 0 : real_initgroups(u, g); }

/*
 * Lightweight headless Vivante libGAL stubs for wayland-viv-compositor's
 * libwlxs-viv-output.so when Opera renders directly via HostGL over Unix socket.
 */
typedef struct {
    int ref;
    unsigned w, h, stride;
    int fmt;
    int color_type;
    void *mem;
    int owned;
} FakeGalSurf;

int gcoOS_InitLocalDisplayInfo(void *display, void **info) { (void)display; if (info) *info = (void *)0x1; return 0; }
int gcoHAL_Get2DEngine(void *hal, void **engine) { (void)hal; if (engine) *engine = (void *)0x2; return 0; }
int gcoHAL_Commit(void *hal, int stall) { (void)hal; (void)stall; return 0; }
int gco2D_Flush(void *eng) { (void)eng; return 0; }
int gco2D_SetClipping(void *eng, void *r) { (void)eng; (void)r; return 0; }
int gco2D_SetTarget(void *eng, uint32_t a, uint32_t s, int rot, uint32_t w) { (void)eng;(void)a;(void)s;(void)rot;(void)w; return 0; }
int gco2D_SetColorSource(void *eng, uint32_t a, uint32_t s, int f, int r, uint32_t w, int rel, int tr, uint32_t tc) { (void)eng;(void)a;(void)s;(void)f;(void)r;(void)w;(void)rel;(void)tr;(void)tc; return 0; }
int gco2D_SetSource(void *eng, void *r) { (void)eng; (void)r; return 0; }
int gco2D_DisableAlphaBlend(void *eng) { (void)eng; return 0; }
int gco2D_EnableAlphaBlendAdvanced(void *eng, int a, int b, int c, int d, int e, int f) { (void)eng;(void)a;(void)b;(void)c;(void)d;(void)e;(void)f; return 0; }
int gco2D_SetSourceGlobalColorAdvanced(void *eng, uint32_t c) { (void)eng; (void)c; return 0; }
int gco2D_SetPixelMultiplyModeAdvanced(void *eng, int a, int b, int c, int d) { (void)eng;(void)a;(void)b;(void)c;(void)d; return 0; }
int gco2D_Blit(void *eng, uint32_t n, void *r, uint8_t fg, uint8_t bg, int fmt) { (void)eng;(void)n;(void)r;(void)fg;(void)bg;(void)fmt; return 0; }
int gco2D_FilterBlit(void *eng, uint32_t sa, uint32_t ss, uint32_t s1, uint32_t s2, uint32_t s3, uint32_t s4, int sf, int sr, uint32_t sw, void *sr_r, uint32_t da, uint32_t ds, int df, int dr, uint32_t dw, void *dr_r, void *cl) { (void)eng;(void)sa;(void)ss;(void)s1;(void)s2;(void)s3;(void)s4;(void)sf;(void)sr;(void)sw;(void)sr_r;(void)da;(void)ds;(void)df;(void)dr;(void)dw;(void)dr_r;(void)cl; return 0; }

int gcoSURF_Construct(void *hal, unsigned w, unsigned h, unsigned d, int type, int fmt, int pool, void **out)
{
    (void)hal; (void)d; (void)type; (void)pool;
    FakeGalSurf *s = calloc(1, sizeof(*s));
    if (!s) return -1;
    s->ref = 1;
    s->w = w ? w : 1;
    s->h = h ? h : 1;
    s->stride = s->w * 4u;
    s->fmt = fmt;
    s->mem = calloc(1, (size_t)s->stride * s->h);
    s->owned = 1;
    if (out) *out = s;
    return 0;
}

int gcoSURF_ConstructWrapper(void *hal, void **out)
{
    (void)hal;
    FakeGalSurf *s = calloc(1, sizeof(*s));
    if (!s) return -1;
    s->ref = 1;
    s->w = CMU_FB_W;
    s->h = CMU_FB_H;
    s->stride = CMU_FB_STRIDE;
    if (out) *out = s;
    return 0;
}

int gcoSURF_SetBuffer(void *surf, int type, int fmt, unsigned stride, void *logical, uint32_t phys)
{
    (void)type; (void)phys;
    FakeGalSurf *s = (FakeGalSurf *)surf;
    if (!s) return 0;
    s->fmt = fmt;
    if (stride) s->stride = stride;
    if (logical) { s->mem = logical; s->owned = 0; }
    return 0;
}

int gcoSURF_SetWindow(void *surf, unsigned x, unsigned y, unsigned w, unsigned h)
{
    (void)x; (void)y;
    FakeGalSurf *s = (FakeGalSurf *)surf;
    if (s) { s->w = w; s->h = h; if (!s->stride) s->stride = w * 4u; }
    return 0;
}

int gcoSURF_ReferenceSurface(void *surf)
{
    FakeGalSurf *s = (FakeGalSurf *)surf;
    if (s) s->ref++;
    return 0;
}

int gcoSURF_Destroy(void *surf)
{
    FakeGalSurf *s = (FakeGalSurf *)surf;
    if (!s) return 0;
    if (--s->ref <= 0) {
        if (s->owned) free(s->mem);
        free(s);
    }
    return 0;
}

int gcoSURF_GetSize(void *surf, unsigned *w, unsigned *h, unsigned *d)
{
    FakeGalSurf *s = (FakeGalSurf *)surf;
    if (w) *w = s ? s->w : CMU_FB_W;
    if (h) *h = s ? s->h : CMU_FB_H;
    if (d) *d = 1;
    return 0;
}

int gcoSURF_GetAlignedSize(void *surf, unsigned *w, unsigned *h, int *stride)
{
    FakeGalSurf *s = (FakeGalSurf *)surf;
    if (w) *w = s ? s->w : CMU_FB_W;
    if (h) *h = s ? s->h : CMU_FB_H;
    if (stride) *stride = s ? (int)s->stride : (int)CMU_FB_STRIDE;
    return 0;
}

int gcoSURF_GetFormat(void *surf, int *type, int *fmt)
{
    FakeGalSurf *s = (FakeGalSurf *)surf;
    if (type) *type = 0;
    if (fmt) *fmt = s ? s->fmt : 212;
    return 0;
}

int gcoSURF_QueryFormat(int fmt, void **info)
{
    /* Minimal Vivante gcsSURF_FORMAT_INFO (X8R8G8B8: 32bpp, opaque alpha for surface picking) */
    static uint8_t fake_fmt_info[64];
    static int inited = 0;
    if (!inited) {
        uint32_t cls = 0x1194u;
        memset(fake_fmt_info, 0, sizeof(fake_fmt_info));
        memcpy(fake_fmt_info + 4, &cls, 4);
        fake_fmt_info[8] = 32;
        fake_fmt_info[17] = 24;
        fake_fmt_info[18] = 0x88; /* gcvCOMPONENT_DONTCARE | 8 -> opaque 0xFF000000 */
        inited = 1;
    }
    (void)fmt;
    if (info) *info = fake_fmt_info;
    return 0;
}
int gcoSURF_GetColorType(void *surf, int *ct) { FakeGalSurf *s = (FakeGalSurf *)surf; if (ct) *ct = s ? s->color_type : 0; return 0; }
int gcoSURF_SetColorType(void *surf, int ct) { FakeGalSurf *s = (FakeGalSurf *)surf; if (s) s->color_type = ct; return 0; }
int gcoSURF_MapUserSurface(void *surf, unsigned align, void *mem, uint32_t phys) { (void)align;(void)phys; FakeGalSurf *s = (FakeGalSurf *)surf; if (s && mem) { s->mem = mem; s->owned = 0; } return 0; }
int gcoSURF_CopyPixels(void *src, void *dst, unsigned sx, unsigned sy, unsigned dx, unsigned dy, unsigned w, unsigned h) { (void)src;(void)dst;(void)sx;(void)sy;(void)dx;(void)dy;(void)w;(void)h; return 0; }

int gcoSURF_Lock(void *surf, uint32_t *phys, void **logical)
{
    FakeGalSurf *s = (FakeGalSurf *)surf;
    if (phys) *phys = 0x10000000u;
    if (logical) {
        if (s && !s->mem) {
            s->mem = calloc(1, (size_t)(s->stride ? s->stride : CMU_FB_STRIDE) * (s->h ? s->h : CMU_FB_H));
            s->owned = 1;
        }
        logical[0] = s ? s->mem : NULL;
    }
    return 0;
}

int gcoSURF_Unlock(void *surf, void *logical) { (void)surf; (void)logical; return 0; }
