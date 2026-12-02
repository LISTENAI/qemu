/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "sbc/sbc.h"
#include "hw/core/listenai-hfp-audio.h"
#include "hw/core/listenai-cvsd.h"
#include "qemu/bswap.h"

#define FRAME_BYTES 240
#define FRAMES 256
struct ListenaiHFPAudio {
    sbc_t encoder, decoder;
    ListenaiCVSDPCM cvsd_encoder, cvsd_decoder;
    unsigned codec;
    uint8_t input[FRAME_BYTES * FRAMES], output[FRAMES][FRAME_BYTES];
    uint64_t timestamps[FRAMES], encoded, decoded, silent, missed;
    uint64_t streams[FRAMES], stream, cancelled;
    unsigned rates[FRAMES];
    unsigned in_head, in_count, out_head, out_count, tx_seq, rx_seq;
    bool init, seen, recording;
    const char *error;
};
static const uint8_t sequence[4] = { 8, 56, 200, 248 };

void listenai_hfp_audio_reset(ListenaiHFPAudio *s)
{
    if (s->init) { sbc_finish(&s->encoder); sbc_finish(&s->decoder); }
    memset(s, 0, sizeof(*s));
    if (sbc_init_msbc(&s->encoder, 0)) { s->error = "mSBC encoder initialization failed"; return; }
    if (sbc_init_msbc(&s->decoder, 0)) {
        sbc_finish(&s->encoder); s->error = "mSBC decoder initialization failed"; return;
    }
    s->init = true;
    s->codec = 2;
    listenai_cvsd_pcm_reset(&s->cvsd_encoder);
    listenai_cvsd_pcm_reset(&s->cvsd_decoder);
    s->encoder.endian = s->decoder.endian = SBC_LE;
}
bool listenai_hfp_audio_codec(ListenaiHFPAudio *s, unsigned codec)
{
    if (codec != 1 && codec != 2) { return false; }
    if (codec == s->codec) { return !s->error; }
    if (s->in_count || s->out_count || s->encoded || s->decoded) {
        s->error = "HFP codec changed with pending audio";
        return false;
    }
    s->codec = codec;
    return !s->error;
}
bool listenai_hfp_audio_begin(ListenaiHFPAudio *s)
{
    if (s->error) { return false; }
    if (s->init) { sbc_finish(&s->encoder); sbc_finish(&s->decoder); }
    s->init = false;
    if (sbc_init_msbc(&s->encoder, 0)) {
        s->error = "mSBC encoder initialization failed"; return false;
    }
    if (sbc_init_msbc(&s->decoder, 0)) {
        sbc_finish(&s->encoder);
        s->error = "mSBC decoder initialization failed"; return false;
    }
    s->encoder.endian = s->decoder.endian = SBC_LE;
    s->init = true;
    listenai_cvsd_pcm_reset(&s->cvsd_encoder);
    listenai_cvsd_pcm_reset(&s->cvsd_decoder);
    s->seen = false; s->tx_seq = s->rx_seq = 0;
    s->stream++;
    return true;
}
void listenai_hfp_audio_end(ListenaiHFPAudio *s)
{
    s->cancelled += s->in_count / 2;
    s->in_head = s->in_count = 0;
}
ListenaiHFPAudio *listenai_hfp_audio_new(void)
{
    ListenaiHFPAudio *s = g_new0(ListenaiHFPAudio, 1);
    listenai_hfp_audio_reset(s); return s;
}
void listenai_hfp_audio_free(ListenaiHFPAudio *s)
{
    if (!s) { return; }
    if (s->init) { sbc_finish(&s->encoder); sbc_finish(&s->decoder); }
    g_free(s);
}
bool listenai_hfp_audio_push(ListenaiHFPAudio *s, const uint8_t *pcm, unsigned n)
{
    if (!s->init || s->error || (n & 1) || n > sizeof(s->input) - s->in_count) { return false; }
    for (unsigned i = 0; i < n; i++) {
        s->input[(s->in_head + s->in_count++) % sizeof(s->input)] = pcm[i];
    }
    return true;
}
bool listenai_hfp_audio_encode(ListenaiHFPAudio *s, uint8_t frame[60])
{
    if (!s->init || s->error) { return false; }
    uint8_t pcm[FRAME_BYTES] = { 0 };
    unsigned frame_bytes = s->codec == 1 ? 120 : FRAME_BYTES;
    unsigned n = MIN(s->in_count, frame_bytes);
    for (unsigned i = 0; i < n; i++) {
        pcm[i] = s->input[s->in_head];
        s->in_head = (s->in_head + 1) % sizeof(s->input);
    }
    s->in_count -= n;
    if (n < frame_bytes) { s->silent += (frame_bytes - n) / 2; }
    if (s->codec == 1) {
        for (unsigned i = 0; i < 60; i++) {
            frame[i] = listenai_cvsd_pcm_encode(&s->cvsd_encoder,
                                               (int16_t)lduw_le_p(pcm + i * 2), false);
        }
        s->encoded++;
        return true;
    }
    ssize_t written = 0;
    if (sbc_encode(&s->encoder, pcm, sizeof(pcm), frame + 2, 57, &written) != FRAME_BYTES || written != 57) {
        s->error = "mSBC frame encoding failed"; return false;
    }
    frame[0] = 1; frame[1] = sequence[s->tx_seq++ % 4]; frame[59] = 0;
    s->encoded++; return true;
}
bool listenai_hfp_audio_decode(ListenaiHFPAudio *s, const uint8_t *frame, unsigned n, uint64_t at)
{
    if (!s->init || s->error) { return false; }
    uint8_t pcm[FRAME_BYTES];
    unsigned frame_bytes = s->codec == 1 ? 120 : FRAME_BYTES;
    if (s->codec == 1) {
        if (n != 60) { s->error = "Invalid HFP CVSD frame length"; return false; }
        for (unsigned i = 0; i < n; i++) {
            stw_le_p(pcm + i * 2,
                     listenai_cvsd_pcm_decode(&s->cvsd_decoder, frame[i], false));
        }
        goto decoded;
    }
    if (n != 60 || frame[0] != 1 || frame[59] || frame[2] != 0xad) {
        s->error = "Invalid HFP mSBC H2 frame"; return false;
    }
    unsigned seq = 0;
    while (seq < 4 && frame[1] != sequence[seq]) { seq++; }
    if (seq == 4) { s->error = "Invalid HFP mSBC sequence"; return false; }
    if (s->seen && seq != s->rx_seq) {
        s->missed += (seq + 4 - s->rx_seq) % 4;
        if (s->recording) { s->error = "HFP PCM recording lost a radio frame"; return false; }
    }
    s->rx_seq = (seq + 1) % 4; s->seen = true;
    size_t written = 0;
    if (sbc_decode(&s->decoder, frame + 2, 57, pcm, sizeof(pcm), &written) != 57 || written != sizeof(pcm)) {
        s->error = "HFP mSBC decoding failed"; return false;
    }
decoded:
    s->decoded++;
    if (s->recording) {
        if (s->out_count == FRAMES) { s->error = "HFP PCM recording overflow"; return false; }
        unsigned slot = (s->out_head + s->out_count++) % FRAMES;
        memcpy(s->output[slot], pcm, frame_bytes); s->timestamps[slot] = at;
        s->streams[slot] = s->stream;
        s->rates[slot] = s->codec == 1 ? 8000 : 16000;
    }
    return true;
}
void listenai_hfp_audio_record(ListenaiHFPAudio *s, bool enabled)
{
    s->recording = enabled;
}
const char *listenai_hfp_audio_error(ListenaiHFPAudio *s) { return s->error; }
char *listenai_hfp_audio_status(ListenaiHFPAudio *s)
{
    return g_strdup_printf("{\"rate\":%u,\"input_samples\":%u,\"output_frames\":%u,"
        "\"encoded\":%" PRIu64 ",\"decoded\":%" PRIu64 ",\"silent_samples\":%" PRIu64
        ",\"missed_frames\":%" PRIu64 ",\"recording\":%s,\"stream\":%" PRIu64
        ",\"cancelled_samples\":%" PRIu64 "}",
        s->codec == 1 ? 8000 : 16000,
        s->in_count / 2, s->out_count, s->encoded, s->decoded, s->silent, s->missed,
        s->recording ? "true" : "false", s->stream, s->cancelled);
}
char *listenai_hfp_audio_read(ListenaiHFPAudio *s)
{
    GString *out = g_string_new("[");
    unsigned count = MIN(s->out_count, 8);
    for (unsigned i = 0; i < count; i++) {
        unsigned slot = s->out_head;
        if (i) { g_string_append_c(out, ','); }
        g_string_append_printf(out, "{\"half_microseconds\":%" PRIu64
            ",\"stream\":%" PRIu64 ",\"rate\":%u,\"pcm\":\"",
            s->timestamps[slot], s->streams[slot], s->rates[slot]);
        unsigned bytes = s->rates[slot] == 8000 ? 120 : FRAME_BYTES;
        for (unsigned b = 0; b < bytes; b++) { g_string_append_printf(out, "%02x", s->output[slot][b]); }
        g_string_append(out, "\"}");
        s->out_head = (s->out_head + 1) % FRAMES; s->out_count--;
    }
    g_string_append_c(out, ']'); return g_string_free(out, false);
}
