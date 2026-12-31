/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
/* --- IEEE 754 binary128 (glibc's long double on AArch64) ---------------
 * Darwin's long double is binary64, so its runtime has no __*tf* helpers.
 * Values travel in Q registers: a 16-byte vector type gets the same
 * AAPCS64 treatment as long double. Round to nearest, ties to even. */
typedef unsigned __int128 q_u128;
typedef unsigned long long q_vec __attribute__((vector_size(16)));
#define Q_BIAS 16383
#define Q_FRAC_MASK ((((q_u128)1) << 112) - 1)
#define Q_IMPLICIT (((q_u128)1) << 112)
#define Q_INF(sign) (((q_u128)(sign) << 127) | ((q_u128)0x7fff << 112))
#define Q_QNAN (((q_u128)0x7fff << 112) | ((q_u128)1 << 111))
enum { Q_ZERO, Q_FINITE, Q_INFINITE, Q_NAN };

static q_u128 q_bits(q_vec v) { q_u128 r; memcpy(&r, &v, sizeof(r)); return r; }
static q_vec q_from_bits(q_u128 r) { q_vec v; memcpy(&v, &r, sizeof(v)); return v; }
static int q_msb(q_u128 v)
{
    const uint64_t high = (uint64_t)(v >> 64);
    return high ? 127 - __builtin_clzll(high) : 63 - __builtin_clzll((uint64_t)v);
}

/* value = m * 2^e (plus a sticky remainder below m) -> nearest binary128 */
static q_u128 q_pack(int sign, int64_t e, q_u128 m, bool sticky)
{
    if (!m) return (q_u128)sign << 127;
    const int shift = q_msb(m) - 115; /* keep 3 bits below the 113-bit significand */
    if (shift > 0) {
        sticky |= (m & ((((q_u128)1) << shift) - 1)) != 0;
        m >>= shift;
    } else if (shift < 0) {
        m <<= -shift;
    }
    e += shift;
    int64_t biased = e + 115 + Q_BIAS;
    if (biased >= 0x7fff) return Q_INF(sign);
    if (biased <= 0) {
        const int64_t extra = 1 - biased;
        if (extra > 120) { sticky |= m != 0; m = 0; }
        else { sticky |= (m & ((((q_u128)1) << extra) - 1)) != 0; m >>= extra; }
        biased = 0;
    }
    if (sticky) m |= 1;
    const unsigned remainder = (unsigned)(m & 7);
    m >>= 3;
    if (remainder > 4 || (remainder == 4 && (m & 1))) ++m;
    if (m >> 113) { m >>= 1; ++biased; }
    if (biased == 0 && (m >> 112)) biased = 1;
    if (biased >= 0x7fff) return Q_INF(sign);
    return ((q_u128)sign << 127) | ((q_u128)biased << 112) | (m & Q_FRAC_MASK);
}

static int q_unpack(q_u128 x, int *sign, int64_t *e, q_u128 *m)
{
    *sign = (int)(x >> 127);
    const int exponent = (int)((x >> 112) & 0x7fff);
    const q_u128 fraction = x & Q_FRAC_MASK;
    if (exponent == 0x7fff) return fraction ? Q_NAN : Q_INFINITE;
    if (!exponent) {
        if (!fraction) return Q_ZERO;
        *m = fraction;
        *e = 1 - Q_BIAS - 112;
        return Q_FINITE;
    }
    *m = fraction | Q_IMPLICIT;
    *e = exponent - Q_BIAS - 112;
    return Q_FINITE;
}
/* Significand with its leading bit at 112 (subnormals normalised). */
static void q_normalise(int64_t *e, q_u128 *m)
{
    const int shift = 112 - q_msb(*m);
    if (shift > 0) { *m <<= shift; *e -= shift; }
}

