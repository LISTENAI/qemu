/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "hw/core/listenai-br-crypto.h"
#include "hw/core/listenai-ecc-math.h"
#include "qemu/bswap.h"

static const ListenaiECCField p192 = {
    .words = 6,
    .modulus.w = { 0xffffffff, 0xffffffff, 0xfffffffe, 0xffffffff,
                   0xffffffff, 0xffffffff },
};
static const ListenaiECCInt p192_a = {
    .w = { 0xfffffffc, 0xffffffff, 0xfffffffe, 0xffffffff, 0xffffffff, 0xffffffff },
};
static const ListenaiECCInt p192_b = {
    .w = { 0xc146b9b1, 0xfeb8deec, 0x72243049, 0x0fa7e9ab, 0xe59c80e7, 0x64210519 },
};
static const ListenaiECCPoint p192_g = {
    .x.w = { 0x82ff1012, 0xf4ff0afd, 0x43a18800, 0x7cbf20eb, 0xb03090f6, 0x188da80e },
    .y.w = { 0x1e794811, 0x73f977a1, 0x6b24cdd5, 0x631011ed, 0xffc8da78, 0x07192b95 },
};

static ListenaiECCInt p192_read(const uint8_t *p)
{
    ListenaiECCInt v = { 0 };
    for (unsigned i = 0; i < 6; i++) { v.w[i] = ldl_le_p(p + 4 * i); }
    return v;
}

static bool p192_scalar(const uint8_t *p, ListenaiECCInt *v)
{
    static const uint32_t order[] = {
        0xb4d22831, 0x146bc9b1, 0x99def836, 0xffffffff, 0xffffffff, 0xffffffff,
    };
    *v = p192_read(p);
    uint32_t nonzero = 0;
    for (unsigned i = 0; i < 6; i++) { nonzero |= v->w[i]; }
    if (!nonzero) { return false; }
    for (unsigned i = 6; i-- > 0;) {
        if (v->w[i] != order[i]) { return v->w[i] < order[i]; }
    }
    return false;
}

bool listenai_br_public(const uint8_t private_key[24], uint8_t public_key[48])
{
    ListenaiECCInt scalar;
    ListenaiECCPoint result;
    if (!p192_scalar(private_key, &scalar) ||
        !listenai_ecc_point_mul(&p192, p192_a, p192_g, scalar, &result) || result.infinity) {
        return false;
    }
    for (unsigned i = 0; i < 6; i++) {
        stl_le_p(public_key + i * 4, result.x.w[i]);
        stl_le_p(public_key + 24 + i * 4, result.y.w[i]);
    }
    return true;
}

bool listenai_br_shared(const uint8_t private_key[24],
                        const uint8_t public_key[48], uint8_t shared[24])
{
    ListenaiECCInt scalar;
    ListenaiECCPoint peer = { .x = p192_read(public_key), .y = p192_read(public_key + 24) };
    ListenaiECCPoint result;
    if (!p192_scalar(private_key, &scalar) ||
        !listenai_ecc_point_valid(&p192, p192_a, p192_b, peer) ||
        !listenai_ecc_point_mul(&p192, p192_a, peer, scalar, &result) || result.infinity) {
        return false;
    }
    for (unsigned i = 0; i < 6; i++) { stl_be_p(shared + 4 * i, result.x.w[5 - i]); }
    return true;
}

void listenai_br_hmac(const uint8_t *key, size_t key_length,
                      const uint8_t *message, size_t length, uint8_t out[16])
{
    GHmac *hmac = g_hmac_new(G_CHECKSUM_SHA256, key, key_length);
    uint8_t digest[32];
    gsize size = sizeof(digest);
    g_hmac_update(hmac, message, length);
    g_hmac_get_digest(hmac, digest, &size);
    memcpy(out, digest, 16);
    memset(digest, 0, sizeof(digest));
    g_hmac_unref(hmac);
}

/* Bluetooth Core Vol 2 H, section 6, figures 6.2 and 6.3. */
static void safer_mix(uint8_t v[16], const uint8_t key[16])
{
    for (unsigned i = 0; i < 16; i++) {
        v[i] = (i % 4 == 0 || i % 4 == 3) ? v[i] ^ key[i] : v[i] + key[i];
    }
}

