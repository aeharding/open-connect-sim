/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef CMU_SERIAL_PANEL_H
#define CMU_SERIAL_PANEL_H
#include <stdbool.h>
#include <stdint.h>
#define CMU_PANEL_REQUEST 11u
#define CMU_PANEL_REPLY 17u
#define CMU_PANEL_QUEUE (8u * CMU_PANEL_REPLY)
#define CMU_PANEL_BYTE_NS UINT64_C(100000)
typedef enum CmuPanelResult {
    CMU_PANEL_MORE, CMU_PANEL_ACCEPTED, CMU_PANEL_HEADER, CMU_PANEL_CHECKSUM,
    CMU_PANEL_UNSUPPORTED, CMU_PANEL_BACKPRESSURE, CMU_PANEL_CLOSED,
    CMU_PANEL_EXHAUSTED
} CmuPanelResult;
/* Original implementation of a labelled virtual subset, NOT physical panel
 * firmware/HDCP/GMSL health. Owner serializes; no allocation or callbacks. */
typedef struct CmuSerialPanel {
    uint64_t epoch,requests,accepted,refused,enqueued,returned;
    uint8_t request[CMU_PANEL_REQUEST],reply[CMU_PANEL_QUEUE];
    uint16_t used,head,queued,brightness;
    uint8_t mode,last_op,last_result;
    bool closed,exhausted;
} CmuSerialPanel;
typedef struct CmuPanelByte { uint64_t epoch,ordinal;uint8_t value; } CmuPanelByte;
void cmu_panel_init(CmuSerialPanel *);
void cmu_panel_reset(CmuSerialPanel *);
void cmu_panel_close(CmuSerialPanel *);
CmuPanelResult cmu_panel_tx(CmuSerialPanel *,uint8_t byte);
bool cmu_panel_peek(const CmuSerialPanel *,CmuPanelByte *);
bool cmu_panel_consume(CmuSerialPanel *,const CmuPanelByte *);
#endif
