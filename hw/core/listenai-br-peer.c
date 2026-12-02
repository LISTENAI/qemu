/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "qemu/bswap.h"
#include "qobject/qjson.h"
#include "qobject/qbool.h"
#include "qobject/qdict.h"
#include "hw/core/listenai-br-peer.h"
#include "hw/core/listenai-br-pairing.h"
#include "hw/core/listenai-br-crypto.h"
#include "hw/core/listenai-hfp-ag.h"
#include "hw/core/listenai-hfp-audio.h"
#include "hw/core/listenai-a2dp-sink.h"

static void free_object(QObject *obj) { qobject_unref(obj); }
G_DEFINE_AUTOPTR_CLEANUP_FUNC(QObject, free_object)

#define QUEUE 128
#define LINK_TIMEOUT 10000000ULL /* Half microseconds: five seconds. */
typedef struct Message {
    uint8_t llid, length, data[17];
} Message;

struct ListenaiBRPeer {
    bool (*receive)(void *, const ListenaiBRPacket *);
    void *opaque;
    int64_t *epoch;
    QEMUTimer *air_timer, *timeout;
    ListenaiBRPacket air;
    ListenaiBRPairing pairing;
    ListenaiHFPAG *hfp;
    ListenaiHFPAudio *audio;
    ListenaiA2DPSink *sink;
    bool peripheral;
    unsigned lt;
    uint64_t inquiry_after;
    int64_t clock_offset;
    uint8_t esco[16];
    bool esco_pending, esco_proposed, audio_ready;
    bool audio_initial, audio_removing;
    unsigned audio_lt;
    uint64_t audio_origin, audio_period, received_period;
    uint64_t audio_retry_at;
    uint8_t audio_payload[60];
    bool audio_ack, audio_acked, audio_retry;
    bool audio_started, received_audio;
    uint8_t local[6], remote[6], seq, ack, last_seq;
    uint8_t bond_key[16], bond_local[6], bond_remote[6];
    bool bonded, reuse_bond, disconnecting;
    bool active, paged, outstanding, last_valid, setup, polled;
    unsigned head, count, phase;
    Message queue[QUEUE], waiting;
    uint64_t generation, sent, received, filtered, crc_errors;
    uint64_t lmp_received, lmp_queued;
    unsigned lmp_rx_opcode, lmp_tx_opcode, challenges, responses;
    const char *error;
};

static uint64_t now(ListenaiBRPeer *s)
{
    return (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - *s->epoch) / 500;
}

static void fail(ListenaiBRPeer *s, const char *reason)
{
    s->error = reason;
    s->active = s->audio_ready = false;
    s->count = 0;
    s->outstanding = false;
    timer_del(s->air_timer);
    timer_del(s->timeout);
    listenai_br_pairing_clear(&s->pairing);
    if (s->sink) { listenai_avrcp_cancel(listenai_a2dp_sink_remote(s->sink)); }
}

static void expired(void *opaque)
{
    fail(opaque, "BR link supervision timed out");
}

static void enqueue(ListenaiBRPeer *s, unsigned llid, const uint8_t *p, unsigned n)
{
    if (!s->active) { return; }
    if (!n || n > 17 || s->count == QUEUE) {
        fail(s, "BR transmit queue overflow");
        return;
    }
    Message *m = &s->queue[(s->head + s->count++) % QUEUE];
    m->llid = llid;
    m->length = n;
    memcpy(m->data, p, n);
}

static void profile_emit(void *opaque, unsigned llid, const uint8_t *p, unsigned n)
{
    enqueue(opaque, llid, p, n);
}

static void lmp(void *opaque, const uint8_t *p, unsigned n)
{
    ListenaiBRPeer *s = opaque;
    if (n && s->active) {
        s->lmp_queued++;
        s->lmp_tx_opcode = p[0] >> 1;
    }
    enqueue(s, 3, p, n);
}

static uint64_t features(bool sink)
{
    /* Encryption, CVSD, power control, EV3, extended features,
     * EDR eSCO 2M, SSP and encapsulated PDU. No AES/P-256/EDR ACL. */
    return (sink ? 3 : 0) | (1ULL << 2) | (1ULL << 16) |
           (1ULL << 19) | (1ULL << 31) | (1ULL << 45) |
           (1ULL << 51) | (1ULL << 52) | (1ULL << 63);
}

static const uint8_t *central_address(ListenaiBRPeer *s)
{
    return s->peripheral ? s->remote : s->local;
}

static uint32_t cipher_clock(ListenaiBRPeer *s, uint64_t at)
{
    return ((int64_t)(at / 625) + s->clock_offset) & 0xfffffff;
}

static void encrypt_packet(ListenaiBRPeer *s, ListenaiBRPacket *p, uint64_t at);

static void audio_packet(ListenaiBRPeer *s, uint64_t at)
{
    ListenaiBRPacket *p = &s->air;
    *p = (ListenaiBRPacket){ .channel = 21, .crc_valid = true,
        .header = (6 << 3) | s->audio_lt | (s->audio_ack << 8) |
                  ((s->audio_period & 1) << 9),
        .synchronous = 2, .rate = 2, .length = 60 };
    memcpy(p->address, s->local, 6);
    memcpy(p->payload, s->audio_payload, sizeof(s->audio_payload));
    encrypt_packet(s, p, at);
}

static void input(void *opaque)
{
    ListenaiBRPeer *s = opaque;
    if (!s->active) { return; }
    if (s->air.synchronous) {
        /* Re-encrypt retries at their own native clock, retaining the
         * original payload and the ACK derived from actual reception. */
        audio_packet(s, now(s));
    }
    if (s->receive(s->opaque, &s->air)) {
        s->sent++;
        if (!s->air.synchronous && s->outstanding && s->waiting.llid == 3 &&
            s->air.header != LISTENAI_BR_ID &&
            ((s->air.header >> 3) & 15) != 2) {
            listenai_br_pairing_sent(&s->pairing, s->waiting.data,
                                     s->waiting.length);
            if (s->pairing.encrypted && s->pairing.authenticated) {
                memcpy(s->bond_key, s->pairing.link_key, 16);
                memcpy(s->bond_local, s->local, 6); memcpy(s->bond_remote, s->remote, 6);
                s->bonded = true;
            }
        }
    } else { s->filtered++; }
    if (s->air.synchronous && s->audio_retry) {
        s->audio_retry = false;
        timer_mod(s->air_timer, *s->epoch + s->audio_retry_at * 500);
    }
}

