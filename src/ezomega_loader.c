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

// Game launching for the EZ-Flash Omega. Follows what EZ-Flash's own kernel does
// (omega-kernel, Apache-2.0): the cart emulates the save chips and mirrors save
// memory to the SD card. For that it needs to know the sectors of the .sav file.

#include <string.h>

#include "gbahw.h"
#include "compiler.h"
#include "common.h"
#include "config.h"
#include "ezomega.h"
#include "ezomega_saves.h"
#include "flash.h"
#include "ingame.h"
#include "flash_mgr.h"
#include "fonts/font_render.h"
#include "save.h"
#include "settings.h"
#include "util.h"
#include "crc.h"
#include "nanoprintf.h"
#include "fatfs/ff.h"

#pragma GCC optimize ("Os")

#define NORETURN             __attribute__((noreturn))

// These buffers live in the stack (just ~20KiB), so do not inline functions that use them.
#define LOAD_BS              (8*1024)
#define ING_PALETTE_BASE     240             // Same as in loader.c
#define NOSAVE_FILEPATH      "/.superfw/nosave.tmp"
#define IGM_FILEPATH         "/.superfw/igm.tmp"
#define LOG_FILEPATH         "/.superfw/omega.log"
#define LOG_MAXSIZE          (16*1024)

// Save modes, as understood by the cart.
#define EZSAVE_NONE          0x00
#define EZSAVE_EMU           0x10     // 64KiB SRAM (emulators, homebrew)
#define EZSAVE_SRAM          0x11
#define EZSAVE_EEPROM4K      0x21
#define EZSAVE_EEPROM64K     0x22
#define EZSAVE_EEPROM64K_BIG 0x23     // For big ROMs, EEPROM at 0x0DFFFFxx
#define EZSAVE_FLASH1M       0x31
#define EZSAVE_FLASH512K     0x32

// Table layout, in words.
#define EZTBL_WORDS          256
#define EZTBL_ROMSIZE        (0x1F0 / 4)
#define EZTBL_COPYMODE       (0x1F4 / 4)
#define EZTBL_CLUSTERSIZE    (0x1F8 / 4)
#define EZTBL_SAVEINFO       (0x1FC / 4)
#define EZTBL_SAVEMAP        (0x200 / 4)

extern FATFS sdfs;

static bool verify_rom(FIL *fd, uint32_t start, uint32_t end, uint32_t offset);

static unsigned savemode_size(uint8_t mode) {
  switch (mode) {
  case EZSAVE_NONE:          return 0;
  case EZSAVE_SRAM:          return 32*1024;
  case EZSAVE_EEPROM4K:      return 512;
  case EZSAVE_EEPROM64K:
  case EZSAVE_EEPROM64K_BIG: return 8*1024;
  case EZSAVE_FLASH1M:       return 128*1024;
  default:                   return 64*1024;
  }
}

int8_t ez_forced_savetype = -1;

static uint8_t get_savemode(unsigned type, uint32_t fs) {
  const bool big = fs > 0x1200000;
  switch (type) {
  case SaveTypeSRAM:       return EZSAVE_SRAM;
  case SaveTypeFlash512K:  return EZSAVE_FLASH512K;
  case SaveTypeFlash1024K: return EZSAVE_FLASH1M;
  case SaveTypeEEPROM4K:   return big ? EZSAVE_EEPROM64K_BIG : EZSAVE_EEPROM4K;
  case SaveTypeEEPROM64K:  return big ? EZSAVE_EEPROM64K_BIG : EZSAVE_EEPROM64K;
  default:                 return EZSAVE_EMU;
  };
}

static uint8_t guess_savemode(const uint8_t *gcode, uint32_t fs, const t_patch *ptch) {
  if (ez_forced_savetype >= 0)
    return ez_forced_savetype == SaveTypeNone ? EZSAVE_NONE : get_savemode(ez_forced_savetype, fs);

  const uint32_t code = gcode[0] | (gcode[1] << 8) | (gcode[2] << 16) | (gcode[3] << 24);

  // The vendor table is the best source. Our patches do not need to be precise
  // about EEPROM sizes, but the cart does.
  const uint32_t *codes = ez_savemode_codes;
  for (unsigned g = 0; g < ARRAY_SIZE(ez_savemode_groups); g++)
    for (unsigned i = 0; i < ez_savemode_groups[g].count; i++)
      if (*codes++ == code)
        return ez_savemode_groups[g].mode;

  if (!ptch)
    return EZSAVE_EMU;
  return get_savemode(ptch->save_mode == SaveTypeEEPROM4K ? SaveTypeEEPROM64K : ptch->save_mode, fs);
}

// Ensures that the save file exists, has the right size and is contiguous.
// Returns its first sector (zero on error) and loads it into save memory.
NOINLINE
static LBA_t prepare_save(const char *savefn, unsigned size, bool reset, bool nosave) {
  const bool exists = check_file_exists(savefn);
  const char *src = (exists && !reset) ? savefn : NULL;
  const char *final = nosave ? NOSAVE_FILEPATH : savefn;
  LBA_t lba = 0;

  if (nosave) {
    // Let the cart write to some temp file, so the actual save is untouched.
    if (!copy_save_contiguous_file(src, NOSAVE_FILEPATH, size))
      return 0;
  }
  else {
    FILINFO info;
    const bool usable = src && !backup_sram_default &&
                        FR_OK == f_stat(savefn, &info) && info.fsize == size &&
                        file_is_contiguous(savefn, NULL);
    if (!usable) {
      // Create a new file and rotate the existing one (always preserve it).
      char tmpfn[MAX_FN_LEN];
      strcpy(tmpfn, savefn);
      replace_extension(tmpfn, ".tmp.sav");
      if (!copy_save_contiguous_file(src, tmpfn, size))
        return 0;
      strcpy(tmpfn, savefn);
      replace_extension(tmpfn, "");
      rotate_savefile(tmpfn, exists ? MAX(1, backup_sram_default) : backup_sram_default);
    }
  }

  // Never give the cart any sector unless we are positive that it is correct.
  FILINFO info;
  if (FR_OK != f_stat(final, &info) || info.fsize != size)
    return 0;
  if (!file_is_contiguous(final, &lba) || !load_save_sram(final))
    return 0;

  return lba;
}

