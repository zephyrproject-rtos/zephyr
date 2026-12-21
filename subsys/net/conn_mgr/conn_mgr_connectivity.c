/*
 * Copyright (c) 2023 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(conn_mgr_conn, CONFIG_NET_CONNECTION_MANAGER_LOG_LEVEL);

#include <zephyr/net/net_if.h>
#include <zephyr/net/net_log.h>
#include <zephyr/sys/iterable_sections.h>
#include <zephyr/net/conn_mgr_monitor.h>
#include <zephyr/net/conn_mgr_connectivity.h>
#include <zephyr/net/conn_mgr_connectivity_impl.h>
#include "conn_mgr_private.h"
#include "net_private.h"

/* Events of a bound iface that the connection manager acts on */
enum conn_mgr_conn_event {
	/* The iface went admin-up */
	CONN_MGR_CONN_EVENT_ADMIN_UP,
	/* The iface went admin-down */
	CONN_MGR_CONN_EVENT_ADMIN_DOWN,
	/* The iface went oper-up */
	CONN_MGR_CONN_EVENT_IF_UP,
	/* The iface lost oper-up state */
	CONN_MGR_CONN_EVENT_IF_DOWN,
	/* The connectivity implementation timed out or hit a fatal error */
	CONN_MGR_CONN_EVENT_GIVE_UP,
	/* The iface was idle for its idle timeout */
	CONN_MGR_CONN_EVENT_IDLE,
	/* The iface was asked to connect */
	CONN_MGR_CONN_EVENT_CONNECT,

	CONN_MGR_CONN_NUM_EVENTS,
};

#if defined(CONFIG_NET_MGMT_EVENT_DIRECT)
BUILD_ASSERT(CONN_MGR_CONN_NUM_EVENTS == CONN_MGR_CONN_PENDING_EVENTS_MAX,
	     "Each event needs a slot in the pending events of a binding");

/* For each event, the events that skip acting on it when they occur after it. An event is
 * acted on only if nothing that happened since makes its action wrong or redundant. Only an
 * application action (the iface going admin-up or a connect request) skips taking the iface
 * down, so that a link that goes down and comes back up is handled the same way however
 * quickly it comes back.
 */
static const uint8_t conn_mgr_conn_skipped_by[CONN_MGR_CONN_NUM_EVENTS] = {
	[CONN_MGR_CONN_EVENT_ADMIN_UP] = BIT(CONN_MGR_CONN_EVENT_ADMIN_DOWN) |
					 BIT(CONN_MGR_CONN_EVENT_GIVE_UP) |
					 BIT(CONN_MGR_CONN_EVENT_CONNECT),
	[CONN_MGR_CONN_EVENT_IF_UP] = BIT(CONN_MGR_CONN_EVENT_ADMIN_DOWN) |
				      BIT(CONN_MGR_CONN_EVENT_IF_DOWN) |
				      BIT(CONN_MGR_CONN_EVENT_GIVE_UP),
	[CONN_MGR_CONN_EVENT_IF_DOWN] = BIT(CONN_MGR_CONN_EVENT_ADMIN_UP) |
					BIT(CONN_MGR_CONN_EVENT_CONNECT),
	[CONN_MGR_CONN_EVENT_GIVE_UP] = BIT(CONN_MGR_CONN_EVENT_ADMIN_UP) |
					BIT(CONN_MGR_CONN_EVENT_CONNECT),
	[CONN_MGR_CONN_EVENT_IDLE] = BIT(CONN_MGR_CONN_EVENT_ADMIN_UP) |
				     BIT(CONN_MGR_CONN_EVENT_ADMIN_DOWN) |
				     BIT(CONN_MGR_CONN_EVENT_CONNECT),
};

/* Protects the pending events of all bindings */
static struct k_spinlock conn_mgr_conn_pending_lock;

/**
 * @brief Record an event of a bound iface for the work queue to act on.
 *
 * An earlier record of the same event is dropped, so that the record holds each event once, in
 * the order of its latest occurrence. The actions are idempotent, so acting on the latest
 * occurrence has the effect of acting on each.
 *
 * @param binding - The binding of the iface.
 * @param event - The event.
 */
static void conn_mgr_conn_record_event(struct conn_mgr_conn_binding *binding,
				       enum conn_mgr_conn_event event)
{
	k_spinlock_key_t key = k_spin_lock(&conn_mgr_conn_pending_lock);
	uint8_t count = binding->pending_count;

