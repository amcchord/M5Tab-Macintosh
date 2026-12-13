/*
 *  fpu/fp80.h - Native 80-bit extended-precision floating-point arithmetic
 *
 *  MC68881/68040 80-bit extended format:
 *    - 1-bit sign, 15-bit biased exponent (bias 0x3fff, max 0x7fff)
 *    - 64-bit significand with explicit integer bit at bit 63
 *
 *  Uses pure portable 32/64-bit integer arithmetic (no __float128 / libgcc
 *  *tf* soft-float, no __uint128_t, and immune to -ffast-math).
 */

#ifndef FPU_FP80_H
#define FPU_FP80_H

#include <cstdint>
#include <cstring>
#include <limits.h>

struct fp80 {
    uint64_t sig;       // 64-bit significand with explicit integer bit at bit 63
    uint16_t sign_exp;  // bit 15: sign, bits 14..0: biased exponent (bias 0x3fff)

    static constexpr uint16_t kExpMax  = 0x7fff;
    static constexpr int32_t  kExpBias = 0x3fff;

    constexpr fp80() : sig(0), sign_exp(0) {}
    constexpr fp80(uint64_t s, uint16_t se) : sig(s), sign_exp(se) {}

    // Implicit constructors from integral/float types used throughout fpu_ieee.cpp
    fp80(int v)      { *this = from_int32(static_cast<int32_t>(v)); }
#if __SIZEOF_LONG__ == 4
    fp80(long v)     { *this = from_int32(static_cast<int32_t>(v)); }
#endif
    fp80(int16_t v)  { *this = from_int32(static_cast<int32_t>(v)); }
    fp80(int8_t v)   { *this = from_int32(static_cast<int32_t>(v)); }
    fp80(double d)   { *this = from_double(d); }
    fp80(float f)    { *this = from_single(f); }

    static constexpr fp80 from_raw(uint16_t se, uint64_t s) {
        return fp80(s, se);
    }

    static constexpr fp80 zero(bool neg = false) {
        return fp80(0, neg ? static_cast<uint16_t>(0x8000) : static_cast<uint16_t>(0));
    }

    static constexpr fp80 one(bool neg = false) {
        return fp80(0x8000000000000000ULL,
                    static_cast<uint16_t>((neg ? 0x8000u : 0u) | static_cast<uint16_t>(kExpBias)));
    }

    static constexpr fp80 inf(bool neg = false) {
        return fp80(0, static_cast<uint16_t>((neg ? 0x8000u : 0u) | kExpMax));
    }

    static constexpr fp80 qnan() {
        return fp80(0xc000000000000000ULL, kExpMax);
    }

    constexpr uint16_t sign() const { return static_cast<uint16_t>(sign_exp >> 15); }
    constexpr uint16_t exp()  const { return static_cast<uint16_t>(sign_exp & 0x7fffu); }

    constexpr bool is_neg() const { return (sign_exp & 0x8000u) != 0; }
    constexpr bool is_zero() const { return (sign_exp & 0x7fffu) == 0 && sig == 0; }
    constexpr bool is_inf() const {
        return (sign_exp & 0x7fffu) == kExpMax && (sig & 0x7fffffffffffffffULL) == 0;
    }
    constexpr bool is_nan() const {
        return (sign_exp & 0x7fffu) == kExpMax && (sig & 0x7fffffffffffffffULL) != 0;
    }

