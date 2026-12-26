/*
 * Copyright (c) 2026 Jose M. Requena Plens
 * SPDX-License-Identifier: Apache-2.0
 */

/* What the tests of bt_iso_big_terminate() for a broadcaster and for a sync receiver share: the
 * BIG of the fake controller, what the host has reported, a command that holds the only command
 * buffer, and a thread that calls bt_iso_big_terminate().
 */

#ifndef ZEPHYR_TESTS_BLUETOOTH_HOST_ISO_BIG_TERM_SRC_COMMON_H_
#define ZEPHYR_TESTS_BLUETOOTH_HOST_ISO_BIG_TERM_SRC_COMMON_H_

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/bluetooth/iso.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>

/* The host uses the index of the BIG as its handle, and has one BIG */
#define BIG_HANDLE   0x00U
#define BIS_HANDLE   0x0020U
#define ISO_SDU_SIZE 40U

/* Callers of bt_iso_big_terminate() below and above the priority of the RX workqueue: the first
 * resumes from the command after the events that follow it have been handled, the second before.
 */
#define CALLER_PREEMPT K_PRIO_PREEMPT(1)
#define CALLER_COOP    K_PRIO_COOP(0)
/* A caller that does not resume while any other thread of the test can run */
#define CALLER_LOW     K_PRIO_PREEMPT(3)

/* Long enough for every thread to run until it waits */
#define SETTLE K_MSEC(10)

/* How long a test waits for something that must happen. The fake controller answers at once and
 * nothing in the tests takes real time, so that the value only has to be much longer than SETTLE:
 * it is reached only when what the test waits for does not happen at all.
 */
#define TEST_TIMEOUT K_SECONDS(1)

enum ctlr_big_state {
	CTLR_BIG_NONE,
	CTLR_BIG_PENDING,
	CTLR_BIG_ESTABLISHED,
};

/* The fake controller, which has one BIG */
struct fake_ctlr {
	enum ctlr_big_state big;
	/* How many BIGs it has created */
	unsigned int big_count;
	/* The number of the BIG that a terminate command ended, 0 for none */
	unsigned int big_terminated;
	/* The terminate commands that it has received */
	unsigned int term_count;
	/* Status of the response to a terminate command, when not success */
	uint8_t term_status;
	/* The ISO data packets that it has received */
	unsigned int iso_count;
};

extern struct fake_ctlr ctlr;

/* What the host has reported */
struct host_reports {
	unsigned int connected_count;
	unsigned int disconnected_count;
	uint8_t disconnected_reason;
	unsigned int started_count;
	unsigned int stopped_count;
	uint8_t stopped_reason;
};

extern struct host_reports reported;

/* The BIG of the host and its BIS */
extern struct bt_iso_big *big;
extern struct bt_iso_chan bis;

/* Called once from the next stopped callback, for a test to create a BIG from it */
extern int (*on_stopped)(void);
extern int on_stopped_err;

/* Queue an event without yielding: the host handles it once the thread that sent it waits, and
 * a Command Complete or Command Status sent after it is handled first.
 */
void ctlr_queue(struct net_buf *buf);

/* LE BIG Create Sync and LE Create BIG: the BIG of the controller is pending */
void ctlr_big_create(uint16_t opcode, struct net_buf *buf);

/* The commands of each role that the controller of the test answers. They return false for a
 * command of the other role.
 */
bool broadcaster_ctlr_cmd(uint16_t opcode, struct net_buf *buf);
bool sync_receiver_ctlr_cmd(uint16_t opcode, struct net_buf *buf);

/* Send a command that takes the only command buffer until ctlr_release(), so that the next
 * command of the host waits for it
 */
void ctlr_hold(void);
void ctlr_release(void);
/* After bt_disable(), which fails the held command */
void ctlr_hold_failed(void);

/* Block the next connected callback, and with it the RX workqueue, until
 * connected_unblock(). connected_wait_blocked() returns once the callback is blocked.
 */
void connected_block(void);
void connected_wait_blocked(void);
void connected_unblock(void);

/* The same for the next disconnected callback, while the host is ending the BIG of the BIS */
void disconnected_block(void);
void disconnected_wait_blocked(void);
void disconnected_unblock(void);

/* bt_iso_big_terminate() from a thread of the given priority */
struct term_opts {
	/* Call it again right after the first call has returned */
	bool again;
	/* Called right after that, for a test to create a BIG */
	int (*after)(void);
};

extern int term_err;
extern int term_again_err;
extern int term_after_err;

void term_start(int prio, const struct term_opts *opts);
int term_join(void);

/* bt_iso_big_terminate() from a second thread, while the first one has not returned */
extern int term_other_err;

void term_other_start(int prio);
int term_other_join(void);

/* For the fixtures of the suites */
void common_setup(void);
void common_before(void);
void common_after(void);

#endif /* ZEPHYR_TESTS_BLUETOOTH_HOST_ISO_BIG_TERM_SRC_COMMON_H_ */
