/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "hw/core/listenai-hfp-ag.h"

typedef struct Capture {
    GByteArray *wire;
    GString *text;
} Capture;

static void emit(void *opaque, unsigned llid, const uint8_t *p, unsigned n)
{
    Capture *c = opaque;
    if (llid == 2) { g_byte_array_set_size(c->wire, 0); }
    g_byte_array_append(c->wire, p, n);
    if (c->wire->len >= 4 && c->wire->len == lduw_le_p(c->wire->data) + 4) {
        const uint8_t *r = c->wire->data + 4;
        if (lduw_le_p(c->wire->data + 2) == 0x61 && c->wire->len >= 8 &&
            r[0] >> 2 == 2 && r[1] == 0xef) {
            g_string_append_len(c->text, (const char *)r + 3, r[2] >> 1);
        }
    }
}

static void sdu(ListenaiHFPAG *s, unsigned cid, const uint8_t *p, unsigned n)
{
    uint8_t raw[512];
    g_assert_cmpuint(n + 4, <=, sizeof(raw));
    stw_le_p(raw, n); stw_le_p(raw + 2, cid); memcpy(raw + 4, p, n);
    /* Deliberately split every SDU across multiple ACL packets. */
    for (unsigned i = 0; i < n + 4; i += 7) {
        listenai_hfp_ag_receive(s, i ? 1 : 2, raw + i, MIN(7, n + 4 - i));
    }
    g_assert_null(listenai_hfp_ag_error(s));
}

static void channel(ListenaiHFPAG *s, unsigned index)
{
    uint8_t response[] = {3, 1 + 2 * index, 8, 0,
                         0x60 + index, 0, 0x40 + index, 0, 0, 0, 0, 0};
    uint8_t request[] = {4, 10 + index, 4, 0, 0x40 + index, 0, 0, 0};
    uint8_t config[] = {5, 2 + 2 * index, 6, 0, 0x40 + index, 0, 0, 0, 0, 0};
    sdu(s, 1, response, sizeof(response));
    sdu(s, 1, request, sizeof(request));
    sdu(s, 1, config, sizeof(config));
}

static void rf(ListenaiHFPAG *s, unsigned dlci, unsigned control,
               const void *payload, unsigned n)
{
    uint8_t raw[132], crc = 255;
    raw[0] = (dlci << 2) | 1;
    raw[1] = control; raw[2] = n * 2 + 1;
    unsigned start = 3;
    if (control == 0xff && dlci) { raw[start++] = 20; }
    memcpy(raw + start, payload, n);
    for (unsigned i = 0; i < ((control & 0xef) == 0xef ? 2 : 3); i++) {
        crc ^= raw[i];
        for (unsigned b = 0; b < 8; b++) { crc = (crc >> 1) ^ (crc & 1 ? 0xe0 : 0); }
    }
    raw[start + n] = 255 - crc;
    sdu(s, 0x41, raw, start + n + 1);
}

static void at(ListenaiHFPAG *s, Capture *c, const char *line, const char *expected)
{
    g_string_truncate(c->text, 0);
    rf(s, 2, 0xff, line, strlen(line));
    g_assert_nonnull(strstr(c->text->str, expected));
}

