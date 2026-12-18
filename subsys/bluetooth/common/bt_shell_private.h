/*
 * Copyright (c) 2024 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef __BT_SHELL_PRIVATE_H
#define __BT_SHELL_PRIVATE_H

#include <zephyr/shell/shell.h>

/*
 * Output from Bluetooth callbacks, which have no shell instance at hand. It goes
 * to all active shell instances through the shell wall print functions, see
 * shell_wall_vfprintf().
 */
#define bt_shell_fprintf       shell_wall_fprintf
#define bt_shell_fprintf_info  shell_wall_fprintf_info
#define bt_shell_fprintf_print shell_wall_fprintf_normal
#define bt_shell_fprintf_warn  shell_wall_fprintf_warn
#define bt_shell_fprintf_error shell_wall_fprintf_error
#define bt_shell_hexdump       shell_wall_hexdump

#define bt_shell_info  shell_wall_info
#define bt_shell_print shell_wall_print
#define bt_shell_warn  shell_wall_warn
#define bt_shell_error shell_wall_error

#endif /* __BT_SHELL_PRIVATE_H */
