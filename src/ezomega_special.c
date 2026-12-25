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
// Games that need patches to work in the Omega, regardless of the patch database.
// This mimics what EZ-Flash's kernel does for each of them.

#include <stdint.h>
#include <string.h>

#include "common.h"
#include "ezomega.h"

typedef struct {
  char gcode[5];
  uint32_t hooks[5];             // Function epilogues to replace.
  uint8_t entries[5];            // Payload entrypoint for each hook.
  uint32_t payload_addr;
  const uint32_t *payload;
  uint16_t payload_size;
  uint16_t mod_offset;           // Payload word to overwrite (if any).
  uint32_t mod_value;
} t_fe_patch;

#include "ezomega_special_data.h"

#define MAX_WRITES          16

typedef struct {
  uint32_t addr;
  uint32_t size;                 // If zero this is a value
  uint32_t value;
  const uint32_t *data;
} t_rom_write;

static t_rom_write writes[MAX_WRITES];
static unsigned nwrites;

static void add_data(uint32_t addr, const uint32_t *data, unsigned size) {
  if (nwrites < MAX_WRITES)
    writes[nwrites++] = (t_rom_write){ .addr = addr, .size = size, .data = data };
}
static void add_w32(uint32_t addr, uint32_t value) {
  if (nwrites < MAX_WRITES)
    writes[nwrites++] = (t_rom_write){ .addr = addr, .size = 4, .value = value };
}
static void add_w16(uint32_t addr, uint16_t value) {
  if (nwrites < MAX_WRITES)
    writes[nwrites++] = (t_rom_write){ .addr = addr, .size = 2, .value = value };
}

static const t_fe_patch *find_fe(const uint8_t *gcode) {
  for (unsigned i = 0; i < ARRAY_SIZE(fe_patches); i++)
    if (!memcmp(gcode, fe_patches[i].gcode, 4))
      return &fe_patches[i];
  return NULL;
}

uint32_t ez_effective_romsize(const uint8_t *gcode, uint32_t fs) {
  const t_fe_patch *fe = find_fe(gcode);
  return fe ? MAX(fs, fe->payload_addr + ROUND_UP2(fe->payload_size, 256)) : fs;
}

// Fire Emblem games write to SRAM all the time. They must tell the cart when to
// write it to the SD card, instead of having it monitor any changes.
static bool patch_fire_emblem(const t_fe_patch *fe, const volatile uint16_t *rom) {
  // The hooks replace the function return code (8 bytes), check that it is really
  // there. Otherwise this is a different (modified?) game, and would crash.
  for (unsigned i = 0; i < 5; i++) {
    const volatile uint16_t *p = &rom[fe->hooks[i] / 2];
    if (p[2] != 0x4700 && p[3] != 0x4700)    // bx r0
      return false;
  }

  for (unsigned i = 0; i < 5; i++) {
    add_w32(fe->hooks[i], 0x47004800);       // ldr r0, [pc]; bx r0
    add_w32(fe->hooks[i] + 4, GBA_ROM_BASE + fe->payload_addr + fe->entries[i]);
  }
  add_data(fe->payload_addr, fe->payload, fe->payload_size);
  if (fe->mod_offset)
    add_w32(fe->payload_addr + fe->mod_offset, fe->mod_value);
  return true;
}

// Classic NES series / Famicom Mini games. They have some anti-copy measures.
static bool patch_nes(const volatile uint32_t *rom, uint32_t fs) {
  static const uint32_t sig[] = {
    0xe8b503d3, 0xe129f007, 0xe281deba, 0xe129f008, 0xe281debe,
    0xe129f009, 0xe281dc0b, 0xe92d0003, 0xef110000, 0xe8bd8001
  };

  if (fs > 1024*1024 || (rom[0] >> 24) != 0xEA)
    return false;
  const uint32_t idx = (rom[0] & 0xFFFFFF) + 2;
  if (idx >= 0xFF000 / 4)
    return false;

  const uint32_t first = rom[idx];
  if (first != 0xe28f503c && first != 0xe28f5040)
    return false;
  for (unsigned i = 0; i < ARRAY_SIZE(sig); i++)
    if (rom[idx + 1 + i] != sig[i])
      return false;

  const uint32_t faddr = rom[idx + (first == 0xe28f503c ? 17 : 18)];
  add_w32(36 + idx * 4, 0xea000000 | (0x3fdf5 - idx));
  add_data(0xff800, nes_payload, sizeof(nes_payload));
  add_w32(0xff840, faddr);

  const uint32_t fidx = (faddr - GBA_ROM_BASE) / 4;
  if (fidx && fidx <= 1024*1024 / 4 && rom[fidx - 1] == 0x3032)
    add_w32(0xff86c, 0x060000f8);
  return true;
}

