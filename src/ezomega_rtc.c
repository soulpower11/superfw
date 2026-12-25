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

// Cart clock: reads it, sets it and checks whether it keeps running while
// powered off, that is, whether its battery is OK. We store the clock value on the SD card and compare
// it in later checks: when the battery is empty the clock restarts.

#include <string.h>

#include "gbahw.h"
#include "common.h"
#include "config.h"
#include "ezomega.h"
#include "nanoprintf.h"
#include "util.h"
#include "fatfs/ff.h"

#pragma GCC optimize ("Os")

#define CLOCK_FILEPATH    "/.superfw/omega-clock.txt"

#define GPIO_DATA         (*(volatile uint16_t *)0x080000C4)
#define GPIO_DIR          (*(volatile uint16_t *)0x080000C6)
#define GPIO_ENABLE       (*(volatile uint16_t *)0x080000C8)

#define PIN_SCK           1
#define PIN_SIO           2
#define PIN_CS            4

#define CMD_RESET          0x60
#define CMD_WRITE_STATUS   0x62
#define CMD_READ_STATUS    0x63
#define CMD_WRITE_DATETIME 0x64
#define CMD_READ_DATETIME  0x65

#define STATUS_24H         0x40
#define STATUS_POWER       0x80     // Set if it ran out of power

static void rtc_send_cmd(uint8_t cmd) {
  for (int i = 7; i >= 0; i--) {
    const uint16_t b = PIN_CS | ((cmd >> i) & 1 ? PIN_SIO : 0);
    // Repeated writes are just delays.
    GPIO_DATA = b; GPIO_DATA = b; GPIO_DATA = b;
    GPIO_DATA = b | PIN_SCK;
    GPIO_DATA = b | PIN_SCK;
  }
}

static void rtc_send(uint8_t data) {
  for (unsigned i = 0; i < 8; i++) {
    const uint16_t b = PIN_CS | ((data >> i) & 1 ? PIN_SIO : 0);
    GPIO_DATA = b; GPIO_DATA = b; GPIO_DATA = b;
    GPIO_DATA = b | PIN_SCK;
    GPIO_DATA = b | PIN_SCK;
  }
}

static uint8_t rtc_recv() {
  uint8_t ret = 0;
  for (unsigned i = 0; i < 8; i++) {
    for (unsigned j = 0; j < 5; j++)
      GPIO_DATA = PIN_CS;
    GPIO_DATA = PIN_CS | PIN_SCK;
    ret |= ((GPIO_DATA & PIN_SIO) ? 1 : 0) << i;
  }
  return ret;
}

static bool from_bcd(uint8_t v, unsigned minv, unsigned maxv, unsigned *out) {
  *out = (v >> 4) * 10 + (v & 0xF);
  return (v & 0xF) < 10 && *out >= minv && *out <= maxv;
}

// Sends a command and then reads or writes some data
static void rtc_transfer(uint8_t cmd, uint8_t *data, unsigned size) {
  const uint16_t ime = REG_IME;
  REG_IME = 0;
  ez_set_rtc(1);
  GPIO_ENABLE = 1;
  GPIO_DATA = PIN_SCK;
  GPIO_DIR = PIN_SCK | PIN_SIO | PIN_CS;
  GPIO_DATA = PIN_SCK;
  GPIO_DATA = PIN_SCK | PIN_CS;
  rtc_send_cmd(cmd);
  if (cmd & 1)
    GPIO_DIR = PIN_SCK | PIN_CS;
  for (unsigned i = 0; i < size; i++) {
    if (cmd & 1)
      data[i] = rtc_recv();
    else
      rtc_send(data[i]);
  }
  GPIO_DATA = PIN_SCK;           // Release the chip
  GPIO_ENABLE = 0;
  REG_IME = ime;
}

// Returns false if there's no valid date and time in there.
bool ez_clock_read(t_dec_date *d) {
  uint8_t raw[7];
  rtc_transfer(CMD_READ_DATETIME, raw, sizeof(raw));

  unsigned year, month, day, hour, min, sec;
  if (!from_bcd(raw[0], 0, 99, &year) || !from_bcd(raw[1] & 0x1F, 1, 12, &month) ||
      !from_bcd(raw[2] & 0x3F, 1, 31, &day) || !from_bcd(raw[4] & 0x3F, 0, 23, &hour) ||
      !from_bcd(raw[5] & 0x7F, 0, 59, &min) || !from_bcd(raw[6] & 0x7F, 0, 59, &sec))
    return false;

  *d = (t_dec_date){ .year = year, .month = month, .day = day, .hour = hour, .min = min, .sec = sec };
  return true;
}

#ifdef NO_SUPERCARD_INIT

// Reads the clock from the in-game menu. The game might be using the clock too: do not
// interfere if it's in the middle of something, and leave the GPIO port as it was.
bool ez_clock_peek(bool used_by_game, t_dec_date *d) {
  ez_set_rtc(1);
  // The port can only be read if it's enabled, it returns some ROM contents otherwise.
  const uint16_t enable = GPIO_ENABLE, dir = GPIO_DIR, data = GPIO_DATA;
  const bool enabled = enable == 1 && dir < 16 && data < 16;
  bool ret = false;
  if (!enabled || !(data & PIN_CS)) {
    ret = ez_clock_read(d);
    if (enabled) {
      GPIO_ENABLE = 1;
      GPIO_DIR = dir;
    }
  }
  if (!used_by_game)
    ez_set_rtc(0);
  return ret;
}

