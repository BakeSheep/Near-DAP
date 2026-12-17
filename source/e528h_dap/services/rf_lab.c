/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 */

#include "services/rf_lab.h"
#include "DAP_config.h"
#include "e528h_dap_transport.h"
#include <string.h>

/* WS63-specific controller defaults from acore.sym. Only link in explicit lab builds.
 * The public max power API in this SDK returns ERRCODE_SLE_UNSUPPORTED.
 * No writes to calibration data or NV. Only configure before connecting. */
extern uint8_t pwr_ctrl_get_dft_tx_power_level(void);
extern void pwr_ctrl_set_dft_tx_power_level(uint8_t level);
extern uint8_t pwr_ctrl_get_nv_max_pwr_lvl(void);

bool e528h_rf_lab_power(const uint8_t *req, size_t len, uint8_t info[E528H_PWR_REPLY_SIZE])
{
    static const int8_t dbm[] = {-6, -2, 2, 6, 10, 14, 16, 20};
    static const char *const names[] = {"-6", "-2", "2", "6", "10", "14", "16", "20"};
    static uint8_t initial = UINT8_MAX;
    e528h_sle_status_t status;
    e528h_dap_sle_get_status(&status);
    if (info == NULL || !status.sle_enabled) {
        return false;
    }
    uint8_t current = pwr_ctrl_get_dft_tx_power_level();
    uint8_t limit = pwr_ctrl_get_nv_max_pwr_lvl();
    if (limit >= sizeof(dbm) || current >= sizeof(dbm)) {
        return false;
    }
    if (len != 0U) {
        if (!req || status.connected || status.connecting || status.scanning ||
            e528h_dap_port_owner() != E528H_DAP_NONE ||
            e528h_dap_stream_running_sink() != E528H_DAP_NONE) {
            return false;
        }
        if (initial == UINT8_MAX) {
            initial = current;
        }
        uint8_t level = UINT8_MAX;
        if (len == 7U && memcmp(req, "DEFAULT", 7U) == 0) {
            level = initial;
        } else {
            for (uint8_t i = 0; i <= limit; i++) {
                if (len == strlen(names[i]) && memcmp(req, names[i], len) == 0) {
                    level = i;
                    break;
                }
            }
        }
        if (level > initial || level > limit) {
            return false;
        }
        pwr_ctrl_set_dft_tx_power_level(level);
        current = pwr_ctrl_get_dft_tx_power_level();
        if (current != level) {
            return false;
        }
    }
    info[0] = current;
    info[1] = (uint8_t)dbm[current];
    info[2] = limit;
    info[3] = (initial == UINT8_MAX) ? current : initial;
    return true;
}
