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

// Reduced font pack for the in-game menu.
//
// Most of the font pack is a huge block with CJK ideographs (~670KB). Games that
// use (almost) the full 32MB have little free space, so we only keep the characters
// that the menu actually uses, to leave some space for savestates.

#include <stdint.h>
#include <string.h>

#include "common.h"
#include "compiler.h"
#include "gbahw.h"
#include "ezomega.h"
#include "ingame.h"

#define FLAG_FW16          0x00000001
#define FLAG_COMP          0x80000000
#define GLYPH_SIZE         32            // 16x16 pixel glyphs

#define BIG_BLOCK_CHARS    4096          // Blocks bigger than this get reduced
#define MAX_GLYPHS         224           // The block count must fit in 8 bits.
#define COPY_BS            1024

// Same structures as in font_render.c
typedef struct {
  uint32_t start_char, end_char;
  uint32_t flags;
  uint32_t block_off;
} t_blk;

typedef struct {
  char magic[2];
  uint8_t version;
  uint8_t block_count;
  uint32_t data_size;
  t_blk blks[];
} t_fonthdr;

#define SRC_FONT   ((const t_fonthdr*)ROM_FONTBASE_U8)

static bool is_big_block(const t_blk *b) {
  return (b->flags & FLAG_FW16) && !(b->flags & FLAG_COMP) &&
         b->end_char - b->start_char >= BIG_BLOCK_CHARS;
}

// Calculates the size of the block (offsets are not explicitly sorted).
static uint32_t block_size(unsigned n) {
  uint32_t end = SRC_FONT->data_size - sizeof(t_fonthdr) - SRC_FONT->block_count * sizeof(t_blk);
  for (unsigned i = 0; i < SRC_FONT->block_count; i++)
    if (SRC_FONT->blks[i].block_off > SRC_FONT->blks[n].block_off)
      end = MIN(end, SRC_FONT->blks[i].block_off);
  return end - SRC_FONT->blks[n].block_off;
}

// Whether some previous block is using the same data.
static int shared_with(unsigned n) {
  for (unsigned i = 0; i < n; i++)
    if (SRC_FONT->blks[i].block_off == SRC_FONT->blks[n].block_off)
      return i;
  return -1;
}

// Upper bound, since it does not depend on the used characters.
unsigned ez_small_font_size() {
  unsigned ret = sizeof(t_fonthdr) + MAX_GLYPHS * (sizeof(t_blk) + GLYPH_SIZE);
  for (unsigned i = 0; i < SRC_FONT->block_count; i++) {
    if (!is_big_block(&SRC_FONT->blks[i])) {
      ret += sizeof(t_blk);
      if (shared_with(i) < 0)
        ret += block_size(i);
    }
  }
  return ROUND_UP2(ret, 4);
}

// Finds characters (UTF-8, 3 bytes) in the buffer that belong to some big block.
static unsigned find_glyphs(const uint8_t *data, unsigned size, uint16_t *glyphs, unsigned cnt) {
  for (unsigned i = 0; i + 2 < size && cnt < MAX_GLYPHS; i++) {
    if ((data[i] & 0xF0) != 0xE0 || (data[i+1] & 0xC0) != 0x80 || (data[i+2] & 0xC0) != 0x80)
      continue;
    const uint16_t code = (data[i] << 12) | ((data[i+1] & 0x3F) << 6) | (data[i+2] & 0x3F);

    bool found = false;
    for (unsigned j = 0; j < SRC_FONT->block_count && !found; j++)
      found = is_big_block(&SRC_FONT->blks[j]) &&
              code >= SRC_FONT->blks[j].start_char && code <= SRC_FONT->blks[j].end_char;
    for (unsigned j = 0; j < cnt && found; j++)
      if (glyphs[j] == code)
        found = false;

    if (found)
      glyphs[cnt++] = code;
  }
  return cnt;
}

static void copy_font_data(uint32_t dst, uint32_t srcoff, unsigned size) {
  uint32_t tmp[COPY_BS / 4];
  while (size) {
    const unsigned chunk = MIN(size, COPY_BS);
    dma_memcpy16(tmp, (void*)&ROM_FONTBASE_U8[srcoff], ROUND_UP2(chunk, 2) / 2);
    ez_psram_write(dst, tmp, ROUND_UP2(chunk, 2));
    dst += chunk; srcoff += chunk; size -= chunk;
  }
}

// Writes a font pack to the PSRAM offset. Characters come from the menu itself and
// from the cheat names. Must not be used to write to the first PSRAM window.
NOINLINE
void ez_write_small_font(uint32_t offset, const uint8_t *cheats, unsigned cheats_size) {
  uint16_t glyphs[MAX_GLYPHS];
  unsigned cnt = find_glyphs((uint8_t*)&ingame_menu_payload, ingame_menu_payload_size, glyphs, 0);
  cnt = find_glyphs(cheats, cheats_size, glyphs, cnt);

  union {
    t_fonthdr h;
    uint8_t raw[sizeof(t_fonthdr) + 255 * sizeof(t_blk)];
  } hdr;
  memset(&hdr, 0, sizeof(hdr));

  const unsigned srcbase = sizeof(t_fonthdr) + SRC_FONT->block_count * sizeof(t_blk);
  unsigned numblks = cnt;
  for (unsigned i = 0; i < SRC_FONT->block_count; i++)
    if (!is_big_block(&SRC_FONT->blks[i]))
      numblks++;
  const unsigned dstbase = sizeof(t_fonthdr) + numblks * sizeof(t_blk);

  uint32_t newoff[16];
  unsigned n = 0, off = 0;
  for (unsigned i = 0; i < SRC_FONT->block_count && i < ARRAY_SIZE(newoff); i++) {
    const t_blk b = SRC_FONT->blks[i];
    if (is_big_block(&b))
      continue;

    const int sh = shared_with(i);
    if (sh >= 0)
      newoff[i] = newoff[sh];
    else {
      const unsigned size = block_size(i);
      copy_font_data(offset + dstbase + off, srcbase + b.block_off, size);
      newoff[i] = off;
      off += size;
    }
    hdr.h.blks[n] = b;
    hdr.h.blks[n++].block_off = newoff[i];
  }

  // One tiny block per character.
  for (unsigned i = 0; i < cnt; i++) {
    for (unsigned j = 0; j < SRC_FONT->block_count; j++) {
      const t_blk b = SRC_FONT->blks[j];
      if (is_big_block(&b) && glyphs[i] >= b.start_char && glyphs[i] <= b.end_char) {
        copy_font_data(offset + dstbase + off,
                       srcbase + b.block_off + (glyphs[i] - b.start_char) * GLYPH_SIZE, GLYPH_SIZE);
        hdr.h.blks[n++] = (t_blk){ glyphs[i], glyphs[i], FLAG_FW16, off };
        off += GLYPH_SIZE;
        break;
      }
    }
  }

  hdr.h.magic[0] = 'F';
  hdr.h.magic[1] = 'O';
  hdr.h.version = 1;
  hdr.h.block_count = n;
  hdr.h.data_size = dstbase + off;
  ez_psram_write(offset, &hdr, dstbase);
}
