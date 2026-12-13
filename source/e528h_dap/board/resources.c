/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include "board/resources.h"
#include <stddef.h>
#include <string.h>

void e528h_res_init(e528h_res_manager_t *mgr, uint8_t dma_total)
{
    if (mgr == NULL) {
        return;
    }
    (void)memset(mgr, 0, sizeof(*mgr));
    mgr->dma_total = dma_total;
    mgr->allocated_mask = E528H_RES_FIXED_SYSTEM;
    mgr->leases[0].active = true;
    mgr->leases[0].owner_id = E528H_RES_OWNER_SYSTEM;
    mgr->leases[0].res_mask = E528H_RES_FIXED_SYSTEM;
    mgr->leases[0].dma_channels = 0U;
}

bool e528h_res_acquire(e528h_res_manager_t *mgr, uint32_t owner_id, uint32_t res_mask, uint8_t dma_channels)
{
    if (mgr == NULL || owner_id == 0U || owner_id == E528H_RES_OWNER_SYSTEM) {
        return false;
    }
    if ((mgr->allocated_mask & res_mask) != 0U) {
        return false;
    }
    if (dma_channels > (uint8_t)(mgr->dma_total - mgr->dma_used)) {
        return false;
    }

    size_t slot = E528H_RES_MAX_OWNERS;
    for (size_t i = 0U; i < E528H_RES_MAX_OWNERS; i++) {
        if (mgr->leases[i].active && mgr->leases[i].owner_id == owner_id) {
            slot = i;
            break;
        }
        if (!mgr->leases[i].active && slot == E528H_RES_MAX_OWNERS) {
            slot = i;
        }
    }
    if (slot == E528H_RES_MAX_OWNERS) {
        return false;
    }

    mgr->allocated_mask |= res_mask;
    mgr->dma_used = (uint8_t)(mgr->dma_used + dma_channels);
    mgr->leases[slot].active = true;
    mgr->leases[slot].owner_id = owner_id;
    mgr->leases[slot].res_mask |= res_mask;
    mgr->leases[slot].dma_channels = (uint8_t)(mgr->leases[slot].dma_channels + dma_channels);
    return true;
}

bool e528h_res_release(e528h_res_manager_t *mgr, uint32_t owner_id)
{
    if (mgr == NULL || owner_id == 0U || owner_id == E528H_RES_OWNER_SYSTEM) {
        return false;
    }
    for (size_t i = 0U; i < E528H_RES_MAX_OWNERS; i++) {
        if (mgr->leases[i].active && mgr->leases[i].owner_id == owner_id) {
            uint32_t mask = mgr->leases[i].res_mask & (~E528H_RES_FIXED_SYSTEM);
            mgr->allocated_mask &= ~mask;
            if (mgr->dma_used >= mgr->leases[i].dma_channels) {
                mgr->dma_used = (uint8_t)(mgr->dma_used - mgr->leases[i].dma_channels);
            } else {
                mgr->dma_used = 0U;
            }
            mgr->leases[i].active = false;
            mgr->leases[i].owner_id = 0U;
            mgr->leases[i].res_mask = 0U;
            mgr->leases[i].dma_channels = 0U;
            return true;
        }
    }
    return false;
}

uint8_t e528h_res_available_dma(const e528h_res_manager_t *mgr)
{
    if (mgr == NULL || mgr->dma_used > mgr->dma_total) {
        return 0U;
    }
    return (uint8_t)(mgr->dma_total - mgr->dma_used);
}

bool e528h_res_is_allocated(const e528h_res_manager_t *mgr, uint32_t res_bit)
{
    if (mgr == NULL || res_bit == 0U) {
        return false;
    }
    return (mgr->allocated_mask & res_bit) == res_bit;
}
