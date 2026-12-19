/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The request sequences against the card model: the path of a request, the stop of a transfer,
 * the recovery before CMD0, the status checks, the release and the reselect, and the rules for
 * retries and application commands. The expected outcomes follow from the card's states, not
 * from the code under test.
 */

#include <errno.h>

#include <zephyr/sd/sd_spec.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "card_model.h"
#include "sdhc_rpi_pico_pio_seq.h"

#define RCA_ARG (CARD_MODEL_RCA << 16)
#define BUSY_MS SDHC_RPI_PICO_PIO_BUSY_TIMEOUT_MS

/* Programming that only a busy wait outlasts */
#define LONG_PROGRAM 100000U

/* Programming that outlasts the busy limit */
#define ENDLESS_PROGRAM (2U * BUSY_MS * CARD_MODEL_CLOCKS_PER_MS)

#define OP_CMD(op, arg) {.kind = CARD_OP_CMD, .opcode = (op), .value = (arg)}
#define OP_CLOCKS(n)    {.kind = CARD_OP_CLOCKS, .value = (n)}
#define OP_BUSY(ms)     {.kind = CARD_OP_BUSY, .value = (ms)}

static struct card_model card;
static struct sdhc_rpi_pico_pio_seq seq;

/* The host after identification: the stack has selected the card with its RCA */
static void start(enum card_state state, uint32_t prog_clocks)
{
	const uint32_t rsp[4] = {0};

	card_model_reset(&card, state, prog_clocks);
	sdhc_rpi_pico_pio_seq_init(&seq, &card_model_ops, &card);
	sdhc_rpi_pico_pio_seq_request_end(&seq, SD_SELECT_CARD, RCA_ARG, 0, rsp);
}

static void expect_ops(const struct card_op *ops, size_t n)
{
	zassert_equal(card.ops_len, n, "%u bus operations, expected %u", (unsigned int)card.ops_len,
		      (unsigned int)n);

	for (size_t i = 0; i < n; i++) {
		zassert_equal(card.ops[i].kind, ops[i].kind, "operation %u", (unsigned int)i);
		zassert_equal(card.ops[i].opcode, ops[i].opcode, "operation %u", (unsigned int)i);
		zassert_equal(card.ops[i].value, ops[i].value, "operation %u", (unsigned int)i);
	}
}

static void expect_seen(size_t i, uint8_t opcode, bool app, bool legal)
{
	zassert_true(i < card.seen_len, "the card saw %u commands", (unsigned int)card.seen_len);
	zassert_equal(card.seen[i].opcode, opcode, "command %u", (unsigned int)i);
	zassert_equal(card.seen[i].app, app, "command %u", (unsigned int)i);
	zassert_equal(card.seen[i].legal, legal, "command %u", (unsigned int)i);
}

/* One try of a request, as the driver runs it on the bus, against the card model */
struct model_try_ctx {
	uint8_t opcode;
	uint32_t arg;
	uint32_t *rsp;
	/* Results that stand in for the first tries, which then never reach the card */
	const int *results;
	size_t results_len;
	unsigned int tries;
};

static int model_try(void *ctx)
{
	struct model_try_ctx *t = ctx;
	unsigned int i = t->tries++;
	int ret;

	if (i < t->results_len) {
		return t->results[i];
	}

	if (t->opcode == SD_GO_IDLE_STATE) {
		/* No response, and the card needs 8 clocks before the next command */
		ret = card_model_ops.command(&card, t->opcode, t->arg, SD_RSP_TYPE_NONE, t->rsp);
		return (ret < 0) ? ret : card_model_ops.clocks(&card, 8U);
	}

	return card_model_ops.command(&card, t->opcode, t->arg, SD_RSP_TYPE_R1, t->rsp);
}

/* One request of the stack through the request logic that the driver runs */
static int run_request(uint8_t opcode, uint32_t arg, unsigned int retries, uint32_t rsp[4])
{
	struct model_try_ctx t = {
		.opcode = opcode,
		.arg = arg,
		.rsp = rsp,
	};

	return sdhc_rpi_pico_pio_seq_request(&seq, opcode, arg, retries, model_try, &t, rsp);
}

/* A request whose tries end with the given results; counts its tries */
static int run_results(uint8_t opcode, unsigned int retries, const int *results, size_t n,
		       unsigned int *tries)
{
	uint32_t rsp[4] = {0};
	struct model_try_ctx t = {
		.opcode = opcode,
		.rsp = rsp,
		.results = results,
		.results_len = n,
	};
	int ret = sdhc_rpi_pico_pio_seq_request(&seq, opcode, 0U, retries, model_try, &t, rsp);

	*tries = t.tries;

	return ret;
}

static void before_each(void *fixture)
{
	ARG_UNUSED(fixture);

	start(CARD_TRAN, LONG_PROGRAM);
}

ZTEST_SUITE(sdhc_pio_seq, NULL, NULL, before_each, NULL, NULL);

ZTEST(sdhc_pio_seq, test_bookkeeping)
{
	uint32_t rsp[4] = {0};

	sdhc_rpi_pico_pio_seq_init(&seq, &card_model_ops, &card);
	zassert_false(seq.selected);
	zassert_false(sdhc_rpi_pico_pio_seq_needs_reselect(&seq, SD_READ_SINGLE_BLOCK));

	/* The RCA in the response to CMD3 is not used */
	rsp[0] = (0xBEEFU << 16) | 0x0500U;
	sdhc_rpi_pico_pio_seq_request_end(&seq, SD_SEND_RELATIVE_ADDR, 0U, 0, rsp);
	zassert_equal(seq.rca, 0U);

	/* CMD7 with an RCA selects and stores the RCA, when it succeeds */
	sdhc_rpi_pico_pio_seq_request_end(&seq, SD_SELECT_CARD, 0xBEEFU << 16, -EIO, rsp);
	zassert_false(seq.selected);
	zassert_equal(seq.rca, 0U);
	sdhc_rpi_pico_pio_seq_request_end(&seq, SD_SELECT_CARD, 0xBEEFU << 16, 0, rsp);
	zassert_true(seq.selected);
	zassert_equal(seq.rca, 0xBEEFU);
	zassert_false(seq.released);
	zassert_false(sdhc_rpi_pico_pio_seq_needs_reselect(&seq, SD_READ_SINGLE_BLOCK));

	/* A CMD7 that fails changes nothing */
	sdhc_rpi_pico_pio_seq_request_end(&seq, SD_SELECT_CARD, 0x1111U << 16, -ETIMEDOUT, rsp);
	sdhc_rpi_pico_pio_seq_request_end(&seq, SD_SELECT_CARD, 0U, -EIO, rsp);
	zassert_true(seq.selected);
	zassert_equal(seq.rca, 0xBEEFU);

	/* A released card is selected again before any command but CMD0 and CMD7 */
	seq.released = true;
	zassert_true(sdhc_rpi_pico_pio_seq_needs_reselect(&seq, SD_READ_SINGLE_BLOCK));
	zassert_true(sdhc_rpi_pico_pio_seq_needs_reselect(&seq, SD_SEND_STATUS));
	zassert_true(sdhc_rpi_pico_pio_seq_needs_reselect(&seq, SD_APP_CMD));
	zassert_false(sdhc_rpi_pico_pio_seq_needs_reselect(&seq, SD_GO_IDLE_STATE));
	zassert_false(sdhc_rpi_pico_pio_seq_needs_reselect(&seq, SD_SELECT_CARD));

	/* CMD7 with RCA 0 deselects and clears the RCA */
	sdhc_rpi_pico_pio_seq_request_end(&seq, SD_SELECT_CARD, 0U, 0, rsp);
	zassert_false(seq.selected);
	zassert_false(seq.released);
	zassert_equal(seq.rca, 0U);

	/* CMD0 forgets the card */
	sdhc_rpi_pico_pio_seq_request_end(&seq, SD_SELECT_CARD, 0xBEEFU << 16, 0, rsp);
	seq.released = true;
	sdhc_rpi_pico_pio_seq_request_end(&seq, SD_GO_IDLE_STATE, 0U, 0, rsp);
	zassert_equal(seq.rca, 0U);
	zassert_false(seq.selected);
	zassert_false(seq.released);

	zassert_equal(card.ops_len, 0U, "bookkeeping touches no bus");
}

