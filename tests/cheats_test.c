
#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <assert.h>

#include "fatfs/ff.h"
#include "cheats.h"

// Fake FatFS implementation
FRESULT f_open (FIL* fp, const TCHAR* path, BYTE mode) {
  FILE *fd = fopen(path, "rb");
  if (!fd)
    return FR_NO_FILE;

  *(FILE**)fp = fd;
  return FR_OK;
}

FRESULT f_read (FIL* fp, void* buff, UINT btr, UINT* br) {
  FILE *fd = *(FILE**)fp;
  size_t ret = fread(buff, 1, btr, fd);
  if (ret < 0)
    return FR_DISK_ERR;
  *br = ret;
  return FR_OK;
}

FRESULT f_close (FIL* fp) {
  FILE *fd = *(FILE**)fp;
  fclose(fd);
  return FR_OK;
}

const uint32_t cheat4_extra[] = { 0x0101000F, 0x00000002 };  // Code 4 (slide code)
const uint32_t cheat5_extra[] = { 0x78563412, 0x0000CDAB, 0x21436587, 0x00003412 };  // Code 5, copy buffer
const uint32_t cheat6_extra[] = { 0x44332211, 0x0000BBAA };  // Another code 5 (only 2 half words in use)

const t_cheat_predec cheat1[] = {{ .opcode = 3, .blen = 8, .value = 0x0123, .address = 0x0300ABCD}};
const t_cheat_predec cheat2[] = {{ .opcode = 8, .blen = 8, .value = 0xABCD, .address = 0x03123456}};
const t_cheat_predec cheat3[] = {
  { .opcode = 3, .blen = 8, .value = 0x0010, .address = 0x0300AB01},
  { .opcode = 3, .blen = 8, .value = 0x0020, .address = 0x0300AB02},
  { .opcode = 3, .blen = 8, .value = 0x0030, .address = 0x0300AB03},
  { .opcode = 3, .blen = 8, .value = 0x0040, .address = 0x0300AB04},
};
const t_cheat_predec cheat4[] = {{ .opcode = 4, .blen = 16, .value = 0x0101, .address = 0x03002C2E}};
const t_cheat_predec cheat5[] = {{ .opcode = 5, .blen = 24, .value = 0x0006, .address = 0x03002C2E }};
const t_cheat_predec cheat6[] = {
  { .opcode = 5, .blen = 16, .value = 0x0002, .address = 0x03002C2A },
  { 0 },
  { .opcode = 8, .blen = 8, .value = 0x00FF, .address = 0x03001000 },
};

const struct {
  const char *title;
  unsigned num_codes;
  const t_cheat_predec *codes;
  const uint32_t *extra;
  unsigned num_extra;
} expected [] = {
  { "First cheat title", 1, cheat1 },
  { "Second cheat", 1, cheat2 },
  { "Third cheat", 4, cheat3 },
  { "Some real char using a slide code", 2, cheat4, cheat4_extra, 2 },
  { "Buffer write cheat", 3, cheat5, cheat5_extra, 4 },
  { "Write 2", 3, cheat6, cheat6_extra, 2 },
};

// EZ-Flash's cheat files (values are the memory contents after running the cheats)
unsigned ez_trim_cheats(uint8_t *buffer, unsigned size, unsigned maxcnt, bool (*fits)(unsigned size));
unsigned ez_norcheats_build(const uint8_t *cheats, unsigned size, uint32_t *out, unsigned maxsize);
unsigned ez_norcheats_match(uint8_t *cheats, unsigned size, const uint32_t *block, unsigned blocksize);
const uint32_t ez_norcheats[4] = { 1, 2, 3, 4 }, ez_norcheats_size = 16;
int ez_read_cheats(uint8_t *buffer, unsigned maxsize, const char *fn);
bool check_file_exists(const char *fn) { return false; }

static uint8_t ewram[256*1024], iwram[32*1024];

static uint8_t *memptr(uint32_t addr) {
  assert((addr >> 24) == 2 || (addr >> 24) == 3);
  return (addr >> 24) == 2 ? &ewram[addr & 0x3FFFF] : &iwram[addr & 0x7FFF];
}

