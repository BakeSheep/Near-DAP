/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#ifndef E528H_DAP_CONFIG_H
#define E528H_DAP_CONFIG_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "hal_gpio_v150_regs_def.h"
#include "platform_core.h"
#include "tcxo.h"

/* WS63 RV32 application core runs at 240 MHz (480 MHz PLL / 2), verified via rdcycle() vs TCXO. */
#define CPU_CLOCK 240000000U
#define IO_PORT_WRITE_CYCLES 10U
#define DELAY_SLOW_CYCLES 4U
#define DELAY_FAST_CYCLES 5U
/* Leave DAP_SWJ_TURBO_CLOCK undefined. Requests >= 8 MHz use Fast timing. */
#define DAP_DEFAULT_SWJ_CLOCK 100000U
#define DAP_DEFAULT_PORT 1U
#define DAP_SWD 1U
#define DAP_JTAG 0U
#define DAP_JTAG_DEV_CNT 0U
#define DAP_PACKET_SIZE 1024U
#define DAP_PACKET_COUNT 6U
#define DAP_ATOMIC_COMMANDS 1U
#define SWO_UART 0U
#define SWO_MANCHESTER 0U
#define SWO_STREAM 0U
#define DAP_UART 0U
#define DAP_UART_USB_COM_PORT 0U
#define TIMESTAMP_CLOCK 1000000U

#define DAP_SWDIO_PIN GPIO_16
#define DAP_SWCLK_PIN GPIO_12
#define DAP_NRESET_PIN GPIO_13
#define DAP_SWDIO_BIT (1U << (DAP_SWDIO_PIN - GPIO_16))
#define DAP_SWCLK_BIT (1U << (DAP_SWCLK_PIN - GPIO_08))
#define DAP_NRESET_BIT (1U << (DAP_NRESET_PIN - GPIO_08))
#define DAP_DATA_GPIO ((gpio_group_regs_t *)(uintptr_t)GPIO_CHANNEL_2_BASE_ADDR)
#define DAP_CLOCK_GPIO ((gpio_group_regs_t *)(uintptr_t)GPIO_CHANNEL_1_BASE_ADDR)
#define DAP_NRESET_GPIO DAP_CLOCK_GPIO

void e528h_dap_port_setup(void);
void e528h_dap_port_off(void);
void e528h_dap_swdio_output(int enable);
void e528h_dap_nreset_out(uint32_t bit);
void e528h_dap_delay_us(uint32_t delay_us);
void e528h_dap_yield_1ms(void);

#define PORT_SWD_SETUP() e528h_dap_port_setup()
#define PORT_OFF() e528h_dap_port_off()
#define DAP_SETUP() e528h_dap_port_off()

static inline __attribute__((always_inline)) void PIN_SWDIO_OUT_ENABLE(void)
{
#if defined(__riscv)
    uint32_t mstatus;
    __asm__ volatile("csrrci %0, mstatus, 8" : "=r"(mstatus) :: "memory");
    DAP_DATA_GPIO->gpio_sw_oen &= ~DAP_SWDIO_BIT;
    __asm__ volatile("csrw mstatus, %0" :: "r"(mstatus) : "memory");
#else
    e528h_dap_swdio_output(1);
#endif
}

static inline __attribute__((always_inline)) void PIN_SWDIO_OUT_DISABLE(void)
{
#if defined(__riscv)
    uint32_t mstatus;
    __asm__ volatile("csrrci %0, mstatus, 8" : "=r"(mstatus) :: "memory");
    DAP_DATA_GPIO->gpio_sw_oen |= DAP_SWDIO_BIT;
    __asm__ volatile("csrw mstatus, %0" :: "r"(mstatus) : "memory");
#else
    e528h_dap_swdio_output(0);
#endif
}

static inline __attribute__((always_inline)) void PIN_SWCLK_TCK_SET(void)
{
    DAP_CLOCK_GPIO->gpio_data_set = DAP_SWCLK_BIT;
}