ZTEST(sdhc_pio_seq, test_app_state_and_hold)
{
	const uint32_t app_rsp[4] = {SD_R1_APP_CMD | ((uint32_t)CARD_TRAN << 9)};
	const uint32_t plain_rsp[4] = {(uint32_t)CARD_TRAN << 9};

	/* A valid CMD55 makes the next request an application command, and holds the card */
	sdhc_rpi_pico_pio_seq_request_end(&seq, SD_APP_CMD, RCA_ARG, 0, app_rsp);
	zassert_true(sdhc_rpi_pico_pio_seq_is_app_cmd(&seq));
	zassert_true(sdhc_rpi_pico_pio_seq_release_held(&seq));
	zassert_equal(sdhc_rpi_pico_pio_seq_release(&seq, 0U), SDHC_RPI_PICO_PIO_RELEASE_NONE);
	zassert_equal(card.ops_len, 0U, "a held card sees nothing");

	/* The application command ends both, whatever its result */
	sdhc_rpi_pico_pio_seq_request_end(&seq, SD_APP_SET_BUS_WIDTH, 2U, -EIO, app_rsp);
	zassert_false(sdhc_rpi_pico_pio_seq_is_app_cmd(&seq));
	zassert_false(sdhc_rpi_pico_pio_seq_release_held(&seq));

	/* A CMD55 without APP_CMD, or without a valid response, starts nothing */
	sdhc_rpi_pico_pio_seq_request_end(&seq, SD_APP_CMD, RCA_ARG, 0, plain_rsp);
	zassert_false(sdhc_rpi_pico_pio_seq_is_app_cmd(&seq));
	zassert_false(sdhc_rpi_pico_pio_seq_release_held(&seq));
	sdhc_rpi_pico_pio_seq_request_end(&seq, SD_APP_CMD, RCA_ARG, -ETIMEDOUT, app_rsp);
	zassert_false(sdhc_rpi_pico_pio_seq_is_app_cmd(&seq));
	sdhc_rpi_pico_pio_seq_request_end(&seq, SD_APP_CMD, RCA_ARG, -EIO, app_rsp);
	zassert_false(sdhc_rpi_pico_pio_seq_is_app_cmd(&seq));
	zassert_false(sdhc_rpi_pico_pio_seq_release_held(&seq));

	/* CMD32 and CMD33 hold the card, whatever their result, until the next request ends */
	sdhc_rpi_pico_pio_seq_request_end(&seq, SD_ERASE_BLOCK_START, 0U, 0, plain_rsp);
	zassert_true(sdhc_rpi_pico_pio_seq_release_held(&seq));
	sdhc_rpi_pico_pio_seq_request_end(&seq, SD_ERASE_BLOCK_END, 0U, -EIO, plain_rsp);
	zassert_true(sdhc_rpi_pico_pio_seq_release_held(&seq));
	zassert_equal(sdhc_rpi_pico_pio_seq_release(&seq, 0U), SDHC_RPI_PICO_PIO_RELEASE_NONE);
	sdhc_rpi_pico_pio_seq_request_end(&seq, SD_ERASE_BLOCK_OPERATION, 0U, 0, plain_rsp);
	zassert_false(sdhc_rpi_pico_pio_seq_release_held(&seq));
	zassert_equal(sdhc_rpi_pico_pio_seq_release(&seq, 0U), SDHC_RPI_PICO_PIO_RELEASE_DONE);

	/* After CMD55 an index without an application command runs as the plain command */
	sdhc_rpi_pico_pio_seq_request_end(&seq, SD_APP_CMD, RCA_ARG, 0, app_rsp);
	sdhc_rpi_pico_pio_seq_request_end(&seq, SD_SELECT_CARD, 0U, 0, plain_rsp);
	zassert_false(seq.selected);
	zassert_equal(seq.rca, 0U);
	zassert_false(sdhc_rpi_pico_pio_seq_is_app_cmd(&seq));
	zassert_false(sdhc_rpi_pico_pio_seq_release_held(&seq));

	/* CMD0 after CMD55 forgets the card */
	sdhc_rpi_pico_pio_seq_request_end(&seq, SD_SELECT_CARD, RCA_ARG, 0, plain_rsp);
	seq.released = true;
	sdhc_rpi_pico_pio_seq_request_end(&seq, SD_APP_CMD, RCA_ARG, 0, app_rsp);
	sdhc_rpi_pico_pio_seq_request_end(&seq, SD_GO_IDLE_STATE, 0U, 0, plain_rsp);
	zassert_false(seq.selected);
	zassert_false(seq.released);
	zassert_equal(seq.rca, 0U);
	zassert_false(sdhc_rpi_pico_pio_seq_is_app_cmd(&seq));
}

enum stop_faults {
	STOP_NO_FAULT,
	STOP_CMD12_LOST_ONCE,
	STOP_CMD12_LOST_TWICE,
	STOP_CMD12_LOST_THRICE,
	STOP_CMD12_RSP_LOST,
	STOP_CMD12_RSP_BAD,
	STOP_CMD13_LOST_ONCE,
	STOP_CMD13_LOST_THRICE,
	STOP_FAULTS,
};

