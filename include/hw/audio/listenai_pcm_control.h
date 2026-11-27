/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_AUDIO_LISTENAI_PCM_CONTROL_H
#define HW_AUDIO_LISTENAI_PCM_CONTROL_H

#include "hw/audio/lisa_stream.h"
#include "qobject/qdict.h"
#include "qom/object.h"

typedef struct ListenaiPCMControl ListenaiPCMControl;

/* Host controls observe/produce samples only at the Codec's sample events. */
ListenaiPCMControl *listenai_pcm_control_new(Object *owner,
    const char *directory, LisaHostAudio *host);
bool listenai_pcm_control_input(ListenaiPCMControl *s, unsigned rate,
                               int16_t *sample);
void listenai_pcm_control_output(ListenaiPCMControl *s, unsigned rate,
                                int16_t sample, bool pa);
void listenai_pcm_control_snapshot(ListenaiPCMControl *s, QDict *state);
void listenai_pcm_control_reset(ListenaiPCMControl *s);
void listenai_pcm_control_free(ListenaiPCMControl *s);
#endif