// Sets up save memory and fills the table that tells the cart where to store it.
NOINLINE
static bool setup_save(
  uint32_t *table, uint8_t mode, uint32_t romsize, const char *savefn,
  t_sram_load_policy loadp, t_sram_save_policy savep
) {
  const unsigned size = savemode_size(mode);

  f_mkdir(SUPERFW_DIR);
  memset(table, 0, EZTBL_WORDS * sizeof(uint32_t));
  table[2] = 0xFFFFFFFF;                // Empty ROM map: we load it ourselves.

  if (size) {
    LBA_t lba = prepare_save(savefn, size, loadp == SaveLoadReset, savep == SaveDisable);
    ez_set_rampage(0);
    if (!lba)
      return false;

    // List of (file sector, card sector) pairs. Only one, it is contiguous.
    table[EZTBL_SAVEMAP + 0] = 0;
    table[EZTBL_SAVEMAP + 1] = lba;
    table[EZTBL_SAVEMAP + 2] = 0xFFFFFFFF;
    table[EZTBL_SAVEMAP + 3] = 0;
  }

  table[EZTBL_ROMSIZE]     = romsize;
  table[EZTBL_COPYMODE]    = 2;         // Do not load the ROM
  table[EZTBL_CLUSTERSIZE] = sdfs.csize;
  table[EZTBL_SAVEINFO]    = (mode << 24) | size;
  return true;
}

static bool uses_upper_eeprom(uint8_t mode) {
  return mode == EZSAVE_EEPROM4K || mode == EZSAVE_EEPROM64K;
}

// Checks whether a KiB of a file is just padding, returns the padding value (or -1).
NOINLINE
static int blank_value(FIL *fd, uint32_t off) {
  UINT rdbytes;
  uint32_t tmp[1024 / 4];
  if (FR_OK != f_lseek(fd, off) || FR_OK != f_read(fd, tmp, sizeof(tmp), &rdbytes) || rdbytes != sizeof(tmp))
    return -1;
  for (unsigned i = 0; i < ARRAY_SIZE(tmp); i++)
    if (tmp[i] != tmp[0])
      return -1;
  return !tmp[0] ? 0 : tmp[0] == 0xFFFFFFFF ? 0xFF : -1;
}

// Finds some padding (EZ_TRAMP_SPACE bytes) close to the end of the ROM, returns zero if
// there is none. If it's not at the very end it must be bigger, it could be some data.
uint32_t ez_rom_blankspace(const char *fn, uint32_t fs) {
  #define TAIL_SCAN_SIZE    (128*1024)
  #define MIN_BLANK_KB      4
  FIL fd;
  if (fs < TAIL_SCAN_SIZE || (fs & 1023) || FR_OK != f_open(&fd, fn, FA_READ))
    return 0;

  uint32_t ret = 0;
  if (blank_value(&fd, fs - 1024) >= 0)
    ret = fs - EZ_TRAMP_SPACE;
  else {
    int prev = -1;
    unsigned count = 0;
    for (uint32_t off = fs - TAIL_SCAN_SIZE; off < fs - 1024; off += 1024) {
      const int value = blank_value(&fd, off);
      count = value < 0 ? 0 : value == prev ? count + 1 : 1;
      prev = value;
      if (count >= MIN_BLANK_KB)
        ret = off - 1024;              // There is padding before and after it
    }
  }
  f_close(&fd);
  return ret;
}

// Remembers the results of the scan below.
#define SPACE_FILEPATH     SUPERFW_DIR "/omega-space.bin"
typedef struct {
  uint32_t gcode, size, hash;
  uint32_t offset;
} t_space_entry;

// Checks the first sector of every 4KiB to find candidates (that is, 8KiB areas or bigger).
NOINLINE
uint32_t ez_scan_blankspace(const char *fn, uint32_t fs, const t_rom_header *hdr, void (*progress)(unsigned, unsigned)) {
  #define PROBE_SIZE    (4*1024)
  FIL fd;
  UINT cnt;
  t_space_entry e, r;
  memset(&e, 0, sizeof(e));
  memcpy(&e.gcode, hdr->gcode, 4);
  e.size = fs;
  e.hash = ds_crc16((uint8_t*)hdr, sizeof(*hdr)) | (hdr->version << 16);
  if (FR_OK == f_open(&fd, SPACE_FILEPATH, FA_READ)) {
    bool found = false;
    while (!found && FR_OK == f_read(&fd, &r, sizeof(r), &cnt) && cnt == sizeof(r))
      found = !memcmp(&r, &e, offsetof(t_space_entry, offset));
    f_close(&fd);
    if (found)
      return r.offset;
  }

  if (fs < 1024*1024 || FR_OK != f_open(&fd, fn, FA_READ))
    return 0;

  uint32_t best = 0, start = 0;
  int prev = -1;
  bool ok = true;
  // Never use the last part, some saves are mapped there. Skip the first one too.
  for (uint32_t off = 64*1024; off < fs - 64*1024 && ok; off += PROBE_SIZE) {
    uint32_t tmp[512 / 4];
    if (progress && !(off & 0x3FFFF))
      progress(off >> 10, fs >> 10);
    ok = FR_OK == f_lseek(&fd, off) && FR_OK == f_read(&fd, tmp, sizeof(tmp), &cnt) && cnt == sizeof(tmp);
    int value = !ok ? -1 : tmp[0] == 0xFFFFFFFF ? 0xFF : !tmp[0] ? 0 : -1;
    for (unsigned i = 1; i < ARRAY_SIZE(tmp) && value >= 0; i++)
      if (tmp[i] != tmp[0])
        value = -1;
    if (value < 0 || value != prev)
      start = off;
    prev = value;

    // Zeros could be some actual data, try to find a big area.
    const uint32_t len = off - start;
    if (value >= 0 && len >= (value ? 4*1024 : 16*1024)) {
      const uint32_t score = value ? len * 8 : len;
      if (score > best) {
        // Check it completely
        bool blank = true;
        for (uint32_t i = start; i < start + 4*1024 && blank; i += 1024)
          blank = blank_value(&fd, i) == value;
        if (blank) {
          best = score;
          e.offset = start + 1024;     // There is padding before and after it
        }
      }
    }
  }
  f_close(&fd);

  if (ok && FR_OK == f_open(&fd, SPACE_FILEPATH, FA_WRITE | FA_OPEN_APPEND)) {
    f_write(&fd, &e, sizeof(e), &cnt);
    f_close(&fd);
  }
  return e.offset;
}

