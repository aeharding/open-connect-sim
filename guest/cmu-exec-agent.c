/*
 * cmu-exec-agent: lightweight guest command & hot-push agent over serial (ttymxc3).
 *
 * Protocol (newline-delimited UTF-8, single-client request/response):
 *   ping                         -> PONG\n
 *   exec <base64-shell-cmd>      -> OK <exit_code> <base64-stdout-stderr>\n
 *   write_start <path> <mode>    -> OK\n | ERR <reason>\n
 *   write_chunk <base64-bytes>   -> OK\n | ERR <reason>\n
 *   write_end                    -> OK <total_bytes>\n | ERR <reason>\n
 *   read <path>                  -> OK <base64-bytes>\n | ERR <reason>\n
 *
 * Strictly targeting CMU armel glibc 2.11 ABI.
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

static const char B64_ENC[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static int b64_val(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

/* Strict base64 decode: returns 0 on success (writing *out_len), -1 on malformed input. */
static int b64_decode(const char *in, uint8_t *out, size_t max_out, size_t *out_len) {
    size_t o = 0;
    uint32_t acc = 0;
    int bits = 0;
    int saw_pad = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p; p++) {
        if (*p == '\r' || *p == '\n') continue;
        if (*p == '=') {
            saw_pad = 1;
            continue;
        }
        if (saw_pad) return -1;
        int v = b64_val(*p);
        if (v < 0) return -1;
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o >= max_out) return -1;
            out[o++] = (uint8_t)((acc >> bits) & 0xFFu);
        }
    }
    *out_len = o;
    return 0;
}

static char *b64_encode(const uint8_t *in, size_t len) {
    size_t out_len = ((len + 2) / 3) * 4;
    char *out = (char *)malloc(out_len + 1);
    if (!out) return NULL;
    size_t i = 0, o = 0;
    while (i < len) {
        uint32_t a = in[i++];
        uint32_t b = (i < len) ? in[i++] : 0;
        uint32_t c = (i < len) ? in[i++] : 0;
        uint32_t triple = (a << 16) | (b << 8) | c;
        out[o++] = B64_ENC[(triple >> 18) & 0x3Fu];
        out[o++] = B64_ENC[(triple >> 12) & 0x3Fu];
        out[o++] = B64_ENC[(triple >> 6) & 0x3Fu];
        out[o++] = B64_ENC[triple & 0x3Fu];
    }
    size_t mod = len % 3;
    if (mod == 1) {
        out[out_len - 1] = '=';
        out[out_len - 2] = '=';
    } else if (mod == 2) {
        out[out_len - 1] = '=';
    }
    out[out_len] = '\0';
    return out;
}

static int write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN) {
                usleep(1000);
                continue;
            }
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int reply_str(int fd, const char *s) {
    return write_all(fd, s, strlen(s));
}

static int mkdir_p(const char *path) {
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    return 0;
}

static int open_serial(const char *path) {
    int fd = open(path, O_RDWR | O_NOCTTY | O_CLOEXEC);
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

static void wait_child(pid_t pid, int *status) {
    while (waitpid(pid, status, 0) < 0 && errno == EINTR) {}
}

static void handle_exec(int sfd, int active_write_fd, const char *b64_cmd) {
    size_t max_cmd = strlen(b64_cmd) + 4;
    char *cmd = (char *)malloc(max_cmd);
    if (!cmd) {
        reply_str(sfd, "ERR oom\n");
        return;
    }
    size_t clen = 0;
    if (b64_decode(b64_cmd, (uint8_t *)cmd, max_cmd - 1, &clen) < 0) {
        free(cmd);
        reply_str(sfd, "ERR bad_b64\n");
        return;
    }
    cmd[clen] = '\0';

    int pipefd[2];
    if (pipe(pipefd) < 0) {
        free(cmd);
        reply_str(sfd, "ERR pipe\n");
        return;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        free(cmd);
        reply_str(sfd, "ERR fork\n");
        return;
    }
    if (pid == 0) {
        signal(SIGPIPE, SIG_DFL);
        if (sfd >= 0) close(sfd);
        if (active_write_fd >= 0) close(active_write_fd);
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[1]);
        int nullfd = open("/dev/null", O_RDONLY);
        if (nullfd >= 0) {
            dup2(nullfd, STDIN_FILENO);
            close(nullfd);
        }
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    close(pipefd[1]);
    free(cmd);

    size_t cap = 4096, len = 0;
    const size_t max_out = 512 * 1024;
    uint8_t *buf = (uint8_t *)malloc(cap);
    if (!buf) {
        close(pipefd[0]);
        int dummy = 0;
        wait_child(pid, &dummy);
        reply_str(sfd, "ERR oom\n");
        return;
    }
    for (;;) {
        if (len + 2048 > cap && cap < max_out) {
            size_t ncap = cap * 2;
            if (ncap > max_out) ncap = max_out;
            uint8_t *nb = (uint8_t *)realloc(buf, ncap);
            if (!nb) break;
            buf = nb;
            cap = ncap;
        }
        size_t avail = (len < cap) ? (cap - len) : 0;
        if (avail == 0) {
            uint8_t drain[1024];
            ssize_t dn = read(pipefd[0], drain, sizeof(drain));
            if (dn < 0 && errno == EINTR) continue;
            if (dn <= 0) break;
            continue;
        }
        ssize_t n = read(pipefd[0], buf + len, avail);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        len += (size_t)n;
    }
    close(pipefd[0]);

    int status = 0;
    wait_child(pid, &status);
    int rc = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);

    char *enc = b64_encode(buf, len);
    free(buf);
    if (!enc) {
        reply_str(sfd, "ERR oom\n");
        return;
    }
    char hdr[64];
    snprintf(hdr, sizeof(hdr), "OK %d ", rc);
    reply_str(sfd, hdr);
    reply_str(sfd, enc);
    reply_str(sfd, "\n");
    free(enc);
}