static q_vec abi_addtf3(q_vec a, q_vec b)
{
    int sa, sb; int64_t ea = 0, eb = 0; q_u128 ma = 0, mb = 0;
    const int ca = q_unpack(q_bits(a), &sa, &ea, &ma), cb = q_unpack(q_bits(b), &sb, &eb, &mb);
    if (ca == Q_NAN || cb == Q_NAN) return q_from_bits(Q_QNAN);
    if (ca == Q_INFINITE || cb == Q_INFINITE) {
        if (ca == Q_INFINITE && cb == Q_INFINITE && sa != sb) return q_from_bits(Q_QNAN);
        return ca == Q_INFINITE ? a : b;
    }
    if (ca == Q_ZERO && cb == Q_ZERO) return q_from_bits((q_u128)(sa & sb) << 127);
    if (ca == Q_ZERO) return b;
    if (cb == Q_ZERO) return a;
    ma <<= 3; mb <<= 3; ea -= 3; eb -= 3;
    if (ea < eb || (ea == eb && ma < mb)) {
        int ts = sa; sa = sb; sb = ts;
        int64_t te = ea; ea = eb; eb = te;
        q_u128 tm = ma; ma = mb; mb = tm;
    }
    const int64_t distance = ea - eb;
    if (distance) {
        bool sticky;
        if (distance >= 120) { sticky = mb != 0; mb = 0; }
        else { sticky = (mb & ((((q_u128)1) << distance) - 1)) != 0; mb >>= distance; }
        if (sticky) mb |= 1;
    }
    if (sa == sb) return q_from_bits(q_pack(sa, ea, ma + mb, false));
    const q_u128 difference = ma - mb; /* ma >= mb after the swap */
    if (!difference) return q_from_bits(0);
    return q_from_bits(q_pack(sa, ea, difference, false));
}

static q_vec abi_multf3(q_vec a, q_vec b)
{
    int sa, sb; int64_t ea = 0, eb = 0; q_u128 ma = 0, mb = 0;
    const int ca = q_unpack(q_bits(a), &sa, &ea, &ma), cb = q_unpack(q_bits(b), &sb, &eb, &mb);
    const int sign = sa ^ sb;
    if (ca == Q_NAN || cb == Q_NAN) return q_from_bits(Q_QNAN);
    if (ca == Q_INFINITE || cb == Q_INFINITE) {
        if (ca == Q_ZERO || cb == Q_ZERO) return q_from_bits(Q_QNAN);
        return q_from_bits(Q_INF(sign));
    }
    if (ca == Q_ZERO || cb == Q_ZERO) return q_from_bits((q_u128)sign << 127);
    q_normalise(&ea, &ma);
    q_normalise(&eb, &mb);
    /* 113 x 113 bits -> 226-bit product in (high, low). */
    const uint64_t a0 = (uint64_t)ma, a1 = (uint64_t)(ma >> 64);
    const uint64_t b0 = (uint64_t)mb, b1 = (uint64_t)(mb >> 64);
    const q_u128 p00 = (q_u128)a0 * b0, p01 = (q_u128)a0 * b1, p10 = (q_u128)a1 * b0, p11 = (q_u128)a1 * b1;
    const q_u128 middle = (p00 >> 64) + (uint64_t)p01 + (uint64_t)p10;
    const q_u128 low = (uint64_t)p00 | ((q_u128)(uint64_t)middle << 64);
    const q_u128 high = p11 + (p01 >> 64) + (p10 >> 64) + (middle >> 64);
    /* Product in [2^224, 2^226): keep its top bits, the rest is sticky. */
    const q_u128 m = (high << 18) | (low >> 110);
    const bool sticky = (low & ((((q_u128)1) << 110) - 1)) != 0;
    return q_from_bits(q_pack(sign, ea + eb + 110, m, sticky));
}

