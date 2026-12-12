/*
 *  basilisk_glue.cpp - Glue UAE CPU to Basilisk II CPU engine interface
 *
 *  Basilisk II (C) 1997-2008 Christian Bauer
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program; if not, write to the Free Software
 *  Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 */

#include "sysdeps.h"

#ifdef ARDUINO
#include <esp_heap_caps.h>
#endif

#include "cpu_emulation.h"
#include "main.h"
#include "prefs.h"
#include "emul_op.h"
#include "rom_patches.h"
#include "timer.h"
#include "m68k.h"
#include "memory.h"
#include "readcpu.h"
#include "newcpu.h"
#include "compiler/compemu.h"


// RAM, ROM and frame-buffer layout. The ones read by the memory fast paths
// and slow-path thunks live in .sdata, so the linker turns each access into
// a single gp-relative load.
DRAM_ATTR uint32 RAMBaseMac = 0;	// RAM base (Mac address space) gb-- initializer is important
SDATA_ATTR("cpu_ram_base") uint8 *RAMBaseHost;		// RAM base (host address space)
SDATA_ATTR("cpu_ram_size") uint32 RAMSize;			// Size of RAM
SDATA_ATTR("cpu_rom_base_mac") uint32 ROMBaseMac;		// ROM base (Mac address space)
SDATA_ATTR("cpu_rom_base") uint8 *ROMBaseHost;		// ROM base (host address space)
SDATA_ATTR("cpu_rom_size") uint32 ROMSize;			// Size of ROM

#if !REAL_ADDRESSING
// Mac frame buffer
SDATA_ATTR("cpu_frame_base") uint8 *MacFrameBaseHost;	// Frame buffer base (host address space)
SDATA_ATTR("cpu_frame_size") uint32 MacFrameSize;		// Size of frame buffer
SDATA_ATTR("cpu_frame_layout") int MacFrameLayout;		// Frame buffer layout
#endif

#if DIRECT_ADDRESSING
uintptr MEMBaseDiff;		// Global offset between a Mac address and its Host equivalent
#endif

#if USE_JIT
bool UseJIT = false;
#endif

// From newcpu.cpp
extern bool quit_program;

#ifndef CPU_FORCE_PSRAM_DISPATCH
#define CPU_FORCE_PSRAM_DISPATCH 0
#endif

/*
 *  Pre-allocate hot CPU data structures while internal SRAM is still contiguous.
 *  Safe to call multiple times.
 */
bool PreallocateCPUHotData(void)
{
	#ifdef ARDUINO
		// Allocate 256KB opcode table early.
		if (cpufunctbl == NULL) {
			constexpr size_t kTableBytes = 65536 * sizeof(cpuop_func *);
			// Keep at least 192KB of internal SRAM free for FreeRTOS stacks,
			// USB Host, Wi-Fi/SDIO, and SDMMC DMA bounce buffers; otherwise
			// sdmmc_read_sectors fails with ESP_ERR_NO_MEM (0x101) under load.
			constexpr size_t kMinInternalSramReserve = 192 * 1024;
			size_t free_before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
			size_t largest_block = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
			write_log("cpufunctbl prealloc: need 256KB, internal SRAM has %d bytes free (largest: %d)\n",
			          free_before, largest_block);

			const bool allow_internal = !CPU_FORCE_PSRAM_DISPATCH &&
			                            free_before >= kTableBytes + kMinInternalSramReserve &&
			                            largest_block >= kTableBytes;
			if (allow_internal) {
				cpufunctbl = (cpuop_func **)heap_caps_malloc(
					kTableBytes,
					MALLOC_CAP_INTERNAL | MALLOC_CAP_32BIT
				);
				if (cpufunctbl != NULL) {
					cpufunctbl_in_spiram = false;
					write_log("Preallocated cpufunctbl (256KB) in internal 32-bit memory - FAST DISPATCH\n");
					return true;
				}

				cpufunctbl = (cpuop_func **)heap_caps_malloc(
					kTableBytes,
					MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT
				);
				if (cpufunctbl != NULL) {
					cpufunctbl_in_spiram = false;
					write_log("Preallocated cpufunctbl (256KB) in internal SRAM (8-bit) - FAST DISPATCH\n");
					return true;
				}
			}

			cpufunctbl = (cpuop_func **)heap_caps_malloc(
				kTableBytes,
				MALLOC_CAP_SPIRAM
			);
			if (cpufunctbl == NULL) {
				write_log("ERROR: Failed to preallocate cpufunctbl!\n");
				return false;
			}
			cpufunctbl_in_spiram = true;
			if (CPU_FORCE_PSRAM_DISPATCH) {
				write_log("Preallocated cpufunctbl (256KB) in PSRAM (forced)\n");
			} else if (!allow_internal) {
				write_log("Preallocated cpufunctbl (256KB) in PSRAM (preserving internal DMA SRAM)\n");
			} else {
				write_log("Preallocated cpufunctbl (256KB) in PSRAM (fallback)\n");
			}
		}
	#endif
	return true;
}


/*
 *  Initialize 680x0 emulation, CheckROM() must have been called first
 */

