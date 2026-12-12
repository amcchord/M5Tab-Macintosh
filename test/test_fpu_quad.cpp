// Host unit tests for 68040 80-bit extended <-> IEEE-754 binary128 conversions,
// binary128 truncation/scaling bit math, and Apple Q650.ROM _FP68K extended80 ->
// comp64 (x + 2^63, clear bit 63) used by Mac OS 8.1 Platinum scrollbars (CDEF 24).
#include <assert.h>
#include <cstdint>
#include <cstdio>

namespace {

constexpr uint32_t kExtExpMax = 0x7fff;
constexpr int kQuadExpBias = 0x3fff;

struct QuadBits {
    uint64_t lo;
    uint64_t hi;
};

// Mirror of make_extended() (USE_QUAD_DOUBLE path in fpu_ieee.cpp)
QuadBits make_extended_bits(uint32_t wrd1, uint32_t wrd2, uint32_t wrd3) {
    uint64_t sgn = static_cast<uint64_t>((wrd1 >> 31) & 1u);
    uint32_t exp = (wrd1 >> 16) & 0x7fffu;
    uint64_t man = (static_cast<uint64_t>(wrd2) << 32) | static_cast<uint64_t>(wrd3);

    if (exp == 0 && man == 0) {
        return {0, sgn << 63};
    }
    if (exp == kExtExpMax) {
        uint64_t frac63 = man & 0x7fffffffffffffffULL;
        if (frac63 == 0) {
            return {0, (sgn << 63) | (static_cast<uint64_t>(kExtExpMax) << 48)};
        }
        return {frac63 << 49,
                (sgn << 63) | (static_cast<uint64_t>(kExtExpMax) << 48) | (frac63 >> 15)};
    }
    if (exp == 0) {
        if (man & 0x8000000000000000ULL) {
            uint64_t frac63 = man & 0x7fffffffffffffffULL;
            return {frac63 << 49, (sgn << 63) | (1ULL << 48) | (frac63 >> 15)};
        }
        return {man << 49, (sgn << 63) | (man >> 15)};
    }
    if ((man & 0x8000000000000000ULL) == 0) {
        if (man == 0) {
            return {0, sgn << 63};
        }
        while (exp > 1 && (man & 0x8000000000000000ULL) == 0) {
            man <<= 1;
            exp--;
        }
        if ((man & 0x8000000000000000ULL) == 0) {
            return {man << 49, (sgn << 63) | (man >> 15)};
        }
    }
    uint64_t frac63 = man & 0x7fffffffffffffffULL;
    return {frac63 << 49,
            (sgn << 63) | (static_cast<uint64_t>(exp) << 48) | (frac63 >> 15)};
}

// Mirror of extract_extended() (USE_QUAD_DOUBLE path in fpu_ieee.cpp)
void extract_extended_bits(QuadBits b, uint32_t *wrd1, uint32_t *wrd2, uint32_t *wrd3) {
    uint32_t sgn = static_cast<uint32_t>(b.hi >> 63);
    uint32_t exp = static_cast<uint32_t>((b.hi >> 48) & 0x7fffu);
    uint64_t frac_hi = b.hi & 0x0000ffffffffffffULL;
    uint64_t frac_lo = b.lo;

    if (exp == 0 && frac_hi == 0 && frac_lo == 0) {
        *wrd1 = sgn << 31;
        *wrd2 = 0;
        *wrd3 = 0;
        return;
    }
    if (exp == kExtExpMax) {
        *wrd1 = (sgn << 31) | (kExtExpMax << 16);
        if (frac_hi == 0 && frac_lo == 0) {
            *wrd2 = 0;
            *wrd3 = 0;
        } else {
            uint64_t frac63 = (frac_hi << 15) | (frac_lo >> 49);
            if (frac63 == 0) frac63 = 0x4000000000000000ULL;
            *wrd2 = 0x80000000u | static_cast<uint32_t>(frac63 >> 32);
            *wrd3 = static_cast<uint32_t>(frac63 & 0xffffffffu);
        }
        return;
    }

    const uint64_t rem = frac_lo & ((1ULL << 49) - 1);
    const uint64_t half = 1ULL << 48;

    if (exp == 0) {
        uint64_t frac63 = (frac_hi << 15) | (frac_lo >> 49);
        if (rem > half || (rem == half && (frac63 & 1))) {
            frac63++;
            if (frac63 == 0x8000000000000000ULL) exp = 1;
        }
        *wrd1 = (sgn << 31) | (exp << 16);
        *wrd2 = static_cast<uint32_t>(frac63 >> 32);
        *wrd3 = static_cast<uint32_t>(frac63 & 0xffffffffu);
        return;
    }

    uint64_t man = 0x8000000000000000ULL | (frac_hi << 15) | (frac_lo >> 49);
    if (rem > half || (rem == half && (man & 1))) {
        man++;
        if (man == 0) {
            exp++;
            if (exp >= kExtExpMax) {
                exp = kExtExpMax;
                man = 0;
            } else {
                man = 0x8000000000000000ULL;
            }
        }
    }
    *wrd1 = (sgn << 31) | (exp << 16);
    *wrd2 = static_cast<uint32_t>(man >> 32);
    *wrd3 = static_cast<uint32_t>(man & 0xffffffffu);
}

// Mirror of fp_trunc() (USE_QUAD_DOUBLE path in mathlib.h)
QuadBits fp_trunc_bits(QuadBits b) {
    uint32_t exp = static_cast<uint32_t>((b.hi >> 48) & 0x7fffu);
    if (exp == kExtExpMax) return b;
    int unbiased = static_cast<int>(exp) - kQuadExpBias;
    if (unbiased >= 112) return b;
    if (unbiased < 0) return {0, b.hi & 0x8000000000000000ULL};
    int clear_bits = 112 - unbiased;
    if (clear_bits >= 64) {
        b.lo = 0;
        int hi_clear = clear_bits - 64;
        if (hi_clear > 0) b.hi &= ~((1ULL << hi_clear) - 1);
    } else {
        b.lo &= ~((1ULL << clear_bits) - 1);
    }
    return b;
}

// Mirror of fp_ldexp() (USE_QUAD_DOUBLE path in mathlib.h)
QuadBits fp_ldexp_bits(QuadBits b, int n) {
    if (n == 0) return b;
    uint64_t sgn = b.hi & 0x8000000000000000ULL;
    int exp = static_cast<int>((b.hi >> 48) & 0x7fffu);
    uint64_t frac_hi = b.hi & 0x0000ffffffffffffULL;
    uint64_t frac_lo = b.lo;

    if (exp == static_cast<int>(kExtExpMax) || (exp == 0 && frac_hi == 0 && frac_lo == 0)) {
        return b;
    }
    if (exp == 0) {
        exp = 1;
        while ((frac_hi & 0x0001000000000000ULL) == 0) {
            frac_hi = (frac_hi << 1) | (frac_lo >> 63);
            frac_lo <<= 1;
            exp--;
        }
        frac_hi &= 0x0000ffffffffffffULL;
    }
    int new_exp = exp + n;
    if (new_exp >= static_cast<int>(kExtExpMax)) {
        return {0, sgn | (static_cast<uint64_t>(kExtExpMax) << 48)};
    }
    if (new_exp >= 1) {
        return {frac_lo, sgn | (static_cast<uint64_t>(new_exp) << 48) | frac_hi};
    }
    int shift = 1 - new_exp;
    if (shift >= 113) return {0, sgn};
    frac_hi |= 0x0001000000000000ULL;
    if (shift >= 64) {
        frac_lo = frac_hi >> (shift - 64);
        frac_hi = 0;
    } else {
        frac_lo = (frac_lo >> shift) | (frac_hi << (64 - shift));
        frac_hi >>= shift;
    }
    return {frac_lo, sgn | frac_hi};
}

QuadBits uint64_to_quad_bits(uint64_t val) {
    if (val == 0) return {0, 0};
    int bl = 63;
    while ((val & (1ULL << bl)) == 0) bl--;
    uint64_t exp = static_cast<uint64_t>(kQuadExpBias + bl);
    uint64_t frac = val & ((1ULL << bl) - 1);
    // Align bit (bl - 1) to bit 111 of the 112-bit fraction (48 in hi, 64 in lo)
    int shift = 112 - bl; // 49..112
    uint64_t hi_frac = 0;
    uint64_t lo_frac = 0;
    if (shift >= 64) {
        hi_frac = frac << (shift - 64);
    } else {
        hi_frac = frac >> (64 - shift);
        lo_frac = frac << shift;
    }
    return {lo_frac, (exp << 48) | (hi_frac & 0x0000ffffffffffffULL)};
}

} // namespace

