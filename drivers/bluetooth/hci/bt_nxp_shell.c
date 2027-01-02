/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: Copyright 2026 NXP */

#include <errno.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/drivers/bluetooth/hci_nxp_setup.h>
#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/atomic.h>

#include "bt_nxp_shell.h"

#define DT_DRV_COMPAT nxp_bt_hci_uart
#define RECOVERY_TIMEOUT_MS CONFIG_BT_HCI_NXP_IR_RECOVERY_TIMEOUT
#define READY_POLL_MS 100

/* Waiting for the user has no timer. This timer observes readiness only;
 * only an actual recovery open bounds IR RX/protocol retries separately.
 * UART polling transmit and configuration have no timeout.
 */
enum ir_state {
	IR_IDLE,
	IR_TRIGGERING,
	IR_WAIT_INIT,
	IR_OPENING,
	IR_WAIT_READY,
};

static K_MUTEX_DEFINE(ir_lock);
static atomic_t command_busy;
static enum ir_state state;
static uint32_t generation;
static int64_t deadline;
static const struct shell *ir_shell;

static void observe_ready(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(ready_work, observe_ready);

static bool matches(uint32_t token)
{
	return token != 0 && token == generation;
}

static void observe_ready(struct k_work *work)
{
	ARG_UNUSED(work);
	k_mutex_lock(&ir_lock, K_FOREVER);
	if (state != IR_OPENING && state != IR_WAIT_READY) {
		goto out;
	}

	/* A late ready bit must not turn an expired operation into success. */
	if (k_uptime_get() >= deadline) {
		shell_error(ir_shell, "IR readiness observation timed out; in-flight work is not "
			    "cancelled. Wait for bt init to finish before retrying");
		state = IR_IDLE;
	} else if (state == IR_WAIT_READY && bt_is_ready()) {
		/* Host-ready only: this does not assert settings_load() completion. */
		shell_print(ir_shell, "BT Init success after IR operation");
		state = IR_IDLE;
	} else {
		k_work_reschedule(&ready_work, K_MSEC(READY_POLL_MS));
	}
out:
	k_mutex_unlock(&ir_lock);
}

uint32_t bt_nxp_shell_ir_ack(void)
{
	uint32_t token = 0;

	k_mutex_lock(&ir_lock, K_FOREVER);
	if (state == IR_TRIGGERING) {
		state = IR_WAIT_INIT;
		token = generation;
		shell_print(ir_shell, "IR trigger done, run 'bt init' to recover Bluetooth");
	}
	k_mutex_unlock(&ir_lock);
	return token;
}

void bt_nxp_shell_recovery_begin(uint32_t token)
{
	k_mutex_lock(&ir_lock, K_FOREVER);
	if (matches(token) && state == IR_WAIT_INIT) {
		state = IR_OPENING;
		deadline = k_uptime_get() + RECOVERY_TIMEOUT_MS;
		k_work_reschedule(&ready_work, K_MSEC(READY_POLL_MS));
	}
	k_mutex_unlock(&ir_lock);
}

void bt_nxp_shell_recovery_open(uint32_t token)
{
	k_mutex_lock(&ir_lock, K_FOREVER);
	if (matches(token) && state == IR_OPENING) {
		state = IR_WAIT_READY;
		k_work_reschedule(&ready_work, K_NO_WAIT);
	}
	k_mutex_unlock(&ir_lock);
}

void bt_nxp_shell_recovery_retry(uint32_t token)
{
	k_mutex_lock(&ir_lock, K_FOREVER);
	if (matches(token) && state == IR_OPENING) {
		/* No successful transport open yet; the same acknowledged IR is pending. */
		state = IR_WAIT_INIT;
		k_work_cancel_delayable(&ready_work);
		shell_error(ir_shell, "IR transport or vendor setup failed; wait for bt init to "
			    "finish, then retry 'bt init'");
	}
	k_mutex_unlock(&ir_lock);
}

void bt_nxp_shell_recovery_cancel(uint32_t token)
{
	k_mutex_lock(&ir_lock, K_FOREVER);
	if (matches(token) && (state == IR_WAIT_INIT || state == IR_OPENING ||
			       state == IR_WAIT_READY)) {
		shell_error(ir_shell, "IR readiness observation stopped; controller recovery "
			    "state is retained for the next 'bt init'");
		state = IR_IDLE;
		/* Non-synchronous cancellation: the observer also checks state under the lock. */
		k_work_cancel_delayable(&ready_work);
	}
	k_mutex_unlock(&ir_lock);
}

static int cmd_trigger_ir(const struct shell *sh, size_t argc, char **argv)
{
	const struct device *uart = DEVICE_DT_GET(DT_INST_GPARENT(0));
	int err;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	if (!atomic_cas(&command_busy, 0, 1)) {
		return -EBUSY;
	}

	k_mutex_lock(&ir_lock, K_FOREVER);
	if (state != IR_IDLE) {
		shell_error(sh, "IR operation pending; run 'bt init' to recover Bluetooth");
		err = -EBUSY;
		goto unlock;
	}
	if (!device_is_ready(uart)) {
		err = -ENODEV;
		goto unlock;
	}
	if (bt_is_ready()) {
		shell_error(sh, "Run 'bt disable' before triggering IR");
		err = -EAGAIN;
		goto unlock;
	}

	ir_shell = sh;
	if (++generation == 0) {
		generation++;
	}
	state = IR_TRIGGERING;
	k_mutex_unlock(&ir_lock);

	/* The user owns bt disable / bt init; the driver checks completed teardown
	 * and prior transport initialization under ctlr_lock. A cleared public
	 * ready bit alone does not authorize resetting an active transport.
	 * Never hold ir_lock across the driver API (which notifies us).
	 */
	shell_print(sh, "Triggering IR");
	err = bt_nxp_trigger_ir(uart);
	if (err != 0) {
		k_mutex_lock(&ir_lock, K_FOREVER);
		state = IR_IDLE;
		k_mutex_unlock(&ir_lock);
		shell_error(sh, "IR trigger failed (%d); no blind reset. "
			    "If reset bytes were sent, ACK may be unconfirmed; "
			    "run 'bt init' for bounded bootloader recovery", err);
	}
	atomic_clear(&command_busy);
	return err;

unlock:
	k_mutex_unlock(&ir_lock);
	atomic_clear(&command_busy);
	return err;
}

SHELL_STATIC_SUBCMD_SET_CREATE(bt_nxp_cmds,
	SHELL_CMD_ARG(trigger_ir, NULL, "Trigger IR; recover with bt init",
		      cmd_trigger_ir, 1, 0),
	SHELL_SUBCMD_SET_END
);

SHELL_CMD_REGISTER(bt_nxp, &bt_nxp_cmds, "NXP Bluetooth driver commands", NULL);
