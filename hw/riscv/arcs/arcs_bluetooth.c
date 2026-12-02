/* SPDX-License-Identifier: GPL-2.0-or-later */
/* DM ideal 2 MHz clock, descriptor-owned legacy advertising and END FIFO. */
#include "qemu/osdep.h"
#include "hw/riscv/arcs/arcs.h"
#include "system/address-spaces.h"
#include "qemu/error-report.h"
#include "qemu/bswap.h"
#include "crypto/aes.h"
#include "hw/core/listenai-br-crypto.h"

#define BASE 0x4a000000
#define PERIOD (UINT64_C(0x10000000) * 625)
#define ADVERT_ABORT (1u << 25)
#define SCAN_ABORT (1u << 24)
#define CLASSIC_SCAN_ABORT (1u << 23)
#define CLASSIC_PAGE_INQ_ABORT (1u << 21)

static bool dm_register(hwaddr off)
{
    switch (off) {
    case 0xc: case 0x18: case 0x2c: case 0x30: case 0x3c: case 0x74:
    case 0xe0: case 0xe8: case 0xec: case 0xf0: case 0xf4: case 0xf8: case 0xfc:
    case 0xb0: case 0xb4: case 0xb8: case 0xbc: case 0xc0: case 0xc4:
        return true;
    default: return false;
    }
}

static bool ble_register(hwaddr off)
{
    switch (off) {
    case 0: case 0xc: case 0x28: case 0x2c: case 0x78: case 0x80:
    case 0x84: case 0x88: case 0x8c: case 0x90: case 0x94: case 0x98:
    case 0x9c: case 0xa4: case 0xe0: case 0x130: case 0x140: case 0x144:
    case 0x148: case 0x150: case 0x170: case 0x174: case 0x178: case 0x17c:
        return true;
    default: return false;
    }
}

static uint64_t ticks(ArcsBluetooth *s)
{
    return (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - s->epoch) / 500;
}

static void irq(ArcsBluetooth *s)
{
    bool dm = (s->pending | (s->fifo_count ? 0x8000 : 0)) & s->dm[0x18 / 4];
    bool br = s->classic_pending & s->classic[0x0c / 4];
    arcs_soc_irq(s->soc, 56, dm || br);
}

#define EM 0x200c0000u

static G_NORETURN void activity_fail(ArcsBluetooth *s, const char *message)
{
    error_report("ARCS Bluetooth %s", message);
    s->soc->report(s->soc->report_opaque, "unsupported-bluetooth"); exit(1);
}

static void check_em(ArcsBluetooth *s, uint32_t address, unsigned length)
{
    if (address < EM || (uint64_t)address + length > EM + 0x8000u) {
        activity_fail(s, "descriptor exceeds 32 KiB EM");
    }
}

static void em_read(ArcsBluetooth *s, uint32_t address, uint8_t *data, unsigned length)
{
    check_em(s, address, length);
    if (length && address_space_read(&address_space_memory, address, MEMTXATTRS_UNSPECIFIED, data, length) != MEMTX_OK) {
        activity_fail(s, "EM read failed");
    }
}

static uint16_t read16(ArcsBluetooth *s, uint32_t address)
{
    uint8_t data[2]; em_read(s, address, data, 2); return lduw_le_p(data);
}

static void write16(ArcsBluetooth *s, uint32_t address, uint16_t value)
{
    check_em(s, address, 2);
    uint8_t data[2]; stw_le_p(data, value);
    if (address_space_write(&address_space_memory, address, MEMTXATTRS_UNSPECIFIED, data, 2) != MEMTX_OK) {
        activity_fail(s, "EM write failed");
    }
}

/* DM AES uses the Bluetooth little-endian 128-bit convention. The input
 * block is followed by its output block in EM; completion alone writes it.
 * The functional one-microsecond event is not a silicon latency model. */
static void aes_complete(void *opaque)
{
    ArcsBluetooth *s = opaque;
    uint8_t key[16], input[16], output[16], wire[16];
    AES_KEY schedule;

    for (unsigned i = 0; i < 16; i++) {
        key[i] = s->aes_key[15 - i];
        input[i] = s->aes_input[15 - i];
    }
    AES_set_encrypt_key(key, 128, &schedule);
    AES_encrypt(input, output, &schedule);
    for (unsigned i = 0; i < 16; i++) {
        wire[i] = output[15 - i];
    }
    if (address_space_write(&address_space_memory, s->aes_address + 16,
                            MEMTXATTRS_UNSPECIFIED, wire, 16) != MEMTX_OK) {
        activity_fail(s, "AES output write failed");
    }
    s->dm[0xb0 / 4] &= ~1u;
    s->pending |= 4;
    irq(s);
}

static void activity_status(ArcsBTActivity *a, unsigned status)
{
    uint32_t address = EM + a->index * 16;
    write16(a->bt, address, (read16(a->bt, address) & ~0x38) | (status << 3));
}

static void arm(ArcsBluetooth *s, QEMUTimer *event, uint64_t delay)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint64_t ns = delay * 500 - (now - s->epoch) % 500;
    if (ns > INT64_MAX - now) { activity_fail(s, "activity deadline overflow"); }
    timer_mod(event, now + ns);
}

/* Native half-slot interrupt. SRMSK selects zero through four low CLKN
 * bits; larger encodings select every half-slot. SRVAL is compared before
 * the counter increment, so the observed edge has phase SRVAL + 1.
 * The latch survives masking and is cleared only by ACK/reset. */
static void clock_arm(ArcsBluetooth *s)
{
    timer_del(s->clock_event);
    if (s->pending & 1) { return; }
    unsigned bits = (s->dm[0x18 / 4] >> 28) & 7;
    unsigned period = 1u << (bits <= 4 ? bits : 0);
    unsigned phase = ((s->dm[0x18 / 4] >> 24) + 1) & (period - 1);
    uint64_t now = ticks(s), next = now / 625 + 1;
    next += (phase - next) & (period - 1);
    arm(s, s->clock_event, next * 625 - now);
}

static void clock_expire(void *opaque)
{
    ArcsBluetooth *s = opaque;
    s->pending |= 1;
    irq(s);
}

static unsigned advertising_pdu(ArcsBluetooth *s, uint32_t cs, uint32_t txd,
                                unsigned type, uint8_t pdu[39])
{
    check_em(s, txd, 16);
    uint16_t header = read16(s, txd + 2);
    unsigned length = header >> 8;
    if ((header & 15) != type || length < 6 || length > 37) {
        activity_fail(s, "invalid legacy advertising TX descriptor");
    }
    uint32_t buffer = EM + read16(s, txd + 4); check_em(s, buffer, length - 6);
    pdu[0] = header; pdu[1] = length;
    em_read(s, cs + 8, pdu + 2, 6); em_read(s, buffer, pdu + 8, length - 6);
    return length + 2;
}

static void enqueue(ArcsBluetooth *s, unsigned index, unsigned events)
{
    if (s->fifo_count == G_N_ELEMENTS(s->fifo)) { activity_fail(s, "completion FIFO capacity exceeded"); }
    s->fifo[(s->fifo_head + s->fifo_count++) % G_N_ELEMENTS(s->fifo)] = (index << 24) | events;
    irq(s);
}

static void activity_end(ArcsBTActivity *a)
{
    ArcsBluetooth *s = a->bt;
    timer_del(a->event);
    timer_del(a->br_tx);
    if (a->classic && s->br_receive_index == a->index) {
        timer_del(s->br_reception); timer_del(s->br_response);
    }
    if (!a->classic && s->receive_index == a->index) {
        timer_del(s->reception); timer_del(s->scan_response); timer_del(s->data_response);
    }
    activity_status(a, 3); s->completed++;
    enqueue(s, a->index, 2);
    /* Ownership transfers only when the guest ACKs this END record. */
}

/* BR/EDR Core, Vol 2 Part B, sections 6.5/6.6. The logical medium
 * supplies a decoded packet, including a CRC result. FEC airtime is retained
 * even though RF modulation and demodulation are outside this boundary. */
static unsigned br_slots(const ArcsBRPacket *p)
{
    unsigned type = (p->header >> 3) & 15;
    return !p->synchronous && type >= 14 ? 5 :
           !p->synchronous && (type == 10 || type == 11) ? 3 : 1;
}

static unsigned br_payload_prefix(const ArcsBRPacket *p)
{
    return p->synchronous ? 0 : br_slots(p) > 1 ? 2 : 1;
}

static unsigned br_duration(const ArcsBRPacket *p)
{
    if (p->header == ARCS_BR_ID) {
        return !p->length && !p->payload_header && !p->synchronous && !p->rate ? 136 : 0;
    }
    unsigned type = (p->header >> 3) & 15;
    if (p->header & ~0x3ff || p->channel > 78) { return 0; }
    if (p->synchronous) {
        if (p->payload_header || p->synchronous > 2) { return 0; }
        if (!type) { return !p->length ? 252 : 0; }
        if (p->synchronous == 1) {
            if (p->rate || type < 5 || type > 7 || p->length != (type - 4) * 10) { return 0; }
            return 732; /* HV1/2/3: 240 coded payload bits, no CRC. */
        }
        if (!p->rate) {
            unsigned limit = type == 7 ? 30 : type == 12 ? 120 : type == 13 ? 180 : 0;
            if (!p->length || p->length > limit) { return 0; }
            unsigned bits = (p->length + 2) * 8;
            return 2 * (126 + (type == 12 ? DIV_ROUND_UP(bits, 10) * 15 : bits));
        }
        unsigned limit = type == 6 ? 60 : type == 7 ? 90 : type == 12 ? 360 : type == 13 ? 540 : 0;
        unsigned rate = type == 6 || type == 12 ? 2 : 3;
        if (p->rate != rate || !p->length || p->length > limit) { return 0; }
        /* BR access code/header, 5 us guard, 11 EDR sync symbols and
         * two trailer symbols. There is no ACL payload header in eSCO. */
        return 2 * (126 + 5 + 11 + DIV_ROUND_UP((p->length + 2) * 8, rate) + 2);
    }
    if (p->rate) { return 0; }
    switch (type) {
    case 0: case 1:
        return !p->length && !p->payload_header ? 252 : 0;
    case 2:
        return p->length == 18 && !p->payload_header ? 732 : 0;
    case 3:
        if (!p->length || p->length > 17 || (!p->wire_length &&
            (!(p->payload_header & 3) || p->payload_header >> 3 != p->length))) { return 0; }
        return 2 * (126 + DIV_ROUND_UP((p->length + 3) * 8, 10) * 15);
    case 4:
        if (!p->length || p->length > 27 || (!p->wire_length &&
            (!(p->payload_header & 3) ||
             ((p->payload_header & 3) == 3 && p->length > 17) ||
             p->payload_header >> 3 != p->length))) { return 0; }
        return 2 * (126 + (p->length + 3) * 8);
    case 10: case 11: case 14: case 15: {
        unsigned limit = type == 10 ? 121 : type == 11 ? 183 : type == 14 ? 224 : 339;
        if (!p->length || p->length > limit || (!p->wire_length &&
            (!(p->payload_header & 3) || (p->payload_header & 3) == 3 ||
             p->payload_header >> 3 != p->length))) { return 0; }
        unsigned bits = (p->length + 4) * 8;
        return 2 * (126 + ((type == 10 || type == 14) ? DIV_ROUND_UP(bits, 10) * 15 : bits));
    }
    default:
        return 0;
    }
}

