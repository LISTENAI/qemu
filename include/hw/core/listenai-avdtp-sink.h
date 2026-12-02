/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_CORE_LISTENAI_AVDTP_SINK_H
#define HW_CORE_LISTENAI_AVDTP_SINK_H

/* Complete AVDTP signaling messages and media SDUs, after L2CAP reassembly.
 * No guest addresses, controller registers or application commands enter here. */
typedef struct ListenaiAVDTPSink ListenaiAVDTPSink;
typedef struct ListenaiA2DPFrame {
    uint64_t at, stream;
    uint32_t timestamp;
    unsigned rate, channels, bytes;
    uint8_t pcm[512];
} ListenaiA2DPFrame;

ListenaiAVDTPSink *listenai_avdtp_sink_new(void);
void listenai_avdtp_sink_free(ListenaiAVDTPSink *s);
void listenai_avdtp_sink_reset(ListenaiAVDTPSink *s);
/* Response includes the single-packet signaling header; out holds 64 bytes. */
size_t listenai_avdtp_sink_signal(ListenaiAVDTPSink *s, uint8_t label,
                                uint8_t signal, const uint8_t *p, size_t n,
                                uint8_t out[64]);
bool listenai_avdtp_sink_transport(ListenaiAVDTPSink *s, bool connected);
bool listenai_avdtp_sink_opening(ListenaiAVDTPSink *s);
bool listenai_avdtp_sink_media(ListenaiAVDTPSink *s, const uint8_t *p,
                               size_t n, uint64_t at);
bool listenai_avdtp_sink_record(ListenaiAVDTPSink *s, bool enabled);
const char *listenai_avdtp_sink_record_error(ListenaiAVDTPSink *s);
bool listenai_avdtp_sink_read(ListenaiAVDTPSink *s, ListenaiA2DPFrame *frame);
const char *listenai_avdtp_sink_error(ListenaiAVDTPSink *s);
char *listenai_avdtp_sink_status(ListenaiAVDTPSink *s);
#endif