static void plan_stop_faults(enum stop_faults f)
{
	switch (f) {
	case STOP_CMD12_LOST_ONCE:
	case STOP_CMD12_LOST_TWICE:
	case STOP_CMD12_LOST_THRICE:
		card_model_fault(&card, SD_STOP_TRANSMISSION, CARD_LOSE_CMD,
				 1U + (unsigned int)(f - STOP_CMD12_LOST_ONCE));
		break;
	case STOP_CMD12_RSP_LOST:
		card_model_fault(&card, SD_STOP_TRANSMISSION, CARD_LOSE_RSP, 1U);
		break;
	case STOP_CMD12_RSP_BAD:
		card_model_fault(&card, SD_STOP_TRANSMISSION, CARD_BAD_RSP, 1U);
		break;
	case STOP_CMD13_LOST_ONCE:
		card_model_fault(&card, SD_STOP_TRANSMISSION, CARD_LOSE_CMD, 1U);
		card_model_fault(&card, SD_SEND_STATUS, CARD_LOSE_CMD, 1U);
		break;
	case STOP_CMD13_LOST_THRICE:
		card_model_fault(&card, SD_STOP_TRANSMISSION, CARD_LOSE_CMD, 1U);
		card_model_fault(&card, SD_SEND_STATUS, CARD_LOSE_CMD, 3U);
		break;
	default:
		break;
	}
}

static bool transfer_open(enum card_state s)
{
	return s == CARD_DATA || s == CARD_RCV;
}

/* The result of a stop after a transfer that succeeded */
static int stop_result(enum card_state s, enum stop_faults f)
{
	if (!transfer_open(s)) {
		/*
		 * CMD12 is illegal and gets no response. CMD13 finds transfer or programming state,
		 * as when CMD12's response was lost, another state, or nothing.
		 */
		return -EIO;
	}

	switch (f) {
	case STOP_NO_FAULT:
	case STOP_CMD12_LOST_ONCE:
	case STOP_CMD12_LOST_TWICE:
	case STOP_CMD13_LOST_ONCE:
		return 0;
	default:
		/* CMD12 missed three times, its response lost or bad, or the state never read */
		return -EIO;
	}
}

static enum card_state stop_state(enum card_state s, enum stop_faults f)
{
	bool given_up = f == STOP_CMD12_LOST_THRICE || f == STOP_CMD13_LOST_THRICE;

	if (transfer_open(s)) {
		return given_up ? s : CARD_TRAN;
	}

	/* The busy wait follows when CMD13 finds the card programming */
	if (s == CARD_PRG) {
		return (f == STOP_CMD13_LOST_THRICE) ? CARD_PRG : CARD_TRAN;
	}

	return s;
}

ZTEST(sdhc_pio_seq, test_stop_every_state)
{
	static const enum sdhc_rpi_pico_pio_stop hows[] = {
		SDHC_RPI_PICO_PIO_STOP_READ,
		SDHC_RPI_PICO_PIO_STOP_WRITE,
		SDHC_RPI_PICO_PIO_STOP_FAILED,
		SDHC_RPI_PICO_PIO_STOP_FAILED,
	};
	static const int xfer_errs[] = {0, 0, -EIO, -ETIMEDOUT};

	for (int s = 0; s < CARD_STATES; s++) {
		for (int f = 0; f < STOP_FAULTS; f++) {
			for (size_t h = 0; h < ARRAY_SIZE(hows); h++) {
				int expected = (hows[h] == SDHC_RPI_PICO_PIO_STOP_FAILED)
						       ? xfer_errs[h]
						       : stop_result(s, f);
				int ret;

				start(s, LONG_PROGRAM);
				plan_stop_faults(f);

				ret = sdhc_rpi_pico_pio_seq_stop(&seq, hows[h], xfer_errs[h]);

				zassert_equal(ret, expected, "state %d, faults %d, case %u: %d", s,
					      f, (unsigned int)h, ret);
				zassert_equal(card.state, stop_state(s, f),
					      "state %d, faults %d: card left in %d", s, f,
					      card.state);
				zassert_true(card_model_sent(&card, SD_STOP_TRANSMISSION) <= 3U);
				zassert_true(card_model_sent(&card, SD_SEND_STATUS) <=
					     3U * card_model_sent(&card, SD_STOP_TRANSMISSION));
			}
		}
	}
}

ZTEST(sdhc_pio_seq, test_stop_sequences)
{
	/* One round of the stop per line: CMD12, then what follows it */
	/* clang-format off */
	static const struct card_op stopped[] = {
		OP_CMD(SD_STOP_TRANSMISSION, 0U), OP_BUSY(BUSY_MS),
	};
	static const struct card_op missed_once[] = {
		OP_CMD(SD_STOP_TRANSMISSION, 0U), OP_CMD(SD_SEND_STATUS, RCA_ARG),
		OP_CMD(SD_STOP_TRANSMISSION, 0U), OP_BUSY(BUSY_MS),
	};
	static const struct card_op missed_thrice[] = {
		OP_CMD(SD_STOP_TRANSMISSION, 0U), OP_CMD(SD_SEND_STATUS, RCA_ARG),
		OP_CMD(SD_STOP_TRANSMISSION, 0U), OP_CMD(SD_SEND_STATUS, RCA_ARG),
		OP_CMD(SD_STOP_TRANSMISSION, 0U), OP_CMD(SD_SEND_STATUS, RCA_ARG),
	};
	static const struct card_op rsp_lost[] = {
		OP_CMD(SD_STOP_TRANSMISSION, 0U), OP_CMD(SD_SEND_STATUS, RCA_ARG), OP_BUSY(BUSY_MS),
	};
	static const struct card_op state_unread[] = {
		OP_CMD(SD_STOP_TRANSMISSION, 0U), OP_CMD(SD_SEND_STATUS, RCA_ARG),
		OP_CMD(SD_SEND_STATUS, RCA_ARG), OP_CMD(SD_SEND_STATUS, RCA_ARG),
	};
	/* clang-format on */

	start(CARD_DATA, LONG_PROGRAM);
	zassert_ok(sdhc_rpi_pico_pio_seq_stop(&seq, SDHC_RPI_PICO_PIO_STOP_READ, 0));
	expect_ops(stopped, ARRAY_SIZE(stopped));

	start(CARD_RCV, LONG_PROGRAM);
	plan_stop_faults(STOP_CMD12_LOST_ONCE);
	zassert_ok(sdhc_rpi_pico_pio_seq_stop(&seq, SDHC_RPI_PICO_PIO_STOP_WRITE, 0));
	expect_ops(missed_once, ARRAY_SIZE(missed_once));

	start(CARD_DATA, LONG_PROGRAM);
	plan_stop_faults(STOP_CMD12_LOST_THRICE);
	zassert_equal(sdhc_rpi_pico_pio_seq_stop(&seq, SDHC_RPI_PICO_PIO_STOP_READ, 0), -EIO);
	expect_ops(missed_thrice, ARRAY_SIZE(missed_thrice));

	/* The card took CMD12 and programs: the lost response may have carried an error */
	start(CARD_RCV, LONG_PROGRAM);
	plan_stop_faults(STOP_CMD12_RSP_LOST);
	zassert_equal(sdhc_rpi_pico_pio_seq_stop(&seq, SDHC_RPI_PICO_PIO_STOP_WRITE, 0), -EIO);
	expect_ops(rsp_lost, ARRAY_SIZE(rsp_lost));

	start(CARD_DATA, LONG_PROGRAM);
	plan_stop_faults(STOP_CMD13_LOST_THRICE);
	zassert_equal(sdhc_rpi_pico_pio_seq_stop(&seq, SDHC_RPI_PICO_PIO_STOP_FAILED, -EIO), -EIO);
	expect_ops(state_unread, ARRAY_SIZE(state_unread));

	/* After a failed single block the card is back in transfer state: nothing to stop */
	start(CARD_TRAN, LONG_PROGRAM);
	zassert_equal(sdhc_rpi_pico_pio_seq_stop(&seq, SDHC_RPI_PICO_PIO_STOP_FAILED, -ETIMEDOUT),
		      -ETIMEDOUT);
	expect_ops(rsp_lost, ARRAY_SIZE(rsp_lost));

	/* A card that programs beyond the busy limit */
	start(CARD_RCV, ENDLESS_PROGRAM);
	zassert_equal(sdhc_rpi_pico_pio_seq_stop(&seq, SDHC_RPI_PICO_PIO_STOP_WRITE, 0),
		      -ETIMEDOUT);
	zassert_equal(card.state, CARD_PRG);

	/* ... also when the response to CMD12 was lost: CMD13 finds it programming */
	start(CARD_RCV, ENDLESS_PROGRAM);
	plan_stop_faults(STOP_CMD12_RSP_LOST);
	zassert_equal(sdhc_rpi_pico_pio_seq_stop(&seq, SDHC_RPI_PICO_PIO_STOP_WRITE, 0),
		      -ETIMEDOUT);
	zassert_equal(card.state, CARD_PRG);

	/* ... and when CMD12's response reports an error, which outweighs the busy limit */
	start(CARD_RCV, ENDLESS_PROGRAM);
	card.pending = SD_R1_WP_VIOLATION;
	zassert_equal(sdhc_rpi_pico_pio_seq_stop(&seq, SDHC_RPI_PICO_PIO_STOP_WRITE, 0), -EBADMSG);
	zassert_equal(card.state, CARD_PRG);
}

