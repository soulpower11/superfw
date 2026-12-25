/*
 * Copyright (C) 2025 David Guillen Fandos <david@davidgf.net>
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

#ifndef _EZOMEGA_REGS_H_
#define _EZOMEGA_REGS_H_

// Definitions shared by C and assembly code.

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

// Where the in-game menu lives when the game cannot see it (uses a trampoline). It uses
// a full window, not the first one (that's where the assets are).
#define EZ_REMOTE_IGM_OFFSET 0x01000000
#define EZ_REMOTE_IGM_WINDOW 0x2000           // Register value

#define EZ_TRAMP_HANDLER_OFF (8*4)            // Offsets in ezomega_trampoline.S
#define EZ_TRAMP_CHEATS_OFF  (12*4)
#define EZ_TRAMP_SPACE       512              // Space reserved for it
#define EZ_EMBED_MAXSIZE     2048             // Max space for active cheats

#ifdef __ASSEMBLER__

// PSRAM is read-only when the game is mapped. The kernel mapping has a writable
// window at 0x08800000, so we switch mappings on entry and exit. That must be
// done from RAM, so we run this small routine from the (IRQ) stack.
#define OMEGA_STUB_SIZE    64

.macro OMEGA_SWITCH_STUB    // Writes two cart registers and jumps to LR
1:
  strh r1, [r0]             // 0x09FE0000 = 0xD200
  mov  ip, $0x08000000
  strh r2, [ip]             // 0x08000000 = 0x1500
  strh r1, [ip, r3]!        // 0x08020000 = 0xD200
  strh r2, [ip, r3]!        // 0x08040000 = 0x1500
  strh r5, [r4]             // Actual register write
  sub  ip, r0, $0x20000
  strh r2, [ip]             // 0x09FC0000 = 0x1500
  cmp  r4, r6
  movne r4, r6
  movne r5, r7
  bne  1b
  mov  pc, lr
  .fill 3, 4, 0             // Pad to OMEGA_STUB_SIZE
.endm

#endif

#endif