static q_vec abi_divtf3(q_vec a, q_vec b)
{
    int sa, sb; int64_t ea = 0, eb = 0; q_u128 ma = 0, mb = 0;
    const int ca = q_unpack(q_bits(a), &sa, &ea, &ma), cb = q_unpack(q_bits(b), &sb, &eb, &mb);
    const int sign = sa ^ sb;
    if (ca == Q_NAN || cb == Q_NAN) return q_from_bits(Q_QNAN);
    if (ca == Q_INFINITE) return q_from_bits(cb == Q_INFINITE ? Q_QNAN : Q_INF(sign));
    if (cb == Q_INFINITE) return q_from_bits((q_u128)sign << 127);
    if (cb == Q_ZERO) return q_from_bits(ca == Q_ZERO ? Q_QNAN : Q_INF(sign));
    if (ca == Q_ZERO) return q_from_bits((q_u128)sign << 127);
    q_normalise(&ea, &ma);
    q_normalise(&eb, &mb);
    q_u128 remainder = ma, quotient = 0;
    for (int i = 0; i < 118; ++i) {
        quotient <<= 1;
        if (remainder >= mb) { remainder -= mb; quotient |= 1; }
        remainder <<= 1;
    }
    return q_from_bits(q_pack(sign, ea - eb - 117, quotient, remainder != 0));
}

/* -1 less, 0 equal, 1 greater or unordered (libgcc's __letf2/__eqtf2). */
static int q_compare(q_vec a, q_vec b)
{
    const q_u128 x = q_bits(a), y = q_bits(b);
    const q_u128 magnitude_mask = ~((q_u128)1 << 127);
    const q_u128 ax = x & magnitude_mask, ay = y & magnitude_mask;
    const q_u128 infinity = (q_u128)0x7fff << 112;
    if (ax > infinity || ay > infinity) return 1;
    if (!ax && !ay) return 0;
    const int sx = (int)(x >> 127), sy = (int)(y >> 127);
    if (sx != sy) return sx ? -1 : 1;
    if (ax == ay) return 0;
    return ((ax < ay) ^ sx) ? -1 : 1;
}
static int abi_letf2(q_vec a, q_vec b) { return q_compare(a, b); }
static int abi_eqtf2(q_vec a, q_vec b) { return q_compare(a, b); }

static q_vec abi_extendsftf2(float value)
{
    uint32_t bits;
    memcpy(&bits, &value, sizeof(bits));
    const int sign = (int)(bits >> 31), exponent = (int)((bits >> 23) & 0xff);
    const uint32_t fraction = bits & 0x7fffff;
    if (exponent == 0xff) return q_from_bits(fraction ? Q_QNAN : Q_INF(sign));
    if (!exponent) return q_from_bits(q_pack(sign, -126 - 23, fraction, false));
    return q_from_bits(q_pack(sign, exponent - 127 - 23, fraction | 0x800000u, false));
}
static q_vec q_from_double(double value)
{
    uint64_t bits;
    memcpy(&bits, &value, sizeof(bits));
    const int sign = (int)(bits >> 63), exponent = (int)((bits >> 52) & 0x7ff);
    const uint64_t fraction = bits & ((UINT64_C(1) << 52) - 1);
    if (exponent == 0x7ff) return q_from_bits(fraction ? Q_QNAN : Q_INF(sign));
    if (!exponent) return q_from_bits(q_pack(sign, -1022 - 52, fraction, false));
    return q_from_bits(q_pack(sign, exponent - 1023 - 52, fraction | (UINT64_C(1) << 52), false));
}
static q_vec abi_floatsitf(int value)
{
    const int sign = value < 0;
    const uint64_t magnitude = sign ? (uint64_t)0 - (uint64_t)(int64_t)value : (uint64_t)value;
    return q_from_bits(q_pack(sign, 0, magnitude, false));
}
static q_vec abi_floatunditf(uint64_t value) { return q_from_bits(q_pack(0, 0, value, false)); }
static uint64_t abi_fixunstfdi(q_vec a)
{
    int sign; int64_t e = 0; q_u128 m = 0;
    const int kind = q_unpack(q_bits(a), &sign, &e, &m);
    if (kind == Q_INFINITE || kind == Q_NAN) return sign && kind == Q_INFINITE ? 0 : UINT64_MAX;
    if (kind == Q_ZERO || sign) return 0;
    if (q_msb(m) + e >= 64) return UINT64_MAX;
    if (e >= 0) return (uint64_t)(m << e);
    return -e >= 128 ? 0 : (uint64_t)(m >> -e);
}
