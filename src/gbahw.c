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

#include <stdint.h>

#include "gbahw.h"

#ifdef EZFLASH_OMEGA
// Carts latch the address only once per DMA transfer, so it is not possible to copy
// data between two cart addresses (ie. from the SD buffer to PSRAM) using it.
#define IN_CART(p)            ((uintptr_t)(p) >= 0x08000000 && (uintptr_t)(p) < 0x0E000000)
#define BOTH_IN_CART(d, s)    (IN_CART(d) && IN_CART(s))
#endif

void dma_memset16(volatile void *ptr, uint16_t value, uint16_t count) {
  if (!count)
    return;        // Zero is not a valid count!
  volatile uint16_t dmaval = value;
  DMA_SAD(3) = (uint32_t)&dmaval;
  DMA_DAD(3) = (uint32_t)ptr;
  DMA_CTL(3) = ((DMA_DST_INC | DMA_SRC_FIXED | DMA_ENABLE) << 16) | count;
  asm volatile("": : :"memory");
}

void dma_memcpy16(volatile void *dst, const void *src, uint16_t count) {
  #ifdef EZFLASH_OMEGA
  if (BOTH_IN_CART(dst, src)) {
    volatile uint16_t *d = (volatile uint16_t*)dst;
    const volatile uint16_t *s = (const volatile uint16_t*)src;
    for (unsigned i = 0; i < (count ?: 0x10000); i++)
      d[i] = s[i];
    return;
  }
  #endif
  DMA_SAD(3) = (uint32_t)src;
  DMA_DAD(3) = (uint32_t)dst;
  DMA_CTL(3) = ((DMA_DST_INC | DMA_SRC_INC | DMA_ENABLE) << 16) | count;
  asm volatile("": : :"memory");
}

void dma_memcpy32(volatile void *dst, const void *src, uint16_t count) {
  #ifdef EZFLASH_OMEGA
  if (BOTH_IN_CART(dst, src)) {
    volatile uint32_t *d = (volatile uint32_t*)dst;
    const volatile uint32_t *s = (const volatile uint32_t*)src;
    for (unsigned i = 0; i < (count ?: 0x10000); i++)
      d[i] = s[i];
    return;
  }
  #endif
  DMA_SAD(3) = (uint32_t)src;
  DMA_DAD(3) = (uint32_t)dst;
  DMA_CTL(3) = ((DMA_TRANSFER32 | DMA_DST_INC | DMA_SRC_INC | DMA_ENABLE) << 16) | count;
  asm volatile("": : :"memory");
}