static void schedule(ListenaiBRPeer *s, uint64_t at)
{
    timer_mod(s->air_timer, *s->epoch + at * 500);
}

static void encrypt_packet(ListenaiBRPeer *s, ListenaiBRPacket *p, uint64_t at)
{
    if (!p->length || !s->pairing.enc_tx) { return; }
    uint8_t stream[sizeof(p->wire)];
    unsigned prefix = p->synchronous ? 0 : 1;
    if (prefix) { p->wire[0] = p->payload_header; }
    memcpy(p->wire + prefix, p->payload, p->length);
    stw_le_p(p->wire + prefix + p->length,
             listenai_br_crc(central_address(s)[3], p->wire, p->length + prefix));
    p->wire_length = p->length + prefix + 2;
    listenai_br_e0(s->pairing.session_key, central_address(s), s->peripheral ? cipher_clock(s, at) : (at - s->phase) / 625,
                   stream, p->wire_length);
    for (unsigned i = 0; i < p->wire_length; i++) { p->wire[i] ^= stream[i]; }
    memset(p->payload, 0, sizeof(p->payload));
    p->payload_header = 0;
}

void listenai_br_peer_window(ListenaiBRPeer *s, unsigned format,
                             unsigned synchronous, unsigned lt,
                             const uint8_t address[6], uint64_t start, uint64_t end)
{
    if (!s || !s->active || s->peripheral || timer_pending(s->air_timer)) { return; }
    uint64_t at = MAX(now(s), start) + 10;
    ListenaiBRPacket p = { .channel = 21, .crc_valid = true };
    memcpy(p.address, address, 6);
    if (synchronous) {
        if (synchronous != 2 || !s->audio_ready || lt != s->audio_lt ||
            memcmp(address, s->local, 6)) { return; }
        at = ((at - s->phase + 14999) / 15000) * 15000 + s->phase;
        if (at + 800 >= end) { return; }
        if (!s->audio_started) {
            s->audio_started = true; s->audio_origin = at; s->audio_period = UINT64_MAX;
        }
        uint64_t period = (at - s->audio_origin) / 15000;
        if (period == s->audio_period) { return; }
        s->audio_period = period;
        /* The first packet retains the preceding window's receive ACK;
         * a new eSCO link begins with NAK (Core Vol 2 B 7.6.1). */
        s->audio_ack = s->received_audio && s->received_period + 1 == period;
        s->audio_acked = false;
        s->audio_retry_at = at + 2500;
        s->audio_retry = s->audio_retry_at + 1250 < end;
        p.header = (6 << 3) | lt | (s->audio_ack << 8) | ((period & 1) << 9);
        p.synchronous = 2; p.rate = 2; p.length = 60;
        if (!listenai_hfp_audio_encode(s->audio, p.payload)) {
            fail(s, listenai_hfp_audio_error(s->audio)); return;
        }
        memcpy(s->audio_payload, p.payload, sizeof(s->audio_payload));
        encrypt_packet(s, &p, at);
    } else if (format == 5 && !s->paged && !memcmp(address, s->remote, 6)) {
        p.header = LISTENAI_BR_ID;
        s->phase = at % 2500;
    } else if (format == 3 && s->paged && !memcmp(address, s->local, 6)) {
        at = ((at - s->phase + 1249) / 1250) * 1250 + s->phase;
        if (at + 1250 >= end) { return; }
        if (s->polled && !s->outstanding && s->count) {
            s->waiting = s->queue[s->head];
            s->head = (s->head + 1) % QUEUE;
            s->count--;
            s->outstanding = true;
        }
        s->polled = true;
        p.header = (s->outstanding ? 0x98 : 0x88) | lt |
                   (s->seq << 9) | (s->ack << 8);
        if (s->outstanding) {
            p.length = s->waiting.length;
            p.payload_header = p.length * 8 + 4 + s->waiting.llid;
            memcpy(p.payload, s->waiting.data, p.length);
            encrypt_packet(s, &p, at);
        }
    } else { return; }
    if (at >= end) { return; }
    s->air = p;
    schedule(s, at);
}

static bool audio_request_supported(unsigned codec, const uint8_t p[16]);

static void negotiate_audio(ListenaiBRPeer *s)
{
    unsigned codec = listenai_hfp_ag_codec(s->hfp);
    /* A legacy narrowband HF does not send AT+BCS and therefore has no
     * codec-confirmation callback that initiates its synchronous link.
     * The AG initiates the ordinary LMP eSCO request after SLC completion. */
    if (codec == 1 && !s->audio_initial && !s->esco_pending &&
        !s->esco_proposed && !s->audio_ready) {
        memset(s->esco, 0, sizeof(s->esco));
        s->esco[0] = 254;
        s->esco[1] = 12;
        s->esco_pending = true;
    }
    if (!s->esco_pending || !codec) { return; }
    /* The HF may request eSCO before its AT+BCS confirmation arrives.
     * Validate the retained request once the HFP codec is known. A zero
     * interval marks our own request, not a received proposal. */
    if (s->esco[6] && !audio_request_supported(codec, s->esco)) {
        lmp(s, (uint8_t[]){254 | (s->esco[0] & 1), 2, 127, 12, 0x20}, 5);
        s->esco_pending = false;
        return;
    }
    if (!listenai_hfp_audio_codec(s->audio, codec)) {
        fail(s, listenai_hfp_audio_error(s->audio)); return;
    }
    uint8_t *p = s->esco;
    p[2] = 1; p[3] = 2; p[4] = p[5] = 0; p[6] = 12; p[7] = 2;
    p[8] = p[9] = 0x26;
    stw_le_p(p + 10, 60); stw_le_p(p + 12, 60);
    p[14] = codec == 1 ? 2 : 3; p[15] = 0;
    lmp(s, p, 16);
    s->audio_initial = true;
    s->audio_lt = 2; s->esco_pending = false; s->esco_proposed = true;
}

