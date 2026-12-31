/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#ifndef E528H_TRANSPORT_UART_BRIDGE_H
#define E528H_TRANSPORT_UART_BRIDGE_H

#include <stdbool.h>
#include <stdint.h>
#include "uart.h"

void e528h_uart_bridge_init(void);
uart_rx_callback_t e528h_uart_bridge_intercept_at_rx(uart_rx_callback_t sdk_cb);
void e528h_uart_bridge_wake(void);
void e528h_uart_bridge_step(uint32_t *next_wait_ms_out);

void e528h_uart_bridge_on_bin_enter(void);
void e528h_uart_bridge_on_bin_exit(void);
void e528h_uart_bridge_on_sle_data(uint32_t dir_flag, const uint8_t *data, uint16_t len);
void e528h_uart_bridge_on_sle_ctrl(uint32_t ctrl_op);
void e528h_uart_bridge_on_remote_dap_activity(void);
void e528h_uart_bridge_on_sle_disconnect(void);
bool e528h_uart_bridge_suppress_logs(void);

#endif