static void patch_misc(const uint8_t *gcode, const volatile uint32_t *rom, const t_patch *ptch) {
  static const uint32_t dbz_offs[] = { 0x356, 0x35e, 0x37e, 0x382 };
  static const uint32_t dbz_offs_eu[] = {
    0x33C, 0x340, 0x356, 0x35A, 0x35E, 0x384, 0x388, 0x494C, 0x4950, 0x4978, 0x497C, 0x998E, 0x9992 };
  static const uint32_t topgun_offs[] = {
    0x88814, 0x88932, 0x88938, 0x8893C, 0x8897C, 0x88982, 0x88986, 0x88988 };

  if (!memcmp(gcode, "2GBP", 4)) {
    for (unsigned i = 0; i < 0x100; i++)
      if (rom[i] == 0x3000000 && rom[i+1] == 0x8000)
        add_w32((i + 1) * 4, 0x7FF0);
  }

  // The rest are anti-copy patches, only needed if the database has none.
  if (ptch && ptch->prot_ops)
    return;

  if (!memcmp(gcode, "BFLE", 4)) {
    for (unsigned i = 0; i < ARRAY_SIZE(dbz_offs); i++)
      add_w16(dbz_offs[i] + 0x40000, 0);
    add_w16(0xbb9016, 0x1001);
  }
  else if (!memcmp(gcode, "ALGE", 4)) {
    for (unsigned i = 0; i < ARRAY_SIZE(dbz_offs); i++)
      add_w16(dbz_offs[i], 0);
  }
  else if (!memcmp(gcode, "ALGP", 4)) {
    for (unsigned i = 0; i < ARRAY_SIZE(dbz_offs_eu); i++)
      add_w16(dbz_offs_eu[i], 0x46c0);
  }
  else if (!memcmp(gcode, "ALFP", 4))
    add_w16(0x6f42b2, 0x1001);
  else if (!memcmp(gcode, "ALFE", 4))
    add_w16(0x3b8e9e, 0x1001);
  else if (!memcmp(gcode, "ALFJ", 4))
    add_w16(0x3fc8f6, 0x1001);
  else if (!memcmp(gcode, "A2YE", 4)) {
    add_w16(0x88816, 0x3401);
    for (unsigned i = 0; i < ARRAY_SIZE(topgun_offs); i++)
      add_w16(topgun_offs[i], 0x46c0);
  }
}

unsigned ez_special_prepare(const void *rom, uint32_t fs, const uint8_t *gcode, const t_patch *ptch) {
  nwrites = 0;

  const t_fe_patch *fe = find_fe(gcode);
  if (fe && fs > 0x100000)
    return patch_fire_emblem(fe, (uint16_t*)rom) ? EZSPECIAL_MANUALSAVE : 0;

  if (patch_nes((uint32_t*)rom, fs))
    return EZSPECIAL_MIRROR;

  patch_misc(gcode, (uint32_t*)rom, ptch);
  return 0;
}

void ez_special_apply(void *buffer, uint32_t baseaddr, uint32_t size) {
  for (unsigned i = 0; i < nwrites; i++) {
    const uint16_t *src = writes[i].data ? (uint16_t*)writes[i].data : (uint16_t*)&writes[i].value;
    for (unsigned j = 0; j < writes[i].size; j += 2) {
      const uint32_t addr = writes[i].addr + j;
      if (addr >= baseaddr && addr < baseaddr + size)
        ((volatile uint16_t*)buffer)[(addr - baseaddr) / 2] = src[j / 2];
    }
  }
}
