/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "sbc/sbc.h"
#include "hw/core/listenai-avdtp-sink.h"

static const uint8_t config[] = { 4, 8, 1, 0, 7, 6, 0, 0, 0x21, 0x15, 2, 53 };

static void accept_signal(ListenaiAVDTPSink *s, unsigned signal, const uint8_t *p, unsigned n)
{
    uint8_t out[64];
    g_assert_cmpuint(listenai_avdtp_sink_signal(s, 9, signal, p, n, out), ==, 2);
    g_assert_cmpuint(out[0], ==, 0x92);
    g_assert_cmpuint(out[1], ==, signal);
}

static void start(ListenaiAVDTPSink *s)
{
    accept_signal(s, 3, config, sizeof(config));
    accept_signal(s, 6, config, 1);
    /* OPEN is not completed merely by accepting the signaling command. */
    uint8_t out[64];
    g_assert_cmpuint(listenai_avdtp_sink_signal(s, 1, 7, config, 1, out), ==, 4);
    g_assert_cmpuint(out[3], ==, 0x31);
    g_assert_true(listenai_avdtp_sink_transport(s, true));
    accept_signal(s, 7, config, 1);
}

static void negotiation(void)
{
    ListenaiAVDTPSink *s = listenai_avdtp_sink_new();
    uint8_t out[64], bad[sizeof(config)];
    g_assert_cmpuint(listenai_avdtp_sink_signal(s, 2, 1, NULL, 0, out), ==, 4);
    g_assert_cmpmem(out, 4, ((uint8_t[]){0x22, 1, 4, 8}), 4);
    g_assert_cmpuint(listenai_avdtp_sink_signal(s, 3, 12, config, 1, out), ==, 12);
    g_assert_cmpmem(out + 2, 10, ((uint8_t[]){1, 0, 7, 6, 0, 0, 255, 255, 2, 53}), 10);
    memcpy(bad, config, sizeof(bad)); bad[8] = 0x31;
    g_assert_cmpuint(listenai_avdtp_sink_signal(s, 0, 3, bad, sizeof(bad), out), ==, 4);
    g_assert_cmpmem(out, 4, ((uint8_t[]){3, 3, 7, 0x29}), 4);
    /* Invalid capabilities must leave the SEP available. */
    start(s);
    g_assert_cmpuint(listenai_avdtp_sink_signal(s, 0, 3, config, sizeof(config), out), ==, 4);
    g_assert_cmpuint(out[3], ==, 0x13);
    g_assert_cmpuint(listenai_avdtp_sink_signal(s, 0, 4, config, 1, out), ==, 12);
    g_assert_cmpmem(out + 2, 10, config + 2, 10);
    accept_signal(s, 9, config, 1);
    accept_signal(s, 5, ((uint8_t[]){4, 7, 6, 0, 0, 0x21, 0x15, 2, 40}), 9);
    accept_signal(s, 7, config, 1);
    accept_signal(s, 8, config, 1);
    g_assert_false(listenai_avdtp_sink_transport(s, true));
    g_assert_true(listenai_avdtp_sink_transport(s, false));
    start(s);
    accept_signal(s, 10, config, 1);
    g_assert_cmpuint(listenai_avdtp_sink_signal(s, 15, 63, NULL, 0, out), ==, 2);
    g_assert_cmpmem(out, 2, ((uint8_t[]){0xf1, 63}), 2);
    listenai_avdtp_sink_free(s);
}

/* An independently instantiated encoder/decoder supplies real SBC frames and
 * expected decoded PCM. Input PCM is nonzero; lossy coding is not compared to
 * the original PCM or replaced with a fabricated tone. */
static unsigned packet(sbc_t *encoder, sbc_t *oracle, uint8_t *p,
                       uint16_t sequence, uint32_t timestamp, uint8_t *expected)
{
    uint8_t input[512];
    for (unsigned i = 0; i < 256; i++) { stw_le_p(input + 2 * i, (i * 917 + sequence) & 0xffff); }
    memset(p, 0, 13); p[0] = 0x80; p[1] = 96; p[12] = 1;
    stw_be_p(p + 2, sequence); stl_be_p(p + 4, timestamp); stl_be_p(p + 8, 123);
    ssize_t encoded = 0;
    g_assert_cmpint(sbc_encode(encoder, input, sizeof(input), p + 13, 512, &encoded), ==, 512);
    size_t written = 0;
    g_assert_cmpint(sbc_decode(oracle, p + 13, encoded, expected, 512, &written), ==, encoded);
    g_assert_cmpuint(written, ==, 512);
    return 13 + encoded;
}

static void codec(sbc_t *encoder, sbc_t *oracle)
{
    g_assert_cmpint(sbc_init(encoder, 0), ==, 0);
    g_assert_cmpint(sbc_init(oracle, 0), ==, 0);
    encoder->frequency = SBC_FREQ_44100;
    encoder->mode = SBC_MODE_JOINT_STEREO;
    encoder->blocks = SBC_BLK_16;
    encoder->subbands = SBC_SB_8;
    encoder->allocation = SBC_AM_LOUDNESS;
    encoder->bitpool = 53;
    encoder->endian = oracle->endian = SBC_LE;
}

