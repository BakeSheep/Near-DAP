/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 Near-DAP Contributors
 * See LICENSE and LICENSE-EXCEPTION for full terms.
 */

#ifndef NEAR_DAP_TEST_ASSERT_H
#define NEAR_DAP_TEST_ASSERT_H

#include <stdio.h>
#include <stdlib.h>

#define TEST_CHECK(cond)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            (void)fprintf(stderr, "TEST_CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

#endif
