/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_CORE_LISTENAI_BR_PAIRING_H
#define HW_CORE_LISTENAI_BR_PAIRING_H

/* SSP Just Works, followed by mutual E1 authentication and E0.
 * This endpoint has its own keys and sees only LMP PDUs, never guest RAM.
 * Keys are not part of the observable status or packet history. */
typedef struct ListenaiBRPairing {
    uint8_t local[6], remote[6];
    uint8_t private_key[24], public_key[48], peer_key[48], dhkey[24];
    uint8_t nonce[16], peer_nonce[16], commitment[16], peer_io[3];
    uint8_t link_key[16], challenge[16], aco[12], random[16], session_key[16];
    unsigned state, sent, received;
    bool paired, authenticated, answered, encrypt_requested, encrypted, enc_rx, enc_tx;
    bool resuming, responder;
    bool encryption_pending, key_size_agreed;
    const char *error;
    void (*emit)(void *, const uint8_t *, unsigned);
    void *opaque;
} ListenaiBRPairing;

bool listenai_br_pairing_init(ListenaiBRPairing *s, const uint8_t local[6],
                              const uint8_t remote[6],
                              void (*emit)(void *, const uint8_t *, unsigned), void *opaque);
void listenai_br_pairing_resume(ListenaiBRPairing *s, const uint8_t key[16]);
/* Select the peripheral/responder before receiving the first SSP PDU. */
void listenai_br_pairing_responder(ListenaiBRPairing *s);
void listenai_br_pairing_clear(ListenaiBRPairing *s);
/* 0: not a pairing PDU, 1: consumed, -1: authentication/protocol failure. */
int listenai_br_pairing_receive(ListenaiBRPairing *s, const uint8_t *p, unsigned length);
/* Encryption switches at the actual start-encryption packet transmission. */
void listenai_br_pairing_sent(ListenaiBRPairing *s, const uint8_t *p, unsigned length);
#endif
