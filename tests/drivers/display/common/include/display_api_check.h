/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_TESTS_DRIVERS_DISPLAY_COMMON_DISPLAY_API_CHECK_H_
#define ZEPHYR_TESTS_DRIVERS_DISPLAY_COMMON_DISPLAY_API_CHECK_H_

#include <stddef.h>
#include <zephyr/device.h>
#include <zephyr/drivers/display.h>

/*
 * Display API conformance checks, independent of the bus or board.
 *
 * Each check exercises one part of the display API on a ready display device
 * and reports every departure from the API contract it finds: a valid request
 * which fails, an invalid one which succeeds or asserts, or a return code that
 * display.h does not document for the operation. It does not stop at the first
 * one, so that a test can check every display and see all of them at once.
 */

/**
 * Report a finding on @p dev for operation @p op.
 *
 * @return 1, the number of violations reported.
 */
int display_api_check_report(const struct device *dev, const char *op, const char *msg, int rc);

/** Number of bytes needed for a full frame of @p caps, in its current pixel format. */
size_t display_api_check_frame_size(const struct display_capabilities *caps);

/** Write a full frame of @p buf, sized with display_api_check_frame_size(). */
int display_api_check_write_frame(const struct device *dev, void *buf, size_t size);

int display_api_check_capabilities(const struct device *dev);
int display_api_check_write(const struct device *dev);
int display_api_check_read(const struct device *dev);
int display_api_check_clear(const struct device *dev);
int display_api_check_blanking(const struct device *dev);
int display_api_check_brightness_contrast(const struct device *dev);
int display_api_check_pixel_format(const struct device *dev);
int display_api_check_orientation(const struct device *dev);
int display_api_check_event_cb(const struct device *dev);

/** Run all the checks above on @p dev. */
int display_api_check_all(const struct device *dev);

#endif /* ZEPHYR_TESTS_DRIVERS_DISPLAY_COMMON_DISPLAY_API_CHECK_H_ */
