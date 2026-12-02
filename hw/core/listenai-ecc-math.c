/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "hw/core/listenai-ecc-math.h"

static const ListenaiECCInt one = { .w = { 1 } };

static int compare(ListenaiECCInt a, ListenaiECCInt b, unsigned n)
{
    for (unsigned i = n; i-- > 0;) {
        if (a.w[i] != b.w[i]) {
            return a.w[i] > b.w[i] ? 1 : -1;
        }
    }
    return 0;
}

static bool is_zero(ListenaiECCInt a, unsigned n)
{
    return compare(a, (ListenaiECCInt){ 0 }, n) == 0;
}

static bool bit(ListenaiECCInt a, unsigned i)
{
    return (a.w[i / 32] >> (i % 32)) & 1;
}

static ListenaiECCInt add(ListenaiECCInt a, ListenaiECCInt b, unsigned n, uint32_t *carry)
{
    ListenaiECCInt sum = { 0 };
    uint64_t acc = 0;
    for (unsigned i = 0; i < n; i++) {
        acc = (uint64_t)a.w[i] + b.w[i] + (acc >> 32);
        sum.w[i] = acc;
    }
    *carry = acc >> 32;
    return sum;
}

static ListenaiECCInt sub(ListenaiECCInt a, ListenaiECCInt b, unsigned n)
{
    ListenaiECCInt diff = { 0 };
    uint64_t borrow = 0;
    for (unsigned i = 0; i < n; i++) {
        uint64_t rhs = (uint64_t)b.w[i] + borrow;
        diff.w[i] = a.w[i] - rhs;
        borrow = a.w[i] < rhs;
    }
    return diff;
}

static ListenaiECCInt half(ListenaiECCInt a, unsigned n, uint32_t carry)
{
    for (unsigned i = n; i-- > 0;) {
        uint32_t low = a.w[i] & 1;
        a.w[i] = (a.w[i] >> 1) | (carry << 31);
        carry = low;
    }
    return a;
}

bool listenai_ecc_field_valid(const ListenaiECCField *f)
{
    return f->words && f->words <= LISTENAI_ECC_WORDS &&
           (f->modulus.w[0] & 1) && compare(f->modulus, one, f->words) > 0;
}

/* Inputs are residues in [0, modulus). */
ListenaiECCInt listenai_ecc_add(const ListenaiECCField *f, ListenaiECCInt a, ListenaiECCInt b)
{
    uint32_t carry;
    ListenaiECCInt sum = add(a, b, f->words, &carry);
    if (carry || compare(sum, f->modulus, f->words) >= 0) {
        sum = sub(sum, f->modulus, f->words);
    }
    return sum;
}

ListenaiECCInt listenai_ecc_sub(const ListenaiECCField *f, ListenaiECCInt a, ListenaiECCInt b)
{
    if (compare(a, b, f->words) < 0) {
        return sub(f->modulus, sub(b, a, f->words), f->words);
    }
    return sub(a, b, f->words);
}

ListenaiECCInt listenai_ecc_reduce(const ListenaiECCField *f, ListenaiECCInt a)
{
    ListenaiECCInt r = { 0 };
    if (compare(a, f->modulus, f->words) < 0) {
        return a;
    }
    for (unsigned i = f->words * 32; i-- > 0;) {
        r = listenai_ecc_add(f, r, r);
        if (bit(a, i)) {
            r = listenai_ecc_add(f, r, one);
        }
    }
    return r;
}

ListenaiECCInt listenai_ecc_mul(const ListenaiECCField *f, ListenaiECCInt a, ListenaiECCInt b)
{
    ListenaiECCInt r = { 0 };
    for (unsigned i = 0; i < f->words * 32; i++) {
        if (bit(b, i)) {
            r = listenai_ecc_add(f, r, a);
        }
        a = listenai_ecc_add(f, a, a);
    }
    return r;
}

static ListenaiECCInt half_residue(const ListenaiECCField *f, ListenaiECCInt a)
{
    uint32_t carry = 0;
    if (a.w[0] & 1) {
        a = add(a, f->modulus, f->words, &carry);
    }
    return half(a, f->words, carry);
}