static void safer(const uint8_t key[16], const uint8_t input[16],
                  bool prime, uint8_t out[16])
{
    static const unsigned perm[16] = {
        8, 11, 12, 15, 2, 1, 6, 5, 10, 9, 14, 13, 0, 7, 4, 3
    };
    uint8_t exp[256], log[256], state[17], keys[17][16], v[16];
    unsigned power = 1;
    for (unsigned i = 0; i < 256; i++) {
        exp[i] = power & 255;
        log[exp[i]] = i;
        power = power * 45 % 257;
    }
    memcpy(state, key, 16);
    state[16] = 0;
    for (unsigned i = 0; i < 16; i++) { state[16] ^= key[i]; }
    memcpy(keys[0], key, 16);
    for (unsigned p = 2; p <= 17; p++) {
        for (unsigned i = 0; i < 17; i++) {
            state[i] = (state[i] << 3) | (state[i] >> 5);
        }
        for (unsigned i = 0; i < 16; i++) {
            /* 45^256 = 1 (mod 257), so exp[0] also covers exponent 256. */
            keys[p - 1][i] = state[(i + p - 1) % 17] +
                             exp[exp[(17 * p + i + 1) & 255]];
        }
    }
    memcpy(v, input, 16);
    for (unsigned round = 0; round < 8; round++) {
        if (prime && round == 2) { safer_mix(v, input); }
        safer_mix(v, keys[round * 2]);
        for (unsigned i = 0; i < 16; i++) {
            v[i] = (i % 4 == 0 || i % 4 == 3) ?
                exp[v[i]] + keys[round * 2 + 1][i] :
                log[v[i]] ^ keys[round * 2 + 1][i];
        }
        for (unsigned stage = 0; stage < 4; stage++) {
            uint8_t next[16];
            for (unsigned i = 0; i < 16; i += 2) {
                next[i] = 2 * v[i] + v[i + 1];
                next[i + 1] = v[i] + v[i + 1];
            }
            for (unsigned i = 0; i < 16; i++) {
                v[i] = next[stage < 3 ? perm[i] : i];
            }
        }
    }
    safer_mix(v, keys[16]);
    memcpy(out, v, 16);
}

static void br_hash(const uint8_t key[16], const uint8_t random[16],
                    const uint8_t *other, unsigned size, uint8_t out[16])
{
    static const uint8_t offset[8] = { 233, 229, 223, 193, 179, 167, 149, 131 };
    uint8_t v[16], tweaked[16];
    safer(key, random, false, v);
    for (unsigned i = 0; i < 16; i++) {
        v[i] = (v[i] ^ random[i]) + other[i % size];
        bool use_xor = i < 8 ? (i & 1) : !(i & 1);
        tweaked[i] = use_xor ? key[i] ^ offset[i % 8] : key[i] + offset[i % 8];
    }
    safer(tweaked, v, true, out);
}

void listenai_br_e1(const uint8_t key[16], const uint8_t random[16],
                    const uint8_t address[6], uint8_t out[16])
{
    br_hash(key, random, address, 6, out);
}

void listenai_br_e3(const uint8_t key[16], const uint8_t random[16],
                    const uint8_t aco[12], uint8_t out[16])
{
    br_hash(key, random, aco, 12, out);
}

static const unsigned lengths[4] = { 25, 31, 33, 39 };
static const unsigned taps[4][4] = {
    { 24, 19, 11, 7 }, { 30, 23, 15, 11 },
    { 32, 27, 23, 3 }, { 38, 35, 27, 3 }
};

typedef struct BRStream {
    uint64_t reg[4];
    unsigned current, previous;
} BRStream;

static unsigned e0_output(BRStream *s)
{
    static const unsigned t2[4] = { 0, 3, 1, 2 };
    unsigned sum = 0;
    for (unsigned i = 0; i < 4; i++) {
        sum += (s->reg[i] >> (i < 2 ? 23 : 31)) & 1;
    }
    unsigned bit = (sum ^ s->current) & 1;
    unsigned next = ((sum + s->current) / 2) ^ s->current ^ t2[s->previous];
    s->previous = s->current;
    s->current = next;
    return bit;
}