static void handle_read(int sfd, const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        char msg[128];
        snprintf(msg, sizeof(msg), "ERR open_%d\n", errno);
        reply_str(sfd, msg);
        return;
    }
    const size_t max_read = 2 * 1024 * 1024;
    size_t cap = 4096, got = 0;
    uint8_t *buf = (uint8_t *)malloc(cap);
    if (!buf) {
        close(fd);
        reply_str(sfd, "ERR oom\n");
        return;
    }
    int too_large = 0;
    for (;;) {
        if (got == cap) {
            if (cap >= max_read) {
                uint8_t extra;
                ssize_t r = read(fd, &extra, 1);
                if (r > 0) too_large = 1;
                break;
            }
            size_t ncap = cap * 2;
            if (ncap > max_read) ncap = max_read;
            uint8_t *nb = (uint8_t *)realloc(buf, ncap);
            if (!nb) {
                free(buf);
                close(fd);
                reply_str(sfd, "ERR oom\n");
                return;
            }
            buf = nb;
            cap = ncap;
        }
        ssize_t n = read(fd, buf + got, cap - got);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        got += (size_t)n;
    }
    close(fd);
    if (too_large) {
        free(buf);
        reply_str(sfd, "ERR too_large\n");
        return;
    }
    char *enc = b64_encode(buf, got);
    free(buf);
    if (!enc) {
        reply_str(sfd, "ERR oom\n");
        return;
    }
    reply_str(sfd, "OK ");
    reply_str(sfd, enc);
    reply_str(sfd, "\n");
    free(enc);
}

static void abort_active_write(int *write_fd, char *write_tmp) {
    if (*write_fd >= 0) {
        close(*write_fd);
        *write_fd = -1;
    }
    if (write_tmp[0] != '\0') {
        unlink(write_tmp);
        write_tmp[0] = '\0';
    }
}