// Finds some unused ROM area for the trampoline. Returns zero if there is none.
static uint32_t find_tramp_space(const uint8_t *gcode, uint32_t fs, uint32_t limit, const t_patch *ptch, uint32_t blankoff) {
  if (ptch && ptch->hole_size) {
    const uint32_t addr = ROUND_UP2(ptch->hole_addr, 1024);
    if (addr + EZ_TRAMP_SPACE <= MIN(MIN(fs, limit), ptch->hole_addr + ptch->hole_size))
      return addr;
  }
  // Some patches use the padding too, but never its last bytes (see ezomega_special_data.h)
  const bool special = ez_effective_romsize(gcode, 0) != 0;
  if (blankoff && blankoff + EZ_TRAMP_SPACE <= limit && (!special || blankoff + EZ_TRAMP_SPACE == fs))
    return blankoff;
  return 0;
}

// Finds more unused space, close to the trampoline, for the active cheats.
NOINLINE
static uint32_t find_embed_space(
  const char *fn, const uint8_t *gcode, uint32_t fs, const t_patch *ptch, uint32_t trampoff,
  uint32_t maxsize, uint32_t *offset
) {
  *offset = trampoff + EZ_TRAMP_SPACE;
  if (ptch && ptch->hole_size && trampoff == ROUND_UP2(ptch->hole_addr, 1024))
    return MIN(maxsize, MIN(fs, ptch->hole_addr + ptch->hole_size) - *offset) & ~3U;
  if (*offset != fs)
    return 1024 + 512;                 // See ez_rom_blankspace and ez_scan_blankspace
  if (ez_effective_romsize(gcode, 0) != 0)
    return 0;                          // Some patches use the padding

  // It's at the very end, use the padding that comes before.
  FIL fd;
  unsigned cnt = 1;
  if (FR_OK == f_open(&fd, fn, FA_READ)) {
    const int value = blank_value(&fd, fs - 1024);
    while (cnt < 4 && value >= 0 && blank_value(&fd, fs - (cnt + 1) * 1024) == value)
      cnt++;
    f_close(&fd);
  }
  const uint32_t size = cnt == 1 ? 512 : MIN(EZ_EMBED_MAXSIZE, (cnt - 1) * 1024);
  *offset = trampoff - size;
  return size;
}

// The last 256 bytes are not visible if the EEPROM is mapped there.
static uint32_t visible_romsize(uint8_t mode) {
  return uses_upper_eeprom(mode) ? 16*1024*1024 :
         mode == EZSAVE_EEPROM64K_BIG ? MAX_GBA_ROM_SIZE - 1024 : MAX_GBA_ROM_SIZE;
}

NOINLINE
bool ez_find_nor_igm_space(
  const char *fn, const uint8_t *gcode, uint32_t fs, const t_patch *ptch, uint32_t blankoff,
  unsigned cheatsize, t_nor_layout *l
) {
  // Games are always padded to a full block, there's likely some space there.
  const uint32_t effsize = ez_effective_romsize(gcode, fs);
  const uint32_t limit = visible_romsize(guess_savemode(gcode, fs, ptch));
  const uint32_t end = ROUND_UP2(effsize, 1024);
  const uint32_t reqsize = EZ_TRAMP_SPACE + cheatsize;
  *l = (t_nor_layout){ .romsize = effsize };

  bool append = effsize % NOR_BLOCK_SIZE && end + reqsize <= MIN(limit, ROUND_UP2(effsize, NOR_BLOCK_SIZE));
  if (!append) {
    l->trampoff = find_tramp_space(gcode, fs, limit, ptch, blankoff);
    if (l->trampoff && cheatsize && fn)
      l->cheatsize = find_embed_space(fn, gcode, fs, ptch, l->trampoff, cheatsize, &l->cheatoff);
    // Use one more block if necessary
    if (!l->trampoff || (fn && l->cheatsize < cheatsize))
      append = end + reqsize <= limit;
  }
  if (append) {
    l->trampoff = end;
    l->cheatoff = end + EZ_TRAMP_SPACE;
    l->cheatsize = cheatsize;
    l->romsize = end + reqsize;
  }
  l->cheatsize = MIN(l->cheatsize, cheatsize);
  return l->trampoff != 0;
}

static unsigned swap_image_size(unsigned cheats_size) {
  return EZ_SWAP_HEADER + ROUND_UP2(ingame_menu_payload_size, 32) +
         ROUND_UP2(ez_small_font_size() + cheats_size, 32);
}

