/*
 * Copyright (c) 2013-2017 ARM Limited. All rights reserved.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Licensed under the Apache License, Version 2.0 (the License); you may
 * not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an AS IS BASIS, WITHOUT
 * WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 * ----------------------------------------------------------------------
 *
 * $Date:        1. December 2017
 * $Revision:    V2.0.0
 *
 * Project:      CMSIS-DAP Source
 * Title:        SW_DP.c CMSIS-DAP SW DP I/O
 *
 *---------------------------------------------------------------------------
 * Modified by Near-DAP Contributors (2026) in compliance with Apache-2.0
 * Section 4(b): added GCC -O2 pragma, placed Fast/Turbo SWD transfer paths in
 * .patch.text.on.itcm (Slow in .patch.text.on.sram), added balanced Fast/Turbo
 * half-cycle delays, out-of-loop XOR-fold parity, and cached clock_delay.
 * Made Turbo optional, added a board delay before sampling SWDIO, and enforced
 * at least 2 trailing idle cycles on SWD write transfers.
 *---------------------------------------------------------------------------*/

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("O2")
#endif

#include "DAP_config.h"
#include "DAP.h"

#if defined(__GNUC__)
#define SWD_ITCM_FUNC __attribute__((section(".patch.text.on.itcm"), noinline))
#define SWD_ITCM_ENTRY __attribute__((section(".patch.text.on.itcm")))
#define SWD_SRAM_FUNC __attribute__((section(".patch.text.on.sram"), noinline))
#else
#define SWD_ITCM_FUNC
#define SWD_ITCM_ENTRY
#define SWD_SRAM_FUNC
#endif

static inline __attribute__((always_inline)) uint32_t swd_parity32(uint32_t v)
{
  v ^= v >> 16U;
  v ^= v >> 8U;
  v ^= v >> 4U;
  v ^= v >> 2U;
  v ^= v >> 1U;
  return v & 1U;
}

static inline __attribute__((always_inline)) void pin_delay_fast_low(void)
{
  __NOP(); __NOP(); __NOP(); __NOP(); __NOP(); __NOP(); __NOP();
}

static inline __attribute__((always_inline)) void pin_delay_fast_high(void)
{
  __NOP(); __NOP(); __NOP();
}

#if defined(DAP_SWJ_TURBO_CLOCK)
static inline __attribute__((always_inline)) void pin_delay_turbo_low(void)
{
  __NOP(); __NOP(); __NOP();
}

static inline __attribute__((always_inline)) void pin_delay_turbo_high(void)
{
}
#endif


// SW Macros

#define PIN_SWCLK_SET PIN_SWCLK_TCK_SET
#define PIN_SWCLK_CLR PIN_SWCLK_TCK_CLR

#define SW_CLOCK_CYCLE()                \
  PIN_SWCLK_CLR();                      \
  PIN_DELAY_LOW();                      \
  PIN_SWCLK_SET();                      \
  PIN_DELAY_HIGH()

#define SW_WRITE_BIT(bit)               \
  PIN_SWDIO_OUT(bit);                   \
  PIN_SWCLK_CLR();                      \
  PIN_DELAY_LOW();                      \
  PIN_SWCLK_SET();                      \
  PIN_DELAY_HIGH()

#define SW_READ_BIT(bit)                \
  PIN_SWCLK_CLR();                      \
  PIN_DELAY_LOW();                      \
  PIN_SWDIO_SAMPLE_DELAY();             \
  bit = PIN_SWDIO_IN();                 \
  PIN_SWCLK_SET();                      \
  PIN_DELAY_HIGH()

#define PIN_DELAY_LOW()  PIN_DELAY_SLOW(DAP_Data.clock_delay)
#define PIN_DELAY_HIGH() PIN_DELAY_SLOW(DAP_Data.clock_delay)


// Generate SWJ Sequence
//   count:  sequence bit count
//   data:   pointer to sequence bit data
//   return: none
#if ((DAP_SWD != 0) || (DAP_JTAG != 0))
void SWJ_Sequence (uint32_t count, const uint8_t *data) {
  uint32_t val;
  uint32_t n;

  val = 0U;
  n = 0U;
  while (count--) {
    if (DAP_TransferAbort) {
      break;
    }
    if (n == 0U) {
      val = *data++;
      n = 8U;
    }
    if (val & 1U) {
      PIN_SWDIO_TMS_SET();
    } else {
      PIN_SWDIO_TMS_CLR();
    }
    SW_CLOCK_CYCLE();
    val >>= 1;
    n--;
  }
}
#endif


