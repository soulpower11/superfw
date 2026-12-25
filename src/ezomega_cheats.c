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

// Support for EZ-Flash's cheat files (and their cheat library). They look like this:
//
//   [Infinite lives]
//   ON=41D34,4;1E90,63,0
//   [Weapons]
//   Sword=...
//   Axe=...
//   [GameInfo]
//
// Values are just bytes (in hex) to write at some address and the following ones. The
// address is an offset in EWRAM, or in IWRAM starting at 0x40000.

#include <stddef.h>
#include <string.h>
#include <strings.h>

#include "cheats.h"
#include "common.h"
#include "compiler.h"
#include "config.h"
#include "ezomega.h"
#include "nanoprintf.h"
#include "util.h"
#include "fatfs/ff.h"

#pragma GCC optimize ("Os")

#define EZ_CHEATS_PATH      "/CHEAT/"

#define MAX_CODES           254              // Must fit in 8 bits (including the end mark)
#define MAX_RUN             180              // Biggest "super code" (90 half words)
#define MAX_TOKEN           64

// Codebreaker opcodes (see cheat_exec.S)
#define OPC_WRITE8          (3 * 2)
#define OPC_BUFFER          (5 * 2)
#define OPC_WRITE16         (8 * 2)

typedef struct {
  // Current cheat
  unsigned numcodes;
  bool valid;
  // Consecutive bytes, to be written together
  uint32_t run_addr;
  unsigned run_size;
  // Value parser
  uint32_t addr, num;
  unsigned digits;
  bool has_addr;
  // Buffers, not cleared (must be the last ones)
  uint8_t run[MAX_RUN];
  t_cheat_predec codes[MAX_CODES + 1];
} t_ezcheat;

static void add_code(t_ezcheat *c, uint8_t opcode, uint32_t addr, uint16_t value, const uint8_t *data, unsigned size) {
  const unsigned extra = (size + 5) / 6;     // Each entry contains three half words.
  if (c->numcodes + 1 + extra > MAX_CODES) {
    c->valid = false;
    return;
  }
  c->codes[c->numcodes++] = (t_cheat_predec){
    .opcode = opcode, .blen = (1 + extra) * 8, .value = value, .address = addr };
  for (unsigned i = 0; i < extra; i++) {
    memset(&c->codes[c->numcodes], 0, 8);
    memcpy(&c->codes[c->numcodes++], &data[i * 6], MIN(6, size - i * 6));
  }
}

static void flush_run(t_ezcheat *c) {
  const uint8_t *p = c->run;
  uint32_t addr = c->run_addr;
  unsigned size = c->run_size;
  c->run_size = 0;

  if (size && (addr & 1)) {
    add_code(c, OPC_WRITE8, addr++, *p++, NULL, 0);
    size--;
  }
  if (size >= 6) {
    const unsigned bsize = size & ~1U;
    add_code(c, OPC_BUFFER, addr, bsize / 2, p, bsize);
    addr += bsize; p += bsize; size -= bsize;
  }
  for (; size >= 2; addr += 2, p += 2, size -= 2)
    add_code(c, OPC_WRITE16, addr, p[0] | (p[1] << 8), NULL, 0);
  if (size)
    add_code(c, OPC_WRITE8, addr, *p, NULL, 0);
}

static void add_byte(t_ezcheat *c, uint32_t addr, uint8_t value) {
  // Be nice and allow regular addresses too.
  addr = (addr >> 24) == 2 || (addr >> 24) == 3 ? addr :
         addr >= 0x40000 ? 0x03000000 | (addr & 0x7FFF) : 0x02000000 | addr;

  if (c->run_size && (c->run_size == MAX_RUN || addr != c->run_addr + c->run_size))
    flush_run(c);
  if (!c->run_size)
    c->run_addr = addr;
  c->run[c->run_size++] = value;
}

