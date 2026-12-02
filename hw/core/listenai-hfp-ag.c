/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "hw/core/listenai-hfp-ag.h"

#define SDU_MAX 2048
#define RF_QUEUE 16

typedef struct Channel {
    uint16_t remote, psm, mtu;
    bool local_config, remote_config, ready;
} Channel;
typedef struct RFMessage {
    uint8_t dlci, control, length, data[127];
    bool command;
} RFMessage;
struct ListenaiHFPAG {
    void (*emit)(void *, unsigned, const uint8_t *, unsigned);
    void *opaque;
    const char *error;
    char diagnostic[128];
    Channel channels[2]; /* local dynamic CIDs 0x40, 0x41 */
    uint8_t rx[SDU_MAX], at[512], ident, pending[2], dlci;
    unsigned rx_length, at_length, credits, head, count, codec;
    RFMessage queue[RF_QUEUE];
    bool started, slc, codec_msbc, codec_negotiation;
    bool reporting, clip;
    unsigned call, callsetup, speaker_gain, microphone_gain;
};

static void fail(ListenaiHFPAG *s, const char *reason)
{
    s->error = reason; s->slc = false; s->codec = 0;
    s->rx_length = s->at_length = s->count = 0;
}

static void send_sdu(ListenaiHFPAG *s, unsigned cid, const uint8_t *p, unsigned n)
{
    if (s->error) { return; }
    if (n > SDU_MAX - 4) { fail(s, "HFP L2CAP SDU too large"); return; }
    for (unsigned i = 0; i < 2; i++) {
        if (s->channels[i].remote == cid && n > s->channels[i].mtu) {
            fail(s, "HFP L2CAP peer MTU exceeded"); return;
        }
    }
    uint8_t raw[SDU_MAX];
    stw_le_p(raw, n); stw_le_p(raw + 2, cid); memcpy(raw + 4, p, n);
    for (unsigned i = 0; i < n + 4; i += 17) {
        s->emit(s->opaque, i ? 1 : 2, raw + i, MIN(17, n + 4 - i));
    }
}

static uint8_t send_signal(ListenaiHFPAG *s, unsigned code, unsigned ident,
                       const uint8_t *p, unsigned n)
{
    uint8_t raw[48];
    if (n > sizeof(raw) - 4) { fail(s, "HFP signaling message too large"); return 0; }
    if (!ident) { s->ident = s->ident % 255 + 1; ident = s->ident; }
    raw[0] = code; raw[1] = ident; stw_le_p(raw + 2, n); memcpy(raw + 4, p, n);
    send_sdu(s, 1, raw, n + 4);
    return ident;
}

static uint8_t fcs(const uint8_t *p, unsigned n)
{
    uint8_t v = 255;
    for (unsigned i = 0; i < n; i++) {
        v ^= p[i];
        for (unsigned bit = 0; bit < 8; bit++) { v = (v >> 1) ^ (v & 1 ? 0xe0 : 0); }
    }
    return 255 - v;
}

static void rf_send(ListenaiHFPAG *s, unsigned dlci, unsigned control,
                     const uint8_t *p, unsigned n, bool command, int credit)
{
    if (s->error) { return; }
    if (n > 127) { fail(s, "HFP RFCOMM frame too large"); return; }
    if (dlci && (control & 0xef) == 0xef && n) {
        if (!s->credits) {
            if (s->count == RF_QUEUE || credit >= 0) { fail(s, "HFP credit queue overflow"); return; }
            RFMessage *m = &s->queue[(s->head + s->count++) % RF_QUEUE];
            *m = (RFMessage){ .dlci = dlci, .control = control, .length = n, .command = command };
            memcpy(m->data, p, n); return;
        }
        s->credits--;
    }
    uint8_t raw[132];
    raw[0] = (dlci << 2) | 1 | (command ? 2 : 0);
    raw[1] = control; raw[2] = n * 2 + 1;
    unsigned pos = 3;
    if (credit >= 0) { raw[pos++] = credit; }
    memcpy(raw + pos, p, n); pos += n;
    raw[pos++] = fcs(raw, (control & 0xef) == 0xef ? 2 : 3);
    send_sdu(s, s->channels[1].remote, raw, pos);
}