    // Zero-repack 68881/68040 80-bit extended load (normalizes rare unnormalized/pseudo inputs)
    static inline fp80 from_extended(uint32_t wrd1, uint32_t wrd2, uint32_t wrd3) {
        const uint16_t sgn = static_cast<uint16_t>((wrd1 >> 16) & 0x8000u);
        uint16_t e = static_cast<uint16_t>((wrd1 >> 16) & 0x7fffu);
        uint64_t m = (static_cast<uint64_t>(wrd2) << 32) | static_cast<uint64_t>(wrd3);

        if (e == kExpMax) {
            if ((m & 0x7fffffffffffffffULL) == 0) {
                return fp80(0, static_cast<uint16_t>(sgn | kExpMax));
            }
            return fp80(m, static_cast<uint16_t>(sgn | kExpMax));
        }
        if (e == 0) {
            if (m == 0) {
                return fp80(0, sgn);
            }
            // 68881 pseudo-denormal: exp == 0 with integer bit set -> exp == 1
            if (m & 0x8000000000000000ULL) {
                return fp80(m, static_cast<uint16_t>(sgn | 1u));
            }
            return fp80(m, sgn);
        }
        // Normal fast path (99.999% of inputs)
        if (m & 0x8000000000000000ULL) {
            return fp80(m, static_cast<uint16_t>(sgn | e));
        }
        // Rare 68040 unnormalized or pseudo-zero input
        if (m == 0) {
            return fp80(0, sgn);
        }
        int lz = __builtin_clzll(m);
        if (static_cast<int>(e) > lz) {
            m <<= lz;
            e = static_cast<uint16_t>(e - lz);
            return fp80(m, static_cast<uint16_t>(sgn | e));
        }
        // Underflows into subnormal
        int shift = static_cast<int>(e) - 1;
        if (shift > 0) {
            m <<= shift;
        }
        return fp80(m, sgn);
    }

    // Zero-repack 68881/68040 80-bit extended store (3 register moves)
    inline void to_extended(uint32_t *wrd1, uint32_t *wrd2, uint32_t *wrd3) const {
        *wrd1 = static_cast<uint32_t>(sign_exp) << 16;
        *wrd2 = static_cast<uint32_t>(sig >> 32);
        *wrd3 = static_cast<uint32_t>(sig);
    }

    static inline fp80 from_int32(int32_t v) {
        if (v == 0) return zero(false);
        const uint16_t sgn = (v < 0) ? static_cast<uint16_t>(0x8000u) : static_cast<uint16_t>(0);
        const uint32_t mag = (v < 0) ? (0u - static_cast<uint32_t>(v)) : static_cast<uint32_t>(v);
        const int lz = __builtin_clz(mag);
        const uint64_t s = static_cast<uint64_t>(mag) << (32 + lz);
        const uint16_t e = static_cast<uint16_t>(kExpBias + (31 - lz));
        return fp80(s, static_cast<uint16_t>(sgn | e));
    }

    inline int32_t to_int32() const {
        if (is_nan()) return INT32_MIN;
        if (is_inf()) return is_neg() ? INT32_MIN : INT32_MAX;
        if (is_zero()) return 0;
        const int32_t uexp = static_cast<int32_t>(exp()) - kExpBias;
        if (uexp < 0) return 0;
        if (uexp >= 31) {
            if (is_neg() && uexp == 31 && (sig >> 32) == 0x80000000ULL) {
                return INT32_MIN;
            }
            return is_neg() ? INT32_MIN : INT32_MAX;
        }
        const uint32_t mag = static_cast<uint32_t>(sig >> (63 - uexp));
        return is_neg() ? -static_cast<int32_t>(mag) : static_cast<int32_t>(mag);
    }

    inline uint32_t to_uint32() const {
        if (is_nan() || is_inf() || is_zero() || is_neg()) return 0;
        const int32_t uexp = static_cast<int32_t>(exp()) - kExpBias;
        if (uexp < 0 || uexp >= 64) return 0;
        return static_cast<uint32_t>(sig >> (63 - uexp));
    }

    explicit inline operator int() const { return static_cast<int>(to_int32()); }
    explicit inline operator unsigned int() const { return static_cast<unsigned int>(to_uint32()); }
#if __SIZEOF_LONG__ == 4
    explicit inline operator long() const { return static_cast<long>(to_int32()); }
    explicit inline operator unsigned long() const { return static_cast<unsigned long>(to_uint32()); }
#endif

