# SPDX-FileCopyrightText: 2026 NXP
# SPDX-License-Identifier: Apache-2.0

zephyr_syscall_header(${ZEPHYR_BASE}/include/zephyr/drivers/mux.h)

zephyr_library()

zephyr_library_sources_ifdef(CONFIG_USERSPACE         mux_handlers.c)

# zephyr-keep-sorted-start
zephyr_library_sources_ifdef(CONFIG_MUX_ADI_ADGM3121  mux_adi_adgm3121.c)
zephyr_library_sources_ifdef(CONFIG_MUX_GPIO          mux_gpio.c)
zephyr_library_sources_ifdef(CONFIG_MUX_NXP_INPUTMUX  mux_nxp_inputmux.c)
zephyr_library_sources_ifdef(CONFIG_MUX_NXP_TRGMUX    mux_nxp_trgmux.c)
zephyr_library_sources_ifdef(CONFIG_MUX_NXP_XBAR      mux_nxp_xbar.c)
zephyr_library_sources_ifdef(CONFIG_MUX_TI_AM13E2_XBAR_IN  mux_ti_am13e2_xbar_in.c)
# zephyr-keep-sorted-stop

# Output and PWM XBAR share one GSEL engine (mux_ti_am13e2_xbar_out.c).
if(CONFIG_MUX_TI_AM13E2_XBAR_OUT OR CONFIG_MUX_TI_AM13E2_XBAR_PWM)
  zephyr_library_sources(mux_ti_am13e2_xbar_out.c)
endif()
