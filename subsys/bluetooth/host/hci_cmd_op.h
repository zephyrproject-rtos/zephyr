/* hci_cmd_op.h - Bluetooth host asynchronous HCI command operation */

/*
 * Copyright (c) 2026 Silicon Laboratories Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SUBSYS_BLUETOOTH_HOST_HCI_CMD_OP_H_
#define ZEPHYR_SUBSYS_BLUETOOTH_HOST_HCI_CMD_OP_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/net_buf.h>
#include <zephyr/sys/slist.h>
#include <zephyr/sys/util.h>

#include "future.h"

/* This header is kept free of host-only Kconfig dependencies so that
 * conn_internal.h can embed the operation in struct bt_conn in any build.
 */

struct bt_hci_cmd_op;

/** @brief Parameter encoder of an asynchronous HCI command.
 *
 *  Called when the command has been given a command buffer. The buffer is
 *  empty, with headroom reserved for the packet indicator and the HCI command
 *  header: add the command parameters with the net_buf API. The buffer holds
 *  up to @kconfig{CONFIG_BT_BUF_CMD_TX_SIZE} bytes of parameters.
 *
 *  Runs on the TX processor with the host lock (bt_dev_lock()) held, so the
 *  encoder can safely read state that is only written with that lock held.
 *  The encoder must not block or send commands. While it runs, bt_hci_cmd_op_cancel()
 *  cannot hand the operation back to the caller.
 *
 *  The encoder finds its context, the object that the operation is embedded
 *  in, with CONTAINER_OF(). An operation has no context pointer, as that would
 *  add a word to every object that has an operation.
 *
 *  @param buf Command buffer to fill.
 *  @param op  The operation.
 *
 *  @return 0 when the parameters have been added, or a negative error number
 *          when the command no longer applies and must not be sent. The
 *          operation then completes with -ECANCELED.
 */
typedef int (*bt_hci_cmd_encode_t)(struct net_buf *buf, struct bt_hci_cmd_op *op);

/** @brief Handler of the return parameters of an asynchronous HCI command.
 *
 *  Called when the controller has responded to the command with success. For
 *  a Command Complete event, @p rp holds its return parameters, starting with
 *  the status; for a Command Status event, @p rp is empty. It is called before
 *  the command buffer is released and before the operation is handed back.
 *  bt_hci_cmd_op_status() already returns the status at this point.
 *
 *  Runs in the context where the response arrives: the receive context of the
 *  HCI driver, with the scheduler locked. That can be inside the driver's
 *  send() while the TX processor holds the host lock. The handler must not
 *  block, send commands or keep a pointer to @p rp. It copies what it needs
 *  into the object that the operation is embedded in, for the owner to read
 *  after the operation has been handed back. Writing state that other threads
 *  read needs its own synchronization.
 *
 *  @param op The operation, see bt_hci_cmd_encode_t for its context.
 *  @param rp The return parameters, as many as the controller sent: check
 *            their length before reading them.
 *
 *  @return 0 when the return parameters have been accepted, or a negative
 *          error number when they cannot be used, for example because they
 *          are too short. The operation then completes with that error.
 */
typedef int (*bt_hci_cmd_rsp_t)(struct bt_hci_cmd_op *op, struct net_buf *rp);

/** @brief Completion callback of an asynchronous HCI command.
 *
 *  Runs on the Bluetooth workqueue. The operation belongs to the caller again
 *  when the callback is invoked: the callback may send it again, or release
 *  the object that it is embedded in.
 *
 *  The callback may block, like the event handlers on that workqueue:
 *  responses are processed without the workqueue, so the callback can send a
 *  synchronous command or wait for an operation. While it blocks, the received
 *  events and the completions queued after it are delayed.
 *
 *  @param op     The operation, see bt_hci_cmd_encode_t for its context.
 *  @param result Result of the command, see bt_hci_cmd_send_cb().
 */
