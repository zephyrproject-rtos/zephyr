/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef PAN_INTERNAL_H_
#define PAN_INTERNAL_H_

#include <stdbool.h>
#include <zephyr/sys/atomic.h>

#include <zephyr/bluetooth/classic/pan.h>
#include "bnep_internal.h"

struct bt_pan {
	struct bt_bnep bnep;
	atomic_t in_use;
	enum bt_pan_role role;
	const struct bt_pan_cb *cb;
#if defined(CONFIG_BT_PAN_NET)
	/* Changed only under the PAN network interface lock. */
	struct net_if *iface;
#endif
};

#if defined(CONFIG_BT_PAN_NET)
/* Returns false if pan is not attached to an interface. */
bool bt_pan_net_rx(struct bt_pan *pan, struct net_buf *buf);
#endif

#endif /* PAN_INTERNAL_H_ */