static void parse_value(t_ezcheat *c, char ch) {
  const unsigned v = ch >= '0' && ch <= '9' ? ch - '0' :
                     ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 :
                     ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : 16;
  if (v < 16) {
    c->num = (c->num << 4) | v;
    c->digits++;
  }
  else if (ch == ',' || ch == ';') {
    if (c->digits) {
      if (c->has_addr)
        add_byte(c, c->addr++, c->num);
      else
        c->addr = c->num;
      c->has_addr = true;
    }
    if (ch == ';')
      c->has_addr = false;
    c->num = c->digits = 0;
  }
  else if (ch != ' ' && ch != '\t' && ch != '\r')
    c->valid = false;
}

// Titles must be valid UTF-8. Some files use other encodings, just get rid of that.
static void clean_title(char *s) {
  while (*s) {
    const uint8_t c = *s;
    const unsigned len = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : 0;
    unsigned i = 1;
    while (i < len && (s[i] & 0xC0) == 0x80)
      i++;
    if (len && i == len)
      s += len;
    else
      *s++ = '?';
  }
}

static char *trim(char *s) {
  while (*s == ' ' || *s == '\t')
    s++;
  unsigned len = strlen(s);
  while (len && (s[len-1] == ' ' || s[len-1] == '\t' || s[len-1] == '\r'))
    s[--len] = 0;
  return s;
}

typedef struct {
  FIL fd;
  uint8_t buf[512];
  UINT pos, size;
} t_reader;

static int next_char(t_reader *r) {
  if (r->pos >= r->size) {
    r->pos = 0;
    if (FR_OK != f_read(&r->fd, r->buf, sizeof(r->buf), &r->size) || !r->size) {
      r->size = 0;
      return -1;
    }
  }
  return r->buf[r->pos++];
}

// Writes the cheat (if there is any), returns the number of bytes used (or negative).
static int finish_cheat(t_ezcheat *c, const char *section, const char *key, uint8_t *buffer, unsigned maxsize) {
  parse_value(c, ';');
  flush_run(c);
  if (!c->valid || !c->numcodes)
    return 0;

  t_cheathdr_ext hdr;
  memset(&hdr, 0, sizeof(hdr));
  if (!strcasecmp(key, "ON"))
    strbcpy(hdr.title, section, sizeof(hdr.title));
  else
    npf_snprintf(hdr.title, sizeof(hdr.title), "%s: %s", section, key);
  clean_title(hdr.title);

  memset(&c->codes[c->numcodes++], 0, sizeof(c->codes[0]));     // End mark
  hdr.h.slen = (strlen(hdr.title) + 1 + 3) / 4;
  hdr.h.codelen = c->numcodes;
  const unsigned hsize = sizeof(t_cheathdr) + hdr.h.slen * 4;
  const unsigned csize = c->numcodes * 8;
  if (hsize + csize > maxsize)
    return -1;
  memcpy32(buffer, &hdr, hsize);
  memcpy32(&buffer[hsize], c->codes, csize);
  return hsize + csize;
}