static void end_audio(ListenaiBRPeer *s)
{
    s->audio_ready = s->audio_removing = false;
    s->audio_started = s->received_audio = false;
    s->audio_retry = s->audio_ack = s->audio_acked = false;
    s->esco_pending = s->esco_proposed = false;
    if (s->air.synchronous) { timer_del(s->air_timer); }
    listenai_hfp_audio_end(s->audio);
}

static bool audio_request_supported(unsigned codec, const uint8_t p[16])
{
    return (codec == 1 || codec == 2) && p[6] &&
        lduw_le_p(p + 10) == 5u * p[6] &&
        lduw_le_p(p + 12) == 5u * p[6] &&
        p[14] == (codec == 1 ? 2 : 3);
}

static void receive_lmp(ListenaiBRPeer *s, const uint8_t *p, unsigned n)
{
    if (!n) { return; }
    unsigned op = p[0] >> 1, tid = p[0] & 1;
    s->lmp_received++;
    s->lmp_rx_opcode = op;
    s->challenges += op == 11;
    s->responses += op == 12;
    uint8_t response[17];
    int handled = listenai_br_pairing_receive(&s->pairing, p, n);
    if (handled < 0) { fail(s, s->pairing.error); return; }
    if (handled) {
        if (s->pairing.encrypted && s->pairing.authenticated) {
            memcpy(s->bond_key, s->pairing.link_key, 16);
            memcpy(s->bond_local, s->local, 6); memcpy(s->bond_remote, s->remote, 6);
            s->bonded = true;
            if (!s->peripheral) { listenai_hfp_ag_start(s->hfp); }
        }
        return;
    }
    switch (op) {
    case 1: { /* LMP_name_req: bounded fragments of the peer's own name. */
        static const char name[] = "Lisem Audio Sink";
        if (!s->peripheral || n != 2 || p[1] >= sizeof(name) - 1) { goto invalid; }
        memset(response, 0, 17); response[0] = 4 | tid;
        response[1] = p[1]; response[2] = sizeof(name) - 1;
        memcpy(response + 3, name + p[1], MIN(14, sizeof(name) - 1 - p[1]));
        lmp(s, response, 17); break;
    }
    case 51:
        if (!s->peripheral || n != 1) { goto invalid; }
        lmp(s, (uint8_t[]){6 | tid, 51}, 2);
        break;
    case 39:
        if (n != 9) { goto invalid; }
        response[0] = 80 | tid;
        stq_le_p(response + 1, features(s->peripheral));
        lmp(s, response, 9);
        break;
    case 40:
        if (n != 9) { goto invalid; }
        if (s->peripheral) { break; }
        /* Extended features page 1: SSP host, no SC host claim. */
        lmp(s, (uint8_t[]){ 254, 3, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0 }, 12);
        break;
    case 127:
        if (n < 2) { goto invalid; }
        if (p[1] == 12) {
            if (s->peripheral) {
                lmp(s, (uint8_t[]){254 | tid, 2, 127, 12, 0x1a}, 5); break;
            }
            if (n != 16 || !s->pairing.encrypted || s->esco_pending ||
                s->audio_ready || s->audio_removing) { goto invalid; }
            unsigned codec = listenai_hfp_ag_codec(s->hfp);
            /* Core Vol 2 C 4.6.2.5: bandwidth and air mode cannot be
             * counter-proposed. Only the supported 64 kbit/s in each
             * direction may negotiate this peer's 2-EV3/T=12 layout. */
            if (!p[6] || (codec && !audio_request_supported(codec, p))) {
                lmp(s, (uint8_t[]){254 | tid, 2, 127, 12, 0x20}, 5);
                break;
            }
            memcpy(s->esco, p, 16); s->esco_pending = true;
            negotiate_audio(s);
        } else if (p[1] == 1 && n == 4 && p[2] == 127 && p[3] == 12) {
            if (!s->esco_proposed || (p[0] & 1) != (s->esco[0] & 1)) { goto invalid; }
            if (!listenai_hfp_audio_begin(s->audio)) {
                fail(s, listenai_hfp_audio_error(s->audio)); return;
            }
            s->audio_ready = true; s->esco_proposed = false;
        } else if (p[1] == 13 && n == 4) {
            if (!s->audio_ready || p[2] != s->esco[2]) { goto invalid; }
            /* Core Vol 2 Part C 4.6.2.4: the HF has already stopped its
             * synchronous transport before requesting removal. */
            end_audio(s);
            lmp(s, (uint8_t[]){254 | tid, 1, 127, 13}, 4);
        } else if (p[1] == 1 && n == 4 && p[2] == 127 && p[3] == 13) {
            if (!s->audio_removing || tid) { goto invalid; }
            end_audio(s);
        } else if (p[1] == 3) {
            if (n != 12) { goto invalid; }
            memcpy(response, p, 12);
            response[1] = 4;
            response[3] = 1;
            memset(response + 4, 0, 8);
            if (p[2] == 1) { response[4] = 1; }
            lmp(s, response, 12);
        } else if (p[1] == 4) {
            if (n != 12 || p[2] != 1) { goto invalid; }
            if (!s->peripheral) { lmp(s, (uint8_t[]){ 102 }, 1); }
        } else {
            lmp(s, (uint8_t[]){ 254 | tid, 2, 127, p[1], 0x1a }, 5);
        }
        break;
    case 19:
        lmp(s, (uint8_t[]){ 8 | tid, 19, 0x1a }, 3);
        break;
    case 37:
        if (n != 6) { goto invalid; }
        lmp(s, (uint8_t[]){ 76 | tid, 6, 255, 255, 0, 0 }, 6);
        break;
    case 3:
        if (n != 2) { goto invalid; }
        if (p[1] == 51 && !s->peripheral) {
            lmp(s, (uint8_t[]){ 98 }, 1);
            if (s->reuse_bond) { listenai_br_pairing_resume(&s->pairing, s->bond_key); }
            else { lmp(s, (uint8_t[]){ 254, 25, 3, 0, 2 }, 5); }
        }
        break;
    case 49:
        if (n != 1) { goto invalid; }
        s->setup = true;
        if (s->peripheral) { lmp(s, (uint8_t[]){99}, 1); }
        break;
    case 7:
        if (n != 2) { goto invalid; }
        fail(s, "Remote BR link detached");
        break;
    case 31: /* Fixed-power ideal radio: already at its maximum/minimum. */
        if (n != 2) { goto invalid; }
        lmp(s, (uint8_t[]){66 | tid}, 1);
        break;
    case 32:
        if (n != 2) { goto invalid; }
        lmp(s, (uint8_t[]){68 | tid}, 1);
        break;
    case 36: /* Preferred-rate hint; this peer uses BR ACL packets. */
        if (n != 2) { goto invalid; }
        break;
    default:
        lmp(s, (uint8_t[]){ 8 | tid, op, 0x1a }, 3);
        break;
    }
    return;
invalid:
    fail(s, "Invalid BR link management PDU");
}