struct status_case {
	enum card_state open;
	enum sdhc_rpi_pico_pio_stop how;
	uint32_t error;
	enum card_fault cmd12;
	int expected;
};

ZTEST(sdhc_pio_seq, test_stop_status)
{
	static const struct status_case cases[] = {
		/* A transfer that ends at the card's last block may set OUT_OF_RANGE */
		{CARD_DATA, SDHC_RPI_PICO_PIO_STOP_READ, SD_R1_OUT_OF_RANGE, CARD_FAULT_NONE, 0},
		{CARD_RCV, SDHC_RPI_PICO_PIO_STOP_WRITE, SD_R1_OUT_OF_RANGE, CARD_FAULT_NONE, 0},
		{CARD_DATA, SDHC_RPI_PICO_PIO_STOP_READ, SD_R1_ECC_FAIL, CARD_FAULT_NONE, -EBADMSG},
		{CARD_DATA, SDHC_RPI_PICO_PIO_STOP_READ, SD_R1_ADDR_ERR | SD_R1_OUT_OF_RANGE,
		 CARD_FAULT_NONE, -EBADMSG},
		/* These two report the command before */
		{CARD_DATA, SDHC_RPI_PICO_PIO_STOP_READ, SD_R1_ILLEGAL_CMD | SD_R1_CRC_ERR,
		 CARD_FAULT_NONE, 0},
		{CARD_RCV, SDHC_RPI_PICO_PIO_STOP_WRITE, SD_R1_WP_VIOLATION, CARD_FAULT_NONE,
		 -EBADMSG},
		{CARD_RCV, SDHC_RPI_PICO_PIO_STOP_WRITE, SD_R1_CRC_ERR, CARD_FAULT_NONE, 0},
		/* CMD13 stands in for the lost CMD12 */
		{CARD_DATA, SDHC_RPI_PICO_PIO_STOP_READ, SD_R1_ECC_FAIL, CARD_LOSE_CMD, -EBADMSG},
		{CARD_DATA, SDHC_RPI_PICO_PIO_STOP_READ, SD_R1_OUT_OF_RANGE, CARD_LOSE_CMD, 0},
		{CARD_RCV, SDHC_RPI_PICO_PIO_STOP_WRITE, SD_R1_WP_VIOLATION, CARD_LOSE_CMD,
		 -EBADMSG},
		{CARD_RCV, SDHC_RPI_PICO_PIO_STOP_WRITE, SD_R1_OUT_OF_RANGE, CARD_LOSE_CMD, 0},
		/* The report went with the lost response: the transfer is tried again */
		{CARD_DATA, SDHC_RPI_PICO_PIO_STOP_READ, SD_R1_ECC_FAIL, CARD_LOSE_RSP, -EIO},
		/* After a failed transfer its own error stands */
		{CARD_DATA, SDHC_RPI_PICO_PIO_STOP_FAILED, SD_R1_ECC_FAIL, CARD_FAULT_NONE, -EIO},
	};
	uint32_t rsp[4];

	for (size_t i = 0; i < ARRAY_SIZE(cases); i++) {
		const struct status_case *c = &cases[i];
		uint8_t opcode =
			(c->open == CARD_DATA) ? SD_READ_MULTIPLE_BLOCK : SD_WRITE_MULTIPLE_BLOCK;

		/* The transfer: its command, two blocks, and what the card found meanwhile */
		start(CARD_TRAN, LONG_PROGRAM);
		zassert_ok(card_model_ops.command(&card, opcode, 0U, SD_RSP_TYPE_R1, rsp));
		card_model_block(&card);
		card_model_block(&card);
		card.pending = c->error;
		card_model_fault(&card, SD_STOP_TRANSMISSION, c->cmd12, 1U);

		zassert_equal(sdhc_rpi_pico_pio_seq_stop(&seq, c->how, -EIO), c->expected,
			      "case %u", (unsigned int)i);
		zassert_equal(card.state, CARD_TRAN, "case %u", (unsigned int)i);
		zassert_equal(card.pending, 0U, "case %u: the report was not read",
			      (unsigned int)i);
	}
}

