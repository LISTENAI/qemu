/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_CORE_LISTENAI_CVSD_H
#define HW_CORE_LISTENAI_CVSD_H

/* Bluetooth Core Vol 2 Part B 9.2. The codec runs at 64 kHz; resampling
 * belongs to the PCM interface, not to the bit-stream state machine. */
typedef struct ListenaiCVSD {
    int64_t accumulator, step; /* signed Q16 */
    unsigned history, count;
} ListenaiCVSD;
void listenai_cvsd_reset(ListenaiCVSD *s);
unsigned listenai_cvsd_encode(ListenaiCVSD *s, int16_t sample);
int16_t listenai_cvsd_decode(ListenaiCVSD *s, unsigned bit);

/* Signed little-endian 8 kHz PCM / 64 kbit/s air interface. Resampling is
 * deterministic and band-limited; it does not model a silicon filter's taps. */
typedef struct ListenaiCVSDPCM {
    ListenaiCVSD codec;
    int16_t history[257];
    unsigned head;
} ListenaiCVSDPCM;
void listenai_cvsd_pcm_reset(ListenaiCVSDPCM *s);
uint8_t listenai_cvsd_pcm_encode(ListenaiCVSDPCM *s, int16_t sample,
                                bool msb_first);
int16_t listenai_cvsd_pcm_decode(ListenaiCVSDPCM *s, uint8_t bits,
                                bool msb_first);
#endif
