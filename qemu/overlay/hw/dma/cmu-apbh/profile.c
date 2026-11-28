/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Original deterministic synthetic profile. No files, QEMU, writes or OEM data. */
#include "profile.h"
#include <string.h>

static const CmuStorageProfile profile = {
    .machine = "cmu150-storage-test",
    .role = "nand-raw",
    .id = "original-public-nand-ro-probe-v1",
    .raw_node = "cmu-nand-raw-ro",
    .file_node = "cmu-nand-file-ro",
    .cpus = 1,
    .ram_bytes = UINT64_C(134217728),
    .elf_bytes = 67988,
    .profile_bytes = 760,
    .parameter_bytes = NAND_PARAMETER_BYTES,
    .raw_bytes = 135168,
    .elf_sha256 = "249abac3d77f6d16e2021619867df3197ce13a5f306d1643d3c46f8db8911108",
    .profile_sha256 = "6093874a5450e8ab2bcd8f15798f7296daee1d81613b7ce01d124c67fb611b9c",
    .parameter_sha256 = "516721476ca8e8e73f122724446301ab5ef6f19b258020bdee9f17a6caf07841",
    .raw_sha256 = "49a871401dfd0c0897d7beb7956fde1c59eb86c446f627e1dda9c6e58be67118",
};

const CmuStorageProfile *cmu_storage_public_profile(void)
{
    return &profile;
}

static bool same(const char *actual, const char *expected)
{
    return actual && !strcmp(actual, expected);
}

bool cmu_storage_admit_public(const CmuStorageAdmission *a)
{
    return a && same(a->machine, profile.machine) &&
        same(a->role, profile.role) && same(a->profile_id, profile.id) &&
        a->cpus == profile.cpus && a->ram_bytes == profile.ram_bytes &&
        a->extra_boot_fields == 0 &&
        a->elf_bytes == profile.elf_bytes &&
        a->profile_bytes == profile.profile_bytes &&
        a->parameter_bytes == profile.parameter_bytes &&
        a->raw_bytes == profile.raw_bytes &&
        same(a->elf_sha256, profile.elf_sha256) &&
        same(a->profile_sha256, profile.profile_sha256) &&
        same(a->parameter_sha256, profile.parameter_sha256) &&
        same(a->raw_sha256, profile.raw_sha256);
}

static void le16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

static void le32(uint8_t *p, uint32_t value)
{
    le16(p, (uint16_t)value);
    le16(p + 2, (uint16_t)(value >> 16));
}

bool cmu_storage_make_config(NandConfig *out)
{
    NandConfig c = {0};
    uint8_t *p = c.parameters;

    if (!out) {
        return false;
    }
    c.data_bytes = 2048;
    c.oob_bytes = 64;
    c.pages_per_block = 64;
    c.blocks = 1;
    c.column_cycles = 2;
    c.row_cycles = 3;
    c.programs_per_page = 2;
    c.id[0] = 0x00;
    c.id[1] = 0x01;
    c.id_bytes = 2;
    memcpy(p, "ONFI", 4);
    le16(p + 4, 0x10);
    le16(p + 6, 4);
    memset(p + 32, ' ', 12);
    memcpy(p + 32, "SYNTHETIC", 9);
    memset(p + 44, ' ', 20);
    memcpy(p + 44, "PUBLIC RAW RO PROBE", 19);
    le32(p + 80, 2048);
    le16(p + 84, 64);
    le32(p + 92, 64);
    le32(p + 96, 1);
    p[100] = 1;
    p[101] = 0x23;
    p[102] = 1;
    p[110] = 2;
    p[112] = 8;
    le16(p + 129, 1);
    le16(p + 254, nand_onfi_crc(p, 254));
    memcpy(p + 256, p, 256);
    memcpy(p + 512, p, 256);
    *out = c;
    return true;
}