static ArcsBRLink *br_link(ArcsBluetooth *s, uint32_t cs)
{
    uint8_t address[6];
    em_read(s, cs + 8, address, sizeof(address));
    for (unsigned i = 0; i < G_N_ELEMENTS(s->br_links); i++) {
        ArcsBRLink *l = &s->br_links[i];
        if (l->cs == cs) {
            if (!memcmp(l->address, address, sizeof(address))) { return l; }
            memset(l, 0, sizeof(*l));
            break;
        }
    }
    for (unsigned i = 0; i < G_N_ELEMENTS(s->br_links); i++) {
        ArcsBRLink *l = &s->br_links[i];
        if (!l->cs) {
            l->cs = cs; l->rx_flow = true; l->tx_flow = true;
            memcpy(l->address, address, sizeof(address));
            l->tx_seq = read16(s, cs + 0x5c) & 1;
            return l;
        }
    }
    activity_fail(s, "BR link capacity exceeded");
}

static void br_cipher(ArcsBluetooth *s, uint32_t cs, uint64_t at,
                      uint8_t *wire, unsigned length)
{
    uint8_t key[16], address[6], stream[1024];
    uint32_t offset = read16(s, cs + 2) | ((read16(s, cs + 4) & 0xfff) << 16);
    uint32_t clock = (at / 625 + offset) & 0xfffffff;
    em_read(s, cs + 0x2e, key, sizeof(key));
    em_read(s, cs + 8, address, sizeof(address));
    listenai_br_e0(key, address, clock, stream, length);
    for (unsigned i = 0; i < length; i++) { wire[i] ^= stream[i]; }
    memset(key, 0, sizeof(key));
}

static void br_encode(ArcsBluetooth *s, uint32_t cs, ArcsBRPacket *p)
{
    unsigned mode = read16(s, cs + 0x16) & 3;
    if (!p->length) { return; }
    unsigned prefix = br_payload_prefix(p), suffix = p->synchronous == 1 ? 0 : 2;
    p->wire_length = p->length + prefix + suffix;
    if (prefix == 2) { stw_le_p(p->wire, p->payload_header); }
    else if (prefix) { p->wire[0] = p->payload_header; }
    memcpy(p->wire + prefix, p->payload, p->length);
    if (suffix) {
        stw_le_p(p->wire + p->length + prefix,
                 listenai_br_crc(p->address[3], p->wire, p->length + prefix));
    }
    if (mode == 1) {
        br_cipher(s, cs, ticks(s), p->wire, p->wire_length);
        /* A medium observer gets ciphertext, never an out-of-band key or
         * decrypted payload from an encrypted controller transmission. */
        p->payload_header = 0;
        memset(p->payload, 0, p->length);
    } else if (mode) {
        activity_fail(s, "unsupported BR transmit cipher");
    }
}

static void br_decode(ArcsBluetooth *s, uint32_t cs, ArcsBRPacket *p)
{
    unsigned mode = (read16(s, cs + 0x16) >> 8) & 3;
    if (!p->wire_length) {
        if (mode && p->length) { p->crc_valid = false; }
        return;
    }
    if (mode == 1) {
        br_cipher(s, cs, s->br_receive_start, p->wire, p->wire_length);
    } else if (mode) {
        activity_fail(s, "unsupported BR receive cipher");
    }
    unsigned prefix = br_payload_prefix(p), suffix = p->synchronous == 1 ? 0 : 2;
    if (p->wire_length != p->length + prefix + suffix) { p->crc_valid = false; return; }
    if (prefix) { p->payload_header = prefix == 2 ? lduw_le_p(p->wire) : p->wire[0]; }
    memcpy(p->payload, p->wire + prefix, p->length);
    if (prefix && ((p->payload_header >> 3) != p->length || !(p->payload_header & 3))) {
        p->crc_valid = false;
    }
    if (suffix) {
        p->crc_valid &= listenai_br_crc(p->address[3], p->wire, p->length + prefix) ==
            lduw_le_p(p->wire + p->length + prefix);
    }
}

static uint32_t *sync_registers(ArcsBTSynchronous *c)
{
    return &c->bt->classic[(0x210 + c->index * 0x20) / 4];
}

static void sync_audio(void *opaque)
{
    ArcsBTSynchronous *c = opaque;
    ArcsBluetooth *s = c->bt;
    uint32_t *r = sync_registers(c);
    if (!c->active || !(r[0] & 0x4000)) { return; }
    /* The interrupt precedes the next bank switch by T_eSCO - INTDELAY.
     * It reports the completed bank; it must not flip TOG early. Missing
     * packets retain the bank's invalid status, never valid silent PCM. */
    s->classic_pending |= 0x2000 << c->index;
    irq(s);
    arm(s, c->audio, (r[0] & 255) * 1250);
}

static void sync_boundary(void *opaque)
{
    ArcsBTSynchronous *c = opaque;
    ArcsBluetooth *s = c->bt;
    uint32_t *r = sync_registers(c);
    if (!c->active || !(r[0] & 0x4000)) { return; }
    c->slot ^= 1;
    r[0] = (r[0] & ~0x80000000u) | (c->slot << 31);
    r[5] = (r[5] & ~0x80000000u) | (c->slot << 31);
    unsigned shift = 16 + 2 * c->slot;
    r[1] = (r[1] & ~(3u << shift)) | (2u << shift);
    c->received = c->transmitted = c->acknowledged = false;
    memset(&c->packet, 0, sizeof(c->packet));
    arm(s, c->boundary, (r[0] & 255) * 1250);
}

static ArcsBTSynchronous *sync_channel(ArcsBTActivity *a)
{
    ArcsBluetooth *s = a->bt;
    unsigned index = read16(s, EM + a->index * 16 + 14) & 3;
    if (index >= G_N_ELEMENTS(s->synchronous)) {
        activity_fail(s, "invalid synchronous channel");
    }
    return &s->synchronous[index];
}

static void sync_receive(ArcsBTActivity *a)
{
    ArcsBluetooth *s = a->bt;
    ArcsBTSynchronous *c = sync_channel(a);
    uint32_t *r = sync_registers(c);
    ArcsBRPacket *p = &s->br_packet;
    if (!c->active) {
        /* A peripheral audio clock starts from an actual received slot,
         * not from enabling registers in an empty receive environment. */
        c->active = true; c->cs = a->cs; c->slot = r[0] >> 31;
        uint64_t period = (r[0] & 255) * 1250;
        uint64_t delay = ((r[0] >> 8) & 31) * 1250;
        uint64_t elapsed = ticks(s) - s->br_receive_start;
        arm(s, c->audio, delay > elapsed ? delay - elapsed : 1);
        arm(s, c->boundary, period - elapsed);
    }
    if (c->transmitted && (p->header & 0x100)) { c->acknowledged = true; }
    if (!p->length || c->received) { return; }
    unsigned shift = 16 + c->slot * 2;
    unsigned length = (r[5] >> 4) & 1023;
    unsigned pointer = (r[3] >> (c->slot * 16)) & 0x3fff;
    if (!p->crc_valid || p->length != length) {
        r[1] = (r[1] & ~(3u << shift)) | (1u << shift);
        return;
    }
    if (!pointer) { s->br_no_space++; return; }
    uint32_t address = EM + pointer * 4;
    uint32_t audio = s->classic[(0x270 + c->index * 4) / 4];
    uint8_t converted[sizeof(p->payload) * 2];
    const uint8_t *data = p->payload;
    if (audio & 0x80) {
        for (unsigned i = 0; i < length; i++) {
            stw_le_p(converted + i * 2,
                     listenai_cvsd_pcm_decode(&c->cvsd_rx, data[i], audio & 1));
        }
        data = converted;
        length *= 2;
    }
    check_em(s, address, length);
    if (address_space_write(&address_space_memory, address,
            MEMTXATTRS_UNSPECIFIED, data, length) != MEMTX_OK) {
        activity_fail(s, "synchronous receive write failed");
    }
    r[1] &= ~(3u << shift);
    c->received = true;
}

