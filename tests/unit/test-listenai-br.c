/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "hw/core/listenai-br-crypto.h"
#include "hw/core/listenai-br-pairing.h"

static void hex(uint8_t *out, const char *in)
{
    for (unsigned i = 0; in[2 * i]; i++) {
        out[i] = (g_ascii_xdigit_value(in[2 * i]) << 4) |
                  g_ascii_xdigit_value(in[2 * i + 1]);
    }
}

/* Bluetooth Core Vol 2 G sections 1 and 10, published test vectors. */
static void vectors(void)
{
    uint8_t key[16], random[16], operand[16], out[16], expected[16];
    hex(key, "00000000000000000000000000000000");
    hex(random, "00000000000000000000000000000000");
    hex(operand, "000000000000");
    hex(expected, "056c0fe648afcdd4bd40fef76693b113");
    listenai_br_e1(key, random, operand, out);
    g_assert_cmpmem(out, 16, expected, 16);
    hex(key, "159dd9f43fc3d328efba0cd8a861fa57");
    hex(random, "bc3f30689647c8d7c5a03ca80a91eceb");
    hex(operand, "7ca89b233c2d");
    hex(expected, "8d5205c53ed75df4abd9af638d144e94");
    listenai_br_e1(key, random, operand, out);
    g_assert_cmpmem(out, 16, expected, 16);
    hex(key, "45298d06e46bac21421ddfbed94c032b");
    hex(random, "0891caee063f5da1809577ff94ccdcfb");
    hex(operand, "c62f19f6ce98");
    hex(expected, "00507e5f2a5f19fbf60907e69f39ca9f");
    listenai_br_e1(key, random, operand, out);
    g_assert_cmpmem(out, 16, expected, 16);
    hex(key, "35949a914225fabad91995d226de1d92");
    hex(random, "0ecd61782b4128480c05dc45542b1b8c");
    hex(operand, "f428f0e624b3");
    hex(expected, "80e5629ca6fe4dcde3924611d3cc6ba1");
    listenai_br_e1(key, random, operand, out);
    g_assert_cmpmem(out, 16, expected, 16);
    hex(key, "00000000000000000000000000000000");
    hex(random, "00000000000000000000000000000000");
    hex(operand, "48afcdd4bd40fef76693b113");
    hex(expected, "cc802aecc7312285912e90af6a1e1154");
    listenai_br_e3(key, random, operand, out);
    g_assert_cmpmem(out, 16, expected, 16);
    hex(key, "34e86915d20c485090a6977931f96df5");
    hex(random, "950e604e655ea3800fe3eb4a28918087");
    hex(operand, "68f4f472b5586ac5850f5f74");
    hex(expected, "c1beafea6e747e304cf0bd7734b0a9e2");
    listenai_br_e3(key, random, operand, out);
    g_assert_cmpmem(out, 16, expected, 16);
    hex(key, "35cf77b333c294671d426fa79993a133");
    hex(random, "6a8ebcf5e6e471505be68d5eb8a3200c");
    hex(operand, "658d791a9554b77c0b2f7b9f");
    hex(expected, "a3032b4df1cceba8adc1a04427224299");
    listenai_br_e3(key, random, operand, out);
    g_assert_cmpmem(out, 16, expected, 16);
    hex(key, "b9f90c53206792b1826838b435b87d4d");
    hex(random, "5ecd6d75db322c75b6afbd799cb18668");
    hex(operand, "63f701c7013238bbf88714ee");
    hex(expected, "ea520cfc546b00eb7c3a6cea3ecb39ed");
    listenai_br_e3(key, random, operand, out);
    g_assert_cmpmem(out, 16, expected, 16);
    hex(key, "00000000000000000000000000000000");
    hex(operand, "000000000000");
    hex(expected, "62967286c92c3ae18e182949d8edb105");
    listenai_br_e0(key, operand, 0, out, 16);
    out[15] &= 31;
    g_assert_cmpmem(out, 16, expected, 16);
    hex(key, "00000000000000000000000000000000");
    hex(operand, "000000000000");
    hex(expected, "31c3d89ca06b54326cb15a4b52c26c12");
    listenai_br_e0(key, operand, 100663296, out, 16);
    out[15] &= 31;
    g_assert_cmpmem(out, 16, expected, 16);
    hex(key, "ffffffffffffffffffffffffffffffff");
    hex(operand, "ffffffffffff");
    hex(expected, "d1ffbf95b16b9f9e433da61acae82112");
    listenai_br_e0(key, operand, 134217726, out, 16);
    out[15] &= 31;
    g_assert_cmpmem(out, 16, expected, 16);
    hex(key, "2187f04aba9031d0780d4c53e0153a63");
    hex(operand, "2c7f94560f1b");
    hex(expected, "94996fe0bf0774253339d8a1c0a52914");
    listenai_br_e0(key, operand, 67122366, out, 16);
    out[15] &= 31;
    g_assert_cmpmem(out, 16, expected, 16);
}