	for (uint8_t i = 0U; i < count; i++) {
		if (binding->pending_events[i] == (uint8_t)event) {
			memmove(&binding->pending_events[i], &binding->pending_events[i + 1U],
				count - i - 1U);
			count--;
			break;
		}
	}

	binding->pending_events[count] = (uint8_t)event;
	binding->pending_count = count + 1U;

	k_spin_unlock(&conn_mgr_conn_pending_lock, key);
}
#else
/* With queued event delivery, the events are acted on in the order they are delivered and
 * nothing is recorded.
 */
static void conn_mgr_conn_record_event(struct conn_mgr_conn_binding *binding,
				       enum conn_mgr_conn_event event)
{
	ARG_UNUSED(binding);
	ARG_UNUSED(event);
}
#endif /* CONFIG_NET_MGMT_EVENT_DIRECT */

int conn_mgr_if_connect(struct net_if *iface)
{
	struct conn_mgr_conn_binding *binding;
	struct conn_mgr_conn_api *api;
	int status;

	LOG_DBG("iface %p connect", iface);

	binding = conn_mgr_if_get_binding(iface);
	if (binding == NULL) {
		return -ENOTSUP;
	}

	api = binding->impl->api;
	if (!api->connect) {
		return -ENOTSUP;
	}

	if (!conn_mgr_if_get_flag(iface, CONN_MGR_IF_PERSISTENT) && api->has_connection_config &&
	    !api->has_connection_config(binding)) {
		LOG_DBG("iface %p no connection configuration", iface);
		/* Non-persistent interface does not have connection configuration */
		net_mgmt_event_notify(NET_EVENT_CONN_IF_NO_CONFIGURATION, iface);
		return -EAGAIN;
	}

	conn_mgr_binding_lock(binding);

	if (!net_if_is_admin_up(iface)) {
		status = net_if_up(iface);
		if (status) {
			goto out;
		}
	}

	conn_mgr_if_set_flag(iface, CONN_MGR_IF_DISCONNECTING, false);

	/* A connect request skips acting on earlier events that would take the iface down or
	 * connect it again. The request is acted on here, so the work queue is not woken up.
	 */
	conn_mgr_conn_record_event(binding, CONN_MGR_CONN_EVENT_CONNECT);

	status = api->connect(binding);

out:
	conn_mgr_binding_unlock(binding);

	return status;
}

static int conn_mgr_if_disconnect_internal(struct net_if *iface, bool idle_timeout)
{
	struct conn_mgr_conn_binding *binding;
	struct conn_mgr_conn_api *api;
	int status = 0;

	LOG_DBG("iface %p disconnect", iface);

	binding = conn_mgr_if_get_binding(iface);
	if (binding == NULL) {
		return -ENOTSUP;
	}

	api = binding->impl->api;
	if (!api->disconnect) {
		return -ENOTSUP;
	}

	conn_mgr_binding_lock(binding);

	if (!net_if_is_admin_up(iface)) {
		goto out;
	}

	if (!idle_timeout) {
		conn_mgr_if_set_flag(iface, CONN_MGR_IF_DISCONNECTING, true);
	}

	status = api->disconnect(binding);

out:
	conn_mgr_binding_unlock(binding);

	return status;
}

int conn_mgr_if_disconnect(struct net_if *iface)
{
	return conn_mgr_if_disconnect_internal(iface, false);
}

bool conn_mgr_if_is_bound(struct net_if *iface)
{
	struct conn_mgr_conn_binding *binding = conn_mgr_if_get_binding(iface);

	return binding != NULL;
}

int conn_mgr_if_get_opt(struct net_if *iface, int optname, void *optval, size_t *optlen)
{
	struct conn_mgr_conn_binding *binding;
	struct conn_mgr_conn_api *api;
	int status;

	if (!optlen) {
		return -EINVAL;
	}

	if (!optval) {
		*optlen = 0;
		return -EINVAL;
	}

	binding = conn_mgr_if_get_binding(iface);
	if (binding == NULL) {
		*optlen = 0;
		return -ENOTSUP;
	}

	api = binding->impl->api;
	if (!api->get_opt) {
		*optlen = 0;
		return -ENOTSUP;
	}

	conn_mgr_binding_lock(binding);

	status = api->get_opt(binding, optname, optval, optlen);

	conn_mgr_binding_unlock(binding);

	return status;
}

