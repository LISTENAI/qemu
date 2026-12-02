/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/timer.h"
#include "hw/core/listenai-avrcp.h"

/* AVRCP 1.4 control channel: category 2 volume target, category 1
 * pass-through controller. No browsing, player inventory or synthetic track. */
struct ListenaiAVRCP {
    void (*emit)(void *, const uint8_t *, unsigned);
    void *opaque;
    QEMUTimer *deadline;
    unsigned volume, label, notify_label, key;
    bool notifying, pending, accepted;
    uint64_t operation;
    const char *error;
    const char *operation_error;
};
static void expired(void *opaque)
{
    ListenaiAVRCP *s = opaque;
    s->pending = false; s->accepted = false;
    s->operation_error = "AVRCP command response timed out";
}
ListenaiAVRCP *listenai_avrcp_new(void (*emit)(void *, const uint8_t *, unsigned), void *opaque)
{
    ListenaiAVRCP *s = g_new0(ListenaiAVRCP, 1);
    s->emit = emit; s->opaque = opaque; s->volume = 64;
    s->deadline = timer_new_ms(QEMU_CLOCK_VIRTUAL, expired, s);
    return s;
}
void listenai_avrcp_free(ListenaiAVRCP *s)
{
    if (s) { timer_free(s->deadline); g_free(s); }
}
void listenai_avrcp_cancel(ListenaiAVRCP *s)
{
    timer_del(s->deadline);
    if (s->pending) { s->operation_error = "AVRCP command interrupted"; }
    s->pending = s->notifying = s->accepted = false;
}
void listenai_avrcp_reset(ListenaiAVRCP *s)
{
    timer_del(s->deadline);
    s->pending = s->notifying = s->accepted = false; s->error = NULL;
    s->operation_error = NULL;
    s->label = 0; s->volume = 64; s->operation++;
}
static void vendor(ListenaiAVRCP *s, unsigned label, unsigned response,
                    unsigned id, const uint8_t *data, unsigned n)
{
    uint8_t out[64] = {(label << 4) | 2, 0x11, 0x0e, response, 0x48, 0,
                       0, 0x19, 0x58, id, 0, 0, n};
    assert(n <= sizeof(out) - 13);
    memcpy(out + 13, data, n); s->emit(s->opaque, out, 13 + n);
}
void listenai_avrcp_volume(ListenaiAVRCP *s, unsigned volume)
{
    assert(volume <= 127);
    if (volume == s->volume) { return; }
    s->volume = volume;
    if (s->notifying) {
        vendor(s, s->notify_label, 0x0d, 0x31, (uint8_t[]){0x0d, volume}, 2);
        s->notifying = false;
    }
}
void listenai_avrcp_receive(ListenaiAVRCP *s, const uint8_t *p, unsigned n)
{
    if (s->error) { return; }
    if (n < 3 || n > 512) { s->error = "Invalid AVRCP SDU size"; return; }
    unsigned label = p[0] >> 4;
    if (p[0] & 12) { s->error = "Unsupported fragmented AVCTP control SDU"; return; }
    if (p[1] != 0x11 || p[2] != 0x0e) {
        if (!(p[0] & 2)) {
            uint8_t out[3] = {(p[0] & 0xf0) | 3, p[1], p[2]};
            s->emit(s->opaque, out, 3);
        }
        return;
    }
    if (p[0] & 2) {
        if (!s->pending || label != s->label) { return; } /* Late/unowned response. */
        if ((p[0] & 1) || n != 8 || p[4] != 0x48 || p[5] != 0x7c ||
            p[6] != s->key || p[7] || (p[3] != 9 && p[3] != 10 && p[3] != 8)) {
            timer_del(s->deadline); s->pending = false;
            s->error = "Invalid AVRCP pass-through response"; return;
        }
        timer_del(s->deadline); s->pending = false; s->accepted = p[3] == 9;
        return;
    }
    if ((p[0] & 1) || n < 6 || p[3] > 4) { s->error = "Invalid AVRCP command"; return; }
    uint8_t out[512]; memcpy(out, p, n); out[0] |= 2; out[3] = 8;
    if (p[5] == 0x30 && p[3] == 1 && p[4] == 0xff && n == 11) {
        out[3] = 0x0c; memcpy(out + 6, (uint8_t[]){7,0x48,0xff,0xff,0xff}, 5);
    } else if (p[5] == 0x31 && p[3] == 1 && p[4] == 0xff && n == 11 && p[6] == 7) {
        out[3] = 0x0c; memcpy(out + 7, (uint8_t[]){0x48,0xff,0xff,0xff}, 4);
    } else if (p[5] == 0x7c && p[4] == 0x48 && p[3] == 0 && n == 8 && !p[7]) {
        unsigned key = p[6] & 127;
        if (key == 0x41 || key == 0x42) {
            out[3] = 9;
            if (!(p[6] & 128)) {
                unsigned volume = key == 0x41 ? MIN(127, s->volume + 1) : s->volume ? s->volume - 1 : 0;
                /* Reply to the command before the resulting notification. */
                s->emit(s->opaque, out, n); listenai_avrcp_volume(s, volume); return;
            }
        }
    } else if (p[5] == 0 && p[4] == 0x48 && n >= 13 &&
               !memcmp(p + 6, (uint8_t[]){0,0x19,0x58}, 3)) {
        unsigned id = p[9], size = lduw_be_p(p + 11);
        uint8_t reason = 1; /* Invalid parameter. */
        if (p[10] || size != n - 13) { goto reject; }
        if (id == 0x10 && p[3] == 1 && size == 1) {
            if (p[13] == 2) { vendor(s,label,12,id,(uint8_t[]){2,1,0,0x19,0x58},5); return; }
            if (p[13] == 3) { vendor(s,label,12,id,(uint8_t[]){3,1,0x0d},3); return; }
        } else if (id == 0x50 && p[3] == 0 && size == 1) {
            /* SetAbsoluteVolume never completes a pending local-change notification. */
            s->volume = p[13] & 127;
            vendor(s,label,9,id,(uint8_t[]){s->volume},1); return;
        } else if (id == 0x31 && p[3] == 3 && size == 5 && p[13] == 0x0d) {
            if (s->notifying) { goto reject; }
            s->notifying = true; s->notify_label = label;
            vendor(s,label,15,id,(uint8_t[]){0x0d,s->volume},2); return;
        } else { reason = 0; }
reject:
        vendor(s,label,10,id,&reason,1); return;
    }
    s->emit(s->opaque, out, n);
}
bool listenai_avrcp_button(ListenaiAVRCP *s, unsigned key, bool pressed)
{
    if (s->error || s->pending || (key != 0x44 && key != 0x45 && key != 0x46 &&
                                 key != 0x4b && key != 0x4c)) { return false; }
    s->label = (s->label + 1) & 15; s->operation++; s->pending = true; s->accepted = false;
    s->operation_error = NULL;
    s->key = key | (pressed ? 0 : 128);
    uint8_t out[] = {s->label << 4, 0x11, 0x0e, 0, 0x48, 0x7c, s->key, 0};
    timer_mod(s->deadline, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 2000);
    s->emit(s->opaque, out, sizeof(out)); return true;
}
char *listenai_avrcp_status(ListenaiAVRCP *s)
{
    return g_strdup_printf("{\"volume\":%u,\"operation\":%" PRIu64
        ",\"pending\":%s,\"accepted\":%s,\"error\":\"%s\"}", s->volume, s->operation,
        s->pending ? "true" : "false", s->accepted ? "true" : "false",
        s->operation_error ? s->operation_error : "");
}
const char *listenai_avrcp_error(ListenaiAVRCP *s) { return s->error; }