// The menu must fit in a single PSRAM window. Avoids the first one, since that is
// where our own assets (ie. the fonts that we need to copy) live.
// Uses the biggest area, so there is as much space as possible for savestates.
bool ez_find_igm_space(
  const uint8_t *gcode, uint32_t fs, const t_patch *ptch, unsigned cheats_size, uint32_t blankoff,
  uint32_t *offset, uint32_t *size, uint32_t *trampoff
) {
  const uint32_t reqsz = ROUND_UP2(ingame_menu_payload.menu_rsize + ez_small_font_size() + cheats_size, 1024);
  *offset = *size = *trampoff = 0;

  // The EEPROM is mapped on top of the upper 16MiB of the ROM (all of it, given that the
  // cart cannot tell apart 0x0D000000 from 0x09000000), except for some big games.
  const bool upper_eeprom = uses_upper_eeprom(guess_savemode(gcode, fs, ptch));
  const unsigned maxwin = upper_eeprom ? 2 : 4;

  fs = ez_effective_romsize(gcode, fs);

  for (unsigned w = 1; w < maxwin; w++) {
    // Some patches use the very end of the PSRAM (see ezomega_special_data.h)
    const uint32_t wstart = w * EZ_PSRAM_WINSIZE;
    const uint32_t wend = wstart + EZ_PSRAM_WINSIZE - (w == 3 ? 10*1024 : 0);

    // Try to place it after the ROM (leave 1KB for patches).
    const uint32_t start = MAX(wstart, ROUND_UP2(fs, 1024) + 1024);
    if (start + reqsz <= wend && wend - start > *size) {
      *offset = start;
      *size = wend - start;
    }

    // Look for a hole in the ROM too.
    if (ptch && ptch->hole_size && ptch->hole_addr + ptch->hole_size <= fs) {
      const uint32_t hstart = MAX(wstart, ROUND_UP2(ptch->hole_addr, 1024));
      const uint32_t hend = MIN(wend, (ptch->hole_addr + ptch->hole_size) & ~1023);
      if (hstart + reqsz <= hend && hend - hstart > *size) {
        *offset = hstart;
        *size = hend - hstart;
      }
    }
  }

  // The upper half is free in that case, but the game cannot see it.
  if (!*size && upper_eeprom && fs <= EZ_REMOTE_IGM_OFFSET) {
    *trampoff = find_tramp_space(gcode, fs, EZ_REMOTE_IGM_OFFSET, ptch, blankoff);
    if (*trampoff) {
      *offset = EZ_REMOTE_IGM_OFFSET;
      *size = EZ_PSRAM_WINSIZE;
    }
  }

  // There's no space at all: place the menu in NOR and borrow some PSRAM while using it.
  if (!*size && !upper_eeprom && fs > EZ_REMOTE_IGM_OFFSET + 2 * EZ_SWAP_MAXSIZE &&
      reqsz <= EZ_SWAP_MAXSIZE && swap_image_size(cheats_size) <= EZ_SWAP_MAXIMAGE) {
    const uint32_t tramp = find_tramp_space(gcode, fs, visible_romsize(guess_savemode(gcode, fs, ptch)), ptch, blankoff);
    if (tramp && flashinfo.size && !ez_nor_foreign()) {
      *trampoff = tramp;
      *size = reqsz;
      // The trampoline and cheats must be somewhere else.
      const bool overlap = tramp + 16*1024 > EZ_REMOTE_IGM_OFFSET && tramp < EZ_REMOTE_IGM_OFFSET + EZ_SWAP_MAXSIZE + 16*1024;
      *offset = EZ_REMOTE_IGM_OFFSET + (overlap ? EZ_SWAP_MAXSIZE + 128*1024 : 0);
    }
  }
  return *size != 0;
}


// Copies data between windows, using a buffer since we cannot map both.
NOINLINE
static void copy_assets(uint32_t offset, const uint8_t *src, unsigned size) {
  for (unsigned i = 0; i < size; i += LOAD_BS) {
    uint32_t tmp[LOAD_BS/4];
    dma_memcpy16(tmp, &src[i], LOAD_BS / 2);
    ez_psram_write(offset + i, tmp, MIN(LOAD_BS, ROUND_UP2(size - i, 2)));
  }
}

// Returns the size of the menu image (what comes after it is scratch space).
// Uses a trampoline (in the game's ROM page) if its offset is not zero.
NOINLINE
static uint32_t load_igm(
  uint32_t offset, uint32_t space, const char *fn, bool rtc_patches, unsigned cheats,
  uint16_t game_page, uint32_t trampoff, uint32_t embedoff, uint32_t embedsize,
  uint32_t norcheats, bool swap
) {
  const unsigned menu_size = ingame_menu_payload.menu_rsize;
  const uint32_t baddr = EZ_PSRAM_WINDOW + (offset % EZ_PSRAM_WINSIZE);
  const unsigned fontsz = ez_small_font_size();
  const uint8_t *cheatptr = (uint8_t*)&ROM_FONTBASE_U8[font_block_size()];

  ez_write_small_font(offset + menu_size, cheatptr, cheats);
  copy_assets(offset + menu_size + fontsz, cheatptr, cheats);

  ez_psram_write(offset, &ingame_menu_payload, ROUND_UP2(ingame_menu_payload_size, 2));

  // Fill in the header
  t_igmenu igm;
  memcpy(&igm, &ingame_menu_payload, sizeof(igm));
  igm.menu_hotkey = hotkey_list[hotkey_combo].mask;
  igm.menu_lang = lang_id;
  igm.menu_use_directsave = 0;
  igm.menu_anim_speed = anim_speed;
  igm.menu_font_base = baddr + menu_size;
  igm.menu_cheats_base = cheats ? baddr + menu_size + fontsz : 0;
  igm.scratch_space_base = baddr + menu_size + fontsz + cheats;
  igm.scratch_space_size = space - (menu_size + fontsz + cheats);
  igm.menu_has_rtc_support = rtc_patches;
  igm.savefile_backups = 0;
  for (unsigned i = 0; i < ARRAY_SIZE(igm.menu_palette); i++)
    igm.menu_palette[i] = MEM_PALETTE[ING_PALETTE_BASE + i];

  // The cart takes care of saving. The menu must never replace the .sav file,
  // since the cart would keep on writing to the old sectors.
  memset(igm.savefile_pattern, 0, sizeof(igm.savefile_pattern));

  char sfn[MAX_FN_LEN];
  memset(sfn, 0, sizeof(sfn));
  savestate_filename_calc(fn, sfn);
  memcpy(igm.statefile_pattern, sfn, sizeof(igm.statefile_pattern));

  igm.omega_window = (offset / EZ_PSRAM_WINSIZE) << 12;
  // Cheats run from there in that case, since the game cannot see them.
  igm.omega_game_delta = trampoff ? 0 : GBA_ROM_BASE + offset - baddr;
  igm.omega_game_page = game_page;
  igm.omega_tramp_handler = trampoff ? GBA_ROM_BASE + trampoff + EZ_TRAMP_HANDLER_OFF : 0;

  igm.omega_embed_offset = embedoff;
  igm.omega_embed_size = embedsize;
  igm.omega_nor_cheats = norcheats;
  igm.omega_swap_base = swap ? EZ_SWAP_BASE : 0;

  // Sleep mode has its own key combo
  const uint16_t sleepkeys = !sleep_combo || sleep_combo - 1 == hotkey_combo ? 0xFFFF : hotkey_list[sleep_combo - 1].mask;
  igm.omega_sleep_hotkey = sleepkeys;

  // The trampoline reads the key combos from here.
  set_abort_lr((hotkey_list[hotkey_combo].mask << 16) | sleepkeys);
  ez_clear_active_cheats();

  ez_psram_write(offset, &igm, sizeof(igm));
  return menu_size + fontsz + cheats;
}