    static inline fp80 from_double_bits(uint64_t bits) {
        const uint16_t sgn = static_cast<uint16_t>((bits >> 48) & 0x8000u);
        const uint32_t dexp = static_cast<uint32_t>((bits >> 52) & 0x7ffu);
        const uint64_t dfrac = bits & 0x000fffffffffffffULL;
        if (dexp == 0) {
            if (dfrac == 0) return fp80(0, sgn);
            const int lz = __builtin_clzll(dfrac); // 12..63
            const uint64_t s = dfrac << lz;
            const uint16_t e = static_cast<uint16_t>((kExpBias - 0x3fe) - (lz - 11));
            return fp80(s, static_cast<uint16_t>(sgn | e));
        }
        if (dexp == 0x7ffu) {
            if (dfrac == 0) return fp80(0, static_cast<uint16_t>(sgn | kExpMax));
            return fp80(0xc000000000000000ULL | (dfrac << 11),
                        static_cast<uint16_t>(sgn | kExpMax));
        }
        return fp80(0x8000000000000000ULL | (dfrac << 11),
                    static_cast<uint16_t>(sgn | (dexp + (kExpBias - 0x3ff))));
    }

    static inline fp80 from_double(double d) {
        uint64_t bits = 0;
        std::memcpy(&bits, &d, sizeof(bits));
        return from_double_bits(bits);
    }

    inline uint64_t to_double_bits() const {
        const uint64_t sgn = static_cast<uint64_t>(sign()) << 63;
        if (is_zero()) return sgn;
        if (is_inf()) return sgn | (0x7ffULL << 52);
        if (is_nan()) {
            return sgn | (0x7ffULL << 52) | (1ULL << 51) | ((sig & 0x7fffffffffffffffULL) >> 11);
        }
        int32_t ex = 0;
        uint64_t m = 0;
        unpack_norm(*this, ex, m);
        int32_t dexp = ex - kExpBias + 0x3ff;
        if (dexp >= 0x7ff) return sgn | (0x7ffULL << 52);
        if (dexp >= 1) {
            uint64_t mant = m >> 11;
            const uint64_t rem = m & 0x7ffULL;
            if (rem > 0x400ULL || (rem == 0x400ULL && (mant & 1ULL))) {
                mant++;
                if (mant == (1ULL << 53)) {
                    mant >>= 1;
                    dexp++;
                    if (dexp >= 0x7ff) return sgn | (0x7ffULL << 52);
                }
            }
            return sgn | (static_cast<uint64_t>(dexp) << 52) | (mant & 0x000fffffffffffffULL);
        }
        // Double subnormal or underflow
        const int32_t shift = 11 + (1 - dexp);
        if (shift > 64) return sgn;
        if (shift == 64) {
            return sgn | ((m > 0x8000000000000000ULL) ? 1ULL : 0ULL);
        }
        uint64_t mant = m >> shift;
        const uint64_t half = 1ULL << (shift - 1);
        const uint64_t rem = m & ((1ULL << shift) - 1ULL);
        if (rem > half || (rem == half && (mant & 1ULL))) {
            mant++;
        }
        return sgn | mant;
    }

    explicit inline operator double() const {
        const uint64_t bits = to_double_bits();
        double d = 0.0;
        std::memcpy(&d, &bits, sizeof(d));
        return d;
    }

    static inline fp80 from_single_bits(uint32_t bits) {
        const uint16_t sgn = static_cast<uint16_t>((bits >> 16) & 0x8000u);
        const uint32_t fexp = (bits >> 23) & 0xffu;
        const uint32_t ffrac = bits & 0x007fffffu;
        if (fexp == 0) {
            if (ffrac == 0) return fp80(0, sgn);
            const int lz = __builtin_clz(ffrac); // 9..31
            const uint64_t s = static_cast<uint64_t>(ffrac) << (32 + lz);
            const uint16_t e = static_cast<uint16_t>((kExpBias - 0x7e) - (lz - 8));
            return fp80(s, static_cast<uint16_t>(sgn | e));
        }
        if (fexp == 0xffu) {
            if (ffrac == 0) return fp80(0, static_cast<uint16_t>(sgn | kExpMax));
            return fp80(0xc000000000000000ULL | (static_cast<uint64_t>(ffrac) << 40),
                        static_cast<uint16_t>(sgn | kExpMax));
        }
        return fp80(0x8000000000000000ULL | (static_cast<uint64_t>(ffrac) << 40),
                    static_cast<uint16_t>(sgn | (fexp + (kExpBias - 0x7f))));
    }

    static inline fp80 from_single(float f) {
        uint32_t bits = 0;
        std::memcpy(&bits, &f, sizeof(bits));
        return from_single_bits(bits);
    }

