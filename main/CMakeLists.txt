# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Near-DAP Contributors

set(COMPONENT_NAME "main")
set(dap_dir "${CMAKE_CURRENT_LIST_DIR}/../source/e528h_dap")

set(SOURCES
    "${dap_dir}/e528h_dap.c"
    "${dap_dir}/e528h_dap_bin.c"
    "${dap_dir}/e528h_dap_gpio.c"
    "${dap_dir}/e528h_dap_led.c"
    "${dap_dir}/e528h_dap_sle.c"
    "${dap_dir}/e528h_dap_stream.c"
    "${dap_dir}/e528h_dap_wifi.c"
    "${dap_dir}/cmsis_dap/DAP.c"
    "${dap_dir}/cmsis_dap/SW_DP.c"
)
set(PUBLIC_HEADER "${dap_dir}" "${dap_dir}/cmsis_dap")
set(WHOLE_LINK true)
set(APP_TARGETS "ws63-liteos-app")
set(BUILD_AS_OBJ false)
set(MAIN_COMPONENT true)
build_component()
