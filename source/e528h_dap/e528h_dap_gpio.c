/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include "DAP_config.h"
#include "gpio.h"
#include "pinctrl.h"
#include "soc_osal.h"

#define WS63_PAD_GPIO_CTRL_BASE 0x4400D800U
#define WS63_PAD_INPUT_ENABLE (1U << 11U)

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

void e528h_dap_port_off(void)
{
    (void)uapi_gpio_set_dir(DAP_SWDIO_PIN, GPIO_DIRECTION_INPUT);
    (void)uapi_gpio_set_dir(DAP_SWCLK_PIN, GPIO_DIRECTION_INPUT);
    (void)uapi_pin_set_mode(DAP_SWDIO_PIN, PIN_MODE_0);
    (void)uapi_pin_set_mode(DAP_SWCLK_PIN, PIN_MODE_0);
    (void)uapi_pin_set_pull(DAP_SWDIO_PIN, PIN_PULL_TYPE_DISABLE);
    (void)uapi_pin_set_pull(DAP_SWCLK_PIN, PIN_PULL_TYPE_DISABLE);
    enable_pad_input(DAP_SWDIO_PIN);
    enable_pad_input(DAP_SWCLK_PIN);
}

void e528h_dap_port_setup(void)
{
    (void)uapi_gpio_set_dir(DAP_SWDIO_PIN, GPIO_DIRECTION_OUTPUT);
    (void)uapi_gpio_set_dir(DAP_SWCLK_PIN, GPIO_DIRECTION_OUTPUT);
    PIN_SWDIO_TMS_SET();
    PIN_SWCLK_TCK_SET();
}
