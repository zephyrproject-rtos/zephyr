/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stddef.h>

#include <zephyr/sd/sd_spec.h>

#include "sdhc_rpi_pico_pio_bus.h"
#include "sdhc_rpi_pico_pio_seq.h"

/* Sends of CMD12 in a stop, and of CMD13 to read a state: the first and at most two more */
#define CMD12_SENDS 3
#define CMD13_SENDS 3

/* Sends of CMD7 in a reselect: once more when the card shows it missed the first */
#define CMD7_SENDS 2

/* Clocks before CMD0: more than a card needs after power-up and more than any response window */
#define RECOVERY_CLOCKS 320U

/* Clocks the card needs after a command without response and at the end of an exchange */
#define END_CLOCKS 8U

static int send(struct sdhc_rpi_pico_pio_seq *seq, uint8_t opcode, uint32_t arg, uint32_t rsp_type,
		uint32_t response[4])
{
	return seq->ops->command(seq->ctx, opcode, arg, rsp_type, response);
}

static uint32_t rca_arg(const struct sdhc_rpi_pico_pio_seq *seq)
{
	return seq->rca << 16;
}

/*
 * Reads the card's state with CMD13, sent again when it gets no valid response. Returns the
 * state, -ETIMEDOUT when no CMD13 got any response, or -EIO when responses came but failed
 * their checks. The card status is stored in status, when given.
 */
static int read_state(struct sdhc_rpi_pico_pio_seq *seq, uint32_t *status)
{
	bool answered = false;
	uint32_t rsp[4];
	int ret;

	for (int i = 0; i < CMD13_SENDS; i++) {
		ret = send(seq, SD_SEND_STATUS, rca_arg(seq), SD_RSP_TYPE_R1, rsp);
		if (ret == 0) {
			if (status != NULL) {
				*status = rsp[0];
			}
			return (int)SD_R1_CURRENT_STATE(rsp[0]);
		}

		if (ret != -ETIMEDOUT) {
			answered = true;
		}
	}

	return answered ? -EIO : -ETIMEDOUT;
}

void sdhc_rpi_pico_pio_seq_init(struct sdhc_rpi_pico_pio_seq *seq,
				const struct sdhc_rpi_pico_pio_bus_ops *ops, void *ctx)
{
	*seq = (struct sdhc_rpi_pico_pio_seq){
		.ops = ops,
		.ctx = ctx,
	};
}

void sdhc_rpi_pico_pio_seq_request_end(struct sdhc_rpi_pico_pio_seq *seq, uint8_t opcode,
				       uint32_t arg, int result, const uint32_t response[4])
{
	bool app_valid = false;
	bool hold = false;

	/* No application command has an index named here: after CMD55 these are plain commands */
	switch (opcode) {
	case SD_GO_IDLE_STATE:
		if (result == 0) {
			seq->rca = 0U;
			seq->selected = false;
			seq->released = false;
		}
		break;
	case SD_SELECT_CARD:
		if (result == 0) {
			/* The host uses the address only while the card is selected */
			seq->rca = arg >> 16;
			seq->selected = seq->rca != 0U;
			seq->released = false;
		}
		break;
	case SD_APP_CMD:
		app_valid = result == 0 && (response[0] & SD_R1_APP_CMD) != 0U;
		hold = app_valid;
		break;
	case SD_ERASE_BLOCK_START:
	case SD_ERASE_BLOCK_END:
		hold = true;
		break;
	default:
		break;
	}

	seq->app_valid = app_valid;
	seq->hold = hold;
}

bool sdhc_rpi_pico_pio_seq_is_app_cmd(const struct sdhc_rpi_pico_pio_seq *seq)
{
	return seq->app_valid;
}

bool sdhc_rpi_pico_pio_seq_release_held(const struct sdhc_rpi_pico_pio_seq *seq)
{
	return seq->hold;
}

bool sdhc_rpi_pico_pio_seq_needs_reselect(const struct sdhc_rpi_pico_pio_seq *seq, uint8_t opcode)
{
	return seq->selected && seq->released && opcode != SD_GO_IDLE_STATE &&
	       opcode != SD_SELECT_CARD;
}

bool sdhc_rpi_pico_pio_seq_retry_allowed(uint8_t opcode, int err)
{
	switch (opcode) {
	case SD_ERASE_BLOCK_START:
	case SD_ERASE_BLOCK_END:
	case SD_ERASE_BLOCK_OPERATION:
		return false;
	default:
		return err == -EIO || err == -ETIMEDOUT;
	}
}