/* FHS fields are decoded radio payload, with no controller-memory access. */
static void make_fhs(ListenaiBRPacket *p, const uint8_t address[6], uint64_t at,
                     unsigned lt, uint32_t cod)
{
    p->header = 0x90; p->length = 18; p->crc_valid = true; p->channel = 21;
    for (unsigned bit = 0; bit < 48; bit++) {
        unsigned dst = bit < 24 ? 34 + bit : 64 + bit - 24;
        p->payload[dst / 8] |= ((address[bit / 8] >> (bit % 8)) & 1) << (dst % 8);
    }
    p->payload[7] |= 0x80;
    p->payload[11] = cod; p->payload[12] = cod >> 8; p->payload[13] = cod >> 16;
    p->payload[14] = lt;
    for (unsigned bit = 0; bit < 26; bit++) {
        unsigned dst = 115 + bit;
        p->payload[dst / 8] |= (((at / 2500) >> bit) & 1) << (dst % 8);
    }
}

static bool peripheral_page(ListenaiBRPeer *s, const ListenaiBRPacket *p, uint64_t at)
{
    if (s->paged) { return false; }
    if (timer_pending(s->air_timer)) { return true; }
    if (p->header == LISTENAI_BR_ID) {
        s->air = (ListenaiBRPacket){.channel = 21, .crc_valid = true};
        memcpy(s->air.address, p->address, 6);
        /* General Inquiry Access Code. Only a real inquiry ID produces FHS. */
        static const uint8_t giac[6] = {0x33, 0x8b, 0x9e, 0, 0, 0};
        if (!memcmp(p->address, giac, 6)) {
            if (at < s->inquiry_after) { return true; }
            make_fhs(&s->air, s->local, at + 1250, 0, 0x240414);
            s->inquiry_after = at + 1250 + (1 + g_random_int_range(0, 1024)) * 1250ULL;
        } else if (!memcmp(p->address, s->local, 6)) {
            s->air.header = LISTENAI_BR_ID;
        } else { return true; }
        schedule(s, at + 1250); return true;
    }
    if (((p->header >> 3) & 15) != 2 || p->length != 18 || !p->crc_valid ||
        memcmp(p->address, s->local, 6)) { return true; }
    uint8_t remote[6] = {0}; uint32_t clock = 0;
    for (unsigned bit = 0; bit < 48; bit++) {
        unsigned src = bit < 24 ? 34 + bit : 64 + bit - 24;
        remote[bit / 8] |= ((p->payload[src / 8] >> (src % 8)) & 1) << (bit % 8);
    }
    for (unsigned bit = 0; bit < 26; bit++) {
        unsigned src = 115 + bit;
        clock |= ((p->payload[src / 8] >> (src % 8)) & 1) << bit;
    }
    s->lt = p->payload[14] & 7;
    if (!s->lt || !memcmp(remote, s->local, 6)) { return true; }
    memcpy(s->remote, remote, 6);
    s->phase = at % 2500;
    s->clock_offset = (int64_t)clock * 4 - at / 625;
    s->reuse_bond = s->bonded && !memcmp(s->bond_local, s->local, 6) &&
                    !memcmp(s->bond_remote, s->remote, 6);
    if (!listenai_br_pairing_init(&s->pairing, s->local, s->remote, lmp, s)) {
        fail(s, s->pairing.error); return true;
    }
    listenai_br_pairing_responder(&s->pairing);
    if (s->reuse_bond) { listenai_br_pairing_resume(&s->pairing, s->bond_key); }
    s->paged = true;
    s->air = (ListenaiBRPacket){.header = LISTENAI_BR_ID, .channel = 21, .crc_valid = true};
    memcpy(s->air.address, s->local, 6);
    schedule(s, at + 1250);
    timer_mod(s->timeout, *s->epoch + (at + LINK_TIMEOUT) * 500);
    return true;
}

static void peripheral_response(ListenaiBRPeer *s, uint64_t at, unsigned slots)
{
    if (!s->active || timer_pending(s->air_timer)) { return; }
    if (!s->outstanding && s->count) {
        s->waiting = s->queue[s->head]; s->head = (s->head + 1) % QUEUE;
        s->count--; s->outstanding = true;
    }
    s->air = (ListenaiBRPacket){.channel = 21, .crc_valid = true,
        .header = (s->outstanding ? 0x98 : 0x80) | s->lt |
                  (s->seq << 9) | (s->ack << 8)};
    memcpy(s->air.address, s->remote, 6);
    if (s->outstanding) {
        s->air.length = s->waiting.length;
        s->air.payload_header = s->waiting.length * 8 + 4 + s->waiting.llid;
        memcpy(s->air.payload, s->waiting.data, s->waiting.length);
        encrypt_packet(s, &s->air, at + slots * 1250);
    }
    schedule(s, at + slots * 1250);
}

