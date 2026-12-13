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
#include "fake_clock.h"

#define CPU_CLOCK 240000000U
#define IO_PORT_WRITE_CYCLES 10U
#define DELAY_SLOW_CYCLES 4U
#define DELAY_FAST_CYCLES 5U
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

#define PORT_SWD_SETUP() ((void)0)
#define PORT_OFF() ((void)0)
#define DAP_SETUP() ((void)0)
#define PIN_SWDIO_OUT_ENABLE() ((void)0)
#define PIN_SWDIO_OUT_DISABLE() ((void)0)
#define PIN_SWCLK_TCK_SET() ((void)0)
#define PIN_SWCLK_TCK_CLR() ((void)0)
#define PIN_SWCLK_TCK_IN() 1U
#define PIN_SWDIO_TMS_SET() ((void)0)
#define PIN_SWDIO_TMS_CLR() ((void)0)
#define PIN_SWDIO_TMS_IN() 1U
#define PIN_SWDIO_OUT(value) ((void)(value))
#define PIN_SWDIO_IN() 1U
#define PIN_SWDIO_SAMPLE_DELAY() ((void)0)
#define PIN_TDI_OUT(value) ((void)(value))
#define PIN_nTRST_OUT(value) ((void)(value))
#define PIN_nRESET_OUT(value) ((void)(value))
#define PIN_TDI_IN() 0U
#define PIN_TDO_IN() 0U
#define PIN_nTRST_IN() 1U
#define PIN_nRESET_IN() 1U
#define LED_CONNECTED_OUT(value) ((void)(value))
#define LED_RUNNING_OUT(value) ((void)(value))
#define RESET_TARGET() 0U
#define TIMESTAMP_GET() ((uint32_t)uapi_tcxo_get_us())

static inline void e528h_dap_delay_us(uint32_t delay_us)
{
    uapi_tcxo_delay_us(delay_us);
}

static inline void e528h_dap_yield_1ms(void)
{
    uapi_tcxo_delay_us(1000U);
}

static inline uint8_t DAP_GetVendorString(char *str)
{
    static const char vendor[] = "Near-DAP";
    memcpy(str, vendor, sizeof(vendor));
    return (uint8_t)sizeof(vendor);
}

static inline uint8_t DAP_GetProductString(char *str)
{
    static const char name[] = "E528H CMSIS-DAP";
    memcpy(str, name, sizeof(name));
    return (uint8_t)sizeof(name);
}

static inline uint8_t e528h_dap_no_string(char *str)
{
    (void)str;
    return 0U;
}

static inline uint8_t DAP_GetSerNumString(char *str)
{
    static const char ser[] = "NEARDAP-E20000000001";
    memcpy(str, ser, sizeof(ser));
    return (uint8_t)sizeof(ser);
}

#define DAP_GetTargetDeviceVendorString(str) e528h_dap_no_string(str)
#define DAP_GetTargetDeviceNameString(str) e528h_dap_no_string(str)
#define DAP_GetTargetBoardVendorString(str) e528h_dap_no_string(str)
#define DAP_GetTargetBoardNameString(str) e528h_dap_no_string(str)

static inline uint8_t DAP_GetProductFirmwareVersionString(char *str)
{
    static const char version[] = "Near-DAP 2 Fast-R4";
    memcpy(str, version, sizeof(version));
    return (uint8_t)sizeof(version);
}

#endif
