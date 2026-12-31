/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#ifndef E528H_BOARD_RESOURCES_H
#define E528H_BOARD_RESOURCES_H

#include <stdbool.h>
#include <stdint.h>

/* Fixed E528H-WS63 board pin and peripheral assignments. */
#define E528H_BOARD_UART0_BUS 0U /* Host AT/BIN link (exclusive COM port on PC). */
/* AT and unnegotiated BIN always use IRQ. Only an exclusive SLE relay
 * session may reserve a circular RX DMA channel. */
#define E528H_BOARD_SLE_RX_DMA 1U
#define E528H_BOARD_UART1_BUS 1U /* Reserved for SWD: RX1=SWDIO, TX1 forced high-Z. */
#define E528H_BOARD_UART2_BUS 2U /* Target UART passthrough bridge (GPIO_07=RX2, GPIO_08=TX2, 115200 8N1). */

#define E528H_BOARD_PIN_BOOT_BTN 3U
#define E528H_BOARD_PIN_LED 5U
#define E528H_BOARD_PIN_UART2_RX 7U
#define E528H_BOARD_PIN_UART2_TX 8U
#define E528H_BOARD_PIN_UART2_CAND_A E528H_BOARD_PIN_UART2_RX
#define E528H_BOARD_PIN_UART2_CAND_B E528H_BOARD_PIN_UART2_TX
#define E528H_BOARD_PIN_SWCLK 12U
#define E528H_BOARD_PIN_NRESET 13U
#define E528H_BOARD_PIN_TX1_HIZ 15U
#define E528H_BOARD_PIN_SWDIO 16U

#define E528H_BOARD_TIMER_SOFT_INDEX 1U /* Shared OS soft timers (UART RX poll, SLE credit wait). */
#define E528H_BOARD_TIMER_SAMPLER_INDEX 2U /* Dedicated hardware TIMER_2 for autonomous streaming. */
#define E528H_BOARD_DMA_MAX_CHANNELS 4U /* WS63 B_DMA_CHANNEL_MAX_NUM = 4. */

/* Compile-time fixed pin and peripheral conflict guards. */
_Static_assert(E528H_BOARD_UART0_BUS != E528H_BOARD_UART1_BUS, "UART0 and UART1 must be distinct");
_Static_assert(E528H_BOARD_UART1_BUS != E528H_BOARD_UART2_BUS, "UART1 and UART2 must be distinct");
_Static_assert(E528H_BOARD_UART0_BUS != E528H_BOARD_UART2_BUS, "UART0 and UART2 must be distinct");
_Static_assert(E528H_BOARD_TIMER_SOFT_INDEX != E528H_BOARD_TIMER_SAMPLER_INDEX, "Timers must be distinct");
_Static_assert(E528H_BOARD_PIN_SWDIO != E528H_BOARD_PIN_SWCLK, "SWDIO and SWCLK conflict");
_Static_assert(E528H_BOARD_PIN_SWDIO != E528H_BOARD_PIN_TX1_HIZ, "SWDIO and TX1 high-Z conflict");
_Static_assert(E528H_BOARD_PIN_SWDIO != E528H_BOARD_PIN_NRESET, "SWDIO and nRESET conflict");
_Static_assert(E528H_BOARD_PIN_SWCLK != E528H_BOARD_PIN_NRESET, "SWCLK and nRESET conflict");
_Static_assert(E528H_BOARD_PIN_BOOT_BTN != E528H_BOARD_PIN_LED &&
               E528H_BOARD_PIN_BOOT_BTN != E528H_BOARD_PIN_SWDIO &&
               E528H_BOARD_PIN_BOOT_BTN != E528H_BOARD_PIN_SWCLK &&
               E528H_BOARD_PIN_BOOT_BTN != E528H_BOARD_PIN_NRESET &&
               E528H_BOARD_PIN_BOOT_BTN != E528H_BOARD_PIN_TX1_HIZ,
               "BOOT button pin conflicts with fixed board pins");
_Static_assert(E528H_BOARD_PIN_LED != E528H_BOARD_PIN_SWDIO &&
               E528H_BOARD_PIN_LED != E528H_BOARD_PIN_SWCLK &&
               E528H_BOARD_PIN_LED != E528H_BOARD_PIN_NRESET &&
               E528H_BOARD_PIN_LED != E528H_BOARD_PIN_TX1_HIZ,
               "LED pin conflicts with SWD pins");
_Static_assert(E528H_BOARD_PIN_UART2_CAND_A != E528H_BOARD_PIN_LED &&
               E528H_BOARD_PIN_UART2_CAND_B != E528H_BOARD_PIN_LED &&
               E528H_BOARD_PIN_UART2_CAND_A != E528H_BOARD_PIN_SWCLK &&
               E528H_BOARD_PIN_UART2_CAND_B != E528H_BOARD_PIN_SWCLK &&
               E528H_BOARD_PIN_UART2_CAND_A != E528H_BOARD_PIN_SWDIO &&
               E528H_BOARD_PIN_UART2_CAND_B != E528H_BOARD_PIN_SWDIO,
               "Candidate UART2 pins conflict with fixed board pins");

/* Resource allocation bitmask for runtime service conflict checking. */
#define E528H_RES_NONE          0U
#define E528H_RES_UART0         (1U << 0U)
#define E528H_RES_UART1_SWD     (1U << 1U)
#define E528H_RES_UART2_CAND    (1U << 2U)
#define E528H_RES_SWD_PINS      (1U << 3U)
#define E528H_RES_LED_PIN       (1U << 4U)
#define E528H_RES_TIMER_SAMPLER (1U << 5U)
#define E528H_RES_AUX_TIMER     (1U << 6U)

#define E528H_RES_FIXED_SYSTEM \
    (E528H_RES_UART0 | E528H_RES_UART1_SWD | E528H_RES_SWD_PINS | E528H_RES_LED_PIN | E528H_RES_TIMER_SAMPLER)

#define E528H_RES_MAX_OWNERS 8U
#define E528H_RES_OWNER_SYSTEM 1U

typedef struct {
    bool active;
    uint32_t owner_id;
    uint32_t res_mask;
    uint8_t dma_channels;
} e528h_res_lease_t;

typedef struct {
    uint32_t allocated_mask;
    uint8_t dma_total;
    uint8_t dma_used;
    e528h_res_lease_t leases[E528H_RES_MAX_OWNERS];
} e528h_res_manager_t;

void e528h_res_init(e528h_res_manager_t *mgr, uint8_t dma_total);
bool e528h_res_acquire(e528h_res_manager_t *mgr, uint32_t owner_id, uint32_t res_mask, uint8_t dma_channels);
bool e528h_res_release(e528h_res_manager_t *mgr, uint32_t owner_id);
uint8_t e528h_res_available_dma(const e528h_res_manager_t *mgr);
bool e528h_res_is_allocated(const e528h_res_manager_t *mgr, uint32_t res_bit);

#endif