// Moves the menu to NOR (along with the code that will load it), for games with no space left.
// See swap_params in ezomega_trampoline.S.
#define SWAP_STAGING     EZ_PSRAM_WINSIZE
NOINLINE
static bool install_swap(uint32_t offset, uint32_t size) {
  const uint32_t baddr = EZ_PSRAM_WINDOW + (offset % EZ_PSRAM_WINSIZE);
  const unsigned menu_size = ingame_menu_payload.menu_rsize;
  const unsigned codesz = ROUND_UP2(ingame_menu_payload_size, 32), datasz = ROUND_UP2(size - menu_size, 32);

  uint32_t header[EZ_SWAP_HEADER / 4];
  memset(header, 0xFF, sizeof(header));
  memcpy(header, ez_swap_code, sizeof(header));
  const uint32_t params[10] = {
    EZ_SWAP_BASE + EZ_SWAP_HEADER,          baddr,             codesz,
    EZ_SWAP_BASE + EZ_SWAP_HEADER + codesz, baddr + menu_size, datasz,
    0x09000000 + EZ_SWAP_NOR_BACKUP,        baddr,             ROUND_UP2(size + 1024, 1024),
    baddr + IGM_ENTRYPOINT_NOCHEATS_OFF
  };
  memcpy(&header[EZ_SWAP_PARAMS_OFF / 4], params, sizeof(params));
  ez_psram_write(SWAP_STAGING, header, sizeof(header));

  for (unsigned i = 0; i < codesz + datasz; i += 512) {
    uint32_t tmp[512 / 4];
    for (unsigned j = 0; j < sizeof(tmp); j += 32) {
      const unsigned off = i + j;
      ez_set_psram_window(offset / EZ_PSRAM_WINSIZE);
      memcpy32(&tmp[j / 4], (void*)(baddr + (off < codesz ? off : off - codesz + menu_size)), 32);
    }
    ez_psram_write(SWAP_STAGING + EZ_SWAP_HEADER + i, tmp, sizeof(tmp));
  }
  return ez_nor_update(EZ_SWAP_NOR_OFFSET, SWAP_STAGING, EZ_SWAP_HEADER + codesz + datasz);
}

// Some blocks have no actual data, just space used by the menu while it runs.
static bool is_igm_scratch(uint32_t off) {
  return off >= ingame_menu_payload_size && off + LOAD_BS <= ingame_menu_payload.menu_rsize;
}

// Saves the menu image to a file, since the cart is not careful when loading ROMs: it
// can write past the end of the ROM.
NOINLINE
static bool backup_igm(uint32_t offset, uint32_t size) {
  FIL fd;
  if (FR_OK != f_open(&fd, IGM_FILEPATH, FA_WRITE | FA_CREATE_ALWAYS))
    return false;

  bool ok = true;
  for (uint32_t i = 0; i < size && ok; i += LOAD_BS) {
    if (is_igm_scratch(i))
      continue;
    UINT wrbytes;
    uint32_t tmp[LOAD_BS/4];
    const unsigned chunk = MIN(LOAD_BS, size - i);
    ez_set_psram_window(offset / EZ_PSRAM_WINSIZE);
    dma_memcpy16(tmp, (void*)(EZ_PSRAM_WINDOW + offset % EZ_PSRAM_WINSIZE + i), LOAD_BS / 2);
    ez_set_psram_window(0);
    ok = FR_OK == f_write(&fd, tmp, chunk, &wrbytes) && wrbytes == chunk;
  }
  return (FR_OK == f_close(&fd)) && ok;
}

// Restores any damaged part. Returns the number of blocks fixed, or negative on error.
NOINLINE
static int restore_igm(uint32_t offset, uint32_t size) {
  FIL fd;
  if (FR_OK != f_open(&fd, IGM_FILEPATH, FA_READ))
    return -1;

  int ret = 0;
  for (uint32_t i = 0; i < size; i += LOAD_BS) {
    if (is_igm_scratch(i))
      continue;
    UINT rdbytes;
    uint32_t tmp[LOAD_BS/4];
    const unsigned chunk = MIN(LOAD_BS, size - i);
    if (FR_OK != f_read(&fd, tmp, chunk, &rdbytes) || rdbytes != chunk) {
      ret = -1;
      break;
    }
    ez_set_psram_window(offset / EZ_PSRAM_WINSIZE);
    if (memcmp(tmp, (void*)(EZ_PSRAM_WINDOW + offset % EZ_PSRAM_WINSIZE + i), chunk)) {
      ez_psram_write(offset + i, tmp, ROUND_UP2(chunk, 2));
      ret++;
    }
    ez_set_psram_window(0);
  }
  f_close(&fd);
  return ret;
}

// Small log, useful to know how the cart behaves.
NOINLINE
void ez_log(const char *fn, const char *info) {
  FIL fd;
  if (FR_OK != f_open(&fd, LOG_FILEPATH, FA_WRITE | FA_OPEN_ALWAYS))
    return;
  if (f_size(&fd) > LOG_MAXSIZE)
    f_truncate(&fd);
  UINT wr;
  f_lseek(&fd, f_size(&fd));
  f_write(&fd, fn, strlen(fn), &wr);
  f_write(&fd, info, strlen(info), &wr);
  f_close(&fd);
}