static void sync_response(ArcsBTActivity *a)
{
    ArcsBluetooth *s = a->bt;
    ArcsBTSynchronous *c = sync_channel(a);
    uint32_t *r = sync_registers(c);
    unsigned lt = r[4] & 7;
    ArcsBRPacket p = { .channel = s->br_packet.channel, .crc_valid = true,
                      .synchronous = (r[4] & 8) ? 2 : 1 };
    em_read(s, a->cs + 8, p.address, sizeof(p.address));
    if (!c->transmitted && !c->packet.length) {
        unsigned pointer = (r[2] >> (c->slot * 16)) & 0x3fff;
        if (pointer) {
            p.length = (r[5] >> 20) & 1023;
            p.header = ((r[5] >> 16) & 15) << 3;
            if (r[4] & 16) { p.rate = (p.header >> 3) == 6 || (p.header >> 3) == 12 ? 2 : 3; }
            if (!br_duration(&p)) { activity_fail(s, "unsupported synchronous TX format"); }
            uint32_t audio = s->classic[(0x270 + c->index * 4) / 4];
            if (audio & 0x80) {
                uint8_t pcm[sizeof(p.payload) * 2];
                em_read(s, EM + pointer * 4, pcm, p.length * 2);
                for (unsigned i = 0; i < p.length; i++) {
                    p.payload[i] = listenai_cvsd_pcm_encode(&c->cvsd_tx,
                        (int16_t)lduw_le_p(pcm + i * 2), audio & 1);
                }
            } else {
                em_read(s, EM + pointer * 4, p.payload, p.length);
            }
            c->packet = p;
        }
    }
    if (c->packet.length && !c->acknowledged) { p = c->packet; }
    p.header = (p.header & 0x78) | lt | (c->slot << 9) | (c->received ? 0x100 : 0);
    if (ticks(s) >= a->end) { return; }
    br_encode(s, a->cs, &p);
    if (s->br_transmit) { s->br_transmit(s->br_medium_opaque, &p, ticks(s)); }
    c->transmitted |= p.length != 0;
    a->receive_ready = ticks(s) + br_duration(&p);
    a->br_busy_until = a->receive_ready;
}

/* Core Vol 2 B 2.5.3/2.5.4: two inquiry IDs in a TX slot, followed
 * by a receive slot. The logical medium carries the IAC and real FHS
 * packets; an empty medium cannot manufacture discovered devices. */
static void br_response(void *opaque);

static void br_inquiry_tx(void *opaque)
{
    ArcsBTActivity *a = opaque;
    ArcsBluetooth *s = a->bt;
    uint64_t at = ticks(s);
    if (!a->owned || !a->started || !(s->classic[0] & 0x100) || at >= a->end) { return; }
    unsigned format = read16(s, a->cs) & 31;
    if (format == 2 || format == 6) {
        if (!timer_pending(s->br_reception) && !timer_pending(s->br_response)) {
            s->br_receive_index = a->index;
            br_response(s);
        }
        if (!timer_pending(a->br_tx)) { arm(s, a->br_tx, 2500); }
        return;
    }
    if (format != 4 && format != 8) { return; }
    unsigned phase = (at - a->br_origin) % 2500;
    if (phase != 0 && phase != 625) {
        arm(s, a->br_tx, 2500 - phase);
        return;
    }
    if (s->br_receive_index == a->index && timer_pending(s->br_reception)) {
        /* A received FHS may extend beyond the half-slot in which it
         * started. Do not transmit over the admitted packet. */
        arm(s, a->br_tx, 2500 - phase);
        return;
    }
    ArcsBRPacket p = { .header = ARCS_BR_ID, .channel = 21, .crc_valid = true };
    em_read(s, a->cs + 8, p.address, format == 8 ? 3 : 6);
    if (at + br_duration(&p) <= a->end && s->br_transmit) {
        s->br_transmit(s->br_medium_opaque, &p, at);
    }
    arm(s, a->br_tx, phase ? 1875 : 625);
}

static void br_ab_load_complete(void *opaque)
{
    ArcsBluetooth *s = opaque;
    /* The LOAD strobes self-clear in the controller clock domain, not
     * when the host observes the register. Train selection configures RF
     * hopping; the existing logical medium matches access codes rather
     * than synthesizing antenna frequencies. */
    s->classic[0x130 / 4] &= ~0x10001000u;
}

static void br_response(void *opaque)
{
    ArcsBluetooth *s = opaque;
    if (!(s->classic[0] & 0x100)) { return; }
    ArcsBTActivity *a = &s->activities[s->br_receive_index];
    if (!a->owned || !a->started || !a->classic || !timer_pending(a->event)) { return; }
    if (a->synchronous && s->br_packet.synchronous) { sync_response(a); return; }
    unsigned format = read16(s, a->cs) & 31;
    if (format == 5 || format == 7) {
        ArcsBRPacket id = s->br_packet;
        id.header = ARCS_BR_ID; id.payload_header = 0; id.length = 0;
        if (s->br_transmit) { s->br_transmit(s->br_medium_opaque, &id, ticks(s)); }
        a->receive_ready = ticks(s) + 136;
        if (format == 7) { arm(s, a->event, 136); }
        return;
    }
    if (format == 6) {
        /* Paging FHS comes from the firmware's actual TX descriptor. Only
         * the native clock field is supplied by the baseband at TX time. */
        unsigned ptr = read16(s, a->cs + 0x1a) & 0x3fff;
        if (!ptr) { activity_fail(s, "page response has no FHS descriptor"); }
        uint32_t descriptor = EM + ptr * 4;
        check_em(s, descriptor, 12);
        ArcsBRPacket p = { .channel = 21, .crc_valid = true, .length = 18 };
        p.header = read16(s, descriptor + 2) & 0x3ff;
        if (((p.header >> 3) & 15) != 2 || (read16(s, descriptor) & 0x8000)) {
            activity_fail(s, "invalid paging FHS TX descriptor");
        }
        em_read(s, a->cs + 8, p.address, sizeof(p.address));
        em_read(s, EM + read16(s, descriptor + 8), p.payload, 18);
        uint32_t clock = (ticks(s) / 2500) & 0x3ffffff;
        for (unsigned i = 0; i < 26; i++) {
            unsigned bit = 115 + i;
            p.payload[bit / 8] = (p.payload[bit / 8] & ~(1 << (bit % 8))) |
                                (((clock >> i) & 1) << (bit % 8));
        }
        if (s->br_transmit) { s->br_transmit(s->br_medium_opaque, &p, ticks(s)); }
        a->br_page = true;
        a->receive_ready = ticks(s) + 1250;
        arm(s, a->br_tx, 2500);
        return;
    }
    ArcsBRLink *l = br_link(s, a->cs);
    ArcsBRPacket p = { .channel = 21, .crc_valid = true,
                      .header = format == 2 ? 8 : 0 };
    em_read(s, a->cs + 8, p.address, sizeof(p.address));
    unsigned lt = (read16(s, a->cs + 6) >> 8) & 7;
    if (!l->pending) {
        unsigned ptr = read16(s, a->cs + 0x1a) & 0x3fff;
        if (ptr) {
            uint32_t d = EM + ptr * 4;
            check_em(s, d, 12);
            if (!(read16(s, d) & 0x8000)) {
                p.header = read16(s, d + 2) & 0x7f;
                p.payload_header = read16(s, d + 4);
                p.length = p.payload_header >> 3;
                if (!br_duration(&p) || !p.length) {
                    activity_fail(s, "unsupported BR ACL TX packet");
                }
                uint32_t buffer = EM + read16(s, d + ((p.payload_header & 3) == 3 ? 8 : 6));
                em_read(s, buffer, p.payload, p.length);
                l->packet = p; l->descriptor = d; l->pending = true;
                l->sent = false;
            }
        }
    }
    bool data_allowed = !l->pending || (l->packet.payload_header & 3) == 3 || l->tx_flow;
    if (l->pending && data_allowed) { p = l->packet; }
    if (!data_allowed) { p.header = 0; p.payload_header = 0; p.length = 0; }
    p.header = (p.header & 0x78) | lt | (l->rx_flow ? 0x80 : 0) | (l->tx_seq << 9) |
               (l->rx_ack ? 0x100 : 0);
    if (ticks(s) >= a->end) { return; }
    br_encode(s, a->cs, &p);
    if (s->br_transmit) { s->br_transmit(s->br_medium_opaque, &p, ticks(s)); }
    if (l->pending && data_allowed) { l->sent = true; }
    a->receive_ready = ticks(s) + br_duration(&p);
    /* An admitted slot exchange finishes its packet even when the scheduler
     * budget expires during TX. Do not reopen RX beyond that budget. */
    a->br_busy_until = a->receive_ready;
    if (format == 2) {
        unsigned slots = br_slots(&p);
        a->receive_ready = ticks(s) + slots * 1250;
        /* An admitted central transmission includes the peripheral's return
         * slot. A multi-slot TX cannot consume the reservation and discard
         * its ACK window. Reserve the NULL header; an acquired longer RX
         * extends completion to its own packet end. */
        a->end = MAX(a->end, a->receive_ready + 252);
        arm(s, a->event, a->end - ticks(s));
        arm(s, a->br_tx, (slots + 1) * 1250);
    }
    if (!p.length) {
        write16(s, a->cs + 0x5c, (read16(s, a->cs + 0x5c) & ~1) | l->tx_seq | 0x80);
    }
}