// Generate SWD Sequence
//   info:   sequence information
//   swdo:   pointer to SWDIO generated data
//   swdi:   pointer to SWDIO captured data
//   return: none
#if (DAP_SWD != 0)
void SWD_Sequence (uint32_t info, const uint8_t *swdo, uint8_t *swdi) {
  uint32_t val;
  uint32_t bit;
  uint32_t n, k;

  n = info & SWD_SEQUENCE_CLK;
  if (n == 0U) {
    n = 64U;
  }

  if (info & SWD_SEQUENCE_DIN) {
    while (n && !DAP_TransferAbort) {
      val = 0U;
      for (k = 8U; k && n && !DAP_TransferAbort; k--, n--) {
        SW_READ_BIT(bit);
        val >>= 1;
        val  |= bit << 7;
      }
      val >>= k;
      *swdi++ = (uint8_t)val;
    }
  } else {
    while (n && !DAP_TransferAbort) {
      val = *swdo++;
      for (k = 8U; k && n && !DAP_TransferAbort; k--, n--) {
        SW_WRITE_BIT(val);
        val >>= 1;
      }
    }
  }
}
#endif


#if (DAP_SWD != 0)


// SWD Transfer I/O
//   request: A[3:2] RnW APnDP
//   data:    DATA[31:0]
//   return:  ACK[2:0]
#define SWD_TransferFunction(speed, attr) /**/                                  \
attr static uint8_t SWD_Transfer##speed (uint32_t request, uint32_t *data) {    \
  uint32_t ack;                                                                 \
  uint32_t bit;                                                                 \
  uint32_t val;                                                                 \
  uint32_t parity;                                                              \
  const uint32_t swd_delay = DAP_Data.clock_delay;                              \
  (void)swd_delay;                                                              \
                                                                                \
  uint32_t n;                                                                   \
                                                                                \
  /* Packet Request */                                                          \
  parity = 0U;                                                                  \
  SW_WRITE_BIT(1U);                     /* Start Bit */                         \
  bit = request >> 0;                                                           \
  SW_WRITE_BIT(bit);                    /* APnDP Bit */                         \
  parity += bit;                                                                \
  bit = request >> 1;                                                           \
  SW_WRITE_BIT(bit);                    /* RnW Bit */                           \
  parity += bit;                                                                \
  bit = request >> 2;                                                           \
  SW_WRITE_BIT(bit);                    /* A2 Bit */                            \
  parity += bit;                                                                \
  bit = request >> 3;                                                           \
  SW_WRITE_BIT(bit);                    /* A3 Bit */                            \
  parity += bit;                                                                \
  SW_WRITE_BIT(parity);                 /* Parity Bit */                        \
  SW_WRITE_BIT(0U);                     /* Stop Bit */                          \
  SW_WRITE_BIT(1U);                     /* Park Bit */                          \
                                                                                \
  /* Turnaround */                                                              \
  PIN_SWDIO_OUT_DISABLE();                                                      \
  for (n = DAP_Data.swd_conf.turnaround; n; n--) {                              \
    SW_CLOCK_CYCLE();                                                           \
  }                                                                             \
                                                                                \
  /* Acknowledge response */                                                    \
  SW_READ_BIT(bit);                                                             \
  ack  = bit << 0;                                                              \
  SW_READ_BIT(bit);                                                             \
  ack |= bit << 1;                                                              \
  SW_READ_BIT(bit);                                                             \
  ack |= bit << 2;                                                              \
                                                                                \
  if (ack == DAP_TRANSFER_OK) {         /* OK response */                       \
    /* Data transfer */                                                         \
    if (request & DAP_TRANSFER_RnW) {                                           \
      /* Read data */                                                           \
      val = 0U;                                                                 \
      for (n = 32U; n; n--) {                                                   \
        SW_READ_BIT(bit);               /* Read RDATA[0:31] */                  \
        val = (val >> 1U) | (bit << 31U);                                       \
      }                                                                         \
      SW_READ_BIT(bit);                 /* Read Parity */                       \
      parity = swd_parity32(val);                                               \
      if ((parity ^ bit) & 1U) {                                                \
        ack = DAP_TRANSFER_ERROR;                                               \
      }                                                                         \
      if (data) { *data = val; }                                                \
      /* Turnaround */                                                          \
      for (n = DAP_Data.swd_conf.turnaround; n; n--) {                          \
        SW_CLOCK_CYCLE();                                                       \
      }                                                                         \
      PIN_SWDIO_OUT_ENABLE();                                                   \
    } else {                                                                    \
      /* Turnaround */                                                          \
      for (n = DAP_Data.swd_conf.turnaround; n; n--) {                          \
        SW_CLOCK_CYCLE();                                                       \
      }                                                                         \
      PIN_SWDIO_OUT_ENABLE();                                                   \
      /* Write data */                                                          \
      val = *data;                                                              \
      parity = swd_parity32(val);                                               \
      for (n = 32U; n; n--) {                                                   \
        SW_WRITE_BIT(val);              /* Write WDATA[0:31] */                 \
        val >>= 1U;                                                             \
      }                                                                         \
      SW_WRITE_BIT(parity);             /* Write Parity Bit */                  \
    }                                                                           \
    /* Capture Timestamp */                                                     \
    if (request & DAP_TRANSFER_TIMESTAMP) {                                     \
      DAP_Data.timestamp = TIMESTAMP_GET();                                     \
    }                                                                           \
    /* Idle cycles */                                                           \
    n = DAP_Data.transfer.idle_cycles;                                          \
    if ((n < 2U) && ((request & DAP_TRANSFER_RnW) == 0U)) {                     \
      n = 2U;                                                                   \
    }                                                                           \
    if (n) {                                                                    \
      PIN_SWDIO_OUT(0U);                                                        \
      for (; n; n--) {                                                          \
        SW_CLOCK_CYCLE();                                                       \
      }                                                                         \
    }                                                                           \
    PIN_SWDIO_OUT(1U);                                                          \
    return ((uint8_t)ack);                                                      \
  }                                                                             \
                                                                                \
  if ((ack == DAP_TRANSFER_WAIT) || (ack == DAP_TRANSFER_FAULT)) {              \
    /* WAIT or FAULT response */                                                \
    if (DAP_Data.swd_conf.data_phase && ((request & DAP_TRANSFER_RnW) != 0U)) { \
      for (n = 32U+1U; n; n--) {                                                \
        SW_CLOCK_CYCLE();               /* Dummy Read RDATA[0:31] + Parity */   \
      }                                                                         \
    }                                                                           \
    /* Turnaround */                                                            \
    for (n = DAP_Data.swd_conf.turnaround; n; n--) {                            \
      SW_CLOCK_CYCLE();                                                         \
    }                                                                           \
    PIN_SWDIO_OUT_ENABLE();                                                     \
    if (DAP_Data.swd_conf.data_phase && ((request & DAP_TRANSFER_RnW) == 0U)) { \
      PIN_SWDIO_OUT(0U);                                                        \
      for (n = 32U+1U; n; n--) {                                                \
        SW_CLOCK_CYCLE();               /* Dummy Write WDATA[0:31] + Parity */  \
      }                                                                         \
    }                                                                           \
    PIN_SWDIO_OUT(1U);                                                          \
    return ((uint8_t)ack);                                                      \
  }                                                                             \
                                                                                \
  /* Protocol error */                                                          \
  for (n = DAP_Data.swd_conf.turnaround + 32U + 1U; n; n--) {                   \
    SW_CLOCK_CYCLE();                   /* Back off data phase */               \
  }                                                                             \
  PIN_SWDIO_OUT_ENABLE();                                                       \
  PIN_SWDIO_OUT(1U);                                                            \
  return ((uint8_t)ack);                                                        \
}