typedef void (*bt_hci_cmd_cb_t)(struct bt_hci_cmd_op *op, int result);

/** @brief Description of an asynchronous HCI command.
 *
 *  The parts that are the same for every use of a command. Define it once, as
 *  a constant with static storage duration, next to its encoder, its return
 *  parameter handler and its callback:
 *
 *  @code{.c}
 *  static const struct bt_hci_cmd_desc foo_cmd = {
 *          .opcode = BT_HCI_OP_FOO,
 *          .encode = foo_encode,
 *          .rsp = foo_rsp,
 *          .done = foo_done,
 *  };
 *  @endcode
 */
struct bt_hci_cmd_desc {
	/** Command OpCode */
	uint16_t opcode;
	/** Parameter encoder, or NULL for a command without parameters */
	bt_hci_cmd_encode_t encode;
	/** Handler of the return parameters, or NULL when they are not wanted */
	bt_hci_cmd_rsp_t rsp;
	/** Completion callback of bt_hci_cmd_send_cb(), or NULL when no
	 *  notification is needed. A failure is then only logged, and only an
	 *  operation that is never released can be sent without a callback.
	 */
	bt_hci_cmd_cb_t done;
};

/** @brief Asynchronous HCI command operation.
 *
 *  The caller-owned state of one command in progress. The command buffer is
 *  taken from the command pool only when the command is dispatched, so the
 *  sending functions neither block nor allocate.
 *
 *  An operation that is all zeroes is idle, so a static variable, or a member
 *  of an object that is zeroed when it is allocated, needs no initialization.
 *
 *  From a successful send call until the operation is handed back to the
 *  caller (its callback is about to run, its future is resolved, or
 *  bt_hci_cmd_op_cancel() returns 0), the operation and the data that its
 *  encoder uses belong to the command engine and must stay valid. Only the
 *  hand-back ends this period; a timeout in the caller does not.
 *
 *  The operation is therefore a member of the object that the command applies
 *  to, kept alive by a reference taken before the send call, or a static
 *  variable when the command applies to no object. The encoder and the
 *  callback find that object with CONTAINER_OF(). An operation on the stack is
 *  only allowed as described for bt_hci_cmd_send_async().
 */
struct bt_hci_cmd_op {
	/** @cond INTERNAL_HIDDEN */
	sys_snode_t node;
	const struct bt_hci_cmd_desc *desc;
	uint8_t state;
	uint8_t kind;
	uint8_t status;
	uint8_t err;
	/** @endcond */
};

/** @brief Operation whose completion resolves a future.
 *
 *  For bt_hci_cmd_send_async(). The future is part of the same object because
 *  the command engine uses it for as long as it uses the operation.
 */
struct bt_hci_cmd_op_fut {
	/** Resolved with the result of the command */
	struct bt_future fut;
	/** The operation */
	struct bt_hci_cmd_op op;
};

