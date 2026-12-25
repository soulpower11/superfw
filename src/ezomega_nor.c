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
// Game NOR flash (S29GL512S, 64MiB). This is NOT the chip where the kernel lives:
// it is mapped at 0x09000000 (in 8MiB steps) when using the kernel page, whereas
// the kernel is at 0x08000000. Nothing here should ever write to the latter.
//
// Layout: the first MiB is reserved (game list), games use 1MiB blocks. Games must be
// contiguous, since the cart can only map the NOR at some (128KiB aligned) offset.
// Addresses in this file (and flash_mgr.c) are chip offsets.

#include <stdint.h>
#include <string.h>

#include "common.h"
#include "compiler.h"
#include "gbahw.h"
#include "config.h"
#include "ezomega.h"
#include "flash.h"
#include "flash_mgr.h"
#include "util.h"
#include "nanoprintf.h"
#include "fatfs/ff.h"

#define NOR_WINDOW           0x09000000
#define NOR_WINSIZE          0x00800000
#define NOR_CHIPSIZE         0x04000000
#define NOR_SECTOR           0x00020000
#define NOR_BOOTSECTOR       0x00008000
#define NOR_CHIPID           0x223D
#define NOR_TIMEOUT          0x01000000
#define COPY_BS              (8*1024)

#define NOR16(off)           (*(volatile uint16_t *)(NOR_WINDOW + (off)))

// Maps the 8MiB window that contains the address, returns the window offset.
static uint32_t nor_map(uint32_t addr) {
  ez_set_rompage(EZ_PAGE_KERNEL + ((addr / NOR_WINSIZE) << 12));
  return addr % NOR_WINSIZE;
}

static void nor_unmap() {
  NOR16(0) = 0xF0;                    // Back to read mode
  ez_set_rompage(EZ_PAGE_KERNEL);     // Assets are accessible again
}

static bool nor_valid_range(uint32_t addr, uint32_t size) {
  return addr < NOR_CHIPSIZE && size <= NOR_CHIPSIZE - addr;
}

static void nor_cmd(uint16_t cmd) {
  NOR16(0xAAA) = 0xAA;
  NOR16(0x554) = 0x55;
  NOR16(0xAAA) = cmd;
}

// The chip toggles some bits on every read while it's busy.
static inline __attribute__((always_inline)) bool nor_wait(uint32_t off) {
  for (unsigned i = 0; i < NOR_TIMEOUT; i++)
    if (NOR16(off) == NOR16(off))
      return true;
  return false;
}

bool flash_identify(t_flash_info *info) {
  memset(info, 0, sizeof(*info));

  nor_map(0);
  NOR16(0) = 0xF0;
  nor_cmd(0x90);
  info->deviceid = NOR16(0xE * 2);
  nor_unmap();

  if (info->deviceid != NOR_CHIPID)
    return false;

  info->size = NOR_CHIPSIZE;
  info->regioncnt = 1;
  info->blksize = NOR_SECTOR;
  info->blkcount = NOR_CHIPSIZE / NOR_SECTOR;
  info->blkwrite = 32;
  return true;
}

bool flash_erase_sector(uintptr_t addr) {
  if (!flashinfo.size || !nor_valid_range(addr, NOR_SECTOR) || addr % NOR_SECTOR)
    return false;

  // The first and last sectors are divided in smaller sectors.
  const bool small = !addr || addr == NOR_CHIPSIZE - NOR_SECTOR;
  const unsigned step = small ? NOR_BOOTSECTOR : NOR_SECTOR;

  const uint32_t off = nor_map(addr);
  bool ret = true;
  NOR16(0) = 0xF0;
  for (unsigned i = 0; i < NOR_SECTOR && ret; i += step) {
    nor_cmd(0x80);
    NOR16(0xAAA) = 0xAA;
    NOR16(0x554) = 0x55;
    NOR16(off + i) = 0x30;
    ret = nor_wait(off + i);
  }
  nor_unmap();

  return ret && flash_check_erased(addr, NOR_SECTOR);
}

bool flash_erase_sectors(uint32_t baseaddr, unsigned sectsize, unsigned sectcount) {
  for (unsigned i = 0; i < sectcount; i++)
    if (sectsize != NOR_SECTOR || !flash_erase_sector(baseaddr + i * sectsize))
      return false;
  return true;
}

