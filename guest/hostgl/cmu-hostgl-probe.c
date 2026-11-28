/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Probes /dev/mem @ 0x022A0000 for an active cmu-host-gl-v1 device.
 * Exits 0 if HostGL is active (REG_MAGIC == "CMUG" && (REG_CAPS & 1)), 1 otherwise.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

#include "cmu_hostgl_proto.h"

int main(void)
{
    const char *sock = getenv("CMU_HOSTGL_SOCK");
    if (!sock || !sock[0]) sock = "/tmp/cmu-hostgl.sock";
    if (access(sock, F_OK) == 0) {
        return 0;
    }
    int fd = open("/dev/mem", O_RDONLY | O_SYNC | O_CLOEXEC);
    if (fd < 0) return 1;
    void *m = mmap(NULL, CMU_HGL_MMIO_SIZE, PROT_READ, MAP_SHARED, fd, CMU_HGL_PHYS_ADDR);
    close(fd);
    if (m == MAP_FAILED) return 1;
    const volatile uint32_t *r = (const volatile uint32_t *)m;
    int ok = (r[CMU_HGL_REG_MAGIC] == CMU_HGL_MAGIC) &&
             ((r[CMU_HGL_REG_CAPS] & CMU_HGL_CAP_PRESENT) != 0);
    munmap(m, CMU_HGL_MMIO_SIZE);
    return ok ? 0 : 1;
}
