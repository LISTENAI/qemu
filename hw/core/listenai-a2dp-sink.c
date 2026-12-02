/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "hw/core/listenai-a2dp-sink.h"
#include "hw/core/listenai-avrcp.h"

#define SDU_MAX 2048
typedef struct SinkChannel {
    unsigned remote, psm, mtu, ident;
    bool incoming, outgoing, ready, media;
} SinkChannel;
struct ListenaiA2DPSink {
    void (*emit)(void *, unsigned, const uint8_t *, unsigned);
    void *opaque;
    ListenaiAVDTPSink *avdtp;
    ListenaiAVRCP *avrcp;
    SinkChannel channels[4];
    uint8_t rx[SDU_MAX + 4], signaling[1024];
    unsigned received, signal_size, signal_remaining, signal_label, signal_id, ident;
    const char *error;
    unsigned last_psm, last_cid, last_signal;
    uint64_t sdp_requests, security_rejections;
};

static void fail(ListenaiA2DPSink *s, const char *reason)
{
    if (!s->error) { s->error = reason; }
}

static void send_sdu(ListenaiA2DPSink *s, unsigned cid, const uint8_t *p, unsigned n)
{
    if (s->error) { return; }
    if (n > SDU_MAX) { fail(s, "A2DP transmit SDU overflow"); return; }
    for (unsigned i = 0; i < G_N_ELEMENTS(s->channels); i++) {
        if (s->channels[i].remote == cid && n > s->channels[i].mtu) {
            fail(s, "A2DP peer MTU exceeded"); return;
        }
    }
    uint8_t raw[SDU_MAX + 4];
    stw_le_p(raw, n); stw_le_p(raw + 2, cid); memcpy(raw + 4, p, n);
    for (unsigned i = 0; i < n + 4; i += 17) {
        s->emit(s->opaque, i ? 1 : 2, raw + i, MIN(17, n + 4 - i));
    }
}

static unsigned signal_l2cap(ListenaiA2DPSink *s, unsigned code, unsigned id,
                             const uint8_t *p, unsigned n)
{
    uint8_t out[SDU_MAX];
    if (n > sizeof(out) - 4) { fail(s, "A2DP signaling overflow"); return 0; }
    if (!id) { id = s->ident = s->ident % 255 + 1; }
    out[0] = code; out[1] = id; stw_le_p(out + 2, n); memcpy(out + 4, p, n);
    send_sdu(s, 1, out, n + 4);
    return id;
}

typedef struct Element { unsigned kind, size; const uint8_t *value, *end; } Element;
static bool element(const uint8_t *p, const uint8_t *end, Element *e)
{
    if (p == end) { return false; }
    unsigned size = *p & 7;
    e->kind = *p++ >> 3;
    if (size <= 4) { e->size = e->kind ? 1u << size : 0; }
    else {
        unsigned bytes = 1u << (size - 5);
        if (end - p < bytes) { return false; }
        uint32_t n = 0;
        for (unsigned i = 0; i < bytes; i++) { n = n * 256 + *p++; }
        e->size = n;
    }
    if (e->size > end - p) { return false; }
    e->value = p; e->end = p + e->size;
    return true;
}

static bool uuid_matches(const Element *e, unsigned record)
{
    if (e->kind != 3 || (e->size != 2 && e->size != 4 && e->size != 16)) { return false; }
    const uint8_t *p = e->value;
    unsigned uuid;
    if (e->size == 2) { uuid = lduw_be_p(p); }
    else {
        if (p[0] || p[1]) { return false; }
        if (e->size == 16 && memcmp(p + 4,
            (uint8_t[]){0, 0, 0x10, 0, 0x80, 0, 0, 0x80, 0x5f, 0x9b, 0x34, 0xfb}, 12)) {
            return false;
        }
        uuid = lduw_be_p(p + 2);
    }
    return uuid == 0x1002 || uuid == 0x0100 ||
           (record == 0 ? (uuid == 0x110b || uuid == 0x110d || uuid == 0x0019) :
            uuid == 0x110e || uuid == 0x0017 || uuid == (record == 1 ? 0x110c : 0x110f));
}

