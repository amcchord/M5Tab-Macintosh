/*
 *  fpu/mathlib.h - Floating-point math support library
 *
 *  Basilisk II (C) 1997-2008 Christian Bauer
 *  ESP32 port
 *
 *  MC68881/68040 fpu emulation
 *  
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 */

#ifndef FPU_MATHLIB_H
#define FPU_MATHLIB_H

/* NOTE: this file shall be included only from fpu/fpu_*.cpp */
#undef  PUBLIC
#define PUBLIC  extern

#undef  PRIVATE
#define PRIVATE static

#undef  FFPU
#define FFPU    /**/

#undef  FPU
#define FPU     fpu.

#include <cmath>
#include <cstring>

/* -------------------------------------------------------------------------- */
/* --- Floating-point register types                                      --- */
/* -------------------------------------------------------------------------- */

// Single : S 8*E 23*F
#define FP_SINGLE_EXP_MAX       0xff
#define FP_SINGLE_EXP_BIAS      0x7f

// Double : S 11*E 52*F
#define FP_DOUBLE_EXP_MAX       0x7ff
#define FP_DOUBLE_EXP_BIAS      0x3ff

// Extended : S 15*E 64*F (80-bit)
#define FP_EXTENDED_EXP_MAX     0x7fff
#define FP_EXTENDED_EXP_BIAS    0x3fff

// Quad (IEEE binary128) : S 15*E 112*F (little-endian long double on RISC-V)
#define FP_QUAD_EXP_MAX         0x7fff
#define FP_QUAD_EXP_BIAS        0x3fff

/* -------------------------------------------------------------------------- */
/* --- Floating-point type shapes (IEEE-compliant)                        --- */
/* -------------------------------------------------------------------------- */

// IEEE-754 float format
union fpu_single_shape {
    fpu_single value;
    
    struct {
        // ESP32 is little-endian
        unsigned int mantissa:23;
        unsigned int exponent:8;
        unsigned int negative:1;
    } ieee;

    struct {
        unsigned int mantissa:22;
        unsigned int quiet_nan:1;
        unsigned int exponent:8;
        unsigned int negative:1;
    } ieee_nan;
};

// IEEE-754 double format
union fpu_double_shape {
    fpu_double value;
    
    struct {
        // ESP32 is little-endian
        unsigned int mantissa1:32;
        unsigned int mantissa0:20;
        unsigned int exponent:11;
        unsigned int negative:1;
    } ieee;

    struct {
        unsigned int mantissa1:32;
        unsigned int mantissa0:19;
        unsigned int quiet_nan:1;
        unsigned int exponent:11;
        unsigned int negative:1;
    } ieee_nan;

    struct {
        unsigned int lsw:32;
        unsigned int msw:32;
    } parts;
};

// Declare and initialize a pointer to a shape of the requested FP type
#define fp_declare_init_shape(psvar, rfvar, ftype) \
    fpu_ ## ftype ## _shape * psvar = (fpu_ ## ftype ## _shape *)( &rfvar )

/* -------------------------------------------------------------------------- */
/* --- Extra Math Functions                                               --- */
/* -------------------------------------------------------------------------- */

#if defined(USE_QUAD_DOUBLE)

// Little-endian IEEE-754 binary128 raw words:
//   lo: fraction bits [63:0]
//   hi: [63]=sign, [62:48]=exponent (bias 0x3fff), [47:0]=fraction bits [111:64]
struct fp_quad_bits {
    uae_u64 lo;
    uae_u64 hi;
};

PRIVATE inline fp_quad_bits FFPU fp_quad_unpack(fpu_register const & r)
{
    fp_quad_bits b;
    std::memcpy(&b, &r, sizeof(b));
    return b;
}

PRIVATE inline fpu_register FFPU fp_quad_pack(uae_u64 hi, uae_u64 lo)
{
    fp_quad_bits b = { lo, hi };
    fpu_register r;
    std::memcpy(&r, &b, sizeof(r));
    return r;
}

#undef isnan
#define isnan(x) fp_do_isnan((x))

PRIVATE inline bool FFPU fp_do_isnan(fpu_register const & r)
{
    fp_quad_bits b = fp_quad_unpack(r);
    uae_u32 exp = (uae_u32)((b.hi >> 48) & 0x7fff);
    return (exp == FP_QUAD_EXP_MAX)
        && (((b.hi & UVAL64(0x0000ffffffffffff)) != 0) || (b.lo != 0));
}

