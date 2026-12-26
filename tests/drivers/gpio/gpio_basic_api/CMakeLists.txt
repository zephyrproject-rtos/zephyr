# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(gpio_basic_api)

target_sources(app PRIVATE
  src/main.c
  src/test_callback_manage.c
  src/test_callback_trigger.c
  src/test_config_trigger.c
  src/test_gpio_port.c
)

# Simulated platforms connect the pin pair in software; udoo_neo_full muxes
# its pads in code.
target_sources_ifdef(CONFIG_GPIO_EMUL app PRIVATE src/wiring_emul.c)
target_sources_ifdef(CONFIG_SOC_SERIES_BSIM_NRFXX app PRIVATE src/wiring_bsim.c)
target_sources_ifdef(CONFIG_BOARD_UDOO_NEO_FULL_MCIMX6X_M4 app PRIVATE src/wiring_udoo_neo_full.c)