// Loads part of a file at a given PSRAM offset. Must be sector aligned, except for the end.
NOINLINE
static bool load_range(FIL *fd, uint32_t start, uint32_t end, uint32_t offset, progress_fn progress) {
  if (start >= end)
    return true;
  if (FR_OK != f_lseek(fd, start))
    return false;

  for (uint32_t i = start; i < end; i += LOAD_BS) {
    if (progress && !((i - start) & (128*1024 - 1)))
      progress(i >> 10, end >> 10);

    // Data must go through RAM, since we cannot DMA from the SD buffer to PSRAM.
    UINT rdbytes;
    uint32_t tmp[LOAD_BS/4];
    const unsigned toread = MIN(LOAD_BS, end - i);
    if (FR_OK != f_read(fd, tmp, toread, &rdbytes) || rdbytes != toread)
      return false;
    ez_psram_write(offset + i, tmp, ROUND_UP2(toread, 2));
  }
  return true;
}

NOINLINE
static bool load_file(const char *fn, uint32_t offset, uint32_t *size, progress_fn progress) {
  FIL fd;
  if (FR_OK != f_open(&fd, fn, FA_READ))
    return false;
  const bool ok = load_range(&fd, 0, f_size(&fd), offset, progress) &&
                  verify_rom(&fd, 0, f_size(&fd), offset);
  if (size)
    *size = f_size(&fd);
  f_close(&fd);
  return ok;
}

// Fills a list of file fragments: pairs of (file sector, card sector).
NOINLINE
static bool fill_file_map(FIL *fd, uint32_t *map, unsigned maxwords) {
  const uint32_t clsize = sdfs.csize * 512;
  const uint32_t numcl = DIV_ROUND_UP(f_size(fd), clsize);
  uint32_t prev = 0;
  unsigned n = 0;

  for (uint32_t i = 0; i < numcl; i++) {
    // Seek to the end of each cluster, so that it does not need to read any data.
    if (FR_OK != f_lseek(fd, MIN((FSIZE_t)(i + 1) * clsize, f_size(fd))) || fd->clust < 2)
      return false;
    if (!i || fd->clust != prev + 1) {
      if (n + 4 > maxwords)
        return false;            // Too many fragments!
      map[n++] = i * sdfs.csize;
      map[n++] = sdfs.database + (fd->clust - 2) * sdfs.csize;
    }
    prev = fd->clust;
  }
  map[n++] = 0xFFFFFFFF;
  map[n++] = 0;
  return true;
}

// Checks some sectors, to be sure that the cart did what we think it did.
NOINLINE
static bool verify_rom(FIL *fd, uint32_t start, uint32_t end, uint32_t offset) {
  #define VERIFY_COUNT   32
  if (start >= end || end - start < 1024)
    return true;

  // Always go forward (and avoid cluster boundaries), since seeking backwards is slow.
  const uint32_t step = MAX((end - start) / VERIFY_COUNT, 64*1024) & ~1023U;
  const uint32_t last = ((end - start) & ~1023U) - 1024;
  for (uint32_t i = 0; i <= last; i = (i == last) ? last + 1 : MIN(i + step, last)) {
    uint32_t tmp[512/4];
    UINT rdbytes;
    const uint32_t off = start + i + 512;
    if (FR_OK != f_lseek(fd, off) || FR_OK != f_read(fd, tmp, sizeof(tmp), &rdbytes) || rdbytes != sizeof(tmp))
      return false;

    // Emulators might not have a nice size, the block could be split in two windows.
    uint32_t rtmp[512/4];
    for (unsigned j = 0; j < sizeof(rtmp) / 2; j++) {
      const uint32_t addr = offset + off + j * 2;
      if (!j || !(addr % EZ_PSRAM_WINSIZE))
        ez_set_psram_window(addr / EZ_PSRAM_WINSIZE);
      ((uint16_t*)rtmp)[j] = *(volatile uint16_t*)(EZ_PSRAM_WINDOW + addr % EZ_PSRAM_WINSIZE);
    }
    const bool ok = !memcmp(tmp, rtmp, sizeof(tmp));
    ez_set_psram_window(0);
    if (!ok)
      return false;
  }
  return true;
}

// Loads the ROM, except for the gap (used by the in-game menu). The cart can load ROMs
// on its own, if we provide a list of sectors, which is way faster.
NOINLINE
static bool load_rom(
  const char *fn, uint32_t fs, uint32_t *table,
  uint32_t gap_start, uint32_t gap_end, bool allow_hw, uint32_t *loaded, progress_fn progress
) {
  FIL fd;
  if (FR_OK != f_open(&fd, fn, FA_READ))
    return false;

  // Do not let the cart write close to the gap, it might copy full clusters.
  const bool gap = gap_start < gap_end;
  const uint32_t clsize = sdfs.csize * 512;
  uint32_t hwsize = fs;
  if (gap && ROUND_UP(fs, clsize) > gap_start)
    hwsize = (MIN(fs, gap_start) / clsize) * clsize;

  // Too small, or slow loading requested.
  if (hwsize < 256*1024 || !allow_hw)
    hwsize = 0;

  if (hwsize) {
    uint32_t hwtable[EZTBL_WORDS];
    memcpy(hwtable, table, sizeof(hwtable));
    hwtable[EZTBL_ROMSIZE]  = hwsize;
    hwtable[EZTBL_COPYMODE] = 1;
    if (!fill_file_map(&fd, hwtable, EZTBL_ROMSIZE) ||
        !ez_send_table_and_load(hwtable, hwsize, progress) ||
        !verify_rom(&fd, 0, hwsize, 0))
      hwsize = 0;                // Load it on our own then.
  }
  *loaded = hwsize;

  // Load the remaining data.
  const uint32_t lowend = gap ? MIN(fs, gap_start) : fs;
  const bool ok = load_range(&fd, hwsize, lowend, 0, progress) &&
                  verify_rom(&fd, hwsize, lowend, 0) &&
                  (!gap || (load_range(&fd, gap_end, fs, 0, progress) &&
                            verify_rom(&fd, gap_end, fs, 0)));
  f_close(&fd);

  // The table must have the right ROM size.
  if (hwsize != fs)
    ez_send_table(table);
  return ok;
}

// The menu fonts and data are gone by now, so there is no way back.
static void NORETURN fatal_load_error() {
  REG_IME = 0;
  MEM_PALETTE[0] = 0x001F;     // Red screen
  REG_DISPCNT = 0;
  while (1);
}