// Runs the n-th cheat, returns the number of bytes that it writes (or negative if there's no such cheat).
static int run_cheat(const uint8_t *buf, int size, unsigned num, const char *title) {
  memset(ewram, 0xEE, sizeof(ewram));
  memset(iwram, 0xEE, sizeof(iwram));
  const uint8_t *p = &buf[4], *end = &buf[size];
  for (; p < end; num--) {
    const t_cheathdr *h = (t_cheathdr*)p;
    const uint8_t *c = &h->data[h->slen * 4];
    p = &c[h->codelen * 8];
    assert(p <= end && !h->enabled);
    if (num)
      continue;
    assert(!strcmp((char*)h->data, title));
    int cnt = 0;
    while (1) {
      const t_cheat_predec *pc = (t_cheat_predec*)c;
      if (!pc->opcode)
        break;
      if (pc->opcode == 3 * 2) {
        *memptr(pc->address) = pc->value;
        cnt++;
      } else {
        assert(!(pc->address & 1));
        const unsigned bytes = pc->opcode == 5 * 2 ? pc->value * 2 : 2;
        assert(pc->opcode == 5 * 2 || pc->opcode == 8 * 2);
        for (unsigned i = 0; i < bytes; i++)      // Each payload block has six bytes
          *memptr(pc->address + i) = pc->opcode == 5 * 2 ? c[8 + (i / 6) * 8 + i % 6] : pc->value >> (i * 8);
        cnt += bytes;
      }
      c += pc->blen;
    }
    assert(c + 8 == p);
    return cnt;
  }
  return -1;
}

static unsigned maxfit;
static bool size_fits(unsigned size) { return size <= maxfit; }

static void test_norcheats() {
  static uint32_t tmp[8*1024], block[8*1024], other[8*1024];
  int size = ez_read_cheats((uint8_t*)tmp, sizeof(tmp), "data/ezflash1.cht");
  assert(size > 0 && tmp[0] == 4);
  const unsigned bsize = ez_norcheats_build((uint8_t*)tmp, size, NULL, sizeof(block));
  assert(bsize > 16 + 4 * 12 && bsize == ez_norcheats_build((uint8_t*)tmp, size, block, sizeof(block)));
  assert(!memcmp(block, ez_norcheats, 16) && block[bsize / 4 - 1] == 0xFFFFFFFF);

  // Everything matches
  assert(ez_norcheats_match((uint8_t*)tmp, size, block, sizeof(block)) == size && tmp[0] == 4);
  const t_cheathdr *h = (t_cheathdr*)&tmp[1];
  for (unsigned i = 0; i < 4; i++) {
    assert(h->_pad == i && !h->enabled);
    h = (t_cheathdr*)&h->data[h->slen * 4 + h->codelen * 8];
  }

  // Some other cheats, only the last one is there too.
  size = ez_read_cheats((uint8_t*)other, sizeof(other), "data/ezflash4.cht");
  assert(size > 0 && other[0] == 3);
  size = ez_norcheats_match((uint8_t*)other, size, block, bsize);
  assert(size > 0 && other[0] == 1);
  h = (t_cheathdr*)&other[1];
  assert(h->_pad == 3 && !strcmp((char*)h->data, "Same") && run_cheat((uint8_t*)other, size, 0, "Same") == 1);

  // Only some of them fit
  size = ez_read_cheats((uint8_t*)tmp, sizeof(tmp), "data/ezflash1.cht");
  const unsigned small = ez_norcheats_build((uint8_t*)tmp, size, block, bsize - 4);
  assert(small && small < bsize);
  assert(ez_norcheats_match((uint8_t*)tmp, size, block, small) && tmp[0] == 3);
  assert(!ez_norcheats_build((uint8_t*)tmp, size, block, 20));
  assert(ez_trim_cheats((uint8_t*)tmp, size, 2, NULL) && tmp[0] == 2);
}