static bool attribute_selected(const Element *list, unsigned id, bool *valid)
{
    bool selected = false;
    const uint8_t *p = list->value;
    if (list->kind != 6 || !list->size) { *valid = false; return false; }
    while (p < list->end) {
        Element e;
        if (!element(p, list->end, &e) || e.kind != 1 || (e.size != 2 && e.size != 4)) {
            *valid = false; return false;
        }
        unsigned low = lduw_be_p(e.value), high = e.size == 2 ? low : lduw_be_p(e.value + 2);
        if (low > high) { *valid = false; return false; }
        selected |= id >= low && id <= high;
        p = e.end;
    }
    return selected;
}

static void sdp_error(ListenaiA2DPSink *s, unsigned cid, const uint8_t *request, unsigned error)
{
    uint8_t out[7] = {1, request[1], request[2], 0, 2, 0, error};
    send_sdu(s, cid, out, sizeof(out));
}

static void sdp(ListenaiA2DPSink *s, SinkChannel *c, const uint8_t *p, unsigned n)
{
    s->sdp_requests++;
    if (n < 5) { fail(s, "Truncated SDP header"); return; }
    if (lduw_be_p(p + 3) != n - 5) { sdp_error(s, c->remote, p, 4); return; }
    const uint8_t *pos = p + 5, *end = p + n;
    unsigned records = 7;
    if (p[0] == 2 || p[0] == 6) {
        Element pattern;
        if (!element(pos, end, &pattern) || pattern.kind != 6 || !pattern.size) { goto syntax; }
        pos = pattern.end;
        const uint8_t *item = pattern.value;
        unsigned count = 0;
        while (item < pattern.end) {
            Element uuid;
            if (!element(item, pattern.end, &uuid) || uuid.kind != 3 ||
                (uuid.size != 2 && uuid.size != 4 && uuid.size != 16) || ++count > 12) { goto syntax; }
            for (unsigned r = 0; r < 3; r++) {
                if (!uuid_matches(&uuid, r)) { records &= ~(1u << r); }
            }
            item = uuid.end;
        }
    } else if (p[0] == 4) {
        if (end - pos < 4) { goto syntax; }
        unsigned handle = ldl_be_p(pos);
        if (handle < 0x10001 || handle > 0x10003) { sdp_error(s, c->remote, p, 2); return; }
        records = 1u << (handle - 0x10001); pos += 4;
    } else { goto syntax; }
    if (end - pos < 3) { goto syntax; }
    unsigned maximum = lduw_be_p(pos); pos += 2;
    if (p[0] == 2) {
        if (!maximum || pos == end) { goto syntax; }
        uint32_t hash = 2166136261u;
        for (const uint8_t *i = p + 5; i < pos; i++) { hash = (hash ^ *i) * 16777619u; }
        unsigned offset = 0;
        if (*pos) {
            if (*pos != 6 || end - pos != 7 || ldl_be_p(pos + 3) != hash) {
                sdp_error(s, c->remote, p, 5); return;
            }
            offset = lduw_be_p(pos + 1);
        } else if (end - pos != 1) { goto syntax; }
        unsigned handles[3], total = 0;
        for (unsigned r = 0; r < 3; r++) { if (records & (1u << r)) { handles[total++] = 0x10001 + r; } }
        if (offset && offset >= total) { sdp_error(s, c->remote, p, 5); return; }
        unsigned count = MIN(total - offset, maximum);
        bool more = offset + count < total;
        uint8_t out[28] = {3, p[1], p[2], 0, 0};
        stw_be_p(out + 3, 5 + count * 4 + (more ? 6 : 0));
        stw_be_p(out + 5, total); stw_be_p(out + 7, count);
        for (unsigned i = 0; i < count; i++) { stl_be_p(out + 9 + i * 4, handles[offset + i]); }
        unsigned tail = 9 + count * 4;
        out[tail] = more ? 6 : 0;
        if (more) { stw_be_p(out + tail + 1, offset + count); stl_be_p(out + tail + 3, hash); }
        send_sdu(s, c->remote, out, tail + 1 + (more ? 6 : 0));
        return;
    }
    Element attributes;
    if (maximum < 7 || !element(pos, end, &attributes)) { goto syntax; }
    pos = attributes.end;
    bool valid = true;
    attribute_selected(&attributes, 0, &valid);
    if (!valid || pos == end) { goto syntax; }
    /* Token binds the byte offset to the complete query, not the transaction
     * ID. It cannot resume a different attribute list or service search. */
    uint32_t hash = 2166136261u;
    hash = (hash ^ p[0]) * 16777619u;
    for (const uint8_t *i = p + 5; i < pos; i++) { hash = (hash ^ *i) * 16777619u; }
    unsigned offset = 0;
    if (*pos) {
        if (*pos != 6 || end - pos != 7 || ldl_be_p(pos + 3) != hash) {
            sdp_error(s, c->remote, p, 5); return;
        }
        offset = lduw_be_p(pos + 1);
    } else if (end - pos != 1) { goto syntax; }
    static const struct { unsigned id, size; uint8_t value[32]; } values[] = {
        {0x0000, 5, {0x0a, 0, 1, 0, 1}},
        {0x0001, 5, {0x35, 3, 0x19, 0x11, 0x0b}},
        {0x0004, 18, {0x35, 16, 0x35, 6, 0x19, 1, 0, 0x09, 0, 0x19,
                               0x35, 6, 0x19, 0, 0x19, 0x09, 1, 3}},
        {0x0005, 5, {0x35, 3, 0x19, 0x10, 2}},
        {0x0009, 10, {0x35, 8, 0x35, 6, 0x19, 0x11, 0x0d, 0x09, 1, 3}},
        {0x0100, 18, {0x25, 16, 'L','i','s','e','m',' ','A','u','d','i','o',' ','S','i','n','k'}},
        {0x0311, 3, {0x09, 0, 1}},
    };
    uint8_t data[512], out[SDU_MAX];
    unsigned length = 3;
    for (unsigned r = 0; r < 3; r++) {
        if (!(records & (1u << r))) { continue; }
        unsigned start = length;
        if (p[0] == 6) { length += 3; }
        for (unsigned i = 0; i < G_N_ELEMENTS(values); i++) {
            if (!attribute_selected(&attributes, values[i].id, &valid)) { continue; }
            uint8_t value[32]; unsigned size = values[i].size;
            memcpy(value, values[i].value, size);
            if (r) {
                switch (values[i].id) {
                case 0: value[4] += r; break;
                case 1:
                    value[4] = r == 1 ? 0x0c : 0x0e;
                    if (r == 2) { value[1] = 6; memcpy(value + 5, (uint8_t[]){0x19,0x11,0x0f}, 3); size = 8; }
                    break;
                case 4: value[9] = value[14] = 0x17; value[17] = 4; break;
                case 9: value[6] = 0x0e; value[9] = 4; break;
                case 0x100:
                    memcpy(value, (uint8_t[]){0x25,12,'L','i','s','e','m',' ','R','e','m','o','t','e'}, 14);
                    size = 14; break;
                case 0x311: value[2] = r == 1 ? 2 : 1; break;
                }
            }
            assert(length + 3 + size <= sizeof(data));
            data[length++] = 9; stw_be_p(data + length, values[i].id); length += 2;
            memcpy(data + length, value, size); length += size;
        }
        if (p[0] == 6) { data[start] = 0x36; stw_be_p(data + start + 1, length - start - 3); }
    }
    data[0] = 0x36; stw_be_p(data + 1, length - 3);
    if (offset >= length && offset) { sdp_error(s, c->remote, p, 5); return; }
    unsigned bytes = MIN(length - offset, MIN(maximum, c->mtu - 14));
    bool more = offset + bytes < length;
    out[0] = p[0] + 1; out[1] = p[1]; out[2] = p[2];
    stw_be_p(out + 3, 3 + bytes + (more ? 6 : 0));
    stw_be_p(out + 5, bytes); memcpy(out + 7, data + offset, bytes);
    out[7 + bytes] = more ? 6 : 0;
    if (more) {
        stw_be_p(out + 8 + bytes, offset + bytes); stl_be_p(out + 10 + bytes, hash);
    }
    send_sdu(s, c->remote, out, 8 + bytes + (more ? 6 : 0));
    return;
syntax:
    sdp_error(s, c->remote, p, 3);
}

