/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef CMU_BCH_H
#define CMU_BCH_H
#include <stdint.h>
#define BCH_VERSION UINT32_C(0x01000000)
enum BchResult { BCH_OK, BCH_BAD_ACCESS, BCH_CAPABILITY };
enum BchCapability { BCH_CAP_NONE, BCH_CAP_CODEC, BCH_CAP_LAYOUT, BCH_CAP_MODE };
typedef struct Bch {
    uint32_t ctrl, mode, encode, data, meta, select, layout[8], barrier;
} Bch;
void bch_reset(Bch *);
enum BchResult bch_read(const Bch *, uint32_t, uint32_t *);
enum BchResult bch_write(Bch *, uint32_t, uint32_t);
int bch_layout_valid(const Bch *, uint32_t);
enum BchResult bch_request(Bch *, uint32_t);
#endif
