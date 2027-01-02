/*
 * Copyright (c) 2026 Advanced Micro Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef SAMPLES_USB_HOST_MSC_MSC_SHELL_H_
#define SAMPLES_USB_HOST_MSC_MSC_SHELL_H_

#include <zephyr/shell/shell.h>

#if IS_ENABLED(CONFIG_SAMPLE_USB_HOST_MSC_FS_SHELL)

int msc_shell_cmd_list(const struct shell *sh, size_t argc, char **argv);
int msc_shell_cmd_info(const struct shell *sh, size_t argc, char **argv);

#endif

#endif /* SAMPLES_USB_HOST_MSC_MSC_SHELL_H_ */