static void signaling(ListenaiA2DPSink *s, const uint8_t *p, unsigned n, bool secure)
{
    while (n && !s->error) {
        if (n < 4 || !p[1] || lduw_le_p(p + 2) > n - 4) { goto invalid; }
        unsigned code = p[0], id = p[1], length = lduw_le_p(p + 2);
        s->last_signal = code;
        p += 4; n -= 4;
        uint8_t out[24] = {0};
        if (code == 2) {
            if (length != 4 || lduw_le_p(p + 2) < 0x40) { goto invalid; }
            unsigned psm = lduw_le_p(p), remote = lduw_le_p(p + 2);
            unsigned slot = 4, result = (psm == 1 || psm == 0x19 || psm == 0x17) ? 0 : 2;
            s->last_psm = psm;
            if (!result && psm != 1 && !secure) { result = 3; s->security_rejections++; }
            bool has_signal = false, has_media = false;
            for (unsigned i = 0; i < 4; i++) {
                SinkChannel *c = &s->channels[i];
                if (c->remote == remote || (psm == 0x17 && c->remote && c->psm == psm)) { result = 4; }
                if (!c->remote && slot == 4) { slot = i; }
                if (c->remote && c->psm == 0x19) {
                    has_signal |= !c->media; has_media |= c->media;
                }
            }
            if (slot == 4 || (psm == 0x19 && has_signal &&
                (has_media || !listenai_avdtp_sink_opening(s->avdtp)))) { result = 4; }
            stw_le_p(out, result ? 0 : 0x40 + slot); stw_le_p(out + 2, remote);
            stw_le_p(out + 4, result); signal_l2cap(s, 3, id, out, 8);
            if (!result) {
                SinkChannel *c = &s->channels[slot];
                *c = (SinkChannel){ .remote = remote, .psm = psm, .mtu = 672,
                                    .media = psm == 0x19 && has_signal };
                stw_le_p(out, remote); stw_le_p(out + 2, 0);
                memcpy(out + 4, (uint8_t[]){1, 2, 0, 8}, 4); /* local MTU 2048 */
                c->ident = signal_l2cap(s, 4, 0, out, 8);
            }
        } else if (code == 4 || code == 5 || code == 6) {
            if (length < (code == 5 ? 6 : 4)) { goto invalid; }
            unsigned local = lduw_le_p(p);
            if (local < 0x40 || local >= 0x44) { goto invalid; }
            SinkChannel *c = &s->channels[local - 0x40];
            if (!c->remote) { goto invalid; }
            if (code == 6) {
                if (length != 4 || lduw_le_p(p + 2) != c->remote) { goto invalid; }
                signal_l2cap(s, 7, id, p, 4);
                if (c->psm == 0x19) { listenai_avdtp_sink_transport(s->avdtp, false); }
                if (c->psm == 0x17) { listenai_avrcp_reset(s->avrcp); }
                memset(c, 0, sizeof(*c));
            } else {
                if (lduw_le_p(p + 2)) { goto invalid; }
                if (code == 4) {
                    unsigned pos = 4, mtu = 672, result = 0;
                    while (pos < length) {
                        if (length - pos < 2 || p[pos + 1] > length - pos - 2) { goto invalid; }
                        if ((p[pos] & 127) == 1) {
                            if (p[pos + 1] != 2 || lduw_le_p(p + pos + 2) < 48) { goto invalid; }
                            mtu = lduw_le_p(p + pos + 2);
                        } else if (!(p[pos] & 128)) { result = 2; }
                        pos += p[pos + 1] + 2;
                    }
                    stw_le_p(out, c->remote); stw_le_p(out + 4, result);
                    signal_l2cap(s, 5, id, out, 6);
                    if (!result) { c->mtu = mtu; c->incoming = true; }
                } else {
                    if (id != c->ident || lduw_le_p(p + 4)) { goto invalid; }
                    c->outgoing = true; c->ident = 0;
                }
                if (c->incoming && c->outgoing && !c->ready) {
                    c->ready = true;
                    if (c->media && !listenai_avdtp_sink_transport(s->avdtp, true)) { goto invalid; }
                }
            }
        } else if (code == 10) {
            if (length != 2) { goto invalid; }
            unsigned kind = lduw_le_p(p), extra = kind == 2 ? 4 : kind == 3 ? 8 : 0;
            stw_le_p(out, kind); stw_le_p(out + 2, extra ? 0 : 1);
            if (kind == 3) { out[4] = 2; }
            signal_l2cap(s, 11, id, out, 4 + extra);
        } else if (code == 8) { signal_l2cap(s, 9, id, p, length); }
        else if (code != 11) { signal_l2cap(s, 1, id, (uint8_t[]){0, 0}, 2); }
        p += length; n -= length;
    }
    return;
invalid:
    fail(s, "Invalid A2DP L2CAP signaling");
}