    inline uint32_t to_single_bits() const {
        const uint32_t sgn = static_cast<uint32_t>(sign()) << 31;
        if (is_zero()) return sgn;
        if (is_inf()) return sgn | (0xffu << 23);
        if (is_nan()) {
            return sgn | (0xffu << 23) | (1u << 22)
                 | static_cast<uint32_t>((sig & 0x7fffffffffffffffULL) >> 40);
        }
        int32_t ex = 0;
        uint64_t m = 0;
        unpack_norm(*this, ex, m);
        int32_t fexp = ex - kExpBias + 0x7f;
        if (fexp >= 0xff) return sgn | (0xffu << 23);
        if (fexp >= 1) {
            uint32_t mant = static_cast<uint32_t>(m >> 40);
            const uint64_t rem = m & ((1ULL << 40) - 1ULL);
            const uint64_t half = 1ULL << 39;
            if (rem > half || (rem == half && (mant & 1u))) {
                mant++;
                if (mant == (1u << 24)) {
                    mant >>= 1;
                    fexp++;
                    if (fexp >= 0xff) return sgn | (0xffu << 23);
                }
            }
            return sgn | (static_cast<uint32_t>(fexp) << 23) | (mant & 0x007fffffu);
        }
        const int32_t shift = 40 + (1 - fexp);
        if (shift > 64) return sgn;
        if (shift == 64) {
            return sgn | ((m > 0x8000000000000000ULL) ? 1u : 0u);
        }
        uint32_t mant = static_cast<uint32_t>(m >> shift);
        const uint64_t half = 1ULL << (shift - 1);
        const uint64_t rem = m & ((1ULL << shift) - 1ULL);
        if (rem > half || (rem == half && (mant & 1u))) {
            mant++;
        }
        return sgn | mant;
    }

    explicit inline operator float() const {
        const uint32_t bits = to_single_bits();
        float f = 0.0f;
        std::memcpy(&f, &bits, sizeof(f));
        return f;
    }

    inline fp80 operator-() const {
        return fp80(sig, static_cast<uint16_t>(sign_exp ^ 0x8000u));
    }

    static inline fp80 abs(fp80 x) {
        return fp80(x.sig, static_cast<uint16_t>(x.sign_exp & 0x7fffu));
    }

    static inline fp80 trunc(fp80 x) {
        const uint16_t e = x.exp();
        if (e == kExpMax) return x;
        const int32_t uexp = static_cast<int32_t>(e) - kExpBias;
        if (uexp >= 63) return x;
        if (uexp < 0) return fp80(0, static_cast<uint16_t>(x.sign_exp & 0x8000u));
        const int clear_bits = 63 - uexp; // 1..63
        const uint64_t mask = ~((1ULL << clear_bits) - 1ULL);
        return fp80(x.sig & mask, x.sign_exp);
    }

    static inline fp80 floor(fp80 x) {
        if (x.is_nan() || x.is_inf()) return x;
        fp80 t = trunc(x);
        if ((t.sig != x.sig || t.sign_exp != x.sign_exp) && x.is_neg()) {
            return sub_impl(t, one(false));
        }
        return t;
    }

    static inline fp80 ceil(fp80 x) {
        if (x.is_nan() || x.is_inf()) return x;
        fp80 t = trunc(x);
        if ((t.sig != x.sig || t.sign_exp != x.sign_exp) && !x.is_neg()) {
            return add_impl(t, one(false), 0);
        }
        return t;
    }

    // IEEE-754 round-to-nearest, ties to even (full 64-bit significand range)
    static inline fp80 round_to_nearest(fp80 x) {
        if (x.is_nan() || x.is_inf() || x.is_zero()) return x;
        const int32_t uexp = static_cast<int32_t>(x.exp()) - kExpBias;
        if (uexp >= 63) return x;
        if (uexp < -1) return fp80(0, static_cast<uint16_t>(x.sign_exp & 0x8000u));
        if (uexp == -1) {
            if (x.sig == 0x8000000000000000ULL) {
                return fp80(0, static_cast<uint16_t>(x.sign_exp & 0x8000u));
            }
            return fp80(0x8000000000000000ULL,
                        static_cast<uint16_t>((x.sign_exp & 0x8000u) | static_cast<uint16_t>(kExpBias)));
        }
        const int frac_bits = 63 - uexp; // 1..63
        const uint64_t half = 1ULL << (frac_bits - 1);
        const uint64_t frac_mask = (1ULL << frac_bits) - 1ULL;
        const uint64_t frac = x.sig & frac_mask;
        const uint64_t int_sig = x.sig & ~frac_mask;
        const uint64_t unit = 1ULL << frac_bits;
        if (frac > half || (frac == half && (int_sig & unit) != 0)) {
            const uint64_t next_sig = int_sig + unit;
            if (next_sig == 0) {
                return fp80(0x8000000000000000ULL, static_cast<uint16_t>(x.sign_exp + 1u));
            }
            return fp80(next_sig, x.sign_exp);
        }
        return fp80(int_sig, x.sign_exp);
    }