#undef isinf
#define isinf(x) fp_do_isinf((x))

PRIVATE inline bool FFPU fp_do_isinf(fpu_register const & r)
{
    fp_quad_bits b = fp_quad_unpack(r);
    uae_u32 exp = (uae_u32)((b.hi >> 48) & 0x7fff);
    return (exp == FP_QUAD_EXP_MAX)
        && ((b.hi & UVAL64(0x0000ffffffffffff)) == 0)
        && (b.lo == 0);
}

#undef isneg
#define isneg(x) fp_do_isneg((x))

PRIVATE inline bool FFPU fp_do_isneg(fpu_register const & r)
{
    fp_quad_bits b = fp_quad_unpack(r);
    return (b.hi >> 63) != 0;
}

#undef iszero
#define iszero(x) fp_do_iszero((x))

PRIVATE inline bool FFPU fp_do_iszero(fpu_register const & r)
{
    fp_quad_bits b = fp_quad_unpack(r);
    return ((b.hi & UVAL64(0x7fffffffffffffff)) == 0) && (b.lo == 0);
}

#else /* !USE_QUAD_DOUBLE */

#undef isnan
#define isnan(x) fp_do_isnan((x))

PRIVATE inline bool FFPU fp_do_isnan(fpu_register const & r)
{
    fp_declare_init_shape(sxp, r, double);
    return (sxp->ieee_nan.exponent == FP_DOUBLE_EXP_MAX)
        && ((sxp->ieee_nan.mantissa0 != 0) || (sxp->ieee_nan.mantissa1 != 0));
}

#undef isinf
#define isinf(x) fp_do_isinf((x))

PRIVATE inline bool FFPU fp_do_isinf(fpu_register const & r)
{
    fp_declare_init_shape(sxp, r, double);
    return (sxp->ieee_nan.exponent == FP_DOUBLE_EXP_MAX)
        && (sxp->ieee_nan.mantissa0 == 0)
        && (sxp->ieee_nan.mantissa1 == 0);
}

#undef isneg
#define isneg(x) fp_do_isneg((x))

PRIVATE inline bool FFPU fp_do_isneg(fpu_register const & r)
{
    fp_declare_init_shape(sxp, r, double);
    return sxp->ieee.negative;
}

#undef iszero
#define iszero(x) fp_do_iszero((x))

PRIVATE inline bool FFPU fp_do_iszero(fpu_register const & r)
{
    fp_declare_init_shape(sxp, r, double);
    return (sxp->ieee.exponent == 0)
        && (sxp->ieee.mantissa0 == 0)
        && (sxp->ieee.mantissa1 == 0);
}

#endif /* USE_QUAD_DOUBLE */

/* Floating-point flags structure for operand analysis */
struct fp_flags {
    bool negative;
    bool zero;
    bool infinity;
    bool nan;
    bool in_range;
};

PRIVATE fp_flags fl_source;
PRIVATE fp_flags fl_dest;

PRIVATE inline void FFPU get_dest_flags(fpu_register const & r)
{
    fl_dest.negative = isneg(r);
    fl_dest.zero     = iszero(r);
    fl_dest.infinity = isinf(r);
    fl_dest.nan      = isnan(r);
    fl_dest.in_range = !fl_dest.zero && !fl_dest.infinity && !fl_dest.nan;
}

PRIVATE inline void FFPU get_source_flags(fpu_register const & r)
{
    fl_source.negative = isneg(r);
    fl_source.zero     = iszero(r);
    fl_source.infinity = isinf(r);
    fl_source.nan      = isnan(r);
    fl_source.in_range = !fl_source.zero && !fl_source.infinity && !fl_source.nan;
}

#if defined(USE_QUAD_DOUBLE)

PRIVATE inline void FFPU make_nan(fpu_register & r)
{
    r = fp_quad_pack(UVAL64(0x7fff800000000000), 0);
}

PRIVATE inline void FFPU make_zero_positive(fpu_register & r)
{
    r = +0.0L;
}

PRIVATE inline void FFPU make_zero_negative(fpu_register & r)
{
    r = -0.0L;
}

PRIVATE inline void FFPU make_inf_positive(fpu_register & r)
{
    r = fp_quad_pack(UVAL64(0x7fff000000000000), 0);
}

PRIVATE inline void FFPU make_inf_negative(fpu_register & r)
{
    r = fp_quad_pack(UVAL64(0xffff000000000000), 0);
}