static void avdtp(ListenaiA2DPSink *s, SinkChannel *c, const uint8_t *p, unsigned n)
{
    if (!n || (p[0] & 3)) { fail(s, "Unexpected AVDTP signaling response"); return; }
    unsigned type = (p[0] >> 2) & 3, label = p[0] >> 4, offset;
    if (type == 0 || type == 1) {
        offset = type == 0 ? 2 : 3;
        if (n < offset || s->signal_remaining || (type == 1 && p[1] < 2)) { goto invalid; }
        s->signal_id = p[offset - 1] & 63; s->signal_label = label;
        s->signal_size = 0; s->signal_remaining = type == 1 ? p[1] - 1 : 0;
    } else {
        offset = 1;
        if (!s->signal_remaining || s->signal_label != label ||
            (type == 3) != (s->signal_remaining == 1)) { goto invalid; }
        s->signal_remaining--;
    }
    if (n - offset > sizeof(s->signaling) - s->signal_size) { goto invalid; }
    memcpy(s->signaling + s->signal_size, p + offset, n - offset);
    s->signal_size += n - offset;
    if (!s->signal_remaining) {
        uint8_t out[64];
        unsigned bytes = listenai_avdtp_sink_signal(s->avdtp, label, s->signal_id,
                                                   s->signaling, s->signal_size, out);
        send_sdu(s, c->remote, out, bytes);
        s->signal_size = 0;
    }
    return;
invalid:
    fail(s, "Invalid or oversized AVDTP signaling fragment");
}