static void mcc(ListenaiHFPAG *s, unsigned kind, const uint8_t *p, unsigned n, bool command)
{
    uint8_t raw[32];
    if (n > sizeof(raw) - 2) { fail(s, "HFP RFCOMM command too large"); return; }
    raw[0] = kind | 1 | (command ? 2 : 0); raw[1] = n * 2 + 1;
    memcpy(raw + 2, p, n); rf_send(s, 0, 0xef, raw, n + 2, true, -1);
}

static bool decimal(const char *p, unsigned maximum, unsigned *result)
{
    unsigned value = 0;
    if (!*p) { return false; }
    for (; *p; p++) {
        if (*p < '0' || *p > '9' || value > maximum / 10) { return false; }
        value = value * 10 + *p - '0';
        if (value > maximum) { return false; }
    }
    *result = value;
    return true;
}

static void at_output(ListenaiHFPAG *s, const char *text)
{
    g_autofree char *output = g_strdup_printf("\r\n%s\r\n", text);
    unsigned n = strlen(output);
    unsigned chunk = MIN(100, s->channels[1].mtu - 4);
    for (unsigned i = 0; i < n; i += chunk) {
        rf_send(s, s->dlci, 0xef, (uint8_t *)output + i, MIN(chunk, n - i), true, -1);
    }
}

static void at_line(ListenaiHFPAG *s, const char *line)
{
    const char *reply = "ERROR";
    g_autofree char *dynamic = NULL;
    unsigned gain;
    bool changed = false;
    if (g_str_has_prefix(line, "AT+BRSF=") && decimal(line + 8, 65535, &gain)) {
        s->codec_negotiation = (gain & 128) != 0;
        reply = "+BRSF: 512\r\n\r\nOK";
    }
    else if (g_str_has_prefix(line, "AT+BAC=")) {
        /* HFP 1.8 codec IDs, not a substring match (e.g. codec 12). */
        g_auto(GStrv) codecs = g_strsplit(line + 7, ",", -1);
        bool cvsd = false, msbc = false, valid = true;
        for (unsigned i = 0; codecs[i]; i++) {
            if (!strcmp(codecs[i], "1")) { cvsd = true; }
            else if (!strcmp(codecs[i], "2")) { msbc = true; }
            else { valid = false; }
        }
        if (valid && cvsd) { s->codec_msbc = msbc; reply = "OK"; }
    } else if (!strcmp(line, "AT+BCS=2") && s->slc && s->codec_msbc) {
        s->codec = 2; reply = "OK";
    } else if (!strcmp(line, "AT+BCS=1") && s->slc && !s->codec_msbc) {
        s->codec = 1; reply = "OK";
    } else if (!strcmp(line, "AT+BCC") && s->slc) {
        reply = s->codec_msbc ? "OK\r\n\r\n+BCS: 2" :
                s->codec_negotiation ? "OK\r\n\r\n+BCS: 1" : "OK";
    } else if (!strcmp(line, "AT+CLIP=1") || !strcmp(line, "AT+CLIP=0")) {
        s->clip = line[8] == '1'; reply = "OK";
    } else if (s->slc && !strcmp(line, "ATA") && s->callsetup == 1) {
        s->call = 1; s->callsetup = 0; changed = true; reply = "OK";
    } else if (s->slc && !strcmp(line, "AT+CHUP") && (s->call || s->callsetup)) {
        s->call = s->callsetup = 0; changed = true; reply = "OK";
    } else if (s->slc && (g_str_has_prefix(line, "AT+VGS=") ||
                         g_str_has_prefix(line, "AT+VGM=")) &&
               decimal(line + 7, 15, &gain)) {
        if (line[5] == 'S') { s->speaker_gain = gain; }
        else { s->microphone_gain = gain; }
        reply = "OK";
    }
    else if (!strcmp(line, "AT+CIND=?")) {
        reply = "+CIND: (\"service\",(0,1)),(\"call\",(0,1)),(\"callsetup\",(0-3)),"
                "(\"callheld\",(0-2)),(\"signal\",(0-5)),(\"roam\",(0,1)),(\"battchg\",(0-5))\r\n\r\nOK";
    } else if (!strcmp(line, "AT+CIND?")) {
        dynamic = g_strdup_printf("+CIND: 1,%u,%u,0,5,0,5\r\n\r\nOK", s->call, s->callsetup);
        reply = dynamic;
    }
    else if (!strcmp(line, "AT+CMER=3,0,0,1")) {
        s->slc = s->reporting = true;
        if (s->codec_msbc) { reply = "OK\r\n\r\n+BCS: 2"; }
        else if (s->codec_negotiation) { reply = "OK\r\n\r\n+BCS: 1"; }
        else { s->codec = 1; reply = "OK"; }
    }
    at_output(s, reply);
    if (changed && s->reporting) {
        g_autofree char *indicators = g_strdup_printf("+CIEV: 2,%u\r\n\r\n+CIEV: 3,%u",
                                                     s->call, s->callsetup);
        at_output(s, indicators);
    }
}

