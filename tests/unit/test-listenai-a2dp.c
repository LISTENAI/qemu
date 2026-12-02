/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/timer.h"
#include "system/cpu-timers.h"
int64_t cpu_get_clock(void) { return 0; }
static void notify(void *opaque, QEMUClockType type) { }
#include "hw/core/listenai-a2dp-sink.h"

typedef struct Capture {
    uint8_t data[2048], packets[8][2048];
    unsigned size, count, sizes[8];
} Capture;
static void emit(void *opaque, unsigned llid, const uint8_t *p, unsigned n)
{
    Capture *c = opaque;
    g_assert_cmpuint(llid, ==, c->size ? 1 : 2);
    g_assert_cmpuint(c->size + n, <=, sizeof(c->data));
    memcpy(c->data + c->size, p, n); c->size += n;
    if (c->size >= 4 && c->size == lduw_le_p(c->data) + 4) {
        g_assert_cmpuint(c->count, <, 8);
        memcpy(c->packets[c->count], c->data, c->size);
        c->sizes[c->count++] = c->size; c->size = 0;
    }
}
static void sdu(ListenaiA2DPSink *s, unsigned cid, const uint8_t *p, unsigned n)
{
    uint8_t data[2048];
    stw_le_p(data, n); stw_le_p(data + 2, cid); memcpy(data + 4, p, n);
    for (unsigned i = 0; i < n + 4; i += 11) {
        listenai_a2dp_sink_receive(s, i ? 1 : 2, data + i, MIN(11, n + 4 - i), 5000, true);
    }
    g_assert_null(listenai_a2dp_sink_error(s));
}
static void channel(ListenaiA2DPSink *s, Capture *c, unsigned psm, unsigned local, unsigned remote)
{
    uint8_t request[12] = {2, 7, 4, 0};
    stw_le_p(request + 4, psm); stw_le_p(request + 6, remote);
    c->count = 0; sdu(s, 1, request, 8);
    g_assert_cmpuint(c->count, ==, 2);
    g_assert_cmpuint(lduw_le_p(c->packets[0] + 8), ==, local);
    g_assert_cmpuint(lduw_le_p(c->packets[0] + 12), ==, 0);
    unsigned ident = c->packets[1][5];
    memcpy(request, (uint8_t[]){4, 8, 8, 0, 0, 0, 0, 0, 1, 2, 0xa0, 2}, 12);
    stw_le_p(request + 4, local); c->count = 0; sdu(s, 1, request, 12);
    g_assert_cmpuint(c->count, ==, 1);
    memcpy(request, (uint8_t[]){5, ident, 6, 0, 0, 0, 0, 0, 0, 0}, 10);
    stw_le_p(request + 4, local); c->count = 0; sdu(s, 1, request, 10);
}

