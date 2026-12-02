/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "hw/core/listenai-hfp-audio.h"

static void lifecycle(gconstpointer opaque)
{
    unsigned codec = GPOINTER_TO_UINT(opaque);
    unsigned bytes = codec == 1 ? 120 : 240;
    uint8_t pcm[480] = {0}, frame[60], first[60];
    ListenaiHFPAudio *s = listenai_hfp_audio_new();
    g_assert_true(listenai_hfp_audio_codec(s, codec));
    g_assert_true(listenai_hfp_audio_begin(s));
    listenai_hfp_audio_record(s, true);
    g_assert_false(listenai_hfp_audio_push(s, pcm, 1));
    g_assert_true(listenai_hfp_audio_push(s, pcm, 2 * bytes));
    g_assert_true(listenai_hfp_audio_encode(s, first));
    g_assert_true(listenai_hfp_audio_decode(s, first, sizeof(first), 15000));
    /* Stopping discards pending input but preserves recorded output. */
    listenai_hfp_audio_end(s);
    g_autofree char *stopped = listenai_hfp_audio_status(s);
    g_autofree char *cancelled = g_strdup_printf("\"cancelled_samples\":%u", bytes / 2);
    g_assert_nonnull(strstr(stopped, cancelled));
    g_assert_nonnull(strstr(stopped, "\"input_samples\":0"));
    g_assert_true(listenai_hfp_audio_begin(s));
    g_assert_true(listenai_hfp_audio_encode(s, frame));
    g_assert_cmpmem(frame, sizeof(frame), first, sizeof(first));
    g_assert_true(listenai_hfp_audio_decode(s, frame, sizeof(frame), 45000));
    g_autofree char *frames = listenai_hfp_audio_read(s);
    g_assert_nonnull(strstr(frames, "\"half_microseconds\":15000,\"stream\":1"));
    g_assert_nonnull(strstr(frames, "\"half_microseconds\":45000,\"stream\":2"));
    g_autofree char *empty = listenai_hfp_audio_read(s);
    g_assert_cmpstr(empty, ==, "[]");
    listenai_hfp_audio_reset(s);
    g_autofree char *reset = listenai_hfp_audio_status(s);
    g_assert_nonnull(strstr(reset, "\"stream\":0,\"cancelled_samples\":0"));
    listenai_hfp_audio_free(s);
}

static void bounds(void)
{
    ListenaiHFPAudio *s = listenai_hfp_audio_new();
    g_autofree uint8_t *pcm = g_malloc0(240 * 256);
    uint8_t frame[60];
    g_assert_true(listenai_hfp_audio_begin(s));
    g_assert_true(listenai_hfp_audio_push(s, pcm, 240 * 256));
    g_assert_false(listenai_hfp_audio_push(s, pcm, 2));
    listenai_hfp_audio_record(s, true);
    for (unsigned i = 0; i < 256; i++) {
        g_assert_true(listenai_hfp_audio_encode(s, frame));
        g_assert_true(listenai_hfp_audio_decode(s, frame, sizeof(frame), i * 15000));
    }
    g_assert_true(listenai_hfp_audio_encode(s, frame));
    g_assert_false(listenai_hfp_audio_decode(s, frame, sizeof(frame), 256 * 15000));
    g_assert_cmpstr(listenai_hfp_audio_error(s), ==, "HFP PCM recording overflow");
    /* The oldest recorded samples survive the reported overflow. */
    g_autofree char *frames = listenai_hfp_audio_read(s);
    g_assert_nonnull(strstr(frames, "\"half_microseconds\":0,"));
    listenai_hfp_audio_free(s);
}

static void loss(void)
{
    ListenaiHFPAudio *s = listenai_hfp_audio_new();
    uint8_t frame[60];
    g_assert_true(listenai_hfp_audio_begin(s));
    listenai_hfp_audio_record(s, true);
    g_assert_true(listenai_hfp_audio_encode(s, frame));
    g_assert_true(listenai_hfp_audio_decode(s, frame, sizeof(frame), 0));
    g_assert_true(listenai_hfp_audio_encode(s, frame));
    g_assert_true(listenai_hfp_audio_encode(s, frame));
    g_assert_false(listenai_hfp_audio_decode(s, frame, sizeof(frame), 30000));
    g_assert_cmpstr(listenai_hfp_audio_error(s), ==, "HFP PCM recording lost a radio frame");
    listenai_hfp_audio_free(s);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_data_func("/hfp-audio/cvsd-lifecycle", GUINT_TO_POINTER(1), lifecycle);
    g_test_add_data_func("/hfp-audio/msbc-lifecycle", GUINT_TO_POINTER(2), lifecycle);
    g_test_add_func("/hfp-audio/bounds", bounds);
    g_test_add_func("/hfp-audio/loss", loss);
    return g_test_run();
}