    static inline fp80 ldexp(fp80 x, int n) {
        if (n == 0 || x.is_nan() || x.is_inf() || x.is_zero()) return x;
        int32_t ex = 0;
        uint64_t m = 0;
        unpack_norm(x, ex, m);
        int64_t new_exp = static_cast<int64_t>(ex) + static_cast<int64_t>(n);
        if (new_exp >= kExpMax) return inf(x.is_neg());
        if (new_exp < -70) return zero(x.is_neg());
        return round_pack(x.sign(), static_cast<int32_t>(new_exp), m, 0);
    }

    static inline fp80 getexp(fp80 x) {
        if (x.is_zero()) return x;
        int32_t ex = 0;
        uint64_t m = 0;
        unpack_norm(x, ex, m);
        return from_int32(ex - kExpBias);
    }

    inline void remove_exponent() {
        if (is_zero() || is_inf() || is_nan()) return;
        int32_t ex = 0;
        uint64_t m = 0;
        unpack_norm(*this, ex, m);
        sig = m;
        sign_exp = static_cast<uint16_t>((sign_exp & 0x8000u) | static_cast<uint16_t>(kExpBias));
    }

    static inline fp80 sqrt(fp80 x) {
        if (x.is_nan() || x.is_zero()) return x;
        if (x.is_neg()) return qnan();
        if (x.is_inf()) return x;
        int32_t ex = 0;
        uint64_t m = 0;
        unpack_norm(x, ex, m);
        int32_t uexp = ex - kExpBias;
        const bool odd = (uexp & 1) != 0;
        if (odd) uexp--;
        const int32_t out_exp = (uexp / 2) + kExpBias;

        // Radicand in [2^126, 2^128 - 1]:
        //   even: m * 2^63 -> hi = m >> 1, lo = m << 63
        //   odd:  m * 2^64 -> hi = m,      lo = 0
        const uint64_t rad_hi = odd ? m : (m >> 1);
        const uint64_t rad_lo = odd ? 0ULL : (m << 63);

        uint64_t r = 0x8000000000000000ULL;
        uint64_t rem_hi = rad_hi - 0x4000000000000000ULL;
        uint64_t rem_lo = rad_lo;

        for (int bit = 62; bit >= 0; --bit) {
            const int s = bit + 1; // 63..1
            uint64_t trial_hi = r >> (64 - s);
            uint64_t trial_lo = r << s;
            const int sq_bit = 2 * bit;
            if (sq_bit >= 64) {
                trial_hi |= (1ULL << (sq_bit - 64));
            } else {
                trial_lo |= (1ULL << sq_bit);
            }
            if (rem_hi > trial_hi || (rem_hi == trial_hi && rem_lo >= trial_lo)) {
                const uint64_t borrow = (rem_lo < trial_lo) ? 1ULL : 0ULL;
                rem_lo -= trial_lo;
                rem_hi -= trial_hi + borrow;
                r |= (1ULL << bit);
            }
        }
        const bool round_up = (rem_hi > 0) || (rem_lo > r);
        const uint64_t round_bits = round_up ? 0x8000000000000001ULL
                                             : ((rem_hi != 0 || rem_lo != 0) ? 1ULL : 0ULL);
        return round_pack(0, out_exp, r, round_bits);
    }

