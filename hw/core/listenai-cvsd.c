/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "hw/core/listenai-cvsd.h"

#define SCALE 65536LL

void listenai_cvsd_reset(ListenaiCVSD *s)
{
    *s = (ListenaiCVSD){ .step = 10 * SCALE };
}

static int16_t update(ListenaiCVSD *s, unsigned bit)
{
    s->history = ((s->history << 1) | (bit & 1)) & 15;
    s->count = MIN(s->count + 1, 4);
    if (s->count == 4 && (s->history == 0 || s->history == 15)) {
        s->step = MIN(s->step + 10 * SCALE, 1280 * SCALE);
    } else {
        s->step = MAX(s->step * 1023 / 1024, 10 * SCALE);
    }
    s->accumulator = s->accumulator * 31 / 32 + (bit ? -s->step : s->step);
    s->accumulator = CLAMP(s->accumulator, -32768 * SCALE, 32767 * SCALE);
    return s->accumulator / SCALE;
}

unsigned listenai_cvsd_encode(ListenaiCVSD *s, int16_t sample)
{
    unsigned bit = (int64_t)sample * SCALE < s->accumulator * 31 / 32;
    update(s, bit);
    return bit;
}

int16_t listenai_cvsd_decode(ListenaiCVSD *s, unsigned bit)
{
    return update(s, bit);
}

/* 257-tap Hamming-windowed sinc, cutoff 3400 Hz at 64000 Hz, normalized
 * to unity DC gain and quantized to Q20. Core Vol 2 Part B 9.4.2 requires
 * band-limiting; interpolation runs polyphase and decimation filters only
 * the output phase. Codec state still advances for every air bit. */
static const int32_t lowpass[257] = {
    -199, -211, -200, -168, -116, -49, 27, 105,
    175, 230, 264, 269, 245, 190, 108, 6,
    -106, -217, -313, -383, -414, -400, -336, -227,
    -79, 93, 273, 438, 569, 645, 653, 584,
    439, 227, -32, -313, -585, -814, -968, -1023,
    -962, -782, -493, -121, 300, 723, 1098, 1377,
    1519, 1495, 1295, 925, 417, -182, -809, -1393,
    -1861, -2150, -2211, -2020, -1578, -919, -103, 789,
    1656, 2397, 2916, 3136, 3009, 2523, 1709, 637,
    -587, -1834, -2960, -3826, -4312, -4336, -3859, -2902,
    -1539, 101, 1851, 3516, 4898, 5816, 6131, 5761,
    4696, 3008, 841, -1592, -4032, -6199, -7823, -8673,
    -8588, -7500, -5447, -2583, 838, 4474, 7929, 10792,
    12678, 13273, 12377, 9932, 6043, 984, -4813, -10789,
    -16294, -20648, -23194, -23366, -20742, -15095, -6425, 5027,
    18783, 34156, 50293, 66237, 81000, 93635, 103314, 109395,
    111486, 109395, 103314, 93635, 81000, 66237, 50293, 34156,
    18783, 5027, -6425, -15095, -20742, -23366, -23194, -20648,
    -16294, -10789, -4813, 984, 6043, 9932, 12377, 13273,
    12678, 10792, 7929, 4474, 838, -2583, -5447, -7500,
    -8588, -8673, -7823, -6199, -4032, -1592, 841, 3008,
    4696, 5761, 6131, 5816, 4898, 3516, 1851, 101,
    -1539, -2902, -3859, -4336, -4312, -3826, -2960, -1834,
    -587, 637, 1709, 2523, 3009, 3136, 2916, 2397,
    1656, 789, -103, -919, -1578, -2020, -2211, -2150,
    -1861, -1393, -809, -182, 417, 925, 1295, 1495,
    1519, 1377, 1098, 723, 300, -121, -493, -782,
    -962, -1023, -968, -814, -585, -313, -32, 227,
    439, 584, 653, 645, 569, 438, 273, 93,
    -79, -227, -336, -400, -414, -383, -313, -217,
    -106, 6, 108, 190, 245, 269, 264, 230,
    175, 105, 27, -49, -116, -168, -200, -211,
    -199,
};

void listenai_cvsd_pcm_reset(ListenaiCVSDPCM *s)
{
    memset(s, 0, sizeof(*s));
    listenai_cvsd_reset(&s->codec);
}

static int16_t pcm_sample(int64_t value)
{
    return CLAMP(value / (1 << 20), INT16_MIN, INT16_MAX);
}

uint8_t listenai_cvsd_pcm_encode(ListenaiCVSDPCM *s, int16_t sample,
                                bool msb_first)
{
    s->head = (s->head + 1) % 33;
    s->history[s->head] = sample;
    uint8_t bits = 0;
    for (unsigned phase = 0; phase < 8; phase++) {
        int64_t value = 0;
        for (unsigned i = phase, back = 0; i < 257; i += 8, back++) {
            value += (int64_t)lowpass[i] * s->history[(s->head + 33 - back) % 33];
        }
        unsigned bit = listenai_cvsd_encode(&s->codec, pcm_sample(value * 8));
        bits |= bit << (msb_first ? 7 - phase : phase);
    }
    return bits;
}

int16_t listenai_cvsd_pcm_decode(ListenaiCVSDPCM *s, uint8_t bits,
                                bool msb_first)
{
    for (unsigned i = 0; i < 8; i++) {
        unsigned bit = (bits >> (msb_first ? 7 - i : i)) & 1;
        s->head = (s->head + 1) % 257;
        s->history[s->head] = listenai_cvsd_decode(&s->codec, bit);
    }
    int64_t value = 0;
    for (unsigned i = 0; i < 257; i++) {
        value += (int64_t)lowpass[i] * s->history[(s->head + 257 - i) % 257];
    }
    return pcm_sample(value);
}