#undef  PIN_DELAY_LOW
#undef  PIN_DELAY_HIGH
#define PIN_DELAY_LOW()  pin_delay_fast_low()
#define PIN_DELAY_HIGH() pin_delay_fast_high()
SWD_TransferFunction(Fast, SWD_ITCM_FUNC)

#if defined(DAP_SWJ_TURBO_CLOCK)
#undef  PIN_DELAY_LOW
#undef  PIN_DELAY_HIGH
#define PIN_DELAY_LOW()  pin_delay_turbo_low()
#define PIN_DELAY_HIGH() pin_delay_turbo_high()
SWD_TransferFunction(Turbo, SWD_ITCM_FUNC)
#endif

#undef  PIN_DELAY_LOW
#undef  PIN_DELAY_HIGH
#define PIN_DELAY_LOW()  PIN_DELAY_SLOW(swd_delay)
#define PIN_DELAY_HIGH() PIN_DELAY_SLOW(swd_delay)
SWD_TransferFunction(Slow, SWD_SRAM_FUNC)


// SWD Transfer I/O
//   request: A[3:2] RnW APnDP
//   data:    DATA[31:0]
//   return:  ACK[2:0]
SWD_ITCM_ENTRY uint8_t SWD_Transfer(uint32_t request, uint32_t *data) {
  uint8_t fast = DAP_Data.fast_clock;
#if defined(DAP_SWJ_TURBO_CLOCK)
  if (fast >= 2U) {
    return SWD_TransferTurbo(request, data);
  }
#endif
  if (fast != 0U) {
    return SWD_TransferFast(request, data);
  }
  return SWD_TransferSlow(request, data);
}


#endif  /* (DAP_SWD != 0) */