void listenai_br_peer_transmit(ListenaiBRPeer *s, const ListenaiBRPacket *p, uint64_t at)
{
    if (!s || !s->active) { return; }
    unsigned type = (p->header >> 3) & 15;
    unsigned slots = type == 10 || type == 11 ? 3 : type == 14 || type == 15 ? 5 : 1;
    if (p->synchronous) {
        if (!s->audio_ready || p->synchronous != 2 || memcmp(p->address, s->local, 6)) { return; }
        if (!s->audio_started || at < s->audio_origin ||
            (p->header & 7) != s->audio_lt) { return; }
        uint64_t period = (at - s->audio_origin) / 15000;
        if (period != s->audio_period) { return; }
        if (p->header & 0x100) { s->audio_acked = true; }
        if (s->received_audio && s->received_period == period) {
            if (s->audio_acked && s->air.synchronous) { timer_del(s->air_timer); }
            return;
        }
        if (!p->length && !p->wire_length) { return; }
        uint8_t plain[62];
        if (p->rate != 2 || p->wire_length != sizeof(plain) || !s->pairing.enc_rx) {
            fail(s, "Unsupported HFP eSCO audio frame"); return;
        }
        listenai_br_e0(s->pairing.session_key, central_address(s), s->peripheral ? cipher_clock(s, at) : (at - s->phase) / 625, plain, sizeof(plain));
        for (unsigned i = 0; i < sizeof(plain); i++) { plain[i] ^= p->wire[i]; }
        if (listenai_br_crc(central_address(s)[3], plain, 60) != lduw_le_p(plain + 60)) {
            s->crc_errors++; s->audio_ack = false; return;
        }
        /* An eSCO retransmission delivers the same interval only once. CRC
         * failure leaves it unacknowledged so a later valid retry can win. */
        s->audio_ack = true;
        s->received_audio = true; s->received_period = period;
        if (s->audio_acked && s->air.synchronous) { timer_del(s->air_timer); }
        if (!listenai_hfp_audio_decode(s->audio, plain, 60, at)) {
            fail(s, listenai_hfp_audio_error(s->audio));
        }
        return;
    }
    if (s->peripheral && s->paged && !s->polled &&
        ((p->header >> 3) & 15) == 2 && p->length == 18 && p->crc_valid &&
        !memcmp(p->address, s->local, 6)) {
        /* Lost paging acknowledgement: repeat ID without restarting SSP. */
        if (!timer_pending(s->air_timer)) {
            s->air = (ListenaiBRPacket){.header = LISTENAI_BR_ID, .channel = 21, .crc_valid = true};
            memcpy(s->air.address, s->local, 6); schedule(s, at + 1250);
        }
        return;
    }
    if (s->peripheral && peripheral_page(s, p, at)) { return; }
    if (p->header == LISTENAI_BR_ID) {
        if (s->paged || memcmp(p->address, s->remote, 6)) { return; }
        at = s->phase + ((at - s->phase) / 2500 + 1) * 2500;
        s->air = (ListenaiBRPacket){ .header = 0x290, .length = 18,
                                    .channel = 21, .crc_valid = true };
        memcpy(s->air.address, s->remote, 6);
        /* Core Vol 2 B 6.5.1.4, decoded FHS (BCH parity is radio coding). */
        for (unsigned bit = 0; bit < 48; bit++) {
            unsigned dst = bit < 24 ? 34 + bit : 64 + bit - 24;
            s->air.payload[dst / 8] |= ((s->local[bit / 8] >> (bit % 8)) & 1) << (dst % 8);
        }
        s->air.payload[7] |= 0x80; /* SR = R2 */
        s->air.payload[14] |= 1; /* LT_ADDR = 1 */
        uint32_t clock = (at / 2500) & 0x3ffffff;
        for (unsigned i = 0; i < 26; i++) {
            s->air.payload[(115 + i) / 8] |= ((clock >> i) & 1) << ((115 + i) % 8);
        }
        s->paged = true;
        schedule(s, at);
        return;
    }
    if (!s->paged || memcmp(p->address, central_address(s), 6) ||
        (s->peripheral && (p->header & 7) != s->lt)) { return; }
    s->received++; s->polled = true;
    if (!s->disconnecting) { timer_mod(s->timeout, *s->epoch + (at + LINK_TIMEOUT) * 500); }
    /* ARQN is protected by the header independently of payload CRC. */
    if (s->outstanding && (p->header & 0x100)) {
        if (s->disconnecting && s->waiting.llid == 3 && (s->waiting.data[0] >> 1) == 7) {
            fail(s, NULL); return;
        }
        s->outstanding = false;
        s->seq ^= 1;
    }
    uint8_t plain[1024];
    const uint8_t *body = p->payload;
    unsigned n = p->length, ph = p->payload_header;
    if (p->wire_length && s->pairing.enc_rx) {
        unsigned prefix = slots > 1 ? 2 : 1;
        unsigned limit = type == 3 ? 17 : type == 4 ? 27 : type == 10 ? 121 :
                         type == 11 ? 183 : type == 14 ? 224 : type == 15 ? 339 : 0;
        if (p->rate || !limit || p->wire_length <= prefix + 2 ||
            p->wire_length > limit + prefix + 2) {
            fail(s, "Unsupported BR ACL cipher packet length"); return;
        }
        listenai_br_e0(s->pairing.session_key, central_address(s), s->peripheral ? cipher_clock(s, at) : (at - s->phase) / 625,
                       plain, p->wire_length);
        for (unsigned i = 0; i < p->wire_length; i++) { plain[i] ^= p->wire[i]; }
        if (listenai_br_crc(central_address(s)[3], plain, p->wire_length - 2) !=
            lduw_le_p(plain + p->wire_length - 2)) {
            s->crc_errors++; s->ack = 0;
            if (s->peripheral) { peripheral_response(s, at, slots); }
            return;
        }
        ph = prefix == 2 ? lduw_le_p(plain) : plain[0];
        body = plain + prefix; n = p->wire_length - prefix - 2;
        if ((ph >> 3) != n) { fail(s, "Invalid BR ACL payload length"); return; }
    } else if (n && (!p->crc_valid || s->pairing.enc_rx)) {
        s->crc_errors++; s->ack = 0;
            if (s->peripheral) { peripheral_response(s, at, slots); }
            return;
    }
    if (!n) {
        if (s->peripheral) { peripheral_response(s, at, slots); }
        return;
    }
    s->ack = 1;
    if (s->disconnecting) { return; }
    unsigned seq = (p->header >> 9) & 1;
    if (s->last_valid && seq == s->last_seq) {
        if (s->peripheral) { peripheral_response(s, at, slots); }
        return;
    }
    s->last_valid = true; s->last_seq = seq;
    if ((ph & 3) == 3) { receive_lmp(s, body, n); }
    else if (s->peripheral) {
        /* SDP is available before pairing. Media/control channels enforce
         * their security requirement at the L2CAP service boundary. */
        listenai_a2dp_sink_receive(s->sink, ph & 3, body, n, at,
                                   s->pairing.authenticated && s->pairing.encrypted);
        const char *error = listenai_a2dp_sink_error(s->sink);
        if (error) { fail(s, error); }
    } else {
        listenai_hfp_ag_receive(s->hfp, ph & 3, body, n);
        const char *error = listenai_hfp_ag_error(s->hfp);
        if (error) { fail(s, error); }
        else { negotiate_audio(s); }
    }
    if (s->peripheral) { peripheral_response(s, at, slots); }
}

