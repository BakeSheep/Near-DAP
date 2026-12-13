/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include "protocol/dap_validate.h"
#include "DAP_config.h"
#include "DAP.h"

static uint16_t get_u16_le(const uint8_t *bytes)
{
    return (uint16_t)bytes[0] | (uint16_t)((uint16_t)bytes[1] << 8U);
}

static bool add_rsp_bounded(size_t *rsp_size, size_t add, size_t max_rsp_capacity)
{
    if (add > max_rsp_capacity || *rsp_size > max_rsp_capacity - add) {
        return false;
    }
    *rsp_size += add;
    return true;
}

static size_t dap_info_max_response_len(uint8_t info_id)
{
    switch (info_id) {
        case DAP_ID_VENDOR:
        case DAP_ID_PRODUCT:
        case DAP_ID_SER_NUM:
        case DAP_ID_DAP_FW_VER:
        case DAP_ID_DEVICE_VENDOR:
        case DAP_ID_DEVICE_NAME:
        case DAP_ID_BOARD_VENDOR:
        case DAP_ID_BOARD_NAME:
        case DAP_ID_PRODUCT_FW_VER:
            return E528H_DAP_INFO_MAX_RESPONSE_SIZE;
        case DAP_ID_CAPABILITIES:
        case DAP_ID_PACKET_SIZE:
            return 4U;
        case DAP_ID_TIMESTAMP_CLOCK:
        case DAP_ID_UART_RX_BUFFER_SIZE:
        case DAP_ID_UART_TX_BUFFER_SIZE:
        case DAP_ID_SWO_BUFFER_SIZE:
            return 6U;
        case DAP_ID_PACKET_COUNT:
            return 3U;
        default:
            return 2U;
    }
}

/* Match cmsis_dap/DAP.c DAP_SWD_Transfer() response emission rules exactly:
 * - Read ops check MATCH_VALUE only; normal reads emit 4 B data plus 4 B timestamp
 *   when TIMESTAMP is set, regardless of MATCH_MASK.
 * - Write ops check MATCH_MASK only; normal writes emit 4 B timestamp when
 *   TIMESTAMP is set, regardless of MATCH_VALUE. */
static bool validate_transfer_len(const uint8_t *packet, size_t max_size, size_t max_rsp_capacity,
                                  size_t *req_out, size_t *rsp_out)
{
    size_t index = 3U;
    size_t response_size = 3U;
    if (max_size < index || response_size > max_rsp_capacity) {
        return false;
    }
    for (uint8_t i = 0U; i < packet[2]; i++) {
        if (index >= max_size) {
            return false;
        }
        uint8_t op = packet[index++];
        if ((op & DAP_TRANSFER_RnW) != 0U) {
            if ((op & DAP_TRANSFER_MATCH_VALUE) != 0U) {
                if (max_size - index < 4U) {
                    return false;
                }
                index += 4U;
            } else {
                size_t emit = 4U;
#if (TIMESTAMP_CLOCK != 0U)
                if ((op & DAP_TRANSFER_TIMESTAMP) != 0U) {
                    emit += 4U;
                }
#endif
                if (!add_rsp_bounded(&response_size, emit, max_rsp_capacity)) {
                    return false;
                }
            }
        } else {
            if (max_size - index < 4U) {
                return false;
            }
            index += 4U;
#if (TIMESTAMP_CLOCK != 0U)
            if ((op & DAP_TRANSFER_MATCH_MASK) == 0U && (op & DAP_TRANSFER_TIMESTAMP) != 0U) {
                if (!add_rsp_bounded(&response_size, 4U, max_rsp_capacity)) {
                    return false;
                }
            }
#endif
        }
    }
    *req_out = index;
    *rsp_out = response_size;
    return true;
}