static void e0_shift(BRStream *s, const uint64_t input[4], unsigned tick)
{
    for (unsigned i = 0; i < 4; i++) {
        unsigned bit = tick < 64 ? (input[i] >> tick) & 1 : 0;
        if (tick >= lengths[i]) {
            for (unsigned j = 0; j < 4; j++) {
                bit ^= (s->reg[i] >> taps[i][j]) & 1;
            }
        }
        s->reg[i] = ((s->reg[i] << 1) | bit) & ((UINT64_C(1) << lengths[i]) - 1);
    }
}

void listenai_br_e0(const uint8_t key[16], const uint8_t address[6],
                    uint32_t clock, uint8_t *stream, size_t length)
{
    BRStream s = { 0 };
    uint32_t cl = clock >> 1;
    uint64_t input[4];
    uint8_t z[16] = { 0 };
    unsigned saved_current = 0, saved_previous = 0;
    for (unsigned i = 0; i < 4; i++) {
        unsigned prefix = i & 1 ? 7 : 1;
        input[i] = 0;
        for (unsigned j = 0; j < 4; j++) {
            input[i] |= (uint64_t)key[i + 4 * j] << (prefix + j * 8);
        }
    }
    input[0] |= ((cl >> 24) & 1) | ((uint64_t)((cl >> 8) & 255) << 33) |
                ((uint64_t)address[2] << 41);
    input[1] |= 1 | ((cl & 15) << 3) | ((uint64_t)address[0] << 39) |
                ((uint64_t)address[3] << 47);
    input[2] |= ((cl >> 25) & 1) | ((uint64_t)((cl >> 16) & 255) << 33) |
                ((uint64_t)address[4] << 41);
    input[3] |= 7 | (((cl >> 4) & 15) << 3) | ((uint64_t)address[1] << 39) |
                ((uint64_t)address[5] << 47);
    for (unsigned tick = 0; tick < 240; tick++) {
        if (tick >= 39) {
            saved_current = s.current;
            saved_previous = s.previous;
            unsigned bit = e0_output(&s);
            if (tick >= 112) { z[(tick - 112) / 8] |= bit << ((tick - 112) % 8); }
        }
        e0_shift(&s, input, tick);
    }
    /* Parallel reload preserves the blend state used for symbol 239; it
     * does not clock the combiner (Vol 2 G, E0 samples, symbols 239/240). */
    s.current = saved_current;
    s.previous = saved_previous;
    for (unsigned i = 0; i < 4; i++) {
        s.reg[i] = z[i] | ((uint64_t)z[i + 4] << 8) | ((uint64_t)z[i + 8] << 16);
    }
    s.reg[0] |= (uint64_t)(z[12] & 1) << 24;
    s.reg[1] |= (uint64_t)(z[12] >> 1) << 24;
    s.reg[2] |= ((uint64_t)z[13] << 24) | ((uint64_t)(z[15] & 1) << 32);
    s.reg[3] |= ((uint64_t)z[14] << 24) | ((uint64_t)(z[15] >> 1) << 32);
    memset(stream, 0, length);
    for (size_t i = 0; i < length; i++) {
        for (unsigned bit = 0; bit < 8; bit++) {
            stream[i] |= e0_output(&s) << bit;
            e0_shift(&s, input, 240);
        }
    }
}

/* Core Vol 2 B 7.1.2. UAP0 occupies the leftmost of the eight initial
 * stages; bytes including the resulting CRC are transmitted LSB first. */
uint16_t listenai_br_crc(uint8_t uap, const uint8_t *data, size_t length)
{
    uint16_t crc = 0;
    for (unsigned i = 0; i < 8; i++) { crc |= ((uap >> i) & 1) << (15 - i); }
    for (size_t i = 0; i < length; i++) {
        for (unsigned bit = 0; bit < 8; bit++) {
            unsigned feedback = (crc ^ (data[i] >> bit)) & 1;
            crc = (crc >> 1) ^ (feedback ? 0x8408 : 0);
        }
    }
    return crc;
}