static void rf_receive(ListenaiHFPAG *s, const uint8_t *p, unsigned n)
{
    if (n < 4 || !(p[0] & 1) || !(p[2] & 1)) { goto invalid; }
    unsigned dlci = p[0] >> 2, control = p[1], length = p[2] >> 1;
    unsigned extra = dlci && control == 0xff;
    if (n != length + 4 + extra || fcs(p, (control & 0xef) == 0xef ? 2 : 3) != p[n - 1]) {
        goto invalid;
    }
    if (extra) {
        if (s->credits + p[3] > 4096) { fail(s, "Excessive HFP credit grant"); return; }
        s->credits += p[3];
        while (s->credits && s->count) {
            RFMessage m = s->queue[s->head];
            s->head = (s->head + 1) % RF_QUEUE; s->count--;
            rf_send(s, m.dlci, m.control, m.data, m.length, m.command, -1);
        }
    }
    p += 3 + extra;
    if (control == 0x73) {
        if (!dlci) { mcc(s, 0x80, (uint8_t[]){s->dlci, 0xf0, 7, 0, 127, 0, 0, 15}, 8, true); }
        else if (dlci == s->dlci) { mcc(s, 0xe0, (uint8_t[]){(dlci << 2) | 3, 0x8d}, 2, true); }
        else { goto invalid; }
    } else if ((control & 0xef) == 0xef) {
        if (!dlci) {
            if (length < 2 || !(p[1] & 1) || (p[1] >> 1) != length - 2) { goto invalid; }
            unsigned kind = p[0] & 0xfc;
            bool command = p[0] & 2;
            if (kind == 0x80) {
                if (command || length != 10 || p[2] != s->dlci || p[3] != 0xe0) { goto invalid; }
                s->credits = p[9];
                rf_send(s, s->dlci, 0x3f, NULL, 0, true, -1);
            } else if (kind == 0xe0 && command) { mcc(s, kind, p + 2, length - 2, false); }
            else if (command) { mcc(s, 0x10, p, 1, false); }
        } else {
            if (dlci != s->dlci) { goto invalid; }
            if (length) { rf_send(s, dlci, 0xff, NULL, 0, true, 1); }
            for (unsigned i = 0; i < length; i++) {
                if (p[i] == '\n') { continue; }
                if (p[i] == '\r') {
                    s->at[s->at_length] = 0;
                    if (s->at_length) { at_line(s, (char *)s->at); }
                    s->at_length = 0;
                } else {
                    if (p[i] < 0x20 || p[i] > 0x7e || s->at_length >= sizeof(s->at) - 1) { goto invalid; }
                    s->at[s->at_length++] = p[i];
                }
            }
        }
    } else if (control == 0x53) {
        rf_send(s, dlci, 0x73, NULL, 0, false, -1);
        fail(s, "Remote HFP RFCOMM disconnected");
    } else { goto invalid; }
    return;
invalid:
    fail(s, "Invalid HFP RFCOMM frame");
}

