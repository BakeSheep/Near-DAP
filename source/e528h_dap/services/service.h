/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#ifndef E528H_SERVICES_SERVICE_H
#define E528H_SERVICES_SERVICE_H

#include <stddef.h>
#include <stdint.h>

#include "core/session.h"

/*
 * Uniform optional-service contract (header-only in production builds).
 *
 * Design invariants:
 * - Opening a non-SWD service NEVER acquires the SWD arbiter.
 * - Services allocate board peripherals/pins/DMA atomically via board/resources.h
 *   and roll back all partial acquisitions on failure.
 * - Service ownership is bound to a transport session (sink, generation); close
 *   and on_disconnect release only resources owned by that service session.
 * - Test-only services are gated behind E528H_ENABLE_TEST_SERVICES and are never
 *   compiled into the default WS63 production firmware image.
 */

typedef enum {
    E528H_SERVICE_IDENTIFY = 1,
#ifdef E528H_ENABLE_TEST_SERVICES
    E528H_SERVICE_SERIAL_MOCK = 0x80,
    E528H_SERVICE_AUX_TIMER_MOCK = 0x81,
#endif
} e528h_service_id_t;

typedef enum {
    E528H_SVC_OK = 0,
    E528H_SVC_ERR_PARAM = -1,
    E528H_SVC_ERR_BUSY = -2,
    E528H_SVC_ERR_CONFLICT = -3,
    E528H_SVC_ERR_NO_DMA = -4,
    E528H_SVC_ERR_NOT_OPEN = -5,
    E528H_SVC_ERR_STALE_SESSION = -6,
} e528h_service_status_t;

#define E528H_SVC_CAP_NON_SWD (1U << 0U)
#define E528H_SVC_CAP_BOUNDED_QUEUE (1U << 1U)
#define E528H_SVC_CAP_TX_CREDITS (1U << 2U)
#define E528H_SVC_CAP_USES_DMA (1U << 3U)

typedef struct {
    e528h_service_id_t id;
    uint32_t (*capabilities)(void);
    int (*open)(e528h_dap_session_t session, const void *cfg, size_t cfg_len);
    int (*submit)(e528h_dap_session_t session, const uint8_t *data, size_t len);
    void (*cancel)(e528h_dap_session_t session);
    void (*close)(e528h_dap_session_t session);
    void (*on_disconnect)(e528h_dap_session_t session);
} e528h_service_ops_t;

#endif
