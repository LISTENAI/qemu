/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_RISCV_ARCS_BLUETOOTH_H
#define HW_RISCV_ARCS_BLUETOOTH_H
#include "hw/sysbus.h"
#include "qemu/timer.h"
#include "hw/core/listenai-br-peer.h"
#include "hw/core/listenai-cvsd.h"
typedef struct ArcsSoC ArcsSoC;
typedef struct ArcsBluetooth ArcsBluetooth;
typedef struct ArcsBTTarget {
    ArcsBluetooth *bt;
    QEMUTimer *event;
    unsigned index;
} ArcsBTTarget;
typedef struct ArcsBTActivity {
    ArcsBluetooth *bt;
    QEMUTimer *event, *br_tx;
    unsigned index;
    bool owned, started;
    uint32_t cs;
    uint64_t receive_ready, end;
    uint64_t window_end, br_busy_until, br_origin;
    bool connection, received_in_event, classic, br_page, synchronous;
    unsigned link, channel;
} ArcsBTActivity;
typedef struct ArcsBTLink {
    uint32_t cs, access_address, descriptor;
    unsigned sn, nesn, length;
    bool pending;
    uint8_t bytes[253];
} ArcsBTLink;
/* Decoded BR packet at the radio boundary. Addresses identify the access
 * code owner; headers retain the on-air LT_ADDR/TYPE/FLOW/ARQN/SEQN fields.
 * No HCI or firmware command is carried by this interface. */
typedef ListenaiBRPacket ArcsBRPacket;
/* Logical representation of an access-code-only packet (no BB header). */
#define ARCS_BR_ID LISTENAI_BR_ID
typedef struct ArcsBRLink {
    uint32_t cs, descriptor;
    uint8_t address[6];
    bool pending, sent, received, rx_ack, rx_flow, tx_flow;
    unsigned tx_seq, rx_seq;
    ArcsBRPacket packet;
} ArcsBRLink;
typedef struct ArcsBTSynchronous {
    ArcsBluetooth *bt;
    QEMUTimer *audio, *boundary;
    unsigned index, slot;
    uint32_t cs;
    bool active, received, transmitted, acknowledged;
    ArcsBRPacket packet;
    ListenaiCVSDPCM cvsd_rx, cvsd_tx;
} ArcsBTSynchronous;
struct ArcsBluetooth {
    ArcsSoC *soc;
    MemoryRegion io, channel_io;
    ArcsBTTarget targets[3];
    ArcsBTActivity activities[16];
    ArcsBTLink links[16];
    uint32_t fifo[64];
    unsigned fifo_head, fifo_count;
    uint64_t submitted, completed;
    QEMUTimer *reception, *scan_response, *data_response;
    QEMUTimer *aes_event, *clock_event;
    uint8_t aes_key[16], aes_input[16];
    uint32_t aes_address;
    uint8_t received[257];
    unsigned received_length, receive_index, receive_channel;
    uint64_t receive_start;
    uint64_t rx_accepted, rx_no_space, rx_invalid, rx_filtered;
    uint64_t tx_acknowledged, retransmissions;
    uint64_t channel_status_reads;
    unsigned current_channel;
    void (*transmit)(void *opaque, const uint8_t *pdu, unsigned length,
                     unsigned channel, uint32_t access_address, uint64_t half_microseconds);
    void *medium_opaque;
    QEMUTimer *br_reception, *br_response, *br_ab_load;
    ArcsBRPacket br_packet;
    ArcsBRLink br_links[16];
    ArcsBTSynchronous synchronous[3];
    unsigned br_receive_index;
    uint64_t br_receive_start;
    uint64_t br_received, br_filtered, br_no_space, br_invalid;
    void (*br_transmit)(void *opaque, const ArcsBRPacket *packet,
                        uint64_t half_microseconds);
    void (*br_window)(void *opaque, unsigned format, unsigned synchronous,
                      unsigned lt, const uint8_t address[6],
                      uint64_t start, uint64_t end);
    void *br_medium_opaque;
    uint32_t dm[0x200 / 4], ble[0x200 / 4];
    uint32_t classic[0x2a4 / 4];
    uint32_t classic_pending;
    uint32_t pending, sampled_hs, sampled_fine;
    int64_t epoch;
};
void arcs_bluetooth_init(ArcsSoC *soc);
void arcs_bluetooth_reset(ArcsSoC *soc);
/* Packet start from an explicit logical 1M medium; no guest-side shortcut. */
bool arcs_bluetooth_receive(ArcsBluetooth *s, const uint8_t *pdu, unsigned length,
                            unsigned channel, uint32_t access_address, bool crc_valid);
bool arcs_bluetooth_br_receive(ArcsBluetooth *s, const ArcsBRPacket *packet);
#endif