void listenai_a2dp_sink_receive(ListenaiA2DPSink *s, unsigned llid,
                               const uint8_t *p, unsigned n, uint64_t at, bool secure)
{
    if (s->error) { return; }
    if (!n || (llid == 2 && s->received) || (llid == 1 && !s->received) ||
        (llid != 1 && llid != 2) || n > sizeof(s->rx) - s->received) {
        fail(s, "Invalid A2DP L2CAP fragment"); return;
    }
    memcpy(s->rx + s->received, p, n); s->received += n;
    if (s->received < 4) { return; }
    unsigned length = lduw_le_p(s->rx), cid = lduw_le_p(s->rx + 2);
    if (length > SDU_MAX || s->received > length + 4) {
        fail(s, "Invalid A2DP L2CAP SDU length"); return;
    }
    if (s->received < length + 4) { return; }
    s->received = 0; s->last_cid = cid;
    if (cid == 1) { signaling(s, s->rx + 4, length, secure); return; }
    if (cid < 0x40 || cid >= 0x44 || !s->channels[cid - 0x40].ready) {
        fail(s, "Unknown or unconfigured A2DP channel"); return;
    }
    SinkChannel *c = &s->channels[cid - 0x40];
    if (c->psm != 1 && !secure) { fail(s, "Unsecured media or remote-control payload"); return; }
    if (c->psm == 1) { sdp(s, c, s->rx + 4, length); }
    else if (c->psm == 0x17) { listenai_avrcp_receive(s->avrcp, s->rx + 4, length); }
    else if (!c->media) { avdtp(s, c, s->rx + 4, length); }
    else { listenai_avdtp_sink_media(s->avdtp, s->rx + 4, length, at); }
}

