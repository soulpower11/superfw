/*
 * Copyright (C) 2024 David Guillen Fandos <david@davidgf.net>
 *
 * This program is free software: you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation, either version 3 of the
 * License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.	 See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see
 * <http://www.gnu.org/licenses/>.
 */

#ifndef _EZOMEGA_H_
#define _EZOMEGA_H_

#include <stdint.h>
#include <stdbool.h>
#include "common.h"
#include "emu.h"
#include "patchengine.h"

// EZ-Flash Omega cart paging. Register semantics taken from EZ-Flash's own
// (Apache-2.0) omega-kernel sources.
//
//  Kernel page (0x8002): 0x08000000 kernel NOR, 0x08800000 8MiB PSRAM window,
//                        0x09000000 game NOR window.
//  Game page (0x200):    0x08000000 the whole 32MiB PSRAM, read-only! Writes need
//                        the kernel page, so switching must be done from RAM.

#define EZ_PAGE_KERNEL       0x8002
#define EZ_PAGE_PSRAM        0x0200
#define EZ_PSRAM_WINDOW      0x08800000
#define EZ_PSRAM_WINSIZE     0x00800000

void ez_set_rompage(uint16_t page);
void ez_set_psram_window(unsigned winnum);     // 8MiB steps: 0 to 3
void ez_set_sdcontrol(uint16_t ctrl);
uint16_t ez_fpga_version();
void ez_set_rampage(uint16_t page);            // Save memory, 4KiB steps
void ez_set_autosave(uint16_t mode);
void ez_set_rtc(uint16_t enabled);
void ez_send_table(const uint32_t *table);     // 1KiB table, see ezomega_loader.c
bool ez_send_table_and_load(const uint32_t *table, uint32_t size, progress_fn progress);  // Loads the ROM too

// Writes data to any PSRAM offset. Buffer and size must be 16 bit aligned.
void ez_psram_write(uint32_t offset, const void *src, unsigned size);

// Checks the clock and its battery, returns a message for the user.
const char *ez_clock_check();

// Patches for some games that need Omega specific patches. Patches are calculated using
// the ROM (its first 8MiB) and then applied to any part of it.
#define EZSPECIAL_MANUALSAVE   0x1       // The game decides when to write to the SD card
#define EZSPECIAL_MIRROR       0x2       // Expects the ROM to be mirrored
unsigned ez_special_prepare(const void *rom, uint32_t fs, const uint8_t *gcode, const t_patch *ptch);
void ez_special_apply(void *buffer, uint32_t baseaddr, uint32_t size);
uint32_t ez_effective_romsize(const uint8_t *gcode, uint32_t fs);   // Includes the patches

// NOR games
bool ez_nor_foreign();                   // NOR contains games written by EZ-Flash's kernel
bool ez_nor_wipe();
unsigned ez_nor_write_game(
  const char *fn, uint32_t fs, const t_rom_header *hdr, const t_patch *ptch,
  bool rtc_patches, unsigned startblk, unsigned numblks, uint8_t *attrs, progress_fn progress);
// Makes a backup of the kernel, returns its file name (64 byte buffer)
bool ez_backup_kernel(char *kernelfn, progress_fn progress);
unsigned ez_launch_nor(
  const uint8_t *gcode, unsigned startblk, unsigned numblks, int save_type, bool manual_save,
  const char *savefn, t_sram_load_policy loadp, t_sram_save_policy savep,
  const t_rtc_info *rtcinfo);

// Reduced version of the font pack, for the in-game menu.
unsigned ez_small_font_size();
void ez_write_small_font(uint32_t offset, const uint8_t *cheats, unsigned cheats_size);

// Finds some space (in PSRAM) for the in-game menu, returns false if it won't fit.
bool ez_find_igm_space(const uint8_t *gcode, uint32_t fs, const t_patch *ptch, unsigned cheats_size, uint32_t *offset, uint32_t *size);

// These only return on error.
unsigned ez_launch_gba(
  const char *fn, uint32_t fs, const t_rom_header *hdr, const t_patch *ptch,
  const char *savefn, t_sram_load_policy loadp, t_sram_save_policy savep,
  const t_rtc_info *rtcinfo,                   // Emulates the RTC if not NULL
  bool ingame_menu, unsigned cheats_size,
  progress_fn progress);
unsigned ez_launch_emu(
  const char *fn, uint32_t fs, const t_emu_loader *ldinfo,
  const char *savefn, progress_fn progress);

// Boot diagnostics
extern bool boot_safemode;
void boot_stage(const char *msg);

#endif

