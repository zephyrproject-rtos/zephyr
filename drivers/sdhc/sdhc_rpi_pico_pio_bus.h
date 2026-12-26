/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Bus formats of the SD host on PIO: the command stream, the response checks, the data
 * streams with their CRCs and the CRC status token, as the state machines move them. Nothing
 * here touches the hardware, so the formats can be tested on any target.
 *
 * Streams are written and read most significant nibble first. A command carries one bit per
 * nibble; a data stream carries one bus clock per nibble, DAT3 to DAT0 in bits 3 to 0, or
 * DAT0 alone in bit 0 with one data line.
 */

#ifndef ZEPHYR_DRIVERS_SDHC_SDHC_RPI_PICO_PIO_BUS_H_
#define ZEPHYR_DRIVERS_SDHC_SDHC_RPI_PICO_PIO_BUS_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Words of a command stream: 48 bits, one per nibble. */
#define SDHC_RPI_PICO_PIO_CMD_WORDS 6

/** Receiver words of a 48-bit response. */
#define SDHC_RPI_PICO_PIO_RSP_WORDS_SHORT 2

/** Receiver words of a 136-bit response. */
#define SDHC_RPI_PICO_PIO_RSP_WORDS_LONG 5

/** Largest data block, in bytes. */
#define SDHC_RPI_PICO_PIO_BLOCK_MAX 512

/** Largest data stream, in bytes: the largest block written on one line. */
#define SDHC_RPI_PICO_PIO_STREAM_MAX (4 * SDHC_RPI_PICO_PIO_BLOCK_MAX + 11)

/**
 * @brief Compute the CRC7 of commands and responses.
 *
 * @param buf Bytes, each sent most significant bit first.
 * @param len Number of bytes.
 *
 * @return The CRC7, in bits 6 to 0.
 */
uint8_t sdhc_rpi_pico_pio_crc7(const uint8_t *buf, size_t len);

/**
 * @brief Build the command stream of a command.
 *
 * The 48 bits (start, transmission, index, argument, CRC7, end) are sent first bit first. Each
 * bit fills its nibble; only the nibble's bit 0 reaches CMD.
 *
 * @param opcode Command index, 0 to 63.
 * @param arg Command argument.
 * @param words Output, SDHC_RPI_PICO_PIO_CMD_WORDS words for the TX FIFO.
 */
void sdhc_rpi_pico_pio_cmd_stream(uint8_t opcode, uint32_t arg,
				  uint32_t words[SDHC_RPI_PICO_PIO_CMD_WORDS]);

/**
 * @brief Give the number of receiver words of a response type.
 *
 * @param rsp_type Response type; only the native type in bits 3 to 0 counts.
 *
 * @retval 0 The type has no response.
 * @retval SDHC_RPI_PICO_PIO_RSP_WORDS_SHORT R1, R1b, R3, R6 or R7.
 * @retval SDHC_RPI_PICO_PIO_RSP_WORDS_LONG R2.
 * @retval -ENOTSUP Any other type.
 */
int sdhc_rpi_pico_pio_rsp_words(uint32_t rsp_type);

/**
 * @brief Check a response and decode it for the SD stack.
 *
 * The receiver words hold the bits that follow the start bit, then idle bits, most significant
 * bit first. A 48-bit response gives its bits 39 to 8 in response[0] and clears the other
 * words. An R2 gives register bits 127 to 0 in response[3] to response[0], with the CRC7 and
 * the end bit in bits 7 to 0 of response[0].
 *
 * @param opcode Index of the command the response answers.
 * @param rsp_type Response type; only the native type in bits 3 to 0 counts.
 * @param words Receiver words, as many as sdhc_rpi_pico_pio_rsp_words() gives.
 * @param response Output, 4 words; written only when the response passes its checks.
 *
 * @retval 0 Decoded, or the type has no response (response cleared).
 * @retval -EIO A check failed: the transmission bit, the end bit, the index or the CRC7, or the
 *         reserved bits of an R2. An R3 has no index or CRC to check.
 * @retval -ENOTSUP The response type is not supported.
 */
int sdhc_rpi_pico_pio_rsp_decode(uint8_t opcode, uint32_t rsp_type, const uint32_t *words,
				 uint32_t response[4]);

