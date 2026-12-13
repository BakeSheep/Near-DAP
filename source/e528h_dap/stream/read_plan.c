/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include "stream/read_plan.h"

typedef struct {
    uint32_t addr;
    uint8_t size;
    uint8_t orig_idx;
    bool is_dp_reg;
} plan_item_t;

static bool is_sram_reorderable(const e528h_stream_var_t *v)
{
    return (v->flags & E528H_STREAM_VAR_FLAG_DP_REG) == 0U &&
           v->addr >= E528H_STREAM_SRAM_REGION_START && v->addr < E528H_STREAM_SRAM_REGION_END;
}

void e528h_stream_compile_read_plan(e528h_stream_cfg_t *cfg)
{
    if (cfg == NULL) {
        return;
    }
    cfg->single_mem_fast = false;
    cfg->run_count = 0U;
    cfg->bus_val_count = cfg->var_count;
    for (uint8_t i = 0U; i < cfg->var_count; i++) {
        cfg->var_bus_slot[i] = i;
        cfg->var_bit_shift[i] = 0U;
        cfg->bus_first_var[i] = i;
    }

    if ((cfg->flags & E528H_STREAM_FLAG_SYNTHETIC) != 0U) {
        return;
    }

    if (cfg->var_count == 1U && (cfg->vars[0].flags & E528H_STREAM_VAR_FLAG_DP_REG) == 0U) {
        cfg->single_mem_fast = true;
        cfg->single_mem_addr = cfg->vars[0].addr;
        cfg->single_mem_size = cfg->vars[0].size;
        cfg->single_mem_shift = (uint8_t)((cfg->vars[0].addr & 3U) * 8U);
        cfg->single_mem_csw = (cfg->csw_base & ~0x3FU) | E528H_AP_CSW_ADDRINC_OFF |
                              e528h_stream_csw_size_code(cfg->vars[0].size);
        cfg->bus_val_count = 1U;
        return;
    }

    /* Partition into reorderable architectural SRAM reads (0x20000000..0x3FFFFFFF,
     * promoted to 32-bit aligned words and sorted to maximize AddrInc=Single bursts
     * and merge same-word u8/u16 fields) and fixed-order non-SRAM / peripheral / DP reads. */
    plan_item_t sram_items[E528H_STREAM_MAX_VARS];
    plan_item_t fixed_items[E528H_STREAM_MAX_VARS];
    uint8_t sram_cnt = 0U;
    uint8_t fixed_cnt = 0U;

    for (uint8_t i = 0U; i < cfg->var_count; i++) {
        const e528h_stream_var_t *v = &cfg->vars[i];
        bool is_dp = (v->flags & E528H_STREAM_VAR_FLAG_DP_REG) != 0U;
        if (is_sram_reorderable(v)) {
            plan_item_t it = {
                .addr = v->addr & ~3U,
                .size = 4U,
                .orig_idx = i,
                .is_dp_reg = false,
            };
            cfg->var_bit_shift[i] = (uint8_t)((v->addr & 3U) * 8U);
            /* Insertion-sort ascending by 32-bit aligned word address. */
            uint8_t pos = sram_cnt++;
            while (pos > 0U && sram_items[pos - 1U].addr > it.addr) {
                sram_items[pos] = sram_items[pos - 1U];
                pos--;
            }
            sram_items[pos] = it;
        } else {
            fixed_items[fixed_cnt++] = (plan_item_t){
                .addr = v->addr,
                .size = v->size,
                .orig_idx = i,
                .is_dp_reg = is_dp,
            };
            cfg->var_bit_shift[i] = is_dp ? 0U : (uint8_t)((v->addr & 3U) * 8U);
        }
    }

    uint8_t bus_slot = 0U;

    /* Emit deduplicated 32-bit SRAM runs (all share ADDRINC_SINGLE + SIZE_32 CSW). */
    uint8_t idx = 0U;
    while (idx < sram_cnt) {
        e528h_stream_read_run_t *run = &cfg->runs[cfg->run_count++];
        run->base_addr = sram_items[idx].addr;
        run->csw = (cfg->csw_base & ~0x3FU) | E528H_AP_CSW_ADDRINC_SINGLE | E528H_AP_CSW_SIZE_32;
        run->bus_offset = bus_slot;
        run->size = 4U;
        run->is_dp_reg = false;
        run->count = 0U;

        uint32_t page = run->base_addr & ~0x3FFU;
        uint32_t expected_addr = run->base_addr;
        while (idx < sram_cnt) {
            uint32_t cur_addr = sram_items[idx].addr;
            if (cur_addr != expected_addr || (cur_addr & ~0x3FFU) != page) {
                break;
            }
            uint8_t slot = bus_slot++;
            cfg->bus_first_var[slot] = sram_items[idx].orig_idx;
            while (idx < sram_cnt && sram_items[idx].addr == cur_addr) {
                cfg->var_bus_slot[sram_items[idx].orig_idx] = slot;
                idx++;
            }
            run->count++;
            expected_addr += 4U;
        }
    }

    /* Emit fixed-order non-SRAM / peripheral / DP runs.
     * Uniform AP_CSW_ADDRINC_SINGLE on all memory runs avoids redundant AP_CSW_WR
     * between single-item and multi-item runs of the same width since TAR is rewritten per run. */
    idx = 0U;
    while (idx < fixed_cnt) {
        e528h_stream_read_run_t *run = &cfg->runs[cfg->run_count++];
        run->base_addr = fixed_items[idx].addr;
        run->bus_offset = bus_slot;
        run->size = fixed_items[idx].size;
        run->is_dp_reg = fixed_items[idx].is_dp_reg;
        run->count = 1U;

        cfg->bus_first_var[bus_slot] = fixed_items[idx].orig_idx;
        cfg->var_bus_slot[fixed_items[idx].orig_idx] = bus_slot;
        bus_slot++;

        if (!run->is_dp_reg) {
            uint32_t page = run->base_addr & ~0x3FFU;
            while ((uint8_t)(idx + run->count) < fixed_cnt) {
                const plan_item_t *nxt = &fixed_items[idx + run->count];
                if (nxt->is_dp_reg || nxt->size != run->size) {
                    break;
                }
                uint32_t expected_addr = run->base_addr + (uint32_t)run->count * (uint32_t)run->size;
                if (nxt->addr != expected_addr || (nxt->addr & ~0x3FFU) != page) {
                    break;
                }
                cfg->bus_first_var[bus_slot] = nxt->orig_idx;
                cfg->var_bus_slot[nxt->orig_idx] = bus_slot;
                bus_slot++;
                run->count++;
            }
            run->csw = (cfg->csw_base & ~0x3FU) | E528H_AP_CSW_ADDRINC_SINGLE | e528h_stream_csw_size_code(run->size);
        } else {
            run->csw = 0U;
        }
        idx = (uint8_t)(idx + run->count);
    }

    cfg->bus_val_count = bus_slot;
}