ListenaiBRPeer *listenai_br_peer_new(bool (*receive)(void *, const ListenaiBRPacket *),
                                    void *opaque, int64_t *epoch)
{
    ListenaiBRPeer *s = g_new0(ListenaiBRPeer, 1);
    s->receive = receive; s->opaque = opaque; s->epoch = epoch;
    s->hfp = listenai_hfp_ag_new(profile_emit, s);
    s->audio = listenai_hfp_audio_new();
    s->sink = listenai_a2dp_sink_new(profile_emit, s);
    s->air_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, input, s);
    s->timeout = timer_new_ns(QEMU_CLOCK_VIRTUAL, expired, s);
    return s;
}

void listenai_br_peer_reset(ListenaiBRPeer *s)
{
    if (!s) { return; }
    fail(s, "BR controller reset");
    s->generation++;
}

void listenai_br_peer_free(ListenaiBRPeer *s)
{
    if (!s) { return; }
    listenai_br_pairing_clear(&s->pairing);
    if (s->sink) { listenai_avrcp_cancel(listenai_a2dp_sink_remote(s->sink)); }
    memset(s->bond_key, 0, sizeof(s->bond_key));
    listenai_hfp_ag_free(s->hfp);
    listenai_hfp_audio_free(s->audio);
    listenai_a2dp_sink_free(s->sink);
    timer_free(s->air_timer); timer_free(s->timeout); g_free(s);
}

bool listenai_br_peer_active(ListenaiBRPeer *s)
{
    return s && s->active;
}