typedef struct Element { unsigned kind, begin, end; uint32_t value; } Element;
static bool element(const uint8_t *p, unsigned size, unsigned *at, Element *e)
{
    if (*at >= size) { return false; }
    unsigned tag = p[(*at)++], width = tag & 7, length;
    e->kind = tag >> 3; e->value = 0;
    if (!e->kind) { length = 0; }
    else if (width < 5) { length = 1u << width; }
    else {
        width = 1u << (width - 5);
        if (width > size - *at) { return false; }
        length = 0;
        for (unsigned i = 0; i < width; i++) { length = length * 256 + p[(*at)++]; }
    }
    if (length > size - *at) { return false; }
    e->begin = *at; e->end = *at + length;
    if (e->kind == 1 || e->kind == 3) {
        if (length > 4) { return false; }
        for (unsigned i = 0; i < length; i++) { e->value = e->value * 256 + p[*at + i]; }
    }
    *at = e->end; return true;
}

static void sdp(ListenaiHFPAG *s, const uint8_t *p, unsigned n)
{
    if (n < 8 || p[0] != 7 || lduw_be_p(p + 1) != 1 || lduw_be_p(p + 3) != n - 5) { goto invalid; }
    unsigned count = lduw_be_p(p + 5);
    if (count + 8 != n || p[n - 1]) { goto invalid; }
    p += 7; n = count;
    unsigned at = 0; Element top, record, id, value, protocol, uuid, channel;
    if (!element(p, n, &at, &top) || top.kind != 6 || at != n) { goto invalid; }
    at = top.begin;
    while (at < top.end) {
        if (!element(p, top.end, &at, &record) || record.kind != 6) { goto invalid; }
        unsigned a = record.begin;
        while (a < record.end) {
            if (!element(p, record.end, &a, &id) || id.kind != 1 ||
                !element(p, record.end, &a, &value)) { goto invalid; }
            if (id.value != 4) { continue; }
            if (value.kind != 6) { goto invalid; }
            unsigned b = value.begin;
            while (b < value.end) {
                if (!element(p, value.end, &b, &protocol) || protocol.kind != 6) { goto invalid; }
                unsigned c = protocol.begin;
                if (!element(p, protocol.end, &c, &uuid) || uuid.kind != 3) { goto invalid; }
                if (uuid.value != 3) { continue; }
                if (!element(p, protocol.end, &c, &channel) || channel.kind != 1 ||
                    channel.value < 1 || channel.value > 30) { goto invalid; }
                s->dlci = channel.value * 2;
            }
        }
    }
    if (!s->dlci) { fail(s, "Remote HFP service has no RFCOMM channel"); return; }
    s->pending[1] = send_signal(s, 2, 0, (uint8_t[]){3, 0, 0x41, 0}, 4);
    return;
invalid:
    fail(s, "Invalid or unsupported HFP SDP response");
}

static void ready(ListenaiHFPAG *s, unsigned index)
{
    Channel *c = &s->channels[index];
    if (c->ready || !c->local_config || !c->remote_config) { return; }
    c->ready = true;
    if (index) { rf_send(s, 0, 0x3f, NULL, 0, true, -1); }
    else {
        static const uint8_t request[] = {6,0,1,0,15,0x35,3,0x19,0x11,0x1e,2,0,0x35,5,0x0a,0,0,0xff,0xff,0};
        send_sdu(s, c->remote, request, sizeof(request));
    }
}

