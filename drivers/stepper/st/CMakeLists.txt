# SPDX-FileCopyrightText: Copyright (c) 2026 Frédéric Mahiant
# SPDX-License-Identifier: Apache-2.0

zephyr_library_sources_ifdef(CONFIG_STEPPER_ST_L6470 l6470.c)
zephyr_library_sources_ifdef(CONFIG_STEPPER_ST_L6470_STEPPER_CTRL l6470_stepper_ctrl.c)
zephyr_library_sources_ifdef(CONFIG_STEPPER_ST_L6470_STEPPER_DRIVER l6470_stepper_driver.c)