static void test_ezflash() {
  static uint32_t tmp32[32*1024/4];
  uint8_t *tmp = (uint8_t*)tmp32;

  int ret = ez_read_cheats(tmp, sizeof(tmp32), "data/ezflash1.cht");
  assert(ret > 0 && tmp32[0] == 4);
  assert(run_cheat(tmp, ret, 0, "Infinite lives") == 3);
  assert(iwram[0x1D34] == 4 && ewram[0x1E90] == 0x63 && ewram[0x1E91] == 0);
  assert(run_cheat(tmp, ret, 1, "Weapons = all: Sword") == 11);
  for (unsigned i = 0; i < 10; i++)
    assert(ewram[3 + i] == i + 1);
  assert(iwram[0x1FFF] == 0xFF);
  assert(run_cheat(tmp, ret, 2, "Weapons = all: Axe") == 2);
  assert(iwram[2] == 0xFF && iwram[0x1000] == 1);
  assert(run_cheat(tmp, ret, 3, "Caf? \xc3\xa9: OFF") == 1);
  assert(run_cheat(tmp, ret, 4, "") < 0);

  ret = ez_read_cheats(tmp, sizeof(tmp32), "data/ezflash2.cht");
  assert(ret > 0 && tmp32[0] == 1);
  assert(run_cheat(tmp, ret, 0, "Last") == 2);
  assert(ewram[0x100] == 1 && ewram[0x200] == 2);

  ret = ez_read_cheats(tmp, sizeof(tmp32), "data/ezflash3.cht");
  assert(ret > 0 && tmp32[0] == 2);
  assert(run_cheat(tmp, ret, 0, "Big") == 700);
  for (unsigned i = 0; i < 700; i++)
    assert(ewram[i] == (i & 255));
  assert(run_cheat(tmp, ret, 1, "Last") == 1);

  // Trim the last cheat(s)
  maxfit = ret;
  assert(ez_trim_cheats(tmp, ret, ~0U, size_fits) == ret && tmp32[0] == 2);
  maxfit = ret - 1;
  ret = ez_trim_cheats(tmp, ret, ~0U, size_fits);
  assert(ret > 700 && ret <= maxfit && tmp32[0] == 1);
  assert(run_cheat(tmp, ret, 0, "Big") == 700 && run_cheat(tmp, ret, 1, "") < 0);
  maxfit = 100;
  assert(!ez_trim_cheats(tmp, ret, ~0U, size_fits) && !tmp32[0]);

  // Not enough space
  assert(ez_read_cheats(tmp, 512, "data/ezflash3.cht") < 0);
  // SuperFW's files still work
  assert(ez_read_cheats(tmp, sizeof(tmp32), "data/test.cht") > 0);
  assert(tmp32[0] == sizeof(expected)/sizeof(expected[0]));
  assert(ez_read_cheats(tmp, sizeof(tmp32), "data/bad1.cht") < 0);
}

int main() {
  test_ezflash();
  test_norcheats();

  uint8_t tmp[32*1024];

  // Check for corner cases
  assert(open_read_cheats(tmp, sizeof(tmp), "data/bad1.cht") < 0);
  assert(open_read_cheats(tmp, sizeof(tmp), "data/bad2.cht") < 0);
  assert(open_read_cheats(tmp, sizeof(tmp), "data/bad3.cht") < 0);
  assert(open_read_cheats(tmp, sizeof(tmp), "data/bad4.cht") < 0);
  assert(open_read_cheats(tmp, sizeof(tmp), "data/bad5.cht") < 0);
  assert(open_read_cheats(tmp, sizeof(tmp), "data/bad6.cht") < 0);
  assert(open_read_cheats(tmp, sizeof(tmp), "data/bad7.cht") < 0);

  int ret = open_read_cheats(tmp, sizeof(tmp), "data/test.cht");
  assert(ret >= 0);
  assert(*(uint32_t*)tmp == sizeof(expected)/sizeof(expected[0]));

  // Parse the output buffer, see that it matches what we expect
  int i = 4, n = 0;
  while (i < ret) {
    t_cheathdr *e = (t_cheathdr*)&tmp[i];
    assert(e->enabled == 0);
    assert(!strcmp(expected[n].title, (char*)e->data));
    assert(e->slen == ((strlen(expected[n].title) + 1 + 3) / 4));
    assert(e->codelen == (expected[n].num_codes + 1));

    // Validate the opcodes
    unsigned off = 0, xoff = 0;
    for (unsigned j = 0; j < expected[n].num_codes; j++) {
      t_cheat_predec *pc = (t_cheat_predec*)&e->data[e->slen * 4 + off];
      assert(pc->opcode == expected[n].codes[j].opcode * 2);
      assert(pc->blen == expected[n].codes[j].blen);
      assert(pc->value == expected[n].codes[j].value);
      assert(pc->address == expected[n].codes[j].address);

      // Validate the trailing payload words (byteswapped for opcode 5)
      unsigned nwords = (pc->blen - 8) / 4;
      const uint32_t *pw = (const uint32_t*)&e->data[e->slen * 4 + off + 8];
      assert(xoff + nwords <= expected[n].num_extra);
      for (unsigned k = 0; k < nwords; k++)
        assert(pw[k] == expected[n].extra[xoff + k]);
      xoff += nwords;

      off += pc->blen;
      j += (pc->blen - 8) / 8;
    }
    assert(xoff == expected[n].num_extra);   // no payload left unchecked

    // Code block ends with a single zero terminator entry
    assert(off + 8 == e->codelen * 8);
    for (unsigned k = 0; k < 8; k++)
      assert(e->data[e->slen * 4 + off + k] == 0);
    n++;
    i += sizeof(t_cheathdr) + e->slen * 4 + e->codelen * 8;
  }
  assert (n == sizeof(expected)/sizeof(expected[0]));
}

