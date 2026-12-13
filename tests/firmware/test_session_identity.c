/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include <stdio.h>
#include "DAP_config.h"
#include "e528h_dap_transport.h"
#include "fake_clock.h"
#include "fake_osal.h"
#include "test_assert.h"

static void test_same_session(void)
{
    const e528h_dap_session_t uart_g1 = { E528H_STREAM_SINK_UART, 1U };
    const e528h_dap_session_t uart_g1_copy = { E528H_STREAM_SINK_UART, 1U };
    const e528h_dap_session_t uart_g2 = { E528H_STREAM_SINK_UART, 2U };
    const e528h_dap_session_t sle_g1 = { E528H_STREAM_SINK_SLE, 1U };
    const e528h_dap_session_t wifi_g1 = { E528H_STREAM_SINK_WIFI, 1U };
    const e528h_dap_session_t none_g0 = { E528H_DAP_NONE, 0U };

    TEST_CHECK(e528h_dap_same_session(uart_g1, uart_g1_copy));
    TEST_CHECK(!e528h_dap_same_session(uart_g1, uart_g2));
    TEST_CHECK(!e528h_dap_same_session(uart_g1, sle_g1));
    TEST_CHECK(!e528h_dap_same_session(sle_g1, wifi_g1));
    TEST_CHECK(!e528h_dap_same_session(uart_g1, none_g0));
}

static void test_priority_order(void)
{
    /* Priority invariant: UART > SLE > WIFI > NONE. */
    TEST_CHECK(e528h_dap_higher_priority(E528H_STREAM_SINK_UART, E528H_DAP_NONE));
    TEST_CHECK(e528h_dap_higher_priority(E528H_STREAM_SINK_SLE, E528H_DAP_NONE));
    TEST_CHECK(e528h_dap_higher_priority(E528H_STREAM_SINK_WIFI, E528H_DAP_NONE));
    TEST_CHECK(!e528h_dap_higher_priority(E528H_DAP_NONE, E528H_DAP_NONE));
    TEST_CHECK(!e528h_dap_higher_priority(E528H_DAP_NONE, E528H_STREAM_SINK_WIFI));

    TEST_CHECK(e528h_dap_higher_priority(E528H_STREAM_SINK_UART, E528H_STREAM_SINK_SLE));
    TEST_CHECK(e528h_dap_higher_priority(E528H_STREAM_SINK_UART, E528H_STREAM_SINK_WIFI));
    TEST_CHECK(e528h_dap_higher_priority(E528H_STREAM_SINK_SLE, E528H_STREAM_SINK_WIFI));

    TEST_CHECK(!e528h_dap_higher_priority(E528H_STREAM_SINK_UART, E528H_STREAM_SINK_UART));
    TEST_CHECK(!e528h_dap_higher_priority(E528H_STREAM_SINK_SLE, E528H_STREAM_SINK_SLE));
    TEST_CHECK(!e528h_dap_higher_priority(E528H_STREAM_SINK_WIFI, E528H_STREAM_SINK_WIFI));

    TEST_CHECK(!e528h_dap_higher_priority(E528H_STREAM_SINK_SLE, E528H_STREAM_SINK_UART));
    TEST_CHECK(!e528h_dap_higher_priority(E528H_STREAM_SINK_WIFI, E528H_STREAM_SINK_UART));
    TEST_CHECK(!e528h_dap_higher_priority(E528H_STREAM_SINK_WIFI, E528H_STREAM_SINK_SLE));
}

static void test_fake_osal_irq_guard(void)
{
    fake_clock_reset(1000ULL);
    fake_osal_reset();
    fake_osal_set_abort_on_irq_violation(false);

    osal_semaphore sem;
    TEST_CHECK(osal_sem_init(&sem, 0) == OSAL_SUCCESS);

    unsigned int irq = osal_irq_lock();
    TEST_CHECK(fake_osal_irq_depth() == 1U);
    osal_sem_up(&sem);
    TEST_CHECK(fake_osal_irq_violations() == 1U);
    osal_irq_restore(irq);
    TEST_CHECK(fake_osal_irq_depth() == 0U);

    TEST_CHECK(osal_sem_down(&sem) == OSAL_SUCCESS);
    TEST_CHECK(osal_sem_down_timeout(&sem, 5U) == OSAL_ETIME);
    TEST_CHECK(fake_clock_now_us() == 6000ULL);
}

int main(void)
{
    test_same_session();
    test_priority_order();
    test_fake_osal_irq_guard();
    (void)printf("test_session_identity: PASS\n");
    return 0;
}
