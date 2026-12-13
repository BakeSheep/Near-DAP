/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#include "fake_osal.h"
#include <stdio.h>
#include <stdlib.h>
#include "fake_clock.h"

static uint32_t g_irq_depth;
static uint32_t g_irq_violations;
static bool g_abort_on_violation = true;

static void check_not_in_irq_lock(const char *op)
{
    if (g_irq_depth > 0U) {
        g_irq_violations++;
        if (g_abort_on_violation) {
            (void)fprintf(stderr, "FAKE_OSAL: %s called while IRQ lock depth=%u\n", op, g_irq_depth);
            abort();
        }
    }
}

void fake_osal_reset(void)
{
    g_irq_depth = 0U;
    g_irq_violations = 0U;
    g_abort_on_violation = true;
}

uint32_t fake_osal_irq_depth(void)
{
    return g_irq_depth;
}

uint32_t fake_osal_irq_violations(void)
{
    return g_irq_violations;
}

void fake_osal_set_abort_on_irq_violation(bool enable)
{
    g_abort_on_violation = enable;
}

unsigned int osal_irq_lock(void)
{
    unsigned int prev = g_irq_depth;
    g_irq_depth++;
    return prev;
}

void osal_irq_restore(unsigned int irq)
{
    if (g_irq_depth == 0U || irq != g_irq_depth - 1U) {
        (void)fprintf(stderr, "FAKE_OSAL: mismatched osal_irq_restore(%u) at depth=%u\n", irq, g_irq_depth);
        abort();
    }
    g_irq_depth = irq;
}

int osal_mutex_init(osal_mutex *mutex)
{
    if (mutex == NULL) {
        return OSAL_FAILURE;
    }
    mutex->initialized = true;
    mutex->locked = false;
    mutex->lock_count = 0U;
    return OSAL_SUCCESS;
}

void osal_mutex_destroy(osal_mutex *mutex)
{
    if (mutex != NULL) {
        mutex->initialized = false;
        mutex->locked = false;
    }
}

int osal_mutex_lock(osal_mutex *mutex)
{
    check_not_in_irq_lock("osal_mutex_lock");
    if (mutex == NULL || !mutex->initialized || mutex->locked) {
        return OSAL_FAILURE;
    }
    mutex->locked = true;
    mutex->lock_count++;
    return OSAL_SUCCESS;
}

bool osal_mutex_trylock(osal_mutex *mutex)
{
    check_not_in_irq_lock("osal_mutex_trylock");
    if (mutex == NULL || !mutex->initialized || mutex->locked) {
        return false;
    }
    mutex->locked = true;
    mutex->lock_count++;
    return true;
}

void osal_mutex_unlock(osal_mutex *mutex)
{
    if (mutex == NULL || !mutex->initialized || !mutex->locked) {
        (void)fprintf(stderr, "FAKE_OSAL: invalid osal_mutex_unlock\n");
        abort();
    }
    mutex->locked = false;
}

int osal_sem_init(osal_semaphore *sem, int val)
{
    if (sem == NULL || val < 0) {
        return OSAL_FAILURE;
    }
    sem->initialized = true;
    sem->count = (uint32_t)val;
    sem->up_count = 0U;
    return OSAL_SUCCESS;
}

void osal_sem_destroy(osal_semaphore *sem)
{
    if (sem != NULL) {
        sem->initialized = false;
        sem->count = 0U;
    }
}

void osal_sem_up(osal_semaphore *sem)
{
    check_not_in_irq_lock("osal_sem_up");
    if (sem == NULL || !sem->initialized) {
        return;
    }
    sem->count++;
    sem->up_count++;
}

int osal_sem_down(osal_semaphore *sem)
{
    check_not_in_irq_lock("osal_sem_down");
    if (sem == NULL || !sem->initialized || sem->count == 0U) {
        return OSAL_FAILURE;
    }
    sem->count--;
    return OSAL_SUCCESS;
}

int osal_sem_down_timeout(osal_semaphore *sem, unsigned int timeout_ms)
{
    check_not_in_irq_lock("osal_sem_down_timeout");
    if (sem == NULL || !sem->initialized) {
        return OSAL_FAILURE;
    }
    if (sem->count > 0U) {
        sem->count--;
        return OSAL_SUCCESS;
    }
    fake_clock_advance_us((uint64_t)timeout_ms * 1000ULL);
    return OSAL_ETIME;
}

void osal_msleep(unsigned int ms)
{
    check_not_in_irq_lock("osal_msleep");
    fake_clock_advance_us((uint64_t)ms * 1000ULL);
}
