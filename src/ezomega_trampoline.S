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

// Omega version of ingame_trampoline.S: placed in some unused area of the ROM when the
// in-game menu is not visible while playing (NOR games, or games where the EEPROM uses
// the upper 16MiB). The menu lives at a fixed PSRAM address (EZ_REMOTE_IGM_OFFSET).
// It's position independent. The key combo is in the ABORT[LR] register.

#include "gba_regs.h"
#include "ingame.h"
#include "ezomega_regs.h"

.section .text
.balign 4
.arm

.global ez_trampoline
ez_trampoline:
  // Installs the handler and resumes the game startup (address placed at 0xB8)
  adr r0, tramp_handler
  mov r1, $0x04000000
  str r0, [r1, #-4]
  mov r0, $0x08000000
  ldr pc, [r0, #0xB8]
  nop; nop; nop

tramp_handler:                 // Must be at EZ_TRAMP_HANDLER_OFF
  ldrb r1, [r0, #REG_IF]       // r0 is 0x04000000, set by the BIOS
  tst r1, $0x1                 // Check for V-Blank interrupt
  bne check_keys
  ldr pc, [r0, #-12]           // Go to the user's IRQ handler

tramp_cheats_handler:          // Must be at EZ_TRAMP_CHEATS_OFF
  // Used if there is any active cheat: the menu code runs them on every V-Blank and
  // then checks the keys on its own.
  ldrb r1, [r0, #REG_IF]
  tst r1, $0x1
  ldreq pc, [r0, #-12]
  b enter_menu

check_keys:
  ldr r3, [r0, #REG_P1]
  mrs r2, CPSR
  msr CPSR_c, $0x97            // Move to ABORT mode, to read LR.
  cmp lr, r3, lsl #16
  msr CPSR_cxs, r2             // Preserves the flags
  ldrne pc, [r0, #-12]

enter_menu:
  // Same state that ingame_menu_entry (see ingame.S) has when jumping to omega_mapped
  ldr r1, [r0, #REG_WAITCNT]
  str r0, [r0, #REG_WAITCNT]
  push {r1, r4-r7, lr}

  adr ip, (switch_stub + 32)
  ldmia ip, {r0-r7}
  push {r0-r7}
  adr ip, switch_stub
  ldmia ip, {r0-r7}
  push {r0-r7}

  adr ip, switch_regs
  ldmia ip, {r0-r7, lr}
  mov pc, sp                   // Execute the stub, it jumps to the menu

switch_stub:
  OMEGA_SWITCH_STUB

switch_regs:
  .word 0x09FE0000, 0xD200, 0x1500, 0x20000
  .word 0x09880000, EZ_PAGE_KERNEL
  .word 0x09860000, EZ_REMOTE_IGM_WINDOW
  .word EZ_PSRAM_WINDOW + IGM_ENTRYPOINT_NOCHEATS_OFF
ez_trampoline_end:

.global ez_trampoline_size
ez_trampoline_size:
  .word (ez_trampoline_end - ez_trampoline)

.if (tramp_handler - ez_trampoline) != EZ_TRAMP_HANDLER_OFF
  .error "Bad trampoline handler offset"
.endif
.if (tramp_cheats_handler - ez_trampoline) != EZ_TRAMP_CHEATS_OFF
  .error "Bad trampoline cheats handler offset"
.endif
.if (ez_trampoline_end - ez_trampoline) > EZ_TRAMP_SPACE
  .error "The trampoline is too big"
.endif
