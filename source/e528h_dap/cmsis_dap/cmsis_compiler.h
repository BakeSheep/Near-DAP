/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#ifndef E528H_DAP_COMPILER_H
#define E528H_DAP_COMPILER_H

/* CMSIS-DAP's GCC annotations used by the WS63 port. */
#define __ASM __asm__
#define __WEAK __attribute__((weak))
#define __STATIC_FORCEINLINE static inline __attribute__((always_inline))
#define __NOP() __asm__ volatile ("nop")

#endif
