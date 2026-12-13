/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Request logic of the SD host on PIO that runs over whole commands: the tries of a request, the
 * stop of a transfer, the bus recovery before CMD0, the status read after programming, the
 * release and reselect of an idle card, and what the host keeps between requests. It touches no
 * hardware: the driver supplies three bus operations and the try of a request, and a test can
 * supply a card model instead.
 *
 * Results follow the host's error codes, with one addition: -EBADMSG means that the card
 * reported an error in its card status. The driver returns -EIO for it and does not try the
 * request again; -EIO and -ETIMEDOUT from here may be tried again.
 */

#ifndef ZEPHYR_DRIVERS_SDHC_SDHC_RPI_PICO_PIO_SEQ_H_
#define ZEPHYR_DRIVERS_SDHC_SDHC_RPI_PICO_PIO_SEQ_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Longest busy that the host waits for, in milliseconds. */
#define SDHC_RPI_PICO_PIO_BUSY_TIMEOUT_MS 1000U

/** Bus operations that the sequences run on. */
struct sdhc_rpi_pico_pio_bus_ops {
	/**
	 * @brief Send a command and read its response within the response window.
	 *
	 * Gives no clocks after a command without response and does not wait for busy.
	 *
	 * @param ctx Context given to sdhc_rpi_pico_pio_seq_init().
	 * @param opcode Command index.
	 * @param arg Command argument.
	 * @param rsp_type Native response type (SD_RSP_TYPE_*); SD_RSP_TYPE_NONE sends only.
	 * @param response Output, 4 words as the SD stack expects them; valid when 0 is returned
	 *        for a command with a response.
	 *
	 * @retval 0 Sent, and the response passed its checks.
	 * @retval -ETIMEDOUT No response started within the window.
	 * @retval -EIO The response failed a check.
	 */
	int (*command)(void *ctx, uint8_t opcode, uint32_t arg, uint32_t rsp_type,
		       uint32_t response[4]);

	/**
	 * @brief Give 8 clocks, then clock the card while DAT0 reads low.
	 *
	 * @param ctx Context given to sdhc_rpi_pico_pio_seq_init().
	 * @param timeout_ms Limit of the wait; 0 checks DAT0 once, after the 8 clocks.
	 *
	 * @retval 0 DAT0 reads high.
	 * @retval -ETIMEDOUT DAT0 still reads low at the limit.
	 * @retval -EIO The host failed.
	 */
	int (*busy_wait)(void *ctx, uint32_t timeout_ms);

	/**
	 * @brief Give clocks with CMD and DAT released.
	 *
	 * @param ctx Context given to sdhc_rpi_pico_pio_seq_init().
	 * @param count Number of clocks.
	 *
	 * @retval 0 Given.
	 * @retval <0 The host failed.
	 */
	int (*clocks)(void *ctx, uint32_t count);
};

/** What the host keeps about the card between requests. */
struct sdhc_rpi_pico_pio_seq {
	const struct sdhc_rpi_pico_pio_bus_ops *ops;
	void *ctx;
	/** Relative card address, from the CMD7 that selected the card. */
	uint32_t rca;
	/** The stack has selected the card with CMD7. */
	bool selected;
	/** The host has deselected the card on its own. */
	bool released;
	/** The last request was a CMD55 whose response was valid with APP_CMD set. */
	bool app_valid;
	/** Nothing may deselect the card before the next request has ended. */
	bool hold;
};

/** Transfers that sdhc_rpi_pico_pio_seq_stop() ends. */
enum sdhc_rpi_pico_pio_stop {
	/** A CMD18 whose blocks all arrived. */
	SDHC_RPI_PICO_PIO_STOP_READ,
	/** A CMD25 whose blocks were all accepted. */
	SDHC_RPI_PICO_PIO_STOP_WRITE,
	/** A command with data that failed: any read, CMD24 or CMD25. */
	SDHC_RPI_PICO_PIO_STOP_FAILED,
};

/** What the driver does after sdhc_rpi_pico_pio_seq_release(). */
enum sdhc_rpi_pico_pio_release {
	/**
	 * No command was sent: the card is not selected, already released or held, or the host
	 * failed in the busy check.
	 */
	SDHC_RPI_PICO_PIO_RELEASE_NONE,
	/** The card is released. */
	SDHC_RPI_PICO_PIO_RELEASE_DONE,
	/** The card stays selected: run the release again later. */
	SDHC_RPI_PICO_PIO_RELEASE_AGAIN,
};