// Same as open_read_cheats (it's called for any other format).
NOINLINE
int ez_read_cheats(uint8_t *buffer, unsigned maxsize, const char *fn) {
  t_reader r;
  r.pos = r.size = 0;
  if (FR_OK != f_open(&r.fd, fn, FA_READ))
    return -1;

  t_ezcheat c;
  char section[MAX_TOKEN] = {0}, key[MAX_TOKEN] = {0};
  bool incheat = false, comment = false, isez = false, end = false;
  unsigned size = 4, count = 0;

  while (!end) {
    // Read the first part of a line
    char token[MAX_TOKEN + 1];
    unsigned len = 0;
    int ch;
    while ((ch = next_char(&r)) >= 0 && ch != '\n') {
      if (!len && (ch == ' ' || ch == '\t' || ch == '\r' || ch >= 0x80))
        continue;                    // Skip spaces, and the UTF-8 BOM.
      const bool insection = len && token[0] == '[';
      if (len < MAX_TOKEN)
        token[len++] = ch;
      if (insection ? ch == ']' : (ch == '=' || ch == ',' || ch == ';'))
        break;
    }
    token[len] = 0;

    const bool iscomment = comment || token[0] == '#' || token[0] == '/' || token[0] == '=';
    if (comment || !strncmp(token, "/*", 2))
      comment = strstr(token, "*/") == NULL;
    const bool issection = !iscomment && token[0] == '[';
    const bool iskey = !iscomment && !issection && ch == '=';
    end = ch < 0 || !strncmp(token, "--", 2);

    if (!isez && !iscomment && token[0]) {
      if (!issection)
        break;                       // This is some other file format
      isez = true;
    }

    // Any of those mean that the previous cheat is over.
    if (incheat && (issection || iskey || iscomment || end)) {
      if (end && ch < 0 && !iscomment)
        for (unsigned i = 0; i < len; i++)
          parse_value(&c, token[i]);
      const int ret = finish_cheat(&c, section, key, &buffer[size], maxsize - size);
      if (ret < 0)
        break;                       // No more space, use whatever we have.
      size += ret;
      count += ret ? 1 : 0;
      incheat = false;
    }

    if (issection) {
      char *p = strchr(token, ']');
      if (p)
        *p = 0;
      strbcpy(section, trim(&token[1]), sizeof(section));
      if (!strcasecmp(section, "GameInfo"))
        break;                       // There are no more cheats
    }
    else if (iskey) {
      token[len - 1] = 0;
      strbcpy(key, trim(token), sizeof(key));
      memset(&c, 0, offsetof(t_ezcheat, run));
      c.valid = incheat = true;
    }
    else if (incheat) {
      // Values might be split in several lines
      for (unsigned i = 0; i < len; i++)
        parse_value(&c, token[i]);
    }

    // Consume the rest of the line
    const bool isvalue = incheat && !iscomment && !issection;
    while (ch >= 0 && ch != '\n' && (ch = next_char(&r)) >= 0 && ch != '\n')
      if (isvalue)
        parse_value(&c, ch);
    if (ch < 0) {
      if (incheat) {
        const int ret = finish_cheat(&c, section, key, &buffer[size], maxsize - size);
        size += MAX(ret, 0);
        count += ret > 0 ? 1 : 0;
      }
      break;
    }
  }
  f_close(&r.fd);

  if (!isez)
    return open_read_cheats(buffer, maxsize, fn);
  *(uint32_t*)buffer = count;
  return count ? size : -1;
}

// Finds a file for this game in EZ-Flash's cheat library: some file contains a list of
// (game code, file number) pairs, with the number written as four digits.
static bool find_library_file(const char *gcode, char *path, unsigned size) {
  FIL fd;
  uint32_t code, buf[512 / 4];
  memcpy(&code, gcode, sizeof(code));
  if (!code || FR_OK != f_open(&fd, EZ_CHEATS_PATH "GameID2cht.bin", FA_READ))
    return false;

  bool found = false;
  UINT rd;
  while (!found && FR_OK == f_read(&fd, buf, sizeof(buf), &rd) && rd >= 8)
    for (unsigned i = 0; i + 1 < rd / 4 && !found; i += 2)
      if (buf[i] == code) {
        const uint8_t *d = (uint8_t*)&buf[i + 1];
        const unsigned num = (d[0] - '0') * 1000 + (d[1] - '0') * 100 + (d[2] - '0') * 10 + (d[3] - '0');
        if (num < 10000)
          npf_snprintf(path, size, EZ_CHEATS_PATH "Eng/%04u/%04u.cht", MIN(num / 200 * 200, 2800), num);
        found = true;
      }
  f_close(&fd);
  return found && check_file_exists(path);
}

// Looks for cheats in all the possible places, returns the size of the cheats (or negative)
int ez_find_cheats(const char *fn, const char *gcode, uint8_t version, char *path, unsigned pathsize, uint8_t *buffer, unsigned maxsize) {
  for (unsigned i = 0; i < 4; i++) {
    bool found = true;
    if (i == 0 || i == 2) {
      // Next to the ROM, or with the same name in EZ-Flash's directory
      strcpy(path, i ? EZ_CHEATS_PATH : fn);
      if (i)
        strcat(path, file_basename(fn));
      replace_extension(path, ".cht");
    }
    else if (i == 1)
      npf_snprintf(path, pathsize, CHEATS_PATH "%c%c%c%c-%02x.cht", gcode[0], gcode[1], gcode[2], gcode[3], version);
    else
      found = find_library_file(gcode, path, pathsize);

    if (found && check_file_exists(path)) {
      const int ret = ez_read_cheats(buffer, maxsize, path);
      if (ret > 0)
        return ret;
    }
  }
  return -1;
}