ZTEST(sdhc_pio_seq, test_write_status)
{
	uint32_t rsp[4];

	/* CMD24: the card accepts the block and fails to program it */
	zassert_ok(card_model_ops.command(&card, SD_WRITE_SINGLE_BLOCK, 0U, SD_RSP_TYPE_R1, rsp));
	card_model_block(&card);
	card.prog_err = SD_R1_CC_ERR;
	zassert_ok(card_model_ops.busy_wait(&card, BUSY_MS));
	zassert_equal(card.state, CARD_TRAN);
	zassert_equal(sdhc_rpi_pico_pio_seq_write_status(&seq, false), -EBADMSG);

	/* The report clears when it is read */
	zassert_ok(sdhc_rpi_pico_pio_seq_write_status(&seq, false));

	/* CMD25: the stop reports nothing, the programming after it does */
	zassert_ok(card_model_ops.command(&card, SD_WRITE_MULTIPLE_BLOCK, 0U, SD_RSP_TYPE_R1, rsp));
	card_model_block(&card);
	card_model_block(&card);
	card.prog_err = SD_R1_ERR;
	zassert_ok(sdhc_rpi_pico_pio_seq_stop(&seq, SDHC_RPI_PICO_PIO_STOP_WRITE, 0));
	zassert_equal(sdhc_rpi_pico_pio_seq_write_status(&seq, true), -EBADMSG);

	/* OUT_OF_RANGE counts after CMD24, not after the stop of CMD25 */
	card.pending = SD_R1_OUT_OF_RANGE;
	zassert_equal(sdhc_rpi_pico_pio_seq_write_status(&seq, false), -EBADMSG);
	card.pending = SD_R1_OUT_OF_RANGE;
	zassert_ok(sdhc_rpi_pico_pio_seq_write_status(&seq, true));

	/* The errors of the command before do not count */
	card.pending = SD_R1_CRC_ERR;
	card.illegal = true;
	zassert_ok(sdhc_rpi_pico_pio_seq_write_status(&seq, false));

	/* A lost or bad response loses the report: the write may be tried again */
	card.pending = SD_R1_ERR;
	card_model_fault(&card, SD_SEND_STATUS, CARD_LOSE_RSP, 1U);
	zassert_equal(sdhc_rpi_pico_pio_seq_write_status(&seq, false), -ETIMEDOUT);
	card.pending = SD_R1_ERR;
	card_model_fault(&card, SD_SEND_STATUS, CARD_BAD_RSP, 1U);
	zassert_equal(sdhc_rpi_pico_pio_seq_write_status(&seq, false), -EIO);
}

ZTEST(sdhc_pio_seq, test_recover_every_state)
{
	static const struct card_op recovery[] = {
		OP_CLOCKS(320U),
		OP_CMD(SD_STOP_TRANSMISSION, 0U),
		OP_CMD(SD_STOP_TRANSMISSION, 0U),
		OP_BUSY(BUSY_MS),
	};

	for (int s = 0; s < CARD_STATES; s++) {
		for (int lost = 0; lost <= 1; lost++) {
			enum card_state expected = s;

			start(s, LONG_PROGRAM);
			if (lost != 0) {
				card_model_fault(&card, SD_STOP_TRANSMISSION, CARD_LOSE_CMD, 1U);
			}

			zassert_ok(sdhc_rpi_pico_pio_seq_recover(&seq), "state %d", s);
			expect_ops(recovery, ARRAY_SIZE(recovery));

			/*
			 * An open transfer is stopped, and a selected card finishes programming.
			 * A deselected card does not show busy; the release waits for busy before
			 * it deselects.
			 */
			if (transfer_open(s) || s == CARD_PRG) {
				expected = CARD_TRAN;
			}
			zassert_equal(card.state, expected, "state %d, CMD12 lost %d: card in %d",
				      s, lost, card.state);
		}
	}

	start(CARD_PRG, ENDLESS_PROGRAM);
	zassert_equal(sdhc_rpi_pico_pio_seq_recover(&seq), -ETIMEDOUT);
}

enum release_faults {
	RELEASE_NO_FAULT,
	RELEASE_CMD7_LOST,
	RELEASE_CMD13_LOST,
	RELEASE_BOTH_LOST,
	RELEASE_FAULTS,
};

struct release_outcome {
	enum sdhc_rpi_pico_pio_release next;
	enum card_state state;
};

static struct release_outcome expected_release(enum card_state s, enum release_faults f)
{
	bool cmd7 = f == RELEASE_NO_FAULT || f == RELEASE_CMD13_LOST;
	bool cmd13 = f == RELEASE_NO_FAULT || f == RELEASE_CMD7_LOST;

	switch (s) {
	case CARD_PRG:
		/* Busy: nothing is sent */
		return (struct release_outcome){SDHC_RPI_PICO_PIO_RELEASE_AGAIN, CARD_PRG};
	case CARD_TRAN:
	case CARD_DATA:
		if (cmd7) {
			return (struct release_outcome){SDHC_RPI_PICO_PIO_RELEASE_DONE, CARD_STBY};
		}
		/* CMD13 finds the card where it was; CMD12 ends an open read */
		return cmd13 ? (struct release_outcome){SDHC_RPI_PICO_PIO_RELEASE_AGAIN, CARD_TRAN}
			     : (struct release_outcome){SDHC_RPI_PICO_PIO_RELEASE_DONE, s};
	case CARD_RCV:
		/* A receiving card takes no CMD7; CMD12 sets it programming */
		return cmd13 ? (struct release_outcome){SDHC_RPI_PICO_PIO_RELEASE_AGAIN, CARD_PRG}
			     : (struct release_outcome){SDHC_RPI_PICO_PIO_RELEASE_DONE, CARD_RCV};
	default:
		/* Stand-by and disconnect answer; idle, ready and identification do not */
		return (struct release_outcome){SDHC_RPI_PICO_PIO_RELEASE_DONE, s};
	}
}

