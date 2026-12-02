/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_CORE_LISTENAI_HFP_AG_H
#define HW_CORE_LISTENAI_HFP_AG_H

typedef struct ListenaiHFPAG ListenaiHFPAG;
ListenaiHFPAG *listenai_hfp_ag_new(void (*emit)(void *, unsigned, const uint8_t *, unsigned), void *opaque);
void listenai_hfp_ag_free(ListenaiHFPAG *s);
void listenai_hfp_ag_reset(ListenaiHFPAG *s);
void listenai_hfp_ag_start(ListenaiHFPAG *s);
void listenai_hfp_ag_receive(ListenaiHFPAG *s, unsigned llid, const uint8_t *p, unsigned n);
const char *listenai_hfp_ag_error(ListenaiHFPAG *s);
bool listenai_hfp_ag_ready(ListenaiHFPAG *s);
unsigned listenai_hfp_ag_codec(ListenaiHFPAG *s);
bool listenai_hfp_ag_call(ListenaiHFPAG *s, const char *state);
bool listenai_hfp_ag_gain(ListenaiHFPAG *s, bool microphone, unsigned gain);
char *listenai_hfp_ag_status(ListenaiHFPAG *s);
#endif
