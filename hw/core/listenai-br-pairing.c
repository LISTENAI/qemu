/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "crypto/random.h"
#include "hw/core/listenai-br-crypto.h"
#include "hw/core/listenai-br-pairing.h"

enum { IO, PUBLIC_TX, PUBLIC_RX, PUBLIC_PARTS, COMMITMENT, NONCE, DHKEY, COMPLETE };

static void reverse(uint8_t *out, const uint8_t *in, unsigned n)
{
    for (unsigned i = 0; i < n; i++) { out[i] = in[n - i - 1]; }
}

static bool equal(const uint8_t *a, const uint8_t *b, unsigned n)
{
    unsigned different = 0;
    for (unsigned i = 0; i < n; i++) { different |= a[i] ^ b[i]; }
    return different == 0;
}

static void send_lmp(ListenaiBRPairing *s, uint8_t opcode, const uint8_t *p, unsigned n)
{
    uint8_t packet[17] = { opcode };
    assert(n <= 16);
    memcpy(packet + 1, p, n);
    s->emit(s->opaque, packet, n + 1);
}

static void accept_lmp(ListenaiBRPairing *s, uint8_t opcode)
{
    send_lmp(s, 6, &opcode, 1);
}

static int fail(ListenaiBRPairing *s, const char *error)
{
    s->error = error;
    s->enc_tx = s->enc_rx = s->encrypted = s->authenticated = false;
    memset(s->private_key, 0, sizeof(s->private_key));
    memset(s->dhkey, 0, sizeof(s->dhkey));
    memset(s->link_key, 0, sizeof(s->link_key));
    memset(s->session_key, 0, sizeof(s->session_key));
    return -1;
}

void listenai_br_pairing_clear(ListenaiBRPairing *s)
{
    memset(s, 0, sizeof(*s));
}

bool listenai_br_pairing_init(ListenaiBRPairing *s, const uint8_t local[6],
                              const uint8_t remote[6],
                              void (*emit)(void *, const uint8_t *, unsigned), void *opaque)
{
    listenai_br_pairing_clear(s);
    memcpy(s->local, local, 6); memcpy(s->remote, remote, 6);
    s->emit = emit; s->opaque = opaque;
    /* Rejection sampling over the P-192 scalar range; no fixed test key. */
    for (unsigned attempt = 0; attempt < 16; attempt++) {
        if (qcrypto_random_bytes(s->private_key, 24, NULL) < 0 ||
            qcrypto_random_bytes(s->nonce, 16, NULL) < 0 ||
            qcrypto_random_bytes(s->challenge, 16, NULL) < 0 ||
            qcrypto_random_bytes(s->random, 16, NULL) < 0) {
            fail(s, "Pairing random source failed"); return false;
        }
        if (listenai_br_public(s->private_key, s->public_key)) { return true; }
    }
    fail(s, "Pairing key generation failed"); return false;
}

static void authenticated(ListenaiBRPairing *s)
{
    /* Core Vol 2 H 5: legacy authentication may be one-way. A bonded
     * peripheral need not issue another AU_RAND. It must still answer our
     * fresh challenge correctly; possession of a stored key alone is not
     * authentication. Answer any reciprocal challenge if one arrives. */
    if (s->authenticated && (s->answered || s->resuming) && !s->encrypt_requested) {
        s->encrypt_requested = true;
        send_lmp(s, 30, (uint8_t[]){ 1 }, 1);
    }
}

/* Core Vol 2 H 7.2, f2/f3 message layout, all operands MSO first. */
static void dh_check(ListenaiBRPairing *s, bool peer, uint8_t out[16])
{
    uint8_t message[63];
    memcpy(message, peer ? s->peer_nonce : s->nonce, 16);
    memcpy(message + 16, peer ? s->nonce : s->peer_nonce, 16);
    memset(message + 32, 0, 16); /* Just Works r = 0. */
    memcpy(message + 48, peer ? s->peer_io : (uint8_t[]){ 2, 0, 3 }, 3);
    reverse(message + 51, peer ? s->remote : s->local, 6);
    reverse(message + 57, peer ? s->local : s->remote, 6);
    listenai_br_hmac(s->dhkey, 24, message, sizeof(message), out);
}

/* Central-initiated Just Works with this endpoint as the peripheral. The
 * responder commits its nonce before learning the initiator's nonce. */