static bool validate_swd_sequence_len(const uint8_t *packet, size_t max_size, size_t max_rsp_capacity,
                                      size_t *req_out, size_t *rsp_out)
{
    size_t index = 2U;
    size_t response_size = 2U;
    if (max_size < index || response_size > max_rsp_capacity) {
        return false;
    }
    for (uint8_t i = 0U; i < packet[1]; i++) {
        if (index >= max_size) {
            return false;
        }
        uint8_t op = packet[index++];
        uint8_t count = op & SWD_SEQUENCE_CLK;
        size_t bytes = (count == 0U) ? 8U : ((size_t)count + 7U) / 8U;
        if ((op & SWD_SEQUENCE_DIN) != 0U) {
            if (!add_rsp_bounded(&response_size, bytes, max_rsp_capacity)) {
                return false;
            }
        } else {
            if (max_size - index < bytes) {
                return false;
            }
            index += bytes;
        }
    }
    *req_out = index;
    *rsp_out = response_size;
    return true;
}

static bool validate_single_command(const uint8_t *packet, size_t max_size, size_t max_rsp_capacity,
                                    bool in_atomic, size_t *req_out, size_t *rsp_out, bool *abortable_out)
{
    if (max_size == 0U) {
        return false;
    }
    switch (packet[0]) {
        case ID_DAP_Info: {
            if (max_size < 2U) {
                return false;
            }
            size_t rsp_len = dap_info_max_response_len(packet[1]);
            if (rsp_len > max_rsp_capacity) {
                return false;
            }
            *req_out = 2U;
            *rsp_out = rsp_len;
            return true;
        }
        case ID_DAP_Connect:
            if (in_atomic || max_size < 2U || max_rsp_capacity < 2U) {
                return false;
            }
            *req_out = 2U;
            *rsp_out = 2U;
            return true;
        case ID_DAP_SWD_Configure:
            if (max_size < 2U || max_rsp_capacity < 2U) {
                return false;
            }
            *req_out = 2U;
            *rsp_out = 2U;
            return true;
        case ID_DAP_Disconnect:
            if (in_atomic || max_rsp_capacity < 2U) {
                return false;
            }
            *req_out = 1U;
            *rsp_out = 2U;
            return true;
        case ID_DAP_ResetTarget:
            if (max_rsp_capacity < 3U) {
                return false;
            }
            *req_out = 1U;
            *rsp_out = 3U;
            return true;
        case ID_DAP_HostStatus:
        case ID_DAP_Delay:
            if (max_size < 3U || max_rsp_capacity < 2U) {
                return false;
            }
            *req_out = 3U;
            *rsp_out = 2U;
            return true;
        case ID_DAP_SWJ_Pins:
            if (max_size < 7U || max_rsp_capacity < 2U) {
                return false;
            }
            *req_out = 7U;
            *rsp_out = 2U;
            *abortable_out = true;
            return true;
        case ID_DAP_SWJ_Clock:
            if (max_size < 5U || max_rsp_capacity < 2U) {
                return false;
            }
            *req_out = 5U;
            *rsp_out = 2U;
            return true;
        case ID_DAP_WriteABORT:
        case ID_DAP_TransferConfigure:
            if (max_size < 6U || max_rsp_capacity < 2U) {
                return false;
            }
            *req_out = 6U;
            *rsp_out = 2U;
            return true;
        case ID_DAP_SWJ_Sequence: {
            if (max_size < 2U || max_rsp_capacity < 2U) {
                return false;
            }
            size_t req_len = 2U + (packet[1] == 0U ? 32U : ((size_t)packet[1] + 7U) / 8U);
            if (max_size < req_len) {
                return false;
            }
            *req_out = req_len;
            *rsp_out = 2U;
            *abortable_out = true;
            return true;
        }
        case ID_DAP_Transfer:
            *abortable_out = true;
            return validate_transfer_len(packet, max_size, max_rsp_capacity, req_out, rsp_out);
        case ID_DAP_TransferBlock: {
            if (max_size < 5U || max_rsp_capacity < 4U) {
                return false;
            }
            size_t data_size = 4U * (size_t)get_u16_le(packet + 2);
            *abortable_out = true;
            if ((packet[4] & DAP_TRANSFER_RnW) != 0U) {
                if (data_size > max_rsp_capacity - 4U) {
                    return false;
                }
                *req_out = 5U;
                *rsp_out = data_size + 4U;
                return true;
            }
            if (max_size < 5U || data_size > max_size - 5U) {
                return false;
            }
            *req_out = 5U + data_size;
            *rsp_out = 4U;
            return true;
        }
        case ID_DAP_SWD_Sequence:
            *abortable_out = true;
            return validate_swd_sequence_len(packet, max_size, max_rsp_capacity, req_out, rsp_out);
        default:
            return false;
    }
}