    static inline fp80 add_impl(fp80 a, fp80 b, uint16_t b_negate) {
        if (a.is_nan()) return a;
        if (b.is_nan()) return b;
        uint16_t sa = a.sign();
        uint16_t sb = static_cast<uint16_t>(b.sign() ^ b_negate);

        if (a.is_inf() && b.is_inf()) {
            return (sa == sb) ? a : qnan();
        }
        if (a.is_inf()) return a;
        if (b.is_inf()) return inf(sb != 0);

        if (a.is_zero() && b.is_zero()) {
            return zero((sa & sb) != 0);
        }
        if (a.is_zero()) return fp80(b.sig, static_cast<uint16_t>((sb << 15) | b.exp()));
        if (b.is_zero()) return a;

        int32_t ea = 0, eb = 0;
        uint64_t siga = 0, sigb = 0;
        unpack_norm(a, ea, siga);
        unpack_norm(b, eb, sigb);

        if (ea < eb || (ea == eb && siga < sigb)) {
            int32_t te = ea; ea = eb; eb = te;
            uint64_t ts = siga; siga = sigb; sigb = ts;
            uint16_t tsg = sa; sa = sb; sb = tsg;
        }

        const uint32_t diff = static_cast<uint32_t>(ea - eb);

        if (sa == sb) {
            uint64_t sb_hi = 0;
            uint64_t round_bits = 0;
            if (diff == 0) {
                sb_hi = sigb;
            } else if (diff < 64) {
                sb_hi = sigb >> diff;
                round_bits = sigb << (64 - diff);
            } else if (diff == 64) {
                round_bits = sigb;
            } else {
                round_bits = 1ULL;
            }
            uint64_t sum = siga + sb_hi;
            if (sum < siga) {
                const uint64_t sticky = (round_bits != 0) ? 1ULL : 0ULL;
                round_bits = (sum << 63) | (round_bits >> 1) | sticky;
                sum = 0x8000000000000000ULL | (sum >> 1);
                ea++;
            }
            return round_pack(sa, ea, sum, round_bits);
        }

        // Opposite signs: |a| >= |b|
        if (diff == 0) {
            uint64_t res = siga - sigb;
            if (res == 0) return zero(false);
            const int lz = __builtin_clzll(res);
            res <<= lz;
            ea -= lz;
            return round_pack(sa, ea, res, 0);
        }
        if (diff <= 64) {
            const uint64_t sb_hi = (diff < 64) ? (sigb >> diff) : 0ULL;
            const uint64_t sb_lo = (diff < 64) ? (sigb << (64 - diff)) : sigb;
            uint64_t lo = 0ULL - sb_lo;
            const uint64_t borrow = (sb_lo != 0) ? 1ULL : 0ULL;
            uint64_t hi = siga - sb_hi - borrow;
            if (hi == 0) {
                const int lz = __builtin_clzll(lo);
                hi = lo << lz;
                lo = 0;
                ea -= (64 + lz);
            } else {
                const int lz = __builtin_clzll(hi);
                if (lz > 0) {
                    hi = (hi << lz) | (lo >> (64 - lz));
                    lo <<= lz;
                    ea -= lz;
                }
            }
            return round_pack(sa, ea, hi, lo);
        }
        if (diff == 65) {
            const uint64_t sb_lo = (sigb >> 1) | (sigb & 1ULL);
            uint64_t lo = 0ULL - sb_lo;
            uint64_t hi = siga - 1ULL;
            if ((hi & 0x8000000000000000ULL) == 0) {
                hi = (hi << 1) | (lo >> 63);
                lo <<= 1;
                ea--;
            }
            return round_pack(sa, ea, hi, lo);
        }
        return round_pack(sa, ea, siga, 0);
    }

    static inline fp80 sub_impl(fp80 a, fp80 b) {
        return add_impl(a, b, 1);
    }