static void avrcp_emit(void *opaque, const uint8_t *p, unsigned n)
{
    ListenaiA2DPSink *s = opaque;
    for (unsigned i = 0; i < G_N_ELEMENTS(s->channels); i++) {
        SinkChannel *c = &s->channels[i];
        if (c->ready && c->psm == 0x17) { send_sdu(s, c->remote, p, n); return; }
    }
    fail(s, "AVRCP control channel is not ready");
}
bool listenai_a2dp_sink_remote_ready(ListenaiA2DPSink *s)
{
    for (unsigned i = 0; i < G_N_ELEMENTS(s->channels); i++) {
        if (s->channels[i].ready && s->channels[i].psm == 0x17) { return true; }
    }
    return false;
}
ListenaiAVRCP *listenai_a2dp_sink_remote(ListenaiA2DPSink *s) { return s->avrcp; }

ListenaiA2DPSink *listenai_a2dp_sink_new(void (*emit)(void *, unsigned,
                                        const uint8_t *, unsigned), void *opaque)
{
    ListenaiA2DPSink *s = g_new0(ListenaiA2DPSink, 1);
    s->emit = emit; s->opaque = opaque; s->avdtp = listenai_avdtp_sink_new();
    s->avrcp = listenai_avrcp_new(avrcp_emit, s);
    return s;
}
void listenai_a2dp_sink_reset(ListenaiA2DPSink *s)
{
    s->last_psm = s->last_cid = s->last_signal = 0; s->sdp_requests = s->security_rejections = 0;
    s->error = NULL; s->received = s->signal_size = s->signal_remaining = s->ident = 0;
    memset(s->channels, 0, sizeof(s->channels));
    listenai_avdtp_sink_reset(s->avdtp);
    listenai_avrcp_reset(s->avrcp);
}
void listenai_a2dp_sink_free(ListenaiA2DPSink *s)
{
    if (s) { listenai_avdtp_sink_free(s->avdtp); listenai_avrcp_free(s->avrcp); g_free(s); }
}
const char *listenai_a2dp_sink_error(ListenaiA2DPSink *s)
{
    if (s->error) { return s->error; }
    const char *error = listenai_avrcp_error(s->avrcp);
    return error ? error : listenai_avdtp_sink_error(s->avdtp);
}
ListenaiAVDTPSink *listenai_a2dp_sink_media(ListenaiA2DPSink *s) { return s->avdtp; }

char *listenai_a2dp_sink_services(ListenaiA2DPSink *s)
{
    GString *out = g_string_new(NULL);
    g_string_append_printf(out, "{\"last_cid\":%u,\"last_signal\":%u,\"last_psm\":%u,\"sdp_requests\":%" PRIu64
        ",\"security_rejections\":%" PRIu64 ",\"channels\":[", s->last_cid, s->last_signal, s->last_psm, s->sdp_requests, s->security_rejections);
    unsigned count = 0;
    for (unsigned i = 0; i < G_N_ELEMENTS(s->channels); i++) {
        SinkChannel *c = &s->channels[i];
        if (!c->remote) { continue; }
        g_string_append_printf(out, "%s{\"local\":%u,\"remote\":%u,\"psm\":%u,\"ready\":%s}",
            count++ ? "," : "", 0x40 + i, c->remote, c->psm, c->ready ? "true" : "false");
    }
    g_string_append(out, "]}"); return g_string_free(out, false);
}
