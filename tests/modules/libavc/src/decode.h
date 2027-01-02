/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef LIBAVC_TEST_DECODE_H_
#define LIBAVC_TEST_DECODE_H_

#include <stddef.h>
#include <stdint.h>

/* Called for every picture the decoder outputs, in display order */
typedef void (*dec_picture_cb)(uint32_t ts, const uint8_t *y, uint32_t y_stride, const uint8_t *uv,
			       uint32_t uv_stride, uint32_t width, uint32_t height);

/* Returns the number of bytes the decoder allocated */
size_t dec_create(uint32_t width, uint32_t height);
/* Returns the number of bytes the decoder allocated so far */
size_t dec_allocated(void);
/* Parses the SPS and PPS */
void dec_header(const uint8_t *data, size_t len);
/* Decodes one access unit; returns the number of pictures output */
int dec_frame(const uint8_t *data, size_t len, uint32_t ts, dec_picture_cb cb);
/* Outputs the pictures the decoder still holds; returns how many */
int dec_flush(dec_picture_cb cb);
void dec_destroy(void);

#endif /* LIBAVC_TEST_DECODE_H_ */