static bool br_publish(ArcsBluetooth *s, ArcsBTActivity *a)
{
    const ArcsBRPacket *p = &s->br_packet;
    unsigned pointer = s->classic[0x28 / 4];
    if (!pointer || pointer > 0x1ffc) { s->br_invalid++; return false; }
    uint32_t d = EM + pointer * 4;
    unsigned next = read16(s, d);
    if (next & 0x8000) { s->br_no_space++; return false; }
    if (!next || next > 0x1ffc) { s->br_invalid++; return false; }
    unsigned type = (p->header >> 3) & 15;
    bool control = type == 2 || (p->payload_header & 3) == 3;
    unsigned offset = read16(s, d + (control ? 12 : 10));
    if (!p->synchronous && p->length && (!offset || (uint64_t)offset + p->length > 0x8000)) {
        s->br_invalid++; return false;
    }
    unsigned maximum = read16(s, a->cs + 0x12) >> 6;
    if (!p->synchronous && !control && p->length > maximum) { s->br_no_space++; return false; }
    if (!p->synchronous && p->length && address_space_write(&address_space_memory, EM + offset,
            MEMTXATTRS_UNSPECIFIED, p->payload, p->length) != MEMTX_OK) {
        activity_fail(s, "BR receive payload write failed");
    }
    unsigned label = read16(s, a->cs + 6) & 31;
    unsigned status = p->crc_valid ? 0 : 4;
    if (a->connection && !p->synchronous && p->length) {
        ArcsBRLink *l = br_link(s, a->cs);
        unsigned seq = (p->header >> 9) & 1;
        if (l->received && l->rx_seq == seq) { status |= 0x10; }
        if (p->crc_valid) { l->received = true; l->rx_seq = seq; }
    }
    write16(s, d + 2, status | label << 11);
    write16(s, d + 4, p->header);
    write16(s, d + 6, p->payload_header);
    write16(s, d + 8, p->channel << 8);
    write16(s, d + 14, 0); /* Ideal logical receiver, no inferred RF RSSI. */
    write16(s, d, next | 0x8000); /* DONE transfers ownership last. */
    s->classic[0x28 / 4] = next;
    s->br_received++;
    unsigned shift = p->synchronous ? 8 : 0;
    uint16_t count = read16(s, a->cs + 0x5a);
    write16(s, a->cs + 0x5a, (count & ~(31 << shift)) |
            ((((count >> shift) + 1) & 31) << shift));
    /* The capture includes the configured RX path latency. Firmware removes
     * RXPATHDLY when recovering the peer's slot boundary; recording only the
     * access-code airtime would bias the clock and break E0 at slot rollover. */
    uint64_t sync = s->br_receive_start + 2 * ((s->classic[0x90 / 4] >> 8) & 0x7f);
    write16(s, a->cs + 0x52, sync / 625);
    write16(s, a->cs + 0x54, (sync / 625 >> 16) & 0xfff);
    write16(s, a->cs + 0x56, 0x8000 | (624 - sync % 625));
    return true;
}

static void br_receive_complete(void *opaque)
{
    ArcsBluetooth *s = opaque;
    if (!(s->classic[0] & 0x100)) { return; }
    ArcsBTActivity *a = &s->activities[s->br_receive_index];
    if (!a->owned || !a->started || !a->classic || !timer_pending(a->event)) {
        return;
    }
    if (s->br_packet.header == ARCS_BR_ID) {
        unsigned format = read16(s, a->cs) & 31;
        if (format == 4) {
            timer_del(a->br_tx);
            write16(s, a->cs, (read16(s, a->cs) & ~31) | 6);
            uint64_t next = a->br_origin +
                            ((s->br_receive_start - a->br_origin) / 2500 + 1) * 2500;
            arm(s, s->br_response, next - ticks(s));
            return;
        }
        if (format == 6 && a->br_page) {
            /* Both ID replies were received; END lets firmware consume the
             * page result and schedule its own master connection CS. */
            write16(s, a->cs + 0x56, read16(s, a->cs + 0x56) | 0x8000);
            write16(s, a->cs + 0x5e, read16(s, a->cs + 0x5e) | 0x2000);
            activity_end(a);
            return;
        }
        a->br_page = true;
        arm(s, s->br_response, s->br_receive_start + 1250 - ticks(s));
        return;
    }
    br_decode(s, a->cs, &s->br_packet);
    if (a->synchronous && s->br_packet.synchronous) {
        sync_receive(a);
        br_publish(s, a);
        uint64_t response = s->br_receive_start + 1250;
        if (response > ticks(s) && response < a->end) {
            arm(s, s->br_response, response - ticks(s));
        }
        return;
    }
    bool published = br_publish(s, a);
    unsigned format = read16(s, a->cs) & 31;
    if (format == 5 && (!published || !s->br_packet.crc_valid)) { return; }
    if (format == 5) {
        /* The page response state is observable before the END interrupt.
         * Firmware consumes FHS, sets clock offset/LT_ADDR and schedules the
         * first connected receive window itself. */
        /* A successful page creates a fresh ARQ context. Firmware may
         * reuse its connected CS, so an old SEQN cannot identify a
         * duplicate on the newly established physical link. Other
         * centrals' contexts are unaffected. FHS contains BD_ADDR. */
        uint8_t address[6] = {0};
        for (unsigned bit = 0; bit < 48; bit++) {
            unsigned source = bit < 24 ? 34 + bit : 64 + bit - 24;
            address[bit / 8] |= ((s->br_packet.payload[source / 8] >>
                                  (source % 8)) & 1) << (bit % 8);
        }
        for (unsigned i = 0; i < G_N_ELEMENTS(s->br_links); i++) {
            ArcsBRLink *l = &s->br_links[i];
            if (l->cs && !memcmp(l->address, address, sizeof(address))) {
                memset(l, 0, sizeof(*l));
            }
        }
        write16(s, a->cs, (read16(s, a->cs) & ~0x861f) | 7);
        write16(s, a->cs + 0x5e, 0x404);
        arm(s, s->br_response, s->br_receive_start + 1250 - ticks(s));
    } else if (format == 3 || format == 2) {
        ArcsBRLink *l = br_link(s, a->cs);
        unsigned h = s->br_packet.header;
        l->tx_flow = h & 0x80;
        l->rx_flow = published;
        if (s->br_packet.length) {
            /* A duplicate is ACKed even when its repeated payload is bad.
             * A new payload needs a valid CRC and available receive storage. */
            bool duplicate = l->received && l->rx_seq == ((h >> 9) & 1);
            l->rx_ack = duplicate || (published && s->br_packet.crc_valid);
        }
        if (l->pending && l->sent && (h & 0x100)) {
            uint32_t d = l->descriptor;
            unsigned next = read16(s, d);
            write16(s, d, next | 0x8000);
            if ((read16(s, a->cs + 0x1a) & 0x3fff) == (d - EM) / 4) {
                write16(s, a->cs + 0x1a, next & 0x3fff);
            }
            write16(s, a->cs + 0x58, (read16(s, a->cs + 0x58) + 1) & 31);
            write16(s, a->cs + 0x5c, (read16(s, a->cs + 0x5c) & ~0x83) | l->tx_seq | 2);
            l->pending = false; l->sent = false; l->tx_seq ^= 1;
        }
        write16(s, a->cs + 0x5e, ((h >> 9) & 1) | ((h & 0x100) ? 2 : 0) |
                ((h & 0x80) ? 4 : 0));
        uint64_t response = s->br_receive_start + br_slots(&s->br_packet) * 1250;
        if (format == 3 && response > ticks(s) && response < a->end) {
            arm(s, s->br_response, response - ticks(s));
        }
    }
}

bool arcs_bluetooth_br_receive(ArcsBluetooth *s, const ArcsBRPacket *p)
{
    unsigned duration = br_duration(p);
    uint64_t now = ticks(s);
    if (!(s->classic[0] & 0x100) || !duration ||
        timer_pending(s->br_reception) || timer_pending(s->br_response)) { goto filtered; }
    for (unsigned i = 0; i < G_N_ELEMENTS(s->activities); i++) {
        ArcsBTActivity *a = &s->activities[i];
        if (!a->classic || !a->owned || !a->started || !timer_pending(a->event) ||
            now < a->receive_ready || now >= a->end ||
            (!a->connection && duration >= a->end - now)) { continue; }
        unsigned format = read16(s, a->cs) & 31;
        unsigned type = (p->header >> 3) & 15;
        unsigned lt = (read16(s, a->cs + 6) >> 8) & 7;
        if (p->synchronous) {
            if (!a->synchronous) { continue; }
            uint32_t *r = sync_registers(sync_channel(a));
            lt = r[4] & 7;
            unsigned mode = r[4] & 8 ? 2 : 1;
            unsigned expected = r[5] & 15;
            unsigned rate = (r[4] & 32) ? (expected == 6 || expected == 12 ? 2 : 3) : 0;
            if (p->synchronous != mode || (type && (type != expected || p->rate != rate))) { continue; }
        }
        if ((format == 8 && (p->synchronous || p->header == ARCS_BR_ID || type != 2 ||
                            (now - a->br_origin) % 2500 < 1250)) ||
            ((format == 4 || format == 6) &&
                (p->header != ARCS_BR_ID || (format == 6 && !a->br_page) ||
                 (now - a->br_origin) % 2500 < 1250)) ||
            (format == 5 && (p->synchronous || (p->header != ARCS_BR_ID && (type != 2 || !a->br_page)))) ||
            ((format == 3 || format == 2) && (p->header == ARCS_BR_ID || type == 2 ||
            (p->header & 7) != lt)) ||
            (format != 5 && format != 3 && format != 8 && format != 4 &&
             format != 6 && format != 2)) { continue; }
        uint8_t address[6] = {0};
        em_read(s, a->cs + 8, address, format == 8 ? 3 : sizeof(address));
        if (memcmp(address, p->address, sizeof(address))) { continue; }
        s->br_packet = *p;
        s->br_receive_index = i; s->br_receive_start = now;
        arm(s, s->br_reception, duration);
        if (a->connection) {
            /* The scheduler budget closes admission, not an acquired ACL
             * packet. Its actual packet end owns DMA/ARQ before END. Keep
             * reception before the activity timer at an equal timestamp. */
            a->br_busy_until = MAX(a->br_busy_until, now + duration);
            if (now + duration >= a->end) { arm(s, a->event, duration); }
        }
        return true;
    }
filtered:
    s->br_filtered++;
    return false;
}

