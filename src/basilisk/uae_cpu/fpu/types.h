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

/* MC68881/68040 80-bit extended has a 64-bit significand and 15-bit exponent.
 * Using 64-bit double (53-bit significand) breaks Apple Q650.ROM _FP68K
 * extended80 -> comp64 (x + 2^63, clear bit 63), rounding every integer < 1024
 * to 0 (which pins all Mac OS 8.1 Platinum scrollbar thumbs to the top).
 * Using 128-bit software long double on rv32 links ~17 KB of slow libgcc
 * __addtf3/__multf3/__divtf3 routines from XIP flash.
 *
 * Instead we use a native 80-bit extended integer representation (fp80) that
 * preserves the full 64-bit significand and 15-bit exponent losslessly with
 * zero-repack 80-bit load/store and zero libgcc quad soft-float calls.
 */

#undef USE_LONG_DOUBLE
#undef USE_QUAD_DOUBLE
#define USE_FP80 1

/* FPU_IEEE is defined in platformio.ini build flags */
#if defined(FPU_IEEE)

#include "fpu/fp80.h"

/* 4-byte floats */
typedef float uae_f32;

/* 8-byte floats */
typedef double uae_f64;

/* Native 80-bit extended register (64-bit significand + 15-bit exponent) */
typedef fp80 fpu_register;

/* All floating-point types */
typedef fpu_register fpu_extended;
typedef uae_f64      fpu_double;
typedef uae_f32      fpu_single;

#endif /* FPU_IEEE */

#endif /* FPU_TYPES_H */