PRIVATE inline fpu_register FFPU fast_fgetexp(fpu_register const & r)
{
    fp_quad_bits b = fp_quad_unpack(r);
    int exp = (int)((b.hi >> 48) & 0x7fff);
    if (exp == 0) {
        uae_u64 frac_hi = b.hi & UVAL64(0x0000ffffffffffff);
        uae_u64 frac_lo = b.lo;
        if (frac_hi == 0 && frac_lo == 0)
            return r;
        exp = 1 - FP_QUAD_EXP_BIAS;
        while ((frac_hi & UVAL64(0x0001000000000000)) == 0) {
            frac_hi = (frac_hi << 1) | (frac_lo >> 63);
            frac_lo <<= 1;
            exp--;
        }
        return (fpu_register)exp;
    }
    return (fpu_register)(exp - FP_QUAD_EXP_BIAS);
}

// Normalize to range 1..2 (preserving sign)
PRIVATE inline void FFPU fast_remove_exponent(fpu_register & r)
{
    fp_quad_bits b = fp_quad_unpack(r);
    uae_u32 exp = (uae_u32)((b.hi >> 48) & 0x7fff);
    if (exp == 0) {
        uae_u64 frac_hi = b.hi & UVAL64(0x0000ffffffffffff);
        uae_u64 frac_lo = b.lo;
        if (frac_hi == 0 && frac_lo == 0)
            return;
        while ((frac_hi & UVAL64(0x0001000000000000)) == 0) {
            frac_hi = (frac_hi << 1) | (frac_lo >> 63);
            frac_lo <<= 1;
        }
        b.hi = (b.hi & UVAL64(0x8000000000000000))
             | ((uae_u64)FP_QUAD_EXP_BIAS << 48)
             | (frac_hi & UVAL64(0x0000ffffffffffff));
        b.lo = frac_lo;
    } else {
        b.hi = (b.hi & UVAL64(0x8000ffffffffffff))
             | ((uae_u64)FP_QUAD_EXP_BIAS << 48);
    }
    r = fp_quad_pack(b.hi, b.lo);
}

// The sign of the quotient is the exclusive-OR of the sign bits
PRIVATE inline uae_u32 FFPU get_quotient_sign(fpu_register const & ra, fpu_register const & rb)
{
    fp_quad_bits ba = fp_quad_unpack(ra);
    fp_quad_bits bb = fp_quad_unpack(rb);
    return (((ba.hi ^ bb.hi) >> 63) ? FPSR_QUOTIENT_SIGN : 0);
}

/* -------------------------------------------------------------------------- */
/* --- Math functions - IEEE binary128 long double                        --- */
/* --- Note: Espressif newlib's riscv32 libm.a has broken self-recursive  --- */
/* --- *l stubs (truncl, floorl, ceill, ldexpl, etc.), so core quad ops   --- */
/* --- are implemented directly on IEEE binary128 bits and transcendentals --- */
/* --- delegate to double libm.                                           --- */
/* -------------------------------------------------------------------------- */

PRIVATE inline fpu_register FFPU fp_fabs(fpu_register x)
{
    fp_quad_bits b = fp_quad_unpack(x);
    return fp_quad_pack(b.hi & UVAL64(0x7fffffffffffffff), b.lo);
}

PRIVATE inline fpu_register FFPU fp_trunc(fpu_register x)
{
    fp_quad_bits b = fp_quad_unpack(x);
    uae_u32 exp = (uae_u32)((b.hi >> 48) & 0x7fff);
    if (exp == FP_QUAD_EXP_MAX)
        return x; // Inf or NaN
    int unbiased = (int)exp - FP_QUAD_EXP_BIAS;
    if (unbiased >= 112)
        return x; // Already exact integer
    if (unbiased < 0)
        return fp_quad_pack(b.hi & UVAL64(0x8000000000000000), 0); // Preserve sign of zero
    int clear_bits = 112 - unbiased; // 1..112
    if (clear_bits >= 64) {
        b.lo = 0;
        int hi_clear = clear_bits - 64; // 0..48
        if (hi_clear > 0)
            b.hi &= ~((UVAL64(1) << hi_clear) - 1);
    } else {
        b.lo &= ~((UVAL64(1) << clear_bits) - 1);
    }
    return fp_quad_pack(b.hi, b.lo);
}