static void link_start(ArcsBTActivity *a, uint32_t cs)
{
    ArcsBluetooth *s = a->bt;
    unsigned index;
    for (index = 0; index < G_N_ELEMENTS(s->links); index++) {
        if (s->links[index].cs == cs) { break; }
    }
    if (index == G_N_ELEMENTS(s->links)) {
        for (index = 0; index < G_N_ELEMENTS(s->links) && s->links[index].cs; index++) { }
        if (index == G_N_ELEMENTS(s->links)) { activity_fail(s, "link state capacity exceeded"); }
        ArcsBTLink *l = &s->links[index];
        l->cs = cs; l->access_address = read16(s, cs + 0xe) | (uint32_t)read16(s, cs + 0x10) << 16;
        l->sn = (read16(s, cs + 0x1a) >> 13) & 1; l->nesn = (read16(s, cs + 0x1a) >> 12) & 1;
    }
    if ((read16(s, cs + 6) & 15) || (read16(s, cs + 0x18) & 0xe000) != 0x8000 ||
        (read16(s, cs + 2) & 6) || (s->ble[0] & 0x1c1000) != 0x100000) {
        activity_fail(s, "link requires plaintext 1M CSA#1, hardware SN/NESN and guest MD");
    }
    unsigned hop = (read16(s, cs + 0x18) >> 8) & 31, seed = read16(s, cs + 0x18) & 63;
    if (hop < 5 || hop > 16 || seed > 36) { activity_fail(s, "invalid BLE hop state"); }
    unsigned enabled[37], count = 0, unmapped = (seed + hop) % 37;
    bool direct = false;
    for (unsigned ch = 0; ch < 37; ch++) {
        if (read16(s, cs + 0x32 + (ch / 16) * 2) & (1u << (ch % 16))) {
            enabled[count++] = ch; if (ch == unmapped) { direct = true; }
        }
    }
    if (count < 2) { activity_fail(s, "BLE data channel map needs at least two channels"); }
    unsigned window = read16(s, cs + 0x1e);
    a->window_end = ticks(s) + ((window & 0x8000) ? (window & 0x7fff) * 1250 : window * 4);
    a->link = index; a->channel = direct ? unmapped : enabled[unmapped % count];
    s->current_channel = a->channel;
    a->received_in_event = false; a->receive_ready = ticks(s);
}

static void activity_advance(void *opaque)
{
    ArcsBTActivity *a = opaque;
    ArcsBluetooth *s = a->bt;
    if (!a->started) {
        if (!a->classic && !(s->ble[0] & 0x100)) {
            activity_fail(s, "activity while its radio is disabled");
        }
        uint32_t address = EM + a->index * 16;
        uint32_t cs = EM + 4u * read16(s, address + 8);
        check_em(s, cs, a->classic ? 96 : 148);
        unsigned format = read16(s, cs) & 31;
        uint16_t bandwidth = read16(s, address + 10);
        uint64_t duration = bandwidth & 0x8000 ? (uint64_t)(bandwidth & 0x7fff) * 625 : (uint64_t)bandwidth * 2;
        if (!duration) { activity_fail(s, "activity budget is zero"); }
        if (a->classic) {
            /* BR/EDR CS format 5 is page scan. The empty medium only
             * supplies a receive window; paging, connections and audio
             * still require an implemented BR/EDR peer/packet path. */
            if (format != 5 && format != 3 && format != 8 && format != 4 && format != 2) {
                error_report("ARCS Bluetooth CS format=%u address=0x%08x ET=%u",
                             format, cs, a->index);
                activity_fail(s, "unimplemented BR/EDR CS protocol format");
            }
            unsigned window = read16(s, cs + 0x18);
            bool iso = read16(s, address) & 0x40;
            if (format == 8 || format == 4) {
                if (iso) { activity_fail(s, "page/inquiry cannot use a synchronous ET"); }
                a->cs = cs; a->started = true;
                a->connection = a->synchronous = a->br_page = false;
                a->br_busy_until = 0; a->br_origin = ticks(s);
                a->receive_ready = a->br_origin + 1250;
                a->end = a->br_origin + duration;
                write16(s, cs + 0x58, 0); write16(s, cs + 0x5a, 0);
                write16(s, cs + 0x56, read16(s, cs + 0x56) & ~0x8000);
                activity_status(a, 2);
                arm(s, a->event, duration);
                br_inquiry_tx(a);
                return;
            }
            /* ISO entries may outlive the connection descriptor during
             * teardown. A page-scan CS still consumes its receive window and
             * returns END, including an empty window. It does not access the
             * synchronous banks or require an enabled audio channel. */
            if (iso && format == 5) {
                duration = (window & 0x8000) ? (window & 0x1fff) * 1250 : window * 2;
                a->started = true; a->cs = cs; a->connection = false;
                a->synchronous = false; a->br_page = false;
                a->br_busy_until = 0;
                a->receive_ready = duration ? ticks(s) : UINT64_MAX;
                a->end = ticks(s) + MAX(duration, 1);
                activity_status(a, 2);
                arm(s, a->event, MAX(duration, 1));
                return;
            }
            if (!(window & 0x1fff) || (format == 5 && !(window & 0x8000))) {
                activity_fail(s, "BR/EDR page scan requires a nonzero wide RX window");
            }
            if (format == 5) {
                duration = MIN(duration, (uint64_t)(window & 0x1fff) * 1250);
            } else if (read16(s, cs + 0x16) & 0x202) {
                activity_fail(s, "BR AES-CCM link requires an implemented packet codec");
            }
            a->synchronous = read16(s, address) & 0x40;
            if (a->synchronous) {
                if (format != 3) { activity_fail(s, "synchronous activity requires a peripheral link"); }
                ArcsBTSynchronous *c = sync_channel(a);
                uint32_t *r = sync_registers(c);
                unsigned period = r[0] & 255, delay = (r[0] >> 8) & 31;
                uint32_t audio = s->classic[(0x270 + c->index * 4) / 4];
                bool cvsd = (audio & ~1u) == 0x310080;
                bool transparent = (r[0] & 0x8000) != 0;
                if ((r[0] & 0x6000) != 0x6000 || period <= 2 || delay >= period ||
                    (cvsd ? transparent : (!transparent || (audio & 0x8f81)))) {
                    activity_fail(s, "unsupported synchronous clock or sample conversion");
                }
                if (c->active && c->cs != cs) { activity_fail(s, "synchronous channel reused without disable"); }
            }
            a->connection = format == 3 || format == 2; a->br_page = false;
            a->br_busy_until = 0;
            a->receive_ready = ticks(s);
            write16(s, cs + 0x58, 0); write16(s, cs + 0x5a, 0);
            write16(s, cs + 0x56, read16(s, cs + 0x56) & ~0x8000);
            a->cs = cs; a->started = true; a->end = ticks(s) + duration;
            activity_status(a, 2);
            arm(s, a->event, duration);
            if (format == 2) { br_inquiry_tx(a); }
            if (s->br_window && (s->classic[0] & 0x100)) {
                uint8_t address[6]; em_read(s, cs + 8, address, sizeof(address));
                uint32_t *r = a->synchronous ? sync_registers(sync_channel(a)) : NULL;
                s->br_window(s->br_medium_opaque, format, r ? (r[4] & 8 ? 2 : 1) : 0,
                             r ? r[4] & 7 : (read16(s, cs + 6) >> 8) & 7,
                             address, ticks(s), a->end);
            }
            return;
        }
        a->connection = format == 3;
        if (a->connection) {
            link_start(a, cs); a->end = ticks(s) + duration;
            activity_status(a, 2); a->started = true; a->cs = cs;
            arm(s, a->event, duration); return;
        }
        if (format != 4) { activity_fail(s, "unimplemented CS protocol format"); }
        uint32_t txd = EM + 4u * (read16(s, cs + 0x24) & 0x3fff); check_em(s, txd, 16);
        unsigned channels = (read16(s, cs + 0x36) >> 5) & 7;
        if (!channels) { activity_fail(s, "advertising has no enabled channel"); }
        uint8_t pdu[39]; unsigned length = advertising_pdu(s, cs, txd, 0, pdu);
        activity_status(a, 2); a->started = true; a->cs = cs;
        a->receive_ready = ticks(s) + (length + 8) * 16 + 300;
        a->end = ticks(s) + duration;
        arm(s, a->event, duration);
        /* Logical channel fan-out preserves the existing functional contract;
         * the budget is not a claim of measured RF airtime. No peer is implied. */
        for (unsigned ch = 0; ch < 3; ch++) {
            if ((channels & (1u << ch)) && s->transmit) {
                s->current_channel = 37 + ch;
                s->transmit(s->medium_opaque, pdu, length, 37 + ch, 0x8e89bed6u, ticks(s));
            }
        }
    } else {
        if (a->classic && a->br_busy_until > ticks(s)) {
            arm(s, a->event, a->br_busy_until - ticks(s));
            return;
        }
        if (a->classic && a->receive_ready != UINT64_MAX &&
            !(read16(s, a->cs + 0x5a) & 0x1f1f)) {
            /* Empty receive window: no packet, RX descriptor or ACK. The
             * completed window leaves open flow in ACLRXSTAT. An abort
             * goes directly through activity_end and preserves this word. */
            write16(s, a->cs + 0x5e, 4);
        }
        activity_end(a);
    }
}

static bool em_inside(uint64_t address, unsigned length)
{
    return address >= EM && address + length <= EM + 0x8000u;
}

/* The guest owns links and payload buffers. Validate before any RAM write. */
static bool receive_ring(ArcsBluetooth *s, ArcsBTActivity *a, uint16_t status)
{
    uint32_t pointer = s->ble[0x28 / 4];
    uint64_t wide = EM + (uint64_t)pointer * 4;
    if (!pointer || pointer > 0x1fff || !em_inside(wide, 28)) {
        s->rx_invalid++; return false;
    }
    uint32_t address = wide;
    uint16_t next = read16(s, address), offset = read16(s, address + 20);
    if ((next & 0x8000) || !offset) { s->rx_no_space++; return false; }
    uint32_t next_pointer = next & 0x3fff, buffer = EM + offset;
    unsigned length = s->received[1];
    if (!next_pointer || !em_inside(EM + next_pointer * 4, 28) || !em_inside(buffer, length)) {
        s->rx_invalid++; return false;
    }
    uint64_t sync = s->receive_start + 2 * (40 + ((s->ble[0x90 / 4] >> 8) & 0x7f));
    uint32_t hs = (sync / 625) & 0xfffffff;
    unsigned activity = (read16(s, a->cs + 2) >> 8) & 31;
    if (address_space_write(&address_space_memory, buffer, MEMTXATTRS_UNSPECIFIED,
                            s->received + 2, length) != MEMTX_OK) {
        activity_fail(s, "RX payload write failed");
    }
    write16(s, address + 2, status); /* CRC was checked at the medium boundary. */
    write16(s, address + 4, lduw_le_p(s->received));
    write16(s, address + 6, s->receive_channel << 10); /* Logical RSSI = 0. */
    write16(s, address + 8, hs);
    write16(s, address + 10, (hs >> 16) | (read16(s, address + 10) & 0x3000));
    write16(s, address + 12, (activity << 11) | (624 - sync % 625) |
                           (read16(s, address + 12) & 0x400));
    write16(s, address + 16, 0); /* No resolving-list match. */
    write16(s, address, next | 0x8000); /* Publish DONE last. */
    s->ble[0x28 / 4] = next_pointer; s->rx_accepted++;
    return true;
}