/**
 * @brief Set up the sequences, with no card known.
 *
 * @param seq State to set up.
 * @param ops Bus operations.
 * @param ctx Context passed to every operation.
 */
void sdhc_rpi_pico_pio_seq_init(struct sdhc_rpi_pico_pio_seq *seq,
				const struct sdhc_rpi_pico_pio_bus_ops *ops, void *ctx);

/**
 * @brief Run one request of the stack.
 *
 * Recovers the bus before CMD0, and selects a released card again before any other command but
 * CMD7; when that fails, the request ends without a try. Then tries the request, and tries it
 * again while sdhc_rpi_pico_pio_seq_retry_allowed() permits, at most retries times. An
 * application command is tried once: another try would need a CMD55 of its own, which is the
 * stack's to send. Records the outcome as sdhc_rpi_pico_pio_seq_request_end() does.
 *
 * @param seq State.
 * @param opcode Command index of the request.
 * @param arg Argument of the request.
 * @param retries Tries after the first.
 * @param try_once Runs one try of the request on the bus, and fills response.
 * @param try_ctx Context passed to try_once.
 * @param response Response of the request, 4 words; read after the last try.
 *
 * @retval 0 The request succeeded.
 * @retval -EBADMSG The card reported an error in its card status.
 * @retval <0 The error of the recovery, of the reselect, or of the last try. A recovery before
 *         CMD0 that ends with the card still busy gives -EIO, and CMD0 is not sent.
 */
int sdhc_rpi_pico_pio_seq_request(struct sdhc_rpi_pico_pio_seq *seq, uint8_t opcode, uint32_t arg,
				  unsigned int retries, int (*try_once)(void *ctx), void *try_ctx,
				  const uint32_t response[4]);

/**
 * @brief Record the outcome of a request of the stack, after its last try.
 *
 * Keeps the RCA and the selection from CMD7, the state of CMD55 and the hold that follows a valid
 * CMD55, CMD32 or CMD33; CMD0 forgets the card. An application command changes nothing but the
 * CMD55 state and the hold. After CMD55, an index that has no application command, such as CMD0
 * or CMD7, runs as the plain command, and the record follows it.
 *
 * @param seq State.
 * @param opcode Command index of the request.
 * @param arg Argument of the request.
 * @param result Result of the request: 0 or a negative error code.
 * @param response Response of the request, 4 words; read only when result is 0.
 */
void sdhc_rpi_pico_pio_seq_request_end(struct sdhc_rpi_pico_pio_seq *seq, uint8_t opcode,
				       uint32_t arg, int result, const uint32_t response[4]);

/**
 * @brief Tell whether the next request is an application command.
 *
 * Call it before the request starts. An application command is tried once; a request after a
 * CMD55 that failed is a plain command, and is tried again as one.
 *
 * @param seq State.
 *
 * @return true when the last request was a CMD55 whose response was valid with APP_CMD set.
 */
bool sdhc_rpi_pico_pio_seq_is_app_cmd(const struct sdhc_rpi_pico_pio_seq *seq);

/**
 * @brief Tell whether the release must wait for the next request to end.
 *
 * A deselect between CMD55 and its application command would make the latter a plain command,
 * and one inside the erase sequence would reset the sequence.
 *
 * @param seq State.
 *
 * @return true after a valid CMD55, CMD32 or CMD33, until the next request has ended.
 */
bool sdhc_rpi_pico_pio_seq_release_held(const struct sdhc_rpi_pico_pio_seq *seq);

/**
 * @brief Tell whether a request must reselect the card first.
 *
 * @param seq State.
 * @param opcode Command index of the request.
 *
 * @return true when the host released the card and the command is neither CMD0 nor CMD7.
 */
bool sdhc_rpi_pico_pio_seq_needs_reselect(const struct sdhc_rpi_pico_pio_seq *seq, uint8_t opcode);

/**
 * @brief Tell whether a failed request may be tried again.
 *
 * Erase commands are never tried again: a repeated command can reset the erase sequence. Card
 * status errors are the card's answer and are not tried again either.
 *
 * @param opcode Command index of the request.
 * @param err Error of the failed try.
 *
 * @return true for -EIO or -ETIMEDOUT on a command other than CMD32, CMD33 and CMD38.
 */