static void services(void)
{
    Capture c = {0}; ListenaiA2DPSink *s = listenai_a2dp_sink_new(emit, &c);
    channel(s, &c, 1, 0x40, 0x80);
    /* Real SDP empty search for HF; do not impersonate an HFP device. */
    uint8_t search[] = {2, 0, 1, 0, 8, 0x35, 3, 0x19, 0x11, 0x1e, 0, 10, 0};
    c.count = 0; sdu(s, 0x40, search, sizeof(search));
    g_assert_cmpuint(c.count, ==, 1);
    g_assert_cmpuint(lduw_be_p(c.packets[0] + 9), ==, 0);
    search[9] = 0x0b;
    c.count = 0; sdu(s, 0x40, search, sizeof(search));
    g_assert_cmpuint(lduw_be_p(c.packets[0] + 9), ==, 1);
    g_assert_cmpuint(ldl_be_p(c.packets[0] + 13), ==, 0x10001);
    /* Attribute response uses bounded continuation and can be reassembled. */
    uint8_t query[32] = {6, 0, 2, 0, 15, 0x35, 3, 0x19, 0x11, 0x0b,
                        0, 17, 0x35, 5, 0x0a, 0, 0, 255, 255, 0};
    uint8_t full[512]; unsigned size = 0, qn = 20;
    for (unsigned pages = 0; pages < 20; pages++) {
        c.count = 0; sdu(s, 0x40, query, qn);
        const uint8_t *reply = c.packets[0] + 4;
        g_assert_cmpuint(reply[0], ==, 7);
        unsigned bytes = lduw_be_p(reply + 5);
        g_assert_cmpuint(bytes, <=, 17); g_assert_cmpuint(size + bytes, <=, sizeof(full));
        memcpy(full + size, reply + 7, bytes); size += bytes;
        unsigned continuation = reply[7 + bytes];
        if (!continuation) { break; }
        g_assert_cmpuint(continuation, ==, 6);
        memcpy(query + 19, reply + 7 + bytes, 7); qn = 26;
        stw_be_p(query + 3, qn - 5);
    }
    g_assert_cmpuint(full[0], ==, 0x36);
    g_assert_cmpuint(lduw_be_p(full + 1), ==, size - 3);
    bool named = false;
    for (unsigned i = 0; i + 16 <= size; i++) {
        named |= !memcmp(full + i, "Lisem Audio Sink", 16);
    }
    g_assert_true(named);
    /* An old continuation token is invalid for a different attribute range. */
    query[18] = 0xfe; c.count = 0; sdu(s, 0x40, query, qn);
    g_assert_cmpuint(c.packets[0][4], ==, 1);
    g_assert_cmpuint(lduw_be_p(c.packets[0] + 9), ==, 5);
    listenai_a2dp_sink_free(s);
}

static void streams(void)
{
    Capture c = {0}; ListenaiA2DPSink *s = listenai_a2dp_sink_new(emit, &c);
    channel(s, &c, 0x19, 0x40, 0x80);
    const uint8_t config[] = {0x10, 3, 4, 8, 1, 0, 7, 6, 0, 0, 0x21, 0x15, 2, 53};
    c.count = 0; sdu(s, 0x40, config, sizeof(config));
    g_assert_cmpmem(c.packets[0] + 4, 2, ((uint8_t[]){0x12, 3}), 2);
    c.count = 0; sdu(s, 0x40, (uint8_t[]){0x20, 6, 4}, 3);
    channel(s, &c, 0x19, 0x41, 0x81);
    /* Fragmented Start command across signaling packets retains label/state. */
    c.count = 0; sdu(s, 0x40, (uint8_t[]){0x34, 2, 7}, 3);
    g_assert_cmpuint(c.count, ==, 0);
    sdu(s, 0x40, (uint8_t[]){0x3c, 4}, 2);
    g_assert_cmpuint(c.count, ==, 1);
    g_assert_cmpmem(c.packets[0] + 4, 2, ((uint8_t[]){0x32, 7}), 2);
    g_autofree char *status = listenai_avdtp_sink_status(listenai_a2dp_sink_media(s));
    g_assert_nonnull(strstr(status, "\"streaming\""));
    c.count = 0; sdu(s, 0x40, (uint8_t[]){0x40, 8, 4}, 3);
    c.count = 0; sdu(s, 1, (uint8_t[]){6, 19, 4, 0, 0x41, 0, 0x81, 0}, 8);
    g_assert_cmpuint(c.packets[0][4], ==, 7);
    listenai_a2dp_sink_reset(s);
    listenai_a2dp_sink_receive(s, 1, config, 2, 0, true);
    g_assert_cmpstr(listenai_a2dp_sink_error(s), ==, "Invalid A2DP L2CAP fragment");
    listenai_a2dp_sink_free(s);
}

static void security(void)
{
    Capture c = {0}; ListenaiA2DPSink *s = listenai_a2dp_sink_new(emit, &c);
    uint8_t request[] = {8,0,1,0,2,7,4,0,1,0,0x80,0};
    listenai_a2dp_sink_receive(s, 2, request, sizeof(request), 1000, false);
    g_assert_null(listenai_a2dp_sink_error(s)); g_assert_cmpuint(c.count, ==, 2);
    g_assert_cmpuint(lduw_le_p(c.packets[0]+12), ==, 0); /* Plaintext SDP allowed. */
    for (unsigned psm = 0x17; psm <= 0x19; psm += 2) {
        request[8] = psm; request[10] = 0x81; c.count = 0;
        listenai_a2dp_sink_receive(s, 2, request, sizeof(request), 2000, false);
        g_assert_cmpuint(c.count, ==, 1);
        g_assert_cmpuint(lduw_le_p(c.packets[0]+12), ==, 3);
        g_assert_null(listenai_a2dp_sink_error(s));
    }
    /* Rejecting a protected service does not destroy the discovery channel. */
    g_assert_false(listenai_a2dp_sink_remote_ready(s));
    listenai_a2dp_sink_free(s);
}

