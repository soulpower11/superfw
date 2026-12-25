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

// Drop-in replacement for supercard_driver.c, supercard_sd.c, supercard_io.S
// and flash.c for the EZ-Flash Omega. The cart's FPGA speaks the SD protocol.
//
// All flash functions are inert stubs, on purpose: 0x08000000 is the Omega's
// kernel flash, and nothing in this port may ever write to it.

#include <string.h>

#include "gbahw.h"
#include "ezomega.h"
#include "supercard_driver.h"
#include "supercard_sd.h"

// The in-game menu must not use DMA, the game might have some DMA setup going on.
#ifdef NO_SUPERCARD_INIT
static void ez_copy16(volatile void *dst, const volatile void *src, unsigned count) {
  volatile uint16_t *d = (volatile uint16_t*)dst;
  const volatile uint16_t *s = (const volatile uint16_t*)src;
  while (count--)
    *d++ = *s++;
}
#else
  #define ez_copy16(dst, src, count)  dma_memcpy16((void*)(dst), (void*)(src), count)
#endif

#define CART16(addr)         (*(volatile uint16_t *)(addr))

#define EZREG_SDCTRL         0x09400000
#define EZREG_SD_LBA_LO      0x09600000
#define EZREG_SD_LBA_HI      0x09620000
#define EZREG_SD_COUNT       0x09640000
#define EZREG_SPICTRL        0x09660000
#define EZREG_RTC            0x096A0000
#define EZREG_AUTOSAVE       0x096C0000
#define EZREG_BUFCTRL        0x09420000
#define EZREG_RAMPAGE        0x09C00000
#define EZREG_PSRAMPAGE      0x09860000
#define EZREG_ROMPAGE        0x09880000
#define EZ_DATA_ADDR         0x09E00000

#define EZ_SD_OFF            0
#define EZ_SD_DATA           1
#define EZ_SD_STATUS         3

#define EZ_SD_BUSY           0xEEE1
#define EZ_SD_WRITE_FLAG     0x8000
#define EZ_SD_MAXBLOCKS      4
#define EZ_SD_TIMEOUT        0x100000
#define EZ_SD_RETRIES        3

static inline void ez_unlock() {
  CART16(0x09FE0000) = 0xD200;
  CART16(0x08000000) = 0x1500;
  CART16(0x08020000) = 0xD200;
  CART16(0x08040000) = 0x1500;
}

static inline void ez_lock() {
  CART16(0x09FC0000) = 0x1500;
}

static void ez_write_reg(uint32_t addr, uint16_t value) {
  ez_unlock();
  CART16(addr) = value;
  ez_lock();
}

void ez_set_rompage(uint16_t page)         { ez_write_reg(EZREG_ROMPAGE, page); }
void ez_set_psram_window(unsigned winnum)  { ez_write_reg(EZREG_PSRAMPAGE, winnum << 12); }
void ez_set_sdcontrol(uint16_t ctrl)       { ez_write_reg(EZREG_SDCTRL, ctrl); }

void ez_set_rampage(uint16_t page)         { ez_write_reg(EZREG_RAMPAGE, page); }
void ez_set_autosave(uint16_t mode)        { ez_write_reg(EZREG_AUTOSAVE, mode); }
void ez_set_rtc(uint16_t enabled)          { ez_write_reg(EZREG_RTC, enabled); }

void ez_send_table(const uint32_t *table) {
  ez_write_reg(EZREG_BUFCTRL, 1);
  ez_copy16((void*)EZ_DATA_ADDR, table, 512);
  ez_write_reg(EZREG_BUFCTRL, 3);       // Latch the table
  ez_write_reg(EZREG_BUFCTRL, 0);
}

#ifndef NO_SUPERCARD_INIT
extern volatile unsigned frame_count;

// Sends the table and waits for the cart to load the ROM to PSRAM. The cart reports zero
// until it starts, and then one while it's working.
bool ez_send_table_and_load(const uint32_t *table, uint32_t size, void (*progress)(unsigned, unsigned)) {
  ez_write_reg(EZREG_BUFCTRL, 1);
  ez_copy16((void*)EZ_DATA_ADDR, table, 512);
  ez_write_reg(EZREG_BUFCTRL, 3);

  const unsigned start = frame_count;
  bool ok = true;
  while (CART16(EZ_DATA_ADDR) == 0 && ok)
    ok = frame_count - start < 2 * 60;

  // There is no progress information, just make the bar move.
  unsigned last = frame_count;
  while (ok && CART16(EZ_DATA_ADDR) == 1) {
    const unsigned elapsed = frame_count - start;
    ok = elapsed < 60 * 60;
    if (progress && frame_count - last >= 8) {
      last = frame_count;
      progress(elapsed, elapsed + 1 + (size >> 17));
    }
  }

  ez_write_reg(EZREG_BUFCTRL, 0);
  return ok;
}
#endif

void ez_psram_write(uint32_t offset, const void *src, unsigned size) {
  const uint8_t *ptr = (uint8_t*)src;
  while (size) {
    const uint32_t woff = offset % EZ_PSRAM_WINSIZE;
    unsigned chunk = EZ_PSRAM_WINSIZE - woff;
    if (chunk > size)
      chunk = size;
    if (chunk > 64*1024)
      chunk = 64*1024;                  // The DMA count is 16 bit.

    ez_set_psram_window(offset / EZ_PSRAM_WINSIZE);
    ez_copy16((void*)(EZ_PSRAM_WINDOW + woff), ptr, chunk / 2);

    offset += chunk;
    ptr += chunk;
    size -= chunk;
  }
  ez_set_psram_window(0);
}