static void serve_stream(int sfd, int is_socket, char *line, uint8_t *dec_buf, size_t line_cap) {
    int write_fd = -1;
    size_t write_total = 0;
    char write_tmp[1024] = "";
    char write_dst[1024] = "";
    unsigned int write_mode = 0644;

    char rbuf[512];
    size_t pos = 0;
    int overflow = 0;

    for (;;) {
        ssize_t r = read(sfd, rbuf, sizeof(rbuf));
        if (r < 0) {
            if (errno == EINTR) continue;
            if (is_socket) break;
            usleep(10000);
            continue;
        }
        if (r == 0) {
            if (is_socket) break;
            usleep(10000);
            continue;
        }
        for (ssize_t bi = 0; bi < r; bi++) {
            char ch = rbuf[bi];
            if (ch == '\r') continue;
            if (ch != '\n') {
                if (pos + 1 < line_cap) {
                    line[pos++] = ch;
                } else {
                    overflow = 1;
                }
                continue;
            }
            if (overflow) {
                pos = 0;
                overflow = 0;
                reply_str(sfd, "ERR line_too_long\n");
                continue;
            }
            line[pos] = '\0';
            pos = 0;
            if (line[0] == '\0') continue;

            if (strcmp(line, "ping") == 0) {
                reply_str(sfd, "PONG\n");
            } else if (strncmp(line, "exec ", 5) == 0) {
                handle_exec(sfd, write_fd, line + 5);
            } else if (strncmp(line, "read ", 5) == 0) {
                handle_read(sfd, line + 5);
            } else if (strncmp(line, "write_start ", 12) == 0) {
                abort_active_write(&write_fd, write_tmp);
                char path[900];
                unsigned int mode = 0644;
                int n = sscanf(line + 12, "%899s %o", path, &mode);
                if (n < 1) {
                    reply_str(sfd, "ERR bad_args\n");
                    continue;
                }
                mkdir_p(path);
                snprintf(write_dst, sizeof(write_dst), "%s", path);
                snprintf(write_tmp, sizeof(write_tmp), "%s.cmu_tmp", path);
                write_mode = mode;
                write_total = 0;
                write_fd = open(write_tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
                if (write_fd < 0) {
                    write_tmp[0] = '\0';
                    char msg[128];
                    snprintf(msg, sizeof(msg), "ERR open_%d\n", errno);
                    reply_str(sfd, msg);
                } else {
                    reply_str(sfd, "OK\n");
                }
            } else if (strncmp(line, "write_chunk ", 12) == 0) {
                if (write_fd < 0) {
                    reply_str(sfd, "ERR no_active_write\n");
                    continue;
                }
                size_t n = 0;
                if (b64_decode(line + 12, dec_buf, line_cap, &n) < 0) {
                    abort_active_write(&write_fd, write_tmp);
                    reply_str(sfd, "ERR bad_b64\n");
                    continue;
                }
                if (n > 0 && write_all(write_fd, dec_buf, n) < 0) {
                    abort_active_write(&write_fd, write_tmp);
                    reply_str(sfd, "ERR write_fail\n");
                    continue;
                }
                write_total += n;
                reply_str(sfd, "OK\n");
            } else if (strcmp(line, "write_end") == 0) {
                if (write_fd < 0) {
                    reply_str(sfd, "ERR no_active_write\n");
                    continue;
                }
                close(write_fd);
                write_fd = -1;
                chmod(write_tmp, (mode_t)write_mode);
                if (rename(write_tmp, write_dst) < 0) {
                    int err = errno;
                    unlink(write_tmp);
                    write_tmp[0] = '\0';
                    char msg[128];
                    snprintf(msg, sizeof(msg), "ERR rename_%d\n", err);
                    reply_str(sfd, msg);
                } else {
                    write_tmp[0] = '\0';
                    char msg[64];
                    snprintf(msg, sizeof(msg), "OK %zu\n", write_total);
                    reply_str(sfd, msg);
                }
            } else {
                reply_str(sfd, "ERR unknown_cmd\n");
            }
        }
    }
    abort_active_write(&write_fd, write_tmp);
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    const char *dev = (argc > 1) ? argv[1] : "/dev/ttymxc3";
    const size_t line_cap = 65536;
    char *line = (char *)malloc(line_cap);
    uint8_t *dec_buf = (uint8_t *)malloc(line_cap);
    if (!line || !dec_buf) return 1;

    if (strncmp(dev, "unix:", 5) == 0) {
        const char *spath = dev + 5;
        unlink(spath);
        int lfd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (lfd < 0) {
            fprintf(stderr, "cmu-exec-agent: socket(%s): %s\n", spath, strerror(errno));
            return 1;
        }
        struct sockaddr_un sa;
        memset(&sa, 0, sizeof(sa));
        sa.sun_family = AF_UNIX;
        snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", spath);
        if (bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) < 0 || listen(lfd, 8) < 0) {
            fprintf(stderr, "cmu-exec-agent: bind/listen(%s): %s\n", spath, strerror(errno));
            close(lfd);
            return 1;
        }
        chmod(spath, 0666);
        FILE *rf = fopen("/tmp/cmu-exec-ready", "w");
        if (rf) {
            fprintf(rf, "dev=%s pid=%d\n", dev, (int)getpid());
            fclose(rf);
        }
        for (;;) {
            int cfd = accept(lfd, NULL, NULL);
            if (cfd < 0) {
                if (errno == EINTR) continue;
                usleep(10000);
                continue;
            }
            serve_stream(cfd, 1, line, dec_buf, line_cap);
            close(cfd);
        }
    }

    int sfd = open_serial(dev);
    if (sfd < 0) {
        fprintf(stderr, "cmu-exec-agent: cannot open %s: %s\n", dev, strerror(errno));
        return 1;
    }

    FILE *rf = fopen("/tmp/cmu-exec-ready", "w");
    if (rf) {
        fprintf(rf, "dev=%s pid=%d\n", dev, (int)getpid());
        fclose(rf);
    }

    serve_stream(sfd, 0, line, dec_buf, line_cap);
    return 0;
}
