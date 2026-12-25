EZ-Flash Omega port
===================

Unofficial port of SuperFW to the original EZ-Flash Omega (not the Definitive
Edition). Experimental: keep backups of your SD card and of your kernel.

Building
--------

    make clean
    make BOARD=ezomega COMPRESSION_RATIO=10

This produces `superfw.gba`. A GCC 13.2 bug requires `-fno-ipa-ra`, the Makefile
adds it for this board.

Running
-------

Launch `superfw.gba` as a regular game from the EZ-Flash kernel, using "Clean boot".

Do not use the addon boot. The EZ-Flash kernel caches its patches in `/PATCH` using just
the file name, so it would apply the ones for some previous version. Using a different
name for every version is a good idea too.

If it hangs while starting, the last message on the screen tells what it was doing. Hold
SELECT while it starts to ignore the settings, the recent games and the NOR games.
`/.superfw/omega.log` has some information about the games that were launched.

It can also replace the kernel, although this has not been tried on a real cart
yet. Rename it to `ezkernel.bin`, place it in the root of the SD card and hold R
while powering the console on. To go back do the same with the official kernel.
Before trying, check that reinstalling the official kernel works on your cart, and
use Tools > Kernel backup to get a copy of the current one.

How it differs from the Supercard version
-----------------------------------------

 - Saves: the cart emulates the original save chips and writes to the SD card on
   its own, so save patches (and DirectSave) are not used. The save file must be
   contiguous, it is recreated otherwise (keeping the old one as a backup).
 - WAITCNT patches are not needed.
 - ROM loading: the cart copies the ROM from the SD card, given a list of sectors.
   Some sectors are checked afterwards, and the slow path is used if that fails.
   The in-game menu is saved to the SD card first, and restored if anything damages it.
 - RTC: the clock in the cart is used by default. The emulated clock is optional.
   The time is displayed in the top bar, use Tools > Set the clock to change it. If the
   battery is empty the clock restarts every time the console is powered off.
   The emulated clock starts using the cart's time, unless some later time is configured.
 - In-game menu: displays the time (except if the game is using the clock right then) and
   can put the console to sleep, press Start+Select to wake it up.
 - NOR games live in a separate 64MiB chip, never in the kernel chip.
 - Fire Emblem, Classic NES and a few others use patches from EZ-Flash's kernel.

Hardware notes
--------------

 - Kernel mapping (page 0x8002): kernel NOR at 0x08000000, a writable 8MiB PSRAM
   window at 0x08800000 and game NOR at 0x09000000.
 - Game mapping (page 0x200): 32MiB of PSRAM, read-only. The in-game menu switches
   to the kernel mapping (from RAM) and back.
 - DMA between two cart addresses does not work, data must go through RAM.
 - Games up to 16MiB with EEPROM have it mapped over the whole upper 16MiB, nothing
   else can be placed there.
 - Disable the automatic saving before touching the save memory. The cart might still be
   using the save file (its sectors) of the previous game.
 - Never write to the save memory pages used by EZ-Flash's save states (0x40-0xAF)
   without a file map for them, the cart would write them somewhere in the SD card.

Cheats
------

Besides SuperFW's cheat files, EZ-Flash's files (and its cheat library) are supported. The
first one that exists (and has any cheats) is used:

 - Next to the ROM, with the same name and `.cht` extension.
 - `/.superfw/cheats/GAMEID-VV.cht`
 - `/CHEAT/`, with the same name as the ROM.
 - The cheat library (`/CHEAT/GameID2cht.bin` and `/CHEAT/Eng/`), using the game code.

Any of them can use any of the formats. Cheats are activated using the in-game menu. If a
game does not have enough free space for all the cheats only the first ones are loaded.

Known limitations
-----------------

 - NOR games and 16MiB games with EEPROM use a small trampoline for the in-game menu,
   since they cannot see it. It needs some unused space in the ROM (not in the case of
   most NOR games, they can grow). If there is none at the end, the whole ROM is searched
   once (the result is stored in `/.superfw/omega-space.bin`).
 - Active cheats are placed in unused ROM space for those games. NOR games contain all
   their cheats (up to 128), so they must be written again if the cheat file changes.
 - NOR games that were written by previous versions must be written again to use cheats
   and the sleep key combo.
 - 32MiB games with no space for the menu use a NOR area (384KiB after the game list, plus
   128KiB for the menu itself) and borrow some PSRAM while the menu is open. It's written
   when launching a different game. It's not possible if NOR has EZ-Flash games.
 - Games written to NOR by EZ-Flash's kernel cannot be used, they must be erased.

Source files
------------

 - `src/ezomega_driver.c`: cart registers and SD card access.
 - `src/ezomega_loader.c`: saves, ROM loading and launching.
 - `src/ezomega_nor.c`: game NOR and kernel backup.
 - `src/ezomega_trampoline.S`: in-game menu entry for games that cannot see the menu.
 - `src/ezomega_rtc.c`: cart clock and battery test.
 - `src/ezomega_font.c`: reduced font for the in-game menu.
 - `src/ezomega_special.c`: patches for specific games.
 - `src/ezomega_saves.h` and `src/ezomega_special_data.h`: generated from EZ-Flash's
   [omega-kernel](https://github.com/ez-flash/omega-kernel) (Apache-2.0) using
   `tools/gen-omega-saves.py` and `tools/gen-omega-patches.py`.