static int responder_receive(ListenaiBRPairing *s, const uint8_t *p, unsigned n)
{
    unsigned op = p[0] >> 1, tid = p[0] & 1;
    if (op == 127 && n >= 2 && p[1] == 25) {
        if (tid || n != 5 || s->state != IO || p[2] > 4 || p[3]) {
            return fail(s, "Unsupported responder SSP I/O capabilities");
        }
        reverse(s->peer_io, p + 2, 3);
        s->state = PUBLIC_RX;
        send_lmp(s, 254, (uint8_t[]){26, 3, 0, 2}, 4);
    } else if (op == 61) {
        if (tid || s->state != PUBLIC_RX || n != 4 ||
            memcmp(p + 1, (uint8_t[]){1, 1, 48}, 3)) {
            return fail(s, "Invalid responder SSP public-key envelope");
        }
        s->state = PUBLIC_PARTS; accept_lmp(s, 61);
    } else if (op == 62) {
        if (tid || s->state != PUBLIC_PARTS || n != 17 || s->received >= 48) {
            return fail(s, "Unexpected responder SSP public-key fragment");
        }
        memcpy(s->peer_key + s->received, p + 1, 16); s->received += 16;
        if (s->received == 48) {
            if (!listenai_br_shared(s->private_key, s->peer_key, s->dhkey)) {
                return fail(s, "Invalid responder SSP public key");
            }
            memset(s->private_key, 0, sizeof(s->private_key));
            s->state = PUBLIC_TX;
        }
        accept_lmp(s, 62);
        if (s->state == PUBLIC_TX) { send_lmp(s, 122, (uint8_t[]){1, 1, 48}, 3); }
    } else if (op == 3 && n == 2 && (p[1] == 61 || p[1] == 62)) {
        if (tid || s->state != PUBLIC_TX) {
            return fail(s, "Unexpected responder SSP public-key acknowledgement");
        }
        if (s->sent < 48) {
            send_lmp(s, 124, s->public_key + s->sent, 16); s->sent += 16;
        } else {
            uint8_t message[49], commitment[16], wire[16];
            reverse(message, s->public_key, 24); reverse(message + 24, s->peer_key, 24);
            message[48] = 0;
            listenai_br_hmac(s->nonce, 16, message, sizeof(message), commitment);
            reverse(wire, commitment, 16);
            s->state = NONCE; send_lmp(s, 126, wire, 16);
        }
    } else if (op == 64) {
        if (tid || s->state != NONCE || n != 17) {
            return fail(s, "Unexpected responder SSP nonce");
        }
        reverse(s->peer_nonce, p + 1, 16);
        uint8_t key_message[48], link[16], wire[16];
        memcpy(key_message, s->peer_nonce, 16); memcpy(key_message + 16, s->nonce, 16);
        memcpy(key_message + 32, "btlk", 4);
        reverse(key_message + 36, s->remote, 6); reverse(key_message + 42, s->local, 6);
        listenai_br_hmac(s->dhkey, 24, key_message, sizeof(key_message), link);
        reverse(s->link_key, link, 16); memset(link, 0, sizeof(link));
        reverse(wire, s->nonce, 16);
        s->state = DHKEY; accept_lmp(s, 64); send_lmp(s, 128, wire, 16);
    } else if (op == 65) {
        if (tid || s->state != DHKEY || n != 17) {
            return fail(s, "Unexpected responder SSP DHKey check");
        }
        uint8_t expected[16], wire[16];
        dh_check(s, true, expected); reverse(wire, expected, 16);
        if (!equal(wire, p + 1, 16)) { return fail(s, "Responder SSP DHKey check mismatch"); }
        dh_check(s, false, expected); reverse(wire, expected, 16);
        s->state = COMPLETE;
        memset(s->dhkey, 0, sizeof(s->dhkey));
        accept_lmp(s, 65); send_lmp(s, 130, wire, 16);
    } else if (op == 3 && n == 2 && p[1] == 65) {
        if (tid || s->state != COMPLETE || s->paired) {
            return fail(s, "Unexpected responder SSP completion");
        }
        s->paired = true;
    } else if (op == 11) {
        if (!s->paired || tid || n != 17) {
            return fail(s, "Unexpected responder authentication challenge");
        }
        uint8_t result[16];
        listenai_br_e1(s->link_key, p + 1, s->local, result);
        memcpy(s->aco, result + 4, 12);
        send_lmp(s, 24, result, 4);
        if (!s->answered && !s->resuming) {
            /* Finish the central's authentication before starting the
             * reciprocal transaction (Core Vol 2 C 4.2.1.1). */
            send_lmp(s, 23, s->challenge, 16);
        }
        s->answered = true;
    } else if (op == 12) {
        if (!s->paired || !tid || n != 5) {
            return fail(s, "Unexpected responder authentication response");
        }
        uint8_t result[16];
        listenai_br_e1(s->link_key, s->challenge, s->remote, result);
        if (!equal(result, p + 1, 4)) { return fail(s, "Responder authentication response mismatch"); }
        memcpy(s->aco, result + 4, 12);
        s->authenticated = true;
        if (s->encryption_pending) {
            s->encryption_pending = false;
            s->encrypt_requested = true;
            accept_lmp(s, 15);
        }
    } else if (op == 15) {
        if (tid || n != 2 || p[1] != 1 || !s->answered || s->encrypted ||
            s->encrypt_requested || s->encryption_pending) {
            return fail(s, "Invalid responder encryption request");
        }
        /* A bonded central may proceed straight from its one-way challenge
         * to encryption. Do not interleave a reciprocal AU_RAND with that
         * transaction (Core Vol 2 C 4.2.5.1). Authenticate the central after
         * encryption starts, without granting it protected service access. */
        if (s->authenticated || s->resuming) {
            s->encrypt_requested = true; accept_lmp(s, 15);
        } else { s->encryption_pending = true; }
    } else if (op == 16) {
        if (tid || n != 2 || p[1] != 16 || !s->encrypt_requested) {
            return fail(s, "Unsupported responder encryption key size");
        }
        s->key_size_agreed = true; accept_lmp(s, 16);
    } else if (op == 17) {
        if (tid || n != 17 || !s->encrypt_requested || !s->key_size_agreed || s->enc_rx) {
            return fail(s, "Unexpected responder encryption start");
        }
        listenai_br_e3(s->link_key, p + 1, s->aco, s->session_key);
        s->enc_tx = s->enc_rx = true;
        accept_lmp(s, 17);
    } else { return 0; }
    return 1;
}