static void remote_control(void)
{
    Capture c = {0}; ListenaiA2DPSink *s = listenai_a2dp_sink_new(emit, &c);
    channel(s, &c, 1, 0x40, 0x80);
    /* Public browse group reports all three actual records with continuation. */
    uint8_t search[32] = {2,0,1,0,8,0x35,3,0x19,0x10,2,0,1,0};
    unsigned length = 13;
    for (unsigned r = 0; r < 3; r++) {
        c.count = 0; sdu(s, 0x40, search, length);
        const uint8_t *p = c.packets[0] + 4;
        g_assert_cmpuint(p[0], ==, 3);
        g_assert_cmpuint(lduw_be_p(p + 5), ==, 3);
        g_assert_cmpuint(lduw_be_p(p + 7), ==, 1);
        g_assert_cmpuint(ldl_be_p(p + 9), ==, 0x10001 + r);
        g_assert_cmpuint(p[13], ==, r < 2 ? 6 : 0);
        if (r < 2) { memcpy(search + 12, p + 13, 7); length = 19; stw_be_p(search + 3, 14); }
    }
    /* AVRCP Target SDP: L2CAP PSM 0x17, AVCTP 1.4, AVRCP 1.4/category 2. */
    const uint8_t attrs[] = {4,0,2,0,14,0,1,0,2,1,0,0x35,5,0x0a,0,0,255,255,0};
    c.count = 0; sdu(s, 0x40, attrs, sizeof(attrs));
    const uint8_t *p = c.packets[0] + 11;
    unsigned size = lduw_be_p(c.packets[0] + 9);
    g_assert_cmpuint(p[0], ==, 0x36);
    const uint8_t protocol[] = {9,0,4,0x35,16,0x35,6,0x19,1,0,9,0,0x17,0x35,6,0x19,0,0x17,9,1,4};
    bool found = false;
    for (unsigned i = 0; i + sizeof(protocol) <= size; i++) { found |= !memcmp(p + i, protocol, sizeof(protocol)); }
    g_assert_true(found);
    g_assert_false(listenai_a2dp_sink_remote_ready(s));
    channel(s, &c, 0x17, 0x41, 0x81);
    g_assert_true(listenai_a2dp_sink_remote_ready(s));
    c.count = 0;
    const uint8_t set[] = {0x20,0x11,0x0e,0,0x48,0,0,0x19,0x58,0x50,0,0,1,100};
    sdu(s, 0x41, set, sizeof(set));
    g_assert_cmpuint(lduw_le_p(c.packets[0] + 2), ==, 0x81);
    g_assert_cmpuint(c.packets[0][7], ==, 9);
    c.count = 0; g_assert_true(listenai_avrcp_button(listenai_a2dp_sink_remote(s), 0x44, true));
    g_assert_cmpuint(c.packets[0][10], ==, 0x44);
    c.count = 0; sdu(s, 1, (uint8_t[]){6,19,4,0,0x41,0,0x81,0}, 8);
    g_assert_false(listenai_a2dp_sink_remote_ready(s));
    g_autofree char *state = listenai_avrcp_status(listenai_a2dp_sink_remote(s));
    g_assert_nonnull(strstr(state, "\"pending\":false"));
    listenai_a2dp_sink_free(s);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    init_clocks(notify); qemu_clock_enable(QEMU_CLOCK_VIRTUAL, true);
    g_test_add_func("/a2dp/sdp-services", services);
    g_test_add_func("/a2dp/l2cap-streams", streams);
    g_test_add_func("/a2dp/remote-control", remote_control);
    g_test_add_func("/a2dp/security", security);
    return g_test_run();
}