/**
 * @brief Compute the CRC16 of each data line for a block.
 *
 * @param width Data lines: 1 or 4.
 * @param data Block, in bus order.
 * @param size Block size in bytes, 1 to SDHC_RPI_PICO_PIO_BLOCK_MAX.
 * @param crc Output, 4 entries: crc[k] for DATk; only crc[0] with one line.
 *
 * @retval 0 Done.
 * @retval -EINVAL Width other than 1 or 4, or size 0.
 * @retval -ENOTSUP Size above SDHC_RPI_PICO_PIO_BLOCK_MAX.
 */
int sdhc_rpi_pico_pio_crc16(uint8_t width, const uint8_t *data, size_t size, uint16_t crc[4]);

/**
 * @brief Build the stream of a written block.
 *
 * The stream holds three idle clocks, the start bit, the data, the CRC16 of each line and the
 * end bit. Its last nibble is padding: the X count leaves it out, so the host drives nothing
 * after the end bit.
 *
 * @param width Data lines: 1 or 4.
 * @param data Block, in bus order.
 * @param size Block size in bytes, 1 to SDHC_RPI_PICO_PIO_BLOCK_MAX.
 * @param stream Output, size + 11 bytes with four lines, 4 * size + 11 with one.
 * @param len Output, bytes of the stream.
 * @param x Output, X count for the transmit loop: the nibbles to send, minus one.
 *
 * @retval 0 Built.
 * @retval -EINVAL Width other than 1 or 4, or size 0.
 * @retval -ENOTSUP Size above SDHC_RPI_PICO_PIO_BLOCK_MAX.
 */
int sdhc_rpi_pico_pio_write_stream(uint8_t width, const uint8_t *data, size_t size, uint8_t *stream,
				   size_t *len, uint32_t *x);

/**
 * @brief Give the length and the X count of the stream of a read block.
 *
 * The stream holds the data and the CRC16 clocks that follow the start bit; the end bit is not
 * sampled.
 *
 * @param width Data lines: 1 or 4.
 * @param size Block size in bytes, 1 to SDHC_RPI_PICO_PIO_BLOCK_MAX.
 * @param len Output, bytes of the stream: size + 8 with four lines, 4 * size + 8 with one.
 * @param x Output, X count for the receive loop: the nibbles to sample, minus one.
 *
 * @retval 0 Done.
 * @retval -EINVAL Width other than 1 or 4, or size 0.
 * @retval -ENOTSUP Size above SDHC_RPI_PICO_PIO_BLOCK_MAX.
 */
int sdhc_rpi_pico_pio_read_stream(uint8_t width, size_t size, size_t *len, uint32_t *x);

/**
 * @brief Extract the data of a read block and check the CRC16 of each line.
 *
 * With one line only bit 0 of each nibble counts.
 *
 * @param width Data lines: 1 or 4.
 * @param stream Stream, as long as sdhc_rpi_pico_pio_read_stream() gives.
 * @param size Block size in bytes, 1 to SDHC_RPI_PICO_PIO_BLOCK_MAX.
 * @param data Output, size bytes; it must not overlap the stream. Its content is undefined
 *        when the result is not 0.
 *
 * @retval 0 Data extracted, every CRC matches.
 * @retval -EIO A line's CRC does not match.
 * @retval -EINVAL Width other than 1 or 4, or size 0.
 * @retval -ENOTSUP Size above SDHC_RPI_PICO_PIO_BLOCK_MAX.
 */
int sdhc_rpi_pico_pio_read_data(uint8_t width, const uint8_t *stream, size_t size, uint8_t *data);

/**
 * @brief Decode the CRC status token that follows a written block.
 *
 * The token's three status bits and end bit are sampled after its start bit, one nibble each,
 * with DAT0 in bit 0. The end bit is not checked.
 *
 * @param first First byte read from the FIFO: the first two status bits.
 * @param second Second byte read from the FIFO: the last status bit and the end bit.
 *
 * @retval 0 The card accepted the block (status 010).
 * @retval -EIO Any other status.
 */
int sdhc_rpi_pico_pio_crc_token(uint8_t first, uint8_t second);

/**
 * @brief Give the error bits of a card status that this host checks.
 *
 * ILLEGAL_COMMAND and COM_CRC_ERROR are left out: they report the previous command.
 *
 * @param status Card status from an R1 or R1b.
 * @param ignore_out_of_range Leave OUT_OF_RANGE out too, as after the stop of an open-ended
 *        transfer: a card may set it when the transfer ends at its last block.
 *
 * @return The error bits found; 0 when there are none.
 */
uint32_t sdhc_rpi_pico_pio_status_errors(uint32_t status, bool ignore_out_of_range);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_DRIVERS_SDHC_SDHC_RPI_PICO_PIO_BUS_H_ */