static void curve(void)
{
    uint8_t one[24] = {1}, two[24] = {2}, zero[48] = {0};
    uint8_t p[48], q[48], a[24], b[24], expected[48];
    hex(expected, "1210ff82fd0afff40088a143eb20bf7cf69030b00ea88d18"
                  "1148791ea177f973d5cd246bed11106378dac8ff952b1907");
    g_assert_true(listenai_br_public(one, p));
    g_assert_cmpmem(p, 48, expected, 48);
    g_assert_true(listenai_br_public(two, q));
    g_assert_true(listenai_br_shared(one, q, a));
    g_assert_true(listenai_br_shared(two, p, b));
    g_assert_cmpmem(a, 24, b, 24);
    g_assert_false(listenai_br_public(zero, p));
    g_assert_false(listenai_br_shared(one, zero, a));
    memset(q, 255, sizeof(q));
    g_assert_false(listenai_br_shared(one, q, a));
    g_assert_true(listenai_br_public(two, q));
    q[47] ^= 1;
    g_assert_false(listenai_br_shared(one, q, a));
}

typedef struct Capture { unsigned n, length; uint8_t packet[17]; } Capture;
static void emit(void *opaque, const uint8_t *p, unsigned length)
{
    Capture *c = opaque;
    g_assert_cmpuint(length, <=, sizeof(c->packet));
    c->n++; c->length = length; memcpy(c->packet, p, length);
}

static void resume(void)
{
    ListenaiBRPairing s;
    Capture c = {0};
    uint8_t local[6] = {1,2,3,4,5,6}, remote[6] = {7,8,9,10,11,12};
    uint8_t key[16] = {42}, answer[16], response[5] = {24};
    g_assert_true(listenai_br_pairing_init(&s, local, remote, emit, &c));
    listenai_br_pairing_resume(&s, key);
    g_assert_cmpuint(c.packet[0], ==, 22);
    g_assert_cmpuint(c.length, ==, 17);
    g_assert_false(s.authenticated);
    g_assert_false(s.enc_tx);
    listenai_br_e1(key, c.packet + 1, remote, answer);
    memcpy(response + 1, answer, 4);
    g_assert_cmpint(listenai_br_pairing_receive(&s, response, 5), ==, 1);
    g_assert_true(s.authenticated);
    g_assert_cmpuint(c.packet[0], ==, 30);
    g_assert_false(s.enc_tx);
    g_assert_cmpint(listenai_br_pairing_receive(&s, (uint8_t[]){6,15}, 2), ==, 1);
    g_assert_cmpuint(c.packet[0], ==, 32);
    g_assert_cmpuint(c.packet[1], ==, 16);
    g_assert_cmpint(listenai_br_pairing_receive(&s, (uint8_t[]){6,16}, 2), ==, 1);
    g_assert_cmpuint(c.packet[0], ==, 34);
    g_assert_false(s.enc_rx);
    listenai_br_pairing_sent(&s, c.packet, c.length);
    g_assert_true(s.enc_rx);
    g_assert_false(s.enc_tx);
    g_assert_cmpint(listenai_br_pairing_receive(&s, (uint8_t[]){6,17}, 2), ==, 1);
    g_assert_true(s.encrypted);
    listenai_br_pairing_clear(&s);
    uint8_t zero[sizeof(s)] = {0};
    g_assert_cmpmem(&s, sizeof(s), zero, sizeof(zero));

    g_assert_true(listenai_br_pairing_init(&s, local, remote, emit, &c));
    listenai_br_pairing_resume(&s, key);
    listenai_br_e1(key, c.packet + 1, remote, answer);
    memcpy(response + 1, answer, 4); response[1] ^= 1;
    g_assert_cmpint(listenai_br_pairing_receive(&s, response, 5), ==, -1);
    g_assert_false(s.authenticated);
    g_assert_false(s.enc_rx);
    g_assert_cmpmem(s.link_key, 16, zero, 16);
    g_assert_cmpmem(s.session_key, 16, zero, 16);
    listenai_br_pairing_clear(&s);
}

typedef struct PairMessage {
    unsigned destination, n;
    uint8_t data[17];
} PairMessage;
typedef struct PairLink {
    ListenaiBRPairing endpoints[2];
    PairMessage packets[128];
    unsigned emitted, delivered, source;
} PairLink;

static void pair_emit(void *opaque, const uint8_t *p, unsigned n)
{
    PairLink *link = opaque;
    g_assert_cmpuint(link->emitted, <, G_N_ELEMENTS(link->packets));
    PairMessage *message = &link->packets[link->emitted++];
    message->destination = link->source ^ 1;
    message->n = n;
    memcpy(message->data, p, n);
}