static void scan_response(void *opaque)
{
    ArcsBluetooth *s = opaque;
    ArcsBTActivity *a = &s->activities[s->receive_index];
    if (!timer_pending(a->event)) { return; }
    uint32_t root = EM + 4u * (read16(s, a->cs + 0x24) & 0x3fff);
    uint32_t txd = EM + 4u * (read16(s, root) & 0x3fff);
    uint8_t pdu[39]; unsigned length = advertising_pdu(s, a->cs, txd, 4, pdu);
    a->receive_ready = ticks(s) + (length + 8) * 16 + 300;
    if (s->transmit) {
        s->transmit(s->medium_opaque, pdu, length, s->receive_channel, 0x8e89bed6u, ticks(s));
    }
}

static void link_publish(ArcsBluetooth *s, ArcsBTLink *l, bool full)
{
    write16(s, l->cs + 0x1a, (read16(s, l->cs + 0x1a) & 0xfff) | l->sn << 13 | l->nesn << 12 |
            (l->pending && !l->descriptor ? 0x4000 : 0) | (full ? 0x8000 : 0));
}

static uint32_t link_descriptor(ArcsBluetooth *s, ArcsBTLink *l)
{
    unsigned pointer = read16(s, l->cs + 0x24) & 0x3fff;
    if (!pointer) { activity_fail(s, "BLE TX current pointer is null"); }
    uint32_t address = EM + pointer * 4; check_em(s, address, 16); return address;
}

static void link_header(ArcsBluetooth *s, unsigned header)
{
    unsigned length = header >> 8, llid = header & 3;
    if ((header & 0xe0) || !llid || length > 251 || (!length && llid != 1)) {
        activity_fail(s, "invalid BLE data TX descriptor");
    }
}

static unsigned link_length(ArcsBluetooth *s, ArcsBTLink *l)
{
    if (l->pending) { return l->length; }
    uint32_t descriptor = link_descriptor(s, l);
    if (read16(s, descriptor) & 0x8000) { return 2; }
    unsigned header = read16(s, descriptor + 2); link_header(s, header);
    return 2 + (header >> 8);
}

static void data_response(void *opaque)
{
    ArcsBluetooth *s = opaque;
    ArcsBTActivity *a = &s->activities[s->receive_index];
    if (!timer_pending(a->event)) { return; }
    ArcsBTLink *l = &s->links[a->link];
    uint64_t duration = (link_length(s, l) + 8) * 16;
    if (a->end - ticks(s) <= duration) { return; }
    if (!l->pending) {
        uint32_t descriptor = link_descriptor(s, l);
        unsigned first = read16(s, descriptor);
        if (first & 0x8000) {
            l->descriptor = 0; l->length = 2; l->bytes[0] = 1; l->bytes[1] = 0;
        } else {
            unsigned header = read16(s, descriptor + 2); link_header(s, header);
            if (!(first & 0x3fff)) { activity_fail(s, "BLE TX next pointer is null"); }
            check_em(s, EM + (first & 0x3fff) * 4, 16);
            uint32_t buffer = EM + read16(s, descriptor + 4);
            l->descriptor = descriptor; l->length = 2 + (header >> 8);
            l->bytes[0] = header & 0x13; l->bytes[1] = header >> 8;
            em_read(s, buffer, l->bytes + 2, header >> 8);
        }
        l->pending = true;
    } else { s->retransmissions++; }
    uint8_t pdu[253]; memcpy(pdu, l->bytes, l->length);
    unsigned md = l->descriptor ? read16(s, l->descriptor + 2) & 0x10 : 0;
    pdu[0] = (pdu[0] & 3) | md | l->sn << 3 | l->nesn << 2;
    link_publish(s, l, read16(s, l->cs + 0x1a) & 0x8000);
    a->receive_ready = ticks(s) + duration + 300;
    if (s->transmit) {
        s->transmit(s->medium_opaque, pdu, l->length, a->channel, l->access_address, ticks(s));
    }
}

static void link_receive(ArcsBluetooth *s, ArcsBTActivity *a)
{
    ArcsBTLink *l = &s->links[a->link];
    unsigned events = 0; uint16_t status = 0;
    /* A duplicate peer packet can ACK TX, and RX congestion cannot undo it. */
    if (l->pending) {
        if (((s->received[0] >> 2) & 1) != l->sn) {
            if (l->descriptor) {
                unsigned first = read16(s, l->descriptor);
                write16(s, l->cs + 0x24, first & 0x3fff);
                write16(s, l->descriptor, first | 0x8000); events |= 8;
            }
            l->sn ^= 1; l->pending = false; s->tx_acknowledged++;
        } else { status |= 0x80; }
    }
    bool duplicate = ((s->received[0] >> 3) & 1) != l->nesn;
    if (duplicate) { status |= 0x40; }
    bool received = receive_ring(s, a, status);
    if (received) { events |= 16; if (!duplicate) { l->nesn ^= 1; } }
    link_publish(s, l, !received);
    a->received_in_event = true;
    if (events) { enqueue(s, a->index, events); }
    arm(s, s->data_response, 300);
}

static void receive_complete(void *opaque)
{
    ArcsBluetooth *s = opaque;
    ArcsBTActivity *a = &s->activities[s->receive_index];
    if (!timer_pending(a->event)) { return; }
    if (a->connection) { link_receive(s, a); return; }
    if (!receive_ring(s, a, 0)) { return; }
    if ((s->received[0] & 15) == 5) {
        /* Original END processing consumes CONNECT_IND and creates LLC. */
        memset(s->links, 0, sizeof(s->links));
        activity_end(a);
    } else {
        arm(s, s->scan_response, 300); /* Legacy T_IFS = 150 us. */
    }
}

/* Core 5.4 Vol 6 Part B: one unencrypted peripheral 1M CSA#1 link. */
static bool connection_valid(const uint8_t *pdu, unsigned length)
{
    if (length != 36 || pdu[1] != 34 || (pdu[0] & 0x3f) != 5) { return false; }
    unsigned interval = lduw_le_p(pdu + 24), latency = lduw_le_p(pdu + 26);
    unsigned timeout = lduw_le_p(pdu + 28), hop = pdu[35] & 31;
    if (interval < 6 || interval > 3200 || latency > 499 || timeout < 10 || timeout > 3200 ||
        (latency + 1) * interval >= 4 * timeout || pdu[21] < 1 || pdu[21] > 8 ||
        pdu[21] >= interval || lduw_le_p(pdu + 22) > interval || (pdu[34] & 0xe0) || hop < 5 || hop > 16) {
        return false;
    }
    unsigned channels = 0;
    for (unsigned i = 30; i < 35; i++) {
        for (unsigned j = 0; j < 8; j++) { channels += (pdu[i] >> j) & 1; }
    }
    if (channels < 2) { return false; }
    uint32_t aa = ldl_le_p(pdu + 14), difference = aa ^ 0x8e89bed6u;
    if (!difference || !(difference & (difference - 1)) ||
        (pdu[14] == pdu[15] && pdu[14] == pdu[16] && pdu[14] == pdu[17])) { return false; }
    unsigned run = 1, transitions = 0, top_transitions = 0;
    for (unsigned i = 1; i < 32; i++) {
        if (((aa >> i) & 1) == ((aa >> (i - 1)) & 1)) { if (++run > 6) { return false; } }
        else { run = 1; transitions++; if (i >= 27) { top_transitions++; } }
    }
    return transitions <= 24 && top_transitions >= 2;
}

bool arcs_bluetooth_receive(ArcsBluetooth *s, const uint8_t *pdu, unsigned length,
                            unsigned channel, uint32_t access_address, bool crc_valid)
{
    bool data = channel < 37;
    if (!crc_valid || length < 2 || length != pdu[1] + 2 || channel > 39 || !(s->ble[0] & 0x100) ||
        timer_pending(s->reception) || timer_pending(s->scan_response) || timer_pending(s->data_response) ||
        (data ? (pdu[1] > 251 || (pdu[0] & 0xe0) || !(pdu[0] & 3) || (!pdu[1] && (pdu[0] & 3) != 1)) :
         (access_address != 0x8e89bed6u || ((pdu[0] & 0x3f) != 3 && (pdu[0] & 0x3f) != 5) ||
          ((pdu[0] & 15) == 3 ? pdu[1] != 12 : !connection_valid(pdu, length))))) {
        s->rx_filtered++; return false;
    }
    uint64_t now = ticks(s), duration = (length + 8) * 16;
    for (unsigned i = 0; i < 16; i++) {
        ArcsBTActivity *a = &s->activities[i];
        if (a->classic || !a->started || !timer_pending(a->event) || now < a->receive_ready || a->end - now <= duration) { continue; }
        uint32_t cs = a->cs;
        if (a->connection != data) { continue; }
        if (data) {
            if ((read16(s, cs) & 31) != 3 || a->channel != channel ||
                s->links[a->link].access_address != access_address ||
                (!a->received_in_event && now >= a->window_end)) { continue; }
        } else {
            if ((read16(s, cs) & 31) != 4 || (read16(s, cs + 6) & 3) ||
                !(read16(s, cs + 0x36) & (0x20 << (channel - 37)))) { continue; }
            uint32_t txd = EM + 4u * (read16(s, cs + 0x24) & 0x3fff);
            if ((pdu[0] & 0x80) != ((read16(s, txd + 2) & 0x40) << 1)) { continue; }
            uint8_t address[6]; em_read(s, cs + 8, address, 6);
            if (memcmp(pdu + 8, address, 6)) { continue; }
        }
        memcpy(s->received, pdu, length); s->received_length = length;
        s->receive_channel = channel; s->receive_index = i; s->receive_start = now;
        s->current_channel = channel;
        arm(s, s->reception, duration); return true;
    }
    s->rx_filtered++; return false;
}

