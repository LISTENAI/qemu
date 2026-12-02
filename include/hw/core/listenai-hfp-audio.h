/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_CORE_LISTENAI_HFP_AUDIO_H
#define HW_CORE_LISTENAI_HFP_AUDIO_H
typedef struct ListenaiHFPAudio ListenaiHFPAudio;
ListenaiHFPAudio *listenai_hfp_audio_new(void);
void listenai_hfp_audio_free(ListenaiHFPAudio *s);
void listenai_hfp_audio_reset(ListenaiHFPAudio *s);
bool listenai_hfp_audio_codec(ListenaiHFPAudio *s, unsigned codec);
bool listenai_hfp_audio_begin(ListenaiHFPAudio *s);
void listenai_hfp_audio_end(ListenaiHFPAudio *s);
bool listenai_hfp_audio_push(ListenaiHFPAudio *s, const uint8_t *pcm, unsigned bytes);
bool listenai_hfp_audio_encode(ListenaiHFPAudio *s, uint8_t frame[60]);
bool listenai_hfp_audio_decode(ListenaiHFPAudio *s, const uint8_t *frame, unsigned bytes, uint64_t at);
char *listenai_hfp_audio_status(ListenaiHFPAudio *s);
char *listenai_hfp_audio_read(ListenaiHFPAudio *s);
void listenai_hfp_audio_record(ListenaiHFPAudio *s, bool enabled);
const char *listenai_hfp_audio_error(ListenaiHFPAudio *s);
#endif