ZTEST(sdhc_pio_seq, test_release_and_reselect_every_state)
{
	for (int s = 0; s < CARD_STATES; s++) {
		for (int f = 0; f < RELEASE_FAULTS; f++) {
			struct release_outcome out = expected_release(s, f);
			enum sdhc_rpi_pico_pio_release next;
			bool answers = s >= CARD_STBY;
			int ret;

			start(s, LONG_PROGRAM);
			if (f == RELEASE_CMD7_LOST || f == RELEASE_BOTH_LOST) {
				card_model_fault(&card, SD_SELECT_CARD, CARD_LOSE_CMD, 1U);
			}
			if (f == RELEASE_CMD13_LOST || f == RELEASE_BOTH_LOST) {
				card_model_fault(&card, SD_SEND_STATUS, CARD_LOSE_CMD, 1U);
			}

			next = sdhc_rpi_pico_pio_seq_release(&seq, 0U);
			zassert_equal(next, out.next, "state %d, faults %d: %d", s, f, next);
			zassert_equal(card.state, out.state, "state %d, faults %d: card in %d", s,
				      f, card.state);
			zassert_equal(seq.released, next == SDHC_RPI_PICO_PIO_RELEASE_DONE);

			/*
			 * A card left selected is released on a later run, here after busy. The
			 * faults were for the first run; a busy card got no command in it.
			 */
			if (next == SDHC_RPI_PICO_PIO_RELEASE_AGAIN) {
				card.plan_len = 0U;
				next = sdhc_rpi_pico_pio_seq_release(&seq, BUSY_MS);
				zassert_equal(next, SDHC_RPI_PICO_PIO_RELEASE_DONE, "state %d", s);
				zassert_equal(card.state, CARD_STBY, "state %d", s);
			}

			/* The next request selects the card again, wherever it was left */
			ret = sdhc_rpi_pico_pio_seq_reselect(&seq);
			if (answers) {
				zassert_ok(ret, "state %d, faults %d: %d", s, f, ret);
				zassert_equal(card.state, CARD_TRAN, "state %d, faults %d: %d", s,
					      f, card.state);
				zassert_false(seq.released);
			} else {
				/* A card that answers nothing reads as a removed one */
				zassert_equal(ret, -ETIMEDOUT, "state %d: %d", s, ret);
				zassert_true(seq.released);
			}
		}
	}
}

ZTEST(sdhc_pio_seq, test_release_busy)
{
	static const struct card_op checked[] = {OP_BUSY(0U)};

	/* The work item checks busy once and leaves a programming card selected */
	start(CARD_PRG, LONG_PROGRAM);
	zassert_equal(sdhc_rpi_pico_pio_seq_release(&seq, 0U), SDHC_RPI_PICO_PIO_RELEASE_AGAIN);
	expect_ops(checked, ARRAY_SIZE(checked));

	/* Power off waits for busy first */
	zassert_equal(sdhc_rpi_pico_pio_seq_release(&seq, BUSY_MS), SDHC_RPI_PICO_PIO_RELEASE_DONE);
	zassert_equal(card.state, CARD_STBY);

	/* A busy check that fails in the host sends nothing, and the card stays selected */
	start(CARD_TRAN, LONG_PROGRAM);
	card.busy_fault = true;
	zassert_equal(sdhc_rpi_pico_pio_seq_release(&seq, 0U), SDHC_RPI_PICO_PIO_RELEASE_NONE);
	expect_ops(checked, ARRAY_SIZE(checked));
	zassert_true(seq.selected);
	zassert_false(seq.released);
	zassert_equal(seq.rca, CARD_MODEL_RCA);
	zassert_equal(card.state, CARD_TRAN);

	/* Nothing to do for a card that is not selected or already released */
	start(CARD_STBY, LONG_PROGRAM);
	seq.selected = false;
	zassert_equal(sdhc_rpi_pico_pio_seq_release(&seq, 0U), SDHC_RPI_PICO_PIO_RELEASE_NONE);
	seq.selected = true;
	seq.released = true;
	zassert_equal(sdhc_rpi_pico_pio_seq_release(&seq, 0U), SDHC_RPI_PICO_PIO_RELEASE_NONE);
	zassert_equal(card.ops_len, 0U);
}

ZTEST(sdhc_pio_seq, test_release_sequence)
{
	/* One step of the release per line */
	/* clang-format off */
	static const struct card_op release[] = {
		OP_BUSY(0U),
		OP_CMD(SD_SELECT_CARD, 0U),
		OP_CLOCKS(8U),
		OP_CMD(SD_SEND_STATUS, RCA_ARG),
		OP_CLOCKS(8U),
	};
	static const struct card_op open_write[] = {
		OP_BUSY(0U),
		OP_CMD(SD_SELECT_CARD, 0U),
		OP_CLOCKS(8U),
		OP_CMD(SD_SEND_STATUS, RCA_ARG),
		OP_CMD(SD_STOP_TRANSMISSION, 0U),
		OP_CLOCKS(8U),
	};
	/* clang-format on */

	zassert_equal(sdhc_rpi_pico_pio_seq_release(&seq, 0U), SDHC_RPI_PICO_PIO_RELEASE_DONE);
	expect_ops(release, ARRAY_SIZE(release));

	/* A transfer left open is stopped without a busy wait */
	start(CARD_RCV, LONG_PROGRAM);
	zassert_equal(sdhc_rpi_pico_pio_seq_release(&seq, 0U), SDHC_RPI_PICO_PIO_RELEASE_AGAIN);
	expect_ops(open_write, ARRAY_SIZE(open_write));
	zassert_equal(card.state, CARD_PRG);
}

/* The reselect of a card that answers nothing: CMD7, then CMD13 three times */
static const struct card_op removed[] = {
	OP_CMD(SD_SELECT_CARD, RCA_ARG),
	OP_CMD(SD_SEND_STATUS, RCA_ARG),
	OP_CMD(SD_SEND_STATUS, RCA_ARG),
	OP_CMD(SD_SEND_STATUS, RCA_ARG),
};

