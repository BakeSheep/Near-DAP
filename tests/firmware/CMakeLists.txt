# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

cmake_minimum_required(VERSION 3.16)
project(near_dap_firmware_tests C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(NEAR_DAP_ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

set(NEAR_DAP_FW_DIR "${CMAKE_CURRENT_LIST_DIR}/../../source/e528h_dap")
set(NEAR_DAP_FAKES_DIR "${CMAKE_CURRENT_LIST_DIR}/fakes")

add_library(near_dap_fw_fakes STATIC
    "${NEAR_DAP_FAKES_DIR}/fake_clock.c"
    "${NEAR_DAP_FAKES_DIR}/fake_osal.c"
)

target_include_directories(near_dap_fw_fakes PUBLIC
    "${NEAR_DAP_FAKES_DIR}"
    "${NEAR_DAP_FW_DIR}"
    "${NEAR_DAP_FW_DIR}/cmsis_dap"
)

target_compile_definitions(near_dap_fw_fakes PUBLIC
    NEAR_DAP_HOST_TEST=1
)

function(near_dap_apply_flags target_name)
    if(MSVC)
        target_compile_options(${target_name} PRIVATE /W4 /WX)
    else()
        target_compile_options(${target_name} PRIVATE
            -Wall
            -Wextra
            -Werror
            -Wshadow
            -Wstrict-prototypes
            -Wmissing-prototypes
        )
        if(NEAR_DAP_ENABLE_SANITIZERS)
            target_compile_options(${target_name} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
            target_link_options(${target_name} PRIVATE -fsanitize=address,undefined)
        endif()
    endif()
endfunction()

near_dap_apply_flags(near_dap_fw_fakes)

function(near_dap_add_fw_test test_name)
    add_executable(${test_name} ${ARGN})
    target_link_libraries(${test_name} PRIVATE near_dap_fw_fakes)
    near_dap_apply_flags(${test_name})
    add_test(NAME ${test_name} COMMAND ${test_name})
endfunction()

enable_testing()

near_dap_add_fw_test(test_session_identity
    "${CMAKE_CURRENT_LIST_DIR}/test_session_identity.c"
)

near_dap_add_fw_test(test_dap_validate
    "${CMAKE_CURRENT_LIST_DIR}/test_dap_validate.c"
    "${NEAR_DAP_FW_DIR}/protocol/dap_validate.c"
    "${NEAR_DAP_FW_DIR}/cmsis_dap/DAP.c"
)
# Third-party Arm CMSIS-DAP source does not target strict prototype warnings on host.
if(NOT MSVC)
    set_source_files_properties("${NEAR_DAP_FW_DIR}/cmsis_dap/DAP.c" PROPERTIES
        COMPILE_OPTIONS "-Wno-missing-prototypes;-Wno-shadow;-Wno-unused-parameter"
    )
endif()

near_dap_add_fw_test(test_link_policy
    "${CMAKE_CURRENT_LIST_DIR}/test_link_policy.c"
    "${NEAR_DAP_FW_DIR}/transport/link_policy.c"
)

near_dap_add_fw_test(test_uart_lifetime
    "${CMAKE_CURRENT_LIST_DIR}/test_uart_lifetime.c"
    "${NEAR_DAP_FW_DIR}/transport/uart0_state.c"
)

near_dap_add_fw_test(test_identify
    "${CMAKE_CURRENT_LIST_DIR}/test_identify.c"
    "${NEAR_DAP_FW_DIR}/board/resources.c"
    "${NEAR_DAP_FW_DIR}/services/identify.c"
)

near_dap_add_fw_test(test_led_state
    "${CMAKE_CURRENT_LIST_DIR}/test_led_state.c"
    "${NEAR_DAP_FW_DIR}/services/led_state.c"
)

near_dap_add_fw_test(test_uart_rx
    "${CMAKE_CURRENT_LIST_DIR}/test_uart_rx.c"
    "${NEAR_DAP_FW_DIR}/transport/uart0_state.c"
    "${NEAR_DAP_FW_DIR}/protocol/bin_frame.c"
)

near_dap_add_fw_test(test_uart_tx
    "${CMAKE_CURRENT_LIST_DIR}/test_uart_tx.c"
    "${NEAR_DAP_FW_DIR}/transport/uart0_state.c"
)

near_dap_add_fw_test(test_bin_frame
    "${CMAKE_CURRENT_LIST_DIR}/test_bin_frame.c"
    "${NEAR_DAP_FW_DIR}/protocol/bin_frame.c"
    "${NEAR_DAP_FW_DIR}/transport/uart0_state.c"
)

near_dap_add_fw_test(test_rf_lab
    "${CMAKE_CURRENT_LIST_DIR}/test_rf_lab.c"
    "${NEAR_DAP_FW_DIR}/services/rf_lab.c"
    "${NEAR_DAP_FW_DIR}/protocol/bin_frame.c"
)
target_compile_definitions(test_rf_lab PRIVATE E528H_RF_LAB=1)

near_dap_add_fw_test(test_arbiter
    "${CMAKE_CURRENT_LIST_DIR}/test_arbiter.c"
    "${NEAR_DAP_FW_DIR}/core/arbiter.c"
)

near_dap_add_fw_test(test_stream_stop
    "${CMAKE_CURRENT_LIST_DIR}/test_stream_stop.c"
    "${NEAR_DAP_FW_DIR}/stream/tx.c"
    "${NEAR_DAP_FW_DIR}/cmsis_dap/DAP.c"
)

near_dap_add_fw_test(test_stream_queue
    "${CMAKE_CURRENT_LIST_DIR}/test_stream_queue.c"
    "${NEAR_DAP_FW_DIR}/stream/tx.c"
    "${NEAR_DAP_FW_DIR}/stream/read_plan.c"
)

near_dap_add_fw_test(test_sle_state
    "${CMAKE_CURRENT_LIST_DIR}/test_sle_state.c"
    "${NEAR_DAP_FW_DIR}/transport/sle_state.c"
)

near_dap_add_fw_test(test_wifi_session
    "${CMAKE_CURRENT_LIST_DIR}/test_wifi_session.c"
    "${NEAR_DAP_FW_DIR}/transport/wifi_session.c"
)

near_dap_add_fw_test(test_status_payload
    "${CMAKE_CURRENT_LIST_DIR}/test_status_payload.c"
    "${NEAR_DAP_FW_DIR}/protocol/status_payload.c"
)

near_dap_add_fw_test(test_boot_button
    "${CMAKE_CURRENT_LIST_DIR}/test_boot_button.c"
    "${NEAR_DAP_FW_DIR}/services/boot_button.c"
)

near_dap_add_fw_test(test_wifi_mdns
    "${CMAKE_CURRENT_LIST_DIR}/test_wifi_mdns.c"
    "${NEAR_DAP_FW_DIR}/transport/wifi_mdns.c"
)

near_dap_add_fw_test(test_service_resources
    "${CMAKE_CURRENT_LIST_DIR}/test_service_resources.c"
    "${NEAR_DAP_FAKES_DIR}/serial_service.c"
    "${NEAR_DAP_FW_DIR}/board/resources.c"
    "${NEAR_DAP_FW_DIR}/core/arbiter.c"
    "${NEAR_DAP_FW_DIR}/stream/tx.c"
)
target_include_directories(test_service_resources PRIVATE "${CMAKE_CURRENT_LIST_DIR}")
target_compile_definitions(test_service_resources PRIVATE E528H_ENABLE_TEST_SERVICES=1)

near_dap_add_fw_test(test_uart_bridge
    "${CMAKE_CURRENT_LIST_DIR}/test_uart_bridge.c"
    "${NEAR_DAP_FW_DIR}/transport/uart_bridge_state.c"
)