char *listenai_br_peer_command(ListenaiBRPeer *s, const char *command, Error **errp)
{
    if (strlen(command) > 2048) { error_setg(errp, "Oversized BR request"); return NULL; }
    g_autoptr(QObject) obj = qobject_from_json(command, errp);
    if (!obj) { return NULL; }
    QDict *d = qobject_to(QDict, obj);
    const char *action = d ? qdict_get_try_str(d, "action") : NULL;
    if (!action) { error_setg(errp, "BR action is required"); return NULL; }
    if (!strcmp(action, "bond_export")) {
        if (!s->bonded) { return g_strdup("null"); }
        GString *out = g_string_new("{\"version\":1,\"data\":\"");
        const uint8_t *fields[] = { s->bond_local, s->bond_remote, s->bond_key };
        const unsigned sizes[] = {6, 6, 16};
        for (unsigned f = 0; f < 3; f++) {
            for (unsigned i = 0; i < sizes[f]; i++) {
                g_string_append_printf(out, "%02x", fields[f][i]);
            }
        }
        g_string_append(out, "\"}");
        return g_string_free(out, false);
    }
    if (!strcmp(action, "bond_import")) {
        const char *data = qdict_get_try_str(d, "data");
        uint8_t bytes[28];
        if (s->active || qdict_get_try_int(d, "version", -1) != 1 ||
            !data || strlen(data) != sizeof(bytes) * 2) {
            error_setg(errp, "Invalid BR bond or peer is active"); return NULL;
        }
        for (unsigned i = 0; i < sizeof(bytes); i++) {
            int high = g_ascii_xdigit_value(data[2 * i]);
            int low = g_ascii_xdigit_value(data[2 * i + 1]);
            if (high < 0 || low < 0) {
                error_setg(errp, "Invalid BR bond encoding"); return NULL;
            }
            bytes[i] = high * 16 + low;
        }
        if (!memcmp(bytes, bytes + 6, 6)) {
            error_setg(errp, "Invalid BR bond addresses"); return NULL;
        }
        memcpy(s->bond_local, bytes, 6); memcpy(s->bond_remote, bytes + 6, 6);
        memcpy(s->bond_key, bytes + 12, 16); s->bonded = true;
        memset(bytes, 0, sizeof(bytes));
    } else if (!strcmp(action, "connect") || !strcmp(action, "listen")) {
        bool listening = !strcmp(action, "listen");
        const char *local = qdict_get_try_str(d, "local_address");
        const char *remote = listening ? "000000000000" : qdict_get_try_str(d, "address");
        uint8_t addr[2][6];
        if (s->active || !local || !remote || strlen(local) != 12 || strlen(remote) != 12) {
            error_setg(errp, "BR connect needs two addresses and an idle peer"); return NULL;
        }
        for (unsigned a = 0; a < 2; a++) {
            const char *hex = a ? remote : local;
            for (unsigned i = 0; i < 6; i++) {
                int h = g_ascii_xdigit_value(hex[i * 2]), l = g_ascii_xdigit_value(hex[i * 2 + 1]);
                if (h < 0 || l < 0) { error_setg(errp, "Invalid BR address"); return NULL; }
                addr[a][i] = h * 16 + l;
            }
        }
        if (!memcmp(addr[0], addr[1], 6)) { error_setg(errp, "BR peer addresses must differ"); return NULL; }
        fail(s, NULL);
        listenai_hfp_ag_reset(s->hfp);
        listenai_hfp_audio_reset(s->audio);
        listenai_a2dp_sink_reset(s->sink);
        s->peripheral = listening; s->inquiry_after = 0; s->clock_offset = 0; s->lt = 0;
        s->esco_pending = s->esco_proposed = s->audio_ready = s->audio_started = s->received_audio = false;
        s->audio_initial = s->audio_removing = false;
        s->audio_retry = s->audio_ack = s->audio_acked = false;
        s->disconnecting = false;
        s->reuse_bond = s->bonded && !memcmp(s->bond_local, addr[0], 6) && !memcmp(s->bond_remote, addr[1], 6);
        s->generation++; s->error = NULL; s->active = true; s->paged = s->setup = s->polled = false;
        s->seq = s->ack = s->head = 0; s->last_valid = false;
        s->sent = s->received = s->filtered = s->crc_errors = 0;
        s->lmp_received = s->lmp_queued = 0;
        s->lmp_rx_opcode = s->lmp_tx_opcode = s->challenges = s->responses = 0;
        memcpy(s->local, addr[0], 6); memcpy(s->remote, addr[1], 6);
        if (listening) {
            /* Stay discoverable until paging, cancellation or controller reset. */
        } else if (!listenai_br_pairing_init(&s->pairing, s->local, s->remote, lmp, s)) {
            fail(s, s->pairing.error);
        } else {
            uint8_t request[9] = { 78 };
            stq_le_p(request + 1, features(s->peripheral)); lmp(s, request, sizeof(request));
            timer_mod(s->timeout, *s->epoch + (now(s) + LINK_TIMEOUT) * 500);
        }
    } else if (!strcmp(action, "remote_button") || !strcmp(action, "remote_volume")) {
        int64_t generation = qdict_get_try_int(d, "generation", -1);
        if (!s->active || !s->peripheral || !s->pairing.encrypted || generation < 0 ||
            generation != s->generation || !listenai_a2dp_sink_remote_ready(s->sink)) {
            error_setg(errp, "No matching encrypted AVRCP control channel"); return NULL;
        }
        ListenaiAVRCP *remote = listenai_a2dp_sink_remote(s->sink);
        if (!strcmp(action, "remote_volume")) {
            int64_t value = qdict_get_try_int(d, "value", -1);
            if (value < 0 || value > 127) { error_setg(errp, "Invalid AVRCP volume"); return NULL; }
            listenai_avrcp_volume(remote, value);
        } else {
            const char *name = qdict_get_try_str(d, "key");
            static const char *names[] = {"play", "stop", "pause", "next", "previous"};
            static const unsigned keys[] = {0x44, 0x45, 0x46, 0x4b, 0x4c};
            unsigned key = 0;
            for (unsigned i = 0; name && i < G_N_ELEMENTS(keys); i++) {
                if (!strcmp(name, names[i])) { key = keys[i]; }
            }
            if (!key || !qobject_to(QBool, qdict_get(d, "pressed")) ||
                !listenai_avrcp_button(remote, key, qdict_get_try_bool(d, "pressed", false))) {
                error_setg(errp, "Invalid or busy AVRCP button command"); return NULL;
            }
        }
    } else if (!strcmp(action, "media_read") || !strcmp(action, "media_record")) {
        int64_t generation = qdict_get_try_int(d, "generation", -1);
        if (!s->peripheral || generation < 0 || generation != s->generation) {
            error_setg(errp, "Stale A2DP sink"); return NULL;
        }
        ListenaiAVDTPSink *media = listenai_a2dp_sink_media(s->sink);
        if (!strcmp(action, "media_record")) {
            if (!s->active || !qdict_haskey(d, "enabled")) {
                error_setg(errp, "Active sink and recording state required"); return NULL;
            }
            if (!listenai_avdtp_sink_record(media, qdict_get_try_bool(d, "enabled", false))) {
                error_setg(errp, "Drain the previous A2DP recording before starting another");
                return NULL;
            }
        } else {
            GString *out = g_string_new("[");
            ListenaiA2DPFrame frame;
            unsigned i = 0;
            for (; i < 8 && listenai_avdtp_sink_read(media, &frame); i++) {
                g_string_append_printf(out, "%s{\"half_microseconds\":%" PRIu64 ",\"stream\":%" PRIu64
                    ",\"timestamp\":%u,\"rate\":%u,\"channels\":%u,\"pcm\":\"",
                    i ? "," : "", frame.at, frame.stream, frame.timestamp, frame.rate, frame.channels);
                for (unsigned j = 0; j < frame.bytes; j++) {
                    g_string_append_printf(out, "%02x", frame.pcm[j]);
                }
                g_string_append(out, "\"}");
            }
            if (!i && listenai_avdtp_sink_record_error(media)) {
                error_setg(errp, "%s", listenai_avdtp_sink_record_error(media));
                g_string_free(out, true); return NULL;
            }
            g_string_append(out, "]"); return g_string_free(out, false);
        }
    } else if (!strcmp(action, "audio_start") || !strcmp(action, "audio_stop")) {
        int64_t generation = qdict_get_try_int(d, "generation", -1);
        if (!s->active || generation < 0 || generation != s->generation ||
            !listenai_hfp_ag_ready(s->hfp) || !listenai_hfp_ag_codec(s->hfp)) {
            error_setg(errp, "Stale or unready HFP audio connection"); return NULL;
        }
        if (!strcmp(action, "audio_start")) {
            if (s->audio_ready || s->audio_removing || s->esco_pending || s->esco_proposed) {
                error_setg(errp, "HFP audio transition is already active"); return NULL;
            }
            memset(s->esco, 0, sizeof(s->esco));
            s->esco[0] = 254; s->esco[1] = 12; s->esco_pending = true;
            negotiate_audio(s);
        } else if (s->audio_ready && !s->audio_removing) {
            s->audio_removing = true;
            lmp(s, (uint8_t[]){254, 13, s->esco[2], 0x13}, 4);
        } else if (!s->audio_removing && (s->esco_pending || s->esco_proposed)) {
            error_setg(errp, "HFP audio setup is in progress"); return NULL;
        }
    } else if (!strcmp(action, "audio_write") || !strcmp(action, "audio_read") ||
               !strcmp(action, "audio_record")) {
        int64_t generation = qdict_get_try_int(d, "generation", -1);
        if (!s->active || generation < 0 || generation != s->generation) {
            error_setg(errp, "Stale BR audio connection"); return NULL;
        }
        if (!strcmp(action, "audio_read")) { return listenai_hfp_audio_read(s->audio); }
        if (!strcmp(action, "audio_record")) {
            if (!qdict_haskey(d, "enabled")) { error_setg(errp, "Recording state required"); return NULL; }
            listenai_hfp_audio_record(s->audio, qdict_get_try_bool(d, "enabled", false));
        } else {
            if (!s->audio_ready || s->audio_removing) {
                error_setg(errp, "HFP audio is not ready"); return NULL;
            }
            const char *hex = qdict_get_try_str(d, "pcm");
            if (!hex || strlen(hex) > 1536 || (strlen(hex) % 4)) {
                error_setg(errp, "Expected bounded signed 16-bit little-endian PCM"); return NULL;
            }
            unsigned n = strlen(hex) / 2;
            uint8_t pcm[768];
            for (unsigned i = 0; i < n; i++) {
                int h = g_ascii_xdigit_value(hex[i * 2]), l = g_ascii_xdigit_value(hex[i * 2 + 1]);
                if (h < 0 || l < 0) { error_setg(errp, "Invalid PCM encoding"); return NULL; }
                pcm[i] = h * 16 + l;
            }
            if (!listenai_hfp_audio_push(s->audio, pcm, n)) {
                error_setg(errp, "HFP PCM input queue full or codec unavailable"); return NULL;
            }
        }
    } else if (!strcmp(action, "call") || !strcmp(action, "gain")) {
        int64_t generation = qdict_get_try_int(d, "generation", -1);
        if (!s->active || generation < 0 || generation != s->generation) {
            error_setg(errp, "Stale HFP control connection"); return NULL;
        }
        if (!strcmp(action, "call")) {
            const char *state = qdict_get_try_str(d, "state");
            if (!state || !listenai_hfp_ag_call(s->hfp, state)) {
                error_setg(errp, "Invalid HFP call transition or service is not ready"); return NULL;
            }
        } else {
            const char *target = qdict_get_try_str(d, "target");
            int64_t gain = qdict_get_try_int(d, "value", -1);
            if (!target || (strcmp(target, "microphone") && strcmp(target, "speaker")) ||
                gain < 0 || gain > 15 ||
                !listenai_hfp_ag_gain(s->hfp, !strcmp(target, "microphone"), gain)) {
                error_setg(errp, "Invalid HFP gain request or service is not ready"); return NULL;
            }
        }
    } else if (!strcmp(action, "disconnect")) {
        int64_t generation = qdict_get_try_int(d, "generation", -1);
        if (!s->active || !s->paged || generation < 0 || generation != s->generation) {
            error_setg(errp, "Stale BR connection"); return NULL;
        }
        if (!s->disconnecting) {
            s->count = s->head = 0;
            end_audio(s);
            s->disconnecting = true;
            lmp(s, (uint8_t[]){14 | s->peripheral, 0x13}, 2);
            timer_mod(s->timeout, *s->epoch + (now(s) + LINK_TIMEOUT) * 500);
        }
    } else if (!strcmp(action, "forget")) {
        if (s->active) { error_setg(errp, "Disconnect before removing a BR bond"); return NULL; }
        memset(s->bond_key, 0, sizeof(s->bond_key)); s->bonded = false;
    } else if (!strcmp(action, "cancel")) {
        int64_t generation = qdict_get_try_int(d, "generation", -1);
        if (generation < 0 || generation != s->generation) {
            error_setg(errp, "Stale BR connection"); return NULL;
        }
        fail(s, "BR connection cancelled");
    } else if (strcmp(action, "status")) {
        error_setg(errp, "Unknown BR action"); return NULL;
    }
    g_autofree char *services = listenai_a2dp_sink_services(s->sink);
    g_autofree char *remote = listenai_avrcp_status(listenai_a2dp_sink_remote(s->sink));
    g_autofree char *audio = listenai_hfp_audio_status(s->audio);
    g_autofree char *phone = listenai_hfp_ag_status(s->hfp);
    g_autofree char *sink = listenai_avdtp_sink_status(listenai_a2dp_sink_media(s->sink));
    /* Protocol progress only: never expose challenges, responses or keys. */
    g_autofree char *control = g_strdup_printf(
        "{\"received\":%" PRIu64 ",\"queued\":%" PRIu64
        ",\"rx_opcode\":%u,\"tx_opcode\":%u,\"challenges\":%u,\"responses\":%u,"
        "\"resuming\":%s,\"answered\":%s,\"encryption_requested\":%s,\"encryption_pending\":%s}",
        s->lmp_received, s->lmp_queued, s->lmp_rx_opcode, s->lmp_tx_opcode,
        s->challenges, s->responses, s->pairing.resuming ? "true" : "false",
        s->pairing.answered ? "true" : "false",
        s->pairing.encrypt_requested ? "true" : "false",
        s->pairing.encryption_pending ? "true" : "false");
    return g_strdup_printf("{\"generation\":%" PRIu64 ",\"active\":%s,\"paged\":%s,"
        "\"bonded\":%s,\"disconnecting\":%s,\"setup\":%s,\"paired\":%s,\"authenticated\":%s,\"encrypted\":%s,\"link_control\":%s,"
        "\"slc\":%s,\"codec\":%u,\"sent\":%" PRIu64 ",\"received\":%" PRIu64 ",\"filtered\":%" PRIu64
        ",\"crc_errors\":%" PRIu64 ",\"queued\":%u,\"audio_ready\":%s,\"audio\":%s,\"phone\":%s,\"sink\":%s,\"remote_ready\":%s,\"remote\":%s,\"services\":%s,\"role\":\"%s\",\"error\":\"%s\"}",
        s->generation, s->active ? "true" : "false", s->paged ? "true" : "false",
        s->bonded ? "true" : "false", s->disconnecting ? "true" : "false",
        s->setup ? "true" : "false", s->pairing.paired ? "true" : "false",
        s->pairing.authenticated ? "true" : "false", s->pairing.encrypted ? "true" : "false",
        control,
        listenai_hfp_ag_ready(s->hfp) ? "true" : "false", listenai_hfp_ag_codec(s->hfp),
        s->sent, s->received, s->filtered, s->crc_errors, s->count, s->audio_ready ? "true" : "false", audio, phone, sink, listenai_a2dp_sink_remote_ready(s->sink) ? "true" : "false", remote, services, s->peripheral ? "a2dp_sink" : "hfp_ag", s->error ? s->error : "");
}
