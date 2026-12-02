/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "system/cpu-timers.h"
/* White-box radio tests start at an established encrypted transport;
 * authentication is exercised separately by the pairing tests. */
#include "../../hw/core/listenai-br-peer.c"

static int64_t virtual_ns;
static ListenaiBRPacket captured[4];
static unsigned count;
int64_t cpu_get_clock(void) { return virtual_ns; }
static void notify(void *opaque, QEMUClockType type) { }
static bool receive(void *opaque, const ListenaiBRPacket *p)
{
    g_assert_cmpuint(count, <, G_N_ELEMENTS(captured));
    captured[count++] = *p;
    return true;
}
static void step(uint64_t half_us)
{
    virtual_ns = half_us * 500;
    qemu_clock_run_timers(QEMU_CLOCK_VIRTUAL);
}

static void negotiation(void)
{
    uint8_t p[16] = {0};
    for (unsigned codec = 1; codec <= 2; codec++) {
        p[6] = 12; p[14] = codec == 1 ? 2 : 3;
        stw_le_p(p + 10, 60); stw_le_p(p + 12, 60);
        g_assert_true(audio_request_supported(codec, p));
        p[6] = 6;
        g_assert_false(audio_request_supported(codec, p));
        stw_le_p(p + 10, 30); stw_le_p(p + 12, 30);
        g_assert_true(audio_request_supported(codec, p));
        p[14] ^= 1;
        g_assert_false(audio_request_supported(codec, p));
        p[14] ^= 1; p[6] = 0;
        g_assert_false(audio_request_supported(codec, p));
    }
    int64_t epoch = 0;
    ListenaiBRPeer *s = listenai_br_peer_new(receive, NULL, &epoch);
    s->active = s->pairing.encrypted = true;
    p[0] = 255; p[1] = 12; p[6] = 12; p[14] = 3;
    stw_le_p(p + 10, 60); stw_le_p(p + 12, 60);
    receive_lmp(s, p, sizeof(p));
    g_assert_null(s->error);
    g_assert_true(s->esco_pending);
    g_assert_cmpuint(s->count, ==, 0); /* Await BCS; do not reject or accept. */
    g_assert_cmpmem(s->esco, 16, p, 16);
    listenai_br_peer_free(s);
}

static void retransmit(void)
{
    int64_t epoch = 0;
    ListenaiBRPeer *s = listenai_br_peer_new(receive, NULL, &epoch);
    virtual_ns = 0; count = 0;
    s->active = s->audio_ready = true;
    s->audio_lt = 2;
    s->pairing.enc_rx = s->pairing.enc_tx = true;
    g_assert_true(listenai_hfp_audio_codec(s->audio, 1));
    g_assert_true(listenai_hfp_audio_begin(s->audio));
    listenai_hfp_audio_record(s->audio, true);
    listenai_br_peer_window(s, 3, 2, 2, s->local, 14900, 20000);
    step(15000);
    g_assert_cmpuint(count, ==, 1);
    g_assert_cmpuint(captured[0].header & 0x100, ==, 0);
    ListenaiBRPacket response = { .header = (6 << 3) | 2,
        .synchronous = 2, .rate = 2, .length = 60, .crc_valid = true };
    memset(response.payload, 0xaa, 60);
    encrypt_packet(s, &response, 16250);
    ListenaiBRPacket damaged = response;
    damaged.wire[3] ^= 1;
    listenai_br_peer_transmit(s, &damaged, 16250);
    g_assert_cmpuint(s->crc_errors, ==, 1);
    g_assert_false(s->received_audio);
    step(17499);
    g_assert_cmpuint(count, ==, 1);
    step(17500);
    g_assert_cmpuint(count, ==, 2);
    g_assert_cmpuint(captured[1].header & 0x100, ==, 0);
    uint8_t plain[2][62];
    for (unsigned i = 0; i < 2; i++) {
        listenai_br_e0(s->pairing.session_key, s->local,
                       (15000 + 2500 * i) / 625, plain[i], 62);
        for (unsigned j = 0; j < 62; j++) { plain[i][j] ^= captured[i].wire[j]; }
    }
    g_assert_cmpmem(plain[0], 62, plain[1], 62);
    /* A retry has the original PCM payload, but a fresh cipher clock. */
    response.header |= 0x100;
    memset(response.payload, 0xaa, 60);
    encrypt_packet(s, &response, 18750);
    listenai_br_peer_transmit(s, &response, 18750);
    listenai_br_peer_transmit(s, &response, 18750);
    g_autofree char *state = listenai_hfp_audio_status(s->audio);
    g_assert_nonnull(strstr(state, "\"encoded\":1,\"decoded\":1"));
    g_assert_true(s->audio_ack);
    listenai_br_peer_window(s, 3, 2, 2, s->local, 29900, 35000);
    step(30000);
    g_assert_cmpuint(count, ==, 3);
    g_assert_cmpuint(captured[2].header & 0x100, ==, 0x100);
    response.header |= 0x100;
    memset(response.payload, 0xaa, 60);
    encrypt_packet(s, &response, 31250);
    listenai_br_peer_transmit(s, &response, 31250);
    step(32500);
    g_assert_cmpuint(count, ==, 3); /* Both directions ACKed: no extra packet. */
    listenai_br_peer_free(s);
}

