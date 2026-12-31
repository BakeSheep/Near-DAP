/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include "DAP_config.h"
#include "board/resources.h"
#include "e528h_dap_transport.h"
#include "transport/uart_bridge.h"
#include "gpio.h"

_Static_assert(GPIO_03 == E528H_BOARD_PIN_BOOT_BTN, "BOOT button pin mismatch with board/resources.h");
_Static_assert(GPIO_07 == E528H_BOARD_PIN_UART2_RX, "UART2 RX pin mismatch with board/resources.h");
_Static_assert(GPIO_08 == E528H_BOARD_PIN_UART2_TX, "UART2 TX pin mismatch with board/resources.h");
_Static_assert(DAP_SWDIO_PIN == E528H_BOARD_PIN_SWDIO, "SWDIO pin mismatch with board/resources.h");
_Static_assert(DAP_SWCLK_PIN == E528H_BOARD_PIN_SWCLK, "SWCLK pin mismatch with board/resources.h");
_Static_assert(DAP_NRESET_PIN == E528H_BOARD_PIN_NRESET, "nRESET pin mismatch with board/resources.h");
_Static_assert(GPIO_15 == E528H_BOARD_PIN_TX1_HIZ, "TX1 high-Z pin mismatch with board/resources.h");
#include "pinctrl.h"
#include "soc_osal.h"
#include "uart.h"

#define WS63_PAD_GPIO_CTRL_BASE 0x4400D800U
#define WS63_PAD_INPUT_ENABLE (1U << 11U)

static errcode_t set_tx1_input(void)
{
    errcode_t ret = uapi_gpio_set_dir(GPIO_15, GPIO_DIRECTION_INPUT);
    if (ret != ERRCODE_SUCC) {
        return ret;
    }
    (void)uapi_pin_set_pull(GPIO_15, PIN_PULL_TYPE_DISABLE);
    return uapi_pin_set_mode(GPIO_15, PIN_MODE_0);
}

errcode_t __real_uapi_uart_init(uart_bus_t bus, const uart_pin_config_t *pins, const uart_attr_t *attr,
                              const uart_extra_attr_t *extra_attr, uart_buffer_config_t *buffer_config);

errcode_t __wrap_uapi_uart_init(uart_bus_t bus, const uart_pin_config_t *pins, const uart_attr_t *attr,
                              const uart_extra_attr_t *extra_attr, uart_buffer_config_t *buffer_config)
{
    /* Reserve TX1 as a high-impedance input and RX1 for SWDIO. */
    if (bus == UART_BUS_1) {
        errcode_t ret = set_tx1_input();
        return ret == ERRCODE_SUCC ? ERRCODE_NOT_SUPPORT : ret;
    }
    return __real_uapi_uart_init(bus, pins, attr, extra_attr, buffer_config);
}

errcode_t __real_uapi_uart_register_rx_callback(uart_bus_t bus, uart_rx_condition_t condition,
                                               uint32_t size, uart_rx_callback_t callback);

errcode_t __wrap_uapi_uart_register_rx_callback(uart_bus_t bus, uart_rx_condition_t condition,
                                               uint32_t size, uart_rx_callback_t callback)
{
    /* The SDK can register its log callback after an early UART1 init error. */
    if (bus == UART_BUS_1) {
        return ERRCODE_NOT_SUPPORT;
    }
    if (bus == UART_BUS_0 && callback != NULL) {
        callback = e528h_uart_bridge_intercept_at_rx(callback);
    }
    return __real_uapi_uart_register_rx_callback(bus, condition, size, callback);
}

static void enable_pad_input(pin_t pin)
{
#ifdef CONFIG_PINCTRL_SUPPORT_IE
    (void)uapi_pin_set_ie(pin, PIN_IE_ENABLE);
#else
    volatile uint32_t *control = (volatile uint32_t *)(WS63_PAD_GPIO_CTRL_BASE + sizeof(uint32_t) * pin);
    unsigned int irq = osal_irq_lock();
    *control |= WS63_PAD_INPUT_ENABLE;
    osal_irq_restore(irq);
#endif
}

void e528h_dap_swdio_output(int enable)
{
    unsigned int irq = osal_irq_lock();
    if (enable) {
        DAP_DATA_GPIO->gpio_sw_oen &= ~DAP_SWDIO_BIT;
    } else {
        DAP_DATA_GPIO->gpio_sw_oen |= DAP_SWDIO_BIT;
    }
    osal_irq_restore(irq);
}

void e528h_dap_nreset_out(uint32_t bit)
{
    unsigned int irq = osal_irq_lock();
    if ((bit & 1U) == 0U) {
        /* True open-drain active low: clear data latch before enabling output driver. */
        DAP_NRESET_GPIO->gpio_data_clr = DAP_NRESET_BIT;
        DAP_NRESET_GPIO->gpio_sw_oen &= ~DAP_NRESET_BIT;
    } else {
        /* Release to high-Z input (never drive active-high push-pull 3.3V onto target NRST). */
        DAP_NRESET_GPIO->gpio_sw_oen |= DAP_NRESET_BIT;
    }
    osal_irq_restore(irq);
}