static void cap_retry_count(uint8_t *value)
{
    if (get_u16_le(value) > E528H_DAP_MAX_RETRIES) {
        value[0] = (uint8_t)(E528H_DAP_MAX_RETRIES & 0xFFU);
        value[1] = (uint8_t)((E528H_DAP_MAX_RETRIES >> 8U) & 0xFFU);
    }
}

bool e528h_dap_validate_command(const uint8_t *packet, size_t size, size_t max_rsp_capacity,
                                e528h_dap_validate_info_t *info_out)
{
    if (packet == NULL || size == 0U || size > DAP_PACKET_SIZE ||
        max_rsp_capacity == 0U || max_rsp_capacity > DAP_PACKET_SIZE) {
        return false;
    }

    e528h_dap_validate_info_t info = {
        .req_len = 0U,
        .max_rsp_len = 0U,
        .abortable = false,
        .is_atomic = false,
    };

    if (packet[0] == ID_DAP_ExecuteCommands) {
        if (size < 2U || max_rsp_capacity < 2U) {
            return false;
        }
        uint8_t count = packet[1];
        if (count == 0U || count > E528H_DAP_ATOMIC_MAX_COMMANDS) {
            return false;
        }
        size_t offset = 2U;
        size_t total_rsp = 2U;
        for (uint8_t i = 0U; i < count; i++) {
            size_t sub_req = 0U;
            size_t sub_rsp = 0U;
            if (!validate_single_command(packet + offset, size - offset, max_rsp_capacity - total_rsp,
                                         true, &sub_req, &sub_rsp, &info.abortable)) {
                return false;
            }
            offset += sub_req;
            total_rsp += sub_rsp;
        }
        if (offset != size) {
            return false;
        }
        info.req_len = offset;
        info.max_rsp_len = total_rsp;
        info.is_atomic = true;
    } else {
        if (!validate_single_command(packet, size, max_rsp_capacity, false,
                                     &info.req_len, &info.max_rsp_len, &info.abortable) ||
            info.req_len != size) {
            return false;
        }
    }

    if (info_out != NULL) {
        *info_out = info;
    }
    return true;
}

bool e528h_dap_validate_and_sanitize(uint8_t *packet, size_t size, size_t max_rsp_capacity,
                                     e528h_dap_validate_info_t *info_out)
{
    e528h_dap_validate_info_t info;
    if (!e528h_dap_validate_command(packet, size, max_rsp_capacity, &info)) {
        return false;
    }
    if (info.is_atomic) {
        uint8_t count = packet[1];
        size_t offset = 2U;
        for (uint8_t i = 0U; i < count; i++) {
            size_t sub_req = 0U;
            size_t sub_rsp = 0U;
            bool dummy = false;
            (void)validate_single_command(packet + offset, size - offset, max_rsp_capacity,
                                         true, &sub_req, &sub_rsp, &dummy);
            if (packet[offset] == ID_DAP_TransferConfigure) {
                cap_retry_count(packet + offset + 2U);
                cap_retry_count(packet + offset + 4U);
            }
            offset += sub_req;
        }
    } else if (packet[0] == ID_DAP_TransferConfigure) {
        cap_retry_count(packet + 2U);
        cap_retry_count(packet + 4U);
    }

    if (info_out != NULL) {
        *info_out = info;
    }
    return true;
}
