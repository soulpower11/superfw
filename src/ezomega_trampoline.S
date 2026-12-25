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

check_keys:
  // The ABORT mode LR contains two combos: the menu one (upper half) and the sleep one.
  add r3, r0, $0x100
  ldrh r3, [r3, #(REG_P1 - 0x100)]
  mrs r2, CPSR
  msr CPSR_c, $0x97
  mov r1, lr
  msr CPSR_c, r2
  cmp r3, r1, lsr #16
  beq enter_menu
  eor r1, r1, r3
  movs r1, r1, lsl #16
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
.if (ez_trampoline_end - ez_trampoline) > EZ_TRAMP_SPACE
  .error "The trampoline is too big"
.endif

// Runs the active cheats for NOR games. It's written along with the game, followed by a list
// with all the cheats: size (in bytes) and codes. The active ones (a bitmap), and how many
// of them need to be checked, are stored in the FIQ mode registers, since they are never used.
.balign 4
.global ez_norcheats, ez_norcheats_end
ez_norcheats:
norcheats_next:
  .word 0                      // Next handler (the trampoline)
  ldr r1, [r0, #(REG_IF - 2)]
  and r1, r1, r1, lsr #16
  tst r1, $0x1
  ldreq pc, [r0, #-12]

  push {r4-r6, lr}
  mrs r2, CPSR
  msr CPSR_c, $0xD1
  mov r1, r8
  mov r3, r9
  mov r4, r10
  mov r5, r11
  mov r6, r12
  msr CPSR_c, r2
  push {r1, r3, r4, r5}

  adrl r4, ez_norcheats_end
  mov r5, $0
1:
  cmp r5, r6
  bhs 3f
  ldr r0, [r4], #4             // Cheat size
  mov r1, r5, lsr #5
  ldr r1, [sp, r1, lsl #2]
  and r2, r5, $31
  mov r1, r1, lsr r2
  tst r1, $1
  mov r1, r4
  add r4, r4, r0
  beq 2f
  mov r0, r1
  adr ip, (cheat_exec + 1)
  mov lr, pc
  bx ip
2:
  add r5, r5, $1
  b 1b
3:
  add sp, sp, $16
  pop {r4-r6, lr}
  mov r0, $0x04000000
  ldr pc, norcheats_next

#include "cheat_exec.S"
.balign 4
ez_norcheats_end:

.arm
.balign 4
.global ez_norcheats_size
ez_norcheats_size:
  .word (ez_norcheats_end - ez_norcheats)

// Clears the active cheats
.global ez_clear_active_cheats
.type ez_clear_active_cheats, %function
ez_clear_active_cheats:
  mrs r2, CPSR
  msr CPSR_c, $0xD1
  mov r8, $0
  mov r9, $0
  mov r10, $0
  mov r11, $0
  mov r12, $0
  msr CPSR_c, r2
  bx lr

// Runs from NOR (at EZ_SWAP_BASE). Places the menu in PSRAM, replacing part of the game, and
// restores it when leaving the menu.
.balign 4
.global ez_swap_code
ez_swap_code:
  b swap_enter
  b swap_exit
swap_params:                   // See ez_swap_params
  .fill 10, 4, 0

.macro swap_copy n             // Clobbers r0-r8, ip and lr
  adr r0, (swap_params + \n * 12)
  ldmia r0, {r8, ip, lr}       // Source, destination and size
  add lr, lr, ip
1:
  ldmia r8!, {r0-r7}
  stmia ip!, {r0-r7}
  cmp ip, lr
  blo 1b
.endm

swap_enter:
  push {r8}
  swap_copy 0
  swap_copy 1
  pop {r8}
  ldr pc, (swap_params + 36)   // Continue to the menu (see omega_remote_entry)

swap_exit:                     // Comes from return_to_remote
  push {r8}
  swap_copy 2
  pop {r8}
  adr ip, swap_tail_code
  ldmia ip, {r0-r3, ip}
  push {r0-r3, ip}
  add lr, sp, $0
  adr ip, (swap_switch_stub + 32)
  ldmia ip, {r0-r7}
  push {r0-r7}
  adr ip, swap_switch_stub
  ldmia ip, {r0-r7}
  push {r0-r7}
  adr ip, swap_exit_regs
  ldmia ip, {r0-r7}
  mov pc, sp

swap_switch_stub:
  OMEGA_SWITCH_STUB
swap_tail_code:
  OMEGA_TAIL_CODE
swap_exit_regs:
  OMEGA_EXIT_REGS EZ_PAGE_PSRAM
ez_swap_code_end:

.if (swap_params - ez_swap_code) != EZ_SWAP_PARAMS_OFF
  .error "Bad swap parameters offset"
.endif
.if (ez_swap_code_end - ez_swap_code) > EZ_SWAP_HEADER
  .error "The swap code is too big"
.endif
