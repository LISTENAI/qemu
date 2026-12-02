/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "hw/core/listenai-cvsd.h"

static void codec(void)
{
    ListenaiCVSD encode, decode;
    listenai_cvsd_reset(&encode); listenai_cvsd_reset(&decode);
    /* Independent double-precision Core 9.2 recurrence, including signed
     * saturation, slope adaptation and both rails. Integer error <1 LSB. */
    double accumulator = 0, step = 10;
    unsigned history = 0, count = 0;
    uint32_t random = 42;
    for (unsigned i = 0; i < 65536; i++) {
        random = random * 1664525u + 1013904223u;
        int16_t sample = i < 4096 ? INT16_MAX : i < 8192 ? INT16_MIN : random >> 16;
        unsigned bit = listenai_cvsd_encode(&encode, sample);
        g_assert_cmpuint(bit, ==, sample < accumulator * 31 / 32);
        history = ((history << 1) | bit) & 15;
        count = MIN(count + 1, 4);
        step = count == 4 && (history == 0 || history == 15)
            ? MIN(step + 10, 1280) : MAX(step * 1023 / 1024, 10);
        accumulator = CLAMP(accumulator * 31 / 32 + (bit ? -step : step), -32768, 32767);
        int16_t decoded = listenai_cvsd_decode(&decode, bit);
        g_assert_cmpint(abs(decoded - (int)accumulator), <=, 1);
        g_assert_cmpint(encode.accumulator, ==, decode.accumulator);
        g_assert_cmpint(encode.step, ==, decode.step);
    }
    listenai_cvsd_reset(&decode);
    g_assert_cmpint(listenai_cvsd_decode(&decode, 0), ==, 10);
    listenai_cvsd_reset(&decode);
    g_assert_cmpint(listenai_cvsd_decode(&decode, 1), ==, -10);
}
static void pcm_interface(void)
{
    ListenaiCVSDPCM encoder, decoder, reverse_encoder, reverse_decoder;
    listenai_cvsd_pcm_reset(&encoder); listenai_cvsd_pcm_reset(&decoder);
    listenai_cvsd_pcm_reset(&reverse_encoder); listenai_cvsd_pcm_reset(&reverse_decoder);
    static const int16_t tone[] = {0, 2896, 4096, 2896, 0, -2896, -4096, -2896};
    double sine = 0, cosine = 0, energy = 0;
    unsigned count = 0;
    uint8_t first[64];
    for (unsigned i = 0; i < 8192; i++) {
        uint8_t bits = listenai_cvsd_pcm_encode(&encoder, tone[i % 8], false);
        uint8_t reverse = listenai_cvsd_pcm_encode(&reverse_encoder, tone[i % 8], true);
        for (unsigned b = 0; b < 8; b++) {
            g_assert_cmpuint((bits >> b) & 1, ==, (reverse >> (7 - b)) & 1);
        }
        int16_t out = listenai_cvsd_pcm_decode(&decoder, bits, false);
        g_assert_cmpint(out, ==, listenai_cvsd_pcm_decode(&reverse_decoder, reverse, true));
        if (i < 64) { first[i] = bits; }
        if (i >= 512) {
            sine += (double)out * tone[i % 8] / 4096;
            cosine += (double)out * tone[(i + 2) % 8] / 4096;
            energy += (double)out * out; count++;
        }
    }
    /* Measure the actual output fundamental, allowing codec/filter delay.
     * A passed recurrence alone cannot establish a usable PCM interface. */
    double fundamental = 2 * (sine * sine + cosine * cosine) / count / count;
    double mean_power = energy / count;
    g_assert_cmpfloat(fundamental, >, 6000000);
    g_assert_cmpfloat(fundamental, <, 10000000);
    g_assert_cmpfloat(mean_power - fundamental, <, fundamental / 30);
    listenai_cvsd_pcm_reset(&encoder);
    for (unsigned i = 0; i < 64; i++) {
        g_assert_cmpuint(listenai_cvsd_pcm_encode(&encoder, tone[i % 8], false), ==, first[i]);
    }
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/listenai/cvsd/core-recurrence", codec);
    g_test_add_func("/listenai/cvsd/pcm-interface", pcm_interface);
    return g_test_run();
}