    static inline fp80 mul_impl(fp80 a, fp80 b) {
        const uint16_t sgn = static_cast<uint16_t>(a.sign() ^ b.sign());
        if (a.is_nan()) return a;
        if (b.is_nan()) return b;
        if ((a.is_inf() && b.is_zero()) || (a.is_zero() && b.is_inf())) return qnan();
        if (a.is_inf() || b.is_inf()) return inf(sgn != 0);
        if (a.is_zero() || b.is_zero()) return zero(sgn != 0);

        int32_t ea = 0, eb = 0;
        uint64_t siga = 0, sigb = 0;
        unpack_norm(a, ea, siga);
        unpack_norm(b, eb, sigb);

        uint64_t hi = 0, lo = 0;
        mul64x64(siga, sigb, hi, lo);
        int32_t ex = ea + eb - kExpBias;
        if (hi & 0x8000000000000000ULL) {
            ex++;
        } else {
            hi = (hi << 1) | (lo >> 63);
            lo <<= 1;
        }
        return round_pack(sgn, ex, hi, lo);
    }

    static inline fp80 div_impl(fp80 a, fp80 b) {
        const uint16_t sgn = static_cast<uint16_t>(a.sign() ^ b.sign());
        if (a.is_nan()) return a;
        if (b.is_nan()) return b;
        if ((a.is_inf() && b.is_inf()) || (a.is_zero() && b.is_zero())) return qnan();
        if (a.is_inf() || b.is_zero()) return inf(sgn != 0);
        if (a.is_zero() || b.is_inf()) return zero(sgn != 0);

        int32_t ea = 0, eb = 0;
        uint64_t siga = 0, sigb = 0;
        unpack_norm(a, ea, siga);
        unpack_norm(b, eb, sigb);

        int32_t ex = ea - eb + kExpBias;
        uint64_t n_hi = 0, n_lo = 0;
        if (siga >= sigb) {
            n_hi = siga >> 1;
            n_lo = siga << 63;
        } else {
            ex--;
            n_hi = siga;
            n_lo = 0;
        }

        uint64_t rem = 0;
        const uint32_t q_hi = udiv96by64(n_hi, static_cast<uint32_t>(n_lo >> 32), sigb, rem);
        const uint32_t q_lo = udiv96by64(rem, static_cast<uint32_t>(n_lo), sigb, rem);
        const uint64_t q = (static_cast<uint64_t>(q_hi) << 32) | static_cast<uint64_t>(q_lo);

        uint64_t round_bits = 0;
        if (rem != 0) {
            const uint64_t diff = sigb - rem;
            if (rem > diff) {
                round_bits = 0x8000000000000001ULL;
            } else if (rem == diff) {
                round_bits = 0x8000000000000000ULL;
            } else {
                round_bits = 1ULL;
            }
        }
        return round_pack(sgn, ex, q, round_bits);
    }

    // Compound assignment operators
    inline fp80 &operator+=(fp80 rhs) { *this = add_impl(*this, rhs, 0); return *this; }
    inline fp80 &operator-=(fp80 rhs) { *this = sub_impl(*this, rhs);    return *this; }
    inline fp80 &operator*=(fp80 rhs) { *this = mul_impl(*this, rhs);    return *this; }
    inline fp80 &operator/=(fp80 rhs) { *this = div_impl(*this, rhs);    return *this; }

    static inline int cmp_ordered(fp80 a, fp80 b) {
        if (a.is_zero() && b.is_zero()) return 0;
        const uint16_t sa = a.sign();
        const uint16_t sb = b.sign();
        if (sa != sb) return sa ? -1 : 1;
        const uint16_t ea = a.exp();
        const uint16_t eb = b.exp();
        int mag_cmp = 0;
        if (ea != eb) {
            mag_cmp = (ea < eb) ? -1 : 1;
        } else if (a.sig != b.sig) {
            mag_cmp = (a.sig < b.sig) ? -1 : 1;
        }
        return sa ? -mag_cmp : mag_cmp;
    }

private:
    static inline void unpack_norm(fp80 x, int32_t &ex, uint64_t &m) {
        ex = static_cast<int32_t>(x.exp());
        m = x.sig;
        if (ex == 0) {
            const int lz = __builtin_clzll(m);
            m <<= lz;
            ex = 1 - lz;
        } else if ((m & 0x8000000000000000ULL) == 0) {
            const int lz = __builtin_clzll(m);
            m <<= lz;
            ex -= lz;
        }
    }