ZTEST(sdhc_pio_seq, test_reselect_faults)
{
	static const struct card_op lost_once[] = {
		OP_CMD(SD_SELECT_CARD, RCA_ARG),
		OP_CMD(SD_SEND_STATUS, RCA_ARG),
		OP_CMD(SD_SELECT_CARD, RCA_ARG),
		OP_BUSY(BUSY_MS),
	};

	/* Not released: nothing to do */
	zassert_ok(sdhc_rpi_pico_pio_seq_reselect(&seq));
	zassert_equal(card.ops_len, 0U);

	/* CMD7 lost once: the card is in stand-by, and CMD7 goes once more */
	start(CARD_STBY, LONG_PROGRAM);
	seq.released = true;
	card_model_fault(&card, SD_SELECT_CARD, CARD_LOSE_CMD, 1U);
	zassert_ok(sdhc_rpi_pico_pio_seq_reselect(&seq));
	expect_ops(lost_once, ARRAY_SIZE(lost_once));
	zassert_equal(card.state, CARD_TRAN);
	zassert_false(seq.released);

	/* CMD7 lost twice: the card stays released, and the next request tries again */
	start(CARD_STBY, LONG_PROGRAM);
	seq.released = true;
	card_model_fault(&card, SD_SELECT_CARD, CARD_LOSE_CMD, 2U);
	zassert_equal(sdhc_rpi_pico_pio_seq_reselect(&seq), -EIO);
	zassert_true(seq.released);
	zassert_equal(card_model_sent(&card, SD_SELECT_CARD), 2U);
	zassert_ok(sdhc_rpi_pico_pio_seq_reselect(&seq));
	zassert_equal(card.state, CARD_TRAN);

	/* CMD7's response lost or bad: CMD13 finds the card selected */
	for (int bad = 0; bad <= 1; bad++) {
		start(CARD_STBY, LONG_PROGRAM);
		seq.released = true;
		card_model_fault(&card, SD_SELECT_CARD, bad ? CARD_BAD_RSP : CARD_LOSE_RSP, 1U);
		zassert_ok(sdhc_rpi_pico_pio_seq_reselect(&seq));
		zassert_equal(card.state, CARD_TRAN);
		zassert_false(seq.released);
	}

	/* CMD7 and the first CMD13 lost */
	start(CARD_STBY, LONG_PROGRAM);
	seq.released = true;
	card_model_fault(&card, SD_SELECT_CARD, CARD_LOSE_CMD, 1U);
	card_model_fault(&card, SD_SEND_STATUS, CARD_LOSE_CMD, 1U);
	zassert_ok(sdhc_rpi_pico_pio_seq_reselect(&seq));
	zassert_equal(card.state, CARD_TRAN);

	/* A card reselected while it programs: CMD7's response lost, CMD13 finds it busy */
	start(CARD_DIS, LONG_PROGRAM);
	seq.released = true;
	card_model_fault(&card, SD_SELECT_CARD, CARD_LOSE_RSP, 1U);
	zassert_ok(sdhc_rpi_pico_pio_seq_reselect(&seq));
	zassert_equal(card.state, CARD_TRAN);
	zassert_false(seq.released);

	/* ... and one that programs beyond the busy limit: selected, but the request fails */
	start(CARD_DIS, ENDLESS_PROGRAM);
	seq.released = true;
	zassert_equal(sdhc_rpi_pico_pio_seq_reselect(&seq), -ETIMEDOUT);
	zassert_equal(card.state, CARD_PRG);
	zassert_false(seq.released);

	/* A removed card answers nothing */
	start(CARD_TRAN, LONG_PROGRAM);
	zassert_equal(sdhc_rpi_pico_pio_seq_release(&seq, 0U), SDHC_RPI_PICO_PIO_RELEASE_DONE);
	card.ops_len = 0U;
	card.present = false;
	zassert_equal(sdhc_rpi_pico_pio_seq_reselect(&seq), -ETIMEDOUT);
	expect_ops(removed, ARRAY_SIZE(removed));
	zassert_true(seq.released);

	/* Back in its socket, it is selected by the next request */
	card.present = true;
	zassert_ok(sdhc_rpi_pico_pio_seq_reselect(&seq));
	zassert_equal(card.state, CARD_TRAN);
	zassert_false(seq.released);

	/* A response that fails its checks is an answer: -EIO, not a removed card */
	start(CARD_STBY, LONG_PROGRAM);
	seq.released = true;
	card_model_fault(&card, SD_SELECT_CARD, CARD_BAD_RSP, 1U);
	card_model_fault(&card, SD_SEND_STATUS, CARD_LOSE_CMD, 3U);
	zassert_equal(sdhc_rpi_pico_pio_seq_reselect(&seq), -EIO);
	zassert_true(seq.released);
	zassert_ok(sdhc_rpi_pico_pio_seq_reselect(&seq));
	zassert_equal(card.state, CARD_TRAN);
	zassert_false(seq.released);

	/* CMD7's response lost and every CMD13 damaged: the state stays unknown */
	start(CARD_STBY, LONG_PROGRAM);
	seq.released = true;
	card_model_fault(&card, SD_SELECT_CARD, CARD_LOSE_RSP, 1U);
	card_model_fault(&card, SD_SEND_STATUS, CARD_BAD_RSP, 3U);
	zassert_equal(sdhc_rpi_pico_pio_seq_reselect(&seq), -EIO);
	zassert_true(seq.released);
	zassert_ok(sdhc_rpi_pico_pio_seq_reselect(&seq));
	zassert_equal(card.state, CARD_TRAN);
	zassert_false(seq.released);
}

ZTEST(sdhc_pio_seq, test_app_cmd_retry)
{
	static const int io_errors[] = {-EIO, -EIO};
	static const int timeouts[] = {-ETIMEDOUT, -ETIMEDOUT, -ETIMEDOUT};
	uint32_t rsp[4];
	unsigned int tries;
	int ret;

	/* ACMD6 lost: tried once whatever the retries, and the host sends no CMD55 of its own */
	zassert_ok(run_request(SD_APP_CMD, RCA_ARG, 0, rsp));
	card_model_fault(&card, SD_APP_SET_BUS_WIDTH, CARD_LOSE_CMD, 1U);
	zassert_equal(run_request(SD_APP_SET_BUS_WIDTH, 2U, 2, rsp), -ETIMEDOUT);
	zassert_equal(card_model_sent(&card, SD_APP_CMD), 1U);
	zassert_equal(card_model_sent(&card, SD_APP_SET_BUS_WIDTH), 1U);
	zassert_false(sdhc_rpi_pico_pio_seq_is_app_cmd(&seq));

	/* The next request is a plain command, tried again as one */
	ret = run_results(SD_SEND_STATUS, 1U, io_errors, ARRAY_SIZE(io_errors), &tries);
	zassert_equal(ret, -EIO);
	zassert_equal(tries, 2U);

	/* ACMD6's response lost: the card ran it, and the host does not send it again */
	start(CARD_TRAN, LONG_PROGRAM);
	zassert_ok(run_request(SD_APP_CMD, RCA_ARG, 0, rsp));
	card_model_fault(&card, SD_APP_SET_BUS_WIDTH, CARD_LOSE_RSP, 1U);
	zassert_equal(run_request(SD_APP_SET_BUS_WIDTH, 2U, 2, rsp), -ETIMEDOUT);
	zassert_equal(card.seen_len, 2U);
	expect_seen(0, SD_APP_CMD, false, true);
	expect_seen(1, SD_APP_SET_BUS_WIDTH, true, true);

	/* Any failure of an application command ends its tries */
	start(CARD_TRAN, LONG_PROGRAM);
	zassert_ok(run_request(SD_APP_CMD, RCA_ARG, 0, rsp));
	ret = run_results(SD_APP_SET_BUS_WIDTH, 3U, io_errors, ARRAY_SIZE(io_errors), &tries);
	zassert_equal(ret, -EIO);
	zassert_equal(tries, 1U);

	/* CMD55 itself is a plain command */
	ret = run_results(SD_APP_CMD, 2U, timeouts, ARRAY_SIZE(timeouts), &tries);
	zassert_equal(ret, -ETIMEDOUT);
	zassert_equal(tries, 3U);

	/* CMD55 lost: the next request is a plain command, tried again without CMD55 */
	start(CARD_TRAN, LONG_PROGRAM);
	card_model_fault(&card, SD_APP_CMD, CARD_LOSE_CMD, 1U);
	zassert_equal(run_request(SD_APP_CMD, RCA_ARG, 0, rsp), -ETIMEDOUT);
	card_model_fault(&card, SD_WRITE_MULTIPLE_BLOCK, CARD_LOSE_CMD, 1U);
	zassert_ok(run_request(SD_WRITE_MULTIPLE_BLOCK, 0U, 1, rsp));
	zassert_equal(card_model_sent(&card, SD_APP_CMD), 1U);
	zassert_equal(card.seen_len, 1U);
	expect_seen(0, SD_WRITE_MULTIPLE_BLOCK, false, true);
	zassert_equal(card.state, CARD_RCV);

	/*
	 * CMD55's response lost: the card took it, so it takes the first try as ACMD18, a
	 * command it does not support. The retry without CMD55 reaches it as CMD18.
	 */
	start(CARD_TRAN, LONG_PROGRAM);
	card_model_fault(&card, SD_APP_CMD, CARD_LOSE_RSP, 1U);
	zassert_equal(run_request(SD_APP_CMD, RCA_ARG, 0, rsp), -ETIMEDOUT);
	zassert_ok(run_request(SD_READ_MULTIPLE_BLOCK, 0U, 1, rsp));
	zassert_equal(card_model_sent(&card, SD_APP_CMD), 1U);
	expect_seen(0, SD_APP_CMD, false, true);
	expect_seen(1, SD_READ_MULTIPLE_BLOCK, true, false);
	expect_seen(2, SD_READ_MULTIPLE_BLOCK, false, true);
	zassert_equal(card.state, CARD_DATA);
}

