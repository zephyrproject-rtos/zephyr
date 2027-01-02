# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

zephyr_syscall_header(${ZEPHYR_BASE}/include/zephyr/drivers/servo.h)

zephyr_library()

zephyr_library_sources_ifdef(CONFIG_USERSPACE servo_handlers.c)
zephyr_library_sources_ifdef(CONFIG_SERVO_PWM servo_pwm.c)
