/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_CORE_LISTENAI_BR_CRYPTO_H
#define HW_CORE_LISTENAI_BR_CRYPTO_H

/* Core Vol 2 H section 6. Inputs and outputs use least-significant octet
 * first, as in Vol 2 G section 10. E1 returns SRES followed by ACO. */
void listenai_br_e1(const uint8_t key[16], const uint8_t random[16],
                    const uint8_t address[6], uint8_t out[16]);
void listenai_br_e3(const uint8_t key[16], const uint8_t random[16],
                    const uint8_t aco[12], uint8_t out[16]);

/* Core Vol 2 H sections 4.4-4.6. Session key is already length-reduced.
 * clock is the Central's half-slot counter (CLK27..0); address is LSO first.
 * The stream includes the payload header and CRC, but not the packet header. */
void listenai_br_e0(const uint8_t key[16], const uint8_t address[6],
                    uint32_t clock, uint8_t *stream, size_t length);
uint16_t listenai_br_crc(uint8_t uap, const uint8_t *data, size_t length);

/* P-192 SSP operands use LSO-first private/public key octets on the wire;
 * the shared X coordinate is returned MSO-first for f2/f3. Invalid scalars,
 * non-canonical coordinates, infinity and off-curve points are rejected. */
bool listenai_br_public(const uint8_t private_key[24], uint8_t public_key[48]);
bool listenai_br_shared(const uint8_t private_key[24],
                        const uint8_t public_key[48], uint8_t shared[24]);
void listenai_br_hmac(const uint8_t *key, size_t key_length,
                      const uint8_t *message, size_t length, uint8_t out[16]);
#endif
