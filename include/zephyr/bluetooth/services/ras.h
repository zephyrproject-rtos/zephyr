/*
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Ranging Service (RAS) and Ranging Profile (RAP) API.
 */

#ifndef ZEPHYR_INCLUDE_BLUETOOTH_SERVICES_RAS_H_
#define ZEPHYR_INCLUDE_BLUETOOTH_SERVICES_RAS_H_

/**
 * @brief Ranging Service (RAS)
 * @defgroup bt_ras Ranging Service (RAS)
 * @since 4.6
 * @version 0.1.0
 * @ingroup bluetooth
 * @{
 *
 * Implements the Bluetooth SIG Ranging Service v1.0 and the Ranging Profile v1.0, on-demand
 * ranging data only. The Ranging Responder (RRSP) is the GATT server and serves the CS step
 * data of its local procedures; the Ranging Requester (RREQ) is the GATT client and retrieves
 * that data.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/cs.h>
#include <zephyr/net_buf.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Pass a local CS subevent result to the RAS server.
 *
 * Call from the le_cs_subevent_data_available callback. The step data is appended to the
 * ranging data buffer of the procedure. When the procedure is complete, the server indicates
 * or notifies Ranging Data Ready and serves the data on request.
 *
 * @param conn   Connection the CS procedure runs on.
 * @param result Subevent result as reported by the host.
 *
 * @retval 0 Success.
 * @retval -ENOMEM The ranging data does not fit the ranging data buffer, or no ranging
 *                 data buffer can be taken; the rest of the procedure is ignored.
 * @retval -EINVAL Invalid parameter.
 */
int bt_rrsp_subevent_result(struct bt_conn *conn,
			    const struct bt_conn_le_cs_subevent_result *result);

/**
 * @brief Set the Selected TX Power reported in the Ranging Header.
 *
 * @param conn     Connection.
 * @param tx_power TX power in dBm.
 *
 * @retval 0 Success.
 * @retval -EINVAL Invalid parameter.
 */
int bt_rrsp_set_tx_power(struct bt_conn *conn, int8_t tx_power);

/** @brief RAS client (RREQ) callbacks. */
struct bt_rreq_cb {
	/**
	 * @brief RAS discovery and Features read finished.
	 *
	 * @param conn     Connection.
	 * @param err      0 on success, negative error code otherwise.
	 * @param features RAS Features characteristic value.
	 */
	void (*discovered)(struct bt_conn *conn, int err, uint32_t features);

	/**
	 * @brief Subscription to the RAS characteristics finished.
	 *
	 * @param conn Connection.
	 * @param err  0 on success, -EIO if a CCC write failed, -ENOENT if a CCC was not found or
	 *             could not be written, other negative error code otherwise.
	 */
	void (*subscribed)(struct bt_conn *conn, int err);

	/**
	 * @brief Unsubscription from the RAS characteristics finished.
	 *
	 * @param conn Connection.
	 * @param err  0 on success, negative error code otherwise.
	 */
	void (*unsubscribed)(struct bt_conn *conn, int err);

	/**
	 * @brief Ranging data of a peer procedure has been received.
	 *
	 * The body is only valid during the callback.
	 *
	 * @param conn            Connection.
	 * @param ranging_counter 12-bit RAS Ranging Counter.
	 * @param body            Ranging Data Body (RAS Table 3.6), NULL on error.
	 * @param len             Length of @p body.
	 * @param err             0 on success, otherwise:
	 *                        -EIO segments are missing,
	 *                        -ETIMEDOUT no data or no next segment in time,
	 *                        -EAGAIN the server answered Procedure Not Completed,
	 *                        -ENOENT the server answered No Records Found,
	 *                        -EPROTO the server answered another error code; this is a fatal
	 *                        error and the application should close the link.
	 */
	void (*ranging_data)(struct bt_conn *conn, uint16_t ranging_counter, const uint8_t *body,
			     uint16_t len, int err);

	/**
	 * @brief The server overwrote ranging data that was not retrieved.
	 *
	 * @param conn            Connection.
	 * @param ranging_counter 12-bit RAS Ranging Counter.
	 */
	void (*overwritten)(struct bt_conn *conn, uint16_t ranging_counter);
};

/**
 * @brief Register the RAS client callbacks.
 *
 * @param cb Callbacks, must stay valid.
 *
 * @retval 0 Success.
 * @retval -EINVAL @p cb is NULL.
 * @retval -EALREADY Callbacks are already registered.
 */
int bt_rreq_cb_register(const struct bt_rreq_cb *cb);

/**
 * @brief Discover the RAS service of the peer and read its Features.
 *
 * The result is reported through @ref bt_rreq_cb.discovered.
 *
 * @param conn Connection.
 *
 * @retval 0 The discovery started.
 * @retval -EBUSY A discovery, subscription or unsubscription is in progress.
 * @retval -EALREADY Subscribed, call bt_rreq_unsubscribe() first.
 * @return Other negative error code if the discovery could not start.
 */
