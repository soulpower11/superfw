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
#include "util.h"
#include "ezomega_regs.h"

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

// The cart's clock. Reading fails if there's no valid date and time.
bool ez_clock_read(t_dec_date *d);
const char *ez_clock_set(const t_dec_date *d);
bool ez_clock_peek(bool used_by_game, t_dec_date *d);     // For the in-game menu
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
typedef struct {
  uint32_t romsize;                    // ROM size, including the trampoline and cheats
  uint32_t trampoff;                   // Trampoline, zero if there's no menu
  uint32_t cheatoff, cheatsize;        // Cheats (zero if there are none), might not fit completely
} t_nor_layout;
bool ez_nor_foreign();                   // NOR contains games written by EZ-Flash's kernel
bool ez_nor_wipe();
// Copies some PSRAM contents to NOR, does nothing if it's already there.
bool ez_nor_update(uint32_t addr, uint32_t psram_offset, uint32_t size);
unsigned ez_nor_write_game(
  const char *fn, uint32_t fs, const t_rom_header *hdr, const t_patch *ptch,
  bool rtc_patches, const t_nor_layout *layout, const uint32_t *cheats,
  unsigned startblk, unsigned numblks, uint8_t *attrs, progress_fn progress);
// Makes a backup of the kernel, returns its file name (64 byte buffer)
bool ez_backup_kernel(char *kernelfn, progress_fn progress);
unsigned ez_launch_nor(
  const char *fn, bool ingame_menu, unsigned cheats_size,
  const uint8_t *gcode, unsigned startblk, unsigned numblks, int save_type, bool manual_save,
  const char *savefn, t_sram_load_policy loadp, t_sram_save_policy savep,
  const t_rtc_info *rtcinfo);

// Appends some information to the log file
void ez_log(const char *fn, const char *info);

// Loads the cheats for a game, supports EZ-Flash's cheat library. Returns its size (or negative)
int ez_find_cheats(const char *fn, const char *gcode, uint8_t version, char *path, unsigned pathsize, uint8_t *buffer, unsigned maxsize);
// Drops some cheats (the last ones) until they fit, returns the new size.
unsigned ez_trim_cheats(uint8_t *buffer, unsigned size, unsigned maxcnt, bool (*fits)(unsigned size));
// Cheats for NOR games, they must be written along with them. The output buffer is optional.
unsigned ez_norcheats_build(const uint8_t *cheats, unsigned size, uint32_t *out, unsigned maxsize);
unsigned ez_norcheats_match(uint8_t *cheats, unsigned size, const uint32_t *block, unsigned blocksize);
extern const uint32_t ez_norcheats[], ez_norcheats_size;
void ez_clear_active_cheats();
int ez_read_cheats(uint8_t *buffer, unsigned maxsize, const char *fn);

// Reduced version of the font pack, for the in-game menu.
unsigned ez_small_font_size();
void ez_write_small_font(uint32_t offset, const uint8_t *cheats, unsigned cheats_size);

// Finds some space (in PSRAM) for the in-game menu, returns false if it won't fit.
// If the game cannot see the menu, it uses a trampoline and also returns its ROM offset.
// blankoff is some unused area of the ROM (see ez_rom_blankspace)
bool ez_find_igm_space(
  const uint8_t *gcode, uint32_t fs, const t_patch *ptch, unsigned cheats_size, uint32_t blankoff,
  uint32_t *offset, uint32_t *size, uint32_t *trampoff);
// Same for NOR games: finds some space for the trampoline, might make the game bigger.
bool ez_find_nor_igm_space(
  const char *fn, const uint8_t *gcode, uint32_t fs, const t_patch *ptch, uint32_t blankoff,
  unsigned cheatsize, t_nor_layout *layout);
uint32_t ez_rom_blankspace(const char *fn, uint32_t fs);
// Looks for unused space in the whole ROM. It's slow, but the result is cached.
uint32_t ez_scan_blankspace(const char *fn, uint32_t fs, const t_rom_header *hdr, void (*progress)(unsigned, unsigned));

// Save type to use (EnumSavetype) instead of guessing it, negative to disable.
extern int8_t ez_forced_savetype;

// In-game menu trampoline (ezomega_trampoline.S)
extern const uint32_t ez_trampoline[], ez_trampoline_size, ez_swap_code[];

// These only return on error.
unsigned ez_launch_gba(
  const char *fn, uint32_t fs, const t_rom_header *hdr, const t_patch *ptch,
  const char *savefn, t_sram_load_policy loadp, t_sram_save_policy savep,
  const t_rtc_info *rtcinfo,                   // Emulates the RTC if not NULL
  bool ingame_menu, uint32_t blankoff, unsigned cheats_size,
  progress_fn progress);
unsigned ez_launch_emu(
  const char *fn, uint32_t fs, const t_emu_loader *ldinfo,
  const char *savefn, progress_fn progress);

// Boot diagnostics
extern bool boot_safemode;
void boot_stage(const char *msg);

#endif