// Must be 16 bit aligned. The buffer might live in PSRAM, that only supports 16 bit writes.
void flash_read(uint32_t baseaddr, uint8_t *buf, unsigned size) {
  volatile uint16_t *dst = (volatile uint16_t*)buf;
  if (((baseaddr | size | (uintptr_t)buf) & 1) || !nor_valid_range(baseaddr, size))
    return;

  for (unsigned i = 0; i < size; i += 2) {
    if (!i || !((baseaddr + i) % NOR_WINSIZE))
      nor_map(baseaddr + i);
    *dst++ = NOR16((baseaddr + i) % NOR_WINSIZE);
  }
  ez_set_rompage(EZ_PAGE_KERNEL);
}

ARM_CODE IWRAM_CODE NOINLINE
bool flash_check_erased(uintptr_t addr, unsigned size) {
  if (!nor_valid_range(addr, size))
    return false;

  bool ret = true;
  for (unsigned i = 0; i < size && ret; i += 4) {
    if (!i || !((addr + i) % NOR_WINSIZE))
      nor_map(addr + i);
    ret = *(volatile uint32_t*)(NOR_WINDOW + (addr + i) % NOR_WINSIZE) == 0xFFFFFFFF;
  }
  ez_set_rompage(EZ_PAGE_KERNEL);
  return ret;
}

// Address, size and buffer must be 16 bit aligned.
ARM_CODE IWRAM_CODE NOINLINE
bool flash_program(uint32_t baseaddr, const uint8_t *buf, unsigned size) {
  if (!flashinfo.size || !nor_valid_range(baseaddr, size) || ((baseaddr | size | (uintptr_t)buf) & 1))
    return false;

  const uint16_t *src = (uint16_t*)buf;
  bool ret = true;
  while (size && ret) {
    const uint32_t off = nor_map(baseaddr);
    unsigned chunk = MIN(size, NOR_WINSIZE - off);
    size -= chunk;
    baseaddr += chunk;

    NOR16(0) = 0xF0;
    for (unsigned i = 0; i < chunk && ret; ) {
      if (!((off + i) % 32) && chunk - i >= 32) {
        // Use the write buffer, 16 words at a time.
        NOR16(0xAAA) = 0xAA;
        NOR16(0x554) = 0x55;
        NOR16(off + i) = 0x25;
        NOR16(off + i) = 15;
        for (unsigned j = 0; j < 32; j += 2)
          NOR16(off + i + j) = *src++;
        NOR16(off + i) = 0x29;
        ret = nor_wait(off + i + 30);
        i += 32;
      } else {
        nor_cmd(0xA0);
        NOR16(off + i) = *src++;
        ret = nor_wait(off + i);
        i += 2;
      }
    }
    nor_unmap();
  }
  return ret;
}

bool flash_program_buffered(uint32_t baseaddr, const uint8_t *buf, unsigned size, unsigned bufsize) {
  return flash_program(baseaddr, buf, size);
}

ARM_CODE IWRAM_CODE NOINLINE
bool flash_verify(uint32_t baseaddr, const uint8_t *buf, unsigned size) {
  if (!nor_valid_range(baseaddr, size))
    return false;

  bool ret = true;
  for (unsigned i = 0; i < size && ret; i += 2) {
    if (!i || !((baseaddr + i) % NOR_WINSIZE))
      nor_map(baseaddr + i);
    ret = NOR16((baseaddr + i) % NOR_WINSIZE) == *(uint16_t*)&buf[i];
  }
  ez_set_rompage(EZ_PAGE_KERNEL);
  return ret;
}

// Not used in this cart.
bool flash_erase_chip() { return false; }
void flash_erase_fsm_start(t_flash_erase_state *st, uint32_t baseaddr, unsigned sectsize, unsigned sectorcnt) { }
int flash_erase_fsm_step(t_flash_erase_state *st) { return -1; }
bool check_superfw(const uint8_t *h, uint32_t *ver) { return false; }
bool validate_superfw_variant(const uint8_t *fw) { return false; }
bool validate_superfw_checksum(const uint8_t *fw, unsigned fwsize) { return false; }