static void signaling(ListenaiHFPAG *s, const uint8_t *p, unsigned n)
{
    unsigned last_code = 0, last_length = 0, local_cid = 0, result = 0;
    while (n && !s->error) {
        if (n < 4 || !p[1]) { goto invalid; }
        unsigned code = p[0], ident = p[1], length = lduw_le_p(p + 2);
        p += 4; n -= 4;
        last_code = code; last_length = length;
        if (n >= 2) { local_cid = lduw_le_p(p); }
        if (n >= 6) { result = lduw_le_p(p + 4); }
        if (length > n) { goto invalid; }
        uint8_t response[16];
        if (code == 10) {
            if (length != 2) { goto invalid; }
            unsigned kind = lduw_le_p(p), extra = kind == 2 ? 4 : kind == 3 ? 8 : 0;
            memset(response, 0, sizeof(response)); stw_le_p(response, kind);
            stw_le_p(response + 2, extra ? 0 : 1);
            if (kind == 3) { response[4] = 2; }
            send_signal(s, 11, ident, response, 4 + extra);
        } else if (code == 3) {
            if (length != 8) { goto invalid; }
            unsigned remote = lduw_le_p(p), local = lduw_le_p(p + 2), result = lduw_le_p(p + 4);
            if (result == 1) { p += length; n -= length; continue; }
            if (local < 0x40 || local > 0x41 || result || lduw_le_p(p + 6) ||
                remote < 0x40 || ident != s->pending[local - 0x40]) { goto invalid; }
            s->pending[local - 0x40] = 0;
            s->channels[local - 0x40] = (Channel){ .remote = remote, .psm = local == 0x40 ? 1 : 3, .mtu = 672 };
            stw_le_p(response, remote); stw_le_p(response + 2, 0);
            memcpy(response + 4, (uint8_t[]){1,2,0xa0,2}, 4);
            send_signal(s, 4, 0, response, 8);
        } else if (code == 4 || code == 5) {
            if (length < (code == 4 ? 4 : 6)) { goto invalid; }
            unsigned local = lduw_le_p(p);
            if (local < 0x40 || local > 0x41 || lduw_le_p(p + 2)) { goto invalid; }
            Channel *c = &s->channels[local - 0x40];
            if (!c->remote) { goto invalid; }
            if (code == 4) {
                unsigned pos = 4;
                while (pos < length) {
                    if (length - pos < 2 || p[pos + 1] > length - pos - 2) { goto invalid; }
                    if ((p[pos] & 0x7f) == 1) {
                        if (p[pos + 1] != 2 || lduw_le_p(p + pos + 2) < 48) { goto invalid; }
                        c->mtu = lduw_le_p(p + pos + 2);
                    } else if (!(p[pos] & 0x80)) { fail(s, "Unsupported HFP L2CAP option"); return; }
                    pos += p[pos + 1] + 2;
                }
                stw_le_p(response, c->remote); stw_le_p(response + 2, 0); stw_le_p(response + 4, 0);
                send_signal(s, 5, ident, response, 6); c->remote_config = true;
            } else {
                if (lduw_le_p(p + 4)) { goto invalid; }
                c->local_config = true;
            }
            ready(s, local - 0x40);
        } else if (code == 6) {
            if (length != 4) { goto invalid; }
            send_signal(s, 7, ident, p, 4);
        } else if (code != 11) {
            send_signal(s, 1, ident, (uint8_t[]){0,0}, 2);
        }
        p += length; n -= length;
    }
    return;
invalid:
    g_snprintf(s->diagnostic, sizeof(s->diagnostic),
        "Invalid HFP L2CAP signaling code=%u length=%u cid=%u result=%u",
        last_code, last_length, local_cid, result);
    fail(s, s->diagnostic);
}

