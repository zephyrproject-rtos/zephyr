/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @ingroup shell_remote
 * @brief APIs for the remote shell client
 */

#ifndef ZEPHYR_INCLUDE_SHELL_SHELL_REMOTE_CLI_H_
#define ZEPHYR_INCLUDE_SHELL_SHELL_REMOTE_CLI_H_

#include <zephyr/sys/cbprintf.h>
#include <zephyr/shell/shell.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Print a formatted string to the remote shell
 *
 * @param[in] sh Pointer to the shell instance.
 * @param[in] color Printed text color.
 * @param[in] package Pointer to the package.
 * @param[in] len Length of the package.
 */
void shell_remote_cli_cbpprintf(const struct shell *sh, enum shell_vt100_color color, void *package,
				size_t len);

/**
 * @brief Process the remote message in the main context when CONFIG_MULTITHREADING is disabled.
 */
void shell_remote_cmd_process(void);

/** @brief Alignment for the cbprintf package for the remote shell CLI. */
#define SHELL_REMOTE_CLI_ALIGN sizeof(long long)

/** @brief Buffer size for the cbprintf package for the remote shell CLI. */
#if !defined(CONFIG_TOOLCHAIN_SUPPORTS_VLA_IN_STATEMENTS) || defined(CONFIG_MISRA_SANE)
#define SHELL_REMOTE_CLI_PKG_BUF_SIZE(plen) CONFIG_SHELL_REMOTE_CLI_CBPRINTF_PACKAGE_BUF_SIZE
#else
#define SHELL_REMOTE_CLI_PKG_BUF_SIZE(plen) (plen)
#define SHELL_REMOTE_CLI_USE_VLA 1
#endif

/** @brief Message printed when the buffer is too small. */
#define SHELL_REMOTE_CLI_PKG_BUF_TOO_SMALL_MSG                                                     \
	"String lost. SHELL_REMOTE_CLI_CBPRINTF_PACKAGE_BUF_SIZE too small.\n"

/**
 * @brief Print a formatted string to the remote shell
 *
 * Macro is using static packaging to build a package. Space is allocated on the stack.

 * @param _sh The shell to print to
 * @param _color The color of the text
 * @param ... The formatted string
 */
#define SHELL_REMOTE_CLI_FPRINTF(_sh, _color, ...)                                                 \
	do {                                                                                       \
		int _plen;                                                                         \
		uint32_t _options =                                                                \
			CBPRINTF_PACKAGE_ADD_RO_STR_POS | CBPRINTF_PACKAGE_ADD_RW_STR_POS;         \
		CBPRINTF_STATIC_PACKAGE(NULL, 0, _plen, SHELL_REMOTE_CLI_ALIGN, _options,          \
					__VA_ARGS__);                                              \
		uint8_t _pkg[SHELL_REMOTE_CLI_PKG_BUF_SIZE(_plen)]                                 \
			__aligned(SHELL_REMOTE_CLI_ALIGN);                                         \
		if (sizeof(_pkg) >= (size_t)_plen) {                                               \
			CBPRINTF_STATIC_PACKAGE(_pkg, _plen, _plen, SHELL_REMOTE_CLI_ALIGN,        \
						_options, __VA_ARGS__);                            \
		} else {                                                                           \
			CBPRINTF_STATIC_PACKAGE(_pkg, sizeof(_pkg), _plen, SHELL_REMOTE_CLI_ALIGN, \
					_options, SHELL_REMOTE_CLI_PKG_BUF_TOO_SMALL_MSG);         \
		}                                                                                  \
		if (_plen < 0) {                                                                   \
			break;                                                                     \
		}                                                                                  \
		shell_remote_cli_cbpprintf(_sh, _color, _pkg, _plen);                              \
	} while (0)

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_SHELL_SHELL_REMOTE_CLI_H_ */