int listenai_br_pairing_receive(ListenaiBRPairing *s, const uint8_t *p, unsigned length)
{
    if (s->error) { return -1; }
    if (!length || length > 17) { return fail(s, "Invalid pairing PDU length"); }
    if (s->responder) { return responder_receive(s, p, length); }
    unsigned op = p[0] >> 1, tid = p[0] & 1;
    if (op == 127 && length >= 2 && p[1] == 26) {
        if (tid || length != 5 || s->state != IO || p[2] > 4 || p[3]) {
            return fail(s, "Unsupported SSP I/O capability exchange");
        }
        reverse(s->peer_io, p + 2, 3);
        s->state = PUBLIC_TX;
        send_lmp(s, 122, (uint8_t[]){ 1, 1, 48 }, 3);
    } else if (op == 3 && length == 2 && (p[1] == 61 || p[1] == 62)) {
        if (tid || s->state != PUBLIC_TX) { return fail(s, "Unexpected SSP public-key acknowledgement"); }
        if (s->sent < 48) {
            send_lmp(s, 124, s->public_key + s->sent, 16); s->sent += 16;
        } else { s->state = PUBLIC_RX; }
    } else if (op == 61) {
        if (tid || s->state != PUBLIC_RX || length != 4 ||
            memcmp(p + 1, (uint8_t[]){ 1, 1, 48 }, 3)) {
            return fail(s, "Invalid SSP public-key envelope");
        }
        s->state = PUBLIC_PARTS; accept_lmp(s, 61);
    } else if (op == 62) {
        if (tid || s->state != PUBLIC_PARTS || length != 17 || s->received >= 48) {
            return fail(s, "Unexpected SSP public-key fragment");
        }
        memcpy(s->peer_key + s->received, p + 1, 16); s->received += 16;
        if (s->received == 48) {
            if (!listenai_br_shared(s->private_key, s->peer_key, s->dhkey)) {
                return fail(s, "Invalid SSP public key");
            }
            memset(s->private_key, 0, sizeof(s->private_key));
            s->state = COMMITMENT;
        }
        accept_lmp(s, 62);
    } else if (op == 63) {
        if (tid || s->state != COMMITMENT || length != 17) {
            return fail(s, "Unexpected SSP commitment");
        }
        reverse(s->commitment, p + 1, 16);
        uint8_t nonce[16]; reverse(nonce, s->nonce, 16);
        s->state = NONCE; send_lmp(s, 128, nonce, 16);
    } else if (op == 64) {
        if (tid || s->state != NONCE || length != 17) { return fail(s, "Unexpected SSP nonce"); }
        reverse(s->peer_nonce, p + 1, 16);
        uint8_t message[49], expected[16], key_message[48], link[16], check[16], wire[16];
        reverse(message, s->peer_key, 24); reverse(message + 24, s->public_key, 24);
        message[48] = 0;
        listenai_br_hmac(s->peer_nonce, 16, message, sizeof(message), expected);
        if (!equal(expected, s->commitment, 16)) { return fail(s, "SSP commitment mismatch"); }
        memcpy(key_message, s->nonce, 16); memcpy(key_message + 16, s->peer_nonce, 16);
        memcpy(key_message + 32, "btlk", 4);
        reverse(key_message + 36, s->local, 6); reverse(key_message + 42, s->remote, 6);
        listenai_br_hmac(s->dhkey, 24, key_message, sizeof(key_message), link);
        reverse(s->link_key, link, 16);
        dh_check(s, false, check); reverse(wire, check, 16);
        s->state = DHKEY; accept_lmp(s, 64); send_lmp(s, 130, wire, 16);
        memset(link, 0, sizeof(link));
    } else if (op == 65) {
        if (tid || s->state != DHKEY || length != 17) { return fail(s, "Unexpected SSP DHKey check"); }
        uint8_t expected[16], wire[16];
        dh_check(s, true, expected); reverse(wire, expected, 16);
        if (!equal(wire, p + 1, 16)) { return fail(s, "SSP DHKey check mismatch"); }
        s->paired = true; s->state = COMPLETE;
        memset(s->dhkey, 0, sizeof(s->dhkey));
        accept_lmp(s, 65); send_lmp(s, 22, s->challenge, 16);
    } else if (op == 11) {
        if (!s->paired || length != 17) { return fail(s, "Authentication before SSP completion"); }
        uint8_t result[16];
        listenai_br_e1(s->link_key, p + 1, s->local, result);
        memcpy(s->aco, result + 4, 12);
        send_lmp(s, 24 | tid, result, 4); s->answered = true; authenticated(s);
    } else if (op == 12) {
        if (!s->paired || tid || length != 5) { return fail(s, "Unexpected authentication response"); }
        uint8_t result[16];
        listenai_br_e1(s->link_key, s->challenge, s->remote, result);
        if (!equal(result, p + 1, 4)) { return fail(s, "Authentication response mismatch"); }
        memcpy(s->aco, result + 4, 12);
        s->authenticated = true; authenticated(s);
    } else if (op == 3 && length == 2 && p[1] == 15) {
        if (tid || !s->encrypt_requested) { return fail(s, "Unexpected encryption mode acknowledgement"); }
        send_lmp(s, 32, (uint8_t[]){ 16 }, 1);
    } else if (op == 3 && length == 2 && p[1] == 16) {
        if (tid || !s->encrypt_requested) { return fail(s, "Unexpected encryption key size acknowledgement"); }
        listenai_br_e3(s->link_key, s->random, s->aco, s->session_key);
        send_lmp(s, 34, s->random, 16);
    } else if (op == 3 && length == 2 && p[1] == 17) {
        if (tid || !s->enc_rx || !s->authenticated) { return fail(s, "Unexpected encryption start acknowledgement"); }
        s->enc_tx = s->encrypted = true;
    } else { return 0; }
    return 1;
}

void listenai_br_pairing_sent(ListenaiBRPairing *s, const uint8_t *p, unsigned length)
{
    if (s->responder && length == 2 && p[0] == 6 && p[1] == 17 && s->enc_tx) {
        bool started = !s->encrypted;
        s->encrypted = true;
        if (started && s->resuming && !s->authenticated) {
            send_lmp(s, 23, s->challenge, 16);
        }
    }
    if (length == 17 && p[0] == 34 && s->encrypt_requested) { s->enc_rx = true; }
}

void listenai_br_pairing_responder(ListenaiBRPairing *s)
{
    assert(s->state == IO && !s->sent && !s->received);
    s->responder = true;
}

void listenai_br_pairing_resume(ListenaiBRPairing *s, const uint8_t key[16])
{
    memcpy(s->link_key, key, 16);
    s->paired = true; s->state = COMPLETE;
    s->resuming = true;
    memset(s->private_key, 0, sizeof(s->private_key));
    if (!s->responder) { send_lmp(s, 22, s->challenge, 16); }
}
