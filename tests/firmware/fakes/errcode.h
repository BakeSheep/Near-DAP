/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#ifndef NEAR_DAP_FAKE_ERRCODE_H
#define NEAR_DAP_FAKE_ERRCODE_H

#include <stdint.h>

typedef uint32_t errcode_t;

#define ERRCODE_SUCC 0U
#define ERRCODE_FAIL 1U
#define ERRCODE_NOT_SUPPORT 2U
#define ERRCODE_INVALID_PARAM 3U

#endif