int conn_mgr_if_set_opt(struct net_if *iface, int optname, const void *optval, size_t optlen)
{
	struct conn_mgr_conn_binding *binding;
	struct conn_mgr_conn_api *api;
	int status;

	if (!optval) {
		return -EINVAL;
	}

	binding = conn_mgr_if_get_binding(iface);
	if (binding == NULL) {
		return -ENOTSUP;
	}

	api = binding->impl->api;
	if (!api->set_opt) {
		return -ENOTSUP;
	}

	conn_mgr_binding_lock(binding);

	status = api->set_opt(binding, optname, optval, optlen);

	conn_mgr_binding_unlock(binding);

	return status;
}

int conn_mgr_if_set_flag(struct net_if *iface, enum conn_mgr_if_flag flag, bool value)
{
	struct conn_mgr_conn_binding *binding;

	if (flag >= CONN_MGR_NUM_IF_FLAGS) {
		return -EINVAL;
	}

	binding = conn_mgr_if_get_binding(iface);
	if (binding == NULL) {
		return -ENOTSUP;
	}

	conn_mgr_binding_set_flag(binding, flag, value);

	return 0;
}

bool conn_mgr_if_get_flag(struct net_if *iface, enum conn_mgr_if_flag flag)
{
	struct conn_mgr_conn_binding *binding;

	if (flag >= CONN_MGR_NUM_IF_FLAGS) {
		return false;
	}

	binding = conn_mgr_if_get_binding(iface);
	if (binding == NULL) {
		return false;
	}

	return conn_mgr_binding_get_flag(binding, flag);
}

int conn_mgr_if_get_timeout(struct net_if *iface)
{
	struct conn_mgr_conn_binding *binding = conn_mgr_if_get_binding(iface);
	int value;

	if (binding == NULL) {
		return CONN_MGR_IF_NO_TIMEOUT;
	}

	conn_mgr_binding_lock(binding);

	value = binding->timeout;

	conn_mgr_binding_unlock(binding);

	return value;
}

int conn_mgr_if_set_timeout(struct net_if *iface, int timeout)
{
	struct conn_mgr_conn_binding *binding = conn_mgr_if_get_binding(iface);

	if (binding == NULL) {
		return -ENOTSUP;
	}

	conn_mgr_binding_lock(binding);

	binding->timeout = timeout;

	conn_mgr_binding_unlock(binding);

	return 0;
}

int conn_mgr_if_get_idle_timeout(struct net_if *iface)
{
	struct conn_mgr_conn_binding *binding = conn_mgr_if_get_binding(iface);
	int value;

	if (binding == NULL) {
		return CONN_MGR_IF_NO_TIMEOUT;
	}

	conn_mgr_binding_lock(binding);

	value = binding->idle_timeout;

	conn_mgr_binding_unlock(binding);

	return value;
}

int conn_mgr_if_set_idle_timeout(struct net_if *iface, int timeout)
{
	struct conn_mgr_conn_binding *binding = conn_mgr_if_get_binding(iface);

	if (binding == NULL) {
		return -ENOTSUP;
	}

	conn_mgr_binding_lock(binding);

	binding->idle_timeout = timeout;

	conn_mgr_binding_unlock(binding);

	return 0;
}

void conn_mgr_if_used(struct net_if *iface)
{
	struct conn_mgr_conn_binding *binding = conn_mgr_if_get_binding(iface);

	if (binding == NULL) {
		return;
	}
	if (binding->idle_timeout == CONN_MGR_IF_NO_TIMEOUT) {
		return;
	}
	net_work_reschedule(&binding->idle_worker, K_SECONDS(binding->idle_timeout));
}

/* Automated behavior handling */

/**
 * @brief Perform automated behaviors in response to ifaces going admin-up.
 *
 * @param iface - The iface which became admin-up.
 */
static void conn_mgr_conn_handle_iface_admin_up(struct net_if *iface)
{
	int err;

	/* Ignore ifaces that don't have connectivity implementations */
	if (!conn_mgr_if_is_bound(iface)) {
		return;
	}

	/* Ignore ifaces for which auto-connect is disabled */
	if (conn_mgr_if_get_flag(iface, CONN_MGR_IF_NO_AUTO_CONNECT)) {
		return;
	}

	/* Ignore ifaces taken admin-down since the event: connecting would take them up again */
	if (!net_if_is_admin_up(iface)) {
		return;
	}

	/* Otherwise, automatically instruct the iface to connect */
	err = conn_mgr_if_connect(iface);
	if (err < 0) {
		NET_ERR("iface auto-connect failed: %d", err);
	}
}

