/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 RAKwireless Technology Limited
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief SDI-12 helpers shared by the data recorder and the sensor
 *
 * All references to the spec refer to SDI-12 Specification version 1.4,
 * dated 2023-02-20.
 */

#ifndef ZEPHYR_SUBSYS_SDI12_SDI12_INTERNAL_H_
#define ZEPHYR_SUBSYS_SDI12_SDI12_INTERNAL_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/sdi12/sdi12.h>

/** Characters a CRC occupies once encoded (section 4.4.12.2). */
#define SDI12_CRC_LEN 3U

/** Characters the <CR><LF> a response ends with occupies (section 4.4). */
#define SDI12_TERM_LEN 2U

/** Longest command body the basic and CRC command sets use. */
#define SDI12_CMD_MAX 8U

/**
 * @brief Check whether a character is a sensor address
 *
 * Section 4.3. The query address is not one of them.
 *
 * @param addr Character to check
 *
 * @return True when @p addr addresses a sensor.
 */
bool sdi12_addr_valid(char addr);

/**
 * @brief Compute the CRC of a frame body
 *
 * Section 4.4.12.1. The body runs from the address up to but not including the
 * CRC itself.
 *
 * @param body Frame body
 * @param len Length of @p body
 *
 * @return CRC of @p body.
 */
uint16_t sdi12_crc(const uint8_t *body, size_t len);

/**
 * @brief Encode a CRC as the three characters it travels as
 *
 * Section 4.4.12.2.
 *
 * @param crc CRC to encode
 * @param out Destination of the three characters
 */
void sdi12_crc_encode(uint16_t crc, uint8_t *out);

/**
 * @brief Check the CRC a frame carries
 *
 * @param frame Frame body with its CRC, and without the trailing @c \<CR\>\<LF\>
 * @param len Length of @p frame
 *
 * @return True when the CRC matches the rest of @p frame.
 */
bool sdi12_crc_verify(const uint8_t *frame, size_t len);

/**
 * @brief Strip the @c \<CR\>\<LF\> a response ends with
 *
 * @param frame Received frame
 * @param len Length of @p frame
 *
 * @retval n Length of the frame body, one or more
 * @retval -EBADMSG The frame does not end with @c \<CR\>\<LF\>
 */
int sdi12_frame_body_len(const uint8_t *frame, size_t len);

/**
 * @brief Append the CRC and the @c \<CR\>\<LF\> a response ends with
 *
 * The mirror of sdi12_frame_body_len().
 *
 * @param frame Frame body, from the address onwards
 * @param len Length of the body
 * @param size Size of the buffer @p frame is held in
 * @param crc Whether the response carries a CRC
 *
 * @retval n Length of the frame ready to transmit
 * @retval -ENOSPC The terminated frame does not fit in @p size
 */
int sdi12_frame_terminate(uint8_t *frame, size_t len, size_t size, bool crc);

/**
 * @brief Record that the bus fell idle
 *
 * The timing rules of section 7 are expressed relative to the last character
 * either side put on the data line.
 *
 * @param bus SDI-12 bus
 */
void sdi12_bus_mark_activity(struct sdi12_bus *bus);

/**
 * @brief Time the bus has been idle for
 *
 * @param bus SDI-12 bus
 *
 * @return Milliseconds since the last activity recorded on @p bus.
 */
int64_t sdi12_bus_idle_ms(const struct sdi12_bus *bus);

#endif /* ZEPHYR_SUBSYS_SDI12_SDI12_INTERNAL_H_ */
