/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "sbc/sbc.h"
#include "hw/core/listenai-avdtp-sink.h"

/* AVDTP 1.3 sections 8/9; A2DP 1.4.1 section 4.3. One audio sink SEP,
 * basic media transport and SBC; optional transport services are rejected. */
enum { IDLE, CONFIGURED, OPENING, OPEN, STREAMING, CLOSING };
enum { DISCOVER = 1, GET_CAPS, SET_CONFIG, GET_CONFIG, RECONFIGURE,
       OPEN_STREAM, START, CLOSE_STREAM, SUSPEND, ABORT, SECURITY, GET_ALL_CAPS };
enum { BAD_LENGTH = 0x11, BAD_SEID, IN_USE, NOT_IN_USE,
       BAD_CATEGORY = 0x17, BAD_PAYLOAD, NOT_SUPPORTED, INVALID_CAPS,
       BAD_TRANSPORT = 0x23, UNSUPPORTED_CONFIG = 0x29, BAD_STATE = 0x31 };
#define QUEUE 256
struct ListenaiAVDTPSink {
    sbc_t decoder;
    bool initialized, recording, seen;
    unsigned state, head, count;
    uint8_t codec[4];
    uint16_t sequence;
    uint32_t timestamp, ssrc;
    uint32_t discontinuity[6];
    unsigned discontinuity_frames;
    uint64_t stream, frames, packets, lost, timestamp_anomalies;
    ListenaiA2DPFrame output[QUEUE];
    const char *error;
    const char *record_error;
};
static const uint8_t capabilities[] = { 1, 0, 7, 6, 0, 0, 0xff, 0xff, 2, 53 };

static bool fail(ListenaiAVDTPSink *s, const char *error)
{
    if (!s->error) { s->error = error; }
    return false;
}

static void record_fail(ListenaiAVDTPSink *s, const char *error)
{
    if (!s->record_error) { s->record_error = error; }
    s->recording = false;
}

static bool decoder_reset(ListenaiAVDTPSink *s)
{
    if (s->initialized) { sbc_finish(&s->decoder); }
    s->initialized = sbc_init(&s->decoder, 0) == 0;
    if (!s->initialized) { return fail(s, "A2DP SBC decoder initialization failed"); }
    s->decoder.endian = SBC_LE;
    return true;
}

void listenai_avdtp_sink_reset(ListenaiAVDTPSink *s)
{
    if (s->initialized) { sbc_finish(&s->decoder); }
    memset(s, 0, sizeof(*s));
    decoder_reset(s);
}

ListenaiAVDTPSink *listenai_avdtp_sink_new(void)
{
    ListenaiAVDTPSink *s = g_new0(ListenaiAVDTPSink, 1);
    listenai_avdtp_sink_reset(s);
    return s;
}

void listenai_avdtp_sink_free(ListenaiAVDTPSink *s)
{
    if (!s) { return; }
    if (s->initialized) { sbc_finish(&s->decoder); }
    g_free(s);
}

static bool one_bit(unsigned v)
{
    return v && !(v & (v - 1));
}

static unsigned configuration(const uint8_t *p, size_t n, bool reconfigure,
                              uint8_t codec[4], uint8_t *category)
{
    bool transport = false, media = false;
    while (n) {
        *category = p[0];
        if (n < 2 || p[1] > n - 2) { return BAD_LENGTH; }
        unsigned len = p[1];
        if (p[0] == 1) {
            if (reconfigure) { return INVALID_CAPS; }
            if (transport || len) { return BAD_TRANSPORT; }
            transport = true;
        } else if (p[0] == 7) {
            if (media || len != 6) { return BAD_PAYLOAD; }
            if (p[2] || p[3] || !one_bit(p[4] >> 4) ||
                !one_bit(p[4] & 15) || !one_bit(p[5] >> 4) ||
                !one_bit(p[5] & 12) || !one_bit(p[5] & 3) ||
                p[6] < 2 || p[7] > 53 || p[6] > p[7]) {
                return UNSUPPORTED_CONFIG;
            }
            memcpy(codec, p + 4, 4);
            media = true;
        } else {
            return p[0] > 8 || !p[0] ? BAD_CATEGORY : UNSUPPORTED_CONFIG;
        }
        p += len + 2; n -= len + 2;
    }
    if (!media) { *category = 7; return UNSUPPORTED_CONFIG; }
    if (!transport && !reconfigure) { *category = 1; return BAD_TRANSPORT; }
    return 0;
}