int sdhc_rpi_pico_pio_seq_stop(struct sdhc_rpi_pico_pio_seq *seq, enum sdhc_rpi_pico_pio_stop how,
			       int xfer_err)
{
	const bool done = how != SDHC_RPI_PICO_PIO_STOP_FAILED;
	/* The card may have reported an error that the host did not see, or did not stop */
	bool unsure = false;
	bool status_err = false;
	uint32_t rsp[4];
	uint32_t status = 0U;
	int busy = 0;
	int state;
	int sent;
	int ret;

	for (sent = 0; sent < CMD12_SENDS; sent++) {
		ret = send(seq, SD_STOP_TRANSMISSION, 0U, SD_RSP_TYPE_R1b, rsp);
		if (ret == 0) {
			/* What the card found up to the stop */
			if (done && sdhc_rpi_pico_pio_status_errors(rsp[0], true) != 0U) {
				status_err = true;
			}
			busy = seq->ops->busy_wait(seq->ctx, SDHC_RPI_PICO_PIO_BUSY_TIMEOUT_MS);
			break;
		}

		/* A response that failed its checks: the card cleared the bits it reported */
		if (ret != -ETIMEDOUT) {
			unsure = true;
		}

		state = read_state(seq, &status);

		if (state == SDMMC_R1_SEND_DATA || state == SDMMC_R1_RECIVE_DATA) {
			/* The card missed CMD12; this is its first status after the transfer */
			if (done && sdhc_rpi_pico_pio_status_errors(status, true) != 0U) {
				status_err = true;
			}
			continue;
		}

		if (state == SDMMC_R1_PROGRAM || state == SDMMC_R1_TRANSFER) {
			/*
			 * After a failed single block there was nothing to stop. Otherwise the card
			 * took CMD12 and its response was lost, with any error it reported.
			 */
			busy = seq->ops->busy_wait(seq->ctx, SDHC_RPI_PICO_PIO_BUSY_TIMEOUT_MS);
			unsure = true;
			break;
		}

		/* Any other state, or no answer */
		unsure = true;
		break;
	}

	/* Every CMD12 was missed and the card still sends or receives */
	if (sent == CMD12_SENDS) {
		unsure = true;
	}

	if (!done) {
		return xfer_err;
	}

	if (status_err) {
		return -EBADMSG;
	}

	if (busy < 0) {
		return busy;
	}

	return unsure ? -EIO : 0;
}

int sdhc_rpi_pico_pio_seq_write_status(struct sdhc_rpi_pico_pio_seq *seq, bool open_ended)
{
	uint32_t rsp[4];
	int ret;

	ret = send(seq, SD_SEND_STATUS, rca_arg(seq), SD_RSP_TYPE_R1, rsp);
	if (ret < 0) {
		return ret;
	}

	return (sdhc_rpi_pico_pio_status_errors(rsp[0], open_ended) != 0U) ? -EBADMSG : 0;
}

int sdhc_rpi_pico_pio_seq_recover(struct sdhc_rpi_pico_pio_seq *seq)
{
	uint32_t rsp[4];
	int ret;

	ret = seq->ops->clocks(seq->ctx, RECOVERY_CLOCKS);
	if (ret < 0) {
		return ret;
	}

	/*
	 * The first CMD12 stops a transfer the card was left in; the second covers a lost first.
	 * A card in any other state takes CMD12 as illegal and changes nothing.
	 */
	(void)send(seq, SD_STOP_TRANSMISSION, 0U, SD_RSP_TYPE_R1b, rsp);
	(void)send(seq, SD_STOP_TRANSMISSION, 0U, SD_RSP_TYPE_R1b, rsp);

	/* CMD0 during programming may destroy data */
	return seq->ops->busy_wait(seq->ctx, SDHC_RPI_PICO_PIO_BUSY_TIMEOUT_MS);
}