void e528h_dap_delay_us(uint32_t delay_us)
{
    if (delay_us >= 2000U) {
        osal_msleep(delay_us / 1000U);
        delay_us %= 1000U;
    }
    if (delay_us > 0U) {
        uapi_tcxo_delay_us(delay_us);
    }
}

void e528h_dap_yield_1ms(void)
{
    osal_msleep(1U);
}

void e528h_dap_port_off(void)
{
    (void)set_tx1_input();
    e528h_dap_nreset_out(1U);
    (void)uapi_gpio_set_dir(DAP_SWDIO_PIN, GPIO_DIRECTION_INPUT);
    (void)uapi_gpio_set_dir(DAP_SWCLK_PIN, GPIO_DIRECTION_INPUT);
    (void)uapi_gpio_set_dir(DAP_NRESET_PIN, GPIO_DIRECTION_INPUT);
    (void)uapi_pin_set_mode(DAP_SWDIO_PIN, PIN_MODE_0);
    (void)uapi_pin_set_mode(DAP_SWCLK_PIN, PIN_MODE_0);
    (void)uapi_pin_set_mode(DAP_NRESET_PIN, PIN_MODE_0);
    (void)uapi_pin_set_pull(DAP_SWDIO_PIN, PIN_PULL_TYPE_DISABLE);
    (void)uapi_pin_set_pull(DAP_SWCLK_PIN, PIN_PULL_TYPE_DISABLE);
    (void)uapi_pin_set_pull(DAP_NRESET_PIN, PIN_PULL_TYPE_DISABLE);
    (void)uapi_pin_set_ds(DAP_SWDIO_PIN, PIN_DS_0);
    (void)uapi_pin_set_ds(DAP_SWCLK_PIN, PIN_DS_0);
    enable_pad_input(DAP_SWDIO_PIN);
    enable_pad_input(DAP_SWCLK_PIN);
    enable_pad_input(DAP_NRESET_PIN);
}

void e528h_dap_port_setup(void)
{
    /* Use DS0 on IO12 to soften SWCLK edges. The WS63 HAL may not support drive selection on RX1. */
    (void)uapi_pin_set_ds(DAP_SWDIO_PIN, PIN_DS_0);
    (void)uapi_pin_set_ds(DAP_SWCLK_PIN, PIN_DS_0);
    /* Preload SWDIO/SWCLK latches HIGH before enabling output drivers to prevent low attach glitches. */
    PIN_SWDIO_TMS_SET();
    PIN_SWCLK_TCK_SET();
    (void)uapi_gpio_set_dir(DAP_SWDIO_PIN, GPIO_DIRECTION_OUTPUT);
    (void)uapi_gpio_set_dir(DAP_SWCLK_PIN, GPIO_DIRECTION_OUTPUT);
    /* Keep nRESET released in open-drain input with internal weak pull-up so 3-wire users read HIGH. */
    e528h_dap_nreset_out(1U);
    (void)uapi_pin_set_mode(DAP_NRESET_PIN, PIN_MODE_0);
    (void)uapi_pin_set_pull(DAP_NRESET_PIN, PIN_PULL_TYPE_UP);
    enable_pad_input(DAP_NRESET_PIN);
}

void e528h_dap_gpio_init_boot_button(void)
{
    /* S2 (BOOT) on GPIO_03: active HIGH via 4.7k to 3.3V with external 100k pulldown. */
    (void)uapi_pin_set_mode(GPIO_03, PIN_MODE_0);
    (void)uapi_gpio_set_dir(GPIO_03, GPIO_DIRECTION_INPUT);
    (void)uapi_pin_set_pull(GPIO_03, PIN_PULL_TYPE_DOWN);
    enable_pad_input(GPIO_03);
}

bool e528h_dap_gpio_read_boot_button(void)
{
    return uapi_gpio_get_val(GPIO_03) == GPIO_LEVEL_HIGH;
}

void e528h_dap_gpio_config_uart2(bool enable)
{
    if (enable) {
        /* WS63 IO MUX: GPIO_07 PIN_MODE_2 = UART2_RXD, GPIO_08 PIN_MODE_2 = UART2_TXD.
         * Pull RX2 up internally so an unconnected header pin never floats into false start bits. */
        (void)uapi_pin_set_mode(GPIO_07, PIN_MODE_2);
        (void)uapi_pin_set_pull(GPIO_07, PIN_PULL_TYPE_UP);
        enable_pad_input(GPIO_07);
        (void)uapi_pin_set_mode(GPIO_08, PIN_MODE_2);
        (void)uapi_pin_set_pull(GPIO_08, PIN_PULL_TYPE_DISABLE);
    } else {
        /* Park both pins as pulled-up inputs so an attached target MCU never sees a fake BREAK. */
        (void)uapi_gpio_set_dir(GPIO_07, GPIO_DIRECTION_INPUT);
        (void)uapi_gpio_set_dir(GPIO_08, GPIO_DIRECTION_INPUT);
        (void)uapi_pin_set_mode(GPIO_07, PIN_MODE_0);
        (void)uapi_pin_set_mode(GPIO_08, PIN_MODE_0);
        (void)uapi_pin_set_pull(GPIO_07, PIN_PULL_TYPE_UP);
        (void)uapi_pin_set_pull(GPIO_08, PIN_PULL_TYPE_UP);
    }
}