/**
 * @brief Take the provided iface admin-down.
 *
 * Called automatically by conn_mgr when an iface has lost connection and will not attempt to
 * regain it.
 *
 * @param iface - The iface to take admin-down
 */
static void conn_mgr_conn_if_auto_admin_down(struct net_if *iface)
{
	struct conn_mgr_conn_binding *binding = conn_mgr_if_get_binding(iface);

	/* NOTE: This will be double-fired for ifaces that are both non-persistent
	 * and are being directly requested to disconnect, since both of these conditions
	 * separately trigger conn_mgr_conn_if_auto_admin_down.
	 *
	 * This is fine, because net_if_down is idempotent, but if you are adding other
	 * behaviors to this function, bear it in mind.
	 */

	/* Ignore ifaces that don't have connectivity implementations */
	if (binding == NULL) {
		return;
	}

	/* Cancel any pending idle timeouts */
	k_work_cancel_delayable(&binding->idle_worker);

	/* Take the iface admin-down if AUTO_DOWN is enabled */
	if (IS_ENABLED(CONFIG_NET_CONNECTION_MANAGER_AUTO_IF_DOWN) &&
	    !conn_mgr_if_get_flag(iface, CONN_MGR_IF_NO_AUTO_DOWN)) {
		net_if_down(iface);
	}
}

static void conn_mgr_conn_handle_iface_up(struct net_if *iface)
{
	struct conn_mgr_conn_binding *binding = conn_mgr_if_get_binding(iface);
	int idle_timeout;

	/* Ignore ifaces that don't have connectivity implementations */
	if (binding == NULL) {
		return;
	}

	idle_timeout = conn_mgr_if_get_idle_timeout(iface);
	if (idle_timeout == CONN_MGR_IF_NO_TIMEOUT) {
		/* No idle timeout configured for the interface */
		return;
	}

	/* Start the idle timeout */
	net_work_reschedule(&binding->idle_worker, K_SECONDS(idle_timeout));
}

/**
 * @brief Perform automated behaviors in response to any iface that loses oper-up state.
 *
 * This is how conn_mgr_conn automatically takes such ifaces admin-down if they are not persistent.
 *
 * @param iface - The iface which lost oper-up state.
 */
static void conn_mgr_conn_handle_iface_down(struct net_if *iface)
{
	/* Ignore ifaces that don't have connectivity implementations */
	if (!conn_mgr_if_is_bound(iface)) {
		return;
	}

	/* If the iface is persistent, we expect it to try to reconnect, unless
	 * disconnect was explicitly initiated by the application.
	 */
	if (conn_mgr_if_get_flag(iface, CONN_MGR_IF_PERSISTENT) &&
	    !conn_mgr_if_get_flag(iface, CONN_MGR_IF_DISCONNECTING)) {
		return;
	}

	conn_mgr_if_set_flag(iface, CONN_MGR_IF_DISCONNECTING, false);

	/* Otherwise, we do not expect the iface to reconnect, and we should call
	 * conn_mgr_conn_if_auto_admin_down
	 */
	conn_mgr_conn_if_auto_admin_down(iface);
}

static void conn_mgr_conn_handle_event(struct net_if *iface, enum conn_mgr_conn_event event)
{
	switch (event) {
	case CONN_MGR_CONN_EVENT_ADMIN_UP:
		conn_mgr_conn_handle_iface_admin_up(iface);
		break;
	case CONN_MGR_CONN_EVENT_IF_UP:
		conn_mgr_conn_handle_iface_up(iface);
		break;
	case CONN_MGR_CONN_EVENT_IF_DOWN:
		conn_mgr_conn_handle_iface_down(iface);
		break;
	case CONN_MGR_CONN_EVENT_GIVE_UP:
		/* If a timeout or fatal error occurs, we do not expect the iface to try to
		 * reconnect, so call conn_mgr_conn_if_auto_admin_down.
		 */
		conn_mgr_conn_if_auto_admin_down(iface);
		break;
	case CONN_MGR_CONN_EVENT_IDLE:
		/* Interface is idle, disconnect */
		LOG_DBG("iface %d (%p) idle", net_if_get_by_iface(iface), iface);
		conn_mgr_if_disconnect_internal(iface, true);
		break;
	default:
		/* Admin-down and connect requests only skip acting on earlier events */
		break;
	}
}