// Removes the persistent sector protection bits, just like EZ-Flash's kernel does.
static void nor_unprotect() {
  nor_map(0);
  NOR16(0) = 0xF0;
  nor_cmd(0xC0);
  NOR16(0) = 0x80;
  NOR16(0) = 0x30;
  for (unsigned i = 0; i < 0x15000; i++)
    (void)NOR16(0x5C0000);
  NOR16(0) = 0x90;
  NOR16(0) = 0x00;
  nor_unmap();
}

bool ez_nor_foreign() {
  // EZ-Flash's kernel writes games from the very beginning.
  uint32_t magic;
  flash_read(ROM_FLASHMETA_ADDR, (uint8_t*)&magic, sizeof(magic));
  return magic != NOR_ENTRY_MAGIC && !flash_check_erased(0, 1024);
}

bool ez_nor_wipe() {
  nor_unprotect();
  // Games are just forgotten. Clear the first sector so that EZ-Flash's kernel does
  // not list any games, since they might get overwritten.
  return flash_erase_sector(0) && flashmgr_wipe(ROM_FLASHMETA_ADDR, FLASH_METADATA_SIZE);
}

bool ez_nor_allocate(uint8_t *blockmap, unsigned nalloc, t_reg_entry *ndata) {
  uint32_t blkm[BMSIZE(NOR_BLOCK_COUNT, uint32_t)] = {0};
  for (unsigned i = 0; i < ndata->gamecnt; i++)
    for (unsigned j = 0; j < MAX_GAME_BLOCKS; j++)
      BM_SET(blkm, ndata->games[i].blkmap[j]);

  // Games must be contiguous. Use the area with less write cycles.
  unsigned cand = 0;
  uint32_t best = ~0U;
  for (unsigned i = 1; i + nalloc <= NOR_BLOCK_COUNT; i++) {
    uint32_t cycles = 0;
    unsigned j;
    for (j = 0; j < nalloc && !BM_TEST(blkm, i + j); j++)
      cycles = MAX(cycles, ndata->wr_cycles[i + j]);
    if (j == nalloc && cycles < best) {
      best = cycles;
      cand = i;
    }
  }
  if (!cand || !nalloc || nalloc > MAX_GAME_BLOCKS)
    return false;

  for (unsigned i = 0; i < nalloc; i++) {
    blockmap[i] = cand + i;
    ndata->wr_cycles[cand + i]++;
  }
  return true;
}

// The ROM is loaded to a PSRAM window (in 8MiB pieces), where it's patched, and then
// it's written to the NOR.
#define STAGE_WINDOW   1             // Window zero contains all our assets.

