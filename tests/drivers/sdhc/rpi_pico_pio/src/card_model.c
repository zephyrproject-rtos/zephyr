/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/sd/sd_spec.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "card_model.h"

/* A command is 48 clocks long */
#define CMD_CLOCKS 48U

/* The response window the host gives a 48-bit response: start, response, idle */
#define WINDOW_CLOCKS (128U + 48U + 32U)

/* Clocks the card needs after a command without response */
#define GAP_CLOCKS 8U

/* Position of the current state in the card status */
#define STATE_SHIFT 9U

/* The clock runs: programming goes on, and ends in transfer state, or stand-by when deselected */
static void advance(struct card_model *m, uint32_t clocks)
{
	m->since_gap += clocks;

	if (m->state != CARD_PRG && m->state != CARD_DIS) {
		return;
	}

	if (clocks < m->busy_left) {
		m->busy_left -= clocks;
		return;
	}

	m->busy_left = 0U;
	m->state = (m->state == CARD_PRG) ? CARD_TRAN : CARD_STBY;
	m->pending |= m->prog_err;
	m->prog_err = 0U;
}

static void start_programming(struct card_model *m)
{
	m->state = CARD_PRG;
	m->busy_left = m->prog_clocks;
}

static void log_op(struct card_model *m, enum card_op_kind kind, uint8_t opcode, uint32_t value)
{
	zassert_true(m->ops_len < ARRAY_SIZE(m->ops), "operation log full");

	m->ops[m->ops_len++] = (struct card_op){
		.kind = kind,
		.opcode = opcode,
		.value = value,
	};
}

static enum card_fault take_fault(struct card_model *m, uint8_t opcode)
{
	for (size_t i = 0; i < m->plan_len; i++) {
		enum card_fault fault = m->plan[i].fault;

		if (m->plan[i].opcode != opcode) {
			continue;
		}

		memmove(&m->plan[i], &m->plan[i + 1], (m->plan_len - i - 1) * sizeof(m->plan[0]));
		m->plan_len--;

		return fault;
	}

	return CARD_FAULT_NONE;
}

/* The card takes a command: returns true when it sends a response, with its card status. */
static bool take(struct card_model *m, uint8_t opcode, uint32_t arg, uint32_t *status)
{
	enum card_state before = m->state;
	bool mine = (arg >> 16) == CARD_MODEL_RCA;
	/* CMD55 makes only the next command an application command; CMD55 stays CMD55 */
	bool app = m->app && opcode != SD_APP_CMD;
	bool legal = false;
	bool responds = true;

	m->app = false;

	if (app) {
		/* The one application command the model knows: ACMD6, in transfer state */
		legal = opcode == SD_APP_SET_BUS_WIDTH && before == CARD_TRAN;
	} else {
		switch (opcode) {
		case SD_GO_IDLE_STATE:
			m->state = CARD_IDLE;
			m->pending = 0U;
			m->illegal = false;
			m->busy_left = 0U;
			legal = true;
			responds = false;
			break;
		case SD_SELECT_CARD:
			if (mine) {
				if (before == CARD_STBY) {
					m->state = CARD_TRAN;
					legal = true;
				} else if (before == CARD_DIS) {
					m->state = CARD_PRG;
					legal = true;
				}
				break;
			}

			/* Another address: this card lets go of the bus, and nobody answers */
			responds = false;
			if (before == CARD_TRAN || before == CARD_DATA) {
				m->state = CARD_STBY;
				legal = true;
			} else if (before == CARD_PRG) {
				m->state = CARD_DIS;
				legal = true;
			} else if (before == CARD_STBY || before == CARD_DIS) {
				legal = true;
			}
			break;
		case SD_STOP_TRANSMISSION:
			if (before == CARD_DATA) {
				m->state = CARD_TRAN;
				legal = true;
			} else if (before == CARD_RCV) {
				start_programming(m);
				legal = true;
			}
			break;
		case SD_SEND_STATUS:
			legal = mine && before >= CARD_STBY;
			break;
		case SD_READ_SINGLE_BLOCK:
		case SD_READ_MULTIPLE_BLOCK:
		case SD_WRITE_SINGLE_BLOCK:
		case SD_WRITE_MULTIPLE_BLOCK:
			if (before == CARD_TRAN) {
				m->state = (opcode < SD_WRITE_SINGLE_BLOCK) ? CARD_DATA : CARD_RCV;
				m->multi = opcode == SD_READ_MULTIPLE_BLOCK ||
					   opcode == SD_WRITE_MULTIPLE_BLOCK;
				legal = true;
			}
			break;
		case SD_APP_CMD:
			legal = (before == CARD_IDLE) ? (arg >> 16) == 0U
						      : (mine && before >= CARD_STBY);
			m->app = legal;
			break;
		default:
			break;
		}
	}

	zassert_true(m->seen_len < ARRAY_SIZE(m->seen), "command log full");
	m->seen[m->seen_len++] = (struct card_seen){
		.opcode = opcode,
		.arg = arg,
		.app = app,
		.legal = legal,
	};

	if (!legal) {
		/* No response and no change; the next response reports it */
		m->illegal = true;
		return false;
	}

	if (!responds) {
		return false;
	}

	/* The status reports the state in which the command arrived */
	*status = m->pending | (m->illegal ? SD_R1_ILLEGAL_CMD : 0U) |
		  ((uint32_t)before << STATE_SHIFT) | ((app || m->app) ? SD_R1_APP_CMD : 0U);

	/* Reading the report clears it */
	m->pending = 0U;
	m->illegal = false;

	return true;
}

