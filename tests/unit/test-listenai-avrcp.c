/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "system/cpu-timers.h"
#include "hw/core/listenai-avrcp.h"

static int64_t virtual_ns;
int64_t cpu_get_clock(void) { return virtual_ns; }
static void notify(void *opaque, QEMUClockType type) { }
typedef struct Capture { uint8_t packets[8][512]; unsigned sizes[8], count; } Capture;
static void emit(void *opaque, const uint8_t *p, unsigned n)
{
    Capture *c = opaque;
    g_assert_cmpuint(c->count, <, 8); g_assert_cmpuint(n, <=, 512);
    memcpy(c->packets[c->count], p, n); c->sizes[c->count++] = n;
}
static void volume(void)
{
    Capture c = {0}; ListenaiAVRCP *s = listenai_avrcp_new(emit, &c);
    uint8_t command[] = {0x10,0x11,0x0e,3,0x48,0,0,0x19,0x58,0x31,0,0,5,0x0d,0,0,0,0};
    listenai_avrcp_receive(s, command, sizeof(command));
    g_assert_cmpuint(c.count, ==, 1);
    g_assert_cmpmem(c.packets[0], 15, ((uint8_t[]){0x12,0x11,0x0e,15,0x48,0,0,0x19,0x58,0x31,0,0,2,0x0d,64}), 15);
    /* Remote absolute volume must not complete the local-change registration. */
    uint8_t set[] = {0x20,0x11,0x0e,0,0x48,0,0,0x19,0x58,0x50,0,0,1,100};
    listenai_avrcp_receive(s, set, sizeof(set));
    g_assert_cmpuint(c.count, ==, 2); g_assert_cmpuint(c.packets[1][3], ==, 9);
    listenai_avrcp_volume(s, 100); g_assert_cmpuint(c.count, ==, 2);
    listenai_avrcp_volume(s, 45); g_assert_cmpuint(c.count, ==, 3);
    g_assert_cmpuint(c.packets[2][0], ==, 0x12); g_assert_cmpuint(c.packets[2][3], ==, 13);
    g_assert_cmpuint(c.packets[2][14], ==, 45);
    listenai_avrcp_volume(s, 46); g_assert_cmpuint(c.count, ==, 3);
    /* Re-register; an actual volume key press replies, then notifies once. */
    listenai_avrcp_receive(s, command, sizeof(command));
    uint8_t key[] = {0x30,0x11,0x0e,0,0x48,0x7c,0x41,0};
    listenai_avrcp_receive(s, key, sizeof(key));
    g_assert_cmpuint(c.count, ==, 6); g_assert_cmpuint(c.packets[4][3], ==, 9);
    g_assert_cmpuint(c.packets[5][14], ==, 47);
    key[6] |= 128; listenai_avrcp_receive(s, key, sizeof(key));
    g_assert_cmpuint(c.count, ==, 7);
    g_assert_null(listenai_avrcp_error(s)); listenai_avrcp_free(s);
}
static void controller(void)
{
    Capture c = {0}; ListenaiAVRCP *s = listenai_avrcp_new(emit, &c);
    g_assert_true(listenai_avrcp_button(s, 0x44, true));
    g_assert_false(listenai_avrcp_button(s, 0x44, false));
    uint8_t response[] = {0x22,0x11,0x0e,9,0x48,0x7c,0x44,0};
    listenai_avrcp_receive(s, response, sizeof(response)); /* Different transaction. */
    g_assert_false(listenai_avrcp_button(s, 0x44, false));
    response[0] = c.packets[0][0] | 2;
    listenai_avrcp_receive(s, response, sizeof(response));
    g_autofree char *status = listenai_avrcp_status(s);
    g_assert_nonnull(strstr(status, "\"accepted\":true"));
    g_assert_true(listenai_avrcp_button(s, 0x44, false));
    g_assert_cmpuint(c.packets[1][6], ==, 0xc4);
    virtual_ns += 2000000001; qemu_clock_run_timers(QEMU_CLOCK_VIRTUAL);
    g_assert_null(listenai_avrcp_error(s));
    g_autofree char *timed_out = listenai_avrcp_status(s);
    g_assert_nonnull(strstr(timed_out, "AVRCP command response timed out"));
    response[0] = c.packets[1][0] | 2; response[6] = 0xc4;
    listenai_avrcp_receive(s, response, sizeof(response));
    g_autofree char *late = listenai_avrcp_status(s);
    g_assert_cmpstr(late, ==, timed_out); /* A late ACK cannot complete it. */
    g_assert_true(listenai_avrcp_button(s, 0x45, true));
    listenai_avrcp_receive(s, response, sizeof(response));
    g_autofree char *next = listenai_avrcp_status(s);
    g_assert_nonnull(strstr(next, "\"pending\":true"));
    listenai_avrcp_reset(s);
    g_assert_true(listenai_avrcp_button(s, 0x45, true));
    listenai_avrcp_reset(s);
    virtual_ns += 3000000000; qemu_clock_run_timers(QEMU_CLOCK_VIRTUAL);
    g_assert_null(listenai_avrcp_error(s)); listenai_avrcp_free(s);
}
static void malformed(void)
{
    Capture c = {0}; ListenaiAVRCP *s = listenai_avrcp_new(emit, &c);
    uint8_t badpid[] = {0x50,0x12,0x34};
    listenai_avrcp_receive(s, badpid, sizeof(badpid));
    g_assert_cmpmem(c.packets[0], 3, ((uint8_t[]){0x53,0x12,0x34}), 3);
    uint8_t badvendor[] = {0x60,0x11,0x0e,0,0x48,0,0,0x19,0x58,0x50,0,0,1};
    listenai_avrcp_receive(s, badvendor, sizeof(badvendor));
    g_assert_cmpuint(c.packets[1][3], ==, 10); g_assert_cmpuint(c.packets[1][13], ==, 1);
    listenai_avrcp_receive(s, badpid, 2);
    g_assert_nonnull(listenai_avrcp_error(s)); listenai_avrcp_free(s);
}
int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL); init_clocks(notify); qemu_clock_enable(QEMU_CLOCK_VIRTUAL, true);
    g_test_add_func("/avrcp/volume", volume);
    g_test_add_func("/avrcp/controller", controller);
    g_test_add_func("/avrcp/malformed", malformed);
    return g_test_run();
}