static void NORETURN boot_page(uint16_t page, bool via_bios, bool cart_rtc, bool autosave) {
  REG_IME = 0;
  ez_set_psram_window(0);
  ez_set_rampage(0);
  ez_set_autosave(autosave ? 1 : 0);
  ez_set_rtc(cart_rtc ? 1 : 0);
  ez_set_rompage(page);

  REG_WAITCNT = 0;             // Like a real boot, games will set it up.
  launch_reset(via_bios, use_fastew);
  while (1);
}

NOINLINE
unsigned ez_launch_gba(
  const char *fn, uint32_t fs, const t_rom_header *hdr, const t_patch *ptch,
  const char *savefn, t_sram_load_policy loadp, t_sram_save_policy savep,
  const t_rtc_info *rtcinfo,
  bool ingame_menu, uint32_t blankoff, unsigned cheats_size,
  progress_fn progress
) {
  uint32_t igm_off = 0, igm_space = 0, trampoff = 0;
  if (ingame_menu && !ez_find_igm_space(hdr->gcode, fs, ptch, cheats_size, blankoff, &igm_off, &igm_space, &trampoff))
    return ERR_NO_PAYLOAD_SPACE;
  const uint32_t igm_entry = trampoff ? trampoff : igm_off;

  const uint8_t mode = guess_savemode(hdr->gcode, fs, ptch);
  const bool swap = trampoff && !uses_upper_eeprom(mode);
  uint32_t table[EZTBL_WORDS];
  if (!setup_save(table, mode, fs, savefn, loadp, savep))
    return ERR_SAVE_CANTWRITE;

  // Install the menu first, loading the ROM overwrites our assets.
  bool allow_hw = !use_slowld;
  uint32_t igm_size = 0, hwsize = 0, embedoff = 0, embedsize = 0;
  if (ingame_menu) {
    if (trampoff && cheats_size) {
      embedsize = find_embed_space(fn, hdr->gcode, fs, ptch, trampoff, EZ_EMBED_MAXSIZE, &embedoff);
      if (!embedsize)
        cheats_size = 0;
      else if (swap)
        cheats_size = ez_trim_cheats((uint8_t*)&ROM_FONTBASE_U8[font_block_size()], cheats_size, EZ_MAX_CHEAT_BITS, NULL);
    }
    igm_size = load_igm(igm_off, igm_space, fn, rtcinfo != NULL, cheats_size, EZ_PAGE_PSRAM, trampoff,
                        embedoff, embedsize, 0, swap);
    if (swap) {
      if (!install_swap(igm_off, igm_size))
        return ERR_FLASH_OP;
    }
    else if (allow_hw)
      allow_hw = backup_igm(igm_off, igm_size);
  }

  if (!load_rom(fn, fs, table, igm_off, swap ? igm_off : igm_off + igm_space, allow_hw, &hwsize, progress))
    fatal_load_error();

  // Try a few times, just in case that the cart is still writing.
  int fixes[4] = {0};
  if (ingame_menu && allow_hw && !swap) {
    for (unsigned i = 0; i < ARRAY_SIZE(fixes) && (!i || fixes[i-1]); i++)
      fixes[i] = restore_igm(igm_off, igm_size);
    if (fixes[ARRAY_SIZE(fixes) - 1])
      ingame_menu = false;             // Should never happen
  }

  char info[160];
  npf_snprintf(info, sizeof(info), " size=%lx hw=%lx mode=%x igm=%d%s off=%lx tr=%lx ch=%lx,%lx len=%lx fix=%d,%d,%d,%d\n",
               (unsigned long)fs, (unsigned long)hwsize, mode, ingame_menu, swap ? "s" : "", (unsigned long)igm_off,
               (unsigned long)trampoff, (unsigned long)embedoff, (unsigned long)embedsize,
               (unsigned long)igm_size, fixes[0], fixes[1], fixes[2], fixes[3]);
  ez_log(fn, info);

  // Apply patches, one window at a time.
  const unsigned special = ez_special_prepare((void*)EZ_PSRAM_WINDOW, fs, hdr->gcode, ptch);
  if (ptch) {
    for (unsigned w = 0; w * EZ_PSRAM_WINSIZE < fs; w++) {
      ez_set_psram_window(w);
      patch_apply_rom((uint8_t*)EZ_PSRAM_WINDOW, EZ_PSRAM_WINSIZE, w * EZ_PSRAM_WINSIZE,
                      false, ptch, rtcinfo != NULL, ingame_menu ? GBA_ROM_BASE + igm_entry : 0, 0);
    }
  }
  for (unsigned w = 0; w < 4; w++) {
    ez_set_psram_window(w);
    ez_special_apply((void*)EZ_PSRAM_WINDOW, w * EZ_PSRAM_WINSIZE, EZ_PSRAM_WINSIZE);
  }
  ez_set_psram_window(0);
  if (ingame_menu && trampoff) {
    ez_psram_write(trampoff, ez_trampoline, ez_trampoline_size);
    if (swap) {
      // Jump to the swap code instead. Also save the memory that the menu will be using.
      const uint32_t entry = EZ_SWAP_BASE;
      ez_psram_write(trampoff + ez_trampoline_size - 4, &entry, sizeof(entry));
      if (!ez_nor_update(EZ_SWAP_NOR_BACKUP, igm_off, ROUND_UP2(igm_size + 1024, 1024)))
        set_abort_lr(0xFFFFFFFF);      // The menu cannot be used, disable the key combos
    }
  }

  if (special & EZSPECIAL_MIRROR)
    for (unsigned i = 1024*1024; i < EZ_PSRAM_WINSIZE; i += 64*1024)
      dma_memcpy16((void*)(EZ_PSRAM_WINDOW + i), (void*)(EZ_PSRAM_WINDOW + (i % (1024*1024))), 32*1024);

  // The BIOS validates the header. Otherwise leave it as it is.
  if (boot_bios_splash)
    fix_gba_header((uint16_t*)EZ_PSRAM_WINDOW);

  // Emulated clock values live in unused CPU registers, they survive the reset.
  if (rtcinfo)
    set_undef_lrsp(rtcinfo->timestamp, rtcinfo->ts_step);

  boot_page(EZ_PAGE_PSRAM, boot_bios_splash, !rtcinfo, !(special & EZSPECIAL_MANUALSAVE));
}