uint16_t ez_fpga_version() {
  ez_write_reg(EZREG_SPICTRL, 1);
  uint16_t ret = CART16(EZ_DATA_ADDR);
  ez_write_reg(EZREG_SPICTRL, 0);
  return ret;
}

static void ez_delay(unsigned cnt) {
  for (volatile unsigned i = 0; i < cnt; i++);
}

static bool ez_sd_wait() {
  for (unsigned i = 0; i < EZ_SD_TIMEOUT; i++)
    if (CART16(EZ_DATA_ADDR) != EZ_SD_BUSY)
      return true;
  return false;
}

static void ez_sd_command(uint32_t blocknum, uint16_t count) {
  ez_unlock();
  CART16(EZREG_SD_LBA_LO) = blocknum & 0xFFFF;
  CART16(EZREG_SD_LBA_HI) = blocknum >> 16;
  CART16(EZREG_SD_COUNT)  = count;
  ez_lock();
}

// The cart might be busy writing a save on its own, give it time to finish.
static void ez_sd_wait_idle() {
  ez_set_sdcontrol(EZ_SD_STATUS);
  ez_sd_wait();
}

unsigned sdcard_read_blocks(uint8_t *buffer, uint32_t blocknum, unsigned blkcnt) {
  ez_sd_wait_idle();
  ez_set_sdcontrol(EZ_SD_DATA);
  while (blkcnt) {
    const unsigned cnt = blkcnt < EZ_SD_MAXBLOCKS ? blkcnt : EZ_SD_MAXBLOCKS;

    bool ok = false;
    for (unsigned r = 0; r < EZ_SD_RETRIES && !ok; r++) {
      if (r)
        ez_delay(5000);
      ez_sd_command(blocknum, cnt);
      ez_set_sdcontrol(EZ_SD_STATUS);
      ok = ez_sd_wait();
      ez_set_sdcontrol(EZ_SD_DATA);
    }
    if (!ok) {
      ez_set_sdcontrol(EZ_SD_OFF);
      return SD_ERR_READTIMEOUT;
    }

    if (!((uintptr_t)buffer & 1))
      ez_copy16(buffer, (void*)EZ_DATA_ADDR, cnt * 256);
    else {
      // Cannot DMA to odd addresses.
      const volatile uint16_t *src = (volatile uint16_t*)EZ_DATA_ADDR;
      for (unsigned i = 0; i < cnt * 256; i++) {
        uint16_t v = src[i];
        buffer[i*2]   = v;
        buffer[i*2+1] = v >> 8;
      }
    }

    buffer += cnt * 512;
    blocknum += cnt;
    blkcnt -= cnt;
  }
  ez_set_sdcontrol(EZ_SD_OFF);
  return 0;
}

unsigned sdcard_write_blocks(const uint8_t *buffer, uint32_t blocknum, unsigned blkcnt) {
  unsigned ret = 0;
  ez_sd_wait_idle();
  ez_set_sdcontrol(EZ_SD_DATA);
  ez_set_sdcontrol(EZ_SD_STATUS);
  while (blkcnt) {
    const unsigned cnt = blkcnt < EZ_SD_MAXBLOCKS ? blkcnt : EZ_SD_MAXBLOCKS;

    if (!((uintptr_t)buffer & 1))
      ez_copy16((void*)EZ_DATA_ADDR, buffer, cnt * 256);
    else {
      volatile uint16_t *dst = (volatile uint16_t*)EZ_DATA_ADDR;
      for (unsigned i = 0; i < cnt * 256; i++)
        dst[i] = buffer[i*2] | (buffer[i*2+1] << 8);
    }

    ez_sd_command(blocknum, EZ_SD_WRITE_FLAG | cnt);
    if (!ez_sd_wait()) {
      ret = SD_ERR_WRITETIMEOUT;
      break;
    }

    buffer += cnt * 512;
    blocknum += cnt;
    blkcnt -= cnt;
  }
  ez_delay(3000);
  ez_set_sdcontrol(EZ_SD_OFF);
  return ret;
}

// The FPGA takes care of card init, there's no access to the CID/CSD.
unsigned sdcard_init(t_card_info *info) {
  if (info)
    memset(info, 0, sizeof(*info));

  // Ensure the cart is in a known state.
  ez_write_reg(EZREG_SPICTRL, 0);
  ez_write_reg(EZREG_BUFCTRL, 0);
  ez_set_sdcontrol(EZ_SD_OFF);
  ez_set_psram_window(0);
  ez_set_rampage(0);

  // Whoever launched us (EZ-Flash's kernel, or a game that was reset) leaves the cart
  // mirroring the save memory to some file, using its size and sectors. Let it finish
  // any pending write and then disable it. Otherwise setting up the save memory for
  // another game would overwrite that file, and whatever comes after it!
  ez_sd_wait_idle();
  ez_set_sdcontrol(EZ_SD_OFF);
  ez_set_autosave(0);

  // When booted as the cart's kernel the card might need some time.
  uint16_t tmp[256];
  for (unsigned i = 0; i < 20; i++) {
    if (!sdcard_read_blocks((uint8_t*)tmp, 0, 1))
      return 0;
    ez_delay(0x10000);
  }
  return SD_ERR_NO_STARTUP;
}

unsigned sdcard_reinit() { return 0; }
bool sc_issdhc()         { return true; }
uint16_t sc_rca()        { return 0; }

// The kernel page exposes PSRAM (via its window) and SD access at once, so the
// Supercard mapping modes have no equivalent while in the firmware menu.
void set_supercard_mode(unsigned mapped_area, bool write_access, bool sdcard_interface) { }
void write_supercard_mode(uint16_t modebits) { }