static void activity_submit(ArcsBluetooth *s, unsigned index)
{
    ArcsBTActivity *a = &s->activities[index];
    if (a->owned) { activity_fail(s, "ET slot still owned by controller or FIFO"); }
    uint32_t address = EM + index * 16;
    unsigned control = read16(s, address) & 0x3f;
    if (control != 1 && control != 2) {
        activity_fail(s, "ET requires READY BR/EDR or legacy BLE mode");
    }
    uint32_t hs = read16(s, address + 2) | (uint32_t)read16(s, address + 4) << 16;
    unsigned fine = read16(s, address + 6);
    if (hs > 0xfffffff || fine > 624) { activity_fail(s, "invalid activity time target"); }
    uint64_t target = (uint64_t)hs * 625 + 624 - fine;
    uint64_t delay = (target + PERIOD - ticks(s) % PERIOD) % PERIOD;
    if (!delay || delay > PERIOD / 2) { delay = 1; }
    a->owned = true; a->started = false; a->cs = 0;
    a->classic = control == 1;
    activity_status(a, 1); s->submitted++;
    arm(s, a->event, delay);
}

static void target_expire(void *opaque)
{
    ArcsBTTarget *t = opaque;
    t->bt->pending |= 0x20u << t->index; irq(t->bt);
}

static void reset_controller(ArcsBluetooth *s)
{
    memset(s->dm, 0, sizeof(s->dm));
    for (unsigned i = 0; i < 3; i++) { timer_del(s->targets[i].event); }
    for (unsigned i = 0; i < 16; i++) {
        ArcsBTActivity *a = &s->activities[i];
        timer_del(a->event); timer_del(a->br_tx);
        a->owned = a->started = false; a->cs = 0;
    }
    timer_del(s->reception); timer_del(s->scan_response); timer_del(s->data_response);
    timer_del(s->aes_event);
    timer_del(s->br_reception); timer_del(s->br_response);
    timer_del(s->br_ab_load);
    s->classic[0x130 / 4] &= ~0x10001000u;
    for (unsigned i = 0; i < G_N_ELEMENTS(s->synchronous); i++) {
        ArcsBTSynchronous *c = &s->synchronous[i];
        timer_del(c->audio); timer_del(c->boundary);
        c->active = c->received = c->transmitted = c->acknowledged = false;
        c->cs = c->slot = 0;
        memset(&c->packet, 0, sizeof(c->packet));
        listenai_cvsd_pcm_reset(&c->cvsd_rx);
        listenai_cvsd_pcm_reset(&c->cvsd_tx);
    }
    memset(s->br_links, 0, sizeof(s->br_links));
    s->br_received = s->br_filtered = s->br_no_space = s->br_invalid = 0;
    memset(s->aes_key, 0, sizeof(s->aes_key));
    memset(s->aes_input, 0, sizeof(s->aes_input));
    s->aes_address = 0;
    memset(s->links, 0, sizeof(s->links));
    s->tx_acknowledged = s->retransmissions = 0;
    s->current_channel = 0; s->channel_status_reads = 0;
    s->rx_accepted = s->rx_no_space = s->rx_invalid = s->rx_filtered = 0;
    s->fifo_head = s->fifo_count = 0; s->submitted = s->completed = 0;
    s->classic_pending = 0;
    s->pending = 0; irq(s); clock_arm(s);
    /* Software reset deliberately retains the free-running epoch and latch. */
}

static void target_arm(ArcsBluetooth *s, unsigned i, uint32_t fine)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint64_t target = (uint64_t)s->dm[(0xe8 + 8 * i) / 4] * 625 + 624 - fine;
    uint64_t delta = (target + PERIOD - ticks(s) % PERIOD) % PERIOD;
    if (!delta || delta > PERIOD / 2) { delta = 1; }
    uint64_t delay = delta * 500 - (now - s->epoch) % 500;
    timer_del(s->targets[i].event);
    if (delay <= INT64_MAX - now) { timer_mod(s->targets[i].event, now + delay); }
}

/* The combined BLE/BR driver programs both banks before selecting activities.
 * These fields configure the classic radio and eSCO slots. They do not post
 * an activity or generate a completion. DM scheduling checks the CS mode. */
static uint32_t classic_config_mask(hwaddr off)
{
    if (off >= 0x610 && off <= 0x668) {
        switch ((off - 0x610) % 0x20) {
        case 0: return 0x8000ffff; /* CHANCNTL, TOG is read-only. */
        case 4: return 0x00cfffff; /* MUTECNTL */
        case 8: case 12: return 0x3fff3fff; /* EM pointers in 32-bit units. */
        case 16: return 0x00ff003f; /* LTCNTL */
        case 20: return 0xbfff3fff; /* TRCNTL */
        case 24: return 0x7ff; /* DAYCNT */
        default: return 0;
        }
    }
    switch (off) {
    case 0x400: return CLASSIC_SCAN_ABORT | CLASSIC_PAGE_INQ_ABORT | 0x0000013f; /* LSBTCNTL */
    case 0x40c: return 0x0001ff17; /* INTCNTL0 */
    case 0x428: return 0x00003fff; /* CURRENTRXDESCPTR */
    case 0x478: return 0x070f3fff; /* RADIOCNTL2 */
    case 0x47c: return 0x3f7f3f07; /* RADIOCNTL3 */
    case 0x48c: return 0x00ff7fff; /* RADIOPWRUPDN */
    case 0x490: return 0xff007f7f; /* RADIOTXRXTIM */
    case 0x4a4: return 0x3fff3fff; /* SPIPTRCNTL1 */
    case 0x4d0: return 0x00030000; /* RF test CRC/whitening options, no test mode. */
    case 0x530: return 0xd7ffd7ff; /* ABTRAINCNTL */
    case 0x534: return 0x0001b7ff; /* EDRCNTL */
    /* Clock/phase-shift execution requires a classic link. */
    case 0x540: return 0x07ff1ff6; /* PCACNTL0, phase/auto correction off */
    case 0x544: return 0x00ff07ff; /* PCACNTL1, clock shift off */
    case 0x550: return 0xff3fffff; /* COEXIFCNTL0 */
    case 0x558: return 0x00000f0f; /* COEXIFCNTL2 */
    case 0x670: case 0x674: case 0x678: return 0x00338f81; /* AUDIOCNTL */
    case 0x680: return 0x0000037f; /* PCMGENCNTL */
    default: return 0;
    }
}

static uint64_t read_reg(void *opaque, hwaddr off, unsigned size)
{
    ArcsBluetooth *s = opaque;
    if (size != 4 || (off & 3)) { goto invalid; }
    if (off >= 0x800 && off < 0xa00) {
        hwaddr ble = off - 0x800;
        if (ble == 0x10 || ble == 0x14 || ble == 0x60) { return 0; }
        if (ble_register(ble)) { return s->ble[ble / 4]; }
        goto invalid;
    }
    if (off == 0x410) { return s->classic_pending; }
    if (off == 0x414) { return 0; }
    if (classic_config_mask(off)) { return s->classic[(off - 0x400) / 4]; }
    switch (off) {
    case 0: case 0x10: case 0x14: case 0x20: case 0x60: case 0x110:
        return 0; /* Command reads do not alias completion or protocol errors. */
    case 0x1c: return (s->pending & ((s->dm[0x18 / 4] & 1) ? ~0u : ~1u)) |
                       (s->fifo_count ? 0x8000 : 0);
    case 0x24: return s->fifo_count ? s->fifo[s->fifo_head] : 0;
    case 0x100: return s->sampled_hs;
    case 0x104: return s->sampled_fine;
    }
    if (dm_register(off)) { return s->dm[off / 4]; }
invalid:
    arcs_soc_fail(s->soc, BASE + off, size, false, 0);
}

