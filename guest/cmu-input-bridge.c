/*
 * cmu-input-bridge: lightweight guest uinput bridge over serial (ttymxc2)
 * Receives line commands from the host simulator (tap, down, move, up, key, ping)
 * and injects Linux evdev touchscreen + keyboard/commander-knob events.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

static void emit(int fd, __u16 type, __u16 code, __s32 val) {
    struct input_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = type;
    ev.code = code;
    ev.value = val;
    if (write(fd, &ev, sizeof(ev)) < 0) {
        /* ignore transient errors */
    }
}

static int find_event_node(const char *dev_name, char *out_path, size_t out_len) {
    for (int attempt = 0; attempt < 30; attempt++) {
        for (int i = 0; i < 32; i++) {
            char sys_path[128];
            snprintf(sys_path, sizeof(sys_path), "/sys/class/input/event%d/device/name", i);
            FILE *f = fopen(sys_path, "r");
            if (!f) continue;
            char buf[128];
            if (fgets(buf, sizeof(buf), f)) {
                size_t len = strlen(buf);
                while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) buf[--len] = '\0';
                if (strcmp(buf, dev_name) == 0) {
                    fclose(f);
                    snprintf(out_path, out_len, "/dev/input/event%d", i);
                    return 0;
                }
            }
            fclose(f);
        }
        usleep(50000);
    }
    return -1;
}