/** @brief Send an HCI command and get its completion through a callback.
 *
 *  The command is queued without a buffer, and the callback of @p desc is
 *  invoked on the Bluetooth workqueue when the command completes. Nothing in
 *  this call blocks or allocates.
 *
 *  After a call that returns 0, @p op and the data that its encoder uses
 *  belong to the command engine until the callback is invoked or
 *  bt_hci_cmd_op_cancel() returns 0. @p op is therefore part of the object
 *  that the command applies to, kept alive by a reference that the caller
 *  takes before this call and releases in the callback, or a static variable
 *  (see struct bt_hci_cmd_op).
 *
 *  The callback gets one of these results:
 *
 *  - 0 or a positive HCI status: the controller responded with that status.
 *  - A negative error number returned by the return parameter handler of
 *    @p desc: the controller responded with success, see bt_hci_cmd_rsp_t.
 *  - -ECANCELED: the encoder refused the operation, or bt_hci_cmd_op_cancel()
 *    was called while the encoder ran. The command was not sent.
 *  - -EIO: the HCI driver failed to send the command, so the controller will
 *    not respond to it.
 *  - -ENOBUFS: the command could not be sent before the command deadline,
 *    because no command buffer became available or the TX processor did not
 *    run. The command was not sent.
 *  - -ETIMEDOUT: the controller did not respond to the command.
 *  - -EHOSTDOWN: the HCI transport was closed, or the controller stopped
 *    responding, before the command completed. The command was not sent,
 *    unless it had already been passed to the HCI driver.
 *
 *  The return parameters of the command go to the return parameter handler of
 *  @p desc, if it has one.
 *
 *  A call that fails changes nothing: no completion is delivered for it, and
 *  an earlier send of the same operation stays pending.
 *
 *  @param op   Idle operation: all zeroes, or handed back after an earlier
 *              send.
 *  @param desc Description of the command. It has to stay valid until the
 *              operation is handed back.
 *
 *  @retval 0 The command has been queued.
 *  @retval -EBUSY The operation is pending.
 *  @retval -EHOSTDOWN The HCI transport is not open, or the controller has
 *                     stopped responding to commands.
 *  @retval -ENOTSUP The command is an LE command and the controller does not
 *                   support LE.
 */
int bt_hci_cmd_send_cb(struct bt_hci_cmd_op *op, const struct bt_hci_cmd_desc *desc);

/** @brief Send an HCI command and get its completion through a future.
 *
 *  Like bt_hci_cmd_send_cb(), but the completion resolves the future of
 *  @p req, which this call initializes, with the result. A cancel resolves it
 *  with -ECANCELED. The callback of @p desc is not used.
 *
 *  The result can be collected later, by the sender or by another thread,
 *  which waits for the future or checks it with bt_future_is_done(). @p req
 *  is then part of the object that the command applies to, as for
 *  bt_hci_cmd_send_cb(). It belongs to the command engine until its future is
 *  resolved or bt_hci_cmd_op_cancel() returns 0. After that, the future must
 *  stay valid until its result has been collected, and the result must be
 *  collected before @p req is sent again: the operation stops being pending
 *  just before its future is resolved.
 *
 *  To send a command and wait for its result in the same function, use
 *  bt_hci_cmd_send_sync(). A @p req on the stack is only for the cases that
 *  bt_hci_cmd_send_sync() does not cover:
 *
 *  - the synchronous variant of a function whose asynchronous variant uses
 *    the same request,
 *  - a command whose encoder reads its parameters when the command is
 *    dispatched, and refuses them if they no longer apply,
 *  - a wait with a timeout, as an operation can be cancelled until it has
 *    been dispatched.
 *
 *  A function that has @p req on its stack must not return while the
 *  operation is pending. Every operation is eventually handed back, so the
 *  function waits without a timeout. To return what bt_hci_cmd_send_sync()
 *  would return, it waits with bt_hci_cmd_op_wait(). If it waits with a
 *  timeout and the wait times out, it cancels the operation and then waits
 *  with K_FOREVER, whatever the cancel returned:
 *
 *  @code{.c}
 *  if (bt_future_wait(&req.fut, timeout) != 0) {
 *          (void)bt_hci_cmd_op_cancel(&req.op);
 *          (void)bt_future_wait(&req.fut, K_FOREVER);
 *  }
 *  @endcode
 *
 *  @param req  Idle operation with its future: all zeroes, or handed back
 *              after an earlier send.
 *  @param desc Description of the command.
 *
 *  @return As bt_hci_cmd_send_cb().
 */
int bt_hci_cmd_send_async(struct bt_hci_cmd_op_fut *req, const struct bt_hci_cmd_desc *desc);

