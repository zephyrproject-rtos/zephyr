/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Header file for the file system log backend.
 * @ingroup log_backend_fs
 */

#ifndef ZEPHYR_INCLUDE_LOGGING_LOG_BACKEND_FS_H_
#define ZEPHYR_INCLUDE_LOGGING_LOG_BACKEND_FS_H_

#include <stddef.h>
#include <stdint.h>

#include <zephyr/logging/log_output.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup log_backend_fs File system log backend
 * @ingroup log_backend
 * @since 4.6
 * @version 0.1.0
 *
 * @brief Logging backend that stores messages in files on a file system.
 *
 * @{
 */

/**
 * @brief Formatter for the header written at the start of a new log file.
 *
 * The callback fills @p buf with the header bytes written before the first log
 * message of a newly created file. It is called with the file open and must not
 * write to @p output. Return 0 to write no header.
 *
 * @param output Pointer to the log output instance.
 * @param buf Buffer to fill with header bytes. It is only valid for the
 *            duration of the call.
 * @param size Size of @p buf, in bytes.
 *
 * @return Number of bytes written to @p buf, from 0 to @p size.
 */
typedef size_t (*log_backend_fs_header_t)(const struct log_output *output, uint8_t *buf,
					  size_t size);

/**
 * @brief Set the formatter for the header of new log files.
 *
 * The header is written only when the backend creates a log file. Files opened
 * for appending are not modified. Pass @c NULL to disable file headers.
 *
 * @param header Header formatter, or @c NULL to disable file headers.
 */
void log_backend_fs_header_set(log_backend_fs_header_t header);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_LOGGING_LOG_BACKEND_FS_H_ */