/* Binary extended GCD: u = a*x and v = a*y (mod modulus). */
bool listenai_ecc_inv(const ListenaiECCField *f, ListenaiECCInt a, ListenaiECCInt *out)
{
    ListenaiECCInt u = a, v = f->modulus, x = one, y = { 0 };
    unsigned n = f->words;

    for (unsigned i = 0; i < n * 64; i++) {
        if (compare(u, one, n) == 0) {
            *out = x;
            return true;
        }
        if (compare(v, one, n) == 0) {
            *out = y;
            return true;
        }
        if (is_zero(u, n) || is_zero(v, n)) {
            break;
        }
        if (!(u.w[0] & 1)) {
            u = half(u, n, 0);
            x = half_residue(f, x);
        } else if (!(v.w[0] & 1)) {
            v = half(v, n, 0);
            y = half_residue(f, y);
        } else if (compare(u, v, n) >= 0) {
            u = half(sub(u, v, n), n, 0);
            x = half_residue(f, listenai_ecc_sub(f, x, y));
        } else {
            v = half(sub(v, u, n), n, 0);
            y = half_residue(f, listenai_ecc_sub(f, y, x));
        }
    }
    return false;
}

ListenaiECCInt listenai_ecc_power_of_two(const ListenaiECCField *f, unsigned exponent)
{
    ListenaiECCInt r = one;
    for (unsigned i = 0; i < exponent; i++) {
        r = listenai_ecc_add(f, r, r);
    }
    return r;
}

/*
 * D1 holds -modulus^-1 modulo the selected power-of-two radix. Each
 * additional bit is chosen to make the truncated product all ones.
 */
ListenaiECCInt listenai_ecc_montgomery_parameter(const ListenaiECCField *f)
{
    ListenaiECCInt r = { 0 }, product = { 0 }, shifted = f->modulus;
    for (unsigned i = 0; i < f->words * 32; i++) {
        uint32_t discarded;
        if (!bit(product, i)) {
            r.w[i / 32] |= UINT32_C(1) << (i % 32);
            product = add(product, shifted, f->words, &discarded);
        }
        shifted = add(shifted, shifted, f->words, &discarded);
    }
    return r;
}

bool listenai_ecc_point_valid(const ListenaiECCField *f, ListenaiECCInt a, ListenaiECCInt b,
                          ListenaiECCPoint p)
{
    if (p.infinity || compare(p.x, f->modulus, f->words) >= 0 ||
        compare(p.y, f->modulus, f->words) >= 0) {
        return false;
    }
    ListenaiECCInt left = listenai_ecc_mul(f, p.y, p.y);
    ListenaiECCInt right = listenai_ecc_mul(f, p.x, p.x);
    right = listenai_ecc_mul(f, listenai_ecc_add(f, right, a), p.x);
    right = listenai_ecc_add(f, right, b);
    return compare(left, right, f->words) == 0;
}

bool listenai_ecc_point_add(const ListenaiECCField *f, ListenaiECCInt a, ListenaiECCPoint p,
                        ListenaiECCPoint q, ListenaiECCPoint *out)
{
    ListenaiECCInt dx, dy, inv, slope;
    if (p.infinity || q.infinity) {
        *out = p.infinity ? q : p;
        return true;
    }
    if (compare(p.x, q.x, f->words) == 0) {
        if (is_zero(listenai_ecc_add(f, p.y, q.y), f->words)) {
            *out = (ListenaiECCPoint){ .infinity = true };
            return true;
        }
        if (compare(p.y, q.y, f->words) != 0) {
            return false;
        }
        ListenaiECCInt xx = listenai_ecc_mul(f, p.x, p.x);
        dy = listenai_ecc_add(f, listenai_ecc_add(f, xx, xx), listenai_ecc_add(f, xx, a));
        dx = listenai_ecc_add(f, p.y, p.y);
    } else {
        dy = listenai_ecc_sub(f, q.y, p.y);
        dx = listenai_ecc_sub(f, q.x, p.x);
    }
    if (!listenai_ecc_inv(f, dx, &inv)) {
        return false;
    }
    slope = listenai_ecc_mul(f, dy, inv);
    out->x = listenai_ecc_mul(f, slope, slope);
    out->x = listenai_ecc_sub(f, listenai_ecc_sub(f, out->x, p.x), q.x);
    out->y = listenai_ecc_mul(f, slope, listenai_ecc_sub(f, p.x, out->x));
    out->y = listenai_ecc_sub(f, out->y, p.y);
    out->infinity = false;
    return true;
}

bool listenai_ecc_point_mul(const ListenaiECCField *f, ListenaiECCInt a, ListenaiECCPoint p,
                        ListenaiECCInt scalar, ListenaiECCPoint *out)
{
    ListenaiECCPoint result = { .infinity = true };
    for (unsigned i = f->words * 32; i-- > 0;) {
        if (!listenai_ecc_point_add(f, a, result, result, &result) ||
            (bit(scalar, i) && !listenai_ecc_point_add(f, a, result, p, &result))) {
            return false;
        }
    }
    *out = result;
    return true;
}