#if defined(CONFIG_NET_MGMT_EVENT_DIRECT)
#if defined(CONFIG_NET_TC_THREAD_COOPERATIVE)
#define CONN_MGR_CONN_THREAD_PRIORITY K_PRIO_COOP(CONFIG_NUM_COOP_PRIORITIES - 1)
#else
#define CONN_MGR_CONN_THREAD_PRIORITY K_PRIO_PREEMPT(7)
#endif

static void conn_mgr_conn_work_fn(struct k_work *work);

static K_KERNEL_STACK_DEFINE(conn_mgr_conn_stack,
			     CONFIG_NET_CONNECTION_MANAGER_CONNECTIVITY_STACK_SIZE);
static struct k_work_q conn_mgr_conn_workq;
static K_WORK_DEFINE(conn_mgr_conn_work, conn_mgr_conn_work_fn);

/**
 * @brief Act on the recorded events of a binding, in the order they were recorded.
 *
 * Events that an event recorded after them skips are not acted on.
 *
 * @param binding - The binding whose events to act on.
 */
static void conn_mgr_conn_handle_pending(struct conn_mgr_conn_binding *binding)
{
	uint8_t events[CONN_MGR_CONN_NUM_EVENTS];
	bool skip[CONN_MGR_CONN_NUM_EVENTS];
	k_spinlock_key_t key;
	uint8_t later = 0U;
	uint8_t count;

	key = k_spin_lock(&conn_mgr_conn_pending_lock);
	count = binding->pending_count;
	memcpy(events, binding->pending_events, count);
	binding->pending_count = 0U;
	k_spin_unlock(&conn_mgr_conn_pending_lock, key);

	for (int i = count - 1; i >= 0; i--) {
		skip[i] = (conn_mgr_conn_skipped_by[events[i]] & later) != 0U;
		later |= BIT(events[i]);
	}

	for (uint8_t i = 0U; i < count; i++) {
		if (!skip[i]) {
			conn_mgr_conn_handle_event(binding->iface, events[i]);
		}
	}
}

/* The handlers only record the events, and the events are acted on in a work queue of the
 * connection manager. With direct event delivery, a handler runs in the thread raising the
 * event, which holds the event callback lock and may hold the iface lock while it does.
 * Acting on an event takes the binding lock and calls into the connectivity implementation,
 * which changes the iface state with the binding locked and so takes those locks in the other
 * order.
 */
static void conn_mgr_conn_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);

	STRUCT_SECTION_FOREACH(conn_mgr_conn_binding, binding) {
		if (binding->impl->api != NULL) {
			conn_mgr_conn_handle_pending(binding);
		}
	}
}

static void conn_mgr_conn_post_event(struct net_if *iface, enum conn_mgr_conn_event event)
{
	struct conn_mgr_conn_binding *binding = conn_mgr_if_get_binding(iface);

	/* Ignore ifaces that don't have connectivity implementations */
	if (binding == NULL) {
		return;
	}

	conn_mgr_conn_record_event(binding, event);
	(void)k_work_submit_to_queue(&conn_mgr_conn_workq, &conn_mgr_conn_work);
}

#else
static void conn_mgr_conn_post_event(struct net_if *iface, enum conn_mgr_conn_event event)
{
	conn_mgr_conn_handle_event(iface, event);
}
#endif /* CONFIG_NET_MGMT_EVENT_DIRECT */

static struct net_mgmt_event_callback conn_mgr_conn_iface_cb;
static void conn_mgr_conn_iface_handler(struct net_mgmt_event_callback *cb, uint64_t mgmt_event,
					struct net_if *iface)
{
	if ((mgmt_event & CONN_MGR_CONN_IFACE_EVENTS_MASK) != mgmt_event) {
		return;
	}

	switch (mgmt_event) {
	case NET_EVENT_IF_ADMIN_UP:
		conn_mgr_conn_post_event(iface, CONN_MGR_CONN_EVENT_ADMIN_UP);
		break;
	case NET_EVENT_IF_ADMIN_DOWN:
		conn_mgr_conn_post_event(iface, CONN_MGR_CONN_EVENT_ADMIN_DOWN);
		break;
	case NET_EVENT_IF_UP:
		conn_mgr_conn_post_event(iface, CONN_MGR_CONN_EVENT_IF_UP);
		break;
	case NET_EVENT_IF_DOWN:
		conn_mgr_conn_post_event(iface, CONN_MGR_CONN_EVENT_IF_DOWN);
		break;
	default:
		break;
	}
}