enum sdhc_rpi_pico_pio_release sdhc_rpi_pico_pio_seq_release(struct sdhc_rpi_pico_pio_seq *seq,
							     uint32_t busy_timeout_ms)
{
	enum sdhc_rpi_pico_pio_release next;
	uint32_t rsp[4];
	int state;
	int ret;

	if (!seq->selected || seq->released || sdhc_rpi_pico_pio_seq_release_held(seq)) {
		return SDHC_RPI_PICO_PIO_RELEASE_NONE;
	}

	/* A deselected card stops showing busy, and a later CMD0 would not wait for it */
	ret = seq->ops->busy_wait(seq->ctx, busy_timeout_ms);
	if (ret == -ETIMEDOUT) {
		return SDHC_RPI_PICO_PIO_RELEASE_AGAIN;
	}

	if (ret < 0) {
		/* A fault of the host, which another try would meet again */
		return SDHC_RPI_PICO_PIO_RELEASE_NONE;
	}

	(void)send(seq, SD_SELECT_CARD, 0U, SD_RSP_TYPE_NONE, rsp);
	(void)seq->ops->clocks(seq->ctx, END_CLOCKS);

	ret = send(seq, SD_SEND_STATUS, rca_arg(seq), SD_RSP_TYPE_R1, rsp);
	state = (ret == 0) ? (int)SD_R1_CURRENT_STATE(rsp[0]) : ret;

	switch (state) {
	case SDMMC_R1_TRANSFER:
	case SDMMC_R1_PROGRAM:
		/* The card missed CMD7 */
		next = SDHC_RPI_PICO_PIO_RELEASE_AGAIN;
		break;
	case SDMMC_R1_SEND_DATA:
	case SDMMC_R1_RECIVE_DATA:
		/* A transfer was left open: stop it; the next run finds the card busy or idle */
		(void)send(seq, SD_STOP_TRANSMISSION, 0U, SD_RSP_TYPE_R1b, rsp);
		next = SDHC_RPI_PICO_PIO_RELEASE_AGAIN;
		break;
	default:
		/* Stand-by, disconnect, anything else or no answer: the reselect finds the state */
		seq->released = true;
		next = SDHC_RPI_PICO_PIO_RELEASE_DONE;
		break;
	}

	(void)seq->ops->clocks(seq->ctx, END_CLOCKS);

	return next;
}

int sdhc_rpi_pico_pio_seq_reselect(struct sdhc_rpi_pico_pio_seq *seq)
{
	bool answered = false;
	uint32_t rsp[4];
	int state;
	int ret;

	if (!seq->selected || !seq->released) {
		return 0;
	}

	for (int sent = 0; sent < CMD7_SENDS; sent++) {
		ret = send(seq, SD_SELECT_CARD, rca_arg(seq), SD_RSP_TYPE_R1b, rsp);
		if (ret == 0) {
			/* A card selected while it still programs shows busy */
			seq->released = false;
			return seq->ops->busy_wait(seq->ctx, SDHC_RPI_PICO_PIO_BUSY_TIMEOUT_MS);
		}

		if (ret != -ETIMEDOUT) {
			answered = true;
		}

		state = read_state(seq, NULL);
		if (state == -ETIMEDOUT) {
			break;
		}

		answered = true;

		switch (state) {
		case SDMMC_R1_TRANSFER:
			/* CMD7 to a selected card is illegal, so this one never left */
			seq->released = false;
			return 0;
		case SDMMC_R1_PROGRAM:
			seq->released = false;
			return seq->ops->busy_wait(seq->ctx, SDHC_RPI_PICO_PIO_BUSY_TIMEOUT_MS);
		case SDMMC_R1_SEND_DATA:
		case SDMMC_R1_RECIVE_DATA:
			/* A transfer was left open, and a card in it takes no CMD7 */
			(void)sdhc_rpi_pico_pio_seq_stop(seq, SDHC_RPI_PICO_PIO_STOP_FAILED, -EIO);
			seq->released = false;
			return 0;
		case SDMMC_R1_STANDBY:
		case SDMMC_R1_DISCONNECT:
			/* The card missed CMD7 */
			continue;
		default:
			return -EIO;
		}
	}

	return answered ? -EIO : -ETIMEDOUT;
}

static int request_tries(uint8_t opcode, unsigned int retries, bool app, int (*try_once)(void *ctx),
			 void *try_ctx)
{
	int ret;

	for (unsigned int i = 0U;; i++) {
		ret = try_once(try_ctx);
		/* Only the command right after CMD55 is an application command */
		if (ret == 0 || app || i >= retries ||
		    !sdhc_rpi_pico_pio_seq_retry_allowed(opcode, ret)) {
			return ret;
		}
	}
}

int sdhc_rpi_pico_pio_seq_request(struct sdhc_rpi_pico_pio_seq *seq, uint8_t opcode, uint32_t arg,
				  unsigned int retries, int (*try_once)(void *ctx), void *try_ctx,
				  const uint32_t response[4])
{
	const bool app = sdhc_rpi_pico_pio_seq_is_app_cmd(seq);
	int ret;

	if (opcode == SD_GO_IDLE_STATE) {
		/* An MCU reset leaves the card powered, in whatever it was doing */
		ret = sdhc_rpi_pico_pio_seq_recover(seq);
		if (ret == -ETIMEDOUT) {
			/* The SD stack would take -ETIMEDOUT from CMD0 for a card without CMD8 */
			ret = -EIO;
		}
	} else if (sdhc_rpi_pico_pio_seq_needs_reselect(seq, opcode)) {
		ret = sdhc_rpi_pico_pio_seq_reselect(seq);
	} else {
		ret = 0;
	}

	if (ret == 0) {
		ret = request_tries(opcode, retries, app, try_once, try_ctx);
	}

	sdhc_rpi_pico_pio_seq_request_end(seq, opcode, arg, ret, response);

	return ret;
}
