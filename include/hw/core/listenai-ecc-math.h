/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_CORE_LISTENAI_ECC_MATH_H
#define HW_CORE_LISTENAI_ECC_MATH_H

#define LISTENAI_ECC_WORDS 16

/* Guest operand RAM uses least-significant words first. */
typedef struct ListenaiECCInt {
    uint32_t w[LISTENAI_ECC_WORDS];
} ListenaiECCInt;

typedef struct ListenaiECCPoint {
    ListenaiECCInt x, y;
    bool infinity;
} ListenaiECCPoint;

typedef struct ListenaiECCField {
    ListenaiECCInt modulus;
    unsigned words;
} ListenaiECCField;

bool listenai_ecc_field_valid(const ListenaiECCField *f);
ListenaiECCInt listenai_ecc_reduce(const ListenaiECCField *f, ListenaiECCInt a);
ListenaiECCInt listenai_ecc_add(const ListenaiECCField *f, ListenaiECCInt a, ListenaiECCInt b);
ListenaiECCInt listenai_ecc_sub(const ListenaiECCField *f, ListenaiECCInt a, ListenaiECCInt b);
ListenaiECCInt listenai_ecc_mul(const ListenaiECCField *f, ListenaiECCInt a, ListenaiECCInt b);
bool listenai_ecc_inv(const ListenaiECCField *f, ListenaiECCInt a, ListenaiECCInt *out);
ListenaiECCInt listenai_ecc_power_of_two(const ListenaiECCField *f, unsigned exponent);
ListenaiECCInt listenai_ecc_montgomery_parameter(const ListenaiECCField *f);
bool listenai_ecc_point_valid(const ListenaiECCField *f, ListenaiECCInt a, ListenaiECCInt b,
                          ListenaiECCPoint p);
bool listenai_ecc_point_add(const ListenaiECCField *f, ListenaiECCInt a, ListenaiECCPoint p,
                        ListenaiECCPoint q, ListenaiECCPoint *out);
bool listenai_ecc_point_mul(const ListenaiECCField *f, ListenaiECCInt a, ListenaiECCPoint p,
                        ListenaiECCInt scalar, ListenaiECCPoint *out);
#endif