static struct net_mgmt_event_callback conn_mgr_conn_self_cb;
static void conn_mgr_conn_self_handler(struct net_mgmt_event_callback *cb, uint64_t mgmt_event,
				       struct net_if *iface)
{
	if ((mgmt_event & CONN_MGR_CONN_SELF_EVENTS_MASK) != mgmt_event) {
		return;
	}

	switch (NET_MGMT_GET_COMMAND(mgmt_event)) {
	case NET_EVENT_CONN_CMD_IF_FATAL_ERROR:
		if (cb->info) {
			NET_ERR("Fatal connectivity error on iface %d (%p). Reason: %d.",
				net_if_get_by_iface(iface), iface, *((int *)cb->info)
			);
		} else {
			NET_ERR("Unknown fatal connectivity error on iface %d (%p).",
				net_if_get_by_iface(iface), iface
			);
		}
	__fallthrough;
	case NET_EVENT_CONN_CMD_IF_TIMEOUT:
		conn_mgr_conn_post_event(iface, CONN_MGR_CONN_EVENT_GIVE_UP);
		break;
	case NET_EVENT_CONN_CMD_IF_IDLE_TIMEOUT:
		conn_mgr_conn_post_event(iface, CONN_MGR_CONN_EVENT_IDLE);
		break;
	case NET_EVENT_CONN_CMD_IF_NO_CONFIGURATION:
		break;
	default:
		break;
	}
}

static void conn_mgr_iface_idle_fn(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct conn_mgr_conn_binding *binding =
		CONTAINER_OF(dwork, struct conn_mgr_conn_binding, idle_worker);

	LOG_DBG("iface %d (%p) idle", net_if_get_by_iface(binding->iface), binding->iface);
	net_mgmt_event_notify(NET_EVENT_CONN_IF_IDLE_TIMEOUT, binding->iface);
}

void conn_mgr_conn_init(void)
{
#if defined(CONFIG_NET_MGMT_EVENT_DIRECT)
	struct k_work_queue_config workq_cfg = {
		.name = "conn_mgr_conn",
	};

	k_work_queue_start(&conn_mgr_conn_workq, conn_mgr_conn_stack,
			   K_KERNEL_STACK_SIZEOF(conn_mgr_conn_stack),
			   CONN_MGR_CONN_THREAD_PRIORITY, &workq_cfg);
#endif /* CONFIG_NET_MGMT_EVENT_DIRECT */

	/* Initialize connectivity bindings. */
	STRUCT_SECTION_FOREACH(conn_mgr_conn_binding, binding) {
		if (!(binding->impl->api)) {
			LOG_ERR("Connectivity implementation has NULL API, and will be treated as "
				"non-existent.");
		} else if (binding->impl->api->init) {
			conn_mgr_binding_lock(binding);

			/* Initialise idle worker */

			k_work_init_delayable(&binding->idle_worker, conn_mgr_iface_idle_fn);

			/* Set initial default values for binding state */

			binding->timeout = CONN_MGR_IF_NO_TIMEOUT;
			binding->idle_timeout = CONN_MGR_IF_NO_TIMEOUT;

			/* Call binding initializer */

			binding->impl->api->init(binding);

			conn_mgr_binding_unlock(binding);
		}
	}

	/* Set up event listeners for automated behaviors */
	net_mgmt_init_event_callback(&conn_mgr_conn_iface_cb, conn_mgr_conn_iface_handler,
				     CONN_MGR_CONN_IFACE_EVENTS_MASK);
	net_mgmt_add_event_callback(&conn_mgr_conn_iface_cb);

	net_mgmt_init_event_callback(&conn_mgr_conn_self_cb, conn_mgr_conn_self_handler,
				     CONN_MGR_CONN_SELF_EVENTS_MASK);
	net_mgmt_add_event_callback(&conn_mgr_conn_self_cb);

	/* Trigger any initial automated behaviors for ifaces */
	STRUCT_SECTION_FOREACH(conn_mgr_conn_binding, binding) {
		if (binding->impl->api) {
			/* We need to fire conn_mgr_conn_handle_iface_admin_up for any
			 * (connectivity-enabled) ifaces that went admin-up before we registered
			 * the event callback that typically handles this.
			 */
			if (net_if_is_admin_up(binding->iface)) {
				conn_mgr_conn_post_event(binding->iface,
							 CONN_MGR_CONN_EVENT_ADMIN_UP);
			}
		}
	}
}