static int create_touch_uinput(void) {
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (fd < 0) return -1;

    ioctl(fd, UI_SET_EVBIT, EV_KEY);
    ioctl(fd, UI_SET_KEYBIT, BTN_TOUCH);
    ioctl(fd, UI_SET_EVBIT, EV_ABS);
    ioctl(fd, UI_SET_ABSBIT, ABS_X);
    ioctl(fd, UI_SET_ABSBIT, ABS_Y);

    struct uinput_user_dev udev;
    memset(&udev, 0, sizeof(udev));
    snprintf(udev.name, UINPUT_MAX_NAME_SIZE, "cmu-sim-touch");
    udev.id.bustype = BUS_VIRTUAL;
    udev.id.vendor = 0x1234;
    udev.id.product = 0x0001;
    udev.id.version = 1;
    udev.absmin[ABS_X] = 0;
    udev.absmax[ABS_X] = 799;
    udev.absmin[ABS_Y] = 0;
    udev.absmax[ABS_Y] = 479;

    if (write(fd, &udev, sizeof(udev)) < 0 || ioctl(fd, UI_DEV_CREATE) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int create_kbd_uinput(void) {
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (fd < 0) return -1;

    ioctl(fd, UI_SET_EVBIT, EV_KEY);
    for (int k = 1; k < 248; k++) {
        ioctl(fd, UI_SET_KEYBIT, k);
    }

    struct uinput_user_dev udev;
    memset(&udev, 0, sizeof(udev));
    snprintf(udev.name, UINPUT_MAX_NAME_SIZE, "cmu-sim-kbd");
    udev.id.bustype = BUS_VIRTUAL;
    udev.id.vendor = 0x1234;
    udev.id.product = 0x0002;
    udev.id.version = 1;

    if (write(fd, &udev, sizeof(udev)) < 0 || ioctl(fd, UI_DEV_CREATE) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int parse_key(const char *s) {
    if (strcmp(s, "enter") == 0 || strcmp(s, "select") == 0) return KEY_ENTER;
    if (strcmp(s, "up") == 0) return KEY_UP;
    if (strcmp(s, "down") == 0) return KEY_DOWN;
    if (strcmp(s, "left") == 0) return KEY_LEFT;
    if (strcmp(s, "right") == 0) return KEY_RIGHT;
    if (strcmp(s, "back") == 0 || strcmp(s, "backspace") == 0) return KEY_BACKSPACE;
    if (strcmp(s, "cw") == 0 || strcmp(s, "m") == 0) return KEY_M;
    if (strcmp(s, "ccw") == 0 || strcmp(s, "n") == 0) return KEY_N;
    if (strcmp(s, "esc") == 0) return KEY_ESC;
    if (strcmp(s, "home") == 0) return KEY_HOME;
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (end && *end == '\0' && v > 0 && v < 248) return (int)v;
    return -1;
}

static void touch_down(int fd, int x, int y) {
    if (x < 0) x = 0;
    if (x > 799) x = 799;
    if (y < 0) y = 0;
    if (y > 479) y = 479;
    emit(fd, EV_ABS, ABS_X, x);
    emit(fd, EV_ABS, ABS_Y, y);
    emit(fd, EV_KEY, BTN_TOUCH, 1);
    emit(fd, EV_SYN, SYN_REPORT, 0);
}

static void touch_move(int fd, int x, int y) {
    if (x < 0) x = 0;
    if (x > 799) x = 799;
    if (y < 0) y = 0;
    if (y > 479) y = 479;
    emit(fd, EV_ABS, ABS_X, x);
    emit(fd, EV_ABS, ABS_Y, y);
    emit(fd, EV_SYN, SYN_REPORT, 0);
}

static void touch_up(int fd) {
    emit(fd, EV_KEY, BTN_TOUCH, 0);
    emit(fd, EV_SYN, SYN_REPORT, 0);
}

static int open_serial(const char *path) {
    int fd = open(path, O_RDWR | O_NOCTTY);
    if (fd < 0) return -1;
    struct termios tio;
    if (tcgetattr(fd, &tio) == 0) {
        cfmakeraw(&tio);
        cfsetispeed(&tio, B115200);
        cfsetospeed(&tio, B115200);
        tio.c_cflag |= (CLOCAL | CREAD);
        tio.c_cflag &= ~CRTSCTS;
        tio.c_cc[VMIN] = 1;
        tio.c_cc[VTIME] = 0;
        tcsetattr(fd, TCSANOW, &tio);
    }
    return fd;
}

static void reply(int fd, const char *msg) {
    size_t len = strlen(msg);
    if (write(fd, msg, len) < 0) {
        /* ignore */
    }
}

int main(int argc, char **argv) {
    const char *dev = (argc > 1) ? argv[1] : "/dev/ttymxc2";
    int touch_fd = create_touch_uinput();
    int kbd_fd = create_kbd_uinput();
    if (touch_fd < 0 || kbd_fd < 0) {
        fprintf(stderr, "cmu-input-bridge: failed to create uinput devices: %s\n", strerror(errno));
        return 1;
    }

    char ev_touch[64] = "", ev_kbd[64] = "";
    if (find_event_node("cmu-sim-touch", ev_touch, sizeof(ev_touch)) == 0) {
        unlink("/dev/input/sim-touch0");
        if (symlink(ev_touch, "/dev/input/sim-touch0") < 0) {
            fprintf(stderr, "cmu-input-bridge: symlink sim-touch0 failed: %s\n", strerror(errno));
        }
        chmod(ev_touch, 0666);
    } else {
        fprintf(stderr, "cmu-input-bridge: failed to locate cmu-sim-touch event node\n");
        return 1;
    }
    if (find_event_node("cmu-sim-kbd", ev_kbd, sizeof(ev_kbd)) == 0) {
        unlink("/dev/input/sim-kbd0");
        if (symlink(ev_kbd, "/dev/input/sim-kbd0") < 0) {
            fprintf(stderr, "cmu-input-bridge: symlink sim-kbd0 failed: %s\n", strerror(errno));
        }
        chmod(ev_kbd, 0666);
    } else {
        fprintf(stderr, "cmu-input-bridge: failed to locate cmu-sim-kbd event node\n");
        return 1;
    }

    int sfd = open_serial(dev);
    if (sfd < 0) {
        fprintf(stderr, "cmu-input-bridge: cannot open %s: %s\n", dev, strerror(errno));
        return 1;
    }

    /* Signal ready ONLY after serial port is open and listening! */
    FILE *rf = fopen("/tmp/cmu-input-ready", "w");
    if (rf) {
        fprintf(rf, "touch=%s kbd=%s dev=%s\n", ev_touch, ev_kbd, dev);
        fclose(rf);
    }

    char line[256];
    size_t pos = 0;
    int overflow = 0;
    for (;;) {
        char ch;
        ssize_t r = read(sfd, &ch, 1);
        if (r <= 0) {
            usleep(10000);
            continue;
        }
        if (ch == '\r') continue;
        if (ch != '\n') {
            if (pos + 1 < sizeof(line)) {
                line[pos++] = ch;
            } else {
                overflow = 1;
            }
            continue;
        }
        line[pos] = '\0';
        pos = 0;
        if (overflow) {
            overflow = 0;
            reply(sfd, "ERR line_too_long\n");
            continue;
        }
        if (line[0] == '\0') continue;

        int x = 0, y = 0;
        char arg[64];
        char out[128];
        if (strcmp(line, "ping") == 0) {
            reply(sfd, "PONG\n");
        } else if (sscanf(line, "tap %d %d", &x, &y) == 2) {
            if (x < 0) x = 0; else if (x > 799) x = 799;
            if (y < 0) y = 0; else if (y > 479) y = 479;
            touch_down(touch_fd, x, y);
            usleep(60000);
            touch_up(touch_fd);
            snprintf(out, sizeof(out), "OK tap %d %d\n", x, y);
            reply(sfd, out);
        } else if (sscanf(line, "down %d %d", &x, &y) == 2) {
            if (x < 0) x = 0; else if (x > 799) x = 799;
            if (y < 0) y = 0; else if (y > 479) y = 479;
            touch_down(touch_fd, x, y);
            snprintf(out, sizeof(out), "OK down %d %d\n", x, y);
            reply(sfd, out);
        } else if (sscanf(line, "move %d %d", &x, &y) == 2) {
            if (x < 0) x = 0; else if (x > 799) x = 799;
            if (y < 0) y = 0; else if (y > 479) y = 479;
            touch_move(touch_fd, x, y);
            snprintf(out, sizeof(out), "OK move %d %d\n", x, y);
            reply(sfd, out);
        } else if (strcmp(line, "up") == 0) {
            touch_up(touch_fd);
            reply(sfd, "OK up\n");
        } else if (sscanf(line, "key %63s", arg) == 1) {
            int code = parse_key(arg);
            if (code > 0) {
                emit(kbd_fd, EV_KEY, (__u16)code, 1);
                emit(kbd_fd, EV_SYN, SYN_REPORT, 0);
                usleep(50000);
                emit(kbd_fd, EV_KEY, (__u16)code, 0);
                emit(kbd_fd, EV_SYN, SYN_REPORT, 0);
                snprintf(out, sizeof(out), "OK key %s %d\n", arg, code);
                reply(sfd, out);
            } else {
                snprintf(out, sizeof(out), "ERR unknown_key %s\n", arg);
                reply(sfd, out);
            }
        } else {
            reply(sfd, "ERR unknown_cmd\n");
        }
    }
    return 0;
}