static int model_command(void *ctx, uint8_t opcode, uint32_t arg, uint32_t rsp_type,
			 uint32_t response[4])
{
	struct card_model *m = ctx;
	enum card_fault fault = take_fault(m, opcode);
	uint32_t status = 0U;
	bool responds = false;

	log_op(m, CARD_OP_CMD, opcode, arg);

	zassert_true(!m->gap_due || m->since_gap >= GAP_CLOCKS,
		     "CMD%u sent %u clocks after a command without response", opcode, m->since_gap);
	m->gap_due = false;

	advance(m, CMD_CLOCKS);

	if (m->present && fault != CARD_LOSE_CMD) {
		responds = take(m, opcode, arg, &status);
	}

	if (rsp_type == SD_RSP_TYPE_NONE) {
		zassert_false(responds, "CMD%u: the host gives no window to the card's response",
			      opcode);
		m->gap_due = true;
		m->since_gap = 0U;
		return 0;
	}

	advance(m, WINDOW_CLOCKS);

	if (!responds || fault == CARD_LOSE_RSP) {
		return -ETIMEDOUT;
	}

	if (fault == CARD_BAD_RSP) {
		return -EIO;
	}

	response[0] = status;
	response[1] = 0U;
	response[2] = 0U;
	response[3] = 0U;

	return 0;
}

static int model_busy_wait(void *ctx, uint32_t timeout_ms)
{
	struct card_model *m = ctx;
	uint32_t limit = timeout_ms * CARD_MODEL_CLOCKS_PER_MS;

	log_op(m, CARD_OP_BUSY, 0U, timeout_ms);

	if (m->busy_fault) {
		m->busy_fault = false;
		return -EIO;
	}

	advance(m, GAP_CLOCKS);

	/* Only a selected card holds DAT0 low while it programs; the pull-up holds it high */
	if (!m->present || m->state != CARD_PRG) {
		return 0;
	}

	if (m->busy_left > limit) {
		advance(m, limit);
		return -ETIMEDOUT;
	}

	advance(m, m->busy_left);

	return 0;
}

static int model_clocks(void *ctx, uint32_t count)
{
	struct card_model *m = ctx;

	log_op(m, CARD_OP_CLOCKS, 0U, count);
	advance(m, count);

	return 0;
}

const struct sdhc_rpi_pico_pio_bus_ops card_model_ops = {
	.command = model_command,
	.busy_wait = model_busy_wait,
	.clocks = model_clocks,
};

void card_model_reset(struct card_model *m, enum card_state state, uint32_t prog_clocks)
{
	/* The logs make the model too large for a temporary on the test's stack */
	memset(m, 0, sizeof(*m));
	m->state = state;
	m->present = true;
	m->multi = true;
	m->prog_clocks = prog_clocks;

	if (state == CARD_PRG || state == CARD_DIS) {
		m->busy_left = prog_clocks;
	}
}

void card_model_fault(struct card_model *m, uint8_t opcode, enum card_fault fault,
		      unsigned int times)
{
	for (unsigned int i = 0U; i < times; i++) {
		zassert_true(m->plan_len < ARRAY_SIZE(m->plan), "fault plan full");
		m->plan[m->plan_len++] = (struct card_planned_fault){
			.opcode = opcode,
			.fault = fault,
		};
	}
}

void card_model_block(struct card_model *m)
{
	/* With several blocks the card stays in its state between them */
	if (m->multi) {
		return;
	}

	if (m->state == CARD_DATA) {
		m->state = CARD_TRAN;
	} else if (m->state == CARD_RCV) {
		start_programming(m);
	}
}

unsigned int card_model_sent(const struct card_model *m, uint8_t opcode)
{
	unsigned int n = 0U;

	for (size_t i = 0; i < m->ops_len; i++) {
		if (m->ops[i].kind == CARD_OP_CMD && m->ops[i].opcode == opcode) {
			n++;
		}
	}

	return n;
}
