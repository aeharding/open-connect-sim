/*
 * cmu-wait-opera: listens on 127.0.0.1:2700 until Opera's GuiFramework.js
 * attempts its first MMUI WebSocket connection, then closes immediately and
 * touches /tmp/opera_ready_flag so Service Manager launches jciMMUI cleanly
 * with zero 30s health-check race or restarts.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

int main(int argc, char **argv) {
    int timeout_sec = (argc > 1) ? atoi(argv[1]) : 120;
    const char *flag_path = (argc > 2) ? argv[2] : "/tmp/opera_ready_flag";
    int post_delay_sec = (argc > 3) ? atoi(argv[3]) : 0;
    if (timeout_sec < 1) timeout_sec = 1;
    if (post_delay_sec < 0) post_delay_sec = 0;

    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s >= 0) {
        int one = 1;
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons(2700);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) == 0 && listen(s, 4) == 0) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(s, &rfds);
            struct timeval tv = { timeout_sec, 0 };
            int r = select(s + 1, &rfds, NULL, NULL, &tv);
            if (r > 0) {
                int c = accept(s, NULL, NULL);
                if (c >= 0) close(c);
                fprintf(stdout, "CMU_SIM_BOOT stage=opera_ws_probe_caught delay=%d\n", post_delay_sec);
                fflush(stdout);
                close(s);
                s = -1;
                if (post_delay_sec > 0) sleep((unsigned)post_delay_sec);
            } else {
                fprintf(stdout, "CMU_SIM_BOOT stage=opera_ws_probe_timeout\n");
                fflush(stdout);
            }
        }
        if (s >= 0) close(s);
    }

    int fd = open(flag_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) close(fd);
    return 0;
}