void listenai_hfp_ag_receive(ListenaiHFPAG *s, unsigned llid, const uint8_t *p, unsigned n)
{
    if (s->error) { return; }
    if ((llid == 2 && s->rx_length) || (llid == 1 && !s->rx_length) ||
        (llid != 1 && llid != 2) || n > SDU_MAX - s->rx_length) {
        fail(s, "Invalid HFP L2CAP fragment"); return;
    }
    memcpy(s->rx + s->rx_length, p, n); s->rx_length += n;
    if (s->rx_length < 4) { return; }
    unsigned length = lduw_le_p(s->rx), cid = lduw_le_p(s->rx + 2);
    if (length + 4 > SDU_MAX || s->rx_length > length + 4) {
        fail(s, "Invalid HFP L2CAP length"); return;
    }
    if (s->rx_length < length + 4) { return; }
    s->rx_length = 0;
    if (cid == 1) { signaling(s, s->rx + 4, length); }
    else if (cid == 0x40 && s->channels[0].ready) { sdp(s, s->rx + 4, length); }
    else if (cid == 0x41 && s->channels[1].ready) { rf_receive(s, s->rx + 4, length); }
    else { fail(s, "Unknown HFP L2CAP channel"); }
}

ListenaiHFPAG *listenai_hfp_ag_new(void (*emit)(void *, unsigned, const uint8_t *, unsigned), void *opaque)
{
    ListenaiHFPAG *s = g_new0(ListenaiHFPAG, 1);
    s->emit = emit; s->opaque = opaque; return s;
}
void listenai_hfp_ag_reset(ListenaiHFPAG *s)
{
    void (*emit)(void *, unsigned, const uint8_t *, unsigned) = s->emit;
    void *opaque = s->opaque;
    memset(s, 0, sizeof(*s)); s->emit = emit; s->opaque = opaque;
}
void listenai_hfp_ag_start(ListenaiHFPAG *s)
{
    if (s->started || s->error) { return; }
    s->started = true; s->pending[0] = send_signal(s, 2, 0, (uint8_t[]){1,0,0x40,0}, 4);
}
void listenai_hfp_ag_free(ListenaiHFPAG *s) { g_free(s); }
const char *listenai_hfp_ag_error(ListenaiHFPAG *s) { return s->error; }
bool listenai_hfp_ag_ready(ListenaiHFPAG *s) { return s->slc; }
unsigned listenai_hfp_ag_codec(ListenaiHFPAG *s) { return s->codec; }

/* Explicit virtual-phone input. Network/call completion is never inferred
 * from Bluetooth connection or codec negotiation. */
bool listenai_hfp_ag_call(ListenaiHFPAG *s, const char *state)
{
    if (!s->slc || s->error) { return false; }
    unsigned call = s->call, setup = s->callsetup;
    if (!strcmp(state, "incoming") && !call && !setup) { setup = 1; }
    else if (!strcmp(state, "outgoing") && !call && !setup) { setup = 2; }
    else if (!strcmp(state, "alerting") && setup == 2) { setup = 3; }
    else if (!strcmp(state, "active") && setup) { call = 1; setup = 0; }
    else if (!strcmp(state, "idle")) { call = setup = 0; }
    else { return false; }
    if (s->reporting) {
        if (call != s->call) {
            g_autofree char *line = g_strdup_printf("+CIEV: 2,%u", call);
            at_output(s, line);
        }
        if (setup != s->callsetup) {
            g_autofree char *line = g_strdup_printf("+CIEV: 3,%u", setup);
            at_output(s, line);
        }
    }
    s->call = call; s->callsetup = setup;
    if (setup == 1) { at_output(s, "RING"); }
    return !s->error;
}

bool listenai_hfp_ag_gain(ListenaiHFPAG *s, bool microphone, unsigned gain)
{
    if (!s->slc || s->error || gain > 15) { return false; }
    g_autofree char *line = g_strdup_printf("+%s: %u", microphone ? "VGM" : "VGS", gain);
    at_output(s, line);
    return !s->error;
}

char *listenai_hfp_ag_status(ListenaiHFPAG *s)
{
    return g_strdup_printf("{\"call\":%u,\"callsetup\":%u,\"speaker_gain\":%u,"
                           "\"microphone_gain\":%u}",
                           s->call, s->callsetup, s->speaker_gain, s->microphone_gain);
}
