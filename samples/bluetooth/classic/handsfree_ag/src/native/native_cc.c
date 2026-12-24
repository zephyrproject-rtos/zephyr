/* native_cc.c - Simulated call list for HFP AG native call control */
/*
 * Copyright (c) 2026 Xiaomi Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>
#include <zephyr/bluetooth/classic/hfp_ag.h>

#include "native_cc.h"

#define NUMBER_TYPE_UNKNOWN 0x81

enum cc_step {
	STEP_NONE,
	STEP_INCOMING,
	STEP_RING,
	STEP_ANSWER,
	STEP_MEMORY_DIAL,
	STEP_DIAL,
	STEP_REMOTE_ACCEPT,
	STEP_HANGUP,
};

static struct bt_hfp_ag *cc_ag;
static struct k_work_delayable cc_work;
static enum cc_step cc_next_step;

static bool call_exists;
static enum bt_hfp_ag_call_dir call_dir;
static enum bt_hfp_ag_call_status call_status;
static char call_number[CONFIG_BT_HFP_AG_PHONE_NUMBER_MAX_LEN + 1] = "15555550100";

/* Set while the audio of a released call waits for its SCO to connect */
static atomic_t audio_release_pending;

static void set_indicator(enum bt_hfp_ag_indicator index, uint8_t value)
{
	int err;

	err = bt_hfp_ag_native_call_control_set_indicator(cc_ag, index, value);
	if (err != 0) {
		printk("Fail to set indicator %u to %u (err %d)\n", index, value, err);
	}
}

static void call_active(void)
{
	int err;

	call_status = BT_HFP_AG_CALL_STATUS_ACTIVE;
	set_indicator(BT_HFP_AG_CALL_IND, 1);
	set_indicator(BT_HFP_AG_CALL_SETUP_IND, 0);

	atomic_set(&audio_release_pending, 0);
	err = bt_hfp_ag_audio_connect(cc_ag, BT_HFP_AG_CODEC_CVSD);
	if (err != 0) {
		printk("Fail to connect audio (err %d)\n", err);
	}
}

static void call_released(void)
{
	int err;

	if (call_status == BT_HFP_AG_CALL_STATUS_ACTIVE) {
		set_indicator(BT_HFP_AG_CALL_IND, 0);
	} else {
		set_indicator(BT_HFP_AG_CALL_SETUP_IND, 0);
	}

	call_exists = false;

	/* Set first: a connecting SCO is released by native_cc_sco_connected() */
	atomic_set(&audio_release_pending, 1);
	err = bt_hfp_ag_native_call_control_audio_disconnect(cc_ag);
	if (err != -EBUSY) {
		atomic_set(&audio_release_pending, 0);
	}

	if ((err != 0) && (err != -EBUSY) && (err != -ENOTCONN)) {
		printk("Fail to disconnect audio (err %d)\n", err);
	}

	printk("Call released\n");
}

/* Steps the simulated call, standing in for the delay of the telephony side */
static void cc_work_handler(struct k_work *work)
{
	enum cc_step step = cc_next_step;
	int err;

	cc_next_step = STEP_NONE;

	switch (step) {
	case STEP_INCOMING:
		printk("Incoming call, remote number %s\n", call_number);
		set_indicator(BT_HFP_AG_CALL_SETUP_IND, 1);
		__fallthrough;
	case STEP_RING:
		err = bt_hfp_ag_native_call_control_ring(cc_ag, call_number, NUMBER_TYPE_UNKNOWN);
		if (err != 0) {
			printk("Fail to ring (err %d)\n", err);
			break;
		}
		cc_next_step = STEP_RING;
		k_work_schedule(&cc_work, K_SECONDS(CONFIG_BT_HFP_AG_RING_NOTIFY_INTERVAL));
		break;
	case STEP_ANSWER:
		printk("Call answered\n");
		call_active();
		break;
	case STEP_MEMORY_DIAL:
		err = bt_hfp_ag_native_call_control_complete(cc_ag, 0);
		if (err != 0) {
			printk("Fail to complete memory dialing (err %d)\n", err);
			call_exists = false;
			break;
		}
		__fallthrough;
	case STEP_DIAL:
		printk("Call outgoing, remote number %s\n", call_number);
		set_indicator(BT_HFP_AG_CALL_SETUP_IND, 2);
		call_status = BT_HFP_AG_CALL_STATUS_ALERTING;
		set_indicator(BT_HFP_AG_CALL_SETUP_IND, 3);
		cc_next_step = STEP_REMOTE_ACCEPT;
		k_work_schedule(&cc_work, K_SECONDS(1));
		break;
	case STEP_REMOTE_ACCEPT:
		printk("Remote accepts the call\n");
		call_active();
		break;
	case STEP_HANGUP:
		call_released();
		break;
	default:
		break;
	}
}

