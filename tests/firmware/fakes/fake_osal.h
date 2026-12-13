/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#ifndef NEAR_DAP_FAKE_OSAL_H
#define NEAR_DAP_FAKE_OSAL_H

#include <stdbool.h>
#include <stdint.h>

#define OSAL_SUCCESS 0
#define OSAL_FAILURE (-1)
#define OSAL_ETIME (-2)

typedef struct {
    bool initialized;
    bool locked;
    uint32_t lock_count;
} osal_mutex;

typedef struct {
    bool initialized;
    uint32_t count;
    uint32_t up_count;
} osal_semaphore;

void fake_osal_reset(void);
uint32_t fake_osal_irq_depth(void);
uint32_t fake_osal_irq_violations(void);
void fake_osal_set_abort_on_irq_violation(bool enable);

unsigned int osal_irq_lock(void);
void osal_irq_restore(unsigned int irq);

int osal_mutex_init(osal_mutex *mutex);
void osal_mutex_destroy(osal_mutex *mutex);
int osal_mutex_lock(osal_mutex *mutex);
bool osal_mutex_trylock(osal_mutex *mutex);
void osal_mutex_unlock(osal_mutex *mutex);

int osal_sem_init(osal_semaphore *sem, int val);
void osal_sem_destroy(osal_semaphore *sem);
void osal_sem_up(osal_semaphore *sem);
int osal_sem_down(osal_semaphore *sem);
int osal_sem_down_timeout(osal_semaphore *sem, unsigned int timeout_ms);

void osal_msleep(unsigned int ms);

#endif