static inline __attribute__((always_inline)) void PIN_SWCLK_TCK_CLR(void)
{
    DAP_CLOCK_GPIO->gpio_data_clr = DAP_SWCLK_BIT;
}

static inline __attribute__((always_inline)) uint32_t PIN_SWCLK_TCK_IN(void)
{
    return (DAP_CLOCK_GPIO->gpio_sw_out & DAP_SWCLK_BIT) != 0U;
}

static inline __attribute__((always_inline)) void PIN_SWDIO_TMS_SET(void)
{
    DAP_DATA_GPIO->gpio_data_set = DAP_SWDIO_BIT;
}

static inline __attribute__((always_inline)) void PIN_SWDIO_TMS_CLR(void)
{
    DAP_DATA_GPIO->gpio_data_clr = DAP_SWDIO_BIT;
}

static inline __attribute__((always_inline)) uint32_t PIN_SWDIO_TMS_IN(void)
{
    return (DAP_DATA_GPIO->gpio_sw_out & DAP_SWDIO_BIT) != 0U;
}

_Static_assert(offsetof(gpio_group_regs_t, gpio_data_clr) - offsetof(gpio_group_regs_t, gpio_data_set) == 4U,
               "GPIO data_set and data_clr registers must be adjacent");

static inline __attribute__((always_inline)) void PIN_SWDIO_OUT(uint32_t value)
{
    uintptr_t reg = (uintptr_t)&DAP_DATA_GPIO->gpio_data_clr - ((value & 1U) << 2U);
    *(volatile uint32_t *)reg = DAP_SWDIO_BIT;
}

#define PIN_SWDIO_IN() PIN_SWDIO_TMS_IN()
/* Extend the low phase of read bits only. Keep the GPIO load after the four NOPs. */
static inline __attribute__((always_inline)) void PIN_SWDIO_SAMPLE_DELAY(void)
{
    __asm__ volatile ("nop\n\tnop\n\tnop\n\tnop" ::: "memory");
}

#define TIMESTAMP_GET() ((uint32_t)uapi_tcxo_get_us())

/* Optional 4th wire open-drain nRESET on IO13 (GPIO_13); 3-wire SWD users leave it unconnected. */
#define PIN_TDI_OUT(value) ((void)(value))
#define PIN_nTRST_OUT(value) ((void)(value))
#define PIN_nRESET_OUT(value) e528h_dap_nreset_out((uint32_t)(value))
#define PIN_TDI_IN() 0U
#define PIN_TDO_IN() 0U
#define PIN_nTRST_IN() 1U
static inline uint32_t PIN_nRESET_IN(void)
{
    return (DAP_NRESET_GPIO->gpio_sw_out & DAP_NRESET_BIT) != 0U;
}
#define LED_CONNECTED_OUT(value) ((void)(value))
#define LED_RUNNING_OUT(value) ((void)(value))
#define RESET_TARGET() 0U

static inline uint8_t DAP_GetVendorString(char *str)
{
    static const char vendor[] = "Near-DAP";
    memcpy(str, vendor, sizeof(vendor));
    return sizeof(vendor);
}

static inline uint8_t DAP_GetProductString(char *str)
{
    static const char name[] = "E528H CMSIS-DAP";
    memcpy(str, name, sizeof(name));
    return sizeof(name);
}

static inline uint8_t e528h_dap_no_string(char *str)
{
    (void)str;
    return 0;
}

uint8_t e528h_dap_get_serial_string(char *str);

#define DAP_GetSerNumString(str) e528h_dap_get_serial_string(str)
#define DAP_GetTargetDeviceVendorString(str) e528h_dap_no_string(str)
#define DAP_GetTargetDeviceNameString(str) e528h_dap_no_string(str)
#define DAP_GetTargetBoardVendorString(str) e528h_dap_no_string(str)
#define DAP_GetTargetBoardNameString(str) e528h_dap_no_string(str)
static inline uint8_t DAP_GetProductFirmwareVersionString(char *str)
{
    static const char version[] = "Near-DAP 2 Fast-R4";
    memcpy(str, version, sizeof(version));
    return sizeof(version);
}

#endif