enum conn_mgr_conn_all_if_oper {
	ALL_IF_UP,
	ALL_IF_DOWN,
	ALL_IF_CONNECT,
	ALL_IF_DISCONNECT
};

struct conn_mgr_conn_all_if_ctx {
	bool skip_ignored;
	enum conn_mgr_conn_all_if_oper operation;
	int status;
};

/* Per-iface callback for conn_mgr_conn_all_if_up */
static void conn_mgr_conn_all_if_cb(struct net_if *iface, void *user_data)
{
	int status = 0;
	struct conn_mgr_conn_all_if_ctx *context = (struct conn_mgr_conn_all_if_ctx *)user_data;

	/* Skip ignored ifaces if so desired */
	if (context->skip_ignored && conn_mgr_is_iface_ignored(iface)) {
		return;
	}

	/* Perform the requested operation */
	switch (context->operation) {
	case ALL_IF_UP:
		/* Do not take iface admin up if it already is. */
		if (net_if_is_admin_up(iface)) {
			return;
		}

		status = net_if_up(iface);
		break;
	case ALL_IF_DOWN:
		/* Do not take iface admin down if it already is. */
		if (!net_if_is_admin_up(iface)) {
			return;
		}

		status = net_if_down(iface);
		break;
	case ALL_IF_CONNECT:
		/* Connect operation only supported if iface is bound */
		if (!conn_mgr_if_is_bound(iface)) {
			return;
		}

		status = conn_mgr_if_connect(iface);
		break;
	case ALL_IF_DISCONNECT:
		/* Disconnect operation only supported if iface is bound */
		if (!conn_mgr_if_is_bound(iface)) {
			return;
		}

		status = conn_mgr_if_disconnect(iface);
		break;
	}

	if (status == 0) {
		return;
	}

	if (context->status == 0) {
		context->status = status;
	}

	NET_ERR("%s failed for iface %d (%p). Error: %d",
		context->operation == ALL_IF_UP ?	  "net_if_up" :
		context->operation == ALL_IF_DOWN ?	  "net_if_down" :
		context->operation == ALL_IF_CONNECT ?	  "conn_mgr_if_connect" :
		context->operation == ALL_IF_DISCONNECT ? "conn_mgr_if_disconnect" :
							  "invalid",
		net_if_get_by_iface(iface), iface, status
	);
}

int conn_mgr_all_if_up(bool skip_ignored)
{
	struct conn_mgr_conn_all_if_ctx context = {
		.operation = ALL_IF_UP,
		.skip_ignored = skip_ignored,
		.status = 0
	};

	net_if_foreach(conn_mgr_conn_all_if_cb, &context);

	return context.status;
}

int conn_mgr_all_if_down(bool skip_ignored)
{
	struct conn_mgr_conn_all_if_ctx context = {
		.operation = ALL_IF_DOWN,
		.skip_ignored = skip_ignored,
		.status = 0
	};

	net_if_foreach(conn_mgr_conn_all_if_cb, &context);

	return context.status;
}

int conn_mgr_all_if_connect(bool skip_ignored)
{
	/* First, take all ifaces up.
	 * All bound ifaces will do this automatically when connect is called, but non-bound ifaces
	 * won't, so we must request it explicitly.
	 */
	struct conn_mgr_conn_all_if_ctx context = {
		.operation = ALL_IF_UP,
		.skip_ignored = skip_ignored,
		.status = 0
	};

	net_if_foreach(conn_mgr_conn_all_if_cb, &context);

	/* Now connect all ifaces.
	 * We are delibarately not resetting context.status between these two calls so that
	 * the first nonzero status code encountered between the two of them is what is returned.
	 */
	context.operation = ALL_IF_CONNECT;
	net_if_foreach(conn_mgr_conn_all_if_cb, &context);

	return context.status;
}

int conn_mgr_all_if_disconnect(bool skip_ignored)
{
	struct conn_mgr_conn_all_if_ctx context = {
		.operation = ALL_IF_DISCONNECT,
		.skip_ignored = skip_ignored,
		.status = 0
	};

	net_if_foreach(conn_mgr_conn_all_if_cb, &context);

	return context.status;
}