size_t listenai_avdtp_sink_signal(ListenaiAVDTPSink *s, uint8_t label,
                                uint8_t signal, const uint8_t *p, size_t n,
                                uint8_t out[64])
{
    unsigned error = 0;
    uint8_t category = 0, codec[4];
    size_t length = 2;
    out[0] = (label & 15) << 4 | 2; /* response accept */
    out[1] = signal & 63;
    if (signal == DISCOVER) {
        if (n) { error = BAD_LENGTH; goto reject; }
        out[length++] = 4 | (s->state != IDLE ? 2 : 0);
        out[length++] = 8; /* audio, sink */
        return length;
    }
    if (signal > GET_ALL_CAPS || !signal) {
        out[0] = (label & 15) << 4 | 1; /* general reject */
        return 2;
    }
    if (!n) { error = BAD_LENGTH; goto reject; }
    if ((p[0] >> 2) != 1) { error = BAD_SEID; goto reject; }
    if (signal == SET_CONFIG || signal == RECONFIGURE) {
        if (signal == SET_CONFIG) {
            if (s->state != IDLE) { error = IN_USE; goto reject; }
            if (n < 2) { error = BAD_LENGTH; goto reject; }
            if (!(p[1] >> 2) || (p[1] >> 2) == 63) {
                error = BAD_PAYLOAD; goto reject;
            }
        } else if (s->state != OPEN) {
            error = s->state == IDLE ? NOT_IN_USE : BAD_STATE;
            goto reject;
        }
        unsigned offset = signal == SET_CONFIG ? 2 : 1;
        error = configuration(p + offset, n - offset, signal == RECONFIGURE,
                              codec, &category);
        if (error) { goto reject; }
        memcpy(s->codec, codec, 4);
        if (signal == SET_CONFIG) { s->state = CONFIGURED; }
        return length;
    }
    if (signal == START || signal == SUSPEND) {
        /* There is only one SEP. Never partially apply a multi-SEP command. */
        if (n != 1) { error = BAD_SEID; goto reject; }
    } else if (n != 1 && signal != SECURITY) {
        error = BAD_LENGTH; goto reject;
    }
    switch (signal) {
    case GET_CAPS:
    case GET_ALL_CAPS:
        memcpy(out + length, capabilities, sizeof(capabilities));
        return length + sizeof(capabilities);
    case GET_CONFIG:
        if (s->state == IDLE) { error = BAD_STATE; break; }
        memcpy(out + length, capabilities, sizeof(capabilities));
        memcpy(out + length + 6, s->codec, 4);
        return length + sizeof(capabilities);
    case OPEN_STREAM:
        if (s->state != CONFIGURED) { error = BAD_STATE; break; }
        s->state = OPENING;
        break;
    case START:
        if (s->state != OPEN || s->error) { error = BAD_STATE; break; }
        if (!decoder_reset(s)) { error = BAD_STATE; break; }
        s->state = STREAMING; s->seen = false; s->stream++;
        break;
    case SUSPEND:
        if (s->state != STREAMING) { error = BAD_STATE; break; }
        s->state = OPEN;
        break;
    case CLOSE_STREAM:
        if (s->state != OPEN && s->state != STREAMING) {
            error = BAD_STATE; break;
        }
        s->state = CLOSING;
        break;
    case ABORT:
        s->state = IDLE; s->seen = false;
        break;
    default:
        error = NOT_SUPPORTED;
    }
    if (!error) { return length; }
reject:
    out[0] = (label & 15) << 4 | 3;
    if (signal == SET_CONFIG || signal == RECONFIGURE) {
        out[length++] = category;
    } else if (signal == START || signal == SUSPEND) {
        out[length++] = n ? p[0] & 0xfc : 0;
    }
    out[length++] = error;
    return length;
}

bool listenai_avdtp_sink_transport(ListenaiAVDTPSink *s, bool connected)
{
    if (connected) {
        if (s->state != OPENING) { return false; }
        s->state = OPEN;
    } else {
        if (s->recording && s->state == STREAMING) {
            record_fail(s, "A2DP transport interrupted during recording");
        }
        s->state = IDLE; s->seen = false;
    }
    return true;
}

bool listenai_avdtp_sink_opening(ListenaiAVDTPSink *s)
{
    return s->state == OPENING;
}

/* The signaling channel advertises a basic transport MTU large enough for
 * every negotiated SBC frame. Fragmentation is not needed with bitpool <=53.
 * Unsupported media headers fail explicitly instead of becoming silent PCM. */