int main() {
    // 1. Q650.ROM _FP68K extended80 -> comp64 (x + 2^63, extract_extended, bclr #7).
    // With 53-bit double this returned 0 for every x < 1024 (pinning all Mac OS 8.1
    // scrollbar thumbs to the top). With binary128 it is exact for every 63-bit integer.
    const uint64_t offsets[] = {
        0, 1, 2, 5, 68, 120, 255, 359, 1023, 1024, 65535, 1000000, (1ULL << 62) - 1
    };
    for (uint64_t x : offsets) {
        QuadBits sum = uint64_to_quad_bits((1ULL << 63) + x);
        uint32_t w1 = 0, w2 = 0, w3 = 0;
        extract_extended_bits(sum, &w1, &w2, &w3);
        assert(w1 == 0x403e0000u);
        assert((w2 & 0x80000000u) != 0);
        uint64_t extracted = (static_cast<uint64_t>(w2 & 0x7fffffffu) << 32) | w3;
        assert(extracted == x);
        QuadBits roundtrip = make_extended_bits(w1, w2, w3);
        assert(roundtrip.hi == sum.hi && roundtrip.lo == sum.lo);
    }

    // 2. Round-to-nearest-even when extracting 113-bit quad -> 64-bit extended
    // 68.75 -> 69, 68.5 -> 68 (even), 69.5 -> 70 (even), 68.25 -> 68
    struct RoundCase { uint64_t base; uint64_t quarters; uint64_t expected; };
    const RoundCase rcases[] = {{68, 3, 69}, {68, 2, 68}, {69, 2, 70}, {68, 1, 68}};
    for (const auto &rc : rcases) {
        QuadBits q = uint64_to_quad_bits((1ULL << 63) + rc.base);
        q.lo |= rc.quarters << 47;
        uint32_t w1 = 0, w2 = 0, w3 = 0;
        extract_extended_bits(q, &w1, &w2, &w3);
        uint64_t got = (static_cast<uint64_t>(w2 & 0x7fffffffu) << 32) | w3;
        assert(got == rc.expected);
    }

    // 3. Mantissa carry overflow into exponent increment
    {
        uint32_t w1 = 0, w2 = 0, w3 = 0;
        extract_extended_bits({0xffffffffffffffffULL, 0x3fffffffffffffffULL}, &w1, &w2, &w3);
        assert(w1 == 0x40000000u && w2 == 0x80000000u && w3 == 0);
    }

    // 4. Special values round-trip cleanly (+0, -0, +Inf, -Inf, NaN, subnormal, normal)
    const uint32_t specials[][3] = {
        {0x00000000u, 0x00000000u, 0x00000000u},
        {0x80000000u, 0x00000000u, 0x00000000u},
        {0x7fff0000u, 0x00000000u, 0x00000000u},
        {0xffff0000u, 0x00000000u, 0x00000000u},
        {0x7fff0000u, 0xc0000000u, 0x12345678u},
        {0x00000000u, 0x40000000u, 0x00000001u},
        {0x3fff0000u, 0x80000000u, 0x00000000u},
        {0xbfff0000u, 0xc0000000u, 0x00000000u},
    };
    for (const auto &s : specials) {
        QuadBits q = make_extended_bits(s[0], s[1], s[2]);
        uint32_t w1 = 0, w2 = 0, w3 = 0;
        extract_extended_bits(q, &w1, &w2, &w3);
        assert(w1 == s[0] && w2 == s[1] && w3 == s[2]);
    }

    // 5. fp_trunc preserves sign of zero and truncates at arbitrary binary128 positions
    {
        QuadBits t = fp_trunc_bits({0, 0x3fff800000000000ULL}); // +1.5 -> +1.0
        assert(t.hi == 0x3fff000000000000ULL && t.lo == 0);
        t = fp_trunc_bits({0, 0xbfff800000000000ULL}); // -1.5 -> -1.0
        assert(t.hi == 0xbfff000000000000ULL && t.lo == 0);
        t = fp_trunc_bits({0, 0xbffe800000000000ULL}); // -0.75 -> -0.0
        assert(t.hi == 0x8000000000000000ULL && t.lo == 0);
        t = fp_trunc_bits({(68ULL << 49) | (3ULL << 47), 0x403e000000000000ULL}); // 2^63 + 68.75 -> 2^63 + 68
        assert(t.hi == 0x403e000000000000ULL && t.lo == (68ULL << 49));
    }

    // 6. fp_ldexp (FSCALE): normal scaling, subnormal normalization, overflow, underflow
    {
        QuadBits one = {0, 0x3fff000000000000ULL};
        QuadBits scaled = fp_ldexp_bits(one, 32); // 1.0 * 2^32 = 2^32 (exp 0x401f)
        assert(scaled.hi == 0x401f000000000000ULL && scaled.lo == 0);
        QuadBits sub = fp_ldexp_bits(one, -16383); // 0.5 * 2^-16382 -> subnormal bit 47
        assert(sub.hi == 0x0000800000000000ULL && sub.lo == 0);
        QuadBits back = fp_ldexp_bits(sub, 16383);
        assert(back.hi == one.hi && back.lo == one.lo);
        QuadBits inf = fp_ldexp_bits(one, 20000);
        assert(inf.hi == 0x7fff000000000000ULL && inf.lo == 0);
        QuadBits neg_zero = fp_ldexp_bits({0, 0xbfff000000000000ULL}, -20000);
        assert(neg_zero.hi == 0x8000000000000000ULL && neg_zero.lo == 0);
    }

    std::printf("PASS\n");
    return 0;
}
