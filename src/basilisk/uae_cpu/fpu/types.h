/*
 *  fpu/types.h - basic types for FPU registers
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

#ifndef FPU_TYPES_H
#define FPU_TYPES_H

#include "sysdeps.h"

/* ESP32-P4 (RISC-V rv32) configuration:
 * - sizeof(float) = 4 bytes
 * - sizeof(double) = 8 bytes
 * - sizeof(long double) = 16 bytes (IEEE-754 binary128, 113-bit significand, 15-bit exponent)
 *
 * MC68881/68040 80-bit extended has a 64-bit significand and 15-bit exponent.
 * Using 64-bit double (53-bit significand) breaks Apple Q650.ROM _FP68K
 * extended80 -> comp64 (x + 2^63, clear bit 63), rounding every integer < 1024
 * to 0 (which pins all Mac OS 8.1 Platinum scrollbar thumbs to the top).
 * Using native IEEE binary128 long double preserves full 64-bit significand
 * and full 15-bit exponent range losslessly.
 */

#undef USE_LONG_DOUBLE
#undef USE_QUAD_DOUBLE
#if defined(__SIZEOF_LONG_DOUBLE__) && (__SIZEOF_LONG_DOUBLE__ == 16) && \
    defined(__LDBL_MANT_DIG__) && (__LDBL_MANT_DIG__ == 113)
#define USE_QUAD_DOUBLE 1
#endif

/* FPU_IEEE is defined in platformio.ini build flags */
#if defined(FPU_IEEE)

/* 4-byte floats */
typedef float uae_f32;

/* 8-byte floats */
typedef double uae_f64;

#if defined(USE_QUAD_DOUBLE)
/* 16-byte IEEE-754 binary128 floats (full 64-bit extended significand + 15-bit exponent) */
typedef long double uae_f128;
typedef uae_f128 fpu_register;
#else
/* Fallback to double precision on targets without 128-bit long double */
typedef uae_f64 fpu_register;
#endif

/* All floating-point types */
typedef fpu_register fpu_extended;
typedef uae_f64      fpu_double;
typedef uae_f32      fpu_single;

#endif /* FPU_IEEE */

#endif /* FPU_TYPES_H */
