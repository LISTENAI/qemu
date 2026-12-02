/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_CORE_LISTENAI_BR_PEER_H
#define HW_CORE_LISTENAI_BR_PEER_H
#include "qapi/error.h"

/* Logical radio boundary, retaining BB headers, packet timing and cipher
 * bytes. No HCI commands, guest pointers or controller state cross it. */
typedef struct ListenaiBRPacket {
    uint8_t address[6];
    uint16_t header, payload_header;
    unsigned channel, length;
    bool crc_valid;
    unsigned synchronous; /* 0 ACL, 1 SCO, 2 eSCO. */
    unsigned rate; /* 0 BR, 2/3 EDR bits per symbol. */
    uint8_t payload[1021];
    unsigned wire_length;
    uint8_t wire[1024];
} ListenaiBRPacket;
#define LISTENAI_BR_ID 0x400

typedef struct ListenaiBRPeer ListenaiBRPeer;
ListenaiBRPeer *listenai_br_peer_new(bool (*receive)(void *, const ListenaiBRPacket *),
                                    void *opaque, int64_t *epoch);
bool listenai_br_peer_active(ListenaiBRPeer *s);
void listenai_br_peer_free(ListenaiBRPeer *s);
void listenai_br_peer_reset(ListenaiBRPeer *s);
void listenai_br_peer_window(ListenaiBRPeer *s, unsigned format, unsigned synchronous,
                             unsigned lt, const uint8_t address[6], uint64_t start, uint64_t end);
void listenai_br_peer_transmit(ListenaiBRPeer *s, const ListenaiBRPacket *p, uint64_t at);
char *listenai_br_peer_command(ListenaiBRPeer *s, const char *command, Error **errp);
#endif