static void media(void)
{
    ListenaiAVDTPSink *s = listenai_avdtp_sink_new();
    sbc_t encoder, oracle; codec(&encoder, &oracle);
    start(s); listenai_avdtp_sink_record(s, true);
    uint8_t p[525], expected[512];
    ListenaiA2DPFrame frame;
    /* Both sequence and sample timestamps wrap using their wire widths. */
    for (unsigned i = 0; i < 3; i++) {
        uint32_t ts = 0xffffff80u + i * 128;
        unsigned n = packet(&encoder, &oracle, p, 65535 + i, ts, expected);
        g_assert_true(listenai_avdtp_sink_media(s, p, n, 2000 + i * 6000));
        g_assert_true(listenai_avdtp_sink_read(s, &frame));
        g_assert_cmpuint(frame.timestamp, ==, ts);
        g_assert_cmpuint(frame.at, ==, 2000 + i * 6000);
        g_assert_cmpuint(frame.stream, ==, 1);
        g_assert_cmpuint(frame.rate, ==, 44100);
        g_assert_cmpuint(frame.channels, ==, 2);
        g_assert_cmpmem(frame.pcm, frame.bytes, expected, 512);
    }
    g_assert_false(listenai_avdtp_sink_read(s, &frame));
    /* Capture remains readable after a graceful close. */
    unsigned n = packet(&encoder, &oracle, p, 2, 256, expected);
    g_assert_true(listenai_avdtp_sink_media(s, p, n, 20000));
    accept_signal(s, 8, config, 1);
    listenai_avdtp_sink_transport(s, false);
    g_assert_null(listenai_avdtp_sink_error(s));
    g_assert_true(listenai_avdtp_sink_read(s, &frame));
    g_assert_cmpmem(frame.pcm, frame.bytes, expected, 512);
    listenai_avdtp_sink_reset(s);
    g_assert_false(listenai_avdtp_sink_read(s, &frame));
    sbc_finish(&encoder); sbc_finish(&oracle); listenai_avdtp_sink_free(s);
}

static void bounds(void)
{
    ListenaiAVDTPSink *s = listenai_avdtp_sink_new();
    sbc_t encoder, oracle; codec(&encoder, &oracle);
    start(s); listenai_avdtp_sink_record(s, true);
    uint8_t p[525], expected[512];
    for (unsigned i = 0; i < 256; i++) {
        unsigned n = packet(&encoder, &oracle, p, i, i * 128, expected);
        g_assert_true(listenai_avdtp_sink_media(s, p, n, i * 6000));
    }
    unsigned n = packet(&encoder, &oracle, p, 256, 32768, expected);
    g_assert_true(listenai_avdtp_sink_media(s, p, n, 1600000));
    g_assert_null(listenai_avdtp_sink_error(s));
    g_assert_cmpstr(listenai_avdtp_sink_record_error(s), ==, "A2DP PCM recording overflow");
    g_assert_false(listenai_avdtp_sink_record(s, true));
    ListenaiA2DPFrame frame;
    g_assert_true(listenai_avdtp_sink_read(s, &frame));
    g_assert_cmpuint(frame.timestamp, ==, 0);
    unsigned remaining = 0;
    while (listenai_avdtp_sink_read(s, &frame)) { remaining++; }
    g_assert_cmpuint(remaining, ==, 255);
    /* A failed recorder preserves all queued frames and the signaling
     * channel. It cannot tear down the guest's normal media stop. */
    accept_signal(s, 9, config, 1);
    g_assert_true(listenai_avdtp_sink_record(s, true));
    g_assert_null(listenai_avdtp_sink_record_error(s));
    accept_signal(s, 7, config, 1);
    sbc_finish(&oracle);
    g_assert_cmpint(sbc_init(&oracle, 0), ==, 0);
    oracle.endian = SBC_LE;
    n = packet(&encoder, &oracle, p, 900, 0, expected);
    g_assert_true(listenai_avdtp_sink_media(s, p, n, 1700000));
    g_assert_true(listenai_avdtp_sink_read(s, &frame));
    g_assert_cmpmem(frame.pcm, frame.bytes, expected, 512);
    accept_signal(s, 8, config, 1);
    sbc_finish(&encoder); sbc_finish(&oracle); listenai_avdtp_sink_free(s);
}