PRIVATE inline fpu_register FFPU fp_floor(fpu_register x)
{
    if (isnan(x) || isinf(x))
        return x;
    fpu_register t = fp_trunc(x);
    if (t != x && isneg(x))
        return t - 1.0L;
    return t;
}

PRIVATE inline fpu_register FFPU fp_ceil(fpu_register x)
{
    if (isnan(x) || isinf(x))
        return x;
    fpu_register t = fp_trunc(x);
    if (t != x && !isneg(x))
        return t + 1.0L;
    return t;
}

// IEEE-754 round-to-nearest, ties to even (independent of host FPU rounding mode)
PRIVATE inline fpu_register FFPU fp_round_to_nearest(fpu_register x)
{
    if (isnan(x) || isinf(x) || iszero(x))
        return x;
    fpu_register fl = fp_floor(x);
    fpu_register diff = x - fl;
    fpu_register res;
    if (diff > 0.5L)
        res = fl + 1.0L;
    else if (diff < 0.5L)
        res = fl;
    else {
        fpu_register half_fl = fl * 0.5L;
        res = (fp_floor(half_fl) == half_fl) ? fl : (fl + 1.0L);
    }
    if (iszero(res) && isneg(x))
        return -0.0L;
    return res;
}

PRIVATE inline fpu_register FFPU fp_ldexp(fpu_register x, int n)
{
    if (n == 0)
        return x;
    fp_quad_bits b = fp_quad_unpack(x);
    uae_u64 sgn = b.hi & UVAL64(0x8000000000000000);
    int exp = (int)((b.hi >> 48) & 0x7fff);
    uae_u64 frac_hi = b.hi & UVAL64(0x0000ffffffffffff);
    uae_u64 frac_lo = b.lo;

    if (exp == FP_QUAD_EXP_MAX || (exp == 0 && frac_hi == 0 && frac_lo == 0))
        return x;

    if (exp == 0) {
        exp = 1;
        while ((frac_hi & UVAL64(0x0001000000000000)) == 0) {
            frac_hi = (frac_hi << 1) | (frac_lo >> 63);
            frac_lo <<= 1;
            exp--;
        }
        frac_hi &= UVAL64(0x0000ffffffffffff);
    }

    int new_exp = exp + n;
    if (new_exp >= FP_QUAD_EXP_MAX)
        return fp_quad_pack(sgn | ((uae_u64)FP_QUAD_EXP_MAX << 48), 0);
    if (new_exp >= 1)
        return fp_quad_pack(sgn | ((uae_u64)new_exp << 48) | frac_hi, frac_lo);

    // Subnormal or underflow
    int shift = 1 - new_exp;
    if (shift >= 113)
        return fp_quad_pack(sgn, 0);
    frac_hi |= UVAL64(0x0001000000000000);
    if (shift >= 64) {
        frac_lo = frac_hi >> (shift - 64);
        frac_hi = 0;
    } else {
        frac_lo = (frac_lo >> shift) | (frac_hi << (64 - shift));
        frac_hi >>= shift;
    }
    return fp_quad_pack(sgn | frac_hi, frac_lo);
}

PRIVATE inline fpu_register FFPU fp_sqrt(fpu_register x)
{
    if (isnan(x) || iszero(x))
        return x;
    if (isneg(x)) {
        fpu_register nan_v;
        make_nan(nan_v);
        return nan_v;
    }
    if (isinf(x))
        return x;
    // Scale exponent into double range, seed with hardware/double sqrt, refine with Newton-Raphson
    fp_quad_bits b = fp_quad_unpack(x);
    int exp = (int)((b.hi >> 48) & 0x7fff) - FP_QUAD_EXP_BIAS;
    int half_exp = (exp & ~1) / 2;
    fpu_register scaled = fp_ldexp(x, -2 * half_exp);
    fpu_register y = (fpu_register)sqrt((double)scaled);
    if (y > 0.0L) {
        y = 0.5L * (y + scaled / y);
        y = 0.5L * (y + scaled / y);
    }
    return fp_ldexp(y, half_exp);
}

