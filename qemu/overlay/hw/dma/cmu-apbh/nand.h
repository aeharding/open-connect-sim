/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Original functional x8 NAND protocol core; see nand.md. */
#ifndef CMU_NAND_H
#define CMU_NAND_H
#include <stdint.h>
#define NAND_MAX_PAGE 9216u
#define NAND_PARAMETER_BYTES 768u

enum NandResult { NAND_OK, NAND_WAIT, NAND_IO_ERROR, NAND_CAPABILITY };
enum NandCapability {
    NAND_CAP_NONE, NAND_CAP_SEQUENCE, NAND_CAP_COMMAND, NAND_CAP_ADDRESS,
    NAND_CAP_BACKEND, NAND_CAP_IO_PROTOCOL, NAND_CAP_TOKEN, NAND_CAP_PROGRAM_POLICY
};
enum NandIoKind { NAND_READ, NAND_PROGRAM_AND, NAND_ERASE };
enum NandIoResult {
    NAND_IO_PENDING, NAND_IO_DONE, NAND_IO_FAILED, NAND_IO_UNSUPPORTED,
    NAND_IO_CANCELED, NAND_IO_PROGRAM_LIMIT
};
typedef struct NandConfig {
    uint32_t data_bytes, oob_bytes, pages_per_block, blocks;
    uint32_t column_cycles, row_cycles, programs_per_page;
    uint8_t id[8];
    uint32_t id_bytes;
    /* Three independent immutable parameter copies, provided by the profile.
     * No physical identity/geometry or default ONFI image is invented here. */
    uint8_t parameters[NAND_PARAMETER_BYTES];
} NandConfig;
typedef struct NandRequest {
    uint64_t token, offset, length;
    enum NandIoKind kind;
    uint8_t *read_data;
    const uint8_t *program_data;
    uint32_t programs_per_page;
} NandRequest;
/* begin is called exactly once per token; poll only after PENDING. Neither
 * callback may reenter. The request and its buffer remain valid and immutable
 * (except read_data) until terminal settlement. PROGRAM_AND atomically ANDs one
 * raw page and increments its persisted program count ONCE; ERASE atomically
 * restores a block to FF and clears counts. A limit is UNSUPPORTED model policy,
 * not a fabricated physical program failure. FAILED writes must leave no effects.
 * A backend lacking atomic bytes+metadata transactions must reject mutation.
 * poll(cancel=1) cancels unissued work or DRAINS issued work; DONE may commit
 * despite cancellation. Core remains reset/busy until settlement. CANCELED means
 * no effect. Already committed work is never undone. Host termination differs.
 * Completion notifications only request a deferred nand_poll; no stale buffer
 * writes/notifications are permitted after a terminal result. */
typedef struct NandOps {
    enum NandIoResult (*begin)(void *, const NandRequest *);
    enum NandIoResult (*poll)(void *, uint64_t, uint32_t cancel);
    void (*diagnostic)(void *, enum NandCapability);
} NandOps;
typedef struct Nand {
    NandConfig config;
    NandOps ops;
    void *opaque;
    uint64_t pages, bytes, next_token, epoch;
    NandRequest request;
    uint32_t state, saved_state, addresses, column, raw_bytes;
    uint32_t busy, issued, resetting, protected, failed, status_selected;
    uint32_t cache_valid, staged, pending, ready_after;
    uint32_t barrier;
    uint64_t row;
    uint8_t address[6], page[NAND_MAX_PAGE];
    /* Last settled backend result remains observable through reset/drain. */
    uint64_t settled_token;
    enum NandIoResult settled_result;
} Nand;

uint16_t nand_onfi_crc(const uint8_t *, uint32_t);
int nand_init(Nand *, const NandConfig *, const NandOps *, void *);
enum NandResult nand_command(Nand *, uint8_t);
enum NandResult nand_address(Nand *, uint8_t);
enum NandResult nand_read_data(Nand *, uint8_t *, uint32_t);
enum NandResult nand_write_data(Nand *, const uint8_t *, uint32_t);
enum NandResult nand_poll(Nand *);
enum NandResult nand_reset(Nand *);
void nand_write_protect(Nand *, uint32_t);
uint32_t nand_ready(const Nand *);
uint32_t nand_quiescent(const Nand *);
#endif
