/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 */

#ifndef E528H_RF_LAB_H
#define E528H_RF_LAB_H
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#define E528H_BIN_CMD_RF_POWER 0x11U
#define E528H_PWR_REPLY_SIZE 4U
bool e528h_rf_lab_power(const uint8_t *req, size_t len, uint8_t info[E528H_PWR_REPLY_SIZE]);

#endif