static void pairing(void)
{
    /* Fresh random key exchange, bidirectional authentication and encryption
     * transitions across queued real LMP PDUs. No keys passed between peers. */
    for (unsigned fault = 0; fault < 4; fault++) {
        PairLink link = {0};
        uint8_t a[6] = {1,2,3,4,5,6}, b[6] = {7,8,9,10,11,12};
        g_assert_true(listenai_br_pairing_init(&link.endpoints[0], a, b, pair_emit, &link));
        g_assert_true(listenai_br_pairing_init(&link.endpoints[1], b, a, pair_emit, &link));
        listenai_br_pairing_responder(&link.endpoints[1]);
        pair_emit(&link, (uint8_t[]){254, 25, 3, 0, 2}, 5);
        bool rejected = false, corrupted = false;
        while (link.delivered < link.emitted) {
            PairMessage packet = link.packets[link.delivered++];
            unsigned sender = packet.destination ^ 1;
            listenai_br_pairing_sent(&link.endpoints[sender], packet.data, packet.n);
            if (!corrupted && ((fault == 1 && packet.data[0] == 126) ||
                (fault == 2 && packet.data[0] == 130) ||
                (fault == 3 && (packet.data[0] >> 1) == 12))) {
                packet.data[1] ^= 1; corrupted = true;
            }
            link.source = packet.destination;
            int result = listenai_br_pairing_receive(&link.endpoints[link.source],
                                                      packet.data, packet.n);
            if (result < 0) { rejected = true; break; }
            /* Accepted NONCE/DHKEY acknowledgements may belong to the outer
             * link layer; they never synthesize authentication here. */
        }
        if (fault) {
            g_assert_true(corrupted); g_assert_true(rejected);
            g_assert_false(link.endpoints[0].encrypted);
            g_assert_false(link.endpoints[1].encrypted);
        } else {
            g_assert_false(rejected);
            for (unsigned i = 0; i < 2; i++) {
                g_assert_true(link.endpoints[i].paired);
                g_assert_true(link.endpoints[i].authenticated);
                g_assert_true(link.endpoints[i].encrypted);
            }
            g_assert_cmpmem(link.endpoints[0].link_key, 16, link.endpoints[1].link_key, 16);
            g_assert_cmpmem(link.endpoints[0].aco, 12, link.endpoints[1].aco, 12);
            g_assert_cmpmem(link.endpoints[0].session_key, 16, link.endpoints[1].session_key, 16);
        }
        listenai_br_pairing_clear(&link.endpoints[0]);
        listenai_br_pairing_clear(&link.endpoints[1]);
    }
}

static void bonded_pair(void)
{
    for (unsigned wrong = 0; wrong < 2; wrong++) {
        PairLink link = {0};
        uint8_t a[6] = {1,2,3,4,5,6}, b[6] = {7,8,9,10,11,12};
        uint8_t key[16]; memset(key, 0x43, sizeof(key));
        g_assert_true(listenai_br_pairing_init(&link.endpoints[0], a, b, pair_emit, &link));
        g_assert_true(listenai_br_pairing_init(&link.endpoints[1], b, a, pair_emit, &link));
        listenai_br_pairing_responder(&link.endpoints[1]);
        listenai_br_pairing_resume(&link.endpoints[1], key);
        key[0] ^= wrong;
        listenai_br_pairing_resume(&link.endpoints[0], key);
        bool rejected = false;
        while (link.delivered < link.emitted) {
            PairMessage packet = link.packets[link.delivered++];
            if (!wrong && packet.destination == 0 && packet.data[0] == 23) {
                g_assert_true(link.endpoints[1].encrypted);
                g_assert_false(link.endpoints[1].authenticated);
                g_assert_cmpmem(link.endpoints[0].session_key, 16,
                                link.endpoints[1].session_key, 16);
            }
            listenai_br_pairing_sent(&link.endpoints[packet.destination ^ 1], packet.data, packet.n);
            link.source = packet.destination;
            if (listenai_br_pairing_receive(&link.endpoints[link.source], packet.data, packet.n) < 0) {
                rejected = true; break;
            }
        }
        g_assert_cmpint(rejected, ==, wrong);
        for (unsigned i = 0; i < 2; i++) { g_assert_cmpint(link.endpoints[i].encrypted, ==, !wrong); }
        if (!wrong) {
            g_assert_true(link.endpoints[0].authenticated);
            g_assert_true(link.endpoints[1].authenticated);
            g_assert_cmpmem(link.endpoints[0].aco,12,link.endpoints[1].aco,12);
            g_assert_cmpmem(link.endpoints[0].session_key,16,link.endpoints[1].session_key,16);
        }
        listenai_br_pairing_clear(&link.endpoints[0]); listenai_br_pairing_clear(&link.endpoints[1]);
    }
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/br/official-vectors", vectors);
    g_test_add_func("/br/p192-validation", curve);
    g_test_add_func("/br/bond-challenge-encryption", resume);
    g_test_add_func("/br/ssp-two-endpoints", pairing);
    g_test_add_func("/br/bonded-two-endpoints", bonded_pair);
    return g_test_run();
}
