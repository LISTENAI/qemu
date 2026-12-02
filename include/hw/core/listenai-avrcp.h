/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_CORE_LISTENAI_AVRCP_H
#define HW_CORE_LISTENAI_AVRCP_H
/* AVCTP control SDUs. The endpoint owns its rendering volume; remote
 * playback is controlled only by actual acknowledged pass-through commands. */
typedef struct ListenaiAVRCP ListenaiAVRCP;
ListenaiAVRCP *listenai_avrcp_new(void (*emit)(void *, const uint8_t *, unsigned), void *opaque);
void listenai_avrcp_free(ListenaiAVRCP *s);
void listenai_avrcp_cancel(ListenaiAVRCP *s);
void listenai_avrcp_reset(ListenaiAVRCP *s);
void listenai_avrcp_receive(ListenaiAVRCP *s, const uint8_t *p, unsigned n);
bool listenai_avrcp_button(ListenaiAVRCP *s, unsigned key, bool pressed);
void listenai_avrcp_volume(ListenaiAVRCP *s, unsigned volume);
char *listenai_avrcp_status(ListenaiAVRCP *s);
const char *listenai_avrcp_error(ListenaiAVRCP *s);
#endif
