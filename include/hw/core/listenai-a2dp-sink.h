/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_CORE_LISTENAI_A2DP_SINK_H
#define HW_CORE_LISTENAI_A2DP_SINK_H
#include "hw/core/listenai-avdtp-sink.h"
#include "hw/core/listenai-avrcp.h"
typedef struct ListenaiA2DPSink ListenaiA2DPSink;
ListenaiA2DPSink *listenai_a2dp_sink_new(void (*emit)(void *, unsigned,
                                        const uint8_t *, unsigned), void *opaque);
void listenai_a2dp_sink_free(ListenaiA2DPSink *s);
void listenai_a2dp_sink_reset(ListenaiA2DPSink *s);
void listenai_a2dp_sink_receive(ListenaiA2DPSink *s, unsigned llid,
                               const uint8_t *p, unsigned n, uint64_t at, bool secure);
const char *listenai_a2dp_sink_error(ListenaiA2DPSink *s);
ListenaiAVDTPSink *listenai_a2dp_sink_media(ListenaiA2DPSink *s);
bool listenai_a2dp_sink_remote_ready(ListenaiA2DPSink *s);
ListenaiAVRCP *listenai_a2dp_sink_remote(ListenaiA2DPSink *s);
char *listenai_a2dp_sink_services(ListenaiA2DPSink *s);
#endif