#define fp_log(x)       ((fpu_register)log((double)(x)))
#define fp_log10(x)     ((fpu_register)log10((double)(x)))
#define fp_exp(x)       ((fpu_register)exp((double)(x)))
#define fp_pow(x, y)    ((fpu_register)pow((double)(x), (double)(y)))
#define fp_sin(x)       ((fpu_register)sin((double)(x)))
#define fp_cos(x)       ((fpu_register)cos((double)(x)))
#define fp_tan(x)       ((fpu_register)tan((double)(x)))
#define fp_sinh(x)      ((fpu_register)sinh((double)(x)))
#define fp_cosh(x)      ((fpu_register)cosh((double)(x)))
#define fp_tanh(x)      ((fpu_register)tanh((double)(x)))
#define fp_asin(x)      ((fpu_register)asin((double)(x)))
#define fp_acos(x)      ((fpu_register)acos((double)(x)))
#define fp_atan(x)      ((fpu_register)atan((double)(x)))
#define fp_asinh(x)     ((fpu_register)asinh((double)(x)))
#define fp_acosh(x)     ((fpu_register)acosh((double)(x)))
#define fp_atanh(x)     ((fpu_register)atanh((double)(x)))

/* Rounding functions */
#define fp_round_to_minus_infinity(x) fp_floor(x)
#define fp_round_to_plus_infinity(x)  fp_ceil(x)
#define fp_round_to_zero(x)           fp_trunc(x)

#else /* !USE_QUAD_DOUBLE */

PRIVATE inline void FFPU make_nan(fpu_register & r)
{
    fp_declare_init_shape(sxp, r, double);
    sxp->ieee.exponent  = FP_DOUBLE_EXP_MAX;
    sxp->ieee.mantissa0 = 0xfffff;
    sxp->ieee.mantissa1 = 0xffffffff;
}

PRIVATE inline void FFPU make_zero_positive(fpu_register & r)
{
    r = +0.0;
}

PRIVATE inline void FFPU make_zero_negative(fpu_register & r)
{
    r = -0.0;
}

PRIVATE inline void FFPU make_inf_positive(fpu_register & r)
{
    fp_declare_init_shape(sxp, r, double);
    sxp->ieee_nan.exponent  = FP_DOUBLE_EXP_MAX;
    sxp->ieee_nan.negative  = 0;
    sxp->ieee_nan.mantissa0 = 0;
    sxp->ieee_nan.mantissa1 = 0;
}

PRIVATE inline void FFPU make_inf_negative(fpu_register & r)
{
    fp_declare_init_shape(sxp, r, double);
    sxp->ieee_nan.exponent  = FP_DOUBLE_EXP_MAX;
    sxp->ieee_nan.negative  = 1;
    sxp->ieee_nan.mantissa0 = 0;
    sxp->ieee_nan.mantissa1 = 0;
}

PRIVATE inline fpu_register FFPU fast_fgetexp(fpu_register const & r)
{
    fp_declare_init_shape(sxp, r, double);
    return (sxp->ieee.exponent - FP_DOUBLE_EXP_BIAS);
}

// Normalize to range 1..2
PRIVATE inline void FFPU fast_remove_exponent(fpu_register & r)
{
    fp_declare_init_shape(sxp, r, double);
    sxp->ieee.exponent = FP_DOUBLE_EXP_BIAS;
}

// The sign of the quotient is the exclusive-OR of the sign bits
PRIVATE inline uae_u32 FFPU get_quotient_sign(fpu_register const & ra, fpu_register const & rb)
{
    fp_declare_init_shape(sap, ra, double);
    fp_declare_init_shape(sbp, rb, double);
    return ((sap->ieee.negative ^ sbp->ieee.negative) ? FPSR_QUOTIENT_SIGN : 0);
}

/* -------------------------------------------------------------------------- */
/* --- Math functions - use standard C library                            --- */
/* -------------------------------------------------------------------------- */

#define fp_log      log
#define fp_log10    log10
#define fp_exp      exp
#define fp_pow      pow
#define fp_fabs     fabs
#define fp_sqrt     sqrt
#define fp_sin      sin
#define fp_cos      cos
#define fp_tan      tan
#define fp_sinh     sinh
#define fp_cosh     cosh
#define fp_tanh     tanh
#define fp_asin     asin
#define fp_acos     acos
#define fp_atan     atan
#define fp_asinh    asinh
#define fp_acosh    acosh
#define fp_atanh    atanh
#define fp_floor    floor
#define fp_ceil     ceil
#define fp_ldexp    ldexp

/* Rounding functions */
#define fp_round_to_minus_infinity(x) fp_floor(x)
#define fp_round_to_plus_infinity(x)  fp_ceil(x)
#define fp_round_to_zero(x)           trunc(x)
#define fp_round_to_nearest(x)        round(x)

#endif /* USE_QUAD_DOUBLE */

#endif /* FPU_MATHLIB_H */