bool sdhc_rpi_pico_pio_seq_retry_allowed(uint8_t opcode, int err);

/**
 * @brief Stop a transfer with CMD12, find the card's state when CMD12 goes unanswered, and
 * wait for busy.
 *
 * CMD12 is sent up to three times and CMD13 up to three times for each CMD12. After a transfer
 * that succeeded, the first card status after it is checked: CMD12's, or that of a CMD13 that
 * stands in for a lost CMD12, with OUT_OF_RANGE ignored, as a card may set it when the transfer
 * ends at its last block.
 *
 * @param seq State.
 * @param how The transfer to stop.
 * @param xfer_err Error of the failed transfer, for SDHC_RPI_PICO_PIO_STOP_FAILED.
 *
 * @retval 0 Stopped, and the card reported no error.
 * @retval -EBADMSG The card reported an error in its card status.
 * @retval -ETIMEDOUT The card was still busy at the limit.
 * @retval -EIO The card took CMD12 but its response was lost or failed its checks, or the
 *         card could not be stopped or its state not read.
 * @retval xfer_err Always, after a failed transfer.
 */
int sdhc_rpi_pico_pio_seq_stop(struct sdhc_rpi_pico_pio_seq *seq, enum sdhc_rpi_pico_pio_stop how,
			       int xfer_err);

/**
 * @brief Read the card status after a write has finished programming.
 *
 * Sends CMD13 with the RCA once the busy of CMD24's block, or of the stop of CMD25, has ended:
 * an error the card finds while it programs appears only in the next R1.
 *
 * @param seq State.
 * @param open_ended The write was a CMD25, ended by a stop. OUT_OF_RANGE is then ignored, as a
 *        card may set it when the transfer ends at its last block.
 *
 * @retval 0 The card reported no error.
 * @retval -EBADMSG The card reported an error in its card status.
 * @retval -ETIMEDOUT No response; the report is lost, so the write may be tried again.
 * @retval -EIO The response failed a check; as for -ETIMEDOUT.
 */
int sdhc_rpi_pico_pio_seq_write_status(struct sdhc_rpi_pico_pio_seq *seq, bool open_ended);

/**
 * @brief Recover the bus before CMD0.
 *
 * Gives 320 clocks, sends CMD12 twice and ignores the results, then clocks the card while DAT0
 * reads low. It ends a command, a response or a transfer that an MCU reset cut off.
 *
 * @param seq State.
 *
 * @retval 0 The bus is free; send CMD0.
 * @retval -ETIMEDOUT DAT0 still reads low at the busy limit.
 * @retval <0 The clocks operation failed.
 */
int sdhc_rpi_pico_pio_seq_recover(struct sdhc_rpi_pico_pio_seq *seq);

/**
 * @brief Deselect an idle card, so that it waits in its stand-by state.
 *
 * Acts only on a card that is selected, not released and not held. Checks busy first and leaves
 * a busy card selected; when the host fails in the check, nothing is sent and the card stays
 * selected. Then sends CMD7 with RCA 0 and reads the state with one CMD13. A card in transfer
 * or programming state missed CMD7; one in sending-data or receiving-data state gets CMD12
 * without a busy wait. Ends with 8 clocks.
 *
 * @param seq State.
 * @param busy_timeout_ms Limit of the busy wait; 0 checks busy once.
 *
 * @return What the driver does next.
 */
enum sdhc_rpi_pico_pio_release sdhc_rpi_pico_pio_seq_release(struct sdhc_rpi_pico_pio_seq *seq,
							     uint32_t busy_timeout_ms);

/**
 * @brief Select a released card again before a request.
 *
 * Sends CMD7 with the RCA and waits for busy. When CMD7 gets no valid response, CMD13 reads the
 * state: a card in transfer or programming state is selected; one in stand-by or disconnect
 * state gets CMD7 once more; an open transfer is stopped.
 *
 * @param seq State.
 *
 * @retval 0 The card is selected, or was not released.
 * @retval -ETIMEDOUT Neither CMD7 nor CMD13 got an answer, as with a removed card; or the
 *         selected card was still busy at the limit.
 * @retval -EIO Any other outcome. The card stays released, and the next request tries again.
 */
int sdhc_rpi_pico_pio_seq_reselect(struct sdhc_rpi_pico_pio_seq *seq);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_DRIVERS_SDHC_SDHC_RPI_PICO_PIO_SEQ_H_ */