NOINLINE
unsigned ez_nor_write_game(
  const char *fn, uint32_t fs, const t_rom_header *hdr, const t_patch *ptch,
  bool rtc_patches, const t_nor_layout *layout, const uint32_t *cheats,
  unsigned startblk, unsigned numblks, uint8_t *attrs, progress_fn progress
) {
  const uint32_t romsz = layout->romsize, trampoff = layout->trampoff;
  if (!startblk || !flashinfo.size || romsz > numblks * NOR_BLOCK_SIZE || startblk + numblks > NOR_BLOCK_COUNT)
    return ERR_FLASH_OP;

  FIL fd;
  if (FR_OK != f_open(&fd, fn, FA_READ))
    return ERR_LOAD_BADROM;

  nor_unprotect();

  uint32_t buf[COPY_BS / 4];
  unsigned err = 0;
  for (uint32_t base = 0; base < romsz && !err; base += EZ_PSRAM_WINSIZE) {
    const uint32_t piece = MIN(EZ_PSRAM_WINSIZE, ROUND_UP2(romsz - base, NOR_SECTOR));

    // Load the ROM (first half of the progress bar), pad it with 0xFF.
    for (uint32_t off = 0; off < piece && !err; off += COPY_BS) {
      if (progress && !(off & (NOR_SECTOR - 1)))
        progress((base + off / 2) >> 10, romsz >> 10);

      const uint32_t absoff = base + off;
      const unsigned toread = absoff < fs ? MIN(COPY_BS, fs - absoff) : 0;
      UINT rdbytes;
      memset(buf, 0xFF, sizeof(buf));
      if (toread && (FR_OK != f_read(&fd, buf, toread, &rdbytes) || rdbytes != toread))
        err = ERR_LOAD_BADROM;
      ez_psram_write(STAGE_WINDOW * EZ_PSRAM_WINSIZE + off, buf, sizeof(buf));
    }
    if (err)
      break;

    // Apply all the necessary patches.
    ez_set_psram_window(STAGE_WINDOW);
    if (!base) {
      if (ez_special_prepare((void*)EZ_PSRAM_WINDOW, fs, hdr->gcode, ptch) & EZSPECIAL_MANUALSAVE)
        *attrs |= GATTR_EZMANUALSAVE;
    }
    if (ptch)
      patch_apply_rom((uint8_t*)EZ_PSRAM_WINDOW, piece, base, false, ptch, rtc_patches, trampoff ? GBA_ROM_BASE + trampoff : 0, 0);
    ez_special_apply((void*)EZ_PSRAM_WINDOW, base, piece);
    if (!base)
      fix_gba_header((uint16_t*)EZ_PSRAM_WINDOW);
    ez_set_psram_window(0);
    if (trampoff >= base && trampoff - base < piece && trampoff) {
      uint32_t tramp[EZ_TRAMP_SPACE / 4];
      memset(tramp, 0xFF, sizeof(tramp));
      memcpy(tramp, ez_trampoline, ez_trampoline_size);
      if (layout->cheatsize) {
        tramp[EZ_NORCHEATS_WORD] = EZ_NORCHEATS_MAGIC;
        tramp[EZ_NORCHEATS_WORD + 1] = layout->cheatoff;
      }
      ez_psram_write(STAGE_WINDOW * EZ_PSRAM_WINSIZE + trampoff - base, tramp, sizeof(tramp));
    }
    for (uint32_t i = 0; i < layout->cheatsize; i += 4) {
      const uint32_t addr = layout->cheatoff + i;
      if (addr >= base && addr - base < piece) {
        // The first word is the next IRQ handler
        const uint32_t w = i ? cheats[i / 4] : GBA_ROM_BASE + trampoff + EZ_TRAMP_HANDLER_OFF;
        ez_psram_write(STAGE_WINDOW * EZ_PSRAM_WINSIZE + addr - base, &w, sizeof(w));
      }
    }

    // Erase and program each sector, and verify it.
    for (uint32_t off = 0; off < piece && !err; off += NOR_SECTOR) {
      if (progress)
        progress((base + piece / 2 + off / 2) >> 10, romsz >> 10);

      const uint32_t addr = startblk * NOR_BLOCK_SIZE + base + off;
      if (!flash_check_erased(addr, NOR_SECTOR) && !flash_erase_sector(addr))
        err = ERR_FLASH_OP;

      for (unsigned i = 0; i < NOR_SECTOR && !err; i += COPY_BS) {
        ez_set_psram_window(STAGE_WINDOW);
        dma_memcpy32(buf, (void*)(EZ_PSRAM_WINDOW + off + i), COPY_BS / 4);
        ez_set_psram_window(0);
        if (!flash_program(addr + i, (uint8_t*)buf, COPY_BS) ||
            !flash_verify(addr + i, (uint8_t*)buf, COPY_BS))
          err = ERR_FLASH_OP;
      }
    }
  }

  f_close(&fd);
  return err;
}