NOINLINE
unsigned ez_launch_nor(
  const char *fn, bool ingame_menu, unsigned cheats_size,
  const uint8_t *gcode, unsigned startblk, unsigned numblks, int save_type, bool manual_save,
  const char *savefn, t_sram_load_policy loadp, t_sram_save_policy savep,
  const t_rtc_info *rtcinfo
) {
  if (!startblk || !numblks || startblk + numblks > NOR_BLOCK_COUNT)
    return ERR_LOAD_BADROM;

  // Only the save type matters here
  t_patch p;
  memset(&p, 0, sizeof(p));
  p.save_mode = save_type < 0 ? SaveTypeNone : save_type;

  const uint32_t romsize = numblks * NOR_BLOCK_SIZE;
  const uint8_t mode = guess_savemode(gcode, romsize, save_type < 0 ? NULL : &p);
  uint32_t table[EZTBL_WORDS];
  if (!setup_save(table, mode, romsize, savefn, loadp, savep))
    return ERR_SAVE_CANTWRITE;
  ez_send_table(table);

  // The trampoline was written along with the game, the first instruction jumps there.
  const uint16_t page = startblk * (NOR_BLOCK_SIZE / (128*1024));
  uint32_t trampoff = 0, cheatoff = 0;
  if (ingame_menu) {
    uint32_t inst, code[EZ_TRAMP_SPACE / 4];
    flash_read(startblk * NOR_BLOCK_SIZE, (uint8_t*)&inst, sizeof(inst));
    trampoff = ((inst & 0xFFFFFF) << 2) + 8;
    if (trampoff + EZ_TRAMP_SPACE > romsize)
      trampoff = 0;
    else {
      flash_read(startblk * NOR_BLOCK_SIZE + trampoff, (uint8_t*)code, sizeof(code));
      if (memcmp(code, ez_trampoline, EZ_TRAMP_HANDLER_OFF))
        trampoff = 0;                  // The menu cannot be used
    }
    // Old versions have no usable cheats, and support one key combo only
    const bool current = trampoff && !memcmp(code, ez_trampoline, ez_trampoline_size);
    if (current && code[EZ_NORCHEATS_WORD] == EZ_NORCHEATS_MAGIC && code[EZ_NORCHEATS_WORD + 1] < romsize)
      cheatoff = code[EZ_NORCHEATS_WORD + 1];

    if (!cheatoff)
      cheats_size = 0;
    else if (cheats_size) {
      uint8_t *cheats = (uint8_t*)&ROM_FONTBASE_U8[font_block_size()];
      uint32_t *block = (uint32_t*)&cheats[cheats_size];
      const unsigned blocksize = MIN(EZ_NORCHEATS_MAXSIZE, romsize - cheatoff) & ~3U;
      flash_read(startblk * NOR_BLOCK_SIZE + cheatoff, (uint8_t*)block, blocksize);
      cheats_size = ez_norcheats_match(cheats, cheats_size, block, blocksize);
    }
    if (trampoff)
      load_igm(EZ_REMOTE_IGM_OFFSET, EZ_PSRAM_WINSIZE, fn, rtcinfo != NULL, cheats_size, page, trampoff,
               0, 0, cheats_size ? GBA_ROM_BASE + cheatoff + 4 : 0, false);
    if (!current)
      set_abort_lr(hotkey_list[hotkey_combo].mask << 16);
  }

  char info[64];
  npf_snprintf(info, sizeof(info), " nor=%d,%d mode=%x tr=%lx ch=%lx\n", startblk, numblks, mode,
               (unsigned long)trampoff, (unsigned long)cheatoff);
  ez_log(fn, info);

  if (rtcinfo)
    set_undef_lrsp(rtcinfo->timestamp, rtcinfo->ts_step);

  boot_page(page, boot_bios_splash, !rtcinfo, !manual_save);
}

NOINLINE
unsigned ez_launch_emu(
  const char *fn, uint32_t fs, const t_emu_loader *ldinfo,
  const char *savefn, progress_fn progress
) {
  if (fs > 8*1024*1024)
    return ERR_LOAD_BADROM;

  char emupath[64];
  const void *emupload = NULL;
  if (!memcmp(ldinfo->emu_name, "vfs:", 4)) {
    emupload = get_vfile_ptr(&ldinfo->emu_name[4]);
    if (!emupload)
      return ERR_LOAD_NOEMU;
  }
  else {
    strcpy(emupath, EMULATORS_PATH);
    strcat(emupath, ldinfo->emu_name);
    strcat(emupath, ".gba");
    if (!check_file_exists(emupath))
      return ERR_LOAD_NOEMU;
  }

  const t_sram_load_policy lp = check_file_exists(savefn) ? SaveLoadSav : SaveLoadReset;
  uint32_t table[EZTBL_WORDS];
  if (!setup_save(table, EZSAVE_EMU, fs, savefn, lp, SaveReboot))
    return ERR_LOAD_BADROM;
  ez_send_table(table);

  uint8_t *const base = (uint8_t*)EZ_PSRAM_WINDOW;
  uint32_t off;
  if (emupload)
    off = upkr_unpack16(base, emupload);
  else if (!load_file(emupath, 0, &off, NULL))
    fatal_load_error();

  if (ldinfo->hndlr)
    off += ldinfo->hndlr(&base[off], fn, fs);

  // Try it again if there is any error, there is nothing to lose.
  const uint32_t emucrc = ds_crc16(base, off);
  unsigned tries = 1;
  while (!load_file(fn, off, NULL, progress))
    if (++tries > 3)
      fatal_load_error();

  char info[128];
  npf_snprintf(info, sizeof(info), " emu=%s len=%lx crc=%lx size=%lx tries=%d slow=%d ew=%d\n", ldinfo->emu_name,
               (unsigned long)off, (unsigned long)emucrc, (unsigned long)fs, tries, use_slowld, use_fastew);
  ez_log(fn, info);

  boot_page(EZ_PAGE_PSRAM, false, true, true);
}

