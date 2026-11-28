/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Original closed public read-only NAND probe profile, not a physical part. */
#ifndef CMU_STORAGE_PROFILE_H
#define CMU_STORAGE_PROFILE_H

#include <stdbool.h>
#include <stdint.h>
#include "nand.h"

typedef struct CmuStorageProfile {
    const char *machine, *role, *id;
    const char *raw_node, *file_node;
    uint32_t cpus;
    uint64_t ram_bytes;
    uint64_t elf_bytes, profile_bytes, parameter_bytes, raw_bytes;
    const char *elf_sha256, *profile_sha256, *parameter_sha256, *raw_sha256;
} CmuStorageProfile;

/* These are measured/verified input facts, not user-supplied assertions.
 * The QEMU session verifies actual files/node bytes and MachineState before
 * calling this pure exact-tuple comparison. Extra boot/input fields are denied. */
typedef struct CmuStorageAdmission {
    const char *machine, *role, *profile_id;
    uint32_t cpus;
    uint64_t ram_bytes;
    uint32_t extra_boot_fields;
    uint64_t elf_bytes, profile_bytes, parameter_bytes, raw_bytes;
    const char *elf_sha256, *profile_sha256, *parameter_sha256, *raw_sha256;
} CmuStorageAdmission;

const CmuStorageProfile *cmu_storage_public_profile(void);
bool cmu_storage_admit_public(const CmuStorageAdmission *);
bool cmu_storage_make_config(NandConfig *);

#endif