#else

static uint8_t to_bcd(unsigned v) {
  return ((v / 10) << 4) | (v % 10);
}

static bool is_same_time(uint32_t ts) {
  t_dec_date now;
  return ez_clock_read(&now) && date2timestamp(&now) - ts <= 2;
}

// Sets the date and time, checks that the clock got it right. Returns a message.
const char *ez_clock_set(const t_dec_date *d) {
  // The last check is not valid anymore, the clock might go back in time.
  f_unlink(CLOCK_FILEPATH);

  const uint32_t ts = date2timestamp(d);
  uint8_t raw[7] = {
    to_bcd(d->year), to_bcd(d->month), to_bcd(d->day),
    (ts / (24*3600) + 6) % 7,              // Starts on Sunday, 2000/01/01 was Saturday
    to_bcd(d->hour), to_bcd(d->min), to_bcd(d->sec)
  };

  // Keep some info, just in case it does not work.
  uint8_t before[7], after[7], st[3] = {0};
  rtc_transfer(CMD_READ_DATETIME, before, sizeof(before));
  rtc_transfer(CMD_READ_STATUS, &st[0], 1);

  bool ok = false;
  unsigned tries = 0;
  for (; tries < 4 && !ok; tries++) {
    // The clock must be reset if it ran out of power (or uses the 12h format).
    if (tries || (st[0] & (STATUS_POWER | STATUS_24H)) != STATUS_24H) {
      uint8_t status = STATUS_24H;
      rtc_transfer(CMD_RESET, NULL, 0);
      wait_ms(10);
      rtc_transfer(CMD_WRITE_STATUS, &status, sizeof(status));
      rtc_transfer(CMD_READ_STATUS, &st[1], 1);
    }
    rtc_transfer(CMD_WRITE_DATETIME, raw, sizeof(raw));
    wait_ms(10);
    ok = is_same_time(ts);
  }
  rtc_transfer(CMD_READ_DATETIME, after, sizeof(after));

  // Check that it's running
  bool running = false;
  if (ok) {
    t_dec_date now;
    wait_ms(1500);
    running = ez_clock_read(&now) && date2timestamp(&now) != ts;
  }
  rtc_transfer(CMD_READ_STATUS, &st[2], 1);

  char info[128];
  npf_snprintf(info, sizeof(info), " set=%d,%d,%d st=%02x,%02x,%02x", ok, running, tries, st[0], st[1], st[2]);
  for (unsigned i = 0; i < 3 * 7; i++)
    npf_snprintf(&info[strlen(info)], 8, "%s%02x", i % 7 ? "" : " ", i < 7 ? before[i] : i < 14 ? raw[i - 7] : after[i - 14]);
  strcat(info, "\n");
  ez_log("clock", info);

  if (running)
    return "The clock is set!";
  if (ok)
    return "The clock is set, but it's stopped! The battery might be empty.";
  for (unsigned i = 1; i < sizeof(after); i++)
    if (after[i] != after[0])
      return "Could not set the clock!";
  return "The clock chip does not answer! The battery might be empty.";
}

const char *ez_clock_check() {
  static char msg[160];
  t_dec_date d1, d2;
  bool ok = ez_clock_read(&d1);
  wait_ms(1500);
  ok = ez_clock_read(&d2) && ok;
  if (!ok)
    return "The clock is not responding. The battery is probably empty.";

  const uint32_t t1 = date2timestamp(&d1), t2 = date2timestamp(&d2);
  unsigned len = npf_snprintf(msg, sizeof(msg), "20%02u-%02u-%02u %02u:%02u. ",
                              d2.year, d2.month, d2.day, d2.hour, d2.min);
  if (t1 == t2) {
    npf_snprintf(&msg[len], sizeof(msg) - len, "The clock is stopped! The battery is probably empty.");
    return msg;
  }

  // Compare it with the previous check, if there was one.
  uint32_t last = 0;
  bool has_last = false;
  char buf[16];
  UINT cnt;
  FIL fd;
  if (FR_OK == f_open(&fd, CLOCK_FILEPATH, FA_READ)) {
    if (FR_OK == f_read(&fd, buf, sizeof(buf) - 1, &cnt) && cnt) {
      buf[cnt] = 0;
      last = parseuint(buf);
      has_last = true;
    }
    f_close(&fd);
  }

  // Store the current time for the next check.
  f_mkdir(SUPERFW_DIR);
  npf_snprintf(buf, sizeof(buf), "%u", (unsigned)t2);
  bool saved = false;
  if (FR_OK == f_open(&fd, CLOCK_FILEPATH, FA_WRITE | FA_CREATE_ALWAYS)) {
    saved = FR_OK == f_write(&fd, buf, strlen(buf), &cnt) && cnt == strlen(buf);
    saved = (FR_OK == f_close(&fd)) && saved;
  }

  if (!saved)
    npf_snprintf(&msg[len], sizeof(msg) - len, "Could not write to the SD card!");
  else if (!has_last)
    npf_snprintf(&msg[len], sizeof(msg) - len, "Now power off for 10 minutes and check again.");
  else if (t1 < last)
    npf_snprintf(&msg[len], sizeof(msg) - len, "The clock went back in time! Battery is probably empty.");
  else
    npf_snprintf(&msg[len], sizeof(msg) - len, "Clock is fine, %u min since the last check.", (unsigned)(t1 - last) / 60);

  return msg;
}

#endif