bool Init680x0(void)
{
	if (!PreallocateCPUHotData())
		return false;

#if REAL_ADDRESSING
	// Mac address space = host address space
	RAMBaseMac = (uintptr)RAMBaseHost;
	ROMBaseMac = (uintptr)ROMBaseHost;
#elif DIRECT_ADDRESSING
	// Mac address space = host address space minus constant offset (MEMBaseDiff)
	// NOTE: MEMBaseDiff is set up in main_unix.cpp/main()
	RAMBaseMac = 0;
	ROMBaseMac = Host2MacAddr(ROMBaseHost);
#else
	// Initialize UAE memory banks
	RAMBaseMac = 0;
	switch (ROMVersion) {
		case ROM_VERSION_64K:
		case ROM_VERSION_PLUS:
		case ROM_VERSION_CLASSIC:
			ROMBaseMac = 0x00400000;
			break;
		case ROM_VERSION_II:
			ROMBaseMac = 0x00a00000;
			break;
		case ROM_VERSION_32:
			ROMBaseMac = 0x40800000;
			break;
		default:
			return false;
	}
	memory_init();
#endif

	init_m68k();
#if USE_JIT
	UseJIT = compiler_use_jit();
	if (UseJIT)
	    compiler_init();
#endif
	return true;
}


/*
 *  Deinitialize 680x0 emulation
 */

void Exit680x0(void)
{
#if USE_JIT
    if (UseJIT)
	compiler_exit();
#endif
	exit_m68k();
}


/*
 *  Initialize memory mapping of frame buffer (called upon video mode change)
 */

void InitFrameBufferMapping(void)
{
#if !REAL_ADDRESSING && !DIRECT_ADDRESSING
	memory_init();
#endif
}

/*
 *  Reset and start 680x0 emulation (doesn't return)
 */

void Start680x0(void)
{
	m68k_reset();
#if USE_JIT
    if (UseJIT)
	m68k_compile_execute();
    else
#endif
	m68k_execute();
}


/*
 *  Trigger interrupt
 */

void TriggerInterrupt(void)
{
	// Fast path: only perform wake-up work on the 0->1 transition.
	// Repeated interrupt signals while DOINT is already pending are coalesced.
	spcflags_t prev = __atomic_fetch_or(&regs.spcflags, SPCFLAG_DOINT, __ATOMIC_RELAXED);
	if ((prev & SPCFLAG_DOINT) == 0) {
		idle_resume();
	}
}

void TriggerNMI(void)
{
	//!! not implemented yet
}


/*
 *  Get 68k interrupt level
 */

int intlev(void)
{
	return InterruptFlags ? 1 : 0;
}


/*
 *  Execute MacOS 68k trap
 *  r->a[7] and r->sr are unused!
 */

void Execute68kTrap(uint16 trap, struct M68kRegisters *r)
{
	int i;

	// Save old PC
	uaecptr oldpc = m68k_getpc();

	// Set registers
	for (i=0; i<8; i++)
		m68k_dreg(regs, i) = r->d[i];
	for (i=0; i<7; i++)
		m68k_areg(regs, i) = r->a[i];

	// Push trap and EXEC_RETURN on stack
	m68k_areg(regs, 7) -= 2;
	put_word(m68k_areg(regs, 7), M68K_EXEC_RETURN);
	m68k_areg(regs, 7) -= 2;
	put_word(m68k_areg(regs, 7), trap);

	// Execute trap
	m68k_setpc(m68k_areg(regs, 7));
	fill_prefetch_0();
	quit_program = false;
	m68k_execute();

	// Clean up stack
	m68k_areg(regs, 7) += 4;

	// Restore old PC
	m68k_setpc(oldpc);
	fill_prefetch_0();

	// Get registers
	for (i=0; i<8; i++)
		r->d[i] = m68k_dreg(regs, i);
	for (i=0; i<7; i++)
		r->a[i] = m68k_areg(regs, i);
	quit_program = false;
}


/*
 *  Execute 68k subroutine
 *  The executed routine must reside in UAE memory!
 *  r->a[7] and r->sr are unused!
 */

void Execute68k(uint32 addr, struct M68kRegisters *r)
{
	int i;

	// Save old PC
	uaecptr oldpc = m68k_getpc();

	// Set registers
	for (i=0; i<8; i++)
		m68k_dreg(regs, i) = r->d[i];
	for (i=0; i<7; i++)
		m68k_areg(regs, i) = r->a[i];

	// Push EXEC_RETURN and faked return address (points to EXEC_RETURN) on stack
	m68k_areg(regs, 7) -= 2;
	put_word(m68k_areg(regs, 7), M68K_EXEC_RETURN);
	m68k_areg(regs, 7) -= 4;
	put_long(m68k_areg(regs, 7), m68k_areg(regs, 7) + 4);

	// Execute routine
	m68k_setpc(addr);
	fill_prefetch_0();
	quit_program = false;
	m68k_execute();

	// Clean up stack
	m68k_areg(regs, 7) += 2;

	// Restore old PC
	m68k_setpc(oldpc);
	fill_prefetch_0();

	// Get registers
	for (i=0; i<8; i++)
		r->d[i] = m68k_dreg(regs, i);
	for (i=0; i<7; i++)
		r->a[i] = m68k_areg(regs, i);
	quit_program = false;
}