/** @brief Wait for an operation and get what a synchronous command returns.
 *
 *  For a function that waits for an operation that it has sent, and returns
 *  what bt_hci_cmd_send_sync() would return. It blocks until the operation has
 *  been handed back, after which the operation belongs to the caller again. It
 *  can be called wherever bt_hci_cmd_send_sync() can be called. That includes
 *  the Bluetooth workqueue and, in a build without
 *  @kconfig{CONFIG_BT_TX_PROCESSOR_THREAD}, the system workqueue, where
 *  waiting only for the future would block the thread that sends the command.
 *
 *  A controller that has stopped responding is handled as in
 *  bt_hci_cmd_send_sync(), with an assertion. bt_hci_cmd_op_status() still
 *  returns the status that the controller responded with.
 *
 *  @param op Operation that bt_hci_cmd_send_async() has accepted.
 *
 *  @return 0 on success, or a negative error number: one of those below, or
 *          another negative result of bt_hci_cmd_send_cb().
 *  @retval 0 The controller responded with success.
 *  @retval -ECONNREFUSED The controller responded with Connection Limit
 *                        Exceeded.
 *  @retval -ENOMEM The controller responded with Connection Rejected due to
 *                  Limited Resources.
 *  @retval -EINVAL The controller responded with Invalid HCI Command
 *                  Parameters.
 *  @retval -EACCES The controller responded with Command Disallowed.
 *  @retval -ENOSPC The controller responded with Limit Reached.
 *  @retval -EIO The controller responded with another error, or the HCI
 *               driver failed to send the command.
 */
int bt_hci_cmd_op_wait(struct bt_hci_cmd_op *op);

/** @brief Convert a completion result to what bt_hci_cmd_send_sync() returns.
 *
 *  For a callback that handles its completion the way bt_hci_cmd_op_wait()
 *  does: a controller that has stopped responding is handled as in
 *  bt_hci_cmd_send_sync(), and an HCI status from the controller is converted
 *  to an error number.
 *
 *  @param op     Operation that has been handed back.
 *  @param result Result that the operation was handed back with.
 *
 *  @return As bt_hci_cmd_op_wait().
 */
int bt_hci_cmd_op_result(const struct bt_hci_cmd_op *op, int result);

/** @brief Check whether an asynchronous HCI command operation is pending.
 *
 *  @param op Operation.
 *
 *  @return true from a successful send call until the operation is handed
 *          back. It becomes false just before the future is resolved or the
 *          callback is invoked, so false does not mean that the result has
 *          been collected.
 */
bool bt_hci_cmd_op_is_pending(const struct bt_hci_cmd_op *op);

/** @brief Cancel an asynchronous HCI command that has not been sent yet.
 *
 *  Can be called from any context. HCI has no way to recall a command, so a
 *  command that has been passed to the HCI driver can only be waited for.
 *
 *  @param op Operation.
 *
 *  @retval 0 The operation was still queued and belongs to the caller again.
 *            The command is never sent. A callback is not invoked; a future
 *            has been resolved with -ECANCELED.
 *  @retval -EINPROGRESS The command has been passed to the HCI driver, its
 *                       completion is about to be delivered, or its encoder
 *                       is running: wait for the completion. If the encoder
 *                       is running, the command is not sent and the
 *                       operation completes with -ECANCELED.
 *  @retval -EALREADY The operation is not pending. Its future may not have
 *                    been resolved yet, so the future has to stay valid
 *                    until it is.
 */
int bt_hci_cmd_op_cancel(struct bt_hci_cmd_op *op);

/** @brief Controller status of the last completion of an operation.
 *
 *  Valid after the operation has been handed back with a result of 0 or more,
 *  or with an error from its return parameter handler, until the operation is
 *  sent again.
 *
 *  @param op Operation.
 *
 *  @return HCI status that the controller responded with.
 */
static inline uint8_t bt_hci_cmd_op_status(const struct bt_hci_cmd_op *op)
{
	return op->status;
}

#endif /* ZEPHYR_SUBSYS_BLUETOOTH_HOST_HCI_CMD_OP_H_ */
