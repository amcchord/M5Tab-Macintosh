// Host unit tests for the native 80-bit extended (fp80) FPU backend:
// - 64-bit significand + 15-bit exponent arithmetic (add, sub, mul, div, sqrt)
// - Zero-repack 68881/68040 80-bit extended load/store
// - IEEE-754 rounding, FINT/FINTRZ, FSCALE (ldexp), FGETEXP, FGETMAN, FCMP
// - Apple Q650.ROM _FP68K extended80 -> comp64 (x + 2^63, clear bit 63)
//   used by Mac OS 8.1 Platinum scrollbars (CDEF 24).
#include <assert.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>

#include "fpu/fp80.h"

namespace {

uint64_t double_to_bits(double d) {
    uint64_t bits = 0;
    std::memcpy(&bits, &d, sizeof(bits));
    return bits;
}

uint32_t float_to_bits(float f) {
    uint32_t bits = 0;
    std::memcpy(&bits, &f, sizeof(bits));
    return bits;
}

double bits_to_double(uint64_t bits) {
    double d = 0.0;
    std::memcpy(&d, &bits, sizeof(d));
    return d;
}

float bits_to_float(uint32_t bits) {
    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

void test_platinum_scrollbar_comp64() {
    // Apple Q650.ROM _FP68K extended80 -> comp64:
    // computes x + 2^63 in extended80, stores 80-bit extended, clears bit 63.
    // With 53-bit double this returned 0 for every x < 1024.
    const fp80 two63 = fp80::from_raw(0x403e, 0x8000000000000000ULL);
    const uint64_t offsets[] = {
        0, 1, 2, 5, 68, 120, 255, 359, 1023, 1024, 65535, 1000000,
        (1ULL << 31) - 1, (1ULL << 40) + 12345, (1ULL << 62) - 1
    };
    for (uint64_t x : offsets) {
        fp80 fx;
        if (x == 0) {
            fx = fp80::zero(false);
        } else {
            int lz = __builtin_clzll(x);
            fx = fp80::from_raw(static_cast<uint16_t>(0x3fff + (63 - lz)), x << lz);
        }
        fp80 sum = fx + two63;
        uint32_t w1 = 0, w2 = 0, w3 = 0;
        sum.to_extended(&w1, &w2, &w3);
        assert(w1 == 0x403e0000u);
        assert((w2 & 0x80000000u) != 0);
        uint64_t extracted = (static_cast<uint64_t>(w2 & 0x7fffffffu) << 32) | w3;
        assert(extracted == x);

        fp80 roundtrip = fp80::from_extended(w1, w2, w3);
        assert(roundtrip.sign_exp == sum.sign_exp && roundtrip.sig == sum.sig);
    }

    // Fractional scrollbar offsets rounded via FADD to 2^63 + round_to_even(x):
    // 68.75 -> 69, 68.5 -> 68 (even), 69.5 -> 70 (even), 68.25 -> 68
    struct RoundCase { double val; uint64_t expected; };
    const RoundCase rcases[] = {
        {68.75, 69}, {68.5, 68}, {69.5, 70}, {68.25, 68}, {0.5, 0}, {1.5, 2}
    };
    for (const auto &rc : rcases) {
        fp80 sum = fp80(rc.val) + two63;
        uint32_t w1 = 0, w2 = 0, w3 = 0;
        sum.to_extended(&w1, &w2, &w3);
        uint64_t got = (static_cast<uint64_t>(w2 & 0x7fffffffu) << 32) | w3;
        assert(got == rc.expected);
    }
}

void test_extended_load_store_and_specials() {
    const uint32_t specials[][3] = {
        {0x00000000u, 0x00000000u, 0x00000000u}, // +0
        {0x80000000u, 0x00000000u, 0x00000000u}, // -0
        {0x7fff0000u, 0x00000000u, 0x00000000u}, // +Inf
        {0xffff0000u, 0x00000000u, 0x00000000u}, // -Inf
        {0x7fff0000u, 0xc0000000u, 0x12345678u}, // qNaN
        {0x00000000u, 0x40000000u, 0x00000001u}, // subnormal
        {0x3fff0000u, 0x80000000u, 0x00000000u}, // +1.0
        {0xbfff0000u, 0xc0000000u, 0x00000000u}, // -1.5
        {0x7ffe0000u, 0xffffffffu, 0xffffffffu}, // max finite
        {0x00010000u, 0x80000000u, 0x00000000u}, // min normal
    };
    for (const auto &s : specials) {
        fp80 v = fp80::from_extended(s[0], s[1], s[2]);
        uint32_t w1 = 0, w2 = 0, w3 = 0;
        v.to_extended(&w1, &w2, &w3);
        assert(w1 == s[0] && w2 == s[1] && w3 == s[2]);
    }

    // 68881 pseudo-denormal: exp==0 with explicit integer bit set -> normal exp==1
    {
        fp80 v = fp80::from_extended(0x00000000u, 0x80000000u, 0x00000001u);
        assert(v.sign_exp == 0x0001 && v.sig == 0x8000000000000001ULL);
    }

    // 68040 unnormalized input: exp > 0 with bit 63 == 0 -> normalized
    {
        fp80 v = fp80::from_extended(0x40000000u, 0x40000000u, 0x00000000u);
        assert(v.sign_exp == 0x3fff && v.sig == 0x8000000000000000ULL);
    }

    // Pseudo-zero (exp > 0, sig == 0) -> signed zero
    {
        fp80 v = fp80::from_extended(0xbf000000u, 0x00000000u, 0x00000000u);
        assert(v.is_zero() && v.is_neg());
    }

    // 68881 infinity with explicit integer bit set -> recognized as Inf, canonical sig=0
    {
        fp80 v = fp80::from_extended(0x7fff0000u, 0x80000000u, 0x00000000u);
        assert(v.is_inf() && !v.is_nan() && !v.is_neg());
    }
}

void test_add_sub() {
    // Basic identities & signed zero rules
    fp80 pz = fp80::zero(false);
    fp80 nz = fp80::zero(true);
    assert((pz + pz).is_zero() && !(pz + pz).is_neg());
    assert((nz + nz).is_zero() && (nz + nz).is_neg());
    assert((pz + nz).is_zero() && !(pz + nz).is_neg());
    assert((nz + pz).is_zero() && !(nz + pz).is_neg());
    assert((fp80(3.5) - fp80(3.5)).is_zero() && !(fp80(3.5) - fp80(3.5)).is_neg());

    // Exact arithmetic vs double
    const double vals[] = {0.0, -0.0, 1.0, -1.0, 0.5, 1.5, 3.141592653589793, -1e100, 1e-100, 1e300};
    for (double a : vals) {
        for (double b : vals) {
            fp80 fa(a), fb(b);
            double ds = a + b;
            double dd = a - b;
            assert(static_cast<double>(fa + fb) == ds);
            assert(static_cast<double>(fa - fb) == dd);
        }
    }

    // Massive cancellation across diff == 1
    {
        fp80 a = fp80::from_raw(0x3fff, 0x8000000000000000ULL); // 1.0
        fp80 b = fp80::from_raw(0x3ffe, 0xffffffffffffffffULL); // 1.0 - 2^-64
        fp80 d = a - b;
        // Exact result: 2^-64 -> exp = 0x3fff - 64 = 0x3fbf, sig = 0x8000...
        assert(d.sign_exp == (0x3fff - 64) && d.sig == 0x8000000000000000ULL);
    }

    // Corner case: diff == 65 subtraction from 1.0 (2^63):
    // 1.0 - 2^-65 -> ties to even -> rounds back to 1.0
    {
        fp80 one = fp80::from_raw(0x3fff, 0x8000000000000000ULL);
        fp80 tiny_exact = fp80::from_raw(0x3fff - 65, 0x8000000000000000ULL);
        fp80 r1 = one - tiny_exact;
        assert(r1.sign_exp == 0x3fff && r1.sig == 0x8000000000000000ULL);

        // 1.0 - (2^-65 + eps) -> strictly below midpoint of [1-2^-64, 1] -> rounds to 1 - 2^-64
        fp80 tiny_more = fp80::from_raw(0x3fff - 65, 0x8000000000000001ULL);
        fp80 r2 = one - tiny_more;
        assert(r2.sign_exp == 0x3ffe && r2.sig == 0xffffffffffffffffULL);
    }

    // Overflow to Inf
    {
        fp80 maxf = fp80::from_raw(0x7ffe, 0xffffffffffffffffULL);
        fp80 ov = maxf + maxf;
        assert(ov.is_inf() && !ov.is_neg());
    }

    // Inf - Inf = NaN
    {
        fp80 pinf = fp80::inf(false);
        assert((pinf - pinf).is_nan());
        assert((pinf + pinf).is_inf() && !(pinf + pinf).is_neg());
    }
}

void test_mul_div_sqrt() {
    // Mul: exact 64-bit product with rounding
    {
        fp80 a = fp80::from_raw(0x3fff, 0xc000000000000000ULL); // 1.5
        fp80 b = fp80::from_raw(0x3fff, 0xc000000000000000ULL); // 1.5
        fp80 p = a * b;
        assert(p.sign_exp == 0x4000 && p.sig == 0x9000000000000000ULL); // 2.25
    }
    // Mul: 0 * Inf = NaN, signed zero, overflow, subnormal
    {
        assert((fp80::zero(false) * fp80::inf(false)).is_nan());
        assert((fp80::zero(true) * fp80(5.0)).is_zero() && (fp80::zero(true) * fp80(5.0)).is_neg());
        fp80 big = fp80::from_raw(0x6000, 0x8000000000000000ULL);
        assert((big * big).is_inf());
        fp80 small = fp80::from_raw(0x0001, 0x8000000000000000ULL);
        fp80 half = fp80(0.5);
        fp80 sub = small * half;
        assert(sub.sign_exp == 0x0000 && sub.sig == 0x4000000000000000ULL);
    }

    // Div: 1/3, 2/3, 3/2, 1/7, exact 64-bit rounding
    {
        fp80 one(1.0), two(2.0), three(3.0);
        fp80 third = one / three;
        assert(third.sign_exp == 0x3ffd && third.sig == 0xaaaaaaaaaaaaaaabULL);
        fp80 twothirds = two / three;
        assert(twothirds.sign_exp == 0x3ffe && twothirds.sig == 0xaaaaaaaaaaaaaaabULL);
        fp80 threehalves = three / two;
        assert(threehalves.sign_exp == 0x3fff && threehalves.sig == 0xc000000000000000ULL);

        // Verify (1/7) * 7 == 1.0 (within 0 ULP because 1/7 rounds up and *7 rounds back)
        fp80 seven(7.0);
        fp80 inv7 = one / seven;
        // 2^66 / 7 = 0x9249249249249249 rem 1 -> < 7/2 -> 0x9249249249249249 at exp 0x3ffc
        assert(inv7.sign_exp == 0x3ffc && inv7.sig == 0x9249249249249249ULL);
        assert((inv7 * seven) == one);

        // Specials
        assert((fp80::zero(false) / fp80::zero(false)).is_nan());
        assert((fp80::inf(false) / fp80::inf(false)).is_nan());
        assert((one / fp80::zero(false)).is_inf() && !(one / fp80::zero(false)).is_neg());
        assert((one / fp80::zero(true)).is_inf() && (one / fp80::zero(true)).is_neg());
        assert((one / fp80::inf(false)).is_zero());
    }

    // Sqrt: exact 64-bit precision including huge & tiny exponents
    {
        assert(fp80::sqrt(fp80::zero(false)).is_zero() && !fp80::sqrt(fp80::zero(false)).is_neg());
        assert(fp80::sqrt(fp80::zero(true)).is_zero() && fp80::sqrt(fp80::zero(true)).is_neg());
        assert(fp80::sqrt(fp80(-1.0)).is_nan());
        assert(fp80::sqrt(fp80::inf(false)).is_inf());
        assert(fp80::sqrt(fp80(4.0)) == fp80(2.0));
        assert(fp80::sqrt(fp80(9.0)) == fp80(3.0));

        // sqrt(2) to 64 bits: 0x3fff, 0xb504f333f9de6484
        fp80 s2 = fp80::sqrt(fp80(2.0));
        assert(s2.sign_exp == 0x3fff && s2.sig == 0xb504f333f9de6484ULL);

        // sqrt(2^10000) == 2^5000 (far outside double range!)
        fp80 big = fp80::from_raw(0x3fff + 10000, 0x8000000000000000ULL);
        fp80 sbig = fp80::sqrt(big);
        assert(sbig.sign_exp == (0x3fff + 5000) && sbig.sig == 0x8000000000000000ULL);

        // sqrt(2^-16384) (subnormal 0x0000, 0x2000000000000000) == 2^-8192
        fp80 tiny = fp80::from_raw(0x0000, 0x2000000000000000ULL);
        fp80 stiny = fp80::sqrt(tiny);
        assert(stiny.sign_exp == (0x3fff - 8192) && stiny.sig == 0x8000000000000000ULL);
    }
}

void test_rounding_and_scaling() {
    // trunc
    assert(fp80::trunc(fp80(1.5)) == fp80(1.0));
    assert(fp80::trunc(fp80(-1.5)) == fp80(-1.0));
    fp80 tneg = fp80::trunc(fp80(-0.75));
    assert(tneg.is_zero() && tneg.is_neg());

    // floor & ceil
    assert(fp80::floor(fp80(1.5)) == fp80(1.0));
    assert(fp80::floor(fp80(-1.5)) == fp80(-2.0));
    assert(fp80::floor(fp80(-0.75)) == fp80(-1.0));
    assert(fp80::ceil(fp80(1.5)) == fp80(2.0));
    assert(fp80::ceil(fp80(-1.5)) == fp80(-1.0));
    fp80 cneg = fp80::ceil(fp80(-0.75));
    assert(cneg.is_zero() && cneg.is_neg());

    // round_to_nearest (ties-to-even)
    assert(fp80::round_to_nearest(fp80(0.5)).is_zero() && !fp80::round_to_nearest(fp80(0.5)).is_neg());
    assert(fp80::round_to_nearest(fp80(-0.5)).is_zero() && fp80::round_to_nearest(fp80(-0.5)).is_neg());
    assert(fp80::round_to_nearest(fp80(1.5)) == fp80(2.0));
    assert(fp80::round_to_nearest(fp80(2.5)) == fp80(2.0));
    assert(fp80::round_to_nearest(fp80(3.5)) == fp80(4.0));
    assert(fp80::round_to_nearest(fp80(-2.5)) == fp80(-2.0));
    assert(fp80::round_to_nearest(fp80(-3.5)) == fp80(-4.0));
    assert(fp80::round_to_nearest(fp80(0.75)) == fp80(1.0));

    // FINT > 2^31-1 preserved exactly
    {
        fp80 huge_half = fp80::from_raw(0x403d, 0x8000000000000001ULL); // 2^62 + 0.5
        fp80 r = fp80::round_to_nearest(huge_half);
        assert(r.sign_exp == 0x403d && r.sig == 0x8000000000000000ULL); // 2^62 (even)

        fp80 huge_odd_half = fp80::from_raw(0x403d, 0x8000000000000003ULL); // 2^62 + 1.5
        fp80 r2 = fp80::round_to_nearest(huge_odd_half);
        assert(r2.sign_exp == 0x403d && r2.sig == 0x8000000000000004ULL); // 2^62 + 2
    }

    // ldexp (FSCALE)
    {
        fp80 one(1.0);
        fp80 s32 = fp80::ldexp(one, 32);
        assert(s32.sign_exp == 0x401f && s32.sig == 0x8000000000000000ULL);
        fp80 sub = fp80::ldexp(one, -16383);
        assert(sub.sign_exp == 0x0000 && sub.sig == 0x4000000000000000ULL);
        fp80 back = fp80::ldexp(sub, 16383);
        assert(back.sign_exp == one.sign_exp && back.sig == one.sig);
        fp80 ov = fp80::ldexp(one, 20000);
        assert(ov.is_inf() && !ov.is_neg());
        fp80 uf = fp80::ldexp(fp80(-1.0), -20000);
        assert(uf.is_zero() && uf.is_neg());
    }

    // getexp & remove_exponent
    {
        fp80 x = fp80::from_raw(0x4005, 0xc800000000000000ULL); // 100.0 = 1.5625 * 2^6
        assert(fp80::getexp(x) == fp80(6.0));
        fp80 m = x;
        m.remove_exponent();
        assert(m.sign_exp == 0x3fff && m.sig == 0xc800000000000000ULL);
    }
}

void test_conversions_and_comparisons() {
    // int32 roundtrip including INT32_MIN / INT32_MAX
    const int32_t ints[] = {0, 1, -1, 42, -42, 65535, -32768, INT32_MAX, INT32_MIN};
    for (int32_t v : ints) {
        fp80 f(v);
        assert(static_cast<int32_t>(f) == v);
    }
    // Saturation on huge values
    assert(static_cast<int32_t>(fp80(1e20)) == INT32_MAX);
    assert(static_cast<int32_t>(fp80(-1e20)) == INT32_MIN);

    // double roundtrip including subnormals, specials, signed zero
    const uint64_t dbits[] = {
        0x0000000000000000ULL, // +0
        0x8000000000000000ULL, // -0
        0x3ff0000000000000ULL, // 1.0
        0xbff8000000000000ULL, // -1.5
        0x0000000000000001ULL, // min subnormal
        0x000fffffffffffffULL, // max subnormal
        0x0010000000000000ULL, // min normal
        0x7fefffffffffffffULL, // max finite
        0x7ff0000000000000ULL, // +Inf
        0xfff0000000000000ULL, // -Inf
    };
    for (uint64_t b : dbits) {
        double d = bits_to_double(b);
        fp80 f(d);
        double back = static_cast<double>(f);
        assert(double_to_bits(back) == b);
    }

    // float roundtrip including subnormals, specials, signed zero
    const uint32_t fbits[] = {
        0x00000000u, 0x80000000u, 0x3f800000u, 0xbfc00000u,
        0x00000001u, 0x007fffffu, 0x00800000u, 0x7f7fffffu,
        0x7f800000u, 0xff800000u,
    };
    for (uint32_t b : fbits) {
        float fl = bits_to_float(b);
        fp80 f(fl);
        float back = static_cast<float>(f);
        assert(float_to_bits(back) == b);
    }

    // Comparisons: +0 == -0, ordering, NaN unordered
    assert(fp80::zero(false) == fp80::zero(true));
    assert(!(fp80::zero(false) < fp80::zero(true)));
    assert(!(fp80::zero(true) < fp80::zero(false)));
    assert(fp80(-2.0) < fp80(-1.0));
    assert(fp80(-1.0) < fp80(0.0));
    assert(fp80(0.0) < fp80(1.0));
    assert(fp80(1.0) < fp80(2.0));
    assert(fp80::inf(true) < fp80(-1e300));
    assert(fp80(1e300) < fp80::inf(false));
    fp80 qn = fp80::qnan();
    assert(!(qn == qn));
    assert(qn != qn);
    assert(!(qn < fp80(0.0)));
    assert(!(qn > fp80(0.0)));
    assert(!(qn <= fp80(0.0)));
    assert(!(qn >= fp80(0.0)));
}

} // namespace

int main() {
    test_platinum_scrollbar_comp64();
    test_extended_load_store_and_specials();
    test_add_sub();
    test_mul_div_sqrt();
    test_rounding_and_scaling();
    test_conversions_and_comparisons();
    std::printf("PASS\n");
    return 0;
}