unsigned ez_trim_cheats(uint8_t *buffer, unsigned size, unsigned maxcnt, bool (*fits)(unsigned size)) {
  // Find the maximum size that fits first, checking that is a bit slow.
  unsigned minsz = fits ? 0 : size, maxsz = size;
  while (fits && minsz < maxsz) {
    const unsigned mid = (minsz + maxsz + 1) / 2;
    if (fits(mid))
      minsz = mid;
    else
      maxsz = mid - 1;
  }

  unsigned off = 4, count = 0;
  while (off < size && count < maxcnt) {
    const t_cheathdr *h = (t_cheathdr*)&buffer[off];
    const unsigned next = off + sizeof(t_cheathdr) + h->slen * 4 + h->codelen * 8;
    if (next > minsz)
      break;
    off = next;
    count++;
  }
  *(uint32_t*)buffer = count;
  return count ? off : 0;
}

// The cheats written along with NOR games: the code that runs them and a list of cheats, just
// their size and codes. An 0xFFFFFFFF size marks the end.
unsigned ez_norcheats_build(const uint8_t *cheats, unsigned size, uint32_t *out, unsigned maxsize) {
  unsigned outsize = ez_norcheats_size, count = 0;
  if (!size || outsize + 4 > maxsize)
    return 0;
  if (out)
    memcpy32(out, ez_norcheats, outsize);

  for (unsigned off = 4; off < size && count < EZ_MAX_CHEAT_BITS; count++) {
    const t_cheathdr *h = (t_cheathdr*)&cheats[off];
    const unsigned csize = h->codelen * 8;
    if (outsize + csize + 8 > maxsize)
      break;
    if (out) {
      out[outsize / 4] = csize;
      memcpy32(&out[outsize / 4 + 1], &h->data[h->slen * 4], csize);
    }
    outsize += csize + 4;
    off += sizeof(t_cheathdr) + h->slen * 4 + csize;
  }
  if (out)
    out[outsize / 4] = 0xFFFFFFFF;
  return count ? outsize + 4 : 0;
}

// Drops any cheats that are not in that list, and sets the index for the other ones. Cheat
// files might have changed after writing the game to NOR. Returns the new size.
unsigned ez_norcheats_match(uint8_t *cheats, unsigned size, const uint32_t *block, unsigned blocksize) {
  unsigned outoff = 4, count = 0;
  for (unsigned off = 4; off < size; ) {
    t_cheathdr *h = (t_cheathdr*)&cheats[off];
    const unsigned csize = h->codelen * 8;
    const unsigned total = sizeof(t_cheathdr) + h->slen * 4 + csize;
    off += total;

    unsigned boff = ez_norcheats_size / 4;
    for (unsigned n = 0; n < EZ_MAX_CHEAT_BITS && boff < blocksize / 4; n++) {
      const uint32_t bsize = block[boff++];
      if (bsize > 255 * 8 || boff + bsize / 4 > blocksize / 4)
        break;
      if (bsize == csize && !memcmp(&block[boff], &h->data[h->slen * 4], csize)) {
        // Do not use byte writes, since this lives in PSRAM.
        *(volatile uint16_t*)&h->enabled = n << 8;
        if (outoff != off - total)
          for (unsigned i = 0; i < total; i += 4)
            *(uint32_t*)&cheats[outoff + i] = ((uint32_t*)h)[i / 4];
        outoff += total;
        count++;
        break;
      }
      boff += bsize / 4;
    }
  }
  *(uint32_t*)cheats = count;
  return count ? outoff : 0;
}
