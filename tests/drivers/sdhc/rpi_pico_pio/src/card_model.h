/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * A card on the native SD bus, as the three bus operations of the sequences see it. The card
 * moves between its states as the SD protocol says for the commands the sequences use, and the
 * test can lose a command or a response on the way, or make a busy wait fail in the host.
 */

#ifndef CARD_MODEL_H_
#define CARD_MODEL_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "sdhc_rpi_pico_pio_seq.h"

/* The card's relative address */
#define CARD_MODEL_RCA 0x1234U

/* The model's clock rate, which turns busy limits into clocks */
#define CARD_MODEL_CLOCKS_PER_MS 1000U

#define CARD_MODEL_LOG_MAX  64
#define CARD_MODEL_PLAN_MAX 8

/* Card states, numbered as the card status reports them */
enum card_state {
	CARD_IDLE = 0,
	CARD_READY = 1,
	CARD_IDENT = 2,
	CARD_STBY = 3,
	CARD_TRAN = 4,
	CARD_DATA = 5,
	CARD_RCV = 6,
	CARD_PRG = 7,
	CARD_DIS = 8,
	CARD_STATES,
};

enum card_fault {
	CARD_FAULT_NONE,
	/* The card never sees the command */
	CARD_LOSE_CMD,
	/* The card acts on the command, and its response never reaches the host */
	CARD_LOSE_RSP,
	/* The card acts on the command, and its response fails the host's checks */
	CARD_BAD_RSP,
};

enum card_op_kind {
	CARD_OP_CMD,
	CARD_OP_CLOCKS,
	CARD_OP_BUSY,
};

/* A bus operation of the host */
struct card_op {
	enum card_op_kind kind;
	/* Command index, for a command */
	uint8_t opcode;
	/* The argument of a command, the count of clocks, or the limit of a busy wait in ms */
	uint32_t value;
};

/* A command that reached the card */
struct card_seen {
	uint8_t opcode;
	uint32_t arg;
	/* Taken as an application command */
	bool app;
	/* Legal in the state the card was in */
	bool legal;
};

struct card_planned_fault {
	uint8_t opcode;
	enum card_fault fault;
};

struct card_model {
	enum card_state state;
	/* The card is in the socket */
	bool present;
	/* The next command is an application command */
	bool app;
	/* The open transfer has several blocks */
	bool multi;
	/* The last command was illegal: the next response reports it */
	bool illegal;
	/* Error bits for the next response */
	uint32_t pending;
	/* Error bits that the programming in progress finds when it ends */
	uint32_t prog_err;
	/* Clocks that programming takes */
	uint32_t prog_clocks;
	/* Clocks of programming left, in programming or disconnect state */
	uint32_t busy_left;
	/* A command without response ended: the next one must wait for 8 clocks */
	bool gap_due;
	uint32_t since_gap;
	/* The next busy wait fails in the host, before any clock */
	bool busy_fault;
	struct card_planned_fault plan[CARD_MODEL_PLAN_MAX];
	size_t plan_len;
	struct card_op ops[CARD_MODEL_LOG_MAX];
	size_t ops_len;
	struct card_seen seen[CARD_MODEL_LOG_MAX];
	size_t seen_len;
};

extern const struct sdhc_rpi_pico_pio_bus_ops card_model_ops;

/* Puts the card in a state, present and with no fault planned; programming takes prog_clocks. */
void card_model_reset(struct card_model *m, enum card_state state, uint32_t prog_clocks);

/* Applies a fault to the next sends of a command, as many times in a row. */
void card_model_fault(struct card_model *m, uint8_t opcode, enum card_fault fault,
		      unsigned int times);

/* A data block passes: the driver's data phase, which the model does not run bit by bit. */
void card_model_block(struct card_model *m);

/* Counts the sends of a command by the host. */
unsigned int card_model_sent(const struct card_model *m, uint8_t opcode);

#endif /* CARD_MODEL_H_ */