int bt_rreq_discover(struct bt_conn *conn);

/**
 * @brief Subscribe to the RAS Control Point, On-demand Ranging Data, Ranging Data Ready and
 *        Ranging Data Overwritten characteristics.
 *
 * The result is reported through @ref bt_rreq_cb.subscribed. Once subscribed, the client
 * retrieves every procedure announced by Ranging Data Ready automatically.
 *
 * @param conn Connection.
 *
 * @retval 0 The subscription started.
 * @retval -ENOTCONN Not discovered.
 * @retval -EBUSY A subscription or unsubscription is in progress.
 * @retval -EALREADY Subscribed, or CCCs still enabled after a failed subscription: call
 *                   bt_rreq_unsubscribe() first.
 * @return Other negative error code if the subscription could not start.
 */
int bt_rreq_subscribe(struct bt_conn *conn);

/**
 * @brief Unsubscribe from the RAS characteristics.
 *
 * Disables the notifications and indications enabled by bt_rreq_subscribe(), also after a
 * subscription that failed part way. Needed before changing the Ranging Data mode or the
 * filter. The result is reported through @ref bt_rreq_cb.unsubscribed.
 *
 * @param conn Connection.
 *
 * @retval 0 The unsubscription started.
 * @retval -EBUSY A subscription, unsubscription or ranging data transfer is in progress.
 * @retval -EALREADY Not subscribed.
 * @retval -ENOTCONN Unknown connection.
 */
int bt_rreq_unsubscribe(struct bt_conn *conn);

/**
 * @brief Request the ranging data of one procedure.
 *
 * The data is reported through @ref bt_rreq_cb.ranging_data.
 *
 * @param conn            Connection.
 * @param ranging_counter 12-bit RAS Ranging Counter.
 *
 * @retval 0 Request sent.
 * @retval -EBUSY A transfer is in progress.
 * @retval -ENOTCONN Not subscribed.
 */
int bt_rreq_get(struct bt_conn *conn, uint16_t ranging_counter);

/** @brief Information needed to interpret the peer step data in a RAS body. */
struct bt_ras_step_ctx {
	/** CS role of the peer that produced the body. */
	enum bt_conn_le_cs_role peer_role;
	/** RTT type of the CS configuration. */
	enum bt_conn_le_cs_rtt_type rtt_type;
	/**
	 * Peer supports phase-based ranging from an RTT sounding sequence. Must be set from
	 * the peer CS capabilities when @p rtt_type is a sounding type.
	 */
	bool peer_pbr_sounding;
	/** Number of antenna paths, 1..4. */
	uint8_t n_ap;
};

/**
 * @brief Called by bt_rreq_step_pair() for each pair of local and peer steps.
 *
 * @param local     Local step, as reported by the local controller.
 * @param peer      Peer step from the RAS body. Its channel is set to the local channel.
 * @param user_data User data passed to bt_rreq_step_pair().
 *
 * @return true to continue, false to stop.
 */
typedef bool (*bt_ras_step_pair_cb)(const struct bt_le_cs_subevent_step *local,
				    const struct bt_le_cs_subevent_step *peer, void *user_data);

/**
 * @brief Pair local HCI step data with the peer steps of a RAS body.
 *
 * RAS steps carry no channel and no length. This helper walks the local HCI-formatted step
 * data and the peer Ranging Data Body together, assigns the local channel to each peer step
 * and derives the peer step length from its mode, the peer CS role, the RTT type and the
 * number of antenna paths.
 *
 * If a Subevent Header of the body reports an aborted procedure or subevent, the function
 * returns -ENODATA. It does not call @p cb and does not consume the local step data.
 *
 * A peer step that is marked as aborted is skipped. The matching local step is consumed and
 * @p cb is not called for the pair.
 *
 * @warning The local step data is consumed, as with bt_le_cs_step_data_parse().
 *
 * @param local_hci_steps Local step data, HCI format (mode, channel, length, data).
 * @param peer_body       Peer Ranging Data Body.
 * @param peer_len        Length of @p peer_body.
 * @param ctx             Peer step layout.
 * @param cb              Called for each pair.
 * @param user_data       Passed to @p cb.
 *
 * @retval 0 All steps were paired.
 * @retval -EINVAL The body is malformed.
 * @retval -ENODATA The body reports an aborted procedure or subevent, so it has no usable
 *                  step data.
 * @retval -EBADMSG The number or modes of the local and peer steps do not match, or a local
 *                  step has no data.
 * @retval -ECANCELED @p cb returned false.
 */
int bt_rreq_step_pair(struct net_buf_simple *local_hci_steps, const uint8_t *peer_body,
		      size_t peer_len, const struct bt_ras_step_ctx *ctx, bt_ras_step_pair_cb cb,
		      void *user_data);

#ifdef __cplusplus
}
#endif

/**
 * @}
 */

#endif /* ZEPHYR_INCLUDE_BLUETOOTH_SERVICES_RAS_H_ */