NOINLINE
bool ez_nor_update(uint32_t addr, uint32_t psram_offset, uint32_t size) {
  uint32_t buf[COPY_BS / 4];
  bool prepared = false;
  for (uint32_t s = 0; s < size; s += NOR_SECTOR) {
    const unsigned secsize = MIN(NOR_SECTOR, size - s);
    // First pass: check whether it's any different. Then program it.
    bool same = true;
    for (unsigned pass = 0; pass < 2 && (!pass || !same); pass++) {
      if (pass) {
        if (!prepared)
          nor_unprotect();
        prepared = true;
        if (!flash_check_erased(addr + s, NOR_SECTOR) && !flash_erase_sector(addr + s))
          return false;
      }
      for (unsigned i = 0; i < secsize && (pass || same); i += COPY_BS) {
        const uint32_t src = psram_offset + s + i;
        const unsigned chunk = ROUND_UP2(MIN(COPY_BS, secsize - i), 32);
        ez_set_psram_window(src / EZ_PSRAM_WINSIZE);
        dma_memcpy32(buf, (void*)(EZ_PSRAM_WINDOW + src % EZ_PSRAM_WINSIZE), chunk / 4);
        ez_set_psram_window(0);
        if (!pass)
          same = flash_verify(addr + s + i, (uint8_t*)buf, chunk);
        else if (!flash_program(addr + s + i, (uint8_t*)buf, chunk) ||
                 !flash_verify(addr + s + i, (uint8_t*)buf, chunk))
          return false;
      }
    }
  }
  return true;
}

// Backs up the chip that contains the bootloader (first 64KiB) and the kernel (2MiB
// starting at 256KiB), as described in EZ-Flash's documentation. Read only!
#define KCHIP_SIZE       (8*1024*1024)
#define KERNEL_OFFSET    (256*1024)
#define KERNEL_MAXSIZE   (2*1024*1024)
#define PAGE_BOOTLOADER  0x8000            // Maps the full chip at 0x08000000

static void kchip_read(uint32_t *buf, uint32_t offset) {
  ez_set_rompage(PAGE_BOOTLOADER);
  dma_memcpy32(buf, (void*)(0x08000000 + offset), COPY_BS / 4);
  ez_set_rompage(EZ_PAGE_KERNEL);
}

static bool kchip_dump(const char *fn, uint32_t offset, uint32_t size, progress_fn progress) {
  FIL fd;
  if (FR_OK != f_open(&fd, fn, FA_WRITE | FA_CREATE_NEW))
    return false;         // Never overwrite any previous backup.

  uint32_t buf[COPY_BS / 4];
  bool ok = true;
  for (uint32_t i = 0; i < size && ok; i += COPY_BS) {
    if (progress && !(i & 0x1FFFF))
      progress(i >> 10, size >> 10);
    UINT wrbytes;
    kchip_read(buf, offset + i);
    ok = FR_OK == f_write(&fd, buf, COPY_BS, &wrbytes) && wrbytes == COPY_BS;
  }
  ok &= FR_OK == f_close(&fd);

  // Read it back, a bad backup is worse than having none.
  ok = ok && FR_OK == f_open(&fd, fn, FA_READ);
  if (ok) {
    for (uint32_t i = 0; i < size && ok; i += 1024) {
      uint32_t tmp[1024 / 4];
      UINT rdbytes;
      if (!(i % COPY_BS))
        kchip_read(buf, offset + i);
      ok = FR_OK == f_read(&fd, tmp, 1024, &rdbytes) && rdbytes == 1024 &&
           !memcmp(tmp, &buf[(i % COPY_BS) / 4], 1024);
    }
    f_close(&fd);
  }
  if (!ok)
    f_unlink(fn);
  return ok;
}

NOINLINE
bool ez_backup_kernel(char *kernelfn, progress_fn progress) {
  char chipfn[64];
  unsigned n = 1;
  f_mkdir(SUPERFW_DIR);
  do {
    npf_snprintf(kernelfn, 64, SUPERFW_DIR "/ezkernel-backup%u.bin", n);
    npf_snprintf(chipfn, sizeof(chipfn), SUPERFW_DIR "/omega-chip%u.bin", n);
  } while ((check_file_exists(kernelfn) || check_file_exists(chipfn)) && ++n < 10);

  // Skip any blank space after the kernel.
  uint32_t ksize = KERNEL_MAXSIZE;
  while (ksize) {
    uint32_t buf[COPY_BS / 4];
    kchip_read(buf, KERNEL_OFFSET + ksize - COPY_BS);
    unsigned i = 0;
    while (i < COPY_BS / 4 && buf[i] == 0xFFFFFFFF)
      i++;
    if (i < COPY_BS / 4)
      break;
    ksize -= COPY_BS;
  }

  return ksize && kchip_dump(kernelfn, KERNEL_OFFSET, ksize, NULL) &&
         kchip_dump(chipfn, 0, KCHIP_SIZE, progress);
}