static void control(void)
{
    Capture c = {g_byte_array_new(), g_string_new(NULL)};
    ListenaiHFPAG *s = listenai_hfp_ag_new(emit, &c);
    g_assert_false(listenai_hfp_ag_call(s, "incoming"));
    g_assert_false(listenai_hfp_ag_gain(s, false, 4));
    listenai_hfp_ag_start(s);
    channel(s, 0);
    static const uint8_t record[] = {
        7, 0, 1, 0, 19, 0, 16,
        0x35, 14, 0x35, 12, 9, 0, 4, 0x35, 7, 0x35, 5, 0x19, 0, 3, 8, 1, 0};
    sdu(s, 0x40, record, sizeof(record));
    channel(s, 1);
    rf(s, 0, 0x73, NULL, 0);
    uint8_t pn[] = {0x81, 17, 2, 0xe0, 7, 0, 127, 0, 0, 15};
    rf(s, 0, 0xef, pn, sizeof(pn));
    rf(s, 2, 0x73, NULL, 0);
    at(s, &c, "AT+BRSF=128\r", "+BRSF: 512");
    at(s, &c, "AT+BAC=1,12\r", "ERROR");
    at(s, &c, "AT+BAC=1,2\r", "OK");
    at(s, &c, "AT+CIND=?\r", "callsetup");
    at(s, &c, "AT+CIND?\r", "+CIND: 1,0,0,0,5,0,5");
    at(s, &c, "AT+CMER=3,0,0,1\r", "+BCS: 2");
    at(s, &c, "AT+BCS=2\r", "OK");
    g_assert_true(listenai_hfp_ag_ready(s));
    g_assert_cmpuint(listenai_hfp_ag_codec(s), ==, 2);
    g_string_truncate(c.text, 0);
    g_assert_true(listenai_hfp_ag_call(s, "incoming"));
    g_assert_nonnull(strstr(c.text->str, "+CIEV: 3,1"));
    g_assert_nonnull(strstr(c.text->str, "RING"));
    g_assert_false(listenai_hfp_ag_call(s, "outgoing"));
    at(s, &c, "ATA\r", "+CIEV: 2,1");
    at(s, &c, "AT+CIND?\r", "+CIND: 1,1,0,0,5,0,5");
    at(s, &c, "AT+VGS=15\r", "OK");
    at(s, &c, "AT+VGM=4\r", "OK");
    at(s, &c, "AT+VGS=16\r", "ERROR");
    g_autofree char *state = listenai_hfp_ag_status(s);
    g_assert_nonnull(strstr(state, "\"speaker_gain\":15"));
    g_assert_nonnull(strstr(state, "\"microphone_gain\":4"));
    g_string_truncate(c.text, 0);
    g_assert_true(listenai_hfp_ag_gain(s, true, 3));
    g_assert_nonnull(strstr(c.text->str, "+VGM: 3"));
    at(s, &c, "AT+CHUP\r", "+CIEV: 2,0");
    at(s, &c, "ATA\r", "ERROR");
    g_assert_true(listenai_hfp_ag_call(s, "outgoing"));
    g_assert_true(listenai_hfp_ag_call(s, "alerting"));
    g_assert_true(listenai_hfp_ag_call(s, "active"));
    at(s, &c, "AT+CHUP\r", "+CIEV: 2,0");
    listenai_hfp_ag_reset(s);
    g_assert_false(listenai_hfp_ag_ready(s));
    g_assert_false(listenai_hfp_ag_call(s, "incoming"));
    listenai_hfp_ag_free(s);
    g_byte_array_unref(c.wire); g_string_free(c.text, true);
}

static void narrowband(void)
{
    for (unsigned negotiation = 0; negotiation < 2; negotiation++) {
        Capture c = {g_byte_array_new(), g_string_new(NULL)};
        ListenaiHFPAG *s = listenai_hfp_ag_new(emit, &c);
        listenai_hfp_ag_start(s);
        channel(s, 0);
        static const uint8_t record[] = {
            7, 0, 1, 0, 19, 0, 16,
            0x35, 14, 0x35, 12, 9, 0, 4, 0x35, 7, 0x35, 5, 0x19, 0, 3, 8, 1, 0};
        sdu(s, 0x40, record, sizeof(record));
        channel(s, 1);
        rf(s, 0, 0x73, NULL, 0);
        uint8_t pn[] = {0x81, 17, 2, 0xe0, 7, 0, 127, 0, 0, 15};
        rf(s, 0, 0xef, pn, sizeof(pn));
        rf(s, 2, 0x73, NULL, 0);
        at(s, &c, negotiation ? "AT+BRSF=128\r" : "AT+BRSF=0\r", "+BRSF: 512");
        if (negotiation) {
            at(s, &c, "AT+BAC=1\r", "OK");
            at(s, &c, "AT+BAC=2,12\r", "ERROR");
        }
        at(s, &c, "AT+CMER=3,0,0,1\r", negotiation ? "+BCS: 1" : "OK");
        if (negotiation) { at(s, &c, "AT+BCS=1\r", "OK"); }
        g_assert_cmpuint(listenai_hfp_ag_codec(s), ==, 1);
        at(s, &c, "AT+BCS=2\r", "ERROR");
        at(s, &c, "AT+BCC\r", "OK");
        listenai_hfp_ag_free(s);
        g_byte_array_unref(c.wire); g_string_free(c.text, true);
    }
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/hfp/rfcomm-call-gain-reset", control);
    g_test_add_func("/hfp/narrowband", narrowband);
    return g_test_run();
}