static void invalid_media(void)
{
    for (unsigned fault = 0; fault < 8; fault++) {
        ListenaiAVDTPSink *s = listenai_avdtp_sink_new();
        sbc_t encoder, oracle; codec(&encoder, &oracle);
        start(s); listenai_avdtp_sink_record(s, true);
        uint8_t p[525], expected[512];
        unsigned n = packet(&encoder, &oracle, p, 0, 0, expected);
        g_assert_true(listenai_avdtp_sink_media(s, p, n, 0));
        n = packet(&encoder, &oracle, p, 1, 128, expected);
        switch (fault) {
        case 0: p[3]++; break; /* sequence loss */
        case 1: p[7]++; break; /* timestamp */
        case 2: p[12] |= 0x80; break; /* unsupported fragmentation */
        case 3: p[14] ^= 0x40; break; /* codec frequency differs */
        case 4: n--; break; /* truncated SBC */
        case 5: p[16] ^= 1; break; /* SBC CRC */
        case 6: p[0] |= 0x10; break; /* RTP extension */
        case 7: p[11]++; break; /* source changed */
        }
        bool accepted = listenai_avdtp_sink_media(s, p, n, 6000);
        if (fault == 1) {
            g_assert_true(accepted);
            g_assert_null(listenai_avdtp_sink_error(s));
            g_assert_null(listenai_avdtp_sink_record_error(s));
            g_autofree char *status = listenai_avdtp_sink_status(s);
            g_assert_nonnull(strstr(status, "\"timestamp_anomalies\":1"));
            g_assert_nonnull(strstr(status, "\"lost\":0"));
        } else if (fault == 0 || fault == 7) {
            g_assert_true(accepted);
            g_assert_null(listenai_avdtp_sink_error(s));
            g_assert_cmpstr(listenai_avdtp_sink_record_error(s), ==, "A2DP recording RTP discontinuity");
            /* Keep the genuine timestamp anomaly observable. Do not
             * fabricate silence, reorder frames or rewrite timestamps. */
            g_autofree char *status = listenai_avdtp_sink_status(s);
            g_assert_nonnull(strstr(status, "\"lost\":1"));
            accept_signal(s, 8, config, 1);
            g_assert_true(listenai_avdtp_sink_transport(s, false));
        } else {
            g_assert_false(accepted);
            g_assert_nonnull(listenai_avdtp_sink_error(s));
        }
        ListenaiA2DPFrame frame;
        g_assert_true(listenai_avdtp_sink_read(s, &frame));
        if (fault == 1) {
            g_assert_true(listenai_avdtp_sink_read(s, &frame));
            g_assert_cmpuint(frame.timestamp, ==, 129);
            g_assert_cmpmem(frame.pcm, frame.bytes, expected, 512);
        }
        g_assert_false(listenai_avdtp_sink_read(s, &frame));
        sbc_finish(&encoder); sbc_finish(&oracle); listenai_avdtp_sink_free(s);
    }
}

static void variable_packet_timestamps(void)
{
    ListenaiAVDTPSink *s = listenai_avdtp_sink_new();
    sbc_t encoder, oracle; codec(&encoder, &oracle);
    start(s); listenai_avdtp_sink_record(s, true);
    /* End-sample timestamps, variable packet lengths, then a fixed timestamp.
     * Every sample must match a decoder fed the same uninterrupted SBC stream. */
    const unsigned counts[] = { 8, 8, 2, 5, 1 };
    uint32_t cumulative = 0;
    for (unsigned k = 0; k < G_N_ELEMENTS(counts); k++) {
        uint8_t p[13 + 8 * 512], one[525], expected[8][512];
        cumulative += counts[k] * 128;
        uint32_t ts = k == 4 ? 0 : cumulative;
        unsigned length = 13;
        for (unsigned i = 0; i < counts[k]; i++) {
            unsigned n = packet(&encoder, &oracle, one, k, ts, expected[i]);
            if (!i) { memcpy(p, one, 13); p[12] = counts[k]; }
            memcpy(p + length, one + 13, n - 13); length += n - 13;
        }
        g_assert_true(listenai_avdtp_sink_media(s, p, length, k * 10000));
        g_assert_null(listenai_avdtp_sink_record_error(s));
        ListenaiA2DPFrame frame;
        for (unsigned i = 0; i < counts[k]; i++) {
            g_assert_true(listenai_avdtp_sink_read(s, &frame));
            g_assert_cmpuint(frame.timestamp, ==, ts + i * 128);
            g_assert_cmpmem(frame.pcm, frame.bytes, expected[i], 512);
        }
        g_assert_false(listenai_avdtp_sink_read(s, &frame));
    }
    g_autofree char *status = listenai_avdtp_sink_status(s);
    g_assert_nonnull(strstr(status, "\"timestamp_anomalies\":3"));
    g_assert_nonnull(strstr(status, "\"lost\":0"));
    accept_signal(s, 8, config, 1);
    g_assert_true(listenai_avdtp_sink_transport(s, false));
    sbc_finish(&encoder); sbc_finish(&oracle); listenai_avdtp_sink_free(s);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/avdtp/negotiation", negotiation);
    g_test_add_func("/avdtp/media", media);
    g_test_add_func("/avdtp/bounds", bounds);
    g_test_add_func("/avdtp/invalid-media", invalid_media);
    g_test_add_func("/avdtp/variable-packet-timestamps", variable_packet_timestamps);
    return g_test_run();
}