    static inline fp80 round_pack(uint16_t sgn, int32_t ex, uint64_t m, uint64_t round_bits) {
        if (m == 0 && round_bits == 0) {
            return zero(sgn != 0);
        }
        if (ex <= 0) {
            const int32_t shift = 1 - ex;
            if (shift > 64) {
                return zero(sgn != 0);
            }
            if (shift == 64) {
                round_bits = m | (round_bits != 0 ? 1ULL : 0ULL);
                m = 0;
            } else {
                const uint64_t sticky = (round_bits != 0) ? 1ULL : 0ULL;
                round_bits = (m << (64 - shift)) | sticky;
                m >>= shift;
            }
            ex = 0;
            if (round_bits > 0x8000000000000000ULL ||
                (round_bits == 0x8000000000000000ULL && (m & 1ULL))) {
                m++;
                if (m == 0x8000000000000000ULL) {
                    ex = 1;
                }
            }
            return fp80(m, static_cast<uint16_t>((sgn << 15) | static_cast<uint16_t>(ex)));
        }
        if (round_bits > 0x8000000000000000ULL ||
            (round_bits == 0x8000000000000000ULL && (m & 1ULL))) {
            m++;
            if (m == 0) {
                m = 0x8000000000000000ULL;
                ex++;
            }
        }
        if (ex >= kExpMax) {
            return inf(sgn != 0);
        }
        return fp80(m, static_cast<uint16_t>((sgn << 15) | static_cast<uint16_t>(ex)));
    }

    static inline void mul64x64(uint64_t a, uint64_t b, uint64_t &hi, uint64_t &lo) {
        const uint64_t a0 = static_cast<uint32_t>(a);
        const uint64_t a1 = a >> 32;
        const uint64_t b0 = static_cast<uint32_t>(b);
        const uint64_t b1 = b >> 32;

        const uint64_t p00 = a0 * b0;
        const uint64_t p01 = a0 * b1;
        const uint64_t p10 = a1 * b0;
        const uint64_t p11 = a1 * b1;

        const uint64_t mid = (p00 >> 32) + static_cast<uint32_t>(p01) + static_cast<uint32_t>(p10);
        lo = (p00 & 0xffffffffULL) | (mid << 32);
        hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
    }

    // Divide 96-bit (hi << 32 | lo32) by normalized 64-bit d (d >= 2^63), with hi < d.
    static inline uint32_t udiv96by64(uint64_t hi, uint32_t lo32, uint64_t d, uint64_t &rem_out) {
        const uint32_t d1 = static_cast<uint32_t>(d >> 32);
        const uint32_t d0 = static_cast<uint32_t>(d);
        uint64_t qhat = ((hi >> 32) == d1) ? 0xffffffffULL : (hi / d1);
        uint64_t rhat = hi - qhat * d1;
        while (rhat < (1ULL << 32) && qhat * d0 > ((rhat << 32) | lo32)) {
            qhat--;
            rhat += d1;
        }
        rem_out = ((hi << 32) | lo32) - qhat * d;
        return static_cast<uint32_t>(qhat);
    }
};

inline fp80 operator+(fp80 a, fp80 b) { return fp80::add_impl(a, b, 0); }
inline fp80 operator-(fp80 a, fp80 b) { return fp80::sub_impl(a, b); }
inline fp80 operator*(fp80 a, fp80 b) { return fp80::mul_impl(a, b); }
inline fp80 operator/(fp80 a, fp80 b) { return fp80::div_impl(a, b); }

inline bool operator==(fp80 a, fp80 b) {
    return !a.is_nan() && !b.is_nan() && fp80::cmp_ordered(a, b) == 0;
}
inline bool operator!=(fp80 a, fp80 b) {
    return !(a == b);
}
inline bool operator<(fp80 a, fp80 b) {
    return !a.is_nan() && !b.is_nan() && fp80::cmp_ordered(a, b) < 0;
}
inline bool operator<=(fp80 a, fp80 b) {
    return !a.is_nan() && !b.is_nan() && fp80::cmp_ordered(a, b) <= 0;
}
inline bool operator>(fp80 a, fp80 b) {
    return !a.is_nan() && !b.is_nan() && fp80::cmp_ordered(a, b) > 0;
}
inline bool operator>=(fp80 a, fp80 b) {
    return !a.is_nan() && !b.is_nan() && fp80::cmp_ordered(a, b) >= 0;
}

#endif /* FPU_FP80_H */