static void write_reg(void *opaque, hwaddr off, uint64_t value, unsigned size)
{
    ArcsBluetooth *s = opaque;
    if (size != 4 || (off & 3)) { goto invalid; }
    if (off >= 0x800 && off < 0xa00) {
        hwaddr ble = off - 0x800;
        if (ble == 0x14) { return; } /* W1C with no modeled BLE error source. */
        if (!ble_register(ble)) { goto invalid; }
        if (ble == 0) {
            if (value & (0x7f000000u & ~(ADVERT_ABORT | SCAN_ABORT))) { goto invalid; }
            if (value & 0x80000000) { memset(s->ble, 0, sizeof(s->ble)); return; }
            if (value & ADVERT_ABORT) {
                for (unsigned i = 0; i < G_N_ELEMENTS(s->activities); i++) {
                    ArcsBTActivity *a = &s->activities[i];
                    if (!a->classic && a->owned && a->started && !a->connection && timer_pending(a->event)) {
                        activity_end(a);
                    }
                }
            }
            /* Abort commands apply to the current event and self-clear. Future
             * descriptors and connection events retain their timers/ownership.
             * Scanning CS formats are rejected at start, so SCAN_ABORT is idle. */
            value &= ~(ADVERT_ABORT | SCAN_ABORT);
        }
        s->ble[ble / 4] = value; return;
    }
    if (off == 0x414) { s->classic_pending &= ~value; irq(s); return; }
    uint32_t mask = classic_config_mask(off);
    if (mask) {
        if (value & ~mask) { goto invalid; }
        /* The external synchronous PCM port is separate from the EM voice
         * buffers. Its disabled configuration is used by link teardown;
         * enabling an unconnected, unimplemented PCM port must not succeed. */
        if (off == 0x680 && (value & 1)) { goto invalid; }
        if (off >= 0x610 && off <= 0x650 && (off - 0x610) % 0x20 == 0) {
            ArcsBTSynchronous *c = &s->synchronous[(off - 0x610) / 0x20];
            uint32_t *r = sync_registers(c);
            if (!(value & 0x4000)) {
                timer_del(c->audio); timer_del(c->boundary);
                c->active = c->received = c->transmitted = c->acknowledged = false;
                c->cs = c->slot = 0;
                memset(&c->packet, 0, sizeof(c->packet));
                listenai_cvsd_pcm_reset(&c->cvsd_rx);
                listenai_cvsd_pcm_reset(&c->cvsd_tx);
                value &= ~0x80000000u;
                for (unsigned i = 0; i < G_N_ELEMENTS(s->activities); i++) {
                    ArcsBTActivity *a = &s->activities[i];
                    if (a->owned && a->started && a->classic && a->synchronous &&
                        sync_channel(a) == c && timer_pending(a->event)) {
                        activity_end(a);
                    }
                }
            } else {
                if (c->active && (value & 0xffff) != (r[0] & 0xffff)) { goto invalid; }
                value = (value & ~0x80000000u) | (r[0] & 0x80000000u);
            }
        }
        if (off == 0x400 && !(value & 0x100)) {
            /* LSBTEN gates the link, not the shared DM event scheduler.
             * LS2684 measurements retain queued/active ET ownership and
             * retire it through the END FIFO even with LSBTEN clear.
             * Drop unfinished radio transfers, but do not manufacture an
             * immediate END, erase a latched IRQ or rewind the native clock.
             * Re-enabling cannot resurrect an interrupted packet. */
            timer_del(s->br_reception);
            timer_del(s->br_response);
            for (unsigned i = 0; i < G_N_ELEMENTS(s->activities); i++) {
                timer_del(s->activities[i].br_tx);
            }
        }
        if (off == 0x400 && (value & CLASSIC_PAGE_INQ_ABORT)) {
            for (unsigned i = 0; i < G_N_ELEMENTS(s->activities); i++) {
                ArcsBTActivity *a = &s->activities[i];
                unsigned format = a->cs ? read16(s, a->cs) & 31 : 0;
                if (a->classic && a->owned && a->started &&
                    timer_pending(a->event) && (format == 8 || format == 4 || format == 6)) {
                    activity_end(a);
                }
            }
            value &= ~CLASSIC_PAGE_INQ_ABORT;
        }
        if (off == 0x400 && (value & CLASSIC_SCAN_ABORT)) {
            for (unsigned i = 0; i < G_N_ELEMENTS(s->activities); i++) {
                ArcsBTActivity *a = &s->activities[i];
                if (a->classic && a->owned && a->started && timer_pending(a->event)) {
                    activity_end(a);
                }
            }
            value &= ~CLASSIC_SCAN_ABORT;
        }
        s->classic[(off - 0x400) / 4] = value;
        if (off == 0x530) {
            if (value & 0x10001000) { arm(s, s->br_ab_load, 1); }
            else { timer_del(s->br_ab_load); }
        }
        if (off == 0x40c) { irq(s); }
        return;
    }
    switch (off) {
    case 0:
        /* A master reset may also pulse the time generator and radio reset
         * lines. The standalone master reset retains the DM time origin. */
        if ((value & ~0xd8000000u) ||
            ((value & 0x50000000) && !(value & 0x80000000))) { goto invalid; }
        if (value & 0x80000000) {
            reset_controller(s);
            if (value & 0x40000000) {
                s->epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
                s->sampled_hs = 0; s->sampled_fine = 624; clock_arm(s);
            }
        }
        if (value & 0x08000000) { s->pending |= 8; irq(s); }
        return;
    case 0x14: return;
    case 0x20:
        if ((value & 0x8000) && s->fifo_count) {
            uint32_t record = s->fifo[s->fifo_head];
            s->fifo_head = (s->fifo_head + 1) % G_N_ELEMENTS(s->fifo); s->fifo_count--;
            if (record & 2) { s->activities[(record >> 24) & 15].owned = false; }
        }
        s->pending &= ~value; irq(s);
        if (value & 1) { clock_arm(s); }
        return;
    case 0x110:
        if ((value & ~UINT64_C(15)) != 0x80000000u) { goto invalid; }
        activity_submit(s, value & 15); return;
    case 0x100:
        if (value & 0x70000000) { goto invalid; }
        if (value & 0x80000000) {
            uint64_t now = ticks(s);
            s->sampled_hs = (now / 625) & 0xfffffff;
            s->sampled_fine = 624 - now % 625;
        }
        return;
    }
    if (!dm_register(off)) { goto invalid; }
    if (off >= 0xb0 && off <= 0xc4) {
        if (timer_pending(s->aes_event) || (off == 0xc4 && value > 0x3fff) ||
            (off == 0xb0 && (value & ~1u))) {
            goto invalid;
        }
        if (off == 0xb0 && (value & 1)) {
            s->aes_address = EM + 4 * s->dm[0xc4 / 4];
            check_em(s, s->aes_address, 32);
            em_read(s, s->aes_address, s->aes_input, 16);
            for (unsigned i = 0; i < 4; i++) {
                stl_le_p(s->aes_key + 4 * i, s->dm[(0xb4 + 4 * i) / 4]);
            }
            timer_mod(s->aes_event,
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000);
        }
    }
    if (off == 0x2c && value) { goto invalid; }
    if (off == 0x30 && (value & ~0x80000000u)) { goto invalid; }
    if (off >= 0xe8 && off <= 0xfc) {
        unsigned i = (off - 0xe8) / 8;
        if (!(off & 4)) {
            if (value > 0xfffffff) { goto invalid; }
            timer_del(s->targets[i].event);
        } else {
            if (value > 624) { goto invalid; }
            target_arm(s, i, value);
        }
    }
    s->dm[off / 4] = value;
    if (off == 0x18) { irq(s); clock_arm(s); }
    return;
invalid:
    arcs_soc_fail(s->soc, BASE + off, size, true, value);
}

static const MemoryRegionOps ops = {
    .read = read_reg, .write = write_reg, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4, .unaligned = true },
    .impl = { .min_access_size = 1, .max_access_size = 4, .unaligned = true },
};

/* Original libble lld_con_link_opt reads bits 6:1 into g_ble_channel.
 * This legacy diagnostic view exposes the functional channel, not RF state.
 * No other registers of this undocumented legacy bank are inferred. */
static uint64_t channel_read(void *opaque, hwaddr off, unsigned size)
{
    ArcsBluetooth *s = opaque;
    if (off != 0x1c || size != 4) { arcs_soc_fail(s->soc, 0x43010000 + off, size, false, 0); }
    if (!s->channel_status_reads++) {
        warn_report("ARCS legacy BLE channel diagnostic uses the logical channel; RF status is not modeled");
    }
    return s->current_channel << 1;
}

static void channel_write(void *opaque, hwaddr off, uint64_t value, unsigned size)
{
    ArcsBluetooth *s = opaque;
    arcs_soc_fail(s->soc, 0x43010000 + off, size, true, value);
}

static const MemoryRegionOps channel_ops = {
    .read = channel_read, .write = channel_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4, .unaligned = true },
    .impl = { .min_access_size = 1, .max_access_size = 4, .unaligned = true },
};

void arcs_bluetooth_init(ArcsSoC *soc)
{
    ArcsBluetooth *s = &soc->bluetooth; s->soc = soc;
    for (unsigned i = 0; i < 3; i++) {
        s->targets[i].bt = s; s->targets[i].index = i;
        s->targets[i].event = timer_new_ns(QEMU_CLOCK_VIRTUAL, target_expire, &s->targets[i]);
        s->synchronous[i].bt = s; s->synchronous[i].index = i;
        s->synchronous[i].audio = timer_new_ns(QEMU_CLOCK_VIRTUAL, sync_audio, &s->synchronous[i]);
        s->synchronous[i].boundary = timer_new_ns(QEMU_CLOCK_VIRTUAL, sync_boundary, &s->synchronous[i]);
    }
    for (unsigned i = 0; i < 16; i++) {
        s->activities[i].bt = s; s->activities[i].index = i;
        s->activities[i].event = timer_new_ns(QEMU_CLOCK_VIRTUAL, activity_advance, &s->activities[i]);
        s->activities[i].br_tx = timer_new_ns(QEMU_CLOCK_VIRTUAL, br_inquiry_tx, &s->activities[i]);
    }
    s->br_response = timer_new_ns(QEMU_CLOCK_VIRTUAL, br_response, s);
    s->br_ab_load = timer_new_ns(QEMU_CLOCK_VIRTUAL, br_ab_load_complete, s);
    s->br_reception = timer_new_ns(QEMU_CLOCK_VIRTUAL, br_receive_complete, s);
    s->reception = timer_new_ns(QEMU_CLOCK_VIRTUAL, receive_complete, s);
    s->scan_response = timer_new_ns(QEMU_CLOCK_VIRTUAL, scan_response, s);
    s->data_response = timer_new_ns(QEMU_CLOCK_VIRTUAL, data_response, s);
    s->aes_event = timer_new_ns(QEMU_CLOCK_VIRTUAL, aes_complete, s);
    s->clock_event = timer_new_ns(QEMU_CLOCK_VIRTUAL, clock_expire, s);
    memory_region_init_io(&s->io, OBJECT(soc), &ops, s, "arcs-bluetooth-control", 0x1000);
    memory_region_add_subregion(get_system_memory(), BASE, &s->io);
    memory_region_init_io(&s->channel_io, OBJECT(soc), &channel_ops, s, "arcs-ble-logical-channel-diagnostic", 0x20);
    memory_region_add_subregion(get_system_memory(), 0x43010000, &s->channel_io);
}

void arcs_bluetooth_reset(ArcsSoC *soc)
{
    ArcsBluetooth *s = &soc->bluetooth;
    reset_controller(s); memset(s->ble, 0, sizeof(s->ble));
    s->epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    memset(s->classic, 0, sizeof(s->classic));
    s->classic[0x130 / 4] = 0x01000100;
    for (unsigned i = 0; i < G_N_ELEMENTS(s->synchronous); i++) {
        uint32_t *r = sync_registers(&s->synchronous[i]);
        r[1] = 0xa0000; r[4] = 0x10000;
        s->classic[(0x270 + i * 4) / 4] = 0x310000;
    }
    s->sampled_hs = 0; s->sampled_fine = 624; clock_arm(s);
}
