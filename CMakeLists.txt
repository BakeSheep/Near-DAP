# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

cmake_minimum_required(VERSION 3.14.1)

if(NOT DEFINED FBB_SDK_DIR)
    set(FBB_SDK_DIR "$ENV{FBB_SDK_DIR}")
endif()
if(NOT EXISTS "${FBB_SDK_DIR}/build/cmake/project.cmake")
    message(FATAL_ERROR "Set FBB_SDK_DIR to the WS63 SDK src directory.")
endif()

# The standalone probe owns the SLE callbacks and does not need SDK samples.
list(REMOVE_ITEM RAM_COMPONENT samples mesh_samples)
# WS63 include paths can exceed the Windows process command-line limit.
set(CMAKE_NINJA_FORCE_RESPONSE_FILE ON)
include("${FBB_SDK_DIR}/build/cmake/project.cmake")
project(near_dap C ASM CXX)

if(BIN_NAME STREQUAL "ws63-liteos-app")
    if(TARGET ws63_liteos_app)
        # Reserve the SDK radar worker slots for the probe and wireless stack.
        target_compile_definitions(ws63_liteos_app PRIVATE DISABLE_RADAR)
    endif()
    # Saved UART assignments can override the default log channel before DAP starts.
    target_link_options(${TARGET_NAME} PRIVATE
        "LINKER:--wrap=uapi_uart_init"
        "LINKER:--wrap=uapi_uart_register_rx_callback"
    )
endif()