static void schedule_step(enum cc_step step, k_timeout_t delay)
{
	cc_next_step = step;
	k_work_reschedule(&cc_work, delay);
}

static int start_outgoing(struct bt_hfp_ag *ag, const char *number)
{
	if (call_exists) {
		return -ENOTSUP;
	}

	if (number != NULL) {
		if (strlen(number) >= sizeof(call_number)) {
			return -ENAMETOOLONG;
		}
		strcpy(call_number, number);
	}

	cc_ag = ag;
	call_exists = true;
	call_dir = BT_HFP_AG_CALL_DIR_OUTGOING;
	call_status = BT_HFP_AG_CALL_STATUS_DIALING;
	return 0;
}

static int cc_answer(struct bt_hfp_ag *ag)
{
	if (!call_exists || (call_status != BT_HFP_AG_CALL_STATUS_INCOMING)) {
		return -ENOTSUP;
	}

	schedule_step(STEP_ANSWER, K_NO_WAIT);
	return 0;
}

static int cc_hangup(struct bt_hfp_ag *ag)
{
	if (!call_exists) {
		return -ENOTSUP;
	}

	schedule_step(STEP_HANGUP, K_NO_WAIT);
	return 0;
}

static int cc_number_call(struct bt_hfp_ag *ag, const char *number)
{
	int err;

	err = start_outgoing(ag, number);
	if (err == 0) {
		schedule_step(STEP_DIAL, K_NO_WAIT);
	}

	return err;
}

static int cc_memory_dial(struct bt_hfp_ag *ag, const char *location)
{
	int err;

	printk("Memory dialing, location %s\n", location);

	err = start_outgoing(ag, NULL);
	if (err != 0) {
		return err;
	}

	/* Simulate a phonebook memory lookup that finishes asynchronously. */
	schedule_step(STEP_MEMORY_DIAL, K_MSEC(500));
	return -EINPROGRESS;
}

static int cc_redial(struct bt_hfp_ag *ag)
{
	return cc_number_call(ag, NULL);
}

static int cc_clcc(struct bt_hfp_ag *ag)
{
	if (!call_exists) {
		return 0;
	}

	return bt_hfp_ag_native_call_control_clcc(ag, 1, call_dir, call_status, false, call_number,
						  NUMBER_TYPE_UNKNOWN);
}

static const struct bt_hfp_ag_native_call_control_cb cc_cb = {
	.answer = cc_answer,
	.hangup = cc_hangup,
	.number_call = cc_number_call,
	.memory_dial = cc_memory_dial,
	.redial = cc_redial,
	.clcc = cc_clcc,
};

int native_cc_init(void)
{
	int err;

	k_work_init_delayable(&cc_work, cc_work_handler);

	err = bt_hfp_ag_native_call_control_register(&cc_cb);
	if (err != 0) {
		printk("Fail to register native call control (err %d)\n", err);
	}

	return err;
}

void native_cc_start_call(struct bt_hfp_ag *ag)
{
	if (call_exists) {
		return;
	}

	if (IS_ENABLED(CONFIG_BT_HFP_AG_CALL_OUTGOING)) {
		(void)start_outgoing(ag, "15555550100");
		schedule_step(STEP_DIAL, K_NO_WAIT);
		return;
	}

	strcpy(call_number, "15555550100");
	cc_ag = ag;
	call_exists = true;
	call_dir = BT_HFP_AG_CALL_DIR_INCOMING;
	call_status = BT_HFP_AG_CALL_STATUS_INCOMING;
	schedule_step(STEP_INCOMING, K_NO_WAIT);
}

void native_cc_sco_connected(struct bt_hfp_ag *ag)
{
	int err;

	if (!atomic_cas(&audio_release_pending, 1, 0)) {
		return;
	}

	err = bt_hfp_ag_native_call_control_audio_disconnect(ag);
	if (err != 0) {
		printk("Fail to disconnect audio (err %d)\n", err);
	}
}

void native_cc_sco_disconnected(void)
{
	atomic_set(&audio_release_pending, 0);
}

void native_cc_reset(void)
{
	(void)k_work_cancel_delayable(&cc_work);
	cc_next_step = STEP_NONE;
	call_exists = false;
	atomic_set(&audio_release_pending, 0);
	cc_ag = NULL;
}