ZTEST(sdhc_pio_seq, test_request_flow)
{
	static const struct card_op reselected[] = {
		OP_CMD(SD_SELECT_CARD, RCA_ARG),
		OP_BUSY(BUSY_MS),
		OP_CMD(SD_SEND_STATUS, RCA_ARG),
	};
	static const struct card_op reset[] = {
		OP_CLOCKS(320U),
		OP_CMD(SD_STOP_TRANSMISSION, 0U),
		OP_CMD(SD_STOP_TRANSMISSION, 0U),
		OP_BUSY(BUSY_MS),
		OP_CMD(SD_GO_IDLE_STATE, 0U),
		OP_CLOCKS(8U),
	};
	static const uint8_t erase[] = {
		SD_ERASE_BLOCK_START,
		SD_ERASE_BLOCK_END,
		SD_ERASE_BLOCK_OPERATION,
	};
	static const int status_error[] = {-EBADMSG};
	static const int not_supported[] = {-ENOTSUP};
	static const int io_errors[] = {-EIO, -EIO, -EIO};
	static const int timeouts[] = {-ETIMEDOUT, -ETIMEDOUT, -ETIMEDOUT};
	static const int then_card[] = {-EIO, -ETIMEDOUT};
	uint32_t rsp[4] = {0};
	unsigned int tries;
	int ret;

	/* A released card is selected again before the command */
	zassert_equal(sdhc_rpi_pico_pio_seq_release(&seq, 0U), SDHC_RPI_PICO_PIO_RELEASE_DONE);
	card.ops_len = 0U;
	zassert_ok(run_request(SD_SEND_STATUS, RCA_ARG, 0U, rsp));
	expect_ops(reselected, ARRAY_SIZE(reselected));
	zassert_equal(card.state, CARD_TRAN);
	zassert_false(seq.released);

	/* A removed card: the reselect fails, no try follows, and the card stays released */
	zassert_equal(sdhc_rpi_pico_pio_seq_release(&seq, 0U), SDHC_RPI_PICO_PIO_RELEASE_DONE);
	card.ops_len = 0U;
	card.present = false;
	zassert_equal(run_request(SD_SEND_STATUS, RCA_ARG, 2U, rsp), -ETIMEDOUT);
	expect_ops(removed, ARRAY_SIZE(removed));
	zassert_true(seq.released);

	/* CMD0 follows the bus recovery and no reselect; the host then forgets the card */
	start(CARD_TRAN, LONG_PROGRAM);
	zassert_equal(sdhc_rpi_pico_pio_seq_release(&seq, 0U), SDHC_RPI_PICO_PIO_RELEASE_DONE);
	card.ops_len = 0U;
	zassert_ok(run_request(SD_GO_IDLE_STATE, 0U, 0U, rsp));
	expect_ops(reset, ARRAY_SIZE(reset));
	zassert_equal(card.state, CARD_IDLE);
	zassert_equal(seq.rca, 0U);
	zassert_false(seq.selected);
	zassert_false(seq.released);

	/* A card that programs without end: no CMD0, and the host still has the card selected */
	start(CARD_PRG, ENDLESS_PROGRAM);
	zassert_equal(run_request(SD_GO_IDLE_STATE, 0U, 0U, rsp), -EIO);
	zassert_equal(card_model_sent(&card, SD_GO_IDLE_STATE), 0U);
	zassert_true(seq.selected);
	zassert_equal(seq.rca, CARD_MODEL_RCA);

	/* A card status error is the card's answer, and a request the host cannot run fails */
	start(CARD_TRAN, LONG_PROGRAM);
	ret = run_results(SD_READ_SINGLE_BLOCK, 3U, status_error, ARRAY_SIZE(status_error), &tries);
	zassert_equal(ret, -EBADMSG);
	zassert_equal(tries, 1U);
	ret = run_results(SD_READ_SINGLE_BLOCK, 3U, not_supported, ARRAY_SIZE(not_supported),
			  &tries);
	zassert_equal(ret, -ENOTSUP);
	zassert_equal(tries, 1U);

	/* A request that succeeded is not one to repeat */
	zassert_false(sdhc_rpi_pico_pio_seq_retry_allowed(SD_READ_SINGLE_BLOCK, 0));

	/* An erase command is never repeated */
	for (size_t i = 0; i < ARRAY_SIZE(erase); i++) {
		ret = run_results(erase[i], 3U, io_errors, ARRAY_SIZE(io_errors), &tries);
		zassert_equal(ret, -EIO);
		zassert_equal(tries, 1U, "CMD%u", erase[i]);
		ret = run_results(erase[i], 3U, timeouts, ARRAY_SIZE(timeouts), &tries);
		zassert_equal(ret, -ETIMEDOUT);
		zassert_equal(tries, 1U, "CMD%u", erase[i]);
	}

	/* Other failures are tried again, at most retries times */
	ret = run_results(SD_READ_SINGLE_BLOCK, 2U, io_errors, ARRAY_SIZE(io_errors), &tries);
	zassert_equal(ret, -EIO);
	zassert_equal(tries, 3U);
	ret = run_results(SD_READ_SINGLE_BLOCK, 3U, then_card, ARRAY_SIZE(then_card), &tries);
	zassert_ok(ret);
	zassert_equal(tries, 3U);
	zassert_equal(card.state, CARD_DATA);
}