static void peripheral(void)
{
    int64_t epoch = 0; virtual_ns = 0; count = 0;
    ListenaiBRPeer *s = listenai_br_peer_new(receive, NULL, &epoch);
    Error *err = NULL;
    g_autofree char *state = listenai_br_peer_command(s,
        "{\"action\":\"listen\",\"local_address\":\"010203040506\"}", &err);
    g_assert_null(err); g_assert_true(s->peripheral);
    ListenaiBRPacket p = {.header = LISTENAI_BR_ID, .channel = 21,
        .address = {0x33,0x8b,0x9e,0,0,0}, .crc_valid = true};
    listenai_br_peer_transmit(s, &p, 0);
    step(1249); g_assert_cmpuint(count, ==, 0);
    step(1250); g_assert_cmpuint(count, ==, 1);
    g_assert_cmpuint(captured[0].length, ==, 18);
    g_assert_cmpuint(captured[0].payload[12], ==, 4); /* Audio/video class. */
    g_assert_false(s->paged);
    memcpy(p.address, s->local, 6);
    listenai_br_peer_transmit(s, &p, 2500); step(3750);
    g_assert_cmpuint(captured[1].header, ==, LISTENAI_BR_ID);
    p = (ListenaiBRPacket){0};
    uint8_t central[6] = {6,5,4,3,2,1};
    make_fhs(&p, central, 5000, 3, 0); memcpy(p.address, s->local, 6);
    listenai_br_peer_transmit(s, &p, 5000); step(6250);
    g_assert_true(s->paged); g_assert_cmpuint(s->lt, ==, 3);
    g_assert_cmpmem(s->remote, 6, central, 6);
    g_assert_true(s->pairing.responder);
    count = 0;
    /* Real LMP name fragment travels in DM1 and is retried until ACK. */
    p = (ListenaiBRPacket){.channel = 21, .crc_valid = true,
        .header = 0x98 | 3, .payload_header = 2 * 8 + 7,
        .length = 2, .payload = {2,0}};
    memcpy(p.address, central, 6);
    listenai_br_peer_transmit(s, &p, 7500); step(8750);
    g_assert_cmpuint(count, ==, 1);
    g_assert_cmpmem(captured[0].payload + 3, 14, "Lisem Audio Si", 14);
    listenai_br_peer_transmit(s, &p, 10000); step(11250);
    g_assert_cmpuint(count, ==, 2);
    g_assert_cmpmem(captured[0].payload, 17, captured[1].payload, 17);
    g_assert_cmpuint(s->count, ==, 0); /* Duplicate request not redelivered. */
    /* Encrypted L2CAP connection request is decoded using central address. */
    count = 0; s->pairing.enc_tx = s->pairing.enc_rx = s->pairing.encrypted = true;
    p.header = 0x98 | 3 | 0x100 | 0x200;
    p.payload_header = 12 * 8 + 6; p.length = 12;
    memcpy(p.payload, (uint8_t[]){8,0,1,0,2,7,4,0,1,0,0x80,0}, 12);
    encrypt_packet(s, &p, 12500);
    listenai_br_peer_transmit(s, &p, 12500); step(13750);
    g_assert_null(s->error); g_assert_cmpuint(count, ==, 1);
    g_assert_cmpuint(captured[0].wire_length, >, 0);
    g_assert_cmpuint(s->count, >, 0); /* SDP channel response + configuration. */
    g_autofree char *cancel = listenai_br_peer_command(s,
        "{\"action\":\"cancel\",\"generation\":1}", &err);
    g_assert_null(err); g_assert_false(s->active);
    step(1000000); g_assert_cmpuint(count, ==, 1);
    listenai_br_peer_free(s);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    init_clocks(notify);
    qemu_clock_enable(QEMU_CLOCK_VIRTUAL, true);
    g_test_add_func("/br-peer/negotiation", negotiation);
    g_test_add_func("/br-peer/peripheral", peripheral);
    g_test_add_func("/br-peer/esco-retransmit", retransmit);
    return g_test_run();
}