bool listenai_avdtp_sink_media(ListenaiAVDTPSink *s, const uint8_t *p,
                               size_t n, uint64_t at)
{
    if (s->error || !s->initialized) { return false; }
    if (s->state != STREAMING) { return fail(s, "A2DP media outside streaming state"); }
    if (n < 13 || (p[0] & 0xd0) != 0x80 || (p[1] & 0x80) ||
        (p[1] & 127) < 96) {
        return fail(s, "Unsupported A2DP RTP header");
    }
    unsigned offset = 12 + 4 * (p[0] & 15);
    if (p[0] & 0x20) {
        unsigned padding = p[n - 1];
        if (!padding || padding > n - 12) { return fail(s, "Invalid A2DP RTP padding"); }
        n -= padding;
    }
    if (n <= offset || (p[offset] & 0xf0) || !(p[offset] & 15)) {
        return fail(s, "Unsupported A2DP SBC media payload header");
    }
    uint16_t seq = lduw_be_p(p + 2);
    uint32_t timestamp = ldl_be_p(p + 4), ssrc = ldl_be_p(p + 8);
    bool transport_gap = s->seen &&
        (seq != (uint16_t)(s->sequence + 1) || ssrc != s->ssrc);
    bool timestamp_gap = s->seen && timestamp != s->timestamp;
    if (transport_gap || timestamp_gap) {
        if (transport_gap) { s->lost++; }
        if (timestamp_gap) { s->timestamp_anomalies++; }
        s->discontinuity[0] = (uint16_t)(s->sequence + 1);
        s->discontinuity[1] = seq;
        s->discontinuity[2] = s->timestamp;
        s->discontinuity[3] = timestamp;
        s->discontinuity[4] = s->ssrc;
        s->discontinuity[5] = ssrc;
        s->discontinuity_frames = p[offset] & 15;
        /* A timestamp discrepancy does not imply missing SBC samples.
         * Preserve both the wire metadata and continuous synthesis state. */
        if (transport_gap) {
            if (s->recording) { record_fail(s, "A2DP recording RTP discontinuity"); }
            if (!decoder_reset(s)) { return false; }
        }
    }
    unsigned count = p[offset++];
    if (s->recording && count > QUEUE - s->count) {
        record_fail(s, "A2DP PCM recording overflow");
    }
    for (unsigned i = 0; i < count; i++) {
        if (n - offset < 4) { return fail(s, "Truncated A2DP SBC frame"); }
        const uint8_t *frame = p + offset;
        unsigned frequency = frame[1] >> 6;
        unsigned blocks = (frame[1] >> 4) & 3;
        unsigned mode = (frame[1] >> 2) & 3;
        unsigned bands = frame[1] & 1;
        unsigned allocation = (frame[1] >> 1) & 1;
        if (frame[0] != 0x9c || s->codec[0] != ((0x80 >> frequency) | (8 >> mode)) ||
            s->codec[1] != ((0x80 >> blocks) | (8 >> bands) | (1 << allocation)) ||
            frame[2] < s->codec[2] || frame[2] > s->codec[3]) {
            return fail(s, "SBC frame differs from A2DP configuration");
        }
        ListenaiA2DPFrame decoded = { .at = at, .stream = s->stream,
                                     .timestamp = timestamp };
        size_t written = 0;
        ssize_t consumed = sbc_decode(&s->decoder, frame, n - offset,
                                     decoded.pcm, sizeof(decoded.pcm), &written);
        if (consumed <= 0 || !written || consumed > n - offset) {
            return fail(s, "Invalid A2DP SBC frame");
        }
        static const unsigned rates[] = { 16000, 32000, 44100, 48000 };
        decoded.rate = rates[frequency]; decoded.channels = mode ? 2 : 1;
        decoded.bytes = written;
        timestamp += written / (2 * decoded.channels);
        if (s->recording) {
            s->output[(s->head + s->count++) % QUEUE] = decoded;
        }
        s->frames++;
        offset += consumed;
    }
    if (offset != n) { return fail(s, "Trailing A2DP SBC media bytes"); }
    s->seen = true; s->sequence = seq; s->timestamp = timestamp;
    s->ssrc = ssrc; s->packets++;
    return true;
}

bool listenai_avdtp_sink_record(ListenaiAVDTPSink *s, bool enabled)
{
    if (enabled && s->record_error) {
        if (s->count) { return false; }
        s->record_error = NULL;
    }
    s->recording = enabled;
    return true;
}

const char *listenai_avdtp_sink_record_error(ListenaiAVDTPSink *s)
{
    return s->record_error;
}

bool listenai_avdtp_sink_read(ListenaiAVDTPSink *s, ListenaiA2DPFrame *frame)
{
    if (!s->count) { return false; }
    *frame = s->output[s->head]; s->head = (s->head + 1) % QUEUE; s->count--;
    return true;
}

const char *listenai_avdtp_sink_error(ListenaiAVDTPSink *s)
{
    return s->error;
}

char *listenai_avdtp_sink_status(ListenaiAVDTPSink *s)
{
    static const char *const states[] = { "idle", "configured", "opening",
                                         "open", "streaming", "closing" };
    return g_strdup_printf("{\"state\":\"%s\",\"stream\":%" PRIu64
                           ",\"packets\":%" PRIu64 ",\"frames\":%" PRIu64
                           ",\"lost\":%" PRIu64 ",\"timestamp_anomalies\":%" PRIu64
                           ",\"queued\":%u,\"recording\":%s,\"record_error\":\"%s\","
                           "\"discontinuity\":{\"expected_sequence\":%u,\"sequence\":%u,"
                           "\"expected_timestamp\":%u,\"timestamp\":%u,"
                           "\"expected_ssrc\":%u,\"ssrc\":%u,\"frames\":%u}}",
                           states[s->state], s->stream, s->packets,
                           s->frames, s->lost, s->timestamp_anomalies, s->count,
                           s->recording ? "true" : "false", s->record_error ? s->record_error : "",
                           s->discontinuity[0], s->discontinuity[1],
                           s->discontinuity[2], s->discontinuity[3],
                           s->discontinuity[4], s->discontinuity[5], s->discontinuity_frames);
}
